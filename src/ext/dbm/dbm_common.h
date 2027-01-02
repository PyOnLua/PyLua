// dbm_common.h — _gdbm.pil / _dbm.pil 共用 C++ 辅助（header-only，只走公共 ABI）
// ============================================================================
// 内容：dbm datum 布局、参数转换（str/bytes-like 键值、str/bytes/PathLike 路径）、
// 异常构造（OSError 子类 error + filename/errno 属性）、错误格式化。
// 错误协议：v9+ 非抛出——所有助手在失败时只登记 pending（raise*）并返回哨兵，
// 调用点立即返回/早退，不得再跑可能失败的操作。
// ============================================================================
#pragma once

#include "host/pylua_ext.hpp"
#include "../ext_dynlib.h"

#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

// 与 gdbm.h / ndbm.h 的 datum 布局一致（16 字节：char* + int + 填充）。
struct dbm_datum {
    char *dptr;
    int dsize;
};

namespace dbm_ext {

// 把 str（UTF-8 字节）/ bytes / bytearray / memoryview 等缓冲区复制到 std::string。
// 失败时登记 pending（TypeError 或已有异常）并返回 false。
inline bool value_to_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, std::string &out,
                           const char *failmsg) {
    int t = api->type(vm, v);
    if (t == PYL_T_STR) {
        size_t n = 0;
        const char *p = api->str_data(vm, v, &n);
        if (!p && n) {
            api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
            return false;
        }
        if (n > (size_t)INT_MAX) {
            api->raise_exception(vm, "builtins", "OverflowError", "size does not fit in an int");
            return false;
        }
        out.assign(p ? p : "", n);
        return true;
    }
    // bytes / bytearray / memoryview 等缓冲区统一按 s# 语义接受（与 CPython _gdbm 一致）
    {
        pyl_buffer_info bi;
        int err = 0;
        if (api->buffer_info(vm, v, &bi, &err) != 0) {
            if (api->pending(vm))
                return false;
            if (!bi.data && bi.len) {
                api->raise_exception(vm, "builtins", "BufferError", "invalid null buffer");
                return false;
            }
            if (bi.len > (size_t)INT_MAX) {
                api->raise_exception(vm, "builtins", "OverflowError", "size does not fit in an int");
                return false;
            }
            out.assign((const char *)(bi.data ? bi.data : ""), bi.len);
            return true;
        }
        if (api->pending(vm))
            return false;
    }
    if (failmsg && failmsg[0]) {
        api->raise_exception(vm, "builtins", "TypeError", failmsg);
    } else {
        const char *tn = api->type_name(vm, v);
        char buf[160];
        snprintf(buf, sizeof buf, "argument must be str or bytes-like object, not %.100s", tn ? tn : "?");
        api->raise_exception(vm, "builtins", "TypeError", buf);
    }
    return false;
}

// 把路径参数（str / bytes / 实现 __fspath__ 的 PathLike）规整为 std::string。
inline bool value_to_path(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, std::string &out) {
    int t = api->type(vm, v);
    if (t == PYL_T_STR || t == PYL_T_BYTES) {
        if (!value_to_bytes(api, vm, v, out, "expected str, bytes or os.PathLike object"))
            return false;
        if (out.find('\0') != std::string::npos) {
            api->raise_exception(vm, "builtins", "ValueError", "embedded null character");
            return false;
        }
        return true;
    }
    int err = 0;
    pyl_value m = api->getattr(vm, v, "__fspath__", &err);
    if (api->pending(vm))
        return false;
    if (err || m == PYL_NONE || m == PYL_UNDEF) {
        const char *tn = api->type_name(vm, v);
        char buf[160];
        snprintf(buf, sizeof buf, "expected str, bytes or os.PathLike object, not %.100s", tn ? tn : "?");
        api->raise_exception(vm, "builtins", "TypeError", buf);
        return false;
    }
    int err2 = 0;
    pyl_value res = api->pcall(vm, m, nullptr, 0, &err2);
    if (api->pending(vm))
        return false;
    if (err2 || res == PYL_UNDEF || res == PYL_NONE) {
        if (err2 && res != PYL_NONE && res != PYL_UNDEF)
            api->raise_value(vm, res);
        else if (!api->pending(vm))
            api->raise_exception(vm, "builtins", "TypeError", "expected str or bytes from __fspath__");
        return false;
    }
    int rt = api->type(vm, res);
    if (rt != PYL_T_STR && rt != PYL_T_BYTES) {
        const char *tn = api->type_name(vm, res);
        char buf[160];
        snprintf(buf, sizeof buf, "expected str or bytes from __fspath__, not %.100s", tn ? tn : "?");
        api->raise_exception(vm, "builtins", "TypeError", buf);
        return false;
    }
    if (!value_to_bytes(api, vm, res, out, "expected str, bytes or os.PathLike object"))
        return false;
    if (out.find('\0') != std::string::npos) {
        api->raise_exception(vm, "builtins", "ValueError", "embedded null character");
        return false;
    }
    return true;
}

// 构造 "[Errno N] strerror[: 'path']" 文本（OSError 形状）。
inline std::string errno_message(int e, const std::string *filename) {
    std::string s = "[Errno ";
    s += std::to_string(e);
    s += "] ";
    const char *se = std::strerror(e);
    s += se ? se : "Unknown error";
    if (filename && !filename->empty()) {
        s += ": '";
        s += *filename;
        s += "'";
    }
    return s;
}

// 按 模块.error 构造 OSError 子类实例并登记 pending（非抛出）；返回 PYL_UNDEF。
// module 为 "_gdbm" / "_dbm"。可选 filename/errnum 写入实例属性（CPython OSError 形状）。
inline pyl_value raise_error(const pyl_ApiV1 *api, pyl_vm *vm, const char *module, const char *msg,
                             const std::string *filename = nullptr, int errnum = 0) {
    int err = 0;
    pyl_value exc = api->new_exception(vm, module, "error", msg ? msg : "", &err);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (err || exc == PYL_NONE || exc == PYL_UNDEF) {
        // 模块/异常类不可用（如裸 loadlib 未注册模块）回落 RuntimeError
        return api->raise(vm, "%s", msg ? msg : "dbm error");
    }
    if (filename || errnum) {
        if (filename) {
            int e2 = 0;
            pyl_value fnv = api->new_str(vm, filename->data(), filename->size());
            if (api->pending(vm))
                return PYL_UNDEF;
            api->setattr(vm, exc, "filename", fnv, &e2);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
        if (errnum) {
            int e3 = 0;
            api->setattr(vm, exc, "errno", api->new_int(vm, errnum), &e3);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
    }
    return api->raise_value(vm, exc);
}

// 插件函数/钩子参数个数校验助手：不足时登记 builtins.TypeError 并返回 false。
inline bool need_args(const pyl_ApiV1 *api, pyl_vm *vm, int nargs, int min_nargs, const char *fnname) {
    if (nargs >= min_nargs)
        return true;
    char buf[160];
    snprintf(buf, sizeof buf, "%s() takes at least %d argument%s", fnname, min_nargs, min_nargs == 1 ? "" : "s");
    api->raise_exception(vm, "builtins", "TypeError", buf);
    return false;
}

// 通用钩子异常边界（int 返回型钩子）：异常转 pending 并返回 err_return。
template <class Fn> inline int hook_guard(const pyl_ApiV1 *api, pyl_vm *vm, Fn &&fn, int err_return) {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
        return fn();
    } catch (const std::bad_alloc &) {
        if (!api->pending(vm))
            api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
        return err_return;
    } catch (...) {
        if (!api->pending(vm))
            api->raise(vm, "dbm plugin: internal error");
        return err_return;
    }
#else
    return fn();
#endif
}

// 通用钩子异常边界（pyl_value 返回型钩子）。
template <class Fn> inline pyl_value value_guard(const pyl_ApiV1 *api, pyl_vm *vm, Fn &&fn) {
    return pylua::ext_entry(api, vm, std::forward<Fn>(fn));
}

} // namespace dbm_ext
