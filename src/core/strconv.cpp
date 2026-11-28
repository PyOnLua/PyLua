// strconv.cpp — 数字↔字符串（int64、double 最短往返 repr）、format 精简规格。
// 安全约定：所有格式化经 fmt_buf() 封装——snprintf 返回值钳制到缓冲区大小，杜绝越界读。

#include "../pyl.h"
#include <charconv>
#include <string>
#include <vector>

namespace pyl {

static Str* fmt_buf(VM& vm, char* buf, size_t bufsz, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(buf, bufsz, fmt, ap);
  va_end(ap);
  if (m < 0) m = 0;
  if (m >= (int)bufsz) m = (int)bufsz - 1;  // 截断到实际写入长度
  return pyl_str_new(vm, buf, (uint32_t)m, false);
}

Str* int_to_str(VM& vm, int64_t i) {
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

// 最短往返（2026-11-28 批次5A-A1 重写）：std::to_chars（libstdc++ ≥ 11 即 Ryu，MSVC ≥ 16.4
// 同）一次取最短数字串，再按 CPython format_float_short('r') 的规则排版（pystrtod.c）：十进制
// 点位置 ≤16 且 >−4 用定点，否则科学计数、指数 "%+.2d"；ADD_DOT_0——非指数形态的整值补 ".0"
//（1.0 → '1.0'、1e16 → '1e+16'、1e15 → '1000000000000000.0'、1e-5 → '1e-05'）。
// 原实现从精度 1 到 17 逐个 snprintf+strtod 试往返——那是 CPython 3.1 之前的旧策；全精度
// double 每个要十几轮，10 万次 repr 实测 0.98s（CPython 0.027s）。
Str* dbl_repr(VM& vm, double d) {
  if (d != d) return pyl_str_new(vm, "nan", 3, false);
  if (d == (1.0 / 0.0)) return pyl_str_new(vm, "inf", 3, false);
  if (d == -(1.0 / 0.0)) return pyl_str_new(vm, "-inf", 4, false);
  char buf[64];
  // 先界检后转换：对超大 double 直接 (int64_t) 转换是 UB
  // P3（2026-11-28 全量审查）：-0.0 走此分支会丢符号（(int64_t)(-0.0)=0）——repr(-0.0)
  // 得 '0.0'（CPython '-0.0'），'{:+}'.format(-0.0) 连带得 '+0.0'
  if (d == 0.0 && std::signbit(d)) return pyl_str_new(vm, "-0.0", 4, false);
  if (fabs(d) < 1e16 && d == (double)(int64_t)d)
    return fmt_buf(vm, buf, sizeof(buf), "%lld.0", (long long)(int64_t)d);
  // 科学计数取最短数字串：[-]d[.ddd]e±XX（digits 最多 17 位）
  char sci[48];
  std::to_chars_result r = std::to_chars(sci, sci + sizeof sci, d, std::chars_format::scientific);
  if (r.ec != std::errc()) {  // 缓冲区远大于任何 double 的最短表示——理论不可达，防御性回落
    snprintf(buf, sizeof(buf), "%.17g", d);
    buf[sizeof(buf) - 1] = 0;
    return pyl_str_new(vm, buf, (uint32_t)strlen(buf), false);
  }
  *r.ptr = 0;
  const char* q = sci;
  bool neg = *q == '-';
  if (neg) q++;
  char digits[24];
  int n = 0;
  while (*q && *q != 'e') {
    if (*q != '.') digits[n++] = *q;
    q++;
  }
  int exp10 = 0;
  if (*q == 'e') {  // 指数：符号 + 至少两位数字
    bool eneg = *++q == '-';
    if (*q == '+' || *q == '-') q++;
    while (*q >= '0' && *q <= '9') exp10 = exp10 * 10 + (*q++ - '0');
    if (eneg) exp10 = -exp10;
  }
  int decpt = exp10 + 1;  // 值 = 0.digits × 10^decpt（CPython dtoa 的 decpt 口径）
  const bool use_exp = decpt <= -4 || decpt > 16;
  int exp = 0;
  if (use_exp) {
    exp = decpt - 1;
    decpt = 1;
  }
  // 输出是虚拟数字串 digits 向两侧补零后的 [vstart, vend) 切片；非指数 + ADD_DOT_0 时至少
  // 多一位（整值补 ".0"）
  const long vend = (!use_exp && n <= decpt) ? (long)decpt + 1 : (n > decpt ? n : decpt);
  uint32_t p = 0;
  if (neg) buf[p++] = '-';
  if (decpt <= 0) {  // 前导 "0." + (−decpt) 个零
    buf[p++] = '0';
    buf[p++] = '.';
    for (long i = 0; i < -(long)decpt; i++) buf[p++] = '0';
  }
  if (0 < decpt && decpt <= n) {  // 小数点落在数字串内
    memcpy(buf + p, digits, (size_t)decpt);
    p += (uint32_t)decpt;
    buf[p++] = '.';
    memcpy(buf + p, digits + decpt, (size_t)(n - decpt));
    p += (uint32_t)(n - decpt);
  } else {
    memcpy(buf + p, digits, (size_t)n);
    p += (uint32_t)n;
  }
  if (n < decpt) {  // 右侧补零到整值，再接小数部分
    for (long i = n; i < (long)decpt; i++) buf[p++] = '0';
    buf[p++] = '.';
    for (long i = decpt; i < vend; i++) buf[p++] = '0';
  } else {
    for (long i = n; i < vend; i++) buf[p++] = '0';
  }
  if (buf[p - 1] == '.') p--;  // 指数形态下数字串后紧跟的小数点去掉（"1.e+16" → "1e+16"）
  if (use_exp) {
    buf[p++] = 'e';
    int k = snprintf(buf + p, sizeof buf - p, "%+.2d", exp);  // 整数格式化，与 locale 无关
    p += (uint32_t)(k > 0 ? k : 0);
  }
  return pyl_str_new(vm, buf, p, false);
}

// 数字串里下划线的位置校验（2026-11-25，审核报告"高危 12"）。Python 规则：下划线只能夹在两个
// 数字之间。此前 str_to_int64 / str_to_double / bi_from_dec 只是跳过下划线不校验位置——
// int("___") 得 0、int("_1") 得 1、int("1_") 得 1、int("1__2") 得 12、float("_1") 得 1.0、
// float("1_.5") 得 1.5（CPython 全部 ValueError）。base 决定哪些字符算数字（16 进制含 a-f）
bool num_underscores_ok(const char* s, uint32_t n, int base) {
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

bool str_to_int64(const char* s, uint32_t n, int64_t* out) {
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

bool str_to_double(const char* s, uint32_t n, double* out) {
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
  // _decimal._set_format_hook 挂入；format 引擎在脚本层，数值核心留原生）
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
  char align = 0, sign = 0, group = 0;
  bool alt = false, zero = false, zflag = false;
  int width = 0, prec = -1;
  char type = 0;
  const char* sp = spec->data;
  uint32_t n = spec->len, i = 0;
  if (n >= 1 && (sp[0] == '<' || sp[0] == '>' || sp[0] == '^' || sp[0] == '=')) {
    align = sp[0]; i = 1;
  } else if (n >= 2) {
    uint32_t fadv;
    pyl_utf8_get((const uint8_t*)sp, n, &fadv);  // 首码点字节数（容错：非法→1）
    if (fadv < n && (sp[fadv] == '<' || sp[fadv] == '>' || sp[fadv] == '^' || sp[fadv] == '=')) {
      fillp = sp; filln = fadv; align = sp[fadv]; i = fadv + 1;
    }
  }
  // P1（2026-11-28 全量审查）：说明符全谱 [[fill]align][sign][z][#][0][width][,|_][.prec][type]
  //（此前缺 sign/z/#/0/=/,/_——'{:05d}'.format(42) 产出 '   42'、'{:+d}' 直接报错）。
  // 语义与报错文案按本机 CPython 3.12 探针逐条对齐（build/_probe_fmt.py）
  if (i < n && (sp[i] == '+' || sp[i] == '-' || sp[i] == ' ')) { sign = sp[i]; i++; }
  if (i < n && sp[i] == 'z') { zflag = true; i++; }  // 3.12+：-0.0 归一为 0.0（仅 float 值）
  if (i < n && sp[i] == '#') { alt = true; i++; }
  if (i < n && sp[i] == '0') { zero = true; i++; }   // 0 填充；单独 '0' = 宽 0 的 0 填充（no-op）
  int64_t w = 0;
  while (i < n && sp[i] >= '0' && sp[i] <= '9') {
    if (w <= 4096) w = w * 10 + (sp[i] - '0');
    i++;
  }
  if (w > 4096) pyl_error(vm, EXC_VALUE, "Format width too large");
  width = (int)w;
  while (i < n && (sp[i] == ',' || sp[i] == '_')) {
    if (group && group != sp[i]) pyl_error(vm, EXC_VALUE, "Cannot specify both ',' and '_'.");
    group = sp[i]; i++;
  }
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
  if (i < n) type = sp[i++];
  if (i != n)  // P3 连带：type 后多余字符原被静默吞（'5dx' 只看 'd'）
    pyl_error(vm, EXC_VALUE, "Invalid format specifier '%.*s' for object of type '%s'",
              (int)spec->len, spec->data, pyl_type_name(vm, v));

  Str* body = nullptr;
  int64_t iv = 0;
  bool is_int = v_as_int64(vm, v, &iv);
  // bigint 也认整数格式（2026-11-26，中低危清单）：此前只走 v_as_int64，超出 i64 的整数报
  // "Unknown format code 'd' for object of type 'int'"（"{:20d}".format(2**63)）
  bool is_big = !is_int && v_is_bigint(v);
  BigInt* bi = is_big ? (BigInt*)v_ptr(v) : nullptr;
  bool numeric = is_int || is_big || v_is_double(v);
  if (!numeric) {
    // 字符串族组合校验（CPython formatters_unicode 同文案；'#' 对 str 合法但无效果）
    if (sign) pyl_error(vm, EXC_VALUE, "Sign not allowed in string format specifier");
    if (zflag) pyl_error(vm, EXC_VALUE, "Negative zero coercion (z) not allowed in string format specifier");
    if (group == ',') pyl_error(vm, EXC_VALUE, "Cannot specify ',' with 's'.");
    if (group == '_') pyl_error(vm, EXC_VALUE, "Cannot specify '_' with 's'.");
    if (align == '=' && !zero)
      pyl_error(vm, EXC_VALUE, "'=' alignment not allowed in string format specifier");
    // 0 旗标对 str：填充 '0' + 左对齐（CPython '05s'→'a0000'；'=' 若因 0 旗标产生则降级 '<'）
    if (zero) { fillp = "0"; filln = 1; if (align == '=' || !align) align = '<'; }
    // 's' 只收文本值（str/u32str）——list/实例等照 CPython 报 Unknown format code
    if (type == 's' && !(v_is_ptr(v) &&
                         (v_ptr(v)->tt == T_STR || v_ptr(v)->tt == T_U32STR)))
      pyl_error(vm, EXC_VALUE, "Unknown format code 's' for object of type '%s'", pyl_type_name(vm, v));
  } else {
    if (type == 's')  // 数值 + 显式 's'：CPython 报错（此前静默按 str() 出）
      pyl_error(vm, EXC_VALUE, "Unknown format code 's' for object of type '%s'", pyl_type_name(vm, v));
    if (zflag && !v_is_double(v))
      pyl_error(vm, EXC_VALUE, "Negative zero coercion (z) not allowed in integer format specifier");
    // 0 旗标对数值：填充 '0' + '=' 对齐（显式对齐已给时仅换填充符——'<05d'→'30000'）
    if (zero) { fillp = "0"; filln = 1; if (!align) align = '='; }
  }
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
    case 'f': case 'F': case 'g': case 'G': case 'e': case 'E': {
      if (!v_is_double(v) && !is_int && !is_big)
        pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
      double d = v_as_double(vm, v);
      if (zflag && d == 0.0) d = 0.0;  // z 旗标：-0.0 归一（赋 +0.0 清符号位）
      if (prec < 0) prec = 6;
      // P1（2026-11-28 全量审查）：640 字节在"大指数×高精度"下不够——'{:.330f}'.format(1e308)
      // 需 640 字符，被 fmt_buf 钳制静默截尾。理论上界 = 309 位整数 + 点 + 512 精度上限 + 符号
      // + NUL ≈ 824；1024 覆盖全部合法 spec 域
      char b[1024];
      // '#' 备选形式走 printf 旗标（%#.0f→"3."、%#g→保尾零；'#e' 仅补 '.'）。E/G 直接
      // 复用字母；F 沿用小写 f——数位相同，仅 inf/nan 大小写之别（msvcrt 无 %F）
      char fb[8]; uint32_t fq = 0;
      fb[fq++] = '%';
      if (alt) fb[fq++] = '#';
      fb[fq++] = '.'; fb[fq++] = '*';
      fb[fq++] = type == 'F' ? 'f' : type;
      fb[fq] = 0;
      body = fmt_buf(vm, b, sizeof(b), fb, prec, d);
      break;
    }
    case '%': {
      double d;
      if (!v_as_double_chk(vm, v, &d))  // 同上：非数值不得静默当 0.0；报错口径同上方 'f'/'g'/'e' 分支
        pyl_error(vm, EXC_VALUE, "Unknown format code '%%' for object of type '%s'", pyl_type_name(vm, v));
      if (zflag && d == 0.0) d = 0.0;  // 同 f 族
      if (prec < 0) prec = 6;
      char b[1024];  // 同 f 族：×100 多一位整数，825 上界仍在 1024 内
      char fb[10]; uint32_t fq = 0;
      fb[fq++] = '%';
      if (alt) fb[fq++] = '#';
      fb[fq++] = '.'; fb[fq++] = '*'; fb[fq++] = 'f'; fb[fq++] = '%'; fb[fq++] = '%';
      fb[fq] = 0;
      body = fmt_buf(vm, b, sizeof(b), fb, prec, d * 100.0);
      break;
    }
    default:
      pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
  }

  // ---- 数值后处理（P1 全量审查）：sign 前缀 / '#' 前缀 / 分组 / '=' 零垫 ----
  // body 形如 [-]数字[.小数][e±exp][%]（x/X/o/b 分支的 '-' 亦在首位）。拆成
  // 前缀 P（sign+alt）/ 数字段 D / 尾段 R 分立拼装：'=' 对齐的插垫点与 '#' 前缀都
  // 要求落在符号之后、数字之前
  uint32_t split = 0;  // '=' 对齐插垫点 = P 的字节数（str 恒 0）
  if (numeric && (sign || group || alt || zflag || align == '=')) {
    // z 旗标 × 默认型（无 type 字母）：body 来自 str() 未经 f 族分支的归一——
    // '-0.0' 形态（至少一位数字且无非零数字）去负号
    if (zflag && v_is_double(v) && body->len && body->data[0] == '-') {
      bool nz = false, has_dig = false;
      for (uint32_t q = 1; q < body->len; q++) {
        char c = body->data[q];
        if (c >= '0' && c <= '9') { has_dig = true; if (c != '0') { nz = true; break; } }
      }
      if (has_dig && !nz) body = pyl_str_new(vm, body->data + 1, body->len - 1, false);
    }
    bool base4 = type == 'x' || type == 'X' || type == 'o' || type == 'b';
    if (group == ',' && base4)
      pyl_error(vm, EXC_VALUE, "Cannot specify ',' with '%c'.", type);
    uint32_t per = base4 ? 4 : 3;  // x/o/b 的 '_' 按 4 位一组（CPython 实测 '_x'→'12_3456'）
    uint32_t s0 = body->len && body->data[0] == '-' ? 1 : 0;
    uint32_t dend = s0;  // 数字段终点：首个非数字（'.' / 'e' / 'E' / 尾 '%'）
    while (dend < body->len && body->data[dend] >= '0' && body->data[dend] <= '9') dend++;
    std::string P, D(body->data + s0, dend - s0), R(body->data + dend, body->len - dend);
    if (s0) P = "-";
    else if (sign == '+') P = "+";
    else if (sign == ' ') P = " ";
    if (alt && base4) P += type == 'x' ? "0x" : type == 'X' ? "0X" : type == 'o' ? "0o" : "0b";
    // '=' + '0' 填充的垫零在数字段前。带分组时取最小 d' ≥ |D| 使 d' + floor((d'-1)/per)
    // + |P| + |R| ≥ width（垫完整体重分组，总宽可超 width）——CPython 实测怪癖：
    // '08,d'%1234='0,001,234' 且 '09,d' 同串、'012,.1f'%1234.5='00,001,234.5'（12 探针点拟合）
    if (align == '=' && filln == 1 && fillp[0] == '0' && width > 0) {
      int64_t need = (int64_t)width - (int64_t)P.size() - (int64_t)R.size();
      int64_t cur = (int64_t)D.size() + (group && D.size() ? (int64_t)((D.size() - 1) / per) : 0);
      if (cur < need) {
        if (!group) {
          D.insert(0, (size_t)(need - (int64_t)D.size()), '0');
        } else {
          size_t dp = D.size();
          while ((int64_t)(dp + (dp - 1) / per) < need) dp++;  // need ≤ 4096，增量循环可忽略
          D.insert(0, dp - D.size(), '0');
        }
      }
    }
    if (group && D.size()) {
      std::string G;
      G.reserve(D.size() + D.size() / per);
      for (size_t q = 0; q < D.size(); q++) {
        if (q && (D.size() - q) % per == 0) G.push_back(group);
        G.push_back(D[q]);
      }
      D.swap(G);
    }
    std::string all = P + D + R;
    body = pyl_str_new(vm, all.data(), (uint32_t)all.size(), false);
    split = (uint32_t)P.size();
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
  bool right = numeric;  // 整数（含 bigint）与浮点缺省右对齐
  auto putfill = [&](uint32_t cnt) {
    for (uint32_t q = 0; q < cnt; q++) sb.put(vm, fillp, filln);
  };
  if (align == '=') {
    // '=' 只可能数值（str 已在上方拒绝/降级）：垫在 sign+前缀 之后、数字之前
    sb.put(vm, body->data, split);
    putfill(pad);
    sb.put(vm, body->data + split, body->len - split);
  } else if (align == '>' || (align == 0 && right)) {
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
  rhs = pyl_payload(vm, rhs, PK_TUPLE);  // tuple 子类实例：按载荷（实例在调用方操作数槽上保活）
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
        uint32_t n = pyl_utf8_enc(ub, (uint32_t)cp);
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

