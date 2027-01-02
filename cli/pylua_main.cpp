// pylua_main.cpp — CLI：运行脚本 / -c 内联代码 / REPL / --test-suite 一致性测试。
// 安全约定：目录遍历用 std::filesystem（不拼 shell）；捕获输出读取设上限（1MB）。

#include "pyl.h"
#include "core/fs_path.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

using namespace pyl;

// ---- CLI GC 配置（env 在 vm_create 读取；这里在创建后覆盖，后写者胜） ----
struct GcCliConfig {
  bool has_young = false;
  size_t young = 0;
  bool has_fill = false;
  uint32_t fill = 90;
  bool has_minor = false;
  uint32_t minor_pct = 25;
  bool has_stepmul = false;
  uint32_t stepmul_pct = 50;
  bool has_old_limit = false;
  size_t old_limit = 0;
  bool has_growth = false;
  uint32_t growth_pct = 200;
  bool has_minors = false;
  uint32_t min_minors = 16;
  bool has_min_kb = false;
  size_t min_kb = 1024;
  bool has_auto = false;
  bool auto_on = false;
};
static GcCliConfig g_gc_cli;

static void apply_gc_cli(VM* vm) {
  if (!vm) return;
  if (g_gc_cli.has_young) pyl_gc_set_young(*vm, g_gc_cli.young);
  if (g_gc_cli.has_fill) pyl_gc_set_young_fill(*vm, g_gc_cli.fill);
  if (g_gc_cli.has_minor) pyl_gc_set_minor_pct(*vm, g_gc_cli.minor_pct);
  if (g_gc_cli.has_stepmul) pyl_gc_set_stepmul_pct(*vm, g_gc_cli.stepmul_pct);
  if (g_gc_cli.has_old_limit) pyl_gc_set_old_limit(*vm, g_gc_cli.old_limit);
  if (g_gc_cli.has_growth || g_gc_cli.has_minors || g_gc_cli.has_min_kb) {
    uint32_t growth = g_gc_cli.growth_pct;
    uint32_t minors = g_gc_cli.min_minors;
    size_t min_bytes = g_gc_cli.min_kb * 1024;
    pyl_gc_get_major_policy(*vm, &growth, &minors, &min_bytes);
    if (g_gc_cli.has_growth) growth = g_gc_cli.growth_pct;
    if (g_gc_cli.has_minors) minors = g_gc_cli.min_minors;
    if (g_gc_cli.has_min_kb) min_bytes = g_gc_cli.min_kb * 1024;
    pyl_gc_set_major_policy(*vm, growth, minors, min_bytes);
  }
  if (g_gc_cli.has_auto) pyl_gc_set_young_auto(*vm, g_gc_cli.auto_on);
}

static VM* cli_vm_create() {
  VM* vm = ::pyl::vm_create();
  if (!vm) return nullptr;
  apply_gc_cli(vm);
  return vm;
}

static FILE* cli_tmpfile() {
#ifdef _WIN32
  wchar_t dir[MAX_PATH], path[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, dir);
  if (n == 0 || n >= MAX_PATH) return tmpfile();
  if (GetTempFileNameW(dir, L"pyl", 0, path) == 0) return tmpfile();
  return _wfopen(path, L"w+bD");
#else
  return tmpfile();
#endif
}

static void print_usage(FILE* f) {
  fputs(
      "usage: pylua [options] [script.py [args...]]\n"
      "\n"
      "Run a PyLua script, inline code, or start the interactive REPL.\n"
      "\n"
      "options:\n"
      "  -h, --help                   show this help message and exit\n"
      "      --version                show version information and exit\n"
      "  -c CODE                      execute CODE (following args go to sys.argv)\n"
      "  -m MODULE                    import MODULE and call its main() (following args go to sys.argv)\n"
      "      --source-encoding ENC    source file encoding (default: UTF-8)\n"
      "      --pdb                    enter the debugger at the script's first line\n"
      "      --test-suite DIR         run consistency tests from DIR\n"
      "      --precompile-imports DIR precompile imported modules in DIR to .plc\n"
      "\n"
      "GC options:\n"
      "      --gc-young=KB            young generation size in KiB (0 disables)\n"
      "      --gc-fill-pct=N          young fill threshold percentage (1-100)\n"
      "      --gc-minor-pct=N         minor GC step percentage (1-10000)\n"
      "      --gc-stepmul-pct=N       GC step multiplier percentage (1-100000)\n"
      "      --gc-old-limit=KB        old generation soft limit in KiB\n"
      "      --gc-major-growth-pct=N  major GC heap growth percentage\n"
      "      --gc-major-minors=N      minimum minor GCs between major GCs\n"
      "      --gc-major-min-kb=KB     minimum heap growth before major GC\n"
      "      --gc-young-auto[=0|1]    enable/disable automatic young sizing\n"
      "\n"
      "With no script, start the REPL.\n",
      f);
}

static void print_version() {
  printf("PyLua %s\n", PYLUA_VERSION);
  printf("VM version: %d\n", PYL_PLC_VER_PLAIN);
  printf("ABI version: %d\n", PYL_ABI_VERSION);
}

static const char* opt_value(const char* arg, const char* name) {
  size_t n = strlen(name);
  if (strncmp(arg, name, n) != 0 || arg[n] != '=') return nullptr;
  return arg + n + 1;
}

// 严格十进制整数解析：整串必须消费完、无溢出（atol 会把 "abc" 静默当 0，审计-11 L9）
static bool parse_cli_long(const char* s, long* out) {
  if (!s || !*s) return false;
  errno = 0;
  char* end = nullptr;
  long v = strtol(s, &end, 10);
  if (errno != 0 || !end || *end != '\0') return false;
  *out = v;
  return true;
}

// 整文件读入唯一实身 = pyl_read_file（import.cpp；判空口径 2026-11-26 高危 37 同款）
static char* read_file(const char* path, uint32_t* out_len) {
  return pyl_read_file(nullptr, path, out_len); // CLI 无 VM 上下文：malloc 口径，调用方 free
}

// 行尾归一（去 \r）：tmpfile 为二进制模式，与文本期望比对前统一
static std::string norm_eol(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s)
    if (c != '\r') out.push_back(c);
  return out;
}

// 受限读取捕获的输出（上限 cap_bytes）
static std::string read_capped(FILE* f, size_t cap_bytes) {
  std::string out;
  out.reserve(4096);
  rewind(f);
  char buf[4096];
  size_t n;
  while (out.size() < cap_bytes && (n = fread(buf, 1, sizeof(buf), f)) > 0) {
    if (out.size() + n > cap_bytes) n = (size_t)(cap_bytes - out.size());
    out.append(buf, n);
  }
  return out;
}

// 脚本文件的 __file__ 串：绝对化（CPython 3.9+ 同语义）+ UTF-8。
// 返回 malloc 串；OOM / 失败回落 script 原串（调用方按 != script 决定是否 free）
static const char* script_file_str(const char* script) {
  char* abs = pyl_abs_path(script);
  return abs ? abs : script;
}

// 脚本所在目录：按字节截取末个分隔符之前（根目录 = "/" 或 "\"；无目录 → 空串）。
// 🔴 不走 fs::path：MinGW 下其窄→宽转换只认 C 本地序，非 ASCII 的 ACP 路径（中文脚本名/目录）会抛
// 异常——-fno-exceptions 构建下即静默 abort（rc=3，无任何输出）。
static std::string script_dir_of(const char* script) {
  const char* sep = strrchr(script, '/');
#ifdef _WIN32
  const char* bs = strrchr(script, '\\');
  if (bs && (!sep || bs > sep)) sep = bs;
#endif
  if (!sep) return std::string();
  std::string dir(script, (size_t)(sep - script));
  if (dir.empty()) dir.assign(1, *sep);
  return dir;
}

// ---------------- 一致性测试 runner ----------------
// 目录下每个带同名 .out 的 .pyl 是一个用例（输出须与 .out 逐字节一致）；没有 .out 的 .pyl 是被
// 用例 import 的辅助模块，不当用例跑（此前恒判 FAIL，套件基线长期带 8 个假失败）

// 邻位 .plc 预编译：只编“被 import 的模块”（无同名 .out 的 .pyl/.py），
// suite 入口文件由 runner 每次源码编译（.plc 反序列化会改变字符串常量身份，
// 313/331/332/333 的 `is` 断言依赖编译期去重边界）。
static int precompile_imports(const char* dir) {
  VM* vm = cli_vm_create();
  if (!vm) {
    fprintf(stderr, "pylua: out of memory\n");
    return 1;
  }
  uint32_t done = 0, skip = 0, fail = 0;
  std::error_code ec;
  for (auto& entry : fs::recursive_directory_iterator(fs_path_of(dir), ec)) {
    if (!entry.is_regular_file(ec)) continue;
    auto p = entry.path();
    auto ext = p.extension();
    if (ext != ".pyl" && ext != ".py") continue;
    std::string src = fs_path_u8(p);
    std::string stem = src.substr(0, src.size() - ext.string().size());  // .pyl=4/.py=3（审计-11 H16）
    std::error_code eo;
    if (fs::is_regular_file(fs_path_of(stem + ".out"), eo)) continue;  // suite 入口
    std::string plc = stem + ".plc";
    std::error_code e1, e2;
    auto ts = fs::last_write_time(fs_path_of(src), e1);
    auto tp = fs::last_write_time(fs_path_of(plc), e2);
    if (!e1 && !e2 && tp >= ts) { skip++; continue; }
    uint32_t len = 0;
    char* buf = read_file(src.c_str(), &len);
    if (!buf) {
      fail++;
      fprintf(stderr, "precompile: cannot read %s\n", src.c_str());
      continue;
    }
    Proto* proto = pyl_compile(*vm, buf, len, src.c_str(), "__main__");
    free(buf);
    bool wrote = proto && pyl_serialize(*vm, proto, plc.c_str(), true, false);
    if (!wrote) {
      fail++;
      std::error_code rm_ec;
      fs::remove(fs_path_of(plc), rm_ec);
      fprintf(stderr, "precompile: FAIL %s\n", src.c_str());
      continue;
    }
    done++;
    if ((done & 63u) == 0) gc_full(*vm);  // 编译产物不跨文件保留：周期性回收
  }
  vm_destroy(vm);
  if (ec) {
    fprintf(stderr, "pylua: cannot list %s\n", dir);
    return 2;
  }
  printf("== precompile %s: %u compiled, %u up-to-date, %u failed ==\n", dir, done, skip, fail);
  return fail ? 1 : 0;
}

static int run_suite(const char* dir) {
  std::vector<std::string> files;
  std::error_code ec;
  for (auto& entry : fs::directory_iterator(fs_path_of(dir), ec)) {
    if (!entry.is_regular_file(ec)) continue;  // ec 重载（2026-11-26，审核报告高危 29）
    auto p = entry.path();
    if (p.extension() == ".pyl") files.push_back(fs_path_u8(p));
  }
  if (ec) {
    fprintf(stderr, "pylua: cannot list %s\n", dir);
    return 2;
  }
  std::sort(files.begin(), files.end());
  // 分片并行（2026-12-05）：PYLUA_SUITE_SHARD=i/n 只跑 file_index % n == i 的用例。
  // 每个 shard 是独立进程，VM/线程/环境互不影响；用例数按文件下标均衡。
  int shard = 0, shards = 1;
  if (const char* sh = getenv("PYLUA_SUITE_SHARD")) {
    int si = 0, sn = 0;
    if (sscanf(sh, "%d/%d", &si, &sn) == 2 && sn > 0 && si >= 0 && si < sn) {
      shard = si;
      shards = sn;
    }
  }
  std::error_code cwd_ec;
  fs::path cwd0 = fs::current_path(cwd_ec);  // 每个用例结束恢复 CWD（chdir 用例不得污染后续）
  const char* only_env = getenv("PYLUA_SUITE_ONLY");   // 只跑文件名含任一子串的用例（逗号分隔）
  const char* skip_env = getenv("PYLUA_SUITE_SKIP");   // 跳过文件名含任一子串的用例（逗号分隔）
  auto env_match = [](const char* env, const char* base) {
    if (!env || !*env) return false;
    std::string s(env), b(base);
    size_t p = 0;
    while (p <= s.size()) {
      size_t q = s.find(',', p);
      std::string pat = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
      if (!pat.empty() && b.find(pat) != std::string::npos) return true;
      if (q == std::string::npos) break;
      p = q + 1;
    }
    return false;
  };
  int pass = 0, fail = 0, helpers = 0;
  for (size_t fi = 0; fi < files.size(); fi++) {
    if (shards > 1 && (int)(fi % (size_t)shards) != shard) continue;
    auto& f = files[fi];
    {
      size_t sl = f.find_last_of("/\\");
      const char* base = sl == std::string::npos ? f.c_str() : f.c_str() + sl + 1;
      if (only_env && *only_env && !env_match(only_env, base)) continue;
      if (skip_env && *skip_env && env_match(skip_env, base)) continue;
    }
    std::string outpath = f.substr(0, f.size() - 4) + ".out";
    if (!fs::is_regular_file(fs_path_of(outpath), ec)) {  // 辅助模块
      helpers++;
      continue;
    }
    uint32_t len = 0;
    char* src = read_file(f.c_str(), &len);
    if (!src) continue;
    uint32_t outlen = 0;
    char* expect = read_file(outpath.c_str(), &outlen);
    VM* vm = cli_vm_create();
    if (!vm) {
      fprintf(stderr, "pylua: out of memory\n");
      free(src);
      free(expect);
      return 1;
    }
    // 脚本目录入 import 查找序（与 CLI 脚本路径一致；threads spawn 的子 VM 经
    // script_dir 继承找到套件内辅助模块，v0.10）
    {
      std::string dir = script_dir_of(f.c_str());
      if (!dir.empty()) pyl_set_script_dir(*vm, dir.c_str());
    }
    FILE* cap = cli_tmpfile();
    if (!cap) {  // 判空（2026-11-26，审核报告高危 37）：原先直接当 vm.out / errout 用
      fprintf(stderr, "pylua: cannot create temporary file\n");
      vm_destroy(vm);
      free(src);
      free(expect);
      return 2;
    }
    vm->out = cap;
    vm->errout = cap;
    // __file__ = 用例文件绝对路径（与 "pylua 用例.pyl" 同语义）
    const char* mfile = script_file_str(f.c_str());
    int rc = pyl_run_source(*vm, src, len, f.c_str(), mfile);
    if (mfile != f.c_str()) free((void*)mfile);
    fflush(cap);
    std::string got = read_capped(cap, 1024 * 1024);
    fclose(cap);
    bool ok = rc == 0 && expect && norm_eol(got) == norm_eol(std::string(expect, outlen));
    if (ok) {
      printf("PASS %s\n", f.c_str());
      pass++;
    } else {
      printf("FAIL %s\n", f.c_str());
      if (rc != 0) printf("  (runtime error, rc=%d)\n", rc);
      printf("  expected: [%.200s]\n", expect ? expect : "");
      printf("  got     : [%.200s]\n", got.c_str());
      fail++;
    }
    free(src);
    free(expect);
    pyl_threads_shutdown(true);  // threads（v0.10）：先 join 未收尾线程再销毁主 VM，防跨堆/输出串扰
    vm_destroy(vm);
    if (!cwd_ec) {  // 恢复用例前的 CWD（476 等 chdir 用例）
      std::error_code rec;
      fs::current_path(cwd0, rec);
    }
  }
  if (shards > 1)
    printf("== suite[%d/%d]: %d passed, %d failed, %d helper modules skipped ==\n", shard, shards,
           pass, fail, helpers);
  else
    printf("== suite: %d passed, %d failed, %d helper modules skipped ==\n", pass, fail, helpers);
  return fail ? 1 : 0;
}

// ---------------- REPL ----------------
// weakref.finalize 的 atexit 语义：进程正常退出前运行仍存活且 atexit=True 的 finalizer。
// 仅在 weakref 模块已装载时调用；异常由保护调用收口，不影响退出码。
static void cli_atexit_body(VM& vm, void*) {
  Module* wm = pyl_import_module(vm, pyl_str_c(vm, "weakref"));
  if (!wm || !wm->globals) return;
  Value f;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, wm->globals), pyl_str_c(vm, "_run_exitfuncs"), &f)) return;
  if (!v_is_ptr(f)) return;
  pyl_call(vm, f, nullptr, 0);
}
static void cli_run_atexit(VM* vm) {
  Value exc = VAL_NONE;
  if (pyl_pcall_native(*vm, cli_atexit_body, nullptr, &exc) != 0)
    fprintf(stderr, "pylua: atexit handler failed: %s\n", pyl_type_name(*vm, exc));
}
static bool repl_read_line(std::string& out) {
  out.clear();
  char chunk[1024];
  while (fgets(chunk, sizeof(chunk), stdin)) {
    out += chunk;
    if (!out.empty() && out.back() == '\n') return true;
  }
  return !out.empty();
}

static bool repl_needs_more(const std::string& buf, bool in_block) {
  int parens = 0;
  char quote = 0;
  bool triple = false;
  bool in_comment = false;
  bool esc = false;
  for (size_t i = 0; i < buf.size(); ++i) {
    char c = buf[i];
    if (in_comment) {
      if (c == '\n') in_comment = false;
      continue;
    }
    if (quote) {
      if (esc) {
        esc = false;
      } else if (c == '\\') {
        esc = true;
      } else if (triple) {
        if (c == quote && i + 2 < buf.size() && buf[i + 1] == quote && buf[i + 2] == quote) {
          quote = 0;
          triple = false;
          i += 2;
        }
      } else if (c == quote || c == '\n') {
        quote = 0;
      }
      continue;
    }
    if (c == '#') {
      in_comment = true;
    } else if (c == '\'' || c == '"') {
      if (i + 2 < buf.size() && buf[i + 1] == c && buf[i + 2] == c) {
        quote = c;
        triple = true;
        i += 2;
      } else {
        quote = c;
        triple = false;
      }
    } else if (c == '(' || c == '[' || c == '{') {
      parens++;
    } else if (c == ')' || c == ']' || c == '}') {
      parens--;
    }
  }
  if (parens > 0 || quote != 0) return true;
  size_t end = buf.size();
  while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == '\r')) end--;
  char last = end > 0 ? buf[end - 1] : 0;
  if (last == ':' || last == '\\') return true;
  if (in_block) {
    // 处于复合语句块中：需要空行（最新一行仅空白）才结束块
    size_t ls = end;
    while (ls > 0 && buf[ls - 1] != '\n') ls--;
    bool blank = true;
    for (size_t i = ls; i < end; ++i) {
      if (buf[i] != ' ' && buf[i] != '\t') {
        blank = false;
        break;
      }
    }
    if (!blank) return true;
  }
  return false;
}

static int repl() {
  VM* vm = cli_vm_create();
  if (!vm) {
    fprintf(stderr, "pylua: out of memory\n");
    return 1;
  }
  // 版本接 PYLUA_VERSION 单一来源（pyl.h）；连字符用 ASCII——em-dash 的 UTF-8 字节
  // 经裸 printf 直出在 GBK 控制台显乱码（鈥?），重定向管道/文件亦保持纯 ASCII
#ifdef _WIN32
  printf("PyLua %s (PyOnLua project) - REPL. Ctrl+Z + Enter to exit.\n", PYLUA_VERSION);
#else
  printf("PyLua %s (PyOnLua project) - REPL. Ctrl+D to exit.\n", PYLUA_VERSION);
#endif
  // 持久全局环境（跨轮共享）：非移动老年代分配——裸 Dict* 跨多轮 pyl_run_source_env，
  // 若在 young 出生，任意一轮 minor 都会搬走它，下一轮传入旧地址即悬垂（审计-11 C5）。
  // 运行期间由 pyl_run_source_env 的 RootScope 扎根，首轮后另经 __main__ Module.globals 持久可达。
  Dict* env = pyl_new_dict_old(*vm);
  std::string buf;
  bool in_block = false;
  while (true) {
    fputs(buf.empty() ? ">>> " : "... ", stdout);
    fflush(stdout);
    std::string line;
    if (!repl_read_line(line)) break;
    buf += line;
    if (repl_needs_more(buf, in_block)) {
      in_block = true;
      continue;
    }
    in_block = false;
    // 表达式自动回显：顶层为单表达式时执行 print(repr(buf))（AST 级判定，
    // 排除赋值/def/class 等语句；副作用仅在 wrapped 中发生一次）
    bool is_expr;
    {
      FILE* cap_syn = cli_tmpfile();
      FILE* saved_err = vm->errout;
      if (cap_syn) {  // 判空（审核报告高危 37）：建不出临时文件就不做表达式回显
        vm->errout = cap_syn;
        is_expr = pyl_repl_is_expr(*vm, buf.data(), (uint32_t)buf.size(), "<repl-echo>");
        vm->errout = saved_err;
        fclose(cap_syn);
      } else {
        is_expr = false;
      }
    }
    std::string wrapped = "print(repr(" + buf + "))\n";
    const std::string& run = is_expr ? wrapped : buf;
    if (getenv("PYLUA_REPL_DEBUG"))
      fprintf(stderr, "[repl] buf=[%s] is_expr=%d\n", buf.c_str(), (int)is_expr);
    pyl_run_source_env(*vm, run.data(), (uint32_t)run.size(), "<repl>", ::pyl::root_arg<Dict>(*vm, env));
    if (vm->exit_requested) {  // sys.exit/quit/exit：未捕获 SystemExit 结束 REPL
      int rc = vm->exit_code;
      cli_run_atexit(vm);
      pyl_threads_shutdown(true);
      vm_destroy(vm);
      return rc;
    }
    buf.clear();
  }
  cli_run_atexit(vm);
  pyl_threads_shutdown(true);  // 非守护线程 join（对齐 -c/脚本路径，CPython REPL 退出语义）
  vm_destroy(vm);
  return 0;
}

// --pdb：导入 pdb 并以首行单步开始（settrace 后端；脚本 __main__/sys.argv/脚本目录语义不变）
static void cli_enable_pdb_body(VM& vm, void*) {
  Module* pm = pyl_import_module(vm, pyl_str_c(vm, "pdb"));
  if (!pm) return;
  Value cls;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, pm->globals), pyl_str_c(vm, "Pdb"), &cls)) return;
  Value inst = pyl_call(vm, cls, nullptr, 0);
  uint32_t pin = gc_pin(vm, inst);
  Value st;
  if (pyl_trygetattr(vm, inst, pyl_str_c(vm, "set_trace"), &st))
    pyl_call(vm, st, nullptr, 0);
  gc_unpin(vm, pin);
}
static void cli_enable_pdb(VM* vm) {
  // 受保护调用：pdb 导入/执行异常（含 OOM）不得 longjmp 到 fatal_jb 被误报成初始化 OOM，
  // 也不得跳过后续正常启动（审计-11 M15）。
  Value exc = VAL_NONE;
  if (pyl_pcall_native(*vm, cli_enable_pdb_body, nullptr, &exc) != 0)
    fprintf(stderr, "pylua: --pdb initialization failed: %s\n", pyl_type_name(*vm, exc));
}

int main(int argc, char** argv) {
  setvbuf(stderr, nullptr, _IONBF, 0);  // 崩溃前诊断不因缓冲丢失
  try {
#ifdef _WIN32
  // -c 实参 ANSI→UTF-8（2026-11-23）：Windows CRT 给 main 的是 ACP（如 cp936）编码
  // argv，而 -c 代码串与其后程序实参属 str 域（VM 恒 UTF-8）——不转则中文按 GBK
  // 字节误读成乱码。**只在此处做一次**：下方 argv 全量 ACP→UTF-8 覆盖 -c 区域，
  // 旧的两段式转码会把中文二次编码（审计-11 H16）。
#endif
#ifdef _WIN32
  // 崩溃地址捕获（调试辅助）：segfault 时打印异常码+地址（配合 addr2line 定位）
  SetUnhandledExceptionFilter(+[](EXCEPTION_POINTERS* ep) -> LONG {
    HMODULE h = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)ep->ExceptionRecord->ExceptionAddress, &h);
    fprintf(stderr, "CRASH code=0x%lx addr=%p base=%p rva=%lx\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode,
            ep->ExceptionRecord->ExceptionAddress, (void*)h,
            (unsigned long)((char*)ep->ExceptionRecord->ExceptionAddress - (char*)h));
    void* frames[24];
    USHORT n = CaptureStackBackTrace(0, 24, frames, nullptr);
    fprintf(stderr, "BACKTRACE %u frames (rva):\n", (unsigned)n);
    for (USHORT i = 0; i < n; i++)
      fprintf(stderr, "  #%u %p rva=%lx\n", (unsigned)i, frames[i],
              (unsigned long)((char*)frames[i] - (char*)h));
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
  });
  // 排障增强（opt-in）：PYLUA_CRASH_DUMP=1/<路径> 时在文本法证之外再写 minidump
  //（跨线程现场，定位 winpthreads 启动竞态一类只在并发下出现的崩溃）
  pyl_install_crash_dump("pylua");
#endif
  // 新轨：装载期错误走 PylThrown + 顶层 main 的 catch，不再设置非局部跳转锚。
#ifdef _WIN32
  std::vector<std::string> u8_args;
  std::vector<char*> u8_argv;
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (wargv && wargc > 0) {
    u8_args.resize((size_t)wargc);
    u8_argv.resize((size_t)wargc + 1, nullptr);
    for (int i = 0; i < wargc; i++) {
      char* u = pyl_wide_to_u8(wargv[i], (uint32_t)wcslen(wargv[i]));
      if (u) {
        u8_args[(size_t)i] = u;
        free(u);
      } else {
        char* fb = i < argc ? pyl_acp_to_u8(argv[i]) : nullptr;
        if (fb) {
          u8_args[(size_t)i] = fb;
          free(fb);
        } else if (i < argc) {
          u8_args[(size_t)i] = argv[i];
        }
      }
      u8_argv[(size_t)i] = &u8_args[(size_t)i][0];
    }
    LocalFree(wargv);
    argc = wargc;
    argv = u8_argv.data();
  } else {
    if (wargv) LocalFree(wargv);
    u8_args.resize((size_t)argc);
    u8_argv.resize((size_t)argc + 1, nullptr);
    for (int i = 0; i < argc; i++) {
      char* u = pyl_acp_to_u8(argv[i]);
      if (u) {
        u8_args[(size_t)i] = u;
        free(u);
      } else {
        u8_args[(size_t)i] = argv[i];
      }
      u8_argv[(size_t)i] = &u8_args[(size_t)i][0];
    }
    argv = u8_argv.data();
  }
#endif
  const char* suite_dir = nullptr;
  const char* precompile_imports_arg = nullptr;
  const char* inline_code = nullptr;
  const char* module = nullptr;        // -m MODULE：导入模块并调用其 main()
  const char* script = nullptr;
  const char* src_encoding = nullptr;  // v0.11：非 UTF-8 源文件（如 GBK 保存的中文脚本）
  bool use_pdb = false;                // --pdb：在脚本首行进入本地调试器
  int script_idx = 0, inline_idx = 0, module_idx = 0;  // v0.12：sys.argv 填充用（参数原样透传给脚本）
  for (int i = 1; i < argc; i++) {
    // 脚本名之后的参数归脚本（sys.argv 原样透传），不再解释为解释器选项（2026-11-26，中低危清单：
    // 此前 pylua script.pyl -c "…" 会改去执行 -c 的代码、脚本不跑；--test-suite X 被当成测试目录）
    if (script) break;
    if (strcmp(argv[i], "--") == 0) {
      if (i + 1 < argc) { script = argv[i + 1]; script_idx = i + 1; }
      break;
    }
    else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      print_usage(stdout);
      return 0;
    }
    else if (strcmp(argv[i], "--version") == 0) {
      print_version();
      return 0;
    }
    else if (strcmp(argv[i], "--test-suite") == 0 && i + 1 < argc) suite_dir = argv[++i];
    else if (strcmp(argv[i], "--test-suite") == 0) {
      fprintf(stderr, "pylua: --test-suite requires a directory\n"); return 2;
    }
    else if (strcmp(argv[i], "--precompile-imports") == 0 && i + 1 < argc) precompile_imports_arg = argv[++i];
    else if (strcmp(argv[i], "--precompile-imports") == 0) {
      fprintf(stderr, "pylua: --precompile-imports requires a directory\n"); return 2;
    }
    else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) { inline_idx = i; inline_code = argv[++i]; break; }  // -c 之后归 sys.argv（第二轮审核 Reg-11）
    else if (strcmp(argv[i], "-c") == 0) {
      fprintf(stderr, "pylua: -c requires a code argument\n"); return 2;
    }
    else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) { module_idx = i; module = argv[++i]; break; }  // 同 -c：之后归模块
    else if (strcmp(argv[i], "-m") == 0) {
      fprintf(stderr, "pylua: -m requires a module name\n"); return 2;
    }
    else if (strcmp(argv[i], "--source-encoding") == 0 && i + 1 < argc) src_encoding = argv[++i];
    else if (strcmp(argv[i], "--source-encoding") == 0) {
      fprintf(stderr, "pylua: --source-encoding requires an encoding name\n"); return 2;
    }
    else if (strcmp(argv[i], "--pdb") == 0) use_pdb = true;
    else if (const char* v = opt_value(argv[i], "--gc-young")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 0 || (uint64_t)n > (uint64_t)SIZE_MAX / 1024) {
        fprintf(stderr, "pylua: invalid --gc-young=%s\n", v); return 2;
      }
      g_gc_cli.has_young = true;
      g_gc_cli.young = (size_t)n * 1024;
    } else if (const char* v = opt_value(argv[i], "--gc-fill-pct")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 1 || n > 100) {
        fprintf(stderr, "pylua: invalid --gc-fill-pct=%s\n", v); return 2;
      }
      g_gc_cli.has_fill = true;
      g_gc_cli.fill = (uint32_t)n;
    } else if (const char* v = opt_value(argv[i], "--gc-minor-pct")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 1 || n > 10000) {
        fprintf(stderr, "pylua: invalid --gc-minor-pct=%s\n", v); return 2;
      }
      g_gc_cli.has_minor = true;
      g_gc_cli.minor_pct = (uint32_t)n;
    } else if (const char* v = opt_value(argv[i], "--gc-stepmul-pct")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 1 || n > 100000) {
        fprintf(stderr, "pylua: invalid --gc-stepmul-pct=%s\n", v); return 2;
      }
      g_gc_cli.has_stepmul = true;
      g_gc_cli.stepmul_pct = (uint32_t)n;
    } else if (const char* v = opt_value(argv[i], "--gc-old-limit")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 0 || (uint64_t)n > (uint64_t)SIZE_MAX / 1024) {
        fprintf(stderr, "pylua: invalid --gc-old-limit=%s\n", v); return 2;
      }
      g_gc_cli.has_old_limit = true;
      g_gc_cli.old_limit = (size_t)n * 1024;
    } else if (const char* v = opt_value(argv[i], "--gc-major-growth-pct")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 1 || n > 100000) {
        fprintf(stderr, "pylua: invalid --gc-major-growth-pct=%s\n", v); return 2;
      }
      g_gc_cli.has_growth = true;
      g_gc_cli.growth_pct = (uint32_t)n;
    } else if (const char* v = opt_value(argv[i], "--gc-major-minors")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 1 || n > 1000000) {
        fprintf(stderr, "pylua: invalid --gc-major-minors=%s\n", v); return 2;
      }
      g_gc_cli.has_minors = true;
      g_gc_cli.min_minors = (uint32_t)n;
    } else if (const char* v = opt_value(argv[i], "--gc-major-min-kb")) {
      long n;
      if (!parse_cli_long(v, &n) || n < 0 || (uint64_t)n > (uint64_t)SIZE_MAX / 1024) {
        fprintf(stderr, "pylua: invalid --gc-major-min-kb=%s\n", v); return 2;
      }
      g_gc_cli.has_min_kb = true;
      g_gc_cli.min_kb = (size_t)n;
    } else if (strcmp(argv[i], "--gc-young-auto") == 0) {
      g_gc_cli.has_auto = true;
      g_gc_cli.auto_on = true;
    } else if (const char* v = opt_value(argv[i], "--gc-young-auto")) {
      if (strcmp(v, "0") != 0 && strcmp(v, "1") != 0) {
        fprintf(stderr, "pylua: invalid --gc-young-auto=%s (expected 0 or 1)\n", v);
        return 2;
      }
      g_gc_cli.has_auto = true;
      g_gc_cli.auto_on = (v[0] == '1');
    } else if (strncmp(argv[i], "--gc-", 5) == 0) {
      fprintf(stderr, "pylua: unknown GC option %s\n", argv[i]);
      return 2;
    }
    else if (!script) {
      if (argv[i][0] == '-' && argv[i][1] != '\0') {
        fprintf(stderr, "pylua: unknown option %s\n", argv[i]);
        return 2;
      }
      script = argv[i];
      script_idx = i;
    }
  }
  if (precompile_imports_arg) return precompile_imports(precompile_imports_arg);
  if (suite_dir) return run_suite(suite_dir);
  if (inline_code) {
    VM* vm = cli_vm_create();
    if (!vm) {
      fprintf(stderr, "pylua: out of memory\n");
      return 1;
    }
    {  // v0.12：sys.argv = ['-c'] + 代码串之后剩余参数（CPython 语义，含 '-' 开头）
      std::vector<char*> av;
      av.push_back((char*)"-c");
      for (int k = inline_idx + 2; k < argc; k++) av.push_back(argv[k]);
      pyl_set_argv(*vm, (int)av.size(), av.data());
    }
    if (use_pdb) cli_enable_pdb(vm);
    int rc = pyl_run_source(*vm, inline_code, (uint32_t)strlen(inline_code), "<cmd>");
    cli_run_atexit(vm);
    pyl_threads_shutdown(true);  // 非守护线程 join（CPython 退出语义）
    vm_destroy(vm);
    return rc;
  }
  if (module) {
    // 模块名白名单：仅允许点分标识符（引导源码拼接，防注入）
    bool valid_mod = module[0] != '\0';
    for (const char* p = module; *p; p++) {
      char ch = *p;
      bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '_' || ch == '.';
      if (!ok) { valid_mod = false; break; }
    }
    if (!valid_mod) {
      fprintf(stderr, "pylua: invalid module name %s\n", module);
      return 2;
    }
    VM* vm = cli_vm_create();
    if (!vm) {
      fprintf(stderr, "pylua: out of memory\n");
      return 1;
    }
    {  // sys.argv = [模块名] + -m 之后的剩余参数（原样透传）
      std::vector<char*> av;
      av.push_back((char*)module);
      for (int k = module_idx + 2; k < argc; k++) av.push_back(argv[k]);
      pyl_set_argv(*vm, (int)av.size(), av.data());
    }
    {  // CPython -m：当前工作目录绝对路径插入 sys.path[0]
      char* cwd = pyl_abs_path(".");
      if (cwd) {
        pyl_set_script_dir(*vm, cwd);
        free(cwd);
      }
    }
    if (use_pdb) cli_enable_pdb(vm);
    // 约定式 -m：导入模块并调用其 main()（本仓脚本模块无 __main__.pyl；与 CPython runpy 语义不同，见已知问题）
    std::string boot = "import sys\nimport ";
    boot += module;
    boot += " as _m\nsys.argv[0] = getattr(_m, '__file__', None) or '";
    boot += module;
    boot += "'\n_main = getattr(_m, 'main', None)\n"
            "if _main is None:\n"
            "    raise SystemExit('pylua: module has no main(): " + std::string(module) + "')\n"
            "_main()\n";
    int rc = pyl_run_source(*vm, boot.c_str(), (uint32_t)boot.size(), "<module>");
    cli_run_atexit(vm);
    pyl_threads_shutdown(true);
    vm_destroy(vm);
    return rc;
  }
  if (script) {
    size_t nlen = strlen(script);
    bool is_plc = nlen >= 4 && strcmp(script + nlen - 4, ".plc") == 0;
    VM* vm = cli_vm_create();
    if (!vm) {
      fprintf(stderr, "pylua: out of memory\n");
      return 1;
    }
    // v0.12：sys.argv = 脚本路径 + 其后全部参数（原样透传，脚本自有 -x/--flag 生效）
    pyl_set_argv(*vm, argc - script_idx, argv + script_idx);
    if (use_pdb) cli_enable_pdb(vm);
    // 脚本目录入 import 查找序（sys.path[0]；per-VM）——源码与 .plc 两种形态一致
    {
      std::string dir = script_dir_of(script);
      if (!dir.empty()) pyl_set_script_dir(*vm, dir.c_str());
    }
    // argv 已统一转为 UTF-8，直接作为诊断名（chunkname / traceback / co_filename）
    const char* script_name = script;
    int rc;
    if (is_plc) {
      Proto* p = pyl_deserialize(*vm, script);
      if (!p) {
        fprintf(stderr, "pylua: cannot load bytecode %s\n", script);
        vm_destroy(vm);
        return 2;
      }
      rc = pyl_run_proto(*vm, p, ::pyl::root_arg<Dict>(*vm, nullptr), script_file_str(script));  // __file__ = .plc 绝对路径（进程退出即回收）
    } else {
      uint32_t len = 0;
      char* src = read_file(script, &len);
      if (!src) {
        fprintf(stderr, "pylua: cannot open %s\n", script);
        vm_destroy(vm);
        return 2;
      }
      if (src_encoding) {  // v0.11：源文件按指定编码解码为内部 UTF-8 后再编译
        // 解码可能抛错（未知编码 / 非法字节）。此刻没有 execute 帧、vm.recover 为空——直接抛会
        // 落到装载期致命锚，出口固定打印 "out of memory during initialization"（原先
        // `--source-encoding nope` 就这样误报；2026-11-26，审核报告高危 37）。放进原生保护
        // 调用里，失败按脚本错误原样打印
        Str* s = nullptr;
        struct DecArg { const char* src; uint32_t len; const char* enc; Str** out; };
        DecArg da{src, len, src_encoding, &s};
        Value exc = VAL_NONE;
        bool dec_ok =
            pyl_pcall_native(*vm, [](VM& v, void* ud) {
              auto* d = (DecArg*)ud;
              *d->out = pyl_codec_decode(v, (const uint8_t*)d->src, d->len, pyl_str_c(v, d->enc),
                                         nullptr);
            },
                             &da, &exc) == 0;
        free(src);
        if (!dec_ok) {
          fprintf(stderr, "pylua: cannot decode '%s' (source encoding '%s'):\n", script, src_encoding);
          Value exc2 = VAL_NONE;  // 打印异常文本同样放进保护调用（异常类的 __str__ 是脚本）
          pyl_pcall_native(*vm, [](VM& v, void* ud) { pyl_print_exc(v, *(Value*)ud); }, &exc,
                           &exc2);
          fflush(vm->errout);
          fflush(stderr);
          pyl_threads_shutdown(true);
          vm_destroy(vm);
          return 1;
        }
        Root<Value> ps(*vm, v_ptrv(s));  // 解码结果到 run_source 之间只在本局部：先挂根
        rc = pyl_run_source(*vm, s->data, s->len, script_name, script_file_str(script));  // __file__：进程退出即回收
      } else {
        rc = pyl_run_source(*vm, src, len, script_name, script_file_str(script));
        free(src);
      }
    }
    cli_run_atexit(vm);
    pyl_threads_shutdown(true);  // 非守护线程 join（CPython 退出语义）
    vm_destroy(vm);
    return rc;
  }
  return repl();
  } catch (const PylThrown&) {
    fprintf(stderr, "pylua: unhandled VM exception\n");
    return 1;
  } catch (const std::bad_alloc&) {
    fprintf(stderr, "pylua: out of memory\n");
    return 1;
  } catch (const std::exception& e) {
    fprintf(stderr, "pylua: internal error: %s\n", e.what());
    return 1;
  } catch (...) {
    fprintf(stderr, "pylua: internal error\n");
    return 1;
  }
}
