#pragma once

#include "../pyl.h"
#include "fiber_event.h"
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#define _write write
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace pyl {

void rt_fiber_green_mark_roots(VM &vm);
void re_free_prog(void *prog);

[[noreturn]] static inline void gc_registry_abort() {
    std::fprintf(stderr, "pylua: GC type registry dispatch failure\n");
    std::abort();
}
#define gc_registry_abort_forensic(...) gc_registry_abort()

#if defined(_MSC_VER)
#define PYL_GC_NOINLINE __declspec(noinline)
#else
#define PYL_GC_NOINLINE __attribute__((noinline))
#endif

static inline void gc_pf_free(VM &vm, void *p, GCObject *owner) {
    if (!p)
        return;
    (void)owner;
    vm.alloc_fn(vm.alloc_ud, p, 0, 0);
}

void *gc_arr_grow(VM &vm, void *arr, uint32_t cap, uint32_t *ncap_out, size_t elemsz, uint32_t seed);

static inline void gc_mark_value(VM &vm, Value *slot) {
    if (vm.gc.heap)
        vm.gc.heap->mark_value(slot);
}
template <class T> static inline void gc_mark_obj(VM &vm, T **slot) {
    if (!slot || !*slot)
        return;
    GCObject *o = reinterpret_cast<GCObject *>(*slot);
    if (vm.gc.heap)
        vm.gc.heap->mark_object_slot(&o);
    *slot = reinterpret_cast<T *>(o);
}
static inline void gc_mark_value(mm::SlotVisitor &v, Value *slot) { v.visit(slot); }
template <class T> static inline void gc_mark_obj(mm::SlotVisitor &v, T **slot) {
    if (!slot || !*slot)
        return;
    GCObject *o = reinterpret_cast<GCObject *>(*slot);
    v.visit(&o);
    *slot = reinterpret_cast<T *>(o);
}
static inline void mark_obj_gray(VM &vm, GCObject *o) {
    if (vm.gc.heap)
        vm.gc.heap->mark_object(o);
}

extern GcTraverseFn g_gc_trav[T_COUNT];
extern GcFreeFn g_gc_free[T_COUNT];
extern bool g_gc_has_payload[T_COUNT];

void gc_ensure_registry();
void gc_uid_erase(VM &vm, GCObject *o);
void gc_uid_move(VM &vm, GCObject *from, GCObject *to);
void gc_uid_clear(VM &vm);

// Traverse (gc_traverse.cpp)
void gc_trav_none(mm::Heap &, GCObject *, mm::SlotVisitor &);
void gc_trav_list(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_dict(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_tuple(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_proto(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_frame(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_monitor(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_function(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_native(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_file(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_bound(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_wrapper(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_slice(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_upval(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_type(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_instance(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_shape(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_module(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_coroutine(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_rescan_coroutines_minor(VM &vm);
void gc_shrink_suspended_stacks(VM &vm);
void gc_trav_iter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_natiter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_partial(mm::Heap &, GCObject *o, mm::SlotVisitor &v);
void gc_trav_deque(mm::Heap &, GCObject *o, mm::SlotVisitor &v);
void gc_trav_defaultdict(mm::Heap &, GCObject *o, mm::SlotVisitor &v);
void gc_trav_datetime(mm::Heap &, GCObject *o, mm::SlotVisitor &v);
void gc_trav_set(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_regex(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_decctx(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_dictview(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_mappingproxy(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_memview(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_rematch(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_super(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_mark_posts_cb(void *ud, Value *slot);
void gc_mark_abi_handles(VM &vm);
void gc_mark_roots(VM &vm, bool minor);
void gc_trav_lru(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_plugin(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_trav_weakref(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v);
void gc_dirty_visit_list(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk);
void gc_dirty_visit_dict(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk);
void gc_dirty_visit_instance(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk);

// Finalize (gc_finalize.cpp)
void gc_free_natiter(VM &, GCObject *o);
void gc_free_deque(VM &vm, GCObject *o);
void gc_free_stringio(VM &, GCObject *o);
void gc_free_bytesio(VM &, GCObject *o);
void gc_free_none(VM &, GCObject *);
void gc_free_list(VM &vm, GCObject *o);
void gc_free_dict(VM &vm, GCObject *o);
void gc_free_proto(VM &vm, GCObject *o);
void gc_free_monitor(VM &vm, GCObject *o);
void gc_free_coroutine(VM &vm, GCObject *o);
void gc_free_instance(VM &vm, GCObject *o);
void gc_free_shape(VM &vm, GCObject *o);
void gc_free_file(VM &, GCObject *o);
void gc_free_regex(VM &, GCObject *o);
void gc_free_decimal(VM &, GCObject *o);
void gc_free_bytearray(VM &vm, GCObject *o);
void gc_free_array(VM &vm, GCObject *o);
void gc_free_lru(VM &vm, GCObject *o);
void gc_free_memview(VM &vm, GCObject *o);
void gc_before_sweep(void *user, bool major);
void gc_free_shared(VM &, GCObject *o);
void gc_free_channel(VM &, GCObject *o);
void gc_free_thread(VM &, GCObject *o);
void gc_free_plugin(VM &vm, GCObject *o);
void gc_free_native(VM &, GCObject *o);
bool weak_pending_push(VM &vm, Value cb, Value ref);
void gc_drain_weak_callbacks(VM &vm);
void gc_drain_finalizers_outside_gc(VM &vm);
void gc_on_finalize(void *user, Value obj);
void gc_free_payload(VM &vm, GCObject *o);
void gc_free_all(VM &vm);

} // namespace pyl
