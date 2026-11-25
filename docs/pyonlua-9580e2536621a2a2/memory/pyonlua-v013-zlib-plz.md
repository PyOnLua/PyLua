---
name: pyonlua-v013-zlib-plz
description: v0.13 zlib/gzip/zipfile + .plz 归档 import 交付记录与 miniz 集成教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e66d30c6-649e-4ad6-a839-c1dcfbb029ca
---

✅ v0.13 交付（2026-11-21，分支 pyasyncio）：**miniz 3.1.2 为第二 vendored 依赖**（D9 补行）——zlib 模块（native；compress wbits 9..15/-15..-9/25..31、decompress 31=gzip/47=auto 仅辨 gzip·zlib、crc32/adler32 与 CPython 恒等、zlib.error）+ gzip/zipfile 脚本层（prelude GZIP_SRC/ZIPFILE_SRC over `__zip_*`/`__zipw_*` 底座，core/zip.cpp）+ **.plz 归档当 sys.path 库路径**：import 三轮探测 `.pyl→.plc→.pil`（FS 与归档对称同序；`.plc` 为新增可导入形态=藏源分发，`pyl_deserialize_buf` 内存源；`.pil`-in-.plz 经解包缓存 `PYLUAPLZCACHE`/`%TEMP%/pylua_plz` 转真实路径——超越 CPython zipimport）。suite 77/77×双档+单测 147；277-279 期望输出 CPython 3.12 对拍（278/279 逐行一致、277 仅 ZLIB_VERSION 手冻）、280 特有口径手冻。

🔴 教训（复用必读）：
1. **mz_zip_archive 内部 state 持指回宿主结构体的回指针（m_pZip）**——读者必须在 map 节点内**原地** init_file；栈上 init 再拷入 map=回指针悬空（central dir 首读幸存、后续 extract 经回指针读错 FILE* 报 "file read failed"）。writer 用 new 堆分配无此问题。
2. **miniz 写句柄与读句柄同文件不共存**（纯 C 实证 "file open failed"）——zn_wbegin 须先释放同路径常开读者；ZipFile.close() 须 `__zip_close`（否则 Windows 下 os.remove 挡删除——import 侧导入后句柄仍持开至 VM 销毁，已记 quirk）。
3. **prelude 脚本模块方法体内裸调用与模块级函数同名的内建（gzip.open×open）→ 无限互递归，TCO 复用帧=挂死而非爆栈**（深递归回溯 rva 重复帧是识别特征）。惯用法：模块顶部 `_bopen = open` capture（CPython gzip.py 同款 _builtin_open）。
4. CPython 对齐细节：writestr 缺省 **ZIP_STORED**（非 DEFLATED）；write() **保留相对目录**（非 basename）；close 后 namelist/getinfo 走缓存不报错（仅内容读查 fp）；读模式写操作=**ValueError**（非 IOError）；decompress 的 wbits **不做预校验**（非法值也是 zlib.error 类）——compress 的 wbits 才是区间 9..15/-15..-9/25..31。
5. CMake：静态库与可执行**同名冲突**（add_library(pylua)+add_executable(pylua)——库改名 pylua_core）；`file(ARCHIVE_EXTRACT)` 替代 `cmake -E tar --strip-components` 修 CMake4 配置期；MSVC 编译存量不兼容（vm.cpp 百错级，代码从未面向 MSVC）——build.sh 仍为权威。
6. miniz 取材：**必须用 GitHub release 资产**（合并版两文件 322KB+71KB）；tag/codeload 归档的根 miniz.c 是分文件形态非合并版。

遗留观察项：zip64 写侧不承诺（读取随 miniz 3.x 未实测 >4GB）、cp437 条目名、zlib 底座不强制窗口上限（wbits<15 的流 CPython 报错 PyLua 可解）、POSIX 侧 PYLUAPLZCACHE 未实测。关联 [[pyonlua-loadlib-plan]]（.pil 通道）、[[pyonlua-v012-syspath-venv]]（sys.path 真数据源）。
