// methods_str.cpp — str 内建方法与 Unicode 大小写/查找支撑

#include "methods_internal.h"
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#endif

namespace pyl {

// ---------------- str ---------------- ---- Unicode 大小写：码点级 utf8 工具 + 映射底座
static uint32_t uc_dec(const char* p, const char* end, uint32_t* adv) {
  // 统一走容错解码器：非法/截断/坏续字节/超长编码口径与 len/index 完全相同
  return pyl_utf8_decode_tolerant(p, end, adv);
}
// mode：0=upper 1=lower 2=title 专属回落 upper（title 词首：title 映射优先，无则 upper）
// 纯映射（不依赖 VM）：结果写入 out（容量 >= CASE_MAP_MAX），返回字节数；case_put 与 ASCII 表共用。
constexpr uint32_t CASE_MAP_MAX = 16; // 多字符展开最长 3 个码点 × 4 字节
static uint32_t case_map(uint32_t cp, int mode, char* out) {
  uint32_t fl;
  if (mode == 0) {
    const char* fs = pyl_uni_upper_full(cp, &fl);
    if (fs) { memcpy(out, fs, fl); return fl; }
  } else if (mode == 1) {
    const char* fs = pyl_uni_lower_full(cp, &fl);
    if (fs) { memcpy(out, fs, fl); return fl; }
  } else {
    const char* fs = pyl_uni_title_full(cp, &fl);
    if (fs) { memcpy(out, fs, fl); return fl; }
    uint32_t t = pyl_uni_title1(cp);
    if (t != 0xFFFFFFFF) return pyl_utf8_enc(out, t);
    const char* fu = pyl_uni_upper_full(cp, &fl);
    if (fu) { memcpy(out, fu, fl); return fl; }
  }
  uint32_t m = mode == 1 ? pyl_uni_lower1(cp) : pyl_uni_upper1(cp);
  return pyl_utf8_enc(out, m);
}
static void case_put(VM& vm, StrBuf& sb, uint32_t cp, int mode) {
  char buf[CASE_MAP_MAX];
  sb.put(vm, buf, case_map(cp, mode, buf));
}
// 向后是否还有 cased 字符（final sigma 判定：Unicode 语义=跳过 Case_Ignorable 后首个字符 cased 才算——遇非 ignorable 非 cased（如空格）即停；近似跳组合记号0x300-0x36F 区，更偏门 ignorable 记档不处理）
static bool has_cased_after(const char* p, const char* e) {
  while (p < e) {
    uint32_t adv;
    uint32_t cp = uc_dec(p, e, &adv);
    if (pyl_uni_case_cased(cp)) return true;
    if (!(cp >= 0x300 && cp <= 0x36F)) return false;   // 非 ignorable：停
    p += adv;
  }
  return false;
}

// 上下文敏感 lower（final sigma 归一入口）：p/adv 定位当前字符、e 串尾
static void case_put_lower_ctx(VM& vm, StrBuf& sb, uint32_t cp, const char* p,
                               uint32_t adv, const char* e, bool prev_cased) {
  if (cp == 0x3A3) {
    char b[4];
    uint32_t n = pyl_utf8_enc(b, (prev_cased && !has_cased_after(p + adv, e)) ? 0x3C2 : 0x3C3);
    sb.put(vm, b, n);
    return;
  }
  case_put(vm, sb, cp, 1);
}

// ---------------- ASCII 大小写快路径 ----------------
// 源串全 ASCII（GC_ASCII）时按字节查表、定长直建。通用路径每个码点要做 3 次二分
// （full/seg/exception 表）再经 StrBuf 逐字符 put，实测 18 ns/字符（CPython 0.22）。
// 映射表逐字符调用同一套 case_map 生成（不依赖 VM；静态存储期对象在进入 main 前构造，
// 天然线程安全），与通用路径恒一致（ASCII 无多字符展开、无 title 专属映射、无 final sigma 语境）。
struct AsciiCaseTables {
  uint8_t map[3][128]; // case_map 的 mode 0/1/2（title 映射回落 upper）
  bool cased[128];
  bool isupper[128];
  bool islower[128];
  AsciiCaseTables() {
    char buf[CASE_MAP_MAX];
    for (uint32_t c = 0; c < 128; c++) {
      cased[c] = pyl_uni_case_cased(c);
      isupper[c] = pyl_uni_case_isupper(c);
      islower[c] = pyl_uni_case_islower(c);
      for (int mode = 0; mode < 3; mode++) {
        int k = case_map(c, mode, buf);
        map[mode][c] = (k == 1 && (uint8_t)buf[0] < 128) ? (uint8_t)buf[0] : (uint8_t)c; // 产物必须仍是 ASCII
      }
    }
  }
};
static const AsciiCaseTables ascii_tabs;

// 慢路径：逐码点通用（保留 final sigma 语境/多字符展开语义）。仅在含 Σ 的 lower 时使用。
static Str* str_map_case_generic(VM& vm, Str* s, int mode) {
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  const char* p = s->data;
  const char* e = p + s->len;
  bool prev_cased = false;
  while (p < e) {
    uint32_t adv;
    uint32_t cp = uc_dec(p, e, &adv);
    if (mode == 1)
      case_put_lower_ctx(vm, sb, cp, p, adv, e, prev_cased);
    else
      case_put(vm, sb, cp, mode);
    if (!(cp >= 0x300 && cp <= 0x36F)) prev_cased = pyl_uni_case_cased(cp);
    p += adv;
  }
  return sb.finish(vm, false);
}

// 快路径：ASCII 查表 + 非 ASCII 无映射码点整段直拷；无任何变化返回原串（不可变，语义等价）；
// 有变化时两遍定长直建（第一遍算长度/变化，第二遍写入）。lower 遇 Σ（U+03A3）回退通用路径
// 保留 final sigma 语境。
static Str* str_map_case(VM& vm, Str* s, int mode) {
  const char* p = s->data;
  const char* e = p + s->len;
  const uint8_t* amap = ascii_tabs.map[mode];
  uint64_t out_len = 0;
  bool changed = false;
  {
    const char* q = p;
    while (q < e) {
      uint8_t c = (uint8_t)*q;
      if (c < 0x80) {
        if (amap[c] != c)
          changed = true;
        out_len += 1;
        q++;
        continue;
      }
      uint32_t adv;
      uint32_t cp = uc_dec(q, e, &adv);
      if (mode == 1 && cp == 0x3A3)
        return str_map_case_generic(vm, s, mode);
      bool mapped = (mode == 0) ? pyl_uni_upper_mapped(cp) : pyl_uni_lower_mapped(cp);
      if (!mapped) {
        out_len += adv;
        q += adv;
        continue;
      }
      char buf[CASE_MAP_MAX];
      uint32_t n = case_map(cp, mode, buf);
      if (n != adv || memcmp(buf, q, adv) != 0)
        changed = true;
      out_len += n;
      q += adv;
    }
  }
  if (!changed)
    return s;
  if (out_len > 0x7FFFFFFFu)
    pyl_error(vm, EXC_OVERFLOW, "string too large");
  const bool src_ascii = (s->h.marked & GC_ASCII) != 0;
  Str* out = pyl_str_alloc(vm, (uint32_t)out_len, !src_ascii);
  char* w = out->data;
  p = s->data;
  while (p < e) {
    uint8_t c = (uint8_t)*p;
    if (c < 0x80) {
      *w++ = (char)amap[c];
      p++;
      continue;
    }
    uint32_t adv;
    uint32_t cp = uc_dec(p, e, &adv);
    bool mapped = (mode == 0) ? pyl_uni_upper_mapped(cp) : pyl_uni_lower_mapped(cp);
    if (!mapped) {
      memcpy(w, p, adv);
      w += adv;
      p += adv;
      continue;
    }
    char buf[CASE_MAP_MAX];
    uint32_t n = case_map(cp, mode, buf);
    memcpy(w, buf, n);
    w += n;
    p += adv;
  }
  const uint32_t total = (uint32_t)(w - out->data);
  const bool out_ascii = src_ascii ? true : str_bytes_are_ascii(out->data, total);
  return pyl_str_finalize(vm, out, total, out_ascii, 0);
}

// kind：0=upper 1=lower 2=title 3=capitalize 4=swapcase（与各方法的通用路径逐条对应）
static Str* str_map_case_ascii(VM& vm, Str* s, int kind) {
  const uint32_t n = s->len;
  if (n == 0)
    return pyl_str_new(vm, "", 0, false);
  const uint8_t* p = (const uint8_t*)s->data;
  Str* out = pyl_str_alloc(vm, n, false); // ASCII 源 + ASCII 映射：结果必是 ASCII，无码点长度槽
  uint8_t* d = (uint8_t*)out->data;
  if (kind <= 1) {
    if (n >= 16) {
      if (kind == 0)
        ::pyl::simd::ascii_to_upper((const char*)p, (char*)d, n);
      else
        ::pyl::simd::ascii_to_lower((const char*)p, (char*)d, n);
    } else {
      const uint8_t* t = ascii_tabs.map[kind];
      for (uint32_t i = 0; i < n; i++)
        d[i] = t[p[i]];
    }
  } else if (kind == 2) { // title：词首（前一字符非 cased）取 title 映射，词内取 lower，其余原样
    bool prev_cased = false;
    for (uint32_t i = 0; i < n; i++) {
      uint8_t c = p[i];
      if (!ascii_tabs.cased[c]) {
        d[i] = c;
        prev_cased = false;
      } else {
        d[i] = prev_cased ? ascii_tabs.map[1][c] : ascii_tabs.map[2][c];
        prev_cased = true;
      }
    }
  } else if (kind == 3) { // capitalize：首字符 title 映射，其余 lower
    for (uint32_t i = 0; i < n; i++)
      d[i] = i ? ascii_tabs.map[1][p[i]] : ascii_tabs.map[2][p[i]];
  } else { // swapcase：大写→lower，其余 cased→upper，非 cased 原样（ASCII 无 Lt）
    for (uint32_t i = 0; i < n; i++) {
      uint8_t c = p[i];
      d[i] = ascii_tabs.isupper[c] ? ascii_tabs.map[1][c]
                                   : (ascii_tabs.cased[c] ? ascii_tabs.map[0][c] : c);
    }
  }
  return pyl_str_finalize(vm, out, n, true);
}

void str_no_kw(VM& vm, Handle<Dict> kw, const char* who) {
  if (!kw || !kw->elive) return;
  for (uint32_t i = 0; i < kw->esize; i++) {
    Entry& e = kw->entries[i];
    if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
      Str* ks = (Str*)v_ptr(e.k);
      pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%.*s'", who,
                (int)ks->len, ks->data);
    }
  }
  pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", who);
}
void str_noargs(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, const char* who) {
  (void)args_base;
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "%s() takes no arguments (%d given)", who, nargs - 1);
  str_no_kw(vm, kw, who);
}
static void str_maxargs(VM& vm, uint32_t args_base, int nargs, int maxargs, Handle<Dict> kw,
                        const char* who) {
  (void)args_base;
  if (nargs - 1 > maxargs)
    pyl_error(vm, EXC_TYPE, "%s() takes at most %d argument%s (%d given)", who, maxargs,
              maxargs == 1 ? "" : "s", nargs - 1);
  str_no_kw(vm, kw, who);
}
static Value str_kw_get(VM& vm, Handle<Dict> kw, const char* key) {
  Value out = VAL_UNDEF;
  if (kw && kw->elive && dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, key), &out)) return out;
  return VAL_UNDEF;
}
static void str_kw_reject_other(VM& vm, Handle<Dict> kw, const char* k1, const char* k2,
                                const char* who) {
  if (!kw || !kw->elive) return;
  size_t l1 = k1 ? strlen(k1) : 0, l2 = k2 ? strlen(k2) : 0;
  for (uint32_t i = 0; i < kw->esize; i++) {
    Entry& e = kw->entries[i];
    if (!v_is_ptr(e.k) || v_ptr(e.k)->tt != T_STR) continue;
    Str* ks = (Str*)v_ptr(e.k);
    bool ok = (l1 && ks->len == l1 && memcmp(ks->data, k1, l1) == 0) ||
              (l2 && ks->len == l2 && memcmp(ks->data, k2, l2) == 0);
    if (!ok)
      pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%.*s'", who,
                (int)ks->len, ks->data);
  }
}
static int64_t str_maxsplit_val(VM& vm, Value v) {
  int64_t m = 0;
  if (v_as_int64(vm, v, &m)) return m;
  if (v_is_bigint(v)) return ((BigInt*)v_ptr(v))->neg ? INT64_MIN : INT64_MAX;
  pyl_error(vm, EXC_TYPE, "maxsplit must be int, not %s", pyl_type_name(vm, v));
  return -1;
}
static Value m_str_isascii(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "isascii");
  Str* s = methods_as_str(vm, MSELF, "isascii");
  if (s->h.marked & GC_ASCII) return VAL_TRUE;
  for (uint32_t i = 0; i < s->len; i++)
    if ((uint8_t)s->data[i] >= 0x80) return VAL_FALSE;
  return VAL_TRUE;
}
static Value m_str_expandtabs(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "expandtabs() takes at most 1 argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "expandtabs");
  int64_t tabsize = 8;
  if (nargs >= 2) {
    Value tv = MARG(1);
    if (!v_is_none(tv) && !v_as_int64(vm, tv, &tabsize))
      pyl_error(vm, EXC_TYPE, "an integer is required");
  }
  Str* s = methods_as_str(vm, MSELF, "expandtabs");
  // 全 ASCII 且无 \t 的直接返回（最常见，零分配）。
  bool has_tab = false;
  for (uint32_t i = 0; i < s->len; i++)
    if (s->data[i] == '\t') { has_tab = true; break; }
  if (!has_tab) return v_ptrv(s);
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  int64_t col = 0;
  const char* end = s->data + s->len;
  uint32_t i = 0;
  while (i < s->len) {
    if (s->data[i] == '\t') {
      int64_t n = tabsize > 0 ? tabsize - (col % tabsize) : 0;
      if (n > 0) {
        if ((uint64_t)sb.len + (uint64_t)n > 0x3FFFFFFFull)
          pyl_error(vm, EXC_OVERFLOW, "string too large");
        static const char kSpaces64[64] = {
            ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',
            ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',
            ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',
            ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' '};
        int64_t rem = n;
        while (rem > 0) {
          uint32_t chunk = rem > 64 ? 64u : (uint32_t)rem;
          sb.put(vm, kSpaces64, chunk);
          rem -= chunk;
        }
      }
      col += n;
      i++;
      continue;
    }
    uint32_t adv = 1;
    uint32_t cp = (uint8_t)s->data[i] < 0x80 ? (uint8_t)s->data[i]
                 : pyl_utf8_decode_tolerant(s->data + i, end, &adv);
    if (adv == 0) adv = 1;
    if (i + adv > s->len) adv = s->len - i;
    sb.put(vm, s->data + i, adv);
    i += adv;
    if (cp == '\n' || cp == '\r') col = 0;
    else col++;
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_upper(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "upper");
  Str* s = methods_as_str(vm, MSELF, "upper");
  if (s->h.marked & GC_ASCII) return v_ptrv(str_map_case_ascii(vm, s, 0));
  return v_ptrv(str_map_case(vm, s, 0));
}
// isidentifier（A2，互操作规范审计轮）
static Value m_str_isidentifier(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "isidentifier");
  Str* s = methods_as_str(vm, MSELF, "isidentifier");
  if (s->len == 0) return VAL_FALSE;
  uint32_t i = 0;
  const char* e = s->data + s->len;
  while (i < s->len) {
    uint32_t adv;
    uint32_t cp = uc_dec(s->data + i, e, &adv);
    bool ok;
    if (cp < 0x80)
      ok = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_' ||
           (i > 0 && cp >= '0' && cp <= '9');
    else
      ok = (i == 0) ? pyl_uni_id_start(cp) : pyl_uni_id_continue(cp);
    if (!ok) return VAL_FALSE;
    i += adv;
  }
  return VAL_TRUE;
}
static Value m_str_lower(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "lower");
  Str* s = methods_as_str(vm, MSELF, "lower");
  if (s->h.marked & GC_ASCII) return v_ptrv(str_map_case_ascii(vm, s, 1));
  return v_ptrv(str_map_case(vm, s, 1));
}
static Str* strip_impl(VM& vm, uint32_t args_base, int nargs, int mode) {
  if (nargs > 2) {
    const char* who = mode == 3 ? "strip" : mode == 1 ? "lstrip" : "rstrip";
    pyl_error(vm, EXC_TYPE, "%s expected at most 1 argument, got %d", who, nargs - 1);
  }
  Str* s = methods_as_str(vm, MSELF, "strip");
  uint32_t b = 0, e = s->len;
  if (MNARG(1) && MARG(1) != VAL_NONE) {
    Str* set = methods_as_str(vm, MARG(1), "strip");
    // 字符集一次解码并排序后二分查找，避免逐字符线性扫描（O(|s|·|chars|) 病态）。
    uint32_t small[64];
    std::vector<uint32_t> large;
    uint32_t nsmall = 0;
    const char* q = set->data, * qe = q + set->len;
    while (q < qe) {
      uint32_t adv;
      uint32_t c = uc_dec(q, qe, &adv);
      q += adv;
      if (nsmall < 64) {
        small[nsmall++] = c;
      } else {
        if (large.empty()) large.assign(small, small + nsmall);
        large.push_back(c);
      }
    }
    const uint32_t* sorted = nullptr;
    size_t nset = 0;
    if (large.empty()) {
      std::sort(small, small + nsmall);
      sorted = small;
      nset = nsmall;
    } else {
      std::sort(large.begin(), large.end());
      sorted = large.data();
      nset = large.size();
    }
    auto inset = [&](uint32_t cp) {
      return std::binary_search(sorted, sorted + nset, cp);
    };
    // 左：整序列前进（uc_dec 恒 adv≥1，不挂死）；右：先回退到末码点起点（续字节逆聚，上限 4——非法序列下与正向步进同样"恒前进"）
    if (mode & 1)
      while (b < e) {
        uint32_t adv;
        uint32_t cp = uc_dec(s->data + b, s->data + e, &adv);
        if (!inset(cp)) break;
        b += adv;
      }
    if (mode & 2)
      while (e > b) {
        // 末码点起点：自 e-1 起逆聚续字节（k ≤ 4），首个非续字节即首字节
        int64_t k = 1;
        while (k < 4 && (int64_t)e - k > (int64_t)b &&
               ((unsigned char)s->data[e - k] & 0xC0) == 0x80)
          k++;
        uint32_t st = e - (uint32_t)k, adv;
        uint32_t cp = uc_dec(s->data + st, s->data + e, &adv);
        if (!inset(cp)) break;
        e = st;
      }
  } else {
    auto isws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                                    c == '\v' || c == '\f'; };
    if (mode & 1) while (b < e && isws(s->data[b])) b++;
    if (mode & 2) while (e > b && isws(s->data[e - 1])) e--;
  }
  (void)nargs;
  if (b == 0 && e == s->len) return s;
  if (s->h.marked & GC_ASCII) return pyl_str_new_ascii(vm, s->data + b, e - b);
  return pyl_str_new(vm, s->data + b, e - b, false);
}
static Value m_str_strip(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "strip");
  return v_ptrv(strip_impl(vm, args_base, nargs, 3));
}
static Value m_str_lstrip(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "lstrip");
  return v_ptrv(strip_impl(vm, args_base, nargs, 1));
}
static Value m_str_rstrip(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "rstrip");
  return v_ptrv(strip_impl(vm, args_base, nargs, 2));
}
// 分隔符切分（sep 版）带 maxsplit：-1 = 不限；达上限后余段整体入列
static void split_by_sep(VM& vm, List* out, Str* s, Str* sep, int64_t maxsplit) {
  const bool ascii = (s->h.marked & GC_ASCII) != 0;
  auto mk = [&](const char* p, uint32_t n) -> Value {
    return ascii ? v_ptrv(pyl_str_new_ascii(vm, p, n)) : v_ptrv(pyl_str_new(vm, p, n, false));
  };
  uint32_t start = 0;
  int64_t cuts = 0;
  while (true) {
    if (maxsplit >= 0 && cuts >= maxsplit) {
      if (start <= s->len)
        list_push(vm, out, mk(s->data + start, s->len - start));
      return;
    }
    int64_t found = strfind::fastsearch(s->data + start, (int64_t)s->len - (int64_t)start,
                                        sep->data, (int64_t)sep->len, INT64_MAX,
                                        strfind::FAST_SEARCH);
    if (found >= 0) found += start;
    if (found < 0) {
      list_push(vm, out, mk(s->data + start, s->len - start));
      return;
    }
    list_push(vm, out, mk(s->data + start, (uint32_t)found - start));
    start = (uint32_t)found + sep->len;
    cuts++;
  }
}
// Unicode 空白判定（与 CPython str.isspace 同口径：White_Space + 0x1C..0x1F）
static inline bool str_is_space_cp(uint32_t cp) {
  if (cp < 0x80)
    return cp == 0x20 || (cp >= 0x09 && cp <= 0x0D) || (cp >= 0x1C && cp <= 0x1F);
  if (cp < 0x2000)
    return cp == 0x85 || cp == 0xA0 || cp == 0x1680;
  if (cp <= 0x200A)
    return true;
  return cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000;
}
// 正向字节扫描类别：0=普通字节；1=ASCII 空白；2=可能起始非 ASCII 空白的首字节。
// 所有非 ASCII Unicode 空白的首字节都在 {C2,E1,E2,E3}，其余高位字节（含 CJK E4+ 与续字节）可整字节快跳。
struct StrWsKindTable {
  uint8_t kind[256];
  constexpr StrWsKindTable() : kind{} {
    kind[0x09] = kind[0x0A] = kind[0x0B] = kind[0x0C] = kind[0x0D] = 1;
    kind[0x1C] = kind[0x1D] = kind[0x1E] = kind[0x1F] = kind[0x20] = 1;
    kind[0xC2] = kind[0xE1] = kind[0xE2] = kind[0xE3] = 2;
  }
};
static constexpr StrWsKindTable kStrWsKind{};
// 反向字节扫描类别：ASCII 空白末字节为 1；非 ASCII Unicode 空白末字节（0x80..0x8A/0x9F/0xA0/0xA8/0xA9/0xAF）为 2。
struct StrWsEndKindTable {
  uint8_t kind[256];
  constexpr StrWsEndKindTable() : kind{} {
    kind[0x09] = kind[0x0A] = kind[0x0B] = kind[0x0C] = kind[0x0D] = 1;
    kind[0x1C] = kind[0x1D] = kind[0x1E] = kind[0x1F] = kind[0x20] = 1;
    for (int c = 0x80; c <= 0x8A; ++c) kind[c] = 2;
    kind[0x9F] = kind[0xA0] = kind[0xA8] = kind[0xA9] = kind[0xAF] = 2;
  }
};
static constexpr StrWsEndKindTable kStrWsEndKind{};
static inline uint32_t ws_skip_forward(Str* s, uint32_t i) {
  const char* d = s->data;
  const uint32_t n = s->len;
  while (i < n) {
    uint8_t k = kStrWsKind.kind[(uint8_t)d[i]];
    if (!k) break;
    if (k == 1) {
      i++;
      continue;
    }
    uint32_t adv;
    uint32_t cp = pyl_utf8_decode_tolerant(d + i, d + n, &adv);
    if (!str_is_space_cp(cp)) break;
    i += adv;
  }
  return i;
}
static inline uint32_t ws_scan_token(Str* s, uint32_t i) {
  const char* d = s->data;
  const uint32_t n = s->len;
  while (i < n) {
    uint8_t k = kStrWsKind.kind[(uint8_t)d[i]];
    if (!k) {
      i++;
      continue;
    }
    if (k == 1) break;
    uint32_t adv;
    uint32_t cp = pyl_utf8_decode_tolerant(d + i, d + n, &adv);
    if (str_is_space_cp(cp)) break;
    i += adv;
  }
  return i;
}
// 反向：找到结束于 i（不含）的字节序列起点（i>0；最多回退 3 个续字节）
static inline uint32_t utf8_prev_start(const char* d, uint32_t i) {
  uint32_t st = i - 1;
  uint32_t steps = 0;
  while (st > 0 && steps < 3 && ((uint8_t)d[st] & 0xC0) == 0x80) {
    st--;
    steps++;
  }
  return st;
}
static inline uint32_t ws_skip_backward(const char* d, uint32_t i) {
  while (i > 0) {
    uint8_t k = kStrWsEndKind.kind[(uint8_t)d[i - 1]];
    if (!k) break;
    if (k == 1) {
      i--;
      continue;
    }
    uint32_t st = utf8_prev_start(d, i);
    uint32_t adv;
    uint32_t cp = pyl_utf8_decode_tolerant(d + st, d + i, &adv);
    if (!str_is_space_cp(cp) || adv != i - st) break;
    i = st;
  }
  return i;
}
static inline uint32_t ws_scan_token_backward(const char* d, uint32_t i) {
  while (i > 0) {
    uint8_t k = kStrWsEndKind.kind[(uint8_t)d[i - 1]];
    if (!k) {
      i--;
      continue;
    }
    if (k == 1) break;
    uint32_t st = utf8_prev_start(d, i);
    uint32_t adv;
    uint32_t cp = pyl_utf8_decode_tolerant(d + st, d + i, &adv);
    if (adv == i - st && str_is_space_cp(cp)) break;
    if (adv == i - st) {
      i = st;
      continue;
    }
    // 非法/截断尾部：不构成完整码点末字节，按单字节回退（与正向容错解码逐字节口径一致）
    i--;
  }
  return i;
}
static void split_ws(VM& vm, List* out, Str* s, int64_t maxsplit) {
  const bool ascii = (s->h.marked & GC_ASCII) != 0;
  auto mk = [&](const char* p, uint32_t n) -> Value {
    if (ascii) return v_ptrv(pyl_str_new_ascii(vm, p, n));
    if (n && (uint8_t)p[0] >= 0x80) return v_ptrv(pyl_str_new_nonascii_seg(vm, p, n));
    return v_ptrv(pyl_str_new(vm, p, n, false));
  };
  uint32_t i = 0;
  int64_t cuts = 0;
  while (i < s->len) {
    i = ws_skip_forward(s, i);
    if (i >= s->len) break;
    uint32_t st = i;
    if (maxsplit >= 0 && cuts >= maxsplit) {
      // CPython：余段只去前导空白，尾部空白保留（'a b   '.split(None,1) → ['a','b   ']）
      if (st < s->len)
        list_push(vm, out, mk(s->data + st, s->len - st));
      return;
    }
    i = ws_scan_token(s, i);
    list_push(vm, out, mk(s->data + st, i - st));
    cuts++;
  }
}
int64_t arg_maxsplit(VM& vm, uint32_t args_base, int nargs, int which) {
  if (nargs > which) return str_maxsplit_val(vm, ARG(which));
  return -1;
}
// split/rsplit 受限预置：只有给出 maxsplit 时结果上限才可估；仍钳到 64 槽，避免
// “大串 + 单字节 sep”按 s->len 估算造成巨量预留。maxsplit<0（不限）不预置。
static uint32_t split_reserve_hint(int64_t maxsplit) {
  if (maxsplit < 0) return 0;
  uint64_t n = (uint64_t)maxsplit + 1;
  return n > 64 ? 64 : (uint32_t)n;
}
static void rsplit_by_sep(VM& vm, List* out, Str* s, Str* sep, int64_t maxsplit) {
  // 从右切：逆序收集，达上限后头部余段入列，最后整体反转
  uint32_t hint = split_reserve_hint(maxsplit);
  List* rev = hint ? pyl_new_list_n(vm, hint) : pyl_new_list(vm); // 上限已知（≤64）：按上限内联
  int64_t end = (int64_t)s->len;
  int64_t cuts = 0;
  while (true) {
    if (maxsplit >= 0 && cuts >= maxsplit) {
      if (end >= 0)
        list_push(vm, rev, v_ptrv(pyl_str_new(vm, s->data, (uint32_t)end, false)));
      break;
    }
    int64_t found = -1;
    if (end >= (int64_t)sep->len)
      found = strfind::fastsearch(s->data, end, sep->data, (int64_t)sep->len,
                                  INT64_MAX, strfind::FAST_RSEARCH);
    if (found < 0) {
      list_push(vm, rev, v_ptrv(pyl_str_new(vm, s->data, (uint32_t)end, false)));
      break;
    }
    list_push(vm, rev, v_ptrv(pyl_str_new(vm, s->data + found + (int64_t)sep->len,
                                          (uint32_t)(end - found - (int64_t)sep->len), false)));
    end = found;
    cuts++;
  }
  for (int64_t i = (int64_t)rev->size - 1; i >= 0; i--) list_push(vm, out, rev->items[i]);
}
static void rsplit_ws(VM& vm, List* out, Str* s, int64_t maxsplit) {
  const bool ascii = (s->h.marked & GC_ASCII) != 0;
  auto mk = [&](const char* p, uint32_t n) -> Value {
    if (ascii) return v_ptrv(pyl_str_new_ascii(vm, p, n));
    if (n && (uint8_t)p[0] >= 0x80) return v_ptrv(pyl_str_new_nonascii_seg(vm, p, n));
    return v_ptrv(pyl_str_new(vm, p, n, false));
  };
  // 从右取 token（逆序收集，最后反转）；达到上限后余段 = s[0..en) 整体
  uint32_t hint = split_reserve_hint(maxsplit);
  List* toks = hint ? pyl_new_list_n(vm, hint) : pyl_new_list(vm); // 上限已知（≤64）：按上限内联
  uint32_t i = s->len;
  int64_t cuts = 0;
  while (i > 0) {
    i = ws_skip_backward(s->data, i);
    if (i == 0) break;
    uint32_t en = i;
    i = ws_scan_token_backward(s->data, i);
    if (maxsplit >= 0 && cuts == maxsplit) {
      list_push(vm, toks, mk(s->data, en));  // 头部余段
      break;
    }
    list_push(vm, toks, mk(s->data + i, en - i));
    cuts++;
  }
  for (int64_t k = (int64_t)toks->size - 1; k >= 0; k--) list_push(vm, out, toks->items[k]);
}
static Value m_str_split(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  const char* who = "split";
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "split() takes at most 2 arguments (%d given)", nargs - 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value sepv = MNARG(1) ? MARG(1) : VAL_UNDEF;
  Value maxv = MNARG(2) ? MARG(2) : VAL_UNDEF;
  Root<Value> lpsep(RootLocalTag{}, vm, sepv), lpmax(RootLocalTag{}, vm, maxv);
  str_kw_reject_other(vm, KW(), "sep", "maxsplit", who);
  Value kv = str_kw_get(vm, KW(), "sep");
  if (kv != VAL_UNDEF) {
    if (sepv != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "split() got multiple values for argument 'sep'");
    sepv = kv;
  }
  kv = str_kw_get(vm, KW(), "maxsplit");
  if (kv != VAL_UNDEF) {
    if (maxv != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "split() got multiple values for argument 'maxsplit'");
    maxv = kv;
  }
  Str* s = methods_as_str(vm, MSELF, "split");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (sepv != VAL_UNDEF && sepv != VAL_NONE) sep = methods_as_str(vm, sepv, "split");
  int64_t maxsplit = maxv != VAL_UNDEF ? str_maxsplit_val(vm, maxv) : -1;
  if (uint32_t hint = split_reserve_hint(maxsplit)) list_reserve(vm, out, hint);
  if (!sep || sep->len == 0) {
    if (sep && sep->len == 0) pyl_error(vm, EXC_VALUE, "empty separator");
    split_ws(vm, out, s, maxsplit);
    return v_ptrv(out);
  }
  split_by_sep(vm, out, s, sep, maxsplit);
  return v_ptrv(out);
}
static Value m_str_rsplit(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 3)
    pyl_error(vm, EXC_TYPE, "rsplit() takes at most 2 arguments (%d given)", nargs - 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value sepv = MNARG(1) ? MARG(1) : VAL_UNDEF;
  Value maxv = MNARG(2) ? MARG(2) : VAL_UNDEF;
  Root<Value> lpsep(RootLocalTag{}, vm, sepv), lpmax(RootLocalTag{}, vm, maxv);
  str_kw_reject_other(vm, KW(), "sep", "maxsplit", "rsplit");
  Value kv = str_kw_get(vm, KW(), "sep");
  if (kv != VAL_UNDEF) {
    if (sepv != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "rsplit() got multiple values for argument 'sep'");
    sepv = kv;
  }
  kv = str_kw_get(vm, KW(), "maxsplit");
  if (kv != VAL_UNDEF) {
    if (maxv != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "rsplit() got multiple values for argument 'maxsplit'");
    maxv = kv;
  }
  Str* s = methods_as_str(vm, MSELF, "rsplit");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (sepv != VAL_UNDEF && sepv != VAL_NONE) sep = methods_as_str(vm, sepv, "rsplit");
  int64_t maxsplit = maxv != VAL_UNDEF ? str_maxsplit_val(vm, maxv) : -1;
  if (uint32_t hint = split_reserve_hint(maxsplit)) list_reserve(vm, out, hint);
  if (!sep) { rsplit_ws(vm, out, s, maxsplit); return v_ptrv(out); }
  if (sep->len == 0) pyl_error(vm, EXC_VALUE, "empty separator");
  rsplit_by_sep(vm, out, s, sep, maxsplit);
  return v_ptrv(out);
}
static Value m_str_join(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "join");
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "join() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "join");
  Value seq = MARG(1);
  if (v_is_ptr(seq) && (v_ptr(seq)->tt == T_LIST || v_ptr(seq)->tt == T_TUPLE)) {
    uint32_t cnt = v_ptr(seq)->tt == T_LIST ? ((List*)v_ptr(seq))->size : ((Tuple*)v_ptr(seq))->len;
    if (cnt == 0)
      return v_ptrv(pyl_str_new(vm, "", 0, false));
    if (cnt == 1) {
      Value only = v_ptr(seq)->tt == T_LIST ? ((List*)v_ptr(seq))->items[0] : ((Tuple*)v_ptr(seq))->items[0];
      if (v_is_ptr(only) && v_ptr(only)->tt == T_STR)
        return only; // CPython：单元素精确 str 原样返回
    }
  }
  Root<Str> ps(vm, methods_as_str(vm, MSELF, "join"));
  Root<List> parts(vm, pyl_new_list(vm));
  uint64_t total = 0;
  bool all_ascii = (ps->h.marked & GC_ASCII) != 0;
  // 快路径：list/tuple 且元素全是 str——一遍累加总长后定长直建（免物化 list 与 StrBuf 临时块）
  bool fast = false;
  if (v_is_ptr(seq) && (v_ptr(seq)->tt == T_LIST || v_ptr(seq)->tt == T_TUPLE)) {
    GCObject* so = v_ptr(seq);
    Value* items = so->tt == T_LIST ? ((List*)so)->items : ((Tuple*)so)->items;
    uint32_t count = so->tt == T_LIST ? ((List*)so)->size : ((Tuple*)so)->len;
    fast = true;
    for (uint32_t i = 0; i < count; i++) {
      if (!(v_is_ptr(items[i]) && v_ptr(items[i])->tt == T_STR)) {
        fast = false;
        break;
      }
      Str* piece = (Str*)v_ptr(items[i]);
      if (i && ps->len) total += ps->len;
      total += piece->len;
      all_ascii = all_ascii && (piece->h.marked & GC_ASCII) != 0;
    }
  }
  if (!fast) {
    // 通用路径：任意可迭代 / str 子类实例。先物化片段（迭代器可重入，双根保护），再定长直建
    IterGuard ig(vm, MARG(1));  // L3：迭代器+元素双根
    Value out;
    bool first = true;
    total = 0;
    while (true) {
      if (!ig.next(&out)) break;
      bool is_str = v_is_ptr(out) &&
                    (v_ptr(out)->tt == T_STR ||
                     (v_ptr(out)->tt == T_INSTANCE &&
                      ((Instance*)v_ptr(out))->type->payload_kind == PK_STR));
      if (!is_str)
        pyl_error(vm, EXC_TYPE, "sequence item %u: expected str instance, %s found",
                  parts->size, pyl_type_name(vm, out));
      Str* piece = pyl_strvalue(vm, out);
      list_push(vm, parts, v_ptrv(piece));
      if (!first && ps->len) total += ps->len;
      first = false;
      total += piece->len;
      all_ascii = all_ascii && (piece->h.marked & GC_ASCII) != 0;
    }
  }
  if (total > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "join result too large");
  // 顺手填值：结果的码点数 = 各段码点数之和 + 分隔符码点数 × 段数-1（非 ASCII 时各段的槽顺带算好）
  uint64_t cps = 0;
  if (!all_ascii) {
    uint32_t count, sep_times;
    if (fast) {
      GCObject* so = v_ptr(MARG(1));
      count = so->tt == T_LIST ? ((List*)so)->size : ((Tuple*)so)->len;
      Value* items = so->tt == T_LIST ? ((List*)so)->items : ((Tuple*)so)->items;
      for (uint32_t i = 0; i < count; i++) cps += pyl_str_cplen_vm(vm, (Str*)v_ptr(items[i]));
    } else {
      count = parts->size;
      for (uint32_t i = 0; i < parts->size; i++) cps += pyl_str_cplen_vm(vm, (Str*)v_ptr(parts->items[i]));
    }
    sep_times = count ? count - 1 : 0;
    cps += (uint64_t)pyl_str_cplen_vm(vm, (Str*)v_ptr(ps.value())) * sep_times;
  }
  Str* res = pyl_str_alloc(vm, (uint32_t)total, !all_ascii);
  char* d = res->data;
  if (fast) {
    // 分配不产 safepoint；仍按栈槽重取容器，与"可重入后重取"同一纪律。此后纯拷贝，无重入点
    GCObject* so = v_ptr(MARG(1));
    Value* items = so->tt == T_LIST ? ((List*)so)->items : ((Tuple*)so)->items;
    uint32_t count = so->tt == T_LIST ? ((List*)so)->size : ((Tuple*)so)->len;
    for (uint32_t i = 0; i < count; i++) {
      Str* piece = (Str*)v_ptr(items[i]);
      if (i && ps->len) {
        memcpy(d, ps->data, ps->len);
        d += ps->len;
      }
      memcpy(d, piece->data, piece->len);
      d += piece->len;
    }
  } else {
    for (uint32_t i = 0; i < parts->size; i++) {
      Str* piece = (Str*)v_ptr(parts->items[i]);
      if (i && ps->len) {
        memcpy(d, ps->data, ps->len);
        d += ps->len;
      }
      memcpy(d, piece->data, piece->len);
      d += piece->len;
    }
  }
  bool ascii = all_ascii || str_bytes_are_ascii(res->data, (uint32_t)total);
  return v_ptrv(pyl_str_finalize(vm, res, (uint32_t)total, ascii, (uint32_t)cps));
}
// 行边界候选扫描：所有 splitlines 边界字节都 <= 0x1e（其余控制字节在下面标量复核）。
// SSE2 用无符号饱和减法一次筛 16B：max(v - 0x1e, 0) == 0 ⇔ v <= 0x1e。
static inline uint32_t splitlines_next_candidate(const char* d, uint32_t i, uint32_t n) {
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
  const __m128i lim = _mm_set1_epi8(0x1e);
  const __m128i zero = _mm_setzero_si128();
  while (i + 16 <= n) {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(d + i));
    __m128i z = _mm_subs_epu8(v, lim);
    uint32_t mask = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(z, zero));
    if (mask)
      return i + (uint32_t)__builtin_ctz(mask);
    i += 16;
  }
#endif
  while (i < n) {
    if ((unsigned char)d[i] <= 0x1e)
      return i;
    i++;
  }
  return n;
}
static inline bool splitline_is_boundary(char c) {
  return c == '\n' || c == '\r' || c == '\v' || c == '\f' ||
         c == 0x1c || c == 0x1d || c == 0x1e;
}
static Value m_str_splitlines(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 2)
    pyl_error(vm, EXC_TYPE, "splitlines() takes at most 1 argument (%d given)", nargs - 1);
  if (nargs == 1 && (!kw || !kw->elive)) {
    Str* s0 = methods_as_str(vm, MSELF, "splitlines");
    if (s0->h.marked & GC_ASCII) {
      Root<Str> ps(vm, s0);
      Root<List> out(vm, pyl_new_list(vm));
      const char* d = ps->data;
      uint32_t n = ps->len, start = 0, i = 0;
      while (i < n) {
        i = splitlines_next_candidate(d, i, n);
        if (i >= n) break;
        char c = d[i];
        bool boundary = splitline_is_boundary(c);
        if (!boundary) { i++; continue; }
        uint32_t end = i, next = i + 1;
        if (c == '\r' && next < n && d[next] == '\n') next++;
        uint32_t ln = end - start;
        Str* ls = nullptr;
        if (ln > 64) {
          ls = pyl_str_alloc(vm, ln, false);
          d = ps->data;
          memcpy(ls->data, d + start, ln);
          ls = pyl_str_finalize(vm, ls, ln, true);
        } else {
          ls = pyl_str_new_ascii(vm, d + start, ln);
          d = ps->data;
        }
        list_push(vm, out, v_ptrv(ls));
        d = ps->data;
        start = next;
        i = next;
      }
      if (start < ps->len) {
        uint32_t ln = ps->len - start;
        Str* ls = nullptr;
        if (ln > 64) {
          ls = pyl_str_alloc(vm, ln, false);
          memcpy(ls->data, ps->data + start, ln);
          ls = pyl_str_finalize(vm, ls, ln, true);
        } else {
          ls = pyl_str_new_ascii(vm, ps->data + start, ln);
        }
        list_push(vm, out, v_ptrv(ls));
      }
      return out.value();
    }
  }
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value keepv = MNARG(1) ? MARG(1) : VAL_UNDEF;
  Root<Value> lpkeep(RootLocalTag{}, vm, keepv);
  str_kw_reject_other(vm, KW(), "keepends", nullptr, "splitlines");
  Value kv = str_kw_get(vm, KW(), "keepends");
  if (kv != VAL_UNDEF) {
    if (keepv != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "splitlines() got multiple values for argument 'keepends'");
    keepv = kv;
  }
  Root<Str> ps(vm, methods_as_str(vm, MSELF, "splitlines"));
  bool keep = keepv != VAL_UNDEF && pyl_truthy(vm, keepv);
  Root<List> out(vm, pyl_new_list(vm));
  if (ps->h.marked & GC_ASCII) { // 纯 ASCII 快路径：字节扫描 + 免 ASCII 复扫
    const char* d = ps->data;
    uint32_t n = ps->len, start = 0, i = 0;
    while (i < n) {
      i = splitlines_next_candidate(d, i, n);
      if (i >= n) break;
      char c = d[i];
      bool boundary = splitline_is_boundary(c);
      if (!boundary) { i++; continue; }
      uint32_t end = i, next = i + 1;
      if (c == '\r' && next < n && d[next] == '\n') next++;
      if (keep) {
        uint32_t tot = (end - start) + (next - i);
        Str* ln = pyl_str_alloc(vm, tot, false);
        if (end > start) memcpy(ln->data, d + start, end - start);
        memcpy(ln->data + (end - start), d + i, next - i);
        list_push(vm, out, v_ptrv(pyl_str_finalize(vm, ln, tot, true)));
      } else {
        list_push(vm, out, v_ptrv(pyl_str_new_ascii(vm, d + start, end - start)));
      }
      start = next;
      i = next;
      d = ps->data; // list_push 分配不触发 GC，但保持与根槽一致的稳健写法
    }
    if (start < ps->len)
      list_push(vm, out, v_ptrv(pyl_str_new_ascii(vm, ps->data + start, ps->len - start)));
    return out.value();
  }
  uint32_t start = 0, i = 0;
  while (i < ps->len) {
    uint32_t adv = 1;
    uint32_t cp = pyl_utf8_get((const uint8_t*)ps->data + i, ps->len - i, &adv);
    if (adv == 0) adv = 1;
    const bool boundary = cp == '\n' || cp == '\r' || cp == 0x0B || cp == 0x0C ||
                          cp == 0x1C || cp == 0x1D || cp == 0x1E || cp == 0x85 ||
                          cp == 0x2028 || cp == 0x2029;
    if (!boundary) { i += adv; continue; }
    uint32_t end = i;
    uint32_t next = i + adv;
    if (cp == '\r' && next < ps->len && ps->data[next] == '\n') next++;
    if (keep) {
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);
      sb.put(vm, ps->data + start, end - start);
      sb.put(vm, ps->data + i, next - i);  // 原行终止符（CRLF 两字节）
      list_push(vm, out, v_ptrv(sb.finish(vm, false)));
    } else {
      list_push(vm, out, v_ptrv(pyl_str_new(vm, ps->data + start, end - start, false)));
    }
    start = next;
    i = next;
  }
  if (start < ps->len)
    list_push(vm, out, v_ptrv(pyl_str_new(vm, ps->data + start, ps->len - start, false)));
  return out.value();
}
static Value m_str_replace(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(2, "replace");
  if (nargs > 4) pyl_error(vm, EXC_TYPE, "replace() takes at most 3 arguments (%d given)", nargs - 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  str_kw_reject_other(vm, KW(), "count", nullptr, "replace");
  Value countv = MNARG(3) ? MARG(3) : VAL_UNDEF;
  Root<Value> lpcount(RootLocalTag{}, vm, countv);
  Value kv = str_kw_get(vm, KW(), "count");
  if (kv != VAL_UNDEF) {
    if (countv != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "replace() got multiple values for argument 'count'");
    countv = kv;
  }
  Str* s = methods_as_str(vm, MSELF, "replace");
  Str* from = methods_as_str(vm, MARG(1), "replace");
  Str* to = methods_as_str(vm, MARG(2), "replace");
  int64_t count = -1;
  if (countv != VAL_UNDEF) {
    if (!v_as_int64(vm, countv, &count)) pyl_error(vm, EXC_TYPE, "replace count must be int");
  }
  // 🔴 引擎有意分歧：空 from 返回原串，不随 CPython 的"每个码点边界（含两端）插 to"（'abc'.replace('','X')='XaXbXcX'）
  if (from->len == 0) return v_ptrv(s);
  int64_t maxcount = count < 0 ? INT64_MAX : count;
  if (maxcount <= 0) return v_ptrv(s);
  // 单遍收集匹配（FAST_SEARCH 走 SIMD find_substr；旧版先 FAST_COUNT 对 m<6 落字节级
  // default_find，CJK 3 字节针与文本字节高频重叠导致逐字节退化，再逐匹配重扫）。
  std::vector<int64_t> pos;
  {
    const int64_t slen = (int64_t)s->len, flen = (int64_t)from->len;
    int64_t start = 0;
    while (start + flen <= slen && (int64_t)pos.size() < maxcount) {
      int64_t hit = strfind::fastsearch(s->data + start, slen - start, from->data, flen, INT64_MAX,
                                        strfind::FAST_SEARCH);
      if (hit < 0) break;
      int64_t at = start + hit;
      pos.push_back(at);
      start = at + flen;
    }
  }
  if (pos.empty()) return v_ptrv(s);
  // 最终长度 = len + matches*(to_len-from_len)：一次定长直建（ASCII/非 ASCII 同一路径，免 StrBuf）。
  const int64_t delta = (int64_t)to->len - (int64_t)from->len;
  __int128 total128 = (__int128)s->len + (__int128)pos.size() * (__int128)delta;
  if (total128 < 0 || total128 > 0x7FFFFFFF)
    pyl_error(vm, EXC_OVERFLOW, "replace result too large");
  const uint32_t total = (uint32_t)total128;
  const bool out_ascii_known = (s->h.marked & GC_ASCII) && (to->h.marked & GC_ASCII);
  Str* out = pyl_str_alloc(vm, total, !out_ascii_known);
  uint32_t w = 0, prev = 0;
  for (int64_t at : pos) {
    const uint32_t a = (uint32_t)at;
    if (a > prev) {
      memcpy(out->data + w, s->data + prev, a - prev);
      w += a - prev;
    }
    if (to->len) {
      memcpy(out->data + w, to->data, to->len);
      w += to->len;
    }
    prev = a + from->len;
  }
  if (prev < s->len) {
    memcpy(out->data + w, s->data + prev, s->len - prev);
    w += s->len - prev;
  }
  const bool ascii = out_ascii_known || str_bytes_are_ascii(out->data, w);
  return v_ptrv(pyl_str_finalize(vm, out, w, ascii, 0));
}
// ---- find 族支撑：str 码点单位 + start/end 生效 ----
// 容错步进：与 pyl_str_cplen_vm 共用 pyl_utf8_decode_tolerant 口径（非法/截断 1 字节；越界前导也 1），
// 保证 insert_boundaries/find 的码点计数与步进一致，不会越过串尾。
static uint32_t sf_utf8_step(const char* p, const char* end) {
  uint32_t adv = 1;
  if (p >= end) return 1;
  (void)pyl_utf8_get((const uint8_t*)p, (uint32_t)(end - p), &adv);
  return adv ? adv : 1;
}
// 码点下标 → 字节偏移（cps 已钳位 ≤ 剩余码点数；from 为起始字节位）
static uint32_t sf_cp_to_byte(Str* s, uint32_t from, int64_t cps) {
  uint32_t bo = from;
  const char* e = s->data + s->len;
  while (cps > 0 && bo < s->len) { bo += sf_utf8_step(s->data + bo, e); cps--; }
  return bo;
}
// 字节区间内码点数：按容错解码步进（与 len/index/find 码点口径一致，非法序列不再按续字节粗判）
static int64_t sf_count_cp(const char* p, const char* e) {
  int64_t cps = 0;
  while (p < e) {
    p += sf_utf8_step(p, e);
    cps++;
  }
  return cps;
}
// insert_boundaries 核心：每个码点边界（含两端，共 cps+1 槽）插 to，count 限插点数（负=全插、0=原串返回）。
static Value str_insert_boundaries(VM& vm, Str* s, Str* to, int64_t count) {
  int64_t maxc = count < 0 ? INT64_MAX : count;
  if (maxc <= 0 || to->len == 0) return v_ptrv(s);
  int64_t cps = pyl_str_cplen_vm(vm, s);
  if (maxc > cps + 1) maxc = cps + 1;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3：多路径出口自动摘登记
  sb.put(vm, to->data, to->len);  // 头边界（槽 0；maxc>=1 已保证）
  if (s->h.marked & GC_STR_SIDE) {
    if (const uint32_t* offs = pyl_str_pos_offsets(vm, s)) {
      for (int64_t i = 0; i < cps; i++) {  // 码点 i 之后的槽 = i+1
        uint32_t b0 = offs[(uint32_t)i], b1 = offs[(uint32_t)i + 1];
        sb.put(vm, s->data + b0, b1 - b0);
        if (i + 2 <= maxc) sb.put(vm, to->data, to->len);
      }
      return v_ptrv(sb.finish(vm, false));
    }
  }
  uint32_t bo = 0;
  const char* e = s->data + s->len;
  for (int64_t i = 0; i < cps; i++) {  // 码点 i 之后的槽 = i+1
    uint32_t step = sf_utf8_step(s->data + bo, e);
    sb.put(vm, s->data + bo, step);
    bo += step;
    if (i + 2 <= maxc) sb.put(vm, to->data, to->len);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_insert_boundaries(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "insert_boundaries");
  Str* s = methods_as_str(vm, MSELF, "insert_boundaries");
  Str* to = methods_as_str(vm, MARG(1), "insert_boundaries");
  int64_t count = -1;
  if (MNARG(2) && !v_as_int64(vm, MARG(2), &count))
    pyl_error(vm, EXC_TYPE, "insert_boundaries: count must be int");
  return str_insert_boundaries(vm, s, to, count);
}
// find 族 start/end 取参 + 切片钳位（n=主单位长度：str 码点 / bytes 字节）
void find_window_args(VM& vm, uint32_t args_base, int nargs, int64_t n,
                      const char* who, int64_t* st, int64_t* en) {
  if (nargs > 4)
    pyl_error(vm, EXC_TYPE, "%s expected at most 3 arguments, got %d", who, nargs - 1);
  int64_t s0 = 0, e0 = n;
  if (MNARG(2)) {
    if (!v_as_int64(vm, MARG(2), &s0)) pyl_error(vm, EXC_TYPE, "%s: start must be int", who);
  }
  if (MNARG(3)) {
    if (!v_as_int64(vm, MARG(3), &e0)) pyl_error(vm, EXC_TYPE, "%s: end must be int", who);
  }
  if (s0 < 0) s0 += n;
  if (e0 < 0) e0 += n;
  if (s0 < 0) s0 = 0;
  if (e0 < 0) e0 = 0;
  if (e0 > n) e0 = n;
  *st = s0; *en = e0;
}
// find 族 / startswith 族窗口取参 + 码点→字节区间（启用侧表的串直接查 cplen/offs，O(1)）。
static void find_window(Str* s, VM& vm, uint32_t args_base, int nargs, const char* who,
                        bool whole_ok, int64_t* st, int64_t* en, uint32_t* bs, uint32_t* be) {
  *st = 0; *en = 0; *bs = 0; *be = s->len;
  if (whole_ok && !MNARG(2) && !MNARG(3)) return;
  const uint32_t* offs = nullptr;
  if (s->h.marked & GC_STR_SIDE) offs = pyl_str_pos_offsets(vm, s);
  int64_t cplen = (int64_t)pyl_str_cplen_vm(vm, s);
  find_window_args(vm, args_base, nargs, cplen, who, st, en);
  if (s->h.marked & GC_ASCII) {  // 纯 ASCII：码点下标==字节偏移，免 sf_cp_to_byte 从 0 重扫（否则 find(sub, 递增 start) 退化为 O(n²)）
    int64_t stc = *st > cplen ? cplen : *st;
    int64_t enc = *en > cplen ? cplen : *en;
    *bs = (uint32_t)stc;
    *be = (*en >= *st) ? (uint32_t)enc : *bs;
    return;
  }
  if (offs) {
    int64_t stc = *st > cplen ? cplen : *st;
    int64_t enc = *en > cplen ? cplen : *en;
    *bs = offs[(uint32_t)stc];
    *be = (*en >= *st) ? offs[(uint32_t)enc] : *bs;
  } else {
    int64_t stc = *st > cplen ? cplen : *st;
    int64_t enc = *en > cplen ? cplen : *en;
    *bs = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)stc);
    *be = (*en >= *st) ? pyl_str_cp_to_byte_vm(vm, s, (uint32_t)enc) : *bs;
  }
}
// startswith/endswith：接受 str 或 tuple（任一命中即真）
static bool str_prefix_match_w(Str* s, Value arg, bool front, int64_t st, int64_t en,
                               uint32_t bs, uint32_t be) {
  if (en < st) return false;
  if (!(v_is_ptr(arg) && v_ptr(arg)->tt == T_STR)) return false;
  Str* p = (Str*)v_ptr(arg);
  if ((int64_t)p->len > (int64_t)(be - bs)) return false;
  return front ? memcmp(s->data + bs, p->data, p->len) == 0
               : memcmp(s->data + be - p->len, p->data, p->len) == 0;
}
static Value m_str_startswith(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "startswith");
  str_no_kw(vm, kw, "startswith");
  Str* s = methods_as_str(vm, MSELF, "startswith");
  Value a = MARG(1);
  if (nargs == 2 && v_is_ptr(a) && v_ptr(a)->tt == T_STR) {
    Str* p = (Str*)v_ptr(a);
    return (p->len <= s->len && pyl_bytes_prefix_equal(s->data, p->data, p->len)) ? VAL_TRUE : VAL_FALSE;
  }
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "startswith", true, &st, &en, &bs, &be);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++) {
      methods_as_str(vm, tp->items[i], "startswith");
      if (str_prefix_match_w(s, tp->items[i], true, st, en, bs, be)) return VAL_TRUE;
    }
    return VAL_FALSE;
  }
  methods_as_str(vm, a, "startswith");  // 非 str 且非 tuple → TypeError
  return str_prefix_match_w(s, a, true, st, en, bs, be) ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_endswith(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "endswith");
  str_no_kw(vm, kw, "endswith");
  Str* s = methods_as_str(vm, MSELF, "endswith");
  Value a = MARG(1);
  if (nargs == 2 && v_is_ptr(a) && v_ptr(a)->tt == T_STR) {
    Str* p = (Str*)v_ptr(a);
    return (p->len <= s->len && pyl_bytes_prefix_equal(s->data + s->len - p->len, p->data, p->len)) ? VAL_TRUE : VAL_FALSE;
  }
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "endswith", true, &st, &en, &bs, &be);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++) {
      methods_as_str(vm, tp->items[i], "endswith");
      if (str_prefix_match_w(s, tp->items[i], false, st, en, bs, be)) return VAL_TRUE;
    }
    return VAL_FALSE;
  }
  methods_as_str(vm, a, "endswith");
  return str_prefix_match_w(s, a, false, st, en, bs, be) ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_removeprefix(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "removeprefix");
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "removeprefix() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "removeprefix");
  Str* s = methods_as_str(vm, MSELF, "removeprefix");
  Str* p = methods_as_str(vm, MARG(1), "removeprefix");
  if (p->len <= s->len && pyl_bytes_prefix_equal(s->data, p->data, p->len))
    return v_ptrv(pyl_str_new(vm, s->data + p->len, s->len - p->len, false));
  return v_ptrv(s);
}
static Value m_str_removesuffix(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "removesuffix");
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "removesuffix() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "removesuffix");
  Str* s = methods_as_str(vm, MSELF, "removesuffix");
  Str* p = methods_as_str(vm, MARG(1), "removesuffix");
  if (p->len <= s->len && pyl_bytes_prefix_equal(s->data + s->len - p->len, p->data, p->len))
    return v_ptrv(pyl_str_new(vm, s->data, s->len - p->len, false));
  return v_ptrv(s);
}
// partition/rpartition 公共体（u32_partition_impl 同型参数化）：rev=true 自右向左找分隔符
static Value str_partition_impl(VM& vm, uint32_t args_base, int nargs, bool rev) {
  const char* who = rev ? "rpartition" : "partition";
  MNEED(1, who);
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "%s() takes exactly one argument (%d given)", who, nargs - 1);
  Str* s = methods_as_str(vm, MSELF, who);
  Str* sep = methods_as_str(vm, MARG(1), who);
  if (sep->len == 0) pyl_error(vm, EXC_VALUE, "empty separator");
  int64_t found = strfind::fastsearch(s->data, (int64_t)s->len, sep->data,
                                      (int64_t)sep->len, INT64_MAX,
                                      rev ? strfind::FAST_RSEARCH : strfind::FAST_SEARCH);
  const char* a = "";  // 空段基址（pyl_str_new(vm, "", 0) 同型）
  const char* b = "";
  const char* c = "";
  uint32_t an = 0, bn = 0, cn = 0;
  if (found < 0) {
    if (rev) { c = s->data; cn = s->len; } else { a = s->data; an = s->len; }
  } else {
    a = s->data; an = (uint32_t)found;
    b = sep->data; bn = sep->len;
    c = s->data + found + sep->len; cn = s->len - (uint32_t)found - sep->len;
  }
  // 构造窗：三 fresh 切片互为无根窗（后建者分配点可收先建者）
  Value parts[3] = {v_ptrv(pyl_str_new(vm, a, an, false)),
                    v_ptrv(pyl_str_new(vm, b, bn, false)),
                    v_ptrv(pyl_str_new(vm, c, cn, false))};
  return v_ptrv(pyl_new_tuple(vm, parts, 3));
}
static Value m_str_partition(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "partition");
  return str_partition_impl(vm, args_base, nargs, false);
}
static Value m_str_rpartition(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "rpartition");
  return str_partition_impl(vm, args_base, nargs, true);
}
// 填充对齐家族
static Value m_str_zfill(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "zfill");
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "zfill() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "zfill");
  Str* s = methods_as_str(vm, MSELF, "zfill");
  int64_t w;
  if (!v_as_int64(vm, MARG(1), &w)) pyl_error(vm, EXC_TYPE, "zfill width must be int");
  s = (Str*)v_ptr(MSELF);
  uint32_t cplen = pyl_str_cplen_vm(vm, s);
  if (w <= (int64_t)cplen) return v_ptrv(s);
  if (w > (1 << 24)) pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
  uint32_t pad = (uint32_t)(w - (int64_t)cplen);
  uint32_t out_len = s->len + pad;
  const bool ascii = (s->h.marked & GC_ASCII) != 0;
  Str* out = pyl_str_alloc(vm, out_len, !ascii);
  s = (Str*)v_ptr(MSELF);
  bool neg = s->len > 0 && (s->data[0] == '-' || s->data[0] == '+');
  char* dst = out->data;
  if (neg) *dst++ = s->data[0];
  memset(dst, '0', pad);
  dst += pad;
  uint32_t tail = s->len - (neg ? 1u : 0u);
  if (tail) memcpy(dst, s->data + (neg ? 1u : 0u), tail);
  return v_ptrv(pyl_str_finalize(vm, out, out_len, ascii, ascii ? 0u : (uint32_t)w));
}
static Value just_impl(VM& vm, uint32_t args_base, int nargs, int mode) {
  MNEED(1, mode == 0 ? "ljust" : mode == 1 ? "rjust" : "center");
  if (nargs > 3)
    pyl_error(vm, EXC_TYPE, "%s expected at most 2 arguments, got %d",
              mode == 0 ? "ljust" : mode == 1 ? "rjust" : "center", nargs - 1);
  // mode: 0 ljust（右补）1 rjust（左补）2 center
  Str* s = methods_as_str(vm, MSELF, "ljust");
  int64_t w;
  if (!v_as_int64(vm, MARG(1), &w)) pyl_error(vm, EXC_TYPE, "width must be int");
  s = (Str*)v_ptr(MSELF);
  char fillbuf[4] = {' ', 0, 0, 0};
  uint32_t filln = 1;
  bool fill_ascii = true;
  if (MNARG(2)) {
    Str* f = methods_as_str(vm, MARG(2), "ljust");
    if (pyl_str_cplen_vm(vm, f) != 1)
      pyl_error(vm, EXC_TYPE, "The fill character must be exactly one character long");
    filln = f->len;
    fill_ascii = (f->h.marked & GC_ASCII) != 0;
    if (filln <= 4) memcpy(fillbuf, f->data, filln);
  }
  (void)nargs;
  uint32_t cplen = pyl_str_cplen_vm(vm, s);
  if (w <= (int64_t)cplen) return v_ptrv(s);
  if (w > (1 << 24)) pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
  uint32_t pad = (uint32_t)(w - (int64_t)cplen);
  uint64_t out_len64 = (uint64_t)s->len + (uint64_t)pad * (uint64_t)filln;
  if (out_len64 > 0x3FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "string too large");
  uint32_t out_len = (uint32_t)out_len64;
  const bool ascii = ((s->h.marked & GC_ASCII) != 0) && fill_ascii;
  Str* out = pyl_str_alloc(vm, out_len, !ascii);
  s = (Str*)v_ptr(MSELF);
  char* dst = out->data;
  auto write_fill = [&](char* p, uint32_t cnt) {
    if (cnt == 0) return;
    if (filln == 1) {
      memset(p, (unsigned char)fillbuf[0], cnt);
    } else {
      for (uint32_t i = 0; i < cnt; i++) {
        memcpy(p, fillbuf, filln);
        p += filln;
      }
    }
  };
  if (mode == 0) {
    if (s->len) memcpy(dst, s->data, s->len);
    write_fill(dst + s->len, pad);
  } else if (mode == 1) {
    write_fill(dst, pad);
    if (s->len) memcpy(dst + (size_t)pad * filln, s->data, s->len);
  } else {
    uint32_t left = pad / 2 + (pad & (uint32_t)w & 1u);
    uint32_t right = pad - left;
    write_fill(dst, left);
    char* mid = dst + (size_t)left * filln;
    if (s->len) memcpy(mid, s->data, s->len);
    write_fill(mid + s->len, right);
  }
  return v_ptrv(pyl_str_finalize(vm, out, out_len, ascii, ascii ? 0u : (uint32_t)w));
}
static Value m_str_ljust(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "ljust");
  return just_impl(vm, args_base, nargs, 0);
}
static Value m_str_rjust(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "rjust");
  return just_impl(vm, args_base, nargs, 1);
}
static Value m_str_center(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "center");
  return just_impl(vm, args_base, nargs, 2);
}
// 大小写变换与判定（ASCII 语义；非 ASCII 字节原样）
static Value m_str_title(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "title");
  Str* s = methods_as_str(vm, MSELF, "title");   // 无则 upper
  if (s->h.marked & GC_ASCII) return v_ptrv(str_map_case_ascii(vm, s, 2));
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  const char* p = s->data;
  const char* e = p + s->len;
  bool prev_cased = false;
  while (p < e) {
    uint32_t adv;
    uint32_t cp = uc_dec(p, e, &adv);
    if (pyl_uni_case_cased(cp)) {
      if (prev_cased)
        case_put_lower_ctx(vm, sb, cp, p, adv, e, true);
      else
        case_put(vm, sb, cp, 2);
      prev_cased = true;
    } else {
      char b[4];
      uint32_t n = pyl_utf8_enc(b, cp);
      sb.put(vm, b, n);
      prev_cased = false;
    }
    p += adv;
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_capitalize(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "capitalize");
  Str* s = methods_as_str(vm, MSELF, "capitalize");
  if (s->len == 0) return v_ptrv(pyl_str_new(vm, "", 0, false));
  if (s->h.marked & GC_ASCII) return v_ptrv(str_map_case_ascii(vm, s, 3));
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  const char* p = s->data;
  const char* e = p + s->len;
  bool first = true;
  bool prev_cased = false;
  while (p < e) {
    uint32_t adv;
    uint32_t cp = uc_dec(p, e, &adv);
    if (first)
      case_put(vm, sb, cp, 2);   // 首字符 titlecase（CPython 语义）
    else
      case_put_lower_ctx(vm, sb, cp, p, adv, e, prev_cased);
    if (!(cp >= 0x300 && cp <= 0x36F)) prev_cased = pyl_uni_case_cased(cp);
    first = false;
    p += adv;
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_swapcase(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "swapcase");
  Str* s = methods_as_str(vm, MSELF, "swapcase");
  if (s->h.marked & GC_ASCII) return v_ptrv(str_map_case_ascii(vm, s, 4));
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  const char* p = s->data;
  const char* e = p + s->len;
  bool prev_cased = false;
  while (p < e) {
    uint32_t adv;
    uint32_t cp = uc_dec(p, e, &adv);
    if (pyl_uni_case_isupper(cp))
      case_put_lower_ctx(vm, sb, cp, p, adv, e, prev_cased);   // Σ final 语境同
    else if (pyl_uni_case_istitle(cp)) {   // Lt（ǅ 等）：swap 语义保持原样
      char b[4];
      uint32_t n = pyl_utf8_enc(b, cp);
      sb.put(vm, b, n);
    } else if (pyl_uni_case_cased(cp)) {
      case_put(vm, sb, cp, 0);
    } else {
      char b[4];
      uint32_t n = pyl_utf8_enc(b, cp);
      sb.put(vm, b, n);
    }
    if (!(cp >= 0x300 && cp <= 0x36F)) prev_cased = pyl_uni_case_cased(cp);
    p += adv;
  }
  return v_ptrv(sb.finish(vm, false));
}
// is* 判定
static Value m_str_isXX(VM& vm, uint32_t args_base, int nargs, Dict*, int which) {
  if (nargs != 1) {
    static const char* const names[] = {"isdigit", "isalpha", "isalnum", "isspace",
                                        "isupper", "islower", "istitle", "istitle"};
    int idx = (which >= 0 && which <= 7) ? which : 0;
    pyl_error(vm, EXC_TYPE, "%s() takes no arguments (%d given)", names[idx], nargs - 1);
  }
  Str* s = methods_as_str(vm, MSELF, "isdigit");
  if (s->len == 0) return VAL_FALSE;
  if (which >= 4 && (s->h.marked & GC_ASCII)) { // isupper/islower/istitle：ASCII 按字节查表，判定同下
    bool any_cased = false, any_up = false, any_low = false, ok = true, prev_cased = false;
    const uint8_t* p = (const uint8_t*)s->data;
    for (uint32_t i = 0; i < s->len && ok; i++) {
      uint8_t c = p[i];
      bool up = ascii_tabs.isupper[c];
      bool low = ascii_tabs.islower[c];
      bool cased = ascii_tabs.cased[c];
      if (cased) any_cased = true;
      if (up) any_up = true;
      if (low) any_low = true;
      if (which == 4) ok = !low;
      else if (which == 5) ok = !up;
      else if (cased) { // istitle：词首 upper，词内 lower（ASCII 无 Lt）
        ok = prev_cased ? low : up;
        prev_cased = true;
      } else {
        prev_cased = false;
      }
    }
    if (!any_cased) return VAL_FALSE;
    if (which == 4 && !any_up) return VAL_FALSE;
    if (which == 5 && !any_low) return VAL_FALSE;
    return ok ? VAL_TRUE : VAL_FALSE;
  }
  if (which >= 4) {   // 4=isupper 5=islower 7=istitle：码点级
    bool any_cased = false, any_up = false, any_low = false, ok = true;
    const char* p = s->data;
    const char* e = p + s->len;
    bool prev_cased = false;
    while (p < e && ok) {
      uint32_t adv;
      uint32_t cp = uc_dec(p, e, &adv);
      bool up = pyl_uni_case_isupper(cp);
      bool low = pyl_uni_case_islower(cp);
      bool cased = pyl_uni_case_cased(cp);
      if (cased) any_cased = true;
      if (up) any_up = true;
      if (low) any_low = true;
      if (which == 4) ok = !low;                       // 不得出现小写
      else if (which == 5) ok = !up;                   // 不得出现大写
      else {                                           // istitle：词首 upper/Lt，词内 lower
        if (cased) {
          bool head = (up || pyl_uni_case_istitle(cp));
          ok = prev_cased ? low : head;
          prev_cased = true;
        } else {
          prev_cased = false;
        }
      }
      p += adv;
    }
    if (!any_cased) return VAL_FALSE;  // 无大小写字符 → False
    if (which == 4 && !any_up) return VAL_FALSE;   // 仅 Lt 等无 Lu：isupper False
    if (which == 5 && !any_low) return VAL_FALSE;
    return ok ? VAL_TRUE : VAL_FALSE;
  }
  if (which <= 3 && s->len >= 16) {
    switch (which) {
      case 0: return ::pyl::simd::ascii_all_digits(s->data, s->len) ? VAL_TRUE : VAL_FALSE;
      case 1: return ::pyl::simd::ascii_all_alpha(s->data, s->len) ? VAL_TRUE : VAL_FALSE;
      case 2: return ::pyl::simd::ascii_all_alnum(s->data, s->len) ? VAL_TRUE : VAL_FALSE;
      case 3: return ::pyl::simd::ascii_all_space(s->data, s->len) ? VAL_TRUE : VAL_FALSE;
      default: break;
    }
  }
  bool ok = true;
  for (uint32_t i = 0; i < s->len && ok; i++) {
    unsigned char c = (unsigned char)s->data[i];
    bool dig = c >= '0' && c <= '9';
    bool low = c >= 'a' && c <= 'z';
    bool up = c >= 'A' && c <= 'Z';
    bool alpha = low || up;
    bool ws = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    switch (which) {
      case 0: ok = dig; break;           // isdigit
      case 1: ok = alpha; break;         // isalpha
      case 2: ok = dig || alpha; break;  // isalnum
      case 3: ok = ws; break;            // isspace
      default: ok = false;
    }
  }
  return ok ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_isdigit(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "isdigit"); return m_str_isXX(vm, args_base, nargs, nullptr, 0); }
static Value m_str_isalpha(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "isalpha"); return m_str_isXX(vm, args_base, nargs, nullptr, 1); }
static Value m_str_isalnum(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "isalnum"); return m_str_isXX(vm, args_base, nargs, nullptr, 2); }
static Value m_str_isspace(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "isspace"); return m_str_isXX(vm, args_base, nargs, nullptr, 3); }
static Value m_str_isupper(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "isupper"); return m_str_isXX(vm, args_base, nargs, nullptr, 4); }
static Value m_str_istitle(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "istitle"); return m_str_isXX(vm, args_base, nargs, nullptr, 7); }
static Value m_str_islower(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) { str_no_kw(vm, kw, "islower"); return m_str_isXX(vm, args_base, nargs, nullptr, 5); }
static int64_t str_find_impl(VM& vm, Str* s, Str* sub, int64_t st, int64_t en, uint32_t bs,
                             uint32_t be, bool rev) {
  if (sub->len == 0) {
    if (en < st) return -1;
    return rev ? en : st;
  }
  // 窗空（原判 en<=st：en<=st 时 find_window 的 be 必等于 bs；窗口越过串尾同理）
  if (be <= bs) return -1;
  int64_t r = strfind::fastsearch(s->data + bs, (int64_t)(be - bs), sub->data,
                                  (int64_t)sub->len, INT64_MAX,
                                  rev ? strfind::FAST_RSEARCH : strfind::FAST_SEARCH);
  if (r < 0) return -1;
  if (s->h.marked & GC_ASCII) return st + r; // 纯 ASCII：码点下标==字节偏移，免窗口前缀重扫（命中越靠后越贵）
  if (s->h.marked & GC_STR_SIDE) {
    if (const uint32_t* offs = pyl_str_pos_offsets(vm, s)) {
      uint32_t cplen = pyl_str_cplen_vm(vm, s);
      uint32_t target = bs + (uint32_t)r;
      return (int64_t)(std::lower_bound(offs, offs + cplen + 1, target) - offs);
    }
  }
  return (int64_t)pyl_str_byte_to_cp_vm(vm, s, bs + (uint32_t)r);
}
static Value m_str_find(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "find");
  str_no_kw(vm, kw, "find");
  Str* s = methods_as_str(vm, MSELF, "find");
  Str* sub = methods_as_str(vm, MARG(1), "find");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "find", sub->len != 0, &st, &en, &bs, &be);
  return pyl_int(vm, str_find_impl(vm, s, sub, st, en, bs, be, false));
}
static Value m_str_rfind(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "rfind");
  str_no_kw(vm, kw, "rfind");
  Str* s = methods_as_str(vm, MSELF, "rfind");
  Str* sub = methods_as_str(vm, MARG(1), "rfind");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "rfind", sub->len != 0, &st, &en, &bs, &be);
  return pyl_int(vm, str_find_impl(vm, s, sub, st, en, bs, be, true));
}
static Value m_str_index(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "index");
  str_no_kw(vm, kw, "index");
  Value r = m_str_find(vm, args_base, nargs, Handle<Dict>());
  if (v_int(r) < 0) return pyl_error_soft(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_str_rindex(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "rindex");
  str_no_kw(vm, kw, "rindex");
  Value r = m_str_rfind(vm, args_base, nargs, Handle<Dict>());
  if (v_int(r) < 0) return pyl_error_soft(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_str_count(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "count");
  str_no_kw(vm, kw, "count");
  Str* s = methods_as_str(vm, MSELF, "count");
  Str* sub = methods_as_str(vm, MARG(1), "count");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "count", sub->len != 0, &st, &en, &bs, &be);
  if (en < st) return pyl_int(vm, 0);
  if (sub->len == 0) return pyl_int(vm, en - st + 1);  // CPython：空针=窗内码点数+1
  int64_t r = strfind::fastsearch(s->data + bs, (int64_t)(be - bs), sub->data,
                                  (int64_t)sub->len, INT64_MAX, strfind::FAST_COUNT);
  return pyl_int(vm, r < 0 ? 0 : r);
}
// str.format 核心。ARG(0)=self，实参自 1 起。depth：规格递归展开层数（CPython
// _vformat 的 recursion_depth 同型；depth>=2 时再出现替换字段即报错）。
static Str* str_format_core(VM& vm, Str* s, uint32_t args_base, int nargs, Handle<Dict> kw,
                            int* auto_idx, int depth) {
  Root<Str> ps(vm, s);
  Root<Value> pkw(vm, kw.value());
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  uint32_t i = 0;
  while (i < (s = (Str *)v_ptr(ps.value()))->len) {
    if (s->data[i] == '{') {
      if (i + 1 < s->len && s->data[i + 1] == '{') { sb.putc1(vm, '{'); i += 2; continue; }
      if (depth >= 2) pyl_error(vm, EXC_VALUE, "Max string recursion exceeded");
      // 一个占位符一轮——format_value（可经 __format__ 跑用户代码）的说明串与产物在分支结束时放掉
      uint32_t j = i + 1;
      std::string key, spec;
      char conv = 0;
      while (j < s->len && s->data[j] != '}' && s->data[j] != ':' && s->data[j] != '!') {
        key.push_back(s->data[j]);
        j++;
      }
      if (j < s->len && s->data[j] == '!') {
        if (j + 1 >= s->len || s->data[j + 1] == '}' || s->data[j + 1] == ':')
          pyl_error(vm, EXC_VALUE, "unmatched '{' in format spec");
        if (s->data[j + 1] != 'r' && s->data[j + 1] != 's' && s->data[j + 1] != 'a')
          pyl_error(vm, EXC_VALUE, "Unknown conversion specifier %c", s->data[j + 1]);
        conv = (char)s->data[j + 1];
        j += 2;
        if (j >= s->len || (s->data[j] != '}' && s->data[j] != ':'))
          pyl_error(vm, EXC_VALUE, "expected ':' after conversion specifier");
      }
      if (j < s->len && s->data[j] == ':') {
        j++;
        int sdepth = 0;  // 嵌套规格：{w}/{0:{1}} 的括号配平
        while (j < s->len) {
          char ch = s->data[j];
          if (ch == '{') { sdepth++; spec.push_back(ch); j++; continue; }
          if (ch == '}') {
            if (sdepth == 0) break;
            sdepth--; spec.push_back(ch); j++; continue;
          }
          spec.push_back(ch);
          j++;
        }
      }
      if (j >= s->len) pyl_error(vm, EXC_VALUE, "unmatched '{' in format");
      // 字段名：arg_name ('.' attribute_name | '[' element_index ']')*
      size_t kp0 = 0;
      while (kp0 < key.size() && key[kp0] != '.' && key[kp0] != '[') kp0++;
      std::string base = key.substr(0, kp0);
      Value v = VAL_NONE;
      if (base.empty()) {
        if (*auto_idx >= nargs) pyl_error(vm, EXC_INDEX, "Replacement index out of range");
        v = ARG((*auto_idx)++);
      } else {
        bool digit = !base.empty();
        for (char c : base)
          if (c < '0' || c > '9') digit = false;
        if (digit) {
          errno = 0;
          int64_t idx = strtoll(base.c_str(), nullptr, 10);  // 用户索引 0 基 → ARG(idx+1)（ARG0 为 self）
          if (errno == ERANGE || idx < 0 || idx >= nargs - 1)
            pyl_error(vm, EXC_INDEX, "Replacement index out of range");
          v = ARG((uint32_t)idx + 1);
        } else {
          Dict* kwd = v_is_ptr(pkw.get()) ? (Dict*)v_ptr(pkw.get()) : nullptr;
          if (!kwd || !dict_get_str_internal(vm, ::pyl::root_arg(vm, kwd), pyl_str_new(vm, base.data(), (uint32_t)base.size(), true), &v))
            pyl_error(vm, EXC_KEY, "'%s'", base.c_str());
        }
      }
        // 转换符先于说明串应用（CPython：format(repr(v), spec)——!r 后接对齐说明串作用于repr 串）。
        Root<Value> pv(RootLocalTag{}, vm, v);  // v 可能是 repr/str 产物，跨 format_value(__format__ 可重入) 自动更新
        // 属性/下标访问链（CPython 3.15 同形：属性名到下一个 . 或 [；[digits] 视为整数下标，否则字符串键）
        while (kp0 < key.size()) {
          if (key[kp0] == '.') {
            kp0++;
            size_t b = kp0;
            while (kp0 < key.size() && key[kp0] != '.' && key[kp0] != '[') kp0++;
            if (kp0 == b) pyl_error(vm, EXC_VALUE, "Empty attribute in format string");
            Str* attr = pyl_str_new(vm, key.data() + b, (uint32_t)(kp0 - b), false);
            Root<Value> pattr(vm, v_ptrv(attr));
            v = pyl_getattr(vm, v, attr);
          } else if (key[kp0] == '[') {
            kp0++;
            size_t b = kp0;
            while (kp0 < key.size() && key[kp0] != ']') kp0++;
            if (kp0 >= key.size()) pyl_error(vm, EXC_VALUE, "Missing ']' in format string");
            size_t len_idx = kp0 - b;
            kp0++;
            if (len_idx == 0) pyl_error(vm, EXC_VALUE, "Empty attribute in format string");
            bool all_digits = true;
            for (size_t q = b; q < b + len_idx; q++)
              if (key[q] < '0' || key[q] > '9') all_digits = false;
            Value idxv;
            if (all_digits) {
              errno = 0;
              int64_t idx = strtoll(key.c_str() + b, nullptr, 10);
              if (errno == ERANGE) pyl_error(vm, EXC_OVERFLOW, "format index too large");
              idxv = pyl_int(vm, idx);
            } else {
              idxv = v_ptrv(pyl_str_new(vm, key.data() + b, (uint32_t)len_idx, false));
            }
            Root<Value> pidx(RootLocalTag{}, vm, idxv);
            v = pyl_getitem(vm, v, idxv);
          } else {
            break;
          }
        }
        if (conv) {
          if (conv == 'r') {
            v = v_ptrv(pyl_repr(vm, v));
          } else {
            Value cfn;
            if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, conv == 's' ? "str" : "ascii"), &cfn))
              pyl_error(vm, EXC_NAME, "name '%s' is not defined", conv == 's' ? "str" : "ascii");
            Value cargs[1] = {v};
            v = pyl_call(vm, cfn, cargs, 1);
          }
        }
        // 说明串与格式化产物都要跨 format_value（可经 __format__ 钩子跑用户代码——GC点）保活
        Root<Str> spec_s(vm, pyl_str_new(vm, spec.data(), (uint32_t)spec.size(), false));
        if (spec.find('{') != std::string::npos) {
          // 嵌套规格：先把 spec 自身按同一组实参/自动编号展开，再拿结果格式化主值
          spec_s.rebind(str_format_core(vm, (Str *)v_ptr(spec_s.value()), args_base, nargs, kw, auto_idx, depth + 1));
        }
        Str* sv = format_value(vm, v, (Str *)v_ptr(spec_s.value()));
        sb.put(vm, sv->data, sv->len);
      i = j + 1;
      continue;
    }
    if (ps->data[i] == '}') {
      if (i + 1 < ps->len && ps->data[i + 1] == '}') { sb.putc1(vm, '}'); i += 2; continue; }
      pyl_error(vm, EXC_VALUE, "Single '}' encountered in format string");
    }
    sb.putc1(vm, ps->data[i]);
    i++;
  }
  return sb.finish(vm, false);
}

Str* str_format_impl(VM& vm, Str* s, uint32_t args_base, int nargs, Handle<Dict> kw) {
  int auto_idx = 1;  // ARG(0)=self
  return str_format_core(vm, s, args_base, nargs, kw, &auto_idx, 0);
}
static Value m_str_format(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return v_ptrv(str_format_impl(vm, methods_as_str(vm, MSELF, "format"), args_base, nargs, kw));
}


void methods_reg_str(VM& vm) {
  reg_method(vm, PK_STR, "upper", m_str_upper);
  reg_method(vm, PK_STR, "lower", m_str_lower);
  reg_method(vm, PK_STR, "strip", m_str_strip)->fast_id = NAT_FAST_STR_STRIP;
  reg_method(vm, PK_STR, "lstrip", m_str_lstrip);
  reg_method(vm, PK_STR, "rstrip", m_str_rstrip);
  reg_method(vm, PK_STR, "split", m_str_split);
  reg_method(vm, PK_STR, "rsplit", m_str_rsplit);
  reg_method(vm, PK_STR, "splitlines", m_str_splitlines);
  reg_method(vm, PK_STR, "join", m_str_join);
  reg_method(vm, PK_STR, "find", m_str_find);
  reg_method(vm, PK_STR, "rfind", m_str_rfind);
  reg_method(vm, PK_STR, "index", m_str_index);
  reg_method(vm, PK_STR, "rindex", m_str_rindex);
  reg_method(vm, PK_STR, "replace", m_str_replace);
  reg_method(vm, PK_STR, "insert_boundaries", m_str_insert_boundaries);  // 引擎专有：≡CPython s.replace('', to, count)
  reg_method(vm, PK_STR, "startswith", m_str_startswith)->fast_id = NAT_FAST_STR_STARTSWITH;
  reg_method(vm, PK_STR, "endswith", m_str_endswith);
  reg_method(vm, PK_STR, "removeprefix", m_str_removeprefix);
  reg_method(vm, PK_STR, "removesuffix", m_str_removesuffix);
  reg_method(vm, PK_STR, "partition", m_str_partition);
  reg_method(vm, PK_STR, "rpartition", m_str_rpartition);
  reg_method(vm, PK_STR, "count", m_str_count);
  reg_method(vm, PK_STR, "zfill", m_str_zfill)->fast_id = NAT_FAST_STR_ZFILL;
  reg_method(vm, PK_STR, "ljust", m_str_ljust);
  reg_method(vm, PK_STR, "rjust", m_str_rjust);
  reg_method(vm, PK_STR, "center", m_str_center)->fast_id = NAT_FAST_STR_CENTER;
  reg_method(vm, PK_STR, "title", m_str_title);
  reg_method(vm, PK_STR, "capitalize", m_str_capitalize);
  reg_method(vm, PK_STR, "swapcase", m_str_swapcase);
  reg_method(vm, PK_STR, "isdigit", m_str_isdigit);
  reg_method(vm, PK_STR, "isalpha", m_str_isalpha);
  reg_method(vm, PK_STR, "isalnum", m_str_isalnum);
  reg_method(vm, PK_STR, "isspace", m_str_isspace);
  reg_method(vm, PK_STR, "isupper", m_str_isupper);
  reg_method(vm, PK_STR, "islower", m_str_islower);
  reg_method(vm, PK_STR, "istitle", m_str_istitle);
  reg_method(vm, PK_STR, "isascii", m_str_isascii);
  reg_method(vm, PK_STR, "expandtabs", m_str_expandtabs);
  reg_method(vm, PK_STR, "format", m_str_format);
  reg_method(vm, PK_STR, "translate", m_str_translate);
  reg_static_native(vm, vm.prim_types[PK_STR], "maketrans", m_str_maketrans);
  reg_method(vm, PK_STR, "byte_len", m_str_byte_len);  // 扩展：UTF-8 字节数（= s->len）
  reg_method(vm, PK_STR, "_enable_side_table", m_str_enable_side_table);  // 扩展：幂等启用码点位置侧表

  reg_method(vm, PK_STR, "encode", m_str_encode)->fast_id = NAT_FAST_STR_ENCODE;
  reg_method(vm, PK_STR, "isidentifier", m_str_isidentifier);
}

}  // namespace pyl
