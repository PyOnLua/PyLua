// mariadb_internal.h — _mariadb.pil 内部共用声明（仅 src/ext/mariadb/*.c 包含）
// ============================================================================
// 分工见 mariadb_core.cpp 文件头与 docs/MariaDB驱动设计.md。对象一律"句柄 + 原语"：
// self 禁持 pyl_value（无 mark 钩子），free 钩子只释放 C 资源、不触碰 VM。
// ============================================================================
#pragma once

#include "host/pylua_ext.h"
#include "mariadb_abi.h"

#include <memory>
#include <new>

#include "host/pylua_ext.hpp"

// DB-API 异常类的定义处（stdlib/db/dbapi/__init__.pyl）；抛错一律按 模块.类名 查找
#define MADB_EXC_MODULE "db.dbapi"

// ---- 库句柄（mariadb_core.cpp）----
extern MariadbApi g_ma;
extern int g_ma_ok;        // 1 = 库已加载且全部必需符号就绪
extern char g_ma_err[256]; // 加载失败原因

// Connector/C 句柄属主（《编码规范》§1：所有权不用裸指针表达）：释放走动态符号表 g_ma，
// 属主只会在库加载成功之后建立。🔴 reset() 即关闭句柄——库对关闭顺序有约束的路径（先释放待决
// 结果、连接关闭前先关语句）一律走各自的 stmt_close_lib / madb_res_release / madb_conn_close。
struct MadbMysqlDel {
    void operator()(madb_mysql *p) const noexcept { g_ma.close(p); }
};
struct MadbResDel {
    void operator()(madb_res *p) const noexcept { g_ma.free_result(p); }
};
struct MadbStmtDel {
    void operator()(madb_stmt *p) const noexcept { g_ma.stmt_close(p); }
};
using MadbMysqlPtr = std::unique_ptr<madb_mysql, MadbMysqlDel>;
using MadbResPtr = std::unique_ptr<madb_res, MadbResDel>;
using MadbStmtPtr = std::unique_ptr<madb_stmt, MadbStmtDel>;

int madb_api_init(void);
const char *madb_lib_dir(void); // Windows：DLL 所在目录（plugin_dir 默认值用）；否则 NULL

// ---- per-VM 状态 / 脚本类型构造类 ----
// 脚本前端把 date/datetime/timedelta/Decimal 挂到本模块属性上（set_types），
// 原生层取值时经 pcall 构造。存活契约同 ctypes：import .pil 必注册 sys.modules，
// 模块值恒有根。
pyl_value madb_module(const pyl_ApiV1 *api, pyl_vm *vm);
pyl_value madb_type_cls(const pyl_ApiV1 *api, pyl_vm *vm, const char *attr); // 缺失 → PYL_NONE

// ---- 抛错（均不返回）----
void madb_raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...);
void madb_raise_db(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...);
// 按 errno 选异常类；实例带 errno/sqlstate/msg 与 (errno, msg) 形态的 args
void madb_raise_errno(const pyl_ApiV1 *api, pyl_vm *vm, unsigned int e, const char *ss, const char *msg);
// stmt 与 mysql 二选一：取各自最近的 errno/error/sqlstate 抛出
void madb_raise_err(const pyl_ApiV1 *api, pyl_vm *vm, const madb_mysql *mysql, const madb_stmt *stmt);

// 在 pcall_native 落点内跑 fn：fn 内任何异常（OOM、脚本异常）都回到这里，登记 pending 后返回。
// 建插件对象统一用 pylua::new_object_protected；失败出口的资源回收靠调用方的属主，不再有
// on_fail / cleanup 回调链。
void madb_guard(const pyl_ApiV1 *api, pyl_vm *vm, pyl_pcall_native_fn fn, void *ud);

// ---- 实参辅助 ----
// 取 str 实参的副本（属主持有）。str_data 指针仅到下次 api 调用有效，凡跨 api 调用
// 使用都要先拷贝。实参不是 str → 抛 TypeError（返回空属主）。*len_out（可空）收原始长度（含嵌入 NUL）。
pylua::MallocPtr<char[]> madb_arg_strdup_len(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname,
                                             size_t *len_out);
pylua::MallocPtr<char[]> madb_arg_strdup(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname);

// ---------------------------------------------------------------- 对象
typedef struct MadbConn {
    MadbMysqlPtr db;        // 连接句柄（属主；close 后为空）
    int refs;
    int closed;
    int in_fetch;          // 行构造中（脚本构造器 Decimal/日期可重入）：禁止释放行缓冲/关闭连接
    int active;            // 进行中的原生操作数：期间禁止 close/reset/reconnect 等破坏性命令
    struct MadbRes *res;   // 存活的结果对象链（侵入式双向，便于 O(1) 摘除）；借用，不拥有
    struct MadbStmt *stmt; // 存活的语句对象链；借用，不拥有
} MadbConn;

void madb_conn_unref(MadbConn *c);

// 连接对象的唯一属主：引用归零即关闭并释放（GC free 钩子 conn_free 走同一入口）
struct MadbConnDel {
    void operator()(MadbConn *c) const noexcept { madb_conn_unref(c); }
};
using MadbConnOwner = std::unique_ptr<MadbConn, MadbConnDel>;

// 字段元数据的自有副本：mysql_fetch_fields / mariadb_stmt_fetch_fields 指向库内部
// 内存，free_result / 再次 execute 后失效，所以取到即拷。
typedef struct MadbField {
    char *name, *org_name, *table, *org_table, *db, *catalog, *def;
    unsigned long length, max_length;
    unsigned int flags, decimals, charsetnr;
    int type;
} MadbField;

void madb_fields_free(MadbField *f); // 前置声明：字段块属主的删除器要用

// 字段块属主：madb_fields_copy 一次分配的紧凑块（数组 + 字符串区），释放只 free 整块
struct MadbFieldsDel {
    void operator()(MadbField *p) const noexcept { madb_fields_free(p); }
};
using MadbFieldsPtr = std::unique_ptr<MadbField[], MadbFieldsDel>;

// 文本协议结果（mysql_store_result / mysql_use_result）
typedef struct MadbRes {
    MadbConn *conn; // 借用：引用计数在 conn->refs（析构时归还）
    MadbResPtr res; // 空 = 当前没有待取的行（非结果集语句、已读完或已失效）
    MadbFieldsPtr fields;
    unsigned int nfields;
    // 语句执行后的状态快照（连接上的值只到下一条语句前有效）
    madb_u64 affected, insert_id;
    unsigned int warnings, server_status;
    pylua::MallocPtr<char[]> info;
    int unbuffered, eof;
    uint64_t gen; // 结果集身份代际：fetch 循环跨 gc_poll 校验，防重入换结果/清空混读
    struct MadbRes *next, *prev; // 连接的结果对象链；借用
    int linked;                  // 已挂进连接链表（析构时需摘链）

    // 整体回退：释放底层结果 → 摘链 → 归还连接引用（缓冲随成员属主释放）。定义在 mariadb_result.cpp
    ~MadbRes();
} MadbRes;

// 二进制协议预编译语句
typedef struct MadbStmt {
    MadbConn *conn;   // 借用：引用计数在 conn->refs（析构时归还）
    MadbStmtPtr stmt; // 空 = 已关闭或已失效；关闭必须走 stmt_close_lib（先释放待决结果，只关一次）
    int dead;         // 连接 close/reconnect/reset 之后：不再可用
    uint64_t gen;     // 语句身份代际：fetch 循环跨 gc_poll 校验，防重入换语句/结果混读
    int busy;         // execute/fetch 原生窗口重入计数（close/next_result/再 execute 拒绝）
    int executed, has_result, stored, eof, cursor;
    MadbFieldsPtr fields;
    unsigned int nfields;
    // 结果哑绑定：只记 null/长度；取值逐列走 stmt_fetch_column（按真实长度给缓冲）。
    // 每次 execute / next_result 后列数可能变，按 nfields 重建、nbind 记容量
    pylua::MallocPtr<madb_bind[]> rbind;
    pylua::MallocPtr<unsigned long[]> rlen;
    pylua::MallocPtr<madb_bool[]> rnull;
    unsigned int nbind;
    // 参数绑定（库在 bind_param 时拷贝 MYSQL_BIND 数组，缓冲须活到 execute 之后）。
    // 字符串/二进制参数的缓冲按需增长，pcap 记各自容量。
    // 🔴不得用 union：int/float/time 与 char* 复用同一 8 字节会把指针写成标量位型，
    // 释放/realloc 时对任意地址操作（任意 free/写）。字符串缓冲与标量槽必须分开。
    unsigned int nparams;
    pylua::MallocPtr<madb_bind[]> pbind;
    struct MadbPVal {
        int64_t i;
        double d;
        madb_time t;
        pylua::MallocPtr<char[]> s; // 字符串/二进制参数缓冲（按需增长，容量见 pcap）
    };
    std::unique_ptr<MadbPVal[]> pval; // new[] 建：元素带属主，释放时须跑元素析构（不能用 MallocPtr）
    pylua::MallocPtr<unsigned long[]> pcap;
    pylua::MallocPtr<unsigned char> cbuf; // 取值复用缓冲
    unsigned long ccap;
    madb_u64 affected, insert_id;
    unsigned int warnings, server_status;
    struct MadbStmt *next, *prev; // 连接的语句对象链；借用
    int linked;                   // 已挂进连接链表（析构时需摘链）

    // 整体回退：关底层语句 → 摘链 → 归还连接引用（缓冲随成员属主释放）。定义在 mariadb_stmt.cpp
    ~MadbStmt();
} MadbStmt;

// ---- 连接生命周期（mariadb_core.cpp）----
// db 的所有权随参数移交；建对象失败时句柄随形参析构关闭
MadbConnOwner madb_conn_new(MadbMysqlPtr db);
void madb_conn_ref(MadbConn *c);
void madb_conn_unref(MadbConn *c);
// 连接已关（或曾被显式 close）→ 抛 ProgrammingError
void madb_check_conn(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c);
// 关 MYSQL：先把全部结果/语句标为失效并释放底层句柄（mysql_close 会让语句悬垂）
void madb_conn_close(MadbConn *c);
// 同连接发新命令前清掉待决结果：库要求别的结果集必须先读尽/释放
void madb_conn_clear_pending(MadbConn *c);
// 释放文本结果的底层句柄（非缓冲的先读尽）；调用后 r->res == NULL
void madb_res_release(MadbRes *r);
// 丢弃连接上后续的结果集（多语句/存储过程），让连接回到可发命令状态
void madb_conn_drain_more(MadbConn *c);
void madb_link_res(MadbConn *c, MadbRes *r);
void madb_unlink_res(MadbRes *r);
void madb_link_stmt(MadbConn *c, MadbStmt *s);
void madb_unlink_stmt(MadbStmt *s);

// ---- 共用转换（mariadb_conv.cpp）----
MadbField *madb_fields_copy(const madb_field *src, unsigned int n);
void madb_fields_free(MadbField *f);
// 取值构造：文本与二进制协议共用，按列类型分派
pyl_value madb_value_int(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, uint64_t v);
// 文本协议的一格（服务器给字符串，带字节长度；NUL 结尾不保证）
pyl_value madb_value_text(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, const char *data, unsigned long len);
// 二进制协议的日期时间格（MYSQL_TIME；TIME 的 hour 已含天数×24）
pyl_value madb_value_time(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, const madb_time *tm);
// 经 pcall 构造脚本值；类缺失或构造抛错 → PYL_UNDEF（调用方决定回落值）
pyl_value madb_call_ctor(const pyl_ApiV1 *api, pyl_vm *vm, const char *attr, const pyl_value *args, int n);
// Decimal(文本)：两条协议的 DECIMAL 列都用它
pyl_value madb_value_decimal(const pyl_ApiV1 *api, pyl_vm *vm, const char *s, unsigned long len);
// 行形状
enum { MADB_ROW_TUPLE = 0, MADB_ROW_DICT = 1, MADB_ROW_NAMED = 2 };
// 实参 i 是行形状（MADB_ROW_*）；缺省或非整数 → 元组
int madb_rowtype_arg(const pyl_ApiV1 *api, pyl_vm *vm, int nargs, int i);
// 由 C 数组的列值组行。items 内各值须已挂根（由调用方释放）；named_cls 仅命名元组形状用。
// 不抛错：命名元组构造失败时返回 PYL_UNDEF、*perr 为异常对象，由调用方释放根后再抛
pyl_value madb_assemble_row(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n,
                            const pyl_value *items, int rowtype, pyl_value named_cls, pyl_value *perr);
// 逐列取值并组行：fn 取第 i 列的值，NULL 列由 fn 返回 None
typedef pyl_value (*madb_col_fn)(const pyl_ApiV1 *, pyl_vm *, const MadbField *, unsigned int i, void *ud);
pyl_value madb_build_row(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n, madb_col_fn fn,
                         void *ud, int rowtype, pyl_value named_cls, pyl_value *perr);
// 连接字符集的最大字节长（description 的显示宽度折算用；缺省 utf8mb4 → 4）
unsigned int madb_mbmaxlen(MadbConn *c);
// 取 description（11 元组的元组；mbmaxlen 见上）/ metadata（"键 → 各列取值元组"的字典）；
// 无结果集 → None
pyl_value madb_description(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n,
                           unsigned int mbmaxlen);
pyl_value madb_metadata(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n);

// ---- 结果 / 语句 / 连接对象 ----
// 执行文本协议查询并建结果对象（同时抓状态快照）
pyl_value madb_res_new(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c, const char *sql, unsigned long len, int buffered);
extern const pyl_obj_hooks MADB_RES_HOOKS;

// 预编译 SQL 并建语句对象
pyl_value madb_stmt_new(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c, const char *sql, unsigned long len, int cursor);
// 让语句对象失效（不触碰库句柄；调用方负责释放底层资源）
void madb_stmt_invalidate(MadbStmt *s);
extern const pyl_obj_hooks MADB_STMT_HOOKS;

extern const pyl_obj_hooks MADB_CONN_HOOKS;

// 原生操作窗口守卫：只防同一对象的重入，不是线程锁；脚本可重入期间由调用方
// 在每个重入点后重新校验 stmt/dead/db，不得继续使用旧句柄。
struct MadbActiveGuard {
    MadbConn &c;
    explicit MadbActiveGuard(MadbConn &conn) : c(conn) { c.active++; }
    ~MadbActiveGuard() {
        if (c.active)
            c.active--;
    }
    MadbActiveGuard(const MadbActiveGuard &) = delete;
    MadbActiveGuard &operator=(const MadbActiveGuard &) = delete;
};
struct MadbStmtBusyGuard {
    MadbStmt &s;
    explicit MadbStmtBusyGuard(MadbStmt &st) : s(st) { s.busy++; }
    ~MadbStmtBusyGuard() {
        if (s.busy)
            s.busy--;
    }
    MadbStmtBusyGuard(const MadbStmtBusyGuard &) = delete;
    MadbStmtBusyGuard &operator=(const MadbStmtBusyGuard &) = delete;
};
