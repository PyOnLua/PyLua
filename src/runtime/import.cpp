// import.cpp — 模块加载：sys.path 查找（目录与 .plz zip 归档对称）、.pyl/.plc/.pil
// 三轮探测、模块缓存、循环导入（部分初始化模块）。__import__(name) native：编译
// .pyl（或反序列化 .plc）并以独立模块字典为全局环境执行。

#include "../pyl.h"
#include <string>
#include <vector>
#include <filesystem>
#include <mutex>
#include <unordered_map>

namespace fs = std::filesystem;

namespace pyl {

// 主脚本所在目录（sys.path[0] 等价；per-VM——由 CLI 在运行脚本前设置；threads
// spawn 的子 VM 继承主 VM 值，保证子线程 import 用户模块可达，v0.10）
void pyl_set_script_dir(VM& vm, const char* dir) {  // notneedpin
  if (!dir) return;
  // 悬垂修复（2026-11-23）：alloc-first-swap——先 free 再 malloc 失败早退会
  // 留下悬垂 script_dir（vm_destroy/threads 再调用可达 double-free）。
  size_t n = strlen(dir);
  char* d = (char*)malloc(n + 1);
  if (!d) return;  // OOM：保留旧值
  memcpy(d, dir, n + 1);
  free(vm.script_dir);
  vm.script_dir = d;
  // v0.12：反射进 sys.path[0]（import 数据源；spawn 子 VM 继承同路径生效）
  Value sv;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "sys"), &sv) &&
      v_is_ptr(sv) && v_ptr(sv)->tt == T_MODULE) {
    Module* sm = (Module*)v_ptr(sv);
    Value pv;
    if (dict_get_str(vm, sm->globals, pyl_str_c(vm, "path"), &pv) &&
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

// 宿主注入库路径（v0.14，iOS/Android 随包资源位主入口；桌面亦可）：追加至 sys.path
// 尾部（字面查重；可多次调用——iOS bundle 资源位 + Frameworks、Android filesDir +
// nativeLibraryDir 两注入形态）。per-VM——threads spawn 的子 VM 不继承（子 VM 重建
// sys.path；跨 VM 统一请走 PYLUAPATH 环境变量，VM 创建期读取）。sys 未建时静默忽略
// （bootstrap 前调用——宿主时序自担）
void pyl_add_path(VM& vm, const char* dir) {  // notneedpin
  if (!dir || !*dir) return;
  Value sv;
  if (!dict_get_str(vm, vm.modules, pyl_str_c(vm, "sys"), &sv) ||
      !v_is_ptr(sv) || v_ptr(sv)->tt != T_MODULE)
    return;
  Value pv;
  Module* sm = (Module*)v_ptr(sv);
  if (!dict_get_str(vm, sm->globals, pyl_str_c(vm, "path"), &pv) ||
      !v_is_ptr(pv) || v_ptr(pv)->tt != T_LIST)
    return;
  List* path = (List*)v_ptr(pv);
  Str* ds = pyl_str_new(vm, dir, (uint32_t)strlen(dir), false);
  for (uint32_t i = 0; i < path->size; i++)
    if (v_is_ptr(path->items[i]) && v_ptr(path->items[i])->tt == T_STR &&
        str_eq((Str*)v_ptr(path->items[i]), ds))
      return;  // 字面查重（大小写异形视为不同——CPython sys.path 同语义）
  list_push(vm, path, v_ptrv(ds));
}

// 读整个文件（malloc；调用方负责 free）——import 加载与诊断回显共用（pyl.h 导出）
char* pyl_read_file(const char* path, uint32_t* out_len) {  // notneedpin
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
  f = nullptr;  // R12：规范 §8 释放后置空
  *out_len = (uint32_t)rd;
  return buf;
}

static char* read_file(const char* path, uint32_t* out_len) {  // notneedpin
  return pyl_read_file(path, out_len);
}

// 取或建空包 Module（点分父段："a"、"a.b"）
static Module* ensure_package(VM& vm, const char* pkgname) {  // notneedpin
  Str* key = pyl_str_c(vm, pkgname);
  Value cached;
  if (dict_get_str(vm, vm.modules, key, &cached) &&
      v_is_ptr(cached) && v_ptr(cached)->tt == T_MODULE)
    return (Module*)v_ptr(cached);
  // 构造序列之间只有分配（gc_alloc/pyl_new_dict/dict_set_str）——不是 GC 点，无需挂根
  //（2026-11-25 起；原"构造窗水位式挂根"随 emergency 回收移除而退役）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;  // 先清（2026-11-23）：半建对象任何一次回收扫到都不读垃圾字段
  m->globals = nullptr;
  m->name = key;
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(key));
  dict_set_str(vm, vm.modules, key, v_ptrv(m));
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
  // v2 起门放宽：plugin ≤ host 放行（表尾追加单调向后兼容；与 n_loadlib 同口径）
  if (vfn && ((int (*)(void))vfn)() > PYL_ABI_VERSION)
    pyl_error(vm, EXC_IMPORT,
              "loadlib: ABI version mismatch in library '%s' (host %d)",
              path.c_str(), PYL_ABI_VERSION);
  // 经 loadlib 同一包装路径调用入口（ExtFn 盒 + 保护调用——入口内 raise 照常上抛）
  Value entry = pyl_ext_wrap_entry(vm, fn, nullptr, sym.c_str());
  // 传不钉（2026-11-25）：entry 只作为被调函数传给 pyl_pcall（入口先压栈成根）
  Value out;
  int rc = pyl_pcall(vm, entry, nullptr, 0, &out);
  if (rc) pyl_throw(vm, out);
  if (!(v_is_ptr(out) && v_ptr(out)->tt == T_MODULE))
    pyl_error(vm, EXC_IMPORT, "entry '%s' of library '%s' did not return a module",
              sym.c_str(), path.c_str());
  Module* m = (Module*)v_ptr(out);
  dict_set_str(vm, vm.modules, name, out);  // 先挂根（后续 ensure_package 分配的安全点）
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

// v0.13：sys.path 条目为 .plz（zip 归档）文件 → 模块查找走 miniz 读者（core/zip.cpp）。
// 大小写不敏感；名为 foo.plz 的目录不中（is_regular_file）→ 回落普通目录语义
static bool is_plz_root(const std::string& r) {  // notneedpin
  if (r.size() < 4) return false;
  const char* e = r.c_str() + (r.size() - 4);
  if (e[0] != '.' || (e[1] | 32) != 'p' || (e[2] | 32) != 'l' || (e[3] | 32) != 'z')
    return false;
  std::error_code ec;
  return fs::is_regular_file(r, ec);  // ec 重载（审核报告高危 29）：抛异常重载在本构建下 std::terminate
}

// 点分模块名 → 相对路径段（"a.b.c" → "a/b/c"；无点原样）
static std::string dots_to_rel(const char* s, uint32_t n) {  // notneedpin
  std::string r;
  r.reserve(n);
  for (uint32_t i = 0; i < n; i++) r.push_back(s[i] == '.' ? '/' : s[i]);
  return r;
}

// 源码后缀（序即优先级，七步探测的源码层）：.pyl 原生 / .py Python 兼容后缀
//（同 .pyl 方言、同一编译器；源码层内殿后——陈旧 .plc 不遮蔽较新 .py）
static const char* const SRC_EXTS[] = {".pyl", ".py"};

// 名字可寻性探测（v0.14）：七形态存在性（文件级，不读内容不执行）——父包先行
// 判定用。父可寻 → 真导入（其 __init__ 异常照常上抛）；不可寻 → ensure_package
// 空壳回退（旧"子目录模块无父文件"语义保持）
static bool module_locatable(VM& vm, const std::vector<std::string>& roots, const std::string& rel) {
  const std::string cands[7] = { rel + ".pyl", rel + ".py", rel + ".plc", rel + ".pil",
                                 rel + "/__init__.pyl", rel + "/__init__.py", rel + "/__init__.plc" };
  for (auto& r : roots) {  // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
    bool z = is_plz_root(r);
    for (const auto& c : cands) {  // nokeep: zip 查找不跑用户代码（分类器保守判重入）
      if (z) {
        if (pyl_zip_locate(vm, r.c_str(), c.c_str())) return true;
        continue;
      }
      std::error_code ec;
      if (fs::is_regular_file(r + "/" + c, ec)) return true;  // ec 重载（审核报告高危 29）
    }
  }
  return false;
}

// ---- 邻位 .plc 缓存（v0.14：CPython __pycache__ 同型，同目录同名）----
// 命中 .pyl/.py 源码时：邻位 .plc 新鲜（mtime >= 源码）→ 直接反序列化执行（快路径，
// 省编译）；陈旧/缺失/来源不一致 → 编译执行内存 Proto，并尝试把 .plc 写到同目录。
// 纪律（用户裁定）：目录可写性只判一次——写失败即 memo 该目录，进程内不再尝试；
// PYLUA_NO_PLC_CACHE=1 全局关（env 只读一次）。坏 .plc（CRC/版本/半截/第三方工具
// 产物）自愈：deser 失败回落重编译并覆写。成功无需 memo——新鲜检查天然短路后续写。
// 进程级表（threads 多 VM 并发 import）加锁；探测序不变（源码优先，字节码轮语义不动）。
static std::mutex g_plccache_mu;
static std::unordered_map<std::string, bool> g_plccache_bad_dir;  // dir → 写失败（记忆）

static bool plc_cache_enabled() {  // notneedpin
  static const bool off = [] {
    const char* e = getenv("PYLUA_NO_PLC_CACHE");
    return e && e[0] == '1';
  }();
  return !off;
}

static bool plc_dir_remembered_bad(const std::string& dir) {
  std::lock_guard<std::mutex> lk(g_plccache_mu);
  return g_plccache_bad_dir.count(dir) != 0;
}

static void plc_remember_bad(const std::string& dir) {
  std::lock_guard<std::mutex> lk(g_plccache_mu);
  g_plccache_bad_dir[dir] = true;
}

// 源码路径 → 同目录 .plc 路径（foo.pyl/foo.py → foo.plc；__init__ 两后缀同理）。
// 非源码后缀返回空——调用方须守空值（绝不能把源码本身当缓存路径：deserialize
// 必败后 serialize 会用字节码覆写用户源文件）
static std::string plc_neighbor_of(const std::string& src_path) {  // notneedpin
  for (const char* ext : SRC_EXTS) {
    size_t el = strlen(ext);
    if (src_path.size() >= el && src_path.compare(src_path.size() - el, el, ext) == 0) {
      std::string s = src_path;
      s.replace(s.size() - el, el, ".plc");
      return s;
    }
  }
  return std::string();
}

// 邻位缓存来源一致性（同茎 .pyl/.py 共用同目录 .plc）：.plc 持久化源文件名
//（serial.cpp ser_proto），其 basename 须等于当前命中的源码——不一致 = 非本源码
// 所出（缓存产自另一形态、该形态其后被删）→ 视同陈旧，重编译覆写。只比 basename
//（缓存恒为同目录邻位，目录拼法差异不触发）；空源名 / strip 产物 "<script>" =
// 来源未知 → 不拦（维持旧行为）。纯字符串比较，无分配（GC 窗安全）。
static bool plc_cache_from(const Proto* q, const std::string& found) {  // notneedpin
  if (!q->source || !q->source->len) return true;
  const char* s = q->source->data;
  uint32_t sl = q->source->len;
  if (sl == 8 && memcmp(s, "<script>", 8) == 0) return true;
  size_t fb = found.find_last_of("/\\");
  std::string fbase = fb == std::string::npos ? found : found.substr(fb + 1);
  size_t sb = 0;
  for (uint32_t i = 0; i < sl; i++)
    if (s[i] == '/' || s[i] == '\\') sb = i + 1;
  return sl - sb == fbase.size() && memcmp(s + sb, fbase.data(), fbase.size()) == 0;
}

// .pyl/.plc 共用装载序列（v0.13 抽出）：部分初始化模块先入缓存（循环导入：对方
// 拿到部分填充的 globals）→ 父包挂接 → 包装为 1-upvalue 函数（closed=globals）执行。
// v0.14：file（找到的文件路径→__file__）/pkgdir（目录包→__path__；仅 __init__ 形
// 态传入）——均在模块入缓存后设置（m 经 modules 根可达，分配安全）
static Module* exec_module_proto(VM& vm, Str* name, Proto* p,
                                 const char* file = nullptr, const char* pkgdir = nullptr) {
  // 装载器挂根（作用域统一回收）：name/p 为裸传参，m/fn 在入根之前仅存 C 局部——它们
  // 都要跨下面的模块体执行（pyl_call——GC 点）。setg 进作用域的是 __file__/__path__ 这类临时键
  RootScope scope(vm);
  scope.keep(v_ptrv(name));
  scope.keep(v_ptrv(p));
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  scope.keep(v_ptrv(m));
  m->name = nullptr;  // 先清（2026-11-23）：gc_alloc 不清零，半建对象被回收扫到时不读垃圾字段
  m->globals = nullptr;
  auto setg = [&](const char* kn, Value vv) {  // 临时键进作用域
    Str* k = pyl_str_c(vm, kn);
    scope.keep(v_ptrv(k));
    dict_set_str(vm, m->globals, k, vv);
  };
  m->name = name;
  m->globals = pyl_new_dict(vm);
  setg("__name__", v_ptrv(name));
  dict_set_str(vm, vm.modules, name, v_ptrv(m));  // 注册先于执行（循环导入）
  if (file) {
    Str* f = pyl_str_new(vm, file, (uint32_t)strlen(file), false);
    scope.keep(v_ptrv(f));
    setg("__file__", v_ptrv(f));
  }
  if (pkgdir) {
    Str* pd = pyl_str_new(vm, pkgdir, (uint32_t)strlen(pkgdir), false);
    scope.keep(v_ptrv(pd));
    setg("__path__", v_ptrv(pd));
  }
  Module* pm = nullptr;  // R12：规范 §8 创建即 nullptr（落点里要摘父包属性）
  Str* pseg = nullptr;
  {
    // 父包挂接：a.b 加载后，包 a 获得 attr b（import a.b 绑定 a 的语义基础）
    std::string full(name->data, name->len);
    size_t dot = full.rfind('.');
    if (dot != std::string::npos) {
      std::string parent = full.substr(0, dot);
      pseg = pyl_str_c(vm, full.substr(dot + 1).c_str());
      scope.keep(v_ptrv(pseg));
      pm = ensure_package(vm, parent.c_str());
      scope.keep(v_ptrv(pm));  // 跨模块体执行（可 del sys.modules[parent] + gc.collect()）保活，落点摘属性不悬垂
      pyl_setattr(vm, v_ptrv(pm), pseg, v_ptrv(m));
    }
  }
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  scope.keep(v_ptrv(fn));
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));  // 数组指针先定（后经它预清）
  fn->p = nullptr;       // 先清（2026-11-23）：gc_alloc 不清零，半建对象被回收扫到时不读垃圾字段
  fn->nupvals = 0;       // 计数字段先行归零（垃圾上界=trav 越界读；upvals[0] 预空配 trav 判空）
  fn->upvals[0] = nullptr;
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;
  fn->attrs = nullptr;  // 函数属性字典：惰性建
  fn->slots = nullptr;  // 槽位属性覆写：惰性建
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(m->globals);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  // 本地落点（2026-11-26，中低危清单）：模块体抛错走 longjmp——模块上面已先注册进 modules（循环
  // 导入需要），失败后留在缓存里，下次 import 静默拿到半初始化模块。落点先把它从缓存和父包上摘掉
  // 再重抛（CPython 同：初始化失败的模块不留在 sys.modules）。name / m / pm / pseg 仍在 scope 的
  // 根里（本帧未退出，出口由外层落点按水位回收）
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile host_calls0 = vm.host_calls;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位
  if (setjmp(jb)) {
    pyl_land_recover(vm, &jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_d0);
    Value cur;
    // 仅当缓存里仍是本模块时才摘（模块体里可能已被替换或删除）
    if (dict_get_str(vm, vm.modules, name, &cur) && v_is_ptr(cur) && v_ptr(cur) == (GCObject*)m)
      dict_del_str(vm, vm.modules, name);
    if (pm && dict_get_str(vm, pm->globals, pseg, &cur) && v_is_ptr(cur) && v_ptr(cur) == (GCObject*)m)
      dict_del_str(vm, pm->globals, pseg);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &jb;
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  vm.recover = saved;
  return m;  // m 已注册 modules、fn 执行毕——作用域出口统一回收
}

Module* pyl_import_module(VM& vm, Str* name) {
  // 缓存命中
  Value cached;
  if (dict_get_str(vm, vm.modules, name, &cached) &&
      v_is_ptr(cached) && v_ptr(cached)->tt == T_MODULE)
    return (Module*)v_ptr(cached);

  // 点分名的"父属性即子模块"检查下移到"父包先行"之后（2026-11-26 回归修复：os 由急载原生
  // 改为懒载脚本前端后，首次 `import os.path` 时父段尚未入表——原检查落空，直落七步探测
  // 报 No module named 'os.path'）

  // 内建脚本模块（懒编译，v0.10）：threads——bootstrap 不加载（控制默认编译足迹，
  // 规避存量 codegen 跨编译单元寄存器基址泄漏），首次 import 时编译+注入 natives
  if (name->len == 7 && memcmp(name->data, "threads", 7) == 0) {
    pyl_run_threads_module(vm);
    Value tv;
    if (dict_get_str(vm, vm.modules, name, &tv) &&
        v_is_ptr(tv) && v_ptr(tv)->tt == T_MODULE)
      return (Module*)v_ptr(tv);
  }

  // 查找路径：脚本目录（chunkname 所在目录，sys.path[0] 语义）→ PYLUAPATH → 四平台
  // 默认序（v0.14：. / Lib / Win=<exe目录>/Lib·POSIX=/usr/lib/pylua<版本>；移动端
  // 无系统槽，宿主 pyl_add_path 注入——见 stdlib.cpp sys.path 构建段）
  // 点分名 a.b → a/b.pyl（子目录模块）或 a/b/__init__.pyl（目录包，v0.14）
  std::string rel = dots_to_rel(name->data, name->len);
  // v0.12：sys.path 真数据源——运行期 sys.path.append/remove 即时生效（脚本目录已
  // 由 pyl_set_script_dir 反射为 sys.path[0]；PYLUAPATH 拆分项/lib 在 sys 构建期入列）
  std::vector<std::string> roots;
  {
    Value sv;
    if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "sys"), &sv) &&
        v_is_ptr(sv) && v_ptr(sv)->tt == T_MODULE) {
      Value pv;
      Module* sm = (Module*)v_ptr(sv);
      if (dict_get_str(vm, sm->globals, pyl_str_c(vm, "path"), &pv) &&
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
      roots.push_back("Lib");
    }
  }

  // 父包先行（v0.14，CPython 同序）：import a.b 先真导入 a——a/__init__ 得以
  // 先于子模块执行；a 七形态均不可寻 → 跳过（exec_module_proto 内 ensure_package
  // 空壳回退，旧"子目录模块无父文件"语义不变）。父 __init__ 异常照常上抛。
  // 递归终结：父名先入缓存（部分初始化——循环导入 a/__init__ 反取 a.b 成立）。
  {
    std::string full(name->data, name->len);
    size_t dot = full.rfind('.');
    if (dot != std::string::npos && dot > 0) {
      std::string parent = full.substr(0, dot);
      Str* pkey = pyl_str_new(vm, parent.data(), (uint32_t)parent.size(), false);
      PinGuard pp(vm, v_ptrv(pkey));  // 递归内多分配点，钉住父名
      Value pv;
      bool cached = dict_get_str(vm, vm.modules, pkey, &pv) &&
                    v_is_ptr(pv) && v_ptr(pv)->tt == T_MODULE;
      if (!cached && module_locatable(vm, roots, dots_to_rel(parent.data(), (uint32_t)parent.size())))
        pyl_import_module(vm, pkey);
      else if (!cached) {
        // embed 构建：父段是内嵌标准库的懒载模块（os 等——无磁盘文件时七形态均不可寻）
        // → 经内嵌回退通道导入，下方"父属性即子模块"检查才看得到 os.path。非 embed
        // 构建恒返回空（等价于原先的跳过）；磁盘可寻时不在本分支（文件形态恒优先）
        pyl_import_embedded(vm, parent.data());
      }
    }
  }

  // 父段为已入表模块且其属性即子模块（os.path、os.ntpath 这类脚本前端挂接的子模块，
  // 以及 native 子模块）→ 直接返回。位置在"父包先行"之后：懒载父段（os）此时刚被导入。
  // 父段不可寻 → 未入表 → 跳过（维持下方空壳包 + 七步探测的原有行为）
  {
    std::string full(name->data, name->len);
    size_t dot = full.rfind('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < full.size()) {
      Str* parent = pyl_str_new(vm, full.data(), (uint32_t)dot, false);
      Value pv;
      if (dict_get_str(vm, vm.modules, parent, &pv) &&
          v_is_ptr(pv) && v_ptr(pv)->tt == T_MODULE) {
        Str* seg = pyl_str_new(vm, full.c_str() + dot + 1,
                               (uint32_t)(full.size() - dot - 1), false);
        Value sub;
        if (dict_get_str(vm, ((Module*)v_ptr(pv))->globals, seg, &sub) &&
            v_is_ptr(sub) && v_ptr(sub)->tt == T_MODULE)
          return (Module*)v_ptr(sub);
      }
    }
  }

  // 七步探测（v0.14：__init__ 包轮前置，包优先于同缀模块文件——CPython 惯例；
  // FS 与 .plz 归档对称同序；每步遍历全部 roots；.py = Python 兼容后缀，源码层内
  // 殿后——.pyl 任何形态恒先于 .py，源码层恒先于字节码）：
  //   ① a/__init__.pyl（目录包源码）
  //   ② a.pyl 源码（源码优先——开发树不被旧 .plc 遮蔽）
  //   ③ a/__init__.py（目录包源码，Python 兼容后缀）
  //   ④ a.py 源码（Python 兼容后缀）
  //   ⑤ a/__init__.plc（目录包字节码）
  //   ⑥ a.plc 字节码（无 __pycache__ 式新鲜度校验——分发者保证内容；坏版本/CRC
  //     已由反序列化校验拒绝，stderr 注记后按未命中继续，不遮蔽后续 root）
  //   ⑦ a.pil 二进制扩展（无包形态；.plz 内条目经解包缓存目录转真实路径）
  char* src = nullptr;
  uint32_t len = 0;
  std::string found;
  bool is_pkg = false;
  bool from_archive = false;  // v0.14：.plz 内源码不做邻位缓存（归档不可写）
  for (const char* ext : SRC_EXTS) {  // ①-④ 源码：两后缀 × 两形态 // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
    for (int form = 0; form < 2 && !src; form++) {  // 0=目录包（包优先） 1=模块文件 // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
      std::string ent = form == 0 ? rel + "/__init__" + ext : rel + ext;
      for (auto& r : roots) {  // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
        from_archive = is_plz_root(r);
        src = from_archive
                  ? pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &len)
                  : read_file((r + "/" + ent).c_str(), &len);
        if (src) { found = r + "/" + ent; is_pkg = (form == 0); break; }
      }
    }
    if (src) break;
  }
  if (src) {
    // 包的 module_name 加尾点（"demo."）：pyl_resolve_import 去末段得基包 "demo"——
    // __init__ 内 from . import x 解析为 demo.x（CPython __package__ 语义的零格式
    // 实现；__name__ 仍为 "demo"，仅相对导入定基用）
    std::string mn(name->data, name->len);
    if (is_pkg) mn.push_back('.');
    // v0.14 邻位 .plc 缓存（仅 FS root）：新鲜（mtime >= 源码）→ 反序列化快路径
    //（省编译；module_name 一并重锚——第三方工具产的 .plc 亦可正确相对导入）
    Proto* p = nullptr;
    std::string plc_path = from_archive ? std::string() : plc_neighbor_of(found);
    std::error_code e1, e2;
    if (!from_archive && !plc_path.empty() && fs::is_regular_file(plc_path, e1)) {  // ec 重载（审核报告高危 29）
      auto tp = fs::last_write_time(plc_path, e1);   // .plc mtime
      auto ty = fs::last_write_time(found, e2);      // 源码 mtime
      if (!e1 && !e2 && tp >= ty) {                  // 陈旧判据：plc < 源码（用户口径）
        uint32_t blen = 0;
        char* bc = read_file(plc_path.c_str(), &blen);
        if (bc) {
          // 版本低于 v8 的缓存缺 doc/qualname/first_line（旧二进制所留）→ 视同陈旧，重编译覆写
          Proto* q = pyl_plc_version((const uint8_t*)bc, blen) >= PYL_PLC_VER_PLAIN
                         ? pyl_deserialize_buf(vm, (const uint8_t*)bc, blen, plc_path.c_str())
                         : nullptr;
          free(bc);
          if (q && !plc_cache_from(q, found))
            q = nullptr;  // 来源不一致（同茎 .pyl/.py 共用 .plc——非本源码所出）→ 视同陈旧
          if (q) {  // 坏 .plc 自愈：deser 失败 → q=null → 落回重编译覆写
            q->module_name = pyl_str_new(vm, mn.data(), (uint32_t)mn.size(), false);
            p = q;
          }
        }
      }
    }
    if (!p) {
      p = pyl_compile(vm, src, len, found.c_str(), mn.c_str());
      if (!p) {
        free(src);
        pyl_error(vm, EXC_IMPORT, "compilation failed for module '%s'", name->data);
      }
      // 尝试写邻位 .plc（目录可写性只判一次：失败即 memo，进程内不再尝试）
      if (!from_archive && !plc_path.empty() && plc_cache_enabled()) {
        size_t sl = found.find_last_of("/\\");
        std::string dir = sl == std::string::npos ? std::string(".") : found.substr(0, sl);
        if (!plc_dir_remembered_bad(dir)) {
          bool ok = pyl_serialize(vm, p, plc_path.c_str(), false, false);  // v7 加密，保行号
          if (!ok) plc_remember_bad(dir);  // 只读目录/权限——记住，不再反复试
        }
      }
    }
    free(src);
    src = nullptr;  // R12：规范 §8 释放后置空
    std::string pkgdir;
    if (is_pkg) {  // __path__ = 目录包根（按末个 '/' 截断——.pyl/.py 两后缀通吃）
      size_t sl = found.rfind('/');
      pkgdir = sl == std::string::npos ? std::string(".") : found.substr(0, sl);
    }
    return exec_module_proto(vm, name, p, found.c_str(),
                             is_pkg ? pkgdir.c_str() : nullptr);
  }
  {
    const char* suffixes[2] = { "/__init__.plc", ".plc" };  // ⑤⑥ 字节码两形态
    for (int f = 0; f < 2; f++) {  // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
      bool pkg = f == 0;
      std::string ent = rel + suffixes[f];
      for (auto& r : roots) {  // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
        std::string cand = r + "/" + ent;
        uint32_t blen = 0;
        char* bc = is_plz_root(r)
                       ? pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &blen)
                       : read_file(cand.c_str(), &blen);
        if (!bc) continue;
        Proto* p = pyl_deserialize_buf(vm, (const uint8_t*)bc, blen, cand.c_str());
        free(bc);
        bc = nullptr;  // R12：规范 §8 释放后置空
        if (!p) continue;
        // p 到装入模块体（exec_module_proto——跑脚本）之前仅存 C 局部：先钉住
        PinGuard pq(vm, v_ptrv(p));
        // module_name 重锚：pyluac 恒盖 "__main__"——导入语境须还原为模块名（包加
        // 尾点），否则 .plc 内相对导入错解到顶层（存量缺口顺带闭合）
        std::string mn(name->data, name->len);
        if (pkg) mn.push_back('.');
        p->module_name = pyl_str_new(vm, mn.data(), (uint32_t)mn.size(), false);
        std::string pkgdir;
        if (pkg) pkgdir = cand.substr(0, cand.size() - strlen("/__init__.plc"));
        return exec_module_proto(vm, name, p, cand.c_str(),
                                 pkg ? pkgdir.c_str() : nullptr);
      }
    }
  }
  for (auto& r : roots) {  // ⑦ 二进制扩展 // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
    std::string cand = r + "/" + rel + ".pil";
    if (is_plz_root(r)) {
      std::string ent = rel + ".pil";
      if (!pyl_zip_locate(vm, r.c_str(), ent.c_str())) continue;
      char* real = pyl_zip_extract(vm, r.c_str(), ent.c_str());  // R12：规范 §8——判空后使用
      if (!real) continue;  // 解包失败（校验不过 / 写盘失败）：换下一个根，不拿空指针建串
      std::string keep(real);
      free(real);
      real = nullptr;  // R12：规范 §8 释放后置空
      return import_pil_module(vm, name, keep);
    }
    std::error_code ec;
    if (fs::is_regular_file(cand, ec))  // ec 重载（审核报告高危 29）
      return import_pil_module(vm, name, cand);
  }
  // 内嵌懒载回退（2026-11-23 ctypes 轮）：embed 构建下 LAZY 名单模块（threads/
  // ctypes…）无磁盘文件也可 import——七步探测全落空才到此（文件形态恒优先）。
  // 仅顶层名（内嵌形态无包语义；threads 特判在前已处理）
  if (!memchr(name->data, '.', name->len)) {
    Module* em = pyl_import_embedded(vm, name->data);
    if (em) return em;
  }
  pyl_error(vm, EXC_IMPORT, "No module named '%s'", name->data);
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
  RootScope scope(vm);  // item / full / base 三个新建名跨各自的重入保活（原三个句柄两条出口退役）
  scope.keep(v_ptrv(item));
  // full = dots + item → 绝对名
  std::string di(dots->data, dots->len);
  di.append(item->data, item->len);
  Str* rel = pyl_str_new(vm, di.data(), (uint32_t)di.size(), false);
  Str* full = pyl_resolve_import(vm, rel);
  scope.keep(v_ptrv(full));
  // 尝试一：full 作模块导入（失败/非模块 → 回落）
  Value fnv;
  if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, "__import__"), &fnv)) {
    Value args[1] = {v_ptrv(full)};
    Value out;
    int rc = pyl_pcall(vm, fnv, args, 1, &out);
    if (rc == 0 && v_is_ptr(out) && v_ptr(out)->tt == T_MODULE) {
      return out;
    }
    if (rc != 0 && !exc_is(vm, out, EXC_IMPORT)) {
      pyl_throw(vm, out);  // 子模块体内 SyntaxError/RuntimeError 等不得吞为 AttributeError（High-11）
    }
  }
  // 尝试二：dots → 基包；getattr item（缺失 → AttributeError）。
  // 基包先试真实导入（pkg.pyl），失败回落空包 Module（目录包无自身文件）
  Str* base = pyl_resolve_import(vm, pyl_str_new(vm, dots->data, dots->len, false));
  scope.keep(v_ptrv(base));
  Module* bm = nullptr;
  Value bmv;
  if (dict_get_str(vm, vm.modules, base, &bmv) && v_is_ptr(bmv) && v_ptr(bmv)->tt == T_MODULE) {
    bm = (Module*)v_ptr(bmv);
  } else {
    Value fnv2;
    if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, "__import__"), &fnv2)) {
      Value bargs[1] = {v_ptrv(base)};
      int rc2 = pyl_pcall(vm, fnv2, bargs, 1, &bmv);
      if (rc2 == 0 && v_is_ptr(bmv) && v_ptr(bmv)->tt == T_MODULE)
        bm = (Module*)v_ptr(bmv);
      else if (rc2 != 0 && !exc_is(vm, bmv, EXC_IMPORT))
        pyl_throw(vm, bmv);
    }
    if (!bm) bm = ensure_package(vm, base->data);  // 目录包（无自身 .pyl）
  }
  return pyl_getattr(vm, v_ptrv(bm), item);
}

static Value n_import(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !(v_is_ptr(vm.co->stack[args_base]) && v_ptr(vm.co->stack[args_base])->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__import__ expects module name");
  Str* name = pyl_resolve_import(vm, (Str*)v_ptr(vm.co->stack[args_base]));  // v0.7 相对名
  // 相对名新建产物无根（2026-11-23，n_import_rel 588-590 同型）：pyl_str_c 首驻留 /
  // pyl_import_module 全程（父包递归、exec_module_proto→pyl_call 常规 GC 点）均
  // 在 name 挂入 modules 之前——钉住全程
  PinGuard pn(vm, v_ptrv(name));
  if (str_eq(name, pyl_str_c(vm, "__future__"))) {  // v0.12：哑模块（注解恒源码串
    // 已是本语言语义；import 仅为 CPython 脚本兼容，future 特性不逐项区分）
    Value fv;
    if (dict_get_str(vm, vm.modules, name, &fv)) return fv;  // 缓存同对象
    Module* fm = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    fm->name = nullptr;  // 先清字段（2026-11-23 纪律）：gc_alloc 不清零
    fm->globals = nullptr;
    fm->name = name;
    fm->globals = pyl_new_dict(vm);
    static const char* FLAGS[] = {  // 常见 future 名（值恒 True——语义已内建或忽略）
      "annotations", "division", "print_function", "unicode_literals",
      "generator_stop", "nested_scopes", "generators", "with_statement",
      "absolute_import", "barry_as_FLUFL" };
    for (const char* fl : FLAGS)
      dict_set_str(vm, fm->globals, pyl_str_c(vm, fl), VAL_TRUE);
    dict_set_str(vm, vm.modules, name, v_ptrv(fm));
    return v_ptrv(fm);
  }
  return v_ptrv(pyl_import_module(vm, name));
}

void rt_register_import(VM& vm) {  // notneedpin
  // B 级（2026-11-23 NTH 收口轮同型，本轮补齐）：构造窗挂根 + 先清字段
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->name = pyl_str_c(vm, "__import__");
  n->fn = n_import;
  n->user = nullptr;
  dict_set_str(vm, vm.builtins, n->name, v_ptrv(n));
  Native* nr = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  nr->name = nullptr;
  nr->name = pyl_str_c(vm, "__import_rel__");  // v0.7 相对 from . import x
  nr->fn = n_import_rel;
  nr->user = nullptr;
  dict_set_str(vm, vm.builtins, nr->name, v_ptrv(nr));
}

}  // namespace pyl

