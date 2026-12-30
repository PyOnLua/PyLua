// serial.cpp — .plc 字节码序列化/反序列化。

#include "../core/fs_path.h"
#include "../pyl.h"
#include "miniz.h"
#include <atomic>
#include <chrono>
#include <ctime>
#include <new>
#include <string>
#include <vector>

namespace pyl {

// ---------------- CRC32（IEEE）：复用 miniz 的查表实现（与 zip/zlib 同源） ----------------
static uint32_t crc32_buf(const uint8_t *p, size_t n) { return (uint32_t)mz_crc32(0, (const mz_uint8 *)p, n); }

// ---------------- XTEA-32 与内嵌密钥 ----
// 威胁模型：抬高逆向门槛（防随手提取/篡改字节码），非对抗确定性逆向工程。
static const uint32_t M6_KEY[4] = {0x5C1A9E77u, 0x3B64F0D2u, 0x8E27AD51u, 0x6F09C4B3u};

static void xtea_crypt_block(uint32_t *v, const uint32_t *k, bool decrypt) {
    const uint32_t delta = 0x9E3779B9u;
    uint32_t v0 = v[0], v1 = v[1];
    if (!decrypt) {
        uint32_t sum = 0;
        for (int i = 0; i < 32; i++) {
            v0 += (((v1 << 4) ^ (v1 >> 5)) + v1) ^ (sum + k[sum & 3]);
            sum += delta;
            v1 += (((v0 << 4) ^ (v0 >> 5)) + v0) ^ (sum + k[(sum >> 11) & 3]);
        }
    } else {
        uint32_t sum = delta * 32;
        for (int i = 0; i < 32; i++) { // 与加密严格互逆：v1 用减量前的 sum
            v1 -= (((v0 << 4) ^ (v0 >> 5)) + v0) ^ (sum + k[(sum >> 11) & 3]);
            sum -= delta;
            v0 -= (((v1 << 4) ^ (v1 >> 5)) + v1) ^ (sum + k[sum & 3]);
        }
    }
    v[0] = v0;
    v[1] = v1;
}

// salt（8 字节）与内嵌密钥混合出本次文件密钥
static void m6_derive(const uint64_t salt, uint32_t k[4]) {
    k[0] = M6_KEY[0] ^ (uint32_t)(salt & 0xFFFFFFFFu) ^ 0xA5A5A5A5u;
    k[1] = M6_KEY[1] ^ (uint32_t)(salt >> 32) ^ 0x5A5A5A5Au;
    k[2] = (M6_KEY[2] ^ (uint32_t)(salt & 0xFFFFFFFFu)) * 3u + 0x13572468u;
    k[3] = (M6_KEY[3] ^ (uint32_t)(salt >> 32)) * 5u + 0x2468ACE0u;
}

static uint64_t m6_make_salt() {
    // 不混入地址：盐是明文存盘的，混入栈地址等于把栈布局泄露给任何拿到 .plc 的人。
    static std::atomic<uint64_t> seq{0};
    uint64_t t = (uint64_t)time(nullptr) * 0x9E3779B97F4A7C15ull;
    uint64_t h = (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
    uint64_t c = seq.fetch_add(0x9E3779B97F4A7C15ull, std::memory_order_relaxed);
    return (t ^ h ^ (h >> 29) ^ (c * 3u) ^ (c >> 31)) | 1ull; // 恒非零
}

// 就地加/解密（零填充至 8 字节倍数）。
static void m6_crypt(uint8_t *buf, size_t n, uint32_t k[4], bool decrypt) {
    size_t blocks = n / 8;
    for (size_t b = 0; b < blocks; b++) {
        uint32_t v[2];
        memcpy(v, buf + b * 8, sizeof(v));
        xtea_crypt_block(v, k, decrypt);
        memcpy(buf + b * 8, v, sizeof(v));
    }
}

struct Writer {
    std::vector<uint8_t> b;
    void wbytes(const void *p, size_t n) {
        if (!n)
            return;
        size_t old = b.size();
        b.resize(old + n);
        memcpy(b.data() + old, p, n);
    }
    void w8(uint8_t v) { b.push_back(v); }
    void w32(uint32_t v) {
        uint8_t t[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
        wbytes(t, 4);
    }
    void w64(uint64_t v) {
        uint8_t t[8] = {(uint8_t)v,         (uint8_t)(v >> 8),  (uint8_t)(v >> 16), (uint8_t)(v >> 24),
                        (uint8_t)(v >> 32), (uint8_t)(v >> 40), (uint8_t)(v >> 48), (uint8_t)(v >> 56)};
        wbytes(t, 8);
    }
    void wstr(const char *p, uint32_t n) {
        w32(n);
        wbytes(p, n);
    }
    // 可空 Str*（序列化侧样板：null 标志字节 + 长度前缀串）
    void wstr_opt(Str *s) {
        if (s) {
            w8(1);
            wstr(s->data, s->len);
        } else
            w8(0);
    }
};

static inline bool ser_host_le() {
    static const bool le = ([]() {
        uint16_t x = 1;
        return *(const uint8_t *)&x == 1;
    })();
    return le;
}
static inline uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd_u64le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (i * 8);
    return v;
}
struct Reader {
    const uint8_t *p;
    size_t n, pos = 0;
    bool bad = false;
    // 反序列化分配预算（字节）：每字节 tag 可膨胀成约 72 字节的临时 KEnt/数组，
    // crafted 缓存按输入长度线性放大即可要求数 GiB。所有按声明计数分配的临时容器
    // 先从此预算扣费，超支即按"坏缓存"拒收（r.bad），避免 malloc 失败前的大块占用。
    uint64_t budget = 0;
    bool charge(uint64_t n) {
        if (n > budget) {
            bad = true;
            return false;
        }
        budget -= n;
        return true;
    }
    size_t rem() const { return pos <= n ? n - pos : 0; }
    uint8_t r8() { return pos < n ? p[pos++] : (bad = true, 0); }
    uint32_t r32() { // 格式恒 little-endian；小端主机一次 memcpy
        if (pos + 4 > n) {
            bad = true;
            return 0;
        }
        uint32_t v;
        if (ser_host_le()) {
            memcpy(&v, p + pos, 4);
        } else {
            v = rd_u32le(p + pos);
        }
        pos += 4;
        return v;
    }
    uint64_t r64() {
        if (pos + 8 > n) {
            bad = true;
            return 0;
        }
        uint64_t v = 0;
        if (ser_host_le()) {
            memcpy(&v, p + pos, 8);
        } else {
            for (int i = 0; i < 8; i++)
                v |= (uint64_t)p[pos + i] << (i * 8);
        }
        pos += 8;
        return v;
    }
    bool rstr(char **out, uint32_t *len) {
        uint32_t l = r32();
        if (bad || l > 16 * 1024 * 1024 || pos + l > n) {
            bad = true;
            return false;
        }
        *out = (char *)(p + pos);
        pos += l;
        *len = l;
        return true;
    }
};

// ---------------- 序列化 ----
// strip：脱敏输出（--strip）——source→"<script>"、module_name→"<module>"、行号表/annot/doc/qualname/
// first_line/局部变量调试段清零（保持向量形状，格式版本不变）；docstring 与类 __firstlineno__
// 赋值由 pyl_compile(..., strip=true) 在编译期排除（--strip 经 pyluac 传入）
static void ser_proto(Writer &w, Proto *p, bool strip) {
    // 名称/源名/模块名（可空）
    w.wstr_opt(p->name);
    if (p->source) {
        w.w8(1);
        if (strip)
            w.wstr("<script>", 8);
        else
            w.wstr(p->source->data, p->source->len);
    } else
        w.w8(0);
    if (p->module_name) {
        w.w8(1);
        if (strip)
            w.wstr("<module>", 8);
        else
            w.wstr(p->module_name->data, p->module_name->len);
    } else
        w.w8(0);
    w.w32(p->ncode);
    for (uint32_t i = 0; i < p->ncode; i++) {
        // 自适应特化是运行时 quickening 产物：落盘前还原泛型操作码（编码同型，只换 op 域），
        // 保证 .plc 对新旧 VM 都是纯泛型字节码（特化变体不进序列化格式/不牵版本号）。
        Instruction ci = p->code[i];
        Op cop = (Op)i_op(ci);
        switch (cop) {
        case OP_FORLOOP_II:
        case OP_FORLOOP_LIST:
        case OP_FORLOOP_TUPLE:
            ci = (Instruction)((ci & ~0x7Fu) | OP_FORLOOP);
            break;
        case OP_FORITER_LIST:
        case OP_FORITER_TUPLE:
        case OP_FORITER_STR:
        case OP_FORITER_BYTES:
        case OP_FORITER_BYTEARRAY:
            ci = (Instruction)((ci & ~0x7Fu) | OP_FORITER);
            break;
        case OP_FORITER_DICT:
        case OP_FORITER_DICT_KEYS:
        case OP_FORITER_DICT_VALUES:
        case OP_FORITER_DICT_ITEMS:
        case OP_FORITER_RANGE:
        case OP_FORITER_SPEC:
            // k=1 标记来自 FORLOOP 特化；落盘还原为对应泛型并清 k/C（C 是子类型，非 FORITER/FORLOOP 语义）
            if (i_k(ci))
                ci = (Instruction)((ci & ~(0x7Fu | (1u << 15) | (0xFFu << 16))) | OP_FORLOOP);
            else
                ci = (Instruction)((ci & ~(0x7Fu | (0xFFu << 16))) | OP_FORITER);
            break;
        case OP_CALL_PY_EXACT:
        case OP_CALL_NATIVE_FAST:
            // 运行时调用点特化：落盘还原 OP_CALL 并清调用点 IC 槽下标（C 域）
            ci = (Instruction)((ci & ~(0x7Fu | (0xFFu << 16))) | OP_CALL);
            break;
        case OP_CALL:
            // C 域在运行期缓存调用点 IC 槽下标；序列化前清零保持纯泛型字节码
            ci = (Instruction)(ci & ~(0xFFu << 16));
            break;
        default:
            break;
        }
        w.w32(ci);
    }
    for (uint32_t i = 0; i < p->ncode; i++)
        w.w32((strip || !p->lines) ? 0 : p->lines[i]);
    // 常量池（int48/double/str；不支持其他类型——编译产物只含这三类）
    w.w32(p->nk);
    for (uint32_t i = 0; i < p->nk; i++) {
        Value v = p->k[i];
        if (v_is_int(v)) {
            w.w8(1);
            w.w64((uint64_t)v_int(v));
        } else if (v_is_double(v)) {
            w.w8(2);
            w.w64(__builtin_bit_cast(uint64_t, v_dbl(v)));
        } else if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
            Str *s = (Str *)v_ptr(v);
            w.w8(3);
            w.wstr(s->data, s->len);
        } else if (v_is_ptr(v) && v_ptr(v)->tt == T_INT64) {
            w.w8(5);
            w.w64((uint64_t)((Int64 *)v_ptr(v))->v);
        } else if (v_is_bigint(v)) {
            BigInt *b = (BigInt *)v_ptr(v);
            w.w8(4);
            w.w8(b->neg);
            w.w32(b->len);
            for (uint32_t q = 0; q < b->len; q++)
                w.w32(b->limbs[q]);
        } else if (v_is_ptr(v) && v_ptr(v)->tt == T_BYTES) {
            Bytes *b = (Bytes *)v_ptr(v);
            w.w8(6);
            w.wstr(b->data, b->len);
        } else if (v == VAL_UNDEF) {
            w.w8(7); // 已删局部名哨兵（del x；审计-11 L5）。旧运行时按未知 tag 拒收本 .plc
        } else {
            w.w8(0); // 未知类型占位（不应出现）
        }
    }
    // 嵌套 Proto
    w.w32(p->nprotos);
    for (uint32_t i = 0; i < p->nprotos; i++)
        ser_proto(w, p->protos[i], strip);
    // upvalue 描述符
    w.w32(p->nupvals);
    for (uint32_t i = 0; i < p->nupvals; i++) {
        UpvalDesc &d = p->upvals[i];
        w.wstr_opt(d.name);
        w.w8(d.instack);
        w.w8(d.idx);
    }
    // 参数名
    w.w32(p->nparam_names);
    for (uint32_t i = 0; i < p->nparam_names; i++) {
        Str *s = p->param_names[i];
        w.wstr_opt(s);
    }
    // 异常表（v6+ 追加 hend：handler 区间终点——raise-from 隐式 __context__ 判据）
    w.w32(p->ntry);
    for (uint32_t i = 0; i < p->ntry; i++) {
        w.w32(p->tryb[i].start);
        w.w32(p->tryb[i].end);
        w.w32(p->tryb[i].handler);
        w.w8(p->tryb[i].depth);
        w.w32(p->tryb[i].hend);
    }
    w.w8(p->numparams);
    w.w8(p->is_vararg);
    w.w8(p->has_kwargs);
    w.w8(p->maxstack);
    w.w32(p->flags);
    // v2+ 追加：仅关键字形参名（尾部，v1 布局兼容）
    w.w32(p->nkwonly);
    for (uint32_t i = 0; i < p->nkwonly; i++) {
        Str *s = p->kwonly_names ? p->kwonly_names[i] : nullptr;
        w.wstr_opt(s);
    }
    // v4+ 追加段：注解源码串（null 标志 + str）。strip 档同样脱敏。
    w.wstr_opt(strip ? nullptr : p->annot);
    // v8+ 追加段：doc（null 标志 + str）、qualname（null 标志 + str）、first_line（u32）
    w.wstr_opt(strip ? nullptr : p->doc);
    w.wstr_opt(strip ? nullptr : p->qualname);
    w.w32(strip ? 0 : p->first_line);
    // v12+ 追加段：nposonly（`/` 之前的仅位置形参数个数，PEP 570）
    w.w8(p->nposonly);
    // v18+ 追加段：局部变量调试信息（唯一名表 + 区间条目）。strip 档整段清零。
    if (strip) {
        w.w32(0);
        w.w32(0);
    } else {
        w.w32(p->nvarnames);
        for (uint32_t i = 0; i < p->nvarnames; i++)
            w.wstr_opt(p->varnames ? p->varnames[i] : nullptr);
        w.w32(p->nlocalvars);
        for (uint32_t i = 0; i < p->nlocalvars; i++) {
            const ProtoLocalVar &e = p->localvars[i];
            w.w32(e.name);
            w.w8(e.reg);
            w.w32(e.start);
            w.w32(e.end);
        }
    }
}

bool pyl_serialize(VM &vm, Proto *p, const char *path, bool plain, bool strip) {
    (void)vm;
    Writer w;
    w.b.reserve(256);
    static const uint8_t magic[4] = {'P', 'y', 'L', 0};
    w.wbytes(magic, 4);
    w.w32(plain ? PYL_PLC_VER_PLAIN : PYL_PLC_VER_CRYPT);
    if (!plain) { // 预留 plain_len(4) + salt(8)：直接在最终缓冲写，避免 body/out 多次整块拷贝
        w.w32(0);
        w.w64(0);
    }
    size_t body_off = w.b.size(); // body 起点（proto 流）
    ser_proto(w, p, strip);
    if (plain) {
        uint32_t crc = crc32_buf(w.b.data() + body_off, w.b.size() - body_off);
        w.w32(crc);
    } else {
        uint32_t plain_len = (uint32_t)(w.b.size() - body_off);
        uint32_t crc = crc32_buf(w.b.data() + body_off, plain_len);
        uint64_t salt = m6_make_salt();
        uint32_t k[4];
        m6_derive(salt, k);
        for (int i = 0; i < 4; i++)
            w.b[8 + i] = (uint8_t)(plain_len >> (i * 8));
        for (int i = 0; i < 8; i++)
            w.b[12 + i] = (uint8_t)(salt >> (i * 8));
        size_t pad_len = (plain_len + 7) & ~(size_t)7;
        w.b.resize(body_off + pad_len, 0);
        m6_crypt(w.b.data() + body_off, pad_len, k, false); // 原地加密，零额外 body 拷贝
        uint32_t keytag = crc32_buf((const uint8_t *)k, sizeof(k));
        w.w32(crc ^ keytag);
    }
    FILE *f = fs_fopen(path, "wb");
    if (!f)
        return false;
    size_t wr = fwrite(w.b.data(), 1, w.b.size(), f);
    fclose(f);
    return wr == w.b.size();
}

// ---------------- 反序列化 ----
static Proto *deser_proto(VM &vm, Reader &r, int depth = 0);

static Proto *alloc_proto(VM &vm, uint32_t ncode, uint32_t nk, uint32_t nprotos, uint32_t nupvals, uint32_t nparams,
                          uint32_t ntry, uint32_t nkwo, uint32_t nvarnames, uint32_t nlocalvars) {
    Proto *p = (Proto *)gc_alloc(vm, T_PROTO, sizeof(Proto));
    memset((char *)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
    // 零计数段不分配；非零段按对齐合并为一次连续块分配（p->arrays 记基址，gc_free_proto 单次释放）。
    // 分配失败时 p 保持全零（计数=0/指针=null），由通用回收安全释放。
    const size_t NO = (size_t)-1;
    size_t total = 0;
    auto place = [&](uint64_t count, size_t elem, size_t align) -> size_t {
        if (count == 0 || total == NO)
            return NO;
        size_t off = (total + align - 1) & ~(align - 1);
        uint64_t bytes = (count + 1) * (uint64_t)elem; // +1 尾槽语义与原逐段分配一致
        if (bytes > (uint64_t)(NO - off)) {
            total = NO;
            return NO;
        }
        total = off + (size_t)bytes;
        return off;
    };
    size_t o_code = place(ncode, sizeof(Instruction), alignof(Instruction));
    size_t o_lines = place(ncode, sizeof(uint32_t), alignof(uint32_t));
    size_t o_k = place(nk, sizeof(Value), alignof(Value));
    size_t o_protos = place(nprotos, sizeof(Proto *), alignof(Proto *));
    size_t o_upvals = place(nupvals, sizeof(UpvalDesc), alignof(UpvalDesc));
    size_t o_pnames = place(nparams, sizeof(Str *), alignof(Str *));
    size_t o_tryb = place(ntry, sizeof(TryBlock), alignof(TryBlock));
    size_t o_kwo = place(nkwo, sizeof(Str *), alignof(Str *));
    size_t o_vnames = place(nvarnames, sizeof(Str *), alignof(Str *));
    size_t o_lvars = place(nlocalvars, sizeof(ProtoLocalVar), alignof(ProtoLocalVar));
    if (total == NO)
        return nullptr;
    uint8_t *base = total ? (uint8_t *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, total) : nullptr;
    if (total && !base)
        return nullptr;
    p->arrays = base;
    auto at = [&](size_t off) -> uint8_t * { return off == NO ? nullptr : base + off; };
    Instruction *code = (Instruction *)at(o_code);
    uint32_t *lines = (uint32_t *)at(o_lines);
    Value *k = (Value *)at(o_k);
    Proto **protos = (Proto **)at(o_protos);
    UpvalDesc *upvals = (UpvalDesc *)at(o_upvals);
    Str **param_names = (Str **)at(o_pnames);
    TryBlock *tryb = (TryBlock *)at(o_tryb);
    Str **kwonly_names = (Str **)at(o_kwo);
    Str **varnames = (Str **)at(o_vnames);
    ProtoLocalVar *localvars = (ProtoLocalVar *)at(o_lvars);
    p->code = code;
    p->lines = lines;
    p->ncode = ncode;
    p->k = k;
    p->nk = nk;
    p->protos = protos;
    p->nprotos = (uint16_t)nprotos;
    p->upvals = upvals;
    p->nupvals = (uint8_t)nupvals;
    p->param_names = param_names;
    p->nparam_names = (uint8_t)nparams;
    p->tryb = tryb;
    p->ntry = (uint16_t)ntry;
    p->kwonly_names = kwonly_names;
    p->nkwonly = (uint8_t)nkwo;
    p->varnames = varnames;
    p->nvarnames = (uint16_t)nvarnames;
    p->localvars = localvars;
    p->nlocalvars = (uint16_t)nlocalvars;
    // 引用槽先填空值再逐个填（填常量 / 串会分配）：半建对象不得带未初始化的槽
    for (uint32_t i = 0; i < nk; i++)
        p->k[i] = VAL_NONE;
    for (uint32_t i = 0; i < nprotos; i++)
        p->protos[i] = nullptr;
    for (uint32_t i = 0; i < nupvals; i++)
        p->upvals[i].name = nullptr;
    for (uint32_t i = 0; i < nparams; i++)
        p->param_names[i] = nullptr;
    for (uint32_t i = 0; i < nkwo; i++)
        p->kwonly_names[i] = nullptr;
    for (uint32_t i = 0; i < nvarnames; i++)
        p->varnames[i] = nullptr;
    return p;
}

// 可空 interned Str* 读（r8 标志 + rstr）；rstr 失败自置 bad，返回 nullptr
static Str *rstr_opt(VM &vm, Reader &r) {
    if (!r.r8())
        return nullptr;
    char *s;
    uint32_t sl;
    return r.rstr(&s, &sl) ? pyl_str_new(vm, s, sl, true) : nullptr;
}
// 可空字符串视图（body 在整次 deser 期间有效；不拷贝）
struct StrView {
    const char *p = nullptr;
    uint32_t n = 0;
};
static void rstr_opt_view(Reader &r, bool *has, StrView *out) {
    *has = r.r8() != 0;
    if (!*has || r.bad)
        return;
    char *s;
    uint32_t l;
    if (r.rstr(&s, &l)) {
        out->p = s;
        out->n = l;
    } else {
        r.bad = true;
    }
}

static Proto *deser_proto(VM &vm, Reader &r, int depth) {
    // 嵌套 Proto 深度上限——crafted 深链可在递归 deser 中打爆 C 栈；逐指令 op/寄存器/跳转校验在 deser_proto 内完成
    // 与 parser.h MAX_NEST 对齐：编译器允许的嵌套深度必须能被序列化/反序列化。
    static constexpr int MAX_PROTO_DEPTH = 250;
    if (depth > MAX_PROTO_DEPTH)
        return nullptr;
    Str *name = rstr_opt(vm, r);
    Str *source = rstr_opt(vm, r);
    Str *modname = rstr_opt(vm, r);
    if (r.bad)
        return nullptr;
    uint32_t ncode = r.r32();
    if (r.bad || ncode > 16 * 1024 * 1024 || (uint64_t)ncode * 8 > r.rem())
        return nullptr;
    if (!r.charge((uint64_t)ncode * 8 + 64))
        return nullptr; // code+lines 两份 4B/指令
    // code/lines 不建临时 vector：直接引用 body 内 LE 4B 数组，校验时按需读。
    const uint8_t *code_bytes = r.p + r.pos;
    r.pos += (size_t)ncode * 4;
    const uint8_t *lines_bytes = r.p + r.pos;
    r.pos += (size_t)ncode * 4;
    auto code_at = [&](uint32_t i) -> Instruction { return (Instruction)rd_u32le(code_bytes + (size_t)i * 4); };
    uint32_t nk = r.r32();
    if (r.bad || nk > 0x1FFFF || nk > r.rem())
        return nullptr;
    // KEnt 只存视图（body 全程有效），不再为每项分配 std::string/vector。
    if (!r.charge((uint64_t)nk * 48 + 64))
        return nullptr;
    struct KEnt {
        uint8_t tag;
        uint64_t u;    // int/double 位模式；BigInt 时存符号
        const char *s; // str/bytes 视图
        uint32_t sl;
        const uint8_t *bi; // BigInt 肢视图（LE 4B）
        uint32_t bi_n;
    };
    std::vector<KEnt> ks(nk);
    for (uint32_t i = 0; i < nk && !r.bad; i++) {
        ks[i].tag = r.r8();
        if (ks[i].tag == 1 || ks[i].tag == 2 || ks[i].tag == 5)
            ks[i].u = r.r64();
        else if (ks[i].tag == 3 || ks[i].tag == 6) {
            char *kp;
            uint32_t kl;
            if (!r.rstr(&kp, &kl))
                break;
            ks[i].s = kp;
            ks[i].sl = kl;
        } else if (ks[i].tag == 7) {
            // VAL_UNDEF：无载荷（已删局部名哨兵；审计-11 L5）
        } else if (ks[i].tag == 4) {
            uint8_t neg = r.r8();
            uint32_t nl = r.r32();
            if (r.bad || neg > 1 || nl > 65536 || (uint64_t)nl * 4 > r.rem()) {
                r.bad = true;
                break;
            }
            const uint8_t *bp = r.p + r.pos;
            r.pos += (size_t)nl * 4;
            ks[i].u = neg; // 复用 u 存符号
            ks[i].bi = bp;
            uint32_t bn = nl;
            for (uint32_t q = 0; q < nl; q++) {
                // 肢基是 2^30（bigint.cpp BI_BASE）：越界肢让后续运算回绕出错值
                if (rd_u32le(bp + (size_t)q * 4) >= (1u << 30)) {
                    r.bad = true;
                    break;
                }
            }
            if (r.bad)
                break;
            // 剥离高位零肢：防止畸形 .plc 构造 limbs=[0] 破坏 BigInt 规范不变量
            while (bn && rd_u32le(bp + (size_t)(bn - 1) * 4) == 0)
                bn--;
            ks[i].bi_n = bn;
        } else {
            r.bad = true;
            break;
        }
    }
    // 嵌套 Proto（流式顺序：先于 upvals）
    uint32_t nprotos = r.r32();
    // 与编译器上限对齐（codegen: protos.size() > 0xFFFF 才拒绝；nprotos 为 uint16）——
    // 4096 会让 4097–65535 个 def/class 的模块永远无法载入自己的缓存。
    if (r.bad || nprotos > 0xFFFF || nprotos > r.rem())
        return nullptr;
    if (!r.charge((uint64_t)nprotos * 256))
        return nullptr; // Proto 结构 + 数组项
    std::vector<Proto *> children;
    for (uint32_t i = 0; i < nprotos && !r.bad; i++) {
        Proto *c = deser_proto(vm, r, depth + 1);
        if (!c)
            return nullptr;
        children.push_back(c);
    }
    // upvalue 描述符（临时）
    uint32_t nup = r.r32();
    if (r.bad || nup > 255 || (size_t)nup * 3 > r.rem())
        return nullptr;
    if (!r.charge((uint64_t)nup * 16))
        return nullptr;
    struct UEnt {
        Str *name;
        uint8_t instack, idx;
    };
    std::vector<UEnt> us(nup);
    for (uint32_t i = 0; i < nup && !r.bad; i++) {
        us[i].name = rstr_opt(vm, r);
        if (r.bad)
            break;
        us[i].instack = r.r8();
        us[i].idx = r.r8();
    }
    // 参数名（临时）
    uint32_t npn = r.r32();
    if (r.bad || npn > 255 || npn > r.rem())
        return nullptr;
    if (!r.charge((uint64_t)npn * 8))
        return nullptr;
    std::vector<Str *> pns(npn, nullptr);
    for (uint32_t i = 0; i < npn && !r.bad; i++) {
        pns[i] = rstr_opt(vm, r);
        if (r.bad)
            break;
    }
    // 异常表（临时）
    uint32_t ntry = r.r32();
    if (r.bad || ntry > 0xFFFF || (size_t)ntry * 13 > r.rem())
        return nullptr;
    if (!r.charge((uint64_t)ntry * 16))
        return nullptr;
    std::vector<TryBlock> tbs(ntry);
    for (uint32_t i = 0; i < ntry && !r.bad; i++) {
        tbs[i].start = r.r32();
        tbs[i].end = r.r32();
        tbs[i].handler = r.r32();
        tbs[i].depth = r.r8();
        tbs[i].hend = r.r32();
    }
    uint8_t numparams = r.r8();
    uint8_t is_vararg = r.r8();
    uint8_t has_kwargs = r.r8();
    uint8_t maxstack = r.r8();
    uint32_t flags = r.r32();
    uint32_t nkwo = 0;
    std::vector<Str *> kwos;
    if (!r.bad) { // 仅关键字形参名
        nkwo = r.r32();
        if (r.bad || nkwo > 250 || nkwo > r.rem())
            return nullptr;
        if (!r.charge((uint64_t)nkwo * 8))
            return nullptr;
        kwos.resize(nkwo, nullptr);
        for (uint32_t i = 0; i < nkwo && !r.bad; i++) {
            kwos[i] = rstr_opt(vm, r);
            if (r.bad)
                break;
        }
    }
    StrView annot, docv, qualv; // 注解/doc/qualname 均为 body 视图
    bool has_annot = false, has_doc = false, has_qual = false;
    uint32_t first_line = 0;
    uint8_t nposonly = 0;
    if (!r.bad) {
        rstr_opt_view(r, &has_annot, &annot);
        if (!r.bad)
            rstr_opt_view(r, &has_doc, &docv);
        if (!r.bad)
            rstr_opt_view(r, &has_qual, &qualv);
        if (!r.bad)
            first_line = r.r32();
        if (!r.bad)
            nposonly = r.r8(); // v12+
    }
    // 局部变量调试信息（唯一名表 + 区间条目）
    std::vector<Str *> vns;
    std::vector<ProtoLocalVar> lvs;
    uint32_t nvn = 0, nlv = 0;
    if (!r.bad) {
        nvn = r.r32();
        if (r.bad || nvn > 65535 || nvn > r.rem())
            return nullptr;
        if (!r.charge((uint64_t)nvn * 8))
            return nullptr;
        vns.resize(nvn, nullptr);
        for (uint32_t i = 0; i < nvn && !r.bad; i++) {
            vns[i] = rstr_opt(vm, r);
            if (r.bad)
                break;
        }
        nlv = r.r32();
        if (r.bad || nlv > 65535 || (size_t)nlv * 13 > r.rem())
            return nullptr;
        if (!r.charge((uint64_t)nlv * 24))
            return nullptr;
        lvs.resize(nlv);
        for (uint32_t i = 0; i < nlv && !r.bad; i++) {
            uint32_t ni = r.r32();
            uint8_t rg = r.r8();
            uint32_t st = r.r32();
            uint32_t en = r.r32();
            if (r.bad || ni >= nvn || st > en || en > ncode)
                return nullptr;
            lvs[i].name = (uint16_t)ni;
            lvs[i].reg = rg;
            lvs[i].start = st;
            lvs[i].end = en;
        }
    }
    if (r.bad)
        return nullptr;
    // 结构校验（CRC 只保证完整、不保证合法；畸形 .plc 会让 VM 跳飞）
    if (numparams > 250 || maxstack > 250 || nposonly > numparams || nkwo > 250 || is_vararg > 1 || has_kwargs > 1 ||
        npn != numparams || (uint32_t)numparams + is_vararg + has_kwargs + nkwo + 1 > maxstack)
        return nullptr;
    if (ncode == 0 || nup == 0)
        return nullptr;
    if (flags & ~(PF_GENERATOR | PF_CLASSBODY | PF_VARARGS | PF_ASYNC | PF_ASYNCGEN))
        return nullptr;
    if ((flags & (PF_ASYNC | PF_ASYNCGEN)) && !(flags & PF_GENERATOR))
        return nullptr;
    if (depth == 0 && (nup != 1 || (flags & PF_GENERATOR)))
        return nullptr;
    for (uint32_t i = 0; i < npn; i++)
        if (!pns[i])
            return nullptr;
    for (uint32_t i = 0; i < nkwo; i++)
        if (!kwos[i])
            return nullptr;
    // v18 调试信息：名字必须齐、寄存器落在帧内
    for (uint32_t i = 0; i < nvn; i++)
        if (!vns[i])
            return nullptr;
    for (uint32_t i = 0; i < nlv; i++)
        if (lvs[i].reg >= maxstack)
            return nullptr;
    for (Proto *c : children) {
        if (c->nupvals == 0 || c->upvals[0].instack != 0 || c->upvals[0].idx != 0)
            return nullptr; // upvals[0] 恒为 <env> 链，禁绑父帧寄存器
        for (uint32_t u = 0; u < c->nupvals; u++) {
            if (c->upvals[u].instack) {
                if (c->upvals[u].idx >= maxstack)
                    return nullptr;
            } else {
                if (c->upvals[u].idx >= nup)
                    return nullptr;
                // upvals[0] 是每个 proto 的 <env> 链。u>0 若绑定父级 upvalue 0，就与 <env> 别名，
                // 随后 OP_SETUPVAL u 可把 <env> 改写为非 Dict（GETGLOBAL/SETGLOBAL 强转 Dict* 崩溃）。
                if (u > 0 && c->upvals[u].idx == 0)
                    return nullptr;
            }
        }
    }
    std::vector<uint8_t> after_extend(ncode, 0);
    for (uint32_t i = 1; i < ncode; i++) {
        if (i_op(code_at(i - 1)) == OP_EXTEND)
            after_extend[i] = 1;
    }
    for (uint32_t i = 0; i < ntry; i++) {
        // handler == ncode 亦越界（pc 越过末指令执行）——>= 收口
        if (tbs[i].start > tbs[i].end || tbs[i].end > ncode || tbs[i].handler >= ncode || after_extend[tbs[i].handler])
            return nullptr;
        // hend 为区间终点（== ncode 合法：RERAISE 恰为末指令），须 >= handler 且 <= ncode
        if (tbs[i].hend < tbs[i].handler || tbs[i].hend > ncode)
            return nullptr;
        // 进处理器时写 base[depth]（异常对象槽）：depth 必须落在帧内
        if (tbs[i].depth >= maxstack)
            return nullptr;
    }
    // 自身 upvalue 描述符：idx 相对**父帧**（instack=1 → 父帧寄存器号；否则 → 父级 upvalue 下标），
    // 上界由父 proto 侧的 children 循环按父帧的 maxstack/nup 校验；根 proto（depth 0）的唯一
    // upvalue 由宿主绑定 env、不取 idx。拿本 proto 自己的 maxstack/nup 当上界会误拒合法字节码
    // （闭包捕获父帧高寄存器局部变量、兄弟闭包各捕获不同外层变量时必现）——这里只校验标志取值域。
    for (uint32_t i = 0; i < nup; i++)
        if (us[i].instack > 1)
            return nullptr;
    // 指令级校验：常量/子 proto/upvalue 下标与跳转目标必须落在分配域内。
    // VM 运行时只校验 LOADK/CLOSURE/属性名；upvalue 与跳转目标缺失校验会让畸形 .plc 越界。
    uint32_t ext = 0;
    for (uint32_t i = 0; i < ncode; i++) {
        Instruction inst = code_at(i);
        Op iop = (Op)i_op(inst);
        if ((uint32_t)iop >= OP_COUNT)
            return nullptr;
        if (iop >= OP_FORLOOP_II && iop < OP_ADDK && iop != OP_SLICE_GET && iop != OP_CALL_KW)
            return nullptr; // 禁止 .plc 注入运行时 quickened 特化指令（SLICE_GET/CALL_KW 是编译器发射的正常指令）
        if (iop == OP_CALL_PY_EXACT || iop == OP_CALL_NATIVE_FAST)
            return nullptr; // 运行时调用点特化产物不落盘
        if (iop == OP_EXTEND) {
            if (i + 1 >= ncode || ext > 0xFFFFu)
                return nullptr;
            Op next_op = (Op)i_op(code_at(i + 1));
            if (next_op != OP_EXTEND && next_op != OP_GETFIELD && next_op != OP_SETFIELD && next_op != OP_SELF &&
                !(next_op == OP_TRYGETFIELD && i_k(code_at(i + 1)) == 0))
                return nullptr;
            ext = (ext << 8) | i_c(inst);
            continue;
        }
        if (ext != 0 && iop != OP_GETFIELD && iop != OP_SETFIELD && iop != OP_SELF &&
            !(iop == OP_TRYGETFIELD && i_k(inst) == 0))
            return nullptr;
        // 寄存器域：任何指令触及的最高寄存器必须落在帧内（畸形 .plc 的 A/B/C 可指向帧外，
        // VM 不做逐指令寄存器校验——越界写会污染相邻帧）。
        if (pyl_inst_reg_hi(inst) > (int)maxstack)
            return nullptr;
        switch ((Op)i_op(inst)) {
        case OP_LOADK:
            if (i_bx(inst) >= nk)
                return nullptr;
            break;
        case OP_GETGLOBAL:
        case OP_SETGLOBAL:
            if (i_bx(inst) >= nk || ks[i_bx(inst)].tag != 3)
                return nullptr;
            break;
        case OP_GETFIELD:
        case OP_SETFIELD:
        case OP_SELF: {
            uint32_t kx = (ext << 8) | i_c(inst);
            ext = 0;
            if (kx >= nk || ks[kx].tag != 3)
                return nullptr;
            break;
        }
        case OP_TRYGETFIELD:
            if (i_k(inst) == 0) {
                uint32_t kx = (ext << 8) | i_c(inst);
                ext = 0;
                if (kx >= nk || ks[kx].tag != 3)
                    return nullptr;
            }
            break;
        case OP_CLOSURE:
            if (i_bx(inst) >= nprotos)
                return nullptr;
            break;
        case OP_GETUPVAL:
        case OP_SETUPVAL:
            if (i_b(inst) == 0 || i_b(inst) >= nup)
                return nullptr; // upvals[0] 为 <env>，禁止读写篡改
            break;
        case OP_CALL:
            // B = 实参个数 + 1（至少 1；k=1 含 self/哨兵槽，至少 2）。B == 0 会让 VM 的 nargs = B - 1 下溢成
            // 0xFFFFFFFF。C 域为运行期调用点 IC 槽缓存，.plc 中必须为 0。
            if (i_b(inst) == 0 || (i_k(inst) && i_b(inst) < 2) || i_c(inst) != 0)
                return nullptr;
            break;
        case OP_CALL_KW:
            if (i_b(inst) < i_c(inst) || ((i_b(inst) - i_c(inst)) & 1) || (i_k(inst) && i_c(inst) < 1))
                return nullptr;
            break;
        case OP_ADDK:
        case OP_SUBK:
        case OP_MULK:
        case OP_DIVK:
        case OP_IDIVK:
        case OP_MODK:
        case OP_BANDK:
        case OP_BORK:
        case OP_BXORK:
        case OP_SHLK:
        case OP_SHRK:
        case OP_ISEQK:
        case OP_ISNEK:
        case OP_ISLTK:
        case OP_ISLEK:
        case OP_ISGTK:
        case OP_ISGEK: {
            uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
            if (kx >= nk || ks[kx].tag == 7)
                return nullptr;
            break;
        }
        case OP_CALL_GLOBAL: {
            uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
            if (i_b(inst) == 0 || kx >= nk || ks[kx].tag != 3)
                return nullptr;
            break;
        }
        case OP_TAILCALL:
            if (flags & PF_GENERATOR)
                return nullptr;
            if (i_b(inst) == 0 || (i_k(inst) && i_b(inst) < 2))
                return nullptr;
            for (uint32_t ti = 0; ti < ntry; ti++) {
                if (i >= tbs[ti].start && i < tbs[ti].end)
                    return nullptr;
            }
            break;
        case OP_MISC: {
            uint32_t sub = i_c(inst);
            if (sub > MISC_YIELD_FROM)
                return nullptr; // 非法 OP_MISC 子操作码
            if (sub == MISC_YIELD || sub == MISC_YIELD_FROM) {
                if (depth == 0 || !(flags & PF_GENERATOR))
                    return nullptr;
            } else if (sub != MISC_RAISE && sub != MISC_RERAISE && i_k(inst)) {
                return nullptr; // 仅 RAISE/RERAISE 使用 k 位（cause / 裸 raise）
            }
            break;
        }
        case OP_JMP: {
            int64_t t = (int64_t)i + 1 + i_sj(inst);
            if (t < 0 || t >= (int64_t)ncode || after_extend[(size_t)t])
                return nullptr;
            break;
        }
        case OP_JMPF:
        case OP_JMPT:
        case OP_FORPREP: {
            int64_t t = (int64_t)i + 1 + i_sbx(inst);
            if (t < 0 || t >= (int64_t)ncode || after_extend[(size_t)t])
                return nullptr;
            break;
        }
        case OP_FORITER:
        case OP_FORLOOP:
            if (i + 2 >= ncode)
                return nullptr; // skip-next 后继 JMP 须在指令区内
            if (i_op(code_at(i + 1)) != OP_JMP)
                return nullptr; // 协议：循环边后继恒为 JMP exit
            break;
        case OP_FCMPLT:
        case OP_FCMPLE:
        case OP_FCMPGT:
        case OP_FCMPGE:
        case OP_FCMPEQ:
        case OP_FCMPNE:
            if (i + 2 >= ncode)
                return nullptr;
            if (i_op(code_at(i + 1)) != OP_JMPF && i_op(code_at(i + 1)) != OP_JMPT)
                return nullptr;
            break;
        case OP_CONCAT:
            if (i_b(inst) > i_c(inst))
                return nullptr;
            break;
        default:
            break;
        }
    }
    if (ncode == 0)
        return nullptr;
    Instruction last_inst = code_at(ncode - 1);
    Op last_op = (Op)i_op(last_inst);
    // TAILCALL 不在白名单：VM 的 TAILCALL 各出口都继续取 pc+1 的下一条指令，末位 TAILCALL
    // 会读到 alloc_proto 多分配但未初始化的 ncode 槽并以堆垃圾分发任意操作码。编译器恒在
    // TAILCALL 之后补 RETURN，故合法字节码不受影响。
    if (last_op != OP_RETURN && last_op != OP_JMP &&
        !(last_op == OP_MISC && (i_c(last_inst) == MISC_RAISE || i_c(last_inst) == MISC_RERAISE)))
        return nullptr;
    // 组装
    Proto *p = alloc_proto(vm, ncode, nk, nprotos, nup, npn, ntry, nkwo, nvn, nlv);
    if (!p)
        return nullptr; // 分配失败
    p->name = name;
    if (p->name)
        gc_barrier(vm, (GCObject *)p, v_ptrv(p->name));
    p->source = source;
    if (p->source)
        gc_barrier(vm, (GCObject *)p, v_ptrv(p->source));
    p->module_name = modname;
    if (p->module_name)
        gc_barrier(vm, (GCObject *)p, v_ptrv(p->module_name));
    if (has_annot) {
        p->annot = pyl_str_new(vm, annot.p, annot.n, true);
        if (p->annot)
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->annot));
    }
    // v8：文档串不驻留（可能很长、只读）；限定名驻留（短、常比较）
    if (has_doc) {
        p->doc = pyl_str_new(vm, docv.p, docv.n, false);
        if (p->doc)
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->doc));
    }
    if (has_qual) {
        p->qualname = pyl_str_new(vm, qualv.p, qualv.n, true);
        if (p->qualname)
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->qualname));
    }
    p->first_line = first_line;
    p->nposonly = nposonly;
    if (ser_host_le()) {
        memcpy(p->code, code_bytes, (size_t)ncode * sizeof(uint32_t));
        memcpy(p->lines, lines_bytes, (size_t)ncode * sizeof(uint32_t));
    } else {
        for (uint32_t i = 0; i < ncode; i++) {
            p->code[i] = code_at(i);
            p->lines[i] = rd_u32le(lines_bytes + (size_t)i * 4);
        }
    }
    for (uint32_t i = 0; i < nk; i++) {
        if (ks[i].tag == 1)
            p->k[i] = pyl_int(vm, (int64_t)ks[i].u);
        else if (ks[i].tag == 2)
            p->k[i] = v_dblv(__builtin_bit_cast(double, ks[i].u));
        else if (ks[i].tag == 3)
            p->k[i] = v_ptrv(pyl_str_new(vm, ks[i].s, ks[i].sl, true));
        else if (ks[i].tag == 6)
            p->k[i] = v_ptrv(pyl_new_bytes(vm, ks[i].s, ks[i].sl));
        else if (ks[i].tag == 5)
            p->k[i] = pyl_int(vm, (int64_t)ks[i].u);
        else if (ks[i].tag == 4) {
            if (ks[i].bi_n == 0) {
                p->k[i] = v_int48(0);
            } else {
                BigInt *b = (BigInt *)gc_alloc(vm, T_BIGINT, sizeof(BigInt) + (size_t)ks[i].bi_n * sizeof(uint32_t));
                b->neg = (uint8_t)ks[i].u;
                b->len = ks[i].bi_n;
                for (uint32_t q = 0; q < b->len; q++)
                    b->limbs[q] = rd_u32le(ks[i].bi + (size_t)q * 4);
                p->k[i] = bi_canonical(vm, b);
            }
        } else if (ks[i].tag == 7)
            p->k[i] = VAL_UNDEF; // 已删局部名哨兵
        else
            p->k[i] = VAL_NONE;
        gc_barrier(vm, (GCObject *)p, p->k[i]); // 反序列化可能在 GCS_SWEEP 内：Proto 为 OLD，BigInt 等常量可为幼年
    }
    for (uint32_t i = 0; i < nprotos; i++) {
        p->protos[i] = children[i];
        if (p->protos[i])
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->protos[i]));
    }
    for (uint32_t i = 0; i < nup; i++) {
        p->upvals[i].name = us[i].name;
        if (p->upvals[i].name)
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->upvals[i].name));
        p->upvals[i].instack = us[i].instack;
        p->upvals[i].idx = us[i].idx;
    }
    for (uint32_t i = 0; i < npn; i++) {
        p->param_names[i] = pns[i];
        if (p->param_names[i])
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->param_names[i]));
    }
    for (uint32_t i = 0; i < nkwo; i++) {
        p->kwonly_names[i] = kwos[i];
        if (p->kwonly_names[i])
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->kwonly_names[i]));
    }
    for (uint32_t i = 0; i < nvn; i++) {
        p->varnames[i] = vns[i];
        if (p->varnames[i])
            gc_barrier(vm, (GCObject *)p, v_ptrv(p->varnames[i]));
    }
    for (uint32_t i = 0; i < nlv; i++)
        p->localvars[i] = lvs[i];
    for (uint32_t i = 0; i < ntry; i++)
        p->tryb[i] = tbs[i];
    p->numparams = numparams;
    p->is_vararg = is_vararg;
    p->has_kwargs = has_kwargs;
    p->maxstack = maxstack;
    p->flags = flags;
    return p;
}

uint32_t pyl_plc_version(const uint8_t *data, size_t sz) {
    if (!data || sz < 8 || memcmp(data, "PyL\0", 4) != 0)
        return 0;
    return rd_u32le(data + 4);
}

Proto *pyl_deserialize_buf(VM &vm, const uint8_t *data, size_t sz, const char *origin) {
    if (sz < 16 || sz > 64 * 1024 * 1024)
        return nullptr;
    const uint8_t *buf = data;
    if (memcmp(buf, "PyL\0", 4) != 0)
        return nullptr;
    uint32_t ver = rd_u32le(buf + 4); // 头字段恒 little-endian（大端主机不得 host-endian memcpy）

    // 只接受当前版本（v18 明文 / v19 加密）；更早或更新的版本一律拒收（缓存按陈旧处理、重编译覆写）。
    const bool is_crypt = (ver == PYL_PLC_VER_CRYPT);
    const bool is_plain = (ver == PYL_PLC_VER_PLAIN);
    // freeze 提前到落点前：正文解密/CRC 不分配 GC 对象，仅使后续反序列化处于冻结窗。
    vm.gc.freeze++;
    try {
        std::vector<uint8_t> body; // 仅密文分支：在 vector 内原地解密（明文直接指向输入）
        const uint8_t *body_ptr = nullptr;
        size_t body_len = 0;
        bool body_ok = true;
        if (is_crypt) {
            if (sz < 20 + 8 + 4)
                body_ok = false;
            else {
                uint32_t plain_len = rd_u32le(buf + 8);
                uint64_t salt = rd_u64le(buf + 12);
                size_t cipher_off = 20;
                // 密文与尾 tag 之间不得有空隙；写成精确相等
                if (plain_len == 0 || plain_len > 64 * 1024 * 1024 ||
                    cipher_off + ((size_t)plain_len + 7) / 8 * 8 + 4 != sz) {
                    body_ok = false;
                } else {
                    uint32_t tag_stored = rd_u32le(buf + sz - 4);
                    size_t pad_len = ((size_t)plain_len + 7) & ~(size_t)7;
                    uint32_t k[4];
                    m6_derive(salt, k);
                    body.resize(pad_len); // 失败走外层收口；不再 malloc→assign 二次拷贝
                    memcpy(body.data(), buf + cipher_off, pad_len);
                    m6_crypt(body.data(), pad_len, k, true);
                    uint32_t crc = crc32_buf(body.data(), plain_len);
                    uint32_t keytag = crc32_buf((const uint8_t *)k, sizeof(k));
                    if ((crc ^ keytag) != tag_stored) {
                        fprintf(vm.errout ? vm.errout : stderr,
                                "pylua: %s: bytecode integrity check failed (corrupted or tampered)\n",
                                origin ? origin : "<buffer>");
                        body_ok = false;
                    } else {
                        body_ptr = body.data();
                        body_len = plain_len; // 尾部 8B 对齐填充不参与解析
                    }
                }
            }
        } else if (is_plain) { // 明文：proto 流 + 尾 4 字节 CRC（零拷贝直接指向输入）
            uint32_t crc_stored = rd_u32le(buf + sz - 4);
            if (crc_stored != crc32_buf(buf + 8, (size_t)sz - 12)) {
                fprintf(vm.errout ? vm.errout : stderr, "pylua: %s: bytecode CRC mismatch (corrupted or tampered)\n",
                        origin ? origin : "<buffer>");
                body_ok = false;
            } else {
                body_ptr = buf + 8;
                body_len = (size_t)sz - 12;
            }
        } else {
            body_ok = false;
        }
        Proto *p = nullptr;
        if (body_ok) {
            Reader r{body_ptr, body_len, 0, false};
            // 预算：正常缓存的最坏放大≈8×（int 常量 9B 输入 / 72B KEnt），留 24× 余量并设 1GiB 上限；
            // 超支按坏缓存拒收（调用方重编译），不再出现"64MB 缓存要求数 GiB"的分配。
            uint64_t budget = (uint64_t)body_len * 24 + 8 * 1024 * 1024;
            r.budget = budget > 1024ull * 1024 * 1024 ? 1024ull * 1024 * 1024 : budget;
            p = deser_proto(vm, r);
            if (p && (r.bad || r.pos != r.n))
                p = nullptr;
        }
        vm.gc.freeze--;
        return p;
    } catch (const PylThrown &) {
        bool is_oom = v_is_ptr(vm.mem_err) && vm.err == vm.mem_err;
        vm.gc.freeze--;
        if (is_oom) { // .plc 反序列化 OOM 与 bad_alloc 同口径降级为坏缓存，不向装载路径重抛
            vm.err_pending = 0;
            return nullptr;
        }
        throw;
    } catch (const std::bad_alloc &) {
        // crafted 缓存仍可能在预算内触发真实 malloc 失败：按"坏缓存"降级（返回 nullptr →
        // 调用方重编译覆写），不能把 bad_alloc 原样穿过 import/prelude 的装载路径。
        vm.gc.freeze--;
        return nullptr;
    } catch (...) {
        // std::bad_alloc 等非 PylThrown 异常：同样必须收口，否则 gc.freeze 永久 +1。
        vm.gc.freeze--;
        throw;
    }
}

    struct DeserBufGuard {
        VM &vm;
        uint8_t *p = nullptr;
        size_t sz = 0;
        ~DeserBufGuard() {
            if (p) {
                gc_block_free(vm, p, sz);
                p = nullptr;
            }
        }
    };

Proto *pyl_deserialize(VM &vm, const char *path) {
    FILE *f = fs_fopen(path, "rb");
    if (!f)
        return nullptr;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 16 || sz > 64 * 1024 * 1024) {
        fclose(f);
        return nullptr;
    }
    uint8_t *buf = (uint8_t *)gc_block_alloc(vm, (size_t)sz);
    if (!buf) {
        fclose(f);
        return nullptr;
    }
    DeserBufGuard buf_guard{vm, buf, (size_t)sz};
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz)
        return nullptr;
    Coroutine *volatile entry_co = vm.co;
    Frame *volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    try {
        return pyl_deserialize_buf(vm, buf, (size_t)sz, path);
    } catch (const PylThrown &) {
        pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
        throw;
    } catch (...) {
        pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
        throw;
    }
}

} // namespace pyl
