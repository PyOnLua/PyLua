#pragma once
// runtime_internal.h — src/runtime/rt_*.cpp 共享内部声明

#include "../nat_args.h"
#include "../pyl.h"
#include "cachestore_mod.h"
#include <algorithm>
#include <string>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define _open open
#define _fdopen(fd, m) fdopen(fd, m)
#define _O_CREAT O_CREAT
#define _O_EXCL O_EXCL
#define _O_RDWR O_RDWR
#define _O_WRONLY O_WRONLY
#define _O_BINARY 0
#define _O_TEXT 0
#define _S_IREAD S_IRUSR
#define _S_IWRITE S_IWUSR
#endif

namespace pyl {

#define NARGC(n, lo)                                                                                                   \
    do {                                                                                                               \
        if (nargs < (lo)) {                                                                                            \
            const char *fn_ = __func__;                                                                                \
            if (!strncmp(fn_, "n_", 2))                                                                                \
                fn_ += 2;                                                                                              \
            else if (!strncmp(fn_, "__th_", 5))                                                                        \
                fn_ += 5;                                                                                              \
            pyl_error(vm, EXC_TYPE, "%s() takes at least %d argument%s (%d given)", fn_, (lo), (lo) == 1 ? "" : "s",   \
                      nargs);                                                                                          \
        }                                                                                                              \
    } while (0)

inline Native *rt_reg_native(VM &vm, const char *name, NativeFn fn) {
    return pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), name, fn);
}

struct ScratchMem {
    alignas(8) char inline_buf[1024];
    StrBuf sb;
    bool heap = false;
    VM *vm_ = nullptr;
    void *get(VM &vm, size_t bytes) {
        vm_ = &vm;
        if (bytes <= sizeof(inline_buf))
            return inline_buf;
        sb.init();
        heap = true;
        sb.need(vm, (uint32_t)bytes);
        return sb.p;
    }
    void release(VM &vm) {
        if (!heap)
            return;
        sb.free_buf(vm);
        heap = false;
    }
    ~ScratchMem() {
        if (vm_)
            release(*vm_);
    }
};
inline constexpr int SCRATCH_MAX_N = 1 << 24;

void register_subclass(VM &vm, Type *b, Type *cls);
uint8_t type_layout_base(VM &vm, Type *t);
uint8_t type_payload_base(VM &vm, Type *t);
bool isinstance_impl(VM &vm, Value obj, Value cls);
bool cls_check_rec(VM &vm, Value x, Value cls, bool sub_mode, int depth);
Dict *caller_env(VM &vm);
Value n_create_class(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_object_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

void rt_reg_builtins(VM &vm);
void rt_reg_async_match(VM &vm);
void rt_reg_class(VM &vm);
void rt_init_object_attrs(VM &vm, Type *obj);
void rt_init_type_methods(VM &vm, Type *tp);

} // namespace pyl
