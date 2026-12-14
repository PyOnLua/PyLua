# ORM 兼容架构设计（2026-12-09）

> 状态：**部分实施**（2026-12-14 首轮：P1/P2 核心 + 运行环境层）。
> 本稿按“以 ORM 兼容为目标、允许破坏旧实现、结构优先”的前提编写，
> 落地时按 §12 的阶段逐个评审；每阶段结束跑全量门禁后才进入下一阶段。
>
> **2026-12-14 实施进展**（增量路线；P4 破坏性统一按用户裁定后置）：
> - 已落地：通用描述符 `__get__`/`__set__`/`__delete__` 接入实例读/写/删、类访问、`super()`、
>   元类属性、三参 `getattr`/`hasattr`；`Type.descr_epoch` + `TF_HAS_GET/SET/DELETE/SET_NAME`
>   惰性刷新；SETFIELD kind4/6 IC 的数据描述符守卫；**`Type.descr_cache` + 描述符 IC
>   （GETFIELD kind12 / SETFIELD kind13，含 GC 遍历与 epoch 全量失效）**；建类流水线 `__set_name__`
>   （脚本 class / `type(name,bases,ns)` / 元类路径共用）；`object.__getattribute__` 默认实现
>   （不回落 `__getattr__`）；**P4 统一：property/classmethod/staticmethod 并入统一描述符协议
>   （删除 `descr_as_wrapper`/`pyl_is_descr_obj` 与读写/类访问/super/元类/插件/hook 特判；
>   子类 `__get__`/`__set__` 覆写生效；getset 字段 `fget`/`__func__` 等仍为原生载荷直读）**；
>   **`TF_MODEL_LIKE` 存储策略（数据描述符类/`__getattr__` 类/继承/后挂描述符/`__dict__` 物化
>   运行期升级 → 实例直接字典模式，既有 shape 实例按布局物化）**；`stdlib/contextvars.pyl` +
>   asyncio Task 上下文隔离（`context=`/`get_context`/`get_name/set_name`）；
>   `functools.cached_property`；sqlite3 脚本层 `register_adapter`（含 datetime 默认适配）/
>   `autocommit`/`complete_statement`，原生层 **`create_function`（标量 UDF，`narg=-1`/
>   `deterministic`/异常映射/替换）与 `register_converter` + `PARSE_DECLTYPES`/`PARSE_COLNAMES`
>   （decltype 列类型、列名 `[TYPE]` 改写、bytes 回调、NULL 跳过）**。
> - 冒烟：`tests/orm/orm_smoke.pyl`、`orm_env_smoke.pyl`、`orm_db_smoke.pyl`；
>   suite `733_descriptor_protocol`、`734_contextvars`、`735_sqlite_orm_extras`、
>   `736_descr_ic_invalidation`、`737_model_like_storage`、`738_p4_unified_descr`、
>   `739_sqlite_udf_converters`；
>   基准 `benchmarks/bench_attr_descr.pyl`
>   （描述符读/写 IC 命中约为慢路径的 1/2；相对普通属性读 ~2.3x、写 ~3.3x，脚本 `__get__`/`__set__`
>   调用本体为主要成本，§10.2 的 1.3x 目标暂未达到）。
> - 门禁：release `tests` 39430/0、suite 541/0、`build.sh check` PASS；
>   ORM 冒烟与 736–739 在 `PYLUA_GC_MOVE_CHECK=1` 与 `GC_STRESS=1` 下通过。
> - 后续未做：sqlite3 聚合/窗口函数、collation、authorizer/trace/backup、
>   真实 SQLAlchemy/Django vendored 冒烟、`__slots__`/`__class__`/`__bases__` 赋值、
>   `T_BOUND` 属性转发。
>
> 目标 ORM（按优先级）：
> 1. **SQLAlchemy 2.0 声明式 + `sqlite3`**（主目标：同时压描述符、注解、weakref、事件循环兼容面）；
> 2. **Django ORM + `sqlite3`**（次目标：压元类、QuerySet 协议、thread-local/context 兼容面）；
> 3. Peewee 等轻量 ORM 作为低成本冒烟（可选）。
>
> 关联文档：[语言规范](语言规范.md)、[内存管理](内存管理.md)、[精确根与safepoint](精确根与safepoint.md)、
> [DB-API设计](DB-API设计.md)、[移动式分代GC_2026-12-06](移动式分代GC_2026-12-06.md)、
> [虚拟机架构优化分析_2026-12-05](虚拟机架构优化分析_2026-12-05.md)。

---

## 1. 背景与目标

### 1.1 为什么现在做

引擎已具备 ORM 需要的大部分“语言骨架”：

- C3 多继承、`metaclass`、`__init_subclass__`、`super()`、类体/类字典；
- `__getattr__` / `__setattr__` / `__delattr__`（实例级，`ed9b79f`）；
- 运算符/比较/位运算/迭代/`__bool__`/上下文管理/`async with`/`async for`/`__await__`；
- `__class_getitem__`、PEP 649 惰性注解、`dataclasses`、`enum`、`typing`（部分内省）；
- `weakref`、`copy`、`inspect`、`logging`；
- DB 侧已有 `sqlite3`、`mariadb`、`psycopg` 三条驱动与 `dbapi` 公共层。

真正的缺口集中在**属性协议、对象默认协议、异常模型、运行期上下文、DB-API 细节**五块，
其中属性协议是 ORM 的“心脏”：Django 的 `DeferredAttribute`、SQLAlchemy 的
`InstrumentedAttribute`、以及两者共用的 `functools.cached_property` 全部依赖
`__get__`/`__set__`/`__delete__`/`__set_name__`。

同时引擎现有的属性快速路径（`pyl_lookup_attr` 值缓存、`SETFIELD` 的 shape/slot IC）
是在“没有通用描述符”的前提下优化的；若直接补描述符而不改 IC，会出现
“IC 命中绕过 `__get__`/`__set__`”的语义错误。因此这轮必须**架构级**处理，
不能只补四个 dunder。

### 1.2 目标

1. 让“声明式模型类”在语言层成立：类创建期收集字段/描述符，实例属性读写走描述符协议，
   实例状态（`__dict__`/身份映射）可被框架可靠观察。
2. 非描述符代码路径**性能不退化**（属性读写目标 ≤1% 回归，见 §11）。
3. 属性协议、类型元数据、IC 失效、实例存储四者结构统一，删除历史特判与重复分支。
4. 建立可度量的 ORM 兼容矩阵与冒烟测试，而不是“看起来支持”。

### 1.3 非目标（本阶段明确不做）

- pickle（`__reduce__`/`__getstate__`/`__setstate__`）——本仓既有裁定不做；
  ORM 的模型/会话 pickle 能力直接标记“不支持”。
- 完整 `__slots__` 语义（仅保证 `__dict__` 存在性与可写性；`__slots__` 内存优化暂不做）。
- `__bases__` 赋值、完整 `__getattribute__` 重载（列入 P2，见 §15）。
- 跨 VM 共享对象的线程安全（本仓多 VM 模型不共享对象；锁只做 API 兼容）。
- SQLAlchemy/Django 的 C 扩展加速路径。

---

## 2. 现状与问题清单

### 2.1 属性协议相关（核心）

| 位置 | 现状 | 问题 |
|---|---|---|
| `src/core/object.cpp:2783` `pyl_lookup_attr` | 快速路径：类字典取值→`pyl_is_descr_obj`→实例字典→值缓存 kind2 | 只认 property/classmethod/staticmethod；kind2 会把描述符对象当普通值缓存 |
| `src/core/object.cpp:2938` `pyl_trygetattr` | `getattr(x,n,default)`/`??.` 的三参读取 | 无通用 `__get__` 分支 |
| `src/core/object.cpp:3752` `pyl_getattr` | 实例/类型/函数/模块全量读取 | 无通用 `__get__`；`__class__` 恒返回 `in->type`，不可覆写 |
| `src/core/object.cpp:2857` `super_getattr` | 沿 MRO 绑定函数/native/property | 无通用描述符分支 |
| `src/core/object.cpp:4353` `pyl_setattr` | 自定义 `__setattr__`→shape/attrs 写 | 无数据描述符 `__set__` 优先；无 `TF_MAYBE_DATA_DESCR` 级别的快路径让路 |
| `pyl_delattr` | 实例/类属性删除 | 无 `__delete__`；数据描述符无删除钩子时应报 AttributeError |
| `src/core/object.cpp:2691` `descr_as_wrapper` | 只识别 `T_WRAPPER` 与三类型载荷子类 | 是历史特判，无法扩展 |
| `src/core/object.cpp:4043` `T_BOUND` 属性 | 只暴露 `__self__`/`__func__`/名字/文档 | 绑定方法不转发函数属性（`obj.method.cache` 不可用） |
| `src/vm/vm.cpp` SETFIELD IC（约 3684–3750） | shape kind6/7 与 attr slot kind4/5 直接写 | 不查类字典，描述符类会绕过 `__set__` |

### 2.2 类型元数据与缓存

- `Type.vm_flags`（`src/pyl.h:302`）只有 `TF_HAS_NEW`/`TF_CUSTOM_SETATTR`/`TF_CUSTOM_DELATTR`/`TF_HAS_DEL`；
  没有“实例可作为描述符”的标志。
- `Type.attr_cache[8]`（`src/pyl.h:272`）是**按名字缓存属性值**的直接映射表，失效靠全局
  `vm.type_dict_epoch`；它不能承担“描述符目标缓存”（值缓存与目标缓存是两回事）。
- `Type` 本身非移动（GC 层白名单），适合放裸指针缓存；`Str` 名也非移动，适合做 name 指针键。

### 2.3 对象默认协议/异常/身份

- `object.__new__`/`object.__setattr__`/`object.__getattribute__` 的显式调用语义需逐项核定；
  已知 `super().__new__` 有既有根因（stdlib 审核遗留队列）。
- 异常 `args`、`__cause__`/`__context__`、`raise ... from`、traceback 链仍有缺口；
  ORM 大量使用 `raise X from e`、`e.args`、异常包装。
- 普通脚本实例的 weakref/回调、`__dict__` 身份稳定性需要当成契约固化（SQLAlchemy identity map 依赖）。

### 2.4 运行环境/标准库

- 无 `threading` 模块，无 `threading.local`；无 `contextvars`。
- `stdlib/asyncio.pyl` 有 Future/Task/sleep/gather/wait_for/shield/TaskGroup/streams，
  缺 `Lock`/`Event`/`Semaphore`/`Condition`/`Queue`。
- `typing` 的 `get_type_hints`/`Annotated`/`get_origin`/`get_args`/`ForwardRef` 面需按 SQLAlchemy 2.0 的实际调用核定。
- `sqlite3` 驱动（`stdlib/db/drivers/sqlite3.pyl` + `src/ext/sqlite3/sqlite_core.c`）
  需按 SQLAlchemy/Django SQLite 方言逐项对拍（见 §10）。

---

## 3. 架构决策摘要

1. **单一属性协议漏斗**：新增 `src/core/attr_protocol.cpp`，把“读/写/删/描述符标志/目标缓存”
   全部收口到 `attr_lookup`/`attr_get`/`attr_set`/`attr_del` 与 `descr_get/set/del`；
   `object.cpp` 的四处读、两处写只做薄适配。删除 `descr_as_wrapper` 的扩展点地位。
2. **类型级位标志 + epoch**：描述符能力是“值对象的类型”的属性，热路径只做
   `tt == T_INSTANCE && (type->vm_flags & MASK)` 一次位测；普通类零 MRO 查找。
3. **两层缓存**：
   - `Type.descr_cache`：按 `(type, name)` 缓存 `{descriptor, get_fn, set_fn, kind}`，供读写目标直取；
   - VM IC 新增描述符 kind：命中后经 `Type.descr_cache` 直接取目标，不重跑 MRO。
   两者统一由 `type_dict_epoch` 失效；`Type.descr_cache` 的值纳入 `gc_trav_type`。
4. **写入快路径让路**：新增惰性 `TF_MAYBE_DATA_DESCR`；置位类型才做 per-name 描述符探测，
   未置位的普通类保持现有 shape/slot IC 行为。
5. **属性存储契约化**：`__dict__` 必须是稳定可写真实 dict；ORM/描述符类允许直接走
   dict 模式（kind4/5 IC 已是成熟快路径），不再强求 shape 模式；shape 仅服务纯数据类。
6. **允许破坏旧实现**：`property`/`classmethod`/`staticmethod` 最终并入统一描述符协议
   （§4.7），删除三件套特判；`T_BOUND` 属性转发、`__class__` 覆写等历史行为按 §15 重定。
7. **性能可控**：所有优化都有 env 回退开关与 A/B 基准门槛（§11），不达标不合并。

---

## 4. 属性协议（核心设计）

### 4.1 统一模型与查找顺序

CPython `object.__getattribute__` 的语义按以下状态机落地（伪代码）：

```python
def attr_lookup(obj, name):
    t = type(obj)
    cv = type_find_attr(t, name)           # MRO 类字典查找（已有）
    if cv is MISSING:
        return obj.__dict__.get(name, MISSING)   # 字典模式/物化后
    dk = descr_kind(cv)                    # O(1)：cv 的类型位标志
    if dk & DATA:                          # 有 __set__ 或 __delete__
        return call_descr_get(cv, obj, t) if dk & GET else cv
    v = inst_dict_get(obj, name)           # 非数据描述符：实例字典优先
    if v is not MISSING:
        return v
    if dk & GET:
        return call_descr_get(cv, obj, t)
    return cv

def attr_set(obj, name, value):
    hook = type_find_attr(type(obj), "__setattr__")
    if hook is not object.__setattr__:
        return hook(obj, name, value)      # 自定义钩子最先（现状）
    cv = type_find_attr(type(obj), name)
    dk = descr_kind(cv) if cv is not MISSING else 0
    if dk & SET:
        return call_descr_set(cv, obj, value)
    if dk & DATA:                          # 只有 __delete__ 的数据描述符
        raise AttributeError(...)
    return inst_dict_set(obj, name, value)  # shape 或 dict

def attr_del(obj, name):
    # 与 attr_set 对称：dk & DELETE -> __delete__；dk & DATA 无 DELETE -> AttributeError
```

要点：

- `descr_kind(v)` = `v.tt == T_INSTANCE ? v.type->vm_flags & DESCR_MASK : 0`；
  `T_WRAPPER`/`T_FUNCTION`/`T_NATIVE`/`T_LRU` 的既有绑定行为保留为“原生描述符实现”，
  但统一从 `descr_kind` 返回（`T_FUNCTION`/`T_NATIVE` 视为只有 `__get__` 的非数据描述符）。
- 类访问（`C.x`）走同一 helper，`obj = None`，`objtype = C`；`super()` 传入实际 self 与
  “起点类之后的 MRO 视图”。
- `__get__`/`__set__` 的调用一律**显式传 self**：
  `pyl_call(f, {descr, obj, objtype}, 3)`，与 `pyl_getitem` 的 dunder 分派同型，避免构造 `T_BOUND`。
- 描述符调用是用户代码：`obj`/`descr`/`type` 全部 `PinGuard`，调用后按现地址重取
  （沿用 `pyl_getattr` 现有 `IN()` 模式）；异常只吞 `AttributeError` 的路径不变。

### 4.2 类型标志

在 `Type.vm_flags` 追加（值仅为示例，落地时按已用位顺延）：

| 位 | 名称 | 含义 |
|---|---|---|
| `1<<4` | `TF_HAS_GET` | 该类型实例可作为非数据描述符（有 `__get__`） |
| `1<<5` | `TF_HAS_SET` | 有 `__set__`（数据描述符） |
| `1<<6` | `TF_HAS_DELETE` | 有 `__delete__`（数据描述符） |
| `1<<7` | `TF_HAS_SET_NAME` | 有 `__set_name__` |
| `1<<8` | `TF_MAYBE_DATA_DESCR` | 该类型的 MRO 类字典里存在数据描述符值（保守） |
| `1<<9` | `TF_MODEL_LIKE` | 声明式模型类（走 dict 模式/描述符 IC 的策略位，见 §6） |

- `TF_HAS_*`（描述符能力）在**建类时**由 MRO 查 4 个名字得到；`Type` 新增
  `uint32_t descr_epoch`，类字典写/删时置 0，下次读取时若 `0 != vm.type_dict_epoch` 重算并缓存。
- `TF_MAYBE_DATA_DESCR` 是**保守位**：建类时扫描 MRO 各字典的值（值类型 `HAS_SET|HAS_DELETE`）
  置位；类字典变更按同一 epoch 惰性重扫（MRO 字典总属性数通常很小）。
- 读路径不需要 owner 位：直接看**值对象类型**的 `TF_HAS_*`，所以“基类后加描述符”不会漏。
- 写路径的 owner 位只用于“是否值得查 per-name 缓存”，漏判的代价是语义错误，因此必须按
  epoch 惰性重算，而不是只在建类时算一次。

### 4.3 `Type.descr_cache`（按名缓存描述符目标）

```c++
struct DescrCacheEntry {
  Str*  name;       // 非移动字符串，空槽为 nullptr
  Value descr;      // 描述符对象（GC 引用）
  Value get_fn;     // __get__ 目标（VAL_UNDEF=无）
  Value set_fn;     // __set__ 目标（VAL_UNDEF=无）
  Value del_fn;     // __delete__ 目标（VAL_UNDEF=无）
  uint32_t epoch;   // 填表时的 vm.type_dict_epoch
  uint8_t  kind;    // 0=负缓存 1=非数据 2=数据
  uint8_t  pad[3];
};
// Type 追加：DescrCacheEntry descr_cache[8]; uint32_t descr_epoch; uint32_t descr_scan_epoch;
```

- 直接映射：`slot = (name_hash >> k) & 7`；命中条件 `name 指针相等 && epoch == type_dict_epoch`。
- 负缓存（kind=0）用于“该名字没有描述符”，避免每次写都 `type_find_attr`。
- 任何类字典写/删（`type_setattr_default`/`type_delattr_default`/`__annotations__` 缓存点）
  已递增 `vm.type_dict_epoch`；`descr_cache` 与 `TF_MAYBE_DATA_DESCR` 一起自然失效。
- GC：`gc_trav_type` 追加遍历 `descr_cache[i].{descr,get_fn,set_fn,del_fn}`；
  `Type` 非移动，缓存条目本身不搬迁。
- 大小 8 与现有 `attr_cache` 对齐；若实测冲突率高，再加一级（16）或按名字哈希的 2-way。

### 4.4 读路径改造点

| 位置 | 改动 |
|---|---|
| `pyl_lookup_attr`（2783） | `pyl_is_descr_obj(cv)` 内联为 `descr_kind(cv) != 0`；数据描述符在实例字典检查**之前**返回 3（慢路径）；普通值路径不变 |
| `pyl_getattr`（3752） | property 三分支后加通用 `descr_get` 分支；实例字典顺序按 §4.1 |
| `pyl_trygetattr`（2938） | 同上；仅 `AttributeError` 视为未命中 |
| `super_getattr`（2857） | 在函数/native 绑定前插入 `descr_kind` 分支；`self_v` 作为 obj |
| `pyl_getattr(T_TYPE)` | 类访问：`objtype = 该类`、`obj = None`；描述符 `__get__` 返回值 |
| 实例 `__class__` | 本阶段保持恒返回 `in->type`；覆写支持列 §15 P2 |

IC 结论：**读 IC 只缓存非描述符值**。描述符值在 `pyl_lookup_attr` 返回 3，天然不进入 kind2；
后续 §4.8 再为描述符加专用 kind，避免每次慢路径从头 `type_find_attr`。

### 4.5 写/删路径改造点

1. `pyl_setattr` 实例分支：
   - 自定义 `__setattr__` 优先（行为不变）；
   - 否则按 §4.1 的 `attr_set` 顺序：`TF_MAYBE_DATA_DESCR` 位测 → per-name `descr_cache`
     → 数据描述符 `__set__` / 无 setter 报错 → 实例字典/shape 写。
2. `pyl_delattr` 对称：`__delete__` 优先；数据描述符无 `__delete__` → AttributeError；
   非数据描述符/普通类属性走现有实例字典删除。
3. `SETFIELD`/`SETFIELD_SLOT` IC 命中条件增加 `!(type->vm_flags & TF_MAYBE_DATA_DESCR)`；
   位为 0 的类型完全保持现有快路径。位为 1 的类型进入慢路径后由 `descr_cache` 吸收后续查找。
4. `object.__setattr__`/`object.__delattr__` 显式调用绕过自定义钩子但仍执行数据描述符优先
   （与 CPython `object.__setattr__` 一致），ORMs 用它写 `_sa_instance_state` 一类内部属性。
5. shape 快速模式：描述符类的实例建议直接 dict 模式（`TF_MODEL_LIKE`，§6）；
   未物化 shape 实例遇到数据描述符时先物化，再按 §4.1 执行。

### 4.6 类创建流水线与 `__set_name__`

统一在共享建类实现（脚本 `class`、`type(name,bases,dict)`、元类最终 `type.__new__` 都经过它）：

1. 建立类对象、类字典、MRO；
2. 计算 `TF_HAS_GET/SET/DELETE/SET_NAME`（MRO 查 4 个名字）与 `TF_MAYBE_DATA_DESCR`（值扫描）；
3. 收集本类字典中所有“值对象类型带 `TF_HAS_SET_NAME`”的 `(name, value)`；
4. 按 CPython 顺序执行 `value.__set_name__(cls, name)`；异常原样上抛；
5. 执行 `__init_subclass__(**kw)`（关键字参数透传）；
6. 可选（P2）：`__prepare__` 命名空间钩子。

约束：

- 只扫**本类字典**，不扫继承来的描述符；`type_setattr` 后不补调 `__set_name__`。
- 允许破坏旧行为：不再需要“无 `__set_name__` 的降级路径”；上层库（如 `cachedmethod`）
  可以直接依赖标准描述符协议，删除此前规划的 property 侧表绕行方案。
- 建类成本：每个属性值一次 `tt == T_INSTANCE` + 位测；对普通类可忽略。
  实测建类回归 >5% 时，用 `TF_MAYBE_SET_NAME` 预筛（先扫 bases 的同类标志）。

### 4.7 统一 property / classmethod / staticmethod（结构性清理，P4）

现状 `T_WRAPPER` 在四个读路径、`setattro` 钩子绑定、`super`、类访问里各有一套特判。
在通用协议稳定后：

- 把三件套改成“原生描述符实现”：`descr_kind` 对 `T_WRAPPER` 返回 `GET`（property 另加 `SET`/`DELETE`
  当 setter/deleter 存在），`descr_get/set/del` 直接读 `Wrapper.a/b/c`；
- 删除 `descr_as_wrapper`、`pyl_is_descr_obj` 与各路径的 property 分支（约 5 处）；
- `property` 子类的 `__get__` 覆写：统一协议天然支持（顺带修掉文档里的“引擎无完整描述符协议”偏差）；
- 破坏性变更：`T_WRAPPER` 不再是“特殊分派对象”，只作为原生描述符的载荷；`pyl.h` 内部 API 重排。

收益：属性协议只剩一条路径，IC 与缓存只需服务一套语义；后续 `__getattribute__` 也可复用。

### 4.8 描述符 IC（性能收口）

在 §4.3 的 `Type.descr_cache` 之上加 VM IC：

- 新增 `IC_KIND_DESCR_GET` / `IC_KIND_DESCR_SET`；槽内保存：
  `key1 = Type uid`（防 Type 回收/地址复用）、`key2 = name*`、`aux = descr_cache 槽号`、
  `ver1 = type_dict_epoch`、`val = get_fn/set_fn`（或直接指向 cache 槽）。
- 命中：`type uid + name 指针 + epoch` 三重校验后，直接 `pyl_call(val, {descr, obj, objtype})`；
  不再 `type_find_attr`。
- 失效：任何类字典变更递增 `type_dict_epoch`，IC 槽自然作废；Type 回收时 IC 由现有
  `ic_epoch/uid` 机制兜底（与 kind6/7 的 Type 指纹同型）。
- 目标：ORM 模型一次属性读 = 一次 IC 校验 + 一次用户 `__get__` 调用；
  与“每次 MRO 查找 + hash + 建 Bound”相比是数量级差异。
- 回退：`PYLUA_NO_DESCR_IC=1` 时退回 §4.4 的慢路径（正确但慢），用于 A/B 与线上排障。

---

## 5. 实例存储策略

### 5.1 契约

- `obj.__dict__` 是**稳定、可写、可观察**的真实 `dict`；
  `vars(obj)`、`obj.__dict__[k] = v`、`del obj.__dict__[k]` 与普通属性读写互通。
- shape 快速模式在首次 `__dict__`/动态属性时物化；物化后 dict 身份不再变化。
- 数据描述符优先于 `__dict__`；非数据描述符低于 `__dict__`（§4.1）。

### 5.2 模式选择

| 类形态 | 存储模式 | 理由 |
|---|---|---|
| 纯数据类、字段名静态可判、无描述符 | shape 槽（现状） | 内存/速度最佳 |
| 带数据描述符、声明式模型、动态同名属性 | dict 模式（`TF_MODEL_LIKE`） | 描述符是主路径，shape 物化会拖慢并破坏“属性→描述符”的直觉 |
| 带 `__getattr__`/动态属性 | dict 模式 | 属性名不可静态枚举 |

- `TF_MODEL_LIKE` 在建类时判定：本类/基类字典存在 `TF_HAS_SET` 描述符值、
  或类定义了 `__getattr__`、或 `__dict__` 被框架访问（运行期升级位）。
- 运行期升级：实例在 shape 模式下首次写 `__dict__`/动态名 → 物化并给类型置 `TF_MODEL_LIKE`
  （只影响后续新实例；已物化实例保持正确性）。
- 不追求“shape + `__dict__` 双写”混合模式：复杂度高、收益不确定；dict 模式已有
  kind4/5 的 per-instance attr slot IC，ORM 热路径可接受。

---

## 6. 对象默认协议、异常、weakref

### 6.1 `object` 默认方法

- 补齐并固化：`object.__new__`、`object.__setattr__`、`object.__delattr__`、
  `object.__getattribute__`（至少“默认实现可通过显式调用获得”）。
- 修 `super().__new__` 既有根因；`__new__`/`__init__` 的返回值校验按 CPython。
- `object.__setattr__` 必须绕过自定义 `__setattr__` 但仍执行数据描述符；
  `object.__getattribute__` 执行完整 §4.1 顺序（不触发 `__getattr__`）。
- 破坏性变更：允许 `object.__getattribute__` 与默认属性路径共享同一实现，
  不再保留“只走部分协议”的旧捷径。

### 6.2 异常模型

ORM 依赖的异常能力按优先级：

1. `BaseException.args` 可读写、构造器接受任意参数、`str(e)` 对多参的格式化；
2. `raise X from e` 设置 `__cause__` 并抑制 `__context__`；
3. 异常处理中抛出新异常自动设置 `__context__`；
4. traceback 帧链可被 `traceback` 模块读取（现有调试体系可复用）；
5. 原生 `pyl_error` 路径统一走“构造真实异常实例 + args”，不再只拼 message 字符串。

这会让 `except DBAPIError as e: raise MyError(...) from e` 一类 ORM 样板代码成立。

### 6.3 weakref 与身份映射

- 所有 `T_INSTANCE`（含 shape 模式）必须可被 `weakref.ref` 引用并支持回调；
  回调执行时机/顺序按现有 GC 的弱引用处理，补“实例回收 → 回调 → identity map 清理”回归。
- `weakref.WeakValueDictionary`/`WeakKeyDictionary` 若缺失，按 SQLAlchemy identity map 的使用面补齐。
- `__slots__` 暂不做内存优化，但需保证“类声明了 `__slots__` 时 `__dict__` 语义”与 CPython 一致，
  避免框架用 `hasattr(obj,'__dict__')` 分支时走错路径（列为 P2，见 §15）。

---

## 7. 运行环境兼容层

### 7.1 `threading.local` / 锁

本仓是“多 VM 线程对象隔离”模型，无共享内存；但大量库在导入期就 `import threading`。

- 新增 `stdlib/threading.pyl` 兼容层：`local`（per-VM 字典）、`RLock`/`Lock`（惰性上下文管理器，
  同 VM 内可重入，不阻塞）、`Condition`/`Event`（同 VM 内语义，跨 VM 不保证）、
  `current_thread`/`get_ident`（每 VM 一个稳定 id）、`Thread` 转发 `threads` 模块。
- 明确文档：这些锁只保证 API 形状与单 VM 语义，**不提供跨 VM 互斥**；需要跨线程请用 `threads` 消息传递。
- ORM 的连接池/scoped session 在单 VM 内可按 CPython 语义工作。

### 7.2 `contextvars`

- 新增 `stdlib/contextvars.pyl`：`ContextVar`（get/set/reset/token）、`copy_context`、`Context`。
- `asyncio.Task` 在创建时复制当前 context，`__step`/`__wakeup` 期间切换；`run`/`to_thread` 语义按需。
- 目标：SQLAlchemy async、asgiref Local（Django async）能拿到“协程隔离”的上下文。

### 7.3 asyncio 原语

在 `stdlib/asyncio.pyl` 补：

- `Lock`、`Event`、`Semaphore`/`BoundedSemaphore`、`Condition`、`Queue`（含 `put_nowait`/`get_nowait`/`join`）；
- `current_task`/`all_tasks`、`Task.get_name/set_name`、`asyncio.timeout`（若目标 ORM 需要）；
- 全部基于现有 Future/Task 实现，不新增原生机制；先保证 `async with lock:` 与取消语义正确。

---

## 8. typing 与注解

SQLAlchemy 2.0 声明式映射的典型写法：

```python
class Base(DeclarativeBase):
    id: Mapped[int] = mapped_column(primary_key=True)
```

依赖面：

- 类 `__annotations__`（PEP 649 惰性求值）可读、可 `get_type_hints(cls)` 解析；
- `Mapped[int]` → `__class_getitem__`（已有）；
- `typing.get_origin/get_args`、`Annotated[...]`、`ClassVar`、`ForwardRef`、`Optional`/`|`；
- `dataclasses.dataclass`/`fields`/`MISSING`、`dataclass_transform`（部分库使用）；
- `inspect.signature`/`getmembers`（已有，补齐边界）。

落地方式：以“SQLAlchemy 声明式实际调用面”为清单逐项对拍，不做完整 CPython typing 仿真。
`typing.get_type_hints` 的字符串注解解析、模块全局/类命名空间查找是最容易出问题的一块，单列用例。

---

## 9. DB-API 与方言层（独立工作流）

### 9.1 目标

先把 `sqlite3` 补到能支撑 SQLAlchemy/Django 的 SQLite 方言；mariadb/psycopg 方言放第二阶段。
驱动仍走现有 `.pil` 原生 + 脚本前端分层，**不为 ORM 在驱动内加特判**；缺的能力补在公共层/前端。

### 9.2 兼容矩阵（按方言实际调用面逐项核定）

| 面 | 需要项 |
|---|---|
| 模块常量 | `apilevel`、`threadsafety`、`paramstyle`、`sqlite_version(_info)`、`version(_info)` |
| 连接 | `cursor()`、`execute/executemany`、`commit/rollback/close`、`in_transaction`、`isolation_level`、`autocommit`、`check_same_thread`、`create_function/create_aggregate`、`set_authorizer`、`set_progress_handler` |
| 游标 | `execute/executemany`、`fetchone/many/all`、`arraysize`、`description`（7 元组+类型码）、`rowcount`、`lastrowid`、`close`、迭代 |
| 行工厂 | `Row`、`connection.row_factory`、`cursor.row_factory`、按名/按位访问 |
| 类型适配 | `PARSE_DECLTYPES`、`PARSE_COLNAMES`、`detect_types`、`register_adapter`/`register_converter`、`Binary`、`text_factory`、bytes/str 映射 |
| 事务 | 自动提交/显式事务、保存点（SQL 层由 ORM 发）、嵌套/回滚、`OperationalError` 映射 |
| 异常 | `Warning`、`Error`、`InterfaceError`、`DatabaseError`、`DataError`、`OperationalError`、`IntegrityError`、`InternalError`、`ProgrammingError`、`NotSupportedError` 层级与 args |
| 并发 | 连接线程亲和、`check_same_thread=False`、池化兼容（close 幂等/可重入） |

### 9.3 方言冒烟

- SQLAlchemy：`create_engine("sqlite://")`、`MetaData.create_all`、CRUD、relationship、事务回滚、
  `Session` 身份映射、`select()` 表达式（触发描述符+运算符）。
- Django：`DatabaseWrapper` 连接、`migrate` 最小 app、`Model.objects.create/get/filter`、
  `transaction.atomic`、`select_related`（触发 QuerySet 协议与 JOIN）。
- 冒烟脚本放 `tests/orm/`，不混入 `tests/suite` 的 stdout golden；失败项输出兼容矩阵缺口表。

> 说明：SQLAlchemy/Django 全量源码远超本仓 `stdlib` 面，冒烟以“vendored 最小子集/纯 Python 路径”
> 为起点；被缺失 stdlib 卡住时，把缺口并入 §9.2 或 §8，而不是在 ORM 代码里打补丁。

---

## 10. 性能模型与预算

### 10.1 成本分解

| 场景 | 目标成本 |
|---|---|
| 普通类属性读 | 现状 + 1 次 `T_INSTANCE` 位测（≤1% 回归） |
| 普通类属性写 | 现状 + 1 次 `TF_MAYBE_DATA_DESCR` 位测（≤1%） |
| 普通类建类 | + O(属性数) 次 `tt` 位测（≤5%） |
| 描述符类属性读（IC 命中） | 1 次 Type/name/epoch 校验 + 1 次 `__get__` 调用 |
| 描述符类属性写（IC 命中） | 1 次校验 + 1 次 `__set__` 调用 |
| 描述符类属性读（IC 未命中） | `type_find_attr` + descr_cache 填充 + 调用（一次性） |
| `__set_name__` | 仅建类，O(本类属性数) |

### 10.2 基准与门槛

新增/复用基准（`benchmarks/`）：

- `bench_attr_plain`：普通实例读写（GETFIELD/SETFIELD/SELF）——回归 >1% 拒绝合并；
- `bench_attr_descr`：Django/SQLAlchemy 风格字段描述符读写——目标 ≤1.3× 普通属性（IC 开启）；
- `bench_class_create`：建类含 `__set_name__` 扫描——回归 >5% 拒绝；
- `bench_model_like`：声明式模型 CRUD 热路径（含 `__dict__` 物化）——与基线对比并记录；
- `bench_exception`：`raise ... from`/args 构造——不劣于现状。

所有基准跑 3 次取中位数，记录 p50/p99；基线固定在 Phase 0 的 HEAD。

### 10.3 可观测性

- debug/apicheck 构建新增计数器：descr_cache 命中/未命中、`TF_MAYBE_DATA_DESCR` 慢路径次数、
  IC 描述符命中率、`__set_name__` 调用数；
- `PYLUA_NO_DESCR_IC=1`、`PYLUA_NO_DESCR_FAST=1`、`PYLUA_LEGACY_DESCR=1` 三档回退开关，
  用于 A/B、二分与线上排障。

---

## 11. 分阶段路线

> 工时按熟手估算，含测试/门禁/文档；阶段之间不并行修改同一模块（§14 风险）。

| 阶段 | 内容 | 退出标准 | 估算 |
|---|---|---|---|
| **P0 基线** | 兼容矩阵、基准脚本、Phase 0 HEAD 数据、`tests/orm/` 骨架 | 矩阵与基线入库；现有 suite/tests 全绿 | 2–3 人日 |
| **P1 描述符读 + 标志 + `__set_name__`** | §4.1/4.2/4.3/4.4/4.6；先不碰写路径 | 描述符读矩阵通过；`bench_attr_plain` ≤1%；无描述符类全绿 | 5–8 人日 |
| **P2 写/删 + 对象协议 + 异常** | §4.5；§6.1/6.2；SETFIELD IC 守卫 | 写/删矩阵、`super().__new__`、`args/cause` 用例通过；`bench_attr_plain` 写 ≤1% | 5–8 人日 |
| **P3 描述符 IC + 存储策略 + weakref** | §4.8；§5；§6.3 | `bench_attr_descr` ≤1.3×；GC_STRESS/MOVE_CHECK 全绿；identity map 回归 | 4–6 人日 |
| **P4 类创建统一 + 三件套并入协议** | §4.6 收尾；§4.7；删除 `descr_as_wrapper` | 全量 suite/tests 适配破坏性变更后全绿；无三件套特判残留 | 3–5 人日 |
| **P5 运行环境层** | `threading` 兼容、`contextvars`、asyncio 原语 | SQLAlchemy async/session 冒烟；取消/锁语义用例 | 4–6 人日 |
| **P6 typing/注解** | §8 清单逐项 | `get_type_hints(Mapped)`、Annotated/ForwardRef 用例 | 3–5 人日 |
| **P7 DB-API/方言** | §9 矩阵；sqlite3 优先 | SQLAlchemy CRUD/关系/事务冒烟；Django migrate+filters 冒烟 | 6–10 人日 |
| **P8 加固/性能/文档** | 全量门禁、基准复测、文档、已知问题 | 所有门槛达标；文档与兼容矩阵更新 | 3–5 人日 |

合计约 **35–56 人日**。P1–P3 是硬串行；P5/P6/P7 可在 P3 后并行，但 DB-API 与 typing 的冒烟依赖 P1–P4。

---

## 12. 测试与门禁

### 12.1 用例矩阵（新增 suite，编号从 700 之后顺延）

| 组 | 用例 |
|---|---|
| 描述符读 | 数据/非数据 × 实例字典有无 × 类访问 × `super()` × 三参 `getattr` |
| 描述符写/删 | `__set__`/`__delete__`、只有一半、异常、AttributeError 文案 |
| `__set_name__` | 顺序、异常传播、继承不重调、动态改类不补调、与 `__init_subclass__` 次序 |
| 缓存失效 | 类字典增删改后 descr_cache/IC 失效；基类后加描述符；同名冲突 |
| 内存/搬迁 | 描述符内 `gc.collect()`、`PYLUA_GC_MOVE_CHECK=1`、`GC_STRESS=1` 定点跑 |
| 对象协议 | `object.__new__/__setattr__/__getattribute__`、`super().__new__` |
| 异常 | `args`、`from`、`__context__`、traceback |
| 存储 | `__dict__` 身份/写透、shape→dict 物化、模型类策略 |
| weakref | identity map、回调时机、实例回收 |
| 环境 | `threading.local`、`contextvars` 协程隔离、Lock/Event/Queue |
| DB-API | 矩阵逐项 + SQLAlchemy/Django 冒烟 |

### 12.2 门禁

- `build.sh release` → `build/tests` → `build/pylua --test-suite tests/suite`；
- `build.sh apicheck` + `PYLUA_GC_MOVE_CHECK=1` 跑同一套；
- 定点 `GC_STRESS=1`（跳过已知 `plc_closure_roundtrip` 既有缺陷）；
- `build.sh check`（trav_check/ptr_hygiene/env 转码）：新增 `DescrCacheEntry` 的 GC 遍历、
  裸指针跨重入纪律必须过；
- 基准门槛（§10.2）+ 兼容矩阵冒烟结果入库。

---

## 13. 风险与回退

| 风险 | 影响 | 对策 |
|---|---|---|
| 标志/缓存陈旧 | 描述符被 IC/负缓存绕过 | 所有类字典变更统一递增 `type_dict_epoch`；`descr_cache` 条目带 epoch；基类后加描述符用例 |
| `TF_MAYBE_DATA_DESCR` 漏判 | 写路径错误直写实例字典 | 保守判定 + epoch 惰性重扫；用例覆盖继承/动态改类 |
| 描述符调用期搬迁 | UAF | `PinGuard` + 调用后重取；MOVE_CHECK/GC_STRESS |
| shape 模式与 `__dict__` 不一致 | ORM 状态错乱 | 明确契约 §5.1；模型类直接 dict 模式；物化后身份稳定 |
| `__set_name__` 顺序/异常 | 框架初始化错乱 | 建类流水线单点实现；与 `__init_subclass__` 次序用例 |
| weakref 回调与 GC 顺序 | identity map 悬挂 | 与现有弱引用机制合并设计；回调期禁分配/禁重入 |
| DB-API 面蔓延 | 工期失控 | 以方言实际调用面为清单；超出项进“已知缺口”，不在驱动打补丁 |
| 破坏性变更 | stdlib/suite 大面积红 | 阶段化：P1–P3 保留旧路径开关，P4 一次性删特判并适配全量用例 |
| 性能回退 | 普通代码变慢 | 基准门槛/回退 env；不达标不合并 |

回退开关：

- `PYLUA_LEGACY_DESCR=1`：P1–P4 期间强制旧属性路径（仅过渡期，P4 后删除）；
- `PYLUA_NO_DESCR_IC=1`：关闭描述符 IC；
- `PYLUA_NO_DESCR_FAST=1`：关闭所有描述符快路径（语义正确、性能退化）；
- `PYLUA_NO_MODEL_DICT=1`：禁止运行时升级 `TF_MODEL_LIKE`（排障用）。

---

## 14. 兼容性取舍与破坏性变更

### 14.1 明确不做

- pickle/`__reduce__`/`__getstate__`/`__setstate__` 的通用支持；
- 完整 `__slots__` 内存优化与 `__slots__` 类无 `__dict__` 的精确语义（P2 评估）；
- `__bases__` 赋值、`__mro_entries__`（P2）；
- `__getattribute__` 重载（P2，若有明确 ORM 依赖再做）；
- 跨 VM 共享对象的锁与线程安全；
- SQLAlchemy/Django 的 C 加速扩展路径；
- 完整 CPython typing 仿真（只覆盖 ORM 实际调用面）。

### 14.2 允许的破坏性变更（P4 一次性）

1. 删除 `descr_as_wrapper`/`pyl_is_descr_obj` 与所有 property 三分支特判；
2. `T_WRAPPER` 降为原生描述符载荷，不再参与特殊分派；
3. `Type` 布局新增缓存字段（内部结构，无 ABI 承诺；`.pil` 插件不直接触碰 Type 布局）；
4. `pyl_getattr`/`pyl_setattr` 等内部 API 的“部分协议”行为改变；不提供旧语义兼容层；
5. 上层库（cachetools 的 `cachedmethod`）改为直接依赖标准 `__get__`，删除 property 侧表方案；
   该项与 `pyonlua-cachetools-round` 计划联动。

### 14.3 开放问题（落地前需拍板）

- `__get__` 的 `objtype` 在 `super()`/类访问/元类访问下的精确取值；
- `object.__getattribute__` 是否暴露给脚本（或仅内部共享实现）；
- `TF_MODEL_LIKE` 的判定阈值（描述符数量/是否含 `__getattr__`）与运行期升级策略；
- 描述符 IC 的槽位编码（`val` 直存 get_fn vs 指向 descr_cache 槽）与 L1/L2 容量；
- `__set_name__` 失败时的异常包装（CPython 3.12+ 的 cause 语义）；
- DB-API 方言第二阶段（mariadb/psycopg）是否在本计划内；
- 是否引入 `PYLUA_*` 之外的编译期开关（APICHECK 下的协议断言）。

---

## 15. 交付物清单

- `src/core/attr_protocol.cpp`（新）：统一属性协议、`descr_kind`、`descr_get/set/del`；
- `src/core/object.cpp`：读/写/删路径改为薄适配，删除三件套特判（P4）；
- `src/vm/vm.cpp`：GETFIELD/SETFIELD IC 守卫与描述符 IC；
- `src/pyl.h`：`Type` 新字段、`vm_flags` 新位、`DescrCacheEntry`；
- `src/runtime/runtime.cpp`：建类流水线（标志计算、`__set_name__`、`__init_subclass__` 次序）；
- 异常模型/`object` 默认协议：按 P2 落点分散在 `src/core/object.cpp`/`src/runtime/runtime.cpp`；
- `stdlib/threading.pyl`、`stdlib/contextvars.pyl`、`stdlib/asyncio.pyl` 增量；
- `stdlib/db/*` 与 `src/ext/sqlite3/*`：DB-API 矩阵补齐；
- `tests/suite/7xx_*.pyl/.out`：§12.1 用例矩阵；
- `tests/orm/`：SQLAlchemy/Django 冒烟脚本与兼容矩阵输出；
- `benchmarks/bench_attr_*.pyl`：§10.2 基准；
- 文档：本文件 + `docs/已知问题.md` 更新 + `docs/DB-API设计.md` 缺口表。
