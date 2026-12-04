# DB 层文档基线改到 CPython 3.15.2 + 修正异常类查找模块名

## Context

项目语义基线已于 2026-12-03 上调到 Python 3.15.2，但 sqlite3/dbapi 的文档与用例头注释仍写 CPython 3.12.8。按你的口径，只要求主要接口兼容，不追行为逐项一致。

本计划做两件事：把文档基线如实改到 3.15.2；按你的确认，把 SQL 错误的异常类查找改回 `db.dbapi`。除此之外不改任何代码、用例输出或 `.out` 基线。

**不在本次范围**：`Connection.autocommit` 属性、`cursor(factory)` 约定、`Row.keys()` 大小写、`connect()` 收 path-like（全仓路径族只收 `str`）、以及各处行为差异——全部只记入已知问题。

## 一、代码修正（唯一一处）

`src/ext/sqlite3/sqlite_core.c` `raise_sqlite`（L399-401）

- L401：`"sqlite3"` → `"db.dbapi"`。
- L399 注释同步：`MemoryError` 走 builtins，其余走 `db.dbapi`（异常类定义处）。

改完后代码与文件头注释、设计文档 §5.2、已知问题 L122 一致，这三处文档不再需要改动。

## 二、`docs/DB-API设计.md`

1. L3 状态块追加一行：对齐基线 CPython 3.15.2（2026-12-04 由 3.12.8 上调；主要接口兼容，差异见已知问题 §3.3）。
2. L472-473 改为：589–591 的输出录制于 CPython 3.12.8；基线上调后未重录；已知行为差异见已知问题 §3.3。
3. 加「实施备注」写明代码现状：
   - §4.2：无 `autocommit` 属性；`cursor(factory)` 本仓约定为 `factory(Cursor) -> 类`（CPython 为 `factory(connection) -> 游标实例`）。
   - §4.4：`keys()` 返回小写列名；`__eq__/__hash__` 只比较值。
   - §4.5：修正 L290-291——序列只收 list/tuple；dict 原样传给原生层；命名占位符配序列按位置绑定。
   - §7 L447：代码兜底为 `OperationalError`（设计表为 `DatabaseError`）。
4. §6 表后加“兼容口径”一段。

## 三、`docs/已知问题.md` §3.3

5. L120 标题补“对齐基线 CPython 3.15.2（主要接口兼容）”。
6. L126 两处 `CPython 3.12` → `3.15.2`，并补“`Row.keys()` 返回小写列名”。
7. L125 的 path-like 条目补一句：全仓路径族均只收 `str`。
8. L129 未实现清单补齐：`Connection.autocommit` 属性、`SQLITE_KEYWORDS`、`register_converter`/`adapt`、`getlimit`/`setlimit`/`getconfig`/`setconfig`/`interrupt`、`PrepareProtocol`/`Blob`。
9. 新增一条“相对 CPython 3.15.2 的行为差异”：`fetchmany(0)`/负值、`arraysize` 负值、命名占位符配序列、`executemany` 后 `lastrowid`、`executescript` 在 `autocommit=False` 下也先 COMMIT、`isolation_level` 非 str 的异常类型、错误码兜底与 `sqlite_errorname` 覆盖面、`description` 为 list、`Binary` 为函数、`del row_factory/text_factory` 不报错、`threadsafety` 为 1、`cursor(factory)` 约定。

## 四、`docs/Python兼容路线图.md`

10. L164 “以后做”去掉 `sqlite3`（已落地）。
11. Phase F 加一句指向已知问题 §3.3。

## 五、仅注释（不改代码与输出）

12. `tests/suite/589_sqlite3_basic.pyl` L2、`590_sqlite3_params_tx.pyl` L3、`591_sqlite3_errors.pyl` L2、`dbapi_compliance.py` L2：`CPython 3.12+` 改为“输出录制于 CPython 3.12.8；语义基线 3.15.2 的差异见已知问题 §3.3”。
13. `src/ext/sqlite3/sqlite_core.c` L431：注释 `CPython 3.12+` → `CPython 3.15.2 同文`。
14. `stdlib/db/dbapi/__init__.pyl` L314：注释 `CPython 同：size <= 0 取完剩余全部` 改为“本仓语义（CPython 3.12 同；3.15 起为 0→[]、负值 ValueError，见已知问题）”。

## 验证

1. 构建：`C:\Tools\Git\bin\bash.exe -lc "./build.sh release"`（重编 `_sqlite3.pil`）。
2. 异常类查找：`./build/pylua -c "from db.drivers.sqlite3 import connect; connect(':memory:').execute('bad')"` 应报 `OperationalError`，不再是 `RuntimeError`。
3. `./build/pylua --test-suite tests/suite` 全过；`./build/tests`；`bash build.sh check`。
4. 对拍核对（只读，用于写准已知问题第 9 条）：`C:\Python\Python315\python.exe`（已确认 3.15.2 final）在 `tests/suite` 下跑 589/590/591 并与各自 `.out` 比对；实跑结果与读源码得出的清单不一致时以实跑为准。

## 风险

- 第 9 条的行为差异目前来自读源码（`C:\Python\Python-3.15.2-src`），未实跑；验证第 4 步会坐实或修正它。
- 589 的 `.out` 仍保留 3.12 语义的两行（`fetchmany 0`/`fetchmany neg` 返回全部行），与 3.15.2 不一致；按本次口径不改，只在文档中说明。