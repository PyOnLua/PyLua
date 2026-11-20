# PyOnLua v0.12 标准库扩充轮（9 项，__slots__ 延后）

## Context

CLI 是本语言首要形态，标准库缺 CLI 工具生态：现只有裸 sys.argv（且恒为空）、random 仅 5 函数、I/O 只有 asyncio 形态、无 weakref/日志/路径对象/参数解析/性能采样。本轮按用户裁定交付 9 项；`__slots__` 涉及 Type/Instance 布局 + kind4 属性 IC 双路径 + gc_trav/serialize 适配（GC 红灯与 IC 教训敏感区），**延后单独一轮**。仓库 grep 确认 9 项均无半成品。

## 现状关键事实（已探查验证）

- 脚本库形态：`src/runtime/prelude.cpp` 内嵌 `*_SRC` 原始字符串，`rt_run_script_modules`（prelude.cpp:2000）注册；native 模块：`src/runtime/stdlib.cpp` `new_module`/`mod_fn`（:28-48）；CMake GLOB `src/*.cpp` 新文件自动纳入；主构建 `bash build.sh`
- `sys.argv` 恒空（stdlib.cpp:1045；cli/pylua_main.cpp:188-193 丢弃脚本后参数）→ argparse 前置依赖
- `print` 仅收 sep/end（runtime.cpp:44），无 `file=`、无 sys.stdout/stderr
- GC：`gc_minor`（gc.cpp:598）与 `major_atomic`（:550）均在 propagate 与 `sweep_full` 之间有明确窗口插 weakref 清理；`gc_register_type`（:178）可注册新 TypeTag（channel.cpp 句柄式先例）；`gc_check`（:618）是现成安全点
- `__truediv__` 运算符重载已支持（vm.cpp:126）→ pathlib 的 `/` 可用；@property 有历史编译缺陷记录（datetime 回避）→ pathlib 设计避开
- aio.cpp（IOCP/epoll）有 getaddrinfo 辅助；fd 恒非阻塞、无阻塞包装；`__net_*` 以 `__` 前缀挂 builtins 的先例（runtime.cpp:1126）；asyncio.start_server 现为回环限定
- 测试：`tests/suite/NNN_name.pyl`+`.out` 黄金输出，最高 253，**新增从 254 起**，只增不减；`./build/pylua --test-suite tests/suite`；`PYLUA_GC_STRESS=1` 复跑全量是验收口径

## 实施四阶段（风险递增，逐件全绿再推进）

### 阶段 1：native 小件（stdlib.cpp / cli / runtime.cpp）

1. **sys.argv 填充**：cli/pylua_main.cpp 收集 script（或 `-c`）之后的剩余参数 → 新 `pyl_set_argv(VM&, int, char**)`（stdlib.cpp）改写 sys 模块的 argv list；argv[0]=脚本路径（-c 时 `'-c'`）；suite runner 不填充（argparse 测试显式传参列表）
2. **sys.stdout/sys.stderr**：T_FILE 对象加 `std` 标志（fp=nullptr，运行时解析 `vm.out`/`vm.errout`——suite 捕获重定向兼容）；std 流禁 close/fclose（GC free 钩子跳过）；`n_print` 增 `file=` kw
3. **random 补全**（rd_* 家族就地扩展）：`randrange(start,stop[,step])`/`uniform(a,b)`/`sample(pop,k)`/`getrandbits(k)`；`seed()` 无参用时间熵；既有 5 函数不动
4. **os 补全**（stdlib.cpp）：`getpid`、`environ`（启动快照 dict）、`name`（'nt'/'posix'）、`curdir/pardir`、`walk(top)`（std::filesystem + error_code 重载，返回 (root,dirs,files) 列表）；`os.path.abspath`

### 阶段 2：脚本库四件（prelude.cpp 新增 *_SRC）

5. **ARGPARSE_SRC**：ArgumentParser(prog/description/epilog)、add_argument（位置/`-f`/`--flag`、action store/store_true/store_const/append/count、default/type/choices/required/help/dest/metavar）、parse_args(args=None)、Namespace、add_subparsers/set_defaults、format_usage/format_help、error()→stderr+sys.exit(2)（硬退出与 CLI 观感一致，测试只测 format_* 与合法解析）
6. **PATHLIB_SRC**：Path 类：`/` 拼接（__truediv__）、name/stem/suffix/parent/parts（**__init__ 预计算，避开 @property 旧坑**）、exists/is_file/is_dir、cwd() classmethod、iterdir 生成器、read_text/write_text/read_bytes/write_bytes、mkdir、__repr__ 按 os.name 输出 `WindowsPath('...')`（与 CPython 对齐，.out 可机生）
7. **LOGGING_SRC**：Logger/getLogger 注册表、级别常量、debug/info/warning/error/exception/critical/log、StreamHandler/FileHandler/RotatingFileHandler（maxBytes/backupCount，os.rename/remove 轮转）、Formatter（%(asctime)s/%(name)s/%(levelname)s/%(message)s）、basicConfig(level/format/filename/filemode)、setLevel/addHandler
8. **TaskGroup**（ASYNCIO_SRC 追加）：`TaskGroup.create_task` + `await tg.join()`（语言无 async with）；异常组=脚本级 ExceptionGroup(BaseException) 持 .exceptions（无 except*，文档注明）；无取消基建→join 等全部结束后抛组

### 阶段 3：同步 socket（native 底座 + 脚本面，asyncio 同构）

9. **aio.cpp 追加阻塞原语**（复用其 getaddrinfo/地址辅助，ensure WSAStartup）：`__sock_connect(host,port)→fd`（阻塞 socket，不经 IOCP 注册）、`__sock_send(fd,data)`、`__sock_recv(fd,n)→bytes`、`__sock_close(fd)`、**`__sock_bind_listen(host, port)→(fd, port)`——host 可为 `''`（INADDR_ANY 全接口，CPython `bind(('',port))` 语义）/ 具体本机 IP / `'127.0.0.1'` 回环；port=0 自动分配并返回实际端口**、`__sock_accept(lfd)→fd`；runtime.cpp 以 `__` 前缀挂 builtins
10. **SOCKET_SRC**（prelude.cpp）：`socket.socket` 类（connect/send/sendall/recv/close/accept + listen 工厂）CPython 观感 API + 模块级便捷函数；listen 全地址绑定能力（同上语义）；asyncio.start_server 的回环安全默认**维持不变**（本轮仅同步 socket 放开）

### 阶段 4：GC 相关两件（风险后置）

11. **weakref（native）**：TypeTag 尾插 T_WEAKREF；`{GCObject; referent(不 trav); callback(trav)}`；trav 只标回调不追 referent；`weakref.ref(obj[,cb])`→可调用对象（vm.cpp precall 增 T_WEAKREF 分支：deref 或 None）；**VM struct 挂链表头**（VM 加字段安全；Coroutine 禁改——既有教训）；清理点=gc_minor 与 major_atomic 的 propagate 后 sweep 前，死亡谓词与 sweep_one 共享（提取 helper 防两处漂移）；回调延迟到 gc_check 入口 drain（freeze 守卫 + pyl_pcall 吞错）——若回调链不稳则降级"存储不调用"记已知问题（缓存主用例不需回调）；serialize 拒收 T_WEAKREF（跨线程拒传，与 channel 句柄同口径）
12. **cProfile 采样器（native）**：VM 增 `void* prof`（pimpl：name→计数直方图+采样计数器）；采样挂 gc_check 入口（既有安全点，freeze/编译期自然跳过）；记 ci 顶帧 `proto->name`；`cProfile` 模块 enable/disable/reset/counts()/print_stats(top=10)

## 测试与验收

- 新增 suite：`254_argparse`、`255_pathlib`、`256_logging`、`257_taskgroup`、`258_socket`+`258_sock_mod`（threads 辅助模块先例同 253_thcls_mod：worker 起 server——显式绑 `'127.0.0.1'`（避免 0.0.0.0 触发防火墙弹窗造成测试不确定），全接口绑定能力文档注明；主线程同步 client 收发）、`259_weakref`（gc.collect 后 `wr() is None`）、`260_cprofile`、`261_osrand`（os.walk/environ/getpid + random 新函数以 seed 确定性序列断言）
- .out 生成：pathlib/logging 用 CPython `python -X utf8` 机生（API 对齐子集）；其余手写
- 每阶段：`bash build.sh` → `./build/pylua --test-suite tests/suite` 全绿 → `PYLUA_GC_STRESS=1` 复跑全量 → `./build/tests`（144 项不回归）；weakref 专项加 gc_bug_repro.pyl 风格悬挂探针（崩溃即红线）

## 文档

使用说明.md §6 stdlib 表补 9 项 + sys.argv 行为；已知问题.md v0.12 交付记录 + backlog 勾销（__slots__ 标注"延后单独轮"）；实施报告.md v0.12 节；README stdlib 清单轻量刷新。

## 明确不做/边界（记入已知问题）

__slots__（本轮裁定延后）；argparse 不支持 nargs/长选项缩写（子集注明）；os.environ 为启动快照不回写；random 全局态跨线程共享（维持现状）；TaskGroup 无取消传播（无 cancel 基建）。

## 触及文件

cli/pylua_main.cpp、src/pyl.h、src/runtime/stdlib.cpp、src/runtime/runtime.cpp、src/runtime/prelude.cpp、src/core/aio.cpp、src/core/gc.cpp、src/vm/vm.cpp（precall 一处分支）、tests/suite/254-261*、docs 四件。