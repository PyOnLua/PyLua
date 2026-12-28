# contextlib 模块使用说明及示例

> 模块名：`contextlib`（纯脚本标准库模块 `stdlib/contextlib.pyl`）
> 接口基线：CPython 3.15.2 `contextlib` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/307_contextlib_functools.pyl`、`477_stdlib_residuals.pyl`、`493_audit_p0_p1_p2.pyl`、`499_audit_followup.pyl`、`503_remaining_fixes_batch3.pyl`、`643_stdlib_semantics2.pyl`、`701_stdlib_round4.pyl`、`762_audit_core_types.pyl`、`949_contextlib_fastpath.pyl`
> 相关：[functools 模块](functools.md)、[typing 类型化系统设计及使用说明](../typing类型化系统设计及使用说明.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import contextlib
  ▼
stdlib/contextlib.pyl（纯脚本，无原生内核）
  ├─ 基类/装饰器：ContextDecorator / AbstractContextManager / AbstractAsyncContextManager
  ├─ 生成器式上下文：contextmanager（_GeneratorContextManager）
  ├─ 常用管理器：suppress / closing / nullcontext / aclosing
  ├─ 组合栈：ExitStack（push / callback / enter_context / pop_all / close）
  └─ 重定向/目录：redirect_stdout / redirect_stderr / chdir（@contextmanager 实现）
        ▼
stdlib/functools.pyl（wraps 保留元数据）+ sys/os 标准库
```

- **纯脚本实现**：`contextlib` 没有对应的 C++ 原生模块；依赖 `functools.wraps`、`sys`、`os` 和生成器协议。`with` 语句本身由 VM 支持，`contextlib` 提供函数式/组合式上下文管理器。
- **`contextmanager` 机制**：被装饰的生成器函数在每次 `__enter__` 时创建新生成器，`__gen_enter` 取首个 `yield` 值作为 `as` 目标；`__exit__` 按“无异常/异常注入”两条路径收尾，支持抑制、原样重抛、转换新异常三种结果。
- **`ContextDecorator`**：可把上下文管理器当装饰器；默认 `_recreate_cm()` 返回自身（可重复进入的实例），`_GeneratorContextManager` 覆盖为每次重建新管理器，因此同一个 `@contextmanager` 返回对象可重复 `with`。
- **`ExitStack`**：LIFO 回调栈，支持普通上下文管理器（`enter_context`/`push`）、三参退出函数、无参回调（`callback`/`push`）；`__exit__` 保证全部回调执行，并按 CPython 语义返回“收到异常且被抑制”才为 `True`。
- **状态与线程**：上下文管理器/`ExitStack` 为普通脚本对象，归属当前 VM；`redirect_stdout`/`redirect_stderr` 修改当前 VM 的 `sys.stdout`/`sys.stderr` 绑定；`chdir` 修改进程级当前工作目录（会影响同进程其他线程/VM，需谨慎）；`ExitStack` 无锁，单 VM 线程内使用。

### 1.2 能力边界

- **已支持**：`contextmanager`、`ContextDecorator`、`AbstractContextManager`、`AbstractAsyncContextManager`、`suppress`、`closing`、`nullcontext`、`aclosing`、`ExitStack`（`push`/`callback`/`enter_context`/`pop_all`/`close`）、`redirect_stdout`、`redirect_stderr`、`chdir`。
- **未提供**：`asynccontextmanager`、`AsyncExitStack`、`ExitStack.enter_async_context`、`ExitStack.push_async_callback`、`redirect_stdin`；`closing` 不是 `AbstractContextManager` 子类；`AbstractContextManager` 只是最小基类（`__enter__` 返回自身、`__exit__` 返回 `None`），不实现抽象方法强制。
- **引擎差异**：本仓 `print()` 直接写 VM 输出、不读取 `sys.stdout`，因此 `redirect_stdout` 只改变 `sys.stdout` 绑定，**不会捕获普通 `print()` 输出**（实测 `buf.getvalue() == ''`）；需要捕获输出请改用 `sys.stdout.write`/显式输出通道或测试框架机制。

---

## 2. 接口

### 2.1 `contextmanager`

```python
@contextmanager
def cm(...):
    ...
    yield value
    ...
```

- 被装饰函数必须恰好 `yield` 一次：
  - 未 `yield`：进入时抛 `RuntimeError("generator didn't yield")`；
  - 正常退出但生成器未停止（多次 `yield`）：抛 `RuntimeError("generator didn't stop")`；
  - 异常注入后生成器又 `yield`：抛 `RuntimeError("generator didn't stop after throw()")`。
- `__enter__` 返回 `yield` 的值；`__exit__` 行为：
  - 无异常：推进生成器至结束；若生成器在退出时抛异常则传播；
  - 有异常：把异常 `gen.throw(ev)` 注入生成器：
    - 生成器捕获并正常结束 → 返回 `True`（抑制异常）；
    - 生成器原样重抛同一异常 → 返回 `False`（异常继续传播）；
    - 生成器抛出新异常 → 新异常上抛；
  - 生成器的 `finally` 在异常路径会执行（`949_contextlib_fastpath.pyl` 覆盖）。
- `contextmanager` 用 `functools.wraps` 保留被装饰函数的 `__name__`/`__doc__`/`__wrapped__` 等元数据；返回的 `_GeneratorContextManager` 可重复进入（每次重建生成器）。

### 2.2 基类与装饰器

| 接口 | 说明 |
|---|---|
| `ContextDecorator` | 提供 `_recreate_cm()`（默认返回 `self`）和 `__call__(func)`；装饰后的函数每次调用执行 `with self._recreate_cm(): return func(...)`，并保留函数元数据 |
| `AbstractContextManager` | 最小同步基类：`__enter__` 返回 `self`，`__exit__(*exc)` 返回 `None`；`typing.ContextManager` 的 origin 使用它 |
| `AbstractAsyncContextManager` | 最小异步基类：`async __aenter__` 返回 `self`，`async __aexit__(*exc)` 返回 `None`；`typing.AsyncContextManager` 的 origin 使用它 |

- 自定义 `ContextDecorator` 子类可覆盖 `_recreate_cm()` 控制每次调用是否重建实例；`contextmanager` 的 `_GeneratorContextManager` 即返回新管理器。
- `suppress`、`nullcontext` 继承 `AbstractContextManager`；`closing` 未继承它（`isinstance(closing(x), AbstractContextManager)` 为 `False`，但协议上仍可 `with`）。

### 2.3 `suppress` / `closing` / `nullcontext` / `aclosing`

| 接口 | 说明 |
|---|---|
| `suppress(*exceptions)` | 上下文管理器：`__enter__` 返回自身；`__exit__` 在 `et` 是任一给定异常类（`issubclass(et, e)`）的子类时返回 `True` 抑制，否则 `False`；无异常返回 `False`；无参数时不抑制任何异常 |
| `closing(thing)` | `__enter__` 返回 `thing`；`__exit__` 调用 `thing.close()` 并返回 `False`（异常继续传播；`close()` 自身异常会传播/覆盖原异常） |
| `nullcontext(enter_result=None)` | 直通占位：`__enter__` 返回 `enter_result`；`__exit__` 返回 `False`；可作为条件上下文的默认分支 |
| `aclosing(thing)` | 异步上下文管理器：`__aenter__` 返回 `thing`；`__aexit__` `await thing.aclose()` 并返回 `False`；用于异步生成器关闭 |

### 2.4 `ExitStack`

```python
ExitStack()
```

| 接口 | 说明 |
|---|---|
| `__enter__()` | 返回自身 |
| `enter_context(cm)` | 调用 `cm.__enter__()`，把 `cm` 压入退出栈，返回 `__enter__` 的结果 |
| `push(x)` | 若 `x` 有 `__exit__`，压入为上下文管理器；否则视为可调用对象：0 参脚本 callable 以无参调用，其余按 `(exc_type, exc, tb)` 调用；返回 `x` |
| `callback(cb, *args, **kwargs)` | 压入一个退出时调用的回调（固定绑定参数）；返回 `cb` |
| `pop_all()` | 把当前回调栈转移到一个新的 `ExitStack` 并返回；原栈清空（新栈可继续 `with`/`close`） |
| `close()` | 等价 `__exit__(None, None, None)`，执行全部回调 |
| `__exit__(et, ev, tb)` | 按 **LIFO** 执行全部回调；全部回调都会运行；返回 `received and suppressed`（只有收到过异常且被抑制才返回 `True`） |

- `ExitStack` 异常语义：
  - 某个回调/`__exit__` 返回真值会抑制异常，后续回调收到 `(None, None, None)`；
  - 回调抛出异常时不吞异常：继续执行剩余回调，最后重新抛出最近一次异常（`499_audit_followup.pyl` 验证回调顺序与传播）；
  - 无异常进入时返回 `False`；`received = ev is not None`，只有收到异常且 `suppressed` 为真才返回 `True`（`477_stdlib_residuals.pyl` S-8 回归）。
- `push()` 对普通 3 参退出函数/上下文管理器自动区分；`callback()` 适合绑定任意参数的回调；`enter_context()` 在压栈前调用 `__enter__`，若 `__enter__` 抛异常不会压栈。
- `ExitStack` 没有 `enter_async_context`/`push_async_callback`；异步场景本仓未提供 `AsyncExitStack`。

### 2.5 `redirect_stdout` / `redirect_stderr` / `chdir`

| 接口 | 说明 |
|---|---|
| `redirect_stdout(new_target)` | `@contextmanager`：保存旧 `sys.stdout`，设置 `sys.stdout = new_target`，`yield new_target`，`finally` 恢复旧值；目标可为任意带 `write` 的对象 |
| `redirect_stderr(new_target)` | 同上，替换 `sys.stderr` |
| `chdir(path)` | `@contextmanager`：保存 `os.getcwd()`，`os.chdir(path)`，`yield`，`finally` 恢复原工作目录；`path` 不存在时 `os.chdir` 抛 `OSError` |

- **`redirect_stdout` 不捕获本仓 `print()`**：本仓 `print()` 直接写 VM 输出，不读取 `sys.stdout`；实测 `with redirect_stdout(buf): print('x')` 后 `buf.getvalue() == ''`，文本仍输出到原 VM 输出通道。`redirect_stdout` 只影响读取 `sys.stdout` 的代码（如显式 `sys.stdout.write` 或使用 `sys.stdout` 的库）。
- `redirect_stdout`/`redirect_stderr` 的恢复在 `finally` 中，异常路径也会恢复；`chdir` 同样在 `finally` 恢复，但 `os.chdir` 是进程级操作，会影响同进程其他线程/VM。

---

## 3. 示例

### 3.1 `contextmanager` 基本使用与异常三态

```python
import contextlib

@contextlib.contextmanager
def cm(v):
    print('enter', v)
    try:
        yield v
    finally:
        print('exit', v)

with cm(1) as x:
    print('body', x)
print('name', cm.__name__)

c = cm(2)
with c as a:
    print('first', a)
with c as b:
    print('second', b)

@contextlib.contextmanager
def swallow(exc):
    try:
        yield 's'
    except exc:
        print('swallowed', exc.__name__)

with swallow(ValueError):
    raise ValueError('x')
try:
    with swallow(KeyError):
        raise ValueError('no')
except ValueError as e:
    print('propagated', e)

@contextlib.contextmanager
def no_yield():
    if False:
        yield

try:
    with no_yield():
        pass
except RuntimeError as e:
    print('no-yield', str(e))

@contextlib.contextmanager
def double_yield():
    yield 1
    yield 2

try:
    with double_yield():
        pass
except RuntimeError as e:
    print('double-yield', str(e))

@contextlib.contextmanager
def convert():
    try:
        yield
    except RuntimeError:
        raise KeyError('converted')

try:
    with convert():
        raise RuntimeError('in')
except KeyError as e:
    print('convert', type(e).__name__, str(e))

@contextlib.contextmanager
def yield_after_throw():
    try:
        yield
    except ValueError:
        yield 'again'

try:
    with yield_after_throw():
        raise ValueError('v')
except RuntimeError as e:
    print('yield-after-throw', str(e))
```

实测输出：

```text
enter 1
body 1
exit 1
name cm
enter 2
first 2
exit 2
enter 2
second 2
exit 2
swallowed ValueError
propagated no
no-yield generator didn't yield
double-yield generator didn't stop
convert KeyError 'converted'
yield-after-throw generator didn't stop after throw()
```

- 同一个 `@contextmanager` 返回对象 `c` 可重复 `with`：每次 `__enter__` 重新创建生成器。
- 生成器吞掉异常并正常结束会抑制异常；原样重抛会继续传播；抛出新异常则上抛新异常；异常注入后再次 `yield` 会触发 `RuntimeError("generator didn't stop after throw()")`。

### 3.2 `suppress` / `closing` / `nullcontext`

```python
import contextlib

with contextlib.suppress(ValueError, KeyError):
    raise KeyError('k')
print('suppress-ok')

class R:
    def __init__(self):
        self.closed = False
    def close(self):
        self.closed = True

r = R()
with contextlib.closing(r) as x:
    print('closing', x is r, r.closed)
print('closed', r.closed)

with contextlib.nullcontext(5) as v:
    print('null', v)
with contextlib.nullcontext() as v:
    print('null-none', v)
```

实测输出：

```text
suppress-ok
closing True False
closed True
null 5
null-none None
```

### 3.3 `ExitStack` 顺序、回调与 `pop_all`

```python
import contextlib

@contextlib.contextmanager
def cm(v):
    print('enter', v)
    try:
        yield v
    finally:
        print('exit', v)

log = []
def cb(a, b=0):
    log.append(('cb', a, b))

with contextlib.ExitStack() as st:
    st.callback(cb, 1, b=2)
    st.push(lambda et, ev, tb: (log.append(('push3', et is None)), True)[1])
    st.push(lambda: log.append(('push0',)))
    st.enter_context(cm('x'))
print('log', log)

st = contextlib.ExitStack()
st.callback(lambda: log.append(('popped',)))
new = st.pop_all()
print('pop', len(st._cbs), len(new._cbs))
new.close()
print('popped-log', log[-1])

log2 = []
def bad():
    raise ValueError('cb-boom')

try:
    with contextlib.ExitStack() as st:
        st.callback(lambda: log2.append('after'))
        st.callback(bad)
        st.callback(lambda: log2.append('before'))
except ValueError as e:
    print('stack-err', str(e), log2)
```

实测输出：

```text
enter x
exit x
log [('push0',), ('push3', True), ('cb', 1, 2)]
pop 0 1
popped-log ('popped',)
stack-err cb-boom ['before', 'after']
```

- 退出顺序严格 LIFO：`push0` → `push3` → `cb`；`enter_context` 的 `cm` 在 `with` 退出时最先执行（示例中在 `with` 块内先输出 `enter x`，退出时先 `exit x`，随后执行栈内回调）。
- `pop_all()` 把回调移到新栈，原栈变空；新栈 `close()` 执行回调。
- 回调异常时其余回调仍会执行（`before`/`after` 都执行），最后重新抛出异常。

### 3.4 `redirect_stdout` / `chdir` / `ContextDecorator`

```python
import contextlib
import io
import os
import sys

buf = io.StringIO()
with contextlib.redirect_stdout(buf) as target:
    print('captured?')
print('redirect', target is buf, repr(buf.getvalue()))

old = os.getcwd()
with contextlib.chdir(old):
    print('cwd-same', os.getcwd().lower() == old.lower())

class Dec(contextlib.ContextDecorator):
    def __init__(self):
        self.used = 0
    def __enter__(self):
        self.used += 1
        return self
    def __exit__(self, *exc):
        return False

dec = Dec()
@dec
def seven(x):
    return x + 7
print('dec', seven(1), seven(2), dec.used, seven.__name__)
print('abstract',
      isinstance(contextlib.suppress(ValueError), contextlib.AbstractContextManager),
      isinstance(contextlib.nullcontext(), contextlib.AbstractContextManager),
      isinstance(contextlib.closing(object()), contextlib.AbstractContextManager))
print('has', hasattr(contextlib, 'asynccontextmanager'),
      hasattr(contextlib, 'AsyncExitStack'),
      hasattr(contextlib, 'redirect_stdin'),
      hasattr(contextlib, 'aclosing'))
```

实测输出：

```text
captured?
redirect True ''
cwd-same True
dec 8 9 2 seven
abstract True True False
has False False False True
```

- `redirect_stdout` 只替换 `sys.stdout`；本仓 `print()` 不读取它，因此 `buf.getvalue()` 为空，`captured?` 仍写到 VM 原输出通道。
- `ContextDecorator` 装饰后的函数保留 `__name__`；每次调用都会进入上下文（示例 `dec.used == 2`）。
- `suppress`/`nullcontext` 是 `AbstractContextManager` 实例；`closing` 不是；`asynccontextmanager`/`AsyncExitStack`/`redirect_stdin` 不存在，`aclosing` 存在。

---

## 4. 构建、部署与测试

- **无需编译**：`contextlib` 为纯脚本模块，无 `.pil` 依赖；`functools.wraps`/`sys`/`os` 随标准库加载。
- **embed 裁剪**：如自定义 embed 清单，保留 `contextlib` 及 `functools`/`sys`/`os` 依赖即可；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\307_contextlib_functools.pyl
build\pylua.exe tests\suite\477_stdlib_residuals.pyl
build\pylua.exe tests\suite\493_audit_p0_p1_p2.pyl
build\pylua.exe tests\suite\499_audit_followup.pyl
build\pylua.exe tests\suite\503_remaining_fixes_batch3.pyl
build\pylua.exe tests\suite\643_stdlib_semantics2.pyl
build\pylua.exe tests\suite\701_stdlib_round4.pyl
build\pylua.exe tests\suite\762_audit_core_types.pyl
build\pylua.exe tests\suite\949_contextlib_fastpath.pyl
```

  覆盖：`contextmanager` 正常/异常三态/可重复进入/生成器错误路径、`suppress`/`closing`/`nullcontext`、`ExitStack` 回调顺序/抑制/异常传播/`pop_all`、`redirect_stdout`/`chdir`、`ContextDecorator` 等。

---

## 5. 已知偏差与使用限制

1. **`redirect_stdout` 不捕获 `print()`**：本仓 `print()` 直写 VM 输出，不读取 `sys.stdout`；`redirect_stdout` 仅切换 `sys.stdout` 绑定（实测 `StringIO` 内容为空）。需要捕获输出请使用 `sys.stdout.write` 路径、显式输出通道或测试框架捕获。
2. **`redirect_stderr` 同理**：仅切换 `sys.stderr`；不读取 `sys.stderr` 的输出不受影响。
3. **缺少异步上下文管理 API**：没有 `asynccontextmanager`、`AsyncExitStack`、`ExitStack.enter_async_context`/`push_async_callback`、`redirect_stdin`；异步场景只有 `aclosing` 与 `AbstractAsyncContextManager`。
4. **`closing` 不继承 `AbstractContextManager`**：`isinstance(closing(x), AbstractContextManager)` 为 `False`（`suppress`/`nullcontext` 为 `True`）；`closing.__exit__` 无条件调用 `close()` 并返回 `False`，若 `close()` 抛异常会传播/覆盖原异常。
5. **`ExitStack` 回调语义**：`callback()` 返回值被忽略（不能抑制异常）；`push()` 的 0 参脚本 callable 无参调用，其他 callable 按 `(et, ev, tb)` 调用；回调抛异常时继续执行剩余回调，最后抛出最近异常；`__exit__` 只有“收到异常且被抑制”才返回 `True`；`ExitStack` 无异步方法。
6. **`contextmanager` 生成器约束**：必须恰好 `yield` 一次；未 `yield`/多次 `yield`/异常注入后再次 `yield` 分别抛 `RuntimeError`（文案见 §2.1/§3.1）；生成器吞掉异常返回 `True` 抑制，原样重抛返回 `False`，抛出新异常则上抛；`@contextmanager` 返回对象可重复进入，但每次进入都会重新执行生成器函数。
7. **`ContextDecorator`**：默认 `_recreate_cm()` 返回 `self`，即同一实例被重复使用；需要每次重建请覆盖 `_recreate_cm()`；`contextmanager` 已覆盖为新建 `_GeneratorContextManager`。
8. **`chdir` 是进程级操作**：`contextlib.chdir` 调用 `os.chdir`，会改变整个进程的当前工作目录，影响同进程其他线程/VM；多线程环境下不要并发使用，或改用绝对路径/自行加锁。
9. **`AbstractContextManager` 只是最小基类**：`__enter__` 返回自身、`__exit__` 返回 `None`，不强制子类实现抽象方法；`typing.ContextManager`/`AsyncContextManager` 以它为 origin 供静态注解使用。
10. **线程与共享**：`ExitStack`、上下文管理器实例均为 VM 本地对象；`redirect_*` 修改当前 VM 的 `sys` 绑定；`chdir` 影响进程；跨 VM 共享数据请使用 `thread_shared`，不要直接共享 Python 对象。

---

## 6. 相关文档

- [functools 模块](functools.md)
- [typing 类型化系统设计及使用说明](../typing类型化系统设计及使用说明.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [子模块文档索引](README.md)
