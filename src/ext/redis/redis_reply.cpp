// redis_reply.cpp — hiredis redisReply → VM 值转换 + ErrorReply/BigNum 薄对象
// ============================================================================
// 叶子字符串一律返回 bytes（二进制安全，按 len 拷贝，不做 strlen）；脚本层在
// decode_responses=True 时统一解码。回复转换不执行用户代码（只做容器/标量构造）。
// ============================================================================
#include "redis_internal.h"

#include <memory>
#include <string.h>
#include <string>

namespace {

struct StrObj {
    std::string s;
};

// ---- ErrorReply 薄对象 ----

pyl_value f_err_message(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    StrObj &o = *(StrObj *)user; // C ABI 边界：绑定方法的 user 即对象自身（非空）
    return api->new_bytes(vm, o.s.data(), o.s.size());
}

pyl_value h_err_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    StrObj &o = *(StrObj *)self;
    if (strcmp(name, "message") == 0)
        return api->new_bytes(vm, o.s.data(), o.s.size());
    if (strcmp(name, "msglen") == 0)
        return api->new_int(vm, (int64_t)o.s.size());
    *err = 1;
    return PYL_NONE;
}

void str_obj_free(void *self) { delete static_cast<StrObj *>(self); }

const pyl_obj_hooks ERR_HOOKS = {sizeof(pyl_obj_hooks), "redis._ErrorReply", h_err_getattr, NULL, str_obj_free};

// ---- BigNum 薄对象（API 无 new_int_str 时承载超大整数文本，脚本层归一化为 int） ----
pyl_value f_bignum_value(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    StrObj &o = *(StrObj *)user; // C ABI 边界：绑定方法的 user 即对象自身（非空）
    return api->new_bytes(vm, o.s.data(), o.s.size());
}

pyl_value h_bignum_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    StrObj &o = *(StrObj *)self;
    if (strcmp(name, "value") == 0)
        return api->new_bytes(vm, o.s.data(), o.s.size());
    if (strcmp(name, "value_bytes") == 0)
        return api->new_bytes(vm, o.s.data(), o.s.size());
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks BIGNUM_HOOKS = {sizeof(pyl_obj_hooks), "redis._BigNum", h_bignum_getattr, NULL, str_obj_free};

} // namespace

const pyl_obj_hooks *err_hooks() { return &ERR_HOOKS; }
const pyl_obj_hooks *bignum_hooks() { return &BIGNUM_HOOKS; }

namespace {

pyl_value make_str_obj(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks &hooks, const char *p, size_t n) {
    // o 在建盒成功（所有权移交宿主）前由 unique_ptr 持有；失败抛出时析构回收
    std::unique_ptr<StrObj> o(new StrObj());
    o->s.assign(p ? p : "", n);
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &hooks, o, &box))
        throw ExtFail{};
    return box;
}

} // namespace

pyl_value redis_error_message(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    void *p = NULL; // 宿主 C ABI 出参：命中钩子时为插件 self
    if (!api->plugin_self(vm, v, err_hooks(), &p) || !p)
        return PYL_NONE;
    StrObj &o = *(StrObj *)p;
    return api->new_bytes(vm, o.s.data(), o.s.size());
}

pyl_value redis_bignum_text(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    void *p = NULL; // 宿主 C ABI 出参：命中钩子时为插件 self
    if (!api->plugin_self(vm, v, bignum_hooks(), &p) || !p)
        return PYL_NONE;
    StrObj &o = *(StrObj *)p;
    return api->new_str(vm, o.s.data(), o.s.size());
}

void redis_collect_argv(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value argv, std::vector<std::string> &out) {
    int err = 0;
    int t = api->type(vm, argv);
    if (t == PYL_T_LIST || t == PYL_T_TUPLE) {
        int64_t len = api->len(vm, argv, &err);
        if (err || api->pending(vm)) {
            if (!api->pending(vm))
                api->raise(vm, "_redis: argv must be a sequence of bytes");
            throw ExtFail{};
        }
        out.reserve(out.size() + (size_t)len);
        uint32_t mark = api->temp_mark(vm);
        for (int64_t i = 0; i < len; i++) {
            pyl_value item = api->seq_get(vm, argv, i, &err);
            if (err || api->pending(vm)) {
                if (!api->pending(vm))
                    api->raise(vm, "_redis: argv must be a sequence of bytes");
                throw ExtFail{};
            }
            if (api->type(vm, item) != PYL_T_BYTES) {
                api->raise(vm, "_redis: command arguments must be bytes");
                throw ExtFail{};
            }
            size_t n = 0;
            const void *p = api->bytes_data(vm, item, &n); // 借用缓冲（item 存活期内有效）
            if (!p && n) {
                api->raise(vm, "_redis: argument buffer unavailable");
                throw ExtFail{};
            }
            out.emplace_back(p ? (const char *)p : "", n);
            api->temp_release(vm, mark);
        }
        return;
    }
    pyl_value it = api->getiter(vm, argv, &err);
    if (err || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_redis: argv must be a sequence of bytes");
        throw ExtFail{};
    }
    uint32_t mark = api->temp_mark(vm);
    for (;;) {
        pyl_value item = PYL_NONE;
        int ierr = 0;
        int r = api->iternext(vm, it, &item, &ierr);
        if (r < 0) {
            if (!api->pending(vm)) {
                if (item != PYL_NONE && item != PYL_UNDEF)
                    api->raise_value(vm, item);
                else
                    api->raise(vm, "_redis: iterator error");
            }
            throw ExtFail{};
        }
        if (r == 0)
            break;
        if (api->type(vm, item) != PYL_T_BYTES) {
            api->raise(vm, "_redis: command arguments must be bytes");
            throw ExtFail{};
        }
        size_t n = 0;
        const void *p = api->bytes_data(vm, item, &n); // 借用缓冲（item 存活期内有效）
        if (!p && n) {
            api->raise(vm, "_redis: argument buffer unavailable");
            throw ExtFail{};
        }
        out.emplace_back(p ? (const char *)p : "", n);
        api->temp_release(vm, mark);
    }
}

// r 可空（hiredis 回复树里缺子项时按 None 处理）；r 指向的回复树归调用方/hiredis 所有，这里只借用
pyl_value redis_convert_reply(const pyl_ApiV1 *api, pyl_vm *vm, const redisReply *r, int depth) {
    if (!r)
        return PYL_NONE;
    if (depth > 512) {
        redis_fail_exc(api, vm, "InvalidResponse", "Reply nesting too deep");
    }
    switch (r->type) {
    case REDIS_REPLY_STRING:
    case REDIS_REPLY_STATUS:
        return api->new_bytes(vm, r->str ? r->str : "", r->len);
    case REDIS_REPLY_ERROR:
        return make_str_obj(api, vm, *err_hooks(), r->str, r->len);
    case REDIS_REPLY_INTEGER:
        return api->new_int(vm, r->integer);
    case REDIS_REPLY_NIL:
        return PYL_NONE;
    case REDIS_REPLY_DOUBLE:
        return api->new_float(r->dval);
    case REDIS_REPLY_BOOL:
        return r->integer ? PYL_TRUE : PYL_FALSE;
    case REDIS_REPLY_BIGNUM:
        return make_str_obj(api, vm, *bignum_hooks(), r->str, r->len);
    case REDIS_REPLY_VERB:
        // hiredis 已去掉前 4 字节 "xxx:" 格式前缀（vtype 单独存于 r->vtype）
        return api->new_bytes(vm, r->str ? r->str : "", r->len);
    case REDIS_REPLY_ATTR:
        // RESP3 attribute：不污染主应答（顶层 read 循环会跳过；嵌套出现同样忽略）
        return PYL_NONE;
    case REDIS_REPLY_ARRAY:
    case REDIS_REPLY_SET:
    case REDIS_REPLY_PUSH: {
        pyl_value lst = api->new_list_n(vm, r->elements);
        if (api->pending(vm))
            throw ExtFail{};
        uint32_t mark = api->temp_mark(vm);
        for (size_t i = 0; i < r->elements; i++) {
            pyl_value child = redis_convert_reply(api, vm, r->element[i], depth + 1);
            if (api->list_push(vm, lst, child) != 0 || api->pending(vm))
                throw ExtFail{};
            api->temp_release(vm, mark);
        }
        return lst;
    }
    case REDIS_REPLY_MAP: {
        pyl_value d = api->new_dict(vm);
        if (api->pending(vm))
            throw ExtFail{};
        uint32_t mark = api->temp_mark(vm);
        for (size_t i = 0; i + 1 < r->elements; i += 2) {
            pyl_value k = redis_convert_reply(api, vm, r->element[i], depth + 1);
            pyl_value v = redis_convert_reply(api, vm, r->element[i + 1], depth + 1);
            if (api->dict_set(vm, d, k, v) != 0 || api->pending(vm)) {
                if (!api->pending(vm))
                    redis_fail_exc(api, vm, "InvalidResponse", "Unhashable reply map key");
                throw ExtFail{};
            }
            api->temp_release(vm, mark);
        }
        return d;
    }
    default:
        redis_fail_exc(api, vm, "InvalidResponse", "Unknown redis reply type");
    }
    return PYL_NONE;
}
