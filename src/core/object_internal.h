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

} // namespace pyl
