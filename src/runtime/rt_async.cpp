// rt_async.cpp — await/生成器协程支撑与异步/同步 socket 原生函数
// rt_async_match.cpp — await 支撑、asyncio 事件桥与 match/case 原生辅助

#include "runtime_internal.h"

namespace pyl {


// ---------------- await 支撑 ----
// __await_iter(v)：await 目标归一为可 send 的协程——coroutine → 自身
Value n_await_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_co_alive(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_yf_adapter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Root<Value> p(vm, ARG(0));
    Value iv = p.get();
    return pyl_natiter_new(vm, 20, 0, VAL_NONE, VAL_NONE, 1, &iv, 0);
}
// __yf_send(it, v)：yield from 委托步进。子迭代器是 Coroutine 时直接 pyl_resume（免每次
// GETFIELD it.send 绑方法对象+属性查找）；kind20 适配器直接 iternext；自定义 send 对象回退通用调用。
// maybe-reentrant: 可走生成器/协程恢复或 pyl_call 调用用户代码。
Value n_yf_send(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
    Value args[1] = {pv.get()};
    return pyl_call(vm, f, args, 1); // callee/实参由 pyl_call 入口复制成根（传不钉）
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
    Value args[1] = {pv.get()};
    (void)pyl_call(vm, f, args, 1); // callee/实参由 pyl_call 入口复制成根（传不钉）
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
Value n_unquote_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_url_quote_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_ipv4_parse_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_ipv4_format_int(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_html_unescape_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_gen_step(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_gen_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value n_gen_finish(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "__gen_finish expects a generator");
    Value r = VAL_NONE;
    return gen_step_resume(vm, (Coroutine *)v_ptr(v), &r) ? VAL_TRUE : VAL_FALSE;
}

// __yf_throw(it, exc)：yield from 异常注入。普通迭代器适配器无 throw：异常在 yield from 点向上传播。
// maybe-reentrant: pyl_getattr/pyl_call 可执行用户代码。
Value n_yf_throw(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value it = ARG(0), exc = ARG(1);
    if (v_is_ptr(it) && v_ptr(it)->tt == T_NATITER && ((NatIter *)v_ptr(it))->kind == 20)
        pyl_throw(vm, exc);
    Root<Value> pit(vm, it), pe(vm, exc);
    Value f = pyl_getattr(vm, pit.get(), pyl_str_c(vm, "throw"));
    Value args[1] = {pe.get()};
    return pyl_call(vm, f, args, 1); // callee/实参由 pyl_call 入口复制成根（传不钉）
}

// ---------------- async socket 底座 natives ----
Value aio_socket(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, pyl_aio_socket(vm)); }
Value aio_listen(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t p;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &p))
        pyl_error(vm, EXC_TYPE, "port must be int");
    return pyl_int(vm, pyl_aio_listen(vm, (int)p));
}
Value aio_port(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "fd must be int");
    return pyl_int(vm, pyl_aio_local_port(vm, (int)fd));
}
Value aio_connect(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value aio_recv(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value aio_send(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value aio_accept(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "accept expects fd");
    int tok = pyl_aio_accept(vm, (int)fd);
    if (tok < 0)
        pyl_error(vm, EXC_IO, "cannot start accept");
    return pyl_int(vm, tok);
}
Value aio_close(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "close expects fd");
    pyl_aio_close(vm, (int)fd);
    return VAL_NONE;
}
Value aio_pending(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, (int64_t)pyl_aio_pending(vm)); }
Value aio_poll_take(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t t;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &t))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    Root<List> out(vm, pyl_new_list(vm)); // 先跑就绪回调（可重入 GC），容器须挂根
    pyl_aio_poll_take(vm, (int)t, ::pyl::root_arg<List>(vm, out));
    return v_ptrv(out);
}
// ---- v6：asyncio 事件桥内建（脚本侧 add_reader/add_writer 与循环空转点使用） ----
Value aio_watch_bi(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 4);
    int64_t fd, mask, tok, flags;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &mask) ||
        !v_as_int64(vm, vm.co->vs.slots[ab + 2], &tok) || !v_as_int64(vm, vm.co->vs.slots[ab + 3], &flags))
        pyl_error(vm, EXC_TYPE, "__aio_watch expects (fd, mask, token, flags)");
    return pyl_int(vm, pyl_aio_watch(vm, nullptr, (intptr_t)fd, (uint32_t)mask, tok, (uint32_t)flags));
}
Value aio_unwatch_bi(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    int64_t fd, mask, tok;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &mask) ||
        !v_as_int64(vm, vm.co->vs.slots[ab + 2], &tok))
        pyl_error(vm, EXC_TYPE, "__aio_unwatch expects (fd, mask, token)");
    return pyl_int(vm, pyl_aio_unwatch(vm, nullptr, (intptr_t)fd, (uint32_t)mask, tok));
}
Value aio_drain_posts_bi(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, pyl_aio_drain_posts(vm)); }
Value aio_set_running_bi(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    vm.aio_loop_running = pyl_truthy(vm, vm.co->vs.slots[ab]) ? 1 : 0;
    return VAL_NONE;
}

// ---------------- 同步 socket natives ----
Value sock_connect(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value sock_send(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value sock_recv(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value sock_close(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "close expects fd");
    pyl_net_close((int)fd);
    return VAL_NONE;
}
Value sock_listen(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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
Value sock_accept(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    int64_t fd;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &fd))
        pyl_error(vm, EXC_TYPE, "accept expects fd");
    int cfd = pyl_net_accept((int)fd);
    if (cfd < 0)
        pyl_error(vm, EXC_IO, "accept failed");
    return pyl_int(vm, cfd);
}


} // namespace pyl
