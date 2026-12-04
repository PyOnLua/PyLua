// mariadb_abi_check.c — mariadb_abi.h 与官方 Connector/C 头文件的布局/取值一致性校验
// ============================================================================
// 开发机专用（不进构建）：同时包含手写的 src/ext/mariadb/mariadb_abi.h 与官方
// include/（tools/mariadb-win/x64/include），用静态断言核对结构体布局与常量取值。
// 函数原型由同目录 mariadb_abi_proto.c 校验。更换 Connector/C 大版本后两者都必须
// 重跑；全部通过各输出一行 OK。
//
// 用法（仓库根目录，Git Bash；两个程序用同一组包含路径）：
//   gcc -std=gnu11 -Isrc -Itools/mariadb-win/x64/include tests/ext/mariadb_abi_check.c
//       -o build/mariadb_abi_check.exe
//   build/mariadb_abi_check.exe
//   gcc -std=gnu11 -Isrc -Itools/mariadb-win/x64/include tests/ext/mariadb_abi_proto.c
//       -o build/mariadb_abi_proto.exe
//   build/mariadb_abi_proto.exe
//
// 官方头只在编译这两步时用到：_mariadb.pil 本身不含官方头、不链接导入库。Connector/C
// 3.4 的 mysql.h 已自带 mariadb_stmt.h（无包含卫哨），不要再单独包含。
// 校验范围：
//   * MYSQL_FIELD / MYSQL_BIND / MYSQL_TIME / MY_CHARSET_INFO / MARIADB_CONST_STRING
//     的 sizeof 与逐字段 offsetof；
//   * 字段类型、选项、mariadb_get_info 取值、字段标志、服务器状态、能力位、客户端
//     错误码的取值；
//   * 带枚举形参的函数所涉枚举的宽度 == int（手写头用 int 代替枚举）。
// ============================================================================

#include "ext/mariadb/mariadb_abi.h"

#include <mysql.h>

#include <errmsg.h>

#include <stdio.h>

// 两侧都是枚举时直接比较会触发 -Wenum-compare：统一转成整数再比
#define SAME(a, b) _Static_assert((long long)(a) == (long long)(b), #a " != " #b)
#define SZ(a, b) _Static_assert(sizeof(a) == sizeof(b), "sizeof " #a " != sizeof " #b)
#define OFF(t1, t2, f) _Static_assert(offsetof(t1, f) == offsetof(t2, f), "offsetof " #f)

// ---------------------------------------------------------------- 结构体布局

SZ(madb_field, MYSQL_FIELD);
OFF(madb_field, MYSQL_FIELD, name);
OFF(madb_field, MYSQL_FIELD, org_name);
OFF(madb_field, MYSQL_FIELD, table);
OFF(madb_field, MYSQL_FIELD, org_table);
OFF(madb_field, MYSQL_FIELD, db);
OFF(madb_field, MYSQL_FIELD, catalog);
OFF(madb_field, MYSQL_FIELD, def);
OFF(madb_field, MYSQL_FIELD, length);
OFF(madb_field, MYSQL_FIELD, max_length);
OFF(madb_field, MYSQL_FIELD, name_length);
OFF(madb_field, MYSQL_FIELD, org_name_length);
OFF(madb_field, MYSQL_FIELD, table_length);
OFF(madb_field, MYSQL_FIELD, org_table_length);
OFF(madb_field, MYSQL_FIELD, db_length);
OFF(madb_field, MYSQL_FIELD, catalog_length);
OFF(madb_field, MYSQL_FIELD, def_length);
OFF(madb_field, MYSQL_FIELD, flags);
OFF(madb_field, MYSQL_FIELD, decimals);
OFF(madb_field, MYSQL_FIELD, charsetnr);
OFF(madb_field, MYSQL_FIELD, type);
OFF(madb_field, MYSQL_FIELD, extension);
SZ(enum enum_field_types, int);  // type 列与 MYSQL_BIND.buffer_type 都按 int 手写

SZ(madb_bind, MYSQL_BIND);
OFF(madb_bind, MYSQL_BIND, length);
OFF(madb_bind, MYSQL_BIND, is_null);
OFF(madb_bind, MYSQL_BIND, buffer);
OFF(madb_bind, MYSQL_BIND, error);
OFF(madb_bind, MYSQL_BIND, u);
OFF(madb_bind, MYSQL_BIND, store_param_func);
OFF(madb_bind, MYSQL_BIND, fetch_result);
OFF(madb_bind, MYSQL_BIND, skip_result);
OFF(madb_bind, MYSQL_BIND, buffer_length);
OFF(madb_bind, MYSQL_BIND, offset);
OFF(madb_bind, MYSQL_BIND, length_value);
OFF(madb_bind, MYSQL_BIND, flags);
OFF(madb_bind, MYSQL_BIND, pack_length);
OFF(madb_bind, MYSQL_BIND, buffer_type);
OFF(madb_bind, MYSQL_BIND, error_value);
OFF(madb_bind, MYSQL_BIND, is_unsigned);
OFF(madb_bind, MYSQL_BIND, long_data_used);
OFF(madb_bind, MYSQL_BIND, is_null_value);
OFF(madb_bind, MYSQL_BIND, extension);

SZ(madb_time, MYSQL_TIME);
OFF(madb_time, MYSQL_TIME, year);
OFF(madb_time, MYSQL_TIME, month);
OFF(madb_time, MYSQL_TIME, day);
OFF(madb_time, MYSQL_TIME, hour);
OFF(madb_time, MYSQL_TIME, minute);
OFF(madb_time, MYSQL_TIME, second);
OFF(madb_time, MYSQL_TIME, second_part);
OFF(madb_time, MYSQL_TIME, neg);
OFF(madb_time, MYSQL_TIME, time_type);

SZ(madb_cstr, MARIADB_CONST_STRING);
OFF(madb_cstr, MARIADB_CONST_STRING, str);
OFF(madb_cstr, MARIADB_CONST_STRING, length);

SZ(madb_charset_info, MY_CHARSET_INFO);
OFF(madb_charset_info, MY_CHARSET_INFO, number);
OFF(madb_charset_info, MY_CHARSET_INFO, state);
OFF(madb_charset_info, MY_CHARSET_INFO, csname);
OFF(madb_charset_info, MY_CHARSET_INFO, name);
OFF(madb_charset_info, MY_CHARSET_INFO, comment);
OFF(madb_charset_info, MY_CHARSET_INFO, dir);
OFF(madb_charset_info, MY_CHARSET_INFO, mbminlen);
OFF(madb_charset_info, MY_CHARSET_INFO, mbmaxlen);

SZ(madb_bool, my_bool);
SZ(madb_u64, my_ulonglong);
SAME(MADB_STMT_ATTR_CURSOR_TYPE, STMT_ATTR_CURSOR_TYPE);
SAME(MADB_STMT_ATTR_PREFETCH_ROWS, STMT_ATTR_PREFETCH_ROWS);
SAME(MADB_STMT_ATTR_PREBIND_PARAMS, STMT_ATTR_PREBIND_PARAMS);
SAME(MADB_STMT_ATTR_ARRAY_SIZE, STMT_ATTR_ARRAY_SIZE);
SAME(MADB_CURSOR_TYPE_READ_ONLY, CURSOR_TYPE_READ_ONLY);
SAME(MADB_BIND_DUMMY, MADB_BIND_DUMMY);
SAME(MADB_STMT_NO_DATA, MYSQL_NO_DATA);
SAME(MADB_STMT_DATA_TRUNCATED, MYSQL_DATA_TRUNCATED);
SZ(enum enum_stmt_attr_type, int);
SZ(enum mysql_option, int);
SZ(enum mariadb_value, int);
SZ(enum mariadb_field_attr_t, int);

// ---------------------------------------------------------------- 取值

#define SAME_T(x) SAME(MADB_TYPE_##x, MYSQL_TYPE_##x)
SAME_T(DECIMAL);
SAME_T(TINY);
SAME_T(SHORT);
SAME_T(LONG);
SAME_T(FLOAT);
SAME_T(DOUBLE);
SAME_T(NULL);
SAME_T(TIMESTAMP);
SAME_T(LONGLONG);
SAME_T(INT24);
SAME_T(DATE);
SAME_T(TIME);
SAME_T(DATETIME);
SAME_T(YEAR);
SAME_T(NEWDATE);
SAME_T(VARCHAR);
SAME_T(BIT);
SAME_T(VECTOR);
SAME_T(JSON);
SAME_T(NEWDECIMAL);
SAME_T(ENUM);
SAME_T(SET);
SAME_T(TINY_BLOB);
SAME_T(MEDIUM_BLOB);
SAME_T(LONG_BLOB);
SAME_T(BLOB);
SAME_T(VAR_STRING);
SAME_T(STRING);
SAME_T(GEOMETRY);

#define SAME_F(x) SAME(MADB_##x, x)
SAME_F(NOT_NULL_FLAG);
SAME_F(PRI_KEY_FLAG);
SAME_F(UNIQUE_KEY_FLAG);
SAME_F(MULTIPLE_KEY_FLAG);
SAME_F(BLOB_FLAG);
SAME_F(UNSIGNED_FLAG);
SAME_F(ZEROFILL_FLAG);
SAME_F(BINARY_FLAG);
SAME_F(ENUM_FLAG);
SAME_F(AUTO_INCREMENT_FLAG);
SAME_F(TIMESTAMP_FLAG);
SAME_F(SET_FLAG);
SAME_F(NO_DEFAULT_VALUE_FLAG);
SAME_F(ON_UPDATE_NOW_FLAG);
SAME_F(NUM_FLAG);
SAME_F(PART_KEY_FLAG);
SAME_F(UNIQUE_FLAG);
// 服务器状态位：官方名前缀不统一（SERVER_STATUS_* 与 SERVER_* 两套），手写头统一用 SERVER_
#define SAME_S(ours, theirs) SAME(MADB_SERVER_##ours, SERVER_STATUS_##theirs)
SAME_S(IN_TRANS, IN_TRANS);
SAME_S(AUTOCOMMIT, AUTOCOMMIT);
SAME_F(SERVER_MORE_RESULTS_EXIST);
SAME_S(CURSOR_EXISTS, CURSOR_EXISTS);
SAME_S(LAST_ROW_SENT, LAST_ROW_SENT);
SAME_F(SERVER_PS_OUT_PARAMS);
SAME_F(CLIENT_FOUND_ROWS);
SAME_F(CLIENT_CONNECT_WITH_DB);
SAME_F(CLIENT_COMPRESS);
SAME_F(CLIENT_LOCAL_FILES);
SAME_F(CLIENT_SSL);
SAME_F(CLIENT_MULTI_STATEMENTS);
SAME_F(CLIENT_MULTI_RESULTS);
SAME_F(CLIENT_SSL_VERIFY_SERVER_CERT);
SAME(MADB_MARIADB_CLIENT_STMT_BULK_OPERATIONS, MARIADB_CLIENT_STMT_BULK_OPERATIONS);
SAME(MADB_MARIADB_CLIENT_EXTENDED_METADATA, MARIADB_CLIENT_EXTENDED_METADATA);

#define SAME_O(x) SAME(MADB_OPT_##x, MYSQL_OPT_##x)
SAME_O(CONNECT_TIMEOUT);
SAME_O(COMPRESS);
SAME(MADB_INIT_COMMAND, MYSQL_INIT_COMMAND);
SAME(MADB_READ_DEFAULT_FILE, MYSQL_READ_DEFAULT_FILE);
SAME(MADB_READ_DEFAULT_GROUP, MYSQL_READ_DEFAULT_GROUP);
SAME(MADB_SET_CHARSET_NAME, MYSQL_SET_CHARSET_NAME);
SAME_O(LOCAL_INFILE);
SAME_O(PROTOCOL);
SAME_O(READ_TIMEOUT);
SAME_O(WRITE_TIMEOUT);
SAME_O(RECONNECT);
SAME_O(SSL_VERIFY_SERVER_CERT);
SAME(MADB_PLUGIN_DIR, MYSQL_PLUGIN_DIR);
SAME(MADB_DEFAULT_AUTH, MYSQL_DEFAULT_AUTH);
SAME_O(SSL_KEY);
SAME_O(SSL_CERT);
SAME_O(SSL_CA);
SAME_O(SSL_CAPATH);
SAME_O(SSL_CIPHER);
SAME_O(SSL_CRL);
SAME_O(SSL_CRLPATH);
SAME(MADB_SERVER_PUBLIC_KEY, MYSQL_SERVER_PUBLIC_KEY);
SAME_O(SSL_ENFORCE);
SAME_O(MAX_ALLOWED_PACKET);
SAME_O(TLS_VERSION);
SAME(MADB_OPT_TLS_PEER_FP, MARIADB_OPT_TLS_PEER_FP);
SAME(MADB_OPT_TLS_PEER_FP_LIST, MARIADB_OPT_TLS_PEER_FP_LIST);
SAME(MADB_OPT_CONNECTION_READ_ONLY, MARIADB_OPT_CONNECTION_READ_ONLY);
SAME(MADB_OPT_FOUND_ROWS, MARIADB_OPT_FOUND_ROWS);
SAME(MADB_OPT_MULTI_STATEMENTS, MARIADB_OPT_MULTI_STATEMENTS);

#define SAME_I(ours, theirs) SAME(MADB_INFO_##ours, MARIADB_CONNECTION_##theirs)
SAME_I(CONNECTION_ERROR_ID, ERROR_ID);
SAME_I(HOST, HOST);
SAME_I(PORT, PORT);
SAME_I(SCHEMA, SCHEMA);
SAME_I(SERVER_TYPE, SERVER_TYPE);
SAME_I(SERVER_VERSION, SERVER_VERSION);
SAME_I(SERVER_VERSION_ID, SERVER_VERSION_ID);
SAME_I(SSL_CIPHER, SSL_CIPHER);
SAME_I(TLS_VERSION, TLS_VERSION);
SAME_I(UNIX_SOCKET, UNIX_SOCKET);
SAME_I(USER, USER);
SAME(MADB_INFO_MAX_ALLOWED_PACKET, MARIADB_MAX_ALLOWED_PACKET);
SAME_I(SERVER_STATUS, SERVER_STATUS);
SAME_I(SERVER_CAPABILITIES, SERVER_CAPABILITIES);
SAME_I(EXTENDED_SERVER_CAPABILITIES, EXTENDED_SERVER_CAPABILITIES);
SAME_I(CLIENT_CAPABILITIES, CLIENT_CAPABILITIES);

#define SAME_CR(ours, theirs) SAME(MADB_CR_##ours, CR_##theirs)
SAME_CR(UNKNOWN_ERROR, UNKNOWN_ERROR);
SAME_CR(IPSOCK_ERROR, IPSOCK_ERROR);
SAME_CR(SERVER_GONE_ERROR, SERVER_GONE_ERROR);
SAME_CR(SERVER_HANDSHAKE_ERR, SERVER_HANDSHAKE_ERR);
SAME_CR(SERVER_LOST, SERVER_LOST);
SAME_CR(COMMANDS_OUT_OF_SYNC, COMMANDS_OUT_OF_SYNC);

int main(void) {
  printf("mariadb_abi_check: OK (Connector/C %s, client %s)\n", MARIADB_PACKAGE_VERSION,
         MARIADB_CLIENT_VERSION_STR);
  return 0;
}
