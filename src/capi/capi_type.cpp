// capi_type.cpp — Custom PyTypeObject readiness, generic alloc/attr, and PyLua Type/PluginObj bridge.
#include "capi_internal.h"
#include "host/pylua_ext.h"
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace capi {

struct TypeBridge {
    PyTypeObject *tp = nullptr;
    pyl_obj_hooks hooks{};
    std::unordered_map<std::string, PyMethodDef *> methods;
    std::unordered_map<std::string, PyGetSetDef *> getsets;
    std::unordered_map<std::string, PyMemberDef *> members;
};

static std::recursive_mutex g_type_mu;
static std::deque<TypeBridge> g_type_bridges;
static std::unordered_map<PyTypeObject *, TypeBridge *> g_tp_map;
static std::unordered_map<const pyl_obj_hooks *, TypeBridge *> g_hk_map;

struct BoundMethodData {
    PyMethodDef *def = nullptr;
    PyObject *self = nullptr;
};

static void bound_method_free(void *p) {
    auto *d = (BoundMethodData *)p;
    if (d) {
        if (d->self)
            Py_DecRef(d->self);
        delete d;
    }
}

static Value bound_method_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    auto *self_nat = (Native *)pyl::v_ptr(vm.co->vs.slots[args_base - 1]);
    auto *bd = (BoundMethodData *)self_nat->user;
    if (!bd || !bd->def || !bd->def->ml_meth)
        pyl::pyl_error(vm, pyl::EXC_RUNTIME, "invalid C method");

    int flags = bd->def->ml_flags;
    PyObject *result = nullptr;
    PyObject *args_tuple = nullptr;
    PyObject *kwargs_dict = nullptr;
    std::vector<PyObject *> fast_buf;

    if (flags & METH_NOARGS) {
        auto fn = (PyObject *(*)(PyObject *, PyObject *))bd->def->ml_meth;
        result = fn(bd->self, nullptr);
    } else if (flags & METH_O) {
        if (nargs < 1) {
            set_pyerr_msg("TypeError: expected one argument");
            throw_pyerr_as_pylua(vm);
        }
        PyObject *arg = capi_guard_ret(vm, [&]() -> PyObject * {
            return value_to_pyobject(vm, vm.co->vs.slots[args_base]);
        }, (PyObject *)nullptr);
        if (!arg)
            throw_pyerr_as_pylua(vm);
        auto fn = (PyObject *(*)(PyObject *, PyObject *))bd->def->ml_meth;
        result = fn(bd->self, arg);
        Py_DecRef(arg);
    } else if (flags & METH_FASTCALL) {
        for (int i = 0; i < nargs; ++i) {
            PyObject *o = capi_guard_ret(vm, [&]() -> PyObject * {
                return value_to_pyobject(vm, vm.co->vs.slots[args_base + (uint32_t)i]);
            }, (PyObject *)nullptr);
            if (!o) {
                for (PyObject *x : fast_buf)
                    Py_DecRef(x);
                throw_pyerr_as_pylua(vm);
            }
            fast_buf.push_back(o);
        }
        PyObject *kwnames = nullptr;
        if ((flags & METH_KEYWORDS) && kw && kw.value() && kw.value() != VAL_NONE) {
            kwargs_dict = capi_guard_ret(vm, [&]() -> PyObject * {
                pyl::Root<Value> pin(vm, kw.value());
                return value_to_pyobject(vm, pin.get());
            }, (PyObject *)nullptr);
            if (kwargs_dict && kwargs_dict->ob_type == &PyDict_Type) {
                Py_ssize_t ksz = PyDict_Size(kwargs_dict);
                if (ksz > 0) {
                    kwnames = PyTuple_New(ksz);
                    if (kwnames) {
                        Py_ssize_t pos = 0, idx = 0;
                        PyObject *kk = nullptr, *kv = nullptr;
                        while (PyDict_Next(kwargs_dict, &pos, &kk, &kv) && idx < ksz) {
                            Py_IncRef(kk);
                            PyTuple_SetItem(kwnames, idx++, kk);
                            Py_IncRef(kv);
                            fast_buf.push_back(kv);
                        }
                    }
                }
            }
        }
        if (flags & METH_KEYWORDS) {
            auto fn = (PyObject *(*)(PyObject *, PyObject *const *, Py_ssize_t, PyObject *))bd->def->ml_meth;
            result = fn(bd->self, fast_buf.data(), (Py_ssize_t)nargs, kwnames);
        } else {
            auto fn = (PyObject *(*)(PyObject *, PyObject *const *, Py_ssize_t))bd->def->ml_meth;
            result = fn(bd->self, fast_buf.data(), (Py_ssize_t)nargs);
        }
        if (kwnames)
            Py_DecRef(kwnames);
        if (kwargs_dict)
            Py_DecRef(kwargs_dict);
        for (PyObject *x : fast_buf)
            Py_DecRef(x);
    } else {
        args_tuple = PyTuple_New((Py_ssize_t)nargs);
        if (!args_tuple)
            throw_pyerr_as_pylua(vm);
        for (int i = 0; i < nargs; ++i) {
            PyObject *o = capi_guard_ret(vm, [&]() -> PyObject * {
                return value_to_pyobject(vm, vm.co->vs.slots[args_base + (uint32_t)i]);
            }, (PyObject *)nullptr);
            if (!o) {
                Py_DecRef(args_tuple);
                throw_pyerr_as_pylua(vm);
            }
            PyTuple_SetItem(args_tuple, (Py_ssize_t)i, o);
        }
        if (flags & METH_KEYWORDS) {
            if (kw && kw.value() && kw.value() != VAL_NONE) {
                kwargs_dict = capi_guard_ret(vm, [&]() -> PyObject * {
                    pyl::Root<Value> pin(vm, kw.value());
                    return value_to_pyobject(vm, pin.get());
                }, (PyObject *)nullptr);
            }
            auto fn = (PyObject *(*)(PyObject *, PyObject *, PyObject *))bd->def->ml_meth;
            result = fn(bd->self, args_tuple, kwargs_dict);
        } else {
            auto fn = (PyObject *(*)(PyObject *, PyObject *))bd->def->ml_meth;
            result = fn(bd->self, args_tuple);
        }
        Py_DecRef(args_tuple);
        if (kwargs_dict)
            Py_DecRef(kwargs_dict);
    }

    if (!result) {
        if (PyErr_Occurred())
            throw_pyerr_as_pylua(vm);
        pyl::pyl_error(vm, pyl::EXC_RUNTIME, "%s() returned NULL without setting an exception",
                       bd->def->ml_name ? bd->def->ml_name : "method");
    }
    Value out = capi_guard_ret(vm, [&]() -> Value {
        bool ok = false;
        Value v = pyobject_to_value(vm, result, &ok);
        return ok ? v : VAL_UNDEF;
    }, (Value)VAL_UNDEF);
    Py_DecRef(result);
    if (out == VAL_UNDEF)
        throw_pyerr_as_pylua(vm);
    return out;
}

static PyObject *read_member(PyObject *obj, PyMemberDef *md) {
    char *addr = (char *)obj + md->offset;
    switch (md->type) {
    case Py_T_SHORT: return PyLong_FromLong(*(short *)addr);
    case Py_T_INT: return PyLong_FromLong(*(int *)addr);
    case Py_T_LONG: return PyLong_FromLong(*(long *)addr);
    case Py_T_FLOAT: return PyFloat_FromDouble((double)*(float *)addr);
    case Py_T_DOUBLE: return PyFloat_FromDouble(*(double *)addr);
    case Py_T_BOOL: return PyBool_FromLong(*(char *)addr ? 1 : 0);
    case Py_T_BYTE: return PyLong_FromLong(*(signed char *)addr);
    case Py_T_UBYTE: return PyLong_FromLong(*(unsigned char *)addr);
    case Py_T_USHORT: return PyLong_FromLong(*(unsigned short *)addr);
    case Py_T_UINT: return PyLong_FromUnsignedLong(*(unsigned int *)addr);
    case Py_T_ULONG: return PyLong_FromUnsignedLong(*(unsigned long *)addr);
    case Py_T_LONGLONG: return PyLong_FromLongLong(*(long long *)addr);
    case Py_T_ULONGLONG: return PyLong_FromUnsignedLongLong(*(unsigned long long *)addr);
    case Py_T_PYSSIZET: return PyLong_FromSsize_t(*(Py_ssize_t *)addr);
    case Py_T_STRING: {
        const char *s = *(const char **)addr;
        return s ? PyUnicode_FromString(s) : Py_NewRef(py_none());
    }
    case Py_T_OBJECT:
    case Py_T_OBJECT_EX: {
        PyObject *v = *(PyObject **)addr;
        if (!v) {
            if (md->type == Py_T_OBJECT_EX) {
                set_pyerr_text("AttributeError", md->name ? md->name : "attribute");
                return nullptr;
            }
            return Py_NewRef(py_none());
        }
        return Py_NewRef(v);
    }
    default:
        set_pyerr_msg("SystemError: unsupported member type");
        return nullptr;
    }
}

static int write_member(PyObject *obj, PyMemberDef *md, PyObject *val) {
    if (md->flags & Py_READONLY) {
        set_pyerr_msg("AttributeError: readonly attribute");
        return -1;
    }
    char *addr = (char *)obj + md->offset;
    switch (md->type) {
    case Py_T_SHORT: *(short *)addr = (short)PyLong_AsLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_INT: *(int *)addr = (int)PyLong_AsLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_LONG: *(long *)addr = PyLong_AsLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_FLOAT: *(float *)addr = (float)PyFloat_AsDouble(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_DOUBLE: *(double *)addr = PyFloat_AsDouble(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_BOOL: *(char *)addr = (char)(PyObject_IsTrue(val) ? 1 : 0); return PyErr_Occurred() ? -1 : 0;
    case Py_T_BYTE: *(signed char *)addr = (signed char)PyLong_AsLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_UBYTE: *(unsigned char *)addr = (unsigned char)PyLong_AsLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_USHORT: *(unsigned short *)addr = (unsigned short)PyLong_AsLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_UINT: *(unsigned int *)addr = (unsigned int)PyLong_AsUnsignedLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_ULONG: *(unsigned long *)addr = PyLong_AsUnsignedLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_LONGLONG: *(long long *)addr = PyLong_AsLongLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_ULONGLONG: *(unsigned long long *)addr = PyLong_AsUnsignedLongLong(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_PYSSIZET: *(Py_ssize_t *)addr = PyLong_AsSsize_t(val); return PyErr_Occurred() ? -1 : 0;
    case Py_T_OBJECT:
    case Py_T_OBJECT_EX: {
        PyObject *old = *(PyObject **)addr;
        Py_XNewRef(val);
        *(PyObject **)addr = val;
        if (old)
            Py_DecRef(old);
        return 0;
    }
    default:
        set_pyerr_msg("TypeError: unsupported member write");
        return -1;
    }
}

static TypeBridge *bridge_for_type(PyTypeObject *tp) {
    if (!tp)
        return nullptr;
    std::lock_guard<std::recursive_mutex> lk(g_type_mu);
    auto it = g_tp_map.find(tp);
    if (it != g_tp_map.end())
        return it->second;
    return nullptr;
}

static pyl_value hk_getattr(const pyl_ApiV1 *api, pyl_vm *vm_raw, void *self, const char *name, int *err) {
    (void)api;
    auto *pyobj = (PyObject *)self;
    VM &vm = *(VM *)vm_raw;
    TypeBridge *tb = bridge_for_type(pyobj ? pyobj->ob_type : nullptr);
    if (!tb || !name) {
        *err = 1;
        return PYL_UNDEF;
    }
    auto mit = tb->methods.find(name);
    if (mit != tb->methods.end()) {
        auto *bd = new BoundMethodData{mit->second, pyobj};
        Py_IncRef(pyobj);
        pyl::Native *n = (pyl::Native *)pyl::gc_alloc(vm, pyl::T_NATIVE, sizeof(pyl::Native));
        n->name = nullptr;
        n->fn = bound_method_trampoline;
        n->user = bd;
        n->user_free = bound_method_free;
        n->flags = pyl::NF_MAY_REENTER;
        pyl::Root<Value> rn(vm, pyl::v_ptrv(n));
        pyl::Str *ns = pyl::pyl_str_c(vm, name);
        ((pyl::Native *)pyl::v_ptr(rn.get()))->name = ns;
        pyl::gc_barrier(vm, pyl::v_ptr(rn.get()), pyl::v_ptrv(ns));
        return pyl::abi_handle_temp(vm, rn.get());
    }
    auto git = tb->getsets.find(name);
    if (git != tb->getsets.end()) {
        PyGetSetDef *gs = git->second;
        if (!gs->getter) {
            pyl::pyl_set_pending_error(vm, pyl::v_ptrv(pyl::pyl_str_c(vm, "unreadable attribute")));
            *err = 1;
            return PYL_UNDEF;
        }
        auto fn = (PyObject *(*)(PyObject *, void *))gs->getter;
        PyObject *res = fn(pyobj, gs->closure);
        if (!res) {
            *err = 1;
            if (PyErr_Occurred()) {
                // convert PyErr to pending error
                try {
                    throw_pyerr_as_pylua(vm);
                } catch (const pyl::PylThrown &) {
                    vm.err_pending = 1;
                }
            }
            return PYL_UNDEF;
        }
        Value v = capi_guard_ret(vm, [&]() -> Value {
            bool ok = false;
            Value r = pyobject_to_value(vm, res, &ok);
            return ok ? r : VAL_UNDEF;
        }, (Value)VAL_UNDEF);
        Py_DecRef(res);
        if (v == VAL_UNDEF) {
            *err = 1;
            return PYL_UNDEF;
        }
        return pyl::abi_handle_temp(vm, v);
    }
    auto mbit = tb->members.find(name);
    if (mbit != tb->members.end()) {
        PyObject *res = read_member(pyobj, mbit->second);
        if (!res) {
            *err = 1;
            return PYL_UNDEF;
        }
        Value v = capi_guard_ret(vm, [&]() -> Value {
            bool ok = false;
            Value r = pyobject_to_value(vm, res, &ok);
            return ok ? r : VAL_UNDEF;
        }, (Value)VAL_UNDEF);
        Py_DecRef(res);
        if (v == VAL_UNDEF) {
            *err = 1;
            return PYL_UNDEF;
        }
        return pyl::abi_handle_temp(vm, v);
    }
    *err = 1;
    return PYL_UNDEF;
}

static int hk_setattr(const pyl_ApiV1 *api, pyl_vm *vm_raw, void *self, const char *name, pyl_value v) {
    (void)api;
    auto *pyobj = (PyObject *)self;
    VM &vm = *(VM *)vm_raw;
    TypeBridge *tb = bridge_for_type(pyobj ? pyobj->ob_type : nullptr);
    if (!tb || !name)
        return 1;
    Value val = pyl::abi_handle_get(vm, v);
    auto git = tb->getsets.find(name);
    if (git != tb->getsets.end()) {
        PyGetSetDef *gs = git->second;
        if (!gs->setter)
            return 1;
        PyObject *po = capi_guard_ret(vm, [&]() -> PyObject * {
            pyl::Root<Value> pin(vm, val);
            return value_to_pyobject(vm, pin.get());
        }, (PyObject *)nullptr);
        if (!po)
            return 1;
        int rc = gs->setter(pyobj, po, gs->closure);
        Py_DecRef(po);
        return rc == 0 ? 0 : 1;
    }
    auto mbit = tb->members.find(name);
    if (mbit != tb->members.end()) {
        PyObject *po = capi_guard_ret(vm, [&]() -> PyObject * {
            pyl::Root<Value> pin(vm, val);
            return value_to_pyobject(vm, pin.get());
        }, (PyObject *)nullptr);
        if (!po)
            return 1;
        int rc = write_member(pyobj, mbit->second, po);
        Py_DecRef(po);
        return rc == 0 ? 0 : 1;
    }
    return 1;
}

static void hk_free(void *self) {
    if (self)
        Py_DecRef((PyObject *)self);
}

static pyl_value hk_repr_or_str(pyl_vm *vm_raw, void *self, int *err, bool is_str) {
    auto *pyobj = (PyObject *)self;
    VM &vm = *(VM *)vm_raw;
    if (!pyobj || !pyobj->ob_type) {
        *err = 1;
        return PYL_UNDEF;
    }
    void *fnptr = is_str ? (pyobj->ob_type->tp_str ? pyobj->ob_type->tp_str : pyobj->ob_type->tp_repr)
                         : pyobj->ob_type->tp_repr;
    if (!fnptr) {
        *err = 1;
        return PYL_UNDEF;
    }
    auto fn = (PyObject *(*)(PyObject *))fnptr;
    PyObject *res = fn(pyobj);
    if (!res) {
        *err = 1;
        return PYL_UNDEF;
    }
    Value v = capi_guard_ret(vm, [&]() -> Value {
        bool ok = false;
        Value r = pyobject_to_value(vm, res, &ok);
        return ok ? r : VAL_UNDEF;
    }, (Value)VAL_UNDEF);
    Py_DecRef(res);
    if (v == VAL_UNDEF) {
        *err = 1;
        return PYL_UNDEF;
    }
    return pyl::abi_handle_temp(vm, v);
}

static pyl_value hk_repr(const pyl_ApiV1 *api, pyl_vm *vm_raw, void *self, int *err) {
    (void)api;
    return hk_repr_or_str(vm_raw, self, err, false);
}
static pyl_value hk_str(const pyl_ApiV1 *api, pyl_vm *vm_raw, void *self, int *err) {
    (void)api;
    return hk_repr_or_str(vm_raw, self, err, true);
}

static pyl_value hk_call(const pyl_ApiV1 *api, pyl_vm *vm_raw, uint32_t args_base, int nargs, pyl_kw *kw, void *self) {
    (void)api;
    (void)kw;
    auto *pyobj = (PyObject *)self;
    VM &vm = *(VM *)vm_raw;
    if (!pyobj || !pyobj->ob_type || !pyobj->ob_type->tp_call)
        pyl::pyl_error(vm, pyl::EXC_TYPE, "'%s' object is not callable",
                       pyobj && pyobj->ob_type && pyobj->ob_type->tp_name ? pyobj->ob_type->tp_name : "object");
    PyObject *args_tuple = PyTuple_New((Py_ssize_t)nargs);
    if (!args_tuple)
        throw_pyerr_as_pylua(vm);
    for (int i = 0; i < nargs; ++i) {
        PyObject *o = capi_guard_ret(vm, [&]() -> PyObject * {
            return value_to_pyobject(vm, vm.co->vs.slots[args_base + (uint32_t)i]);
        }, (PyObject *)nullptr);
        if (!o) {
            Py_DecRef(args_tuple);
            throw_pyerr_as_pylua(vm);
        }
        PyTuple_SetItem(args_tuple, (Py_ssize_t)i, o);
    }
    auto fn = (PyObject *(*)(PyObject *, PyObject *, PyObject *))pyobj->ob_type->tp_call;
    PyObject *res = fn(pyobj, args_tuple, nullptr);
    Py_DecRef(args_tuple);
    if (!res) {
        if (PyErr_Occurred())
            throw_pyerr_as_pylua(vm);
        pyl::pyl_error(vm, pyl::EXC_RUNTIME, "tp_call returned NULL");
    }
    Value out = capi_guard_ret(vm, [&]() -> Value {
        bool ok = false;
        Value v = pyobject_to_value(vm, res, &ok);
        return ok ? v : VAL_UNDEF;
    }, (Value)VAL_UNDEF);
    Py_DecRef(res);
    if (out == VAL_UNDEF)
        throw_pyerr_as_pylua(vm);
    return pyl::abi_handle_temp(vm, out);
}

static Value type_new_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    // Called as __new__(cls, *args, **kw)
    auto *nat = (Native *)pyl::v_ptr(vm.co->vs.slots[args_base - 1]);
    auto *tb = (TypeBridge *)nat->user;
    PyTypeObject *tp = tb->tp;
    int c_nargs = nargs > 0 ? nargs - 1 : 0;
    PyObject *args_tuple = PyTuple_New((Py_ssize_t)c_nargs);
    if (!args_tuple)
        throw_pyerr_as_pylua(vm);
    for (int i = 0; i < c_nargs; ++i) {
        PyObject *o = capi_guard_ret(vm, [&]() -> PyObject * {
            return value_to_pyobject(vm, vm.co->vs.slots[args_base + 1 + (uint32_t)i]);
        }, (PyObject *)nullptr);
        if (!o) {
            Py_DecRef(args_tuple);
            throw_pyerr_as_pylua(vm);
        }
        PyTuple_SetItem(args_tuple, (Py_ssize_t)i, o);
    }
    PyObject *kwargs_dict = nullptr;
    if (kw && kw.value() && kw.value() != VAL_NONE) {
        kwargs_dict = capi_guard_ret(vm, [&]() -> PyObject * {
            pyl::Root<Value> pin(vm, kw.value());
            return value_to_pyobject(vm, pin.get());
        }, (PyObject *)nullptr);
    }
    auto newfn = tp->tp_new ? (PyObject *(*)(PyTypeObject *, PyObject *, PyObject *))tp->tp_new
                            : PyType_GenericNew;
    PyObject *inst = newfn(tp, args_tuple, kwargs_dict);
    if (inst && tp->tp_init) {
        auto initfn = (int (*)(PyObject *, PyObject *, PyObject *))tp->tp_init;
        if (initfn(inst, args_tuple, kwargs_dict) != 0) {
            Py_DecRef(inst);
            inst = nullptr;
        }
    }
    Py_DecRef(args_tuple);
    if (kwargs_dict)
        Py_DecRef(kwargs_dict);
    if (!inst) {
        if (PyErr_Occurred())
            throw_pyerr_as_pylua(vm);
        pyl::pyl_error(vm, pyl::EXC_TYPE, "failed to construct %s", tp->tp_name ? tp->tp_name : "object");
    }
    Value out = capi_guard_ret(vm, [&]() -> Value {
        return custom_obj_to_pylua(vm, inst);
    }, (Value)VAL_UNDEF);
    Py_DecRef(inst);
    if (out == VAL_UNDEF)
        throw_pyerr_as_pylua(vm);
    return out;
}

static TypeBridge *ensure_bridge(PyTypeObject *tp) {
    if (!tp)
        return nullptr;
    std::lock_guard<std::recursive_mutex> lk(g_type_mu);
    auto it = g_tp_map.find(tp);
    if (it != g_tp_map.end())
        return it->second;
    g_type_bridges.emplace_back();
    TypeBridge *tb = &g_type_bridges.back();
    tb->tp = tp;
    tb->hooks.struct_size = sizeof(pyl_obj_hooks);
    tb->hooks.type_name = tp->tp_name ? tp->tp_name : "capi.object";
    tb->hooks.getattr = hk_getattr;
    tb->hooks.setattr = hk_setattr;
    tb->hooks.free = hk_free;
    tb->hooks.repr = hk_repr;
    tb->hooks.str = hk_str;
    tb->hooks.call = hk_call;
    if (tp->tp_methods) {
        for (PyMethodDef *md = tp->tp_methods; md->ml_name; ++md)
            tb->methods[md->ml_name] = md;
    }
    if (tp->tp_getset) {
        for (PyGetSetDef *gs = (PyGetSetDef *)tp->tp_getset; gs->name; ++gs)
            tb->getsets[gs->name] = gs;
    }
    if (tp->tp_members) {
        for (PyMemberDef *mb = (PyMemberDef *)tp->tp_members; mb->name; ++mb)
            tb->members[mb->name] = mb;
    }
    g_tp_map[tp] = tb;
    g_hk_map[&tb->hooks] = tb;
    return tb;
}

void clear_capi_types() {
    std::lock_guard<std::recursive_mutex> lk(g_type_mu);
    g_tp_map.clear();
    g_hk_map.clear();
    g_type_bridges.clear();
}

Value custom_type_to_pylua(VM &vm, PyTypeObject *tp) {
    if (!(tp->tp_flags & Py_TPFLAGS_READY))
        PyType_Ready(tp);
    TypeBridge *tb = ensure_bridge(tp);
    pyl::Type *t = pyl::pyl_plugin_type(vm, &tb->hooks);
    if (!(t->vm_flags & pyl::TF_HAS_NEW)) {
        t->prim_kind = (pyl::PrimKind)0xFF;
        t->vm_flags |= pyl::TF_HAS_NEW;
        pyl::Root<pyl::Type> rt(vm, t);
        pyl::Root<Dict> rd(vm, t->dict);
        pyl::Native *n = pyl::pyl_reg_native(vm, rd.handle(), "__new__", type_new_trampoline, tb);
        n->flags |= pyl::NF_MAY_REENTER;
    }
    return pyl::v_ptrv(t);
}

Value custom_obj_to_pylua(VM &vm, PyObject *o) {
    if (!o || !o->ob_type)
        return VAL_NONE;
    TypeBridge *tb = ensure_bridge(o->ob_type);
    pyl::Type *t = pyl::pyl_plugin_type(vm, &tb->hooks);
    pyl::Root<pyl::Type> rt(vm, t);
    auto *po = (pyl::PluginObj *)pyl::gc_alloc(vm, pyl::T_PLUGIN, sizeof(pyl::PluginObj));
    po->hooks = &tb->hooks;
    po->self = o;
    po->type = (pyl::Type *)pyl::v_ptr(rt.value());
    po->attrs = nullptr;
    pyl::gc_barrier(vm, (GCObject *)po, rt.value());
    Py_IncRef(o);
    return pyl::v_ptrv(po);
}

PyObject *pylua_to_custom_obj(Value v) {
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_PLUGIN)
        return nullptr;
    auto *po = (pyl::PluginObj *)pyl::v_ptr(v);
    std::lock_guard<std::recursive_mutex> lk(g_type_mu);
    if (g_hk_map.find(po->hooks) != g_hk_map.end()) {
        auto *o = (PyObject *)po->self;
        if (o)
            Py_IncRef(o);
        return o;
    }
    return nullptr;
}

} // namespace capi

extern "C" {

int PyType_Ready(PyTypeObject *type) {
    if (!type)
        return -1;
    if (type->tp_flags & Py_TPFLAGS_READY)
        return 0;
    if (!type->ob_base.ob_base.ob_type)
        type->ob_base.ob_base.ob_type = &PyType_Type;
    if (type->ob_base.ob_base.ob_refcnt == 0)
        type->ob_base.ob_base.ob_refcnt = (type->tp_flags & Py_TPFLAGS_HEAPTYPE) ? 1u : 0xFFFFFFFFu;
    if (!type->tp_base && type != &PyBaseObject_Type)
        type->tp_base = &PyBaseObject_Type;
    if (!type->tp_alloc)
        type->tp_alloc = (void *)&PyType_GenericAlloc;
    if (!type->tp_free)
        type->tp_free = (void *)&PyObject_Free;
    if (!type->tp_new && type->tp_base && type->tp_base->tp_new)
        type->tp_new = type->tp_base->tp_new;
    if (!type->tp_new)
        type->tp_new = (void *)&PyType_GenericNew;
    if (!type->tp_dealloc)
        type->tp_dealloc = (void *)&capi::capi_tp_dealloc_entry;
    if (!type->tp_getattro)
        type->tp_getattro = (void *)&PyObject_GenericGetAttr;
    if (!type->tp_setattro)
        type->tp_setattro = (void *)&PyObject_GenericSetAttr;
    type->tp_flags |= Py_TPFLAGS_READY;
    capi::ensure_bridge(type);
    return 0;
}

PyObject *PyType_GenericAlloc(PyTypeObject *type, Py_ssize_t nitems) {
    if (!type)
        return nullptr;
    size_t sz = (size_t)type->tp_basicsize;
    if (nitems > 0 && type->tp_itemsize > 0)
        sz += (size_t)nitems * (size_t)type->tp_itemsize;
    if (sz < sizeof(PyObject))
        sz = sizeof(PyObject);
    auto *o = (PyObject *)calloc(1, sz);
    if (!o) {
        capi::set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_refcnt = 1;
    o->ob_type = type;
    if (nitems > 0 && sz >= sizeof(PyVarObject))
        ((PyVarObject *)o)->ob_size = nitems;
    return o;
}

PyObject *PyType_GenericNew(PyTypeObject *type, PyObject *args, PyObject *kwds) {
    (void)args;
    (void)kwds;
    return PyType_GenericAlloc(type, 0);
}

PyObject *_PyObject_New(PyTypeObject *type) { return PyType_GenericAlloc(type, 0); }
PyVarObject *_PyObject_NewVar(PyTypeObject *type, Py_ssize_t nitems) {
    return (PyVarObject *)PyType_GenericAlloc(type, nitems);
}

PyObject *PyObject_Init(PyObject *op, PyTypeObject *type) {
    if (!op)
        return nullptr;
    op->ob_refcnt = 1;
    op->ob_overflow = 0;
    op->ob_flags = 0;
    op->ob_type = type;
    return op;
}

PyVarObject *PyObject_InitVar(PyVarObject *op, PyTypeObject *type, Py_ssize_t size) {
    if (!op)
        return nullptr;
    PyObject_Init(&op->ob_base, type);
    op->ob_size = size;
    return op;
}

PyObject *PyObject_GenericGetAttr(PyObject *obj, PyObject *name) {
    if (!obj || !name)
        return nullptr;
    const char *nm = PyUnicode_AsUTF8(name);
    if (!nm)
        return nullptr;
    capi::TypeBridge *tb = capi::bridge_for_type(obj->ob_type);
    if (tb) {
        auto git = tb->getsets.find(nm);
        if (git != tb->getsets.end() && git->second->getter) {
            auto fn = (PyObject *(*)(PyObject *, void *))git->second->getter;
            return fn(obj, git->second->closure);
        }
        auto mbit = tb->members.find(nm);
        if (mbit != tb->members.end())
            return capi::read_member(obj, mbit->second);
    }
    capi::set_pyerr_text("AttributeError", nm);
    return nullptr;
}

int PyObject_GenericSetAttr(PyObject *obj, PyObject *name, PyObject *value) {
    if (!obj || !name)
        return -1;
    const char *nm = PyUnicode_AsUTF8(name);
    if (!nm)
        return -1;
    capi::TypeBridge *tb = capi::bridge_for_type(obj->ob_type);
    if (tb) {
        auto git = tb->getsets.find(nm);
        if (git != tb->getsets.end() && git->second->setter)
            return git->second->setter(obj, value, git->second->closure);
        auto mbit = tb->members.find(nm);
        if (mbit != tb->members.end())
            return capi::write_member(obj, mbit->second, value);
    }
    capi::set_pyerr_text("AttributeError", nm);
    return -1;
}

} // extern "C"
