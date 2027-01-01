// io_native.cpp — io.StringIO / io.BytesIO 原生缓冲类型
//
// 文本面用 UTF-32 码点连续区（与 CPython StringIO 的码点下标语义一致），字节面用
// UTF-8 原始字节连续区；写入/读取/定位/截断均为 O(1) 位置 + 均摊倍增，免脚本层逐次
// 方法分派与容器包装。对象本体非移动（GC 回调 free 外部缓冲），闭值在字段中。

#include "methods_internal.h"

#include <cstdlib>
#include <vector>

namespace pyl {

namespace {

static bool io_str_lit(const Str *s, const char *lit) {
    if (!s)
        return false;
    size_t n = strlen(lit);
    return s->len == n && memcmp(s->data, lit, n) == 0;
}

static void io_check_open(VM &vm, bool closed) {
    if (closed)
        pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
}

static StringIo *sio_self(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STRINGIO))
        pyl_error(vm, EXC_TYPE, "descriptor '%s' for 'StringIO' objects doesn't apply to a '%s' object", who,
                  pyl_type_name(vm, v));
    return (StringIo *)v_ptr(v);
}

static BytesIo *bio_self(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_BYTESIO))
        pyl_error(vm, EXC_TYPE, "descriptor '%s' for 'BytesIO' objects doesn't apply to a '%s' object", who,
                  pyl_type_name(vm, v));
    return (BytesIo *)v_ptr(v);
}

static Str *io_str_arg(VM &vm, Value v, const char *who) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR)
        return (Str *)v_ptr(v);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Value p = pyl_payload(vm, v, PK_STR);
        if (p != v && v_is_ptr(p) && v_ptr(p)->tt == T_STR)
            return (Str *)v_ptr(p);
    }
    pyl_error(vm, EXC_TYPE, "%s: expected str, got '%s'", who, pyl_type_name(vm, v));
}

static bool io_bytes_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n) {
    if (!v_is_ptr(v))
        return false;
    GCObject *o = v_ptr(v);
    if (o->tt == T_BYTES) {
        Bytes *b = (Bytes *)o;
        *p = (const uint8_t *)b->data;
        *n = b->len;
        return true;
    }
    if (o->tt == T_BYTEARRAY) {
        ByteArray *b = (ByteArray *)o;
        *p = b->data ? b->data : (const uint8_t *)"";
        *n = b->size;
        return true;
    }
    if (o->tt == T_MEMVIEW) {
        const uint8_t *bp = nullptr;
        uint32_t bn = 0;
        if (pyl_buffer_view(vm, v, &bp, &bn)) {
            *p = bp ? bp : (const uint8_t *)"";
            *n = bn;
            return true;
        }
        return false;
    }
    if (o->tt == T_INSTANCE) {
        for (uint8_t pk : {PK_BYTES, PK_BYTEARRAY}) {
            Value pl = pyl_payload(vm, v, pk);
            if (pl != v && v_is_ptr(pl) && v_ptr(pl)->tt == (pk == PK_BYTES ? T_BYTES : T_BYTEARRAY))
                return io_bytes_arg(vm, pl, p, n);
        }
    }
    return false;
}

static void io_cps_from_str(const Str *s, std::vector<uint32_t> &out) {
    out.clear();
    const char *p = s->data;
    const char *end = s->data + s->len;
    while (p < end) {
        uint32_t adv = 0;
        uint32_t cp = pyl_utf8_decode_tolerant(p, end, &adv);
        out.push_back(cp);
        p += adv ? adv : 1;
    }
}

static Value io_str_from_cps(VM &vm, const uint32_t *cps, uint32_t n, bool ascii_hint = false) {
    if (ascii_hint) {
        if (!n)
            return io_str_from_cps(vm, nullptr, 0, false);
        Str *s = pyl_str_alloc(vm, n, false);
        for (uint32_t i = 0; i < n; i++)
            s->data[i] = (char)cps[i];
        return v_ptrv(pyl_str_finalize(vm, s, n, true, 0));
    }
    bool ascii = true;
    uint64_t bn = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t cp = cps[i];
        if (cp < 0x80) {
            bn += 1;
        } else {
            ascii = false;
            bn += cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        }
    }
    if (bn > 0xFFFFFF00ull)
        pyl_error(vm, EXC_OVERFLOW, "string too large");
    uint32_t blen = (uint32_t)bn;
    Str *s = pyl_str_alloc(vm, blen, !ascii);
    if (ascii) {
        for (uint32_t i = 0; i < n; i++)
            s->data[i] = (char)cps[i];
    } else {
        char *d = s->data;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t adv = pyl_utf8_enc(d, cps[i]);
            d += adv;
        }
    }
    return v_ptrv(pyl_str_finalize(vm, s, blen, ascii, n));
}

static void sio_reserve(VM &vm, StringIo *io, uint64_t need) {
    if (need <= io->cap)
        return;
    if (need > 0x7FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "StringIO buffer too large");
    uint64_t ncap = io->cap ? io->cap : 16;
    while (ncap < need)
        ncap *= 2;
    if (ncap > 0x7FFFFFFFull)
        ncap = need;
    uint32_t *np = (uint32_t *)std::realloc(io->cp, (size_t)ncap * sizeof(uint32_t));
    if (!np)
        pyl_error(vm, EXC_MEMORY, "out of memory");
    io->cp = np;
    io->cap = (uint32_t)ncap;
}

static void bio_reserve(VM &vm, BytesIo *io, uint64_t need) {
    if (need <= io->cap)
        return;
    if (need > 0x7FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "BytesIO buffer too large");
    uint64_t ncap = io->cap ? io->cap : 32;
    while (ncap < need)
        ncap *= 2;
    if (ncap > 0x7FFFFFFFull)
        ncap = need;
    uint8_t *np = (uint8_t *)std::realloc(io->data, (size_t)ncap);
    if (!np)
        pyl_error(vm, EXC_MEMORY, "out of memory");
    io->data = np;
    io->cap = (uint32_t)ncap;
}

static size_t sio_write_cps(VM &vm, StringIo *io, const uint32_t *cps, uint32_t ls) {
    uint64_t p = io->pos, n = io->len;
    if (p >= n) {
        if (p > n) {
            sio_reserve(vm, io, p);
            for (uint64_t i = n; i < p; i++)
                io->cp[i] = 0;
            io->len = (uint32_t)p;
            n = p;
        }
        if (ls) {
            sio_reserve(vm, io, p + ls);
            memcpy(io->cp + p, cps, (size_t)ls * sizeof(uint32_t));
        }
        io->len = (uint32_t)(n + ls);
    } else {
        uint64_t end = p + ls;
        if (end > io->len) {
            sio_reserve(vm, io, end);
            io->len = (uint32_t)end;
        }
        if (ls)
            memcpy(io->cp + p, cps, (size_t)ls * sizeof(uint32_t));
    }
    io->pos = (uint32_t)(p + ls);
    return ls;
}

static size_t sio_write_ascii(VM &vm, StringIo *io, const char *data, uint32_t ls) {
    uint64_t p = io->pos, n = io->len;
    if (p >= n) {
        if (p > n) {
            sio_reserve(vm, io, p);
            for (uint64_t i = n; i < p; i++)
                io->cp[i] = 0;
            io->len = (uint32_t)p;
            n = p;
        }
        if (ls) {
            sio_reserve(vm, io, p + ls);
            uint32_t *d = io->cp + p;
            for (uint32_t i = 0; i < ls; i++)
                d[i] = (uint8_t)data[i];
        }
        io->len = (uint32_t)(n + ls);
    } else {
        uint64_t end = p + ls;
        if (end > io->len) {
            sio_reserve(vm, io, end);
            io->len = (uint32_t)end;
        }
        if (ls) {
            uint32_t *d = io->cp + p;
            for (uint32_t i = 0; i < ls; i++)
                d[i] = (uint8_t)data[i];
        }
    }
    io->pos = (uint32_t)(p + ls);
    return ls;
}

static size_t bio_write_bytes(VM &vm, BytesIo *io, const uint8_t *data, uint32_t ls) {
    if (ls == 0)
        return 0;
    uint64_t p = io->pos, n = io->len;
    if (p >= n) {
        if (p > n) {
            bio_reserve(vm, io, p);
            memset(io->data + n, 0, (size_t)(p - n));
            io->len = (uint32_t)p;
            n = p;
        }
        if (ls) {
            bio_reserve(vm, io, p + ls);
            memcpy(io->data + p, data, ls);
        }
        io->len = (uint32_t)(n + ls);
    } else {
        uint64_t end = p + ls;
        if (end > io->len) {
            bio_reserve(vm, io, end);
            io->len = (uint32_t)end;
        }
        if (ls)
            memcpy(io->data + p, data, ls);
    }
    io->pos = (uint32_t)(p + ls);
    return ls;
}

static Value sio_readline_value(VM &vm, StringIo *io, int64_t size) {
    io_check_open(vm, io->closed);
    uint32_t p = io->pos, n = io->len;
    if (p >= n)
        return io_str_from_cps(vm, nullptr, 0);
    uint32_t end = n;
    for (uint32_t i = p; i < n; i++) {
        if (io->cp[i] == '\n') {
            end = i + 1;
            break;
        }
    }
    if (size >= 0 && (uint64_t)(end - p) > (uint64_t)size)
        end = p + (uint32_t)size;
    io->pos = end;
    return io_str_from_cps(vm, io->cp + p, end - p, io->ascii != 0);
}

static Value bio_readline_value(VM &vm, BytesIo *io, int64_t size) {
    io_check_open(vm, io->closed);
    uint32_t p = io->pos, n = io->len;
    if (p >= n)
        return v_ptrv(pyl_new_bytes(vm, "", 0));
    uint32_t end = n;
    const uint8_t *nl = (const uint8_t *)memchr(io->data + p, '\n', n - p);
    if (nl)
        end = (uint32_t)(nl - io->data) + 1;
    if (size >= 0 && (uint64_t)(end - p) > (uint64_t)size)
        end = p + (uint32_t)size;
    io->pos = end;
    return v_ptrv(pyl_new_bytes(vm, (const char *)(io->data + p), end - p));
}

static void io_parse_size(VM &vm, uint32_t args_base, int nargs, Handle<Dict>, int64_t *out, const char *who) {
    *out = -1;
    if (nargs < 2)
        return;
    Value v = vm.co->vs.slots[args_base + 1];
    if (v_is_none(v))
        return;
    if (!v_as_int64(vm, v, out))
        pyl_error(vm, EXC_TYPE, "%s: size must be int or None", who);
}

// ---------------- 方法实现 ----------------
static Value m_sio_close(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_close");
    StringIo *io = sio_self(vm, ARG(0), "close");
    io->closed = 1;
    return VAL_NONE;
}
static Value m_sio_readable(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_readable");
    sio_self(vm, ARG(0), "readable");
    return VAL_TRUE;
}
static Value m_sio_writable(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_writable");
    sio_self(vm, ARG(0), "writable");
    return VAL_TRUE;
}
static Value m_sio_seekable(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_seekable");
    sio_self(vm, ARG(0), "seekable");
    return VAL_TRUE;
}
static Value m_sio_flush(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_flush");
    StringIo *io = sio_self(vm, ARG(0), "flush");
    io_check_open(vm, io->closed);
    return VAL_NONE;
}
static Value m_sio_fileno(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_fileno");
    sio_self(vm, ARG(0), "fileno");
    pyl_error(vm, EXC_IO, "fileno: not a real file");
}
static Value m_sio_getvalue(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_getvalue");
    StringIo *io = sio_self(vm, ARG(0), "getvalue");
    io_check_open(vm, io->closed);
    return io_str_from_cps(vm, io->cp, io->len, io->ascii != 0);
}
static Value m_sio_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_read");
    StringIo *io = sio_self(vm, ARG(0), "read");
    io_check_open(vm, io->closed);
    int64_t size;
    io_parse_size(vm, args_base, nargs, kw, &size, "read");
    uint32_t p = io->pos, n = io->len;
    uint32_t start = p, end;
    if (size < 0) {
        io->pos = n;
        if (p >= n)
            return io_str_from_cps(vm, nullptr, 0);
        start = p;
        end = n;
    } else {
        if (p >= n) {
            end = p;
        } else {
            uint64_t e = (uint64_t)p + (uint64_t)size;
            end = e > n ? n : (uint32_t)e;
        }
        io->pos = end;
    }
    if (end <= start)
        return io_str_from_cps(vm, nullptr, 0);
    return io_str_from_cps(vm, io->cp + start, end - start, io->ascii != 0);
}
static Value m_sio_readline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_readline");
    StringIo *io = sio_self(vm, ARG(0), "readline");
    int64_t size;
    io_parse_size(vm, args_base, nargs, kw, &size, "readline");
    return sio_readline_value(vm, io, size);
}
// non-reentrant: 仅分配/读取内存缓冲，无用户代码/GC 点。
static Value m_sio_readlines(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_readlines");
    StringIo *io = sio_self(vm, ARG(0), "readlines");
    io_check_open(vm, io->closed);
    (void)args_base;
    (void)nargs;
    (void)kw;
    List *out = pyl_new_list(vm);
    while (true) {
        Value line = sio_readline_value(vm, io, -1);
        if (!v_is_ptr(line) || v_ptr(line)->tt != T_STR || ((Str *)v_ptr(line))->len == 0)
            break;
        list_push(vm, out, line);
    }
    return v_ptrv(out);
}
static Value m_sio_writelines(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_writelines");
    StringIo *io = sio_self(vm, ARG(0), "writelines");
    io_check_open(vm, io->closed);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "writelines() missing required argument 'lines' (pos 1)");
    (void)kw;
    Value it = pyl_getiter(vm, ARG(1));
    Root<Value> pit(vm, it);
    std::vector<uint32_t> cps;
    while (true) {
        Value line;
        if (!pyl_iternext(vm, pit.get(), &line))
            break;
        if (!(v_is_ptr(line) && v_ptr(line)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "string argument expected, got '%s'", pyl_type_name(vm, line));
        Str *s = (Str *)v_ptr(line);
        if (io->closed)
            io_check_open(vm, true);
        if (s->len == 0)
            continue;
        if (s->h.marked & GC_ASCII) {
            sio_write_ascii(vm, io, s->data, s->len);
        } else {
            io_cps_from_str(s, cps);
            io->ascii = 0;
            sio_write_cps(vm, io, cps.data(), (uint32_t)cps.size());
        }
    }
    return VAL_NONE;
}
static Value m_sio_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    StringIo *io = sio_self(vm, ARG(0), "write");
    io_check_open(vm, io->closed);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "write() missing required argument 's' (pos 1)");
    Value sv = ARG(1);
    Str *s = nullptr;
    if (v_is_ptr(sv) && v_ptr(sv)->tt == T_STR) {
        s = (Str *)v_ptr(sv);
    } else {
        Value p = VAL_UNDEF;
        if (v_is_ptr(sv) && v_ptr(sv)->tt == T_INSTANCE)
            p = pyl_payload(vm, sv, PK_STR);
        if (!(p != VAL_UNDEF && v_is_ptr(p) && v_ptr(p)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "string argument expected, got '%s'", pyl_type_name(vm, sv));
        s = (Str *)v_ptr(p);
    }
    uint32_t n = s->len;
    if (!n)
        return pyl_int(vm, 0);
    if (s->h.marked & GC_ASCII) {
        size_t got = sio_write_ascii(vm, io, s->data, n);
        return pyl_int(vm, (int64_t)got);
    }
    std::vector<uint32_t> cps;
    io_cps_from_str(s, cps);
    io->ascii = 0;
    size_t got = sio_write_cps(vm, io, cps.data(), (uint32_t)cps.size());
    return pyl_int(vm, (int64_t)got);
}
static Value m_sio_tell(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_tell");
    StringIo *io = sio_self(vm, ARG(0), "tell");
    io_check_open(vm, io->closed);
    return pyl_int(vm, (int64_t)io->pos);
}
static Value m_sio_seek(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    StringIo *io = sio_self(vm, ARG(0), "seek");
    io_check_open(vm, io->closed);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "seek() missing required argument 'pos' (pos 1)");
    int64_t pos, whence = 0;
    if (!v_as_int64(vm, ARG(1), &pos))
        pyl_error(vm, EXC_TYPE, "seek: pos must be int");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &whence))
        pyl_error(vm, EXC_TYPE, "seek: whence must be int");
    __int128 p;
    if (whence == 0)
        p = pos;
    else if (whence == 1)
        p = (__int128)io->pos + pos;
    else if (whence == 2)
        p = (__int128)io->len + pos;
    else
        pyl_error(vm, EXC_VALUE, "invalid whence");
    if (p < 0)
        pyl_error(vm, EXC_VALUE, "negative seek position");
    if (p > 0xFFFFFFFFll)
        pyl_error(vm, EXC_OVERFLOW, "seek position too large");
    io->pos = (uint32_t)p;
    return pyl_int(vm, (int64_t)io->pos);
}
static Value m_sio_truncate(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    StringIo *io = sio_self(vm, ARG(0), "truncate");
    io_check_open(vm, io->closed);
    int64_t n;
    if (nargs < 2 || v_is_none(ARG(1)))
        n = (int64_t)io->pos;
    else if (!v_as_int64(vm, ARG(1), &n))
        pyl_error(vm, EXC_TYPE, "truncate: size must be int");
    if (n < 0)
        pyl_error(vm, EXC_VALUE, "negative truncate size");
    if ((uint64_t)n < io->len)
        io->len = (uint32_t)n;
    return pyl_int(vm, n);
}
static Value m_sio_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_iter");
    sio_self(vm, ARG(0), "__iter__");
    return ARG(0);
}
static Value m_sio_next(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_next");
    StringIo *io = sio_self(vm, ARG(0), "__next__");
    Value line = sio_readline_value(vm, io, -1);
    if (!v_is_ptr(line) || v_ptr(line)->tt != T_STR || ((Str *)v_ptr(line))->len == 0)
        pyl_error(vm, EXC_STOPITER, "");
    return line;
}
static Value m_sio_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_enter");
    sio_self(vm, ARG(0), "__enter__");
    return ARG(0);
}
static Value m_sio_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_sio_exit");
    StringIo *io = sio_self(vm, ARG(0), "__exit__");
    io->closed = 1;
    return VAL_FALSE;
}

// BytesIO 方法
static Value m_bio_close(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_close");
    BytesIo *io = bio_self(vm, ARG(0), "close");
    io->closed = 1;
    return VAL_NONE;
}
static Value m_bio_readable(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_readable");
    bio_self(vm, ARG(0), "readable");
    return VAL_TRUE;
}
static Value m_bio_writable(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_writable");
    bio_self(vm, ARG(0), "writable");
    return VAL_TRUE;
}
static Value m_bio_seekable(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_seekable");
    bio_self(vm, ARG(0), "seekable");
    return VAL_TRUE;
}
static Value m_bio_flush(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_flush");
    BytesIo *io = bio_self(vm, ARG(0), "flush");
    io_check_open(vm, io->closed);
    return VAL_NONE;
}
static Value m_bio_fileno(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_fileno");
    bio_self(vm, ARG(0), "fileno");
    pyl_error(vm, EXC_IO, "fileno: not a real file");
}
static Value m_bio_getvalue(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_getvalue");
    BytesIo *io = bio_self(vm, ARG(0), "getvalue");
    io_check_open(vm, io->closed);
    if (!io->len)
        return v_ptrv(pyl_new_bytes(vm, "", 0));
    return v_ptrv(pyl_new_bytes(vm, (const char *)io->data, io->len));
}
static Value m_bio_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_read");
    BytesIo *io = bio_self(vm, ARG(0), "read");
    io_check_open(vm, io->closed);
    int64_t size;
    io_parse_size(vm, args_base, nargs, kw, &size, "read");
    uint32_t p = io->pos, n = io->len;
    uint32_t start = p, end;
    if (size < 0) {
        io->pos = n;
        if (p >= n)
            return v_ptrv(pyl_new_bytes(vm, "", 0));
        start = p;
        end = n;
    } else {
        if (p >= n) {
            end = p;
        } else {
            uint64_t e = (uint64_t)p + (uint64_t)size;
            end = e > n ? n : (uint32_t)e;
        }
        io->pos = end;
    }
    if (end <= start)
        return v_ptrv(pyl_new_bytes(vm, "", 0));
    return v_ptrv(pyl_new_bytes(vm, (const char *)(io->data + start), end - start));
}
static Value m_bio_readline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_readline");
    BytesIo *io = bio_self(vm, ARG(0), "readline");
    int64_t size;
    io_parse_size(vm, args_base, nargs, kw, &size, "readline");
    return bio_readline_value(vm, io, size);
}
// non-reentrant: 仅分配/读取内存缓冲，无用户代码/GC 点。
static Value m_bio_readlines(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_readlines");
    BytesIo *io = bio_self(vm, ARG(0), "readlines");
    io_check_open(vm, io->closed);
    (void)args_base;
    (void)nargs;
    (void)kw;
    List *out = pyl_new_list(vm);
    while (true) {
        Value line = bio_readline_value(vm, io, -1);
        if (!(v_is_ptr(line) && v_ptr(line)->tt == T_BYTES) || ((Bytes *)v_ptr(line))->len == 0)
            break;
        list_push(vm, out, line);
    }
    return v_ptrv(out);
}
static Value m_bio_writelines(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_writelines");
    BytesIo *io = bio_self(vm, ARG(0), "writelines");
    io_check_open(vm, io->closed);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "writelines() missing required argument 'lines' (pos 1)");
    (void)kw;
    Value it = pyl_getiter(vm, ARG(1));
    Root<Value> pit(vm, it);
    while (true) {
        Value line;
        if (!pyl_iternext(vm, pit.get(), &line))
            break;
        const uint8_t *d = nullptr;
        uint32_t n = 0;
        if (!io_bytes_arg(vm, line, &d, &n))
            pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'", pyl_type_name(vm, line));
        io_check_open(vm, io->closed);
        bio_write_bytes(vm, io, d, n);
    }
    return VAL_NONE;
}
static Value m_bio_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    BytesIo *io = bio_self(vm, ARG(0), "write");
    io_check_open(vm, io->closed);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "write() missing required argument 'b' (pos 1)");
    Value bv = ARG(1);
    const uint8_t *d = nullptr;
    uint32_t n = 0;
    if (!io_bytes_arg(vm, bv, &d, &n))
        pyl_error(vm, EXC_TYPE, "BytesIO.write expects bytes");
    size_t got = bio_write_bytes(vm, io, d, n);
    return pyl_int(vm, (int64_t)got);
}
static Value m_bio_tell(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_tell");
    BytesIo *io = bio_self(vm, ARG(0), "tell");
    io_check_open(vm, io->closed);
    return pyl_int(vm, (int64_t)io->pos);
}
static Value m_bio_seek(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    BytesIo *io = bio_self(vm, ARG(0), "seek");
    io_check_open(vm, io->closed);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "seek() missing required argument 'pos' (pos 1)");
    int64_t pos, whence = 0;
    if (!v_as_int64(vm, ARG(1), &pos))
        pyl_error(vm, EXC_TYPE, "seek: pos must be int");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &whence))
        pyl_error(vm, EXC_TYPE, "seek: whence must be int");
    __int128 p;
    if (whence == 0)
        p = pos;
    else if (whence == 1)
        p = (__int128)io->pos + pos;
    else if (whence == 2)
        p = (__int128)io->len + pos;
    else
        pyl_error(vm, EXC_VALUE, "invalid whence");
    if (p < 0)
        pyl_error(vm, EXC_VALUE, "negative seek position");
    if (p > 0xFFFFFFFFll)
        pyl_error(vm, EXC_OVERFLOW, "seek position too large");
    io->pos = (uint32_t)p;
    return pyl_int(vm, (int64_t)io->pos);
}
static Value m_bio_truncate(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    BytesIo *io = bio_self(vm, ARG(0), "truncate");
    io_check_open(vm, io->closed);
    int64_t n;
    if (nargs < 2 || v_is_none(ARG(1)))
        n = (int64_t)io->pos;
    else if (!v_as_int64(vm, ARG(1), &n))
        pyl_error(vm, EXC_TYPE, "truncate: size must be int");
    if (n < 0)
        pyl_error(vm, EXC_VALUE, "negative truncate size");
    if ((uint64_t)n < io->len)
        io->len = (uint32_t)n;
    return pyl_int(vm, n);
}
static Value m_bio_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_iter");
    bio_self(vm, ARG(0), "__iter__");
    return ARG(0);
}
static Value m_bio_next(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_next");
    BytesIo *io = bio_self(vm, ARG(0), "__next__");
    Value line = bio_readline_value(vm, io, -1);
    if (!(v_is_ptr(line) && v_ptr(line)->tt == T_BYTES) || ((Bytes *)v_ptr(line))->len == 0)
        pyl_error(vm, EXC_STOPITER, "");
    return line;
}
static Value m_bio_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_enter");
    bio_self(vm, ARG(0), "__enter__");
    return ARG(0);
}
static Value m_bio_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(0, "m_bio_exit");
    BytesIo *io = bio_self(vm, ARG(0), "__exit__");
    io->closed = 1;
    return VAL_FALSE;
}

static bool kw_get_io(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    if (!kw || !kw->elive)
        return false;
    return dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), out);
}

} // namespace

Value pyl_stringio_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "StringIO() takes at most 2 arguments");
    Value iv = nargs >= 1 ? vm.co->vs.slots[args_base] : VAL_NONE;
    bool have_iv = nargs >= 1;
    Value nv;
    if (kw_get_io(vm, kw, "initial_value", &nv)) {
        if (have_iv)
            pyl_error(vm, EXC_TYPE, "StringIO() got multiple values for argument 'initial_value'");
        iv = nv;
        have_iv = true;
    }
    if (kw_get_io(vm, kw, "newline", &nv)) {
        if (nargs >= 2)
            pyl_error(vm, EXC_TYPE, "StringIO() got multiple values for argument 'newline'");
    }
    StringIo *io = (StringIo *)gc_alloc(vm, T_STRINGIO, sizeof(StringIo));
    io->cp = nullptr;
    io->len = io->cap = io->pos = 0;
    io->closed = 0;
    io->ascii = 1;
    if (!have_iv || v_is_none(iv))
        return v_ptrv(io);
    if (!(v_is_ptr(iv) && v_ptr(iv)->tt == T_STR)) {
        Value p = VAL_UNDEF;
        if (v_is_ptr(iv) && v_ptr(iv)->tt == T_INSTANCE)
            p = pyl_payload(vm, iv, PK_STR);
        if (!(p != VAL_UNDEF && v_is_ptr(p) && v_ptr(p)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "initial_value must be str or None, not %s", pyl_type_name(vm, iv));
    }
    Str *s = io_str_arg(vm, iv, "StringIO");
    if (s->len) {
        if (s->h.marked & GC_ASCII) {
            io->len = s->len;
            sio_reserve(vm, io, io->len);
            for (uint32_t i = 0; i < io->len; i++)
                io->cp[i] = (uint8_t)s->data[i];
        } else {
            io->ascii = 0;
            std::vector<uint32_t> cps;
            io_cps_from_str(s, cps);
            if (!cps.empty()) {
                io->len = (uint32_t)cps.size();
                sio_reserve(vm, io, io->len);
                memcpy(io->cp, cps.data(), (size_t)io->len * sizeof(uint32_t));
            }
        }
    }
    return v_ptrv(io);
}

Value pyl_bytesio_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "BytesIO() takes at most 1 argument");
    Value iv = nargs >= 1 ? vm.co->vs.slots[args_base] : VAL_NONE;
    bool have_iv = nargs >= 1;
    Value nv;
    if (kw_get_io(vm, kw, "initial_bytes", &nv)) {
        if (have_iv)
            pyl_error(vm, EXC_TYPE, "BytesIO() got multiple values for argument 'initial_bytes'");
        iv = nv;
        have_iv = true;
    }
    BytesIo *io = (BytesIo *)gc_alloc(vm, T_BYTESIO, sizeof(BytesIo));
    io->data = nullptr;
    io->len = io->cap = io->pos = 0;
    io->closed = 0;
    if (!have_iv || v_is_none(iv))
        return v_ptrv(io);
    const uint8_t *d = nullptr;
    uint32_t n = 0;
    if (!io_bytes_arg(vm, iv, &d, &n))
        pyl_error(vm, EXC_TYPE, "BytesIO expects bytes");
    if (n) {
        io->len = n;
        bio_reserve(vm, io, n);
        memcpy(io->data, d, n);
    }
    return v_ptrv(io);
}

bool pyl_io_getattr(VM &vm, Value obj, Str *name, Value *out) {
    (void)vm;
    if (!v_is_ptr(obj))
        return false;
    uint8_t tt = v_ptr(obj)->tt;
    if (tt != T_STRINGIO && tt != T_BYTESIO)
        return false;
    if (!io_str_lit(name, "closed"))
        return false;
    bool closed = tt == T_STRINGIO ? ((StringIo *)v_ptr(obj))->closed != 0 : ((BytesIo *)v_ptr(obj))->closed != 0;
    *out = closed ? VAL_TRUE : VAL_FALSE;
    return true;
}

bool pyl_io_next_line(VM &vm, Value obj, Value *out) {
    if (!v_is_ptr(obj))
        return false;
    if (v_ptr(obj)->tt == T_STRINGIO) {
        StringIo *io = (StringIo *)v_ptr(obj);
        Value line = sio_readline_value(vm, io, -1);
        if (!v_is_ptr(line) || v_ptr(line)->tt != T_STR || ((Str *)v_ptr(line))->len == 0)
            return false;
        *out = line;
        return true;
    }
    if (v_ptr(obj)->tt == T_BYTESIO) {
        BytesIo *io = (BytesIo *)v_ptr(obj);
        Value line = bio_readline_value(vm, io, -1);
        if (!(v_is_ptr(line) && v_ptr(line)->tt == T_BYTES) || ((Bytes *)v_ptr(line))->len == 0)
            return false;
        *out = line;
        return true;
    }
    return false;
}

void rt_register_io_native(VM &vm) {
    reg_method(vm, PK_STRINGIO, "close", m_sio_close);
    reg_method(vm, PK_STRINGIO, "readable", m_sio_readable);
    reg_method(vm, PK_STRINGIO, "writable", m_sio_writable);
    reg_method(vm, PK_STRINGIO, "seekable", m_sio_seekable);
    reg_method(vm, PK_STRINGIO, "flush", m_sio_flush);
    reg_method(vm, PK_STRINGIO, "fileno", m_sio_fileno);
    reg_method(vm, PK_STRINGIO, "getvalue", m_sio_getvalue);
    reg_method(vm, PK_STRINGIO, "read", m_sio_read);
    reg_method(vm, PK_STRINGIO, "readline", m_sio_readline);
    reg_method(vm, PK_STRINGIO, "readlines", m_sio_readlines);
    reg_method(vm, PK_STRINGIO, "writelines", m_sio_writelines);
    reg_method(vm, PK_STRINGIO, "write", m_sio_write);
    reg_method(vm, PK_STRINGIO, "tell", m_sio_tell);
    reg_method(vm, PK_STRINGIO, "seek", m_sio_seek);
    reg_method(vm, PK_STRINGIO, "truncate", m_sio_truncate);
    reg_method(vm, PK_STRINGIO, "__iter__", m_sio_iter);
    reg_method(vm, PK_STRINGIO, "__next__", m_sio_next);
    reg_method(vm, PK_STRINGIO, "__enter__", m_sio_enter);
    reg_method(vm, PK_STRINGIO, "__exit__", m_sio_exit);

    reg_method(vm, PK_BYTESIO, "close", m_bio_close);
    reg_method(vm, PK_BYTESIO, "readable", m_bio_readable);
    reg_method(vm, PK_BYTESIO, "writable", m_bio_writable);
    reg_method(vm, PK_BYTESIO, "seekable", m_bio_seekable);
    reg_method(vm, PK_BYTESIO, "flush", m_bio_flush);
    reg_method(vm, PK_BYTESIO, "fileno", m_bio_fileno);
    reg_method(vm, PK_BYTESIO, "getvalue", m_bio_getvalue);
    reg_method(vm, PK_BYTESIO, "read", m_bio_read);
    reg_method(vm, PK_BYTESIO, "readline", m_bio_readline);
    reg_method(vm, PK_BYTESIO, "readlines", m_bio_readlines);
    reg_method(vm, PK_BYTESIO, "writelines", m_bio_writelines);
    reg_method(vm, PK_BYTESIO, "write", m_bio_write);
    reg_method(vm, PK_BYTESIO, "tell", m_bio_tell);
    reg_method(vm, PK_BYTESIO, "seek", m_bio_seek);
    reg_method(vm, PK_BYTESIO, "truncate", m_bio_truncate);
    reg_method(vm, PK_BYTESIO, "__iter__", m_bio_iter);
    reg_method(vm, PK_BYTESIO, "__next__", m_bio_next);
    reg_method(vm, PK_BYTESIO, "__enter__", m_bio_enter);
    reg_method(vm, PK_BYTESIO, "__exit__", m_bio_exit);
}

} // namespace pyl
