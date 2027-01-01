# tty / pty 终端与伪终端模块设计及使用说明

> 模块名：`termios`（POSIX 原生内置模块）、`tty`（`stdlib/tty.pyl`）、`pty`（`stdlib/pty.pyl`）
> 原生实现：`src/runtime/stdlib_termios.cpp`、`src/runtime/stdlib_os_posix.cpp`（`_os` POSIX 原语）
> 脚本前端：`stdlib/tty.pyl`、`stdlib/pty.pyl`、`stdlib/os.pyl`
> 参考基线：CPython 3.15 `Lib/tty.py`、`Lib/pty.py`、`Modules/termios.c` 与 `posixmodule.c` 终端/进程原语
> 平台口径：POSIX-only（Linux/macOS/BSD）；Windows 上 `termios`/`tty`/`pty` 不可导入（与 CPython 一致）
> 相关文档：[标准库说明](../标准库说明.md)、[os 模块](os.md)、[已知问题](../已知问题.md)、[socket 网络基础库](socket网络基础库使用说明及示例.md)
> 回归用例：`tests/suite/984_tty_termios.pyl`、`tests/suite/985_pty_fork_spawn.pyl`

本文面向两类读者：需要做原始终端输入（raw/cbreak 模式、窗口大小、终端属性查询）或伪终端（pty）交互脚本的
编写者，以及维护 `termios` 原生层与 `os` POSIX 原语的开发者。接口按 CPython 3.15 接口级对齐，与 CPython 的
差异和平台限制见[已知问题](../已知问题.md)。

> 一句话理解：
>
> - `termios` 是**终端属性原生底座**：读写 `struct termios`（标志位、波特率、控制字符）与终端窗口大小。
> - `tty` 是**终端模式便捷层**：把 `termios` 属性切换成 raw / cbreak 模式，并转出 `termios` 公开名称。
> - `pty` 是**伪终端工具层**：创建主/从端、fork 带控制终端的子进程、在伪终端中 `spawn` 命令并在父子间复制字节流。
> - 三者的公共 POSIX 依赖（`openpty`/`forkpty`/`fork`/`login_tty`/`setsid`/`waitpid`/`execlp` 等）由
>   `_os`/`os` 提供；Windows 上不注册这些接口，脚本侧也条件转出，保证 `import os` 不受影响。

---

## 1. 定位与整体设计

### 1.1 三层结构

```text
业务代码: import tty / import pty / import termios
  ▼
stdlib/tty.pyl                 CPython tty.py 移植（脚本层）
  │  cfmakeraw / cfmakecbreak / setraw / setcbreak
  │  from termios import *（error / tcgetattr / TCSAFLUSH 等再转出）
  ▼
stdlib/pty.pyl                 CPython pty.py 移植（脚本层）
  │  openpty / fork / spawn / _read / _copy / _open_terminal
  ▼
termios 原生内置模块             src/runtime/stdlib_termios.cpp（POSIX-only，惰性注册）
  │  tcgetattr / tcsetattr / tcgetwinsize / tcsetwinsize
  │  tcflush / tcflow / tcdrain / tcsendbreak + 常量表 + error 类
  ▼
_os / os 的 POSIX 原语          src/runtime/stdlib_os_posix.cpp + stdlib/os.pyl
  │  openpty / forkpty / fork / login_tty / setsid / pipe / _exit
  │  waitpid / execlp / get_blocking / set_blocking / isatty / ttyname
  ▼
libc（<termios.h> / posix_openpt+ptsname / fork / waitpid / execvp / ioctl / fcntl）
```

设计原则：

- **`termios` 为原生内置模块，不做 `.pil` 外置插件**：它与 `_os`/`_time` 同属 OS 底座，无 GC 对象模型状态；
  内置后单文件 `embed` 构建也能使用 `tty`/`pty`，且避免 Windows 上为 POSIX-only 模块维护插件构建分支。
- **`tty`/`pty` 全部保持纯脚本**：逐函数对照 CPython 3.15 实现（含 `pty.fork` 的 3.15 `os.pipe` 同步握手与
  `os._exit` 失败兜底），便于后续随 CPython 行为演进。
- **`_os` 只补最小必要原语**：不引入 `fcntl` 模块或完整进程管理兼容层；`os.pyl` 在 `name != 'nt'` 分支条件转出，
  Windows 上 `os` 模块保持原有接口，`hasattr(os, 'fork')` 为 `False`（`socketserver.pyl` 等已有消费者依赖此判断）。

### 1.2 `termios` 属性模型

`termios.tcgetattr(fd)` 返回长度为 7 的 `list`，与 CPython 完全同形：

```text
[iflag, oflag, cflag, lflag, ispeed, ospeed, cc]
  0      1      2      3       4        5      6
```

- `0..3`：C 标志位（按宿主 `tcflag_t` 宽度取值，整型）。
- `4/5`：输入/输出波特率（`cfgetispeed`/`cfgetospeed`；取值与模块转出的 `B*` 常量同域）。
- `6`：控制字符数组 `cc`，长度固定为 `NCCS`，元素通常是**长度为 1 的 `bytes`**。
- **非规范模式（`ICANON` 为 0）**下，`cc[VMIN]` 与 `cc[VTIME]` 返回 `int`（CPython 同型；`tty.setraw` 返回的
  旧模式也遵循此规则）。
- `tcsetattr(fd, when, attrs)` 只接受 7 元 `list`；`cc` 必须为 `NCCS` 元 `list`，元素接受**单字节 `bytes`** 或
  **整数**（0–255 经 `cc_t` 截断；`tty.cfmakeraw` 会把 `VMIN/VTIME` 设为整数，必须兼容）。
- `tcsetattr` 从 `attrs` 读取 `ispeed/ospeed` 后调用 `cfsetispeed/cfsetospeed`，再调用 `tcsetattr(fd, when, &mode)`；
  不修改传入列表。

### 1.3 异常模型

`termios.error` 是模块级独立异常类，**继承 `Exception` 而非 `OSError`**（与 CPython `PyErr_NewException
("termios.error", NULL, NULL)` 一致）：

- 终端 syscall 失败（如 `EBADF`、`ENOTTY`、`EINVAL`）抛 `termios.error(errno, strerror)`，`args` 两项；
- `fd` 为负数时按 CPython `fildes` 转换规则抛 `ValueError('file descriptor cannot be a negative integer (...)')`；
  超出 `int` 范围抛 `OverflowError`；
- `tcsetattr` 参数结构错误抛 `TypeError`（如非 7 元列表、`cc` 长度不为 `NCCS`、`cc` 元素非单字节 bytes/整数）；
- `tcsetwinsize` 序号长度/项类型错误抛 `TypeError`，行/列超出 `unsigned short` 范围抛 `OverflowError`；
- `tty` 通过 `from termios import *` 再转出 `error`，因此 `pty.spawn` 中 `except tty.error` 与 `termios.error` 同源。

### 1.4 `_os` POSIX 原语设计

新增原语集中在 `src/runtime/stdlib_os_posix.cpp`，在 `stdlib_reg_os` 中仅 `#ifndef _WIN32` 注册并逐个由
`stdlib/os.pyl` 条件转出：

| 原语 | 行为与语义 |
|---|---|
| `os.openpty()` | 返回 `(master_fd, slave_fd)`；主端用 `posix_openpt(O_RDWR \| O_NOCTTY)` + `grantpt` + `unlockpt` + `ptsname`（互斥保护静态缓冲）打开从端，两 fd 均设 `FD_CLOEXEC`（PEP 446 非继承）；失败路径关闭已开 fd 并抛 `OSError` |
| `os.forkpty()` | fork 子进程并把从端设为子进程控制终端/stdio；返回 `(pid, master_fd)`，**子进程返回 `(0, -1)`**（master 已在子进程关闭，与 CPython 实测一致）；子进程初始化只用 async-signal-safe 系统调用，失败 `_exit(127)` |
| `os.fork()` | `fork()` 返回子进程 pid（子进程为 0）；失败抛 `OSError` |
| `os.login_tty(fd)` | 依次 `setsid()`、`ioctl(TIOCSCTTY)`、`dup2(fd,0/1/2)`，并在 `fd > 2` 时关闭 `fd`；任一步失败抛 `OSError` |
| `os.setsid()` | 创建新会话；失败抛 `OSError` |
| `os.pipe()` | 创建管道并返回 `(read_fd, write_fd)`，两 fd 设 `FD_CLOEXEC` |
| `os._exit(status)` | 立即以 `status` 终止进程，不运行清理/缓冲刷新（同步 `pty.fork` 回退路径失败兜底） |
| `os.waitpid(pid, options)` | 返回 `(pid, raw_status)`；`EINTR` 自动重试；`ECHILD` 等映射到 `ChildProcessError` 等 `OSError` 子类 |
| `os.execlp(file, arg0, ...)` | 以 PATH 搜索执行 `execvp`；`file` 与各参数须为 `str` 且不得内嵌 NUL；成功不返回，失败抛 `OSError`（带文件名）；未提供 `arg0` 时抛 `ValueError`（CPython 兼容） |
| `os.get_blocking(fd)` | `fcntl(F_GETFL)`，`O_NONBLOCK` 未置返回 `True`，否则 `False`；`EBADF` 抛 `OSError` |
| `os.set_blocking(fd, blocking)` | 按 `pyl_truthy(blocking)` 开关 `O_NONBLOCK`，返回 `None` |
| `os.isatty(fd)` | 返回 `isatty(fd) == 1` 的布尔值；无效 fd 返回 `False`（CPython 同型） |
| `os.ttyname(fd)` | 用 `ttyname_r` 取从端路径并转 UTF-8 `str`；非终端/无效 fd 抛 `OSError` |

常量 `O_NOCTTY`/`O_NONBLOCK`/`O_CLOEXEC`/`WNOHANG`/`WUNTRACED`/`WCONTINUED` 在宿主定义时注册并由 `os.pyl`
按 `hasattr` 转出。

### 1.5 fd 所有权、阻塞与线程模型

- **fd 由调用方关闭**：`openpty`/`forkpty` 返回的 master/slave 都归调用方；`forkpty` 父进程负责 close(slave)
  并最终 close(master)（`pty.fork`/`pty.spawn` 已实现），子进程只保留被 `login_tty` 复制到 0/1/2 的从端。
- **阻塞语义**：`pty.spawn`/`_copy`、`select`、`read`/`write` 都是同步阻塞调用，在调用线程的 VM 上直接执行；
  不接入 `asyncio`/`greenthread` 调度器，也不使用 `_blocking` worker。需要并发交互或超时控制时，调用方应
  使用 `os.set_blocking(master_fd, False)` + `select` 自行循环，或把 `pty.spawn` 放到独立 `threads` VM 线程。
- **fork 约束**：`fork`/`forkpty` 只复制调用线程，子进程继承父进程的分配器/锁状态。`os.forkpty` 的 child
  在返回 `(0, -1)` 前不分配 C++ 堆对象（`pty.fork` 回退路径的同步握手也只用管道/系统调用）；仍建议在
  **单 VM 线程**、无其他线程持锁时调用。多 VM 线程与 mimalloc 环境下 fork 的注意事项见[已知问题](../已知问题.md)。
- **无每 VM 持久状态**：三个模块均不保存 GC 对象图；`termios` 原生函数只处理后端 `struct termios`、int、bytes、
  list，异常类在模块注册时创建（`__create_class__` 重入路径用 `Root` 规范持有实参，文件内以
  `maybe-reentrant`/`non-reentrant` 注释标注）。

---

## 2. 接口说明

### 2.1 `termios`（原生模块）

| 函数 | 签名 | 说明 |
|---|---|---|
| `tcgetattr` | `tcgetattr(fd) -> list` | 读取终端属性，返回 7 元 `[iflag, oflag, cflag, lflag, ispeed, ospeed, cc]`；`fd` 可为整数或带 `fileno()` 的对象（如 `sys.stdin`） |
| `tcsetattr` | `tcsetattr(fd, when, attributes) -> None` | 设置终端属性；`when` 取 `TCSANOW`/`TCSADRAIN`/`TCSAFLUSH`；`attributes` 为 7 元 list，`cc` 元素接受单字节 `bytes` 或 `int` |
| `tcgetwinsize` | `tcgetwinsize(fd) -> (rows, cols)` | `ioctl(TIOCGWINSZ)` 读取窗口大小；平台无该 ioctl 时抛 `NotImplementedError` |
| `tcsetwinsize` | `tcsetwinsize(fd, winsize) -> None` | 设置窗口大小；`winsize` 为 2 元序列（当前实现支持 `list`/`tuple`），行/列 0–65535 |
| `tcflush` | `tcflush(fd, queue) -> None` | 丢弃输入/输出队列；`queue` 取 `TCIFLUSH`/`TCOFLUSH`/`TCIOFLUSH` |
| `tcflow` | `tcflow(fd, action) -> None` | 暂停/恢复输入输出；`action` 取 `TCOOFF`/`TCOON`/`TCIOFF`/`TCION` |
| `tcdrain` | `tcdrain(fd) -> None` | 等待所有输出发送完成 |
| `tcsendbreak` | `tcsendbreak(fd, duration) -> None` | 发送 break；`duration` 语义同系统调用 |
| `error` | 异常类 | 继承 `Exception` 的独立异常类；syscall 失败时为 `error(errno, strerror)` |

公开常量按平台条件注册（与 CPython `Modules/termios.c` 常量表同源），包括但不限于：

- 波特率：`B0`、`B50`…`B4000000` 及平台定义的 `B57600`/`B115200` 等；
- 标志与掩码：`IGNBRK`、`BRKINT`、`IGNPAR`、`PARMRK`、`INPCK`、`ISTRIP`、`INLCR`、`IGNCR`、`ICRNL`、`IXON`、
  `IXANY`、`IXOFF`、`OPOST`、`ECHO`、`ECHOE`、`ECHOK`、`ECHONL`、`ECHOCTL`、`ICANON`、`IEXTEN`、`ISIG`、
  `NOFLSH`、`TOSTOP`、`PARENB`、`PARODD`、`CSIZE`、`CS5`–`CS8`、`CSTOPB`、`CREAD`、`CLOCAL`、`CRTSCTS` 等；
- 控制字符下标：`VINTR`、`VQUIT`、`VERASE`、`VKILL`、`VEOF`、`VTIME`、`VMIN`、`VSTART`、`VSTOP`、`VSUSP`、
  `VEOL`、`VEOL2`、`VREPRINT`、`VDISCARD`、`VWERASE`、`VLNEXT` 等与 `NCCS`；
- `when`/`queue`/`action` 常量：`TCSANOW`、`TCSADRAIN`、`TCSAFLUSH`、`TCIFLUSH`、`TCOFLUSH`、`TCIOFLUSH`、
  `TCOOFF`、`TCOON`、`TCIOFF`、`TCION`；以及平台提供的 `TCGETS`/`TCSETS*`/`TIOC*` 等。

### 2.2 `tty`（脚本模块）

| 符号 | 说明 |
|---|---|
| `IFLAG`/`OFLAG`/`CFLAG`/`LFLAG`/`ISPEED`/`OSPEED`/`CC` | 7 元属性列表下标（0–6） |
| `cfmakeraw(mode) -> None` | 原地修改 `mode`：清 POSIX raw 需要清除的 `iflag`/`oflag`/`cflag`/`lflag` 标志，`CC` 转为新 list 并设 `VMIN=1`/`VTIME=0` |
| `cfmakecbreak(mode) -> None` | 原地修改 `mode`：清 `ECHO`/`ICANON`，`CC` 转新 list 并设 `VMIN=1`/`VTIME=0` |
| `setraw(fd, when=TCSAFLUSH) -> list` | 读取当前属性、构造 raw 模式并设置，返回**切换前**的属性列表 |
| `setcbreak(fd, when=TCSAFLUSH) -> list` | 同上，切换到 cbreak 模式 |
| `__all__` | `["cfmakeraw", "cfmakecbreak", "setraw", "setcbreak"]` |

`from termios import *` 会把 `termios` 的所有非下划线公开名（包括 `error`、`tcgetattr`、`tcsetattr`、`TCSAFLUSH`、
各常量）绑定到 `tty` 模块全局，因此 `tty.tcgetattr`、`tty.error`、`tty.TCSAFLUSH` 均可用（CPython 同型）。

### 2.3 `pty`（脚本模块）

| 符号 | 说明 |
|---|---|
| `STDIN_FILENO`/`STDOUT_FILENO`/`STDERR_FILENO` | `0`/`1`/`2` |
| `CHILD` | `0`（`fork`/`spawn` 子进程判定 pid） |
| `openpty() -> (master_fd, slave_fd)` | 优先 `os.openpty()`；失败回退 `_open_terminal()` 打开 `/dev/ptyXY` + `os.open('/dev/ttyXY', O_RDWR)`；若存在 `fcntl` 模块则尝试 `ioctl(I_PUSH, ...)`（本仓无 `fcntl`，该分支自然跳过） |
| `fork() -> (pid, master_fd)` | 优先 `os.forkpty()`；子进程尝试 `os.setsid()`（已为会话首进程会失败并被吞掉）；失败回退 `openpty()` + `os.pipe()` 握手 + `os.fork()` + 子进程 `os.login_tty(slave_fd)` + `os._exit(1)` 失败兜底 |
| `spawn(argv, master_read=_read, stdin_read=_read) -> int` | `argv` 可为 `str`（转为 1 元 tuple）或字符串序列；`fork()` 后子进程 `os.execlp(argv[0], *argv)`；父进程保存/切换/恢复 stdin 的 raw 模式（stdin 非 tty 时按 `tty.error` 跳过），运行 `_copy()` 复制 master↔stdout/stdin，关闭 master 并返回 `waitpid(pid, 0)[1]` 原始状态码 |
| `_read(fd) -> bytes` | 默认读函数：`os.read(fd, 1024)` |
| `_copy(master_fd, master_read=_read, stdin_read=_read) -> None` | 父进程复制循环；若 master 处于阻塞模式，临时切非阻塞并在 `finally` 恢复；用 `select` 在 stdin/master/stdout 间缓冲复制（高水位 4096） |
| `_open_terminal() -> (master_fd, tty_name)` | 旧式 `/dev/ptyXY` 枚举回退（遍历 `pqrstuvwxyzPQRST` × `0123456789abcdef`） |
| `__all__` | `["openpty", "fork", "spawn"]` |

### 2.4 本轮新增的 `os` 原语与常量

见 §1.4 表格。脚本侧通过 `stdlib/os.pyl` 在 `name != 'nt'` 时显式 `from _os import ...` 转出：

```text
openpty forkpty fork login_tty setsid pipe _exit waitpid execlp
get_blocking set_blocking isatty ttyname
O_NOCTTY O_NONBLOCK O_CLOEXEC WNOHANG WUNTRACED WCONTINUED（按宿主定义条件出现）
```

Windows 侧保持 `os` 模块原状：上述名称不存在（`hasattr(os, 'fork') == False`）。

---

## 3. 快速开始与使用示例

> 下列示例均在 POSIX 环境用 `build/pylua` 实跑验证；涉及交互式 stdin 的片段在非终端环境下
> `tcgetattr(0)` 会抛 `termios.error`，这是预期行为（`pty.spawn` 已自动处理）。

### 3.1 查看/修改终端属性与窗口大小

```python
import os
import termios
import tty

master, slave = os.openpty()
try:
    mode = termios.tcgetattr(slave)
    print(len(mode), len(mode[tty.CC]) == termios.NCCS)
    print(isinstance(mode[tty.CC][0], bytes))

    termios.tcsetwinsize(slave, (24, 80))
    print(termios.tcgetwinsize(slave))          # (24, 80)

    old = tty.setraw(slave)
    raw = termios.tcgetattr(slave)
    print((raw[tty.LFLAG] & termios.ICANON) == 0)
    print(raw[tty.CC][termios.VMIN], raw[tty.CC][termios.VTIME])  # 1 0

    # 返回的 old 可直接回写恢复（canonical 模式下 cc 为单字节 bytes）
    termios.tcsetattr(slave, termios.TCSAFLUSH, old)
    print((termios.tcgetattr(slave)[tty.LFLAG] & termios.ICANON) != 0)
finally:
    os.close(master)
    os.close(slave)
```

`termios.tcgetattr/tcsetattr` 也接受带 `fileno()` 的对象：

```python
import sys, termios

try:
    mode = termios.tcgetattr(sys.stdin)
    print(len(mode))
except termios.error:
    print('stdin is not a terminal')
```

### 3.2 `tty.setraw` 读取单字符输入（交互式）

```python
import sys
import tty

old = tty.setraw(sys.stdin)
try:
    # raw 模式下 read 直接返回，不等待回车；MIN=1/TIME=0
    ch = sys.stdin.read(1)
    print('got:', repr(ch))
finally:
    tty.tcsetattr(sys.stdin, tty.TCSAFLUSH, old)
```

注意：`setraw`/`setcbreak` 只返回旧 mode，**恢复终端状态是调用方责任**（务必放在 `finally` 中，避免异常退出后
终端停留在 raw 模式）。`cfmakeraw`/`cfmakecbreak` 直接原地修改列表，适合需要先做其他调整再一次性 `tcsetattr`
的场景。

### 3.3 用 `pty.openpty()` 建立主从伪终端

```python
import os
import pty
import select
import termios
import tty


def read_exact(fd, n, timeout=2.0):
    out = b''
    while len(out) < n:
        r, w, x = select.select([fd], [], [], timeout)
        if not r:
            break
        chunk = os.read(fd, 1024)
        if not chunk:
            break
        out += chunk
    return out


master, slave = pty.openpty()
old = tty.setraw(slave)          # 关闭回显/行缓冲，字节原样往返
try:
    os.write(master, b'ping')
    print('slave  <-', read_exact(slave, 4))       # b'ping'
    os.write(slave, b'pong')
    print('master <-', read_exact(master, 4))      # b'pong'
finally:
    termios.tcsetattr(slave, termios.TCSAFLUSH, old)
    os.close(master)
    os.close(slave)
```

### 3.4 用 `pty.fork()` 在伪终端中运行子进程

```python
import os
import pty
import select

pid, master_fd = pty.fork()
if pid == pty.CHILD:
    # 子进程：stdin/stdout/stderr 已指向伪终端从端，且为会话首进程
    os.execlp('sh', 'sh', '-c', 'printf "child says hello\\n"; exit 3')
else:
    data = b''
    while True:
        r, w, x = select.select([master_fd], [], [], 2.0)
        if not r:
            break
        try:
            chunk = os.read(master_fd, 1024)
        except OSError:      # 从端全部关闭后部分系统在 master 上报 EIO 而非 EOF
            break
        if not chunk:
            break
        data += chunk
    os.close(master_fd)
    waited_pid, status = os.waitpid(pid, 0)
    print(waited_pid == pid, status >> 8, b'child says hello' in data)  # True 3 True
```

`pty.fork` 子进程失败退出时回退路径会调用 `os._exit(1)`，不会继续执行调用方脚本；父进程应始终
`waitpid` 回收并关闭 master。

### 3.5 用 `pty.spawn()` 交互式运行命令

```python
import pty


def master_read(fd):
    return pty._read(fd)


spawn_status = pty.spawn(['sh', '-c', 'printf "spawn-output\\n"; exit 0'])
print('status:', spawn_status)     # raw wait status；正常退出为 0
```

`spawn` 会把伪终端主端输出写到当前进程的 stdout，并默认从 stdin 读取输入；在自动化脚本中若不需要读取 stdin，
可传入返回 `b''` 的 `stdin_read` 关闭输入方向：

```python
import pty

st = pty.spawn(['sh', '-c', 'exit 0'], pty._read, lambda fd: b'')
print(st == 0)      # True
```

### 3.6 非阻塞/超时读写终端

```python
import os
import select
import pty

master, slave = pty.openpty()
print('blocking:', os.get_blocking(master))      # True
os.set_blocking(master, False)
print('blocking:', os.get_blocking(master))      # False
try:
    os.write(master, b'x\n')
    r, w, x = select.select([slave], [], [], 0.5)
    print('ready:', bool(r))
finally:
    os.set_blocking(master, True)
    os.close(master)
    os.close(slave)
```

### 3.7 平台判断（Windows 缺省提示）

```python
import os

if os.name == 'nt':
    print('termios/tty/pty are POSIX-only')
else:
    import termios, tty, pty
    print('terminal modules ready')
```

---

## 4. 限制与注意事项

- **平台可用性**：`termios`、`tty`、`pty` 仅 POSIX 注册。Windows 上 `import termios` 失败，`tty`/`pty` 因导入
  `termios` 同样失败；`os` 不暴露 §2.4 的原语与常量。这是与 CPython 一致的行为。`os.pipe`/`os._exit` 当前也仅在
  POSIX 实现（Windows CPython 有这两个接口，属本仓偏差）。
- **无 `fcntl` 模块**：`pty.openpty()` 的旧式 `/dev/ptyXY` 回退分支里导入 `fcntl` 失败会直接返回已打开的
  `(master_fd, slave_fd)`，不会执行 Solaris 风格 `I_PUSH`；Linux/macOS 正常路径走 `os.openpty()`，不依赖 `fcntl`。
- **`pty.spawn` 语义**：同步阻塞、无信号处理（与 CPython 同）；输出写到当前进程真实 stdout（`os.write(1, ...)`），
  会污染库调用方输出流；需要捕获/过滤时请用 `pty.fork()+select` 或 `_copy` 自定义回调。
- **与异步/协程集成**：本模块不感知 `asyncio`/`greenthread`/`Fiber` 调度器，阻塞读写会占住当前 VM 线程；
  多任务场景请使用非阻塞 fd + 宿主事件循环（`asyncio.add_reader` 等），或把交互进程放入独立 `threads` VM 线程。
- **fork 限制**：`os.fork`/`os.forkpty` 与 CPython 一样只适合单 VM 线程/无其他线程持锁时使用；多线程 VM 进程中
  fork 后子进程可能继承不一致的分配器/锁状态。`pty.fork` 回退路径使用 `os.pipe()` 握手确保父进程先关闭从端
  副本，子进程在握手完成前不继续执行，避免从端关闭阻塞。
- **`os.execlp` 参数形态**：仅接受 `str`（本仓路径/命令行统一 UTF-8，不支持 `bytes`/PathLike），且至少提供
  `file` 与 `argv[0]` 两个参数；失败抛 `OSError`（含 file 名）。
- **`waitpid` 返回原始状态**：返回 `(pid, status)` 原始 wait status（与 CPython 同），本仓未提供
  `os.waitstatus_to_exitcode`；退出码需按平台位布局解析（POSIX 通常 `status >> 8`），或直接判断 `status == 0`。
- **`tcsetwinsize` 接收序列**：当前实现仅接受 `list`/`tuple`（CPython 接受任意序列）；行/列必须 0–65535。
- **`termios` 常量平台差异**：常量表按 `#ifdef` 裁剪，Linux/macOS/BSD 提供的集合略有差异；脚本应只依赖当前
  平台存在的常量（可用 `hasattr(termios, ...)` 探测），不要硬编码数值。
- **终端状态恢复**：`tty.setraw/setcbreak` 不自动恢复；异常/退出路径请用 `try/finally` 回写返回的旧 mode。
- **`getpass` 现状**：本轮提供 termios 底座后，`getpass` 尚未接入回显关闭逻辑（见[已知问题](../已知问题.md)）。
- **文件描述符关闭**：`pty.openpty`/`pty.fork`/`pty.spawn` 返回/持有的 fd 由调用方负责关闭；`spawn` 正常路径会
  关闭 master 并 `waitpid`，异常路径下需按 `finally` 自行清理。
- **资源与错误**：`openpty` 失败会把半开 fd 全部关闭并保留 `errno`；`login_tty` 失败直接抛 `OSError`；使用
  `termios.tcsetattr` 时若传入错误长度的列表会在 syscall 前抛 `TypeError`。

---

## 5. 相关文档与源码

- 源码：
  - 原生 `termios`：`src/runtime/stdlib_termios.cpp`（模块注册 `stdlib_reg_termios`，懒注册表 `rt_lifecycle.cpp`）
  - `_os` POSIX 原语：`src/runtime/stdlib_os_posix.cpp`、`src/runtime/stdlib_os.cpp`（调用 `stdlib_reg_os_posix`）
  - 脚本模块：`stdlib/tty.pyl`、`stdlib/pty.pyl`、`stdlib/os.pyl`
- 回归用例：`tests/suite/984_tty_termios.pyl`、`tests/suite/985_pty_fork_spawn.pyl`
- 相关文档：
  - [标准库说明](../标准库说明.md)（三层架构与 `termios`/`tty`/`pty` 条目）
  - [已知问题](../已知问题.md)（平台/线程限制与偏差清单）
  - [os 模块](os.md)（本轮新增 POSIX 原语说明）
  - [socket 网络基础库使用说明及示例](socket网络基础库使用说明及示例.md)（`select` 基础）
  - [asyncio使用说明与示例](asyncio使用说明与示例.md)（异步边界说明）
  - [多线程使用说明与示例](../多线程使用说明与示例.md)（`threads` 与隔离进程交互）
