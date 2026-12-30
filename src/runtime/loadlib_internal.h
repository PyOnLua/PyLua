#pragma once

#include "../pyl.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace pyl {

extern const char *g_test_newobj_fail_type;

struct ExtFn {
    void *fn;
    void *user;
};

struct ExtStateNode {
    const void *key;
    void *state;
    void (*free_fn)(void *);
    ExtStateNode *next;
};

static inline VM &as_vm(pyl_vm *v) { return *(VM *)(void *)v; }

static inline Value hval(VM &vm, pyl_value h) {
    try {
        return abi_handle_get(vm, h);
    } catch (...) {
        if (!vm.err_pending && v_is_ptr(vm.mem_err))
            pyl_set_pending_error(vm, vm.mem_err);
        return VAL_NONE;
    }
}

static inline pyl_value hret(VM &vm, Value v) {
    try {
        return abi_handle_temp(vm, v);
    } catch (...) {
        if (!vm.err_pending && v_is_ptr(vm.mem_err))
            pyl_set_pending_error(vm, vm.mem_err);
        return PYL_UNDEF;
    }
}

struct ExtSelfGuard {
    VM &vm;
    Value save_v;
    Root<Value> pin;
    explicit ExtSelfGuard(VM &v)
        : vm(v), save_v(v.ext_self ? v_ptrv(v.ext_self) : VAL_NONE), pin(RootLocalTag{}, v, save_v) {}
    ~ExtSelfGuard() { vm.ext_self = v_is_ptr(pin.get()) ? (PluginObj *)v_ptr(pin.get()) : nullptr; }
    ExtSelfGuard(const ExtSelfGuard &) = delete;
    ExtSelfGuard &operator=(const ExtSelfGuard &) = delete;
};

struct AbiSlotGuard {
    VM &vm;
    Coroutine *co0;
    Frame *ci0;
    uint32_t top0, roots0, pause0, localpin0, mon_cb0;
    bool active = true;
    explicit AbiSlotGuard(VM &v)
        : vm(v), co0(v.co), ci0(v.co->ci), top0(v.co->vs.top), roots0(v.co->roots_n), pause0(v.pause_n),
          localpin0(pyl_addr_root_depth(v)), mon_cb0(v.mon ? v.mon->in_cb_mask : 0) {}
    ~AbiSlotGuard() = default;
    AbiSlotGuard(const AbiSlotGuard &) = delete;
    AbiSlotGuard &operator=(const AbiSlotGuard &) = delete;
    void land() noexcept {
        if (!active)
            return;
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        pyl_land_recover(vm, co0, ci0, top0, roots0, pause0, localpin0);
        active = false;
    }
};

Native *make_ext_native(VM &vm, void *fn, void *user, const char *name);
void extfn_free(void *p);
using ProtFn = Value (*)(VM &, const Value *);
pyl_value prot_call(VM &vm, ProtFn thunk, const Value *a, int n, int *rc);
Value t_truth(VM &vm, const Value *a);
Value t_len(VM &vm, const Value *a);
Value t_getattr(VM &vm, const Value *a);
Value t_getitem(VM &vm, const Value *a);
Value t_setattr(VM &vm, const Value *a);
Value t_setitem(VM &vm, const Value *a);
Value t_getiter(VM &vm, const Value *a);
Value t_iternext(VM &vm, const Value *a);

pyl_value x_arg(pyl_vm *v, int i);
int x_nargs(pyl_vm *v);
pyl_value x_kwarg(pyl_vm *v, const char *name);
int x_typeof(pyl_vm *v, pyl_value val);
int x_truth(pyl_vm *v, pyl_value val, int *err);
pyl_value api_ret(VM &vm, Value v);
void abi_oom_pending(VM &vm);
void abi_slot_error(VM &vm, ExcKind kind, const char *msg);
pyl_value x_new_int(pyl_vm *v, int64_t i);
pyl_value x_new_int_u64(pyl_vm *v, uint64_t u);
uint64_t x_as_int_u64(pyl_vm *v, pyl_value val, int *ok);
pyl_value x_new_float(double d);
pyl_value x_new_str(pyl_vm *v, const char *s, size_t n);
pyl_value x_new_bytes(pyl_vm *v, const void *p, size_t n);
pyl_value x_new_list(pyl_vm *v);
pyl_value x_new_dict(pyl_vm *v);
pyl_value x_new_module(pyl_vm *v, const char *name);
pyl_value x_new_function(pyl_vm *v, pyl_cfun_t fn, void *user);
pyl_value x_new_object(pyl_vm *v, const pyl_obj_hooks *hooks, void *self);
pyl_value x_new_tuple(pyl_vm *v, const pyl_value *items, uint32_t n);
pyl_value x_new_set(pyl_vm *v, const pyl_value *items, uint32_t n, int frozen);
pyl_value x_new_exception(pyl_vm *v, const char *module, const char *cls, const char *msg, int *err);
void x_barrier(pyl_vm *v, pyl_value val);
pyl_value x_getiter(pyl_vm *v, pyl_value val, int *err);
int x_iternext(pyl_vm *v, pyl_value it, pyl_value *out, int *err);
int x_aio_watch(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags);
int x_aio_watch_cb(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags,
                          pyl_cfun_t fn, void *user);
int x_aio_unwatch(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token);
int x_aio_wake(void *h);
void x_aio_wake_ref(void *h);
void x_aio_wake_unref(void *h);
int x_aio_post(void *h, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags);
int x_aio_running(pyl_vm *v);
void x_gc_poll(pyl_vm *v);
pyl_value x_self_value(pyl_vm *v);
pyl_value x_find_global(pyl_vm *v, const char *module, const char *name, int *err);
pyl_value x_pcall_kw(pyl_vm *v, pyl_value fn, const pyl_value *args, int n, pyl_value kwdict, int *err);
pyl_value x_kwargs(pyl_vm *v);
Value t_repr(VM &vm, const Value *a);
pyl_value x_repr_value(pyl_vm *v, pyl_value val, int *err);
int x_isinstance(pyl_vm *v, pyl_value val, pyl_value cls, int *err);
int x_plugin_self(pyl_vm *v, pyl_value val, const pyl_obj_hooks *hooks, void **out);
pyl_value x_handle_retain(pyl_vm *v, pyl_value h);
int x_handle_retain_slot(pyl_vm *v, pyl_value *slot);
void x_handle_release(pyl_vm *v, pyl_value h);
int x_handle_same(pyl_vm *v, pyl_value a, pyl_value b);
uint64_t x_handle_identity(pyl_vm *v, pyl_value h);
size_t x_str_copy(pyl_vm *v, pyl_value val, char *dst, size_t cap);
size_t x_bytes_copy(pyl_vm *v, pyl_value val, void *dst, size_t cap);
int x_list_push(pyl_vm *v, pyl_value l, pyl_value val);
int x_dict_set(pyl_vm *v, pyl_value d, pyl_value k, pyl_value val);
int x_module_set(pyl_vm *v, pyl_value m, const char *name, pyl_value val);
int x_setattr(pyl_vm *v, pyl_value obj, const char *name, pyl_value val, int *err);
int x_setitem(pyl_vm *v, pyl_value obj, pyl_value key, pyl_value val, int *err);
int64_t x_as_int(pyl_vm *v, pyl_value val, int *ok);
double x_as_float(pyl_vm *v, pyl_value val, int *ok);
int64_t x_len(pyl_vm *v, pyl_value val, int *err);
int64_t x_byte_len(pyl_vm *v, pyl_value val, int *err);
pyl_value x_getattr(pyl_vm *v, pyl_value obj, const char *name, int *err);
pyl_value x_getitem(pyl_vm *v, pyl_value obj, pyl_value key, int *err);
pyl_value x_pcall(pyl_vm *v, pyl_value fn, const pyl_value *args, int n, int *err);
void x_pcall_native_adapter(VM &vm, void *ud);
const char *x_str_data(pyl_vm *v, pyl_value val, size_t *n);
const void *x_bytes_data(pyl_vm *v, pyl_value val, size_t *n);
void *x_vm_state_get(pyl_vm *v, const void *key);
void *x_aio_warm(pyl_vm *v);
const char *x_type_name(pyl_vm *v, pyl_value val);
int x_pcall_native(pyl_vm *v, int (*fn)(pyl_vm *, void *), void *ud, pyl_value *err);
pyl_value x_raise(pyl_vm *v, const char *fmt, ...);
pyl_value x_raise_value(pyl_vm *v, pyl_value exc);
int x_pending(pyl_vm *v);
pyl_value x_raise_exception(pyl_vm *v, const char *module, const char *cls, const char *msg);
int x_vm_state_set(pyl_vm *v, const void *key, void *state, void (*free_fn)(void *));

} // namespace pyl
