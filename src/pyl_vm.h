// pyl_vm.h — GC、StrBuf、VM 状态与内联分配/屏障/安全点
#pragma once
#include "pyl_objects.h"

namespace pyl {

// ---- payload 原始块池（架构优化 §二.3）----
// size<=GC_POOL_MAX 的裸 payload 块（list/dict 条目数组、bytearray 数据、实例槽……）走
// mm::OldSpace 的原始块页：与老年代对象共用尺寸分箱（16 B 步长）、arena 与页表，不另设分配器。
// 页内的块地址恒稳（Frame/Upvalue/栈槽里的裸指针恒有效）；页空即进 OldSpace 的通用空页链，
// major 收尾随 arena 回收——峰值后内存回落到实际用量附近。块是否在池内按地址查页表判定。
// 更大的块直接走 alloc_fn。
inline constexpr uint32_t GC_POOL_MAX = mm::OldSpace::kRawMaxBytes; // 512
enum GCPhase : uint8_t { GCS_PAUSE = 0, GCS_PROPAGATE, GCS_ATOMIC, GCS_SWEEP };

// GC 配置：请求值 / 生效值。运行时安全判定优先，生效值可以落后于请求值。
enum GcResizeStatus : uint8_t { GCRS_IDLE = 0, GCRS_APPLIED, GCRS_REJECTED, GCRS_OOM };
enum GcResizeReason : uint8_t { GCRR_NONE = 0, GCRR_MANUAL, GCRR_GROW, GCRR_SHRINK, GCRR_OFF, GCRR_OOM };

struct GC {
    // ================= mm::Heap 内核与稳定身份 =================
    mm::Heap *heap; // mm::Heap 唯一收集器（vm_create 构造；GC 只做 facade）
    struct UidEnt {
        GCObject *o;
        uint64_t uid;
    };
    UidEnt *uids;
    uint32_t uids_cap;
    uint32_t uids_n;
    uint32_t uids_tomb;
    uint64_t next_uid; // 稳定身份号（id()/identity hash）：单调递增，跨搬迁不变
    // ================= 策略 / 统计（单一事实源：字节/次数/阶段直读 mm::Heap；facade 只留策略） =================
    size_t payload_bytes; // 容器外置块活字节估算
    size_t payload_peak;
    size_t payload_trigger; // payload 触发线
    size_t live_payload_last_major;
    size_t minor_threshold; // minor 触发线（Heap young_used 比较）
    size_t young_trigger;   // Immix 填充触发线
    size_t young_fast_limit; // 回边快路径上界 = min(minor_threshold, young_trigger)
    size_t backedge_young_limit; // 单字回边检查：yu >= 此值才可能到期（SIZE_MAX=无界）
    uint8_t eval_breaker; // 事件置位：其余到期条件（old/payload/major/finalizer/...）可能成立
    size_t young_target;    // 配置目标预算
    size_t live_bytes_last_major;
    size_t old_limit_bytes; // 0=自动（max(8MiB, 2*live_old)）
    uint32_t old_limit_hits;
    uint8_t old_limit_armed;
    uint32_t young_fill_pct;    // 默认 90
    uint32_t major_growth_pct;  // 默认 200
    uint32_t major_min_minors;  // 默认 16
    size_t major_min_bytes;     // 默认 1 MiB
    uint32_t stepmul_pct;       // 增量 major 步进预算倍率
    uint32_t minor_frac_pct;    // minor 触发线 = total_bytes * pct%（下限 256KiB）
    uint32_t minor_since_major; // 上次 major 之后的 minor 次数
    uint8_t major_catch_up;     // 本轮 major 由"总量超过存活 2 倍/软上限"触发：清扫按 >=300% 分配债追赶
    uint32_t co_scanned;        // 协程栈扫描次数（诊断）
    uint32_t co_skipped;        // 挂起且无幼年引用的协程跳扫次数（诊断）
    // young 配置面（mm::Heap 固定 Immix 容量，运行时只能限制增长上限；
    // requested/effective 分开暴露，auto 已退役但保留占位字段）
    uint8_t young_auto;    // 占位：自动调参已退役（写入后原样读回）
    uint8_t resize_status; // GcResizeStatus
    uint8_t resize_reason; // GcResizeReason
    uint32_t resize_count; // 手动配置生效次数
    // ================= 开关 / 错误 / 根 =================
    uint64_t freeze;         // >0：编译期/临界段禁 GC（64 位，嵌套计数不回绕）
    uint8_t user_pause;      // gc.disable 嵌套计数
    uint8_t stress;          // 每次安全点做完整回收（压测）
    uint8_t oom_pending;     // OOM 补救标记
    uint8_t oom;             // OOM 异常构造递归守卫
    uint8_t alloc_fail_hard; // PYLUA_ALLOC_FAIL_HARD 故障注入
    uint8_t pool_off;        // 关闭 payload size-class 池
    uint8_t move_check;      // APICHECK 陈旧指针检查开关
    uint8_t shape_off;       // 1 = 关闭实例 shape 快速模式（PYLUA_NO_SHAPE）
    long alloc_fail_nth;     // PYLUA_ALLOC_FAIL_NTH
    size_t oom_size;
    uint16_t exec_depth;       // pylV_execute 嵌套深度（>1 禁搬）
    uint16_t move_freeze;      // MoveFreeze：本轮 minor 只回收不搬迁
    uint32_t weak_drain_depth; // 弱引用回调 drain 嵌套深度（防重入打穿 C 栈）
    uint32_t major_poll_tick;  // 增量 major 无分配空转时的降频计数
    GCObject **memviews;       // 活跃非移动 T_MEMVIEW 列表（O(k) before_sweep）
    uint32_t memviews_n, memviews_cap;
    size_t major_trigger_bytes; // 预计算的 major 增长触发总字节（cur >= major_trigger_bytes）
    GCObject **co_roots;
    uint32_t co_roots_n;
    uint32_t co_roots_cap;
    Str *del_str;                      // "__del__" 预解析缓存（根扫描挂根）
};

// ---- VM ----
// 字符串构建器（先于 VM 声明；VM 持有 traceback 缓冲）P1-2
// 缓冲走 payload 块分配器（gc_block_*）：小块按 OldSpace 的尺寸类整块申请（首块取容得下需求且
// ≥64 B 的类、之后按 max(2 倍, 需求) 取整到类），cap 即块大小；>512 B 回落 alloc_fn。
// 不要绕过 need/free_buf 直接管理 p。
struct StrBuf {
    char *p;
    uint32_t len, cap;
    // 不抛错扩容：nofail=1 时 need 直接走 alloc_fn，失败只置 failed、put/putc1 丢弃写入——绝不 pyl_error。
    uint8_t nofail, failed;
    void init() {
        p = nullptr;
        len = cap = 0;
        nofail = failed = 0;
    }
    void need(VM &vm, uint32_t n);
    void put(VM &vm, const char *s, uint32_t n);
    void putc1(VM &vm, char c);
    void printfmt(VM &vm, const char *fmt, ...);
    Str *finish(VM &vm, bool intern = false);
    void free_buf(VM &vm);
};

struct ResumeFrame {
    ResumeFrame *prev;
    uint32_t native_depth;
    Coroutine *co;
    Coroutine *caller; // 恢复者上下文：死亡/异常出口读取
    // 精确根水位：恢复者协程的 roots_n，进入受保护调用前写入；落点恢复。
    uint32_t roots_n0;
};

// 内联 resume 边界：for/FORITER 与 CALL 边界的 send()/next()/await/throw/close 消费纯脚本生成器时
enum PyResumeKind : uint8_t {
    PY_RESUME_NONE = 0,
    PY_RESUME_SEND,
    PY_RESUME_NEXT,
    PY_RESUME_THROW,
    PY_RESUME_CLOSE,
};
NativeFn pyl_gen_send_fn();
NativeFn pyl_gen_close_fn();
NativeFn pyl_gen_throw_fn();
PyResumeKind pyl_resume_native_kind(NativeFn fn);
Value pyl_genexit_new(VM &vm);
bool pyl_exc_is_genexit(VM &vm, Value exc);

// 禁 GC 守卫：RAII 自身保存进入时的计数并在析构恢复（嵌套按栈序），VM 只保留活动深度计数。

enum Rid : uint8_t {
    RID_EQ,
    RID_NE,
    RID_LT,
    RID_LE,
    RID_GT,
    RID_GE,
    RID_HASH,
    RID_STR,
    RID_REPR,
    RID_ITER,
    RID_NEXT,
    RID_LEN,
    RID_BOOL,
    RID_CALL,
    RID_GETITEM,
    RID_SETITEM,
    RID_DELITEM,
    RID_CONTAINS,
    RID_INIT,
    RID_NEW,
    RID_GETATTR,
    RID_CLASS,
    RID_DICT,
    RID_ADD,
    RID_SUB,
    RID_MUL,
    RID_TRUEDIV,
    RID_FLOORDIV,
    RID_MOD,
    RID_POW,
    RID_BAND,
    RID_BOR,
    RID_BXOR,
    RID_LSHIFT,
    RID_RSHIFT,
    RID_RADD,
    RID_RSUB,
    RID_RMUL,
    RID_RTRUEDIV,
    RID_RFLOORDIV,
    RID_RMOD,
    RID_RPOW,
    RID_RAND,
    RID_ROR,
    RID_RXOR,
    RID_RLSHIFT,
    RID_RRSHIFT,
    RID_IADD,
    RID_ISUB,
    RID_IMUL,
    RID_ITRUEDIV,
    RID_IFLOORDIV,
    RID_IMOD,
    RID_IPOW,
    RID_IAND,
    RID_IOR,
    RID_IXOR,
    RID_ILSHIFT,
    RID_IRSHIFT,
    // 少量高频"非协议"名字（追加在尾部：既有编号不变）
    RID_FORMAT,
    RID_TRACEBACK,
    RID_NAME,
    RID_MODULE,
    RID_INDEX,
    RID_CS_MISS,
    RID_CONTEXT,
    RID_CAUSE,
    RID_SUPPRESS_CONTEXT,
    RID_ARGS,
    RID_COUNT
};

struct VM {
    // ================= 热区（解释器每指令/每调用/GC 快判读取）=================
    // 分配器
    mm::AllocFn alloc_fn;
    void *alloc_ud;
    // 调试热判标志（指令/调用/返回路径高频读取）
    uint8_t mon_active; // 任一 tool 有全局/局部事件（指令头快判）
    uint8_t mon_frames; // 帧缓存非空（弹帧失效快判）
    uint8_t mon_any;    // mon_active || mon_frames（调用/返回点合并快判）
    // IC 代际（每次 IC 命中校验）：与 mon 标志同线，避免被 64KiB 级数组挤到远处
    uint8_t ic_epoch;        // IC 填充代际（0=空；代际空间耗尽回绕时整体清空）
    uint16_t ic_addr_epoch;  // 老年代地址键代际（1..0x7FFF；major 清扫释放后递增）
    uint16_t ic_young_epoch; // 年轻代地址键代际（1..0x7FFF；minor 搬迁/回收后递增）
    uint32_t ic_check_old;   // (ic_epoch<<16)|ic_addr_epoch：合并校验用预计算戳
    uint32_t ic_check_young; // (ic_epoch<<16)|0x8000|ic_young_epoch
    uint32_t type_dict_epoch;
    uint32_t builtins_epoch;
    uint32_t jit_epoch;
    GC gc;
    // 字符串驻留池
    Str **strtab;
    uint32_t strtab_cap, strtab_used;
    // 执行状态（co 每指令读）
    Coroutine *co;
    // 错误通道
    Value err;
    uint8_t err_pending;
    // 世界
    Dict *builtins;
    Dict *modules;
    // 高频字面名/基础类型（pyl_rstr、构造与调用分派常读）
    Str *reserved[RID_COUNT];
    Type *prim_types[PK_MAX];
    Dict *method_tables[PK_MAX]; // str/list/dict/tuple/range... 方法表
    Type *exc_types[EXC_KIND_COUNT];
    Value exc_default_init; // BaseException.__init__（prelude 就绪后缓存；内置异常构造快路判据）
    Type *frozenset_type; // frozenset 的 Type 对象（与 set 同 PK_SET）
    Type *object_type;
    Type *dt_tzinfo_type; // datetime.tzinfo 脚本类（原生 datetime 构造/时区校验用；脚本绑定）
    Type *dt_date_type;   // datetime.date 脚本类（原生 datetime 的 MRO 基类；脚本绑定）
    Type *dt_timezone_type; // datetime.timezone 脚本类（fromisoformat 偏移构造用；脚本绑定）
    // decimal：当前 Context（T_DECCTX）+ 9 个信号异常类（脚本 decimal.pyl 经_decimal._use_exceptions 注册——值存此保
    // pyl_arith 隐式 context 路径零 dict 查找；根扫描各挂一行/一圈）
    Value dec_ctx;
    Value dec_exc[9];
    FILE *out, *errout;
    FILE *in;
    Value *weak_pending;                       // 待 drain 的 (callback, referent) 对
    uint32_t weak_pending_n, weak_pending_cap; // drain 前恒无回收窗口（gc_check/gc_full 入口先 drain）
    void *prof;
    // 协程机制（生成器切换常读）
    ResumeFrame *resume_top;
    uint32_t native_depth; // pyl_call 嵌套深度（跨 native yield 守卫）
    uint32_t cmp_depth; // pyl_eq / pyl_cmp / pyl_hash 容器递归深度护栏
                        // 调用尾闸门据此判定——采样以安全点为节拍，启用期不得跳过
    // ================= 温区（宿主/诊断/调试/生命周期；非指令级热路径）=================
    Coroutine main_co;        // 主协程（216B；vm.co 热指针与本体分离）
    void *aio_state;          // 异步 socket 底座（core/aio.cpp pimpl；per-VM 懒建；vm_destroy 释放）
    uint8_t aio_loop_running; // v6：事件循环运行标志（aio_running 槽读取）
    PluginObj *ext_self;      // v6：当前分发的插件对象（hooks 分发期设置；落点/异常恢复时清空）
    void *zip_state;
    // loadlib：当前插件调用的帧上下文（ext_trampoline
    // 进入时保存旧值并设置、返回时恢复——嵌套"插件→pcall→脚本→插件"自然形成栈式切换；api->arg/nargs/kwarg的数据源。钩子分发（hooks->getattr）不在
    // trampoline 内——其中禁用这三个 api）
    uint32_t ext_args_base;
    int32_t ext_nargs;
    Dict *ext_kw;
    char *script_dir;    // import 查找序根（sys.path[0] 语义；malloc；spawn 时子 VM 继承）
    char scratch[2][96]; // 类型名等临时缓冲
    uint8_t scratch_i;
    StrBuf tb; // traceback 收集缓冲
    // 延迟 traceback 待定帧（unwind 期只追加记录，不格式化/不读盘；捕获挂到异常实例或顶层打印才物化）
    TbFrame *tb_frames;
    uint32_t tb_frames_n, tb_frames_cap, tb_est;
    // 诊断回显缓存（unwind 首帧源码行；同文件反复报错免重复 IO——vm_destroy 释放）
    Str *diag_cache_path;
    char *diag_cache_buf;
    uint32_t diag_cache_len;
    // IC 侧表分配失败的哑槽：ics_at 每次取用整体清零——valid=0 恒未命中（走慢路径；慢路径回填写入哑槽无害）。
    ICSlot ic_scratch;
    // 预置 MemoryError 单例：prelude 异常类就绪后由 rt_run_prelude 建、gc_mark_roots 挂根
    Value mem_err;
    size_t oom_size;
    // 重入序号：进入脚本执行（pylV_execute）与各回收入口（gc_check/gc_minor/gc_full）时自增。
    uint32_t reentry_seq;
    // 精确根：分配默认不入根；跨 safepoint 的活值必须落在
    // Coroutine::stack[0, stack_top)（解释器寄存器/实参）或 Coroutine::roots[0, roots_n)
    // （native Root<Value>/RootScope 根槽）。GC 只在显式 safepoint 触发（见 gc_safepoint/pyl_gc_poll）。
    // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）
    Value meta_call_skip; // VAL_UNDEF = 无标记
    // 活动 GcPause 守卫嵌套深度（诊断/APICHECK 出口断言；计数由 RAII 守卫自身维护）
    uint32_t pause_n;
    uint32_t no_gc_depth; // NoGCGuard 嵌套深度（APICHECK 断言用；Release 不增不减）
    // NotImplemented 单例
    Value not_impl;
    // <late-default> 单例（=> 延迟默认参数在 __defaults__/__kwdefaults__ 中的只读占位）
    Value late_default;
    // ---- per-VM 状态 ----
    uint64_t rng_state;       // random 内核状态（xorshift64*；每 VM 独立）
    uint64_t throw_count;     // 诊断计数：pyl_throw 调用次数（W2b 回归：API 边界不重复抛）
    void *ext_states;         // 插件私有状态链（.pil 经 api->vm_state_get/set；vm_destroy 释放）
    void *green_rt;           // 原生 GreenThread 调度器状态（fiber_mod.cpp；vm_destroy 释放）
    VMEventDispatcher *event_disp; // 事件运行时（ExternalEventQueue/Mailbox/等待节点注册表）
    void *blocking_rt;        // Blocking Native Worker 池/任务表（blocking_mod.cpp）
    void *fiber_exec_rt;      // Fiber 任务执行器（executor_mod.cpp）
    FiberLimits fiber_limits; // C++ VM 全链路资源限制
    uint32_t fiber_live_count; // 活跃非 main Coroutine 数（max_fibers 计量）
    // 执行/IC/quickening 观测计数（非原子：单线程 VM；性能敏感路径只做自增）
    uint64_t ic_lookups;
    uint64_t ic_hits;
    uint64_t ic_fills;
    uint64_t ic_alloc_failures;
    uint64_t ic_epoch_resets;
    uint64_t quicken_specializations;
    uint64_t quicken_deopts;
    uint64_t quicken_saturations;
    uint8_t shutdown_state;   // VMShutdownState（生命周期分阶段关闭）
    uint32_t recursion_limit; // sys.get/setrecursionlimit（API 记录值；安全上限由 PYL_MAX_FRAME_DEPTH/入口守卫把守）
    uint32_t call_depth;      // P0：CallDepthGuard 当前嵌套深度（C++ 调用入口/回调桥）
    uint32_t reentry_depth;   // P0：ReentryGuard 当前重入嵌套深度
    uintptr_t c_stack_base;   // P0：vm_create 记录的 C 栈锚点（C 栈余量检查）
    Value last_exc;           // 最近一次被捕获的异常（sys.exc_info / traceback 现状快照）
    int exit_code;            // 未捕获 SystemExit 的退出码（pyl_run_function 设置）
    uint8_t exit_requested;   // 1 = 本次顶层运行因未捕获 SystemExit 结束（REPL 据此退出）
    // ---- 调试体系：监控状态（懒建；GC 对象 T_MONITOR） ----
    MonitorState *mon;
    uint8_t mon_reraise;  // 下一条 RAISE 落点按 RERAISE 事件分发（RERAISE 指令置位）
    uint32_t mon_next_id; // 调试帧 id 分配器（帧缓存的稳定键）
    uint8_t mon_throw;    // 下一次异常落点按 PY_THROW 分发（生成器 throw/close 注入）
    // ---- ABI v5：插件对象类型身份与 GC mark ----
    PluginTypeNode *plugin_types; // per-VM 插件类型缓存链（runtime.cpp 建；gc_mark_roots 挂根；vm_destroy 释放节点）
    // ---- ABI v8 句柄表 ----
    // 临时句柄是 native/插件入口帧内的栈：入口记水位，返回/落点截断。
    // 持久句柄独立空闲链，跨调用存活，由插件显式 release（或对象 free 释放）。
    // 两表都是 GC 根；扫描顺序先临时后持久，搬迁就地写回 AbiHandle::v。
    AbiHandle *abi_temp;
    uint32_t abi_temp_n, abi_temp_cap;
    AbiHandle *abi_perm;
    uint32_t abi_perm_n, abi_perm_cap, abi_perm_free;
    uint32_t abi_temp_floor; // 当前恢复边界（pyl_land_recover 把临时表截到这里）
    // P0-3 回退开关：1 = 恢复旧口径（≤40B 一律自动驻留）；0 = 只驻留标识符形短串。
    uint8_t str_intern_all;
    // 空元组单例：`()` / `pyl_new_tuple(vm, nullptr, 0)` / OP_NEWTUPLE 0 共用同一只读对象
    // （CPython 同型）。old 出生（永不搬迁）：C 侧裸指针稳定，GC 根扫描挂根。
    Tuple *empty_tuple;
    // ================= 冷区（大数组置于尾部：避免把热字段挤出早期 cache line）=================
    Value compile_roots[256];
    uint32_t compile_roots_n;
    Str *small_int_strs[8208];
    uint32_t small_int_strs_hi; // 已用槽上界（-16..8191 缓存；GC 根扫描只扫 [0,hi)）
    // ASCII 单字符常驻单例（0..127）：迭代/下标/字面量共用同一对象，身份永久稳定（GC 根，永不回收）。
    // 与 small_int_strs 同型；pyl_str_new 与 pyl_str_raw 两个创建入口都查此表，避免非规范副本。
    Str *small_char_strs[128];
    uint32_t small_char_strs_hi;
    // str 码点位置侧表（_enable_side_table 显式启用；表本身与 offs 均经 alloc_fn）。
    // 非 GC 根：条目在 Str 死亡时由 gc_note_dead 删除；vm_destroy 整体清空。
    StrPosEnt *str_pos;    // 开放寻址表；nullptr=未分配
    uint32_t str_pos_cap;  // 2 的幂；0=空
    uint32_t str_pos_n;    // 活条目数
    uint32_t str_pos_tomb; // 墓碑数
    size_t str_pos_bytes;  // 所有活条目 offs 数组字节数（payload 记账/统计）
    // 侧表直映缓存（4 槽）：命中免每步哈希探测；str_pos_gen 在插入/删除/清空时递增作废。
    uint32_t str_pos_gen;
    uint32_t str_pos_cache_tag[4];
    Str *str_pos_cache_s[4];
    const uint32_t *str_pos_cache_offs[4];
};

// IC 地址键校验：addr 最高位=键对象位于年轻代（比较 ic_young_epoch，minor 失效）；
// 否则为老年代/非指针键（比较 ic_addr_epoch，仅 major 清扫复用地址时失效）。
inline bool ic_addr_ok(const VM &vm, const ICSlot &ic) {
    const uint16_t a = ic.addr;
    return (a & 0x8000u) ? ((a & 0x7FFFu) == vm.ic_young_epoch) : (a == vm.ic_addr_epoch);
}
// 预计算校验戳：任何 epoch 变更点调用（rt_lifecycle 初始化 / gc_bump_addr/young_epoch）。
inline void ic_sync_check_stamps(VM &vm) noexcept {
    vm.ic_check_old = ((uint32_t)vm.ic_epoch << 16) | (uint32_t)vm.ic_addr_epoch;
    vm.ic_check_young = ((uint32_t)vm.ic_epoch << 16) | 0x8000u | (uint32_t)vm.ic_young_epoch;
}
// 校验合并：valid(代际) 与 addr(地址代际/年轻代标志) 合成一个 24 位戳，命中任一预计算戳即有效。
inline bool ic_slot_live(const VM &vm, const ICSlot &ic) noexcept {
    const uint32_t s = ((uint32_t)ic.valid << 16) | (uint32_t)ic.addr;
    return s == vm.ic_check_old || s == vm.ic_check_young;
}

// ---- 核心 API（对象构造 / 值语义） ----
// native 函数/插件回调执行期禁止搬迁（计数泄漏只会更保守，安全）。
VM *vm_create(mm::AllocFn alloc_fn = nullptr, void *alloc_ud = nullptr);
void vm_destroy(VM *vm);
// NotImplemented 判定：dunder 返回值是否为 NotImplemented 单例（prelude 未跑恒假）
inline bool v_is_notimpl(VM &vm, Value v) { return v_is_ptr(vm.not_impl) && v == vm.not_impl; }
void vm_bootstrap(VM &vm);                           // 方法表 + 标准库 + prelude（runtime.cpp）
void *gc_alloc_slow(VM &vm, TypeTag tt, size_t size); // 冷路径：memoryview 登记
[[noreturn]] void gc_alloc_oom_slow(VM &vm, size_t size); // 冷路径：分配失败置 OOM 并抛 MemoryError
// 未根分配：产物必须写入栈槽/RootScope。常见路径内联展开 Heap::try_allocate（其内再内联 Immix 快路径）。
inline void *gc_alloc(VM &vm, TypeTag tt, size_t size) {
    if (!vm.gc.heap)
        return nullptr;
    if (PYL_MM_LIKELY(tt != T_MEMVIEW)) {
        GCObject *o = vm.gc.heap->try_allocate((mm::TypeTag)tt, size);
        if (PYL_MM_LIKELY(o != nullptr))
            return o;
        gc_alloc_oom_slow(vm, size);
    }
    return gc_alloc_slow(vm, tt, size);
}
void *gc_alloc_tmp(VM &vm, TypeTag tt, size_t size); // 同 gc_alloc；_tmp 仅表达“立即写回”意图
void *gc_alloc_old(VM &vm, TypeTag tt, size_t size); // 非移动老年代出生（长期裸指针缓存对象）
inline void *gc_alloc_nozero(VM &vm, TypeTag tt, size_t size) {
    if (!vm.gc.heap)
        return nullptr;
    if (PYL_MM_LIKELY(tt != T_MEMVIEW)) {
        GCObject *o = vm.gc.heap->try_allocate_nozero((mm::TypeTag)tt, size);
        if (PYL_MM_LIKELY(o != nullptr))
            return o;
        gc_alloc_oom_slow(vm, size);
    }
    return gc_alloc_slow(vm, tt, size);
}
// Heap 生命周期（vm_create/vm_destroy 调用）。
void gc_heap_create(VM &vm, size_t immix_chunk_bytes);
void gc_heap_destroy(VM &vm);
// ---- ABI v8 句柄（src/runtime/handles.cpp） ----
// 临时句柄：从 v 造一个当前 native/插件帧拥有的句柄；立即数原样返回。
pyl_value abi_handle_temp(VM &vm, Value v);
// 持久句柄：跨调用存活，需 abi_handle_release；v 为对象时分配，否则原样返回。
pyl_value abi_handle_perm(VM &vm, Value v);
pyl_value abi_handle_retain(VM &vm, pyl_value h);
// 解码：句柄校验代际/范围；立即数原样返回；陈旧句柄抛 RuntimeError。
Value abi_handle_get(VM &vm, pyl_value h);
// 把槽里的临时句柄升级为持久句柄（立即数原样返回；已持久句柄校验后 refs++，返回 0）；
// 返回 1 表示发生升级。两种情形都要为该槽配对一次 abi_handle_release。
int abi_handle_retain_slot(VM &vm, pyl_value *slot);
void abi_handle_release(VM &vm, pyl_value h);
int abi_handle_same(VM &vm, pyl_value a, pyl_value b);
uint64_t abi_handle_identity(VM &vm, pyl_value h);
// 入口帧：返回当前临时表水位；释放到该水位（含代际推进）。
uint32_t abi_frame_mark(VM &vm);
void abi_frame_release(VM &vm, uint32_t mark);
void abi_handles_destroy(VM &vm);
void gc_mark_abi_handles(VM &vm);
void gc_barrier_slow(VM &vm, GCObject *holder, GCObject *child); // 写屏障慢路径
void gc_barrier_value(VM &vm, Value v);                          // v5 插件 barrier：值写入 self 后调用
// 实例构造点：类 MRO 含 __del__ 时置 FINALIZABLE（Heap 终结器扫描用）。
void gc_note_instance_finalizable(VM &vm, GCObject *o);
// GCS_SWEEP 期间 pyl_str_new 从 strtab 命中垂死驻留串：原地标黑（本轮豁免清扫）。
// 清扫只按 mark_epoch 着色判死，不复活就会被本轮释放——返回给脚本的指针立即悬垂。
void gc_revive_interned_str(VM &vm, Str *s);
// 惰性稳定身份号（id()/默认 hash/identity）：首次调用分配，单调唯一、跨搬迁不变。
// 对象释放时侧表项删除（新对象不会继承旧 uid）；无 GC 点/不重入，表扩容失败抛 MemoryError。
uint64_t gc_obj_uid(VM &vm, GCObject *o);
// 只读身份查询（不分配/不重入）：回滚析构等 unwind 路径专用。未登记返回 0。
uint64_t gc_obj_uid_peek(VM &vm, GCObject *o);
// 对象是否在 young（Immix）。
bool gc_immix_owns(VM &vm, const void *p);
inline bool gc_is_young_object(VM &vm, GCObject *o) { return vm.gc.heap && vm.gc.heap->is_young(o); }
// 批量填充后补写屏障的统一判定：非 young 或增量 major 标记期都需要屏障（标记期已发布的
// 年轻容器可能已标黑，跳过屏障会让白色子对象漏标被回收）。禁止裸用 !gc_is_young_object 跳过屏障。
inline bool gc_fill_barrier_needed(VM &vm, GCObject *o) {
    return !gc_is_young_object(vm, o) || (vm.gc.heap && vm.gc.heap->major_marking());
}
inline void gc_barrier(VM &vm, GCObject *holder, Value v) { // 容器写入屏障（内联快判）
    if (!v_is_ptr(v) || !holder || !vm.gc.heap)
        return;
    GCObject *child = v_ptr(v);
    if (!child)
        return;
    const bool marking = vm.gc.heap->major_marking();
    if (!marking && (!(holder->marked & mm::OBJ_OLD) || (child->marked & mm::OBJ_OLD)))
        return;
    if (!marking && (holder->marked & mm::OBJ_REMEMBERED) && !(holder->flags & mm::OBJ_FLAG_DIRTY_TRACKED))
        return;
    vm.gc.heap->write_barrier_value(holder, v);
}
inline void gc_barrier_chunk(VM &vm, GCObject *holder, uint32_t chunk, Value v) {
    if (!v_is_ptr(v) || !holder || !vm.gc.heap)
        return;
    GCObject *child = v_ptr(v);
    if (!child)
        return;
    const bool marking = vm.gc.heap->major_marking();
    if (!marking && (!(holder->marked & mm::OBJ_OLD) || (child->marked & mm::OBJ_OLD)))
        return;
    if (!marking && (holder->marked & mm::OBJ_REMEMBERED) && !(holder->flags & mm::OBJ_FLAG_DIRTY_TRACKED))
        return;
    vm.gc.heap->write_barrier_dirty_chunk(holder, chunk, v);
}
// 整容器结构变更（重排/移位/批量复制）后调用：大容器全块标脏并记入记忆集。
inline void gc_barrier_holder(VM &vm, GCObject *holder) {
    if (!holder || !vm.gc.heap)
        return;
    if (!(holder->marked & mm::OBJ_OLD) && !vm.gc.heap->major_marking())
        return;
    vm.gc.heap->write_barrier_holder(holder);
}
// payload 字节记账（P0-2）：分配/释放点成对调用；释放按已知块大小扣减，负值夹到 0（防漂移下溢）。
inline void gc_payload_add(VM &vm, size_t n) {
    GC &g = vm.gc;
    g.payload_bytes += n;
    g.eval_breaker = 1; // payload 变化可能触发回边到期条件（慢路径会重新评估并清除）
    if (g.payload_bytes > g.payload_peak)
        g.payload_peak = g.payload_bytes;
    if (g.heap)
        g.heap->note_allocation(n);
}
inline void gc_payload_sub(VM &vm, size_t n) {
    GC &g = vm.gc;
    g.payload_bytes = (n <= g.payload_bytes) ? g.payload_bytes - n : 0;
}
// 内部回收检查：只允许 gc_safepoint / pyl_gc_poll 调用（tools/safepoint_check.py 执法）。
void gc_check(VM &vm);
// 回边单字检查维护：重算水位与 eval_breaker（事件置位后由慢路径/GC 收尾收口）。
void gc_refresh_breaker(VM &vm);
void gc_backedge_clear(VM &vm);
// major 增长基线尚未建档（首次回收前）且总量已达 major_min_bytes：需要进 gc_check 建档。
// 此前只有首次 minor 收尾才建档，只分配大对象（直接进老年代）、几乎不分配小对象的程序
// 永远等不到 minor，增长判据与"累计 N 次 minor"判据恒不成立，老年代垃圾无界增长。
inline bool gc_baseline_due(const GC &g, size_t total_real) {
    return g.live_bytes_last_major == 0 && g.live_payload_last_major == 0 && total_real >= g.major_min_bytes;
}
// safepoint 到期快判（内联热路径）：与回边共享单字 eval_breaker + 年轻代水位。
// 只有"确实可能需要回收"时才跨 TU 调用 gc_due_slow/gc_check；冻结/关键区直接跳过。
bool gc_due_slow(VM &vm);
inline bool gc_due(VM &vm) {
    GC &g = vm.gc;
    // Ctrl+C 必须能打断紧循环/GC 冻结区：中断标志优先于 freeze/user_pause 门控。
    if (__builtin_expect(g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek(), 0))
        return true;
    if (__builtin_expect(g.freeze || g.user_pause || !g.heap, 0))
        return false;
    if (__builtin_expect(g.eval_breaker != 0, 0))
        return gc_due_slow(vm);
    if (__builtin_expect(g.heap->minor_used() >= g.backedge_young_limit, 0))
        return gc_due_slow(vm);
    return false;
}
// 显式 safepoint：解释器重入/分配 handler 尾部（gc_safepoint_blocked）、回边 poll、
// 解释器重入/分配 handler 尾部与 native 长循环共用的唯一 GC 入口。
inline void gc_safepoint(VM &vm) {
    if (gc_due(vm))
        gc_check(vm);
}
// 阈值重算（配置变更/总字节变化后调用；只读热路径不调用）。
void gc_update_thresholds(VM &vm);
// native/宿主长循环轮询：每 N 次迭代调用一次；语义等同 gc_safepoint。
void pyl_gc_poll(VM &vm);
// P1：GreenThread 原生安全点 tick（pyl_gc_poll / 原生调用预算检查；只置 due，不直接切断 C 栈）
void pyl_green_safepoint_tick(VM &vm);
bool pyl_green_backedge_tick(VM &vm);
// 取消一个正在等待/调度的 GreenThread（VM 主线程；幂等）
void pyl_green_cancel_fiber(VM &vm, Coroutine *co, const char *reason);
void gc_full(VM &vm); // 完整 STW 回收（显式 gc.collect 仍可直接调用）
void gc_minor(VM &vm);
// ---- GC 配置（软设置：请求值；生效值由运行时安全判定决定） ----
bool pyl_gc_set_young(VM &vm, size_t bytes); // false=硬禁用或预分配失败
size_t pyl_gc_get_young(const VM &vm);
void pyl_gc_set_young_fill(VM &vm, uint32_t pct);
void pyl_gc_set_minor_pct(VM &vm, uint32_t pct);
void pyl_gc_set_stepmul_pct(VM &vm, uint32_t pct);
void pyl_gc_set_old_limit(VM &vm, size_t bytes);
void pyl_gc_set_major_policy(VM &vm, uint32_t growth_pct, uint32_t min_minors, size_t min_bytes);
void pyl_gc_get_major_policy(const VM &vm, uint32_t *growth_pct, uint32_t *min_minors, size_t *min_bytes);
void pyl_gc_set_young_auto(VM &vm, bool on);
// APICHECK：值地址有效性（死 Immix 地址 / poison / tt 越界）。release 编译为空。
#ifdef PYLUA_APICHECK
void gc_apicheck_value(VM &vm, Value v, const char *where, const void *slot = nullptr);
void gc_apicheck_note_caller(const void *p); // 诊断：记录 API 入口的调用点返回地址（abort 时回显）
#define PYL_APICHECK_VALUE(vm_, v_, where_) gc_apicheck_value((vm_), (v_), (where_))
#else
#define PYL_APICHECK_VALUE(vm_, v_, where_) ((void)0)
#endif
void gc_free_payload(VM &vm, GCObject *o); // 释放子结构
void gc_free_all(VM &vm);                  // 全清（vm_destroy；内联第三循环已并入）
// payload 裸块分配（P1-5）：size<=GC_POOL_MAX 走 OldSpace 原始块页，否则回退 alloc_fn；
// checked 版失败置 oom_pending 并抛 MemoryError。grow 在池内用"新块+拷贝+归还旧块"，
// 非池块保持 realloc 语义（自定义分配器/大块的观察面与计数不变）。
void *gc_block_alloc(VM &vm, size_t size);
void gc_block_free(VM &vm, void *p, size_t size); // size==0：尺寸未知，按页记录的槽位大小归还池块
void *gc_block_grow(VM &vm, void *p, size_t oldsz, size_t newsz);
void *gc_block_alloc_checked(VM &vm, size_t size);
void *gc_block_grow_checked(VM &vm, void *p, size_t oldsz, size_t newsz);
// 请求 size 的裸块实际占用的槽位字节数（池内按尺寸类取整；池外即请求值）。
inline uint32_t gc_block_usable_size(const VM &vm, size_t size) {
    uint32_t u = mm::Heap::block_usable_bytes(size);
    return (u && !vm.gc.pool_off) ? u : (uint32_t)size;
}
// weakref：弱槽清除与回调 drain——弱槽由 Heap process_weak_slots 统一清空，
// 回调队列由 gc.cpp gc_drain_weak_callbacks 在安全点/收尾排出。
void gc_drain_weak_callbacks(VM &vm); // gc_check/gc_full 入口：cb(referent)（freeze 守卫）
void gc_track_coroutine(VM &vm, GCObject *co);
// cProfile 采样器：gc_check 安全点采样顶帧 proto 名直方图
void prof_sample(VM &vm);  // gc_check 入口调用（enabled 时轻量）
void prof_destroy(VM &vm); // vm_destroy：释放 prof 状态
// TypeTag 注册表：traverse/free_payload 按类型注册表分派——每个TypeTag 必须显式注册（标量/无资源类型注册共享 no-op）
typedef void (*GcTraverseFn)(mm::Heap &, GCObject *, mm::SlotVisitor &); // 遍历子引用（槽经 visitor 暴露/搬迁写回）
typedef void (*GcFreeFn)(VM &, GCObject *); // 释放裸资源（经 gc_pf_free；契约同 free_payload 碑）
void gc_register_type(TypeTag tt, const char *name, GcTraverseFn trav, GcFreeFn fre);
// 注册表进程级一次性初始化：vm_create 在首次 gc_alloc 之前调用（此后分配热路径免逐次守卫检查）。
void gc_registry_init();

Str *pyl_str_new(VM &vm, const char *p, uint32_t n, bool intern = false);
Str *pyl_str_raw(VM &vm, const char *p, uint32_t n); // 运行期临时串：不驻留
Str *pyl_str_new_ascii(VM &vm, const char *p, uint32_t n); // 已知纯 ASCII 快建（跳过 ASCII 扫描）
Str *pyl_str_new_ascii_raw(VM &vm, const char *p, uint32_t n); // 已知纯 ASCII 且不驻留（解码产物）
// 异常实例 args 属性挂接（shape 内联槽优先，超限回落 dict）；不做用户代码/GC
void pyl_exc_set_args(VM &vm, Value instv, Value args_tuple);
// 已知含非 ASCII 字节的分段快建（split 等扫描产物）：跳过标识符形/ASCII 判定；str_intern_all 时回落通用驻留路径
Str *pyl_str_new_nonascii_seg(VM &vm, const char *p, uint32_t n);
// 单码点快建：ASCII 单字节命中常驻单例；非 ASCII 已知是 1 个合法 UTF-8 码点时跳过通用建串检查/扫描。
Str *pyl_str_new_single(VM &vm, const char *p, uint32_t n);
// 定长直建（两段式）：alloc 按最终字节数分配未填内容的 Str；调用方紧接着写满 data[0..n) 再调
// finalize 收尾（返回值才是结果：单字节 ASCII 回落常驻单例）。两步之间不得有分配/重入点。
// may_non_ascii：结果是否可能含非 ASCII 字节（= 要不要尾部码点长度槽）。只有在输入能证明结果
// 是 ASCII 时才传 false（全部操作数带 GC_ASCII，或映射表本身只产 ASCII）；拿不准传 true。
Str *pyl_str_alloc(VM &vm, uint32_t n, bool may_non_ascii);
// cplen_hint：调用方已知结果的码点数（拼接/repeat/join/步长切片）时传入，直接写进槽；
// 0 = 未知，首次 len() 再算。ascii 为 false 时分配时 may_non_ascii 必须为 true。
Str *pyl_str_finalize(VM &vm, Str *s, uint32_t n, bool ascii, uint32_t cplen_hint = 0);
void strtab_remove(VM &vm, Str *s);                  // GC sweep 时摘除驻留串
// non-reentrant: 仅分配/驻留查找，不跑用户代码、无 GC 点。
inline Str *pyl_str_c(VM &vm, const char *s) { return pyl_str_new(vm, s, (uint32_t)strlen(s), true); }
const char *pyl_rid_name(Rid rid); // Rid→字面名（string.cpp 名表；B1 驻留缓存用）
inline Str *pyl_rstr(VM &vm, Rid rid) {
    Str *s = vm.reserved[rid];
    if (!s) {
        s = pyl_str_c(vm, pyl_rid_name(rid));
        vm.reserved[rid] = s;
    }
    return s;
}
Str *pyl_str_fmt(VM &vm, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// 码点下标→字节偏移（无侧表回退路径；码点计数统一走 pyl_str_cplen_vm）。
uint32_t pyl_str_cp_to_byte(Str *s, uint32_t cps);
// str 码点位置侧表（_enable_side_table 显式 opt-in；非 ASCII 且 len >= 64 才建表）
constexpr uint32_t STR_POS_MIN_BYTES = 64;
constexpr uint32_t STR_POS_AUTO_STRIDE = 32;
constexpr uint32_t STR_POS_AUTO_MIN_BYTES = 128;
bool pyl_str_pos_enable(VM &vm, Str *s);                      // 幂等；失败抛 MemoryError 不置位
void pyl_str_pos_erase(VM &vm, Str *s);                       // 死亡删除；不分配、不抛错
void pyl_str_pos_clear(VM &vm);                               // vm_destroy 整体清空
const uint32_t *pyl_str_pos_offsets(VM &vm, Str *s);          // 仅返回 stride==1 全量偏移表；未启用/未找到返回 nullptr
// 无异常 str 整数下标快路（越界返回 false，由调用方走通用错误路径）；命中为单码点缓存/快建。
bool pyl_str_try_getitem(VM &vm, Str *s, int64_t idx, Value *out);
uint32_t pyl_str_cplen_vm(VM &vm, Str *s);                    // 热路径码点计数：ASCII=len，否则尾部码点槽（0 则慢路径算好写回）
uint32_t pyl_str_cp_to_byte_vm(VM &vm, Str *s, uint32_t cps); // 码点→字节偏移：全量表 O(1) / 自动步进检查点 O(1)+局部扫
uint32_t pyl_str_byte_to_cp_vm(VM &vm, Str *s, uint32_t byte_off); // 字节偏移→码点下标：二分检查点+局部扫
void pyl_str_pos_check(VM &vm);                               // APICHECK 不变式校验（release 空操作）
Native *reg_method(VM &vm, PrimKind k, const char *name, NativeFn fn); // 方法表登记（methods.cpp）
// 建.Native 并登记进任意 Dict（builtins/模块 globals/类字典…）
Native *pyl_reg_native(VM &vm, Handle<Dict> target, const char *name, NativeFn fn, void *user = nullptr);
// 抛模块级异常类实例：类从 vm.modules[mod].globals[cls] 取，调用 cls(msg) 后 pyl_throw
[[noreturn]] void pyl_throw_module_exc(VM &vm, const char *mod, const char *cls, const char *fallback_fmt,
                                       const char *msg, const char *exc_msg = nullptr);
// str.format 核心（methods.cpp）
Str *str_format_impl(VM &vm, Str *fmt, uint32_t args_base, int nargs, Handle<Dict> kw);
// find 族 start/end 取参 + 切片钳位（n = 主单位长度）
void find_window_args(VM &vm, uint32_t args_base, int nargs, int64_t n, const char *who, int64_t *st, int64_t *en);
int64_t arg_maxsplit(VM &vm, uint32_t args_base, int nargs, int which);
// encode/decode 公共取参：encoding/errors 位置 + kw 双通道（methods.cpp；str/bytes 共用）
void codec_args(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, Str *self_name, Value *enc, Value *errs);
inline uint32_t str_hash(const char *p, uint32_t n) {
    if (n >= 32)
        return ::pyl::simd::hash_bytes(p, n);
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) {
        h ^= (uint8_t)p[i];
        h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}
// 惰性哈希取值：flag 未置则现算并置。
inline uint32_t str_hash_lazy(Str *s) {
    if (!(s->h.marked & GC_HASH_OK)) {
        s->hash = str_hash(s->data, s->len);
        s->h.marked |= GC_HASH_OK;
    }
    return s->hash;
}
inline uint32_t bytes_hash_lazy(Bytes *b) {
    if (!(b->h.marked & GC_HASH_OK)) {
        b->hash = str_hash(b->data, b->len);
        b->h.marked |= GC_HASH_OK;
    }
    return b->hash;
}
// 等长字节比较：短中串（<128 B）先比首尾再 memcmp，避开 SIMD 分派开销；长串走 SIMD 块比较
// （SSE2/AVX2/AVX-512/NEON）。阈值实测：100 B 左右 memcmp 快于 SIMD 分派，30 KB CJK 串相反。
inline bool pyl_bytes_equal(const char *a, const char *b, size_t n) {
    if (n <= 1)
        return n == 0 || a[0] == b[0];
    if (n < 128) {
        if (n < 32) {
            if (a[0] != b[0] || a[n - 1] != b[n - 1])
                return false;
            return memcmp(a + 1, b + 1, n - 2) == 0;
        }
        return memcmp(a, b, n) == 0;
    }
    return ::pyl::simd::bytes_equal(a, b, n);
}
inline bool pyl_bytes_prefix_equal(const char *a, const char *b, size_t n) {
    if (n == 0)
        return true;
    if (a[0] != b[0])
        return false;
    if (n == 1)
        return true;
    if (n <= 16) {
        for (size_t i = 1; i < n; i++)
            if (a[i] != b[i])
                return false;
        return true;
    }
    return pyl_bytes_equal(a, b, n);
}
inline bool str_eq(Str *a, Str *b) {
    if (a == b)
        return true;
    if (a->len != b->len)
        return false;
    return pyl_bytes_equal(a->data, b->data, a->len);
}


} // namespace pyl
