// capi_errors.cpp — PyExc_* data symbols, exception type objects, PyErr_* state
// and PyLua exception conversion helpers.
#include "capi_internal.h"
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

// PyExc_* exported pointer variables (global scope; C linkage).
#define CAPI_EXC_DATA(n) extern "C" PyObject *n = nullptr;
#include "capi_exc_data.inc"
#undef CAPI_EXC_DATA

namespace capi {

static PyTypeObject g_exc_types[128];
struct ExcEnt {
    const char *full;
    const char *short_name;
    PyObject **slot;
};
static ExcEnt g_exc_ents[] = {
#define CAPI_EXC_DATA(n) {#n, (#n) + 6, &::n},
#include "capi_exc_data.inc"
#undef CAPI_EXC_DATA
};
static std::unordered_map<std::string, PyObject *> g_exc_by_name;
static std::vector<PyTypeObject *> g_dyn_exc_types;
static std::string g_last_exc_text; // fallback message when VM unavailable

void init_exc_type(PyTypeObject *t, const char *name) {
    std::memset(t, 0, sizeof(*t));
    PyObject *ob = reinterpret_cast<PyObject *>(t);
    ob->ob_refcnt_full = CAPI_STATIC_IMMORTAL_INIT;
    ob->ob_type = &PyType_Type;
    reinterpret_cast<PyVarObject *>(t)->ob_size = 0;
    t->tp_name = name;
    t->tp_basicsize = 0;
    t->tp_flags = Py_TPFLAGS_BASE_EXC_SUBCLASS | Py_TPFLAGS_READY | Py_TPFLAGS_BASETYPE;
    t->tp_dealloc = reinterpret_cast<void *>(&capi_tp_dealloc_entry);
}

void capi_errors_init() {
    static bool done = false;
    if (done)
        return;
    done = true;
    size_t n = sizeof(g_exc_ents) / sizeof(g_exc_ents[0]);
    for (size_t i = 0; i < n; ++i) {
        init_exc_type(&g_exc_types[i], g_exc_ents[i].short_name);
        *g_exc_ents[i].slot = reinterpret_cast<PyObject *>(&g_exc_types[i]);
    }
    // builtin aliases
    if (::PyExc_OSError) {
        ::PyExc_IOError = ::PyExc_OSError;
        ::PyExc_EnvironmentError = ::PyExc_OSError;
    }
    for (size_t i = 0; i < n; ++i) {
        PyObject *t = *g_exc_ents[i].slot;
        if (t)
            g_exc_by_name[g_exc_ents[i].short_name] = t;
    }
    if (::PyExc_OSError) {
        g_exc_by_name["IOError"] = ::PyExc_OSError;
        g_exc_by_name["EnvironmentError"] = ::PyExc_OSError;
    }
    if (::PyExc_RuntimeError)
        g_exc_by_name["RuntimeError"] = ::PyExc_RuntimeError;

    auto set_base = [](PyObject *child, PyObject *parent) {
        if (child && parent)
            reinterpret_cast<PyTypeObject *>(child)->tp_base = reinterpret_cast<PyTypeObject *>(parent);
    };
    set_base(::PyExc_Exception, ::PyExc_BaseException);
    set_base(::PyExc_KeyboardInterrupt, ::PyExc_BaseException);
    set_base(::PyExc_SystemExit, ::PyExc_BaseException);
    set_base(::PyExc_GeneratorExit, ::PyExc_BaseException);

    set_base(::PyExc_ArithmeticError, ::PyExc_Exception);
    set_base(::PyExc_ZeroDivisionError, ::PyExc_ArithmeticError);
    set_base(::PyExc_OverflowError, ::PyExc_ArithmeticError);
    set_base(::PyExc_FloatingPointError, ::PyExc_ArithmeticError);

    set_base(::PyExc_LookupError, ::PyExc_Exception);
    set_base(::PyExc_IndexError, ::PyExc_LookupError);
    set_base(::PyExc_KeyError, ::PyExc_LookupError);

    set_base(::PyExc_ValueError, ::PyExc_Exception);
    set_base(::PyExc_UnicodeError, ::PyExc_ValueError);
    set_base(::PyExc_UnicodeDecodeError, ::PyExc_UnicodeError);
    set_base(::PyExc_UnicodeEncodeError, ::PyExc_UnicodeError);
    set_base(::PyExc_UnicodeTranslateError, ::PyExc_UnicodeError);

    set_base(::PyExc_OSError, ::PyExc_Exception);
    set_base(::PyExc_FileNotFoundError, ::PyExc_OSError);
    set_base(::PyExc_FileExistsError, ::PyExc_OSError);
    set_base(::PyExc_PermissionError, ::PyExc_OSError);
    set_base(::PyExc_IsADirectoryError, ::PyExc_OSError);
    set_base(::PyExc_NotADirectoryError, ::PyExc_OSError);
    set_base(::PyExc_TimeoutError, ::PyExc_OSError);
    set_base(::PyExc_ConnectionError, ::PyExc_OSError);
    set_base(::PyExc_BrokenPipeError, ::PyExc_ConnectionError);
    set_base(::PyExc_ConnectionResetError, ::PyExc_ConnectionError);
    set_base(::PyExc_ConnectionRefusedError, ::PyExc_ConnectionError);

    set_base(::PyExc_RuntimeError, ::PyExc_Exception);
    set_base(::PyExc_NotImplementedError, ::PyExc_RuntimeError);
    set_base(::PyExc_RecursionError, ::PyExc_RuntimeError);
    set_base(::PyExc_ImportError, ::PyExc_Exception);
    set_base(::PyExc_ModuleNotFoundError, ::PyExc_ImportError);
    set_base(::PyExc_NameError, ::PyExc_Exception);
    set_base(::PyExc_UnboundLocalError, ::PyExc_NameError);
    set_base(::PyExc_SyntaxError, ::PyExc_Exception);
    set_base(::PyExc_IndentationError, ::PyExc_SyntaxError);
    set_base(::PyExc_TabError, ::PyExc_IndentationError);
    set_base(::PyExc_TypeError, ::PyExc_Exception);
    set_base(::PyExc_AttributeError, ::PyExc_Exception);
    set_base(::PyExc_EOFError, ::PyExc_Exception);
    set_base(::PyExc_MemoryError, ::PyExc_Exception);
    set_base(::PyExc_SystemError, ::PyExc_Exception);
    set_base(::PyExc_AssertionError, ::PyExc_Exception);
    set_base(::PyExc_StopIteration, ::PyExc_Exception);
    set_base(::PyExc_StopAsyncIteration, ::PyExc_Exception);
    set_base(::PyExc_BufferError, ::PyExc_Exception);
    set_base(::PyExc_Warning, ::PyExc_Exception);
    set_base(::PyExc_UserWarning, ::PyExc_Warning);
    set_base(::PyExc_DeprecationWarning, ::PyExc_Warning);
    set_base(::PyExc_RuntimeWarning, ::PyExc_Warning);
    set_base(::PyExc_FutureWarning, ::PyExc_Warning);
    set_base(::PyExc_ResourceWarning, ::PyExc_Warning);
}

PyObject *exc_type_by_name(const char *name) {
    if (!name)
        return ::PyExc_RuntimeError;
    auto it = g_exc_by_name.find(name);
    if (it != g_exc_by_name.end())
        return it->second;
    return ::PyExc_RuntimeError;
}

static void err_clear_internal() {
    PyObject *t = capi::g.err_type;
    PyObject *v = capi::g.err_value;
    PyObject *tb = capi::g.err_tb;
    capi::g.err_type = capi::g.err_value = capi::g.err_tb = nullptr;
    if (t)
        Py_DecRef(t);
    if (v)
        Py_DecRef(v);
    if (tb)
        Py_DecRef(tb);
}

void clear_pyerr() { err_clear_internal(); }

void err_assign(PyObject *type, PyObject *value, PyObject *tb) {
    err_clear_internal();
    capi::g.err_type = type;
    capi::g.err_value = value;
    capi::g.err_tb = tb;
}

void set_pyerr_type_msg(PyObject *type, const char *msg) {
    if (!type)
        type = ::PyExc_SystemError ? ::PyExc_SystemError : ::PyExc_RuntimeError;
    PyObject *v = nullptr;
    if (msg) {
        if (g.vm) {
            v = PyUnicode_FromString(msg);
            if (!v) {
                // Creating the error value failed: keep type only.
            }
        } else {
            g_last_exc_text = msg;
        }
    }
    Py_IncRef(type);
    err_assign(type, v, nullptr);
}

void set_pyerr_text(const std::string &type_name, const std::string &msg) {
    PyObject *t = exc_type_by_name(type_name.c_str());
    set_pyerr_type_msg(t, msg.c_str());
}

void set_pyerr_msg(const char *msg) {
    PyObject *t = ::PyExc_RuntimeError ? ::PyExc_RuntimeError : ::PyExc_SystemError;
    set_pyerr_type_msg(t, msg ? msg : "error");
}

void set_pyerr_no_memory() {
    PyObject *t = ::PyExc_MemoryError ? ::PyExc_MemoryError : ::PyExc_RuntimeError;
    set_pyerr_type_msg(t, "out of memory");
}

void set_pyerr_from_type_name(const char *type_name, const char *msg) {
    set_pyerr_text(type_name ? type_name : "RuntimeError", msg ? msg : "");
}

PyObject *pyexc_from_kind(VM &vm, Value exc) {
    std::string tn;
    if (pyl::v_is_ptr(exc) && pyl::v_ptr(exc)->tt == pyl::T_INSTANCE) {
        auto *in = (pyl::Instance *)pyl::v_ptr(exc);
        if (in->type && in->type->name)
            tn.assign(in->type->name->data, in->type->name->len);
    }
    if (tn.empty()) {
        const char *n = pyl::pyl_type_name(vm, exc);
        if (n)
            tn = n;
    }
    return exc_type_by_name(tn.c_str());
}

void set_pyerr_from_exc(VM &vm, Value exc) {
    std::string text;
    if (g.engine) {
        try {
            text = g.engine->exc_text(vm, exc);
        } catch (...) {
            text.clear();
        }
    }
    std::string tn, msg;
    size_t pos = text.find(": ");
    if (pos != std::string::npos) {
        tn = text.substr(0, pos);
        msg = text.substr(pos + 2);
    } else if (!text.empty()) {
        tn = text;
    } else {
        tn = "RuntimeError";
        msg = "Python error";
    }
    PyObject *t = exc_type_by_name(tn.c_str());
    set_pyerr_type_msg(t, msg.c_str());
}

pyl::ExcKind exc_kind_for_pyexc(PyObject *type) {
    if (!type)
        return pyl::EXC_RUNTIME;
    if (type == ::PyExc_TypeError) return pyl::EXC_TYPE;
    if (type == ::PyExc_ValueError) return pyl::EXC_VALUE;
    if (type == ::PyExc_NameError) return pyl::EXC_NAME;
    if (type == ::PyExc_AttributeError) return pyl::EXC_ATTRIBUTE;
    if (type == ::PyExc_KeyError) return pyl::EXC_KEY;
    if (type == ::PyExc_IndexError) return pyl::EXC_INDEX;
    if (type == ::PyExc_ZeroDivisionError) return pyl::EXC_ZERODIV;
    if (type == ::PyExc_OverflowError) return pyl::EXC_OVERFLOW;
    if (type == ::PyExc_ArithmeticError) return pyl::EXC_ARITH;
    if (type == ::PyExc_StopIteration) return pyl::EXC_STOPITER;
    if (type == ::PyExc_AssertionError) return pyl::EXC_ASSERT;
    if (type == ::PyExc_OSError) return pyl::EXC_IO;
    if (type == ::PyExc_ImportError) return pyl::EXC_IMPORT;
    if (type == ::PyExc_LookupError) return pyl::EXC_LOOKUP;
    if (type == ::PyExc_MemoryError) return pyl::EXC_MEMORY;
    if (type == ::PyExc_NotImplementedError) return pyl::EXC_NOT_IMPL;
    if (type == ::PyExc_BufferError) return pyl::EXC_BUFFER;
    if (type == ::PyExc_FileNotFoundError) return pyl::EXC_FILENOTFOUND;
    if (type == ::PyExc_FileExistsError) return pyl::EXC_FILEEXISTS;
    if (type == ::PyExc_PermissionError) return pyl::EXC_PERMISSION;
    if (type == ::PyExc_TimeoutError) return pyl::EXC_TIMEOUT;
    if (type == ::PyExc_EOFError) return pyl::EXC_EOF;
    if (type == ::PyExc_SystemExit) return pyl::EXC_SYSTEMEXIT;
    if (type == ::PyExc_RecursionError) return pyl::EXC_RECURSION;
    if (type == ::PyExc_KeyboardInterrupt) return pyl::EXC_KEYBOARDINT;
    return pyl::EXC_RUNTIME;
}

void throw_pyerr_as_pylua(VM &vm) {
    PyObject *t = g.err_type;
    const char *tname = "RuntimeError";
    if (t && t->ob_type == &PyType_Type && ((PyTypeObject *)t)->tp_name)
        tname = ((PyTypeObject *)t)->tp_name;
    std::string msg;
    if (g.err_value && g.err_value != py_none()) {
        PyObject *s = PyObject_Str(g.err_value);
        if (s) {
            if (Py_TYPE(s) == &PyUnicode_Type) {
                const char *u = PyUnicode_AsUTF8(s);
                if (u)
                    msg = u;
            }
            Py_DecRef(s);
        }
    }
    pyl::ExcKind kind = exc_kind_for_pyexc(t);
    clear_pyerr();
    if (msg.empty())
        pyl::pyl_error(vm, kind, "%s", tname);
    else
        pyl::pyl_error(vm, kind, "%s", msg.c_str());
}

PyObject *new_exception_type(const char *name, const char *doc) {
    capi_static_init();
    if (!name)
        name = "exceptions.CustomError";
    auto *t = new PyTypeObject();
    static std::deque<std::string> g_dyn_strings;
    g_dyn_strings.emplace_back(name);
    const char *name_copy = g_dyn_strings.back().c_str();
    const char *doc_copy = nullptr;
    if (doc) {
        g_dyn_strings.emplace_back(doc);
        doc_copy = g_dyn_strings.back().c_str();
    }
    init_exc_type(t, name_copy);
    t->tp_doc = doc_copy;
    g_dyn_exc_types.push_back(t);
    PyObject *r = (PyObject *)t;
    Py_IncRef(r);
    return r;
}

} // namespace capi

// ---- C API exception functions ----
extern "C" {
PyObject *PyErr_Occurred(void) {
    if (!capi::g.err_type && !capi::g.err_value)
        return nullptr;
    if (capi::g.err_type)
        return capi::g.err_type;
    return capi::g.err_value ? (PyObject *)Py_TYPE(capi::g.err_value) : nullptr;
}

void PyErr_SetString(PyObject *type, const char *message) {
    capi::capi_static_init();
    capi::set_pyerr_type_msg(type, message ? message : "");
}

void PyErr_SetObject(PyObject *type, PyObject *value) {
    capi::capi_static_init();
    if (!type) {
        capi::clear_pyerr();
        return;
    }
    // If type is an exception instance, normalize to (class, instance).
    if (type->ob_type != &PyType_Type) {
        PyObject *inst = type;
        PyObject *cls = (PyObject *)Py_TYPE(inst);
        Py_IncRef(cls);
        Py_IncRef(inst);
        capi::err_assign(cls, inst, nullptr);
        return;
    }
    Py_IncRef(type);
    if (value)
        Py_IncRef(value);
    else {
        value = capi::py_none();
        Py_IncRef(value);
    }
    capi::err_assign(type, value, nullptr);
}

void PyErr_SetNone(PyObject *type) {
    capi::capi_static_init();
    if (!type)
        return;
    Py_IncRef(type);
    PyObject *v = capi::py_none();
    Py_IncRef(v);
    capi::err_assign(type, v, nullptr);
}

void PyErr_FormatV(PyObject *type, const char *format, va_list vargs) {
    if (!format) {
        PyErr_SetString(type, "");
        return;
    }
    std::string msg = capi::format_python_va(format, vargs);
    PyErr_SetString(type, msg.c_str());
}

void PyErr_Format(PyObject *type, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    PyErr_FormatV(type, format, ap);
    va_end(ap);
}

void PyErr_Clear(void) { capi::clear_pyerr(); }

void PyErr_Fetch(PyObject **ptype, PyObject **pvalue, PyObject **ptraceback) {
    if (ptype)
        *ptype = capi::g.err_type;
    if (pvalue)
        *pvalue = capi::g.err_value;
    if (ptraceback)
        *ptraceback = capi::g.err_tb;
    capi::g.err_type = capi::g.err_value = capi::g.err_tb = nullptr;
}

void PyErr_Restore(PyObject *type, PyObject *value, PyObject *traceback) {
    // steals references
    capi::clear_pyerr();
    capi::g.err_type = type;
    capi::g.err_value = value;
    capi::g.err_tb = traceback;
}

void PyErr_PrintEx(int set_sys_last_vars) {
    (void)set_sys_last_vars;
    if (!capi::g.err_type && !capi::g.err_value)
        return;
    const char *tname = "Exception";
    if (capi::g.err_type && capi::g.err_type->ob_type == &PyType_Type && ((PyTypeObject *)capi::g.err_type)->tp_name)
        tname = ((PyTypeObject *)capi::g.err_type)->tp_name;
    else if (capi::g.err_value && Py_TYPE(capi::g.err_value) && Py_TYPE(capi::g.err_value)->tp_name)
        tname = Py_TYPE(capi::g.err_value)->tp_name;
    std::string msg;
    if (capi::g.err_value) {
        PyObject *s = PyObject_Str(capi::g.err_value);
        if (s) {
            if (Py_TYPE(s) == &PyUnicode_Type) {
                const char *u = PyUnicode_AsUTF8(s);
                if (u)
                    msg = u;
            }
            Py_DecRef(s);
        }
    }
    fprintf(stderr, "%s: %s\n", tname, msg.c_str());
    fflush(stderr);
    capi::clear_pyerr();
}

void PyErr_Print(void) { PyErr_PrintEx(1); }

int PyErr_GivenExceptionMatches(PyObject *given, PyObject *exc) {
    if (!given || !exc)
        return 0;
    if (given == exc)
        return 1;
    if (given->ob_type == &PyType_Type) {
        PyTypeObject *g = (PyTypeObject *)given;
        if (g->tp_base && PyErr_GivenExceptionMatches((PyObject *)g->tp_base, exc))
            return 1;
    } else if (given->ob_type && PyErr_GivenExceptionMatches((PyObject *)given->ob_type, exc)) {
        return 1;
    }
    if (exc == ::PyExc_BaseException)
        return 1;
    if (exc == ::PyExc_Exception)
        return given != ::PyExc_BaseException && given != ::PyExc_KeyboardInterrupt &&
               given != ::PyExc_SystemExit && given != ::PyExc_GeneratorExit;
    return 0;
}

int PyErr_ExceptionMatches(PyObject *exc) {
    if (!exc)
        return 0;
    PyObject *cur = PyErr_Occurred();
    if (!cur)
        return 0;
    return PyErr_GivenExceptionMatches(cur, exc);
}

PyObject *PyErr_NewExceptionWithDoc(const char *name, const char *doc, PyObject *base, PyObject *dict) {
    (void)base;
    (void)dict;
    return capi::new_exception_type(name, doc);
}
PyObject *PyErr_NewException(const char *name, PyObject *base, PyObject *dict) {
    return PyErr_NewExceptionWithDoc(name, nullptr, base, dict);
}

PyObject *PyErr_NoMemory(void) {
    capi::set_pyerr_no_memory();
    return nullptr;
}

void PyErr_BadArgument(void) { PyErr_SetString(::PyExc_TypeError, "bad argument"); }
void PyErr_BadInternalCall(void) { PyErr_SetString(::PyExc_SystemError, "bad internal call"); }

PyObject *PyErr_GetRaisedException(void) {
    PyObject *v = capi::g.err_value;
    if (!v)
        v = capi::g.err_type;
    if (v)
        Py_IncRef(v);
    capi::clear_pyerr();
    return v;
}

void PyErr_SetRaisedException(PyObject *exc) {
    capi::clear_pyerr();
    if (!exc)
        return;
    PyObject *t = (exc->ob_type == &PyType_Type) ? exc : (PyObject *)Py_TYPE(exc);
    Py_IncRef(t);
    Py_IncRef(exc);
    capi::g.err_type = t;
    capi::g.err_value = exc;
    capi::g.err_tb = nullptr;
}

PyObject *PyErr_SetFromErrnoWithFilenameObject(PyObject *exc, PyObject *filenameObject) {
    int e = errno;
    const char *msg = strerror(e);
    const char *fn = filenameObject ? PyUnicode_AsUTF8(filenameObject) : nullptr;
    if (!exc)
        exc = ::PyExc_OSError;
    if (exc == ::PyExc_OSError) {
        if (e == ENOENT)
            exc = ::PyExc_FileNotFoundError ? ::PyExc_FileNotFoundError : exc;
        else if (e == EEXIST)
            exc = ::PyExc_FileExistsError ? ::PyExc_FileExistsError : exc;
        else if (e == EACCES || e == EPERM)
            exc = ::PyExc_PermissionError ? ::PyExc_PermissionError : exc;
        else if (e == EISDIR)
            exc = ::PyExc_IsADirectoryError ? ::PyExc_IsADirectoryError : exc;
        else if (e == ENOTDIR)
            exc = ::PyExc_NotADirectoryError ? ::PyExc_NotADirectoryError : exc;
    }
    if (fn && *fn)
        PyErr_Format(exc, "[Errno %d] %s: '%s'", e, msg ? msg : "error", fn);
    else
        PyErr_Format(exc, "[Errno %d] %s", e, msg ? msg : "error");
    return nullptr;
}

PyObject *PyErr_SetFromErrnoWithFilename(PyObject *exc, const char *filename) {
    PyObject *fn = filename ? PyUnicode_FromString(filename) : nullptr;
    PyObject *r = PyErr_SetFromErrnoWithFilenameObject(exc, fn);
    if (fn)
        Py_DecRef(fn);
    return r;
}

PyObject *PyErr_SetFromErrno(PyObject *exc) {
    return PyErr_SetFromErrnoWithFilenameObject(exc, nullptr);
}

void PyErr_NormalizeException(PyObject **exc, PyObject **val, PyObject **tb) {
    (void)tb;
    if (!exc || !*exc)
        return;
    if (val && !*val) {
        *val = PyUnicode_FromString("");
    }
}

void PyErr_WriteUnraisable(PyObject *obj) {
    if (obj) {
        PyObject *r = PyObject_Repr(obj);
        const char *rs = r ? PyUnicode_AsUTF8(r) : nullptr;
        fprintf(stderr, "Exception ignored in: %s\n", rs ? rs : "<object>");
        if (r)
            Py_DecRef(r);
    } else {
        fprintf(stderr, "Exception ignored in: <unknown>\n");
    }
    PyErr_PrintEx(0);
}
}
