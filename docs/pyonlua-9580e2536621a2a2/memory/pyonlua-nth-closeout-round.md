---
name: pyonlua-nth-closeout-round
description: ✅2026-11-23
  NTH收口轮+N=1050/757存量案全清勿重复：osp裸Module+同族17窗补挂根；757=emergency整程晋升无补登记→重生对象OLD持有者裸边被minor误收(gc_full尾补登记修复)；step-1全谱6401探针零崩溃——预清序/A/B档位/%p无0x前缀教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b525835d-c03f-4a96-832c-6ed160d0b757
---

✅2026-11-23 NTH 无保护帧窗口收口轮已交付（luagc 分支），勿重复实施。

**定因**（三路勘察+addr2line/nm 符号级定谳）：NTH 三态全落 bootstrap（stdlib 21 模块急载 ~6000 分配）——2000 类=未冻+裸 C 局部窗真 UAF（emergency gc_full 扫仅 C 局部对象→重试成功→用尸）；3000 类=编译冻结窗无帧抛错 fail-fast；gen_class:1470 `body_proto->flags|=` 空指针写=原 NTH=1500 真身（finish_proto 返 null 未判，存量潜伏）。

**修复面**（全程复用 [[pyonlua-borrow-round2-wkd-del]] 之后 0d8da35 交付的守卫机制 PinGuard/Rooted<T*>/IterGuard/pin_frame 水位——用户裁定用新机制，勘察确认其 L3 试点已覆盖 repr/channel/import/stdlib 部分位点）：A 级装载器四函数（prelude rt_run_prelude/exec_std_module、import exec_module_proto/ensure_package）水位式挂根；B 级注册助手 8 处 Rooted；C 级 n_print/repr 六处/n_extend→IterGuard；咽喉点扩容=dict_set 首插钉 d/k/v+扩容钉 k/v、list_push/bytearray_reserve 扩容连容器自身钉；判空批=finish_proto 7 处+5 调用点+c3_merge+初栈+**trav 判空化五函数**（v_ptrv(nullptr) 带 0x7FFC 标签=mark 解 null）；CLI pyl_set_fatal_anchor（线程号校验）+pyl_throw 无 recover 跳锚+main setjmp=干净致命错 exit(1)；F1=pyl_pcall 落地回滚半压帧（快照 entry_ci/top 弹帧+水位收缩，try_call 2000 错参实证）。

**🔴 预清序教训**（两轮回归实证 N=500/775）：构造点先清字段必须 ①计数器先归零（nupvals 垃圾上界=trav 越界读 upvals[]）②**先定 upvals 数组指针再经它预清槽位**（倒序=写未初始化指针）。trav 判空化与构造点预清是双层防御，缺一即崩。

**🔴 性能 A/B 档位教训**：对比二进制必须同档构建——曾误用 apicheck(-O1+validate 每 GC 常驻) 对 release(-O2) 得 13× 假回归（虚惊）。终测：stress +1.6% 噪声带内、常态持平略快。

**门禁**：tools/nth_sweep.py（N∈[100..6500] step25 分类自愈/干净致命/崩溃红灯，可入 CI）——修复前 10 崩溃带→修复后 1 点。

**✅ N=1050 存量案已清（2026-11-23 同日第二案，勿重查）**：真身=stdlib.cpp rt_register_stdlib 的 **os.path 模块（osp）**——唯一不经 new_module 的裸 Module*（1859 裸 gc_alloc→1872 才注册进 os->globals），mod_fn(osp,"splitext") 内分配触发 emergency 扫走 osp+globals 子树，野 d 入 dict_set（stdlib.cpp:1868 行级定谳）。修复=Rooted+预清序（new_module 同口径）+同族 17 窗一并收口（sys.path/argv/version 串与双元组/maxsize/executable/prefix/sep/environ/键值双首现互为裸窗对（platform/byteorder/os.name/pathsep）/make_environ k 裸跨 v 创建×2 分支/z_reg_native/__sub_spawn）。

**✅ N=757 存量案已清（GC 级真缺陷，同日第三案）**：emergency gc_full 的 sweep_survive_major **整程晋升全部幸存者升 OLD 但无补登记**（sweep_young 晋升路径有 900 行补登记，整程路径没有）+major_finish 清 rem；gc_alloc 重试对象生于清扫后（NEW）落入 OLD 持有者字段（new_module 的 m->globals 实证）=无登记 OLD→幼年边→下轮 minor 跳过 OLD 子图→重生对象以 AGE_NEW 被 sweep_young 误扫（[swp] age=0 minor=1 实测；os 模块 globals 悬垂→318 尸体级联→布局相关崩溃/堆腐）。**修复=gc_full 尾把全部容器型幸存者 TOUCHED+入列记忆集**（下个 minor 全堆重扫一遍；emergency 罕见一次性代价可接受；Lua grayagain 同型）。

**🔴 新教训**：①MinGW `%p` **无 0x 前缀**——对账正则强求 `0x[0-9a-f]` 会全程零命中假阴性（本案多绕数轮）；②python 内联/ heredoc 写 C 字符串 `\n` 双重被吃——法证脚本一律 Write 落盘+chr(92)；③trace 档全量 bootstrap 逐 OP 打印超时不可用，法证用 release 探针（gc_alloc/pyl_realloc_checked 计数+地址+ra0）+sweep_release 全量日志+构造点自报三板斧；④"栈+容器图零持有者的悬垂"必在根集裸数组或协程五值字段（gen_func/gen_args/resume_arg/yield_value/pending_exc）——abort 法证已扩覆盖并**保留**（report_still_referenced 扩 14 字段族+根集反扫块）。

验收：release 115/115×4 档+tests 95/95+check 档零命中；apicheck 115/115+validate 零；nth_sweep 10→1；A/B 无回归。

**✅ 全案终态（2026-11-23 二案收口后）**：nth_sweep **step=1 全谱 100..6500 两轮复验（12,802 探针）零崩溃零异常**；suite 116/0、C++ 95/0、trav_check 零命中。N=2341 曾在首扫单次显影（tt=34 越界 abort）——复验 12,802+锤击 1,101 探针零复现，判定为修复族闭合后的超低概率残影（1/6401→0/12802），未再追。gc_full 补登记代价=每次全量回收 O(堆) 记忆集登记+下个 minor 全堆重扫一遍（emergency/stress/collect 罕见路径，常态零成本；stress 套件时长无明显变化）。

相关：[[pyonlua-hardening-validate-round]]（本轮是其记档缺口的收口）、[[pyonlua-construct-window-fix]]（1211c4b 同族）、[[pyonlua-builtin-reflect-eval]]。
