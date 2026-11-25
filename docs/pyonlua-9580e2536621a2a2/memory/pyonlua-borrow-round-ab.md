---
name: pyonlua-borrow-round-ab
description: 借鉴轮A+B已全部回并(接手会话a1a0434)；235高概率抖动红=分代增量窗口误收挂起协程族(编译器/运行时单侧还原均绿,合体才红,stress全量绿)——非bytes_consts,属记档"asyncio交织域待法证轮"
metadata:
  node_type: memory
  type: project
  originSessionId: sess_6c447085-47c9-490b-b020-da3241245860
---

2026-11-22 移植收官。**A+B 全部已在树**（接手会话 a1a0434 完成回并+compile_roots 固定数组毒物修复；本会话逐点验证引擎标记/stdlib 六新模块/两处登记/文档 §9o·3c/测试 303-309 全在位；309 .out 实测吻合；303 与 303_shrink_mem 双号=本仓共存惯例保留）。**无 git 提交（用户自理）**。C/D 轮待做。

## 🔴 遗留：235_asyncnet 高概率抖动红（~80% 单跑败/套件三连全败，偶过）
**三组定分实验**（worktree 于 3a6f387/a1a0434 混搭）：
- 编译器新+运行时旧=绿；编译器旧+运行时新=绿；a1a0434 全量=红 → **两半交互耦合，非任一 A/B 功能件致因**（??=/Ellipsis/PEP526/docstring 逐项禁用仅随机掩蔽=布局敏感假阳性教训）
- **PYLUA_GC_STRESS=1 全量回收=绿，常态=红** → 分代增量窗口特征
- pyl_compile 全程 gc.freeze++（emergency 也尊重 freeze，gc.cpp:1089）→ 编译期免疫回收 → **毒源在运行时分代路径**：挂起协程（await sock_recv）栈上/关联幼年对象被增量窗口误收（got 寄存器读复用体：''/'object' 漂移；release 形态=teardown 段错误）
- 与已知问题.md 一档三项轮记档 **"asyncio/生成器交织域仍有一族持有者（Task._done 被 None 化，待独立法证轮）"** 完全吻合——属接手 GC 会话法证领域
复现：`./build/pylua tests/suite/235_asyncnet.pyl` 连跑 5 次；worktree 测旧提交须先从主树拷 third_party 四文件（CRLF 破坏 vendored 校验）。

## 已交付（stash 内全在）
- **A 轮全绿**（303-306，门禁 105/0+156/0+stress×2+全清重建过）：位运算 dunder 全量+r变体（🔴vm.cpp 位运算区原自带独立报错点挡住 dunder_arith——先试协议再报错）、内建 map/filter/pow三参/hex/oct/bin（map/filter 急切列表口径同 zip）、转换钩子 __int__/__float__/__index__/__invert__/__ne__(pyl_ne)/__format__、match as（NK_PatAs 顶层+嵌套全支持）、lambda *args/**kwargs、`...`→Ellipsis(_prelude 单例)、字面量星号解包 [*a]/{**b}/(a,*b)（NEWLIST+__extend/__merge 装填,🔴exp_to 前必须 fs->nregs=目标+1 抬高防子表达式临时覆实参位——曾段错误）、`??=`（读侧走 ??. 全吞：属性/下标缺键不抛）、docstring 脱糖（模块/类/函数体首纯字符串→`__doc__=...` 赋值）+help()。__pos__ 无 OP_POS 暂缓；`/` 位置限定与 f.__doc__ 均待 .plc v8 窗口/函数属性承载。
- **B 轮功能全绿**（307-309 手测过，🔴 .out 生成早于 Counter.__repr__ 修复，pop 后须重生成 309 .out）：contextlib 全件（@contextmanager 三态 __exit__/suppress/closing/ExitStack/nullcontext）、functools 补（cache/cmp_to_key(_CmpKey 实例持比较器——类体方法不闭包捕获外层局部名=存量行为)/wraps(no-op 占位,函数不可挂属性)/total_ordering/singledispatch(_Dispatch 类载体)）、**@dataclass+json 三层**（PEP 526 语句位 parser 新基建：x:T=v→`__annotations__['x']='源码串'` 脱糖+模块/类懒注入空字典+函数体内裸注解丢弃；NEWLINE token 须补 src_pos=两处；🔴rstrip 索引须带 start 基址；asdict/astuple 递归/__match_args__ tuple/to_json/from_json 嵌套经类名注册表+List[X]/Optional[X] 薄壳解析；json 桥 stdlib.cpp default 分支头部加 __json__ 实例协议(自返检查)）、enum(@enum 类装饰器:注解+赋值声明成员/by_value/by_name/members,无 metaclass 故无 Color(1)/类迭代——文档差异)、itertools 补（permutations/combinations/cwr/groupby 急切分组/tee/pairwise(哨兵=模块级 list,内建无 object 名!)/batched）、collections 补（namedtuple __iter__/__len__/__getitem__/_replace/_make、Counter 算术四则+subtract+elements+__repr__、deque maxlen 重绑定、ChainMap——🔴其 __delitem__ 内 `del 下标` 形态即触发 poison）、heapq/bisect/operator(含 attr_accessor)、math gcd/lcm/isqrt/factorial(>20 走 bigint)/hypot、time.monotonic(steady_clock)、typing cast/Final/Literal/TypeVar。**新模块登记=prelude.cpp STD_EAGER+tools/embed_stdlib.py EAGER 两处同步，改 stdlib/*.pyl 后必须 `python tools/embed_stdlib.py gen` 再重建（内嵌优先于文件）**。

## 🔴 进行中：poison×294 根因已破（本轮最大收获）
**根因**：`NK_Bytes` codegen 在**编译期** `pyl_new_bytes` 后仅存 FnState.k（C++ vector，GC 不可见）→ 编译中途任何 gc_alloc（继续编译的串/字节/protos）可回收该常量 → OP_LOADK 读到**复用内存里的旧对象**（235 表现：`got=b''` 变 `got=''`，type 名随复用 occupant 漂移 str/object）。字符串面量 lexer 已 strtab 驻留免疫，**唯 bytes 是载体**——与"poison 分配形状敏感/插桩即掩/基线33%显影"全部特征吻合。
**确定性复现**（黄金复现件，build/tmp/seq235.pyl 若被清可重造）：tests/suite/235_asyncnet.pyl 头部（main+main2）+ main3b；在 collections.pyl 追加含 `__delitem__`（内含 `del self._m[0][k]`）的类即可 100% 触发（未执行方法仅靠编译期分配计数移位）；类内 print 插桩即掩（寄存器分配移位）。
**修复进行中（当前启动崩，未解）**：VM.bytes_consts 根表（pyl.h VM 字段+runtime.cpp:1547 建+gc.cpp builtins 旁 mark+NK_Bytes pin 保护查插去重）——**bootstrap 编译期即段错误**，parser 注解串驻留(intern=true)已试并回退（崩仍现→崩点在根表路径本身）。下一步=在 NK_Bytes 根表路径加 fprintf 探针定位（被中断时正要做）。备选方案：gc_pin 永久钉（每次 bytes 字面量一钉，有界泄漏）或 strtab 型 bytes 驻留表。

## 2026-11-22 对账轮（另一会话静态核验+协调，本文件更新）
- **根因主张已获独立静态核验**：codegen.cpp:310 `NK_Bytes → pyl_new_bytes → fs->kconst(v_ptrv(b))`，FnState.k = `std::vector<Value>`（codegen.cpp:45）纯 C++ 无 GC 根 ✓；字符串面量经 lexer strtab 驻留免疫、bytes 是窗口内唯一裸载体 ✓。对方表述"gc_alloc 可回收"不精确（gc_alloc 不触发回收），真实触发路径待其探针，但洞的存在性与 235 复现成立。
- **启动崩快诊（供续调）**：最可能=标记路径先于表初始化（prelude 编译先于 runtime.cpp:1547 建表 / mark 循环缺 null 守卫）。推荐修复形态=**weak_pending 式挂根**：`vm.compile_roots[64]` 固定小数组+编译期 push/finish_proto 时清（仓内 finals/weak_pending 同型已验证）；一档轮的 APICHECK 档可为其加断言。
- **⚠️ stash 冲突协调（关键）**：当前树=一档三项轮全部未提交（标记核验齐全：EXC_MEMORY/pyl_realloc_checked/303/MemoryError/REBASE×35）；**直接 `git stash pop` 会与未提交改动冲突**（两边都动 gc.cpp/pyl.h）。建议顺序：①先提交一档三项轮 → ②pop 本 stash（解冲突）→ ③重生成 309 .out + `python tools/embed_stdlib.py gen` → ④续调 bytes_consts（届时落在一档 emergency/APICHECK 基础上，正交）。
**恢复前 235 状态**：不修根因则 235 红（ChainMap 在 stdlib 即触发）；等义绕行=ChainMap.__delitem__ 用 pop(k,None)（已验可掩，但任意 bootstrap 形状变化可再触发=打地鼠，优先根治）。
