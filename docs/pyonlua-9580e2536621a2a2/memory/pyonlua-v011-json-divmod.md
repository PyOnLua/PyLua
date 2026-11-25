---
name: pyonlua-v011-json-divmod
description: v0.11 json三档补齐+bigint D&C除法/右移阈值分派+bits_to_bi容量bug；上轮CALL IC/to_str两误列修正
metadata:
  node_type: memory
  type: project
  originSessionId: sess_4afad094-e245-494f-9ee5-9293296f4466
---

PyOnLua v0.11 json 三档 + bigint 除法加速交付（2026-11-21，suite 49/49 + 单测 148/148）。

**json 三档**：① default=（T_FUNCTION/T_NATIVE/**T_TYPE** 都可——str 是类型对象！产物不过钩子防死循环）+ 无钩子 TypeError（实例 __str__ 降级已废，170 同步）② 循环引用 ValueError（JCtx.active 集合，tuple 不作环根）③ ensure_ascii/indent(仅 None/2/4——yyjson 0.13 flag 形态)/sort_keys（yyjson 无该 flag，桥层自排：容器 pin 着 entries 根可达，键串记录 pin 槽批卸）。

**bigint**：
- **D&C 分治除法**（dc_divmod）：a>2b && b≥32 肢分派；不变式 u=q_hi·B^h·v+r_hi·B^h+u_lo 完全可自证（比死记 BZ 论文可靠——BZ 细节没把握时用可推导同族算法替代）；整树 freeze；bench 13334÷4293 肢×5=0.069s
- **右移阈值分派 4096bit**：小 n 走幂+Knuth D——**Knuth D 复杂度 O(商×除数)，小除数本来就快**（1Mbit>>65 位截断版反慢 2000 倍教训）；大 n 走 2^32 位截断
- **bits_to_bi 两真 bug**：① carry 全量重分配 O(n²) 内存（freeze 滞留 2.2GB OOM）→ 预分配；② **容量分母 30 错（每 10^9 肢实容 log₂(10⁹)≈29.9 bit，上界须除 29）**→ 越界写堆损坏静默 abort；打点法（fprintf stderr 三点）定位"打点全过死后于返回后"

**上轮两误列修正（勿再列待办）**：CALL 点单态 IC = v0.3.1 已交付（vm.cpp kind4 三形态）；bi_to_str = 逐肢 %09u 拼接 O(n)（base 10^9 设计初衷"十进制 I/O 免转换"），无 D&C to_str 需求。

相关：[[pyonlua-v05-bigint]]（Karatsuba/护栏）、[[pyonlua-json-capability]]（评估起点）。
