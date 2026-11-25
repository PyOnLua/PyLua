---
name: pyonlua-stdlib-gaps-qa
description: 十项已知偏差/缺口 QA 快照（2026-11-21 详解：dict视图/set|=/yield from/range覆盖/str
  ASCII/async with·for/cancel基建/WeakValueDictionary/argparse nargs/pathlib
  resolve·glob——性质+绕行+修复价值排序；含 #7 cancel 与 #3 yield from 工作量评估）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_69ef7f14-7080-4205-be30-8020619e73a3
---

十项记档现状详解快照（2026-11-21 QA，锚点 docs/已知问题.md:68-72 与 :422-429，均非红灯非 bug；回答"差多少/怎么绕"类问题免重查）：
**终态更新（2026-11-21 修复轮 1/2/3 后）：#1/#3/#4/#5/#6/#7/#8/#9/#10 共 9 项已全部交付（见 [[pyonlua-fix37-yieldfrom-cancel]]/[[pyonlua-fix-round2-async-small]]/[[pyonlua-fix5-unicodecase]]），仅剩 #2 未实施——下述各条评估细节保留作历史参考。**

**语义偏差类**：
1. dict 视图缺 `mapping` 属性与 isdisjoint 等具名方法（:422）——运算符已覆盖；绕行 `len(a&b)==0`。
2. 增强赋值重绑族（:424/:231）：`set |=`/`bytes +=`/`list +=`/`bytearray +=` 一律"取值→运算→写回变量"重绑，未接原位协议——CPython 可变容器均原位（id 不变、别名可见）；绕行显式 .update()/.extend()/.add()。**工作量+效率评估（2026-11-21 追问，仅评估未实施；唯一剩余项）**：小——约 200 行半天，且**纯赚无回退**：① codegen gen_augassign ~20 行改发 k=1 算术指令（**复用 iABC 空闲 k 位，零指令集/.plc 格式变更**；旧 .plc k=0=现状重绑平滑兼容）② VM pyl_arith 原位分派 ~50 行（k=1：内建 tag 直派原位；instance 先查 __iadd__ 再回落 __add__，CPython 同序）③ methods 挂 __iXxx__ ~60 行（list.__iadd__/__imul__、set 四运算、bytearray.__iadd__、dict.__ior__——extend/update 后返 self）④ 测试 ~60。**效率**：数值 `i+=1` 零影响（int 无 __iadd__ 直落数值快路径，仅多一次 tag 判断）；**大容器白赚加速**（list += 从 O(n) 拷贝变 extend O(1) 摊还，十万元素毫秒→微秒；set |= 同理）；字节码体积不变；别名可见性属有意行为变更（即偏差本身），suite 全量兜底。
3. `yield from` 两偏差（:332/:426）：脱糖循环逐项 yield——send 值不透传给子生成器、子生成器 return 值不捕获恒 None；绕行手写显式循环或函数返回值替代委托。**工作量评估（2026-11-21 追问）**：半天~1 天、200~300 行、风险中等——比第 7 项小一个量级：await 脱糖（v0.8+asyncfix）已实现 yield from 缺的全部三机制（send 双向透传/return 捕获/throw 注入透传），**await≈去掉逐项 yield 的强化版 yield from**，工作=把恢复协议"外层逐项 yield 化"搬过来。分块：codegen 脱糖重写 ~120-200（`item=sub.send(__sent); __sent=yield item` + except StopIteration 捕返回值 + throw/close 透传播抄 await 的 TryBlock）/ VM 侧 return 值承载 ~30-60（**前置核实点**：生成器耗尽走 VAL_STOPITER 哨兵，return 值大概率没挂到 StopIteration 实例——须终结路径构造带 value 异常，for 哨兵快路径不动）/ 边界 ~30（首 send 必须 None；普通 iterable 回落）/ 测试 1-2 suite（CPython 可对拍）。风险：嵌套委托链（三层+）寄存器中转回归；生成器终结路径是 GC/栈协议敏感区须 stress+poison 复跑。
4. ~~range 为 native 构造器覆盖~~ **✅已解决（2026-11-21 实证复核）**：`range` 已注册为原生类型对象（runtime.cpp:1393 new_prim_type("range")），reg_native 覆盖 prim_type 致 isinstance 失败的旧 bug 已修（vm.cpp:1078 注释明载承接）；`start/stop/step` 属性与 range 值 hash 亦已补（v0.11，见 [[pyonlua-v011-serialize-full]]）；`isinstance(range(3), range)`→True（tests/doc_audit.pyl:110 实测）。原绕行 `isinstance(x, type(range(3)))` 不再需要。
5. str 大小写/判定族 ASCII 语义（:429）：`'éllo'.upper()→'éLLO'`、`'É'.isupper()→False`；无 Unicode case 码表；CJK/ASCII 英文无感。

**结构性缺口类**：
6. async with/for 不支持（:211，parser.h:150 报错指明）——asyncio 底座完备（v0.8.1 3.12 分层），缺的是 __aenter__/__aexit__/__aiter__/__anext__ 语法脱糖（纯编译器前端中等件）；绕行 try/finally+await m.__aenter__()。
7. Task/Future cancel 无、wait_for/shield 无（:211/:71）——根因=无栈模型恢复协议级取消注入；Handle.cancel 存在；TaskGroup 无取消传播（join 等全部结束再抛组）；绕行=超时后忽略结果/长任务拆小步查超时。**工作量评估（2026-11-21 追问）**：1.5~2.5 天、600~900 行（~500 在 prelude 脚本层），风险中偏高但**实际中件偏上（原"大件"偏高）**——三大有利：取消注入通道现成（g.throw/pending_exc，asyncfix 已修透传）、调度骨架已 3.12 分层、aio 孤儿 watcher 静默丢弃有 sock_close 先例（VM 零改动）。分块：CancelledError/TimeoutError 类 ~20 / Future.cancel ~60 / **Task.cancel ~150-250（核心难点：仅 yield 点生效、finally/except CancelledError 跑完再终结、孤儿 watcher）** / wait_for ~100（取消赛跑竞态对齐 CPython）/ shield ~50 / TaskGroup 传播 ~80 / 测试 2-3 suite。建议裁剪：只做 CPython 3.10 基础语义，不做 3.11 uncancel/cancelling 计数；stress 三开关兜底。

**标准库小件类**：
8. weakref 无 WeakValueDictionary（:69）+cb drain 期复活对象多活一轮（设计代价非 bug）；绕行 `d[k]=weakref.ref(v, lambda r: d.pop(k, None))`。
9. argparse 无 nargs/长选项缩写/互斥组（:68）；绕行可重复选项或收尾位置参数手工切分。
10. pathlib 分隔符统一'/'、无盘符/resolve/glob（:72）；绕行 os.path.abspath+os.walk+re。

**其他已确认缺失（2026-11-21 追加）**：`@dataclass` 无实现——全仓库（源码/prelude/测试/文档）grep 零命中；用户问询时直接答"无"，免重查。`contextmanager` 同样无（with 语句本身可用，但没有生成器→上下文管理器装饰器）。

**装饰器能力面盘点（2026-11-21 追问，实证 grep+prelude 源码）**：现有装饰器共 5 个（另任意用户自定义函数均可作装饰器）：`@property`（native T_WRAPPER，含 `.setter`/`.getter` 二级装饰，object.cpp:1342）、`@staticmethod`（native，object.cpp:1074）、`@classmethod`（native）、`@typed`（typing 模块脚本层，prelude.cpp:1779）、`@functools.lru_cache`（脚本层 _LruWrapper，含 cache_info/cache_clear，prelude.cpp:348）。无：`@dataclass`/`@abstractmethod`/`@contextmanager`/`@cached_property`/`functools.wraps`。

**修复价值排序**：7（调度器级）→6（纯前端脱糖）→3（触及生成器协议）→其余小件低成本绕行。相关：[[pyonlua-v012-stdlib-vmfixes]]、[[pyonlua-doc-audit-202611]]（属实清单）。
