// strconv.cpp — 数字↔字符串（int64、double 最短往返 repr）、format 精简规格。
// 安全约定：所有格式化经 fmt_buf() 封装——snprintf 返回值钳制到缓冲区大小，杜绝越界读。

#include "../pyl.h"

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
  // 整数缓存（str(i) 热点；-16..8191）。驻留串是 GC 根，缓存随 VM 生命周期安全。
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
Str* dbl_repr(VM& vm, double d) {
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

bool str_to_int64(const char* s, uint32_t n, int64_t* out) {
  if (n == 0) return false;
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
  char fill = ' ';
  char align = 0;
  int width = 0, prec = -1;
  char type = 0;
  const char* sp = spec->data;
  uint32_t n = spec->len, i = 0;
  if (n >= 2 && (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
    fill = sp[0]; align = sp[1]; i = 2;
  } else if (n >= 1 && (sp[0] == '<' || sp[0] == '>' || sp[0] == '^')) {
    align = sp[0]; i = 1;
  }
  int64_t w = 0;
  while (i < n && sp[i] >= '0' && sp[i] <= '9') { w = w * 10 + (sp[i] - '0'); i++; }
  if (w > 4096) pyl_error(vm, EXC_VALUE, "Format width too large (%lld)", (long long)w);
  width = (int)w;
  if (i < n && sp[i] == '.') {
    i++;
    int64_t pr = 0;
    while (i < n && sp[i] >= '0' && sp[i] <= '9') { pr = pr * 10 + (sp[i] - '0'); i++; }
    if (pr > 512) pyl_error(vm, EXC_VALUE, "Format precision too large (%lld)", (long long)pr);
    prec = (int)pr;
  }
  if (i < n) type = sp[i];

  Str* body = nullptr;
  int64_t iv = 0;
  bool is_int = v_as_int64(vm, v, &iv);
  switch (type) {
    case 0:
    case 's': {
      if (prec >= 0 && !is_int && !v_is_double(v) && v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str* s = (Str*)v_ptr(v);
        body = pyl_str_new(vm, s->data, prec < (int)s->len ? (uint32_t)prec : s->len, false);
      } else {
        body = pyl_strvalue(vm, v);
      }
      break;
    }
    case 'd': {
      if (!is_int) pyl_error(vm, EXC_VALUE, "Unknown format code 'd' for object of type '%s'", pyl_type_name(vm, v));
      char b[24];
      body = fmt_buf(vm, b, sizeof(b), "%lld", (long long)iv);
      break;
    }
    case 'x': case 'X': case 'o': case 'b': {
      if (!is_int) pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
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
      double d = v_as_double(vm, v);
      if (prec < 0) prec = 6;
      char b[640];
      body = fmt_buf(vm, b, sizeof(b), "%.*f%%", prec, d * 100.0);
      break;
    }
    default:
      pyl_error(vm, EXC_VALUE, "Invalid format specifier '%c'", type);
  }

  if (width <= (int)body->len) return body;
  StrBuf sb;
  sb.init();
  uint32_t pad = (uint32_t)width - body->len;
  bool right = is_int || v_is_double(v);
  if (align == '>' || (align == 0 && right)) {
    for (uint32_t q = 0; q < pad; q++) sb.putc1(vm, fill);
    sb.put(vm, body->data, body->len);
  } else if (align == '^') {
    uint32_t left = pad / 2;
    for (uint32_t q = 0; q < left; q++) sb.putc1(vm, fill);
    sb.put(vm, body->data, body->len);
    for (uint32_t q = 0; q < pad - left; q++) sb.putc1(vm, fill);
  } else {  // '<' 或默认左对齐
    sb.put(vm, body->data, body->len);
    for (uint32_t q = 0; q < pad; q++) sb.putc1(vm, fill);
  }
  return sb.finish(vm, false);
}

}  // namespace pyl
