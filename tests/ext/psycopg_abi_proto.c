// psycopg_abi_proto.c — libpq_abi.h 函数表原型与官方 PostgreSQL 头的一致性校验
// ============================================================================
// 开发机专用（不进构建），与 psycopg_abi_check.c 配套（编译用法见该文件头）。
// 先包含官方 libpq-fe.h，再以 LPQ_ABI_CHECK_ALIAS 模式包含手写头：手写头里的类型
// 直接别名官方类型（含枚举形参与返回类型、PQnoticeReceiver），于是"官方函数取地址"
// 必须与 LibpqApi 同名字段类型完全一致（__builtin_types_compatible_p：调用约定、
// 返回类型、各参数类型一并核对）。这一步抓得到"库返回枚举却按 int 声明""形参少
// const"这类只在运行期才暴露的错误。
//
// 函数清单只写一遍（PG_FUNCS），同时用来核对字段总数：漏掉某个字段时
// sizeof(LibpqApi) 与清单条数不符，编译失败。
// ============================================================================

#include <libpq-fe.h>

#include <stdio.h>

#define LPQ_ABI_CHECK_ALIAS 1
#include "ext/psycopg/libpq_abi.h"

// 取地址只为核对类型，不调用
static LibpqApi g;

#define CHK_FN(field, fn)                                                   \
  _Static_assert(__builtin_types_compatible_p(__typeof__(&fn),              \
                                               __typeof__(g.field)),         \
                 #field ": prototype mismatch with " #fn)

// (函数表字段名, 官方函数名)，顺序同 LibpqApi
#define PG_FUNCS(X)                                                         \
  /* fe-connect.c */                                                       \
  X(connectdb, PQconnectdb)                                                 \
  X(connect_start, PQconnectStart)                                          \
  X(connect_poll, PQconnectPoll)                                            \
  X(finish, PQfinish)                                                       \
  X(conndefaults, PQconndefaults)                                           \
  X(conninfo_parse, PQconninfoParse)                                        \
  X(conninfo, PQconninfo)                                                   \
  X(conninfo_free, PQconninfoFree)                                          \
  X(reset_start, PQresetStart)                                              \
  X(reset_poll, PQresetPoll)                                                \
  X(reset, PQreset)                                                         \
  /* 取消正在执行的查询 */                                                   \
  X(cancel_create, PQcancelCreate)                                          \
  X(cancel_start, PQcancelStart)                                            \
  X(cancel_blocking, PQcancelBlocking)                                      \
  X(cancel_poll, PQcancelPoll)                                              \
  X(cancel_status, PQcancelStatus)                                          \
  X(cancel_socket, PQcancelSocket)                                          \
  X(cancel_error_message, PQcancelErrorMessage)                             \
  X(cancel_reset, PQcancelReset)                                            \
  X(cancel_finish, PQcancelFinish)                                          \
  X(get_cancel, PQgetCancel)                                                \
  X(free_cancel, PQfreeCancel)                                              \
  X(cancel, PQcancel)                                                       \
  /* 连接访问器 */                                                          \
  X(db, PQdb)                                                               \
  X(user, PQuser)                                                           \
  X(pass, PQpass)                                                           \
  X(host, PQhost)                                                           \
  X(hostaddr, PQhostaddr)                                                   \
  X(port, PQport)                                                           \
  X(tty, PQtty)                                                             \
  X(options, PQoptions)                                                     \
  X(status, PQstatus)                                                       \
  X(transaction_status, PQtransactionStatus)                                \
  X(parameter_status, PQparameterStatus)                                    \
  X(protocol_version, PQprotocolVersion)                                    \
  X(full_protocol_version, PQfullProtocolVersion)                           \
  X(server_version, PQserverVersion)                                        \
  X(error_message, PQerrorMessage)                                          \
  X(socket, PQsocket)                                                       \
  X(backend_pid, PQbackendPID)                                              \
  X(pipeline_status, PQpipelineStatus)                                      \
  X(connection_needs_password, PQconnectionNeedsPassword)                   \
  X(connection_used_password, PQconnectionUsedPassword)                      \
  X(connection_used_gssapi, PQconnectionUsedGSSAPI)                         \
  X(ssl_in_use, PQsslInUse)                                                 \
  X(set_notice_receiver, PQsetNoticeReceiver)                               \
  /* fe-exec.c */                                                          \
  X(exec, PQexec)                                                           \
  X(exec_params, PQexecParams)                                              \
  X(prepare, PQprepare)                                                     \
  X(exec_prepared, PQexecPrepared)                                          \
  X(send_query, PQsendQuery)                                                \
  X(send_query_params, PQsendQueryParams)                                   \
  X(send_prepare, PQsendPrepare)                                            \
  X(send_query_prepared, PQsendQueryPrepared)                               \
  X(set_single_row_mode, PQsetSingleRowMode)                                \
  X(set_chunked_rows_mode, PQsetChunkedRowsMode)                            \
  X(get_result, PQgetResult)                                                \
  X(is_busy, PQisBusy)                                                      \
  X(consume_input, PQconsumeInput)                                          \
  X(enter_pipeline_mode, PQenterPipelineMode)                               \
  X(exit_pipeline_mode, PQexitPipelineMode)                                 \
  X(pipeline_sync, PQpipelineSync)                                          \
  X(send_flush_request, PQsendFlushRequest)                                 \
  X(notifies, PQnotifies)                                                   \
  X(put_copy_data, PQputCopyData)                                           \
  X(put_copy_end, PQputCopyEnd)                                             \
  X(get_copy_data, PQgetCopyData)                                           \
  X(setnonblocking, PQsetnonblocking)                                       \
  X(isnonblocking, PQisnonblocking)                                         \
  X(flush, PQflush)                                                         \
  /* 结果访问器 */                                                          \
  X(result_status, PQresultStatus)                                          \
  X(result_error_message, PQresultErrorMessage)                             \
  X(result_error_field, PQresultErrorField)                                 \
  X(ntuples, PQntuples)                                                     \
  X(nfields, PQnfields)                                                     \
  X(binary_tuples, PQbinaryTuples)                                          \
  X(fname, PQfname)                                                         \
  X(ftable, PQftable)                                                       \
  X(ftablecol, PQftablecol)                                                 \
  X(fformat, PQfformat)                                                     \
  X(ftype, PQftype)                                                         \
  X(fsize, PQfsize)                                                         \
  X(fmod, PQfmod)                                                           \
  X(cmd_status, PQcmdStatus)                                                \
  X(oid_value, PQoidValue)                                                  \
  X(cmd_tuples, PQcmdTuples)                                                \
  X(getvalue, PQgetvalue)                                                   \
  X(getlength, PQgetlength)                                                 \
  X(getisnull, PQgetisnull)                                                 \
  X(nparams, PQnparams)                                                     \
  X(paramtype, PQparamtype)                                                 \
  /* 描述 / 关闭预编译语句与游标 */                                          \
  X(describe_prepared, PQdescribePrepared)                                  \
  X(describe_portal, PQdescribePortal)                                      \
  X(send_describe_prepared, PQsendDescribePrepared)                         \
  X(send_describe_portal, PQsendDescribePortal)                             \
  X(close_prepared, PQclosePrepared)                                        \
  X(close_portal, PQclosePortal)                                            \
  X(send_close_prepared, PQsendClosePrepared)                               \
  X(send_close_portal, PQsendClosePortal)                                   \
  /* 结果对象的建立与释放 */                                                 \
  X(clear, PQclear)                                                         \
  X(freemem, PQfreemem)                                                     \
  X(make_empty_result, PQmakeEmptyPGresult)                                 \
  X(set_result_attrs, PQsetResultAttrs)                                     \
  /* 转义 */                                                                \
  X(escape_string_conn, PQescapeStringConn)                                 \
  X(escape_literal, PQescapeLiteral)                                        \
  X(escape_identifier, PQescapeIdentifier)                                  \
  X(escape_bytea_conn, PQescapeByteaConn)                                   \
  X(unescape_bytea, PQunescapeBytea)                                        \
  X(escape_string, PQescapeString)                                          \
  X(escape_bytea, PQescapeBytea)                                            \
  /* 其它 */                                                                \
  X(encrypt_password_conn, PQencryptPasswordConn)                           \
  X(change_password, PQchangePassword)                                      \
  X(lib_version, PQlibVersion)                                              \
  X(ping, PQping)

#define PG_EXPAND_CHK(field, fn) CHK_FN(field, fn);
PG_FUNCS(PG_EXPAND_CHK)

// 清单条数 == 函数表字段数（函数表全是函数指针）：漏项或多项都在这里报出来
enum { PG_NFUNCS = 0
#define PG_COUNT_IT(field, fn) +1
       PG_FUNCS(PG_COUNT_IT)
};
_Static_assert(sizeof(LibpqApi) == PG_NFUNCS * sizeof(void*),
               "LibpqApi field count != entries in PG_FUNCS");

int main(void) {
  printf("psycopg_abi_proto: OK (%d function prototypes)\n", (int)PG_NFUNCS);
  return 0;
}
