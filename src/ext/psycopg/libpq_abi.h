// libpq_abi.h — libpq（PostgreSQL 客户端库）的最小 ABI 声明（外置 _psycopg.pil 用）
// ============================================================================
// 不包含 libpq-fe.h：按 PostgreSQL 公共头（libpq-fe.h / postgres_ext.h）的布局手写用到的
// 类型、常量与函数原型——与 sqlite_core.cpp "不含 sqlite3.h"、mariadb_abi.h 同法，构建期不需要
// PostgreSQL SDK。libpq 对外几乎全是"不透明句柄 + 函数"，有布局的结构只有 PGnotify、
// PQconninfoOption、PGresAttDesc 三个。
//
// 布局核对：tests/ext/psycopg_abi_check.c 同时包含本文件与官方 libpq-fe.h，对三个结构的
// sizeof/offsetof、枚举宽度与取值做静态断言；函数原型由 tests/ext/psycopg_abi_proto.c
// 逐函数核对。更换 libpq 大版本后两者都必须重跑（见 docs/psycopg驱动设计.md）。
//
// 版本门控（可选符号，缺失只降级对应功能）：与上游 psycopg 的 pq_ctypes 实现一致——
// ≥10 PQencryptPasswordConn；≥12 PQhostaddr；≥14 pipeline；≥16 PQconnectionUsedGSSAPI；
// ≥17 PQcancelConn 系列、close 系列、PQsetChunkedRowsMode、PQchangePassword；≥18
// PQfullProtocolVersion。版本号取 PQlibVersion()，形如 190001。
// ============================================================================
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef unsigned int lpq_oid; /* Oid（postgres_ext.h） */

// 结构体标签用自己的（lpq_*）：同标签无法与官方头同处一个编译单元，而校验程序需要把两边
// 的布局放在一处比对。LPQ_ABI_CHECK_ALIAS：仅原型校验用——调用方先包含官方 libpq-fe.h，
// 本头改为直接别名官方类型（含枚举形参/返回类型），函数表里的原型于是与官方函数类型
// 逐字可比。正常构建不定义。
#ifdef LPQ_ABI_CHECK_ALIAS
typedef PGconn lpq_conn;
typedef PGresult lpq_result;
typedef PGcancelConn lpq_cancel_conn;
typedef PGcancel lpq_cancel;
typedef PQconninfoOption lpq_conninfo_option;
typedef PGnotify lpq_notify;
typedef PGresAttDesc lpq_res_att_desc;
typedef ConnStatusType lpq_conn_status;
typedef PostgresPollingStatusType lpq_polling_status;
typedef ExecStatusType lpq_exec_status;
typedef PGTransactionStatusType lpq_txn_status;
typedef PGPing lpq_ping;
typedef PGpipelineStatus lpq_pipeline_status;
typedef PQnoticeReceiver lpq_notice_receiver_fn;
#else
typedef struct lpq_conn lpq_conn;               /* PGconn（不透明） */
typedef struct lpq_result lpq_result;           /* PGresult（不透明） */
typedef struct lpq_cancel_conn lpq_cancel_conn; /* PGcancelConn（不透明，libpq ≥ 17） */
typedef struct lpq_cancel lpq_cancel;           /* PGcancel（不透明） */

typedef struct lpq_conninfo_option { /* PQconninfoOption：keyword 恒非空，其余可 NULL */
    char *keyword, *envvar, *compiled, *val, *label, *dispchar;
    int disp_size; /* 官方字段名由 disp 与 size 两段拼成（校验程序用 disp##size 引用） */
} lpq_conninfo_option;

typedef struct lpq_notify {  /* PGnotify：relname/extra 归 libpq，用 PQfreemem 释放整条 */
    char *relname;           /* 通知通道名 */
    int be_pid;              /* 发通知的后端进程号 */
    char *extra;             /* 通知载荷 */
    struct lpq_notify *next; /* libpq 私有：同一批通知的链 */
} lpq_notify;

typedef struct lpq_res_att_desc { /* PGresAttDesc（PQsetResultAttrs 的入参） */
    char *name;
    lpq_oid tableid;
    int columnid;
    int format;
    lpq_oid typid;
    int typlen;
    int atttypmod;
} lpq_res_att_desc;

/* 官方头在这些位置用枚举；枚举宽度 == int 由 psycopg_abi_check.c 断言 */
typedef int lpq_conn_status;     /* ConnStatusType */
typedef int lpq_polling_status;  /* PostgresPollingStatusType */
typedef int lpq_exec_status;     /* ExecStatusType */
typedef int lpq_txn_status;      /* PGTransactionStatusType */
typedef int lpq_ping;            /* PGPing */
typedef int lpq_pipeline_status; /* PGpipelineStatus */
/* PQnoticeReceiver：通知/警告回调（arg 为 PQsetNoticeReceiver 传入的指针） */
typedef void (*lpq_notice_receiver_fn)(void *arg, const lpq_result *res);
#endif

// ---------------------------------------------------------------- ConnStatusType
#define LPQ_CONNECTION_OK 0
#define LPQ_CONNECTION_BAD 1
#define LPQ_CONNECTION_STARTED 2
#define LPQ_CONNECTION_MADE 3
#define LPQ_CONNECTION_AWAITING_RESPONSE 4
#define LPQ_CONNECTION_AUTH_OK 5
#define LPQ_CONNECTION_SETENV 6
#define LPQ_CONNECTION_SSL_STARTUP 7
#define LPQ_CONNECTION_NEEDED 8
#define LPQ_CONNECTION_CHECK_WRITABLE 9
#define LPQ_CONNECTION_CONSUME 10
#define LPQ_CONNECTION_GSS_STARTUP 11
#define LPQ_CONNECTION_CHECK_TARGET 12
#define LPQ_CONNECTION_CHECK_STANDBY 13
#define LPQ_CONNECTION_ALLOCATED 14
#define LPQ_CONNECTION_AUTHENTICATING 15

// ---------------------------------------------------------------- PostgresPollingStatusType
#define LPQ_PGRES_POLLING_FAILED 0
#define LPQ_PGRES_POLLING_READING 1
#define LPQ_PGRES_POLLING_WRITING 2
#define LPQ_PGRES_POLLING_OK 3
#define LPQ_PGRES_POLLING_ACTIVE 4

// ---------------------------------------------------------------- ExecStatusType
#define LPQ_PGRES_EMPTY_QUERY 0
#define LPQ_PGRES_COMMAND_OK 1
#define LPQ_PGRES_TUPLES_OK 2
#define LPQ_PGRES_COPY_OUT 3
#define LPQ_PGRES_COPY_IN 4
#define LPQ_PGRES_BAD_RESPONSE 5
#define LPQ_PGRES_NONFATAL_ERROR 6
#define LPQ_PGRES_FATAL_ERROR 7
#define LPQ_PGRES_COPY_BOTH 8
#define LPQ_PGRES_SINGLE_TUPLE 9
#define LPQ_PGRES_PIPELINE_SYNC 10
#define LPQ_PGRES_PIPELINE_ABORTED 11
#define LPQ_PGRES_TUPLES_CHUNK 12

// ---------------------------------------------------------------- PGTransactionStatusType
#define LPQ_PQTRANS_IDLE 0
#define LPQ_PQTRANS_ACTIVE 1
#define LPQ_PQTRANS_INTRANS 2
#define LPQ_PQTRANS_INERROR 3
#define LPQ_PQTRANS_UNKNOWN 4

// ---------------------------------------------------------------- PGPing
#define LPQ_PQPING_OK 0
#define LPQ_PQPING_REJECT 1
#define LPQ_PQPING_NO_RESPONSE 2
#define LPQ_PQPING_NO_ATTEMPT 3

// ---------------------------------------------------------------- PGpipelineStatus
#define LPQ_PQ_PIPELINE_OFF 0
#define LPQ_PQ_PIPELINE_ON 1
#define LPQ_PQ_PIPELINE_ABORTED 2

// ---------------------------------------------------------------- PQresultErrorField 的 fieldcode（PG_DIAG_*）
#define LPQ_PG_DIAG_SEVERITY 'S'
#define LPQ_PG_DIAG_SEVERITY_NONLOCALIZED 'V'
#define LPQ_PG_DIAG_SQLSTATE 'C'
#define LPQ_PG_DIAG_MESSAGE_PRIMARY 'M'
#define LPQ_PG_DIAG_MESSAGE_DETAIL 'D'
#define LPQ_PG_DIAG_MESSAGE_HINT 'H'
#define LPQ_PG_DIAG_STATEMENT_POSITION 'P'
#define LPQ_PG_DIAG_INTERNAL_POSITION 'p'
#define LPQ_PG_DIAG_INTERNAL_QUERY 'q'
#define LPQ_PG_DIAG_CONTEXT 'W'
#define LPQ_PG_DIAG_SCHEMA_NAME 's'
#define LPQ_PG_DIAG_TABLE_NAME 't'
#define LPQ_PG_DIAG_COLUMN_NAME 'c'
#define LPQ_PG_DIAG_DATATYPE_NAME 'd'
#define LPQ_PG_DIAG_CONSTRAINT_NAME 'n'
#define LPQ_PG_DIAG_SOURCE_FILE 'F'
#define LPQ_PG_DIAG_SOURCE_LINE 'L'
#define LPQ_PG_DIAG_SOURCE_FUNCTION 'R'

// ---------------------------------------------------------------- 函数表
// 字段名即 libpq 函数名的小写下划线形式（PQconnectdb → connectdb）。带 const 的形参按官方头。
typedef struct LibpqApi {
    /* === fe-connect.c === */
    lpq_conn *(*connectdb)(const char *conninfo);
    lpq_conn *(*connect_start)(const char *conninfo);
    lpq_polling_status (*connect_poll)(lpq_conn *conn);
    void (*finish)(lpq_conn *conn);
    lpq_conninfo_option *(*conndefaults)(void);
    lpq_conninfo_option *(*conninfo_parse)(const char *conninfo, char **errmsg);
    lpq_conninfo_option *(*conninfo)(lpq_conn *conn);
    void (*conninfo_free)(lpq_conninfo_option *connOptions);
    int (*reset_start)(lpq_conn *conn);
    lpq_polling_status (*reset_poll)(lpq_conn *conn);
    void (*reset)(lpq_conn *conn);
    /* === 取消正在执行的查询 === */
    lpq_cancel_conn *(*cancel_create)(lpq_conn *conn);
    int (*cancel_start)(lpq_cancel_conn *cancelConn);
    int (*cancel_blocking)(lpq_cancel_conn *cancelConn);
    lpq_polling_status (*cancel_poll)(lpq_cancel_conn *cancelConn);
    lpq_conn_status (*cancel_status)(const lpq_cancel_conn *cancelConn);
    int (*cancel_socket)(const lpq_cancel_conn *cancelConn);
    char *(*cancel_error_message)(const lpq_cancel_conn *cancelConn);
    void (*cancel_reset)(lpq_cancel_conn *cancelConn);
    void (*cancel_finish)(lpq_cancel_conn *cancelConn);
    lpq_cancel *(*get_cancel)(lpq_conn *conn);
    void (*free_cancel)(lpq_cancel *cancel);
    int (*cancel)(lpq_cancel *cancel, char *errbuf, int errbufsize);
    /* === 连接访问器 === */
    char *(*db)(const lpq_conn *conn);
    char *(*user)(const lpq_conn *conn);
    char *(*pass)(const lpq_conn *conn);
    char *(*host)(const lpq_conn *conn);
    char *(*hostaddr)(const lpq_conn *conn);
    char *(*port)(const lpq_conn *conn);
    char *(*tty)(const lpq_conn *conn);
    char *(*options)(const lpq_conn *conn);
    lpq_conn_status (*status)(const lpq_conn *conn);
    lpq_txn_status (*transaction_status)(const lpq_conn *conn);
    const char *(*parameter_status)(const lpq_conn *conn, const char *paramName);
    int (*protocol_version)(const lpq_conn *conn);
    int (*full_protocol_version)(const lpq_conn *conn);
    int (*server_version)(const lpq_conn *conn);
    char *(*error_message)(const lpq_conn *conn);
    int (*socket)(const lpq_conn *conn);
    int (*backend_pid)(const lpq_conn *conn);
    lpq_pipeline_status (*pipeline_status)(const lpq_conn *conn);
    int (*connection_needs_password)(const lpq_conn *conn);
    int (*connection_used_password)(const lpq_conn *conn);
    int (*connection_used_gssapi)(const lpq_conn *conn);
    int (*ssl_in_use)(lpq_conn *conn);
    lpq_notice_receiver_fn (*set_notice_receiver)(lpq_conn *conn, lpq_notice_receiver_fn proc, void *arg);
    /* === fe-exec.c === */
    lpq_result *(*exec)(lpq_conn *conn, const char *query);
    lpq_result *(*exec_params)(lpq_conn *conn, const char *command, int nParams, const lpq_oid *paramTypes,
                               const char *const *paramValues, const int *paramLengths, const int *paramFormats,
                               int resultFormat);
    lpq_result *(*prepare)(lpq_conn *conn, const char *stmtName, const char *query, int nParams,
                           const lpq_oid *paramTypes);
    lpq_result *(*exec_prepared)(lpq_conn *conn, const char *stmtName, int nParams, const char *const *paramValues,
                                 const int *paramLengths, const int *paramFormats, int resultFormat);
    int (*send_query)(lpq_conn *conn, const char *query);
    int (*send_query_params)(lpq_conn *conn, const char *command, int nParams, const lpq_oid *paramTypes,
                             const char *const *paramValues, const int *paramLengths, const int *paramFormats,
                             int resultFormat);
    int (*send_prepare)(lpq_conn *conn, const char *stmtName, const char *query, int nParams,
                        const lpq_oid *paramTypes);
    int (*send_query_prepared)(lpq_conn *conn, const char *stmtName, int nParams, const char *const *paramValues,
                               const int *paramLengths, const int *paramFormats, int resultFormat);
    int (*set_single_row_mode)(lpq_conn *conn);
    int (*set_chunked_rows_mode)(lpq_conn *conn, int chunkSize);
    lpq_result *(*get_result)(lpq_conn *conn);
    int (*is_busy)(lpq_conn *conn);
    int (*consume_input)(lpq_conn *conn);
    int (*enter_pipeline_mode)(lpq_conn *conn);
    int (*exit_pipeline_mode)(lpq_conn *conn);
    int (*pipeline_sync)(lpq_conn *conn);
    int (*send_flush_request)(lpq_conn *conn);
    lpq_notify *(*notifies)(lpq_conn *conn);
    int (*put_copy_data)(lpq_conn *conn, const char *buffer, int nbytes);
    int (*put_copy_end)(lpq_conn *conn, const char *errormsg);
    int (*get_copy_data)(lpq_conn *conn, char **buffer, int async);
    int (*setnonblocking)(lpq_conn *conn, int arg);
    int (*isnonblocking)(const lpq_conn *conn);
    int (*flush)(lpq_conn *conn);
    /* === 结果访问器 === */
    lpq_exec_status (*result_status)(const lpq_result *res);
    char *(*result_error_message)(const lpq_result *res);
    char *(*result_error_field)(const lpq_result *res, int fieldcode);
    int (*ntuples)(const lpq_result *res);
    int (*nfields)(const lpq_result *res);
    int (*binary_tuples)(const lpq_result *res);
    char *(*fname)(const lpq_result *res, int field_num);
    lpq_oid (*ftable)(const lpq_result *res, int field_num);
    int (*ftablecol)(const lpq_result *res, int field_num);
    int (*fformat)(const lpq_result *res, int field_num);
    lpq_oid (*ftype)(const lpq_result *res, int field_num);
    int (*fsize)(const lpq_result *res, int field_num);
    int (*fmod)(const lpq_result *res, int field_num);
    char *(*cmd_status)(lpq_result *res);
    lpq_oid (*oid_value)(const lpq_result *res);
    char *(*cmd_tuples)(lpq_result *res);
    char *(*getvalue)(const lpq_result *res, int tup_num, int field_num);
    int (*getlength)(const lpq_result *res, int tup_num, int field_num);
    int (*getisnull)(const lpq_result *res, int tup_num, int field_num);
    int (*nparams)(const lpq_result *res);
    lpq_oid (*paramtype)(const lpq_result *res, int param_num);
    /* === 描述 / 关闭预编译语句与游标 === */
    lpq_result *(*describe_prepared)(lpq_conn *conn, const char *stmt);
    lpq_result *(*describe_portal)(lpq_conn *conn, const char *portal);
    int (*send_describe_prepared)(lpq_conn *conn, const char *stmt);
    int (*send_describe_portal)(lpq_conn *conn, const char *portal);
    lpq_result *(*close_prepared)(lpq_conn *conn, const char *stmt);
    lpq_result *(*close_portal)(lpq_conn *conn, const char *portal);
    int (*send_close_prepared)(lpq_conn *conn, const char *stmt);
    int (*send_close_portal)(lpq_conn *conn, const char *portal);
    /* === 结果对象的建立与释放 === */
    void (*clear)(lpq_result *res);
    void (*freemem)(void *ptr);
    lpq_result *(*make_empty_result)(lpq_conn *conn, lpq_exec_status status);
    int (*set_result_attrs)(lpq_result *res, int numAttributes, lpq_res_att_desc *attDescs);
    /* === 转义 === */
    size_t (*escape_string_conn)(lpq_conn *conn, char *to, const char *from, size_t length, int *error);
    char *(*escape_literal)(lpq_conn *conn, const char *str, size_t len);
    char *(*escape_identifier)(lpq_conn *conn, const char *str, size_t len);
    unsigned char *(*escape_bytea_conn)(lpq_conn *conn, const unsigned char *from, size_t from_length,
                                        size_t *to_length);
    unsigned char *(*unescape_bytea)(const unsigned char *strtext, size_t *retbuflen);
    size_t (*escape_string)(char *to, const char *from, size_t length);
    unsigned char *(*escape_bytea)(const unsigned char *from, size_t from_length, size_t *to_length);
    /* === 其它 === */
    char *(*encrypt_password_conn)(lpq_conn *conn, const char *passwd, const char *user, const char *algorithm);
    lpq_result *(*change_password)(lpq_conn *conn, const char *user, const char *passwd);
    int (*lib_version)(void);
    lpq_ping (*ping)(const char *conninfo);
} LibpqApi;
