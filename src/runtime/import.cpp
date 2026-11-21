// import.cpp — 模块加载：脚本目录 → PYLUAPATH 查找、模块缓存、循环导入（部分初始化模块）。
// __import__(name) native：编译 .pyl 并以独立模块字典为全局环境执行。

#include "../pyl.h"
#include <string>
#include <vector>
#include <filesystem>

namespace fs = std::filesystem;

namespace pyl {

// 主脚本所在目录（sys.path[0] 等价；per-VM——由 CLI 在运行脚本前设置；threads
// spawn 的子 VM 继承主 VM 值，保证子线程 import 用户模块可达，v0.10）
void pyl_set_script_dir(VM& vm, const char* dir) {
  if (!dir) return;
  free(vm.script_dir);
  size_t n = strlen(dir);
  char* d = (char*)malloc(n + 1);
  if (!d) return;
  memcpy(d, dir, n + 1);
  vm.script_dir = d;
  // v0.12：反射进 sys.path[0]（import 数据源；spawn 子 VM 继承同路径生效）
  Value sv;
  if (dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "sys")), &sv) &&
      v_is_ptr(sv) && v_ptr(sv)->tt == T_MODULE) {
    Module* sm = (Module*)v_ptr(sv);
    Value pv;
    if (dict_get(vm, sm->globals, v_ptrv(pyl_str_c(vm, "path")), &pv) &&
        v_is_ptr(pv) && v_ptr(pv)->tt == T_LIST) {
      List* path = (List*)v_ptr(pv);
      Str* ds = pyl_str_new(vm, d, (uint32_t)n, false);
      if (!(path->size > 0 && v_is_ptr(path->items[0]) &&
            v_ptr(path->items[0])->tt == T_STR && str_eq((Str*)v_ptr(path->items[0]), ds))) {
        list_push(vm, path, v_ptrv(ds));  // 先保容量（size 已 +1）
        memmove(path->items + 1, path->items, (path->size - 1) * sizeof(Value));
        path->items[0] = v_ptrv(ds);
      }
    }
  }
}

// 读整个文件（malloc；调用方负责 free）——import 加载与诊断回显共用（pyl.h 导出）
char* pyl_read_file(const char* path, uint32_t* out_len) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(f); return nullptr; }
  char* buf = (char*)malloc((size_t)sz + 1);
  if (!buf) { fclose(f); return nullptr; }
  size_t rd = fread(buf, 1, (size_t)sz, f);
  buf[rd] = 0;
  fclose(f);
  *out_len = (uint32_t)rd;
  return buf;
}

static char* read_file(const char* path, uint32_t* out_len) {
  return pyl_read_file(path, out_len);
}

// 取或建空包 Module（点分父段："a"、"a.b"）
static Module* ensure_package(VM& vm, const char* pkgname) {
  Str* key = pyl_str_c(vm, pkgname);
  Value cached;
  if (dict_get(vm, vm.modules, v_ptrv(key), &cached) &&
      v_is_ptr(cached) && v_ptr(cached)->tt == T_MODULE)
    return (Module*)v_ptr(cached);
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = key;
  m->globals = pyl_new_dict(vm);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(key));
  dict_set(vm, vm.modules, v_ptrv(key), v_ptrv(m));
  return m;
}

// v0.12 二进制扩展库加载（.pil，语义仿 Lua 5.4 package.loadlib）：加载动态库 →
// 入口 pyl_module_<点换下划线>（import a.b → a/b.pil + pyl_module_a_b）→ 期望
// 返回 T_MODULE → 入 modules 缓存 + 父包挂接。与 .pyl 不同：无部分初始化——
// 二进制入口同步完成，无循环导入窗口。库进程级去重永不卸载（core/dylib.cpp）。
static Module* import_pil_module(VM& vm, Str* name, const std::string& path) {
  char errbuf[256];
  void* lib = pyl_dylib_open(path.c_str(), errbuf, (int)sizeof errbuf);
  if (!lib)
    pyl_error(vm, EXC_IMPORT, "loadlib: could not load library '%s': %s",
              path.c_str(), errbuf[0] ? errbuf : "unknown error");
  std::string sym = "pyl_module_";
  for (uint32_t i = 0; i < name->len; i++)
    sym.push_back(name->data[i] == '.' ? '_' : name->data[i]);
  void* fn = pyl_dylib_sym(lib, sym.c_str());
  if (!fn)
    pyl_error(vm, EXC_IMPORT, "loadlib: symbol '%s' not found in library '%s'",
              sym.c_str(), path.c_str());
  void* vfn = pyl_dylib_sym(lib, "pyl_abi_version");
  if (vfn && ((int (*)(void))vfn)() != PYL_ABI_VERSION)
    pyl_error(vm, EXC_IMPORT,
              "loadlib: ABI version mismatch in library '%s' (host %d)",
              path.c_str(), PYL_ABI_VERSION);
  // 经 loadlib 同一包装路径调用入口（ExtFn 盒 + 保护调用——入口内 raise 照常上抛）
  Value entry = pyl_ext_wrap_entry(vm, fn, nullptr, sym.c_str());
  uint32_t pin = gc_pin(vm, entry);
  Value out;
  int rc = pyl_pcall(vm, entry, nullptr, 0, &out);
  gc_unpin(vm, pin);
  if (rc) pyl_throw(vm, out);
  if (!(v_is_ptr(out) && v_ptr(out)->tt == T_MODULE))
    pyl_error(vm, EXC_IMPORT, "entry '%s' of library '%s' did not return a module",
              sym.c_str(), path.c_str());
  Module* m = (Module*)v_ptr(out);
  dict_set(vm, vm.modules, v_ptrv(name), out);  // 先挂根（后续 ensure_package 分配的安全点）
  {
    // 父包挂接：与 .pyl 路径同待遇（import a.b 绑定 a 的语义基础）
    std::string full(name->data, name->len);
    size_t dot = full.rfind('.');
    if (dot != std::string::npos) {
      std::string parent = full.substr(0, dot);
      std::string seg = full.substr(dot + 1);
      Module* pm = ensure_package(vm, parent.c_str());
      pyl_setattr(vm, v_ptrv(pm), pyl_str_c(vm, seg.c_str()), out);
    }
  }
  return m;
}

Module* pyl_import_module(VM& vm, Str* name) {
  // 缓存命中
  Value cached;
  if (dict_get(vm, vm.modules, v_ptrv(name), &cached) &&
      v_is_ptr(cached) && v_ptr(cached)->tt == T_MODULE)
    return (Module*)v_ptr(cached);

  // 点分名：父段为已缓存模块且其属性即子模块（native 子模块，如 os.path）→ 直接返回
  {
    std::string full(name->data, name->len);
    size_t dot = full.rfind('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < full.size()) {
      Str* parent = pyl_str_new(vm, full.data(), (uint32_t)dot, false);
      Value pv;
      if (dict_get(vm, vm.modules, v_ptrv(parent), &pv) &&
          v_is_ptr(pv) && v_ptr(pv)->tt == T_MODULE) {
        Str* seg = pyl_str_new(vm, full.c_str() + dot + 1,
                               (uint32_t)(full.size() - dot - 1), false);
        Value sub;
        if (dict_get(vm, ((Module*)v_ptr(pv))->globals, v_ptrv(seg), &sub) &&
            v_is_ptr(sub) && v_ptr(sub)->tt == T_MODULE)
          return (Module*)v_ptr(sub);
      }
    }
  }

  // 内建脚本模块（懒编译，v0.10）：threads——bootstrap 不加载（控制默认编译足迹，
  // 规避存量 codegen 跨编译单元寄存器基址泄漏），首次 import 时编译+注入 natives
  if (name->len == 7 && memcmp(name->data, "threads", 7) == 0) {
    pyl_run_threads_module(vm);
    Value tv;
    if (dict_get(vm, vm.modules, v_ptrv(name), &tv) &&
        v_is_ptr(tv) && v_ptr(tv)->tt == T_MODULE)
      return (Module*)v_ptr(tv);
  }

  // 查找路径：脚本目录（chunkname 所在目录，sys.path[0] 语义）→ PYLUAPATH → 当前目录 → lib
  // 点分名 a.b → a/b.pyl（子目录模块）
  std::string rel;
  for (uint32_t i = 0; i < name->len; i++)
    rel.push_back(name->data[i] == '.' ? '/' : name->data[i]);
  // v0.12：sys.path 真数据源——运行期 sys.path.append/remove 即时生效（脚本目录已
  // 由 pyl_set_script_dir 反射为 sys.path[0]；PYLUAPATH 拆分项/lib 在 sys 构建期入列）
  std::vector<std::string> roots;
  {
    Value sv;
    if (dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "sys")), &sv) &&
        v_is_ptr(sv) && v_ptr(sv)->tt == T_MODULE) {
      Value pv;
      Module* sm = (Module*)v_ptr(sv);
      if (dict_get(vm, sm->globals, v_ptrv(pyl_str_c(vm, "path")), &pv) &&
          v_is_ptr(pv) && v_ptr(pv)->tt == T_LIST) {
        List* path = (List*)v_ptr(pv);
        for (uint32_t i = 0; i < path->size; i++) {
          Value e = path->items[i];
          if (v_is_ptr(e) && v_ptr(e)->tt == T_STR && ((Str*)v_ptr(e))->len)
            roots.push_back(std::string(((Str*)v_ptr(e))->data, ((Str*)v_ptr(e))->len));
        }
      }
    }
    if (roots.empty()) {  // 兜底（sys.path 异常缺失——bootstrap 保证不发生）
      if (vm.script_dir && *vm.script_dir) roots.push_back(vm.script_dir);
      roots.push_back(".");
      roots.push_back("lib");
    }
  }

  char* src = nullptr;
  uint32_t len = 0;
  std::string found;
  for (auto& r : roots) {
    std::string cand = r + "/" + rel + ".pyl";
    src = read_file(cand.c_str(), &len);
    if (src) { found = cand; break; }
  }
  if (!src) {
    // v0.12 二进制扩展库：.pil 第二轮探测（.pyl 全 roots 未果后；同一 roots、
    // 点分→子目录同映射——源码优先，二进制兜底）
    for (auto& r : roots) {
      std::string cand = r + "/" + rel + ".pil";
      if (fs::is_regular_file(cand.c_str()))
        return import_pil_module(vm, name, cand);
    }
    pyl_error(vm, EXC_IMPORT, "No module named '%s'", name->data);
  }

  // 部分初始化模块先入缓存（循环导入：对方拿到部分填充的 globals）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = name;
  m->globals = pyl_new_dict(vm);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(name));
  dict_set(vm, vm.modules, v_ptrv(name), v_ptrv(m));
  {
    // 父包挂接：a.b 加载后，包 a 获得 attr b（import a.b 绑定 a 的语义基础）
    std::string full(name->data, name->len);
    size_t dot = full.rfind('.');
    if (dot != std::string::npos) {
      std::string parent = full.substr(0, dot);
      std::string seg = full.substr(dot + 1);
      Module* pm = ensure_package(vm, parent.c_str());
      pyl_setattr(vm, v_ptrv(pm), pyl_str_c(vm, seg.c_str()), v_ptrv(m));
    }
  }

  // 编译执行
  Proto* p = pyl_compile(vm, src, len, found.c_str(), name->data);
  free(src);
  if (!p) {
    dict_del(vm, vm.modules, v_ptrv(name));  // 失败回滚缓存
    pyl_error(vm, EXC_IMPORT, "compilation failed for module '%s'", name->data);
  }
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(m->globals);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  return m;
}

// 相对导入解析（v0.7）：name 以 '.' 开头 → 按当前执行 Proto 的 module_name 定基包。
// level 1 = 自身所在包（module 去末段）；level n 再上溯 n-1 级。__main__/空 → 顶层
//（脚本目录语义，PyLua 扩展：CPython 在 __main__ 报 "no known parent package"）。
// 非相对名原样返回（指针透传，调用方无需释放）。
Str* pyl_resolve_import(VM& vm, Str* name) {
  if (!name->len || name->data[0] != '.') return name;
  int level = 0;
  while (level < (int)name->len && name->data[level] == '.') level++;
  const char* mod = "__main__";
  CallInfo* ci = vm.co->ci;
  if (ci && ci->proto && ci->proto->module_name) mod = ci->proto->module_name->data;
  std::string base;
  std::string m(mod ? mod : "");
  if (!m.empty() && m != "__main__") {
    size_t last = m.rfind('.');
    base = last == std::string::npos ? "" : m.substr(0, last);
    for (int i = 1; i < level; i++) {
      size_t l2 = base.rfind('.');
      base = l2 == std::string::npos ? "" : base.substr(0, l2);
    }
  }
  std::string rest(name->data + level, name->len - level);
  std::string full;
  if (base.empty()) full = rest;
  else full = rest.empty() ? base : base + "." + rest;
  if (full.empty())
    pyl_error(vm, EXC_IMPORT, "attempted relative import beyond top-level package");
  return pyl_str_new(vm, full.data(), (uint32_t)full.size(), false);
}

// 相对 from . import x（rest 空）：先试导入子模块 base.x；不存在则回落包属性 x
static Value n_import_rel(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 2 || !(v_is_ptr(vm.co->stack[args_base]) && v_ptr(vm.co->stack[args_base])->tt == T_STR) ||
      !(v_is_ptr(vm.co->stack[args_base + 1]) && v_ptr(vm.co->stack[args_base + 1])->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__import_rel__ expects (str, str)");
  Str* dots = (Str*)v_ptr(vm.co->stack[args_base]);        // "." × level
  Str* item = (Str*)v_ptr(vm.co->stack[args_base + 1]);
  uint32_t pin = gc_pin(vm, v_ptrv(item));
  // full = dots + item → 绝对名
  std::string di(dots->data, dots->len);
  di.append(item->data, item->len);
  Str* rel = pyl_str_new(vm, di.data(), (uint32_t)di.size(), false);
  Str* full = pyl_resolve_import(vm, rel);
  uint32_t fpin = gc_pin(vm, v_ptrv(full));
  // 尝试一：full 作模块导入（失败/非模块 → 回落）
  Value fnv;
  if (dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, "__import__")), &fnv)) {
    Value args[1] = {v_ptrv(full)};
    Value out;
    if (pyl_pcall(vm, fnv, args, 1, &out) == 0 &&
        v_is_ptr(out) && v_ptr(out)->tt == T_MODULE) {
      gc_unpin(vm, fpin);
      gc_unpin(vm, pin);
      return out;
    }
  }
  gc_unpin(vm, fpin);
  // 尝试二：dots → 基包；getattr item（缺失 → AttributeError）。
  // 基包先试真实导入（pkg.pyl），失败回落空包 Module（目录包无自身文件）
  Str* base = pyl_resolve_import(vm, pyl_str_new(vm, dots->data, dots->len, false));
  uint32_t bpin = gc_pin(vm, v_ptrv(base));
  Module* bm = nullptr;
  Value bmv;
  if (dict_get(vm, vm.modules, v_ptrv(base), &bmv) && v_is_ptr(bmv) && v_ptr(bmv)->tt == T_MODULE) {
    bm = (Module*)v_ptr(bmv);
  } else {
    Value fnv2;
    if (dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, "__import__")), &fnv2)) {
      Value bargs[1] = {v_ptrv(base)};
      if (pyl_pcall(vm, fnv2, bargs, 1, &bmv) == 0 &&
          v_is_ptr(bmv) && v_ptr(bmv)->tt == T_MODULE)
        bm = (Module*)v_ptr(bmv);
    }
    if (!bm) bm = ensure_package(vm, base->data);  // 目录包（无自身 .pyl）
  }
  gc_unpin(vm, bpin);
  Value attr = pyl_getattr(vm, v_ptrv(bm), item);
  gc_unpin(vm, pin);
  return attr;
}

static Value n_import(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !(v_is_ptr(vm.co->stack[args_base]) && v_ptr(vm.co->stack[args_base])->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__import__ expects module name");
  Str* name = pyl_resolve_import(vm, (Str*)v_ptr(vm.co->stack[args_base]));  // v0.7 相对名
  if (str_eq(name, pyl_str_c(vm, "__future__"))) {  // v0.12：哑模块（注解恒源码串
    // 已是本语言语义；import 仅为 CPython 脚本兼容，future 特性不逐项区分）
    Value fv;
    if (dict_get(vm, vm.modules, v_ptrv(name), &fv)) return fv;  // 缓存同对象
    Module* fm = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    fm->name = name;
    fm->globals = pyl_new_dict(vm);
    static const char* FLAGS[] = {  // 常见 future 名（值恒 True——语义已内建或忽略）
      "annotations", "division", "print_function", "unicode_literals",
      "generator_stop", "nested_scopes", "generators", "with_statement",
      "absolute_import", "barry_as_FLUFL" };
    for (const char* fl : FLAGS)
      dict_set(vm, fm->globals, v_ptrv(pyl_str_c(vm, fl)), VAL_TRUE);
    dict_set(vm, vm.modules, v_ptrv(name), v_ptrv(fm));
    return v_ptrv(fm);
  }
  Module* m = pyl_import_module(vm, name);
  return v_ptrv(m);
}

void rt_register_import(VM& vm) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = pyl_str_c(vm, "__import__");
  n->fn = n_import;
  n->user = nullptr;
  dict_set(vm, vm.builtins, v_ptrv(n->name), v_ptrv(n));
  Native* nr = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  nr->name = pyl_str_c(vm, "__import_rel__");  // v0.7 相对 from . import x
  nr->fn = n_import_rel;
  nr->user = nullptr;
  dict_set(vm, vm.builtins, v_ptrv(nr->name), v_ptrv(nr));
}

}  // namespace pyl
