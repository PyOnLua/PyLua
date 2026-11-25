// ============================================================================
// decimal 内部共享层（core/decimal.cpp 与 runtime/decimal_mod.cpp 共用；勿外泄）
// ============================================================================
#pragma once
#include <cstdint>
#include <string>

#include "../pyl.h"

// 🔴 相对路径引入（勿经 -I）：libmpdec 目录含内部头 io.h，进全局 include 路径会
// 遮蔽 CRT <io.h>（同名互撞——2026-11-24 实证：gc.cpp _write 编译失败）
extern "C" {
#include "../../third_party/libmpdec/mpdecimal.h"
}

namespace pyl {

// 信号序（vm.dec_exc 下标；decimal.pyl _use_exceptions 按此传参）
enum : int {
  DEC_S_CLAMPED = 0, DEC_S_INVALID, DEC_S_DIVBYZERO, DEC_S_INEXACT,
  DEC_S_ROUNDED, DEC_S_SUBNORMAL, DEC_S_OVERFLOW, DEC_S_UNDERFLOW, DEC_S_FLOATOP,
};
extern const uint32_t kSigBits[9];  // FloatOperation=0（CPython 层信号，libmpdec 无位）
extern const int kSigDictOrder[9];  // flags/traps 字典键序（CPython SignalDict 显示序）

uint32_t dec_map_status(uint32_t status);          // subcode → InvalidOperation 归并
[[noreturn]] void dec_raise(VM& vm, int idx);      // args=([cls],)；未注册回落内建
void dec_signal_check(VM& vm, DecCtx* c, uint32_t status);  // c=nullptr → 当前 ctx
mpd_context_t dec_mpdctx(DecCtx* c);              // 标量字段 → 栈上 mpd ctx
DecCtx* dec_ctx_alloc(VM& vm);                    // 默认 preset + flags/traps 字典
void dec_ctx_build_sets(VM& vm, DecCtx* c);       // 全九键（类已注册时）
void dec_ctx_default_traps(VM& vm, DecCtx* c);    // {InvalidOperation,DivByZero,Overflow}
Value dec_wrap(VM& vm, mpd_t* owned);             // mpd 所有权 → GC 值（构造窗纪律）
mpd_t* dec_mpd_new_checked(VM& vm);               // mpd_qnew + OOM raise
Value dec_from_cstr_exact(VM& vm, const char* s); // 精确串（语法错 ValueError）
Value dec_from_double_exact(VM& vm, double f);    // frexp+bigint 精确展开
Value dec_abs(VM& vm, Value a);
Value dec_divmod(VM& vm, Value a, Value b);       // (q, r) Python 符号语义

// sci 串解析：[-]digits[.digits][E±exp] / 特值
struct DecParsed { bool neg; bool special; int spec; std::string digits; int64_t exp10; };
DecParsed dec_parse_sci(const char* s);  // spec: 0 有限 1 Inf 2 qNaN 3 sNaN
std::string dec_sci_str_ctx(VM& vm, mpd_t* d, bool eng);  // capitals 归一（E 恒大写）

inline mpd_t* dec_ptr(Value v) { return (mpd_t*)((Decimal*)v_ptr(v))->d; }  // notneedpin
inline DecCtx* dec_as_ctx(Value v) { return (DecCtx*)v_ptr(v); }  // notneedpin
// bool/int/Int64/BigInt → Decimal（exact；非整数型 TypeError）
Value dec_operand_or_null(VM& vm, Value v);  // 返回值须入调用方作用域根（RootScope::slot）
void  dec_ctx_after_register(VM& vm);  // _use_exceptions 补建当前 ctx 的 flags/traps 键

}  // namespace pyl
