# logging 日志模块设计及使用说明

> 范围：PyOnLua 的 `logging` 日志子系统——级别、`LogRecord`、`Formatter`、`Logger` 层级与传播、`StreamHandler`/`FileHandler`/`RotatingFileHandler`/`WatchedFileHandler`/`TimedRotatingFileHandler`/`MemoryHandler`/`NullHandler`、`logging.handlers` 兼容模块与 `basicConfig`/`shutdown`。
> 口径：**纯脚本、主要接口兼容**；不实现 CPython `logging` 的全部扩展（filters、LoggerAdapter、配置字典、异步/网络 handler 等），偏差见 §5。
> 主要源码：`stdlib/logging.pyl`（全部实现；`logging.handlers` 为同文件内构造的 `types.ModuleType('logging.handlers')` 别名）。
> 回归用例：`tests/suite/256_logging.pyl`、`501_remaining_audit_fixes.pyl`、`544_logging.pyl`、`574_logging_handlers.pyl`、`633_stdlib_io_log_argparse.pyl`、`699_stdlib_p1_fixes.pyl`、`761_audit_stdlib_io.pyl`、`791_audit_stdlib_more.pyl`、`794_audit_stdlib_time_roll.pyl`。
> 相关：[contextlib 模块](contextlib.md)、[functools 模块](functools.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)。

---

## 1. 定位与设计

### 1.1 分层与组成

```text
业务代码
  ├─ logging.getLogger(name) → Logger（层级树 + 传播）
  ├─ Logger.debug/info/warning/error/critical/exception/log(...)
  │     └─ 构造 LogRecord → 调用 handler.handle(record)
  ├─ Handler 子类（按级别过滤后 emit）
  │     ├─ StreamHandler → stream.write(format(record) + '\n')
  │     ├─ FileHandler / RotatingFileHandler / WatchedFileHandler / TimedRotatingFileHandler
  │     ├─ MemoryHandler → 缓冲后转发到 target.handle
  │     └─ NullHandler（库代码占位）
  └─ Formatter（格式化字段、时间、异常栈）
        ▼
stdlib/logging.pyl（纯脚本，无原生内核）
  ├─ 级别常量/映射：CRITICAL/ERROR/WARNING/INFO/DEBUG/NOTSET、getLevelName、_checkLevel
  ├─ LogRecord / Formatter / Handler / Logger
  ├─ 各 Handler 实现
  ├─ basicConfig / getLogger / shutdown
  └─ logging.handlers = types.ModuleType('logging.handlers')（同文件内注册到 sys.modules）
        ▼
sys / os / time / traceback / types 等脚本标准库
```

- **纯脚本实现**：`logging` 没有对应的 C++ 原生模块，也不依赖外置 `.pil`；全部类与函数在 `stdlib/logging.pyl` 中。
- **日志数据流**：`Logger` 方法先按有效级别过滤，再创建 `LogRecord`；`Logger._callHandlers` 沿当前 logger → 父 logger 向上调用各 handler（直到 `propagate=False`）；每个 `Handler.handle` 按自身 `level` 再过滤，然后 `emit(record)`；`Handler.format` 使用绑定 `Formatter`（无则使用模块默认 `_default_formatter`）。
- **`logging.handlers` 兼容层**：CPython 把多数 handler 放在 `logging.handlers` 子模块；本仓把 `Handler`、`StreamHandler`、`FileHandler`、`NullHandler`、`RotatingFileHandler`、`WatchedFileHandler`、`TimedRotatingFileHandler`、`MemoryHandler` 挂到合成的 `logging.handlers` 模块上，同时这些类也在顶层 `logging` 可用。
- **状态归属**：`_root`、`_registry`（logger 名 → `Logger`）、`_default_formatter`、`raiseExceptions` 都是当前 VM 的模块级状态；每个 VM 独立。handler/stream/文件句柄归属创建它的 VM，不可跨 VM 线程共享；无锁，按单 VM 线程模型使用。
- **线程/进程字段**：`LogRecord.thread` 恒为 `0`（本仓无共享堆线程）；`LogRecord.process` 取 `os.getpid()`；日志调用本身不跨线程调度。

### 1.2 能力边界

- **已支持**：级别与有效级别、`getLogger` 层级与传播、`Logger` 六个级别方法 + `log`/`exception`、`LogRecord`、`Formatter`（`%` 映射格式、`datefmt`、异常栈）、`Handler` 基类与 `handleError`、`StreamHandler`、`FileHandler`、`RotatingFileHandler`、`NullHandler`、`WatchedFileHandler`、`TimedRotatingFileHandler`、`MemoryHandler`、`basicConfig`、`shutdown`、`logging.handlers` 别名。
- **未提供**：模块级 `logging.debug/info/warning/error/critical/exception/log`；`Logger.warn/fatal`；`Filter` 与 `addFilter`/`removeFilter`；`LoggerAdapter`；`addLevelName`；`setLoggerClass`；`makeLogRecord`；`captureWarnings`；`getLevelNamesMapping`；`logging.config`；`QueueHandler`/`QueueListener`/`SocketHandler`/`SysLogHandler`/`HTTPHandler`/`SMTPHandler`/`NTEventLogHandler`/`BufferingHandler` 等；`Formatter(style=..., validate=..., defaults=...)`；`FileHandler(delay=..., errors=...)`。
- **行为偏差**：`basicConfig(format=None)` 使用 `Formatter(None)`，默认只输出 `%(message)s`（不是 CPython 的 `%(levelname)s:%(name)s:%(message)s`）；`Handler.handle` 会捕获 emit/format 异常（`RecursionError` 除外）并交给 `handleError`，`raiseExceptions=True` 只打印 traceback、不重新抛出；`WatchedFileHandler`/`TimedRotatingFileHandler` 接受 `delay` 但立即打开文件；`TimedRotatingFileHandler` 接受 `atTime` 但未使用，`utc` 仅影响 `W` 模式星期计算；`WatchedFileHandler` 在 Windows 用 `mtime+size` 判变化（无 inode）；`MemoryHandler` 无 `shouldFlush`；`StreamHandler` 固定 `'\n'` 终止符。

---

## 2. 设计细节

### 2.1 级别模型

```text
CRITICAL=50, ERROR=40, WARNING=30, INFO=20, DEBUG=10, NOTSET=0
```

- `getLevelName(lv)`：整数查 `_LEVEL_NAMES`，未知返回 `'Level %d'`；字符串按大写查 `_LEVEL_NUMBERS`（支持 `FATAL`→`CRITICAL`、`WARN`→`WARNING`），未知返回 `'Level %s'`。
- `_checkLevel(level)`：`int` 原样返回（`bool` 也是 `int`）；`str` 按大小写不敏感映射，未知抛 `ValueError('Unknown level: ...')`；其他类型抛 `TypeError`。
- `Logger.setLevel`/`Handler.setLevel` 都通过 `_checkLevel` 接受整数或级别名；`Logger.log(level, ...)` 要求 `level` 为 `int`（否则 `TypeError('Logger.log() level must be an int, not ...')`）。
- `Logger.getEffectiveLevel()`：沿 `parent` 向上找第一个 `level != NOTSET`；都没有返回 `WARNING`（30）。根 logger 初始 `level=NOTSET`，因此未配置时有效级别为 `WARNING`。
- `Logger.isEnabledFor(lv)`：`lv >= getEffectiveLevel()`；`Logger.debug/info/...` 在构造记录前先做此判断。

### 2.2 `LogRecord` 与 `Formatter`

#### `LogRecord`

```python
LogRecord(name, level, pathname, lineno, msg, args, exc_info,
          func=None, sinfo=None)
```

- 字段：`name`、`levelno`、`levelname`、`msg`、`args`（空值归一为 `()`）、`created`、`relativeCreated`、`lt`、`msecs`、`asctime`、`pathname`、`filename`、`module`、`lineno`、`funcName`、`exc_info`、`exc_text`、`stack_info`、`process`、`thread`（恒 `0`）。
- `filename` 从 `pathname` 的最后一个 `/` 或 `\` 截取；`module` 为去掉最后一个 `.` 后缀的文件名；`lineno` 缺失为 0；`funcName` 保留传入值；`asctime` 默认 `YYYY-MM-DD HH:MM:SS,mmm`。
- `message` 惰性求值：`LogRecord.__getattr__('message')` 调用 `getMessage()`；`Formatter.format` 会显式写入 `record.message`。
- `getMessage()`：先 `str(msg)`；若 `args` 为空直接返回；若 `args` 是单元素且该元素为 `dict`，按 `%(key)...` 映射格式化；否则 `msg % tuple(args)`（`msg` 支持普通 `%s/%d` 等位置格式化）。

#### `Formatter`

```python
Formatter(fmt=None, datefmt=None)
```

- `fmt` 缺省为 `'%(message)s'`；只支持 `%(key)[flags][width][.precision]type` 映射风格与 `%%`（字面 `%`）；未知 key 原样保留，不抛错；普通 `%s` 等位置占位不会按映射展开。
- 支持的类型字符：`d i o u x X e E f F g G c r s`；支持 `- + 空格 # 0` 标志、宽度、精度（`633_stdlib_io_log_argparse.pyl` 覆盖 `%(levelname)-8s`）。
- 默认 `datefmt=None`：`formatTime` 输出 `YYYY-MM-DD HH:MM:SS,mmm`（本地时间，毫秒来自 `record.created`）；指定 `datefmt` 时用 `time.strftime(datefmt, localtime(record.created))`。
- `format(record)`：
  - 若 `record.exc_info` 存在且 `record.exc_text` 为空，调用 `formatException` 生成 `Traceback (most recent call last):\n...` 并缓存到 `record.exc_text`；
  - 写入 `record.message`，构造字段映射（`message`、`levelname`、`levelno`、`asctime`、`module`、`filename`、`pathname`、`lineno`、`funcName`、`created`、`relativeCreated`、`msecs`、`process`、`thread`、`exc_text`、`stack_info` 等）；
  - 格式化 `fmt`；若 `exc_text` 非空，必要时补换行后追加异常栈。
- `formatException(ei)` 使用 `traceback.format_exception(ei[0], ei[1], ei[2])`；`stack_info` 只有被格式串引用时才出现在输出中。

### 2.3 `Logger`、注册表与传播

- `getLogger(name=None)`：`None`/`''`/`'root'` 返回根 logger；其他名字按 `_registry` 缓存；首次创建时按最后一个 `.` 建立父 logger（`getLogger(name[:dot])` 或 root）并写入 `parent`；`_registry` 初始含 `{'root': _root}`。
- `Logger` 字段：`name`、`level`（初始 `NOTSET`）、`handlers`（列表，公开可直接赋值）、`parent`、`propagate`（默认 `True`）。
- `addHandler(h)` 去重添加；`removeHandler(h)` 移除；`setLevel` 校验级别；`getEffectiveLevel` 沿父链；`isEnabledFor` 过滤。
- `Logger._log(lv, msg, args, exc_info=None, extra=None, stack_info=None, stacklevel=1)`：
  - 未启用直接返回；
  - `exc_info is True` 时取 `sys.exc_info()`；
  - 用 `sys._getframeinfo(stacklevel + 1)` 获取调用方文件/行号/函数名（失败回退 `('<unknown>', 0, None, None)`）；
  - 构造 `LogRecord`，`extra` 中的键通过 `setattr(rec, k, v)` 附加到记录；
  - 调用 `_callHandlers(rec)`。
- `_callHandlers(rec)`：从当前 logger 向上遍历，依次调用每层 `handlers` 的 `handle(rec)`；遇到 `propagate=False` 停止；父 logger 的 handler 级别也会过滤。
- 便捷方法：`debug/info/warning/error/critical` 调用 `_log`；`exception` 设置 `exc_info=True` 后以 `ERROR` 记录；`log(lv, msg, *args, **kw)` 允许自定义整数级别（非 int 抛 `TypeError`）。
- `Logger` 没有 filters、`disabled`、`warn`/`fatal`、`handle`/`findCaller` 等 CPython 扩展；`logging` 模块也没有模块级日志函数，必须 `logging.getLogger(...).info(...)`。

### 2.4 Handler 体系

#### `Handler` 基类

```python
Handler(level=NOTSET)
```

- 字段：`level`、`formatter`（默认 `None`）；`setFormatter`、`setLevel`、`format(record)`（无 formatter 时用模块默认 `_default_formatter`，格式为 `%(levelname)s:%(name)s:%(message)s`）。
- `handle(record)`：仅当 `record.levelno >= self.level` 时调用 `emit(record)`；捕获 `emit`/格式化异常：`RecursionError` 重新抛出，其他 `Exception` 交给 `handleError`。
- `handleError(record)`：`raiseExceptions` 为真时用 `traceback.print_exc()` 打印诊断；为假时静默返回；**不会把异常重新抛给调用方**（因此日志格式化错误默认不打断业务；`699_stdlib_p1_fixes.pyl` 覆盖 `raiseExceptions=False` 的静默路径）。
- `flush()`/`close()` 默认空操作；`emit(record)` 默认抛 `NotImplementedError('Handler.emit must be overridden')`；自定义 handler 必须实现 `emit(record)`。

#### 具体 Handler

| Handler | 说明 |
|---|---|
| `StreamHandler(stream=None)` | 默认 `stream=sys.stderr`；`emit` 写 `format(record) + '\n'` 并 `flush`；`flush` 转发到流；`close` 不关闭标准流/外部流 |
| `FileHandler(filename, mode='a', encoding=None)` | 立即打开文件（无 `delay`/`errors` 参数）；`emit` 写行并 `flush`；`flush` 在 `stream is None` 时容忍；`close` 关闭并把 `stream` 置 `None` |
| `RotatingFileHandler(filename, mode='a', maxBytes=0, backupCount=0, encoding=None)` | 写入前按 `os.path.getsize(filename) + len(message) + 1 > maxBytes` 判断轮转；`backupCount>0` 时 `.1..N` 依序后移（最老删除）并重开新文件；`backupCount==0` 时删除当前文件后重开；`maxBytes<=0` 不轮转；单条消息本身可超过 `maxBytes` |
| `NullHandler(Handler)` | `emit` 空操作；库代码占位；`handle` 仍按 `level` 过滤 |
| `WatchedFileHandler(filename, mode='a', encoding=None, delay=False)` | `delay` 收参但立即打开；每次 `emit` 前比较文件 `(mtime, size)` 与上次记录，变化则关闭并 `_reopen()`（保持原 `mode`）；Windows 无 inode 语义，按 `mtime+size` 判变化 |
| `TimedRotatingFileHandler(filename, when='h', interval=1, backupCount=0, encoding=None, delay=False, utc=False, atTime=None)` | `when` 支持 `S/M/H/D/MIDNIGHT/W0..W6`（大小写不敏感）；`W7` 等非法值抛 `ValueError('Invalid rollover interval specified: ...')`；`rolloverAt` 按当前时间/interval 计算；`emit` 前若 `time.time() >= rolloverAt` 轮转，重命名带时间/日期后缀并重开；`backupCount>0` 时删除最旧轮转文件；`delay` 收参但立即打开；`atTime` 收参但未使用；`utc` 仅用于 `W` 模式星期计算，轮转后缀仍用本地时间 |
| `MemoryHandler(capacity=0, flushLevel=ERROR, target=None)` | `emit` 追加到 `buffer`；`capacity>0` 且缓冲达到 `capacity`，或 `record.levelno >= flushLevel` 时 `flush()`；`flush()` 对 `target` 逐条 `target.handle(r)`，然后清空缓冲（即使 `target=None` 也清空）；`setTarget` 替换目标；`close()` 先 `flush()` |

- `logging.handlers` 别名模块只导出上述 8 个类（`Handler`、`StreamHandler`、`FileHandler`、`NullHandler`、`RotatingFileHandler`、`WatchedFileHandler`、`TimedRotatingFileHandler`、`MemoryHandler`）；`SocketHandler`/`SysLogHandler`/`QueueHandler` 等不存在。
- `RotatingFileHandler.doRollover`/`TimedRotatingFileHandler.doRollover` 在 `finally` 中重开流：即使重命名/删除失败，也不会留下永久关闭的 `stream`（`794_audit_stdlib_time_roll.pyl` 覆盖）。

### 2.5 配置与关闭

```python
basicConfig(level=WARNING, format=None, datefmt=None,
            filename=None, filemode='a', encoding=None, stream=None)
getLogger(name=None)
shutdown()
```

- `basicConfig`：
  - 若 root 已有 handler，直接返回（不重复添加、不修改已有配置）；
  - `filename` 非 `None` 时创建 `FileHandler(filename, filemode, encoding)`（优先于 `stream`）；否则创建 `StreamHandler(stream)`（`stream=None` 时默认 `sys.stderr`）；
  - 设置 `Formatter(format, datefmt)` 并 `root.addHandler(h)`，再 `root.setLevel(level)`；
  - **默认格式偏差**：`format=None` 时 `Formatter(None)` 的 `_fmt` 是 `%(message)s`，因此 `basicConfig()` 默认只输出消息；而 `Handler.format` 在无 formatter 时使用 `_default_formatter`（`%(levelname)s:%(name)s:%(message)s`）。
- `shutdown()`：遍历 `_registry` 中所有 logger 的 handlers，逐个 `flush()`、`close()`；不清理 `_registry`/root handlers，可重复调用（`FileHandler.close` 幂等、`StreamHandler.close` 空操作）；CLI/宿主可在退出时调用。
- `raiseExceptions`：模块级布尔，默认 `True`；只影响 `Handler.handleError` 是否打印 traceback，不影响 `Handler.handle` 的异常捕获策略。

---

## 3. 使用示例

### 3.1 基本配置、层级与传播

```python
import logging
import sys

logging.basicConfig(level=logging.DEBUG, stream=sys.stdout,
                    format='%(levelname)s:%(name)s:%(message)s')
log = logging.getLogger('app')
log.debug('dbg %d + %d', 1, 2)
log.info('inf')
child = logging.getLogger('app.sub')
child.warning('propagated')
child.propagate = False
child.warning('isolated')
print('registry:', logging.getLogger('app') is log)
print('levels:', log.isEnabledFor(logging.WARNING),
      log.isEnabledFor(logging.DEBUG))
log.setLevel(logging.ERROR)
print('after setLevel:', log.isEnabledFor(logging.WARNING),
      log.isEnabledFor(logging.ERROR))
```

实测输出：

```text
DEBUG:app:dbg 1 + 2
INFO:app:inf
WARNING:app.sub:propagated
registry: True
levels: True True
after setLevel: False True
```

- `child` 默认继承父 logger 的有效级别并传播到父 handler；`child.propagate = False` 后不再向父级传播，且自身无 handler 时 `isolated` 不输出。
- `log.setLevel(logging.ERROR)` 只改变 `app` 及其未单独设级别的子级有效级别；`isEnabledFor` 立即反映。

### 3.2 `LogRecord`、`Formatter` 与 `extra`/`exc_info`

```python
import io
import logging

rec = logging.LogRecord('n', logging.INFO, 'f.py', 42,
                        'v=%(x)s', ({'x': 1},), None, 'fn')
print(logging.Formatter('%(levelname)s %(name)s:%(lineno)d %(message)s').format(rec))
print(logging.Formatter('%(unknown)s %(message)s').format(rec))
print(logging.Formatter('%% %(message)s').format(rec))

print(rec.levelname, rec.levelno, rec.getMessage(), rec.module,
      rec.filename, rec.lineno, rec.funcName)

lg = logging.getLogger('demo')
lg.propagate = False
lg.setLevel(logging.DEBUG)

buf2 = io.StringIO()
h2 = logging.StreamHandler(buf2)
h2.setFormatter(logging.Formatter('%(user)s:%(message)s'))
lg.handlers = [h2]
lg.error('e', extra={'user': 'bob'})
print(repr(buf2.getvalue()))

try:
    1 // 0
except ZeroDivisionError:
    buf3 = io.StringIO()
    h3 = logging.StreamHandler(buf3)
    h3.setFormatter(logging.Formatter('%(message)s'))
    lg.handlers = [h3]
    lg.exception('bad')
    text = buf3.getvalue()
print(text.startswith('bad\nTraceback (most recent call last):'))
print('ZeroDivisionError' in text)
```

实测输出：

```text
INFO n:42 v=1
%(unknown)s v=1
% v=1
INFO 20 v=1 f f.py 42 fn
'bob:e\n'
True
True
```

- 映射风格格式化支持 `%(key)[flags][width][.precision]type` 与 `%%`；未知字段原样保留。
- `LogRecord.getMessage()` 对单元素字典参数走 `%(key)s` 映射；对普通参数走 `msg % tuple(args)`；非 `str` 的 `msg` 先 `str()`（`501_remaining_audit_fixes.pyl` 覆盖 `123` 与 dict args）。
- `extra` 附加任意字段到 `LogRecord`，供格式串引用；`exception()` 自动设置 `exc_info=True`，`Formatter` 生成并追加 `Traceback (most recent call last): ...`。

### 3.3 Handler 与轮转

```python
import io
import logging
import os
import tempfile

r1 = logging.LogRecord('n', logging.INFO, 'f.py', 1, 'a', (), None)
h = logging.StreamHandler(io.StringIO())
h.setFormatter(logging.Formatter('%(levelname)s:%(message)s'))
h.emit(r1)
print(repr(h.stream.getvalue()))

nh = logging.NullHandler()
nh.handle(r1)
print(type(nh).__name__)

base = logging.StreamHandler(io.StringIO())
base.setFormatter(logging.Formatter('%(message)s'))
mh = logging.MemoryHandler(capacity=2, target=base)
mh.handle(r1)
mh.handle(logging.LogRecord('n', logging.INFO, 'f.py', 2, 'b', (), None))
print(repr(base.stream.getvalue()), len(mh.buffer))
mh.close()

root = tempfile.mkdtemp()
p = os.path.join(root, 'r.log')
rh = logging.RotatingFileHandler(p, mode='w', maxBytes=20, backupCount=2)
rh.setFormatter(logging.Formatter('%(message)s'))
rr = logging.LogRecord('n', logging.INFO, 'f.py', 1, '1234567890', (), None)
for _ in range(5):
    rh.emit(rr)
rh.close()
print(sorted(os.listdir(root)))
```

实测输出：

```text
'INFO:a\n'
NullHandler
'a\nb\n' 0
['r.log', 'r.log.1', 'r.log.2']
```

- `StreamHandler` 默认输出到 `sys.stderr`；显式传 `io.StringIO()` 可捕获。
- `MemoryHandler(capacity=2, target=base)` 在第二条记录达到容量后转发到 `base` 并清空缓冲。
- `RotatingFileHandler(maxBytes=20, backupCount=2)` 轮转后保留当前文件、`.1`、`.2` 三份。

### 3.4 错误处理与缺失 API

```python
import io
import logging

lg = logging.getLogger('bad')
lg.propagate = False
lg.setLevel(logging.INFO)
lg.addHandler(logging.StreamHandler(io.StringIO()))

logging.raiseExceptions = False
lg.info('%d', 'bad')          # 格式化异常被 Handler.handle 捕获并静默
logging.raiseExceptions = True
print('swallowed')

print([n for n in ('debug', 'info', 'warning', 'error', 'critical',
                   'exception', 'log', 'Filter', 'LoggerAdapter',
                   'addLevelName', 'setLoggerClass', 'makeLogRecord',
                   'captureWarnings')
       if hasattr(logging, n)])
print(hasattr(logging.handlers, 'RotatingFileHandler'),
      hasattr(logging.handlers, 'SocketHandler'))
```

实测输出：

```text
swallowed
[]
True False
```

- `Handler.handle` 捕获 `emit`/格式化异常（`RecursionError` 除外）并交给 `handleError`；`raiseExceptions=True` 时打印 traceback，`False` 时静默，两种情况下都不会把异常抛回业务调用方（实测 `raiseExceptions=True` 时 traceback 输出到 stderr，但 `lg.info('%d', 'bad')` 不抛异常）。
- `logging` 顶层没有模块级日志函数、`Filter`、`LoggerAdapter` 等；`logging.handlers` 只有前述 8 个 handler 类，没有 `SocketHandler`。

---

## 4. 构建、部署与测试

- **无需编译**：`logging` 为纯脚本模块，无 `.pil` 依赖；`logging.handlers` 是同文件内注册到 `sys.modules` 的合成模块。
- **embed 裁剪**：如自定义 embed 清单，保留 `logging` 及 `sys`/`os`/`time`/`traceback`/`types` 等依赖即可；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\256_logging.pyl
build\pylua.exe tests\suite\501_remaining_audit_fixes.pyl
build\pylua.exe tests\suite\544_logging.pyl
build\pylua.exe tests\suite\574_logging_handlers.pyl
build\pylua.exe tests\suite\633_stdlib_io_log_argparse.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\761_audit_stdlib_io.pyl
build\pylua.exe tests\suite\791_audit_stdlib_more.pyl
build\pylua.exe tests\suite\794_audit_stdlib_time_roll.pyl
```

  覆盖：级别/格式/传播/关闭传播、`RotatingFileHandler` 轮转、`WatchedFileHandler` 重开保 mode、`TimedRotatingFileHandler` `W` 校验/轮转失败保流、`MemoryHandler` 容量、`Formatter` 宽度格式、`extra`/`exc_info`/调用方字段、非 str msg 与 dict args、`raiseExceptions` 静默路径等。

---

## 5. 已知偏差与使用限制

1. **`basicConfig` 默认格式不同**：`format=None` 时 `Formatter(None)` 使用 `%(message)s`，默认只输出消息（实测 `basicConfig(level=INFO, stream=buf); log.info('hello %s', 'world')` 输出 `'hello world\n'`）；而 `Handler.format` 在未设置 formatter 时使用 `_default_formatter`（`%(levelname)s:%(name)s:%(message)s`）。需要级别/名称请显式传 `format`。
2. **没有模块级日志函数**：`logging.debug/info/warning/error/critical/exception/log` 均不存在；必须 `logging.getLogger(...).xxx(...)`。`Logger.warn`/`fatal` 也不存在（使用 `warning`/`critical`）。
3. **没有 filters / LoggerAdapter / 配置体系**：无 `Filter`、`Logger.addFilter`/`removeFilter`、`LoggerAdapter`、`addLevelName`、`setLoggerClass`、`makeLogRecord`、`captureWarnings`、`getLevelNamesMapping`、`logging.config`；`logging.handlers` 仅有 8 个类，无 `SocketHandler`/`SysLogHandler`/`QueueHandler`/`SMTPHandler`/`HTTPHandler` 等。
4. **`Handler.handle` 异常语义**：捕获 `emit`/格式化异常（`RecursionError` 重新抛出）并调用 `handleError`；`raiseExceptions=True` 只打印 traceback，`False` 静默；两种情况下都不会把异常抛回调用方。`Logger.exception` 依赖 `sys.exc_info()` 文本快照；无异常上下文时 `formatException` 行为受 `traceback.format_exception` 输入影响。
5. **`Formatter` 能力**：只支持 `%(key)...` 映射格式与 `%%`，未知 key 原样保留；不支持 `style`/`validate`/`defaults` 参数；`Formatter.formatTime` 默认本地时间 `YYYY-MM-DD HH:MM:SS,mmm`，`datefmt` 走 `time.strftime`；`formatException` 使用 `traceback.format_exception` 文本。
6. **`LogRecord` 字段**：`thread` 恒为 `0`，`process` 取 `os.getpid()`；无 `processName`/`taskName`；`args` 为空归一 `()`；单元素 dict 走映射格式化；非 `str` `msg` 先 `str()`；`message` 惰性求值；`created`/`relativeCreated`/`msecs`/`asctime` 在构造时计算。
7. **文件 Handler 限制**：
   - `FileHandler` 无 `delay`/`errors` 参数；`WatchedFileHandler`/`TimedRotatingFileHandler` 接收 `delay` 但立即打开文件；
   - `WatchedFileHandler` 在 Windows 按 `mtime+size` 判变化（非 inode），重开保持原 `mode`（`791_audit_stdlib_more.pyl`）；
   - `RotatingFileHandler` `maxBytes<=0` 不轮转，`backupCount==0` 轮转时删除当前文件后重开，单条消息可超过 `maxBytes`；
   - `TimedRotatingFileHandler` `when='W7'` 等非法值抛 `ValueError`；`atTime` 收参但未使用；`utc` 仅影响 `W` 模式星期计算，轮转后缀仍用本地时间；`backupCount==0` 不删除旧轮转文件；`doRollover` 失败后仍重开流（`794`）。
8. **`MemoryHandler`**：`capacity=0` 仅按 `flushLevel` 触发；`flush()` 即使 `target=None` 也会清空缓冲；无 `shouldFlush` 方法；`close()` 会 `flush()`。
9. **线程/共享**：`Logger` 注册表、root、handlers、`raiseExceptions` 均为每 VM 模块状态；无锁，按单 VM 线程模型使用；handler/文件句柄不可跨 VM 线程共享；`LogRecord.thread` 恒 0。跨 VM 共享数据请用 `thread_shared`。
10. **`logging.handlers` 别名**：是 `types.ModuleType('logging.handlers')`，只含 8 个类，没有 `__file__`；`import logging.handlers` 可用，但不要依赖 CPython `logging.handlers` 的其余成员。

---

## 6. 相关文档

- [contextlib 模块](contextlib.md)
- [functools 模块](functools.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
