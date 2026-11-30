// fs_path.h — 运行时内部：窄字节路径 → std::filesystem::path 的安全转换（import / prelude / zip 共用）。
// 🔴 Windows 的 CRT 窄路径是 ACP 字节（argv、fopen 直通层），而 MinGW libstdc++ 的 fs::path 窄构造按 UTF-8
// 解码：遇非 ASCII 的 ACP 字节（中文脚本目录）抛异常——-fno-exceptions 构建下即静默 abort（rc=3、无输出）。
// 凡路径来自 argv / sys.path 的 fs:: 调用，一律经 fs_path_of 构造；error_code 重载挡不住构造期的抛出。
#pragma once
#include <filesystem>
#include <string>
#include <cstdlib>
#include "../pyl.h"

namespace pyl {

inline std::filesystem::path fs_path_of(const std::string& p) {
#ifdef _WIN32
  wchar_t* w = pyl_acp_to_wide(p.c_str());  // 失败 → 空宽串：后续 fs:: 调用按"不存在"处理
  std::wstring ws = w ? std::wstring(w) : std::wstring();
  free(w);
  return std::filesystem::path(ws);
#else
  return std::filesystem::path(p);  // POSIX：窄路径即字节，无转码
#endif
}

}  // namespace pyl
