# base64 混合层交付（`__base64` 原生内核 + `stdlib/base64.pyl` 脚本前端）

## Context

PyOnLua 无任何 base64/binascii 设施。按用户裁定分层引入（`__decimal` 2026-11-24 先例同型——"ctypes 同型分层但底座内置"）：

- **核心功能 = C++ 原生内核**：六族编解码热循环落 `src/runtime/base64_mod.cpp`，注册私有模块 `__base64`（双下划线=私有底座，对齐 `__decimal` 命名惯例），挂 `vm_bootstrap`（bootstrap 期注册 → 脚本前端 `import __base64` 缓存命中，embed 形态亦稳）。构建零登记（build.sh `find` + CMake glob 自动收录）。
- **非核心性能部分 = 内置脚本**：公共 API、参数粘合（altchars/validate/casefold/map01/urlsafe/adobe/wrapcol/pad/foldspaces/ignorechars）、str→ASCII 归一、encodebytes 分行、旧式文件接口，落 `stdlib/base64.pyl`。

API 面与语义基准对齐 **CPython 3.12** `Lib/base64.py`（已取源核对：b32 padchars∈{0,1,3,4,6} 校验、b85 解码 '~' 自动补齐、a85 z/y 折叠/adobe 框/`u`×4 哨兵截尾/wrapcol 切块规则、旧式接口整读整写）；z85（3.13）排除。sys 报告版本已为 3.12.16（用户已落地，本轮无涉）。

🔴 脚本层硬约束（已实证当前代码）：bytes 方法面仅 `decode/hex/find/rfind/index/rindex/count/fromhex`——**无 join/replace/upper/translate/startswith/endswith**；粘合用切片比较（`b[-2:] == b'~>'`）、`bytearray +=`（原位 concat）累积、`b'\0' * n` 补零；str 侧 `encode('ascii')` 走 codecs 底座（UnicodeEncodeError ⊂ ValueError）。

## 步骤 1：原生内核 `src/runtime/base64_mod.cpp`（~350 行，样板=zlib_mod.cpp 函数体 + decimal_mod.cpp:1109-1121 注册形状）

- 骨架：`#include "../pyl.h"` + `<cstdint>/<cstring>/<string>`；`namespace pyl { namespace { #define ARG(i) … } }`；头注仿 decimal.pyl/decimal_mod.cpp 措辞（双层构成说明）
- 入参助手：`b_arg_data`（bytes/bytearray 走 `v_is_byteslike`+`v_bl_data/v_bl_len`；str 逐字节验 ASCII 否则 ValueError"string argument should contain only ASCII characters"；其余 TypeError）、`b_opt_bool`（`pyl_truthy`）/`b_opt_int`/可选 bytes 参（kw 覆盖逻辑仿 z_opt_int）
- **10 个内核**（bytes→bytes，选项字节直传入循环——免脚本层全量字节变换）：
  - `b64_encode(data, altchars=None)`：标准表+`=` 填充；altchars 2 字节替换 `+/`（建输出查表）
  - `b64_decode(data, altchars=None, validate=False)`：仿 `binascii.a2b_base64(s, strict_mode=)`——lenient 跳非字母；余 1 字符报 "…cannot be 1 more than a multiple of 4"；坏填充 "Invalid padding"；strict 非字母 "Non-base64 digit found"
  - `b32_encode(data, alphabet)` / `b32_decode(data, alphabet, casefold=False, map01=None)`：alphabet=32B 表参数（前端传 std/hex 两表）；encode 5B→8 字符按 leftover 0/1/2/3/4 补 0/6/4/3/1 个 `=`；decode len%8==0→rstrip `=`→padchars∈{0,1,3,4,6}→扫描中 toupper/map01（`0→O`、`1→指定`）→非法 "Non-base32 digit found"
  - `b16_encode(data)`（大写）/`b16_decode(data, casefold=False)`（"Non-base16 digit found"/奇长 "Odd-length string"）
  - `b85_encode(data)`/`b85_decode(data)`：RFC 1924 表；解码尾自动补 `~` 至 5 倍数；"Bad base85 character at position %d"/"Base85 overflow in hunk starting at byte %d"
  - `a85_encode(data, foldspaces=False)`：表 `!`..`u`；恒折叠全零组 `z`；foldspaces 时 `y`=4 空格；内部 4 补齐按入参长截尾
  - `a85_decode(data, foldspaces=False, ignorechars=b' \t\n\r\v')`：ignorechars 内联跳过；`z`（组间）=4 零字节；尾 `u`×4 哨兵截断；"Ascii85 overflow"/"z inside Ascii85 5-tuple"/"Non-Ascii85 digit found"
- GC 纪律：计算全落 std::string、函数尾单次 `pyl_new_bytes`（trav_check 既定安全形态）；无跨分配点裸指针。错误统一 `pyl_error(vm, EXC_VALUE, "base64: …")`
- `rt_register_base64_core`：照 decimal_mod.cpp:1109-1121（alloc→name=nullptr→globals=nullptr→`Rooted<Module*>`→填充→`dict_set(vm.modules)`），10 内核经自有 `b_mod_fn`（z_mod_fn 同型含 Rooted）挂入；无 error 类

## 步骤 2：脚本前端 `stdlib/base64.pyl`（~170 行）+ embed 登记

- 头注仿 decimal.pyl（双层构成 + 语义对齐要点 + 已知偏差指针）；`import __base64`
- 表常量：`_b32alphabet = b'ABCDEFGHIJKLMNOPQRSTUVWXYZ234567'`、`_b32hexalphabet = b'0123456789ABCDEFGHIJKLMNOPQRSTUV'`
- `_dec(s)` 归一：bytes/bytearray 直通（`type(s) is bytes or type(s) is bytearray`）；str → `try: s.encode('ascii') except ValueError: raise ValueError('string argument should contain only ASCII characters')`；其余 TypeError；`_enc(s)` 同型（encode 侧类型校验）
- **20 个公共函数**：
  - `b64encode(s, altchars=None)`（altchars 校验 byteslike+len2，CPython 裸 assert 改 ValueError）、`b64decode(s, altchars=None, validate=False)`、`standard_b64encode/decode`、`urlsafe_b64encode`（`__base64.b64_encode(s, b'-_')`）/`urlsafe_b64decode`
  - `b32encode`/`b32decode(s, casefold=False, map01=None)`（map01 校验 len1）、`b32hexencode`/`b32hexdecode(s, casefold=False)`、`b16`/`b85` 两对 → 直连内核
  - `a85encode(b, *, foldspaces=False, wrapcol=0, pad=False, adobe=False)`：pad 时 `b + b'\0' * (-len(b)%4)`（预补零与 CPython 内补在 z 折叠路径上语义等价）→ 内核 → adobe 框 → wrapcol>0 时 `max(wrapcol, 2 if adobe else 1)` 切块、末块满长追加空块、`bytearray +=` 拼 `\n`（CPython 3.12 逐语句同型）
  - `a85decode(b, *, foldspaces=False, adobe=False, ignorechars=b' \t\n\r\v')`：adobe 校验尾 `~>`（切片比较）、有 `<~` 前缀去首尾各 2 否则只去尾 2 → 内核
  - `encodebytes(s)`：57 字节分块 `b64_encode + b'\n'` 累加；`decodebytes(s)`：lenient 整缓冲
  - 旧式 `encode(input, output=None)/decode(input, output=None)`：纯脚本 `input.read()`/`output.write()`，output 缺省 `sys.stdout`，返回 None——**原生层零 pyl_call 回调**
- **embed 登记**：`tools/embed_stdlib.py:40` LAZY 表尾加 `"base64"`（🔴 单处，LAZY 无 prelude.cpp 对应物），注释顺手带一句；运行期零登记（import 自然探测 build/Lib）

## 步骤 3：挂接两处

- `src/pyl.h:941` 旁（rt_register_decimal_core 声明后）：`void rt_register_base64_core(VM& vm);`
- `src/runtime/runtime.cpp:2114`（rt_register_decimal_core 后）：`rt_register_base64_core(vm);  // __base64 内核（base64.pyl 前端懒载）`
- 构建零改动。🔴 pyl.h 被改 → 全量重建

## 步骤 4：测试 `tests/suite/326_base64.pyl` + `.out`

- 头注注明 `python -X utf8 326_base64.pyl > 326_base64.out`（本机 CPython 3.12 对拍，与报告版本同源）
- RFC 4648 §10 官方向量：b64/b32/b32hex/b16 各 7 档（""/f/fo/foo/foob/fooba/foobar）
- 全族 roundtrip len 0..33；bytearray 与 ASCII str 入参形态
- urlsafe（含 `+/` 数据）、自定义 altchars、validate 两态（中置垃圾剥离）
- a85 固定向量（`b'\0\0\0\0'→b'z'`、4 空格 foldspaces→`y`）、adobe 框、wrapcol、pad、ignorechars
- encodebytes 76 列换行形状
- 错误路只打印稳定标记（bool），🔴 不打印异常消息/`type(e).__name__`（binascii.Error vs ValueError 两侧不稳）
- `.out` 生成后 LF 归一（`tr -d '\r'`）；🔴 .pyl 用 Write 工具写，禁 heredoc

## 步骤 5：文档

- `docs/使用说明.md` §6 速查表（zipfile 行后）加 `base64` 行：混合层形态、函数面、RFC 4648 对拍（套件 326）、错误=ValueError
- `docs/标准库说明.md`：:9 native 层成员 + `__base64`（base64_mod.cpp）；:11 混合层成员 + base64；:23-24 注册序代码块加 `rt_register_base64_core`；§3.1（14）→（15）加 `__base64` 行（仿 decimal 行双层描述体例）；§3.2（25）→（26）加 base64 行；§3.3 依赖图加 `__base64(编解码内核) ─→ base64`
- `docs/已知问题.md`：base64 小节——偏差：错误直接 ValueError（无 binascii 子模块/error 类，`except ValueError` 两侧恒真）、消息前缀 `base64: `、CPython 裸 assert 参数校验改 ValueError、a85 keyword-only 不强制（双收超集）、旧式接口整读整写、无 memoryview

## 验证

1. `./build.sh`（release 全量重建）+ `./build.sh check`（trav_check + check_ptr_hygiene 两静态门禁）
2. base64 冒烟：`./build/pylua -c "import base64; print(base64.b64encode(b'foobar')); print(base64.urlsafe_b64decode(b'Zm9vYmFy')); print(base64.b32decode(b'MZXW6YTBOI======'))"`
3. 套件：仓库根 `./build/pylua --test-suite tests/suite 2>&1`（🔴 shell 级合流）——全绿（含新增 326）；`PYLUA_GC_STRESS=1` 档复跑
4. embed 门禁：`./build.sh release embed` + `./build/pylua -c "import base64; print(base64.b32encode(b'foo'))"`（新增 stdlib 文件既有纪律：embed 须含 base64.pyl 且懒载回退可用）
5. tests/mod、tests/ext 门禁不受影响；版本冒烟抽查 `sys.version_info[:3] == (3, 12, 16)` 维持不变
