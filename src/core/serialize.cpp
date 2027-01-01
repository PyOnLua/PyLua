// serialize.cpp — 对象序列化 native 底座。

#include "../pyl.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace pyl {

namespace {

#define SR_ARG(i) (vm.co->vs.slots[args_base + (i)])

// 实例类的限定名成分（__module__ 与 __qualname__）：任一缺失/为空 → false（调用方按不支持处理）。
// 键口径与 pyl_ser_register 一致：<module>.<qualname>。
static bool type_qual_parts(VM &vm, Type *t, Str **mod, Str **qn) {
    if (!t || !t->dict)
        return false;
    Value mv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__module__"), &mv))
        return false;
    if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_STR)
        return false;
    Str *m = (Str *)v_ptr(mv);
    Str *q = t->qualname ? t->qualname : t->name;
    if (!m->len || !q || !q->len)
        return false;
    *mod = m;
    *qn = q;
    return true;
}

// 编码期 memo 表：指针 → 首次访问序号。生命周期限于单次 dumps：
// 栈内联 64 槽开放寻址，首次遇到 memo 根才初始化；超过负载阈值再堆扩容。
// 常规小消息的容器记忆零堆分配（仅扩容时 new[]/delete[]）。
struct MemoTable {
    struct Slot {
        GCObject *key;
        uint32_t idx;
    };
    enum : uint32_t { kInlineCap = 64, kLoadPct = 70 };
    Slot inline_slots[kInlineCap];
    Slot *slots = nullptr; // nullptr = 尚未启用（延迟到首个容器/实例）
    uint32_t cap = 0;
    uint32_t n = 0;

    MemoTable() = default;
    MemoTable(const MemoTable &) = delete;
    MemoTable &operator=(const MemoTable &) = delete;
    ~MemoTable() { release(); }

    static uint32_t hash_ptr(const GCObject *o) {
        uint64_t x = (uint64_t)(uintptr_t)o >> 4; // 去掉对象对齐低位
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL; // 混洗低位，防幂次取模聚簇
        x ^= x >> 29;
        return (uint32_t)x;
    }

    void enable() {
        slots = inline_slots;
        cap = kInlineCap;
        for (uint32_t i = 0; i < cap; i++) {
            slots[i].key = nullptr;
            slots[i].idx = 0;
        }
    }

    bool find(GCObject *o, uint32_t *out) const {
        if (!slots)
            return false;
        uint32_t mask = cap - 1;
        uint32_t i = hash_ptr(o) & mask;
        for (;;) {
            GCObject *k = slots[i].key;
            if (!k)
                return false;
            if (k == o) {
                *out = slots[i].idx;
                return true;
            }
            i = (i + 1) & mask;
        }
    }

    void place(GCObject *o, uint32_t idx) {
        uint32_t mask = cap - 1;
        uint32_t i = hash_ptr(o) & mask;
        while (slots[i].key)
            i = (i + 1) & mask;
        slots[i].key = o;
        slots[i].idx = idx;
    }

    void grow() {
        uint32_t old_cap = cap;
        Slot *old = slots;
        uint32_t new_cap = old_cap * 2;
        Slot *ns = new Slot[new_cap](); // 失败抛 bad_alloc：旧表保持原样，由清理路径释放
        slots = ns;
        cap = new_cap;
        for (uint32_t i = 0; i < old_cap; i++)
            if (old[i].key)
                place(old[i].key, old[i].idx);
        if (old != inline_slots)
            delete[] old;
    }

    void put(GCObject *o) { // 只插入新键；idx 按首次访问顺序递增（与旧 map.size() 同序）
        if (!slots)
            enable();
        if ((uint64_t)(n + 1) * 100 > (uint64_t)cap * kLoadPct)
            grow();
        place(o, n);
        n++;
    }

    void release() {
        if (slots && slots != inline_slots)
            delete[] slots;
        slots = nullptr;
        cap = 0;
        n = 0;
    }
};

// ---------------- v4 线格式常量与数组规范宽度 ----------------
enum : uint8_t {
    ST_NONE = 0x00,
    ST_FALSE = 0x01,
    ST_TRUE = 0x02,
    ST_INT = 0x03,
    ST_BIGINT = 0x04,
    ST_FLOAT = 0x05,
    ST_STR = 0x06,
    ST_DECIMAL = 0x07,
    // 0x08：原 u32str（类型已删除）；编号保留不复用，解码按未知标记报错
    ST_BYTES = 0x09,
    ST_BYTEARRAY = 0x0A,
    ST_ARRAY = 0x0B,
    ST_RANGE = 0x0C,
    ST_LIST = 0x0D,
    ST_TUPLE = 0x0E,
    ST_DICT = 0x0F,
    ST_SET = 0x10,
    ST_FROZENSET = 0x11,
    ST_INSTANCE = 0x12,
    ST_REF = 0x13,
};

// array 规范宽度：l/L 固定按 LP64 语义 8 字节，与平台 sizeof(long) 无关；'u' 不支持。
static uint8_t arr_canon_width(char tc) {
    switch (tc) {
    case 'b':
    case 'B':
        return 1;
    case 'h':
    case 'H':
        return 2;
    case 'i':
    case 'I':
    case 'f':
        return 4;
    case 'l':
    case 'L':
    case 'q':
    case 'Q':
    case 'd':
        return 8;
    default:
        return 0;
    }
}
static bool host_is_le() {
    static const bool le = ([]() {
        uint16_t x = 1;
        return *(const uint8_t *)&x == 1;
    })();
    return le;
}
static uint64_t load_native_u64(const uint8_t *p, uint8_t isz) {
    uint64_t u = 0;
    if (host_is_le()) {
        if (isz)
            memcpy(&u, p, isz);
    } else {
        for (uint8_t k = 0; k < isz; k++)
            u = (u << 8) | p[k];
    }
    return u;
}
static void store_native_u64(uint8_t *p, uint8_t isz, uint64_t u) {
    if (host_is_le()) {
        if (isz)
            memcpy(p, &u, isz);
    } else {
        for (uint8_t k = 0; k < isz; k++)
            p[k] = (uint8_t)(u >> (8 * (isz - 1 - k)));
    }
}
// BigInt 装得下 i64 时取值（2^30 limb 布局；装不下返回 false，编码按 ST_BIGINT）。
static bool ser_bi_as_i64(const BigInt *b, int64_t *out) {
    if (b->len == 0) {
        *out = 0;
        return true;
    }
    if (b->len > 3)
        return false;
    unsigned __int128 m = (unsigned __int128)b->limbs[0];
    if (b->len >= 2)
        m |= (unsigned __int128)b->limbs[1] << 30;
    if (b->len >= 3)
        m |= (unsigned __int128)b->limbs[2] << 60;
    if (b->neg) {
        if (m > (unsigned __int128)INT64_MAX + 1)
            return false;
        *out = m == (unsigned __int128)INT64_MAX + 1 ? INT64_MIN : -(int64_t)m;
    } else {
        if (m > (unsigned __int128)INT64_MAX)
            return false;
        *out = (int64_t)m;
    }
    return true;
}

// ---------------- 编码器 ----------------
struct SerEnc {
    struct TypeHookEnt {
        Type *t = nullptr;
        Value f = VAL_UNDEF;
        uint32_t epoch = 0;
    };
    VM &vm;
    StrBuf sb;
    MemoTable memo;          // 指针 → memo 序号
    TypeHookEnt gs_cache[4]; // __getstate__ 按类型缓存
    int depth = 0;

    explicit SerEnc(VM &v) : vm(v) { sb.init(); }
    ~SerEnc() { sb.free_buf(vm); }

    [[noreturn]] void fail_type(const char *t) {
        // 【审计 P1 2026-11-22】freeze/缓冲清理统一交入口 catch/RAII 落地（SbGuard +
        // freeze--）：此处散点解冻与落地并存会双重递减
        pyl_error(vm, EXC_TYPE, "cannot serialize %s", t);
    }
    void put_uleb(uint64_t x) {
        char b[10];
        uint32_t n = 0;
        do {
            uint8_t y = (uint8_t)(x & 0x7F);
            x >>= 7;
            if (x)
                y |= 0x80;
            b[n++] = (char)y;
        } while (x);
        sb.put(vm, b, n);
    }
    void put_zigzag(int64_t x) {
        uint64_t u = ((uint64_t)x << 1) ^ (x < 0 ? ~(uint64_t)0 : 0);
        put_uleb(u);
    }
    void put_raw(const void *p, uint32_t n) {
        if (n)
            sb.put(vm, (const char *)p, n);
    }
    void put_len(uint32_t n) { put_uleb(n); }
    void put_u64le(uint64_t x) {
        char b[8];
        for (int k = 0; k < 8; k++)
            b[k] = (char)((x >> (8 * k)) & 0xFF);
        sb.put(vm, b, 8);
    }
    void emit_memo_get(uint32_t idx) {
        sb.putc1(vm, (char)ST_REF);
        put_uleb(idx);
    }
    void enc_array(Array *a) {
        char tc = arr_typecode_char(a);
        uint8_t cw = arr_canon_width(tc);
        if (!cw)
            pyl_error(vm, EXC_VALUE, "serialize: unsupported array typecode");
        uint32_t sz = a->size;
        if ((uint64_t)sz * cw > 0xFFFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "serialize: array too large");
        sb.putc1(vm, (char)ST_ARRAY);
        sb.putc1(vm, tc);
        put_len(sz);
        if (!sz)
            return;
        uint8_t isz = arr_itemsize(a);
        if (isz == cw && host_is_le()) { // 同宽小端：整块 memcpy 快路径
            put_raw(a->data, (uint32_t)((uint64_t)sz * cw));
            return;
        }
        bool is_float = (tc == 'f' || tc == 'd');
        bool is_signed = (tc == 'b' || tc == 'h' || tc == 'i' || tc == 'l' || tc == 'q');
        for (uint32_t k = 0; k < sz; k++) {
            const uint8_t *p = a->data + (size_t)k * isz;
            uint64_t bits;
            if (is_float) {
                if (cw == 4) {
                    uint32_t u;
                    memcpy(&u, p, 4);
                    bits = u;
                } else {
                    uint64_t u;
                    memcpy(&u, p, 8);
                    bits = u;
                }
            } else {
                bits = load_native_u64(p, isz);
                if (is_signed && isz < cw && isz < 8) { // LLP64 的 l：符号扩展到规范 8 字节
                    uint32_t sh = (uint32_t)isz * 8;
                    if (bits & (1ull << (sh - 1)))
                        bits |= ~((1ull << sh) - 1);
                }
            }
            char b[8];
            for (uint8_t q = 0; q < cw; q++)
                b[q] = (char)((bits >> (8 * q)) & 0xFF);
            sb.put(vm, b, cw);
        }
    }

    void enc(Value v) {
        if (++depth > 512)
            pyl_error(vm, EXC_VALUE, "serialize: too deep"); // 清理统一走入口落地
        if (v_is_none(v)) {
            sb.putc1(vm, (char)ST_NONE);
            depth--;
            return;
        }
        if (v == VAL_TRUE) {
            sb.putc1(vm, (char)ST_TRUE);
            depth--;
            return;
        }
        if (v == VAL_FALSE) {
            sb.putc1(vm, (char)ST_FALSE);
            depth--;
            return;
        }
        if (v_is_double(v)) {
            uint64_t bits;
            double d = v_dbl(v);
            memcpy(&bits, &d, 8);
            sb.putc1(vm, (char)ST_FLOAT);
            put_u64le(bits);
            depth--;
            return;
        }
        if (v_is_int(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64)) {
            int64_t x;
            v_as_int64(vm, v, &x);
            sb.putc1(vm, (char)ST_INT);
            put_zigzag(x);
            depth--;
            return;
        }
        if (v_is_bigint(v)) {
            BigInt *b = (BigInt *)v_ptr(v);
            int64_t iv;
            if (ser_bi_as_i64(b, &iv)) { // 归一化：装得下 i64 的一律按 Int 编码
                sb.putc1(vm, (char)ST_INT);
                put_zigzag(iv);
            } else {
                sb.putc1(vm, (char)ST_BIGINT);
                sb.putc1(vm, (char)((b->len && b->neg) ? 1 : 0));
                put_len(b->len);
                for (uint32_t i = 0; i < b->len; i++)
                    put_uleb(b->limbs[i]);
            }
            depth--;
            return;
        }
        if (!v_is_ptr(v)) {
            depth--;
            fail_type(pyl_type_name(vm, v));
        }
        GCObject *o = v_ptr(v);
        // L3 守卫化（余量迁移轮③）：逐层析构保 O(depth) 槽位——勿改入口水位式：宽结构（长列表逐元素 pin）会把槽位放大到
        // O(值数)，可撞 PYL_MAX_STACK dumps 入口已 gc.freeze：窗口内不回收也不搬迁，v/子元素只需 C 局部存活。
        auto memoed = [&]() {
            uint32_t idx;
            if (memo.find(o, &idx)) {
                emit_memo_get(idx);
                return true;
            }
            return false;
        };
        auto memo_put = [&]() { memo.put(o); };
        switch (o->tt) {
        case T_STR: {
            Str *s = (Str *)o;
            sb.putc1(vm, (char)ST_STR);
            put_len(s->len);
            put_raw(s->data, s->len);
            break;
        }
        case T_DECIMAL: {
            sb.putc1(vm, (char)ST_DECIMAL);
            Str *ds = dec_to_str(vm, (Decimal *)o); // 当前 ctx capitals——读回重建同值
            put_len(ds->len);
            put_raw(ds->data, ds->len);
            break;
        }
        case T_BYTES: {
            Bytes *b = (Bytes *)o;
            sb.putc1(vm, (char)ST_BYTES);
            put_len(b->len);
            put_raw(b->data, b->len);
            break;
        }
        case T_BYTEARRAY: {
            ByteArray *b = (ByteArray *)o;
            sb.putc1(vm, (char)ST_BYTEARRAY);
            put_len(b->size);
            put_raw(b->data, b->size);
            break;
        }
        case T_ARRAY:
            enc_array((Array *)o);
            break;
        case T_RANGE: { // 不可变，无 memo
            Range *r = (Range *)o;
            sb.putc1(vm, (char)ST_RANGE);
            put_zigzag(r->start);
            put_zigzag(r->stop);
            put_zigzag(r->step);
            break;
        }
        case T_LIST: {
            if (memoed())
                break;
            memo_put(); // 先注册后编子元素（循环引用闭合）
            List *l = (List *)o;
            uint32_t cnt = l->size;
            sb.putc1(vm, (char)ST_LIST);
            put_len(cnt);
            for (uint32_t i = 0; i < cnt; i++) {
                if (i >= l->size)
                    break;        // 子对象 __getstate__ 可能缩小容器：不越界读
                enc(l->items[i]); // nogc: 入口已 gc.freeze，窗内不发生回收
            }
            // 头部的 count 必须与实写元素数一致；回调改尺寸则整条流作废，不能输出畸形包。
            if (l->size != cnt)
                pyl_error(vm, EXC_RUNTIME, "serialize: list changed size during serialization");
            break;
        }
        case T_TUPLE: { // 不作 memo 根（不可变）
            Tuple *t = (Tuple *)o;
            sb.putc1(vm, (char)ST_TUPLE);
            put_len(t->len);
            for (uint32_t i = 0; i < t->len; i++)
                enc(t->items[i]); // nogc: 同上
            break;
        }
        case T_DICT: {
            if (memoed())
                break;
            memo_put();
            Dict *d = (Dict *)o;
            uint32_t cnt = d->elive;
            sb.putc1(vm, (char)ST_DICT);
            put_len(cnt);
            uint32_t seen = 0, i = 0;
            while (seen < cnt && i < d->esize) {
                if (d->entries[i].k == VAL_UNDEF) {
                    i++;
                    continue;
                }
                Value ek = d->entries[i].k, ev = d->entries[i].v;
                enc(ek);
                enc(ev); // 两个值先复制；子对象回调可 rehash/改尺寸，下一轮重新取 entries
                seen++;
                i++;
            }
            if (seen != cnt || d->elive != cnt)
                pyl_error(vm, EXC_RUNTIME, "serialize: dict changed size during serialization");
            break;
        }
        case T_SET: { // set/frozenset 共用 T_SET（frozen 位分流；frozenset 不作根）
            Set *s = (Set *)o;
            if (!s->frozen) {
                if (memoed())
                    break;
                memo_put();
            }
            uint32_t cnt = s->items->elive;
            sb.putc1(vm, (char)(s->frozen ? ST_FROZENSET : ST_SET));
            put_len(cnt);
            uint32_t seen = 0, i = 0;
            while (seen < cnt && i < s->items->esize) {
                if (s->items->entries[i].k == VAL_UNDEF) {
                    i++;
                    continue;
                }
                Value ek = s->items->entries[i].k;
                enc(ek);
                seen++;
                i++;
            }
            if (seen != cnt || s->items->elive != cnt)
                pyl_error(vm, EXC_RUNTIME, "serialize: set changed size during serialization");
            break;
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Type *typ = in->type;
            TypeHookEnt &gce = gs_cache[((uintptr_t)typ >> 4) & 3]; // 同类实例密集：省重复 MRO 查找
            Value g;
            uint32_t gs_ep = vm.type_dict_epoch;
            if (gs_ep && gce.t == typ && gce.epoch == gs_ep) {
                g = gce.f;
            } else {
                g = type_find_attr(vm, typ, pyl_str_c(vm, "__getstate__"));
                // object.__getstate__ 是 3.11+ 默认状态方法（copy 用）；serialize 仍按旧口径要求
                // 类自定义 __getstate__，否则任意实例都会变得可序列化（185 回归）。
                if (g != VAL_UNDEF) {
                    Value obj_gs;
                    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.object_type->dict), pyl_str_c(vm, "__getstate__"),
                                     &obj_gs) &&
                        g == obj_gs)
                        g = VAL_UNDEF;
                }
                if (gs_ep) { // epoch 0 = 启动窗：类字典仍在直写，不缓存
                    gce.t = typ;
                    gce.f = g;
                    gce.epoch = gs_ep;
                }
            }
            if (g == VAL_UNDEF) {
                depth--;
                fail_type("instance");
            }
            // 先查 memo，再登记“正在序列化”，最后才调用 __getstate__：state 内含 self 时
            // 子编码必须命中 memo 回引；且同一对象不会被重复调用 __getstate__（有副作用）。
            Str *mod = nullptr, *qn = nullptr;
            if (!type_qual_parts(vm, typ, &mod, &qn)) {
                depth--;
                fail_type("instance without __module__");
            }
            Value mod_v = v_ptrv(mod), qn_v = v_ptrv(qn);
            Root<Value> pmod(RootLocalTag{}, vm, mod_v), pqn(RootLocalTag{}, vm, qn_v);
            if (memoed())
                break;
            memo_put();
            Value self = v;                                                           // op 槽持 self（守卫化后免读回）
            Value state = pyl_call(vm, g, &self, 1);                                  // 未绑定：显式传 self
            [[maybe_unused]] Root<Value> spg(vm, v_is_ptr(state) ? state : VAL_NONE); // state 递归编期间保活
            mod = (Str *)v_ptr(mod_v); // __getstate__ 可重入搬迁：按根槽重取
            qn = (Str *)v_ptr(qn_v);
            sb.putc1(vm, (char)ST_INSTANCE);
            put_len(mod->len);
            put_raw(mod->data, mod->len);
            put_len(qn->len);
            put_raw(qn->data, qn->len);
            enc(state);
            break;
        }
        default:
            depth--;
            fail_type(pyl_type_name(vm, v));
        }
        depth--;
    }
};

// ---------------- 解码器（前缀文法递归下降） ----
// 审计-15 H-25：ST_STR 载荷须是合法 UTF-8（核心 str 不变量）。
static bool utf8_valid_payload(const uint8_t *p, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        uint32_t need, cp;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
            cp = c & 0x1Fu;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            cp = c & 0x0Fu;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            cp = c & 0x07u;
        } else
            return false;
        if ((uint64_t)need >= (uint64_t)(n - i))
            return false;
        for (uint32_t k = 1; k <= need; k++) {
            uint8_t b = p[i + k];
            if ((b & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (b & 0x3Fu);
        }
        if (need == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)))
            return false;
        if (need == 3 && (cp < 0x10000 || cp > 0x10FFFF))
            return false;
        i += need + 1;
    }
    return true;
}

struct SerDec {
    // 一个载荷内同类实例密集：类解析与 __setstate__ 各做小缓存（命中按字节/指针全等校验）
    struct ClsEnt {
        uint32_t mat = 0, mlen = 0, qat = 0, qlen = 0;
        Value cls = VAL_UNDEF;
        Dict *dict = nullptr;
        uint32_t ver = 0;
    };
    struct HookEnt {
        Type *t = nullptr;
        Value f = VAL_UNDEF;
        uint32_t epoch = 0;
    };
    VM &vm;
    const char *s;
    uint32_t n, i = 0;
    // 全会话累计预分配预算：各层容器各自按剩余输入收紧仍可叠乘放大（512 层递归 × 输入量级），
    // 统一预算把 total 预分配字节限制在线性于载荷大小的范围内（gc.freeze 期间防 4096× 放大）。
    uint64_t alloc_budget;
    std::vector<Value> refs;
    ClsEnt cls_cache[8];
    HookEnt ss_cache[4];

    SerDec(VM &v, const char *ss, uint32_t nn) : vm(v), s(ss), n(nn), alloc_budget((uint64_t)nn * 64ull + 4096ull) {}

    static uint64_t fnv1a(const char *p, uint32_t n, uint64_t h) {
        for (uint32_t k = 0; k < n; k++) {
            h ^= (uint8_t)p[k];
            h *= 1099511628211ull;
        }
        return h;
    }
    static int cap_len(uint32_t n) { return (int)(n > 120 ? 120 : n); } // fail 缓冲 160，防截断后 %.*s 越读

    [[noreturn]] void fail(const char *fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        char msg[160];
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        // 【审计 P1 2026-11-22】freeze-- 统一交入口 catch 落地（散点解冻并存会双重递减）
        pyl_error(vm, EXC_VALUE, "serialize: %s at %u", msg, i);
    }
    uint8_t byte() {
        if (i >= n)
            fail("unexpected end");
        return (uint8_t)s[i++];
    }
    uint64_t uleb64() {
        uint64_t r = 0;
        for (uint32_t k = 0; k < 10; k++) {
            uint8_t b = byte();
            if (k == 9) { // 第 10 字节只允许 0x00/0x01（仅 bit63）
                if (b > 1)
                    fail("varint overflow");
                r |= (uint64_t)b << 63;
                return r;
            }
            r |= (uint64_t)(b & 0x7F) << (7 * k);
            if (!(b & 0x80))
                return r;
        }
        fail("varint too long"); // 不可达
    }
    uint32_t uleb32() {
        uint64_t u = uleb64();
        if (u > 0xFFFFFFFFull)
            fail("varint exceeds u32");
        return (uint32_t)u;
    }
    int64_t zigzag() {
        uint64_t u = uleb64();
        return (int64_t)(u >> 1) ^ -(int64_t)(u & 1);
    }
    uint32_t len32() {
        uint32_t ln = uleb32();
        if (ln > n - i)
            fail("length overflows input");
        return ln;
    }
    uint32_t count_le_rem() { // List/Tuple/Set/BigInt：每个元素至少 1 字节
        uint32_t c = uleb32();
        if (c > n - i)
            fail("count overflows input");
        return c;
    }
    void charge_alloc(uint64_t bytes) {
        if (bytes > alloc_budget)
            fail("allocation budget exceeded");
        alloc_budget -= bytes;
    }
    void check_version() {
        if (n == 0)
            fail("unexpected end");
        uint8_t v = (uint8_t)s[0];
        if (v != 0x04) {
            i = 0;
            fail("unsupported version %u", (unsigned)v);
        }
        i = 1;
    }

    // ---------------- 类名解析（v3 限定名：精确键 → 显式表裸名键 → 跨 VM 唯一后缀） ----------------
    Value as_class(Value v) { // 表项必须是类（旧实现按「未知类」报，这里区分得更明确）
        if (!v_is_ptr(v) || v_ptr(v)->tt != T_TYPE)
            fail("class entry is not a class");
        return v;
    }
    static bool key_is_qualified(Str *key, const char *mod, uint32_t ml, const char *qn, uint32_t ql) {
        if ((uint64_t)key->len != (uint64_t)ml + 1 + ql)
            return false;
        if (memcmp(key->data, mod, ml) != 0)
            return false;
        if (key->data[ml] != '.')
            return false;
        return memcmp(key->data + ml + 1, qn, ql) == 0;
    }
    // 键与 (p,n) 精确相等（逐字节，免为查找分配临时 Str）
    bool exact_key(Dict *d, const char *p, uint32_t nlen, Value *out) {
        for (uint32_t k = 0; k < d->esize; k++) {
            Entry &e = d->entries[k];
            if (e.k == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR))
                continue;
            Str *key = (Str *)v_ptr(e.k);
            if (key->len != nlen)
                continue;
            if (memcmp(key->data, p, nlen) == 0) {
                *out = e.v;
                return true;
            }
        }
        return false;
    }
    // 键以 '.'+qn 结尾的唯一项：跨 VM（模块名不同）的同名类解析；多命中按歧义报错，不再猜
    Value suffix_class(Handle<Dict> d, const char *qn, uint32_t ql) {
        Value hit = VAL_UNDEF;
        uint32_t nhit = 0;
        for (uint32_t k = 0; k < d->esize; k++) {
            Entry &e = d->entries[k];
            if (e.k == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR))
                continue;
            Str *key = (Str *)v_ptr(e.k);
            if (key->len <= ql)
                continue; // 相等情形走精确键
            if (key->data[key->len - ql - 1] != '.')
                continue;
            if (memcmp(key->data + key->len - ql, qn, ql) != 0)
                continue;
            if (++nhit > 1)
                break;
            hit = e.v;
        }
        if (nhit > 1)
            fail("ambiguous class %.*s", cap_len(ql), qn);
        if (nhit == 0)
            return VAL_UNDEF;
        return as_class(hit);
    }
    // v3 解析序：限定键 → 裸 qualname 键（显式 classes 表，如 threads 的模块类收集）→ 唯一后缀
    // 限定键与裸键走 O(1) 无临时 Str 查找；唯一后缀仅 miss 冷路径线性扫描。
    Value find_class(Handle<Dict> d, const char *mod, uint32_t ml, const char *qn, uint32_t ql) {
        if (!d)
            fail("unknown class %.*s.%.*s", cap_len(ml), mod, cap_len(ql), qn);
        Value out;
        if (dict_get_str_join_view(vm, ::pyl::root_arg(vm, d), mod, ml, '.', qn, ql, &out))
            return as_class(out);
        if (dict_get_str_view(vm, ::pyl::root_arg(vm, d), qn, ql, &out))
            return as_class(out);
        out = suffix_class(d, qn, ql);
        if (out != VAL_UNDEF)
            return out;
        fail("unknown class %.*s.%.*s", cap_len(ml), mod, cap_len(ql), qn);
    }
    // 类解析缓存：同一载荷里同类实例只做一次线性查找（字节全等校验，槽位按 hash 选）
    Value class_at(Handle<Dict> classes, uint32_t mat, uint32_t ml, uint32_t qat, uint32_t ql) {
        Root<Dict> cr(vm, classes.value());
        uint64_t h = fnv1a(s + qat, ql, fnv1a(s + mat, ml, 1469598103934665603ull));
        uint32_t ver = cr ? cr->version : 0;
        ClsEnt &e = cls_cache[h & 7];
        // classes 字典可在构造器/__setstate__ 重入中被改写：版本变化即失效重查（L11）
        // 缓存键按字节内容匹配（不同实例的模块/限定名偏移不同也应命中；M13）
        if (e.cls != VAL_UNDEF && e.dict == (Dict *)v_ptr(cr.value()) && e.ver == ver && e.mlen == ml && e.qlen == ql &&
            memcmp(s + e.mat, s + mat, ml) == 0 && memcmp(s + e.qat, s + qat, ql) == 0)
            return e.cls;
        Value cls = find_class(classes, s + mat, ml, s + qat, ql);
        e.mat = mat;
        e.mlen = ml;
        e.qat = qat;
        e.qlen = ql;
        e.cls = cls;
        e.dict = (Dict *)v_ptr(cr.value());
        e.ver = ver;
        return cls;
    }
    Value setstate_of(Type *t) {
        uint32_t ep = vm.type_dict_epoch;
        HookEnt &e = ss_cache[((uintptr_t)t >> 4) & 3];
        // 类字典 epoch 变化：__setstate__ 可能被改写/删除，必须重查（L11）
        if (ep && e.epoch == ep && e.t == t)
            return e.f;
        Value f = type_find_attr(vm, t, pyl_str_c(vm, "__setstate__"));
        if (ep) {
            e.t = t;
            e.f = f;
            e.epoch = ep;
        }
        return f;
    }
    // 无参构造 → 入 refs → 解 state → __setstate__
    Value make_instance(Handle<Dict> classes, Value cls) {
        // loads 入口已 gc.freeze：cls（T_TYPE，非移动）与 ctor 产物 obj 在解码窗内都不会被回收/搬迁。
        Value obj = pyl_call(vm, cls, nullptr, 0);
        refs.push_back(obj); // 先入 refs 后 setstate（循环引用）
        Value state = dec(classes);
        if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE)
            fail("ctor not a class");
        Instance *in = (Instance *)v_ptr(obj);
        Value f = setstate_of(in->type);
        if (f == VAL_UNDEF)
            fail("missing __setstate__");
        Value sargs[2] = {obj, state};
        pyl_call(vm, f, sargs, 2); // 未绑定：显式传 self
        return obj;
    }

    int depth = 0;
    Value dec(Handle<Dict> classes) {
        if (++depth > 512)
            fail("too deep");
        uint8_t tag = byte();
        Value r;
        switch (tag) {
        case ST_NONE:
            r = VAL_NONE;
            break;
        case ST_FALSE:
            r = VAL_FALSE;
            break;
        case ST_TRUE:
            r = VAL_TRUE;
            break;
        case ST_INT:
            r = pyl_int(vm, zigzag());
            break;
        case ST_BIGINT: {
            uint8_t neg = byte();
            if (neg > 1)
                fail("bad bigint sign");
            uint32_t cnt = count_le_rem(); // 每肢至少 1 字节
            if ((uint64_t)cnt * 4 > 0xFFFFFFFFull - sizeof(BigInt))
                fail("bigint too large");
            charge_alloc((uint64_t)cnt * 4);
            BigInt *b = (BigInt *)gc_alloc_nozero(vm, T_BIGINT, sizeof(BigInt) + (size_t)cnt * 4);
            b->len = 0; // 半建窗防御：nozero 分配不初始化载荷
            b->neg = 0;
            for (uint32_t k = 0; k < cnt; k++) {
                uint64_t lim = uleb64();
                if (lim >= (1ull << 30))
                    fail("bad bigint limb");
                b->limbs[k] = (uint32_t)lim;
            }
            uint32_t ln = cnt;
            while (ln && b->limbs[ln - 1] == 0)
                ln--;
            b->len = ln;
            b->neg = (uint8_t)((ln && neg) ? 1 : 0);
            r = bi_canonical(vm, b);
            break;
        }
        case ST_FLOAT: {
            if (n - i < 8)
                fail("unexpected end");
            uint64_t bits = 0;
            for (int k = 0; k < 8; k++)
                bits |= (uint64_t)(uint8_t)s[i + k] << (8 * k);
            i += 8;
            double d;
            memcpy(&d, &bits, 8);
            r = v_dblv(d);
            break;
        }
        case ST_STR: {
            uint32_t ln = len32();
            const char *p = s + i;
            if (ln > n - i)
                fail("unexpected end");
            i += ln;
            if (str_bytes_are_ascii(p, ln)) { // 纯 ASCII：无需 UTF-8 校验/二次扫描
                r = v_ptrv(pyl_str_new_ascii_raw(vm, p, ln));
                break;
            }
            if (!utf8_valid_payload((const uint8_t *)p, ln))
                fail("invalid UTF-8 in string");
            Str *st = pyl_str_alloc(vm, ln, true);
            if (ln)
                memcpy(st->data, p, ln);
            r = v_ptrv(pyl_str_finalize(vm, st, ln, false, 0));
            break;
        }
        case ST_DECIMAL: {
            uint32_t ln = len32();
            const char *p = s + i;
            i += ln;
            Str *ds = pyl_str_new(vm, p, ln, false);
            Root<Value> dp(vm, v_ptrv(ds)); // 构造窗保活
            r = dec_construct(vm, v_ptrv(ds), nullptr);
            break;
        }
        case ST_BYTES: {
            uint32_t ln = len32();
            const char *p = s + i;
            i += ln;
            r = v_ptrv(pyl_new_bytes(vm, p, ln));
            break;
        }
        case ST_BYTEARRAY: {
            uint32_t ln = len32();
            const char *p = s + i;
            i += ln;
            r = v_ptrv(pyl_new_bytearray(vm, p, ln));
            break;
        }
        case ST_ARRAY: {
            char tc = (char)byte();
            uint8_t cw = arr_canon_width(tc);
            if (!cw)
                fail("bad typecode");
            uint32_t cnt = uleb32();
            if (cnt > 0x7FFFFFFFu)
                fail("count overflows input");
            if ((uint64_t)cnt * cw > (uint64_t)(n - i))
                fail("count overflows input");
            charge_alloc((uint64_t)cnt * 8u);
            Array *a = pyl_new_array(vm, tc);
            Root<Value> pa(vm, v_ptrv(a));
            uint8_t isz = arr_itemsize(a);
            if (cnt) {
                arr_reserve(vm, a, cnt);
                a->size = cnt;
            }
            if (cnt) {
                const uint8_t *src = (const uint8_t *)(s + i);
                if (isz == cw && host_is_le()) {
                    memcpy(a->data, src, (size_t)cnt * cw);
                } else {
                    bool is_float = (tc == 'f' || tc == 'd');
                    bool is_signed = (tc == 'b' || tc == 'h' || tc == 'i' || tc == 'l' || tc == 'q');
                    for (uint32_t k = 0; k < cnt; k++) {
                        const uint8_t *p = src + (size_t)k * cw;
                        uint64_t u = 0;
                        for (uint8_t q = 0; q < cw; q++)
                            u |= (uint64_t)p[q] << (8 * q);
                        uint8_t *dst = a->data + (size_t)k * isz;
                        if (is_float) {
                            if (cw == 4) {
                                uint32_t u32 = (uint32_t)u;
                                float f;
                                memcpy(&f, &u32, 4);
                                memcpy(dst, &f, 4);
                            } else {
                                double d;
                                memcpy(&d, &u, 8);
                                memcpy(dst, &d, 8);
                            }
                        } else {
                            if (isz < cw) { // 规范更宽（Windows x64 的 l/L）：检查原生可表示范围
                                if (is_signed) {
                                    int64_t sv = (cw == 8) ? (int64_t)u : (int64_t)u;
                                    if (cw < 8) {
                                        uint32_t bits = cw * 8;
                                        if (u & (1ull << (bits - 1)))
                                            sv = (int64_t)(u | ~((1ull << bits) - 1));
                                    }
                                    int64_t lo = -(int64_t)(1ull << (8 * isz - 1));
                                    int64_t hi = (int64_t)((1ull << (8 * isz - 1)) - 1);
                                    if (sv < lo || sv > hi)
                                        pyl_error(vm, EXC_OVERFLOW, "array element out of range");
                                    u = (uint64_t)sv;
                                } else {
                                    uint64_t maxv = (1ull << (8 * isz)) - 1;
                                    if (u > maxv)
                                        pyl_error(vm, EXC_OVERFLOW, "array element out of range");
                                }
                            }
                            store_native_u64(dst, isz, u);
                        }
                    }
                }
                i += cnt * cw;
            }
            r = v_ptrv(a);
            break;
        }
        case ST_RANGE: {
            int64_t a = zigzag(), b = zigzag(), c = zigzag();
            if (c == 0)
                fail("range step cannot be zero");
            r = v_ptrv(pyl_new_range(vm, a, b, c));
            break;
        }
        case ST_REF: {
            uint32_t idx = uleb32();
            if (idx >= refs.size())
                fail("bad reference");
            r = refs[idx];
            break;
        }
        case ST_LIST: {
            uint32_t cnt = count_le_rem();
            // 预分配按剩余字节上限收紧（每槽 8B，最小元素编码 1B；恶意声明仅放大至输入量级）
            uint64_t afford = (uint64_t)(n - i) / 8 + 16;
            uint32_t pre = cnt > afford ? (uint32_t)afford : cnt;
            charge_alloc((uint64_t)pre * sizeof(Value));
            List *l = pyl_new_list_n(vm, pre); // 按元素数内联（小列表单次分配）
            [[maybe_unused]] Root<Value> p(vm, v_ptrv(l)); // L3 守卫化：子元素递归期间保活
            refs.push_back(v_ptrv(l));
            for (uint32_t k = 0; k < cnt; k++) { // nogc: 入口已 gc.freeze，窗内不发生回收
                Value x = dec(classes);
                list_push(vm, l, x);
            }
            r = v_ptrv(l);
            break;
        }
        case ST_TUPLE: { // 不作 refs 根
            uint32_t cnt = count_le_rem();
            // 受限预分配：累计预算挡住嵌套容器每层按剩余输入量级声明的乘性放大。
            charge_alloc((uint64_t)cnt * sizeof(Value));
            Tuple *t = pyl_new_tuple_n(vm, cnt);
            Root<Value> p(vm, v_ptrv(t)); // 子元素递归期间保活
            for (uint32_t k = 0; k < cnt; k++)
                t->items[k] = dec(classes);
            t->len = cnt;
            if (cnt && gc_fill_barrier_needed(vm, (GCObject *)t))
                for (uint32_t k = 0; k < cnt; k++)
                    gc_barrier(vm, (GCObject *)t, t->items[k]);
            r = v_ptrv(t);
            break;
        }
        case ST_DICT: {
            uint32_t cnt = uleb32();
            if ((uint64_t)cnt * 2 > (uint64_t)(n - i))
                fail("count overflows input");
            Dict *d = pyl_new_dict(vm);
            [[maybe_unused]] Root<Value> p(vm, v_ptrv(d)); // L3 守卫化：同 ST_LIST
            // 预分配按剩余字节上限再收紧（每项原生 16B+索引且容量按 2 倍对齐；generic 另加备注，
            // 恶意极小项数声明不再放大数十倍）
            uint64_t afford = (uint64_t)(n - i) / 24 + 16;
            uint32_t pre = cnt > afford ? (uint32_t)afford : cnt;
            charge_alloc((uint64_t)pre * 32u);
            dict_reserve(vm, ::pyl::root_arg(vm, d), pre);
            refs.push_back(v_ptrv(d));
            for (uint32_t k = 0; k < cnt; k++) { // nogc: 入口已 gc.freeze，窗内不发生回收
                Value key = dec(classes);
                Value val = dec(classes);
                // int48/str 键且容量足够时直插（单次探测）；异型键/需扩容回退通用 dict_set
                if (dict_try_set_fast(vm, d, key, val) == 0)
                    dict_set(vm, ::pyl::root_arg(vm, d), key, val);
            }
            r = v_ptrv(d);
            break;
        }
        case ST_SET:
        case ST_FROZENSET: {
            bool frozen = tag == ST_FROZENSET;
            uint32_t cnt = count_le_rem();
            Set *st = pyl_new_set(vm, frozen);
            [[maybe_unused]] Root<Value> p(vm, v_ptrv(st)); // L3 守卫化：同 ST_LIST
            uint64_t afford = (uint64_t)(n - i) / 24 + 16;
            uint32_t pre = cnt > afford ? (uint32_t)afford : cnt;
            charge_alloc((uint64_t)pre * 32u);
            dict_reserve(vm, ::pyl::root_arg(vm, st->items), pre);
            if (!frozen)
                refs.push_back(v_ptrv(st));      // frozenset 不作根
            for (uint32_t k = 0; k < cnt; k++) { // nogc: 入口已 gc.freeze，窗内不发生回收
                Value x = dec(classes);
                dict_set(vm, ::pyl::root_arg(vm, st->items), x, VAL_NONE);
            }
            r = v_ptrv(st);
            break;
        }
        case ST_INSTANCE: {
            uint32_t ml = len32();
            uint32_t mat = i;
            i += ml;
            uint32_t ql = len32();
            uint32_t qat = i;
            i += ql;
            // 零分配：直接用载荷内字节区间解析（旧版每实例为 module/qualname 各建一个 Str）
            r = make_instance(classes, class_at(classes, mat, ml, qat, ql));
            break;
        }
        default:
            fail("bad tag %u", (unsigned)tag);
        }
        depth--;
        return r;
    }
};

// ---------------- 模块入口（导出给 stdlib.cpp 挂接——new_module/mod_fn 为其内部static；匿名 namespace 内的
// SerEnc/SerDec 对本 TU 可见）
} // namespace

static Dict *ser_registry(VM &vm); // 定义见下

Value pyl_ser_dumps(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "dumps() takes exactly one argument");
    // 顶层 bytes/bytearray 直接一次分配最终 Bytes 并写头+载荷（免 SerEnc/StrBuf 增长与二次拷贝）
    {
        Value sv = SR_ARG(0);
        if (v_is_ptr(sv) && (v_ptr(sv)->tt == T_BYTES || v_ptr(sv)->tt == T_BYTEARRAY)) {
            uint32_t len = v_bl_len(sv);
            char hdr[10];
            uint32_t hn = 0;
            uint32_t x = len;
            do {
                uint8_t y = (uint8_t)(x & 0x7F);
                x >>= 7;
                if (x)
                    y |= 0x80;
                hdr[hn++] = (char)y;
            } while (x);
            uint64_t total = 1u + 1u + (uint64_t)hn + (uint64_t)len;
            if (total <= 0xFFFFFFFFull) {
                Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + (uint32_t)total);
                out->hash = 0;
                out->len = (uint32_t)total;
                uint8_t *p = (uint8_t *)out->data;
                Value sv2 = SR_ARG(0); // 分配可触发 GC：从栈槽重取（参数槽是根）
                const uint8_t *src = v_bl_data(sv2);
                uint8_t tag = v_ptr(sv2)->tt == T_BYTES ? (uint8_t)ST_BYTES : (uint8_t)ST_BYTEARRAY;
                p[0] = 0x04;
                p[1] = tag;
                memcpy(p + 2, hdr, hn);
                if (len)
                    memcpy(p + 2 + hn, src, len);
                return v_ptrv(out);
            }
        }
    }
    vm.gc.freeze++;
    // 【审计 P1 2026-11-22】__getstate__ 可抛用户异常；缓冲由 SerEnc 析构释放。
    SerEnc e(vm);
    Coroutine *volatile dz_co = vm.co;
    Frame *volatile dz_ci = vm.co->ci;
    uint32_t volatile dz_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    try {
        e.sb.putc1(vm, (char)0x04); // v4 版本字节
        e.enc(SR_ARG(0));
        Bytes *out = pyl_new_bytes(vm, e.sb.p, e.sb.len);
        e.sb.free_buf(vm);
        vm.gc.freeze--;
        return v_ptrv(out);
    } catch (const PylThrown &) {
        pyl_land_recover(vm, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0, addr_root_n0);
        vm.gc.freeze--;
        throw;
    } catch (...) {
        // 非 PylThrown（std::bad_alloc 等）：同一收口，避免 freeze 泄漏。
        pyl_land_recover(vm, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0, addr_root_n0);
        vm.gc.freeze--;
        throw;
    }
}

// 内部字节入口：编码结果用 malloc 交付（不建 GC Bytes）；allocator 失败按 OOM 抛。
bool pyl_ser_dumps_buf(VM &vm, Value v, char **out_p, uint32_t *out_n) {
    if (out_p)
        *out_p = nullptr;
    if (out_n)
        *out_n = 0;
    vm.gc.freeze++;
    SerEnc e(vm);
    Coroutine *volatile dz_co = vm.co;
    Frame *volatile dz_ci = vm.co->ci;
    uint32_t volatile dz_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    try {
        e.sb.putc1(vm, (char)0x04);
        e.enc(v);
        uint32_t len = e.sb.len;
        char *buf = (char *)malloc(len ? len : 1); // 调用方 free
        if (!buf)
            pyl_throw_oom(vm, len);
        if (len)
            memcpy(buf, e.sb.p, len);
        e.sb.free_buf(vm);
        vm.gc.freeze--;
        if (out_p)
            *out_p = buf;
        if (out_n)
            *out_n = len;
        return true;
    } catch (const PylThrown &) {
        pyl_land_recover(vm, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0, addr_root_n0);
        vm.gc.freeze--;
        throw;
    } catch (...) {
        pyl_land_recover(vm, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0, addr_root_n0);
        vm.gc.freeze--;
        throw;
    }
}

// ---- VM 级全局注册表（键 = <__module__>.<__qualname__>；不支持裸名键） ----
static Dict *ser_registry(VM &vm) {
    Value v;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__ser_reg"), &v) && v_is_ptr(v) &&
        v_ptr(v)->tt == T_DICT)
        return (Dict *)v_ptr(v);
    Dict *d = pyl_new_dict(vm);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__ser_reg"), v_ptrv(d));
    return d;
}

Value pyl_ser_register(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "register() takes at least 1 argument");
    // 注册表是普通 Dict（可搬）：跨多次注册调用用 Rooted 挂根（审计-11 H9）
    Root<Dict> reg(vm, ser_registry(vm));
    for (int i = 0; i < nargs; i++) {
        Value c = SR_ARG(i);
        if (!v_is_ptr(c) || v_ptr(c)->tt != T_TYPE)
            pyl_error(vm, EXC_TYPE, "register expects classes");
        Type *t = (Type *)v_ptr(c);
        if (!t->name)
            pyl_error(vm, EXC_TYPE, "register: anonymous class");
        Str *mod = nullptr, *qn = nullptr;
        if (!type_qual_parts(vm, t, &mod, &qn))
            pyl_error(vm, EXC_TYPE, "register: class has no __module__/__qualname__");
        std::string kbuf; // 异常 安全：落点析构由 CxxGuard 登记
        kbuf.append(mod->data, mod->len);
        kbuf.push_back('.');
        kbuf.append(qn->data, qn->len);
        Str *key = pyl_str_new(vm, kbuf.data(), (uint32_t)kbuf.size(), false);
        Root<Value> pkey(vm, v_ptrv(key));
        Value old;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, reg), (Str *)v_ptr(pkey.get()), &old)) {
            if (old == c)
                continue; // 同一类重复登记 = 幂等
            key = (Str *)v_ptr(pkey.get());
            pyl_error(vm, EXC_VALUE, "duplicate class registration: %.*s", (int)key->len, key->data);
        }
        key = (Str *)v_ptr(pkey.get());
        dict_set_str_internal(vm, ::pyl::root_arg(vm, reg), key, c);
    }
    return VAL_NONE;
}

Value pyl_ser_registry(VM &vm, uint32_t, int, Handle<Dict>) {
    return v_ptrv(ser_registry(vm)); // 只读约定（调用方勿改）
}

// 解码公共实现：data 指向 bytes/bytearray 或调用方 own-buffer；pin 为持有该缓冲的 GC 值（裸缓冲传 VAL_NONE）。
static Value ser_decode(VM &vm, const char *data, uint32_t len, Handle<Dict> classes, Value pin) {
    SerDec d(vm, data, len);
    vm.gc.freeze++;
    Coroutine *volatile dz_co = vm.co;
    Frame *volatile dz_ci = vm.co->ci;
    uint32_t volatile dz_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    try {
        [[maybe_unused]] Root<Value> spg(vm, pin); // L3 守卫化：解码期间保活输入缓冲宿主（异常残留=一帧过度保活，自愈）
        d.check_version();
        Value r = d.dec(classes);
        if (d.i != d.n)
            d.fail("trailing data");
        vm.gc.freeze--;
        return r;
    } catch (const PylThrown &) {
        pyl_land_recover(vm, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0, addr_root_n0);
        vm.gc.freeze--;
        std::vector<Value>().swap(d.refs);
        throw;
    } catch (...) {
        pyl_land_recover(vm, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0, addr_root_n0);
        vm.gc.freeze--;
        std::vector<Value>().swap(d.refs);
        throw;
    }
}

Value pyl_ser_loads(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "loads() takes 1 or 2 arguments");
    Value sv = SR_ARG(0);
    if (!v_is_ptr(sv) || !(v_ptr(sv)->tt == T_BYTES || v_ptr(sv)->tt == T_BYTEARRAY))
        pyl_error(vm, EXC_TYPE, "loads expects bytes");
    // 顶层 bytes 快路：免 SerDec/freeze/classes 查表/异常窗口，直接一次分配+拷贝载荷
    if (v_ptr(sv)->tt == T_BYTES) {
        const char *data = (const char *)v_bl_data(sv);
        uint32_t len = v_bl_len(sv);
        if (len >= 2 && (uint8_t)data[0] == 0x04 && (uint8_t)data[1] == ST_BYTES) {
            uint32_t pos = 2;
            uint64_t ln = 0;
            bool ok = false;
            for (uint32_t k = 0; k < 10 && pos < len; k++) {
                uint8_t b = (uint8_t)data[pos++];
                if (k == 9 && b > 1)
                    break;
                ln |= (uint64_t)(b & 0x7F) << (7 * k);
                if (!(b & 0x80)) {
                    ok = true;
                    break;
                }
            }
            if (ok && ln <= 0xFFFFFFFFu && (uint64_t)(len - pos) == ln)
                return v_ptrv(pyl_new_bytes(vm, data + pos, (uint32_t)ln));
        }
    }
    // classes 语义：显式提供即优先（白名单/覆盖——含显式 {} 空白名单）
    Dict *classes = nullptr;
    if (nargs == 2 && !v_is_none(SR_ARG(1))) {
        if (!v_is_ptr(SR_ARG(1)) || v_ptr(SR_ARG(1))->tt != T_DICT)
            pyl_error(vm, EXC_TYPE, "classes must be dict");
        classes = (Dict *)v_ptr(SR_ARG(1));
    }
    if (!classes)
        classes = ser_registry(vm);
    const char *data = (const char *)v_bl_data(sv);
    uint32_t len = v_bl_len(sv);
    if (v_ptr(sv)->tt == T_BYTEARRAY) {
        // bytearray 可被 __setstate__ 用户代码修改/重分配（可搬且 data 会 realloc），先拷贝一份稳定输入
        std::string copy;
        if (len)
            copy.assign(data, len);
        return ser_decode(vm, len ? copy.data() : "", len, ::pyl::root_arg<Dict>(vm, classes), sv);
    }
    return ser_decode(vm, data, len, ::pyl::root_arg<Dict>(vm, classes), sv);
}

Value pyl_ser_loads_buf(VM &vm, const char *p, uint32_t n, Handle<Dict> classes) {
    Root<Dict> reg(vm, classes ? classes.value() : v_ptrv(ser_registry(vm)));
    return ser_decode(vm, p, n, reg, VAL_NONE);
}

} // namespace pyl
