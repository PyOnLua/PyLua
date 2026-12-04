// psycopg_abi_check.c — libpq_abi.h 与官方 PostgreSQL 头文件的布局/取值一致性校验
// ============================================================================
// 开发机专用（不进构建）：同时包含手写的 src/ext/psycopg/libpq_abi.h 与 PostgreSQL 官方
// include/（tools/postgresql-win/x64/include），用静态断言核对结构体布局与常量取值。
// 函数原型由同目录 psycopg_abi_proto.c 校验。更换 libpq 大版本后两者都必须重跑；
// 全部通过各输出一行 OK。
//
// 用法（仓库根目录，Git Bash；两个程序用同一组包含路径）：
//   gcc -std=gnu11 -Isrc -Itools/postgresql-win/x64/include tests/ext/psycopg_abi_check.c
//       -o build/psycopg_abi_check.exe
//   build/psycopg_abi_check.exe
//   gcc -std=gnu11 -Isrc -Itools/postgresql-win/x64/include tests/ext/psycopg_abi_proto.c
//       -o build/psycopg_abi_proto.exe
//   build/psycopg_abi_proto.exe
//
// 官方头只在编译这两步时用到：_psycopg.pil 本身不含官方头、不链接导入库。
// 校验范围：
//   * PQconninfoOption / PGnotify / PGresAttDesc 的 sizeof 与逐字段 offsetof；
//   * Oid 的宽度；libpq 用枚举之处（连接状态、轮询状态、执行状态、事务状态、PGPing、
//     pipeline 状态）的宽度 == int（手写头用 int 代替枚举）；
//   * 上述六个枚举与 PG_DIAG_* 诊断字段码的取值。
// ============================================================================

#include "ext/psycopg/libpq_abi.h"

#include <libpq-fe.h>

#include <stdio.h>

// 两侧都是枚举时直接比较会触发 -Wenum-compare：统一转成整数再比
#define SAME(a, b) _Static_assert((long long)(a) == (long long)(b), #a " != " #b)
#define SZ(a, b) _Static_assert(sizeof(a) == sizeof(b), "sizeof " #a " != sizeof " #b)
#define OFF(t1, t2, f) _Static_assert(offsetof(t1, f) == offsetof(t2, f), "offsetof " #f)

// ---------------------------------------------------------------- 标量与枚举宽度

SZ(lpq_oid, Oid);
_Static_assert(sizeof(lpq_oid) == 4, "Oid must be 32 bits");
SZ(ConnStatusType, int);
SZ(PostgresPollingStatusType, int);
SZ(ExecStatusType, int);
SZ(PGTransactionStatusType, int);
SZ(PGPing, int);
SZ(PGpipelineStatus, int);

// ---------------------------------------------------------------- 结构体布局

SZ(lpq_conninfo_option, PQconninfoOption);
OFF(lpq_conninfo_option, PQconninfoOption, keyword);
OFF(lpq_conninfo_option, PQconninfoOption, envvar);
OFF(lpq_conninfo_option, PQconninfoOption, compiled);
OFF(lpq_conninfo_option, PQconninfoOption, val);
OFF(lpq_conninfo_option, PQconninfoOption, label);
OFF(lpq_conninfo_option, PQconninfoOption, dispchar);
// 官方末字段名由 disp 与 size 两段拼成（记号粘贴只能在宏里做）；手写头的对应字段是 disp_size
#define OFF2(t, a, b) offsetof(t, a##b)
#define SIZE2(t, a, b) sizeof(((t*)0)->a##b)
_Static_assert(offsetof(lpq_conninfo_option, disp_size) == OFF2(PQconninfoOption, disp, size),
               "offsetof dispsize");
_Static_assert(sizeof(((lpq_conninfo_option*)0)->disp_size) ==
                   SIZE2(PQconninfoOption, disp, size),
               "width of dispsize");

SZ(lpq_notify, PGnotify);
OFF(lpq_notify, PGnotify, relname);
OFF(lpq_notify, PGnotify, be_pid);
OFF(lpq_notify, PGnotify, extra);
OFF(lpq_notify, PGnotify, next);

SZ(lpq_res_att_desc, PGresAttDesc);
OFF(lpq_res_att_desc, PGresAttDesc, name);
OFF(lpq_res_att_desc, PGresAttDesc, tableid);
OFF(lpq_res_att_desc, PGresAttDesc, columnid);
OFF(lpq_res_att_desc, PGresAttDesc, format);
OFF(lpq_res_att_desc, PGresAttDesc, typid);
OFF(lpq_res_att_desc, PGresAttDesc, typlen);
OFF(lpq_res_att_desc, PGresAttDesc, atttypmod);

// ---------------------------------------------------------------- 取值

#define SAME_C(x) SAME(LPQ_CONNECTION_##x, CONNECTION_##x)
SAME_C(OK);
SAME_C(BAD);
SAME_C(STARTED);
SAME_C(MADE);
SAME_C(AWAITING_RESPONSE);
SAME_C(AUTH_OK);
SAME_C(SETENV);
SAME_C(SSL_STARTUP);
SAME_C(NEEDED);
SAME_C(CHECK_WRITABLE);
SAME_C(CONSUME);
SAME_C(GSS_STARTUP);
SAME_C(CHECK_TARGET);
SAME_C(CHECK_STANDBY);
SAME_C(ALLOCATED);
SAME_C(AUTHENTICATING);

#define SAME_P(x) SAME(LPQ_PGRES_POLLING_##x, PGRES_POLLING_##x)
SAME_P(FAILED);
SAME_P(READING);
SAME_P(WRITING);
SAME_P(OK);
SAME_P(ACTIVE);

#define SAME_R(x) SAME(LPQ_PGRES_##x, PGRES_##x)
SAME_R(EMPTY_QUERY);
SAME_R(COMMAND_OK);
SAME_R(TUPLES_OK);
SAME_R(COPY_OUT);
SAME_R(COPY_IN);
SAME_R(BAD_RESPONSE);
SAME_R(NONFATAL_ERROR);
SAME_R(FATAL_ERROR);
SAME_R(COPY_BOTH);
SAME_R(SINGLE_TUPLE);
SAME_R(PIPELINE_SYNC);
SAME_R(PIPELINE_ABORTED);
SAME_R(TUPLES_CHUNK);

#define SAME_T(x) SAME(LPQ_PQTRANS_##x, PQTRANS_##x)
SAME_T(IDLE);
SAME_T(ACTIVE);
SAME_T(INTRANS);
SAME_T(INERROR);
SAME_T(UNKNOWN);

#define SAME_G(x) SAME(LPQ_PQPING_##x, PQPING_##x)
SAME_G(OK);
SAME_G(REJECT);
SAME_G(NO_RESPONSE);
SAME_G(NO_ATTEMPT);

#define SAME_L(x) SAME(LPQ_PQ_PIPELINE_##x, PQ_PIPELINE_##x)
SAME_L(OFF);
SAME_L(ON);
SAME_L(ABORTED);

#define SAME_D(x) SAME(LPQ_PG_DIAG_##x, PG_DIAG_##x)
SAME_D(SEVERITY);
SAME_D(SEVERITY_NONLOCALIZED);
SAME_D(SQLSTATE);
SAME_D(MESSAGE_PRIMARY);
SAME_D(MESSAGE_DETAIL);
SAME_D(MESSAGE_HINT);
SAME_D(STATEMENT_POSITION);
SAME_D(INTERNAL_POSITION);
SAME_D(INTERNAL_QUERY);
SAME_D(CONTEXT);
SAME_D(SCHEMA_NAME);
SAME_D(TABLE_NAME);
SAME_D(COLUMN_NAME);
SAME_D(DATATYPE_NAME);
SAME_D(CONSTRAINT_NAME);
SAME_D(SOURCE_FILE);
SAME_D(SOURCE_LINE);
SAME_D(SOURCE_FUNCTION);

// 参数个数上限（psycopg_core.c 的 pg_params_fill / pg_types_fill 用同一数字）
SAME(65535, PQ_QUERY_PARAM_MAX_LIMIT);

// ---------------------------------------------------------------- main

// 头文件里的特性宏（缺省视为 0：官方头早于对应特性）
#ifdef LIBPQ_HAS_PIPELINING
#define HAS_PIPELINING 1
#else
#define HAS_PIPELINING 0
#endif
#ifdef LIBPQ_HAS_ASYNC_CANCEL
#define HAS_ASYNC_CANCEL 1
#else
#define HAS_ASYNC_CANCEL 0
#endif
#ifdef LIBPQ_HAS_CHANGE_PASSWORD
#define HAS_CHANGE_PASSWORD 1
#else
#define HAS_CHANGE_PASSWORD 0
#endif
#ifdef LIBPQ_HAS_CHUNK_MODE
#define HAS_CHUNK_MODE 1
#else
#define HAS_CHUNK_MODE 0
#endif
#ifdef LIBPQ_HAS_CLOSE_PREPARED
#define HAS_CLOSE_PREPARED 1
#else
#define HAS_CLOSE_PREPARED 0
#endif
#ifdef LIBPQ_HAS_FULL_PROTOCOL_VERSION
#define HAS_FULL_PROTOCOL 1
#else
#define HAS_FULL_PROTOCOL 0
#endif

int main(void) {
  printf("psycopg_abi_check: OK (header features: pipelining=%d async_cancel=%d "
         "change_password=%d chunk_mode=%d close_prepared=%d full_protocol_version=%d)\n",
         HAS_PIPELINING, HAS_ASYNC_CANCEL, HAS_CHANGE_PASSWORD, HAS_CHUNK_MODE, HAS_CLOSE_PREPARED,
         HAS_FULL_PROTOCOL);
  return 0;
}
