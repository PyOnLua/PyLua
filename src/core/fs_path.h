// fs_path.h — 运行时内部：窄字节路径 → std::filesystem::path 的安全转换（import / prelude / zip 共用）。
// 🔴 Windows 的 CRT 窄路径是 ACP 字节（argv、fopen 直通层），而 MinGW libstdc++ 的 fs::path 窄构造按 UTF-8
// 解码：遇非 ASCII 的 ACP 字节（中文脚本目录）抛异常——-fno-exceptions 构建下即静默 abort（rc=3、无输出）。
// 凡路径来自 argv / sys.path 的 fs:: 调用，一律经 fs_path_of 构造；error_code 重载挡不住构造期的抛出。
#pragma once
#include "../pyl.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>

namespace pyl {

// 严格 UTF-8 校验（拒绝 overlong / 代理区 / >U+10FFFF）。用于区分
// "Python 层 UTF-8 路径" 与 "CRT/argv 的 ACP 路径"——两者在 Windows 上都是窄字节。
inline bool fs_u8_valid(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++;
        if (c < 0x80)
            continue;
        unsigned n, cp;
        if (c >= 0xC2 && c <= 0xDF) {
            n = 1;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            n = 2;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            n = 3;
            cp = c & 0x07;
        } else
            return false;
        for (unsigned i = 0; i < n; i++) {
            if ((*p & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (*p++ & 0x3F);
        }
        if (n == 2 && cp < 0x800)
            return false;
        if (n == 3 && cp < 0x10000)
            return false;
        if (cp >= 0xD800 && cp <= 0xDFFF)
            return false;
        if (cp > 0x10FFFF)
            return false;
    }
    return true;
}

// 窄路径 → 宽字符：先按 UTF-8（Python str 域），非法则按 ACP（CLI/argv 域）。
inline std::wstring fs_wide_auto(const char *p) {
#ifdef _WIN32
    if (fs_u8_valid(p)) {
        if (wchar_t *w = pyl_u8_to_wide(p, (uint32_t)strlen(p))) {
            std::wstring r(w);
            free(w);
            return r;
        }
    }
    wchar_t *w = pyl_acp_to_wide(p); // 失败 → 空宽串：后续 fs:: 调用按"不存在"处理
    std::wstring ws = w ? std::wstring(w) : std::wstring();
    free(w);
    w = nullptr; // R12：释放后置空
    return ws;
#else
    // 字节→宽字符按无符号扩展（char 负值直接转 wchar_t 会符号扩展出 0xFFFFFFxx；审计-11 M9）
    std::wstring w;
    size_t n = strlen(p);
    w.reserve(n);
    for (size_t i = 0; i < n; i++)
        w.push_back((wchar_t)(unsigned char)p[i]);
    return w;
#endif
}

inline std::filesystem::path fs_path_of(const std::string &p) {
#ifdef _WIN32
    return std::filesystem::path(fs_wide_auto(p.c_str()));
#else
    return std::filesystem::path(p); // POSIX：窄路径即字节，无转码
#endif
}

// 文件打开：Windows 走宽字符 API（避免 ACP fopen 对 UTF-8 路径失败）。
inline FILE *fs_fopen(const char *path, const char *mode) {
#ifdef _WIN32
    if (strlen(mode) > 7)
        return nullptr; // wmode[8] 会静默截断（审计-11 M9）
    std::wstring wpath = fs_wide_auto(path);
    wchar_t wmode[8];
    size_t i = 0;
    for (; mode[i] && i + 1 < sizeof(wmode) / sizeof(wmode[0]); i++)
        wmode[i] = (wchar_t)mode[i];
    wmode[i] = 0;
    return _wfopen(wpath.c_str(), wmode);
#else
    return fopen(path, mode);
#endif
}

inline FILE *fs_fopen_path(const std::filesystem::path &p, const char *mode) {
#ifdef _WIN32
    if (strlen(mode) > 7)
        return nullptr; // 同上：wmode[8] 截断
    wchar_t wmode[8];
    size_t i = 0;
    for (; mode[i] && i + 1 < sizeof(wmode) / sizeof(wmode[0]); i++)
        wmode[i] = (wchar_t)mode[i];
    wmode[i] = 0;
    return _wfopen(p.c_str(), wmode);
#else
    return fopen(p.c_str(), mode);
#endif
}

inline std::string fs_path_u8(const std::filesystem::path &p) {
#ifdef _WIN32
    std::wstring ws = p.wstring();
    char *u = pyl_wide_to_u8(ws.c_str(), (uint32_t)ws.size());
    if (!u)
        return std::string(); // 失败不可调 p.string()：-fno-exceptions 下会 abort（审计-11 M9）
    std::string out(u);
    free(u);
    return out;
#else
    return p.string();
#endif
}

} // namespace pyl
