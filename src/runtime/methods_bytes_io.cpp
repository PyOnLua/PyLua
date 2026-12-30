// methods_bytes_io.cpp — memoryview、file/IOBase、bytes 与 bytearray 方法

#include "methods_internal.h"
#include "../simd/simd.h"
#include <string>
#include <vector>

namespace pyl {

// ---------------- memoryview（本次轮） ----
// C 序（fortran=true 时列主序）拉平为新 Bytes：tobytes/hex 的公共底座。
Bytes *mv_to_bytes_flat(VM &vm, MemView *m, bool fortran) {
    uint64_t total = (uint64_t)m->len * m->itemsize;
    if (total > 0x7FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
    Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
    out->len = (uint32_t)total;
    if (m->len == 0) {
        out->hash = 0;
        return out;
    }
    if ((m->contig & 1) && !fortran) {
        memcpy(out->data, m->data, (size_t)total);
    } else if (m->ndim == 1) {
        for (uint32_t i = 0; i < m->len; i++)
            memcpy(out->data + i * m->itemsize, m->data + mv_strides(m)[0] * (int64_t)i, m->itemsize);
    } else if (!fortran) {
        for (uint32_t i = 0; i < m->len; i++)
            memcpy(out->data + (size_t)i * m->itemsize, mv_flat_addr(m, (int64_t)i), m->itemsize);
    } else {
        // F 序：第 0 维变化最快（列主序）——按各维基数分解线性号
        uint8_t *w = (uint8_t *)out->data;
        for (uint32_t i = 0; i < m->len; i++) {
            uint32_t f = i;
            const uint8_t *p = m->data;
            for (int d = 0; d < m->ndim; d++) {
                int64_t idx = f % mv_shape(m)[d];
                f = (uint32_t)(f / mv_shape(m)[d]);
                p += mv_strides(m)[d] * idx;
            }
            memcpy(w + (size_t)i * m->itemsize, p, m->itemsize);
        }
    }
    out->hash = 0;
    return out;
}
// ND 嵌套 tolist：递归子层与 unpack 只做纯分配（gc_alloc/list_push 扩容不收集；分配失败走抛异常）
static Value mv_tolist_rec(VM &vm, MemView *m, int dim, const uint8_t *base) {
    List *l = pyl_new_list(vm);
    int64_t n = mv_shape(m)[dim];
    bool inner = (dim == m->ndim - 1);
    for (int64_t i = 0; i < n; i++) {
        Value e = inner ? mv_unpack_one(vm, base + mv_strides(m)[dim] * i, m->fmt, m->itemsize)
                        : mv_tolist_rec(vm, m, dim + 1, base + mv_strides(m)[dim] * i);
        list_push(vm, l, e);
    }
    return v_ptrv(l);
}
static Value m_mv_tobytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Root<Value> pm(vm, MSELF);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    bool fortran = false;
    Value ov = VAL_UNDEF;
    bool has_kw_order = false;
    if (KW() && KW()->elive) {
        Value kv;
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "order"), &kv)) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "argument for memoryview.tobytes() given by name and position");
            ov = kv;
            has_kw_order = true;
        }
    }
    if (nargs >= 3)
        pyl_error(vm, EXC_TYPE, "tobytes() takes at most 2 arguments (%d given)", nargs);
    if (nargs >= 2)
        ov = MARG(1); // kw 查询后可重入搬迁：按栈槽重取
    MemView *m = (MemView *)v_ptr(pm.get());
    mv_check_live(vm, m);
    if (nargs >= 2 || has_kw_order) {
        if (v_is_none(ov)) {
            fortran = false;
        } else if (v_is_ptr(ov) && v_ptr(ov)->tt == T_STR) {
            Str *s = (Str *)v_ptr(ov);
            if (s->len != 1 || (s->data[0] != 'C' && s->data[0] != 'F' && s->data[0] != 'A'))
                pyl_error(vm, EXC_VALUE, "order must be 'C', 'F' or 'A'");
            fortran = s->data[0] == 'F';
        } else {
            pyl_error(vm, EXC_TYPE, "tobytes() argument 'order' must be str or None, not %s", pyl_type_name(vm, ov));
        }
    }
    m = (MemView *)v_ptr(pm.get());
    mv_check_live(vm, m);
    return v_ptrv(mv_to_bytes_flat(vm, m, fortran));
}
static Value m_mv_tolist(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    if (m->ndim == 0) // 0 维返回元素本身（CPython 同）
        return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
    return mv_tolist_rec(vm, m, 0, m->data);
}
static Value m_mv_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    if (!m->released) { // 幂等（CPython 同）；归还基对象导出计数
        m->released = 1;
        if (v_is_ptr(m->owner)) {
            GCObject *own = v_ptr(m->owner);
            if (own->tt == T_BYTEARRAY)
                ((ByteArray *)own)->exports--;
            else if (own->tt == T_ARRAY)
                ((Array *)own)->exports--;
        }
        // 清陈旧引用：data 不可再指向基缓冲，owner 清空后 gc_free_memview 也不会二次递减
        m->owner = VAL_NONE;
        m->data = nullptr;
    }
    return VAL_NONE;
}
static Value m_mv_toreadonly(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    // 同几何派生、readonly 置 1（两侧独立可 release——各持一份导出）
    return mv_derive(vm, m, m->data, m->len, 1, mv_shape(m), mv_strides(m));
}
static Value m_mv_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    return MSELF;
}
static Value m_mv_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_mv_release(vm, args_base, nargs, Handle<Dict>());
}
// 显式 dunder 属性访问的包装（m.__len__ 等；协议运算走 object.cpp 咽喉点不经方法表）
static Value m_mv_dunder_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    return pyl_int(vm, (int64_t)pyl_len(vm, MSELF));
}
static Value m_mv_dunder_getitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "__getitem__");
    return pyl_getitem(vm, MSELF, MARG(1));
}
static Value m_mv_dunder_setitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "__setitem__");
    pyl_setitem(vm, MSELF, MARG(1), MARG(2));
    return VAL_NONE;
}
static Value m_mv_dunder_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    return pyl_getiter(vm, MSELF);
}
static Value m_mv_dunder_eq(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "__eq__");
    return pyl_eq(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
static Value m_mv_dunder_ne(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "__ne__");
    return pyl_ne(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
static Value m_mv_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "count");
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    if (m->ndim == 0)
        pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory"); // iter 同款
    if (m->ndim > 1)
        pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
    uint32_t hit = 0;
    for (uint32_t i = 0; i < ((MemView *)v_ptr(MSELF))->len; i++) {
        // pyl_eq 可跑用户 __eq__（搬迁 self 与 ARG(1)）：每轮从 MSELF/实参槽重取
        m = (MemView *)v_ptr(MSELF);
        Value e = mv_unpack_one(vm, mv_elem1(m, (int64_t)i), m->fmt, m->itemsize);
        if (pyl_eq(vm, e, MARG(1)))
            hit++;
        // __eq__ 重入可 release 本视图（data 已置空）——下轮先验活再取元素（悬垂读防线）
        mv_check_live(vm, (MemView *)v_ptr(MSELF));
    }
    return pyl_int(vm, hit);
}
static Value m_mv_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "index");
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    if (m->ndim == 0)
        pyl_error(vm, EXC_TYPE, "invalid lookup on 0-dim memory"); // CPython 专款
    if (m->ndim > 1)
        pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional lookup is not implemented");
    int64_t st = 0, en = (int64_t)m->len;
    if (nargs >= 3) { // start（nargs 含 self：2=仅 value、3=value+start、4=+stop）
        if (!v_as_int64(vm, MARG(2), &st))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers");
        m = (MemView *)v_ptr(MSELF); // __index__ 回调可能搬迁 self
        if (st < 0)
            st += (int64_t)m->len;
        if (st < 0)
            st = 0;
        if (st > (int64_t)m->len)
            st = (int64_t)m->len;
        en = (int64_t)m->len;
    }
    if (nargs >= 4) {
        if (!v_as_int64(vm, MARG(3), &en))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers");
        m = (MemView *)v_ptr(MSELF);
        if (en < 0)
            en += (int64_t)m->len;
        if (en < 0)
            en = 0;
        if (en > (int64_t)m->len)
            en = (int64_t)m->len;
    }
    for (int64_t i = st; i < en; i++) {
        // 同 m_mv_count：pyl_eq 可搬迁 self/ARG(1)，每轮重取
        m = (MemView *)v_ptr(MSELF);
        Value e = mv_unpack_one(vm, mv_elem1(m, i), m->fmt, m->itemsize);
        if (pyl_eq(vm, e, MARG(1)))
            return pyl_int(vm, i);
        mv_check_live(vm, (MemView *)v_ptr(MSELF)); // 同 m_mv_count：重入释放后下轮先验活
    }
    pyl_error(vm, EXC_VALUE, "memoryview.index(x): x not found");
}
// hex(sep=None, bytes_per_sep=1)：非连续先 C 序拉平（CPython 同）
static Value m_mv_hex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    int64_t bps = 1;
    if (nargs >= 3 && !v_as_int64(vm, MARG(2), &bps))
        pyl_error(vm, EXC_TYPE, "bytes_per_sep must be an integer");
    m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    Value sepv = VAL_UNDEF;
    if (nargs >= 2)
        sepv = MARG(1);
    int sep = -1;
    if (!v_is_none(sepv) && sepv != VAL_UNDEF) {
        if (v_is_ptr(sepv) && v_ptr(sepv)->tt == T_STR) {
            Str *s = (Str *)v_ptr(sepv);
            if (s->len != 1)
                pyl_error(vm, EXC_VALUE, "sep must be length 1.");
            if ((uint8_t)s->data[0] > 127)
                pyl_error(vm, EXC_VALUE, "sep must be ASCII.");
            sep = (uint8_t)s->data[0];
        } else if (v_is_ptr(sepv) && v_ptr(sepv)->tt == T_BYTES) {
            Bytes *s = (Bytes *)v_ptr(sepv);
            if (s->len != 1)
                pyl_error(vm, EXC_VALUE, "sep must be length 1.");
            if ((uint8_t)s->data[0] > 127)
                pyl_error(vm, EXC_VALUE, "sep must be ASCII.");
            sep = (uint8_t)s->data[0];
        } else {
            pyl_error(vm, EXC_TYPE, "sep must be str or bytes.");
        }
    }
    Bytes *flat = mv_to_bytes_flat(vm, m, false);
    // flat 持有期间只有 StrBuf 扩容（纯分配，失败异常）——无收集点，无需 pin（R14 核实）
    const char *H = PYL_HEX_LC;
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    uint32_t n = flat->len;
    for (uint32_t i = 0; i < n; i++) {
        // sep 在字节 i 之前输出 = "i-1 之后的组边界"。
        if (sep >= 0 && i > 0 && bps != 0) {
            uint64_t a = bps < 0 ? (uint64_t)(-(bps + 1)) + 1 : (uint64_t)bps; // INT64_MIN 取负是 UB
            if (a < n) {
                bool boundary = bps > 0 ? ((uint64_t)(n - i) % a == 0) : ((uint64_t)i % a == 0);
                if (boundary)
                    sb.putc1(vm, (char)sep);
            }
        }
        uint8_t d = (uint8_t)flat->data[i];
        sb.putc1(vm, H[d >> 4]);
        sb.putc1(vm, H[d & 15]);
    }
    return v_ptrv(sb.finish(vm, false));
}
// cast(format[, shape])：新视图共享基（self 不动）。
static Value m_mv_cast(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    // self/kw 均可能是可搬对象；下方解析 format/shape 的 v_as_int64 可跑用户 __index__，
    // 触发搬迁 GC。先钉住，保证裸指针在整段解析期间稳定。
    Root<Value> pm(vm, MSELF);
    Root<Value> pkw(vm, kw.value());
    // 关键字 dict 查询自身可重入（__hash__/__eq__）：查询后再从栈槽/关键字值取形参。
    Value shp = VAL_UNDEF;
    bool shp_from_kw = false;
    if (kw && kw->elive) {
        Value kv;
        if (dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "shape"), &kv)) {
            if (nargs >= 3)
                pyl_error(vm, EXC_TYPE, "argument for memoryview.cast() given by name and position");
            shp = kv;
            shp_from_kw = true;
        }
    }
    Value fv = nargs >= 2 ? MARG(1) : VAL_UNDEF;
    if (!shp_from_kw && nargs >= 3)
        shp = MARG(2);
    m = (MemView *)v_ptr(pm.get()); // kw 查询可重入搬迁：重取视图指针
    if (fv == VAL_UNDEF)
        pyl_error(vm, EXC_TYPE, "cast() missing required argument 'format' (pos 1)");
    // 格式串：str；剥离一个前导 '@'；余下须单字符原生码
    if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "cast() argument 'format' must be str, not %s", pyl_type_name(vm, fv));
    Str *fs = (Str *)v_ptr(fv);
    bool at = false;
    const char *fp = fs->data;
    uint32_t fl = fs->len;
    if (fl && fp[0] == '@') {
        at = true;
        fp++;
        fl--;
    }
    if (fl != 1 || !mv_itemsize_of((uint8_t)fp[0]))
        pyl_error(vm, EXC_VALUE,
                  "memoryview: destination format must be a native format prefixed with an optional '@'");
    uint8_t dfmt = (uint8_t)fp[0];
    uint32_t ditem = mv_itemsize_of(dfmt);
    // C 连续限定
    if (!(m->contig & 1))
        pyl_error(vm, EXC_TYPE, "memoryview: casts are restricted to C-contiguous views");
    // byte↔byte 规则：两侧均非字节格式 → TypeError
    bool src_byte = m->fmt == 'b' || m->fmt == 'B' || m->fmt == 'c';
    bool dst_byte = dfmt == 'b' || dfmt == 'B' || dfmt == 'c';
    if (!src_byte && !dst_byte)
        pyl_error(vm, EXC_TYPE, "memoryview: cannot cast between two non-byte formats");
    uint64_t nbytes = (uint64_t)m->len * m->itemsize;
    if (nbytes > 0x7FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
    int64_t shape64[64], strides64[64];
    uint8_t ndim;
    uint32_t dlen;
    if (v_is_none(shp) || shp == VAL_UNDEF) {
        // 无 shape → 1 维（源可任意维；CPython cast_to_1D：源零维/空一维放行）
        if (nbytes % ditem)
            pyl_error(vm, EXC_TYPE, "memoryview: length is not a multiple of itemsize");
        ndim = 1;
        dlen = (uint32_t)(nbytes / ditem);
        shape64[0] = dlen;
        strides64[0] = ditem;
    } else {
        if (!(v_is_ptr(shp) && (v_ptr(shp)->tt == T_LIST || v_ptr(shp)->tt == T_TUPLE)))
            pyl_error(vm, EXC_TYPE, "shape must be a list or a tuple");
        // shape 自身也可搬：__index__/__hash__ 重入前先钉住，后续 items 访问一律从根槽重取。
        Root<Value> pshp(vm, shp);
        const bool shp_list = v_ptr(pshp.get())->tt == T_LIST;
        const uint32_t nsh = shp_list ? ((List *)v_ptr(pshp.get()))->size : ((Tuple *)v_ptr(pshp.get()))->len;
        if (nsh > 64)
            pyl_error(vm, EXC_VALUE, "memoryview: number of dimensions must not exceed 64");
        if (m->ndim != 1 && nsh != 1)
            pyl_error(vm, EXC_TYPE, "memoryview: cast must be 1D -> ND or ND -> 1D");
        // 单遍解析：__index__ 只调用一次/元素（第二遍会再次重入并可能改写 shape）。
        uint64_t prod = 1;
        for (uint32_t i = 0; i < nsh; i++) {
            // __index__ 可重入并缩容 list（tuple 不可变）：每轮按当前长度校验。
            Value shpv = pshp.get();
            const uint32_t cur_n = shp_list ? ((List *)v_ptr(shpv))->size : ((Tuple *)v_ptr(shpv))->len;
            if (cur_n != nsh)
                pyl_error(vm, EXC_VALUE, "memoryview.cast(): shape changed size during cast");
            Value e = shp_list ? ((List *)v_ptr(shpv))->items[i] : ((Tuple *)v_ptr(shpv))->items[i];
            int64_t v;
            if (!v_as_int64(vm, e, &v))
                pyl_error(vm, EXC_TYPE, "memoryview.cast(): elements of shape must be integers");
            if (v <= 0)
                pyl_error(vm, EXC_VALUE, "memoryview.cast(): elements of shape must be integers > 0");
            if (prod > (uint64_t)INT64_MAX / (uint64_t)v)
                pyl_error(vm, EXC_VALUE, "memoryview.cast(): product(shape) > SSIZE_MAX");
            prod *= (uint64_t)v;
            if (prod > 0x7FFFFFFFull)
                pyl_error(vm, EXC_OVERFLOW, "memoryview.cast(): product(shape) too large");
            shape64[i] = v;
        }
        // 除法式等值判定（乘法式在 prod 边界仍可回绕）
        if (nbytes % ditem != 0 || nbytes / ditem != prod)
            pyl_error(vm, EXC_TYPE, "memoryview: product(shape) * itemsize != buffer size");
        ndim = nsh ? (uint8_t)nsh : 0;
        if (nsh == 0) { // [] → 0 维（len 元素数=1）
            dlen = 1;
            strides64[0] = 0;
        } else {
            dlen = (uint32_t)prod;
            int64_t st = (int64_t)ditem;
            for (int i = (int)nsh - 1; i >= 0; i--) { // C 连续 strides
                strides64[i] = st;
                st *= shape64[i];
            }
        }
    }
    // 上方 __index__/__hash__ 重入可 release 本视图（data 置空）：建结果前重取并验活。
    m = (MemView *)v_ptr(pm.get());
    mv_check_live(vm, m);
    // 建结果视图（ndim 可能变——内联构造，不用 mv_derive）
    MemView *r = (MemView *)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t) * ndim);
    // H-37：Queue 槽视图派生链指向父视图（父 release 后整链失效）
    bool chain = v_is_ptr(m->owner) &&
                 (v_ptr(m->owner)->tt == T_MEMVIEW ||
                  (v_ptr(m->owner)->tt == T_SHARED && ((SharedObj *)v_ptr(m->owner))->kind == SHARED_KIND_QUEUE));
    r->owner = chain ? v_ptrv(m) : m->owner;
    // OLD 视图出生（GCS_SWEEP/禁搬窗）→ 幼年 owner 须入记忆集（审计-11 C2）
    gc_barrier(vm, (GCObject *)r, r->owner);
    r->data = m->data;
    r->hash = 0;
    r->len = dlen;
    r->itemsize = ditem;
    r->ndim = ndim;
    r->fmt = dfmt;
    r->at_prefix = at ? 1 : 0;
    r->readonly = m->readonly;
    r->released = 0;
    r->hash_ok = 0;
    r->contig = ndim == 0 ? (uint8_t)(1 | 2 | 4) : mv_contig_of(ndim, ditem, shape64, strides64);
    if (ndim > 0) {
        memcpy(mv_shape(r), shape64, sizeof(int64_t) * ndim);
        memcpy(mv_strides(r), strides64, sizeof(int64_t) * ndim);
    }
    if (v_is_ptr(m->owner)) {
        GCObject *own = v_ptr(m->owner);
        if (own->tt == T_BYTEARRAY)
            ((ByteArray *)own)->exports++;
        else if (own->tt == T_ARRAY)
            ((Array *)own)->exports++;
    }
    return v_ptrv(r);
}

// ---------------- file ----
static File *as_file(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_FILE))
        pyl_error(vm, EXC_TYPE, "expected file object, got '%s'", pyl_type_name(vm, v));
    return (File *)v_ptr(v);
}
static void file_check_open(VM &vm, File *f) {
    if (f->closed || !file_stream(vm, f))
        pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
}
// 可读性判定与 readable() 同口径；写only 文件读取须报错而非读到实现定义结果（审计-11 L6）
static bool file_is_readable(File *f) {
    return f->std == 3 || (f->mode_s && f->mode_s->len > 0 && f->mode_s->data[0] == 'r') ||
           (f->mode_s && memchr(f->mode_s->data, '+', f->mode_s->len));
}
static void file_check_readable(VM &vm, File *f) {
    file_check_open(vm, f);
    if (!file_is_readable(f))
        pyl_error(vm, EXC_IO, "not readable");
}
// 写路径统一检查：短写/ferror 必须报 OSError，不能静默丢数据（M34）
static size_t file_write_checked(VM &vm, FILE *fp, const void *p, size_t n) {
    size_t w = fwrite(p, 1, n, fp);
    if (w != n || ferror(fp)) {
        clearerr(fp);
        pyl_error(vm, EXC_IO, "write failed");
    }
    return w;
}
static int file_seek64(FILE *fp, int64_t off, int whence);
static int64_t file_tell64(FILE *fp);

static Value m_file_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    File *f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    int64_t n = -1;
    if (MNARG(1) && MARG(1) != VAL_NONE && (!v_as_int64(vm, MARG(1), &n) || n < 0))
        pyl_error(vm, EXC_TYPE, "read size must be non-negative int");
    f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    char buf[8192];
    FILE *fp = file_stream(vm, f);
    if (f->rbuf_on && f->rbuf_pos < f->rbuf_len) {
        uint32_t take = f->rbuf_len - f->rbuf_pos;
        if (n >= 0 && take > (uint64_t)n)
            take = (uint32_t)n;
        sb.put(vm, f->rbuf + f->rbuf_pos, take);
        f->rbuf_pos += take;
        if (n >= 0)
            n -= (int64_t)take;
    }
    // 常规可寻址文件：先探测剩余字节数，二进制全量读直填 Bytes（免 StrBuf 增长与二次拷贝），
    // 文本读按上界预留 StrBuf 容量（避免多轮 realloc）。
    int64_t fsize = -1;
    if (!f->std && n < 0) {
        int64_t cur = file_tell64(fp);
        if (cur >= 0 && file_seek64(fp, 0, SEEK_END) == 0) {
            int64_t end = file_tell64(fp);
            if (end >= cur && file_seek64(fp, cur, SEEK_SET) == 0) {
                fsize = end - cur;
            } else {
                (void)file_seek64(fp, cur, SEEK_SET);
                clearerr(fp);
            }
        } else {
            clearerr(fp);
        }
    }
    if (n < 0 && f->binary && fsize >= 0 && sb.len == 0 && (uint64_t)fsize <= 0x7FFFFFFFull) {
        uint32_t want = (uint32_t)fsize;
        Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + want);
        b->hash = 0;
        b->len = 0;
        uint32_t got = 0;
        while (got < want) {
            size_t r = fread(b->data + got, 1, want - got, fp);
            if (r == 0)
                break;
            got += (uint32_t)r;
        }
        if (ferror(fp)) {
            clearerr(fp);
            pyl_error(vm, EXC_IO, "read failed");
        }
        b->len = got;
        return v_ptrv(b);
    }
    // 文本默认 UTF-8（open 把 'utf-8' 归一为 enc=null）或显式 UTF-8 别名：全量直读进 Str，
    // 省 StrBuf 二次拷贝；默认路径保持原有不校验/容错口径，显式 UTF-8 非法时回退 codec。
    const bool text_utf8_default = !f->binary && f->enc == nullptr;
    const bool text_utf8_enc = !f->binary && f->enc && pyl_enc_is_utf8(f->enc);
    if (n < 0 && (text_utf8_default || text_utf8_enc) && fsize >= 0 && (uint64_t)fsize <= 0x7FFFFFFFull &&
        sb.len == 0) {
        uint32_t want = (uint32_t)fsize;
        Str *s = pyl_str_alloc(vm, want, true);
        uint32_t got = 0;
        while (got < want) {
            size_t r = fread(s->data + got, 1, want - got, fp);
            if (r == 0)
                break;
            got += (uint32_t)r;
        }
        if (ferror(fp)) {
            clearerr(fp);
            pyl_error(vm, EXC_IO, "read failed");
        }
        bool ascii = str_bytes_are_ascii(s->data, got);
        if (got != want) { // 短读：码点槽需按实际 len 重新置 0（分配时清零位置按 want 计）
            uint32_t zero = 0;
            memcpy(s->data + got + 1, &zero, sizeof(zero));
        }
        if (text_utf8_default)
            return v_ptrv(pyl_str_finalize(vm, s, got, ascii, 0));
        if (ascii || ::pyl::simd::validate_utf8(s->data, got))
            return v_ptrv(pyl_str_finalize(vm, s, got, ascii, 0));
        return v_ptrv(pyl_codec_decode(vm, (const uint8_t *)s->data, got, f->enc, f->errs));
    }
    if (n < 0 && fsize > 0 && (uint64_t)fsize <= 0x7FFFFFFFull)
        sb.need(vm, (uint32_t)fsize);
    if (n < 0) { // 全量
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), fp)) > 0)
            sb.put(vm, buf, (uint32_t)r);
    } else {
        while (n > 0) {
            size_t want = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf);
            size_t r = fread(buf, 1, want, fp);
            if (r == 0)
                break;
            sb.put(vm, buf, (uint32_t)r);
            n -= (int64_t)r;
        }
    }
    if (ferror(fp)) {
        clearerr(fp);
        pyl_error(vm, EXC_IO, "read failed");
    }
    if (f->binary) {
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        return v_ptrv(b);
    }
    Str *eff = file_text_encoding(vm, f, fp);
    if (eff) {
        Str *s = pyl_codec_decode(vm, (const uint8_t *)sb.p, sb.len, eff, f->errs);
        sb.free_buf(vm);
        return v_ptrv(s);
    }
    return v_ptrv(sb.finish(vm, false));
}
static Value m_file_readline(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    Value line = file_readline_value(vm, f); // binary → bytes / EOF → UNDEF
    if (line == VAL_UNDEF) {
        if (f->binary)
            return v_ptrv(pyl_new_bytes(vm, "", 0));
        return v_ptrv(pyl_str_new(vm, "", 0, false));
    }
    return line;
}
static Value m_file_readlines(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    List *out = pyl_new_list(vm);
    Value line;
    while ((line = file_readline_value(vm, f)) != VAL_UNDEF)
        list_push(vm, out, line);
    return v_ptrv(out);
}
static int file_seek64(FILE *fp, int64_t off, int whence);
// 写/截断前丢弃预读缓冲，并把底层流位置退回到逻辑位置（r+ 读写交错正确性）。
static void file_rbuf_sync(File *f, FILE *fp) {
    if (!f->rbuf_on || f->rbuf_len <= f->rbuf_pos)
        return;
    int64_t pending = (int64_t)(f->rbuf_len - f->rbuf_pos);
    f->rbuf_len = f->rbuf_pos = 0;
    (void)file_seek64(fp, -pending, SEEK_CUR);
}
static Value m_file_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "write");
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    if (!f->writable)
        pyl_error(vm, EXC_IO, "file not writable");
    Value dv = MARG(1);
    FILE *fp = file_stream(vm, f);
    file_rbuf_sync(f, fp); // 读预读残留会让写入落在逻辑位置之后
    if (v_is_byteslike(dv)) {
        size_t w = file_write_checked(vm, fp, v_bl_data(dv), v_bl_len(dv));
        return pyl_int(vm, (int64_t)w);
    }
    {
        const uint8_t *p = nullptr; // R12
        uint32_t n;
        if (pyl_buffer_view(vm, dv, &p, &n)) {
            size_t w = file_write_checked(vm, fp, p, n);
            return pyl_int(vm, (int64_t)w);
        }
    }
    Str *s = pyl_strvalue(vm, dv);
    f = as_file(vm, MSELF); // __str__ 可重入搬迁：重取当前 self
    file_check_open(vm, f);
    fp = file_stream(vm, f);
    file_rbuf_sync(f, fp); // __str__ 重入期间文件可能被 seek/read，重新同步一次
    Str *eff = file_text_encoding(vm, f, fp);
    if (eff) {
        // UTF-8/ASCII(纯 ASCII 源) 直写：str 内部即目标字节，免整串 Bytes 拷贝；
        // 其它编码/错误处理仍走 codec。
        if (pyl_enc_is_utf8(eff) ||
            (pyl_enc_is_ascii(eff) && (s->h.marked & GC_ASCII))) {
            size_t w = file_write_checked(vm, fp, s->data, s->len);
            return pyl_int(vm, (int64_t)w);
        }
        // 构造窗：__str__ 产物 s 无根跨 encode 分配窗——钉住
        Bytes *b = pyl_codec_encode(vm, s, eff, f->errs); // 建议整文件单次 write，文档化差异
        size_t w2 = file_write_checked(vm, fp, b->data, b->len);
        return pyl_int(vm, (int64_t)w2);
    }
    size_t w = file_write_checked(vm, fp, s->data, s->len);
    return pyl_int(vm, (int64_t)w);
}
static Value m_file_writelines(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "writelines");
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    if (!f->writable)
        pyl_error(vm, EXC_IO, "file not writable");
    // 常见形态 list/tuple[str] + UTF-8/纯 ASCII：一次批量编码进连续缓冲再单次 fwrite，
    // 免逐行 pyl_codec_encode 临时 Bytes 与逐行 fwrite。
    Str *fenc = file_text_encoding(vm, f, file_stream(vm, f));
    if (!f->binary &&
        (!fenc || pyl_enc_is_utf8(fenc) || pyl_enc_is_ascii(fenc))) {
        const bool ascii_enc = fenc && pyl_enc_is_ascii(fenc) && !pyl_enc_is_utf8(fenc);
        Value seq = MARG(1);
        if (v_is_ptr(seq) && (v_ptr(seq)->tt == T_LIST || v_ptr(seq)->tt == T_TUPLE)) {
            const bool is_list = v_ptr(seq)->tt == T_LIST;
            uint32_t cnt = is_list ? ((List *)v_ptr(seq))->size : ((Tuple *)v_ptr(seq))->len;
            uint64_t total = 0;
            bool ok = true;
            for (uint32_t i = 0; i < cnt; i++) {
                Value it = is_list ? ((List *)v_ptr(seq))->items[i] : ((Tuple *)v_ptr(seq))->items[i];
                if (!(v_is_ptr(it) && v_ptr(it)->tt == T_STR)) {
                    ok = false;
                    break;
                }
                Str *st = (Str *)v_ptr(it);
                if (ascii_enc && !(st->h.marked & GC_ASCII)) {
                    ok = false;
                    break;
                }
                total += st->len;
                if (total > 0x7FFFFFFFull) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                if (total == 0)
                    return VAL_NONE;
                std::string buf;
                buf.resize((size_t)total);
                char *w = &buf[0];
                for (uint32_t i = 0; i < cnt; i++) {
                    Str *st = (Str *)v_ptr(is_list ? ((List *)v_ptr(seq))->items[i]
                                                   : ((Tuple *)v_ptr(seq))->items[i]);
                    if (st->len) {
                        memcpy(w, st->data, st->len);
                        w += st->len;
                    }
                }
                file_check_open(vm, f);
                FILE *fp = file_stream(vm, f);
                file_rbuf_sync(f, fp);
                file_write_checked(vm, fp, buf.data(), buf.size());
                return VAL_NONE;
            }
        }
    }
    IterGuard ig(vm, MARG(1)); // L3：fresh T_ITER/元素跨 pyl_strvalue（__str__ 重入）双根
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        if (v_is_byteslike(out)) {
            file_check_open(vm, f);
            FILE *fp = file_stream(vm, f);
            file_rbuf_sync(f, fp);
            file_write_checked(vm, fp, v_bl_data(out), v_bl_len(out));
            continue;
        }
        Str *s = pyl_strvalue(vm, out);
        f = as_file(vm, MSELF); // __str__ 可重入搬迁：重取当前 self
        file_check_open(vm, f);
        FILE *fp = file_stream(vm, f);
        file_rbuf_sync(f, fp); // 同 write：__str__ 期间可能发生 seek/read
        Str *eff = file_text_encoding(vm, f, fp);
        if (eff) {
            Bytes *b = pyl_codec_encode(vm, s, eff, f->errs);
            file_write_checked(vm, fp, b->data, b->len);
        } else {
            file_write_checked(vm, fp, s->data, s->len);
        }
    }
    return VAL_NONE;
}
static Value m_file_close(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    if (f->std)
        return VAL_NONE;
    if (!f->closed && f->fp) {
        fclose(f->fp);
        f->fp = nullptr;
        f->closed = 1;
    }
    return VAL_NONE;
}
static Value m_file_flush(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    errno = 0;
    if (fflush(file_stream(vm, f)) != 0) {
        if (errno)
            pyl_os_error(vm, errno);
        pyl_error(vm, EXC_IO, "flush failed");
    }
    return VAL_NONE;
}
// P1：Windows LLP64 的 long 是 32 位
static int file_seek64(FILE *fp, int64_t off, int whence) {
#ifdef _WIN32
    return _fseeki64(fp, off, whence);
#else
    return fseeko(fp, (off_t)off, whence);
#endif
}
static int64_t file_tell64(FILE *fp) {
#ifdef _WIN32
    return _ftelli64(fp);
#else
    return (int64_t)ftello(fp);
#endif
}
static Value m_file_seek(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "seek");
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    int64_t off, whence = 0;
    if (!v_as_int64(vm, MARG(1), &off))
        pyl_error(vm, EXC_TYPE, "seek offset must be int");
    if (MNARG(2) && !v_as_int64(vm, MARG(2), &whence))
        pyl_error(vm, EXC_TYPE, "seek whence must be int");
    if (whence < 0 || whence > 2)
        pyl_error(vm, EXC_VALUE, "invalid whence");
    f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *fp = file_stream(vm, f);
    if (f->rbuf_on) {
        // 软件缓冲协同——SEEK_CUR 须从逻辑位置起算（底层流位置在块读之后，未消费量先行扣减）；SEEK_SET/END
        // 是绝对寻位，直接丢弃缓冲
        if (whence == 1 && f->rbuf_len > f->rbuf_pos)
            off -= (int64_t)(f->rbuf_len - f->rbuf_pos);
        f->rbuf_len = f->rbuf_pos = 0;
    }
    if (file_seek64(fp, off, (int)whence) != 0)
        pyl_os_error(vm, errno);
    return pyl_int(vm, file_tell64(fp));
}
static Value m_file_tell(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    // 软件缓冲里的未消费量不属于逻辑位置（二进制：字节精确）——扣减
    int64_t pending = (f->rbuf_on && f->rbuf_len > f->rbuf_pos) ? (int64_t)(f->rbuf_len - f->rbuf_pos) : 0;
    int64_t pos = file_tell64(file_stream(vm, f));
    if (pos < 0)
        pyl_os_error(vm, errno);
    return pyl_int(vm, pos - pending);
}
static Value m_file_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return MSELF;
}
static Value m_file_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_file_close(vm, args_base, nargs, Handle<Dict>());
}

// ---------------- v0.12：IOBase 方法补全 ----
static Value m_file_fileno(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *s = file_stream(vm, f);
    if (!s)
        pyl_error(vm, EXC_IO, "fileno: no underlying stream");
    return pyl_int(vm, (int64_t)_fileno(s));
}
static Value m_file_readable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return file_is_readable(f) ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_writable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return f->writable ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_seekable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return (f->fp != nullptr) ? VAL_TRUE : VAL_FALSE; // std 流（fp 恒空）不可 seek
}
static Value m_file_isatty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *s = file_stream(vm, f);
    return (s && _isatty(_fileno(s))) ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_truncate(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    if (!f->writable)
        pyl_error(vm, EXC_IO, "truncate: file not writable");
    int64_t sz = 0;
    bool has_sz = false;
    if (MNARG(1) && !v_is_none(MARG(1))) {
        if (!v_as_int64(vm, MARG(1), &sz))
            pyl_error(vm, EXC_TYPE, "truncate size must be int");
        has_sz = true;
    }
    f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *s = file_stream(vm, f);
    if (!s)
        pyl_error(vm, EXC_IO, "truncate: no underlying stream");
    file_rbuf_sync(f, s); // 缺省大小必须取逻辑位置，而非预读后的底层位置
    fflush(s);
    if (!has_sz)
        sz = file_tell64(s); // 缺省=当前位置（64 位：见 file_seek64 注）
    if (sz < 0)
        pyl_error(vm, EXC_VALUE, "negative truncate size");
#ifdef _WIN32
    if (_chsize_s(_fileno(s), sz) != 0)
#else
    if (ftruncate(fileno(s), (off_t)sz) != 0)
#endif
        pyl_os_error(vm, errno);
    return pyl_int(vm, sz);
}

// ---------------- bytes / bytearray ----
// encode/decode 公共取参：encoding/errors 位置 + kw 双通道。输出 Value（调用方须挂根跨编码/解码）。
void codec_args(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, Str *self_name, Value *enc, Value *errs) {
    Root<Value> pkw(vm, kw.value());
    Value self_name_v = v_ptrv(self_name);
    Root<Value> pself_name(RootLocalTag{}, vm, self_name_v);
    auto SELF_NAME = [&]() -> Str * { return (Str *)v_ptr(self_name_v); };
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Value encv = v_ptrv(pyl_str_c(vm, "utf-8"));
    Value errsv = v_ptrv(pyl_str_c(vm, "strict"));
    Root<Value> penc(vm, encv), perrs(vm, errsv);
    Value v;
    if (MNARG(1)) {
        v = MARG(1);
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "%s() encoding must be str", SELF_NAME()->data);
        penc.rebind(v);
    }
    if (MNARG(2)) {
        v = MARG(2);
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "%s() errors must be str", SELF_NAME()->data);
        perrs.rebind(v);
    }
    if (KW()) {
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "encoding"), &v) && !v_is_none(v)) {
            if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "%s() encoding must be str", SELF_NAME()->data);
            penc.rebind(v);
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "errors"), &v) && !v_is_none(v)) {
            if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "%s() errors must be str", SELF_NAME()->data);
            perrs.rebind(v);
        }
    }
    *enc = penc.get();
    *errs = perrs.get();
}
Value m_str_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if ((!kw || !kw->elive) && (nargs == 1 || (nargs == 2 && v_is_ptr(MARG(1)) && v_ptr(MARG(1))->tt == T_STR &&
                                                 pyl_enc_is_utf8((Str *)v_ptr(MARG(1)))))) {
        // s.encode() / s.encode('utf-8')：str 内部即 UTF-8，零转码直出；ASCII 源把标志带给 Bytes
        Str *s = methods_as_str(vm, MSELF, "encode");
        const bool ascii = (s->h.marked & GC_ASCII) != 0;
        Bytes *b = pyl_new_bytes(vm, s->data, s->len);
        if (ascii)
            b->h.marked |= GC_ASCII;
        return v_ptrv(b);
    }
    Value encv, errsv;
    codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "encode"), &encv, &errsv);
    Root<Value> penc(vm, encv), perrs(vm, errsv);
    Value self = MSELF;
    return v_ptrv(
        pyl_codec_encode(vm, methods_as_str(vm, self, "encode"), (Str *)v_ptr(penc.get()), (Str *)v_ptr(perrs.get())));
}
static Value m_bl_decode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const bool utf8_arg = nargs == 2 && v_is_ptr(MARG(1)) && v_ptr(MARG(1))->tt == T_STR &&
                          pyl_enc_is_utf8((Str *)v_ptr(MARG(1)));
    if ((nargs == 1 || utf8_arg) && (!kw || !kw->elive)) {
        Value self = MSELF;
        const uint8_t *p = v_bl_data(self);
        uint32_t n = v_bl_len(self);
        const bool known_ascii = (v_ptr(self)->marked & GC_ASCII) != 0;
        if (known_ascii || str_bytes_are_ascii((const char *)p, n)) {
            if (n > 64) {
                Str *s = pyl_str_alloc(vm, n, false);
                const uint8_t *p2 = v_bl_data(self);
                memcpy(s->data, p2, n);
                return v_ptrv(pyl_str_finalize(vm, s, n, true));
            }
            return v_ptrv(pyl_str_new_ascii(vm, (const char *)p, n));
        }
        if (::pyl::simd::validate_utf8((const char *)p, n)) {
            Str *s = pyl_str_alloc(vm, n, true);
            if (n)
                memcpy(s->data, p, n);
            return v_ptrv(pyl_str_finalize(vm, s, n, false, 0));
        }
        return v_ptrv(pyl_codec_decode(vm, p, n, pyl_str_c(vm, "utf-8"), pyl_str_c(vm, "strict")));
    }
    Value encv, errsv;
    codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "decode"), &encv, &errsv);
    Root<Value> penc(vm, encv), perrs(vm, errsv);
    Value self = MSELF; // bytes|bytearray（方法表分发已保证）
    return v_ptrv(
        pyl_codec_decode(vm, v_bl_data(self), v_bl_len(self), (Str *)v_ptr(penc.get()), (Str *)v_ptr(perrs.get())));
}
static Value m_bl_hex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value self = MSELF;
    uint32_t n = v_bl_len(self);
    if (n > 0x7FFFFFFFu / 2)
        pyl_error(vm, EXC_OVERFLOW, "hex string too large");
    const char *H = PYL_HEX_LC;
    const uint8_t *d = v_bl_data(self);
    Str *out = pyl_str_alloc(vm, n * 2, false); // 十六进制字符全 ASCII
    char *w = out->data;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b = d[i];
        w[2 * i] = H[b >> 4];
        w[2 * i + 1] = H[b & 15];
    }
    return v_ptrv(pyl_str_finalize(vm, out, n * 2, true));
}
// ---- bytes/bytearray find 族：全字节单位，CPython 同义 ----
// 取针：bytes-like → 指针
static void bl_needle(VM &vm, Value v, const char *who, const uint8_t **nd, uint32_t *nlen, uint8_t *one) {
    if (v_is_byteslike(v)) {
        *nd = v_bl_data(v);
        *nlen = v_bl_len(v);
        return;
    }
    {
        const uint8_t *p = nullptr; // R12
        if (pyl_buffer_view(vm, v, &p, nlen)) {
            *nd = p;
            return;
        }
    }
    int64_t b;
    if (!v_as_int64(vm, v, &b))
        pyl_error(vm, EXC_TYPE, "%s: expected bytes-like or int", who);
    if (b < 0 || b > 255)
        pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
    *one = (uint8_t)b;
    *nd = one;
    *nlen = 1;
}
static int64_t bl_find_impl(Value self, const uint8_t *nd, uint32_t nlen, int64_t st, int64_t en, bool rev) {
    if (nlen == 0) {
        if (en < st)
            return -1;
        return rev ? en : st;
    }
    if (en <= st)
        return -1;
    int64_t r = strfind::fastsearch((const char *)v_bl_data(self) + st, en - st, (const char *)nd, (int64_t)nlen,
                                    INT64_MAX, rev ? strfind::FAST_RSEARCH : strfind::FAST_SEARCH);
    return r < 0 ? -1 : r + st;
}
static Value m_bl_find(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "find");
    Value self = MSELF;
    uint8_t one;
    const uint8_t *nd = nullptr;
    uint32_t nlen;
    bl_needle(vm, MARG(1), "find", &nd, &nlen, &one);
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "find", &st, &en);
    return pyl_int(vm, bl_find_impl(self, nd, nlen, st, en, false));
}
static Value m_bl_rfind(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "rfind");
    Value self = MSELF;
    uint8_t one;
    const uint8_t *nd = nullptr;
    uint32_t nlen;
    bl_needle(vm, MARG(1), "rfind", &nd, &nlen, &one);
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "rfind", &st, &en);
    return pyl_int(vm, bl_find_impl(self, nd, nlen, st, en, true));
}
static Value m_bl_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value r = m_bl_find(vm, args_base, nargs, Handle<Dict>());
    if (v_int(r) < 0)
        return pyl_error_soft(vm, EXC_VALUE, "substring not found");
    return r;
}
static Value m_bl_rindex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value r = m_bl_rfind(vm, args_base, nargs, Handle<Dict>());
    if (v_int(r) < 0)
        return pyl_error_soft(vm, EXC_VALUE, "substring not found");
    return r;
}
static Value m_bl_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "count");
    Value self = MSELF;
    uint8_t one;
    const uint8_t *nd = nullptr;
    uint32_t nlen;
    bl_needle(vm, MARG(1), "count", &nd, &nlen, &one);
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "count", &st, &en);
    if (en < st)
        return pyl_int(vm, 0);
    if (nlen == 0)
        return pyl_int(vm, en - st + 1); // CPython：空针=窗内字节数+1
    int64_t r = strfind::fastsearch((const char *)v_bl_data(self) + st, en - st, (const char *)nd, (int64_t)nlen,
                                    INT64_MAX, strfind::FAST_COUNT);
    return pyl_int(vm, r < 0 ? 0 : r);
}
// ---- bytes/bytearray 批量方法族 ----
// 决策表"高频小函数→C++"
static Value bl_ret(VM &vm, Value self, const uint8_t *p, uint32_t n) {
    if (v_ptr(self)->tt == T_BYTEARRAY)
        return v_ptrv(pyl_new_bytearray(vm, p, n));
    return v_ptrv(pyl_new_bytes(vm, p, n));
}
// 段拷入累积缓冲（同 m_ba_extend 快路径：64 位需求量防回绕 + reserve 后取针）
static void bl_push(VM &vm, ByteArray *b, Value v) {
    uint32_t n = v_bl_len(v);
    uint64_t need = (uint64_t)b->size + n;
    if (need > 0x7FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    bytearray_reserve(vm, b, (uint32_t)need);
    if (n)
        memcpy(b->data + b->size, v_bl_data(v), n);
    b->size += n;
}
static Value m_bl_upper(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value self = MSELF;
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    if (v_ptr(self)->tt == T_BYTEARRAY) {
        ByteArray *b = pyl_new_bytearray(vm, d, n);
        uint8_t *p = b->data;
        if (n >= 16) {
            ::pyl::simd::ascii_to_upper((const char *)p, (char *)p, n);
        } else {
            for (uint32_t i = 0; i < n; i++)
                if (p[i] >= 'a' && p[i] <= 'z')
                    p[i] = (uint8_t)(p[i] - 32);
        }
        return v_ptrv(b);
    }
    Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + n);
    out->len = n;
    out->hash = 0;
    d = v_bl_data(MSELF);
    uint8_t *p = (uint8_t *)out->data;
    if (n >= 16) {
        ::pyl::simd::ascii_to_upper((const char *)d, (char *)p, n);
    } else {
        for (uint32_t i = 0; i < n; i++) {
            uint8_t c = d[i];
            p[i] = (c >= 'a' && c <= 'z') ? (uint8_t)(c - 32) : c;
        }
    }
    return v_ptrv(out);
}
static Value m_bl_lower(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value self = MSELF;
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    if (v_ptr(self)->tt == T_BYTEARRAY) {
        ByteArray *b = pyl_new_bytearray(vm, d, n);
        uint8_t *p = b->data;
        if (n >= 16) {
            ::pyl::simd::ascii_to_lower((const char *)p, (char *)p, n);
        } else {
            for (uint32_t i = 0; i < n; i++)
                if (p[i] >= 'A' && p[i] <= 'Z')
                    p[i] = (uint8_t)(p[i] + 32);
        }
        return v_ptrv(b);
    }
    Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + n);
    out->len = n;
    out->hash = 0;
    d = v_bl_data(MSELF);
    uint8_t *p = (uint8_t *)out->data;
    if (n >= 16) {
        ::pyl::simd::ascii_to_lower((const char *)d, (char *)p, n);
    } else {
        for (uint32_t i = 0; i < n; i++) {
            uint8_t c = d[i];
            p[i] = (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32) : c;
        }
    }
    return v_ptrv(out);
}
static Value m_bl_replace(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "replace");
    int64_t count = -1;
    if (MNARG(3) && !v_as_int64(vm, MARG(3), &count))
        pyl_error(vm, EXC_TYPE, "replace count must be int");
    Value self = MSELF;
    uint8_t o1, n1;
    const uint8_t *od = nullptr;
    const uint8_t *nd = nullptr;
    uint32_t olen, nlen;
    bl_needle(vm, MARG(1), "replace", &od, &olen, &o1);
    bl_needle(vm, MARG(2), "replace", &nd, &nlen, &n1);
    bool self_is_ba = v_ptr(self)->tt == T_BYTEARRAY;
    const uint8_t *sd = v_bl_data(self); // self 栈根；下面无用户代码（_replace 参数已取完）
    uint32_t sl = v_bl_len(self);
    Bytes *outb = nullptr;
    ByteArray *ba = nullptr;
    auto alloc_out = [&](uint32_t total) -> uint8_t * {
        if (self_is_ba) {
            ba = pyl_new_bytearray(vm, nullptr, 0);
            if (total)
                bytearray_reserve(vm, ba, total);
            ba->size = total;
            return ba->data;
        }
        outb = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
        outb->len = total;
        outb->hash = 0;
        return (uint8_t *)outb->data;
    };
    auto ret = [&]() -> Value { return self_is_ba ? v_ptrv(ba) : v_ptrv(outb); };
    if (olen == 0) {
        // 空旧串（CPython 语义）：每字节前插入 to、末尾再补一次（受 count 限制）
        uint64_t ins = count < 0 ? (uint64_t)sl + 1
                                 : (count == 0 ? 0
                                               : ((uint64_t)count < (uint64_t)sl + 1 ? (uint64_t)count
                                                                                     : (uint64_t)sl + 1));
        uint64_t total = (uint64_t)sl + ins * (uint64_t)nlen;
        if (total > 0x7FFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
        uint8_t *dst = alloc_out((uint32_t)total);
        uint32_t w = 0;
        for (uint32_t k = 0; k < sl; k++) {
            if (ins) {
                if (nlen)
                    memcpy(dst + w, nd, nlen);
                w += nlen;
                ins--;
            }
            dst[w++] = sd[k];
        }
        while (ins) {
            if (nlen)
                memcpy(dst + w, nd, nlen);
            w += nlen;
            ins--;
        }
        return ret();
    }
    if (olen == nlen) { // 等长：拷贝一次后在副本上原位替换（命中扫描只跑一遍）
        uint8_t *dst = alloc_out(sl);
        if (sl)
            memcpy(dst, sd, sl);
        if (count != 0 && sl >= olen) {
            uint32_t pos = 0;
            int64_t done = 0;
            while (pos <= sl) {
                int64_t hit = strfind::fastsearch((const char *)dst + pos, (int64_t)sl - (int64_t)pos,
                                                  (const char *)od, (int64_t)olen, INT64_MAX, strfind::FAST_SEARCH);
                if (hit < 0)
                    break;
                uint32_t h = (uint32_t)hit;
                memcpy(dst + pos + h, nd, nlen);
                pos += h + olen;
                done++;
                if (count > 0 && done >= count)
                    break;
            }
        }
        return ret();
    }
    // 长度变化：先扫一遍计命中数并求总长（受 count 限制），再一次分配后第二遍填段
    uint64_t total = sl;
    uint32_t hits = 0;
    if (count != 0) {
        uint32_t pos = 0;
        int64_t done = 0;
        while (pos <= sl) {
            int64_t hit = strfind::fastsearch((const char *)sd + pos, (int64_t)sl - (int64_t)pos, (const char *)od,
                                              (int64_t)olen, INT64_MAX, strfind::FAST_SEARCH);
            if (hit < 0)
                break;
            if (nlen >= olen) {
                total += (uint64_t)(nlen - olen);
                if (total > 0x7FFFFFFFull)
                    pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
            } else {
                total -= (uint64_t)(olen - nlen);
            }
            hits++;
            done++;
            pos += (uint32_t)hit + olen;
            if (count > 0 && done >= count)
                break;
        }
    }
    uint8_t *dst = alloc_out((uint32_t)total);
    uint32_t w = 0, pos = 0;
    if (hits) {
        for (uint32_t j = 0; j < hits; j++) {
            int64_t hit = strfind::fastsearch((const char *)sd + pos, (int64_t)sl - (int64_t)pos, (const char *)od,
                                              (int64_t)olen, INT64_MAX, strfind::FAST_SEARCH);
            if (hit < 0)
                break;
            uint32_t h = (uint32_t)hit;
            if (h) {
                memcpy(dst + w, sd + pos, h);
                w += h;
            }
            if (nlen) {
                memcpy(dst + w, nd, nlen);
                w += nlen;
            }
            pos += h + olen;
        }
    }
    if (pos < sl) {
        memcpy(dst + w, sd + pos, sl - pos);
        w += sl - pos;
    }
    (void)w;
    return ret();
}
static Value m_bl_join(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "join");
    (void)nargs;
    Value self = MSELF;
    bool self_is_ba = v_ptr(self)->tt == T_BYTEARRAY; // 类型不变；先取，循环后不再解引用裸 self
    Value seq = MARG(1);
    if (v_is_ptr(seq) && (v_ptr(seq)->tt == T_LIST || v_ptr(seq)->tt == T_TUPLE)) {
        // list/tuple 直接快路径：校验 + 求总长 + 一次分配结果，免 parts 列表拷贝与 bytearray→bytes 二次拷贝
        auto seq_len = [&]() -> uint32_t {
            GCObject *o = v_ptr(seq);
            return o->tt == T_LIST ? ((List *)o)->size : ((Tuple *)o)->len;
        };
        auto seq_at = [&](uint32_t i) -> Value {
            GCObject *o = v_ptr(seq);
            return o->tt == T_LIST ? ((List *)o)->items[i] : ((Tuple *)o)->items[i];
        };
        uint32_t seqlen = seq_len();
        if (seqlen == 0) {
            if (self_is_ba)
                return v_ptrv(pyl_new_bytearray(vm, nullptr, 0));
            return v_ptrv(pyl_new_bytes(vm, nullptr, 0));
        }
        if (!self_is_ba && seqlen == 1) {
            Value it = seq_at(0);
            if (v_is_ptr(it) && v_ptr(it)->tt == T_BYTES)
                return it; // CPython：单元素且为精确 bytes 时返回原对象
        }
        uint32_t sep_len = v_bl_len(self);
        const uint8_t *sep_data = sep_len ? v_bl_data(self) : nullptr;
        uint64_t total = 0;
        for (uint32_t j = 0; j < seqlen; j++) {
            Value it = seq_at(j);
            if (!v_is_byteslike(it))
                pyl_error(vm, EXC_TYPE, "sequence item %u: expected a bytes-like object, %s found", j,
                          pyl_type_name(vm, it));
            if (j && sep_len) {
                total += sep_len;
                if (total > 0x7FFFFFFFull)
                    pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
            }
            total += v_bl_len(it);
            if (total > 0x7FFFFFFFull)
                pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
        }
        uint32_t total32 = (uint32_t)total;
        if (self_is_ba) {
            ByteArray *b = pyl_new_bytearray(vm, nullptr, 0);
            if (total32)
                bytearray_reserve(vm, b, total32);
            uint32_t w = 0;
            for (uint32_t j = 0; j < seqlen; j++) {
                if (j && sep_len) {
                    memcpy(b->data + w, sep_data, sep_len);
                    w += sep_len;
                }
                Value it = seq_at(j);
                uint32_t n = v_bl_len(it);
                if (n)
                    memcpy(b->data + w, v_bl_data(it), n);
                w += n;
            }
            b->size = w;
            return v_ptrv(b);
        }
        Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + total32);
        out->len = total32;
        out->hash = 0;
        uint32_t w = 0;
        for (uint32_t j = 0; j < seqlen; j++) {
            if (j && sep_len) {
                memcpy(out->data + w, sep_data, sep_len);
                w += sep_len;
            }
            Value it = seq_at(j);
            uint32_t n = v_bl_len(it);
            if (n)
                memcpy(out->data + w, v_bl_data(it), n);
            w += n;
        }
        return v_ptrv(out);
    }
    Root<Bytes> sep(vm, pyl_new_bytes(vm, v_bl_data(self), v_bl_len(self)));
    IterGuard ig(vm, seq); // 迭代器+元素双根（生成器源跨 resume）
    Root<List> parts(vm, pyl_new_list(vm));
    uint32_t idx = 0;
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        if (!v_is_byteslike(out))
            pyl_error(vm, EXC_TYPE, "sequence item %u: expected a bytes-like object, %s found", idx,
                      pyl_type_name(vm, out));
        list_push(vm, parts, out); // bytes-like 元素入根表（旧版靠 ig 持当前元素）
        idx++;
    }
    if (!self_is_ba && parts->size == 1) {
        Value it = parts->items[0];
        if (v_is_ptr(it) && v_ptr(it)->tt == T_BYTES)
            return it; // 同 list/tuple 快路径：单元素精确 bytes 返回原对象
    }
    uint32_t sep_len = sep->len;
    uint64_t total = 0;
    for (uint32_t i = 0; i < parts->size; i++) {
        if (i && sep_len) {
            total += sep_len;
            if (total > 0x7FFFFFFFull)
                pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
        }
        total += v_bl_len(parts->items[i]);
        if (total > 0x7FFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    }
    uint32_t total32 = (uint32_t)total;
    if (self_is_ba) {
        ByteArray *b = pyl_new_bytearray(vm, nullptr, 0);
        if (total32)
            bytearray_reserve(vm, b, total32);
        uint32_t w = 0;
        for (uint32_t i = 0; i < parts->size; i++) {
            if (i && sep_len) {
                memcpy(b->data + w, sep->data, sep_len);
                w += sep_len;
            }
            Value pv = parts->items[i];
            uint32_t n = v_bl_len(pv);
            if (n)
                memcpy(b->data + w, v_bl_data(pv), n);
            w += n;
        }
        b->size = w;
        return v_ptrv(b);
    }
    Bytes *outb = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + total32);
    outb->len = total32;
    outb->hash = 0;
    uint32_t w = 0;
    for (uint32_t i = 0; i < parts->size; i++) {
        if (i && sep_len) {
            memcpy(outb->data + w, sep->data, sep_len);
            w += sep_len;
        }
        Value pv = parts->items[i];
        uint32_t n = v_bl_len(pv);
        if (n)
            memcpy(outb->data + w, v_bl_data(pv), n);
        w += n;
    }
    return v_ptrv(outb);
}
// 前缀/后缀判定（byte 单位窗；元素须 bytes 族——int/memoryview 不收，异于 find 族）
static bool bl_prefix_match(Value self, Value pfx, bool front, int64_t st, int64_t en) {
    if (!v_is_byteslike(pfx))
        return false; // 类型校验由调用方先行
    uint32_t pl = v_bl_len(pfx);
    if ((int64_t)pl > en - st)
        return false;
    const uint8_t *sd = v_bl_data(self);
    return front ? memcmp(sd + st, v_bl_data(pfx), pl) == 0 : memcmp(sd + en - pl, v_bl_data(pfx), pl) == 0;
}
static Value bl_startswith_impl(VM &vm, uint32_t args_base, int nargs, bool front) {
    const char *who = front ? "startswith" : "endswith";
    MNEED(1, who);
    Value self = MSELF;
    Value a = MARG(1);
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), who, &st, &en);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
        Tuple *tp = (Tuple *)v_ptr(a);
        for (uint32_t i = 0; i < tp->len; i++) {
            if (!v_is_byteslike(tp->items[i]))
                pyl_error(vm, EXC_TYPE, "%s first arg must be bytes or a tuple of bytes, not %s", who,
                          pyl_type_name(vm, tp->items[i]));
            if (bl_prefix_match(self, tp->items[i], front, st, en))
                return VAL_TRUE;
        }
        return VAL_FALSE;
    }
    if (!v_is_byteslike(a))
        pyl_error(vm, EXC_TYPE, "%s first arg must be bytes or a tuple of bytes, not %s", who, pyl_type_name(vm, a));
    return bl_prefix_match(self, a, front, st, en) ? VAL_TRUE : VAL_FALSE;
}
static Value m_bl_startswith(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return bl_startswith_impl(vm, args_base, nargs, true);
}
static Value m_bl_endswith(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return bl_startswith_impl(vm, args_base, nargs, false);
}
static Value m_bl_splitlines(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value self = MSELF;
    Root<Value> lpself(RootLocalTag{}, vm, self); // bytearray 可搬：__bool__ 里可能被搬走（不只是缓冲搬迁）
    // 先求 keep：__bool__ 是脚本，可能 extend/缩容同一 bytearray 使缓冲搬迁；
    // 在它之后再取 data/len，避免用旧指针/旧长度读已释放缓冲。
    bool keep = MNARG(1) && pyl_truthy(vm, MARG(1));
    const uint8_t *d = v_bl_data(self);
    uint32_t len = v_bl_len(self);
    Root<List> out(vm, pyl_new_list(vm));
    uint32_t start = 0, i = 0;
    while (i < len) {
        uint8_t c = d[i];
        if (c != '\r' && c != '\n') {
            i++;
            continue;
        }
        uint32_t end = i;
        uint32_t next = i + 1;
        if (c == '\r' && next < len && d[next] == '\n')
            next++;
        if (keep) {
            // keepends：两段拼一行。用 GC 登记的 StrBuf（SbGuard 兜异常），避免 vector 在
            // list_push/bl_ret 的 OOM 长跳路径上泄漏。
            StrBuf sb;
            sb.init();
            SbGuard sbg(vm, sb);
            sb.put(vm, (const char *)d + start, end - start);
            sb.put(vm, (const char *)d + i, next - i); // 原行终止符（CRLF 两字节）
            list_push(vm, out, bl_ret(vm, self, (const uint8_t *)sb.p, sb.len));
        } else {
            list_push(vm, out, bl_ret(vm, self, d + start, end - start));
        }
        start = next;
        i = next;
    }
    if (start < len)
        list_push(vm, out, bl_ret(vm, self, d + start, len - start));
    return v_ptrv(out);
}

static Value m_bl_split(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value self = MSELF;
    Root<Value> lpself(RootLocalTag{}, vm, self); // bytearray 可搬：arg_maxsplit 的 __index__ 可搬走接收者
    int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
    List *out = pyl_new_list(vm);        // 必须在参数求值之后分配：否则 fresh 列表跨重入无根
    const uint8_t *sd = v_bl_data(self); // 参数求值之后取：__index__ 可能 extend/缩容使缓冲搬迁
    uint32_t sl = v_bl_len(self);
    const bool self_is_ba = v_ptr(self)->tt == T_BYTEARRAY;
    auto mkpart = [&](const uint8_t *p, uint32_t n) -> Value {
        return self_is_ba ? v_ptrv(pyl_new_bytearray(vm, p, n)) : v_ptrv(pyl_new_bytes(vm, p, n));
    };
    bool by_sep = MNARG(1) && MARG(1) != VAL_NONE;
    if (!by_sep) { // 空白切（ASCII 空白集）
        auto isws = [](uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0x0b || c == 0x0c; };
        uint32_t i = 0;
        int64_t cuts = 0;
        while (i < sl) {
            while (i < sl && isws(sd[i]))
                i++;
            if (i >= sl)
                break;
            uint32_t st = i;
            if (maxsplit >= 0 && cuts >= maxsplit) { // 上限：余段保留尾部空白
                if (st < sl)
                    list_push(vm, out, mkpart(sd + st, sl - st));
                return v_ptrv(out);
            }
            while (i < sl && !isws(sd[i]))
                i++;
            list_push(vm, out, mkpart(sd + st, i - st));
            cuts++;
        }
        return v_ptrv(out);
    }
    Value sep = MARG(1);
    if (!v_is_byteslike(sep))
        pyl_error(vm, EXC_TYPE, "split: separator must be bytes-like");
    uint32_t spl = v_bl_len(sep);
    if (spl == 0)
        pyl_error(vm, EXC_VALUE, "empty separator");
    const uint8_t *spd = v_bl_data(sep);
    uint32_t i = 0;
    int64_t cuts = 0;
    if (spl == 1) { // 单字节分隔符：先数段预留结果容量，再 find_char（memchr）切分
        char ch = (char)spd[0];
        uint32_t nparts = (uint32_t)strfind::count_char_no_maxcount((const char *)sd, sl, ch) + 1;
        if (maxsplit >= 0 && (uint64_t)maxsplit + 1 < nparts)
            nparts = (uint32_t)maxsplit + 1;
        if (nparts)
            list_reserve(vm, out, nparts);
        while (true) {
            if (maxsplit >= 0 && cuts >= maxsplit) {
                list_push(vm, out, mkpart(sd + i, sl - i));
                return v_ptrv(out);
            }
            int64_t hit = strfind::find_char((const char *)sd + i, (int64_t)sl - (int64_t)i, ch);
            if (hit < 0) { // 无更多定界：余段入列
                list_push(vm, out, mkpart(sd + i, sl - i));
                return v_ptrv(out);
            }
            uint32_t pos = i + (uint32_t)hit;
            list_push(vm, out, mkpart(sd + i, pos - i));
            i = pos + 1;
            cuts++;
        }
    }
    while (true) {
        if (maxsplit >= 0 && cuts >= maxsplit) {
            list_push(vm, out, mkpart(sd + i, sl - i));
            return v_ptrv(out);
        }
        uint32_t st = i;
        int64_t hit = strfind::fastsearch((const char *)sd + i, (int64_t)sl - (int64_t)i, (const char *)spd,
                                          (int64_t)spl, INT64_MAX, strfind::FAST_SEARCH);
        if (hit < 0) { // 无更多定界：余段入列
            list_push(vm, out, mkpart(sd + i, sl - i));
            return v_ptrv(out);
        }
        i += (uint32_t)hit;
        list_push(vm, out, mkpart(sd + st, i - st));
        i += spl;
        cuts++;
    }
}
// fromhex 公共解析（bytes / bytearray 两入口）——CPython _PyBytes_FromHex 同型：
// 每个字节前可 skip 一段 ASCII 空白（\t\n\v\f\r 空格），但两个半字节之间不得有空白；
// 半字节落单 → 奇数位错误，非十六进制/非 ASCII → 位置错误（原串下标）。
static inline bool hex_isspace(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}
// 预分配缓冲直写：out 容量须 >= n/2（奇数/空白输入的产出不会超过 n/2），返回实际字节数。
static const struct HexValTable {
    int8_t v[256];
    HexValTable() {
        for (int i = 0; i < 256; i++)
            v[i] = -1;
        for (int i = '0'; i <= '9'; i++)
            v[i] = (int8_t)(i - '0');
        for (int i = 'a'; i <= 'f'; i++)
            v[i] = (int8_t)(i - 'a' + 10);
        for (int i = 'A'; i <= 'F'; i++)
            v[i] = (int8_t)(i - 'A' + 10);
        const char *sp = " \t\n\r\v\f";
        for (const char *q = sp; *q; q++)
            v[(uint8_t)*q] = -2; // 空白：仅在半字节前跳过
    }
} hex_tab;
static uint32_t parse_hex_into(VM &vm, const uint8_t *p, uint32_t n, uint8_t *out) {
    uint32_t i = 0, w = 0;
    while (i < n) {
        int top = hex_tab.v[p[i]];
        if (top == -2) {
            i++;
            continue;
        }
        if (top < 0)
            pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", i);
        if (i + 1 >= n)
            pyl_error(vm, EXC_VALUE, "fromhex() arg must contain an even number of hexadecimal digits");
        int bot = hex_tab.v[p[i + 1]];
        if (bot < 0) // 半字节间空白/非法：位置报 i+1（与原逐字符口径一致）
            pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", i + 1);
        out[w++] = (uint8_t)((top << 4) | bot);
        i += 2;
    }
    return w;
}
// fromhex 实参取串：str 或 buffer（bytes/bytearray/memoryview；3.15 起接受 bytes-like）
static void fromhex_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n, Value *keep) {
    *keep = VAL_NONE;
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *s = (Str *)v_ptr(v);
        *p = (const uint8_t *)s->data;
        *n = s->len;
        return;
    }
    if (v_is_byteslike(v)) {
        *p = v_bl_data(v);
        *n = v_bl_len(v);
        return;
    }
    if (v_is_memview(v)) {
        MemView *m = (MemView *)v_ptr(v);
        mv_check_live(vm, m);
        Bytes *flat = mv_to_bytes_flat(vm, m, false);
        *keep = v_ptrv(flat);
        *p = (const uint8_t *)flat->data;
        *n = flat->len;
        return;
    }
    pyl_error(vm, EXC_TYPE, "fromhex() argument must be str or bytes-like, not %s", pyl_type_name(vm, v));
}
// bytes.fromhex('6162') → b'ab'（注册进 bytes 类型 dict——类方法形态）
static Value m_bytes_fromhex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "fromhex() takes exactly one argument");
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    Value keep = VAL_NONE;
    fromhex_arg(vm, ARG(0), &p, &n, &keep);
    // nogc: keep（memview 扁平化产物）与 b 未根，但到使用/返回之间无 safepoint
    uint32_t maxout = n / 2, w = 0;
    Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + maxout);
    b->hash = 0;
    if (n) {
        uint8_t tmp = 0; // maxout==0（n==1）时不会写出完整字节，仅借用指针走校验/报错
        w = parse_hex_into(vm, p, n, maxout ? (uint8_t *)b->data : &tmp);
    }
    b->len = w;
    return v_ptrv(b);
}
// bytearray.fromhex('6162') → bytearray(b'ab')（Phase A 内建字节原语）
static Value m_bytearray_fromhex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "fromhex() takes exactly one argument");
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    Value keep = VAL_NONE;
    fromhex_arg(vm, ARG(0), &p, &n, &keep);
    // nogc: keep（memview 扁平化产物）与 b 未根，但到使用/返回之间无 safepoint
    uint32_t maxout = n / 2;
    ByteArray *b = pyl_new_bytearray(vm, nullptr, 0);
    if (maxout) {
        bytearray_reserve(vm, b, maxout);
        b->size = parse_hex_into(vm, p, n, b->data);
    } else if (n) {
        uint8_t tmp = 0;
        (void)parse_hex_into(vm, p, n, &tmp); // 同 bytes：n==1 只校验/报错
    }
    return v_ptrv(b);
}

static Value m_bl_isascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "isascii() takes no arguments");
    Value self = MSELF;
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    for (uint32_t i = 0; i < n; i++)
        if (d[i] >= 0x80)
            return VAL_FALSE;
    return VAL_TRUE;
}
static Value m_bl_translate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(1, "translate");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "translate() takes at most 2 arguments (%d given)", nargs - 1);
    str_no_kw(vm, kw, "translate");
    Value self = MSELF;
    const uint8_t *td = nullptr;
    uint32_t tn = 0;
    uint8_t tb_one = 0;
    bl_needle(vm, MARG(1), "translate", &td, &tn, &tb_one);
    if (tn != 256)
        pyl_error(vm, EXC_VALUE, "translation table must be 256 characters long");
    uint8_t delmap[256] = {};
    bool has_del = false;
    if (MNARG(2) && MARG(2) != VAL_NONE) {
        const uint8_t *dd = nullptr;
        uint32_t dn = 0;
        uint8_t dl_one = 0;
        bl_needle(vm, MARG(2), "translate", &dd, &dn, &dl_one);
        for (uint32_t i = 0; i < dn; i++)
            delmap[dd[i]] = 1;
        has_del = dn > 0;
    }
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    // 表/删除集与 self 可能别名（bytearray）：先拷出表，再写新对象。
    uint8_t tab[256];
    memcpy(tab, td, 256);
    std::vector<uint8_t> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b = d[i];
        if (has_del && delmap[b])
            continue;
        out.push_back(tab[b]);
    }
    return bl_ret(vm, self, out.empty() ? (const uint8_t *)"" : out.data(), (uint32_t)out.size());
}
static Value m_bl_ljust(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(1, "ljust");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "ljust() takes at most 2 arguments (%d given)", nargs - 1);
    str_no_kw(vm, kw, "ljust");
    int64_t width = 0;
    if (!v_as_int64(vm, MARG(1), &width))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
    Value self = MSELF;
    uint8_t fill = ' ';
    if (MNARG(2)) {
        const uint8_t *fd = nullptr;
        uint32_t fn = 1;
        uint8_t fl_one = 0;
        bl_needle(vm, MARG(2), "ljust", &fd, &fn, &fl_one);
        if (!fd || fn != 1)
            pyl_error(vm, EXC_TYPE, "The fill character must be exactly one byte long");
        fill = fd[0];
    }
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    if (width <= (int64_t)n)
        return self;
    if ((uint64_t)width > 0x7FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "ljust result too large");
    std::vector<uint8_t> out((size_t)width, fill);
    if (n)
        memcpy(out.data(), d, n);
    return bl_ret(vm, self, out.data(), (uint32_t)width);
}
static Value m_bl_rstrip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "rstrip() takes at most 1 argument (%d given)", nargs - 1);
    str_no_kw(vm, kw, "rstrip");
    Value self = MSELF;
    uint8_t setmap[256] = {};
    if (MNARG(1) && MARG(1) != VAL_NONE) {
        const uint8_t *cd = nullptr;
        uint32_t cn = 0;
        uint8_t rs_one = 0;
        bl_needle(vm, MARG(1), "rstrip", &cd, &cn, &rs_one);
        for (uint32_t i = 0; i < cn; i++)
            setmap[cd[i]] = 1;
    } else {
        setmap[(uint8_t)' '] = setmap[(uint8_t)'\t'] = setmap[(uint8_t)'\n'] = setmap[(uint8_t)'\r'] =
            setmap[(uint8_t)'\v'] = setmap[(uint8_t)'\f'] = 1;
    }
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    while (n > 0 && setmap[d[n - 1]])
        n--;
    return bl_ret(vm, self, d, n);
}
static Value m_bl_lstrip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "lstrip() takes at most 1 argument (%d given)", nargs - 1);
    str_no_kw(vm, kw, "lstrip");
    Value self = MSELF;
    uint8_t setmap[256] = {};
    if (MNARG(1) && MARG(1) != VAL_NONE) {
        const uint8_t *cd = nullptr;
        uint32_t cn = 0;
        uint8_t ls_one = 0;
        bl_needle(vm, MARG(1), "lstrip", &cd, &cn, &ls_one);
        for (uint32_t i = 0; i < cn; i++)
            setmap[cd[i]] = 1;
    } else {
        setmap[(uint8_t)' '] = setmap[(uint8_t)'\t'] = setmap[(uint8_t)'\n'] = setmap[(uint8_t)'\r'] =
            setmap[(uint8_t)'\v'] = setmap[(uint8_t)'\f'] = 1;
    }
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    uint32_t i = 0;
    while (i < n && setmap[d[i]])
        i++;
    return bl_ret(vm, self, d + i, n - i);
}
static Value m_bl_strip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "strip() takes at most 1 argument (%d given)", nargs - 1);
    str_no_kw(vm, kw, "strip");
    Value self = MSELF;
    uint8_t setmap[256] = {};
    if (MNARG(1) && MARG(1) != VAL_NONE) {
        const uint8_t *cd = nullptr;
        uint32_t cn = 0;
        uint8_t st_one = 0;
        bl_needle(vm, MARG(1), "strip", &cd, &cn, &st_one);
        for (uint32_t i = 0; i < cn; i++)
            setmap[cd[i]] = 1;
    } else {
        setmap[(uint8_t)' '] = setmap[(uint8_t)'\t'] = setmap[(uint8_t)'\n'] = setmap[(uint8_t)'\r'] =
            setmap[(uint8_t)'\v'] = setmap[(uint8_t)'\f'] = 1;
    }
    const uint8_t *d = v_bl_data(self);
    uint32_t n = v_bl_len(self);
    uint32_t i = 0;
    while (i < n && setmap[d[i]])
        i++;
    while (n > i && setmap[d[n - 1]])
        n--;
    return bl_ret(vm, self, d + i, n - i);
}

void methods_reg_bytes_io(VM &vm) {
    reg_method(vm, PK_MEMVIEW, "tobytes", m_mv_tobytes);
    reg_method(vm, PK_MEMVIEW, "tolist", m_mv_tolist);
    reg_method(vm, PK_MEMVIEW, "release", m_mv_release);
    reg_method(vm, PK_MEMVIEW, "toreadonly", m_mv_toreadonly);
    reg_method(vm, PK_MEMVIEW, "hex", m_mv_hex);
    reg_method(vm, PK_MEMVIEW, "cast", m_mv_cast);
    reg_method(vm, PK_MEMVIEW, "count", m_mv_count);
    reg_method(vm, PK_MEMVIEW, "index", m_mv_index);
    reg_method(vm, PK_MEMVIEW, "__enter__", m_mv_enter);
    reg_method(vm, PK_MEMVIEW, "__exit__", m_mv_exit);
    reg_method(vm, PK_MEMVIEW, "__len__", m_mv_dunder_len);
    reg_method(vm, PK_MEMVIEW, "__getitem__", m_mv_dunder_getitem);
    reg_method(vm, PK_MEMVIEW, "__setitem__", m_mv_dunder_setitem);
    reg_method(vm, PK_MEMVIEW, "__iter__", m_mv_dunder_iter);
    reg_method(vm, PK_MEMVIEW, "__eq__", m_mv_dunder_eq);
    reg_method(vm, PK_MEMVIEW, "__ne__", m_mv_dunder_ne);

    reg_method(vm, PK_BYTES, "decode", m_bl_decode)->fast_id = NAT_FAST_BYTES_DECODE;
    reg_method(vm, PK_BYTES, "hex", m_bl_hex);
    reg_method(vm, PK_BYTES, "isascii", m_bl_isascii);
    reg_method(vm, PK_BYTES, "translate", m_bl_translate);
    reg_method(vm, PK_BYTES, "ljust", m_bl_ljust);
    reg_method(vm, PK_BYTES, "rstrip", m_bl_rstrip);
    reg_method(vm, PK_BYTES, "lstrip", m_bl_lstrip);
    reg_method(vm, PK_BYTES, "strip", m_bl_strip);
    reg_method(vm, PK_BYTES, "find", m_bl_find);
    reg_method(vm, PK_BYTES, "rfind", m_bl_rfind);
    reg_method(vm, PK_BYTES, "index", m_bl_index);
    reg_method(vm, PK_BYTES, "rindex", m_bl_rindex);
    reg_method(vm, PK_BYTES, "count", m_bl_count);
    reg_method(vm, PK_BYTES, "upper", m_bl_upper);
    reg_method(vm, PK_BYTES, "lower", m_bl_lower);
    reg_method(vm, PK_BYTES, "startswith", m_bl_startswith);
    reg_method(vm, PK_BYTES, "endswith", m_bl_endswith);
    reg_method(vm, PK_BYTES, "replace", m_bl_replace);
    reg_method(vm, PK_BYTES, "split", m_bl_split);
    reg_method(vm, PK_BYTES, "splitlines", m_bl_splitlines);
    reg_method(vm, PK_BYTES, "join", m_bl_join);
    reg_method(vm, PK_BYTEARRAY, "decode", m_bl_decode);
    reg_method(vm, PK_BYTEARRAY, "hex", m_bl_hex);
    reg_method(vm, PK_BYTEARRAY, "isascii", m_bl_isascii);
    reg_method(vm, PK_BYTEARRAY, "translate", m_bl_translate);
    reg_method(vm, PK_BYTEARRAY, "ljust", m_bl_ljust);
    reg_method(vm, PK_BYTEARRAY, "rstrip", m_bl_rstrip);
    reg_method(vm, PK_BYTEARRAY, "lstrip", m_bl_lstrip);
    reg_method(vm, PK_BYTEARRAY, "strip", m_bl_strip);
    reg_method(vm, PK_BYTEARRAY, "find", m_bl_find);
    reg_method(vm, PK_BYTEARRAY, "rfind", m_bl_rfind);
    reg_method(vm, PK_BYTEARRAY, "index", m_bl_index);
    reg_method(vm, PK_BYTEARRAY, "rindex", m_bl_rindex);
    reg_method(vm, PK_BYTEARRAY, "count", m_bl_count);
    reg_method(vm, PK_BYTEARRAY, "upper", m_bl_upper);
    reg_method(vm, PK_BYTEARRAY, "lower", m_bl_lower);
    reg_method(vm, PK_BYTEARRAY, "startswith", m_bl_startswith);
    reg_method(vm, PK_BYTEARRAY, "endswith", m_bl_endswith);
    reg_method(vm, PK_BYTEARRAY, "replace", m_bl_replace);
    reg_method(vm, PK_BYTEARRAY, "split", m_bl_split);
    reg_method(vm, PK_BYTEARRAY, "splitlines", m_bl_splitlines);
    reg_method(vm, PK_BYTEARRAY, "join", m_bl_join);
    reg_method(vm, PK_BYTEARRAY, "append", m_ba_append);
    reg_method(vm, PK_BYTEARRAY, "extend", m_ba_extend);
    // bytes.fromhex / bytearray.fromhex：静态方法形态（类/实例访问均不绑定 self）
    reg_static_native(vm, vm.prim_types[PK_BYTES], "fromhex", m_bytes_fromhex);
    reg_static_native(vm, vm.prim_types[PK_BYTEARRAY], "fromhex", m_bytearray_fromhex);
    // int 数值/字节原语（Phase A）：bool 是 int 子类但方法表按 prim_kind 精确查，两表同挂
    reg_method(vm, PK_FILE, "read", m_file_read);
    reg_method(vm, PK_FILE, "readline", m_file_readline);
    reg_method(vm, PK_FILE, "readlines", m_file_readlines);
    reg_method(vm, PK_FILE, "write", m_file_write);
    reg_method(vm, PK_FILE, "writelines", m_file_writelines);
    reg_method(vm, PK_FILE, "close", m_file_close);
    reg_method(vm, PK_FILE, "flush", m_file_flush);
    reg_method(vm, PK_FILE, "seek", m_file_seek);
    reg_method(vm, PK_FILE, "tell", m_file_tell);
    reg_method(vm, PK_FILE, "__enter__", m_file_enter);
    reg_method(vm, PK_FILE, "__exit__", m_file_exit);
    reg_method(vm, PK_FILE, "fileno", m_file_fileno);
    reg_method(vm, PK_FILE, "readable", m_file_readable);
    reg_method(vm, PK_FILE, "writable", m_file_writable);
    reg_method(vm, PK_FILE, "seekable", m_file_seekable);
    reg_method(vm, PK_FILE, "isatty", m_file_isatty);
    reg_method(vm, PK_FILE, "truncate", m_file_truncate);
}

} // namespace pyl
