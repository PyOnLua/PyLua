// pylua_ext.h — PyOnLua 二进制扩展库（.pil 插件）公共 C ABI
// 这是插件作者唯一需要包含的头：纯 C99 自含（仅 <stdint.h>/<stddef.h>），不依赖 pyl.h / 不链接宿主符号
// ============================================================================
#pragma once
#include <stdint.h>
#include <stddef.h>

// ---- ABI 版本（v4：仅表尾追加 per-VM 插件私有状态槽，旧槽零变更） ----
#define PYL_ABI_VERSION 4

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

// 插件函数形状（api 表每调用首参传入——无插件全局态要求；user 为 new_function时登记的指针，原样回传做自识别载荷；入口调用时 user 恒 NULL）
typedef struct pyl_ApiV1 pyl_ApiV1;
typedef pyl_value (*pyl_cfun_t)(const pyl_ApiV1* api, pyl_vm* vm,
                                uint32_t args_base, int nargs, pyl_kw* kw,
                                void* user);

// ---- 插件对象钩子表（进程级静态常量；宿主经 new_object 挂到 T_PLUGIN 对象上） ----
// 契约：self 禁持 pyl_value（无 mark 钩子——GC 看不见其中脚本值引用，挂了即悬挂；需关联脚本值由脚本侧持有，或存 int id 走插件自有注册表）
typedef struct pyl_obj_hooks {
  uint32_t struct_size;   // 前向兼容探测：恒填 sizeof(pyl_obj_hooks)
  const char* type_name;  // 显示名（repr / 错误消息；可 NULL → "plugin"）
  // 属性读取分发（脚本 obj.xxx）：返回值即属性；*err=1 → 宿主抛 AttributeError
  pyl_value (*getattr)(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                       const char* name, int* err);
  // 属性写入分发（脚本 obj.x = v）：NULL = 只读类型（写即 AttributeError）
  int (*setattr)(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                 const char* name, pyl_value v);
  void (*free)(void* self);  // GC 回收钩子（可 NULL = 无需清理）
} pyl_obj_hooks;

// 受保护原生调用：fn 在 pyl_pcall_native 的 setjmp 落点内运行；任何 longjmp（OOM/脚本异常）
// 都不会穿透插件/外部 C 栈帧，而是回到本调用并返回非 0、*err 为异常值。插件据此清理后
// 可用 raise_value 重新抛出，或在 C 回调边界吞掉（ctypes 语义）。
typedef int (*pyl_pcall_native_fn)(pyl_vm*, void* ud);

// ---- API 表（v1 = 30；v2 表尾追加 3 = 33；v3 追加 1 = 34；v4 追加 2 = 36。布局冻结，只能尾加） ----
struct pyl_ApiV1 {
  int abi_version;  // 恒 = PYL_ABI_VERSION

  // —— 实参（仅在当前调用内有效，在协程栈上自动保活） ——
  pyl_value (*arg)(pyl_vm*, int i);          // 第 i 个位置实参（0 起）；越界 PYL_UNDEF
  int       (*nargs)(pyl_vm*);               // 位置实参数
  pyl_value (*kwarg)(pyl_vm*, const char*);  // 关键字实参按名取；缺省 PYL_UNDEF

  // —— 类型与判定 ——
  int (*type)(pyl_vm*, pyl_value);               // PYL_T_*；O(1) 永不抛错
  int (*truth)(pyl_vm*, pyl_value, int* err);    // Python 真值（__bool__ 保护式）

  // —— 构造 ——
  pyl_value (*new_int)(pyl_vm*, int64_t);        // 超 int48 域自动升 bigint
  pyl_value (*new_float)(double);
  pyl_value (*new_str)(pyl_vm*, const char*, size_t);   // UTF-8 字节（拷贝）
  pyl_value (*new_bytes)(pyl_vm*, const void*, size_t);
  pyl_value (*new_list)(pyl_vm*);
  pyl_value (*new_dict)(pyl_vm*);
  pyl_value (*new_module)(pyl_vm*, const char*);        // 建 Module（设 __name__）；不注册 sys.modules
  pyl_value (*new_function)(pyl_vm*, pyl_cfun_t, void* user);  // 包成脚本可调用
  pyl_value (*new_object)(pyl_vm*, const pyl_obj_hooks*, void* self);  // T_PLUGIN 对象

  // —— 写侧（成功返回 0；类型违约抛错） ——
  int (*list_push)(pyl_vm*, pyl_value, pyl_value);       // list 尾插
  int (*dict_set)(pyl_vm*, pyl_value, pyl_value, pyl_value);
  int (*module_set)(pyl_vm*, pyl_value, const char*, pyl_value);  // 模块导出
  int (*setattr)(pyl_vm*, pyl_value, const char*, pyl_value, int* err);  // obj.x=v
  int (*setitem)(pyl_vm*, pyl_value, pyl_value, pyl_value, int* err);   // obj[k]=v

  // —— 读侧（指针有效期至下次 api 调用） ——
  const char* (*str_data)(pyl_vm*, pyl_value, size_t* n);  // 非 NUL 结尾；n=字节数
  const void* (*bytes_data)(pyl_vm*, pyl_value, size_t* n); // 兼容收 bytearray（只读）
  int64_t (*as_int)(pyl_vm*, pyl_value, int* ok);   // int48/bool/Int64；bigint 超域 ok=0
  double  (*as_float)(pyl_vm*, pyl_value, int* ok); // int/float 互转；bigint ok=0
  int64_t (*len)(pyl_vm*, pyl_value, int* err);     // 脚本语义 len（str=字符数）
  pyl_value (*getitem)(pyl_vm*, pyl_value, pyl_value, int* err);  // obj[k] 通用下标读
  pyl_value (*getattr)(pyl_vm*, pyl_value, const char*, int* err); // 属性/方法读取

  // —— 调用与抛错 ——
  pyl_value (*pcall)(pyl_vm*, pyl_value fn, const pyl_value* args, int n, int* err);
  void (*raise)(pyl_vm*, const char* fmt, ...) PYL_API_NORETURN;  // 主动抛 RuntimeError（noreturn）

  // —— 生命周期（跨重入调用持值时的临时根） ——
  int  (*pin)(pyl_vm*, pyl_value);    // → 句柄
  void (*unpin)(pyl_vm*, int handle);

  // ---- v2 表尾追加 ----
  void (*raise_value)(pyl_vm*, pyl_value exc) PYL_API_NORETURN;
  pyl_value (*new_int_u64)(pyl_vm*, uint64_t);    // u64 全正域：≤INT64_MAX 同 new_int
  uint64_t (*as_int_u64)(pyl_vm*, pyl_value, int* ok);  // int48/bool/Int64 直取

  // ---- v3 表尾追加 ----
  int (*pcall_native)(pyl_vm*, pyl_pcall_native_fn fn, void* ud, pyl_value* err);

  // ---- v4 表尾追加：per-VM 插件私有状态 ----
  // key 为插件自选的稳定地址（如静态变量地址）。set 命中同一 key 时先调用旧 free_fn 再替换。
  // free_fn 在 VM 的 GC 对象全部释放后调用（vm_destroy），不得触碰 pyl_value / 任何 VM api。
  void* (*vm_state_get)(pyl_vm*, const void* key);
  int   (*vm_state_set)(pyl_vm*, const void* key, void* state, void (*free_fn)(void*));
};

#ifdef __cplusplus
}  // extern "C"
#endif
