---
name: pyonlua-v011-serialize-native
description: v0.11 serialize迁native(协议v2字节口径,30×+)/gc_pin读回UB教训/与pickle性能同量级
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

PyOnLua v0.11 serialize 迁 native 底座（2026-11-20，suite 48/48 + 单测 148/148）。`src/core/serialize.cpp`（~480 行）替换 SERIALIZE_SRC 脚本库（删 248 行），stdlib 经 new_module/mod_fn 挂模块（json 同机制；new_module 是 stdlib.cpp 内 static——跨 TU 注册走"导出 NativeFn + stdlib 挂接"模式）。threads 脚本 `import serialize` 零改动换底座。

**协议 v2**：`s<len>:` 长度改字节口径（脚本版字符数；185 期望经核对零改动——错误用例只打类名、截断段不含 str）。错误消息格式保持 "serialize: \<msg\> at \<pos>"。实例 C 机制（state 先求值后 memo；dec 侧 refs 先压后 setstate）与 memo 时机逐行为对齐。

**VM 级全局注册表（2026-11-21 增）**：`serialize.register(*cls)` 按类名入表（表承载 builtins `__ser_reg`——不碰 VM 布局）；`serialize.loads(s)` 缺省自动查表，显式 classes 参完全接管（`{}`=空白名单，None 视同缺省）；`serialize.registry()` 只读取表（threads 合成基底）。threads 实例跨 VM 与用户持久化场景共用此表（见 [[pyonlua-v010-threads]]）。

**性能**：同负载对拍（2×1000 项往返）脚本版 4.76s → native 0.005s = **952×**（脚本版逐字符方法调用+切片/拼接分配三重开销；预估仅 5~15× 是因为漏算了每字符方法调用开销）；20×5000 项 native 0.29s ≈ native pickle（0.15s）同量级。

**核心教训（O2 UB 排障实录）**：
- **freeze 下分配的堆指针全程有效——勿用 gc_pin+读回模式**：`gc_pin(vm, v_ptrv(pyl_strvalue(...)))` 后 `(Str*)vm.co->stack[pin]` 在 -O2 下段错误、-O0 不现（UB 被优化放大）；repr/str 类返回堆指针的调用在 freeze 区直接持有返回值。排障特征：行为随堆状态飘（同值字面量过/变量崩）、release 崩 debug 绿
- set/frozenset 共用 T_SET（frozen 位分流），无独立 T_FROZENSET 标签
- bi_from_base 只收无符号数字串——负数十进制升 bigint 要跳符号位自行置 neg
- MinGW 下 addr2line 对 SEH 回溯 rva 无效；nm（0x140000000 基）+ rva 相加可定位函数区间

相关：[[pyonlua-v011-pickle]]（native 编解码先例/框架来源）、[[pyonlua-v011-serialize-full]]（前轮全型补齐，A/R 标记语义）。
