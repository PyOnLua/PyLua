---
name: pyonlua-typing-qa
description: typing 模块构成快照 + @typed 每调用开销实测（2026-11-25）：现状约 12µs/调用，约六成是每次调用重解析注解串；原生仅估算、未实施
metadata:
  node_type: memory
  type: project
  originSessionId: sess_839838c1-3049-4f6e-9db2-b0f3c63f0a13
---

2026-11-25 只读问答（用户两次"仅回答"，未实施任何改动，未产生用户裁定）。

**构成**：`stdlib/typing.pyl` 纯脚本（v0.12，懒载，无原生实现）。`_T` 类型壳 14 个（Any/Optional/Union/Callable/List/Dict/Tuple/Set/FrozenSet/Iterable/Sequence/Mapping/Final/Literal）+ `TypeVar`（仅占位）+ `@typed` 运行时校验 + `cast`（直返 val）。校验器认识 23 个类型名（`_KNOWN`）；未知/自定义类型名恒通过；参数化容器只验外壳不验元素。

**实测**（当时工作区已有的 build/pylua.exe，2026-11-25 03:59 构建；3 个注解参数 int/str/Optional[List[int]] + 返回 int；N=10 万×7 轮取最小；三次进程运行波动约 5%）：

| 变体 | µs/调用 | 相对裸调用 |
|---|---|---|
| 裸调用 | 0.03 | 1× |
| 脚本 `*a, **kw` 透传包装（脚本层下限） | 0.40 | ≈13× |
| 现状 `@typed` | 12.0 | ≈390× |
| 注解串解析加缓存（纯脚本可做） | 4.7 | ≈150× |

- 原生内建调用标定 `abs(i)` ≈ 0.02 µs（脚本单参调用 0.027 µs）→ 原生 `@typed` **估算** 0.05–0.1 µs，未实现未实测。
- `import typing` ≈ 1 µs 一次性（10 次均 0–3 µs）——原生化对 import 无收益。
- 拆分：现状 12 µs 里 ≈7.3 µs（约六成）是 `_tnames` 每次调用重解析注解串（无缓存；`_split_top` 逐字符 `cur += ch`）。

**我的判断（非用户裁定）**：`cast`/类型壳/`TypeVar`/import 原生化零收益，只有 `@typed` 路径有感知。先做纯脚本解析缓存（约 2.6×，零 GC/pin 面）；原生仅当 `@typed` 包裹的函数确在热路径时才值得，且与 [[pyonlua-base64-round]] 所记 2026-11-24 分层裁定（非核心内置走脚本）相悖，须用户拍板；原生新增面还要过 [[pyonlua-gc-safepoint-notneedpin-round]] 的 pin/重入门禁。

**测量环境事实**：无 `time.perf_counter`，只有 `time`/`clock`/`monotonic`（`monotonic` = steady_clock，适用基准）；脚本放 `C:\Temp` 下用 `build/pylua.exe` 直跑可行，脚本目录未生成邻位 `.plc`、`build/Lib` 的 .plc 数不变（不污染仓库）；`build/` 已 gitignore。
