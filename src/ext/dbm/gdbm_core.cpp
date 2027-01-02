// gdbm_core.cpp — 外置 _gdbm.pil：GNU dbm 原生低层（dbm.gnu 后端）
// ============================================================================
// 对齐 CPython 3.15 `Modules/_gdbmmodule.c`（_gdbm.gdbm 类型与 open 表面）：
//   * open(filename, flags='r', mode=0o666)：'r'/'w'/'c'/'n' + 后缀 'f'/'s'/'u'；
//   * 对象协议：__getitem__/__setitem__/__delitem__/__contains__/__len__/__bool__/
//     __enter__/__exit__；方法 close/keys/firstkey/nextkey/reorganize/sync/get/
//     setdefault/clear；模块属性 open/error/open_flags。
// 动态加载：不链接 libgdbm、不依赖 gdbm.h；运行期按候选名动态加载系统库
//   POSIX: libgdbm.so.6 → libgdbm.so → libgdbm.dylib
//   Windows: .pil 同目录/可执行同目录 gdbm.dll / libgdbm.dll → 系统搜索序
// 库缺失时模块入口抛 ImportError，dbm.open() 自动跳过本后端（同 CPython 行为）。
// 错误：_gdbm.error 为 OSError 子类（new_exception_type 建类）；gdbm 失败取
//   gdbm_errno（现代库经 gdbm_errno_location()，旧库回退 gdbm_errno 变量）+
//   gdbm_strerror()；系统调用失败按 errno 构造 OSError 形状（含 filename/errno 属性）。
// 内存：gdbm_fetch/firstkey/nextkey 返回的 dptr 由 malloc 分配，拷贝为 bytes 后 free；
//   句柄归插件对象所有（RAII unique_ptr + free 钩子只 gdbm_close，不触 VM API）。
// ============================================================================

#include "dbm_common.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>

namespace {

// ---------------------------------------------------------------- 动态函数表

struct GdbmApi {
    void *(*open)(const char *, int, int, int, void (*)(const char *));
    int (*close)(void *);
    dbm_datum (*fetch)(void *, dbm_datum);
    int (*store)(void *, dbm_datum, dbm_datum, int);
    int (*delitem)(void *, dbm_datum);
    int (*exists)(void *, dbm_datum);
    dbm_datum (*firstkey)(void *);
    dbm_datum (*nextkey)(void *, dbm_datum);
    int (*reorganize)(void *);
    int (*sync)(void *);
    const char *(*strerror)(int);
    int (*count)(void *, unsigned long long *);
    int *(*errno_location)(void);
    int *errno_var;
};

static GdbmApi g{};
static int g_ok = 0;
static char g_err[256] = "";
static std::once_flag g_once;

// gdbm 标志常量（gdbm.h：GDBM_READER=0 / WRITER=1 / WRCREAT=2 / NEWDB=3，
// FAST=0x10 / SYNC=0x20 / NOLOCK=0x40，GDBM_INSERT=0 / REPLACE=1，ITEM_NOT_FOUND=15）。
enum {
    GDBM_READER_V = 0,
    GDBM_WRITER_V = 1,
    GDBM_WRCREAT_V = 2,
    GDBM_NEWDB_V = 3,
    GDBM_FAST_V = 0x10,
    GDBM_SYNC_V = 0x20,
    GDBM_NOLOCK_V = 0x40,
    GDBM_REPLACE_V = 1,
    GDBM_ITEM_NOT_FOUND_V = 15,
};

static void gdbm_api_init() {
    std::call_once(g_once, []() {
        static const char *const names[] = {"libgdbm.so.6", "libgdbm.so", "libgdbm.dylib",
                                            "gdbm.dll",      "libgdbm.dll"};
        pylua::ext::LibGuard lib(pylua::ext::dynlib_load_first((const void *)&gdbm_api_init, names,
                                                               (int)(sizeof names / sizeof names[0]), true, false));
        if (!lib.h) {
            snprintf(g_err, sizeof g_err, "libgdbm not found (tried libgdbm.so.6/libgdbm.so/libgdbm.dylib)");
            return;
        }
        const char *missing = nullptr;
#define GDBM_REQ(field, sym)                                                                                           \
    do {                                                                                                               \
        g.field = reinterpret_cast<decltype(g.field)>(pylua::ext::dynlib_sym(lib.h, sym));                             \
        if (!g.field)                                                                                                  \
            missing = sym;                                                                                             \
    } while (0)
        GDBM_REQ(open, "gdbm_open");
        if (!missing)
            GDBM_REQ(close, "gdbm_close");
        if (!missing)
            GDBM_REQ(fetch, "gdbm_fetch");
        if (!missing)
            GDBM_REQ(store, "gdbm_store");
        if (!missing)
            GDBM_REQ(delitem, "gdbm_delete");
        if (!missing)
            GDBM_REQ(exists, "gdbm_exists");
        if (!missing)
            GDBM_REQ(firstkey, "gdbm_firstkey");
        if (!missing)
            GDBM_REQ(nextkey, "gdbm_nextkey");
        if (!missing)
            GDBM_REQ(reorganize, "gdbm_reorganize");
        if (!missing)
            GDBM_REQ(sync, "gdbm_sync");
        if (!missing)
            GDBM_REQ(strerror, "gdbm_strerror");
#undef GDBM_REQ
        if (missing) {
            snprintf(g_err, sizeof g_err, "libgdbm symbol missing: %s", missing);
            return;
        }
        g.count = reinterpret_cast<decltype(g.count)>(pylua::ext::dynlib_sym(lib.h, "gdbm_count"));
        g.errno_location =
            reinterpret_cast<decltype(g.errno_location)>(pylua::ext::dynlib_sym(lib.h, "gdbm_errno_location"));
        g.errno_var = reinterpret_cast<int *>(pylua::ext::dynlib_sym(lib.h, "gdbm_errno"));
        lib.release();
        g_ok = 1;
    });
}

static int gdbm_cur_errno() {
    if (g.errno_location) {
        int *p = g.errno_location();
        return p ? *p : 0;
    }
    if (g.errno_var)
        return *g.errno_var;
    return 0;
}

// ---------------------------------------------------------------- 错误助手

static pyl_value raise_errno(const pyl_ApiV1 *api, pyl_vm *vm, int e, const std::string *filename) {
    std::string msg = dbm_ext::errno_message(e, filename);
    return dbm_ext::raise_error(api, vm, "_gdbm", msg.c_str(), filename, e);
}

static pyl_value raise_gdbm_error(const pyl_ApiV1 *api, pyl_vm *vm, const char *generic) {
    int ge = gdbm_cur_errno();
    const char *s = g.strerror ? g.strerror(ge) : nullptr;
    const char *msg = (s && s[0]) ? s : generic;
    return dbm_ext::raise_error(api, vm, "_gdbm", msg, nullptr, 0);
}

static pyl_value raise_closed(const pyl_ApiV1 *api, pyl_vm *vm) {
    return dbm_ext::raise_error(api, vm, "_gdbm", "GDBM object has already been closed");
}

// ---------------------------------------------------------------- 对象

struct GdbmObj {
    void *db = nullptr;
    int64_t size = -1; // 缓存长度；-1 = 未知
};

struct GdbmDeleter {
    void operator()(GdbmObj *o) const noexcept {
        if (!o)
            return;
        if (o->db && g.close)
            g.close(o->db);
        delete o;
    }
};
using GdbmOwner = std::unique_ptr<GdbmObj, GdbmDeleter>;

// keys()/clear() 遍历第一把钥匙之后 take next；返回的 dptr 均为 malloc 分配，需 free。

// ---------------------------------------------------------------- 对象方法

static pyl_value f_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (o && o->db) {
            g.close(o->db);
            o->db = nullptr;
        }
        return PYL_NONE;
    });
}

static pyl_value f_keys(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        pyl_value list = api->new_list(vm);
        if (api->pending(vm))
            return PYL_UNDEF;
        uint32_t mark = api->temp_mark(vm);
        dbm_datum key = g.firstkey(o->db);
        while (key.dptr) {
            std::unique_ptr<char, pylua::FreeDeleter> key_guard(key.dptr);
            if (key.dsize < 0)
                return raise_gdbm_error(api, vm, "gdbm_firstkey() negative size");
            pyl_value item = api->new_bytes(vm, key.dptr, (size_t)key.dsize);
            if (api->pending(vm))
                return PYL_UNDEF;
            int rc = api->list_push(vm, list, item);
            if (rc != 0 || api->pending(vm))
                return PYL_UNDEF;
            dbm_datum next = g.nextkey(o->db, key);
            key_guard.reset();
            key = next;
            api->temp_release(vm, mark);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
        return list;
    });
}

static pyl_value f_firstkey(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        dbm_datum key = g.firstkey(o->db);
        if (!key.dptr)
            return PYL_NONE;
        std::unique_ptr<char, pylua::FreeDeleter> guard(key.dptr);
        if (key.dsize < 0)
            return raise_gdbm_error(api, vm, "gdbm_firstkey() negative size");
        return api->new_bytes(vm, key.dptr, (size_t)key.dsize);
    });
}

static pyl_value f_nextkey(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!dbm_ext::need_args(api, vm, nargs, 1, "nextkey"))
            return PYL_UNDEF;
        if (!o || !o->db)
            return raise_closed(api, vm);
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, api->arg(vm, 0), ks, "gdbm key must be bytes or string"))
            return PYL_UNDEF;
        dbm_datum k{ks.data(), (int)ks.size()};
        dbm_datum next = g.nextkey(o->db, k);
        if (!next.dptr)
            return PYL_NONE;
        std::unique_ptr<char, pylua::FreeDeleter> guard(next.dptr);
        if (next.dsize < 0)
            return raise_gdbm_error(api, vm, "gdbm_nextkey() negative size");
        return api->new_bytes(vm, next.dptr, (size_t)next.dsize);
    });
}

static pyl_value f_reorganize(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        errno = 0;
        if (g.reorganize(o->db) < 0) {
            int e = errno;
            if (e)
                return raise_errno(api, vm, e, nullptr);
            return raise_gdbm_error(api, vm, "gdbm_reorganize() error");
        }
        o->size = -1;
        return PYL_NONE;
    });
}

static pyl_value f_sync(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        if (g.sync)
            g.sync(o->db);
        return PYL_NONE;
    });
}

static pyl_value f_clear(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        o->size = -1;
        for (;;) {
            dbm_datum key = g.firstkey(o->db);
            if (!key.dptr)
                break;
            std::unique_ptr<char, pylua::FreeDeleter> guard(key.dptr);
            if (g.delitem(o->db, key) < 0) {
                guard.reset();
                return dbm_ext::raise_error(api, vm, "_gdbm", "cannot delete item from database");
            }
        }
        return PYL_NONE;
    });
}

static pyl_value f_get(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!dbm_ext::need_args(api, vm, nargs, 1, "get"))
            return PYL_UNDEF;
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, api->arg(vm, 0), ks, "gdbm mappings have bytes or string indices only"))
            return PYL_UNDEF;
        if (!o || !o->db)
            return raise_closed(api, vm);
        dbm_datum k{ks.data(), (int)ks.size()};
        dbm_datum d = g.fetch(o->db, k);
        if (!d.dptr)
            return nargs >= 2 ? api->arg(vm, 1) : PYL_NONE;
        std::unique_ptr<char, pylua::FreeDeleter> guard(d.dptr);
        if (d.dsize < 0)
            return raise_gdbm_error(api, vm, "gdbm_fetch() negative size");
        return api->new_bytes(vm, d.dptr, (size_t)d.dsize);
    });
}

static pyl_value f_setdefault(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    GdbmObj *o = static_cast<GdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!dbm_ext::need_args(api, vm, nargs, 1, "setdefault"))
            return PYL_UNDEF;
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, api->arg(vm, 0), ks, "gdbm mappings have bytes or string indices only"))
            return PYL_UNDEF;
        if (!o || !o->db)
            return raise_closed(api, vm);
        dbm_datum k{ks.data(), (int)ks.size()};
        dbm_datum d = g.fetch(o->db, k);
        if (d.dptr) {
            std::unique_ptr<char, pylua::FreeDeleter> guard(d.dptr);
            if (d.dsize < 0)
                return raise_gdbm_error(api, vm, "gdbm_fetch() negative size");
            return api->new_bytes(vm, d.dptr, (size_t)d.dsize);
        }
        std::string vs;
        if (nargs >= 2) {
            if (!dbm_ext::value_to_bytes(api, vm, api->arg(vm, 1), vs,
                                         "gdbm mappings have bytes or string indices only"))
                return PYL_UNDEF;
        }
        o->size = -1;
        dbm_datum v{vs.data(), (int)vs.size()};
        errno = 0;
        if (g.store(o->db, k, v, GDBM_REPLACE_V) < 0) {
            int e = errno;
            if (e)
                return raise_errno(api, vm, e, nullptr);
            return raise_gdbm_error(api, vm, "gdbm_store() error");
        }
        return api->new_bytes(vm, vs.data(), vs.size());
    });
}

// ---------------------------------------------------------------- 对象钩子

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!strcmp(name, "close"))
            return api->new_function(vm, f_close, self);
        if (!strcmp(name, "keys"))
            return api->new_function(vm, f_keys, self);
        if (!strcmp(name, "firstkey"))
            return api->new_function(vm, f_firstkey, self);
        if (!strcmp(name, "nextkey"))
            return api->new_function(vm, f_nextkey, self);
        if (!strcmp(name, "reorganize"))
            return api->new_function(vm, f_reorganize, self);
        if (!strcmp(name, "sync"))
            return api->new_function(vm, f_sync, self);
        if (!strcmp(name, "get"))
            return api->new_function(vm, f_get, self);
        if (!strcmp(name, "setdefault"))
            return api->new_function(vm, f_setdefault, self);
        if (!strcmp(name, "clear"))
            return api->new_function(vm, f_clear, self);
        *err = 1;
        return PYL_NONE;
    });
}

static int64_t h_len(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    try {
        if (!o || !o->db) {
            raise_closed(api, vm);
            *err = 1;
            return -1;
        }
        if (o->size < 0) {
            int64_t n = 0;
            if (g.count) {
                unsigned long long c = 0;
                errno = 0;
                if (g.count(o->db, &c) == -1) {
                    int e = errno;
                    if (e)
                        raise_errno(api, vm, e, nullptr);
                    else
                        raise_gdbm_error(api, vm, "gdbm_count() error");
                    *err = 1;
                    return -1;
                }
                if (c > (unsigned long long)INT64_MAX) {
                    api->raise_exception(vm, "builtins", "OverflowError", "count exceeds PY_SSIZE_T_MAX");
                    *err = 1;
                    return -1;
                }
                n = (int64_t)c;
            } else {
                dbm_datum key = g.firstkey(o->db);
                while (key.dptr) {
                    std::unique_ptr<char, pylua::FreeDeleter> guard(key.dptr);
                    dbm_datum next = g.nextkey(o->db, key);
                    n++;
                    guard.reset();
                    key = next;
                }
            }
            o->size = n;
        }
        return o->size;
    } catch (const std::bad_alloc &) {
        if (!api->pending(vm))
            api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
        *err = 1;
        return -1;
    } catch (...) {
        if (!api->pending(vm))
            api->raise(vm, "_gdbm: internal error");
        *err = 1;
        return -1;
    }
}

static int h_bool(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    return dbm_ext::hook_guard(
        api, vm,
        [&]() -> int {
            if (!o || !o->db) {
                raise_closed(api, vm);
                *err = 1;
                return 0;
            }
            if (o->size > 0)
                return 1;
            if (o->size == 0)
                return 0;
            dbm_datum key = g.firstkey(o->db);
            if (!key.dptr) {
                o->size = 0;
                return 0;
            }
            std::free(key.dptr);
            return 1;
        },
        0);
}

static int h_contains(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value item, int *err) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    return dbm_ext::hook_guard(
        api, vm,
        [&]() -> int {
            if (!o || !o->db) {
                raise_closed(api, vm);
                *err = 1;
                return 0;
            }
            int t = api->type(vm, item);
            if (t != PYL_T_STR && t != PYL_T_BYTES) {
                const char *tn = api->type_name(vm, item);
                char buf[160];
                snprintf(buf, sizeof buf, "gdbm key must be bytes or string, not %.100s", tn ? tn : "?");
                api->raise_exception(vm, "builtins", "TypeError", buf);
                *err = 1;
                return 0;
            }
            std::string ks;
            if (!dbm_ext::value_to_bytes(api, vm, item, ks, "gdbm key must be bytes or string")) {
                *err = 1;
                return 0;
            }
            dbm_datum k{ks.data(), (int)ks.size()};
            return g.exists(o->db, k) != 0 ? 1 : 0;
        },
        0);
}

static pyl_value h_getitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, int *err) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, key, ks, "gdbm mappings have bytes or string indices only")) {
            *err = 1;
            return PYL_UNDEF;
        }
        if (!o || !o->db) {
            *err = 1;
            return raise_closed(api, vm);
        }
        dbm_datum k{ks.data(), (int)ks.size()};
        dbm_datum d = g.fetch(o->db, k);
        if (!d.dptr) {
            *err = 1;
            return PYL_UNDEF; // 宿主抛 KeyError(repr(key))
        }
        std::unique_ptr<char, pylua::FreeDeleter> guard(d.dptr);
        if (d.dsize < 0) {
            *err = 1;
            return raise_gdbm_error(api, vm, "gdbm_fetch() negative size");
        }
        return api->new_bytes(vm, d.dptr, (size_t)d.dsize);
    });
}

static int h_setitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, pyl_value val) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    return dbm_ext::hook_guard(
        api, vm,
        [&]() -> int {
            std::string ks, vs;
            if (!dbm_ext::value_to_bytes(api, vm, key, ks, "gdbm mappings have bytes or string indices only"))
                return 1;
            if (!dbm_ext::value_to_bytes(api, vm, val, vs, "gdbm mappings have bytes or string indices only"))
                return 1;
            if (!o || !o->db) {
                raise_closed(api, vm);
                return 1;
            }
            o->size = -1;
            dbm_datum k{ks.data(), (int)ks.size()};
            dbm_datum v{vs.data(), (int)vs.size()};
            errno = 0;
            if (g.store(o->db, k, v, GDBM_REPLACE_V) < 0) {
                int e = errno;
                if (e)
                    raise_errno(api, vm, e, nullptr);
                else
                    raise_gdbm_error(api, vm, "gdbm_store() error");
                return 1;
            }
            return 0;
        },
        1);
}

static int h_delitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    return dbm_ext::hook_guard(
        api, vm,
        [&]() -> int {
            std::string ks;
            if (!dbm_ext::value_to_bytes(api, vm, key, ks, "gdbm mappings have bytes or string indices only"))
                return 1;
            if (!o || !o->db) {
                raise_closed(api, vm);
                return 1;
            }
            o->size = -1;
            dbm_datum k{ks.data(), (int)ks.size()};
            if (g.delitem(o->db, k) < 0) {
                if (gdbm_cur_errno() == GDBM_ITEM_NOT_FOUND_V)
                    return 1; // 未登记 pending → 宿主抛 KeyError(repr(key))
                raise_gdbm_error(api, vm, "gdbm_delete() error");
                return 1;
            }
            return 0;
        },
        1);
}

static pyl_value h_enter(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)self;
    (void)err;
    return api->self_value(vm);
}

static int h_exit(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value exc_type, pyl_value exc_val,
                  pyl_value exc_tb, int *err) {
    (void)api;
    (void)vm;
    (void)exc_type;
    (void)exc_val;
    (void)exc_tb;
    (void)err;
    GdbmObj *o = static_cast<GdbmObj *>(self);
    if (o && o->db) {
        g.close(o->db);
        o->db = nullptr;
    }
    return 0;
}

static void h_free(void *self) {
    GdbmObj *o = static_cast<GdbmObj *>(self);
    if (o && o->db && g.close) {
        g.close(o->db);
        o->db = nullptr;
    }
    delete o;
}

static const pyl_obj_hooks GDBM_HOOKS = {
    sizeof(pyl_obj_hooks),
    "_gdbm.gdbm",
    h_getattr,
    nullptr,
    h_free,
    0,
    0,
    nullptr, // mark
    nullptr, // iter
    nullptr, // next
    h_len,
    h_getitem,
    h_contains,
    nullptr, // call
    nullptr, // repr
    nullptr, // mark_slots
    h_setitem,
    h_delitem,
    nullptr, // delattr
    nullptr, // str
    h_bool,
    nullptr, // equal
    nullptr, // hash
    h_enter,
    h_exit,
    nullptr, // buffer
};

// ---------------------------------------------------------------- 模块级函数

static pyl_value f_open(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!dbm_ext::need_args(api, vm, nargs, 1, "open"))
            return PYL_UNDEF;
        std::string path;
        if (!dbm_ext::value_to_path(api, vm, api->arg(vm, 0), path))
            return PYL_UNDEF;

        std::string flags = "r";
        if (nargs >= 2) {
            pyl_value fv = api->arg(vm, 1);
            if (api->type(vm, fv) != PYL_T_STR) {
                const char *tn = api->type_name(vm, fv);
                char buf[160];
                snprintf(buf, sizeof buf, "open() argument 2 must be str, not %.100s", tn ? tn : "?");
                api->raise_exception(vm, "builtins", "TypeError", buf);
                return PYL_UNDEF;
            }
            size_t n = 0;
            const char *p = api->str_data(vm, fv, &n);
            if (api->pending(vm))
                return PYL_UNDEF;
            if (p && n > 0)
                flags.assign(p, n);
            else
                flags.clear();
        }
        int64_t mode = 0o666;
        if (nargs >= 3) {
            int ok = 0;
            mode = api->as_int(vm, api->arg(vm, 2), &ok);
            if (!ok) {
                api->raise_exception(vm, "builtins", "TypeError", "open() argument 3 must be int");
                return PYL_UNDEF;
            }
        }
        if (flags.empty()) {
            return dbm_ext::raise_error(api, vm, "_gdbm", "First flag must be one of 'r', 'w', 'c' or 'n'");
        }
        int iflags = 0;
        switch (flags[0]) {
        case 'r':
            iflags = GDBM_READER_V;
            break;
        case 'w':
            iflags = GDBM_WRITER_V;
            break;
        case 'c':
            iflags = GDBM_WRCREAT_V;
            break;
        case 'n':
            iflags = GDBM_NEWDB_V;
            break;
        default:
            return dbm_ext::raise_error(api, vm, "_gdbm", "First flag must be one of 'r', 'w', 'c' or 'n'");
        }
        for (size_t i = 1; i < flags.size(); i++) {
            switch (flags[i]) {
            case 'f':
                iflags |= GDBM_FAST_V;
                break;
            case 's':
                iflags |= GDBM_SYNC_V;
                break;
            case 'u':
                iflags |= GDBM_NOLOCK_V;
                break;
            default: {
                char buf[64];
                snprintf(buf, sizeof buf, "Flag '%c' is not supported.", (unsigned char)flags[i]);
                return dbm_ext::raise_error(api, vm, "_gdbm", buf);
            }
            }
        }

        GdbmOwner owner(new (std::nothrow) GdbmObj());
        if (!owner) {
            api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
        errno = 0;
        void *db = g.open(path.c_str(), 0, iflags, (int)mode, nullptr);
        if (!db) {
            int e = errno;
            if (e)
                return raise_errno(api, vm, e, &path);
            return raise_gdbm_error(api, vm, "gdbm_open() error");
        }
        owner->db = db;
        owner->size = -1;
        pyl_value box;
        if (pylua::new_object_protected(api, vm, &GDBM_HOOKS, owner, &box))
            return PYL_UNDEF; // owner 析构关闭句柄
        return box;
    });
}

static bool mod_set(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, pyl_value v) {
    if (api->pending(vm) || v == PYL_UNDEF) {
        if (!api->pending(vm))
            api->raise(vm, "_gdbm: failed to initialize '%s'", name);
        return false;
    }
    if (api->module_set(vm, m, name, v) != 0 || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_gdbm: module_set failed");
        return false;
    }
    return true;
}

} // namespace

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__gdbm(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                      void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        gdbm_api_init();
        if (!g_ok)
            return api->raise_exception(vm, "builtins", "ImportError", g_err[0] ? g_err : "libgdbm not found");
        pyl_value m = api->new_module(vm, "_gdbm");
        if (api->pending(vm) || m == PYL_UNDEF || m == PYL_NONE)
            return PYL_UNDEF;
        int err = 0;
        pyl_value base = api->find_global(vm, "builtins", "OSError", &err);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (err || base == PYL_NONE || base == PYL_UNDEF)
            return api->raise(vm, "_gdbm: builtins.OSError not found");
        pyl_value errcls = api->new_exception_type(vm, "_gdbm", "error", base);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (errcls == PYL_NONE || errcls == PYL_UNDEF)
            return api->raise(vm, "_gdbm: failed to create error type");
        if (!mod_set(api, vm, m, "error", errcls))
            return PYL_UNDEF;
        if (!mod_set(api, vm, m, "open", api->new_function(vm, f_open, nullptr)))
            return PYL_UNDEF;
        if (!mod_set(api, vm, m, "open_flags", api->new_str(vm, "rwcnfsu", 7)))
            return PYL_UNDEF;
        return m;
    } catch (const std::bad_alloc &) {
        return api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
    } catch (...) {
        return api->raise(vm, "_gdbm: C++ exception escaped plugin entry");
    }
}
