// methods.cpp — 内建类型方法表：str / list / dict / tuple / generator。

#include "../pyl.h"
#include "../nat_args.h"
#include "../core/strfind.h"
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#ifdef _WIN32
#include <io.h>           // _fileno / _isatty
#else
#include <unistd.h>
#define _fileno fileno
#define _isatty isatty
#endif

namespace pyl {

static Str* as_str(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s: expected str, got '%s'", who, pyl_type_name(vm, v));
  return (Str*)v_ptr(v);
}
static List* as_list(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "%s: expected list, got '%s'", who, pyl_type_name(vm, v));
  return (List*)v_ptr(v);
}
static Dict* as_dict(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "%s: expected dict, got '%s'", who, pyl_type_name(vm, v));
  return (Dict*)v_ptr(v);
}

// 方法表登记
void reg_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {
  pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.method_tables[k]), name, fn);
}

// 建 Native 并登记进任意 Dict 的唯一实身
Native* pyl_reg_native(VM& vm, Handle<Dict> htarget, const char* name, NativeFn fn, void* user) {
  Root<Dict> target(vm, htarget.value());
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->owner = VAL_NONE;
  n->name = pyl_str_c(vm, name);
  if (n->name) gc_barrier(vm, (GCObject*)n, v_ptrv(n->name));  // Native 出生即 OLD、name 可为幼年（L10）
  n->fn = fn;
  n->user = user;
  n->user_free = nullptr;
  dict_set_str(vm, ::pyl::root_arg(vm, target), n->name, v_ptrv(n));
  return n;  // n 已由 target 生根
}

// 抛模块级异常类实例（声明注释见 pyl.h）
[[noreturn]] void pyl_throw_module_exc(VM& vm, const char* mod, const char* cls,
                                       const char* fallback_fmt, const char* msg,
                                       const char* exc_msg) {
  Value mv, c;
  if (dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, mod), &mv) && v_is_ptr(mv) &&
      v_ptr(mv)->tt == T_MODULE &&
      dict_get_str(vm, ::pyl::root_arg(vm, ((Module*)v_ptr(mv))->globals), pyl_str_c(vm, cls), &c) &&
      v_is_ptr(c) && v_ptr(c)->tt == T_TYPE) {
    const char* m = exc_msg ? exc_msg : msg;
    Value args[1] = {v_ptrv(pyl_str_new(vm, m, (uint32_t)strlen(m), false))};
    Value inst = pyl_call(vm, c, args, 1);  // 传不钉：实参在 pyl_call 入口压栈成根
    pyl_throw(vm, inst);
  }
  pyl_error(vm, EXC_VALUE, fallback_fmt, msg);
}

// ---------------- str ---------------- ---- Unicode 大小写：码点级 utf8 工具 + 映射底座
static uint32_t uc_dec(const char* p, const char* end, uint32_t* adv) {
  // 统一走容错解码器：非法/截断/坏续字节/超长编码口径与 len/index 完全相同
  return pyl_utf8_decode_tolerant(p, end, adv);
}
// mode：0=upper 1=lower 2=title 专属回落 upper（title 词首：title 映射优先，无则 upper）
static void case_put(VM& vm, StrBuf& sb, uint32_t cp, int mode) {
  uint32_t fl;
  if (mode == 0) {
    const char* fs = pyl_uni_upper_full(cp, &fl);
    if (fs) { sb.put(vm, fs, fl); return; }
  } else if (mode == 1) {
    const char* fs = pyl_uni_lower_full(cp, &fl);
    if (fs) { sb.put(vm, fs, fl); return; }
  } else {
    const char* fs = pyl_uni_title_full(cp, &fl);
    if (fs) { sb.put(vm, fs, fl); return; }
    uint32_t t = pyl_uni_title1(cp);
    if (t != 0xFFFFFFFF) {
      char b[4]; uint32_t n = pyl_utf8_enc(b, t); sb.put(vm, b, n); return;
    }
    const char* fu = pyl_uni_upper_full(cp, &fl);
    if (fu) { sb.put(vm, fu, fl); return; }
  }
  uint32_t m = mode == 1 ? pyl_uni_lower1(cp) : pyl_uni_upper1(cp);
  char b[4];
  uint32_t n = pyl_utf8_enc(b, m);
  sb.put(vm, b, n);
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

static Str* str_map_case(VM& vm, Str* s, int mode) {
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

static void str_no_kw(VM& vm, Handle<Dict> kw, const char* who) {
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
static void str_noargs(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw, const char* who) {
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
  if (kw && kw->elive && dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, key), &out)) return out;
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
static Value m_str_upper(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "upper");
  Str* s = as_str(vm, MSELF, "upper");
  return v_ptrv(str_map_case(vm, s, 0));
}
// isidentifier（A2，互操作规范审计轮）
static Value m_str_isidentifier(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "isidentifier");
  Str* s = as_str(vm, MSELF, "isidentifier");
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
  Str* s = as_str(vm, MSELF, "lower");
  return v_ptrv(str_map_case(vm, s, 1));
}
static Str* strip_impl(VM& vm, uint32_t args_base, int nargs, int mode) {
  if (nargs > 2) {
    const char* who = mode == 3 ? "strip" : mode == 1 ? "lstrip" : "rstrip";
    pyl_error(vm, EXC_TYPE, "%s expected at most 1 argument, got %d", who, nargs - 1);
  }
  Str* s = as_str(vm, MSELF, "strip");
  uint32_t b = 0, e = s->len;
  if (MNARG(1) && MARG(1) != VAL_NONE) {
    Str* set = as_str(vm, MARG(1), "strip");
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
  uint32_t start = 0;
  int64_t cuts = 0;
  while (true) {
    if (maxsplit >= 0 && cuts >= maxsplit) {
      if (start <= s->len)
        list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, s->len - start, false)));
      return;
    }
    int64_t found = strfind::fastsearch(s->data + start, (int64_t)s->len - (int64_t)start,
                                        sep->data, (int64_t)sep->len, INT64_MAX,
                                        strfind::FAST_SEARCH);
    if (found >= 0) found += start;
    if (found < 0) {
      list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, s->len - start, false)));
      return;
    }
    list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, (uint32_t)found - start, false)));
    start = (uint32_t)found + sep->len;
    cuts++;
  }
}
static void split_ws(VM& vm, List* out, Str* s, int64_t maxsplit) {
  auto isws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                                  c == '\v' || c == '\f'; };
  uint32_t i = 0;
  int64_t cuts = 0;
  while (i < s->len) {
    while (i < s->len && isws(s->data[i])) i++;
    if (i >= s->len) break;
    uint32_t st = i;
    if (maxsplit >= 0 && cuts >= maxsplit) {
      // CPython：余段只去前导空白，尾部空白保留（'a b   '.split(None,1) → ['a','b   ']）
      if (st < s->len)
        list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + st, s->len - st, false)));
      return;
    }
    while (i < s->len && !isws(s->data[i])) i++;
    list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + st, i - st, false)));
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
  List* rev = pyl_new_list(vm);
  if (uint32_t hint = split_reserve_hint(maxsplit)) list_reserve(vm, rev, hint);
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
  auto isws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                                  c == '\v' || c == '\f'; };
  // 从右取 token（逆序收集，最后反转）；达到上限后余段 = s[0..en) 整体
  List* toks = pyl_new_list(vm);
  if (uint32_t hint = split_reserve_hint(maxsplit)) list_reserve(vm, toks, hint);
  int64_t i = (int64_t)s->len;
  int64_t cuts = 0;
  while (i > 0) {
    while (i > 0 && isws(s->data[i - 1])) i--;
    if (i <= 0) break;
    int64_t en = i;
    while (i > 0 && !isws(s->data[i - 1])) i--;
    if (maxsplit >= 0 && cuts == maxsplit) {
      list_push(vm, toks, v_ptrv(pyl_str_new(vm, s->data, (uint32_t)en, false)));  // 头部余段
      break;
    }
    list_push(vm, toks, v_ptrv(pyl_str_new(vm, s->data + i, (uint32_t)(en - i), false)));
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
  Str* s = as_str(vm, MSELF, "split");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (sepv != VAL_UNDEF && sepv != VAL_NONE) sep = as_str(vm, sepv, "split");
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
  Str* s = as_str(vm, MSELF, "rsplit");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (sepv != VAL_UNDEF && sepv != VAL_NONE) sep = as_str(vm, sepv, "rsplit");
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
  Root<Str> ps(vm, as_str(vm, MSELF, "join"));
  IterGuard ig(vm, MARG(1));  // L3：迭代器+元素双根
  Root<List> parts(vm, pyl_new_list(vm));
  uint64_t total = 0;
  bool first = true;
  Value out;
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
    Str* s = ps.get();
    if (!first && s->len) total += s->len;
    first = false;
    total += piece->len;
  }
  if (total > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "join result too large");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  sb.need(vm, (uint32_t)total);  // 单次预置——后续 put 均为纯拷贝
  Str* s = ps.get();
  for (uint32_t i = 0; i < parts->size; i++) {
    Str* piece = (Str*)v_ptr(parts->items[i]);
    if (i && s->len) sb.put(vm, s->data, s->len);
    sb.put(vm, piece->data, piece->len);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_splitlines(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 2)
    pyl_error(vm, EXC_TYPE, "splitlines() takes at most 1 argument (%d given)", nargs - 1);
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
  Root<Str> ps(vm, as_str(vm, MSELF, "splitlines"));
  bool keep = keepv != VAL_UNDEF && pyl_truthy(vm, keepv);
  Root<List> out(vm, pyl_new_list(vm));
  Str* s = ps.get();
  uint32_t start = 0, i = 0;
  while (i < s->len) {
    uint32_t adv = 1;
    uint32_t cp = pyl_utf8_get((const uint8_t*)s->data + i, s->len - i, &adv);
    if (adv == 0) adv = 1;
    const bool boundary = cp == '\n' || cp == '\r' || cp == 0x0B || cp == 0x0C ||
                          cp == 0x1C || cp == 0x1D || cp == 0x1E || cp == 0x85 ||
                          cp == 0x2028 || cp == 0x2029;
    if (!boundary) { i += adv; continue; }
    uint32_t end = i;
    uint32_t next = i + adv;
    if (cp == '\r' && next < s->len && s->data[next] == '\n') next++;
    if (keep) {
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);
      sb.put(vm, s->data + start, end - start);
      sb.put(vm, s->data + i, next - i);  // 原行终止符（CRLF 两字节）
      list_push(vm, out, v_ptrv(sb.finish(vm, false)));
    } else {
      list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, end - start, false)));
    }
    s = ps.get();
    start = next;
    i = next;
  }
  if (start < s->len)
    list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, s->len - start, false)));
  return v_ptrv(out);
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
  Str* s = as_str(vm, MSELF, "replace");
  Str* from = as_str(vm, MARG(1), "replace");
  Str* to = as_str(vm, MARG(2), "replace");
  int64_t count = -1;
  if (countv != VAL_UNDEF) {
    if (!v_as_int64(vm, countv, &count)) pyl_error(vm, EXC_TYPE, "replace count must be int");
  }
  // 🔴 引擎有意分歧：空 from 返回原串，不随 CPython 的"每个码点边界（含两端）插 to"（'abc'.replace('','X')='XaXbXcX'）
  if (from->len == 0) return v_ptrv(s);
  int64_t maxcount = count < 0 ? INT64_MAX : count;
  int64_t matches = strfind::fastsearch(s->data, (int64_t)s->len, from->data,
                                        (int64_t)from->len, maxcount,
                                        strfind::FAST_COUNT);
  if (matches <= 0) return v_ptrv(s);
  // 最终长度 = len + matches*(to_len-from_len)：一次预置，避免 StrBuf 逐次 put 扩容拷贝。
  // 收缩型（to 更短）也不下溢：非重叠匹配消耗的 from 前缀总量不超过 len。
  int64_t delta = (int64_t)to->len - (int64_t)from->len;
  uint64_t total;
  if (delta >= 0) {
    total = (uint64_t)s->len + (uint64_t)matches * (uint64_t)delta;
    if (total > 0x7FFFFFFFu)
      pyl_error(vm, EXC_OVERFLOW, "replace result too large");
  } else {
    uint64_t shrink = (uint64_t)matches * (uint64_t)(-delta);
    total = shrink >= s->len ? 0 : (uint64_t)s->len - shrink;
  }
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  sb.need(vm, (uint32_t)total);
  uint32_t i = 0;
  for (int64_t done = 0; done < matches; done++) {
    int64_t hit = strfind::fastsearch(s->data + i, (int64_t)s->len - (int64_t)i,
                                      from->data, (int64_t)from->len, INT64_MAX,
                                      strfind::FAST_SEARCH);
    int64_t b = i + hit;  // matches>0 保证命中（两模式非重叠推进一致）
    sb.put(vm, s->data + i, (uint32_t)(b - i));
    sb.put(vm, to->data, to->len);
    i = (uint32_t)(b + from->len);
  }
  sb.put(vm, s->data + i, s->len - i);
  return v_ptrv(sb.finish(vm, false));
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
  Str* s = as_str(vm, MSELF, "insert_boundaries");
  Str* to = as_str(vm, MARG(1), "insert_boundaries");
  int64_t count = -1;
  if (MNARG(2) && !v_as_int64(vm, MARG(2), &count))
    pyl_error(vm, EXC_TYPE, "insert_boundaries: count must be int");
  return str_insert_boundaries(vm, s, to, count);
}
// find 族 start/end 取参 + 切片钳位（n=主单位长度：str 码点 / bytes 字节 / u32str 码点）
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
  if (offs) {
    int64_t stc = *st > cplen ? cplen : *st;
    int64_t enc = *en > cplen ? cplen : *en;
    *bs = offs[(uint32_t)stc];
    *be = (*en >= *st) ? offs[(uint32_t)enc] : *bs;
  } else {
    *bs = sf_cp_to_byte(s, 0, *st);
    *be = sf_cp_to_byte(s, *bs, *en - *st);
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
  Str* s = as_str(vm, MSELF, "startswith");
  Value a = MARG(1);
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "startswith", true, &st, &en, &bs, &be);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++) {
      as_str(vm, tp->items[i], "startswith");
      if (str_prefix_match_w(s, tp->items[i], true, st, en, bs, be)) return VAL_TRUE;
    }
    return VAL_FALSE;
  }
  as_str(vm, a, "startswith");  // 非 str 且非 tuple → TypeError
  return str_prefix_match_w(s, a, true, st, en, bs, be) ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_endswith(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "endswith");
  str_no_kw(vm, kw, "endswith");
  Str* s = as_str(vm, MSELF, "endswith");
  Value a = MARG(1);
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "endswith", true, &st, &en, &bs, &be);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++) {
      as_str(vm, tp->items[i], "endswith");
      if (str_prefix_match_w(s, tp->items[i], false, st, en, bs, be)) return VAL_TRUE;
    }
    return VAL_FALSE;
  }
  as_str(vm, a, "endswith");
  return str_prefix_match_w(s, a, false, st, en, bs, be) ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_removeprefix(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "removeprefix");
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "removeprefix() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "removeprefix");
  Str* s = as_str(vm, MSELF, "removeprefix");
  Str* p = as_str(vm, MARG(1), "removeprefix");
  if (p->len <= s->len && memcmp(s->data, p->data, p->len) == 0)
    return v_ptrv(pyl_str_new(vm, s->data + p->len, s->len - p->len, false));
  return v_ptrv(s);
}
static Value m_str_removesuffix(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "removesuffix");
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "removesuffix() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "removesuffix");
  Str* s = as_str(vm, MSELF, "removesuffix");
  Str* p = as_str(vm, MARG(1), "removesuffix");
  if (p->len <= s->len && memcmp(s->data + s->len - p->len, p->data, p->len) == 0)
    return v_ptrv(pyl_str_new(vm, s->data, s->len - p->len, false));
  return v_ptrv(s);
}
// partition/rpartition 公共体（u32_partition_impl 同型参数化）：rev=true 自右向左找分隔符
static Value str_partition_impl(VM& vm, uint32_t args_base, int nargs, bool rev) {
  const char* who = rev ? "rpartition" : "partition";
  MNEED(1, who);
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "%s() takes exactly one argument (%d given)", who, nargs - 1);
  Str* s = as_str(vm, MSELF, who);
  Str* sep = as_str(vm, MARG(1), who);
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
  Str* s = as_str(vm, MSELF, "zfill");
  int64_t w;
  if (!v_as_int64(vm, MARG(1), &w)) pyl_error(vm, EXC_TYPE, "zfill width must be int");
  uint32_t cplen = pyl_str_cplen_vm(vm, s);
  // P1：原 w > 4096 静默返回原串——'9'.zfill(5000) 得 '9'（CPython产出 5000 字符）。
  if (w <= (int64_t)cplen) return v_ptrv(s);
  if (w > (1 << 24)) pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
  bool neg = s->len > 0 && (s->data[0] == '-' || s->data[0] == '+');
  char sign = neg ? s->data[0] : 0;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  if (sign) sb.putc1(vm, sign);
  for (int64_t i = 0; i < w - (int64_t)cplen; i++) sb.putc1(vm, '0');
  sb.put(vm, s->data + (neg ? 1 : 0), s->len - (neg ? 1 : 0));
  return v_ptrv(sb.finish(vm, false));
}
static Value just_impl(VM& vm, uint32_t args_base, int nargs, int mode) {
  MNEED(1, mode == 0 ? "ljust" : mode == 1 ? "rjust" : "center");
  if (nargs > 3)
    pyl_error(vm, EXC_TYPE, "%s expected at most 2 arguments, got %d",
              mode == 0 ? "ljust" : mode == 1 ? "rjust" : "center", nargs - 1);
  // mode: 0 ljust（右补）1 rjust（左补）2 center
  Str* s = as_str(vm, MSELF, "ljust");
  int64_t w;
  if (!v_as_int64(vm, MARG(1), &w)) pyl_error(vm, EXC_TYPE, "width must be int");
  const char* fillp = " ";
  uint32_t filln = 1;
  if (MNARG(2)) {
    Str* f = as_str(vm, MARG(2), "ljust");
    if (pyl_str_cplen_vm(vm, f) != 1)
      pyl_error(vm, EXC_TYPE, "The fill character must be exactly one character long");
    fillp = f->data;
    filln = f->len;
  }
  (void)nargs;
  uint32_t cplen = pyl_str_cplen_vm(vm, s);
  // P1：同 zfill——w > 4096 静默返回原串改为 16 Mi 域内正确填充、超限报错（对齐 % 路径 PCT_FIELD_MAX 口径）
  if (w <= (int64_t)cplen) return v_ptrv(s);
  if (w > (1 << 24)) pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  int64_t pad = w - (int64_t)cplen;
  auto putfill = [&](int64_t n) {
    for (int64_t i = 0; i < n; i++) sb.put(vm, fillp, filln);
  };
  if (mode == 0) {
    sb.put(vm, s->data, s->len);
    putfill(pad);
  } else if (mode == 1) {
    putfill(pad);
    sb.put(vm, s->data, s->len);
  } else {
    // 左补位 = pad/2 + (pad & width & 1)
    int64_t left = pad / 2 + (pad & w & 1);
    putfill(left);
    sb.put(vm, s->data, s->len);
    putfill(pad - left);
  }
  return v_ptrv(sb.finish(vm, false));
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
  Str* s = as_str(vm, MSELF, "title");   // 无则 upper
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
  Str* s = as_str(vm, MSELF, "capitalize");
  if (s->len == 0) return v_ptrv(pyl_str_new(vm, "", 0, false));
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
  Str* s = as_str(vm, MSELF, "swapcase");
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
  Str* s = as_str(vm, MSELF, "isdigit");
  if (s->len == 0) return VAL_FALSE;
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
  if (s->h.marked & GC_STR_SIDE) {
    if (const uint32_t* offs = pyl_str_pos_offsets(vm, s)) {
      uint32_t cplen = pyl_str_cplen_vm(vm, s);
      uint32_t target = bs + (uint32_t)r;
      return (int64_t)(std::lower_bound(offs, offs + cplen + 1, target) - offs);
    }
  }
  return st + sf_count_cp(s->data + bs, s->data + bs + r);
}
static Value m_str_find(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "find");
  str_no_kw(vm, kw, "find");
  Str* s = as_str(vm, MSELF, "find");
  Str* sub = as_str(vm, MARG(1), "find");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "find", sub->len != 0, &st, &en, &bs, &be);
  return pyl_int(vm, str_find_impl(vm, s, sub, st, en, bs, be, false));
}
static Value m_str_rfind(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "rfind");
  str_no_kw(vm, kw, "rfind");
  Str* s = as_str(vm, MSELF, "rfind");
  Str* sub = as_str(vm, MARG(1), "rfind");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "rfind", sub->len != 0, &st, &en, &bs, &be);
  return pyl_int(vm, str_find_impl(vm, s, sub, st, en, bs, be, true));
}
static Value m_str_index(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "index");
  str_no_kw(vm, kw, "index");
  Value r = m_str_find(vm, args_base, nargs, Handle<Dict>());
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_str_rindex(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "rindex");
  str_no_kw(vm, kw, "rindex");
  Value r = m_str_rfind(vm, args_base, nargs, Handle<Dict>());
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_str_count(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MNEED(1, "count");
  str_no_kw(vm, kw, "count");
  Str* s = as_str(vm, MSELF, "count");
  Str* sub = as_str(vm, MARG(1), "count");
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
  while (i < (s = ps.get())->len) {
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
          if (!kwd || !dict_get_str(vm, ::pyl::root_arg(vm, kwd), pyl_str_new(vm, base.data(), (uint32_t)base.size(), true), &v))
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
            if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, conv == 's' ? "str" : "ascii"), &cfn))
              pyl_error(vm, EXC_NAME, "name '%s' is not defined", conv == 's' ? "str" : "ascii");
            Value cargs[1] = {v};
            v = pyl_call(vm, cfn, cargs, 1);
          }
        }
        // 说明串与格式化产物都要跨 format_value（可经 __format__ 钩子跑用户代码——GC点）保活
        Root<Str> spec_s(vm, pyl_str_new(vm, spec.data(), (uint32_t)spec.size(), false));
        if (spec.find('{') != std::string::npos) {
          // 嵌套规格：先把 spec 自身按同一组实参/自动编号展开，再拿结果格式化主值
          spec_s.rebind(str_format_core(vm, spec_s, args_base, nargs, kw, auto_idx, depth + 1));
        }
        Str* sv = format_value(vm, v, spec_s);
        sb.put(vm, sv->data, sv->len);
      i = j + 1;
      continue;
    }
    if (s->data[i] == '}') {
      if (i + 1 < s->len && s->data[i + 1] == '}') { sb.putc1(vm, '}'); i += 2; continue; }
      pyl_error(vm, EXC_VALUE, "Single '}' encountered in format string");
    }
    sb.putc1(vm, s->data[i]);
    i++;
  }
  return sb.finish(vm, false);
}

Str* str_format_impl(VM& vm, Str* s, uint32_t args_base, int nargs, Handle<Dict> kw) {
  int auto_idx = 1;  // ARG(0)=self
  return str_format_core(vm, s, args_base, nargs, kw, &auto_idx, 0);
}
static Value m_str_format(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return v_ptrv(str_format_impl(vm, as_str(vm, MSELF, "format"), args_base, nargs, kw));
}

// ---------------- list ----
static Value m_list_append(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "append");
  (void)nargs;
  list_push(vm, as_list(vm, MSELF, "append"), MARG(1));
  return VAL_NONE;
}
static Value m_list_extend(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "extend");
  (void)nargs;
  List* l = as_list(vm, MSELF, "extend");
  if (v_is_ptr(MARG(1)) && (v_ptr(MARG(1))->tt == T_LIST || v_ptr(MARG(1))->tt == T_TUPLE)) {
    list_extend_bulk(vm, l, MARG(1));
    return VAL_NONE;
  }
  // R6 同类窗收编：裸 it（容器源=现造 T_ITER / 脚本 __iter__现造迭代器）无根跨 iternext——__next__ 内的 gc_check 可扫
  IterGuard ig(vm, MARG(1));
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, as_list(vm, MSELF, "extend"), out);  // __next__ 可能搬迁目标列表
  }
  return VAL_NONE;
}
static void list_make_room(VM& vm, List* l) {
  if (l->size == l->cap) {
    uint32_t nc = l->cap ? l->cap * 2 : 8;
    // 统一走 list_reserve：小列表的 items 可能指向 List 内联缓冲（不能 realloc）。
    list_reserve(vm, l, nc);
  }
}
static Value m_list_insert(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(2, "insert");
  (void)nargs;
  List* l = as_list(vm, MSELF, "insert");
  int64_t idx;
  if (!v_as_int64(vm, MARG(1), &idx)) pyl_error(vm, EXC_TYPE, "insert index must be int");
  l = as_list(vm, MSELF, "insert");  // 转换可调 __index__ → 可能搬迁
  if (idx < 0) idx += l->size;
  if (idx < 0) idx = 0;
  if (idx > (int64_t)l->size) idx = l->size;
  list_make_room(vm, l);
  memmove(l->items + idx + 1, l->items + idx, (l->size - (uint32_t)idx) * sizeof(Value));
  l->items[idx] = MARG(2);
  l->size++;
  gc_barrier_holder(vm, (GCObject*)l);  // 插入导致尾段移位：全块标脏
  return VAL_NONE;
}
static Value m_list_pop(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  List* l = as_list(vm, MSELF, "pop");
  int64_t idx = l->size - 1;
  if (MNARG(1) && !v_as_int64(vm, MARG(1), &idx)) pyl_error(vm, EXC_TYPE, "pop index must be int");
  l = as_list(vm, MSELF, "pop");  // 转换可调 __index__ → 可能搬迁
  if (idx < 0) idx += l->size;
  if (idx < 0 || idx >= (int64_t)l->size) pyl_error(vm, EXC_INDEX, "pop index out of range");
  Value r = l->items[idx];
  int64_t tail = (int64_t)l->size - idx - 1;  // idx ∈ [0,size) → 非负，不依赖 uint32 回绕
  if (tail > 0) {
    memmove(l->items + idx, l->items + idx + 1, (size_t)tail * sizeof(Value));
    l->size--;
    gc_barrier_holder(vm, (GCObject*)l);  // 尾段移位：全块标脏
  } else {
    l->size--;
  }
  return r;
}
static Value m_list_index(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "index");
  List* l = as_list(vm, MSELF, "index");
  int64_t st = 0, en = (int64_t)l->size;
  if (MNARG(2)) {
    if (!v_as_int64(vm, MARG(2), &st))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
    l = as_list(vm, MSELF, "index");
    if (st < 0) st += l->size;
    if (st < 0) st = 0;
    if (st > (int64_t)l->size) st = l->size;
  }
  if (MNARG(3)) {
    if (!v_as_int64(vm, MARG(3), &en))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
    l = as_list(vm, MSELF, "index");
    if (en < 0) en += l->size;
    if (en < 0) en = 0;
    if (en > (int64_t)l->size) en = l->size;
  }
  Root<Value> pe(vm, VAL_NONE);
  l = as_list(vm, MSELF, "index");  // 索引转换可调 __index__ → 可能搬迁
  for (int64_t i = st; i < en; i++) {  // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
    l = as_list(vm, MSELF, "index");  // pyl_eq 可能搬迁目标列表
    if ((uint32_t)i >= l->size) break;
    Value elem = l->items[i];
    pe.rebind(elem);
    if (pyl_eq(vm, elem, MARG(1))) return pyl_int(vm, i);
  }
  pyl_error(vm, EXC_VALUE, "value not in list");
}
static Value m_list_count(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "count");
  (void)nargs;
  List* l = as_list(vm, MSELF, "count");
  Root<Value> pe(vm, VAL_NONE);
  int64_t c = 0;
  for (uint32_t i = 0; ; i++) {  // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
    l = as_list(vm, MSELF, "count");  // pyl_eq 可能搬迁目标列表
    if (i >= l->size) break;
    Value elem = l->items[i];
    pe.rebind(elem);
    if (pyl_eq(vm, elem, MARG(1))) c++;
  }
  return pyl_int(vm, c);
}
static Value m_list_remove(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "remove");
  (void)nargs;
  List* l = as_list(vm, MSELF, "remove");
  Root<Value> pe(vm, VAL_NONE);
  for (uint32_t i = 0; ; i++) {  // nogc: 逐元素比较，只取布尔结果
    l = as_list(vm, MSELF, "remove");  // pyl_eq 可能搬迁目标列表
    if (i >= l->size) break;
    Value elem = l->items[i];
    pe.rebind(elem);
    if (pyl_eq(vm, elem, MARG(1))) {
      l = as_list(vm, MSELF, "remove");
      if (i >= l->size) return VAL_NONE;
      memmove(l->items + i, l->items + i + 1, (l->size - i - 1) * sizeof(Value));
      l->size--;
      gc_barrier_holder(vm, (GCObject*)l);  // 尾段移位：全块标脏
      return VAL_NONE;
    }
  }
  pyl_error(vm, EXC_VALUE, "list.remove(x): x not in list");
}
static Value m_list_reverse(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "reverse");
  if (l->size > 1) {  // 空表 j=size-1 会无符号下溢
    for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
      Value t = l->items[i];
      l->items[i] = l->items[j];
      l->items[j] = t;
    }
    gc_barrier_holder(vm, (GCObject*)l);  // 元素重排：全块标脏
  }
  return VAL_NONE;
}
static Value m_list_sort(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 1) pyl_error(vm, EXC_TYPE, "sort() takes no positional arguments");
  List* l = as_list(vm, MSELF, "sort");
  bool reverse = false;
  Value keyf = VAL_NONE;
  if (kw) {
    // kw 与 self 都在解析期间可能被搬走（reverse 的真值判定可跑 __bool__）：裸指针/裸 Value
    // 不能跨该点使用，一律经根槽重取。
    uint32_t roots0 = vm.co->roots_n;
    uint32_t pself = gc_pin(vm, MSELF);
    Value v;
    if (dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "reverse"), &v))
      reverse = pyl_truthy(vm, v);
    if (dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "key"), &v)) keyf = v;
    for (uint32_t i = 0; i < kw->esize; i++) {
      Value kk;
      {
        NoGCGuard ng(vm);
        Dict* kwc = kw.raw(ng);
        kk = kwc->entries[i].k;
      }
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "key")) || str_eq(kn, pyl_str_c(vm, "reverse"))))
        pyl_error(vm, EXC_TYPE, "sort() got an unexpected keyword argument '%s'", kn->data);
    }
    l = (List*)v_ptr(vm.co->roots[pself]);
    vm.co->roots_n = roots0;  // 解开临时根；keyf 到下一处 gc_pin 之间无重入
  }
  uint32_t sz = l->size;
  if (sz < 2) return VAL_NONE;
  uint32_t pf = gc_pin_frame(vm);
  gc_pin(vm, keyf);  // 跨 key / __lt__ 回调保活 key 函数
  List* snap = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(snap));
  List* keys_l = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(keys_l));
  List* ti = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(ti));
  List* tk = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(tk));
  for (uint32_t i = 0; i < sz; i++) {  // 占位即根：槽位全程 GC 可见，写值零屏障（List 恒 NEW）
    list_push(vm, snap, VAL_NONE);
    list_push(vm, keys_l, VAL_NONE);
    list_push(vm, ti, VAL_NONE);
    list_push(vm, tk, VAL_NONE);
  }
  Value* items = snap->items;
  Value* keys = keys_l->items;
  Value* titem = ti->items;
  Value* tkey = tk->items;
  memcpy(items, l->items, sz * sizeof(Value));  // 快照（此处无用户代码窗口）
  // 建表期间的分配可触发 minor 把 snap 晋升为老年代：快照写入须补写屏障
  for (uint32_t i = 0; i < sz; i++) gc_barrier(vm, (GCObject*)snap, items[i]);
  // key 函数/比较器可能抛异常（异常）：缓冲为 GC 托管 List（无需手清），水位在重抛前退回（防过度保活）——抛错两路出口统一走下方 unpin_frame
  // 搬迁：本算法全程持裸 List*/缓冲指针；调用期只收集不搬迁（回调里的 gc.collect 仍回收，
  // 元素/缓冲全部经 GC 托管 List 可达），两路出口在下方统一撤销。
  vm.gc.move_freeze++;
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  Value pending_exc = VAL_NONE;
  uint32_t volatile pause_d0 = vm.pause_n;
  uint32_t volatile addr_root_n0 = vm.addr_root_n;
  try {
    // key 直接写进缓冲 List：keys_l 可能在回调触发的 minor 中晋升为老年代，写入后补写屏障。
    for (uint32_t i = 0; i < sz; i++) {
      keys[i] = keyf == VAL_NONE ? items[i] : pyl_call(vm, keyf, &items[i], 1);
      // keys_l 可能在 key 回调触发的 minor 中被晋升：写入年轻 key 须补屏障
      gc_barrier(vm, (GCObject*)keys_l, keys[i]);
      if (l->size != sz) pyl_error(vm, EXC_VALUE, "list modified during sort");  // nonmoving: 本段 MoveFreeze 窗内 l 不搬
    }
    // ---- Timsort 主干：run 检测 + minrun + 二分插入扩展 + run 栈自然归并 ----
    // 。稳定/key 缓存/改动检测协议全保留：dcmp 每次比较后照查尺寸哨兵；等值恒取左（含 NaN c==2 按 0 处理）
    auto dcmp = [&](Value a, Value b) -> int {
      int c = pyl_cmp(vm, a, b);
      if (l->size != sz) pyl_error(vm, EXC_VALUE, "list modified during sort");
      return (c == 2) ? 0 : (reverse ? -c : c);  // d<0 = a 应在 b 前；NaN 无序按相等
    };
    // 二分插入：[lo,mid) 已序，扩展到 hi（等值插在其后——首个 d(keys[m],vk)>0 位）
    auto binsort_range = [&](uint32_t lo, uint32_t mid, uint32_t hi) {
      for (uint32_t i3 = mid; i3 < hi; i3++) {  // nogc: 本地落点 禁 RAII；比较只产出布尔
        Value vi = items[i3], vk = keys[i3];
        uint32_t a = lo, b = i3;
        while (a < b) {  // nogc: 同上
          uint32_t m = a + (b - a) / 2;
          if (dcmp(keys[m], vk) > 0) b = m; else a = m + 1;
        }
        if (a != i3) {
          memmove(items + a + 1, items + a, (i3 - a) * sizeof(Value));
          memmove(keys + a + 1, keys + a, (i3 - a) * sizeof(Value));
          items[a] = vi; keys[a] = vk;
        }
      }
    };
    // run 栈：merge_collapse 不变式保证深度 ≤ ~log_φ(n)+1（n<2^49 时 85 上限，CPython 同值）
    uint32_t run_start[85];
    uint32_t run_len[85];
    int nruns = 0;
    // 相邻 run 归并：小侧入 titem/tkey 暂存，大侧原位（等值取左/尾并等值取 B——稳定）
    auto merge_runs = [&](int n) {
      uint32_t lo = run_start[n];
      uint32_t lenA = run_len[n], lenB = run_len[n + 1];
      uint32_t mi = lo + lenA, hi = mi + lenB;
      if (lenA <= lenB) {
        memcpy(titem, items + lo, lenA * sizeof(Value));
        memcpy(tkey, keys + lo, lenA * sizeof(Value));
        for (uint32_t m3 = 0; m3 < lenA; m3++) {
          gc_barrier(vm, (GCObject*)ti, titem[m3]);
          gc_barrier(vm, (GCObject*)tk, tkey[m3]);
        }
        uint32_t a = 0, b = mi, k = lo;
        while (a < lenA && b < hi) {  // nogc: 本地落点 禁 RAII；比较只产出布尔
          if (dcmp(tkey[a], keys[b]) <= 0) { items[k] = titem[a]; keys[k] = tkey[a]; a++; }
          else { items[k] = items[b]; keys[k] = keys[b]; b++; }
          k++;
        }
        while (a < lenA) { items[k] = titem[a]; keys[k] = tkey[a]; a++; k++; }
        // B 剩余段原位（k..hi 与 b..hi 对齐），无需搬
      } else {
        memcpy(titem, items + mi, lenB * sizeof(Value));
        memcpy(tkey, keys + mi, lenB * sizeof(Value));
        for (uint32_t m3 = 0; m3 < lenB; m3++) {
          gc_barrier(vm, (GCObject*)ti, titem[m3]);
          gc_barrier(vm, (GCObject*)tk, tkey[m3]);
        }
        uint32_t a = mi, b = lenB, k = hi;
        while (a > lo && b > 0) {  // nogc: 同上
          if (dcmp(keys[a - 1], tkey[b - 1]) > 0) { k--; a--; items[k] = items[a]; keys[k] = keys[a]; }
          else { k--; b--; items[k] = titem[b]; keys[k] = tkey[b]; }  // 等值取 B：A 留前
        }
        while (b > 0) { k--; b--; items[k] = titem[b]; keys[k] = tkey[b]; }
        // A 剩余头部原位
      }
      // 归并跨表搬移：年轻值可能从已登记的源表进入未登记的目标表——整段补写屏障
      for (uint32_t m3 = lo; m3 < hi; m3++) {
        gc_barrier(vm, (GCObject*)snap, items[m3]);
        gc_barrier(vm, (GCObject*)keys_l, keys[m3]);
      }
      run_len[n] = lenA + lenB;
      for (int m2 = n + 1; m2 + 1 < nruns; m2++) {  // 栈压缩
        run_start[m2] = run_start[m2 + 1];
        run_len[m2] = run_len[m2 + 1];
      }
    };
    // minrun（CPython 同式）：n<64 整段一次 binsort；否则取高 6 位 + 低位非零进位 → [32,64]
    uint32_t minrun = sz;
    if (sz >= 64) {
      uint32_t n2 = sz, r = 0;
      while (n2 >= 64) { r |= n2 & 1; n2 >>= 1; }
      minrun = n2 + r;
    }
    uint32_t pos = 0;
    while (pos < sz) {  // nogc: 本地落点 禁 RAII；比较只产出布尔
      if (pos + 1 == sz) { run_start[nruns] = pos; run_len[nruns] = 1; nruns++; pos++; }
      else {
        int d0 = dcmp(keys[pos], keys[pos + 1]);
        uint32_t endp = pos + 1;
        if (d0 <= 0) {  // 非严格升（相等续跑——稳定）
          while (endp + 1 < sz && dcmp(keys[endp], keys[endp + 1]) <= 0) endp++;  // nogc: 同上
          endp++;
        } else {  // 严格降 → 原地反转（相等不得入反转段——否则破坏稳定）
          while (endp + 1 < sz && dcmp(keys[endp], keys[endp + 1]) > 0) endp++;  // nogc: 同上
          endp++;
          for (uint32_t x = pos, y = endp - 1; x < y; x++, y--) {
            Value wi = items[x], wk = keys[x];
            items[x] = items[y]; keys[x] = keys[y];
            items[y] = wi; keys[y] = wk;
          }
        }
        uint32_t want = (sz - pos < minrun) ? sz - pos : minrun;
        uint32_t rlen = endp - pos;
        if (rlen < want) {
          binsort_range(pos, endp, pos + want);
          rlen = want;
        }
        run_start[nruns] = pos; run_len[nruns] = rlen; nruns++;
        pos += rlen;
      }
      // merge_collapse（CPython 同式不变式：维持栈顶三/四个 run 的长度平衡）
      while (nruns > 1) {
        int n = nruns - 2;
        if ((n > 0 && run_len[n - 1] <= run_len[n] + run_len[n + 1]) ||
            (n > 1 && run_len[n - 2] <= run_len[n - 1] + run_len[n])) {
          if (run_len[n - 1] < run_len[n + 1]) --n;
        } else if (n < 0 || run_len[n] <= run_len[n + 1]) {
          ;
        } else break;
        merge_runs(n);
        nruns--;
      }
    }
    // 收尾强制归并（merge_force_collapse）
    while (nruns > 1) {
      int n = nruns - 2;
      if (n > 0 && run_len[n - 1] < run_len[n + 1]) --n;
      merge_runs(n);
      nruns--;
    }
    if (l->size != sz) pyl_error(vm, EXC_VALUE, "list modified during sort");
    memcpy(l->items, items, sz * sizeof(Value));  // 写回（l->items 现取：全程未跨用户代码缓存）
    gc_barrier_holder(vm, (GCObject*)l);  // 排序重排：全块标脏并记入记忆集
    } catch (const PylThrown&) {
      pyl_land_recover(vm, entry_co, entry_ci, entry_top,
                       entry_roots_n, pause_d0, addr_root_n0);
      pending_exc = vm.err;
    } catch (...) {
      // 非 PylThrown（OOM 的 bad_alloc 等）：收口后原样上抛；禁搬计数与根水位仍要撤销，
      // 否则 move_freeze 永久>0（此后所有 minor 都退化为禁搬轮，与 H1 叠加成永久空转）
      pyl_land_recover(vm, entry_co, entry_ci, entry_top,
                       entry_roots_n, pause_d0, addr_root_n0);
      vm.gc.move_freeze--;
      gc_unpin_frame(vm, pf);
      throw;
    }
  vm.gc.move_freeze--;  // 正常/异常两路统一撤销（见入口）
  gc_unpin_frame(vm, pf);  // 正常/异常两路统一退水位（List 本体交 GC）
  if (pending_exc != VAL_NONE) pyl_throw(vm, pending_exc);
  return VAL_NONE;
}
static Value m_list_clear(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "clear");
  l->size = 0;
  return VAL_NONE;
}
static Value m_list_copy(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "copy");
  List* out = pyl_new_list(vm);
  list_reserve(vm, out, l->size);
  if (l->size) memcpy(out->items, l->items, (size_t)l->size * sizeof(Value));
  out->size = l->size;
  // 产物可能非 young 出生（GCS_SWEEP/禁搬窗）：批量拷贝后补 OLD→幼年屏障（审计-11 C2）
  if (!gc_is_young_object(vm, (GCObject*)out))
    for (uint32_t i = 0; i < out->size; i++) gc_barrier(vm, (GCObject*)out, out->items[i]);
  return v_ptrv(out);
}

// ---------------- dict ----
static Value m_dict_get(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "get");
  Dict* d = as_dict(vm, MSELF, "get");
  Value out;
  if (dict_get(vm, ::pyl::root_arg(vm, d), MARG(1), &out)) return out;
  return MNARG(2) ? MARG(2) : VAL_NONE;
}
static Value m_dict_keys(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "keys");
  return v_ptrv(pyl_new_dictview(vm, d, 0));
}
static Value m_dict_values(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "values");
  return v_ptrv(pyl_new_dictview(vm, d, 1));
}
static Value m_dict_items(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "items");
  return v_ptrv(pyl_new_dictview(vm, d, 2));
}
static Value m_dict_setdefault(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "setdefault");
  as_dict(vm, MSELF, "setdefault");  // 类型校验
  Root<Value> pd(vm, MSELF);            // 键 __hash__/__eq__ 重入：dict 与键/默认值都可能搬迁
  Root<Value> pk(vm, MARG(1));
  Value out;
  if (dict_get(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(pd.get())), pk.get(), &out)) return out;
  Value def = MNARG(2) ? MARG(2) : VAL_NONE;
  Root<Value> pv(vm, def);
  dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(pd.get())), pk.get(), pv.get());
  return pv.get();
}
static Value m_dict_update(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (MNARG(2))
    pyl_error(vm, EXC_TYPE, "update() takes at most 1 positional argument (%d given)",
              nargs - 1);
  as_dict(vm, MSELF, "update");       // 类型校验
  Root<Value> pd(vm, MSELF);             // 目标 dict 跨键 __hash__ 重入：每轮从槽重取
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(pd.get()); };
  // kw 在位置实参处理期间也可能被搬走（dict_set 跑键 __hash__/__eq__）：Handle 槽随 GC 更新，
  // 关键字分支每轮从槽重取。
  if (MNARG(1)) {  // 位置实参（映射/键值对序列）在前，关键字实参后应用（CPython dict.update 同序）
  Value src_v = MARG(1);
  // mappingproxy（类 __dict__ 视图）是映射：按底层字典（视图留在实参槽上保活）
  if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_MAPPINGPROXY)
    src_v = v_ptrv(((MappingProxy*)v_ptr(src_v))->d);
  src_v = pyl_payload(vm, src_v, PK_DICT);  // dict 子类实例：按载荷（实例留在实参槽上保活）
  if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_DICT) {
    Root<Value> lps(RootLocalTag{}, vm, src_v);  // 源字典跨键 __hash__ 重入：每轮重取
    for (uint32_t i = 0; i < ((Dict*)v_ptr(src_v))->esize; i++) {
      Dict* src = (Dict*)v_ptr(src_v);
      if (src->entries[i].k == VAL_UNDEF) continue;
      Value k = src->entries[i].k, v = src->entries[i].v;
      Root<Value> pk(vm, k);  // 只作 dict_set 调用窗的存活根：同行实参，调用后不再读
      Root<Value> pv(vm, v);
      dict_set(vm, ::pyl::root_arg(vm, D()), k, v);
    }
  } else {
    IterGuard ig(vm, MARG(1));  // L3：fresh T_ITER/当前对跨 dict_set 重入双根
    Value kv;
    while (true) {
      if (!ig.next(&kv)) break;
      if (v_is_ptr(kv) && v_ptr(kv)->tt == T_TUPLE && ((Tuple*)v_ptr(kv))->len == 2) {
        Tuple* t = (Tuple*)v_ptr(kv);
        Value kt = t->items[0], vt = t->items[1];
        Root<Value> pkt(vm, kt), pvt(vm, vt);
        dict_set(vm, ::pyl::root_arg(vm, D()), pkt.get(), pvt.get());
      } else if (v_is_ptr(kv) && v_ptr(kv)->tt == T_LIST && ((List*)v_ptr(kv))->size == 2) {
        List* lst = (List*)v_ptr(kv);
        Value kl = lst->items[0], vl = lst->items[1];
        Root<Value> pkl(vm, kl), pvl(vm, vl);
        dict_set(vm, ::pyl::root_arg(vm, D()), pkl.get(), pvl.get());
      } else {
        IterGuard ig2(vm, kv);
        Value k = VAL_UNDEF, v = VAL_UNDEF, extra;
        if (!ig2.next(&k))
          pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length 0; 2 is required");
        Root<Value> pk(vm, k);
        if (!ig2.next(&v))
          pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length 1; 2 is required");
        Root<Value> pv(vm, v);
        if (ig2.next(&extra))
          pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length > 2; 2 is required");
        dict_set(vm, ::pyl::root_arg(vm, D()), pk.get(), pv.get());  // 取 v/extra 的迭代重入后从槽重取
      }
    }
  }
  }  // MNARG(1) 位置实参分支收口
  // 关键字实参：与上面映射分支同款防重入（dict_set 跑键 __hash__/__eq__ 期间用户代码可改写 kw——逐条按位拷出钉住；遍历一律 esize）
  if (kw) {
    for (uint32_t i = 0; i < kw->esize; i++) {
      Value k, v;
      {
        NoGCGuard ng(vm);
        Dict* kwc = kw.raw(ng);
        k = kwc->entries[i].k;
        v = kwc->entries[i].v;
      }
      if (k == VAL_UNDEF) continue;
      Root<Value> pk(vm, k);
      Root<Value> pv(vm, v);
      dict_set(vm, ::pyl::root_arg(vm, D()), k, v);
    }
  }
  return VAL_NONE;
}
static Value m_dict_pop(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "pop");
  Dict* d = as_dict(vm, MSELF, "pop");
  // 定位一次、按当时的下标删：原先 dict_get 取出值后 dict_del重新查找
  int32_t ei = dict_find_index(vm, ::pyl::root_arg(vm, d), MARG(1));  // 本函数唯一一次用户代码
  if (ei >= 0) {
    d = as_dict(vm, MSELF, "pop");  // v8：__hash__/__eq__ 可能搬走 self
    Value vv = d->entries[ei].v;
    dict_del_at(vm, ::pyl::root_arg(vm, d), (uint32_t)ei);
    return vv;
  }
  if (MNARG(2)) return MARG(2);
  Str* r = pyl_repr(vm, MARG(1));
  pyl_error(vm, EXC_KEY, "%s", r->data);
}
static Value m_dict_popitem(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "popitem");
  for (int64_t i = (int64_t)d->esize - 1; i >= 0; i--) {  // nogc: 按下标删 + 建元组，全程不跑用户代码
    if (d->entries[i].k == VAL_UNDEF) continue;
    Value kv[2] = {d->entries[i].k, d->entries[i].v};
    // 按下标删，不再跑键的 __hash__（同 m_dict_pop）
    dict_del_at(vm, ::pyl::root_arg(vm, d), (uint32_t)i);
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
  }
  pyl_error(vm, EXC_KEY, "popitem(): dictionary is empty");
}
static Value m_dict_clear(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "clear");
  dict_clear(vm, ::pyl::root_arg(vm, d));
  return VAL_NONE;
}
static Value m_dict_copy(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Value sv = MSELF;
  as_dict(vm, sv, "copy");  // 类型校验
  Root<Value> lps(RootLocalTag{}, vm, sv);     // 源字典跨键 __hash__ 重入：每轮重取
  Root<Dict> out(vm, pyl_new_dict(vm));  // L3：构造窗挂根（实例键 __hash__/__eq__ 重入）
  for (uint32_t i = 0; i < ((Dict*)v_ptr(sv))->esize; i++) {
    Dict* d = (Dict*)v_ptr(sv);
    if (d->entries[i].k == VAL_UNDEF) continue;
    // 键、值先按位拷出并钉住：dict_set 跑键的 __hash__ / __eq__ 期间，源字典里的这个条目可能被用户代码删掉（同 m_dict_update）
    Value k = d->entries[i].k, v = d->entries[i].v;
    Root<Value> pk(vm, k);
    Root<Value> pv(vm, v);
    dict_set(vm, ::pyl::root_arg(vm, out), k, v);
  }
  return v_ptrv(out.get());
}

// ---- mappingproxy 的方法（typing 轮 3d-2）：self 是只读视图，把栈上的 self 槽临时换成它包的 ----
// 底层字典、调对应的 dict 方法、再换回来——逻辑完全复用，不会出现两份实现不一致。
static Dict* mp_self_dict(VM& vm, Value s) {
  if (!(v_is_ptr(s) && v_ptr(s)->tt == T_MAPPINGPROXY))
    pyl_error(vm, EXC_TYPE, "descriptor 'method' of 'mappingproxy' object needs an argument");
  return ((MappingProxy*)v_ptr(s))->d;
}
// 把 self 槽换成底层字典后调 dict 方法 fn。
static Value mp_forward(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw,
                       Value (*fn)(VM&, uint32_t, int, Handle<Dict>)) {
  Dict* d = mp_self_dict(vm, MSELF);
  vm.co->stack[args_base] = v_ptrv(d);
  return fn(vm, args_base, nargs, kw);
}
static Value m_mp_get(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_get);
}
static Value m_mp_keys(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_keys);
}
static Value m_mp_values(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_values);
}
static Value m_mp_items(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_items);
}
static Value m_mp_copy(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_copy);
}

// ---------------- memoryview（本次轮） ----
// C 序（fortran=true 时列主序）拉平为新 Bytes：tobytes/hex 的公共底座。
static Bytes* mv_to_bytes_flat(VM& vm, MemView* m, bool fortran) {
  uint64_t total = (uint64_t)m->len * m->itemsize;
  if (total > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
  Bytes* out = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
  out->len = (uint32_t)total;
  if (m->len == 0) {
    out->hash = 0;
    return out;
  }
  if ((m->contig & 1) && !fortran) {
    memcpy(out->data, m->data, (size_t)total);
  } else if (m->ndim == 1) {
    for (uint32_t i = 0; i < m->len; i++)
      memcpy(out->data + i * m->itemsize,
             m->data + mv_strides(m)[0] * (int64_t)i, m->itemsize);
  } else if (!fortran) {
    for (uint32_t i = 0; i < m->len; i++)
      memcpy(out->data + (size_t)i * m->itemsize, mv_flat_addr(m, (int64_t)i), m->itemsize);
  } else {
    // F 序：第 0 维变化最快（列主序）——按各维基数分解线性号
    uint8_t* w = (uint8_t*)out->data;
    for (uint32_t i = 0; i < m->len; i++) {
      uint32_t f = i;
      const uint8_t* p = m->data;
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
static Value mv_tolist_rec(VM& vm, MemView* m, int dim, const uint8_t* base) {
  List* l = pyl_new_list(vm);
  int64_t n = mv_shape(m)[dim];
  bool inner = (dim == m->ndim - 1);
  for (int64_t i = 0; i < n; i++) {
    Value e = inner ? mv_unpack_one(vm, base + mv_strides(m)[dim] * i, m->fmt, m->itemsize)
                    : mv_tolist_rec(vm, m, dim + 1, base + mv_strides(m)[dim] * i);
    list_push(vm, l, e);
  }
  return v_ptrv(l);
}
static Value m_mv_tobytes(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Root<Value> pm(vm, MSELF);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  bool fortran = false;
  Value ov = VAL_UNDEF;
  bool has_kw_order = false;
  if (KW() && KW()->elive) {
    Value kv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "order"), &kv)) {
      if (nargs >= 2)
        pyl_error(vm, EXC_TYPE, "argument for memoryview.tobytes() given by name and position");
      ov = kv;
      has_kw_order = true;
    }
  }
  if (nargs >= 3)
    pyl_error(vm, EXC_TYPE, "tobytes() takes at most 2 arguments (%d given)", nargs);
  if (nargs >= 2) ov = MARG(1);  // kw 查询后可重入搬迁：按栈槽重取
  MemView* m = (MemView*)v_ptr(pm.get());
  mv_check_live(vm, m);
  if (nargs >= 2 || has_kw_order) {
    if (v_is_none(ov)) {
      fortran = false;
    } else if (v_is_ptr(ov) && v_ptr(ov)->tt == T_STR) {
      Str* s = (Str*)v_ptr(ov);
      if (s->len != 1 || (s->data[0] != 'C' && s->data[0] != 'F' && s->data[0] != 'A'))
        pyl_error(vm, EXC_VALUE, "order must be 'C', 'F' or 'A'");
      fortran = s->data[0] == 'F';
    } else {
      pyl_error(vm, EXC_TYPE, "tobytes() argument 'order' must be str or None, not %s",
                pyl_type_name(vm, ov));
    }
  }
  m = (MemView*)v_ptr(pm.get());
  mv_check_live(vm, m);
  return v_ptrv(mv_to_bytes_flat(vm, m, fortran));
}
static Value m_mv_tolist(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  if (m->ndim == 0)  // 0 维返回元素本身（CPython 同）
    return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
  return mv_tolist_rec(vm, m, 0, m->data);
}
static Value m_mv_release(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  if (!m->released) {  // 幂等（CPython 同）；归还基对象导出计数
    m->released = 1;
    if (v_is_ptr(m->owner)) {
      GCObject* own = v_ptr(m->owner);
      if (own->tt == T_BYTEARRAY) ((ByteArray*)own)->exports--;
      else if (own->tt == T_ARRAY) ((Array*)own)->exports--;
    }
    // 清陈旧引用：data 不可再指向基缓冲，owner 清空后 gc_free_memview 也不会二次递减
    m->owner = VAL_NONE;
    m->data = nullptr;
  }
  return VAL_NONE;
}
static Value m_mv_toreadonly(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  // 同几何派生、readonly 置 1（两侧独立可 release——各持一份导出）
  return mv_derive(vm, m, m->data, m->len, 1, mv_shape(m), mv_strides(m));
}
static Value m_mv_enter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  return MSELF;
}
static Value m_mv_exit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  return m_mv_release(vm, args_base, nargs, Handle<Dict>());
}
// 显式 dunder 属性访问的包装（m.__len__ 等；协议运算走 object.cpp 咽喉点不经方法表）
static Value m_mv_dunder_len(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  return pyl_int(vm, (int64_t)pyl_len(vm, MSELF));
}
static Value m_mv_dunder_getitem(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "__getitem__");
  return pyl_getitem(vm, MSELF, MARG(1));
}
static Value m_mv_dunder_setitem(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(2, "__setitem__");
  pyl_setitem(vm, MSELF, MARG(1), MARG(2));
  return VAL_NONE;
}
static Value m_mv_dunder_iter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  return pyl_getiter(vm, MSELF);
}
static Value m_mv_dunder_eq(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "__eq__");
  return pyl_eq(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
static Value m_mv_dunder_ne(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "__ne__");
  return pyl_ne(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
static Value m_mv_count(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "count");
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  if (m->ndim == 0) pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");  // iter 同款
  if (m->ndim > 1)
    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
  uint32_t hit = 0;
  for (uint32_t i = 0; i < ((MemView*)v_ptr(MSELF))->len; i++) {
    // pyl_eq 可跑用户 __eq__（搬迁 self 与 ARG(1)）：每轮从 MSELF/实参槽重取
    m = (MemView*)v_ptr(MSELF);
    Value e = mv_unpack_one(vm, mv_elem1(m, (int64_t)i), m->fmt, m->itemsize);
    if (pyl_eq(vm, e, MARG(1))) hit++;
    // __eq__ 重入可 release 本视图（data 已置空）——下轮先验活再取元素（悬垂读防线）
    mv_check_live(vm, (MemView*)v_ptr(MSELF));
  }
  return pyl_int(vm, hit);
}
static Value m_mv_index(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "index");
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  if (m->ndim == 0) pyl_error(vm, EXC_TYPE, "invalid lookup on 0-dim memory");  // CPython 专款
  if (m->ndim > 1)
    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional lookup is not implemented");
  int64_t st = 0, en = (int64_t)m->len;
  if (nargs >= 3) {  // start（nargs 含 self：2=仅 value、3=value+start、4=+stop）
    if (!v_as_int64(vm, MARG(2), &st))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers");
    m = (MemView*)v_ptr(MSELF);  // __index__ 回调可能搬迁 self
    if (st < 0) st += (int64_t)m->len;
    if (st < 0) st = 0;
    if (st > (int64_t)m->len) st = (int64_t)m->len;
    en = (int64_t)m->len;
  }
  if (nargs >= 4) {
    if (!v_as_int64(vm, MARG(3), &en))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers");
    m = (MemView*)v_ptr(MSELF);
    if (en < 0) en += (int64_t)m->len;
    if (en < 0) en = 0;
    if (en > (int64_t)m->len) en = (int64_t)m->len;
  }
  for (int64_t i = st; i < en; i++) {
    // 同 m_mv_count：pyl_eq 可搬迁 self/ARG(1)，每轮重取
    m = (MemView*)v_ptr(MSELF);
    Value e = mv_unpack_one(vm, mv_elem1(m, i), m->fmt, m->itemsize);
    if (pyl_eq(vm, e, MARG(1))) return pyl_int(vm, i);
    mv_check_live(vm, (MemView*)v_ptr(MSELF));  // 同 m_mv_count：重入释放后下轮先验活
  }
  pyl_error(vm, EXC_VALUE, "memoryview.index(x): x not found");
}
// hex(sep=None, bytes_per_sep=1)：非连续先 C 序拉平（CPython 同）
static Value m_mv_hex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  Value sepv = VAL_UNDEF;
  int64_t bps = 1;
  if (nargs >= 2) sepv = MARG(1);
  if (nargs >= 3 && !v_as_int64(vm, MARG(2), &bps))
    pyl_error(vm, EXC_TYPE, "bytes_per_sep must be an integer");
  int sep = -1;
  if (!v_is_none(sepv) && sepv != VAL_UNDEF) {
    if (v_is_ptr(sepv) && v_ptr(sepv)->tt == T_STR) {
      Str* s = (Str*)v_ptr(sepv);
      if (s->len != 1) pyl_error(vm, EXC_VALUE, "sep must be length 1.");
      if ((uint8_t)s->data[0] > 127) pyl_error(vm, EXC_VALUE, "sep must be ASCII.");
      sep = (uint8_t)s->data[0];
    } else if (v_is_ptr(sepv) && v_ptr(sepv)->tt == T_BYTES) {
      Bytes* s = (Bytes*)v_ptr(sepv);
      if (s->len != 1) pyl_error(vm, EXC_VALUE, "sep must be length 1.");
      if ((uint8_t)s->data[0] > 127) pyl_error(vm, EXC_VALUE, "sep must be ASCII.");
      sep = (uint8_t)s->data[0];
    } else {
      pyl_error(vm, EXC_TYPE, "sep must be str or bytes.");
    }
  }
  Bytes* flat = mv_to_bytes_flat(vm, m, false);
  // flat 持有期间只有 StrBuf 扩容（纯分配，失败异常）——无收集点，无需 pin（R14 核实）
  const char* H = PYL_HEX_LC;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  uint32_t n = flat->len;
  for (uint32_t i = 0; i < n; i++) {
    // sep 在字节 i 之前输出 = "i-1 之后的组边界"。
    if (sep >= 0 && i > 0 && bps != 0) {
      uint64_t a = bps < 0 ? (uint64_t)(-(bps + 1)) + 1 : (uint64_t)bps;  // INT64_MIN 取负是 UB
      if (a < n) {
        bool boundary = bps > 0 ? ((uint64_t)(n - i) % a == 0) : ((uint64_t)i % a == 0);
        if (boundary) sb.putc1(vm, (char)sep);
      }
    }
    uint8_t d = (uint8_t)flat->data[i];
    sb.putc1(vm, H[d >> 4]);
    sb.putc1(vm, H[d & 15]);
  }
  return v_ptrv(sb.finish(vm, false));
}
// cast(format[, shape])：新视图共享基（self 不动）。
static Value m_mv_cast(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  MemView* m = (MemView*)v_ptr(MSELF);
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
    if (dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "shape"), &kv)) {
      if (nargs >= 3)
        pyl_error(vm, EXC_TYPE, "argument for memoryview.cast() given by name and position");
      shp = kv;
      shp_from_kw = true;
    }
  }
  Value fv = nargs >= 2 ? MARG(1) : VAL_UNDEF;
  if (!shp_from_kw && nargs >= 3) shp = MARG(2);
  m = (MemView*)v_ptr(pm.get());  // kw 查询可重入搬迁：重取视图指针
  if (fv == VAL_UNDEF)
    pyl_error(vm, EXC_TYPE, "cast() missing required argument 'format' (pos 1)");
  // 格式串：str；剥离一个前导 '@'；余下须单字符原生码
  if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "cast() argument 'format' must be str, not %s", pyl_type_name(vm, fv));
  Str* fs = (Str*)v_ptr(fv);
  bool at = false;
  const char* fp = fs->data;
  uint32_t fl = fs->len;
  if (fl && fp[0] == '@') { at = true; fp++; fl--; }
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
  if (nbytes > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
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
    const uint32_t nsh = shp_list ? ((List*)v_ptr(pshp.get()))->size
                                  : ((Tuple*)v_ptr(pshp.get()))->len;
    if (nsh > 64)
      pyl_error(vm, EXC_VALUE, "memoryview: number of dimensions must not exceed 64");
    if (m->ndim != 1 && nsh != 1)
      pyl_error(vm, EXC_TYPE, "memoryview: cast must be 1D -> ND or ND -> 1D");
    // 单遍解析：__index__ 只调用一次/元素（第二遍会再次重入并可能改写 shape）。
    uint64_t prod = 1;
    for (uint32_t i = 0; i < nsh; i++) {
      // __index__ 可重入并缩容 list（tuple 不可变）：每轮按当前长度校验。
      Value shpv = pshp.get();
      const uint32_t cur_n = shp_list ? ((List*)v_ptr(shpv))->size
                                      : ((Tuple*)v_ptr(shpv))->len;
      if (cur_n != nsh)
        pyl_error(vm, EXC_VALUE, "memoryview.cast(): shape changed size during cast");
      Value e = shp_list ? ((List*)v_ptr(shpv))->items[i]
                         : ((Tuple*)v_ptr(shpv))->items[i];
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
    if (nsh == 0) {  // [] → 0 维（len 元素数=1）
      dlen = 1;
      strides64[0] = 0;
    } else {
      dlen = (uint32_t)prod;
      int64_t st = (int64_t)ditem;
      for (int i = (int)nsh - 1; i >= 0; i--) {  // C 连续 strides
        strides64[i] = st;
        st *= shape64[i];
      }
    }
  }
  // 上方 __index__/__hash__ 重入可 release 本视图（data 置空）：建结果前重取并验活。
  m = (MemView*)v_ptr(pm.get());
  mv_check_live(vm, m);
  // 建结果视图（ndim 可能变——内联构造，不用 mv_derive）
  MemView* r = (MemView*)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t) * ndim);
  // H-37：Queue 槽视图派生链指向父视图（父 release 后整链失效）
  bool chain = v_is_ptr(m->owner) &&
               (v_ptr(m->owner)->tt == T_MEMVIEW ||
                (v_ptr(m->owner)->tt == T_SHARED &&
                 ((SharedObj*)v_ptr(m->owner))->kind == SHARED_KIND_QUEUE));
  r->owner = chain ? v_ptrv(m) : m->owner;
  // OLD 视图出生（GCS_SWEEP/禁搬窗）→ 幼年 owner 须入记忆集（审计-11 C2）
  gc_barrier(vm, (GCObject*)r, r->owner);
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
  r->contig = ndim == 0 ? (uint8_t)(1 | 2 | 4)
                        : mv_contig_of(ndim, ditem, shape64, strides64);
  if (ndim > 0) {
    memcpy(mv_shape(r), shape64, sizeof(int64_t) * ndim);
    memcpy(mv_strides(r), strides64, sizeof(int64_t) * ndim);
  }
  if (v_is_ptr(m->owner)) {
    GCObject* own = v_ptr(m->owner);
    if (own->tt == T_BYTEARRAY) ((ByteArray*)own)->exports++;
    else if (own->tt == T_ARRAY) ((Array*)own)->exports++;
  }
  return v_ptrv(r);
}

// ---------------- tuple / generator ----
static Value m_tuple_index(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "index");
  Tuple* t = (Tuple*)v_ptr(MSELF);
  int64_t st = 0, en = (int64_t)t->len;
  if (MNARG(2)) {
    if (!v_as_int64(vm, MARG(2), &st))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
    t = (Tuple*)v_ptr(MSELF);  // __index__ 回调可能搬迁 self
    if (st < 0) st += t->len;
    if (st < 0) st = 0;
    if (st > (int64_t)t->len) st = t->len;
    en = (int64_t)t->len;
  }
  if (MNARG(3)) {
    if (!v_as_int64(vm, MARG(3), &en))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
    t = (Tuple*)v_ptr(MSELF);
    if (en < 0) en += t->len;
    if (en < 0) en = 0;
    if (en > (int64_t)t->len) en = t->len;
  }
  for (int64_t i = st; i < en; i++) {
    t = (Tuple*)v_ptr(MSELF);  // pyl_eq 可跑用户 __eq__（搬迁 self/MARG(1)）
    if (pyl_eq(vm, t->items[i], MARG(1))) return pyl_int(vm, i);
  }
  pyl_error(vm, EXC_VALUE, "tuple.index(x): x not in tuple");
}
static Value m_tuple_count(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "count");
  (void)nargs;
  int64_t c = 0;
  for (uint32_t i = 0; i < ((Tuple*)v_ptr(MSELF))->len; i++) {
    Tuple* t = (Tuple*)v_ptr(MSELF);  // 每轮重取：pyl_eq 的 __eq__ 可搬迁 tuple/实参
    if (pyl_eq(vm, t->items[i], MARG(1))) c++;
  }
  return pyl_int(vm, c);
}
// 生成器辅助：从 builtins 取 GeneratorExit 类并构造实例
static Value make_genexit(VM& vm) {
  Value cls;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "GeneratorExit"), &cls) ||
      !(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_RUNTIME, "GeneratorExit class missing");
  return pyl_call(vm, cls, nullptr, 0);
}
static bool exc_is_genexit(VM& vm, Value exc) {
  if (!(v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE)) return false;
  Value cls;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "GeneratorExit"), &cls)) return false;
  Instance* in = (Instance*)v_ptr(exc);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == (Type*)v_ptr(cls)) return true;
  return false;
}
// dict 视图 isdisjoint：物化为 set 后判交集空（keys/items；values 视图无此方法——CPython 同为 AttributeError）
static Value m_dv_isdisjoint(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "isdisjoint() takes exactly one argument");
  DictView* v = (DictView*)v_ptr(MSELF);
  if (v->kind == 1)
    pyl_error(vm, EXC_ATTRIBUTE, "'dict_values' object has no attribute 'isdisjoint'");
  RootScope scope(vm);
  scope.pin(v_ptrv(v));
  Set* s = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, v));   // 物化（返回前挂根，pyl.h 契约）
  // set 可搬：后面的 getiter/contains 都跑用户代码；sv 必须是槽真相而不是裸 Value 快照
  RootScope::Slot sv = scope.slot(v_ptrv(s));
  bool dis = true;
  // 迭代器+当前元素双根（原 it / elem 两槽）：iternext 可分配（实例 __iter__/__next__）
  IterGuard ig(vm, vm.co->stack[args_base + 1]);  // 参数（ARG(0)=self）
  Value elem;
  while (true) {
    if (!ig.next(&elem)) break;
    if (pyl_contains(vm, elem, scope.get(sv))) { dis = false; break; }
  }
  return dis ? VAL_TRUE : VAL_FALSE;
}

static Value m_gen_send(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "send: expected generator");
  Coroutine* co = (Coroutine*)v_ptr(MSELF);
  bool err;
  Value r = pyl_resume(vm, co, MNARG(1) ? MARG(1) : VAL_NONE, &err);
  if (err) pyl_throw(vm, r);
  return r;  // 本仓生成器协议：耗尽时返回 return 值（yield from 代码生成依赖此约定）
}
// GC 终结：对挂起生成器执行 close（finally/GeneratorExit）。
// 由 Heap drain_finalizers 在 freeze 窗内调用；构造/恢复期异常一律吞掉（CPython ignored 口径），
// 再次 yield 也强制置死，避免下一轮重复终结。
struct GenCloseArgs { Coroutine* co; };
static void gen_close_guarded(VM& vm, void* ud) {
  Coroutine* co = ((GenCloseArgs*)ud)->co;
  if (co->status != CO_SUSPENDED) return;
  co->pending_exc = make_genexit(vm);
  gc_barrier(vm, (GCObject*)co, co->pending_exc);
  bool errored;
  pyl_resume(vm, co, VAL_NONE, &errored);
  if (errored || co->status == CO_SUSPENDED) {
    co->status = CO_DEAD;
    co->yield_value = VAL_NONE;
    co->resume_arg = VAL_NONE;
    co->pending_exc = VAL_NONE;
  }
}
void pyl_gen_close_for_gc(VM& vm, Coroutine* co) {
  if (co->status != CO_SUSPENDED) return;
  GenCloseArgs a{co};
  Value inner = VAL_NONE;
  if (pyl_pcall_native(vm, gen_close_guarded, &a, &inner) != 0) {
    co->pending_exc = VAL_NONE;
    co->status = CO_DEAD;
  }
}

static Value m_gen_close(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "close: expected generator");
  Coroutine* co = (Coroutine*)v_ptr(MSELF);
  if (co->status == CO_SUSPENDED) {
    co->pending_exc = make_genexit(vm);
    gc_barrier(vm, (GCObject*)co, co->pending_exc);
    bool errored;
    Value r = pyl_resume(vm, co, VAL_NONE, &errored);
    if (errored) {
      if (exc_is_genexit(vm, r)) return VAL_NONE;  // 未捕获的正常退出
      pyl_throw(vm, r);  // finally 抛出的其他异常传播
    }
    if (co->status == CO_SUSPENDED)
      pyl_error(vm, EXC_RUNTIME, "generator ignored GeneratorExit");
  } else if (co->status == CO_NEW) {
    co->status = CO_DEAD;
    co->roots_n = 0;
    co->gen_func = VAL_NONE;  // 未启动 close 同样释放 Function/参数表
    co->gen_args = nullptr;
    co->yield_value = VAL_NONE;
    co->pending_exc = VAL_NONE;
    co->resume_arg = VAL_NONE;
  }
  return VAL_NONE;
}
static Value m_gen_throw(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "throw");
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "throw: expected generator");
  Coroutine* co = (Coroutine*)v_ptr(MSELF);
  if (co->status == CO_DEAD) {
    Value e = MARG(1);
    if (v_is_ptr(e) && v_ptr(e)->tt == T_TYPE) e = pyl_call(vm, e, nullptr, 0);
    pyl_throw(vm, e);
  }
  Value e = MARG(1);
  if (v_is_ptr(e) && v_ptr(e)->tt == T_TYPE) e = pyl_call(vm, e, nullptr, 0);
  if (!(v_is_ptr(e) && v_ptr(e)->tt == T_INSTANCE))
    pyl_error(vm, EXC_TYPE, "throw() expects an exception instance");
  co->pending_exc = e;
  gc_barrier(vm, (GCObject*)co, e);
  bool errored;
  Value r = pyl_resume(vm, co, VAL_NONE, &errored);
  if (errored) pyl_throw(vm, r);
  return r;  // 耗尽时返回 return 值；调用方用 __co_alive 判定是否已结束
}
// 内联协程恢复识别：把生成器恢复原生函数暴露给 VM CALL 边界探针（指针比较，防用户同名覆写）。
NativeFn pyl_gen_send_fn() { return &m_gen_send; }
NativeFn pyl_gen_close_fn() { return &m_gen_close; }
NativeFn pyl_gen_throw_fn() { return &m_gen_throw; }
Value pyl_genexit_new(VM& vm) { return make_genexit(vm); }
bool pyl_exc_is_genexit(VM& vm, Value exc) { return exc_is_genexit(vm, exc); }

// ---- async generator 协议方法（route A：泵协程见 _prelude __agen_*_pump）----
static Coroutine* as_asyncgen(VM& vm, Value self, const char* who) {
  if (!(v_is_ptr(self) && v_ptr(self)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "%s: expected async generator", who);
  Coroutine* co = (Coroutine*)v_ptr(self);
  if (!co->asyncgen)
    pyl_error(vm, EXC_ATTRIBUTE, "'generator' object has no attribute '%s'", who);
  return co;
}
static Value agen_call_helper(VM& vm, const char* name, Value* args, int nargs) {
  Value fn;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, name), &fn) ||
      !(v_is_ptr(fn) && v_ptr(fn)->tt == T_FUNCTION))
    pyl_error(vm, EXC_RUNTIME, "async generator helper missing: %s", name);
  Root<Value> lpf(RootLocalTag{}, vm, fn);
  return pyl_call(vm, lpf.get(), args, nargs);
}
static bool agen_is_exc_inst(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE)) return false;
  Type* base = vm.exc_types[EXC_BASE];
  if (!base) return false;
  Instance* in = (Instance*)v_ptr(v);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == base) return true;
  return false;
}
static bool agen_is_exc_class(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE)) return false;
  Type* base = vm.exc_types[EXC_BASE];
  if (!base) return false;
  Type* t = (Type*)v_ptr(v);
  for (uint32_t i = 0; i < t->nmro; i++)
    if (t->mro[i] == base) return true;
  return false;
}
static Value m_agen_aiter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base;
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__aiter__() takes no arguments");
  Coroutine* co = as_asyncgen(vm, MSELF, "__aiter__");
  return v_ptrv(co);
}
static Value m_agen_anext(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__anext__() takes no arguments");
  Coroutine* co = as_asyncgen(vm, MSELF, "__anext__");
  Value args[2] = {v_ptrv(co), VAL_NONE};
  return agen_call_helper(vm, "__agen_send_pump", args, 2);
}
static Value m_agen_asend(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "asend");
  Coroutine* co = as_asyncgen(vm, MSELF, "asend");
  Value v = MARG(1);
  if (co->status == CO_NEW && !v_is_none(v))
    pyl_error(vm, EXC_TYPE, "can't send non-None value to a just-started async generator");
  Root<Value> lpv(RootLocalTag{}, vm, v);
  Value args[2] = {v_ptrv(co), lpv.get()};
  return agen_call_helper(vm, "__agen_send_pump", args, 2);
}
static Value m_agen_athrow(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "athrow");
  Coroutine* co = as_asyncgen(vm, MSELF, "athrow");
  Value typ = MARG(1);
  Value val = MNARG(2) ? MARG(2) : VAL_NONE;
  Value exc;
  if (agen_is_exc_class(vm, typ)) {
    if (v_is_none(val)) {
      exc = pyl_call(vm, typ, nullptr, 0);
    } else if (agen_is_exc_inst(vm, val)) {
      exc = val;
    } else {
      Root<Value> lpv(RootLocalTag{}, vm, val);
      Value args[1] = {lpv.get()};
      exc = pyl_call(vm, typ, args, 1);
    }
  } else if (agen_is_exc_inst(vm, typ)) {
    exc = typ;
  } else {
    pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
  }
  if (!agen_is_exc_inst(vm, exc))
    pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
  Root<Value> lpe(RootLocalTag{}, vm, exc);
  Value args[2] = {v_ptrv(co), lpe.get()};
  return agen_call_helper(vm, "__agen_athrow_pump", args, 2);
}
static Value m_agen_aclose(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "aclose() takes no arguments");
  Coroutine* co = as_asyncgen(vm, MSELF, "aclose");
  Value args[1] = {v_ptrv(co)};
  return agen_call_helper(vm, "__agen_aclose_pump", args, 1);
}

// ---------------- set ----
static Set* as_set(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_SET))
    pyl_error(vm, EXC_TYPE, "%s: expected set, got '%s'", who, pyl_type_name(vm, v));
  return (Set*)v_ptr(v);
}
static void set_check_mutable(VM& vm, Set* s, const char* who) {
  if (s->frozen)
    pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute '%s'", who);
}
static Value m_set_add(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "add");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "add");
  set_check_mutable(vm, s, "add");
  set_add(vm, ::pyl::root_arg(vm, s), MARG(1));
  return VAL_NONE;
}
static Value m_set_remove(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "remove");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "remove");
  set_check_mutable(vm, s, "remove");
  if (!dict_del(vm, ::pyl::root_arg(vm, s->items), MARG(1))) {
    Str* r = pyl_repr(vm, MARG(1));
    pyl_error(vm, EXC_KEY, "%s", r->data);
  }
  return VAL_NONE;
}
static Value m_set_discard(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "discard");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "discard");
  set_check_mutable(vm, s, "discard");
  dict_del(vm, ::pyl::root_arg(vm, s->items), MARG(1));
  return VAL_NONE;
}
static Value m_set_pop(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Set* s = as_set(vm, MSELF, "pop");
  set_check_mutable(vm, s, "pop");
  // 自 head 游标起扫：不变式"其下全死、head<esize ⇒ entries[head] 存活"（pyl.h Dict 注）⇒ 首轮即命中，均摊 O(1)。
  Dict* it = s->items;
  for (uint32_t i = it->head; i < it->esize; i++) {  // nogc: 按下标删，全程不跑用户代码
    Value k = it->entries[i].k;
    if (k == VAL_UNDEF) continue;
    // 按下标删，不重入（同 m_dict_pop）
    dict_del_at(vm, ::pyl::root_arg(vm, it), i);
    return k;
  }
  pyl_error(vm, EXC_KEY, "'pop from an empty set'");
}
static Value m_set_clear(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Set* s = as_set(vm, MSELF, "clear");
  set_check_mutable(vm, s, "clear");
  dict_clear(vm, ::pyl::root_arg(vm, s->items));
  return VAL_NONE;
}
static Set* set_copy_of(VM& vm, Value sv);  // 定义在"产新集合族"段
static Value m_set_copy(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Value sv = MSELF;
  return v_ptrv(set_copy_of(vm, sv));
}
// update 族：合并 ARG(1..n) 全部 iterable（frozen 结果走 dict_set 绕过写保护）
static void set_absorb(VM& vm, Value sv, Value itv) {
  // 目标集合可能是 C 局部新建（coerce/union）：Value 用 Root<Value> 跨迭代挂根并随搬迁更新
  MoveFreeze mf(vm);
  Root<Value> lps(RootLocalTag{}, vm, sv);
  IterGuard ig(vm, itv);
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    dict_set(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(sv))->items), out, VAL_NONE);  // 目标可能被上一轮搬迁：每轮重取
  }
}
// 非 set 参数物化为临时集合（交集/差集/比较族接受任意可迭代，CPython 语义）。
static Value coerce_setarg(VM& vm, Value v) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_SET) return v;
  Root<Set> t(vm, pyl_new_set(vm, false));  // 先挂根再 absorb（absorb 分配点不悬窗）
  set_absorb(vm, v_ptrv(t.get()), v);
  return v_ptrv(t.get());
}
static Value m_set_update(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MoveFreeze mf(vm);
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  set_check_mutable(vm, (Set*)v_ptr(sv), "update");
  for (int i = 1; i < nargs; i++) set_absorb(vm, sv, ARG(i));
  return VAL_NONE;
}
// update 族的"按谓词删元素"公共体：drop_if_in_o=true 差集（在 o 中→删）、false 交集补（不在 o 中→删）。
static void set_drop_update(VM& vm, Value sv, Value arg, bool drop_if_in_o) {
  MoveFreeze mf(vm);
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Value ov = coerce_setarg(vm, arg);
  Root<Value> lpo(RootLocalTag{}, vm, ov);
  Root<List> drop(vm, pyl_new_list(vm));
  Value vo;
  for (uint32_t i = 0; i < ((Set*)v_ptr(sv))->items->esize; i++) {
    Set* s = (Set*)v_ptr(sv);  // 每轮重取：dict_get 可跑键 __hash__ 重入
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    // 钉住 k 再查 o：dict_get 跑键的 __hash__ / __eq__，用户代码期间 s 可能被清空，之后 list_push 进 drop 的就是已释放的键
    Root<Value> pk(vm, k);
    if (dict_get(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(ov))->items), k, &vo) == drop_if_in_o)
      list_push(vm, drop, pk.get());
  }
  for (uint32_t i = 0; i < drop->size; i++)
    dict_del(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(sv))->items), drop->items[i]);
}
static Value m_set_intersection_update(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MoveFreeze mf(vm);
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  set_check_mutable(vm, (Set*)v_ptr(sv), "intersection_update");
  for (int a = 1; a < nargs; a++) set_drop_update(vm, sv, ARG(a), false);
  return VAL_NONE;
}
static Value m_set_difference_update(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MoveFreeze mf(vm);
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  set_check_mutable(vm, (Set*)v_ptr(sv), "difference_update");
  for (int a = 1; a < nargs; a++) set_drop_update(vm, sv, ARG(a), true);
  return VAL_NONE;
}
static Value m_set_symdiff_update(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "symdiff_update");
  MoveFreeze mf(vm);
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  set_check_mutable(vm, (Set*)v_ptr(sv), "symmetric_difference_update");
  Value ov = coerce_setarg(vm, MARG(1));
  Root<Value> lpo(RootLocalTag{}, vm, ov);
  // s Δ o = (s−o) ∪ (o−s)：两份名单都按"原始 s"判定后再执行，否则先删共享元素会导致 o 侧把它们当作"不在 s"而加回
  Root<List> drop(vm, pyl_new_list(vm));  // s 中与 o 共享 → 删
  Root<List> add(vm, pyl_new_list(vm));   // o 中不在 s → 加
  Value vo;
  for (uint32_t i = 0; i < ((Set*)v_ptr(sv))->items->esize; i++) {
    Set* s = (Set*)v_ptr(sv);  // 源集合可能被上一轮 __hash__ 搬迁：每轮重取
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    Root<Value> pk(vm, k);  // 钉住 k 再查 o（同 intersection_update）
    if (dict_get(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(ov))->items), k, &vo)) list_push(vm, drop, pk.get());
  }
  for (uint32_t i = 0; i < ((Set*)v_ptr(ov))->items->esize; i++) {
    Set* o = (Set*)v_ptr(ov);
    Value k = o->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    Root<Value> pk(vm, k);
    if (!dict_get(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(sv))->items), k, &vo)) list_push(vm, add, pk.get());
  }
  for (uint32_t i = 0; i < drop->size; i++)
    dict_del(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(sv))->items), drop->items[i]);
  for (uint32_t i = 0; i < add->size; i++)
    dict_set(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(sv))->items), add->items[i], VAL_NONE);
  return VAL_NONE;
}
// 产新集合族（frozen 随 receiver）
static Set* set_copy_of(VM& vm, Value sv) {
  MoveFreeze mf(vm);
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Root<Set> out(vm, pyl_new_set(vm, ((Set*)v_ptr(sv))->frozen != 0));  // L3：构造窗挂根
  for (uint32_t i = 0; i < ((Set*)v_ptr(sv))->items->esize; i++) {
    Set* s = (Set*)v_ptr(sv);  // 源集合跨键 __hash__ 重入：每轮重取
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    Root<Value> pk(vm, k);
    dict_set(vm, ::pyl::root_arg(vm, out->items), k, VAL_NONE);
  }
  return out;
}
static Value m_set_union(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Root<Set> acc(vm, set_copy_of(vm, sv));
  for (int a = 1; a < nargs; a++) set_absorb(vm, v_ptrv(acc.get()), ARG(a));
  return v_ptrv(acc.get());
}
static Value m_set_intersection(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Root<Set> racc(vm, set_copy_of(vm, sv));  // L3：acc 跨轮持续挂根（rebind 换持旧值交 GC）
  for (int a = 1; a < nargs; a++) {
    Value ov = coerce_setarg(vm, ARG(a));
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    Root<Set> rna(vm, pyl_new_set(vm, ((Set*)v_ptr(sv))->frozen != 0));
    Value vo;
    for (uint32_t i = 0; i < racc->items->esize; i++) {
      Set* accp = racc.get();  // acc/o/na 都可能被上一轮 __hash__ 搬迁：每轮重取
      Value k = accp->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      Root<Value> pk(vm, k);  // 钉住 k 跨 dict_get + dict_set（两者的 __hash__ / __eq__ 都可能改 acc）
      if (dict_get(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(ov))->items), k, &vo))
        dict_set(vm, ::pyl::root_arg(vm, rna->items), pk.get(), VAL_NONE);
    }
    racc.rebind(rna.get());  // 换持后 na 由 racc 护（旧 acc 交 GC）
  }
  return v_ptrv(racc.get());
}
static Value m_set_difference(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Root<Set> drops(vm, pyl_new_set(vm, false));  // L3：构造窗挂根
  for (int a = 1; a < nargs; a++) {
    Value ov = coerce_setarg(vm, ARG(a));
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    for (uint32_t i = 0; i < ((Set*)v_ptr(ov))->items->esize; i++) {
      Set* o = (Set*)v_ptr(ov);  // 每轮重取
      Value k = o->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      Root<Value> pk(vm, k);  // 同 m_set_copy
      dict_set(vm, ::pyl::root_arg(vm, drops->items), k, VAL_NONE);
    }
  }
  Value vo;
  Root<Set> out(vm, pyl_new_set(vm, ((Set*)v_ptr(sv))->frozen != 0));  // L3：构造窗挂根
  for (uint32_t i = 0; i < ((Set*)v_ptr(sv))->items->esize; i++) {
    Set* s = (Set*)v_ptr(sv);  // 每轮重取
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    Root<Value> pk(vm, k);  // 钉住 k 跨 dict_get + dict_set
    if (!dict_get(vm, ::pyl::root_arg(vm, drops->items), k, &vo)) dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
  }
  return v_ptrv(out.get());
}
static Value m_set_symdiff(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "symdiff");
  (void)nargs;
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Value ov = coerce_setarg(vm, MARG(1));  // coerce 可重入：sv/ov 都由 Root<Value> 更新
  Root<Value> lpo(RootLocalTag{}, vm, ov);
  return pyl_arith(vm, OP_BXOR, sv, ov);
}
// 谓词公共体：遍历 a 的元素查 b——want_in=true 要求全部在（子集/超集）、false要求全部不在（不相交）
static bool set_all_in(VM& vm, Value av, Value bv, bool want_in) {
  MoveFreeze mf(vm);
  Root<Value> lpa(RootLocalTag{}, vm, av), lpb(RootLocalTag{}, vm, bv);
  RootScope scope(vm);
  RootScope::Slot pk = scope.slot(VAL_NONE);
  Value vo;
  for (uint32_t i = 0; i < ((Set*)v_ptr(av))->items->esize; i++) {
    Set* a = (Set*)v_ptr(av);  // 每轮重取
    Set* b = (Set*)v_ptr(bv);
    if (!a->items->entries) break;
    Value k = a->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    scope.set(pk, k);
    if (dict_get(vm, ::pyl::root_arg(vm, b->items), k, &vo) != want_in) return false;
  }
  return true;
}
static Value m_set_issubset(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "issubset");
  (void)nargs;
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Value ov = coerce_setarg(vm, MARG(1));
  Root<Value> lpo(RootLocalTag{}, vm, ov);
  return set_all_in(vm, sv, ov, true) ? VAL_TRUE : VAL_FALSE;
}
static Value m_set_issuperset(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "issuperset");
  (void)nargs;
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Value ov = coerce_setarg(vm, MARG(1));
  Root<Value> lpo(RootLocalTag{}, vm, ov);
  return set_all_in(vm, ov, sv, true) ? VAL_TRUE : VAL_FALSE;
}
static Value m_set_isdisjoint(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "isdisjoint");
  (void)nargs;
  Value sv = MSELF;
  Root<Value> lps(RootLocalTag{}, vm, sv);
  Value ov = coerce_setarg(vm, MARG(1));
  Root<Value> lpo(RootLocalTag{}, vm, ov);
  return set_all_in(vm, sv, ov, false) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- file ----
static File* as_file(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_FILE))
    pyl_error(vm, EXC_TYPE, "expected file object, got '%s'", pyl_type_name(vm, v));
  return (File*)v_ptr(v);
}
static void file_check_open(VM& vm, File* f) {
  if (f->closed || !file_stream(vm, f)) pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
}
// 可读性判定与 readable() 同口径；写only 文件读取须报错而非读到实现定义结果（审计-11 L6）
static bool file_is_readable(File* f) {
  return f->std == 3 || (f->mode_s && f->mode_s->len > 0 && f->mode_s->data[0] == 'r') ||
         (f->mode_s && memchr(f->mode_s->data, '+', f->mode_s->len));
}
static void file_check_readable(VM& vm, File* f) {
  file_check_open(vm, f);
  if (!file_is_readable(f)) pyl_error(vm, EXC_IO, "not readable");
}
// 写路径统一检查：短写/ferror 必须报 OSError，不能静默丢数据（M34）
static size_t file_write_checked(VM& vm, FILE* fp, const void* p, size_t n) {
  size_t w = fwrite(p, 1, n, fp);
  if (w != n || ferror(fp)) {
    clearerr(fp);
    pyl_error(vm, EXC_IO, "write failed");
  }
  return w;
}
static Value m_file_read(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  File* f = as_file(vm, MSELF);
  file_check_readable(vm, f);
  int64_t n = -1;
  if (MNARG(1) && MARG(1) != VAL_NONE &&
      (!v_as_int64(vm, MARG(1), &n) || n < 0))
    pyl_error(vm, EXC_TYPE, "read size must be non-negative int");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  char buf[8192];
  FILE* fp = file_stream(vm, f);
  if (f->rbuf_on && f->rbuf_pos < f->rbuf_len) {
    uint32_t take = f->rbuf_len - f->rbuf_pos;
    if (n >= 0 && take > (uint64_t)n) take = (uint32_t)n;
    sb.put(vm, f->rbuf + f->rbuf_pos, take);
    f->rbuf_pos += take;
    if (n >= 0) n -= (int64_t)take;
  }
  if (n < 0) {  // 全量
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), fp)) > 0) sb.put(vm, buf, (uint32_t)r);
  } else {
    while (n > 0) {
      size_t want = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf);
      size_t r = fread(buf, 1, want, fp);
      if (r == 0) break;
      sb.put(vm, buf, (uint32_t)r);
      n -= (int64_t)r;
    }
  }
  if (ferror(fp)) {
    clearerr(fp);
    pyl_error(vm, EXC_IO, "read failed");
  }
  if (f->binary) {
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return v_ptrv(b);
  }
  if (f->enc) {
    Str* s = pyl_codec_decode(vm, (const uint8_t*)sb.p, sb.len, f->enc, f->errs);
    sb.free_buf(vm);
    return v_ptrv(s);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_file_readline(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_readable(vm, f);
  Value line = file_readline_value(vm, f);  // binary → bytes / EOF → UNDEF
  if (line == VAL_UNDEF) {
    if (f->binary) return v_ptrv(pyl_new_bytes(vm, "", 0));
    return v_ptrv(pyl_str_new(vm, "", 0, false));
  }
  return line;
}
static Value m_file_readlines(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_readable(vm, f);
  List* out = pyl_new_list(vm);
  Value line;
  while ((line = file_readline_value(vm, f)) != VAL_UNDEF)
    list_push(vm, out, line);
  return v_ptrv(out);
}
static int file_seek64(FILE* fp, int64_t off, int whence);
// 写/截断前丢弃预读缓冲，并把底层流位置退回到逻辑位置（r+ 读写交错正确性）。
static void file_rbuf_sync(File* f, FILE* fp) {
  if (!f->rbuf_on || f->rbuf_len <= f->rbuf_pos) return;
  int64_t pending = (int64_t)(f->rbuf_len - f->rbuf_pos);
  f->rbuf_len = f->rbuf_pos = 0;
  (void)file_seek64(fp, -pending, SEEK_CUR);
}
static Value m_file_write(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "write");
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  if (!f->writable) pyl_error(vm, EXC_IO, "file not writable");
  Value dv = MARG(1);
  FILE* fp = file_stream(vm, f);
  file_rbuf_sync(f, fp);  // 读预读残留会让写入落在逻辑位置之后
  if (v_is_byteslike(dv)) {
    size_t w = file_write_checked(vm, fp, v_bl_data(dv), v_bl_len(dv));
    return pyl_int(vm, (int64_t)w);
  }
  {
    const uint8_t* p = nullptr;  // R12
    uint32_t n;
    if (pyl_buffer_view(vm, dv, &p, &n)) {
      size_t w = file_write_checked(vm, fp, p, n);
      return pyl_int(vm, (int64_t)w);
    }
  }
  Str* s = pyl_strvalue(vm, dv);
  file_check_open(vm, f);
  fp = file_stream(vm, f);
  file_rbuf_sync(f, fp);  // __str__ 重入期间文件可能被 seek/read，重新同步一次
  if (f->enc) {
    // 构造窗：__str__ 产物 s 无根跨 encode 分配窗——钉住
    Bytes* b = pyl_codec_encode(vm, s, f->enc, f->errs);  // 建议整文件单次 write，文档化差异
    size_t w2 = file_write_checked(vm, fp, b->data, b->len);
    return pyl_int(vm, (int64_t)w2);
  }
  size_t w = file_write_checked(vm, fp, s->data, s->len);
  return pyl_int(vm, (int64_t)w);
}
static Value m_file_writelines(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "writelines");
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  if (!f->writable) pyl_error(vm, EXC_IO, "file not writable");
  IterGuard ig(vm, MARG(1));  // L3：fresh T_ITER/元素跨 pyl_strvalue（__str__ 重入）双根
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    if (v_is_byteslike(out)) {
      file_check_open(vm, f);
      FILE* fp = file_stream(vm, f);
      file_rbuf_sync(f, fp);
      file_write_checked(vm, fp, v_bl_data(out), v_bl_len(out));
      continue;
    }
    Str* s = pyl_strvalue(vm, out);
    file_check_open(vm, f);
    FILE* fp = file_stream(vm, f);
    file_rbuf_sync(f, fp);  // 同 write：__str__ 期间可能发生 seek/read
    if (f->enc) {
      Bytes* b = pyl_codec_encode(vm, s, f->enc, f->errs);
      file_write_checked(vm, fp, b->data, b->len);
    } else {
      file_write_checked(vm, fp, s->data, s->len);
    }
  }
  return VAL_NONE;
}
static Value m_file_close(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  if (f->std) return VAL_NONE;
  if (!f->closed && f->fp) {
    fclose(f->fp);
    f->fp = nullptr;
    f->closed = 1;
  }
  return VAL_NONE;
}
static Value m_file_flush(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  errno = 0;
  if (fflush(file_stream(vm, f)) != 0) {
    if (errno) pyl_os_error(vm, errno);
    pyl_error(vm, EXC_IO, "flush failed");
  }
  return VAL_NONE;
}
// P1：Windows LLP64 的 long 是 32 位
static int file_seek64(FILE* fp, int64_t off, int whence) {
#ifdef _WIN32
  return _fseeki64(fp, off, whence);
#else
  return fseeko(fp, (off_t)off, whence);
#endif
}
static int64_t file_tell64(FILE* fp) {
#ifdef _WIN32
  return _ftelli64(fp);
#else
  return (int64_t)ftello(fp);
#endif
}
static Value m_file_seek(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "seek");
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  int64_t off, whence = 0;
  if (!v_as_int64(vm, MARG(1), &off)) pyl_error(vm, EXC_TYPE, "seek offset must be int");
  if (MNARG(2) && !v_as_int64(vm, MARG(2), &whence))
    pyl_error(vm, EXC_TYPE, "seek whence must be int");
  if (whence < 0 || whence > 2) pyl_error(vm, EXC_VALUE, "invalid whence");
  FILE* fp = file_stream(vm, f);
  if (f->rbuf_on) {
    // 软件缓冲协同——SEEK_CUR 须从逻辑位置起算（底层流位置在块读之后，未消费量先行扣减）；SEEK_SET/END 是绝对寻位，直接丢弃缓冲
    if (whence == 1 && f->rbuf_len > f->rbuf_pos) off -= (int64_t)(f->rbuf_len - f->rbuf_pos);
    f->rbuf_len = f->rbuf_pos = 0;
  }
  if (file_seek64(fp, off, (int)whence) != 0)
    pyl_os_error(vm, errno);
  return pyl_int(vm, file_tell64(fp));
}
static Value m_file_tell(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  // 软件缓冲里的未消费量不属于逻辑位置（二进制：字节精确）——扣减
  int64_t pending = (f->rbuf_on && f->rbuf_len > f->rbuf_pos)
                        ? (int64_t)(f->rbuf_len - f->rbuf_pos) : 0;
  return pyl_int(vm, file_tell64(file_stream(vm, f)) - pending);
}
static Value m_file_enter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return MSELF;
}
static Value m_file_exit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  return m_file_close(vm, args_base, nargs, Handle<Dict>());
}

// ---------------- v0.12：IOBase 方法补全 ----
static Value m_file_fileno(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  FILE* s = file_stream(vm, f);
  if (!s) pyl_error(vm, EXC_IO, "fileno: no underlying stream");
  return pyl_int(vm, (int64_t)_fileno(s));
}
static Value m_file_readable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return file_is_readable(f) ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_writable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return f->writable ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_seekable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return (f->fp != nullptr) ? VAL_TRUE : VAL_FALSE;  // std 流（fp 恒空）不可 seek
}
static Value m_file_isatty(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  FILE* s = file_stream(vm, f);
  return (s && _isatty(_fileno(s))) ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_truncate(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  if (!f->writable) pyl_error(vm, EXC_IO, "truncate: file not writable");
  FILE* s = file_stream(vm, f);
  if (!s) pyl_error(vm, EXC_IO, "truncate: no underlying stream");
  file_rbuf_sync(f, s);  // 缺省大小必须取逻辑位置，而非预读后的底层位置
  fflush(s);
  int64_t sz = file_tell64(s);  // 缺省=当前位置（64 位：见 file_seek64 注）
  if (MNARG(1) && !v_is_none(MARG(1)))
    if (!v_as_int64(vm, MARG(1), &sz))
      pyl_error(vm, EXC_TYPE, "truncate size must be int");
  if (sz < 0) pyl_error(vm, EXC_VALUE, "negative truncate size");
#ifdef _WIN32
  if (_chsize_s(_fileno(s), sz) != 0)
#else
  if (ftruncate(fileno(s), (off_t)sz) != 0)
#endif
    pyl_os_error(vm, errno);
  return pyl_int(vm, sz);
}

// ---------------- bytes / bytearray ----
// encode/decode 公共取参：encoding/errors 位置 + kw 双通道。输出 Value（调用方须挂根跨编码/解码）。
void codec_args(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw,
                Str* self_name, Value* enc, Value* errs) {
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value encv = v_ptrv(pyl_str_c(vm, "utf-8"));
  Value errsv = v_ptrv(pyl_str_c(vm, "strict"));
  Root<Value> penc(vm, encv), perrs(vm, errsv);
  Value v;
  if (MNARG(1)) {
    v = MARG(1);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "%s() encoding must be str", self_name->data);
    penc.rebind(v);
  }
  if (MNARG(2)) {
    v = MARG(2);
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "%s() errors must be str", self_name->data);
    perrs.rebind(v);
  }
  if (KW()) {
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "encoding"), &v) && !v_is_none(v)) {
      if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s() encoding must be str", self_name->data);
      penc.rebind(v);
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "errors"), &v) && !v_is_none(v)) {
      if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s() errors must be str", self_name->data);
      perrs.rebind(v);
    }
  }
  *enc = penc.get();
  *errs = perrs.get();
}
static Value m_str_encode(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Value encv, errsv;
  codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "encode"), &encv, &errsv);
  Root<Value> penc(vm, encv), perrs(vm, errsv);
  Value self = MSELF;
  return v_ptrv(pyl_codec_encode(vm, as_str(vm, self, "encode"),
                                 (Str*)v_ptr(penc.get()), (Str*)v_ptr(perrs.get())));
}
static Value m_bl_decode(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Value encv, errsv;
  codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "decode"), &encv, &errsv);
  Root<Value> penc(vm, encv), perrs(vm, errsv);
  Value self = MSELF;  // bytes|bytearray（方法表分发已保证）
  return v_ptrv(pyl_codec_decode(vm, v_bl_data(self), v_bl_len(self),
                                 (Str*)v_ptr(penc.get()), (Str*)v_ptr(perrs.get())));
}
static Value m_bl_hex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  Value self = MSELF;
  const char* H = PYL_HEX_LC;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  for (uint32_t i = 0; i < v_bl_len(self); i++) {
    uint8_t d = v_bl_data(self)[i];
    sb.putc1(vm, H[d >> 4]);
    sb.putc1(vm, H[d & 15]);
  }
  return v_ptrv(sb.finish(vm, false));
}
// ---- bytes/bytearray find 族：全字节单位，CPython 同义 ----
// 取针：bytes-like → 指针
static void bl_needle(VM& vm, Value v, const char* who,
                      const uint8_t** nd, uint32_t* nlen, uint8_t* one) {
  if (v_is_byteslike(v)) { *nd = v_bl_data(v); *nlen = v_bl_len(v); return; }
  {
    const uint8_t* p = nullptr;  // R12
    if (pyl_buffer_view(vm, v, &p, nlen)) { *nd = p; return; }
  }
  int64_t b;
  if (!v_as_int64(vm, v, &b))
    pyl_error(vm, EXC_TYPE, "%s: expected bytes-like or int", who);
  if (b < 0 || b > 255) pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
  *one = (uint8_t)b; *nd = one; *nlen = 1;
}
static int64_t bl_find_impl(Value self, const uint8_t* nd, uint32_t nlen,
                            int64_t st, int64_t en, bool rev) {
  if (nlen == 0) {
    if (en < st) return -1;
    return rev ? en : st;
  }
  if (en <= st) return -1;
  int64_t r = strfind::fastsearch((const char*)v_bl_data(self) + st, en - st, (const char*)nd,
                                  (int64_t)nlen, INT64_MAX,
                                  rev ? strfind::FAST_RSEARCH : strfind::FAST_SEARCH);
  return r < 0 ? -1 : r + st;
}
static Value m_bl_find(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "find");
  Value self = MSELF;
  uint8_t one; const uint8_t* nd; uint32_t nlen;
  bl_needle(vm, MARG(1), "find", &nd, &nlen, &one);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "find", &st, &en);
  return pyl_int(vm, bl_find_impl(self, nd, nlen, st, en, false));
}
static Value m_bl_rfind(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "rfind");
  Value self = MSELF;
  uint8_t one; const uint8_t* nd; uint32_t nlen;
  bl_needle(vm, MARG(1), "rfind", &nd, &nlen, &one);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "rfind", &st, &en);
  return pyl_int(vm, bl_find_impl(self, nd, nlen, st, en, true));
}
static Value m_bl_index(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value r = m_bl_find(vm, args_base, nargs, Handle<Dict>());
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_bl_rindex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value r = m_bl_rfind(vm, args_base, nargs, Handle<Dict>());
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_bl_count(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "count");
  Value self = MSELF;
  uint8_t one; const uint8_t* nd; uint32_t nlen;
  bl_needle(vm, MARG(1), "count", &nd, &nlen, &one);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "count", &st, &en);
  if (en < st) return pyl_int(vm, 0);
  if (nlen == 0) return pyl_int(vm, en - st + 1);  // CPython：空针=窗内字节数+1
  int64_t r = strfind::fastsearch((const char*)v_bl_data(self) + st, en - st, (const char*)nd,
                                  (int64_t)nlen, INT64_MAX, strfind::FAST_COUNT);
  return pyl_int(vm, r < 0 ? 0 : r);
}
// ---- bytes/bytearray 批量方法族 ----
// 决策表"高频小函数→C++"
static Value bl_ret(VM& vm, Value self, const uint8_t* p, uint32_t n) {
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(pyl_new_bytearray(vm, p, n));
  return v_ptrv(pyl_new_bytes(vm, p, n));
}
// 段拷入累积缓冲（同 m_ba_extend 快路径：64 位需求量防回绕 + reserve 后取针）
static void bl_push(VM& vm, ByteArray* b, Value v) {
  uint32_t n = v_bl_len(v);
  uint64_t need = (uint64_t)b->size + n;
  if (need > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
  bytearray_reserve(vm, b, (uint32_t)need);
  if (n) memcpy(b->data + b->size, v_bl_data(v), n);
  b->size += n;
}
static Value m_bl_upper(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  Value self = MSELF;
  ByteArray* b = pyl_new_bytearray(vm, v_bl_data(self), v_bl_len(self));
  for (uint32_t i = 0; i < b->size; i++)
    if (b->data[i] >= 'a' && b->data[i] <= 'z') b->data[i] = (uint8_t)(b->data[i] - 32);
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
static Value m_bl_lower(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  Value self = MSELF;
  ByteArray* b = pyl_new_bytearray(vm, v_bl_data(self), v_bl_len(self));
  for (uint32_t i = 0; i < b->size; i++)
    if (b->data[i] >= 'A' && b->data[i] <= 'Z') b->data[i] = (uint8_t)(b->data[i] + 32);
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
static Value m_bl_replace(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(2, "replace");
  Value self = MSELF;
  uint8_t o1, n1; const uint8_t* od; const uint8_t* nd; uint32_t olen, nlen;
  bl_needle(vm, MARG(1), "replace", &od, &olen, &o1);
  bl_needle(vm, MARG(2), "replace", &nd, &nlen, &n1);
  int64_t count = -1;
  if (MNARG(3) && !v_as_int64(vm, MARG(3), &count))
    pyl_error(vm, EXC_TYPE, "replace count must be int");
  const uint8_t* sd = v_bl_data(self);  // self 栈根 + 非搬移 GC：跨分配稳定（同 str.replace）
  uint32_t sl = v_bl_len(self);
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  uint32_t i = 0;
  int64_t done = 0;
  if (olen == 0) {
    // 空旧串（CPython 语义）：每字节前插入 to、末尾再补一次
    while (true) {
      if (count < 0 || done < count) {
        for (uint32_t k = 0; k < nlen; k++) bytearray_push(vm, b, nd[k]);
        done++;
      }
      if (i >= sl) break;
      bytearray_push(vm, b, sd[i]);
      i++;
    }
    if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
    return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
  }
  auto put = [&](const uint8_t* p, uint32_t n) {  // 段拷入累积缓冲（64 位需求量防回绕 + reserve 后取针）
    uint64_t need = (uint64_t)b->size + n;
    if (need > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    bytearray_reserve(vm, b, (uint32_t)need);
    if (n) memcpy(b->data + b->size, p, n);
    b->size += n;
  };
  while (i < sl) {
    int64_t hit = -1;
    if (count < 0 || done < count)
      hit = strfind::fastsearch((const char*)sd + i, (int64_t)sl - (int64_t)i, (const char*)od,
                                (int64_t)olen, INT64_MAX, strfind::FAST_SEARCH);
    if (hit < 0) {  // 无更多命中（或已达 count 上限）：余段整体拷入
      put(sd + i, sl - i);
      break;
    }
    put(sd + i, (uint32_t)hit);
    put(nd, nlen);
    i += (uint32_t)hit + olen;
    done++;
  }
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
static Value m_bl_join(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "join");
  (void)nargs;
  Value self = MSELF;
  bool self_is_ba = v_ptr(self)->tt == T_BYTEARRAY;  // 类型不变；先取，循环后不再解引用裸 self
  Root<Bytes> sep(vm, pyl_new_bytes(vm, v_bl_data(self), v_bl_len(self)));
  IterGuard ig(vm, MARG(1));  // 迭代器+元素双根（生成器源跨 resume）
  Root<List> parts(vm, pyl_new_list(vm));
  uint32_t idx = 0;
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    if (!v_is_byteslike(out))
      pyl_error(vm, EXC_TYPE, "sequence item %u: expected a bytes-like object, %s found",
                idx, pyl_type_name(vm, out));
    list_push(vm, parts, out);  // bytes-like 元素入根表（旧版靠 ig 持当前元素）
    idx++;
  }
  uint64_t total = 0;
  for (uint32_t i = 0; i < parts->size; i++) {
    if (i && sep->len) total += sep->len;
    total += v_bl_len(parts->items[i]);
  }
  if (total > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  bytearray_reserve(vm, b, (uint32_t)total);  // 单次预置——拷贝相零再分配（owner 裸针同 bl_replace 范式）
  uint32_t w = 0;
  for (uint32_t i = 0; i < parts->size; i++) {
    Value pv = parts->items[i];
    if (i && sep->len) {
      memcpy(b->data + w, sep->data, sep->len);
      w += sep->len;
    }
    uint32_t n = v_bl_len(pv);
    memcpy(b->data + w, v_bl_data(pv), n);
    w += n;
  }
  b->size = w;
  if (self_is_ba) return v_ptrv(b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
// 前缀/后缀判定（byte 单位窗；元素须 bytes 族——int/memoryview 不收，异于 find 族）
static bool bl_prefix_match(Value self, Value pfx, bool front, int64_t st, int64_t en) {
  if (!v_is_byteslike(pfx)) return false;  // 类型校验由调用方先行
  uint32_t pl = v_bl_len(pfx);
  if ((int64_t)pl > en - st) return false;
  const uint8_t* sd = v_bl_data(self);
  return front ? memcmp(sd + st, v_bl_data(pfx), pl) == 0
               : memcmp(sd + en - pl, v_bl_data(pfx), pl) == 0;
}
static Value bl_startswith_impl(VM& vm, uint32_t args_base, int nargs, bool front) {
  const char* who = front ? "startswith" : "endswith";
  MNEED(1, who);
  Value self = MSELF;
  Value a = MARG(1);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), who, &st, &en);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++) {
      if (!v_is_byteslike(tp->items[i]))
        pyl_error(vm, EXC_TYPE, "%s first arg must be bytes or a tuple of bytes, not %s",
                  who, pyl_type_name(vm, tp->items[i]));
      if (bl_prefix_match(self, tp->items[i], front, st, en)) return VAL_TRUE;
    }
    return VAL_FALSE;
  }
  if (!v_is_byteslike(a))
    pyl_error(vm, EXC_TYPE, "%s first arg must be bytes or a tuple of bytes, not %s",
              who, pyl_type_name(vm, a));
  return bl_prefix_match(self, a, front, st, en) ? VAL_TRUE : VAL_FALSE;
}
static Value m_bl_startswith(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  return bl_startswith_impl(vm, args_base, nargs, true);
}
static Value m_bl_endswith(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  return bl_startswith_impl(vm, args_base, nargs, false);
}
static Value m_bl_splitlines(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value self = MSELF;
  Root<Value> lpself(RootLocalTag{}, vm, self);  // bytearray 可搬：__bool__ 里可能被搬走（不只是缓冲搬迁）
  // 先求 keep：__bool__ 是脚本，可能 extend/缩容同一 bytearray 使缓冲搬迁；
  // 在它之后再取 data/len，避免用旧指针/旧长度读已释放缓冲。
  bool keep = MNARG(1) && pyl_truthy(vm, MARG(1));
  const uint8_t* d = v_bl_data(self);
  uint32_t len = v_bl_len(self);
  Root<List> out(vm, pyl_new_list(vm));
  uint32_t start = 0, i = 0;
  while (i < len) {
    uint8_t c = d[i];
    if (c != '\r' && c != '\n') { i++; continue; }
    uint32_t end = i;
    uint32_t next = i + 1;
    if (c == '\r' && next < len && d[next] == '\n') next++;
    if (keep) {
      // keepends：两段拼一行。用 GC 登记的 StrBuf（SbGuard 兜异常），避免 vector 在
      // list_push/bl_ret 的 OOM 长跳路径上泄漏。
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);
      sb.put(vm, (const char*)d + start, end - start);
      sb.put(vm, (const char*)d + i, next - i);  // 原行终止符（CRLF 两字节）
      list_push(vm, out, bl_ret(vm, self, (const uint8_t*)sb.p, sb.len));
    } else {
      list_push(vm, out, bl_ret(vm, self, d + start, end - start));
    }
    start = next;
    i = next;
  }
  if (start < len) list_push(vm, out, bl_ret(vm, self, d + start, len - start));
  return v_ptrv(out);
}

static Value m_bl_split(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Value self = MSELF;
  Root<Value> lpself(RootLocalTag{}, vm, self);  // bytearray 可搬：arg_maxsplit 的 __index__ 可搬走接收者
  int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
  List* out = pyl_new_list(vm);  // 必须在参数求值之后分配：否则 fresh 列表跨重入无根
  const uint8_t* sd = v_bl_data(self);  // 参数求值之后取：__index__ 可能 extend/缩容使缓冲搬迁
  uint32_t sl = v_bl_len(self);
  bool by_sep = MNARG(1) && MARG(1) != VAL_NONE;
  if (!by_sep) {  // 空白切（ASCII 空白集）
    auto isws = [](uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                                       c == 0x0b || c == 0x0c; };
    uint32_t i = 0;
    int64_t cuts = 0;
    while (i < sl) {
      while (i < sl && isws(sd[i])) i++;
      if (i >= sl) break;
      uint32_t st = i;
      if (maxsplit >= 0 && cuts >= maxsplit) {  // 上限：余段保留尾部空白
        if (st < sl) list_push(vm, out, bl_ret(vm, self, sd + st, sl - st));
        return v_ptrv(out);
      }
      while (i < sl && !isws(sd[i])) i++;
      list_push(vm, out, bl_ret(vm, self, sd + st, i - st));
      cuts++;
    }
    return v_ptrv(out);
  }
  Value sep = MARG(1);
  if (!v_is_byteslike(sep))
    pyl_error(vm, EXC_TYPE, "split: separator must be bytes-like");
  uint32_t spl = v_bl_len(sep);
  if (spl == 0) pyl_error(vm, EXC_VALUE, "empty separator");
  const uint8_t* spd = v_bl_data(sep);
  uint32_t i = 0;
  int64_t cuts = 0;
  while (true) {
    if (maxsplit >= 0 && cuts >= maxsplit) {
      list_push(vm, out, bl_ret(vm, self, sd + i, sl - i));
      return v_ptrv(out);
    }
    uint32_t st = i;
    int64_t hit = strfind::fastsearch((const char*)sd + i, (int64_t)sl - (int64_t)i,
                                      (const char*)spd, (int64_t)spl, INT64_MAX,
                                      strfind::FAST_SEARCH);
    if (hit < 0) {  // 无更多定界：余段入列
      list_push(vm, out, bl_ret(vm, self, sd + st, sl - st));
      return v_ptrv(out);
    }
    i += (uint32_t)hit;
    list_push(vm, out, bl_ret(vm, self, sd + st, i - st));
    i += spl;
    cuts++;
  }
}
// fromhex 公共解析（bytes / bytearray 两入口）——CPython _PyBytes_FromHex 同型：
// 每个字节前可 skip 一段 ASCII 空白（\t\n\v\f\r 空格），但两个半字节之间不得有空白；
// 半字节落单 → 奇数位错误，非十六进制/非 ASCII → 位置错误（原串下标）。
static inline bool hex_isspace(uint8_t c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}
static void parse_hex_into(VM& vm, const uint8_t* p, uint32_t n, ByteArray* b) {
  uint32_t i = 0;
  while (i < n) {
    while (i < n && hex_isspace(p[i])) i++;
    if (i >= n) break;
    int top = pyl_hexval((char)p[i]);
    if (top < 0)
      pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", i);
    i++;
    if (i >= n)
      pyl_error(vm, EXC_VALUE, "fromhex() arg must contain an even number of hexadecimal digits");
    int bot = pyl_hexval((char)p[i]);
    if (bot < 0)
      pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", i);
    i++;
    bytearray_push(vm, b, (uint8_t)((top << 4) | bot));
  }
}
// fromhex 实参取串：str 或 buffer（bytes/bytearray/memoryview；3.15 起接受 bytes-like）
static void fromhex_arg(VM& vm, Value v, const uint8_t** p, uint32_t* n, Value* keep) {
  *keep = VAL_NONE;
  if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
    Str* s = (Str*)v_ptr(v);
    *p = (const uint8_t*)s->data;
    *n = s->len;
    return;
  }
  if (v_is_byteslike(v)) {
    *p = v_bl_data(v);
    *n = v_bl_len(v);
    return;
  }
  if (v_is_memview(v)) {
    MemView* m = (MemView*)v_ptr(v);
    mv_check_live(vm, m);
    Bytes* flat = mv_to_bytes_flat(vm, m, false);
    *keep = v_ptrv(flat);
    *p = (const uint8_t*)flat->data;
    *n = flat->len;
    return;
  }
  pyl_error(vm, EXC_TYPE, "fromhex() argument must be str or bytes-like, not %s",
            pyl_type_name(vm, v));
}
// bytes.fromhex('6162') → b'ab'（注册进 bytes 类型 dict——类方法形态）
static Value m_bytes_fromhex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "fromhex() takes exactly one argument");
  const uint8_t* p = nullptr;
  uint32_t n = 0;
  Value keep = VAL_NONE;
  fromhex_arg(vm, ARG(0), &p, &n, &keep);
  // nogc: keep（memview 扁平化产物）与 b 未根，但到使用/返回之间无 safepoint
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  parse_hex_into(vm, p, n, b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
// bytearray.fromhex('6162') → bytearray(b'ab')（Phase A 内建字节原语）
static Value m_bytearray_fromhex(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "fromhex() takes exactly one argument");
  const uint8_t* p = nullptr;
  uint32_t n = 0;
  Value keep = VAL_NONE;
  fromhex_arg(vm, ARG(0), &p, &n, &keep);
  // nogc: keep（memview 扁平化产物）与 b 未根，但到使用/返回之间无 safepoint
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  parse_hex_into(vm, p, n, b);
  return v_ptrv(b);
}

// ---------------- int：bit_length / to_bytes / from_bytes ----------------
static bool int_byteorder_little(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s() byteorder must be str, not '%s'", who, pyl_type_name(vm, v));
  Str* s = (Str*)v_ptr(v);
  if (s->len == 6 && memcmp(s->data, "little", 6) == 0) return true;
  if (s->len == 3 && memcmp(s->data, "big", 3) == 0) return false;
  pyl_error(vm, EXC_VALUE, "byteorder must be either 'little' or 'big'");
}
static Value m_int_bit_length(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base;
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "bit_length() takes no arguments (%d given)", nargs - 1);
  Value self = MSELF;
  int64_t i;
  if (v_as_int64(vm, self, &i)) {  // int48 / bool / Int64
    uint64_t m = i < 0 ? (uint64_t)(-(i + 1)) + 1 : (uint64_t)i;
    int64_t bits = 0;
    while (m) { bits++; m >>= 1; }
    return pyl_int(vm, bits);
  }
  BigInt* b = bi_of_value(vm, self);
  if (b->len == 0) return pyl_int(vm, 0);
  // 快速路径：直接按十进制肢估位长（base 10^9）；仅当估计贴近 2 的幂边界时回退精确字节转换
  if (b->len == 1) {
    uint64_t m = b->limbs[0];
    int64_t bits = 0;
    while (m) { bits++; m >>= 1; }
    return pyl_int(vm, bits);
  }
  if (b->len == 2) {
    uint64_t m = (uint64_t)b->limbs[1] * 1000000000ull + b->limbs[0];
    int64_t bits = 0;
    while (m) { bits++; m >>= 1; }
    return pyl_int(vm, bits);
  }
  {
    uint64_t top = (uint64_t)b->limbs[b->len - 1] * 1000000000ull + b->limbs[b->len - 2];
    long double est = std::log2((long double)top) +
                      (long double)(b->len - 2) * 29.897352853986263L;
    long double ip = std::floor(est);
    long double frac = est - ip;
    // est 由截断高肢推导（略小于真 log2）且有舍入误差：贴近整数边界时回退精确路径
    if (frac > 0.00001L && frac < 0.99999L) return pyl_int(vm, (int64_t)ip + 1);
  }
  Bytes* mag = bi_mag_bytes(vm, b);
  // nogc: mag 未根，但到 pyl_int 之间无 safepoint
  int64_t bits = (int64_t)mag->len * 8;
  uint8_t top = mag->data[0];
  while (!(top & 0x80)) { bits--; top = (uint8_t)(top << 1); }
  return pyl_int(vm, bits);
}
// int.to_bytes(length=1, byteorder='big', *, signed=False)
static Value m_int_to_bytes(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "to_bytes() takes at most 3 arguments (%d given)", nargs - 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value lengthv = VAL_UNDEF, byteorderv = VAL_UNDEF, signedv = VAL_UNDEF, kv;
  Root<Value> lplen(RootLocalTag{}, vm, lengthv), lpbo(RootLocalTag{}, vm, byteorderv), lpsign(RootLocalTag{}, vm, signedv);
  if (nargs >= 2) lengthv = ARG(1);
  if (nargs >= 3) byteorderv = ARG(2);
  if (KW()) {
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "length"), &kv)) {
      if (lengthv != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "to_bytes() got multiple values for argument 'length'");
      lengthv = kv;
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "byteorder"), &kv)) {
      if (byteorderv != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "to_bytes() got multiple values for argument 'byteorder'");
      byteorderv = kv;
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "signed"), &kv)) signedv = kv;
  }
  int64_t length = 1;
  if (lengthv != VAL_UNDEF) {
    if (!v_as_int64(vm, lengthv, &length))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, lengthv));
    if (length < 0) pyl_error(vm, EXC_VALUE, "length cannot be negative");
    if (length > 0x7FFFFFF0ll) pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
  }
  bool little = byteorderv != VAL_UNDEF ? int_byteorder_little(vm, byteorderv, "to_bytes") : false;
  bool signed_ = signedv != VAL_UNDEF && v_truthy_raw(signedv);
  Value self = MSELF;
  if (!v_is_int_kind(vm, self) && !v_is_bigint(self))
    pyl_error(vm, EXC_TYPE, "descriptor 'to_bytes' requires a 'int' object but received a '%s'",
              pyl_type_name(vm, self));
  BigInt* b = bi_of_value(vm, self);
  if (!signed_ && b->neg) pyl_error(vm, EXC_OVERFLOW, "can't convert negative int to unsigned");
  Bytes* out = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)length);
  out->len = (uint32_t)length;
  out->hash = 0;
  Root<Value> pg(vm, v_ptrv(out));
  if (!bi_fill_be(vm, b, (uint8_t*)out->data, (uint32_t)length))
    pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
  if (signed_ && length > 0) {
    bool top = (((const uint8_t*)out->data)[0] & 0x80) != 0;
    if (!b->neg) {
      if (top) pyl_error(vm, EXC_OVERFLOW, "int too big to convert");  // 正值占满符号位
    } else {
      bool exactly_min = ((const uint8_t*)out->data)[0] == 0x80;
      for (int64_t i = 1; exactly_min && i < length; i++)
        if (((const uint8_t*)out->data)[i] != 0) exactly_min = false;
      if (top && !exactly_min) pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
      // 负数：length 字节二补码 = ~|v| + 1
      uint8_t* p = (uint8_t*)out->data;
      for (int64_t i = 0; i < length; i++) p[i] = (uint8_t)~p[i];
      int carry = 1;
      for (int64_t i = length; i-- > 0 && carry;) {
        int s = p[i] + carry;
        p[i] = (uint8_t)s;
        carry = s >> 8;
      }
    }
  }
  if (little) {  // 大端结果整体反转
    uint8_t* p = (uint8_t*)out->data;
    for (int64_t i = 0, j = length - 1; i < j; i++, j--) {
      uint8_t t = p[i]; p[i] = p[j]; p[j] = t;
    }
  }
  return v_ptrv(out);
}
// int.from_bytes(bytes, byteorder='big', *, signed=False)（W_CLASSMETHOD：ARG(0)=cls）
static Value m_int_from_bytes(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "from_bytes() missing required argument 'bytes' (pos 1)");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "from_bytes() takes at most 2 arguments (%d given)", nargs - 1);
  Root<Value> pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Value datav = ARG(1), byteorderv = VAL_UNDEF, signedv = VAL_UNDEF, kv;
  Root<Value> lpdata(RootLocalTag{}, vm, datav), lpbo(RootLocalTag{}, vm, byteorderv), lpsign(RootLocalTag{}, vm, signedv);
  if (nargs >= 3) byteorderv = ARG(2);
  if (KW()) {
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "byteorder"), &kv)) {
      if (byteorderv != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "from_bytes() got multiple values for argument 'byteorder'");
      byteorderv = kv;
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "signed"), &kv)) signedv = kv;
  }
  bool little = byteorderv != VAL_UNDEF ? int_byteorder_little(vm, byteorderv, "from_bytes") : false;
  bool signed_ = signedv != VAL_UNDEF && v_truthy_raw(signedv);
  const uint8_t* p = nullptr;
  uint32_t n = 0;
  Value pinv = VAL_NONE;
  if (v_is_byteslike(datav)) {
    p = v_bl_data(datav);
    n = v_bl_len(datav);
  } else if (v_is_memview(datav)) {
    MemView* m = (MemView*)v_ptr(datav);
    mv_check_live(vm, m);
    Bytes* flat = mv_to_bytes_flat(vm, m, false);
    pinv = v_ptrv(flat);
    p = (const uint8_t*)flat->data;
    n = flat->len;
  } else {
    pyl_error(vm, EXC_TYPE, "cannot convert '%s' object to bytes", pyl_type_name(vm, datav));
  }
  Root<Value> pg(vm, pinv);
  bool neg = false;
  std::vector<uint8_t> comp;
  if (signed_ && n > 0 && (p[little ? n - 1 : 0] & 0x80)) {  // 最高位为 1：二补码负数
    neg = true;
    comp.assign(p, p + n);
    for (uint32_t i = 0; i < n; i++) comp[i] = (uint8_t)~comp[i];
    int carry = 1;
    if (little) {  // 小端：LSB 在下标 0
      for (uint32_t i = 0; i < n && carry; i++) {
        int s = comp[i] + carry;
        comp[i] = (uint8_t)s;
        carry = s >> 8;
      }
    } else {
      for (uint32_t i = n; i-- > 0 && carry;) {
        int s = comp[i] + carry;
        comp[i] = (uint8_t)s;
        carry = s >> 8;
      }
    }
    p = comp.data();
  }
  BigInt* b = bi_from_mag_bytes(vm, p, n, little);
  if (neg && b->len) b->neg = 1;
  Value r = bi_canonical(vm, b);
  // CPython：type != int 时返回 type(result)（bool.from_bytes(b'\x05') → True；
  // 脚本 int 子类同理走构造器）。
  Value cls = ARG(0);
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE && cls != v_ptrv(vm.prim_types[PK_INT])) {
    Value a[1] = {r};
    return pyl_call(vm, cls, a, 1);
  }
  return r;
}
static Value m_ba_append(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "append");
  (void)nargs;  // 绑定方法：self=ARG(0)、值=ARG(1)（按索引取参，同 zfill 约定）
  Root<Value> pb(vm, MSELF);  // bytearray 可搬：__index__/v_as_int64 可跑用户代码
  int64_t v;
  if (!v_as_int64(vm, ARG(1), &v))
    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
              pyl_type_name(vm, ARG(1)));
  if (v < 0 || v > 255) pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
  bytearray_push(vm, (ByteArray*)v_ptr(pb.get()), (uint8_t)v);
  return VAL_NONE;
}
static Value m_ba_extend(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  MNEED(1, "extend");
  (void)nargs;
  ByteArray* b = (ByteArray*)v_ptr(MSELF);
  Value src = ARG(1);
  if (v_is_byteslike(src)) {  // 快路径：整段拷贝
    uint32_t n = v_bl_len(src);
    if (b->exports && n)  // 本轮：导出期禁变长（空段 extend 不变长，放行——CPython 同）
      bytearray_check_resize(vm, b);
    uint64_t need = (uint64_t)b->size + n;
    if (need > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    bytearray_reserve(vm, b, (uint32_t)need);
    if (n) memcpy(b->data + b->size, v_bl_data(src), n);
    b->size += n;
    return VAL_NONE;
  }
  Root<Value> pin(vm, MSELF);  // 迭代源可为生成器：跨 resume 挂根（接收者防御钉）
  IterGuard ig(vm, src);
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    int64_t v;
    if (!v_as_int64(vm, out, &v))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                pyl_type_name(vm, out));
    if (v < 0 || v > 255) pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
    // 接收者可搬：每轮从根槽重取（rebind 只写槽，C 裸指针不会跟着更新）
    bytearray_push(vm, (ByteArray*)v_ptr(pin.get()), (uint8_t)v);
  }
  return VAL_NONE;
}

// ---- 内建继承：dict / list / tuple / set 的子类 ----
// 子类实例携带一个该种内建值作载荷（Instance.payload）。
enum : uint8_t {
  FW_LEN, FW_CONTAINS, FW_ITER, FW_GETITEM, FW_SETITEM, FW_DELITEM,
  FW_REPR, FW_REPR_NAMED,  // 后者：set 子类的 repr 带类名，S({1, 2})
  FW_EQ, FW_LT, FW_LE, FW_GT, FW_GE, FW_HASH,
  FW_ARITH, FW_RARITH,     // 二元运算（aop = Op）：self 在左 / self 在右
  FW_NEW_EMPTY, FW_NEW_TUPLE,  // __new__(cls) / __new__(cls[, iterable])
  FW_NEW_VALUE,            // __new__(cls, *args)：标量内建子类（str/bytes/bytearray/int/float）
  FW_INIT_FILL,            // __init__(self, *args, **kw)：由构造实参填充载荷
  FW_INIT_NOOP,            // __init__(self, *args, **kw)：标量载荷已由 __new__ 填好
  FW_STR, FW_BOOL,         // __str__ / __bool__：返回载荷的 str / 真值
  FW_PAYLOAD               // __int__/__float__/__index__：直接返回载荷
};
// 槽位描述符（编译期常量表的一项；Native.user 指向它）
struct SlotDesc { uint8_t fw; uint8_t kind; uint8_t aop; const char* name; };

static const char* payload_owner(VM& vm, uint8_t kind) {
  Type* t = vm.prim_types[kind];
  return t && t->name ? t->name->data : "?";
}

// 内建方法可见的 self：该内建类型的裸值，或其子类实例（换成载荷）。
static Value payload_self(VM& vm, Value self, uint8_t kind, const char* mname) {
  if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(self);
    if (in->type->payload_kind == kind && inst_payload(in) != VAL_UNDEF) return inst_payload(in);
  } else if (pyl_prim_kind(vm, self) == kind &&
             !(v_is_ptr(self) && v_ptr(self)->tt == T_SET && ((Set*)v_ptr(self))->frozen)) {
    return self;  // 裸内建值（frozenset 与 set 同种类，但不接收 set 的方法）
  }
  pyl_error(vm, EXC_TYPE, "descriptor '%s' for '%s' objects doesn't apply to a '%s' object",
            mname, payload_owner(vm, kind), pyl_type_name(vm, self));
  return VAL_NONE;
}

// 二元运算 / 比较的对侧：同种载荷的子类实例换成载荷（其余原样）
static Value payload_peer(VM& vm, Value v, uint8_t kind) {
  (void)vm;
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    if (in->type->payload_kind == kind && inst_payload(in) != VAL_UNDEF) return inst_payload(in);
  }
  return v;
}

// __new__(cls[, iterable])：cls 是内建类型自身 → 裸的空容器（dict.__new__(dict) 得 {}）
static Value payload_new(VM& vm, const SlotDesc* sd, uint32_t args_base, int nargs) {
  int off = 0;
  if (nargs > 0 && v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_INSTANCE) off = 1;
  Type* cls = nullptr;
  if (nargs > off && v_is_ptr(ARG(off)) && v_ptr(ARG(off))->tt == T_TYPE)
    cls = (Type*)v_ptr(ARG(off));
  Type* bt = vm.prim_types[sd->kind];
  const char* bn = payload_owner(vm, sd->kind);
  if (!cls || (cls != bt && cls->payload_kind != sd->kind))
    pyl_error(vm, EXC_TYPE, "%s.__new__(%s): %s is not a subtype of %s", bn,
              cls && cls->name ? cls->name->data : "?",
              cls && cls->name ? cls->name->data : "?", bn);
  Value payload;
  if (sd->fw == FW_NEW_VALUE) {
    // 标量内建：把 (cls, *args) 去掉 cls 后交给基类型构造器（off 可为 1：绑定形态多一个 self 槽；审计-11 M12）
    Value base = v_ptrv(bt);
    uint32_t n = nargs > off + 1 ? (uint32_t)(nargs - off - 1) : 0;
    payload = pyl_call(vm, base, n ? vm.co->stack + args_base + off + 1 : nullptr, n);
  } else if (sd->fw == FW_NEW_TUPLE) {
    if (nargs > off + 2)
      pyl_error(vm, EXC_TYPE, "tuple expected at most 1 argument, got %d", nargs - off - 1);
    Root<List> items(vm, pyl_new_list(vm));
    if (nargs == off + 2) {
      IterGuard ig(vm, ARG(off + 1));
      Value v;
      while (true) {
        if (!ig.next(&v)) break;
        list_push(vm, items, v);
      }
    }
    payload = v_ptrv(pyl_new_tuple(vm, items->items, items->size));
  } else {
    GCObject* c = sd->kind == PK_DICT   ? (GCObject*)pyl_new_dict(vm)
                  : sd->kind == PK_LIST ? (GCObject*)pyl_new_list(vm)
                                        : (GCObject*)pyl_new_set(vm, false);
    payload = v_ptrv(c);
  }
  if (cls == bt) return payload;
  Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
  in->type = cls;
  gc_note_instance_finalizable(vm, (GCObject*)in);
  in->attrs_version = 0;  // gc_alloc 不清零：字段逐一初始化
  in->attrs = nullptr;
  inst_set_payload(vm, in, payload);  // 扩展块惰性建（内建载荷）
  return v_ptrv(in);
}

// __init__(self, *args, **kw)
static Value payload_init_fill(VM& vm, const SlotDesc* sd, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Value p = payload_self(vm, ARG(0), sd->kind, "__init__");
  if (nargs == 1 && !kw) return VAL_NONE;
  Root<Value> pp(vm, p);
  Value tmp = pyl_call_kw(vm, v_ptrv(vm.prim_types[sd->kind]), vm.co->stack + args_base + 1,
                          (uint32_t)(nargs - 1), kw);
  Root<Value> pt(vm, tmp);  // 构造器产物：跨下方原地填装/重入保活（调用后才产生，无需 rebind）
  if (sd->kind == PK_DICT) {
    for (uint32_t i = 0; i < ((Dict*)v_ptr(pt.get()))->esize; i++) {  // 源/目标跨键 __hash__ 重入：每轮重取
      Dict* src = (Dict*)v_ptr(pt.get());
      if (src->entries[i].k == VAL_UNDEF) continue;
      Value k = src->entries[i].k, v = src->entries[i].v;
      Root<Value> pk(vm, k);  // 只作 dict_set 调用窗的存活根：同行实参，调用后不再读
      Root<Value> pv(vm, v);
      dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(pp.get())), k, v);
    }
  } else if (sd->kind == PK_LIST) {
    for (uint32_t i = 0; i < ((List*)v_ptr(pt.get()))->size; i++) {  // list_push 不重入；每轮重取仅防缓冲扩容期外部搬迁
      List* src = (List*)v_ptr(pt.get());
      list_push(vm, (List*)v_ptr(pp.get()), src->items[i]);
    }
  } else {
    for (uint32_t i = 0; i < ((Set*)v_ptr(pt.get()))->items->esize; i++) {  // set_add 可跑键 __hash__：每轮重取源/目标
      Set* src = (Set*)v_ptr(pt.get());
      if (src->items->entries[i].k == VAL_UNDEF) continue;
      Value k = src->items->entries[i].k;
      Root<Value> pk(vm, k);
      set_add(vm, ::pyl::root_arg(vm, (Set*)v_ptr(pp.get())), k);
    }
  }
  return VAL_NONE;
}

static Value slot_forward(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Value cv = vm.co->stack[args_base - 1];  // 被调槽（调用约定）
  if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE || ((Native*)v_ptr(cv))->fn != slot_forward)
    pyl_error(vm, EXC_RUNTIME, "internal: slot forwarder called without itself in the callee slot");
  Native* n = (Native*)v_ptr(cv);
  const SlotDesc* sd = (const SlotDesc*)n->user;
  const char* nm = n->name ? n->name->data : "?";
  if (sd->fw == FW_NEW_EMPTY || sd->fw == FW_NEW_TUPLE || sd->fw == FW_NEW_VALUE)
    return payload_new(vm, sd, args_base, nargs);
  auto need = [&](int k) {  // 除 self 外的实参个数
    if (nargs != k)
      pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object needs %d argument%s", nm,
                payload_owner(vm, sd->kind), k - 1, k == 2 ? "" : "s");
  };
  if (nargs < 1) {
    if (sd->fw == FW_GETITEM)  // CPython 3.15 的下标 wrapper 缺参按 "unbound method" 报
      pyl_error(vm, EXC_TYPE, "unbound method %s.%s() needs an argument", payload_owner(vm, sd->kind), nm);
    pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object needs an argument", nm,
              payload_owner(vm, sd->kind));
  }
  Value self = ARG(0);
  if (sd->fw == FW_INIT_FILL) return payload_init_fill(vm, sd, args_base, nargs, kw);
  if (sd->fw == FW_INIT_NOOP) return VAL_NONE;
  Value p;
  // frozenset 本身的只读方法（__len__/__contains__/…）：self 即载荷（frozen set 不可变、且不可继承）
  if (sd->kind == PK_SET && v_is_ptr(self) && v_ptr(self)->tt == T_SET &&
      ((Set*)v_ptr(self))->frozen)
    p = self;
  else p = payload_self(vm, self, sd->kind, nm);
  switch (sd->fw) {
    case FW_LEN: return pyl_len_val(vm, pyl_len(vm, p));
    case FW_CONTAINS: need(2); return pyl_contains(vm, ARG(1), p) ? VAL_TRUE : VAL_FALSE;
    case FW_ITER: return pyl_getiter(vm, p);
    case FW_GETITEM: need(2); return pyl_getitem(vm, p, ARG(1));
    case FW_SETITEM: need(3); pyl_setitem(vm, p, ARG(1), ARG(2)); return VAL_NONE;
    case FW_DELITEM: need(2); pyl_delitem(vm, p, ARG(1)); return VAL_NONE;
    case FW_REPR: return v_ptrv(pyl_repr(vm, p));
    case FW_STR: return v_ptrv(pyl_strvalue(vm, p));
    case FW_BOOL: return v_truthy_raw(p) ? VAL_TRUE : VAL_FALSE;
    case FW_PAYLOAD: return p;
    case FW_REPR_NAMED: {
      // self 可搬：pyl_repr 跑用户 __repr__（搬迁 GC），之后不得再读裸 Value；先取 Type*（不搬）
      bool is_inst = v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE;
      Type* st = is_inst ? ((Instance*)v_ptr(self))->type : nullptr;
      Str* r = pyl_repr(vm, p);
      if (!is_inst) return v_ptrv(r);
      return v_ptrv(pyl_str_fmt(vm, "%s(%s)", st->name ? st->name->data : "?", r->data));
    }
    case FW_EQ: need(2); return pyl_eq(vm, p, payload_peer(vm, ARG(1), sd->kind)) ? VAL_TRUE : VAL_FALSE;
    case FW_LT: case FW_LE: case FW_GT: case FW_GE: {
      need(2);
      Value o = payload_peer(vm, ARG(1), sd->kind);
      if (sd->kind != PK_SET) {  // tuple：字典序
        int c = pyl_cmp(vm, p, o);
        return (sd->fw == FW_LT ? c < 0 : sd->fw == FW_LE ? c <= 0 : sd->fw == FW_GT ? c > 0 : c >= 0)
                   ? VAL_TRUE : VAL_FALSE;
      }
      if (!(v_is_ptr(o) && v_ptr(o)->tt == T_SET))
        pyl_error(vm, EXC_TYPE, "'%s' not supported between instances of '%s' and '%s'",
                  sd->fw == FW_LT ? "<" : sd->fw == FW_LE ? "<=" : sd->fw == FW_GT ? ">" : ">=",
                  pyl_type_name(vm, self), pyl_type_name(vm, o));
      Root<Value> lpp(RootLocalTag{}, vm, p), lpo(RootLocalTag{}, vm, o);
      bool sub = pyl_set_subset(vm, p, o), sup = pyl_set_subset(vm, o, p);
      bool r = sd->fw == FW_LT ? sub && !sup : sd->fw == FW_LE ? sub : sd->fw == FW_GT ? sup && !sub : sup;
      return r ? VAL_TRUE : VAL_FALSE;
    }
    case FW_HASH: return pyl_int(vm, (int64_t)pyl_hash(vm, p));  // 属性形态；hash 本身见 pyl_hash
    case FW_ARITH: case FW_RARITH: {
      need(2);
      Value o = payload_peer(vm, ARG(1), sd->kind);
      return sd->fw == FW_ARITH ? pyl_arith(vm, (Op)sd->aop, p, o) : pyl_arith(vm, (Op)sd->aop, o, p);
    }
    default: return VAL_NONE;
  }
}

// 方法表方法的蹦床（类字典里的 append / get / …）：self 换成载荷后转调真身（按名从方法表取）。
static Value method_trampoline(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  Value cv = vm.co->stack[args_base - 1];  // 被调槽（调用约定）
  if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE || ((Native*)v_ptr(cv))->fn != method_trampoline)
    pyl_error(vm, EXC_RUNTIME, "internal: method trampoline called without itself in the callee slot");
  Native* n = (Native*)v_ptr(cv);
  uint8_t kind = (uint8_t)((uintptr_t)n->user - 1);
  const char* nm = n->name ? n->name->data : "?";
  if (nargs < 1)  // CPython 3.15 同文案（方法描述符）
    pyl_error(vm, EXC_TYPE, "unbound method %s.%s() needs an argument", payload_owner(vm, kind), nm);
  Value self = ARG(0);
  Value p = payload_self(vm, self, kind, nm);
  Value mv = VAL_UNDEF;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[kind]), n->name, &mv) || !v_is_ptr(mv) ||
      v_ptr(mv)->tt != T_NATIVE)
    pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object is not bound", nm, payload_owner(vm, kind));
  Root<Value> pi(vm, self);
  vm.co->stack[args_base] = p;
  return ((Native*)v_ptr(mv))->fn(vm, args_base, nargs, kw);
}

// slice.indices(length) → (start, stop, step)：钳位规约复用 object.cpp slice_bounds（Unpack+Adjust 等价）；
// length 须非负 int（None/float/BigInt 拒收——CPython 文案同源，BigInt 为文档化偏差）
static Value m_slice_indices(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "slice.indices() takes exactly one argument (%d given)",
              nargs < 1 ? 0 : nargs - 1);
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_SLICE))
    pyl_error(vm, EXC_TYPE, "descriptor 'indices' for 'slice' objects doesn't apply to a '%s' object",
              pyl_type_name(vm, MSELF));
  if (v_is_none(MARG(1)))
    pyl_error(vm, EXC_TYPE, "'NoneType' object cannot be interpreted as an integer");
  int64_t len;
  if (!v_as_int64(vm, MARG(1), &len))
    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
  if (len < 0)
    pyl_error(vm, EXC_VALUE, "length should not be negative");
  return pyl_slice_indices(vm, ::pyl::root_arg(vm, (Slice*)v_ptr(MSELF)), len);
}

// dict.fromkeys(iterable, value=None)：类方法（挂类字典的 classmethod 包装）
static Value m_dict_fromkeys(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2)
    pyl_error(vm, EXC_TYPE, "fromkeys expected at least 1 argument, got %d", nargs - 1 < 0 ? 0 : nargs - 1);
  Value fill = nargs >= 3 ? ARG(2) : VAL_NONE;
  Root<Value> pf(vm, fill);
  bool is_base = v_is_ptr(ARG(0)) && v_ptr(ARG(0)) == (GCObject*)vm.prim_types[PK_DICT];
  Value obj = is_base ? v_ptrv(pyl_new_dict(vm)) : pyl_call(vm, ARG(0), nullptr, 0);
  Root<Value> po(RootLocalTag{}, vm, obj);  // obj 跨 ig.next/迭代重入需随搬迁更新
  IterGuard ig(vm, ARG(1));
  Value k;
  while (true) {
    if (!ig.next(&k)) break;
    Root<Value> pk(vm, k);
    if (is_base) dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(obj)), pk.get(), pf.get());
    else pyl_setitem(vm, obj, pk.get(), pf.get());
  }
  return obj;
}

// 槽位转发器 + 方法蹦床挂进 dict / list / tuple / set 的类字典（一次，随方法表登记）
static void rt_register_payload_types(VM& vm) {
  // 槽位描述符：编译期常量表（Native.user 指向其中一项，进程期只读）
#define SLOT(kind, fw, aop, name) {fw, (uint8_t)(kind), (uint8_t)(aop), name}
  static const SlotDesc SLOTS[] = {
      SLOT(PK_DICT, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_DICT, FW_INIT_FILL, 0, "__init__"),
      SLOT(PK_DICT, FW_LEN, 0, "__len__"), SLOT(PK_DICT, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_DICT, FW_ITER, 0, "__iter__"), SLOT(PK_DICT, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_DICT, FW_SETITEM, 0, "__setitem__"), SLOT(PK_DICT, FW_DELITEM, 0, "__delitem__"),
      SLOT(PK_DICT, FW_REPR, 0, "__repr__"), SLOT(PK_DICT, FW_EQ, 0, "__eq__"),
      SLOT(PK_DICT, FW_ARITH, OP_BOR, "__or__"), SLOT(PK_DICT, FW_RARITH, OP_BOR, "__ror__"),

      SLOT(PK_LIST, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_LIST, FW_INIT_FILL, 0, "__init__"),
      SLOT(PK_LIST, FW_LEN, 0, "__len__"), SLOT(PK_LIST, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_LIST, FW_ITER, 0, "__iter__"), SLOT(PK_LIST, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_LIST, FW_SETITEM, 0, "__setitem__"), SLOT(PK_LIST, FW_DELITEM, 0, "__delitem__"),
      SLOT(PK_LIST, FW_REPR, 0, "__repr__"), SLOT(PK_LIST, FW_EQ, 0, "__eq__"),
      SLOT(PK_LIST, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_LIST, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_LIST, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_LIST, FW_RARITH, OP_MUL, "__rmul__"),

      SLOT(PK_TUPLE, FW_NEW_TUPLE, 0, "__new__"),
      SLOT(PK_TUPLE, FW_LEN, 0, "__len__"), SLOT(PK_TUPLE, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_TUPLE, FW_ITER, 0, "__iter__"), SLOT(PK_TUPLE, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_TUPLE, FW_REPR, 0, "__repr__"), SLOT(PK_TUPLE, FW_EQ, 0, "__eq__"),
      SLOT(PK_TUPLE, FW_LT, 0, "__lt__"), SLOT(PK_TUPLE, FW_LE, 0, "__le__"),
      SLOT(PK_TUPLE, FW_GT, 0, "__gt__"), SLOT(PK_TUPLE, FW_GE, 0, "__ge__"),
      SLOT(PK_TUPLE, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_TUPLE, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_TUPLE, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_TUPLE, FW_RARITH, OP_MUL, "__rmul__"),
      SLOT(PK_TUPLE, FW_HASH, 0, "__hash__"),

      SLOT(PK_SET, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_SET, FW_INIT_FILL, 0, "__init__"),
      SLOT(PK_SET, FW_LEN, 0, "__len__"), SLOT(PK_SET, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_SET, FW_ITER, 0, "__iter__"), SLOT(PK_SET, FW_REPR_NAMED, 0, "__repr__"),
      SLOT(PK_SET, FW_EQ, 0, "__eq__"), SLOT(PK_SET, FW_LT, 0, "__lt__"),
      SLOT(PK_SET, FW_LE, 0, "__le__"), SLOT(PK_SET, FW_GT, 0, "__gt__"),
      SLOT(PK_SET, FW_GE, 0, "__ge__"),
      SLOT(PK_SET, FW_ARITH, OP_BAND, "__and__"), SLOT(PK_SET, FW_RARITH, OP_BAND, "__rand__"),
      SLOT(PK_SET, FW_ARITH, OP_BOR, "__or__"), SLOT(PK_SET, FW_RARITH, OP_BOR, "__ror__"),
      SLOT(PK_SET, FW_ARITH, OP_SUB, "__sub__"), SLOT(PK_SET, FW_RARITH, OP_SUB, "__rsub__"),
      SLOT(PK_SET, FW_ARITH, OP_BXOR, "__xor__"), SLOT(PK_SET, FW_RARITH, OP_BXOR, "__rxor__"),

      // 标量内建子类：str / bytes / bytearray / int / float
      SLOT(PK_STR, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_STR, FW_INIT_NOOP, 0, "__init__"),
      SLOT(PK_STR, FW_LEN, 0, "__len__"), SLOT(PK_STR, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_STR, FW_ITER, 0, "__iter__"), SLOT(PK_STR, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_STR, FW_REPR, 0, "__repr__"), SLOT(PK_STR, FW_STR, 0, "__str__"),
      SLOT(PK_STR, FW_EQ, 0, "__eq__"), SLOT(PK_STR, FW_LT, 0, "__lt__"),
      SLOT(PK_STR, FW_LE, 0, "__le__"), SLOT(PK_STR, FW_GT, 0, "__gt__"),
      SLOT(PK_STR, FW_GE, 0, "__ge__"),
      SLOT(PK_STR, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_STR, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_STR, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_STR, FW_RARITH, OP_MUL, "__rmul__"),

      SLOT(PK_BYTES, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_BYTES, FW_INIT_NOOP, 0, "__init__"),
      SLOT(PK_BYTES, FW_LEN, 0, "__len__"), SLOT(PK_BYTES, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_BYTES, FW_ITER, 0, "__iter__"), SLOT(PK_BYTES, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_BYTES, FW_REPR, 0, "__repr__"), SLOT(PK_BYTES, FW_STR, 0, "__str__"),
      SLOT(PK_BYTES, FW_EQ, 0, "__eq__"), SLOT(PK_BYTES, FW_LT, 0, "__lt__"),
      SLOT(PK_BYTES, FW_LE, 0, "__le__"), SLOT(PK_BYTES, FW_GT, 0, "__gt__"),
      SLOT(PK_BYTES, FW_GE, 0, "__ge__"),
      SLOT(PK_BYTES, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_BYTES, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_BYTES, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_BYTES, FW_RARITH, OP_MUL, "__rmul__"),

      SLOT(PK_BYTEARRAY, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_BYTEARRAY, FW_INIT_NOOP, 0, "__init__"),
      SLOT(PK_BYTEARRAY, FW_LEN, 0, "__len__"), SLOT(PK_BYTEARRAY, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_BYTEARRAY, FW_SETITEM, 0, "__setitem__"), SLOT(PK_BYTEARRAY, FW_DELITEM, 0, "__delitem__"),
      SLOT(PK_BYTEARRAY, FW_ITER, 0, "__iter__"), SLOT(PK_BYTEARRAY, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_BYTEARRAY, FW_REPR, 0, "__repr__"), SLOT(PK_BYTEARRAY, FW_STR, 0, "__str__"),
      SLOT(PK_BYTEARRAY, FW_EQ, 0, "__eq__"),
      SLOT(PK_BYTEARRAY, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_BYTEARRAY, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_BYTEARRAY, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_BYTEARRAY, FW_RARITH, OP_MUL, "__rmul__"),

      SLOT(PK_INT, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_INT, FW_INIT_NOOP, 0, "__init__"),
      SLOT(PK_INT, FW_REPR, 0, "__repr__"), SLOT(PK_INT, FW_STR, 0, "__str__"),
      SLOT(PK_INT, FW_BOOL, 0, "__bool__"), SLOT(PK_INT, FW_EQ, 0, "__eq__"),
      SLOT(PK_INT, FW_PAYLOAD, 0, "__int__"), SLOT(PK_INT, FW_PAYLOAD, 0, "__index__"),
      SLOT(PK_INT, FW_LT, 0, "__lt__"), SLOT(PK_INT, FW_LE, 0, "__le__"),
      SLOT(PK_INT, FW_GT, 0, "__gt__"), SLOT(PK_INT, FW_GE, 0, "__ge__"),
      SLOT(PK_INT, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_INT, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_INT, FW_ARITH, OP_SUB, "__sub__"), SLOT(PK_INT, FW_RARITH, OP_SUB, "__rsub__"),
      SLOT(PK_INT, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_INT, FW_RARITH, OP_MUL, "__rmul__"),
      SLOT(PK_INT, FW_ARITH, OP_DIV, "__truediv__"), SLOT(PK_INT, FW_RARITH, OP_DIV, "__rtruediv__"),
      SLOT(PK_INT, FW_ARITH, OP_IDIV, "__floordiv__"), SLOT(PK_INT, FW_RARITH, OP_IDIV, "__rfloordiv__"),
      SLOT(PK_INT, FW_ARITH, OP_MOD, "__mod__"), SLOT(PK_INT, FW_RARITH, OP_MOD, "__rmod__"),
      SLOT(PK_INT, FW_ARITH, OP_POW, "__pow__"), SLOT(PK_INT, FW_RARITH, OP_POW, "__rpow__"),

      SLOT(PK_FLOAT, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_FLOAT, FW_INIT_NOOP, 0, "__init__"),
      SLOT(PK_FLOAT, FW_REPR, 0, "__repr__"), SLOT(PK_FLOAT, FW_STR, 0, "__str__"),
      SLOT(PK_FLOAT, FW_BOOL, 0, "__bool__"), SLOT(PK_FLOAT, FW_EQ, 0, "__eq__"),
      SLOT(PK_FLOAT, FW_PAYLOAD, 0, "__float__"),
      SLOT(PK_FLOAT, FW_LT, 0, "__lt__"), SLOT(PK_FLOAT, FW_LE, 0, "__le__"),
      SLOT(PK_FLOAT, FW_GT, 0, "__gt__"), SLOT(PK_FLOAT, FW_GE, 0, "__ge__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_FLOAT, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_SUB, "__sub__"), SLOT(PK_FLOAT, FW_RARITH, OP_SUB, "__rsub__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_FLOAT, FW_RARITH, OP_MUL, "__rmul__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_DIV, "__truediv__"), SLOT(PK_FLOAT, FW_RARITH, OP_DIV, "__rtruediv__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_IDIV, "__floordiv__"), SLOT(PK_FLOAT, FW_RARITH, OP_IDIV, "__rfloordiv__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_MOD, "__mod__"), SLOT(PK_FLOAT, FW_RARITH, OP_MOD, "__rmod__"),
      SLOT(PK_FLOAT, FW_ARITH, OP_POW, "__pow__"), SLOT(PK_FLOAT, FW_RARITH, OP_POW, "__rpow__")};
  for (const SlotDesc& sd : SLOTS)
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.prim_types[sd.kind]->dict), sd.name, slot_forward, (void*)&sd);
  // u32str 与 str 的 dunder 面保持一致（u32str 不可继承，只为 dir() 集合相等；
  // 槽位本身经 payload_self 也支持裸 u32str）
  static const SlotDesc U32_SLOTS[] = {
      SLOT(PK_U32STR, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_U32STR, FW_INIT_NOOP, 0, "__init__"),
      SLOT(PK_U32STR, FW_LEN, 0, "__len__"), SLOT(PK_U32STR, FW_GETITEM, 0, "__getitem__"),
      SLOT(PK_U32STR, FW_ITER, 0, "__iter__"), SLOT(PK_U32STR, FW_CONTAINS, 0, "__contains__"),
      SLOT(PK_U32STR, FW_REPR, 0, "__repr__"), SLOT(PK_U32STR, FW_STR, 0, "__str__"),
      SLOT(PK_U32STR, FW_EQ, 0, "__eq__"), SLOT(PK_U32STR, FW_LT, 0, "__lt__"),
      SLOT(PK_U32STR, FW_LE, 0, "__le__"), SLOT(PK_U32STR, FW_GT, 0, "__gt__"),
      SLOT(PK_U32STR, FW_GE, 0, "__ge__"),
      SLOT(PK_U32STR, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_U32STR, FW_RARITH, OP_ADD, "__radd__"),
      SLOT(PK_U32STR, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_U32STR, FW_RARITH, OP_MUL, "__rmul__")};
  for (const SlotDesc& sd : U32_SLOTS)
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.prim_types[PK_U32STR]->dict), sd.name, slot_forward, (void*)&sd);
#undef SLOT
  // dict / list / set 不可哈希（CPython：类型上的 __hash__ 是 None）
  static const PrimKind NO_HASH[] = {PK_DICT, PK_LIST, PK_SET};
  for (PrimKind k : NO_HASH)
    dict_set_str(vm, ::pyl::root_arg(vm, vm.prim_types[k]->dict), pyl_str_c(vm, "__hash__"), VAL_NONE);
  // frozenset 的只读方法族 + __hash__（可哈希）——kind 复用 PK_SET（frozenset 与 set 同种类，但不可继承）
  static const SlotDesc FSET[] = {
      {FW_LEN, PK_SET, 0, "__len__"}, {FW_CONTAINS, PK_SET, 0, "__contains__"},
      {FW_ITER, PK_SET, 0, "__iter__"}, {FW_REPR, PK_SET, 0, "__repr__"},
      {FW_EQ, PK_SET, 0, "__eq__"}, {FW_LT, PK_SET, 0, "__lt__"},
      {FW_LE, PK_SET, 0, "__le__"}, {FW_GT, PK_SET, 0, "__gt__"},
      {FW_GE, PK_SET, 0, "__ge__"}, {FW_HASH, PK_SET, 0, "__hash__"},
      {FW_ARITH, PK_SET, OP_BAND, "__and__"}, {FW_RARITH, PK_SET, OP_BAND, "__rand__"},
      {FW_ARITH, PK_SET, OP_BOR, "__or__"}, {FW_RARITH, PK_SET, OP_BOR, "__ror__"},
      {FW_ARITH, PK_SET, OP_SUB, "__sub__"}, {FW_RARITH, PK_SET, OP_SUB, "__rsub__"},
      {FW_ARITH, PK_SET, OP_BXOR, "__xor__"}, {FW_RARITH, PK_SET, OP_BXOR, "__rxor__"}};
  for (const SlotDesc& sd : FSET)
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.frozenset_type->dict), sd.name, slot_forward, (void*)&sd);
  // 方法表里的每个方法一个蹦床
  static const PrimKind KINDS[] = {PK_DICT, PK_LIST, PK_TUPLE, PK_SET,
                                    PK_STR, PK_BYTES, PK_BYTEARRAY, PK_INT, PK_FLOAT};
  for (PrimKind k : KINDS) {
    Dict* mt = vm.method_tables[k];
    for (uint32_t i = 0; i < mt->esize; i++) {
      if (mt->entries[i].k == VAL_UNDEF) continue;
      Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
      n->name = nullptr;
      n->owner = VAL_NONE;
      n->name = (Str*)v_ptr(mt->entries[i].k);
      n->fn = method_trampoline;
      n->user = (void*)(uintptr_t)((uint8_t)k + 1);
      n->user_free = nullptr;
      dict_set_str(vm, ::pyl::root_arg(vm, vm.prim_types[k]->dict), n->name, v_ptrv(n));
    }
  }
  {  // dict.fromkeys：类方法
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, "fromkeys");
    n->fn = m_dict_fromkeys;
    n->user = nullptr;
    n->user_free = nullptr;
    Wrapper* w = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
    w->kind = W_CLASSMETHOD;
    w->a = v_ptrv(n);
    w->b = VAL_NONE;
    w->c = VAL_NONE;  // gc_alloc 不清零：四槽逐一写全（真类型化轮扩槽）
    w->d = VAL_NONE;
    dict_set_str(vm, ::pyl::root_arg(vm, vm.prim_types[PK_DICT]->dict), n->name, v_ptrv(w));
  }
}

// 扩展方法：文本的 UTF-8 字节数（len() 给码点数；str 内部即 UTF-8，故等于 s->len）
static Value m_str_byte_len(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_noargs(vm, args_base, nargs, kw, "byte_len");
  Str* s = as_str(vm, MSELF, "byte_len");
  return pyl_int(vm, (int64_t)s->len);
}

// 扩展方法：为该字符串启用码点位置侧表（引擎专有，显式 opt-in）
static Value m_str_enable_side_table(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base;
  if (nargs != 1)
    pyl_error(vm, EXC_TYPE, "_enable_side_table() takes no arguments (%d given)", nargs - 1);
  Str* s = as_str(vm, MSELF, "_enable_side_table");
  return pyl_str_pos_enable(vm, s) ? VAL_TRUE : VAL_FALSE;
}

// str.maketrans(x[, y[, z]]) / str.translate(table)：与 CPython 同口径的码点转换表。
static uint32_t str_maketrans_key_cp(VM& vm, Value k) {
  if (v_is_ptr(k) && v_ptr(k)->tt == T_STR) {
    Str* s = (Str*)v_ptr(k);
    if (pyl_str_cplen_vm(vm, s) != 1)
      pyl_error(vm, EXC_VALUE, "character mapping key must be a single character");
    const uint8_t* p = (const uint8_t*)s->data;
    uint32_t adv = 1;
    return pyl_utf8_get(p, s->len, &adv);
  }
  int64_t iv = 0;
  if (!v_as_int64(vm, k, &iv) || iv < 0 || iv > 0x10FFFF)
    pyl_error(vm, EXC_TYPE, "character mapping key must be an integer or a single character");
  return (uint32_t)iv;
}

static Value m_str_maketrans(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  str_no_kw(vm, kw, "maketrans");
  if (nargs < 1 || nargs > 3)
    pyl_error(vm, EXC_TYPE, "maketrans expected 1 to 3 arguments, got %d", nargs);
  Root<Dict> out(vm, pyl_new_dict(vm));
  if (nargs == 1) {
    Value src = ARG(0);
    if (!(v_is_ptr(src) && v_ptr(src)->tt == T_DICT))
      pyl_error(vm, EXC_TYPE, "maketrans() argument must be a dict");
    Root<Value> psrc(RootLocalTag{}, vm, src);
    Dict* d = (Dict*)v_ptr(psrc.get());
    // Dict::generic 是粘滞标志（曾有非 str 键），不代表当前不可迭代（L14）
    for (uint32_t i = 0; i < d->esize; i++) {
      Entry& e = d->entries[i];
      if (e.k == VAL_UNDEF) continue;
      uint32_t cp = str_maketrans_key_cp(vm, e.k);
      Value vv = e.v;
      if (v_is_ptr(vv) && v_ptr(vv)->tt == T_STR) {
        // 字符串值保留（UTF-8 文本）
      } else if (v_is_none(vv)) {
        // 删除映射
      } else if (!v_is_int_kind(vm, vv)) {
        pyl_error(vm, EXC_TYPE, "character mapping must return integer, None or str");
      }
      dict_set(vm, ::pyl::root_arg(vm, out), pyl_int(vm, (int64_t)cp), vv);
    }
    return v_ptrv(out.get());
  }
  Value xv = ARG(0), yv = ARG(1);
  Root<Value> px(RootLocalTag{}, vm, xv), py(RootLocalTag{}, vm, yv);
  if (!(v_is_ptr(px.get()) && v_ptr(px.get())->tt == T_STR) ||
      !(v_is_ptr(py.get()) && v_ptr(py.get())->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "maketrans arguments must be str");
  std::vector<uint32_t> xc, yc;
  auto decode_cps = [&](Str* s, std::vector<uint32_t>& out) {
    const uint8_t* p = (const uint8_t*)s->data;
    uint32_t i = 0;
    while (i < s->len) {
      uint32_t adv = 1;
      out.push_back(pyl_utf8_get(p + i, s->len - i, &adv));
      i += adv ? adv : 1;
    }
  };
  decode_cps((Str*)v_ptr(px.get()), xc);
  decode_cps((Str*)v_ptr(py.get()), yc);
  if (xc.size() != yc.size())
    pyl_error(vm, EXC_VALUE, "the first two maketrans arguments must have equal length");
  for (size_t i = 0; i < xc.size(); i++)
    dict_set(vm, ::pyl::root_arg(vm, out), pyl_int(vm, (int64_t)xc[i]), pyl_int(vm, (int64_t)yc[i]));
  if (nargs == 3) {
    Value zv = ARG(2);
    Root<Value> pz(RootLocalTag{}, vm, zv);
    if (!(v_is_ptr(pz.get()) && v_ptr(pz.get())->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "maketrans arguments must be str");
    std::vector<uint32_t> zc;
    decode_cps((Str*)v_ptr(pz.get()), zc);
    for (uint32_t cp : zc) dict_set(vm, ::pyl::root_arg(vm, out), pyl_int(vm, (int64_t)cp), VAL_NONE);
  }
  return v_ptrv(out.get());
}

static Value m_str_translate(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs != 2)
    pyl_error(vm, EXC_TYPE, "translate() takes exactly one argument (%d given)", nargs - 1);
  str_no_kw(vm, kw, "translate");
  Value selfv = MSELF, tablev = MARG(1);
  Root<Value> ps(RootLocalTag{}, vm, selfv), pt(RootLocalTag{}, vm, tablev);
  if (!(v_is_ptr(pt.get()) && v_ptr(pt.get())->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "translate() argument must be a dict");
  Str* s = (Str*)v_ptr(ps.get());
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  uint32_t i = 0;
  while (i < s->len) {
    uint32_t adv = 1;
    uint32_t cp = pyl_utf8_get((const uint8_t*)s->data + i, s->len - i, &adv);
    if (!adv) adv = 1;
    Dict* td = (Dict*)v_ptr(pt.get());
    Value tv = VAL_UNDEF;
    bool found = dict_get(vm, ::pyl::root_arg(vm, td), pyl_int(vm, (int64_t)cp), &tv);  // generic 表也查（L14）
    if (!found) {
      sb.put(vm, s->data + i, adv);
      i += adv;
      continue;
    }
    if (v_is_none(tv)) {
      // 删除此字符
    } else if (v_is_ptr(tv) && v_ptr(tv)->tt == T_STR) {
      Str* r = (Str*)v_ptr(tv);
      sb.put(vm, r->data, r->len);
    } else {
      int64_t ocp = 0;
      if (!v_as_int64(vm, tv, &ocp) || ocp < 0 || ocp > 0x10FFFF)
        pyl_error(vm, EXC_VALUE, "character mapping must be in range(0x110000)");
      char ub[4];
      uint32_t n = pyl_utf8_enc(ub, (uint32_t)ocp);
      sb.put(vm, ub, n);
    }
    i += adv;
  }
  return v_ptrv(sb.finish(vm, false));
}

static void reg_static_native(VM& vm, Type* t, const char* name, NativeFn fn) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->owner = VAL_NONE;
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  n->user_free = nullptr;
  Wrapper* w = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
  w->kind = W_STATICMETHOD;
  w->a = v_ptrv(n);
  w->b = VAL_NONE;
  w->c = VAL_NONE;
  w->d = VAL_NONE;
  dict_set_str(vm, ::pyl::root_arg(vm, t->dict), n->name, v_ptrv(w));
}

void rt_register_methods(VM& vm) {
  reg_method(vm, PK_STR, "upper", m_str_upper);
  reg_method(vm, PK_STR, "lower", m_str_lower);
  reg_method(vm, PK_STR, "strip", m_str_strip);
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
  reg_method(vm, PK_STR, "startswith", m_str_startswith);
  reg_method(vm, PK_STR, "endswith", m_str_endswith);
  reg_method(vm, PK_STR, "removeprefix", m_str_removeprefix);
  reg_method(vm, PK_STR, "removesuffix", m_str_removesuffix);
  reg_method(vm, PK_STR, "partition", m_str_partition);
  reg_method(vm, PK_STR, "rpartition", m_str_rpartition);
  reg_method(vm, PK_STR, "count", m_str_count);
  reg_method(vm, PK_STR, "zfill", m_str_zfill);
  reg_method(vm, PK_STR, "ljust", m_str_ljust);
  reg_method(vm, PK_STR, "rjust", m_str_rjust);
  reg_method(vm, PK_STR, "center", m_str_center);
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
  reg_method(vm, PK_STR, "format", m_str_format);
  reg_method(vm, PK_STR, "translate", m_str_translate);
  reg_static_native(vm, vm.prim_types[PK_STR], "maketrans", m_str_maketrans);
  reg_method(vm, PK_STR, "byte_len", m_str_byte_len);  // 扩展：UTF-8 字节数（= s->len）
  reg_method(vm, PK_STR, "_enable_side_table", m_str_enable_side_table);  // 扩展：幂等启用码点位置侧表

  reg_method(vm, PK_LIST, "append", m_list_append);
  reg_method(vm, PK_LIST, "extend", m_list_extend);
  reg_method(vm, PK_LIST, "insert", m_list_insert);
  reg_method(vm, PK_LIST, "pop", m_list_pop);
  reg_method(vm, PK_LIST, "index", m_list_index);
  reg_method(vm, PK_LIST, "count", m_list_count);
  reg_method(vm, PK_LIST, "remove", m_list_remove);
  reg_method(vm, PK_LIST, "reverse", m_list_reverse);
  reg_method(vm, PK_LIST, "sort", m_list_sort);
  reg_method(vm, PK_LIST, "clear", m_list_clear);
  reg_method(vm, PK_LIST, "copy", m_list_copy);

  reg_method(vm, PK_DICT, "get", m_dict_get);
  reg_method(vm, PK_DICT, "keys", m_dict_keys);
  reg_method(vm, PK_DICT, "values", m_dict_values);
  reg_method(vm, PK_DICT, "items", m_dict_items);
  reg_method(vm, PK_DICT, "setdefault", m_dict_setdefault);
  reg_method(vm, PK_DICT, "update", m_dict_update);
  reg_method(vm, PK_DICT, "pop", m_dict_pop);
  reg_method(vm, PK_DICT, "popitem", m_dict_popitem);
  reg_method(vm, PK_DICT, "clear", m_dict_clear);
  reg_method(vm, PK_DICT, "copy", m_dict_copy);

  // mappingproxy（类 __dict__ 只读视图，typing 轮 3d-2）
  reg_method(vm, PK_MAPPINGPROXY, "get", m_mp_get);
  reg_method(vm, PK_MAPPINGPROXY, "keys", m_mp_keys);
  reg_method(vm, PK_MAPPINGPROXY, "values", m_mp_values);
  reg_method(vm, PK_MAPPINGPROXY, "items", m_mp_items);
  reg_method(vm, PK_MAPPINGPROXY, "copy", m_mp_copy);

  // memoryview（本次轮）：显式 dunder 属性访问包装（咽喉点协议本身不走方法表）
  reg_method(vm, PK_MEMVIEW, "tobytes", m_mv_tobytes);
  reg_method(vm, PK_MEMVIEW, "tolist", m_mv_tolist);
  reg_method(vm, PK_MEMVIEW, "release", m_mv_release);
  reg_method(vm, PK_MEMVIEW, "toreadonly", m_mv_toreadonly);
  reg_method(vm, PK_MEMVIEW, "hex", m_mv_hex);
  reg_method(vm, PK_MEMVIEW, "cast", m_mv_cast);
  reg_method(vm, PK_MEMVIEW, "count", m_mv_count);
  reg_method(vm, PK_MEMVIEW, "index", m_mv_index);
  reg_method(vm, PK_MEMVIEW, "__enter__", m_mv_enter);
  reg_method(vm, PK_MEMVIEW, "__exit__", m_mv_exit);
  reg_method(vm, PK_MEMVIEW, "__len__", m_mv_dunder_len);
  reg_method(vm, PK_MEMVIEW, "__getitem__", m_mv_dunder_getitem);
  reg_method(vm, PK_MEMVIEW, "__setitem__", m_mv_dunder_setitem);
  reg_method(vm, PK_MEMVIEW, "__iter__", m_mv_dunder_iter);
  reg_method(vm, PK_MEMVIEW, "__eq__", m_mv_dunder_eq);
  reg_method(vm, PK_MEMVIEW, "__ne__", m_mv_dunder_ne);

  reg_method(vm, PK_TUPLE, "index", m_tuple_index);
  reg_method(vm, PK_TUPLE, "count", m_tuple_count);

  reg_method(vm, PK_DICTVIEW, "isdisjoint", m_dv_isdisjoint);
  reg_method(vm, PK_DICTITEMS, "isdisjoint", m_dv_isdisjoint);  // dict_items 与 dict_keys 同有（dict_values 没有）
  reg_method(vm, PK_GENERATOR, "send", m_gen_send);
  reg_method(vm, PK_GENERATOR, "close", m_gen_close);
  reg_method(vm, PK_GENERATOR, "throw", m_gen_throw);
  reg_method(vm, PK_GENERATOR, "__aiter__", m_agen_aiter);
  reg_method(vm, PK_GENERATOR, "__anext__", m_agen_anext);
  reg_method(vm, PK_GENERATOR, "asend", m_agen_asend);
  reg_method(vm, PK_GENERATOR, "athrow", m_agen_athrow);
  reg_method(vm, PK_GENERATOR, "aclose", m_agen_aclose);

  reg_method(vm, PK_SET, "add", m_set_add);
  reg_method(vm, PK_SET, "remove", m_set_remove);
  reg_method(vm, PK_SET, "discard", m_set_discard);
  reg_method(vm, PK_SET, "pop", m_set_pop);
  reg_method(vm, PK_SET, "clear", m_set_clear);
  reg_method(vm, PK_SET, "copy", m_set_copy);
  reg_method(vm, PK_SET, "update", m_set_update);
  reg_method(vm, PK_SET, "intersection_update", m_set_intersection_update);
  reg_method(vm, PK_SET, "difference_update", m_set_difference_update);
  reg_method(vm, PK_SET, "symmetric_difference_update", m_set_symdiff_update);
  reg_method(vm, PK_SET, "union", m_set_union);
  reg_method(vm, PK_SET, "intersection", m_set_intersection);
  reg_method(vm, PK_SET, "difference", m_set_difference);
  reg_method(vm, PK_SET, "symmetric_difference", m_set_symdiff);
  reg_method(vm, PK_SET, "issubset", m_set_issubset);
  reg_method(vm, PK_SET, "issuperset", m_set_issuperset);
  reg_method(vm, PK_SET, "isdisjoint", m_set_isdisjoint);
  reg_method(vm, PK_SLICE, "indices", m_slice_indices);  // slice 一等类型化轮
  pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.prim_types[PK_SLICE]->dict), "indices", m_slice_indices);
  // 内建继承：槽位转发器 + 方法蹦床挂进 dict / list / tuple / set 的类字典（须在上面四种方法表登记完之后——蹦床按名从方法表取真身）

  reg_method(vm, PK_STR, "encode", m_str_encode);
  reg_method(vm, PK_STR, "isidentifier", m_str_isidentifier);
  reg_method(vm, PK_BYTES, "decode", m_bl_decode);
  reg_method(vm, PK_BYTES, "hex", m_bl_hex);
  reg_method(vm, PK_BYTES, "find", m_bl_find);
  reg_method(vm, PK_BYTES, "rfind", m_bl_rfind);
  reg_method(vm, PK_BYTES, "index", m_bl_index);
  reg_method(vm, PK_BYTES, "rindex", m_bl_rindex);
  reg_method(vm, PK_BYTES, "count", m_bl_count);
  reg_method(vm, PK_BYTES, "upper", m_bl_upper);
  reg_method(vm, PK_BYTES, "lower", m_bl_lower);
  reg_method(vm, PK_BYTES, "startswith", m_bl_startswith);
  reg_method(vm, PK_BYTES, "endswith", m_bl_endswith);
  reg_method(vm, PK_BYTES, "replace", m_bl_replace);
  reg_method(vm, PK_BYTES, "split", m_bl_split);
  reg_method(vm, PK_BYTES, "splitlines", m_bl_splitlines);
  reg_method(vm, PK_BYTES, "join", m_bl_join);
  reg_method(vm, PK_BYTEARRAY, "decode", m_bl_decode);
  reg_method(vm, PK_BYTEARRAY, "hex", m_bl_hex);
  reg_method(vm, PK_BYTEARRAY, "find", m_bl_find);
  reg_method(vm, PK_BYTEARRAY, "rfind", m_bl_rfind);
  reg_method(vm, PK_BYTEARRAY, "index", m_bl_index);
  reg_method(vm, PK_BYTEARRAY, "rindex", m_bl_rindex);
  reg_method(vm, PK_BYTEARRAY, "count", m_bl_count);
  reg_method(vm, PK_BYTEARRAY, "upper", m_bl_upper);
  reg_method(vm, PK_BYTEARRAY, "lower", m_bl_lower);
  reg_method(vm, PK_BYTEARRAY, "startswith", m_bl_startswith);
  reg_method(vm, PK_BYTEARRAY, "endswith", m_bl_endswith);
  reg_method(vm, PK_BYTEARRAY, "replace", m_bl_replace);
  reg_method(vm, PK_BYTEARRAY, "split", m_bl_split);
  reg_method(vm, PK_BYTEARRAY, "splitlines", m_bl_splitlines);
  reg_method(vm, PK_BYTEARRAY, "join", m_bl_join);
  reg_method(vm, PK_BYTEARRAY, "append", m_ba_append);
  reg_method(vm, PK_BYTEARRAY, "extend", m_ba_extend);
  // bytes.fromhex / bytearray.fromhex：静态方法形态（类/实例访问均不绑定 self）
  reg_static_native(vm, vm.prim_types[PK_BYTES], "fromhex", m_bytes_fromhex);
  reg_static_native(vm, vm.prim_types[PK_BYTEARRAY], "fromhex", m_bytearray_fromhex);
  // int 数值/字节原语（Phase A）：bool 是 int 子类但方法表按 prim_kind 精确查，两表同挂
  reg_method(vm, PK_INT, "bit_length", m_int_bit_length);
  reg_method(vm, PK_INT, "to_bytes", m_int_to_bytes);
  reg_method(vm, PK_BOOL, "bit_length", m_int_bit_length);
  reg_method(vm, PK_BOOL, "to_bytes", m_int_to_bytes);
  {  // int.from_bytes：类方法（W_CLASSMETHOD → ARG(0)=cls；bool 经 MRO/实例路径同享）
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, "from_bytes");
    n->fn = m_int_from_bytes;
    n->user = nullptr;
    n->user_free = nullptr;
    Wrapper* w = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
    w->kind = W_CLASSMETHOD;
    w->a = v_ptrv(n);
    w->b = VAL_NONE;
    w->c = VAL_NONE;
    w->d = VAL_NONE;
    dict_set_str(vm, ::pyl::root_arg(vm, vm.prim_types[PK_INT]->dict), n->name, v_ptrv(w));
    dict_set_str(vm, ::pyl::root_arg(vm, vm.prim_types[PK_BOOL]->dict), n->name, v_ptrv(w));
  }
  reg_method(vm, PK_FILE, "read", m_file_read);
  reg_method(vm, PK_FILE, "readline", m_file_readline);
  reg_method(vm, PK_FILE, "readlines", m_file_readlines);
  reg_method(vm, PK_FILE, "write", m_file_write);
  reg_method(vm, PK_FILE, "writelines", m_file_writelines);
  reg_method(vm, PK_FILE, "close", m_file_close);
  reg_method(vm, PK_FILE, "flush", m_file_flush);
  reg_method(vm, PK_FILE, "seek", m_file_seek);
  reg_method(vm, PK_FILE, "tell", m_file_tell);
  reg_method(vm, PK_FILE, "__enter__", m_file_enter);
  reg_method(vm, PK_FILE, "__exit__", m_file_exit);
  reg_method(vm, PK_FILE, "fileno", m_file_fileno);
  reg_method(vm, PK_FILE, "readable", m_file_readable);
  reg_method(vm, PK_FILE, "writable", m_file_writable);
  reg_method(vm, PK_FILE, "seekable", m_file_seekable);
  reg_method(vm, PK_FILE, "isatty", m_file_isatty);
  reg_method(vm, PK_FILE, "truncate", m_file_truncate);

  // u32str 方法表
  rt_register_u32str_methods(vm);
  // thread_shared Block 方法表（thread_shared.cpp）
  rt_register_thread_shared_methods(vm);
  // 内建继承（含标量 str/bytes/bytearray/int/float）：须在所有方法表登记完之后
  rt_register_payload_types(vm);
}

}  // namespace pyl
