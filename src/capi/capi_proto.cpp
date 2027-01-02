// capi_proto.cpp — Set, Sequence, and Mapping C-API protocols.
#include "capi_internal.h"
#include <climits>
#include <cstring>
#include <vector>

namespace capi {

static PyObject *make_set_impl(PyObject *iterable, bool frozen) {
    if (!g.vm)
        return nullptr;
    VM &vm = *g.vm;
    std::vector<PyObject *> items;
    if (iterable) {
        PyObject *it = PyObject_GetIter(iterable);
        if (!it)
            return nullptr;
        PyObject *elem = nullptr;
        while ((elem = PyIter_Next(it)) != nullptr) {
            items.push_back(elem);
        }
        Py_DecRef(it);
        if (PyErr_Occurred()) {
            for (PyObject *x : items)
                Py_DecRef(x);
            return nullptr;
        }
    }
    PyObject *res = capi_guard_ret(vm, [&]() -> PyObject * {
        pyl::Set *s = pyl::pyl_new_set(vm, frozen);
        pyl::Root<pyl::Set> rs(vm, s);
        pyl::Root<Dict> rd(vm, s->items);
        for (PyObject *x : items) {
            bool ok = false;
            Value kv = pyobject_to_value(vm, x, &ok);
            if (!ok)
                return nullptr;
            pyl::Root<Value> rk(vm, kv);
            pyl::dict_set(vm, rd.handle(), rk.get(), VAL_NONE);
        }
        return value_to_pyobject(vm, rs.value());
    }, (PyObject *)nullptr);
    for (PyObject *x : items)
        Py_DecRef(x);
    return res;
}

static pyl::Set *unwrap_set(PyObject *o, Value *out_val = nullptr) {
    if (!o || !g.vm)
        return nullptr;
    ObjMeta *m = meta_of(o);
    if (!m || !m->has_handle)
        return nullptr;
    Value v = value_from_handle(m->handle);
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_SET)
        return nullptr;
    if (out_val)
        *out_val = v;
    return (pyl::Set *)pyl::v_ptr(v);
}

static bool is_seq_value(Value v) {
    if (!pyl::v_is_ptr(v))
        return false;
    uint8_t tt = pyl::v_ptr(v)->tt;
    return tt == pyl::T_LIST || tt == pyl::T_TUPLE || tt == pyl::T_STR ||
           tt == pyl::T_BYTES || tt == pyl::T_BYTEARRAY || tt == pyl::T_RANGE;
}

} // namespace capi

extern "C" {

// ---------------- Set / FrozenSet ----------------
PyObject *PySet_New(PyObject *iterable) {
    return capi::make_set_impl(iterable, false);
}

PyObject *PyFrozenSet_New(PyObject *iterable) {
    return capi::make_set_impl(iterable, true);
}

Py_ssize_t PySet_Size(PyObject *anyset) {
    if (!capi::g.vm)
        return -1;
    pyl::Set *s = capi::unwrap_set(anyset);
    if (!s || !s->items) {
        capi::set_pyerr_msg("SystemError: expected set or frozenset");
        return -1;
    }
    return (Py_ssize_t)s->items->elive;
}

int PySet_Contains(PyObject *anyset, PyObject *key) {
    if (!capi::g.vm || !key)
        return -1;
    Value sv = VAL_NONE;
    if (!capi::unwrap_set(anyset, &sv)) {
        capi::set_pyerr_msg("SystemError: expected set or frozenset");
        return -1;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        pyl::Root<Value> rs(vm, sv);
        bool ok = false;
        Value kv = capi::pyobject_to_value(vm, key, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> rk(vm, kv);
        auto *s = (pyl::Set *)pyl::v_ptr(rs.get());
        pyl::Root<Dict> rd(vm, s->items);
        Value dummy = VAL_UNDEF;
        return pyl::dict_get(vm, rd.handle(), rk.get(), &dummy) ? 1 : 0;
    }, -1);
}

int PySet_Add(PyObject *set, PyObject *key) {
    if (!capi::g.vm || !key)
        return -1;
    Value sv = VAL_NONE;
    pyl::Set *s0 = capi::unwrap_set(set, &sv);
    if (!s0) {
        capi::set_pyerr_msg("SystemError: expected set");
        return -1;
    }
    if (s0->frozen) {
        capi::set_pyerr_msg("TypeError: 'frozenset' object does not support item assignment");
        return -1;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        pyl::Root<Value> rs(vm, sv);
        bool ok = false;
        Value kv = capi::pyobject_to_value(vm, key, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> rk(vm, kv);
        auto *s = (pyl::Set *)pyl::v_ptr(rs.get());
        pyl::Root<Dict> rd(vm, s->items);
        pyl::dict_set(vm, rd.handle(), rk.get(), VAL_NONE);
        return 0;
    }, -1);
}

int PySet_Discard(PyObject *set, PyObject *key) {
    if (!capi::g.vm || !key)
        return -1;
    Value sv = VAL_NONE;
    pyl::Set *s0 = capi::unwrap_set(set, &sv);
    if (!s0) {
        capi::set_pyerr_msg("SystemError: expected set");
        return -1;
    }
    if (s0->frozen) {
        capi::set_pyerr_msg("TypeError: 'frozenset' object does not support item deletion");
        return -1;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        pyl::Root<Value> rs(vm, sv);
        bool ok = false;
        Value kv = capi::pyobject_to_value(vm, key, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> rk(vm, kv);
        auto *s = (pyl::Set *)pyl::v_ptr(rs.get());
        pyl::Root<Dict> rd(vm, s->items);
        return pyl::dict_del(vm, rd.handle(), rk.get()) ? 1 : 0;
    }, -1);
}

int PySet_Clear(PyObject *set) {
    if (!capi::g.vm)
        return -1;
    Value sv = VAL_NONE;
    pyl::Set *s0 = capi::unwrap_set(set, &sv);
    if (!s0) {
        capi::set_pyerr_msg("SystemError: expected set");
        return -1;
    }
    if (s0->frozen) {
        capi::set_pyerr_msg("TypeError: 'frozenset' object does not support clear");
        return -1;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        auto *s = (pyl::Set *)pyl::v_ptr(sv);
        pyl::Root<Dict> rd(vm, s->items);
        pyl::dict_clear(vm, rd.handle());
        return 0;
    }, -1);
}

PyObject *PySet_Pop(PyObject *set) {
    if (!capi::g.vm)
        return nullptr;
    Value sv = VAL_NONE;
    pyl::Set *s0 = capi::unwrap_set(set, &sv);
    if (!s0) {
        capi::set_pyerr_msg("SystemError: expected set");
        return nullptr;
    }
    if (s0->frozen) {
        capi::set_pyerr_msg("TypeError: 'frozenset' object does not support pop");
        return nullptr;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        pyl::Root<Value> rs(vm, sv);
        auto *s = (pyl::Set *)pyl::v_ptr(rs.get());
        Dict *d = s->items;
        if (!d || d->elive == 0) {
            capi::set_pyerr_msg("KeyError: 'pop from an empty set'");
            return nullptr;
        }
        Value picked = VAL_UNDEF;
        for (uint32_t i = 0; i < d->esize; ++i) {
            Value k = d->entries[i].k;
            if (k != VAL_UNDEF) {
                picked = k;
                break;
            }
        }
        if (picked == VAL_UNDEF) {
            capi::set_pyerr_msg("KeyError: 'pop from an empty set'");
            return nullptr;
        }
        pyl::Root<Value> rk(vm, picked);
        pyl::Root<Dict> rd(vm, d);
        pyl::dict_del(vm, rd.handle(), rk.get());
        return capi::value_to_pyobject(vm, rk.get());
    }, (PyObject *)nullptr);
}

// ---------------- Sequence protocol ----------------
int PySequence_Check(PyObject *o) {
    if (!o || !capi::g.vm)
        return 0;
    if (o->ob_type == &PyList_Type || o->ob_type == &PyTuple_Type ||
        o->ob_type == &PyUnicode_Type || o->ob_type == &PyBytes_Type ||
        o->ob_type == &PyByteArray_Type)
        return 1;
    if (o->ob_type == &PyDict_Type || o->ob_type == &PySet_Type || o->ob_type == &PyFrozenSet_Type)
        return 0;
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        bool ok = false;
        Value v = capi::pyobject_to_value(vm, o, &ok);
        if (!ok) {
            capi::clear_pyerr();
            return 0;
        }
        return capi::is_seq_value(v) ? 1 : 0;
    }, 0);
}

Py_ssize_t PySequence_Size(PyObject *o) { return PyObject_Length(o); }
Py_ssize_t PySequence_Length(PyObject *o) { return PyObject_Length(o); }

PyObject *PySequence_GetItem(PyObject *o, Py_ssize_t i) {
    if (!o || !capi::g.vm)
        return nullptr;
    if (i < 0) {
        Py_ssize_t n = PySequence_Size(o);
        if (n < 0)
            return nullptr;
        i += n;
    }
    PyObject *k = PyLong_FromSsize_t(i);
    if (!k)
        return nullptr;
    PyObject *res = PyObject_GetItem(o, k);
    Py_DecRef(k);
    return res;
}

int PySequence_SetItem(PyObject *o, Py_ssize_t i, PyObject *v) {
    if (!o || !capi::g.vm)
        return -1;
    if (i < 0) {
        Py_ssize_t n = PySequence_Size(o);
        if (n < 0)
            return -1;
        i += n;
    }
    PyObject *k = PyLong_FromSsize_t(i);
    if (!k)
        return -1;
    int rc = PyObject_SetItem(o, k, v);
    Py_DecRef(k);
    return rc;
}

int PySequence_DelItem(PyObject *o, Py_ssize_t i) {
    if (!o || !capi::g.vm)
        return -1;
    if (i < 0) {
        Py_ssize_t n = PySequence_Size(o);
        if (n < 0)
            return -1;
        i += n;
    }
    PyObject *k = PyLong_FromSsize_t(i);
    if (!k)
        return -1;
    int rc = PyObject_DelItem(o, k);
    Py_DecRef(k);
    return rc;
}

PyObject *PySequence_GetSlice(PyObject *o, Py_ssize_t i1, Py_ssize_t i2) {
    if (!o || !capi::g.vm)
        return nullptr;
    if (o->ob_type == &PyList_Type)
        return PyList_GetSlice(o, i1, i2);
    if (o->ob_type == &PyTuple_Type)
        return PyTuple_GetSlice(o, i1, i2);
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        bool ok = false;
        Value ov = capi::pyobject_to_value(vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> ro(vm, ov);
        Value v1 = (i1 == PTRDIFF_MAX) ? VAL_NONE : pyl::v_int((int64_t)i1);
        Value v2 = (i2 == PTRDIFF_MAX) ? VAL_NONE : pyl::v_int((int64_t)i2);
        pyl::Slice *sl = pyl::pyl_new_slice(vm, v1, v2, VAL_NONE);
        pyl::Root<Value> rsl(vm, pyl::v_ptrv(sl));
        Value out = pyl::pyl_getitem(vm, ro.get(), rsl.get());
        pyl::Root<Value> rout(vm, out);
        return capi::value_to_pyobject(vm, rout.get());
    }, (PyObject *)nullptr);
}

int PySequence_Contains(PyObject *seq, PyObject *ob) {
    if (!seq || !ob || !capi::g.vm)
        return -1;
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        bool ok1 = false, ok2 = false;
        Value sv = capi::pyobject_to_value(vm, seq, &ok1);
        if (!ok1)
            return -1;
        pyl::Root<Value> rs(vm, sv);
        Value iv = capi::pyobject_to_value(vm, ob, &ok2);
        if (!ok2)
            return -1;
        pyl::Root<Value> ri(vm, iv);
        return pyl::pyl_contains(vm, ri.get(), rs.get()) ? 1 : 0;
    }, -1);
}

PyObject *PySequence_Concat(PyObject *o1, PyObject *o2) {
    return PyNumber_Add(o1, o2);
}

PyObject *PySequence_Repeat(PyObject *o, Py_ssize_t count) {
    if (count < 0)
        count = 0;
    PyObject *k = PyLong_FromSsize_t(count);
    if (!k)
        return nullptr;
    PyObject *res = PyNumber_Multiply(o, k);
    Py_DecRef(k);
    return res;
}

PyObject *PySequence_Tuple(PyObject *v) {
    if (!v)
        return nullptr;
    if (v->ob_type == &PyTuple_Type)
        return Py_NewRef(v);
    PyObject *it = PyObject_GetIter(v);
    if (!it)
        return nullptr;
    std::vector<PyObject *> items;
    PyObject *el = nullptr;
    while ((el = PyIter_Next(it)) != nullptr)
        items.push_back(el);
    Py_DecRef(it);
    if (PyErr_Occurred()) {
        for (PyObject *x : items)
            Py_DecRef(x);
        return nullptr;
    }
    PyObject *tup = PyTuple_New((Py_ssize_t)items.size());
    if (!tup) {
        for (PyObject *x : items)
            Py_DecRef(x);
        return nullptr;
    }
    for (size_t i = 0; i < items.size(); ++i)
        PyTuple_SetItem(tup, (Py_ssize_t)i, items[i]); // steals ref
    return tup;
}

PyObject *PySequence_List(PyObject *v) {
    if (!v)
        return nullptr;
    PyObject *it = PyObject_GetIter(v);
    if (!it)
        return nullptr;
    PyObject *lst = PyList_New(0);
    if (!lst) {
        Py_DecRef(it);
        return nullptr;
    }
    PyObject *el = nullptr;
    while ((el = PyIter_Next(it)) != nullptr) {
        int rc = PyList_Append(lst, el);
        Py_DecRef(el);
        if (rc != 0) {
            Py_DecRef(it);
            Py_DecRef(lst);
            return nullptr;
        }
    }
    Py_DecRef(it);
    if (PyErr_Occurred()) {
        Py_DecRef(lst);
        return nullptr;
    }
    return lst;
}

PyObject *PySequence_Fast(PyObject *v, const char *m) {
    if (!v)
        return nullptr;
    if (v->ob_type == &PyList_Type || v->ob_type == &PyTuple_Type)
        return Py_NewRef(v);
    PyObject *lst = PySequence_List(v);
    if (!lst && m && !PyErr_Occurred())
        capi::set_pyerr_text("TypeError", m);
    return lst;
}

// ---------------- Mapping protocol ----------------
int PyMapping_Check(PyObject *o) {
    if (!o)
        return 0;
    if (o->ob_type == &PyDict_Type)
        return 1;
    if (PySequence_Check(o) || o->ob_type == &PySet_Type || o->ob_type == &PyFrozenSet_Type ||
        o->ob_type == &PyLong_Type || o->ob_type == &PyFloat_Type || o->ob_type == &PyBool_Type ||
        o == capi::py_none())
        return 0;
    if (o->ob_type && o->ob_type->tp_as_mapping)
        return 1;
    return PyObject_HasAttrString(o, "__getitem__") ? 1 : 0;
}

Py_ssize_t PyMapping_Size(PyObject *o) { return PyObject_Length(o); }
Py_ssize_t PyMapping_Length(PyObject *o) { return PyObject_Length(o); }

int PyMapping_HasKey(PyObject *o, PyObject *key) {
    PyObject *v = PyObject_GetItem(o, key);
    if (v) {
        Py_DecRef(v);
        return 1;
    }
    PyErr_Clear();
    return 0;
}

int PyMapping_HasKeyString(PyObject *o, const char *key) {
    if (!key)
        return 0;
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return 0;
    int r = PyMapping_HasKey(o, k);
    Py_DecRef(k);
    return r;
}

PyObject *PyMapping_GetItemString(PyObject *o, const char *key) {
    if (!key)
        return nullptr;
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return nullptr;
    PyObject *r = PyObject_GetItem(o, k);
    Py_DecRef(k);
    return r;
}

int PyMapping_SetItemString(PyObject *o, const char *key, PyObject *value) {
    if (!key)
        return -1;
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return -1;
    int r = PyObject_SetItem(o, k, value);
    Py_DecRef(k);
    return r;
}

PyObject *PyMapping_Keys(PyObject *o) {
    if (!o)
        return nullptr;
    if (o->ob_type == &PyDict_Type)
        return PyDict_Keys(o);
    PyObject *res = PyObject_CallMethod(o, "keys", nullptr);
    if (!res)
        return nullptr;
    PyObject *lst = PySequence_List(res);
    Py_DecRef(res);
    return lst;
}

PyObject *PyMapping_Values(PyObject *o) {
    if (!o)
        return nullptr;
    if (o->ob_type == &PyDict_Type)
        return PyDict_Values(o);
    PyObject *res = PyObject_CallMethod(o, "values", nullptr);
    if (!res)
        return nullptr;
    PyObject *lst = PySequence_List(res);
    Py_DecRef(res);
    return lst;
}

PyObject *PyMapping_Items(PyObject *o) {
    if (!o)
        return nullptr;
    if (o->ob_type == &PyDict_Type)
        return PyDict_Items(o);
    PyObject *res = PyObject_CallMethod(o, "items", nullptr);
    if (!res)
        return nullptr;
    PyObject *lst = PySequence_List(res);
    Py_DecRef(res);
    return lst;
}

} // extern "C"
