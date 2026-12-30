// vm_jit_internal.h — vm_jit_bridge.cpp 与 vm_jit_template.cpp 共享内部声明
#pragma once
#include "vm_internal.h"
#include "../jit/jit_ir.h"
#if defined(__x86_64__) || defined(_M_X64)
#include "../jit/jit_x64_asm.h"
#endif
#include <atomic>
#include <cstdint>
#include <vector>

namespace pyl {
extern "C" int pyl_jit_backedge_due(VM *vm);
extern "C" void pyl_jit_write_barrier_chunk(VM *vm, GCObject *holder, uint32_t chunk, Value v);
namespace vm_jit_detail {

#if defined(__x86_64__) || defined(_M_X64)
using jit::JitCtx;
struct JitSlab {
    uint8_t *base = nullptr;
    size_t cap = 0;
    size_t used = 0;
    std::atomic<uint32_t> live{0};
};

struct GuardExit {
    uint32_t bail_pc = 0;
    uint32_t fail_count = 0;
    uint8_t *code = nullptr;
    size_t code_size = 0;
    JitSlab *slab = nullptr;
    bool dead = false;
};

struct ProtoJit {
    uint32_t entry_pc = 0;
    uint32_t end_pc = 0;      // 区域右端（exclusive）
    uint32_t backedge_pc = 0; // 完整循环的回边 JMP 下标；前缀模式为 0xFFFFFFFF
    bool full_loop = false;
    uint8_t *code = nullptr;
    size_t code_size = 0;
    JitSlab *slab = nullptr;
    uint32_t dep_type_epoch = 0;
    uint32_t dep_builtins_epoch = 0;
    uint32_t dep_young_epoch = 0;
    uint16_t dep_addr_epoch = 0;
    bool uses_type_epoch = false;
    bool uses_builtins_epoch = false;
    bool uses_young_ic = false;
    bool uses_old_ic = false;
    GuardExit *exits = nullptr;
    uint32_t num_exits = 0;
};


constexpr int kMaxLoopsPerProto = 8;

struct LoopSlot {
    uint32_t entry_pc = 0;
    uint32_t backedge_pc = 0;
    uint32_t hot = 0; // bit31 = 永久放弃该循环
    uint8_t bail_streak = 0;
    uint8_t recompile_n = 0;
    ProtoJit *jit = nullptr;
};



bool jit_enabled();
bool jit_debug();
uint8_t *alloc_exec_rw(size_t sz);
bool finalize_exec_rx(void *p, size_t sz);
void free_exec(void *p, size_t sz);
void arena_release(JitSlab *s);
uint8_t *arena_publish(const uint8_t *src, size_t sz, JitSlab **out_slab);
uint8_t *jit_arena_publish_cb(void *, const uint8_t *src, size_t sz, void **out_slab);
ProtoJit *compile_template_loop(VM &vm, Proto *p, Value *sample_base, uint32_t H, uint32_t B);
#endif

} // namespace vm_jit_detail
} // namespace pyl
