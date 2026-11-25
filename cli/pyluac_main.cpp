// pyluac_main.cpp — 编译/反汇编工具：pyluac -d file.pyl|file.py（dump 字节码）。

#include "pyl.h"
#include <cstring>
#include <cstdio>

using namespace pyl;

int main(int argc, char** argv) {
  const char* file = nullptr;
  const char* out = nullptr;
  bool dump = false;
  bool plain = false;
  bool strip = false;
  for (int i = 1; i < argc; i++) {
    if ((strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--dump") == 0)) dump = true;
    else if (strcmp(argv[i], "--plain") == 0) plain = true;  // 输出 v6 明文（调试）
    else if (strcmp(argv[i], "--strip") == 0) strip = true;  // 脱敏：去源名/行号（推荐搭配加密 v3）
    else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) out = argv[++i];
    else file = argv[i];
  }
  if (!file) {
    fprintf(stderr, "usage: pyluac [-d] [--plain] [--strip] [-o out.plc] file.pyl|file.py\n");
    return 2;
  }
  FILE* f = fopen(file, "rb");
  if (!f) {
    fprintf(stderr, "pyluac: cannot open %s\n", file);
    return 2;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  // 与 pylua_main.cpp 的 read_file 同口径判空（2026-11-26，审核报告高危 37）：原先都不判——
  // 管道上 ftell = -1，malloc(0) 之后 fread(buf, 1, (size_t)-1, f) 堆溢出
  if (sz < 0 || sz > 64 * 1024 * 1024) {
    fclose(f);
    fprintf(stderr, "pyluac: cannot read %s\n", file);
    return 2;
  }
  char* buf = (char*)malloc((size_t)sz + 1);
  if (!buf) {
    fclose(f);
    fprintf(stderr, "pyluac: out of memory\n");
    return 2;
  }
  size_t rd = fread(buf, 1, (size_t)sz, f);
  buf[rd] = 0;
  fclose(f);

  VM* vm = vm_create();
  Proto* p = pyl_compile(*vm, buf, (uint32_t)rd, file, "__main__");
  if (!p) {
    vm_destroy(vm);
    return 1;
  }
  if (dump) {
    pyl_dump_proto(p, stdout, 0);
  }
  if (out) {
    if (!pyl_serialize(*vm, p, out, plain, strip)) {
      fprintf(stderr, "pyluac: cannot write %s\n", out);
      vm_destroy(vm);
      return 1;
    }
    printf("compiled -> %s (%s%s)\n", out, plain ? "plain v6" : "encrypted v7",
           strip ? ", stripped" : "");
  }
  if (!dump && !out) {
    printf("compiled OK: %s (use -d to dump bytecode, -o file.plc to emit)\n", file);
  }
  vm_destroy(vm);
  free(buf);
  return 0;
}
