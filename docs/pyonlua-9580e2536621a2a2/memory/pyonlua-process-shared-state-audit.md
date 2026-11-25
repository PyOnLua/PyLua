---
name: pyonlua-process-shared-state-audit
description: 2026-11-23 进程级共享变量只读审计（多universe线程隔离核查）——唯一实义隔离破坏=random
  rng_state；第三方yyjson/miniz干净
metadata:
  node_type: memory
  type: project
  originSessionId: sess_8cbe2b72-4fdf-49ef-abc2-08f7b2835664
---

✅2026-11-23 全仓只读审计（用户裁定仅检查不修改）：C++代码+第三方库进程级共享状态 vs 多universe线程模型（threads每线程一VM）隔离要求。扫描口径全覆盖（文件作用域static/非static全局/函数内static局部/头文件static·inline变量/类静态成员/thread_local/once_flag/进程级API副作用），项目2.6万行+第三方2.9万行。

**🔴唯一实义隔离破坏：random模块 RNG**——`stdlib.cpp:214 static uint64_t rng_state`，无锁非thread_local，整个random模块（random/randint/randrange/choice/shuffle/uniform/sample/getrandbits共18处引用）骑此全局。三重问题：①一VM seed()重播种所有线程所有VM；②各VM序列交错不可复现；③uint64_t非原子RMW=C++ UB数据竞争。修复方向（未实施）=移入VM结构体与strtab/modules同级。

**🟡有锁共享（按设计，非漏洞）**：channel.cpp:59-64（g_m+两condvar+g_chans/g_threads map+g_next_id，注释明示进程级注册表全操作持g_m）；dylib.cpp:31-32（g_lib_m+g_libs，配合dylib永不unload终态）；import.cpp:196-197（g_plccache_mu+g_plccache_bad_dir写失败目录memo，用户裁定跨VM共享行为：一VM写失败全进程不再尝试）。

**🟢一次性初始化后只读（共享但安全）**：gc.cpp:136-138 GC类型注册表三数组（文档化设计"函数指针无状态多universe共享安全"，gc.cpp:1509 magic static初始化）；vm.cpp:1653 disp表（label地址=链接期常量静态初始化，运行期只读，无竞态）；aio.cpp:758 net_ensure_init的WSAStartup一次性（magic static+进程引用计数API，配对已文档化）；PYLUA_NO_PLC_CACHE env只读一次。⚠理论窗口=gc_register_type公开API（pyl.h:517）若嵌入方多线程运行期注册与其它线程GC分派无同步——仓内无运行期注册调用方，嵌入指南可补一句多线程宿主约束。

**🟠测试/调试设施（进程级已标注）**：runtime.cpp:47 g_alloc_fail_nth NTH注入（注释声明"多VM并发计数交错可接受"，测试场景单VM）；gc.cpp:18-19 pyl_dbg_dead_ptrs环形账本（全部读写点罩#ifdef PYL_VM_TRACE，仅trace构建存在）。

**✅隔离良好确认**：VM结构体成员即per-VM（strtab pyl.h:424/modules:435/aio_state:451）；thread_local用对（codegen sub_arena:1077/parser.h depth:45）；无once_flag/无srand·rand（m6盐=time+栈地址serial.cpp:60）/无setlocale·SetConsoleCP（cli argv转换纯函数）；localtime/gmtime/strerror=MSVC·现代glibc per-thread缓冲，平台域内安全（zip.cpp:147/stdlib.cpp:1319/aio.cpp:274）。

**✅第三方干净（勿重查）**：yyjson文件作用域仅两const表（hex_conv_table:1031/digit_table:7222）无惰性初始化标志无全局分配器钩子；miniz全部static const预计算（CRC表:98无惰性init标志；mz_error内static struct:602写常量后只读=形式瑕疵实际无害）；两头文件零static变量。

**rng_state改thread_local裁定（2026-11-23用户问询，仅答复未实施）**：✅可以——消除数据竞争+跨线程干扰，与本仓一线程一VM的threads模型匹配；平凡类型常量初始化无TLS动态init开销。⚠但=线程级隔离非VM级，两边界不覆盖：①同线程多VM（嵌入方宿主线程建两VM）仍共享一条流、seed()互相影响；②同线程vm_destroy后vm_create新VM继承余态，破坏"默认种子=黄金比例常量"的每VM确定性起点。仓内先例（sub_arena/parser depth）均选thread_local并注释接受跨实例共享残余——按此口径thread_local是可接受折中；严格VM级隔离则须移入VM结构体。当前CLI+threads用法thread_local足够。

复审触发条件：新增random相关功能/嵌入指南涉及多线程宿主/新增第三方库时。
