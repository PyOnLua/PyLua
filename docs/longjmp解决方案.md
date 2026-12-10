这类问题之所以反复出现，不是因为某个函数漏写了一行代码，而是由**两个底层设计在结构上的天然冲突**决定的：

1. **栈上侵入式链表 × 非局部跳转（`longjmp`）**：`LocalPin`/`PinNode`、`JmpCleanup`、`StrBuf` 把链表节点本体直接放在 C++ 调用栈帧上。一旦 `longjmp` 发生，被跳过的栈帧在逻辑上立刻死亡；**任何在 `longjmp` 之后执行的函数调用**（如 `pyl_land_recover`）都会复用那片栈内存。只要清理逻辑在跳后才去读/写这些死节点，就必然触发 Stack UAR 甚至覆写活栈帧。
2. **手工模拟栈展开 × C++ RAII**：在 `-fno-exceptions` 下用 `setjmp/longjmp` + `CxxGuard` + `volatile` 水位线替代异常机制，本质上是在**用人工纪律手写一套 C++ 栈展开器**。本次审计中 `codegen.cpp` 12 处漏加 `CxxGuard`、`expat_core.c` `malloc` 泄漏、`mariadb` `in_fetch` 计数被跳过、`pylua_api.h` 按值传参漏析构，全都是同一根源的副产品。

要从根本上杜绝，可以按**由近及远、由数据结构到架构**四个层面来解决：

---

### 一、数据结构层：彻底消灭“栈上侵入式链表”（最小改动、立竿见影）

**核心原则**：绝不把任何跨帧维护的节点（`prev`/`next`）放在 C 栈上，也不在 `longjmp` 落点解引用任何被跳过的栈内存。

#### 方案 A：VM 自管分块句柄池（Chunked Handle Arena，类似 V8 `HandleScope` / `Local<T>`）
PyOnLua 已有 `co->roots`（`PinGuard`），当初另起炉灶做 `LocalPin` 主要是为了“GC 搬迁后自动更新局部变量，免去每次 `p.get()`”。其实不需要把 `Value` 放 C 栈上再挂 `&local`：
- 在 VM 侧维护一个**定长分块数组**（例如每块 256 个 `Value` 的 `Chunk` 链表，扩容只追加新块，**永不 `realloc` 搬移旧块**）。
- C++ 局部变量不再存 `Value` 本体，而是持有一个轻量的 **`Handle<T>`（内部就是一个永不失效的 `Value* slot`）**，通过 `h->field` 或 `h.get()` 直接解引用读取。
- **彻底根治的原因**：
  1. `longjmp` 落点只需要**一条整数/游标赋值**（`vm.handle_top = saved_top`），**O(1) 且零解引用**，永远不会触碰已退栈的 C 栈帧。
  2. GC 搬迁时只扫描分块数组原地写回 `Value`，`Handle<T>` 永远指向最新对象，同时消灭“C 栈值与根表不同步”的问题。
  3. 甚至完全消灭了“VM 持有指向 C 栈的裸指针”这个危险概念（哪怕正常路径忘了析构，也不会把悬垂栈地址留给 GC）。

#### 方案 B（过渡折中）：外部线性栈存 `Value**`
如果短期内想保留 `LocalPin(vm, val)` 的 API 形态，把侵入式双向链表 `PinNode` 改为 VM 堆上的动态数组 `Value** local_pins`。落点只需 `vm.local_pin_n = mark;`（同样零解引用死栈帧）。但它仍保留了“指向 C 栈的指针”这一隐患，不如方案 A 彻底。

---

### 二、异常机制层：彻底淘汰 `setjmp/longjmp`（根治所有 RAII 泄漏与水位线失步）

只要内核还用 `setjmp/longjmp`，`CxxGuard` 漏挂、C 资源泄漏、状态计数器（如 `in_fetch`、`mon->in_cb_mask`）回滚遗漏就会持续复发。根本解法有两条路线：

#### 路线 1：错误码 / `Result<T>` 显式传播（CPython / V8 / QuickJS / SpiderMonkey 路线）
- 废除 `setjmp/longjmp`，抛错改为设置 `vm.err` 并返回哨兵值（如 `VAL_ERR`、`nullptr`、`false`），沿 C++ 调用栈逐层 `return`。
- **根本优势**：
  - 100% 走标准函数返回路径，**所有栈上 RAII 对象（`std::vector`、`std::string`、`HandleScope`、文件/锁/计数器守卫）由编译器自动析构**，`CxxGuard`、`JmpCleanup`、`volatile` 水位线全部可以删除。
  - 保持 `-fno-exceptions -fno-rtti`，与 C 扩展 ABI 天然一致。
  - 配合 `[[nodiscard]]` + 强类型 `Result<T>`（例如 `Maybe<Value>`），**漏检查错误直接编译报错**，把运行时内存破坏前移为编译期错误。
- **代价**：存量函数签名改造面较大；热路径增加 `if (UNLIKELY(err))` 分支（现代 CPU 分支预测下通常开销 < 1–2%）。

#### 路线 2：启用表驱动 C++ 异常（仅作内部控制流载体）
- 去掉 `-fno-exceptions`，仅用极轻量的 `struct PylThrown {};` 替代 `longjmp`（实际异常对象仍放在 `vm.err`），`try/catch (PylThrown)` 替代 `setjmp`。
- **根本优势**：改造量远小于路线 1（无需改所有函数返回值），正常无异常路径零运行开销（Itanium ABI / Win64 SEH 均为表驱动），且由编译器原生保证 100% 栈展开与 RAII 析构。
- **代价**：二进制体积增加约 5–15%；C 扩展边界（`src/ext/*.c`）仍须在入口处 `catch` 转为 C 错误码，不能让异常穿越纯 C 栈帧。

---

### 三、类型系统层：把“搬迁 GC 裸指针约束”从人工纪律升级为编译期检查

本次审计里另一大半 Critical/High Bug（`object.cpp`、`vm.cpp`、`methods.cpp`、`array_mod.cpp`、`stdlib.cpp` 等跨 `__index__`/`__eq__` 持有裸 `Instance*`/`Dict*`/`MemView*`），靠 `trav_check.py` 这类正则脚本总有漏网之鱼（比如 `type_find_attr` 隐藏的 `generic` 字典重入、`v_as_int64` 隐藏的 `__index__` 重入）。

成熟引擎（SpiderMonkey / V8）的根本解法是**用 C++ 类型系统强制隔离“可触发 GC 的路径”与“裸指针”**：
1. **API 签名强制收 `Handle<T>`**：凡是可能触发 GC 或重入脚本的函数（如 `dict_get_str`、`type_find_attr`、`pyl_call`），参数类型一律要求 `Handle<Dict>` / `Handle<Instance>`，**禁止接收裸 `Dict*` / `Instance*`**。这样开发者根本无法把一个未挂根的裸指针传进去，也避免了调用后继续误用旧裸指针。
2. **引入 `NoGCGuard` 令牌（类似 SpiderMonkey `JS::AutoCheckCannotGC`）**：只有显式持有 `const NoGCGuard&` 的纯只读/快路径函数才允许解包成裸 `T*`，且任何可能触发安全点的函数在 `DEBUG/APICHECK` 下断言 `vm.no_gc_depth == 0`。一旦有人在持裸指针区间内调了 `v_as_int64` 或 `dict_get_str`，运行期立刻精确抓现行。

---

### 四、内存管理架构层：保守 C 栈 Pinning + Immix（降维打击搬迁悬垂）

如果愿意在未来版本重构年轻代内存模型，还有一个在学术界和工业界（如 **Immix / Mostly-Copying GC / Boehm-Bartlett**）被反复验证的架构级解法：
- **核心思路**：把“C++ 栈上对象不允许搬迁”交给 GC 自己保证，而不是靠程序员到处写 `LocalPin`。
  - 发生 Minor GC 时，除扫描精确根表外，**保守扫描当前 C 栈区间**；凡是值落在 nursery 有效对象地址范围内的栈字，直接将其对应的 nursery 对象标记为 **Pinned（本轮不搬迁）**，其余 99%+ 未被 C 栈直接指到的对象照常复制搬迁。
- **根本收益**：即便某个 C++ 函数忘了 `LocalPin`，裸指针所指的对象本轮也不会移动，**从架构上把“漏钉导致搬迁 UAF”彻底降级为“零破坏（仅极少数对象延迟一轮回收）”**。
- **架构代价**：纯 Semispace 要求整块 from-space 全部清空回收，无法容忍原地 Pin 的对象；因此年轻代需要从 Semispace 演进为 **分块式分配器（如 Immix Block/Line）**——含 Pinned 对象的 Block 本轮不回收，其余空 Line 继续用于 bump-pointer 分配。

---

### 总结建议（按投入产出比排序）

| 阶段                 | 建议方案                                                     | 根除的问题类别                                               |
| -------------------- | ------------------------------------------------------------ | ------------------------------------------------------------ |
| **短期（最优先）**   | 用 **Chunked Handle Arena + 整数水位线** 替换栈上侵入式 `LocalPin`/`PinNode` | 100% 根除 `longjmp` 后 `LocalPin` 栈帧破坏与悬垂栈节点       |
| **中期（治本）**     | 淘汰 `setjmp/longjmp`：偏向 C 风格/极致体积选 **`Result<T>` 错误码 + `[[nodiscard]]`**；偏向低改造成本选 **内部轻量 C++ 异常 `PylThrown`** | 100% 根除 `CxxGuard` 漏挂、RAII 泄漏、`volatile` 陷阱与状态计数器回滚遗漏 |
| **中长期（防再发）** | 推行 **`Handle<T>` 参数契约 + `NoGCGuard` 断言**，或将年轻代从 Semispace 升级为 **Immix + 保守 C 栈 Pinning** | 根除跨重入点裸指针搬迁 UAF                                   |



### 五、解决方案一 双向边界封装

核心做法是行业里 C++/C 边界的标准模式——**“双向边界封装（Boundary Translation）”**（CPython C-API、Node-API/N-API 都是同一套路）：**C++ 异常只在 C++ 栈帧内飞，进 C 前全部接住转成错误码，出 C 后在 C++ 跳板里重新抛出。**

结合 PyOnLua 当前的 [pylua_ext.h](file:///d:/RSocket/PyOnLua/src/host/pylua_ext.h) 和 `src/runtime/loadlib.cpp` 的调用链，具体拆成**两道防线**来做：

---

### 调用栈全景

```text
[C++ VM 内核 (vm.cpp)]
    │  (可安全 throw/catch PylThrown)
    ▼
[C++ 插件跳板 (loadlib.cpp: ext_trampoline)]  ◀── 边界 B：C 返回后若 err_pending，在此重新 throw
    │  普通 C 函数调用 / 普通 return
    ▼
[纯 C 扩展 (src/ext/*.c: f_parse / f_connect)] ◀── 纯 C 栈帧，绝无异常穿越，遇错正常 cleanup + return
    │  调用 api->new_str / api->raise / api->pcall
    ▼
[C++ API 桥接 (loadlib.cpp: x_new_str 等)]    ◀── 边界 A：try/catch 吞掉所有 C++ 异常，转成 C 错误码返回
    │
    ▼
[C++ VM 内部原语 (pyl_str_new / pyl_throw)]
```

---

### 具体怎么做（两道边界的代码形态）

#### 1. 边界 A：所有 `pyl_ApiV1` 的 C++ 桥接函数（`x_*`）入口 `try/catch` 转错误码
在 `loadlib.cpp` 里，每一个暴露给 C 插件的 `extern "C"` 函数都用统一的 `try/catch` 包装（可以写成一个小模板/宏），**保证任何 C++ 异常绝对不会逃出 `x_*`**：

```cpp
// loadlib.cpp（C++ 侧）
template <typename Fn, typename ErrRet>
static auto ext_api_guard(VM& vm, Fn&& fn, ErrRet err_ret) noexcept {
  try {
    return fn();
  } catch (const PylThrown&) {
    // vm.err 与 vm.err_pending 已经由 pyl_throw 设好，不继续向外抛
    return err_ret;
  } catch (...) {
    // 防御性兜底（例如 std::bad_alloc）
    vm.err = vm.oom_exc;
    vm.err_pending = 1;
    return err_ret;
  }
}

// 示例 1：构造类 API（失败返回哨兵 PYL_UNDEF）
static pyl_value x_new_str(pyl_vm* pvm, const char* s, size_t n) {
  VM& vm = *to_vm(pvm);
  return ext_api_guard(vm, [&]() -> pyl_value {
    return vm_to_handle(vm, v_ptrv(pyl_str_new(vm, s, (uint32_t)n, false)));
  }, PYL_UNDEF);
}

// 示例 2：写入类 API（失败返回 -1）
static int x_list_push(pyl_vm* pvm, pyl_value lv, pyl_value item) {
  VM& vm = *to_vm(pvm);
  return ext_api_guard(vm, [&]() -> int {
    list_push(vm, ...);
    return 0;
  }, -1);
}

// 示例 3：主动抛错 API —— 去掉 noreturn，改为“登记异常 + 返回哨兵”
static pyl_value x_raise(pyl_vm* pvm, const char* fmt, ...) {
  VM& vm = *to_vm(pvm);
  // 构造异常对象写入 vm.err 并置 vm.err_pending = 1，然后正常返回！
  ext_api_guard(vm, [&]() -> int {
    pyl_set_error_v(vm, EXC_RUNTIME, fmt, ap);  // 只设 vm.err，不 throw
    return 0;
  }, 0);
  return PYL_UNDEF;
}
```

> **为什么 `api->raise` 必须去掉 `noreturn`？**
> 只要 `api->raise` 还试图直接“跳走”（无论是 `longjmp` 还是 `throw`），它就必然要穿越纯 C 栈帧。把它改成和 CPython 的 `PyErr_SetString(...)` 一样——**只挂起异常状态并正常返回**，C 函数就能沿正常 `return` 路径清理自己的 `malloc`/锁/FD。

#### 2. 纯 C 插件侧（`src/ext/*.c`）：标准 C 错误传播与本地清理
C 插件代码里完全没有异常和跳转，遇到 `PYL_UNDEF` 或 `< 0` 就直接清理本地资源并 `return PYL_UNDEF`（就像本次审计发现的 `expat_core.c` 泄漏问题，在这种模型下天然消失）：

```c
// src/ext/expat/expat_core.c（纯 C 侧）
static pyl_value f_parse(const pyl_ApiV1* api, pyl_vm* vm, ...) {
  char* copy = (char*)malloc(len);
  if (!copy) return api->raise(vm, "pyexpat: out of memory");

  if (apply_handlers(po->p, c) < 0) {   // 内部 new_str 若 OOM 返回 PYL_UNDEF → 返回 -1
    c->handlers = PYL_NONE;
    free(copy);                          // 正常路径清理，绝不泄漏、绝不留悬空句柄！
    return PYL_UNDEF;
  }
  ...
  free(copy);
  return result;
}
```

#### 3. 边界 B：C++ 调用 C 插件的跳板函数（`ext_trampoline` / `ext_hook_*`）检查并重抛
当纯 C 插件函数正常 `return` 回到 C++ 侧的 `loadlib.cpp` 后，所有纯 C 栈帧都已经安全出栈了；此时 C++ 跳板检查 `vm.err_pending`，如果有挂起异常，就在 **纯 C++ 栈帧里** `throw PylThrown{}`：

```cpp
// loadlib.cpp（C++ 侧）
static Value ext_trampoline(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  // ... 保存/设置 ext 上下文、临时句柄水位 ...
  pyl_value ret = cfn(&g_api, to_pvm(vm), args_base, nargs, (pyl_kw*)kw, user);

  // 先做完跳板自己的恢复（或在 RAII Guard 析构中自动完成）
  if (vm.err_pending) {
    throw PylThrown{};  // 此时已完全脱离 .c 栈帧，安全进入 C++ 栈展开！
  }
  return handle_to_vm(vm, ret);
}
```

对于 `pyl_obj_hooks` 里的 `getattr`/`setattr`/`getitem`/`next`/`call` 等钩子调用点，做法完全一致：钩子返回后在 C++ 侧检查 `if (vm.err_pending) throw PylThrown{};`。

---

### 这样做带来的额外收益与注意点

1. **为什么不能依赖给 `.c` 加 `-fexceptions` 让异常直接穿透？**
   - 即使给 `.c` 加了 `-fexceptions`（或依赖 Win64 SEH），纯 C 语言本身没有析构函数，异常穿越 `.c` 栈帧时依然会**直接跳过 `free(copy)`、`sqlite3_finalize()`、`conn->in_fetch--`**（和 `longjmp` 一样泄漏/死锁）。
   - 而且第三方用户用普通 C 编译器编 `.pil` 插件时可能根本没开 `-fexceptions`，一旦穿透就会直接触发 `std::terminate()` 进程崩溃。
2. **`pcall` / `pcall_native` 的简化**：
   - `api->pcall` 依然保留（用于 C 插件主动调用并**捕获** Python 回调抛出的异常，把 `vm.err` 取出交给插件并清除 `vm.err_pending`）。
   - 而现在 `expat_core.c`、`mariadb`、`psycopg` 里为了防 `longjmp` 跳过 `free()` 而到处套的 `api->pcall_native` 样板代码，在改用错误码返回后几乎**全部不再需要**。
3. **ABI 兼容性**：
   - 把 `api->raise` 从 `noreturn` 改为返回 `PYL_UNDEF`、以及让 `new_*` 失败返回 `PYL_UNDEF` 属于 ABI 语义变更，正好可以配合 `PYL_ABI_VERSION` 升版（例如 v9）一次性切齐，而且 `src/ext/` 下的 10 个内置插件都在本仓内，可控性很高。



### 六、解决方案二 分层共存

**可以共存，而且“分层共存”反而是 Python 类动态语言 VM 最务实、综合收益最高的架构**——前提是**按边界划清职责**，不能在同一个函数里“既返回错误码又悄悄抛异常”。

---

### 一、为什么“分层共存”反而是最优解？

两种机制在性能特征上正好互补：

| 机制                           | 正常路径开销                 | 真正失败/抛错时的开销                                        | 代码侵入性                 |
| ------------------------------ | ---------------------------- | ------------------------------------------------------------ | -------------------------- |
| **C++ 表驱动异常 `PylThrown`** | **零开销**（无分支）         | **很重**（微秒级，查 `.eh_frame`/SEH 表，多线程下还可能争抢 unwind 锁） | 极低（不用改中间函数签名） |
| **`Result<T>` / 哨兵错误码**   | 极低（一次 `UNLIKELY` 分支） | **极轻**（一次普通 `return`，纳秒级）                        | 较高（调用链逐层传播）     |

Python 语义里有一类非常特殊的“高频控制流失败”，比如 `StopIteration`、属性探测失败（`hasattr`/`getattr` fallback）、字典未命中、`__index__` 试探等。如果全用 C++ `throw`，遇到高频抛错性能会明显劣化；而如果全用 `Result<T>`，OOM 和深层运行时错误会把全仓每个函数都写满 `if (err) return;`。

因此，**共存分工非常自然**：
1. **`Result<T>` / 哨兵值（`VAL_UNDEF` / `VAL_ERR` / `bool`）负责**：
   - **纯 C 扩展与 ABI 边界**（`src/ext/*.c` ↔ `loadlib.cpp`，防止异常穿透 C 帧）；
   - **高频可预期失败路径**（`pyl_trygetattr`、`pyl_trygetitem`、迭代器耗尽 `StopIteration`、数值/解析试探等）；
   - **性能最敏感的底层原语**。
2. **内部轻量 C++ 异常 `PylThrown` 负责**：
   - **低频/深层错误**（OOM、`TypeError`/`ValueError`、用户主动 `raise`、编译器语法错误），让调用栈自动展开并触发所有 C++ RAII 析构，彻底淘汰 `setjmp/longjmp` 与 `CxxGuard`。

> 其实 PyOnLua 现有的 `pyl_trygetitem` / `pyl_trygetattr`（返回 `VAL_UNDEF`）搭配 `pyl_throw` 就已经是这种分层思想，只是把底层 `longjmp` 升级成了 `throw PylThrown{}`。

---

### 二、共存时的 3 条铁律（守住就不会乱）

只要守住以下三条规则，两者转换成本极低，不会互相打架：

#### 1. 异常载荷“单一事实源”
无论走 `Result<T>` 还是 `throw PylThrown{}`，**真正的异常对象永远只存一份在 `vm.err` / `vm.err_pending`**。两者互转只需要一行：
- **错误码 → 异常**（在 VM 分发层或高层函数里）：
  ```cpp
  #define PYL_TRY_THROW(expr) do { if (UNLIKELY(!(expr))) throw PylThrown{}; } while (0)
  ```
- **异常 → 错误码**（在 C 边界或 `noexcept` 模块入口）：
  ```cpp
  try { return fn(); } catch (const PylThrown&) { return Err(); }
  ```

#### 2. 禁止“二义性函数”（签名即契约）
- 返回 `Result<T>` / `[[nodiscard]]` 的函数，**要么标 `noexcept`（绝不抛 `PylThrown`）**，要么明确区分“业务未命中（`Optional`/`VAL_UNDEF`）”与“异常（`PylThrown`）”。
- **绝对禁止**一个函数在 A 分支返回 `false` 设 `vm.err`、在 B 分支又 `throw PylThrown{}`——调用方一旦以为返回值已经涵盖了所有错误，就会漏掉异常处理。

#### 3. `pylua_core` 内所有 `.cpp` 必须统一开启异常编译
- 不能一部分 `.cpp` 开 `-fno-exceptions`、另一部分开 `-fexceptions`（只要 `PylThrown` 穿越了一个 `-fno-exceptions` 的 C++ 栈帧，就会直接 `std::terminate()`）。
- 正确配置是：`pylua_core`（所有 C++ TU）统一启用异常（仅关闭 RTTI 仍可保留 `-fno-rtti`）；而 `src/ext/*.c` 纯 C 插件在边界 A/B 挡住异常后，继续保持纯 C 无异常编译。

---

### 三、还可以直接作为“渐进迁移路线”

如果你未来甚至不确定最终要不要彻底回到 `-fno-exceptions`，这种共存架构还给了你一条**零风险的渐进路径**：
1. **第一步（最快止血）**：`pylua_core` 启用异常，把 `pyl_throw` / `setjmp` 替换为 `PylThrown` / `try-catch`，立刻淘汰 `setjmp/longjmp` 和 `CxxGuard`；同时在 `loadlib.cpp` 边界转成错误码保护 `src/ext/*.c`。
2. **第二步（性能与接口打磨）**：把高频失败路径（`StopIteration`、试探性查表等）收敛为 `Result<T>` / 哨兵值。
3. **第三步（保留选择权）**：如果对体积和性能满意，就停在这个分层共存态（业界很多 C++ 引擎的终态）；如果未来确实需要极端裁剪回到 `-fno-exceptions`，再按模块把剩余 `throw` 逐步替换为 `Result<T>`，全程不破坏主干可用性。

### 七、`Root<T>` 与 `Handle<T>`、`NoGCGuard` 令牌

这套机制在工业界最成熟的实现是 **SpiderMonkey（Firefox）的 `JS::Handle<T>` + `JS::AutoCheckCannotGC`** 和 **V8 的 `Handle<T>` + `DisallowGarbageCollection`**。

它的核心思想只有一句话：**既然人眼和正则脚本永远记不住“哪个函数内部会藏着一次 `__index__`/`__eq__`/GC”，那就把“能否触发 GC”变成 C++ 类型系统里的显式契约，让违规代码要么编不过，要么在测试期 100% 必现崩溃（而不是等 nursery 恰好满时才随机 UAF）。**

下面结合 PyOnLua 的代码拆解这套机制怎么运作。

---

### 一、先看病根：为什么裸指针必然出事？

回顾本次审计里反复出现的同一种 Bug（如 [object.cpp:4442](file:///d:/RSocket/PyOnLua/src/core/object.cpp#L4442-L4456) 的 `pyl_inst_setattr_generic`、[methods.cpp:1896](file:///d:/RSocket/PyOnLua/src/runtime/methods.cpp#L1896-L1929) 的 `m_mv_cast`、[zlib_mod.cpp:200](file:///d:/RSocket/PyOnLua/src/runtime/zlib_mod.cpp#L200-L201) 的 `zn_compress`）：

```cpp
// 典型事故现场：
void foo(VM& vm, Instance* in, Dict* kw) {
  // 1. 看起来只是“读个整数”或“查个属性”
  int64_t n = 0;
  v_as_int64(vm, arg, &n);          // 隐藏地雷：arg 可能是带 __index__ 的对象 → 触发搬迁 GC！
  // 2. 此时 in 和 kw 已经指向死掉的 from-space，但编译器完全不知道！
  dict_get_str(vm, kw, ...);        // UAF！
  in->slots[0] = ...;               // UAF！
}
```

根源在于：**裸指针 `Instance*` / `Dict*` 在 C++ 类型系统里没有任何“生命周期受 GC 约束”的信息**，编译器会默认它们在整个函数期间都合法。

---

### 二、第一道防线：`Root<T>` 与 `Handle<T>`（编译期隔离跨 GC 引用）

把“可以安全跨越 GC 的对象引用”做成独立类型，与裸指针彻底隔离：

1. **`Root<T>`（占槽的根）**：
   - 在 VM 的 Chunked Handle Arena（上文提到的分块数组）里申请一个**永不移动的 `Value` 槽位**，析构时退回游标。
   - GC 搬迁时原地更新槽位里的 `Value`。
2. **`Handle<T>`（只读句柄，8 字节按值传递）**：
   - 内部只是一个指向 Arena 槽位的 `const Value* slot_`。
   - **关键限制**：`Handle<T>` **只能**从 `Root<T>`（或另一个 `Handle<T>`）隐式构造，**禁止从裸指针 `T*` 隐式构造**！

```cpp
template <typename T>
class Handle {
  const Value* slot_;  // 指向 Handle Arena 里的稳定槽位
public:
  // 只能从 Root<T> 构造，绝不提供 Handle(T*)！
  Handle(const Root<T>& r) : slot_(r.slot()) {}

  // 跨 GC 安全访问：每次都从槽位读取最新地址
  // （需要裸指针时必须出示 NoGCGuard 令牌，见下文）
  T* raw(const NoGCGuard&) const { return (T*)v_ptr(*slot_); }
  Value val() const { return *slot_; }
};
```

**怎么形成编译期隔离？**
- **铁律**：所有可能触发 GC 或重入脚本的函数（`dict_get_str`、`type_find_attr`、`pyl_call`、`pyl_inst_setattr_generic` 等），参数一律改收 `Handle<T>`，**删掉收裸指针 `T*` 的重载**。
- **效果**：如果你手里拿着裸指针 `Dict* kw` 想直接传给 `dict_get_str(vm, kw, ...)`，**直接编译报错**！编译器强迫你从函数入口就用 `Handle<Dict>` 传递，或者先 `Root<Dict> kw_root(vm, kw)` 挂根再传。这样一来，跨重入调用后无论你怎么用 `kw`，从 `slot_` 读出来的永远是搬迁后的最新地址。

---

### 三、`NoGCGuard` 令牌（Token）到底是什么？

一个自然的问题是：**“热点循环（比如遍历 `List::items`、`Dict::entries`、写 `Instance::slots`、做 `memcpy`）里，我不可能每次访问字段都走一遍 `*slot_` 间接解引用，我还是需要裸指针 `T*` 怎么办？”**

这就是 **`NoGCGuard` 令牌** 的用武之地。它是一个**“编译期通行证 + 运行期警报器”二合一**的 RAII 对象：

#### 1. 结构定义（Release 构建零开销）
```cpp
struct NoGCGuard {
#ifdef PYLUA_APICHECK
  VM& vm;
  explicit NoGCGuard(VM& v) : vm(v) { vm.no_gc_depth++; }
  ~NoGCGuard() { vm.no_gc_depth--; }
#else
  explicit NoGCGuard(VM&) {}  // Release 下是空壳，编译后彻底消失，0 字节 0 指令
#endif
  NoGCGuard(const NoGCGuard&) = delete;
  NoGCGuard& operator=(const NoGCGuard&) = delete;
};
```

#### 2. 编译期作用：作为“解包裸指针”的唯一通行证
前面看到，`Handle<T>::raw(const NoGCGuard&)` 要求调用方必须先在当前作用域构造一个 `NoGCGuard` 才能拿到裸指针 `T*`。同时，纯底层、绝对不触发 GC 的快路径函数（如 `shape_find_slot`、`dict_find_fast_non_generic`）也在签名里接收 `const NoGCGuard&`：

```cpp
// 签名本身就宣告：“本函数绝不触发 GC/重入，因此可以放心接收裸指针”
int shape_find_slot(Shape* sh, Str* name, const NoGCGuard& nogc);
```

这样，整个代码库自然被劈成两个世界：
- **可 GC 世界**：只流通 `Handle<T>` / `Root<T>`，没有裸指针。
- **无 GC 世界**（在 `{ NoGCGuard nogc(vm); ... }` 局部作用域内）：可以合法持有裸指针 `T*`，但作用域结束大括号 `}` 一关，裸指针随之消亡。

#### 3. 运行期作用：把“玄学偶发 UAF”变成“100% 必现断言”
C++ 没有 Rust 的效应系统，编译器无法阻止你在 `{ NoGCGuard nogc(vm); ... }` 块里误调一个“不收 `nogc` 令牌的普通函数”（比如手滑调了 `v_as_int64`）。

这时 **`vm.no_gc_depth` 警报器** 就起决定性作用了——你在**所有可能触发 GC 或重入的底层入口**都放一行断言：
```cpp
static inline void gc_assert_allowed(VM& vm, const char* site) {
#ifdef PYLUA_APICHECK
  if (vm.no_gc_depth > 0) {
    fprintf(stderr, "[apicheck] FATAL: GC/reentry at %s inside NoGCGuard!\n", site);
    abort();
  }
#endif
}
```
把 `gc_assert_allowed(vm, ...)` 放在：
1. 所有 GC 入口（`gc_safepoint`、`pyl_gc_poll`、`gc_minor`、`gc_full`）；
2. **所有可能重入 Python 的入口**（`pyl_call`、`pyl_pcall`、`v_as_int64` 的 `__index__` 分支、`dict_get_slow` 的 `__eq__` 分支、`type_find_attr` 的 generic 字典分支）。

**为什么这比普通 GC 压力测试强 100 倍？**
- 以前测一个搬迁 UAF，你必须构造一个刁钻用例，让 `__index__` 里**刚好触发 nursery 满 → 发生搬迁 → 覆盖旧内存 → 后续解引用崩溃**，漏网概率极高。
- 有了 `NoGCGuard` 之后，**哪怕 nursery 还空着 99%、根本没发生 GC**，只要测试代码在 `NoGCGuard` 区间内触发了一次 `__index__` / `pyl_call` / `gc_safepoint`，`vm.no_gc_depth > 0` **当场 `abort()` 并指向精确行号**！

---

### 四、用本次审计的真实 Bug 对比效果

以 [object.cpp:4442](file:///d:/RSocket/PyOnLua/src/core/object.cpp#L4442-L4475) 的 `pyl_inst_setattr_generic` 为例：

**改造前（本次审出的 Critical UAF）**：
```cpp
void pyl_inst_setattr_generic(VM& vm, Value obj, Str* name, Value v) {
  Instance* in = (Instance*)v_ptr(obj);  // 裸指针
  PinGuard pobj(vm, obj);
  Value cv = type_find_attr(vm, in->type, name); // 可能重入 __eq__ 搬迁 in 和 v！
  ...
  in->slots = nullptr;                   // 忘了重取，直接写死内存！
  in->attrs = (Dict*)v_ptr(v);           // v 也没钉，写入死指针！
}
```

**改造后（`Handle<T>` + `NoGCGuard`）**：
```cpp
void pyl_inst_setattr_generic(VM& vm, Handle<Instance> in, Handle<Str> name, Handle<Value> v) {
  // 阶段 1：可 GC / 可重入区 —— 全程只用 Handle，手里没有裸指针
  Root<Value> cv(vm, type_find_attr(vm, in, name));  // 即使搬迁，in/name/v 全部自动更新
  if (is_property(cv)) {
    pyl_call(vm, prop_setter(cv), {in, v});          // 安全，绝不传旧值
    return;
  }

  // 阶段 2：纯内存修改区 —— 显式声明进入无 GC 区间，拿裸指针极速操作
  {
    NoGCGuard nogc(vm);
    Instance* raw_in = in.raw(nogc);     // 凭令牌解包，必是最新地址
    Dict*     raw_d  = v.as_dict(nogc);
    raw_in->slots = nullptr;
    raw_in->shape = nullptr;
    raw_in->attrs = raw_d;
    gc_barrier(vm, (GCObject*)raw_in, v.val());
    raw_in->attrs_version++;
  } // 出了大括号，NoGCGuard 析构，raw_in/raw_d 离开作用域，绝不会泄露到下一次可 GC 调用
}
```

再看 [methods.cpp:1833](file:///d:/RSocket/PyOnLua/src/runtime/methods.cpp#L1833-L1954) 的 `m_mv_cast`：
- 如果 `m` 是 `Handle<MemView>`、`shp` 是 `Handle<Object>`，在 `for` 循环里调用 `v_as_int64` 时，因为不能在跨循环处持有 `NoGCGuard`（否则第一次 `__index__` 就会触发 `no_gc_depth > 0` 直接 `abort()`），开发者就被迫把 `raw_m` 局限在循环外的 `{ NoGCGuard nogc(vm); ... }` 块里，搬迁 UAF 从结构上写不出来。

---

### 五、落地时要注意的两个工程细节

1. **在 `vm.cpp` 字节码主循环里不用强套 `Handle<T>`**：
   - `vm.cpp` 的寄存器 `R(i)` 本身就在协程栈 `co->stack`（天然 GC 根）上，只需保持现有纪律：在纯快路径用裸指针，每次跨可能重入的调用（`dict_get_str`/`pyl_call`/`pyl_setattr`）后统一从 `co->stack` / `proto->k` 重取即可。
   - `Handle<T>` + `NoGCGuard` 收益最大的地方是 **`object.cpp`、`runtime/*.cpp`（`methods.cpp`/`stdlib.cpp`/`array_mod.cpp`/`decimal_mod.cpp`/`regex.cpp`/`zlib_mod.cpp`）** 这些业务逻辑多、重入路径隐蔽的 C++ 模块。
2. **配合 `APICHECK` 时的“假 GC”模式（Zeal / Stress GC）**：
   - `NoGCGuard` 负责抓“**不该发生 GC 的地方发生了重入/GC**”；
   - 配合一个 `APICHECK` 开关在每次 `gc_assert_allowed` 允许通过时**强制移动所有 nursery 对象**（类似 PyOnLua 现有的 `nth_sweep`），两者合体就能在几秒单测内把全仓几乎所有搬迁 UAF 和漏钉问题一网打尽。



### 八、保守 C 栈 Pinning + Immix

**保守 C 栈 Pinning + Immix**（又称 **Mostly-Copying / Conservative Mark-Region GC**，源自 Blackburn & McKinley 的经典论文 *Immix: A Mark-Region Garbage Collector with Space Efficiency, Fast Collection, and Mutator Performance*，PLDI 2008）是解决“**C/C++ 编写的可移动 GC 虚拟机里，裸指针跨安全点漏钉导致 UAF**”的终极架构方案之一。

下面从**为什么 Semispace 做不到**、**Immix 核心结构**、**保守 Pinning 完整流程**以及**工程代价与坑点**四个方面详细拆解。

---

### 一、先看核心矛盾：为什么现有的 Semispace 做不到“保守 Pinning”？

PyOnLua 目前的年轻代是**半空间复制（Semispace）**：
- 它要求一次 Minor GC 结束后，**From-Space 里的所有活对象必须 100% 全部搬走**，然后整块 From-Space 清空、角色翻转。
- 只要有 **1 个**对象被 C 栈上的裸指针指着（不能搬迁，因为我们不敢改写 C 栈内存），整块 From-Space 就无法回收——Semispace 模型当场失效。

**Immix 的核心突破在于：打破了“要搬就必须全搬，不搬就只能退化成慢速 Free-List”的二选一困境**，让你在**同一个堆、同一次 GC**里同时拥有：
1. Semispace 级别的 **Bump-Pointer 顺序极速分配**；
2. 机会式搬迁整理（消除碎片、提升局部性）；
3. **任意对象原地 Pin（钉死不搬），同时照常回收它周围的空闲内存！**

---

### 二、Immix 的两级内存布局：Block + Line

Immix 把堆内存划成严格对齐的两级结构：

```text
+--------------------------- 1 个 Block (32 KiB，32 KiB 对齐) ---------------------------+
| Line 0 (128B) | Line 1 (128B) | Line 2 (128B) | ... | Line 255 (128B)                 |
|  [活/Pinned]  |   [空闲 Hole]  |   [空闲 Hole]  | ... | [活]                            |
+----------------------------------------------------------------------------------------+
                   ▲                              ▲
                   cursor ──────bump分配────────▶ limit
```

1. **Block（大块，通常 32 KiB）**：
   - 地址按 32 KiB 对齐，给定任意对象地址 `addr`，只需 `addr & ~0x7FFF` 就能 O(1) 找到所属 Block 及其元数据头。
   - 每个 Block 内部切分成 **256 条 Line（每条 128 B）**。
2. **两张极小的每块侧表（共约 1.5% 内存开销）**：
   - **Line Mark 表（256 字节 / Block）**：每条 Line 占 1 字节，记录 `FREE` / `LIVE`。
   - **Object Start Bitmap（对象起始位图，256 字节 / Block）**：按 16 字节对齐，每 16 B 占 1 bit（32 KiB / 16 B / 8 = 256 B）。分配对象时把对象头对应的 bit 置 1——**这就是保守扫描时 O(1) 验证真假对象的关键**。
3. **分配器（Hole Bump-Pointer）**：
   - **全新空 Block**：`cursor = block_start`, `limit = block_end`，和 Semispace 一模一样的纯指针递增分配。
   - **部分回收的 Block（Recyclable Block）**：清扫后，把连续的 `FREE` Line 拼成若干段 **Hole（空洞）**，分配器依次在每个 Hole 里做 bump-pointer 分配，用完一个 Hole 跳到下一个 Hole。
   - **大对象**（如 `> 8 KiB`）：直接走独立的 Large Object Space（和 PyOnLua 现有 `large_obj_max` 一致，永不搬迁）。

---

### 三、保守 C 栈 Pinning + Immix 的一次完整 GC 流程

把根严格分成两类：
- **精确根（Exact Roots）**：协程栈 `co->stack`、全局表、模块、句柄表、对象内部 GC 字段（`gc_trav_*`）——**允许搬迁对象并原地更新指针**。
- **保守根（Conservative Roots）**：当前线程的 **C/C++ 调用栈 + CPU 寄存器**——**只 Pin 不搬迁，绝不改写 C 栈内容**。

#### Step 1：暂停并保守扫描 C 栈 → 打上 `PINNED` 标记
1. **刷寄存器到栈上**：通过 `setjmp(regs)`（或几行内联汇编）把所有 callee-saved 寄存器压到当前 C 栈帧里。
2. **线性扫栈**：从当前栈指针 `sp` 扫到线程栈底 `stack_base`（步长 8 字节），对每个 64 位字 `w` 做三重 O(1) 过滤：
   - **过滤 1（范围）**：`w` 是否落在 Immix 堆区间内？
   - **过滤 2（块有效）**：`w` 所属的 32 KiB Block 是否处于已分配状态？
   - **过滤 3（对象位图）**：查该 Block 的 `Object Start Bitmap`——`w` 是否指向一个真实存活的对象头（如果是 16B 对齐地址直接查 1 bit；若要支持**内部指针**，用 `clz` 向前找最近置 1 的 bit 并校验 `w < obj + obj->size`）。
3. **命中后原地 Pin**：
   - 在对象头置 `GC_PINNED` 标志；
   - 把该对象占用的所有 Line 在 `Line Mark` 表里标为 `LIVE`；
   - 将对象压入灰队列（后续遍历它的子引用）。
   - **绝不移动该对象，绝不修改 C 栈上的 `w`**（即使 `w` 碰巧是个恰好等于地址的普通整数，也绝对安全！）。

#### Step 2：扫描精确根 + 机会式搬迁（Opportunistic Evacuation）
1. **挑选搬迁候选块（Evacuation Candidates）**：例如所有年轻代 Block，或碎片率较高的旧 Block。
2. **遍历精确根与灰队列**：
   - 若引用指向候选块中的对象，且 **`!obj->is_pinned()`**：
     - **直接复制搬迁**到一个全新空 Block，在旧对象头写入 Forwarding Pointer，**原地改写当前精确引用为新地址**！（完全享受复制式 GC 的紧致化与高缓存局部性）
   - 若 **`obj->is_pinned()`**（被 C 栈裸指针指着）：
     - **原地不动**，保持其 Line 为 `LIVE`；
     - 继续遍历它的子字段（注意：**它的子对象只要没被 C 栈直接指着，依然可以正常搬迁！**）。
   - 若分配新 Block 时遇到 OOM（内存吃紧）：
     - 直接停止本轮搬迁，剩余对象原地标活即可——**天然不会像 Semispace 那样需要预留 50% 空间或因 To-Space OOM 崩掉！**

#### Step 3：按 Line 粒度清扫（Sweep）
遍历每个 Block 的 256 字节 `Line Mark` 表（极快，可用 SIMD/64位整数按 8 条 Line 一次判零）：
- **256 条 Line 全 `FREE`** → 整块归还给 Free Block 池（和 Semispace 一样零碎片）。
- **只有 1~2 条 Line 因被 C 栈 Pin 住而 `LIVE`，其余 254 条 `FREE`** → 把 Block 放进 **Recyclable 列表**，下轮分配立刻复用这 254 条空闲 Line，空间利用率几乎无损！
- 清除所有对象的 `GC_PINNED` 位（Pin 只对本轮 GC 有效；下一次 C 函数返回、裸指针出栈后，该对象在下轮 GC 就能被正常搬迁或回收）。

> **如何结合分代（Sticky Immix）？**
> Immix 论文还提出了一个极优雅的分代变体 **Sticky Immix**：不需要单独划 Nursery，对象头留 1 bit `OLD` 标记 + 原有 Remembered Set。Minor GC 时只扫根 + Remembered Set，**跳过已标 `OLD` 的对象**，只回收未标活的新 Line 并机会式搬迁新对象。对 PyOnLua 而言，甚至可以直接只把当前的 Semispace Nursery 替换成 Immix Block 池，老年代与 `gc_barrier`/记忆集几乎原封不动复用。

---

### 四、对 PyOnLua 的收益与必须直面的工程代价

#### 巨大收益
1. **从根源消灭整类“漏 `LocalPin` 导致搬迁 UAF”**：本次审计在 `vm.cpp`、`object.cpp`、`methods.cpp`、`stdlib.cpp`、`zlib_mod.cpp`、`regex.cpp`、`decimal_mod.cpp` 里找出的十几处跨重入点悬垂裸指针，在保守 Pinning + Immix 下**全部自动免疫**——即便 C++ 局部变量漏钉，对象最多本轮不搬，绝不会 UAF。
2. **立刻解锁 `T_STR` 等其余类型的搬迁**：不再受制于 `vm.cpp` / `stdlib.cpp` 里到处存在的裸 `Str*`。
3. **大幅降低维护成本**：`LocalPin`、`PinNode`、`pyl_localpin_land`、`trav_check.py` 里几十条防搬迁规则几乎都可以退役，写新内置模块和运行时方法的心智负担骤降。

#### 必须直面的 5 个工程代价 / 坑点
1. **跨平台获取 C 栈范围 + 兼容 Sanitizer**：
   - 需要按平台获取当前线程栈底：Windows 读 `NtCurrentTeb()->StackBase`（或 `GetCurrentThreadStackLimits`），Linux/macOS 用 `pthread_getattr_np` / `pthread_get_stackaddr_np`。
   - 开启 AddressSanitizer（ASan）时，扫描 C 栈会踩到 ASan 插入的红区（Redzone），扫描函数必须加 `__attribute__((no_sanitize_address))`（同时注意 ASan 的 `fake-stack`）。
2. **内部指针（Interior Pointer）处理**：
   - 如果 C++ 代码把 `Str* s` 里的 `const char* p = s->data` 存在栈上跨过 GC 点，且编译器把 `s` 本身优化掉了（栈上只剩 `p`），如果只查精确对象头就会漏 Pin `s`！
   - **解法**：在 `Object Start Bitmap` 里支持**向前回溯最近的对象起始位**（用 `clz` 指令几纳秒搞定，只需额外验证 `p < obj + obj->size`），就能完整支持内部指针 Pinning。
3. **极小概率的假阳性保活（False Retention）**：
   - 64 位下经过“堆范围 + 块有效 + 位图命中”三重过滤，一个普通整数撞上合法对象头的概率极低（通常 < 0.01%），但在写**精确弱引用/终结器回归测试**时（例如测试“对象离开作用域后 `gc.collect()` 必触发 `__del__`”），要确保 C 栈上没有残留旧指针（通常清空或用单独的干净栈帧调用 `gc.collect()` 即可）。
4. **指针隐藏约束**：
   - C++ 代码里不能把一个唯一存活的 GC 指针做 XOR 加密/取反后存在栈上跨 GC 点（保守扫描认不出被编码的地址）。
5. **与 `longjmp` 正交**：
   - 保守 C 栈 Pinning + Immix 完美解决了**“搬迁 GC 裸指针 UAF”**，但它**不解决 `longjmp` 跳过 C++ RAII 析构（内存/FD/锁泄漏）**的问题——两者需要配合治理（例如：**淘汰 `longjmp` + 保守 Pinning Immix**，就是一套极其省心、接近“工业级免心智负担”的 C++ 动态语言 VM 底座）。

### 九 其他问题回答

分两个问题如实回答：

---

### 一、年轻代从 Semispace 演进为 Immix（Block/Line），实现复杂吗？

**不复杂——尤其是基于 PyOnLua 现有的代码基础，比想象中轻得多。**

因为 PyOnLua 的 [gc.cpp](file:///d:/RSocket/PyOnLua/src/core/gc.cpp) 已经把最难的部分（精确遍历 `gc_trav_*`、Forwarding Pointer 转发、内联指针修正 `inline_items`/`inline_slots`、外部 payload/finalizer 侧表、记忆集 `remembered`、`PYLUA_APICHECK` 验证框架、甚至 64 KiB 对齐的 Slab Pool）全部写好了。

如果采用**“只替换年轻代 Semispace → Immix Nursery，老年代保持不变”**的务实方案，核心新增代码大约只有 **600～1,000 行 C++**，结构非常清晰：

1. **Block 结构与分配器（~200 行）**：
   - 32 KiB 对齐块（按 1～4 MB 大段向 OS 申请切分），头部放元数据 + `uint8_t line_mark[256]` + `uint64_t alloc_bits[32]`。
   - **快路径仅 4 行**：
     ```cpp
     if (LIKELY(cursor + sz <= limit)) {
       void* p = cursor; cursor += sz;
       block_set_alloc_bit(p);  // 置 1 bit
       return p;
     }
     ```
   - 慢路径扫 `line_mark` 找下一段连续 `FREE` Line（Hole）更新 `cursor/limit`，或从空块池拿新块。
2. **保守 C 栈扫描与 Pinning（~100 行）**：
   - 平台获取线程栈底（Windows `GetCurrentThreadStackLimits` / POSIX `pthread_getattr_np`）+ `setjmp` 刷寄存器到栈 + 按 8 字节扫 `[sp, stack_base]` + 三重 O(1) 过滤（堆区间 → 块有效 → `alloc_bits`）+ 置 `GC_PINNED` 并标活对应 Line。
3. **改造 `gc_minor` 的搬迁与清扫（~300 行）**：
   - 原有搬迁函数开头加一句：`if (o->is_pinned()) { immix_mark_lines(o); return o; }`，其余对象照常复制搬迁、写转发指针。
   - 扫完后遍历每个年轻代 Block 的 256 字节 `line_mark`：全空整块回收；部分空入 Recyclable 列表复用空 Hole；清空 `GC_PINNED`。

**真正需要小心的 3 个边角细节（提前规避即可）**：
- **跨 Line 对象**：大小超过 128 B 或刚好跨过 Line 边界的对象，标记时要把 `[start_line .. end_line]` 全部标 `LIVE`（最简单做法是在块内分配不跨 Block，跨 Line 按实际字节区间全标）。
- **内部指针支持**：如果 C++ 局部变量只保留了 `s->data` 或 `list->inline_items`（原对象头指针被编译器优化掉），`alloc_bits` 查找需用 `clz` 向前定位最近的对象头并校验 `ptr < obj + obj->size`。
- **Sanitizer 兼容**：扫描 C 栈的函数加 `__attribute__((no_sanitize_address))`，避免 ASan 误报红区越界读。

---

### 二、单独上“保守 C 栈 Pinning + Immix”，就能解决大部分问题吗？

对照本次全量审核找出的所有 Bug，可以给出一个很精确的评估：**它能一次性根除最隐蔽、最反复复发的那一整类系统性内存破坏（约占 VM/Core/Runtime 高危内存 Bug 的 50%～60%），但不能替代其余 4 类问题的治理。**

#### ✅ 它能“一次性彻底根除”的问题（直接连根拔起）
1. **全部“跨安全点搬迁 GC 裸指针 UAF”**：
   - 本次审出的 `object.cpp`（`pyl_inst_setattr_generic`、`pyl_inst_delattr_generic`、`pyl_getattr`、`T_INSTANCE` 8 处分发器、`super_getattr`）、`vm.cpp`（`register_main_module`、`pyl_run_source_env`、`print_exc_chain`、以及 `T_STR` 未来开启搬迁的 5 条指令）、`runtime`（`m_mv_cast`/`m_mv_hex` 搬迁、`zlib`/`regex`/`stdlib` 4 处 `Dict* kw`、`decimal.Context`、`monitoring`、`js_dumps`）、`pylua_api.h`（`Conv<const char*>` 多参数 UAF）——**全数自动免疫**。
2. **直接顺手消灭 `pyl_localpin_land` 栈帧破坏（C1）**：
   - 因为有了保守 C 栈 Pinning 后，**整套 `LocalPin` / `PinNode` / `pyl_localpin_land` 机制可以直接删除**，不再需要任何栈上侵入式根链表！

#### ❌ 它“解决不了”、仍需分别处理的问题
| 问题类别                             | 本次审计中的典型例子                                         | 为什么 Immix + Pinning 管不到                                |
| ------------------------------------ | ------------------------------------------------------------ | ------------------------------------------------------------ |
| **1. `longjmp` 跳过 RAII / C 清理**  | `codegen.cpp` 12 处 `std::vector` 漏 `CxxGuard`、`expat_core.c` `malloc` 泄漏、`mariadb` `in_fetch` 死锁、`loadlib` 句柄泄漏 | 这是控制流强跳导致的，与 GC 是否搬迁无关；需靠**淘汰 `setjmp/longjmp`** 根治 |
| **2. 重入修改对象自身缓冲 / TOCTOU** | `array_mod.cpp` 写 `a->data` 跨 `__index__` 触发 `realloc` 堆 UAF、`memoryview.cast()` 二次调 `__index__` 绕过越界检查、`m_mv_index` 未重检 `release()`、`channel.cpp` 迭代期字典突变 | 对象本体没搬，是用户回调**直接 `realloc`/`free`/修改了对象内部业务状态**；需要正确的编码次序与状态重检 |
| **3. 写屏障遗漏（Old→Young）**       | `Function::p`、`Instance::type`、`File::name` 漏 `gc_barrier` | 若老对象和子对象当时都不在 C 栈上，保守扫栈救不了，仍需在统一构造辅助函数里保证写屏障 |
| **4. 纯逻辑 / 安全漏洞**             | `pyl_call_kw` 无界 C 栈递归、`ics_alloc` 16 位回绕、`codegen` `try/except/finally` 错生成、C 扩展 NUL 截断 / TLS 校验、`stdlib` 命令注入与 SQL 注入 | 属于常规逻辑与安全缺陷，需单点修复                           |

---

### 一句话结论

- **单做“Immix 年轻代 + 保守 C 栈 Pinning”**：投入小（~600–1000 行集中改动），**直接一锅端掉全仓 7 万行 C++ 里最折磨人的“搬迁 GC 裸指针 UAF + `LocalPin` 栈破坏”顽疾**，性价比极高。
- **再叠加“淘汰 `setjmp/longjmp`（内部 `PylThrown` + C 扩展错误码边界）”**：两件事合在一起，就能把 PyOnLua 内核里**所有架构级的内存破坏与资源泄漏温床**彻底清零，后续维护只需要关注常规业务逻辑和边界安全检查即可。

### 十、其他建议

除了前面已经聊过的 **Immix + 保守 C 栈 Pinning** 和 **淘汰 `setjmp/longjmp`**，结合 PyOnLua 现有的代码形态和这次全量审核暴露出的共性模式，还有 **5 条投入产出比很高的工程建议**：

---

### 1. 分阶段落地路线（避免“大重构泥潭”）
切忌把多个底层架构改动揉在同一个分支里一起做，建议拆成 4 个可独立合入、每步都能跑通全量测试的里程碑：
1. **M1（先止血）**：先修掉本次 P0 单点高危缺陷（`pyl_localpin_land` 改存 `head0` 零解引用、`memoryview.cast`、`array_mod`、`subprocess.pyl`、`mariadb/_sql.pyl`、`_ctypes`/`_expat`/`_mariadb`），保证主干立即可用安全。
2. **M2（换年轻代）**：只把 Semispace Nursery 替换为 **Immix + 保守 C 栈 Pinning**；先保留 `LocalPin` 跑通全量测试与 `APICHECK`，稳住后再整套删除 `LocalPin`/`PinNode`，并放开 `T_STR` 等剩余类型的搬迁。
3. **M3（淘汰 `longjmp`）**：`pylua_core` 统一启用异常（保持 `-fno-rtti`），`pyl_throw` 改 `throw PylThrown{}`，`loadlib.cpp` 升 ABI v9 在 C 边界转错误码，随后删除 `CxxGuard` / `JmpCleanup` / `pyl_land_recover`。
4. **M4（测试与安全基线固化）**：接入重入对抗测试与 Sanitizer/Fuzzing。

---

### 2. 用“两阶段写法”根治 Immix 管不到的重入突变 / TOCTOU
本次审计中，`array_mod.cpp`、`m_mv_cast`/`m_mv_index`、`sqlite3`/`mariadb`/`psycopg` 的重入 Bug 都不是 GC 搬迁导致的，而是**“先检查状态/取裸缓冲指针 → 中间触发了 Python 回调 → 回来继续用旧状态/旧指针”**。

建议在 C/C++ 原生方法里定一条简单统一的编码规范——**阶段分离（Parse-then-Commit）**：
- **阶段 1（纯参数解析）**：一次性跑完所有可能重入 Python 的参数转换（`v_as_int64`、`v_as_double`、`dict_get_str`、元素编码到栈上 `uint8_t tmp[8]`），**此阶段绝不缓存底层 `data*` 指针，也不修改容器/连接状态**。
- **阶段 2（无重入提交）**：所有参数都变成纯 C 值之后，一次性做状态校验（`!closed`、`!exports`、`mv_check_live`、`reserve`）并完成 `memcpy`/状态更新，中间**零 Python 回调**。

只要遵守这一条，TOCTOU、扩容后写旧 `a->data`、回调里关闭连接/释放 `memoryview` 这类 Bug 几乎写不出来。

---

### 3. 禁止业务代码裸调 `gc_alloc`：把写屏障收口到唯一工厂函数
本次审出的 `Function::p`、`Instance::type`、`File::enc/name` 写屏障遗漏，根因是多个模块各自调 `gc_alloc(vm, T_xxx, ...)` 然后手动给字段赋值，总会有某处漏掉 `gc_barrier`。
- **建议**：把 `Instance`、`Function`、`File` 等带 GC 指针字段的类型收口到**唯一构造工厂**（如 `pyl_new_instance(vm, type)`、`pyl_new_function(vm, proto)`），由工厂内部强制完成字段赋值、`gc_barrier` 和 finalizer 登记；用 `tools/trav_check.py` 加一条简单规则禁止在工厂函数之外直接 `gc_alloc(..., T_INSTANCE/T_FUNCTION/T_FILE, ...)`。

---

### 4. 在 `pyl_ApiV1` 里补齐安全的字符串/边界原语，避免每个 C 扩展重复踩坑
本次在 `_ssl`、`_socket`、`_sqlite3`、`_mariadb`、`_psycopg`、`_expat`、`hashlib` 7 个 C 扩展里反复出现了**同一个问题**：未拒绝嵌入的 `\0` 字节（NUL 截断）以及各自手写长度上限检查。
- **建议**：在 `pyl_ApiV1`（升级 ABI v9 时）直接提供一个标准辅助槽，例如 `api->str_cstr(vm, val, &len)`——内部统一保证 NUL 结尾、自动检查 `memchr(s, '\0', len)` 并在含嵌入 `\0` 时直接登记 `ValueError`。这样所有 C 扩展天然免疫 NUL 截断，不用每个 `.c` 文件各自重复造轮子。
- **对 `stdlib/` 的安全默认原则**：对于尚未完整实现的安全相关参数或模块（如 `ssl` 的 `cadata`/`options`、`getpass` 无回显、`threading` 锁、`subprocess` 的 `shell=False`），**宁可显式抛 `NotImplementedError` 或发 `Warning`，也不要静默忽略或静默回退**。

---

### 5. 补齐 3 个高回报自动化测试武器
PyOnLua 现有的 `PYLUA_APICHECK` + `nth_sweep.py` + `trav_check.py` 基础已经很好，再加三样就能把绝大多数回归锁死：
1. **“恶意重入探针”对抗测试套件**：专门写一组 `EvilIndex`（`__index__` 里调 `gc.collect()` + 修改目标容器/调 `release()`/`close()`）、`EvilKey`（`__eq__`/`__hash__` 里清空 dict + 触发 GC）、`EvilFloat`，用数据驱动的方式把它们批量喂给所有内置方法、运算符、容器和数据库/网络扩展。本次审计一半以上的 Critical/High 都能被这套探针自动复现。
2. **CI 常态化 `ASan + UBSan`**：把 `-fsanitize=address,undefined` 加入回归门禁，能自动拦截有符号整数溢出（如 `psycopg_result.c`）、移位 UB、栈 UAR 和堆越界。
3. **定向 Fuzzing（libFuzzer）**：给 4 个最容易接收不可信输入的解析入口挂上极简 Fuzz target——**编译器前端（lexer/parser/codegen）**、**`.plc` 反序列化（`serial.cpp`）**、**正则引擎（`regex.cpp`）** 和 **JSON/TOML 解析器**，专门扫深递归栈溢出、OOM 路径泄漏和边界崩溃。
