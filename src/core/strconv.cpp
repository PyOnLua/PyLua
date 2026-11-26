// strconv.cpp — 数字↔字符串（int64、double 最短往返 repr）、format 精简规格。
// 安全约定：所有格式化经 fmt_buf() 封装——snprintf 返回值钳制到缓冲区大小，杜绝越界读。

#include "../pyl.h"
#include <string>
#include <vector>

namespace pyl {

static Str* fmt_buf(VM& vm, char* buf, size_t bufsz, const char* fmt, ...) {  // notneedpin
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(buf, bufsz, fmt, ap);
  va_end(ap);
  if (m < 0) m = 0;
  if (m >= (int)bufsz) m = (int)bufsz - 1;  // 截断到实际写入长度
  return pyl_str_new(vm, buf, (uint32_t)m, false);
}

Str* int_to_str(VM& vm, int64_t i) {  // notneedpin
  // 整数缓存（str(i) 热点；-16..8191）。驻留串可回收（strtab 撤根，批2）——缓存
  // 经 gc_mark_roots 显式挂根（8208 槽 null 跳过环），随 VM 生命周期安全如故。
  if (i >= -16 && i <= 8191) {
    uint32_t idx = (uint32_t)(i + 16);
    Str* s = vm.small_int_strs[idx];
    if (s) return s;
    char buf[24];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)i);
    s = pyl_str_new(vm, buf, (uint32_t)n, true);
    vm.small_int_strs[idx] = s;
    return s;
  }
  char buf[24];
  return fmt_buf(vm, buf, sizeof(buf), "%lld", (long long)i);
}

// 最短往返：从低精度 %g 逐步上调至可精确还原（CPython 同策略）
Str* dbl_repr(VM& vm, double d) {  // notneedpin
  if (d != d) return pyl_str_new(vm, "nan", 3, false);
  if (d == (1.0 / 0.0)) return pyl_str_new(vm, "inf", 3, false);
  if (d == -(1.0 / 0.0)) return pyl_str_new(vm, "-inf", 4, false);
  char buf[64];
  // 先界检后转换：对超大 double 直接 (int64_t) 转换是 UB
  if (fabs(d) < 1e16 && d == (double)(int64_t)d)
    return fmt_buf(vm, buf, sizeof(buf), "%lld.0", (long long)(int64_t)d);
  for (int prec = 1; prec <= 17; prec++) {
    snprintf(buf, sizeof(buf), "%.*g", prec, d);
    if (strtod(buf, nullptr) == d) break;
  }
  buf[sizeof(buf) - 1] = 0;
  return pyl_str_new(vm, buf, (uint32_t)strlen(buf), false);
}

// 数字串里下划线的位置校验（2026-11-25，审核报告"高危 12"）。Python 规则：下划线只能夹在两个
// 数字之间。此前 str_to_int64 / str_to_double / bi_from_dec 只是跳过下划线不校验位置——
// int("___") 得 0、int("_1") 得 1、int("1_") 得 1、int("1__2") 得 12、float("_1") 得 1.0、
// float("1_.5") 得 1.5（CPython 全部 ValueError）。base 决定哪些字符算数字（16 进制含 a-f）
bool num_underscores_ok(const char* s, uint32_t n, int base) {  // notneedpin
  auto isd = [&](char c) -> bool {
    if (c >= '0' && c <= '9') return c - '0' < base;
    if (base <= 10) return false;
    return (c >= 'a' && c < 'a' + (base - 10)) || (c >= 'A' && c < 'A' + (base - 10));
  };
  for (uint32_t i = 0; i < n; i++) {
    if (s[i] != '_') continue;
    if (i == 0 || i + 1 >= n) return false;  // 串首 / 串尾 / 紧跟符号
    if (!isd(s[i - 1]) || !isd(s[i + 1])) return false;
  }
  return true;
}

bool str_to_int64(const char* s, uint32_t n, int64_t* out) {  // notneedpin
  if (n == 0) return false;
  if (!num_underscores_ok(s, n, 10)) return false;
  uint32_t i = 0;
  bool neg = false;
  if (s[0] == '+' || s[0] == '-') { neg = s[0] == '-'; i = 1; }
  if (i >= n) return false;
  int64_t v = 0;
  for (; i < n; i++) {
    if (s[i] == '_') continue;
    if (s[i] < '0' || s[i] > '9') return false;
    if (v > (INT64_MAX - (s[i] - '0')) / 10) return false;  // 溢出
    v = v * 10 + (s[i] - '0');
  }
  *out = neg ? -v : v;
  return true;
}

bool str_to_double(const char* s, uint32_t n, double* out) {  // notneedpin
  if (n == 0 || n >= 128) return false;
  if (!num_underscores_ok(s, n, 10)) return false;  // 下划线须夹在两个十进制数字之间（'.' / 'e' 不算）
  char buf[130];
  uint32_t j = 0;
  for (uint32_t i = 0; i < n && j < 126; i++)  // 去掉下划线
    if (s[i] != '_') buf[j++] = s[i];
  buf[j] = 0;
  char* end = nullptr;
  double d = strtod(buf, &end);
  if (end == buf || (end && *end != 0)) return false;
  *out = d;
  return true;
}

// ---------------- format 精简规格 ----------------
// [[fill]align][width][.prec][type]   align: < ^ >   type: s d f g e x o b %
// 上限：width ≤ 4096，prec ≤ 512（超限 ValueError，防资源滥用）
Str* format_value(VM& vm, Value v, Str* spec) {
  // __format__ 钩子（2026-11-22）：实例自定义 spec 语义；format() 内建与 f-string
  // spec 路径同经此处（无钩子实例维持原 body 生成，行为不变）
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Value f = type_find_attr(vm, ((Instance*)v_ptr(v))->type, pyl_str_c(vm, "__format__"));
    if (f != VAL_UNDEF) {
      Value args[2] = {v, v_ptrv(spec)};
      // 传不钉（2026-11-25）：v/spec 只作为实参传出，调用后不再解引用——无需 pin
      Value r = pyl_call(vm, f, args, 2);
      if (!v_is_ptr(r) || v_ptr(r)->tt != T_STR)
        pyl_error(vm, EXC_TYPE, "__format__ must return a str");
      return (Str*)v_ptr(r);
    }
  }
  // v0.15：decimal __format__——prim 类型 dict 钩子（脚本 decimal.pyl 经
  // __decimal._set_format_hook 挂入；format 引擎在脚本层，数值核心留原生）
  if (v_is_decimal(v)) {
    Value f = VAL_UNDEF;
    Type* t = vm.prim_types[PK_DECIMAL];
    if (t && t->dict) dict_get_str(vm, t->dict, pyl_str_c(vm, "__format__"), &f);
    if (f != VAL_UNDEF) {
      Value args[2] = {v, v_ptrv(spec)};
      Value r = pyl_call(vm, f, args, 2);  // 传不钉：同上
      if (!v_is_ptr(r) || v_ptr(r)->tt != T_STR)
        pyl_error(vm, EXC_TYPE, "__format__ must return a str");
      return (Str*)v_ptr(r);
    }
  }
  // 填充符：缺省空格；显式 = 对齐符前的 1 个码点（1-4 字节整序列复制。2026-11-24 u32str
  // 轮 Part A：此前 fill 只取首字节——spec 里的非 ASCII 填充符落进 type 位报非法说明符）
  const char* fillp = " ";
  uint32_t filln = 1;
  char align = 0;
  int width = 0, prec = -1;
  char type = 0;
  const char* sp = spec->data;
  uint32_t n = spec->len, i = 0;
  if (n >= 1 && (sp[0] == '<' || sp[0] == '>' || sp[0] == '^')) {
    align = sp[0]; i = 1;
  } else if (n >= 2) {
    uint32_t fadv;
    pyl_utf8_get((const uint8_t*)sp, n, &fadv);  // 首码点字节数（容错：非法→1）
    if (fadv < n && (sp[fadv] == '<' || sp[fadv] == '>' || sp[fadv] == '^')) {
      fillp = sp; filln = fadv; align = sp[fadv]; i = fadv + 1;
    }
  }
  int64_t w = 0;
  while (i < n && sp[i] >= '0' && sp[i] <= '9') {
    if (w <= 4096) w = w * 10 + (sp[i] - '0');
    i++;
  }
  if (w > 4096) pyl_error(vm, EXC_VALUE, "Format width too large");
  width = (int)w;
  if (i < n && sp[i] == '.') {
    i++;
    int64_t pr = 0;
    while (i < n && sp[i] >= '0' && sp[i] <= '9') {
      if (pr <= 512) pr = pr * 10 + (sp[i] - '0');
      i++;
    }
    if (pr > 512) pyl_error(vm, EXC_VALUE, "Format precision too large");
    prec = (int)pr;
  }
  if (i < n) type = sp[i];

  Str* body = nullptr;
  int64_t iv = 0;
  bool is_int = v_as_int64(vm, v, &iv);
  // bigint 也认整数格式（2026-11-26，中低危清单）：此前只走 v_as_int64，超出 i64 的整数报
  // "Unknown format code 'd' for object of type 'int'"（"{:20d}".format(2**63)）
  bool is_big = !is_int && v_is_bigint(v);
  BigInt* bi = is_big ? (BigInt*)v_ptr(v) : nullptr;
  switch (type) {
    case 0:
    case 's': {
      if (prec >= 0 && !is_int && !is_big && !v_is_double(v) && v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str* s = (Str*)v_ptr(v);
        // 精度按码点截断（2026-11-24 u32str 轮 Part A：此前按字节——'{:.2}'.format('中文字'
        // 截出半字符产非法 UTF-8）。s 即实参本身（栈根存活）：截断分配窗无悬垂
        uint32_t cpn = pyl_str_cplen(s);
        body = (uint32_t)prec < cpn
                   ? pyl_str_new(vm, s->data, pyl_str_cp_to_byte(s, (uint32_t)prec), false)
                   : s;
      } else {
        body = pyl_strvalue(vm, v);
      }
      break;
    }
    case 'd': {
      if (!is_int && !is_big) pyl_error(vm, EXC_VALUE, "Unknown format code 'd' for object of type '%s'", pyl_type_name(vm, v));
      char b[24];
      body = is_big ? bi_to_str(vm, bi) : fmt_buf(vm, b, sizeof(b), "%lld", (long long)iv);
      break;
    }
    case 'x': case 'X': case 'o': case 'b': {
      if (!is_int && !is_big) pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
      if (is_big) {
        // bi_to_str / bi_to_base_str 的产物是 fresh 无根 Str；到返回之间只有计数与 sb 扩容，
        // 不是 GC 点（2026-11-25 起的判据）。返回串带 '-' 前缀、小写；'X' 另大写化一份
        Str* s0 = bi_to_base_str(vm, bi, type == 'b' ? 2 : type == 'o' ? 8 : 16);
        if (type == 'X') {
          std::string up(s0->data, s0->len);
          for (auto& ch : up)
            if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
          body = pyl_str_new(vm, up.data(), (uint32_t)up.size(), false);
        } else {
          body = s0;
        }
        break;
      }
      char b[80];
      // Python 语义：负数先取符号再格式化绝对值（如 format(-5,'b') == '-101'）
      bool neg = iv < 0;
      uint64_t u = neg ? (uint64_t)(-(iv + 1)) + 1 : (uint64_t)iv;
      uint32_t m = 0;
      if (neg) b[m++] = '-';
      if (type == 'b') {
        char t[65];
        uint32_t t2 = 0;
        if (u == 0) t[t2++] = '0';
        while (u && t2 < 64) { t[t2++] = (char)('0' + (u & 1)); u >>= 1; }
        while (t2 > 0 && m + 1 < sizeof(b)) b[m++] = t[--t2];
      } else if (type == 'x') {
        m += (uint32_t)snprintf(b + m, sizeof(b) - m, "%llx", (unsigned long long)u);
      } else if (type == 'X') {
        m += (uint32_t)snprintf(b + m, sizeof(b) - m, "%llX", (unsigned long long)u);
      } else {
        m += (uint32_t)snprintf(b + m, sizeof(b) - m, "%llo", (unsigned long long)u);
      }
      body = pyl_str_new(vm, b, m, false);
      break;
    }
    case 'f': case 'F': case 'g': case 'e': {
      if (!v_is_double(v) && !is_int)
        pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
      double d = v_as_double(vm, v);
      if (prec < 0) prec = 6;
      char b[640];
      const char* f = (type == 'f' || type == 'F') ? "%.*f" : (type == 'e' ? "%.*e" : "%.*g");
      body = fmt_buf(vm, b, sizeof(b), f, prec, d);
      break;
    }
    case '%': {
      double d;
      if (!v_as_double_chk(vm, v, &d))  // 同上：非数值不得静默当 0.0；报错口径同上方 'f'/'g'/'e' 分支
        pyl_error(vm, EXC_VALUE, "Unknown format code '%%' for object of type '%s'", pyl_type_name(vm, v));
      if (prec < 0) prec = 6;
      char b[640];
      body = fmt_buf(vm, b, sizeof(b), "%.*f%%", prec, d * 100.0);
      break;
    }
    default:
      pyl_error(vm, EXC_VALUE, "Invalid format specifier '%c'", type);
  }

  // 宽度按码点（2026-11-24 u32str 轮 Part A：此前比字节数——'{:5}'.format('中文') 不补位；
  // 数值 body 为纯 ASCII，码点数即字节数，走快路径零解码）。width==0 直接返回（无宽度
  // 说明符的常见形态不付计数成本）
  if (width <= 0) return body;
  uint32_t cpn = pyl_str_cplen(body);
  if (width <= (int64_t)cpn) return body;
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  uint32_t pad = (uint32_t)width - cpn;
  bool right = is_int || is_big || v_is_double(v);  // 整数（含 bigint）与浮点缺省右对齐
  auto putfill = [&](uint32_t cnt) {
    for (uint32_t q = 0; q < cnt; q++) sb.put(vm, fillp, filln);
  };
  if (align == '>' || (align == 0 && right)) {
    putfill(pad);
    sb.put(vm, body->data, body->len);
  } else if (align == '^') {
    // 左补位 = pad/2（奇数余量右多一）——CPython format 的 ^ 对齐即此。🔴 与 str.center
    // 不是同一条规则（center 为 pad/2 + (pad & width & 1)：'ab'.center(5,'*')='**ab*'，
    // 而 '{:^5}'.format('ab')=' ab  '）——两者勿"统一"（2026-11-24 对拍实证）
    uint32_t left = pad / 2;
    putfill(left);
    sb.put(vm, body->data, body->len);
    putfill(pad - left);
  } else {  // '<' 或默认左对齐
    sb.put(vm, body->data, body->len);
    putfill(pad);
  }
  Str* _sb_r = sb.finish(vm, false);
  pyl_sb_unregister(vm, &sb);
  return _sb_r;
}

// ---------------- "fmt % ..."（printf 风格）----------------
// % 格式的宽度 / 精度上限（2026-11-26，中低危清单）：宽度与精度各自不得超过 16 Mi 个字符，超限报
// ValueError。CPython 的宽度上限是 sys.maxsize（"[%2147483648d]" % 1 真的产出 2GB 字符串）；这里
// 字符串长度是 uint32，不给超大宽度留爆内存的口子
static const int64_t PCT_FIELD_MAX = 1 << 24;

// 整数转换的输出（printf 语义）：符号 + 精度补零 + 数字，再按宽度与 -/0/+/空格 旗标填充。负数
// 输出"-"加绝对值——CPython 同；此前把负数交给 C 的 %llx/%llo，得到补码（'%x' % -26 →
// ffffffffffffffe6）。左对齐优先于 0 填充；0 旗标不受精度影响（CPython 同——'%08.3d' % 42 是
// 00000042；C 的 printf 在给了精度时忽略 0 旗标，这里不跟 C）
// notneedpin
static void pct_put_int(VM& vm, StrBuf& sb, const char* digits, uint32_t ndig, bool neg, bool left, bool plus,
                        bool space, bool zero, int64_t width, int64_t prec, bool upper) {
  char sign = neg ? '-' : plus ? '+' : space ? ' ' : 0;
  int64_t zeros = prec > (int64_t)ndig ? prec - (int64_t)ndig : 0;
  if (zero && !left) {
    int64_t zw = width - (sign ? 1 : 0) - (int64_t)ndig;
    if (zw > zeros) zeros = zw;
  }
  int64_t body = (sign ? 1 : 0) + zeros + (int64_t)ndig;
  int64_t pad = width > body ? width - body : 0;
  if (!left)
    for (int64_t q = 0; q < pad; q++) sb.putc1(vm, ' ');
  if (sign) sb.putc1(vm, sign);
  for (int64_t q = 0; q < zeros; q++) sb.putc1(vm, '0');
  if (upper)
    for (uint32_t q = 0; q < ndig; q++)
      sb.putc1(vm, digits[q] >= 'a' && digits[q] <= 'z' ? (char)(digits[q] - 'a' + 'A') : digits[q]);
  else
    sb.put(vm, digits, ndig);
  if (left)
    for (int64_t q = 0; q < pad; q++) sb.putc1(vm, ' ');
}

// 支持 %s %r %d %i %u? no—：%s %r %d %i %f %F %g %G %e %E %x %X %o %c %%，
// 标志 [-+ 0<space>#]、宽度、.精度；参数为 tuple 时逐项匹配，否则单值
Str* str_percent_format(VM& vm, Str* fmt, Value rhs) {
  // 参数展开：tuple → 多参；其余 → 单参
  const Value* argv = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t argc;
  Value single[1];
  if (v_is_ptr(rhs) && v_ptr(rhs)->tt == T_TUPLE) {
    Tuple* t = (Tuple*)v_ptr(rhs);
    argv = t->items;
    argc = t->len;
  } else {
    single[0] = rhs;
    argv = single;
    argc = 1;
  }
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  uint32_t ai = 0;
  PinGuard pin(vm, rhs);  // 参数源跨 pyl_strvalue/repr（可能执行脚本）挂根
  auto next_arg = [&](Value* out) -> bool {
    if (ai >= argc) return false;
    *out = argv[ai++];
    return true;
  };
  for (uint32_t i = 0; i < fmt->len; i++) {
    char c = fmt->data[i];
    if (c != '%') { sb.putc1(vm, c); continue; }
    i++;
    if (i >= fmt->len) pyl_error(vm, EXC_VALUE, "incomplete format");
    if (fmt->data[i] == '%') { sb.putc1(vm, '%'); continue; }
    // 保活表释放点（2026-11-25）：一个转换说明一轮——strvalue / repr 的产物写完 sb 即放；
    // 不放在循环体顶部，免得每个字面字符都付一次
    KeepRelease kr(vm);
    // 解析 [[flags]width[.prec]]type
    bool left = false, plus = false, space = false, zero = false;
    for (; i < fmt->len; i++) {
      char f = fmt->data[i];
      if (f == '-') left = true;
      else if (f == '+') plus = true;
      else if (f == ' ') space = true;
      else if (f == '0') zero = true;
      else break;
    }
    // 宽度 / 精度带上限并饱和解析（2026-11-26，中低危清单）：此前不设上限——宽度原样拼进 snprintf
    // 的格式串交给 CRT，"[%2000000000d]" 让 CRT 在栈上开 2GB 直接爆栈、"[%2147483648d]" 回绕成
    // "无宽度"；"[%-2147483648d]" 的负号是左对齐旗标，宽度本身是正的
    int64_t width = 0;
    while (i < fmt->len && fmt->data[i] >= '0' && fmt->data[i] <= '9') {
      int64_t d = fmt->data[i++] - '0';
      width = width > (PCT_FIELD_MAX - d) / 10 ? PCT_FIELD_MAX + 1 : width * 10 + d;
    }
    int64_t prec = -1;
    if (i < fmt->len && fmt->data[i] == '.') {
      i++;
      prec = 0;
      while (i < fmt->len && fmt->data[i] >= '0' && fmt->data[i] <= '9') {
        int64_t d = fmt->data[i++] - '0';
        prec = prec > (PCT_FIELD_MAX - d) / 10 ? PCT_FIELD_MAX + 1 : prec * 10 + d;
      }
    }
    if (i >= fmt->len) pyl_error(vm, EXC_VALUE, "incomplete format");
    if (width > PCT_FIELD_MAX) pyl_error(vm, EXC_VALUE, "width too large (max %lld)", (long long)PCT_FIELD_MAX);
    if (prec > PCT_FIELD_MAX) pyl_error(vm, EXC_VALUE, "precision too large (max %lld)", (long long)PCT_FIELD_MAX);
    char type = fmt->data[i];
    Value av;
    if (type == 's' || type == 'r') {
      if (!next_arg(&av))
        pyl_error(vm, EXC_TYPE, "not enough arguments for format string");
      Str* s = type == 's' ? pyl_strvalue(vm, av) : pyl_repr(vm, av);
      // strvalue/repr 可返 fresh 无根 Str；到写完 sb 之间只有截断分配与 put 扩容——不是
      // GC 点，无需 pin（2026-11-25 起的判据）
      // 精度与宽度按码点（2026-11-24 u32str 轮 Part A：此前按字节——'%.2s' % '中文字'
      // 截出半字符、'%5s' % '中文' 不补位）。无精度无宽度时不付计数成本
      uint32_t cpn = s->len;
      if (prec >= 0 || width > 0) cpn = pyl_str_cplen(s);
      if (prec >= 0 && (uint32_t)prec < cpn) {
        s = pyl_str_new(vm, s->data, pyl_str_cp_to_byte(s, (uint32_t)prec), false);
        cpn = (uint32_t)prec;
      }
      // 宽度填充：字符串只补空格（CPython 3.12 同——'%05s' % 'ab' 是 '   ab'；0 旗标只对数值生效。
      // 2026-11-26 顺带对齐：此前右侧对齐时按 0 旗标补 '0'）
      int64_t pad = width - (int64_t)cpn;
      if (pad > 0) {
        if (left) { sb.put(vm, s->data, s->len); for (int64_t q = 0; q < pad; q++) sb.putc1(vm, ' '); }
        else { for (int64_t q = 0; q < pad; q++) sb.putc1(vm, ' ');
               sb.put(vm, s->data, s->len); }
      } else {
        sb.put(vm, s->data, s->len);
      }
      continue;
    }
    if (type == 'c') {
      if (!next_arg(&av))
        pyl_error(vm, EXC_TYPE, "not enough arguments for format string");
      if (v_is_ptr(av) && v_ptr(av)->tt == T_STR && ((Str*)v_ptr(av))->len >= 1) {
        // 恰 1 码点的 str：整序列输出（2026-11-24 u32str 轮 Part A：此前取首字节——
        // '%c' % '中' 截出半字符；多字符 str CPython 抛 TypeError，此前静默取首字符）
        Str* cs = (Str*)v_ptr(av);
        if (pyl_str_cplen(cs) != 1)
          pyl_error(vm, EXC_TYPE, "%%c requires int or single-char str");
        sb.put(vm, cs->data, cs->len);
      } else {
        int64_t cp;
        if (!v_as_int64(vm, av, &cp) || cp < 0 || cp > 0x10FFFF)
          pyl_error(vm, EXC_TYPE, "%%c requires int or single-char str");
        char ub[4];
        uint32_t n = 0;
        if (cp < 0x80) ub[n++] = (char)cp;
        else if (cp < 0x800) { ub[n++] = (char)(0xC0 | (cp >> 6)); ub[n++] = (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { ub[n++] = (char)(0xE0 | (cp >> 12)); ub[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); ub[n++] = (char)(0x80 | (cp & 0x3F)); }
        else { ub[n++] = (char)(0xF0 | (cp >> 18)); ub[n++] = (char)(0x80 | ((cp >> 12) & 0x3F)); ub[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); ub[n++] = (char)(0x80 | (cp & 0x3F)); }
        sb.put(vm, ub, n);
      }
      continue;
    }
    // 数值类
    if (!next_arg(&av))
      pyl_error(vm, EXC_TYPE, "not enough arguments for format string");
    // v0.15：Decimal 操作数——%d 族经 int()（CPython '%d' % D('3.9') = '3'）；浮点族
    // 经 float()（CPython 同走 PyNumber_Float——'%.2f' % D('1.5') = '1.50'）
    if (v_is_decimal(av)) {
      if (type == 'd' || type == 'i' || type == 'u' || type == 'x' || type == 'X' || type == 'o')
        av = dec_to_int(vm, (Decimal*)v_ptr(av));
      else
        av = v_dblv(dec_to_double(vm, (Decimal*)v_ptr(av)));
    }
    if (type == 'd' || type == 'i' || type == 'u' || type == 'x' || type == 'X' || type == 'o') {
      // 整数族：符号 + 绝对值手工排版（int64 与 bigint 同一条路）。此前 bigint 分支只补空格，
      // 不认 -/0/+/空格 旗标与精度，%X 漏填充
      char dbuf[32];
      const char* digits = dbuf;  // R12：规范 §8 创建即初始化
      uint32_t ndig = 0;
      bool neg = false;
      if (v_is_bigint(av)) {
        neg = ((BigInt*)v_ptr(av))->neg;
        // bi_to_str / bi_to_base_str 的产物是 fresh 无根 Str；到 put 完之间只有 sb 扩容——不是
        // GC 点，无需 pin（2026-11-25 起的判据）。返回串自带 '-' 前缀，这里跳过它
        Str* s = (type == 'd' || type == 'i' || type == 'u') ? bi_to_str(vm, (BigInt*)v_ptr(av))
                                                             : bi_to_base_str(vm, (BigInt*)v_ptr(av), type == 'o' ? 8 : 16);
        digits = s->data;
        ndig = s->len;
        if (ndig && digits[0] == '-') {
          digits++;
          ndig--;
        }
      } else {
        int64_t iv;
        if (!v_as_int64(vm, av, &iv))
          pyl_error(vm, EXC_TYPE, "%%%c format: an integer is required", type);
        neg = iv < 0;
        uint64_t mag = neg ? ~(uint64_t)iv + 1 : (uint64_t)iv;
        const char* cf = type == 'x' ? "%llx" : type == 'X' ? "%llX" : type == 'o' ? "%llo" : "%llu";
        int w = snprintf(dbuf, sizeof(dbuf), cf, (unsigned long long)mag);
        ndig = (uint32_t)(w < 0 ? 0 : w);
      }
      pct_put_int(vm, sb, digits, ndig, neg, left, plus, space, zero, width, prec, type == 'X');
      continue;
    }
    // 浮点族：交给 CRT，缓冲按需分配（2026-11-26，中低危清单：此前定长 512 字节——"%600.10f" % 1.5
    // 的数字部分被静默截掉，只剩 511 个空格）
    double d;
    // 浮点类格式（%f / %e / %g）取实数：非数值报 TypeError（2026-11-25，审核报告"高危 4"）——
    // 此前 v_as_double 静默给 0.0，"%f" % "hello" 得 "0.000000"
    if (!v_as_double_chk(vm, av, &d))
      pyl_error(vm, EXC_TYPE, "must be real number, not %s", pyl_type_name(vm, av));
    char spec[48];
    char* sp = spec;
    *sp++ = '%';
    if (left) *sp++ = '-';
    if (plus) *sp++ = '+';
    if (space) *sp++ = ' ';
    if (zero) *sp++ = '0';
    const char* ctype = nullptr;  // R12：规范 §8 创建即 nullptr
    switch (type) {
      case 'f': case 'F': ctype = "lf"; break;
      case 'e': ctype = "le"; break;
      case 'E': ctype = "lE"; break;
      case 'g': ctype = "lg"; break;
      case 'G': ctype = "lG"; break;
      default: pyl_error(vm, EXC_VALUE, "unsupported format character '%c'", type);
    }
    if (width > 0) sp += snprintf(sp, sizeof(spec) - (size_t)(sp - spec), "%lld", (long long)width);
    if (prec >= 0) sp += snprintf(sp, sizeof(spec) - (size_t)(sp - spec), ".%lld", (long long)prec);
    for (const char* q = ctype; *q; q++) *sp++ = *q;
    *sp = 0;
    int need = snprintf(nullptr, 0, spec, d);  // 先问长度：放不下 512 字节就走堆
    if (need < 0) need = 0;
    char buf[512];
    std::vector<char> big;
    char* out = buf;
    size_t outsz = sizeof(buf);
    if (need >= (int)sizeof(buf)) {
      big.resize((size_t)need + 1);
      out = big.data();
      outsz = big.size();
    }
    int n = snprintf(out, outsz, spec, d);
    if (n < 0 || n > need) n = need;
    sb.put(vm, out, (uint32_t)n);
  }
  if (ai < argc)
    pyl_error(vm, EXC_TYPE, "not all arguments converted during string formatting");
  Str* _sb_r = sb.finish(vm, false);
  pyl_sb_unregister(vm, &sb);
  return _sb_r;
}

}  // namespace pyl

