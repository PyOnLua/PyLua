// serialize.cpp — 对象序列化 native 底座（v0.11 迁自 prelude SERIALIZE_SRC 脚本库）。
// 格式（文本，类 bencode 扩展；无 eval，纯结构化）——协议 v2：s<len:> 长度改
// **字节**口径（脚本版为字符数；非 ASCII str 的长度数字变化，两端同版本自洽，
// threads 消息瞬态无存量档，185 期望经核对不受影响）：
//   N None · T/F bool · i<十进制>e int(任意精度) · f<len>:<repr>e float(repr 往返)
//   s<字节>:<utf8> str · l..e list · u..e tuple · d<k><v>...e dict · S..e set · Z..e frozenset
//   U<字节>:<utf8> u32str（2026-11-24 u32str 轮：正文文法同 str，读回重建为 u32str——往返保型；
//   旧二进制遇 'U' 报 bad tag）
//   B<n>:<hex> bytes · A<n>:<hex> bytearray · Ri<a>ei<b>ei<c>ee range
//   C<类名> <state>e 实例（__getstate__ 产 state；loads 经 classes 注册表：
//   cls() 无参构造 + __setstate__(state) 还原；refs 先压后 setstate——循环引用）
//   r<idx>e 回引（memo 根：list/dict/set/实例；tuple/frozenset/range 不可变不作根）
// 错误消息格式与脚本版一致（"serialize: <msg> at <pos>"，pos 为字节偏移）。
// GC 纪律：编解码递归大量分配 + __getstate__/__setstate__/cls() 回调跑用户脚本
// → 两入口 gc.freeze++ 包裹；任何 pyl_error/回调异常 longjmp 统一落入口本地
// setjmp：freeze-- + （dumps 侧 pyl_sb_cleanup 半成品缓冲）+ 重抛（2026-11-22
// 审计：原散点解冻覆盖不了回调抛错，freeze 卡 >0 即该 VM 永久禁 GC）。

#include "../pyl.h"
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <vector>
#include <string>
#include <unordered_map>

namespace pyl {

namespace {

#define SR_ARG(i) (vm.co->stack[args_base + (i)])

// ---------------- 编码器 ----------------
struct SerEnc {
  VM& vm;
  StrBuf sb;
  std::unordered_map<GCObject*, uint32_t> memo;  // 指针 → memo 序号
  int depth = 0;

  explicit SerEnc(VM& v) : vm(v) { sb.init(); }

  [[noreturn]] void fail_type(const char* t) {
    // 【审计 P1 2026-11-22】freeze/缓冲清理统一交入口 setjmp 落地（pyl_sb_cleanup
    // + freeze--）：此处散点解冻与落地并存会双重递减
    pyl_error(vm, EXC_TYPE, "cannot serialize %s", t);
  }
  void put_i64(int64_t x) {  // 十进制（i..e / R 段 / num 前缀复用）
    char buf[24];
    int n = snprintf(buf, sizeof buf, "%lld", (long long)x);
    sb.put(vm, buf, (uint32_t)n);
  }
  void put_strbody(Str* s) {  // <len>:<bytes>（v2 字节口径——str/float/bytes 共形）
    char buf[16];
    int n = snprintf(buf, sizeof buf, "%u", s->len);
    sb.put(vm, buf, (uint32_t)n);
    sb.putc1(vm, ':');
    sb.put(vm, s->data, s->len);
  }
  void put_hex(const uint8_t* p, uint32_t n) {
    const char* H = PYL_HEX_LC;
    char buf[16];
    int bn = snprintf(buf, sizeof buf, "%u", n);
    sb.put(vm, buf, (uint32_t)bn);
    sb.putc1(vm, ':');
    for (uint32_t i = 0; i < n; i++) {
      sb.putc1(vm, H[p[i] >> 4]);
      sb.putc1(vm, H[p[i] & 15]);
    }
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
      // freeze 下分配的堆指针全程有效——不 pin（pin+读回模式在 O2 下有 UB 表现，
      // 曾致 int/bigint 路径段错误；debug 不现）
      sb.putc1(vm, 'f');
      Str* r = dbl_repr(vm, v_dbl(v));
      put_strbody(r);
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
      // PinGuard（2026-11-24 csv 轮审计）：转码产物 fresh 无根——op 只钉 v 不钉产物，
      // sb.put 扩容窗（同 T_U32STR 分支 up 先例）
      sb.put(vm, s->data, s->len);
      sb.putc1(vm, 'e');
      depth--;
      return;
    }
    if (!v_is_ptr(v)) { depth--; fail_type(pyl_type_name(vm, v)); }
    GCObject* o = v_ptr(v);
    // L3 守卫化（余量迁移轮③）：逐层析构保 O(depth) 槽位——勿改入口水位式：
    // 宽结构（长列表逐元素 pin）会把槽位放大到 O(值数)，可撞 PYL_MAX_STACK
    [[maybe_unused]] PinGuard op(vm, v);  // 递归编子元素期间保活（回调/分配可触发 GC）
    auto memoed = [&]() {
      auto it = memo.find(o);
      if (it != memo.end()) { emit_memo_get(it->second); return true; }
      return false;
    };
    auto memo_put = [&]() { memo[o] = (uint32_t)memo.size(); };
    switch (o->tt) {
      case T_STR:
        sb.putc1(vm, 's');
        put_strbody((Str*)o);
        break;
      case T_DECIMAL: {  // v0.15：'D' + sci 字符串（len:body——精确往返；NaN/Inf 同串）
        sb.putc1(vm, 'D');
        Str* ds = dec_to_str(vm, (Decimal*)o);  // 当前 ctx capitals——读回重建同值
        put_strbody(ds);
        break;
      }
      case T_U32STR: {  // 2026-11-24 u32str 轮：'U' + UTF-8 正文（文法同 's'——往返保型）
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
      case T_ARRAY: {  // 2026-11-28 批次3b：'y' + 型码字符 + hex 数据面
        Array* a = (Array*)o;
        sb.putc1(vm, 'y');
        sb.putc1(vm, arr_typecode_char(a));
        put_hex(a->data, (uint32_t)((size_t)a->size * arr_itemsize(a)));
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
        for (uint32_t i = 0; i < l->size; i++) enc(l->items[i]);  // nokeep: 入口已 gc.freeze，窗内不发生回收
        sb.putc1(vm, 'e');
        break;
      }
      case T_TUPLE: {  // 不作 memo 根（不可变）
        Tuple* t = (Tuple*)o;
        sb.putc1(vm, 'u');
        for (uint32_t i = 0; i < t->len; i++) enc(t->items[i]);  // nokeep: 同上
        sb.putc1(vm, 'e');
        break;
      }
      case T_DICT: {
        if (memoed()) break;
        memo_put();
        Dict* d = (Dict*)o;
        sb.putc1(vm, 'd');
        for (uint32_t i = 0; i < d->esize; i++) {  // nokeep: 入口已 gc.freeze，窗内不发生回收
          if (d->entries[i].k == VAL_UNDEF) continue;
          // 键、值按位拷出（2026-11-25，审核报告"致命 10"）：enc(键) 会跑用户 __getstate__，
          // 其间字典可能被改写、重排——原先之后还按旧下标取 entries[i].v，编出别的条目的值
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
        for (uint32_t i = 0; i < s->items->esize; i++) {  // nokeep: 入口已 gc.freeze，窗内不发生回收
          if (s->items->entries[i].k == VAL_UNDEF) continue;
          enc(s->items->entries[i].k);
        }
        sb.putc1(vm, 'e');
        break;
      }
      case T_INSTANCE: {
        Instance* in = (Instance*)o;
        Value g = type_find_attr(vm, in->type, pyl_str_c(vm, "__getstate__"));
        if (g == VAL_UNDEF) { depth--; fail_type("instance"); }
        // state 先求值，后注册 memo，再输出标记（脚本版同序：state 内含 self 可回引）
        Value self = v;  // op 槽持 v（守卫化后免读回）
        Value state = pyl_call(vm, g, &self, 1);  // 未绑定：显式传 self
        [[maybe_unused]] PinGuard spg(vm, v_is_ptr(state) ? state : VAL_NONE);  // state 递归编期间保活
        if (memoed()) break;
        memo_put();
        sb.putc1(vm, 'C');
        sb.put(vm, in->type->name->data, in->type->name->len);
        sb.putc1(vm, ' ');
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

// ---------------- 解码器（前缀文法递归下降）----------------
struct SerDec {
  VM& vm;
  const char* s;
  uint32_t n, i = 0;
  std::vector<Value> refs;

  SerDec(VM& v, const char* ss, uint32_t nn) : vm(v), s(ss), n(nn) {}

  [[noreturn]] void fail(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char msg[160];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    // 【审计 P1 2026-11-22】freeze-- 统一交入口 setjmp 落地（散点解冻并存会双重递减）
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
  // i 标记体：[+-]?数字+ 'e' —— i64 域内直取，超界升 bigint（脚本版 int() 同梯升）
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
  uint32_t hex_val(uint8_t c) {
    int v = pyl_hexval(c);
    if (v < 0) fail("bad hex");
    return (uint32_t)v;
  }
  Bytes* dec_hex(uint32_t nbytes) {
    if (nbytes > 0x7FFFFFFFu) fail("length overflows input");  // A10：防 nbytes*2 回绕
    if (nbytes * 2 > n - i) fail("length overflows input");
    // 先校验全部十六进制位、再直接建结果对象（2026-11-26，审核报告高危 38）：原先先分配 nbytes 的
    // 临时缓冲再逐位转换，坏数字抛错走 longjmp、跳过释放——每次泄漏 nbytes 字节（实测 100 次 2MB
    // 的坏输入，私有内存 2MB → 212MB）。现在没有临时块可漏；对象分配失败时也还没有任何资源
    for (uint32_t k = 0; k < nbytes * 2; k++) (void)hex_val((uint8_t)s[i + k]);
    Bytes* b = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + nbytes);
    b->len = nbytes;
    b->hash = 0;  // 先清字段（gc_alloc 不清零）
    for (uint32_t k = 0; k < nbytes; k++)
      b->data[k] = (char)(hex_val((uint8_t)s[i + 2 * k]) * 16 + hex_val((uint8_t)s[i + 2 * k + 1]));
    i += nbytes * 2;
    b->hash = str_hash(b->data, nbytes);
    return b;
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
        char* endp = nullptr;
        double d = strtod(s + at, &endp);
        if (endp != s + at + ln) fail("bad float");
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
      case 'U': {  // 2026-11-24 u32str 轮：u32str（正文 UTF-8，文法同 's'）
        i++;
        auto [ln, at] = len_colon();
        Str* us = pyl_str_new(vm, s + at, ln, false);
        r = v_ptrv(pyl_u32str_from_str(vm, us));
        i = at + ln;
        break;
      }
      case 'D': {  // v0.15：Decimal（sci 串精确重建；构造器走 str 形态）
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
      case 'y': {  // 2026-11-28 批次3b：array（型码 + hex 数据面）
        i++;
        char tc = s[i++];
        auto [ln, at] = len_colon();
        (void)at;
        Value hb = v_ptrv(dec_hex(ln));
        Array* a = pyl_new_array(vm, tc);
        uint8_t isz = arr_itemsize(a);
        if (ln % isz != 0) fail("bad array bytes");
        if (ln) {
          a->data = (uint8_t*)pyl_realloc_checked(vm, nullptr, 0, ln);  // 紧邻一次分配：无 GC 点
          a->cap = a->size = ln / isz;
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
        [[maybe_unused]] PinGuard p(vm, v_ptrv(l));  // L3 守卫化：子元素递归期间保活（槽位恒指 l
        refs.push_back(v_ptrv(l));  // 无再入改写——原防御性回写删除）
        while (peek() != 'e') {  // nokeep: 入口已 gc.freeze，窗内不发生回收
          Value x = dec(classes);
          list_push(vm, l, x);
        }
        i++;
        r = v_ptrv(l);
        break;
      }
      case 'u': {  // tuple：不作 refs 根
        i++;
        std::vector<Value> items;
        // nokeep: 入口已 gc.freeze，窗内不发生回收；tuple 元素只在这个 GC 看不见的 vector 里，
        // 放掉表项反而危险
        while (peek() != 'e') items.push_back(dec(classes));
        i++;
        r = v_ptrv(pyl_new_tuple(vm, items.data(), (uint32_t)items.size()));
        break;
      }
      case 'd': {
        i++;
        Dict* d = pyl_new_dict(vm);
        [[maybe_unused]] PinGuard p(vm, v_ptrv(d));  // L3 守卫化：同 'l'
        refs.push_back(v_ptrv(d));
        while (peek() != 'e') {  // nokeep: 入口已 gc.freeze，窗内不发生回收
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
        while (peek() != 'e') {  // nokeep: 入口已 gc.freeze，窗内不发生回收
          Value x = dec(classes);
          dict_set(vm, st->items, x, VAL_NONE);
        }
        i++;
        r = v_ptrv(st);
        break;
      }
      case 'C': {
        i++;
        uint32_t j = i;
        while (j < n && s[j] != ' ') j++;
        if (j >= n) fail("bad class tag");
        Str* cname = pyl_str_new(vm, s + i, j - i, false);
        i = j + 1;
        Value cls;
        if (!classes || !dict_get_str(vm, classes, cname, &cls) ||
            !v_is_ptr(cls) || v_ptr(cls)->tt != T_TYPE)
          fail("unknown class %.*s", (int)cname->len, cname->data);
        PinGuard cp(vm, cls);  // L3 守卫化：cls()/setstate 期间保活；rebind 转持 obj
        Value obj = pyl_call(vm, cls, nullptr, 0);
        cp.rebind(obj);
        refs.push_back(obj);            // 先入 refs 后 setstate（循环引用）
        Value state = dec(classes);
        if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE) fail("ctor not a class");
        Instance* in = (Instance*)v_ptr(obj);
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__setstate__"));
        if (f == VAL_UNDEF) fail("missing __setstate__");
        Value sargs[2] = {obj, state};
        pyl_call(vm, f, sargs, 2);      // 未绑定：显式传 self
        take('e');
        r = obj;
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

// ---------------- 模块入口（导出给 stdlib.cpp 挂接——new_module/mod_fn 为其内部
// static；匿名 namespace 内的 SerEnc/SerDec 对本 TU 可见）----------------
}  // namespace

Value pyl_ser_dumps(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "dumps() takes exactly one argument");
  vm.gc.freeze++;
  // 【审计 P1 2026-11-22】__getstate__ 可抛用户异常：longjmp 曾跳过 freeze-- →
  // 该 VM 永久禁 GC（无界堆增长，release 尾声 teardown 段错误味）。本地 setjmp
  // 落地统一解冻+重抛；半成品 sb 经登记链由 pyl_sb_cleanup 释放（不读本帧局部
  // ——setjmp 后变更局部读值纪律）；enc/fail_type/深度检的散点解冻已并入落地
  SerEnc e(vm);
  jmp_buf dz_jb;
  jmp_buf* volatile dz_saved = vm.recover;
  Coroutine* volatile dz_co = vm.co;
  CallInfo* volatile dz_ci = vm.co->ci;
  uint32_t volatile dz_top = vm.co->stack_top;
  uint32_t volatile dz_hc = vm.host_calls;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(dz_jb)) {
    pyl_land_recover(vm, &dz_jb, dz_saved, dz_co, dz_ci, dz_top, dz_hc, pause_d0);
    vm.gc.freeze--;
    std::unordered_map<GCObject*, uint32_t>().swap(e.memo);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dz_jb;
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
}

// ---- VM 级全局注册表（v0.11：loads 缺省类名→类映射；挂 builtins __ser_reg）----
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
  Dict* reg = ser_registry(vm);
  for (int i = 0; i < nargs; i++) {
    Value c = SR_ARG(i);
    if (!v_is_ptr(c) || v_ptr(c)->tt != T_TYPE)
      pyl_error(vm, EXC_TYPE, "register expects classes");
    Type* t = (Type*)v_ptr(c);
    if (!t->name) pyl_error(vm, EXC_TYPE, "register: anonymous class");
    dict_set_str(vm, reg, t->name, c);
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
  // classes 语义：显式提供即优先（白名单/覆盖——含显式 {} 空白名单）；
  // 缺省（nargs==1 或 None）查 VM 级全局注册表（serialize.register 维护）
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
  // 【审计 P1 2026-11-22 / High-16】cls()/__setstate__ 回调可抛：统一走 pyl_land_recover
  // 恢复 recover/co/ci/stack_top/host_calls/pause_n/StrBuf，并解冻 + 释放 d.refs 堆缓冲
  jmp_buf dz_jb;
  jmp_buf* volatile dz_saved = vm.recover;
  Coroutine* volatile dz_co = vm.co;
  CallInfo* volatile dz_ci = vm.co->ci;
  uint32_t volatile dz_top = vm.co->stack_top;
  uint32_t volatile dz_hc = vm.host_calls;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(dz_jb)) {
    pyl_land_recover(vm, &dz_jb, dz_saved, dz_co, dz_ci, dz_top, dz_hc, pause_d0);
    vm.gc.freeze--;
    std::vector<Value>().swap(d.refs);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dz_jb;
  [[maybe_unused]] PinGuard spg(vm, sv);  // L3 守卫化：解码期间保活输入串（longjmp 残留=一帧过度保活，自愈）
  Value r = d.dec(classes);
  if (d.i != d.n) d.fail("trailing data");
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return r;
}

}  // namespace pyl
