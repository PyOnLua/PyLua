// capi_core.cpp — global state, static ABI objects, refcounts/allocators,
// stub dispatch/logging, and generated export data.
#include "capi_internal.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

// ---- core type objects exported with exact CPython symbol names ----
#define CAPI_CORE_TYPE(n) extern "C" PyTypeObject n = {};
#include "capi_core_types.inc"
#undef CAPI_CORE_TYPE

// Stable ABI exports that our internal macro shadows.
#ifdef Py_TYPE
#undef Py_TYPE
#endif
extern "C" PyTypeObject *Py_TYPE(PyObject *ob) { return ob ? ob->ob_type : nullptr; }

extern "C" {
extern const unsigned char _Py_trampoline_func_start[16] = {};
extern const unsigned char _Py_trampoline_func_end[16] = {};
}

// ---- generic placeholder data/type symbols ----
#define CAPI_GENERIC_TYPE(n) extern "C" PyTypeObject n = {};
#define CAPI_GENERIC_DATA(n, sz) extern "C" alignas(16) unsigned char n[sz] = {};
#include "capi_data_generic.inc"
#undef CAPI_GENERIC_TYPE
#undef CAPI_GENERIC_DATA

extern "C" {
extern const unsigned long Py_Version = 0x030f03f0UL;

struct CapiStatic16 {
    PyObject ob;
    uint64_t pad;
};
struct CapiStatic32 {
    PyObject ob;
    uint64_t pad[3];
};
CapiStatic16 _Py_NoneStruct = {};
CapiStatic16 _Py_NotImplementedStruct = {};
CapiStatic16 _Py_EllipsisObject = {};
CapiStatic32 _Py_TrueStruct = {};
CapiStatic32 _Py_FalseStruct = {};
}

namespace capi {

Interp g;
std::unordered_map<PyObject *, ObjMeta> g_meta;
std::recursive_mutex g_meta_mu;

PyObject *py_none() { return reinterpret_cast<PyObject *>(&_Py_NoneStruct); }
PyObject *py_true() { return reinterpret_cast<PyObject *>(&_Py_TrueStruct); }
PyObject *py_false() { return reinterpret_cast<PyObject *>(&_Py_FalseStruct); }
PyObject *py_notimpl() { return reinterpret_cast<PyObject *>(&_Py_NotImplementedStruct); }
PyObject *py_ellipsis() { return reinterpret_cast<PyObject *>(&_Py_EllipsisObject); }

static void init_type(PyTypeObject *t, const char *name, size_t basicsize, size_t itemsize, unsigned long flags) {
    auto *h = reinterpret_cast<PyVarObject *>(t);
    reinterpret_cast<PyObject *>(&h->ob_base)->ob_refcnt_full = CAPI_STATIC_IMMORTAL_INIT;
    h->ob_base.ob_type = &PyType_Type;
    h->ob_size = 0;
    t->tp_name = name;
    t->tp_basicsize = (Py_ssize_t)basicsize;
    t->tp_itemsize = (Py_ssize_t)itemsize;
    t->tp_flags = flags;
    t->tp_dealloc = reinterpret_cast<void *>(&capi_tp_dealloc_entry);
}

static void init_singleton(PyObject *o, PyTypeObject *tp) {
    o->ob_refcnt_full = CAPI_STATIC_IMMORTAL_INIT;
    o->ob_type = tp;
}

void capi_static_init() {
    static std::once_flag once;
    std::call_once(once, []() {
    init_type(&PyType_Type, "type", 944, 0, 0x80804c00UL);
    reinterpret_cast<PyObject *>(&PyType_Type)->ob_type = &PyType_Type;
    init_type(&PyBaseObject_Type, "object", 16, 0, 0x1400UL);
    init_type(&PyLong_Type, "int", 24, 0, 0x1400400UL);
    init_type(&PyBool_Type, "bool", 24, 0, 0UL);
    init_type(&PyFloat_Type, "float", 24, 0, 0x400400UL);
    init_type(&PyUnicode_Type, "str", 64, 0, 0x10400400UL);
    init_type(&PyBytes_Type, "bytes", 33, 1, 0x8400400UL);
    init_type(&PyByteArray_Type, "bytearray", 56, 0, 0UL);
    init_type(&PyList_Type, "list", 40, 0, 0x2404420UL);
    init_type(&PyTuple_Type, "tuple", 32, 8, 0x4404420UL);
    init_type(&PyDict_Type, "dict", 48, 0, 0x20404440UL);
    init_type(&PyModule_Type, "module", 104, 0, 0x4400UL);
    init_type(&PyModuleDef_Type, "module", 0, 0, 0UL);
    init_type(&PyCFunction_Type, "builtin_function_or_method", 56, 0, 0x4800UL);
    init_type(&PyMethod_Type, "method", 48, 0, 0UL);
    init_type(&PyMethodDescr_Type, "method_descriptor", 0, 0, 0UL);
    init_type(&_PyNone_Type, "NoneType", 16, 0, 0UL);
    init_type(&PyEllipsis_Type, "ellipsis", 16, 0, 0UL);
    init_type(&_PyNotImplemented_Type, "NotImplementedType", 16, 0, 0UL);
    init_type(&PyCapsule_Type, "PyCapsule", 16, 0, 0UL);
    init_type(&PySlice_Type, "slice", 0, 0, 0UL);
    init_type(&PyRange_Type, "range", 0, 0, 0UL);
    init_type(&PyFunction_Type, "function", 0, 0, 0UL);
    init_type(&PyProperty_Type, "property", 0, 0, 0UL);
    init_type(&PyStaticMethod_Type, "staticmethod", 0, 0, 0UL);
    init_type(&PyClassMethod_Type, "classmethod", 0, 0, 0UL);
    init_type(&PyMemoryView_Type, "memoryview", 0, 0, 0UL);
    init_type(&PyCell_Type, "cell", 0, 0, 0UL);
    init_type(&PyCode_Type, "code", 0, 0, 0UL);
    init_type(&PyFrame_Type, "frame", 0, 0, 0UL);
    init_type(&PyTraceBack_Type, "traceback", 0, 0, 0UL);
    init_type(&PyGen_Type, "generator", 0, 0, 0UL);
    init_type(&PyCoro_Type, "coroutine", 0, 0, 0UL);
    init_type(&PyAsyncGen_Type, "async_generator", 0, 0, 0UL);
    init_type(&PySet_Type, "set", 0, 0, 0UL);
    init_type(&PyFrozenSet_Type, "frozenset", 0, 0, 0UL);
    init_type(&PyMemberDescr_Type, "member_descriptor", 0, 0, 0UL);
    init_type(&PyGetSetDescr_Type, "getset_descriptor", 0, 0, 0UL);
    init_type(&PyWrapperDescr_Type, "wrapper_descriptor", 0, 0, 0UL);
    init_type(&PyClassMethodDescr_Type, "classmethod_descriptor", 0, 0, 0UL);
    init_type(&PyCMethod_Type, "builtin_function_or_method", 56, 0, 0x4800UL);
    init_type(&PySeqIter_Type, "iterator", 0, 0, 0UL);
    init_type(&PyCallIter_Type, "callable_iterator", 0, 0, 0UL);
    init_type(&PyZip_Type, "zip", 0, 0, 0UL);
    init_type(&PyReversed_Type, "reversed", 0, 0, 0UL);
    init_type(&PyMap_Type, "map", 0, 0, 0UL);
    init_type(&PyFilter_Type, "filter", 0, 0, 0UL);
    init_type(&PySuper_Type, "super", 0, 0, 0UL);

    init_singleton(py_none(), &_PyNone_Type);
    init_singleton(py_true(), &PyBool_Type);
    init_singleton(py_false(), &PyBool_Type);
    init_singleton(py_notimpl(), &_PyNotImplemented_Type);
    init_singleton(py_ellipsis(), &PyEllipsis_Type);

    capi_errors_init();
    });
}

ObjMeta *meta_of(PyObject *o) {
    if (!o)
        return nullptr;
    std::lock_guard<std::recursive_mutex> lk(g_meta_mu);
    auto it = g_meta.find(o);
    return it == g_meta.end() ? nullptr : &it->second;
}
ObjMeta &ensure_meta(PyObject *o) {
    std::lock_guard<std::recursive_mutex> lk(g_meta_mu);
    return g_meta[o];
}
void erase_meta(PyObject *o) {
    std::lock_guard<std::recursive_mutex> lk(g_meta_mu);
    g_meta.erase(o);
}
bool is_immortal_obj(PyObject *o) {
    if (!o)
        return false;
    if ((int32_t)o->ob_refcnt < 0)
        return true;
    if (o->ob_type == &PyType_Type && !(((PyTypeObject *)o)->tp_flags & Py_TPFLAGS_HEAPTYPE))
        return true;
    return false;
}
bool is_our_object(PyObject *o) {
    if (!o)
        return false;
    if (is_immortal_obj(o))
        return false;
    return meta_of(o) != nullptr;
}

Value value_from_handle(pyl_value h) {
    if (!g.vm)
        return VAL_NONE;
    return pyl::abi_handle_get(*g.vm, h);
}
pyl_value bind_value(Value v) {
    if (!g.vm)
        return (pyl_value)v;
    return pyl::abi_handle_perm(*g.vm, v);
}
void release_handle(pyl_value h) {
    if (!g.vm)
        return;
    pyl::abi_handle_release(*g.vm, h);
}

void capi_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

void capi_stub_hit(const char *name) {
    static std::mutex m;
    static std::unordered_set<std::string> seen;
    static const int mode = []() {
        const char *e = getenv("PYLUA_CAPI_STUB_LOG");
        if (e && e[0] == '0' && e[1] == 0)
            return 0;
        if (e && e[0] == '2' && e[1] == 0)
            return 2;
        return 1;
    }();
    if (mode == 0)
        return;
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(m);
        first = seen.insert(name).second;
    }
    if (first)
        capi_log("[pylua-capi] unimplemented: %s (first call, returning placeholder)\n", name);
    else if (mode == 2)
        capi_log("[pylua-capi] unimplemented: %s (placeholder)\n", name);
}

} // namespace capi

// ---- generated placeholder stubs ----
#define CAPI_STUB_FUNC(n)                                                                                              \
    extern "C" uintptr_t n() {                                                                                         \
        capi::capi_stub_hit(#n);                                                                                       \
        return 0;                                                                                                      \
    }
#include "capi_stubs.inc"
#undef CAPI_STUB_FUNC

// ---- memory ----
extern "C" {
void *PyMem_Malloc(size_t n) { return malloc(n); }
void *PyMem_Calloc(size_t nelem, size_t elsize) { return calloc(nelem, elsize); }
void *PyMem_Realloc(void *p, size_t n) { return realloc(p, n); }
void PyMem_Free(void *p) { free(p); }
void *PyMem_RawMalloc(size_t n) { return malloc(n); }
void *PyMem_RawCalloc(size_t nelem, size_t elsize) { return calloc(nelem, elsize); }
void *PyMem_RawRealloc(void *p, size_t n) { return realloc(p, n); }
void PyMem_RawFree(void *p) { free(p); }
void *PyObject_Malloc(size_t n) { return malloc(n); }
void *PyObject_Calloc(size_t nelem, size_t elsize) { return calloc(nelem, elsize); }
void *PyObject_Realloc(void *p, size_t n) { return realloc(p, n); }
void PyObject_Free(void *p) { free(p); }
}

// ---- refcounts ----
extern "C" {
void Py_IncRef(PyObject *o) {
    if (!o || capi::is_immortal_obj(o))
        return;
    __atomic_add_fetch(&o->ob_refcnt, 1u, __ATOMIC_RELAXED);
}
void Py_DecRef(PyObject *o) {
    if (!o || capi::is_immortal_obj(o))
        return;
    if (__atomic_sub_fetch(&o->ob_refcnt, 1u, __ATOMIC_ACQ_REL) == 0)
        _Py_Dealloc(o);
}
void _Py_IncRef(PyObject *o) { Py_IncRef(o); }
void _Py_DecRef(PyObject *o) { Py_DecRef(o); }
PyObject *Py_NewRef(PyObject *o) {
    Py_IncRef(o);
    return o;
}
PyObject *Py_XNewRef(PyObject *o) {
    if (o)
        Py_IncRef(o);
    return o;
}
Py_ssize_t Py_REFCNT(PyObject *o) { return o ? (Py_ssize_t)o->ob_refcnt : 0; }
void _Py_SetRefcnt(PyObject *o, Py_ssize_t refcnt) {
    if (!o || capi::is_immortal_obj(o))
        return;
    o->ob_refcnt = (uint32_t)refcnt;
}
void _Py_NewReference(PyObject *o) {
    if (!o)
        return;
    o->ob_refcnt = 1;
    o->ob_overflow = 0;
    o->ob_flags = 0;
}
void _Py_NewReferenceNoTotal(PyObject *o) { _Py_NewReference(o); }
void _Py_Dealloc(PyObject *o) { capi::capi_dealloc_object(o); }
int Py_Is(PyObject *x, PyObject *y) { return x == y; }
}
