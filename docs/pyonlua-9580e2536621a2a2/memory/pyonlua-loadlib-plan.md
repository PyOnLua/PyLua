---
name: pyonlua-loadlib-plan
description: 二进制扩展库(仿Lua5.4 package.loadlib)完整设计+用户已裁定项(2026-11-21,30函数终稿,三次呈报未获批实施)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

二进制扩展库（loadlib）完整设计轮（2026-11-21，计划三次呈报 ExitPlanMode 均未获批准实施——**设计定稿、待批**；用户在批前多轮深挖 ABI 细节：函数职责、对象传参能力、逐类型操作盘点）。动机：集成 sqlite/图形/硬件类重 native 依赖不膨胀核心仓。承接 [[pyonlua-plugin-arch-stdlib-roadmap]] 方案 B 并具体化（.pil 入口名由 pyl_plugin_init 改定为 pyl_module_<名>）。

**用户已裁定**（AskUserQuestion 逐项拍板）：
- 内建函数 `loadlib(path, entry)`（仿 open/print 先例；不建 package 模块、不挂 sys）
- import 自动集成本轮一并做：.pyl 全 roots 失败后第二轮探 `<root>/<name>.pil`（点分→子目录），调 `pyl_module_<点换下划线>`（import a.b → a/b.pil + pyl_module_a_b）→ 期望 T_MODULE → 入 vm.modules + ensure_package 挂父包
- 入口名 `pyl_module_<模块名>`（用户自定，否掉了推荐的 pyl_open_）
- 本轮纳入 setattr + T_PLUGIN 插件对象类型（勾"补 setattr+对象类型"档）

**技术定稿**：ABI 走函数指针表（插件零链接宿主符号，免 exe 导出/-rdynamic）+ 每调用首参传 api 表；`pyl_ApiV1` v1 = **30 函数**+4 常量(PYL_NONE/TRUE/FALSE/UNDEF 头文件宏)——实参(arg/nargs/kwarg)/typeof+truth/构造9(new_int..new_object)/写侧5(list_push/dict_set/module_set/setattr/**setitem**)/读侧7(str_data/bytes_data/as_int/as_float/len/getitem/getattr)/pcall(保护式,异常不longjmp穿插件帧)+raise(RuntimeError)/pin-unpin。**关键修正史**：初版 22 函数有"只能写容器不能读"窟窿→补 len/getitem/getattr/truth；对象支持三层结论：L1透传够/L2写缺setattr/L3自有对象需 T_PLUGIN；逐类型盘点又发现读写不对称（有泛化 getitem 无 setitem）→用户裁定补泛化 setitem（"同族对偶自查"教训适用场景）。

**逐类型口径**（盘点定稿，文档要点）：int=new_int 全 int64 域超 int48 自动升 bigint（对插件透明）/as_int 超域或 bigint 超 int64 →ok=0/等值比较可直接 u64==(int48 规范编码)；str=new_str(UTF-8)+str_data(字节指针+n,**非NUL结尾**)+len=**字符数**（与 str_data 字节数两口径，文档大字）/getitem 单字符/拼接无 api=C buffer+new_str 惯例；bytes=new_bytes+bytes_data(兼容收 bytearray 只读)+getitem 返 int/bytearray 构造与写 v1 无；list=new_list+list_push(仅尾插)+len+getitem(正负索引对齐VM)+setitem；dict=new_dict/dict_set/getitem/len；set 仅 typeof 可辨无构造。

**T_PLUGIN 对象**：`PluginObj{GCObject h; pyl_obj_hooks* hooks; void* self}`，TypeTag+PrimKind 尾插；hooks={struct_size,type_name,getattr 分发(new_function(方法,self)),setattr 可NULL=只读,free(GC sweep期禁碰VM)}；仿 Channel(pyl.h:226)句柄先例+gc_free_payload(Regex prog 同款)；**self 禁持 pyl_value**（无 mark 钩子=最大雷区留v2）；已知 quirk：c.add is c.add 为 False（每次访问现场造函数值）。

**GC 安全协议**：不变式=插件内 GC 只发生在 api 调用内部→(a)分配性 api 自动 pin 参数 (b)跨 api 调用持值须显式 pin (c)实参区栈上有根恒有效。其余契约：.pil 扩展名(LoadLibrary/dlopen 完整路径任意扩展均可)；库进程级去重 refcount 永不卸载；同一 .pil 多 VM 加载=插件须可重入；插件限本 VM 线程禁自起线程；无沙箱(受信原生代码,同Lua)；`"*"` 仅加载返回 True；可选符号 pyl_abi_version() 探测拒载。

**v1 明确不含**（尾加预留）：iter/next、repr/str、new_tuple、eq、mark 钩子、ref/unref 长期引用(pin 仅临时根)、pcall kwargs、new_bigint(bigint 位数级访问)、bytearray 构造/写、new_slice、new_set、弱引用/GC控制/线程接入。str/bytes 拼接与数值比较非 api（C buffer+new_str / as_int 后 C 侧比较，文档标准做法）。

**实施锚点**：src/core/dylib.cpp(LoadLibraryW/dlopen 平台分叉仿 aio.cpp:27)+src/host/pylua_ext.h(纯C99自含)+src/runtime/loadlib.cpp(g_api表/trampoline/VM+2字段ext_args_base·ext_kw/顺带实现 pyl.h:662 悬空的 native_register_module)+import.cpp:126 搜索环加 .pil 轮；测试=suite 272(实现时查号,当时max 271)+tests/ext 门禁(PYLUAPATH=../../build)+examples/loadlib_demo；验收含 STRESS/POISON/GUARD 三开关。规模估 1600-1900 行 2-2.5 天。勘察事实：仓库全量 grep 无任何 dlopen/LoadLibrary；NativeFn(pyl.h:197)天然 lua_CFunction 同型，Native.user 承载桥接盒；import 无 loader 链（缓存→.pyl 硬编码）；sys.path 不被 import 读取。

相关：[[pyonlua-plugin-arch-stdlib-roadmap]]（A 静态可选编译仍独立有效）、[[pyonlua-abi-object-passthrough-qa]]（宿主侧 Engine Conv 对照——本轮是脚本侧插件 ABI，正交）、[[pyonlua-gc-stack-holes]]（pin/栈契约邻域）。
