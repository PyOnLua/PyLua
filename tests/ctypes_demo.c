// ctypes_demo.c — ctypes 二进制接口兼容性测试靶 DLL（2026-11-23 轮，suite 317）
// 覆盖：标量四则 / struct 按值全尺寸(1/2/4/8/8b/16/16b/24/32) / 位域 / union /
// 嵌套 / 回调消费（int 回调 + fold）/ 变参。构建：build.sh → build/Lib/ctypes_demo.dll|.so
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

// ---------------- 标量 ----------------
EXPORT int32_t add_i32(int32_t a, int32_t b) { return a + b; }
EXPORT double add_f64(double a, double b) { return a * 2.0 + b; }
EXPORT float add_f32(float a, float b) { return a * 3.0f + b; }
EXPORT uint64_t u64mask(uint64_t v) { return v ^ 0xF0F0F0F0F0F0F0F0ull; }
EXPORT int64_t i64neg(int64_t v) { return -v; }
EXPORT int8_t i8clamp(int8_t v) { return v < -100 ? -100 : (v > 100 ? 100 : v); }

// ---------------- struct 按值（全尺寸往返）----------------
typedef struct { int8_t a; } S1;
typedef struct { int16_t a; } S2;
typedef struct { int32_t a; } S4;
typedef struct { int64_t a; } S8;
typedef struct { int32_t a; int32_t b; } S8b;
typedef struct { int32_t a; int64_t b; } S16;      // 4+pad4+8 = 16
typedef struct { int32_t a; int32_t b; double c; } S16b;
typedef struct { char tag[24]; } S24;
typedef struct { double x, y, z, w; } S32;

EXPORT S1 s1_echo(S1 s) { s.a = (int8_t)(s.a + 1); return s; }
EXPORT S2 s2_echo(S2 s) { s.a = (int16_t)(s.a * 2); return s; }
EXPORT S4 s4_echo(S4 s) { s.a = -s.a; return s; }
EXPORT S8 s8_echo(S8 s) { s.a = s.a + 1000; return s; }
EXPORT S8b s8b_echo(S8b s) { int32_t t = s.a; s.a = s.b; s.b = t; return s; }
EXPORT int64_t s16_sum(S16 s) { return s.a + s.b; }        // 入参按值，标量返回
EXPORT S16b s16b_echo(S16b s) { s.a += 2; s.b -= 3; s.c += 0.5; return s; }
EXPORT int s24_tag(const S24* s) { return (int)(unsigned char)s->tag[0]; }
EXPORT S32 s32_scale(S32 s, double k) { s.x *= k; s.y *= k; s.z *= k; s.w *= k; return s; }

// ---------------- 位域 ----------------
typedef struct { uint32_t a : 3; uint32_t b : 5; int32_t c : 24; } BITS;

EXPORT BITS bits_echo(BITS in) {
  BITS out;
  out.a = in.a + 1;  // 环绕语义交由存储单元位宽
  out.b = in.b;
  out.c = -in.c;
  return out;
}
EXPORT uint32_t bits_raw(BITS* p) { uint32_t u; memcpy(&u, p, 4); return u; }

// ---------------- union ----------------
typedef union { uint64_t u; double d; uint8_t bytes[8]; } U8;

EXPORT double union_dbl(U8 v) { return v.d * 2.0; }
EXPORT uint64_t union_u64(U8 v) { return v.u >> 8; }

// ---------------- 嵌套 ----------------
typedef struct { S16 inner; int32_t tail; } NEST;  // 16 + 4 + pad = 24

EXPORT int64_t nested_sum(const NEST* n) { return n->inner.a + n->inner.b + n->tail; }
EXPORT NEST nested_mk(int32_t a, int64_t b, int32_t t) {
  NEST n;
  n.inner.a = a; n.inner.b = b; n.tail = t;
  return n;
}

// ---------------- 回调消费 ----------------
typedef int32_t (*binop_t)(int32_t, int32_t);

EXPORT int32_t call_tri(int32_t a, int32_t b, binop_t f) { return f(a, b) * 3; }
EXPORT int32_t fold(const int32_t* arr, int32_t n, binop_t f) {
  int32_t acc = 0;
  for (int32_t i = 0; i < n; i++) acc = f(acc, arr[i]);
  return acc;
}

// 回调按值返回结构体：声明 64B、实际返回 4B 时脚本层必须拒绝（628 回归）
typedef struct { int32_t a[16]; } bigret_t;
typedef bigret_t (*bigret_fn)(void);
EXPORT int32_t call_big_ret(bigret_fn f, int32_t idx) {
  bigret_t v = f();
  return v.a[idx];
}

// ---------------- 变参 ----------------
EXPORT int32_t sum_var(int32_t n, ...) {
  va_list ap;
  va_start(ap, n);
  int32_t s = 0;
  for (int32_t i = 0; i < n; i++) s += va_arg(ap, int32_t);
  va_end(ap);
  return s;
}

// ---------------- wchar 族（2026-11-24：c_wchar/c_wchar_p 通道靶）----------------
#include <wchar.h>

EXPORT size_t wstr_len(const wchar_t* s) { return wcslen(s); }
EXPORT uint32_t wstr_sum(const wchar_t* s) {  // 码元和（验证转码往返）
  uint32_t acc = 0;
  for (const wchar_t* p = s; *p; p++) acc += (uint32_t)*p;
  return acc;
}
EXPORT void wstr_upper(wchar_t* s) {  // 原位 ASCII 大写化（可写缓冲）
  for (wchar_t* p = s; *p; p++)
    if (*p >= L'a' && *p <= L'z') *p = *p - L'a' + L'A';
}
EXPORT wchar_t wstr_at(const wchar_t* s, size_t i) { return s[i]; }  // 单码元按值返回
typedef struct { wchar_t c; int32_t v; } WCMIX;  // wchar 字段混排（布局防线）
EXPORT int64_t wcmix_sum(const WCMIX* m) { return m->c + m->v; }
