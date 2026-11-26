// csv_mod.cpp — _csv 模块（2026-11-24 csv 轮，CPython Modules/_csv.c 移植）。
// 双层构成（__base64/__decimal 同型分层）：本文件 = reader 九态解析机 + writer 两遍
// join + Dialect 校验/方言注册表；公共 API 形状（Dialect 脚本类/DictReader/
// DictWriter/Sniffer）在 stdlib/csv.pyl 前端。模块名 _csv（CPython 同名；import csv
// 走脚本前端 → import _csv 缓存命中）。
// 语义对齐 CPython 3.12：
//   - reader 九态机逐态移植（START_RECORD…AFTER_ESCAPED_CRNL），kCsvEol 为行界哨兵
//     （与真实码点同一 process 通道——ESCAPED/ESCAPE_IN 引号态的 EOL→'\n' 语义由
//     该态自处理）；字段上限按码点计（field_len 计字符/field_blen 计字节）；
//   - writer 两遍 join（measure/copy 同 _csv.c join_append_data 两相位——QUOTED
//     决策在扫描期翻转，首引号仅 copy 相位发出；StrBuf 自扩无需预尺寸）；
//   - 错误文案逐条对齐（field larger than field limit / new-line character seen
//     in unquoted field… / unexpected end of data / '%s' expected after '%s' /
//     iterator should return strings… / need to escape, but no escapechar set）。
// GC 纪律（R5b/R9/R10/R11/R12 + P3/P4）：局部裸指针声明即初始化；gc_alloc 后先清
// 全部引用字段再 Rooted；fresh 串跨 list_push/pyl_call 前 PinGuard；StrBuf 一律
// SbGuard；字段缓冲倍增只走 pyl_realloc_checked；csv_reader_next 由调用方
//（object.cpp pyl_iternext 分支）PinGuard 钉 reader 后进入——契约不自行摘根。

#include "../pyl.h"

#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>

namespace pyl {

namespace {

#define ARG(i) (vm.co->stack[args_base + (i)])

constexpr uint32_t kCsvNotSet = 0xFFFFFFFFu;  // 未设码点（CPython NOT_SET=(Py_UCS4)-1）
constexpr uint32_t kCsvEol = 0xFFFFFFFEu;     // 行界哨兵（CPython EOL=(Py_UCS4)-2）
constexpr int64_t kCsvLimitDefault = 128 * 1024;
// QUOTE_* 序数（quote_styles[] 同序）
constexpr int32_t kQMin = 0, kQAll = 1, kQNonNum = 2, kQNone = 3, kQStrings = 4, kQNotNull = 5;

enum CsvState : uint8_t {
  CSV_START_RECORD, CSV_START_FIELD, CSV_ESCAPED_CHAR, CSV_IN_FIELD,
  CSV_IN_QUOTED_FIELD, CSV_ESCAPE_IN_QUOTED_FIELD, CSV_QUOTE_IN_QUOTED_FIELD,
  CSV_EAT_CRNL, CSV_AFTER_ESCAPED_CRNL
};

// ---------------- 抛错（zlib zthrow 同型：类从 vm.modules["_csv"].globals 取） ----------------
[[noreturn]] static void csv_throw(VM& vm, const char* fmt, ...) {
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  Value cls = VAL_NONE;
  Value mv = VAL_NONE;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "_csv"), &mv) &&
      v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)
    dict_get_str(vm, ((Module*)v_ptr(mv))->globals, pyl_str_c(vm, "Error"), &cls);
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
    Value args[1] = {v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false))};
    Value inst = pyl_call(vm, cls, args, 1);  // 传不钉：实参在 pyl_call 入口压栈成根
    pyl_throw(vm, inst);
  }
  pyl_error(vm, EXC_VALUE, "_csv: %s", msg);
}

static inline uint32_t csv_utf8_enc(uint32_t cp, char out[4]) {  // notneedpin
  if (cp < 0x80) { out[0] = (char)cp; return 1; }
  if (cp < 0x800) {
    out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2;
  }
  if (cp < 0x10000) {
    out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F)); return 3;
  }
  out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
  return 4;
}

// PyNumber_Check 近似（QUOTE_NONNUMERIC 判定）：bool/int/BigInt/float/Decimal
static bool csv_is_numeric(Value v) {  // notneedpin
  if (v_is_bool(v) || v_is_int(v) || v_is_double(v) || v_is_bigint(v)) return true;
  return v_is_ptr(v) && v_ptr(v)->tt == T_DECIMAL;
}

static Dict* csv_globals(VM& vm) {  // notneedpin
  Value mv = VAL_NONE;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "_csv"), &mv) &&
      v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)
    return ((Module*)v_ptr(mv))->globals;
  return nullptr;
}

static Dict* csv_registry(VM& vm) {  // notneedpin
  Dict* g = csv_globals(vm);
  Value v = VAL_NONE;
  if (g && dict_get_str(vm, g, pyl_str_c(vm, "_dialects"), &v) &&
      v_is_ptr(v) && v_ptr(v)->tt == T_DICT)
    return (Dict*)v_ptr(v);
  return nullptr;
}

static int64_t csv_field_limit(VM& vm) {  // notneedpin
  Dict* g = csv_globals(vm);
  Value v = VAL_NONE;
  if (g && dict_get_str(vm, g, pyl_str_c(vm, "#field_limit"), &v)) {
    int64_t n = kCsvLimitDefault;
    if (v_as_int64(vm, v, &n)) return n;
  }
  return kCsvLimitDefault;
}

// 码点是否属 lineterminator（CPython PyUnicode_FindChar(lt, c) 同判）
static bool csv_cp_in_lt(CsvDialect* d, uint32_t c) {  // notneedpin
  const uint8_t* p = (const uint8_t*)d->lineterminator->data;
  uint32_t n = d->lineterminator->len;
  while (n) {
    uint32_t adv = 0;
    uint32_t lc = pyl_utf8_get(p, n, &adv);
    if (lc == c) return true;
    p += adv;
    n -= adv;
  }
  return false;
}

// ---------------- Dialect 构造（CPython dialect_new 同型） ----------------

// 单码点 str 取值（_set_char / _set_char_or_none 文案对齐；VAL_UNDEF=未给——
// allow_none 时等同 None，必填位由调用方先行替换默认值）
static uint32_t csv_set_char(VM& vm, Value v, const char* name, bool allow_none) {  // notneedpin
  if (v == VAL_UNDEF || v_is_none(v)) {
    if (allow_none) return kCsvNotSet;
    pyl_error(vm, EXC_TYPE, "\"%s\" must be string, not NoneType", name);
  }
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "\"%s\" must be string or None, not %s",
              name, pyl_type_name(vm, v));
  Str* s = (Str*)v_ptr(v);
  if (pyl_str_cplen(s) != 1)
    pyl_error(vm, EXC_TYPE, "\"%s\" must be a 1-character string", name);
  uint32_t adv = 0;
  return pyl_utf8_get((const uint8_t*)s->data, s->len, &adv);
}

static bool csv_set_bool(VM& vm, Value v, bool dflt) {
  if (v == VAL_UNDEF) return dflt;  // 未给走默认；显式 None → False（CPython IsTrue(None)）
  return pyl_truthy(vm, v);
}

// 未知 kw 检查（native 侧不代为校验——文案对齐 PyArg "unexpected keyword"）
static void csv_kw_check(VM& vm, Dict* kw, const char* fn) {  // notneedpin
  if (!kw) return;
  static const char* kAllow[] = {"dialect", "delimiter", "doublequote", "escapechar",
                                 "lineterminator", "quotechar", "quoting",
                                 "skipinitialspace", "strict", nullptr};
  for (uint32_t i = 0; i < kw->esize; i++) {
    Entry& e = kw->entries[i];
    if (e.k == VAL_UNDEF) continue;
    Str* k = (Str*)v_ptr(e.k);
    bool ok = false;
    for (int j = 0; kAllow[j]; j++)
      if (k->len == strlen(kAllow[j]) && memcmp(k->data, kAllow[j], k->len) == 0) {
        ok = true;
        break;
      }
    if (!ok)
      pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%.*s'",
                fn, (int)k->len, k->data);
  }
}

static bool csv_kw_has(const char* name, Dict* kw) {  // notneedpin
  if (!kw) return false;
  uint32_t n = (uint32_t)strlen(name);
  for (uint32_t i = 0; i < kw->esize; i++) {
    Entry& e = kw->entries[i];
    if (e.k == VAL_UNDEF) continue;
    Str* k = (Str*)v_ptr(e.k);
    if (k->len == n && memcmp(k->data, name, n) == 0) return true;
  }
  return false;
}

static bool csv_kw_get(VM& vm, Dict* kw, const char* name, Value* out) {  // notneedpin
  *out = VAL_UNDEF;
  if (!kw) return false;
  return dict_get_str(vm, kw, pyl_str_c(vm, name), out);
}

static bool csv_kw_any_of_eight(Dict* kw) {  // notneedpin
  static const char* kEight[] = {"delimiter", "doublequote", "escapechar", "lineterminator",
                                 "quotechar", "quoting", "skipinitialspace", "strict", nullptr};
  for (int i = 0; kEight[i]; i++)
    if (csv_kw_has(kEight[i], kw)) return true;
  return false;
}

// str 名 → 注册表实例；其余原样（VAL_UNDEF 直通）
static Value csv_base_resolve(VM& vm, Value base) {
  if (v_is_ptr(base) && v_ptr(base)->tt == T_STR) {
    Dict* reg = csv_registry(vm);
    Value dv = VAL_NONE;
    if (!reg || !dict_get_str(vm, reg, (Str*)v_ptr(base), &dv)) csv_throw(vm, "unknown dialect");
    return dv;
  }
  return base;
}

// core：base（VAL_UNDEF=纯默认）+ kw 八名覆盖 → 新建 CsvDialect。
// native 实例且零覆盖 → 原样返回（CPython 复用语义）
static Value csv_make_dialect(VM& vm, Value base, Dict* kw) {
  if (v_is_ptr(base) && v_ptr(base)->tt == T_CSVDIALECT && !csv_kw_any_of_eight(kw))
    return base;
  base = csv_base_resolve(vm, base);

  // 取值序：kw 覆盖 > base 属性（trygetattr）> 内置默认（CPython DIALECT_GETATTR 同序）
  Value v[8] = {VAL_UNDEF, VAL_UNDEF, VAL_UNDEF, VAL_UNDEF,
                VAL_UNDEF, VAL_UNDEF, VAL_UNDEF, VAL_UNDEF};
  RootScope scope(vm);  // 取值窗：各字段的 fresh 串进作用域，函数末统一回收（原 vp[8] 句柄数组退役）
  static const char* kNames[8] = {"delimiter", "doublequote", "escapechar", "lineterminator",
                                  "quotechar", "quoting", "skipinitialspace", "strict"};
  bool from_kw[8] = {false, false, false, false, false, false, false, false};
  auto keep = [&](int i) { if (v_is_ptr(v[i])) scope.keep(v[i]); };  // 立即量/None/未给不占槽
  for (int i = 0; i < 8; i++) {  // nokeep: 至多 8 轮（参数个数）；取到的值已由 scope.keep 显式挂根，本函数带本地 setjmp（禁 RAII）
    if (csv_kw_get(vm, kw, kNames[i], &v[i]) && v[i] != VAL_UNDEF) from_kw[i] = true;
    if (!from_kw[i] && base != VAL_UNDEF) {
      Value tmp = VAL_NONE;
      v[i] = VAL_UNDEF;
      // native Dialect base 走拦截函数直读（pyl_trygetattr 只认 INSTANCE/TYPE/
      // MODULE+方法表——native 数据属性梯不在其内，误信即全默认）
      if (v_is_ptr(base) && v_ptr(base)->tt == T_CSVDIALECT) {
        if (csv_dialect_getattr(vm, (CsvDialect*)v_ptr(base),
                                pyl_str_c(vm, kNames[i]), &tmp))
          v[i] = tmp;
      } else if (pyl_trygetattr(vm, base, pyl_str_c(vm, kNames[i]), &tmp)) {
        v[i] = tmp;
      }
    }
    // 取值即钉（2026-11-24 自审）：native base 的字符属性经 csv_dialect_getattr 现造
    // fresh 串——要跨后续轮次的校验（pyl_truthy 可重入——GC 点）保活。"数组承载的
    // fresh 值"是 R5/R9 的共同盲区（规则只认局部变量赋值与 pyl_new_tuple 实参数组）
    keep(i);
  }
  // 内置默认（显式 None 不替换——交由 csv_set_char 按各字段规则报错）
  if (v[0] == VAL_UNDEF) { v[0] = v_ptrv(pyl_str_c(vm, ",")); keep(0); }      // delimiter
  if (v[4] == VAL_UNDEF) { v[4] = v_ptrv(pyl_str_c(vm, "\"")); keep(4); }     // quotechar
  if (v[3] == VAL_UNDEF) { v[3] = v_ptrv(pyl_str_c(vm, "\r\n")); keep(3); }   // lineterminator

  // 校验与提取（全部在 alloc 前完成——构造窗内只余纯存储）
  uint32_t delim = csv_set_char(vm, v[0], "delimiter", false);
  bool dbl = csv_set_bool(vm, v[1], true);
  uint32_t esc = csv_set_char(vm, v[2], "escapechar", true);
  uint32_t quote = csv_set_char(vm, v[4], "quotechar", true);
  bool skip = csv_set_bool(vm, v[6], false);
  bool strict = csv_set_bool(vm, v[7], false);
  if (!(v_is_ptr(v[3]) && v_ptr(v[3])->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "lineterminator must be set");
  int64_t q = kQMin;
  if (v[5] != VAL_UNDEF) {
    if (!v_as_int64(vm, v[5], &q))
      pyl_error(vm, EXC_TYPE, "\"quoting\" must be an integer");
    if (q < kQMin || q > kQNotNull) pyl_error(vm, EXC_TYPE, "bad \"quoting\" value");
  }
  // quotechar=None 且 quoting 未显式给 → QUOTE_NONE（CPython py2.3 兼容特例）
  if (quote == kCsvNotSet && v[5] == VAL_UNDEF) q = kQNone;
  if (q != kQNone && quote == kCsvNotSet)
    pyl_error(vm, EXC_TYPE, "quotechar must be set if quoting enabled");
  if (delim == kCsvNotSet)
    pyl_error(vm, EXC_TYPE, "\"delimiter\" must be a 1-character string");

  CsvDialect* d = (CsvDialect*)gc_alloc(vm, T_CSVDIALECT, sizeof(CsvDialect));
  d->lineterminator = nullptr;  // 先清：R11 gc_alloc 不清零；遍历/释放钩子对空字段判空
  d->delimiter = delim;
  d->quotechar = quote;
  d->escapechar = esc;
  d->doublequote = dbl ? 1 : 0;
  d->skipinitialspace = skip ? 1 : 0;
  d->strict = strict ? 1 : 0;
  d->quoting = (int32_t)q;
  d->lineterminator = (Str*)v_ptr(v[3]);
  gc_barrier(vm, (GCObject*)d, v[3]);  // d 新建（屏为 no-op）——与字段写纪律同型保留
  return v_ptrv(d);  // 取值窗由作用域回收（d 由 rd 钉至返回）
}

// reader/writer/Dialect()/register_dialect 共用入口：[dialect] 位置参 + "dialect" kw +
// 缺省 "excel"（注册表名）→ csv_make_dialect
static Value csv_resolve_dialect(VM& vm, uint32_t args_base, int nargs, int dial_slot,
                                 Dict* kw, bool has_dial, bool dflt_excel) {
  csv_kw_check(vm, kw, "dialect");
  Value base = VAL_UNDEF;
  if (has_dial) {
    base = ARG(dial_slot);
  } else {
    Value v = VAL_UNDEF;
    if (csv_kw_get(vm, kw, "dialect", &v) && !v_is_none(v)) base = v;
  }
  if (base == VAL_UNDEF && dflt_excel) base = v_ptrv(pyl_str_c(vm, "excel"));
  return csv_make_dialect(vm, base, kw);
}

// ---------------- reader 状态机 ----------------

static void csv_parse_reset(VM& vm, CsvReader* r) {  // notneedpin
  // 字段表逐行重建：fresh list 即刻入 reader 字段位
  r->fields = v_ptrv(pyl_new_list(vm));
  // 🔴写屏（2026-11-24 自审补漏）：reader 迭代多轮后可已 OLD——逐行新建的幼年 fields
  // 仅经本字段可达，缺屏则行中 minor GC（输入源为 StringIO/生成器时 resume 内 gc_check）
  // 即扫走 → list_push 写尸。stress（安全点全量 GC）与短命 reader 用例均不显影——
  // 分代洞须 OLD 持有者 + 行中 GC 点才现形（与 csv_reader_fn 工厂三处写屏同型）
  gc_barrier(vm, (GCObject*)r, r->fields);
  r->field_len = 0;
  r->field_blen = 0;
  r->state = CSV_START_RECORD;
  r->numeric_field = 0;
}

static void csv_save_field(VM& vm, CsvReader* r) {  // notneedpin
  // 数值态先转换（field 缓冲在转换报错路径仍完整——报错文案可用）
  Value fv = VAL_NONE;
  if (r->numeric_field) {
    double d = 0;
    if (!str_to_double((const char*)r->field, r->field_blen, &d))
      pyl_error(vm, EXC_VALUE, "could not convert string to float: '%.*s'",
                (int)r->field_blen, (const char*)r->field);
    fv = v_dblv(d);
  } else {
    fv = v_ptrv(pyl_str_raw(vm, (const char*)r->field, r->field_blen));
  }
  r->field_len = 0;
  r->field_blen = 0;
  r->numeric_field = 0;
  list_push(vm, (List*)v_ptr(r->fields), fv);
}

// 入码点：src/adv = 原行字节切片（EOL 哨兵传 nullptr/0 → 按 c 编码写入）
static void csv_add_char(VM& vm, CsvReader* r, uint32_t c, const uint8_t* src,
                         uint32_t adv, int64_t limit) {
  if ((int64_t)r->field_len >= limit)
    csv_throw(vm, "field larger than field limit (%ld)", (long)limit);
  if ((uint64_t)r->field_blen + 4 > r->field_cap) {
    // 容量按 64 位算并设硬上限（2026-11-26，审核报告高危 33）：原先 field_cap * 2 是 uint32_t，
    // ≥ 2^31 时回绕成 0——分配器按新尺寸 0 释放旧块并返回空，抛 MemoryError 后 r->field 悬垂，
    // 回收钩子再次 free
    uint64_t nc = r->field_cap ? (uint64_t)r->field_cap * 2 : 4096;
    if (nc > 0x7FFFFFFFull) csv_throw(vm, "field too large");
    r->field = (uint8_t*)pyl_realloc_checked(vm, r->field, r->field_cap, (uint32_t)nc);
    r->field_cap = (uint32_t)nc;
  }
  if (src && adv) {
    memcpy(r->field + r->field_blen, src, adv);
    r->field_blen += adv;
  } else {
    char nb[4];
    uint32_t bn = csv_utf8_enc(c, nb);
    memcpy(r->field + r->field_blen, nb, bn);
    r->field_blen += bn;
  }
  r->field_len++;
}

// _csv.c parse_process_char 逐态移植（含 kCsvEol 哨兵——行界与转义态的 EOL→'\n'
// 语义在各态内自处理）
static void csv_process_char(VM& vm, CsvReader* r, CsvDialect* d, uint32_t c,
                             const uint8_t* src, uint32_t adv, int64_t limit) {
  switch (r->state) {
    case CSV_START_RECORD:
      if (c == kCsvEol) return;  // 空行 → 本"行"产出 []（外层 do-while 退出条件）
      if (c == '\n' || c == '\r') { r->state = CSV_EAT_CRNL; return; }
      r->state = CSV_START_FIELD;
      [[fallthrough]];
    case CSV_START_FIELD:
      if (c == '\n' || c == '\r' || c == kCsvEol) {
        csv_save_field(vm, r);  // 空字段收尾
        r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
      } else if (c == d->quotechar && d->quoting != kQNone) {
        r->state = CSV_IN_QUOTED_FIELD;
      } else if (c == d->escapechar) {
        if (d->quoting == kQNonNum) r->numeric_field = 1;
        r->state = CSV_ESCAPED_CHAR;
      } else if (c == ' ' && d->skipinitialspace) {
        // 忽略字段首空格
      } else if (c == d->delimiter) {
        csv_save_field(vm, r);
      } else {
        if (d->quoting == kQNonNum) r->numeric_field = 1;
        csv_add_char(vm, r, c, src, adv, limit);
        r->state = CSV_IN_FIELD;
      }
      return;
    case CSV_ESCAPED_CHAR:
      if (c == '\n' || c == '\r') {
        csv_add_char(vm, r, c, nullptr, 0, limit);
        r->state = CSV_AFTER_ESCAPED_CRNL;
        return;
      }
      if (c == kCsvEol) c = '\n';
      csv_add_char(vm, r, c, nullptr, 0, limit);
      r->state = CSV_IN_FIELD;
      return;
    case CSV_AFTER_ESCAPED_CRNL:
      if (c == kCsvEol) return;
      [[fallthrough]];
    case CSV_IN_FIELD:
      if (c == '\n' || c == '\r' || c == kCsvEol) {
        csv_save_field(vm, r);
        r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
      } else if (c == d->escapechar) {
        r->state = CSV_ESCAPED_CHAR;
      } else if (c == d->delimiter) {
        csv_save_field(vm, r);
        r->state = CSV_START_FIELD;
      } else {
        csv_add_char(vm, r, c, src, adv, limit);
      }
      return;
    case CSV_IN_QUOTED_FIELD:
      if (c == kCsvEol) return;  // 引号内换行：静默跨行
      if (c == d->escapechar) {
        r->state = CSV_ESCAPE_IN_QUOTED_FIELD;
      } else if (c == d->quotechar && d->quoting != kQNone) {
        r->state = d->doublequote ? CSV_QUOTE_IN_QUOTED_FIELD : CSV_IN_FIELD;
      } else {
        csv_add_char(vm, r, c, src, adv, limit);
      }
      return;
    case CSV_ESCAPE_IN_QUOTED_FIELD:
      if (c == kCsvEol) c = '\n';
      csv_add_char(vm, r, c, nullptr, 0, limit);
      r->state = CSV_IN_QUOTED_FIELD;
      return;
    case CSV_QUOTE_IN_QUOTED_FIELD:
      if (d->quoting != kQNone && c == d->quotechar) {
        csv_add_char(vm, r, c, nullptr, 0, limit);  // "" → "
        r->state = CSV_IN_QUOTED_FIELD;
      } else if (c == d->delimiter) {
        csv_save_field(vm, r);
        r->state = CSV_START_FIELD;
      } else if (c == '\n' || c == '\r' || c == kCsvEol) {
        csv_save_field(vm, r);
        r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
      } else if (!d->strict) {
        csv_add_char(vm, r, c, src, adv, limit);
        r->state = CSV_IN_FIELD;
      } else {
        char db[5], qb[5];
        uint32_t dn = csv_utf8_enc(d->delimiter, db);
        uint32_t qn = csv_utf8_enc(d->quotechar, qb);
        db[dn] = 0; qb[qn] = 0;
        csv_throw(vm, "'%s' expected after '%s'", db, qb);
      }
      return;
    case CSV_EAT_CRNL:
      if (c == '\n' || c == '\r') return;
      if (c == kCsvEol) {
        r->state = CSV_START_RECORD;
        return;
      }
      csv_throw(vm, "new-line character seen in unquoted field - "
                    "do you need to open the file with newline=''?");
  }
}

// ---------------- writer 两遍 join（_csv.c join_append_data 同型） ----------------

struct CsvJoin {
  StrBuf* sb = nullptr;  // 拼装目标（SbGuard 登记；measure 相位只计数不写）
  uint32_t len = 0;      // 字节计（两相位共用——copy 相位 len 增量与 measure 一致）
  int num_fields = 0;
};

static void csv_j_put(VM& vm, CsvJoin* j, bool copy, const char* p, uint32_t n) {  // notneedpin
  if (copy) j->sb->put(vm, p, n);
  j->len += n;
}

static void csv_j_putcp(VM& vm, CsvJoin* j, bool copy, uint32_t cp) {  // notneedpin
  char b[4];
  uint32_t n = csv_utf8_enc(cp, b);
  csv_j_put(vm, j, copy, b, n);
}

// 单字段单相位（_csv.c join_append_data 同型）：measure 相位定 quoted/长度，
// copy 相位发首引号与字节。field=nullptr 表 None 字段（零字节直通）
static void csv_join_field(VM& vm, CsvDialect* d, CsvJoin* j, Str* field,
                           bool* quoted, bool copy_phase) {
  if (j->num_fields > 0) csv_j_putcp(vm, j, copy_phase, d->delimiter);
  if (copy_phase && *quoted) csv_j_putcp(vm, j, copy_phase, d->quotechar);
  if (field) {
    const uint8_t* p = (const uint8_t*)field->data;
    uint32_t n = field->len;
    while (n) {  // nokeep: 环内不产 GC 对象，csv_throw 只在出错路径
      uint32_t adv = 0;
      uint32_t c = pyl_utf8_get(p, n, &adv);
      bool special = c == d->delimiter || c == d->escapechar || c == d->quotechar ||
                     c == '\n' || c == '\r' || csv_cp_in_lt(d, c);
      if (special) {
        bool want_escape = false;
        if (d->quoting == kQNone) {
          want_escape = true;
        } else {
          if (c == d->quotechar) {
            if (d->doublequote) csv_j_putcp(vm, j, copy_phase, d->quotechar);  // "" 双写
            else want_escape = true;
          } else if (c == d->escapechar) {
            want_escape = true;
          }
          if (!want_escape) *quoted = true;
        }
        if (want_escape) {
          if (d->escapechar == kCsvNotSet)
            csv_throw(vm, "need to escape, but no escapechar set");
          csv_j_putcp(vm, j, copy_phase, d->escapechar);
        }
      }
      csv_j_put(vm, j, copy_phase, (const char*)p, adv);
      p += adv;
      n -= adv;
    }
  }
  if (*quoted) {
    if (copy_phase) csv_j_putcp(vm, j, copy_phase, d->quotechar);
    else {
      char b[4];
      uint32_t qn = csv_utf8_enc(d->quotechar, b);
      j->len += 2 * qn;  // 首尾两引号（measure 只计数——首引号由 copy 相位按终态补发）
    }
  }
}

// 单字段封装（空字段+空格分隔符规则 + measure→copy 两相位 + num_fields 递增）。
// 逐字段两相位与 CPython join_append 逐字段 measure/copy 同构（quoted 翻转语义一致）
static void csv_join_append(VM& vm, CsvDialect* d, CsvJoin* j, Str* field, bool quoted) {
  uint32_t flen = field ? field->len : 0;
  if (!flen && d->delimiter == ' ' && d->skipinitialspace) {
    if (d->quoting == kQNone ||
        (field == nullptr && (d->quoting == kQStrings || d->quoting == kQNotNull)))
      csv_throw(vm, "empty field must be quoted if delimiter is a space "
                    "and skipinitialspace is true");
    quoted = true;
  }
  csv_join_field(vm, d, j, field, &quoted, false);
  csv_join_field(vm, d, j, field, &quoted, true);
  j->num_fields++;
}

// writerow 主体（wself=T_CSVWRITER；返回 write() 返回值）
static Value csv_writerow_val(VM& vm, Value wself, Value seq) {
  CsvWriter* w = (CsvWriter*)v_ptr(wself);
  CsvDialect* d = (CsvDialect*)v_ptr(w->dialect);

  // 可迭代性：TypeError → csv.Error（CPython GetIter 失败转 Error "iterable expected"）
  Value it = VAL_NONE;
  {
    jmp_buf jb;
    jmp_buf* volatile saved = vm.recover;
    Coroutine* volatile entry_co = vm.co;
    CallInfo* volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->stack_top;
    uint32_t volatile host_calls0 = vm.host_calls;
    uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
    if (setjmp(jb)) {
      pyl_land_recover(vm, &jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_d0);
      if (exc_is(vm, vm.err, EXC_TYPE)) {
        // 清挂起态再转换：csv_throw 经 pyl_call 跑脚本 __init__ 建类实例——
        // 旧 err_pending 若残留会泄漏进嵌套执行（旧错误顶替新异常上抛）
        vm.err = VAL_NONE;
        vm.err_pending = 0;
        csv_throw(vm, "iterable expected, not %s", pyl_type_name(vm, seq));
      }
      pyl_throw(vm, vm.err);
    }
    vm.recover = &jb;
    it = pyl_getiter(vm, seq);
    vm.recover = saved;
  }
  PinGuard ipin(vm, it);  // 迭代器建即钉（容器源=现造 T_ITER）——早于 StrBuf 登记与 IterGuard 构造

  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  CsvJoin j = {&sb, 0, 0};
  bool null_field = false;
  {
    IterGuard ig(vm, it);  // 迭代器+当前元素双根（元素槽兼承 strvalue 产物）
    Value fv = VAL_NONE;
    while (true) {
      // 保活表释放点（2026-11-25）：水位在本轮取值之前。上面的 setjmp 块已闭合（vm.recover
      // 已还原），这里的 RAII 与同作用域的 IterGuard 同域
      KeepRelease kr(vm);
      if (!ig.next(&fv)) break;
      bool quoted = false;
      null_field = v_is_none(fv);
      switch (d->quoting) {
        case kQNonNum: quoted = !csv_is_numeric(fv); break;
        case kQAll: quoted = true; break;
        case kQStrings: quoted = v_is_ptr(fv) && v_ptr(fv)->tt == T_STR; break;
        case kQNotNull: quoted = !v_is_none(fv); break;
        default: quoted = false; break;
      }
      Str* fs = nullptr;
      if (v_is_ptr(fv) && v_ptr(fv)->tt == T_STR) {
        fs = (Str*)v_ptr(fv);
      } else if (!null_field) {
        Value sv = v_ptrv(pyl_strvalue(vm, fv));
        ig.rebind(sv);  // __str__ 产物顶替元素入根（跨 join 扩容窗）
        fs = (Str*)v_ptr(sv);
      }
      csv_join_append(vm, d, &j, fs, quoted);
    }
  }
  // 单一空字段规则（num_fields>0 而 len==0："" 被首引号规则吞掉 → 降计重发）
  if (j.num_fields > 0 && j.len == 0) {
    if (d->quoting == kQNone ||
        (null_field && (d->quoting == kQStrings || d->quoting == kQNotNull)))
      csv_throw(vm, "single empty field record must be quoted");
    j.num_fields--;
    csv_join_append(vm, d, &j, nullptr, true);
  }
  // 行终结符（直接 copy 追加——字段两相位已在 join_append 内完成）
  csv_j_put(vm, &j, true, d->lineterminator->data, d->lineterminator->len);

  Str* line = sb.finish(vm, false);
  PinGuard lp(vm, v_ptrv(line));  // fresh 行串跨 pyl_call 窗
  Value wv = w->write;  // 只作为被调函数传出：pyl_call 入口先压栈成根，无需挂根（R17）
  Value args[1] = {v_ptrv(line)};
  return pyl_call(vm, wv, args, 1);
}

// ---------------- 模块函数 ----------------

static Value csv_reader_fn(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "reader() expects an iterable");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "reader() takes at most 2 arguments");
  Value dial = csv_resolve_dialect(vm, args_base, nargs, 1, kw, nargs > 1, true);
  // 🔴构造窗（stress 实证）：dial（自定义构造返回的 fresh Dialect——R5b 静态盲区：
  // 工具只认 pyl_new_* 字面形态）与 it（容器源时 getiter 现造的 fresh T_ITER，
  // 非 ARG(0) 同对象）均仅 C 局部，跨下方 gc_alloc/pyl_new_list 分配点必须钉住
  PinGuard dpin(vm, dial);
  Value it = pyl_getiter(vm, ARG(0));  // 非可迭代 → TypeError（CPython 同）
  CsvReader* r = (CsvReader*)gc_alloc(vm, T_CSVREADER, sizeof(CsvReader));
  r->input_iter = VAL_NONE;  // 先清：R11 半建窗
  r->dialect = VAL_NONE;
  r->fields = VAL_NONE;
  r->field = nullptr;
  r->field_cap = 0;
  r->field_len = 0;
  r->field_blen = 0;
  r->state = CSV_START_RECORD;
  r->numeric_field = 0;
  r->line_num = 0;
  r->input_iter = it;
  gc_barrier(vm, (GCObject*)r, it);
  r->dialect = dial;
  gc_barrier(vm, (GCObject*)r, dial);
  r->fields = v_ptrv(pyl_new_list(vm));
  gc_barrier(vm, (GCObject*)r, r->fields);
  return v_ptrv(r);
}

// n_callable 同型（write 方法可调用判定）
static bool csv_is_callable(VM& vm, Value v) {  // notneedpin
  if (!v_is_ptr(v)) return false;
  switch (v_ptr(v)->tt) {
    case T_NATIVE: case T_FUNCTION: case T_BOUND: case T_TYPE: case T_WRAPPER:
      if (v_ptr(v)->tt == T_WRAPPER && ((Wrapper*)v_ptr(v))->kind == W_PROPERTY)
        return false;
      return true;
    case T_INSTANCE: {
      Instance* in = (Instance*)v_ptr(v);
      return type_find_attr(vm, in->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF;
    }
    default: return false;
  }
}

static Value csv_writer_fn(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "writer() expects a file-like object");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "writer() takes at most 2 arguments");
  Value dial = csv_resolve_dialect(vm, args_base, nargs, 1, kw, nargs > 1, true);
  // 🔴构造窗（同 csv_reader_fn）：fresh dial/wv 跨下方 gc_alloc 分配点钉住
  PinGuard dpin(vm, dial);
  Value wv = VAL_NONE;
  if (!pyl_trygetattr(vm, ARG(0), pyl_str_c(vm, "write"), &wv) ||
      !csv_is_callable(vm, wv))
    pyl_error(vm, EXC_TYPE, "argument 1 must have a \"write\" method");
  CsvWriter* w = (CsvWriter*)gc_alloc(vm, T_CSVWRITER, sizeof(CsvWriter));
  w->write = VAL_NONE;  // 先清：R11 半建窗
  w->dialect = VAL_NONE;
  w->write = wv;
  gc_barrier(vm, (GCObject*)w, wv);
  w->dialect = dial;
  gc_barrier(vm, (GCObject*)w, dial);
  return v_ptrv(w);
}

static Value csv_register_dialect_fn(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1 || nargs > 2)
    pyl_error(vm, EXC_TYPE, "register_dialect() takes 1 or 2 arguments");
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "dialect name must be a string");
  Value base = VAL_UNDEF;
  if (nargs > 1) {
    base = ARG(1);
  } else {
    Value v = VAL_UNDEF;
    if (csv_kw_get(vm, kw, "dialect", &v) && !v_is_none(v)) base = v;
  }
  base = csv_base_resolve(vm, base);
  Value dv = csv_make_dialect(vm, base, kw);
  Dict* reg = csv_registry(vm);
  if (!reg) pyl_error(vm, EXC_RUNTIME, "_csv module not registered");
  PinGuard dpin(vm, dv);  // 自定义构造产物跨入表窗（csv_reader_fn/csv_writer_fn 同型）
  dict_set(vm, reg, ARG(0), dv);
  return VAL_NONE;
}

static Value csv_unregister_dialect_fn(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "unregister_dialect() takes 1 argument");
  Dict* reg = csv_registry(vm);
  if (!reg || !dict_del(vm, reg, ARG(0))) csv_throw(vm, "unknown dialect");
  return VAL_NONE;
}

static Value csv_get_dialect_fn(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "get_dialect() takes 1 argument");
  Dict* reg = csv_registry(vm);
  Value dv = VAL_NONE;
  if (!reg || !dict_get(vm, reg, ARG(0), &dv)) csv_throw(vm, "unknown dialect");
  return dv;
}

static Value csv_list_dialects_fn(VM& vm, uint32_t, int, Dict*) {  // notneedpin
  List* out = pyl_new_list(vm);
  Dict* reg = csv_registry(vm);
  if (reg) {
    for (uint32_t i = 0; i < reg->esize; i++) {
      Entry& e = reg->entries[i];
      if (e.k == VAL_UNDEF) continue;
      list_push(vm, out, e.k);
    }
  }
  return v_ptrv(out);
}

static Value csv_field_size_limit_fn(VM& vm, uint32_t args_base, int nargs, Dict* kw) {  // notneedpin
  if (kw && kw->elive) pyl_error(vm, EXC_TYPE, "field_size_limit() takes no keyword arguments");
  if (nargs > 1) pyl_error(vm, EXC_TYPE, "field_size_limit() takes at most 1 argument");
  int64_t old = csv_field_limit(vm);
  if (nargs == 1) {
    int64_t n = 0;
    if (!v_as_int64(vm, ARG(0), &n))
      pyl_error(vm, EXC_TYPE, "limit must be an integer");
    Dict* g = csv_globals(vm);
    if (!g) pyl_error(vm, EXC_RUNTIME, "_csv module not registered");
    dict_set_str(vm, g, pyl_str_c(vm, "#field_limit"), pyl_int(vm, n));
  }
  return pyl_int(vm, old);
}

// ---------------- 方法（PK_CSVWRITER） ----------------

static Value csv_w_writerow(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (kw && kw->elive) pyl_error(vm, EXC_TYPE, "writerow() takes no keyword arguments");
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "writerow() takes exactly one argument");
  return csv_writerow_val(vm, ARG(0), ARG(1));
}

static Value csv_w_writerows(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (kw && kw->elive) pyl_error(vm, EXC_TYPE, "writerows() takes no keyword arguments");
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "writerows() takes exactly one argument");
  IterGuard ig(vm, ARG(1));  // 外层行迭代（行元素槽跨 writerow 重入钉住）
  Value row = VAL_NONE;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&row)) break;
    csv_writerow_val(vm, ARG(0), row);
  }
  return VAL_NONE;
}

// ---------------- 注册 ----------------
static void csv_mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {  // notneedpin
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;  // 先清：gc_alloc 不清零，半建对象被回收扫到时不读垃圾字段
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set_str(vm, m->globals, n->name, v_ptrv(n));
}

static void csv_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {  // notneedpin
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set_str(vm, vm.method_tables[k], n->name, v_ptrv(n));
}

}  // namespace

// ================= 对外面（pyl.h 声明；object.cpp/vm.cpp 咽喉点委托） =================

// Dialect 构造（vm.cpp prim_type_call PK_CSVDIALECT 分发）
Value csv_dialect_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return csv_resolve_dialect(vm, args_base, nargs, 0, kw, nargs >= 1, false);
}

// Dialect 只读属性（object.cpp pyl_getattr 咽喉点；false = 落方法表/报缺）
bool csv_dialect_getattr(VM& vm, CsvDialect* d, Str* name, Value* out) {  // notneedpin
  const char* n = name->data;
  char buf[4];
  if (!strcmp(n, "delimiter")) {
    if (d->delimiter == kCsvNotSet) { *out = VAL_NONE; return true; }
    *out = v_ptrv(pyl_str_new(vm, buf, csv_utf8_enc(d->delimiter, buf), false));
    return true;
  }
  if (!strcmp(n, "quotechar")) {
    if (d->quotechar == kCsvNotSet) { *out = VAL_NONE; return true; }
    *out = v_ptrv(pyl_str_new(vm, buf, csv_utf8_enc(d->quotechar, buf), false));
    return true;
  }
  if (!strcmp(n, "escapechar")) {
    if (d->escapechar == kCsvNotSet) { *out = VAL_NONE; return true; }
    *out = v_ptrv(pyl_str_new(vm, buf, csv_utf8_enc(d->escapechar, buf), false));
    return true;
  }
  if (!strcmp(n, "lineterminator")) { *out = v_ptrv(d->lineterminator); return true; }
  if (!strcmp(n, "quoting")) { *out = pyl_int(vm, d->quoting); return true; }
  if (!strcmp(n, "doublequote")) { *out = d->doublequote ? VAL_TRUE : VAL_FALSE; return true; }
  if (!strcmp(n, "skipinitialspace")) {
    *out = d->skipinitialspace ? VAL_TRUE : VAL_FALSE;
    return true;
  }
  if (!strcmp(n, "strict")) { *out = d->strict ? VAL_TRUE : VAL_FALSE; return true; }
  return false;
}

// reader 前进（object.cpp pyl_iternext 分支委托；调用方已 PinGuard 钉 reader）
bool csv_reader_next(VM& vm, Value reader, Value* out) {
  CsvReader* r = (CsvReader*)v_ptr(reader);
  CsvDialect* d = (CsvDialect*)v_ptr(r->dialect);
  int64_t limit = csv_field_limit(vm);
  csv_parse_reset(vm, r);
  Value my_fields = r->fields;  // 本次迭代专属 List 标识：重入 next(reader) 必经 reset 改写或置 NONE
  Value itv = r->input_iter;    // Value 拷贝（rooted 经 reader）
  Value lineobj = VAL_NONE;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取行之前，行处理完放掉 lineobj
    bool got = pyl_iternext(vm, itv, &lineobj);
    if (r->fields != my_fields || !(v_is_ptr(r->fields) && v_ptr(r->fields)->tt == T_LIST))
      csv_throw(vm, "reentrant call inside csv.reader.__next__");
    if (!got) {
      // 输入尽头：未完字段按 strict 抛/宽松收尾（CPython Reader_iternext 同型）
      if (r->field_len != 0 || r->state == CSV_IN_QUOTED_FIELD) {
        if (d->strict) csv_throw(vm, "unexpected end of data");
        csv_save_field(vm, r);
        break;
      }
      return false;  // 干净耗尽
    }
    PinGuard lp(vm, lineobj);  // 行串跨本行处理内分配（字段串/表扩容）挂根
    if (!(v_is_ptr(lineobj) && v_ptr(lineobj)->tt == T_STR))
      csv_throw(vm, "iterator should return strings, not %s "
                    "(the file should be opened in text mode)", pyl_type_name(vm, lineobj));
    Str* s = (Str*)v_ptr(lineobj);
    r->line_num++;
    const uint8_t* p = (const uint8_t*)s->data;
    const uint8_t* e = p + s->len;
    // nokeep: 逐字符解析不跑用户代码，字段串随 reader 可达——逐字符设释放点只是开销
    while (p < e) {
      uint32_t adv = 0;
      uint32_t c = pyl_utf8_get(p, (uint32_t)(e - p), &adv);
      csv_process_char(vm, r, d, c, p, adv, limit);
      p += adv;
    }
    csv_process_char(vm, r, d, kCsvEol, nullptr, 0, limit);  // 行界
    if (r->state == CSV_START_RECORD) break;
  }
  *out = r->fields;
  r->fields = VAL_NONE;  // 交调用方（值位转移——下一轮 reset 重建）
  return true;
}

// ---------------- 模块注册（vm_bootstrap；re/zlib 同区——Error 类依赖 _prelude） ----------------
void rt_register_csv(VM& vm) {
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  Rooted<Module*> rm(vm, m);
  m->name = pyl_str_c(vm, "_csv");
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(m->name));
  dict_set_str(vm, vm.modules, m->name, v_ptrv(m));

  // QUOTE_* 常量（quote_styles[] 同序 0..5）
  static const struct { const char* n; int v; } kQuotes[] = {
    {"QUOTE_MINIMAL", 0}, {"QUOTE_ALL", 1}, {"QUOTE_NONNUMERIC", 2},
    {"QUOTE_NONE", 3}, {"QUOTE_STRINGS", 4}, {"QUOTE_NOTNULL", 5},
  };
  for (auto& q : kQuotes)
    dict_set_str(vm, m->globals, pyl_str_c(vm, q.n), pyl_int(vm, q.v));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__version__"),
           v_ptrv(pyl_str_c(vm, "1.0")));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__doc__"),
           v_ptrv(pyl_str_c(vm, "CSV parsing and writing (PEP 305 interface)")));

  // 类型对象（vm_create 已建 prim_types）
  dict_set_str(vm, m->globals, pyl_str_c(vm, "Dialect"),
           v_ptrv(vm.prim_types[PK_CSVDIALECT]));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "Reader"),
           v_ptrv(vm.prim_types[PK_CSVREADER]));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "Writer"),
           v_ptrv(vm.prim_types[PK_CSVWRITER]));

  // 注册表 + 字段上限（隐藏键：# 前缀非标识符——属性语法不可达）
  Dict* reg = pyl_new_dict(vm);
  Rooted<Dict*> rreg(vm, reg);  // 建即钉：下一行 dict_set 的键实参 pyl_str_c 仍会分配
  dict_set_str(vm, m->globals, pyl_str_c(vm, "_dialects"), v_ptrv(reg));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "#field_limit"),
           pyl_int(vm, kCsvLimitDefault));

  // _csv.Error（继承 Exception；解析/写出失败抛其实例——re.error/zlib.error 同型）
  {
    Value cc = VAL_NONE;
    Str* kcc = pyl_str_c(vm, "__create_class__");
    if (dict_get_str(vm, vm.builtins, kcc, &cc) && vm.exc_types[EXC_EXCEPTION]) {
      Value bases[1] = {v_ptrv(vm.exc_types[EXC_EXCEPTION])};
      Value args[3];
      // 实参到 pyl_call 入口复制入栈之间只有分配——不是 GC 点，无需挂根（传不钉）；
      // cls 到入表之间只有 pyl_str_c 分配与不重入的 dict_set_str
      args[0] = v_ptrv(pyl_str_c(vm, "Error"));
      args[1] = v_ptrv(pyl_new_tuple(vm, bases, 1));
      args[2] = v_ptrv(pyl_new_dict(vm));
      Value cls = pyl_call(vm, cc, args, 3);
      dict_set_str(vm, m->globals, pyl_str_c(vm, "Error"), cls);
    }
  }

  csv_mod_fn(vm, m, "reader", csv_reader_fn);
  csv_mod_fn(vm, m, "writer", csv_writer_fn);
  csv_mod_fn(vm, m, "register_dialect", csv_register_dialect_fn);
  csv_mod_fn(vm, m, "unregister_dialect", csv_unregister_dialect_fn);
  csv_mod_fn(vm, m, "get_dialect", csv_get_dialect_fn);
  csv_mod_fn(vm, m, "list_dialects", csv_list_dialects_fn);
  csv_mod_fn(vm, m, "field_size_limit", csv_field_size_limit_fn);
  csv_method(vm, PK_CSVWRITER, "writerow", csv_w_writerow);
  csv_method(vm, PK_CSVWRITER, "writerows", csv_w_writerows);
}

}  // namespace pyl
