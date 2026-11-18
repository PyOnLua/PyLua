// pylua_main.cpp — CLI：运行脚本 / -c 内联代码 / REPL / --test-suite 一致性测试。
// 安全约定：目录遍历用 std::filesystem（不拼 shell）；捕获输出读取设上限（1MB）。

#include "pyl.h"
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

using namespace pyl;

static char* read_file(const char* path, uint32_t* out_len) {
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

// ---------------- 一致性测试 runner ----------------
static int run_suite(const char* dir) {
  std::vector<std::string> files;
  std::error_code ec;
  for (auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file()) continue;
    auto p = entry.path();
    if (p.extension() == ".pyl") files.push_back(p.string());
  }
  if (ec) {
    fprintf(stderr, "pylua: cannot list %s\n", dir);
    return 2;
  }
  std::sort(files.begin(), files.end());
  int pass = 0, fail = 0;
  for (auto& f : files) {
    uint32_t len = 0;
    char* src = read_file(f.c_str(), &len);
    if (!src) continue;
    std::string outpath = f.substr(0, f.size() - 4) + ".out";
    uint32_t outlen = 0;
    char* expect = read_file(outpath.c_str(), &outlen);
    VM* vm = vm_create();
    FILE* cap = tmpfile();
    vm->out = cap;
    vm->errout = cap;
    int rc = pyl_run_source(*vm, src, len, f.c_str());
    fflush(cap);
    std::string got = read_capped(cap, 1024 * 1024);
    fclose(cap);
    bool ok = rc == 0 && expect && norm_eol(got) == norm_eol(std::string(expect ? expect : ""));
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
    vm_destroy(vm);
  }
  printf("== suite: %d passed, %d failed ==\n", pass, fail);
  return fail ? 1 : 0;
}

// ---------------- REPL ----------------
static int repl() {
  VM* vm = vm_create();
  printf("PyLua %s (PyOnLua project) — REPL. Ctrl+Z + Enter to exit.\n", "0.1");
  std::string buf;
  while (true) {
    fputs(buf.empty() ? ">>> " : "... ", stdout);
    fflush(stdout);
    char line[1024];
    if (!fgets(line, sizeof(line), stdin)) break;
    buf += line;
    int parens = 0;
    for (char c : buf) {
      if (c == '(' || c == '[' || c == '{') parens++;
      if (c == ')' || c == ']' || c == '}') parens--;
    }
    bool need_more = parens > 0 || (!buf.empty() && (buf.back() == ':' || buf.back() == '\\'));
    if (need_more) continue;
    // 先执行原文并捕获输出；若报错且无输出，尝试 print(repr(expr)) 回显
    FILE* cap = tmpfile();
    FILE* saved_out = vm->out;
    FILE* saved_err = vm->errout;
    vm->out = cap;
    vm->errout = cap;
    int rc1 = pyl_run_source(*vm, buf.data(), (uint32_t)buf.size(), "<repl>");
    fflush(cap);
    std::string got = read_capped(cap, 1024 * 1024);
    fclose(cap);
    vm->out = saved_out;
    vm->errout = saved_err;
    if (rc1 != 0 && got.empty()) {
      std::string wrapped = "print(repr(" + buf + "))\n";
      pyl_run_source(*vm, wrapped.data(), (uint32_t)wrapped.size(), "<repl>");
    } else {
      fputs(got.c_str(), stdout);
      fflush(stdout);
    }
    buf.clear();
  }
  vm_destroy(vm);
  return 0;
}

int main(int argc, char** argv) {
  const char* suite_dir = nullptr;
  const char* inline_code = nullptr;
  const char* script = nullptr;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--test-suite") == 0 && i + 1 < argc) suite_dir = argv[++i];
    else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) inline_code = argv[++i];
    else if (!script && strncmp(argv[i], "-", 1) != 0) script = argv[i];
  }
  if (suite_dir) return run_suite(suite_dir);
  if (inline_code) {
    VM* vm = vm_create();
    int rc = pyl_run_source(*vm, inline_code, (uint32_t)strlen(inline_code), "<cmd>");
    vm_destroy(vm);
    return rc;
  }
  if (script) {
    uint32_t len = 0;
    char* src = read_file(script, &len);
    if (!src) {
      fprintf(stderr, "pylua: cannot open %s\n", script);
      return 2;
    }
    // 脚本目录入 import 查找序（sys.path[0]）
    {
      std::error_code ec;
      fs::path dir = fs::path(script).parent_path();
      if (!dir.empty()) pyl_set_script_dir(dir.string().c_str());
    }
    VM* vm = vm_create();
    int rc = pyl_run_source(*vm, src, len, script);
    vm_destroy(vm);
    free(src);
    return rc;
  }
  return repl();
}
