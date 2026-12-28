# shutil 模块使用说明及示例

> 模块名：`shutil`（纯脚本标准库模块 `stdlib/shutil.pyl`）
> 接口基线：CPython 3.15.2 `shutil` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/527_shutil.pyl`、`624_file_data_loss.pyl`、`698_stdlib_p0_fixes.pyl`、`699_stdlib_p1_fixes.pyl`、`752_audit_p0_stdlib.pyl`、`791_audit_stdlib_more.pyl`、`794_audit_stdlib_time_roll.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)、[logging 日志模块设计及使用说明](../logging日志模块设计及使用说明.md)

---

## 1. 定位与设计

### 1.1 分层与组成

```text
业务代码: import shutil
  ▼
stdlib/shutil.pyl（纯脚本，无原生内核、无 .pil）
  ├─ 异常：Error / SameFileError / SpecialFileError
  ├─ 复制族：copyfileobj / copyfile / copymode / copystat / copy / copy2
  ├─ 目录树：ignore_patterns / copytree
  ├─ 删除/移动：rmtree / move
  ├─ 查找/终端：which / get_terminal_size（terminal_size namedtuple）
  └─ 常量：COPY_BUFSIZE = 1024 * 1024
        ▼
os（文件系统/stat/chmod/utime/rename/access）
fnmatch（ignore_patterns）
collections.namedtuple（terminal_size）
```

- **纯脚本文件操作层**：`shutil` 不依赖 C++ 原生模块或外置 `.pil`；全部逻辑在 `stdlib/shutil.pyl` 中，通过 `os` 完成复制、改名、删除、权限/时间戳设置、PATH 查找。
- **复制族**：`copyfileobj` 按块复制；`copyfile` 校验同文件与特殊文件后以 `rb`/`wb` 打开复制；`copy`/`copy2` 在 `copyfile` 基础上复制权限或权限+时间戳；`copymode`/`copystat` 分别只复制权限或权限+atime/mtime。
- **目录树**：`copytree` 递归复制目录，支持 `ignore` 回调（`ignore_patterns` 工厂）与 `dirs_exist_ok`；结束时 `copystat(src, dst)`；`rmtree` 递归删除，先拒绝顶层符号链接，子项符号链接/Windows junction 只删链接本身；`move` 优先 `os.rename`，失败时退回复制+删除。
- **状态与线程**：`shutil` 本身无模块级可变状态（除 `COPY_BUFSIZE` 常量）；操作直接作用于文件系统；无锁，不保证并发操作同一路径的原子性。`which` 读取 `PATH`/`PATHEXT` 环境变量；`get_terminal_size` 不查询终端，恒返回 fallback。
- **部署形态**：纯脚本模块，位于 `build/Lib/shutil.py`（或 `.plc`）；无外置 `.pil` 依赖。embed 裁剪时保留 `shutil` 及 `os`/`fnmatch`/`collections` 依赖即可。

### 1.2 能力边界

- **已支持**：`copyfileobj`、`copyfile`、`copymode`、`copystat`、`copy`、`copy2`、`ignore_patterns`、`copytree`、`rmtree`、`move`、`which`、`get_terminal_size`、`Error`/`SameFileError`/`SpecialFileError`、`COPY_BUFSIZE`。
- **未实现**：归档族（`make_archive`、`unpack_archive`、`get_archive_formats`、`register_archive_format` 等）、`disk_usage`、`chown`、`ReadError`/`RegistryError`；`rmtree` 没有 `onexc` 参数（只有 `onerror`）；`copytree` 的 `ignore_dangling_symlinks` 仅收参不生效。
- **有偏差**：
  - `copytree(symlinks=True)` **不会重建符号链接**（本仓无 `os.readlink`/`os.symlink` 底座），而是用 `copy_function` 复制链接目标内容；`symlinks=False` 也跟随链接（`os.path.isdir`/打开文件均解引用）；
  - `copyfile`/`copymode`/`copystat`/`copy`/`copy2` 接收 `follow_symlinks=True` 但当前实现始终按 `os.stat`/`open` 跟随符号链接；
  - `copystat` 只复制权限位与 `atime`/`mtime`（`os.utime` 失败忽略），不复制 xattr/ACL/创建时间/标志位；
  - `get_terminal_size(fallback=(80, 24))` 恒返回 `terminal_size(fallback[0], fallback[1])`，不查询真实终端尺寸；
  - `rmtree` 对顶层符号链接直接抛 `OSError("Cannot call rmtree on a symbolic link")`；对文件路径抛 `NotADirectoryError`；对缺失路径抛 `FileNotFoundError`（`ignore_errors=True` 时静默）；
  - `move` 跨设备/rename 失败时回退为 `copytree`/`copy_function` + `rmtree`/`os.remove`；回退复制会跟随符号链接（同 `copytree` 偏差）。

---

## 2. 接口

### 2.1 异常与常量

| 名称 | 说明 |
|---|---|
| `Error(Exception)` | 基类；`SameFileError`、`SpecialFileError` 继承它 |
| `SameFileError(Error)` | `copyfile` 检测到源/目标为同一文件（含硬链接、Windows 大小写不敏感同路径、realpath 相同）时抛出 |
| `SpecialFileError(Error)` | `copyfile` 检测到 FIFO/字符设备/块设备/套接字时抛出（当前错误文案统一为 `` `src` is a named pipe ``） |
| `COPY_BUFSIZE` | `1024 * 1024`（1 MiB）；`copyfileobj` 默认块大小 |
| `terminal_size` | `namedtuple('terminal_size', ['columns', 'lines'])` |

### 2.2 复制族

| 接口 | 说明 |
|---|---|
| `copyfileobj(fsrc, fdst, length=0)` | 循环 `fsrc.read(length)` 写入 `fdst` 直到 EOF；`length<=0` 使用 `COPY_BUFSIZE`；返回 `None`；不 flush、不关闭文件 |
| `copyfile(src, dst, *, follow_symlinks=True)` | 同文件检测（`os.path.samefile`，失败回退 `normcase(realpath)`/`normcase(abspath)`）→ `SameFileError`；特殊文件（FIFO/字符/块/套接字）→ `SpecialFileError`；`open(src,'rb')` → `open(dst,'wb')` → `copyfileobj`；返回 `dst`；`follow_symlinks` 当前忽略（始终跟随） |
| `copymode(src, dst, *, follow_symlinks=True)` | `os.stat(src)` 取 `st_mode & 0o7777`，`os.chmod(dst, mode)`；返回 `None` |
| `copystat(src, dst, *, follow_symlinks=True)` | 复制权限位，并尝试 `os.utime(dst, (atime, mtime))`（`OSError` 忽略）；不复制 xattr/ACL/创建时间；返回 `None` |
| `copy(src, dst, *, follow_symlinks=True)` | 若 `dst` 是目录，改为 `os.path.join(dst, os.path.basename(src))`；`copyfile` + `copymode`；返回最终目标路径 |
| `copy2(src, dst, *, follow_symlinks=True)` | 若 `dst` 是目录，改为 `os.path.join(dst, os.path.basename(src))`；`copyfile` + `copystat`；返回最终目标路径 |

- 目标父目录不存在时，`open(dst,'wb')` 抛 `FileNotFoundError`（不会自动创建父目录）；`src` 为目录时 `open(src,'rb')` 抛 `IsADirectoryError`；`dst` 为目录且未经过 `copy`/`copy2` 的目录拼接时，`copyfile` 抛 `IsADirectoryError`。
- `copyfile` 先打开 `src` 再打开 `dst`；同文件检测在打开前完成，避免截断源文件（`624_file_data_loss.pyl` 覆盖大小写不敏感路径与硬链接）。
- `copy`/`copy2` 当 `dst` 为已存在目录时按 `basename(src)` 拼路径；若目标已存在且与源同一文件，仍会由 `copyfile` 抛 `SameFileError`。

### 2.3 目录树与忽略模式

| 接口 | 说明 |
|---|---|
| `ignore_patterns(*patterns)` | 返回 `ignore(path, names)` 回调：对 `names` 中每个名字用 `fnmatch.fnmatch(name, pat)` 匹配任一 pattern，返回被忽略名字的 `set` |
| `copytree(src, dst, symlinks=False, ignore=None, copy_function=copy2, dirs_exist_ok=False, ignore_dangling_symlinks=False)` | 递归复制目录树；`dst` 已存在且 `dirs_exist_ok=False` 抛 `FileExistsError`；`dirs_exist_ok=True` 允许合并；`ignore(src, names)` 返回被忽略名字集合；每个子项：符号链接且 `symlinks=True` 时用 `copy_function(srcname, dstname)`（复制目标内容，不重建链接）；目录则递归 `copytree(..., dirs_exist_ok=True)`；其他文件调用 `copy_function`；最后 `copystat(src, dst)`；返回 `dst` |

- `copytree` 不复制顶层/子目录的额外元数据之外内容；`copy_function` 可替换为自定义复制函数（默认 `copy2`）；`ignore_dangling_symlinks` 当前收参但未使用。
- `copytree` 的 `symlinks=True` 受本仓无 `readlink`/`symlink` 底座限制，不会创建符号链接；详见 §5。
- `copytree` 递归复制目录时对子目录传 `dirs_exist_ok=True`，因此已存在目标目录内部可继续合并；顶层 `dst` 是否允许已存在由参数 `dirs_exist_ok` 控制。

### 2.4 `rmtree`

```python
rmtree(path, ignore_errors=False, onerror=None)
```

| 行为 | 说明 |
|---|---|
| 路径规范化 | 入口先 `os.path.normpath(path)`，去除尾随分隔符（防止 Windows junction/符号链接带尾随分隔符时 `islink` 判假后进入目标递归删除，`752_audit_p0_stdlib.pyl` 覆盖） |
| 顶层符号链接 | `os.path.islink(path)` 为真时直接抛 `OSError("Cannot call rmtree on a symbolic link")`，不删除链接、不进入目标 |
| 子项符号链接/junction | `os.path.islink(full)` 为真时调用 `_unlink`：先 `os.remove`，失败则 `os.rmdir`（Windows 用 `rmdir` 摘除 junction，不进入目标）；POSIX 删除链接本身 |
| 普通文件 | `os.remove`；失败时 `os.chmod(full, 0o700)` 再重试一次 |
| 目录 | 递归 `_rm`，最后 `os.rmdir`；失败时 `os.chmod(p, 0o700)` 再重试一次 |
| `onerror` | 出错时调用 `onerror(func, path, (exc_type, exc_value, None))`（`func` 为失败的 `os.listdir`/`os.remove`/`os.rmdir` 等）；提供 `onerror` 时不按 `ignore_errors` 决定是否抛出；回调返回后继续处理其余项 |
| `ignore_errors` | 为真且未提供 `onerror` 时吞掉错误并继续；为假且无 `onerror` 时抛出原始异常 |
| 顶层路径为文件 | `os.listdir` 抛 `NotADirectoryError`（或由 `onerror` 接收） |
| 路径不存在 | `os.listdir` 抛 `FileNotFoundError`（`ignore_errors=True` 静默） |

- 当前没有 `onexc` 参数；`onerror` 的第三个参数是 `(type, value, None)` 三元组（不是 traceback 对象）。
- `rmtree` 对 Windows junction 只摘除 junction 本身，不删除目标目录内容（`698_stdlib_p0_fixes.pyl` 覆盖）；对顶层符号链接/junction 拒绝（`752` 覆盖尾随分隔符情形）。

### 2.5 `move`

```python
move(src, dst, *, copy_function=copy2)
```

- 若 `dst` 是已存在目录，目标改为 `os.path.join(dst, os.path.basename(src.rstrip('/\\')))`。
- 优先 `os.rename(src, dst)`；成功直接返回最终目标路径。
- `os.rename` 抛 `OSError`（如跨文件系统/权限/目标已存在）时回退：
  - `src` 是目录：`copytree(src, dst, copy_function=copy_function)` 后 `rmtree(src)`；
  - 否则：`copy_function(src, dst)` 后 `os.remove(src)`；
  - 返回最终目标路径。
- 回退路径中 `copytree` 的 `symlinks` 默认 `False`、`dirs_exist_ok` 默认 `False`；符号链接会按 `copytree` 当前偏差处理（跟随目标内容）。

### 2.6 `which`

```python
which(cmd, mode=os.F_OK | os.X_OK, path=None)
```

- 若 `cmd` 含目录部分（`os.path.dirname(cmd)` 非空）：只检查该精确路径 `os.path.isfile(p) and os.access(p, mode)`，存在返回 `cmd`，否则 `None`。
- 否则按 `path`（默认 `os.environ.get('PATH', '')`）按 `os.pathsep` 分割查找；空目录项按 `os.curdir` 处理。
- Windows（`os.name == 'nt'`）且 `cmd` 无扩展名时，候选扩展为 `[''] + PATHEXT` 各项小写（`PATHEXT` 按 `;` 分割）；按目录顺序、扩展顺序返回第一个 `isfile` 且 `os.access(mode)` 的候选路径。
- POSIX 只尝试原 `cmd`；未找到返回 `None`。`mode` 默认要求存在且可执行（`F_OK | X_OK`）。

### 2.7 `get_terminal_size`

```python
get_terminal_size(fallback=(80, 24)) -> terminal_size(columns, lines)
```

- 返回 `terminal_size` 具名元组（字段 `columns`、`lines`）；**当前实现不查询真实终端**，恒返回 `fallback[0]`、`fallback[1]`（`527_shutil.pyl` 用 `(10, 20)` 验证 `columns == 10`）。

---

## 3. 示例

### 3.1 复制文件、`copyfileobj` 与同文件保护

```python
import io
import os
import shutil

root = 'build/tmp_shutil_fixture'
if os.path.exists(root):
    shutil.rmtree(root)
os.makedirs(root + '/src/sub')
for p, data in ((root + '/src/a.txt', b'alpha'),
                (root + '/src/b.py', b'bravo'),
                (root + '/src/sub/c.txt', b'charlie')):
    with open(p, 'wb') as f:
        f.write(data)

print(shutil.copyfile(root + '/src/a.txt', root + '/copy-a.txt'))
print(open(root + '/copy-a.txt', 'rb').read())
print(shutil.copy(root + '/src/b.py', root + '/copy-b.py'))
print(shutil.copy2(root + '/src/a.txt', root + '/copy2-a.txt'))
print(os.path.getsize(root + '/copy2-a.txt'))
print(sorted(os.listdir(root)))

buf = io.BytesIO(b'abcdef')
out = io.BytesIO()
shutil.copyfileobj(buf, out, 2)
print(out.getvalue())

try:
    shutil.copyfile(root + '/src/a.txt', root + '/src/a.txt')
except shutil.SameFileError:
    print('SameFileError')
```

实测输出：

```text
build/tmp_shutil_fixture/copy-a.txt
b'alpha'
build/tmp_shutil_fixture/copy-b.py
build/tmp_shutil_fixture/copy2-a.txt
5
['copy-a.txt', 'copy-b.py', 'copy2-a.txt', 'src']
b'abcdef'
SameFileError
```

- `copyfile`/`copy`/`copy2` 返回最终目标路径；`copy2` 额外复制权限与 atime/mtime；`copyfileobj` 的 `length` 是每块读取大小，不影响最终内容。
- 源与目标为同一文件（含硬链接/Windows 大小写不敏感路径）时 `copyfile` 抛 `SameFileError`，不会截断源文件。

### 3.2 目录树、忽略模式、移动与删除

```python
import os
import shutil

root = 'build/tmp_shutil_fixture'

shutil.copytree(root + '/src', root + '/dst')
print(sorted(os.listdir(root + '/dst')))
print(sorted(os.listdir(root + '/dst/sub')))
print(open(root + '/dst/sub/c.txt', 'rb').read())

shutil.copytree(root + '/src', root + '/dst2',
                ignore=shutil.ignore_patterns('*.py'))
print(sorted(os.listdir(root + '/dst2')))

shutil.move(root + '/copy-a.txt', root + '/moved-a.txt')
print(os.path.exists(root + '/copy-a.txt'), os.path.exists(root + '/moved-a.txt'))
shutil.move(root + '/src/sub', root + '/moved-sub')
print(sorted(os.listdir(root + '/moved-sub')))

shutil.rmtree(root + '/dst')
print(os.path.exists(root + '/dst'))
shutil.rmtree(root)
```

实测输出：

```text
['a.txt', 'b.py', 'sub']
['c.txt']
b'charlie'
['a.txt', 'sub']
False True
['c.txt']
False
```

- `copytree` 递归复制并保留目录结构；`ignore=ignore_patterns('*.py')` 过滤匹配名字；`dirs_exist_ok=False` 时目标已存在抛 `FileExistsError`，`True` 时合并。
- `move` 在同文件系统优先 `os.rename`；目标目录存在时按源 basename 放入目录；`rmtree` 删除目录树。

### 3.3 `rmtree` 错误处理、`which` 与终端尺寸

```python
import os
import shutil
import tempfile

root = tempfile.mkdtemp()
missing = os.path.join(root, 'missing')

try:
    shutil.rmtree(missing)
except FileNotFoundError:
    print('rmtree-missing FileNotFoundError')

errs = []
shutil.rmtree(missing, onerror=lambda f, p, exc: errs.append(
    (f.__name__, os.path.basename(p), exc[0].__name__)))
print('onerror', errs)

p = os.path.join(root, 'f')
with open(p, 'w') as f:
    f.write('x')
try:
    shutil.rmtree(p)
except NotADirectoryError:
    print('rmtree-file NotADirectoryError')

print('which', shutil.which('definitely-not-real-xyz'))
print('terminal', shutil.get_terminal_size((10, 20)),
      shutil.get_terminal_size((10, 20)).columns)
print('errors', issubclass(shutil.SameFileError, shutil.Error),
      issubclass(shutil.SpecialFileError, shutil.Error))
print('has', hasattr(shutil, 'make_archive'),
      hasattr(shutil, 'unpack_archive'),
      hasattr(shutil, 'disk_usage'),
      hasattr(shutil, 'chown'),
      hasattr(shutil, 'ReadError'))
shutil.rmtree(root)
```

实测输出：

```text
rmtree-missing FileNotFoundError
onerror [('listdir', 'missing', 'FileNotFoundError')]
rmtree-file NotADirectoryError
which None
terminal terminal_size(columns=10, lines=20) 10
errors True True
has False False False False False
```

- `rmtree` 对缺失路径抛 `FileNotFoundError`，`ignore_errors=True` 静默；`onerror` 回调收到 `(func, path, (exc_type, exc_value, None))`；对普通文件路径抛 `NotADirectoryError`。
- `which` 找不到返回 `None`；`get_terminal_size` 恒返回 fallback 的具名元组；归档、磁盘用量、chown、`ReadError` 等未提供。

---

## 4. 构建、部署与测试

- **无需编译**：`shutil` 是纯脚本模块，无 `.pil` 依赖；使用 `os`/`fnmatch`/`collections.namedtuple`。
- **embed 裁剪**：如自定义 embed 清单，保留 `shutil` 及 `os`/`fnmatch`/`collections` 依赖即可；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\527_shutil.pyl
build\pylua.exe tests\suite\624_file_data_loss.pyl
build\pylua.exe tests\suite\698_stdlib_p0_fixes.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\752_audit_p0_stdlib.pyl
build\pylua.exe tests\suite\791_audit_stdlib_more.pyl
build\pylua.exe tests\suite\794_audit_stdlib_time_roll.pyl
```

  覆盖：copy/copy2/copytree/ignore/move/rmtree/which/get_terminal_size、同文件保护、Windows junction/尾随分隔符 rmtree、归档/其他调用方清理等。

---

## 5. 已知偏差与使用限制

1. **未实现归档/磁盘/权限族**：没有 `make_archive`/`unpack_archive`/`get_archive_formats`/`register_archive_format`、`disk_usage`、`chown`、`ReadError`/`RegistryError`；需要归档请使用 `zipfile`/`gzip` 或外部工具。
2. **符号链接处理**：本仓无 `os.readlink`/`os.symlink` 底座；`copytree(symlinks=True)` 不会创建链接，而是用 `copy_function` 复制链接目标内容；`symlinks=False` 也跟随链接；`copyfile`/`copymode`/`copystat`/`copy`/`copy2` 的 `follow_symlinks` 参数当前不改变行为（始终跟随）。
3. **`copystat` 范围**：只复制权限位与 atime/mtime（`os.utime` 失败忽略），不复制 xattr、ACL、创建时间、文件标志等；`copy` 只复制权限，`copy2` 复制权限+时间。
4. **`rmtree` 限制**：顶层符号链接直接抛 `OSError("Cannot call rmtree on a symbolic link")`；子项符号链接/Windows junction 只删链接本身；没有 `onexc` 参数，`onerror` 的第三项为 `(type, value, None)`；顶层文件路径抛 `NotADirectoryError`；缺失路径抛 `FileNotFoundError`（`ignore_errors=True` 静默）。
5. **`copytree` 限制**：`ignore_dangling_symlinks` 收参但不生效；`copy_function` 默认 `copy2`；`dirs_exist_ok=True` 可合并，`False` 时目标存在抛 `FileExistsError`；`copytree` 内部对子目录递归时总是传 `dirs_exist_ok=True`。
6. **`move` 限制**：优先 `os.rename`；失败时目录用 `copytree`+`rmtree`，文件用 `copy_function`+`os.remove`；回退复制不保留符号链接本身（同 `copytree` 偏差）；目标目录存在时按源 basename 放入；`copy_function` 仅用于回退复制。
7. **`which` 限制**：POSIX 不尝试扩展名；Windows 无扩展名时按 `PATHEXT` 小写顺序查找；`path` 默认为 `PATH`，空目录项按当前目录；只检查 `isfile`+`os.access(mode)`，不解析 shebang/不检查实际可执行格式；`cmd` 含目录时只检查精确路径。
8. **`get_terminal_size` 限制**：恒返回 `fallback`（默认 `(80, 24)`），不查询真实终端；`terminal_size` 是 `collections.namedtuple`，字段 `columns`/`lines`。
9. **异常文案/类型**：`copyfile` 对 FIFO/字符设备/块设备/套接字统一抛 `SpecialFileError("`<src>` is a named pipe")`（文案不区分具体特殊文件类型）；同文件检测依赖 `os.path.samefile`/`realpath`，极端路径别名可能无法识别。
10. **并发**：所有操作直接作用于文件系统，无锁/无事务；并发 `copy`/`rmtree`/`move` 同一路径可能互相干扰；`rmtree` 与外部进程同时改目录树也可能出现部分删除，按需加锁或使用独立目录。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [logging 日志模块设计及使用说明](../logging日志模块设计及使用说明.md)
- [子模块文档索引](README.md)
