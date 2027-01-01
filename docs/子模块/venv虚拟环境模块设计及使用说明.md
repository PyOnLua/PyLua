# venv 虚拟环境模块设计及使用说明

本文说明 PyLua 的虚拟环境（venv）能力：**创建端** `venv` 模块、**路径查询** `sysconfig` 模块，以及**运行期消费端**（`sys` 启动探测 / `PYLUAVENV` / `sys._init_venv()`）。面向需要为某个项目隔离依赖目录、生成可独立启动的解释器启动器与激活脚本的脚本作者，以及需要理解 venv 目录布局与启动流程的维护者。

适用实现：`stdlib/venv.pyl`、`stdlib/sysconfig.pyl`、`src/runtime/stdlib_sys.cpp`（`init_venv_impl` / `sys_init_venv` / 启动探测）、`cli/pylua_main.cpp`（`-m MODULE`）。对应测试：`tests/suite/981_venv_create.pyl`、`982_sysconfig_basic.pyl`、`275_venv.pyl`、`385_venv_nosite.pyl`。

> 一句话理解：
>
> - `venv` 只负责**创建/更新环境目录**（`pyvenv.cfg`、`Lib/site-packages`、启动器、激活脚本、`.gitignore`/`CACHEDIR.TAG`）。
> - 环境真正生效靠**运行期启动探测**：按 `PYLUAVENV` → `<exe目录>/pyvenv.cfg` → `<exe目录>` 为 `bin`/`Scripts` 时的父目录 `pyvenv.cfg` 查找配置，设置 `sys.prefix` / `sys.base_prefix`，并把环境的 `Lib/site-packages` 插入 `sys.path`。
> - 本仓**没有 pip / ensurepip**：`with_pip=True`、`upgrade_deps=True` 以及 `--upgrade-deps` 会抛 `RuntimeError`；环境内依赖需自行放置到 `<env>/Lib/site-packages`。

---

## 1. 定位与整体设计

### 1.1 三层职责

| 层 | 位置 | 职责 |
|---|---|---|
| 创建端 | `stdlib/venv.pyl` | `EnvBuilder` / `create()` / `main()`：生成 `pyvenv.cfg`、目录树、解释器启动器、激活脚本、忽略/标记文件 |
| 路径查询 | `stdlib/sysconfig.pyl` | 计算标准布局与 venv 布局的 `purelib`/`platlib`/`scripts`/`stdlib` 等路径（最小子集） |
| 消费端（运行期） | `src/runtime/stdlib_sys.cpp` | 启动时探测 `pyvenv.cfg`、读取 `home`/`include-system-site-packages`、改写 `sys.prefix`/`base_prefix`/`exec_prefix` 与 `sys.path`；暴露 `sys._init_venv(path)` |
| CLI 入口 | `cli/pylua_main.cpp` | `pylua -m MODULE`：导入模块并调用其 `main()`，使 `pylua -m venv ENV_DIR` 可用 |

设计原则：**纯脚本创建 + 原生消费**。创建逻辑全部在 `venv.pyl` 中实现，不引入新的 C++ 模块；运行期只保留启动路径发现的最小逻辑（与既有 `sys._init_venv` 同源）。

### 1.2 环境目录布局

`venv.create(<env>)`（或 `pylua -m venv <env>`）生成如下布局（POSIX 示例；Windows 把 `bin` 换为 `Scripts`，启动器换为 `pylua.exe`）：

```
<env>/
├── pyvenv.cfg                 # 环境配置（运行期读取）
├── .gitignore                 # 内容为注释 + "*"（默认生成，可用 --without-scm-ignore-files 跳过）
├── CACHEDIR.TAG               # 缓存目录签名（默认生成，同上跳过）
├── bin/                       # Windows 为 Scripts/
│   ├── pylua                  # 复制的解释器启动器（Windows: pylua.exe）
│   ├── activate               # POSIX sh/bash/zsh/ksh 激活脚本
│   ├── activate.csh           # csh 激活脚本（POSIX）
│   ├── activate.fish          # fish 激活脚本（POSIX）
│   ├── Activate.ps1           # PowerShell 激活脚本（两平台均生成）
│   ├── activate.bat           # cmd 激活脚本（Windows）
│   └── deactivate.bat         # cmd 停用脚本（Windows）
└── Lib/
    └── site-packages/         # 该环境的第三方/项目模块目录
```

布局与 CPython 的主要差异：

- POSIX 下**也使用 `<env>/Lib/site-packages`**（不使用 `lib/python3.X/site-packages`），与既有运行期 `init_venv_impl` 的 `Lib/site-packages` / `lib/site-packages` 查找顺序一致；Windows 与 POSIX 布局统一。
- 没有 `pip` 安装链，也不会生成 `pyvenv.cfg` 的额外 pip 相关字段。
- 默认在环境根目录生成 `.gitignore` 与 `CACHEDIR.TAG`（CPython 3.15 仅在传入 `scm_ignore_files` 时写 `.gitignore`，且不写 `CACHEDIR.TAG`）。

### 1.3 运行期激活流程（消费端）

`vm_bootstrap` 阶段（`rt_register_stdlib`）按以下顺序确定虚拟环境：

1. 环境变量 `PYLUAVENV` 非空 → 以该路径为 venv 根目录；
2. 否则探测 `<当前可执行文件目录>/pyvenv.cfg`（即把 `pylua` 本体放在 `<env>/` 下的旧式布局）；
3. 否则若可执行文件目录名为 `bin`（POSIX）或 `Scripts`（Windows，大小写不敏感），探测其**父目录**的 `pyvenv.cfg`（即 `<env>/bin/pylua` 或 `<env>/Scripts/pylua.exe` 布局）。

仅首个命中生效。命中后 `init_venv_impl` 执行：

| 动作 | 说明 |
|---|---|
| 解析 `pyvenv.cfg` | 仅读取 `home` 与 `include-system-site-packages`（`true` 才启用）；其余键忽略 |
| 设置 `sys.prefix` / `sys.exec_prefix` | 均为 venv 根目录（调用 `sys._init_venv(path)` 时按传入字符串原样记录） |
| 设置 `sys.base_prefix` | `home` 非空时设为 `home`（`base_exec_prefix` 保持初始的 exe 目录，激活不改写） |
| 注入 site-packages | 取 `<env>/Lib/site-packages` 或 `<env>/lib/site-packages` 中最先存在的一个，去重后插入 `sys.path` 的 `"."` 之前（脚本目录仍在 `[0]`） |
| 系统 site-packages | `include-system-site-packages = true` 且 `home` 非空时，再取 `<home>/Lib/site-packages`（或 `lib`）同样插入 `"."` 之前 |
| 注入 base 标准库 | 若 `home` 非空且 `<home>/Lib`（或 `<home>/lib`）存在，去重后追加到 `sys.path` 尾部——保证被复制到 `<env>/bin` 的启动器仍能找到 base 标准库 |

说明：

- 启动探测**不会**向上无限遍历祖先目录，也不读取命令行 `argv[0]`；因此软链/复制到 PATH 中的场景依赖 `PYLUAVENV`（激活脚本已导出）。`venv` 生成的启动器是**复制**而非软链，直接运行即可由父目录探测命中。
- `sys._init_venv(path)` 是同一逻辑的显式入口：要求 `<path>/pyvenv.cfg` 存在，否则抛 `ValueError`；重复调用只追加尚未出现的路径，不移除此前注入的项。
- 启动探测发生在 `vm_create` 阶段，早于 `sys.argv` 填充；`PYLUAVENV` 与环境自动探测对 `-c`/`-m`/脚本/REPL 全部有效。

### 1.4 激活脚本做了什么

激活脚本只修改当前 shell 的进程环境，不写磁盘：

| 变量 | 行为 |
|---|---|
| `VIRTUAL_ENV` | 设为 `<env>` 绝对路径 |
| `PATH` | 把 `<env>/bin`（Windows `Scripts`）插到最前，并保存旧值 |
| `PYLUAVENV` | 设为 `<env>`（PyLua 专有，保证 `PATH` 中解析到的 `pylua` 必然激活该环境）；保存/恢复旧值 |
| `VIRTUAL_ENV_PROMPT` / `PS1` | 默认设为 `(<prompt>) ` 并前置到提示符；设置 `VIRTUAL_ENV_DISABLE_PROMPT` 可关闭 |
| `deactivate` | POSIX 下为 shell 函数；Windows 下为 `deactivate.bat`；用于恢复 `PATH`/`PYLUAVENV`/提示符并清除 `VIRTUAL_ENV` |

`<prompt>` 缺省为环境目录名（`os.path.basename(env_dir)`），可用 `prompt=` 或 `--prompt` 覆盖。

---

## 2. 快速上手

### 2.1 命令行创建

```bash
# 创建环境（等价于 CPython 的 python -m venv，但默认不装 pip）
./build/pylua -m venv /path/to/env

# 允许访问 base 环境的系统 site-packages（<home>/Lib/site-packages）
./build/pylua -m venv --system-site-packages /path/to/env

# 指定提示符、清空已有目录、跳过 .gitignore/CACHEDIR.TAG
./build/pylua -m venv --clear --prompt myproj --without-scm-ignore-files /path/to/env
```

### 2.2 使用环境

三种方式任选其一：

```bash
# 1) 直接运行环境内的启动器（复制到 <env>/bin/pylua；Windows 为 Scripts\pylua.exe）
/path/to/env/bin/pylua -c "import sys; print(sys.prefix, sys.base_prefix)"

# 2) 激活后从 PATH 使用
source /path/to/env/bin/activate        # bash/zsh/ksh；csh/fish 见对应脚本
pylua script.pyl
deactivate

# 3) 显式环境变量（不依赖激活脚本或启动器位置）
PYLUAVENV=/path/to/env ./build/pylua script.pyl
```

Windows cmd / PowerShell：

```bat
call C:\path\to\env\Scripts\activate.bat
pylua script.pyl
deactivate.bat
```

```powershell
. C:\path\to\env\Scripts\Activate.ps1
pylua script.pyl
deactivate
```

### 2.3 在环境中放置模块（无 pip 时的依赖方式）

由于本仓无 pip/ensurepip，依赖以文件形式放入 `<env>/Lib/site-packages/`（支持 `.pyl`/`.py`/`.plc`/`.pil` 及子包目录）：

```python
# 环境内任意脚本
import mypkg            # 从 <env>/Lib/site-packages/mypkg 导入
```

导入源码模块时会在其旁生成邻位 `.plc` 缓存（`PYLUA_NO_PLC_CACHE=1` 可关闭写入；见[使用说明 §5](../使用说明.md#5-模块加载缓存与-plz-分发)）。

---

## 3. API 参考

### 3.1 `venv.EnvBuilder`

```python
import venv

builder = venv.EnvBuilder(
    system_site_packages=False,
    clear=False,
    symlinks=False,
    upgrade=False,
    with_pip=False,
    prompt=None,
    upgrade_deps=False,
    *,
    scm_ignore_files=('git',),
)
builder.create('/path/to/env')   # -> True
```

| 参数 | 默认 | 说明 |
|---|---|---|
| `system_site_packages` | `False` | 写入 `include-system-site-packages = true`，运行时追加 `<home>/Lib/site-packages` |
| `clear` | `False` | 创建前清空已存在的环境目录；`False` 时重复创建保留已有 `Lib/site-packages` 内容 |
| `symlinks` | `False` | 兼容参数。本仓无 `os.symlink`，为 `True` 时仍回退复制启动器 |
| `upgrade` | `False` | 兼容参数；重复创建本就覆盖配置/启动器/脚本且保留 `site-packages` |
| `with_pip` | `False` | 设为 `True` 会在 `post_setup` 抛 `RuntimeError('Unable to bootstrap pip; ensurepip is not available.')` |
| `prompt` | `None` | 激活提示符前缀；缺省为环境目录名，实际写入 `(<prompt>) ` |
| `upgrade_deps` | `False` | 与 `with_pip` 同样抛错（无 ensurepip） |
| `scm_ignore_files` | `('git',)` | 要生成的忽略文件名集合（仅支持 `'git'`）；传空元组/空集跳过 `.gitignore` 与 `CACHEDIR.TAG` |

主要方法：

| 方法 | 说明 |
|---|---|
| `create(env_dir) -> bool` | 完整创建流程：`ensure_directories` → 忽略/标记文件 → `create_configuration` → `setup_python` → `setup_scripts` → `post_setup`；成功返回 `True` |
| `ensure_directories(context)` | 创建 `<env>`、脚本目录 `<env>/bin`（Windows `Scripts`）与 `<env>/Lib/site-packages`；在 `context` 上登记 `bin_path`、`bin_name`、`site_packages` |
| `create_configuration(context)` | 写 `pyvenv.cfg`（字段见 §3.4） |
| `setup_python(context)` | 复制当前解释器到 `<env>/<bin>/pylua`（Windows `pylua.exe`），POSIX 设可执行位 `0o755` |
| `setup_scripts(context)` | 生成平台对应的激活脚本（见 §1.2 文件清单） |
| `create_git_ignore_file(context)` | 写 `<env>/.gitignore`（CPython 同款注释 + `*`） |
| `create_cachedir_tag_file(context)` | 写 `<env>/CACHEDIR.TAG`（标准缓存目录签名） |
| `install_scripts(context, path)` | 把 `path` 目录下的普通文件复制到 `<env>/<bin>` 并替换 `__VENV_DIR__` / `__VENV_BIN_NAME__` / `__VENV_PROMPT__` 占位符（供自定义脚本/子类使用） |
| `post_setup(context)` | 创建完成钩子；默认在 `with_pip`/`upgrade_deps` 启用时触发 `_setup_pip` 报错；子类可覆写做额外安装（放模块、写自定义脚本等） |
| `clear_directory(env_dir)` | 清空已存在的目录内容（非目录则删除该文件）；由 `create(clear=True)` 调用 |

`context` 为 `types.SimpleNamespace`，常用字段：`env_dir`、`env_name`、`prompt`（形如 `'(<name>) '`）、`executable`、`exec_prefix`、`base_prefix`、`base_exec_prefix`、`bin_name`、`bin_path`、`site_packages`、`symlinks`。

### 3.2 `venv.create()`

```python
venv.create(
    env_dir,
    system_site_packages=False,
    clear=False,
    symlinks=False,
    with_pip=False,
    prompt=None,
    upgrade_deps=False,
    *,
    scm_ignore_files=('git',),
)  # -> bool
```

等价于构造默认 `EnvBuilder` 并调用 `create(env_dir)`。

### 3.3 `venv.main(args=None)` 与 CLI 选项

`pylua -m venv ENV_DIR [options]` 由 `-m` 引导调用 `venv.main()`；`args=None` 时读取 `sys.argv[1:]`。

| 选项 | 说明 |
|---|---|
| `ENV_DIR` | 目标环境目录（单个；重复创建会更新配置/启动器/脚本并保留 `Lib/site-packages`） |
| `--system-site-packages` | 对应 `system_site_packages=True` |
| `--symlinks` | 接受但当前回退复制（无 `os.symlink`） |
| `--copies` | 使用复制（默认行为） |
| `--clear` | 创建前清空目标目录 |
| `--upgrade` | 接受，无额外动作 |
| `--without-pip` | 仅兼容收参；本仓默认且始终不装 pip |
| `--upgrade-deps` | 走 `upgrade_deps=True`，抛 `RuntimeError`（无 ensurepip） |
| `--without-scm-ignore-files` | 不生成 `.gitignore` 与 `CACHEDIR.TAG` |
| `--prompt PROMPT` | 激活提示符前缀 |
| `-h` / `--help` | 由 `argparse` 输出帮助并退出（`SystemExit(0)`） |

返回值：`venv.main()` 返回 `builder.create(env_dir)` 的结果（`True`）。

### 3.4 `pyvenv.cfg` 字段

`create_configuration` 写入（每行 `key = value`，UTF-8，LF）：

| 字段 | 取值 | 运行期使用 |
|---|---|---|
| `home` | `<sys.base_prefix>`（标准布局下等于可执行文件所在目录） | 是：作为激活后的 `sys.base_prefix`、系统 site-packages 根 `<home>/Lib/site-packages` 以及 base 标准库 `<home>/Lib` |
| `include-system-site-packages` | `true` / `false` | 是：为 `true` 时追加系统 site-packages |
| `version` | `3.15.2`（`sys.version_info[:3]`） | 否（信息字段） |
| `executable` | `sys.executable` | 否（信息字段） |
| `command` | 创建进程的 `sys.argv` 拼接（含引号包裹） | 否（信息字段） |

> 与 CPython 不同，运行期把 `home` 当作 **base prefix** 使用（CPython 解释为“base 可执行文件所在目录”并据此再推导标准库路径）；在 PyLua 标准安装/构建布局中两者一致，但在自定义布局下需按本仓语义填写。

### 3.5 `sysconfig` 最小子集

`stdlib/sysconfig.pyl` 提供与 venv/打包工具相关的基本接口（不读取 Makefile/pyconfig.h）：

| API | 说明 |
|---|---|
| `get_python_version() -> str` | `"3.15"` |
| `get_platform() -> str` | Windows 形如 `win-amd64`；POSIX 形如 `linux-x86_64`（机器名取自 `platform.machine()`） |
| `get_default_scheme() -> str` | `'nt'`（Windows）/ `'posix_prefix'`（POSIX） |
| `get_preferred_scheme(key) -> str` | `key` 为 `'prefix'`/`'home'`/`'user'` 时返回默认 scheme；未知 key 抛 `KeyError` |
| `get_scheme_names() -> tuple` | 当前平台的默认 scheme、`posix_venv`/`nt_venv`、`venv` |
| `get_paths(scheme=None, vars=None, expand=True) -> dict` | 返回 `stdlib`/`platstdlib`/`purelib`/`platlib`/`include`/`platinclude`/`scripts`/`data`；未知 scheme 抛 `ValueError`；`expand=False` 返回未展开模板 |
| `get_path(name, scheme=None, vars=None, expand=True) -> str` | 单路径项；未知项抛 `KeyError` |
| `get_config_vars(*args)` | 无参数返回配置字典；有参数返回按名取值列表（缺项 `None`） |
| `get_config_var(name)` | 单变量取值，缺项 `None` |
| `is_python_build() -> bool` | 恒 `False` |

路径模板（占位符 `{prefix}`/`{exec_prefix}`/`{base_prefix}`/`{base_exec_prefix}`/`{py_version_short}`/`{py_version_nodot}`；`vars=` 可覆盖任意变量）：

| 路径项 | 默认 scheme（`posix_prefix`/`nt`） | `venv` scheme |
|---|---|---|
| `stdlib` / `platstdlib` | `{base_prefix}/Lib` | `{base_prefix}/Lib` |
| `purelib` / `platlib` | `{base_prefix}/Lib/site-packages` | `{prefix}/Lib/site-packages` |
| `scripts` | `{base_prefix}/bin`（Windows `Scripts`） | `{prefix}/bin`（Windows `Scripts`） |
| `include` / `platinclude` | `{base_prefix}/include` | `{base_prefix}/include` |
| `data` | `{base_prefix}` | `{prefix}` |

配置变量字典键：`py_version`、`py_version_short`、`py_version_nodot`、`prefix`、`exec_prefix`、`base_prefix`、`base_exec_prefix`、`platform`、`SIZEOF_VOID_P`。

---

## 4. 示例

### 4.1 编程创建并安装本地模块

```python
import os
import venv

env_dir = os.path.abspath('myenv')
venv.create(env_dir, prompt='demo')

# 无 pip：直接把模块放进环境的 site-packages
sp = os.path.join(env_dir, 'Lib', 'site-packages')
with open(os.path.join(sp, 'hello.py'), 'w', encoding='utf-8') as f:
    f.write("MESSAGE = 'hello from venv'\n")

# 环境内脚本（运行 <env>/bin/pylua 时 site-packages 已在 sys.path）
print('created:', os.path.isfile(os.path.join(env_dir, 'pyvenv.cfg')))
```

验证（POSIX）：

```bash
./build/pylua -c "import venv; venv.create('myenv')"
./myenv/bin/pylua -c "import sys, hello; print(hello.MESSAGE, sys.prefix)"
```

### 4.2 继承 `EnvBuilder` 做后置安装

```python
import os
import venv


class MyEnvBuilder(venv.EnvBuilder):
    """创建环境后自动写入一个项目模块与自定义脚本。"""

    def post_setup(self, context):
        """在默认 post_setup 外额外放入模块并登记自定义启动脚本。"""
        super().post_setup(context)
        mod = os.path.join(context.site_packages, 'myapp.py')
        with open(mod, 'w', encoding='utf-8') as f:
            f.write("VERSION = '1.0'\n")
        exe = os.path.join(context.bin_path, 'pylua.exe' if os.name == 'nt' else 'pylua')
        script = os.path.join(context.bin_path, 'myapp-run')
        with open(script, 'w', encoding='utf-8') as f:
            f.write('#!/bin/sh\n')
            f.write('exec "%s" -c "import myapp, sys; print(myapp.VERSION, sys.prefix)"\n' % exe)
        if os.name != 'nt':
            os.chmod(script, 0o755)


MyEnvBuilder(clear=True).create('env_app')
```

### 4.3 复用已有目录与清空

```python
import os
import venv

venv.create('env_keep')
with open('env_keep/Lib/site-packages/local_mod.py', 'w', encoding='utf-8') as f:
    f.write('X = 1\n')

venv.create('env_keep')            # 保留 local_mod.py（仅刷新配置/启动器/脚本）
assert os.path.exists('env_keep/Lib/site-packages/local_mod.py')

venv.create('env_keep', clear=True)  # 清空后重建：local_mod.py 被删除
assert not os.path.exists('env_keep/Lib/site-packages/local_mod.py')
```

### 4.4 系统 site-packages 开关与忽略文件开关

```python
import os
import venv

# 允许访问 base 环境的 site-packages
venv.create('env_sys', system_site_packages=True)
cfg = open('env_sys/pyvenv.cfg', 'r', encoding='utf-8').read()
assert 'include-system-site-packages = true' in cfg

# 跳过 .gitignore / CACHEDIR.TAG
venv.create('env_plain', scm_ignore_files=())
assert not os.path.exists('env_plain/.gitignore')
assert not os.path.exists('env_plain/CACHEDIR.TAG')
```

### 4.5 `sysconfig` 查询

```python
import sysconfig

print(sysconfig.get_python_version())                 # 3.15
print(sysconfig.get_default_scheme())                 # POSIX: posix_prefix；Windows: nt
paths = sysconfig.get_paths('venv', vars={'prefix': '/tmp/e', 'base_prefix': '/usr'})
print(paths['purelib'])                               # /tmp/e/Lib/site-packages
print(paths['stdlib'])                                # /usr/Lib
print(sysconfig.get_config_var('py_version'))         # 3.15.2
```

---

## 5. 限制与注意事项

### 5.1 能力边界

- **无 pip / ensurepip**：`with_pip=True`、`upgrade_deps=True`、`--upgrade-deps` 均抛 `RuntimeError('Unable to bootstrap pip; ensurepip is not available.')`；`--without-pip` 仅为兼容收参，CLI 默认也不安装 pip。依赖需自行放入 `<env>/Lib/site-packages`。
- **无符号链接**：本仓 `_os` 未提供 `os.symlink`/`os.readlink`，`symlinks=True` 与 `--symlinks` 均回退为复制解释器；`pathlib.symlink_to`/`readlink` 不可用。
- **目录布局**：POSIX 使用 `<env>/Lib/site-packages`（非 CPython 的 `lib/pythonX.Y/site-packages`）；运行期 `init_venv_impl` 只识别 `Lib/site-packages` 与 `lib/site-packages` 两种形态。
- **`scm_ignore_files`**：仅实现 `'git'`（写 `.gitignore`）；未知名称会在 `create()` 中因 `create_<name>_ignore_file` 不存在而抛 `AttributeError`。默认集合为 `('git',)`（API 与 CLI 均默认生成），与 CPython 3.15 的 `EnvBuilder`/`create()` 默认空集不同；`CACHEDIR.TAG` 为 PyLua 扩展，与 `.gitignore` 一起受 `--without-scm-ignore-files` / `scm_ignore_files=()` 控制。
- **`main()` 单目录**：一次只接受一个 `ENV_DIR`；CPython 支持多个目录。不提供 `--without-scm-ignore-files` 之外的 SCM 相关选项（如 `.hgignore`），也不生成 `.gitignore` 以外的 SCM 忽略文件。
- **`upgrade` 参数**：接受但无独立动作；重复创建本身会刷新 `pyvenv.cfg`、启动器与激活脚本并保留 `Lib/site-packages`（除非 `clear=True`）。
- **`pyvenv.cfg` 解析**：运行期仅识别 `home` 与 `include-system-site-packages`（值严格比较 `"true"`）；`version`/`executable`/`command` 仅作信息记录。不处理 `.pth`、`sitecustomize`/`usercustomize`、`site` 模块（无自动 `import site`）。
- **`home` 语义**：写入 `sys.base_prefix`，运行期按 base prefix 解释（用于 `<home>/Lib/site-packages` 与 `<home>/Lib`）；自定义环境若移动到其他目录使用，需要保证 `home` 仍指向原 base 安装（或在 `PYLUAVENV` 指向新位置前更新 `pyvenv.cfg`）。
- **`sys.base_exec_prefix`**：`init_venv_impl` 激活时不改写它（保持初始 exe 目录）；`venv` 构造 context 时用 `getattr(sys, 'base_exec_prefix', base_prefix)` 读取。
- **`-m MODULE` 约定**：不是 CPython `runpy` 语义——`pylua -m MODULE` 会导入模块并调用 `main()`，要求模块暴露 `main`（缺失时以 `SystemExit` 报错）；不自动执行包内 `__main__.pyl`。`sys.argv[0]` 置为模块 `__file__`（或模块名），CWD 绝对路径插入 `sys.path[0]`。`venv.main()` 的 `command` 字段因此记录为 `.../venv.pyl ENV ...` 形式。
- **`venv` 创建路径来源**：`setup_python` 复制 `context.executable`（`sys.executable`）到环境的 bin 目录。若当前解释器本身来自另一个 venv（在已激活环境里再创建环境），复制的仍是同一二进制，`home` 取 `sys.base_prefix`（base 安装），可正常工作。
- **`.plc` 缓存**：在一个环境的 `site-packages` 中导入 `.pyl`/`.py` 会在其旁生成 `.plc`；测试或打包清理环境时需连同 `.plc` 一起删除，或设置 `PYLUA_NO_PLC_CACHE=1`。
- **`sysconfig` 子集**：无 `parse_config_h`、`get_makefile_filename`、`get_python_inc`、`get_paths` 的 `posix_user`/`nt_user` scheme；`get_preferred_scheme('user')` 返回默认 scheme；`get_platform()` 依赖 `platform.machine()`（PyLua 中为环境变量/桩值）；`get_config_vars()` 每次按当前 `sys` 状态重新构造，不读 Makefile。
- **`embed` 构建**：`venv`/`sysconfig` 已登记 `tools/embed_stdlib.py` 的 `LAZY`，内嵌构建可导入；创建环境本身仍需要可写文件系统与在构建输出中可找到的解释器路径（标准文件模式构建体验完整）。

### 5.2 与既有 `sys._init_venv` 的关系

- `sys._init_venv(path)` 是显式入口，要求 `<path>/pyvenv.cfg` 存在（否则 `ValueError`），成功返回 `None`；它不创建任何文件，也不校验目录权限。
- 启动自动探测与 `sys._init_venv` 共用 `init_venv_impl`：读取相同字段、执行相同 `sys.prefix`/`base_prefix`/`sys.path` 修改；重复调用只追加尚无的路径，不会撤销之前的环境状态。需要切换环境时建议在新进程中完成（通过 `PYLUAVENV` 或启动器）。
- `tests/suite/275_venv.pyl` 与 `385_venv_nosite.pyl` 仍覆盖手工构造 `pyvenv.cfg` + `_init_venv` 的旧路径，包括 `Lib/site-packages` 缺失时不崩溃的行为。

---

## 6. 相关文档与源码

- 源码：[stdlib/venv.pyl](../../stdlib/venv.pyl)、[stdlib/sysconfig.pyl](../../stdlib/sysconfig.pyl)、[src/runtime/stdlib_sys.cpp](../../src/runtime/stdlib_sys.cpp)（`init_venv_impl` / `sys_init_venv` / `rt_register_stdlib` 启动探测）、[cli/pylua_main.cpp](../../cli/pylua_main.cpp)（`-m MODULE`）
- 测试：[tests/suite/981_venv_create.pyl](../../tests/suite/981_venv_create.pyl)、[982_sysconfig_basic.pyl](../../tests/suite/982_sysconfig_basic.pyl)、[275_venv.pyl](../../tests/suite/275_venv.pyl)、[385_venv_nosite.pyl](../../tests/suite/385_venv_nosite.pyl)
- 文档：[标准库说明](../标准库说明.md)、[使用说明](../使用说明.md)（CLI `-m` 与 `PYLUAVENV`）、[已知问题 §3.3](../已知问题.md#33-标准库边界)、[Python兼容路线图](../Python兼容路线图.md)
- 模块加载与 `.plc` 缓存：[使用说明 §5](../使用说明.md#5-模块加载缓存与-plz-分发)
- `sys` 模块接口：[sys 子模块文档](sys.md)
