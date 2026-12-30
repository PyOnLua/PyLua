// pylua_ext.h — PyOnLua 二进制扩展库（.pil 插件）公共 C ABI
// 这是插件作者唯一需要包含的头：纯 C99 自含（仅 <stdint.h>/<stddef.h>），不依赖 pyl.h / 不链接宿主符号
// ============================================================================
#ifndef PYLUA_EXT_H
#define PYLUA_EXT_H
#include <stddef.h>
#include <stdint.h>

// ---- 版本 ----
// v4：表尾追加 per-VM 插件私有状态槽。v5：表尾追加 5 槽（值构造/异常/屏障）+ 2 槽（迭代协议），
// 同时 pyl_obj_hooks 尾加 GC mark 与协议钩子；v1–v4 布局与旧插件行为零变更。
// v6：表尾追加 16 槽——asyncio 事件桥 8 槽（aio_watch/unwatch/warm/wake/wake_ref/wake_unref/post/running）
// + 通用 8 槽（self_value/find_global/pcall_kw/kwargs/repr_value/isinstance/plugin_self/type_name）；
// 同版本表尾再追加 1 槽 aio_watch_cb（就绪回调，无需脚本侧消费者）。
// pyl_obj_hooks 不变。v1–v5 布局与旧插件行为零变更。
// v9：`raise` / `raise_value` / `raise_exception` 改为**非抛出**（只登记待抛异常并返回
//   PYL_UNDEF），配套表尾新增 `pending` 查询。C 帧因此总是正常返回，宿主在边界统一重抛；
//   插件必须在 raise* 之后立即 return，助手函数打 pending 后由调用方用 `pending` 早退。
//   这是不兼容变更：v8 及更早的 .pil 按旧语义（noreturn）编译，必须重编。
// v8：pyl_value 改为“立即数或句柄”，允许 GC 在 native/插件执行期搬迁：
//   · 对象值一律经 per-VM 句柄表；句柄是 GC 根，搬迁时就地更新，C 局部/结构体里的句柄不会悬垂；
//   · 临时句柄属于当前 native/插件调用帧，跨调用保存必须 handle_retain_slot 升级为持久句柄；
//   · 持久句柄是所有权引用：handle_retain/handle_retain_slot 每成功取得一份所有权，
//     就必须配对一次 handle_release；引用计数归零才回收槽（句柄即可继续复用该 token 共享访问）；
// v9 开发期修订（未对外发布，版本号仍为 9，旧 .pil 必须按本头重编）：
//   句柄表项增加 refs 引用计数；句柄载荷改为 [47] perm | [46:30] 17-bit 代际 | [29:0] 30-bit 槽号，
//   配合引用计数关闭“共享句柄被单方 release 失效”和热槽 ABA（活句柄期间槽不复用）；
//   删除 v7 的 roots_mark/roots_push/roots_release（句柄本身即根，v8 起已是 no-op）。
// 布局不再做 struct_size 逐字段探测；旧 .pil 必须按本头重编。
// v10（Fiber 全量迁移轮）：不保留 v9 兼容；内核 NativeFlags/NativeMode/NoSwitchGuard 能力语义
//   进入新 ABI 周期；所有 .pil 必须按本头重建（旧 v9 插件加载期明确拒绝）。
// v11（GCObject 8 字节头 + Str 码点长度槽）：GCObject 由 16 B 缩到 8 B（删除 next，
//   tt/flags/marked/size 偏移 0/1/2/4），Str 等载荷整体前移 8 字节；凡内联对象布局的
//   插件必须重编，旧 v10 插件加载期拒绝。
// v12（payload 池并入 OldSpace）：VM::gc 删除 GcPoolClass pool[32]（裸 payload 块改走
//   mm::OldSpace 的原始块页），VM 内部布局变化；凡内联 pyl.h 读 VM 字段的插件必须重编，
//   旧 v11 插件加载期拒绝。GC 对象布局与函数槽表不变。
// v13（ABI 能力扩展）：表尾追加 26 槽（缓冲区零拷贝 3 + 容器直通/删除 9 + 核心对象协议 7 + 异常链 3 +
//   Fiber/共享区 4，共 96 槽），新增 pyl_buffer_info / PYL_BUF_* / PYL_CMP_*；所有 .pil 必须按本头重建。
// v13 同版本表尾追加（不提升版本号）：再追加 1 槽 fiber_event_wait（共 97 槽；插件侧 Fiber 协作等待，
//   错误码 PYL_FIBER_WAIT_ERR_*）。版本号仍为 13，旧 .pil 前缀槽位不变。
#define PYL_ABI_VERSION 13
// 兼容下限：v13 为当前 ABI 基线，v1–v12 的 .pil 必须按本头重编，不得加载。
// loadlib/import 的版本探测统一按 [MIN, VERSION] 闭区间放行。
#define PYL_ABI_MIN_VERSION 13
#define PYL_API_HAS(api, field)                                                                                        \
    ((api) && (api)->struct_size >= (uint32_t)(offsetof(pyl_ApiV1, field) + sizeof(((pyl_ApiV1 *)0)->field)))

// 就绪位（aio_watch / aio_watch_cb 的 mask）
#define PYL_AIO_READ 1u
#define PYL_AIO_WRITE 2u
// 就绪登记 flags
#define PYL_AIO_ONESHOT 1u // 触发一次后宿主自动摘除
#define PYL_AIO_LEVEL                                                                                                  \
    2u // 保持登记（电平触发）。仅对无回调的 aio_watch 有意义：
       // 无回调登记默认 one-shot——事件交给脚本队列、插件无消费者时避免空转

#ifdef __cplusplus
extern "C" {
#endif

// ABI v12 不透明值（64 位）：立即数（None/True/False/int48/double）或 GC 句柄。
// 单例常量为固定位模式，可直接 == 比较；对象值不要自行解址，只经 API 使用。
// 句柄在所属调用帧内稳定（GC 搬迁会更新表项），跨调用保存先 handle_retain_slot。
// 句柄载荷不许插件自行解析：[47] perm | [46:30] 17-bit 代际 | [29:0] 30-bit 槽号。
typedef uint64_t pyl_value;
typedef struct pyl_vm pyl_vm; // 虚拟机（不透明，api 首参）
typedef struct pyl_kw pyl_kw; // 关键字参数表（不透明，仅经 kwarg 读取）

#define PYL_NONE (((pyl_value)0x7FFE << 48) | 0)  // None
#define PYL_TRUE (((pyl_value)0x7FFE << 48) | 1)  // True
#define PYL_FALSE (((pyl_value)0x7FFE << 48) | 2) // False
#define PYL_UNDEF (((pyl_value)0x7FFE << 48) | 4) // 哨兵：arg 越界/kwarg 缺省

// typeof 结果（注意与宿主内部枚举无关——本表是公共承诺）
enum {
    PYL_T_NONE,
    PYL_T_BOOL,
    PYL_T_INT,
    PYL_T_FLOAT,
    PYL_T_STR,
    PYL_T_BYTES,
    PYL_T_LIST,
    PYL_T_DICT,
    PYL_T_TUPLE,
    PYL_T_SET,
    PYL_T_RANGE,
    PYL_T_FUNCTION,
    PYL_T_MODULE,
    PYL_T_TYPE,
    PYL_T_INSTANCE,
    PYL_T_PLUGIN,
    PYL_T_OTHER, // file/regex/channel/迭代器等其余句柄类
};

// 比较算子（v13）
enum {
    PYL_CMP_LT = 0,
    PYL_CMP_LE = 1,
    PYL_CMP_EQ = 2,
    PYL_CMP_NE = 3,
    PYL_CMP_GT = 4,
    PYL_CMP_GE = 5,
};

// buffer_info 视图种类（v13）
enum {
    PYL_BUF_BYTES = 1,
    PYL_BUF_BYTEARRAY = 2,
    PYL_BUF_MEMORYVIEW = 3,
    PYL_BUF_ARRAY = 4,
    PYL_BUF_SHARED = 5,
    PYL_BUF_PLUGIN = 6,
};

// fiber_event_wait 错误码（v13 同版本表尾追加；与宿主 pyl.h PylFiberWaitErr 数值一致）
enum {
    PYL_FIBER_WAIT_ERR_NOT_GREEN = 1,       // 当前不在可挂起的 GreenThread（主线程/普通 Fiber）
    PYL_FIBER_WAIT_ERR_CANNOT_SUSPEND = 2,  // NoSwitchGuard / 跨原生回调边界，禁止切出
    PYL_FIBER_WAIT_ERR_INVALID = 3,         // fd/mask/timeout 参数非法
    PYL_FIBER_WAIT_ERR_ABORTED = 4,         // 被取消/异常唤醒（vm 已置 pending 异常，须立即返回）
    PYL_FIBER_WAIT_ERR_FAILED = 5,          // 等待登记或唤醒失败
};

// 零拷贝缓冲区视图（v13）：data 指针有效期至下次可能触发分配/GC/容器扩容的 api 调用
typedef struct pyl_buffer_info {
    void *data;
    size_t len;      // 总字节数
    size_t itemsize; // 元素字节数（bytes/bytearray=1）
    int readonly;    // 1=只读（bytes / readonly memoryview），0=可写
    int kind;        // PYL_BUF_*
} pyl_buffer_info;

// buffer_info / compare 枚举已在 pyl_obj_hooks 之前定义（v13）

// 插件函数形状（api 表每调用首参传入——无插件全局态要求；user 为
// new_function时登记的指针，原样回传做自识别载荷；入口调用时 user 恒 NULL）
typedef struct pyl_ApiV1 pyl_ApiV1;
typedef pyl_value (*pyl_cfun_t)(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t args_base, int nargs, pyl_kw *kw,
                                void *user);

// ---- 插件对象钩子表（进程级静态常量；宿主经 new_object 挂到 T_PLUGIN 对象上） ----
// v8+ 契约：插件 C 侧持有的全部 pyl_value 均是 ABI 句柄，由 VM 句柄表统一作为 GC 根。
// 宿主 gc_trav_plugin 不再调用 mark / mark_slots（两槽仅作 ABI 布局历史保留）。
// 跨调用或存入 C 侧结构体长期持有脚本值时，**必须**调用 handle_retain / handle_retain_slot
// 升级为持久句柄（并在 free 钩子中配对 handle_release），或存入 VM 托管容器（如模块/字典/列表）；
// 不得依赖 mark / mark_slots 保活。
typedef void (*pyl_mark_fn)(void *ud, pyl_value v);
typedef void (*pyl_mark_slots_fn)(void *ud, pyl_value *slot);

typedef struct pyl_obj_hooks {
    uint32_t struct_size;  // 前向兼容探测：恒填 sizeof(pyl_obj_hooks)
    const char *type_name; // 显示名（repr / 错误消息；可 NULL → "plugin"）
                           // v5：作为类型名——最后一个 '.' 前为 __module__、之后为类名；
                           //     无 '.' 归 builtins。同一 hooks 指针在 VM 内共享一个 Type。
    // 属性读取分发（脚本 obj.xxx）：返回值即属性；*err=1 → 宿主抛 AttributeError
    pyl_value (*getattr)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err);
    // 属性写入分发（脚本 obj.x = v）：NULL = 只读类型（写即 AttributeError）
    // v5：返回 0 = 已处理；-1 = 回落脚本属性字典（仅 PYL_OBJ_ALLOW_ATTRS）；其它 = AttributeError
    int (*setattr)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, pyl_value v);
    void (*free)(void *self); // GC 回收钩子（可 NULL = 无需清理）；只释放 C 资源与 handle_release，禁触其余 VM/api

    // ---- v5 表尾追加：按 struct_size 逐字段探测（缺失视为 NULL / 0） ----
    uint32_t flags;    // PYL_OBJ_ALLOW_ATTRS
    uint32_t reserved; // 恒 0
    // 历史保留槽（v8+ 宿主不再调用；跨调用保活请用 handle_retain / handle_retain_slot）
    void (*mark)(pyl_vm *vm, void *self, pyl_mark_fn cb, void *ud);
    // iter(self)：1 → *out 为迭代器值（PYL_UNDEF 视同"自身即迭代器"）；0 → 自身即迭代器
    int (*iter)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value *out);
    // next(self)：1 → *out 有效；0 → 耗尽。错误经 raise_exception 抛出
    int (*next)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value *out);
    // len(self)：*err=1 → 宿主报 TypeError（保持 err=0 时返回值 >= 0）
    int64_t (*len)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err);
    // getitem：*err=1 → pyl_getitem 抛 KeyError、pyl_trygetitem 未命中
    pyl_value (*getitem)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, int *err);
    // contains：*err=1 → 宿主报 TypeError；未提供钩子时回落迭代
    int (*contains)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value item, int *err);
    // call：调用期宿主设置 vm.ext_args_base/ext_nargs/ext_kw，插件可用 api->arg/nargs/kwarg；
    // 返回即调用结果，错误直接 raise（不经 [value, error] 元组）
    pyl_value (*call)(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t args_base, int nargs, pyl_kw *kw, void *self);
    // repr(self)：返回 str；*err=1 或返回非 str → 回落通用 <plugin object ...>
    pyl_value (*repr)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err);
    // ---- v7 表尾追加：历史保留槽（v8+ 宿主不再调用；跨调用保活请用 handle_retain / handle_retain_slot） ----
    void (*mark_slots)(pyl_vm *vm, void *self, pyl_mark_slots_fn cb, void *ud);

    // ---- v13 表尾追加：对象协议钩子（struct_size 探测） ----
    // setitem：obj[key] = val；0 = 成功，非 0 = 失败（未设 pending 时宿主抛 TypeError）
    int (*setitem)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, pyl_value val);
    // delitem：del obj[key]；0 = 成功，非 0 = 失败（未设 pending 时宿主抛 KeyError）
    int (*delitem)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key);
    // delattr：del obj.name；0 = 已处理，-1 = 回落脚本属性字典（仅 PYL_OBJ_ALLOW_ATTRS），其它 = AttributeError
    int (*delattr)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name);
    // str(self)：返回 str；*err=1 或返回非 str → 回落 repr
    pyl_value (*str)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err);
    // bool(self)：1 = True，0 = False；*err=1 抛错。优先于 len 钩子
    int (*bool_val)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err);
    // self == other：1 = 相等，0 = 不等，-1 = NotImplemented（回落反射/身份比较）；*err=1 抛错
    int (*equal)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value other, int *err);
    // hash(self)：*err=1 → TypeError（不可哈希）
    uint64_t (*hash)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err);
    // with self as x：__enter__，返回值即 as 目标
    pyl_value (*enter)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err);
    // with 退出：__exit__(exc_type, exc_val, exc_tb)；返回 1 = 吞掉异常，0 = 继续传播
    int (*exit)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value exc_type, pyl_value exc_val, pyl_value exc_tb,
                int *err);
    // 缓冲协议导出：1 = 已填充 *out（供 memoryview / buffer_info 使用），0 = 不支持缓冲
    int (*buffer)(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_buffer_info *out);
} pyl_obj_hooks;

// 显式启用宿主托管的脚本属性字典（未置位 = 旧 v4 只读语义）
#define PYL_OBJ_ALLOW_ATTRS 1u
// 旧 v4 尺寸基线：只覆盖到 free 为止的 hooks 表（flags 及之后全部缺失）
#define PYL_OBJ_HOOKS_V4_SIZE ((uint32_t)offsetof(pyl_obj_hooks, flags))
// 逐字段探测：struct_size 覆盖该字段才算存在（含 flags 自身）
#define PYL_OBJ_HAS(h, field)                                                                                          \
    ((h) && (h)->struct_size >= (uint32_t)(offsetof(pyl_obj_hooks, field) + sizeof(((pyl_obj_hooks *)0)->field)))

// 受保护原生调用：fn 在 pyl_pcall_native 的保护落点内运行；任何错误（OOM/脚本异常）
// 都不会穿透插件/外部 C 栈帧，而是回到本调用并返回非 0、*err 为异常值。插件据此清理后
// 可用 raise_value 重新抛出，或在 C 回调边界吞掉（ctypes 语义）。
typedef int (*pyl_pcall_native_fn)(pyl_vm *, void *ud);

// 阻塞型原生工作函数（v13）：在后台 Worker 线程运行，严禁触碰 pyl_vm / pyl_ApiV1。
// 返回 0 表示成功，非 0 为插件自定义错误码。
typedef int (*pyl_blocking_fn)(void *ud);

// ---- API 表（函数槽 97 个）----
// v1 28 + v2 3 + v3 1 + v4 2 + v5 7 + v6 17（事件桥 8 + 通用 8 + 就绪回调 1）
// + v7 gc_poll 1 + v8 10（句柄 7 + byte_len 1 + temp_mark/temp_release 2）+ v9 pending 1
// + v13 26（buffer 3 + 容器/删除 9 + 核心协议 7 + 异常链 3 + Fiber/共享区 4）。
// 当前版本号 13（不保留 v12 及更早兼容，旧 .pil 须按本头重编）。
// 布局变更后旧 .pil 必须重编；后续版本只能尾加。
struct pyl_ApiV1 {
    int abi_version;      // 恒 = PYL_ABI_VERSION
    uint32_t struct_size; // = sizeof(struct pyl_ApiV1)，供插件探测表尾新增槽位

    // —— 实参（仅在当前调用内有效，在协程栈上自动保活） ——
    pyl_value (*arg)(pyl_vm *, int i);          // 第 i 个位置实参（0 起）；越界 PYL_UNDEF
    int (*nargs)(pyl_vm *);                     // 位置实参数
    pyl_value (*kwarg)(pyl_vm *, const char *); // 关键字实参按名取；缺省 PYL_UNDEF

    // —— 类型与判定 ——
    int (*type)(pyl_vm *, pyl_value);            // PYL_T_*；O(1) 永不抛错
    int (*truth)(pyl_vm *, pyl_value, int *err); // Python 真值（__bool__ 保护式）

    // —— 构造 ——
    pyl_value (*new_int)(pyl_vm *, int64_t); // 超 int48 域自动升 bigint
    pyl_value (*new_float)(double);
    pyl_value (*new_str)(pyl_vm *, const char *, size_t); // UTF-8 字节（拷贝）
    pyl_value (*new_bytes)(pyl_vm *, const void *, size_t);
    pyl_value (*new_list)(pyl_vm *);
    pyl_value (*new_dict)(pyl_vm *);
    pyl_value (*new_module)(pyl_vm *, const char *);             // 建 Module（设 __name__）；不注册 sys.modules
    pyl_value (*new_function)(pyl_vm *, pyl_cfun_t, void *user); // 包成脚本可调用
    pyl_value (*new_object)(pyl_vm *, const pyl_obj_hooks *, void *self); // T_PLUGIN 对象

    // —— 写侧（成功返回 0；类型违约抛错） ——
    int (*list_push)(pyl_vm *, pyl_value, pyl_value); // list 尾插
    int (*dict_set)(pyl_vm *, pyl_value, pyl_value, pyl_value);
    int (*module_set)(pyl_vm *, pyl_value, const char *, pyl_value);        // 模块导出
    int (*setattr)(pyl_vm *, pyl_value, const char *, pyl_value, int *err); // obj.x=v
    int (*setitem)(pyl_vm *, pyl_value, pyl_value, pyl_value, int *err);    // obj[k]=v

    // —— 读侧（指针有效期至下次 api 调用） ——
    const char *(*str_data)(pyl_vm *, pyl_value, size_t *n);           // 非 NUL 结尾；n=字节数
    const void *(*bytes_data)(pyl_vm *, pyl_value, size_t *n);         // 兼容收 bytearray（只读）
    int64_t (*as_int)(pyl_vm *, pyl_value, int *ok);                   // int48/bool/Int64；bigint 超域 ok=0
    double (*as_float)(pyl_vm *, pyl_value, int *ok);                  // int/float 互转；bigint ok=0
    int64_t (*len)(pyl_vm *, pyl_value, int *err);                     // 脚本语义 len（str=字符数）
    pyl_value (*getitem)(pyl_vm *, pyl_value, pyl_value, int *err);    // obj[k] 通用下标读
    pyl_value (*getattr)(pyl_vm *, pyl_value, const char *, int *err); // 属性/方法读取

    // —— 调用与抛错 ——
    pyl_value (*pcall)(pyl_vm *, pyl_value fn, const pyl_value *args, int n, int *err);
    // v9：登记 RuntimeError(fmt) 并返回 PYL_UNDEF，**不抛**。调用方必须立即 return；
    // 宿主在 ext_trampoline / 钩子分发 / pcall·pcall_native 落点统一重抛。
    pyl_value (*raise)(pyl_vm *, const char *fmt, ...);

    // ---- 生命周期（跨重入调用持值） ----
    // v8 起 API 的脚本值是句柄：句柄表是 GC 根，句柄本身即根，跨重入调用持有无需额外操作；
    // 长循环用 temp_mark/temp_release（表尾）逐轮释放本轮产物。
    // 跨 native 返回的长期值用 handle_retain / handle_retain_slot 升级为持久句柄（须配对
    // handle_release），或放进 GC 可见容器（如模块/字典/列表）。

    // ---- v2 表尾追加 ----
    pyl_value (*raise_value)(pyl_vm *, pyl_value exc);    // v9：登记已有异常实例后返回（非抛出）
    pyl_value (*new_int_u64)(pyl_vm *, uint64_t);         // u64 全正域：≤INT64_MAX 同 new_int
    uint64_t (*as_int_u64)(pyl_vm *, pyl_value, int *ok); // int48/bool/Int64 直取

    // ---- v3 表尾追加 ----
    int (*pcall_native)(pyl_vm *, pyl_pcall_native_fn fn, void *ud, pyl_value *err);

    // ---- v4 表尾追加：per-VM 插件私有状态 ----
    // key 为插件自选的稳定地址（如静态变量地址）。set 命中同一 key 时先调用旧 free_fn 再替换。
    // free_fn 在 VM 的 GC 对象全部释放后调用（vm_destroy），不得触碰 pyl_value / 任何 VM api。
    void *(*vm_state_get)(pyl_vm *, const void *key);
    int (*vm_state_set)(pyl_vm *, const void *key, void *state, void (*free_fn)(void *));

    // ---- v5 表尾追加 ----
    // 构造 tuple。items 为插件 C 侧局部值；构造期不跑用户代码、无 GC 点（无需 pin）。
    pyl_value (*new_tuple)(pyl_vm *, const pyl_value *items, uint32_t n);
    // 构造 set/frozenset。元素入表可触发 __hash__：宿主用已挂根的 staging list 保活元素。
    pyl_value (*new_set)(pyl_vm *, const pyl_value *items, uint32_t n, int frozen);
    // 按 模块.类名 实例化异常。module 为 NULL/""/"builtins" → 内建异常；否则 sys.modules[module]。
    // 查找失败或不是异常类 → *err=1、返回 PYL_NONE。
    pyl_value (*new_exception)(pyl_vm *, const char *module, const char *cls, const char *msg, int *err);
    // 按 模块.类名 构造异常并登记 pending，返回 PYL_UNDEF（v9：非抛出）；查找失败回落
    // RuntimeError(msg)。调用方必须立即 return。
    pyl_value (*raise_exception)(pyl_vm *, const char *module, const char *cls, const char *msg);
    // 写屏障：增量 major 期间向插件外部透出或写入容器后调用（内部 gc_barrier_value）。
    // v8+ 插件 C 侧只持句柄，由句柄表统一保活；跨调用持有须用 handle_retain / handle_retain_slot。
    void (*barrier)(pyl_vm *, pyl_value v);

    // ---- v5 表尾追加（迭代协议，保护式；ABI 版本保持 5） ----
    // 取迭代器：成功返回迭代器值；*err=1 → 不可迭代（原异常被吞，返回 PYL_NONE）。
    // 与 getitem/len 同型：不把"不可迭代"当错误抛出，便于插件探测；需要异常语义时用 raise_value。
    pyl_value (*getiter)(pyl_vm *, pyl_value v, int *err);
    // 迭代一步：1 = 产出且 *out 有效；0 = 耗尽（*out=PYL_NONE）；-1 = 出错（*err=1，*out 为异常对象）。
    // 迭代器/当前元素是句柄（本帧临时区，本身即根）；长循环逐轮 temp_release（见 pylua_ext.hpp 的 IterGuard）。
    int (*iternext)(pyl_vm *, pyl_value it, pyl_value *out, int *err);

    // ---- v6 表尾追加：asyncio 事件桥 8 槽 ----
    // 把 fd 的可读/可写兴趣登记进本 VM 的 poller（仅 owner 线程）。
    // owner = 插件对象的 self（或 NULL）：GC 回收该对象时宿主自动摘除其全部登记。
    // token 原样随事件回传（完整 64 位 int64）。
    // 无回调登记默认 one-shot（就绪一次即摘，事件进脚本队列、插件侧没有消费者时避免空转）；
    // 置 PYL_AIO_LEVEL 保持登记。需要真正"就绪回调"请用 aio_watch_cb。
    // 返回 0 = 成功，-1 = 失败（fd 不可等待；Windows 仅 socket）。
    int (*aio_watch)(pyl_vm *, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags);
    // 摘除登记；返回后保证该 token 不再产生事件（同线程同步语义）。0 = 已摘除 / -1 = 无此项。
    int (*aio_unwatch)(pyl_vm *, void *owner, intptr_t fd, uint32_t mask, int64_t token);
    // 取本 VM 的唤醒/投递句柄（仅 owner 线程；幂等；失败 NULL）。跨线程使用前先 aio_wake_ref。
    void *(*aio_warm)(pyl_vm *);
    // 任意线程：唤醒阻塞中的 poll。返回 1 = 已投递 / 0 = 无效或 VM 已销毁。
    int (*aio_wake)(void *handle);
    void (*aio_wake_ref)(void *handle);
    void (*aio_wake_unref)(void *handle);
    // 任意线程：把回调排入事件循环线程。payload 为脚本值时，owner 线程在 post 前须用
    // handle_retain 升级为持久句柄、回调结束后 handle_release（GC 经持久句柄表保活）；
    // 跨线程只允许立即数或已持久化的句柄，临时句柄会在发起帧返回时作废。
    // 回调里 api->arg(vm, 0) 取得 payload。owner 用于对象回收时丢弃排队回调（可 NULL）。
    // 返回 1 = 已入队 / 0 = 句柄无效或已关闭。
    int (*aio_post)(void *handle, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags);
    // 1 = 事件循环正在运行（插件据此在同步阻塞与异步等待之间选择）。
    int (*aio_running)(pyl_vm *);

    // ---- v6 表尾追加：通用 8 槽 ----
    // 当前正在分发的插件对象（钩子/插件函数调用期）；其余时刻 PYL_NONE。
    // 分发期间对象必活；需要跨调用长期持有请用 handle_retain / handle_retain_slot（或存进模块容器）。
    pyl_value (*self_value)(pyl_vm *);
    // 按 模块.名字 取任意对象（类/常量/函数）。module 为 NULL/""/"builtins" → 内建，否则 sys.modules[module]。
    // 缺失 → *err=1 + PYL_NONE。不触发 import。
    pyl_value (*find_global)(pyl_vm *, const char *module, const char *name, int *err);
    // 保护式关键字调用，等价脚本 fn(*args, **kw)。kwdict 为 dict 或 PYL_NONE。
    // 失败 → *err=1、返回异常值。
    pyl_value (*pcall_kw)(pyl_vm *, pyl_value fn, const pyl_value *args, int n, pyl_value kwdict, int *err);
    // 当前插件函数/钩子调用收到的全部关键字实参 → 新 dict（拷贝）；无关键字 → PYL_NONE。
    pyl_value (*kwargs)(pyl_vm *);
    // 任意脚本值 → str（保护式：repr 可执行用户代码）。失败 → *err=1 + PYL_NONE。
    pyl_value (*repr_value)(pyl_vm *, pyl_value v, int *err);
    // 类成员判定（保护式）：1 = 命中 / 0 = 未命中 / -1 = 判定过程抛错（*err=1）。
    int (*isinstance)(pyl_vm *, pyl_value v, pyl_value cls, int *err);
    // 安全下转型：v 是插件对象且 hooks 指针相同 → *out = self、返回 1；否则 *out=NULL、返回 0。
    int (*plugin_self)(pyl_vm *, pyl_value v, const pyl_obj_hooks *hooks, void **out);
    // 值的类型名（C 串，不执行用户代码、不分配）；指针有效至下次 api 调用（scratch 缓冲）。
    const char *(*type_name)(pyl_vm *, pyl_value v);

    // ---- v6 同版本表尾追加（1 槽）：就绪回调 ----
    // 与 aio_watch 同参数，但就绪时在事件循环线程调用 fn（fn 也可以由插件在回调里
    // 继续 aio_post / 调脚本回调）。默认电平触发（回调自行消费或 aio_unwatch，
    // 否则 fd 持续就绪会反复回调）；PYL_AIO_ONESHOT 触发一次即摘。
    // 回调里 api->arg(vm, 0) = token（int）；回调期间对象 owner 保证存活（宿主已钉住该对象）。
    // 返回 0 = 成功，-1 = 失败。
    int (*aio_watch_cb)(pyl_vm *, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags,
                        pyl_cfun_t fn, void *user);

    // ---- v7：精确根 safepoint 轮询 ----
    // 插件长循环每 N 次迭代调用；语义等同解释器 handler 尾 safepoint。
    // 返回值是句柄（本身即根），跨 API 调用继续持有无需额外保活。
    void (*gc_poll)(pyl_vm *);

    // ---- v8/v9：句柄生命周期（句柄本身即根） ----
    // 取得一份持久所有权：临时句柄 → 新建持久槽（refs=1）；已是持久句柄 → 就地 refs++。
    // 无论哪种，成功返回后都必须配对一次 handle_release（同一 token 可由多方共享）。
    pyl_value (*handle_retain)(pyl_vm *, pyl_value);
    // 就地取得一份槽所有权：临时句柄 → 升级为持久（refs=1，返回 1）；
    // 已是持久句柄 → 校验后 refs++（返回 0）。两种情况都需为该槽配对一次 handle_release。
    int (*handle_retain_slot)(pyl_vm *, pyl_value *);
    // 释放一份持久所有权；refs 归零才真正回收槽并推进代际。
    // 临时句柄无需释放（帧返回自动作废；release 临时句柄安全且无副作用）。
    // 例外：handle_release 只改句柄表元数据（不分配、不触发 GC），允许在对象 free 钩子中
    // 调用以归还持久所有权；free 钩子内仍禁止调用其余 VM api。
    void (*handle_release)(pyl_vm *, pyl_value);
    // 解码后比较对象身份（跨搬迁有效）；不是句柄位比较。
    int (*handle_same)(pyl_vm *, pyl_value, pyl_value);
    // 稳定身份号：字符串/字节为内容哈希族，容器/实例为身份族（跨搬迁稳定）。
    uint64_t (*handle_identity)(pyl_vm *, pyl_value);
    // 复制借用数据（推荐跨后续 API 调用缓存内容时使用）；cap 不足返回所需长度。
    size_t (*str_copy)(pyl_vm *, pyl_value, char *dst, size_t cap);
    size_t (*bytes_copy)(pyl_vm *, pyl_value, void *dst, size_t cap);

    // ---- v8 同版本表尾追加：文本 UTF-8 字节数 ----
    // str = 字节数（O(1)）；非文本 *err=1 且返回 -1（同 len 口径）。
    int64_t (*byte_len)(pyl_vm *, pyl_value, int *err);

    // ---- v8 同版本表尾追加（2 槽）：临时句柄的帧内水位 ----
    // 批量取行/长循环里 new_* 的返回值都是本帧临时句柄（整帧存活、逐轮累积成根）。
    // temp_mark 记当前水位；temp_release(mark) 释放该水位之后的全部临时句柄——其
    // pyl_value 立即失效（不得再用）。要跨轮/跨调用保留的值先 handle_retain(_slot)。
    uint32_t (*temp_mark)(pyl_vm *);
    void (*temp_release)(pyl_vm *, uint32_t mark);

    // ---- v9 表尾追加（1 槽）：pending 异常查询 ----
    // raise* 登记后为真。C 侧助手函数打 pending 后返回哨兵，调用方用本槽统一早退；
    // 宿主边界负责重抛（见头文件顶部 v9 说明）。
    int (*pending)(pyl_vm *);

    // ---- v13 表尾追加（22 槽）：缓冲区/容器直通/核心协议/异常链 ----
    // 缓冲区零拷贝视图：1=成功填充 *out；0=非缓冲区对象；出错 *err=1 并返回 0。
    int (*buffer_info)(pyl_vm *, pyl_value v, pyl_buffer_info *out, int *err);
    // 预分配未初始化 bytes（len>0 时 *out_data 指向可写载荷，适合加密/解码/接收直写）。
    pyl_value (*new_bytes_uninit)(pyl_vm *, size_t len, void **out_data);
    // 构造 bytearray（data==NULL 且 len>0 时分配并清零 len 字节）。
    pyl_value (*new_bytearray)(pyl_vm *, const void *data, size_t len);

    // 容器直通与删除原语
    pyl_value (*new_list_n)(pyl_vm *, size_t cap);
    pyl_value (*seq_get)(pyl_vm *, pyl_value seq, int64_t idx, int *err);
    int (*list_set)(pyl_vm *, pyl_value list, int64_t idx, pyl_value val, int *err);
    pyl_value (*dict_get)(pyl_vm *, pyl_value dict, pyl_value key, int *found, int *err);
    pyl_value (*dict_get_cstr)(pyl_vm *, pyl_value dict, const char *key, int *found, int *err);
    int (*dict_del)(pyl_vm *, pyl_value dict, pyl_value key, int *err);
    // 步进遍历 dict（无迭代器分配）：*cursor 初值传 0；1=产出 *key/*val，0=结束，-1=出错。
    int (*dict_next)(pyl_vm *, pyl_value dict, size_t *cursor, pyl_value *key, pyl_value *val);
    int (*delitem)(pyl_vm *, pyl_value obj, pyl_value key, int *err);
    int (*delattr)(pyl_vm *, pyl_value obj, const char *name, int *err);

    // 核心 Python 对象协议
    pyl_value (*str_value)(pyl_vm *, pyl_value v, int *err);
    int (*callable)(pyl_vm *, pyl_value v);
    int (*equal)(pyl_vm *, pyl_value a, pyl_value b, int *err);
    int (*compare)(pyl_vm *, pyl_value a, pyl_value b, int op, int *err);
    uint64_t (*hash)(pyl_vm *, pyl_value v, int *err);
    pyl_value (*new_exception_type)(pyl_vm *, const char *module, const char *name, pyl_value base);
    pyl_value (*import_module)(pyl_vm *, const char *name, int *err);

    // pending 异常读取/清除与异常链（raise exc from cause）
    pyl_value (*get_pending)(pyl_vm *);
    void (*clear_pending)(pyl_vm *);
    pyl_value (*raise_from)(pyl_vm *, pyl_value exc, pyl_value cause);

    // ---- v13 表尾追加（4 槽）：Fiber/GreenThread 阻塞协作 + thread_shared 共享区 ----
    // 将纯 C 阻塞任务卸载到 VM 的 FiberWorkerPool 执行；fn 内严禁触碰 VM/api。
    // 返回 fn 的返回值；调度失败时 *err=1 并返回 -1。
    int (*blocking_call)(pyl_vm *, pyl_blocking_fn fn, void *ud, int *err);
    // GreenThread 协作让出提示：在 green_mode 下标记安全点让出并返回 1；非 green_mode 返回 0。
    int (*green_yield)(pyl_vm *);
    // 查询当前 Fiber/GreenThread 是否收到取消请求：1 = 已请求取消，0 = 否。
    int (*green_cancelled)(pyl_vm *);
    // thread_shared 零拷贝共享区数据视图（仅 Buffer/Array 类型）：1 = 成功，0 = 非共享数据区。
    int (*shared_data)(pyl_vm *, pyl_value v, void **out_data, size_t *out_len, int *out_writable);

    // ---- v13 同版本表尾追加（不提升版本号）：插件侧 Fiber 协作等待 ----
    // 在 GreenThread 内挂起当前 Fiber 直到 fd 可读/可写或超时；mask 用 PYL_AIO_READ/PYL_AIO_WRITE。
    // timeout_s: <0 无限等待；0 立即返回超时；>0 秒超时。仅允许在可挂起的 GreenThread 内调用
    // （主线程/普通 Fiber/NoSwitchGuard/跨原生回调边界返回 -1 并置错误码）。
    // 返回：>0 = 就绪位（1=可读 / 2=可写）；0 = 超时；-1 = 失败且 *err = PYL_FIBER_WAIT_ERR_*。
    // *err == PYL_FIBER_WAIT_ERR_ABORTED 时宿主已置 pending 异常（取消/等待错误），插件须立即
    // 返回 PYL_UNDEF 让宿主重抛，不要覆盖 pending。
    int (*fiber_event_wait)(pyl_vm *, intptr_t fd, uint32_t mask, double timeout_s, int *err);
};

#ifdef __cplusplus
} // extern "C"
#endif
#endif /* PYLUA_EXT_H */
