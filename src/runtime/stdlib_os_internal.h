#pragma once

#include "stdlib_internal.h"
#include <filesystem>
#include <string>

namespace pyl {

namespace fs = std::filesystem;

Str *arg_str(VM &vm, uint32_t args_base, int i, const char *who);
fs::path osp_path(Str *p);
#ifdef _WIN32
std::wstring path_wide(Str *p);
std::string wide_result_u8(const std::wstring &w);
#else
std::string path_narrow(Str *p);
std::string narrow_result_u8(const std::string &s);
void stdlib_reg_os_posix(VM &vm, Module *os);
#endif

} // namespace pyl
