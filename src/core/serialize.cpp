// serialize.cpp — 对象序列化 native 底座。

#include "../pyl.h"
#include <charconv>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <vector>
#include <string>

namespace pyl {

namespace {

#define SR_ARG(i) (vm.co->stack[args_base + (i)])

// 实例类的限定名成分（__module__ 与 __qualname__）：任一缺失/为空 → false（调用方按不支持处理）。
// 键口径与 pyl_ser_register 一致：<module>.<qualname>。
static bool type_qual_parts(VM& vm, Type* t, Str** mod, Str** qn) {
  if (!t || !t->dict) return false;
  Value mv;
  if (!dict_get_str(vm, t->dict, pyl_str_c(vm, "__module__"), &mv)) return false;
  if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_STR) return false;
  Str* m = (Str*)v_ptr(mv);
  Str* q = t->qualname ? t->qualname : t->name;
  if (!m->len || !q || !q->len) return false;
  *mod = m;
  *qn = q;
  return true;
}

// 编码期 memo 表：指针 → 首次访问序号。生命周期限于单次 dumps：
// 栈内联 64 槽开放寻址，首次遇到 memo 根才初始化；超过负载阈值再堆扩容。
// 常规小消息的容器记忆零堆分配（仅扩容时 new[]/delete[]）。
struct MemoTable {
  struct Slot { GCObject* key; uint32_t idx; };
  enum : uint32_t { kInlineCap = 64, kLoadPct = 70 };
  Slot inline_slots[kInlineCap];
  Slot* slots = nullptr;  // nullptr = 尚未启用（延迟到首个容器/实例）
  uint32_t cap = 0;
  uint32_t n = 0;

  MemoTable() = default;
  MemoTable(const MemoTable&) = delete;
  MemoTable& operator=(const MemoTable&) = delete;
  ~MemoTable() { release(); }

  static uint32_t hash_ptr(const GCObject* o) {
    uint64_t x = (uint64_t)(uintptr_t)o >> 4;  // 去掉对象对齐低位
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;                // 混洗低位，防幂次取模聚簇
    x ^= x >> 29;
    return (uint32_t)x;
  }

  void enable() {
    slots = inline_slots;
    cap = kInlineCap;
    for (uint32_t i = 0; i < cap; i++) { slots[i].key = nullptr; slots[i].idx = 0; }
  }

  bool find(GCObject* o, uint32_t* out) const {
    if (!slots) return false;
    uint32_t mask = cap - 1;
    uint32_t i = hash_ptr(o) & mask;
    for (;;) {
      GCObject* k = slots[i].key;
      if (!k) return false;
      if (k == o) { *out = slots[i].idx; return true; }
      i = (i + 1) & mask;
    }
  }

  void place(GCObject* o, uint32_t idx) {
    uint32_t mask = cap - 1;
    uint32_t i = hash_ptr(o) & mask;
    while (slots[i].key) i = (i + 1) & mask;
    slots[i].key = o;
    slots[i].idx = idx;
  }

  void grow() {
    uint32_t old_cap = cap;
    Slot* old = slots;
    uint32_t new_cap = old_cap * 2;
    Slot* ns = new Slot[new_cap]();  // 失败抛 bad_alloc：旧表保持原样，由清理路径释放
    slots = ns;
    cap = new_cap;
    for (uint32_t i = 0; i < old_cap; i++)
      if (old[i].key) place(old[i].key, old[i].idx);
    if (old != inline_slots) delete[] old;
  }

  void put(GCObject* o) {  // 只插入新键；idx 按首次访问顺序递增（与旧 map.size() 同序）
    if (!slots) enable();
    if ((uint64_t)(n + 1) * 100 > (uint64_t)cap * kLoadPct) grow();
    place(o, n);
    n++;
  }

  void release() {
    if (slots && slots != inline_slots) delete[] slots;
    slots = nullptr;
    cap = 0;
    n = 0;
  }
};

// ---------------- 编码器 ----
struct SerEnc {
  struct TypeHookEnt { Type* t = nullptr; Value f = VAL_UNDEF; };
  VM& vm;
  StrBuf sb;
  MemoTable memo;            // 指针 → memo 序号
  TypeHookEnt gs_cache[4];   // __getstate__ 按类型缓存
  int depth = 0;

  explicit SerEnc(VM& v) : vm(v) { sb.init(); }

  [[noreturn]] void fail_type(const char* t) {
    // 【审计 P1 2026-11-22】freeze/缓冲清理统一交入口 catch 落地（pyl_sb_cleanup + freeze--）：此处散点解冻与落地并存会双重递减
    pyl_error(vm, EXC_TYPE, "cannot serialize %s", t);
  }
  void put_i64(int64_t x) {  // 十进制（i..e / R 段 / num 前缀复用）
    char buf[24];
    auto r = std::to_chars(buf, buf + sizeof buf, x);
    sb.put(vm, buf, (uint32_t)(r.ptr - buf));
  }
  void put_u32(uint32_t x) {  // 长度前缀（<len>: 口径）
    char buf[16];
    auto r = std::to_chars(buf, buf + sizeof buf, x);
    sb.put(vm, buf, (uint32_t)(r.ptr - buf));
  }
  void put_strraw(const char* p, uint32_t n) {  // <len>:<bytes>（str/float 共形）
    put_u32(n);
    sb.putc1(vm, ':');
    if (n && n <= 0xFFFFFFFFu - 16) sb.need(vm, n);  // 已知长度：一次预留，省倍增拷贝
    sb.put(vm, p, n);
  }
  void put_strbody(Str* s) { put_strraw(s->data, s->len); }
  void put_hex(const uint8_t* p, uint32_t n) {
    put_u32(n);
    sb.putc1(vm, ':');
    if (n && n <= (0xFFFFFFFFu - 16) / 2) sb.need(vm, n * 2 + 16);
    const char* H = PYL_HEX_LC;
    char buf[4096];  // 批量转换：每字节 2 字符，4096 一次 sb.put（每字节只做一次扩容检查）
    uint32_t j = 0;
    for (uint32_t i = 0; i < n; i++) {
      buf[j++] = H[p[i] >> 4];
      buf[j++] = H[p[i] & 15];
      if (j == sizeof buf) {
        sb.put(vm, buf, j);
        j = 0;
      }
    }
    if (j) sb.put(vm, buf, j);
  }
  void emit_memo_get(uint32_t idx) {
    sb.putc1(vm, 'r');
    put_i64((int64_t)idx);
    sb.putc1(vm, 'e');
  }

  void enc(Value v) {
    if (++depth > 512) pyl_error(vm, EXC_VALUE, "serialize: too deep");  // 清理统一走入口落地
    if (v_is_none(v)) { sb.putc1(vm, 'N'); depth--; return; }
    if (v == VAL_TRUE) { sb.putc1(vm, 'T'); depth--; return; }
    if (v == VAL_FALSE) { sb.putc1(vm, 'F'); depth--; return; }
    if (v_is_double(v)) {  // f<len>:<repr>（无终结 e，协议同脚本版）。
      // 直渲染进栈缓冲：不再为每个 float 分配一个 Str（旧路径分配 + 复制）
      sb.putc1(vm, 'f');
      char buf[64];
      put_strraw(buf, dbl_repr_to(buf, v_dbl(v)));
      depth--;
      return;
    }
    if (v_is_int(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64)) {  // i<十进制>e 直出
      int64_t x;
      v_as_int64(vm, v, &x);
      sb.putc1(vm, 'i');
      put_i64(x);
      sb.putc1(vm, 'e');
      depth--;
      return;
    }
    if (v_is_bigint(v)) {  // 大数：十进制串（同脚本版 str(v)）
      sb.putc1(vm, 'i');
      Str* s = pyl_strvalue(vm, v);
      // PinGuard：转码产物 fresh 无根——op 只钉 v 不钉产物，sb.put 扩容窗（同 T_U32STR 分支 up 先例）
      sb.put(vm, s->data, s->len);
      sb.putc1(vm, 'e');
      depth--;
      return;
    }
    if (!v_is_ptr(v)) { depth--; fail_type(pyl_type_name(vm, v)); }
    GCObject* o = v_ptr(v);
    // L3 守卫化（余量迁移轮③）：逐层析构保 O(depth) 槽位——勿改入口水位式：宽结构（长列表逐元素 pin）会把槽位放大到 O(值数)，可撞 PYL_MAX_STACK
    // dumps 入口已 gc.freeze：窗口内不回收也不搬迁，v/子元素只需 C 局部存活。
    auto memoed = [&]() {
      uint32_t idx;
      if (memo.find(o, &idx)) { emit_memo_get(idx); return true; }
      return false;
    };
    auto memo_put = [&]() { memo.put(o); };
    switch (o->tt) {
      case T_STR:
        sb.putc1(vm, 's');
        put_strbody((Str*)o);
        break;
      case T_DECIMAL: {
        sb.putc1(vm, 'D');
        Str* ds = dec_to_str(vm, (Decimal*)o);  // 当前 ctx capitals——读回重建同值
        put_strbody(ds);
        break;
      }
      case T_U32STR: {
        sb.putc1(vm, 'U');
        Str* us = pyl_u32str_to_str(vm, (U32Str*)o);
        put_strbody(us);
        break;
      }
      case T_BYTES:
        sb.putc1(vm, 'B');
        put_hex((const uint8_t*)((Bytes*)o)->data, ((Bytes*)o)->len);
        break;
      case T_BYTEARRAY: {
        ByteArray* b = (ByteArray*)o;
        sb.putc1(vm, 'A');
        put_hex(b->data, b->size);
        break;
      }
      case T_ARRAY: {
        Array* a = (Array*)o;
        uint64_t nb = (uint64_t)a->size * arr_itemsize(a);
        if (nb > 0xFFFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "serialize: array too large");
        sb.putc1(vm, 'y');
        sb.putc1(vm, arr_typecode_char(a));
        put_hex(a->data, (uint32_t)nb);
        break;
      }
      case T_RANGE: {  // Ri<a>ei<b>ei<c>ee（不可变，无 memo）
        Range* r = (Range*)o;
        sb.putc1(vm, 'R');
        sb.putc1(vm, 'i'); put_i64(r->start); sb.putc1(vm, 'e');
        sb.putc1(vm, 'i'); put_i64(r->stop);  sb.putc1(vm, 'e');
        sb.putc1(vm, 'i'); put_i64(r->step);  sb.putc1(vm, 'e');
        sb.putc1(vm, 'e');
        break;
      }
      case T_LIST: {
        if (memoed()) break;
        memo_put();  // 先注册后编子元素（循环引用闭合，脚本版同序）
        List* l = (List*)o;
        sb.putc1(vm, 'l');
        for (uint32_t i = 0; i < l->size; i++) enc(l->items[i]);  // nogc: 入口已 gc.freeze，窗内不发生回收
        sb.putc1(vm, 'e');
        break;
      }
      case T_TUPLE: {  // 不作 memo 根（不可变）
        Tuple* t = (Tuple*)o;
        sb.putc1(vm, 'u');
        for (uint32_t i = 0; i < t->len; i++) enc(t->items[i]);  // nogc: 同上
        sb.putc1(vm, 'e');
        break;
      }
      case T_DICT: {
        if (memoed()) break;
        memo_put();
        Dict* d = (Dict*)o;
        sb.putc1(vm, 'd');
        for (uint32_t i = 0; i < d->esize; i++) {  // nogc: 入口已 gc.freeze，窗内不发生回收
          if (d->entries[i].k == VAL_UNDEF) continue;
          Value ek = d->entries[i].k, ev = d->entries[i].v;
          enc(ek);
          enc(ev);
        }
        sb.putc1(vm, 'e');
        break;
      }
      case T_SET: {  // set/frozenset 共用 T_SET（frozen 位分流 S/Z；frozenset 不作根）
        Set* s = (Set*)o;
        if (!s->frozen) {
          if (memoed()) break;
          memo_put();
        }
        sb.putc1(vm, s->frozen ? 'Z' : 'S');
        for (uint32_t i = 0; i < s->items->esize; i++) {  // nogc: 入口已 gc.freeze，窗内不发生回收
          if (s->items->entries[i].k == VAL_UNDEF) continue;
          enc(s->items->entries[i].k);
        }
        sb.putc1(vm, 'e');
        break;
      }
      case T_INSTANCE: {
        Instance* in = (Instance*)o;
        TypeHookEnt& gce = gs_cache[((uintptr_t)in->type >> 4) & 3];  // 同类实例密集：省重复 MRO 查找
        Value g;
        if (gce.t == in->type) {
          g = gce.f;
        } else {
          g = type_find_attr(vm, in->type, pyl_str_c(vm, "__getstate__"));
          // object.__getstate__ 是 3.11+ 默认状态方法（copy 用）；serialize 仍按旧口径要求
          // 类自定义 __getstate__，否则任意实例都会变得可序列化（185 回归）。
          if (g != VAL_UNDEF) {
            Value obj_gs;
            if (dict_get_str(vm, vm.object_type->dict, pyl_str_c(vm, "__getstate__"), &obj_gs) &&
                g == obj_gs)
              g = VAL_UNDEF;
          }
          gce.t = in->type;
          gce.f = g;
        }
        if (g == VAL_UNDEF) { depth--; fail_type("instance"); }
        // state 先求值，后注册 memo，再输出标记（脚本版同序：state 内含 self 可回引）
        Value self = v;  // op 槽持 v（守卫化后免读回）
        Value state = pyl_call(vm, g, &self, 1);  // 未绑定：显式传 self
        [[maybe_unused]] PinGuard spg(vm, v_is_ptr(state) ? state : VAL_NONE);  // state 递归编期间保活
        if (memoed()) break;
        memo_put();
        // v3：'K' 写 <len>:<module><len>:<qualname>（类名必须可限定；不再产出 v2 'C' 裸名标记）
        Str *mod = nullptr, *qn = nullptr;
        if (!type_qual_parts(vm, in->type, &mod, &qn)) { depth--; fail_type("instance without __module__"); }
        sb.putc1(vm, 'K');
        put_strbody(mod);
        put_strbody(qn);
        enc(state);
        sb.putc1(vm, 'e');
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
struct SerDec {
  // 一个载荷内同类实例密集：类解析与 __setstate__ 各做小缓存（命中按字节/指针全等校验）
  struct ClsEnt { uint32_t mat = 0, mlen = 0, qat = 0, qlen = 0; Value cls = VAL_UNDEF; };
  struct HookEnt { Type* t = nullptr; Value f = VAL_UNDEF; };
  VM& vm;
  const char* s;
  uint32_t n, i = 0;
  std::vector<Value> refs;
  ClsEnt cls_cache[8];
  HookEnt ss_cache[4];

  SerDec(VM& v, const char* ss, uint32_t nn) : vm(v), s(ss), n(nn) {}

  static uint64_t fnv1a(const char* p, uint32_t n, uint64_t h) {
    for (uint32_t k = 0; k < n; k++) {
      h ^= (uint8_t)p[k];
      h *= 1099511628211ull;
    }
    return h;
  }
  static int cap_len(uint32_t n) { return (int)(n > 120 ? 120 : n); }  // fail 缓冲 160，防截断后 %.*s 越读

  [[noreturn]] void fail(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char msg[160];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    // 【审计 P1 2026-11-22】freeze-- 统一交入口 catch 落地（散点解冻并存会双重递减）
    pyl_error(vm, EXC_VALUE, "serialize: %s at %u", msg, i);
  }
  uint8_t peek() {
    if (i >= n) fail("unexpected end");
    return (uint8_t)s[i];
  }
  void take(char ch) {
    if (i >= n || s[i] != ch) fail("expected '%c'", ch);
    i++;
  }
  uint32_t num() {  // 无符号数字串（len 前缀 / 回引序号）
    uint32_t j = i;
    while (j < n && s[j] >= '0' && s[j] <= '9') j++;
    if (j == i) fail("expected number");
    uint64_t r = 0;
    for (uint32_t k = i; k < j; k++) {
      r = r * 10 + (uint64_t)(s[k] - '0');
      if (r > 0xFFFFFFFFull) fail("number too large");
    }
    i = j;
    return (uint32_t)r;
  }
  // i 标记体：[+-]?数字+ 'e' —— i64 域内直取，超界升 bigint（脚本版 int 同梯升）
  Value dec_int() {
    uint32_t j = i;
    if (j < n && (s[j] == '-' || s[j] == '+')) j++;
    uint32_t ds = j;
    while (j < n && s[j] >= '0' && s[j] <= '9') j++;
    if (j == ds) fail("bad int");
    int64_t iv;
    if (str_to_int64(s + i, j - i, &iv)) {
      i = j;
      take('e');
      return pyl_int(vm, iv);
    }
    bool neg = s[i] == '-';
    uint32_t digits_at = i + ((s[i] == '-' || s[i] == '+') ? 1 : 0);  // bi_from_base 只收无符号
    BigInt* b = bi_from_base(vm, 10, s + digits_at, j - digits_at);
    if (neg && b->len) b->neg = 1;
    i = j;
    take('e');
    return bi_canonical(vm, b);
  }
  std::pair<uint32_t, uint32_t> len_colon() {  // <num>':'
    uint32_t ln = num();
    take(':');
    if (ln > n - i) fail("length overflows input");
    return {ln, i};
  }
  Bytes* dec_hex(uint32_t nbytes) {
    if (nbytes > 0x7FFFFFFFu) fail("length overflows input");  // 防 nbytes*2 回绕
    if (nbytes * 2 > n - i) fail("length overflows input");
    Bytes* b = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + nbytes);
    b->len = nbytes;
    b->hash = 0;  // 先清字段（gc_alloc 不清零）
    // 单趟：边校验边转换（旧版先整段校验再整段转换，两次扫）
    const char* q = s + i;
    for (uint32_t k = 0; k < nbytes; k++) {
      int hi = pyl_hexval((uint8_t)q[2 * k]);
      int lo = pyl_hexval((uint8_t)q[2 * k + 1]);
      if (hi < 0 || lo < 0) fail("bad hex");
      b->data[k] = (char)(hi * 16 + lo);
    }
    i += nbytes * 2;
    return b;
  }

  // ---------------- 类名解析（v3 限定名：精确键 → 显式表裸名键 → 跨 VM 唯一后缀） ----------------
  Value as_class(Value v) {  // 表项必须是类（旧实现按「未知类」报，这里区分得更明确）
    if (!v_is_ptr(v) || v_ptr(v)->tt != T_TYPE) fail("class entry is not a class");
    return v;
  }
  static bool key_is_qualified(Str* key, const char* mod, uint32_t ml, const char* qn, uint32_t ql) {
    if ((uint64_t)key->len != (uint64_t)ml + 1 + ql) return false;
    if (memcmp(key->data, mod, ml) != 0) return false;
    if (key->data[ml] != '.') return false;
    return memcmp(key->data + ml + 1, qn, ql) == 0;
  }
  // 键与 (p,n) 精确相等（逐字节，免为查找分配临时 Str）
  bool exact_key(Dict* d, const char* p, uint32_t nlen, Value* out) {
    for (uint32_t k = 0; k < d->esize; k++) {
      Entry& e = d->entries[k];
      if (e.k == VAL_UNDEF) continue;
      if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR)) continue;
      Str* key = (Str*)v_ptr(e.k);
      if (key->len != nlen) continue;
      if (memcmp(key->data, p, nlen) == 0) {
        *out = e.v;
        return true;
      }
    }
    return false;
  }
  // 键以 '.'+qn 结尾的唯一项：跨 VM（模块名不同）的同名类解析；多命中按歧义报错，不再猜
  Value suffix_class(Dict* d, const char* qn, uint32_t ql) {
    Value hit = VAL_UNDEF;
    uint32_t nhit = 0;
    for (uint32_t k = 0; k < d->esize; k++) {
      Entry& e = d->entries[k];
      if (e.k == VAL_UNDEF) continue;
      if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR)) continue;
      Str* key = (Str*)v_ptr(e.k);
      if (key->len <= ql) continue;  // 相等情形走精确键
      if (key->data[key->len - ql - 1] != '.') continue;
      if (memcmp(key->data + key->len - ql, qn, ql) != 0) continue;
      if (++nhit > 1) break;
      hit = e.v;
    }
    if (nhit > 1) fail("ambiguous class %.*s", cap_len(ql), qn);
    if (nhit == 0) return VAL_UNDEF;
    return as_class(hit);
  }
  // v3 解析序：限定键 → 裸 qualname 键（显式 classes 表，如 threads 的模块类收集）→ 唯一后缀
  Value find_class(Dict* d, const char* mod, uint32_t ml, const char* qn, uint32_t ql) {
    if (!d) fail("unknown class %.*s.%.*s", cap_len(ml), mod, cap_len(ql), qn);
    for (uint32_t k = 0; k < d->esize; k++) {
      Entry& e = d->entries[k];
      if (e.k == VAL_UNDEF) continue;
      if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR)) continue;
      if (key_is_qualified((Str*)v_ptr(e.k), mod, ml, qn, ql)) return as_class(e.v);
    }
    Value out;
    if (exact_key(d, qn, ql, &out)) return as_class(out);
    out = suffix_class(d, qn, ql);
    if (out != VAL_UNDEF) return out;
    fail("unknown class %.*s.%.*s", cap_len(ml), mod, cap_len(ql), qn);
  }
  // 类解析缓存：同一载荷里同类实例只做一次线性查找（字节全等校验，槽位按 hash 选）
  Value class_at(Dict* classes, uint32_t mat, uint32_t ml, uint32_t qat, uint32_t ql) {
    uint64_t h = fnv1a(s + qat, ql, fnv1a(s + mat, ml, 1469598103934665603ull));
    ClsEnt& e = cls_cache[h & 7];
    if (e.cls != VAL_UNDEF && e.mlen == ml && e.qlen == ql &&
        memcmp(s + e.mat, s + mat, ml) == 0 && memcmp(s + e.qat, s + qat, ql) == 0)
      return e.cls;
    Value cls = find_class(classes, s + mat, ml, s + qat, ql);
    e.mat = mat;
    e.mlen = ml;
    e.qat = qat;
    e.qlen = ql;
    e.cls = cls;
    return cls;
  }
  Value setstate_of(Type* t) {
    HookEnt& e = ss_cache[((uintptr_t)t >> 4) & 3];
    if (e.t == t) return e.f;
    Value f = type_find_attr(vm, t, pyl_str_c(vm, "__setstate__"));
    e.t = t;
    e.f = f;
    return f;
  }
  // 'K'：无参构造 → 入 refs → 解 state → __setstate__ → 收 'e'
  Value make_instance(Dict* classes, Value cls) {
    // loads 入口已 gc.freeze：cls（T_TYPE，非移动）与 ctor 产物 obj 在解码窗内都不会被回收/搬迁。
    Value obj = pyl_call(vm, cls, nullptr, 0);
    refs.push_back(obj);            // 先入 refs 后 setstate（循环引用）
    Value state = dec(classes);
    if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE) fail("ctor not a class");
    Instance* in = (Instance*)v_ptr(obj);
    Value f = setstate_of(in->type);
    if (f == VAL_UNDEF) fail("missing __setstate__");
    Value sargs[2] = {obj, state};
    pyl_call(vm, f, sargs, 2);      // 未绑定：显式传 self
    take('e');
    return obj;
  }

  Value dec(Dict* classes) {
    if (++depth > 512) fail("too deep");
    uint8_t c = peek();
    Value r;
    switch (c) {
      case 'N': i++; r = VAL_NONE; break;
      case 'T': i++; r = VAL_TRUE; break;
      case 'F': i++; r = VAL_FALSE; break;
      case 'i': i++; r = dec_int(); break;
      case 'f': {
        i++;
        auto [ln, at] = len_colon();
        if (memchr(s + at, 0, ln) != nullptr) fail("bad float");
        double d = 0.0;
        bool ok;
        if (ln < 64) {  // 快路径：栈缓冲 + std::from_chars（locale 无关、无堆分配）
          char fbuf[64];
          memcpy(fbuf, s + at, ln);
          fbuf[ln] = 0;
          const char* b = fbuf;
          const char* e = fbuf + ln;
          if (ln && *b == '+') b++;  // from_chars 不收前导 '+'（旧 strtod 接受）
          auto fr = std::from_chars(b, e, d);
          if (fr.ec == std::errc() && fr.ptr == e) {
            ok = true;
          } else {  // 溢出/下溢/异常写法：回落 strtod，保持旧语义
            ok = str_to_double_l10n(fbuf, &d);
          }
        } else {  // 超长数字串：旧路径（堆缓冲 + 异常清理登记）
          std::string fbuf(s + at, ln);
          CxxGuard<std::string> gfbuf(vm, &fbuf);
          ok = str_to_double_l10n(fbuf.c_str(), &d);
        }
        if (!ok) fail("bad float");
        i = at + ln;
        r = v_dblv(d);
        break;
      }
      case 's': {
        i++;
        auto [ln, at] = len_colon();
        r = v_ptrv(pyl_str_new(vm, s + at, ln, false));  // v2：len 即字节
        i = at + ln;
        break;
      }
      case 'U': {
        i++;
        auto [ln, at] = len_colon();
        Str* us = pyl_str_new(vm, s + at, ln, false);
        r = v_ptrv(pyl_u32str_from_str(vm, us));
        i = at + ln;
        break;
      }
      case 'D': {
        i++;
        auto [ln, at] = len_colon();
        Str* ds = pyl_str_new(vm, s + at, ln, false);
        PinGuard dp(vm, v_ptrv(ds));  // 构造窗保活
        r = dec_construct(vm, v_ptrv(ds), nullptr);
        i = at + ln;
        break;
      }
      case 'B': {
        i++;
        auto [ln, at] = len_colon();
        (void)at;
        r = v_ptrv(dec_hex(ln));
        break;
      }
      case 'A': {
        i++;
        auto [ln, at] = len_colon();
        (void)at;
        Value hb = v_ptrv(dec_hex(ln));
        ByteArray* b = pyl_new_bytearray(vm, v_bl_data(hb), ln);  // 紧邻的一次分配：无 GC 点
        r = v_ptrv(b);
        break;
      }
      case 'y': {
        i++;
        char tc = (char)peek();  // 先判界（旧版 s[i++] 越过末字节 → 越界读）
        i++;
        auto [ln, at] = len_colon();
        (void)at;
        Value hb = v_ptrv(dec_hex(ln));
        Array* a = pyl_new_array(vm, tc);
        uint8_t isz = arr_itemsize(a);
        if (ln % isz != 0) fail("bad array bytes");
        if (ln) {
          // 必须走 arr_reserve：它经 gc_block_grow_checked 分配并 gc_payload_add 记账，与
          // gc_free_array 的 gc_payload_sub/gc_block_free 成对。直接 pyl_realloc_checked 会让
          // 分配器块被 gc_block_free 塞进 pool 空闲链（后续当作 GC 块复用），payload 记账也永久漂移。
          arr_reserve(vm, a, ln / isz);
          a->size = ln / isz;  // arr_reserve 只保证容量（2 的幂），size 由调用方定
          memcpy(a->data, v_bl_data(hb), ln);
        }
        r = v_ptrv(a);
        break;
      }
      case 'R': {
        i++;
        Value a = dec(classes), b2 = dec(classes), c3 = dec(classes);
        int64_t ia, ib, ic;
        if (!v_as_int64(vm, a, &ia) || !v_as_int64(vm, b2, &ib) || !v_as_int64(vm, c3, &ic))
          fail("bad range args");
        take('e');
        if (ic == 0) fail("range step cannot be zero");
        r = v_ptrv(pyl_new_range(vm, ia, ib, ic));
        break;
      }
      case 'r': {
        i++;
        uint32_t idx = num();
        take('e');
        if (idx >= refs.size()) fail("bad reference");
        r = refs[idx];
        break;
      }
      case 'l': {
        i++;
        List* l = pyl_new_list(vm);
        [[maybe_unused]] PinGuard p(vm, v_ptrv(l));  // L3 守卫化：子元素递归期间保活
        refs.push_back(v_ptrv(l));  // 无再入改写——原防御性回写删除
        while (peek() != 'e') {  // nogc: 入口已 gc.freeze，窗内不发生回收
          Value x = dec(classes);
          list_push(vm, l, x);
        }
        i++;
        r = v_ptrv(l);
        break;
      }
      case 'u': {  // tuple：不作 refs 根
        i++;
        // 用 GC 容器收集（旧 std::vector 在 dec 抛错时需手动保证释放 → 改用 GC 容器）
        List* l = pyl_new_list(vm);
        PinGuard p(vm, v_ptrv(l));  // 子元素递归期间保活（ABI v7：分配不自动入根）
        while (peek() != 'e') {
          Value x = dec(classes);
          list_push(vm, l, x);
        }
        i++;
        r = v_ptrv(pyl_new_tuple(vm, l->items, l->size));
        break;
      }
      case 'd': {
        i++;
        Dict* d = pyl_new_dict(vm);
        [[maybe_unused]] PinGuard p(vm, v_ptrv(d));  // L3 守卫化：同 'l'
        refs.push_back(v_ptrv(d));
        while (peek() != 'e') {  // nogc: 入口已 gc.freeze，窗内不发生回收
          Value k = dec(classes);
          Value v = dec(classes);
          dict_set(vm, d, k, v);
        }
        i++;
        r = v_ptrv(d);
        break;
      }
      case 'S': case 'Z': {
        i++;
        Set* st = pyl_new_set(vm, c == 'Z');  // Z = frozenset
        [[maybe_unused]] PinGuard p(vm, v_ptrv(st));  // L3 守卫化：同 'l'
        if (c == 'S') refs.push_back(v_ptrv(st));  // frozenset 不作根
        while (peek() != 'e') {  // nogc: 入口已 gc.freeze，窗内不发生回收
          Value x = dec(classes);
          dict_set(vm, st->items, x, VAL_NONE);
        }
        i++;
        r = v_ptrv(st);
        break;
      }
      case 'K': {  // v3：K<len>:<module><len>:<qualname><state>e（无分隔符，两个长度前缀定界）
        i++;
        auto [ml, mat] = len_colon();
        i = mat + ml;
        auto [ql, qat] = len_colon();
        i = qat + ql;
        // 零分配：直接用载荷内字节区间解析（旧版每实例为 module/qualname 各建一个 Str）
        r = make_instance(classes, class_at(classes, mat, ml, qat, ql));
        break;
      }
      default:
        fail("bad tag");
    }
    depth--;
    return r;
  }
  int depth = 0;
};

// ---------------- 模块入口（导出给 stdlib.cpp 挂接——new_module/mod_fn 为其内部static；匿名 namespace 内的 SerEnc/SerDec 对本 TU 可见）
}  // namespace

Value pyl_ser_dumps(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "dumps() takes exactly one argument");
  vm.gc.freeze++;
  // 【审计 P1 2026-11-22】__getstate__ 可抛用户异常
  SerEnc e(vm);
  jmp_buf dz_jb;  // owner 令牌（仅地址比较）
  jmp_buf* volatile dz_saved = vm.recover;
  Coroutine* volatile dz_co = vm.co;
  CallInfo* volatile dz_ci = vm.co->ci;
  uint32_t volatile dz_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;
  uint32_t volatile localpin_n0 = vm.local_pin_n;
  vm.recover = &dz_jb;
  try {
  {
    pyl_sb_register(vm, &e.sb);
    e.enc(SR_ARG(0));
    Str* out = pyl_str_raw(vm, e.sb.p, e.sb.len);  // 登记期分配：OOM 落地经 sb_cleanup 回收
    pyl_sb_unregister(vm, &e.sb);
    e.sb.free_buf(vm);
    vm.gc.freeze--;
    vm.recover = dz_saved;
    return v_ptrv(out);
  }
  } catch (const PylThrown&) {
    pyl_land_recover(vm, &dz_jb, dz_saved, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0,
                     localpin_n0);
    vm.gc.freeze--;
    e.memo.release();
    throw;
  } catch (...) {
    // 非 PylThrown（std::bad_alloc 等）：同一收口，避免 freeze/recover/缓冲泄漏。
    pyl_land_recover(vm, &dz_jb, dz_saved, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0,
                     localpin_n0);
    vm.gc.freeze--;
    e.memo.release();
    throw;
  }
}

// ---- VM 级全局注册表（键 = <__module__>.<__qualname__>；不支持裸名键） ----
static Dict* ser_registry(VM& vm) {
  Value v;
  if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, "__ser_reg"), &v) &&
      v_is_ptr(v) && v_ptr(v)->tt == T_DICT)
    return (Dict*)v_ptr(v);
  Dict* d = pyl_new_dict(vm);
  dict_set_str(vm, vm.builtins, pyl_str_c(vm, "__ser_reg"), v_ptrv(d));
  return d;
}

Value pyl_ser_register(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "register() takes at least 1 argument");
  // 注册表是普通 Dict（可搬）：跨多次注册调用用 Rooted 挂根（审计-11 H9）
  Rooted<Dict*> reg(vm, ser_registry(vm));
  for (int i = 0; i < nargs; i++) {
    Value c = SR_ARG(i);
    if (!v_is_ptr(c) || v_ptr(c)->tt != T_TYPE)
      pyl_error(vm, EXC_TYPE, "register expects classes");
    Type* t = (Type*)v_ptr(c);
    if (!t->name) pyl_error(vm, EXC_TYPE, "register: anonymous class");
    Str *mod = nullptr, *qn = nullptr;
    if (!type_qual_parts(vm, t, &mod, &qn))
      pyl_error(vm, EXC_TYPE, "register: class has no __module__/__qualname__");
    std::string kbuf;               // 异常 安全：落点析构由 CxxGuard 登记
    CxxGuard<std::string> gk(vm, &kbuf);
    kbuf.append(mod->data, mod->len);
    kbuf.push_back('.');
    kbuf.append(qn->data, qn->len);
    Str* key = pyl_str_new(vm, kbuf.data(), (uint32_t)kbuf.size(), false);
    Value old;
    if (dict_get_str(vm, reg.get(), key, &old)) {
      if (old == c) continue;  // 同一类重复登记 = 幂等
      pyl_error(vm, EXC_VALUE, "duplicate class registration: %.*s", (int)key->len, key->data);
    }
    dict_set_str(vm, reg.get(), key, c);
  }
  return VAL_NONE;
}

Value pyl_ser_registry(VM& vm, uint32_t, int, Dict*) {
  return v_ptrv(ser_registry(vm));  // 只读约定（调用方勿改）
}

Value pyl_ser_loads(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || nargs > 2) pyl_error(vm, EXC_TYPE, "loads() takes 1 or 2 arguments");
  Value sv = SR_ARG(0);
  if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR)
    pyl_error(vm, EXC_TYPE, "loads expects str");
  // classes 语义：显式提供即优先（白名单/覆盖——含显式 {} 空白名单）
  Dict* classes = nullptr;
  if (nargs == 2 && !v_is_none(SR_ARG(1))) {
    if (!v_is_ptr(SR_ARG(1)) || v_ptr(SR_ARG(1))->tt != T_DICT)
      pyl_error(vm, EXC_TYPE, "classes must be dict");
    classes = (Dict*)v_ptr(SR_ARG(1));
  }
  if (!classes) classes = ser_registry(vm);
  Str* s = (Str*)v_ptr(sv);
  SerDec d(vm, s->data, s->len);
  vm.gc.freeze++;
  jmp_buf dz_jb;
  jmp_buf* volatile dz_saved = vm.recover;
  Coroutine* volatile dz_co = vm.co;
  CallInfo* volatile dz_ci = vm.co->ci;
  uint32_t volatile dz_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;
  uint32_t volatile localpin_n0 = vm.local_pin_n;
  vm.recover = &dz_jb;
  try {
  [[maybe_unused]] PinGuard spg(vm, sv);  // L3 守卫化：解码期间保活输入串（异常 残留=一帧过度保活，自愈）
  Value r = d.dec(classes);
  if (d.i != d.n) d.fail("trailing data");
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return r;
  } catch (const PylThrown&) {
    pyl_land_recover(vm, &dz_jb, dz_saved, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0,
                     localpin_n0);
    vm.gc.freeze--;
    std::vector<Value>().swap(d.refs);
    throw;
  } catch (...) {
    pyl_land_recover(vm, &dz_jb, dz_saved, dz_co, dz_ci, dz_top, entry_roots_n, pause_d0,
                     localpin_n0);
    vm.gc.freeze--;
    std::vector<Value>().swap(d.refs);
    throw;
  }
}

}  // namespace pyl
