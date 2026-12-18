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
#include <string.h>

// DB-API 异常类的定义处（stdlib/db/dbapi/__init__.pyl）；抛错一律按 模块.类名 查找
#define PG_EXC_MODULE "db.dbapi"
// 插件类型的 type_name 前缀：最后一个 '.' 之后为类名（故 __module__ = db.drivers.psycopg.pq）
#define PG_TYPE_PREFIX "db.drivers.psycopg.pq."

// ---- 库句柄（psycopg_core.cpp）----
extern LibpqApi g_pg;
extern int g_pg_ok;        // 1 = 库已加载且全部必需符号就绪
extern int g_pg_version;   // PQlibVersion()（形如 190001）；未加载为 0
extern char g_pg_err[512]; // 加载失败原因（含最后尝试的路径与系统错误码）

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
// 建 T_PLUGIN 盒：失败先跑 on_fail(self) 再原样重抛
pyl_value pg_new_object(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *hooks, void *self,
                        void (*on_fail)(void *));
// 在 pcall_native 落点内跑 fn：失败先 cleanup(ud) 再原样重抛（调用点持有堆资源时用）
void pg_guard(const pyl_ApiV1 *api, pyl_vm *vm, pyl_pcall_native_fn fn, void *ud, void (*cleanup)(void *));
// C 串副本（malloc）；失败返回 NULL
char *pg_strdup(const char *s);

// ---- 实参辅助 ----
// 位置实参 i（0 起）缺省时取关键字实参 name；都没有 → PYL_UNDEF
pyl_value pg_arg_or_kw(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *name);
int pg_is_absent(pyl_value v); // PYL_UNDEF 或 None
// 缓冲类实参（bytes / bytearray / memoryview / str）→ (指针, 字节数)，指针仅到下次 api 调用有效；
// 空缓冲的指针可为 NULL。缺省/None/非缓冲 → TypeError（文案带类型名，v6 type_name）
const void *pg_buffer_ptr(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, size_t *out_len);
// 值的类型名（v6 type_name：不分配、不执行用户代码）；只用于报错文案，指针只到下次 api 调用
const char *pg_type_name(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v);
// 同上，但拷成 malloc 副本（带结尾 NUL；长度经 out_len 返回，允许内嵌 NUL）
unsigned char *pg_bytes_dup(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, size_t *out_len);
// 整数实参（bool 亦收）；缺省/None → dflt；其它类型 → TypeError
int64_t pg_arg_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, int64_t dflt);
// 把缓冲拷成 bytes 再释放（owned 为 NULL = 不释放；libpq_owned 选 PQfreemem 或 free）：
// new_bytes 的 OOM 异常不会让缓冲泄漏。n 为 0 时指针可为 NULL
pyl_value pg_take_buffer(const pyl_ApiV1 *api, pyl_vm *vm, void *owned, const void *p, size_t n, int libpq_owned);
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
typedef struct PgParams {
    int n;
    char **values; // n 个指针（NULL = SQL NULL），指向 arena 内的副本
    int *lengths;
    int *formats;
    lpq_oid *types;
    void *arena;
} PgParams;
// 先把 p 清零再填：中途抛错时调用方仍可 pg_params_free 回收已分配部分。
// types_v/formats_v 缺省或 None → 全 0（让服务器推断 / 文本格式）；长度与 values 不符 → ValueError
void pg_params_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value values_v, pyl_value types_v, pyl_value formats_v,
                    PgParams *p);
void pg_params_free(PgParams *p);
// 只有类型没有值的场合（prepare / send_prepare）：types → malloc 的 Oid 数组（None 元素 → 0）
void pg_types_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value types_v, lpq_oid **out, int *out_n);

// ---- conninfo / 转义（psycopg_core.cpp）----
// PQconninfoOption 数组 → [(keyword, envvar, compiled, val, label, dispchar, disp_size), ...]
// （bytes / None）。数组随后 PQconninfoFree。opts 为 NULL 时用 errmsg（PQconninfoParse 的
// 错误串，归 libpq）抛 OperationalError；errmsg 为 NULL 抛 MemoryError
pyl_value pg_conninfo_list(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conninfo_option *opts, char *errmsg);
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
// VM 调用在 libpq 调用返回后进行。回调传入的 PGresult 只在回调期间有效，故必须拷贝
typedef struct PgNotice {
    char *message;          // PQresultErrorMessage 的副本
    char *fields[PG_NDIAG]; // NULL = 无此字段
    int status;
    struct PgNotice *next;
} PgNotice;

typedef struct PgConn {
    lpq_conn *conn; // NULL = 已 finish
    // 脚本回调（notice_handler / notify_handler）：由 mark 钩子枚举、写入后调 barrier
    pyl_value notice_handler;
    pyl_value notify_handler;
    const pyl_ApiV1 *api; // 持久句柄释放用
    pyl_vm *vm;
    PgNotice *notice_head, *notice_tail; // 待投递的通知队列（FIFO）
    int notice_count;
} PgConn;

// PGresult 盒有两种形态，二选一：
//   普通结果：res 非空、notice == NULL。clear() 后 res == NULL（再访问 → ProgrammingError）
//   通知快照：notice 非空、res == NULL。由连接的通知队列脱钩而来，归本对象所有；上游同样把
//             通知以 PGresult 交给 notice_handler，但那份实参回调返回即失效，这份可长期持有
typedef struct PgRes {
    lpq_result *res;
    PgNotice *notice;
} PgRes;

typedef struct PgCancel {
    lpq_cancel *cancel; // NULL = 已 free
} PgCancel;

typedef struct PgCancelConn {
    lpq_cancel_conn *cc; // NULL = 已 finish
} PgCancelConn;

// ---- psycopg_result.cpp ----
extern const pyl_obj_hooks PG_RES_HOOKS;
// 接管 res（NULL → 返回 None）：建普通 PGresult 盒；建盒 OOM 时 PQclear(res)
pyl_value pg_result_wrap(const pyl_ApiV1 *api, pyl_vm *vm, lpq_result *res);
// 把一条已脱钩的通知记录包成 PGresult 盒（交给 notice_handler）；建盒 OOM 时释放记录
pyl_value pg_notice_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgNotice *n);
// 释放一条通知记录及其字段（兼容 void*：兼作 on_fail；容忍 NULL）
void pg_notice_free(void *n);

// ---- psycopg_conn.cpp ----
extern const pyl_obj_hooks PG_CONN_HOOKS;
// 接管 conn（NULL → MemoryError）：建 PGconn 盒并挂通知接收器；建盒 OOM 时 PQfinish(conn)
pyl_value pg_conn_wrap(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn);

// ---- psycopg_cancel.cpp ----
extern const pyl_obj_hooks PG_CANCEL_HOOKS;
extern const pyl_obj_hooks PG_CANCEL_CONN_HOOKS;
pyl_value pg_cancel_wrap(const pyl_ApiV1 *api, pyl_vm *vm, lpq_cancel *cancel);
pyl_value pg_cancel_conn_wrap(const pyl_ApiV1 *api, pyl_vm *vm, lpq_cancel_conn *cc);
