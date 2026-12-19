> **修复状态（2026-12-19，commit `5912dc8`）**：本文确认的 1–8 项与随后全量扫描补出的点已全部修复；`Root<T>`/`Handle<T>` 已收紧（`Root<T>::value()`/`Arrow`/`raw(NoGCGuard)`，裸 `T*` 不再由根对象隐式转出），代码/文档/tests/tools 中旧根原语表述已清零。静态门禁 `tools/reentry_ptr_check.py` 已补全可搬类型、重入调用、派生数据指针与退役根原语检查；新增 Evil 回调回归套件 `tests/suite/824_rooting_contract.pyl`。验证：`./build.sh check` PASS，`tests.exe` 40369/0，suite 636/0。

已完成对 `src/` 的专项只读检查（覆盖 `core/runtime/vm` 及 `host/mm/compiler` 的相关调用路径，`ext/` 侧未发现与内核 GC 裸指针同族的问题）。结论是：**存在悬垂指针问题**，主要集中在 `T_STR/T_BYTES/T_U32STR` 变为可搬类型之后，仍按“字符串地址稳定/裸指针可跨重入使用”的旧假设编写，或忘记从根槽重新取地址的路径上。

判据：`3f9b355` 将 `T_STR/T_BYTES/T_U32STR` 加入年轻代可搬类型后，只有驻留串（`pyl_str_c`/`intern=true`）固定在老年代；动态拼接、非标识符字符串（含空格/点/斜杠）、`pyl_str_new(..., false)` 等会进入年轻代并随 Minor GC 搬迁。此后任何 `pyl_call*`、`pyl_getattr/setattr/getitem`、`pyl_hash/eq`、`pyl_strvalue/repr`、`pyl_getiter/iternext`、`pyl_truthy`、`gc_full`、`dict_get/set/del`（generic 字典）都可能触发 GC/重入；`Root<Value>`/`Root<T>` 只更新根槽/地址锚根局部变量，**不会自动更新从根值派生的裸 `T*` 局部变量**。

---

## 确认/高风险问题

### 1. `create_class_impl` 的 `Str *name` 跨用户钩子未重取（HIGH，已修复）
位置：`src/runtime/rt_class.cpp:660`（`Str *name = (Str *)v_ptr(ARG(0));`），入口虽建立了 `name_v` + `lp_name`，但后续仍一直使用裸 `name`。

在以下可重入点之后仍使用旧 `name`：
- `src/runtime/rt_class.cpp:716`：`__mro_entries__` 的 `pyl_call`
- `src/runtime/rt_class.cpp:907`：`metaclass=` 类工厂 `pyl_call_kw`
- `src/runtime/rt_class.cpp:944`、`949`：元类 `__new__`/`__init__`
- `src/runtime/rt_class.cpp:1012`：`t->name = name;`（把旧地址写进非移动 `Type` 的字段，后续 `gc_barrier`/遍历会继续引用旧地址）
- `src/runtime/rt_class.cpp:1139`：`t->qualname` 回退到 `name`
- `src/runtime/rt_class.cpp:1229`、`1239`、`1240`：`__init_subclass__`/延迟 `__init__` 路径
- `src/runtime/rt_class.cpp:906`、`943`、`948`：传给钩子/工厂实参的 `v_ptrv(name)`

触发例子：`type("A" + " b", (), {})`（非驻留字符串）配合带 `__mro_entries__` 的基类、元类钩子或类关键字复制中的自定义键 `__hash__/__eq__` 触发 GC。`name` 搬迁后，上述位置读到旧地址，严重时把悬垂 `Str*` 存进 `t->name`。

修法（已实施）：`name_v` 使用地址锚根 `Root<Value> lp_name(RootLocalTag{}, vm, name_v)`，定义 `NAME() -> (Str *)v_ptr(name_v)`；所有钩子/重入调用后、写 `t->name`/`t->qualname` 与错误文案均使用 `NAME()`。

---

### 2. `n_print` 的 `sep`/`end` 跨 `pyl_strvalue` 未重取（HIGH，已修复）
位置：`src/runtime/rt_builtins.cpp:10-13` 创建 `sep`/`end` 并建立 `rsep`/`rend`，但：
- `src/runtime/rt_builtins.cpp:85`：`Str *s = pyl_strvalue(vm, ARG(i));`（可能执行用户 `__str__` 并搬迁）
- `src/runtime/rt_builtins.cpp:84`：下一轮 `put(sep)` 仍使用裸 `sep`
- `src/runtime/rt_builtins.cpp:88`：循环结束 `put(end)` 使用裸 `end`

`rsep`/`rend` 的根槽会随 GC 更新，但裸变量 `sep`/`end` 不会。用户传入动态构造的非驻留分隔符（如 `sep="a" + " b"`），第一个参数的 `__str__` 中触发 GC 后，第二个参数前写入旧 `sep`；末尾旧 `end` 同理，属于确定性的悬垂读/写风险。

修法（已实施）：`sep`/`end` 不再保留裸变量，分别放入 `Root<Str> rsep/rend`；每轮写入前从 `rsep.value()`/`rend.value()` 取当前 `Str*`。`outf` 同样经根槽在 `put` 内重取并复核 `closed`。

---

### 3. `js_dumps` 的 `separators` 裸 `Str*` 跨编码回调未重取（HIGH，已修复）
位置：`src/runtime/stdlib_json.cpp:592-616`：
- 从 `separators` 取出 `items[0]/items[1]`，保存裸 `sep_item`/`sep_key`
- `psep_item`/`psep_key` 只保存了 root 槽
- `src/runtime/stdlib_json.cpp:703-704`：`json_to_yy` 可执行 `default`/`__json__` 用户回调并 GC
- `src/runtime/stdlib_json.cpp:741`、`745`：之后仍用 `sep_item->data/len`、`sep_key->data/len`

触发：`json.dumps(obj, separators=("a b", "c d"), default=...)`，其中分隔符是动态非驻留字符串，且默认/自定义编码回调里触发 GC。

修法（已实施）：删除裸 `sep_item/sep_key` 长期变量；`psep_item/psep_key` 保留为 `Root<Value>`，编码/回调完成后按 `v_ptr(psep_item.value())`/`v_ptr(psep_key.value())` 重取当前 `Str*`。

---

### 4. `json_to_yy` 的 `sort_keys` 路径 `KV.k` 裸指针跨递归/重入失效（HIGH，已修复）
位置：`src/runtime/stdlib_json.cpp:311-357`：
- `KV { Str *k; RootScope::Slot key; }`，`src/runtime/stdlib_json.cpp:338-340` 将 `pyl_strvalue(vm, kv0)` 返回的 `Str*` 裸存入 `kvs`
- `scope.pin(v_ptrv(ks))` 只把值挂根，不刷新 `KV.k`
- 输出循环 `src/runtime/stdlib_json.cpp:347-356`：
  - `352`：`dict_get(vm, ..., scope.get(e2.key), &cur)` 在 generic 字典上可重入/GC
  - `355`：`json_to_yy(...)` 可执行 `default`/`__json__` 用户回调并 GC
  - `354`：后续/下一轮 `e2.k->data`、`e2.k->len` 使用旧指针

触发：`json.dumps({dyn_key1: Evil(), dyn_key2: 1}, sort_keys=True, ...)`，其中键为非驻留字符串，递归编码/字典重入触发 GC。

修法（已实施）：`KV` 改为双 `RootScope::Slot`（`key` 原键 + `kstr` 字符串化键）；排序比较器与输出循环都通过 `scope.get(...)` 取当前值，`dict_get` 后再次重取键字符串。

---

### 5. `n_import_star` 的 `k` 跨 `pyl_getattr` 未重取（HIGH，已修复）
位置：`src/runtime/rt_class.cpp:1383-1386`：
```cpp
Str *k = (Str *)v_ptr(item);
Root<Value> pk(vm, item);
Value vv = pyl_getattr(vm, v_ptrv(m), k);
dict_set_str(vm, ..., k, vv);
```
`pyl_getattr` 会执行模块 `__getattr__`/描述符等用户代码并可触发 GC；`pk` 只挂根，没有用于刷新 `k`。`k` 来自 `__all__` 项，如果 `__all__` 含动态非驻留字符串，`pyl_getattr` 后 `dict_set_str` 使用的键已悬垂，写入目标模块 globals 的键也会成为坏地址。

修法（已实施）：保留 `Root<Value> pk(vm, item)`，`pyl_getattr` 返回后执行 `k = (Str *)v_ptr(pk.get())`，再写入目标 env。

---

### 6. `import.cpp` 导入链多处裸 `Str*` 跨模块执行/插件 pcall 失效（HIGH，已修复）
`name`/`dots`/`item`/`base` 等裸指针在模块体执行、递归父包导入或 `.pil` 初始化后未重取，且 `Root<Value>`/`scope.pin` 只保活不刷新裸指针：

- **`import_pil_module`**：`src/runtime/import.cpp:311` 接收 `Str *name`；`339` 的 `pyl_pcall` 可运行插件初始化脚本；之后 `342-343` 的 `rollback_ph`、`354` 的 `dict_set_str`、`367` 的 `std::string full(name->data, name->len)` 均使用旧 `name`（注释自己也写了“pcall 后可跑脚本”，但只建了根槽，没有刷新裸指针）。
- **`exec_module_proto`**：`src/runtime/import.cpp:478`；`557` 的模块体 `pyl_call` 执行任意脚本/GC；异常清理路径 `562-575` 继续用旧 `name` 调用 `dict_get_str/dict_del_str`（`pseg` 是 `pyl_str_c` 驻留串，通常稳定；`name` 可为非驻留）。
- **`pyl_import_module`**：`src/runtime/import.cpp:586`；`647` 递归导入父包会执行父包 `__init__` 并 GC，之后 `659`、`707`、`797`、`831`、`836` 多处 `name->data/len` 使用旧指针；`589-590` 的 `lpn` 绑定的是 `nv` 局部，不是 `name`。
- **`n_import_rel`**：`src/runtime/import.cpp:906`；`925/944` 的 `pyl_pcall` 执行导入/模块代码后，`934` 用旧 `dots->data`、`951` 用旧 `base->data`、`953` 用旧 `item`；`full`/`base` 仅 `scope.pin` 拷贝。
- **`n_import_from`**：`src/runtime/import.cpp:989`；`998` 的 `pyl_trygetattr` 可执行模块 `__getattr__` 并 GC，之后 `1003/1008/1011` 使用旧 `name/modname`；`1019` 的 `pyl_pcall` 后 `1025` 仍用旧 `name`。
- **`frame_module`**：`src/runtime/import.cpp:843`；`856` 取 `Dict *env`，`858` 的 `dict_get_str` 在 generic 模块 globals 上可重入并搬迁 env，`860` 继续传旧 `env` 给第二次 `dict_get_str`/`root_arg`。
- **`pyl_resolve_import`**：`src/runtime/import.cpp:869`；`877` 调用 `frame_module` 可重入 GC，`900` 仍用旧 `name->data`（相对名动态串时 `name` 可为年轻代）。

触发不要求普通 `import a.b` 字面量（编译器对 import 语句名多走 `intern=true`），但以下均可达：
- `importlib.import_module("a" + "." + suffix)` / `__import__(动态名)`；
- 动态生成的非驻留模块名；
- 通过内置 `__import_rel__`/`__import_from__` 传入动态字符串；
- 父包 `__init__.py`、模块 `__getattr__` 或插件入口触发 GC。

修法（已实施）：各入口用地址锚根 `Root<Value>(RootLocalTag{}, vm, local_v)` 锚住 `name/dots/item/modname/base/full/env` 等 `Value`，定义 `NAME()/DOTS()/ITEM()/BASE()/MODNAME()/MV()` 等取值 lambda；每次 `pyl_pcall`/`pyl_getattr`/`dict_get_str`/父包递归后统一从根槽重取；`exec_module_proto` 的 `m->name` 补 `gc_barrier`；`frame_module` 的 `env` 由根槽重取；失败回滚与异常清理路径同样使用根槽现值。

---

## 中风险 / 条件触发

### 7. `os_remove` 的 `p` 跨 `gc_full` 失效（MEDIUM，Windows 特定重试路径，已修复）
位置：`src/runtime/stdlib_os.cpp:589-601`
- `589` `Str *p = (Str *)v_ptr(ARG(0));`（动态路径常为非驻留字符串）
- `597` `gc_full(vm);` 重试删除前强制全量 GC，年轻代 `p` 会被搬迁
- `601` 重试仍失败时 `pyl_os_error(vm, errno, p)` 传入旧 `Str*`；`pyl_os_error` 会把 `v_ptrv(filename)` 存入异常属性，形成可被后续 GC 遍历的悬垂引用

POSIX 分支无 `gc_full`，不受影响；Windows 仅在 `EACCES/EBUSY/EPERM` 重试且二次失败进入。

修法（已实施）：`gc_full(vm)` 后立即执行 `p = (Str *)v_ptr(ARG(0));`，再进入重试结果判断与 `pyl_os_error`。

### 8. `m_str_translate` 的 `Str *s` 跨 `dict_get` 重入失效（MEDIUM，generic 表 + 哈希碰撞，已修复）
位置：`src/runtime/methods_misc.cpp:921-946`
- `921` 缓存 `Str *s = (Str *)v_ptr(ps.get())`
- `933` `dict_get(vm, root_arg(vm, td), pyl_int(...), &tv)`：`td` 是用户字典，若被自定义键置为 generic，整数下标探测时可能调用用户键的 `__eq__`/`__hash__` 并触发 GC
- `926/928/935` 回到循环后仍用旧 `s->len/s->data`

修法（已实施）：每轮 `dict_get` 后执行 `s = (Str *)v_ptr(ps.get())`，未命中时用刷新后的 `s->data/s->len` 写缓冲。

---

## 复核为安全 / 无需改动的点（含边界说明）

- **`str_format_core` / `str_percent_format` / `format_value`**：`str_format_core` 每轮从 `ps.value()` 重取 `s`；`str_percent_format` 用 `Root<Value> pfmt` 每轮重取 `fmt`；`format_value` 在 2026-12-19 补齐参数 `v`/`spec` 的地址锚根（`__index__` 等回调可搬迁 `v`），未发现残留悬垂点。
- **`serialize::enc/dec`**：`pyl_ser_dumps` / `pyl_ser_loads` 入口 `gc.freeze++`，期间 `gc_check/gc_full` 均被冻结，裸指针只在无 GC 窗口使用（`__getstate__`/`__setstate__` 也不会触发实际搬迁）。
- **`m_list_sort`**：通过 `vm.gc.move_freeze++` + 根表/`gc_pin` 保证回调期不搬迁，`snap/keys_l/ti/tk` 均注册根；当前逻辑安全，但若移除 `move_freeze` 会立刻变成大面积悬垂点。
- **`PylDictView` 集合化、`pyl_eq`/容器比较、`pyl_contains`**：关键路径均按循环重新从根槽取容器/元素，未发现裸指针跨重入。
- **memoryview**：`T_BYTES` 被视图借用时 `pin_forever`、`ByteArray` 内联缓冲先外置为 heap payload、`Array` 使用外层堆块，视图 `data` 地址保持稳定。
- **`StrPosEnt` 侧表**：`pyl_str_pos_enable` 对年轻可搬 `Str` 调用 `heap->pin_forever`，地址不会变；但 `src/pyl.h:263` 注释仍写“T_STR 不搬迁”，属文档漂移，建议同步。
- **`obj_attr.cpp` 的 `pyl_getattr_impl`/`pyl_trygetattr`/`pyl_setattr`/`pyl_delattr` H-2 修复路径**：`Root<Value> pname` + `NAME()` 在可重入调用后重取；本轮另补齐 `type_setattr_default`/`type_delattr_default` 在 `dict_set_str/dict_del_str` 后的 `NAME()` 重取，复核未发现残留未刷新点。
- **`pyl_hash` / `pyl_strvalue` / `pyl_truthy` / `pyl_getiter` 中的裸 `Instance *in` 跨 `type_find_attr`**：当前依赖“Type::dict 永远非 generic”的建类不变式（`create_class_impl` 已清洗非 str 键，实测 `type('C', (), {K():1})` 会丢弃自定义键）；本轮已在 `pyl_hash` 补 `Root<Value> pin` 并在 `type_find_attr` 后重取 `in`，其余路径保持该不变式并纳入门禁观察。
- **`u32str_methods.cpp` 的 `TArg`**：`p` 保存的是 `U32Str::data`/`tmp->data` 内部指针，`tmp` 只通过 `RootScope::pin` 保活而裸 `p` 不刷新；目前使用 `TArg` 的方法没有在这段窗口内调用用户代码/GC，本轮将 `m_u32_split/rsplit` 的 self 改为 `Root<U32Str>` 并在 `TArg` 构造后取地址/长度，后续若给这些方法加回调仍需同时重构 `TArg`。

---

补充（2026-12-19 更新）：`tools/reentry_ptr_check.py` 门禁已扩展并通过：`MOV` 对齐 `gc_type_movable`（含 `Str/Bytes/U32Str/Slice/Range/BigInt/Iter/DictView/MappingProxy` 等），重入调用集合补齐 `dict_get/set/del`、`set_*`、`pyl_getattr/setattr/getitem/hash/eq/cmp/strvalue/repr/truthy/getiter/iternext`、`type_find_attr`、`gc_full` 等，并新增 Rule 2 派生数据指针（`->data/items/entries/slots/...`）扫描与退役根原语禁用。Evil 回调回归见 `tests/suite/824_rooting_contract.pyl`；`./build.sh check` PASS、`tests.exe` 40369 passed/0 failed、suite 636 passed/0 failed。