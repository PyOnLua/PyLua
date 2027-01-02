// capi_builtins.cpp — constructors and accessors for numbers, strings, bytes,
// lists, tuples, dicts, capsules, and numeric operators.
#include "capi_internal.h"
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace capi {

static bool dict_key_match(VM &vm, PyObject *cached_key, Value target_k) {
    if (!cached_key)
        return false;
    if (value_matches(cached_key, target_k))
        return true;
    bool ok = false;
    Value ck = pyobject_to_value(vm, cached_key, &ok);
    if (!ok) {
        clear_pyerr();
        return false;
    }
    if (ck == target_k)
        return true;
    pyl::Root<Value> a(vm, ck), b(vm, target_k);
    bool eq = pyl::pyl_eq(vm, a.get(), b.get());
    return eq;
}

static Py_ssize_t dict_find(VM &vm, ObjMeta *m, PyObject *key) {
    if (!m || !key)
        return -1;
    bool ok = false;
    Value kv = pyobject_to_value(vm, key, &ok);
    if (!ok)
        return -2;
    pyl::Root<Value> pk(vm, kv);
    for (size_t i = 0; i < m->dict_entries.size(); ++i) {
        if (dict_key_match(vm, m->dict_entries[i].first, pk.get()))
            return (Py_ssize_t)i;
    }
    return -1;
}

static void list_sync_to_value_wrap(PyObject *o) { sync_list_to_value(o); }
static void dict_sync_to_value_wrap(PyObject *o) { sync_dict_to_value(o); }

// make a list with n NULL slots (CPython PyList_New semantics)
static PyObject *make_list_new(VM &vm, Py_ssize_t n) {
    if (n < 0) {
        set_pyerr_msg("SystemError: negative list size");
        return nullptr;
    }
    pyl::Value lv = VAL_NONE;
    {
        pyl::Root<Value> r(vm, VAL_NONE);
        auto *l = pyl::pyl_new_list(vm);
        lv = pyl::v_ptrv(l);
        r.set(lv);
        auto *lo = (CapiExtList *)calloc(1, sizeof(CapiExtList));
        if (!lo) {
            set_pyerr_no_memory();
            return nullptr;
        }
        lo->ob_base.ob_base.ob_refcnt = 1;
        lo->ob_base.ob_base.ob_type = &PyList_Type;
        lo->ob_base.ob_size = n;
        ObjMeta &m = ensure_meta((PyObject *)lo);
        m.kind = CK_LIST;
        m.handle = bind_value(lv);
        m.has_handle = true;
        register_live((PyObject *)lo);
        if (n > 0) {
            lo->ob_item = (PyObject **)calloc((size_t)n, sizeof(PyObject *));
            if (!lo->ob_item) {
                set_pyerr_no_memory();
                unregister_live((PyObject *)lo);
                erase_meta((PyObject *)lo);
                free(lo);
                return nullptr;
            }
            lo->allocated = n;
        }
        return (PyObject *)lo;
    }
}

static PyObject *make_list_from_value_slice(VM &vm, PyObject *src, Py_ssize_t low, Py_ssize_t high) {
    auto *lo = (CapiExtList *)src;
    Py_ssize_t n = lo->ob_base.ob_size;
    if (low < 0)
        low = 0;
    if (high > n)
        high = n;
    if (high < low)
        high = low;
    PyObject *out = make_list_new(vm, high - low);
    if (!out)
        return nullptr;
    auto *oo = (CapiExtList *)out;
    for (Py_ssize_t i = 0; i < high - low; ++i) {
        PyObject *it = lo->ob_item[low + i];
        if (it) {
            Py_IncRef(it);
        } else {
            it = py_none();
            Py_IncRef(it);
        }
        oo->ob_item[i] = it;
    }
    sync_list_to_value(out);
    return out;
}

static PyObject *make_tuple_new(Py_ssize_t n) {
    if (n < 0) {
        set_pyerr_msg("SystemError: negative tuple size");
        return nullptr;
    }
    size_t sz = offsetof(CapiExtTuple, ob_item) + (size_t)n * sizeof(PyObject *);
    auto *o = (CapiExtTuple *)calloc(1, sz);
    if (!o) {
        set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_base.ob_base.ob_refcnt = 1;
    o->ob_base.ob_base.ob_type = &PyTuple_Type;
    o->ob_base.ob_size = n;
    o->ob_hash = -1;
    ObjMeta &m = ensure_meta((PyObject *)o);
    m.kind = CK_TUPLE;
    return (PyObject *)o;
}

static PyObject *make_dict_new(VM &vm) {
    auto *d = (CapiExtDict *)calloc(1, sizeof(CapiExtDict));
    if (!d) {
        set_pyerr_no_memory();
        return nullptr;
    }
    d->ob_base.ob_refcnt = 1;
    d->ob_base.ob_type = &PyDict_Type;
    auto *pd = pyl::pyl_new_dict(vm);
    Value dv = pyl::v_ptrv(pd);
    ObjMeta &m = ensure_meta((PyObject *)d);
    m.kind = CK_DICT;
    m.handle = bind_value(dv);
    m.has_handle = true;
    register_live((PyObject *)d);
    return (PyObject *)d;
}

static bool get_long_value(VM &vm, PyObject *o, int64_t *out) {
    bool ok = false;
    Value v = pyobject_to_value(vm, o, &ok);
    if (!ok)
        return false;
    if (!pyl::v_is_int_kind(vm, v)) {
        if (pyl::v_is_bigint(v)) {
            set_pyerr_msg("OverflowError: Python int too large to convert to C integer");
            return false;
        }
        set_pyerr_msg("TypeError: an integer is required");
        return false;
    }
    int64_t r = 0;
    if (!pyl::v_as_int64(vm, v, &r)) {
        set_pyerr_msg("OverflowError: Python int too large to convert to C integer");
        return false;
    }
    *out = r;
    return true;
}

static PyObject *num_binop(PyObject *a, PyObject *b, pyl::Op op) {
    if (!g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        Value av = pyobject_to_value(*g.vm, a, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pa(*g.vm, av);
        Value bv = pyobject_to_value(*g.vm, b, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pb(*g.vm, bv);
        Value r = pyl::pyl_arith(*g.vm, op, pa.get(), pb.get());
        pyl::Root<Value> pr(*g.vm, r);
        return value_to_pyobject(*g.vm, pr.get());
    };
    return capi_guard_ret(*g.vm, guard, (PyObject *)nullptr);
}

static PyObject *num_unop(PyObject *a, pyl::Op op) {
    if (!g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        Value av = pyobject_to_value(*g.vm, a, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pa(*g.vm, av);
        Value r = pyl::pyl_unary(*g.vm, op, pa.get());
        pyl::Root<Value> pr(*g.vm, r);
        return value_to_pyobject(*g.vm, pr.get());
    };
    return capi_guard_ret(*g.vm, guard, (PyObject *)nullptr);
}

} // namespace capi

extern "C" {

// ---------------- numbers ----------------
PyObject *PyLong_FromLong(long v) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        Value val = pyl::pyl_int(*capi::g.vm, (int64_t)v);
        pyl::Root<Value> pin(*capi::g.vm, val);
        return capi::make_long_pyobj(*capi::g.vm, pin.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
PyObject *PyLong_FromLongLong(long long v) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        Value val = pyl::pyl_int(*capi::g.vm, (int64_t)v);
        pyl::Root<Value> pin(*capi::g.vm, val);
        return capi::make_long_pyobj(*capi::g.vm, pin.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
PyObject *PyLong_FromUnsignedLong(unsigned long v) {
    return PyLong_FromUnsignedLongLong((unsigned long long)v);
}
PyObject *PyLong_FromUnsignedLongLong(unsigned long long v) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        Value val;
        if (v <= (unsigned long long)INT64_MAX) {
            val = pyl::pyl_int(*capi::g.vm, (int64_t)v);
        } else {
            pyl::RootScope scope(*capi::g.vm);
            pyl::BigInt *b = pyl::bi_from_u64(*capi::g.vm, (uint64_t)v);
            scope.pin(pyl::v_ptrv(b));
            val = pyl::bi_canonical(*capi::g.vm, b);
        }
        pyl::Root<Value> pin(*capi::g.vm, val);
        return capi::make_long_pyobj(*capi::g.vm, pin.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
PyObject *PyLong_FromSsize_t(Py_ssize_t v) { return PyLong_FromLongLong((long long)v); }
PyObject *PyLong_FromSize_t(size_t v) { return PyLong_FromUnsignedLongLong((unsigned long long)v); }
PyObject *PyLong_FromDouble(double v) {
    if (!std::isfinite(v)) {
        capi::set_pyerr_msg("OverflowError: cannot convert float infinity/NaN to integer");
        return nullptr;
    }
    double t = std::trunc(v);
    if (t >= (double)INT64_MAX || t <= (double)INT64_MIN) {
        capi::set_pyerr_msg("OverflowError: int too large");
        return nullptr;
    }
    return PyLong_FromLongLong((long long)t);
}

long PyLong_AsLong(PyObject *o) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> long {
        int64_t r = 0;
        if (!capi::get_long_value(*capi::g.vm, o, &r))
            return -1;
        return (long)r;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (long)-1);
}
long long PyLong_AsLongLong(PyObject *o) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> long long {
        int64_t r = 0;
        if (!capi::get_long_value(*capi::g.vm, o, &r))
            return -1;
        return (long long)r;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (long long)-1);
}
long PyLong_AsLongAndOverflow(PyObject *o, int *overflow) {
    if (overflow)
        *overflow = 0;
    return PyLong_AsLong(o);
}
long long PyLong_AsLongLongAndOverflow(PyObject *o, int *overflow) {
    if (overflow)
        *overflow = 0;
    return PyLong_AsLongLong(o);
}
unsigned long PyLong_AsUnsignedLong(PyObject *o) {
    long long v = PyLong_AsLongLong(o);
    if (v == -1 && PyErr_Occurred())
        return (unsigned long)-1;
    return (unsigned long)v;
}
unsigned long long PyLong_AsUnsignedLongLong(PyObject *o) {
    if (!capi::g.vm || !o) {
        capi::set_pyerr_msg("TypeError: an integer is required");
        return (unsigned long long)-1;
    }
    auto guard = [&]() -> unsigned long long {
        bool ok = false;
        Value v = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return (unsigned long long)-1;
        if (pyl::v_is_bigint(v)) {
            uint64_t u = 0;
            if (pyl::bi_as_u64((pyl::BigInt *)pyl::v_ptr(v), &u))
                return (unsigned long long)u;
            capi::set_pyerr_msg("OverflowError: int too big to convert");
            return (unsigned long long)-1;
        }
        int64_t iv = 0;
        if (pyl::v_as_int64(*capi::g.vm, v, &iv)) {
            if (iv < 0) {
                capi::set_pyerr_msg("OverflowError: can't convert negative value to unsigned int");
                return (unsigned long long)-1;
            }
            return (unsigned long long)iv;
        }
        capi::set_pyerr_msg("TypeError: an integer is required");
        return (unsigned long long)-1;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (unsigned long long)-1);
}
unsigned long long PyLong_AsUnsignedLongLongMask(PyObject *o) {
    if (!capi::g.vm || !o) {
        capi::set_pyerr_msg("TypeError: an integer is required");
        return (unsigned long long)-1;
    }
    auto guard = [&]() -> unsigned long long {
        bool ok = false;
        Value v = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return (unsigned long long)-1;
        if (pyl::v_is_bigint(v)) {
            uint64_t u = 0;
            if (pyl::bi_as_u64((pyl::BigInt *)pyl::v_ptr(v), &u))
                return (unsigned long long)u;
            return (unsigned long long)PyLong_AsLongLong(o);
        }
        int64_t iv = 0;
        if (pyl::v_as_int64(*capi::g.vm, v, &iv))
            return (unsigned long long)iv;
        capi::set_pyerr_msg("TypeError: an integer is required");
        return (unsigned long long)-1;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (unsigned long long)-1);
}
Py_ssize_t PyLong_AsSsize_t(PyObject *o) { return (Py_ssize_t)PyLong_AsLongLong(o); }
size_t PyLong_AsSize_t(PyObject *o) { return (size_t)PyLong_AsUnsignedLongLong(o); }
double PyLong_AsDouble(PyObject *o) {
    if (!capi::g.vm)
        return -1.0;
    auto guard = [&]() -> double {
        bool ok = false;
        Value v = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1.0;
        double d = 0;
        if (!pyl::v_as_double(*capi::g.vm, v, &d)) {
            capi::set_pyerr_msg("OverflowError: int too large to convert to float");
            return -1.0;
        }
        return d;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1.0);
}

PyObject *PyBool_FromLong(long v) {
    PyObject *o = v ? capi::py_true() : capi::py_false();
    Py_IncRef(o);
    return o;
}

PyObject *PyFloat_FromDouble(double v) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        Value val = pyl::pyl_float(*capi::g.vm, v);
        pyl::Root<Value> pin(*capi::g.vm, val);
        return capi::value_to_pyobject(*capi::g.vm, pin.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
double PyFloat_AsDouble(PyObject *o) {
    if (!capi::g.vm)
        return -1.0;
    auto guard = [&]() -> double {
        bool ok = false;
        Value v = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1.0;
        double d = 0;
        if (!pyl::v_as_double(*capi::g.vm, v, &d)) {
            capi::set_pyerr_msg("TypeError: must be real number");
            return -1.0;
        }
        return d;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1.0);
}
double PyFloat_GetMax(void) { return DBL_MAX; }
double PyFloat_GetMin(void) { return DBL_MIN; }

// ---------------- unicode ----------------
PyObject *PyUnicode_FromStringAndSize(const char *u, Py_ssize_t size) {
    if (!capi::g.vm)
        return nullptr;
    if (size < 0) {
        if (!u) {
            capi::set_pyerr_msg("TypeError: NULL string");
            return nullptr;
        }
        size = (Py_ssize_t)strlen(u);
    }
    if (!u && size > 0) {
        capi::set_pyerr_msg("TypeError: NULL string with size");
        return nullptr;
    }
    if (size > (Py_ssize_t)UINT32_MAX) {
        capi::set_pyerr_msg("OverflowError: string too large");
        return nullptr;
    }
    auto guard = [&]() -> PyObject * {
        pyl::Str *s = pyl::pyl_str_new(*capi::g.vm, u ? u : "", (uint32_t)size, false);
        Value sv = pyl::v_ptrv(s);
        pyl::Root<Value> pin(*capi::g.vm, sv);
        return capi::make_unicode_pyobj(*capi::g.vm, pin.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
PyObject *PyUnicode_FromString(const char *u) {
    if (!u) {
        capi::set_pyerr_msg("TypeError: NULL string");
        return nullptr;
    }
    return PyUnicode_FromStringAndSize(u, (Py_ssize_t)strlen(u));
}
PyObject *PyUnicode_FromObject(PyObject *o) {
    if (!o) {
        capi::set_pyerr_msg("TypeError: NULL object");
        return nullptr;
    }
    if (o->ob_type == &PyUnicode_Type) {
        Py_IncRef(o);
        return o;
    }
    capi::set_pyerr_msg("TypeError: expected str");
    return nullptr;
}
PyObject *PyUnicode_DecodeUTF8(const char *s, Py_ssize_t size, const char *errors) {
    (void)errors;
    return PyUnicode_FromStringAndSize(s, size);
}
const char *PyUnicode_AsUTF8AndSize(PyObject *unicode, Py_ssize_t *size) {
    if (!unicode || unicode->ob_type != &PyUnicode_Type) {
        if (size)
            *size = 0;
        capi::set_pyerr_msg("TypeError: expected str");
        return nullptr;
    }
    auto *a = (CapiExtASCII *)unicode;
    if (a->state.raw & (1u << 6)) { // ascii compact
        Py_ssize_t n = a->length;
        if (size)
            *size = n;
        return (const char *)unicode + sizeof(CapiExtASCII);
    }
    auto *c = (CapiExtCompactUnicode *)unicode;
    if (size)
        *size = c->utf8_length;
    return c->utf8 ? c->utf8 : "";
}
const char *PyUnicode_AsUTF8(PyObject *unicode) { return PyUnicode_AsUTF8AndSize(unicode, nullptr); }
PyObject *PyUnicode_AsUTF8String(PyObject *unicode) {
    Py_ssize_t n = 0;
    const char *p = PyUnicode_AsUTF8AndSize(unicode, &n);
    if (!p)
        return nullptr;
    return PyBytes_FromStringAndSize(p, n);
}
PyObject *PyUnicode_DecodeFSDefault(const char *s) {
    return PyUnicode_FromString(s ? s : "");
}
PyObject *PyUnicode_DecodeFSDefaultAndSize(const char *s, Py_ssize_t size) {
    return PyUnicode_FromStringAndSize(s, size);
}
PyObject *PyUnicode_EncodeFSDefault(PyObject *unicode) {
    return PyUnicode_AsUTF8String(unicode);
}
PyObject *PyUnicode_AsEncodedString(PyObject *unicode, const char *encoding, const char *errors) {
    if (!unicode || unicode->ob_type != &PyUnicode_Type) {
        capi::set_pyerr_msg("TypeError: expected str");
        return nullptr;
    }
    if (!encoding || strcmp(encoding, "utf-8") == 0 || strcmp(encoding, "utf8") == 0 ||
        strcmp(encoding, "UTF-8") == 0) {
        return PyUnicode_AsUTF8String(unicode);
    }
    return PyObject_CallMethod(unicode, "encode", "ss", encoding, errors ? errors : "strict");
}
PyObject *PyUnicode_FromKindAndData(int kind, const void *buffer, Py_ssize_t size) {
    if (size < 0 || (!buffer && size > 0)) {
        capi::set_pyerr_msg("ValueError: invalid string size or buffer");
        return nullptr;
    }
    std::string utf8;
    auto push_cp = [&](uint32_t cp) {
        if (cp <= 0x7Fu) {
            utf8.push_back((char)cp);
        } else if (cp <= 0x7FFu) {
            utf8.push_back((char)(0xC0u | (cp >> 6)));
            utf8.push_back((char)(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            utf8.push_back((char)(0xE0u | (cp >> 12)));
            utf8.push_back((char)(0x80u | ((cp >> 6) & 0x3Fu)));
            utf8.push_back((char)(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            utf8.push_back((char)(0xF0u | (cp >> 18)));
            utf8.push_back((char)(0x80u | ((cp >> 12) & 0x3Fu)));
            utf8.push_back((char)(0x80u | ((cp >> 6) & 0x3Fu)));
            utf8.push_back((char)(0x80u | (cp & 0x3Fu)));
        }
    };
    if (kind == PyUnicode_1BYTE_KIND) {
        const auto *p = (const uint8_t *)buffer;
        utf8.reserve((size_t)size);
        for (Py_ssize_t i = 0; i < size; ++i)
            push_cp(p[i]);
    } else if (kind == PyUnicode_2BYTE_KIND) {
        const auto *p = (const uint16_t *)buffer;
        utf8.reserve((size_t)size * 2);
        for (Py_ssize_t i = 0; i < size; ++i)
            push_cp(p[i]);
    } else if (kind == PyUnicode_4BYTE_KIND) {
        const auto *p = (const uint32_t *)buffer;
        utf8.reserve((size_t)size * 3);
        for (Py_ssize_t i = 0; i < size; ++i)
            push_cp(p[i]);
    } else {
        capi::set_pyerr_msg("SystemError: invalid Unicode kind");
        return nullptr;
    }
    return PyUnicode_FromStringAndSize(utf8.data(), (Py_ssize_t)utf8.size());
}
void PyUnicode_InternInPlace(PyObject **unicode) {
    (void)unicode;
}
Py_ssize_t PyUnicode_GetLength(PyObject *unicode) {
    if (!unicode || unicode->ob_type != &PyUnicode_Type) {
        capi::set_pyerr_msg("TypeError: expected str");
        return -1;
    }
    auto *a = (CapiExtASCII *)unicode;
    return a->length;
}
Py_ssize_t PyUnicode_GetSize(PyObject *unicode) { return PyUnicode_GetLength(unicode); }
int PyUnicode_Compare(PyObject *left, PyObject *right) {
    Py_ssize_t ln = 0, rn = 0;
    const char *l = PyUnicode_AsUTF8AndSize(left, &ln);
    if (!l)
        return -1;
    const char *r = PyUnicode_AsUTF8AndSize(right, &rn);
    if (!r)
        return -1;
    Py_ssize_t m = ln < rn ? ln : rn;
    int c = memcmp(l, r, (size_t)m);
    if (c != 0)
        return c < 0 ? -1 : 1;
    return ln < rn ? -1 : (ln > rn ? 1 : 0);
}
int PyUnicode_CompareWithASCIIString(PyObject *unicode, const char *string) {
    Py_ssize_t n = 0;
    const char *p = PyUnicode_AsUTF8AndSize(unicode, &n);
    if (!p)
        return -1;
    if (!string)
        string = "";
    size_t sn = strlen(string);
    size_t m = (size_t)n < sn ? (size_t)n : sn;
    int c = memcmp(p, string, m);
    if (c != 0)
        return c < 0 ? -1 : 1;
    return (size_t)n < sn ? -1 : ((size_t)n > sn ? 1 : 0);
}
int PyUnicode_EqualToUTF8AndSize(PyObject *unicode, const char *string, Py_ssize_t size) {
    Py_ssize_t n = 0;
    const char *p = PyUnicode_AsUTF8AndSize(unicode, &n);
    if (!p)
        return 0;
    if (size < 0)
        return 0;
    if (n != size)
        return 0;
    if (size == 0)
        return 1;
    return memcmp(p, string, (size_t)size) == 0 ? 1 : 0;
}
int PyUnicode_EqualToUTF8(PyObject *unicode, const char *string) {
    return PyUnicode_EqualToUTF8AndSize(unicode, string, string ? (Py_ssize_t)strlen(string) : -1);
}
PyObject *PyUnicode_Concat(PyObject *left, PyObject *right) {
    Py_ssize_t ln = 0, rn = 0;
    const char *l = PyUnicode_AsUTF8AndSize(left, &ln);
    if (!l)
        return nullptr;
    const char *r = PyUnicode_AsUTF8AndSize(right, &rn);
    if (!r)
        return nullptr;
    std::string s;
    s.reserve((size_t)(ln + rn));
    s.append(l, (size_t)ln);
    s.append(r, (size_t)rn);
    return PyUnicode_FromStringAndSize(s.data(), (Py_ssize_t)s.size());
}
} // extern "C"

namespace capi {
std::string format_python_va(const char *format, va_list ap) {
    std::string out;
    va_list copy;
    va_copy(copy, ap);
    for (const char *p = format; *p; ++p) {
        if (*p != '%') {
            out.push_back(*p);
            continue;
        }
        ++p;
        if (*p == '%') {
            out.push_back('%');
            continue;
        }
        int len_mod = 0; // 0=int, 1=long, 2=long long, 3=size_t/ssize_t
        if (*p == 'l') {
            ++p;
            if (*p == 'l') {
                len_mod = 2;
                ++p;
            } else {
                len_mod = 1;
            }
        } else if (*p == 'z' || *p == 't' || *p == 'j') {
            len_mod = 3;
            ++p;
        }
        if (*p == 's') {
            const char *s = va_arg(copy, const char *);
            out.append(s ? s : "(null)");
        } else if (*p == 'd' || *p == 'i') {
            long long v = (len_mod == 2) ? va_arg(copy, long long)
                        : (len_mod == 3) ? (long long)va_arg(copy, Py_ssize_t)
                        : (len_mod == 1) ? (long long)va_arg(copy, long)
                                         : (long long)va_arg(copy, int);
            out.append(std::to_string(v));
        } else if (*p == 'u' || *p == 'x' || *p == 'X' || *p == 'o') {
            unsigned long long v = (len_mod == 2) ? va_arg(copy, unsigned long long)
                                 : (len_mod == 3) ? (unsigned long long)va_arg(copy, size_t)
                                 : (len_mod == 1) ? (unsigned long long)va_arg(copy, unsigned long)
                                                  : (unsigned long long)va_arg(copy, unsigned int);
            char buf[64];
            snprintf(buf, sizeof(buf),
                     (*p == 'u') ? "%llu" : (*p == 'x') ? "%llx" : (*p == 'X') ? "%llX" : "%llo", v);
            out.append(buf);
        } else if (*p == 'p') {
            void *ptr = va_arg(copy, void *);
            char buf[32];
            snprintf(buf, sizeof(buf), "%p", ptr);
            out.append(buf);
        } else if (*p == 'f' || *p == 'g' || *p == 'e' || *p == 'F') {
            double d = va_arg(copy, double);
            char buf[128];
            snprintf(buf, sizeof(buf), "%g", d);
            out.append(buf);
        } else if (*p == 'c') {
            int c = va_arg(copy, int);
            out.push_back((char)c);
        } else if (*p == 'R' || *p == 'S' || *p == 'U' || *p == 'O' || *p == 'A') {
            PyObject *o = va_arg(copy, PyObject *);
            if (!o) {
                out.append("<NULL>");
            } else {
                PyObject *s = (*p == 'R') ? PyObject_Repr(o) : PyObject_Str(o);
                if (s) {
                    const char *u = PyUnicode_AsUTF8(s);
                    if (u)
                        out.append(u);
                    Py_DecRef(s);
                } else {
                    clear_pyerr();
                    out.append("<err>");
                }
            }
        } else if (*p == 0) {
            break;
        } else {
            out.push_back('%');
            out.push_back(*p);
        }
    }
    va_end(copy);
    return out;
}
} // namespace capi

extern "C" {

PyObject *PyUnicode_FromFormat(const char *format, ...) {
    if (!format) {
        capi::set_pyerr_msg("TypeError: NULL format");
        return nullptr;
    }
    va_list ap;
    va_start(ap, format);
    std::string out = capi::format_python_va(format, ap);
    va_end(ap);
    return PyUnicode_FromStringAndSize(out.data(), (Py_ssize_t)out.size());
}

// ---------------- bytes ----------------
PyObject *PyBytes_FromStringAndSize(const char *v, Py_ssize_t len) {
    if (!capi::g.vm)
        return nullptr;
    if (len < 0) {
        if (!v) {
            capi::set_pyerr_msg("TypeError: NULL bytes");
            return nullptr;
        }
        len = (Py_ssize_t)strlen(v);
    }
    if (len > (Py_ssize_t)UINT32_MAX) {
        capi::set_pyerr_msg("OverflowError: bytes too large");
        return nullptr;
    }
    auto guard = [&]() -> PyObject * {
        pyl::Bytes *b = nullptr;
        if (v || len == 0) {
            b = pyl::pyl_new_bytes(*capi::g.vm, v ? v : "", (uint32_t)len);
        } else {
            std::string zeros((size_t)len, '\0');
            b = pyl::pyl_new_bytes(*capi::g.vm, zeros.data(), (uint32_t)len);
        }
        Value bv = pyl::v_ptrv(b);
        pyl::Root<Value> pin(*capi::g.vm, bv);
        return capi::make_bytes_pyobj(*capi::g.vm, pin.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
PyObject *PyBytes_FromString(const char *v) {
    if (!v) {
        capi::set_pyerr_msg("TypeError: NULL string");
        return nullptr;
    }
    return PyBytes_FromStringAndSize(v, (Py_ssize_t)strlen(v));
}
char *PyBytes_AsString(PyObject *o) {
    if (!o) {
        capi::set_pyerr_msg("TypeError: expected bytes");
        return nullptr;
    }
    if (o->ob_type == &PyByteArray_Type)
        return PyByteArray_AsString(o);
    if (o->ob_type != &PyBytes_Type) {
        capi::set_pyerr_msg("TypeError: expected bytes");
        return nullptr;
    }
    return ((CapiExtBytes *)o)->ob_sval;
}
int PyBytes_AsStringAndSize(PyObject *obj, char **buffer, Py_ssize_t *length) {
    if (!obj) {
        capi::set_pyerr_msg("TypeError: expected bytes");
        return -1;
    }
    if (obj->ob_type == &PyByteArray_Type) {
        auto *ba = (CapiExtByteArray *)obj;
        if (buffer)
            *buffer = ba->ob_start ? ba->ob_start : ba->ob_bytes;
        if (length)
            *length = ba->ob_base.ob_size;
        return 0;
    }
    if (obj->ob_type != &PyBytes_Type) {
        capi::set_pyerr_msg("TypeError: expected bytes");
        return -1;
    }
    auto *b = (CapiExtBytes *)obj;
    if (buffer)
        *buffer = b->ob_sval;
    if (length)
        *length = b->ob_base.ob_size;
    return 0;
}
Py_ssize_t PyBytes_Size(PyObject *o) {
    if (!o) {
        capi::set_pyerr_msg("TypeError: expected bytes");
        return -1;
    }
    if (o->ob_type == &PyByteArray_Type)
        return ((CapiExtByteArray *)o)->ob_base.ob_size;
    if (o->ob_type != &PyBytes_Type) {
        capi::set_pyerr_msg("TypeError: expected bytes");
        return -1;
    }
    return ((CapiExtBytes *)o)->ob_base.ob_size;
}
PyObject *PyByteArray_FromStringAndSize(const char *string, Py_ssize_t len) {
    if (len < 0) {
        capi::set_pyerr_msg("ValueError: negative count");
        return nullptr;
    }
    auto *ba = (CapiExtByteArray *)calloc(1, sizeof(CapiExtByteArray));
    if (!ba) {
        capi::set_pyerr_no_memory();
        return nullptr;
    }
    size_t alloc_sz = (size_t)len + 1;
    char *buf = (char *)calloc(1, alloc_sz);
    if (!buf) {
        free(ba);
        capi::set_pyerr_no_memory();
        return nullptr;
    }
    if (string && len > 0)
        memcpy(buf, string, (size_t)len);
    ba->ob_base.ob_base.ob_refcnt = 1;
    ba->ob_base.ob_base.ob_type = &PyByteArray_Type;
    ba->ob_base.ob_size = len;
    ba->ob_alloc = (Py_ssize_t)alloc_sz;
    ba->ob_bytes = buf;
    ba->ob_start = buf;
    ba->ob_exports = 0;
    capi::ObjMeta &m = capi::ensure_meta((PyObject *)ba);
    m.kind = capi::CK_BYTEARRAY;
    return (PyObject *)ba;
}
char *PyByteArray_AsString(PyObject *o) {
    if (!o || o->ob_type != &PyByteArray_Type) {
        capi::set_pyerr_msg("TypeError: expected bytearray");
        return nullptr;
    }
    auto *ba = (CapiExtByteArray *)o;
    return ba->ob_start ? ba->ob_start : ba->ob_bytes;
}
Py_ssize_t PyByteArray_Size(PyObject *o) {
    if (!o || o->ob_type != &PyByteArray_Type) {
        capi::set_pyerr_msg("TypeError: expected bytearray");
        return -1;
    }
    return ((CapiExtByteArray *)o)->ob_base.ob_size;
}

// ---------------- lists ----------------
PyObject *PyList_New(Py_ssize_t len) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * { return capi::make_list_new(*capi::g.vm, len); };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
Py_ssize_t PyList_Size(PyObject *o) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    return ((CapiExtList *)o)->ob_base.ob_size;
}
PyObject *PyList_GetItem(PyObject *o, Py_ssize_t i) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return nullptr;
    }
    auto *lo = (CapiExtList *)o;
    if (i < 0 || i >= lo->ob_base.ob_size) {
        capi::set_pyerr_msg("IndexError: list index out of range");
        return nullptr;
    }
    return lo->ob_item[i];
}
int PyList_SetItem(PyObject *o, Py_ssize_t i, PyObject *item) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        if (item)
            Py_DecRef(item);
        return -1;
    }
    auto *lo = (CapiExtList *)o;
    if (i < 0 || i >= lo->ob_base.ob_size) {
        capi::set_pyerr_msg("IndexError: list assignment index out of range");
        if (item)
            Py_DecRef(item);
        return -1;
    }
    if (lo->ob_item[i])
        Py_DecRef(lo->ob_item[i]);
    lo->ob_item[i] = item;
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_list_to_value(o); return 0; }, -1);
    return 0;
}
int PyList_Append(PyObject *o, PyObject *item) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    if (!item) {
        capi::set_pyerr_msg("TypeError: NULL item");
        return -1;
    }
    auto *lo = (CapiExtList *)o;
    if (lo->ob_base.ob_size >= lo->allocated) {
        Py_ssize_t ncap = lo->allocated ? lo->allocated * 2 : 8;
        PyObject **ni = (PyObject **)realloc(lo->ob_item, (size_t)ncap * sizeof(PyObject *));
        if (!ni) {
            capi::set_pyerr_no_memory();
            return -1;
        }
        for (Py_ssize_t i = lo->allocated; i < ncap; ++i)
            ni[i] = nullptr;
        lo->ob_item = ni;
        lo->allocated = ncap;
    }
    Py_IncRef(item);
    lo->ob_item[lo->ob_base.ob_size++] = item;
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_list_to_value(o); return 0; }, -1);
    return 0;
}
int PyList_Insert(PyObject *o, Py_ssize_t where, PyObject *item) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    if (!item) {
        capi::set_pyerr_msg("TypeError: NULL item");
        return -1;
    }
    auto *lo = (CapiExtList *)o;
    Py_ssize_t n = lo->ob_base.ob_size;
    if (where < 0)
        where += n;
    if (where < 0)
        where = 0;
    if (where > n)
        where = n;
    if (n >= lo->allocated) {
        Py_ssize_t ncap = lo->allocated ? lo->allocated * 2 : 8;
        if (ncap < n + 1)
            ncap = n + 1;
        PyObject **ni = (PyObject **)realloc(lo->ob_item, (size_t)ncap * sizeof(PyObject *));
        if (!ni) {
            capi::set_pyerr_no_memory();
            return -1;
        }
        for (Py_ssize_t i = lo->allocated; i < ncap; ++i)
            ni[i] = nullptr;
        lo->ob_item = ni;
        lo->allocated = ncap;
    }
    memmove(&lo->ob_item[where + 1], &lo->ob_item[where], (size_t)(n - where) * sizeof(PyObject *));
    Py_IncRef(item);
    lo->ob_item[where] = item;
    lo->ob_base.ob_size = n + 1;
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_list_to_value(o); return 0; }, -1);
    return 0;
}
int PyList_Clear(PyObject *o) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    auto *lo = (CapiExtList *)o;
    for (Py_ssize_t i = 0; i < lo->ob_base.ob_size; ++i) {
        if (lo->ob_item[i]) {
            Py_DecRef(lo->ob_item[i]);
            lo->ob_item[i] = nullptr;
        }
    }
    lo->ob_base.ob_size = 0;
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_list_to_value(o); return 0; }, -1);
    return 0;
}
int PyList_Reverse(PyObject *o) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    auto *lo = (CapiExtList *)o;
    Py_ssize_t n = lo->ob_base.ob_size;
    for (Py_ssize_t i = 0; i < n / 2; ++i) {
        PyObject *t = lo->ob_item[i];
        lo->ob_item[i] = lo->ob_item[n - 1 - i];
        lo->ob_item[n - 1 - i] = t;
    }
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_list_to_value(o); return 0; }, -1);
    return 0;
}
PyObject *PyList_GetSlice(PyObject *o, Py_ssize_t low, Py_ssize_t high) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return nullptr;
    }
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * { return capi::make_list_from_value_slice(*capi::g.vm, o, low, high); };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
int PyList_SetSlice(PyObject *o, Py_ssize_t low, Py_ssize_t high, PyObject *list) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    auto *lo = (CapiExtList *)o;
    Py_ssize_t n = lo->ob_base.ob_size;
    if (low < 0)
        low = 0;
    if (high > n)
        high = n;
    if (high < low)
        high = low;
    std::vector<PyObject *> repl;
    if (list) {
        if (list->ob_type != &PyList_Type) {
            capi::set_pyerr_msg("TypeError: expected list");
            return -1;
        }
        auto *rl = (CapiExtList *)list;
        for (Py_ssize_t i = 0; i < rl->ob_base.ob_size; ++i) {
            if (rl->ob_item[i])
                Py_IncRef(rl->ob_item[i]);
            repl.push_back(rl->ob_item[i]);
        }
    }
    Py_ssize_t newn = n - (high - low) + (Py_ssize_t)repl.size();
    if (newn > lo->allocated) {
        Py_ssize_t ncap = newn < 8 ? 8 : newn * 2;
        PyObject **ni = (PyObject **)realloc(lo->ob_item, (size_t)ncap * sizeof(PyObject *));
        if (!ni) {
            for (PyObject *p : repl)
                if (p)
                    Py_DecRef(p);
            capi::set_pyerr_no_memory();
            return -1;
        }
        for (Py_ssize_t i = lo->allocated; i < ncap; ++i)
            ni[i] = nullptr;
        lo->ob_item = ni;
        lo->allocated = ncap;
    }
    for (Py_ssize_t i = low; i < high; ++i) {
        if (lo->ob_item[i]) {
            Py_DecRef(lo->ob_item[i]);
            lo->ob_item[i] = nullptr;
        }
    }
    Py_ssize_t tail = n - high;
    memmove(&lo->ob_item[low + repl.size()], &lo->ob_item[high], (size_t)tail * sizeof(PyObject *));
    for (size_t i = 0; i < repl.size(); ++i)
        lo->ob_item[low + (Py_ssize_t)i] = repl[i];
    lo->ob_base.ob_size = newn;
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_list_to_value(o); return 0; }, -1);
    return 0;
}
PyObject *PyList_AsTuple(PyObject *o) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return nullptr;
    }
    auto *lo = (CapiExtList *)o;
    Py_ssize_t n = lo->ob_base.ob_size;
    PyObject *t = capi::make_tuple_new(n);
    if (!t)
        return nullptr;
    auto *to = (CapiExtTuple *)t;
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject *it = lo->ob_item[i];
        if (!it)
            it = capi::py_none();
        Py_IncRef(it);
        to->ob_item[i] = it;
    }
    return t;
}
int PyList_Extend(PyObject *o, PyObject *iterable) {
    if (!o || o->ob_type != &PyList_Type) {
        capi::set_pyerr_msg("TypeError: expected list");
        return -1;
    }
    PyObject *it = PyObject_GetIter(iterable);
    if (!it)
        return -1;
    for (;;) {
        PyObject *item = PyIter_Next(it);
        if (!item) {
            if (PyErr_Occurred()) {
                Py_DecRef(it);
                return -1;
            }
            break;
        }
        int rc = PyList_Append(o, item);
        Py_DecRef(item);
        if (rc != 0) {
            Py_DecRef(it);
            return -1;
        }
    }
    Py_DecRef(it);
    return 0;
}

// ---------------- tuples ----------------
PyObject *PyTuple_New(Py_ssize_t len) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * { return capi::make_tuple_new(len); };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
Py_ssize_t PyTuple_Size(PyObject *o) {
    if (!o || o->ob_type != &PyTuple_Type) {
        capi::set_pyerr_msg("TypeError: expected tuple");
        return -1;
    }
    return ((CapiExtTuple *)o)->ob_base.ob_size;
}
PyObject *PyTuple_GetItem(PyObject *o, Py_ssize_t i) {
    if (!o || o->ob_type != &PyTuple_Type) {
        capi::set_pyerr_msg("TypeError: expected tuple");
        return nullptr;
    }
    auto *t = (CapiExtTuple *)o;
    if (i < 0 || i >= t->ob_base.ob_size) {
        capi::set_pyerr_msg("IndexError: tuple index out of range");
        return nullptr;
    }
    return t->ob_item[i];
}
int PyTuple_SetItem(PyObject *o, Py_ssize_t i, PyObject *item) {
    if (!o || o->ob_type != &PyTuple_Type) {
        capi::set_pyerr_msg("TypeError: expected tuple");
        if (item)
            Py_DecRef(item);
        return -1;
    }
    auto *t = (CapiExtTuple *)o;
    if (i < 0 || i >= t->ob_base.ob_size) {
        capi::set_pyerr_msg("IndexError: tuple assignment index out of range");
        if (item)
            Py_DecRef(item);
        return -1;
    }
    if (t->ob_item[i])
        Py_DecRef(t->ob_item[i]);
    t->ob_item[i] = item;
    return 0;
}
PyObject *PyTuple_GetSlice(PyObject *o, Py_ssize_t low, Py_ssize_t high) {
    if (!o || o->ob_type != &PyTuple_Type) {
        capi::set_pyerr_msg("TypeError: expected tuple");
        return nullptr;
    }
    auto *t = (CapiExtTuple *)o;
    Py_ssize_t n = t->ob_base.ob_size;
    if (low < 0)
        low = 0;
    if (high > n)
        high = n;
    if (high < low)
        high = low;
    PyObject *out = capi::make_tuple_new(high - low);
    if (!out)
        return nullptr;
    auto *oo = (CapiExtTuple *)out;
    for (Py_ssize_t i = 0; i < high - low; ++i) {
        PyObject *it = t->ob_item[low + i];
        if (!it)
            it = capi::py_none();
        Py_IncRef(it);
        oo->ob_item[i] = it;
    }
    return out;
}
PyObject *PyTuple_Pack(Py_ssize_t n, ...) {
    PyObject *t = capi::make_tuple_new(n);
    if (!t)
        return nullptr;
    auto *to = (CapiExtTuple *)t;
    va_list ap;
    va_start(ap, n);
    for (Py_ssize_t i = 0; i < n; ++i) {
        PyObject *it = va_arg(ap, PyObject *);
        if (!it)
            it = capi::py_none();
        Py_IncRef(it);
        to->ob_item[i] = it;
    }
    va_end(ap);
    return t;
}
PyObject *PyTuple_FromArray(PyObject *const *array, Py_ssize_t size) {
    PyObject *t = capi::make_tuple_new(size);
    if (!t)
        return nullptr;
    auto *to = (CapiExtTuple *)t;
    for (Py_ssize_t i = 0; i < size; ++i) {
        PyObject *it = array ? array[i] : nullptr;
        if (!it)
            it = capi::py_none();
        Py_IncRef(it);
        to->ob_item[i] = it;
    }
    return t;
}

// ---------------- dicts ----------------
PyObject *PyDict_New(void) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * { return capi::make_dict_new(*capi::g.vm); };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
static PyObject *dict_get_impl(PyObject *mp, PyObject *key, bool *err) {
    if (err)
        *err = false;
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        if (err)
            *err = true;
        return nullptr;
    }
    if (!capi::g.vm) {
        if (err)
            *err = true;
        return nullptr;
    }
    return capi::capi_guard_ret(*capi::g.vm, [&]() -> PyObject * {
        capi::sync_dict_from_value(mp);
        capi::ObjMeta *m = capi::meta_of(mp);
        if (!m) {
            if (err)
                *err = true;
            return nullptr;
        }
        Py_ssize_t idx = capi::dict_find(*capi::g.vm, m, key);
        if (idx == -2) {
            if (err)
                *err = true;
            return nullptr;
        }
        if (idx < 0)
            return nullptr;
        auto *d = (CapiExtDict *)mp;
        d->ma_used = (Py_ssize_t)m->dict_entries.size();
        return m->dict_entries[(size_t)idx].second;
    }, (PyObject *)nullptr);
}
PyObject *PyDict_GetItem(PyObject *mp, PyObject *key) { return dict_get_impl(mp, key, nullptr); }
PyObject *PyDict_GetItemWithError(PyObject *mp, PyObject *key) { return dict_get_impl(mp, key, nullptr); }
int PyDict_GetItemRef(PyObject *mp, PyObject *key, PyObject **result) {
    if (result)
        *result = nullptr;
    bool err = false;
    PyObject *v = dict_get_impl(mp, key, &err);
    if (!v)
        return err ? -1 : 0;
    if (result)
        *result = Py_NewRef(v);
    return 1;
}
PyObject *PyDict_GetItemString(PyObject *dp, const char *key) {
    if (!key)
        return nullptr;
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return nullptr;
    PyObject *r = PyDict_GetItem(dp, k);
    Py_DecRef(k);
    return r;
}
int PyDict_GetItemStringRef(PyObject *dp, const char *key, PyObject **result) {
    if (result)
        *result = nullptr;
    if (!key)
        return 0;
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return -1;
    int rc = PyDict_GetItemRef(dp, k, result);
    Py_DecRef(k);
    return rc;
}
int PyDict_SetItem(PyObject *mp, PyObject *key, PyObject *item) {
    if (!capi::g.vm)
        return -1;
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return -1;
    }
    if (!key || !item) {
        capi::set_pyerr_msg("TypeError: NULL key or value");
        return -1;
    }
    auto guard = [&]() -> int {
        capi::sync_dict_from_value(mp);
        capi::ObjMeta *m = capi::meta_of(mp);
        if (!m)
            return -1;
        Py_ssize_t idx = capi::dict_find(*capi::g.vm, m, key);
        if (idx == -2)
            return -1;
        if (idx >= 0) {
            PyObject *old = m->dict_entries[(size_t)idx].second;
            Py_IncRef(item);
            m->dict_entries[(size_t)idx].second = item;
            if (old)
                Py_DecRef(old);
        } else {
            Py_IncRef(key);
            Py_IncRef(item);
            m->dict_entries.push_back({key, item});
        }
        auto *d = (CapiExtDict *)mp;
        d->ma_used = (Py_ssize_t)m->dict_entries.size();
        capi::sync_dict_to_value(mp);
        return 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}
int PyDict_SetItemString(PyObject *dp, const char *key, PyObject *item) {
    if (!key) {
        capi::set_pyerr_msg("TypeError: NULL key");
        return -1;
    }
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return -1;
    int rc = PyDict_SetItem(dp, k, item);
    Py_DecRef(k);
    return rc;
}
int PyDict_DelItem(PyObject *mp, PyObject *key) {
    if (!capi::g.vm)
        return -1;
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return -1;
    }
    auto guard = [&]() -> int {
        capi::sync_dict_from_value(mp);
        capi::ObjMeta *m = capi::meta_of(mp);
        if (!m)
            return -1;
        Py_ssize_t idx = capi::dict_find(*capi::g.vm, m, key);
        if (idx == -2)
            return -1;
        if (idx < 0) {
            capi::set_pyerr_msg("KeyError");
            return -1;
        }
        PyObject *k = m->dict_entries[(size_t)idx].first;
        PyObject *v = m->dict_entries[(size_t)idx].second;
        m->dict_entries.erase(m->dict_entries.begin() + idx);
        if (k)
            Py_DecRef(k);
        if (v)
            Py_DecRef(v);
        auto *d = (CapiExtDict *)mp;
        d->ma_used = (Py_ssize_t)m->dict_entries.size();
        capi::sync_dict_to_value(mp);
        return 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}
int PyDict_DelItemString(PyObject *dp, const char *key) {
    if (!key) {
        capi::set_pyerr_msg("TypeError: NULL key");
        return -1;
    }
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return -1;
    int rc = PyDict_DelItem(dp, k);
    Py_DecRef(k);
    return rc;
}
int PyDict_Contains(PyObject *mp, PyObject *key) {
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return -1;
    }
    bool err = false;
    PyObject *v = dict_get_impl(mp, key, &err);
    if (err)
        return -1;
    return v ? 1 : 0;
}
int PyDict_ContainsString(PyObject *dp, const char *key) {
    if (!key)
        return 0;
    PyObject *k = PyUnicode_FromString(key);
    if (!k)
        return -1;
    int rc = PyDict_Contains(dp, k);
    Py_DecRef(k);
    return rc;
}
Py_ssize_t PyDict_Size(PyObject *mp) {
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return -1;
    }
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_dict_from_value(mp); return 0; }, -1);
    capi::ObjMeta *m = capi::meta_of(mp);
    if (!m)
        return -1;
    auto *d = (CapiExtDict *)mp;
    d->ma_used = (Py_ssize_t)m->dict_entries.size();
    return d->ma_used;
}
void PyDict_Clear(PyObject *mp) {
    if (!mp || mp->ob_type != &PyDict_Type)
        return;
    capi::ObjMeta *m = capi::meta_of(mp);
    if (m) {
        for (auto &pr : m->dict_entries) {
            if (pr.first)
                Py_DecRef(pr.first);
            if (pr.second)
                Py_DecRef(pr.second);
        }
        m->dict_entries.clear();
    }
    auto *d = (CapiExtDict *)mp;
    d->ma_used = 0;
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_dict_to_value(mp); return 0; }, -1);
}
int PyDict_Next(PyObject *mp, Py_ssize_t *pos, PyObject **key, PyObject **value) {
    if (!mp || mp->ob_type != &PyDict_Type || !pos) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return 0;
    }
    if (*pos == 0 && capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_dict_from_value(mp); return 0; }, -1);
    capi::ObjMeta *m = capi::meta_of(mp);
    if (!m)
        return 0;
    if (*pos < 0)
        *pos = 0;
    if ((size_t)*pos >= m->dict_entries.size())
        return 0;
    auto &pr = m->dict_entries[(size_t)*pos];
    if (key)
        *key = pr.first;
    if (value)
        *value = pr.second;
    (*pos)++;
    return 1;
}
PyObject *PyDict_Keys(PyObject *mp) {
    Py_ssize_t pos = 0;
    PyObject *k = nullptr;
    PyObject *out = PyList_New(0);
    if (!out)
        return nullptr;
    while (PyDict_Next(mp, &pos, &k, nullptr)) {
        if (PyList_Append(out, k) != 0) {
            Py_DecRef(out);
            return nullptr;
        }
    }
    return out;
}
PyObject *PyDict_Values(PyObject *mp) {
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return nullptr;
    }
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_dict_from_value(mp); return 0; }, -1);
    PyObject *out = PyList_New(0);
    if (!out)
        return nullptr;
    capi::ObjMeta *m = capi::meta_of(mp);
    if (m) {
        for (auto &pr : m->dict_entries) {
            if (PyList_Append(out, pr.second) != 0) {
                Py_DecRef(out);
                return nullptr;
            }
        }
    }
    return out;
}
PyObject *PyDict_Items(PyObject *mp) {
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return nullptr;
    }
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_dict_from_value(mp); return 0; }, -1);
    PyObject *out = PyList_New(0);
    if (!out)
        return nullptr;
    capi::ObjMeta *m = capi::meta_of(mp);
    if (m) {
        for (auto &pr : m->dict_entries) {
            PyObject *t = capi::make_tuple_new(2);
            if (!t) {
                Py_DecRef(out);
                return nullptr;
            }
            auto *to = (CapiExtTuple *)t;
            Py_IncRef(pr.first);
            Py_IncRef(pr.second);
            to->ob_item[0] = pr.first;
            to->ob_item[1] = pr.second;
            if (PyList_Append(out, t) != 0) {
                Py_DecRef(t);
                Py_DecRef(out);
                return nullptr;
            }
            Py_DecRef(t);
        }
    }
    return out;
}
PyObject *PyDict_Copy(PyObject *mp) {
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return nullptr;
    }
    if (capi::g.vm)
        capi::capi_guard_ret(*capi::g.vm, [&]() -> int { capi::sync_dict_from_value(mp); return 0; }, -1);
    PyObject *out = PyDict_New();
    if (!out)
        return nullptr;
    capi::ObjMeta *m = capi::meta_of(mp);
    if (m) {
        for (auto &pr : m->dict_entries) {
            if (PyDict_SetItem(out, pr.first, pr.second) != 0) {
                Py_DecRef(out);
                return nullptr;
            }
        }
    }
    return out;
}
int PyDict_Update(PyObject *mp, PyObject *other) {
    if (!mp || mp->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: expected dict");
        return -1;
    }
    if (!other)
        return 0;
    if (other->ob_type == &PyDict_Type) {
        Py_ssize_t pos = 0;
        PyObject *k = nullptr, *v = nullptr;
        while (PyDict_Next(other, &pos, &k, &v)) {
            if (PyDict_SetItem(mp, k, v) != 0)
                return -1;
        }
        return 0;
    }
    PyObject *items = PyObject_GetIter(other);
    if (!items)
        return -1;
    for (;;) {
        PyObject *it = PyIter_Next(items);
        if (!it) {
            if (PyErr_Occurred()) {
                Py_DecRef(items);
                return -1;
            }
            break;
        }
        PyObject *k = PyTuple_GetItem(it, 0);
        PyObject *v = PyTuple_GetItem(it, 1);
        int rc = (k && v) ? PyDict_SetItem(mp, k, v) : -1;
        Py_DecRef(it);
        if (rc != 0) {
            Py_DecRef(items);
            return -1;
        }
    }
    Py_DecRef(items);
    return 0;
}
PyObject *PyDict_SetDefault(PyObject *mp, PyObject *key, PyObject *defaultobj) {
    PyObject *v = PyDict_GetItem(mp, key);
    if (v)
        return v;
    if (PyErr_Occurred())
        return nullptr;
    if (PyDict_SetItem(mp, key, defaultobj) != 0)
        return nullptr;
    return PyDict_GetItem(mp, key);
}

// ---------------- capsules ----------------
PyObject *PyCapsule_New(void *pointer, const char *name, void (*destructor)(PyObject *)) {
    capi::capi_static_init();
    PyObject *o = capi::pyobject_new_raw(&PyCapsule_Type, capi::CK_CAPSULE);
    if (!o)
        return nullptr;
    capi::ObjMeta &m = capi::ensure_meta(o);
    m.kind = capi::CK_CAPSULE;
    m.cap_ptr = pointer;
    if (name) {
        m.cap_name = name;
        m.cap_has_name = true;
    }
    m.cap_dtor = destructor;
    return o;
}
static capi::ObjMeta *capsule_meta(PyObject *capsule) {
    if (!capsule || capsule->ob_type != &PyCapsule_Type)
        return nullptr;
    capi::ObjMeta *m = capi::meta_of(capsule);
    if (!m || m->kind != capi::CK_CAPSULE)
        return nullptr;
    return m;
}
int PyCapsule_IsValid(PyObject *capsule, const char *name) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m)
        return 0;
    if (!name)
        return m->cap_has_name ? 0 : 1;
    if (!m->cap_has_name)
        return 0;
    if (m->cap_name.c_str() == name)
        return 1;
    return m->cap_name == name ? 1 : (strcmp(m->cap_name.c_str(), name) == 0 ? 1 : 0);
}
void *PyCapsule_GetPointer(PyObject *capsule, const char *name) {
    if (!PyCapsule_IsValid(capsule, name)) {
        capi::set_pyerr_msg("ValueError: PyCapsule_GetPointer called with invalid PyCapsule object");
        return nullptr;
    }
    return capsule_meta(capsule)->cap_ptr;
}
const char *PyCapsule_GetName(PyObject *capsule) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return nullptr;
    }
    return m->cap_has_name ? m->cap_name.c_str() : nullptr;
}
void *PyCapsule_GetContext(PyObject *capsule) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return nullptr;
    }
    return m->cap_ctx;
}
void *PyCapsule_GetDestructor(PyObject *capsule) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return nullptr;
    }
    return (void *)m->cap_dtor;
}
int PyCapsule_SetPointer(PyObject *capsule, void *pointer) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return -1;
    }
    m->cap_ptr = pointer;
    return 0;
}
int PyCapsule_SetName(PyObject *capsule, const char *name) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return -1;
    }
    if (name) {
        m->cap_name = name;
        m->cap_has_name = true;
    } else {
        m->cap_has_name = false;
        m->cap_name.clear();
    }
    return 0;
}
int PyCapsule_SetContext(PyObject *capsule, void *context) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return -1;
    }
    m->cap_ctx = context;
    return 0;
}
int PyCapsule_SetDestructor(PyObject *capsule, void (*destructor)(PyObject *)) {
    capi::ObjMeta *m = capsule_meta(capsule);
    if (!m) {
        capi::set_pyerr_msg("ValueError: invalid capsule");
        return -1;
    }
    m->cap_dtor = destructor;
    return 0;
}

// ---------------- numbers ----------------
PyObject *PyNumber_Add(PyObject *a, PyObject *b) { return capi::num_binop(a, b, pyl::OP_ADD); }
PyObject *PyNumber_Subtract(PyObject *a, PyObject *b) { return capi::num_binop(a, b, pyl::OP_SUB); }
PyObject *PyNumber_Multiply(PyObject *a, PyObject *b) { return capi::num_binop(a, b, pyl::OP_MUL); }
PyObject *PyNumber_TrueDivide(PyObject *a, PyObject *b) { return capi::num_binop(a, b, pyl::OP_DIV); }
PyObject *PyNumber_FloorDivide(PyObject *a, PyObject *b) { return capi::num_binop(a, b, pyl::OP_IDIV); }
PyObject *PyNumber_Remainder(PyObject *a, PyObject *b) { return capi::num_binop(a, b, pyl::OP_MOD); }
PyObject *PyNumber_Power(PyObject *a, PyObject *b, PyObject *c) {
    (void)c;
    return capi::num_binop(a, b, pyl::OP_POW);
}
PyObject *PyNumber_Negative(PyObject *a) { return capi::num_unop(a, pyl::OP_NEG); }
PyObject *PyNumber_Positive(PyObject *a) {
    if (!a) {
        capi::set_pyerr_msg("TypeError: NULL object");
        return nullptr;
    }
    Py_IncRef(a);
    return a;
}
PyObject *PyNumber_Absolute(PyObject *o) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        Value v = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        if (pyl::v_is_int(v)) {
            int64_t x = pyl::v_int(v);
            return PyLong_FromLongLong(x < 0 ? -x : x);
        }
        if (pyl::v_is_double(v)) {
            double d = pyl::v_dbl(v);
            return PyFloat_FromDouble(d < 0 ? -d : d);
        }
        capi::set_pyerr_msg("TypeError: bad operand type for abs()");
        return nullptr;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
int PyNumber_Check(PyObject *o) {
    if (!o)
        return 0;
    return (o->ob_type == &PyLong_Type || o->ob_type == &PyBool_Type || o->ob_type == &PyFloat_Type) ? 1 : 0;
}
PyObject *PyNumber_Long(PyObject *o) {
    if (!o)
        return nullptr;
    if (o->ob_type == &PyLong_Type || o->ob_type == &PyBool_Type) {
        Py_IncRef(o);
        return o;
    }
    if (o->ob_type == &PyFloat_Type) {
        auto *f = (CapiExtFloat *)o;
        return PyLong_FromDouble(f->ob_fval);
    }
    capi::set_pyerr_msg("TypeError: int() argument must be a string or a number");
    return nullptr;
}
PyObject *PyNumber_Float(PyObject *o) {
    if (!o)
        return nullptr;
    if (o->ob_type == &PyFloat_Type) {
        Py_IncRef(o);
        return o;
    }
    if (o->ob_type == &PyLong_Type || o->ob_type == &PyBool_Type) {
        double d = PyLong_AsDouble(o);
        if (d == -1.0 && PyErr_Occurred())
            return nullptr;
        return PyFloat_FromDouble(d);
    }
    capi::set_pyerr_msg("TypeError: float() argument must be a string or a number");
    return nullptr;
}
PyObject *PyNumber_Index(PyObject *o) {
    if (!o)
        return nullptr;
    if (o->ob_type == &PyLong_Type || o->ob_type == &PyBool_Type) {
        Py_IncRef(o);
        return o;
    }
    capi::set_pyerr_msg("TypeError: object cannot be interpreted as an integer");
    return nullptr;
}
PyObject *PyNumber_Invert(PyObject *a) { return capi::num_unop(a, pyl::OP_BNOT); }

} // extern "C"
