// import.cpp — 模块加载：脚本目录 → PYLUAPATH 查找、模块缓存、循环导入（部分初始化模块）。
// __import__(name) native：编译 .pyl 并以独立模块字典为全局环境执行。

#include "../pyl.h"
#include <string>
#include <vector>
#include <filesystem>

namespace fs = std::filesystem;

namespace pyl {

// 主脚本所在目录（sys.path[0] 等价；由 CLI 在运行脚本前设置）
static std::string g_script_dir;

void pyl_set_script_dir(const char* dir) {
  if (dir) g_script_dir = dir;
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

  // 查找路径：脚本目录（chunkname 所在目录，sys.path[0] 语义）→ PYLUAPATH → 当前目录 → lib
  // 点分名 a.b → a/b.pyl（子目录模块）
  std::string rel;
  for (uint32_t i = 0; i < name->len; i++)
    rel.push_back(name->data[i] == '.' ? '/' : name->data[i]);
  std::vector<std::string> roots;
  if (!g_script_dir.empty()) roots.push_back(g_script_dir);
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

static Value n_import(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !(v_is_ptr(vm.co->stack[args_base]) && v_ptr(vm.co->stack[args_base])->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__import__ expects module name");
  Module* m = pyl_import_module(vm, (Str*)v_ptr(vm.co->stack[args_base]));
  return v_ptrv(m);
}

void rt_register_import(VM& vm) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = pyl_str_c(vm, "__import__");
  n->fn = n_import;
  n->user = nullptr;
  dict_set(vm, vm.builtins, v_ptrv(n->name), v_ptrv(n));
}

}  // namespace pyl
