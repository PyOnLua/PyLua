// ndbm_core.cpp — 外置 _dbm.pil：BSD ndbm 原生低层（dbm.ndbm 后端）
// ============================================================================
// 对齐 CPython 3.15 `Modules/_dbmmodule.c`（_dbm.dbm 类型与 open 表面）：
//   * open(filename, flags='r', mode=0o666)：'r'/'w'/'rw'/'c'/'n'；
//   * 对象协议：__getitem__/__setitem__/__delitem__/__contains__/__len__/__bool__/
//     __enter__/__exit__；方法 close/keys/get/setdefault/clear；模块属性
//     open/error/library。
// 动态加载：不链接 ndbm，不依赖 ndbm.h；运行期按候选名动态加载系统库
//   POSIX: libgdbm_compat.so.4 → libgdbm_compat.so → libgdbm_compat.dylib
//   （GNU gdbm 的 ndbm 兼容层，API 与 ndbm.h 一致；另附 Berkeley libdb 候选）
//   Windows: .pil 同目录/可执行同目录 ndbm.dll / libgdbm_compat.dll → 系统搜索序
// 库缺失时模块入口抛 ImportError，dbm.open() 自动跳过本后端（同 CPython 行为）。
// 错误：_dbm.error 为 OSError 子类；dbm_error() 置位时 clearerr 后抛空消息 error（同
//   CPython）；系统调用失败按 errno 构造 OSError 形状（含 filename/errno 属性）。
// 数据属主：ndbm fetch/firstkey/nextkey 返回的 datum 由库自身持有（如 gdbm_compat 的
//   DBM->_dbm_memory/_dbm_fetch_val），拷贝为 bytes/列表后不 free（与 CPython 同法）。
// ============================================================================

#include "dbm_common.h"

#include <fcntl.h>

#include <climits>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>

namespace {

// ---------------------------------------------------------------- 动态函数表

struct NdbmApi {
    void *(*open)(const char *, int, int);
    void (*close)(void *);
    dbm_datum (*fetch)(void *, dbm_datum);
    int (*store)(void *, dbm_datum, dbm_datum, int);
    int (*delitem)(void *, dbm_datum);
    dbm_datum (*firstkey)(void *);
    dbm_datum (*nextkey)(void *);
    int (*error_fn)(void *);
    void (*clearerr_fn)(void *);
};

static NdbmApi g{};
static int g_ok = 0;
static char g_err[256] = "";
static char g_library[32] = "GNU gdbm";
static std::once_flag g_once;

static void ndbm_api_init() {
    std::call_once(g_once, []() {
        static const char *const names[] = {
            "libgdbm_compat.so.4", "libgdbm_compat.so", "libgdbm_compat.dylib",
            "libdb-6.2.so", "libdb-5.3.so", "libdb.so", "libdb.dylib",
            "ndbm.dll", "gdbm_compat.dll",
        };
        pylua::ext::LibGuard lib(nullptr);
        const char *chosen = nullptr;
        // 逐个候选测试：只有全套 dbm_* 符号齐全的库才算可用（libdb 通常不带 dbm_* 兼容符号）。
        for (const char *nm : names) {
            pylua::ext::LibGuard h(pylua::ext::dynlib_load_first((const void *)&ndbm_api_init, &nm, 1, true, false));
            if (!h.h)
                continue;
            bool all = true;
            static const char *const req[] = {"dbm_open",  "dbm_close",    "dbm_fetch",     "dbm_store",
                                              "dbm_delete", "dbm_firstkey", "dbm_nextkey", "dbm_error",
                                              "dbm_clearerr"};
            for (const char *sym : req) {
                if (!pylua::ext::dynlib_sym(h.h, sym)) {
                    all = false;
                    break;
                }
            }
            if (all) {
                lib.h = h.release();
                chosen = nm;
                break;
            }
        }
        if (!lib.h) {
            snprintf(g_err, sizeof g_err,
                     "ndbm library not found (tried libgdbm_compat.so.4/libgdbm_compat.so/libgdbm_compat.dylib)");
            return;
        }
        g.open = reinterpret_cast<decltype(g.open)>(pylua::ext::dynlib_sym(lib.h, "dbm_open"));
        g.close = reinterpret_cast<decltype(g.close)>(pylua::ext::dynlib_sym(lib.h, "dbm_close"));
        g.fetch = reinterpret_cast<decltype(g.fetch)>(pylua::ext::dynlib_sym(lib.h, "dbm_fetch"));
        g.store = reinterpret_cast<decltype(g.store)>(pylua::ext::dynlib_sym(lib.h, "dbm_store"));
        g.delitem = reinterpret_cast<decltype(g.delitem)>(pylua::ext::dynlib_sym(lib.h, "dbm_delete"));
        g.firstkey = reinterpret_cast<decltype(g.firstkey)>(pylua::ext::dynlib_sym(lib.h, "dbm_firstkey"));
        g.nextkey = reinterpret_cast<decltype(g.nextkey)>(pylua::ext::dynlib_sym(lib.h, "dbm_nextkey"));
        g.error_fn = reinterpret_cast<decltype(g.error_fn)>(pylua::ext::dynlib_sym(lib.h, "dbm_error"));
        g.clearerr_fn = reinterpret_cast<decltype(g.clearerr_fn)>(pylua::ext::dynlib_sym(lib.h, "dbm_clearerr"));
        lib.release();
        if (chosen && strstr(chosen, "libdb"))
            snprintf(g_library, sizeof g_library, "Berkeley DB");
        else
            snprintf(g_library, sizeof g_library, "GNU gdbm");
        g_ok = 1;
    });
}

// ---------------------------------------------------------------- 错误助手

static pyl_value raise_errno(const pyl_ApiV1 *api, pyl_vm *vm, int e, const std::string *filename) {
    std::string msg = dbm_ext::errno_message(e, filename);
    return dbm_ext::raise_error(api, vm, "_dbm", msg.c_str(), filename, e);
}

static pyl_value raise_closed(const pyl_ApiV1 *api, pyl_vm *vm) {
    return dbm_ext::raise_error(api, vm, "_dbm", "DBM object has already been closed");
}

// ---------------------------------------------------------------- 对象

struct NdbmObj {
    void *db = nullptr;
    int readonly = 0;
    int64_t size = -1; // 缓存长度；-1 = 未知
};

struct NdbmDeleter {
    void operator()(NdbmObj *o) const noexcept {
        if (!o)
            return;
        if (o->db && g.close)
            g.close(o->db);
        delete o;
    }
};
using NdbmOwner = std::unique_ptr<NdbmObj, NdbmDeleter>;

// ---------------------------------------------------------------- 对象方法

static pyl_value f_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    NdbmObj *o = static_cast<NdbmObj *>(user);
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
    NdbmObj *o = static_cast<NdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        pyl_value list = api->new_list(vm);
        if (api->pending(vm))
            return PYL_UNDEF;
        uint32_t mark = api->temp_mark(vm);
        for (dbm_datum key = g.firstkey(o->db); key.dptr; key = g.nextkey(o->db)) {
            if (key.dsize < 0)
                return dbm_ext::raise_error(api, vm, "_dbm", "dbm_firstkey() negative size");
            pyl_value item = api->new_bytes(vm, key.dptr, (size_t)key.dsize);
            if (api->pending(vm))
                return PYL_UNDEF;
            int rc = api->list_push(vm, list, item);
            if (rc != 0 || api->pending(vm))
                return PYL_UNDEF;
            api->temp_release(vm, mark);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
        return list;
    });
}

static pyl_value f_clear(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    NdbmObj *o = static_cast<NdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!o || !o->db)
            return raise_closed(api, vm);
        o->size = -1;
        for (;;) {
            dbm_datum key = g.firstkey(o->db);
            if (!key.dptr)
                break;
            if (g.delitem(o->db, key) < 0) {
                if (g.clearerr_fn)
                    g.clearerr_fn(o->db);
                return dbm_ext::raise_error(api, vm, "_dbm", "cannot delete item from database");
            }
        }
        return PYL_NONE;
    });
}

static pyl_value f_get(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    NdbmObj *o = static_cast<NdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!dbm_ext::need_args(api, vm, nargs, 1, "get"))
            return PYL_UNDEF;
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, api->arg(vm, 0), ks, "dbm mappings have bytes or string keys only"))
            return PYL_UNDEF;
        if (!o || !o->db)
            return raise_closed(api, vm);
        dbm_datum k{ks.data(), (int)ks.size()};
        dbm_datum d = g.fetch(o->db, k);
        if (!d.dptr)
            return nargs >= 2 ? api->arg(vm, 1) : PYL_NONE;
        if (d.dsize < 0)
            return dbm_ext::raise_error(api, vm, "_dbm", "dbm_fetch() negative size");
        return api->new_bytes(vm, d.dptr, (size_t)d.dsize);
    });
}

static pyl_value f_setdefault(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    NdbmObj *o = static_cast<NdbmObj *>(user);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!dbm_ext::need_args(api, vm, nargs, 1, "setdefault"))
            return PYL_UNDEF;
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, api->arg(vm, 0), ks, "dbm mappings have bytes or string keys only"))
            return PYL_UNDEF;
        if (!o || !o->db)
            return raise_closed(api, vm);
        dbm_datum k{ks.data(), (int)ks.size()};
        dbm_datum d = g.fetch(o->db, k);
        if (d.dptr) {
            if (d.dsize < 0)
                return dbm_ext::raise_error(api, vm, "_dbm", "dbm_fetch() negative size");
            return api->new_bytes(vm, d.dptr, (size_t)d.dsize);
        }
        pyl_value def = nargs >= 2 ? api->arg(vm, 1) : PYL_NONE;
        std::string vs;
        if (nargs < 2) {
            vs.clear();
        } else if (!dbm_ext::value_to_bytes(api, vm, def, vs,
                                             "dbm mappings have bytes or string elements only")) {
            return PYL_UNDEF;
        }
        o->size = -1;
        dbm_datum v{vs.data(), (int)vs.size()};
        if (g.store(o->db, k, v, 0 /* DBM_INSERT */) < 0) {
            if (g.clearerr_fn)
                g.clearerr_fn(o->db);
            return dbm_ext::raise_error(api, vm, "_dbm", "cannot add item to database");
        }
        if (nargs >= 2)
            return def;
        return api->new_bytes(vm, "", 0);
    });
}

// ---------------------------------------------------------------- 对象钩子

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        if (!strcmp(name, "close"))
            return api->new_function(vm, f_close, self);
        if (!strcmp(name, "keys"))
            return api->new_function(vm, f_keys, self);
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
    NdbmObj *o = static_cast<NdbmObj *>(self);
    try {
        if (!o || !o->db) {
            raise_closed(api, vm);
            *err = 1;
            return -1;
        }
        if (o->size < 0) {
            int64_t n = 0;
            for (dbm_datum key = g.firstkey(o->db); key.dptr; key = g.nextkey(o->db))
                n++;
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
            api->raise(vm, "_dbm: internal error");
        *err = 1;
        return -1;
    }
}

static int h_bool(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    NdbmObj *o = static_cast<NdbmObj *>(self);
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
            return 1; // 不缓存非空结果（CPython 同）；key 由库持有
        },
        0);
}

static int h_contains(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value item, int *err) {
    NdbmObj *o = static_cast<NdbmObj *>(self);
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
                snprintf(buf, sizeof buf, "dbm key must be bytes or string, not %.100s", tn ? tn : "?");
                api->raise_exception(vm, "builtins", "TypeError", buf);
                *err = 1;
                return 0;
            }
            std::string ks;
            if (!dbm_ext::value_to_bytes(api, vm, item, ks, "dbm key must be bytes or string")) {
                *err = 1;
                return 0;
            }
            dbm_datum k{ks.data(), (int)ks.size()};
            dbm_datum val = g.fetch(o->db, k);
            return val.dptr != nullptr ? 1 : 0;
        },
        0);
}

static pyl_value h_getitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, int *err) {
    NdbmObj *o = static_cast<NdbmObj *>(self);
    return dbm_ext::value_guard(api, vm, [&]() -> pyl_value {
        std::string ks;
        if (!dbm_ext::value_to_bytes(api, vm, key, ks, "dbm mappings have bytes or string keys only")) {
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
        if (g.error_fn && g.error_fn(o->db)) {
            if (g.clearerr_fn)
                g.clearerr_fn(o->db);
            *err = 1;
            return dbm_ext::raise_error(api, vm, "_dbm", "");
        }
        if (d.dsize < 0) {
            *err = 1;
            return dbm_ext::raise_error(api, vm, "_dbm", "dbm_fetch() negative size");
        }
        return api->new_bytes(vm, d.dptr, (size_t)d.dsize);
    });
}

static int h_setitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, pyl_value val) {
    NdbmObj *o = static_cast<NdbmObj *>(self);
    return dbm_ext::hook_guard(
        api, vm,
        [&]() -> int {
            std::string ks, vs;
            if (!dbm_ext::value_to_bytes(api, vm, key, ks, "dbm mappings have bytes or string keys only"))
                return 1;
            if (!o || !o->db) {
                raise_closed(api, vm);
                return 1;
            }
            if (!dbm_ext::value_to_bytes(api, vm, val, vs, "dbm mappings have bytes or string elements only"))
                return 1;
            o->size = -1;
            dbm_datum k{ks.data(), (int)ks.size()};
            dbm_datum v{vs.data(), (int)vs.size()};
            if (g.store(o->db, k, v, 1 /* DBM_REPLACE */) < 0) {
                if (g.clearerr_fn)
                    g.clearerr_fn(o->db);
                dbm_ext::raise_error(api, vm, "_dbm", "cannot add item to database");
                return 1;
            }
            if (g.error_fn && g.error_fn(o->db)) {
                if (g.clearerr_fn)
                    g.clearerr_fn(o->db);
                dbm_ext::raise_error(api, vm, "_dbm", "");
                return 1;
            }
            return 0;
        },
        1);
}

static int h_delitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key) {
    NdbmObj *o = static_cast<NdbmObj *>(self);
    return dbm_ext::hook_guard(
        api, vm,
        [&]() -> int {
            std::string ks;
            if (!dbm_ext::value_to_bytes(api, vm, key, ks, "dbm mappings have bytes or string keys only"))
                return 1;
            if (!o || !o->db) {
                raise_closed(api, vm);
                return 1;
            }
            o->size = -1;
            dbm_datum k{ks.data(), (int)ks.size()};
            if (g.delitem(o->db, k) < 0) {
                if (g.clearerr_fn)
                    g.clearerr_fn(o->db);
                if (o->readonly) {
                    dbm_ext::raise_error(api, vm, "_dbm", "cannot delete item from database");
                    return 1;
                }
                return 1; // 可写库缺键 → 未登记 pending → 宿主抛 KeyError(repr(key))
            }
            if (g.error_fn && g.error_fn(o->db)) {
                if (g.clearerr_fn)
                    g.clearerr_fn(o->db);
                dbm_ext::raise_error(api, vm, "_dbm", "");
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
    NdbmObj *o = static_cast<NdbmObj *>(self);
    if (o && o->db) {
        g.close(o->db);
        o->db = nullptr;
    }
    return 0;
}

static void h_free(void *self) {
    NdbmObj *o = static_cast<NdbmObj *>(self);
    if (o && o->db && g.close) {
        g.close(o->db);
        o->db = nullptr;
    }
    delete o;
}

static const pyl_obj_hooks DBM_HOOKS = {
    sizeof(pyl_obj_hooks),
    "_dbm.dbm",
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
            flags.assign(p ? p : "", n);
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
        int oflags = 0;
        int readonly = 0;
        if (flags == "r") {
            oflags = O_RDONLY;
            readonly = 1;
        } else if (flags == "w") {
            oflags = O_RDWR;
        } else if (flags == "rw") {
            oflags = O_RDWR | O_CREAT;
        } else if (flags == "c") {
            oflags = O_RDWR | O_CREAT;
        } else if (flags == "n") {
            oflags = O_RDWR | O_CREAT | O_TRUNC;
        } else {
            return dbm_ext::raise_error(api, vm, "_dbm", "arg 2 to open should be 'r', 'w', 'c', or 'n'");
        }

        NdbmOwner owner(new (std::nothrow) NdbmObj());
        if (!owner) {
            api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
        errno = 0;
        void *db = g.open(path.c_str(), oflags, (int)mode);
        if (!db) {
            int e = errno;
            if (e)
                return raise_errno(api, vm, e, &path);
            // 无 errno 时仍带路径与 filename 属性（同 CPython OSError 形状）
            std::string msg = "dbm_open() error: '" + path + "'";
            return dbm_ext::raise_error(api, vm, "_dbm", msg.c_str(), &path, 0);
        }
        owner->db = db;
        owner->readonly = readonly;
        owner->size = -1;
        pyl_value box;
        if (pylua::new_object_protected(api, vm, &DBM_HOOKS, owner, &box))
            return PYL_UNDEF;
        return box;
    });
}

static bool mod_set(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, pyl_value v) {
    if (api->pending(vm) || v == PYL_UNDEF) {
        if (!api->pending(vm))
            api->raise(vm, "_dbm: failed to initialize '%s'", name);
        return false;
    }
    if (api->module_set(vm, m, name, v) != 0 || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_dbm: module_set failed");
        return false;
    }
    return true;
}

} // namespace

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__dbm(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                     void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        ndbm_api_init();
        if (!g_ok)
            return api->raise_exception(vm, "builtins", "ImportError", g_err[0] ? g_err : "ndbm library not found");
        pyl_value m = api->new_module(vm, "_dbm");
        if (api->pending(vm) || m == PYL_UNDEF || m == PYL_NONE)
            return PYL_UNDEF;
        int err = 0;
        pyl_value base = api->find_global(vm, "builtins", "OSError", &err);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (err || base == PYL_NONE || base == PYL_UNDEF)
            return api->raise(vm, "_dbm: builtins.OSError not found");
        pyl_value errcls = api->new_exception_type(vm, "_dbm", "error", base);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (errcls == PYL_NONE || errcls == PYL_UNDEF)
            return api->raise(vm, "_dbm: failed to create error type");
        if (!mod_set(api, vm, m, "error", errcls))
            return PYL_UNDEF;
        if (!mod_set(api, vm, m, "open", api->new_function(vm, f_open, nullptr)))
            return PYL_UNDEF;
        if (!mod_set(api, vm, m, "library", api->new_str(vm, g_library, strlen(g_library))))
            return PYL_UNDEF;
        return m;
    } catch (const std::bad_alloc &) {
        return api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
    } catch (...) {
        return api->raise(vm, "_dbm: C++ exception escaped plugin entry");
    }
}
