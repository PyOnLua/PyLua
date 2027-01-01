// methods_memview.cpp — memoryview 方法实现
#include "runtime_internal.h"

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
Value m_mv_tobytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Root<Value> pm(vm, MSELF);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    bool fortran = false;
    Value ov = VAL_UNDEF;
    bool has_kw_order = false;
    if (KW() && KW()->elive) {
        Value kv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "order"), &kv)) {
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
Value m_mv_tolist(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    if (m->ndim == 0) // 0 维返回元素本身（CPython 同）
        return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
    return mv_tolist_rec(vm, m, 0, m->data);
}
Value m_mv_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value m_mv_toreadonly(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    // 同几何派生、readonly 置 1（两侧独立可 release——各持一份导出）
    return mv_derive(vm, m, m->data, m->len, 1, mv_shape(m), mv_strides(m));
}
Value m_mv_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    MemView *m = (MemView *)v_ptr(MSELF);
    mv_check_live(vm, m);
    return MSELF;
}
Value m_mv_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_mv_release(vm, args_base, nargs, Handle<Dict>());
}
// 显式 dunder 属性访问的包装（m.__len__ 等；协议运算走 object.cpp 咽喉点不经方法表）
Value m_mv_dunder_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    return pyl_int(vm, (int64_t)pyl_len(vm, MSELF));
}
Value m_mv_dunder_getitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "__getitem__");
    return pyl_getitem(vm, MSELF, MARG(1));
}
Value m_mv_dunder_setitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "__setitem__");
    pyl_setitem(vm, MSELF, MARG(1), MARG(2));
    return VAL_NONE;
}
Value m_mv_dunder_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    return pyl_getiter(vm, MSELF);
}
Value m_mv_dunder_eq(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "__eq__");
    return pyl_eq(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
Value m_mv_dunder_ne(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "__ne__");
    return pyl_ne(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
Value m_mv_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value m_mv_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value m_mv_hex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value m_mv_cast(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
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
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "shape"), &kv)) {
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


} // namespace pyl
