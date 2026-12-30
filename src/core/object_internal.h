#pragma once
// object_internal.h — src/core/obj_*.cpp 共享内部声明

#include "../pyl.h"
#include "strfind.h"
#include "thread_shared.h"
#include <vector>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#define _write write
#endif

namespace pyl {

inline bool dunder_name(const Str *n, uint32_t minlen) {
    uint32_t need = minlen < 2 ? 2 : minlen;
    return n->len >= need && n->data[0] == '_' && n->data[1] == '_' && n->data[n->len - 1] == '_' &&
           n->data[n->len - 2] == '_';
}

inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

inline constexpr uint32_t DICT_TOMB = 0xFFFFFFFF;
inline constexpr const char *MAPPINGPROXY_RO_MSG = "'mappingproxy' object does not support item assignment";

inline bool v_is_mappingproxy(Value v) { return v_is_ptr(v) && v_ptr(v)->tt == T_MAPPINGPROXY; }
inline Value mp_unwrap(Value v) { return v_is_mappingproxy(v) ? v_ptrv(((MappingProxy *)v_ptr(v))->d) : v; }

bool v_is_num(Value v);
uint32_t utf8_decode(const char *p, const char *end, uint32_t *adv);
uint64_t range_count(Range *r);
void inst_slots_reserve(VM &vm, Instance *in, uint32_t need);
uint64_t hash_plain(VM &vm, Value v);

MemView *mv_of(Value v);
const uint8_t *mv_elem_ptr(VM &vm, MemView *m, int64_t idx, int dim);
ptrdiff_t mv_dim_offset(VM &vm, MemView *m, int64_t idx, int dim);
uint32_t mv_hash_bytes(MemView *m);
bool mv_is_ellipsis(VM &vm, Value key);
bool mv_getset(VM &vm, MemView *m, Str *name, Value *out);
void mv_setitem_pack(VM &vm, Value mv_val, ptrdiff_t off, Value v);

void list_grow(VM &vm, List *l, uint32_t nc);
bool mv_eq_impl(VM &vm, Handle<MemView> hx, Handle<MemView> hy);
bool mv_eq_buffer(VM &vm, Handle<MemView> hx, Value other);
bool bytes_content_eq(Value a, Value b);
int bytes_content_cmp(Value a, Value b);

bool type_getset_attr(VM &vm, Type *t, Str *name, Value *out);
bool type_is_static(VM &vm, Type *t);

bool exact_truthy_fast(VM &vm, Value v, bool *out);
bool exact_len_fast(VM &vm, Value v, uint64_t *out);
Value str_getitem_index(VM &vm, Str *s, int64_t idx);
bool exact_getitem_fast(VM &vm, Value obj, Value key, Value *out);
bool exact_setitem_fast(VM &vm, Value obj, Value key, Value v);
bool exact_delitem_fast(VM &vm, Value obj, Value key);
Value payload_for_order(VM &vm, Value v, bool sets);

void slice_bounds(VM &vm, int64_t len, Handle<Slice> hs, int64_t *out_lo, int64_t *out_hi, int64_t *out_st);
uint32_t slice_count(int64_t lo, int64_t hi, int64_t st);
Value slice_container(VM &vm, Value obj, Slice *sl);
void list_assign_slice(VM &vm, List *l, Slice *sl, Value val);
void list_del_slice(VM &vm, List *l, Slice *sl);
void bytearray_assign_slice(VM &vm, Value selfv, Handle<Slice> hsl, Value val);
void bytearray_del_slice(VM &vm, Value selfv, Slice *sl);

Value type_find_attr_owner(VM &vm, Type *t, Str *name, Type **owner);
Value bind_method(VM &vm, Value self, Value func);
bool try_call_swallows(VM &vm, Value f, Value *args, uint32_t nargs, uint32_t n_kinds, const ExcKind *kinds, Value *out);
int descr_get_call(VM &vm, Value descr, Value obj, Value objtype, Value *out, Value *exc);
void descr_set_call(VM &vm, Value descr, Value obj, Value v);
void descr_del_call_fn(VM &vm, Value descr, Value fn, Value obj);
void descr_del_call(VM &vm, Value descr, Value obj);
int meta_data_descr_get(VM &vm, Type *t, Value obj, Str *name, Value *out, Value *exc);
bool attrs_name_traceback(const Str *n);
bool attrs_name_dict(const Str *n);
bool func_slot_attr(VM &vm, Str *name);
Value module_annotations(VM &vm, Module *m);
bool descr_readonly_field(VM &vm, uint8_t pk, Str *name);
PrimKind prim_kind(VM &vm, Value v);
bool descr_field_get(VM &vm, Value obj, Str *name, Value *out);
int descr_instance_get(VM &vm, Value obj, Str *name, Value cv, Value *out, bool swallow_attr, bool use_getattr);
bool descr_class_get(VM &vm, Value cv, Value obj, Value objtype, Value *out);
bool builtin_clsdict_lookup(VM &vm, PrimKind k, Str *name, Value *raw);
Value builtin_clsdict_resolve(VM &vm, PrimKind k, Value obj, Value cv);
bool inst_attr_get(VM &vm, Handle<Instance> hin, Str *name, Value *out);
Value super_getattr(VM &vm, Handle<Super> hsp, Str *name);

} // namespace pyl
