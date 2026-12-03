/*
 * expat_config.h — PyOnLua vendored expat（来源：CPython 3.15.2 Modules/expat）。
 *
 * 与 CPython 版本不同点：不 include <pyconfig.h>；本仓构建目标均为小端
 * （x86_64 / aarch64 / i386），因此 BYTEORDER 恒 1234。
 */
#ifndef EXPAT_CONFIG_H
#define EXPAT_CONFIG_H 1

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define BYTEORDER 4321
#else
#define BYTEORDER 1234
#endif

#define HAVE_MEMMOVE 1

#define XML_NS 1
#define XML_DTD 1
#define XML_GE 1
#define XML_CONTEXT_BYTES 1024

/* 不依赖系统熵源（与 CPython 构建同口径：由调用方/OS 随机数覆盖 salt） */
#define XML_POOR_ENTROPY 1
#undef HAVE_ARC4RANDOM
#undef HAVE_ARC4RANDOM_BUF
#undef HAVE_GETENTROPY
#undef HAVE_GETRANDOM
#undef HAVE_SYSCALL_GETRANDOM

#endif /* EXPAT_CONFIG_H */
