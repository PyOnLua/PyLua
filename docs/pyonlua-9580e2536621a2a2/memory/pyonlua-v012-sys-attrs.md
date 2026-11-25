---
name: pyonlua-v012-sys-attrs
description: v0.12 sys 属性面交付：modules活字典/version_info裁定（🔴2026-11-24改报3.12.16
  推翻3.10.0）/stdin std=3机制/getsizeof相对语义口径/sy_exit硬退出差距；readline_value绕file_stream存量缺口教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 sys 模块属性面轮（2026-11-21，用户清单：modules/version*/platform/stdin/executable/maxsize/byteorder/exit/getsizeof/getdefaultencoding）：

- **sys.modules = vm.modules 活字典**（增删即生效）；platform="win32"/maxsize=2⁶³-1/byteorder 运行期检测/executable=GetModuleFileNameA。
- **🔴 version_info 裁定变更（2026-11-24，随 decimal 轮）**：改报 **3.12.16**（推翻 v0.12 的 3.10.0 与 2026-11-23 复议维持——decimal 对齐基线随之抬至 CPython 3.12；stdlib.cpp version 串+元组+注释、264 注释、两文档行同步）；`sys.pylua_version_info`（(0,14,0) 项目三元组，PyPy 同型）从 PYLUA_VERSION 宏 sscanf 单一来源不变。suite 264 断言用 **CPython 兜底恒真式**（`getattr(sys,'pylua_version_info',None)` 为 None 时打印 True 兜底）→ 两解释器输出恒同，.out 仍可 CPython 再生无需手冻。
- **stdin 机制**：File std=3 + `file_stream` 增 `vm.in ?: stdin`（VM 加 `FILE* in`，null=真 stdin）。
- **getsizeof 口径**：o->size + list/dict 独立 payload（items/entries），标量=8——**与 CPython 数值不同只保证相对语义**（测试用 `getsizeof([0]*100) > getsizeof([])` 式断言）。
- **sy_exit 硬退出**（`exit(code)`）：不可 except SystemExit（差距已记录，真异常类需 ExcKind+prelude+顶层退出码三处，后续可选）；None→0 ✓。
- **🔴连带修复存量缺口**：`file_readline_value` 直用 `f->fp` 绕开 file_stream（std 流读行恒空）——改经 file_stream；**教训：std 流机制扩档（如 stdin）时 grep 全部 f->fp 直用点**。
- **🔴测试期望生成教训**：sys 断言须**跨 CPython 版本恒真**（`version_info < (3,11)` 之类依赖生成机 Python 版本会漂）；`maxsize == 2**63-1` INT64↔BIGINT 跨族相等比较工作正常（pyl_cmp 数值路径）。

**Why:** 库级脚本（logging/socket 等）依赖 sys 属性面自检环境；version_info 报 3.10.0 是兼容性裁定。
**How to apply:** 动 File 流机制先查 file_stream 分派完整性；新 sys 属性的 suite 断言用恒真式。相关：[[pyonlua-v012-gc-p1p4]]（同期）、[[pyonlua-v011-encio]]（std=1/2 机制之源）。
