---
name: pyonlua-antirecur-impl
description: ✅2026-11-23 防再发机制实施轮（S1-S5 全交付）：pyl.h 守卫四类型+水位、pyl_hash/pyl_eq 咽喉点
  pin、试点族迁移、trav_check R5-R8+check 档；🔴heredoc 写 py 零落盘陷阱
metadata:
  node_type: memory
  type: project
  originSessionId: sess_16d81993-ff96-4b44-b6c4-4f3541952450
---

✅2026-11-23 按 [docs/防再发机制实现计划.md]（仓库内）全阶段交付。承接 [[pyonlua-construct-window-fix]]。

**交付**（12 文件 +451/−246）：
- **L1 守卫（pyl.h ~90 行）**：`PinGuard`（rebind 换值）/`Rooted<T>`（operator T/-> 透传，rebind 换持）/`IterGuard`（next() 刷新元素槽，rebind 产物顶替）/`SbGuard`（根治多路径漏摘）+ `gc_pin_frame/gc_unpin_frame`（=stack_top/stack_shrink_top 零新机制）；PinnedCallArgs 补析构（4 调用点删手动 unpin）。全部禁拷贝。契约注释块含使用域（native/宿主，🔴调度循环禁用=铁律）与异常路径语义（longjmp 跳析构→pin 残留自愈/SbGuard 由恢复点 pyl_sb_cleanup 消费）。
- **L2 咽喉点 pin（object.cpp）**：pyl_hash T_INSTANCE 分支 + pyl_eq 三个 __eq__ lambda 在 pyl_call 前后 pin 操作数（tag 门控）。**A/B 交错 8×2 实测：fib/method/str_dict 持平，instkey（60k 实例键，唯一付费路径）中位 A 5.235s vs B 5.241s=+0.1%，轮内噪声 ±6%——过 ±2% 带**。A/B 双二进制制法=cp object.cpp 副本+python 剥 pin 块建 A 变体（禁 git stash——并行会话在途）。
- **L3 试点迁移**：methods.cpp（join→IterGuard+SbGuard、copy 族→Rooted、set 运算族→pin_frame 水位式（intersection 换根=racc.rebind(na) 后再退水位）、12 处 StrBuf→SbGuard）；vm.cpp PK_SET/PK_DICT→Rooted+IterGuard（**实施偏差：PK_LIST/PK_TUPLE 也 IterGuard 化**——同名 it 复用使 R6 文本窗口跨段，与其 nopin 不如统一范式）；repr/channel/import/stdlib→PinGuard/Rooted；pylua_api.h 五处（ClassBinder args=水位式）。收紧后真修 3 存量：pyl_getattr __annotations__/gc_stats/tm_dict→Rooted（"默认 pin"纪律优先于豁免）。
- **L4 trav_check.py R5-R8 + `./build.sh check` 档**：窗口级启发式（定义→末次提及，首个重入行前须 var 级保护事件）；保护形态=gc_pin 提及/栈槽/寄存器 R()/值位字段写/水位/守卫构造/首重入行即挂入容器（**值/键位才算，容器位不算**——阳性测试揪出过松）。注释剥离（英文单词 "it" 误拉长窗口）+同名复用夹断+R(..) 嵌套括号贪婪匹配。**阳性验证：三类植入（未 pin fresh set+实例键/未登记 StrBuf 多路径/R(a)=pyl_getattr 旧形态）各精确命中零误报后撤销**。R7 只认局部声明（成员函数签名含 StrBuf& 不算）。
- **L5 文档**：嵌入指南 §5 第 7 条（守卫用法示例+边界）、已知问题 trav_check 条目扩充、计划文档状态翻✅。

**验收**：apicheck+release 构建（含嵌入门禁）、suite 115/115 ×2+stress+stress+poison+apicheck 档、tests 95/95、探针 8/8、check 基线绿——不退化于 1211c4b。

**🔴工程教训**：(1) **bash-heredoc 内嵌 python 写含反斜杠/中文的代码必踩转义坑（三次实踩：`\\n` 变真换行/尾反斜杠断串）——写 py 代码改动一律用 Write/Edit 工具，heredoc 只用于纯 shell**；(2) Edit 工具的 read-state 跟不上外部脚本改写——程序化改文件后须 Read 再 Edit，或全走 python 锚定替换（带 count 断言防漂移）；(3) 静态检查器须先跑基线再收紧豁免——"容器位也算保护"类过松规则只有阳性植入才暴露；(4) git 提交前必看 staged 清单（并行会话 .zcode/plans 产物会躺暂存区，`git rm -r --cached` 修正时警惕误删已跟踪文件——曾把 16 个并行会话文件删出提交）。

## 余量迁移轮（2026-11-23，按优先级清单①②③）

- **m_list_sort**：四 pin 句柄→`gc_pin_frame` 单水位；setjmp 异常路径手工摘除簿记整体退役（两路出口统一 unpin_frame）。
- **pyl_contains** 回退路径→IterGuard；**pyl_dictview_as_set**→Rooted(s)+PinGuard(eg).rebind——🔴顺带根治潜伏窗：原 items 路径把唯一 pin 槽换成 elem 后，dict_set 实例键重入期间 s 本体无根（GC 即收返悬垂）；防御性 no-op 槽回写全删。
- **serialize.cpp**（enc/dec 递归 8 对）→逐节点 PinGuard（'C' case 真换持=rebind；'l'/'d'/'S'/'A'/sp/ser_register→PinGuard/Rooted；防御性 `stack[p]=同值` 回写删）。🔴**设计裁定：勿用入口水位**——enc 逐值 pin/dec 逐节点 pin，水位式会让已完成兄弟节点槽位滞留到出口，宽结构（百万元素列表）槽位 O(depth)→O(值数) 可撞 PYL_MAX_STACK；逐层析构恰好保语义。守卫声明加 `[[maybe_unused]]` 防 -Wall 噪声。
- 门禁：suite 116/116×2+stress+poison+tests95+check 基线+探针 8/8+定点（sort key 异常路径/dictview 运算/serialize 循环引用+类协议）全绿。
