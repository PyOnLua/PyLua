// complex_core.cpp — _complex.pil 原生核（外置 .pil，v2 C ABI）
// ============================================================================
// 2026-12-03 complex/cmath 迁移轮：从 CPython 3.15.2 移植双精度复杂核：
//   Modules/cmathmodule.c（c_exp/c_log/c_sqrt 与特殊值表）
//   Objects/complexobject.c（_Py_c_abs/_Py_c_pow）
// 分工：语言层 stdlib/complex.pyl 承担构造/解析/四则/repr/hash/比较；
// 本插件只提供 abs/phase/exp/log/sqrt/pow，供 complex.__abs__/__pow__ 与 cmath.pyl。
// 编译：g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc src/ext/complex/complex_core.cpp -lm -o
// build/Lib/_complex.pil
// ============================================================================
#include "host/pylua_ext.h"
#include <float.h>
#include <math.h>
#include <new>

// 插件内部失败统一走 C++ 异常：raise 仍只登记 pending，模块入口单一 catch 返回
// PYL_UNDEF，公共 C ABI 的“非抛出”契约不变。
struct ExtFail {};
#define EXT_FAIL(api, vm, ...)                                                                                         \
    do {                                                                                                               \
        (api)->raise((vm), __VA_ARGS__);                                                                               \
        throw ExtFail{};                                                                                               \
    } while (0)

#define CM_PI 3.14159265358979323846
#define CM_P14 (0.25 * CM_PI)
#define CM_P12 (0.5 * CM_PI)
#define CM_P34 (0.75 * CM_PI)
#define CM_INF (INFINITY)
#define CM_NAN (NAN)
#define CM_U (-9.5426319407711027e33) /* cmathmodule.c 的 unlikely 占位值 */

#define CM_LARGE_DOUBLE (DBL_MAX / 4.0)
#define CM_SCALE_UP (2 * (DBL_MANT_DIG / 2) + 1)
#define CM_SCALE_DOWN (-(CM_SCALE_UP + 1) / 2)

#ifndef M_LN2
#define M_LN2 0.69314718055994530942
#endif

typedef struct {
    double re;
    double im;
} pcx;

// ---- cmathmodule.c special_type / 特殊值表 ----
enum special_types { ST_NINF = 0, ST_NEG = 1, ST_NZERO = 2, ST_PZERO = 3, ST_POS = 4, ST_PINF = 5, ST_NAN = 6 };

static enum special_types special_type(double d) {
    if (isfinite(d)) {
        if (d != 0.0) {
            return copysign(1.0, d) == 1.0 ? ST_POS : ST_NEG;
        }
        return copysign(1.0, d) == 1.0 ? ST_PZERO : ST_NZERO;
    }
    if (isnan(d))
        return ST_NAN;
    return copysign(1.0, d) == 1.0 ? ST_PINF : ST_NINF;
}

#define C(re, im) {(re), (im)}

static const pcx exp_special_values[7][7] = {
    {C(0., 0.), C(CM_U, CM_U), C(0., -0.), C(0., 0.), C(CM_U, CM_U), C(0., 0.), C(0., 0.)},
    {C(CM_NAN, CM_NAN), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_NAN, CM_NAN),
     C(CM_NAN, CM_NAN)},
    {C(CM_NAN, CM_NAN), C(CM_U, CM_U), C(1., -0.), C(1., 0.), C(CM_U, CM_U), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN)},
    {C(CM_NAN, CM_NAN), C(CM_U, CM_U), C(1., -0.), C(1., 0.), C(CM_U, CM_U), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN)},
    {C(CM_NAN, CM_NAN), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_NAN, CM_NAN),
     C(CM_NAN, CM_NAN)},
    {C(CM_INF, CM_NAN), C(CM_U, CM_U), C(CM_INF, -0.), C(CM_INF, 0.), C(CM_U, CM_U), C(CM_INF, CM_NAN),
     C(CM_INF, CM_NAN)},
    {C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN), C(CM_NAN, -0.), C(CM_NAN, 0.), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN),
     C(CM_NAN, CM_NAN)}};

static const pcx log_special_values[7][7] = {{C(CM_INF, -CM_P34), C(CM_INF, -CM_PI), C(CM_INF, -CM_PI),
                                              C(CM_INF, CM_PI), C(CM_INF, CM_PI), C(CM_INF, CM_P34), C(CM_INF, CM_NAN)},
                                             {C(CM_INF, -CM_P12), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U),
                                              C(CM_U, CM_U), C(CM_INF, CM_P12), C(CM_NAN, CM_NAN)},
                                             {C(CM_INF, -CM_P12), C(CM_U, CM_U), C(-CM_INF, -CM_PI), C(-CM_INF, CM_PI),
                                              C(CM_U, CM_U), C(CM_INF, CM_P12), C(CM_NAN, CM_NAN)},
                                             {C(CM_INF, -CM_P12), C(CM_U, CM_U), C(-CM_INF, -0.), C(-CM_INF, 0.),
                                              C(CM_U, CM_U), C(CM_INF, CM_P12), C(CM_NAN, CM_NAN)},
                                             {C(CM_INF, -CM_P12), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U),
                                              C(CM_U, CM_U), C(CM_INF, CM_P12), C(CM_NAN, CM_NAN)},
                                             {C(CM_INF, -CM_P14), C(CM_INF, -0.), C(CM_INF, -0.), C(CM_INF, 0.),
                                              C(CM_INF, 0.), C(CM_INF, CM_P14), C(CM_INF, CM_NAN)},
                                             {C(CM_INF, CM_NAN), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN),
                                              C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN), C(CM_INF, CM_NAN),
                                              C(CM_NAN, CM_NAN)}};

static const pcx sqrt_special_values[7][7] = {
    {C(CM_INF, -CM_INF), C(0., -CM_INF), C(0., -CM_INF), C(0., CM_INF), C(0., CM_INF), C(CM_INF, CM_INF),
     C(CM_NAN, CM_INF)},
    {C(CM_INF, -CM_INF), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_INF, CM_INF),
     C(CM_NAN, CM_NAN)},
    {C(CM_INF, -CM_INF), C(CM_U, CM_U), C(0., -0.), C(0., 0.), C(CM_U, CM_U), C(CM_INF, CM_INF), C(CM_NAN, CM_NAN)},
    {C(CM_INF, -CM_INF), C(CM_U, CM_U), C(0., -0.), C(0., 0.), C(CM_U, CM_U), C(CM_INF, CM_INF), C(CM_NAN, CM_NAN)},
    {C(CM_INF, -CM_INF), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_U, CM_U), C(CM_INF, CM_INF),
     C(CM_NAN, CM_NAN)},
    {C(CM_INF, -CM_INF), C(CM_INF, -0.), C(CM_INF, -0.), C(CM_INF, 0.), C(CM_INF, 0.), C(CM_INF, CM_INF),
     C(CM_INF, CM_NAN)},
    {C(CM_INF, -CM_INF), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN), C(CM_NAN, CM_NAN), C(CM_INF, CM_INF),
     C(CM_NAN, CM_NAN)}};

#define SPECIAL_VALUE(z, table)                                                                                        \
    do {                                                                                                               \
        if (!isfinite((z).re) || !isfinite((z).im)) {                                                                  \
            return table[special_type((z).re)][special_type((z).im)];                                                  \
        }                                                                                                              \
    } while (0)

// ---- 核函数（CPython 移植） ----
static double c_abs(pcx z) {
    if (!isfinite(z.re) || !isfinite(z.im)) {
        if (isinf(z.re))
            return fabs(z.re);
        if (isinf(z.im))
            return fabs(z.im);
        return CM_NAN;
    }
    return hypot(z.re, z.im);
}

static pcx c_exp(pcx z) {
    pcx r;
    double l;
    if (!isfinite(z.re) || !isfinite(z.im)) {
        if (isinf(z.re) && isfinite(z.im) && z.im != 0.0) {
            if (z.re > 0) {
                r.re = copysign(CM_INF, cos(z.im));
                r.im = copysign(CM_INF, sin(z.im));
            } else {
                r.re = copysign(0., cos(z.im));
                r.im = copysign(0., sin(z.im));
            }
        } else {
            r = exp_special_values[special_type(z.re)][special_type(z.im)];
        }
        return r;
    }
    if (z.re > log(CM_LARGE_DOUBLE)) {
        l = exp(z.re - 1.);
        r.re = l * cos(z.im) * 2.71828182845904523536;
        r.im = l * sin(z.im) * 2.71828182845904523536;
    } else {
        l = exp(z.re);
        r.re = l * cos(z.im);
        r.im = l * sin(z.im);
    }
    return r;
}

static pcx c_log(pcx z) {
    pcx r;
    double ax, ay, am, an, h;
    SPECIAL_VALUE(z, log_special_values);
    ax = fabs(z.re);
    ay = fabs(z.im);
    if (ax > CM_LARGE_DOUBLE || ay > CM_LARGE_DOUBLE) {
        r.re = log(hypot(ax / 2., ay / 2.)) + M_LN2;
    } else if (ax < DBL_MIN && ay < DBL_MIN) {
        if (ax > 0. || ay > 0.) {
            r.re = log(hypot(ldexp(ax, DBL_MANT_DIG), ldexp(ay, DBL_MANT_DIG))) - DBL_MANT_DIG * M_LN2;
        } else {
            r.re = -CM_INF;
            r.im = atan2(z.im, z.re);
            return r;
        }
    } else {
        h = hypot(ax, ay);
        if (0.71 <= h && h <= 1.73) {
            am = ax > ay ? ax : ay;
            an = ax > ay ? ay : ax;
            r.re = log1p((am - 1.) * (am + 1.) + an * an) / 2.;
        } else {
            r.re = log(h);
        }
    }
    r.im = atan2(z.im, z.re);
    return r;
}

static pcx c_sqrt(pcx z) {
    pcx r;
    double s, d;
    double ax, ay;
    SPECIAL_VALUE(z, sqrt_special_values);
    if (z.re == 0. && z.im == 0.) {
        r.re = 0.;
        r.im = z.im;
        return r;
    }
    ax = fabs(z.re);
    ay = fabs(z.im);
    if (ax < DBL_MIN && ay < DBL_MIN) {
        ax = ldexp(ax, CM_SCALE_UP);
        s = ldexp(sqrt(ax + hypot(ax, ldexp(ay, CM_SCALE_UP))), CM_SCALE_DOWN);
    } else {
        ax /= 8.;
        s = 2. * sqrt(ax + hypot(ax, ay / 8.));
    }
    d = ay / (2. * s);
    if (z.re >= 0.) {
        r.re = s;
        r.im = copysign(d, z.im);
    } else {
        r.re = d;
        r.im = copysign(s, z.im);
    }
    return r;
}

static pcx c_pow(pcx a, pcx b) {
    pcx r;
    double vabs, len, at, phase;
    if (b.re == 0. && b.im == 0.) {
        r.re = 1.;
        r.im = 0.;
    } else if (a.re == 0. && a.im == 0.) {
        if (isnan(b.re) || isnan(b.im)) {
            r.re = NAN;
            r.im = NAN;
        } else {
            r.re = 0.;
            r.im = 0.;
        }
    } else {
        vabs = hypot(a.re, a.im);
        len = pow(vabs, b.re);
        at = atan2(a.im, a.re);
        phase = at * b.re;
        if (b.im != 0.0) {
            len *= exp(-at * b.im);
            phase += b.im * log(vabs);
        }
        r.re = len * cos(phase);
        r.im = len * sin(phase);
    }
    return r;
}

// ---- ABI 胶水 ----
static double argf(const pyl_ApiV1 *api, pyl_vm *vm, int i) {
    int ok = 0;
    double d = api->as_float(vm, api->arg(vm, i), &ok);
    if (!ok)
        EXT_FAIL(api, vm, "_complex: numeric argument required");
    return d;
}

static pyl_value ret2(const pyl_ApiV1 *api, pyl_vm *vm, pcx v) {
    pyl_value lst = api->new_list_n(vm, 2);
    api->list_push(vm, lst, api->new_float(v.re));
    api->list_push(vm, lst, api->new_float(v.im));
    return lst;
}

static pyl_value f_abs(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pcx z;
    z.re = argf(api, vm, 0);
    z.im = argf(api, vm, 1);
    return api->new_float(c_abs(z));
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: unexpected C++ exception");
}

static pyl_value f_phase(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    double re = argf(api, vm, 0);
    double im = argf(api, vm, 1);
    return api->new_float(atan2(im, re));
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: unexpected C++ exception");
}

static pyl_value f_exp(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pcx z;
    z.re = argf(api, vm, 0);
    z.im = argf(api, vm, 1);
    return ret2(api, vm, c_exp(z));
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: unexpected C++ exception");
}

static pyl_value f_log(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pcx z;
    z.re = argf(api, vm, 0);
    z.im = argf(api, vm, 1);
    return ret2(api, vm, c_log(z));
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: unexpected C++ exception");
}

static pyl_value f_sqrt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pcx z;
    z.re = argf(api, vm, 0);
    z.im = argf(api, vm, 1);
    return ret2(api, vm, c_sqrt(z));
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: unexpected C++ exception");
}

static pyl_value f_pow(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pcx a, b;
    a.re = argf(api, vm, 0);
    a.im = argf(api, vm, 1);
    b.re = argf(api, vm, 2);
    b.im = argf(api, vm, 3);
    if (a.re == 0.0 && a.im == 0.0 && (b.re < 0.0 || (b.re == 0.0 && b.im != 0.0))) { // (0+0j) 的负实部或非零虚部幂：ZeroDivisionError
        api->raise_exception(vm, "builtins", "ZeroDivisionError", "0.0 to a negative or complex power");
        return PYL_UNDEF;
    }
    return ret2(api, vm, c_pow(a, b));
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: unexpected C++ exception");
}

// 可选 ABI 版本探测（宿主门：plugin <= host 放行）
extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__complex(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_complex");
    api->module_set(vm, m, "abs", api->new_function(vm, f_abs, NULL));
    api->module_set(vm, m, "phase", api->new_function(vm, f_phase, NULL));
    api->module_set(vm, m, "exp", api->new_function(vm, f_exp, NULL));
    api->module_set(vm, m, "log", api->new_function(vm, f_log, NULL));
    api->module_set(vm, m, "sqrt", api->new_function(vm, f_sqrt, NULL));
    api->module_set(vm, m, "pow", api->new_function(vm, f_pow, NULL));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF; // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_complex: out of memory");
} catch (...) {
    return api->raise(vm, "_complex: C++ exception escaped plugin entry");
}
