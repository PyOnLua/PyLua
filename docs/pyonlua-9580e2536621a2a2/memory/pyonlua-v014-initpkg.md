---
name: pyonlua-v014-initpkg
description: v0.14 目录包 __init__.pyl 交付 + zip date_time 存量 flaky 修复（A9 误判），含探测序/尾点约定/门禁结论
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3471f912-c81f-4410-836f-c4a5fcdcc269
---

# v0.14 目录包（__init__.pyl）+ zip date_time flaky 修复（2026-11-22 交付）

用户指令"学习 Python 的方式，目录带 __init__.pyl 即模块"，直接实施。

## 目录包终态（src/runtime/import.cpp）

- **五步探测**（原三轮 + 包轮前置，FS/.plz 对称）：① `a/__init__.pyl` ② `a.pyl` ③ `a/__init__.plc` ④ `a.plc` ⑤ `a.pil`（无包形态）。同名**包优先于模块文件**（CPython 惯例）；源码优先（.pyl 全形态先于 .plc）保持。
- **父包先行**：`import a.b` 先真导入 `a`（module_locatable 五形态存在性探测——不 pcall 吞异常，父 __init__ 异常照常上抛=CPython 同）；父不可寻 → ensure_package 空壳回退（旧式子目录模块语义不变，tests/mod 回归通过）。递归父名须 **gc_pin**（递归内多分配点）。
- **相对导入基包 = 包自身**：实现为 `module_name` 尾点约定（`__init__` 编译/加载时 module_name="demo."）——pyl_resolve_import 去末段即得基包，**零 .plc 格式变更**；`.plc` 加载时 module_name 一律重锚（pyluac 恒盖 "__main__" 的存量缺口顺带闭合，.plc 内相对导入与 .pyl 同语义）。
- 新增模块属性：`__file__`（磁盘/归档加载）、`__path__`（仅包）。exec_module_proto 加参注入（入缓存后设置=分配安全）。
- suite 298_initpkg（夹具自产 build/_298_*，含 .plc 包轮 pyluac 现场编译）。

## 🔴 zip date_time 存量 flaky（已修，根因重要）

- v0.13 A9 修复**误判**：miniz 3.1.2 `mz_zip_reader_file_stat` 的 `m_time` **已是 unix time_t**（miniz.c:4328 mz_zip_dos_to_time_t 换算完毕），A9 却按"原样 DOS 位域"二次位域展开 → time_t 位模式当日历字段=随机乱值。
- **flaky 机理**：296 的 hour 检查 `0<=dt[3]<=23` 命中合法值概率 24/32≈75%，且字段值每 ~38 分钟才跳变（同日多次运行相关）→ 交付当日连绿、次日翻红的**假绿 flaky**。
- 修法：zn_stat 还原 localtime 展开（本地历法字段，CPython zip 同为本地时）。
- **教训**：修第三方库语义 bug 前先读 vendored 源码确认字段契约；"概率性通过"的测试（范围断言×垃圾值）是 flaky 温床——位域字段范围断言须配确定性夹具。

## 门禁（2026-11-22）

suite 97/97（96+298）+ tests.exe 154/0 + examples×5 + tests/mod 手工回归全绿；stress：4 轮 2×97/97 全绿 + 2×早期崩（0xc0000005 无 PASS）——与 [[pyonlua-audit-20261121]] poison×294 存量族同签名（基线 33% 显影），非本轮引入。

## 并发会话注意

本轮工作区出现**非本会话**的 stdlib.cpp 改动（venv TAILS 裁掉 lib/python3.10/site-packages 形态）——并发会话在途，**勿动勿提交他人文件**；使用说明.md venv 段"三形态"措辞与之暂不一致，由该会话负责同步。

相关：[[pyonlua-v013-zlib-plz]]（A9 出处）、[[pyonlua-backlog-difficulty]]
