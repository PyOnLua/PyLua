# PyLua pdb / bdb 调试使用说明

本文是 PyLua 内置本地调试器 `pdb` / `bdb` 的使用手册与示例。实现位于
`stdlib/debugger/bdb.pyl`、`stdlib/debugger/pdb.pyl`，顶层 `stdlib/bdb.pyl`、
`stdlib/pdb.pyl` 是兼容转发 shim；调试体系的架构、`sys.monitoring` 事件层、
Frame/Code 内省与实现限制见 [内置调试功能支持](内置调试功能支持.md)。

> 本文按当前仓库实现（2026-12-28 检查，PyLua 0.14.0）编写；带“当前实现”的条目是
> 已实测的行为/偏差，与 CPython 的 `pdb` 并不完全一致，使用前请留意第 6 节。

---

## 1. 入口一览

| 入口 | 用法 | 说明 |
|---|---|---|
| CLI `--pdb` | `pylua --pdb script.pyl`、`pylua --pdb -c "code"` | 保留正常 `__main__`、`sys.argv`、脚本目录语义；在脚本首行进入 `pdb` |
| `breakpoint()` | 代码中调用 `breakpoint()` | 默认走 `sys.breakpointhook`，导入 `pdb` 并调用 `pdb.set_trace()`；`PYTHONBREAKPOINT=0` 时为空操作 |
| `pdb.set_trace()` | `import pdb; pdb.set_trace()` | 在调用者的下一行停住；可从模块顶层或函数内调用 |
| 脚本驱动 | `Pdb(stdin=..., stdout=...)` + `runcall` / `run` | 适合测试、自动化、IDE 集成；`stdin`/`stdout` 可用 `io.StringIO` |
| 模块函数 | `pdb.runcall(func, *args, **kwds)`、`pdb.run(statement, globals, locals)` | 用默认 stdin/stdout 创建 `Pdb` 后运行 |
| `bdb` 底座 | 继承 `bdb.Bdb` 重写 `user_line` / `user_return` / `user_exception` | 非交互式调试器、跟踪器、覆盖率工具的基础 |

模块导入关系：

```python
import pdb                 # 顶层 shim，等价于 from debugger.pdb import *
import bdb                 # 顶层 shim，等价于 from debugger.bdb import *
from debugger import pdb   # 实现所在包
```

`pdb.Pdb is debugger.pdb.Pdb`；类的 `__module__` 固定为 `debugger.pdb` /
`debugger.bdb`。

### 1.1 运行环境与前置条件

- 需要能读取源码文件（`l` / `ll` 直接打开 `co_filename` 对应的源文件；内嵌/无源码的代码会提示 `*** source not available`）。
- 局部变量名来自 `.plc` v18/v19 的局部变量调试信息。旧版 v16/v17 的 `.plc` 仍可反序列化，但 `f_locals` 退化为只有形参；版本检查会自动淘汰旧缓存。`--strip` 会清除局部变量调试信息。
- 调试器自身模块（`bdb` / `pdb` / `cmd` / `codeop` / `debugger.bdb` / `debugger.pdb` / `<prelude>`）的帧不会在单步/行事件中进入；但它们仍可能出现在 `w` 打印的原始调用栈里（例如 `runcall` 包装帧）。

---

## 2. 快速开始

### 2.1 `pylua --pdb` 交互调试

保存 `app.pyl`：

```python
def add(a, b):
    s = a + b
    return s

def main():
    x = add(2, 3)
    print('x =', x)
    return x

main()
```

运行：

```text
$ pylua --pdb app.pyl
(Pdb) w
> <module>(app.pyl:1)
(Pdb) l
->    1 def add(a, b):
      2     s = a + b
      3     return s
      4
      5 def main():
      6     x = add(2, 3)
      7     print('x =', x)
      8     return x
      9
     10 main()
(Pdb) b main
Breakpoint 1 at main
(Pdb) c
(Pdb) w
  <module>(app.pyl:10)
> main()(app.pyl:6)
(Pdb) n
(Pdb) p x
5
(Pdb) c
x = 5
```

要点：

- `--pdb` 先停在脚本模块帧的第 1 行（调用事件，尚未执行第一行）。
- 停住时**不会自动打印当前源码行或栈顶**（当前实现，与 CPython pdb 不同）；用 `l` 看源码、用 `w` 看调用栈。
- `b main` 是函数断点，停在 `main` 的调用事件（进入函数体第一行之前）。
- `n` 执行当前行并停在下一行；因此 `n` 之后 `x` 已经赋值。

### 2.2 `pdb.set_trace()` / `breakpoint()`

```python
import pdb

def compute(x):
    y = x * 2
    pdb.set_trace()      # 停在这行的下一行
    z = y + 1
    return z

print('result', compute(10))
```

用管道或终端输入命令：

```text
(Pdb) w
  <module>(trace_demo.pyl:9)
> compute()(trace_demo.pyl:5)
(Pdb) p x
10
(Pdb) p y
20
(Pdb) n
(Pdb) p z
*** NameError: name 'z' is not defined
(Pdb) n
(Pdb) p z
21
(Pdb) c
result 21
```

说明：`n` 停在第 6 行的开头，`z = y + 1` 尚未执行，所以第一次 `p z` 报 `NameError`；再执行一次 `n` 后才到 `return z`，此时 `z` 为 21。

等价入口：

```python
breakpoint()             # 默认导入 pdb 并 set_trace()
```

`breakpoint()` 的规则（`src/runtime/rt_builtins.cpp`）：

- 环境变量 `PYTHONBREAKPOINT=0` 时直接返回 `None`，不导入 `pdb`、不进入交互。
- 其他值（包括未设置、`1`、任意字符串）都会调用 `sys.breakpointhook(*args, **kwds)`；当前只识别 `"0"` 这一种特殊值。
- 默认 `sys.breakpointhook` 忽略参数，导入 `pdb` 并调用 `pdb.set_trace()`。
- 可替换 `sys.breakpointhook` 拦截 `breakpoint()`，自定义钩子会收到全部 `*args` / `**kwds`：

```python
import sys
calls = []
def hook(*a, **k):
    calls.append((a, k))
sys.breakpointhook = hook
breakpoint(1, 2, x=3)
print(len(calls), calls[0][0], calls[0][1])   # 1 (1, 2) {'x': 3}
```

### 2.3 脚本驱动：`Pdb(stdin=..., stdout=...)`

适合自动化测试、录制/回放、嵌入其他工具。`stdin` 只需提供 `readline()`，`stdout` 只需提供 `write()` / `flush()`；`io.StringIO` 可直接使用。

```python
import io
import pdb

def loop(n):
    total = 0
    for i in range(n):
        total += i
    return total

out = io.StringIO()
P = pdb.Pdb(
    stdin=io.StringIO('b 4\nc\np total\nn\np total\nc\n'),
    stdout=out,
)
r = P.runcall(loop, 5)     # 返回 10
print('RESULT', r)
print(out.getvalue())
```

`Pdb` 构造器签名：

```python
Pdb(completekey='tab', stdin=None, stdout=None, skip=None,
    nosigint=False, backend='settrace', colorize=False)
```

- `stdin` / `stdout` 缺省为 `sys.stdin` / `sys.stdout`。
- `backend`：`'settrace'`（默认，走 `sys.settrace` 兼容桥）或 `'monitoring'`（走 `sys.monitoring.DEBUGGER_ID`）。
- `completekey`、`skip`、`nosigint`、`colorize` 为兼容形参，当前没有实际功能（无 Tab 补全、无 skip 过滤、无信号处理、无彩色输出）。
- `Pdb.run(statement, globals=None, locals=None)` 用 `exec` 执行代码串并调试；`Pdb.runcall(func, *args, **kwds)` 调用函数并调试。二者都继承自 `bdb.Bdb`。

用 `Pdb.run` 的例子（注意初始停在调用事件，第一次 `n` 才执行第一行）：

```python
out = io.StringIO()
P = pdb.Pdb(stdin=io.StringIO('n\np x\nn\np y\nc\n'), stdout=out)
P.run("x = 10\ny = x + 1\nprint('y', y)\n", {'__name__': '__main__'})
```

### 2.4 直接继承 `bdb.Bdb`

非交互式调试器/跟踪器只需重写三个用户钩子：

```python
import bdb

class Trace(bdb.Bdb):
    def user_line(self, frame):
        print('LINE', frame.f_code.co_name, frame.f_lineno)
        self.set_continue()          # 不继续的话会一直停着
    def user_return(self, frame, retval):
        print('RETURN', frame.f_code.co_name)
    def user_exception(self, frame, arg):
        print('EXC', arg)

b = Trace()
b.set_break(target.__code__.co_filename, 7)
result = b.runcall(target)
```

`Bdb` 的默认 `user_line` / `user_return` / `user_exception` 是空操作；`set_break`、`set_continue` 等控制方法见第 5 节。

---

## 3. pdb 命令参考

命令在 `(Pdb) ` 提示符下输入；所有命令名/提示文本均为英文。命令别名见下表与第 3.3 节。

### 3.1 运行控制

| 命令 | 别名 | 语法 | 说明 |
|---|---|---|---|
| `continue` | `c`、`cont`、空行 | `c` | 继续运行，直到下一个断点（默认后端也会在异常事件停住，见 4.1） |
| `step` | `s` | `s` | 单步进入；遇到函数调用会进入被调函数 |
| `next` | `n` | `n` | 单步跳过；停在当前帧下一个行号变化的行 |
| `until` | | `until [lineno]` | 设置目标行（缺省当前行 + 1）；**当前实现停在同帧下一个行号 != 目标的行**，详见 6.1 |
| `return` | `r` | `r` | 运行到当前函数返回，打印 `--Return--` 并停住（不打印返回值） |
| `quit` | `q`、EOF | `q` | 退出调试；`runcall`/`run` 捕获 `BdbQuit` 返回 `None`；`set_trace()`/`--pdb` 直接会话会以 `BdbQuit` 结束脚本，见 6.1 |
| `break` | `b` | `b`、`b <line>`、`b <file>:<line>`、`b <func>` | 设置断点；无参数列出所有断点 |
| `tbreak` | | `tbreak <line>`、`tbreak <file>:<line>` | 一次性断点，命中后自动删除 |
| `clear` | `cl` | `clear`、`clear <bp#>`、`clear <file>:<line>`、`clear <func>` | 删除断点；详见 3.2 |
| `disable` | | `disable [bp#]` | 禁用断点（无编号作用于最近设置的断点） |
| `enable` | | `enable [bp#]` | 启用断点（无编号作用于最近设置的断点） |
| `ignore` | | `ignore <N>` | 忽略最近设置断点的前 N 次命中 |
| `condition` | | `condition <expr>` | 给最近设置的断点设置条件表达式 |
| `commands` | | `commands [bp#]` … `end` | 为断点设置命中时自动执行的命令列表 |
| `jump` | | — | **不支持**：`*** jump is not supported (f_lineno is read-only in this VM)` |
| `debug` | | — | **不支持**：提示改用 `interact`（但 `interact` 也受限） |
| `run` / `restart` | | — | **不支持**：`*** run/restart are not supported inside the debugger` |
| `post_mortem` | `pm` | — | **不支持**：`*** post-mortem is not supported (text traceback only)` |

补充说明：

- **`b` 的三种位置形式**（当前实现按 `:` 分割，`b <func>:<line>` 会被解析成 `file=<func>`、`line=<line>`，**不支持函数名 + 行号**）：
  - `b 12`：在当前帧所在文件的第 12 行设断点；
  - `b app.pyl:12`：在文件 `app.pyl` 第 12 行设断点（Windows 路径可用 `D:\path\app.pyl:12`，按最后一个 `:` 分割）；
  - `b add`：按函数名 `add` 设断点，匹配任意文件中的同名函数（按 `co_name`），在**函数调用事件**停住；此时形参已经可见，可用 `p a`、`a` 查看。
- **`tbreak`** 只接受 `line` 或 `file:line`，传函数名会提示 `*** tbreak expects file:line`。
- **`b` 无参数**输出形如 `Breakpoint 1 at app.pyl:12` 或 `Breakpoint 2 at add`；没有断点时输出 `No breakpoints.`。
- **`clear` 的歧义**：`clear 12` 是“删除编号为 12 的断点”，不是删除第 12 行；按行删除请用 `clear app.pyl:12`。无参数时删除当前行断点（`curframe.f_lineno`）。
- **`disable` / `enable`**：`disable 1` 按编号；`disable` 无参数作用于最近设置的断点（`_last_bp`）。`enable` 同理。
- **`condition`**：只接受一个表达式参数，作用于**最近设置的断点**（不解析断点编号前缀）。表达式在命中帧的 `f_globals` 副本 + `f_locals` 环境中 `eval`；求值异常或结果非真都视为不命中。因此应写 `b 12` 后 `condition i == 3`；写成 `condition 1 i == 3` 会把 `1 i == 3` 当表达式，导致条件永远不成立。
- **`ignore`**：只接受一个整数参数 N，作用于最近设置的断点（实现中若 N 恰好是已有断点编号，会先按编号选中该断点；因此不要依赖编号形式，推荐刚设完断点立刻 `ignore N`）。不接受 `ignore <bp#> <N>` 两参数形式（会报 `*** ignore expects an integer`）。
- **`commands [bp#]`**：不带编号时作用于最近设置的断点；随后逐行读命令，直到单独一行 `end`。命中该断点时依次执行这些命令；如果命令中没有 `c`/`s`/`n`/`q` 等要求继续或退出的命令，执行完自动继续（不会停下）。适合在断点处打印日志后继续：

  ```text
  (Pdb) b 7
  (Pdb) commands 1
  (Pdb) p i
  (Pdb) end
  (Pdb) c
  ```

### 3.2 查看与求值

| 命令 | 别名 | 语法 | 说明 |
|---|---|---|---|
| `list` | `l` | `l`、`ll` | 显示当前帧当前行附近源码（当前行前 5 行到后 5 行，受文件边界限制），当前行标 `->`；`ll` 与 `l` 相同 |
| `where` | `w`、`bt` | `w` | 打印调用栈；`>` 标记当前帧，格式 `func(file:line)` |
| `up` | `u` | `u` | 切换到上一层调用帧（影响 `p`/`l`/`a` 等使用的当前帧）；到顶提示 `*** Oldest frame` |
| `down` | `d` | `d` | 切换到下一层调用帧；到底提示 `*** Newest frame` |
| `args` | `a` | `a` | 打印当前帧的位置形参（`co_varnames[:co_argcount]` 且在 `f_locals` 中）；不含 `*args` / `**kwargs` / 普通局部变量 |
| `p` | | `p <expr>` | 在当前帧环境求值并打印 `repr`；求值异常打印 `*** Type: msg` |
| `pp` | | `pp <expr>` | 与 `p` 相同（未做额外美化） |
| `whatis` | | `whatis <expr>` | 打印值的类型名 `type(v).__name__` |
| `display` | | `display <expr>` | 添加显示表达式；每次行/调用/断点停靠时（`user_line` 路径）在提示符前打印 `expr = repr`；`user_return`、`user_exception` 与 `commands` 自动命中路径不打印 |
| `undisplay` | | `undisplay [expr]` | 删除指定显示表达式；表达式不在列表中（或无参数）时清空全部 |
| `interact` | | `interact` | **受限**：只打印 `*** interact is limited: f_locals is a register snapshot`，不会进入交互子 shell |
| `alias` | | `alias <name> <expansion>`、`alias` | 定义命令别名（替换首 token）；无参数列出全部别名 |
| `unalias` | | `unalias <name>` | 删除别名 |
| `help` | `h` | `h`、`help` | 打印固定命令摘要 |

未匹配任何命令的输入走 `default`：

- 以 `!` 开头：`exec` 执行后面的语句（例如 `!print(x)`、`!lst.append(1)`），异常打印 `*** Type: msg`。
- 其他：按表达式求值，结果非 `None` 时打印 `repr`。
- 因为 `f_locals` 是寄存器快照，`!x = 1` 这类**重新绑定局部变量**不会写回被调试帧；但修改可变对象（如 `!lst.append(1)`）会作用在原对象上。

`p` / 条件表达式 / `display` 的求值环境是 `curframe.f_globals.copy()` 再 `update(curframe.f_locals)`；因此可以读到当前帧的全局名和局部名，但写操作不会回到被调试帧。

### 3.3 别名速查

| 输入 | 等价命令 |
|---|---|
| `b` | `break` |
| `bt` | `where` |
| `cl` | `clear` |
| `c` / `cont` | `continue` |
| `q` | `quit` |
| `s` | `step` |
| `n` | `next` |
| `r` | `return` |
| `l` | `list` |
| `a` | `args` |
| `u` | `up` |
| `d` | `down` |
| `w` | `where` |
| `h` | `help` |

---

## 4. 调试行为与示例

### 4.1 停靠时机

- `Pdb.runcall(func, ...)` / `Pdb.run(...)` 初始 `_step=True`，会停在目标函数/代码的**调用事件**（第一行执行之前）；此时 `p` 只能看到形参，看不到函数体第一条语句赋值的局部变量。
- `pdb.set_trace()` / `breakpoint()` 停在调用者的下一行（行事件），调用语句之前的变量都已就绪。
- 行断点在执行该行之前停住；`p` 看到的是该行尚未执行的状态。
- 函数断点 `b func` 停在函数调用事件，形参已绑定。
- 默认 `settrace` 后端下，**每个异常事件都会停住**，包括被 `try/except` 捕获的异常：先打印 `Exception: <repr>`，再进入 `(Pdb) ` 提示符。直接 `c` 可继续。例如：

  ```text
  (Pdb) Exception: ValueError('boom')
  (Pdb) c
  ```

  当前没有 `ignore exception` / 异常过滤命令。`backend='monitoring'` 下异常停靠目前不生效（见第 6 节）。

### 4.2 示例：行断点、查看源码/栈/变量

```python
# demo.py
def add(a, b):
    s = a + b
    return s

def main():
    r = add(2, 3)
    return r

print('RESULT', main())
```

脚本驱动（`Pdb(stdin=StringIO(...))`）输入：

```text
b add
c
w
p a
n
p s
a
l
c
```

实测输出（省略提示符重复部分；`demo.py` 共 9 行）：

```text
Breakpoint 1 at add
  <module>(demo.py:9)
  runcall()(build/Lib/debugger/bdb.pyl:443)
  main()(demo.py:6)
> add()(demo.py:2)
2
5
a = 2
b = 3
      1 def add(a, b):
      2     s = a + b
->    3     return s
      4
      5 def main():
      6     r = add(2, 3)
      7     return r
      8
      9 print('RESULT', main())
```

说明：`b add` 在 `add` 的调用事件停住（首行 `s = a + b` 执行前），此时 `p a` 为 2；`n` 执行首行后停在 `return s`，`p s` 为 5；`a` 打印位置形参；`w` 显示调用栈（包含 `runcall` 包装帧）；最后 `c` 运行到结束，输出 `RESULT 5`。

### 4.3 示例：条件断点、`display`、`ignore`、`commands`

```python
def loop(n):
    total = 0
    for i in range(n):
        total += i          # 第 4 行
    return total
```

**条件断点 + display**（注意 `condition` 不带断点编号）：

```text
(Pdb) b 4
Breakpoint 1 at loop.py:4
(Pdb) condition i == 3
Breakpoint condition: 'i == 3'
(Pdb) display total
Added display total
(Pdb) c
total = 3
(Pdb) p i
3
(Pdb) p total
3
(Pdb) c
```

`display` 输出在提示符之前；`condition` 使断点只在 `i == 3` 时命中。

**`ignore`（忽略前 2 次）**：

```text
(Pdb) tbreak 4
Temporary breakpoint at loop.py:4
(Pdb) ignore 2
(Pdb) c
(Pdb) p i
2
```

第 1、2 次命中被忽略，第 3 次（`i == 2`）停住；`tbreak` 命中后自动删除。

**`commands`（每次命中自动打印后继续）**：

```text
(Pdb) b 4
Breakpoint 1 at loop.py:4
(Pdb) commands 1
(Pdb) p i
(Pdb) end
(Pdb) c
0
1
2
3
4
```

`commands` 块里只有 `p i`，没有 `c`，命中后执行完命令自动继续；因此每次循环都打印 `i`，直到循环结束。

### 4.4 示例：`set_trace` / `--pdb` / `breakpoint`

见 2.1、2.2 的完整会话。`--pdb` 也支持 `-c` 内联代码：初始停在 `<cmd>:1` 的模块帧，例如：

```text
$ pylua --pdb -c "x = 1; print(x)"
(Pdb) w
> <module>(<cmd>:1)
(Pdb) c
1
```

注意内联代码只有一行时，`n` 会直接执行完整个模块帧并结束调试（不会停在下一行）；单行场景用 `p`/`c` 或改用脚本文件。

### 4.5 示例：监控后端 `backend='monitoring'`

```python
import io
import pdb

def f(x):
    y = x + 1
    return y

out = io.StringIO()
P = pdb.Pdb(stdin=io.StringIO('s\nn\nc\n'), stdout=out, backend='monitoring')
r = P.runcall(f, 1)
print(r, out.getvalue().count('(Pdb)'))   # 2 3
```

监控后端使用 `sys.monitoring` 的 `DEBUGGER_ID`（tool 0）：

- 要求 tool 0 当前空闲；否则 `Pdb(...)` 在 `set_trace`/`runcall` 阶段抛 `ValueError("monitoring backend requires sys.monitoring.DEBUGGER_ID (tool 0) to be free")`。
- 全局注册 `PY_START` / `PY_RESUME` / `PY_RETURN` / `RAISE`，并在每个 code 首次 `PY_START` 时用 `set_local_events(DEBUGGER_ID, code, LINE)` 开启该 code 的行事件。
- 同一 VM 同时只应有一个 monitoring 调试器；退出/异常路径会释放 tool id。
- 行断点、单步、`set_trace` 等可用；**异常停靠目前不生效**（见第 6 节）。

### 4.6 示例：`bdb` 程序化断点与钩子

```python
import bdb

def work(n):
    t = 0
    for i in range(n):
        t += i
    return t

events = []
class MyBdb(bdb.Bdb):
    def user_line(self, frame):
        events.append((frame.f_code.co_name, frame.f_lineno))
        self.set_continue()

b = MyBdb()
b.set_break(work.__code__.co_filename, 4)   # 用 co_filename 精确匹配；第 4 行 t = 0
result = b.runcall(work, 3)                 # result == 3
print(events)                               # [('work', 4)]
print(len(b.get_all_breaks()))              # 1
```

要点：

- `set_break(filename, lineno, ...)` 的 `filename` 必须与运行时 `frame.f_code.co_filename` 完全一致（与启动路径写法有关），最稳妥的写法是取目标函数 `__code__.co_filename`。
- `Bdb.runcall` 返回函数返回值；若调试过程中 `q`/`BdbQuit`，返回 `None`。
- `Bdb.run` 对 `exec` 的 `locals` 参数是“合并进 globals 副本”的语义，不会回写调用者的 `locals` 字典。

---

## 5. bdb API 参考

### 5.1 `bdb.Bdb`

```python
class Bdb:
    def __init__(self, backend='settrace')
```

`backend` 可选 `'settrace'`（默认）或 `'monitoring'`。

| 方法 | 说明 |
|---|---|
| `reset()` | 清除停止/单步状态（不清断点） |
| `set_trace()` | 在当前调用者帧安装跟踪（`backend='monitoring'` 时走 monitoring 后端） |
| `run(cmd, globals=None, locals=None)` | 执行代码字符串并跟踪；`globals` 缺省 `{'__name__': '__main__'}`；`locals` 合并到 `globals` 副本；捕获 `BdbQuit` |
| `runcall(func, *args, **kwds)` | 调用函数并跟踪；返回函数返回值，`BdbQuit` 时返回 `None` |
| `set_continue()` | 继续，不再单步（仍受断点/异常事件影响） |
| `set_step()` | 进入单步（每条行事件/调用事件停） |
| `set_next(frame)` | 单步跳过：在当前帧下一个不同行号停 |
| `set_return(frame)` | 运行到 `frame` 返回时停（触发 `user_return`） |
| `set_until(frame, lineno=None)` | 设置目标行；当前实现按 `f_lineno != lineno` 判定停靠（见 6.1） |
| `set_quit()` | 置退出标志、关闭跟踪、清除 monitoring tool |
| `set_break(filename, lineno, temporary=False, cond=None, funcname=None)` | 设置断点，返回 `Breakpoint`；`funcname` 非空且 `lineno == 0` 时设函数断点 |
| `clear_break(filename, lineno)` | 删除指定位置断点，返回 bool |
| `clear_func_break(funcname)` | 删除函数断点，返回 bool |
| `clear_all_breaks()` | 清空全部断点 |
| `get_break(filename, lineno)` | 取单个 `Breakpoint` 或 `None` |
| `get_breaks(filename, lineno)` | 返回列表（0 或 1 个） |
| `get_file_breaks(filename)` | 返回该文件全部 `Breakpoint` 列表 |
| `get_all_breaks()` | 返回 `{filename: [Breakpoint, ...]}`；函数断点放在 `'<functions>'` 键下 |
| `get_break_by_number(n)` | 按编号查断点（含函数断点） |
| `clear_break_by_number(n)` | 按编号删除断点，返回 bool |
| `get_stack(frame, tbidx=None)` | 返回 `(stack, index)`；`stack` 为 `[(frame, lineno), ...]`（从最外层到最内层），`index` 默认指向最内层 |
| `trace_dispatch(frame, event, arg)` | trace 回调分发入口 |

用户钩子（子类重写）：

```python
def user_line(self, frame): ...        # 行事件/调用事件命中时
def user_return(self, frame, retval): ...  # set_return 命中返回时
def user_exception(self, frame, arg): ...  # 异常事件
```

默认实现均为空操作。`set_quit()` 后在下一次分发时抛出 `bdb.BdbQuit`。

### 5.2 `bdb.Breakpoint`

| 属性/方法 | 说明 |
|---|---|
| `file` | 文件名（函数断点也记录该字段，但查找键是 `funcname`） |
| `line` | 行号（函数断点为 0） |
| `temporary` | 命中后自动删除 |
| `cond` | 条件表达式字符串或 `None` |
| `funcname` | 函数名（函数断点） |
| `number` | 断点编号（从 1 递增） |
| `ignore` | 剩余忽略次数；每次命中先减 1，为 0 才可能停 |
| `hits` | 检查次数（断点启用时每次检查都会 +1，即使被 ignore/条件过滤） |
| `enabled` | 是否启用 |
| `commands` | 命中时自动执行的命令行列表 |
| `__repr__` | 形如 `Breakpoint 1 at 'file':12`，含 `(temporary)`/`cond=...`/`ignore=...`/`disabled` 等标注 |

### 5.3 `bdb.BdbQuit`

`q` / EOF 触发 `BdbQuit`。`Bdb.run` / `Bdb.runcall` 内部捕获它并结束调试；在 `set_trace()` 直接会话中它可能向脚本上层传播（见 6.1）。

---

## 6. 限制与已知偏差（使用前必读）

以下均为当前仓库实现的实际行为（部分与 CPython 不同）。

### 6.1 pdb 命令行为差异

1. **停住时不自动显示源码/栈顶**：只输出 `(Pdb) ` 提示符；请用 `l`、`w`。
2. **异常事件默认会停**：`settrace` 后端对每个异常事件（包括被 `try/except` 捕获的）调用 `user_exception`，打印 `Exception: repr` 并等待输入；没有异常过滤/忽略命令，只能 `c` 继续。`backend='monitoring'` 当前异常停靠不生效（RAISE 回调路径传入原始异常对象，与 `user_exception` 的 `(type, value, tb)` 元组约定不一致，回调异常被吞掉，实测不会因异常停住）。
3. **`until` 不是 CPython 语义**：`set_until` 的停靠条件是 `frame.f_lineno != lineno`，因此 `until N` 会停在同帧“下一个行号不等于 N”的行；`until`（无参数）在行事件停靠时相当于跳过一行；从调用事件停靠时会立刻停在函数首行。需要“运行到某行”时请用 `b <line>` + `c`，或 `n`/`r`。
4. **`condition` 不带断点编号**：`condition <expr>` 作用于最近设置的断点；`condition 1 i > 0` 会把 `1 i > 0` 当表达式（求值失败 → 永不命中）。
5. **`ignore` 只收一个数字**：`ignore <N>` 作用于最近设置的断点；`ignore 1 2` 会报 `*** ignore expects an integer`。
6. **`b func:line` 不支持**：会被解析成文件名 `func`、行号 `line`；`tbreak func` 也不支持（只接受行号/文件:行号）。
7. **`clear <数字>` 是断点编号**，不是行号；按行删除用 `clear <file>:<line>`。
8. **`q` / EOF 在直接会话中的后果**：在 `Pdb.runcall` / `Pdb.run` 中 `BdbQuit` 被捕获，返回 `None`；在 `pdb.set_trace()` / `breakpoint()` / `pylua --pdb` 会话中，`q` 会抛出未捕获的 `BdbQuit`，脚本以回溯和退出码 1 结束。交互调试时可用 `c` 运行完脚本，或接受该退出行为。
9. **`interact` / `debug` / `jump` / `run` / `restart` / `pm` / `post_mortem`** 均不支持（见 3.1 表格）；没有 `sys.call_tracing`；没有 Ctrl+C / 信号中断（`nosigint` 仅存形参）。
10. **无 post-mortem 帧对象**：异常 `__traceback__` 仍是文本快照，`pm` / `post_mortem` 明确报不支持。
11. **构造器兼容形参**：`completekey`、`skip`、`nosigint`、`colorize` 当前无实际功能（无 Tab 补全、无 skip 过滤、无信号、无颜色）。
12. **`p` / `pp`** 都只是 `repr`，没有 `pprint` 美化；`whatis` 只打印类型名；`a` 只打印位置形参，不含 `*args`/`**kwargs`/普通局部变量。
13. **`display` 的输出范围**：只在 `user_line`（行/调用/断点停靠）路径打印；`commands` 自动命中、`user_return`（`--Return--`）和 `user_exception`（异常停靠）路径不会打印 `display`。

### 6.2 帧、局部变量与尾调用

- `f_locals` 是按寄存器重建的**只读字典快照**：`p`、条件表达式、`display` 可读；`!x = ...`、`interact` 写回不生效。可修改对象本身（如 `!lst.append(1)`）。
- `f_lineno` / `f_lasti` 只读；不支持 `jump` / 改写行号。
- 模块帧的 `f_locals` 即 `f_globals`。
- 监控/跟踪开启时，尾调用**不复用帧**，`f_back` 保留完整调用链；正常执行（未调试）时 `return f(...)` 仍走 TCO 帧复用，因此非调试态下尾调用帧不可见。
- 协程/生成器：帧缓存会在协程 close/死亡后把旧帧标记为 `dead`；存活协程帧由引擎 `co_roots` 保活（既有语义）。当前不支持按线程/协程枚举所有帧；`sys._current_frames()` 在本 VM 返回 `{0: 当前帧}`，每线程独立 VM 互不可见。
- 局部变量名依赖 `.plc` v18/v19 的调试信息；v16/v17 旧 `.plc` 的 `f_locals` 只有形参；`--strip` 会清掉局部变量段。

### 6.3 monitoring 后端与 tool id

- `backend='monitoring'` 占用 `sys.monitoring.DEBUGGER_ID`（tool 0）；若 tool 0 已被占用，`set_trace`/`runcall` 抛 `ValueError`。同一 VM 同时只应有一个 monitoring 调试器。
- `sys.monitoring` 的 tool id 3/4 保留给 `sys.settrace`/`sys.setprofile` 兼容桥，`use_tool_id(3|4, ...)` 抛 `ValueError`。
- `C_RETURN` / `C_RAISE` 必须与 `CALL` 同时设置；`BRANCH` 是伪事件，`set_events(BRANCH)` 会展开为 `BRANCH_LEFT|BRANCH_RIGHT`（`get_events` 只返回展开后的位）。
- 异常事件回调抛错会被吞掉并保留原异常（避免长跳重入无限回溯），这也是 monitoring 后端异常停靠不生效的直接原因之一。

### 6.4 其他

- `breakpoint()` 的默认钩子忽略传入的 `*args` / `**kwds`；只有 `PYTHONBREAKPOINT=0` 会关闭，`PYTHONBREAKPOINT=module:func` 形式不支持（非 `0` 值一律走默认钩子）。
- `pylua --pdb` 在脚本首行停住；脚本的 `__main__`、`sys.argv`、脚本目录（`sys.path[0]`）语义保持不变。
- `pdb` / `bdb` 顶层模块是转发 shim，`pdb.Pdb.__module__ == 'debugger.pdb'`、`bdb.Bdb.__module__ == 'debugger.bdb'`；用 `isinstance`/类身份比较不受影响。
- `sys.settrace` / `sys.setprofile` 的兼容桥细节、事件位值、Frame/Code 属性清单见 [内置调试功能支持](内置调试功能支持.md) 第 2–4 节。
- 远程附加（`--debug-listen` / `sys.remote_exec`）、采样剖析（`profiling.sampling`）、火焰图不在当前实现范围。

---

## 7. 排错与常见问题

| 现象 | 原因/处理 |
|---|---|
| `*** source not available` | `co_filename` 对应的源文件不可读（内嵌/删除了源文件）；`l`/`ll` 不可用，其余命令仍可用 |
| 断点设了但不停 | 确认文件路径与 `frame.f_code.co_filename` 一致（建议用 `code = func.__code__; P.set_break(code.co_filename, line)`）；确认 `b` 没把 `func:line` 当成文件名；确认 `enabled` 为真、`ignore` 已耗尽、`condition` 可求值为真 |
| `condition` 不生效 | 检查是否多写了断点编号（应为 `condition <expr>`）；表达式异常会被当作 False |
| `ignore` 报 `*** ignore expects an integer` | 用了 `ignore 1 2`；改为先选中最近断点再 `ignore 2` |
| `tbreak` 报 `*** tbreak expects file:line` | 传了函数名；`tbreak` 只支持行号或 `file:line` |
| `--pdb` / `set_trace()` 输入 `q` 后脚本报 `BdbQuit` | 当前实现：直接会话中 `q` 抛 `BdbQuit`；用 `c` 跑完，或在 `runcall`/`run` 中驱动调试 |
| `p` 报 `NameError` 但变量明明存在 | 可能停在调用事件（函数体尚未执行）或行断点执行前；用 `n` 执行当前行后再查看；或该 `.plc` 是旧版无局部变量调试信息 |
| 修改局部变量不生效 | `f_locals` 是只读快照；只能修改可变对象，不能重绑定局部名 |
| `backend='monitoring'` 报 tool 0 被占用 | 先 `sys.monitoring.free_tool_id(sys.monitoring.DEBUGGER_ID)`（若确实空闲）或换用默认 `settrace` 后端 |
| 调试时尾调用帧看不到 | 未启用跟踪时引擎走 TCO 帧复用；启用调试/跟踪后才会保留帧链 |
| 条件/单步在异常处总停下 | `settrace` 后端异常事件默认停靠；`c` 继续即可，当前无异常过滤命令 |
