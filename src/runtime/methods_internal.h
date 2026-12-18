#pragma once
// methods_internal.h — src/runtime/methods_*.cpp 共享内部声明

#include "../core/strfind.h"
#include "../nat_args.h"
#include "../pyl.h"
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#define _fileno fileno
#define _isatty isatty
#endif

namespace pyl {

inline Str *methods_as_str(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s: expected str, got '%s'", who, pyl_type_name(vm, v));
    return (Str *)v_ptr(v);
}
inline List *methods_as_list(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "%s: expected list, got '%s'", who, pyl_type_name(vm, v));
    return (List *)v_ptr(v);
}
inline Dict *methods_as_dict(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "%s: expected dict, got '%s'", who, pyl_type_name(vm, v));
    return (Dict *)v_ptr(v);
}

void reg_static_native(VM &vm, Type *t, const char *name, NativeFn fn);

Bytes *mv_to_bytes_flat(VM &vm, MemView *m, bool fortran);
void str_no_kw(VM &vm, Handle<Dict> kw, const char *who);
void str_noargs(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, const char *who);

Value m_str_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_str_translate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_str_maketrans(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_str_byte_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_str_enable_side_table(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_slice_indices(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ba_append(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ba_extend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

void methods_reg_str(VM &vm);
void methods_reg_seq(VM &vm);
void methods_reg_map_set(VM &vm);
void methods_reg_bytes_io(VM &vm);

} // namespace pyl
