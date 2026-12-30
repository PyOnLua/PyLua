// jit_compile.cpp — 架构无关 IR 编译管线驱动（loop / bridge）

#include "jit_ir.h"

namespace pyl {
namespace jit {

bool jit_ir_compile_loop(VM &vm, Proto *p, Value *sample_base, uint32_t H, uint32_t B, JitPublishFn publish,
                         void *pub_ud, JitCompiledOut *out) {
    IRFunc fn;
    if (!jit_ir_build_loop(vm, p, sample_base, H, B, &fn))
        return false;
    jit_ir_optimize(fn);
    RegAllocResult ra;
    jit_ir_regalloc(fn, &ra);
#if defined(__aarch64__) || defined(_M_ARM64)
    return jit_ir_emit_arm64(vm, fn, ra, publish, pub_ud, out);
#elif defined(__x86_64__) || defined(_M_X64)
    return jit_ir_emit_x64(vm, fn, ra, publish, pub_ud, out);
#else
    (void)vm;
    (void)publish;
    (void)pub_ud;
    (void)out;
    return false;
#endif
}

bool jit_ir_compile_bridge(VM &vm, Proto *p, Value *sample_base, uint32_t start_pc, uint32_t H, uint32_t B,
                           JitPublishFn publish, void *pub_ud, JitCompiledOut *out) {
    IRFunc fn;
    if (!jit_ir_build_bridge(vm, p, sample_base, start_pc, H, B, &fn))
        return false;
    jit_ir_optimize(fn);
    RegAllocResult ra;
    jit_ir_regalloc(fn, &ra);
#if defined(__aarch64__) || defined(_M_ARM64)
    return jit_ir_emit_arm64(vm, fn, ra, publish, pub_ud, out);
#elif defined(__x86_64__) || defined(_M_X64)
    return jit_ir_emit_x64(vm, fn, ra, publish, pub_ud, out);
#else
    (void)vm;
    (void)publish;
    (void)pub_ud;
    (void)out;
    return false;
#endif
}


} // namespace jit
} // namespace pyl
