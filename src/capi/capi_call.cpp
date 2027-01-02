// capi_call.cpp — PyObject_Call* / PyEval_Call* entry points.
#include "capi_internal.h"
#include <cstdarg>
#include <vector>

namespace capi {

static PyObject *call_impl(PyObject *callable, PyObject *args, PyObject *kwargs) {
    if (!g.vm)
        return nullptr;
    VM &vm = *g.vm;
    auto guard = [&]() -> PyObject * {
        if (!callable) {
            set_pyerr_msg("TypeError: NULL callable");
            return nullptr;
        }
        bool ok = false;
        Value fv = pyobject_to_value(vm, callable, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pf(vm, fv);
        pyl::RootScope scope(vm);
        std::vector<pyl::RootScope::Slot> arg_slots;
        if (args && args != py_none()) {
            if (args->ob_type != &PyTuple_Type) {
                set_pyerr_msg("TypeError: argument list must be a tuple");
                return nullptr;
            }
            auto *t = (CapiExtTuple *)args;
            arg_slots.reserve((size_t)t->ob_base.ob_size);
            for (Py_ssize_t i = 0; i < t->ob_base.ob_size; ++i) {
                PyObject *it = t->ob_item[i];
                if (!it) {
                    arg_slots.push_back(scope.slot(VAL_NONE));
                    continue;
                }
                bool iok = false;
                Value iv = pyobject_to_value(vm, it, &iok);
                if (!iok)
                    return nullptr;
                arg_slots.push_back(scope.slot(iv));
            }
        }
        pyl::Root<Dict> rkw(vm, nullptr);
        if (kwargs && kwargs != py_none()) {
            if (kwargs->ob_type != &PyDict_Type) {
                set_pyerr_msg("TypeError: keyword arguments must be a dict");
                return nullptr;
            }
            bool kok = false;
            Value kv = pyobject_to_value(vm, kwargs, &kok);
            if (!kok)
                return nullptr;
            if (!pyl::v_is_ptr(kv) || pyl::v_ptr(kv)->tt != pyl::T_DICT) {
                set_pyerr_msg("TypeError: keyword arguments must be a dict");
                return nullptr;
            }
            rkw.set(kv);
        }
        std::vector<Value> argvals;
        argvals.reserve(arg_slots.size());
        for (const auto &sl : arg_slots)
            argvals.push_back(scope.get(sl));
        Value out = VAL_NONE;
        int rc = pyl::pyl_call_status(vm, pf.get(), argvals.empty() ? nullptr : argvals.data(),
                                      (uint32_t)argvals.size(), rkw.handle(), &out);
        refresh_live_containers();
        if (rc != 0) {
            pyl::Root<Value> pe(vm, out);
            set_pyerr_from_exc(vm, pe.get());
            return nullptr;
        }
        pyl::Root<Value> po(vm, out);
        return value_to_pyobject(vm, po.get());
    };
    return capi_guard_ret(vm, guard, (PyObject *)nullptr);
}

static PyObject *call_with_built_args(PyObject *callable, const char *format, va_list ap) {
    PyObject *argst = nullptr;
    PyObject *wrapper = nullptr;
    if (format && format[0]) {
        argst = build_value_va_pub(format, ap);
        if (!argst) {
            if (PyErr_Occurred())
                return nullptr;
            return call_impl(callable, nullptr, nullptr);
        }
        if (argst->ob_type != &PyTuple_Type) {
            // Build tuple using public helper through PyTuple_New/SetItem
            PyObject *t = PyTuple_New(1);
            if (!t) {
                Py_DecRef(argst);
                return nullptr;
            }
            auto *to = (CapiExtTuple *)t;
            to->ob_item[0] = argst; // steal the single argument ref
            argst = t;
        }
    }
    PyObject *r = call_impl(callable, argst, nullptr);
    if (argst)
        Py_DecRef(argst);
    return r;
}

} // namespace capi

extern "C" {

PyObject *PyObject_Call(PyObject *callable, PyObject *args, PyObject *kwargs) {
    return capi::call_impl(callable, args, kwargs);
}
PyObject *PyObject_CallObject(PyObject *callable, PyObject *args) {
    return capi::call_impl(callable, args, nullptr);
}
PyObject *PyObject_CallNoArgs(PyObject *callable) { return capi::call_impl(callable, nullptr, nullptr); }
PyObject *PyObject_CallOneArg(PyObject *callable, PyObject *arg) {
    if (!arg) {
        capi::set_pyerr_msg("TypeError: NULL argument");
        return nullptr;
    }
    PyObject *t = PyTuple_New(1);
    if (!t)
        return nullptr;
    Py_IncRef(arg);
    ((CapiExtTuple *)t)->ob_item[0] = arg;
    PyObject *r = capi::call_impl(callable, t, nullptr);
    Py_DecRef(t);
    return r;
}
PyObject *PyObject_CallFunction(PyObject *callable, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    PyObject *r = capi::call_with_built_args(callable, format, ap);
    va_end(ap);
    return r;
}
PyObject *PyObject_CallFunctionObjArgs(PyObject *callable, ...) {
    std::vector<PyObject *> items;
    va_list ap;
    va_start(ap, callable);
    for (;;) {
        PyObject *o = va_arg(ap, PyObject *);
        if (!o)
            break;
        items.push_back(o);
    }
    va_end(ap);
    PyObject *t = PyTuple_New((Py_ssize_t)items.size());
    if (!t)
        return nullptr;
    auto *to = (CapiExtTuple *)t;
    for (size_t i = 0; i < items.size(); ++i) {
        Py_IncRef(items[i]);
        to->ob_item[i] = items[i];
    }
    PyObject *r = capi::call_impl(callable, t, nullptr);
    Py_DecRef(t);
    return r;
}
PyObject *PyObject_CallMethod(PyObject *obj, const char *name, const char *format, ...) {
    if (!obj || !name) {
        capi::set_pyerr_msg("TypeError: invalid call method arguments");
        return nullptr;
    }
    PyObject *fn = PyObject_GetAttrString(obj, name);
    if (!fn)
        return nullptr;
    va_list ap;
    va_start(ap, format);
    PyObject *r = capi::call_with_built_args(fn, format, ap);
    va_end(ap);
    Py_DecRef(fn);
    return r;
}
PyObject *PyObject_CallMethodObjArgs(PyObject *obj, PyObject *name, ...) {
    if (!obj || !name) {
        capi::set_pyerr_msg("TypeError: invalid call method arguments");
        return nullptr;
    }
    PyObject *fn = PyObject_GetAttr(obj, name);
    if (!fn)
        return nullptr;
    std::vector<PyObject *> items;
    va_list ap;
    va_start(ap, name);
    for (;;) {
        PyObject *o = va_arg(ap, PyObject *);
        if (!o)
            break;
        items.push_back(o);
    }
    va_end(ap);
    PyObject *t = PyTuple_New((Py_ssize_t)items.size());
    if (!t) {
        Py_DecRef(fn);
        return nullptr;
    }
    auto *to = (CapiExtTuple *)t;
    for (size_t i = 0; i < items.size(); ++i) {
        Py_IncRef(items[i]);
        to->ob_item[i] = items[i];
    }
    PyObject *r = capi::call_impl(fn, t, nullptr);
    Py_DecRef(t);
    Py_DecRef(fn);
    return r;
}

PyObject *PyEval_CallObjectWithKeywords(PyObject *func, PyObject *args, PyObject *kwargs) {
    return capi::call_impl(func, args, kwargs);
}
PyObject *PyEval_CallFunction(PyObject *func, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    PyObject *r = capi::call_with_built_args(func, format, ap);
    va_end(ap);
    return r;
}
PyObject *PyEval_CallMethod(PyObject *obj, const char *name, const char *format, ...) {
    if (!obj || !name) {
        capi::set_pyerr_msg("TypeError: invalid call method arguments");
        return nullptr;
    }
    PyObject *fn = PyObject_GetAttrString(obj, name);
    if (!fn)
        return nullptr;
    va_list ap;
    va_start(ap, format);
    PyObject *r = capi::call_with_built_args(fn, format, ap);
    va_end(ap);
    Py_DecRef(fn);
    return r;
}

PyObject *PyObject_Vectorcall(PyObject *callable, PyObject *const *args, size_t nargsf, PyObject *kwnames) {
    if (!callable) {
        capi::set_pyerr_msg("TypeError: NULL callable");
        return nullptr;
    }
    size_t nargs = nargsf & ~PY_VECTORCALL_ARGUMENTS_OFFSET;
    Py_ssize_t nkw = 0;
    if (kwnames && kwnames != capi::py_none()) {
        if (kwnames->ob_type != &PyTuple_Type) {
            capi::set_pyerr_msg("TypeError: kwnames must be a tuple");
            return nullptr;
        }
        nkw = PyTuple_Size(kwnames);
    }
    PyObject *tup = PyTuple_New((Py_ssize_t)nargs);
    if (!tup)
        return nullptr;
    for (size_t i = 0; i < nargs; ++i) {
        Py_IncRef(args[i]);
        PyTuple_SetItem(tup, (Py_ssize_t)i, args[i]);
    }
    PyObject *kwdict = nullptr;
    if (nkw > 0) {
        kwdict = PyDict_New();
        if (!kwdict) {
            Py_DecRef(tup);
            return nullptr;
        }
        for (Py_ssize_t j = 0; j < nkw; ++j) {
            PyObject *k = PyTuple_GetItem(kwnames, j);
            PyObject *v = args[nargs + (size_t)j];
            if (PyDict_SetItem(kwdict, k, v) != 0) {
                Py_DecRef(kwdict);
                Py_DecRef(tup);
                return nullptr;
            }
        }
    }
    PyObject *res = capi::call_impl(callable, tup, kwdict);
    Py_DecRef(tup);
    if (kwdict)
        Py_DecRef(kwdict);
    return res;
}

PyObject *PyObject_VectorcallDict(PyObject *callable, PyObject *const *args, size_t nargsf, PyObject *kwargs) {
    if (!callable) {
        capi::set_pyerr_msg("TypeError: NULL callable");
        return nullptr;
    }
    size_t nargs = nargsf & ~PY_VECTORCALL_ARGUMENTS_OFFSET;
    PyObject *tup = PyTuple_New((Py_ssize_t)nargs);
    if (!tup)
        return nullptr;
    for (size_t i = 0; i < nargs; ++i) {
        Py_IncRef(args[i]);
        PyTuple_SetItem(tup, (Py_ssize_t)i, args[i]);
    }
    PyObject *res = capi::call_impl(callable, tup, kwargs);
    Py_DecRef(tup);
    return res;
}

PyObject *PyObject_VectorcallMethod(PyObject *name, PyObject *const *args, size_t nargsf, PyObject *kwnames) {
    size_t nargs = nargsf & ~PY_VECTORCALL_ARGUMENTS_OFFSET;
    if (!name || !args || nargs < 1 || !args[0]) {
        capi::set_pyerr_msg("TypeError: invalid vectorcall method arguments");
        return nullptr;
    }
    PyObject *fn = PyObject_GetAttr(args[0], name);
    if (!fn)
        return nullptr;
    PyObject *res = PyObject_Vectorcall(fn, args + 1, nargs - 1, kwnames);
    Py_DecRef(fn);
    return res;
}

PyObject *PyVectorcall_Call(PyObject *callable, PyObject *tuple, PyObject *dict) {
    return capi::call_impl(callable, tuple, dict);
}

} // extern "C"
