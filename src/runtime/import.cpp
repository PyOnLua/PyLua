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
  std::vector<std::string> roots;
  if (vm.script_dir && *vm.script_dir) roots.push_back(vm.script_dir);
  const char* env = getenv("PYLUAPATH");
  if (env) {
    std::string p = env;
    size_t pos = 0;
    while (pos <= p.size()) {
#ifdef _WIN32
      size_t nx = p.find(';', pos);
#else
      size_t nx = p.find(':', pos);
#endif
      std::string one = p.substr(pos, nx == std::string::npos ? std::string::npos : nx - pos);
      if (!one.empty()) roots.push_back(one);
      if (nx == std::string::npos) break;
      pos = nx + 1;
    }
  }
  roots.push_back(".");
  roots.push_back("lib");

  char* src = nullptr;
  uint32_t len = 0;
  std::string found;
  for (auto& r : roots) {
    std::string cand = r + "/" + rel + ".pyl";
    src = read_file(cand.c_str(), &len);
    if (src) { found = cand; break; }
  }
  if (!src)
    pyl_error(vm, EXC_IMPORT, "No module named '%s'", name->data);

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
