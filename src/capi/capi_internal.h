// capi_internal.h — internal declarations for the CPython binary-compat shim.
#pragma once
#include "capi_abi.h"
#include "host/pylua_api.h"
#include <cstdarg>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// Common PyLua names exposed at file scope for the internal implementation.
using pyl::Value;
using pyl::Dict;
using pyl::Str;
using pyl::Module;
using pyl::List;
using pyl::Tuple;
using pyl::Native;
using pyl::Proto;
using pyl::Entry;
using pyl::GCObject;
using pyl::VM;
using pyl::Handle;
using pyl::VAL_NONE;
using pyl::VAL_TRUE;
using pyl::VAL_FALSE;
using pyl::VAL_UNDEF;

namespace capi {

using pyl::Value;
using pyl::VM;
using ::pyl_value;

enum CapiKind : uint8_t {
    CK_OTHER = 0,
    CK_NONE,
    CK_BOOL,
    CK_LONG,
    CK_FLOAT,
    CK_UNICODE,
    CK_BYTES,
    CK_BYTEARRAY,
    CK_LIST,
    CK_TUPLE,
    CK_DICT,
    CK_SET,
    CK_CODE,
    CK_MODULE,
    CK_FUNCTION,
    CK_TYPE,
    CK_CAPSULE,
};

struct ObjMeta {
    CapiKind kind = CK_OTHER;
    pyl_value handle = 0; // persistent handle token (or immediate Value for scalars)
    bool has_handle = false;
    bool in_live = false;
    std::vector<std::pair<PyObject *, PyObject *>> dict_entries; // strong refs (CK_DICT)
    std::string type_name; // stable storage for CK_TYPE tp_name
    // capsule
    void *cap_ptr = nullptr;
    std::string cap_name;
    bool cap_has_name = false;
    void (*cap_dtor)(PyObject *) = nullptr;
    void *cap_ctx = nullptr;
    // module
    PyModuleDef *moddef = nullptr;
    std::string mod_name;
    std::string mod_file;
    void *module_state = nullptr;
    PyObject *mod_dict_cache = nullptr;
    // C function / module def lifetime (module init callback)
    void *cfunc_data = nullptr;
    // unicode non-ASCII utf8 cache (free on dealloc)
    char *unicode_utf8_buf = nullptr;
    // custom C type bridge
    PyTypeObject *c_type = nullptr;
};

struct InittabEnt {
    std::string name;
    PyObject *(*initfunc)(void);
};

struct Interp {
    std::unique_ptr<pylua::Engine> engine;
    VM *vm = nullptr;
    bool initialized = false;
    std::recursive_mutex lock;
    std::vector<void (*)()> atexit_funcs;
    std::vector<InittabEnt> inittab;
    std::vector<PyObject *> live_containers;
    // current exception state (owned refs)
    PyObject *err_type = nullptr;
    PyObject *err_value = nullptr;
    PyObject *err_tb = nullptr;
    bool threads_initialized = false;
    std::wstring progname;
    std::wstring pythonhome;
    std::vector<std::wstring> argv_store;
    std::string path_override;
    PyThreadState *dummy_tstate = reinterpret_cast<PyThreadState *>(0x10);
    // borrowed ref caches (cleared in Py_FinalizeEx)
    PyObject *sys_modules_dict = nullptr;
    PyObject *builtins_dict = nullptr;
    std::unordered_map<std::string, PyObject *> sys_obj_cache;
};

extern Interp g;
extern std::unordered_map<PyObject *, ObjMeta> g_meta;
extern std::recursive_mutex g_meta_mu;

// static state/init
void capi_static_init();
void capi_errors_init();
void init_exc_type(PyTypeObject *t, const char *name);
void err_assign(PyObject *type, PyObject *value, PyObject *tb);
PyObject *py_none();
PyObject *py_true();
PyObject *py_false();
PyObject *py_notimpl();
PyObject *py_ellipsis();

// metadata helpers
ObjMeta *meta_of(PyObject *o);
ObjMeta &ensure_meta(PyObject *o);
void erase_meta(PyObject *o);
bool is_immortal_obj(PyObject *o);
bool is_our_object(PyObject *o);

// protection/error helpers (capi_errors.cpp)
void set_pyerr_type_msg(PyObject *type, const char *msg);
void set_pyerr_msg(const char *msg);
void set_pyerr_text(const std::string &type_name, const std::string &msg);
void set_pyerr_no_memory();
void set_pyerr_from_exc(VM &vm, Value exc);
void set_pyerr_from_type_name(const char *type_name, const char *msg);
void clear_pyerr();
PyObject *exc_type_by_name(const char *name);
PyObject *pyexc_from_kind(VM &vm, Value exc);
PyObject *new_exception_type(const char *name, const char *doc);
std::string format_python_va(const char *format, va_list ap);
void ensure_inittab_loaded();
void clear_module_cache();
PyObject *build_value_va_pub(const char *format, va_list ap);
pyl::ExcKind exc_kind_for_pyexc(PyObject *type);
void throw_pyerr_as_pylua(VM &vm);

// object bridge (capi_objects.cpp)
Value value_from_handle(pyl_value h);
pyl_value bind_value(Value v);
void release_handle(pyl_value h);
PyObject *value_to_pyobject(VM &vm, Value v);
Value pyobject_to_value(VM &vm, PyObject *o, bool *ok);
PyObject *pyobject_new_raw(PyTypeObject *tp, CapiKind kind);
PyObject *pyobject_new_value(VM &vm, Value v);
void capi_dealloc_object(PyObject *o);
void capi_tp_dealloc_entry(PyObject *o);
void register_live(PyObject *o);
void unregister_live(PyObject *o);
void sync_list_from_value(PyObject *o);
void sync_list_to_value(PyObject *o);
void sync_dict_from_value(PyObject *o);
void sync_dict_to_value(PyObject *o);
void refresh_live_containers();
bool pyobject_to_value_safe(PyObject *o, Value *out); // pyobject_to_value with PyErr on failure
bool value_matches(PyObject *o, Value v);
PyObject *make_unicode_pyobj(VM &vm, Value v);
PyObject *make_bytes_pyobj(VM &vm, Value v);
PyObject *make_long_pyobj(VM &vm, Value v);
PyObject *make_list_pyobj(VM &vm, Value v);
PyObject *make_tuple_pyobj(VM &vm, Value v);
PyObject *make_dict_pyobj(VM &vm, Value v);
PyObject *make_generic_pyobj(VM &vm, Value v, PyTypeObject *tp, CapiKind kind);

// custom C type bridge (capi_type.cpp)
void clear_capi_types();
Value custom_type_to_pylua(VM &vm, PyTypeObject *tp);
Value custom_obj_to_pylua(VM &vm, PyObject *o);
PyObject *pylua_to_custom_obj(Value v);

// stub logging (capi_core.cpp)
void capi_stub_hit(const char *name);
void capi_log(const char *fmt, ...);

// protection template helpers
template <class Fn> auto capi_guard_ret(VM &vm, Fn &&fn, decltype(fn()) errval) -> decltype(fn()) {
    pylua::Engine::HostLandGuard lg(vm);
    try {
        auto r = fn();
        vm.err_pending = 0;
        return r;
    } catch (const pyl::PylThrown &) {
        lg.recover();
        Value exc = vm.err;
        vm.err_pending = 0;
        pyl::Root<Value> pin(pyl::RootLocalTag{}, vm, exc);
        set_pyerr_from_exc(vm, exc);
        return errval;
    } catch (const std::bad_alloc &) {
        lg.recover();
        vm.err_pending = 0;
        set_pyerr_no_memory();
        return errval;
    } catch (...) {
        lg.recover();
        vm.err_pending = 0;
        set_pyerr_msg("SystemError: internal C++ exception");
        return errval;
    }
}

template <class Fn> bool capi_guard_bool(VM &vm, Fn &&fn, bool errval = false) {
    pylua::Engine::HostLandGuard lg(vm);
    try {
        bool r = fn();
        vm.err_pending = 0;
        return r;
    } catch (const pyl::PylThrown &) {
        lg.recover();
        Value exc = vm.err;
        vm.err_pending = 0;
        pyl::Root<Value> pin(pyl::RootLocalTag{}, vm, exc);
        set_pyerr_from_exc(vm, exc);
        return errval;
    } catch (const std::bad_alloc &) {
        lg.recover();
        vm.err_pending = 0;
        set_pyerr_no_memory();
        return errval;
    } catch (...) {
        lg.recover();
        vm.err_pending = 0;
        set_pyerr_msg("SystemError: internal C++ exception");
        return errval;
    }
}

}

using capi::ObjMeta;

