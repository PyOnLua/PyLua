// prelude.cpp — 预置脚本装载（v0.15 stdlib 文件化）：builtins 异常类层级（_prelude）
// + 脚本标准库模块。脚本源头 = 仓库 stdlib/ 目录（每模块一个 .pyl）。
//
// 装载主路径（默认）：bootstrap 从 sys.path 探测文件（<root>/<name>.pyl → .plc，
// 源先码后——与 import.cpp 五步探测序一致）。发现位 = build/Lib（build.sh/CMake
// 构建后拷贝；可执行经 <exe>/Lib 槽命中，CWD 无关）；部署形态 = 可执行 + Lib/ 同放
//（python.exe+Lib 同构），或 PYLUAPATH / 宿主 pyl_add_path 注入。
//
// 可选内嵌构建（须显式指定，2026-11-23）：./build.sh <mode> embed 自动跑
// tools/embed_stdlib.py gen 产 src/runtime/prelude_src.inc（.plc 字节码优先于 .pyl 源码；
// --plc-only 为纯字节码无明文形态）并定义 PYLUA_EMBED_STDLIB；优先用内嵌条目，deser
// 失败自愈降级文件探测。.inc 不检入仓库。
// 🔴 .inc 存在本身不生效——挂接由宏守卫（下方 #ifdef）：普通/缺省构建恒纯文件装载，
// 陈旧 .inc 残留不得静默翻转构建形态。
//
// PYLUA_NO_PRELUDE=1：跳过全部装载（裸 VM 调试——异常类不可用）。
// 幂等：rt_run_prelude/rt_run_script_modules 经缓存去重，pyl_load_stdlib 可重入。

#include "../pyl.h"
#include <string>
#include <vector>
#include <filesystem>
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace fs = std::filesystem;

namespace pyl {

// 内嵌挂接 = 双层守卫：须显式定义 PYLUA_EMBED_STDLIB（./build.sh <mode> embed）且 .inc 在位。
// 仅 .inc 存在而未定义宏 → 走下方桩（恒 miss → 文件装载），陈旧产物不生效；
// 定义了宏却缺 .inc → #error 响亮失败（显式请求不得静默降级）。
#ifdef PYLUA_EMBED_STDLIB
#if __has_include("prelude_src.inc")
#include "prelude_src.inc"  // 可选内嵌构建（tools/embed_stdlib.py gen 产物；勿手改）
#else
#error "PYLUA_EMBED_STDLIB defined but src/runtime/prelude_src.inc is missing — run: python tools/embed_stdlib.py gen"
#endif
#else
// 默认构建（无内嵌）：恒 miss → 文件装载
static int pyl_embedded_std(const char*, const char**, uint32_t*,  // notneedpin
                            const unsigned char**, uint32_t*) {
  return 0;
}
#endif

// ---- sys.path → 查找根（import.cpp 同源语义的轻量副本：bootstrap 期与
// pyl_load_stdlib 后期调用共用——读活表，PYLUAPATH 拆分项/宿主注入即时生效）----
static bool stdlib_is_plz(const std::string& r) {  // notneedpin
  if (r.size() < 4) return false;
  const char* e = r.c_str() + r.size() - 4;
  if (e[0] != '.' || (e[1] | 32) != 'p' || (e[2] | 32) != 'l' || (e[3] | 32) != 'z')
    return false;
  std::error_code ec;
  return fs::is_regular_file(r, ec);  // ec 重载：抛异常重载在 -fno-exceptions 下 std::terminate（审核报告高危 29）
}

static void stdlib_roots(VM& vm, std::vector<std::string>& roots) {  // notneedpin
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

// 文件探测：各 root 下 <stem>.pyl → 编译；再 <stem>.plc → 反序列化（源先码后，
// 每后缀遍历全部 roots——开发树不被旧 .plc 遮蔽；.plz 归档 root 读条目）。
// 全链未命中返回 nullptr；命中 .pyl 但编译失败 = FATAL abort（旧契约保持）；
// 坏 .plc（版本/CRC）deser 失败自愈继续。
static Proto* probe_stdlib_file(VM& vm, const char* stem,
                                const char* chunk, const char* modname) {
  std::vector<std::string> roots;
  stdlib_roots(vm, roots);
  const char* exts[2] = {".pyl", ".plc"};
  for (const char* ext : exts) {  // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
    std::string ent = std::string(stem) + ext;
    for (auto& r : roots) {  // nokeep: zip 查找 / 读取不跑用户代码（分类器保守判重入）
      bool z = stdlib_is_plz(r);
      uint32_t len = 0;
      char* buf = z ? pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &len)
                    : pyl_read_file((r + "/" + ent).c_str(), &len);
      if (!buf) continue;
      Proto* p = nullptr;
      // 看第 3 个字符：".pyl" 是 'y'、".plc" 是 'l'（两者的 ext[1] 都是 'p'——原先按 ext[1] 判，
      // .plc 分支是死代码：急载名单等模块只有 .plc 时被当成源码编译，必然 FATAL；
      // 2026-11-26，审核报告高危 25）
      if (ext[2] == 'y') {  // .pyl 源码
        p = pyl_compile(vm, buf, len, chunk, modname);
        if (!p) {
          free(buf);
          fprintf(stderr, "pylua: FATAL std module '%s' compilation failed (%s)\n",
                  stem, ent.c_str());
          abort();
        }
      } else {  // .plc 字节码：module_name 重锚（pyluac 恒盖 "__main__"）
        p = pyl_deserialize_buf(vm, (const uint8_t*)buf, len, ent.c_str());
        if (p) {
          p->module_name = pyl_str_c(vm, modname);
        }
      }
      free(buf);
      if (p) return p;
    }
  }
  return nullptr;
}

// 统一解析链（先到先用）：内嵌 PLC →（deser 失败自愈降级）内嵌 SRC → 文件探测
static Proto* resolve_std_proto(VM& vm, const char* stem,
                                const char* chunk, const char* modname) {
  const char* esrc = nullptr;
  uint32_t elen = 0;
  const unsigned char* eplc = nullptr;
  uint32_t eplen = 0;
  int kind = pyl_embedded_std(stem, &esrc, &elen, &eplc, &eplen);
  if (kind == 2) {
    Proto* q = pyl_deserialize_buf(vm, eplc, eplen, chunk);
    if (q) {
      q->module_name = pyl_str_c(vm, modname);
      return q;
    }
    // 坏内嵌 .plc 自愈：降级 SRC / 文件
  }
  if (kind == 1) {
    Proto* p = pyl_compile(vm, esrc, elen, chunk, modname);
    if (!p) {
      fprintf(stderr, "pylua: FATAL embedded std '%s' compilation failed\n", stem);
      abort();
    }
    return p;
  }
  return probe_stdlib_file(vm, stem, chunk, modname);
}

// ============================================================
// builtins 异常类层级（_prelude）：类定义/args/__str__/继承链全在脚本层（D9——
// 与用户类同一条语义路径）；EXC_MAP 把 19 个类回填 vm.exc_types[]——native 抛错
// 按 ExcKind 查表取 Type*，缺类 = 首个 raise 时空指针，故 abort fail-fast
// ============================================================
void rt_run_prelude(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;  // 调试开关：跳过 prelude（异常类不可用）
  if (vm.exc_types[EXC_BASE]) return;      // 幂等（pyl_load_stdlib 重入）
  Proto* p = resolve_std_proto(vm, "_prelude", "<prelude>", "__prelude__");
  if (!p) {
    // 裸 VM：无异常类（首个 raise 即崩）。stderr 提示部署形态。
    fprintf(stderr, "pylua: stdlib not found on sys.path (bare VM; place Lib/ beside "
                    "the executable, set PYLUAPATH, or build embedded: ./build.sh release embed)\n");
    return;
  }
  // 环境直接绑定 builtins：类定义落入内建命名空间。
  // 装载器挂根（作用域统一回收）：p 为调用方裸传参，fn 在压参入栈（成根）之前仅存
  // C 局部——二者都要跨下面的 pyl_call（跑 prelude 脚本——GC 点）
  RootScope scope(vm);
  scope.keep(v_ptrv(p));
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  scope.keep(v_ptrv(fn));
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));  // 数组指针先定（后经它预清）
  fn->p = nullptr;       // 先清（2026-11-23）：gc_alloc 不清零，半建对象被回收扫到时不读垃圾字段
  fn->nupvals = 0;       // 计数字段先行归零（垃圾上界=trav 越界读；upvals[0] 预空配 trav 判空）
  fn->upvals[0] = nullptr;
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;  // 字段不归零：漏初始化 = bind_args 解引用垃圾指针（本轮教训）
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(vm.builtins);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;  // u 已链入 pinned fn——无中间分配点，无需单独 pin
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  static const struct { ExcKind k; const char* name; } EXC_MAP[] = {
    {EXC_BASE, "BaseException"}, {EXC_EXCEPTION, "Exception"}, {EXC_TYPE, "TypeError"},
    {EXC_VALUE, "ValueError"}, {EXC_NAME, "NameError"}, {EXC_ATTRIBUTE, "AttributeError"},
    {EXC_KEY, "KeyError"}, {EXC_INDEX, "IndexError"}, {EXC_ZERODIV, "ZeroDivisionError"},
    {EXC_OVERFLOW, "OverflowError"}, {EXC_ARITH, "ArithmeticError"}, {EXC_STOPITER, "StopIteration"},
    {EXC_RUNTIME, "RuntimeError"}, {EXC_ASSERT, "AssertionError"}, {EXC_IO, "OSError"},  // v0.13 台账⑤：IOError=OSError 别名（prelude），EXC_IO 抛点归 OSError
    {EXC_IMPORT, "ImportError"}, {EXC_LOOKUP, "LookupError"},
    {EXC_UNICODE_ENC, "UnicodeEncodeError"}, {EXC_UNICODE_DEC, "UnicodeDecodeError"},
    {EXC_MEMORY, "MemoryError"},
  };
  for (auto& e : EXC_MAP) {
    Value v;
    if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, e.name), &v) && v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
      vm.exc_types[e.k] = (Type*)v_ptr(v);
    } else {
      fprintf(stderr, "pylua: FATAL prelude missing exception class %s\n", e.name);
      abort();
    }
  }
  // 预置 MemoryError 单例（2026-11-24）：分配器失败时零分配直抛（pyl_throw_oom）——
  // 现场构造异常在硬 OOM 下再分配即败。复用 pyl_make_exc（构造窗 pin 内含）；
  // vm.mem_err 即根（gc_mark_roots），赋值即挂根。CPython PyExc_MemoryError /
  // Lua G(L)->memerr 同型；per-VM（类对象 per-VM）。幂等：pyl_load_stdlib 重入不再建
  if (!v_is_ptr(vm.mem_err)) vm.mem_err = pyl_make_exc(vm, EXC_MEMORY, "out of memory");
  // NotImplemented 单例（2026-11-26）：prelude 以脚本类 NotImplementedType 的唯一实例落入
  // builtins；取回 VM 字段供二元/比较协议判定（v_is_notimpl）。vm.not_impl 即根
  //（gc_mark_roots）。prelude 缺位保持 NONE——判定恒假，协议行为同接入前
  vm.not_impl = VAL_NONE;
  dict_get_str(vm, vm.builtins, pyl_str_c(vm, "NotImplemented"), &vm.not_impl);
}

// ============================================================
// 脚本标准库模块：以独立模块 env 编译/反序列化执行——与用户 .pyl 同一条语义
// 路径（生成器/闭包/装饰器均可用）。注册先于执行（模块内自引用 import 经缓存
// 拿到部分填充 globals——循环导入语义同 import.cpp）
// ============================================================
static Module* exec_std_module(VM& vm, const char* name, Proto* p) {
  // 装载器挂根（作用域统一回收，import.cpp exec_module_proto 同型）：p 裸传参；
  // m、fn 在入根之前仅存 C 局部——都要跨下面的模块体执行（pyl_call——GC 点）
  RootScope scope(vm);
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
  m->name = pyl_str_c(vm, name);
  m->globals = pyl_new_dict(vm);
  setg("__name__", v_ptrv(m->name));
  dict_set_str(vm, vm.modules, m->name, v_ptrv(m));  // 注册先于执行（循环导入）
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
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(m->globals);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  return m;  // m 已注册 modules、fn 执行毕——作用域出口统一回收
}

// 名字 → 统一解析链 → 注册执行；未命中（内嵌/文件皆无）返回 nullptr
static Module* run_script_module(VM& vm, const char* name) {
  char chunk[64];
  snprintf(chunk, sizeof(chunk), "<std:%s>", name);
  Proto* p = resolve_std_proto(vm, name, chunk, name);
  if (!p) return nullptr;
  return exec_std_module(vm, name, p);
}

// 懒载内嵌回退（2026-11-23 ctypes 轮；import.cpp 磁盘探测落空后调用）：embed 构建
// 下 LAZY 名单模块（threads/ctypes…）无磁盘文件也可 import——文件形态恒优先
//（开发树不被内嵌副本遮蔽，回退仅在七步探测全落空后）。非 embed 构建恒 miss
//（桩 pyl_embedded_std 返回 0）。threads 走 import.cpp 特判挂点（需 natives 注入），
// 本通道服务其余懒载模块（如 ctypes）。
Module* pyl_import_embedded(VM& vm, const char* stem) {
  const char* esrc = nullptr;
  uint32_t elen = 0;
  const unsigned char* eplc = nullptr;
  uint32_t eplen = 0;
  int kind = pyl_embedded_std(stem, &esrc, &elen, &eplc, &eplen);
  if (kind == 0) return nullptr;
  char chunk[64];
  snprintf(chunk, sizeof chunk, "<std:%s>", stem);
  if (kind == 2) {
    Proto* q = pyl_deserialize_buf(vm, eplc, eplen, chunk);
    if (q) {
      PinGuard pq(vm, v_ptrv(q));  // L3：OOM 构造窗（resolve_std_proto 同型）
      q->module_name = pyl_str_c(vm, stem);
      return exec_std_module(vm, stem, q);
    }
    // 坏内嵌 .plc 自愈：降级 SRC（与 resolve_std_proto 同契约）
  }
  // 纯字节码内嵌（kind == 2 且无源码）而字节码读不出：没有源码可退（2026-11-26，中低危清单：
  // 此前拿 esrc == nullptr 去编译）。返回空 → 调用方按"找不到模块"处理
  if (!esrc) {
    fprintf(stderr, "pylua: embedded std '%s': bytecode unreadable, no source fallback\n", stem);
    return nullptr;
  }
  Proto* p = pyl_compile(vm, esrc, elen, chunk, stem);
  if (!p) {
    fprintf(stderr, "pylua: FATAL embedded std '%s' compilation failed\n", stem);
    abort();
  }
  return exec_std_module(vm, stem, p);
}

Value n_reduce(VM& vm, uint32_t args_base, int nargs, Dict* kw);  // runtime.cpp

void rt_run_script_modules(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;
  // 急载名单 + 装载序（依赖序：io 先于 gzip 的 import io；zlib native 已先行注册）。
  // 🔴 与 tools/embed_stdlib.py EAGER 两处同步（新增急载模块改两处）；懒载名单在
  // embed_stdlib.py LAZY（运行期零登记——import 自然探测，embed 构建经
  // pyl_import_embedded 回退）。脚本本体见 stdlib/<name>.pyl（源头，勿直接改本文件）
  static const char* STD_EAGER[] = {
    "itertools",
    "functools",
    "contextlib",   // 2026-11-22 借鉴轮 B：@contextmanager/suppress/closing/ExitStack
    "dataclasses",  // 2026-11-22 借鉴轮 B：@dataclass + json 三层互转（import json 需后置 zlib——见装载序注）
    "enum",         // 2026-11-22 借鉴轮 B：Enum/IntEnum（类装饰器形态）
    "heapq",        // 2026-11-22 借鉴轮 B：list 原地堆
    "bisect",       // 2026-11-22 借鉴轮 B：有序表二分
    "operator",     // 2026-11-22 借鉴轮 B：函数式运算符/取件器/attr_accessor
    "collections",
    "asyncio",     // v0.8：async/await 核心（无栈协程；I/O 底座 __aio_*/__net_*）
    "codecs",      // v0.11：encode/decode/lookup/open 形状层（本体在 native codec 底座）
    "datetime",    // v0.10：timedelta/timezone/datetime（D9 迁语言库）
    "subprocess",  // v0.11：os.system 直通 + 捕获/隐藏（Python 兼容形状子集）
    "argparse",    // v0.12：CLI 参数解析（CPython 子集）
    "io",          // v0.12：StringIO/BytesIO + IOBase 形状（gzip 依赖）
    "typing",      // v0.12：薄壳 + @typed 校验
    "pathlib",     // v0.12：Path 路径对象
    "logging",     // v0.12：日志（级别/格式/轮转）
    "socket",      // v0.12：同步 TCP（底座 __sock_*）
    "gzip",        // v0.13：gzip 容器层（over zlib）
    "zipfile",     // v0.13：zip 读写（底座 __zip_*）
  };
  for (const char* name : STD_EAGER) {  // nokeep: 每轮一个标准库模块（常数个），模块对象即产物
    Value mv0;
    if (dict_get_str(vm, vm.modules, pyl_str_c(vm, name), &mv0) &&
        v_is_ptr(mv0) && v_ptr(mv0)->tt == T_MODULE)
      continue;  // 幂等（pyl_load_stdlib 重入）：已装载跳过
    run_script_module(vm, name);
  }
  // threads 模块懒加载（v0.10）：首次 import threads 时经 import.cpp 挂点编译注入
  //（pyl_run_threads_module）——不 import 的程序保持 bootstrap 基线编译足迹
  //（规避存量 codegen 跨编译单元寄存器基址泄漏，tests/await_regs_bug_repro.pyl）
  // reduce 为 native（性能 + 语义精确）：注入 functools 模块
  {
    Value mv;
    if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "functools"), &mv) &&
        v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE) {
      Module* fm = (Module*)v_ptr(mv);
      // B 级（2026-11-23 NTH 收口轮同型，本轮补齐）：构造窗挂根 + 先清字段
      Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
      n->name = nullptr;
      n->name = pyl_str_c(vm, "reduce");
      n->fn = n_reduce;
      n->user = nullptr;
      dict_set_str(vm, fm->globals, n->name, v_ptrv(n));
    }
  }
}

// threads 懒加载入口（import.cpp 挂点）：解析 threads 脚本 + 注入 natives。
// 未命中 → 交回 import 磁盘探测（用户 threads.pyl——无 __th_* natives，语义自担）
void pyl_run_threads_module(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;
  Value mv;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "threads"), &mv))
    return;  // 已加载
  Module* m = run_script_module(vm, "threads");
  if (m) rt_register_threads(vm);
}

// 宿主补装载（v0.15）：vm_create 期 bootstrap 找不到 stdlib（移动端随包资源位、
// 自定义 Lib 布局）时——pyl_add_path 注入路径后调用本函数补齐。幂等可重入
void pyl_load_stdlib(VM& vm) {
  rt_run_prelude(vm);
  rt_run_script_modules(vm);
}

}  // namespace pyl
