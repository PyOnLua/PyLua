---
name: pyonlua-v010-threads
description: v0.10 threads 交付：Lua 式多 universe 模型契约、aio per-VM/wake、写端绑定；v0.11 实例跨 VM 终态（serialize 全局表 register，threads.register 已取消）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b486b350-ee2c-4f14-adab-7b2cb7888446
---

v0.10（2026-11-20，pyasyncio 分支）交付 threads：**用户裁定采 Lua 单线程哲学**（非 GIL）——每 OS 线程独立 `vm_create()` universe，channel 消息传递 serialize 拷贝语义，不做 threading 兼容层。

**v0.11 实例跨 VM 终态（2026-11-21 验收单四项全达标，suite 50/50 + 单测 146/146）**：spawn args / worker return / channel 消息三通道可传实例（serialize C 标记）。**类还原统一走 serialize VM 级全局注册表**：`serialize.register(*cls)`（native `pyl_ser_register`，表承载 builtins `__ser_reg`——不碰 VM struct 布局）+ `serialize.registry()` 只读取表；**`serialize.loads(s)` 缺省自动查全局表**，显式 classes 参完全接管（白名单；**`{}` = 空白名单**——解任何类报 ValueError，该口径经用户问询后确认保留：白名单完整性>手滑容错，"显式参数优先"=全权接管）；dumps 侧永不需要表（`__getstate__` 驱动）。threads 侧：收包 6 处缺省调用（即查全局表）、`__th_main` 合成表 = 全局表 ∪ worker 模块级类（native `__th_mod_classes` 自动收集，同名以子 VM 侧为准）；worker 侧两条路并存——模块顶层 `serialize.register`（253_mod 固化）或零注册自动收集。**`threads.register` 兼容转发入口已按用户裁定取消（hasattr=False），唯 serialize.register**。固化：185 追加 register/缺省/空白名单/registry 四断言、253 三形态（253_mod 顶层 serialize.register）。未注册类名 → serialize ValueError。验收单"三处打包/解包点"与事实不符已记录（实链 6 loads 缺省 + 1 合成 + 2 dumps 无需表）。

**契约要点**：
- `spawn("模块.函数", args, channels=())`：函数 by-ref 传递（子 VM 重新 import；`__th_main` 驱动，经 `__th_call/__th_wrap_list` native 展开调用——**不用编译期星号调用/推导式**）；子 VM 继承 `vm->script_dir`（per-VM 化，run_suite 也要设）。
- Channel **写端生命周期绑定**（Rust-mpsc 型）：spawn +writers / 线程结束 -writers；归零且排空 → recv 得 `threads.Closed`——防写端死亡挂死读者（曾致套件 runner 死锁的真因）。单读者 arecv 约束。**同通道 send+recv 竞态**（demo 轮实证）：channel 先到先得——主问子答共用一条通道时主 recv 可能抢走自己 send 的消息使子永等；正道=双通道（请求/回复分离，examples/threads_demo.pyl）。
- aio per-VM：`AioState` 挂 `vm.aio_state`（pimpl）；`pyl_aio_warm`（登记等待前置，保证唤醒通道先于任何发送）→ `pyl_aio_wake`（Win=PQCS 投 `wake_ov` 哨兵 / POSIX=self-pipe 常驻 poller）；`pyl_aio_destroy` 对 warm 过的 VM **保留句柄不释放**（防在途唤醒竞态）。
- threads 模块**零 async def**：arecv/ajoin 同步返回 Future（就绪立即 set_result，挂起由 `_WATCH` + `_run_once` 轮首 `_drain` 收割变换）；asyncio 经 `asyncio._threads_drain/_threads_waiting` 注入点（空转判定含线程等待）。
- **threads 懒加载**：bootstrap 不编译；import.cpp 缓存未命中处挂 `pyl_run_threads_module`；channel.cpp thread_body 里子 VM 也要先调它。
- 锁纪律：持 `g_m` 期间禁 pyl_error/分配（longjmp 穿锁=死锁）；参数在协程栈为 GC 根 ⇒ 阻塞收发无需守护引用；wake 一律出锁后调。
- 退出：CLI 各出口 + run_suite 每文件后 `pyl_threads_shutdown(true)`（join 非守护/detach 守护；seized 防完成路径 UAF）。

**教训**：
- ~~存量 codegen 缺陷「跨编译单元寄存器基址泄漏」~~ **已于 v0.11 全部摘牌**（见 [[pyonlua-v010-bytes-datetime-gc]]）：①③根因=strtab 扩容掩码（重复驻留→绑定错乱），②根因=调用实参星号与 NK_Comp 生成器标志共用 Node.star（修复=独立 Node.unpack，套件 245）。懒加载/零 async def/native 化规避已非必需（保留懒加载以控默认编译足迹）。
- 父会话并行共享工作树：曾把编译器 bytes 改动 stash 走致基线漂移；归因先 `git archive HEAD` 隔离构建对照（HEAD build.sh 在新树有 yyjson strip 嵌套坑）。
- mimosa hook 拦 bash/python 写源码文件（含 heredoc）——源码一律走 Edit/Write 工具。
