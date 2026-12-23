// mysqlclient_internal.h — _mysqlclient.pil 内部共用声明（仅 src/ext/mysqlclient/*.cpp 包含）
// ============================================================================
// 设计见 docs/mysqlclient迁移评估.md。对象一律“句柄 + 原语”：self 不持 pyl_value
// （无 mark 钩子），free 钩子只释放 C 资源、不触碰 VM。
// 指针纪律（§5.1.1）：所有权一律 RAII 属主（unique_ptr / std::string / std::vector）；
// 裸指针只作注明所有者的非拥有借用。
// ============================================================================
#pragma once

#include "host/pylua_ext.h"
#include "mysqlclient_abi.h"

#include <memory>
#include <new>
#include <string>
#include <vector>

#include "host/pylua_ext.hpp"

// 异常类的定义处（stdlib/db/drivers/mysqlclient/_exceptions.pyl）。按驱动包模块名查找，
// 无论用户 import MySQLdb 还是 db.drivers.mysqlclient 都已在 sys.modules 中。
#define MCL_EXC_MODULE "db.drivers.mysqlclient._exceptions"

// ---- 库句柄（mysqlclient_core.cpp）----
extern MysqlApi g_mcl;
extern int g_mcl_ok;        // 1 = 库已加载且全部必需符号就绪
extern char g_mcl_err[256]; // 加载失败原因

int mcl_api_init(void);
const char *mcl_lib_dir(void); // Windows：DLL 所在目录（plugin_dir 默认值用）；否则 NULL

// ---- 错误收口（登记 pending 后抛 ExtFail，由各入口统一捕获返回 PYL_UNDEF） ----
struct ExtFail {};

void mcl_raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...);
void mcl_raise_db(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...);
// 按 errno 选异常类；实例 args = (int errno, str msg)（MySQLdb 上游形状）
void mcl_raise_errno(const pyl_ApiV1 *api, pyl_vm *vm, unsigned int e, const char *msg);
// 从 MYSQL 句柄抓取 errno/error 后抛（抓取后调用方须保证不再依赖该句柄的错误区）
void mcl_raise_err(const pyl_ApiV1 *api, pyl_vm *vm, madb_mysql *db);
// 连接已关：OperationalError(2006, "MySQL server has gone away")
void mcl_raise_closed(const pyl_ApiV1 *api, pyl_vm *vm);

// 失败即 (登记 pending + throw ExtFail)。写成宏方便调用点保持“返回哨兵”形态。
#define MCL_FAIL_B(api, vm, cls, fmt, ...)                                                                             \
    do {                                                                                                               \
        ::mcl_raise_builtin((api), (vm), (cls), fmt, ##__VA_ARGS__);                                                    \
    } while (0)
#define MCL_FAIL_DB(api, vm, cls, fmt, ...)                                                                            \
    do {                                                                                                               \
        ::mcl_raise_db((api), (vm), (cls), fmt, ##__VA_ARGS__);                                                        \
    } while (0)

// ---- RAII 属主 ----
struct MclMysqlDel {
    void operator()(madb_mysql *p) const noexcept {
        if (p)
            g_mcl.close(p);
    }
};
using MclMysqlPtr = std::unique_ptr<madb_mysql, MclMysqlDel>;
struct MclResDel {
    void operator()(madb_res *p) const noexcept {
        if (p)
            g_mcl.free_result(p);
    }
};
using MclResPtr = std::unique_ptr<madb_res, MclResDel>;

// 字段元数据自有副本：MYSQL_FIELD 指向库内部内存，free_result 后失效，故取到即拷。
struct MclField {
    std::string name;
    std::string table;
    unsigned int type = 0;
    unsigned int flags = 0;
    unsigned int charsetnr = 0;
    unsigned long length = 0;
    unsigned long max_length = 0;
    unsigned int decimals = 0;
};

struct MclConn;
struct MclResult {
    MclConn *conn = nullptr; // 借用：所有权在连接对象/插件对象；引用计数经 conn->refs
    MclResPtr res;           // 空 = 无待取行（非结果集/已读完/已关闭）
    std::vector<MclField> fields;
    unsigned int nfields = 0;
    int unbuffered = 0;
    int eof = 0;
    int has_next = 0;
    int linked = 0;
    MclResult *prev = nullptr;
    MclResult *next = nullptr;
    MclResult() = default;
    ~MclResult();
};

struct MclConn {
    MclMysqlPtr db; // 连接句柄（唯一属主；close 后为空）
    int refs = 1;   // 插件对象 + 存活结果对象
    int closed = 0;
    int active = 0;   // 进行中的原生操作数（期间禁止 close/重入破坏性命令）
    int in_fetch = 0; // 行组装中
    int nonblock = 0; // Phase 2
    int reconnect = 0;
    MclResult *res_head = nullptr;
    MclConn() = default;
    ~MclConn();
};

MclConn *mcl_conn_new(MclMysqlPtr db);
void mcl_conn_ref(MclConn *c);
void mcl_conn_unref(MclConn *c);
void mcl_conn_close(MclConn *c);
void mcl_link_res(MclConn *c, MclResult *r);
void mcl_unlink_res(MclResult *r);
// 释放结果底层句柄（非缓冲结果先读尽）：置空 r->res、r->eof=1
void mcl_result_release(MclResult *r);

// 连接已关时抛 closed 错误；返回 true = 可继续
bool mcl_require_open(const pyl_ApiV1 *api, pyl_vm *vm, MclConn *c);

// ---- 实参辅助（不抛；失败返回 false 并已登记 pending/抛 ExtFail） ----
// 取 str 或 bytes/bytearray 的副本；allow_none 时 None → out 置空并返回 true
void mcl_arg_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, std::string &out, const char *argname,
                   bool allow_none);
void mcl_arg_str(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, std::string &out, const char *argname,
                 bool allow_none);
// 取整数（int/bool）；missing（PYL_UNDEF）时用 dflt
int64_t mcl_arg_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, int64_t dflt);

// 抓取连接错误到栈副本（供抛错前先脱离库内部缓冲）
void mcl_capture_err(madb_mysql *db, unsigned int *e, char *msg, size_t msgcap);

// 转义并返回 bytes：db 非空用 real_escape_string（连接字符集），空则用 mysql_escape_string
pyl_value mcl_escape_bytes(const pyl_ApiV1 *api, pyl_vm *vm, madb_mysql *db, const std::string &in);

// ---- 对象 hooks ----
extern const pyl_obj_hooks MCL_CONN_HOOKS;
extern const pyl_obj_hooks MCL_RES_HOOKS;

// 建结果对象（store_result/use_result 成功后调用；res 所有权移交给新对象）
pyl_value mcl_make_result(const pyl_ApiV1 *api, pyl_vm *vm, MclConn *c, MclResPtr res, int unbuffered);
// 原生字段快照
void mcl_copy_fields(const madb_field *src, unsigned int n, std::vector<MclField> &out);
