---
name: pyonlua-stl-conv-plan
description: STL容器Conv特化(vector/map/optional/pair·tuple)方案已勘察呈报，用户保留实施决定权——四开关待拍板；含Engine多参GC窗口存量隐患发现
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b2edfe1f-60a7-46d7-b35e-794d48762e60
---

STL↔脚本值 Conv 特化轮（2026-11-21，**仅勘察+方案呈报，未实施**——用户明确"列出方案，我来决定实施哪些"，AskUserQuestion 面板被关闭，等文本拍板）。背景见[[pyonlua-v013-embed-kit]]。

**目标**（用户原话）：极薄、完全收口在 src/host/pylua_api.h、零 VM 改动——vector<T>↔list、map/unordered_map<K,V>↔dict、optional<T>↔T|None、pair/tuple↔tuple，模板递归嵌套天然支持。

**勘察结论（均已实证，勿重查）**：
- 零 VM 改动成立：list_push/dict_set 扩容走裸 vm.alloc_fn（无 GC 触发点）；pyl_new_list/dict/tuple/set 全公开；pyl_new_tuple memcpy 复制 items；dict 死槽= k==VAL_UNDEF（空/墓碑同判）；set 族 API 现成（pyl_new_set/set_add/set_has）
- to 方向 GC 纪律：容器填装期 gc_pin 挂根、dict 键在值转换期间短 pin——权威先例 json_from_yy（stdlib.cpp:914）与 rd_sample（stdlib.cpp:233）完全同型；from 方向零 VM 分配→无需 pin
- 🔴勘察发现存量隐患：Engine::call*/try_call*/call_async* 实参打包 `{Conv<Args>::to(vm, args)...}` 逐个构造，前一个容器落 C++ 局部数组未挂根，下一个转换触发 GC 即被扫（单容器实参无窗口，多容器有；GC stress 下必现）。**非容器特化引入**：两个 std::string 实参（pyl_str_new=gc_alloc）今天即中招——修复属存量 bug 修正而非新功能配套；与嵌入指南 §5.2 自订纪律相悖
- map 键转 Value 须可哈希：int/str 可；容器键=list 不可哈希→运行期 TypeError（与 Python 一致，不处理）

**呈报的四开关（我的建议：仅四件套+严格型+一并加固+完整交付）**：
1. 范围：仅四件套 / +set族 / +set+array<T,N>
2. from 口径：严格型（vector 只收 list、tuple 只收 tuple，否则 TypeError）/ 宽松型（兼收）
3. GC 加固：即转即 pin+调毕 unpin（braced-init 左到右序保证，~20 行动 5 调用点，仍零 VM）/ 不加固仅文档标注规避
4. 交付：完整（examples/stlconv_demo.cpp 嵌套双向+gc.collect 验证 + build.sh 门禁注册 + 嵌入指南 §2 白名单行82/组装行94/§6/§7 同步）/ 最小

**四开关已向用户详展（2026-11-21 追加一轮"详细介绍+仅回答"）**：
- 术语澄清🔴：**"四件套"=四族**——map/unordered_map 同族（共享 dict 映射+填装纪律）、pair/tuple 同族；用户曾误读汇总行"仅四件套+严格型+加固+完整交付"四词为特化清单（实为四个决策开关），答复已澄清 map↔dict 从未缺席——后续汇报措辞须区分"决策开关数"与"特化族数"
- 严格型理据已陈述：Python 自身 list/tuple 不混收/映射双射无交叉边/错误带精准类型名在边界即爆/契合"极薄"基调；宽松型仅省脚本侧 list(...) 一行适配
- GC 加固形态已给用户：`uint32_t pins[]={gc_pin(vm,Conv<Args>::to(vm,args))...}` 左到右即转即 pin+调毕统一 unpin；gc_pin 不分配、longjmp 越过 unpin 槽位残留=pyl.h:748"一帧多保留自愈"明文契约
- 用户仍以"仅回答"模式问询（连续两轮），未拍板——勿主动实施

**Conv 自定义类补勘察（2026-11-21 追加问答）**：Conv 是开放主模板（pylua_api.h:30-31）用户可自特化，但内置不覆盖自定义类；方法 self 走 self_ptr(__ptr 句柄)不经 Conv，真正吃 Conv 的三场景（自由函数收对象/成员互传实参/C++ 返回对象给脚本）现均编译期失败。from 方向可照抄 self_ptr 解包；🔴to 方向无公开 wrap 助手（唯一造 Instance 路径藏 ctor thunk 内，须碰 __create_class__ 内部布局）且必须先 own_obj 再包否则悬垂。建议同轮加 Engine::wrap<T>(T*) 助手+指南示例。

**Why:** 用户对交付范围保留逐项决定权（同 break n/loadlib 先例）；勘察与方案已全备，下轮直接按拍板结果实施，勿重查 API。
**How to apply:** 用户回复开关后直续；实现放 Conv<const char*> 之后、Conv<Value> 透传之前；嵌入指南行82 白名单与行94"组装经 raw()"两处必须同步（[[pyonlua-doc-audit-202611]] 纪律）。
