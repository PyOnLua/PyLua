// mariadb_abi_proto.c — mariadb_abi.h 函数表原型与官方 Connector/C 头的一致性校验
// ============================================================================
// 开发机专用（不进构建），与 mariadb_abi_check.c 配套（编译用法见该文件头）。
// 先包含官方 mysql.h，再以 MADB_ABI_CHECK_ALIAS 模式包含手写头：手写头里的类型
// 直接别名官方类型，于是"官方函数取地址"必须与 MariadbApi 同名字段类型完全一致
// （__builtin_types_compatible_p：调用约定、返回类型、各参数类型一并核对）。
// 这一步抓得到"库返回 my_bool 却按 int 声明"这类只在运行期才暴露的错误。
//
// 例外（不在此核对）：形参带枚举的 optionsv / get_option / get_info / stmt_attr_set
// 与 mariadb_field_attr——手写头用 int 代替枚举，GCC 视为不同类型；枚举宽度由
// mariadb_abi_check.c 断言 == int，这里改为逐个核对返回类型与实参可传递性。
// ============================================================================

#include <mysql.h>

#include <errmsg.h>

#include <stdio.h>

#define MADB_ABI_CHECK_ALIAS 1
#include "ext/mariadb/mariadb_abi.h"

// 取地址只为核对类型，不调用
static MariadbApi g;

#define CHK_FN(field, fn)                                                   \
  _Static_assert(__builtin_types_compatible_p(__typeof__(&fn),              \
                                               __typeof__(g.field)),         \
                 #field ": prototype mismatch with " #fn)

// 带枚举形参的函数：两侧各写一个（不求值的）调用表达式，返回类型必须一致
#define CHK_RET(field, ours, theirs)                                        \
  _Static_assert(__builtin_types_compatible_p(__typeof__(ours),             \
                                               __typeof__(theirs)),          \
                 #field ": return type mismatch")

CHK_FN(init, mysql_init);
CHK_FN(real_connect, mysql_real_connect);
CHK_FN(close, mysql_close);
CHK_FN(real_query, mysql_real_query);
CHK_FN(store_result, mysql_store_result);
CHK_FN(use_result, mysql_use_result);
CHK_FN(free_result, mysql_free_result);
CHK_FN(fetch_row, mysql_fetch_row);
CHK_FN(fetch_lengths, mysql_fetch_lengths);
CHK_FN(num_fields, mysql_num_fields);
CHK_FN(fetch_fields, mysql_fetch_fields);
CHK_FN(num_rows, mysql_num_rows);
CHK_FN(data_seek, mysql_data_seek);
CHK_FN(field_count, mysql_field_count);
CHK_FN(more_results, mysql_more_results);
CHK_FN(next_result, mysql_next_result);
CHK_FN(affected_rows, mysql_affected_rows);
CHK_FN(insert_id, mysql_insert_id);
CHK_FN(warning_count, mysql_warning_count);
CHK_FN(errcode, mysql_errno);
CHK_FN(error, mysql_error);
CHK_FN(sqlstate, mysql_sqlstate);
CHK_FN(info, mysql_info);
CHK_FN(thread_id, mysql_thread_id);
CHK_FN(autocommit, mysql_autocommit);
CHK_FN(commit, mysql_commit);
CHK_FN(rollback, mysql_rollback);
CHK_FN(select_db, mysql_select_db);
CHK_FN(ping, mysql_ping);
CHK_FN(reset_connection, mysql_reset_connection);
CHK_FN(change_user, mysql_change_user);
CHK_FN(reconnect, mariadb_reconnect);
CHK_FN(kill, mysql_kill);
CHK_FN(dump_debug_info, mysql_dump_debug_info);
CHK_FN(real_escape_string, mysql_real_escape_string);
CHK_FN(set_character_set, mysql_set_character_set);
CHK_FN(character_set_name, mysql_character_set_name);
CHK_FN(get_character_set_info, mysql_get_character_set_info);
CHK_FN(get_client_info, mysql_get_client_info);
CHK_FN(get_server_info, mysql_get_server_info);
CHK_FN(get_server_version, mysql_get_server_version);
CHK_FN(get_server_name, mysql_get_server_name);
CHK_FN(mariadb_connection, mariadb_connection);
CHK_FN(get_ssl_cipher, mysql_get_ssl_cipher);
CHK_FN(get_socket, mysql_get_socket);
CHK_FN(stmt_init, mysql_stmt_init);
CHK_FN(stmt_prepare, mysql_stmt_prepare);
CHK_FN(stmt_execute, mysql_stmt_execute);
CHK_FN(stmt_fetch, mysql_stmt_fetch);
CHK_FN(stmt_fetch_column, mysql_stmt_fetch_column);
CHK_FN(stmt_store_result, mysql_stmt_store_result);
CHK_FN(stmt_param_count, mysql_stmt_param_count);
CHK_FN(stmt_bind_param, mysql_stmt_bind_param);
CHK_FN(stmt_bind_result, mysql_stmt_bind_result);
CHK_FN(stmt_close, mysql_stmt_close);
CHK_FN(stmt_reset, mysql_stmt_reset);
CHK_FN(stmt_free_result, mysql_stmt_free_result);
CHK_FN(stmt_send_long_data, mysql_stmt_send_long_data);
CHK_FN(stmt_errno, mysql_stmt_errno);
CHK_FN(stmt_error, mysql_stmt_error);
CHK_FN(stmt_sqlstate, mysql_stmt_sqlstate);
CHK_FN(stmt_data_seek, mysql_stmt_data_seek);
CHK_FN(stmt_num_rows, mysql_stmt_num_rows);
CHK_FN(stmt_affected_rows, mysql_stmt_affected_rows);
CHK_FN(stmt_insert_id, mysql_stmt_insert_id);
CHK_FN(stmt_field_count, mysql_stmt_field_count);
CHK_FN(stmt_next_result, mysql_stmt_next_result);
CHK_FN(stmt_more_results, mysql_stmt_more_results);
CHK_FN(stmt_fetch_fields, mariadb_stmt_fetch_fields);

CHK_RET(optionsv, g.optionsv((madb_mysql*)0, 0, 0),
        mysql_optionsv((MYSQL*)0, (enum mysql_option)0, 0));
CHK_RET(get_option, g.get_option((madb_mysql*)0, 0, (void*)0),
        mysql_get_option((MYSQL*)0, (enum mysql_option)0, (void*)0));
CHK_RET(get_info, g.get_info((madb_mysql*)0, 0, (void*)0),
        mariadb_get_info((MYSQL*)0, (enum mariadb_value)0, (void*)0));
CHK_RET(stmt_attr_set, g.stmt_attr_set((madb_stmt*)0, 0, (const void*)0),
        mysql_stmt_attr_set((MYSQL_STMT*)0, (enum enum_stmt_attr_type)0, (const void*)0));
CHK_RET(field_attr, g.field_attr((madb_cstr*)0, (const madb_field*)0, 0),
        mariadb_field_attr((MARIADB_CONST_STRING*)0, (const MYSQL_FIELD*)0,
                           (enum mariadb_field_attr_t)0));

int main(void) {
  printf("mariadb_abi_proto: OK (Connector/C %s, client %s)\n", MARIADB_PACKAGE_VERSION,
         MARIADB_CLIENT_VERSION_STR);
  return 0;
}
