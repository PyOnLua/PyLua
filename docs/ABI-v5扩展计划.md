# ABI v5 扩展计划（面向 DB-API 2.0）

> **布局提示（2026-12-05）**：ABI v7 最终布局已删除 `pin/unpin`、把 v2–v6 全部槽前移 2 位（版本号仍 7），本文中的槽数与偏移是当时状态；当前表结构见 [插件开发](插件开发.md) §2 / [pylua_ext.h](../src/host/pylua_ext.h)。

> 状态：**已执行（2026-12-04）**。ABI v5 + 文档 + 回归已落地；当时未实现的 `dbapi.pyl` / `sqlite3.pyl` / `_sqlite3.pil` 已在 2026-12-04 的 DB-API 轮实现（见 [DB-API设计](DB-API设计.md)）。
> 关联：[DB-API设计.md](DB-API设计.md)。DB-API 设计稿 §2.1 已按 v5 能力更新。
> 执行偏差（相对原稿）：① 测试编号 575–577 已被调试体系用例占用，本轮用例改为 **584–586**；② 插件类型 `tp_flags` 实取 **22044**（脚本 heap 类的位集：含 BASETYPE/HEAPTYPE、无 IMMUTABLETYPE），原稿 20738 缺 BASETYPE/HEAPTYPE 且含 IMMUTABLETYPE，与"允许继承与类属性写入"目标冲突。

---

## 1. 目标与边界

**目标**：把 `.pil` 插件 ABI 从 v4 / 36 槽扩展到 v5，使原生插件具备 DB-API 2.0 驱动所需的一等对象能力，为后续 `_sqlite3.pil` + `sqlite3.pyl` 铺路。

**本轮交付**：

- ABI v5（表尾追加、旧插件可用）；
- `pyl_obj_hooks` 扩展与宿主协议分发；
- 文档同步；
- 测试与回归。

**本轮不做**：

- 数据库驱动实现（后续 DB-API 轮已落地：`stdlib/db/dbapi/__init__.pyl`、`stdlib/db/drivers/sqlite3.pyl`、`src/ext/sqlite3/sqlite_core.c` 产 `_sqlite3.pil`；不属于本轮 ABI 范围）；
- 原生句柄代理子类（`wrap_object`）；
- `setitem` / `delitem` / `hash` / `eq` / `richcompare` 钩子；
- 从 C 构造类；
- 插件对象序列化 / 跨 VM 传递。

**核心决策**：

1. 错误协议：新 v5 代码**统一抛真实异常**，不再用 `[value, error]` 作为新驱动的错误返回协议。
2. 旧 v1–v4 插件的列表错误协议**原样冻结**，宿主不解释、不改写、不自动升级。
3. 插件对象：每个 `pyl_obj_hooks` 对应真正的 `Type`，支持 `type()` 身份、`isinstance`/`issubclass`、类属性、脚本实例属性、协议钩子与 GC `mark`。
4. 子类化只做到“类型身份 + 可继承”：子类实例是普通脚本实例，**不代理原生句柄**。
5. 值构造：新增 tuple、set、异常构造/抛出。

---

## 2. 错误协议：异常优先

### 2.1 新 v5 代码

- 失败一律抛类型化异常：
  - `new_exception(vm, module, cls, msg, &err)` 构造异常实例；
  - `raise_exception(vm, module, cls, msg)` 直接抛出（noreturn）；
  - 内建类用 `module = NULL/""/"builtins"`；模块异常按 `vm.modules[module].globals[cls]` 查找。
- 后续 `_sqlite3.pil` 按此实现：语法/约束/关闭/绑定错误直接抛 `OperationalError` / `IntegrityError` / `ProgrammingError` 等，不再返回 `[value, error]`。
- 脚本前端不再逐个解包 `pair[0]` / `pair[1]` 并映射错误码。

### 2.2 异常只表示“失败”，不表示“正常分支”

以下保持值语义，不异常化：

- `fetchone()` 无行 → `None`；
- `fetchmany()` 空 → `[]`；
- `in_transaction` → `bool`；
- 非阻塞 I/O 的 `EAGAIN` / `EWOULDBLOCK`、`select` 超时 → 内部重试状态或正常返回值；
- “没有数据 / 稍后重试”不进入异常通道。

### 2.3 C 边界纪律

- `raise` 是 longjmp，异常会穿过插件 C 栈帧；插件在可能抛错的调用前后不得持有未清理的 `malloc`/句柄/锁。
- 需要在 C 资源窗口内调用可能抛错的 API 时，用 `pcall_native` 包住，或写成“失败即返回、资源已释放”的形态。
- 需要“抑制异常”的场景（探测性读取、`hasattr` 语义）用脚本 `try/except` 或宿主受保护调用实现，不引入新的错误元组协议。
- 文档明确异常安全契约：哪些 API 可能抛、抛错时哪些资源必须已释放。

### 2.4 旧 v1–v4 列表协议：冻结不改

- `[value, errno]`、`[value, status, msg]` 等只是普通 list，ABI 层从不解析。
- 它们是插件与自身 `.pyl` 前端之间的私有契约（`socket.pyl`、`ssl.pyl`、`pyexpat`、`ctypes.pyl`）。
- v5 不做以下任何事：
  - 不修改既有 API 槽签名/语义；
  - 不修改 `getattr` / `setattr` / `free` 旧约定；
  - 不增加“检测列表形状并自动抛异常”的宿主逻辑；
  - 不重写旧前端；
  - 不改变 `tests/suite/276_loadlib.pyl` 与 `tests/ext/testext.c` 的既有列表返回用例。
- 同一进程可同时存在“旧插件返回列表”和“v5 插件抛异常”；两者互不干扰。
- 文档把列表错误约定标为“既有模块的私有/遗留约定”，不写成 v5 推荐用法。

---

## 3. ABI v5 表面

### 3.1 版本与 API 表

- `PYL_ABI_VERSION`：4 → 5（保持 5；后续迭代槽为同版本表尾追加，不升版）。
- `pyl_ApiV1` 只在表尾追加，v1–v4 布局不变。
- v5 追加 7 槽（36 → 43：值/异常/屏障 5 + 迭代 2）：

| 槽 | 签名 | 说明 |
|---|---|---|
| `new_tuple` | `pyl_value (*)(pyl_vm*, const pyl_value* items, uint32_t n)` | 构造 tuple；items 为 C 局部值，构造期无用户代码/GC 点 |
| `new_set` | `pyl_value (*)(pyl_vm*, const pyl_value* items, uint32_t n, int frozen)` | 构造 set/frozenset；元素可触发 `__hash__`，实现内用已挂根的 staging list 保活 |
| `new_exception` | `pyl_value (*)(pyl_vm*, const char* module, const char* cls, const char* msg, int* err)` | 按模块/类名实例化异常；查找失败 `*err=1` 返回 `PYL_NONE` |
| `raise_exception` | `void (*)(pyl_vm*, const char* module, const char* cls, const char* msg) PYL_API_NORETURN` | 查找并抛出异常；失败回落 `RuntimeError` |
| `barrier` | `void (*)(pyl_vm*, pyl_value v)` | 增量 major 期间插件把值写入 `self` 后的写屏障；内部走 `gc_barrier_value` |
| `getiter` | `pyl_value (*)(pyl_vm*, pyl_value v, int* err)` | 保护式取迭代器：`*err=1` → 不可迭代（返回 `PYL_NONE`） |
| `iternext` | `int (*)(pyl_vm*, pyl_value it, pyl_value* out, int* err)` | 保护式迭代一步：`1` 产出 / `0` 耗尽 / `-1` 出错（`*err=1`、`*out` 为异常对象） |

同轮附带可选的 C++ 薄封装 `src/host/pylua_ext.hpp`（`PinGuard`/`RootScope`/`IterGuard`/`RawBufOwner`/`CxxGuard`），只依赖公共 ABI；使用说明见[插件C++封装.md](插件C++封装.md)。

### 3.2 `pyl_obj_hooks` 尾部追加

保持 `struct_size` 前向探测；旧插件表（到 `free` 为止）继续被接受。

新增字段顺序：

```c
uint32_t flags;       // PYL_OBJ_ALLOW_ATTRS
uint32_t reserved;
void (*mark)(pyl_vm*, void* self, pyl_mark_fn cb, void* ud);
int (*iter)(const pyl_ApiV1*, pyl_vm*, void* self, pyl_value* out);
int (*next)(const pyl_ApiV1*, pyl_vm*, void* self, pyl_value* out);
int64_t (*len)(const pyl_ApiV1*, pyl_vm*, void* self, int* err);
pyl_value (*getitem)(const pyl_ApiV1*, pyl_vm*, void* self, pyl_value key, int* err);
int (*contains)(const pyl_ApiV1*, pyl_vm*, void* self, pyl_value item, int* err);
pyl_value (*call)(const pyl_ApiV1*, pyl_vm*, uint32_t args_base, int nargs, pyl_kw*, void* self);
pyl_value (*repr)(const pyl_ApiV1*, pyl_vm*, void* self, int* err);
```

新增公共类型/宏：

```c
typedef void (*pyl_mark_fn)(void* ud, pyl_value v);
#define PYL_OBJ_ALLOW_ATTRS 1u
// 旧 v4 尺寸基线：offsetof(pyl_obj_hooks, free) + sizeof(free)
#define PYL_OBJ_HOOKS_V4_SIZE ...
// 逐字段探测：struct_size 覆盖该字段才算存在
#define PYL_OBJ_HAS(h, field) ...
```

约定：

- `mark`：GC 遍历期调用，只允许枚举 `pyl_value` 并调用 `cb(ud, v)`；禁止分配/调用 VM API。
- `iter`：返回迭代器值；返回 `PYL_UNDEF` 表示“自身即迭代器”。
- `next`：`1` = 产出且 `*out` 有效，`0` = 耗尽；错误通过 `raise_exception` 抛。
- `len`：`*err=1` → 宿主报 TypeError。
- `getitem`：`*err=1` → `pyl_getitem` 抛 `KeyError`，`pyl_trygetitem` 返回未命中。
- `contains`：`*err=1` → 宿主报 TypeError；未提供钩子时回落迭代。
- `call`：调用期宿主设置 `vm.ext_args_base/ext_nargs/ext_kw`，插件可用 `api->arg/nargs/kwarg`；返回即结果，错误直接抛。
- `repr`：返回 str；`*err=1` → 回落通用 `<plugin object ...>`。
- `PYL_OBJ_ALLOW_ATTRS`：显式启用宿主托管的脚本属性字典；未置位时保持旧“只读”语义。

### 3.3 脚本属性

- 内部 `PluginObj` 增加 `Type* type` 与 `Dict* attrs`。
- 仅在 `PYL_OBJ_ALLOW_ATTRS` 置位时允许写属性；旧 v4 表（flags 缺失）保持只读。
- 属性读取顺序：插件类型字典（类属性/脚本设置的方法） → `hooks->getattr` → `attrs` → `AttributeError`。
- 属性写入：`hooks->setattr` 返回 `0` 已处理、`-1` 回落 `attrs`、其它值报 AttributeError；无钩子且允许属性时写 `attrs`。
- 支持 `delattr`、`__dict__`（允许属性时）。
- `gc_trav_plugin` 标记 `type` 与 `attrs`；首次建 attrs 字典走写屏障。

### 3.4 插件类型身份

- 每个 `(VM, hooks)` 懒建一个 `Type`，缓存于 VM 的插件类型链表中并作为 GC 根。
- 类型名来自 `hooks->type_name`：最后一个 `.` 前为 `__module__`，之后为类名/qualname；无 `.` 时归 `builtins`。
- `tp_flags` 实取 **22044**（与脚本 heap 类一致：含 BASETYPE/HEAPTYPE、无 IMMUTABLETYPE，保证可继承与类属性写入）；`prim_kind = PK_PLUGIN`，`payload_kind = 0xFF`。直接基类 `(object,)`，`__module__`/`__qualname__` 写入类型字典。
- `type(obj)`、`__class__`、`isinstance` / `issubclass`、`pyl_type_name` 对 `T_PLUGIN` 返回该类型。
- 子类化：`class Sub(PluginType)` 成立；`Sub()` 产生普通 `T_INSTANCE`，**不携带原生句柄、不回落插件协议**。直接实例化插件基类型（`PluginType()`）经 `prim_type_call` 报 TypeError。
- VM 销毁时释放插件类型缓存节点；`Type` 本身随 GC 回收。

### 3.5 GC

- `gc_trav_plugin` 由空遍历改为：
  - 标记 `po->type`、`po->attrs`；
  - 若 `mark` 钩子存在，调用 `mark(vm, self, cb, &vm)`，`cb` 内部 `gc_mark_value`。
- 分代 minor：对带 `mark` 钩子的 OLD `T_PLUGIN` 强制置灰/遍历，避免“老插件对象持有幼年值”被漏标。
- `gc_barrier_value`：增量 major 的 PROPAGATE 阶段把新值置灰；供 `barrier` 槽使用。
- `free` 契约不变：只释放插件 C 资源，禁止触碰 VM/API。

---

## 4. 明确不做（含原因）

### 4.1 原生句柄代理子类（`wrap_object`）

- 不做 `wrap_object(native_obj, cls)`，也不做“子类实例以 payload 包住原生对象、协议回落插件钩子”。
- 原因：需要改 `Instance` 载荷语义、构造路径、所有协议分发点、`isinstance`/GC，风险与工作量过大；DB-API 用脚本 `Connection`/`Cursor` 包装原生游标即可。
- 后果：`factory=子类` 若返回纯脚本子类，需脚本自行持有原生对象并转发；以后确有需要再单独立项。

### 4.2 `setitem` / `delitem` / `hash` / `eq` / `richcompare`

- 不新增这些钩子。
- 原因：DB-API 的 `Cursor`/`Row` 是只读语义；这些协议涉及重入、IC、GC/pin 与一致性规则，回归面大。
- 后果：插件对象 `obj[k]=v` / `del obj[k]` 仍 TypeError；`==` 仍按身份；`hash` 仍按身份；排序仍不可用。脚本包装类可自行提供这些语义。

### 4.3 从 C 构造类

- 不新增 `new_type` / `new_class` 一类 ABI。
- 原因：DB-API 的类与异常都在 `dbapi.pyl` / `sqlite3.pyl` 定义；从 C 造类需要暴露元类、MRO、`__prepare__`、描述符、模块/限定名、基类合法性等整条建类链路。
- 替代：C 只构造值（tuple/set）、实例化已存在异常（`new_exception` / `raise_exception`），或使用脚本传入的类对象（`ctypes.ArgumentError` 模式）。

---

## 5. 宿主改造落点

| 文件 | 改动 |
|---|---|
| `src/host/pylua_ext.h` | 版本 5；新增槽/钩子/`pyl_mark_fn`/`struct_size` 探测宏；`PYL_OBJ_HOOKS_V4_SIZE` 基线 |
| `src/pyl.h` | `PluginObj` 增加 `Type* type`、`Dict* attrs`；VM 尾部增加插件类型缓存链；声明 `gc_barrier_value`、插件类型工厂 |
| `src/runtime/loadlib.cpp` | 实现 5 个新槽；`x_new_object` 接受旧尺寸 hooks、初始化 type/attrs、按 `struct_size` 读新字段；`x_truth` 支持 len 钩子；`x_len` 走 `pyl_len` |
| `src/runtime/runtime.cpp` | 插件类型懒建工厂、VM 缓存根标记、销毁释放；与 `prim_type_call` 的直调拦截 |
| `src/core/object.cpp` | `pyl_getattr` / `pyl_trygetattr` / `pyl_setattr` / `pyl_delattr` 的插件分支；`pyl_getitem` / `pyl_trygetitem`；`pyl_len`；`pyl_getiter` / `pyl_iternext`；`pyl_contains`；`pyl_truthy`；`pyl_type_of` / `pyl_type_name` |
| `src/core/repr.cpp` | `T_PLUGIN` 的 `repr` 钩子 |
| `src/core/gc.cpp` | `gc_trav_plugin` 标记 type/attrs/mark；带 mark 的 OLD 插件在 minor 强制置灰；`gc_barrier_value`；根标记插件类型缓存 |
| `src/vm/vm.cpp` | `precall` 增加 `T_PLUGIN` 的 `call` 钩子分发，临时设置/恢复 ext 帧上下文 |
| `tests/ext/testext.c` | 扩展 v5 值/异常/协议/属性/类型/GC 用例；保留全部旧列表协议用例 |
| `tests/suite/584–586` | 新增 v5 值、协议、类型/属性/兼容回归（原定 575–577 已被调试体系用例占用） |
| `tests/suite/587` | 迭代槽（getiter/iternext）与 C++ 薄封装回归（`tests/ext/testcxx.cpp`） |
| `tests/test_all.cpp` | 新增插件类型缓存与 VM 生命周期用例 |
| `docs/插件开发.md`、`已知问题.md`、`Python兼容路线图.md`、`DB-API设计.md` | 同步 v5、异常优先、旧列表冻结、三项不做、测试编号顺延 |

---

## 6. 兼容性

- v1–v4 插件二进制继续加载：`plugin ABI ≤ host`；旧 `pyl_obj_hooks.struct_size`（到 `free`）被接受。
- 新钩子字段按 `struct_size` 逐字段探测，缺失视为 NULL；`flags` 缺失视为 0。
- 旧插件对象属性仍只读、协议仍不支持；行为与 v4 完全一致。
- 旧列表错误协议不改；`276_loadlib` 与 ext 旧用例作为冻结门禁。
- v5 新插件的异常协议只约束新代码，不回溯旧模块。

---

## 7. 测试

1. **`tests/suite/584_abi_v5_values.pyl/.out`**
   - `new_tuple`（类型/内容/repr）、`new_set` / `frozenset`、`new_exception`、`raise_exception`；
   - 内建异常与模块异常；查找失败回落；
   - 旧列表返回仍原样可解包（回归）。

2. **`tests/suite/585_abi_v5_protocols.pyl/.out`**
   - `len` / `getitem` / `contains` / `iter` / `next` / `call` / `repr` / truth；
   - `hasattr` / 三参 `getattr` 走插件钩子；
   - `PYL_OBJ_ALLOW_ATTRS` 的 set/get/del/`__dict__`；
   - `mark` 持有脚本值的 GC churn（`gc.collect` 后仍活）；
   - v4 尺寸 hooks 表仍只读、无协议。

3. **`tests/suite/586_abi_v5_types.pyl/.out`**
   - 同 hooks 多对象 `type is` 一致、不同 hooks 类型不同；
   - `isinstance` / `issubclass`、类属性、`repr` 类型名；
   - `class Sub(PluginType)` 可建，`Sub()` 为普通实例；
   - 直接实例化插件基类型报 TypeError；
   - 多 VM/VM 销毁后重新加载不崩（`tests/test_all.cpp` 的 `plugin_type_vm_cycle`）。

4. **`tests/suite/587_abi_v5_iter_cxx.pyl/.out`**（同版本追加轮）
   - `getiter`/`iternext`：list/str/生成器/自身迭代器；不可迭代 `*err=1`；迭代错误 `-1 + err`（保护式不抛）；
   - `pylua_ext.hpp`：`IterGuard`（错误重抛）、`PinGuard`（手写循环 + rebind）、`RootScope::keep`、`RawBufOwner`、`CxxGuard`。

4. **`tests/ext/testext.c` + `tests/ext/main.pyl`**
   - 保留所有旧函数与列表返回断言；
   - 新增 v5 函数/对象覆盖上述能力；
   - `pyl_abi_version` 返回 5。

5. **`tests/test_all.cpp`**
   - `test_plugin_type_vm_cycle`：VM 创建 → 加载 testext → 建插件对象/类型 → 销毁 → 重建。

---

## 8. 文档同步

- `docs/插件开发.md`：v5 槽表（41）、钩子表、`struct_size` 兼容、属性开关、类型身份/继承边界、GC mark/barrier、异常安全契约、旧列表协议冻结说明。
- `docs/已知问题.md`：移除“不能构造 tuple/无 mark/无协议”的旧限制；记录子类不代理原生句柄、无 setitem/hash/比较钩子、无 C 造类。
- `docs/Python兼容路线图.md`：修正陈旧的 “ABI v2 / 33 槽” 描述。
- `docs/DB-API设计.md`：§2.1 改为 v5 能力；§5 改为异常优先（不再推荐 `[value,error]`）；测试编号顺延为 588–591；注明本轮只交付 ABI。
- `src/host/pylua_ext.h` 头注同步 v5 与各契约。

---

## 9. 验收

按仓库既有门禁：

1. 构建：`C:\Tools\Git\bin\bash.exe -lc "./build.sh release"`（必须用 Git Bash 绝对路径）。
2. suite：`build/pylua.exe --test-suite tests/suite`。
3. C++：`build/tests.exe`。
4. ext：`cd tests/ext && PYLUAPATH=../../build ../../build/pylua main.pyl`。
5. 压测：上述 ext/suite 叠加 `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 PYLUA_GC_GUARD=1`。
6. `apicheck` 档构建 + suite。
7. `./build.sh check` 仍只应有既有 R12/R14 项。
8. 可选 `embed` 构建，确认头件/插件 ABI 不影响嵌入分发。

---

## 10. 执行顺序

1. 改 `src/host/pylua_ext.h`：版本、槽、钩子、探测宏。
2. 改 `src/pyl.h`：`PluginObj` 字段、VM 缓存链、`gc_barrier_value` 声明。
3. 改 `src/runtime/loadlib.cpp`：5 个新槽、`x_new_object` 兼容探测、`x_truth`/`x_len`。
4. 改 `src/core/gc.cpp`：`gc_trav_plugin`、minor 强制置灰、`gc_barrier_value`、缓存根。
5. 改 `src/runtime/runtime.cpp`：插件类型工厂/缓存/销毁、`prim_type_call` 直调拦截。
6. 改 `src/core/object.cpp`：属性、下标、长度、迭代、包含、真值、类型名/类型回退。
7. 改 `src/vm/vm.cpp`：`precall` 的 `T_PLUGIN` call 钩子。
8. 改 `src/core/repr.cpp`：`repr` 钩子。
9. 扩展 `tests/ext/testext.c` / `main.pyl`，新增 suite 575–577 与 C++ 生命周期用例。
10. 运行全部门禁；修红。
11. 同步文档（插件开发/已知问题/兼容路线图/DB-API 设计稿）。
12. 复核：旧 v1–v4 用例逐字节不变，新 v5 用例全绿，压测/毒化/守卫通过。

---

## 11. 风险与注意

- **GC mark 在 STW 中执行**：钩子只能枚举值，禁止分配/VM API；带 mark 的 OLD 插件在 minor 强制重扫，`barrier` 槽守增量 major。
- **类型缓存生命周期**：per-VM 链表，根标记，vm_destroy 释放节点；避免进程级按 `pyl_vm*` 索引。
- **longjmp 纪律**：异常优先后，插件抛错路径上的 C 资源必须已释放，或整段用 `pcall_native`。
- **旧协议冻结**：任何“统一列表形状”的顺手改动都算越界；旧模块逐字节回归。
- **工作区既有未提交调试改动（当时）**：只叠加 ABI 相关文件，不回退 `codegen/serial/monitoring` 等改动。
- **测试编号**：584–586 本轮占用；DB-API 计划的 575–578 顺延为 588–591（584–586 为本轮 ABI 用例、587 为迭代/C++ 封装用例），已同步设计稿。

---

## 12. 执行结果（2026-12-04）

| 门禁 | 结果 |
|---|---|
| `./build.sh release` | OK（pylua/pyluac/tests/testext.pil + build/testcxx.pil + 各 `Lib/*.pil` + embed-kit） |
| suite | 394 passed, 0 failed（含新增 584–587；276 逐字节不变） |
| `build/tests.exe` | 34001 passed, 0 failed（含新增 `plugin_type_vm_cycle`） |
| ext 门禁 | `abi v5 gate: ok` / `abi v5 iter gate: ok` / `EXT GATE OK` |
| ext + suite 压测（`GC_STRESS/POISON/GUARD`） | ext 门禁全绿；276 与 584–587 输出与常态逐字节一致；插件相关套件（500/516/519/541/552/553 等）全绿 |
| `./build.sh apicheck` + suite + ext | suite 全绿 / EXT GATE OK（栈协议与 GC 不变式断言全开） |
| `./build.sh check` | PASS（0 项不符；新增 `pyl_ext_plugin_call` 的 R21 委托与 `PluginObj.gc_mark_next` 白名单已登记） |

同版本追加轮（2026-12-04）：`PYL_ABI_VERSION` 保持 5，表尾追加 `getiter`/`iternext`（36 → 43 槽）；新增 `src/host/pylua_ext.hpp` 与使用说明 [插件C++封装.md](插件C++封装.md)；`tests/ext/testcxx.cpp`（C++ 插件）随 `build.sh`/CMake 全量重编。

备注：**全量 suite 叠加 GC 压测在本仓历史上未能跑完**（`suite_stress.log` 只到 417 即被截断）；本轮以 ext 门禁 + 插件相关套件做压测覆盖，未以全量压测作为阻塞门禁。网络/子进程类套件（549/557/558）在复制目录中会因缺失 `pyl_*.py` 辅助服务端而失败，属测试夹具目录问题，非本轮回归。
