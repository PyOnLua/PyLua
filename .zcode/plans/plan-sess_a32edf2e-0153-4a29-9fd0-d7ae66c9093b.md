# 协程可达性回收(co_roots 弱枚举,仿 Lua grayagain 语义)

## Context

**问题**:T_COROUTINE 全部无条件挂 `gc.co_roots` 根,每轮 mark 全员标活——协程本体+栈(688B~8.4MB/个)及 `yield_value` 可达图在 VM 生命周期内永不回收。百万级用完即弃生成器 ≈656MB 泄漏;死生成器钉住任意大返回值图。

**为什么当初这样设计**:协程栈无写屏障,235 族 UAF(去龄破链头前缀不变式→挂起协程整栈失扫→栈上幼年值误收)三重补偿两次修补复发后,91acba3 改为"全员每轮无条件重扫"使该族结构上不可能。**本方案不回退这个保证**——活协程的重扫属性原样保留,只把"全员"收窄为"活者"。

**用户裁定**:未引用挂起生成器回收时**静默释放**(仿 Lua,不跑 finally/GeneratorExit),记档为与 CPython 的已知偏差。

## 已验证的设计前提(三路勘察实证)

- minor 一步 STW(gc.cpp:1221-1281);major 增量 propagate(gc_check 驱动 major_step)→ atomic(gc.cpp:1120-1128)同步清扫,**无 sweep 期变更窗口**
- `gc_free_coroutine`(gc.cpp:1806-1842)已完备:关指向本栈的 open upvalue→放栈数组→CallInfo 链归还 free_cis 池;`sweep_release` 已有 co_roots swap-remove(gc.cpp:971-975)——释放路径现成,只是不可达
- `gc_is_dying(vm,o,minor)`(gc.cpp:825-830)带显式上下文,major 档 = `色==旧白`,与 weakref 判活同一谓词同一时机(propagate 后 sweep 前)
- native 层四通道(aio/threads/serialize/插件)零协程持有面;resume 链存活靠"可达性链不变式"(被恢复方 Value 钉在恢复者可扫窗),**vm.co/prev/rf 全不是 GC 边**——拆弱后必须补显式根

## 核心改动

### 1. gc.cpp — gc_mark_roots 协程段分三档(命门)

现循环(gc.cpp:606-610)拆出,按调用点分档:

- **gc_minor(minor=true 档)**:遍历 co_roots,`status != CO_DEAD` 才 `traverse_obj(vm, co, false)`——**只遍历栈内容、不再 mark_obj_gray 本体**。理由:OLD 本体 minor 判死谓词永不成立(收不走,无需标);幼年本体由常规标记覆盖(引用边可见);栈上幼年值仍受保护(235 保证保留)。**不标本体是关键**——否则中途 minor 把不可达协程标黑,major atomic 的过滤被致盲、永远收不走
- **major_start**:完全不枚举协程(正常传播建立可达性;变更收敛点在 atomic)
- **major_atomic**:灰栈已空、标记完备。`status != CO_DEAD && !gc_is_dying(vm, co, false)` 才 `mark_obj_gray + traverse_obj`。跳过的(=不可达,含挂起/死/OLD)保持旧白 → sweep_full 收走。**"可达才重扫"落点**
- CO_DEAD 三档全跳:死亡即清字段后无可保护内容,本体活性交常规标记(被引用则活,否则收)

### 2. gc.cpp — vm.co + 恢复链显式挂根

gc_mark_roots 开头(main_co 栈扫描之后)加:`vm.co != &vm.main_co` 时对 vm.co 及 `co->prev` 链逐个 `mark_obj_gray`(跳过 main_co——非堆对象,栈已直扫)。三档全跑。把"可达性链不变式"从纪律变结构保证。

### 3. vm.cpp — 死亡即清字段(传导浪费修复)

五处 `CO_DEAD` 位点中三个真死亡出口(vm.cpp:3542 未启动 throw、3580 错误展开、3623 生成器错误、3635 正常耗尽——四处)在 `keep_adopt` 后清:`yield_value = pending_exc = resume_arg = VAL_NONE`。未启动 throw 路径已有同型范本(3536-3540)。实现时先 grep 确认死后无 yield_value 读点(3493 早退路径不读)。

### 4. 加固两处

- object.cpp:4557 `pyl_iternext` T_COROUTINE 分支补 PinGuard(对齐 T_NATITER 4548 风格,纵深防御)
- APICHECK:sweep_release/gc_free_coroutine 的 T_COROUTINE 分支加断言"被释放者 ≠ vm.co 且不在 prev 链上";检查现有 co_roots 相关断言(gc.cpp:497 水位校验等)不与新语义冲突

### 5. 测试与文档

- suite 新用例(编号实现时 `ls tests/suite` 取下一空闲,≥405;用 addtest.sh 建骨架,.out 用 CPython 3.15.2 对拍生成):
  1. 耗尽生成器 + weakref + gc.collect() → 引用死(函数作用域纪律,内存管理.md:494)
  2. **挂起即弃生成器**(next 一次后 del)+ weakref + collect → 死(新能力本体)
  3. 死而被引用的生成器不再钉住返回值图(weakref 指返回对象,collect 后死)
  4. 从未启动即弃 + weakref → 死
  5. 生成器帧上闭包 upvalue 跨回收存活(验 gc_free_coroutine 关 upvalue 路径)
  6. yield from 中途弃链 + collect 无崩溃
- 已知问题.md 新条目(本轮语义+静默释放偏差记档);内存管理.md 协程根章节改写;gc.cpp:592-605 注释块改写(235 保证的新表述:活协程每轮重扫不变,收敛点仍在 atomic)

## 关键文件

| 文件 | 改动 |
|---|---|
| src/core/gc.cpp | mark_roots 三档化、vm.co/prev 根、APICHECK 断言、注释重写 |
| src/vm/vm.cpp | 四处死亡出口清字段 |
| src/core/object.cpp | iternext 协程分支 PinGuard |
| tests/suite/新增 | 6 个回收语义用例 |
| docs/已知问题.md、docs/内存管理.md | 记档 |

## 提交切分(便于二分回退)

1. 死亡清字段+用例 3(独立可交付,单独安全)
2. 弱枚举主体(1/2/4 档+根+断言+PinGuard+用例 1/2/4/5/6)
3. 文档

## 验证门禁(全矩阵)

- `bash build.sh release` + `bash build.sh apicheck` 双档编译(注意 qb.sh 陈旧二进制坑,PoC 无变化先比 mtime)
- 套件全量 ×2 档:`bash build/tmp/suite.sh build/pylua.exe`(现 257,JOBS=6)
- 单测:`./build/tests.exe`(421)
- **235 放大器回归**(本方案最高风险面):235_asyncnet/291_gc_age/新用例 加 `import gc; gc.set_threshold(25,100000)` 前缀各 ×8(已知问题.md:477 协议)
- `PYLUA_GC_STRESS=1` 套件全量;`PYLUA_GC_POISON=1` 跑协程密集子集(235/291/277/070/新用例)
- `bash build.sh check`(静态门禁,trav_check 对 gc.cpp 的规则须全绿)
- 291_gc_age(挂起存活回归锁)必须保持绿

## 风险与回退

- 最大风险 = 活协程重扫属性被意外收窄(235 复活)——三档设计里 minor 遍历面与今天完全一致(仅少标本体)、atomic 过滤只作用于标记完备后的不可达者;放大器+stress+poison 三面显影
- 回退 = 按提交 revert,提交 1 与主体解耦可独立保留