// pickle.cpp — pickle 协议 2 自洽往返（v0.11 ①档：pylua↔pylua）。
// 用户裁定分档：① 自洽往返（本文件）/ ② CPython 互操作 / ③ 自定义类实例。
// ① 的承诺：dumps→loads 恒等往返（含共享引用 is 保持与循环引用）；输出为协议 2
// 兼容流（CPython 理论上可读，非冻结承诺——memo 时机/APPEND 批处理与 CPython 实现
// 可有差异）；loads 能解 CPython 协议 2 主流数据流（含 GLOBAL+REDUCE 的 set 与
// _codecs.encode 字节舞步）。bytes 用协议 3 的 BINBYTES 操作码（自洽扩展，协议 2
// 原生无 bytes 码；CPython 舞步仅解码侧支持）。
// 取值：None/bool/int(含 bigint)/float/str/bytes/tuple/list/dict/set；
// 不收：bytearray/实例/函数/生成器（TypeError）。
// 接线：__pyl_pickle_dumps/__pyl_pickle_loads 挂 builtins（__sub_spawn 同口径），
// prelude PICKLE_SRC 薄壳提供 pickle.dumps/loads 与异常类。
// GC 纪律：dumps 途中仅一次瞬态 GC 分配（bigint 取十进制串）后无分配 → 无需防护；
// loads 解码中大量分配 → gc.freeze++ 包裹，错误路径经 fail() 统一先解冻再抛
//（pyl_error 为非返回 unwind，不得依赖析构）。

#include "../pyl.h"
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <vector>
#include <string>
#include <unordered_map>

namespace pyl {

namespace {

#define ARG(i) (vm.co->stack[args_base + (i)])

enum : uint8_t {
  OP_MARK = 0x28, OP_STOP = 0x2e, OP_POP = 0x30, OP_POP_MARK = 0x31,
  OP_NONE = 0x4e, OP_NEWTRUE = 0x88, OP_NEWFALSE = 0x89,
  OP_BININT = 0x4a, OP_BININT1 = 0x4b, OP_BININT2 = 0x4d,
  OP_LONG1 = 0x8a, OP_LONG4 = 0x8b, OP_BINFLOAT = 0x47,
  OP_BINUNICODE = 0x58, OP_SHORT_BINUNICODE = 0x8c,
  OP_SHORT_BINBYTES = 0x43, OP_BINBYTES = 0x42,
  OP_EMPTY_TUPLE = 0x29, OP_TUPLE1 = 0x85, OP_TUPLE2 = 0x86, OP_TUPLE3 = 0x87,
  OP_TUPLE = 0x74,
  OP_EMPTY_LIST = 0x5d, OP_APPEND = 0x61, OP_APPENDS = 0x65,
  OP_EMPTY_DICT = 0x7d, OP_SETITEM = 0x73, OP_SETITEMS = 0x75,
  OP_BINPUT = 0x71, OP_BINGET = 0x68, OP_LONG_BINPUT = 0x72, OP_LONG_BINGET = 0x6a,
  OP_GLOBAL = 0x63, OP_REDUCE = 0x52,
  OP_PROTO = 0x80,
};

[[noreturn]] static void perr(VM& vm, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char buf[256];
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  pyl_error(vm, EXC_PICKLE, "%s", buf);
}

// ---- int64 → 最小有符号补码 LE 字节（≡ CPython int.to_bytes(n,'little',signed=True)）----
static std::vector<uint8_t> i64_sig_le(int64_t x) {
  uint64_t m = x < 0 ? (uint64_t)(-(x + 1)) + 1 : (uint64_t)x;  // |x|（避 INT64_MIN 取负 UB）
  std::vector<uint8_t> mag;
  while (m) { mag.push_back((uint8_t)(m & 0xFF)); m >>= 8; }
  uint32_t n = mag.size() ? mag.size() : 1;
  auto fits = [&](uint32_t nb) {
    // 有符号 nb 字节域：[-2^(8nb-1), 2^(8nb-1))；m 已是最小幅值字节串
    if (nb < mag.size()) return false;
    uint8_t top = nb == mag.size() && mag.size() ? mag[mag.size() - 1] : 0;
    if (x < 0) return top < 0x80 || (top == 0x80 && mag.size() < nb);
    return top < 0x80;
  };
  while (!fits(n)) n++;
  std::vector<uint8_t> out(n, 0);
  memcpy(out.data(), mag.data(), mag.size());
  if (x < 0) {  // 取补：取反 + 1
    for (auto& b : out) b = (uint8_t)~b;
    for (auto& b : out) {
      b = (uint8_t)(b + 1);
      if (b) break;  // 无进位即止
    }
  }
  return out;
}

// 十进制数字串（无符号）÷ 256：商回写 digits，返回余数（bigint 幅值 → LE 字节）
static uint8_t dec_div256(std::string& digits) {
  uint32_t rem = 0;
  std::string q;
  q.reserve(digits.size());
  for (char c : digits) {
    uint32_t cur = rem * 10 + (uint32_t)(c - '0');
    q.push_back((char)('0' + cur / 256));
    rem = cur % 256;
  }
  size_t nz = q.find_first_not_of('0');
  digits = nz == std::string::npos ? "" : q.substr(nz);
  return (uint8_t)rem;
}

// ---- 编码器 ----
struct Pickler {
  VM& vm;
  StrBuf sb;
  std::unordered_map<GCObject*, uint32_t> memo;
  uint32_t memo_n = 0;
  int depth = 0;

  explicit Pickler(VM& v) : vm(v) { sb.init(); }

  void u32le(uint32_t x) {
    sb.putc1(vm, (char)(x & 0xFF));
    sb.putc1(vm, (char)((x >> 8) & 0xFF));
    sb.putc1(vm, (char)((x >> 16) & 0xFF));
    sb.putc1(vm, (char)((x >> 24) & 0xFF));
  }
  void emit_memo_put() {
    if (memo_n < 0xFF) { sb.putc1(vm, (char)OP_BINPUT); sb.putc1(vm, (char)memo_n); }
    else { sb.putc1(vm, (char)OP_LONG_BINPUT); u32le(memo_n); }
    memo_n++;
  }
  void emit_memo_get(uint32_t id) {
    if (id < 0xFF) { sb.putc1(vm, (char)OP_BINGET); sb.putc1(vm, (char)id); }
    else { sb.putc1(vm, (char)OP_LONG_BINGET); u32le(id); }
  }
  void memo_put(GCObject* o) { memo[o] = memo_n; emit_memo_put(); }

  void save(Value v) {
    if (++depth > 900) { sb.free_buf(vm); perr(vm, "maximum recursion depth exceeded while pickling"); }
    if (v_is_ptr(v)) {
      auto it = memo.find(v_ptr(v));
      if (it != memo.end()) { emit_memo_get(it->second); depth--; return; }
    }
    if (v_is_none(v)) sb.putc1(vm, (char)OP_NONE);
    else if (v == VAL_TRUE) sb.putc1(vm, (char)OP_NEWTRUE);
    else if (v == VAL_FALSE) sb.putc1(vm, (char)OP_NEWFALSE);
    else if (v_is_int(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64)) {
      int64_t x;
      v_as_int64(vm, v, &x);
      save_i64(x);
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_BIGINT) {
      save_bigint(v);
    } else if (v_is_double(v)) {
      uint64_t bits;
      double d = v_dbl(v);
      memcpy(&bits, &d, 8);
      sb.putc1(vm, (char)OP_BINFLOAT);
      for (int i = 7; i >= 0; i--) sb.putc1(vm, (char)((bits >> (8 * i)) & 0xFF));
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
      Str* s = (Str*)v_ptr(v);
      sb.putc1(vm, (char)OP_BINUNICODE);
      u32le(s->len);
      sb.put(vm, s->data, s->len);
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_BYTES) {
      Bytes* b = (Bytes*)v_ptr(v);
      if (b->len < 256) {
        sb.putc1(vm, (char)OP_SHORT_BINBYTES);
        sb.putc1(vm, (char)b->len);
      } else {
        sb.putc1(vm, (char)OP_BINBYTES);
        u32le(b->len);
      }
      sb.put(vm, b->data, b->len);
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE) {
      Tuple* t = (Tuple*)v_ptr(v);
      if (t->len == 0) sb.putc1(vm, (char)OP_EMPTY_TUPLE);
      else if (t->len <= 3) {
        for (uint32_t i = 0; i < t->len; i++) save(t->items[i]);
        sb.putc1(vm, (char)(OP_TUPLE1 + (t->len - 1)));  // 0x85/86/87
        memo_put(v_ptr(v));  // 元组：构造后 memo（元素先行）
      } else {
        sb.putc1(vm, (char)OP_MARK);
        for (uint32_t i = 0; i < t->len; i++) save(t->items[i]);
        sb.putc1(vm, (char)OP_TUPLE);
        memo_put(v_ptr(v));
      }
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
      List* l = (List*)v_ptr(v);
      sb.putc1(vm, (char)OP_EMPTY_LIST);
      memo_put(v_ptr(v));  // 容器：子元素前 memo（循环引用在此闭合）
      sb.putc1(vm, (char)OP_MARK);
      for (uint32_t i = 0; i < l->size; i++) save(l->items[i]);
      sb.putc1(vm, (char)OP_APPENDS);
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_DICT) {
      Dict* d = (Dict*)v_ptr(v);
      sb.putc1(vm, (char)OP_EMPTY_DICT);
      memo_put(v_ptr(v));
      sb.putc1(vm, (char)OP_MARK);
      for (uint32_t i = 0; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        save(d->entries[i].k);
        save(d->entries[i].v);
      }
      sb.putc1(vm, (char)OP_SETITEMS);
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_SET) {
      // CPython 协议 2 同形：GLOBAL __builtin__.set + ([items]) + REDUCE（= set(list)）
      Set* s = (Set*)v_ptr(v);
      sb.put(vm, "c__builtin__\nset\n", 17);
      emit_memo_put();                       // q0：callable 的 memo（CPython 同位）
      sb.putc1(vm, (char)OP_EMPTY_LIST);
      emit_memo_put();                       // q1：参数 list
      sb.putc1(vm, (char)OP_MARK);
      for (uint32_t i = 0; i < s->items->esize; i++) {
        if (s->items->entries[i].k == VAL_UNDEF) continue;
        save(s->items->entries[i].k);
      }
      sb.putc1(vm, (char)OP_APPENDS);
      sb.putc1(vm, (char)OP_TUPLE1);         // ([items],)
      emit_memo_put();                       // q2：args 元组
      sb.putc1(vm, (char)OP_REDUCE);
      memo_put(v_ptr(v));                    // q3：set 本体（集合不可自引用，无循环）
    } else {
      sb.free_buf(vm);
      pyl_error(vm, EXC_TYPE, "cannot pickle '%s' object", pyl_type_name(vm, v));
    }
    depth--;
  }

  void save_i64(int64_t x) {
    if (x >= 0 && x < 256) { sb.putc1(vm, (char)OP_BININT1); sb.putc1(vm, (char)x); }
    else if (x >= 0 && x < 65536) {
      sb.putc1(vm, (char)OP_BININT2);
      sb.putc1(vm, (char)(x & 0xFF));
      sb.putc1(vm, (char)((x >> 8) & 0xFF));
    } else if (x >= INT32_MIN && x <= INT32_MAX) {
      sb.putc1(vm, (char)OP_BININT);
      u32le((uint32_t)(int32_t)x);
    } else {
      std::vector<uint8_t> b = i64_sig_le(x);
      emit_long(b);
    }
  }
  void save_bigint(Value v) {
    Str* s = pyl_strvalue(vm, v);  // 十进制（含 '-'）
    bool neg = s->len && s->data[0] == '-';
    std::string digits(s->data + (neg ? 1 : 0), s->len - (neg ? 1 : 0));
    std::vector<uint8_t> mag;  // 幅值 LE
    while (!digits.empty()) mag.push_back(dec_div256(digits));
    if (mag.empty()) mag.push_back(0);
    // 最小有符号位数（同 i64_sig_le 的 fits 规则）
    uint32_t n = mag.size();
    auto fits = [&](uint32_t nb) {
      if (nb < mag.size()) return false;
      uint8_t top = nb == mag.size() ? mag[mag.size() - 1] : 0;
      if (neg) return top < 0x80 || (top == 0x80 && mag.size() < nb);
      return top < 0x80;
    };
    while (!fits(n)) n++;
    std::vector<uint8_t> out(n, 0);
    memcpy(out.data(), mag.data(), mag.size());
    if (neg) {
      for (auto& b : out) b = (uint8_t)~b;
      for (auto& b : out) { b = (uint8_t)(b + 1); if (b) break; }
    }
    emit_long(out);
  }
  void emit_long(const std::vector<uint8_t>& b) {
    if (b.size() < 256) { sb.putc1(vm, (char)OP_LONG1); sb.putc1(vm, (char)b.size()); }
    else { sb.putc1(vm, (char)OP_LONG4); u32le((uint32_t)b.size()); }
    sb.put(vm, (const char*)b.data(), b.size());
  }
};

// ---- 解码器（栈机）----
struct Unpickler {
  VM& vm;
  const uint8_t* p;
  uint32_t n, i = 0;
  std::vector<Value> st;
  std::vector<uint32_t> marks;
  std::vector<Value> memo;
  Native *mk_set = nullptr, *mk_enc = nullptr;  // GLOBAL 标记（指针身份分派）

  Unpickler(VM& v, const uint8_t* pp, uint32_t nn) : vm(v), p(pp), n(nn) {}

  [[noreturn]] void fail(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[256];
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    vm.gc.freeze--;  // pyl_error 非返回 unwind——先解冻（同 codec free_buf 纪律）
    pyl_error(vm, EXC_PICKLE, "%s", buf);
  }
  uint8_t rd8() { if (i >= n) fail("EOF while unpickling"); return p[i++]; }
  uint32_t rd32() {
    if (n - i < 4) fail("EOF while unpickling");
    uint32_t x = (uint32_t)p[i] | ((uint32_t)p[i + 1] << 8) | ((uint32_t)p[i + 2] << 16) | ((uint32_t)p[i + 3] << 24);
    i += 4;
    return x;
  }
  const uint8_t* rdn(uint32_t len) {
    if (n - i < len) fail("EOF while unpickling");
    const uint8_t* q = p + i;
    i += len;
    return q;
  }
  uint32_t pop_mark() {  // 弹至最近 MARK，返回区间起点
    if (marks.empty()) fail("MARK expected");
    uint32_t m = marks.back();
    marks.pop_back();
    return m;
  }
  Native* marker(const char* name) {
    Native* nm = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    nm->name = pyl_str_c(vm, name);
    nm->fn = nullptr;
    nm->user = nullptr;
    return nm;
  }
  Value le_to_int(const uint8_t* b, uint32_t len) {
    if (len == 0) return pyl_int(vm, 0);
    if (len <= 8) {
      uint64_t u = 0;
      for (uint32_t k = 0; k < len; k++) u |= (uint64_t)b[k] << (8 * k);
      if (b[len - 1] & 0x80) u |= ~(uint64_t)0 << (8 * len);  // 符号扩展
      return pyl_int(vm, (int64_t)u);
    }
    // bigint：补码 → 幅值（取反+1）→ hex 大端串 → bi_from_base
    bool neg = b[len - 1] & 0x80;
    std::vector<uint8_t> mag(b, b + len);
    if (neg) {
      for (auto& x : mag) x = (uint8_t)~x;
      for (auto& x : mag) { x = (uint8_t)(x + 1); if (x) break; }
    }
    std::string hex;
    hex.reserve(mag.size() * 2);
    for (uint32_t k = mag.size(); k-- > 0;) {
      static const char* H = "0123456789ABCDEF";
      hex.push_back(H[mag[k] >> 4]);
      hex.push_back(H[mag[k] & 15]);
    }
    BigInt* bi = bi_from_base(vm, 16, hex.data(), (uint32_t)hex.size());
    if (neg && bi->len) bi->neg = 1;
    return bi_canonical(vm, bi);
  }

  Value run() {
    if (rd8() != OP_PROTO) fail("not a pickle stream (missing PROTO)");
    uint8_t proto = rd8();
    if (proto != 2) fail("unsupported pickle protocol: %u", proto);
    Value r = VAL_NONE;
    while (true) {
      uint8_t op = rd8();
      switch (op) {
        case OP_STOP:
          if (st.empty()) fail("stack empty at STOP");
          r = st.back();
          goto done;
        case OP_MARK: marks.push_back((uint32_t)st.size()); break;
        case OP_POP: if (st.empty()) fail("POP on empty stack"); st.pop_back(); break;
        case OP_POP_MARK: { uint32_t m = pop_mark(); st.resize(m); break; }
        case OP_NONE: st.push_back(VAL_NONE); break;
        case OP_NEWTRUE: st.push_back(VAL_TRUE); break;
        case OP_NEWFALSE: st.push_back(VAL_FALSE); break;
        case OP_BININT: { uint32_t u = rd32(); st.push_back(pyl_int(vm, (int64_t)(int32_t)u)); break; }
        case OP_BININT1: st.push_back(pyl_int(vm, rd8())); break;
        case OP_BININT2: { uint32_t a = rd8(), b2 = rd8(); st.push_back(pyl_int(vm, a | (b2 << 8))); break; }
        case OP_LONG1: { uint32_t l = rd8(); st.push_back(le_to_int(rdn(l), l)); break; }
        case OP_LONG4: { uint32_t l = rd32(); st.push_back(le_to_int(rdn(l), l)); break; }
        case OP_BINFLOAT: {
          uint64_t bits = 0;
          const uint8_t* q = rdn(8);
          for (int k = 0; k < 8; k++) bits = (bits << 8) | q[k];
          double d;
          memcpy(&d, &bits, 8);
          st.push_back(v_dblv(d));
          break;
        }
        case OP_BINUNICODE: { uint32_t l = rd32(); st.push_back(v_ptrv(pyl_str_new(vm, (const char*)rdn(l), l, false))); break; }
        case OP_SHORT_BINUNICODE: { uint32_t l = rd8(); st.push_back(v_ptrv(pyl_str_new(vm, (const char*)rdn(l), l, false))); break; }
        case OP_SHORT_BINBYTES: { uint32_t l = rd8(); st.push_back(v_ptrv(pyl_new_bytes(vm, rdn(l), l))); break; }
        case OP_BINBYTES: { uint32_t l = rd32(); st.push_back(v_ptrv(pyl_new_bytes(vm, rdn(l), l))); break; }
        case OP_EMPTY_TUPLE: st.push_back(v_ptrv(pyl_new_tuple(vm, nullptr, 0))); break;
        case OP_TUPLE1: case OP_TUPLE2: case OP_TUPLE3: {
          uint32_t cnt = op - OP_TUPLE1 + 1;
          if (st.size() < cnt) fail("TUPLE underflow");
          st.push_back(v_ptrv(pyl_new_tuple(vm, st.data() + st.size() - cnt, cnt)));
          st.erase(st.end() - cnt - 1, st.end() - 1);  // 弹出元素，保留结果
          break;
        }
        case OP_TUPLE: {
          uint32_t m = pop_mark();
          uint32_t cnt = (uint32_t)st.size() - m;
          st.push_back(v_ptrv(pyl_new_tuple(vm, st.data() + m, cnt)));
          st.erase(st.begin() + m, st.end() - 1);
          break;
        }
        case OP_EMPTY_LIST: st.push_back(v_ptrv(pyl_new_list(vm))); break;
        case OP_APPEND: {
          if (st.size() < 2) fail("APPEND underflow");
          Value item = st.back();
          st.pop_back();
          if (!v_is_ptr(st.back()) || v_ptr(st.back())->tt != T_LIST) fail("APPEND target not list");
          list_push(vm, (List*)v_ptr(st.back()), item);
          break;
        }
        case OP_APPENDS: {
          uint32_t m = pop_mark();
          if (m == 0 || !v_is_ptr(st[m - 1]) || v_ptr(st[m - 1])->tt != T_LIST)
            fail("APPENDS target not list");
          List* l = (List*)v_ptr(st[m - 1]);
          for (uint32_t k = m; k < st.size(); k++) list_push(vm, l, st[k]);
          st.resize(m);
          break;
        }
        case OP_EMPTY_DICT: st.push_back(v_ptrv(pyl_new_dict(vm))); break;
        case OP_SETITEM: {
          if (st.size() < 3) fail("SETITEM underflow");
          Value v = st.back(); st.pop_back();
          Value k = st.back(); st.pop_back();
          if (!v_is_ptr(st.back()) || v_ptr(st.back())->tt != T_DICT) fail("SETITEM target not dict");
          dict_set(vm, (Dict*)v_ptr(st.back()), k, v);
          break;
        }
        case OP_SETITEMS: {
          uint32_t m = pop_mark();
          if (m == 0 || !v_is_ptr(st[m - 1]) || v_ptr(st[m - 1])->tt != T_DICT)
            fail("SETITEMS target not dict");
          Dict* d = (Dict*)v_ptr(st[m - 1]);
          if ((st.size() - m) % 2) fail("odd number of items for SETITEMS");
          for (uint32_t k = m; k < st.size(); k += 2) dict_set(vm, d, st[k], st[k + 1]);
          st.resize(m);
          break;
        }
        case OP_BINPUT: { uint32_t id = rd8(); if (id >= memo.size()) memo.resize(id + 1, VAL_UNDEF); if (st.empty()) fail("BINPUT on empty stack"); memo[id] = st.back(); break; }
        case OP_LONG_BINPUT: { uint32_t id = rd32(); if (id >= memo.size()) memo.resize(id + 1, VAL_UNDEF); if (st.empty()) fail("BINPUT on empty stack"); memo[id] = st.back(); break; }
        case OP_BINGET: { uint32_t id = rd8(); if (id >= memo.size() || memo[id] == VAL_UNDEF) fail("invalid memo index %u", id); st.push_back(memo[id]); break; }
        case OP_LONG_BINGET: { uint32_t id = rd32(); if (id >= memo.size() || memo[id] == VAL_UNDEF) fail("invalid memo index %u", id); st.push_back(memo[id]); break; }
        case OP_GLOBAL: {
          std::string mod, name;
          for (int k = 0; k < 2; k++) {
            std::string* dst = k == 0 ? &mod : &name;
            while (true) {
              if (i >= n) fail("EOF in GLOBAL");
              char c = (char)p[i++];
              if (c == '\n') break;
              dst->push_back(c);
            }
          }
          if ((mod == "__builtin__" || mod == "builtins") && name == "set") {
            if (!mk_set) mk_set = marker("__pickle_set_ctor");
            st.push_back(v_ptrv(mk_set));
          } else if ((mod == "_codecs" || mod == "codecs") && name == "encode") {
            if (!mk_enc) mk_enc = marker("__pickle_codecs_encode");
            st.push_back(v_ptrv(mk_enc));
          } else {
            fail("GLOBAL '%s.%s' not supported", mod.c_str(), name.c_str());
          }
          break;
        }
        case OP_REDUCE: {
          if (st.size() < 2) fail("REDUCE underflow");
          Value args = st.back(); st.pop_back();
          Value fn = st.back(); st.pop_back();
          if (!v_is_ptr(fn) || v_ptr(fn)->tt != T_NATIVE ||
              !v_is_ptr(args) || v_ptr(args)->tt != T_TUPLE)
            fail("REDUCE expects (callable, args)");
          Native* nf = (Native*)v_ptr(fn);
          Tuple* t = (Tuple*)v_ptr(args);
          if (nf == mk_set) {
            // set(iterable)：CPython 协议 2 的 REDUCE args 恒为 ([items],)——迭代 args[0]
            if (t->len != 1 || !v_is_ptr(t->items[0]) ||
                (v_ptr(t->items[0])->tt != T_LIST && v_ptr(t->items[0])->tt != T_TUPLE))
              fail("bad set constructor args");
            Set* s = pyl_new_set(vm, false);
            if (v_ptr(t->items[0])->tt == T_LIST) {
              List* l = (List*)v_ptr(t->items[0]);
              for (uint32_t k = 0; k < l->size; k++) dict_set(vm, s->items, l->items[k], VAL_NONE);
            } else {
              Tuple* tt = (Tuple*)v_ptr(t->items[0]);
              for (uint32_t k = 0; k < tt->len; k++) dict_set(vm, s->items, tt->items[k], VAL_NONE);
            }
            st.push_back(v_ptrv(s));
          } else if (nf == mk_enc) {  // _codecs.encode(str,'latin1') → bytes（CPython 流）
            if (t->len != 2 || !v_is_ptr(t->items[0]) || v_ptr(t->items[0])->tt != T_STR)
              fail("bad _codecs.encode args");
            Str* s = (Str*)v_ptr(t->items[0]);
            uint8_t* buf = (uint8_t*)malloc(s->len ? s->len : 1);
            uint32_t bl = 0;
            uint32_t k = 0;
            while (k < s->len) {  // 逐码点，>0xFF 即非法 latin-1
              uint32_t adv, cp = 0;
              uint8_t b0 = (uint8_t)s->data[k];
              if (b0 < 0x80) { cp = b0; adv = 1; }
              else if (b0 < 0xC0) { free(buf); fail("invalid latin-1 str"); }
              else if (b0 < 0xE0) { cp = b0 & 0x1F; cp = (cp << 6) | (s->data[k + 1] & 0x3F); adv = 2; }
              else { cp = b0 & 0x0F; cp = (cp << 6 | (s->data[k + 1] & 0x3F)) << 6 | (s->data[k + 2] & 0x3F); adv = 3; }
              if (cp > 0xFF) { free(buf); fail("invalid latin-1 str"); }
              buf[bl++] = (uint8_t)cp;
              k += adv;
            }
            Bytes* out = pyl_new_bytes(vm, buf, bl);
            free(buf);
            st.push_back(v_ptrv(out));
          } else {
            fail("REDUCE callable not supported");
          }
          break;
        }
        default:
          fail("unknown opcode 0x%02X", op);
      }
    }
  done:
    return r;
  }
};

// ---- native 入口（builtins __pyl_pickle_dumps/__pyl_pickle_loads）----
static Value n_pickle_dumps(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__pyl_pickle_dumps() takes exactly one argument");
  Pickler pk(vm);
  pk.sb.putc1(vm, (char)OP_PROTO);
  pk.sb.putc1(vm, (char)2);
  pk.save(ARG(0));
  pk.sb.putc1(vm, (char)OP_STOP);
  Bytes* b = pyl_new_bytes(vm, pk.sb.p, pk.sb.len);
  pk.sb.free_buf(vm);
  return v_ptrv(b);
}

static Value n_pickle_loads(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__pyl_pickle_loads() takes exactly one argument");
  Value v = ARG(0);
  if (!v_is_byteslike(v))
    pyl_error(vm, EXC_TYPE, "__pyl_pickle_loads() expects bytes-like");
  vm.gc.freeze++;
  Unpickler up(vm, v_bl_data(v), v_bl_len(v));
  Value r = up.run();
  vm.gc.freeze--;
  return r;
}

}  // namespace

void pyl_pickle_register(VM& vm) {
  const struct { const char* name; NativeFn fn; } FNS[] = {
    {"__pyl_pickle_dumps", n_pickle_dumps},
    {"__pyl_pickle_loads", n_pickle_loads},
  };
  for (auto& f : FNS) {
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = pyl_str_c(vm, f.name);
    n->fn = f.fn;
    n->user = nullptr;
    dict_set(vm, vm.builtins, v_ptrv(n->name), v_ptrv(n));
  }
}

}  // namespace pyl
