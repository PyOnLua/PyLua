// psycopg_internal.h — _psycopg.pil 内部共用声明（仅 src/ext/psycopg/*.c 包含）
// ============================================================================
// 本插件是上游 psycopg.pq 那一层——libpq 句柄 + 原语。分工（设计见 docs/psycopg驱动设计.md）：
//   psycopg_core.cpp    加载器、模块入口、模块级函数（连接/conninfo/转义/ping）、抛错与实参辅助
//   psycopg_conn.cpp    PGconn 对象（状态、send/exec、COPY、pipeline、通知队列）
//   psycopg_result.cpp  PGresult 对象（含交给 notice_handler 的通知快照）
//   psycopg_cancel.cpp  PGcancel / PGcancelConn 对象
//
// 值语义：文本一律 bytes（解码在上层脚本做）；整数即 libpq 的 int/枚举值；"没有数据"返回 None。
// 错误协议（异常优先，ABI v5 起）：可失败方法直接抛 db.dbapi 已定义的异常。
// free 钩子在 GC sweep 期执行：只释放 C 资源，不触碰任何 VM API。
// ============================================================================
#pragma once

#include "host/pylua_ext.h"
#include "libpq_abi.h"
#include <atomic>
#include <memory>
#include <new>
#include <string.h>

#include "host/pylua_ext.hpp"

// DB-API 异常类的定义处（stdlib/db/dbapi/__init__.pyl）；抛错一律按 模块.类名 查找
#define PG_EXC_MODULE "db.dbapi"
// 驱动脚本层的异常模块：已加载时原生优先抛这里的同名类（它是 db.dbapi 同类的子类，
// 两种 except 都能接）；未加载（裸用 _psycopg）时回落 PG_EXC_MODULE
#define PG_ERR_MODULE "db.drivers.psycopg.errors"
// 插件类型的 type_name 前缀：最后一个 '.' 之后为类名（故 __module__ = db.drivers.psycopg.pq）
#define PG_TYPE_PREFIX "db.drivers.psycopg.pq."

// ---- 库句柄（psycopg_core.cpp）----
extern LibpqApi g_pg;
extern std::atomic<int> g_pg_ok; // 1 = 库已加载且全部必需符号就绪
extern int g_pg_version;   // PQlibVersion()（形如 190001）；未加载为 0
extern char g_pg_err[512]; // 加载失败原因（含最后尝试的路径与系统错误码）

// ---- libpq 句柄/缓冲的属主（RAII：析构即调对应的 libpq 释放函数）----
// 所有权只经下列属主流转；非拥有的借用一律是裸指针/引用。数组元素带属主的场合不用 MallocPtr
// （它只 std::free，不跑元素析构），改用 std::unique_ptr<T[]>
struct PgConnDel {
    void operator()(lpq_conn *c) const noexcept { g_pg.finish(c); }
};
struct PgResDel {
    void operator()(lpq_result *r) const noexcept { g_pg.clear(r); }
};
struct PgCancelDel {
    void operator()(lpq_cancel *c) const noexcept { g_pg.free_cancel(c); }
};
struct PgCancelConnDel {
    void operator()(lpq_cancel_conn *c) const noexcept { g_pg.cancel_finish(c); }
};
struct PgConninfoDel {
    void operator()(lpq_conninfo_option *o) const noexcept { g_pg.conninfo_free(o); }
};
struct PgFreememDel {
    void operator()(void *p) const noexcept { g_pg.freemem(p); }
};
using PgConnPtr = std::unique_ptr<lpq_conn, PgConnDel>;
using PgResPtr = std::unique_ptr<lpq_result, PgResDel>;
using PgCancelPtr = std::unique_ptr<lpq_cancel, PgCancelDel>;
using PgCancelConnPtr = std::unique_ptr<lpq_cancel_conn, PgCancelConnDel>;
using PgConninfoPtr = std::unique_ptr<lpq_conninfo_option, PgConninfoDel>;
// PQfreemem 释放的缓冲（PQescape* 的结果、PQgetCopyData 的缓冲、PGnotify、PQconninfoParse 的错误串）
template <class T> using PgMemPtr = std::unique_ptr<T, PgFreememDel>;

int pg_api_init(void);
// 要用库的函数入口：库未就绪 → OperationalError(加载失败原因)
void pg_ensure_lib(const pyl_ApiV1 *api, pyl_vm *vm);

// ---- 抛错（v9 非抛出：只登记 pending 并返回，调用点必须立即 return）----
void pg_raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...);
void pg_raise_db(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...);
// 用连接上的 PQerrorMessage 抛 OperationalError（libpq 调用失败时的统一出口）
void pg_raise_conn_error(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, const char *what);
// PQerrorMessage → buf：去掉结尾换行与开头的严重级别前缀（"ERROR:  " 一类）
void pg_clean_conn_error(const char *em, char *buf, size_t cap);
void pg_need_version(const pyl_ApiV1 *api, pyl_vm *vm, int ver, const char *what);
// 可选符号 + 版本门控：函数表字段缺失或 libpq 版本不足 → NotSupportedError。
// api/vm 须在作用域内；用法限于返回 pyl_value 的函数（失败直接 return PYL_UNDEF）。
#define PG_REQUIRE(field, ver, what)                                                                                   \
    do {                                                                                                               \
        if (!g_pg.field || g_pg_version < (ver)) {                                                                     \
            pg_need_version(api, vm, (ver), what);                                                                     \
            return PYL_UNDEF;                                                                                          \
        }                                                                                                              \
    } while (0)

// ---- 受保护调用（异常时不泄漏资源）----
// 在 pcall_native 落点内跑 fn：fn 内的 C++ 异常（OOM、脚本异常）在落点被接住，登记 pending 后返回。
// 失败出口的资源回收靠调用方持有的属主随作用域析构，不再有 on_fail / cleanup 回调链；
// 建插件对象统一用 pylua::new_object_protected（host/pylua_ext.hpp）
void pg_guard(const pyl_ApiV1 *api, pyl_vm *vm, pyl_pcall_native_fn fn, void *ud);

// ---- 实参辅助 ----
// 位置实参 i（0 起）缺省时取关键字实参 name；都没有 → PYL_UNDEF
pyl_value pg_arg_or_kw(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *name);
int pg_is_absent(pyl_value v); // PYL_UNDEF 或 None
// 缓冲类实参（bytes / bytearray / memoryview / str）→ (指针, 字节数)，指针仅到下次 api 调用有效；
// 空缓冲的指针可为 NULL。缺省/None/非缓冲 → TypeError（文案带类型名，v6 type_name）
const void *pg_buffer_ptr(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, size_t *out_len);
// 值的类型名（v6 type_name：不分配、不执行用户代码）；只用于报错文案，指针只到下次 api 调用
const char *pg_type_name(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v);
// 同上，但拷成 malloc 副本（带结尾 NUL；长度经 out_len 返回，允许内嵌 NUL）；失败 → 空属主（pending 已登记）
pylua::MallocPtr<unsigned char[]> pg_bytes_dup(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname,
                                               size_t *out_len);
// 整数实参（bool 亦收）；缺省/None → dflt；其它类型 → TypeError
int64_t pg_arg_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, int64_t dflt);
// libpq 分配的缓冲 → bytes：owned 是缓冲属主（PQfreemem 释放），函数返回即释放；new_bytes 非抛出
// （OOM 只登记 pending），缓冲不会泄漏。n 为 0 时指针可为 NULL
template <class T> pyl_value pg_take_buffer(const pyl_ApiV1 *api, pyl_vm *vm, PgMemPtr<T> owned, size_t n) {
    return api->new_bytes(vm, n ? static_cast<const void *>(owned.get()) : "", n);
}
// 必填整数实参（位置 i，缺省时取关键字 name）：缺省或非整数 → TypeError
static inline int64_t pg_req_int(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *name) {
    pyl_value v = pg_arg_or_kw(api, vm, i, name);
    if (pg_is_absent(v))
        pg_raise_builtin(api, vm, "TypeError", "missing required argument '%s'", name);
    return pg_arg_int(api, vm, v, name, 0);
}
// libpq 的 C 串（libpq 所有，随下次调用失效）→ bytes；NULL → None
static inline pyl_value pg_cstr_bytes(const pyl_ApiV1 *api, pyl_vm *vm, const char *s) {
    return s ? api->new_bytes(vm, s, strlen(s)) : PYL_NONE;
}

#define PG_UNUSED(ab, nargs, kw) ((void)(ab), (void)(nargs), (void)(kw))

// ---- 连接参数编组（exec_params / send_query_params / exec_prepared / send_query_prepared 共用）
// 各成员是属主（默认构造即空）：values[i] 为 NULL = SQL NULL，否则指向 arena 内的副本
typedef struct PgParams {
    int n = 0;
    pylua::MallocPtr<char *[]> values;
    pylua::MallocPtr<int[]> lengths;
    pylua::MallocPtr<int[]> formats;
    pylua::MallocPtr<lpq_oid[]> types;
    pylua::MallocPtr<char[]> arena;
} PgParams;
// 先清空 p（回收上次内容）再填：中途出错时已分配的部分随属主释放。
// types_v/formats_v 缺省或 None → 全 0（让服务器推断 / 文本格式）；长度与 values 不符 → ValueError
void pg_params_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value values_v, pyl_value types_v, pyl_value formats_v,
                    PgParams *p);
// 只有类型没有值的场合（prepare / send_prepare）：types → 清零的 Oid 数组属主（None 元素 → 0）
void pg_types_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value types_v, pylua::MallocPtr<lpq_oid[]> &out, int &out_n);

// ---- conninfo / 转义（psycopg_core.cpp）----
// PQconninfoOption 数组 → [(keyword, envvar, compiled, val, label, dispchar, disp_size), ...]
// （bytes / None）。opts 是数组属主（函数内接管，返回时已 PQconninfoFree）。opts 为空时用
// errmsg（PQconninfoParse 的错误串，属主）抛 OperationalError；errmsg 为空抛 MemoryError
pyl_value pg_conninfo_list(const pyl_ApiV1 *api, pyl_vm *vm, PgConninfoPtr opts, PgMemPtr<char> errmsg);
// 任意缓冲类实参（bytes / bytearray / memoryview / str）。escape_literal / escape_identifier
// 必须带连接（conn 为 NULL → OperationalError）；escape_string / escape_bytea / unescape_bytea
// 的 conn 可为 NULL（无连接的转义：PQescapeString / PQescapeBytea）
pyl_value pg_escape_literal(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data);
pyl_value pg_escape_identifier(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data);
pyl_value pg_escape_string(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data);
pyl_value pg_escape_bytea(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data);
pyl_value pg_unescape_bytea(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value data);

// ---------------------------------------------------------------- 对象
// 诊断字段码（PQresultErrorField 的 fieldcode，与 pq._enums.DiagnosticField 同序）
#define PG_NDIAG 18
extern const char PG_DIAG_CODES[PG_NDIAG];
// 通知队列上限：超出丢最旧（处理器未及时投递时的保险丝）
#define PG_NOTICE_MAX 64

// 一条 libpq 通知/警告（notice_handler 的实参快照）。PQsetNoticeReceiver 回调里只做拷贝入队；
// VM 调用在 libpq 调用返回后进行。回调传入的 PGresult 只在回调期间有效，故必须拷贝。
// message / fields[i] 是副本属主（空 = 无）；next 是队列的侵入式链接：被指节点归前一节点的属主链所有
struct PgNotice {
    pylua::MallocPtr<char> message;          // PQresultErrorMessage 的副本
    pylua::MallocPtr<char> fields[PG_NDIAG]; // 空 = 无此字段
    int status = 0;
    std::unique_ptr<PgNotice> next;
    ~PgNotice(); // 待类型完整后才能定义（next 的删除器要析构 PgNotice）
};
using PgNoticeOwner = std::unique_ptr<PgNotice>;

struct PgConn {
    PgConnPtr conn; // 空 = 已 finish
    // 脚本回调（notice_handler / notify_handler）：由 mark 钩子枚举、写入后调 barrier
    pyl_value notice_handler = PYL_NONE;
    pyl_value notify_handler = PYL_NONE;
    const pyl_ApiV1 *api = nullptr; // 持久句柄释放用
    pyl_vm *vm = nullptr;
    PgNoticeOwner notice_head;       // 待投递的通知队列（FIFO，经 next 链接）
    PgNotice *notice_tail = nullptr; // 借用：队列末节点（空 = 队列空）
    int notice_count = 0;
};

// PGresult 盒有两种形态，二选一：
//   普通结果：res 非空、notice 为空。clear() 后 res 为空（再访问 → ProgrammingError）
//   通知快照：notice 非空、res 为空。由连接的通知队列脱钩而来，归本对象所有；上游同样把
//             通知以 PGresult 交给 notice_handler，但那份实参回调返回即失效，这份可长期持有
struct PgRes {
    PgResPtr res;
    PgNoticeOwner notice;
};

struct PgCancel {
    PgCancelPtr cancel; // 空 = 已 free
};

struct PgCancelConn {
    PgCancelConnPtr cc; // 空 = 已 finish
};

// ---- psycopg_result.cpp ----
extern const pyl_obj_hooks PG_RES_HOOKS;
// 接管 res（空 → 返回 None）：建普通 PGresult 盒。res 是属主：建盒失败（OOM）时由属主 PQclear
pyl_value pg_result_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgResPtr res);
// 把一条已脱钩的通知记录包成 PGresult 盒（交给 notice_handler）；n 是属主：建盒失败时记录随之释放
pyl_value pg_notice_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgNoticeOwner n);

// ---- psycopg_conn.cpp ----
extern const pyl_obj_hooks PG_CONN_HOOKS;
// 接管 conn：建 PGconn 盒并挂通知接收器。conn 是属主（空 → MemoryError）：建盒失败时由属主 PQfinish
pyl_value pg_conn_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgConnPtr conn);

// ---- psycopg_cancel.cpp ----
extern const pyl_obj_hooks PG_CANCEL_HOOKS;
extern const pyl_obj_hooks PG_CANCEL_CONN_HOOKS;
// 接管取消句柄（属主；空 → MemoryError）：建盒失败时由属主释放
pyl_value pg_cancel_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgCancelPtr cancel);
pyl_value pg_cancel_conn_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgCancelConnPtr cc);
