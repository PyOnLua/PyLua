# dbm 键值数据库模块设计及使用说明

本文说明 PyLua 的 `dbm` 键值数据库家族：**通用门面** `dbm` 与四个后端 `dbm.sqlite3`、`dbm.gnu`、`dbm.ndbm`、`dbm.dumb`。面向需要在本地文件上做轻量持久化键值存储、或需要读写既有 CPython `dbm` 数据库文件的脚本作者，以及维护 `.pil` 插件与标准库的开发者。

适用实现：`stdlib/dbm/__init__.pyl`、`stdlib/dbm/dumb.pyl`、`stdlib/dbm/sqlite3.pyl`、`stdlib/dbm/gnu.pyl`、`stdlib/dbm/ndbm.pyl`、`src/ext/dbm/gdbm_core.cpp`（`_gdbm.pil`）、`src/ext/dbm/ndbm_core.cpp`（`_dbm.pil`）、`src/ext/dbm/dbm_common.h`。对应测试：`tests/suite/986_dbm_dumb.pyl`、`987_dbm_sqlite3.pyl`、`988_dbm_whichdb_open.pyl`、`989_dbm_gnu.pyl`、`990_dbm_ndbm.pyl`。

> 一句话理解：
>
> - `dbm` 是**门面**：`open()` 按固定顺序探测可用后端（`dbm.sqlite3` → `dbm.gnu` → `dbm.ndbm` → `dbm.dumb`），`whichdb()` 按磁盘文件特征判定既有库的类型。
> - 四个后端共享同一套映射接口（键与值均为 `bytes`，也接受 `str` 按 UTF-8 编码）；键缺失抛 `KeyError`，底层错误抛各后端的 `OSError` 子类异常。
> - 磁盘格式与 CPython 同名后端一致，四种库文件均可与 CPython 双向互读。`dbm.sqlite3` 与 `dbm.dumb` 为纯脚本；`dbm.gnu` / `dbm.ndbm` 由外置 `.pil` 插件运行期动态加载系统 `libgdbm` / `libgdbm_compat`。

---

## 1. 定位与整体设计

### 1.1 分层职责

| 层 | 位置 | 职责 |
|---|---|---|
| 门面 | `stdlib/dbm/__init__.pyl` | `open` / `whichdb` / `error` / `_names` / `_modules` / `_defaultmod` / `main`（`pylua -m dbm`）；后端探测与格式判定 |
| 纯脚本后端 | `stdlib/dbm/dumb.pyl` | 便携 `dumbdbm`：`.dir` 文本索引 + `.dat` 二进制数据 + `.bak` 备份；含 `reorganize()` |
| 纯脚本后端 | `stdlib/dbm/sqlite3.pyl` | 基于 SQLite 单文件库（表 `Dict(key BLOB UNIQUE NOT NULL, value BLOB NOT NULL)`），复用本仓 `sqlite3` 驱动；含 `reorganize()`（`VACUUM`） |
| 原生后端（gnu） | `stdlib/dbm/gnu.pyl`（`from _gdbm import *`）+ `src/ext/dbm/gdbm_core.cpp` → `build/Lib/_gdbm.pil` | 运行期动态加载系统 `libgdbm`，实现 `_gdbm.open` / `_gdbm.gdbm` 对象与 `_gdbm.error` |
| 原生后端（ndbm） | `stdlib/dbm/ndbm.pyl`（`from _dbm import *`）+ `src/ext/dbm/ndbm_core.cpp` → `build/Lib/_dbm.pil` | 运行期动态加载系统 `libgdbm_compat`（或 Berkeley `libdb` 候选），实现 `_dbm.open` / `_dbm.dbm` 对象、`_dbm.error` 与 `library` |

设计原则：**门面无原生依赖，原生只做薄封装**。`dbm` 本身不引入 C++ 模块；`dbm.sqlite3` 与 `dbm.dumb` 完全用脚本实现，只有读取/写入 GNU dbm 与 BSD ndbm 二进制格式时需要原生插件。`_gdbm.pil` / `_dbm.pil` 与 `_sqlite3.pil` / `_ssl.pil` 同型：**编译期不链接目标库，运行期按候选名动态加载**，因此 `.pil` 可跨平台统一构建，缺库时由模块入口抛 `ImportError`。

### 1.2 后端探测顺序与格式

`dbm._names = ['dbm.sqlite3', 'dbm.gnu', 'dbm.ndbm', 'dbm.dumb']`（与 CPython 3.15 一致）。`dbm.open(file, 'c')` 新建库时选择**首个可导入**的后端；读取既有库时先 `whichdb(file)` 判定类型，再交给对应后端。

| 后端 | 实现 | 磁盘文件 | 依赖 | 典型平台可用性 |
|---|---|---|---|---|
| `dbm.sqlite3` | 纯脚本（本仓 `sqlite3` 驱动） | 单文件 `<base>`（内为 SQLite 数据库，WAL 模式可能附带 `<base>-wal` / `<base>-shm`） | `_sqlite3.pil` + 系统 SQLite 动态库 | 有 `_sqlite3.pil` 与 SQLite 库时可用（本仓默认首选） |
| `dbm.gnu` | `_gdbm.pil` 动态加载 `libgdbm` | 单文件 `<base>` | 系统 `libgdbm.so.6`/`.so`/`.dylib`（Windows 无默认系统库） | Linux/macOS/BSD 常见；Windows 通常不可用 |
| `dbm.ndbm` | `_dbm.pil` 动态加载 `libgdbm_compat` / `libdb` | `<base>.dir` + `<base>.pag`（gdbm_compat；Berkeley DB 可能为 `<base>.db`） | 系统 `libgdbm_compat`（优先）或 `libdb` | Linux/macOS/BSD 常见；Windows 通常不可用 |
| `dbm.dumb` | 纯脚本 | `<base>.dir`（文本索引）+ `<base>.dat`（二进制数据）+ `<base>.bak`（索引备份） | 仅脚本标准库 | 所有平台 |

> 本仓构建完成后 `build/Lib/_sqlite3.pil`、`_gdbm.pil`、`_dbm.pil` 与 `stdlib/dbm/` 随 `build/Lib/` 同步；若运行环境缺少 SQLite 动态库，`dbm.sqlite3` 在 `dbm.open` 探测时导入 `sqlite3` 仍可能成功（驱动惰性检查库），`connect()` 阶段才报错；此时 `dbm.sqlite3` 仍会被视作“可导入”。需要强制兜底时可显式使用 `dbm.dumb.open()` 或 `dbm.gnu.open()`。

### 1.3 文件布局

```
stdlib/dbm/__init__.pyl                 门面（open/whichdb/error/_names/_defaultmod/_modules/main）
stdlib/dbm/dumb.pyl                     dumbdbm 后端 + 专用 .dir 行解析器
stdlib/dbm/sqlite3.pyl                  SQLite 后端（复用现有 sqlite3 驱动）
stdlib/dbm/gnu.pyl                      gnu 转发层（from _gdbm import *）
stdlib/dbm/ndbm.pyl                     ndbm 转发层（from _dbm import *）
src/ext/dbm/dbm_common.h                插件共用：datum 布局、键值/路径参数转换、OSError 形状异常构造
src/ext/dbm/gdbm_core.cpp               _gdbm.pil 源码
src/ext/dbm/ndbm_core.cpp               _dbm.pil 源码
build/Lib/_gdbm.pil                     外置原生插件（ABI v13，C++20 编译 + extern "C" 导出）
build/Lib/_dbm.pil                      外置原生插件（ABI v13）
build/Lib/dbm/                          脚本包副本（随 stdlib/dbm 同步）
```

### 1.4 磁盘格式与 CPython 互操作

| 后端 | 格式要点 | 与 CPython 互读 |
|---|---|---|
| `dbm.sqlite3` | 单文件 SQLite；`SQLite format 3\0` 文件头；表 `Dict(key BLOB UNIQUE NOT NULL, value BLOB NOT NULL)`；`r` 以 `mode=ro&immutable=1` 只读 URI 打开 | 双向互读（CPython 3.13+ `dbm.sqlite3`） |
| `dbm.gnu` | GNU dbm 文件；前 4 字节原生序魔数 `0x13579ace` / `0x13579acd` / `0x13579acf` | 双向互读（系统 libgdbm 版本决定细节） |
| `dbm.ndbm` | gdbm_compat 模拟 ndbm：`.dir` + `.pag` 文件对；也识别 Berkeley `.db` | 双向互读（libgdbm_compat ⇄ CPython `_dbm`） |
| `dbm.dumb` | `.dir` 每行 `"%r, (%d, %d)\n" % (key.decode('Latin-1'), (pos, siz))`；`.dat` 每值按 512 字节对齐存放；`n`/写入时重命名旧索引为 `.bak` | 双向互读（`%r` 转义与读取解析器双向兼容） |

`whichdb(filename)` 判定顺序（与 CPython 3.15 一致）：

1. `<base>.pag` 与 `<base>.dir` 均存在 → `"dbm.ndbm"`；
2. 否则 `<base>.db` 存在且 `ndbm` 可用并能打开 → `"dbm.ndbm"`；
3. 否则 `<base>.dat` 存在且 `<base>.dir` 为空文件或以 `'`/`"` 开头 → `"dbm.dumb"`；
4. 否则读 `<base>` 前 16 字节：`SQLite format 3\0` → `"dbm.sqlite3"`；前 4 字节原生 32 位整数为 gdbm 魔数 → `"dbm.gnu"`；
5. 文件不存在/不可读 → `None`；可读但不足 4 字节或无法识别 → `""`。

---

## 2. 快速上手

### 2.1 默认打开（`dbm.open`）

```python
import os
import dbm

base = 'demo.db'
for suffix in ('', '-wal', '-shm'):
    if os.path.exists(base + suffix):
        os.remove(base + suffix)

with dbm.open(base, 'c') as d:
    d['name'] = 'PyLua'        # str 键/值按 UTF-8 编码存储
    d[b'version'] = b'1.0'     # bytes 键/值按原始字节存储
    print('backend:', dbm.whichdb(base))
    print('keys:', sorted(d.keys()))
    print('name:', d['name'])  # 值始终读回 bytes
    d.reorganize()

with dbm.open(base, 'r') as d:
    print('len:', len(d), 'has version:', b'version' in d)
```

本机实测输出：

```
backend: dbm.sqlite3
keys: [b'name', b'version']
name: b'PyLua'
len: 2 has version: True
```

### 2.2 指定后端

```python
import dbm.dumb

base = 'demo_dumb'
for suffix in ('.dir', '.dat', '.bak'):
    pass  # 自行清理旧文件
with dbm.dumb.open(base, 'n') as d:
    d['k'] = 'v'
    print('dumb:', dbm.whichdb(base), d.keys())
```

本机实测输出：

```
dumb: dbm.dumb [b'k']
```

强制使用 GNU dbm / ndbm（`libgdbm` 缺失的平台会在 `import dbm.gnu` 处抛 `ImportError`）：

```python
import dbm.gnu
with dbm.gnu.open('demo.gdbm', 'c') as d:
    d[b'k'] = b'v'
    print(d.firstkey(), list(d.keys()))

import dbm.ndbm
with dbm.ndbm.open('demo.ndbm', 'c') as d:
    d[b'k'] = b'v'
    print(dbm.ndbm.library, list(d.keys()))
```

### 2.3 `open` 的 flag 语义

| flag | 含义 | 文件不存在时 | 既有文件 |
|---|---|---|---|
| `'r'`（默认） | 只读打开 | `r`/`w` 失败（`dbm.open` 抛 `dbm.error`；后端直接打开抛各自 `error`） | 只读；写/删/重排抛异常 |
| `'w'` | 读写打开既有库 | 失败 | 读写 |
| `'c'` | 不存在则创建，存在则打开 | 创建并读写 | 保留既有数据，读写 |
| `'n'` | 总是新建空库 | 创建并读写 | 清空并重建（`dbm.open` 跳过 `whichdb` 判定） |

`dbm.gnu.open` 额外支持后缀标志（模块属性 `open_flags == "rwcnfsu"`）：`f`（`GDBM_FAST`）、`s`（`GDBM_SYNC`）、`u`（`GDBM_NOLOCK`）。

`dbm.ndbm.open` 与 CPython `_dbm` 一致：接受 `'r'`、`'w'`、`'rw'`（兼容，等价 `w+create`）、`'c'`、`'n'`；其它值抛 `dbm.ndbm.error`（`arg 2 to open should be 'r', 'w', 'c', or 'n'`）。

### 2.4 路径参数

所有后端 `open` 均接受 `str`、`bytes` 与实现 `__fspath__` 的 PathLike（如 `pathlib.Path`、自定义 `FakePath`）：

```python
from pathlib import Path
import dbm

with dbm.open(Path('demo2.db'), 'c') as d:  # 也可传 os.fsencode('demo2.db')
    d[b'k'] = b'v'
```

路径内嵌 NUL 字节时抛 `ValueError('embedded null character')`（`dbm.gnu` / `dbm.ndbm` 插件侧检查；脚本后端由文件层报错）。

---

## 3. 接口参考

### 3.1 `dbm` 门面

| 名称 | 说明 |
|---|---|
| `open(file, flag='r', mode=0o666)` | 打开/创建数据库并返回对应后端对象；`'r'/'w'` 遇不存在文件抛 `error[0]("db file doesn't exist; use 'c' or 'n' flag to create a new db")`；无法判定类型抛 `error[0]("db type could not be determined")`；判定类型对应模块不可用抛 `error[0]("db type is {mod}, but the module is not available")`；全无可用后端抛 `ImportError("no dbm clone found; tried ...")` |
| `whichdb(filename)` | 返回 `None`（不可读）/`""`（不可识别）/`"dbm.sqlite3"`/`"dbm.gnu"`/`"dbm.ndbm"`/`"dbm.dumb"` |
| `error` | CPython 3.14+ 形状：`(class error(Exception), OSError)` 二元组；`except dbm.error:` 可同时捕获 `error[0]` 与 `OSError`；显式抛出用 `dbm.error[0](msg)` |
| `_names` | `['dbm.sqlite3', 'dbm.gnu', 'dbm.ndbm', 'dbm.dumb']` |
| `_modules` | 首次 `open()` 探测后缓存：模块全名 → 已导入模块对象 |
| `_defaultmod` | 首个可用后端模块（`open` 对 `'c'`/`'n'` 新建时使用） |
| `main(argv=None)` | `pylua -m dbm FILE...` 入口：逐文件打印 `<whichdb 结果或 UNKNOWN> <文件名>` |

### 3.2 `dbm.dumb`

`error` 即 `OSError`；`open(file, flag='c', mode=0o666)` 仅支持 `'r'`/`'w'`/`'c'`/`'n'`，其它值抛 `ValueError("Flag must be one of 'r', 'w', 'c', or 'n'")`（`'r'` 为只读，`'w'` 打开既有可写，`'c'` 不存在则创建，`'n'` 先删 `.dir/.dat/.bak` 再重建）。返回 `_Database`（继承 `collections.abc.MutableMapping`）。

| 能力 | 说明 |
|---|---|
| `d[key]` / `d[key] = value` / `del d[key]` | 键值接受 `bytes`；`str` 按 UTF-8 编码；值另外接受 `bytearray`；键 `bytearray` 或非 str/bytes 抛 `TypeError`；缺失/重复删除抛 `KeyError` |
| `key in d` / `len(d)` / `iter(d)` / `d.keys()` / `d.items()` | `keys()` 返回 `list[bytes]`；`__iter__` 即 `iterkeys()`；关闭后均抛 `dumbdbm.error('DBM object has already been closed')` |
| `get` / `setdefault` / `pop` / `popitem` / `clear` / `update` | 来自 `MutableMapping` 默认实现 |
| `close()` / `sync()` | `sync()` 即提交索引（重命名旧 `.dir` 为 `.bak` 并重写 `.dir`）；`close()` 先 commit 再清空状态，幂等；`__del__ = close` 尽力提交（C++/脚本 GC 时机决定，不保证进程退出前一定执行，建议显式 `close()` 或 `with`） |
| `__enter__` / `__exit__` | 退出时 `close()` |
| `reorganize()` | CPython 3.15 新增：按 `.dat` 偏移排序搬运有效值到文件头并 `truncate`，随后重写索引；只读库抛 `error('The database is opened for reading only')` |

`.dir` 行解析：本仓无 `ast` 模块，`dbm/dumb.pyl` 内置 `_parse_dir_line()` 专用解析器，仅接受 `'...', (pos, siz)` 字符串字面量 + 二元整数元组，支持 `\xHH`/`\uHHHH`/`\UHHHHHHHH`/`\n\r\t\a\b\f\v`/八进制/引号/反斜杠转义；任何表达式或其它形状一律 `ValueError`（不执行代码）。写入沿用 CPython `%r` 格式（本仓 `repr` 对 0..255 码点输出与 CPython 逐字符一致）。

### 3.3 `dbm.sqlite3`

`error` 继承 `OSError`；`open(filename, /, flag='r', mode=0o666)` 支持 `'r'/'w'/'c'/'n'`，非法 flag 抛 `ValueError("Flag must be one of 'r', 'w', 'c', or 'n', not ...")`。返回 `_Database`（继承 `MutableMapping`）。

| 能力 | 说明 |
|---|---|
| `d[key]` / `d[key] = value` / `del d[key]` | `key`/`value` 经本仓 `sqlite3` 驱动绑定，`CAST(? AS BLOB)` 落盘为字节（`str` 为 UTF-8 字节）；缺失/删除不存在键抛 `KeyError` |
| `keys()` / `len(d)` / `iter(d)` / `key in d` / `get` / `setdefault` / `clear` / `pop` 等 | `keys()` 返回 `list[bytes]`；`MutableMapping` 默认方法可用 |
| `close()` / `__enter__` / `__exit__` | 关闭后 `_cx = None`；重复 `close()` 幂等 |
| `reorganize()` | 执行 `VACUUM`（3.15 新增）；只读库执行会抛 `dbm.sqlite3.error` |
| `_normalize_uri(path)` | 内部助手：`Path(path).absolute().as_uri()` 后合并连续 `//`，用于构造 `?mode=ro|rw|rwc` URI |
| 关闭/重初始化错误 | 关闭后任何读写/遍历/`len` 抛 `error('DBM object has already been closed')`；对已初始化对象再次调用 `__init__` 抛 `error('DBM object does not support reinitialization')` |
| 事务/日志 | 连接以 `autocommit=True` 打开；可写时尝试 `PRAGMA journal_mode = wal`（失败忽略）；只读 URI 附加 `&immutable=1` 以容忍缺失 wal/shm |

### 3.4 `dbm.gnu` / `_gdbm.pil`

模块属性：`open(filename, flags='r', mode=0o666)`、`error`（`OSError` 子类）、`open_flags = "rwcnfsu"`。模块名 `_gdbm`，对象类型名 `_gdbm.gdbm`。缺 `libgdbm` 时 `import _gdbm`（从而 `import dbm.gnu`）抛 `ImportError`。

| 对象能力 | 说明 |
|---|---|
| `__getitem__` / `__setitem__` / `__delitem__` / `__contains__` | 键值接受 `str`（UTF-8）与 bytes-like（`bytes`/`bytearray`/`memoryview`，按 `s#` 语义）；允许内嵌 NUL；缺失键 `KeyError`；删除不存在键：可写库 `KeyError`，只读库 `_gdbm.error` |
| `__len__` / `__bool__` | 长度缓存（写入/删除/清空/重排后置为未知）；`__bool__` 空库 `False`、非空 `True`；关闭后均抛 `_gdbm.error` |
| `keys()` | 返回 `list[bytes]`（按 gdbm 内部哈希遍历序） |
| `firstkey()` / `nextkey(key)` | 沿 gdbm 遍历序逐键推进；无后继返回 `None` |
| `get(key, default=None)` / `setdefault(key, default=None)` | 遵循 dict 语义；`setdefault` 的缺省 `None` 作为值会抛 `TypeError`（CPython 同） |
| `clear()` | 反复 `firstkey` + 删除直至清空 |
| `sync()` / `reorganize()` | `sync` 刷盘；`reorganize` 压缩文件（失败取 errno 或 `gdbm_strerror(gdbm_errno)`） |
| `close()` / `__enter__` / `__exit__` | 关闭幂等；退出 `with` 时关闭 |

错误：`_gdbm.error` 为 `OSError` 子类；系统调用失败按 `errno` 构造 `[Errno N] <strerror>: '<path>'` 并写 `filename`/`errno` 属性（`open` 缺失文件即此路径，`e.filename == 原路径`）；gdbm 自身错误取 `gdbm_strerror(gdbm_errno)`（无消息回落通用文案）。关闭句柄后所有方法抛 `_gdbm.error('GDBM object has already been closed')`。

### 3.5 `dbm.ndbm` / `_dbm.pil`

模块属性：`open(filename, flags='r', mode=0o666)`、`error`（`OSError` 子类）、`library`（实际加载库名：`"GNU gdbm"`（gdbm_compat）或 `"Berkeley DB"`（libdb））。模块名 `_dbm`，对象类型名 `_dbm.dbm`。缺库时 `import _dbm`（从而 `import dbm.ndbm`）抛 `ImportError`。

| 对象能力 | 说明 |
|---|---|
| `__getitem__` / `__setitem__` / `__delitem__` / `__contains__` | 键值接受 `str`/bytes-like（`__contains__` 与 CPython 同：仅 `str`/`bytes`）；缺失键 `KeyError`；删除失败时只读库抛 `error('cannot delete item from database')`、可写库缺键抛 `KeyError` |
| `__len__` / `__bool__` | 长度按遍历缓存；关闭后抛 `_dbm.error` |
| `keys()` | 返回 `list[bytes]` |
| `get(key, default=None)` | 缺失返回默认值 |
| `setdefault(key, default=b'')` | 缺省默认值 `b''`（CPython 3.15 `_dbm` 同）；已存在返回既有值 bytes，否则 `dbm_store(..., DBM_INSERT)` 后返回默认值（显式传入时返回原参数对象，缺省返回 `b''`） |
| `clear()` / `close()` / `__enter__` / `__exit__` | 同语义；`close` 幂等 |
| 无的方法 | `reorganize` / `firstkey` / `nextkey` / `sync` 不存在（ndbm API 无对应原语，CPython `_dbm.dbm` 同） |

错误：`dbm_error()` 置位时先 `clearerr` 再抛空消息 `_dbm.error('')`（CPython 同）；`dbm_store` 失败抛 `error('cannot add item to database')`；`open` 失败按 errno 构造 OSError 形状并写 `filename`/`errno` 属性（无 errno 时仍带路径信息）。关闭后抛 `_dbm.error('DBM object has already been closed')`。

### 3.6 各后端能力对照

| 能力 | `dbm.dumb` | `dbm.sqlite3` | `dbm.gnu` | `dbm.ndbm` |
|---|---|---|---|---|
| `keys()` | ✅ | ✅ | ✅ | ✅ |
| `__iter__` / `items()` | ✅（`__iter__` = `iterkeys`） | ✅（经 `MutableMapping`） | —（CPython 同：用 `keys()`/`firstkey`） | —（同 CPython） |
| `get` / `setdefault` / `clear` | ✅（Mapping 默认 + 自定义 clear） | ✅（Mapping 默认） | ✅ 原生方法 | ✅ 原生方法 |
| `firstkey` / `nextkey` | — | — | ✅ | — |
| `sync()` | ✅（`_commit`） | — | ✅ | — |
| `reorganize()` | ✅（3.15） | ✅（3.15，`VACUUM`） | ✅ | —（3.15 `_dbm` 无） |
| `__bool__` | ✅（`len`） | ✅（`len`） | ✅ | ✅ |
| 空值 `b''` | ✅ | ✅ | ✅ | ✅（Berkeley DB 不区分空值与缺失，见 `library`） |
| 内嵌 NUL 键/值 | ✅ | ✅（BLOB） | ✅ | ✅ |
| 多进程并发 | 弱（索引读入内存，写入覆盖同名 `.dir`；同 CPython） | SQLite 锁（WAL） | gdbm 文件锁（同进程同时开读+写可能 `EAGAIN`） | ndbm/gdbm 锁 |

---

## 4. 构建与部署

### 4.1 构建

```bash
# 常规构建（已存在的 .pil 默认跳过；新增插件首次构建自动生成）
./build.sh release

# 修改 src/ext/dbm/ 或 ABI 头后强制重编两个插件
PIL=_gdbm,_dbm ./build.sh release

# 全部 .pil 强制重编
PIL=all ./build.sh release
```

- `build.sh`：`PIL_KNOWN` 已登记 `_gdbm`、`_dbm`；两段编译均为 `-shared` 的 C++20 编译，POSIX 链接 `-ldl`（Windows 不链接额外库）。
- `CMakeLists.txt`：新增 `_gdbm`、`_dbm` 两个 `MODULE` target（`PREFIX ""`、`SUFFIX ".pil"`、输出到 `Lib/`、依赖 `stdlib_lib`）。
- `tools/embed_stdlib.py`：`PACKAGES` 已加入 `"dbm"`，内嵌构建（`./build.sh release embed`）会把 `dbm` 包及其子模块一并内嵌；`_gdbm.pil` / `_dbm.pil` 仍为外置文件（`.pil` 不进内嵌表）。

### 4.2 运行期动态库加载

| 插件 | 候选名（按序） | 说明 |
|---|---|---|
| `_gdbm.pil` | `libgdbm.so.6` → `libgdbm.so` → `libgdbm.dylib`；Windows：`.pil` 同目录/可执行同目录 `gdbm.dll` → `libgdbm.dll` → 系统搜索序 | 所需符号：`gdbm_open/close/fetch/store/delete/exists/firstkey/nextkey/reorganize/sync/strerror`；可选：`gdbm_count`（≥1.11，长度快路径）、`gdbm_errno_location`（现代库）或 `gdbm_errno` 变量（旧库） |
| `_dbm.pil` | `libgdbm_compat.so.4` → `libgdbm_compat.so` → `libgdbm_compat.dylib` → `libdb-6.2.so` → `libdb-5.3.so` → `libdb.so` → `libdb.dylib`；Windows：`ndbm.dll` → `gdbm_compat.dll` | 逐候选验证全套 `dbm_open/close/fetch/store/delete/firstkey/nextkey/error/clearerr` 符号齐全；Berkeley `libdb` 通常不导出 `dbm_*` 兼容符号，验证失败会自动回落 |

库句柄在进程内常驻不卸载；首次加载用 `std::call_once` 串行化（同进程多 VM 线程安全）。插件类函数自身不含跨调用可变全局状态（仅只读函数表），可被多 VM 同时加载。

### 4.3 平台差异

| 平台 | `dbm.sqlite3` | `dbm.gnu` | `dbm.ndbm` | `dbm.dumb` |
|---|---|---|---|---|
| Linux（本机实测：gdbm 1.26） | ✅（需 `_sqlite3.pil` + 系统 SQLite） | ✅（`libgdbm.so.6`） | ✅（`libgdbm_compat.so.4`，`.dir/.pag`） | ✅ |
| macOS | ✅ | ✅（`libgdbm.dylib` 若已安装） | ✅（`libgdbm_compat.dylib` 若已安装） | ✅ |
| Windows（默认构建） | ✅（需 `sqlite3.dll` 或系统 winsqlite3） | ❌（无系统 gdbm；部署 `gdbm.dll` 到 `Lib/` 可用） | ❌（同上，部署 `gdbm_compat`/`ndbm` DLL） | ✅ |

缺库时 `import dbm.gnu` / `import dbm.ndbm` 抛 `ImportError`，`dbm.open` 的探测循环自动跳过该后端，行为与 CPython 在 Windows 上一致。

---

## 5. 限制与偏差

1. **默认后端为 `dbm.sqlite3`**：与 CPython 3.15 的探测顺序一致。本仓 `sqlite3` 依赖外置 `_sqlite3.pil` 与系统 SQLite 动态库；若部署环境未提供 SQLite，`dbm.open(..., 'c')` 会在连接阶段报错而不是自动退到 `dbm.gnu`/`dbm.dumb`（与 CPython 上 `sqlite3` 已编译但运行期库缺失的情况类似）。需要可移植兜底时显式调用 `dbm.dumb.open()`。
2. **`shelve` 未移植**：`shelve` 依赖 `pickle`，本仓明确不实现 pickle/marshal；CPython 3.15 的 `shelve` 已支持自定义 `serializer`/`deserializer`，后续可基于本仓 `serialize` 单独立项。
3. **`dbm.dumb` 的仓内适配**：
   - 无 `ast` 模块 → `.dir` 行用 `dbm/dumb.pyl` 内专用字面量解析器（仅接受字符串 + 二元整数元组，非字面量抛 `ValueError`，不执行代码）；
   - 无 `os.unlink` 别名 → 内部改用 `os.remove`；
   - 无 `os.umask` → `open(..., mode)` 的创建模式不做 umask 裁剪（CPython 用 umask 掩码后传给 `chmod`），在默认 umask 下行为一致；
   - 路径统一按 `str` 处理（入口 bytes/PathLike 经 `_to_path()` 按 UTF-8/surrogateescape 规整）；
   - 依赖 `io.open` 的文本 `Latin-1` 编解码与二进制 `rb+` 的 `seek`/`truncate`（已实测可用）。
4. **`dbm.gnu` 动态加载差异**：
   - 不编译期依赖 `gdbm.h`：标志常量按 gdbm ABI 固定值（`GDBM_READER=0/WRITER=1/WRCREAT=2/NEWDB=3`，`FAST=0x10/SYNC=0x20/NOLOCK=0x40`，`INSERT=0/REPLACE=1`，`ITEM_NOT_FOUND=15`）；不导出 `_GDBM_VERSION`（CPython 在编译期由头文件版本定义；本仓运行期不读取版本宏）；
   - `gdbm_count` 缺失（老库）时 `len()` 回退遍历计数；
   - `gdbm_errno` 现代库经 `gdbm_errno_location()` 取得，老库回退导出的 `gdbm_errno` 变量；
   - `gdbm_fetch`/`firstkey`/`nextkey` 返回的 `dptr` 拷贝后由 `std::free` 释放（同 CPython；Windows 若用不同 CRT 构建的 `gdbm.dll` 存在跨 CRT 释放风险，默认无系统库，仅部署自建 DLL 时需同 CRT）；
   - 同进程同时持有同一库的写句柄与读句柄会触发 gdbm 文件锁 `EAGAIN`（同 CPython，非缺陷）。
5. **`dbm.ndbm` 动态加载差异**：
   - `library` 按实际加载候选库名给出（`libgdbm_compat*` → `"GNU gdbm"`；`libdb*` → `"Berkeley DB"`）；
   - fetch/firstkey/nextkey 返回的 datum 由库持有（如 gdbm_compat 的 `DBM` 内部缓冲），拷贝后不释放（同 CPython）；
   - Berkeley DB 不区分空值与缺失键（`empty-value` 行为随 `library`，同 CPython 测试跳过口径）；
   - 无 `reorganize`/`firstkey`/`nextkey`/`sync`（3.15 `_dbm` 方法表如此）。
6. **`dbm.sqlite3` 适配**：
   - 路径经 `_to_str()` 规整（仓内 `os.fsdecode(Path)` 不返回 `str`，直接用会导致 `Path` 传入文件层失败）；
   - `keys()` 通过 `list(super().keys())` 返回 `list`；关闭后/重初始化错误文案与 CPython 一致；
   - `sqlite3` 驱动未实现的扩展能力（如 `sqlite3` 聚合/窗口、authorizer）不在本模块依赖范围。
7. **`dbm.error` 为二元组**：`dbm.error = (error, OSError)`（CPython 3.14+ 语义），因此 `except dbm.error:` 可用，但 `issubclass(dbm.error, Exception)` 不成立；需要类对象时用 `dbm.error[0]` 或后端模块的 `error`。
8. **`pylua -m dbm`** 以本仓 `main()` 约定提供（打印 `whichdb` 结果），不再是 CPython 的 `if __name__ == "__main__"` 分支；行为结果一致。
9. **函数注释与文件头**：`#` 头注释记录移植基线与仓内偏差；源码 docstring 保留 CPython 原文以便对齐。

---

## 6. 测试与验证

### 6.1 回归用例

| 用例 | 覆盖 |
|---|---|
| `986_dbm_dumb.pyl` | 创建/flags/非法 flag/缺失文件、CRUD（含 bytearray 值、Unicode 键、二进制键、空值）、持久化与 `c`/`n` 语义、换行兼容、`sync`/`close`/关闭后全操作面、`reorganize`（落盘偏移与只读拒绝）、只读写入/删除拒绝、`.dir` 文本格式断言、解析器转义（单/双引号、`\xe9`、`\\`、`\t`）、拒绝表达式注入（不执行代码、抛 `ValueError`）、`Path`/`bytes`/`FakePath`/非 ASCII 文件名路径、覆写/删除循环 |
| `987_dbm_sqlite3.pyl` | `_normalize_uri` 三组数据、`r/w/c/n` 打开语义与缺失报错、非法 flag、CRUD/get/setdefault/items/KeyError、str→UTF-8 BLOB 编码、持久化、关闭后全操作面与重初始化 `error`、只读写删/重排拒绝、`reorganize`（VACUUM）与只读拒绝、路径形态与 `SQLite format 3\0` 文件头、context manager |
| `988_dbm_whichdb_open.pyl` | `_names` 顺序、`error` 二元组与 `except dbm.error` 捕获、`whichdb` 对不存在/空/短/未知文件/三类魔数/`.pag+.dir`/`.dat+.dir`/空 `.dir`/真实四后端库的判定与优先级、`dbm.open` 的 `r/w/c/n` 语义与错误文案、默认后端 `dbm.sqlite3`、既有 dumb/gnu/ndbm 库经 `dbm.open` 打开、非法内容文件 `c` 报错与 `n` 重建、`bytes`/`Path`/`FakePath` 路径、`_defaultmod`/`_modules` |
| `989_dbm_gnu.pyl` | `dbm.gnu` 类型/属性/`open_flags`、全部标准模式 + `f/s/u` 后缀组合、非法首字符/后缀报错、打开缺失文件错误与 `filename` 属性、CRUD/`get`/`setdefault`/`clear`/空值/Unicode/二进制/NUL 键、`keys` 与 `firstkey`/`nextkey` 遍历一致、只读写删/只读清空/只读重排拒绝、关闭后全操作面错误文案、context manager、`reorganize` 文件收缩、路径形态与非 ASCII 文件名 |
| `990_dbm_ndbm.pyl` | `dbm.ndbm` 类型/`library`/方法集合（无 `reorganize`/`firstkey`/`nextkey`/`sync`）、`r/rw/w/n/c` 模式与非法 flag、打开缺失文件错误与 `filename` 属性、CRUD/空值语义、`get`/`setdefault`（缺省 `b''`）/`clear`、Unicode/二进制/NUL 键、只读写删拒绝、关闭后全操作面错误文案、context manager、路径形态句柄文件存在与非 ASCII 文件名 |

跨平台归一：`989`/`990` 在库缺失平台（Windows 默认）捕获 `ImportError` 后跳过功能检查，仍按同一套固定标签输出（保持 `ok`），与 POSIX 侧完整断言输出的 `.out` 逐行一致；`986`/`987`/`988` 为平台无关逻辑。

### 6.2 与 CPython 双向互读验证

在开发机（Linux，CPython 3.14.10 含 `dbm.sqlite3/dumb/gnu/ndbm` 模块）手工执行：

1. PyLua 写入 `dbm.dumb`、`dbm.sqlite3`、`dbm.gnu`、`dbm.ndbm` 库（含 Unicode 键、二进制 `\xbd`、NUL 键），CPython `dbm.whichdb` 判定一致并读取全部键值；
2. CPython 写入四类库，PyLua `dbm.whichdb` 判定一致并读取全部键值（含 NUL 键）。

四类库文件均双向互通（格式与 CPython 同名后端兼容）。

### 6.3 运行方式

```bash
# 仅跑 dbm 用例
PYLUA_SUITE_ONLY=986_dbm,987_dbm,988_dbm,989_dbm,990_dbm ./build/pylua --test-suite tests/suite

# GC 压力与毒化
PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 \
  PYLUA_SUITE_ONLY=986_dbm,987_dbm,988_dbm,989_dbm,990_dbm ./build/pylua --test-suite tests/suite

# 静态门禁
./build.sh check
```

> 说明：`PYLUA_GC_STRESS=1` 下脚本模块导入与大量分配会显著变慢（`dbm.dumb` 等脚本用例耗时可达数十秒至数分钟），属压力档正常现象，不是死循环。

### 6.4 原生插件实现要点（维护者参考）

- 两插件共用 `src/ext/dbm/dbm_common.h`：`dbm_datum`、`value_to_bytes`（`str` UTF-8 / bytes-like 缓冲区按 `s#` 语义）、`value_to_path`（`str`/`bytes`/`__fspath__`，内嵌 NUL 抛 `ValueError`）、`errno_message`、`raise_error`（构造 `<module>.error` 实例并写 `filename`/`errno` 属性后 `raise_value`）、`hook_guard`/`value_guard` 异常边界。
- ABI v13 纪律：`raise*` 非抛出（登记 pending 后返回哨兵）；所有 `extern "C"` 入口 `try/catch(...)` 兜底；对象句柄归 `unique_ptr` 属主 + `pyl_obj_hooks.free` 只关闭 C 句柄不触碰 VM API；`new_object_protected` 失败由属主析构关闭；钩子内长循环用 `temp_mark`/`temp_release` 逐轮回收临时句柄；`getitem`/`delitem` 未命中返回 `*err=1`/非零由宿主统一抛 `KeyError(repr(key))`。
- 对象类型名：`_gdbm.gdbm`（`__module__="_gdbm"`, `__name__="gdbm"`）、`_dbm.dbm`（`__module__="_dbm"`, `__name__="dbm"`）；`__enter__`/`__exit__` 走 v13 `enter`/`exit` 钩子（`enter` 返回 `api->self_value`，`exit` 关闭句柄并返回 0）。
- 错误类由 `new_exception_type(vm, "_gdbm"|"_dbm", "error", builtins.OSError)` 创建并经 `module_set` 导出，模块注册后 `new_exception` 按模块名查得该类。

---

## 7. 参考

- 接口基线：CPython 3.15.2 `Lib/dbm/__init__.py`、`Lib/dbm/dumb.py`、`Lib/dbm/sqlite3.py`、`Lib/dbm/gnu.py`、`Lib/dbm/ndbm.py`、`Modules/_gdbmmodule.c`、`Modules/_dbmmodule.c`。
- 相关文档：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[Python兼容路线图](../Python兼容路线图.md)、[使用说明](../使用说明.md)、[插件开发指南](../插件开发.md)、[sqlite3 模块使用说明](sqlite3.md)、[DB-API 设计](../DB-API设计.md)。
