# 插件 C++ 薄封装使用说明（`src/host/pylua_ext.hpp`）

`pylua_ext.hpp` 是 `.pil` 插件的**可选** C++ 辅助头：只包含公共 C ABI（`pylua_ext.h`），不依赖 `pyl.h`、不链接宿主符号。它把宿主内部常用的几件"迭代/收资源"工具做成对应物，避免插件作者手写迭代样板与临时缓冲释放。

- 纯头文件，C++11 起可用。**仓库内建插件**与宿主同源编译：`-std=c++20 -fexceptions -fno-rtti`，异常只允许在 `.pil` 内部展开、入口 `try/catch(...)` 收口；**外部插件**可继续 `-fno-exceptions -fno-rtti`（此时只能走非抛出的 pending/返回值路径）。
- 全部实现只走公共 ABI：`getiter`/`iternext`/`raise_value`/`temp_mark`/`temp_release`。
- **句柄本身即根**（`pyl_value` 是句柄）：帧内持有值不需要任何保活操作，本头件不提供根守卫；跨调用持久化用 `handle_retain_slot` / `handle_release`（§7）。
- **不接入宿主的异常清理链**——异常路径的纪律见 §5。

---

## 1. 编译与使用

```bash
# 内建插件：与内核同源 C++ 工具链（C ABI 不变）
g++ -std=c++20 -O2 -shared -fPIC -fexceptions -fno-rtti -Isrc mylib.cpp -o mylib.pil
# 外部/第三方插件可继续关闭异常（仅用 pending/返回值错误路径）
g++ -O2 -shared -fPIC -fno-exceptions -fno-rtti -Isrc mylib.cpp -o mylib.pil
```

```cpp
#include "host/pylua_ext.hpp"

extern "C" pyl_value pyl_module_mylib(const pyl_ApiV1* api, pyl_vm* vm,
                                      uint32_t args_base, int nargs, pyl_kw* kw,
                                      void* user) {
  (void)args_base; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "mylib");
  api->module_set(vm, m, "join", api->new_function(vm, f_join, nullptr));
  return m;
}
```

**注意**：入口符号与 `pyl_abi_version` 必须以 `extern "C"` 导出；否则 C++ 名字修饰会让宿主 `dlsym` 找不到符号。

参考实现：`tests/ext/testcxx.cpp`（门禁用例 587）。

---

## 2. IterGuard — 迭代协议

```cpp
pylua::IterGuard ig(api, vm, iterable);
if (!ig.ok()) api->raise_exception(vm, "builtins", "TypeError", "not iterable");
pyl_value v;
while (ig.next(&v)) {           // 触发脚本 __next__；迭代器与当前元素都是句柄（本身即根）
  // 使用 v
}                               // 迭代出错时 next 以 raise_value 重抛
```

基于 ABI v5 的 `getiter` / `iternext` 槽：

| 槽 | 语义 |
|---|---|
| `pyl_value getiter(vm, v, int* err)` | 成功返回迭代器；`*err=1` → 不可迭代（原异常被吞，返回 `PYL_NONE`） |
| `int iternext(vm, it, Value* out, int* err)` | `1` = 产出；`0` = 耗尽；`-1` = 出错（`*err=1`，`*out` 为异常对象） |

- 需要"不抛、按错误返回"时直接调槽（保护式）；需要迭代错误穿透到脚本时用 `IterGuard`（它调 `raise_value` 登记 pending 并返回）。
- 迭代器与当前元素是插件 C 局部的句柄（本身即根），调用帧内稳定；跨调用/结构体持有用 `handle_retain_slot`。`IterGuard::next` 每轮先 `temp_release` 回水位，避免长循环累积临时句柄；手写循环可参考 `tests/ext/testcxx.cpp` 的 `iter_scan`。

## 3. RawBufOwner — malloc 缓冲属主

```cpp
pylua::RawBufOwner owner((char*)malloc(n));
if (!owner.p) api->raise(vm, "out of memory");
memcpy(owner.p, src, n);
pyl_value s = api->new_str(vm, owner.p, n);   // 宿主复制
// 作用域退出自动 free
// 需要交出所有权（例如交给别的模块）：char* raw = owner.release();
// 字段语义与宿主一致：p 置空即不释放；不得 release 后再让 p 指向同一块
```

对应宿主 `RawBufOwner`（`{ char* p; ~ free(p); }`）。

## 4. CxxGuard — placement-new 对象析构守卫

```cpp
struct State { ~State() { /* 只释放 C 资源，禁触 VM/api */ } };

alignas(State) static unsigned char store[sizeof(State)];
State* st = new (store) State{};
pylua::CxxGuard<State> guard(st);   // 出作用域调用 st->~State()
// guard.release() 取消守卫并返回指针
```

对应宿主 `CxxGuard<T>` 的"析构对象"语义。适用于对象放在自有存储（栈数组/静态区/malloc 块）的场景；**不要**把它当作自动变量的第二次析构器（自动变量自身析构 + 守卫析构会重复调用）。

---

## 5. 长期纪律（必读）

1. **v9 起 `api->raise` / `raise_value` / `raise_exception` 不再抛**：只登记待抛异常并返回 `PYL_UNDEF`，异常由宿主边界在 C++ 侧重抛。因此 C 帧总是正常返回——调用点必须紧跟 `return`，编译器才能看见作用域出口（`free`/`~T()`/`handle_release` 照常执行）。
2. 助手函数打 pending 后返回哨兵时，调用方用 `api->pending(vm)` 早退（见 `插件开发.md` §2.2）；需要把一段原生代码的 OOM/脚本异常限制在落点内时仍可用 `api->pcall_native`。
3. 守卫不是宿主清理链的替代：它们只解决"正常作用域退出"的资源收口。
4. 插件编译建议 `-fno-exceptions -fno-rtti`（与宿主边界一致）。`-fno-exceptions` 下标准库容器 OOM 的行为是 abort，不是 `MemoryError`；本头件不用容器。
5. 插件对象 `self` 若要持脚本值，必须提供 `mark_slots`（或旧 `mark`）并在写入后 `api->barrier(v)`；守卫不替代 mark。

---

## 6. 与宿主内部工具的关系

| 本头件 | 宿主内部（`src/pyl.h`） | 差异 |
|---|---|---|
| `pylua::IterGuard` | `IterGuard` | 用 v5 `getiter/iternext` 槽；`ok()` 暴露"不可迭代" |
| `pylua::RawBufOwner` | `RawBufOwner` | 直接 `std::free`（无需 VM 分配器） |
| `pylua::CxxGuard<T>` | `CxxGuard<T>` | 只在作用域出口调析构；不注册宿主 longjmp 清理链 |

测试：`tests/suite/587_abi_v5_iter_cxx.pyl`、`tests/ext/testcxx.cpp`、`tests/ext/main.pyl` 的 `abi v5 iter gate`。

## 7. v8 句柄生命周期

```c
/* 帧内：临时句柄随函数返回自动作废，无需释放 */
pyl_value v = api->new_list(vm);

/* 存进结构体字段 / 跨调用保存：就地升级为持久句柄 */
struct MyState { pyl_value buf; } st;
st.buf = v;
if (api->handle_retain_slot(vm, &st.buf)) { /* 1 = 发生了升级 */ }

/* 比较 / 身份 / 内容复制（跨搬迁有效） */
if (api->handle_same(vm, a, b)) { ... }
uint64_t id = api->handle_identity(vm, v);
size_t need = api->str_copy(vm, s, nullptr, 0);   /* cap 不足返回所需长度 */

/* 清理钩子 / 显式释放（不得在 free 钩子里调 VM API，见 pyl_obj_hooks 契约） */
api->handle_release(vm, st.buf);
```

- 立即数（None/True/False/int48/double）不是句柄，`handle_*` 原样返回/忽略。
- 跨线程只允许立即数与已持久化的句柄；`aio_post` 的 payload 为脚本值时先 `handle_retain`。
- `roots_mark/push/release` 槽及其 C++ 根守卫（`PinGuard`/`RootScope`/`RootFrame`）均已删除；不要再为新代码设计根作用域。
