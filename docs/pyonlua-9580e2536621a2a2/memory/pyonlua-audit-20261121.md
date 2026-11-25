---
name: pyonlua-audit-20261121
description: ✅2026-11-21 全量代码审核修复轮（39 项四批）交付终态与四条硬教训（构建纪律/arena 静态/栈残留 poison/寄存器复位条件化）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_fa390bb4-d274-46fd-9e91-f69630766964
---

# PyOnLua 全量审核修复轮（2026-11-21，分支 pyasyncio）

✅ 已交付：四批 39 项 + 顺带存量洞修复。验收 **suite 95/95×（常态+stress×3）、单测 154/154**；新增 286-296 十一件（294/295/296 与 CPython 逐行一致；255_pathlib 一行 .out 修正——旧行锚定 bug）。详见 docs/已知问题.md 审核轮节。

- **A 编译器**：pyl_compile 补 ps.err（吞错族）/NestGuard 深度 250（thread_local 跨子解析器）/plc 深度≤200/寄存器绝对顶校验（基址+数量）/lexer \u 代理对+八进制+f-string 反斜杠奇偶/match-lambda 前瞻/uint8 上限族/zip DOS 时间戳+level/alloc 判空。
- **B GC/VM**：__del__ 预扫复活子图（gc_prepare_finalizers + gc.del_str 预解析保零分配）/setattr 首建 barrier×3/gc_suspend_touch+sweep_young 挂起协程不晋升（**双补缺一不可**）/CALL_LIST tt 校验/set &= 快照化/threads 自持引用+started 握手/shutdown 唤醒+等待重查/乘法界检/aio select 单位+epoll 去重/**weak_pending+finals 队挂根**（存量洞：排队回调闭包被同轮 sweep 释放）。
- **C prelude 16 项**：P1=WVD 同一性/zip_longest 哨兵/Counter mapping/datetime aware 时区；P2/P3 详见文档。哨兵用元组（`object` 非内建！）。

**四条硬教训（🔴复用必读）**：
1. **构建纪律**：改 pyl.h（结构体字段）后必须 `rm build/*.exe build/obj -r` 全量重建——时间戳增量会混链旧 .o，ABI 错位产生"偶发启动崩/threads 值损坏"假象，曾把二分法全部带偏。bisect 前必查 `grep -c "error:"` 且**删二进制**；stash 循环里 pop 用 `;` 连接会吞失败——用 `git status -c "^ M"` 计数验证。
2. **f-string sub_arena 维持 static thread_local**（A7 回退）：Codegen 成员化（每单元析构）会揭出存量 codegen 对节点生命的超窗依赖（await_regs_bug_repro 同族）→ 地址复用值损坏。REPL 增长问题挂起待根治。
3. **LIST_APPEND 后 nregs 复位必须条件化（仅 >200）**：无条件下沉破坏存量"参数区上方活跃寄存器"隐式依赖（threads+stress 值损坏 6/6→修复 6/6）。
4. **poison×stress×294 必断 = 存量"栈残留"家族，~~未解决仅记档~~ ✅已于 2026-11-22 根治**（见 [[pyonlua-294-poison-fix]]）：根因实为 weakref 僵尸回调队列（垃圾 weakref 入队+cb 未标活→同轮 sweep 释放→drain 执行僵尸→longjmp 残留 func 槽于活窗），非栈协议洞；死槽清写（Lua②）已作为防御层一并交付。weakref 测试须函数作用域+`sum([...])` 低寄存器搅动。subprocess 输出是 **str 非 bytes**。

关联：[[pyonlua-gc-stack-holes]]、[[pyonlua-weakref-p1-closeout]]、[[pyonlua-v012-stdlib-vmfixes]]、[[pyonlua-doc-audit-202611]]。
