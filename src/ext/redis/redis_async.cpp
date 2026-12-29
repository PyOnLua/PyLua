// redis_async.cpp — _redis 原生异步连接（hiredis redisAsyncContext + VM aio 桥）
// ============================================================================
// 事件驱动模型（不建后台线程 / 不自建定时线程）：
//   * 自定义 redisAsyncEv：addRead/addWrite/delRead/delWrite 经 api->aio_watch_cb /
//     api->aio_unwatch 登记到宿主事件循环（owner=本插件对象 self，GC 自动摘除）；
//     就绪回调在循环线程调用 redisAsyncHandleRead/Write。
//   * 回复/连接/断开事件经脚本注册的 dispatcher 函数回调（持久句柄 + mark_slots）：
//       notify(token, kind, payload)
//       token=0：连接生命周期；kind=2 连接成功(payload=None)，kind=1 连接失败/断开(payload=错误文本)
//       token>0：命令回复；kind=0 成功(payload=转换后的 VM 值/ErrorReply)，kind=1 传输/断开错误
//   * 超时/取消由脚本层 wait_for/任务取消驱动，取消即关闭本连接（迟到回复随连接丢弃）。
// ============================================================================
#include "redis_internal.h"

extern "C" {
#include "async.h"
#include "alloc.h"
#include "dict.h"
#include "sds.h"
}

#include <ctype.h>
#include <math.h>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

namespace {

// hiredis 1.5.1 的订阅状态机只识别 SUBSCRIBE/PSUBSCRIBE/UNSUBSCRIBE/PUNSUBSCRIBE，
// 不识别 Redis 7 分片订阅（SSUBSCRIBE/SUNSUBSCRIBE/SMESSAGE）。这里在原生层借
// hiredis 公开的 redisAsyncContext.sub.channels 回调字典补登记分片频道回调：
// 入向 smessage/ssubscribe/sunsubscribe 走 hiredis 既有 push 分发路径，出向命令用
// redisAppendCommandArgv 写入 obuf 并由事件循环写就绪回调刷出，不改 third_party。

bool ascii_ieq_n(const char *s, size_t n, const char *lit) {
    size_t ln = strlen(lit);
    if (n != ln)
        return false;
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i]))
            return false;
    }
    return true;
}

bool ascii_ieq(const std::string &s, const char *lit) {
    return ascii_ieq_n(s.data(), s.size(), lit);
}

// hiredis 异步上下文的唯一属主（析构调 redisAsyncFree）。
// 所有权例外：连接失败/断开回调返回后由 hiredis 自行释放上下文，回调内须 release() 交还。
struct RedisAsyncCtxFree {
    void operator()(redisAsyncContext *ac) const noexcept { redisAsyncFree(ac); }
};
using RedisAsyncCtxPtr = std::unique_ptr<redisAsyncContext, RedisAsyncCtxFree>;

// hiredis 私有分配器的属主（hi_malloc/hi_calloc 必须配 hi_free，sds 配 sdsfree）
struct HiFree {
    void operator()(void *p) const noexcept { hi_free(p); }
};
template <class T> using HiPtr = std::unique_ptr<T, HiFree>;
struct SdsFree {
    void operator()(char *p) const noexcept { sdsfree(p); }
};
using SdsPtr = std::unique_ptr<char, SdsFree>;

// 下面两个函数直接操作 hiredis dict 的内部布局（补 hiredis 订阅状态机缺的分片订阅）；
// 字典既有表项/链表只借用不拥有，新建的表、表项、键由属主持有、成功后再移交字典。
int shard_dict_rehash(dict &ht, unsigned long new_size) {
    HiPtr<dictEntry *> table((dictEntry **)hi_calloc(new_size, sizeof(dictEntry *)));
    if (!table)
        return DICT_ERR;
    dict n;
    n.table = table.get();
    n.type = ht.type;
    n.privdata = ht.privdata;
    n.size = new_size;
    n.sizemask = new_size - 1;
    n.used = ht.used;
    for (unsigned long i = 0; i < ht.size; i++) {
        dictEntry *he = ht.table ? ht.table[i] : NULL; // 链表遍历：借用指针
        while (he) {
            dictEntry *next = he->next;
            unsigned int h = ht.type->hashFunction(he->key) & (unsigned int)n.sizemask;
            he->next = n.table[h];
            n.table[h] = he;
            he = next;
        }
    }
    if (ht.table)
        hi_free(ht.table);
    ht = n;
    (void)table.release(); // 新表所有权移交字典
    return DICT_OK;
}

// 登记或替换一个频道回调；返回 false = OOM。键只在新建表项时移交字典（由 keyDestructor
// 释放），替换已有项时就地释放。
bool shard_dict_replace(dict &ht, const std::string &name, const redisCallback &cb) {
    if (ht.size == 0) {
        if (shard_dict_rehash(ht, DICT_HT_INITIAL_SIZE) != DICT_OK)
            return false;
    } else if (ht.used >= ht.size) {
        if (shard_dict_rehash(ht, ht.size * 2) != DICT_OK)
            return false;
    }
    SdsPtr key(sdsnewlen(name.data(), name.size()));
    if (!key)
        return false;
    unsigned int h = ht.type->hashFunction(key.get()) & (unsigned int)ht.sizemask;
    for (dictEntry *he = ht.table[h]; he; he = he->next) { // 链表遍历：借用指针
        if (ht.type->keyCompare(ht.privdata, key.get(), he->key)) {
            void *newval = ht.type->valDup ? ht.type->valDup(ht.privdata, &cb) : const_cast<void *>((const void *)&cb);
            if (!newval)
                return false;
            void *oldval = he->val;
            he->val = newval;
            if (ht.type->valDestructor && oldval)
                ht.type->valDestructor(ht.privdata, oldval);
            return true;
        }
    }
    HiPtr<dictEntry> ne((dictEntry *)hi_malloc(sizeof(dictEntry)));
    if (!ne)
        return false;
    ne->key = key.get();
    ne->val = ht.type->valDup ? ht.type->valDup(ht.privdata, &cb) : const_cast<void *>((const void *)&cb);
    if (!ne->val)
        return false;
    ne->next = ht.table[h];
    ht.table[h] = ne.get();
    ht.used++;
    (void)ne.release(); // 表项与键的所有权移交字典
    (void)key.release();
    return true;
}

// ht 可空：hiredis 初始化 OOM 时可能未建出订阅字典
void shard_dict_delete(dict *ht, const char *name, size_t len) {
    if (!ht || ht->size == 0)
        return;
    SdsPtr key(sdsnewlen(name, len));
    if (!key)
        return;
    unsigned int h = ht->type->hashFunction(key.get()) & (unsigned int)ht->sizemask;
    dictEntry *he = ht->table[h]; // 链表遍历：借用指针
    dictEntry *prev = NULL;
    while (he) {
        if (ht->type->keyCompare(ht->privdata, key.get(), he->key)) {
            if (prev)
                prev->next = he->next;
            else
                ht->table[h] = he->next;
            if (ht->type->keyDestructor)
                ht->type->keyDestructor(ht->privdata, he->key);
            if (ht->type->valDestructor)
                ht->type->valDestructor(ht->privdata, he->val);
            hi_free(he);
            if (ht->used)
                ht->used--;
            break;
        }
        prev = he;
        he = he->next;
    }
}

const int64_t ASYNC_TOK_READ = 1;
const int64_t ASYNC_TOK_WRITE = 2;

// 异步连接对象（redis.AsyncConnection 的插件 self）
struct AsyncConn {
    // hiredis 上下文；hiredis 自行释放的路径上被 release() 置空，其余出口析构时 redisAsyncFree
    RedisAsyncCtxPtr ac;
    // 以下两个是可空的观察指针：start() 后有效，close()/析构前置空
    const pyl_ApiV1 *api = nullptr;
    pyl_vm *vm = nullptr;
    std::string host;
    int port = 0;
    intptr_t fd = -1;
    int read_armed = 0;
    int write_armed = 0;
    uint32_t write_mask = 0; // 实际登记的 mask（Windows 非阻塞 connect 期读+写）
    int connected = 0;
    int silent = 0;    // 主动关闭：抑制事件通知
    int destroying = 0; // GC free 钩子内：禁止任何 VM api（除 handle_release）
    pyl_value handler = PYL_NONE;
    int has_handler = 0;
    int64_t push_token = 0; // RESP3 PUSH（含分片 smessage/ssubscribe/sunsubscribe）回传 token

    ~AsyncConn() {
        if (ac)
            ac->data = nullptr; // 对象先于上下文消失：抑制 hiredis 回调触达本对象
    }
};

pyl_value watch_read_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);
pyl_value watch_write_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);

void async_notify_msg(AsyncConn &a, int64_t token, int kind, const char *msg) {
    if (a.destroying || a.silent || !a.has_handler || !a.api || !a.vm)
        return;
    const pyl_ApiV1 *api = a.api;
    pyl_vm *vm = a.vm;
    if (api->pending(vm))
        return;
    pyl_value sv = api->new_str(vm, msg ? msg : "", msg ? strlen(msg) : 0);
    if (api->pending(vm))
        return;
    pyl_value args[3];
    args[0] = api->new_int(vm, token);
    args[1] = api->new_int(vm, kind);
    args[2] = sv;
    if (api->pending(vm))
        return;
    int err = 0;
    api->pcall(vm, a.handler, args, 3, &err); // 异常吞掉：dispatcher 自身按 Future 收口
}

void async_notify_value(AsyncConn &a, int64_t token, int kind, pyl_value payload) {
    if (a.destroying || a.silent || !a.has_handler || !a.api || !a.vm)
        return;
    const pyl_ApiV1 *api = a.api;
    pyl_vm *vm = a.vm;
    if (api->pending(vm))
        return;
    pyl_value args[3];
    args[0] = api->new_int(vm, token);
    args[1] = api->new_int(vm, kind);
    args[2] = payload;
    if (api->pending(vm))
        return;
    int err = 0;
    api->pcall(vm, a.handler, args, 3, &err);
}

static void maybe_cleanup_sunsubscribe(redisAsyncContext &ac, const redisReply &rr) {
    if ((rr.type == REDIS_REPLY_ARRAY || rr.type == REDIS_REPLY_PUSH) && rr.elements >= 2 && rr.element &&
        rr.element[0] && rr.element[0]->type == REDIS_REPLY_STRING &&
        ascii_ieq_n(rr.element[0]->str, rr.element[0]->len, "sunsubscribe") && rr.element[1] &&
        rr.element[1]->type == REDIS_REPLY_STRING) {
        shard_dict_delete(ac.sub.channels, rr.element[1]->str, rr.element[1]->len);
    }
}

// 以下 async_* / ev_* 均为 hiredis 的 C ABI 回调：入参按其契约传入，ac->data / ev.data 可空
struct AsyncReplyArg {
    const pyl_ApiV1 *api;
    pyl_vm *vm;
    const redisReply *reply;
    pyl_value out;
};

static int async_convert_reply_protected(pyl_vm *vm, void *user) {
    AsyncReplyArg *arg = (AsyncReplyArg *)user;
    const pyl_ApiV1 *api = arg->api;
    try {
        arg->out = redis_convert_reply(api, vm, arg->reply, 0);
        return api->pending(vm) ? -1 : 0;
    } catch (const ExtFail &) {
        return -1;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
        return -1;
    } catch (...) {
        if (!api->pending(vm))
            api->raise(vm, "_redis: unexpected C++ exception");
        return -1;
    }
}

void ev_cleanup(void *data);

static void async_detach_ev(AsyncConn &a) {
    ev_cleanup(&a);
    if (a.ac) {
        a.ac->data = nullptr;
        a.ac->ev.data = nullptr;
        a.ac->ev.addRead = nullptr;
        a.ac->ev.delRead = nullptr;
        a.ac->ev.addWrite = nullptr;
        a.ac->ev.delWrite = nullptr;
        a.ac->ev.cleanup = nullptr;
    }
}

void async_push_cb(redisAsyncContext *ac, void *reply) {
    AsyncConn *a = (AsyncConn *)ac->data;
    if (!a || a->destroying || a->silent || !reply)
        return;
    const redisReply *rr = (const redisReply *)reply; // 借用：回调返回后由 hiredis 释放
    maybe_cleanup_sunsubscribe(*ac, *rr);
    const pyl_ApiV1 *api = a->api;
    pyl_vm *vm = a->vm;
    if (!api || !vm || !a->has_handler || api->pending(vm))
        return;
    struct TempGuard {
        const pyl_ApiV1 *api;
        pyl_vm *vm;
        uint32_t mk;
        ~TempGuard() { api->temp_release(vm, mk); }
    } tg{api, vm, api->temp_mark(vm)};
    AsyncReplyArg arg{api, vm, rr, PYL_NONE};
    pyl_value err_v = PYL_NONE;
    int64_t tok = a->push_token > 0 ? a->push_token : 1;
    if (api->pcall_native(vm, async_convert_reply_protected, &arg, &err_v)) {
        async_notify_msg(*a, tok, 1, "Failed to convert Redis push reply");
        return;
    }
    async_notify_value(*a, tok, 0, arg.out);
}

void async_reply_cb(redisAsyncContext *ac, void *reply, void *privdata) {
    AsyncConn *a = (AsyncConn *)ac->data;
    int64_t token = (int64_t)(intptr_t)privdata;
    if (!a || a->destroying || a->silent)
        return;
    if (!reply) {
        char msg[200];
        const char *es = ac->c.errstr;
        if (!es || !*es)
            es = "Server closed the connection";
        snprintf(msg, sizeof msg, "%s", es);
        async_notify_msg(*a, token, 1, msg);
        return;
    }
    maybe_cleanup_sunsubscribe(*ac, *(const redisReply *)reply);
    const pyl_ApiV1 *api = a->api;
    pyl_vm *vm = a->vm;
    if (!api || !vm || api->pending(vm))
        return;
    struct TempGuard {
        const pyl_ApiV1 *api;
        pyl_vm *vm;
        uint32_t mk;
        ~TempGuard() { api->temp_release(vm, mk); }
    } tg{api, vm, api->temp_mark(vm)};
    int rtype = ((redisReply *)reply)->type;
    if (rtype == REDIS_REPLY_ATTR)
        return; // 属性帧不占用命令应答（RESP3 属性前置帧边角；暂忽略）
    AsyncReplyArg arg{api, vm, (const redisReply *)reply, PYL_NONE};
    pyl_value err_v = PYL_NONE;
    if (api->pcall_native(vm, async_convert_reply_protected, &arg, &err_v)) {
        async_notify_msg(*a, token, 1, "Failed to convert Redis reply");
        return;
    }
    async_notify_value(*a, token, 0, arg.out);
}

void async_on_connect(const redisAsyncContext *cac, int status) {
    redisAsyncContext *ac = (redisAsyncContext *)cac;
    AsyncConn *a = (AsyncConn *)ac->data;
    if (!a) {
        if (status != REDIS_OK)
            ac->data = NULL;
        return;
    }
    if (status == REDIS_OK) {
        a->connected = 1;
        if (!a->destroying && !a->silent)
            async_notify_value(*a, 0, 2, PYL_NONE);
    } else {
        a->connected = 0;
        char msg[256];
        const char *es = ac->errstr ? ac->errstr : ac->c.errstr;
        if (!es || !*es)
            es = "Connection failed";
        snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", es, a->host.c_str(), a->port);
        bool notify = (!a->destroying && !a->silent);
        async_detach_ev(*a);
        (void)a->ac.release(); // hiredis 在本回调返回后释放上下文：交还所有权
        if (notify)
            async_notify_msg(*a, 0, 1, msg);
    }
}

void async_on_disconnect(const redisAsyncContext *cac, int status) {
    (void)status;
    redisAsyncContext *ac = (redisAsyncContext *)cac;
    AsyncConn *a = (AsyncConn *)ac->data;
    if (!a)
        return;
    a->connected = 0;
    async_detach_ev(*a);
    (void)a->ac.release(); // hiredis 在本回调返回后释放上下文：交还所有权
    if (a->destroying || a->silent)
        return;
    char msg[200];
    const char *es = ac->errstr ? ac->errstr : ac->c.errstr;
    if (!es || !*es)
        es = "Server closed the connection";
    snprintf(msg, sizeof msg, "%s", es);
    async_notify_msg(*a, 0, 1, msg);
}

void ev_add_read(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || a->destroying || a->read_armed || !a->ac || !a->api || !a->vm)
        return;
    redisFD fd = a->ac->c.fd;
    if (fd == REDIS_INVALID_FD)
        return;
    if (a->api->aio_watch_cb(a->vm, a, (intptr_t)fd, PYL_AIO_READ, ASYNC_TOK_READ, PYL_AIO_LEVEL, watch_read_cb, a) != 0)
        return;
    a->fd = (intptr_t)fd;
    a->read_armed = 1;
}

void ev_del_read(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || !a->read_armed)
        return;
    if (!a->destroying && a->api && a->vm)
        a->api->aio_unwatch(a->vm, a, a->fd, PYL_AIO_READ, ASYNC_TOK_READ);
    a->read_armed = 0;
}

void ev_add_write(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || a->destroying || a->write_armed || !a->ac || !a->api || !a->vm)
        return;
    redisFD fd = a->ac->c.fd;
    if (fd == REDIS_INVALID_FD)
        return;
    uint32_t mask = PYL_AIO_WRITE;
#ifdef _WIN32
    // Windows WSAPoll 对失败的非阻塞 connect 可能不报可写就绪；连接完成前同时关注
    // 读就绪（对端拒绝/挂断会以读/错误就绪唤醒同一回调，HandleWrite 再检查 SO_ERROR）
    if (!(a->ac->c.flags & REDIS_CONNECTED))
        mask |= PYL_AIO_READ;
#endif
    if (a->api->aio_watch_cb(a->vm, a, (intptr_t)fd, mask, ASYNC_TOK_WRITE, PYL_AIO_LEVEL, watch_write_cb, a) != 0)
        return;
    a->fd = (intptr_t)fd;
    a->write_mask = mask;
    a->write_armed = 1;
}

void ev_del_write(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || !a->write_armed)
        return;
    if (!a->destroying && a->api && a->vm)
        a->api->aio_unwatch(a->vm, a, a->fd, a->write_mask, ASYNC_TOK_WRITE);
    a->write_armed = 0;
}

void ev_cleanup(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a)
        return;
    if (!a->destroying && a->api && a->vm) {
        if (a->read_armed)
            a->api->aio_unwatch(a->vm, a, a->fd, PYL_AIO_READ, ASYNC_TOK_READ);
        if (a->write_armed)
            a->api->aio_unwatch(a->vm, a, a->fd, a->write_mask, ASYNC_TOK_WRITE);
    }
    a->read_armed = 0;
    a->write_armed = 0;
}

pyl_value watch_read_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user; // aio 回调的 user 即对象自身；destroying 期间可能已关闭
    if (a && !a->destroying && a->ac)
        redisAsyncHandleRead(a->ac.get());
    return PYL_NONE;
}

pyl_value watch_write_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    if (a && !a->destroying && a->ac)
        redisAsyncHandleWrite(a->ac.get());
    return PYL_NONE;
}

void async_free_fn(void *self) {
    AsyncConn *a = static_cast<AsyncConn *>(self);
    a->destroying = 1;
    a->silent = 1;
    if (a->has_handler && a->api) {
        a->api->handle_release(a->vm, a->handler);
    }
    a->has_handler = 0;
    a->handler = PYL_NONE;
    a->api = nullptr;
    a->vm = nullptr;
    if (a->ac) {
        a->ac->data = nullptr; // 抑制 free 期间的脚本事件回调
        a->ac->ev.data = nullptr;
        a->ac->ev.addRead = nullptr;
        a->ac->ev.delRead = nullptr;
        a->ac->ev.addWrite = nullptr;
        a->ac->ev.delWrite = nullptr;
        a->ac->ev.cleanup = nullptr;
        a->ac.reset();         // redisAsyncFree；ev.cleanup 在此调用（api 已置空，不再 unwatch）
    }
    delete a;
}

void async_mark_slots(pyl_vm *vm, void *self, pyl_mark_slots_fn cb, void *ud) {
    (void)vm;
    AsyncConn *a = (AsyncConn *)self;
    if (!a)
        return;
    if (a->has_handler)
        cb(ud, &a->handler);
}

// ---- 对象方法（user 即 AsyncConn，宿主 C ABI 边界保证非空） ----

pyl_value f_async_start(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    AsyncConn &a = *(AsyncConn *)user;
    if (nargs < 1) {
        api->raise(vm, "_redis: start(handler) expects one callable");
        throw ExtFail{};
    }
    if (!a.ac)
        redis_fail_exc(api, vm, "ConnectionError", "Connection is closed");
    pyl_value nh = api->arg(vm, 0);
    int hr = api->handle_retain_slot(vm, &nh);
    if (hr < 0 || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_redis: failed to retain async handler");
        throw ExtFail{};
    }
    if (a.has_handler)
        api->handle_release(vm, a.handler);
    a.handler = nh;
    a.has_handler = 1;
    a.api = api;
    a.vm = vm;
    api->barrier(vm, a.handler);

    // 借用：末尾 redisAsyncHandleWrite 可能走进连接失败回调，届时 a.ac 被交还 hiredis
    redisAsyncContext *ac = a.ac.get();
    ac->ev.data = &a;
    ac->ev.addRead = ev_add_read;
    ac->ev.delRead = ev_del_read;
    ac->ev.addWrite = ev_add_write;
    ac->ev.delWrite = ev_del_write;
    ac->ev.cleanup = ev_cleanup;
    ac->ev.scheduleTimer = NULL;
    ac->data = &a;
    if (redisAsyncSetConnectCallback(ac, async_on_connect) != REDIS_OK) {
        api->raise(vm, "_redis: async connect callback already set");
        throw ExtFail{};
    }
    if (redisAsyncSetDisconnectCallback(ac, async_on_disconnect) != REDIS_OK) {
        api->raise(vm, "_redis: async disconnect callback already set");
        throw ExtFail{};
    }
    // 立即探测一次连接完成状态（同步失败/立即完成路径在此收口；Windows WSAPoll
    // 对失败的非阻塞 connect 可能不报可写就绪，不能只等事件）
    if (a.ac.get() == ac)
        redisAsyncHandleWrite(ac);
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

pyl_value f_async_command(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    AsyncConn &a = *(AsyncConn *)user;
    if (nargs < 2) {
        api->raise(vm, "_redis: command(argv, token) expects two arguments");
        throw ExtFail{};
    }
    int ok = 0;
    int64_t token = api->as_int(vm, api->arg(vm, 1), &ok);
    if (!ok || token <= 0) {
        api->raise(vm, "_redis: async command token must be a positive int");
        throw ExtFail{};
    }
    std::vector<std::string> args;
    redis_collect_argv(api, vm, api->arg(vm, 0), args);
    if (args.empty()) {
        api->raise(vm, "_redis: command argv must not be empty");
        throw ExtFail{};
    }
    if (!a.ac || a.silent)
        redis_fail_exc(api, vm, "ConnectionError", "Connection is closed");
    if (!a.has_handler || !a.api)
        redis_fail_exc(api, vm, "ConnectionError", "Async connection is not started");
    a.push_token = token;
    std::vector<const char *> ptrs;
    std::vector<size_t> lens;
    ptrs.reserve(args.size());
    lens.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        ptrs.push_back(args[i].data());
        lens.push_back(args[i].size());
    }
    bool is_ssub = ascii_ieq(args[0], "ssubscribe");
    bool is_sunsub = ascii_ieq(args[0], "sunsubscribe");
    if (is_ssub || is_sunsub) {
        redisAsyncContext *ac = a.ac.get(); // 借用：生命周期归 a.ac
        redisContext *c = &ac->c;
        if (is_ssub) {
            if (!ac->sub.channels)
                redis_fail_exc(api, vm, "ConnectionError", "Async connection is not started");
            for (size_t i = 1; i < args.size(); i++) {
                redisCallback cb;
                memset(&cb, 0, sizeof cb);
                cb.fn = async_reply_cb;
                cb.privdata = (void *)(intptr_t)token;
                cb.pending_subs = 1;
                cb.unsubscribe_sent = 0;
                if (!shard_dict_replace(*ac->sub.channels, args[i], cb))
                    redis_fail_exc(api, vm, "ConnectionError", "Out of memory");
            }
            c->flags |= REDIS_SUBSCRIBED;
        }
        if (redisAppendCommandArgv(c, (int)args.size(), ptrs.data(), lens.data()) != REDIS_OK) {
            char msg[200];
            const char *es = c->errstr;
            if (!es || !*es)
                es = "Connection closed";
            snprintf(msg, sizeof msg, "%s", es);
            redis_fail_exc(api, vm, "ConnectionError", msg);
        }
        if (ac->ev.addWrite)
            ac->ev.addWrite(ac->ev.data);
        return PYL_NONE;
    }
    int r = redisAsyncCommandArgv(a.ac.get(), async_reply_cb, (void *)(intptr_t)token, (int)args.size(), ptrs.data(),
                                  lens.data());
    if (r != REDIS_OK) {
        char msg[200];
        const char *es = a.ac->c.errstr;
        if (!es || !*es)
            es = "Connection closed";
        snprintf(msg, sizeof msg, "%s", es);
        redis_fail_exc(api, vm, "ConnectionError", msg);
    }
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

pyl_value f_async_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)api;
    AsyncConn &a = *(AsyncConn *)user;
    if (a.has_handler && a.api) {
        a.api->handle_release(a.vm, a.handler);
        a.has_handler = 0;
        a.handler = PYL_NONE;
    }
    if (a.ac) {
        a.silent = 1;
        a.connected = 0;
        async_detach_ev(a);
        a.ac.reset();
    } else {
        ev_cleanup(&a);
    }
    a.connected = 0;
    a.api = nullptr;
    a.vm = nullptr;
    a.read_armed = 0;
    a.write_armed = 0;
    return PYL_NONE;
}

pyl_value f_async_is_connected(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)api;
    (void)vm;
    AsyncConn &a = *(AsyncConn *)user;
    return (a.connected && a.ac) ? PYL_TRUE : PYL_FALSE;
}

pyl_value f_async_fd(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn &a = *(AsyncConn *)user;
    if (!a.ac)
        return api->new_int(vm, -1);
    return api->new_int(vm, (int64_t)a.ac->c.fd);
}

pyl_value f_async_enable_push(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn &a = *(AsyncConn *)user;
    if (!a.ac || a.silent) {
        api->raise_exception(vm, "redis.exceptions", "ConnectionError", "Connection is closed");
        return PYL_UNDEF;
    }
    redisAsyncSetPushCallback(a.ac.get(), async_push_cb);
    return PYL_NONE;
}

pyl_value async_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    AsyncConn *a = (AsyncConn *)self; // C ABI 边界：作为绑定方法的 user 回传宿主（非空）
    if (strcmp(name, "start") == 0)
        return api->new_function(vm, f_async_start, a);
    if (strcmp(name, "command") == 0)
        return api->new_function(vm, f_async_command, a);
    if (strcmp(name, "close") == 0)
        return api->new_function(vm, f_async_close, a);
    if (strcmp(name, "is_connected") == 0)
        return api->new_function(vm, f_async_is_connected, a);
    if (strcmp(name, "fd") == 0)
        return api->new_function(vm, f_async_fd, a);
    if (strcmp(name, "enable_push") == 0)
        return api->new_function(vm, f_async_enable_push, a);
    if (strcmp(name, "host") == 0)
        return api->new_str(vm, a->host.c_str(), a->host.size());
    if (strcmp(name, "port") == 0)
        return api->new_int(vm, a->port);
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks ASYNC_HOOKS = {sizeof(pyl_obj_hooks),
                                   "redis.AsyncConnection",
                                   async_getattr,
                                   NULL,
                                   async_free_fn,
                                   0,
                                   0,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   async_mark_slots};

// ---- 选项解析（与同步 connect 同口径） ----
pyl_value kw_or_arg(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int idx) {
    pyl_value v = api->kwarg(vm, name);
    if (v != PYL_UNDEF)
        return v;
    if (idx >= 0 && idx < api->nargs(vm))
        return api->arg(vm, idx);
    return PYL_UNDEF;
}

std::string opt_str(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int idx, const char *def) {
    pyl_value v = kw_or_arg(api, vm, name, idx);
    if (v == PYL_UNDEF || v == PYL_NONE)
        return def ? std::string(def) : std::string();
    if (api->type(vm, v) != PYL_T_STR) {
        api->raise(vm, "_redis: option '%s' must be str", name);
        throw ExtFail{};
    }
    size_t n = 0;
    const char *s = api->str_data(vm, v, &n);
    if (memchr(s ? s : "", '\0', n) != NULL) {
        api->raise(vm, "_redis: option '%s' contains NUL byte", name);
        throw ExtFail{};
    }
    return std::string(s ? s : "", n);
}

} // namespace

const pyl_obj_hooks *async_hooks() { return &ASYNC_HOOKS; }

pyl_value redis_f_async_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    std::string host = opt_str(api, vm, "host", 0, "127.0.0.1");
    int port = 6379;
    {
        pyl_value v = kw_or_arg(api, vm, "port", 1);
        if (v != PYL_UNDEF && v != PYL_NONE) {
            int ok = 0;
            int64_t p = api->as_int(vm, v, &ok);
            if (!ok || p < 0 || p > 65535) {
                api->raise(vm, "_redis: option 'port' must be int in 0..65535");
                throw ExtFail{};
            }
            port = (int)p;
        }
    }
    std::string unix_sock = opt_str(api, vm, "unix_socket", -1, "");
    std::string mode = opt_str(api, vm, "mode", -1, "async");
    if (mode != "async" && mode != "nonblocking") {
        api->raise(vm, "_redis: unsupported async connection mode '%s'", mode.c_str());
        throw ExtFail{};
    }
    pyl_value kv = kw_or_arg(api, vm, "keepalive", -1);
    int keepalive = 0;
    if (kv != PYL_UNDEF && kv != PYL_NONE) {
        int terr = 0;
        keepalive = api->truth(vm, kv, &terr) != 0;
        if (terr) {
            if (!api->pending(vm))
                api->raise(vm, "_redis: invalid boolean argument");
            throw ExtFail{};
        }
    }
    // 超时参数由脚本层 wait_for 管理；这里接收以兼容统一选项形状
    (void)kw_or_arg(api, vm, "connect_timeout", -1);

    RedisTlsConfig tls;
    redis_tls_parse_opts(api, vm, tls);

    redisOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.options |= REDIS_OPT_NONBLOCK;
    if (!unix_sock.empty())
        REDIS_OPTIONS_SET_UNIX(&opt, unix_sock.c_str());
    else
        REDIS_OPTIONS_SET_TCP(&opt, host.c_str(), port);

    // 上下文先由 ac 持有；所有失败出口随作用域退出 redisAsyncFree，成功后移交给 AsyncConn
    RedisAsyncCtxPtr ac(redisAsyncConnectWithOptions(&opt));
    if (!ac) {
        api->raise(vm, "_redis: out of memory");
        throw ExtFail{};
    }
    if (ac->err) {
        char errstr[128];
        const char *src = ac->errstr ? ac->errstr : ac->c.errstr;
        snprintf(errstr, sizeof errstr, "%s", src ? src : "Connection failed");
        int e = ac->err;
        ac.reset();
        int is_timeout = (e == REDIS_ERR_TIMEOUT) || strstr(errstr, "timeout") != NULL ||
                         strstr(errstr, "timed out") != NULL;
        if (is_timeout)
            redis_fail_exc(api, vm, "TimeoutError", "Timeout connecting to server");
        char msg[320];
        snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", errstr, host.c_str(), port);
        redis_fail_exc(api, vm, "ConnectionError", msg);
    }
    if (tls.enabled) {
        if (redis_tls_attach(ac->c, tls, host.c_str(), 0, -1) != 0) {
            char errstr[160];
            snprintf(errstr, sizeof errstr, "%s", ac->c.errstr[0] ? ac->c.errstr : "TLS setup failed");
            ac.reset();
            char msg[320];
            snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", errstr, host.c_str(), port);
            redis_fail_exc(api, vm, "ConnectionError", msg);
        }
    }
    if (keepalive)
        redisEnableKeepAlive(&ac->c);

    // OOM 走 bad_alloc → 入口 catch（与原 calloc 失败同一报错文本）；a 析构时连带释放上下文
    std::unique_ptr<AsyncConn> a(new AsyncConn());
    a->ac = std::move(ac);
    a->host = unix_sock.empty() ? host : unix_sock;
    a->port = port;
    a->ac->data = a.get();
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, async_hooks(), a, &box))
        throw ExtFail{};
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}
