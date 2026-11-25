// pylua_ext.h — PyOnLua 二进制扩展库（.pil 插件）公共 C ABI（v1=v0.12；v2=2026-11-23 表尾追加）
// ============================================================================
// 这是插件作者唯一需要包含的头：纯 C99 自含（仅 <stdint.h>/<stddef.h>），
// 不依赖 pyl.h / 不链接宿主符号——api 经 pyl_ApiV1 函数指针表传入（每次调用
// 首参），插件编译为 -shared 动态库（Windows=mingw/MSVC dll，POSIX=.so），
// 任意扩展名均可（约定 .pil；LoadLibraryW/dlopen 按完整路径加载不挑扩展名）。
//
// 【入口约定】插件导出（extern "C"/C 函数）：
//   pyl_value pyl_module_<模块名>(api, vm, args_base, nargs, kw, user)
//     import x 命中 x.pil 时自动调用（模块名点分→下划线：import a.b → a/b.pil
//     的 pyl_module_a_b）；loadlib(path, "pyl_module_x") 手动取得后调用亦同。
//     通常：api->new_module 建 Module → module_set 导出函数/常量 → 返回 Module。
//   int pyl_abi_version(void)   （可选）返回编译时 PYL_ABI_VERSION；宿主放行
//     plugin ≤ host（表尾追加单调向后兼容——v1 插件跑在 v2 宿主上合法），plugin
//     更新于宿主即拒载（未导出视为 v1）。
//
// 【ABI 承诺】pyl_ApiV1 布局与函数语义自 v1 起冻结：新能力只能表尾追加函数指针
// 或经 struct_size 探测——已有槽位与语义永不变更。
//
// 【GC 安全契约（重要）】pyl_value 是 NaN-box 的 64 位不透明句柄，放在 C 局部变量
// 里时 GC 根扫描看不见。GC 只可能在 api 调用内部触发，而且只有会跑脚本的 api 才到
// 得了安全点；纯分配的 api（new_*、list_push、module_set、as_*……）不触发回收
//（2026-11-24 起分配点不是 GC 点）。两次 api 调用之间绝不发生 GC。由此两条规则：
//   (a) 会跑脚本的 api（pcall、getattr/setattr、getitem/setitem、len/truth 的实例
//       分支、dict_set 的实例键）在执行脚本之前把全部 pyl_value 参数送进协程栈或
//       显式 pin——单个 api 调用内不丢参数（宿主承诺）；
//   (b) 插件 C 局部跨"会跑脚本的 api 调用"持有的值，必须显式 api->pin/unpin（api
//       无法保护不是自己参数的值）。经典反例（UAF）：
//         pyl_value l = api->new_list(vm);                 // l 只在 C 局部
//         pyl_value x = api->getitem(vm, obj, k, &err);   // ← obj[k] 可跑脚本的 __getitem__
//         api->list_push(vm, l, x);                       // l 悬挂
//       正确写法：h = api->pin(vm, l); ... api->unpin(vm, h);
//   豁免口诀：arg() 实参区在协程栈上有根（整个调用期间恒有效）；创建后立刻作为
//   下一个 api 参数的值零间隙免 pin（规则 a 接管）；纯分配 api 与无分配函数
//   （new_int/new_float/typeof/as_int/str_data...）体内无安全点——其间的 C 局部值不丢。
//   漏 unpin 仅多保留一帧（保守安全，自愈）；漏 pin 才是致命方向。
//
// 【其它契约】
//   - 抛错规范（v0.15 记档，详见 docs/嵌入指南.md §5）：native 函数体多数场景
//     直接复用内建异常族（api->raise = RuntimeError；ValueError/OSError 等经
//     api->pcall 保护通道外的宿主侧 pyl_error）。自定义异常类不可走 ExcKind
//     查表（枚举编译期固定）——在插件 import 时机创建（__create_class__ 继承
//     Exception，或建模块后由脚本层定义——zlib 先例），挂自身生命周期、不进
//     全局 bootstrap。脚本层自定义异常零预载（定义先于使用，CPython 同构）。
//   - 库进程级去重、永不卸载（Lua 同款）；同一 .pil 可被多个 VM（threads 多
//     universe）加载，每次独立调入口 → 插件函数须可重入、自守全局状态。
//   - 插件限本 VM 线程内同步调用；禁自起线程触碰 vm/api；跨 VM 传值走宿主
//     threads + serialize（pyl_value 不可跨 VM）。
//   - 错误两通道：pcall/getattr/getitem/setattr/truth/len 为保护式（err 出参 +
//     返回异常对象，longjmp 不穿插件帧）；api->raise 主动抛（noreturn——调用点
//     须处于"可放弃"状态，不得持有需清理的 C 资源）；类型违约（如 list_push
//     传非 list）直接抛错，同 Lua arg error 语义。
//   - str_data/bytes_data 返回的指针有效期至下一次 api 调用（需持有须拷贝或 pin）；
//     str_data 非 NUL 结尾，靠出参 n 定界。len() 是脚本语义（str 为字符数），
//     str_data 的 n 是字节数——两个口径。
//   - 数值：new_int 全 int64 域（超 int48 自动升 bigint）；as_int 对超 int64 的
//     bigint 置 ok=0（v2 起正域可走 as_int_u64/new_int_u64 全 u64 通道）。
//   - 安全模型：插件是受信原生代码（与宿主同权限），无沙箱——只加载可信来源。
// ============================================================================
#pragma once
#include <stdint.h>
#include <stddef.h>

// ---- ABI 版本（v2：仅表尾追加 raise_value/new_int_u64，旧槽零变更）----
#define PYL_ABI_VERSION 2

#if defined(__GNUC__) || defined(__clang__)
#define PYL_API_NORETURN __attribute__((noreturn))
#else
#define PYL_API_NORETURN
#endif

#ifdef __cplusplus
extern "C" {
#endif

// NaN-box 不透明值（64 位）。单例常量为固定位模式，直接 == 比较。
typedef uint64_t pyl_value;
typedef struct pyl_vm pyl_vm;   // 虚拟机（不透明，api 首参）
typedef struct pyl_kw  pyl_kw;  // 关键字参数表（不透明，仅经 kwarg 读取）

#define PYL_NONE  (((pyl_value)0x7FFE << 48) | 0)  // None
#define PYL_TRUE  (((pyl_value)0x7FFE << 48) | 1)  // True
#define PYL_FALSE (((pyl_value)0x7FFE << 48) | 2)  // False
#define PYL_UNDEF (((pyl_value)0x7FFE << 48) | 4)  // 哨兵：arg 越界/kwarg 缺省

// typeof 结果（注意与宿主内部枚举无关——本表是公共承诺）
enum {
  PYL_T_NONE, PYL_T_BOOL, PYL_T_INT, PYL_T_FLOAT, PYL_T_STR, PYL_T_BYTES,
  PYL_T_LIST, PYL_T_DICT, PYL_T_TUPLE, PYL_T_SET, PYL_T_RANGE,
  PYL_T_FUNCTION, PYL_T_MODULE, PYL_T_TYPE, PYL_T_INSTANCE, PYL_T_PLUGIN,
  PYL_T_OTHER,  // file/regex/channel/迭代器等其余句柄类
};

// 插件函数形状（api 表每调用首参传入——无插件全局态要求；user 为 new_function
// 时登记的指针，原样回传做自识别载荷；入口调用时 user 恒 NULL）
typedef struct pyl_ApiV1 pyl_ApiV1;
typedef pyl_value (*pyl_cfun_t)(const pyl_ApiV1* api, pyl_vm* vm,
                                uint32_t args_base, int nargs, pyl_kw* kw,
                                void* user);

// ---- 插件对象钩子表（进程级静态常量；宿主经 new_object 挂到 T_PLUGIN 对象上）----
// 契约：self 禁持 pyl_value（无 mark 钩子——GC 看不见其中脚本值引用，挂了即
// 悬挂；需关联脚本值由脚本侧持有，或存 int id 走插件自有注册表）；free 在 GC
// sweep 期调用——只许释放自身 C 资源，禁碰 vm/api；钩子分发不在 trampoline 内
// （其中禁用 arg/nargs/kwarg）。
typedef struct pyl_obj_hooks {
  uint32_t struct_size;   // 前向兼容探测：恒填 sizeof(pyl_obj_hooks)
  const char* type_name;  // 显示名（repr / 错误消息；可 NULL → "plugin"）
  // 属性读取分发（脚本 obj.xxx）：返回值即属性；*err=1 → 宿主抛 AttributeError
  pyl_value (*getattr)(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                       const char* name, int* err);
  // 属性写入分发（脚本 obj.x = v）：NULL = 只读类型（写即 AttributeError）；
  // 返回 0 成功、非 0 宿主抛 AttributeError
  int (*setattr)(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                 const char* name, pyl_value v);
  void (*free)(void* self);  // GC 回收钩子（可 NULL = 无需清理）
} pyl_obj_hooks;

// ---- API 表（v1 = 30 函数；v2 表尾追加 3 = 33。布局冻结，只能尾加）----
struct pyl_ApiV1 {
  int abi_version;  // 恒 = PYL_ABI_VERSION

  // —— 实参（仅在本函数/入口调用内有效；实参区在协程栈上有根，恒有效）——
  pyl_value (*arg)(pyl_vm*, int i);          // 第 i 个位置实参（0 起）；越界 PYL_UNDEF
  int       (*nargs)(pyl_vm*);               // 位置实参数
  pyl_value (*kwarg)(pyl_vm*, const char*);  // 关键字实参按名取；缺省 PYL_UNDEF

  // —— 类型与判定 ——
  int (*type)(pyl_vm*, pyl_value);               // PYL_T_*；O(1) 永不抛错
                                                 //（名从 lua_type；避免 GNU C 的 typeof 关键字）
  int (*truth)(pyl_vm*, pyl_value, int* err);    // Python 真值（None/False/0/空容器假；
                                                 // instance __bool__ 保护式，err=1 返回 0）
  // —— 构造（new_int/new_float 无分配；其余只分配、不跑脚本——2026-11-24 起分配不触发回收）——
  pyl_value (*new_int)(pyl_vm*, int64_t);        // 超 int48 域自动升 bigint
  pyl_value (*new_float)(double);
  pyl_value (*new_str)(pyl_vm*, const char*, size_t);   // UTF-8 字节（拷贝）
  pyl_value (*new_bytes)(pyl_vm*, const void*, size_t);
  pyl_value (*new_list)(pyl_vm*);
  pyl_value (*new_dict)(pyl_vm*);
  pyl_value (*new_module)(pyl_vm*, const char*);        // 建 Module（设 __name__）；
                                                        // 不注册 sys.modules
  pyl_value (*new_function)(pyl_vm*, pyl_cfun_t, void* user);  // 包成脚本可调用
  pyl_value (*new_object)(pyl_vm*, const pyl_obj_hooks*, void* self);  // T_PLUGIN 对象

  // —— 写侧（成功返回 0；类型违约直接抛错。list_push/module_set 不跑脚本；dict_set 的
  //    实例键可跑脚本——参数由实现钉住，规则 a）——
  int (*list_push)(pyl_vm*, pyl_value, pyl_value);       // list 尾插
  int (*dict_set)(pyl_vm*, pyl_value, pyl_value, pyl_value);
  int (*module_set)(pyl_vm*, pyl_value, const char*, pyl_value);  // 模块导出
  int (*setattr)(pyl_vm*, pyl_value, const char*, pyl_value, int* err);  // obj.x=v
  int (*setitem)(pyl_vm*, pyl_value, pyl_value, pyl_value, int* err);   // obj[k]=v
                                                       // （list[i]/d[k]/__setitem__；getitem 对偶）

  // —— 读侧（指针有效期至下次 api 调用）——
  const char* (*str_data)(pyl_vm*, pyl_value, size_t* n);  // 非 NUL 结尾；n=字节数
  const void* (*bytes_data)(pyl_vm*, pyl_value, size_t* n); // 兼容收 bytearray（只读）
  int64_t (*as_int)(pyl_vm*, pyl_value, int* ok);   // int48/bool/Int64；bigint 超域 ok=0
  double  (*as_float)(pyl_vm*, pyl_value, int* ok); // int/float 互转；bigint ok=0
  int64_t (*len)(pyl_vm*, pyl_value, int* err);     // 脚本语义 len()（str=字符数）；
                                                     // instance __len__ 保护式
  pyl_value (*getitem)(pyl_vm*, pyl_value, pyl_value, int* err);  // obj[k] 通用下标读
  pyl_value (*getattr)(pyl_vm*, pyl_value, const char*, int* err); // 属性/方法读取

  // —— 调用与抛错（保护式：异常不 longjmp 穿插件帧）——
  pyl_value (*pcall)(pyl_vm*, pyl_value fn, const pyl_value* args, int n, int* err);
                                   // 保护调用任意可调用；err=0 返回结果，
                                   // err=1 返回异常对象（可 getattr 检查 .args）
  void (*raise)(pyl_vm*, const char* fmt, ...) PYL_API_NORETURN;  // 主动抛 RuntimeError
                                                  //（printf 风格；调用点须可放弃）

  // —— 生命周期（规则 b：跨"会跑脚本的 api 调用"持值时的显式临时根）——
  int  (*pin)(pyl_vm*, pyl_value);    // → 句柄
  void (*unpin)(pyl_vm*, int handle);

  // ---- v2 表尾追加（2026-11-23 ctypes 轮；ABI 冻结承诺下的唯一演进方式）----
  void (*raise_value)(pyl_vm*, pyl_value exc) PYL_API_NORETURN;  // 抛既有异常对象
                                                  //（脚本层自定义异常类实例——如
                                                  // ctypes.ArgumentError；ExcKind 查表
                                                  // 之外的正式通道。noreturn 同 api->raise：
                                                  // 调用点须可放弃，不得持有需清理的 C 资源）
  pyl_value (*new_int_u64)(pyl_vm*, uint64_t);    // u64 全正域：≤INT64_MAX 同 new_int，
                                                  // 超域升 bigint（c_uint64/c_size_t 返回
                                                  // 值通道）
  uint64_t (*as_int_u64)(pyl_vm*, pyl_value, int* ok);  // int48/bool/Int64 直取；
                                                  // BigInt 在 [0, 2^64) 正域精确取值
                                                  //（负值/超域 ok=0）——new_int_u64 的
                                                  // 对偶读通道（u64 字段回写场景）
};

#ifdef __cplusplus
}  // extern "C"
#endif
