---
name: pyonlua-fix-round2-async-small
description: ✅偏差修复轮2(2026-11-21)：async with/for +
  五小件(#1#4#8#9#10)交付；🔴顺带根治with/finally正常路径全链双发存量缺陷(v0.3.3起suite盲区)；剩#2#5
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**偏差详解修复轮 2**（2026-11-21，用户"继续处理剩余项"；#5 中途裁定跳过、#2 未做留独立轮）：

**#6 async with/for 交付**（codegen 前端，纯脱糖零 VM 改动）：
- parser KW_ASYNC 接受 with/for（Node 加 `async_stmt` 位）；codegen 抽 **`gen_await_to(fs, dst, src)`** 公共序列（NK_Yield op==2 参数化——async with 的 `__aenter__`/`__aexit__` 调用后、finallies 内联链、async for 的 `__anext__` 后全部复用）；`async for` = `__aiter__()` **同步调用**（3.10 语义）+ `await __anext__()` + `StopAsyncIteration` 判型耗尽——**🔴 `__exc_match__(cls_or_tuple, exc)` 参数序类在前**（发反了会穿透，法证=unwind 打点）；水位 `adep = max(val+1, locals)` 同 for 纪律；新增 StopAsyncIteration 异常类。套件 281 CPython 逐字节对拍。
- **🔴 顺带根治存量缺陷：with/try-finally 正常路径收尾原发全链**——`with:for:with:` 内层轮末把外层 exit 裹挟提前调（双发）、`with:try/finally` 双发+乱序（CPython 应分层各一次）；v0.3.3 finallies 链引入以来 suite 盲区、同步/async 同病。修=新增 **`emit_finally_last`**（只发链尾本项）替换 gen_try 三处+with_item 一处正常路径收尾；**跳转路径（return/break/continue）仍全链 emit_finally_chain**（退出所有层才需要）。

**五小件**（#1 dictview isdisjoint+mapping（**返回源 dict 本体**，CPython 为 mappingproxy——形态差异记档）/ #4 撤 reg_native("range") 覆盖→prim_type_call PK_RANGE（isinstance(x,range) 通）/ #8 WeakValueDictionary（prelude 脚本类挂 native 模块——os.stat_result 同款；keys() 生成器同 CPython）/ #9 argparse nargs 全型（'?'缺值取const、'*'无default得[]、长选项分支传参勿忘 i+1、无剩余 token 时可选位置槽空值消费在 need 校验前补）/ #10 pathlib resolve(=abspath 不展开 symlink)+glob（**'**' 段产 `(?:[^/]+/)*` 零或多层含根层**；段间 / 手拼勿丢；产出统一 / 分隔符随 pathlib 裁定）+mkdir(parents)）——套件 282/283。

**坑位备忘**：pylua 实例无 `__class__` 属性（类内复制用 `Path(...)` 直名）；无 vars()/shutil；argparse error 走 sys.exit 硬退出不可捕获（对拍用例须避开 error 路径）；`view.mapping`/glob 分隔符为记档差异（282/283 手冻）；bound 方法 nargs 含 self（reg_method 表：ARG(0)=self）。

**验收**：suite 82/82（新增 281/282/283）×常态+stress + 单测 147 + ext 门禁 + doc_audit。剩余：#2 原位增强赋值（`__iadd__` dunder 族，独立轮）、#5 Unicode 大小写（用户裁定暂缓）。

相关：[[pyonlua-fix37-yieldfrom-cancel]]（修复轮 1）、[[pyonlua-doc-audit-202611]]。
