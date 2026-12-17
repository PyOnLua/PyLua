// runtime.cpp — VM 生命周期与核心内置函数（print/len/type/...）、方法表注册、__create_class__（C3 MRO）。

#include "../pyl.h"
#include "../nat_args.h"
#include "cachestore_mod.h"
#include <vector>
#include <string>
#include <algorithm>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#define _open open
#define _fdopen(fd, m) fdopen(fd, m)
#define _O_CREAT O_CREAT
#define _O_EXCL O_EXCL
#define _O_RDWR O_RDWR
#define _O_WRONLY O_WRONLY
#define _O_BINARY 0
#define _O_TEXT 0
#define _S_IREAD S_IRUSR
#define _S_IWRITE S_IWUSR
#endif

namespace pyl {

// native 便捷访问宏：索引式读栈参数（防扩容搬移）
#define NARGC(n, lo) do { \
  if (nargs < (lo)) { \
    const char* fn_ = __func__; \
    if (!strncmp(fn_, "n_", 2)) fn_ += 2; \
    else if (!strncmp(fn_, "__th_", 5)) fn_ += 5; \
    pyl_error(vm, EXC_TYPE, "%s() takes at least %d argument%s (%d given)", fn_, (lo), (lo) == 1 ? "" : "s", nargs); \
  } \
} while (0)

// PYLUA_ALLOC_FAIL_NTH 故障注入
static void* default_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
  (void)osize;
  if (nsize == 0) { free(ptr); return nullptr; }  // 释放不消耗计数
  VM* vm = (VM*)ud;
  if (vm->gc.alloc_fail_hard == 1) return nullptr;  // 持续失败期：释放照常、分配恒 NULL
  if (vm->gc.alloc_fail_nth > 0 && --vm->gc.alloc_fail_nth == 0) {
    if (vm->gc.alloc_fail_hard == 2)  // HARD 已武装：命中即转入持续失败（计数归零停用）
      vm->gc.alloc_fail_hard = 1;
    else
      vm->gc.alloc_fail_nth = -1;  // 一次性触发后关闭（重试可成功→测 OOM 自愈路径）
    return nullptr;
  }
  return realloc(ptr, nsize);
}

// ---------------- 基础类型对象 ----
// mro 数组为 Type 块内联分配（GC 遍历只读 [0,nmro)）——容量多留 1 槽给object 根类尾接（vm_create 内统一追加；不重分配）

// 基类子类表登记：b 持 cls 的弱引用——弱引用不保活（__subclasses__ 不复活死类），建类钩子全部成功后才调用（半成品废类不进表）。
static void register_subclass(VM& vm, Type* b, Type* cls) {
  if (!b->subclasses_wrefs) {
    b->subclasses_wrefs = pyl_new_list(vm);
    gc_barrier(vm, (GCObject*)b, v_ptrv(b->subclasses_wrefs));
  }
  WeakRef* w = (WeakRef*)gc_alloc(vm, T_WEAKREF, sizeof(WeakRef));
  w->referent = v_ptrv(cls);
  w->callback = VAL_NONE;
  list_push(vm, b->subclasses_wrefs, v_ptrv(w));
}

static Type* new_prim_type(VM& vm, const char* name, PrimKind kind) {
  Type* t = (Type*)gc_alloc(vm, T_TYPE, sizeof(Type) + 2 * sizeof(Type*));
  // 先清字段：gc_alloc 不清零且对象已链入 objects——半建对象被回收扫到时不读垃圾字段（trav 判空化为第二道防线）
  type_attr_cache_init(t);
  t->name = nullptr;
  t->dict = nullptr;
  t->nmro = 0;
  t->meta = nullptr;
  t->bases = nullptr;
  t->nbases = 0;
  t->qualname = nullptr;
  t->subclasses_wrefs = nullptr;
  t->name = pyl_str_c(vm, name);
  t->dict = pyl_new_dict(vm);
  gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));  // 年轻非搬 Type → young dict：精确记忆集必需
  t->prim_kind = (uint8_t)kind;
  t->tp_flags = 0;
  t->vm_flags = 0;
  t->mro_stamp = 0;
  t->mro_epoch = 0;
  t->hook_epoch = 0;
  t->payload_kind = 0xFF;
  t->mro = (Type**)((char*)t + sizeof(Type));
  t->mro[0] = t;
  t->nmro = 1;
  return t;
}

static Type* new_prim_type_with_base(VM& vm, const char* name, PrimKind kind, Type* base) {
  Type* t = (Type*)gc_alloc(vm, T_TYPE, sizeof(Type) + 3 * sizeof(Type*));
  // 先清字段：现仅 vm_create（freeze 窗）调用，防御未来调用点（new_prim_type 同型；trav 判空化的构造点对偶）
  type_attr_cache_init(t);
  t->name = nullptr;
  t->dict = nullptr;
  t->nmro = 0;
  t->meta = nullptr;
  t->bases = nullptr;
  t->nbases = 0;
  t->qualname = nullptr;
  t->subclasses_wrefs = nullptr;
  t->name = pyl_str_c(vm, name);
  t->dict = pyl_new_dict(vm);
  gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));  // 年轻非搬 Type → young dict：精确记忆集必需
  t->prim_kind = (uint8_t)kind;
  t->tp_flags = 0;
  t->vm_flags = 0;
  t->mro_stamp = 0;
  t->mro_epoch = 0;
  t->hook_epoch = 0;
  t->payload_kind = 0xFF;
  t->mro = (Type**)((char*)t + sizeof(Type));
  t->mro[0] = t;
  t->mro[1] = base;
  t->nmro = 2;
  register_subclass(vm, base, t);  // freeze 窗内分配（无回收）
  return t;
}

// ---------------- ABI v5：插件类型工厂 ----------------
// 每个 (VM, hooks) 懒建一个 Type 并缓存于 per-VM 链（GC 根）。身份语义：
//   type(obj) is type(other_same_hooks_obj)；class Sub(PluginType) 可建；
//   Sub() 产生普通 T_INSTANCE（payload_kind=0xFF，不代理原生句柄）；
//   直接实例化 PluginType() 由 prim_type_call PK_PLUGIN 报 TypeError。
Type* pyl_plugin_type(VM& vm, const pyl_obj_hooks* hooks) {
  for (PluginTypeNode* n = vm.plugin_types; n; n = n->next)
    if (n->hooks == hooks) return n->type;
  const char* tn = (hooks && hooks->type_name && *hooks->type_name) ? hooks->type_name : "plugin";
  const char* dot = nullptr;
  for (const char* p = tn; *p; p++)
    if (*p == '.') dot = p;
  const char* clsname = tn;
  Str* modstr = nullptr;
  if (dot) {
    uint32_t mn = (uint32_t)(dot - tn);
    if (mn) modstr = pyl_str_new(vm, tn, mn, true);
    clsname = dot + 1;
  }
  if (!*clsname) clsname = "plugin";
  Type* t = (Type*)gc_alloc(vm, T_TYPE, sizeof(Type) + 3 * sizeof(Type*));
  // 先清字段（gc_alloc 不清零；已链入 objects——半建对象被扫到时不读垃圾）
  type_attr_cache_init(t);
  t->name = nullptr;
  t->dict = nullptr;
  t->mro = nullptr;
  t->nmro = 0;
  t->meta = nullptr;
  t->bases = nullptr;
  t->nbases = 0;
  t->qualname = nullptr;
  t->subclasses_wrefs = nullptr;
  t->name = pyl_str_c(vm, clsname);
  t->qualname = t->name;
  t->dict = pyl_new_dict(vm);
  gc_barrier(vm, (GCObject*)t, v_ptrv(t->name));  // GCS_SWEEP 期 T_TYPE 以 OLD 出生：name 可为幼年 Str
  gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));  // GCS_SWEEP 期 T_TYPE 以 OLD 出生：漏屏障则 OLD→幼年边不入记忆集
  t->prim_kind = (uint8_t)PK_PLUGIN;
  t->payload_kind = 0xFF;
  // 与 PK_PLUGIN 表位对齐，另置 BASETYPE/HEAPTYPE：允许 class Sub(PluginType) 与类属性写入
  t->tp_flags = 20738u | TFC_BASETYPE | TFC_HEAPTYPE;
  t->vm_flags = 0;
  t->mro_stamp = 0;
  t->mro_epoch = 0;
  t->hook_epoch = 0;
  t->mro = (Type**)((char*)t + sizeof(Type));
  t->mro[0] = t;
  t->nmro = 1;
  if (vm.object_type) {
    t->mro[1] = vm.object_type;
    t->nmro = 2;
  }
  // 直接基类数组（__bases__）内联在 mro 容量之后：object 存在时恒 (object,)
  t->bases = t->mro + 2;
  t->nbases = 0;
  if (vm.object_type) {
    t->bases[0] = vm.object_type;
    t->nbases = 1;
  }
  t->meta = vm.prim_types[PK_TYPE];
  dict_set_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__module__"),
               v_ptrv(modstr ? modstr : pyl_str_c(vm, "builtins")));
  dict_set_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__qualname__"), v_ptrv(t->name));
  // 缓存节点最后分配：此前若 OOM 长跳，Type 由 GC 回收、无裸内存泄漏
  PluginTypeNode* node = (PluginTypeNode*)malloc(sizeof(PluginTypeNode));
  if (!node) pyl_error(vm, EXC_MEMORY, "plugin type cache: out of memory");
  node->hooks = hooks;
  node->type = t;
  node->next = vm.plugin_types;
  vm.plugin_types = node;
  return t;
}

// vm_destroy：释放缓存节点。调用点在 gc_free_all 之后——Type 指针可能已失效，节点只 free 不解引用。
void pyl_plugin_types_destroy(VM& vm) {
  PluginTypeNode* n = vm.plugin_types;
  vm.plugin_types = nullptr;
  while (n) {
    PluginTypeNode* next = n->next;
    free(n);
    n = next;
  }
}

// ---------------- 内置函数 ----
static Value n_print(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  // sep/end 在 C 层经 sb.put/codec_encode 消费之前可能仅存 C 局部
  Str* sep = pyl_str_new(vm, " ", 1, true);
  Str* end = pyl_str_new(vm, "\n", 1, true);
  Root<Str> rsep(vm, sep);
  Root<Str> rend(vm, end);
  FILE* out = vm.out;
  File* outf = nullptr;
  Root<Value> poutf(vm, VAL_NONE);  // 跨 pyl_strvalue(__str__) 保活 outf
  // H-11：多次 kw 查询前钉住字典并在每次查询时从根槽重取（generic 键 __hash__/__eq__ 可重入搬迁）。
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  bool flush = false;
  if (KW()) {
    Value v;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "sep"), &v)) {
      if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        sep = (Str*)v_ptr(v);
        rsep.rebind(sep);
      } else if (!v_is_none(v)) {
        pyl_error(vm, EXC_TYPE, "sep must be None or a string, not %s", pyl_type_name(vm, v));
      }
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "end"), &v)) {
      if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        end = (Str*)v_ptr(v);
        rend.rebind(end);
      } else if (!v_is_none(v)) {
        pyl_error(vm, EXC_TYPE, "end must be None or a string, not %s", pyl_type_name(vm, v));
      }
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "file"), &v)) {
      if (v_is_ptr(v) && v_ptr(v)->tt == T_FILE) {
        outf = (File*)v_ptr(v);
        poutf.rebind(v);
        if (outf->closed || !(out = file_stream(vm, outf)))
          pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
        if (!outf->writable) pyl_error(vm, EXC_IO, "not writable");
      }
      else if (!v_is_none(v)) pyl_error(vm, EXC_TYPE, "file must be a file object");
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "flush"), &v)) flush = pyl_truthy(vm, v);
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "sep")) || str_eq(kn, pyl_str_c(vm, "end")) ||
            str_eq(kn, pyl_str_c(vm, "file")) || str_eq(kn, pyl_str_c(vm, "flush"))))
        pyl_error(vm, EXC_TYPE, "print() got an unexpected keyword argument '%s'", kn->data);
    }
  }
  auto put = [&](Str* s) {  // enc==null（含 sys 流）快路径与旧行为逐字节一致
    if (outf) {
      // 下面的 pyl_strvalue 会跑用户 __str__：其间文件可能被 close——缓存的 out 已被 fclose 释放，继续写就是 UAF。
      if (outf->closed || !(out = file_stream(vm, outf)))
        pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
    }
    if (outf && outf->enc) {
      Bytes* b = pyl_codec_encode(vm, s, outf->enc, outf->errs);
      fwrite(b->data, 1, b->len, out);
    } else {
      fwrite(s->data, 1, s->len, out);
    }
  };
  for (int i = 0; i < nargs; i++) {  // nogc: 每轮一个实参（个数为界），strvalue 产物随即写入缓冲
    if (i) put(sep);
    Str* s = pyl_strvalue(vm, ARG(i));
    put(s);
  }
  put(end);
  if (flush) fflush(out);
  return VAL_NONE;
}

static Value n_len(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  // 长度是 uint64（range 可到 2^64）：超过 i64 域升 bigint，不再强转成负数
  return pyl_len_val(vm, pyl_len(vm, ARG(0)));
}

// 元类判定（声明见 pyl.h）：MRO 里含 type 即是。type 自身除外——调用它走内建构造入口
bool type_is_meta(VM& vm, Type* t) {
  Type* tp = vm.prim_types[PK_TYPE];
  if (!tp || !t || t == tp) return false;
  for (uint32_t i = 0; i < t->nmro; i++)
    if (t->mro[i] == tp) return true;
  return false;
}

// 类作为基类时带来的内建布局：已带载荷的脚本类照搬；内建类型取其种类；其余 0xFF（布局冲突判定用）
static uint8_t type_layout_base(VM& vm, Type* t) {
  (void)vm;
  if (!t) return 0xFF;
  if (t->payload_kind != 0xFF) return t->payload_kind;
  return t->prim_kind != 0xFF ? t->prim_kind : 0xFF;
}

// 类作为基类时贡献的内建载荷种类：已带载荷的脚本类照搬
static uint8_t type_payload_base(VM& vm, Type* t) {
  if (!t) return 0xFF;
  if (t->payload_kind != 0xFF) return t->payload_kind;
  switch (t->prim_kind) {
    case PK_DICT: case PK_LIST: case PK_TUPLE:
      return t->prim_kind;
    case PK_SET:
      return t == vm.frozenset_type ? 0xFF : PK_SET;
    case PK_STR: case PK_BYTES: case PK_BYTEARRAY: case PK_INT: case PK_FLOAT:
      // 标量内建子类：实例 = T_INSTANCE + 载荷（base 值），与容器子类同路线
      return t->prim_kind;
    case PK_PROPERTY: case PK_CLASSMETHOD: case PK_STATICMETHOD:
      // 描述符三件套：子类实例载荷 Wrapper（真类型化轮——分派点经 pyl_is_descr_obj 归一）
      return t->prim_kind;
    default:
      return 0xFF;
  }
}

Value pyl_type_of(VM& vm, Value v) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
    Type* t = (Type*)v_ptr(v);
    return v_ptrv(t->meta ? t->meta : vm.prim_types[PK_TYPE]);  // 类的类型 = 它的元类
  }
  if (v_is_ptr(v) && v_ptr(v)->tt == T_SET && ((Set*)v_ptr(v))->frozen)
    return v_ptrv(vm.frozenset_type);
  if (v_is_ptr(v) && v_ptr(v)->tt == T_PLUGIN) {  // v5：插件对象 = 其 hooks 对应的类型
    PluginObj* po = (PluginObj*)v_ptr(v);
    if (po->type) return v_ptrv(po->type);
  }
  PrimKind k = pyl_prim_kind(vm, v);
  if (k == PK_NONE && v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE)
    return v_ptrv(((Instance*)v_ptr(v))->type);
  return v_ptrv(vm.prim_types[k]);
}
// type(name, bases, dict) 三参动态建类（CPython metaclass 通路）
static Value n_create_class(VM&, uint32_t, int, Handle<Dict>);
Value pyl_create_class_call(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {  // 可重入（__mro_entries__/__init_subclass__ 跑脚本）
  return n_create_class(vm, args_base, nargs, kw);
}
Value pyl_create_class_as(VM& vm, Value meta, uint32_t args_base, int nargs, Handle<Dict> kw);  // 定义在下方

static Value n_repr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  return v_ptrv(pyl_repr(vm, ARG(0)));
}
// "str" 不再注册 native

static bool is_subtype_of(VM& vm, Type* t, Type* base) {
  for (uint32_t i = 0; i < t->nmro; i++)
    if (t->mro[i] == base) return true;
  return false;
}

static bool isinstance_impl(VM& vm, Value obj, Value cls) {
  Type* t = nullptr;
  // 类对象：它是其元类的实例——按**元类的** MRO 判定（isinstance(C, M)、isinstance(C, type) 为真；与 issubclass 不对称：issubclass(C, M) 为假，那里沿 C 自己的 MRO）
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE) {
    Type* c = (Type*)v_ptr(obj);
    t = c->meta ? c->meta : vm.prim_types[PK_TYPE];
  }
  else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) t = ((Instance*)v_ptr(obj))->type;
  else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_PLUGIN && ((PluginObj*)v_ptr(obj))->type)
    t = ((PluginObj*)v_ptr(obj))->type;  // v5：插件对象按其 hooks 类型判定
  else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_SET && ((Set*)v_ptr(obj))->frozen)
    t = vm.frozenset_type;  // frozenset 不是 set 的实例（与 CPython 一致）
  else t = vm.prim_types[pyl_prim_kind(vm, obj)];
  if (!t) return false;
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) return is_subtype_of(vm, t, (Type*)v_ptr(cls));
  return false;
}

// 元类的 __instancecheck__ / __subclasscheck__（CPython 同型：钩子定义在"第二个实参的元类"上，以 (cls, x) 调用——cls 是被检查的类）。只在 isinstance/issubclass 内建入口触发；isinstance_impl 的内部调用者（except 匹配等）不走钩子——那里跑用户代码会破坏异常处理语义。返回 VAL_UNDEF = 元类未覆盖该钩子，调用方回落到默认判定。实参在调用帧的栈上（已是根）；钩子函数取自类字典、到手即作被调者压栈，其间无 GC 点
static Value meta_check_hook(VM& vm, Type* cls, const char* hook, Value x) {
  Type* meta = cls->meta ? cls->meta : vm.prim_types[PK_TYPE];
  if (meta == vm.prim_types[PK_TYPE]) return VAL_UNDEF;  // 最常见：元类就是 type，没有覆盖
  // 沿元类 MRO 取第一个定义。type 自己的默认实现是原生函数——命中脚本函数才算元类覆盖了钩子
  Value f = type_find_attr(vm, meta, pyl_str_c(vm, hook));
  if (!(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)) return VAL_UNDEF;
  Value hargs[2] = {v_ptrv(cls), x};
  Value r = pyl_call(vm, f, hargs, 2);
  // CPython：钩子返回 NotImplemented 不回落默认判定，而是报这个错（两个钩子都是）
  if (v_is_notimpl(vm, r))
    pyl_error(vm, EXC_TYPE, "NotImplemented should not be used in a boolean context");
  return r;
}

// 第二实参是否并集实例（types.UnionType 的实例——只能经 `|` 产生，存在即意味着 types 模块已加载；只查 sys.modules，不做导入副作用）
static bool is_union_value(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE)) return false;
  if (!vm.modules) return false;
  Value tmv;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "types"), &tmv) ||
      !(v_is_ptr(tmv) && v_ptr(tmv)->tt == T_MODULE) || !((Module*)v_ptr(tmv))->globals)
    return false;
  Value ut;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, ((Module*)v_ptr(tmv))->globals), pyl_str_c(vm, "UnionType"), &ut))
    return false;
  return v_is_ptr(ut) && v_ptr(ut) == (GCObject*)((Instance*)v_ptr(v))->type;
}

// isinstance/issubclass 统一递归判定（CPython type_isinstance_base / type_issubclass_base 同型）
static bool cls_check_rec(VM& vm, Value x, Value cls, bool sub_mode, int depth) {
  if (depth > 20)  // CPython 深层嵌套元组走 RecursionError；20 层远超真实用法
    pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded");
  Root<Value> lpx(RootLocalTag{}, vm, x);
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TUPLE) {
    Root<Value> pg(vm, cls);
    for (uint32_t i = 0; ; i++) {
      Tuple* tp = (Tuple*)v_ptr(pg.get());
      if (i >= tp->len) break;
      if (cls_check_rec(vm, x, tp->items[i], sub_mode, depth + 1))
        return true;
    }
    return false;
  }
  if (is_union_value(vm, cls)) {
    Root<Value> pg(vm, cls);
    Value av;
    if (pyl_trygetattr(vm, cls, pyl_str_c(vm, "__args__"), &av) && v_is_ptr(av) &&
        v_ptr(av)->tt == T_TUPLE) {
      Root<Value> pa(vm, av);
      for (uint32_t i = 0; ; i++) {
        Tuple* tp = (Tuple*)v_ptr(pa.get());
        if (i >= tp->len) break;
        if (cls_check_rec(vm, x, tp->items[i], sub_mode, depth + 1))
          return true;
      }
    }
    return false;
  }
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
    if (Value h = meta_check_hook(vm, (Type*)v_ptr(cls),
                                  sub_mode ? "__subclasscheck__" : "__instancecheck__", x);
        h != VAL_UNDEF)
      return pyl_truthy(vm, h);
    return sub_mode ? is_subtype_of(vm, (Type*)v_ptr(x), (Type*)v_ptr(cls))
                    : isinstance_impl(vm, x, cls);
  }
  // 非类实参：其类上的钩子（CPython 对非类第二参查 type(cls).__instancecheck__）
  Value f = type_find_attr(vm, (Type*)v_ptr(pyl_type_of(vm, cls)),
                           pyl_str_c(vm, sub_mode ? "__subclasscheck__" : "__instancecheck__"));
  if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
    Value hargs[2] = {cls, x};
    Value r = pyl_call(vm, f, hargs, 2);
    if (v_is_notimpl(vm, r))
      pyl_error(vm, EXC_TYPE, "NotImplemented should not be used in a boolean context");
    return pyl_truthy(vm, r);
  }
  pyl_error(vm, EXC_TYPE, sub_mode
      ? "issubclass() arg 2 must be a class, a tuple of classes, or a union"
      : "isinstance() arg 2 must be a type, a tuple of types, or a union");
}

// 内部调用者（except 匹配等）直接用 isinstance_impl，保持"第二参不是类 → false"的宽松语义
static Value n_isinstance(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  return cls_check_rec(vm, ARG(0), ARG(1), false, 0) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- await 支撑 ----
// __await_iter(v)：await 目标归一为可 send 的协程——coroutine → 自身
static Value n_await_iter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value v = ARG(0);
  if (v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE) return v;
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    Value aw = type_find_attr(vm, in->type, pyl_str_c(vm, "__await__"));
    if (aw != VAL_UNDEF) {
      Value args[1] = {v};
      Value r = pyl_call(vm, aw, args, 1);
      if (v_is_ptr(r) && v_ptr(r)->tt == T_COROUTINE) return r;
      pyl_error(vm, EXC_TYPE, "__await__() should return a coroutine");
    }
  }
  pyl_error(vm, EXC_TYPE, "object %s can't be awaited", pyl_type_name(vm, v));
}
// __co_alive(co)
static Value n_co_alive(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value v = ARG(0);
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "__co_alive expects a coroutine");
  return ((Coroutine*)v_ptr(v))->status != CO_DEAD ? VAL_TRUE : VAL_FALSE;
}

// ---------------- async socket 底座 natives ----
static Value aio_socket(VM& vm, uint32_t, int, Handle<Dict>) {
  return pyl_int(vm, pyl_aio_socket(vm));
}
static Value aio_listen(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t p;
  if (!v_as_int64(vm, vm.co->stack[ab], &p)) pyl_error(vm, EXC_TYPE, "port must be int");
  return pyl_int(vm, pyl_aio_listen(vm, (int)p));
}
static Value aio_port(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd)) pyl_error(vm, EXC_TYPE, "fd must be int");
  return pyl_int(vm, pyl_aio_local_port(vm, (int)fd));
}
static Value aio_connect(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  int64_t fd, port;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd) ||
      !v_as_int64(vm, vm.co->stack[ab + 2], &port))
    pyl_error(vm, EXC_TYPE, "connect expects (fd, str, port)");
  Str* host = pyl_strvalue(vm, vm.co->stack[ab + 1]);
  int tok = pyl_aio_connect(vm, (int)fd, host->data, (int)port);
  if (tok < 0) pyl_error(vm, EXC_IO, "cannot start connect");
  return pyl_int(vm, tok);
}
static Value aio_recv(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t fd, n;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd) ||
      !v_as_int64(vm, vm.co->stack[ab + 1], &n) || n < 1 || n > 64 * 1024 * 1024)
    pyl_error(vm, EXC_TYPE, "recv expects (fd, size 1..64M)");
  int tok = pyl_aio_recv(vm, (int)fd, (int)n);
  if (tok < 0) pyl_error(vm, EXC_IO, "cannot start recv");
  return pyl_int(vm, tok);
}
static Value aio_send(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd))
    pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
  Value dv = vm.co->stack[ab + 1];
  if (v_is_ptr(dv) && v_ptr(dv)->tt == T_STR) {  // str → UTF-8 字节原样（历史行为）
    Str* d = (Str*)v_ptr(dv);
    int tok = pyl_aio_send(vm, (int)fd, d->data, d->len);
    if (tok < 0) pyl_error(vm, EXC_IO, "cannot start send");
    return pyl_int(vm, tok);
  }
  if (v_is_byteslike(dv)) {
    int tok = pyl_aio_send(vm, (int)fd, (const char*)v_bl_data(dv), v_bl_len(dv));
    if (tok < 0) pyl_error(vm, EXC_IO, "cannot start send");
    return pyl_int(vm, tok);
  }
  {  // memoryview 轮：视图同收（C 连续限定；released ValueError）
    const uint8_t* p = nullptr;  // R12
    uint32_t n;
    if (pyl_buffer_view(vm, dv, &p, &n)) {
      int tok = pyl_aio_send(vm, (int)fd, (const char*)p, n);
      if (tok < 0) pyl_error(vm, EXC_IO, "cannot start send");
      return pyl_int(vm, tok);
    }
  }
  pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
}
static Value aio_accept(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd))
    pyl_error(vm, EXC_TYPE, "accept expects fd");
  int tok = pyl_aio_accept(vm, (int)fd);
  if (tok < 0) pyl_error(vm, EXC_IO, "cannot start accept");
  return pyl_int(vm, tok);
}
static Value aio_close(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd))
    pyl_error(vm, EXC_TYPE, "close expects fd");
  pyl_aio_close(vm, (int)fd);
  return VAL_NONE;
}
static Value aio_pending(VM& vm, uint32_t, int, Handle<Dict>) {
  return pyl_int(vm, (int64_t)pyl_aio_pending(vm));
}
static Value aio_poll_take(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t t;
  if (!v_as_int64(vm, vm.co->stack[ab], &t)) pyl_error(vm, EXC_TYPE, "timeout must be int");
  Root<List> out(vm, pyl_new_list(vm));  // 先跑就绪回调（可重入 GC），容器须挂根
  pyl_aio_poll_take(vm, (int)t, ::pyl::root_arg<List>(vm, out));
  return v_ptrv(out);
}
// ---- v6：asyncio 事件桥内建（脚本侧 add_reader/add_writer 与循环空转点使用） ----
static Value aio_watch_bi(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 4);
  int64_t fd, mask, tok, flags;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd) ||
      !v_as_int64(vm, vm.co->stack[ab + 1], &mask) ||
      !v_as_int64(vm, vm.co->stack[ab + 2], &tok) ||
      !v_as_int64(vm, vm.co->stack[ab + 3], &flags))
    pyl_error(vm, EXC_TYPE, "__aio_watch expects (fd, mask, token, flags)");
  return pyl_int(vm, pyl_aio_watch(vm, nullptr, (int)fd, (uint32_t)mask, tok, (uint32_t)flags));
}
static Value aio_unwatch_bi(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  int64_t fd, mask, tok;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd) ||
      !v_as_int64(vm, vm.co->stack[ab + 1], &mask) ||
      !v_as_int64(vm, vm.co->stack[ab + 2], &tok))
    pyl_error(vm, EXC_TYPE, "__aio_unwatch expects (fd, mask, token)");
  return pyl_int(vm, pyl_aio_unwatch(vm, nullptr, (int)fd, (uint32_t)mask, tok));
}
static Value aio_drain_posts_bi(VM& vm, uint32_t, int, Handle<Dict>) {
  return pyl_int(vm, pyl_aio_drain_posts(vm));
}
static Value aio_set_running_bi(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  vm.aio_loop_running = pyl_truthy(vm, vm.co->stack[ab]) ? 1 : 0;
  return VAL_NONE;
}

// ---------------- 同步 socket natives ----
static Value sock_connect(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t port;
  if (!v_as_int64(vm, vm.co->stack[ab + 1], &port))
    pyl_error(vm, EXC_TYPE, "connect expects (str, port)");
  Str* host = pyl_strvalue(vm, vm.co->stack[ab]);
  int fd = pyl_net_connect(host->data, (int)port);
  if (fd < 0) pyl_error(vm, EXC_IO, "cannot connect to %s:%d", host->data, (int)port);
  return pyl_int(vm, fd);
}
static Value sock_send(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd))
    pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
  Value dv = vm.co->stack[ab + 1];
  const char* p = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t len;
  if (v_is_ptr(dv) && v_ptr(dv)->tt == T_STR) {
    p = ((Str*)v_ptr(dv))->data;
    len = ((Str*)v_ptr(dv))->len;
  } else if (v_is_byteslike(dv)) {
    p = (const char*)v_bl_data(dv);
    len = v_bl_len(dv);
  } else {  // memoryview 轮：视图同收（C 连续限定；released ValueError）
    const uint8_t* bp = nullptr;  // R12
    uint32_t bn;
    if (!pyl_buffer_view(vm, dv, &bp, &bn))
      pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
    p = (const char*)bp;
    len = bn;
  }
  int n = pyl_net_send((int)fd, p, len);
  if (n < 0) pyl_error(vm, EXC_IO, "send failed");
  return pyl_int(vm, n);
}
static Value sock_recv(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t fd, n;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd) ||
      !v_as_int64(vm, vm.co->stack[ab + 1], &n) || n < 1 || n > 64 * 1024 * 1024)
    pyl_error(vm, EXC_TYPE, "recv expects (fd, size 1..64M)");
  std::vector<char> buf((size_t)n);
  int r = pyl_net_recv((int)fd, buf.data(), (int)n);
  if (r < 0) pyl_error(vm, EXC_IO, "recv failed");
  return v_ptrv(pyl_new_bytes(vm, buf.data(), (uint32_t)(r > 0 ? r : 0)));
}
static Value sock_close(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd))
    pyl_error(vm, EXC_TYPE, "close expects fd");
  pyl_net_close((int)fd);
  return VAL_NONE;
}
static Value sock_listen(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t port;
  if (!v_as_int64(vm, vm.co->stack[ab + 1], &port) || port < 0 || port > 65535)
    pyl_error(vm, EXC_TYPE, "listen expects (host, port 0..65535)");
  Str* host = pyl_strvalue(vm, vm.co->stack[ab]);
  int actual = 0;
  int fd = pyl_net_listen(host->data, (int)port, &actual);
  if (fd < 0) pyl_error(vm, EXC_IO, "cannot listen on %s:%d", host->data, (int)port);
  Value items[2] = {pyl_int(vm, fd), pyl_int(vm, actual)};
  return v_ptrv(pyl_new_tuple(vm, items, 2));
}
static Value sock_accept(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t fd;
  if (!v_as_int64(vm, vm.co->stack[ab], &fd))
    pyl_error(vm, EXC_TYPE, "accept expects fd");
  int cfd = pyl_net_accept((int)fd);
  if (cfd < 0) pyl_error(vm, EXC_IO, "accept failed");
  return pyl_int(vm, cfd);
}

static Value n_issubclass(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  Value a = ARG(0), b = ARG(1);
  // 第一个实参必须是类（CPython 文案）；第二实参的元组/并集/嵌套/非类钩子统一走 cls_check_rec
  if (!(v_is_ptr(a) && v_ptr(a)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "issubclass() arg 1 must be a class");
  return cls_check_rec(vm, a, b, true, 0) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- match/case 支撑 natives ----
// 序列模式：list/tuple 且 nmin ≤ len ≤ (nmax<0 ? ∞ : nmax) → 原序列 | None
static Value mn_match_seq(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  Value v = ARG(0);
  // list / tuple 子类实例（带内建载荷）：按载荷匹配（命中后返回的是载荷——后续的取值 / 星号 / rest 都在载荷上）
  v = pyl_payload(vm, v, 0xFF);
  if (!v_is_ptr(v)) return VAL_NONE;
  uint8_t tt = v_ptr(v)->tt;
  if (tt != T_LIST && tt != T_TUPLE) return VAL_NONE;  // 序列模式仅匹配 list/tuple（str 不参与）
  uint64_t len = tt == T_LIST ? ((List*)v_ptr(v))->size : ((Tuple*)v_ptr(v))->len;
  int64_t nmin, nmax;
  if (!v_as_int64(vm, ARG(1), &nmin) || !v_as_int64(vm, ARG(2), &nmax))
    pyl_error(vm, EXC_TYPE, "__match_seq expects ints");
  if ((int64_t)len < nmin) return VAL_NONE;
  if (nmax >= 0 && (int64_t)len > nmax) return VAL_NONE;
  return v;
}
// 映射模式：dict → 原 dict | None（键存在性由 codegen 逐键 IN 检查 → 部分匹配）
static Value mn_match_map(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value v = pyl_payload(vm, ARG(0), PK_DICT);  // dict 子类实例：按载荷
  return (v_is_ptr(v) && v_ptr(v)->tt == T_DICT) ? v : VAL_NONE;
}
// 类模式属性取值：命中 → 值
static Value mn_match_attr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__match_attr expects (obj, str)");
  Value out;
  if (pyl_trygetattr(vm, ARG(0), (Str*)v_ptr(ARG(1)), &out)) return out;
  return v_ptrv(pyl_str_c(vm, "@__match_missing__"));
}
// 映射 **rest：d 去除排除键后的子 dict
static Value mn_match_rest(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  Value dv = pyl_payload(vm, ARG(0), PK_DICT);  // dict 子类实例：按载荷（实例留在实参槽上保活）
  if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT) ||
      !(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "__match_rest expects (dict, list)");
  Value exv = ARG(1);
  Root<Value> lpd(RootLocalTag{}, vm, dv);   // 源 dict/排除表跨 pyl_eq 重入：每轮从更新后的局部重取
  Root<Value> lpe(RootLocalTag{}, vm, exv);
  Root<Dict> out(vm, pyl_new_dict(vm));  // 构造窗：pyl_eq 实例键重入
  for (uint32_t i = 0; i < ((Dict*)v_ptr(dv))->esize; i++) {  // nogc: 逐元素比较，只取布尔结果
    Dict* d = (Dict*)v_ptr(dv);
    if (d->entries[i].k == VAL_UNDEF) continue;
    Value k = d->entries[i].k, v = d->entries[i].v;
    Root<Value> pk(RootLocalTag{}, vm, k);
    Root<Value> pv(RootLocalTag{}, vm, v);
    bool skip = false;
    for (uint32_t j = 0; j < ((List*)v_ptr(exv))->size; j++) {  // nogc: 逐元素比较，只取布尔结果
      List* ex = (List*)v_ptr(exv);
      if (pyl_eq(vm, k, ex->items[j])) { skip = true; break; }
    }
    if (!skip) dict_set(vm, ::pyl::root_arg(vm, out), k, v);
  }
  return v_ptrv(out);
}
// 位置类模式：__match_args__[i]
static Value mn_match_posattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 4 || !(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TUPLE))
    pyl_error(vm, EXC_TYPE, "__match_posattr expects (cls, tuple, int, int)");
  Type* t = v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE ? (Type*)v_ptr(ARG(0)) : nullptr;
  Tuple* ma = (Tuple*)v_ptr(ARG(1));
  int64_t i, npos;
  if (!v_as_int64(vm, ARG(2), &i) || !v_as_int64(vm, ARG(3), &npos))
    pyl_error(vm, EXC_TYPE, "index must be int");
  if (i < 0 || (uint64_t)i >= ma->len)
    pyl_error(vm, EXC_TYPE, "%s() accepts %u positional sub-pattern%s (%lld given)",
              t && t->name ? t->name->data : "class", ma->len, ma->len == 1 ? "" : "s",
              (long long)npos);
  return ma->items[i];
}
// 序列星号中段：seq[before : len-after] → list
static Value mn_match_star(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  Value v = pyl_payload(vm, ARG(0), 0xFF);  // list / tuple 子类实例：按载荷
  if (!v_is_ptr(v) || (v_ptr(v)->tt != T_LIST && v_ptr(v)->tt != T_TUPLE))
    pyl_error(vm, EXC_TYPE, "__match_star expects sequence");
  uint64_t len = v_ptr(v)->tt == T_LIST ? ((List*)v_ptr(v))->size : ((Tuple*)v_ptr(v))->len;
  int64_t before, after;
  if (!v_as_int64(vm, ARG(1), &before) || !v_as_int64(vm, ARG(2), &after))
    pyl_error(vm, EXC_TYPE, "__match_star expects ints");
  if (before < 0) before = 0;
  if (after < 0) after = 0;
  if (before > (int64_t)len) before = (int64_t)len;
  int64_t hi = after >= (int64_t)len ? 0 : (int64_t)len - after;
  if (hi < before) hi = before;
  List* out = pyl_new_list(vm);
  for (int64_t i = before; i < hi; i++) {
    Value e = v_ptr(v)->tt == T_LIST ? ((List*)v_ptr(v))->items[i]
                                     : ((Tuple*)v_ptr(v))->items[i];
    list_push(vm, out, e);
  }
  return v_ptrv(out);
}

static Value n_getattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string");
  Str* name = (Str*)v_ptr(ARG(1));
  if (nargs >= 3) {  // getattr(obj, name, default)：缺失返回 default（CPython 三参形式）
    Value out;
    if (pyl_trygetattr(vm, ARG(0), name, &out)) return out;
    return ARG(2);
  }
  return pyl_getattr(vm, ARG(0), name);
}
static Value n_setattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string");
  pyl_setattr(vm, ARG(0), (Str*)v_ptr(ARG(1)), ARG(2));
  return VAL_NONE;
}
static Value n_hasattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string");
  Value out;
  return pyl_trygetattr(vm, ARG(0), (Str*)v_ptr(ARG(1)), &out) ? VAL_TRUE : VAL_FALSE;
}
static Value n_delattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string");
  // del X.__annotations__（函数/模块）：删缓存并重置 __annotate__ = None（PEP 649）
  Value obj = ARG(0);
  if (str_eq((Str*)v_ptr(ARG(1)), pyl_str_c(vm, "__annotations__")) && v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_FUNCTION) {
      Function* fn = (Function*)o;
      if (fn->slots) {
        dict_del_str(vm, ::pyl::root_arg(vm, fn->slots), (Str*)v_ptr(ARG(1)));
        dict_set_str(vm, ::pyl::root_arg(vm, fn->slots), pyl_str_c(vm, "__annotate__"), VAL_NONE);
      }
      return VAL_NONE;
    }
    if (o->tt == T_MODULE) {
      Module* m = (Module*)o;
      if (!m->globals || !dict_del_str(vm, ::pyl::root_arg(vm, m->globals), (Str*)v_ptr(ARG(1))))
        pyl_error(vm, EXC_ATTRIBUTE, "__annotations__");
      dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), VAL_NONE);
      return VAL_NONE;
    }
  }
  // 实例（__delattr__ 分派 / 通用删）/ 类（问元类）/ 函数 / 模块 / 其余报错——全在兜底入口
  pyl_delattr(vm, obj, (Str*)v_ptr(ARG(1)));
  return VAL_NONE;
}

// object.__getattribute__(obj, name)：默认属性查找（含数据/非数据描述符），
// 不回落 __getattr__——CPython slot wrapper 同型；显式调用语义锚点。
static Value n_object_getattribute(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs == 0)
    pyl_error(vm, EXC_TYPE, "descriptor '__getattribute__' of 'object' object needs an argument");
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "__getattribute__ expected 1 argument, got %d",
              nargs >= 2 ? nargs - 1 : 0);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'",
              pyl_type_name(vm, ARG(1)));
  return pyl_getattr_default(vm, ARG(0), (Str*)v_ptr(ARG(1)));
}

// object.__getstate__：copy 协议默认状态（CPython 3.11+ 同型：有 __dict__ 返回该字典，
// 无状态返回 None）。shape 快速模式按布局生成等值字典，不改变实例存储。
// 注：__slots__ 完整语义未落地前只返回字典/None；slots 元组随《框架元编程兼容计划》3.3/3.9。
static Value n_object_getstate(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 1)
    pyl_error(vm, EXC_TYPE, "object.__getstate__() takes exactly one argument (%d given)", nargs);
  Value self = ARG(0);
  if (!v_is_ptr(self) || v_ptr(self)->tt != T_INSTANCE) return VAL_NONE;
  Instance* in = (Instance*)v_ptr(self);
  if (in->attrs) return v_ptrv(in->attrs);
  if (!in->shape) return VAL_NONE;
  constexpr uint32_t MAXS = 32;  // 与 shape.cpp 的 SHAPE_MAX_SLOTS 对齐
  Str* keys[MAXS] = {};
  uint32_t slots[MAXS] = {};
  uint32_t n = 0;
  for (Shape* s = in->shape; s && s->key && n < MAXS; s = s->parent) {
    keys[n] = s->key;
    slots[n] = s->slot;
    n++;
  }
  Root<Dict> d(vm, pyl_new_dict(vm));
  for (uint32_t i = n; i > 0; i--) {
    Value sv = ARG(0);  // 每次分配后按栈槽重取实例
    Instance* cur = (Instance*)v_ptr(sv);
    Value v = (cur->slots && slots[i - 1] < inst_cap(cur)) ? cur->slots[slots[i - 1]]
                                                           : VAL_UNDEF;
    if (v != VAL_UNDEF) dict_set_str(vm, ::pyl::root_arg(vm, d.get()), keys[i - 1], v);
  }
  return v_ptrv(d.get());
}

// object.__setattr__(obj, name, value) / object.__delattr__(obj, name)：通用（generic）属性写/删
// ——CPython slot wrapper 同型。实例落通用路径（绕过自定义钩子——钩子里 super().__setattr__
// / object.__setattr__(self, ...) 惯用法的落点）；函数/模块等带属性字典的对象与内建 setattr
// 同路；dictless 类型按 CPython 文案报 AttributeError；类对象拒用（类走 type.__setattr__）。
static Value n_object_setattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs == 0)
    pyl_error(vm, EXC_TYPE, "descriptor '__setattr__' of 'object' object needs an argument");
  if (nargs != 3)
    pyl_error(vm, EXC_TYPE, "__setattr__ expected 2 arguments, got %d", nargs >= 2 ? nargs - 1 : 0);
  Value obj = ARG(0);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE)
    pyl_error(vm, EXC_TYPE, "can't apply this __setattr__ to type object");
  Str* name = (Str*)v_ptr(ARG(1));
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
    pyl_inst_setattr_generic(vm, obj, name, ARG(2));
    return VAL_NONE;
  }
  if (v_is_ptr(obj))
    switch (v_ptr(obj)->tt) {  // 带属性字典面（CPython 有 __dict__ 的对象）
      case T_FUNCTION: case T_MODULE: case T_DECCTX: case T_PLUGIN:
        pyl_setattr(vm, obj, name, ARG(2));
        return VAL_NONE;
      default: break;
    }
  pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s' and no __dict__ for setting new attributes",
            pyl_type_name(vm, obj), name->data);
}
static Value n_object_delattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs == 0)
    pyl_error(vm, EXC_TYPE, "descriptor '__delattr__' of 'object' object needs an argument");
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "expected 1 argument, got %d", nargs >= 2 ? nargs - 1 : 0);
  Value obj = ARG(0);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE)
    pyl_error(vm, EXC_TYPE, "can't apply this __delattr__ to type object");
  Str* name = (Str*)v_ptr(ARG(1));
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
    // 直落通用删——不得经 pyl_delattr（那会再次分派 __delattr__ 钩子，钩子内
    // object.__delattr__(self, ...) 惯用法即无限递归）
    pyl_inst_delattr_generic(vm, obj, name);
    return VAL_NONE;
  }
  if (v_is_ptr(obj))
    switch (v_ptr(obj)->tt) {  // 函数 / 模块：无实例钩子概念，兜底入口即通用删
      case T_FUNCTION: case T_MODULE:
        pyl_delattr(vm, obj, name);
        return VAL_NONE;
      default: break;
    }
  pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s' and no __dict__ for setting new attributes",
            pyl_type_name(vm, obj), name->data);
}

static Value n_abs(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (v_is_decimal(ARG(0))) return dec_abs(vm, ARG(0));
  if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(ARG(0));
    Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__abs__"));
    if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
      Value self = ARG(0);
      // NotImplemented 原样返回（CPython 3.12 一元运算无对侧回落、也不报错；3.14 起才 TypeError）
      return pyl_call(vm, f, &self, 1);
    }
  }
  if (v_is_double(ARG(0))) return v_dblv(fabs(v_dbl(ARG(0))));
  if (v_is_bigint(ARG(0))) {
    BigInt* b = (BigInt*)v_ptr(ARG(0));
    if (!b->neg) return ARG(0);
    return big_arith(vm, OP_MUL, b, bi_from_i64(vm, -1));
  }
  int64_t i;
  if (v_as_int64(vm, ARG(0), &i)) {
    if (i == INT64_MIN) {
      BigInt* b = bi_from_i64(vm, INT64_MIN);
      b->neg = 0;  // from_i64 随源置负 → 取绝对值清符号
      return bi_canonical(vm, b);
    }
    return pyl_int(vm, i < 0 ? -i : i);
  }
  pyl_error(vm, EXC_TYPE, "bad operand type for abs(): '%s'", pyl_type_name(vm, ARG(0)));
}

static Value n_chr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  int64_t i;
  if (!v_as_int64(vm, ARG(0), &i) || i < 0 || i > 0x10FFFF)
    pyl_error(vm, EXC_VALUE, "chr() arg not in range(0x110000)");
  char buf[5];
  uint32_t n = pyl_utf8_enc(buf, (uint32_t)i);
  return v_ptrv(pyl_str_new(vm, buf, n, false));
}

static Value n_ord(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "ord() expected a character");
  Str* s = (Str*)v_ptr(ARG(0));
  const char* p = s->data, * e = s->data + s->len;
  uint32_t adv = 1;
  unsigned char c = (unsigned char)*p;
  uint32_t cp;
  if (c < 0x80) cp = c;
  else {
    uint32_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
    if (p + need > e) pyl_error(vm, EXC_VALUE, "ord() invalid character");
    cp = c & (0xFF >> (need + 1));
    for (uint32_t i = 1; i < need; i++) cp = (cp << 6) | ((unsigned char)p[i] & 0x3F);
    adv = need;
  }
  if (s->len == 0 || p + adv != e)
    pyl_error(vm, EXC_TYPE, "ord() expected a character, but string of length %d found", (int)s->len);
  return pyl_int(vm, cp);
}

static Value n_divmod(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  // 分离求值：第一次 pyl_arith 的产物可能是自定义 __floordiv__ 新建对象，第二次 __mod__
  // 重入用户代码触发 GC 时它没有任何根——先算商并钉住，再算余数。
  Value q = pyl_arith(vm, OP_IDIV, ARG(0), ARG(1));
  Root<Value> pq(vm, q);
  Value m = pyl_arith(vm, OP_MOD, ARG(0), ARG(1));
  Value r[2] = {pq.get(), m};  // __mod__ 里的 GC 可能搬迁已算好的商
  return v_ptrv(pyl_new_tuple(vm, r, 2));
}

static const double ROUND_P10[23] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
                                     1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

// 无符号十进制整数串原地舍入到 10^m 的倍数（舍入到偶）：截断位与其后各位同"恰半"比——过半进位、恰半看前位奇偶。
static void round_dec_intstr(std::string& b, int64_t m) {
  int64_t n = (int64_t)b.size();
  if (m >= n) { b.assign("0"); return; }
  size_t cut = (size_t)(n - m);
  int c = b[cut] > '5' ? 1 : (b[cut] < '5' ? -1 : 0);
  for (size_t i = cut + 1; c == 0 && i < b.size(); i++)
    if (b[i] != '0') c = 1;
  b.resize(cut);
  if (c > 0 || (c == 0 && ((b[cut - 1] - '0') & 1))) {  // 进位
    size_t i = cut;
    while (i > 0 && b[i - 1] == '9') { b[i - 1] = '0'; i--; }
    if (i > 0) b[i - 1]++;
    else b.insert(b.begin(), '1');
  }
  b.append((size_t)m, '0');
}

// float 按十进制位舍入到偶。
static double round_float(double x, int nd) {
  if (!std::isfinite(x)) return x;
  double a = fabs(x);
  int t;
  double f = frexp(a, &t);  // a = f·2^t，f ∈ [0.5, 1)
  if (nd >= 0) {
    if (nd <= 22 && (double)t + nd * 3.321928094887362 < 54.0) {  // a·10^nd < 2^54
      unsigned __int128 M = (unsigned __int128)(f * 9007199254740992.0);
      unsigned __int128 p5 = 1;
      for (int i = 0; i < nd; i++) p5 *= 5;
      unsigned __int128 N = M * p5;  // < 2^105
      unsigned __int128 q;
      int sh = t - 53 + nd;
      if (sh >= 0) {
        q = N << sh;  // = a·10^nd < 2^54：整数值，无舍入、无溢出
      } else {
        int k = -sh;
        if (k > 105) {
          q = 0;  // N/2^k < 1/2（N < 2^105）：不足半
        } else {
          q = N >> k;
          unsigned __int128 r = N & (((unsigned __int128)1 << k) - 1);
          unsigned __int128 half = (unsigned __int128)1 << (k - 1);
          if (r > half || (r == half && (q & 1))) q++;
        }
      }
      if (q < (unsigned __int128)9007199254740992.0) return copysign((double)q / ROUND_P10[nd], x);
    }
    if (nd > 1074) return x;  // double 的精确十进制展开至多 1074 位小数
    char buf[1408];           // 309 整数位 + 小数点 + 1074 + 余量
    snprintf(buf, sizeof buf, "%.*f", nd, a);
    double dv = 0.0;
    str_to_double_l10n(buf, &dv);  // locale 无关（宿主 setlocale 后 %f 与 strtod 的小数点同 locale）
    return copysign(dv, x);
  }
  int m = -nd;
  if (m > 308) return copysign(0.0, x);
  if (m <= 22 && (double)t - m * 3.321928094887362 < 54.0) {  // a/10^m < 2^54
    unsigned __int128 M = (unsigned __int128)(f * 9007199254740992.0);
    unsigned __int128 p5 = 1;
    for (int i = 0; i < m; i++) p5 *= 5;
    unsigned __int128 N, D, q;
    int sh = t - 53 - m;  // a/10^m = M·2^sh/5^m
    if (sh >= 0) {
      N = M << sh;  // sh < 74：无溢出
      D = p5;
    } else {
      N = M;
      int k = -sh;
      if (k > 75) {
        N = 0; D = 1;  // 分母 ≥ 5^m·2^75 > 2·M：商 0、余不足半
      } else {
        D = p5 << k;  // < 2^52·2^75
      }
    }
    q = N / D;
    unsigned __int128 r = N % D;
    if (2 * r > D || (2 * r == D && (q & 1))) q++;
    if (q < (unsigned __int128)9007199254740992.0) return copysign((double)q * ROUND_P10[m], x);
  } else if (a < 9007199254740992.0 && m > 22) {
    return copysign(0.0, x);  // 2^53/10^23 < 1e-14
  }
  // 慢域（到这里的 |x| ≥ 2^53：整数值——"%.0f" 展开精确）
  char buf[384];
  snprintf(buf, sizeof buf, "%.0f", a);
  std::string digits(buf);
  round_dec_intstr(digits, m);
  double dv = 0.0;
  str_to_double_l10n(digits.c_str(), &dv);  // 纯整数串，locale 无关替换后同样正确
  return copysign(dv, x);
}

// L17：ndigits 支持任意 BigInt（超 int64 饱和并记 overflow，供 Decimal 路径报 OverflowError）
static bool round_ndigits_i64(VM& vm, Value ndv, int64_t* out, bool* overflow) {
  *overflow = false;
  if (v_as_int64(vm, ndv, out)) return true;
  if (!v_is_bigint(ndv)) return false;
  BigInt* b = (BigInt*)v_ptr(ndv);
  if (b->len == 0) { *out = 0; return true; }
  Str* s = bi_to_str(vm, b);
  bool neg = s->len && s->data[0] == '-';
  uint32_t off = neg ? 1u : 0u;
  uint32_t digits = s->len - off;
  if (digits > 19) {
    *out = neg ? INT64_MIN : INT64_MAX;
    *overflow = true;
    return true;
  }
  uint64_t mag = 0;
  for (uint32_t i = 0; i < digits; i++) mag = mag * 10 + (uint64_t)(s->data[off + i] - '0');
  if (neg) {
    if (mag > 9223372036854775808ull) {
      *out = INT64_MIN;
      *overflow = true;
    } else {
      *out = (mag == 9223372036854775808ull) ? INT64_MIN : -(int64_t)mag;
    }
  } else {
    if (mag > (uint64_t)INT64_MAX) {
      *out = INT64_MAX;
      *overflow = true;
    } else {
      *out = (int64_t)mag;
    }
  }
  return true;
}
static Value n_round(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NARGC(nargs, 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value x = ARG(0);
  Value ndv = nargs >= 2 ? ARG(1) : VAL_NONE;
  // kw 查询（generic kw 的 __hash__/__eq__）可重入搬迁：局部参数由 Root<Value> 自动更新（H24）。
  Root<Value> lpx(RootLocalTag{}, vm, x), lpnd(RootLocalTag{}, vm, ndv);
  if (KW()) {
    Value ndkw = VAL_UNDEF;
    Root<Value> lpndkw(RootLocalTag{}, vm, ndkw);
    Str* ndkey = pyl_str_c(vm, "ndigits");
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), ndkey, &ndkw)) {
      if (nargs >= 2) pyl_error(vm, EXC_TYPE, "round() got multiple values for argument 'ndigits'");
      ndv = ndkw;
    }
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      if (!str_eq((Str*)v_ptr(kk), pyl_str_c(vm, "ndigits")))
        pyl_error(vm, EXC_TYPE, "round() got an unexpected keyword argument '%s'",
                  ((Str*)v_ptr(kk))->data);
    }
    x = ARG(0);  // kw 查询可重入搬迁：按栈槽重取
  }
  bool has_nd = ndv != VAL_NONE;
  // L17：__round__ 必须先于 ndigits 类型校验分派，且 ndigits 原样传给钩子
  if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
    Value f = type_find_attr(vm, ((Instance*)v_ptr(x))->type, pyl_str_c(vm, "__round__"));
    if (f != VAL_UNDEF) {
      Value args[2] = {x, ndv};
      return pyl_call(vm, f, args, has_nd ? 2 : 1);
    }
  }
  int64_t nd = 0;
  bool nd_overflow = false;
  if (has_nd && !round_ndigits_i64(vm, ndv, &nd, &nd_overflow))
    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, ndv));
  if (v_is_decimal(x)) {
    if (has_nd && nd_overflow)
      pyl_error(vm, EXC_OVERFLOW, "Python int too large to convert to C ssize_t");
    return dec_round_builtin(vm, x, nd, has_nd);
  }
  if (v_is_double(x)) {
    double d = v_dbl(x);
    if (!has_nd) {
      if (d != d) pyl_error(vm, EXC_VALUE, "cannot convert float NaN to integer");
      double a = fabs(d);
      if (a == HUGE_VAL) pyl_error(vm, EXC_OVERFLOW, "cannot convert float infinity to integer");
      if (a < 0.5) return pyl_int(vm, 0);  // 含 -0.5 < x < 0：得 int 0（CPython 同）
      if (a >= 9007199254740992.0) {       // 2^53 起：无小数部分，按整数原值返回
        if (a < 9223372036854775808.0) return pyl_int(vm, (int64_t)d);
        char buf[400];  // double 最大 ~309 位十进制 + 符号/终止符（旧 32 字节截断 1e50）
        snprintf(buf, sizeof buf, "%.0f", d);  // 整数值：展开精确
        bool ok = false;
        return bi_canonical(vm, bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok));
      }
      double fl = floor(a);
      double frac = a - fl;  // 精确（Sterbenz）
      int64_t q = (int64_t)fl;
      if (frac > 0.5 || (frac == 0.5 && (q & 1))) q++;
      return pyl_int(vm, d < 0 ? -q : q);
    }
    int ndi = nd > 100000 ? 100000 : (nd < -100000 ? -100000 : (int)nd);  // 钳位后转 int（防溢出）
    return v_dblv(round_float(d, ndi));
  }
  if (v_is_bigint(x)) {
    if (!has_nd || nd >= 0) return x;
    // 舍入到 10^|nd| 的倍数：十进制串逐位舍入到偶，再按 int(串) 重建（canonical 回 i64）
    Str* s = bi_to_str(vm, (BigInt*)v_ptr(x));
    uint32_t off = (s->len && s->data[0] == '-') ? 1u : 0u;
    std::string digits(s->data + off, s->len - off);
    round_dec_intstr(digits, nd < -1000000000 ? 1000000000 : -nd);
    if (digits == "0") return pyl_int(vm, 0);
    if (off) digits.insert(digits.begin(), '-');
    bool ok = false;
    return bi_canonical(vm, bi_from_dec(vm, digits.c_str(), (uint32_t)digits.size(), &ok));
  }
  int64_t i;
  if (v_as_int64(vm, x, &i)) {
    if (!has_nd || nd >= 0) return pyl_int(vm, i);
    if (nd <= -19) return pyl_int(vm, 0);  // |i| < 2^63 < 10^19
    int64_t p = 1;
    for (int k = 0; k < -nd; k++) p *= 10;
    uint64_t a = i < 0 ? -(uint64_t)i : (uint64_t)i;
    uint64_t q = a / (uint64_t)p, r = a % (uint64_t)p;
    if (2 * r > (uint64_t)p || (2 * r == (uint64_t)p && (q & 1))) q++;
    uint64_t mag = q * (uint64_t)p;  // q*p ≤ a+p < 2^64（p ≤ 1e18）——恒不溢出
    if (i >= 0) {
      if (mag <= (uint64_t)INT64_MAX) return pyl_int(vm, (int64_t)mag);
    } else {
      if (mag <= 9223372036854775808ull)  // 2^63：负域多一个可用值
        return pyl_int(vm, mag == 9223372036854775808ull ? INT64_MIN : -(int64_t)mag);
    }
    char buf[32];
    int bn = snprintf(buf, sizeof buf, i < 0 ? "-%llu" : "%llu", (unsigned long long)mag);
    bool bok = false;
    return bi_canonical(vm, bi_from_dec(vm, buf, (uint32_t)bn, &bok));
  }
  pyl_error(vm, EXC_TYPE, "round() argument must be a number");
}

// ---- A2 六内建：map/filter（急切列表口径，与 zip/enumerate 一致）、pow（三参模幂）、hex/oct/bin（i64 与 bigint 统一经 bi_to_base_str）

struct ScratchMem {
  alignas(8) char inline_buf[1024];
  StrBuf sb;
  bool heap = false;
  VM* vm_ = nullptr;
  void* get(VM& vm, size_t bytes) {
    vm_ = &vm;
    if (bytes <= sizeof(inline_buf)) return inline_buf;
    sb.init();
    heap = true;
    sb.need(vm, (uint32_t)bytes);
    return sb.p;
  }
  void release(VM& vm) {
    if (!heap) return;
    sb.free_buf(vm);
    heap = false;
  }
  // 正常出口/异常展开统一由析构释放缓冲（free_buf 幂等）。
  ~ScratchMem() { if (vm_) release(*vm_); }
};
// 个数上限：暂存数组以 uint32 计容量，封顶 2^24 个（单个数组 ≤ 128MB）
constexpr int SCRATCH_MAX_N = 1 << 24;

static Value nat_make(VM& vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel,
                      int32_t n, const Value* its, int64_t aux = 0);  // 定义在 n_iter 前

static Value n_map(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2)
    pyl_error(vm, EXC_TYPE, "map() must have at least two arguments.");
  int nits = nargs - 1;
  if (nits > SCRATCH_MAX_N) pyl_error(vm, EXC_TYPE, "map() too many iterables");
  ScratchMem isc;
  // 迭代器数组 + 对应根槽并存：后位 __iter__ 可能搬迁已建迭代器（T_ITER 可搬），
  // 裸 Value 数组不会被 GC 写回，必须在 nat_make 前按根槽重取。
  const size_t nit = (size_t)nits;
  void* mem = isc.get(vm, nit * sizeof(Value) + nit * sizeof(uint32_t));
  Value* iters = (Value*)mem;
  uint32_t* slots = (uint32_t*)((char*)mem + nit * sizeof(Value));
  RootScope s(vm);  // 迭代器（变长）由作用域回收；构造 NatIter 前最后一个分配是 gc_alloc
  // 逐个入作用域：getiter 可跑用户 __iter__——后位迭代器创建窗会收走前位 fresh 迭代器
  for (int i = 0; i < nits; i++) {
    iters[i] = pyl_getiter(vm, ARG(i + 1));
    slots[i] = s.slot(iters[i]).idx;
  }
  for (int i = 0; i < nits; i++) iters[i] = s.get(RootScope::Slot{slots[i]});  // 重取搬迁后地址
  Value r = nat_make(vm, 1, 0, ARG(0), VAL_NONE, nits, iters);
  isc.release(vm);
  return r;
}

static Value n_filter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "filter expected 2 arguments, got %d", nargs);
  RootScope s(vm);
  Value it = pyl_getiter(vm, ARG(1));
  s.pin(it);  // getiter 可跑用户 __iter__——建 NatIter 前先挂根
  // pred 在 getiter 之后重取（同 n_sum）：__iter__ 可搬迁 ARG(0) 的旧拷贝。
  return nat_make(vm, 2, 0, ARG(0), VAL_NONE, 1, &it);
}

static Value n_pow(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  if (nargs < 3) return pyl_arith(vm, OP_POW, ARG(0), ARG(1));
  // 三参模幂 pow(x, y, mod)：CPython 语义（y ≥ 0；结果符号随 mod，Python % 约定）
  int64_t xi, yi, mi;
  bool all_i64 =
      v_as_int64(vm, ARG(0), &xi) && v_as_int64(vm, ARG(1), &yi) && v_as_int64(vm, ARG(2), &mi);
  if (all_i64 && xi >= 0) {
    if (mi == 0) pyl_error(vm, EXC_VALUE, "pow() 3rd argument cannot be 0");
    if (yi < 0)
      pyl_error(vm, EXC_VALUE, "pow() 2nd argument cannot be negative when 3rd argument specified");
    uint64_t m = mi < 0 ? (uint64_t)(-(mi + 1)) + 1 : (uint64_t)mi;  // |mi| 防溢出取法
    uint64_t b = (uint64_t)xi % m;
    uint64_t r = 1 % m;  // m==1 → 0
    while (yi > 0) {
      if (yi & 1) r = (uint64_t)((unsigned __int128)r * b % m);
      b = (uint64_t)((unsigned __int128)b * b % m);
      yi >>= 1;
    }
    if (mi < 0 && r != 0) return pyl_int(vm, (int64_t)r + mi);  // 结果落
    return pyl_int(vm, (int64_t)r);
  }
  // bigint 路径：平方-取模循环（x/mod 任意大；指数须可落非负 i64）。负底数的小整数也走这里
  if (!v_is_bigint(ARG(0)) && !v_is_bigint(ARG(2)) && !(all_i64 && xi < 0))
    pyl_error(vm, EXC_TYPE, "pow() arguments must be integers");
  int64_t yb;
  if (!v_as_int64(vm, ARG(1), &yb) || yb < 0)
    pyl_error(vm, EXC_VALUE, "pow() 2nd argument must be a non-negative int (bigint exponent unsupported)");
  BigInt* mod = bi_of_value(vm, ARG(2));  // 借用指针（ARG 栈上生根）
  if (mod->len == 0) pyl_error(vm, EXC_VALUE, "pow() 3rd argument cannot be 0");  // len==0 即零值
  BigInt* r = bi_from_i64(vm, 1);
  BigInt* bv = bi_of_value(vm, ARG(0));
  // 循环体内只有 big_arith/bi_of_value（不重入）——没有 GC 点，中间值无需 pin
  while (yb > 0) {  // nogc: 纯 BigInt 算术无重入 GC 点
    if (yb & 1) {
      BigInt* prod = bi_of_value(vm, big_arith(vm, OP_MUL, r, bv));
      r = bi_of_value(vm, big_arith(vm, OP_MOD, prod, mod));
    }
    if (yb > 1) {
      BigInt* sq = bi_of_value(vm, big_arith(vm, OP_MUL, bv, bv));
      bv = bi_of_value(vm, big_arith(vm, OP_MOD, sq, mod));
    }
    yb >>= 1;
  }
  // 出口统一取模并规范化：指数为 0 时循环不执行
  BigInt* res = bi_of_value(vm, big_arith(vm, OP_MOD, r, mod));
  return bi_canonical(vm, res);
}

// hex/oct/bin：数字串经 bi_to_base_str（含负号），前插 0x/0o/0b（CPython 同形）
static Str* base_prefixed(VM& vm, Str* digits, const char* pfx) {
  bool neg = digits->len > 0 && digits->data[0] == '-';
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // 异常长跳自动反注册并释放缓冲（M14）
  if (neg) sb.putc1(vm, '-');
  sb.put(vm, pfx, 2);
  sb.put(vm, digits->data + (neg ? 1 : 0), digits->len - (neg ? 1 : 0));
  return sb.finish(vm, false);
}
static Value n_base_conv(VM& vm, Value v, int base, const char* pfx) {
  int64_t i;
  if (!v_is_bigint(v) && !v_as_int64(vm, v, &i)) {  // __index__ 钩子（CPython 同：hex/bin/oct 收 __index__）
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
      Instance* in = (Instance*)v_ptr(v);
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_INDEX));
      if (f != VAL_UNDEF) {
        Value self = v;
        v = pyl_call(vm, f, &self, 1);
      }
    }
    if (!v_is_bigint(v) && !v_as_int64(vm, v, &i))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, v));
  }
  return v_ptrv(base_prefixed(vm, bi_to_base_str(vm, bi_of_value(vm, v), base), pfx));
}
static Value n_hex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  return n_base_conv(vm, ARG(0), 16, "0x");
}
static Value n_oct(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  return n_base_conv(vm, ARG(0), 8, "0o");
}
static Value n_bin(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  return n_base_conv(vm, ARG(0), 2, "0b");
}

static Value n_hash(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  return pyl_int(vm, (int64_t)pyl_hash(vm, ARG(0)));
}
static Value n_id(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (v_is_ptr(ARG(0))) return pyl_int(vm, (int64_t)gc_obj_uid(vm, v_ptr(ARG(0))));  // 惰性稳定身份号（跨搬迁不变）
  return pyl_int(vm, (int64_t)ARG(0));
}
static Value n_format(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (nargs > 2)
    pyl_error(vm, EXC_TYPE, "format() takes at most 2 arguments (%d given)", nargs);
  Str* spec = nullptr;
  if (nargs >= 2) {
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "format() argument 2 must be str, not %s",
                pyl_type_name(vm, ARG(1)));
    spec = (Str*)v_ptr(ARG(1));
  } else {
    spec = pyl_str_new(vm, "", 0, false);
  }
  return v_ptrv(format_value(vm, ARG(0), spec));
}
// slice 不再注册 native：类型对象暴露到 builtins，构造移 prim_type_call PK_SLICE（range/type 同病理同修）

// ---------------- 惰性原生迭代器 ----
// map/filter/zip/iter(callable, sentinel) 共用 T_NATITER 载体（结构注见 pyl.h）。
static Value nat_make(VM& vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel,
                      int32_t n, const Value* its, int64_t aux) {
  size_t total = sizeof(NatIter) + sizeof(Value) * (size_t)(n > 0 ? n : 0);
  NatIter* it = (NatIter*)gc_alloc(vm, T_NATITER, total);
  // 半建窗防御（pyl_new_coroutine_tmp 同范式）：gc_alloc 不清零且对象已上 GC 链，字段写全之前若被 trav 扫到，n/its 是垃圾会越界。
  memset((char*)it + sizeof(GCObject), 0, total - sizeof(GCObject));
  it->kind = kind;
  it->strict = strict;
  it->fn = fn;
  it->sentinel = sentinel;
  it->aux = aux;
  it->n = n;
  Value* p = ni_its(it);
  for (int32_t i = 0; i < n; i++) p[i] = its[i];
  // NatIter 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：fn/sentinel/its 可为幼年引用（审计-11 C2）
  if (!gc_is_young_object(vm, (GCObject*)it)) {
    gc_barrier(vm, (GCObject*)it, it->fn);
    gc_barrier(vm, (GCObject*)it, it->sentinel);
    for (int32_t i = 0; i < n; i++) gc_barrier(vm, (GCObject*)it, p[i]);
  }
  return v_ptrv(it);
}

// 单步推进。self 由调用方（pyl_iternext）Root<Value> 钉住
bool natiter_next(VM& vm, Value self, Value* out) {
  // 搬迁：self 本体可搬。it/its 是 C++ 裸指针，pyl_iternext/pyl_pcall/pyl_truthy/pyl_eq
  // 都是 GC 点——每轮回根槽重取（its 是变长内联数组，偏移随对象地址走，必须 ni_its(活体)）。
  RootScope s(vm);
  auto pit = s.slot(self);
  auto IT = [&]() -> NatIter* { return (NatIter*)v_ptr(s.get(pit)); };
  auto ITS = [&]() -> Value* { return ni_its(IT()); };
  switch (IT()->kind) {
    case 1: {  // map
      int32_t n = IT()->n;  // 构造后不变
      if (n == 1) {
        Value a;
        if (!pyl_iternext(vm, ITS()[0], &a)) return false;
        s.pin(a);
        Value r;
        int rc = pyl_pcall(vm, IT()->fn, &a, 1, &r);
        if (rc) {
          if (exc_is(vm, r, EXC_STOPITER)) return false;  // 函数抛 StopIteration = 耗尽
          pyl_throw(vm, r);
        }
        *out = r;
        return true;
      }
      ScratchMem sc;
      Value* args = (Value*)sc.get(vm, (size_t)n * sizeof(Value));
      uint32_t rbase = s.co->roots_n;  // s.keep 的顺序即 args 下标
      for (int32_t i = 0; i < n; i++) {  // nogc: 取出值逐个 s.keep 挂根（RootScope s 本函数级回收）
        if (!pyl_iternext(vm, ITS()[i], &args[i])) { sc.release(vm); return false; }
        s.pin(args[i]);  // 先保活再拉下一个（拉取可跑用户 __next__）
      }
      for (int32_t i = 0; i < n; i++) args[i] = s.co->roots[rbase + (uint32_t)i];  // 后续拉取可能搬迁前面的值
      Value r;
      int rc = pyl_pcall(vm, IT()->fn, args, (uint32_t)n, &r);
      sc.release(vm);
      if (rc) {
        if (exc_is(vm, r, EXC_STOPITER)) return false;
        pyl_throw(vm, r);
      }
      *out = r;
      return true;
    }
    case 2: {  // filter
      auto sa = s.slot(VAL_NONE);
      auto sr = s.slot(VAL_NONE);
      while (true) {
        Value a;
        if (!pyl_iternext(vm, ITS()[0], &a)) return false;
        s.set(sa, a);
        Value fn = IT()->fn;  // 拉取是 GC 点：重取
        bool keep;
        if (fn == VAL_NONE) {
          keep = pyl_truthy(vm, s.get(sa));  // None = 完整真值过滤（CPython 同）
        } else {
          Value av = s.get(sa);
          Value r;
          int rc = pyl_pcall(vm, fn, &av, 1, &r);
          if (rc) {
            if (exc_is(vm, r, EXC_STOPITER)) return false;
            pyl_throw(vm, r);
          }
          s.set(sr, r);
          keep = pyl_truthy(vm, s.get(sr));
        }
        if (keep) { *out = s.get(sa); return true; }
      }
    }
    case 3: {  // zip
      int32_t n = IT()->n;  // 构造后不变
      if (n == 0) return false;  // zip：零源恒空迭代器（CPython 同）
      ScratchMem sc;
      Value* args = (Value*)sc.get(vm, (size_t)n * sizeof(Value));
      uint32_t rbase = s.co->roots_n;  // s.keep 的顺序即 args 下标
      int32_t failed = -1;
      for (int32_t i = 0; i < n; i++) {  // nogc: 取出值逐个 s.keep 挂根（RootScope s 本函数级回收）
        if (!pyl_iternext(vm, ITS()[i], &args[i])) { failed = i; break; }
        s.pin(args[i]);
      }
      if (failed < 0)  // 后续拉取可能搬迁前面的值：建元组前从根槽刷新
        for (int32_t i = 0; i < n; i++) args[i] = s.co->roots[rbase + (uint32_t)i];
      if (failed >= 0) {
        sc.release(vm);
        bool strict = IT()->strict != 0;  // 重取（上面的拉取是 GC 点）
        if (!strict) return false;
        if (failed > 0) {  // 短侧：CPython 立即报错、不扫其余（3.12 bltinmodule.c 同型）
          if (failed == 1)
            pyl_error(vm, EXC_VALUE, "zip() argument %d is shorter than argument %d", failed + 1, failed);
          pyl_error(vm, EXC_VALUE, "zip() argument %d is shorter than arguments 1-%d", failed + 1, failed);
        }
        for (int32_t j = 1; j < n; j++) {  // 长侧：按序扫，首个仍产出者即报
          Value extra;
          // nogc: extra 只判"是否仍有产出"即弃（布尔用途，产出值不入任何容器）
          if (pyl_iternext(vm, ITS()[j], &extra)) {
            if (j == 1)
              pyl_error(vm, EXC_VALUE, "zip() argument %d is longer than argument %d", j + 1, j);
            pyl_error(vm, EXC_VALUE, "zip() argument %d is longer than arguments 1-%d", j + 1, j);
          }
        }
        return false;  // 其余全耗尽 → 正常结束（CPython 同）
      }
      *out = v_ptrv(pyl_new_tuple(vm, args, (uint32_t)n));
      sc.release(vm);
      return true;
    }
    case 5: {
      Value a;
      if (!pyl_iternext(vm, ITS()[0], &a)) return false;
      s.pin(a);
      int64_t idx = IT()->aux;  // 拉取是 GC 点：重取计数
      if (idx == INT64_MAX)  // CPython：序号越过 int64 报错
        pyl_error(vm, EXC_OVERFLOW, "enumerate counter overflow");
      IT()->aux = idx + 1;
      Value kv[2] = {pyl_int(vm, idx), a};
      s.pin(kv[0]);  // pyl_int 超 int48 会分配——建 tuple 前挂根
      *out = v_ptrv(pyl_new_tuple(vm, kv, 2));
      return true;
    }
    case 6: {
      int64_t idx = IT()->aux;
      if (idx < 0) return false;
      IT()->aux = idx - 1;
      Value seq = ITS()[0];
      GCObject* o = v_ptr(seq);
      // 每次取都按当前长度校验（CPython list_reverseiterator 同）
      switch (o->tt) {
        case T_LIST: { List* L = (List*)o; if (idx >= (int64_t)L->size) return false; *out = L->items[idx]; return true; }
        case T_TUPLE: { Tuple* T = (Tuple*)o; if (idx >= (int64_t)T->len) return false; *out = T->items[idx]; return true; }
        case T_BYTES: { Bytes* B = (Bytes*)o; if (idx >= (int64_t)B->len) return false; *out = v_int48(B->data[idx]); return true; }
        case T_BYTEARRAY: { ByteArray* A = (ByteArray*)o; if (idx >= (int64_t)A->size) return false; *out = v_int48(A->data[idx]); return true; }
        case T_RANGE: { Range* R = (Range*)o; *out = pyl_int(vm, (int64_t)((__int128)R->start + (__int128)R->step * idx)); return true; }
        default: return false;  // 构造时只放行上述类型（见 n_reversed）
      }
    }
    case 7: {  // reversed(range) 惰性（元素数 > int64）：aux=当前值，strict=done
      if (IT()->strict) return false;
      Range* R = (Range*)v_ptr(ITS()[0]);
      int64_t cur = IT()->aux;
      __int128 nxt = (__int128)cur - (__int128)R->step;
      if (R->step > 0 ? nxt < (__int128)R->start : nxt > (__int128)R->start)
        IT()->strict = 1;
      else
        IT()->aux = (int64_t)nxt;
      *out = pyl_int(vm, cur);
      return true;
    }
    default: {  // callable iterator：fn == sentinel 即停（== 走 pyl_eq 全语义）
      Value d0 = VAL_NONE;
      Value r;
      int rc = pyl_pcall(vm, IT()->fn, &d0, 0, &r);
      if (rc) {
        if (exc_is(vm, r, EXC_STOPITER)) return false;
        pyl_throw(vm, r);
      }
      auto sr = s.slot(r);  // pyl_eq 可跑 __eq__：r 也要按槽重取
      if (pyl_eq(vm, s.get(sr), IT()->sentinel)) return false;
      *out = s.get(sr);
      return true;
    }
  }
}

static Value n_callable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>);

static Value n_iter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs == 1) return pyl_getiter(vm, ARG(0));
  if (nargs == 2) {
    if (n_callable(vm, args_base, 1, Handle<Dict>()) != VAL_TRUE)
      pyl_error(vm, EXC_TYPE, "iter(object, sentinel): object must be callable");
    return nat_make(vm, 4, 0, ARG(0), ARG(1), 0, nullptr);
  }
  pyl_error(vm, EXC_TYPE, "iter expected at most 2 arguments, got %d", nargs);
}

static Value n_next(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value out;
  if (pyl_iternext(vm, ARG(0), &out)) return out;
  if (nargs >= 2) return ARG(1);  // next(it, default)
  pyl_throw(vm, pyl_make_exc(vm, EXC_STOPITER, ""));
}
PyResumeKind pyl_resume_native_kind(NativeFn fn) {
  if (!fn) return PY_RESUME_NONE;
  if (fn == &n_next) return PY_RESUME_NEXT;
  if (fn == pyl_gen_send_fn()) return PY_RESUME_SEND;
  if (fn == pyl_gen_throw_fn()) return PY_RESUME_THROW;
  if (fn == pyl_gen_close_fn()) return PY_RESUME_CLOSE;
  return PY_RESUME_NONE;
}

static Value n_callable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value v = ARG(0);
  if (!v_is_ptr(v)) return VAL_FALSE;
  switch (v_ptr(v)->tt) {
    case T_NATIVE: case T_FUNCTION: case T_BOUND: case T_TYPE: case T_WRAPPER: case T_LRU:
      // property 对象不可调用（precall 同判）；classmethod 对象不可自调（CPython 同——须经属性
      // 访问绑定）；staticmethod 可调（3.10+）
      if (v_ptr(v)->tt == T_WRAPPER &&
          ((Wrapper*)v_ptr(v))->kind != W_STATICMETHOD)
        return VAL_FALSE;
      return VAL_TRUE;
    case T_INSTANCE: {
      Instance* in = (Instance*)v_ptr(v);
      return type_find_attr(vm, in->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF ? VAL_TRUE : VAL_FALSE;
    }
    default: return VAL_FALSE;
  }
}

// ---------------- 描述符三件套（property/classmethod/staticmethod 真类型化轮） ----
// 构造：prim_type_call PK_* 承接（slice/range/type 同病理同修）。property([fget[, fset[, fdel[, doc]]]])
// 位置或 fget/fset/fdel/doc 关键字（不做可调用校验——CPython 同）；classmethod/staticmethod(func) 恰 1 参。
static uint8_t wkind_of_pk(uint8_t pk) {
  return pk == PK_PROPERTY ? (uint8_t)W_PROPERTY
         : pk == PK_CLASSMETHOD ? (uint8_t)W_CLASSMETHOD : (uint8_t)W_STATICMETHOD;
}
// 载荷填充（构造与子类 __init__ 共用）：gc_alloc 不清零——四槽逐一写全。
// wv 是 Wrapper 的 Value 槽：Root<Value> 跟随搬迁，裸 Wrapper* w 在重入点（pyl_str_c 可分配、
// pyl_trygetattr 跑描述符/用户代码）之后一律是 from-space 旧地址，必须从 wv 重取。
static void descr_fill(VM& vm, Value& wv, uint32_t args_base, int nargs, Handle<Dict> kw, uint8_t pk) {
  Root<Value> pw(RootLocalTag{}, vm, wv);
  Wrapper* w = (Wrapper*)v_ptr(wv);
  w->a = VAL_NONE; w->b = VAL_NONE; w->c = VAL_NONE; w->d = VAL_NONE;
  if (pk == PK_PROPERTY) {
    if (nargs > 4) pyl_error(vm, EXC_TYPE, "property expected at most 4 arguments, got %d", nargs);
    if (nargs >= 1) w->a = ARG(0);
    if (nargs >= 2) w->b = ARG(1);
    if (nargs >= 3) w->c = ARG(2);
    if (nargs >= 4) w->d = ARG(3);
    if (kw && kw->elive) {
      // 🔴不得 static：KS 只留名/位置，槽指针按当前 w 现算（GC 搬迁后旧 &w->a 全部失效）
      const struct { const char* name; int pos; } KS[] = {
          {"fget", 0}, {"fset", 1}, {"fdel", 2}, {"doc", 3}};
      for (uint32_t i = 0;; i++) {  // 每轮按现态取（上一轮 pyl_str_c 可能已搬迁）
        Value k = VAL_UNDEF;
        {
          NoGCGuard ng(vm);
          Dict* kwc = kw.raw(ng);
          if (!kwc || i >= kwc->esize) break;
          k = kwc->entries[i].k;
        }
        if (k == VAL_UNDEF) continue;
        if (!(v_is_ptr(k) && v_ptr(k)->tt == T_STR))
          pyl_error(vm, EXC_TYPE, "keywords must be strings");
        bool hit = false;
        for (auto& e : KS) {
          if (!str_eq((Str*)v_ptr(k), pyl_str_c(vm, e.name))) continue;
          if (e.pos < nargs)  // 位置+关键字同槽：CPython multiple-values 同型
            pyl_error(vm, EXC_TYPE, "property() got multiple values for argument '%s'", e.name);
          Value v;
          {
            NoGCGuard ng(vm);
            Dict* kwc = kw.raw(ng);
            v = kwc->entries[i].v;  // pyl_str_c 之后取现态（旧拷贝可能指向 from-space）
          }
          w = (Wrapper*)v_ptr(wv);
          Value* slot = e.pos == 0 ? &w->a : e.pos == 1 ? &w->b : e.pos == 2 ? &w->c : &w->d;
          *slot = v;
          hit = true;
          break;
        }
        if (!hit)
          pyl_error(vm, EXC_TYPE, "'%s' is an invalid keyword argument for property()",
                    ((Str*)v_ptr(k))->data);
      }
    }
    w = (Wrapper*)v_ptr(wv);
    if (w->d == VAL_NONE && w->a != VAL_NONE) {
      Str* doc_name = pyl_str_c(vm, "__doc__");  // 可分配：取名后再从 wv 重取 w/fget
      w = (Wrapper*)v_ptr(wv);
      Value fget = w->a;
      Value docv;
      if (pyl_trygetattr(vm, fget, doc_name, &docv)) {
        w = (Wrapper*)v_ptr(wv);
        w->d = docv;
      }
    }
    w = (Wrapper*)v_ptr(wv);
    gc_barrier(vm, (GCObject*)w, w->a);
    gc_barrier(vm, (GCObject*)w, w->b);
    gc_barrier(vm, (GCObject*)w, w->c);
    gc_barrier(vm, (GCObject*)w, w->d);
    return;
  }
  const char* nm = pk == PK_CLASSMETHOD ? "classmethod" : "staticmethod";
  if (nargs == 0) pyl_error(vm, EXC_TYPE, "%s expected 1 argument, got 0", nm);
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "%s expected 1 argument, got %d", nm, nargs);
  if (kw && kw->elive) pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", nm);
  w = (Wrapper*)v_ptr(wv);
  w->a = ARG(0);
  gc_barrier(vm, (GCObject*)w, w->a);
}
Value pyl_descr_construct(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint8_t pk) {
  Value wv = v_ptrv(gc_alloc(vm, T_WRAPPER, sizeof(Wrapper)));
  ((Wrapper*)v_ptr(wv))->kind = wkind_of_pk(pk);
  descr_fill(vm, wv, args_base, nargs, kw, pk);
  return wv;
}
// 描述符三类型方法面的 self 归一：子类实例 → 载荷 Wrapper；裸 Wrapper → 原值；其余报错
static Value descr_self(VM& vm, Value self, uint8_t pk, const char* mname) {
  if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(self);
    Value pl = inst_payload(in);
    if (in->type->payload_kind == pk && pl != VAL_UNDEF &&
        v_is_ptr(pl) && v_ptr(pl)->tt == T_WRAPPER)
      return pl;
  } else if (v_is_ptr(self) && v_ptr(self)->tt == T_WRAPPER &&
             ((Wrapper*)v_ptr(self))->kind == wkind_of_pk(pk)) {
    return self;
  }
  const char* tn = pk == PK_PROPERTY ? "property" : pk == PK_CLASSMETHOD ? "classmethod" : "staticmethod";
  pyl_error(vm, EXC_TYPE, "descriptor '%s' for '%s' objects doesn't apply to a '%s' object",
            mname, tn, pyl_type_name(vm, self));
  return VAL_NONE;
}
// 绑定方法（object.cpp bind_method 同构的本地形态——跨 TU 不导出）
static Value rt_bind_method(VM& vm, Value self, Value func) {
  Bound* b = (Bound*)gc_alloc(vm, T_BOUND, sizeof(Bound));
  b->self = self; b->func = func;
  gc_barrier(vm, (GCObject*)b, self);  // OLD Bound → 幼年 self/func（审计-11 C2）
  gc_barrier(vm, (GCObject*)b, func);
  return v_ptrv(b);
}
static Value descr_field_user(VM& vm, uint32_t args_base) {
  Value cv = vm.co->stack[args_base - 1];  // 被调槽（调用约定）——Native.user 携带槽位号/pk
  if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE)
    pyl_error(vm, EXC_RUNTIME, "internal: descriptor method without callee slot");
  return cv;
}
// property 字段读取（user 0/1/2/3 → fget/fset/fdel/__doc__）
static Value m_prop_field(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "unbound method property.fget() needs an argument");
  Value cv = descr_field_user(vm, args_base);
  int idx = (int)(uintptr_t)((Native*)v_ptr(cv))->user;
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, idx == 0 ? "fget" : idx == 1 ? "fset" : idx == 2 ? "fdel" : "__doc__");
  Wrapper* w = (Wrapper*)v_ptr(self);
  return idx == 0 ? w->a : idx == 1 ? w->b : idx == 2 ? w->c : w->d;
}
// @p.getter(f) / @p.setter(f) / @p.deleter(f)：返回新 property（子类保持同型——CPython property_copy 同）
static Value prop_copy(VM& vm, Value recv, Value fget, Value fset, Value fdel, Value doc) {
  if (v_is_ptr(recv) && v_ptr(recv)->tt == T_INSTANCE) {
    Value args[4] = {fget, fset, fdel, doc};
    return pyl_call(vm, v_ptrv(((Instance*)v_ptr(recv))->type), args, 4);
  }
  Wrapper* nw = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
  nw->kind = W_PROPERTY;
  nw->a = fget; nw->b = fset; nw->c = fdel; nw->d = doc;
  // Wrapper 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：四字段可为幼年引用（审计-11 C2）
  gc_barrier(vm, (GCObject*)nw, nw->a);
  gc_barrier(vm, (GCObject*)nw, nw->b);
  gc_barrier(vm, (GCObject*)nw, nw->c);
  gc_barrier(vm, (GCObject*)nw, nw->d);
  return v_ptrv(nw);
}
static Value m_prop_getter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "getter expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, "getter");
  Wrapper* w = (Wrapper*)v_ptr(self);
  return prop_copy(vm, ARG(0), ARG(1), w->b, w->c, w->d);
}
static Value m_prop_setter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "setter expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, "setter");
  Wrapper* w = (Wrapper*)v_ptr(self);
  return prop_copy(vm, ARG(0), w->a, ARG(1), w->c, w->d);
}
static Value m_prop_deleter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "deleter expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, "deleter");
  Wrapper* w = (Wrapper*)v_ptr(self);
  return prop_copy(vm, ARG(0), w->a, w->b, ARG(1), w->d);
}
// __get__/__set__/__delete__ 直调（CPython slot wrapper 同型；缺访问器的文案名取 fget.__name__）
static const char* descr_fget_name(VM& vm, Wrapper* w) {
  if (v_is_ptr(w->a) && v_ptr(w->a)->tt == T_FUNCTION && ((Function*)v_ptr(w->a))->p->name)
    return ((Function*)v_ptr(w->a))->p->name->data;
  if (v_is_ptr(w->a) && v_ptr(w->a)->tt == T_NATIVE && ((Native*)v_ptr(w->a))->name)
    return ((Native*)v_ptr(w->a))->name->data;
  return nullptr;
}
static Value m_prop_du_get(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2 || nargs > 3)
    pyl_error(vm, EXC_TYPE, "__get__ expected 1 or 2 arguments, got %d", nargs < 1 ? 0 : nargs - 1);
  Value recv = ARG(0);  // 子类实例：经类取值返回实例本身（CPython property.__get__(None, owner) 同型）
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, "__get__");
  Wrapper* w = (Wrapper*)v_ptr(self);
  if (v_is_none(ARG(1))) return recv;
  if (w->a == VAL_NONE)
    pyl_error(vm, EXC_ATTRIBUTE, "property of '%s' object has no getter", pyl_type_name(vm, ARG(1)));
  Value args[1] = {ARG(1)};
  return pyl_call(vm, w->a, args, 1);  // pyl_call 入口即挂根，nopin
}
static Value m_prop_du_set(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 3)
    pyl_error(vm, EXC_TYPE, "__set__ expected 2 arguments, got %d", nargs < 1 ? 0 : nargs - 1);
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, "__set__");
  Wrapper* w = (Wrapper*)v_ptr(self);
  if (w->b == VAL_NONE) {
    const char* fn = descr_fget_name(vm, w);
    if (fn) pyl_error(vm, EXC_ATTRIBUTE, "property '%s' of '%s' object has no setter",
                      fn, pyl_type_name(vm, ARG(1)));
    pyl_error(vm, EXC_ATTRIBUTE, "property of '%s' object has no setter", pyl_type_name(vm, ARG(1)));
  }
  Value args[2] = {ARG(1), ARG(2)};
  pyl_call(vm, w->b, args, 2);
  return VAL_NONE;
}
static Value m_prop_du_del(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "__delete__ expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
  Value self = descr_self(vm, ARG(0), PK_PROPERTY, "__delete__");
  Wrapper* w = (Wrapper*)v_ptr(self);
  if (w->c == VAL_NONE) {
    const char* fn = descr_fget_name(vm, w);
    if (fn) pyl_error(vm, EXC_ATTRIBUTE, "property '%s' of '%s' object has no deleter",
                      fn, pyl_type_name(vm, ARG(1)));
    pyl_error(vm, EXC_ATTRIBUTE, "property of '%s' object has no deleter", pyl_type_name(vm, ARG(1)));
  }
  Value args[1] = {ARG(1)};
  pyl_call(vm, w->c, args, 1);
  return VAL_NONE;
}
// __isabstractmethod__：property 视 fget/fset/fdel 任一；classmethod/staticmethod 视 __func__（CPython getset 同型）
static Value m_descr_isabstract(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "unbound method __isabstractmethod__() needs an argument");
  Value cv = descr_field_user(vm, args_base);
  uint8_t pk = (uint8_t)(uintptr_t)((Native*)v_ptr(cv))->user;
  Value self = descr_self(vm, ARG(0), pk, "__isabstractmethod__");
  Wrapper* w = (Wrapper*)v_ptr(self);
  int ncheck = pk == PK_PROPERTY ? 3 : 1;
  for (int i = 0; i < ncheck; i++) {
    Value f = i == 0 ? w->a : i == 1 ? w->b : w->c;
    if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION && ((Function*)v_ptr(f))->attrs) {
      Value av;
      if (dict_get_str(vm, ::pyl::root_arg(vm, ((Function*)v_ptr(f))->attrs), pyl_str_c(vm, "__isabstractmethod__"), &av) &&
          v_truthy_raw(av))
        return VAL_TRUE;
    }
  }
  return VAL_FALSE;
}
// classmethod/staticmethod 字段与 __get__（user=pk）
static Value m_descr_func(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "unbound method __func__() needs an argument");
  Value cv = descr_field_user(vm, args_base);
  uint8_t pk = (uint8_t)(uintptr_t)((Native*)v_ptr(cv))->user;
  Value self = descr_self(vm, ARG(0), pk, "__func__");
  return ((Wrapper*)v_ptr(self))->a;
}
static Value m_descr_du_get(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value cv = descr_field_user(vm, args_base);
  uint8_t pk = (uint8_t)(uintptr_t)((Native*)v_ptr(cv))->user;
  if (nargs < 2 || nargs > 3)
    pyl_error(vm, EXC_TYPE, "__get__ expected 1 or 2 arguments, got %d", nargs < 1 ? 0 : nargs - 1);
  Value self = descr_self(vm, ARG(0), pk, "__get__");
  Wrapper* w = (Wrapper*)v_ptr(self);
  if (wkind_of_pk(pk) == W_STATICMETHOD) return w->a;  // staticmethod：原函数（CPython 同）
  // classmethod：绑定到 owner（owner 为空/None 时取 type(obj)——(None, None) 报 TypeError）
  Value obj = ARG(1);
  Value owner = nargs >= 3 ? ARG(2) : VAL_NONE;
  if (v_is_none(owner)) {
    if (v_is_none(obj))
      pyl_error(vm, EXC_TYPE, "__get__(None, None) is invalid");
    owner = pyl_type_of(vm, obj);
  }
  return rt_bind_method(vm, owner, w->a);
}
// 子类构造（挂三类型类字典）：__new__(cls, ...) 建空载荷实例（cls 即内建类型时就地填并返回裸 Wrapper）；
// __init__(self, ...) 填载荷字段。TF_HAS_NEW 路径由建类期扫描 MRO 自动启用（payload_kind 经 type_payload_base）
static Value n_descr_new(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Type* cls = nargs > 0 && v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE ? (Type*)v_ptr(ARG(0)) : nullptr;
  uint8_t pk = cls ? type_payload_base(vm, cls) : (uint8_t)0xFF;
  const char* tn = pk == PK_PROPERTY ? "property" : pk == PK_CLASSMETHOD ? "classmethod" : pk == PK_STATICMETHOD ? "staticmethod" : "property";
  if (pk != PK_PROPERTY && pk != PK_CLASSMETHOD && pk != PK_STATICMETHOD)
    pyl_error(vm, EXC_TYPE, "%s.__new__(%s): %s is not a subtype of %s", tn,
              cls && cls->name ? cls->name->data : "?",
              cls && cls->name ? cls->name->data : "?", tn);
  Value wv = v_ptrv(gc_alloc(vm, T_WRAPPER, sizeof(Wrapper)));
  Wrapper* w = (Wrapper*)v_ptr(wv);
  w->kind = wkind_of_pk(pk);
  if (cls == vm.prim_types[pk]) {  // 裸内建形态直调：就地填、返回裸 Wrapper（实参本应给 __init__ 的在此消费）
    descr_fill(vm, wv, args_base + 1, nargs - 1, kw, pk);
    return wv;
  }
  Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
  in->type = cls;
  gc_note_instance_finalizable(vm, (GCObject*)in);
  gc_barrier(vm, (GCObject*)in, v_ptrv(cls));  // OLD 实例（PROPAGATE 窗）→ 幼年 Type
  in->attrs_version = 0;  // gc_alloc 不清零：字段逐一初始化
  in->attrs = nullptr;
  w = (Wrapper*)v_ptr(wv);  // gc_alloc 可回收（搬迁）：Wrapper 槽是真相
  w->a = VAL_NONE; w->b = VAL_NONE; w->c = VAL_NONE; w->d = VAL_NONE;
  inst_set_payload(vm, in, wv);  // 扩展块惰性建（描述符载荷）
  return v_ptrv(in);
}
static Value n_descr_init(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "descriptor '__init__' of 'property' object needs an argument");
  uint8_t pk = 0xFF;
  if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_INSTANCE)
    pk = ((Instance*)v_ptr(ARG(0)))->type->payload_kind;
  if (pk != PK_PROPERTY && pk != PK_CLASSMETHOD && pk != PK_STATICMETHOD)
    pyl_error(vm, EXC_TYPE, "descriptor '__init__' for 'property' objects doesn't apply to a '%s' object",
              pyl_type_name(vm, ARG(0)));
  Value self = descr_self(vm, ARG(0), pk, "__init__");
  descr_fill(vm, self, args_base + 1, nargs - 1, kw, pk);
  return VAL_NONE;
}
// object.__new__(cls)：建 cls 的空实例（attrs 惰性、无内建载荷）——用户 __new__ 里super.__new__(cls) 的落点。
static Value n_object_new(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  int cidx = 0;
  if (nargs > 0 && v_is_ptr(ARG(0)) &&
      (v_ptr(ARG(0))->tt == T_INSTANCE || v_ptr(ARG(0))->tt == T_SUPER))
    cidx = 1;
  else if (nargs >= 2 && v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE &&
           v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TYPE && v_ptr(ARG(0)) == v_ptr(ARG(1)))
    cidx = 1;
  Type* t = nullptr;
  if (nargs > cidx && v_is_ptr(ARG(cidx)) && v_ptr(ARG(cidx))->tt == T_TYPE)
    t = (Type*)v_ptr(ARG(cidx));
  int extra = nargs - (cidx + 1);  // cls 之外的实参
  if (!t) {
    if (nargs <= cidx)
      pyl_error(vm, EXC_TYPE, "object.__new__(): not enough arguments");
    // CPython 怪文案：占位名 X
    pyl_error(vm, EXC_TYPE, "object.__new__(X): X is not a type object (%s)",
              pyl_type_name(vm, ARG(cidx)));
  }
  if (extra) {
    // 多余实参的取舍：覆盖了 __new__ → 直调object.__new__ 报错（实参本应给覆盖版）
    bool has_new = false, has_init = false;
    for (uint32_t i = 0; i < t->nmro && !(has_new && has_init); i++) {
      Value v;
      if (!t->mro[i]->dict) continue;
      if (!has_new && dict_get_str(vm, ::pyl::root_arg(vm, t->mro[i]->dict), pyl_str_c(vm, "__new__"), &v))
        has_new = t->mro[i] != vm.object_type;
      if (!has_init && dict_get_str(vm, ::pyl::root_arg(vm, t->mro[i]->dict), pyl_str_c(vm, "__init__"), &v))
        has_init = t->mro[i] != vm.object_type;
    }
    if (has_new)
      pyl_error(vm, EXC_TYPE,
                "object.__new__() takes exactly one argument (the type to instantiate)");
    if (!has_init)
      pyl_error(vm, EXC_TYPE, "%s() takes no arguments", t->name ? t->name->data : "object");
  }
  if (t->prim_kind != 0xFF || t->payload_kind != 0xFF)  // 内建类型及其带载荷的子类都不能经 object 建实例
    pyl_error(vm, EXC_TYPE, "object.__new__(%s) is not safe, use %s.__new__()",
              t->name ? t->name->data : "?", t->name ? t->name->data : "?");
  Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
  in->type = t;
  gc_note_instance_finalizable(vm, (GCObject*)in);  // 自定义 __new__ + __del__ 的类须登记终结器
  gc_barrier(vm, (GCObject*)in, v_ptrv(t));  // 同 n_descr_new：OLD→幼年 Type 须登记
  in->attrs_version = 0;  // gc_alloc 不清零：字段逐一初始化
  in->attrs = nullptr;
  return v_ptrv(in);
}

// ---- type 的原生默认实现（挂在 type 的类字典；元类方法里 super.__new__/__init__/__call__ 的落点） ----
// 调用约定同 CPython：__new__(mcls, name, bases, ns, **kwds) → 类
static Value n_create_class(VM&, uint32_t, int, Handle<Dict>);

static Value create_class_impl(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, Value called_as,
                               bool dispatch);
// type.__new__(mcls, name, bases, ns, **kwds)
static Value n_type_new(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs == 0) pyl_error(vm, EXC_TYPE, "type.__new__(): not enough arguments");
  uint32_t off = 0;                      // (mcls, name, bases, ns) 的起始下标
  if (nargs == 5) off = 1;               // 绑定形态：跳过 self
  else if (nargs != 4)
    pyl_error(vm, EXC_TYPE, "type.__new__() takes exactly 3 arguments (%d given)", nargs - 1);
  Value mcls = ARG(off);
  if (!(v_is_ptr(mcls) && v_ptr(mcls)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "type.__new__(X): X is not a type object (%s)", pyl_type_name(vm, mcls));
  {
    Type* tp = vm.prim_types[PK_TYPE];
    Type* m = (Type*)v_ptr(mcls);
    bool sub = false;
    for (uint32_t i = 0; i < m->nmro && !sub; i++) sub = m->mro[i] == tp;
    if (!sub)
      pyl_error(vm, EXC_TYPE, "type.__new__(%s): %s is not a subtype of type",
                m->name ? m->name->data : "?", m->name ? m->name->data : "?");
  }
  return create_class_impl(vm, args_base + off + 1, nargs - off - 1, kw, mcls, false);
}

// type.__init__(cls, name, bases, ns, **kwds)：默认实现什么都不做。
static Value n_type_init(VM& vm, uint32_t, int nargs, Handle<Dict>) {
  if (nargs == 0)
    pyl_error(vm, EXC_TYPE, "descriptor '__init__' of 'type' object needs an argument");
  if (nargs != 3 && nargs != 4 && nargs != 5)
    pyl_error(vm, EXC_TYPE, "type.__init__() takes 1 or 3 arguments");
  return VAL_NONE;
}

// type.__call__(cls, *args, **kwds)：实例化 cls。
static Value n_type_call(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "descriptor '__call__' of 'type' object needs an argument");
  Value cls = ARG(0);  // 经 super 调用时绑定的 self 就是 cls（CPython: f.__self__ is cls）
  // 首参必须是类：type.__call__(非类) 此前会把 cls 槽直接换成该值再调用
  if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "descriptor '__call__' requires a 'type' object but received a '%s'",
              pyl_type_name(vm, cls));
  for (int i = 1; i < nargs; i++) vm.co->stack[args_base + i - 1] = ARG(i);
  // 这一跳是分派的终点：标记"对 cls 的下一次调用不再分派给元类 __call__"，precall 读到即清空。
  // 兜底：pyl_call_kw 在消费标记前抛异常（深度/重入/OOM）时不得把标记残留到下一次调用（M15）。
  vm.meta_call_skip = cls;
  Value call_out;
  try {
    call_out = pyl_call_kw(vm, cls, vm.co->stack + args_base, (uint32_t)(nargs - 1), kw);
  } catch (...) {
    vm.meta_call_skip = VAL_UNDEF;
    throw;
  }
  vm.meta_call_skip = VAL_UNDEF;
  return call_out;
}

// type.__getattribute__(cls, name) / type.__setattr__(cls, name, value) 的默认实现
static Value n_type_getattribute(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "type.__getattribute__() takes exactly 2 arguments (%d given)", nargs);
  Value cls = ARG(0);
  if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "descriptor '__getattribute__' requires a 'type' object but received '%s'",
              pyl_type_name(vm, cls));
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
  return type_getattr_default(vm, cls, (Str*)v_ptr(ARG(1)));
}
static Value n_type_setattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 3)
    pyl_error(vm, EXC_TYPE, "type.__setattr__() takes exactly 3 arguments (%d given)", nargs);
  Value cls = ARG(0);
  if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "descriptor '__setattr__' requires a 'type' object but received '%s'",
              pyl_type_name(vm, cls));
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
  type_setattr_default(vm, cls, (Str*)v_ptr(ARG(1)), ARG(2));
  return VAL_NONE;
}
// type.__delattr__(cls, name) 的默认实现（同上，不分派给元类）
static Value n_type_delattr(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "type.__delattr__() takes exactly 2 arguments (%d given)", nargs);
  Value cls = ARG(0);
  if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "descriptor '__delattr__' requires a 'type' object but received '%s'",
              pyl_type_name(vm, cls));
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
  type_delattr_default(vm, cls, (Str*)v_ptr(ARG(1)));
  return VAL_NONE;
}
// prop.setter/getter 旧实现已由类型字典原生（m_prop_getter/m_prop_setter/m_prop_deleter）替代——
// builtins 间接层（__prop_setter__/__prop_getter__）随之撤销

static Value n_input(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs >= 1) {
    Str* s = pyl_strvalue(vm, ARG(0));
    fwrite(s->data, 1, s->len, vm.out);
    fflush(vm.out);
  }
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // 异常长跳自动反注册并释放缓冲（M14）
  FILE* in = vm.in ? vm.in : stdin;
  int c = EOF;
  bool any = false;
  while ((c = fgetc(in)) != EOF && c != '\n') { sb.putc1(vm, (char)c); any = true; }
  if (c == EOF && !any)  // CPython：半个字符都没读到即 EOF 才抛；读到部分行照常返回
    pyl_error(vm, EXC_EOF, "EOF when reading a line");
  if (sb.len > 0 && sb.p[sb.len - 1] == '\r') sb.len--;
  Value _sb_r = v_ptrv(sb.finish(vm, false));
  return _sb_r;
}

// quit/exit：与 sys.exit 同型——抛出可捕获的 SystemExit（顶层转退出码）；REPL 主要消费位
static Value n_quit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value* ap = nargs >= 1 ? &vm.co->stack[args_base] : nullptr;
  pyl_throw_system_exit(vm, ap, nargs >= 1 ? 1u : 0u);
}

// __exc_match__(cls_or_tuple, exc)：except 子句匹配
static Value n_exc_match(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  Value cls = ARG(0), exc = ARG(1);
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(cls);
    for (uint32_t i = 0; i < tp->len; i++)
      if (isinstance_impl(vm, exc, tp->items[i])) return VAL_TRUE;
    return VAL_FALSE;
  }
  return isinstance_impl(vm, exc, cls) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- C3 MRO 与 __create_class__ ----
static bool list_contains(Type** list, uint32_t n, Type* t) {
  for (uint32_t i = 0; i < n; i++)
    if (list[i] == t) return true;
  return false;
}

// C3 线性化：merge(seq_of_mros, bases)
static Type** c3_merge(VM& vm, Type*** mros, uint32_t* mro_lens, uint32_t nmros,
                       Type** bases, uint32_t nbases, uint32_t* out_n) {
  uint64_t total64 = nbases;
  for (uint32_t i = 0; i < nmros; i++) total64 += mro_lens[i];
  // 结果只收去重后的类型且 Type::nmro 为 uint16_t（含自身 <= 65535），按上界 65535 截断分配并防 uint32 溢出
  uint32_t cap = total64 > 65535 ? 65535u : (uint32_t)total64;
  Type** result = (Type**)vm.alloc_fn(
      vm.alloc_ud, nullptr, 0,
      (size_t)(cap + 1) * sizeof(Type*) + (size_t)(nmros + 1) * sizeof(uint32_t));
  if (!result)
    pyl_error(vm, EXC_MEMORY, "out of memory (C3 MRO merge)");
  uint32_t rn = 0;
  uint32_t* heads = (uint32_t*)(result + cap + 1);
  memset(heads, 0, sizeof(uint32_t) * (nmros + 1));
  uint32_t done = 0;
  while (done == 0) {
    done = 1;
    for (uint32_t i = 0; i <= nmros; i++) {
      uint32_t len = i == nmros ? nbases : mro_lens[i];
      Type** arr = i == nmros ? bases : mros[i];
      uint32_t h = heads[i];
      while (h < len && list_contains(result, rn, arr[h])) h++;
      heads[i] = h;
      if (h >= len) continue;
      Type* cand = arr[h];
      // 候选不得出现在其他列表的尾部
      bool in_tail = false;
      for (uint32_t j = 0; j <= nmros && !in_tail; j++) {
        uint32_t l2 = j == nmros ? nbases : mro_lens[j];
        Type** a2 = j == nmros ? bases : mros[j];
        for (uint32_t k = heads[j]; k < l2; k++)
          if (a2[k] == cand) { if (k > heads[j]) in_tail = true; break; }
      }
      if (in_tail) continue;
      if (rn >= 65534) {
        vm.alloc_fn(vm.alloc_ud, result, 0, 0);
        pyl_error(vm, EXC_TYPE, "MRO too large");
      }
      result[rn++] = cand;
      done = 0;
      break;
    }
    if (done) {  // 一轮无进展：要么全部并入，要么剩余候选互相阻塞（MRO 不一致）
      bool leftover = false;
      for (uint32_t i = 0; i <= nmros && !leftover; i++) {
        uint32_t len = i == nmros ? nbases : mro_lens[i];
        if (heads[i] < len) leftover = true;
      }
      if (leftover || rn == 0) {  // 部分/完全失败都不允许静默截断 MRO
        vm.alloc_fn(vm.alloc_ud, result, 0, 0);
        *out_n = 0;
        return nullptr;
      }
    }
  }
  *out_n = rn;
  return result;
}

// __create_class__(name, bases_tuple, dict[, qualname]) → Type
static Dict* caller_env(VM& vm);  // n_create_class 补 __module__ 用（定义在下方 globals 处）

// __param_names__(fn) → tuple[str]
static Value n_param_names(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value f = ARG(0);
  if (!(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION))
    return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
  Function* fn = (Function*)v_ptr(f);
  Value elems[256];  // numparams 是 uint8；填值到建元组之间无 GC 点
  uint32_t n = fn->p->nparam_names;
  if (n > 256) n = 256;
  for (uint32_t i = 0; i < n; i++) elems[i] = v_ptrv(fn->p->param_names[i]);
  return v_ptrv(pyl_new_tuple(vm, elems, n));
}

// 基类的 __mro_entries__（CPython type.__new__ 同型）
static Value base_mro_entries(VM& vm, Value b) {  // 可重入：属性查找可触发脚本 __getattr__
  if (v_is_ptr(b) && v_ptr(b)->tt == T_TYPE) return VAL_UNDEF;
  Value me;
  if (!pyl_trygetattr(vm, b, pyl_str_c(vm, "__mro_entries__"), &me)) return VAL_UNDEF;
  return me;
}

// 本函数会跑用户脚本——基类的 __mro_entries__、基类的 __init_subclass__
static Value create_class_impl(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, Value called_as,
                               bool dispatch);
static Value n_create_class(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return create_class_impl(vm, args_base, nargs, kw, VAL_UNDEF, true);
}
// 调用元类 = 建类（precall 的元类分支）：元类身份来自"谁被调用"
Value pyl_create_class_as(VM& vm, Value meta, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return create_class_impl(vm, args_base, nargs, kw, meta, true);
}
static Value create_class_impl(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, Value called_as,
                               bool dispatch) {
  NARGC(nargs, 3);
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR)) pyl_error(vm, EXC_TYPE, "class name must be str");
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TUPLE)) pyl_error(vm, EXC_TYPE, "bases must be tuple");
  if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_DICT)) pyl_error(vm, EXC_TYPE, "class body must be dict");
  Str* name = (Str*)v_ptr(ARG(0));
  RootScope scope(vm);
  // 入口四值统一挂 LocalPin：后面的 __mro_entries__/元类钩子/__init_subclass__ 都可重入并搬迁，
  // 裸指针 bases/dict 与 called_as 不能跨调用沿用；B()/D() 每轮从更新后的 Value 重取。
  Value name_v = ARG(0);
  Value bases_v = ARG(1);
  Value dict_v = ARG(2);
  Root<Value> lp_name(RootLocalTag{}, vm, name_v), lp_bases(RootLocalTag{}, vm, bases_v), lp_dict(RootLocalTag{}, vm, dict_v);
  Root<Value> lp_called(RootLocalTag{}, vm, called_as);
  // 第 3/4 个实参（__qualname__ / 类关键字 dict）也入口捕获：后续钩子可重入，不再读栈槽
  Value arg3_v = nargs >= 4 ? ARG(3) : VAL_NONE;
  Value arg4_v = nargs >= 5 ? ARG(4) : VAL_NONE;
  Root<Value> lp_arg3(RootLocalTag{}, vm, arg3_v), lp_arg4(RootLocalTag{}, vm, arg4_v);
  auto B = [&]() -> Tuple* { return (Tuple*)v_ptr(bases_v); };
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(dict_v); };
  Value kw_v = kw.value();  // 入口捕获：后续基类钩子可重入搬迁，Root<Value> 自动更新
  Root<Value> lpk_kw(RootLocalTag{}, vm, kw_v);
  // Type::dict 硬不变式：类字典必须是非 generic（纯 str 键）。type(name, bases, ns) 的 ns 可含
  // 非 str 键 / 需备注哈希的键 → generic；类字典 MRO 遍历（type_find_attr）里的键 __eq__ 因此可
  // 回跑脚本、触发搬迁 GC，而全 VM 的属性查找/IC 回填都按"类字典查找不重入"设计。入口一次性
  // 拷出 str 键（非 str 键对属性查找不可见，CPython 也只把它们留在 __dict__ 侧）。
  if (D()->generic) {
    Dict* src = D();
    Value clean_v = v_ptrv(pyl_new_dict(vm));
    Root<Value> lp_clean(RootLocalTag{}, vm, clean_v);
    for (uint32_t i = src->head; i < src->esize; i++) {
      Entry& e = src->entries[i];
      if (!v_is_ptr(e.k) || v_ptr(e.k)->tt != T_STR) continue;
      dict_set_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(clean_v)), (Str*)v_ptr(e.k), e.v);
    }
    dict_v = clean_v;  // LocalPin(lp_dict) 跟踪：后续 D() 全部走净化后的字典
  }
  // ① __mro_entries__
  Value orig_bases_v = VAL_NONE;
  Root<Value> lp_orig(RootLocalTag{}, vm, orig_bases_v);
  {
    Value bv = bases_v;  // 原始 bases 独立根：每次 hook 调用后由 Root<Value> 更新
    Root<Value> lpbv(RootLocalTag{}, vm, bv);
    bool needed = false;
    for (uint32_t i = 0; i < B()->len && !needed; i++) {
      needed = base_mro_entries(vm, B()->items[i]) != VAL_UNDEF;
    }
    if (needed) {
      if (B()->len > (uint32_t)SCRATCH_MAX_N) pyl_error(vm, EXC_TYPE, "too many base classes");
      // 两趟法：hook 返回的替换元组是 fresh 对象，只存 C 数组会被下一次 hook 搬迁——逐项进根槽。
      ScratchMem repsm;
      RootScope::Slot* repslots =
          (RootScope::Slot*)repsm.get(vm, (size_t)B()->len * sizeof(RootScope::Slot));
      for (uint32_t i = 0; i < B()->len; i++) repslots[i] = scope.slot(VAL_NONE);
      for (uint32_t i = 0; i < B()->len; i++) {
        Value me = base_mro_entries(vm, B()->items[i]);
        if (me == VAL_UNDEF) continue;
        Value r = pyl_call(vm, me, &bv, 1);
        if (!(v_is_ptr(r) && v_ptr(r)->tt == T_TUPLE))
          pyl_error(vm, EXC_TYPE, "type() doesn't support MRO entry resolution; use types.new_class()");
        scope.set(repslots[i], r);
      }
      uint64_t total = 0;  // 替换后的基类总数（钩子返回的元组可膨胀）
      for (uint32_t i = 0; i < B()->len; i++) {
        Value ri = scope.get(repslots[i]);
        total += !v_is_ptr(ri) ? 1 : ((Tuple*)v_ptr(ri))->len;
      }
      if (total > (uint64_t)SCRATCH_MAX_N) pyl_error(vm, EXC_TYPE, "too many base classes");
      ScratchMem osm;
      Value* items = (Value*)osm.get(vm, (size_t)total * sizeof(Value));
      uint32_t n = 0;
      for (uint32_t i = 0; i < B()->len; i++) {
        Value ri = scope.get(repslots[i]);
        if (!v_is_ptr(ri)) items[n++] = B()->items[i];
        else {
          Tuple* nt = (Tuple*)v_ptr(ri);
          for (uint32_t j = 0; j < nt->len; j++) items[n++] = nt->items[j];
        }
      }
      Tuple* eff = pyl_new_tuple(vm, items, n);  // 填表到此处无 GC 点，items 项仍为当前地址
      bases_v = v_ptrv(eff);        // lp_bases 跟踪；后续 B() 重取
      orig_bases_v = bv;            // lp_orig 跟踪；__orig_bases__ 用
    }
  }
  {
    // 类体含注解语句时解析器在类体开头置 __annotate__ = None（PEP 649）
    Value av;
    Str* kann = pyl_str_c(vm, "__annotate__");
    if (dict_get_str(vm, ::pyl::root_arg(vm, D()), kann, &av) && av == VAL_NONE) dict_del_str(vm, ::pyl::root_arg(vm, D()), kann);
  }
  // 基类校验 + 元类推导（CPython _calculate_meta 同型）：· 每个基类贡献一个"元类候选"——类基类取其元类
  Type* meta = nullptr;
  // 转交给元类钩子与 __init_subclass__ 的类关键字参数（去掉 metaclass=）：槽即真相，跨钩子调用重取
  RootScope::Slot hook_slot = scope.slot(VAL_NONE);
  auto hook_kwds_now = [&]() -> Dict* {
    Value hv = scope.get(hook_slot);
    return v_is_ptr(hv) ? (Dict*)v_ptr(hv) : nullptr;
  };
  Value meta_factory = VAL_UNDEF;  // 显式 metaclass= 不是类对象（类工厂）：建类 = 调用它
  Root<Value> lp_mf(RootLocalTag{}, vm, meta_factory);  // 工厂对象可能只存 C 局部（kwds 被用户键改写后失去引用）
  Value pending_initf = VAL_UNDEF;  // 元类只覆盖 __init__：默认造类路径末尾补调（见分派块）
  Root<Value> lp_pending(RootLocalTag{}, vm, pending_initf);
  {
    // 元类候选表：原 std::vector<Value> cands 跨 8 处 pyl_error（class C(1): pass 每次必泄）
    ScratchMem candm;
    Value* cands = (Value*)candm.get(vm, ((size_t)B()->len + 3) * sizeof(Value));
    uint32_t ncands = 0;
    Value nonclass = VAL_UNDEF;
    Root<Value> lp_nonclass(RootLocalTag{}, vm, nonclass);  // 错误文案用；基类检查中的 dict_get_str 可重入
    bool any_conflict = false;
    uint8_t layout = 0xFF;  // 类基类带来的内建布局（已带载荷的脚本类照搬；内建类型取其种类）
    for (uint32_t i = 0; i < B()->len; i++) {
      Value bi = B()->items[i];
      Root<Value> lp_bi(RootLocalTag{}, vm, bi);  // 基类检查里的 dict_get_str 可重入：后续 pyl_type_of/error 用当前地址
      bool is_cls = v_is_ptr(bi) && v_ptr(bi)->tt == T_TYPE;
      if (is_cls) {
        Type* b = (Type*)v_ptr(bi);
        // ① BASETYPE 位未置的基类（内建：bool/range/slice/memoryview/re.Pattern/Match/ mappingproxy/dict 视图/generator/NoneType；脚本类：ellipsis——prelude 特例 4354）→ CPython 同文案；先于布局冲突。正常脚本类（22044/1073763848）恒带 BASETYPE 位，不受影响
        if (b != vm.prim_types[PK_TYPE] && b != vm.object_type && !(b->tp_flags & TFC_BASETYPE)) {
          // 全名（带所属模块）：CPython tp_name 含点（re.Pattern）
          Str* mod = nullptr;
          Value mv2;
          if (b->dict && dict_get_str(vm, ::pyl::root_arg(vm, b->dict), pyl_str_c(vm, "__module__"), &mv2) &&
              v_is_ptr(mv2) && v_ptr(mv2)->tt == T_STR &&
              !str_eq((Str*)v_ptr(mv2), pyl_str_c(vm, "builtins")))
            mod = (Str*)v_ptr(mv2);  // builtins 模块的类型 CPython tp_name 无点 → 报裸名
          if (mod)
            pyl_error(vm, EXC_TYPE, "type '%.*s.%s' is not an acceptable base type",
                      (int)mod->len, mod->data, b->name ? b->name->data : "?");
          pyl_error(vm, EXC_TYPE, "type '%s' is not an acceptable base type",
                    b->name ? b->name->data : "?");
        }
        // ② 布局冲突：类基类带来的内建布局出现两种 → "multiple bases have instance lay-out conflict"（(dict,str) 双 acceptable 基类即报本错——CPython 同）
        uint8_t lay = (b == vm.prim_types[PK_TYPE] || b == vm.object_type) ? 0xFF : type_layout_base(vm, b);
        if (lay != 0xFF) {
          if (layout != 0xFF && layout != lay)
            pyl_error(vm, EXC_TYPE, "multiple bases have instance lay-out conflict");
          layout = lay;
        }
        // ③ BASETYPE 已置、布局无冲突。PK_PLUGIN 豁免：插件类型可继承，子类实例是普通
        //    T_INSTANCE（payload_kind=0xFF，不代理原生句柄）——见 ABI v5 计划 §3.4
        if (b->prim_kind != 0xFF && b->prim_kind != PK_PLUGIN &&
            b != vm.prim_types[PK_TYPE] && type_payload_base(vm, b) == 0xFF)
          pyl_error(vm, EXC_TYPE, "cannot inherit from builtin type '%s'",
                    b->name ? b->name->data : "?");
      } else if (v_is_ptr(orig_bases_v)) {
        pyl_error(vm, EXC_TYPE, "type() doesn't support MRO entry resolution; use types.new_class()");
      }
      Value mv = pyl_type_of(vm, bi);  // 候选：类基类的元类 / 非类基类的类型
      if (!is_cls) {
        // 非类基类：类型是 object → 记下（全是这类则报 "bases must be types"）；否则元类冲突
        if (v_is_ptr(mv) && v_ptr(mv) == (GCObject*)vm.object_type) {
          if (nonclass == VAL_UNDEF) nonclass = bi;
        } else {
          any_conflict = true;
        }
      }
      if (v_is_ptr(mv) && v_ptr(mv)->tt == T_TYPE) cands[ncands++] = mv;
    }
    if (any_conflict)
      pyl_error(vm, EXC_TYPE, "metaclass conflict: the metaclass of a derived class must be a "
                              "(non-strict) subclass of the metaclasses of all its bases");
    if (nonclass != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "bases must be types; got '%s'", pyl_type_name(vm, nonclass));
    // 显式 metaclass=：从类关键字参数里读出，作为候选参与判定。它是类对象才进候选表；不是类（可调用对象=类工厂）留给元类调用阶段
    Value kwds0_v = kw_v;
    if (!v_is_ptr(kwds0_v) && v_is_ptr(arg4_v) && v_ptr(arg4_v)->tt == T_DICT) kwds0_v = arg4_v;
    Root<Value> lpk0(RootLocalTag{}, vm, kwds0_v);  // 源字典跨键 __hash__/__eq__ 重入：每轮重取
    Value mk = VAL_UNDEF;
    Root<Value> lp_mk(RootLocalTag{}, vm, mk);  // 元类候选跨 kwds 副本的键 __hash__/__eq__ 重入
    bool has_meta_kw = v_is_ptr(kwds0_v) &&
                       dict_get_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(kwds0_v)), pyl_str_c(vm, "metaclass"), &mk);
    if (has_meta_kw) {
      if (v_is_ptr(mk) && v_ptr(mk)->tt == T_TYPE) cands[ncands++] = mk;
      else meta_factory = mk;
    }
    // hook_kwds：转交给钩子的类关键字参数 = 原字典去掉 metaclass=（CPython：元类的 __new__/__init__与 __init_subclass__ 都收不到 metaclass 本身）。原字典是用户可见的实参对象，不就地改——建副本。副本挂槽（跨钩子调用重取）；没有 metaclass= 时直接用原字典
    scope.set(hook_slot, kwds0_v);
    if (has_meta_kw) {
      Root<Dict> rcopy(vm, pyl_new_dict(vm));
      for (uint32_t i = 0; i < ((Dict*)v_ptr(kwds0_v))->esize; i++) {
        Dict* src = (Dict*)v_ptr(kwds0_v);  // 每轮重取：自定义键的 __hash__/__eq__ 可清空/改写源字典
        // 经 __create_class__ 第 5 参传入的字典可带自定义键
        if (!src->entries) break;
        if (src->entries[i].k == VAL_UNDEF) continue;
        Value k = src->entries[i].k, vv = src->entries[i].v;
        Root<Value> pk(vm, k);
        Root<Value> pv(vm, vv);
        dict_set(vm, ::pyl::root_arg(vm, rcopy.get()), k, vv);
      }
      dict_del_str(vm, ::pyl::root_arg(vm, rcopy.get()), pyl_str_c(vm, "metaclass"));
      scope.set(hook_slot, v_ptrv(rcopy.get()));
    }
    {
      Dict* hk = hook_kwds_now();
      if (hk && !hk->elive) scope.set(hook_slot, VAL_NONE);  // 空字典视同无关键字参数
    }
    // 被直接调用的元类也是候选（M('C',, {})）：与 metaclass= 同台判定
    if (v_is_ptr(called_as) && v_ptr(called_as)->tt == T_TYPE) cands[ncands++] = called_as;
    // 选元类：是其它所有候选的非严格子类
    for (uint32_t i = 0; i < ncands && !meta; i++) {
      Type* c = (Type*)v_ptr(cands[i]);
      bool ok = true;
      for (uint32_t j = 0; j < ncands && ok; j++) {
        if (i == j) continue;
        Type* o = (Type*)v_ptr(cands[j]);
        bool sub = false;
        for (uint32_t k = 0; k < c->nmro; k++)
          if (c->mro[k] == o) { sub = true; break; }
        if (!sub) ok = false;
      }
      if (ok) meta = c;
    }
    if (!meta) {
      if (meta_factory == VAL_UNDEF && ncands > 0)
        pyl_error(vm, EXC_TYPE, "metaclass conflict: the metaclass of a derived class must be a "
                                "(non-strict) subclass of the metaclasses of all its bases");
      // metaclass= 是可调用对象而非类（类工厂）：建类 = 调用 factory(name, bases, ns, **kwds)，返回什么类语句的结果就是什么
      if (dispatch && meta_factory != VAL_UNDEF) {
        Value fargs[3] = {v_ptrv(name), bases_v, dict_v};
        return pyl_call_kw(vm, meta_factory, fargs, 3, ::pyl::root_arg(vm, hook_kwds_now()));
      }
      meta = vm.prim_types[PK_TYPE];  // 无候选
    }
  }
  // 分派给元类（CPython type.__call__ 建类部分同型）
  if (dispatch && meta && meta != vm.prim_types[PK_TYPE]) {
    Type* tp = vm.prim_types[PK_TYPE];
    Value newf = VAL_UNDEF, initf = VAL_UNDEF;
    Root<Value> lp_newf(RootLocalTag{}, vm, newf), lp_initf(RootLocalTag{}, vm, initf);  // 首个钩子调用后仍要用/补调
    for (const char* dn : {"__new__", "__init__"}) {
      Str* kd = pyl_str_c(vm, dn);
      for (uint32_t i = 0; i < meta->nmro; i++) {
        Value v;
        if (meta->mro[i]->dict && dict_get_str(vm, ::pyl::root_arg(vm, meta->mro[i]->dict), kd, &v)) {
          if (meta->mro[i] != tp) {  // 覆盖了：取未绑定的原函数（__new__ 隐式静态、__init__ 绑定 cls）
            if (v_is_ptr(v) && v_ptr(v)->tt == T_WRAPPER) v = ((Wrapper*)v_ptr(v))->a;
            if (dn[3] == 'e') newf = v; else initf = v;   // "__new__" / "__init__"：第 4 个字符 n / i
          }
          break;  // 只看 MRO 上第一个定义者
        }
      }
    }
    if (v_is_ptr(orig_bases_v)) {
      // H-46：自定义元类收到的是已解析 bases；把原始基类 (Generic[T] 等别名) 注入命名空间，
      // 让 type.__new__ 生成 __orig_bases__，typing 的 _generic_init_subclass 才能收集参数。
      Value have;
      if (!dict_get_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__orig_bases__"), &have))
        dict_set_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__orig_bases__"), orig_bases_v);
    }
    if (newf != VAL_UNDEF) {
      // 实参 (meta, name, bases, ns) 压在 VM 栈上——跨钩子调用期间栈槽即根
      Value cargs[4] = {v_ptrv(meta), v_ptrv(name), bases_v, dict_v};
      Value cls = pyl_call_kw(vm, newf, cargs, 4, ::pyl::root_arg(vm, hook_kwds_now()));
      Root<Value> lp_cls(RootLocalTag{}, vm, cls);  // __init__ 调用后返回值仍要交给调用方
      scope.pin(cls);  // __init__ 调用期间保活
      if (initf != VAL_UNDEF) {
        Value iargs[4] = {cls, v_ptrv(name), bases_v, dict_v};
        pyl_call_kw(vm, initf, iargs, 4, ::pyl::root_arg(vm, hook_kwds_now()));
      }
      return cls;
    }
    // 只覆盖 __init__：🔴不得重入 pyl_create_class_call
    scope.pin(initf);
    pending_initf = initf;
  }
  // H-47：CPython 建类规则——本类字典定义 __eq__ 但未定义 __hash__ ⇒ 自动置 __hash__=None。
  {
    Value hv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__eq__"), &hv) &&
        !dict_get_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__hash__"), &hv))
      dict_set_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__hash__"), VAL_NONE);
  }
  uint32_t nmros = B()->len;
  // object 根类注入：零基类视作继承 object——自定义类 MRO 尾恒 object（与 prim 类型 mro 尾接配套；显式 class A(object) 走同一通路）
  bool inject_object = (B()->len == 0) && vm.object_type != nullptr;
  if (inject_object) nmros = 1;
  ScratchMem scratch;
  if (nmros > (uint32_t)SCRATCH_MAX_N) pyl_error(vm, EXC_TYPE, "too many base classes");
  // 布局按对齐排序：mros（8）、base_arr（8）、mro_lens（4）
  char* raw =
      (char*)scratch.get(vm, (size_t)nmros * (2 * sizeof(Type*) + sizeof(uint32_t)));
  Type*** mros = nmros ? (Type***)raw : nullptr;
  Type** base_arr = nmros ? (Type**)(raw + (size_t)nmros * sizeof(Type**)) : nullptr;
  uint32_t* mro_lens =
      nmros ? (uint32_t*)(raw + (size_t)nmros * 2 * sizeof(Type*)) : nullptr;
  for (uint32_t i = 0; i < B()->len; i++) {
    Type* b = (Type*)v_ptr(B()->items[i]);
    mros[i] = b->mro;
    mro_lens[i] = b->nmro;
    base_arr[i] = b;  // 基类 Value 需解包后再入 C3
  }
  if (inject_object) {
    mros[0] = vm.object_type->mro;
    mro_lens[0] = vm.object_type->nmro;
    base_arr[0] = vm.object_type;
  }
  uint32_t merged_n = 0;
  Type** merged = c3_merge(vm, mros, mro_lens, nmros, base_arr, nmros, &merged_n);
  // merged 由 alloc_fn 分配，下面 gc_alloc 可能 OOM 异常——普通析构器不会执行，
  // 必须经 CxxGuard 登记到异常清理链。
  struct MergedBuf {
    VM* vm;
    Type** p;
    ~MergedBuf() { if (p) vm->alloc_fn(vm->alloc_ud, p, 0, 0); }
  } mb{&vm, merged};
  scratch.release(vm);  // 三张表已消费完
  if (!merged && nmros > 0)
    pyl_error(vm, EXC_TYPE, "Cannot create a consistent method resolution order (MRO) for class '%s'", name->data);
  // 内建载荷种类：MRO 里的可继承内建类型（dict / list / tuple / set）或已带载荷的脚本基类——实例携带该种内建值。
  uint8_t pk = 0xFF;
  for (uint32_t i = 0; i < merged_n && pk == 0xFF; i++) pk = type_payload_base(vm, merged[i]);
  // 直接基类数组（__bases__）内联在 mro 容量之后；零基类的脚本类记注入的 object（CPython 同）
  uint32_t nb = B()->len ? B()->len : (inject_object ? 1u : 0u);
  Type* t = (Type*)gc_alloc(vm, T_TYPE, sizeof(Type) + ((size_t)merged_n + 1 + nb) * sizeof(Type*));
  type_attr_cache_init(t);
  t->name = name;
  t->dict = D();
  gc_barrier(vm, (GCObject*)t, v_ptrv(t->name));  // 清扫窗口内 Type 为 OLD、name 可为幼年 Str
  gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));  // 同上：清扫窗口内 Type 为 OLD、dict 可为幼年
  t->prim_kind = 0xFF;
  t->meta = meta;  // 元类推导的结果（上面的候选判定）
  gc_barrier(vm, (GCObject*)t, v_ptrv(meta));  // 清扫窗口内 Type 为 OLD、meta 可为幼年非搬 Type
  t->qualname = nullptr;             // 下方确定后再写
  t->bases = nullptr;                // 先空后填（计数最后写——半建窗内 trav 判空化）
  t->nbases = 0;
  t->subclasses_wrefs = nullptr;
  t->tp_flags = 22044;
  t->mro_stamp = 0;
  t->mro_epoch = 0;
  t->hook_epoch = 0;
  t->vm_flags = 0;
  t->payload_kind = pk;  // 0xFF = 无内建载荷
  t->mro = (Type**)((char*)t + sizeof(Type));
  t->mro[0] = t;
  t->nmro = 1;
  for (uint32_t i = 0; i < merged_n; i++) {
    if (merged[i] == t) continue;  // 防重复
    t->mro[t->nmro++] = merged[i];
  }
  // 清扫窗口内 Type 为 OLD：mro 内的幼年非搬 Type 须入记忆集（审计-11 C2）
  if (!gc_is_young_object(vm, (GCObject*)t))
    for (uint32_t i = 0; i < t->nmro; i++)
      gc_barrier(vm, (GCObject*)t, v_ptrv(t->mro[i]));
  if (merged) vm.alloc_fn(vm.alloc_ud, merged, 0, 0);
  merged = nullptr;  // R12：释放后置空（下方还有填充代码，不再是函数尾）
  mb.p = nullptr;    // 清理链属主同步置空，防二次释放
  t->bases = t->mro + (merged_n + 1);
  for (uint32_t i = 0; i < B()->len; i++) t->bases[i] = (Type*)v_ptr(B()->items[i]);
  if (B()->len == 0 && inject_object) t->bases[0] = vm.object_type;
  t->nbases = nb;
  // 同 mro：OLD Type 的直接基类数组（__bases__）持幼年 Type 时须登记
  if (!gc_is_young_object(vm, (GCObject*)t))
    for (uint32_t i = 0; i < t->nbases; i++)
      gc_barrier(vm, (GCObject*)t, v_ptrv(t->bases[i]));
  // 类型标志轮：异常族的用户子类带 BASE_EXC_SUBCLASS 位。
  for (uint32_t i = 0; i < t->nmro; i++) {
    if (t->mro[i]->tp_flags & (1UL << 30)) {  // Py_TPFLAGS_BASE_EXC_SUBCLASS
      t->tp_flags = 1073763848;
      break;
    }
  }
  scope.pin(v_ptrv(t));  // 新类挂根——下方可能跑用户脚本（__init_subclass__、元类钩子）
  // TF_MODEL_LIKE（设计稿 §5.2）：声明式模型类实例直接字典模式（不建 shape）。
  // 判定：基类带位 / 定义了 __getattr__。数据描述符（含 property）不再强制字典：
  // 读写分派先走数据描述符（shape 不写其同名槽），IC 以 mro_stamp/epoch 失效；
  // 实例首次物化（__dict__/动态名）时仍由 pyl_inst_materialize 升级。
  {
    bool model_like = false;
    for (uint32_t i = 1; i < t->nmro && !model_like; i++)
      if (t->mro[i]->vm_flags & TF_MODEL_LIKE) model_like = true;
    if (!model_like && type_find_attr(vm, t, pyl_rstr(vm, RID_GETATTR)) != VAL_UNDEF)
      model_like = true;
    if (model_like) t->vm_flags |= TF_MODEL_LIKE;
  }
  {  // 类体带 __annotate__（PEP 649）：所属对象 = 这个类
    Value af;
    if (dict_get_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__annotate__"), &af) && v_is_ptr(af) &&
        v_ptr(af)->tt == T_FUNCTION)
      pyl_setattr(vm, af, pyl_str_c(vm, "__ann_owner__"), v_ptrv(t));
  }
  if (v_is_ptr(orig_bases_v))  // 替换过基类：原始基类表落类字典（CPython 同；未替换则不设该属性）
    dict_set_str(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__orig_bases__"), orig_bases_v);
  // __class_getitem__ / __init_subclass__
  for (const char* dn : {"__class_getitem__", "__init_subclass__"}) {
    Str* kd = pyl_str_c(vm, dn);
    Value fv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, D()), kd, &fv) && v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
      Wrapper* w = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
      w->kind = W_CLASSMETHOD;
      w->a = fv;
      w->b = VAL_NONE;
      w->c = VAL_NONE;  // gc_alloc 不清零：四槽逐一写全（真类型化轮扩槽）
      w->d = VAL_NONE;
      gc_barrier(vm, (GCObject*)w, w->a);  // 清扫窗口内 Wrapper 为 OLD、fv 可为幼年
      dict_set_str(vm, ::pyl::root_arg(vm, D()), kd, v_ptrv(w));  // 新包装对象到手即写入已挂根的字典，其间无 GC 点
    }
  }
  // __new__：类体里按普通函数定义的，CPython 在建类时自动包成 staticmethod（隐式静态方法：以 cls为首参、访问时不绑定）。
  {
    Str* kn = pyl_str_c(vm, "__new__");
    Value fv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, D()), kn, &fv) && v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
      Wrapper* w = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
      w->kind = W_STATICMETHOD;
      w->a = fv;
      w->b = VAL_NONE;
      w->c = VAL_NONE;  // 同上
      w->d = VAL_NONE;
      gc_barrier(vm, (GCObject*)w, w->a);  // 清扫窗口内 Wrapper 为 OLD、fv 可为幼年
      dict_set_str(vm, ::pyl::root_arg(vm, D()), kn, v_ptrv(w));
    }
    for (uint32_t i = 0; i < t->nmro; i++) {
      Type* b = t->mro[i];
      Value v;
      if (b->dict && dict_get_str(vm, ::pyl::root_arg(vm, b->dict), kn, &v)) {
        if (b != vm.object_type) t->vm_flags |= TF_HAS_NEW;
        break;
      }
    }
  }
  // 限定名槽位（__qualname__）：class 语句经第 4 参传入（编译期算出的 Outer.<locals>.C）
  {
    Value q = arg3_v;
    Root<Value> lpq(RootLocalTag{}, vm, q);  // __qualname__ 从字典取走后只存 C 局部，跨 dict_del 重入须保活
    if (!(v_is_ptr(q) && v_ptr(q)->tt == T_STR)) {
      q = VAL_UNDEF;
      Value qd;
      Str* kqual = pyl_str_c(vm, "__qualname__");
      if (dict_get_str(vm, ::pyl::root_arg(vm, D()), kqual, &qd) && v_is_ptr(qd) && v_ptr(qd)->tt == T_STR) {
        q = qd;
        dict_del_str(vm, ::pyl::root_arg(vm, D()), kqual);  // CPython type.__new__ 同型：取走作槽位，不留在类字典
      }
    }
    t->qualname = (v_is_ptr(q) && v_ptr(q)->tt == T_STR) ? (Str*)v_ptr(q) : name;
    gc_barrier(vm, (GCObject*)t, v_ptrv(t->qualname));  // 清扫窗口内 Type 为 OLD、qualname 可为幼年 Str
    // 类字典缺 __module__ 时补调用方模块名（class 语句的类体首部已带 __module__ = __name__；这里兜住动态建类）。
    Value have;
    Str* kmod = pyl_str_c(vm, "__module__");
    if (!dict_get_str(vm, ::pyl::root_arg(vm, D()), kmod, &have)) {
      Dict* cenv = caller_env(vm);
      Value mn;
      if (cenv && dict_get_str(vm, ::pyl::root_arg(vm, cenv), pyl_str_c(vm, "__name__"), &mn)) dict_set_str(vm, ::pyl::root_arg(vm, D()), kmod, mn);
    }
  }
  // ③ __set_name__：本类字典中定义了 __set_name__ 的值按字典序回调（CPython type_new_set_names 同型）。
  //    只扫本类字典（继承来的不补调）；回调可任意分配/改类字典——先快照名字并把值挂根。
  {
    Str* ksn = pyl_str_c(vm, "__set_name__");
    Root<Value> pcd(vm, v_ptrv(D()));  // 类字典可搬：快照期间每次按根槽重取
    // H-40：名字（类字典键）也在回调可删键后被 GC 回收/复用，必须与值一样挂根槽。
    std::vector<RootScope::Slot> nslots;
    std::vector<RootScope::Slot> vslots;
    for (uint32_t i = 0;; i++) {
      Dict* cd = (Dict*)v_ptr(pcd.get());
      if (!cd->entries || i >= cd->esize) break;
      Entry& e = cd->entries[i];
      if (e.k == VAL_UNDEF || !v_is_ptr(e.v)) continue;
      Value tv = pyl_type_of(vm, e.v);
      if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_TYPE)) continue;
      if (type_find_attr(vm, (Type*)v_ptr(tv), ksn) == VAL_UNDEF) continue;  // 类字典非 generic：无重入
      nslots.push_back(scope.slot(e.k));   // 名字挂根：回调删键后仍保活/更新
      vslots.push_back(scope.slot(e.v));  // 值可搬：回调前按根槽取现地址
    }
    for (size_t i = 0; i < nslots.size(); i++) {
      Value val = scope.get(vslots[i]);  // 值可搬：按根槽取现地址
      Value fn = pyl_lookup_special(vm, val, ksn);
      if (fn == VAL_UNDEF) continue;  // 快照后被改掉（防御）
      Root<Value> pf(vm, fn);
      Value nm = scope.get(nslots[i]);
      Value args[2] = {v_ptrv(t), nm};  // __set_name__(owner, name)；self 已由 special lookup 绑定
      pyl_call(vm, pf.get(), args, 2);  // 异常原样上抛（CPython 3.12 前口径）
    }
  }
  // ② __init_subclass__：沿新类的 MRO（跳过自身）取第一个自带者——隐式类方法，以 (cls, **kwds)调用
  {
    // 类语句经第 5 参传 kwds 字典
    Value kwds_v = kw_v;
    bool from_stmt = false;
    if (!v_is_ptr(kwds_v) && v_is_ptr(arg4_v) && v_ptr(arg4_v)->tt == T_DICT) {
      kwds_v = arg4_v;
      from_stmt = true;
    }
    Root<Value> lpk(RootLocalTag{}, vm, kwds_v);  // 源字典跨键 __hash__/__eq__ 重入：每轮重取
    if (v_is_ptr(kwds_v) && from_stmt) {
      // 类语句形态：建一份不含 metaclass 的副本（原字典是用户可见的实参对象，不就地改）
      Value mk;
      if (dict_get_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(kwds_v)), pyl_str_c(vm, "metaclass"), &mk)) {
        Root<Dict> rcopy(vm, pyl_new_dict(vm));
        for (uint32_t i = 0; i < ((Dict*)v_ptr(kwds_v))->esize; i++) {
          Dict* src = (Dict*)v_ptr(kwds_v);  // 同 hook_kwds 拷贝：自定义键的 __hash__/__eq__ 可清空/改写源字典
          if (!src->entries) break;
          if (src->entries[i].k == VAL_UNDEF) continue;
          Value k = src->entries[i].k, vv = src->entries[i].v;
          Root<Value> pk(vm, k);
          Root<Value> pv(vm, vv);
          dict_set(vm, ::pyl::root_arg(vm, rcopy.get()), k, vv);
        }
        dict_del_str(vm, ::pyl::root_arg(vm, rcopy.get()), pyl_str_c(vm, "metaclass"));
        kwds_v = rcopy->elive ? v_ptrv(rcopy.get()) : VAL_NONE;
      }
    }
    if (v_is_ptr(kwds_v) && !((Dict*)v_ptr(kwds_v))->elive) kwds_v = VAL_NONE;  // 空字典视同无关键字参数
    Str* kisc = pyl_str_c(vm, "__init_subclass__");
    Value fn = VAL_UNDEF;
    for (uint32_t i = 1; i < t->nmro && fn == VAL_UNDEF; i++) {
      Type* b = t->mro[i];
      Value v;
      if (b->dict && dict_get_str(vm, ::pyl::root_arg(vm, b->dict), kisc, &v)) fn = v;
    }
    if (fn == VAL_UNDEF) {
      if (v_is_ptr(kwds_v))  // 文案里的类名用限定名（CPython 同）
        pyl_error(vm, EXC_TYPE, "%s.__init_subclass__() takes no keyword arguments",
                  t->qualname ? t->qualname->data : name->data);
    } else {
      if (v_is_ptr(fn) && v_ptr(fn)->tt == T_WRAPPER) fn = ((Wrapper*)v_ptr(fn))->a;  // classmethod：显式传 cls
      Value cv = v_ptrv(t);  // t 已在 scope 里挂根；钩子返回值到手即弃，其间无 GC 点
      pyl_call_kw(vm, fn, &cv, 1,
                  ::pyl::root_arg(vm, v_is_ptr(kwds_v) ? (Dict*)v_ptr(kwds_v) : (Dict*)nullptr));
    }
  }
  if (pending_initf != VAL_UNDEF) {
    Value iargs[4] = {v_ptrv(t), v_ptrv(name), bases_v, dict_v};
    pyl_call_kw(vm, pending_initf, iargs, 4, ::pyl::root_arg(vm, hook_kwds_now()));
  }
  // 子类登记：钩子全部成功后写入各直接基类的弱引用表——半成品废类（__init_subclass__/元类 __init__ 抛错）不进表
  for (uint32_t i = 0; i < t->nbases; i++) register_subclass(vm, t->bases[i], t);
  vm.type_dict_epoch++;
  // 回收交给 CALL handler 的 gc_check（t 自 scope.keep 起已挂根，上面的脚本调用期间不会被回收）
  return v_ptrv(t);
}

// 编译器辅助 natives：__extend(list, iter) / __merge(dict, dict) / __unpack(iter, n) → tuple
static Value n_extend(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "__extend expects list");
  List* l = (List*)v_ptr(ARG(0));
  if (v_is_ptr(ARG(1)) && (v_ptr(ARG(1))->tt == T_LIST || v_ptr(ARG(1))->tt == T_TUPLE)) {
    list_extend_bulk(vm, l, ARG(1));
    return VAL_NONE;
  }
  // it/out 仅 C 局部持有，跨 pyl_iternext 重入（__next__ 内的 gc_check）——IterGuard双根（next 刷新元素槽）。
  Value lv = ARG(0);
  Root<Value> lpl(RootLocalTag{}, vm, lv);
  IterGuard ig(vm, ARG(1));
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, (List*)v_ptr(lv), out);
  }
  return VAL_NONE;
}
static Value n_merge(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  // mappingproxy（类 __dict__ 视图）可作 ** 展开源：按底层字典（CPython 的 ** 收任意映射）
  Value dst_v = ARG(0);
  Root<Value> lpd(RootLocalTag{}, vm, dst_v);  // 目标/源都可能被键 __hash__ 重入搬迁：每轮重取
  Value src_v = ARG(1);
  if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_MAPPINGPROXY)
    src_v = v_ptrv(((MappingProxy*)v_ptr(src_v))->d);
  src_v = pyl_payload(vm, src_v, PK_DICT);  // dict 子类实例：按载荷（实例留在实参槽上保活）
  if (!(v_is_ptr(dst_v) && v_ptr(dst_v)->tt == T_DICT) ||
      !(v_is_ptr(src_v) && v_ptr(src_v)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "__merge expects dicts");
  Root<Value> lps(RootLocalTag{}, vm, src_v);
  for (uint32_t i = 0; i < ((Dict*)v_ptr(src_v))->esize; i++) {
    Dict* src = (Dict*)v_ptr(src_v);
    if (src->entries[i].k == VAL_UNDEF) continue;
    // 键、值先按位拷出并钉住：dict_set 跑键的 __hash__ / __eq__ 期间，源字典里的这个条目可能被用户代码删掉（同 m_dict_update）
    Value k = src->entries[i].k, v = src->entries[i].v;
    Root<Value> pk(vm, k);
    Root<Value> pv(vm, v);
    dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(dst_v)), k, v);
  }
  return VAL_NONE;
}
static Value n_unpack(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  int64_t n;
  if (!v_as_int64(vm, ARG(1), &n) || n < 0 || n > 255)
    pyl_error(vm, EXC_TYPE, "invalid unpack count");
  Root<List> l(vm, pyl_new_list(vm));  // 构造窗：迭代源可为生成器/实例
  IterGuard ig(vm, ARG(0));
  Value out;
  while (true) {
    if (!ig.next(&out) || l->size > (uint32_t)n + 1) break;
    list_push(vm, l, out);
  }
  if ((int64_t)l->size != n) {
    if ((int64_t)l->size > n) pyl_error(vm, EXC_VALUE, "too many values to unpack (expected %lld)", (long long)n);
    pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected %lld, got %u)", (long long)n, l->size);
  }
  Value tv = v_ptrv(pyl_new_tuple(vm, l->items, l->size));
  return tv;
}

// __unpack_ex__(src, before, after) → (head_tuple, mid_list, tail_tuple)：a, *b, c = ...
static Value n_unpack_ex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  int64_t before, after;
  if (!v_as_int64(vm, ARG(1), &before) || !v_as_int64(vm, ARG(2), &after) ||
      before < 0 || after < 0 || before > 255 || after > 255 || before + after > 255)
    pyl_error(vm, EXC_TYPE, "invalid unpack counts");
  Root<List> l(vm, pyl_new_list(vm));  // 构造窗：迭代源可为生成器/实例
  IterGuard ig(vm, ARG(0));
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  // unpin 后移：head/tail 建 tuple 前l->items 仍被读——撤钉过早
  if ((int64_t)l->size < before + after)
    pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected at least %lld, got %u)",
              (long long)(before + after), l->size);
  List* mid = pyl_new_list(vm);
  for (int64_t i = before; i < (int64_t)l->size - after; i++)
    list_push(vm, mid, l->items[i]);
  Tuple* head = pyl_new_tuple(vm, l->items, (uint32_t)before);
  Tuple* tail = pyl_new_tuple(vm, l->items + l->size - after, (uint32_t)after);  // ctor 窗会收走 head
  Value parts[3] = {v_ptrv(head), v_ptrv(mid), v_ptrv(tail)};
  Value r = v_ptrv(pyl_new_tuple(vm, parts, 3));
  return r;
}

// __import_star__(name)：from x import * —— 模块 globals 并入调用方 env（跳过 '_' 前缀）
static Value n_import_star(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__import_star__ expects module name");
  RootScope scope(vm);
  // 相对名新建产物无根——跨 pyl_import_module 的脚本执行保活
  Value rnamev = v_ptrv(pyl_resolve_import(vm, (Str*)v_ptr(ARG(0))));
  Root<Value> lp_rname(RootLocalTag{}, vm, rnamev);
  Module* m = pyl_import_module(vm, (Str*)v_ptr(rnamev));
  CallInfo* ci = vm.co->ci;
  if (!ci || !ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION)
    return VAL_NONE;
  Function* fn = (Function*)v_ptr(*ci->func);
  if (fn->nupvals < 1) return VAL_NONE;
  Value envv = *fn->upvals[0]->slot;
  if (!(v_is_ptr(envv) && v_ptr(envv)->tt == T_DICT)) return VAL_NONE;
  Root<Value> lpenv(RootLocalTag{}, vm, envv);  // __all__ 迭代/pyl_getattr/dict_set 可重入搬迁：env 随槽更新
  Dict* src = m->globals;
  scope.pin(v_ptrv(m));
  Value allv;
  // pyl_str_c 可分配搬迁：字典指针在取名之后再取（Module 非移动，m->globals 恒为现态）
  Str* all_name = pyl_str_c(vm, "__all__");
  src = m->globals;
  if (dict_get_str(vm, ::pyl::root_arg(vm, src), all_name, &allv)) {
    IterGuard ig(vm, allv);
    Value item;
    while (true) {
      if (!ig.next(&item)) break;
      if (!(v_is_ptr(item) && v_ptr(item)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "Item in %s.__all__ must be str, not %s",
                  m->name ? m->name->data : "module", pyl_type_name(vm, item));
      Str* k = (Str*)v_ptr(item);
      Root<Value> pk(vm, item);
      Value vv = pyl_getattr(vm, v_ptrv(m), k);
      dict_set_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(envv)), k, vv);  // 迭代/getattr 后 env 必须重取
    }
    return VAL_NONE;
  }
  for (uint32_t i = 0;; i++) {  // nogc: 每轮只调 dict_set（键恒为 str，不跑用户代码），本轮不产出对象
    src = m->globals;  // 上轮 dict_set_str（generic env 的键 __eq__）可重入搬迁：每轮重取
    if (i >= src->esize) break;
    Value kv = src->entries[i].k, vv = src->entries[i].v;  // 先按位拷出，再判型
    if (kv == VAL_UNDEF) continue;
    // 键必须是字符串：模块字典可被 vars(m)[1] = 2 改出非 str 键，此前直接强转 Str* 再读 k->len——把 int 1 的位型当指针解引用，段错误。
    if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "Key in %s.__dict__ must be str, not %s",
                m->name ? m->name->data : "module", pyl_type_name(vm, kv));
    Str* k = (Str*)v_ptr(kv);
    if (k->len == 0 || k->data[0] == '_') continue;
    dict_set_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(envv)), k, vv);
  }
  return VAL_NONE;
}

// functools.reduce：f, iterable[, initializer]
Value n_reduce(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  RootScope scope(vm);
  // 先建迭代器（可跑 __iter__/搬迁 GC），再从实参槽取 f/initializer——提前缓存的裸 Value
  // 会指向 from-space 旧地址。
  RootScope::Slot sit = scope.slot(pyl_getiter(vm, ARG(1)));
  Value f = ARG(0);
  Value acc = VAL_NONE;
  bool has_acc = false;
  if (nargs >= 3) { acc = ARG(2); has_acc = true; }
  RootScope::Slot sf = scope.slot(f);  // f 也可搬（函数/可调用对象）；iternext 后从槽重取
  RootScope::Slot pin_acc = scope.slot(has_acc ? acc : VAL_NONE);  // 累加器槽：换值不换槽
  while (true) {
    Value v;
    if (!pyl_iternext(vm, scope.get(sit), &v)) break;
    if (!has_acc) { acc = v; has_acc = true; scope.set(pin_acc, acc); continue; }
    Value cur = scope.get(pin_acc);  // iternext 可能搬迁累加器
    Value args2[2] = {cur, v};
    acc = pyl_call(vm, scope.get(sf), args2, 2);
    scope.set(pin_acc, acc);
  }
  if (!has_acc) pyl_error(vm, EXC_TYPE, "reduce() of empty iterable with no initial value");
  return scope.get(pin_acc);
}

static Value n_delitem(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 2);
  pyl_delitem(vm, ARG(0), ARG(1));
  return VAL_NONE;
}

// __delglobal__(name)
static Value n_delglobal(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__delglobal__ expects str");
  CallInfo* ci = vm.co->ci;
  if (!ci || !ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION)
    return VAL_NONE;
  Function* fn = (Function*)v_ptr(*ci->func);
  if (fn->nupvals < 1) return VAL_NONE;
  Value envv = *fn->upvals[0]->slot;
  if (v_is_ptr(envv) && v_ptr(envv)->tt == T_DICT) {
    Str* nm = (Str*)v_ptr(ARG(0));
    if (!dict_del_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(envv)), nm))
      pyl_error(vm, EXC_NAME, "name '%s' is not defined", nm->data);  // CPython del 缺失即 NameError
  }
  return VAL_NONE;
}

// ---------------- 迭代类内置 ----
static Value n_sorted(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NARGC(nargs, 1);
  Root<List> l(vm, pyl_new_list(vm));  // 迭代源可为生成器：跨 resume 挂根
  // kw 由调用方（precall/TAILCALL 的 Root<Value>）保活，但本函数内是裸 Dict*：迭代源可跑用户
  // __iter__/__next__ 触发 minor，dict 被复制后旧地址即悬垂。跨迭代一律从根槽重取。
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  // 迭代器+当前元素双根：迭代器（容器源会现造 T_ITER / 脚本 __iter__ 亦现造）与当前元素在 next 之后可能仅存 C 局部
  IterGuard ig(vm, ARG(0));
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  // l 仍钉着跨 sort 方法查找与调用（pyl_getattr 可分配、pyl_call_kw 跑用户代码）
  Value sortm = pyl_getattr(vm, v_ptrv(l), pyl_str_c(vm, "sort"));
  pyl_call_kw(vm, sortm, nullptr, 0, KW());
  return v_ptrv(l);
}
// _count_elements(mapping, iterable)：脚本层逐元素 `d[x] = d.get(x,0)+1`是 1 次方法解析 + 2 次哈希查找
Value n_count_elements(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {  // 非 static：stdlib.cpp 挂 _collections
  NARGC(nargs, 2);
  Value mv = ARG(0);
  if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_DICT)
    pyl_error(vm, EXC_TYPE, "_count_elements: mapping must be a dict");
  Dict* mp = (Dict*)v_ptr(mv);
  Root<Dict> pm(vm, mp);            // dict 跨迭代（元素 __hash__/__eq__ 可重入）挂根
  RootScope scope(vm);
  RootScope::Slot pin = scope.slot(VAL_NONE);  // 累加产物槽（pyl_arith 可分配）
  IterGuard ig(vm, ARG(1));            // 迭代器 + 当前元素双根（元素 __hash__ 可分配）
  Value k;
  while (true) {
    if (!ig.next(&k)) break;
    Root<Value> lpk(RootLocalTag{}, vm, k);  // dict_get 的用户 __hash__/__eq__ 可搬迁键：后续从槽重取
    Value cur;
    if (dict_get(vm, ::pyl::root_arg(vm, pm), k, &cur)) {   // 1 次哈希探询
      Value kk = lpk.get();
      // int 计数快路径：str/int 键不会重入脚本；一次 find 后原地写 entry（通用路径仍需两次
      // 探测——pyl_arith 的用户 __add__ 可能 rehash/删键，不能合并）。
      bool simple_key = v_is_int(kk) || (v_is_ptr(kk) && v_ptr(kk)->tt == T_STR);
      if (simple_key && v_is_int(cur) && v_int(cur) < INT64_MAX) {
        int32_t ei = dict_find_index(vm, ::pyl::root_arg(vm, pm), kk);
        if (ei >= 0) {
          pm->entries[ei].v = pyl_int(vm, v_int(cur) + 1);
          pm->version++;  // 内容变更：IC 失效
          gc_barrier(vm, (GCObject*)pm.get(), pm->entries[ei].v);
          continue;
        }
      }
      scope.set(pin, pyl_arith(vm, OP_ADD, cur, v_int48(1)));  // 值可能是任何数（mapping 累计形态）
      dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), scope.get(pin));
    } else {
      dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), v_int48(1));  // 缺失直接放 1（CPython 缓存 fast_int 1 同义）
    }
  }
  return v_ptrv(pm.get());  // 返回根槽真相：迭代中键的 __hash__/__eq__ 可搬迁该 dict
}
// reversed：定宽内建序列（list/tuple/bytes/bytearray）返回**惰性**反向迭代器（下标从 len-1 递减，每次 O(1)）
static Value n_reversed(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Value src = ARG(0);
  int64_t len = -1;
  if (v_is_ptr(src)) {
    GCObject* o = v_ptr(src);
    switch (o->tt) {
      case T_LIST:      len = (int64_t)((List*)o)->size; break;
      case T_TUPLE:     len = (int64_t)((Tuple*)o)->len; break;
      case T_BYTES:     len = (int64_t)((Bytes*)o)->len; break;
      case T_BYTEARRAY: len = (int64_t)((ByteArray*)o)->size; break;
      case T_RANGE: {  // 惰性：不物化（range 元素数可到 2^64；超 int64 用 kind7 惰性倒数）
        Range* r = (Range*)o;
        __int128 span = r->step > 0 ? (__int128)r->stop - r->start
                                    : (__int128)r->start - r->stop;
        if (span <= 0) {
          len = 0;
        } else {
          __int128 d = r->step > 0 ? (__int128)r->step : -(__int128)r->step;
          __int128 cnt = (span + d - 1) / d;
          if (cnt <= (__int128)INT64_MAX) {
            len = (int64_t)cnt;
          } else {
            __int128 last = (__int128)r->start + (__int128)r->step * (cnt - 1);
            RootScope s(vm);
            s.pin(src);
            return nat_make(vm, 7, 0, VAL_NONE, VAL_NONE, 1, &src, (int64_t)last);
          }
        }
        break;
      }
      default: break;
    }
  }
  if (len >= 0) {
    RootScope s(vm);  // keepin: nat_make 内的 gc_alloc 可触发 GC（分配补救/周期性），
                      // 分类器视 gc_alloc 为不重入故判"无 GC 点"，但 src 是栈上实参之外唯一的活引用——保住才能跨分配
    s.pin(src);  // 序列跨 gc_alloc 挂根
    return nat_make(vm, 6, 0, VAL_NONE, VAL_NONE, 1, &src, len - 1);
  }
  Root<List> l(vm, pyl_new_list(vm));  // 迭代源可为生成器：跨 resume 挂根
  IterGuard ig(vm, src);  // 同 n_sorted：迭代器+当前元素双根
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  if (l->size > 1) {  // 空表 j=size-1 会无符号下溢
    for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
      Value t = l->items[i];
      l->items[i] = l->items[j];
      l->items[j] = t;
    }
    gc_barrier_holder(vm, (GCObject*)l.get());  // 元素重排：全块标脏
  }
  return v_ptrv(l);
}
// enumerate：返回**惰性**迭代器，产出与 CPython 同型（(index, value) 元组）。
static Value n_enumerate(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NARGC(nargs, 1);
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "enumerate() takes at most 2 arguments (%d given)", nargs);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  int64_t start = 0;
  bool have_sv = nargs >= 2;
  Value sv = nargs >= 2 ? ARG(1) : VAL_NONE;
  Root<Value> lpsv(RootLocalTag{}, vm, sv);  // kw 查询可重入搬迁：位置实参随 Root<Value> 更新（H24）
  if (KW()) {
    Value kv = VAL_UNDEF;
    Root<Value> lpkv(RootLocalTag{}, vm, kv);
    Str* skey = pyl_str_c(vm, "start");
    bool kw_start = dict_get_str(vm, ::pyl::root_arg(vm, KW()), skey, &kv);
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      if (!str_eq((Str*)v_ptr(kk), pyl_str_c(vm, "start")))
        pyl_error(vm, EXC_TYPE, "enumerate() got an unexpected keyword argument '%s'",
                  ((Str*)v_ptr(kk))->data);
    }
    if (kw_start) {
      if (have_sv) pyl_error(vm, EXC_TYPE, "enumerate() got multiple values for argument 'start'");
      sv = kv;
      have_sv = true;
    }
  }
  if (have_sv && !v_as_int64(vm, sv, &start))
    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
              pyl_type_name(vm, sv));
  RootScope s(vm);
  Value it = pyl_getiter(vm, ARG(0));
  s.pin(it);  // getiter 可跑用户 __iter__——建 NatIter 前先挂根
  return nat_make(vm, 5, 0, VAL_NONE, VAL_NONE, 1, &it, start);
}
// min/max 共体：补 key=（按键比较、返回原值）与 default=（仅单可迭代形参——空序列返回之；多参形参给了报 TypeError）。
static Value minmax_impl(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, bool is_max) {
  const char* fname = is_max ? "max" : "min";
  if (nargs == 0) pyl_error(vm, EXC_TYPE, "%s expected at least 1 argument", fname);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  RootScope scope(vm);
  Value keyf = VAL_NONE;
  Root<Value> lpkeyf(RootLocalTag{}, vm, keyf);  // key 回调/迭代搬迁后自动更新（kw 查询前就建根）
  RootScope::Slot pin_def = scope.slot(VAL_NONE);  // default：getiter/iternext 后仍要返回
  bool has_def = false;
  if (KW()) {
    Value v;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "key"), &v)) keyf = v;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "default"), &v)) {
      scope.set(pin_def, v);
      has_def = true;
    }
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "key")) || str_eq(kn, pyl_str_c(vm, "default"))))
        pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'", fname, kn->data);
    }
  }
  bool has_key = keyf != VAL_NONE;
  RootScope::Slot pin_best = scope.slot(VAL_NONE);  // 当前最优槽：换值不换槽
  RootScope::Slot pin_kbest = scope.slot(VAL_NONE); // 最优的键（无 key 时即 best）
  RootScope::Slot pin_v = scope.slot(VAL_NONE);     // 当前元素槽：跨 pyl_cmp / key 调用重入保活
  RootScope::Slot pin_kv = scope.slot(VAL_NONE);    // 当前元素的键（key 调用的产物）
  Value best, v, kv;
  if (nargs == 1) {  // 单可迭代参数
    Value it = pyl_getiter(vm, ARG(0));
    Root<Value> lpit(RootLocalTag{}, vm, it);  // 迭代器跨 __lt__/key 重入自动更新
    if (!pyl_iternext(vm, it, &best)) {
      if (has_def) return scope.get(pin_def);  // getiter 可能已搬走 default
      pyl_error(vm, EXC_VALUE, "%s() arg is an empty sequence", fname);
    }
    scope.set(pin_best, best);
    scope.set(pin_kbest, has_key ? pyl_call(vm, keyf, &best, 1) : best);
    while (true) {
      if (!pyl_iternext(vm, it, &v)) break;
      scope.set(pin_v, v);
      kv = has_key ? pyl_call(vm, keyf, &v, 1) : v;
      scope.set(pin_kv, kv);
      // 严格比较：pyl_cmp 对 NaN 返回 2（无序）
      int c = pyl_cmp(vm, kv, scope.get(pin_kbest));
      if (is_max ? c == 1 : c == -1) {
        // pyl_cmp（用户 __lt__）可能触发搬迁：最优元素/键从根槽重取
        scope.set(pin_best, scope.get(pin_v));
        scope.set(pin_kbest, scope.get(pin_kv));
      }
    }
    return scope.get(pin_best);
  }
  if (has_def)
    pyl_error(vm, EXC_TYPE, "Cannot specify a default for %s() with multiple positional arguments", fname);
  best = ARG(0);
  scope.set(pin_best, best);
  scope.set(pin_kbest, has_key ? pyl_call(vm, keyf, &best, 1) : best);
  for (int i = 1; i < nargs; i++) {
    v = ARG(i);
    scope.set(pin_v, v);
    kv = has_key ? pyl_call(vm, keyf, &v, 1) : v;
    scope.set(pin_kv, kv);
    int c = pyl_cmp(vm, kv, scope.get(pin_kbest));  // nogc: 每轮只产出比较结果，跨轮值在槽里
    if (is_max ? c == 1 : c == -1) {
      scope.set(pin_best, scope.get(pin_v));
      scope.set(pin_kbest, scope.get(pin_kv));
    }
  }
  return scope.get(pin_best);
}
static Value n_min(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return minmax_impl(vm, args_base, nargs, kw, false);
}
static Value n_max(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return minmax_impl(vm, args_base, nargs, kw, true);
}

static Value n_sum(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NARGC(nargs, 1);
  RootScope scope(vm);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value it = pyl_getiter(vm, ARG(0)), v;
  Root<Value> lpit(RootLocalTag{}, vm, it);  // 迭代器跨元素运算重入自动更新
  // acc 必须压在 getiter 之后取：__iter__ 可触发搬迁 GC，之前缓存的 ARG(1) 会成旧地址。
  Value acc = nargs >= 2 ? ARG(1) : v_int48(0);
  Root<Value> lpacc(RootLocalTag{}, vm, acc);  // kw 查询可重入搬迁：位置实参/累加器随 Root<Value> 更新（H24）
  if (KW()) {
    Value kv = VAL_UNDEF;
    Root<Value> lpkv(RootLocalTag{}, vm, kv);
    Str* skey = pyl_str_c(vm, "start");
    bool kw_start = dict_get_str(vm, ::pyl::root_arg(vm, KW()), skey, &kv);
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      if (!str_eq((Str*)v_ptr(kk), pyl_str_c(vm, "start")))
        pyl_error(vm, EXC_TYPE, "sum() got an unexpected keyword argument '%s'",
                  ((Str*)v_ptr(kk))->data);
    }
    if (kw_start) {
      if (nargs >= 2) pyl_error(vm, EXC_TYPE, "sum() got multiple values for argument 'start'");
      acc = kv;
    }
  }
  RootScope::Slot pin_acc = scope.slot(acc);  // 累加器槽：换值不换槽
  int mode = v_is_int(acc) ? 1 : (v_is_double(acc) ? 2 : 0);
  __int128 is = mode == 1 ? v_int(acc) : 0;
  double hi = mode == 2 ? v_dbl(acc) : 0.0, lo = 0.0;  // CompensatedSum：hi 累加值、lo 丢失低位补偿
  while (true) {
    if (!pyl_iternext(vm, it, &v)) break;
    bool from_int = false;  // 本轮由整数快路径回落（CPython：其后结果若已是 float，接续浮点补偿路径）
    if (mode == 1) {
      __int128 b;
      if (v_is_int(v)) b = v_int(v);
      else if (v == VAL_TRUE) b = 1;
      else if (v == VAL_FALSE) b = 0;
      else b = 0, mode = 0;  // 异类元素
      __int128 ns = is + b;
      if (mode == 1 && !i_fits48((int64_t)ns)) mode = 0;  // 越界：is 仍是 int48，交 pyl_arith 晋升
      else if (mode == 1) { is = ns; continue; }
      acc = v_int48((int64_t)is);
      scope.set(pin_acc, acc);
      from_int = true;
    } else if (mode == 2) {
      double x;
      if (v_is_double(v)) x = v_dbl(v);
      else if (v_is_int(v)) x = (double)v_int(v);
      else if (v == VAL_TRUE) x = 1.0;
      else if (v == VAL_FALSE) x = 0.0;
      else if (v_is_bigint(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64))
        x = v_as_double(vm, v);  // CPython PyLong_Check：整数一律转 double 入补偿累加（超界抛 OverflowError）
      else x = 0.0, mode = 0;  // 其它类型：回落通用（pyl_arith 做运算符分派）
      if (mode == 2) {
        double t = hi + x;  // cs_add（Neumaier）：大者减和加小者，得丢失的低位
        lo += (fabs(hi) >= fabs(x)) ? (hi - t) + x : (x - t) + hi;
        hi = t;
        continue;
      }
      // cs_to_double：补偿非零且有限才并回（NaN/inf 不污染结果）
      acc = v_dblv((lo != 0.0 && std::isfinite(lo)) ? hi + lo : hi);
      scope.set(pin_acc, acc);
    }
    acc = pyl_arith(vm, OP_ADD, scope.get(pin_acc), v);  // iternext 可能搬迁累加器
    scope.set(pin_acc, acc);
    // CPython builtin_sum 的两个快路径是顺序的两段
    if (from_int && v_is_double(acc)) {
      mode = 2;
      hi = v_dbl(acc);
      lo = 0.0;
    }
  }
  if (mode == 1) return v_int48((int64_t)is);  // 恒在 int48 域内
  if (mode == 2) return v_dblv((lo != 0.0 && std::isfinite(lo)) ? hi + lo : hi);
  // 通用路径：收尾那次 pyl_iternext 抛 StopIteration 前会跑 GC，acc 局部可能已陈旧
  return scope.get(pin_acc);
}
static Value n_any(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  RootScope scope(vm);
  Value it = pyl_getiter(vm, ARG(0)), v;
  Root<Value> lpit(RootLocalTag{}, vm, it);
  while (true) {
    if (!pyl_iternext(vm, it, &v)) break;
    if (pyl_truthy(vm, v)) return VAL_TRUE;
  }
  return VAL_FALSE;
}
static Value n_all(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  RootScope scope(vm);
  Value it = pyl_getiter(vm, ARG(0)), v;
  Root<Value> lpit(RootLocalTag{}, vm, it);
  while (true) {
    if (!pyl_iternext(vm, it, &v)) break;
    if (!pyl_truthy(vm, v)) return VAL_FALSE;
  }
  return VAL_TRUE;
}
static Value n_zip(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  bool strict = false;
  // kw 由调用方保活但本函数持裸 Dict*：strict 的真值判定可跑 __bool__（搬迁 GC），
  // 之后继续按旧 kw->entries 遍历即悬垂。跨判定从根槽重取。
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  if (KW() && KW()->esize) {
    for (uint32_t i = 0; i < KW()->esize; i++) {  // nogc: 键/值只读名与真值，不入新容器
      Value k, kv;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        k = kwc->entries[i].k;
        kv = kwc->entries[i].v;
      }
      if (k == VAL_UNDEF) continue;
      if (v_is_ptr(k) && v_ptr(k)->tt == T_STR && str_eq((Str*)v_ptr(k), pyl_str_c(vm, "strict"))) {
        strict = pyl_truthy(vm, kv);  // 非常规真值对象走 __bool__（CPython PyObject_IsTrue 同型）
      } else {
        Str* sn = v_is_ptr(k) && v_ptr(k)->tt == T_STR ? (Str*)v_ptr(k) : nullptr;
        pyl_error(vm, EXC_TYPE, "zip() got an unexpected keyword argument '%.*s'",
                  sn ? (int)sn->len : 1, sn ? sn->data : "?");
      }
    }
  }
  if (nargs > SCRATCH_MAX_N) pyl_error(vm, EXC_TYPE, "zip() too many iterables");
  ScratchMem isc;
  const size_t nit = (size_t)nargs;
  void* zmem = nit ? isc.get(vm, nit * sizeof(Value) + nit * sizeof(uint32_t)) : nullptr;
  Value* iters = (Value*)zmem;
  uint32_t* zslots = (uint32_t*)((char*)zmem + nit * sizeof(Value));
  RootScope s(vm);
  for (int i = 0; i < nargs; i++) {  // 后位 __iter__ 可搬迁先建迭代器：根槽存真相
    iters[i] = pyl_getiter(vm, ARG(i));
    zslots[i] = s.slot(iters[i]).idx;
  }
  for (int i = 0; i < nargs; i++) iters[i] = s.get(RootScope::Slot{zslots[i]});  // 重取
  Value r = nat_make(vm, 3, strict ? 1 : 0, VAL_NONE, VAL_NONE, nargs, iters);
  isc.release(vm);
  return r;
}

// super([cls[, obj]])：零参/单参/两参
static Value n_super(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Type* cls = nullptr;
  Value obj = VAL_NONE;
  Value bind = VAL_UNDEF;      // 经本代理取到的方法绑定到谁；VAL_UNDEF = 绑定到 obj（常规）
  if (nargs >= 2) {
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE))
      pyl_error(vm, EXC_TYPE, "super() argument 1 must be a class");
    cls = (Type*)v_ptr(ARG(0));
    obj = ARG(1);
  } else {
    bool explicit_cls = false;
    if (nargs == 1) {
      if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "super() argument 1 must be a class");
      cls = (Type*)v_ptr(ARG(0));
      explicit_cls = true;
    }
    // 零参/单参：当前帧首参 self（实例）或 cls（类）；零参时起点类 = 持有当前执行函数的类
    CallInfo* ci = vm.co->ci;
    Value self = ci->base ? ci->base[0] : VAL_NONE;
    Type* t = nullptr;          // 第一搜索范围：首参的类型（实例的类型 / 首参类自己）
    Type* t2 = nullptr;         // 第二搜索范围：首参的元类（仅首参是类时有）
    if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) t = ((Instance*)v_ptr(self))->type;
    else if (v_is_ptr(self) && v_ptr(self)->tt == T_TYPE) {
      t = (Type*)v_ptr(self);
      t2 = t->meta ? t->meta : vm.prim_types[PK_TYPE];
    } else if (!explicit_cls) {
      pyl_error(vm, EXC_RUNTIME, "super(): no self in current frame (use super(Cls, obj))");
    }
    Str* mname = (ci->proto && ci->proto->name) ? ci->proto->name : nullptr;
    if (t) {
      obj = self;
      if (explicit_cls) {
        auto in_mro = [](Type* scope, Type* target) -> bool {
          for (uint32_t i = 0; i < scope->nmro; i++)
            if (scope->mro[i] == target) return true;
          return false;
        };
        if (!in_mro(t, cls) && t2 && in_mro(t2, cls)) {
          obj = v_ptrv(t2);
          if (mname && !str_eq(mname, pyl_str_c(vm, "__new__"))) bind = self;
        }
      } else {
        Value curfn = ci->func ? *ci->func : VAL_NONE;  // 当前执行 Function
        cls = t;  // 回退
        // 在 scope 的 MRO 上找"字典里以 mname 存着 curfn"的类。
        auto holder = [&](Type* scope) -> Type* {
          if (!(mname && v_is_ptr(curfn) && v_ptr(curfn)->tt == T_FUNCTION)) return nullptr;
          for (uint32_t i = 0; i < scope->nmro; i++) {
            Dict* d = scope->mro[i]->dict;
            Value v;
            if (d && dict_get_str(vm, ::pyl::root_arg(vm, d), mname, &v)) {
              bool same = v == curfn;
              if (!same && v_is_ptr(v) && v_ptr(v)->tt == T_WRAPPER) same = ((Wrapper*)v_ptr(v))->a == curfn;
              if (same) return scope->mro[i];
            }
          }
          return nullptr;
        };
        Type* h = holder(t);
        if (h) {
          cls = h;                 // 定义在首参类（或其基类）里：obj = 首参（__new__(cls) / classmethod）
        } else if (t2 && (h = holder(t2))) {
          // 定义在首参的元类 M 里：obj = M 本身
          cls = h;
          obj = v_ptrv(t2);
          if (mname && !str_eq(mname, pyl_str_c(vm, "__new__"))) bind = self;
        }
      }
    }
  }
  Super* sp = (Super*)gc_alloc(vm, T_SUPER, sizeof(Super));  // gc_alloc 不清零：字段逐一初始化
  sp->cls = cls;
  sp->obj = obj;
  sp->bind = bind;
  // Super 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：cls/obj/bind 可为幼年引用（审计-11 C2）
  gc_barrier(vm, (GCObject*)sp, v_ptrv(sp->cls));
  gc_barrier(vm, (GCObject*)sp, sp->obj);
  gc_barrier(vm, (GCObject*)sp, sp->bind);
  return v_ptrv(sp);
}

// ---------------- 反射与动态执行内建 ----
// dir / globals / vars / ascii / assert_ / compile / eval / exec。

// 当前脚本调用方的模块 env dict。
static Dict* caller_env(VM& vm) {
  for (CallInfo* ci = vm.co->ci; ci; ci = ci->prev) {
    if (!ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION) continue;
    Function* fn = (Function*)v_ptr(*ci->func);
    if (fn->nupvals < 1 || !fn->upvals[0]) continue;
    Value ev = *fn->upvals[0]->slot;
    if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT) return (Dict*)v_ptr(ev);
  }
  return nullptr;
}

static Value n_globals(VM& vm, uint32_t, int nargs, Handle<Dict>) {
  NARGC(nargs, 0);
  Dict* env = caller_env(vm);
  if (!env) pyl_error(vm, EXC_RUNTIME, "globals(): no module environment in scope");
  return v_ptrv(env);
}

// vars([obj])：无参≡globals
static Value n_vars(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs == 0) {
    Dict* env = caller_env(vm);
    if (!env) pyl_error(vm, EXC_RUNTIME, "vars(): no module environment in scope");
    return v_ptrv(env);
  }
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "vars() takes at most 1 argument");
  Value v = ARG(0);
  if (v_is_ptr(v)) {
    GCObject* o = v_ptr(v);
    if (o->tt == T_INSTANCE) {
      // 经正常属性协议取 __dict__：尊重实例/类的 __getattribute__ 与 __dict__ 覆盖
      Value dv = pyl_getattr(vm, v, pyl_str_c(vm, "__dict__"));
      if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "vars() argument must have __dict__");
      return dv;
    }
    if (o->tt == T_MODULE) return v_ptrv(((Module*)o)->globals);
    if (o->tt == T_TYPE) {
      Type* t = (Type*)o;
      if (!t->dict) {
        t->dict = pyl_new_dict(vm);
        gc_barrier(vm, o, v_ptrv(t->dict));  // 首建边屏障（同上）
      }
      // vars(cls) 与 cls.__dict__ 同型：只读视图（CPython mappingproxy），每次返回新对象
      return v_ptrv(pyl_new_mappingproxy(vm, t->dict));
    }
  }
  pyl_error(vm, EXC_TYPE, "vars() argument must have __dict__");
}

// dir(obj)：聚合各命名面键为排序去重 List。
static void dir_collect(std::vector<Value>& out, Dict* d) {
  if (!d) return;
  for (uint32_t i = 0; i < d->esize; i++) {
    Value k = d->entries[i].k;
    if (k == VAL_UNDEF) continue;
    if (!(v_is_ptr(k) && v_ptr(k)->tt == T_STR)) continue;
    out.push_back(k);
  }
}
static bool dir_str_lt(Value a, Value b) {
  Str* x = (Str*)v_ptr(a);
  Str* y = (Str*)v_ptr(b);
  uint32_t n = x->len < y->len ? x->len : y->len;
  int c = memcmp(x->data, y->data, n);
  return c ? c < 0 : x->len < y->len;
}
static Value n_dir(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "dir() takes exactly 1 argument (no-argument form unsupported: no locals to enumerate)");
  Value v = ARG(0);
  std::vector<Value> ks;
  if (v_is_ptr(v)) {
    GCObject* o = v_ptr(v);
    if (o->tt == T_INSTANCE) {
      pyl_materialize_lazy_traceback(vm, v);
      pyl_inst_materialize(vm, ARG(0));  // dir() 需要合并实例属性：先物化（幂等）
      Instance* in = (Instance*)v_ptr(ARG(0));
      dir_collect(ks, in->attrs);
      for (uint32_t i = 0; i < in->type->nmro; i++) dir_collect(ks, in->type->mro[i]->dict);
    } else if (o->tt == T_TYPE) {
      Type* t = (Type*)o;
      for (uint32_t i = 0; i < t->nmro; i++) dir_collect(ks, t->mro[i]->dict);
      if (t->prim_kind != 0xFF) {  // prim 类型对象：实例方法表 + 类方法 dict
        dir_collect(ks, vm.method_tables[t->prim_kind]);
        if (vm.prim_types[t->prim_kind]) dir_collect(ks, vm.prim_types[t->prim_kind]->dict);
      }
    } else if (o->tt == T_MODULE) {
      dir_collect(ks, ((Module*)o)->globals);
    } else if (o->tt == T_FUNCTION) {
      dir_collect(ks, ((Function*)o)->attrs);  // 函数属性字典（方法表由下方内建值分支收）
    }
  }
  {  // 内建值：方法表 + prim 类型类方法（int/float 无方法表则空——注册面子集）
    PrimKind k = pyl_prim_kind(vm, v);
    if (k != PK_NONE && !(v_is_ptr(v) && (v_ptr(v)->tt == T_INSTANCE || v_ptr(v)->tt == T_TYPE ||
                                          v_ptr(v)->tt == T_MODULE))) {
      dir_collect(ks, vm.method_tables[k]);
      if (vm.prim_types[k]) dir_collect(ks, vm.prim_types[k]->dict);
    }
  }
  std::sort(ks.begin(), ks.end(), dir_str_lt);
  List* out = pyl_new_list(vm);
  for (size_t i = 0; i < ks.size(); i++) {
    if (i && dir_str_lt(ks[i - 1], ks[i]) == false && dir_str_lt(ks[i], ks[i - 1]) == false) continue;
    list_push(vm, out, ks[i]);
  }
  return v_ptrv(out);
}

// ascii(obj)：repr 后非 ASCII 码点转义（\xXX / \uXXXX / \UXXXXXXXX 小写十六进制，CPython 同形）
static Value n_ascii(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  Str* r = pyl_repr(vm, ARG(0));
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // 异常长跳自动反注册并释放缓冲（M14）
  uint32_t i = 0;
  while (i < r->len) {
    uint32_t adv;
    uint32_t cp = pyl_utf8_get((const uint8_t*)r->data + i, r->len - i, &adv);
    if (cp < 0x80) {
      sb.putc1(vm, r->data[i]);
    } else if (cp < 0x100) {
      sb.printfmt(vm, "\\x%02x", cp);
    } else if (cp < 0x10000) {
      sb.printfmt(vm, "\\u%04x", cp);
    } else {
      sb.printfmt(vm, "\\U%08x", cp);
    }
    i += adv;
  }
  Value _sb_r = v_ptrv(sb.finish(vm, false));
  return _sb_r;
}

// assert_(v[, msg])——Lua assert 函数语义（Python 生态口径）。
static Value n_assert(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (pyl_truthy(vm, ARG(0))) return ARG(0);
  if (nargs >= 2 && !v_is_none(ARG(1))) {
    Value m = ARG(1);
    Value base;
    if (v_is_ptr(m) && v_ptr(m)->tt == T_INSTANCE &&
        dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "BaseException"), &base) &&
        isinstance_impl(vm, m, base)) {
      pyl_throw(vm, m);  // Lua：错误值原样上抛（m 驻调用方实参区=已生根）
    }
    Str* s = pyl_strvalue(vm, m);
    pyl_error(vm, EXC_ASSERT, "%s", s->data);
  }
  pyl_error(vm, EXC_ASSERT, "assertion failed!");
}

// 编译失败 → 脚本层 SyntaxError（_prelude 类；pyl_compile 已打 stderr 诊断，异常只携粗粒度消息）。
static void raise_syntax(VM& vm, const char* chunk) {
  Value cls;
  if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "SyntaxError"), &cls) &&
      v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
    char msg[96];
    snprintf(msg, sizeof msg, "invalid syntax (%s)", chunk);
    Value arg = v_ptrv(pyl_str_c(vm, msg));
    Value exc = pyl_call(vm, cls, &arg, 1);
    pyl_throw(vm, exc);
  }
  pyl_error(vm, EXC_VALUE, "SyntaxError: compilation failed (%s)", chunk);
}

// eval/exec 公共段：源（str 按 mode 即时编译 / 编译产物函数校验）+ env 解析（globals 须 dict，缺省=调用方模块 env；无 locals 参数——Proto 无局部名表，公开差异记档）。GC：gc_alloc 不触发回收（回收仅在显式 gc_check 点）——proto/fn/env 间的 C 局部窗口安全；pyl_call 压参后 fn 及其引用链驻栈生根
static Proto* eval_src_or_fn(VM& vm, Value srcv, bool eval_mode, const char* chunk) {
  if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_STR) {
    Str* src = (Str*)v_ptr(srcv);
    std::string source(src->data, src->len);
    if (eval_mode) {
      // 行尾注释需要换行才能不吞右括号；无注释时保持原单行包裹（错误行号/文案与旧golden一致）。
      const bool tail_comment = !source.empty() && source.back() != '\n' &&
                                source.find('#') != std::string::npos;
      source = "return (" + source + (tail_comment ? "\n)" : ")");
    }
    return pyl_compile(vm, source.data(), (uint32_t)source.size(), chunk, "__main__", eval_mode);
  }
  if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_FUNCTION) {
    Function* fn = (Function*)v_ptr(srcv);
    // 仅收编译产物（模块顶层闭包 nupvals==1）：普通用户函数 proto 可有额外捕获 upval，pyl_make_module_fn 造 1-upval 壳执行会 OOB 读
    if (fn->nupvals != 1 || !fn->p || fn->p->nupvals != 1)
      pyl_error(vm, EXC_TYPE, "argument must be a compiled chunk or str");
    return fn->p;
  }
  pyl_error(vm, EXC_TYPE, "argument must be a str or compiled chunk");
}
static Dict* eval_env(VM& vm, Value gv) {
  if (v_is_none(gv)) {
    Dict* env = caller_env(vm);
    if (!env) pyl_error(vm, EXC_RUNTIME, "no module environment in scope");
    return env;
  }
  if (!(v_is_ptr(gv) && v_ptr(gv)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "globals must be a dict");
  return (Dict*)v_ptr(gv);
}

// compile(source, filename, mode) → 零参模块函数（env=新空 dict；eval/exec 以"同一 Proto 换 env 重建"复执行——code 对象 env 无关性）。三参必填（CPython 同型签名）。mode：'exec' / 'eval'（单表达式）/ 'single'（≡exec，REPL 交互语义不提供）
static Value n_compile(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 3);
  if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "compile() filename must be a str");
  if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "compile() mode must be a str");
  const char* chunk = ((Str*)v_ptr(ARG(1)))->data;
  const char* mode = ((Str*)v_ptr(ARG(2)))->data;
  bool is_eval = !strcmp(mode, "eval");
  if (!is_eval && strcmp(mode, "exec") && strcmp(mode, "single"))
    pyl_error(vm, EXC_VALUE, "compile() mode must be 'exec', 'eval' or 'single'");
  Proto* p = eval_src_or_fn(vm, ARG(0), is_eval, chunk);
  if (!p) raise_syntax(vm, chunk);
  // p 与 env 到入闭包（pyl_make_module_fn）之间只有分配——不是 GC 点，无需 pin
  Dict* env = pyl_new_dict(vm);
  Value r = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
  return r;
}

// eval(src|fn[, globals])——单表达式求值，返回表达式值
static Value n_eval(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "eval() takes at most 2 arguments (locals not supported)");
  Proto* p = eval_src_or_fn(vm, ARG(0), true, "<string>");
  if (!p) raise_syntax(vm, "<string>");
  RootScope scope(vm);
  // p 跨 eval_env（实参映射的拷贝可重入）；env 跨下面的脚本调用
  scope.pin(v_ptrv(p));
  Dict* env = eval_env(vm, nargs >= 2 ? ARG(1) : VAL_NONE);
  scope.pin(v_ptrv(env));
  Value r = pyl_call(vm, pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env)), nullptr, 0);
  return r;
}

// exec(src|fn[, globals])——语句执行，弃返回值（CPython 同返 None）
static Value n_exec(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NARGC(nargs, 1);
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "exec() takes at most 2 arguments (locals not supported)");
  Proto* p = eval_src_or_fn(vm, ARG(0), false, "<string>");
  if (!p) raise_syntax(vm, "<string>");
  RootScope scope(vm);
  // p 跨 eval_env（实参映射的拷贝可重入）；env 跨下面的脚本调用
  scope.pin(v_ptrv(p));
  Dict* env = eval_env(vm, nargs >= 2 ? ARG(1) : VAL_NONE);
  scope.pin(v_ptrv(env));
  pyl_call(vm, pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env)), nullptr, 0);
  return VAL_NONE;
}

// breakpoint() / sys.breakpointhook：PYTHONBREAKPOINT=0 关闭；否则调用 breakpointhook(*args, **kwds)
static Value n_breakpoint(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  const char* bp = getenv("PYTHONBREAKPOINT");
  if (bp && strcmp(bp, "0") == 0) return VAL_NONE;
  Value sv;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) || !v_is_ptr(sv) ||
      v_ptr(sv)->tt != T_MODULE)
    return VAL_NONE;
  Value hook;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, ((Module*)v_ptr(sv))->globals), pyl_str_c(vm, "breakpointhook"), &hook))
    return VAL_NONE;
  Value* args = nargs > 0 ? &vm.co->stack[args_base] : nullptr;
  return pyl_call_kw(vm, hook, args, (uint32_t)nargs, kw);
}
Value sy_breakpointhook(VM& vm, uint32_t, int, Handle<Dict>) {
  Str* modname = pyl_str_c(vm, "pdb");
  Root<Value> pmod(vm, v_ptrv(modname));  // import 全程可能跑脚本/GC
  Module* m = pyl_import_module(vm, modname);
  Value f;
  if (!m || !dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "set_trace"), &f)) return VAL_NONE;
  return pyl_call(vm, f, nullptr, 0);
}

// ---------------- open / 文件构造 ----
// open(path, mode='r')：mode 支持 r/w/a + 可选 b/+（'x' 暂不支持）
static Value n_open(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NARGC(nargs, 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "open() expects file path str");
  Str* path = (Str*)v_ptr(ARG(0));
  // 内嵌 NUL 会被宽/narrow 路径静默截断（打开的是前缀文件）——拒绝（审计-11 H15）
  if (memchr(path->data, '\0', path->len))
    pyl_error(vm, EXC_VALUE, "open(): embedded null character in path");
  char mode_c[8] = "r";
  Value enc_v = VAL_NONE, errs_v = VAL_NONE;
  Root<Value> lpe(RootLocalTag{}, vm, enc_v), lpr(RootLocalTag{}, vm, errs_v);  // kw 重入期间保活编码/错误名串
  Value mode_v = v_ptrv(pyl_str_c(vm, "r"));
  Root<Value> lpm(RootLocalTag{}, vm, mode_v);
  bool have_mode = nargs >= 2;
  Value modev = nargs >= 2 ? ARG(1) : VAL_NONE;
  Root<Value> lpmodev(RootLocalTag{}, vm, modev);  // kw 查询可重入搬迁：位置/关键字 mode 随 Root<Value> 更新（H24）
  if (KW()) {
    Value mkv = VAL_UNDEF;
    Root<Value> lpmkv(RootLocalTag{}, vm, mkv);
    Str* mkey = pyl_str_c(vm, "mode");
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), mkey, &mkv)) {
      if (have_mode) pyl_error(vm, EXC_TYPE, "open() got multiple values for argument 'mode'");
      modev = mkv;
      have_mode = true;
    }
  }
  if (have_mode) {
    if (!(v_is_ptr(modev) && v_ptr(modev)->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "open() mode must be str");
    Str* m = (Str*)v_ptr(modev);
    mode_v = modev;
    int has_r = 0, has_w = 0, has_a = 0, has_x = 0, has_plus = 0, has_b = 0, has_t = 0;
    unsigned seen = 0;
    for (uint32_t i = 0; i < m->len; i++) {
      unsigned bit = 0;
      switch (m->data[i]) {
        case 'r': has_r = 1; bit = 1u << 0; break;
        case 'w': has_w = 1; bit = 1u << 1; break;
        case 'a': has_a = 1; bit = 1u << 2; break;
        case 'x': has_x = 1; bit = 1u << 3; break;
        case '+': has_plus = 1; bit = 1u << 4; break;
        case 'b': has_b = 1; bit = 1u << 5; break;
        case 't': has_t = 1; bit = 1u << 6; break;
        default: pyl_error(vm, EXC_VALUE, "invalid mode: '%c'", m->data[i]);
      }
      if (seen & bit)
        pyl_error(vm, EXC_VALUE, "invalid mode: '%.*s'", (int)m->len, m->data);  // 重复字符（审计-11 M12）
      seen |= bit;
    }
    if (has_b && has_t)
      pyl_error(vm, EXC_VALUE, "can't have text and binary mode at once");
    if (has_r + has_w + has_a + has_x != 1)
      pyl_error(vm, EXC_VALUE, "must have exactly one of create/read/write/append mode");
    char* p = mode_c;
    *p++ = has_r ? 'r' : (has_w || has_x) ? 'w' : 'a';
    if (has_b) *p++ = 'b';
    if (has_plus) *p++ = '+';
    if (has_x) *p++ = 'x';  // C11 fopen 扩展：独占创建（MSVC/glibc 均支持）
    *p = 0;
  }
  bool nl_empty = false;
  if (KW()) {
    Value enc;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "encoding"), &enc)) {
      if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR) {
        Str* e = (Str*)v_ptr(enc);
        // 先查二进制模式：utf-8 快路径也不能绕过（CPython 对任何 encoding=str 都报）
        if (strchr(mode_c, 'b'))
          pyl_error(vm, EXC_VALUE, "binary mode doesn't take an 'encoding' argument");
        if (str_eq(e, pyl_str_c(vm, "utf-8")) || str_eq(e, pyl_str_c(vm, "utf8"))) {
          enc_v = VAL_NONE;
        } else {
          enc_v = enc;
        }
      } else if (!v_is_none(enc)) {
        pyl_error(vm, EXC_TYPE, "open() encoding must be str or None");
      }
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "errors"), &enc)) {
      if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR) errs_v = enc;
      else if (!v_is_none(enc)) pyl_error(vm, EXC_TYPE, "open() errors must be str or None");
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "buffering"), &enc)) {
      int64_t bval = 0;
      // L17：buffering 必须是整数（含 bool/Int64）；拒绝任意堆对象/None
      if (!v_as_int64(vm, enc, &bval))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                  pyl_type_name(vm, enc));
      if (bval < -1)
        pyl_error(vm, EXC_VALUE, "invalid buffering size");
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "newline"), &enc)) {
      if (!(v_is_none(enc) || (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR)))
        pyl_error(vm, EXC_TYPE, "newline must be str or None");
      else if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR) {
        Str* nl = (Str*)v_ptr(enc);
        if (!(str_eq(nl, pyl_str_c(vm, "")) || str_eq(nl, pyl_str_c(vm, "\n")) ||
              str_eq(nl, pyl_str_c(vm, "\r")) || str_eq(nl, pyl_str_c(vm, "\r\n"))))
          pyl_error(vm, EXC_VALUE, "illegal newline value: %.*s", (int)nl->len, nl->data);
        nl_empty = nl->len == 0;
      }
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "closefd"), &enc)) {
      if (enc == VAL_FALSE)
        pyl_error(vm, EXC_VALUE, "can't use a file path and closefd=False");
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "opener"), &enc) && !v_is_none(enc))
      pyl_error(vm, EXC_TYPE, "opener is not supported");
    // 未知关键字不得静默：CPython 对拼写错误报 TypeError。
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = KW().raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "mode")) || str_eq(kn, pyl_str_c(vm, "buffering")) ||
            str_eq(kn, pyl_str_c(vm, "encoding")) || str_eq(kn, pyl_str_c(vm, "errors")) ||
            str_eq(kn, pyl_str_c(vm, "newline")) || str_eq(kn, pyl_str_c(vm, "closefd")) ||
            str_eq(kn, pyl_str_c(vm, "opener"))))
        pyl_error(vm, EXC_TYPE, "open() got an unexpected keyword argument '%s'", kn->data);
    }
  }
  bool binary = strchr(mode_c, 'b') != nullptr;
  bool writable = strchr(mode_c, 'w') != nullptr || strchr(mode_c, 'a') != nullptr ||
                  strchr(mode_c, '+') != nullptr;
  if (nl_empty && !binary) {
    size_t ml = strlen(mode_c);
    if (ml < sizeof(mode_c) - 1) { mode_c[ml] = 'b'; mode_c[ml + 1] = 0; }
  }
  FILE* fp = nullptr;  // R12：规范 §8 创建即 nullptr
#ifdef _WIN32
  std::wstring wpath;
  if (wchar_t* wt = pyl_u8_to_wide(path->data, path->len)) {
    wpath.assign(wt, wcslen(wt));
    free(wt);
  } else {
    wpath.assign(path->data, path->data + path->len);  // 防御回退（仅 OOM/超长场景）
  }
  wchar_t wmode[8] = L"";
  for (size_t i = 0; i < strlen(mode_c) && i < 7; i++) wmode[i] = (wchar_t)mode_c[i];
  if (strchr(mode_c, 'x')) {
    // 位置敏感不可靠
    bool xplus = strchr(mode_c, '+') != nullptr;
    bool xbin = strchr(mode_c, 'b') != nullptr;
    int ofl = _O_CREAT | _O_EXCL | (xplus ? _O_RDWR : _O_WRONLY) |
              (xbin ? _O_BINARY : _O_TEXT);
    int fd = _wopen(wpath.c_str(), ofl, _S_IREAD | _S_IWRITE);
    if (fd < 0)
      pyl_os_error(vm, errno, path);
    fp = _wfdopen(fd, xbin ? (xplus ? L"w+b" : L"wb") : (xplus ? L"w+" : L"w"));
    if (!fp) {
      _close(fd);
      pyl_os_error(vm, errno, path);
    }
  } else {
    fp = _wfopen(wpath.c_str(), wmode);
  }
#else
  if (strchr(mode_c, 'x')) {
    // 位置敏感不可靠
    bool xplus = strchr(mode_c, '+') != nullptr;
    bool xbin = strchr(mode_c, 'b') != nullptr;
    int ofl = _O_CREAT | _O_EXCL | (xplus ? _O_RDWR : _O_WRONLY) |
              (xbin ? _O_BINARY : _O_TEXT);
    int fd = open(path->data, ofl, _S_IREAD | _S_IWRITE);
    if (fd < 0)
      pyl_os_error(vm, errno, path);
    fp = fdopen(fd, xbin ? (xplus ? "w+b" : "wb") : (xplus ? "w+" : "w"));
    if (!fp) {
      close(fd);
      pyl_os_error(vm, errno, path);
    }
  } else {
    fp = fopen(path->data, mode_c);
  }
#endif
  if (!fp)
    pyl_os_error(vm, errno, path);
  // pyl_new_file 内部的 gc_alloc 可 OOM 长跳：文件句柄须有属主兜底（长跳时 fclose）
  struct FileHold {
    FILE* f = nullptr;
    ~FileHold() {
      if (f) fclose(f);
    }
  } fhold;
  fhold.f = fp;
  File* fr = pyl_new_file(vm, fp, writable, binary,
                          v_is_ptr(enc_v) ? (Str*)v_ptr(enc_v) : nullptr,
                          v_is_ptr(errs_v) ? (Str*)v_ptr(errs_v) : nullptr, path,
                          (Str*)v_ptr(mode_v));
  fhold.f = nullptr;  // 所有权移交 File（GC 回收时 fclose）
  return v_ptrv(fr);
}

// ---------------- 注册 ----
static Native* reg_native(VM& vm, const char* name, NativeFn fn) {
  return pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), name, fn);
}

// object.__init__ 空实现：super.__init__ 在 MRO 中无人定义 __init__ 时的落点（CPython object.__init__）。
static Value n_object_init(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)vm; (void)args_base; (void)nargs;
  return VAL_NONE;
}

// object.__init_subclass__ 空实现
static Value n_object_init_subclass(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (kw && kw->elive > 0) {
    Value cls = nargs > 0 ? ARG(0) : VAL_NONE;
    const char* qn = "?";
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE && ((Type*)v_ptr(cls))->qualname)
      qn = ((Type*)v_ptr(cls))->qualname->data;
    pyl_error(vm, EXC_TYPE, "%s.__init_subclass__() takes no keyword arguments", qn);
  }
  return VAL_NONE;
}

// __generic_base__：typing.Generic——带类型参数的类（class C[T]:，PEP 695）的隐式基类，代码生成在基类表末尾调它。
static Value n_generic_base(VM& vm, uint32_t, int, Handle<Dict>) {
  Str* modname = pyl_str_c(vm, "typing");
  Root<Value> pmod(vm, v_ptrv(modname));
  Module* m = pyl_import_module(vm, modname);
  Value g = VAL_UNDEF;
  if (!m || !pyl_trygetattr(vm, v_ptrv(m), pyl_str_c(vm, "Generic"), &g))
    pyl_error(vm, EXC_IMPORT, "generic classes need typing.Generic (cannot import typing)");
  return g;
}

// 内建容器的 __class_getitem__：list[int] → types.GenericAlias(list, (int,))。
static Value n_class_getitem(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "__class_getitem__() requires 2 arguments");
  Str* modname = pyl_str_c(vm, "types");
  Root<Value> pmod(vm, v_ptrv(modname));
  Module* tm = pyl_import_module(vm, modname);
  Value GA = VAL_UNDEF;
  if (!tm || !pyl_trygetattr(vm, v_ptrv(tm), pyl_str_c(vm, "GenericAlias"), &GA))
    pyl_error(vm, EXC_IMPORT, "generic aliases need types.GenericAlias (cannot import types)");
  // 实参不得提前缓存：pyl_import_module/pyl_trygetattr 可执行脚本并触发移动 GC，
  // key 若是 young 容器（list[(int, str)]）搬迁后旧地址即悬垂（审计-11 C4）。
  Value args[2] = {ARG(0), ARG(1)};
  return pyl_call(vm, GA, args, 2);
}

// 类的 __or__ / __ror__：int | str → types.UnionType（经 types._make_union 折叠）。
static Value n_type_or(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "__or__() requires 2 arguments");
  Str* modname = pyl_str_c(vm, "types");
  Root<Value> pmod(vm, v_ptrv(modname));
  Module* tm = pyl_import_module(vm, modname);
  Value mk = VAL_UNDEF;
  if (!tm || !pyl_trygetattr(vm, v_ptrv(tm), pyl_str_c(vm, "_make_union"), &mk))
    pyl_error(vm, EXC_IMPORT, "unions need types._make_union (cannot import types)");
  Value args[2] = {ARG(0), ARG(1)};
  return pyl_call(vm, mk, args, 2);
}
static Value n_type_ror(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "__ror__() requires 2 arguments");
  Str* modname = pyl_str_c(vm, "types");
  Root<Value> pmod(vm, v_ptrv(modname));
  Module* tm = pyl_import_module(vm, modname);
  Value mk = VAL_UNDEF;
  if (!tm || !pyl_trygetattr(vm, v_ptrv(tm), pyl_str_c(vm, "_make_union"), &mk))
    pyl_error(vm, EXC_IMPORT, "unions need types._make_union (cannot import types)");
  Value args[2] = {ARG(1), ARG(0)};
  return pyl_call(vm, mk, args, 2);
}

static Value n_type_subclasses(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "__subclasses__() requires an argument");
  Value self = ARG(0);
  if (!(v_is_ptr(self) && v_ptr(self)->tt == T_TYPE))
    pyl_error(vm, EXC_TYPE, "descriptor '__subclasses__' of 'type' object needs an argument");
  Type* cls = (Type*)v_ptr(self);
  List* out = pyl_new_list(vm);
  if (List* wl = cls->subclasses_wrefs) {
    // 遍历中无用户代码（list_push 只分配不回收），无需挂根；原地压实死弱引用（CPython 惰性清除）
    uint32_t w = 0;
    for (uint32_t i = 0; i < wl->size; i++) {
      Value r = wl->items[i];
      if (v_is_ptr(r) && v_ptr(r)->tt == T_WEAKREF &&
          v_is_ptr(((WeakRef*)v_ptr(r))->referent)) {
        wl->items[w++] = r;
        list_push(vm, out, ((WeakRef*)v_ptr(r))->referent);
      }
    }
    wl->size = w;
    gc_barrier_holder(vm, (GCObject*)wl);  // 原地压实移位：全块标脏
  }
  return v_ptrv(out);
}

static Value n_hash_slot(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "__hash__() requires an argument");
  // object.__hash__ 是身份哈希入口：不能经 pyl_hash 回派 __hash__（否则
  // `def __hash__(self): return object.__hash__(self)` 无限递归，H-06）。
  return pyl_int(vm, (int64_t)pyl_identity_hash(vm, ARG(0)));
}
static Value n_call_slot(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "__call__() requires an argument");
  Value self = ARG(0);
  return pyl_call_kw(vm, self, vm.co->stack + args_base + 1, (uint32_t)(nargs - 1), kw);
}

void rt_register_core(VM& vm) {
  reg_native(vm, "__object_init__", n_object_init);
  reg_native(vm, "__object_init_subclass__", n_object_init_subclass);
  reg_native(vm, "__generic_base__", n_generic_base);
  reg_native(vm, "print", n_print);
  reg_native(vm, "len", n_len);
  // type 暴露为类对象：原 reg_native 覆盖致 print(type) 报内建函数、issubclass(type, object)/isinstance(x, type) 不可用——range 偏差详解 #4 同病理同修法（构造语义移 prim_type_call PK_TYPE；type(x) 原样，另解锁 type(n,b,d) 建类）
  dict_set_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "type"), v_ptrv(vm.prim_types[PK_TYPE]));
  reg_native(vm, "repr", n_repr);
  reg_native(vm, "isinstance", n_isinstance);
  reg_native(vm, "__match_seq", mn_match_seq);
  reg_native(vm, "__match_map", mn_match_map);
  reg_native(vm, "__match_rest", mn_match_rest);
  reg_native(vm, "__match_attr", mn_match_attr);
  reg_native(vm, "__match_posattr", mn_match_posattr);
  reg_native(vm, "__await_iter", n_await_iter);
  reg_native(vm, "__co_alive", n_co_alive);
  reg_native(vm, "__net_socket", aio_socket);
  reg_native(vm, "__net_listen", aio_listen);
  reg_native(vm, "__net_port", aio_port);
  reg_native(vm, "__net_connect", aio_connect);
  reg_native(vm, "__net_recv", aio_recv);
  reg_native(vm, "__net_send", aio_send);
  reg_native(vm, "__net_accept", aio_accept);
  reg_native(vm, "__net_close", aio_close);
  reg_native(vm, "__aio_pending", aio_pending);
  reg_native(vm, "__aio_poll_take", aio_poll_take);
  reg_native(vm, "__aio_watch", aio_watch_bi);
  reg_native(vm, "__aio_unwatch", aio_unwatch_bi);
  reg_native(vm, "__aio_drain_posts", aio_drain_posts_bi);
  reg_native(vm, "__aio_set_running", aio_set_running_bi);
  // 同步 socket 已外置为 _socket.pil（2026-12-03 网络标准库轮）：__sock_* 不再注册；
  // asyncio 仍走上方 __net_*/__aio_*（aio.cpp），与同步插件互不影响。
  reg_native(vm, "__match_star", mn_match_star);
  reg_native(vm, "issubclass", n_issubclass);
  reg_native(vm, "getattr", n_getattr);
  reg_native(vm, "setattr", n_setattr);
  reg_native(vm, "delattr", n_delattr);
  reg_native(vm, "hasattr", n_hasattr);

  reg_native(vm, "abs", n_abs);
  reg_native(vm, "chr", n_chr);
  reg_native(vm, "ord", n_ord);
  reg_native(vm, "divmod", n_divmod);
  reg_native(vm, "round", n_round);
  reg_native(vm, "hash", n_hash);
  reg_native(vm, "id", n_id);
  reg_native(vm, "format", n_format);
  reg_native(vm, "iter", n_iter);
  reg_native(vm, "next", n_next);
  reg_native(vm, "callable", n_callable);
  reg_native(vm, "input", n_input);
  reg_native(vm, "quit", n_quit);  // sys.exit 同型硬退出（REPL 退出主力）
  reg_native(vm, "exit", n_quit);
  reg_native(vm, "super", n_super);
  reg_native(vm, "open", n_open);
  // property/classmethod/staticmethod 不再注册 native：类型对象暴露到 builtins（PT 表），
  // 构造走 prim_type_call PK_*；方法面（getter/setter/deleter/fget/…/__get__…/__new__/__init__）
  // 挂各类型类字典（vm_create 描述符方法面块）——builtins 间接层 __prop_*__ 撤销
  reg_native(vm, "__create_class__", n_create_class);
  reg_native(vm, "__param_names__", n_param_names);
  reg_native(vm, "__exc_match__", n_exc_match);
  reg_native(vm, "__extend", n_extend);
  reg_native(vm, "__merge", n_merge);
  reg_native(vm, "__unpack", n_unpack);
  reg_native(vm, "__unpack_ex", n_unpack_ex);
  reg_native(vm, "__import_star__", n_import_star);
  reg_native(vm, "__delitem__", n_delitem);
  reg_native(vm, "__delglobal__", n_delglobal);
  reg_native(vm, "sorted", n_sorted);
  reg_native(vm, "reversed", n_reversed);
  reg_native(vm, "enumerate", n_enumerate);
  reg_native(vm, "min", n_min);
  reg_native(vm, "max", n_max);
  reg_native(vm, "sum", n_sum);
  reg_native(vm, "any", n_any);
  reg_native(vm, "all", n_all);
  reg_native(vm, "zip", n_zip);
  reg_native(vm, "map", n_map);
  reg_native(vm, "filter", n_filter);
  reg_native(vm, "pow", n_pow);
  reg_native(vm, "hex", n_hex);
  reg_native(vm, "oct", n_oct);
  reg_native(vm, "bin", n_bin);
  // 反射与动态执行
  reg_native(vm, "dir", n_dir);
  reg_native(vm, "globals", n_globals);
  reg_native(vm, "vars", n_vars);
  reg_native(vm, "ascii", n_ascii);
  reg_native(vm, "assert_", n_assert);
  reg_native(vm, "compile", n_compile);
  reg_native(vm, "eval", n_eval);
  reg_native(vm, "exec", n_exec);
  reg_native(vm, "breakpoint", n_breakpoint);
}

// ---------------- 生命周期 ----
VM* vm_create(void* (*alloc_fn_param)(void*, void*, size_t, size_t), void* alloc_ud_param) {
  char stack_base_anchor = 0;
  VM* vm = (VM*)calloc(1, sizeof(VM));
  if (!vm) return nullptr;
  vm->c_stack_base = (uintptr_t)&stack_base_anchor;  // P0：C 栈余量检查锚点（深调用在栈增长方向上远离此地址）
  gc_registry_init();  // 类型注册表一次性初始化（此后分配热路径不再逐次查 magic static）
  vm->alloc_fn = alloc_fn_param ? alloc_fn_param : default_alloc;
  // 默认分配器时 ud 强制指回 vm（default_alloc 的 NTH 注入按 VM 计数需要；宿主自定义 alloc_fn 的 ud 语义不变——旧默认分配器本就忽略 ud，无人依赖）
  vm->alloc_ud = alloc_fn_param ? alloc_ud_param : (void*)vm;
  vm->out = stdout;
  vm->errout = stderr;
  vm->tb.init();
  vm->tb.nofail = 1;     // Traceback 缓冲不抛错扩容
  vm->mem_err = VAL_NONE;  // 预置 MemoryError 单例：prelude 异常类就绪后由 rt_run_prelude 建
  vm->not_impl = VAL_NONE;  // NotImplemented 单例同上（prelude 就绪后由 rt_run_prelude 取回）
  vm->meta_call_skip = VAL_UNDEF;  // VM 由 calloc 清零，全零不是 VAL_UNDEF——须显式置"无标记"
  vm->type_dict_epoch = 1;         // 0 保留作 Type::hook_epoch 未初始化哨兵
  vm->ic_epoch = 1;                // ICSlot.valid：0=无效，其余=代际
  vm->ic_addr_epoch = 1;           // ICSlot.addr 老年代/非指针键代际（0 保留给"槽未填"）
  vm->ic_young_epoch = 1;          // ICSlot.addr 年轻代键代际（bit15=1 标志）
  vm->gc.next_uid = 1;             // 稳定身份号从 1 起（0 未使用）
  vm->oom_size = 0;
  vm->rng_state = 0x9E3779B97F4A7C15ull;  // random 内核初值（per-VM）
  vm->recursion_limit = 1000;              // CPython 默认值（Python 帧深度上限）
  vm->call_depth = 0;
  vm->reentry_depth = 0;
  vm->last_exc = VAL_NONE;                 // VM 由 calloc 清零，VAL_NONE 须显式
  vm->gc.freeze = 0;
  vm->gc.pool_off = alloc_fn_param != nullptr ? 1 : 0;
  if (getenv("PYLUA_NO_POOL")) vm->gc.pool_off = 1;
  size_t immix_chunk_bytes = 0;
  {
    const char* ck = getenv("PYLUA_IMMIX_CHUNK");
    if (ck && ck[0]) {
      long v = atol(ck);
      if (v > 0) immix_chunk_bytes = (size_t)v * 1024;
    }
  }
  vm->gc.young_fill_pct = 90;
  vm->gc.minor_frac_pct = 25;
  vm->gc.stepmul_pct = 50;
  vm->gc.major_growth_pct = 200;
  vm->gc.major_min_minors = 16;
  vm->gc.major_min_bytes = 1024 * 1024;
  vm->gc.old_limit_bytes = 0;
  vm->gc.old_limit_armed = 1;
  vm->gc.shape_off = getenv("PYLUA_NO_SHAPE") ? 1 : 0;
  vm->str_intern_all = getenv("PYLUA_STR_INTERN_ALL") ? 1 : 0;
  {
    const char* v = getenv("PYLUA_GC_FILL_PCT");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 1 && n <= 100) vm->gc.young_fill_pct = (uint32_t)n;
    }
    v = getenv("PYLUA_GC_MINOR_PCT");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 1 && n <= 10000) vm->gc.minor_frac_pct = (uint32_t)n;
    }
    v = getenv("PYLUA_GC_STEPMUL_PCT");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 1 && n <= 100000) vm->gc.stepmul_pct = (uint32_t)n;
    }
    v = getenv("PYLUA_GC_OLD_LIMIT_KB");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 0) vm->gc.old_limit_bytes = (size_t)n * 1024;
    }
    v = getenv("PYLUA_GC_MAJOR_GROWTH_PCT");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 1 && n <= 100000) vm->gc.major_growth_pct = (uint32_t)n;
    }
    v = getenv("PYLUA_GC_MAJOR_MIN_MINORS");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 1 && n <= 1000000) vm->gc.major_min_minors = (uint32_t)n;
    }
    v = getenv("PYLUA_GC_MAJOR_MIN_KB");
    if (v && v[0]) {
      long n = atol(v);
      if (n >= 0) vm->gc.major_min_bytes = (size_t)n * 1024;
    }
  }
  const char* stress = getenv("PYLUA_GC_STRESS");
  vm->gc.stress = (stress && stress[0] == '1') ? 1 : 0;
  const char* move_check = getenv("PYLUA_GC_MOVE_CHECK");
  const char* force_move = getenv("PYLUA_GC_FORCE_MOVE");
  vm->gc.move_check = ((move_check && move_check[0] == '1') ||
                       (force_move && force_move[0] == '1')) ? 1 : 0;
  gc_heap_create(*vm, immix_chunk_bytes);
  {
    const char* hard = getenv("PYLUA_ALLOC_FAIL_HARD");
    if (hard && atol(hard) > 0) {
      vm->gc.alloc_fail_nth = atol(hard);
      vm->gc.alloc_fail_hard = 2;
      vm->gc.pool_off = 1;
    } else {
      const char* nth = getenv("PYLUA_ALLOC_FAIL_NTH");
      vm->gc.alloc_fail_nth = (nth && atol(nth) > 0) ? atol(nth) : -1;
      if (vm->gc.alloc_fail_nth > 0) vm->gc.pool_off = 1;
    }
  }
  gc_update_thresholds(*vm);
#ifdef PYL_GC_STRESS_DEFAULT
  vm->gc.stress = 1;
#endif
  vm->main_co.stacksize = 4096;
  vm->main_co.stack = stack_reserve(*vm, 4096, &vm->main_co.stacksize, &vm->main_co.stack_os);
  if (!vm->main_co.stack) {
    fprintf(stderr, "pylua: fatal: out of memory (%u bytes, initial stack)\n",
            4096u * (unsigned)sizeof(Value));
    abort();
  }
  vm->main_co.stack_top = 0;
  vm->main_co.dead_wm = vm->main_co.stacksize;  // 初栈全 NONE——清水位满格
  vm->main_co.base_ci = CallInfo{};
  vm->main_co.ci = &vm->main_co.base_ci;
  vm->main_co.active_frames = 0;
  vm->main_co.status = CO_RUNNING;
  vm->main_co.prev = nullptr;
  vm->co = &vm->main_co;

  vm->gc.freeze++;
  // 空元组单例（CPython 同型）：old 出生——永不搬迁/Nursery 不收，C 侧裸指针稳定；
  // gc_mark_roots 挂根（major 才能保活）。Tuple 只读，可安全跨模块共享同一身份。
  {
    Tuple* et = (Tuple*)gc_alloc_old(*vm, T_TUPLE, sizeof(Tuple));
    et->len = 0; et->hash_ok = 0; et->hash = 0;
    vm->empty_tuple = et;
  }
  vm->builtins = pyl_new_dict(*vm);
  // builtins.__name__（CPython：内建命名空间是个名为 builtins 的模块）。
  dict_set_str(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "__name__"), v_ptrv(pyl_str_c(*vm, "builtins")));
  vm->compile_roots_n = 0;  // 编译期常量挂根（pyl.h 注；数组内容只读 [0,n)）
  vm->modules = pyl_new_dict(*vm);
  // 基础类型对象
  vm->prim_types[PK_NONE] = new_prim_type(*vm, "NoneType", PK_NONE);
  vm->prim_types[PK_BOOL] = new_prim_type(*vm, "bool", PK_BOOL);
  vm->prim_types[PK_INT] = new_prim_type(*vm, "int", PK_INT);
  vm->prim_types[PK_FLOAT] = new_prim_type(*vm, "float", PK_FLOAT);
  vm->prim_types[PK_STR] = new_prim_type(*vm, "str", PK_STR);
  vm->prim_types[PK_LIST] = new_prim_type(*vm, "list", PK_LIST);
  vm->prim_types[PK_DICT] = new_prim_type(*vm, "dict", PK_DICT);
  vm->prim_types[PK_TUPLE] = new_prim_type(*vm, "tuple", PK_TUPLE);
  vm->prim_types[PK_RANGE] = new_prim_type(*vm, "range", PK_RANGE);
  vm->prim_types[PK_FUNCTION] = new_prim_type(*vm, "function", PK_FUNCTION);
  vm->prim_types[PK_NATIVEFN] = new_prim_type(*vm, "builtin_function_or_method", PK_NATIVEFN);
  vm->prim_types[PK_BOUND] = vm->prim_types[PK_NATIVEFN];
  vm->prim_types[PK_GENERATOR] = new_prim_type(*vm, "generator", PK_GENERATOR);
  vm->prim_types[PK_TYPE] = new_prim_type(*vm, "type", PK_TYPE);
  vm->prim_types[PK_MODULE] = new_prim_type(*vm, "module", PK_MODULE);
  vm->prim_types[PK_ITER] = new_prim_type(*vm, "iterator", PK_ITER);
  vm->prim_types[PK_SET] = new_prim_type(*vm, "set", PK_SET);
  vm->prim_types[PK_FILE] = new_prim_type(*vm, "file", PK_FILE);
  vm->prim_types[PK_BYTES] = new_prim_type(*vm, "bytes", PK_BYTES);
  vm->prim_types[PK_BYTEARRAY] = new_prim_type(*vm, "bytearray", PK_BYTEARRAY);
  vm->prim_types[PK_CHANNEL] = new_prim_type(*vm, "Channel", PK_CHANNEL);
  vm->prim_types[PK_THREAD] = new_prim_type(*vm, "Thread", PK_THREAD);
  vm->prim_types[PK_PLUGIN] = new_prim_type(*vm, "plugin", PK_PLUGIN);
  vm->prim_types[PK_DECIMAL] = new_prim_type(*vm, "Decimal", PK_DECIMAL);
  vm->prim_types[PK_DECCTX] = new_prim_type(*vm, "Context", PK_DECCTX);
  vm->prim_types[PK_U32STR] = new_prim_type(*vm, "u32str", PK_U32STR);
  vm->prim_types[PK_CSVDIALECT] = new_prim_type(*vm, "Dialect", PK_CSVDIALECT);
  vm->prim_types[PK_CSVREADER] = new_prim_type(*vm, "reader", PK_CSVREADER);
  vm->prim_types[PK_CSVWRITER] = new_prim_type(*vm, "writer", PK_CSVWRITER);
  vm->prim_types[PK_MAPPINGPROXY] = new_prim_type(*vm, "mappingproxy", PK_MAPPINGPROXY);  // 类 __dict__ 只读视图（typing 轮 3d-2）
  vm->prim_types[PK_REGEX] = new_prim_type(*vm, "Pattern", PK_REGEX);
  vm->prim_types[PK_REMATCH] = new_prim_type(*vm, "Match", PK_REMATCH);
  // 字典视图三类型（typing 轮 3d-3）：PK_DICTVIEW 此前没登记——type({}.keys) 取到空指针即崩
  vm->prim_types[PK_DICTVIEW] = new_prim_type(*vm, "dict_keys", PK_DICTVIEW);
  vm->prim_types[PK_DICTVALUES] = new_prim_type(*vm, "dict_values", PK_DICTVALUES);
  vm->prim_types[PK_DICTITEMS] = new_prim_type(*vm, "dict_items", PK_DICTITEMS);
  vm->prim_types[PK_PROPERTY] = new_prim_type(*vm, "property", PK_PROPERTY);
  vm->prim_types[PK_CLASSMETHOD] = new_prim_type(*vm, "classmethod", PK_CLASSMETHOD);
  vm->prim_types[PK_STATICMETHOD] = new_prim_type(*vm, "staticmethod", PK_STATICMETHOD);
  vm->prim_types[PK_SLICE] = new_prim_type(*vm, "slice", PK_SLICE);
  vm->prim_types[PK_SUPER] = new_prim_type(*vm, "super", PK_SUPER);
  vm->prim_types[PK_WEAKREF] = new_prim_type(*vm, "ReferenceType", PK_WEAKREF);
  vm->prim_types[PK_METHOD] = new_prim_type(*vm, "method", PK_METHOD);  // 脚本函数的绑定方法
  vm->prim_types[PK_MEMVIEW] = new_prim_type(*vm, "memoryview", PK_MEMVIEW);  // 本次轮
  // 惰性原生迭代器四型——CPython 同名类型对象；方法表为空
  vm->prim_types[PK_MAP] = new_prim_type(*vm, "map", PK_MAP);
  vm->prim_types[PK_FILTER] = new_prim_type(*vm, "filter", PK_FILTER);
  vm->prim_types[PK_ZIP] = new_prim_type(*vm, "zip", PK_ZIP);
  vm->prim_types[PK_CALLABLEITER] = new_prim_type(*vm, "callable_iterator", PK_CALLABLEITER);
  vm->prim_types[PK_ARRAY] = new_prim_type(*vm, "array", PK_ARRAY);
  vm->prim_types[PK_LRU] = new_prim_type(*vm, "_lru_cache_wrapper", PK_LRU);
  vm->prim_types[PK_FRAME] = new_prim_type(*vm, "frame", PK_FRAME);  // 调试帧对象
  vm->prim_types[PK_SHARED] = new_prim_type(*vm, "Block", PK_SHARED);  // thread_shared 句柄
  // 带所属模块的内建类型（CPython：repr 是 <class 're.Pattern'>、__module__ 是 're'）
  static const struct { PrimKind k; const char* mod; } OWNED[] = {
      {PK_REGEX, "re"},         {PK_REMATCH, "re"},         {PK_DECIMAL, "decimal"},
      {PK_DECCTX, "decimal"},   {PK_WEAKREF, "weakref"},    {PK_CSVDIALECT, "_csv"},
      {PK_CSVREADER, "_csv"},   {PK_CSVWRITER, "_csv"},     {PK_SHARED, "thread_shared"}};
  for (const auto& e : OWNED)
    dict_set_str(*vm, ::pyl::root_arg(*vm, vm->prim_types[e.k]->dict), pyl_str_c(*vm, "__module__"),
                 v_ptrv(pyl_str_c(*vm, e.mod)));
  vm->frozenset_type = new_prim_type(*vm, "frozenset", PK_SET);
  // bool <: int
  vm->prim_types[PK_BOOL] = new_prim_type_with_base(*vm, "bool", PK_BOOL, vm->prim_types[PK_INT]);
  // object 根类：一切 Type 的公共尾。
  {
    Type* obj = (Type*)gc_alloc(*vm, T_TYPE, sizeof(Type) + sizeof(Type*));
    type_attr_cache_init(obj);
    obj->name = nullptr;  // 先清（gc_alloc 不清零；下两行是分配点）
    obj->dict = nullptr;
    obj->nmro = 0;
    obj->meta = nullptr;
    obj->bases = nullptr;
    obj->nbases = 0;
    obj->qualname = nullptr;
    obj->subclasses_wrefs = nullptr;
    obj->vm_flags = 0;
    obj->mro_stamp = 0;
    obj->mro_epoch = 0;
    obj->hook_epoch = 0;
    obj->name = pyl_str_c(*vm, "object");
    obj->dict = pyl_new_dict(*vm);
    obj->prim_kind = 0xFF;
    obj->tp_flags = 5378;
    obj->payload_kind = 0xFF;
    obj->mro = (Type**)((char*)obj + sizeof(Type));
    obj->mro[0] = obj;
    obj->nmro = 1;
    vm->object_type = obj;
    dict_set_str(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "object"), v_ptrv(obj));
    for (int k = 0; k < PK_MAX; k++) {
      Type* t = vm->prim_types[k];
      if (!t) continue;
      if (t->nmro > 0 && t->mro[t->nmro - 1] == obj) continue;  // 别名去重（PK_BOUND）
      t->mro[t->nmro++] = obj;
    }
    vm->frozenset_type->mro[vm->frozenset_type->nmro++] = obj;
    // 元类：一切内建类型、object、frozenset 的类对象都是 type 的实例（type 自身的元类是它自己）
    Type* tp = vm->prim_types[PK_TYPE];
    for (int k = 0; k < PK_MAX; k++) {
      Type* t = vm->prim_types[k];
      if (t && !t->meta) t->meta = tp;
    }
    vm->frozenset_type->meta = tp;
    obj->meta = tp;
    // 限定名槽位：内建类型与 object 的 __qualname__ 即类名（CPython 同）
    for (int k = 0; k < PK_MAX; k++) {
      Type* t = vm->prim_types[k];
      if (t && !t->qualname) t->qualname = t->name;
    }
    vm->frozenset_type->qualname = vm->frozenset_type->name;
    obj->qualname = obj->name;
    {
      static const struct { PrimKind k; uint32_t f; } TF_VALUE[] = {
          {PK_NONE, 4354},          {PK_BOOL, 20975874},       {PK_INT, 20976898},
          {PK_FLOAT, 4199682},      {PK_STR, 272635138},       {PK_LIST, 37770530},
          {PK_DICT, 541087042},     {PK_TUPLE, 71324962},      {PK_RANGE, 4386},
          {PK_FUNCTION, 153858},    {PK_NATIVEFN, 22914},      {PK_BOUND, 22914},
          {PK_GENERATOR, 20866},    {PK_TYPE, 2155896066},     {PK_MODULE, 21762},
          {PK_ITER, 20738},         {PK_SET, 4216066},         {PK_FILE, 22272},
          {PK_REGEX, 21376},        {PK_REMATCH, 21376},       {PK_DICTVIEW, 20866},
          {PK_BYTES, 138417410},    {PK_BYTEARRAY, 4199682},   {PK_CHANNEL, 20738},
          {PK_THREAD, 20738},       {PK_PLUGIN, 20738},        {PK_DECIMAL, 22272},
          {PK_DECCTX, 22272},       {PK_U32STR, 20770},        {PK_CSVDIALECT, 22044},
          {PK_CSVREADER, 22400},    {PK_CSVWRITER, 22400},     {PK_MAPPINGPROXY, 20802},
          {PK_DICTVALUES, 20866},   {PK_DICTITEMS, 20866},     {PK_PROPERTY, 21762},
          {PK_CLASSMETHOD, 21762},  {PK_STATICMETHOD, 21762},  {PK_SLICE, 20738},
          {PK_SUPER, 21762},        {PK_WEAKREF, 23810},       {PK_METHOD, 22914},
          {PK_MEMVIEW, 20770},
          {PK_ARRAY, 22304},
          {PK_SHARED, 20770},
          {PK_MAP, 546050},         {PK_FILTER, 546050},       {PK_ZIP, 546050},
          {PK_CALLABLEITER, 545154},
      };
      for (const auto& e : TF_VALUE) {
        Type* t = vm->prim_types[e.k];
        if (t) t->tp_flags = e.f;
      }
      vm->frozenset_type->tp_flags = 4216066;
    }
    // 类运算符：一切内建类型的 __or__/__ror__（int | str → types.UnionType）
    {
      static const PrimKind GENERIC[] = {PK_LIST, PK_DICT, PK_TUPLE, PK_SET, PK_TYPE};
      auto hang = [&](Type* t, const char* name, NativeFn fn) {
        Native* n = (Native*)gc_alloc(*vm, T_NATIVE, sizeof(Native));
        n->name = nullptr;
        n->owner = VAL_NONE;
        n->name = pyl_str_c(*vm, name);
        n->fn = fn;
        n->user = nullptr;
        n->user_free = nullptr;
        dict_set_str(*vm, ::pyl::root_arg(*vm, t->dict), n->name, v_ptrv(n));
      };
      for (int k = 0; k < PK_MAX; k++) {
        Type* t = vm->prim_types[k];
        if (!t) continue;
        hang(t, "__or__", n_type_or);
        hang(t, "__ror__", n_type_ror);
      }
      hang(vm->frozenset_type, "__or__", n_type_or);
      hang(vm->frozenset_type, "__ror__", n_type_ror);
      for (PrimKind k : GENERIC) hang(vm->prim_types[k], "__class_getitem__", n_class_getitem);
      hang(vm->frozenset_type, "__class_getitem__", n_class_getitem);
      // object.__hash__（Hashable 判定经 MRO）+ 函数 / 内建函数 __call__（Callable 判定）
      hang(obj, "__hash__", n_hash_slot);
      hang(vm->prim_types[PK_FUNCTION], "__call__", n_call_slot);
      hang(vm->prim_types[PK_NATIVEFN], "__call__", n_call_slot);  // PK_BOUND 别名 PK_NATIVEFN
    }
    // object.__new__：object 类字典里的原生方法（用户 __new__ 经 super.__new__(cls) 落到这）
    {
      Native* on = (Native*)gc_alloc(*vm, T_NATIVE, sizeof(Native));
      on->name = nullptr;
      on->fn = nullptr;
      on->user = nullptr;
      on->user_free = nullptr;
      on->owner = VAL_NONE;
      on->name = pyl_str_c(*vm, "__new__");
      on->fn = n_object_new;
      dict_set_str(*vm, ::pyl::root_arg(*vm, obj->dict), on->name, v_ptrv(on));
    }
    // object.__setattr__ / __delattr__：通用属性写/删（CPython slot wrapper 同型）。
    // 同时是实例级钩子分派的"默认语义"锚点——MRO 上 owner==object 即视作无自定义；
    // 挂载发生在任何用户类建类之前，类侧 per-MRO 判定首算即见
    {
      static const struct { const char* name; NativeFn fn; } ON[] = {
          {"__getattribute__", n_object_getattribute},
          {"__getstate__", n_object_getstate},
          {"__setattr__", n_object_setattr}, {"__delattr__", n_object_delattr}};
      for (auto& e : ON) {
        Native* on = (Native*)gc_alloc(*vm, T_NATIVE, sizeof(Native));
        on->name = nullptr;
        on->fn = nullptr;
        on->user = nullptr;
        on->user_free = nullptr;
        on->owner = VAL_NONE;
        on->name = pyl_str_c(*vm, e.name);
        on->fn = e.fn;
        dict_set_str(*vm, ::pyl::root_arg(*vm, obj->dict), on->name, v_ptrv(on));
      }
    }
    // type.__new__ / __init__ / __call__：type 类字典里的原生默认实现（元类方法经 super 回落到这）
    {
      static const struct { const char* name; NativeFn fn; } TN[] = {
          {"__new__", n_type_new}, {"__init__", n_type_init}, {"__call__", n_type_call},
          {"__getattribute__", n_type_getattribute}, {"__setattr__", n_type_setattr},
          {"__delattr__", n_type_delattr}, {"__subclasses__", n_type_subclasses}};
      for (auto& e : TN) {
        Native* tn = (Native*)gc_alloc(*vm, T_NATIVE, sizeof(Native));
        tn->name = nullptr;
        tn->fn = nullptr;
        tn->user = nullptr;
        tn->user_free = nullptr;
        tn->owner = VAL_NONE;
        tn->name = pyl_str_c(*vm, e.name);
        tn->fn = e.fn;
        dict_set_str(*vm, ::pyl::root_arg(*vm, tp->dict), tn->name, v_ptrv(tn));
      }
    }
    // 描述符三件套方法面（真类型化轮）：挂各类型类字典——子类实例经 MRO 可见，裸 Wrapper 经
    // builtin_clsdict_lookup 尾部可见（pyl_getattr/pyl_trygetattr 的 T_WRAPPER 特判已撤）。
    // Native.user：m_prop_field 槽位号 / 其余 pk 标记（进程期只读静态位）
    {
      auto hang_pk = [&](uint8_t pk, const char* nm, NativeFn fn, void* user) {
        Native* n = (Native*)gc_alloc(*vm, T_NATIVE, sizeof(Native));
        n->name = nullptr;
        n->fn = nullptr;
        n->user = nullptr;
        n->user_free = nullptr;
        n->owner = VAL_NONE;
        n->name = pyl_str_c(*vm, nm);
        n->fn = fn;
        n->user = user;
        dict_set_str(*vm, ::pyl::root_arg(*vm, vm->prim_types[pk]->dict), n->name, v_ptrv(n));
      };
      // property：字段读取 + 访问器链 + 描述符协议 + 子类构造
      hang_pk(PK_PROPERTY, "fget", m_prop_field, (void*)(uintptr_t)0);
      hang_pk(PK_PROPERTY, "fset", m_prop_field, (void*)(uintptr_t)1);
      hang_pk(PK_PROPERTY, "fdel", m_prop_field, (void*)(uintptr_t)2);
      hang_pk(PK_PROPERTY, "__doc__", m_prop_field, (void*)(uintptr_t)3);
      hang_pk(PK_PROPERTY, "getter", m_prop_getter, nullptr);
      hang_pk(PK_PROPERTY, "setter", m_prop_setter, nullptr);
      hang_pk(PK_PROPERTY, "deleter", m_prop_deleter, nullptr);
      hang_pk(PK_PROPERTY, "__get__", m_prop_du_get, nullptr);
      hang_pk(PK_PROPERTY, "__set__", m_prop_du_set, nullptr);
      hang_pk(PK_PROPERTY, "__delete__", m_prop_du_del, nullptr);
      hang_pk(PK_PROPERTY, "__isabstractmethod__", m_descr_isabstract, (void*)(uintptr_t)PK_PROPERTY);
      hang_pk(PK_PROPERTY, "__new__", n_descr_new, nullptr);
      hang_pk(PK_PROPERTY, "__init__", n_descr_init, nullptr);
      // classmethod / staticmethod：__func__ + __get__ + 抽象标记 + 子类构造
      hang_pk(PK_CLASSMETHOD, "__func__", m_descr_func, (void*)(uintptr_t)PK_CLASSMETHOD);
      hang_pk(PK_CLASSMETHOD, "__get__", m_descr_du_get, (void*)(uintptr_t)PK_CLASSMETHOD);
      hang_pk(PK_CLASSMETHOD, "__isabstractmethod__", m_descr_isabstract, (void*)(uintptr_t)PK_CLASSMETHOD);
      hang_pk(PK_CLASSMETHOD, "__new__", n_descr_new, nullptr);
      hang_pk(PK_CLASSMETHOD, "__init__", n_descr_init, nullptr);
      hang_pk(PK_STATICMETHOD, "__func__", m_descr_func, (void*)(uintptr_t)PK_STATICMETHOD);
      hang_pk(PK_STATICMETHOD, "__get__", m_descr_du_get, (void*)(uintptr_t)PK_STATICMETHOD);
      hang_pk(PK_STATICMETHOD, "__isabstractmethod__", m_descr_isabstract, (void*)(uintptr_t)PK_STATICMETHOD);
      hang_pk(PK_STATICMETHOD, "__new__", n_descr_new, nullptr);
      hang_pk(PK_STATICMETHOD, "__init__", n_descr_init, nullptr);
    }
  }
  // 基础类型作为可调用对象暴露到 builtins（list/int/str...）
  {
    static const struct { PrimKind k; const char* name; } PT[] = {
      {PK_INT, "int"}, {PK_FLOAT, "float"}, {PK_STR, "str"}, {PK_BOOL, "bool"},
      {PK_LIST, "list"}, {PK_DICT, "dict"}, {PK_TUPLE, "tuple"}, {PK_RANGE, "range"},
      {PK_SET, "set"}, {PK_BYTES, "bytes"}, {PK_BYTEARRAY, "bytearray"},
      {PK_U32STR, "u32str"},
      {PK_MEMVIEW, "memoryview"},  // 本次轮
      {PK_SLICE, "slice"},         // 一等类型化轮：类型对象暴露（构造走 prim_type_call）
      {PK_PROPERTY, "property"}, {PK_CLASSMETHOD, "classmethod"}, {PK_STATICMETHOD, "staticmethod"},
                                   // 描述符三件套真类型化轮：类型对象暴露（构造走 prim_type_call）
    };
    for (auto& e : PT)
      dict_set_str(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, e.name), v_ptrv(vm->prim_types[e.k]));
    dict_set_str(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "frozenset"), v_ptrv(vm->frozenset_type));
  }
  // 方法表（内容在各 methods/stdlib 文件填充）
  for (int k = 0; k < PK_MAX; k++) vm->method_tables[k] = pyl_new_dict(*vm);
  rt_register_core(*vm);
  // 引导期全程冻结 GC：避免把 Type/Module 等非移动对象提前晋升 OLD，而它们的
  // dict/globals 仍是 movable young 对象（OLD→young 边未登记，首次搬迁即悬垂）。
  vm_bootstrap(*vm);  // 方法表 + 标准库 + prelude（异常类层级）
  vm->gc.freeze--;
  return vm;
}

void vm_destroy(VM* vm) {
  if (!vm) return;
  pyl_threads_note_vm_destroy(*vm);  // threads：清除指向本 VM 的等待登记（先于 aio 释放）
  pyl_aio_destroy(*vm);  // aio 底座（per-VM；登记过跨线程唤醒的保留句柄）
  free(vm->script_dir);  // import 查找根（spawn 子 VM 继承时 malloc）
  if (vm->weak_pending) {
    vm->alloc_fn(vm->alloc_ud, vm->weak_pending, 0, 0);
    vm->weak_pending = nullptr;
  }
  prof_destroy(*vm);
  pyl_zip_destroy(*vm);
  mon_destroy(*vm);  // 监控状态：先摘 vm.mon（对象本身随 gc_free_all 回收）
  // 释放所有 GC 对象（含子结构）；Heap 的 destroy_all 在 gc_free_all 内完成。
  gc_free_all(*vm);
  gc_heap_destroy(*vm);
  // 插件私有状态在 GC 全清之后释放：T_PLUGIN 的 free 钩子（ctypes 闭包归还空闲槽等）需要状态仍有效
  pyl_vm_state_destroy(*vm);
  // v5：插件类型缓存节点（Type 本体已随 gc_free_all 回收——节点只 free，不解引用）
  pyl_plugin_types_destroy(*vm);
  abi_handles_destroy(*vm);  // 插件 free 钩子已跑完；此处只归还句柄表内存
  stack_release(*vm, vm->main_co.stack, vm->main_co.stacksize, vm->main_co.stack_os);
  if (vm->main_co.roots)
    vm->alloc_fn(vm->alloc_ud, vm->main_co.roots, vm->main_co.roots_cap * sizeof(Value), 0);
  vm->main_co.roots = nullptr;
  vm->alloc_fn(vm->alloc_ud, vm->strtab, 0, 0);
  vm->strtab = nullptr;
  vm->alloc_fn(vm->alloc_ud, vm->gc.co_roots, 0, 0);
  vm->gc.co_roots = nullptr;
  if (vm->gc.memviews) {
    vm->alloc_fn(vm->alloc_ud, vm->gc.memviews,
                 (size_t)vm->gc.memviews_cap * sizeof(GCObject*), 0);
    vm->gc.memviews = nullptr;
    vm->gc.memviews_n = 0;
    vm->gc.memviews_cap = 0;
  }
  free(vm->diag_cache_buf);  // 诊断回显缓存（malloc 缓冲）
  {
     // 帧进了 free_cis；脚本执行中被销毁则链上还挂着帧——下面只释放 free_cis，这一段泄漏
    CallInfo* c = vm->main_co.base_ci.next;
    vm->main_co.base_ci.next = nullptr;
    while (c) {
      CallInfo* n = c->next;
      vm->alloc_fn(vm->alloc_ud, c, sizeof(CallInfo), 0);
      c = n;
    }
  }
  while (vm->free_cis) {
    CallInfo* c = vm->free_cis;
    vm->free_cis = c->next;
    vm->alloc_fn(vm->alloc_ud, c, sizeof(CallInfo), 0);
  }
  vm->tb.free_buf(*vm);
  if (vm->tb_frames) {
    vm->alloc_fn(vm->alloc_ud, vm->tb_frames,
                 (size_t)vm->tb_frames_cap * sizeof(TbFrame), 0);
    vm->tb_frames = nullptr;
  }
  free(vm);
}

void rt_register_import(VM& vm);  // import.cpp
void rt_run_script_modules(VM& vm);  // prelude.cpp：collections/itertools/functools

void vm_bootstrap(VM& vm) {
  rt_register_methods(vm);
  rt_register_stdlib(vm);
  rt_register_import(vm);
  rt_register_loadlib(vm);
  rt_run_prelude(vm);       // 异常类层级（re.error 的基类在此建立）
  rt_register_re(vm);       // re 模块
  rt_register_zlib(vm);
  rt_register_decimal_core(vm);
  rt_register_base64_core(vm);   // _base64 模块（编解码内核；base64.pyl 前端懒载）
  rt_register_cachestore_core(vm);  // _cachestore 模块（缓存注解 store 内核；cache.pyl 前端懒载）
  rt_register_csv(vm);
  rt_register_array_core(vm);
  rt_register_lru(vm);
  rt_run_script_modules(vm);
}

}  // namespace pyl
