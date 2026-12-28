# loadlib 内建函数使用说明及示例

> 名称：`loadlib`（**内建函数**，不是可导入模块；`import loadlib` 会抛 `ImportError`）
> 源码：`src/runtime/loadlib.cpp`（`loadlib`、`pyl_ApiV1` 实现、插件入口包装）、`src/core/dylib.cpp`（平台动态加载器 + 进程级库注册表）
> 回归用例：`tests/suite/276_loadlib.pyl`、`617_loadlib_serial_codegen_critical.pyl`、`795_audit_plugin_loops.pyl`；插件源 `tests/ext/testext.c`
> 相关：[插件开发指南](../插件开发.md)、[插件C++封装](../插件C++封装.md)、[setuptools](setuptools.md)、[嵌入指南](../嵌入指南.md)、[标准库说明](../标准库说明.md)

---

## 1. 定位与设计

### 1.1 职责

`loadlib(path, symbol)` 是 PyOnLua 的**二进制扩展库装载原语**，语义参考 Lua `package.loadlib`：

- `.pil` 本质是平台动态库（Windows DLL / POSIX SO/Dylib），导出 ABI 版本符号 `pyl_abi_version` 与模块入口符号（约定 `pyl_module_<name>`）；
- `loadlib` 负责：打开动态库 → 解析指定符号 → 做 ABI 版本校验 → 返回一个**可调用原生包装对象**；调用该包装对象即执行插件入口；
- 特殊符号 `"*"`：只打开/链接动态库并返回 `True`（**不解析入口符号，也不做 ABI 校验**，见 §2.1）；
- `loadlib` 只做“显式路径 + 显式符号”的装载，不做 `sys.path`/`Lib` 搜索；`import` 机制在找到 `.pil` 后复用同一套打开/包装/ABI 校验路径（见 §2.2）。

`loadlib` 注册在 `vm.builtins`（`rt_register_loadlib`），无需 `import` 即可使用；它不是 `stdlib/*.pyl` 模块，也没有 `loadlib.pyl` 文件。

### 1.2 架构与流程

```text
脚本 loadlib(path, symbol)
  ▼
n_loadlib（src/runtime/loadlib.cpp）
  │  参数校验：必须恰好 2 个 str（否则 TypeError）
  │  pyl_dylib_open(path)：平台加载器 + 进程级缓存（Windows LoadLibraryW / POSIX dlopen）
  │  symbol == "*" → 直接返回 True（不解析符号、不校验 ABI）
  │  pyl_dylib_sym(lib, symbol) → 缺失抛 ImportError
  │  pyl_dylib_sym(lib, "pyl_abi_version") → 缺失视为 v1；校验 [PYL_ABI_MIN_VERSION, PYL_ABI_VERSION]
  │  make_ext_native(fn, user=null, name=symbol) → 可调用 T_NATIVE 包装
  ▼
调用包装 fn(args...)
  ▼
ext_trampoline
  │  深度/重入守卫；保存/恢复 ext_args_base/ext_nargs/ext_kw/ext_self
  │  调用插件 C 入口：pyl_cfun_t(api, vm, args_base, nargs, kw, user)
  │  转换返回值（句柄/立即数）；收口异常与 pending error；释放临时 ABI 句柄帧
  ▼
插件入口（C/C++，纯 C ABI）
  │  通常 new_module → module_set 挂函数/常量 → 返回模块对象
  └  也可返回任意 pyl_value（loadlib 不强制模块；import 要求必须返回模块）

import 模块（.pil 分支）
  │  按模块搜索路径找到 .pil → 同款 pyl_dylib_open
  │  symbol = "pyl_module_" + 模块名（点号替换为下划线）
  │  解析符号 + 校验 pyl_abi_version（与 loadlib 同口径）
  │  先放占位 Module 防入口回导重入 → 调用入口（要求返回 T_MODULE）
  │  失败回滚占位；成功挂 sys.modules、设 __file__、绑定父包
```

- **原生包装对象**：`loadlib` 返回的 `T_NATIVE` 是 `ext_trampoline` 的壳；`ExtFn` 盒（`fn`/`user`）由 `Native` 的 `user_free` 在 GC 回收时释放。
- **`ext_trampoline` 边界**：设置 `vm.ext_args_base/ext_nargs/ext_kw/ext_self`，并保存/恢复；插件调用期间的 `PylThrown` 会通过 `pyl_land_recover` 回滚 VM 帧/根水位/句柄临时帧后重新抛出；非 `PylThrown` 异常会被收口为 pending 异常再转 `PylThrown`，**异常不穿越 C ABI 返回宿主**。
- **C ABI**：插件入口签名为 `pyl_cfun_t`（`pyl_value (*)(const pyl_ApiV1*, pyl_vm*, uint32_t, int, pyl_kw*, void*)`）；完整 ABI 槽位、句柄/根纪律、`T_PLUGIN` 对象钩子见[插件开发指南](../插件开发.md)。
- **动态库共享**：`loadlib` 与 `import .pil` 共用 `pyl_dylib_open`/`pyl_dylib_sym`，同一路径打开的是同一份进程内动态库句柄。

### 1.3 动态库生命周期

- **进程级注册表**：`src/core/dylib.cpp` 用 `std::mutex` + `std::vector<LibEntry>` 维护已打开库；Windows 键为路径转小写并统一 `/`，POSIX 为原样路径字符串；重复打开同一路径复用句柄并递增引用计数。
- **永不卸载**：正常路径不调用 `FreeLibrary`/`dlclose`；动态库映射在进程生命周期内常驻（避免已注册插件函数/类型/对象 free 钩子悬空）。`vm_destroy` 只释放 VM 侧的包装、模块对象与 per-VM 插件状态，不卸载动态库。
- **路径别名**：不做符号链接/`..` 解析；不同写法的同一文件可能各占一个加载器句柄（Windows 大小写/斜杠已归一；POSIX 为原样字符串）；不影响正确性，只多占句柄。
- **并发打开**：加载器本身有锁；并发首次打开同一路径时，后到者会把重复句柄退还给先到者（仍不卸载）。
- **Windows 文件锁**：动态库加载后由进程持有文件映射；同一进程内加载过的 `.pil` 不能被覆盖写入（重新构建需新进程，或用 `setuptools` 先构建后加载）。

### 1.4 ABI 版本校验

当前宿主 ABI：**v12**（`PYL_ABI_VERSION == 12`，`PYL_ABI_MIN_VERSION == 12`；槽位表见 `src/host/pylua_ext.h` 与[插件开发指南](../插件开发.md)）。

- 解析入口符号后，`loadlib` 查找 `pyl_abi_version` 符号并调用，取返回值 `pv`；
- 未导出 `pyl_abi_version` 时 `pv = 1`（视为 v1，已不兼容）；
- 要求 `PYL_ABI_MIN_VERSION <= pv <= PYL_ABI_VERSION`，否则抛 `ImportError("loadlib: ABI version mismatch in library '<path>' (plugin <pv>, host 12, min 12)")`；
- 插件应按当前头文件导出：

```c
int pyl_abi_version(void) { return PYL_ABI_VERSION; }
```

- 升级宿主 ABI 后，旧 `.pil` 必须用新头文件重编（`PIL=all` 重建插件，或 `setuptools` 重新编译）。

### 1.5 插件对象与 per-VM 状态

- **`T_PLUGIN` 对象**：插件用 `api->new_object(vm, &hooks, self)` 创建，`pyl_obj_hooks` 提供 `getattr`/`free` 等钩子；对象由 GC 管理，`free` 钩子在 GC 回收时调用，插件负责释放 `self` 指向的 C 资源。
- **插件函数**：`api->new_function(vm, fn, user)` 返回原生函数；`user` 会作为 `ext_trampoline` 的 `user` 参数传入；带 `owner` 的函数（如对象方法）会保持 owner 对象存活（用例 617 验证 detached 方法在 GC 后仍持有 owner）。
- **per-VM 状态**：`api->vm_state_get/vm_state_set` 的状态节点由 `vm_destroy` 统一释放；不同 VM 的插件状态互相独立。
- **对象生命周期纪律**：插件侧只通过 ABI 句柄（`pyl_value`）与宿主交互；跨 API 分配点保存对象需用 `handle_retain`/`handle_retain_slot`，临时句柄在返回后失效；不要缓存裸 `GCObject*` 跨分配/GC 点（详见[插件开发指南](../插件开发.md)）。
- **线程**：插件入口在调用它的 VM 线程执行；不同 VM 线程各自有独立 VM/GC；插件不得跨 VM 共享 `Value`/`GCObject*`，跨线程数据用 `serialize` 或 `thread_shared`。插件自身的 C 全局状态如被多 VM 使用，需要自行加锁。

---

## 2. 接口

### 2.1 `loadlib(path, symbol)`

```python
f = loadlib(path: str, symbol: str)
```

- **参数**：必须恰好 2 个位置参数，且均为 `str`；否则抛 `TypeError("loadlib expects (path: str, symbol: str)")`（多参/少参/非 str 均同）。
- **`path`**：真实文件系统路径（绝对或相对当前工作目录），传给平台动态加载器；不做 `sys.path`/`Lib` 搜索。Windows 对 UTF-8 路径转宽字符（非法 UTF-8 回退 ACP，兼容 argv 直传路径）；POSIX 直接 `dlopen(path, RTLD_NOW | RTLD_LOCAL)`。
- **`symbol`**：
  - 普通字符串：在动态库中查找该导出符号，返回可调用原生包装；
  - 特殊值 `"*"`：打开动态库成功后立即返回 `True`（Lua 语义）；**不解析入口符号，也不检查 `pyl_abi_version`**。适合验证库文件/依赖能否加载；要验证 ABI 或调用入口，请传真实符号或走 `import`。
- **返回值**：
  - 普通符号：可调用原生包装对象；调用时把参数/关键字原样传给插件入口；入口返回值按 ABI 转换回脚本值；
  - `"*"`：`True`。
- **错误**（均为 `ImportError`，除参数类型错误为 `TypeError`）：

| 情况 | 异常消息（格式） |
|---|---|
| 路径不存在/空路径/依赖缺失/架构不匹配/编码失败 | `loadlib: could not load library '<path>': <reason>`；Windows 常见 reason：`empty path`、`module not found (path or dependency missing)`、`not a valid executable (bitness mismatch?)`、`LoadLibrary failed (GetLastError=...)`；POSIX 为 `dlerror()` 文本 |
| 符号缺失 | `loadlib: symbol '<symbol>' not found in library '<path>'` |
| ABI 版本不匹配 | `loadlib: ABI version mismatch in library '<path>' (plugin <pv>, host <host>, min <min>)` |
| 参数个数/类型错误 | `TypeError: loadlib expects (path: str, symbol: str)` |

- **检查顺序**：先打开库，再解析符号；普通符号解析成功后才检查 `pyl_abi_version`；`"*"` 在打开库后直接返回，不进入符号/ABI 检查。
- **多次调用**：`loadlib` 不缓存入口包装（每次返回新包装对象），但底层动态库句柄复用；入口函数本身每次调用都会执行（模块初始化逻辑若需要只执行一次，应由插件或 `import` 缓存负责）。
- **不注册模块**：`loadlib` 不会把返回模块写入 `sys.modules`，也不会自动设置 `__file__`；需要模块语义请用 `import` 或自行登记。

### 2.2 `import` 对 `.pil` 的集成

`import foo`（或 `import pkg.foo`）在模块搜索路径找到 `foo.pil` 时，由 `import.cpp` 的 `import_pil_module` 处理，与 `loadlib` 共享打开与包装路径：

1. **模块名校验**：只允许点分、非空段；拒绝空名、空段（`a..b`/`.a`/`a.`）、内嵌 NUL、`/`/`\`、控制字符（`< 0x20` 或 `0x7f`）；非法抛 `ImportError("invalid module name...")`。
2. **入口符号**：`pyl_module_` + 模块名，模块名中的 `.` 替换为 `_`；例如 `import pkg.foo` 查找 `pyl_module_pkg_foo`；符号缺失抛 `ImportError("loadlib: symbol '...' not found in library '...'")`。
3. **ABI 校验**：与 `loadlib` 相同，未导出 `pyl_abi_version` 视为 v1 并拒绝；范围 `[PYL_ABI_MIN_VERSION, PYL_ABI_VERSION]`。
4. **占位与回滚**：入口调用前先在 `sys.modules` 放一个占位 `Module`，防止入口内部回导同一 `.pil` 时重复执行；入口失败时撤掉仍指向占位的项，允许下次重试。
5. **入口返回值**：入口必须返回 `T_MODULE` 模块对象；否则抛 `ImportError("entry '<sym>' of library '<path>' did not return a module")` 并回滚占位。
6. **注册与元信息**：成功后将模块挂入 `sys.modules[name]`；若入口未设置 `__file__`，自动写入该 `.pil` 的绝对路径；带父包时把模块绑定到父包对应属性（与 `.pyl` 同等待遇）。
7. **缓存**：后续 `import` 命中 `sys.modules`，不再重复执行入口。

**`loadlib` 与 `import` 的区别：**

| 维度 | `loadlib(path, symbol)` | `import name`（`.pil`） |
|---|---|---|
| 路径查找 | 显式真实路径，不搜索 | 按模块搜索路径查找 `.pil` |
| 符号名 | 调用方显式给出 | 自动 `pyl_module_<name>`（`.`→`_`） |
| `"*"` 仅链接 | 支持，返回 `True`（不校验 ABI/符号） | 不适用 |
| 返回值 | 可调用入口包装；调用结果任意 | 模块对象（必须 `T_MODULE`） |
| 注册 `sys.modules` | 否 | 是 |
| 自动 `__file__` | 否 | 是（入口未设置时） |
| 失败回滚 | 无模块占位 | 回滚占位模块 |
| 重复执行入口 | 每次调用包装都会执行 | 命中缓存，只执行一次 |

### 2.3 插件入口与最小 C 源

入口签名（`pyl_cfun_t`）：

```c
pyl_value pyl_module_<name>(const pyl_ApiV1* api, pyl_vm* vm,
                            uint32_t args_base, int nargs,
                            pyl_kw* kw, void* user);
```

- `pyl_module_<name>`：模块入口；`name` 与 `loadlib` 的符号名一致（`import` 时按 §2.2 自动拼接）。
- `pyl_abi_version`：必须导出返回 `PYL_ABI_VERSION`（当前 v12）；缺失按 v1 拒绝。
- 入口通常调用 `api->new_module(vm, "name")` 创建模块，再用 `api->module_set` 挂函数/常量并返回；`new_module` 不会自动注册到 `sys.modules`（`import` 分支负责注册）。
- 参数/返回值遵循 C ABI 的 `pyl_value` 句柄规则；C++ 插件需 `extern "C"` 导出并在入口内捕获异常，异常不得穿越 ABI（详见[插件开发指南](../插件开发.md)）。

最小示例（`hello.c`）：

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

编译命令（也可用 [setuptools](setuptools.md)）：

```bash
# GNU（MinGW/Linux/macOS）
gcc -O2 -shared -fPIC -Isrc hello.c -o hello.pil
# MSVC（开发者命令提示符）
cl /LD /O2 /Isrc hello.c /Fe:hello.pil
```

> 仓库自带的 `examples/loadlib_demo/counter.c` 是早期示例，未导出 `pyl_abi_version`（加载器按 v1 处理）；在当前 ABI v12 宿主上它可以被编译成 `.pil`，但 `loadlib`/`import` 会以 `ABI version mismatch` 拒绝。编写新插件请务必导出 `pyl_abi_version`（或参考 `tests/ext/testext.c`）。

---

## 3. 使用示例

> 以下示例在仓库根目录运行；依赖 `build/testext.pil`、`build/Lib/_base64.pil` 等构建产物存在。测试用例输出与当前构建一致。

### 3.1 仅链接与调用已有插件入口

```python
# 仅验证动态库能否打开（不检查符号/ABI）
print(loadlib('build/Lib/_base64.pil', '*'))
# => True

# 取得模块入口并调用（返回模块对象）
entry = loadlib('build/Lib/_base64.pil', 'pyl_module__base64')
print(callable(entry))
# => True
m = entry()
print(m.__name__)
# => _base64
```

- `loadlib` 返回的是入口包装，调用 `entry()` 才执行插件模块初始化；`m` 是插件返回的模块对象。
- 此例仅验证链接/入口可用；不验证 `"*"` 的 ABI 检查（实际 `"*"` 跳过 ABI 检查）。

### 3.2 `testext` 插件能力演示

`tests/suite/276_loadlib.pyl` 使用 `build/testext.pil`（完整 C 插件，ABI v12），核心用法：

```python
f = loadlib("build/testext.pil", "pyl_module_testext")
m = f()
print(m.__name__)
# => testext
print(m.add(2, 3))
# => 5
print(m.add(2, 2.5))
# => 4
print(m.greet("PyOnLua"))
# => hello, PyOnLua!
print(m.sum_bytes(b"\x01\x02\x03\x0a"))
# => 16
print(m.make_list(5))
# => [0, 1, 2, 3, 4]
d = m.kwtag(name="key", val=42)
print(d, d["key"])
# => {'key': 42} 42
print(m.truthy([]), m.truthy([1]), m.truthy(0), m.truthy("x"))
# => False True False True
print(m.length("héllo"), m.length([1, 2, 3]))
# => 5 3

def double(v):
    return v * 2

print(m.call_fn(double, 21))
# => 42
try:
    m.raise_demo()
except RuntimeError as e:
    print("caught:", e)
# => caught: boom from plugin
```

插件对象（`T_PLUGIN`）与方法分发：

```python
c = m.make()
c.add(5)
c.add()
print(c.value)
# => 6
print(c)
# => <plugin object Counter>
try:
    c.x = 1
except AttributeError:
    print("readonly ok")
# => readonly ok
try:
    c.nope
except AttributeError:
    print("noattr ok")
# => noattr ok
```

- 插件函数的参数/关键字/返回值/异常由 `ext_trampoline` 统一桥接；`m.call_fn` 演示插件回调脚本函数、异常穿透回脚本；`m.raise_demo` 演示插件侧 `raise` 转为脚本 `RuntimeError`。
- `m.make()` 返回的 `Counter` 是插件对象：`getattr` 分发 `add`/`value`，未知名抛 `AttributeError`，赋值只读属性抛 `AttributeError`；`free` 钩子在 GC 回收时释放 C 侧 `Counter`。

### 3.3 错误路径

```python
for label, fn in (
    ("missing-file", lambda: loadlib("build/nonexistent.pil", "x")),
    ("missing-symbol", lambda: loadlib("build/testext.pil", "pyl_module_wrong")),
    ("arity", lambda: loadlib("build/testext.pil")),
    ("type", lambda: loadlib(1, "x")),
):
    try:
        fn()
        print(label, "ok")
    except Exception as e:
        print(label, type(e).__name__)
# => missing-file ImportError
# => missing-symbol ImportError
# => arity TypeError
# => type TypeError
```

ABI 不匹配示例（旧示例 `counter.pil` 未导出 `pyl_abi_version`）：

```python
try:
    loadlib("counter.pil", "pyl_module_counter")
except ImportError as e:
    print(e)
# => loadlib: ABI version mismatch in library 'counter.pil' (plugin 1, host 12, min 12)
```

- 缺失文件/符号/ABI 不匹配均为 `ImportError`；参数个数/类型为 `TypeError`。
- 符号缺失会先于 ABI 检查报告（因为实现先解析符号，再查 `pyl_abi_version`）。

### 3.4 `import` 加载 `.pil`

把 `hello.pil` 放到模块搜索路径（如脚本同目录、`PYLUAPATH`、`./lib` 等）后：

```python
import hello

print(hello.__name__)
# => hello
print(hello.hello())
# => hello
print(hello.__file__.endswith("hello.pil"))
# => True
```

- `import hello` 自动查找 `pyl_module_hello`，校验 ABI，调用入口并要求返回模块，然后注册到 `sys.modules`、写入 `__file__`。
- 对 `testext.pil` 同理：`import testext; testext.add(2, 3)` 返回 `5`。
- 入口若返回非模块对象，抛 `ImportError("entry '...' of library '...' did not return a module")`；入口内部抛异常会正常传播，且占位模块被回滚，之后可重试导入。

---

## 4. 构建与验证

### 4.1 构建与依赖

`loadlib` 本身是内建函数，编入宿主，无需额外产物；测试/示例依赖插件：

- `build/testext.pil`：由 `build.sh` / CMake 的 `testext` 目标从 `tests/ext/testext.c` 编译（C++ 工具链按当前 ABI 规范，或 `tests/ext/testext.c` 作为纯 C 插件源；入口 `pyl_module_testext` + `pyl_abi_version`）。
- `build/Lib/_base64.pil`：标准库原生核插件，含 `pyl_module__base64` 入口。
- 自己编写插件时可用 `gcc -shared -fPIC -Isrc` 或 [setuptools](setuptools.md) 编译为 `.pil`，确保导出 `pyl_abi_version`。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\276_loadlib.pyl
build\pylua.exe tests\suite\617_loadlib_serial_codegen_critical.pyl
build\pylua.exe tests\suite\795_audit_plugin_loops.pyl
```

当前 Windows 构建实跑均通过，输出与各自 `.out` 基线一致：

| 用例 | 覆盖点 |
|---|---|
| `276_loadlib.pyl` | `loadlib` 入口调用、值往返、kwargs、`truth/len/getitem/setitem/getattr/setattr`、`pcall` 回调、插件 `raise`、`T_PLUGIN` 对象分发/只读/free、`"*"` 仅链接、缺失文件/符号/参数错误 |
| `617_loadlib_serial_codegen_critical.pyl` | detached 插件方法跨 GC 保持 owner 存活（`_sqlite3`/`pyexpat` 插件方法）与编译异常冒烟 |
| `795_audit_plugin_loops.pyl` | ctypes 回调与 sqlite 批量绑定长循环临时句柄释放（插件/原生边界正确性冒烟） |

快速自检：

```python
print(loadlib("build/testext.pil", "*"))
m = loadlib("build/testext.pil", "pyl_module_testext")()
print(m.add(2, 3), m.greet("PyOnLua"))
```

当前构建输出：

```text
True
5 hello, PyOnLua!
```

---

## 5. 限制与注意事项

### 5.1 功能与语义限制

- **不是模块**：`loadlib` 是内建函数；`import loadlib` 抛 `ImportError`。它不是 `setuptools` 那类脚本模块。
- **`"*"` 不校验 ABI/符号**：`loadlib(path, "*")` 只打开动态库并返回 `True`，不解析入口符号、不检查 `pyl_abi_version`；不要把 `"*"` 当成插件兼容性校验。校验请用真实符号（`loadlib(path, "pyl_module_x")`）或 `import`。
- **ABI 必须匹配**：当前宿主 ABI v12，`pyl_abi_version` 缺失按 v1 拒绝；升级 ABI 后旧 `.pil` 必须重编；错误消息包含插件版本、宿主版本与最小版本。
- **不卸载动态库**：进程内库映射常驻；`vm_destroy` 只释放 VM 侧对象/包装/状态，不 `dlclose`/`FreeLibrary`。若宿主自身显式卸载 `pylua.dll` 等，必须先销毁所有 VM 且确保没有存活的插件函数/对象引用。
- **路径与搜索**：`loadlib` 只接受真实文件系统路径，不按 `sys.path`/`Lib` 搜索；`import` 才走模块搜索路径。路径不解析符号链接/`..`；不同别名路径可能产生多个加载器句柄（Windows 已做大小写/斜杠归一）。
- **错误诊断**：打开失败消息来自平台加载器（依赖缺失、位数/架构不匹配、路径编码等）；Windows 上路径编码按 UTF-8 转宽字符，非法 UTF-8 回退 ACP（兼容 argv 直传）。
- **模块初始化**：`loadlib` 每次调用返回新包装，入口每次调用都会执行；`import` 通过 `sys.modules` 缓存只执行一次，并用占位模块防止入口回导自身重入。

### 5.2 插件开发边界

- **受信原生代码**：`.pil` 与宿主同进程同权限，可执行任意 C/C++ 代码；不要加载不可信 `.pil`。
- **ABI/句柄纪律**：插件只能通过 `pyl_ApiV1` 槽与宿主交互；跨 API 分配点保存对象须 `handle_retain`/`handle_retain_slot`，临时句柄随返回失效；不要跨分配/GC 点缓存裸 `GCObject*`；`ext_trampoline` 负责保存/恢复插件帧上下文、深度/重入守卫与异常收口，但插件 C/C++ 代码仍须遵守[插件开发指南](../插件开发.md)的根/句柄/异常规则。
- **C++ 插件**：入口与 `pyl_abi_version` 必须 `extern "C"` 导出；C++ 异常不得穿越 `extern "C"` 入口（需在入口内捕获并转成 ABI 错误/返回值）；C++ 与宿主需同工具链/同 libstdc++（详见[插件开发指南](../插件开发.md) §1.3）。
- **对象生命周期**：`T_PLUGIN` 的 `free` 钩子由 GC 调用；插件函数通过 `new_function(..., user)` 传递的 `user` 指针生命周期由插件自管；带 `owner` 的方法会保持 owner 对象存活（用例 617）。
- **per-VM 状态**：`vm_state_get/set` 的节点随 `vm_destroy` 释放；不同 VM 不共享插件对象/状态；插件全局 C 状态如跨 VM 使用需自行同步。
- **线程**：入口在调用它的 VM 线程执行；跨线程不得传递 `Value`/`GCObject*`，使用 `serialize`/`thread_shared`；插件不得在宿主 C ABI 调用外持有裸宿主指针。
- **Windows 文件锁**：已加载的 `.pil` 在同一进程内不能被覆盖/重建（加载器写锁）；先构建、后加载，或在独立进程重建。

### 5.3 示例与工具链

- `examples/loadlib_demo/counter.c` 未导出 `pyl_abi_version`，在当前 ABI v12 下编译可成功但加载会被拒绝；`examples/loadlib_demo/demo.pyl` 依赖该旧插件，直接运行会失败。新示例请以 §2.3 的 `hello.c` 或 `tests/ext/testext.c` 为模板。
- 使用 [setuptools](setuptools.md) 构建时，`Extension` 只负责编译 `.pil`；插件 ABI 导出与入口符号仍需按本文 §2.3/§2.2 编写。

---

## 6. 相关文档

- [插件开发指南](../插件开发.md)：ABI v12、入口/版本符号、根/句柄、T_PLUGIN、异步/迭代槽与完整纪律
- [插件C++封装](../插件C++封装.md)：C++ 插件薄封装与 RAII 辅助
- [setuptools 模块](setuptools.md)：把 C 源编译成 `.pil` 的纯脚本构建工具
- [嵌入指南](../嵌入指南.md)：宿主嵌入、`pylua.dll` 与插件分发
- [标准库说明](../标准库说明.md)：内建函数与标准库分层
- 源码：`src/runtime/loadlib.cpp`、`src/core/dylib.cpp`、`src/host/pylua_ext.h`
- 示例/测试：`tests/ext/testext.c`、`tests/suite/276_loadlib.pyl`、`tests/suite/617_loadlib_serial_codegen_critical.pyl`、`tests/suite/795_audit_plugin_loops.pyl`
