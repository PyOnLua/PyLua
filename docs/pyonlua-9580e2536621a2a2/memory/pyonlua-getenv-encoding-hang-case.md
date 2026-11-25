---
name: pyonlua-getenv-encoding-hang-case
description: 2026-11-24 开案(plan mode)扩为原生缺陷台账五件：getenv GBK直通+转换层挂死/find-start忽略/find-切片单位不一致/os.stat中文目录报错/IOError⊄OSError——getenv根因已定谳，余在勘察
metadata:
  node_type: memory
  type: project
  originSessionId: sess_cf6879b3-efd9-4013-a283-b40363929f35
---

2026-11-24 开案（plan mode）扩为**原生缺陷台账五件**：①os.getenv 把 CRT ANSI(GBK) 字节原样当 UTF-8 返回 + ②该坏串进路径转换层死循环(挂死不报错) + ③str.find 的 start 参数被忽略 + ④find 返回单位与切片单位不一致 + ⑤os.stat 中文目录报错 + ⑥IOError⊄OSError（用户口径五件=①②合并计一件）。

**①根因已定谳（Explore 完成）**：
- `src/runtime/stdlib.cpp:607-615` os_getenv：CRT `getenv` 原始字节直通 `pyl_str_new`（注册于 :1908）。
- 同族 `os.environ`（make_environ, stdlib.cpp:1586-1616，挂载 :1932-1935）：Windows 用 `GetEnvironmentStringsA()`，ACP 字节同样直通；无 putenv/unsetenv（全仓无 SetEnvironmentVariable）。
- 仓内 ACP→UTF-8 唯一存在=cli/pylua_main.cpp:163-188 `-c` 实参本地 lambda（CP_ACP→UTF16→CP_UTF8），**无核心可复用工具**；其注释明言"fopen 路径层为 ANSI 直通（全仓无 u8→wide 通道），路径位不转"——⑤stat 中文目录报错正源于此架构（UTF-8 字节进 ANSI stat）。
- 其余 CRT getenv 调用者均 ASCII 键（import.cpp:218/prelude.cpp×3/zip.cpp:325 等）。
- u8→wide 现状：仅 dylib.cpp:60-67(LoadLibraryW)、stdlib.cpp:674-683(CreateProcessW) 两处内联 MultiByteToWideChar(CP_UTF8)；codec.cpp win_encode/win_decode(381-421 用 MB_ERR_INVALID_CHARS+IsDBCSLeadByteEx) 是编码层非路径层。
- stdlib/setuptools.pyl:79 注释已承认①（PATH 拆分 isfile 被迫绕行）。

修法方向（待计划）：①getenv/environ 走宽字符环境 API（_wgetenv/GetEnvironmentVariableW）转 UTF-8；②转换层保证前向推进（非法字节→U+FFFD+至少进1字节）；⑤文件 API 层改 u8→wide（_wstat64/_wfopen），牵动"-c 路径位不转"旧裁定需一并翻案；⑥IOError 并入 OSError（CPython3 别名语义）。

**在途勘察（4路未结）**：转换层死循环点定位 / 测试与文档惯例 / str.find 族两件 / stat+IOError 层级。

关联：[[pyonlua-builtin-reflect-eval]]（-c 转换工具与"路径位不转"备注）、[[pyonlua-v011-codecs]]、[[pyonlua-v012-os-stat]]、[[pyonlua-str-slice-utf32-qa]]（切片码点级=④单位对照基准）。
