// vm_arith.cpp — 算术分发、比较与序列原地操作

#include "vm_internal.h"

namespace pyl {

// ---- 算术（Python 语义：/ 恒 float、// 地板除、% 符号随除数） ----
static const char *arith_name(Op op) {
    switch (op) {
    case OP_ADD:
        return "+";
    case OP_SUB:
        return "-";
    case OP_MUL:
        return "*";
    case OP_DIV:
        return "/";
    case OP_IDIV:
        return "//";
    case OP_MOD:
        return "%";
    case OP_POW:
        return "**";
    case OP_BAND:
        return "&";
    case OP_BOR:
        return "|";
    case OP_BXOR:
        return "^";
    case OP_SHL:
        return "<<";
    case OP_SHR:
        return ">>";
    default:
        return "?";
    }
}

static Value dunder_arith(VM &vm, Op op, Value a, Value b) {
    static const Rid lrids[] = {RID_ADD, RID_SUB,  RID_MUL, RID_TRUEDIV, RID_FLOORDIV, RID_MOD,
                                RID_POW, RID_BAND, RID_BOR, RID_BXOR,    RID_LSHIFT,   RID_RSHIFT};
    static const Rid rrids[] = {RID_RADD, RID_RSUB, RID_RMUL, RID_RTRUEDIV, RID_RFLOORDIV, RID_RMOD,
                                RID_RPOW, RID_RAND, RID_ROR,  RID_RXOR,     RID_RLSHIFT,   RID_RRSHIFT};
    int idx = -1;
    switch (op) {
    case OP_ADD:
        idx = 0;
        break;
    case OP_SUB:
        idx = 1;
        break;
    case OP_MUL:
        idx = 2;
        break;
    case OP_DIV:
        idx = 3;
        break;
    case OP_IDIV:
        idx = 4;
        break;
    case OP_MOD:
        idx = 5;
        break;
    case OP_POW:
        idx = 6;
        break;
    case OP_BAND:
        idx = 7;
        break;
    case OP_BOR:
        idx = 8;
        break;
    case OP_BXOR:
        idx = 9;
        break;
    case OP_SHL:
        idx = 10;
        break;
    case OP_SHR:
        idx = 11;
        break;
    default:
        break;
    }
    if (idx < 0)
        return VAL_UNDEF;
    ReentryGuard reentry_guard(vm, "dunder_arith");
    // 重入窗口：下列 pyl_call 会执行脚本 __add__/__radd__…，闭包可改写捕获的局部（也就是
    // 调用方持有 a/b 的栈槽）并触发 GC。a/b 只作为 C 局部继续使用，必须在整个回落链上钉住。
    Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
    Value args[2] = {a, b};
    // NotImplemented 回落：dunder 返回 NotImplemented = 本侧未实现——继续试对侧反射，而非把单例当结果。
    if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
        Value f = type_find_attr(vm, ((Instance *)v_ptr(a))->type, pyl_rstr(vm, lrids[idx]));
        if (f != VAL_UNDEF) {
            args[0] = a;
            args[1] = b; // Root<Value> 已把 a/b 更新到本轮地址
            Value r = pyl_call(vm, f, args, 2);
            if (!v_is_notimpl(vm, r))
                return r;
        }
    }
    if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE) {
        Value f = type_find_attr(vm, ((Instance *)v_ptr(b))->type, pyl_rstr(vm, rrids[idx]));
        if (f != VAL_UNDEF) {
            Value rargs[2] = {b, a};
            Value r = pyl_call(vm, f, rargs, 2);
            if (!v_is_notimpl(vm, r))
                return r;
        }
    }
    // 类对象操作符，两层（CPython：C | x 调的是 type(C) 上的 __or__——元类优先于一切）
    auto meta_op = [&](Value cls_v, Rid opname, Value *call_args) -> Value {
        Type *c = (Type *)v_ptr(cls_v);
        Type *meta = c->meta ? c->meta : vm.prim_types[PK_TYPE];
        if (meta == vm.prim_types[PK_TYPE])
            return VAL_UNDEF;
        Value f = type_find_attr(vm, meta, pyl_rstr(vm, opname));
        if (!(v_is_ptr(f) && (v_ptr(f)->tt == T_FUNCTION || v_ptr(f)->tt == T_NATIVE)))
            return VAL_UNDEF;
        Value r = pyl_call(vm, f, call_args, 2);
        return v_is_notimpl(vm, r) ? VAL_UNDEF : r;
    };
    if (v_is_ptr(a) && v_ptr(a)->tt == T_TYPE) {
        args[0] = a;
        args[1] = b;
        Value r = meta_op(a, lrids[idx], args);
        if (r != VAL_UNDEF)
            return r;
    }
    if (v_is_ptr(b) && v_ptr(b)->tt == T_TYPE) {
        Value rargs[2] = {b, a};
        Value r = meta_op(b, rrids[idx], rargs);
        if (r != VAL_UNDEF)
            return r;
    }
    if (v_is_ptr(a) && v_ptr(a)->tt == T_TYPE) {
        Value f = type_find_attr(vm, (Type *)v_ptr(a), pyl_rstr(vm, lrids[idx]));
        if (f != VAL_UNDEF) {
            args[0] = a;
            args[1] = b;
            Value r = pyl_call(vm, f, args, 2);
            if (!v_is_notimpl(vm, r))
                return r;
        }
    }
    if (v_is_ptr(b) && v_ptr(b)->tt == T_TYPE) {
        Value f = type_find_attr(vm, (Type *)v_ptr(b), pyl_rstr(vm, rrids[idx]));
        if (f != VAL_UNDEF) {
            Value rargs[2] = {b, a};
            Value r = pyl_call(vm, f, rargs, 2);
            if (!v_is_notimpl(vm, r))
                return r;
        }
    }
    return VAL_UNDEF;
}

// ================= v0.12 #2：原位增强赋值（k=1 算术指令） =================
// 内建容器原位族（CPython list/set/dict/bytearray 语义：原位修改、返回 self——id 不变、别名可见）
static void inplace_list_iadd(VM &vm, Value a, Value b) {
    Root<Value> pa(vm, a);
    auto L = [&]() -> List * { return (List *)v_ptr(pa.get()); };
    // 源是 list/tuple（精确类型，无用户代码）：一次预留 + memcpy（list_extend_bulk 带写屏障）——2026-11-28 批次5A-A10②。
    if (v_is_ptr(b) && (v_ptr(b)->tt == T_LIST || v_ptr(b)->tt == T_TUPLE)) {
        list_extend_bulk(vm, L(), b);
        return;
    }
    // 物化吸收（防 l += l 自吸收：直接迭代源会在 push 扩容中悬挂/越读新元素成环）
    Root<List> tmp(vm, pyl_new_list(vm));
    Value it = pyl_getiter(vm, b);
    Root<Value> pi(vm, it);
    Value v;
    while (true) {
        if (!pyl_iternext(vm, pi.get(), &v))
            break;
        list_push(vm, tmp, v);
    }
    for (uint32_t i = 0; i < tmp->size; i++)
        list_push(vm, L(), tmp->items[i]); // 迭代期可能搬迁目标
}
static void inplace_list_imul(VM &vm, Value a, Value b) {
    Root<Value> pa(vm, a);
    auto L = [&]() -> List * { return (List *)v_ptr(pa.get()); };
    int64_t n;
    if (!v_as_int64(vm, b, &n))
        pyl_error(vm, EXC_TYPE, "can't multiply sequence by non-int of type '%s'", pyl_type_name(vm, b));
    List *l = L(); // 转换可调 __index__ → 可能搬迁
    if (n <= 0) {
        l->size = 0;
        return;
    } // 0/负：清空（原位）
    if (l->size == 0)
        return; // 空表乘任意大数仍为空（避免 10**18 空转挂死）
    if ((double)l->size * (double)n > 1.0e8)
        pyl_error(vm, EXC_OVERFLOW, "sequence repeat too large");
    uint32_t orig = l->size;
    // 一次预留 + 自前缀倍增拷贝：复制的是表内已有的引用——不产生新的 (持有者, 子对象)
    // 边，分代记忆集与三色不变式的登记状态不变，免写屏障
    uint32_t total = orig * (uint32_t)n;
    list_reserve(vm, l, total);
    while (l->size < total) {
        uint32_t chunk = l->size < total - l->size ? l->size : total - l->size;
        memcpy(l->items + l->size, l->items, (size_t)chunk * sizeof(Value));
        l->size += chunk;
    }
    gc_barrier_holder(vm, (GCObject *)l); // 自前缀复制把幼年子对象写入新块：全块标脏
}
static void inplace_bytearray_iadd(VM &vm, ByteArray *ba, Value b) {
    if (v_is_byteslike(b)) { // bytes/bytearray：直拷
        uint32_t n = v_bl_len(b);
        if (ba->exports && n) // 本轮：导出期禁变长（+= 空段放行——CPython ba += b'' 同）
            bytearray_check_resize(vm, ba);
        if ((uint64_t)ba->size + n > 0x7FFFFFFFu) // uint32 相加回绕后 reserve 不扩容、memcpy 越界
            pyl_error(vm, EXC_MEMORY, "bytearray too large");
        bytearray_reserve(vm, ba, ba->size + n);
        // 源指针必须在 reserve 之后取
        if (n)
            memcpy(ba->data + ba->size, v_bl_data(b), n);
        ba->size += n;
        return;
    }
    pyl_error(vm, EXC_TYPE, "can't concat %s to bytearray", pyl_type_name(vm, b));
}
static void inplace_set_ior(VM &vm, Value a, Value b) {
    Root<Value> pa(vm, a);
    IterGuard ig(vm, b);
    Value v;
    while (true) {
        if (!ig.next(&v))
            break;
        set_add(vm, ::pyl::root_arg(vm, (Set *)v_ptr(pa.get())), v); // __next__/hash/eq 可能搬迁接收者
    }
}
// 交/差/对称差：物化参数为临时 set 再对本集删留。回调（iternext/hash/eq）期间
// Set/List 都可能被搬迁：本函数所有对象指针一律每次从作用域根槽重取。
static void inplace_set_binop(VM &vm, Value a, Value b, int mode) { // 0=& 1=- 2=^
    RootScope scope(vm);
    RootScope::Slot sr = scope.slot(a);
    auto S = [&]() -> Set * { return (Set *)v_ptr(scope.get(sr)); };
    Set *o = pyl_new_set(vm, false);
    RootScope::Slot so = scope.slot(v_ptrv(o));
    auto O = [&]() -> Set * { return (Set *)v_ptr(scope.get(so)); };
    {
        IterGuard ig(vm, b);
        Value v;
        while (true) {
            if (!ig.next(&v))
                break;
            set_add(vm, ::pyl::root_arg(vm, O()), v);
        }
    }
    if (mode != 2) {
        // 快照遍历后删除——原"边删边迭代"下 dict_del 触发 rehash 压缩（dead>elive&&dead>8）会重排 entries
        List *snap = pyl_new_list(vm);
        RootScope::Slot ssnap = scope.slot(v_ptrv(snap));
        auto SN = [&]() -> List * { return (List *)v_ptr(scope.get(ssnap)); };
        {
            Set *s = S();
            for (uint32_t i = 0; i < s->items->esize; i++) {
                Value k = s->items->entries[i].k;
                if (k != VAL_UNDEF)
                    list_push(vm, SN(), k);
            }
        }
        for (uint32_t i = 0;; i++) {
            List *sn = SN();
            if (i >= sn->size)
                break;
            Root<Value> pk(vm, sn->items[i]); // k 可为 tuple 等可搬对象：hash/eq 重入后须从槽重取
            bool in = set_has(vm, ::pyl::root_arg(vm, O()), pk.get()); // hash/eq 可能搬迁 s/o
            bool del = (mode == 0 && !in) || (mode == 1 && in);
            if (del)
                dict_del(vm, ::pyl::root_arg(vm, S()->items), pk.get());
        }
        return;
    }
    // ^（对称差）：基于原态两轮收集（s 独有 / o 独有）→ 清空 → 灌回（原"删后补入"会把已删项从 o 拉回——对称差语义错）
    {
        List *keep = pyl_new_list(vm);
        RootScope::Slot skeep = scope.slot(v_ptrv(keep));
        auto KP = [&]() -> List * { return (List *)v_ptr(scope.get(skeep)); };
        List *add = pyl_new_list(vm);
        RootScope::Slot sadd = scope.slot(v_ptrv(add));
        auto AD = [&]() -> List * { return (List *)v_ptr(scope.get(sadd)); };
        Root<Value> pk(vm, VAL_NONE);
        for (uint32_t i = 0;; i++) {
            Set *s = S();
            if (i >= s->items->esize || !s->items->entries)
                break;
            Value k = s->items->entries[i].k;
            if (k == VAL_UNDEF)
                continue;
            pk.rebind(k);
            if (!set_has(vm, ::pyl::root_arg(vm, O()), k))
                list_push(vm, KP(), pk.get());
        }
        for (uint32_t i = 0;; i++) {
            Set *oo = O();
            if (i >= oo->items->esize || !oo->items->entries)
                break;
            Value k = oo->items->entries[i].k;
            if (k == VAL_UNDEF)
                continue;
            pk.rebind(k);
            Value dummy;
            if (!dict_get(vm, ::pyl::root_arg(vm, S()->items), k, &dummy))
                list_push(vm, AD(), pk.get());
        }
        // 清空原集（先快照键）
        List *snap = pyl_new_list(vm);
        RootScope::Slot ssnap = scope.slot(v_ptrv(snap));
        auto SN = [&]() -> List * { return (List *)v_ptr(scope.get(ssnap)); };
        {
            Set *s = S();
            for (uint32_t i = 0; i < s->items->esize; i++) {
                Value k = s->items->entries[i].k;
                if (k != VAL_UNDEF)
                    list_push(vm, SN(), k);
            }
        }
        for (uint32_t i = 0;; i++) {
            List *sn = SN();
            if (i >= sn->size)
                break;
            dict_del(vm, ::pyl::root_arg(vm, S()->items), sn->items[i]);
        }
        for (uint32_t i = 0;; i++) {
            List *kp = KP();
            if (i >= kp->size)
                break;
            set_add(vm, ::pyl::root_arg(vm, S()), kp->items[i]);
        }
        for (uint32_t i = 0;; i++) {
            List *ad = AD();
            if (i >= ad->size)
                break;
            set_add(vm, ::pyl::root_arg(vm, S()), ad->items[i]);
        }
    }
}
static void inplace_dict_ior(VM &vm, Value a, Value b) {
    RootScope scope(vm);
    RootScope::Slot sd = scope.slot(a);
    RootScope::Slot sb = scope.slot(b);
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(scope.get(sd)); };
    auto B = [&]() { return scope.get(sb); };
    // mappingproxy（类 __dict__ 视图）是映射：按底层字典（视图留在调用方的操作数槽上保活）
    if (v_is_ptr(B()) && v_ptr(B())->tt == T_MAPPINGPROXY)
        scope.set(sb, v_ptrv(((MappingProxy *)v_ptr(B()))->d));
    // dict 子类实例同上，按载荷（实例留在调用方的操作数槽上保活）
    if (v_is_ptr(B()) && v_ptr(B())->tt == T_INSTANCE) {
        Instance *ib = (Instance *)v_ptr(B());
        Value bpl = inst_payload(ib);
        if (bpl != VAL_UNDEF && ib->type->payload_kind == PK_DICT)
            scope.set(sb, bpl);
    }
    if (v_is_ptr(B()) && v_ptr(B())->tt == T_DICT) { // mapping：逐键覆写
        IterGuard ig(vm, B());
        Root<Value> pv(vm, VAL_NONE);
        Value k;
        while (true) {
            if (!ig.next(&k))
                break;
            Value v;
            if (!dict_get(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(B())), k, &v))
                continue; // 键 hash/eq 可能搬迁两端
            pv.rebind(v);
            dict_set(vm, ::pyl::root_arg(vm, D()), ig.pelem.get(), pv.get());
        }
        return;
    }
    IterGuard ig(vm, B()); // (k, v) 对迭代
    Value pair;
    while (true) {
        if (!ig.next(&pair))
            break;
        if (!(v_is_ptr(pair) && v_ptr(pair)->tt == T_TUPLE && ((Tuple *)v_ptr(pair))->len == 2))
            pyl_error(vm, EXC_TYPE, "dict update sequence elements must be (key, value) pairs");
        Tuple *t = (Tuple *)v_ptr(pair);
        dict_set(vm, ::pyl::root_arg(vm, D()), t->items[0], t->items[1]);
    }
}
static Rid iop_rid(Op op) {
    switch (op) {
    case OP_ADD:
        return RID_IADD;
    case OP_SUB:
        return RID_ISUB;
    case OP_MUL:
        return RID_IMUL;
    case OP_DIV:
        return RID_ITRUEDIV;
    case OP_IDIV:
        return RID_IFLOORDIV;
    case OP_MOD:
        return RID_IMOD;
    case OP_POW:
        return RID_IPOW;
    case OP_BAND:
        return RID_IAND;
    case OP_BOR:
        return RID_IOR;
    case OP_BXOR:
        return RID_IXOR;
    case OP_SHL:
        return RID_ILSHIFT;
    case OP_SHR:
        return RID_IRSHIFT;
    default:
        return RID_COUNT; // 无对应（调用方判 RID_COUNT）
    }
}
Value pyl_arith_inplace(VM &vm, Op op, Value a, Value b) {
    if (v_is_ptr(a)) {
        // 原位族的迭代/哈希/__iXxx__ 都会重入脚本：a（接收者）与 b 的寄存器槽可能被闭包改写。
        // 整段分支持续用裸 o/l/s/d/in 解引用，必须在入口钉住两个操作数（含递归处理 payload 的路径）。
        Root<Value> pa(vm, a), pb(vm, b);
        GCObject *o = v_ptr(a);
        switch (op) {
        case OP_ADD:
            if (o->tt == T_LIST) {
                inplace_list_iadd(vm, a, b);
                return pa.get();
            }
            if (o->tt == T_BYTEARRAY) {
                inplace_bytearray_iadd(vm, (ByteArray *)o, b);
                return a;
            }
            break;
        case OP_MUL:
            if (o->tt == T_LIST) {
                inplace_list_imul(vm, a, b);
                return pa.get();
            }
            if (o->tt == T_BYTEARRAY) {
                ByteArray *ba = (ByteArray *)o;
                int64_t n;
                if (!v_as_int64(vm, b, &n))
                    break;
                uint32_t oldsz = ba->size;
                if (n <= 0 || oldsz == 0) {
                    if (oldsz != 0) {
                        bytearray_check_resize(vm, ba);
                        ba->size = 0;
                    }
                    return a;
                }
                if (n == 1)
                    return a;
                if ((uint64_t)n > 0x7FFFFFFFull / (uint64_t)oldsz)
                    pyl_error(vm, EXC_OVERFLOW, "bytearray repeat overflow");
                uint32_t total = (uint32_t)((uint64_t)n * (uint64_t)oldsz);
                bytearray_check_resize(vm, ba);
                bytearray_reserve(vm, ba, total);
                uint32_t filled = oldsz;
                while (filled < total) {
                    uint32_t chunk = (total - filled < filled) ? (total - filled) : filled;
                    memcpy(ba->data + filled, ba->data, chunk);
                    filled += chunk;
                }
                ba->size = total;
                return a;
            }
            break;
        case OP_BOR:
            if (o->tt == T_SET) {
                if (((Set *)o)->frozen)
                    break;
                inplace_set_ior(vm, a, b);
                return pa.get();
            }
            if (o->tt == T_DICT) {
                inplace_dict_ior(vm, a, b);
                return pa.get();
            }
            break;
        case OP_BAND:
            if (o->tt == T_SET && !((Set *)o)->frozen) {
                inplace_set_binop(vm, a, b, 0);
                return pa.get();
            }
            break;
        case OP_SUB:
            if (o->tt == T_SET && !((Set *)o)->frozen) {
                inplace_set_binop(vm, a, b, 1);
                return pa.get();
            }
            break;
        case OP_BXOR:
            if (o->tt == T_SET && !((Set *)o)->frozen) {
                inplace_set_binop(vm, a, b, 2);
                return pa.get();
            }
            break;
        default:
            break;
        }
        if (v_is_ptr(pa.get()) && v_ptr(pa.get())->tt == T_INSTANCE) {
            // 内建载荷：类 MRO 上没有脚本定义的 __iXxx__时
            Instance *in = (Instance *)v_ptr(pa.get());
            Value pl = inst_payload(in);
            if (pl != VAL_UNDEF) {
                Rid r0 = iop_rid(op);
                Value f0 = r0 == RID_COUNT ? VAL_UNDEF : type_find_attr(vm, in->type, pyl_rstr(vm, r0));
                if (f0 == VAL_UNDEF || !v_is_ptr(f0)) {
                    in = (Instance *)v_ptr(pa.get()); // type_find_attr 后按根槽重取
                    pl = inst_payload(in);
                    if (pl != VAL_UNDEF) {
                        Value bp = pb.get();
                        if (v_is_ptr(bp) && v_ptr(bp)->tt == T_INSTANCE) {
                            Instance *ib = (Instance *)v_ptr(bp);
                            Value bpl = inst_payload(ib);
                            in = (Instance *)v_ptr(pa.get()); // inst_payload 后再重取
                            if (bpl != VAL_UNDEF && ib->type->payload_kind == in->type->payload_kind)
                                bp = bpl;
                        }
                        Value r = pyl_arith_inplace(vm, op, pl, bp);
                        return r == inst_payload((Instance *)v_ptr(pa.get())) ? pa.get() : r;
                    }
                }
            }
        }
        if (o->tt == T_INSTANCE) { // __iXxx__ 优先（CPython 语义：返回值即新绑定）
            Rid ir = iop_rid(op);
            if (ir != RID_COUNT) {
                Root<Value> lpa(RootLocalTag{}, vm, a), lpb(RootLocalTag{}, vm, b);
                Value f = type_find_attr(vm, ((Instance *)o)->type, pyl_rstr(vm, ir));
                if (f != VAL_UNDEF && v_is_ptr(f)) {
                    Value args[2] = {a, b};
                    Value r = pyl_call(vm, f, args, 2);
                    if (!v_is_notimpl(vm, r))
                        return r; // NotImplemented：回落普通二元运算（CPython 同）
                }
            }
        }
    }
    return pyl_arith(vm, op, a, b); // 回落：数值/不可变（str/bytes/tuple）重绑
}

// 重复填充：len<=4096 时先在栈上生成一个“len 整数倍且 <=4KiB”的周期块，再按块单遍写入目标
// （避免倍增拷贝 ~2x 输出流量；对大结果尤其明显）；len==1 走 memset；更大周期回落倍增。
static void seq_fill_repeated(char *dst, const char *pat, uint64_t len, uint64_t total) {
    if (!total || !len)
        return;
    if (len == 1) {
        memset(dst, (unsigned char)pat[0], (size_t)total);
        return;
    }
    if (len == 2 || len == 4 || len == 8) { // 短周期：单遍 8 字节字写入（小端；目标平台均为小端）
        uint64_t word = 0;
        for (uint32_t i = 0; i < 8; i++)
            word |= (uint64_t)(uint8_t)pat[i % (uint32_t)len] << (8 * i);
        uint8_t *d = (uint8_t *)dst;
        uint64_t off = 0;
        while (off + 8 <= total) { // memcpy 支持非对齐写；8 是 len(2/4/8) 的倍数，相位恒为 0
            memcpy(d + off, &word, 8);
            off += 8;
        }
        uint32_t pi = 0;
        while (off < total) {
            d[off++] = (uint8_t)pat[pi];
            if (++pi == (uint32_t)len)
                pi = 0;
        }
        return;
    }
    constexpr uint64_t BLOCK_LIMIT = 4096;
    if (len <= BLOCK_LIMIT) {
        uint64_t block = (BLOCK_LIMIT / len) * len;
        if (block > total)
            block = total; // total 必为 len 的整数倍
        char seed[BLOCK_LIMIT];
        memcpy(seed, pat, (size_t)len);
        uint64_t filled = len;
        while (filled < block) {
            uint64_t chunk = block - filled < filled ? block - filled : filled;
            memcpy(seed + filled, seed, (size_t)chunk);
            filled += chunk;
        }
        uint64_t off = 0;
        while (off < total) {
            uint64_t chunk = total - off < block ? total - off : block;
            memcpy(dst + off, seed, (size_t)chunk);
            off += chunk;
        }
        return;
    }
    memcpy(dst, pat, (size_t)len);
    uint64_t sz = len;
    while (sz < total) {
        uint64_t chunk = total - sz < sz ? total - sz : sz;
        memcpy(dst + sz, dst, (size_t)chunk);
        sz += chunk;
    }
}

static Value seq_repeat(VM &vm, Value a, int64_t n) {
    GCObject *o = v_ptr(a);
    constexpr uint64_t LIMIT = 0x3FFFFFFFull;
    uint64_t len;
    switch (o->tt) {
    case T_BYTES:
    case T_BYTEARRAY:
        len = v_bl_len(a);
        break;
    case T_STR:
        len = ((Str *)o)->len;
        break;
    case T_LIST:
        len = ((List *)o)->size;
        break;
    case T_TUPLE:
        len = ((Tuple *)o)->len;
        break;
    default:
        return VAL_UNDEF;
    }
    if (n <= 0 || len == 0)
        n = 0;
    else if (len > LIMIT / (uint64_t)n)
        pyl_error(vm, EXC_OVERFLOW, "%s repeat too large", pyl_type_name(vm, a));
    const uint64_t total = len * (uint64_t)n; // 此时 len * n ≤ LIMIT
    switch (o->tt) {
    case T_BYTES: {
        Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
        out->len = (uint32_t)total;
        out->hash = 0;
        if (total)
            seq_fill_repeated(out->data, (const char *)v_bl_data(a), len, total);
        return v_ptrv(out);
    }
    case T_BYTEARRAY: {
        ByteArray *out = pyl_new_bytearray(vm, nullptr, 0);
        if (total) {
            bytearray_reserve(vm, out, (uint32_t)total);
            seq_fill_repeated((char *)out->data, (const char *)v_bl_data(a), len, total);
            out->size = (uint32_t)total;
        }
        return v_ptrv(out);
    }
    case T_STR: {
        Str *s = (Str *)o;
        const bool ascii = (s->h.marked & GC_ASCII) != 0;
        // 顺手填值：repeat 的码点数 = 源码点数 × 次数（非 ASCII 源的槽顺带算好；纯计算，无分配）
        const uint64_t cps = ascii ? 0 : (uint64_t)pyl_str_cplen_vm(vm, s) * (uint64_t)n;
        // 定长直建 + 自前缀倍增拷贝（同上方 bytes 分支）；原经 StrBuf 逐次 put，每段一次调用
        Str *out = pyl_str_alloc(vm, (uint32_t)total, !ascii);
        if (total)
            seq_fill_repeated(out->data, s->data, len, total);
        return v_ptrv(pyl_str_finalize(vm, out, (uint32_t)total, ascii, (uint32_t)cps));
    }
    case T_LIST: {
        List *l = (List *)o;
        List *tmp = total ? pyl_new_list_n(vm, (uint32_t)total) : pyl_new_list(vm);
        if (total) {
            memcpy(tmp->items, l->items, (size_t)len * sizeof(Value));
            tmp->size = (uint32_t)len;
            while (tmp->size < total) { // 自前缀倍增：只读已写好的 [0, size)，写到 [size, …)
                uint64_t chunk = tmp->size < total - tmp->size ? tmp->size : total - tmp->size;
                memcpy(tmp->items + tmp->size, tmp->items, (size_t)chunk * sizeof(Value));
                tmp->size += (uint32_t)chunk;
            }
            // 产物可能非 young 出生（PROPAGATE 期/清扫期/禁搬/超大）：批量拷贝后统一补屏障
            if (gc_fill_barrier_needed(vm, (GCObject *)tmp))
                for (uint32_t i = 0; i < tmp->size; i++)
                    gc_barrier(vm, (GCObject *)tmp, tmp->items[i]);
        }
        return v_ptrv(tmp);
    }
    case T_TUPLE: {
        // 直接建结果元组（原经临时 list 逐元素 push 再拷入元组）；倍增拷贝同上
        Tuple *t = (Tuple *)o;
        Tuple *out = (Tuple *)gc_alloc_nozero(vm, T_TUPLE, sizeof(Tuple) + (size_t)total * sizeof(Value));
        out->len = (uint32_t)total;
        out->hash_ok = 0;
        out->hash = 0;
        if (total) {
            memcpy(out->items, t->items, (size_t)len * sizeof(Value));
            uint64_t sz = len;
            while (sz < total) {
                uint64_t chunk = sz < total - sz ? sz : total - sz;
                memcpy(out->items + sz, out->items, (size_t)chunk * sizeof(Value));
                sz += chunk;
            }
            if (gc_fill_barrier_needed(vm, (GCObject *)out))
                for (uint32_t i = 0; i < out->len; i++)
                    gc_barrier(vm, (GCObject *)out, out->items[i]);
        }
        return v_ptrv(out);
    }
    default:
        return VAL_UNDEF;
    }
}

Value pyl_arith(VM &vm, Op op, Value a, Value b) {
    chk_def(vm, a);
    chk_def(vm, b);
    // datetime / timedelta 原生值对象快路径（零脚本帧、零属性回调）
    if ((v_is_ptr(a) && (v_ptr(a)->tt == T_DATETIME || v_ptr(a)->tt == T_TIMEDELTA)) ||
        (v_is_ptr(b) && (v_ptr(b)->tt == T_DATETIME || v_ptr(b)->tt == T_TIMEDELTA))) {
        Value dr = pyl_datetime_arith(vm, op, a, b);
        if (dr != VAL_UNDEF)
            return dr;
    }
    // 数值快路径前置：避开 ~15 个字符串/容器/集合特判分支
    if (v_is_int(a) && v_is_int(b)) {
        int64_t x = v_int(a), y = v_int(b);
        switch (op) {
        case OP_ADD:
            return pyl_int(vm, x + y);
        case OP_SUB:
            return pyl_int(vm, x - y);
        case OP_DIV:
            if (y == 0)
                pyl_error(vm, EXC_ZERODIV, "division by zero");
            return v_dblv((double)x / (double)y);
        case OP_IDIV: {
            if (y == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            int64_t q = x / y, r = x % y;
            if (r != 0 && ((r < 0) != (y < 0)))
                q--;
            return pyl_int(vm, q);
        }
        case OP_MOD: {
            if (y == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            int64_t r = x % y;
            if (r != 0 && ((r < 0) != (y < 0)))
                r += y;
            return pyl_int(vm, r);
        }
        case OP_BAND:
            return v_int48(x & y);
        case OP_BOR:
            return v_int48(x | y);
        case OP_BXOR:
            return v_int48(x ^ y);
        case OP_SHL:
            if (y < 0)
                pyl_error(vm, EXC_VALUE, "negative shift count");
            if (x >= 0 && y < 48) {
                __int128 r = (__int128)x << y;
                if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47))
                    return v_int48((int64_t)r);
            }
            break;
        case OP_SHR:
            if (y < 0)
                pyl_error(vm, EXC_VALUE, "negative shift count");
            if (y >= 48)
                return v_int48(x < 0 ? -1 : 0);
            return v_int48(x >> y);
        default:
            break;
        }
    } else if (v_is_double(a) && v_is_double(b)) {
        double x = v_dbl(a), y = v_dbl(b);
        switch (op) {
        case OP_ADD:
            return v_dblv(x + y);
        case OP_SUB:
            return v_dblv(x - y);
        case OP_MUL:
            return v_dblv(x * y);
        case OP_DIV:
            if (y == 0.0)
                pyl_error(vm, EXC_ZERODIV, "float division by zero");
            return v_dblv(x / y);
        case OP_IDIV:
            if (y == 0.0)
                pyl_error(vm, EXC_ZERODIV, "float floor division by zero");
            return v_dblv(floor(x / y));
        case OP_MOD: {
            if (y == 0.0)
                pyl_error(vm, EXC_ZERODIV, "float modulo");
            double r = fmod(x, y);
            if (r != 0.0 && ((r < 0) != (y < 0)))
                r += y;
            return v_dblv(r);
        }
        default:
            break;
        }
    }
    // "fmt % args"：printf 风格格式化（Python % 运算符）
    if (op == OP_MOD && v_is_ptr(a) && v_ptr(a)->tt == T_STR)
        return v_ptrv(str_percent_format(vm, (Str *)v_ptr(a), b));
    // mappingproxy 参与并集（CPython：mappingproxy 有 __or__/__ror__）：按底层字典。
    if (op == OP_BOR &&
        ((v_is_ptr(a) && v_ptr(a)->tt == T_MAPPINGPROXY) || (v_is_ptr(b) && v_ptr(b)->tt == T_MAPPINGPROXY))) {
        Root<Value> pa0(vm, a), pb0(vm, b);
        if (v_is_ptr(a) && v_ptr(a)->tt == T_MAPPINGPROXY)
            a = v_ptrv(((MappingProxy *)v_ptr(a))->d);
        if (v_is_ptr(b) && v_ptr(b)->tt == T_MAPPINGPROXY)
            b = v_ptrv(((MappingProxy *)v_ptr(b))->d);
        if (!(v_is_ptr(a) && v_ptr(a)->tt == T_DICT && v_is_ptr(b) && v_ptr(b)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for |: '%s' and '%s'", pyl_type_name(vm, a),
                      pyl_type_name(vm, b)); // CPython 报的也是解包后的 'dict'
        return pyl_arith(vm, op, a, b);
    }
    // dict 视图集合运算（仅 keys/items；values 报错）→ 物化 set 后按 set 运算
    if ((op == OP_BOR || op == OP_BAND || op == OP_SUB || op == OP_BXOR) && v_is_ptr(a) && v_ptr(a)->tt == T_DICTVIEW) {
        DictView *va = (DictView *)v_ptr(a);
        if (va->kind == 1)
            pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_values'",
                      op == OP_BOR    ? "|"
                      : op == OP_BAND ? "&"
                      : op == OP_SUB  ? "-"
                                      : "^");
        // 视图 → 物化 set：槽位换持产物（rebind 换值不换槽）——物化 set 跨递归 pyl_arith 保活
        Root<Value> pa(vm, a);
        Root<Value> pb(vm, b);
        Set *sa = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, va));
        pa.rebind(v_ptrv(sa));
        Value bv = pb.get(); // 物化 va 期间可触发搬迁：取 b 的当前地址
        Set *sb = nullptr;
        if (v_is_ptr(bv) && v_ptr(bv)->tt == T_SET) {
            sb = (Set *)v_ptr(bv);
        } else if (v_is_ptr(bv) && v_ptr(bv)->tt == T_DICTVIEW) {
            DictView *vb = (DictView *)v_ptr(bv);
            if (vb->kind == 1)
                pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_values'",
                          op == OP_BOR    ? "|"
                          : op == OP_BAND ? "&"
                          : op == OP_SUB  ? "-"
                                          : "^");
            sb = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, vb));
            pb.rebind(v_ptrv(sb));
        }
        Value r;
        if (sb) {
            r = pyl_arith(vm, op, pa.get(), pb.get()); // 物化过程中 sa/sb 可能搬迁：从根槽重取
        } else {
            pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_keys' and '%s'",
                      op == OP_BOR    ? "|"
                      : op == OP_BAND ? "&"
                      : op == OP_SUB  ? "-"
                                      : "^",
                      pyl_type_name(vm, bv));
            r = VAL_NONE;
        }
        return r;
    }
    // 序列语义：str+str / list+list / tuple+tuple / 序列*int
    if (op == OP_ADD && v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == v_ptr(b)->tt) {
        switch (v_ptr(a)->tt) {
        case T_STR: {
            Str *x = (Str *)v_ptr(a), *y = (Str *)v_ptr(b);
            uint64_t total64 = (uint64_t)x->len + y->len;
            if (total64 > 0x7FFFFFFFu)
                pyl_error(vm, EXC_MEMORY, "string too large");
            uint32_t total = (uint32_t)total64;
            // ASCII 与否必须在分配前定（非 ASCII 结果的尾部要多分配码点长度槽）：
            // 两操作数都带 GC_ASCII 则结果必是 ASCII；否则按可能非 ASCII 分配，拷完再按字节复核。
            bool ascii = (x->h.marked & GC_ASCII) && (y->h.marked & GC_ASCII);
            // 顺手填值：拼接的码点数 = 两段码点数之和（纯计算，无分配）
            const uint64_t cps = ascii ? 0 : (uint64_t)pyl_str_cplen_vm(vm, x) + pyl_str_cplen_vm(vm, y);
            // 定长直建：总长已知，直接分配结果串并拷入两段（免 StrBuf 临时块/栈缓冲与二次拷贝）。
            // gc_alloc 失败即抛、内部不跑 GC，分配后 x/y 仍有效。
            Str *out = pyl_str_alloc(vm, total, !ascii);
            if (x->len)
                memcpy(out->data, x->data, x->len);
            if (y->len)
                memcpy(out->data + x->len, y->data, y->len);
            ascii = ascii || str_bytes_are_ascii(out->data, total);
            return v_ptrv(pyl_str_finalize(vm, out, total, ascii, (uint32_t)cps));
        }
        case T_LIST: {
            List *x = (List *)v_ptr(a), *y = (List *)v_ptr(b);
            uint64_t tot = (uint64_t)x->size + (uint64_t)y->size;
            if (tot > 0x7FFFFFFFu)
                pyl_error(vm, EXC_OVERFLOW, "list concat overflow");
            List *out = tot ? pyl_new_list_n(vm, (uint32_t)tot) : pyl_new_list(vm);
            if (tot) {
                if (x->size)
                    memcpy(out->items, x->items, (size_t)x->size * sizeof(Value));
                if (y->size)
                    memcpy(out->items + x->size, y->items, (size_t)y->size * sizeof(Value));
                out->size = (uint32_t)tot;
                if (gc_fill_barrier_needed(vm, (GCObject *)out)) {
                    for (uint32_t i = 0; i < out->size; i++)
                        gc_barrier(vm, (GCObject *)out, out->items[i]);
                }
            }
            return v_ptrv(out);
        }
        case T_TUPLE: {
            Tuple *x = (Tuple *)v_ptr(a), *y = (Tuple *)v_ptr(b);
            uint64_t tot = (uint64_t)x->len + (uint64_t)y->len;
            if (tot > 0x7FFFFFFFu)
                pyl_error(vm, EXC_OVERFLOW, "tuple concat overflow");
            Tuple *t = (Tuple *)gc_alloc_nozero(vm, T_TUPLE, sizeof(Tuple) + (size_t)tot * sizeof(Value));
            t->len = (uint32_t)tot;
            t->hash_ok = 0;
            t->hash = 0;
            if (x->len)
                memcpy(t->items, x->items, (size_t)x->len * sizeof(Value));
            if (y->len)
                memcpy(t->items + x->len, y->items, (size_t)y->len * sizeof(Value));
            // 产物可能非 young 出生（PROPAGATE 期/清扫期/禁搬/超大）：批量拷贝后补屏障
            if (gc_fill_barrier_needed(vm, (GCObject *)t))
                for (uint32_t i = 0; i < t->len; i++)
                    gc_barrier(vm, (GCObject *)t, t->items[i]);
            return v_ptrv(t);
        }
        default:
            break;
        }
    }
    // bytes 族拼接：跨型可拼，结果类型随左操作数（CPython 一致）
    if (op == OP_ADD && v_is_byteslike(a) && v_is_byteslike(b)) {
        if (v_ptr(a)->tt == T_BYTES)
            return v_ptrv(pyl_bytes_concat(vm, v_bl_data(a), v_bl_len(a), v_bl_data(b), v_bl_len(b)));
        uint32_t an = v_bl_len(a), bn = v_bl_len(b);
        if ((uint64_t)an + bn > 0x7FFFFFFFu)
            pyl_error(vm, EXC_MEMORY, "bytearray too large");
        ByteArray *out = pyl_new_bytearray(vm, v_bl_data(a), an);
        bytearray_reserve(vm, out, an + bn);
        if (bn)
            memcpy(out->data + an, v_bl_data(b), bn);
        out->size = an + bn;
        return v_ptrv(out);
    }
    // set 运算：| & - ^（结果 frozen 随左操作数，与 Python 类型规则一致）
    if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == T_SET && v_ptr(b)->tt == T_SET &&
        (op == OP_BOR || op == OP_BAND || op == OP_SUB || op == OP_BXOR)) {
        // 构造窗：dict_set/dict_get 的实例键 __hash__/__eq__ 可重入并搬迁。xa/ya 只作生命期根，
        // 每轮从根槽重取最新地址——源集合的裸指针不得跨重入调用沿用。
        Root<Value> pa(vm, a), pb(vm, b);
        auto X = [&]() -> Set * { return (Set *)v_ptr(pa.get()); };
        auto Y = [&]() -> Set * { return (Set *)v_ptr(pb.get()); };
        Root<Set> out(vm, pyl_new_set(vm, ((Set *)v_ptr(pa.get()))->frozen != 0));
        // int48/str 同型键快路径：一次预留 + 无根/无搬运插入/查询（集合基准主路径）。
        {
            int kx = 0, ky = 0;
            if (dict_keys_homogeneous_fast(X()->items, &kx) && dict_keys_homogeneous_fast(Y()->items, &ky) &&
                (kx == 0 || ky == 0 || kx == ky)) {
                uint32_t nx = X()->items->elive, ny = Y()->items->elive;
                uint32_t need = 0;
                if (op == OP_BOR)
                    need = nx + ny;
                else if (op == OP_BAND)
                    need = nx < ny ? nx : ny;
                else if (op == OP_SUB)
                    need = nx;
                else
                    need = nx + ny;
                bool cloned_x = false;
                if (op == OP_BOR && nx >= 16 && nx >= ny && X()->items->dead == 0 && !X()->items->generic &&
                    X()->items->esize == nx && X()->items->head == 0) {
                    cloned_x = dict_clone_plain(vm, v_ptrv(out->items), v_ptrv(X()->items));
                }
                if (need > DICT_INLINE_ECAP)
                    dict_reserve(vm, ::pyl::root_arg<Dict>(vm, out->items), need);
                Dict *od = out->items;
                bool cap_ok = need == 0 || need <= DICT_INLINE_ECAP ||
                              (od->ecap >= need && (uint64_t)od->icap >= (uint64_t)need * 2u);
                bool failed = false;
                if (cap_ok) {
                    NoGCGuard ng(vm);
                    Value vo;
                    if (op == OP_BOR) {
                        for (int pass = (cloned_x ? 1 : 0); pass < 2 && !failed; pass++) {
                            Set *s = pass == 0 ? X() : Y();
                            for (uint32_t i = 0; i < s->items->esize; i++) {
                                Value k = s->items->entries[i].k;
                                if (k == VAL_UNDEF)
                                    continue;
                                if (dict_try_set_fast(vm, od, k, VAL_NONE) == 0) {
                                    failed = true;
                                    break;
                                }
                            }
                        }
                    } else if (op == OP_BAND) {
                        for (uint32_t i = 0; i < X()->items->esize && !failed; i++) {
                            Value k = X()->items->entries[i].k;
                            if (k == VAL_UNDEF)
                                continue;
                            if (dict_try_get_fast(Y()->items, k, &vo)) {
                                if (dict_try_set_fast(vm, od, k, VAL_NONE) == 0)
                                    failed = true;
                            }
                        }
                    } else if (op == OP_SUB) {
                        for (uint32_t i = 0; i < X()->items->esize && !failed; i++) {
                            Value k = X()->items->entries[i].k;
                            if (k == VAL_UNDEF)
                                continue;
                            if (!dict_try_get_fast(Y()->items, k, &vo)) {
                                if (dict_try_set_fast(vm, od, k, VAL_NONE) == 0)
                                    failed = true;
                            }
                        }
                    } else { // OP_BXOR
                        for (uint32_t i = 0; i < X()->items->esize && !failed; i++) {
                            Value k = X()->items->entries[i].k;
                            if (k == VAL_UNDEF)
                                continue;
                            if (!dict_try_get_fast(Y()->items, k, &vo))
                                if (dict_try_set_fast(vm, od, k, VAL_NONE) == 0)
                                    failed = true;
                        }
                        for (uint32_t i = 0; i < Y()->items->esize && !failed; i++) {
                            Value k = Y()->items->entries[i].k;
                            if (k == VAL_UNDEF)
                                continue;
                            if (!dict_try_get_fast(X()->items, k, &vo))
                                if (dict_try_set_fast(vm, od, k, VAL_NONE) == 0)
                                    failed = true;
                        }
                    }
                } else {
                    failed = true;
                }
                if (!failed)
                    return v_ptrv(out);
                out.set(pyl_new_set(vm, ((Set *)v_ptr(pa.get()))->frozen != 0)); // 中途失败：重置后走通用循环
            }
        }
        Value vo;
        switch (op) {
        case OP_BOR:
            for (uint32_t i = 0; i < X()->items->esize; i++) { // nogc: 每轮只调 dict_set，本轮不产出对象
                Set *xs = X();
                Value k = xs->items->entries[i].k;
                if (k == VAL_UNDEF)
                    continue;
                Root<Value> pk(vm, k);
                dict_set(vm, ::pyl::root_arg(vm, out->items), k, VAL_NONE);
            }
            for (uint32_t i = 0; i < Y()->items->esize; i++) { // nogc: 同上
                Set *ys = Y();
                Value k = ys->items->entries[i].k;
                if (k == VAL_UNDEF)
                    continue;
                Root<Value> pk(vm, k);
                dict_set(vm, ::pyl::root_arg(vm, out->items), k, VAL_NONE);
            }
            break;
        case OP_BAND:
            for (uint32_t i = 0; i < X()->items->esize; i++) { // nogc: 每轮只调 dict_get，本轮不产出对象
                Set *xs = X();
                Value k = xs->items->entries[i].k;
                if (k == VAL_UNDEF)
                    continue;
                Root<Value> pk(vm, k);
                if (dict_get(vm, ::pyl::root_arg(vm, Y()->items), k, &vo))
                    dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
            }
            break;
        case OP_SUB:
            for (uint32_t i = 0; i < X()->items->esize; i++) { // nogc: 每轮只调 dict_get，本轮不产出对象
                Set *xs = X();
                Value k = xs->items->entries[i].k;
                if (k == VAL_UNDEF)
                    continue;
                Root<Value> pk(vm, k);
                if (!dict_get(vm, ::pyl::root_arg(vm, Y()->items), k, &vo))
                    dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
            }
            break;
        case OP_BXOR:
            for (uint32_t i = 0; i < X()->items->esize; i++) { // nogc: 每轮只调 dict_set，本轮不产出对象
                Set *xs = X();
                Value k = xs->items->entries[i].k;
                if (k == VAL_UNDEF)
                    continue;
                Root<Value> pk(vm, k);
                if (!dict_get(vm, ::pyl::root_arg(vm, Y()->items), k, &vo))
                    dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
            }
            for (uint32_t i = 0; i < Y()->items->esize; i++) { // nogc: 每轮只调 dict_set，本轮不产出对象
                Set *ys = Y();
                Value k = ys->items->entries[i].k;
                if (k == VAL_UNDEF)
                    continue;
                Root<Value> pk(vm, k);
                if (!dict_get(vm, ::pyl::root_arg(vm, X()->items), k, &vo))
                    dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
            }
            break;
        default:
            break;
        }
        return v_ptrv(out);
    }
    // dict | dict 合并（3.9）：新 dict 右键覆盖左（{**a, **b} 同型；|= 原位已有）
    if (op == OP_BOR && v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == T_DICT && v_ptr(b)->tt == T_DICT) {
        Root<Value> pa(vm, a);
        Root<Value> pb(vm, b);
        auto X = [&]() -> Dict * { return (Dict *)v_ptr(pa.get()); };
        auto Y = [&]() -> Dict * { return (Dict *)v_ptr(pb.get()); };
        Root<Dict> out(vm, pyl_new_dict(vm));
        if (!dict_clone_plain(vm, out.value(), a) || !dict_merge_plain(vm, out.value(), b)) {
            for (uint32_t i = 0; i < X()->esize; i++) { // 源字典可被键 __hash__ 重入搬迁：每轮重取
                Dict *xs = X();
                if (xs->entries[i].k == VAL_UNDEF)
                    continue;
                Value k = xs->entries[i].k, v = xs->entries[i].v; // 键、值钉住再进 dict_set（同上）
                Root<Value> pk(vm, k);
                Root<Value> pv(vm, v);
                dict_set(vm, ::pyl::root_arg(vm, out), k, v);
            }
            for (uint32_t i = 0; i < Y()->esize; i++) { // 同上
                Dict *ys = Y();
                if (ys->entries[i].k == VAL_UNDEF)
                    continue;
                Value k = ys->entries[i].k, v = ys->entries[i].v;
                Root<Value> pk(vm, k);
                Root<Value> pv(vm, v);
                dict_set(vm, ::pyl::root_arg(vm, out), k, v);
            }
        }
        return v_ptrv(out);
    }
    if (op == OP_MUL) { // 序列重复：seq * n 与 n * seq 共用 seq_repeat（两个顺序都试）
        int64_t n;
        if (v_is_ptr(a) && v_as_int64(vm, b, &n)) {
            Value r = seq_repeat(vm, a, n);
            if (r != VAL_UNDEF)
                return r;
        }
        if (v_is_ptr(b) && v_as_int64(vm, a, &n)) {
            Value r = seq_repeat(vm, b, n);
            if (r != VAL_UNDEF)
                return r;
        }
    }
    if (op == OP_ADD && v_is_ptr(a) && v_ptr(a)->tt == T_ARRAY) {
        if (!(v_is_ptr(b) && v_ptr(b)->tt == T_ARRAY))
            pyl_error(vm, EXC_TYPE, "can only append array (not \"%s\") to array", pyl_type_name(vm, b));
        return v_ptrv(arr_concat(vm, (Array *)v_ptr(a), (Array *)v_ptr(b)));
    }
    if (op == OP_MUL && v_is_ptr(a) && v_ptr(a)->tt == T_ARRAY) {
        int64_t n;
        if (!v_as_int64(vm, b, &n))
            pyl_error(vm, EXC_TYPE, "can't multiply array by non-int");
        return v_ptrv(arr_repeat(vm, (Array *)v_ptr(a), n));
    }
    if (op >= OP_BAND && op <= OP_SHR) { // 位运算仅整数
        if ((v_is_bigint(a) || v_is_bigint(b)) && v_is_int_kind(vm, a) && v_is_int_kind(vm, b)) {
            if (op == OP_BAND || op == OP_BOR || op == OP_BXOR)
                return big_bitwise_op(vm, op, bi_of_value(vm, a), bi_of_value(vm, b));
            if (op == OP_SHL || op == OP_SHR) {
                if (v_is_bigint(b)) { // 计数超出 int64：装不下就一定 ≥ 2^63 或为负
                    if (bi_of_value(vm, b)->neg)
                        pyl_error(vm, EXC_VALUE, "negative shift count");
                    if (op == OP_SHR) { // 右移 ≥ 2^63 位：按地板语义得 0 / -1
                        int64_t ia = 0;
                        bool neg = v_is_bigint(a) ? bi_of_value(vm, a)->neg != 0 : (v_as_int64(vm, a, &ia) && ia < 0);
                        return pyl_int(vm, neg ? -1 : 0);
                    }
                    pyl_error(vm, EXC_OVERFLOW, "shift result too large (over 100000000 bits)");
                }
                int64_t n;
                if (!v_as_int64(vm, b, &n))
                    pyl_error(vm, EXC_TYPE, "shift count must be int");
                return big_shift(vm, bi_of_value(vm, a), n, op == OP_SHL); // 负计数由它报 ValueError
            }
        }
        int64_t ia, ib;
        if (v_as_int64(vm, a, &ia) && v_as_int64(vm, b, &ib)) {
            switch (op) {
            case OP_BAND:
                return pyl_int(vm, ia & ib);
            case OP_BOR:
                return pyl_int(vm, ia | ib);
            case OP_BXOR:
                return pyl_int(vm, ia ^ ib);
            case OP_SHL: {
                if (ib < 0)
                    pyl_error(vm, EXC_VALUE, "negative shift count");
                // 负数左移在 C++ 是 UB（即便落在 __int128）：直接走 bigint 任意精度路径。
                if (ia < 0)
                    return big_shift(vm, bi_from_i64(vm, ia), ib, true);
                if (ib >= 62)
                    return big_shift(vm, bi_from_i64(vm, ia), ib, true);
                __int128 r = (__int128)ia << ib;
                if (r > (__int128)INT64_MAX || r < (__int128)INT64_MIN)
                    return big_shift(vm, bi_from_i64(vm, ia), ib, true);
                return pyl_int(vm, (int64_t)r);
            }
            case OP_SHR: {
                if (ib < 0)
                    pyl_error(vm, EXC_VALUE, "negative shift count");
                if (ib >= 64)
                    return pyl_int(vm, ia < 0 ? -1 : 0);
                return pyl_int(vm, ia >> ib);
            }
            default:
                break;
            }
        }
        Value br = dunder_arith(vm, op, a, b);
        if (br != VAL_UNDEF)
            return br;
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'", arith_name(op),
                  pyl_type_name(vm, a), pyl_type_name(vm, b));
    }

    if ((v_is_decimal(a) || v_is_decimal(b)) &&
        (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV || op == OP_IDIV || op == OP_MOD || op == OP_POW))
        return dec_arith(vm, op, a, b);

    if ((v_is_double(a) || v_is_double(b)) &&
        !((v_is_ptr(a) && (v_ptr(a)->tt == T_INSTANCE || v_ptr(a)->tt == T_DECIMAL)) ||
          (v_is_ptr(b) && (v_ptr(b)->tt == T_INSTANCE || v_ptr(b)->tt == T_DECIMAL)))) {
        double x, y;
        if (v_as_double_chk(vm, a, &x) && v_as_double_chk(vm, b, &y))
            switch (op) {
            case OP_ADD:
                return v_dblv(x + y);
            case OP_SUB:
                return v_dblv(x - y);
            case OP_MUL:
                return v_dblv(x * y);
            case OP_DIV:
                if (y == 0.0)
                    pyl_error(vm, EXC_ZERODIV, "float division by zero");
                return v_dblv(x / y);
            case OP_IDIV:
                if (y == 0.0)
                    pyl_error(vm, EXC_ZERODIV, "float floor division by zero");
                return v_dblv(floor(x / y));
            case OP_MOD: {
                if (y == 0.0)
                    pyl_error(vm, EXC_ZERODIV, "float modulo");
                double r = fmod(x, y);
                if (r != 0.0 && ((r < 0) != (y < 0)))
                    r += y;
                return v_dblv(r);
            }
            case OP_POW:
                // CPython：0.0 的负数次幂抛 ZeroDivisionError（pow 本身返回 inf）
                if (x == 0.0 && y < 0.0)
                    pyl_error(vm, EXC_ZERODIV, "0.0 cannot be raised to a negative power");
                return v_dblv(pow(x, y));
            default:
                break;
            }
    }

    if ((v_is_bigint(a) || v_is_bigint(b)) && v_is_int_kind(vm, a) && v_is_int_kind(vm, b) &&
        (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV || op == OP_IDIV || op == OP_MOD || op == OP_POW))
        return big_arith(vm, op, bi_of_value(vm, a), bi_of_value(vm, b));

    int64_t ia, ib;
    if (v_as_int64(vm, a, &ia) && v_as_int64(vm, b, &ib)) {
        // i64 溢出 → 晋升 bigint
        auto wrap128 = [&](__int128 r) -> Value {
            if (r > (__int128)INT64_MAX || r < (__int128)INT64_MIN)
                return big_arith(vm, op, bi_from_i64(vm, ia), bi_from_i64(vm, ib));
            return pyl_int(vm, (int64_t)r);
        };
        switch (op) {
        case OP_ADD:
            return wrap128((__int128)ia + ib);
        case OP_SUB:
            return wrap128((__int128)ia - ib);
        case OP_MUL:
            return wrap128((__int128)ia * ib);
        case OP_DIV:
            if (ib == 0)
                pyl_error(vm, EXC_ZERODIV, "division by zero");
            return v_dblv((double)ia / (double)ib);
        case OP_IDIV: {
            if (ib == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            if (ia == INT64_MIN && ib == -1) // |q| = 2^63 超 i64 → bigint
                return big_arith(vm, OP_IDIV, bi_from_i64(vm, ia), bi_from_i64(vm, ib));
            int64_t q = ia / ib;
            if ((ia % ib != 0) && ((ia < 0) != (ib < 0)))
                q--;
            return pyl_int(vm, q);
        }
        case OP_MOD: {
            if (ib == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            if (ia == INT64_MIN && ib == -1)
                return pyl_int(vm, 0);
            int64_t r = ia % ib;
            if (r != 0 && ((r < 0) != (ib < 0)))
                r += ib;
            return pyl_int(vm, r);
        }
        case OP_POW: {
            if (ib < 0) {
                if (ia == 0)
                    pyl_error(vm, EXC_ZERODIV, "zero to a negative power");
                return v_dblv(pow((double)ia, (double)ib));
            }
            if (ia == 0)
                return pyl_int(vm, ib == 0 ? 1 : 0);
            if (ia == 1)
                return pyl_int(vm, 1);
            if (ia == -1)
                return pyl_int(vm, (ib & 1) ? -1 : 1);
            __int128 r = 1, b128 = ia;
            int64_t e = ib;
            while (e > 0) {
                if (e & 1) {
                    r *= b128;
                    if (r > (__int128)INT64_MAX || r < (__int128)INT64_MIN)
                        return big_pow_i(vm, ia, ib); // 晋升：以原值精确重算
                }
                e >>= 1;
                if (e) {
                    // 平方前界检：|b128|>floor(sqrt(INT64_MAX)) 则平方超 INT64_MAX，后续 r*=b128 可溢出 int128 回绕为 0
                    if (b128 > 3037000499ll || b128 < -3037000499ll)
                        return big_pow_i(vm, ia, ib);
                    b128 *= b128;
                }
            }
            return pyl_int(vm, (int64_t)r);
        }
        default:
            break;
        }
    }

    Value r = dunder_arith(vm, op, a, b);
    if (r != VAL_UNDEF)
        return r;
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'", arith_name(op), pyl_type_name(vm, a),
              pyl_type_name(vm, b));
}

Value pyl_unary(VM &vm, Op op, Value a) {
    chk_def(vm, a);
    if (op == OP_ADD) { // 一元正号（OP_NEG k=1）：+True→int 1、数值/Decimal 原值、__pos__
        if (v_is_bool(a))
            return pyl_int(vm, a == VAL_TRUE ? 1 : 0);
        if (v_is_int(a))
            return a;
        int64_t i;
        if (v_as_int64(vm, a, &i))
            return pyl_int(vm, i);
        if (v_is_bigint(a))
            return a;
        if (v_is_double(a))
            return a;
        if (v_is_decimal(a))
            return dec_unary(vm, OP_ADD, a);
        if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
            Instance *in = (Instance *)v_ptr(a);
            Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__pos__"));
            if (f != VAL_UNDEF)
                return pyl_call(vm, f, &a, 1); // 同 __neg__：NotImplemented 原样返回
        }
        pyl_error(vm, EXC_TYPE, "bad operand type for unary +: '%s'", pyl_type_name(vm, a));
    }
    if (op == OP_NEG) {
        if (v_is_int(a))
            return pyl_int(vm, -v_int(a));
        int64_t i;
        if (v_as_int64(vm, a, &i)) {
            if (i == INT64_MIN)
                return big_arith(vm, OP_MUL, bi_from_i64(vm, i), bi_from_i64(vm, -1));
            return pyl_int(vm, -i);
        }
        if (v_is_bigint(a)) // 符号翻转（canonical：可能降回 i64）
            return big_arith(vm, OP_MUL, bi_of_value(vm, a), bi_from_i64(vm, -1));
        if (v_is_double(a))
            return v_dblv(-v_dbl(a));
        if (v_is_decimal(a))
            return dec_unary(vm, OP_SUB, a);
        if (v_is_ptr(a) && v_ptr(a)->tt == T_TIMEDELTA)
            return pyl_timedelta_neg(vm, a);
        if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
            Instance *in = (Instance *)v_ptr(a);
            Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__neg__"));
            if (f != VAL_UNDEF)
                return pyl_call(vm, f, &a, 1); // NotImplemented 原样返回（CPython 3.12 一元运算不回落不报错）
        }
        pyl_error(vm, EXC_TYPE, "bad operand type for unary -: '%s'", pyl_type_name(vm, a));
    }
    if (op == OP_BNOT) {
        if (v_is_bigint(a))
            return big_bnot(vm, (BigInt *)v_ptr(a));
        int64_t i;
        if (v_as_int64(vm, a, &i))
            return pyl_int(vm, ~i);
        if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
            Instance *in = (Instance *)v_ptr(a);
            Value self = a;
            Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__invert__"));
            if (f != VAL_UNDEF)
                return pyl_call(vm, f, &self, 1); // 同 __neg__：NotImplemented 原样返回
        }
        pyl_error(vm, EXC_TYPE, "bad operand type for unary ~: '%s'", pyl_type_name(vm, a));
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for unary operator");
}

// ============ B 轨 dst 重载：算毕经恒稳 ci 写回 ============
// 单点写回在函数完全返回之后——核心体内一切重入窗口（元方法/gc_pin/构造）天然覆盖；VM 循环 OP 体据此退化为无指针一行式
Value pyl_arith(VM &vm, Op op, Value a, Value b, uint32_t dst) {
    Value r = pyl_arith(vm, op, a, b);
    PYL_WB(vm, dst, r);
    return r;
}
Value pyl_arith_inplace(VM &vm, Op op, Value a, Value b, uint32_t dst) {
    Value r = pyl_arith_inplace(vm, op, a, b);
    PYL_WB(vm, dst, r);
    return r;
}
Value pyl_unary(VM &vm, Op op, Value a, uint32_t dst) {
    Value r = pyl_unary(vm, op, a);
    PYL_WB(vm, dst, r);
    return r;
}

} // namespace pyl
