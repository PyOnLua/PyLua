// mariadb_abi.h — MariaDB Connector/C 3.4 的最小 ABI 声明（外置 _mariadb.pil 用）
// ============================================================================
// 不包含 mysql.h：按 Connector/C 3.4.11 公共头（include/mysql.h、mariadb_com.h、
// mariadb_stmt.h）的布局手写用到的类型、常量与函数原型——与 sqlite_core.cpp
// "不含 sqlite3.h" 同法，构建期不需要 Connector/C SDK。
//
// 布局核对：tests/ext/mariadb_abi_check.c 同时包含本文件与官方 mysql.h，对
// MYSQL_BIND / MYSQL_FIELD / MYSQL_TIME 的 sizeof、offsetof 与关键枚举做静态断言；
// 更换 Connector/C 大版本后须重跑（见 docs/MariaDB驱动设计.md）。
// ============================================================================
#pragma once
#include <stddef.h>

#ifdef _WIN32
#define MADB_CALL __stdcall /* Win32 上调用约定有区别；x64/POSIX 上为空 */
#else
#define MADB_CALL
#endif

typedef char madb_bool;              /* my_bool */
typedef unsigned long long madb_u64; /* my_ulonglong */
typedef char **madb_row;             /* MYSQL_ROW：以 NULL 结尾的字符串数组（元素可为 NULL） */
/* my_socket（mysql.h 按平台定义为宏）：Win64 为 unsigned long long，POSIX 为 int */
#ifdef _WIN32
typedef madb_u64 madb_socket;
#else
typedef int madb_socket;
#endif

typedef struct st_mysql madb_mysql;     /* MYSQL（不透明） */
typedef struct st_mysql_res madb_res;   /* MYSQL_RES（不透明） */
typedef struct st_mysql_stmt madb_stmt; /* MYSQL_STMT（不透明） */

// 结构体标签用自己的（madb_*）：同标签无法与官方头同处一个编译单元，而校验程序
// （tests/ext/mariadb_abi_check.c）需要把两边的布局放在一处比对。
// MADB_ABI_CHECK_ALIAS：仅原型校验（mariadb_abi_proto.c）用——调用方先包含官方 mysql.h，
// 本头改为直接别名官方类型，函数表里的原型于是与官方函数类型逐字可比。正常构建不定义。
#ifdef MADB_ABI_CHECK_ALIAS
typedef MYSQL_FIELD madb_field;
typedef MYSQL_BIND madb_bind;
typedef MYSQL_TIME madb_time;
typedef MARIADB_CONST_STRING madb_cstr;
typedef MY_CHARSET_INFO madb_charset_info;
#else
typedef struct madb_field { /* MYSQL_FIELD（include/mysql.h） */
    char *name;
    char *org_name;
    char *table;
    char *org_table;
    char *db;
    char *catalog;
    char *def;
    unsigned long length; /* 列宽（字节） */
    unsigned long max_length;
    unsigned int name_length;
    unsigned int org_name_length;
    unsigned int table_length;
    unsigned int org_table_length;
    unsigned int db_length;
    unsigned int catalog_length;
    unsigned int def_length;
    unsigned int flags;
    unsigned int decimals;
    unsigned int charsetnr; /* 63 = binary */
    int type;               /* enum enum_field_types */
    void *extension;
} madb_field;

typedef struct madb_bind { /* MYSQL_BIND（include/mariadb_stmt.h） */
    unsigned long *length;
    madb_bool *is_null;
    void *buffer;
    madb_bool *error;
    union {
        unsigned char *row_ptr;
        char *indicator;
    } u;
    void (*store_param_func)(void *net, struct madb_bind *param);
    void (*fetch_result)(struct madb_bind *, madb_field *, unsigned char **row);
    void (*skip_result)(struct madb_bind *, madb_field *, unsigned char **row);
    unsigned long buffer_length;
    unsigned long offset;
    unsigned long length_value;
    unsigned int flags;
    unsigned int pack_length;
    int buffer_type; /* enum enum_field_types */
    madb_bool error_value;
    madb_bool is_unsigned;
    madb_bool long_data_used;
    madb_bool is_null_value;
    void *extension;
} madb_bind;

typedef struct madb_time { /* MYSQL_TIME（日期/时间参数与结果缓冲） */
    unsigned int year, month, day, hour, minute, second;
    unsigned long second_part;
    madb_bool neg;
    int time_type; /* 0=DATE 1=DATETIME 2=TIME */
} madb_time;

typedef struct madb_cstr { /* MARIADB_CONST_STRING */
    const char *str;
    size_t length;
} madb_cstr;

typedef struct madb_charset_info { /* MY_CHARSET_INFO（mysql_get_character_set_info） */
    unsigned int number;
    unsigned int state;
    const char *csname;
    const char *name; /* 排序规则名 */
    const char *comment;
    const char *dir;
    unsigned int mbminlen;
    unsigned int mbmaxlen;
} madb_charset_info;
#endif // MADB_ABI_CHECK_ALIAS

// ---- enum enum_field_types ----
enum {
    MADB_TYPE_DECIMAL = 0,
    MADB_TYPE_TINY = 1,
    MADB_TYPE_SHORT = 2,
    MADB_TYPE_LONG = 3,
    MADB_TYPE_FLOAT = 4,
    MADB_TYPE_DOUBLE = 5,
    MADB_TYPE_NULL = 6,
    MADB_TYPE_TIMESTAMP = 7,
    MADB_TYPE_LONGLONG = 8,
    MADB_TYPE_INT24 = 9,
    MADB_TYPE_DATE = 10,
    MADB_TYPE_TIME = 11,
    MADB_TYPE_DATETIME = 12,
    MADB_TYPE_YEAR = 13,
    MADB_TYPE_NEWDATE = 14,
    MADB_TYPE_VARCHAR = 15,
    MADB_TYPE_BIT = 16,
    MADB_TYPE_VECTOR = 242,
    MADB_TYPE_JSON = 245,
    MADB_TYPE_NEWDECIMAL = 246,
    MADB_TYPE_ENUM = 247,
    MADB_TYPE_SET = 248,
    MADB_TYPE_TINY_BLOB = 249,
    MADB_TYPE_MEDIUM_BLOB = 250,
    MADB_TYPE_LONG_BLOB = 251,
    MADB_TYPE_BLOB = 252,
    MADB_TYPE_VAR_STRING = 253,
    MADB_TYPE_STRING = 254,
    MADB_TYPE_GEOMETRY = 255
};

#define MADB_BINARY_CHARSETNR 63 /* 二进制字符集编号：取值按原始字节返回 */

// ---- 字段标志（mariadb_com.h；库 7 个之外的是 Connector/Python description 第 8 项）----
#define MADB_NOT_NULL_FLAG 1
#define MADB_PRI_KEY_FLAG 2
#define MADB_UNIQUE_KEY_FLAG 4
#define MADB_MULTIPLE_KEY_FLAG 8
#define MADB_BLOB_FLAG 16
#define MADB_UNSIGNED_FLAG 32
#define MADB_ZEROFILL_FLAG 64
#define MADB_BINARY_FLAG 128
#define MADB_ENUM_FLAG 256
#define MADB_AUTO_INCREMENT_FLAG 512
#define MADB_TIMESTAMP_FLAG 1024
#define MADB_SET_FLAG 2048
#define MADB_NO_DEFAULT_VALUE_FLAG 4096
#define MADB_ON_UPDATE_NOW_FLAG 8192
#define MADB_NUM_FLAG 32768
#define MADB_PART_KEY_FLAG 16384
#define MADB_UNIQUE_FLAG 65536

// ---- 服务器状态位（mariadb_com.h）----
#define MADB_SERVER_IN_TRANS 1
#define MADB_SERVER_AUTOCOMMIT 2
#define MADB_SERVER_MORE_RESULTS_EXIST 8
#define MADB_SERVER_CURSOR_EXISTS 64
#define MADB_SERVER_LAST_ROW_SENT 128
#define MADB_SERVER_PS_OUT_PARAMS 4096

// ---- 能力位（mariadb_com.h）----
#define MADB_CLIENT_FOUND_ROWS 2
#define MADB_CLIENT_CONNECT_WITH_DB 8
#define MADB_CLIENT_COMPRESS 32
#define MADB_CLIENT_LOCAL_FILES 128
#define MADB_CLIENT_SSL 2048
#define MADB_CLIENT_MULTI_STATEMENTS (1UL << 16)
#define MADB_CLIENT_MULTI_RESULTS (1UL << 17)
#define MADB_CLIENT_SSL_VERIFY_SERVER_CERT (1UL << 30)
#define MADB_MARIADB_CLIENT_STMT_BULK_OPERATIONS (1ULL << 34)
#define MADB_MARIADB_CLIENT_EXTENDED_METADATA (1ULL << 35)

// ---- 预编译语句（mariadb_stmt.h）----
#define MADB_STMT_NO_DATA 100
#define MADB_STMT_DATA_TRUNCATED 101
#define MADB_STMT_ATTR_UPDATE_MAX_LENGTH 0
#define MADB_STMT_ATTR_CURSOR_TYPE 1
#define MADB_STMT_ATTR_PREFETCH_ROWS 2
#define MADB_STMT_ATTR_PREBIND_PARAMS 200
#define MADB_STMT_ATTR_ARRAY_SIZE 201
#define MADB_CURSOR_TYPE_READ_ONLY 1
#define MADB_BIND_DUMMY 1 /* MYSQL_BIND.flags：取行时只记 null 位与长度，不往缓冲拷贝 */

// ---- enum mysql_option（include/mysql.h，0 起顺序编号；7000 起为 Connector/C 专属）----
enum {
    MADB_OPT_CONNECT_TIMEOUT = 0,
    MADB_OPT_COMPRESS = 1,
    MADB_INIT_COMMAND = 3,
    MADB_READ_DEFAULT_FILE = 4,
    MADB_READ_DEFAULT_GROUP = 5,
    MADB_SET_CHARSET_NAME = 7,
    MADB_OPT_LOCAL_INFILE = 8,
    MADB_OPT_PROTOCOL = 9,
    MADB_OPT_READ_TIMEOUT = 11,
    MADB_OPT_WRITE_TIMEOUT = 12,
    MADB_OPT_RECONNECT = 20,
    MADB_OPT_SSL_VERIFY_SERVER_CERT = 21,
    MADB_PLUGIN_DIR = 22,
    MADB_DEFAULT_AUTH = 23,
    MADB_OPT_SSL_KEY = 25,
    MADB_OPT_SSL_CERT = 26,
    MADB_OPT_SSL_CA = 27,
    MADB_OPT_SSL_CAPATH = 28,
    MADB_OPT_SSL_CIPHER = 29,
    MADB_OPT_SSL_CRL = 30,
    MADB_OPT_SSL_CRLPATH = 31,
    MADB_SERVER_PUBLIC_KEY = 35,
    MADB_OPT_SSL_ENFORCE = 38,
    MADB_OPT_MAX_ALLOWED_PACKET = 39,
    MADB_OPT_TLS_VERSION = 41,
    MADB_OPT_TLS_PEER_FP = 7006,
    MADB_OPT_TLS_PEER_FP_LIST = 7007,
    MADB_OPT_CONNECTION_READ_ONLY = 7008,
    MADB_OPT_FOUND_ROWS = 7019, /* 以下三项为 Connector/C 专属（同时置 client_flag）*/
    MADB_OPT_MULTI_STATEMENTS = 7021,
    MADB_OPT_INTERACTIVE = 7022
};

// ---- enum mariadb_value（mariadb_get_info）----
enum {
    MADB_INFO_CONNECTION_ERROR_ID = 9,
    MADB_INFO_HOST = 10,
    MADB_INFO_PORT = 12,
    MADB_INFO_SCHEMA = 15,
    MADB_INFO_SERVER_TYPE = 16,
    MADB_INFO_SERVER_VERSION = 17,
    MADB_INFO_SERVER_VERSION_ID = 18,
    MADB_INFO_SSL_CIPHER = 21,
    MADB_INFO_TLS_VERSION = 23,
    MADB_INFO_UNIX_SOCKET = 26,
    MADB_INFO_USER = 27,
    MADB_INFO_MAX_ALLOWED_PACKET = 28,
    MADB_INFO_SERVER_STATUS = 30,
    MADB_INFO_SERVER_CAPABILITIES = 31,
    MADB_INFO_EXTENDED_SERVER_CAPABILITIES = 32,
    MADB_INFO_CLIENT_CAPABILITIES = 33
};

// ---- 客户端错误码（errmsg.h；仅异常映射用到）----
#define MADB_CR_UNKNOWN_ERROR 2000
#define MADB_CR_IPSOCK_ERROR 2004
#define MADB_CR_SERVER_GONE_ERROR 2006
#define MADB_CR_SERVER_HANDSHAKE_ERR 2012
#define MADB_CR_SERVER_LOST 2013
#define MADB_CR_COMMANDS_OUT_OF_SYNC 2014

// ---------------------------------------------------------------- 函数表
// 运行期用 GetProcAddress/dlsym 逐个解析（见 mariadb_core.cpp 的 api_init）。
// 每个原型的调用约定与参数类型照抄官方头；optionsv 为变参。
typedef struct MariadbApi {
    madb_mysql *(MADB_CALL *init)(madb_mysql *);
    madb_mysql *(MADB_CALL *real_connect)(madb_mysql *, const char *host, const char *user, const char *passwd,
                                          const char *db, unsigned int port, const char *unix_socket,
                                          unsigned long clientflag);
    void(MADB_CALL *close)(madb_mysql *);
    int (*optionsv)(madb_mysql *, int option, ...);
    int(MADB_CALL *real_query)(madb_mysql *, const char *, unsigned long);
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
    madb_bool(MADB_CALL *more_results)(madb_mysql *); /* 官方返回 my_bool：不可按 int 读 */
    int(MADB_CALL *next_result)(madb_mysql *);
    madb_u64(MADB_CALL *affected_rows)(madb_mysql *);
    madb_u64(MADB_CALL *insert_id)(madb_mysql *);
    unsigned int(MADB_CALL *warning_count)(madb_mysql *);
    unsigned int(MADB_CALL *errcode)(madb_mysql *); /* mysql_errno（errno 是 C 库宏，故改名）*/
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
    madb_bool(MADB_CALL *reconnect)(madb_mysql *);
    int(MADB_CALL *kill)(madb_mysql *, unsigned long);
    int(MADB_CALL *dump_debug_info)(madb_mysql *);
    unsigned long(MADB_CALL *real_escape_string)(madb_mysql *, char *, const char *, unsigned long);
    int(MADB_CALL *set_character_set)(madb_mysql *, const char *);
    const char *(MADB_CALL *character_set_name)(madb_mysql *);
    void(MADB_CALL *get_character_set_info)(madb_mysql *, madb_charset_info *);
    const char *(MADB_CALL *get_client_info)(void);
    char *(MADB_CALL *get_server_info)(madb_mysql *);
    unsigned long(MADB_CALL *get_server_version)(madb_mysql *);
    const char *(MADB_CALL *get_server_name)(madb_mysql *);
    madb_bool(MADB_CALL *mariadb_connection)(madb_mysql *);
    const char *(MADB_CALL *get_ssl_cipher)(madb_mysql *);
    madb_bool(MADB_CALL *get_info)(madb_mysql *, int value, void *arg);
    int(MADB_CALL *get_option)(madb_mysql *, int option, void *arg);
    madb_socket(MADB_CALL *get_socket)(madb_mysql *);
    /* 预编译语句 */
    madb_stmt *(MADB_CALL *stmt_init)(madb_mysql *);
    int(MADB_CALL *stmt_prepare)(madb_stmt *, const char *, unsigned long);
    int(MADB_CALL *stmt_execute)(madb_stmt *);
    int(MADB_CALL *stmt_fetch)(madb_stmt *);
    int(MADB_CALL *stmt_fetch_column)(madb_stmt *, madb_bind *, unsigned int, unsigned long);
    int(MADB_CALL *stmt_store_result)(madb_stmt *);
    unsigned long(MADB_CALL *stmt_param_count)(madb_stmt *);
    madb_bool(MADB_CALL *stmt_attr_set)(madb_stmt *, int attr, const void *);
    madb_bool(MADB_CALL *stmt_bind_param)(madb_stmt *, madb_bind *);
    madb_bool(MADB_CALL *stmt_bind_result)(madb_stmt *, madb_bind *);
    madb_bool(MADB_CALL *stmt_close)(madb_stmt *);
    madb_bool(MADB_CALL *stmt_reset)(madb_stmt *);
    madb_bool(MADB_CALL *stmt_free_result)(madb_stmt *);
    madb_bool(MADB_CALL *stmt_send_long_data)(madb_stmt *, unsigned int, const char *, unsigned long);
    unsigned int(MADB_CALL *stmt_errno)(madb_stmt *);
    const char *(MADB_CALL *stmt_error)(madb_stmt *);
    const char *(MADB_CALL *stmt_sqlstate)(madb_stmt *);
    void(MADB_CALL *stmt_data_seek)(madb_stmt *, madb_u64);
    madb_u64(MADB_CALL *stmt_num_rows)(madb_stmt *);
    madb_u64(MADB_CALL *stmt_affected_rows)(madb_stmt *);
    madb_u64(MADB_CALL *stmt_insert_id)(madb_stmt *);
    unsigned int(MADB_CALL *stmt_field_count)(madb_stmt *);
    int(MADB_CALL *stmt_next_result)(madb_stmt *);
    madb_bool(MADB_CALL *stmt_more_results)(madb_stmt *);
    madb_field *(MADB_CALL *stmt_fetch_fields)(madb_stmt *);
    // 以下为可缺省符号：缺失只降级对应功能（扩展元数据），不影响加载
    int(MADB_CALL *field_attr)(madb_cstr *, const madb_field *, int type); /* mariadb_field_attr */
} MariadbApi;
