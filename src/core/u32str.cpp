// u32str.cpp — UTF-32 码点串（内建类型 u32str，2026-11-24 u32str 轮）：构造/互转/hash/
// 比较/拼接/重复/子串搜索/构造器承接。方法表见 runtime/u32str_methods.cpp。
// 与 str 的关系：**文本等价**——同文本 == 成立、hash 相等（hash = 同文本 UTF-8 字节的
// FNV-1a，与 str_hash 同函数；构造时按码点流出、不存 UTF-8）→ dict 键/set 元素互通。
// "str 内部恒 UTF-8"不变式不变；本类型是并立的独立类型（布局：24B 头 + 4B/码点）。

#include "../pyl.h"

namespace pyl {

// 总量上限：码点数 ≤ 2^28（对象字节 ≤ 1GiB——同 str/bytes repeat 的 0x3FFFFFFF 界；
// GCObject.size 为 uint32）。拼接/重复先在 uint64 域算总量再入此门
constexpr uint64_t U32_MAX_LEN = 0x0FFFFFFFull;

U32Str* pyl_u32str_alloc(VM& vm, uint64_t n) {  // notneedpin
  if (n > U32_MAX_LEN) pyl_error(vm, EXC_OVERFLOW, "u32str: result too large");
  U32Str* u = (U32Str*)gc_alloc(vm, T_U32STR, sizeof(U32Str) + (size_t)n * 4);
  u->len = 0;    // 半建窗防御：gc_alloc 不清零——先清 len/hash（trav/free 为 no-op 不读，
  u->hash = 0;   // 但纵深上任何误读都见空串而非垃圾）
  return u;
}

// 收尾：定长 + hash。UTF-8 字节流由码点现场流出（不落缓冲）——与 pyl_u32str_to_str 的
// 编码分支逐一对应（两处须同步改）
void pyl_u32str_finalize(U32Str* u, uint32_t n) {  // notneedpin
  u->len = n;
  uint64_t h = 1469598103934665603ull;
  auto put = [&](uint32_t b) { h ^= b; h *= 1099511628211ull; };
  for (uint32_t i = 0; i < n; i++) {
    uint32_t cp = u->data[i];
    if (cp < 0x80) put(cp);
    else if (cp < 0x800) { put(0xC0 | (cp >> 6)); put(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
      put(0xE0 | (cp >> 12)); put(0x80 | ((cp >> 6) & 0x3F)); put(0x80 | (cp & 0x3F));
    } else {
      put(0xF0 | (cp >> 18)); put(0x80 | ((cp >> 12) & 0x3F));
      put(0x80 | ((cp >> 6) & 0x3F)); put(0x80 | (cp & 0x3F));
    }
  }
  u->hash = (uint32_t)(h ^ (h >> 32));
}

// str → 码点数组（容错解码：非法/截断 → U+FFFD 且恒前进——与 len(s)/s[i] 同口径）。
// cap 为 out 槽位数；返回写入个数（≤ cap）
uint32_t u32_decode_str(Str* s, uint32_t* out, uint32_t cap) {  // notneedpin
  const uint8_t* p = (const uint8_t*)s->data;
  uint32_t n = s->len, i = 0, w = 0;
  // ASCII 快路径
  while (i < n && p[i] < 0x80 && w < cap) out[w++] = p[i++];
  while (i < n && w < cap) {
    uint32_t adv;
    out[w++] = pyl_utf8_get(p + i, n - i, &adv);
    i += adv;
  }
  return w;
}

U32Str* pyl_new_u32str(VM& vm, const uint32_t* cps, uint32_t n) {  // notneedpin
  U32Str* u = pyl_u32str_alloc(vm, n);
  if (n) memcpy(u->data, cps, (size_t)n * 4);
  pyl_u32str_finalize(u, n);
  return u;
}

U32Str* pyl_u32str_from_str(VM& vm, Str* s) {  // notneedpin
  uint32_t n = pyl_str_cplen(s);
  U32Str* u = pyl_u32str_alloc(vm, n);
  pyl_u32str_finalize(u, u32_decode_str(s, u->data, n));  // 容量取 n（非 u->len——alloc 已清零）
  return u;
}

Str* pyl_u32str_to_str(VM& vm, U32Str* u) {  // notneedpin
  uint32_t bytes = 0;
  for (uint32_t i = 0; i < u->len; i++) {
    uint32_t cp = u->data[i];
    bytes += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
  }
  // 直建非驻留 Str（pyl_str_raw 同型；NUL 终止——插件 ABI 依赖）。hash 可直接继承：
  // u32_finalize 的字节流与本处编码分支同式（同文本 str 的 str_hash 结果）
  Str* s = (Str*)gc_alloc(vm, T_STR, sizeof(Str) + bytes + 1);
  s->len = bytes;
  s->hash = u->hash;
  uint32_t w = 0;
  for (uint32_t i = 0; i < u->len; i++) {
    uint32_t cp = u->data[i];
    if (cp < 0x80) s->data[w++] = (char)cp;
    else if (cp < 0x800) {
      s->data[w++] = (char)(0xC0 | (cp >> 6));
      s->data[w++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      s->data[w++] = (char)(0xE0 | (cp >> 12));
      s->data[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      s->data[w++] = (char)(0x80 | (cp & 0x3F));
    } else {
      s->data[w++] = (char)(0xF0 | (cp >> 18));
      s->data[w++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      s->data[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      s->data[w++] = (char)(0x80 | (cp & 0x3F));
    }
  }
  s->data[w] = 0;
  return s;
}

U32Str* pyl_u32str_concat(VM& vm, U32Str* a, U32Str* b) {  // notneedpin
  uint64_t total = (uint64_t)a->len + b->len;
  U32Str* out = pyl_u32str_alloc(vm, total);
  if (a->len) memcpy(out->data, a->data, (size_t)a->len * 4);
  if (b->len) memcpy(out->data + a->len, b->data, (size_t)b->len * 4);
  pyl_u32str_finalize(out, (uint32_t)total);
  return out;
}

// 混合拼接（提升）：a/b 恰一侧为 u32str、另一侧为 str → 结果 u32str
U32Str* pyl_u32str_concat_mix(VM& vm, Value a, Value b) {  // notneedpin
  bool u_left = v_is_u32str(a);
  U32Str* u = (U32Str*)v_ptr(u_left ? a : b);
  Str* s = (Str*)v_ptr(u_left ? b : a);
  uint32_t sn = pyl_str_cplen(s);
  uint64_t total = (uint64_t)sn + u->len;
  U32Str* out = pyl_u32str_alloc(vm, total);
  if (u_left) {
    if (u->len) memcpy(out->data, u->data, (size_t)u->len * 4);
    u32_decode_str(s, out->data + u->len, sn);
  } else {
    u32_decode_str(s, out->data, sn);
    if (u->len) memcpy(out->data + sn, u->data, (size_t)u->len * 4);
  }
  pyl_u32str_finalize(out, (uint32_t)total);
  return out;
}

U32Str* pyl_u32str_repeat(VM& vm, U32Str* u, int64_t n) {  // notneedpin
  if (n < 0) n = 0;
  uint64_t total = (uint64_t)u->len * (uint64_t)n;
  U32Str* out = pyl_u32str_alloc(vm, total);
  for (uint64_t off = 0; off < total; off += u->len)
    memcpy(out->data + off, u->data, (size_t)u->len * 4);
  pyl_u32str_finalize(out, (uint32_t)total);
  return out;
}

// ---------------- 比较 / 子串（全部零分配）----------------
// 切片：边界由调用方 slice_bounds 钳位（越界位跳过——bytes 分支同型）
U32Str* pyl_u32str_slice(VM& vm, U32Str* u, int64_t lo, int64_t hi, int64_t st) {  // notneedpin
  int64_t n = (int64_t)u->len;
  uint32_t cnt = 0;
  for (int64_t i = lo; (st > 0) ? i < hi : i > hi; i += st)
    if (i >= 0 && i < n) cnt++;
  U32Str* out = pyl_u32str_alloc(vm, cnt);
  uint32_t w = 0;
  for (int64_t i = lo; (st > 0) ? i < hi : i > hi; i += st)
    if (i >= 0 && i < n) out->data[w++] = u->data[i];
  pyl_u32str_finalize(out, cnt);
  return out;
}

int u32str_cmp(U32Str* a, U32Str* b) {  // notneedpin
  uint32_t mn = a->len < b->len ? a->len : b->len;
  for (uint32_t i = 0; i < mn; i++)
    if (a->data[i] != b->data[i]) return a->data[i] < b->data[i] ? -1 : 1;
  return a->len < b->len ? -1 : a->len > b->len ? 1 : 0;
}

bool u32str_eq_str(U32Str* u, Str* s) {  // notneedpin
  if (u->len != pyl_str_cplen(s)) return false;
  const uint8_t* p = (const uint8_t*)s->data;
  uint32_t i = 0;
  for (uint32_t k = 0; k < u->len; k++) {
    uint32_t adv;
    uint32_t cp = pyl_utf8_get(p + i, s->len - i, &adv);
    if (cp != u->data[k]) return false;
    i += adv;
  }
  return true;
}

int u32str_cmp_str(U32Str* u, Str* s) {  // notneedpin
  const uint8_t* p = (const uint8_t*)s->data;
  uint32_t n = s->len, i = 0;
  for (uint32_t k = 0; k < u->len; k++) {
    if (i >= n) return 1;  // str 先耗尽
    uint32_t adv;
    uint32_t cp = pyl_utf8_get(p + i, n - i, &adv);
    if (u->data[k] != cp) return u->data[k] < cp ? -1 : 1;
    i += adv;
  }
  return i < n ? -1 : 0;   // u32str 先耗尽
}

bool u32str_contains(U32Str* hay, const uint32_t* ne, uint32_t nn) {  // notneedpin
  if (nn == 0) return true;
  uint32_t hn = hay->len;
  if (nn > hn) return false;
  const uint32_t* h = hay->data;
  uint32_t c0 = ne[0];
  for (uint32_t i = 0; i + nn <= hn; i++) {
    if (h[i] != c0) continue;  // 首码点预筛
    uint32_t j = 1;
    while (j < nn && h[i + j] == ne[j]) j++;
    if (j == nn) return true;
  }
  return false;
}

bool u32str_contains_strneedle(VM& vm, U32Str* hay, Str* ne) {  // notneedpin
  uint32_t nn = pyl_str_cplen(ne);
  if (nn == 0) return true;
  if (nn > hay->len) return false;
  if (nn <= U32_STACK_CPS) {
    uint32_t buf[U32_STACK_CPS];
    u32_decode_str(ne, buf, nn);
    return u32str_contains(hay, buf, nn);
  }
  // 超长针：落临时 u32str——搜索期零分配（无 GC 点），临时对象无需挂根
  U32Str* tmp = pyl_u32str_from_str(vm, ne);
  return u32str_contains(hay, tmp->data, tmp->len);
}

// 干草堆为 str：码点起点按字节偏移流式推进，每个起点比对针（首码点预筛）
bool u32str_in_str(Str* hay, U32Str* ne) {  // notneedpin
  if (ne->len == 0) return true;
  const uint8_t* p = (const uint8_t*)hay->data;
  uint32_t n = hay->len, i = 0;
  uint32_t c0 = ne->data[0];
  while (i < n) {
    uint32_t adv;
    uint32_t cp = pyl_utf8_get(p + i, n - i, &adv);
    if (cp == c0) {
      uint32_t j = 1, q = i + adv;
      bool ok = true;
      while (j < ne->len) {
        if (q >= n) { ok = false; break; }
        uint32_t a2;
        uint32_t c2 = pyl_utf8_get(p + q, n - q, &a2);
        if (c2 != ne->data[j]) { ok = false; break; }
        q += a2;
        j++;
      }
      if (ok) return true;
    }
    i += adv;
  }
  return false;
}

// ---------------- 构造器承接 ----------------
// u32str() → 空；u32str(s)；u32str(u) → 原对象；u32str(x) 其它 → str(x) 的文本；
// u32str(bytes, encoding[, errors]) → 经 codec 解码（str(bytes, enc) 同形）
Value u32str_ctor(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (kw && kw->elive)
    pyl_error(vm, EXC_TYPE, "u32str() takes no keyword arguments");
  if (nargs == 0) return v_ptrv(pyl_new_u32str(vm, nullptr, 0));
  Value a0 = vm.co->stack[args_base];
  if (v_is_u32str(a0)) return a0;
  if (nargs >= 2) {
    // u32str(bytes, encoding[, errors])：经 codec 解码为 str 再转码点（str(bytes, enc) 同形）
    if (!v_is_byteslike(a0))
      pyl_error(vm, EXC_TYPE, "decoding to u32str: need a bytes-like object, '%s' found",
                pyl_type_name(vm, a0));
    if (nargs > 3)
      pyl_error(vm, EXC_TYPE, "u32str() takes at most 3 arguments");
    Value ve = vm.co->stack[args_base + 1];
    if (!(v_is_ptr(ve) && v_ptr(ve)->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "u32str() decoding of bytes requires str encoding");
    Str* errs = nullptr;
    if (nargs >= 3) {
      Value vr = vm.co->stack[args_base + 2];
      if (!(v_is_ptr(vr) && v_ptr(vr)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "u32str() errors must be str");
      errs = (Str*)v_ptr(vr);
    }
    // 操作数跨 codec 解码重入窗挂根（宿主 fresh 值直调面）；解码产物 fresh 无根——
    // 跨转码点分配窗（pyl_u32str_from_str 读它期间 gc_alloc 可 emergency）
    PinGuard pa(vm, a0);
    uint32_t pve = gc_pin(vm, ve);
    uint32_t per = errs ? gc_pin(vm, v_ptrv(errs)) : 0;
    Str* s = pyl_codec_decode(vm, v_bl_data(a0), v_bl_len(a0), (Str*)v_ptr(ve), errs);
    PinGuard ps(vm, v_ptrv(s));
    U32Str* u = pyl_u32str_from_str(vm, s);
    if (per) gc_unpin(vm, per);
    gc_unpin(vm, pve);
    return v_ptrv(u);
  }
  if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR)
    return v_ptrv(pyl_u32str_from_str(vm, (Str*)v_ptr(a0)));
  // 其它对象：取 str(x) 的文本（str(x) 同形）。操作数跨 __str__ 重入挂根；strvalue
  // 产物可为 fresh 无根 Str（repr 路径）——跨转码点分配窗
  PinGuard pa(vm, a0);
  Str* s = pyl_strvalue(vm, a0);
  PinGuard ps(vm, v_ptrv(s));
  return v_ptrv(pyl_u32str_from_str(vm, s));
}

}  // namespace pyl