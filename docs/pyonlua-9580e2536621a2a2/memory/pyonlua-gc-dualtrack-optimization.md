---
name: pyonlua-gc-dualtrack-optimization
description: GC双轨优化①②③全交付（③=TypeTag注册表驱动mark/free,2026-11-20收官,11-21复核代码确认）+PYLUA_GC_GUARD护栏+guard阴阳性双验；实施教训四条
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

GC 双轨优化 ①②档于 2026-11-20 交付（guard=0 下 suite 49/49 + 单测 148/148 + stress 全绿）：

**已落**：
- **①**：删 `free1(co->gen_args)` 越权释放存量（List 归 sweep 统一回收）+ free_payload 头契约碑"只准释放 alloc_fn 裸资源，禁止碰 GCObject*"
- **②**：释放收敛 `gc_pf_free` 单一通道；`PYLUA_GC_GUARD=1` 护栏 = 回收周期入口全链地址快照（裸数组 alloc_fn 托管）+ free1 手写二分查（O(log n)）+ 命中 abort 区分活对象越权/死地址双释放。**全清场景（gc_free_all/vm_destroy）屏蔽护栏**（假阳性无意义）；**vm_destroy 内联第三份 free 循环并入 gc_free_all**（消灭重复入口）；gc_free_all 先摘链头再回收
- **③（TypeTag 注册表驱动 mark/free）已交付（2026-11-20 收官）**：集中式裁定（用户选"集中式"，属主 TU 迁移留作零风险后续）——20 traverse + 9 free 小函数自 switch 逐字抽取留 gc.cpp，`gc_register_type(tt,name,trav,free)` 公开 API + `gc_register_builtins()` 全 29 tag 显式注册（标量注册共享 no-op）+ gc_alloc 入口 magic static 惰性初始化；**漏注册/越界 abort 契约**（含 tag 名打印）+ `gc_registry_missing` 单测（147 基数）+ `PYLUA_GC_POISON=1` 投毒工具 + abort 内置法证。验收：非 stress suite 50/50 + 单测 147/147 + guard=1 与 guard×stress 全绿 + 双 repro 干净 + 阳性验证（注销 T_DICT free → abort 指认 tt=2 dict）+ stress 计时持平（6.0-6.2s）。**交付副产物：显形存量栈协议洞族 → [[pyonlua-gc-stack-holes]]（三洞定位+红灯单列独立轮）**

**guard 阴性/阳性双验通过（观察项已证伪撤销）**：guard=1 协程 200 生成器 + 3000 容器 + guard×stress 全绿；植入违规（free1(o)）立即命中 abort 并准确分类（tt + LIVE/dead）。**曾误立"对齐敏感存量 UB 观察项"——真因是坏构建**：gc_free_all 缺 pyl.h 声明 + snapshot 缺前向声明 → 编译失败，而 **grep " error "（带空格）漏报 g++ 的 "error:"** → 多轮验证跑旧二进制形成混乱结论（`import pickle` 静默成功即旧 exe 之证）。**教训（最高优先级）：构建错误检测必须 grep "error:"；验证前看 build.sh "== OK" 行确认构建真成功。**

**实施教训（四条全实证）**：
1. **VM 由 calloc 构造——禁在 VM 内嵌 struct 用 std::vector 等非平凡成员**（零内存≠构造；push_back/sort 即崩/挂）——快照用裸数组 alloc_fn 托管
2. **护栏遍历链表的时序**：gc_free_all 原版 free 对象后不摘链头——任何"遍历 objects 链"的机制读悬空 next；先摘头再回收
3. **第三入口陷阱**：vm_destroy 内联了自己的 free_all（不走 gc.cpp）——加护栏/快照必须全量 grep 调用点，零探针输出即入口旁路之证
4. 快照护栏的语义收窄：**只保护选择性回收（sweep_full）**；全清场景一切合法死亡，护栏只产假阳性

**Why:** 手写 GC 的纪律机械化是渐进路线；护栏的价值在根除存量 UB 后才兑现。
**How to apply:** 动 GC 先跑 guard=0 全量；guard 双档全量验证通过；③启动时按 traverse 20 case/free 9 case 搬小函数+运行时注册表（漏注册 abort）。相关：[[pyonlua-v011-asyncfix]]（布局敏感同族）、[[pyonlua-v091-gc-stackresidue-fix]]。
