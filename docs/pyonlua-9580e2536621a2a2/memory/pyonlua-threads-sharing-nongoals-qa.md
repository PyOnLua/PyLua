---
name: pyonlua-threads-sharing-nongoals-qa
description: threads 纯脚本用法契约/跨线程共享方式与共享类型可行性判定/四大非缺口理由/可变默认值实测；实例跨 VM 已终态交付（serialize.register 全局表，threads.register 已取消）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_2e2fff36-2804-4ea8-b5d8-b61508e35983
---

PyOnLua 架构答疑轮（2026-11-20，pyasyncio 分支）沉淀。相关：[[pyonlua-v010-threads]]、[[pyonlua-v09-aio-embed]]。

**threads 纯脚本多 VM 用法契约**（套件 240/241 实证，236_thmod 为 worker 样板）：
- `threads.spawn('模块.函数', args=(), channels=(), daemon=False)`——worker **必须放独立可 import 的 .pyl 模块文件**（子 VM 重新 import；函数对象跨不了 VM）；channels 前置接线，子线程以 `f(*(channels + args))` 调用。
- API：`channel(cap)/send/recv/try_recv/close`（关闭排空后 recv 抛 `threads.Closed`）、`join(t)`（返回值 serialize 拷贝；子线程异常→RuntimeError('thread failed: …')）、`is_alive`；async 版 `arecv/ajoin` 返回 Future（发送方 `pyl_aio_wake` 唤醒等待方 VM 事件循环）。
- 约定：传值全 serialize 拷贝（不可序列化对象传不过去）；子线程不 print（输出交错不确定）。

**跨宿主线程共享数据方式**（裁定顺序）：①channel 消息传递（拷贝语义）；②共享可变状态唯一正道=下沉 native 层（C++ 状态+std::mutex/atomic，各线程 Engine 经 def_fn/def_class 绑定；mutex 合法域只在进程级 native 层）；③宿主中转值拷贝；④OS 级。红线：跨线程不得触碰另一 VM 的任何 GC 对象/Value；单 VM 的 pyl_* 只能在其所属线程调。

**"自带锁的共享数据类型"可行性判定**（用户问、仅判断未实现）：可行——但仅限「id 句柄 + 进程级 native 注册表存储 + serialize 拷贝进出」形态（与 T_CHANNEL 同构，channel.cpp 机制全现成）；仅顶层原子 RMW 原语（get/set/incr/cas），嵌套原地修改必 footgun。不可行部分=免拷贝共享 GC 对象图（跨堆引用被 GC 回收/无法追溯，加锁救不了生命周期；要支持等于放弃多 universe 裁定引入共享堆）。

**四大非缺口理由**（技术方案 §8.9）：os.system=注册即拒（stdlib.cpp os_system，RCE 最大出口，安全默认同 aio 仅环回；可信由宿主 def 开放）；metaclass=类创建/实例化路径被任意脚本可调用侵入→v0.6 IC 命中假设全要重验的热路径税；sys._getframe=帧是裸寄存器槽，暴露=栈篡改+冻结后续优化；__del__ 复活=GC 对 VM 可重入（现设计 GC 期间绝不跑脚本代码，File 兜底 close 是 gc_free_payload 纯 C 释放），替代=with/Engine 显式生命周期。

**可变默认值实测**：会话中 `build/pylua -c` 实测 `f(acc=[])` 跨调用累积（[1]→[1,1]），代码证据 OP_SETDEF def 时一次挂 `fn->defaults`（vm.cpp:1392）+ 调用路径直接拷贝 Value（vm.cpp:634）= CPython 同型。⚠️ 与 [[pyonlua-v010-bytes-datetime-gc]] 所记「v0.11 默认值调用期求值」矛盾——答疑二进制可能是旧构建，下次回答此题前须重新实测当前源码。

**实例跨 VM 通道**（✅ 2026-11-21 终态交付，验收单四项全达标）：`serialize.register(Point)` VM 级全局注册表（builtins `__ser_reg`）+ `loads` 缺省查表（显式 classes 优先，`{}`=空白名单）+ threads 收包点全部接入；worker 侧=模块级类自动收集（`__th_mod_classes`）或顶层 `serialize.register`；`threads.register` 转发入口已按用户裁定**取消**（唯 serialize.register）。语义五点不变（拷贝两侧独立演化/同名+`__setstate__` 兼容契约/跨 VM 无身份/嵌套查表/白名单无任意执行）。固化 suite 185（三语义四断言）+ 253（三形态）；勿再列待办。
