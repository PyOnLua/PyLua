---
name: pyonlua-borrow-round2-wkd-del-upval
description: ✅2026-11-22交付：借鉴轮二档三项——WKD脚本层弱键表+终结器末尾drain(单collect即__del__)+open
  upvalue降序链(常态-12%)；🔴默认参=调用期thunk不可定义期绑定/类属性绑定法
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b1898a2-c0c2-4c75-9c17-01b22565b2d7
---

# 借鉴轮二档三项（2026-11-22，分支 pyasyncio）

✅ 已交付。验收：新增 suite **302_wkd_del**；**101/101 ×（常态+stress×3+poison×stress×10）** + 302 单跑 poison×stress 10/10 逐字节一致 + 单测 156/0。性能意外改善：常态 3.73→**3.28s（-12%）**、stress 15.71→**14.86s（-5.4%）**——upvalue 降序链早退命中闭包密集负载。

**三项内容**：
1. **WeakKeyDictionary**（stdlib/_prelude.pyl，WVD 同位脚本层）：键弱值强、键须可哈希；清理粒度=WVD 同档（访问判死+回调 drain 摘除，非 native ephemeron）。实现：`_WKRef` 包装（WeakRef 自身 identity-hash 不能作键）；hash **建构时缓存**（跨死亡稳定，回调摘除靠桶位不漂移）；`__eq__` 任一侧死即 False+is-identity 捷径。API 与 WVD 同面。
2. **终结器时序**（gc.cpp/runtime.cpp）：勘察定案——嵌套 __del__ 逐轮发现语义**本已与 Lua 等效**（drain 期 freeze→下轮 prepare→再下轮执行），真差距是时点。补：gc_full/gc_minor **末尾** drain（weak→__del__ 序与入口一致）→**单次 gc.collect() 即执行本轮死者 __del__**（263/290 .out 不受影响）；vm_destroy 顶部循环 drain 已排队 finals（只 drain 已排队，不做关停期全量分离）。
3. **open upvalue 降序链**（vm.cpp/gc.cpp）：find_open_upval O(n) 头插全扫→降序就地插入+尾部早退；四处配套早退（close_upvals_from/gc_free_coroutine/stack_grow 平移/sweep_release 摘链）。slot 全局唯一不变量保持；跨协程地址交错只影响前缀跳过。

**🔴 硬教训**：
1. **默认参不可用于定义期绑定**：v0.11 语义=默认值**调用期求值 thunk**（`_R=_WKRef` 在调用时才求值，仍走全局名查找）——尾 `del _WKRef` 后 NameError。**跨 del 存活的类对象引用必须用类属性**（`_R = _WKRef` 类体执行期求值）。与 `k=k` 闭包捕获（值已定型）不同——**捕获"对象"可用默认参，捕获"名字求值"不可**。
2. prelude 改动流程：改 `stdlib/_prelude.pyl` → `python tools/embed_stdlib.py gen`（SRC×17/PLC×0 纯 SRC 内嵌）→ 干净重建；prelude_src.inc 不检入仓库。
3. suite 编号 301 已被 stdlib_files 占用——查号后再定（本轮 302）。

**Why:** Lua 借鉴清单二档组合；终结器"稳定循环"勘察后缩为时点对齐（避免过度工程）。
**How to apply:** prelude 内类引用外部名且尾 del → 类属性绑定法；GC 回调类改动核对 drain 时点矩阵（入口/周期末/关停三处）；关联 [[pyonlua-294-poison-fix]]（weakref 队列纪律）、[[pyonlua-stdlib-dir-migration]]（_prelude.pyl 为真源）。
