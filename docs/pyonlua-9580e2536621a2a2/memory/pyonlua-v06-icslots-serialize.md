---
name: pyonlua-v06-icslots-serialize
description: v0.6 kind4 entry-index IC 契约（dict entries 稳定性/gen 失效）与 serialize
  协议；CPython 无 POSIX 语义的发现
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.6（2026-11-19）D10 盘点后首轮：re 增补 + 属性 inline slots + serialize。门禁 122 + 25/25 套件（新增 180/185）+ stress 25/25 + embed/readme/mods + IC 专项 13 场景对拍 CPython 逐字节一致。**方法+属性基准 19× → 1.63×**。

**kind4 entry-index IC 契约（后续开发须遵守）：**
- ICSlot kind4：key1 = 实例指针(低48位) | entry 下标(高16位)；key2=name*；ver1=type dict version；ver2=**attrs->gen**。GETFIELD/SETFIELD 共用（各自 pc 槽）；命中直访 `entries[下标].v`（读天然反映覆写；写直写 + gc_barrier，不 bump 任何 version）
- **前置契约：dict entries 下标稳定性**——追加式（覆写原地/删除墓碑/扩容仅重建 index 表不重排 entries）；gen 由新键插入、删除、及两者引发的 rehash 递增 → **gen 不变 ⇔ 下标有效**。改动 dict 内部（compact/搬移 entries）必须 bump gen，否则 IC 悬空
- 下标 >0xFFFF 或类属性命中 → 退 kind2（值缓存）；kind2 的 ver2 已从 attrs_version 改挂 attrs->gen（覆写不失效的统一语义）
- `pyl_setattr` 实例分支：覆写已存在键 = 原地直写（先 dict_find_index）；仅新键插入 bump attrs_version。**新代码写实例属性要走 pyl_setattr/SETFIELD，勿绕过直写 entries**（会漏 barrier）
- SETFIELD 慢路径回填 IC 前必须复核 `entries[ei].k == name`（property 场景 attrs 无键，防绕过 setter）

**顺带修复存量缺陷**：delattr 实例分支漏 bump attrs_version（删除后旧值 IC 可复活）——已补。

**serialize 协议（脚本库）**：类 bencode 文本（无 eval 纯结构化）。标记集：`N` None · `T/F` bool · `i<十进制>e` int(任意精度) · `f<len>:<repr>e` float · `s<len>:<utf8>` str · `l..e` list · `u..e` tuple · `d<k><v>..e` dict · `S..e` set · `Z..e` frozenset · `C<类名> <state>e` 实例（`__getstate__` 产 state）· `r<idx>e` 回引。实例还原走 `loads(s, classes={类名:类})` 注册表（无参构造 + setstate）；memo 回引根 = list/dict/set/实例（tuple/frozenset 不可变不作根）；float 用 repr 往返。函数/生成器不可序列化。
**与 pickle 的边界（v0.11 对比定论）**：serialize = "自己人"通道（threads 跨 VM 消息唯一通道 + 实例活对象还原）；pickle = 对外 CPython 协议 2 生态互通（native 底座更快）。**真空地带：bytes 仅 pickle 可序列化（serialize 无 B 标记——threads 边界同理不含 bytes）；frozenset 仅 serialize 可**。serialize 补 `B<len>:<hex>` 标记 ~15 行是已知候选。相关：[[pyonlua-v011-pickle]]。

**关键发现：CPython sre 无 POSIX 字符类语义**（`[[:alpha:]]` 按字面字符集解释）——PyLua 按 grep/PCRE 语义实现是**跨移植差异点**；套件 180 期望手冻（C locale 标准核对）+ 等价断言自证，不能 CPython 直生。`(?#…)` CPython 原生支持可对拍（未闭合同为 `missing ), unterminated comment`）。

**Why:** kind4 是属性性能的地基且与 dict 内部结构强耦合（改 dict 必须懂 gen 契约）；POSIX 差异点是跨移植陷阱。
**How to apply:** 动 dict 实现 → 先想 gen 契约；写涉及实例属性的新 native → 走 pyl_setattr；POSIX 类相关测试不可用 CPython 生成期望。相关：[[pyonlua-v05-bigint]]、[[pyonlua-v04-diag-match-stdlib]]
