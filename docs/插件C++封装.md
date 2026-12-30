# 插件 C++ 薄封装使用说明（`src/host/pylua_ext.hpp`）

`pylua_ext.hpp` 是 `.pil` 插件的**可选** C++ 辅助头：只包含公共 C ABI（`pylua_ext.h`），不依赖 `pyl.h`、不链接宿主符号。它把插件常用的迭代、句柄生命周期、缓冲区/共享区零拷贝视图、阻塞卸载与异常收口封装为标准 C++20 RAII 工具。

其中**所有权工具**（`MallocPtr` / `PermHandle` / `new_object_protected` / `share_nothrow`，§3、§4、§8）是落实《编码规范》§1"非必要不得使用裸指针"的配套件：库句柄、缓冲、持久脚本句柄、插件对象的 `self` 一律由属主持有，所有权不再经裸指针流转；裸指针只保留给借用（可空观察、C ABI 回调出参、低层布局）。

- 纯头文件，C++11/C++20 可用。**仓库内建插件**与宿主同源编译：`-std=c++20 -fexceptions -fno-rtti`，异常只允许在 `.pil` 内部展开、入口通过 `pylua::ext_entry`（`try/catch(...)`）收口；**外部插件**可继续 `-fno-exceptions -fno-rtti`（此时只能走非抛出的 pending/返回值路径）。
- 全部实现只走公共 ABI：`getiter`/`iternext`/`raise_value`/`temp_mark`/`temp_release`/`handle_retain`/`handle_release`/`dict_next`/`buffer_info`/`shared_data`/`blocking_call`/`pcall_native`/`new_object`/`get_pending`/`clear_pending`。
- **句柄本身即根**（`pyl_value` 是句柄）：帧内持有值不需要任何保活操作；跨调用持久化用 `PermHandle`（或 `handle_retain_slot` / `handle_release`，§7）。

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

### 3.1 MallocPtr / realloc_owned — malloc 家族的唯一属主

```cpp
// 缓冲/字符串沿用 C 库分配器（malloc/calloc/realloc），只把"谁负责 free"换成属主析构
pylua::MallocPtr<char[]> out((char*)malloc(n + 1));            // 数组形态：带 operator[]
if (!out) { api->raise_exception(vm, "builtins", "MemoryError", "out of memory"); return PYL_UNDEF; }
memcpy(out.get(), src, n);          // 所有出口（含提前 return）自动 free，不再逐条路径手写

pylua::MallocPtr<int[]> lens((int*)calloc(cnt, sizeof(int))); // calloc 清零语义不变
if (!pylua::realloc_owned(out, ncap)) { /* 失败保留旧缓冲 */ } // realloc 换持：T 与 T[] 都适用
```

- `MallocPtr<T>` = `std::unique_ptr<T, FreeDeleter>`（`get/reset/release/operator[]`），可作结构体成员、可按值返回、可 `std::move` 移交。
- **只能装 malloc/calloc/realloc 出来的平凡类型**：删除器只调 `std::free`，不跑元素析构，也不是 `new[]` 的配对释放。元素带属主或析构的数组用 `std::unique_ptr<T[]>` + `new (std::nothrow) T[n]()`；带成员属主的单对象用 `std::unique_ptr<T>`。
- 与 `RawBufOwner` 的分工：后者是与宿主同形的"字段式"属主（`p` 可直接读写、置空即不释放），用于必须与宿主结构体逐字段兼容的场合；其余一律用 `MallocPtr`。

### 3.2 库句柄属主 — 带域删除器的 unique_ptr

第三方库的句柄（连接、结果、语句……）同样不由裸指针持有所有权，删除器调该库的释放函数：

```cpp
struct PgConnDel { void operator()(lpq_conn* c) const noexcept { g_pg.finish(c); } };
using PgConnPtr = std::unique_ptr<lpq_conn, PgConnDel>;

struct PgConn { PgConnPtr conn; /* 空 = 已 finish */ };
// 显式关闭：c->conn.reset();      —— 一次 reset 替代"调关闭函数 + 置空指针"两步，不会二次关闭
// 借用：g_pg.exec(c->conn.get(), cmd)
```

参考：`src/ext/redis/redis_internal.h`、`src/ext/mariadb/mariadb_internal.h`、`src/ext/psycopg/psycopg_internal.h`。

## 4. CxxGuard — placement-new 对象析构守卫

```cpp
struct State { ~State() { /* 只释放 C 资源，禁触 VM/api */ } };

alignas(State) static unsigned char store[sizeof(State)];
State* st = new (store) State{};
pylua::CxxGuard<State> guard(st);   // 出作用域调用 st->~State()
// guard.release() 取消守卫并返回指针
```

对应宿主 `CxxGuard<T>` 的"析构对象"语义。适用于对象放在自有存储（栈数组/静态区/malloc 块）的场景；**不要**把它当作自动变量的第二次析构器（自动变量自身析构 + 守卫析构会重复调用）。

## 4.1 new_object_protected / share_nothrow — 建插件对象并移交 self

```cpp
std::unique_ptr<MyObj> o(new (std::nothrow) MyObj());   // 属主持有 self；成员句柄/缓冲随成员属主释放
if (!o) { /* MemoryError; return PYL_UNDEF */ }
pyl_value box = PYL_NONE;
if (pylua::new_object_protected(api, vm, &MY_HOOKS, o, &box))
  return PYL_UNDEF;        // 失败：pending 已登记，o 仍持有 self，随作用域析构（GC 不会再调 hooks->free）
return box;                // 成功：所有权已移交宿主，GC 回收对象时调 hooks->free(self)
```

- 建盒（`api->new_object`）内部含类型懒建与分配，可能失败。封装把建盒放进 `pcall_native` 落点，并按**两种失败形态**都返回非 0：落点内抛出的 C++ 异常；宿主自己把 OOM 转成 pending 后返回 `PYL_UNDEF`（落点见到 pending 同样报失败）。因此插件不再需要 `on_fail` 回调，也不再需要为"建盒失败时谁来释放 self"手写清理链——`hooks->free` 只需 `delete static_cast<MyObj*>(self)`。
- "失败"时宿主保证对象从未交付，不会在 GC 时回调 `hooks->free`；`self` 的释放完全由属主负责。
- Owner 是任一实现 `get()` / `release()` 的唯一属主（`std::unique_ptr`、`MallocPtr`）。
- 多个插件对象共享同一份原生状态时（连接与游标），由**外层**对象各持 `std::shared_ptr<State>`，`new_object_protected` 移交的仍是外层：

```cpp
std::shared_ptr<State> st = pylua::share_nothrow(new (std::nothrow) State());  // 控制块 OOM → 空属主并释放 obj
if (!st) { /* MemoryError */ }
```

`share_nothrow` 供"pending + 返回哨兵"错误协议、不捕获 `bad_alloc` 的插件使用；`std::make_shared` 在 OOM 时会抛。

---

## 5. 长期纪律（必读）

1. **v9 起 `api->raise` / `raise_value` / `raise_exception` 不再抛**：只登记待抛异常并返回 `PYL_UNDEF`，异常由宿主边界在 C++ 侧重抛。因此 C 帧总是正常返回——调用点必须紧跟 `return`，编译器才能看见作用域出口（`free`/`~T()`/`handle_release` 照常执行）。
2. 助手函数打 pending 后返回哨兵时，调用方用 `api->pending(vm)` 早退（见 `插件开发.md` §2.2）；需要把一段原生代码的 OOM/脚本异常限制在落点内时仍可用 `api->pcall_native`。
3. 守卫仅负责作用域退出时的确定性资源释放；需要捕获 C++ 异常并转为 ABI pending 时，入口统一使用 `pylua::ext_entry(api, vm, [&]() { ... })`。
4. 仓库内建插件统一按 `-std=c++20 -fexceptions -fno-rtti` 编译，所有 `extern "C"` 导出入口必须以 `try/catch(...)`（或 `pylua::ext_entry`）兜底，严禁 C++ 异常穿透 C ABI 边界或进入无 EH 表的第三方 C 回调。
5. 自 v8 起插件侧全部 `pyl_value` 均是句柄，由句柄表统一保活，宿主不再调用 `mark` / `mark_slots`；跨调用保存脚本值必须用 `PermHandle`（`handle_retain`/`handle_release`）或 `handle_retain_slot`。
6. **所有权不得用裸指针表达**（《编码规范》§1）：库句柄、缓冲、`self` 由属主持有（§3、§4），所有权移交只经 `reset/release/std::move` 等属主接口；非拥有形参优先用引用（`T&`）或 `const T*`（可空观察）。原来"手工关闭 + 置空指针"的两步必须并成一次 `reset()`，漏掉任何一处都会双重释放。

---

## 6. 与宿主内部工具的关系

| 本头件 | 宿主内部（`src/pyl.h`） | 差异 |
|---|---|---|
| `pylua::IterGuard` | `IterGuard` | 用 v5 `getiter/iternext` 槽；`ok()` 暴露"不可迭代" |
| `pylua::RawBufOwner` | `RawBufOwner` | 直接 `std::free`（无需 VM 分配器） |
| `pylua::MallocPtr` / `realloc_owned` | — | malloc 家族唯一属主；只装平凡类型（删除器不跑元素析构） |
| `pylua::new_object_protected` | 宿主建盒处的 `pcall_native` 落点 + `on_fail` 清理链 | 失败时属主保留 `self`，不需要清理回调 |
| `pylua::CxxGuard<T>` | `CxxGuard<T>` | 只在作用域出口调析构 |
| `pylua::TempScope` / `PermHandle` / `DictCursor` | `RootScope` / `Handle` | 帧内临时句柄水位、持久句柄 RAII、零分配字典步进遍历 |
| `pylua::BufferView` / `SharedView` / `blocking_call` / `ext_entry` / `take_pending` | — | ABI v13 零拷贝视图、Worker 线程阻塞卸载、`extern "C"` 异常兜底与 pending 取出 |

测试：`tests/suite/587_abi_v5_iter_cxx.pyl`、`tests/ext/testcxx.cpp`、`tests/ext/main.pyl` 的 `abi v5 iter gate`；`new_object_protected` 的注入失败路径在 `tests/test_all.cpp` 的 `new_object_protected_fail`；ABI v13 RAII 助手回归在 `tests/test_all.cpp` 的 `abi_v13_ext_hpp`。

## 8. ABI v13 新增 RAII 助手

- **`TempScope(api, vm)`**：帧内 `temp_mark` / `temp_release` 守卫，支持 `reset()` 逐轮释放与 `dismiss()` 取消释放。
- **`PermHandle`**：仅移动持久句柄所有权（`PermHandle::retain` / `adopt` / `clone` / `release` / `reset`），析构自动 `handle_release`。
- **`DictCursor(api, vm, dict)`**：封装 `dict_next`，每轮 `next(&k, &v)` 自动截回临时句柄水位，零迭代器分配。
- **`BufferView(api, vm, obj)` / `SharedView(api, vm, obj)`**：分别封装 `buffer_info` 与 `shared_data`，提供 `ok()` / `writable()` / `bytes()` / `mutable_bytes()` / `len()`。
- **`blocking_call(api, vm, fn, &err)`**：支持 C++ lambda 的 `api->blocking_call` 封装（`fn` 在 `FiberWorkerPool` 后台线程执行，严禁触碰 `vm`/`api`；GreenThread 内调用会挂起当前 Fiber，worker 完成经 `FiberEvent(WAKE)`/`ExternalEventQueue` 唤醒）。
- **`fiber_event_wait(api, vm, fd, mask, timeout_s, &err)`**：封装 `api->fiber_event_wait`（ABI v13 同版本表尾追加槽）；GreenThread 内协作等待 fd 就绪，返回 `>0` 就绪位 / `0` 超时 / `-1`（`*err=PYL_FIBER_WAIT_ERR_*`）。
- **`ext_entry(api, vm, fn)` / `take_pending(api, vm)`**：`ext_entry` 在 `extern "C"` 入口捕获 `std::bad_alloc`/`std::exception`/`...` 并转为 pending；`take_pending` 原子取出并清除当前 pending 异常。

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
