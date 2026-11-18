// pyluac_main.cpp — 编译/反汇编工具：pyluac -d file.pyl（dump 字节码）。

#include "pyl.h"
#include <cstring>
#include <cstdio>

using namespace pyl;

int main(int argc, char** argv) {
  const char* file = nullptr;
  bool dump = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--dump") == 0) dump = true;
    else file = argv[i];
  }
  if (!file) {
    fprintf(stderr, "usage: pyluac [-d] file.pyl\n");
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
  char* buf = (char*)malloc(sz + 1);
  size_t rd = fread(buf, 1, sz, f);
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
  } else {
    printf("compiled OK: %s (use -d to dump bytecode)\n", file);
  }
  vm_destroy(vm);
  free(buf);
  return 0;
}
