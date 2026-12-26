// pyluac_main.cpp — 编译/反汇编工具：pyluac -d file.pyl|file.py（dump 字节码）。

#include "pyl.h"
#include "core/fs_path.h"
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif

using namespace pyl;

static void print_usage(FILE* f) {
  fprintf(f,
          "usage: pyluac [options] file.pyl|file.py\n"
          "  -d, --dump                   dump bytecode\n"
          "      --plain                  emit plain .plc (debug)\n"
          "      --strip                  strip source names/line info\n"
          "  -o, --output FILE            write .plc to FILE\n"
          "  -h, --help                   show this help message and exit\n"
          "      --version                show version information and exit\n");
}

static void print_version() {
  printf("PyLua %s (pyluac)\n", PYLUA_VERSION);
  printf("VM version: %d\n", PYL_PLC_VER_PLAIN);
  printf("ABI version: %d\n", PYL_ABI_VERSION);
}

int main(int argc, char** argv) {
  try {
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
  const char* file = nullptr;
  const char* out = nullptr;
  bool dump = false;
  bool plain = false;
  bool strip = false;
  bool help = false;
  bool version = false;
  bool end_opts = false;
  for (int i = 1; i < argc; i++) {
    if (!end_opts && strcmp(argv[i], "--") == 0) { end_opts = true; continue; }
    if (!end_opts && (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)) help = true;
    else if (!end_opts && strcmp(argv[i], "--version") == 0) version = true;
    else if (!end_opts && (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--dump") == 0)) dump = true;
    else if (!end_opts && strcmp(argv[i], "--plain") == 0) plain = true;  // 输出明文 .plc（调试）
    else if (!end_opts && strcmp(argv[i], "--strip") == 0) strip = true;  // 脱敏：去源名/行号（推荐搭配加密）
    else if (!end_opts && (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0)) {
      if (i + 1 >= argc) {
        fprintf(stderr, "pyluac: %s requires an output path\n", argv[i]);
        return 2;
      }
      out = argv[++i];  // 末尾裸 -o 不再被当成输入文件名（审计-11 L9）
    }
    else if (!end_opts && argv[i][0] == '-' && argv[i][1] != 0) {
      fprintf(stderr, "pyluac: unknown option %s\n", argv[i]);
      return 2;
    }
    else {
      if (file) {
        fprintf(stderr, "pyluac: unexpected extra input file %s\n", argv[i]);
        return 2;
      }
      file = argv[i];
    }
  }
  if (help) { print_usage(stdout); return 0; }
  if (version) { print_version(); return 0; }
  if (!file) {
    print_usage(stderr);
    return 2;
  }
  // 整文件读入唯一实身 = pyl_read_file（判空口径 2026-11-26 高危 37 同款）；
  // 预检 fopen 仅为保住 "cannot open" 与 "cannot read" 两条文案的分野
  FILE* pf = fs_fopen(file, "rb");
  if (!pf) {
    fprintf(stderr, "pyluac: cannot open %s\n", file);
    return 2;
  }
  fclose(pf);
  uint32_t rd = 0;
  char* buf = pyl_read_file(nullptr, file, &rd); // 尚无 VM：malloc 口径，调用方 free
  if (!buf) {
    fprintf(stderr, "pyluac: cannot read %s\n", file);
    return 2;
  }

  VM* vm = vm_create();
  if (!vm) {
    fprintf(stderr, "pyluac: out of memory\n");
    free(buf);
    return 1;
  }
  Proto* p = pyl_compile(*vm, buf, rd, file, "__main__", false, strip);
  if (!p) {
    vm_destroy(vm);
    free(buf);  // 出错路径同样归还源缓冲（审计-11 L9）
    return 1;
  }
  if (dump) {
    pyl_dump_proto(p, stdout, 0);
  }
  if (out) {
    if (!pyl_serialize(*vm, p, out, plain, strip)) {
      fprintf(stderr, "pyluac: cannot write %s\n", out);
      vm_destroy(vm);
      free(buf);
      return 1;
    }
    printf("compiled -> %s (%s v%u%s)\n", out, plain ? "plain" : "encrypted",
           (unsigned)(plain ? PYL_PLC_VER_PLAIN : PYL_PLC_VER_CRYPT),
           strip ? ", stripped" : "");
  }
  if (!dump && !out) {
    printf("compiled OK: %s (use -d to dump bytecode, -o file.plc to emit)\n", file);
  }
  vm_destroy(vm);
  free(buf);
  return 0;
  } catch (const PylThrown&) {
    fprintf(stderr, "pyluac: unhandled VM exception\n");
    return 1;
  } catch (const std::bad_alloc&) {
    fprintf(stderr, "pyluac: out of memory\n");
    return 1;
  } catch (const std::exception& e) {
    fprintf(stderr, "pyluac: internal error: %s\n", e.what());
    return 1;
  } catch (...) {
    fprintf(stderr, "pyluac: internal error\n");
    return 1;
  }
}
