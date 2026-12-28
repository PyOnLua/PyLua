# sys 模块设计与使用说明

> 模块名：`sys`（公开原生模块，启动期注册）
> 源码：`src/runtime/stdlib_sys.cpp`、`src/runtime/monitoring.cpp`、`src/runtime/import.cpp`
> 相关：`builtins`（[builtins.md](builtins.md)）、`loadlib`（[loadlib.md](loadlib.md)）

## 1. 定位与设计

`sys` 是解释器元信息与运行时配置的原生模块，设计目标是**给标准库和用户代码提供稳定的自省/控制面**：

- `sys.modules` 直接引用 `vm.modules`（普通 `Dict`，模块对象强根所在）；
- `sys.path` 是活列表：`PYLUAPATH` 拆分项 → `.` → `Lib` → `<exe目录>/Lib`（Windows）/系统库目录（POSIX 桌面）；宿主可在运行期修改，import 按顺序探测；
- `sys.argv` 为字符串列表，由 CLI 在启动时填充；嵌入宿主可自行设置；
- `sys.stdout/stderr/stdin` 是包装标准流的 `File` 对象；`vm.out/vm.errout` 仍用于底层输出重定向；
- `sys.version` 报 CPython 兼容串 `3.15.2 (PyOnLua vX.Y.Z)`，`sys.version_info` 为 `(3,15,2,'final',0)`，`sys.implementation.name` 报 `cpython`（兼容探测用）；项目自身版本看 `sys.pylua_version_info`；
- `sys.getrecursionlimit/setrecursionlimit`：当前仅记录值，**实际栈深度仍由 VM 的 `PYL_MAX_STACK`/调用深度守卫把守**（见[已知问题](../已知问题.md)与 [VM 架构](../VM整体架构与程序流程.md)）；
- `sys.getrefcount` 是接口桩（GC 无引用计数，恒返回 1）；
- `sys.audit` 是空实现（无审计钩子）；
- `sys.intern(str)` 走驻留串表，返回驻留副本/原串；
- `sys.exc_info()/exception()` 读取 `vm.last_exc`，`exc_info` 返回 `(type, value, traceback)`（惰性 traceback 会先物化）；
- `sys._getframemodulename(depth)`、`sys._getframeinfo(depth)` 走 Frame 实现；后者是项目扩展，返回 `(filename, lineno, funcname, module)`；
- `sys.monitoring` 与调试/跟踪桥由 `monitoring.cpp` 注册（`settrace`/`setprofile`/`getframe` 等，详见[调试说明](../pdb_bdb调试使用说明.md)）。

## 2. 接口概览

### 2.1 属性

| 属性 | 说明 |
|---|---|
| `path` | 模块搜索路径列表（可修改） |
| `argv` | 命令行参数列表 |
| `modules` | 已加载模块字典（`vm.modules` 同一对象） |
| `version` / `version_info` / `hexversion` | CPython 兼容版本信息 |
| `pylua_version_info` | PyOnLua 项目版本三元组 |
| `implementation` | `name/cache_tag/version/hexversion/_multiarch` |
| `flags` | 只读快照（`debug/inspect/optimize/...` 等字段） |
| `platform` / `byteorder` / `maxsize` / `executable` | 平台与解释器信息 |
| `prefix` / `base_prefix` / `exec_prefix` | 前缀路径（含 venv 初始化） |
| `dont_write_bytecode` | 字节码缓存开关（默认 0） |
| `stdlib_module_names` | 标准库名 `frozenset`（接口探测用） |
| `path_importer_cache` | import 路径缓存字典 |
| `stdin` / `stdout` / `stderr` | 标准流包装对象 |
| `monitoring` | 调试/监控接口对象（见调试文档） |

### 2.2 函数

| 函数 | 说明 |
|---|---|
| `exit([code])` | 抛 `SystemExit`；未捕获时转为进程退出码 |
| `intern(s)` | 驻留字符串 |
| `getsizeof(obj)` | 估算对象大小（字符串族按逻辑长度，容器含外置存储） |
| `getdefaultencoding()` | 恒 `'utf-8'` |
| `getrecursionlimit()` / `setrecursionlimit(n)` | 读取/记录递归上限（接口兼容） |
| `getrefcount(obj)` | 接口桩，恒 1 |
| `exc_info()` / `exception()` | 最近异常信息 |
| `audit(event, *args)` | 空实现 |
| `breakpointhook(*args, **kw)` | 默认 `breakpoint()` 钩子，导入 `pdb` |
| `_ic_stats()` | IC/quickening 运行期计数（`lookups/hits/misses/hit_rate/fills/...`） |
| `_getframemodulename(depth)` | 指定栈深度帧的模块名或 `None` |
| `_getframeinfo(depth)` | 项目扩展：`(filename, lineno, funcname, module)` |
| `_init_venv(path)` | 初始化 venv 路径（内部/兼容用） |

## 3. 使用示例

```python
import sys

print(sys.version_info[0], sys.version_info[1])
print(sys.pylua_version_info[0] >= 0)
print(sys.byteorder, sys.maxsize > 0)
print(sys.getdefaultencoding())
print(sys.intern('abc') is sys.intern('abc'))
print(sys.getsizeof(123) > 0, sys.getsizeof('abc') > 0)
print(sys.getrecursionlimit() >= 1)

st = sys._ic_stats()
print('lookups' in st, 'hit_rate' in st)
print('math' in sys.stdlib_module_names)
```

预期输出（版本号随构建变化）：

```
3 15
True
little True
utf-8
True
True True
True
True True
True
```

## 4. 限制与注意事项

- **递归上限是软记录**：`setrecursionlimit` 不会放宽 VM 的硬栈上限；深层递归仍可能触发 `RecursionError`/栈守卫错误。详见[已知问题](../已知问题.md)。
- **`getrefcount` 不可用于 GC 语义判断**：GC 引擎没有引用计数；弱引用/`gc.collect()` 才是生命周期观测手段。
- **`stdlib_module_names` 是探测集合**：包含已提供与常见 CPython 标准库名，不代表全部可导入；实际导入以 `stdlib/` 与内嵌表为准。
- **`sys.version` 报 CPython 兼容号**：用于第三方库探测；判断是否 PyOnLua 请用 `sys.pylua_version_info`。
- **`sys.path` 修改时机**：import 期间缓存可能已建立；新增路径后无需手动清理 `path_importer_cache`（按目录缓存），但 `importlib.invalidate_caches()` 可用于脚本层缓存刷新。
- **`sys.exit`**：抛 `SystemExit` 而非直接 `_exit`，因此可被 `try/except` 捕获并清理资源；在子线程/worker VM 中不要依赖它结束整个进程。
- `sys.stdout/stderr` 禁止关闭（`std` 标记）；需要捕获输出请用 `io.StringIO` 或重定向宿主 `vm.out`。

## 5. 相关文档

- [builtins 模块](builtins.md)
- [标准库说明](../标准库说明.md)
- [VM 整体架构与程序流程](../VM整体架构与程序流程.md)
- [已知问题](../已知问题.md)
- [pdb/bdb 调试使用说明](../pdb_bdb调试使用说明.md)
