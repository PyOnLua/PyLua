# os 模块（原生内核 `_os` + 脚本前端 `os`）设计与使用说明

> 原生内核：`_os`，源码 `src/runtime/stdlib_os.cpp`，惰性注册
> 脚本前端：`stdlib/os.pyl`（平台路径模块 `ntpath`/`posixpath` 另见标准库）
> 相关：[locale](locale.md)、[io](io.md)、[tty/pty 终端与伪终端](tty_pty终端与伪终端模块设计及使用说明.md)、`subprocess`（标准库）

## 1. 定位与设计

`os` 采用“**原生系统调用薄底座 + 脚本路径/遍历层**”：

- **`_os` 原生内核**：
  - 系统调用：`getenv/putenv/unsetenv/environ`、`system`、`remove`、`getcwd/chdir`、`listdir`、`mkdir/rmdir/makedirs`、`rename/replace`、`realpath`、`chmod/access`、`strerror`、`cpu_count`、`urandom`、`getpid`、`islink`、`utime`；
  - 低层 fd：`open/close/read/write/lseek/fdopen` 与 `O_*` 常量；
  - POSIX 终端/伪终端与进程原语（仅 `_WIN32` 之外的 `stdlib_os_posix.cpp` 注册）：`openpty`、`forkpty`、`fork`、
    `login_tty`、`setsid`、`pipe`、`_exit`、`waitpid`、`execlp`、`get_blocking`、`set_blocking`、`isatty`、`ttyname`，
    及按平台定义的 `O_NOCTTY`/`O_NONBLOCK`/`O_CLOEXEC`/`WNOHANG`/`WUNTRACED`/`WCONTINUED` 常量；`os.pyl` 在
    `name != 'nt'` 时条件转出，Windows 不暴露（详见[tty/pty 终端与伪终端](tty_pty终端与伪终端模块设计及使用说明.md)）；
  - 平台常量：`sep`、`pathsep`、`name`（`nt`/`posix`）、`curdir`、`pardir`、`SEEK_*`、`F_OK/X_OK/W_OK/R_OK`；
  - `_os.path` 子模块：`exists/isfile/isdir/join/basename/dirname/splitext/getsize/abspath` 热小函数；
  - `stat`/`stat_result`：原生直接实现（字段、序列下标与长度均为原生；`_os_stat` 保留原始 10 元组底座）；
  - `environ` 是原生环境快照字典；`os.pyl` 用 `_Environ(dict)` 包装，写/删同步 `putenv/unsetenv`，使子进程能看到变更。
- **编码边界**：本仓 `str` 内部恒 UTF-8；系统边界（环境变量、文件名、`getenv`/`environ`）按 `locale.getpreferredencoding()` 与 UTF-8 互转（`codec.cpp` 归口）。
- **脚本前端 `os.pyl`**：
  - 原样转出 `_os` 函数/常量（同一函数对象再绑定，调用开销不变）；
  - `os.environ` 同步写环境；`os.walk(top)` 物化目录树列表（非生成器；不跟随符号链接目录递归；访问失败子树静默跳过；dirs/files 排序）；
  - `os.scandir(top)` 薄脚本实现（`DirEntry.name/path/is_dir/is_file/is_symlink/stat/__fspath__`，支持 `with`/迭代/`close`；`follow_symlinks=False` 仍按跟随处理，见已知问题）；
  - `os.fspath` 只接受 `str`；`fsencode/fsdecode` 以 UTF-8 + `surrogateescape` 近似；
  - 按平台挂载 `os.path = ntpath` 或 `posixpath`，并在 `sys.modules` 注册 `os.path`；`os.path.realpath = _os.realpath`。
- **线程安全**：`_os` 调用直接走平台 API；进程级环境变量是全局共享的，多个 VM 线程并发改 `os.environ` 需自行同步。

## 2. 接口概览

### 2.1 常用函数

| 类别 | 接口 |
|---|---|
| 环境 | `getenv` `putenv` `unsetenv` `environ` |
| 目录/文件 | `getcwd` `chdir` `listdir` `mkdir` `makedirs` `rmdir` `remove` `rename` `replace` `realpath` `islink` `stat` `walk` `scandir` |
| 权限/属性 | `chmod` `access` `utime` `strerror` |
| 进程/系统 | `system` `getpid` `cpu_count` `urandom` |
| fd | `open` `close` `read` `write` `lseek` `fdopen` |
| POSIX 终端/进程（仅 POSIX） | `openpty` `forkpty` `fork` `login_tty` `setsid` `pipe` `_exit` `waitpid` `execlp` `get_blocking` `set_blocking` `isatty` `ttyname` |
| 路径 | `os.path.join/basename/dirname/splitext/abspath/exists/isfile/isdir/getsize`，`fspath` `fsencode` `fsdecode` |
| 常量 | `sep` `pathsep` `name` `curdir` `pardir` `altsep` `extsep` `linesep` `devnull` `SEEK_*` `O_*` `F_OK/X_OK/W_OK/R_OK`；POSIX 另含 `O_NOCTTY` `O_NONBLOCK` `O_CLOEXEC` `WNOHANG` `WUNTRACED` `WCONTINUED` |

## 3. 使用示例

```python
import os

print(os.name in ('nt', 'posix'))
print(os.sep in ('/', '\\'), os.curdir, os.pardir)
print(os.getpid() > 0, os.cpu_count() >= 1)
print(len(os.urandom(8)) == 8)

cwd = os.getcwd()
print(isinstance(cwd, str), os.path.isdir(cwd))

base = os.path.basename(cwd)
print(isinstance(base, str))
print(os.path.join('a', 'b'))
print(os.path.splitext('file.tar.gz'))

# 环境变量（设置后 getenv 可见；示例键使用唯一名，结束后删除）
key = '_PYLUA_OS_DOC_DEMO'
os.environ[key] = '123'
print(os.getenv(key))
del os.environ[key]
print(os.getenv(key) is None)

# fd 读写示例：写临时文件再读回
p = os.path.join(cwd, '_os_doc_tmp.txt')
try:
    fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_BINARY)
    os.write(fd, b'hello')
    os.close(fd)
    fd = os.open(p, os.O_RDONLY | os.O_BINARY)
    print(os.read(fd, 5))
    os.close(fd)
finally:
    try:
        os.remove(p)
    except OSError:
        pass
```

预期输出（路径分隔符/平台相关）：

```
True
True . ..
True True
True True
<当前目录名>
a\b            # POSIX 为 a/b
('file.tar', '.gz')
123
True
b'hello'
```

## 4. 限制与注意事项

- **`os.stat`/`stat_result`** 由原生 `_os` 直接提供；`st_mode` 等字段语义按本仓 `stat_result` 定义，第三方库若依赖完整 `os.stat_result` 字段（`st_atime_ns` 等）需核对[已知问题](../已知问题.md)。
- **`os.scandir` 的 `follow_symlinks=False`**：当前实现仍按跟随处理（缺原生 `lstat` 底座）。
- **`os.walk` 不是生成器**：返回 `(root, dirs, files)` 元组列表；不跟随符号链接目录递归；访问失败子树静默跳过。
- **`os.fspath` 只收 `str`**：`bytes` 路径不支持；`fsencode/fsdecode` 为 UTF-8/surrogateescape 近似，不是完整文件系统编码。
- **`os.system`**：直接调用 C `system`，返回值/平台语义按宿主；安全敏感场景避免拼接不可信输入。
- **`os.environ` 是进程全局**：多 VM 线程并发修改可能竞争；`putenv`/`unsetenv` 的线程安全性由平台 CRT 决定。
- **路径**：Windows 分隔符为反斜杠；`_os.path` 热函数按平台路径规则；不要混用 POSIX 假设。
- **fd 对象**：`os.open` 返回整数 fd；`os.fdopen` 包装为 `File` 对象；`os.close` 后继续读写抛 `OSError`。
- **`system`/`remove` 等失败**：抛 `OSError` 子类（`FileNotFoundError` 等），errno 映射见标准库 `errno`。
- **POSIX 终端/进程原语**：`openpty`/`forkpty`/`fork`/`login_tty`/`setsid`/`waitpid`/`execlp`/`get_blocking`/`set_blocking`/`isatty`/`ttyname` 与 `pipe`/`_exit` 仅在 POSIX 实现并由 `os.pyl` 条件转出，Windows 上不存在（`hasattr(os, 'fork')` 为 `False`）；`execlp` 只接受 `str` 参数；`waitpid` 返回原始 wait status。fork 的多 VM 线程限制见[tty/pty 终端与伪终端](tty_pty终端与伪终端模块设计及使用说明.md)。

## 5. 相关文档

- [locale 模块](locale.md)
- [io 模块](io.md)
- [tty/pty 终端与伪终端模块设计及使用说明](tty_pty终端与伪终端模块设计及使用说明.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [多线程使用说明与示例](../多线程使用说明与示例.md)
