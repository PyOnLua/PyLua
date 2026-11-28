// methods.cpp — 内建类型方法表：str / list / dict / tuple / generator。
// 调用约定（precall T_BOUND 展开）：ARG(0) 恒为 self，真实参数自 ARG(1) 起。

#include "../pyl.h"
#include "../nat_args.h"
#include "../core/strfind.h"  // str 子串搜索原语（2026-11-28 CPython 3.15.2 fastsearch 移植）
#include <string>
#ifdef _WIN32
#include <io.h>           // _fileno / _isatty
#else
#include <unistd.h>
#define _fileno fileno    // POSIX：原先无条件包含 <io.h>，g++ 下编不过（2026-11-26 实测）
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

// 方法表登记（2026-11-24 u32str 轮起对 u32str_methods.cpp 开放——声明见 pyl.h）
void reg_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {
  pyl_reg_native(vm, vm.method_tables[k], name, fn);
}

// 建 Native 并登记进任意 Dict 的唯一实身（字段先清：gc_alloc 不清零，半建对象被回收
// 扫到时不读垃圾字段；到入 target 之间只有分配——不是 GC 点，无需挂根，2026-11-25 起）
Native* pyl_reg_native(VM& vm, Dict* target, const char* name, NativeFn fn, void* user) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = user;
  dict_set_str(vm, target, n->name, v_ptrv(n));
  return n;  // n 已由 target 生根
}

// 抛模块级异常类实例（声明注释见 pyl.h）
[[noreturn]] void pyl_throw_module_exc(VM& vm, const char* mod, const char* cls,
                                       const char* fallback_fmt, const char* msg,
                                       const char* exc_msg) {
  Value mv, c;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, mod), &mv) && v_is_ptr(mv) &&
      v_ptr(mv)->tt == T_MODULE &&
      dict_get_str(vm, ((Module*)v_ptr(mv))->globals, pyl_str_c(vm, cls), &c) &&
      v_is_ptr(c) && v_ptr(c)->tt == T_TYPE) {
    const char* m = exc_msg ? exc_msg : msg;
    Value args[1] = {v_ptrv(pyl_str_new(vm, m, (uint32_t)strlen(m), false))};
    Value inst = pyl_call(vm, c, args, 1);  // 传不钉：实参在 pyl_call 入口压栈成根
    pyl_throw(vm, inst);
  }
  pyl_error(vm, EXC_VALUE, fallback_fmt, msg);
}

// ---------------- str ----------------
// ---- Unicode 大小写（v0.12 #5）：码点级 utf8 工具 + 映射底座 ----
static uint32_t uc_dec(const char* p, const char* end, uint32_t* adv) {
  unsigned char b = (unsigned char)*p;
  if (b < 0x80) { *adv = 1; return b; }
  if ((b & 0xE0) == 0xC0 && end - p >= 2) { *adv = 2; return ((b & 0x1F) << 6) | (p[1] & 0x3F); }
  if ((b & 0xF0) == 0xE0 && end - p >= 3) { *adv = 3; return ((b & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); }
  if ((b & 0xF8) == 0xF0 && end - p >= 4) { *adv = 4; return ((b & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); }
  *adv = 1; return 0xFFFD;
}
// mode：0=upper 1=lower 2=title 专属回落 upper（title() 词首：title 映射优先，无则 upper）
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
// 向后是否还有 cased 字符（final sigma 判定：Unicode 语义=跳过 Case_Ignorable 后
// 首个字符 cased 才算——遇非 ignorable 非 cased（如空格）即停；近似跳组合记号
// 0x300-0x36F 区，更偏门 ignorable 记档不处理）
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
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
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

static Value m_str_upper(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "upper");
  return v_ptrv(str_map_case(vm, s, 0));   // v0.12 #5：码点级 full case mapping
}
// isidentifier（A2，互操作规范审计轮）：镜像本引擎词法器标识符规则（lexer.cpp:35）——
// 首字符 ASCII 字母/_/任意非 ASCII 码点（词法层按字节 ≥0x80 放行），续字符追加数字。
// collections.namedtuple 的 rename 分支此前用脚本逐字符手写（仅 ASCII——与词法器
// 相悖，非 ASCII 合法字段名会被误改 _N）
static Value m_str_isidentifier(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  Str* s = as_str(vm, MSELF, "isidentifier");
  if (s->len == 0) return VAL_FALSE;
  uint32_t i = 0;
  const char* e = s->data + s->len;
  while (i < s->len) {
    uint32_t adv;
    uint32_t cp = uc_dec(s->data + i, e, &adv);
    bool ok = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_' ||
              (cp >= 0x80) || (i > 0 && cp >= '0' && cp <= '9');
    if (!ok) return VAL_FALSE;
    i += adv;
  }
  return VAL_TRUE;
}
static Value m_str_lower(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "lower");
  return v_ptrv(str_map_case(vm, s, 1));   // v0.12 #5
}
// strip 家族：mode 1=左 2=右 3=两侧；chars 缺省为空白集（ASCII 空白——此处按字节判与
// 按码点判等价：多字节序列的续字节恒 ≥0x80，不落空白集）。
// chars 给定时按**码点**成员匹配（2026-11-24 u32str 轮 Part A：此前按字节——
// '二甲'.strip('丁') 把 '二' 的首字节（与 '丁' 同为 0xE4）当成员剥掉，产非法 UTF-8）
static Str* strip_impl(VM& vm, uint32_t args_base, int nargs, int mode) {
  Str* s = as_str(vm, MSELF, "strip");
  uint32_t b = 0, e = s->len;
  if (MNARG(1) && MARG(1) != VAL_NONE) {
    Str* set = as_str(vm, MARG(1), "strip");
    auto inset = [&](uint32_t cp) {
      const char* q = set->data, * qe = q + set->len;
      while (q < qe) {
        uint32_t adv;
        uint32_t c = uc_dec(q, qe, &adv);
        if (c == cp) return true;
        q += adv;
      }
      return false;
    };
    // 左：整序列前进（uc_dec 恒 adv≥1，不挂死）；右：先回退到末码点起点
    //（续字节逆聚，上限 4——非法序列下与正向步进同样"恒前进"）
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
static Value m_str_strip(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return v_ptrv(strip_impl(vm, args_base, nargs, 3));
}
static Value m_str_lstrip(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return v_ptrv(strip_impl(vm, args_base, nargs, 1));
}
static Value m_str_rstrip(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
      // 已达切分上限：余段整体入列（内部空白保留，去尾空白）
      uint32_t end = s->len;
      while (end > st && isws(s->data[end - 1])) end--;
      if (end > st)
        list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + st, end - st, false)));
      return;
    }
    while (i < s->len && !isws(s->data[i])) i++;
    list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + st, i - st, false)));
    cuts++;
  }
}
int64_t arg_maxsplit(VM& vm, uint32_t args_base, int nargs, int which) {
  if (nargs > which) {
    int64_t m;
    if (v_as_int64(vm, ARG(which), &m)) return m;
  }
  return -1;
}
static void rsplit_by_sep(VM& vm, List* out, Str* s, Str* sep, int64_t maxsplit) {
  // 从右切：逆序收集，达上限后头部余段入列，最后整体反转
  List* rev = pyl_new_list(vm);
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
static Value m_str_split(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Str* s = as_str(vm, MSELF, "split");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (MNARG(1) && MARG(1) != VAL_NONE) sep = as_str(vm, MARG(1), "split");
  int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
  if (!sep || sep->len == 0) {
    if (sep && sep->len == 0) pyl_error(vm, EXC_VALUE, "empty separator");
    split_ws(vm, out, s, maxsplit);
    return v_ptrv(out);
  }
  split_by_sep(vm, out, s, sep, maxsplit);
  return v_ptrv(out);
}
static Value m_str_rsplit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Str* s = as_str(vm, MSELF, "rsplit");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (MNARG(1) && MARG(1) != VAL_NONE) sep = as_str(vm, MARG(1), "rsplit");
  int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
  if (!sep) { rsplit_ws(vm, out, s, maxsplit); return v_ptrv(out); }
  if (sep->len == 0) pyl_error(vm, EXC_VALUE, "empty separator");
  rsplit_by_sep(vm, out, s, sep, maxsplit);
  return v_ptrv(out);
}
static Value m_str_join(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "join");
  (void)nargs;
  Str* s = as_str(vm, MSELF, "join");
  // 两遍法（2026-11-28 用户裁定，m_u32_join 同形）：第一遍迭代归一入 Rooted 保活表
  // 并测总量——pyl_strvalue 可重入（实例 __str__ 跑用户代码），元素跨迭代分配由
  // parts 保活（替代旧单遍 ig.rebind 顶替链）；第二遍单次预置容量后纯 memcpy，
  // 拷贝相零分配零 GC 窗
  IterGuard ig(vm, MARG(1));  // L3：迭代器+元素双根
  Rooted<List*> parts(vm, pyl_new_list(vm));
  uint64_t total = 0;
  bool first = true;
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前（piece 已入 parts）
    if (!ig.next(&out)) break;
    Str* piece = pyl_strvalue(vm, out);
    list_push(vm, parts, v_ptrv(piece));
    if (!first && s->len) total += s->len;
    first = false;
    total += piece->len;
  }
  if (total > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "join result too large");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  sb.need(vm, (uint32_t)total);  // 单次预置——后续 put 均为纯拷贝
  for (uint32_t i = 0; i < parts->size; i++) {
    Str* piece = (Str*)v_ptr(parts->items[i]);
    if (i && s->len) sb.put(vm, s->data, s->len);
    sb.put(vm, piece->data, piece->len);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_splitlines(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Str* s = as_str(vm, MSELF, "splitlines");
  bool keep = MNARG(1) && pyl_truthy(vm, MARG(1));
  List* out = pyl_new_list(vm);
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  for (uint32_t i = 0; i < s->len; i++) {
    char c = s->data[i];
    if (c == '\r' || c == '\n') {
      if (keep) sb.putc1(vm, c);
      if (c == '\r' && i + 1 < s->len && s->data[i + 1] == '\n') {
        i++;
        if (keep) sb.putc1(vm, '\n');
      }
      list_push(vm, out, v_ptrv(sb.finish(vm, false)));
      continue;
    }
    sb.putc1(vm, c);
  }
  if (sb.len) list_push(vm, out, v_ptrv(sb.finish(vm, false)));
  else sb.free_buf(vm);
  return v_ptrv(out);
}
static Value m_str_replace(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "replace");
  Str* s = as_str(vm, MSELF, "replace");
  Str* from = as_str(vm, MARG(1), "replace");
  Str* to = as_str(vm, MARG(2), "replace");
  int64_t count = -1;
  if (MNARG(3)) {
    if (!v_as_int64(vm, MARG(3), &count)) pyl_error(vm, EXC_TYPE, "replace count must be int");
  }
  // 🔴 引擎有意分歧（2026-11-28 用户裁定）：空 from 返回原串，不随 CPython 的
  // "每个码点边界（含两端）插 to"（'abc'.replace('','X')='XaXbXcX'）；该等价能力
  // 由具名方法 insert_boundaries 提供（见下方）。差分模糊 fs1 须排除空 from 形态。
  if (from->len == 0) return v_ptrv(s);
  // 2026-11-28 str 快速搜索轮：CPython stringlib replace 同型两段式——先 FAST_COUNT
  // 定匹配数（count=0/零命中/针长于主串 → 原串返回，免逐字节复制），再按
  // FAST_SEARCH 命中跳段拷贝（非重叠，与计数口一致）
  int64_t maxcount = count < 0 ? INT64_MAX : count;
  int64_t matches = strfind::fastsearch(s->data, (int64_t)s->len, from->data,
                                        (int64_t)from->len, maxcount,
                                        strfind::FAST_COUNT);
  if (matches <= 0) return v_ptrv(s);
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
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
// ---- find 族支撑（v0.13 台账①②修复轮）：str 码点单位 + start/end 生效 ----
// 容错步进：非法/截断 UTF-8 → 1 字节前进（与 object.cpp utf8_decode 同策略，
// str 不变量破口下恒前进不挂死）
static uint32_t sf_utf8_step(const char* p, const char* end) {
  unsigned char c = (unsigned char)*p;
  if (c < 0x80) return 1;
  uint32_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
  if (need == 1 || p + need > end) return 1;
  for (uint32_t i = 1; i < need; i++)
    if (((unsigned char)p[i] & 0xC0) != 0x80) return 1;
  return need;
}
// （2026-11-28 str 快速搜索轮）sf_prev_cp 随 str_cp_scan_back 退役删除；
// sf_mem_ascii 随 find/count 的 ASCII 快路径退役删除（fastsearch 全覆盖）。
static int64_t sf_cplen(Str* s) {
  // ASCII 快路径（同 object.cpp str_cplen）：无高位字节时字节数即码点数
  for (uint32_t i = 0; i < s->len; i++)
    if ((unsigned char)s->data[i] >= 0x80) goto slow;
  return s->len;
slow:
  {
    int64_t cnt = 0;
    const char* q = s->data, * e = s->data + s->len;
    while (q < e) { q += sf_utf8_step(q, e); cnt++; }
    return cnt;
  }
}
// 码点下标 → 字节偏移（cps 已钳位 ≤ 剩余码点数；from 为起始字节位）
static uint32_t sf_cp_to_byte(Str* s, uint32_t from, int64_t cps) {
  uint32_t bo = from;
  const char* e = s->data + s->len;
  while (cps > 0 && bo < s->len) { bo += sf_utf8_step(s->data + bo, e); cps--; }
  return bo;
}
// 字节区间内码点数（UTF-8 续字节 0b10xxxxxx 不计）：字节级 fastsearch 命中偏移
// → 码点下标的折算（一遍、分支弱依赖）
static int64_t sf_count_cp(const char* p, const char* e) {
  int64_t cps = 0;
  while (p < e) {
    if (((unsigned char)*p & 0xC0) != 0x80) cps++;
    p++;
  }
  return cps;
}
// insert_boundaries 核心（2026-11-28 用户裁定新增，引擎专有方法）：每个码点边界
// （含两端，共 cps+1 槽）插 to，count 限插点数（负=全插、0=原串返回）。
// 语义 ≡ CPython 的 s.replace('', to, count)——replace 本体对空 from 维持"返回
// 原串"的有意分歧，该等价能力由此具名方法独家提供。
static Value str_insert_boundaries(VM& vm, Str* s, Str* to, int64_t count) {
  int64_t maxc = count < 0 ? INT64_MAX : count;
  if (maxc <= 0 || to->len == 0) return v_ptrv(s);
  int64_t cps = pyl_str_cplen(s);
  if (maxc > cps + 1) maxc = cps + 1;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3：多路径出口自动摘登记
  sb.put(vm, to->data, to->len);  // 头边界（槽 0；maxc>=1 已保证）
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
static Value m_str_insert_boundaries(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
  // 2026-11-28 对齐 CPython ADJUST_INDICES（unicodeobject.c）：正 start 不钳到 n。
  // start>len 时由各消费者的 en<st 守卫出 -1/0/False（差分模糊 fs1 揭示：空针
  // find('',4) 须 -1、count('',4) 须 0、startswith('',4) 须 False——旧钳位会误报
  // 3/1/True；非空针两种钳位同出 -1，无行为差）
  if (e0 < 0) e0 = 0;
  if (e0 > n) e0 = n;
  *st = s0; *en = e0;
}
// find 族 / startswith 族窗口取参 + 码点→字节区间（2026-11-28 批次5A）。快路径：未给 start/end
// 且调用方声明整串可用（whole_ok）时，字节区间直接取整串——跳过 sf_cplen 与 sf_cp_to_byte 步行
// 到尾。原先 find 族每次三趟全串（码点计数、码点步行、fastsearch），startswith 同构；
// 1MB 串上 2 万次 startswith('x') 实测 15 秒（CPython 0.3 毫秒）。快路径下 st=en=0：
// 空针分支要读 en（返回窗内码点数），故空针不得走快路径；en<st 守卫在 0/0 下恒不命中，正确
static void find_window(Str* s, VM& vm, uint32_t args_base, int nargs, const char* who,
                        bool whole_ok, int64_t* st, int64_t* en, uint32_t* bs, uint32_t* be) {
  *st = 0; *en = 0; *bs = 0; *be = s->len;
  if (whole_ok && !MNARG(2) && !MNARG(3)) return;
  find_window_args(vm, args_base, nargs, sf_cplen(s), who, st, en);
  *bs = sf_cp_to_byte(s, 0, *st);
  *be = sf_cp_to_byte(s, *bs, *en - *st);
}
// startswith/endswith：接受 str 或 tuple（任一命中即真）；v0.13 补 start/end 窗（码点单位）。
// bs/be=窗口的字节区间，由调用方算一次（元组实参不逐候选重算）；st/en=码点窗口，
// 仅剩 en<st 守卫在用（start 超长时空串也须 False，见 find_window_args 头注）
static bool str_prefix_match_w(Str* s, Value arg, bool front, int64_t st, int64_t en,
                               uint32_t bs, uint32_t be) {
  if (en < st) return false;
  if (!(v_is_ptr(arg) && v_ptr(arg)->tt == T_STR)) return false;
  Str* p = (Str*)v_ptr(arg);
  if ((int64_t)p->len > (int64_t)(be - bs)) return false;
  return front ? memcmp(s->data + bs, p->data, p->len) == 0
               : memcmp(s->data + be - p->len, p->data, p->len) == 0;
}
static Value m_str_startswith(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "startswith");
  Str* s = as_str(vm, MSELF, "startswith");
  Value a = MARG(1);
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "startswith", true, &st, &en, &bs, &be);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++)
      if (str_prefix_match_w(s, tp->items[i], true, st, en, bs, be)) return VAL_TRUE;
    return VAL_FALSE;
  }
  as_str(vm, a, "startswith");  // 非 str 且非 tuple → TypeError
  return str_prefix_match_w(s, a, true, st, en, bs, be) ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_endswith(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "endswith");
  Str* s = as_str(vm, MSELF, "endswith");
  Value a = MARG(1);
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "endswith", true, &st, &en, &bs, &be);
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
    Tuple* tp = (Tuple*)v_ptr(a);
    for (uint32_t i = 0; i < tp->len; i++)
      if (str_prefix_match_w(s, tp->items[i], false, st, en, bs, be)) return VAL_TRUE;
    return VAL_FALSE;
  }
  as_str(vm, a, "endswith");
  return str_prefix_match_w(s, a, false, st, en, bs, be) ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_removeprefix(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "removeprefix");
  (void)nargs;
  Str* s = as_str(vm, MSELF, "removeprefix");
  Str* p = as_str(vm, MARG(1), "removeprefix");
  if (p->len <= s->len && memcmp(s->data, p->data, p->len) == 0)
    return v_ptrv(pyl_str_new(vm, s->data + p->len, s->len - p->len, false));
  return v_ptrv(s);
}
static Value m_str_removesuffix(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "removesuffix");
  (void)nargs;
  Str* s = as_str(vm, MSELF, "removesuffix");
  Str* p = as_str(vm, MARG(1), "removesuffix");
  if (p->len <= s->len && memcmp(s->data + s->len - p->len, p->data, p->len) == 0)
    return v_ptrv(pyl_str_new(vm, s->data, s->len - p->len, false));
  return v_ptrv(s);
}
// partition/rpartition 公共体（u32_partition_impl 同型参数化）：rev=true 自右向左
// 找分隔符；未命中返回 (s, '', '') / ('', '', s)——CPython 同
static Value str_partition_impl(VM& vm, uint32_t args_base, int nargs, bool rev) {
  const char* who = rev ? "rpartition" : "partition";
  MNEED(1, who);
  (void)nargs;
  Str* s = as_str(vm, MSELF, who);
  Str* sep = as_str(vm, MARG(1), who);
  if (sep->len == 0) pyl_error(vm, EXC_VALUE, "empty separator");
  // 2026-11-28 str 快速搜索轮：两向朴素扫描 → fastsearch（切片基址为字节偏移，
  // 无码点折算）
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
  // 构造窗（2026-11-23）：三 fresh 切片互为无根窗（后建者分配点可收先建者）
  Value parts[3] = {v_ptrv(pyl_str_new(vm, a, an, false)),
                    v_ptrv(pyl_str_new(vm, b, bn, false)),
                    v_ptrv(pyl_str_new(vm, c, cn, false))};
  return v_ptrv(pyl_new_tuple(vm, parts, 3));
}
static Value m_str_partition(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return str_partition_impl(vm, args_base, nargs, false);
}
static Value m_str_rpartition(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return str_partition_impl(vm, args_base, nargs, true);
}
// 填充对齐家族
static Value m_str_zfill(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "zfill");
  (void)nargs;
  Str* s = as_str(vm, MSELF, "zfill");
  int64_t w;
  if (!v_as_int64(vm, MARG(1), &w)) pyl_error(vm, EXC_TYPE, "zfill width must be int");
  // 宽度按码点（2026-11-24 u32str 轮 Part A：此前误比字节数——"中".zfill(3) 不补零）
  uint32_t cplen = pyl_str_cplen(s);
  // P1（2026-11-28 全量审查）：原 w > 4096 静默返回原串——'9'.zfill(5000) 得 '9'（CPython
  // 产出 5000 字符）。上限对齐 % 路径（PCT_FIELD_MAX = 16 Mi，strconv.cpp:301）：域内正确
  // 填充，超限报同款 ValueError
  if (w <= (int64_t)cplen) return v_ptrv(s);
  if (w > (1 << 24)) pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
  bool neg = s->len > 0 && (s->data[0] == '-' || s->data[0] == '+');
  char sign = neg ? s->data[0] : 0;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  if (sign) sb.putc1(vm, sign);
  for (int64_t i = 0; i < w - (int64_t)cplen; i++) sb.putc1(vm, '0');
  sb.put(vm, s->data + (neg ? 1 : 0), s->len - (neg ? 1 : 0));
  return v_ptrv(sb.finish(vm, false));
}
static Value just_impl(VM& vm, uint32_t args_base, int nargs, int mode) {
  MNEED(1, mode == 0 ? "ljust" : mode == 1 ? "rjust" : "center");
  // mode: 0 ljust（右补）1 rjust（左补）2 center
  Str* s = as_str(vm, MSELF, "ljust");
  int64_t w;
  if (!v_as_int64(vm, MARG(1), &w)) pyl_error(vm, EXC_TYPE, "width must be int");
  // 填充符：恰 1 码点（1-4 字节整序列复制；2026-11-24 u32str 轮 Part A：此前只取
  // 首字节——'x'.ljust(5, '中') 补出 4 个孤立 0xE4，且多字符填充符不报错）。实参转换
  // 期的校验先于宽度判断（CPython convert_uc4 同序：width ≤ len 时非法填充符照抛）
  const char* fillp = " ";
  uint32_t filln = 1;
  if (MNARG(2)) {
    Str* f = as_str(vm, MARG(2), "ljust");
    if (pyl_str_cplen(f) != 1)
      pyl_error(vm, EXC_TYPE, "The fill character must be exactly one character long");
    fillp = f->data;
    filln = f->len;
  }
  (void)nargs;
  uint32_t cplen = pyl_str_cplen(s);  // 宽度按码点（同 zfill：此前误比字节数）
  // P1（2026-11-28 全量审查）：同 zfill——w > 4096 静默返回原串改为 16 Mi 域内正确填充、
  // 超限报错（对齐 % 路径 PCT_FIELD_MAX 口径）
  if (w <= (int64_t)cplen) return v_ptrv(s);
  if (w > (1 << 24)) pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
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
    // 左补位 = pad/2 + (pad & width & 1)：CPython unicode_center 同式——奇数余量的
    // 落侧随 width 奇偶（'ab'.center(5) → '**ab*'；'abc'.center(6) → '*abc**'）。
    // 此前恒 pad/2（右多一），与 CPython 不符。🔴 format 的 ^ 对齐在 CPython 是另一条
    // 规则（恒 pad/2，strconv.cpp）——同名"居中"两处规则不同，勿统一
    int64_t left = pad / 2 + (pad & w & 1);
    putfill(left);
    sb.put(vm, s->data, s->len);
    putfill(pad - left);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_ljust(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return just_impl(vm, args_base, nargs, 0);
}
static Value m_str_rjust(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return just_impl(vm, args_base, nargs, 1);
}
static Value m_str_center(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return just_impl(vm, args_base, nargs, 2);
}
// 大小写变换与判定（ASCII 语义；非 ASCII 字节原样）
static Value m_str_title(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;   // v0.12 #5：词首 titlecase（title 专属映射优先，Lt 特例如 Ǆ→ǅ；
  Str* s = as_str(vm, MSELF, "title");   // 无则 upper），词内 lower；cased 判定 Unicode 级
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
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
static Value m_str_capitalize(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;   // v0.12 #5：首码点 upper（full）+ 其余 lower（full）
  Str* s = as_str(vm, MSELF, "capitalize");
  if (s->len == 0) return v_ptrv(pyl_str_new(vm, "", 0, false));
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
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
static Value m_str_swapcase(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;   // v0.12 #5：cased 字符取反形态（upper 形态→lower full；其余 cased→upper full）
  Str* s = as_str(vm, MSELF, "swapcase");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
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
// is* 判定（空串恒 False；isdigit/alpha/alnum/space 维持 ASCII 范围——Unicode 数值/
// 字母判定非本轮范围记档；isupper/islower/istitle 为 Unicode 码点级，v0.12 #5）
static Value m_str_isXX(VM& vm, uint32_t args_base, int nargs, Dict*, int which) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "isdigit");
  if (s->len == 0) return VAL_FALSE;
  if (which >= 4) {   // 4=isupper 5=islower 7=istitle：码点级
    bool any_cased = false, ok = true;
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
static Value m_str_isdigit(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 0); }
static Value m_str_isalpha(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 1); }
static Value m_str_isalnum(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 2); }
static Value m_str_isspace(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 3); }
static Value m_str_isupper(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 4); }
static Value m_str_istitle(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 7); }  // v0.12 #5（此前未注册）
static Value m_str_islower(VM& vm, uint32_t args_base, int nargs, Dict*) { return m_str_isXX(vm, args_base, nargs, nullptr, 5); }
// find 语义核心（str 全码点单位；空针=CPython 钳位边界语义）。
// 2026-11-28 str 快速搜索轮：字节级 strfind::fastsearch（BMH+布隆/长针 two-way，
// CPython 3.15.2 同型分派）接管正反两向；ASCII 快路径与 str_cp_scan_fwd/back
// 随之退役——字节级搜索对非 ASCII 同样安全（UTF-8 自同步：合法针首字节不可能
// 是续字节，全字匹配必落码点边界），命中偏移统一经 sf_count_cp 折算码点下标。
static int64_t str_find_impl(Str* s, Str* sub, int64_t st, int64_t en, uint32_t bs, uint32_t be,
                             bool rev) {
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
  return st + sf_count_cp(s->data + bs, s->data + bs + r);
}
static Value m_str_find(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "find");
  Str* s = as_str(vm, MSELF, "find");
  Str* sub = as_str(vm, MARG(1), "find");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "find", sub->len != 0, &st, &en, &bs, &be);
  return pyl_int(vm, str_find_impl(s, sub, st, en, bs, be, false));
}
static Value m_str_rfind(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "rfind");
  Str* s = as_str(vm, MSELF, "rfind");
  Str* sub = as_str(vm, MARG(1), "rfind");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "rfind", sub->len != 0, &st, &en, &bs, &be);
  return pyl_int(vm, str_find_impl(s, sub, st, en, bs, be, true));
}
static Value m_str_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Value r = m_str_find(vm, args_base, nargs, nullptr);
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_str_rindex(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Value r = m_str_rfind(vm, args_base, nargs, nullptr);
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_str_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "count");
  Str* s = as_str(vm, MSELF, "count");
  Str* sub = as_str(vm, MARG(1), "count");
  int64_t st, en; uint32_t bs, be;
  find_window(s, vm, args_base, nargs, "count", sub->len != 0, &st, &en, &bs, &be);
  if (en < st) return pyl_int(vm, 0);
  if (sub->len == 0) return pyl_int(vm, en - st + 1);  // CPython：空针=窗内码点数+1
  // 2026-11-28 str 快速搜索轮：字节级 fastsearch FAST_COUNT（非重叠）。计数无
  // 码点折算；n<m 时返回 -1（不可能命中）归零
  int64_t r = strfind::fastsearch(s->data + bs, (int64_t)(be - bs), sub->data,
                                  (int64_t)sub->len, INT64_MAX, strfind::FAST_COUNT);
  return pyl_int(vm, r < 0 ? 0 : r);
}
// str.format 核心（2026-11-24 u32str 轮自 m_str_format 拆出：u32str.format 经 to_str 复用
// 同一简化语法——{}/{0}/{name}/{:.spec}；不支持 {0.attr} 与 !r）。ARG(0)=self，实参自 1 起
Str* str_format_impl(VM& vm, Str* s, uint32_t args_base, int nargs, Dict* kw) {
  PinGuard pkw(vm, kw ? v_ptrv(kw) : VAL_NONE);  // 跨 format_value(__format__/__str__) 保活 kw（第二轮审核 Crit-1）
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  int auto_idx = 1;  // ARG(0)=self
  uint32_t i = 0;
  while (i < s->len) {
    if (s->data[i] == '{') {
      if (i + 1 < s->len && s->data[i + 1] == '{') { sb.putc1(vm, '{'); i += 2; continue; }
      // 保活表释放点（2026-11-25）：一个占位符一轮——format_value（可经 __format__ 跑用户
      // 代码）的说明串与产物在分支结束时放掉；不放在循环体顶部，免得每个字面字符都付一次
      KeepRelease kr(vm);
      uint32_t j = i + 1;
      std::string key, spec;
      char conv = 0;  // 转换符（M-2：CPython 的 !r/!s/!a，位于说明串之前——typing 弃用模板用 {name!r}）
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
        while (j < s->len && s->data[j] != '}') { spec.push_back(s->data[j]); j++; }
      }
      if (j >= s->len) pyl_error(vm, EXC_VALUE, "unmatched '{' in format");
      Value v = VAL_NONE;
      if (key.empty()) {
        if (auto_idx >= nargs) pyl_error(vm, EXC_INDEX, "Replacement index out of range");
        v = ARG(auto_idx++);
      } else {
        bool digit = !key.empty();
        for (char c : key)
          if (c < '0' || c > '9') digit = false;
        if (digit) {
          errno = 0;
          int64_t idx = strtoll(key.c_str(), nullptr, 10);  // 用户索引 0 基 → ARG(idx+1)（ARG0 为 self）
          if (errno == ERANGE || idx < 0 || idx >= nargs - 1)
            pyl_error(vm, EXC_INDEX, "Replacement index out of range");
          v = ARG((uint32_t)idx + 1);
        } else {
          if (!kw || !dict_get_str(vm, kw, pyl_str_new(vm, key.data(), (uint32_t)key.size(), true), &v))
            pyl_error(vm, EXC_KEY, "'%s'", key.c_str());
        }
      }
        // 转换符先于说明串应用（CPython：format(repr(v), spec)——!r 后接对齐说明串作用于
        // repr 串）。!s/!a 经 builtins 的 str/ascii 调用（可跑用户 __str__——本轮 KeepRelease 内）
        if (conv) {
          if (conv == 'r') {
            v = v_ptrv(pyl_repr(vm, v));
          } else {
            Value cfn;
            if (!dict_get_str(vm, vm.builtins, pyl_str_c(vm, conv == 's' ? "str" : "ascii"), &cfn))
              pyl_error(vm, EXC_NAME, "name '%s' is not defined", conv == 's' ? "str" : "ascii");
            Value cargs[1] = {v};
            v = pyl_call(vm, cfn, cargs, 1);
          }
        }
        // 说明串与格式化产物都要跨 format_value（可经 __format__ 钩子跑用户代码——GC
        // 点）保活；说明串在用完之前仅 C 局部持有（驻留表非 GC 根）
        Rooted<Str*> spec_s(vm, pyl_str_new(vm, spec.data(), (uint32_t)spec.size(), false));
        Str* sv = format_value(vm, v, spec_s);
        sb.put(vm, sv->data, sv->len);
      i = j + 1;
      continue;
    }
    if (s->data[i] == '}' && i + 1 < s->len && s->data[i + 1] == '}') { sb.putc1(vm, '}'); i += 2; continue; }
    sb.putc1(vm, s->data[i]);
    i++;
  }
  return sb.finish(vm, false);
}
static Value m_str_format(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return v_ptrv(str_format_impl(vm, as_str(vm, MSELF, "format"), args_base, nargs, kw));
}

// ---------------- list ----------------
static Value m_list_append(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "append");
  (void)nargs;
  list_push(vm, as_list(vm, MSELF, "append"), MARG(1));
  return VAL_NONE;
}
static Value m_list_extend(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "extend");
  (void)nargs;
  List* l = as_list(vm, MSELF, "extend");
  // 源是 list/tuple（精确类型，无用户代码）：一次预留 + memcpy（list_extend_bulk 带写屏障；
  // 2026-11-28 批次5A-A10②）。其余可迭代对象走下方逐元素路径
  if (v_is_ptr(MARG(1)) && (v_ptr(MARG(1))->tt == T_LIST || v_ptr(MARG(1))->tt == T_TUPLE)) {
    list_extend_bulk(vm, l, MARG(1));
    return VAL_NONE;
  }
  // R6 同类窗收编（2026-11-24 csv 轮审计）：裸 it（容器源=现造 T_ITER / 脚本 __iter__
  // 现造迭代器）无根跨 iternext——__next__ 内的 gc_check 可扫
  IterGuard ig(vm, MARG(1));
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  return VAL_NONE;
}
static void list_make_room(VM& vm, List* l) {
  if (l->size == l->cap) {
    uint32_t nc = l->cap ? l->cap * 2 : 8;
    // 纪律修复（2026-11-23）：裸 realloc 失败即覆写旧 items（泄漏不可恢复）+
    // cap 已抬升 → 后续 nullptr 偏移写。改走 pyl_realloc_checked（失败抛 MemoryError，
    // 旧块契约保全；list_push 同型）
    l->items = (Value*)pyl_realloc_checked(vm, l->items, l->cap * sizeof(Value), nc * sizeof(Value));
    l->cap = nc;
  }
}
static Value m_list_insert(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "insert");
  (void)nargs;
  List* l = as_list(vm, MSELF, "insert");
  int64_t idx;
  if (!v_as_int64(vm, MARG(1), &idx)) pyl_error(vm, EXC_TYPE, "insert index must be int");
  if (idx < 0) idx += l->size;
  if (idx < 0) idx = 0;
  if (idx > (int64_t)l->size) idx = l->size;
  list_make_room(vm, l);
  memmove(l->items + idx + 1, l->items + idx, (l->size - (uint32_t)idx) * sizeof(Value));
  l->items[idx] = MARG(2);
  l->size++;
  gc_barrier(vm, (GCObject*)l, MARG(2));
  return VAL_NONE;
}
static Value m_list_pop(VM& vm, uint32_t args_base, int nargs, Dict*) {
  List* l = as_list(vm, MSELF, "pop");
  int64_t idx = l->size - 1;
  if (MNARG(1) && !v_as_int64(vm, MARG(1), &idx)) pyl_error(vm, EXC_TYPE, "pop index must be int");
  if (idx < 0) idx += l->size;
  if (idx < 0 || idx >= (int64_t)l->size) pyl_error(vm, EXC_INDEX, "pop index out of range");
  Value r = l->items[idx];
  memmove(l->items + idx, l->items + idx + 1, (l->size - (uint32_t)idx - 1) * sizeof(Value));
  l->size--;
  return r;
}
static Value m_list_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "index");
  (void)nargs;
  List* l = as_list(vm, MSELF, "index");
  PinGuard pe(vm, VAL_NONE);
  for (uint32_t i = 0; i < l->size; i++) {  // nokeep: 每轮只产出布尔（pyl_eq），本轮不入表
    Value elem = l->items[i];
    pe.rebind(elem);
    if (pyl_eq(vm, elem, MARG(1))) return pyl_int(vm, i);
  }
  pyl_error(vm, EXC_VALUE, "value not in list");
}
static Value m_list_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "count");
  (void)nargs;
  List* l = as_list(vm, MSELF, "count");
  PinGuard pe(vm, VAL_NONE);
  int64_t c = 0;
  for (uint32_t i = 0; i < l->size; i++) {  // nokeep: 每轮只产出布尔（pyl_eq），本轮不入表
    Value elem = l->items[i];
    pe.rebind(elem);
    if (pyl_eq(vm, elem, MARG(1))) c++;
  }
  return pyl_int(vm, c);
}
static Value m_list_remove(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "remove");
  (void)nargs;
  List* l = as_list(vm, MSELF, "remove");
  PinGuard pe(vm, VAL_NONE);
  for (uint32_t i = 0; i < l->size; i++) {  // nokeep: 逐元素比较，只取布尔结果
    Value elem = l->items[i];
    pe.rebind(elem);
    if (pyl_eq(vm, elem, MARG(1))) {
      // pyl_eq 跑了用户 __eq__：它可能已经改了这张表（清空 / 缩短）。不复查则 (l->size - i - 1)
      // 在 uint32 下回绕成 0xFFFFFFFF，memmove 长度约 34 GB（2026-11-25，审核报告"致命 23"）。
      // 元素已不在表里：视作已删除（CPython 同——不报 "not in list"）
      if (i >= l->size) return VAL_NONE;
      memmove(l->items + i, l->items + i + 1, (l->size - i - 1) * sizeof(Value));
      l->size--;
      return VAL_NONE;
    }
  }
  pyl_error(vm, EXC_VALUE, "list.remove(x): x not in list");
}
static Value m_list_reverse(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "reverse");
  if (l->size > 1) {  // 空表 j=size-1 会无符号下溢
    for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
      Value t = l->items[i];
      l->items[i] = l->items[j];
      l->items[j] = t;
    }
  }
  return VAL_NONE;
}
static Value m_list_sort(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "sort");
  bool reverse = false;
  Value keyf = VAL_NONE;
  if (kw) {
    Value v;
    if (dict_get_str(vm, kw, pyl_str_c(vm, "reverse"), &v)) reverse = v_truthy_raw(v);
    if (dict_get_str(vm, kw, pyl_str_c(vm, "key"), &v)) keyf = v;
  }
  uint32_t sz = l->size;
  if (sz < 2) return VAL_NONE;
  // 【审计 P0 2026-11-22】键缓存+归并缓冲全数改 pinned GC List：key 函数与比较器
  // __lt__ 在指令边界打 gc_check，裸 malloc 数组里的 Value 无根即被收（307
  // cmp_to_key 压测崩真因——奇数趟 src=titem/tkey 时值仅存于裸数组）。items 亦
  // 快照入 List：keyf/比较器中途变更列表时算法全程不触 l->items，写回前以尺寸
  // 哨兵检测（增删必改尺寸），CPython "list modified during sort" 同型
  // 【2026-11-23 水位化】四 pin 句柄收编为单水位（余量迁移轮①）：分配前取
  // frame、逐个 gc_pin 不留句柄，unpin_frame 一次清 [pf, top)——setjmp 异常
  // 路径的手工摘除簿记整体退役（两路出口统一退水位）
  uint32_t pf = gc_pin_frame(vm);
  gc_pin(vm, keyf);  // 跨 key() / __lt__ 回调保活 key 函数（**d 清表 / CALL_LIST 覆盖 kreg 防 UAF；第二轮审核 Crit-1）
  // 四个缓冲建即钉（帧级水位统一回收）：它们要跨下面的 key 函数调用与比较
  //（pyl_call/pyl_cmp——GC 点）。历史：2026-11-24 u32str 轮（emergency 回收时期）曾因
  // "先全部建完再挂根"出过 sorted() 错序，现分配点不再是 GC 点，保留下来只为跨重入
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
  // key 函数/比较器可能抛异常（longjmp）：缓冲为 GC 托管 List（无需手清），
  // 水位在重抛前退回（防过度保活）——setjmp 两路出口统一走下方 unpin_frame
  jmp_buf sort_jb;
  jmp_buf* volatile saved_recover = vm.recover;
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile host_calls0 = vm.host_calls;
  Value pending_exc = VAL_NONE;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(sort_jb)) {
    pyl_land_recover(vm, &sort_jb, saved_recover, entry_co, entry_ci, entry_top,
                     host_calls0, pause_d0);
    pending_exc = vm.err;  // volatile 语义经结构成员/参数规避：此值仅在 longjmp 后写一次
  } else {
    vm.recover = &sort_jb;
    // nokeep: 本函数带本地 setjmp（禁 RAII）。更要注意：下面把 key 直接写进缓冲 List、没有
    // 写屏障（已知问题.md：List 晋升后会收走年轻 key）——pyl_call 收养进保活表的 key 恰好
    // 掩护了它。修那处之前不能在这里放掉表项
    for (uint32_t i = 0; i < sz; i++) {
      keys[i] = keyf == VAL_NONE ? items[i] : pyl_call(vm, keyf, &items[i], 1);
      if (l->size != sz) pyl_error(vm, EXC_VALUE, "list modified during sort");
    }
    // ---- Timsort 主干（2026-11-28 批次4）：run 检测 + minrun + 二分插入扩展 + run 栈自然归并
    //（无 gallop——正确性与近有序 O(n) 不依赖它；宽度倍增归并就此退役）。稳定/key 缓存/
    // 改动检测协议全保留：dcmp 每次比较后照查尺寸哨兵；等值恒取左（含 NaN c==2 按 0 处理）
    auto dcmp = [&](Value a, Value b) -> int {
      int c = pyl_cmp(vm, a, b);
      if (l->size != sz) pyl_error(vm, EXC_VALUE, "list modified during sort");
      return (c == 2) ? 0 : (reverse ? -c : c);  // d<0 = a 应在 b 前；NaN 无序按相等
    };
    // 二分插入：[lo,mid) 已序，扩展到 hi（等值插在其后——首个 d(keys[m],vk)>0 位）
    auto binsort_range = [&](uint32_t lo, uint32_t mid, uint32_t hi) {
      for (uint32_t i3 = mid; i3 < hi; i3++) {  // nokeep: 本地 setjmp 禁 RAII；比较只产出布尔
        Value vi = items[i3], vk = keys[i3];
        uint32_t a = lo, b = i3;
        while (a < b) {  // nokeep: 同上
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
        uint32_t a = 0, b = mi, k = lo;
        while (a < lenA && b < hi) {  // nokeep: 本地 setjmp 禁 RAII；比较只产出布尔
          if (dcmp(tkey[a], keys[b]) <= 0) { items[k] = titem[a]; keys[k] = tkey[a]; a++; }
          else { items[k] = items[b]; keys[k] = keys[b]; b++; }
          k++;
        }
        while (a < lenA) { items[k] = titem[a]; keys[k] = tkey[a]; a++; k++; }
        // B 剩余段原位（k..hi 与 b..hi 对齐），无需搬
      } else {
        memcpy(titem, items + mi, lenB * sizeof(Value));
        memcpy(tkey, keys + mi, lenB * sizeof(Value));
        uint32_t a = mi, b = lenB, k = hi;
        while (a > lo && b > 0) {  // nokeep: 同上
          if (dcmp(keys[a - 1], tkey[b - 1]) > 0) { k--; a--; items[k] = items[a]; keys[k] = keys[a]; }
          else { k--; b--; items[k] = titem[b]; keys[k] = tkey[b]; }  // 等值取 B：A 留前
        }
        while (b > 0) { k--; b--; items[k] = titem[b]; keys[k] = tkey[b]; }
        // A 剩余头部原位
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
    while (pos < sz) {  // nokeep: 本地 setjmp 禁 RAII；比较只产出布尔
      if (pos + 1 == sz) { run_start[nruns] = pos; run_len[nruns] = 1; nruns++; pos++; }
      else {
        int d0 = dcmp(keys[pos], keys[pos + 1]);
        uint32_t endp = pos + 1;
        if (d0 <= 0) {  // 非严格升（相等续跑——稳定）
          while (endp + 1 < sz && dcmp(keys[endp], keys[endp + 1]) <= 0) endp++;  // nokeep: 同上
          endp++;
        } else {  // 严格降 → 原地反转（相等不得入反转段——否则破坏稳定）
          while (endp + 1 < sz && dcmp(keys[endp], keys[endp + 1]) > 0) endp++;  // nokeep: 同上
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
    vm.recover = saved_recover;
  }
  gc_unpin_frame(vm, pf);  // 正常/异常两路统一退水位（List 本体交 GC）
  if (pending_exc != VAL_NONE) pyl_throw(vm, pending_exc);
  return VAL_NONE;
}
static Value m_list_clear(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "clear");
  l->size = 0;
  return VAL_NONE;
}
static Value m_list_copy(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "copy");
  List* out = pyl_new_list(vm);
  for (uint32_t i = 0; i < l->size; i++) list_push(vm, out, l->items[i]);
  return v_ptrv(out);
}

// ---------------- dict ----------------
static Value m_dict_get(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "get");
  Dict* d = as_dict(vm, MSELF, "get");
  Value out;
  if (dict_get(vm, d, MARG(1), &out)) return out;
  return MNARG(2) ? MARG(2) : VAL_NONE;
}
static Value m_dict_keys(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "keys");
  return v_ptrv(pyl_new_dictview(vm, d, 0));
}
static Value m_dict_values(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "values");
  return v_ptrv(pyl_new_dictview(vm, d, 1));
}
static Value m_dict_items(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "items");
  return v_ptrv(pyl_new_dictview(vm, d, 2));
}
static Value m_dict_setdefault(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "setdefault");
  Dict* d = as_dict(vm, MSELF, "setdefault");
  Value out;
  if (dict_get(vm, d, MARG(1), &out)) return out;
  Value def = MNARG(2) ? MARG(2) : VAL_NONE;
  dict_set(vm, d, MARG(1), def);
  return def;
}
static Value m_dict_update(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Dict* d = as_dict(vm, MSELF, "update");
  // P1（2026-11-28 全量审查）：kw 形参原先未接——d.update(x=1) 静默丢全部关键字实参
  if (MNARG(1)) {  // 位置实参（映射/键值对序列）在前，关键字实参后应用（CPython dict.update 同序）
  Value src_v = MARG(1);
  // mappingproxy（类 __dict__ 视图）是映射：按底层字典（视图留在实参槽上保活）
  if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_MAPPINGPROXY)
    src_v = v_ptrv(((MappingProxy*)v_ptr(src_v))->d);
  src_v = pyl_payload(vm, src_v, PK_DICT);  // dict 子类实例：按载荷（实例留在实参槽上保活）
  if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_DICT) {
    Dict* src = (Dict*)v_ptr(src_v);
    for (uint32_t i = 0; i < src->esize; i++) {
      KeepRelease kr(vm);  // 保活表释放点（2026-11-25）
      if (src->entries[i].k == VAL_UNDEF) continue;
      // 键、值先按位拷出并钉住（2026-11-25，审核报告"致命 28"）：下面 dict_set 会跑键的
      // __hash__ / __eq__——用户代码期间可能把这个条目从 src 删掉，只存在于 C 局部里的值
      // 随 GC 被回收后存进 d
      Value k = src->entries[i].k, v = src->entries[i].v;
      PinGuard pk(vm, k);
      PinGuard pv(vm, v);
      dict_set(vm, d, k, v);
    }
  } else {
    IterGuard ig(vm, MARG(1));  // L3：fresh T_ITER/当前对跨 dict_set 重入双根
    Value kv;
    while (true) {
      KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
      if (!ig.next(&kv)) break;
      if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_TUPLE && ((Tuple*)v_ptr(kv))->len == 2))
        pyl_error(vm, EXC_TYPE, "update expects (k, v) pairs");
      Tuple* t = (Tuple*)v_ptr(kv);
      dict_set(vm, d, t->items[0], t->items[1]);
    }
  }
  }  // MNARG(1) 位置实参分支收口
  // 关键字实参：与上面映射分支同款防重入（dict_set 跑键 __hash__/__eq__ 期间用户代码
  // 可改写 kw——逐条按位拷出钉住；遍历一律 esize）
  if (kw) {
    for (uint32_t i = 0; i < kw->esize; i++) {
      KeepRelease kr(vm);
      if (kw->entries[i].k == VAL_UNDEF) continue;
      Value k = kw->entries[i].k, v = kw->entries[i].v;
      PinGuard pk(vm, k);
      PinGuard pv(vm, v);
      dict_set(vm, d, k, v);
    }
  }
  return VAL_NONE;
}
static Value m_dict_pop(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "pop");
  Dict* d = as_dict(vm, MSELF, "pop");
  // 定位一次、按当时的下标删（2026-11-25，审核报告"致命 28"）：原先 dict_get 取出值后 dict_del
  // 重新查找——又跑一遍键的 __hash__ / __eq__，用户代码里 d.clear() + gc.collect() 之后，
  // 取出的值已被回收，原样返回给调用方（投毒档得 <object>）。
  // 定位之后不再有用户代码：dict_del_at 不重入、分配点不是 GC 点，返回值由调用指令直接写回
  // 寄存器——取出的值不需要钉
  int32_t ei = dict_find_index(vm, d, MARG(1));  // 本函数唯一一次用户代码
  if (ei >= 0) {
    Value vv = d->entries[ei].v;
    dict_del_at(vm, d, (uint32_t)ei);
    return vv;
  }
  if (MNARG(2)) return MARG(2);
  Str* r = pyl_repr(vm, MARG(1));
  pyl_error(vm, EXC_KEY, "%s", r->data);
}
static Value m_dict_popitem(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "popitem");
  for (int64_t i = (int64_t)d->esize - 1; i >= 0; i--) {  // nokeep: 按下标删 + 建元组，全程不跑用户代码
    if (d->entries[i].k == VAL_UNDEF) continue;
    Value kv[2] = {d->entries[i].k, d->entries[i].v};
    // 按下标删，不再跑键的 __hash__（同 m_dict_pop）——原先为了跨那次重入而钉住 kv，
    // 现在没有 GC 点可跨（trav_check R14）
    dict_del_at(vm, d, (uint32_t)i);
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
  }
  pyl_error(vm, EXC_KEY, "popitem(): dictionary is empty");
}
static Value m_dict_clear(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "clear");
  // 直接释放（2026-11-25）：原先按下标遍历逐个 dict_del——删到第 10 个触发压缩 rehash，
  // 下标越过被搬走的幸存条目，≥10 个元素的字典只删掉一半（见 dict_clear 注释）
  dict_clear(vm, d);
  return VAL_NONE;
}
static Value m_dict_copy(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "copy");
  Rooted<Dict*> out(vm, pyl_new_dict(vm));  // L3：构造窗挂根（实例键 __hash__/__eq__ 重入）
  for (uint32_t i = 0; i < d->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
    if (d->entries[i].k == VAL_UNDEF) continue;
    // 键、值先按位拷出并钉住：dict_set 跑键的 __hash__ / __eq__ 期间，源字典里的这个条目
    // 可能被用户代码删掉（同 m_dict_update）
    Value k = d->entries[i].k, v = d->entries[i].v;
    PinGuard pk(vm, k);
    PinGuard pv(vm, v);
    dict_set(vm, out, k, v);
  }
  return v_ptrv(out);
}

// ---- mappingproxy 的方法（typing 轮 3d-2）：self 是只读视图，把栈上的 self 槽临时换成它包的
// 底层字典、调对应的 dict 方法、再换回来——逻辑完全复用，不会出现两份实现不一致。
// 底层字典在调用期间存活：调用者持有视图（栈上），视图的 GC 标记覆盖它。
// CPython 的 mappingproxy 只有这几个方法 + keys/values/items 视图：update/pop/setdefault/clear
// 不存在（AttributeError），只读性由此保证
static Dict* mp_self_dict(VM& vm, Value s) {
  if (!(v_is_ptr(s) && v_ptr(s)->tt == T_MAPPINGPROXY))
    pyl_error(vm, EXC_TYPE, "descriptor 'method' of 'mappingproxy' object needs an argument");
  return ((MappingProxy*)v_ptr(s))->d;
}
// 把 self 槽换成底层字典后调 dict 方法 fn。pyl_error 是 longjmp——换回 self 的那步不会执行，
// 但那一帧随即被丢弃，栈槽的旧值无人再读
static Value mp_forward(VM& vm, uint32_t args_base, int nargs, Dict* kw,
                       Value (*fn)(VM&, uint32_t, int, Dict*)) {
  Dict* d = mp_self_dict(vm, MSELF);
  vm.co->stack[args_base] = v_ptrv(d);
  return fn(vm, args_base, nargs, kw);
}
static Value m_mp_get(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_get);
}
static Value m_mp_keys(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_keys);
}
static Value m_mp_values(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_values);
}
static Value m_mp_items(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_items);
}
static Value m_mp_copy(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return mp_forward(vm, args_base, nargs, kw, m_dict_copy);
}

// ---------------- memoryview（本次轮）----------------
// C 序（fortran=true 时列主序）拉平为新 Bytes：tobytes/hex 的公共底座。
// 1 维 C/F 同序（逻辑下标序）；连续 1 维整段 memcpy 快路径
static Bytes* mv_to_bytes_flat(VM& vm, MemView* m, bool fortran) {
  uint64_t total = (uint64_t)m->len * m->itemsize;
  Bytes* out = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
  out->len = (uint32_t)total;
  if (m->len == 0) {
    out->hash = 0;  // 惰性（批次5B-B3）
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
  out->hash = 0;  // 惰性（批次5B-B3）
  return out;
}
// ND 嵌套 tolist：递归子层与 unpack 只做纯分配（gc_alloc/list_push 扩容不收集；分配失败
// 走 longjmp）——本层 l 持有期间无收集点，无需 pin（R14 核实）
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
static Value m_mv_tobytes(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  bool fortran = false;
  Value ov = VAL_UNDEF;
  if (nargs >= 2) ov = MARG(1);
  if (kw && kw->elive) {
    Value kv;
    if (dict_get_str(vm, kw, pyl_str_c(vm, "order"), &kv)) {
      if (nargs >= 2)
        pyl_error(vm, EXC_TYPE, "argument for memoryview.tobytes() given by name and position");
      ov = kv;
    }
  }
  if (nargs >= 3)
    pyl_error(vm, EXC_TYPE, "tobytes() takes at most 2 arguments (%d given)", nargs);
  if (nargs >= 2 || (kw && kw->elive && ov != VAL_UNDEF)) {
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
  return v_ptrv(mv_to_bytes_flat(vm, m, fortran));
}
static Value m_mv_tolist(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  if (m->ndim == 0)  // 0 维返回元素本身（CPython 同）
    return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
  return mv_tolist_rec(vm, m, 0, m->data);
}
static Value m_mv_release(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  if (!m->released) {  // 幂等（CPython 同）；归还基对象导出计数
    m->released = 1;
    if (v_is_ptr(m->owner) && v_ptr(m->owner)->tt == T_BYTEARRAY)
      ((ByteArray*)v_ptr(m->owner))->exports--;
    // 清陈旧引用：data 不可再指向基缓冲（released 后一律 ValueError，CPython 同——
    // 实测 3.15.2 mv.obj 亦 raise），owner 清空后 gc_free_memview 也不会二次递减
    m->owner = VAL_NONE;
    m->data = nullptr;
  }
  return VAL_NONE;
}
static Value m_mv_toreadonly(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  // 同几何派生、readonly 置 1（两侧独立可 release——各持一份导出）
  return mv_derive(vm, m, m->data, m->len, 1, mv_shape(m), mv_strides(m));
}
static Value m_mv_enter(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  return MSELF;
}
static Value m_mv_exit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return m_mv_release(vm, args_base, nargs, nullptr);
}
// 显式 dunder 属性访问的包装（m.__len__() 等；协议运算走 object.cpp 咽喉点不经方法表）
static Value m_mv_dunder_len(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  return pyl_int(vm, (int64_t)pyl_len(vm, MSELF));
}
static Value m_mv_dunder_getitem(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "__getitem__");
  return pyl_getitem(vm, MSELF, MARG(1));
}
static Value m_mv_dunder_setitem(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "__setitem__");
  pyl_setitem(vm, MSELF, MARG(1), MARG(2));
  return VAL_NONE;
}
static Value m_mv_dunder_iter(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  return pyl_getiter(vm, MSELF);
}
static Value m_mv_dunder_eq(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "__eq__");
  return pyl_eq(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
static Value m_mv_dunder_ne(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "__ne__");
  return pyl_ne(vm, MSELF, MARG(1)) ? VAL_TRUE : VAL_FALSE;
}
static Value m_mv_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "count");
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  if (m->ndim == 0) pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");  // iter 同款
  if (m->ndim > 1)
    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
  Value want = MARG(1);
  uint32_t hit = 0;
  for (uint32_t i = 0; i < m->len; i++) {
    KeepRelease kr(vm);  // want 可为带 __eq__ 的实例——pyl_eq 真重入
    Value e = mv_unpack_one(vm, mv_elem1(m, (int64_t)i), m->fmt, m->itemsize);
    if (pyl_eq(vm, e, want)) hit++;
    // __eq__ 重入可 release 本视图（data 已置空）——下轮先验活再取元素（悬垂读防线）
    mv_check_live(vm, m);
  }
  return pyl_int(vm, hit);
}
static Value m_mv_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
    if (st < 0) st += (int64_t)m->len;
    if (st < 0) st = 0;
    if (st > (int64_t)m->len) st = (int64_t)m->len;
  }
  if (nargs >= 4) {
    if (!v_as_int64(vm, MARG(3), &en))
      pyl_error(vm, EXC_TYPE, "slice indices must be integers");
    if (en < 0) en += (int64_t)m->len;
    if (en < 0) en = 0;
    if (en > (int64_t)m->len) en = (int64_t)m->len;
  }
  Value want = MARG(1);
  for (int64_t i = st; i < en; i++) {
    KeepRelease kr(vm);  // want 可为带 __eq__ 的实例——pyl_eq 真重入
    Value e = mv_unpack_one(vm, mv_elem1(m, i), m->fmt, m->itemsize);
    if (pyl_eq(vm, e, want)) return pyl_int(vm, i);
    mv_check_live(vm, m);  // 同 m_mv_count：重入释放后下轮先验活
  }
  pyl_error(vm, EXC_VALUE, "memoryview.index(x): x not found");
}
// hex(sep=None, bytes_per_sep=1)：非连续先 C 序拉平（CPython 同）；组边界——bps>0 自右数、
// bps<0 自左数，|bps| >= nbytes 无分隔（CPython pystrhex 同款）
static Value m_mv_hex(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
  // flat 持有期间只有 StrBuf 扩容（纯分配，失败 longjmp）——无收集点，无需 pin（R14 核实）
  const char* H = PYL_HEX_LC;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  uint32_t n = flat->len;
  for (uint32_t i = 0; i < n; i++) {
    // sep 在字节 i 之前输出 = "i-1 之后的组边界"。bps>0 自右数：i-1 之后剩 n-i 字节须整组；
    // bps<0 自左数：i 是整组首位（i % 组距 == 0）。|组距| >= n 无分隔（CPython pystrhex 同款）
    if (sep >= 0 && i > 0 && bps != 0) {
      uint64_t a = bps < 0 ? (uint64_t)-bps : (uint64_t)bps;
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
// cast(format[, shape])：新视图共享基（self 不动）。校验序同 CPython cast_to_1D/cast_to_ND；
// 'Zf'/'Zd' 与 x/s/p 在"原生格式"检查处拒收（本引擎无 complex——偏差记档）
static Value m_mv_cast(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  MemView* m = (MemView*)v_ptr(MSELF);
  mv_check_live(vm, m);
  Value fv = nargs >= 2 ? MARG(1) : VAL_UNDEF;
  Value shp = nargs >= 3 ? MARG(2) : VAL_UNDEF;
  if (kw && kw->elive) {
    Value kv;
    if (dict_get_str(vm, kw, pyl_str_c(vm, "shape"), &kv)) {
      if (nargs >= 3)
        pyl_error(vm, EXC_TYPE, "argument for memoryview.cast() given by name and position");
      shp = kv;
    }
  }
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
    uint32_t nsh = v_ptr(shp)->tt == T_LIST ? ((List*)v_ptr(shp))->size
                                            : ((Tuple*)v_ptr(shp))->len;
    if (nsh > 64)
      pyl_error(vm, EXC_VALUE, "memoryview: number of dimensions must not exceed 64");
    if (m->ndim != 1 && nsh != 1)
      pyl_error(vm, EXC_TYPE, "memoryview: cast must be 1D -> ND or ND -> 1D");
    // 逐元素取 int（>0 校验）；乘积 == nbytes / itemsize。
    // 🔴累乘前按除法查回绕：274177×67280421310721 = 2^64+1 回绕成 1 可绕过等值
    // 检查伪造巨型 strides（tolist 越界读 0xC0000005）。CPython 对超 SSIZE_MAX 报
    // ValueError "memoryview.cast(): product(shape) > SSIZE_MAX"——对齐同款
    uint64_t prod = 1;
    for (uint32_t i = 0; i < nsh; i++) {
      Value e = v_ptr(shp)->tt == T_LIST ? ((List*)v_ptr(shp))->items[i]
                                         : ((Tuple*)v_ptr(shp))->items[i];
      int64_t v;
      if (!v_as_int64(vm, e, &v))
        pyl_error(vm, EXC_TYPE, "memoryview.cast(): elements of shape must be integers");
      if (v <= 0)
        pyl_error(vm, EXC_VALUE, "memoryview.cast(): elements of shape must be integers > 0");
      if (prod > (uint64_t)INT64_MAX / (uint64_t)v)
        pyl_error(vm, EXC_VALUE, "memoryview.cast(): product(shape) > SSIZE_MAX");
      prod *= (uint64_t)v;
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
      for (uint32_t i = 0; i < nsh; i++) {
        Value e = v_ptr(shp)->tt == T_LIST ? ((List*)v_ptr(shp))->items[i]
                                           : ((Tuple*)v_ptr(shp))->items[i];
        int64_t v;
        v_as_int64(vm, e, &v);  // 已校验过 int>0
        shape64[i] = v;
      }
      int64_t st = (int64_t)ditem;
      for (int i = (int)nsh - 1; i >= 0; i--) {  // C 连续 strides
        strides64[i] = st;
        st *= shape64[i];
      }
    }
  }
  // 建结果视图（ndim 可能变——内联构造，不用 mv_derive）
  MemView* r = (MemView*)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t) * ndim);
  r->owner = m->owner;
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
  if (v_is_ptr(m->owner) && v_ptr(m->owner)->tt == T_BYTEARRAY)
    ((ByteArray*)v_ptr(m->owner))->exports++;
  return v_ptrv(r);
}

// ---------------- tuple / generator ----------------
static Value m_tuple_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "index");
  (void)nargs;
  Tuple* t = (Tuple*)v_ptr(MSELF);
  for (uint32_t i = 0; i < t->len; i++)  // nokeep: 每轮只产出布尔（pyl_eq），本轮不入表
    if (pyl_eq(vm, t->items[i], MARG(1))) return pyl_int(vm, i);
  pyl_error(vm, EXC_VALUE, "tuple.index(x): x not in tuple");
}
static Value m_tuple_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "count");
  (void)nargs;
  Tuple* t = (Tuple*)v_ptr(MSELF);
  int64_t c = 0;
  for (uint32_t i = 0; i < t->len; i++)  // nokeep: 每轮只产出布尔（pyl_eq），本轮不入表
    if (pyl_eq(vm, t->items[i], MARG(1))) c++;
  return pyl_int(vm, c);
}
// 生成器辅助：从 builtins 取 GeneratorExit 类并构造实例
static Value make_genexit(VM& vm) {
  Value cls;
  if (!dict_get_str(vm, vm.builtins, pyl_str_c(vm, "GeneratorExit"), &cls) ||
      !(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_RUNTIME, "GeneratorExit class missing");
  return pyl_call(vm, cls, nullptr, 0);
}
static bool exc_is_genexit(VM& vm, Value exc) {
  if (!(v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE)) return false;
  Value cls;
  if (!dict_get_str(vm, vm.builtins, pyl_str_c(vm, "GeneratorExit"), &cls)) return false;
  Instance* in = (Instance*)v_ptr(exc);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == (Type*)v_ptr(cls)) return true;
  return false;
}
// dict 视图 isdisjoint（v0.12 偏差#1）：物化为 set 后判交集空（keys/items；
// values 视图无此方法——CPython 同为 AttributeError）
static Value m_dv_isdisjoint(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "isdisjoint() takes exactly one argument");
  DictView* v = (DictView*)v_ptr(MSELF);
  if (v->kind == 1)
    pyl_error(vm, EXC_ATTRIBUTE, "'dict_values' object has no attribute 'isdisjoint'");
  RootScope scope(vm);  // 视图 / 物化 set 的根（原四个句柄退役）
  scope.keep(v_ptrv(v));
  Set* s = pyl_dictview_as_set(vm, v);   // 物化（返回前挂根，pyl.h 契约）
  scope.keep(v_ptrv(s));
  Value sv = v_ptrv(s);
  bool dis = true;
  // 迭代器+当前元素双根（原 it / elem 两槽）：iternext 可分配（实例 __iter__/__next__）
  IterGuard ig(vm, vm.co->stack[args_base + 1]);  // 参数（ARG(0)=self）
  Value elem;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&elem)) break;
    if (pyl_contains(vm, elem, sv)) { dis = false; break; }
  }
  return dis ? VAL_TRUE : VAL_FALSE;
}

static Value m_gen_send(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "send: expected generator");
  bool err;
  Value r = pyl_resume(vm, (Coroutine*)v_ptr(MSELF), MNARG(1) ? MARG(1) : VAL_NONE, &err);
  if (err) pyl_throw(vm, r);  // v0.8 修复：异常穿透（原吞错为返回值——await 链依赖）
  return r;
}
static Value m_gen_close(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
  }
  return VAL_NONE;
}
static Value m_gen_throw(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
  return r;
}

// ---------------- set ----------------
static Set* as_set(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_SET))
    pyl_error(vm, EXC_TYPE, "%s: expected set, got '%s'", who, pyl_type_name(vm, v));
  return (Set*)v_ptr(v);
}
static void set_check_mutable(VM& vm, Set* s, const char* who) {
  if (s->frozen)
    pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute '%s'", who);
}
static Value m_set_add(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "add");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "add");
  set_check_mutable(vm, s, "add");
  set_add(vm, s, MARG(1));
  return VAL_NONE;
}
static Value m_set_remove(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "remove");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "remove");
  set_check_mutable(vm, s, "remove");
  if (!dict_del(vm, s->items, MARG(1))) {
    Str* r = pyl_repr(vm, MARG(1));
    pyl_error(vm, EXC_KEY, "%s", r->data);
  }
  return VAL_NONE;
}
static Value m_set_discard(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "discard");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "discard");
  set_check_mutable(vm, s, "discard");
  dict_del(vm, s->items, MARG(1));
  return VAL_NONE;
}
static Value m_set_pop(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Set* s = as_set(vm, MSELF, "pop");
  set_check_mutable(vm, s, "pop");
  // 自 head 游标起扫（2026-11-28 批次5A-A2）：不变式"其下全死、head<esize ⇒ entries[head] 存活"
  //（pyl.h Dict 注）⇒ 首轮即命中，均摊 O(1)。取出顺序不变（仍是条目序里最先存活的元素，
  // 常见形态下与 CPython 同：set(range(n)).pop() 得 0）。原自下标 0 扫：死槽在扫描方向堆积，
  // 排空 O(n²)（2 万元素实测 17ms，且随规模平方增长）
  Dict* it = s->items;
  for (uint32_t i = it->head; i < it->esize; i++) {  // nokeep: 按下标删，全程不跑用户代码
    Value k = it->entries[i].k;
    if (k == VAL_UNDEF) continue;
    // 按下标删，不重入（同 m_dict_pop）——原先 dict_del 重新跑键的 __hash__，用户代码期间
    // 元素可能被回收后原样返回；现在没有 GC 点可跨，取出的元素不需要钉
    dict_del_at(vm, it, i);
    return k;
  }
  pyl_error(vm, EXC_KEY, "'pop from an empty set'");
}
static Value m_set_clear(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Set* s = as_set(vm, MSELF, "clear");
  set_check_mutable(vm, s, "clear");
  dict_clear(vm, s->items);  // 同 m_dict_clear：原先逐个 dict_del 触发压缩 rehash 后漏删
  return VAL_NONE;
}
static Set* set_copy_of(VM& vm, Set* s);  // 定义在"产新集合族"段
static Value m_set_copy(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  return v_ptrv(set_copy_of(vm, as_set(vm, MSELF, "copy")));
}
// update 族：合并 ARG(1..n) 全部 iterable（frozen 结果走 dict_set 绕过写保护）
static void set_absorb(VM& vm, Set* s, Value itv) {
  // 目标集合可能是 C 局部新建（coerce/union）：Rooted 跨迭代挂根；IterGuard
  // 护 fresh T_ITER/元素（L3 守卫化——生成器 resume/实例键重入均覆盖）
  Rooted<Set*> rs(vm, s);
  IterGuard ig(vm, itv);
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&out)) break;
    dict_set(vm, s->items, out, VAL_NONE);
  }
}
// 非 set 参数物化为临时集合（交集/差集/比较族接受任意可迭代，CPython 语义）。
// 2026-11-25：返回 Set 的 Value（参数本身是 set 时原样返回）——fresh 产物跨后续
// dict_get/dict_set 的实例键重入须有根，调用方一律放进作用域根（RootScope::keep）
// 后再取指针；原"出参句柄 pin_out（0=未钉）"与调用方的逐出口摘根退役
static Value coerce_setarg(VM& vm, Value v) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_SET) return v;
  Rooted<Set*> t(vm, pyl_new_set(vm, false));  // 先挂根再 absorb（absorb 分配点不悬窗）
  set_absorb(vm, t, v);
  return v_ptrv(t);
}
static Value m_set_update(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Set* s = as_set(vm, MSELF, "update");
  set_check_mutable(vm, s, "update");
  for (int i = 1; i < nargs; i++) set_absorb(vm, s, ARG(i));  // nokeep: 每轮一个实参；释放点在 set_absorb 的循环里
  return VAL_NONE;
}
// update 族的"按谓词删元素"公共体：drop_if_in_o=true 差集（在 o 中→删）、
// false 交集补（不在 o 中→删）。两阶段先收集再删：dict_del 触发压缩，
// 迭代中直接删会漏（同 dict_clear 教训）
static void set_drop_update(VM& vm, Set* s, Value arg, bool drop_if_in_o) {
  KeepRelease kr(vm);  // 保活表释放点：本轮 o / drop 的表项轮末放掉（先于它，scope 已把栈槽收回）
  RootScope scope(vm);  // 本轮 o/drop 批量挂根，循环体末统一回收
  Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, arg)));
  List* drop = pyl_new_list(vm);
  scope.keep(v_ptrv(drop));
  Value vo;
  for (uint32_t i = 0; i < s->items->esize; i++) {
    KeepRelease kr2(vm);  // 保活表释放点
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    // 钉住 k 再查 o：dict_get 跑键的 __hash__ / __eq__，用户代码期间 s 可能被清空，
    // 之后 list_push 进 drop 的就是已释放的键（下一阶段 dict_del 再用它即悬垂）
    PinGuard pk(vm, k);
    if (dict_get(vm, o->items, k, &vo) == drop_if_in_o) list_push(vm, drop, k);
  }
  for (uint32_t i = 0; i < drop->size; i++) {
    KeepRelease kr2(vm);  // 保活表释放点
    dict_del(vm, s->items, drop->items[i]);
  }
}
static Value m_set_intersection_update(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Set* s = as_set(vm, MSELF, "intersection_update");
  set_check_mutable(vm, s, "intersection_update");
  // nokeep: 释放点在 set_drop_update 入口（本轮 o/drop 取值之前）
  for (int a = 1; a < nargs; a++) set_drop_update(vm, s, ARG(a), false);
  return VAL_NONE;
}
static Value m_set_difference_update(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Set* s = as_set(vm, MSELF, "difference_update");
  set_check_mutable(vm, s, "difference_update");
  // nokeep: 释放点在 set_drop_update 入口（本轮 o/drop 取值之前）
  for (int a = 1; a < nargs; a++) set_drop_update(vm, s, ARG(a), true);
  return VAL_NONE;
}
static Value m_set_symdiff_update(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "symdiff_update");
  Set* s = as_set(vm, MSELF, "symmetric_difference_update");
  set_check_mutable(vm, s, "symmetric_difference_update");
  RootScope scope(vm);  // o/drop/add 批量挂根，函数末统一回收
  Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, MARG(1))));
  // s Δ o = (s−o) ∪ (o−s)：两份名单都按"原始 s"判定后再执行，
  // 否则先删共享元素会导致 o 侧把它们当作"不在 s"而加回
  List* drop = pyl_new_list(vm);   // s 中与 o 共享 → 删
  scope.keep(v_ptrv(drop));
  List* add = pyl_new_list(vm);    // o 中不在 s → 加
  scope.keep(v_ptrv(add));
  Value vo;
  for (uint32_t i = 0; i < s->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    PinGuard pk(vm, k);  // 钉住 k 再查 o（同 intersection_update）
    if (dict_get(vm, o->items, k, &vo)) list_push(vm, drop, k);
  }
  for (uint32_t i = 0; i < o->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
    Value k = o->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    PinGuard pk(vm, k);  // 同上：查 s 期间 o 可能被改
    if (!dict_get(vm, s->items, k, &vo)) list_push(vm, add, k);
  }
  for (uint32_t i = 0; i < drop->size; i++) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）
    dict_del(vm, s->items, drop->items[i]);
  }
  for (uint32_t i = 0; i < add->size; i++) {
    KeepRelease kr(vm);  // 保活表释放点
    dict_set(vm, s->items, add->items[i], VAL_NONE);
  }
  return VAL_NONE;
}
// 产新集合族（frozen 随 receiver）
static Set* set_copy_of(VM& vm, Set* s) {
  Rooted<Set*> out(vm, pyl_new_set(vm, s->frozen != 0));  // L3：构造窗挂根
  for (uint32_t i = 0; i < s->items->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    PinGuard pk(vm, k);  // 同 m_set_copy
    dict_set(vm, out->items, k, VAL_NONE);
  }
  return out;
}
static Value m_set_union(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Set* s = as_set(vm, MSELF, "union");
  Set* acc = set_copy_of(vm, s);
  for (int a = 1; a < nargs; a++) set_absorb(vm, acc, ARG(a));  // nokeep: 每轮一个实参；释放点在 set_absorb 的循环里
  return v_ptrv(acc);
}
static Value m_set_intersection(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Set* s = as_set(vm, MSELF, "intersection");
  Set* acc = set_copy_of(vm, s);
  Rooted<Set*> racc(vm, acc);  // L3：acc 跨轮持续挂根（rebind 换持旧值交 GC）
  for (int a = 1; a < nargs; a++) {  // nokeep: 每轮一个实参（个数为界）；释放点在 set_absorb 的循环里
    RootScope scope(vm);  // 本轮 o/na 挂根，循环体末统一回收
    Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, ARG(a))));
    Set* na = pyl_new_set(vm, s->frozen != 0);
    scope.keep(v_ptrv(na));
    Value vo;
    for (uint32_t i = 0; i < acc->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
      Value k = acc->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      PinGuard pk(vm, k);  // 钉住 k 跨 dict_get + dict_set（两者的 __hash__ / __eq__ 都可能改 acc）
      if (dict_get(vm, o->items, k, &vo)) dict_set(vm, na->items, k, VAL_NONE);
    }
    racc.rebind(na);  // 换持后 na 由 racc 护（旧 acc 交 GC），再退本轮水位
    acc = na;
  }
  return v_ptrv(acc);
}
static Value m_set_difference(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Set* s = as_set(vm, MSELF, "difference");
  Rooted<Set*> drops(vm, pyl_new_set(vm, false));  // L3：构造窗挂根
  for (int a = 1; a < nargs; a++) {  // nokeep: 每轮一个实参（个数为界）；释放点在 set_absorb 的循环里
    RootScope scope(vm);  // 本轮 o 挂根，循环体末统一回收
    Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, ARG(a))));
    for (uint32_t i = 0; i < o->items->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
      Value k = o->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      PinGuard pk(vm, k);  // 同 m_set_copy
      dict_set(vm, drops->items, k, VAL_NONE);
    }
  }
  Value vo;
  Rooted<Set*> out(vm, pyl_new_set(vm, s->frozen != 0));  // L3：构造窗挂根
  for (uint32_t i = 0; i < s->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
    Value k = s->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    PinGuard pk(vm, k);  // 钉住 k 跨 dict_get + dict_set
    if (!dict_get(vm, drops->items, k, &vo)) dict_set(vm, out->items, k, VAL_NONE);
  }
  return v_ptrv(out);
}
static Value m_set_symdiff(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "symdiff");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "symmetric_difference");
  RootScope scope(vm);
  Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, MARG(1))));  // 挂根：pyl_arith 集合环有重入
  return pyl_arith(vm, OP_BXOR, v_ptrv(s), v_ptrv(o));
}
// 谓词公共体：遍历 a 的元素查 b——want_in=true 要求全部在（子集/超集）、false
// 要求全部不在（不相交）；首个违例即假（调用方负责 coerce_setarg 实参挂根）
static bool set_all_in(VM& vm, Set* a, Set* b, bool want_in) {
  RootScope scope(vm);
  RootScope::Slot pk = scope.slot(VAL_NONE);
  Value vo;
  for (uint32_t i = 0; i < a->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
    if (!a->items->entries) break;
    Value k = a->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    scope.set(pk, k);
    if (dict_get(vm, b->items, k, &vo) != want_in) return false;
  }
  return true;
}
static Value m_set_issubset(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "issubset");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "issubset");
  RootScope scope(vm);
  Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, MARG(1))));
  return set_all_in(vm, s, o, true) ? VAL_TRUE : VAL_FALSE;
}
static Value m_set_issuperset(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "issuperset");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "issuperset");
  RootScope scope(vm);
  Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, MARG(1))));
  return set_all_in(vm, o, s, true) ? VAL_TRUE : VAL_FALSE;
}
static Value m_set_isdisjoint(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "isdisjoint");
  (void)nargs;
  Set* s = as_set(vm, MSELF, "isdisjoint");
  RootScope scope(vm);
  Set* o = (Set*)v_ptr(scope.keep(coerce_setarg(vm, MARG(1))));
  return set_all_in(vm, s, o, false) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- file ----------------
static File* as_file(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_FILE))
    pyl_error(vm, EXC_TYPE, "expected file object, got '%s'", pyl_type_name(vm, v));
  return (File*)v_ptr(v);
}
static void file_check_open(VM& vm, File* f) {
  if (f->closed || !file_stream(vm, f)) pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
}
static Value m_file_read(VM& vm, uint32_t args_base, int nargs, Dict*) {
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  int64_t n = -1;
  if (MNARG(1) && MARG(1) != VAL_NONE &&
      (!v_as_int64(vm, MARG(1), &n) || n < 0))
    pyl_error(vm, EXC_TYPE, "read size must be non-negative int");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  char buf[8192];
  FILE* fp = file_stream(vm, f);
  if (f->rbuf_on && f->rbuf_pos < f->rbuf_len) {  // B4：软件缓冲未排空——先取（readlines 激活过的文件）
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
  if (f->binary) {  // 'b' 模式 → bytes（v0.10；文本模式 CRT 已转译 CRLF）
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return v_ptrv(b);
  }
  if (f->enc) {  // v0.11 非 UTF-8 文本：读字节 → 解码（全量 read 支持 utf-16/32 含 BOM）
    Str* s = pyl_codec_decode(vm, (const uint8_t*)sb.p, sb.len, f->enc, f->errs);
    sb.free_buf(vm);
    return v_ptrv(s);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_file_readline(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  Value line = file_readline_value(vm, f);  // binary → bytes / EOF → UNDEF
  if (line == VAL_UNDEF) {
    if (f->binary) return v_ptrv(pyl_new_bytes(vm, "", 0));
    return v_ptrv(pyl_str_new(vm, "", 0, false));
  }
  return line;
}
static Value m_file_readlines(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  List* out = pyl_new_list(vm);
  Value line;
  while ((line = file_readline_value(vm, f)) != VAL_UNDEF)
    list_push(vm, out, line);
  return v_ptrv(out);
}
static Value m_file_write(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "write");
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  if (!f->writable) pyl_error(vm, EXC_IO, "file not writable");
  Value dv = MARG(1);
  FILE* fp = file_stream(vm, f);
  if (v_is_byteslike(dv)) {  // bytes 族（v0.10；'b' 模式典型）
    size_t w = fwrite(v_bl_data(dv), 1, v_bl_len(dv), fp);
    return pyl_int(vm, (int64_t)w);
  }
  {  // memoryview 轮：视图同收（C 连续限定；released ValueError——CPython write 收 buffer 同）
    const uint8_t* p = nullptr;  // R12
    uint32_t n;
    if (pyl_buffer_view(vm, dv, &p, &n)) {
      size_t w = fwrite(p, 1, n, fp);
      return pyl_int(vm, (int64_t)w);
    }
  }
  Str* s = pyl_strvalue(vm, dv);
  // pyl_strvalue 跑了用户 __str__：其间文件可能被 close()——上面的 fp 已被 fclose 释放，继续写就是
  // UAF（实测：本该写给 f 的内容写进了回调里新打开的 g）。每次落笔前复查并重取流
  //（2026-11-25，审核报告"致命 27"；CPython 同样抛 ValueError）
  file_check_open(vm, f);
  fp = file_stream(vm, f);
  if (f->enc) {  // v0.11 非 UTF-8 文本写：编码后落盘（utf-16/32 每次 write 均带 BOM——
    // 构造窗（2026-11-23）：__str__ 产物 s 无根跨 encode 分配窗——钉住
    Bytes* b = pyl_codec_encode(vm, s, f->enc, f->errs);  // 建议整文件单次 write，文档化差异）
    size_t w2 = fwrite(b->data, 1, b->len, fp);
    return pyl_int(vm, (int64_t)w2);
  }
  size_t w = fwrite(s->data, 1, s->len, fp);
  return pyl_int(vm, (int64_t)w);
}
static Value m_file_writelines(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "writelines");
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  if (!f->writable) pyl_error(vm, EXC_IO, "file not writable");
  IterGuard ig(vm, MARG(1));  // L3：fresh T_ITER/元素跨 pyl_strvalue（__str__ 重入）双根
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&out)) break;
    if (v_is_byteslike(out)) {
      file_check_open(vm, f);
      fwrite(v_bl_data(out), 1, v_bl_len(out), file_stream(vm, f));
      continue;
    }
    Str* s = pyl_strvalue(vm, out);
    file_check_open(vm, f);  // 同 m_file_write：__str__ 里可能关了文件（此前拿到空流照样传给 fwrite）
    FILE* fp = file_stream(vm, f);
    if (f->enc) {
      Bytes* b = pyl_codec_encode(vm, s, f->enc, f->errs);
      fwrite(b->data, 1, b->len, fp);
    } else {
      fwrite(s->data, 1, s->len, fp);
    }
  }
  return VAL_NONE;
}
static Value m_file_close(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  if (f->std) return VAL_NONE;  // v0.12：sys.stdout/stderr 恒开（进程生命期）
  if (!f->closed && f->fp) {
    fclose(f->fp);
    f->fp = nullptr;
    f->closed = 1;
  }
  return VAL_NONE;
}
static Value m_file_flush(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  fflush(file_stream(vm, f));
  return VAL_NONE;
}
// P1（2026-11-28 全量审查）：Windows LLP64 的 long 是 32 位——fseek(fp,(long)off)/ftell 对
// >2GB 偏移静默回绕（seek 定到错误位置后写入=数据破坏；tell 同型）。_WIN32 用
// _fseeki64/_ftelli64（CPython 同款）；POSIX 侧 off_t 64 位走 fseeko/ftello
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
static Value m_file_seek(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
    // B4：软件缓冲协同——SEEK_CUR 须从逻辑位置起算（底层流位置在块读之后，未消费量先行扣减）；
    // SEEK_SET/END 是绝对寻位，直接丢弃缓冲
    if (whence == 1 && f->rbuf_len > f->rbuf_pos) off -= (int64_t)(f->rbuf_len - f->rbuf_pos);
    f->rbuf_len = f->rbuf_pos = 0;
  }
  if (file_seek64(fp, off, (int)whence) != 0)
    pyl_os_error(vm, errno);  // OSError errno 接线（2026-11-28）： EINVAL 族照带
  return pyl_int(vm, file_tell64(fp));
}
static Value m_file_tell(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  // B4：软件缓冲里的未消费量不属于逻辑位置（二进制：字节精确）——扣减
  int64_t pending = (f->rbuf_on && f->rbuf_len > f->rbuf_pos)
                        ? (int64_t)(f->rbuf_len - f->rbuf_pos) : 0;
  return pyl_int(vm, file_tell64(file_stream(vm, f)) - pending);
}
static Value m_file_enter(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return MSELF;
}
static Value m_file_exit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return m_file_close(vm, args_base, nargs, nullptr);
}

// ---------------- v0.12：IOBase 方法补全 ----------------
static Value m_file_fileno(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  FILE* s = file_stream(vm, f);
  if (!s) pyl_error(vm, EXC_IO, "fileno: no underlying stream");
  return pyl_int(vm, (int64_t)_fileno(s));
}
static Value m_file_readable(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  bool r = f->std == 3 || (f->mode_s && f->mode_s->len > 0 && f->mode_s->data[0] == 'r') ||
           (f->mode_s && memchr(f->mode_s->data, '+', f->mode_s->len));
  return r ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_writable(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return f->writable ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_seekable(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  return (f->fp != nullptr) ? VAL_TRUE : VAL_FALSE;  // std 流（fp 恒空）不可 seek
}
static Value m_file_isatty(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  FILE* s = file_stream(vm, f);
  return (s && _isatty(_fileno(s))) ? VAL_TRUE : VAL_FALSE;
}
static Value m_file_truncate(VM& vm, uint32_t args_base, int nargs, Dict*) {
  File* f = as_file(vm, MSELF);
  file_check_open(vm, f);
  if (!f->writable) pyl_error(vm, EXC_IO, "truncate: file not writable");
  FILE* s = file_stream(vm, f);
  if (!s) pyl_error(vm, EXC_IO, "truncate: no underlying stream");
  fflush(s);
  int64_t sz = file_tell64(s);  // 缺省=当前位置（64 位：见 file_seek64 注）
  // 方法的 nargs 含 self：原先写 nargs >= 1，无参调用也成立——把残留的寄存器当成 size
  //（2026-11-26，审核报告高危 27）
  if (MNARG(1) && !v_is_none(MARG(1)))
    if (!v_as_int64(vm, MARG(1), &sz))
      pyl_error(vm, EXC_TYPE, "truncate size must be int");
  if (sz < 0) pyl_error(vm, EXC_VALUE, "negative truncate size");
#ifdef _WIN32
  if (_chsize_s(_fileno(s), sz) != 0)
#else
  if (ftruncate(fileno(s), (off_t)sz) != 0)
#endif
    pyl_os_error(vm, errno);  // OSError errno 接线（2026-11-28）
  return pyl_int(vm, sz);
}

// ---------------- bytes / bytearray（v0.10；v0.11 encode/decode 多编码化）----------------
// encode/decode 公共取参：encoding/errors 位置 + kw 双通道（v0.11 多编码；
// 修掉旧版 check_utf8_kw 只认 kw、位置参数被静默忽略的坑）
void codec_args(VM& vm, uint32_t args_base, int nargs, Dict* kw,
                Str* self_name, Str** enc, Str** errs) {
  *enc = pyl_str_c(vm, "utf-8");
  *errs = pyl_str_c(vm, "strict");
  Value v;
  if (MNARG(1)) {
    if (!v_is_ptr(v = MARG(1)) || v_ptr(v)->tt != T_STR)
      pyl_error(vm, EXC_TYPE, "%s() encoding must be str", self_name->data);
    *enc = (Str*)v_ptr(v);
  }
  if (MNARG(2)) {
    if (!v_is_ptr(v = MARG(2)) || v_ptr(v)->tt != T_STR)
      pyl_error(vm, EXC_TYPE, "%s() errors must be str", self_name->data);
    *errs = (Str*)v_ptr(v);
  }
  if (kw) {
    if (dict_get_str(vm, kw, pyl_str_c(vm, "encoding"), &v) && !v_is_none(v))
      *enc = as_str(vm, v, self_name->data);
    if (dict_get_str(vm, kw, pyl_str_c(vm, "errors"), &v) && !v_is_none(v))
      *errs = as_str(vm, v, self_name->data);
  }
}
static Value m_str_encode(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Str *enc, *errs;
  codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "encode"), &enc, &errs);
  return v_ptrv(pyl_codec_encode(vm, as_str(vm, MSELF, "encode"), enc, errs));
}
static Value m_bl_decode(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Str *enc, *errs;
  codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "decode"), &enc, &errs);
  Value self = MSELF;  // bytes|bytearray（方法表分发已保证）
  return v_ptrv(pyl_codec_decode(vm, v_bl_data(self), v_bl_len(self), enc, errs));
}
static Value m_bl_hex(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Value self = MSELF;
  const char* H = PYL_HEX_LC;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  for (uint32_t i = 0; i < v_bl_len(self); i++) {
    uint8_t d = v_bl_data(self)[i];
    sb.putc1(vm, H[d >> 4]);
    sb.putc1(vm, H[d & 15]);
  }
  return v_ptrv(sb.finish(vm, false));
}
// ---- bytes/bytearray find 族（v0.13 台账轮补齐）：全字节单位，CPython 同义 ----
// 取针：bytes-like → 指针；int（0..255）→ 单字节（CPython b'abc'.find(98) 形态）；
// memoryview 轮：视图同收（C 连续限定；released ValueError）
static void bl_needle(VM& vm, Value v, const char* who,
                      const uint8_t** nd, uint32_t* nlen, uint8_t* one) {
  if (v_is_byteslike(v)) { *nd = v_bl_data(v); *nlen = v_bl_len(v); return; }
  {
    const uint8_t* p = nullptr;  // R12
    if (pyl_buffer_view(vm, v, &p, nlen)) { *nd = p; return; }
  }
  int64_t b;
  if (v_as_int64(vm, v, &b) && b >= 0 && b <= 255) {
    *one = (uint8_t)b; *nd = one; *nlen = 1; return;
  }
  pyl_error(vm, EXC_TYPE, "%s: expected bytes-like or int in range(256)", who);
}
// 2026-11-28 批次5A-A8：朴素逐位 memcmp → strfind::fastsearch（CPython bytes 与 str 共用
// stringlib 的同一份 fastsearch；str 侧已于 eb112df 接入）。fastsearch 返回相对窗口起点的
// 偏移——须加回 st 得绝对下标（find(b'b', 1) 对 b'ab' 得 1 而非 0）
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
static Value m_bl_find(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "find");
  Value self = MSELF;
  uint8_t one; const uint8_t* nd; uint32_t nlen;
  bl_needle(vm, MARG(1), "find", &nd, &nlen, &one);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "find", &st, &en);
  return pyl_int(vm, bl_find_impl(self, nd, nlen, st, en, false));
}
static Value m_bl_rfind(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "rfind");
  Value self = MSELF;
  uint8_t one; const uint8_t* nd; uint32_t nlen;
  bl_needle(vm, MARG(1), "rfind", &nd, &nlen, &one);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "rfind", &st, &en);
  return pyl_int(vm, bl_find_impl(self, nd, nlen, st, en, true));
}
static Value m_bl_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Value r = m_bl_find(vm, args_base, nargs, nullptr);
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_bl_rindex(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Value r = m_bl_rfind(vm, args_base, nargs, nullptr);
  if (v_int(r) < 0) pyl_error(vm, EXC_VALUE, "substring not found");
  return r;
}
static Value m_bl_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "count");
  Value self = MSELF;
  uint8_t one; const uint8_t* nd; uint32_t nlen;
  bl_needle(vm, MARG(1), "count", &nd, &nlen, &one);
  int64_t st, en;
  find_window_args(vm, args_base, nargs, (int64_t)v_bl_len(self), "count", &st, &en);
  if (en < st) return pyl_int(vm, 0);
  if (nlen == 0) return pyl_int(vm, en - st + 1);  // CPython：空针=窗内字节数+1
  // 非重叠计数（2026-11-28 批次5A-A8：strfind FAST_COUNT；n<m 时返回 -1 归零）
  int64_t r = strfind::fastsearch((const char*)v_bl_data(self) + st, en - st, (const char*)nd,
                                  (int64_t)nlen, INT64_MAX, strfind::FAST_COUNT);
  return pyl_int(vm, r < 0 ? 0 : r);
}
// ---- bytes/bytearray 批量方法族（A1，互操作规范审计轮 2026-11-28）----
// 决策表"高频小函数→C++"：bytes 此前缺 join/replace/upper/lower/startswith/
// endswith/split，脚本层 8 处逐字节/切片比较 workaround。语义对齐 CPython：
//   upper/lower 仅映射 ASCII 字母（bytes 语义，非 ASCII 字节原样）；
//   join 元素收 bytes 族、返回分隔符同型（bytes 分隔符 → bytes，bytearray → bytearray）；
//   replace 空旧串沿用本引擎 str.replace 既有口径（原样返回拷贝）；
//   startswith/endswith 收 bytes 族或其元组（byte 单位窗；不收 int/memoryview）；
//   split 空白/定界两型 + maxsplit，段型跟随 self。
// 返回型跟随 self（CPython 同型：bytearray 方法产 bytearray）。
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
static Value m_bl_upper(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  Value self = MSELF;
  ByteArray* b = pyl_new_bytearray(vm, v_bl_data(self), v_bl_len(self));
  for (uint32_t i = 0; i < b->size; i++)
    if (b->data[i] >= 'a' && b->data[i] <= 'z') b->data[i] = (uint8_t)(b->data[i] - 32);
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
static Value m_bl_lower(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  Value self = MSELF;
  ByteArray* b = pyl_new_bytearray(vm, v_bl_data(self), v_bl_len(self));
  for (uint32_t i = 0; i < b->size; i++)
    if (b->data[i] >= 'A' && b->data[i] <= 'Z') b->data[i] = (uint8_t)(b->data[i] + 32);
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
static Value m_bl_replace(VM& vm, uint32_t args_base, int nargs, Dict*) {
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
    // 空旧串（CPython 语义）：每字节前插入 to、末尾再补一次；count 限插入次数
    //（''→'x'；'ab'→'-a-b-'；count=1 → '-ab'）——不沿用本引擎 str.replace 的
    //"原样返回"旧口径（str 侧待专项对齐，见审计轮记档）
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
  // 非空旧串（2026-11-28 批次5A-A8）：fastsearch 定位下一处命中，命中之间的未改写段整段 memcpy
  // ——原逐字节 memcmp 试配 + bytearray_push 逐字节拷贝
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
static Value m_bl_join(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "join");
  (void)nargs;
  Value self = MSELF;
  // 两遍法（2026-11-28 用户裁定，str/u32str join 同形）：分隔符快照显式入根（旧版
  // 裸局部跨迭代——self 为 bytearray 时迭代回调本就不得污染快照，顺带补上保活）；
  // 第一遍校验+测总量入 Rooted 表；第二遍单次 reserve 后纯 memcpy
  Rooted<Bytes*> sep(vm, pyl_new_bytes(vm, v_bl_data(self), v_bl_len(self)));
  IterGuard ig(vm, MARG(1));  // 迭代器+元素双根（生成器源跨 resume）
  Rooted<List*> parts(vm, pyl_new_list(vm));
  uint64_t total = 0;
  bool first = true;
  uint32_t idx = 0;
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
    if (!ig.next(&out)) break;
    if (!v_is_byteslike(out))
      pyl_error(vm, EXC_TYPE, "sequence item %u: expected a bytes-like object, %s found",
                idx, pyl_type_name(vm, out));
    if (!first && sep->len) total += sep->len;
    first = false;
    total += v_bl_len(out);
    list_push(vm, parts, out);  // bytes-like 元素入根表（旧版靠 ig 持当前元素）
    idx++;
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
  if (v_ptr(self)->tt == T_BYTEARRAY) return v_ptrv(b);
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
static Value m_bl_startswith(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return bl_startswith_impl(vm, args_base, nargs, true);
}
static Value m_bl_endswith(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return bl_startswith_impl(vm, args_base, nargs, false);
}
static Value m_bl_split(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Value self = MSELF;
  List* out = pyl_new_list(vm);
  const uint8_t* sd = v_bl_data(self);  // self 栈根 + 非搬移：跨分配稳定（同 str.split）
  uint32_t sl = v_bl_len(self);
  int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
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
      if (maxsplit >= 0 && cuts >= maxsplit) {  // 上限：余段整体入列（去尾空白）
        uint32_t end = sl;
        while (end > st && isws(sd[end - 1])) end--;
        if (end > st) list_push(vm, out, bl_ret(vm, self, sd + st, end - st));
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
    // 2026-11-28 批次5A-A8：逐位 memcmp 试配 → strfind FAST_SEARCH 定位下一处分隔符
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
// bytes.fromhex('6162') → b'ab'（注册进 bytes 类型 dict——类方法形态）
static Value m_bytes_fromhex(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "fromhex() takes exactly one argument");
  Str* s = as_str(vm, ARG(0), "fromhex");
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  auto hexv = [](char c) -> int { return pyl_hexval(c); };
  uint32_t i = 0;
  int hi = -1;  // 半字节累积（空格分隔字节：CPython 允许 ASCII 空白作字节界）
  while (i < s->len) {
    char c = s->data[i++];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (hi >= 0) pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", i - 1);
      continue;
    }
    int v = hexv(c);
    if (v < 0)
      pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", i - 1);
    if (hi < 0) hi = v;
    else {
      bytearray_push(vm, b, (uint8_t)((hi << 4) | v));
      hi = -1;
    }
  }
  if (hi >= 0)
    pyl_error(vm, EXC_VALUE, "non-hexadecimal number found in fromhex() arg at position %u", s->len - 1);
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}
static Value m_ba_append(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "append");
  (void)nargs;  // 绑定方法：self=ARG(0)、值=ARG(1)（按索引取参，同 zfill 约定）
  ByteArray* b = (ByteArray*)v_ptr(MSELF);
  int64_t v;
  if (!v_as_int64(vm, ARG(1), &v) || v < 0 || v > 255)
    pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
  bytearray_push(vm, b, (uint8_t)v);
  return VAL_NONE;
}
static Value m_ba_extend(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "extend");
  (void)nargs;
  ByteArray* b = (ByteArray*)v_ptr(MSELF);
  Value src = ARG(1);
  if (v_is_byteslike(src)) {  // 快路径：整段拷贝
    uint32_t n = v_bl_len(src);
    if (b->exports && n)  // 本轮：导出期禁变长（空段 extend 不变长，放行——CPython 同）
      bytearray_check_resize(vm, b);
    // 需求量按 64 位算（2026-11-26，审核报告高危 28）：b->size + n 两个操作数都是 uint32_t，
    // 合计 ≥ 4GB 时回绕成小值 → 不扩容就 memcpy 越界。bytearray_reserve 的上限随之生效
    uint64_t need = (uint64_t)b->size + n;
    if (need > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    bytearray_reserve(vm, b, (uint32_t)need);
    if (n) memcpy(b->data + b->size, v_bl_data(src), n);
    b->size += n;
    return VAL_NONE;
  }
  PinGuard pin(vm, MSELF);  // 迭代源可为生成器：跨 resume 挂根（接收者防御钉）
  IterGuard ig(vm, src);  // it 挂根（同 m_list_extend——2026-11-24 csv 轮审计收编）
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&out)) break;
    int64_t v;
    if (!v_as_int64(vm, out, &v) || v < 0 || v > 255)
      pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
    bytearray_push(vm, b, (uint8_t)v);
    pin.rebind(MSELF);
  }
  return VAL_NONE;
}

// ============================================================
// 内建继承（typing 轮阶段 4）：dict / list / tuple / set 的子类
// ============================================================
// 子类实例携带一个该种内建值作载荷（Instance.payload）。内建类型的类字典里挂两种原生件，子类经 MRO
// 继承（脚本类里的覆盖排在 MRO 前面，自动优先；各咽喉点本来就走 type_find_attr）：
//   · 槽位转发器（__len__ / __getitem__ / __iter__ / __or__ …）：把同一操作施加到载荷
//   · 方法蹦床（append / get / …，即方法表里已有的方法）：校验 self 后把实参槽换成载荷、转调真身
//     （内建方法体一行不改）
// 描述符经 Native.user 带入；被调槽（调用约定）：stack[args_base - 1] 是本 Native
enum : uint8_t {
  FW_LEN, FW_CONTAINS, FW_ITER, FW_GETITEM, FW_SETITEM, FW_DELITEM,
  FW_REPR, FW_REPR_NAMED,  // 后者：set 子类的 repr 带类名，S({1, 2})
  FW_EQ, FW_LT, FW_LE, FW_GT, FW_GE, FW_HASH,
  FW_ARITH, FW_RARITH,     // 二元运算（aop = Op）：self 在左 / self 在右
  FW_NEW_EMPTY, FW_NEW_TUPLE,  // __new__(cls) / __new__(cls[, iterable])
  FW_INIT_FILL            // __init__(self, *args, **kw)：由构造实参填充载荷
};
// 槽位描述符（编译期常量表的一项；Native.user 指向它）
struct SlotDesc { uint8_t fw; uint8_t kind; uint8_t aop; const char* name; };

static const char* payload_owner(VM& vm, uint8_t kind) {
  Type* t = vm.prim_types[kind];
  return t && t->name ? t->name->data : "?";
}

// 内建方法可见的 self：该内建类型的裸值，或其子类实例（换成载荷）。类型不符 → CPython 同型
// "descriptor 'append' for 'list' objects doesn't apply to a 'D' object"
static Value payload_self(VM& vm, Value self, uint8_t kind, const char* mname) {
  if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(self);
    if (in->type->payload_kind == kind && in->payload != VAL_UNDEF) return in->payload;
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
    if (in->type->payload_kind == kind && in->payload != VAL_UNDEF) return in->payload;
  }
  return v;
}

// __new__(cls[, iterable])：cls 是内建类型自身 → 裸的空容器（dict.__new__(dict) 得 {}）；是其子类 →
// 带载荷的实例。cls 取实参里最后一个类对象（super().__new__(cls) 的绑定 self 也是类，后者才是目标）
static Value payload_new(VM& vm, const SlotDesc* sd, uint32_t args_base, int nargs) {
  // cls 按位置取（M-3：原先扫全实参取"最后一个类对象"——dict.__new__(SD, dict) 取到
  // 第二个 dict 返回裸 {} 而非 SD 实例）。ARG(0) 是实例（绑定 self）时取 ARG(1)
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
  if (sd->fw == FW_NEW_TUPLE) {
    if (nargs > 2) pyl_error(vm, EXC_TYPE, "tuple expected at most 1 argument, got %d", nargs - 1);
    Rooted<List*> items(vm, pyl_new_list(vm));
    if (nargs == 2) {
      IterGuard ig(vm, ARG(1));
      Value v;
      while (true) {
        KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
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
  in->attrs_version = 0;  // gc_alloc 不清零：字段逐一初始化
  in->attrs = nullptr;
  in->payload = payload;
  return v_ptrv(in);
}

// __init__(self, *args, **kw)：有实参时按内建构造器的规则建一个临时容器（报错文案同 dict(...)），
// 并入载荷（CPython dict_update_common 同型：填充已有对象，不换）
static Value payload_init_fill(VM& vm, const SlotDesc* sd, uint32_t args_base, int nargs, Dict* kw) {
  Value p = payload_self(vm, ARG(0), sd->kind, "__init__");
  if (nargs == 1 && !kw) return VAL_NONE;
  PinGuard pp(vm, p);
  PinGuard pt(vm, VAL_NONE);
  Value tmp = pyl_call_kw(vm, v_ptrv(vm.prim_types[sd->kind]), vm.co->stack + args_base + 1,
                          (uint32_t)(nargs - 1), kw);
  pt.rebind(tmp);
  if (sd->kind == PK_DICT) {
    Dict* d = (Dict*)v_ptr(p), * src = (Dict*)v_ptr(tmp);
    for (uint32_t i = 0; i < src->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
      if (src->entries[i].k == VAL_UNDEF) continue;
      Value k = src->entries[i].k, v = src->entries[i].v;
      PinGuard pk(vm, k);
      PinGuard pv(vm, v);
      dict_set(vm, d, k, v);
    }
  } else if (sd->kind == PK_LIST) {
    List* l = (List*)v_ptr(p), * src = (List*)v_ptr(tmp);
    for (uint32_t i = 0; i < src->size; i++) list_push(vm, l, src->items[i]);  // 不重入：无需逐个钉
  } else {
    Set* s = (Set*)v_ptr(p), * src = (Set*)v_ptr(tmp);
    for (uint32_t i = 0; i < src->items->esize; i++) {  // nokeep: 每轮只调 set_add，本轮不产出对象
      if (src->items->entries[i].k == VAL_UNDEF) continue;
      PinGuard pk(vm, src->items->entries[i].k);
      set_add(vm, s, src->items->entries[i].k);
    }
  }
  return VAL_NONE;
}

static Value slot_forward(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Value cv = vm.co->stack[args_base - 1];  // 被调槽（调用约定）
  if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE || ((Native*)v_ptr(cv))->fn != slot_forward)
    pyl_error(vm, EXC_RUNTIME, "internal: slot forwarder called without itself in the callee slot");
  Native* n = (Native*)v_ptr(cv);
  const SlotDesc* sd = (const SlotDesc*)n->user;
  const char* nm = n->name ? n->name->data : "?";
  if (sd->fw == FW_NEW_EMPTY || sd->fw == FW_NEW_TUPLE) return payload_new(vm, sd, args_base, nargs);
  auto need = [&](int k) {  // 除 self 外的实参个数
    if (nargs != k)
      pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object needs %d argument%s", nm,
                payload_owner(vm, sd->kind), k - 1, k == 2 ? "" : "s");
  };
  if (nargs < 1) {
    if (sd->fw == FW_GETITEM)  // CPython 3.15 的下标 wrapper 缺参按 "unbound method" 报，其余槽位按 descriptor
      pyl_error(vm, EXC_TYPE, "unbound method %s.%s() needs an argument", payload_owner(vm, sd->kind), nm);
    pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object needs an argument", nm,
              payload_owner(vm, sd->kind));
  }
  Value self = ARG(0);
  if (sd->fw == FW_INIT_FILL) return payload_init_fill(vm, sd, args_base, nargs, kw);
  Value p;
  // frozenset 本身的只读方法（__len__/__contains__/…）：self 即载荷（frozen set 不可变、且不可继承）
  if (v_is_ptr(self) && v_ptr(self)->tt == T_SET && ((Set*)v_ptr(self))->frozen) p = self;
  else p = payload_self(vm, self, sd->kind, nm);
  switch (sd->fw) {
    case FW_LEN: return pyl_len_val(vm, pyl_len(vm, p));
    case FW_CONTAINS: need(2); return pyl_contains(vm, ARG(1), p) ? VAL_TRUE : VAL_FALSE;
    case FW_ITER: return pyl_getiter(vm, p);
    case FW_GETITEM: need(2); return pyl_getitem(vm, p, ARG(1));
    case FW_SETITEM: need(3); pyl_setitem(vm, p, ARG(1), ARG(2)); return VAL_NONE;
    case FW_DELITEM: need(2); pyl_delitem(vm, p, ARG(1)); return VAL_NONE;
    case FW_REPR: return v_ptrv(pyl_repr(vm, p));
    case FW_REPR_NAMED: {
      Str* r = pyl_repr(vm, p);
      if (!v_is_ptr(self) || v_ptr(self)->tt != T_INSTANCE) return v_ptrv(r);
      Type* st = ((Instance*)v_ptr(self))->type;
      return v_ptrv(pyl_str_fmt(vm, "%s(%s)", st->name ? st->name->data : "?", r->data));  // M-3：name 判空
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
      PinGuard po(vm, o);
      bool sub = pyl_set_subset(vm, p, o), sup = pyl_set_subset(vm, o, p);
      bool r = sd->fw == FW_LT ? sub && !sup : sd->fw == FW_LE ? sub : sd->fw == FW_GT ? sup && !sub : sup;
      return r ? VAL_TRUE : VAL_FALSE;
    }
    case FW_HASH: return pyl_int(vm, (int64_t)pyl_hash(vm, p));  // 属性形态；hash() 本身见 pyl_hash
    case FW_ARITH: case FW_RARITH: {
      need(2);
      Value o = payload_peer(vm, ARG(1), sd->kind);
      return sd->fw == FW_ARITH ? pyl_arith(vm, (Op)sd->aop, p, o) : pyl_arith(vm, (Op)sd->aop, o, p);
    }
    default: return VAL_NONE;
  }
}

// 方法表方法的蹦床（类字典里的 append / get / …）：self 换成载荷后转调真身（按名从方法表取）。
// 实例离开实参槽后靠这枚钉跨真身内的重入（排序的 key、用户 __hash__ …）保活。
// Native.user 直接编码载荷种类（值 = 种类 + 1，零分配）
static Value method_trampoline(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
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
  if (!dict_get_str(vm, vm.method_tables[kind], n->name, &mv) || !v_is_ptr(mv) ||
      v_ptr(mv)->tt != T_NATIVE)
    pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object is not bound", nm, payload_owner(vm, kind));
  PinGuard pi(vm, self);
  vm.co->stack[args_base] = p;
  return ((Native*)v_ptr(mv))->fn(vm, args_base, nargs, kw);
}

// dict.fromkeys(iterable, value=None)：类方法（挂类字典的 classmethod 包装）
static Value m_dict_fromkeys(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 2)
    pyl_error(vm, EXC_TYPE, "fromkeys expected at least 1 argument, got %d", nargs - 1 < 0 ? 0 : nargs - 1);
  Value fill = nargs >= 3 ? ARG(2) : VAL_NONE;
  Rooted<Dict*> d(vm, pyl_new_dict(vm));
  PinGuard pf(vm, fill);
  IterGuard ig(vm, ARG(1));
  Value k;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
    if (!ig.next(&k)) break;
    PinGuard pk(vm, k);
    dict_set(vm, d, k, fill);
  }
  return v_ptrv(d);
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
      SLOT(PK_SET, FW_ARITH, OP_BXOR, "__xor__"), SLOT(PK_SET, FW_RARITH, OP_BXOR, "__rxor__")};
#undef SLOT
  for (const SlotDesc& sd : SLOTS)
    pyl_reg_native(vm, vm.prim_types[sd.kind]->dict, sd.name, slot_forward, (void*)&sd);
  // dict / list / set 不可哈希（CPython：类型上的 __hash__ 是 None）
  static const PrimKind NO_HASH[] = {PK_DICT, PK_LIST, PK_SET};
  for (PrimKind k : NO_HASH)
    dict_set_str(vm, vm.prim_types[k]->dict, pyl_str_c(vm, "__hash__"), VAL_NONE);
  // frozenset 的只读方法族 + __hash__（可哈希）——kind 复用 PK_SET（frozenset 与 set 同种类，
  // 但不可继承）；slot_forward 对 frozen self 直接以 self 为载荷（见上文）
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
    pyl_reg_native(vm, vm.frozenset_type->dict, sd.name, slot_forward, (void*)&sd);
  // 方法表里的每个方法一个蹦床
  static const PrimKind KINDS[] = {PK_DICT, PK_LIST, PK_TUPLE, PK_SET};
  for (PrimKind k : KINDS) {
    Dict* mt = vm.method_tables[k];
    for (uint32_t i = 0; i < mt->esize; i++) {
      if (mt->entries[i].k == VAL_UNDEF) continue;
      Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
      n->name = nullptr;
      n->name = (Str*)v_ptr(mt->entries[i].k);
      n->fn = method_trampoline;
      n->user = (void*)(uintptr_t)((uint8_t)k + 1);
      dict_set_str(vm, vm.prim_types[k]->dict, n->name, v_ptrv(n));
    }
  }
  {  // dict.fromkeys：类方法
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->name = pyl_str_c(vm, "fromkeys");
    n->fn = m_dict_fromkeys;
    n->user = nullptr;
    Wrapper* w = (Wrapper*)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
    w->kind = W_CLASSMETHOD;
    w->a = v_ptrv(n);
    w->b = VAL_NONE;
    dict_set_str(vm, vm.prim_types[PK_DICT]->dict, n->name, v_ptrv(w));
  }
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
  reg_method(vm, PK_STR, "istitle", m_str_istitle);  // v0.12 #5
  reg_method(vm, PK_STR, "format", m_str_format);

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

  // mappingproxy（类 __dict__ 只读视图，typing 轮 3d-2）：只有读方法——没有 update/pop/
  // setdefault/clear（CPython 同，调用得 AttributeError）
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

  reg_method(vm, PK_DICTVIEW, "isdisjoint", m_dv_isdisjoint);  // v0.12 偏差#1
  reg_method(vm, PK_DICTITEMS, "isdisjoint", m_dv_isdisjoint);  // dict_items 与 dict_keys 同有（dict_values 没有）
  reg_method(vm, PK_GENERATOR, "send", m_gen_send);
  reg_method(vm, PK_GENERATOR, "close", m_gen_close);
  reg_method(vm, PK_GENERATOR, "throw", m_gen_throw);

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
  // 内建继承（typing 轮阶段 4）：槽位转发器 + 方法蹦床挂进 dict / list / tuple / set 的类字典
  //（须在上面四种方法表登记完之后——蹦床按名从方法表取真身）
  rt_register_payload_types(vm);

  reg_method(vm, PK_STR, "encode", m_str_encode);        // v0.10：→ bytes
  reg_method(vm, PK_STR, "isidentifier", m_str_isidentifier);  // A2（2026-11-28）：镜像词法器规则
  reg_method(vm, PK_BYTES, "decode", m_bl_decode);
  reg_method(vm, PK_BYTES, "hex", m_bl_hex);
  reg_method(vm, PK_BYTES, "find", m_bl_find);         // v0.13 find 族补齐（字节单位）
  reg_method(vm, PK_BYTES, "rfind", m_bl_rfind);
  reg_method(vm, PK_BYTES, "index", m_bl_index);
  reg_method(vm, PK_BYTES, "rindex", m_bl_rindex);
  reg_method(vm, PK_BYTES, "count", m_bl_count);
  reg_method(vm, PK_BYTES, "upper", m_bl_upper);       // A1（2026-11-28）：批量方法族
  reg_method(vm, PK_BYTES, "lower", m_bl_lower);
  reg_method(vm, PK_BYTES, "startswith", m_bl_startswith);
  reg_method(vm, PK_BYTES, "endswith", m_bl_endswith);
  reg_method(vm, PK_BYTES, "replace", m_bl_replace);
  reg_method(vm, PK_BYTES, "split", m_bl_split);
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
  reg_method(vm, PK_BYTEARRAY, "join", m_bl_join);
  reg_method(vm, PK_BYTEARRAY, "append", m_ba_append);
  reg_method(vm, PK_BYTEARRAY, "extend", m_ba_extend);
  // bytes.fromhex：类方法形态（挂类型 dict，非实例方法表）
  pyl_reg_native(vm, vm.prim_types[PK_BYTES]->dict, "fromhex", m_bytes_fromhex);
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
  reg_method(vm, PK_FILE, "fileno", m_file_fileno);    // v0.12 IOBase 补全
  reg_method(vm, PK_FILE, "readable", m_file_readable);
  reg_method(vm, PK_FILE, "writable", m_file_writable);
  reg_method(vm, PK_FILE, "seekable", m_file_seekable);
  reg_method(vm, PK_FILE, "isatty", m_file_isatty);
  reg_method(vm, PK_FILE, "truncate", m_file_truncate);

  // u32str 方法表（2026-11-24 u32str 轮；方法体在 runtime/u32str_methods.cpp）
  rt_register_u32str_methods(vm);
}

}  // namespace pyl

