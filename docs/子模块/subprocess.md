# subprocess 子进程模块使用说明及示例

> 模块名：`subprocess`（脚本前端 `stdlib/subprocess.pyl` + 内建原生原语 `__sub_spawn`）
> 原生底座：`src/runtime/stdlib_os.cpp` 中的 `__sub_spawn(cmd, mode[, encoding, errors, env])`（与 `os.system` 共用）
> 接口基线：CPython 3.15.2 `subprocess` 常用接口子集；口径为**主要接口兼容**，偏差见 §6
> 回归用例：`tests/suite/247_subprocess.pyl`、`571_subprocess_popen.pyl`、`698_stdlib_p0_fixes.pyl`、`702_stdlib_round5.pyl`、`896_lazy_native_imports.pyl` 及相关 CLI/编码用例
> 相关：[os](os.md)、[shutil](shutil.md)、[io](io.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)

---

## 1. 定位与设计

### 1.1 分层与组成

```text
业务代码: import subprocess
  ▼
stdlib/subprocess.pyl（纯脚本前端）
  ├─ 常量：PIPE / DEVNULL / STDOUT / CREATE_NO_WINDOW
  ├─ 结果/异常：CompletedProcess / CalledProcessError
  ├─ Popen：同步执行 + stdout/stderr 文件对象形状（StringIO/BytesIO）
  ├─ run / check_output / getoutput / getstatusoutput
  ├─ 命令构造：_build_cmd / _quote_win / _with_cwd / _env_list
  └─ 调用内建 __sub_spawn（原生，非独立 _subprocess 模块、无 .pil）
        ▼
stdlib_os.cpp :: __sub_spawn
  ├─ Windows：系统目录 cmd.exe /c <cmd>
  ├─ POSIX：/bin/sh -c <cmd>（iOS 沙箱不可用）
  ├─ 同步创建进程 + 等待；stdout/stderr 经临时文件捕获/丢弃
  ├─ mode 位：1 捕获 stdout、2 捕获 stderr、4 无窗口、8 丢弃 stdout、16 丢弃 stderr
  └─ 返回 (returncode, out, err)；encoding=None 时 out/err 为“原始字节装进 str”
```

- **同步执行模型**：`__sub_spawn` 创建子进程后立即等待其结束，用临时文件承接 stdout/stderr，读回后删除临时文件并返回 `(rc, out, err)`。`Popen` 构造时即完成执行与回收，随后提供 `poll/wait/communicate` 等文件对象形状接口，不是真正的后台进程或流式管道。
- **恒 shell 执行**：无论 `shell=True` 还是 `shell=False`，最终都经 shell 启动：Windows 为系统目录下 `cmd.exe /c <cmd>`，POSIX 为 `/bin/sh -c <cmd>`。`shell` 参数在脚本层被接收但不改变执行方式；列表参数在 Windows 走 `_quote_win` 引用/转义，在 POSIX 走 `shlex.quote`，拼成命令字符串后仍交给 shell。
- **状态与线程**：脚本层无可变全局状态；`Popen` 实例保存 `args`、`env`、`returncode`、`stdout`/`stderr` 快照和 `_out`/`_err`；原生层无共享全局状态，临时文件按次创建并清理。执行是阻塞调用，会占用当前 VM 线程直到子进程退出；不同线程/VM 可并发调用，互不共享句柄或缓存，但子进程继承/替换的环境与工作目录由各次调用参数决定。
- **依赖与部署**：`subprocess` 是纯脚本模块，依赖 `io`、`os`、`shlex` 以及内建 `__sub_spawn`；没有 `_subprocess` 模块或外置 `.pil`。`__sub_spawn` 随 `os` 原生注册挂到 builtins；embed 裁剪时保留 `subprocess` 脚本及 `os` 原生/脚本依赖即可。iOS 平台禁用 `exec`，调用会抛 `RuntimeError`。

### 1.2 能力边界

- **已支持**：`run`、`Popen`、`check_output`、`getoutput`、`getstatusoutput`、`CompletedProcess`、`CalledProcessError`、`PIPE`/`DEVNULL`/`STDOUT`/`CREATE_NO_WINDOW`；`capture_output`、`hide`、`stdout/stderr`、`check`、`encoding`/`errors`、`text`/`universal_newlines`、`cwd`、`env`、`executable`（列表参数首项替换）、`creationflags`（仅 `CREATE_NO_WINDOW` 位生效）。
- **未实现/限制**：无 `call`、`check_call`、`TimeoutExpired`、`SubprocessError`、`list2cmdline` 等；无真正后台进程/实时流/`stdin` 管道；`communicate(input=...)` 不支持；`timeout` 不生效；`send_signal/terminate/kill` 为空操作；`Popen.pid` 恒为 `-1`；`shell` 参数被忽略；`Popen` 接收的 `bufsize`、`preexec_fn`、`close_fds`、`startupinfo`、`start_new_session`、`pass_fds`、`user`/`group`/`extra_groups`、`umask`、`pipesize`、`process_group` 等参数仅收参不生效（完整列表见 §6）。
- **平台差异**：Windows 列表参数/`cwd` 含 `"`、换行、`%` 会被拒绝以防 cmd.exe 注入；Windows `cmd.exe` 的引号/元字符语义与 POSIX `sh` 不同；Windows `getoutput/getstatusoutput` 的 ` 2>&1` 拼接会使 `echo` 输出多一个尾随空格，且 `getstatusoutput` 只剥 `\n` 不剥 `\r`。

---

## 2. 常量、结果与异常

### 2.1 常量

| 名称 | 值 | 说明 |
|---|---|---|
| `PIPE` | `-1` | `stdout=PIPE`/`stderr=PIPE` 时捕获对应输出 |
| `DEVNULL` | `-3` | 丢弃对应输出（原生实现仍写临时文件，读回阶段丢弃） |
| `STDOUT` | `-2` | 仅用于 `stderr=STDOUT`：捕获 stderr 后拼到 stdout 结果（非 OS 句柄合并） |
| `CREATE_NO_WINDOW` | `0x08000000` | Windows 创建进程不建窗口标志；`creationflags` 中仅此位被识别 |

### 2.2 `CompletedProcess`

```python
class CompletedProcess:
    def __init__(self, rc, out=None, err=None, args=None)
```

| 成员 | 说明 |
|---|---|
| `returncode` | 子进程退出码（整数） |
| `stdout` | 捕获的 stdout；未捕获为 `None`；`stdout=DEVNULL` 在 `run` 中为 `''` |
| `stderr` | 捕获的 stderr；未捕获或 `stderr=STDOUT` 时为 `None`；`stderr=DEVNULL` 在 `run` 中为 `''` |
| `args` | 原始 `args` |
| `__repr__` | `CompletedProcess(returncode=<rc>)` |
| `check_returncode()` | `returncode != 0` 时抛 `CalledProcessError(returncode, self.args, self.stdout, self.stderr)` |

### 2.3 `CalledProcessError`

```python
class CalledProcessError(Exception):
    def __init__(self, returncode, cmd=None, output=None, stderr=None)
```

- 直接继承 `Exception`（没有 `SubprocessError` 父类）。
- 属性：`returncode`、`cmd`、`output`、`stdout`（与 `output` 相同）、`stderr`。
- 异常消息：`Command <repr(cmd)> returned non-zero exit status <returncode>`。
- 来源：`run(..., check=True)`、`check_output(...)`、`CompletedProcess.check_returncode()`、`Popen.check_returncode()`；未捕获输出时 `output`/`stderr` 可为 `None`。

---

## 3. 接口

### 3.1 `run`

```python
run(args, capture_output=False, hide=False, stdout=None, stderr=None,
    creationflags=0, check=False, encoding=None, errors=None, text=None,
    shell=False, cwd=None, input=None, timeout=None, **kwargs)
```

- `args`：`str`（原样交给 shell）或可迭代对象（每项 `str(x)` 后按平台引用/转义拼接）。
- `capture_output=True`：强制 `stdout=PIPE`、`stderr=PIPE`（覆盖显式传入的 `stdout`/`stderr`）。
- `hide=True`：把 `CREATE_NO_WINDOW` 并入 `creationflags`（仅 Windows 有意义；配合 `capture_output=True` 使用）。
- `stdout`/`stderr`：`None`（继承父进程对应流）、`PIPE`（捕获）、`DEVNULL`（丢弃）、`STDOUT`（仅 `stderr` 可用）。`stderr=STDOUT` 时脚本把捕获到的 stderr 追加到 stdout 结果，`CompletedProcess.stderr` 为 `None`；不是句柄级合并，不保证交错顺序。
- `text`/`encoding`/`errors` 与输出类型：

| 调用参数 | `run` 返回类型 | `Popen` 默认类型 | 说明 |
|---|---|---|---|
| 默认（`text=None, encoding=None`） | `str`（**未转码的原始字节形态**） | `bytes` | `run` 的旧口径：`legacy_text=True`，不主动解码；`Popen` 默认 `_text=False`，用 latin-1 还原为 bytes |
| `text=False, encoding=None` | `bytes` | `bytes` | 通过 `latin-1` 将原始字节装回 bytes |
| `text=True`/`universal_newlines=True, encoding=None` | `str`（仍未转码） | `str`（仍未转码） | 仅切换文本容器，不做字符集解码 |
| `encoding='utf-8'`（任意 `text`） | `str`（经 `pyl_codec_decode` 解码） | `str`（解码） | `encoding` 非 `str` 抛 `TypeError`；`errors` 须为 `str` 或 `None`，否则 `TypeError` |

- `check=True`：退出码非 0 时抛 `CalledProcessError(returncode, p.args, out, err)`，其中 `out`/`err` 为 `communicate` 返回值（未捕获时为 `None`，`DEVNULL` 时 `''`）。
- `shell`：接收但**忽略**；始终经 shell 执行。
- `cwd`：非空时在命令前加 `cd /d "<cwd>" && `（Windows）或 `cd <quoted> && `（POSIX）；不检查目录是否存在，由 shell 报错。
- `env`：通过 `**kwargs` 传给 `Popen`；`None` 继承父环境；`dict` 整体替换子进程环境（不合并父环境）。
- `input`：不支持 stdin 注入。`run(input=...)` 会先执行子进程，再在 `communicate` 抛 `NotImplementedError('Popen.communicate(input=...) is not supported')`（存在子进程已运行/已产生副作用的可能）。
- `timeout`：接收但**不生效**（`communicate` 忽略 timeout）；没有 `TimeoutExpired`。
- `**kwargs`：传给 `Popen`；常用 `env`、`executable`、`universal_newlines`；未知参数由 `Popen` 签名决定并可能抛 `TypeError`。
- 返回 `CompletedProcess`。

### 3.2 `Popen`

```python
Popen(args, bufsize=-1, executable=None, stdin=None, stdout=None, stderr=None,
      preexec_fn=None, close_fds=True, shell=False, cwd=None, env=None,
      universal_newlines=None, startupinfo=None, creationflags=0,
      restore_signals=True, start_new_session=False, pass_fds=(), *,
      user=None, group=None, extra_groups=None, encoding=None, errors=None,
      text=None, umask=-1, pipesize=-1, process_group=-1)
```

| 成员/参数 | 说明 |
|---|---|
| 构造 | **同步执行并回收**；构造返回时进程已结束、`returncode` 已确定；`args`、`env` 保存为属性；`pid=-1`、`stdin=None` |
| `stdout`/`stderr` 属性 | 仅当对应参数为 `PIPE` 时创建 `io.StringIO`（`_text` 为真）或 `io.BytesIO`（否则）；`stderr=STDOUT` 时 `stderr` 为 `None`、`stdout` 包含追加后的结果；其他值为 `None` |
| `_text` 判定 | `bool(text or universal_newlines or encoding is not None)`；`encoding` 存在时总是文本模式并解码 |
| `_out`/`_err` | 保存原始/文本结果（非文本模式为 bytes）；`communicate()` 直接返回它们（若对应流属性存在） |
| `poll()` | 立即返回 `returncode` |
| `wait(timeout=None)` | 立即返回 `returncode`，忽略 `timeout` |
| `communicate(input=None, timeout=None)` | `input is not None` 抛 `NotImplementedError`；否则返回 `(out, err)`，未捕获的流返回 `None`（`stdout`/`stderr` 属性为 `None` 时）；忽略 `timeout` |
| `check_returncode()` | 非 0 时抛 `CalledProcessError(returncode, self.args, self._out, self._err)`；注意传入的是 `_out`/`_err` 原始结果，不是文件对象 |
| `send_signal`/`terminate`/`kill` | 空操作，返回 `None`（进程已结束） |
| 上下文管理器 | `__enter__` 返回自身；`__exit__` 调用 `wait()` 并返回 `False`（不杀进程） |
| `executable` | 仅对列表 `args` 生效：替换 `parts[0]` 为 `str(executable)`；对字符串 `args` 忽略 |
| `stdin` | 接收但忽略，始终为 `None`，不建立 stdin 管道 |
| 其他 CPython 参数 | `bufsize`、`preexec_fn`、`close_fds`、`startupinfo`、`restore_signals`、`start_new_session`、`pass_fds`、`user`/`group`/`extra_groups`、`umask`、`pipesize`、`process_group` 等接收但不生效；`shell` 同样被忽略 |

- 读取 `p.stdout.read()` 会消费该 `StringIO`/`BytesIO` 的游标，但 `p.communicate()` 返回的是另存的 `_out`/`_err`，仍是完整内容（测试 571 实测 `p.stdout.read()` 后 `communicate()[0]` 仍为完整输出）。
- `Popen` 输出在构造时已完整缓冲到临时文件并读回，不是实时流；大输出会占用内存。

### 3.3 `check_output` / `getoutput` / `getstatusoutput`

| 接口 | 说明 |
|---|---|
| `check_output(args, encoding=None, errors=None, text=None, shell=False, cwd=None, **kwargs)` | 调用 `run(args, stdout=PIPE, encoding=encoding, errors=errors, text=text, shell=shell, cwd=cwd, **kwargs)`；退出码非 0 抛 `CalledProcessError(returncode, args, r.stdout, r.stderr)`；否则返回 `r.stdout`。默认（`text=None, encoding=None`）按 `run` 旧口径返回未转码 `str`；`text=False` 返回 bytes；给 `encoding` 则解码为 str |
| `getoutput(cmd, encoding=None, errors=None)` | 直接调用 `__sub_spawn(cmd + ' 2>&1', 1, encoding, errors)`，返回合并后的输出字符串（含尾换行，不剥离）；无 `cwd`/`env` 参数；`encoding=None` 时为原始字节形态 str，给 `encoding` 才解码 |
| `getstatusoutput(cmd, encoding=None, errors=None)` | 同上，返回 `(returncode, output.rstrip('\n'))`；**只剥 `\n`**，Windows 下保留 `\r`；`encoding=None` 时 output 为原始字节形态 str |

- `getoutput`/`getstatusoutput` 通过 shell 的 `2>&1` 做真正的 shell 级合并（与 `Popen(stderr=STDOUT)` 的“捕获后追加”不同）。
- Windows 下 `getoutput('echo world')` 实际执行 `echo world 2>&1`，实测输出 `'world \r\n'`（`echo` 后多一个尾随空格）；`getstatusoutput('echo world')` 返回 `(0, 'world \r')`（`rstrip('\n')` 留下 `\r`）。POSIX shell 无此尾随空格差异。
- `getstatusoutput('exit 9')` 返回 `(9, '')`（无输出）；`getoutput` 不做退出码检查。

---

## 4. 命令构造、引用与安全

### 4.1 `args` 与 `executable`

- `args` 为 `str`：原样传给 shell，不自动引用；命令中的空格、引号、重定向、`&&`、`|` 等均由调用方负责（同时也是 shell 注入面）。
- `args` 为列表/可迭代：每项转 `str(x)` 后按平台拼接：
  - Windows：`_quote_win`；POSIX：`shlex.quote`；
  - `executable` 非 `None` 时仅替换列表首项（字符串 args 忽略）；
  - 仍经 shell 执行（`shell=False` 不改变）。
- `args` 非字符串且不可迭代（如整数）会抛 `TypeError`（`'int' object is not iterable`）。

### 4.2 Windows `_quote_win` 规则

- **拒绝字符**：任一列表参数包含 `"`、`\n`、`\r`、`%` 时抛 `ValueError('subprocess: argument contains a character unsupported under cmd.exe: ...')`，避免引号跳出/换行/环境变量展开造成命令注入。
- **空白/空串**：参数为空串或含空格/制表符/垂直制表符时，整体加双引号；尾部连续反斜杠在闭合引号前加倍（避免 `\"` 被 `CommandLineToArgvW` 当成字面引号吞掉闭合引号）。
- **cmd 元字符**：不在引号内的 `& | < > ^ ( )` 逐字符前置 `^` 转义；引号内元字符作为字面量。
- **实测**：`run(['echo', 'a&echo', 'INJECTED'], stdout=PIPE)` 输出 `a&echo INJECTED`，不会拆成第二条命令（`698_stdlib_p0_fixes.pyl`）。
- **引号可见性**：因为最终经 cmd.exe，含空格参数加引号后对 `echo` 等内建命令可能原样显示引号：`run(['cmd', '/c', 'echo', 'a b'], capture_output=True, text=True).stdout.strip()` 为 `'"a b"'`（测试 571）。
- 列表参数不会自动处理 `%VAR%` 展开；含 `%` 直接拒绝。字符串 `args` 不做上述检查，调用方需自行处理。

### 4.3 `cwd`

- `cwd` 非空时在命令前拼接：
  - Windows：`cd /d "<cwd>" && <cmd>`；`cwd` 含 `"`、`\n`、`\r`、`%` 时抛 `ValueError('subprocess: cwd contains a character unsupported under cmd.exe: ...')`；
  - POSIX：`cd <shlex.quote(cwd)> && <cmd>`。
- 这是命令前缀，不改变父进程工作目录；`cwd` 不存在时由 shell 的 `cd` 失败，`&&` 后的命令不会执行，返回 shell 退出码。
- `cwd` 为空串/`None`/假值时不加前缀。

### 4.4 `env`

- `env=None`：继承父进程环境。
- `env=dict`：转换为 `K=V` 列表并**整体替换**子进程环境（不合并父环境）；键/值必须均为 `str`（否则 `TypeError('subprocess env keys/values must be str')`）；键含 `=` 或键/值含 NUL 抛 `ValueError('subprocess env: illegal key/value')`。
- 原生层还会校验条目非空、含 `=` 且键非空（`__sub_spawn env entry must be 'KEY=VALUE'`）。
- Windows 用 `CREATE_UNICODE_ENVIRONMENT` 构造 UTF-16 环境块并按名称不区分大小写排序；Windows 下 shell 本身用系统目录 `cmd.exe` 全路径启动，因此 `env` 不含 `PATH` 也能启动 shell，但子命令仍依赖环境中的 `PATH`。
- POSIX 用 `execve(_PATH_BSHELL, argv, envp)`，同样整体替换环境。
- 实测：`run('echo %PYLUA_SUB%', env={'PYLUA_SUB': 'sub-env'}, capture_output=True)` 输出 `sub-env`（Windows cmd 语法；POSIX 用 `$PYLUA_SUB`）。

### 4.5 原生 `__sub_spawn` 与错误

- 命令含内嵌 NUL 时抛 `ValueError`（`__sub_spawn: embedded null character in command` 或 `embedded null character in command`）。
- Windows 下命令不是合法 UTF-8 时抛 `ValueError('subprocess: command contains invalid UTF-8')`。
- `encoding`/`errors` 非 `str`（且非 `None`）抛 `TypeError`；`env` 列表元素非 `str` 抛 `TypeError`，非法条目抛 `ValueError`。
- 启动进程失败、临时捕获文件创建失败等 I/O 错误抛 `OSError`（`EXC_IO`）；命令不存在不会抛异常，由 shell 返回非 0 退出码（Windows cmd 通常 1 或 9009，POSIX 127）。
- POSIX 被信号终止时退出码为 `128 + signal`；Windows 为进程退出码 DWORD。

---

## 5. 示例

### 5.1 `run` 捕获、输出类型与 `encoding`

```python
import subprocess

r = subprocess.run('echo hello', capture_output=True)
print(repr(r.stdout.strip()), repr(r.stderr), r.returncode, type(r.stdout).__name__)
r = subprocess.run('echo hello', capture_output=True, text=False)
print(repr(r.stdout.strip()), type(r.stdout).__name__)
r = subprocess.run('echo hello', capture_output=True, encoding='utf-8')
print(repr(r.stdout.strip()), type(r.stdout).__name__)
```

实测输出（Windows）：

```text
'hello' '' 0 str
b'hello' bytes
'hello' str
```

- `run` 默认返回未转码的 `str`；`text=False` 返回 `bytes`；`encoding='utf-8'` 触发解码并返回 `str`（即使未传 `text=True`）。
- 去掉 `.strip()` 时 Windows 输出含 `\r\n`、POSIX 含 `\n`；跨平台脚本通常用 `.strip()` 或 `text/encoding` 处理。

### 5.2 `Popen` 同步执行与 `stderr=STDOUT`

```python
import subprocess

p = subprocess.Popen('echo pop', stdout=subprocess.PIPE)
print(p.returncode, p.pid, repr(p.stdout.read().strip()),
      repr(p.communicate()[0].strip()), p.poll(), p.wait())

p2 = subprocess.Popen('echo e 1>&2', stdout=subprocess.PIPE,
                      stderr=subprocess.STDOUT)
out, err = p2.communicate()
print(repr(out.strip()), err, p2.stderr, p2.returncode)

p3 = subprocess.Popen('echo pop', stdout=subprocess.PIPE, text=True)
print(repr(p3.communicate()[0].strip()), type(p3.communicate()[0]).__name__)
```

实测输出：

```text
0 -1 b'pop' b'pop' 0 0
b'e' None None 0
'pop' str
```

- `Popen` 构造即执行完成：`returncode` 立即为 0，`pid` 恒为 `-1`，`poll()`/`wait()` 立即返回 0。
- `p.stdout.read()` 后再 `communicate()` 仍返回完整内容；`stderr=STDOUT` 时 stderr 被追加到 stdout，`stderr` 属性与 `communicate` 的 err 均为 `None`。
- `Popen` 默认返回 `bytes`；`text=True` 且无 `encoding` 时返回未转码 `str`。

### 5.3 `check_output`、`getoutput` 与退出码

```python
import subprocess

r = subprocess.run('exit 5', capture_output=True)
print(r.returncode, repr(r.stdout), repr(r.stderr), repr(r))
try:
    subprocess.run('exit 7', check=True)
except subprocess.CalledProcessError as e:
    print(type(e).__name__, e.returncode, repr(e.cmd), repr(e.output), repr(e.stderr))

print(repr(subprocess.check_output('echo cap').strip()),
      type(subprocess.check_output('echo cap')).__name__)
print(repr(subprocess.check_output('echo cap', text=False).strip()),
      type(subprocess.check_output('echo cap', text=False)).__name__)
print(repr(subprocess.getoutput('echo world')))
print(subprocess.getstatusoutput('echo world'))
print(subprocess.getstatusoutput('exit 9'))
```

实测输出（Windows）：

```text
5 '' '' CompletedProcess(returncode=5)
CalledProcessError 7 'exit 7' None None
'cap' str
b'cap' bytes
'world \r\n'
(0, 'world \r')
(9, '')
```

- `run(..., check=True)` 未捕获输出时 `CalledProcessError.output/stderr` 为 `None`；`check_output` 默认返回未转码 `str`，`text=False` 返回 `bytes`。
- `getoutput` 返回含尾换行的原始输出；`getstatusoutput` 只剥 `\n`，Windows 下保留 `\r` 且 `echo` 因追加 ` 2>&1` 多一个尾随空格。

### 5.4 列表参数引用、`shell=False` 与 `env`

```python
import subprocess

out = subprocess.run(['echo', 'a&echo', 'INJECTED'],
                     stdout=subprocess.PIPE).stdout
print(repr(str(out).strip()))

r = subprocess.run('echo a && echo b', capture_output=True, shell=False)
print('shell-false', r.returncode, 'a' in r.stdout, 'b' in r.stdout)

r = subprocess.run('echo %PYLUA_SUB%', env={'PYLUA_SUB': 'sub-env'},
                   capture_output=True)
print('env', repr(r.stdout.strip()))

r = subprocess.run(['cmd', '/c', 'echo', 'a b'],
                   capture_output=True, text=True)
print('quote', repr(r.stdout.strip()))

for name, fn in (
    ('quote-pct', lambda: subprocess.run(['echo', '100%'])),
    ('cwd-dq', lambda: subprocess.run(['echo', 'x'],
                                      cwd='C:\\a" & echo INJECT')),
    ('env-key-eq', lambda: subprocess.run('echo x', env={'A=1': 'x'})),
    ('encoding-nonstr', lambda: subprocess.Popen('echo x', encoding=1)),
):
    try:
        fn()
    except Exception as e:
        print(name, type(e).__name__)
```

实测输出（Windows）：

```text
'a&echo INJECTED'
shell-false 0 True True
env 'sub-env'
quote '"a b"'
quote-pct ValueError
cwd-dq ValueError
env-key-eq ValueError
encoding-nonstr TypeError
```

- Windows 列表参数中的 `&` 被 `^` 转义，不会注入第二条命令；含 `%` 的参数和含 `"` 的 `cwd` 被直接拒绝。
- `shell=False` 仍经 shell 执行，`echo a && echo b` 两条命令都执行；`env` 整体替换环境；含空格参数经 cmd 引用后 `echo` 会显示引号。
- POSIX 下 `env` 示例应使用 `echo "$PYLUA_SUB"`，`cwd-dq` 的 Windows 注入守卫不适用；`shlex.quote` 负责 POSIX 引用。

### 5.5 不支持的 `input` 与 `timeout`

```python
import subprocess

try:
    subprocess.run('echo x', input='x', capture_output=True)
except Exception as e:
    print(type(e).__name__, str(e))

print('timeout-ignored', subprocess.run('echo x', timeout=1,
                                        capture_output=True).returncode)
```

实测结果：

```text
NotImplementedError Popen.communicate(input=...) is not supported
timeout-ignored 0
```

- `run(input=...)` 会先执行子进程（上面的 `echo x` 已实际向继承 stdout 打印 `x`），再在 `communicate` 抛 `NotImplementedError`；`timeout` 不生效。

---

## 6. 已知偏差与使用限制

1. **恒 shell，`shell` 无效**：无论 `shell=True/False`，Windows 一律 `cmd.exe /c`，POSIX 一律 `/bin/sh -c`；列表参数只是拼成 shell 命令行，不做直接 `execve`。字符串命令原样交给 shell，调用方负责引用与防注入。
2. **同步执行，无后台/流式**：`Popen` 构造时阻塞到子进程退出；`poll()`/`wait()` 立即返回；`pid=-1`；`stdin=None`；`communicate(input=...)` 不支持；`send_signal`/`terminate`/`kill` 空操作；无实时管道/逐行读取/并发等待；大输出整段缓冲到临时文件再读入内存。
3. **无 stdin/input/timeout**：`run(input=...)` 会先执行子进程再抛 `NotImplementedError`（注意副作用）；`run(timeout=...)`、`Popen.wait(timeout=...)`、`communicate(timeout=...)` 均忽略 timeout；没有 `TimeoutExpired`。需要超时/终止控制请在外部脚本或自行实现（本模块不提供进程句柄/信号控制）。
4. **输出类型旧口径**：`run` 默认返回未转码 `str`（原始字节装进 str），`Popen` 默认 `bytes`；`text=True`/`universal_newlines=True` 在无 `encoding` 时仍不转码；只有给 `encoding` 才经 `pyl_codec_decode` 解码。`check_output` 默认同 `run` 返回未转码 str（CPython 默认 bytes）；`getoutput`/`getstatusoutput` 无 `encoding` 时也返回原始字节形态 str。需要字节请用 `text=False` 或 `Popen` 默认；需要正确解码请显式给 `encoding`。
5. **`stderr=STDOUT` 非句柄合并**：脚本把捕获的 stderr 追加到 stdout 之后，顺序是“stdout 全部 + stderr 全部”，不保留交错顺序；`stderr` 属性/`communicate` 的 err 为 `None`。`capture_output=True` 会覆盖显式 `stdout`/`stderr` 为双 `PIPE`（此时 `stderr=STDOUT` 不生效）。
6. **`DEVNULL` 语义**：原生仍为对应流创建临时文件并在读回阶段丢弃；`run` 在 `stdout=DEVNULL`/`stderr=DEVNULL` 且未捕获时把对应字段置为 `''`（即使 `text=False` 也是 str），`Popen` 对应流属性为 `None`、`communicate` 返回 `None`。
7. **`Popen` 输出文件对象是快照**：`stdout`/`stderr` 为 `io.StringIO`/`io.BytesIO`，内容在构造时已完整写入；`.read()` 消费游标但 `communicate()` 仍返回另存的完整 `_out`/`_err`；不是真实 pipe，不能用于流式读取或 `select`。
8. **`Popen` 接收但不生效的参数**：`bufsize`、`stdin`、`preexec_fn`、`close_fds`、`startupinfo`、`restore_signals`、`start_new_session`、`pass_fds`、`user`、`group`、`extra_groups`、`umask`、`pipesize`、`process_group`、`shell`；`executable` 仅对列表 args 生效。`creationflags` 仅识别 `CREATE_NO_WINDOW` 位（Windows）；`hide` 是 `run` 的扩展参数，等价于并入该标志，POSIX 下无窗口概念（mode 位被忽略）。
9. **Windows 参数/`cwd` 安全限制**：列表参数含 `"`、`\n`、`\r`、`%` 抛 `ValueError`；`cwd` 含这些字符也抛 `ValueError`；列表参数中 `&|<>^()` 在引号外加 `^` 转义，空白/空串整体加引号并处理尾部反斜杠；含空格参数经 cmd.exe 后对 `echo` 等内建命令可能显示引号。字符串 `args` 不做引用/校验。内嵌 NUL 抛 `ValueError`；Windows 非法 UTF-8 命令抛 `ValueError`。
10. **`cwd` 实现为命令前缀**：Windows `cd /d "<cwd>" && ...`，POSIX `cd <quoted> && ...`；不改变父进程 cwd；`cwd` 不存在时 `cd` 失败、后续命令不执行，错误由 shell 退出码体现；不会预先校验路径。
11. **`env` 整体替换**：`env=dict` 不合并父环境，子进程可能缺少 `PATH`/`SystemRoot` 等；键值必须 `str`，键不能含 `=`，键值不能含 NUL，否则 `TypeError`/`ValueError`。Windows 使用系统目录 `cmd.exe` 全路径启动，POSIX 使用 `/bin/sh` 全路径；`env` 仅影响子进程，不修改父进程 `os.environ`。
12. **`getoutput`/`getstatusoutput` 的平台细节**：二者把 `cmd` 与 `' 2>&1'` 直接拼接（无 `cwd`/`env` 参数）；Windows cmd 下 `echo world 2>&1` 实测输出 `'world \r\n'`（多一个尾随空格），`getstatusoutput` 只 `rstrip('\n')` 留下 `\r`；POSIX 无尾随空格差异。`getoutput` 不剥尾换行、不检查退出码。
13. **缺少的接口**：无 `call`、`check_call`、`TimeoutExpired`、`SubprocessError`、`list2cmdline`；`CalledProcessError` 直接继承 `Exception`；`CompletedProcess.check_returncode` 用 `stdout/stderr` 构造异常，`Popen.check_returncode` 用内部 `_out/_err`（未捕获时可能为原始 str/bytes 而非 `None`/文件对象）。
14. **平台支持**：Windows 经 `cmd.exe`、POSIX 经 `/bin/sh`；iOS 沙箱禁用 `exec`，调用抛 `RuntimeError`；POSIX 信号退出码为 `128+signal`，Windows 为 DWORD 退出码；shell 语法/命令/环境变量展开（`%VAR%` vs `$VAR`）按平台不同，示例中的 `%PYLUA_SUB%` 仅适用于 Windows cmd。
15. **并发与副作用**：执行阻塞当前线程；模块无共享可变状态，但子进程自身可产生文件/网络等外部副作用；并发调用各自独立，临时文件按次创建/清理；`run(input=...)` 即使最终抛错也可能已执行子进程。

---

## 7. 构建、部署与测试

- **无需外置 `.pil`**：`subprocess` 为纯脚本，依赖 `io`/`os`/`shlex` 与内建 `__sub_spawn`（`stdlib_os.cpp` 随宿主注册）。
- **embed 裁剪**：保留 `subprocess` 脚本与 `os`/`io`/`shlex` 依赖即可；iOS 平台不可用。
- **回归测试**：

```bat
build\pylua.exe tests\suite\247_subprocess.pyl
build\pylua.exe tests\suite\571_subprocess_popen.pyl
build\pylua.exe tests\suite\698_stdlib_p0_fixes.pyl
build\pylua.exe tests\suite\702_stdlib_round5.pyl
build\pylua.exe tests\suite\896_lazy_native_imports.pyl
```

  覆盖：`run`/`Popen`/`check_output`/`getoutput`/`getstatusoutput`、`capture_output`/`PIPE`/`DEVNULL`/`STDOUT`、`hide`、`check`/`CalledProcessError`、`text`/`encoding`、Windows 元字符防注入与 `cwd` 守卫、`env=` 整体替换、上下文管理器、惰性导入等。

---

## 8. 相关文档

- [os 模块](os.md)
- [shutil 模块](shutil.md)
- [io 模块](io.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [子模块文档索引](README.md)
