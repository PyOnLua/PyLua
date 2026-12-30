// rt_async_match.cpp — await 支撑、asyncio 事件桥与 match/case 原生辅助

#include "runtime_internal.h"

namespace pyl {

// ---------------- await 支撑 ----
// __await_iter(v)：await 目标归一为可 send 的协程——coroutine → 自身
static Value n_await_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE)
        return v;
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(v);
        Value aw = type_find_attr(vm, in->type, pyl_str_c(vm, "__await__"));
        if (aw != VAL_UNDEF) {
            Value args[1] = {v};
            Value r = pyl_call(vm, aw, args, 1);
            if (v_is_ptr(r) && v_ptr(r)->tt == T_COROUTINE)
                return r;
            pyl_error(vm, EXC_TYPE, "__await__() should return a coroutine");
        }
    }
    pyl_error(vm, EXC_TYPE, "object %s can't be awaited", pyl_type_name(vm, v));
}
// __co_alive(co)
static Value n_co_alive(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_NATITER) {
        // yield from 普通迭代器适配器（kind 20）：strict=1 表示子迭代器已耗尽
        NatIter *ni = (NatIter *)v_ptr(v);
        if (ni->kind == 20)
            return ni->strict == 0 ? VAL_TRUE : VAL_FALSE;
    }
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "__co_alive expects a coroutine");
    return ((Coroutine *)v_ptr(v))->status != CO_DEAD ? VAL_TRUE : VAL_FALSE;
}
// yield from 普通可迭代对象适配器：包一个迭代器（T_NATITER kind 20），send 时直接 iternext，
// 避免为 range/list 等无 send 对象包 __yf_wrap 生成器（每项多一次生成器 resume）。
static Value n_yf_adapter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Root<Value> p(vm, ARG(0));
    Value iv = p.get();
    return pyl_natiter_new(vm, 20, 0, VAL_NONE, VAL_NONE, 1, &iv, 0);
}
// __yf_send(it, v)：yield from 委托步进。子迭代器是 Coroutine 时直接 pyl_resume（免每次
// GETFIELD it.send 绑方法对象+属性查找）；kind20 适配器直接 iternext；自定义 send 对象回退通用调用。
static Value n_yf_send(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value it = ARG(0);
    if (v_is_ptr(it) && v_ptr(it)->tt == T_NATITER && ((NatIter *)v_ptr(it))->kind == 20) {
        Value v = ARG(1);
        RootScope s(vm);
        RootScope::Slot pit = s.slot(it);
        NatIter *ni = (NatIter *)v_ptr(s.get(pit));
        if (ni->strict)
            return VAL_NONE;
        if (!v_is_none(v)) {
            Value inner = ni_its(ni)[0];
            pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute 'send'", pyl_type_name(vm, inner));
        }
        Value inner = ni_its(ni)[0];
        Value r;
        if (pyl_iternext(vm, inner, &r))
            return r;
        ni = (NatIter *)v_ptr(s.get(pit));
        ni->strict = 1;
        return VAL_NONE;
    }
    if (v_is_ptr(it) && v_ptr(it)->tt == T_COROUTINE) {
        Coroutine *co = (Coroutine *)v_ptr(it);
        bool err = false;
        Value r = pyl_resume(vm, co, ARG(1), &err);
        if (err)
            pyl_throw(vm, r);
        return r;
    }
    Root<Value> pit(vm, it), pv(vm, ARG(1));
    Value f = pyl_getattr(vm, pit.get(), pyl_str_c(vm, "send"));
    Root<Value> pf(vm, f);
    Value args[1] = {pv.get()};
    return pyl_call(vm, pf.get(), args, 1);
}
int pyl_yield_from_step(VM &vm, Value it, Value sendv, Value *out) {
    if (v_is_ptr(it) && v_ptr(it)->tt == T_NATITER && ((NatIter *)v_ptr(it))->kind == 20) {
        NatIter *ni = (NatIter *)v_ptr(it);
        if (ni->strict) {
            *out = VAL_NONE;
            return 0;
        }
        Value inner = ni_its(ni)[0];
        if (!v_is_none(sendv))
            pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute 'send'", pyl_type_name(vm, inner));
        if (pyl_iter_fast_builtin(inner)) {
            Value x;
            if (pyl_iter_fast_step(vm, inner, &x) == 1) {
                *out = x;
                return 1;
            }
            ni->strict = 1;
            *out = VAL_NONE;
            return 0;
        }
        Root<Value> pit(vm, it);
        Value x;
        if (pyl_iternext(vm, inner, &x)) {
            *out = x;
            return 1;
        }
        NatIter *ni2 = (NatIter *)v_ptr(pit.get());
        ni2->strict = 1;
        *out = VAL_NONE;
        return 0;
    }
    if (v_is_ptr(it) && v_ptr(it)->tt == T_COROUTINE) {
        Coroutine *co = (Coroutine *)v_ptr(it);
        bool err = false;
        Value r = pyl_resume(vm, co, sendv, &err);
        if (err)
            pyl_throw(vm, r);
        *out = r;
        return co->status == CO_DEAD ? 0 : 1;
    }
    // 自定义 send 对象：沿用旧路径（send 后 __co_alive 对非协程/适配器报 TypeError）
    Root<Value> pit(vm, it), pv(vm, sendv);
    Value f = pyl_getattr(vm, pit.get(), pyl_str_c(vm, "send"));
    Root<Value> pf(vm, f);
    Value args[1] = {pv.get()};
    (void)pyl_call(vm, pf.get(), args, 1);
    pyl_error(vm, EXC_TYPE, "__co_alive expects a coroutine");
}

// 正常步进生成器：返回 1=产出（out=值），0=耗尽（out=None）；非 StopIteration 异常原样上抛。
static int gen_step_resume(VM &vm, Coroutine *co, Value *outv) {
    if (co->status == CO_DEAD) {
        *outv = VAL_NONE;
        return 0;
    }
    bool err = false;
    Value out = pyl_resume(vm, co, VAL_NONE, &err);
    if (err) {
        if (!exc_is(vm, out, EXC_STOPITER))
            pyl_throw(vm, out);
        *outv = VAL_NONE;
        return 0;
    }
    *outv = out;
    return co->status == CO_DEAD ? 0 : 1;
}
static inline int url_hexv(unsigned char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
// __unquote_ascii(s)：ASCII 源 + 解码结果全 ASCII 的百分号解码快路（urllib.parse.unquote 用）；
// 含非 ASCII 输入/解码字节或非 str 返回 None，由脚本层走完整 UTF-8/编码错误处理路径。
static Value n_unquote_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        return VAL_NONE;
    Str *s = (Str *)v_ptr(v);
    if (!(s->h.marked & mm::OBJ_ASCII))
        return VAL_NONE;
    const char *p = s->data;
    uint32_t n = s->len;
    uint32_t outn = 0;
    for (uint32_t i = 0; i < n;) {
        if (p[i] != '%') {
            outn++;
            i++;
            continue;
        }
        if (i + 2 < n) {
            int hi = url_hexv((unsigned char)p[i + 1]);
            int lo = url_hexv((unsigned char)p[i + 2]);
            if (hi >= 0 && lo >= 0) {
                int b = (hi << 4) | lo;
                if (b >= 128)
                    return VAL_NONE;
                outn++;
                i += 3;
                continue;
            }
        }
        outn++;
        i++;
    }
    Str *out = pyl_str_alloc(vm, outn, false);
    {
        NoGCGuard ng(vm);
        s = (Str *)v_ptr(ARG(0));
        p = s->data;
        n = s->len;
        char *d = out->data;
        for (uint32_t i = 0; i < n;) {
            if (p[i] != '%') {
                *d++ = p[i++];
                continue;
            }
            if (i + 2 < n) {
                int hi = url_hexv((unsigned char)p[i + 1]);
                int lo = url_hexv((unsigned char)p[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    *d++ = (char)((hi << 4) | lo);
                    i += 3;
                    continue;
                }
            }
            *d++ = '%';
            i++;
        }
    }
    return v_ptrv(pyl_str_finalize(vm, out, outn, true));
}

// __url_quote_ascii(s, safe)：ASCII 源/安全集的 percent-quote 快路（urllib.parse.quote 用）；
// 非 ASCII/非 str 返回 None 交回脚本层完整 encode/errors 路径。
static Value n_url_quote_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value sv = ARG(0), safev = ARG(1);
    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_STR) || !(v_is_ptr(safev) && v_ptr(safev)->tt == T_STR))
        return VAL_NONE;
    Str *s = (Str *)v_ptr(sv), *safe = (Str *)v_ptr(safev);
    if (!(s->h.marked & mm::OBJ_ASCII) || !(safe->h.marked & mm::OBJ_ASCII))
        return VAL_NONE;
    bool tbl[128] = {};
    for (int c = 'A'; c <= 'Z'; c++) tbl[c] = true;
    for (int c = 'a'; c <= 'z'; c++) tbl[c] = true;
    for (int c = '0'; c <= '9'; c++) tbl[c] = true;
    tbl[(unsigned char)'_'] = tbl[(unsigned char)'.'] = tbl[(unsigned char)'-'] = tbl[(unsigned char)'~'] = true;
    for (uint32_t i = 0; i < safe->len; i++)
        tbl[(unsigned char)safe->data[i]] = true;
    uint64_t outn = 0;
    bool any = false;
    for (uint32_t i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)s->data[i];
        if (tbl[c]) {
            outn++;
        } else {
            outn += 3;
            any = true;
        }
    }
    if (!any)
        return sv;
    if (outn > 0x7FFFFFFFu)
        return VAL_NONE;
    Str *out = pyl_str_alloc(vm, (uint32_t)outn, false);
    {
        NoGCGuard ng(vm);
        s = (Str *)v_ptr(ARG(0));
        char *d = out->data;
        static const char hx[] = "0123456789ABCDEF";
        for (uint32_t i = 0; i < s->len; i++) {
            unsigned char c = (unsigned char)s->data[i];
            if (tbl[c]) {
                *d++ = (char)c;
            } else {
                *d++ = '%';
                *d++ = hx[c >> 4];
                *d++ = hx[c & 15];
            }
        }
    }
    return v_ptrv(pyl_str_finalize(vm, out, (uint32_t)outn, true));
}

// __ipv4_parse_ascii(s) -> int | None：点分十进制 ASCII IPv4 快路（严格 4 段、无前导零）
static Value n_ipv4_parse_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        return VAL_NONE;
    Str *s = (Str *)v_ptr(v);
    if (!(s->h.marked & mm::OBJ_ASCII))
        return VAL_NONE;
    const char *p = s->data;
    uint32_t n = s->len;
    if (n == 0)
        return VAL_NONE;
    uint32_t val = 0;
    int part = 0;
    uint32_t i = 0;
    while (i < n) {
        uint32_t start = i;
        uint32_t num = 0;
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            num = num * 10 + (uint32_t)(p[i] - '0');
            if (num > 255)
                return VAL_NONE;
            i++;
        }
        uint32_t digits = i - start;
        if (digits == 0 || digits > 3 || (digits > 1 && p[start] == '0'))
            return VAL_NONE;
        val = (val << 8) | num;
        part++;
        if (i == n)
            break;
        if (p[i] != '.')
            return VAL_NONE;
        i++;
        if (i == n)
            return VAL_NONE;
    }
    if (part != 4)
        return VAL_NONE;
    return v_int48((int64_t)val);
}
static Value n_ipv4_format_int(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!v_is_int(v))
        return VAL_NONE;
    int64_t x = v_int(v);
    if (x < 0 || x > 0xffffffffll)
        return VAL_NONE;
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%d.%d.%d.%d", (int)((x >> 24) & 255), (int)((x >> 16) & 255),
                     (int)((x >> 8) & 255), (int)(x & 255));
    return v_ptrv(pyl_str_new_ascii_raw(vm, buf, (uint32_t)n));
}

// __html_unescape_ascii(s)：ASCII 源 + 仅常见命名实体（&amp; &lt; &gt; &quot; &#x27;）快路；
// 其余情况返回 None 交回 html.unescape 的完整 HTML5 字符引用实现。
static Value n_html_unescape_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        return VAL_NONE;
    Str *s = (Str *)v_ptr(v);
    if (!(s->h.marked & mm::OBJ_ASCII))
        return VAL_NONE;
    const char *p = s->data;
    uint32_t n = s->len;
    uint32_t outn = 0;
    for (uint32_t i = 0; i < n;) {
        if (p[i] != '&') {
            outn++;
            i++;
            continue;
        }
        if (i + 5 <= n && memcmp(p + i, "&amp;", 5) == 0) { outn++; i += 5; continue; }
        if (i + 4 <= n && memcmp(p + i, "&lt;", 4) == 0) { outn++; i += 4; continue; }
        if (i + 4 <= n && memcmp(p + i, "&gt;", 4) == 0) { outn++; i += 4; continue; }
        if (i + 6 <= n && memcmp(p + i, "&quot;", 6) == 0) { outn++; i += 6; continue; }
        if (i + 6 <= n && memcmp(p + i, "&#x27;", 6) == 0) { outn++; i += 6; continue; }
        return VAL_NONE;
    }
    Str *out = pyl_str_alloc(vm, outn, false);
    {
        NoGCGuard ng(vm);
        s = (Str *)v_ptr(ARG(0));
        p = s->data;
        n = s->len;
        char *d = out->data;
        for (uint32_t i = 0; i < n;) {
            if (p[i] != '&') {
                *d++ = p[i++];
                continue;
            }
            if (memcmp(p + i, "&amp;", 5) == 0) { *d++ = '&'; i += 5; continue; }
            if (memcmp(p + i, "&lt;", 4) == 0) { *d++ = '<'; i += 4; continue; }
            if (memcmp(p + i, "&gt;", 4) == 0) { *d++ = '>'; i += 4; continue; }
            if (memcmp(p + i, "&quot;", 6) == 0) { *d++ = '"'; i += 6; continue; }
            *d++ = '\''; i += 6; // &#x27;
        }
    }
    return v_ptrv(pyl_str_finalize(vm, out, outn, true));
}

// __gen_step(gen) -> (alive, value)：正常步进生成器，耗尽返回 (0, None) 而非抛 StopIteration。
// 供 contextlib/@contextmanager 的 __enter__/__exit__ 正常路径使用（免每次 with 的异常收口）。
static Value n_gen_step(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "__gen_step expects a generator");
    Value r = VAL_NONE;
    int alive = gen_step_resume(vm, (Coroutine *)v_ptr(v), &r);
    Value kv[2] = {pyl_int(vm, alive), r};
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
}
// __gen_enter(gen)：步进一次并返回产出值；未产出即 RuntimeError（contextmanager.__enter__ 热路径）
static Value n_gen_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "__gen_enter expects a generator");
    Value r = VAL_NONE;
    if (!gen_step_resume(vm, (Coroutine *)v_ptr(v), &r))
        pyl_error(vm, EXC_RUNTIME, "generator didn't yield");
    return r;
}
// __gen_finish(gen)：正常收尾步进；耗尽返回 False，仍产出（需 close+报错）返回 True
static Value n_gen_finish(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "__gen_finish expects a generator");
    Value r = VAL_NONE;
    return gen_step_resume(vm, (Coroutine *)v_ptr(v), &r) ? VAL_TRUE : VAL_FALSE;
}

// __yf_throw(it, exc)：yield from 异常注入。普通迭代器适配器无 throw：异常在 yield from 点向上传播。
static Value n_yf_throw(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value it = ARG(0), exc = ARG(1);
    if (v_is_ptr(it) && v_ptr(it)->tt == T_NATITER && ((NatIter *)v_ptr(it))->kind == 20) {
        Root<Value> pe(vm, exc);
        pyl_throw(vm, pe.get());
    }
    Root<Value> pit(vm, it), pe(vm, exc);
    Value f = pyl_getattr(vm, pit.get(), pyl_str_c(vm, "throw"));
    Root<Value> pf(vm, f);
    Value args[1] = {pe.get()};
    return pyl_call(vm, pf.get(), args, 1);
}

// ---------------- async socket 底座 natives ----
static Value aio_socket(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, pyl_aio_socket(vm)); }
static Value aio_listen(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t p;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &p))
        pyl_error(vm, EXC_TYPE, "port must be int");
    return pyl_int(vm, pyl_aio_listen(vm, (int)p));
}
static Value aio_port(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "fd must be int");
    return pyl_int(vm, pyl_aio_local_port(vm, (int)fd));
}
static Value aio_connect(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    int64_t fd, port;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 2], &port))
        pyl_error(vm, EXC_TYPE, "connect expects (fd, str, port)");
    Str *host = pyl_strvalue(vm, vm.co->vs.slots[ab + 1]);
    int tok = pyl_aio_connect(vm, (int)fd, host->data, (int)port);
    if (tok < 0)
        pyl_error(vm, EXC_IO, "cannot start connect");
    return pyl_int(vm, tok);
}
static Value aio_recv(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t fd, n;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &n) || n < 1 ||
        n > 64 * 1024 * 1024)
        pyl_error(vm, EXC_TYPE, "recv expects (fd, size 1..64M)");
    int tok = pyl_aio_recv(vm, (int)fd, (int)n);
    if (tok < 0)
        pyl_error(vm, EXC_IO, "cannot start recv");
    return pyl_int(vm, tok);
}
static Value aio_send(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
    Value dv = vm.co->vs.slots[ab + 1];
    if (v_is_ptr(dv) && v_ptr(dv)->tt == T_STR) { // str → UTF-8 字节原样（历史行为）
        Str *d = (Str *)v_ptr(dv);
        int tok = pyl_aio_send(vm, (int)fd, d->data, d->len);
        if (tok < 0)
            pyl_error(vm, EXC_IO, "cannot start send");
        return pyl_int(vm, tok);
    }
    if (v_is_byteslike(dv)) {
        int tok = pyl_aio_send(vm, (int)fd, (const char *)v_bl_data(dv), v_bl_len(dv));
        if (tok < 0)
            pyl_error(vm, EXC_IO, "cannot start send");
        return pyl_int(vm, tok);
    }
    {                               // memoryview 轮：视图同收（C 连续限定；released ValueError）
        const uint8_t *p = nullptr; // R12
        uint32_t n;
        if (pyl_buffer_view(vm, dv, &p, &n)) {
            int tok = pyl_aio_send(vm, (int)fd, (const char *)p, n);
            if (tok < 0)
                pyl_error(vm, EXC_IO, "cannot start send");
            return pyl_int(vm, tok);
        }
    }
    pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
}
static Value aio_accept(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "accept expects fd");
    int tok = pyl_aio_accept(vm, (int)fd);
    if (tok < 0)
        pyl_error(vm, EXC_IO, "cannot start accept");
    return pyl_int(vm, tok);
}
static Value aio_close(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "close expects fd");
    pyl_aio_close(vm, (int)fd);
    return VAL_NONE;
}
static Value aio_pending(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, (int64_t)pyl_aio_pending(vm)); }
static Value aio_poll_take(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t t;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &t))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    Root<List> out(vm, pyl_new_list(vm)); // 先跑就绪回调（可重入 GC），容器须挂根
    pyl_aio_poll_take(vm, (int)t, ::pyl::root_arg<List>(vm, out));
    return v_ptrv(out);
}
// ---- v6：asyncio 事件桥内建（脚本侧 add_reader/add_writer 与循环空转点使用） ----
static Value aio_watch_bi(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 4);
    int64_t fd, mask, tok, flags;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &mask) ||
        !v_as_int64(vm, vm.co->vs.slots[ab + 2], &tok) || !v_as_int64(vm, vm.co->vs.slots[ab + 3], &flags))
        pyl_error(vm, EXC_TYPE, "__aio_watch expects (fd, mask, token, flags)");
    return pyl_int(vm, pyl_aio_watch(vm, nullptr, (intptr_t)fd, (uint32_t)mask, tok, (uint32_t)flags));
}
static Value aio_unwatch_bi(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    int64_t fd, mask, tok;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &mask) ||
        !v_as_int64(vm, vm.co->vs.slots[ab + 2], &tok))
        pyl_error(vm, EXC_TYPE, "__aio_unwatch expects (fd, mask, token)");
    return pyl_int(vm, pyl_aio_unwatch(vm, nullptr, (intptr_t)fd, (uint32_t)mask, tok));
}
static Value aio_drain_posts_bi(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, pyl_aio_drain_posts(vm)); }
static Value aio_set_running_bi(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    vm.aio_loop_running = pyl_truthy(vm, vm.co->vs.slots[ab]) ? 1 : 0;
    return VAL_NONE;
}

// ---------------- 同步 socket natives ----
static Value sock_connect(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t port;
    if (!v_as_int64(vm, vm.co->vs.slots[ab + 1], &port))
        pyl_error(vm, EXC_TYPE, "connect expects (str, port)");
    Str *host = pyl_strvalue(vm, vm.co->vs.slots[ab]);
    int fd = pyl_net_connect(host->data, (int)port);
    if (fd < 0)
        pyl_error(vm, EXC_IO, "cannot connect to %s:%d", host->data, (int)port);
    return pyl_int(vm, fd);
}
static Value sock_send(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
    Value dv = vm.co->vs.slots[ab + 1];
    const char *p = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t len;
    if (v_is_ptr(dv) && v_ptr(dv)->tt == T_STR) {
        p = ((Str *)v_ptr(dv))->data;
        len = ((Str *)v_ptr(dv))->len;
    } else if (v_is_byteslike(dv)) {
        p = (const char *)v_bl_data(dv);
        len = v_bl_len(dv);
    } else {                         // memoryview 轮：视图同收（C 连续限定；released ValueError）
        const uint8_t *bp = nullptr; // R12
        uint32_t bn;
        if (!pyl_buffer_view(vm, dv, &bp, &bn))
            pyl_error(vm, EXC_TYPE, "send expects (fd, str|bytes)");
        p = (const char *)bp;
        len = bn;
    }
    int n = pyl_net_send((int)fd, p, len);
    if (n < 0)
        pyl_error(vm, EXC_IO, "send failed");
    return pyl_int(vm, n);
}
static Value sock_recv(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t fd, n;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &n) || n < 1 ||
        n > 64 * 1024 * 1024)
        pyl_error(vm, EXC_TYPE, "recv expects (fd, size 1..64M)");
    std::vector<char> buf((size_t)n);
    int r = pyl_net_recv((int)fd, buf.data(), (int)n);
    if (r < 0)
        pyl_error(vm, EXC_IO, "recv failed");
    return v_ptrv(pyl_new_bytes(vm, buf.data(), (uint32_t)(r > 0 ? r : 0)));
}
static Value sock_close(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "close expects fd");
    pyl_net_close((int)fd);
    return VAL_NONE;
}
static Value sock_listen(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t port;
    if (!v_as_int64(vm, vm.co->vs.slots[ab + 1], &port) || port < 0 || port > 65535)
        pyl_error(vm, EXC_TYPE, "listen expects (host, port 0..65535)");
    Str *host = pyl_strvalue(vm, vm.co->vs.slots[ab]);
    int actual = 0;
    int fd = pyl_net_listen(host->data, (int)port, &actual);
    if (fd < 0)
        pyl_error(vm, EXC_IO, "cannot listen on %s:%d", host->data, (int)port);
    Value items[2] = {pyl_int(vm, fd), pyl_int(vm, actual)};
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}
static Value sock_accept(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "accept expects fd");
    int cfd = pyl_net_accept((int)fd);
    if (cfd < 0)
        pyl_error(vm, EXC_IO, "accept failed");
    return pyl_int(vm, cfd);
}

static Value n_issubclass(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value a = ARG(0), b = ARG(1);
    // 第一个实参必须是类（CPython 文案）；第二实参的元组/并集/嵌套/非类钩子统一走 cls_check_rec
    if (!(v_is_ptr(a) && v_ptr(a)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "issubclass() arg 1 must be a class");
    return cls_check_rec(vm, a, b, true, 0) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- match/case 支撑 natives ----
// 序列模式：list/tuple 且 nmin ≤ len ≤ (nmax<0 ? ∞ : nmax) → 原序列 | None
static Value mn_match_seq(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    Value v = ARG(0);
    // list / tuple 子类实例（带内建载荷）：按载荷匹配（命中后返回的是载荷——后续的取值 / 星号 / rest 都在载荷上）
    v = pyl_payload(vm, v, 0xFF);
    if (!v_is_ptr(v))
        return VAL_NONE;
    uint8_t tt = v_ptr(v)->tt;
    if (tt != T_LIST && tt != T_TUPLE)
        return VAL_NONE; // 序列模式仅匹配 list/tuple（str 不参与）
    uint64_t len = tt == T_LIST ? ((List *)v_ptr(v))->size : ((Tuple *)v_ptr(v))->len;
    int64_t nmin, nmax;
    if (!v_as_int64(vm, ARG(1), &nmin) || !v_as_int64(vm, ARG(2), &nmax))
        pyl_error(vm, EXC_TYPE, "__match_seq expects ints");
    if ((int64_t)len < nmin)
        return VAL_NONE;
    if (nmax >= 0 && (int64_t)len > nmax)
        return VAL_NONE;
    return v;
}
// 映射模式：dict → 原 dict | None（键存在性由 codegen 逐键 IN 检查 → 部分匹配）
static Value mn_match_map(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = pyl_payload(vm, ARG(0), PK_DICT); // dict 子类实例：按载荷
    return (v_is_ptr(v) && v_ptr(v)->tt == T_DICT) ? v : VAL_NONE;
}
// 类模式属性取值：命中 → 值
static Value mn_match_attr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__match_attr expects (obj, str)");
    Value out;
    if (pyl_trygetattr(vm, ARG(0), (Str *)v_ptr(ARG(1)), &out))
        return out;
    return v_ptrv(pyl_str_c(vm, "@__match_missing__"));
}
// 映射 **rest：d 去除排除键后的子 dict
static Value mn_match_rest(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value dv = pyl_payload(vm, ARG(0), PK_DICT); // dict 子类实例：按载荷（实例留在实参槽上保活）
    if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT) || !(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "__match_rest expects (dict, list)");
    Value exv = ARG(1);
    Root<Value> lpd(RootLocalTag{}, vm, dv); // 源 dict/排除表跨 pyl_eq 重入：每轮从更新后的局部重取
    Root<Value> lpe(RootLocalTag{}, vm, exv);
    Root<Dict> out(vm, pyl_new_dict(vm));                       // 构造窗：pyl_eq 实例键重入
    for (uint32_t i = 0; i < ((Dict *)v_ptr(dv))->esize; i++) { // nogc: 逐元素比较，只取布尔结果
        Dict *d = (Dict *)v_ptr(dv);
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        Value k = d->entries[i].k, v = d->entries[i].v;
        Root<Value> pk(RootLocalTag{}, vm, k);
        Root<Value> pv(RootLocalTag{}, vm, v);
        bool skip = false;
        for (uint32_t j = 0; j < ((List *)v_ptr(exv))->size; j++) { // nogc: 逐元素比较，只取布尔结果
            List *ex = (List *)v_ptr(exv);
            if (pyl_eq(vm, k, ex->items[j])) {
                skip = true;
                break;
            }
        }
        if (!skip)
            dict_set(vm, ::pyl::root_arg(vm, out), k, v);
    }
    return v_ptrv(out);
}
// 位置类模式：__match_args__[i]
static Value mn_match_posattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 4 || !(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TUPLE))
        pyl_error(vm, EXC_TYPE, "__match_posattr expects (cls, tuple, int, int)");
    Type *t = v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE ? (Type *)v_ptr(ARG(0)) : nullptr;
    Tuple *ma = (Tuple *)v_ptr(ARG(1));
    int64_t i, npos;
    if (!v_as_int64(vm, ARG(2), &i) || !v_as_int64(vm, ARG(3), &npos))
        pyl_error(vm, EXC_TYPE, "index must be int");
    if (i < 0 || (uint64_t)i >= ma->len)
        pyl_error(vm, EXC_TYPE, "%s() accepts %u positional sub-pattern%s (%lld given)",
                  t && t->name ? t->name->data : "class", ma->len, ma->len == 1 ? "" : "s", (long long)npos);
    return ma->items[i];
}
// 序列星号中段：seq[before : len-after] → list
static Value mn_match_star(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    Value v = pyl_payload(vm, ARG(0), 0xFF); // list / tuple 子类实例：按载荷
    if (!v_is_ptr(v) || (v_ptr(v)->tt != T_LIST && v_ptr(v)->tt != T_TUPLE))
        pyl_error(vm, EXC_TYPE, "__match_star expects sequence");
    uint64_t len = v_ptr(v)->tt == T_LIST ? ((List *)v_ptr(v))->size : ((Tuple *)v_ptr(v))->len;
    int64_t before, after;
    if (!v_as_int64(vm, ARG(1), &before) || !v_as_int64(vm, ARG(2), &after))
        pyl_error(vm, EXC_TYPE, "__match_star expects ints");
    if (before < 0)
        before = 0;
    if (after < 0)
        after = 0;
    if (before > (int64_t)len)
        before = (int64_t)len;
    int64_t hi = after >= (int64_t)len ? 0 : (int64_t)len - after;
    if (hi < before)
        hi = before;
    List *out = pyl_new_list(vm);
    for (int64_t i = before; i < hi; i++) {
        Value e = v_ptr(v)->tt == T_LIST ? ((List *)v_ptr(v))->items[i] : ((Tuple *)v_ptr(v))->items[i];
        list_push(vm, out, e);
    }
    return v_ptrv(out);
}

static Value n_getattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string");
    Str *name = (Str *)v_ptr(ARG(1));
    if (nargs >= 3) { // getattr(obj, name, default)：缺失返回 default（CPython 三参形式）
        Value out;
        if (pyl_trygetattr(vm, ARG(0), name, &out))
            return out;
        return ARG(2);
    }
    return pyl_getattr(vm, ARG(0), name);
}
static Value n_setattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string");
    pyl_setattr(vm, ARG(0), (Str *)v_ptr(ARG(1)), ARG(2));
    return VAL_NONE;
}
static Value n_hasattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string");
    Value out;
    return pyl_trygetattr(vm, ARG(0), (Str *)v_ptr(ARG(1)), &out) ? VAL_TRUE : VAL_FALSE;
}
static Value n_delattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string");
    // del X.__annotations__（函数/模块）：删缓存并重置 __annotate__ = None（PEP 649）
    Value obj = ARG(0);
    if (str_eq((Str *)v_ptr(ARG(1)), pyl_str_c(vm, "__annotations__")) && v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_FUNCTION) {
            Function *fn = (Function *)o;
            if (fn->slots) {
                dict_del_str(vm, ::pyl::root_arg(vm, fn->slots), (Str *)v_ptr(ARG(1)));
                dict_set_str(vm, ::pyl::root_arg(vm, fn->slots), pyl_str_c(vm, "__annotate__"), VAL_NONE);
            }
            return VAL_NONE;
        }
        if (o->tt == T_MODULE) {
            Module *m = (Module *)o;
            if (!m->globals || !dict_del_str(vm, ::pyl::root_arg(vm, m->globals), (Str *)v_ptr(ARG(1))))
                pyl_error(vm, EXC_ATTRIBUTE, "__annotations__");
            dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), VAL_NONE);
            return VAL_NONE;
        }
    }
    // 实例（__delattr__ 分派 / 通用删）/ 类（问元类）/ 函数 / 模块 / 其余报错——全在兜底入口
    pyl_delattr(vm, obj, (Str *)v_ptr(ARG(1)));
    return VAL_NONE;
}

// object.__getattribute__(obj, name)：默认属性查找（含数据/非数据描述符），
// 不回落 __getattr__——CPython slot wrapper 同型；显式调用语义锚点。
static Value n_object_getattribute(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "descriptor '__getattribute__' of 'object' object needs an argument");
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "__getattribute__ expected 1 argument, got %d", nargs >= 2 ? nargs - 1 : 0);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
    return pyl_getattr_default(vm, ARG(0), (Str *)v_ptr(ARG(1)));
}

// object.__getstate__：copy 协议默认状态（CPython 3.11+ 同型：有 __dict__ 返回该字典，
// 无状态返回 None）。shape 快速模式按布局生成等值字典，不改变实例存储。
// 注：__slots__ 完整语义未落地前只返回字典/None；slots 元组随《框架元编程兼容计划》3.3/3.9。
static Value n_object_getstate(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "object.__getstate__() takes exactly one argument (%d given)", nargs);
    Value self = ARG(0);
    if (!v_is_ptr(self) || v_ptr(self)->tt != T_INSTANCE)
        return VAL_NONE;
    Instance *in = (Instance *)v_ptr(self);
    if (in->attrs)
        return v_ptrv(in->attrs);
    if (!in->shape)
        return VAL_NONE;
    constexpr uint32_t MAXS = 32; // 与 shape.cpp 的 SHAPE_MAX_SLOTS 对齐
    Str *keys[MAXS] = {};
    uint32_t slots[MAXS] = {};
    uint32_t n = 0;
    for (Shape *s = in->shape; s && s->key && n < MAXS; s = s->parent) {
        keys[n] = s->key;
        slots[n] = s->slot;
        n++;
    }
    Root<Dict> d(vm, pyl_new_dict(vm));
    for (uint32_t i = n; i > 0; i--) {
        Value sv = ARG(0); // 每次分配后按栈槽重取实例
        Instance *cur = (Instance *)v_ptr(sv);
        Value v = (cur->slots && slots[i - 1] < inst_cap(cur)) ? cur->slots[slots[i - 1]] : VAL_UNDEF;
        if (v != VAL_UNDEF)
            dict_set_str(vm, ::pyl::root_arg(vm, d), keys[i - 1], v);
    }
    return d.value();
}

// object.__setattr__(obj, name, value) / object.__delattr__(obj, name)：通用（generic）属性写/删
// ——CPython slot wrapper 同型。实例落通用路径（绕过自定义钩子——钩子里 super().__setattr__
// / object.__setattr__(self, ...) 惯用法的落点）；函数/模块等带属性字典的对象与内建 setattr
// 同路；dictless 类型按 CPython 文案报 AttributeError；类对象拒用（类走 type.__setattr__）。
static Value n_object_setattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "descriptor '__setattr__' of 'object' object needs an argument");
    if (nargs != 3)
        pyl_error(vm, EXC_TYPE, "__setattr__ expected 2 arguments, got %d", nargs >= 2 ? nargs - 1 : 0);
    Value obj = ARG(0);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE)
        pyl_error(vm, EXC_TYPE, "can't apply this __setattr__ to type object");
    Str *name = (Str *)v_ptr(ARG(1));
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
        pyl_inst_setattr_generic(vm, obj, name, ARG(2));
        return VAL_NONE;
    }
    if (v_is_ptr(obj))
        switch (v_ptr(obj)->tt) { // 带属性字典面（CPython 有 __dict__ 的对象）
        case T_FUNCTION:
        case T_MODULE:
        case T_DECCTX:
        case T_PLUGIN:
            pyl_setattr(vm, obj, name, ARG(2));
            return VAL_NONE;
        default:
            break;
        }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s' and no __dict__ for setting new attributes",
              pyl_type_name(vm, obj), name->data);
}
static Value n_object_delattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "descriptor '__delattr__' of 'object' object needs an argument");
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "expected 1 argument, got %d", nargs >= 2 ? nargs - 1 : 0);
    Value obj = ARG(0);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE)
        pyl_error(vm, EXC_TYPE, "can't apply this __delattr__ to type object");
    Str *name = (Str *)v_ptr(ARG(1));
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
        // 直落通用删——不得经 pyl_delattr（那会再次分派 __delattr__ 钩子，钩子内
        // object.__delattr__(self, ...) 惯用法即无限递归）
        pyl_inst_delattr_generic(vm, obj, name);
        return VAL_NONE;
    }
    if (v_is_ptr(obj))
        switch (v_ptr(obj)->tt) { // 函数 / 模块：无实例钩子概念，兜底入口即通用删
        case T_FUNCTION:
        case T_MODULE:
            pyl_delattr(vm, obj, name);
            return VAL_NONE;
        default:
            break;
        }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s' and no __dict__ for setting new attributes",
              pyl_type_name(vm, obj), name->data);
}

static Value n_abs(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (v_is_decimal(ARG(0)))
        return dec_abs(vm, ARG(0));
    if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TIMEDELTA)
        return pyl_timedelta_abs(vm, ARG(0));
    if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(ARG(0));
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__abs__"));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
            Value self = ARG(0);
            // NotImplemented 原样返回（CPython 3.12 一元运算无对侧回落、也不报错；3.14 起才 TypeError）
            return pyl_call(vm, f, &self, 1);
        }
    }
    if (v_is_double(ARG(0)))
        return v_dblv(fabs(v_dbl(ARG(0))));
    if (v_is_bigint(ARG(0))) {
        BigInt *b = (BigInt *)v_ptr(ARG(0));
        if (!b->neg)
            return ARG(0);
        return big_arith(vm, OP_MUL, b, bi_from_i64(vm, -1));
    }
    int64_t i;
    if (v_as_int64(vm, ARG(0), &i)) {
        if (i == INT64_MIN) {
            BigInt *b = bi_from_i64(vm, INT64_MIN);
            b->neg = 0; // from_i64 随源置负 → 取绝对值清符号
            return bi_canonical(vm, b);
        }
        return pyl_int(vm, i < 0 ? -i : i);
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for abs(): '%s'", pyl_type_name(vm, ARG(0)));
}

static Value n_chr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t i;
    if (!v_as_int64(vm, ARG(0), &i) || i < 0 || i > 0x10FFFF)
        pyl_error(vm, EXC_VALUE, "chr() arg not in range(0x110000)");
    char buf[5];
    uint32_t n = pyl_utf8_enc(buf, (uint32_t)i);
    return v_ptrv(pyl_str_new(vm, buf, n, false));
}

static Value n_ord(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
bool pyl_is_builtin_ord(Value v) {
    return v_is_ptr(v) && v_ptr(v)->tt == T_NATIVE && ((Native *)v_ptr(v))->fn == &n_ord;
}
static Value n_ord(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "ord() expected a character");
    Str *s = (Str *)v_ptr(ARG(0));
    const char *p = s->data, *e = s->data + s->len;
    uint32_t adv = 1;
    unsigned char c = (unsigned char)*p;
    uint32_t cp;
    if (c < 0x80)
        cp = c;
    else {
        uint32_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (p + need > e)
            pyl_error(vm, EXC_VALUE, "ord() invalid character");
        cp = c & (0xFF >> (need + 1));
        for (uint32_t i = 1; i < need; i++)
            cp = (cp << 6) | ((unsigned char)p[i] & 0x3F);
        adv = need;
    }
    if (s->len == 0 || p + adv != e)
        pyl_error(vm, EXC_TYPE, "ord() expected a character, but string of length %d found", (int)s->len);
    return pyl_int(vm, cp);
}

static Value n_divmod(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    // 分离求值：第一次 pyl_arith 的产物可能是自定义 __floordiv__ 新建对象，第二次 __mod__
    // 重入用户代码触发 GC 时它没有任何根——先算商并钉住，再算余数。
    Value q = pyl_arith(vm, OP_IDIV, ARG(0), ARG(1));
    Root<Value> pq(vm, q);
    Value m = pyl_arith(vm, OP_MOD, ARG(0), ARG(1));
    Value r[2] = {pq.get(), m}; // __mod__ 里的 GC 可能搬迁已算好的商
    return v_ptrv(pyl_new_tuple(vm, r, 2));
}

static const double ROUND_P10[23] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                     1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

// 无符号十进制整数串原地舍入到 10^m 的倍数（舍入到偶）：截断位与其后各位同"恰半"比——过半进位、恰半看前位奇偶。
static void round_dec_intstr(std::string &b, int64_t m) {
    int64_t n = (int64_t)b.size();
    if (m >= n) {
        b.assign("0");
        return;
    }
    size_t cut = (size_t)(n - m);
    int c = b[cut] > '5' ? 1 : (b[cut] < '5' ? -1 : 0);
    for (size_t i = cut + 1; c == 0 && i < b.size(); i++)
        if (b[i] != '0')
            c = 1;
    b.resize(cut);
    if (c > 0 || (c == 0 && ((b[cut - 1] - '0') & 1))) { // 进位
        size_t i = cut;
        while (i > 0 && b[i - 1] == '9') {
            b[i - 1] = '0';
            i--;
        }
        if (i > 0)
            b[i - 1]++;
        else
            b.insert(b.begin(), '1');
    }
    b.append((size_t)m, '0');
}

// float 按十进制位舍入到偶。
static double round_float(double x, int nd) {
    if (!std::isfinite(x))
        return x;
    double a = fabs(x);
    int t;
    double f = frexp(a, &t); // a = f·2^t，f ∈ [0.5, 1)
    if (nd >= 0) {
        if (nd <= 22 && (double)t + nd * 3.321928094887362 < 54.0) { // a·10^nd < 2^54
            unsigned __int128 M = (unsigned __int128)(f * 9007199254740992.0);
            unsigned __int128 p5 = 1;
            for (int i = 0; i < nd; i++)
                p5 *= 5;
            unsigned __int128 N = M * p5; // < 2^105
            unsigned __int128 q;
            int sh = t - 53 + nd;
            if (sh >= 0) {
                q = N << sh; // = a·10^nd < 2^54：整数值，无舍入、无溢出
            } else {
                int k = -sh;
                if (k > 105) {
                    q = 0; // N/2^k < 1/2（N < 2^105）：不足半
                } else {
                    q = N >> k;
                    unsigned __int128 r = N & (((unsigned __int128)1 << k) - 1);
                    unsigned __int128 half = (unsigned __int128)1 << (k - 1);
                    if (r > half || (r == half && (q & 1)))
                        q++;
                }
            }
            if (q < (unsigned __int128)9007199254740992.0)
                return copysign((double)q / ROUND_P10[nd], x);
        }
        if (nd > 1074)
            return x;   // double 的精确十进制展开至多 1074 位小数
        char buf[1408]; // 309 整数位 + 小数点 + 1074 + 余量
        snprintf(buf, sizeof buf, "%.*f", nd, a);
        double dv = 0.0;
        str_to_double_l10n(buf, &dv); // locale 无关（宿主 setlocale 后 %f 与 strtod 的小数点同 locale）
        return copysign(dv, x);
    }
    int m = -nd;
    if (m > 308)
        return copysign(0.0, x);
    if (m <= 22 && (double)t - m * 3.321928094887362 < 54.0) { // a/10^m < 2^54
        unsigned __int128 M = (unsigned __int128)(f * 9007199254740992.0);
        unsigned __int128 p5 = 1;
        for (int i = 0; i < m; i++)
            p5 *= 5;
        unsigned __int128 N, D, q;
        int sh = t - 53 - m; // a/10^m = M·2^sh/5^m
        if (sh >= 0) {
            N = M << sh; // sh < 74：无溢出
            D = p5;
        } else {
            N = M;
            int k = -sh;
            if (k > 75) {
                N = 0;
                D = 1; // 分母 ≥ 5^m·2^75 > 2·M：商 0、余不足半
            } else {
                D = p5 << k; // < 2^52·2^75
            }
        }
        q = N / D;
        unsigned __int128 r = N % D;
        if (2 * r > D || (2 * r == D && (q & 1)))
            q++;
        if (q < (unsigned __int128)9007199254740992.0)
            return copysign((double)q * ROUND_P10[m], x);
    } else if (a < 9007199254740992.0 && m > 22) {
        return copysign(0.0, x); // 2^53/10^23 < 1e-14
    }
    // 慢域（到这里的 |x| ≥ 2^53：整数值——"%.0f" 展开精确）
    char buf[384];
    snprintf(buf, sizeof buf, "%.0f", a);
    std::string digits(buf);
    round_dec_intstr(digits, m);
    double dv = 0.0;
    str_to_double_l10n(digits.c_str(), &dv); // 纯整数串，locale 无关替换后同样正确
    return copysign(dv, x);
}

// L17：ndigits 支持任意 BigInt（超 int64 饱和并记 overflow，供 Decimal 路径报 OverflowError）
static bool round_ndigits_i64(VM &vm, Value ndv, int64_t *out, bool *overflow) {
    *overflow = false;
    if (v_as_int64(vm, ndv, out))
        return true;
    if (!v_is_bigint(ndv))
        return false;
    BigInt *b = (BigInt *)v_ptr(ndv);
    if (b->len == 0) {
        *out = 0;
        return true;
    }
    Str *s = bi_to_str(vm, b);
    bool neg = s->len && s->data[0] == '-';
    uint32_t off = neg ? 1u : 0u;
    uint32_t digits = s->len - off;
    if (digits > 19) {
        *out = neg ? INT64_MIN : INT64_MAX;
        *overflow = true;
        return true;
    }
    uint64_t mag = 0;
    for (uint32_t i = 0; i < digits; i++)
        mag = mag * 10 + (uint64_t)(s->data[off + i] - '0');
    if (neg) {
        if (mag > 9223372036854775808ull) {
            *out = INT64_MIN;
            *overflow = true;
        } else {
            *out = (mag == 9223372036854775808ull) ? INT64_MIN : -(int64_t)mag;
        }
    } else {
        if (mag > (uint64_t)INT64_MAX) {
            *out = INT64_MAX;
            *overflow = true;
        } else {
            *out = (int64_t)mag;
        }
    }
    return true;
}
static Value n_round(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Value x = ARG(0);
    Value ndv = nargs >= 2 ? ARG(1) : VAL_NONE;
    // kw 查询（generic kw 的 __hash__/__eq__）可重入搬迁：局部参数由 Root<Value> 自动更新（H24）。
    Root<Value> lpx(RootLocalTag{}, vm, x), lpnd(RootLocalTag{}, vm, ndv);
    if (KW()) {
        Value ndkw = VAL_UNDEF;
        Root<Value> lpndkw(RootLocalTag{}, vm, ndkw);
        Str *ndkey = pyl_str_c(vm, "ndigits");
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), ndkey, &ndkw)) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "round() got multiple values for argument 'ndigits'");
            ndv = ndkw;
        }
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            if (!str_eq((Str *)v_ptr(kk), pyl_str_c(vm, "ndigits")))
                pyl_error(vm, EXC_TYPE, "round() got an unexpected keyword argument '%s'", ((Str *)v_ptr(kk))->data);
        }
        x = ARG(0); // kw 查询可重入搬迁：按栈槽重取
    }
    bool has_nd = ndv != VAL_NONE;
    // L17：__round__ 必须先于 ndigits 类型校验分派，且 ndigits 原样传给钩子
    if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
        Value f = type_find_attr(vm, ((Instance *)v_ptr(x))->type, pyl_str_c(vm, "__round__"));
        if (f != VAL_UNDEF) {
            Value args[2] = {x, ndv};
            return pyl_call(vm, f, args, has_nd ? 2 : 1);
        }
    }
    int64_t nd = 0;
    bool nd_overflow = false;
    if (has_nd && !round_ndigits_i64(vm, ndv, &nd, &nd_overflow))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, ndv));
    if (v_is_decimal(x)) {
        if (has_nd && nd_overflow)
            pyl_error(vm, EXC_OVERFLOW, "Python int too large to convert to C ssize_t");
        return dec_round_builtin(vm, x, nd, has_nd);
    }
    if (v_is_double(x)) {
        double d = v_dbl(x);
        if (!has_nd) {
            if (d != d)
                pyl_error(vm, EXC_VALUE, "cannot convert float NaN to integer");
            double a = fabs(d);
            if (a == HUGE_VAL)
                pyl_error(vm, EXC_OVERFLOW, "cannot convert float infinity to integer");
            if (a < 0.5)
                return pyl_int(vm, 0);     // 含 -0.5 < x < 0：得 int 0（CPython 同）
            if (a >= 9007199254740992.0) { // 2^53 起：无小数部分，按整数原值返回
                if (a < 9223372036854775808.0)
                    return pyl_int(vm, (int64_t)d);
                char buf[400];                        // double 最大 ~309 位十进制 + 符号/终止符（旧 32 字节截断 1e50）
                snprintf(buf, sizeof buf, "%.0f", d); // 整数值：展开精确
                bool ok = false;
                return bi_canonical(vm, bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok));
            }
            double fl = floor(a);
            double frac = a - fl; // 精确（Sterbenz）
            int64_t q = (int64_t)fl;
            if (frac > 0.5 || (frac == 0.5 && (q & 1)))
                q++;
            return pyl_int(vm, d < 0 ? -q : q);
        }
        int ndi = nd > 100000 ? 100000 : (nd < -100000 ? -100000 : (int)nd); // 钳位后转 int（防溢出）
        return v_dblv(round_float(d, ndi));
    }
    if (v_is_bigint(x)) {
        if (!has_nd || nd >= 0)
            return x;
        // 舍入到 10^|nd| 的倍数：十进制串逐位舍入到偶，再按 int(串) 重建（canonical 回 i64）
        Str *s = bi_to_str(vm, (BigInt *)v_ptr(x));
        uint32_t off = (s->len && s->data[0] == '-') ? 1u : 0u;
        std::string digits(s->data + off, s->len - off);
        round_dec_intstr(digits, nd < -1000000000 ? 1000000000 : -nd);
        if (digits == "0")
            return pyl_int(vm, 0);
        if (off)
            digits.insert(digits.begin(), '-');
        bool ok = false;
        return bi_canonical(vm, bi_from_dec(vm, digits.c_str(), (uint32_t)digits.size(), &ok));
    }
    int64_t i;
    if (v_as_int64(vm, x, &i)) {
        if (!has_nd || nd >= 0)
            return pyl_int(vm, i);
        if (nd <= -19)
            return pyl_int(vm, 0); // |i| < 2^63 < 10^19
        int64_t p = 1;
        for (int k = 0; k < -nd; k++)
            p *= 10;
        uint64_t a = i < 0 ? -(uint64_t)i : (uint64_t)i;
        uint64_t q = a / (uint64_t)p, r = a % (uint64_t)p;
        if (2 * r > (uint64_t)p || (2 * r == (uint64_t)p && (q & 1)))
            q++;
        uint64_t mag = q * (uint64_t)p; // q*p ≤ a+p < 2^64（p ≤ 1e18）——恒不溢出
        if (i >= 0) {
            if (mag <= (uint64_t)INT64_MAX)
                return pyl_int(vm, (int64_t)mag);
        } else {
            if (mag <= 9223372036854775808ull) // 2^63：负域多一个可用值
                return pyl_int(vm, mag == 9223372036854775808ull ? INT64_MIN : -(int64_t)mag);
        }
        char buf[32];
        int bn = snprintf(buf, sizeof buf, i < 0 ? "-%llu" : "%llu", (unsigned long long)mag);
        bool bok = false;
        return bi_canonical(vm, bi_from_dec(vm, buf, (uint32_t)bn, &bok));
    }
    pyl_error(vm, EXC_TYPE, "round() argument must be a number");
}

void rt_init_object_attrs(VM &vm, Type *obj) {
    static const struct {
        const char *name = nullptr;
        NativeFn fn;
    } ON[] = {{"__getattribute__", n_object_getattribute},
              {"__getstate__", n_object_getstate},
              {"__setattr__", n_object_setattr},
              {"__delattr__", n_object_delattr}};
    for (auto &e : ON) {
        Native *on = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
        on->name = nullptr;
        on->fn = nullptr;
        on->user = nullptr;
        on->user_free = nullptr;
        on->owner = VAL_NONE;
        on->name = pyl_str_c(vm, e.name);
        on->fn = e.fn;
        dict_set_str(vm, ::pyl::root_arg(vm, obj->dict), on->name, v_ptrv(on));
    }
}

void rt_reg_async_match(VM &vm) {
    rt_reg_native(vm, "__gen_step", n_gen_step);
    rt_reg_native(vm, "__unquote_ascii", n_unquote_ascii);
    rt_reg_native(vm, "__html_unescape_ascii", n_html_unescape_ascii);
    rt_reg_native(vm, "__url_quote_ascii", n_url_quote_ascii);
    rt_reg_native(vm, "__ipv4_parse_ascii", n_ipv4_parse_ascii);
    rt_reg_native(vm, "__ipv4_format_int", n_ipv4_format_int);
    rt_reg_native(vm, "__gen_enter", n_gen_enter);
    rt_reg_native(vm, "__gen_finish", n_gen_finish);
    rt_reg_native(vm, "__match_seq", mn_match_seq);
    rt_reg_native(vm, "__match_map", mn_match_map);
    rt_reg_native(vm, "__match_rest", mn_match_rest);
    rt_reg_native(vm, "__match_attr", mn_match_attr);
    rt_reg_native(vm, "__match_posattr", mn_match_posattr);
    rt_reg_native(vm, "__await_iter", n_await_iter);
    rt_reg_native(vm, "__co_alive", n_co_alive);
    rt_reg_native(vm, "__yf_adapter", n_yf_adapter);
    rt_reg_native(vm, "__yf_send", n_yf_send);
    rt_reg_native(vm, "__yf_throw", n_yf_throw);
    rt_reg_native(vm, "__net_socket", aio_socket);
    rt_reg_native(vm, "__net_listen", aio_listen);
    rt_reg_native(vm, "__net_port", aio_port);
    rt_reg_native(vm, "__net_connect", aio_connect);
    rt_reg_native(vm, "__net_recv", aio_recv);
    rt_reg_native(vm, "__net_send", aio_send);
    rt_reg_native(vm, "__net_accept", aio_accept);
    rt_reg_native(vm, "__net_close", aio_close);
    rt_reg_native(vm, "__aio_pending", aio_pending);
    rt_reg_native(vm, "__aio_poll_take", aio_poll_take);
    rt_reg_native(vm, "__aio_watch", aio_watch_bi);
    rt_reg_native(vm, "__aio_unwatch", aio_unwatch_bi);
    rt_reg_native(vm, "__aio_drain_posts", aio_drain_posts_bi);
    rt_reg_native(vm, "__aio_set_running", aio_set_running_bi);
    rt_reg_native(vm, "__match_star", mn_match_star);
    rt_reg_native(vm, "issubclass", n_issubclass);
    rt_reg_native(vm, "getattr", n_getattr);
    rt_reg_native(vm, "setattr", n_setattr);
    rt_reg_native(vm, "delattr", n_delattr);
    rt_reg_native(vm, "hasattr", n_hasattr);
    rt_reg_native(vm, "abs", n_abs)->fast_id = NAT_FAST_ABS;
    rt_reg_native(vm, "chr", n_chr);
    rt_reg_native(vm, "ord", n_ord)->fast_id = NAT_FAST_ORD;
    rt_reg_native(vm, "divmod", n_divmod);
    rt_reg_native(vm, "round", n_round);
}

} // namespace pyl
