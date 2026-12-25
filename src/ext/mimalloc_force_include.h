// mimalloc_force_include.h — MIMALLOC=1 构建时经 -include 强制引入的适配头。
//
// 必须先用标准头把 malloc/free/strdup/_aligned_* 等声明解析完，再引入上游
// mimalloc-override.h：后者的函数式宏会把“声明里的 free(void*)”也改写，导致
// 与 mimalloc.h 的 mi_* 声明冲突。之后源文件再 include 标准头时由各自 guard 跳过。
#pragma once
#ifndef PYL_MIMALLOC_FORCE_INCLUDE_H
#define PYL_MIMALLOC_FORCE_INCLUDE_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <malloc.h>
#include <wchar.h>
#elif defined(__linux__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h> // macOS malloc_usable_size 等声明（M12）
#endif

#include <mimalloc-override.h>

#ifdef __cplusplus
// C++ 标准库的 std::aligned_alloc 等会被函数式宏改写破坏（M12）：
// C++ TU 撤销该宏；普通 aligned_alloc 调用按链接期覆盖符号解析。
#undef aligned_alloc
#endif

// 标准五个符号保留给全局适配 TU：
// - free/realloc：仓内代码可能释放 CRT 私有堆返回的指针（_getcwd/_fullpath/系统库回调），
//   直接 mi_free/mi_realloc 会跨堆；
// - malloc/calloc/strdup：第三方头/结构体里存在同名成员（yyjson 的 alc.malloc 等），
//   函数式宏会误改写。
// 适配 TU 的 malloc/calloc 一律 mi_*，free/realloc 先判归属再回落 CRT；语义仍是 mimalloc。
// 上游头在本头里负责 _aligned_*/_msize/reallocarray 等扩展名（无同名成员冲突）。
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup
#undef cfree
#undef reallocarray
#undef malloc_usable_size

#endif // PYL_MIMALLOC_FORCE_INCLUDE_H
