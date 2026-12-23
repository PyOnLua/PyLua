// mysqlclient_abi_proto.c — MysqlApi 函数表原型与官方 Connector/C 头的一致性校验
// ============================================================================
// 开发机专用（不进构建），与 mysqlclient_abi_check.c 配套（编译用法见该文件头）。
// 先包含官方 mysql.h，再以 MADB_ABI_CHECK_ALIAS 模式包含 mysqlclient_abi.h：手写类型
// 直接别名官方类型，于是“官方函数取地址”必须与 MysqlApi 同名字段类型完全一致
// （__builtin_types_compatible_p：调用约定、返回类型、各参数类型一并核对）。
// optionsv / get_option / get_info / set_server_option 的形参带枚举——手写头用 int，
// 这里只核对其余函数；枚举宽度由 mysqlclient_abi_check.c / mariadb_abi_check.c 断言。
// ============================================================================

#include <mysql.h>
#include <errmsg.h>
#include <stdio.h>

#define MADB_ABI_CHECK_ALIAS 1
#include "ext/mysqlclient/mysqlclient_abi.h"

static MysqlApi g;

#define CHK_FN(field, fn)                                                                                              \
    _Static_assert(__builtin_types_compatible_p(__typeof__(&fn), __typeof__(g.field)),                                 \
                   #field ": prototype mismatch with " #fn)

CHK_FN(init, mysql_init);
CHK_FN(real_connect, mysql_real_connect);
CHK_FN(close, mysql_close);
CHK_FN(real_query, mysql_real_query);
CHK_FN(send_query, mysql_send_query);
CHK_FN(read_query_result, mysql_read_query_result);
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
CHK_FN(kill, mysql_kill);
CHK_FN(dump_debug_info, mysql_dump_debug_info);
CHK_FN(refresh, mysql_refresh);
CHK_FN(stat, mysql_stat);
CHK_FN(escape_string, mysql_escape_string);
CHK_FN(real_escape_string, mysql_real_escape_string);
CHK_FN(set_character_set, mysql_set_character_set);
CHK_FN(character_set_name, mysql_character_set_name);
CHK_FN(get_character_set_info, mysql_get_character_set_info);
CHK_FN(get_client_info, mysql_get_client_info);
CHK_FN(get_client_version, mysql_get_client_version);
CHK_FN(get_server_info, mysql_get_server_info);
CHK_FN(get_server_version, mysql_get_server_version);
CHK_FN(get_host_info, mysql_get_host_info);
CHK_FN(get_proto_info, mysql_get_proto_info);
CHK_FN(debug, mysql_debug);
CHK_FN(server_init, mysql_server_init);
CHK_FN(server_end, mysql_server_end);
CHK_FN(reconnect, mariadb_reconnect);

int main(void) {
    printf("mysqlclient abi proto: OK\n");
    return 0;
}
