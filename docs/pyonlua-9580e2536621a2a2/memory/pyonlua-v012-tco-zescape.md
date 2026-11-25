---
name: pyonlua-v012-tco-zescape
description: v0.12
  语言级TCO（OP_TAILCALL帧复用）与\z续行转义交付；🔴新Op三处同步纪律（枚举/opnames/computed-goto表）；func+args下移槽与try内降级两关键设计
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 语言扩展双件（2026-11-21，用户点名"更 Lua 味"）：

**TCO（语言级尾调用保证）**：
- **codegen**：gen_return 尾位识别——return 最外层为 NK_Call 且 `finallies.empty() && try_depth==0`（FnState 新字段，gen_try/gen_with 压弹计数）→ **生成后末指令 op==OP_CALL 且 A==返回寄存器则原位改写 OP_TAILCALL**（op 低 7 位：`(li & ~0x7F)|OP_TAILCALL`）；识别法天然排除三元/列表包裹等非尾形态（末指令非 CALL）。
- **VM OP_TAILCALL**：①close_upvals_from(旧base)；②**func+args 下移回本帧 func 槽（caller_fi=base_off-1）——Lua luaD_pretailcall 同型**：不做则 callee 寄存器逐层上爬、深递归线性耗栈（曾 349523 层撞 1MB 上限）；③清旧活动区残槽（[base_off,old_end) 除新占用区——槽死亡契约）；④ci 复用（proto/base/saved_pc/frame_top 重设、**entry_top/func 保持**=外层 RETURN 语义不变）；⑤stack_raise_top 清窗（P0 契约）+ bind_args + continue。bound 解包循环（self 递归）；native/生成器原地处理**经下条 RETURN 收尾**（TAILCALL 后恒发 RETURN——函数路径永不执行、native 路径吃结果）；构造/__call__ 走 pyl_call_kw 降级。
- **🔴新 Op 三处同步纪律**：枚举（pyl.h 尾加，.plc 兼容）+ **opnames 数组** + **computed-goto 分发表 `&&L_XXX`**——漏分发表=运行到即段错误且无任何输出（本轮实撞：新增 op 最易漏此表）。
- **性能**：4×10⁶ 层尾调 0.56s（探针 fprintf 曾致 5m32s——stderr IO 是大头，测速前撤探针）。
- **suite 深度口径**：270_tco 总层 ~4 万（stress 档 2.6s）——**深度与 stress 组合是乘法**（每层分配×stress 全回收），百万级深度只做烟测不进 suite。

**\z 续行转义**（lexer.cpp read_escape 'z' 分支）：跳过其后全部空白（含换行，line++）——Lua 同型；`\z` 前空白保留；str/bytes 通用；f-string 不支持（文档注明）。

**验收**：suite 68/68（270_tco/271_str_z 手冻 .out——非 CPython 语法无法对拍生成）×常规+guard×stress、单测 147、stress 10/10、poison×stress 5/5、非 stress 5.7s。

**Why:** Lua 核心特性移植（深递归/状态机 O(1) 栈）；try 内降级保语义零偏差（tailcall 切 proto 后 pc 脱离旧 tryb 区间，except 捕获会漂移）。
**How to apply:** 新 opcode 必查三处同步；动 TAILCALL 时牢记 func+args 下移与 entry_top 不变两不变式。相关：[[pyonlua-lua-syntax-candidates]]（评估清单——TCO/\z 已从候选转交付）、[[pyonlua-gc-stack-holes]]（清槽契约）。
