// mimalloc_force_include_c.h — MIMALLOC=1 时给仓内内置 C 库（yyjson/miniz/libmpdec）
// 用的强制 include。
//
// 这些库的源码/头文件里有 def.malloc(...)、alc.realloc(...)、def.free(...) 之类的
// “成员名恰好叫 malloc/free”的调用；上游 mimalloc-override.h 的函数式宏会把它们当成
// 分配函数误改写。这里保留上游头的其余改写（_aligned_*/_msize 等），把标准五个标识符
// 撤回给链接期适配 TU：它们仍由 mimalloc_override.cpp 统一走 mimalloc，并保留外来
// CRT 指针回落，语义与 pylua.exe 的其它内置代码一致。
#pragma once
#ifndef PYL_MIMALLOC_FORCE_INCLUDE_C_H
#define PYL_MIMALLOC_FORCE_INCLUDE_C_H

#include "mimalloc_force_include.h"

#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup

#endif  // PYL_MIMALLOC_FORCE_INCLUDE_C_H
