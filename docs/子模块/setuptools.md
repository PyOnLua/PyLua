# setuptools 模块使用说明及示例

> 模块名：`setuptools`（纯脚本标准库 `stdlib/setuptools.pyl`，无原生内核）
> 定位：CPython `setuptools`/`distutils` 的**编译功能子集**——探测 C 编译器、拼装命令、调用 `subprocess` 把 C 源编译为 `.pil` 原生插件，并按 mtime 增量跳过
> 回归/示例：`examples/setuptools_demo/setup.pyl`；当前无独立 suite 用例，本文示例已在 Windows/GCC 环境手工验证
> 相关：[插件开发指南](../插件开发.md)、[插件C++封装](../插件C++封装.md)、[loadlib](loadlib.md)、[已知问题](../已知问题.md)

---

## 1. 定位与设计

### 1.1 能力边界

`setuptools` 只做一件事：**把 C 源编译成 PyOnLua 的 `.pil` 动态扩展库**。它是 CPython `setuptools build_ext` 的纯脚本等价物，零 native 面，依赖 `os`/`sys`/`subprocess`。

支持：

- 探测 C 编译器（`cc=` 参数 > `CC` 环境变量 > `PATH` 扫描）；
- 按 GNU（gcc/clang/cc）或 MSVC（cl）拼装编译/链接命令；
- 支持 `Extension` 的 include 目录、宏定义、库目录、链接库、附加编译/链接参数；
- 扫描源文件及其传递本地 `#include "..."` 依赖，按 mtime 判断是否需要重编；
- 编译失败自动删除半截产物（自愈，不留脏缓存）；
- `build` / `build_ext` / `--inplace` 命令面；输出 `.pil` 到 `build/`（默认）或当前目录（`--inplace`）。

不支持（明确不做）：

- 安装器（`install`/`develop`/`pip install`）、元数据落盘（`PKG-INFO`/`.dist-info`）、依赖解析、wheel/sdist/egg 构建；
- 纯 Python 包打包/复制；
- `build_ext` 之外的 distutils/setuptools 命令与选项（`--help`、`--build-lib`、`--force` 等均不支持，会抛 `BuildError`）；
- 交叉编译、并行编译、编译器自动探测脚本（如 MSVC 的 `vswhere`/`vcvarsall`）；
- `Extension` 的完整 distutils 参数面（如 `depends`/`language`/`runtime_library_dirs` 等）。

### 1.2 分层与工作流

```text
setup.pyl（用户自写脚本）
  from setuptools import Extension, setup
  setup(name="mylib", ext_modules=[Extension("mylib", ["mylib.c"])])
        ▼
setuptools.setup()                       解析 sys.argv[1:]（build / build_ext / --inplace）
  │  遍历 ext_modules；校验扩展名（点分标识符）
  │  计算输出路径：build/<name>.pil 或 --inplace 时 ./<name>.pil
  ▼
setuptools.build_extension(ext, out)
  │  1. 收集 include 目录（用户 include_dirs + 缺省探测）
  │  2. _scan_deps：源 + 传递本地 #include "..." 依赖
  │  3. _is_fresh：产物 mtime ≥ 全部依赖 mtime → 跳过（stats.skipped++）
  │  4. find_cc：cc= > CC 环境变量 > PATH（gcc→clang→cc→cl）
  │  5. _cmdline：按 GNU/MSVC 拼命令，_q 做 shell 安全转义
  │  6. subprocess.run(cmd, capture_output=True)
  │       失败：删除 out，抛 BuildError（附编译器诊断）
  │       成功：stats.built++
  ▼
输出 <name>.pil（ABI v12 动态库；C 侧入口 pyl_module_<name>）
```

- **纯脚本**：`setuptools` 模块没有对应的 `_setuptools` 原生模块；所有逻辑在 `stdlib/setuptools.pyl`。
- **外部工具依赖**：需要系统 PATH 中有可用的 C 编译器（或通过 `cc=` / `CC` 指定）。本仓自带 `gcc`/`clang` 工具链环境时直接可用。
- **状态归属**：`_STATS` 构建计数是模块级变量（每 VM 独立）；`Extension` 对象与返回路径列表属于当前 VM。无跨 VM 共享状态。

### 1.3 编译器与命令

**编译器探测顺序：**

1. `cc=` 参数（`setup(cc=...)` 或 `build_extension(cc=...)`）：可以是路径字符串，也可以是 `{'path': ..., 'family': 'gnu'|'msvc'}` 字典；
2. 环境变量 `CC`；
3. `PATH` 扫描：`gcc` → `clang` → `cc` → `cl`（Windows 同时尝试 `.exe` 与无后缀）。

- 找不到抛 `BuildError`；`cc` 显式给定但找不到同样抛 `BuildError`。
- `family` 由编译器 basename 判断：`cl`/`cl.exe` 为 `'msvc'`，其余为 `'gnu'`。
- MSVC 必须在已配置好 `PATH`（开发者命令提示符 / 已运行 `vcvarsall`）的环境中运行；本模块不做 `vswhere`/`vcvars` 自动编排。

**命令形态：**

```text
GNU:
  <cc> -O2 -shared -fPIC -I<dir> -D<macro> <sources...> \
       <extra_compile_args...> <extra_link_args...> \
       -L<libdir> -l<lib> -o <out>

MSVC:
  cl /LD /O2 /I<dir> /D<macro> <sources...> \
     <extra_compile_args...> <extra_link_args...> \
     /Fo:<outdir>/ /Fe:<out> \
     [ /link /LIBPATH:<libdir> <lib>.lib ... ]
```

- `define_macros`：元素为字符串或 `(name, value)`；`value is None` 生成 `-Dname`/`/Dname`，否则 `name=value`（值经 `str()`）。
- `libraries` 只接名称（GNU `-l<name>`，MSVC `<name>.lib`）；`library_dirs` 生成 `-L<dir>` / `/LIBPATH:<dir>`。
- `extra_compile_args` 与 `extra_link_args` 原样追加（同样经过 shell 转义）。

**shell 转义（`_q`）与限制：**

- `subprocess.run(cmd, capture_output=True)` 以字符串命令运行，具有 shell 语义（Windows `cmd.exe` / POSIX `sh`）。
- 任何平台都拒绝包含 `\r`、`\n`、`\x00` 的参数（`ValueError('unsafe character in command argument')`）。
- Windows 额外拒绝 `"`、`%`、`!`（cmd 引号/变量展开无法可靠转义）；需要时用不含这些字符的路径或改用无 shell 方案。
- 需要引号的参数在 Windows 用双引号包裹并转义反斜杠/引号；POSIX 用单引号并处理 `'`。
- 因此**路径含 `%`（Windows）、内嵌双引号、换行/NUL 时不可用**；这是已知边界。

### 1.4 增量构建与失败自愈

- `_scan_deps(sources, include_dirs)` 从每个源文件开始，递归扫描文本中的本地 `#include "..."`：
  - 候选目录顺序：当前文件所在目录 → `include_dirs`；
  - 只追踪引号形式 `"..."`，不追踪系统头 `<...>`；
  - 使用简单文本扫描（不是完整 C 预处理器），注释/字符串中的伪 `#include` 可能被误判；
  - 找不到的 include 文件被忽略。
- `_is_fresh(out, deps)`：产物存在且 `out.mtime >= 所有依赖.mtime` → 视为新鲜，跳过编译（`stats()['skipped'] += 1`，verbose 时打印 `skip (fresh): <out>`）。
- 增量**只按 mtime**：不跟踪编译器、编译参数、`CC` 环境变量、系统头文件或库变化；修改这些后需 touch 源文件或删除产物强制重编。
- 编译失败：`subprocess.run` 返回码非 0 时删除 `out`（避免留下半截产物），再抛 `BuildError("compiler failed (rc=...):\n<stderr 或 stdout>")`。
- 编译成功：`stats()['built'] += 1`，verbose 时打印 `built: <out>`。

---

## 2. 接口

### 2.1 模块级对象

| 名称 | 说明 |
|---|---|
| `Extension(name, sources, include_dirs=None, define_macros=None, libraries=None, library_dirs=None, extra_compile_args=None, extra_link_args=None)` | 单插件构建描述；`sources` 不能为空（否则 `ValueError`）；各列表参数复制为 list |
| `setup(name=None, version=None, ext_modules=None, build_dir=None, cc=None, verbose=True, description=None, author=None, url=None, license=None)` | 编译 `ext_modules` 中每个扩展；返回产物路径列表；元数据参数仅接受、不生效 |
| `build_extension(ext, out, cc=None, verbose=True)` | 构建单个 `Extension` 到 `out`；返回 `out`；增量命中跳过 |
| `find_cc(prefer=None)` | 定位编译器，返回 `{'path': 完整路径, 'family': 'gnu'|'msvc'}`；失败抛 `BuildError` |
| `stats()` | 返回当前 VM 累计构建计数 `{'built': int, 'skipped': int}` 的副本 |
| `BuildError(RuntimeError)` | 编译失败/编译器不可用/不支持的命令或选项 |

> 内部辅助 `_q`、`_which`、`_family`、`_default_include_dirs`、`_iter_includes`、`_scan_deps`、`_is_fresh`、`_cmdline`、`_makedirs` 不属于稳定公共接口；本文档仅描述其行为。

### 2.2 `Extension`

构造参数：

| 参数 | 类型/默认 | 说明 |
|---|---|---|
| `name` | `str`，必填 | 扩展模块名；点分标识符（每段 `str.isidentifier()`），如 `"mylib"`、`"pkg.mylib"`；决定输出路径与入口符号 |
| `sources` | 序列，必填非空 | C 源文件路径列表（相对当前工作目录或绝对路径） |
| `include_dirs` | 序列，默认 `[]` | 附加头文件搜索目录（`-I`/`/I`）；缺省探测目录会自动追加 |
| `define_macros` | 序列，默认 `[]` | 宏定义：字符串或 `(name, value)`；`value=None` 只定义名字 |
| `libraries` | 序列，默认 `[]` | 链接库名（不含 `-l`/`.lib` 后缀） |
| `library_dirs` | 序列，默认 `[]` | 链接库搜索目录（`-L`/`/LIBPATH:`） |
| `extra_compile_args` | 序列，默认 `[]` | 附加编译参数（原样追加） |
| `extra_link_args` | 序列，默认 `[]` | 附加链接参数（原样追加） |

- 实例属性与构造参数同名（`name`、`sources`、`include_dirs`、`define_macros`、`libraries`、`library_dirs`、`extra_compile_args`、`extra_link_args`）。
- 只检查 `sources` 非空；源文件不存在/语法错误由编译器报错（`BuildError`）。
- 扩展名决定输出相对路径：`Extension("a.b")` → `a/b.pil`；C 入口符号约定 `pyl_module_a_b`（点替换为下划线）。

### 2.3 `setup`

```python
setup(name=None, version=None, ext_modules=None, build_dir=None,
      cc=None, verbose=True, description=None, author=None,
      url=None, license=None) -> list[str]
```

- **命令行解析**：扫描 `sys.argv[1:]`：
  - `build`、`build_ext`：接受（两者同义，均为编译）；
  - `--inplace`：产物写到当前工作目录（与扩展名相对路径同构）；
  - 其他任何 token：抛 `BuildError("unsupported command/option '...' ...")`。
  - 缺省（无命令参数）等价 `build_ext`；默认产物落 `build_dir or 'build'` 下。
- **无 `ext_modules`**：打印 `setuptools subset: no ext_modules — nothing to build (纯 Python 包安装不在本子集能力面)` 并返回 `[]`。
- **元数据参数**：`name`、`version`、`description`、`author`、`url`、`license` 仅为兼容调用形状，**no-op**，不落盘。
- **扩展名校验**：`ext.name` 必须是 `str`，按 `.` 分段后每段必须 `isidentifier()`；否则抛 `ValueError("invalid extension name: ...")`（例如 `"bad-name"` 非法）。
- **输出路径**：
  - 默认：`os.path.join(build_dir or 'build', name.replace('.', os.sep) + '.pil')`；
  - `--inplace`：`name.replace('.', os.sep) + '.pil'`（相对当前 CWD）；
  - 自动逐层创建输出目录。
- **返回值**：按 `ext_modules` 顺序返回产物路径列表（字符串）。
- **`cc`**：传给 `build_extension`；可以是路径字符串、`{'path':..., 'family':...}` 字典或 `None`（自动探测）。
- **`verbose`**：`True` 时打印命令、`built:`/`skip (fresh):` 以及缺省头目录未命中的提示；`False` 时静默（编译器自身输出仍被捕获，不直接打印）。

### 2.4 `find_cc` 与 `build_extension`

**`find_cc(prefer=None)`：**

- `prefer` 非 `None`（或未传时取环境变量 `CC`）：
  - 若值是存在的文件路径，直接使用；
  - 否则当作命令名在 `PATH` 中查找（`_which([cand])`）；
  - 找不到抛 `BuildError("compiler not found: ...")`；
  - `family` 由 `prefer` 的 basename 判断（`cl`/`cl.exe` → `msvc`，否则 `gnu`）。
- `prefer`/`CC` 都没有时：按 `gcc` → `clang` → `cc` → `cl` 在 `PATH` 中查找；找不到抛 `BuildError("no C compiler on PATH ...")`。
- Windows 查找同时尝试 `<name>.exe` 与 `<name>`。

**`build_extension(ext, out, cc=None, verbose=True)`：**

1. 组装 include 目录：`ext.include_dirs` 在前，追加缺省探测命中的目录（去重）；
2. 缺省 include 目录探测顺序：`src`（相对 CWD）、`<exe>/../src`、`<exe>/include`、`<exe>/../include`，取第一个含 `host/pylua_ext.h` 的目录；全部未命中时打印提示（verbose）并继续（编译可能因找不到头文件失败）；
3. 扫描依赖并做 mtime 新鲜度判断；
4. 选择编译器并拼命令，执行 `subprocess.run`；
5. 失败删除 `out` 并抛 `BuildError`；成功更新 `stats()` 并返回 `out`。

### 2.5 `stats`

```python
stats() -> {'built': int, 'skipped': int}
```

- 返回当前 VM 的累计计数副本（修改返回值不影响内部状态）；无重置函数。
- `built`：实际执行编译器并成功的次数；`skipped`：因增量新鲜而跳过的次数。
- 每次 `setup()` 构建多个扩展时逐扩展累计；同 VM 多次 `setup()` 持续累加。

---

## 3. 使用示例

> 以下示例在仓库根目录运行；编译器输出/路径随环境变化。

### 3.1 最小 `setup.pyl`（对应仓库示例）

`examples/setuptools_demo/setup.pyl`：

```python
from setuptools import Extension, setup

setup(
    name="counter",
    ext_modules=[
        Extension("counter", ["examples/loadlib_demo/counter.c"]),
    ],
)
```

在仓库根目录执行：

```bash
# 默认输出：build/counter.pil
./build/pylua examples/setuptools_demo/setup.pyl

# 就地输出：./counter.pil（便于 import/loadlib 直接探测）
./build/pylua examples/setuptools_demo/setup.pyl build_ext --inplace
```

当前环境（Windows/GCC）`--inplace` 实测输出：

```text
C:\...\gcc.exe -O2 -shared -fPIC -Isrc examples/loadlib_demo/counter.c -o counter.pil
built: counter.pil
```

> ⚠️ 注意：仓库自带的 `examples/loadlib_demo/counter.c` 是早期 ABI 示例，**没有导出 `pyl_abi_version`**；编译本身能成功，但在当前 ABI v12 宿主上 `loadlib`/`import counter` 会报 `ABI version mismatch (plugin 1, host 12, min 12)`。新写插件请按 §3.2 导出 `pyl_abi_version`（参见[插件开发指南](../插件开发.md)）。

### 3.2 可加载的最小插件与构建脚本

`hello.c`（放在工程目录，如 `build/tmp/hello.c`）：

```c
#include "host/pylua_ext.h"

int pyl_abi_version(void) { return PYL_ABI_VERSION; }

static pyl_value f_hello(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_str(vm, "hello", 5);
}

pyl_value pyl_module_hello(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                           int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "hello");
  api->module_set(vm, m, "hello", api->new_function(vm, f_hello, NULL));
  return m;
}
```

`setup.pyl`：

```python
from setuptools import Extension, setup

setup(
    name="hello",
    ext_modules=[
        Extension("hello", ["build/tmp/hello.c"], include_dirs=["src"]),
    ],
)
```

运行与加载：

```bash
./build/pylua setup.pyl build_ext --inplace
# 输出 ./hello.pil

./build/pylua -c "m = loadlib('hello.pil', 'pyl_module_hello')(); print(m.hello())"
# => hello
```

- 入口符号 `pyl_module_<模块名>`；`Extension("pkg.hello")` 对应符号 `pyl_module_pkg_hello`。
- 当前 ABI 版本为 v12；插件必须导出 `pyl_abi_version` 返回 `PYL_ABI_VERSION`，否则加载器按 v1 处理并拒绝。详细 ABI/根/句柄纪律见[插件开发指南](../插件开发.md)。

### 3.3 多扩展、宏、库与附加参数

```python
from setuptools import Extension, setup

ext = Extension(
    "pkg.mylib",
    sources=["src/mylib.c"],
    include_dirs=["include", "src"],
    define_macros=[("MYLIB_VERSION", 2), ("MYLIB_DEBUG", None)],
    libraries=["m"],
    library_dirs=["lib"],
    extra_compile_args=["-Wall", "-Wextra"],
    extra_link_args=["-Wl,--no-undefined"],
)

print(setup(name="mylib", version="1.0", ext_modules=[ext], build_dir="out"))
```

- GNU 生成命令大致为：
  `gcc -O2 -shared -fPIC -Iinclude -Isrc -DMYLIB_VERSION=2 -DMYLIB_DEBUG src/mylib.c -Wall -Wextra -Wl,--no-undefined -Llib -lm -o out/pkg/mylib.pil`
- MSVC 生成命令大致为：
  `cl /LD /O2 /Iinclude /Isrc /DMYLIB_VERSION=2 /DMYLIB_DEBUG src/mylib.c ... /Fo:out/pkg/ /Fe:out/pkg/mylib.pil /link /LIBPATH:lib m.lib`
- 实际命令以 `verbose=True` 打印为准；参数经过 shell 转义。

### 3.4 增量构建与 `stats()`

```python
import os
import shutil
from setuptools import Extension, setup, stats

ext = Extension("hello", ["build/tmp/hello.c"], include_dirs=["src"])
outdir = "build/tmp/hello_out"
if os.path.exists(outdir):
    shutil.rmtree(outdir)

print("before", stats())
outs = setup(ext_modules=[ext], build_dir=outdir, verbose=False)
print("built", outs, stats())
outs2 = setup(ext_modules=[ext], build_dir=outdir, verbose=False)
print("second", outs2 == outs, stats())
```

首次输出：

```text
before {'built': 0, 'skipped': 0}
built ['build/tmp/hello_out\\hello.pil'] {'built': 1, 'skipped': 0}
second True {'built': 1, 'skipped': 1}
```

- 第二次调用时产物 mtime 不早于源文件，增量跳过；`skipped` 增加 1。
- 修改 `build/tmp/hello.c`（或它包含的本地头文件）后再次运行会重新编译。
- 修改编译参数/宏/编译器本身不会触发重编（mtime 判据不感知），需 touch 源或删除产物。

### 3.5 错误与边界

```python
from setuptools import Extension, setup, find_cc, BuildError

try:
    Extension("x", [])
except Exception as e:
    print("empty-src", type(e).__name__)
# => empty-src ValueError

try:
    find_cc("definitely-no-such-cc-xyz")
except Exception as e:
    print("bad-cc", type(e).__name__)
# => bad-cc BuildError

try:
    setup(ext_modules=[Extension("bad-name", ["x.c"])])
except Exception as e:
    print("bad-name", type(e).__name__)
# => bad-name ValueError

print(setup(ext_modules=None))
# => setuptools subset: no ext_modules — nothing to build (纯 Python 包安装不在本子集能力面)
# => []
```

不支持的命令/选项：

```bash
./build/pylua setup.pyl install
# => BuildError: unsupported command/option 'install' (supported: build, build_ext, --inplace)
```

编译失败：

```python
try:
    setup(ext_modules=[Extension("bad", ["no_such_file.c"])], verbose=False)
except BuildError as e:
    print("compile-failed", "compiler failed" in str(e))
# => compile-failed True
```

- 编译失败会自动删除可能已产生的半截 `out`；`BuildError` 文本包含编译器返回码与 `stderr`（若为空则 `stdout`）。

### 3.6 观察命令与编译环境

```python
from setuptools import find_cc

print(find_cc())
# 当前 Windows/GCC 环境示例：
# {'path': 'C:\\...\\gcc.exe', 'family': 'gnu'}
```

- 也可通过 `cc=` 指定：
  - 路径字符串：`setup(ext_modules=[...], cc="/path/to/gcc")`
  - 显式字典：`setup(ext_modules=[...], cc={"path": "/path/to/cl", "family": "msvc"})`
- `CC` 环境变量在未传 `cc=` 时生效；显式 `cc=` 优先。
- 需要 MSVC 时请在开发者命令提示符（已配置 `cl` 在 `PATH`）运行，或通过 `cc=` 指向 `cl.exe`。

---

## 4. 构建与验证

### 4.1 模块可用性

`setuptools` 是纯脚本标准库，随构建复制到 `build/Lib/setuptools.pyl`（或内嵌标准库）：

```bash
# 查看模块帮助（直接运行模块时的内置提示）
./build/pylua -c "import setuptools; print(setuptools.__name__)"
# => setuptools
```

不需要生成 `.pil` 或额外原生依赖；编译产物 `.pil` 依赖系统 C 编译器。

### 4.2 手工验证记录

当前 Windows/GCC 环境已验证：

- `find_cc()` 命中 `gcc`（`family='gnu'`）；
- `Extension("hello", ...)` 构建成功，`stats()` 从 `{'built': 0, 'skipped': 0}` 变为 `{'built': 1, 'skipped': 0}`；
- 二次构建增量跳过：`{'built': 1, 'skipped': 1}`；
- 构建产物 `hello.pil` 通过 `loadlib(..., "pyl_module_hello")()` 加载并调用 `m.hello()` 返回 `hello`；
- `Extension` 空源 `ValueError`、未知编译器 `BuildError`、非法扩展名 `ValueError`、无 `ext_modules` 返回 `[]` 均符合预期；
- `examples/setuptools_demo/setup.pyl build_ext --inplace` 成功生成 `counter.pil`。

当前没有针对 `setuptools` 的独立 `tests/suite` 用例；上表为手工冒烟验证结果。实际编译/加载受宿主 ABI 版本与 C 编译器环境影响。

---

## 5. 限制与注意事项

### 5.1 功能边界

- **只编译 `.pil`**：不做安装、元数据、依赖解析、wheel/sdist/egg、纯 Python 包处理；`name/version/description/author/url/license` 参数被接受但不生效。
- **命令面很窄**：仅 `build` / `build_ext` / `--inplace`；`install`、`develop`、`sdist`、`bdist_wheel`、`--help` 等全部抛 `BuildError`。
- **`Extension` 参数是子集**：不支持 `depends`、`language`、`runtime_library_dirs`、`swig_opts` 等；`libraries` 只接库名，不解析 `:filename`/`foo.lib` 等复杂语法。
- **不解析 `setup.cfg`/`pyproject.toml`**：只执行脚本显式传给 `setup()` 的参数。
- **编译器需外部可用**：PATH 无 gcc/clang/cc/cl 且未指定 `cc`/`CC` 时抛 `BuildError`；MSVC 需事先配置好环境，不做自动探测/初始化。
- **无并行/缓存**：多扩展顺序编译；没有编译缓存目录（仅输出文件 mtime 增量）；没有清理命令。

### 5.2 平台与路径

- **shell 语义**：`subprocess.run(cmd)` 使用字符串命令，Windows 走 `cmd.exe`、POSIX 走 `sh`；参数由 `_q` 转义。
- **Windows 禁用字符**：路径/参数含 `"`、`%`、`!` 时 `_q` 直接抛 `ValueError("unsafe character in command argument")`；所有平台禁用 `\r`、`\n`、`\x00`。
- **Windows 已加载 `.pil` 写锁**：同一进程内加载过的 `.pil` 会被加载器保持文件锁，无法覆盖重建（`PermissionError`）；重新编译请在新的 `pylua` 进程中执行，或先不加载再构建。
- **默认 include 探测**：仅查 `src`、可执行文件相邻的 `../src`/`include`/`../include` 中是否存在 `host/pylua_ext.h`；在其它目录运行且未显式 `include_dirs` 时可能找不到头文件（verbose 会提示 note）。
- **输出目录**：`--inplace` 以当前工作目录为根；默认 `build` 或 `build_dir`；扩展名每段必须是合法标识符（不允许连字符、空段）。

### 5.3 增量与错误处理

- **mtime 判据不完整**：不跟踪编译器版本、编译/链接参数、宏值、`CC` 变化、系统头文件或库文件变化；修改这些后不会自动重编，需 touch 源文件或删除输出。
- **依赖扫描是文本近似**：只追踪 `#include "..."` 本地包含，不追踪 `<...>`；注释/字符串中的伪指令可能被误判；找不到的头文件被忽略（由编译器报错）。
- **失败清理**：编译器返回非 0 时删除 `out` 并抛 `BuildError`；但若编译器只产生部分临时文件（如 `.o`/`.obj`）可能残留在输出目录（MSVC `/Fo` 指向输出目录）；`BuildError` 文本包含诊断输出。
- **`stats()` 是累计值**：无重置接口；新 VM 从 0 开始；修改返回的字典不影响内部计数。
- **并发**：模块无锁；不要在多个线程/进程同时对同一输出文件运行构建；同一 VM 单线程顺序调用安全。

### 5.4 插件 ABI 与加载

- 编译产物是 PyOnLua `.pil` 动态库，必须匹配当前宿主 ABI（当前 **v12**）；插件必须导出 `pyl_module_<name>`（点分名用下划线）与可选的 `pyl_abi_version`（返回 `PYL_ABI_VERSION`）。
- 未导出 `pyl_abi_version` 时加载器按 v1 处理，当前宿主会以 `ABI version mismatch` 拒绝；旧示例 `examples/loadlib_demo/counter.c` 即属于此情况（编译成功但不能在当前 ABI 加载）。
- 插件源需包含公共头 `src/host/pylua_ext.h`（默认 include 目录命中 `src` 时可直接 `#include "host/pylua_ext.h"`）；C++ 插件需 `extern "C"` 导出入口与版本符号，并遵守异常不穿越 ABI 的纪律（见[插件开发指南](../插件开发.md)）。
- Windows 下不要在同一进程内加载 `.pil` 后再用 `setuptools` 覆盖它（文件锁）；先构建、后加载。

---

## 6. 相关文档

- [插件开发指南](../插件开发.md)：`.pil` ABI、入口符号、C/C++ 插件编译规范与根/句柄纪律
- [插件C++封装](../插件C++封装.md)：C++ 插件薄封装
- [loadlib 模块](loadlib.md)：`loadlib()` 显式加载与 `import` 自动集成
- [标准库说明](../标准库说明.md)：`setuptools` 在标准库分层中的位置
- [已知问题](../已知问题.md)：平台/工具链边界
- [嵌入指南](../嵌入指南.md)：宿主链接与插件分发
- 源码：`stdlib/setuptools.pyl`；示例：`examples/setuptools_demo/setup.pyl`、`examples/loadlib_demo/counter.c`
