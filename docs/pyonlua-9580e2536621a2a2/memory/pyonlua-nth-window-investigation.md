---
name: pyonlua-nth-window-investigation
description: 🔄2026-11-23 NTH无保护帧窗口缺口调查已开案(plan
  mode,三路Explore在途未结)——含崩溃rva法证数据(勿重新复现抓取)与两个主嫌疑假设
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b525835d-c03f-4a96-832c-6ed160d0b757
---

🔄开案中（2026-11-23，[[pyonlua-hardening-validate-round]] 记档的存量缺口用户指令"检查该问题"，plan mode 三路 Explore 已派出**尚未回收结果**——恢复时勿重派，直接收割）。

**问题**：`PYLUA_ALLOC_FAIL_NTH=N` + `-c "print(sum(range(5000)))"`：NTH=500~1500 emergency 自愈正常；NTH≈2000 崩 0xc0000005；NTH=3000 走 "pylua internal: throw outside execution" fail-fast；NTH=7 命中 bootstrap 早期 "exception class #19 not initialized"。

**已固化的法证数据（勿重新抓取）**：崩溃回溯模块内 rva 跨两次构建稳定：#0=0x53bb(崩溃指令)、#7=0xa350、#8-#12=0x106559/0x103f91/0x10a1ed/0x103fc1/0x100237(疑 pylV_execute 大函数区间)、#13=0xc00f、#14-#15=0x55a6d/0x567a9、#16=0x6bf29、#17=0x1e68f8(近 CRT/main)。帧形=main→CLI 运行逻辑→execute→小函数 a350→小函数 53bb 崩——符合 execute 调 pyl_* 助手触发 emergency 后 UAF 形态。

**主嫌疑假设（待证）**：① 2000 位点=emergency gc_full 在某 native 分配点扫掉仅 C 局部持有的 GC 对象（1211c4b 构造窗同族漏网）；② 3000 位点=pyl_error 时 vm.recover==null（无 execute 帧窗口）走 fail-fast——语义可接受（CPython 启动期 OOM 也死），2000 的静默腐坏才是必修项。

**环境教训**：plan mode 下 Bash 只放行白名单只读命令（git log/status/diff、grep、sed -n、ls 等）——跑 pylua 二进制（会写 build/Lib 下 .plc 缓存）和 nm/objdump 均被拦；符号映射只能托 Explore 子代理或留待实施阶段。计划模式三限制是本轮调查只能静态开局的原因。

三路 Explore 分工（回收时对号）：A=pyl_error/recover 传播链+无保护帧窗口清单；B=启动分配量普查(第~2000次分配落哪阶段)+sum(range(5000))执行期分配点+无pin裸指针残留盘点；C=rva符号映射+CRASH/BACKTRACE打印器定位+303 NTH验证矩阵形态。
