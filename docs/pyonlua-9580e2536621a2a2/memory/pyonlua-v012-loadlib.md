---
name: pyonlua-v012-loadlib
description: v0.12 二进制扩展库 loadlib/.pil 交付终态：30函数C
  ABI表+T_PLUGIN对象+import集成；教训(typeof关键字/回收验证函数作用域/CMake4存量不兼容)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**loadlib 二进制扩展库已交付**（2026-11-21，pyasyncio 分支，仿 Lua 5.4 package.loadlib，方案经四轮用户裁定：内建 `loadlib`+import 一并集成+入口名 `pyl_module_<模块名>`+补 setattr/setitem+T_PLUGIN 对象类型）。

**终态形态**：
- `src/host/pylua_ext.h`：公共 C ABI（纯 C99 自含；**30 函数表** + `pyl_obj_hooks` 钩子表 + PYL_NONE/TRUE/FALSE/UNDEF 常量；表布局冻结只能尾加）；`src/core/dylib.cpp`（LoadLibraryW/dlopen(RTLD_NOW|RTLD_LOCAL)；进程级注册表路径去重 refcount **永不卸载**）；`src/runtime/loadlib.cpp`（api 表实现+trampoline+`vm.ext_args_base/ext_nargs/ext_kw` 帧上下文保存恢复+ExtFn 盒 immortal malloc）
- T_PLUGIN：TypeTag/PrimKind 尾插、gc_register_type（trav 空、free 调钩子）、object.cpp get/setattr 分发分支、repr `<plugin object 名>`；serialize 默认拒绝不跨 VM
- import：.pyl 全 roots 失败后第二轮探 `.pil`，入口 `pyl_module_<点换下划线>`（import a.b→a/b.pil+pyl_module_a_b）
- pin 协议（规则 a 宿主自动 pin 参数/规则 b 插件跨调用持值显式 pin；gc_check 仅 VM 指令边界——pin 是保险带）已全文入 docs/插件开发.md

**契约问答存档（2026-11-21 追问澄清）**：两规则完备性口径——GC 只可能在 api 调用内部触发（插件 C 代码无安全点），调用内规则 a 兜底、调用间规则 b 兜底，无第三种裸奔时机；arg() 实参在协程栈有根**恒免 pin**；pcall/getitem/getattr 返回值同规则 b。new_tuple 排除理由：读侧 len+getitem 已覆盖元组入参、单值返回约定下 list 够用（脚本解包不挑类型）、ABI 永久承诺首版窄、表尾加零成本——真需求出现时 `new_tuple(vm, const pyl_value*, int)` 尾加即可。
- 验收全绿：suite 73/73（**276_loadlib**，编号被并发会话推到 275 故用 276——查号规则再证）×常态+stress；单测 147/147；tests/ext 门禁（import 集成/双 loadlib refcount/200 插件对象 gc.collect 全回收 free 计数/churn/threads 双 VM 可重入）×常态+stress+poison+guard；examples/loadlib_demo

**四教训**：
- 🔴 `typeof` 撞 GNU C 关键字（C 模式下保留字）——公共 ABI 命名须避开 typeof/and/or/not 等；改名 `type`（从 lua_type）
- 🔴 GC 回收验证脚本：对象必须在**函数作用域**内制造（帧弹出清槽→不可达）；模块级寄存器残留保活（259_weakref 同理，Lua 同型语义）——ext 门禁首跑 freed=0 假阴性
- 保护式 api 忘写 `*err`（x_getattr 曾把异常对象当正常值返回——打印出 `'P' object has no attribute...` 即此症状）；错误通道要成对检查 rc 与 err 出参
- CMake 4.0.3 与仓库存量 yyjson `execute_process(tar --strip-components)` 步骤不兼容（configure 必挂，手动解压绕不过——每次 configure 重跑）——**存量环境问题非 loadlib 引入**，构建正道 build.sh（已产 4 件套含 testext.pil）

**计划偏差（已获批准范围的合理调整）**：new_int/as_int/as_float 带 pyl_vm* 参（核心 API 需要 VM 引用）；typeof 枚举增 PYL_T_OTHER（file/regex 等其余句柄类）；入口调用经 T_NATIVE trampoline 而非直调（C 签名无法 extern "C" 匹配 NativeFn 的 C++ 引用形参）。

相关：[[pyonlua-plugin-arch-stdlib-roadmap]]（B方案终态落地）、[[pyonlua-backlog-difficulty]]、[[pyonlua-v012-stdlib-vmfixes]]（同分支并发轮）。
