// mysqlclient_abi.h — MySQL C API（MariaDB Connector/C 3.4）的最小 ABI 声明
// ============================================================================
// 供外置 _mysqlclient.pil 用（MySQLdb/mysqlclient 2.3.2 的接口兼容实现）。
// 复用 ../mariadb/mariadb_abi.h 的结构体/枚举/常量布局（不修改它），并补 MySQLdb
// 用到而 _mariadb 未声明的符号与选项。与 mariadb 轮同法：构建期不需要 SDK，
// 运行期动态加载 libmariadb；布局校验见 tests/ext/mysqlclient_abi_check.c。
// ============================================================================
#pragma once

#include "ext/mariadb/mariadb_abi.h"

// ---- 选项：mariadb_abi.h 的 enum 跳过了 2，且 Connector/C 专属项按头文件值补 ----
enum {
    MCL_OPT_NAMED_PIPE = 2, // MYSQL_OPT_NAMED_PIPE
    MCL_OPT_NONBLOCK = 6000 // MYSQL_OPT_NONBLOCK（Phase 2 异步用）
};

// ---- MySQLdb `_mysql_Exception` 错误映射用到的码值（mysqld_error.h / errmsg.h） ----
enum {
    MCL_CR_UNKNOWN_ERROR = 2000,
    MCL_CR_CONNECTION_ERROR = 2002,
    MCL_CR_CONN_HOST_ERROR = 2003,
    MCL_CR_SERVER_GONE_ERROR = 2006,
    MCL_CR_SERVER_HANDSHAKE_ERR = 2012,
    MCL_CR_SERVER_LOST = 2013,
    MCL_CR_COMMANDS_OUT_OF_SYNC = 2014,

    MCL_ER_DB_CREATE_EXISTS = 1007,
    MCL_ER_BAD_NULL_ERROR = 1048,
    MCL_ER_DUP_ENTRY = 1062,
    MCL_ER_PARSE_ERROR = 1064,
    MCL_ER_WRONG_DB_NAME = 1102,
    MCL_ER_WRONG_TABLE_NAME = 1103,
    MCL_ER_FIELD_SPECIFIED_TWICE = 1110,
    MCL_ER_INVALID_GROUP_FUNC_USE = 1111,
    MCL_ER_UNSUPPORTED_EXTENSION = 1112,
    MCL_ER_TABLE_MUST_HAVE_COLUMNS = 1113,
    MCL_ER_NO_SUCH_TABLE = 1146,
    MCL_ER_SYNTAX_ERROR = 1149,
    MCL_ER_DUP_UNIQUE = 1169,
    MCL_ER_PRIMARY_CANT_HAVE_NULL = 1171,
    MCL_ER_CANT_DO_THIS_DURING_AN_TRANSACTION = 1179,
    MCL_ER_WARNING_NOT_COMPLETE_ROLLBACK = 1196,
    MCL_ER_CANNOT_ADD_FOREIGN = 1215,
    MCL_ER_NO_REFERENCED_ROW = 1216,
    MCL_ER_ROW_IS_REFERENCED = 1217,
    MCL_ER_NO_DEFAULT = 1230,
    MCL_ER_NOT_SUPPORTED_YET = 1235,
    MCL_ER_WARN_NULL_TO_NOTNULL = 1263,
    MCL_ER_WARN_DATA_OUT_OF_RANGE = 1264,
    MCL_WARN_DATA_TRUNCATED = 1265,
    MCL_ER_UNKNOWN_STORAGE_ENGINE = 1286,
    MCL_ER_FEATURE_DISABLED = 1289,
    MCL_ER_NO_DEFAULT_FOR_FIELD = 1364,
    MCL_ER_DATA_TOO_LONG = 1406,
    MCL_ER_DATETIME_FUNCTION_OVERFLOW = 1441,
    MCL_ER_ROW_IS_REFERENCED_2 = 1451,
    MCL_ER_NO_REFERENCED_ROW_2 = 1452
};

// ---------------------------------------------------------------- 函数表
// 运行期 GetProcAddress/dlsym 逐个解析。MADB_CALL 复用 mariadb_abi.h 的调用约定宏。
// 必需符号缺失 → available()==0；标 SYMOPT 的可缺省（缺失时降级对应功能）。
typedef struct MysqlApi {
    madb_mysql *(MADB_CALL *init)(madb_mysql *);
    madb_mysql *(MADB_CALL *real_connect)(madb_mysql *, const char *host, const char *user, const char *passwd,
                                          const char *db, unsigned int port, const char *unix_socket,
                                          unsigned long clientflag);
    void(MADB_CALL *close)(madb_mysql *);
    int (*optionsv)(madb_mysql *, int option, ...);
    int(MADB_CALL *real_query)(madb_mysql *, const char *, unsigned long);
    int(MADB_CALL *send_query)(madb_mysql *, const char *, unsigned long);
    madb_bool(MADB_CALL *read_query_result)(madb_mysql *);
    madb_res *(MADB_CALL *store_result)(madb_mysql *);
    madb_res *(MADB_CALL *use_result)(madb_mysql *);
    void(MADB_CALL *free_result)(madb_res *);
    madb_row(MADB_CALL *fetch_row)(madb_res *);
    unsigned long *(MADB_CALL *fetch_lengths)(madb_res *);
    unsigned int(MADB_CALL *num_fields)(madb_res *);
    madb_field *(MADB_CALL *fetch_fields)(madb_res *);
    madb_u64(MADB_CALL *num_rows)(madb_res *);
    void(MADB_CALL *data_seek)(madb_res *, madb_u64);
    unsigned int(MADB_CALL *field_count)(madb_mysql *);
    madb_bool(MADB_CALL *more_results)(madb_mysql *);
    int(MADB_CALL *next_result)(madb_mysql *);
    madb_u64(MADB_CALL *affected_rows)(madb_mysql *);
    madb_u64(MADB_CALL *insert_id)(madb_mysql *);
    unsigned int(MADB_CALL *warning_count)(madb_mysql *);
    unsigned int(MADB_CALL *errcode)(madb_mysql *);
    const char *(MADB_CALL *error)(madb_mysql *);
    const char *(MADB_CALL *sqlstate)(madb_mysql *);
    const char *(MADB_CALL *info)(madb_mysql *);
    unsigned long(MADB_CALL *thread_id)(madb_mysql *);
    madb_bool(MADB_CALL *autocommit)(madb_mysql *, madb_bool);
    madb_bool(MADB_CALL *commit)(madb_mysql *);
    madb_bool(MADB_CALL *rollback)(madb_mysql *);
    int(MADB_CALL *select_db)(madb_mysql *, const char *);
    int(MADB_CALL *ping)(madb_mysql *);
    int(MADB_CALL *reset_connection)(madb_mysql *);
    madb_bool(MADB_CALL *change_user)(madb_mysql *, const char *, const char *, const char *);
    int(MADB_CALL *kill)(madb_mysql *, unsigned long);
    int(MADB_CALL *dump_debug_info)(madb_mysql *);
    int(MADB_CALL *set_server_option)(madb_mysql *, int);
    int(MADB_CALL *refresh)(madb_mysql *, unsigned int);
    char *(MADB_CALL *stat)(madb_mysql *);
    unsigned long(MADB_CALL *escape_string)(char *, const char *, unsigned long);
    unsigned long(MADB_CALL *real_escape_string)(madb_mysql *, char *, const char *, unsigned long);
    int(MADB_CALL *set_character_set)(madb_mysql *, const char *);
    const char *(MADB_CALL *character_set_name)(madb_mysql *);
    void(MADB_CALL *get_character_set_info)(madb_mysql *, madb_charset_info *);
    const char *(MADB_CALL *get_client_info)(void);
    unsigned long(MADB_CALL *get_client_version)(void);
    char *(MADB_CALL *get_server_info)(madb_mysql *);
    unsigned long(MADB_CALL *get_server_version)(madb_mysql *);
    char *(MADB_CALL *get_host_info)(madb_mysql *);
    unsigned int(MADB_CALL *get_proto_info)(madb_mysql *);
    madb_bool(MADB_CALL *get_info)(madb_mysql *, int value, void *arg);
    int(MADB_CALL *get_option)(madb_mysql *, int option, void *arg);
    madb_socket(MADB_CALL *get_socket)(madb_mysql *);
    void(MADB_CALL *debug)(const char *);
    int(MADB_CALL *server_init)(int argc, char **argv, char **groups);
    void(MADB_CALL *server_end)(void);

    // ---- 可缺省 ----
    madb_bool(MADB_CALL *reconnect)(madb_mysql *); // mariadb_reconnect
} MysqlApi;
