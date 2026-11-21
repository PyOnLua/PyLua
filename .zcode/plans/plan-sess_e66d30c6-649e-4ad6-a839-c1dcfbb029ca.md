# v0.13：内置 zlib/gzip/zipfile + .plz 库路径导入（miniz 路线，含 .pil/.plc-in-.plz）

## Context

需求：内置 zlib/gzip 功能，支持 zipfile 的 zip 格式解析；`.plz`（zip 格式）当作 sys.path 库路径条目（类 CPython zipimport/PEP 273，且超越之）；**`.pil` 二进制扩展与 `.plc` 编译字节码均可从 `.plz` 内加载**——使 `.plz` 成为完整单文件分发单元（源码/藏源字节码/原生扩展/数据），服务 M6 防逆向目标。

勘察结论（沿用）：
- 挂载点唯一：`pyl_import_module`（`src/runtime/import.cpp:127`）：`.pyl` 探测（:197-201）+ `.pil` 第二轮（:205-209，`import_pil_module` :83）；编译走内存 buffer（:232），换 `(src,len)` 来源即 zip 导入。
- `.plc` 现状：仅 CLI 主脚本可执行（pylua_main.cpp:211-217）；`pyl_deserialize`（serial.cpp:430）只收文件路径、内部自读盘后从 buffer 解析（:441 起）；版本/M6 加密/CRC 校验齐备；Proto→模块环境执行有先例（vm.cpp:2082）。
- 全仓零压缩代码；vendored 先例 = yyjson（tarball+SHA256；build.sh:17-26 权威、CMakeLists.txt:9-25 备用且 CMake4 下挂）；技术方案 D9 记"yyjson 唯一 vendored"需补行。

**压缩库裁定（用户已定）：miniz 3.0.2**（MIT 单文件，tdefl/tinfl 全压缩解压 + mz_zip_reader/writer 容器 API + zip64 读取）。让步：tdefl 压缩字节与官方 zlib 不同（测试只断言 roundtrip/crc）；zlib.compress 不支持 wbits=31（gzip 容器归 gzip 模块）。

## 语义决策（定稿）

- `.plz` 判定：sys.path 条目以 `.plz` 结尾（大小写不敏感）且为常规文件 → zip 查找；目录回落普通目录语义。
- **import 三轮探测（FS 与 .plz 同序对称）：`.pyl` → `.plc` → `.pil`**，每轮遍历全部 roots。源码优先；`.plc` 仅在无 `.pyl` 时生效（无 CPython __pycache__ 式新鲜度校验，分发者负责）；点分→`a/b` 后缀映射同构。
- **`.plc` 导入**：`pyl_deserialize_buf`（serial.cpp 重构出的 buffer 变体）取 Proto → 复用 `.pyl` 路径同一段模块包装序列（import.cpp:214-249，仅换编译调用）；循环导入部分初始化语义照旧；版本不匹配/坏 CRC 由既有校验拒绝。strip 版 `.plc` 无行号诊断（quirk）。
- **`.pil`-in-`.plz`**：zip 命中 → 解包缓存目录 → 既有 `import_pil_module`。缓存：默认 `%TEMP%/pylua_plz/`（`PYLUAPLZCACHE` 可覆盖），子目录名 = zip路径+条目+entry-crc 内容散列（内容变即换名），原子写（tmp+rename），跨运行复用；dylib 去重按稳定路径照常。限制记档：`.pil` 依赖 DLL 不从 `.plz` 解析；首导入解包 I/O；杀软可能对临时目录 DLL 敏感；手动 `loadlib()` 仍只收真实路径。
- 包沿用隐式命名空间包（子模块按 `a/b.*` 重走 sys.path，天然兼容 zip）。
- 损坏/加密 `.plz`：存在但解析失败/条目加密 → `EXC_IMPORT` 报错（仿 loadlib :87，不静默跳过）。chunkname = `路径.plz/a/b.pyl|plc`。
- 归档缓存：per-VM 按路径缓存常开 `mz_zip_archive`（持 FILE*），mtime+size 失效重开；VM 销毁 reader_end 全部 + 落魄写态 finalize。条目解压上限 256MB。
- 文件名编码：miniz 原样字节名；UTF-8 flag 按 UTF-8，非 flag 按 ASCII 语义（cp437 高位字符记观察项）。zip64 读取随 miniz 3.x（验收验证）；zip64 写侧不承诺（观察项）。

## 实施步骤

### 1. vendored miniz（third_party/miniz/）

- `miniz.c`+`miniz.h`（3.0.2，github.com/richgel999/miniz）+ `LICENSE`（MIT）+ `README.md`（来源/版本/SHA256/升级流程，仿 yyjson）。优先直接落两文件（~210KB）；安全钩子拦截则回落 release tarball+SHA256。
- `build.sh`：`"$CC_" $OPT -c third_party/miniz/miniz.c -o build/miniz.o`，三产物链接行（:35-37）追加。
- `CMakeLists.txt`：`add_library(miniz STATIC third_party/miniz/miniz.c)` + 链入 pylua。顺手项：yyjson 段（:18-25）改 `file(ARCHIVE_EXTRACT)`，修复已知问题.md:253 的 CMake4 挂。

### 2. zip 桥 + 底座 `src/core/zip.cpp`（新 TU，GLOB 自动编入）

基于 miniz 容器 API，不手写 EOCD/中央目录解析：
- per-VM 状态挂 `VM` 新字段 `void* zip_state`（pyl.h，aio_state/prof pimpl 同款；vm 销毁释放）。
- pyl.h 导出：
  - `char* pyl_zip_read_entry(VM&, zip_path, entry, uint32_t* out_len)` —— 戳校验→`locate_file`→`extract_to_heap`（malloc 返回调用方 free，同 `pyl_read_file` :44 契约）；未命中 nullptr，损坏/加密 `pyl_error`。
  - `bool pyl_zip_locate(VM&, zip_path, entry)` + `char* pyl_zip_extract(VM&, zip_path, entry)`（解包缓存逻辑在此）。
  - zipfile 底座 natives（挂 builtins，`reg_native` 先例 runtime.cpp:1257）：`__zip_stat(path)`（None 或逐条 (name,method,crc,csize,usize,dosdate,dostime) 元组 list）、`__zip_read(path,name)`（bytes|None）、写侧 `__zipw_begin/__zipw_add(path,name,data,method)/__zipw_end`。

### 3. serial.cpp buffer 变体

`pyl_deserialize` 抽出 `Proto* pyl_deserialize_buf(VM&, const uint8_t* buf, size_t sz)`（:441 起解析体原样迁移），文件版变薄壳；pyl.h 导出。零行为变化（CLI 路径回归即证）。

### 4. zlib 原生模块 `src/runtime/zlib_mod.cpp`（新 TU）

`rt_register_zlib(VM&)`（new_module/mod_fn 模式 stdlib.cpp:34-48；`rt_register_stdlib` 尾部调用，先于 prelude 脚本层）：
- `compress(data, level=-1, wbits=15)`：tdefl，15 zlib 头 / −15 raw（CPython 3.11+ 签名；31 报错指向 gzip 模块）。
- `decompress(data, wbits=15)`：15/−15 走 tinfl；31（gzip）/47（auto）桥层 C 处理——gzip 头解析（FEXTRA/FNAME/FCOMMENT/FHCRC 跳过）+ raw inflate + crc32/isize 尾校验（mz_crc32）+ 多成员循环；47 首字节嗅探。
- `crc32`/`adler32`（mz_crc32/mz_adler32，与 CPython 恒等）、`ZLIB_VERSION`（"miniz 3.0.2"，quirk 记档）。
- `zlib.error` 异常类（仿 re，regex.cpp:1402-1421）。bytes 收发 `v_is_byteslike/v_bl_data/v_bl_len` + `pyl_new_bytes`；gc_pin 纪律（json_from_yy stdlib.cpp:903-928 范式）。

### 5. import 挂钩（`src/runtime/import.cpp`）

探测改为三轮（同 roots、同 `rel` 映射，`.plz` root 每轮先走 zip 分支）：
1. `.pyl`：FS `read_file` / zip `pyl_zip_read_entry`。
2. `.plc`（新增，FS+zip 对称）：FS `read_file` / zip 读取 → `pyl_deserialize_buf` → `.pyl` 路径同款模块包装序列（:214-249 换编译为反序列化）。
3. `.pil`：FS `fs::is_regular_file` / zip `pyl_zip_locate`+`pyl_zip_extract` → `import_pil_module`。

### 6. gzip 模块（纯脚本层，prelude）

仿 io（prelude.cpp:1514 IO_SRC、:2577 注册）加 `GZIP_SRC`，over zlib natives：
- `compress(data, compresslevel=9)`：10 字节头（mtime=0、OS=255）+ `zlib.compress(data, level, -15)` + LE crc32 + LE isize。
- `decompress(data)`：`zlib.decompress(data, 31)`。
- `gzip.open(path, 'rb'/'wb')`：rb 读全解压包 BytesIO 轻量 reader（带 name）；wb 缓冲 close 落盘。

### 7. zipfile 模块（脚本层 + zip.cpp 底座）

`ZIPFILE_SRC`（prelude）：`ZipInfo`（filename/file_size/compress_size/compress_type/CRC/date_time，DOS 时间换算在脚本层）；`ZipFile(filename, mode='r')` 读 namelist/infolist/getinfo/read、写 writestr/write/close、`with` 支持；`ZIP_STORED=0/ZIP_DEFLATED=8`；`BadZipFile`。数据文件可读（import 只认 `.pyl/.plc/.pil`）。

### 8. 测试（tests/suite 零注册，277 起；头注释仿 276_loadlib 模板）

- `277_zlib.pyl`：crc32/adler32 已知向量（`b"123456789"`→0xCBF43926/0x091E01DE，CPython 恒真）；各级别 roundtrip；wbits 形态；固定 hex 压缩流解压（CPython 产流 miniz 必解——兼互操作验证）；坏数据→zlib.error。压缩字节不断言。
- `278_gzip.pyl`：固定 hex gzip 流（含 FNAME/FEXTRA 变体）解压、roundtrip、多成员、crc 破坏→error、open 写读循环。
- `279_zipfile.pyl`：运行期 `build/` 建 zip（stored+deflate），namelist/infolist/getinfo/read/with/BadZipFile/KeyError。
- `280_plz_import.pyl`：运行期构建 `build/plz_test/`——① zipfile 写 `lib.plz`（`zmod.pyl`+`pkg/sub.pyl`+`testext.pil`，pil 字节取自 build.sh 产物 `build/testext.pil`，276 同款"自仓库根运行"依赖）；② `subprocess` 调 `build/pyluac -o` 现场产 `zmod_c.plc` 打入第二个 `libc.plz`；③ `sys.path.append` 两归档 → 源码模块、`.pil` 扩展（复用 276 断言）、`.plc` 藏源导入三线断言；④ 另验证 FS 侧纯 `.plc` 目录导入。
- `.out`：CPython 兼容段 `python -X utf8` 生成；特有口径手冻；二进制一律 hex/crc/长度呈现（242_bytes 先例）。

### 9. 文档

- `docs/使用说明.md`：§6 速查表加三行 + §5 `.plz` 导入说明（三种成员、三轮探测序、PYLUAPLZCACHE）；§7 环境变量表加 PYLUAPLZCACHE；suite 计数 73→77。
- `docs/语言规范.md`：§9 :161 查找序改三轮+`.plz`；:164 native 清单加 zlib、:165 脚本库清单加 gzip/zipfile；逐模块 bullet。
- `docs/插件开发.md`：新增"`.pil` 打包进 `.plz`"节（缓存目录、依赖 DLL 限制、首导入开销）。
- `docs/已知问题.md`：顶部 `## ✅ v0.13 新增` 节；🟡 表记限制（无 compressobj/decompressobj、zlib.compress 无 wbits=31、压缩字节与官方 zlib 不同、.plc 无新鲜度校验+版本契约+strip 无行号、zip64 写侧/cp437 观察项、.pil 依赖 DLL/杀软提示）；CMake4 坑条目随修复更新。
- `技术方案.md`：§0.2 D9 补行（miniz 第二 vendored 依赖）；§6.4 `.plc` 节补 import 三轮探测。
- `README.md`：stdlib 清单与套件计数同步。

## 验证

1. `./build.sh` → 四件套（含 build/miniz.o、build/pyluac、build/testext.pil）
2. `./build/pylua --test-suite tests/suite`（77/77）+ `PYLUA_GC_STRESS=1` 全量复跑
3. `./build/tests`（C++ 单测不回归；.plc buffer 重构由 CLI `.plc` 执行路径回归覆盖）
4. cmake configure 在本机 CMake 4.0.3 走通（yyjson 修复验证）
5. 跨工具互读：CPython 生成 .plz → `PYLUAPATH=lib.plz ./build/pylua main.pyl` 与 `sys.path.append` 两通道；反向 PyLua 写的 .plz 由 CPython 读；pyluac 产 .plc 打包与 CLI 直接执行 `pylua x.plc` 双路径对拍；删缓存目录重跑 280 验证解包幂等
6. `./build/pylua tests/doc_audit.pyl`（自仓库根，不回归）