// vm_native_fast.cpp — 原生函数快路径分派（绕过完整 Frame 构造）
#include "vm_exec_inl.h"

namespace pyl {

int vm_try_native_fast(VM &vm, Native *n, uint32_t fi, uint32_t arg_off, uint32_t eff_nargs) {
    if (__builtin_expect(n->fast_id == NAT_FAST_NONE || vm.co->green_mode || vm.mon_any != 0, 0))
        return 0;
    Value *slots = vm.co->vs.slots;
    switch (n->fast_id) {
    case NAT_FAST_LEN: {
        if (eff_nargs != 1)
            return 0;
        Value a0 = slots[fi + arg_off];
        if (!v_is_ptr(a0))
            return 0;
        GCObject *o = v_ptr(a0);
        switch (o->tt) {
        case T_LIST:
            slots[fi] = v_int48(((List *)o)->size);
            return 1;
        case T_TUPLE:
            slots[fi] = v_int48(((Tuple *)o)->len);
            return 1;
        case T_DICT:
            slots[fi] = v_int48(((Dict *)o)->elive);
            return 1;
        case T_SET:
            slots[fi] = v_int48(((Set *)o)->items ? ((Set *)o)->items->elive : 0);
            return 1;
        case T_BYTES:
            slots[fi] = v_int48(((Bytes *)o)->len);
            return 1;
        case T_BYTEARRAY:
            slots[fi] = v_int48(((ByteArray *)o)->size);
            return 1;
        case T_STR:
            if (((Str *)o)->h.marked & mm::OBJ_ASCII) {
                slots[fi] = v_int48(((Str *)o)->len);
                return 1;
            }
            return 0;
        default:
            return 0;
        }
    }
    case NAT_FAST_ISINSTANCE: {
        if (eff_nargs != 2)
            return 0;
        Value x = slots[fi + arg_off];
        Value cls = slots[fi + arg_off + 1];
        if (!v_is_ptr(cls) || v_ptr(cls)->tt != T_TYPE)
            return 0;
        Type *c = (Type *)v_ptr(cls);
        Type *meta = c->meta ? c->meta : vm.prim_types[PK_TYPE];
        if (meta != vm.prim_types[PK_TYPE])
            return 0;
        uint8_t cpk = c->prim_kind;
        if (cpk != 0xFF) {
            if (!v_is_ptr(x)) {
                if ((cpk == PK_INT && v_is_int(x)) || (cpk == PK_FLOAT && v_is_double(x)) ||
                    (cpk == PK_NONE && v_is_none(x)) || (cpk == PK_BOOL && v_is_bool(x))) {
                    slots[fi] = VAL_TRUE;
                    return 1;
                }
            } else {
                uint8_t xtt = v_ptr(x)->tt;
                if ((xtt == T_STR && cpk == PK_STR) || (xtt == T_LIST && cpk == PK_LIST) ||
                    (xtt == T_DICT && cpk == PK_DICT) || (xtt == T_TUPLE && cpk == PK_TUPLE) ||
                    (xtt == T_RANGE && cpk == PK_RANGE) || (xtt == T_BYTES && cpk == PK_BYTES) ||
                    (xtt == T_BYTEARRAY && cpk == PK_BYTEARRAY) ||
                    ((xtt == T_INT64 || xtt == T_BIGINT) && cpk == PK_INT) ||
                    (xtt == T_TYPE && cpk == PK_TYPE)) {
                    slots[fi] = VAL_TRUE;
                    return 1;
                }
            }
        }
        if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
            Type *xt = ((Instance *)v_ptr(x))->type;
            if (xt == c) {
                slots[fi] = VAL_TRUE;
                return 1;
            }
            for (uint32_t i = 0; i < xt->nmro; i++) {
                if (xt->mro[i] == c) {
                    slots[fi] = VAL_TRUE;
                    return 1;
                }
            }
            slots[fi] = VAL_FALSE;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_ABS: {
        if (eff_nargs != 1)
            return 0;
        Value x = slots[fi + arg_off];
        if (v_is_int(x)) {
            int64_t v = v_int(x);
            int64_t av = v < 0 ? -v : v;
            if (i_fits48(av)) {
                slots[fi] = v_int48(av);
                return 1;
            }
            return 0;
        }
        if (v_is_double(x)) {
            slots[fi] = v_dblv(fabs(v_dbl(x)));
            return 1;
        }
        return 0;
    }
    case NAT_FAST_ORD: {
        if (eff_nargs != 1)
            return 0;
        Value x = slots[fi + arg_off];
        if (v_is_ptr(x) && v_ptr(x)->tt == T_STR) {
            Str *s = (Str *)v_ptr(x);
            if (s->len == 1 && (uint8_t)s->data[0] < 0x80) {
                slots[fi] = v_int48((uint8_t)s->data[0]);
                return 1;
            }
        }
        return 0;
    }
    case NAT_FAST_ID: {
        if (eff_nargs != 1)
            return 0;
        Value x = slots[fi + arg_off];
        if (!v_is_ptr(x)) {
            int64_t v = (int64_t)x;
            if (i_fits48(v)) {
                slots[fi] = v_int48(v);
                return 1;
            }
            return 0;
        }
        uint64_t uid = gc_obj_uid(vm, v_ptr(x));
        if (i_fits48((int64_t)uid)) {
            slots[fi] = v_int48((int64_t)uid);
            return 1;
        }
        return 0;
    }
    case NAT_FAST_STR_STARTSWITH: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off];
        Value pv = slots[fi + arg_off + 1];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR || !v_is_ptr(pv) || v_ptr(pv)->tt != T_STR)
            return 0;
        Str *s = (Str *)v_ptr(sv);
        Str *p = (Str *)v_ptr(pv);
        slots[fi] = (p->len <= s->len && pyl_bytes_prefix_equal(s->data, p->data, p->len)) ? VAL_TRUE : VAL_FALSE;
        return 1;
    }
    case NAT_FAST_STR_STRIP: {
        if (eff_nargs != 1)
            return 0;
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR)
            return 0;
        Str *s = (Str *)v_ptr(sv);
        if (!(s->h.marked & mm::OBJ_ASCII))
            return 0;
        uint32_t b = 0, e = s->len;
        auto isws = [](char c) {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
        };
        while (b < e && isws(s->data[b]))
            b++;
        while (e > b && isws(s->data[e - 1]))
            e--;
        if (b == 0 && e == s->len) {
            slots[fi] = sv;
            return 1;
        }
        slots[fi] = v_ptrv(pyl_str_new_ascii(vm, s->data + b, e - b));
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_STR_ENCODE: {
        if (eff_nargs != 1 && eff_nargs != 2)
            return 0;
        if (eff_nargs == 2) {
            Value ev = slots[fi + arg_off + 1];
            if (!v_is_ptr(ev) || v_ptr(ev)->tt != T_STR || !pyl_enc_is_utf8((Str *)v_ptr(ev)))
                return 0;
        }
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR)
            return 0;
        Str *s = (Str *)v_ptr(sv);
        const bool ascii = (s->h.marked & mm::OBJ_ASCII) != 0;
        Bytes *b = pyl_new_bytes(vm, s->data, s->len);
        if (ascii)
            b->h.marked |= mm::OBJ_ASCII;
        slots[fi] = v_ptrv(b);
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_BYTES_DECODE: {
        if (eff_nargs != 1 && eff_nargs != 2)
            return 0;
        if (eff_nargs == 2) {
            Value ev = slots[fi + arg_off + 1];
            if (!v_is_ptr(ev) || v_ptr(ev)->tt != T_STR || !pyl_enc_is_utf8((Str *)v_ptr(ev)))
                return 0;
        }
        Value bv = slots[fi + arg_off];
        if (!v_is_ptr(bv) || v_ptr(bv)->tt != T_BYTES)
            return 0;
        Bytes *b = (Bytes *)v_ptr(bv);
        if (!(b->h.marked & mm::OBJ_ASCII) && !::pyl::simd::is_ascii(b->data, b->len))
            return 0;
        if (b->len > 64) {
            Str *s = pyl_str_alloc(vm, b->len, false);
            b = (Bytes *)v_ptr(slots[fi + arg_off]);
            memcpy(s->data, b->data, b->len);
            slots[fi] = v_ptrv(pyl_str_finalize(vm, s, b->len, true));
        } else {
            slots[fi] = v_ptrv(pyl_str_new_ascii(vm, b->data, b->len));
        }
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_DICT_GET: {
        if (eff_nargs != 2 && eff_nargs != 3)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        Dict *d = (Dict *)v_ptr(dv);
        if (d->elive == 0) {
            slots[fi] = (eff_nargs == 3) ? slots[fi + arg_off + 2] : VAL_NONE;
            return 1;
        }
        Value out;
        if (dict_try_get_fast(d, slots[fi + arg_off + 1], &out)) {
            slots[fi] = out;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_DICT_SETDEFAULT: {
        if (eff_nargs != 2 && eff_nargs != 3)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        Value def = (eff_nargs == 3) ? slots[fi + arg_off + 2] : VAL_NONE;
        Value out;
        if (dict_try_setdefault_fast(vm, (Dict *)v_ptr(dv), slots[fi + arg_off + 1], def, &out)) {
            slots[fi] = out;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_DICT_POP: {
        if (eff_nargs != 2 && eff_nargs != 3)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        Dict *d = (Dict *)v_ptr(dv);
        Value k = slots[fi + arg_off + 1];
        if (d->elive == 0) {
            if (eff_nargs == 3) {
                slots[fi] = slots[fi + arg_off + 2];
                return 1;
            }
            return 0;
        }
        Value out;
        if (dict_try_get_fast(d, k, &out)) {
            bool found = false;
            if (dict_try_del_fast(vm, d, k, &found) && found) {
                slots[fi] = out;
                return 1;
            }
        }
        return 0;
    }
    case NAT_FAST_LIST_APPEND: {
        if (eff_nargs != 2)
            return 0;
        Value lv = slots[fi + arg_off];
        if (!v_is_ptr(lv) || v_ptr(lv)->tt != T_LIST)
            return 0;
        List *l = (List *)v_ptr(lv);
        if (l->size >= l->cap)
            return 0;
        Value v = slots[fi + arg_off + 1];
        list_observe_val(l, v);
        uint32_t idx = l->size++;
        l->items[idx] = v;
        gc_barrier_chunk(vm, (GCObject *)l, idx >> 6, v);
        slots[fi] = VAL_NONE;
        return 1;
    }
    case NAT_FAST_DEQUE_APPEND: {
        if (eff_nargs != 2)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DEQUE)
            return 0;
        Deque *dq = (Deque *)v_ptr(dv);
        if (dq->maxlen == 0) {
            slots[fi] = VAL_NONE;
            return 1;
        }
        if (dq->maxlen > 0 && (int64_t)dq->size >= dq->maxlen)
            return 0;
        if (dq->size >= dq->cap)
            return 0;
        Value v = slots[fi + arg_off + 1];
        dq->items[(dq->head + dq->size) & (dq->cap - 1)] = v;
        dq->size++;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)dq, v);
        slots[fi] = VAL_NONE;
        return 1;
    }
    case NAT_FAST_DEQUE_POPLEFT: {
        if (eff_nargs != 1)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DEQUE)
            return 0;
        Deque *dq = (Deque *)v_ptr(dv);
        if (!dq->size)
            return 0;
        uint32_t mask = dq->cap - 1;
        Value v = dq->items[dq->head];
        dq->items[dq->head] = VAL_UNDEF;
        dq->head = (dq->head + 1) & mask;
        dq->size--;
        if (!dq->size)
            dq->head = 0;
        slots[fi] = v;
        return 1;
    }
    case NAT_FAST_SET_ADD: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_SET)
            return 0;
        Set *s = (Set *)v_ptr(sv);
        if (!s->frozen && dict_try_set_fast(vm, s->items, slots[fi + arg_off + 1], VAL_NONE) != 0) {
            slots[fi] = VAL_NONE;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_SET_DISCARD: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_SET)
            return 0;
        Set *s = (Set *)v_ptr(sv);
        if (!s->frozen) {
            if (s->items && s->items->elive == 0) {
                slots[fi] = VAL_NONE;
                return 1;
            }
            bool found = false;
            if (dict_try_del_fast(vm, s->items, slots[fi + arg_off + 1], &found)) {
                slots[fi] = VAL_NONE;
                return 1;
            }
        }
        return 0;
    }
    case NAT_FAST_STR_ZFILL: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off], wv = slots[fi + arg_off + 1];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR || !v_is_int(wv))
            return 0;
        Str *s = (Str *)v_ptr(sv);
        if (!(s->h.marked & mm::OBJ_ASCII))
            return 0;
        int64_t w = v_int(wv);
        if (w <= (int64_t)s->len) {
            slots[fi] = sv;
            return 1;
        }
        if (w > (1 << 24))
            return 0; // 慢路径按原语义报 ValueError
        uint32_t pad = (uint32_t)(w - (int64_t)s->len);
        uint32_t out_len = s->len + pad;
        bool neg = s->len > 0 && (s->data[0] == '-' || s->data[0] == '+');
        Str *out = pyl_str_alloc(vm, out_len, false);
        s = (Str *)v_ptr(sv);
        char *dst = out->data;
        if (neg)
            *dst++ = s->data[0];
        memset(dst, '0', pad);
        dst += pad;
        uint32_t tail = s->len - (neg ? 1u : 0u);
        if (tail)
            memcpy(dst, s->data + (neg ? 1u : 0u), tail);
        slots[fi] = v_ptrv(pyl_str_finalize(vm, out, out_len, true, 0u));
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_STR_CENTER: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off], wv = slots[fi + arg_off + 1];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR || !v_is_int(wv))
            return 0;
        Str *s = (Str *)v_ptr(sv);
        if (!(s->h.marked & mm::OBJ_ASCII))
            return 0;
        int64_t w = v_int(wv);
        if (w <= (int64_t)s->len) {
            slots[fi] = sv;
            return 1;
        }
        if (w > (1 << 24))
            return 0;
        uint32_t pad = (uint32_t)(w - (int64_t)s->len);
        uint32_t out_len = s->len + pad;
        uint32_t left = pad / 2 + (pad & (uint32_t)w & 1u);
        uint32_t right = pad - left;
        Str *out = pyl_str_alloc(vm, out_len, false);
        s = (Str *)v_ptr(sv);
        char *dst = out->data;
        if (left)
            memset(dst, ' ', left);
        if (s->len)
            memcpy(dst + left, s->data, s->len);
        if (right)
            memset(dst + left + s->len, ' ', right);
        slots[fi] = v_ptrv(pyl_str_finalize(vm, out, out_len, true, 0u));
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_FORMAT: {
        if (eff_nargs != 1 && eff_nargs != 2)
            return 0;
        Value v = slots[fi + arg_off];
        Str *spec = nullptr;
        if (eff_nargs == 2) {
            Value sp = slots[fi + arg_off + 1];
            if (!v_is_ptr(sp) || v_ptr(sp)->tt != T_STR)
                return 0;
            spec = (Str *)v_ptr(sp);
        }
        if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
            if (!spec || spec->len == 0) {
                slots[fi] = v;
                return 1;
            }
            slots[fi] = v_ptrv(format_value(vm, v, spec));
            gc_safepoint_blocked(vm);
            return 2;
        }
        if (v_is_int(v)) {
            if (!spec || spec->len == 0) {
                slots[fi] = v_ptrv(int_to_str(vm, v_int(v)));
                gc_safepoint_blocked(vm);
                return 2;
            }
            slots[fi] = v_ptrv(format_value(vm, v, spec));
            gc_safepoint_blocked(vm);
            return 2;
        }
        if (v_is_double(v)) {
            if (!spec || spec->len == 0) {
                slots[fi] = v_ptrv(dbl_repr(vm, v_dbl(v)));
                gc_safepoint_blocked(vm);
                return 2;
            }
            slots[fi] = v_ptrv(format_value(vm, v, spec));
            gc_safepoint_blocked(vm);
            return 2;
        }
        return 0;
    }
    case NAT_FAST_DELITEM: {
        if (eff_nargs != 2)
            return 0;
        Value ov = slots[fi + arg_off], kv = slots[fi + arg_off + 1];
        if (!v_is_ptr(ov) || v_ptr(ov)->tt != T_DICT)
            return 0;
        bool found = false;
        if (dict_try_del_fast(vm, (Dict *)v_ptr(ov), kv, &found)) {
            if (!found)
                return 0; // 交给慢路径抛 KeyError
            slots[fi] = VAL_NONE;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_DICT_KEYS:
    case NAT_FAST_DICT_VALUES:
    case NAT_FAST_DICT_ITEMS: {
        if (eff_nargs != 1)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        uint8_t kind = n->fast_id == NAT_FAST_DICT_KEYS ? 0 : (n->fast_id == NAT_FAST_DICT_VALUES ? 1 : 2);
        slots[fi] = v_ptrv(pyl_new_dictview(vm, (Dict *)v_ptr(dv), kind));
        gc_safepoint_blocked(vm);
        return 2;
    }
    default:
        return 0;
    }
}



} // namespace pyl
