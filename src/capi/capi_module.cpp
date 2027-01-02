// capi_module.cpp — PyModule_*, PyImport_*, PyMethodDef callbacks,
// PyArg_ParseTuple(AndKeywords), Py_BuildValue, and helper argument builders.
#include "capi_internal.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace capi {

static std::unordered_map<std::string, PyObject *> g_module_cache;

// ---------- generic argument-value builder (Py_BuildValue) ----------
struct BVState {
    const char *p;
    va_list *ap;
    bool err;
};

static PyObject *bv_parse_one(BVState &st);

static void bv_skip_ws(BVState &st) {
    while (*st.p == ' ' || *st.p == '\t' || *st.p == '\n' || *st.p == '\r')
        ++st.p;
}

static PyObject *bv_make_tuple(std::vector<PyObject *> &items) {
    PyObject *t = PyTuple_New((Py_ssize_t)items.size());
    if (!t) {
        for (PyObject *o : items)
            Py_DecRef(o);
        items.clear();
        return nullptr;
    }
    for (size_t i = 0; i < items.size(); ++i) {
        if (PyTuple_SetItem(t, (Py_ssize_t)i, items[i]) != 0) {
            for (size_t j = i + 1; j < items.size(); ++j)
                Py_DecRef(items[j]);
            Py_DecRef(t);
            items.clear();
            return nullptr;
        }
    }
    items.clear();
    return t;
}

static PyObject *bv_make_list(std::vector<PyObject *> &items) {
    PyObject *l = PyList_New((Py_ssize_t)items.size());
    if (!l) {
        for (PyObject *o : items)
            if (o)
                Py_DecRef(o);
        return nullptr;
    }
    for (size_t i = 0; i < items.size(); ++i) {
        PyObject *o = items[i];
        if (!o) {
            o = py_none();
            Py_IncRef(o);
        }
        if (PyList_SetItem(l, (Py_ssize_t)i, o) != 0) {
            for (size_t j = i + 1; j < items.size(); ++j)
                if (items[j])
                    Py_DecRef(items[j]);
            Py_DecRef(l);
            return nullptr;
        }
    }
    items.clear();
    return l;
}

static PyObject *bv_parse_one(BVState &st) {
    if (st.err)
        return nullptr;
    bv_skip_ws(st);
    char c = *st.p;
    if (!c) {
        st.err = true;
        set_pyerr_msg("SystemError: bad format string in Py_BuildValue");
        return nullptr;
    }
    if (c == '(' || c == '[' || c == '{') {
        ++st.p;
        char close = (c == '(') ? ')' : (c == '[') ? ']' : '}';
        if (c == '{') {
            PyObject *d = PyDict_New();
            if (!d) {
                st.err = true;
                return nullptr;
            }
            for (;;) {
                bv_skip_ws(st);
                if (*st.p == close) {
                    ++st.p;
                    break;
                }
                if (*st.p == ',' || *st.p == ':') {
                    ++st.p;
                    continue;
                }
                if (!*st.p) {
                    st.err = true;
                    set_pyerr_msg("SystemError: unmatched '{' in Py_BuildValue");
                    Py_DecRef(d);
                    return nullptr;
                }
                PyObject *k = bv_parse_one(st);
                if (!k) {
                    Py_DecRef(d);
                    return nullptr;
                }
                bv_skip_ws(st);
                if (*st.p == ':' || *st.p == ',')
                    ++st.p;
                PyObject *v = bv_parse_one(st);
                if (!v) {
                    Py_DecRef(k);
                    Py_DecRef(d);
                    return nullptr;
                }
                int rc = PyDict_SetItem(d, k, v);
                Py_DecRef(k);
                Py_DecRef(v);
                if (rc != 0) {
                    Py_DecRef(d);
                    return nullptr;
                }
            }
            return d;
        }
        std::vector<PyObject *> items;
        for (;;) {
            bv_skip_ws(st);
            if (*st.p == close) {
                ++st.p;
                break;
            }
            if (*st.p == ',') {
                ++st.p;
                continue;
            }
            if (!*st.p) {
                st.err = true;
                set_pyerr_msg("SystemError: unmatched group in Py_BuildValue");
                for (PyObject *o : items)
                    Py_DecRef(o);
                return nullptr;
            }
            PyObject *it = bv_parse_one(st);
            if (!it) {
                for (PyObject *o : items)
                    Py_DecRef(o);
                return nullptr;
            }
            items.push_back(it);
        }
        return (c == '(') ? bv_make_tuple(items) : bv_make_list(items);
    }
    ++st.p;
    bool hash = false;
    if (*st.p == '#') {
        hash = true;
        ++st.p;
    }
    switch (c) {
    case 's':
    case 'z':
    case 'u': {
        const char *s = va_arg(*st.ap, const char *);
        if (hash) {
            Py_ssize_t n = va_arg(*st.ap, Py_ssize_t);
            if (!s)
                return hash ? Py_NewRef(py_none()) : Py_NewRef(py_none());
            if (n < 0)
                n = (Py_ssize_t)strlen(s);
            return PyUnicode_FromStringAndSize(s, n);
        }
        if (!s)
            return Py_NewRef(py_none());
        return PyUnicode_FromString(s);
    }
    case 'y': {
        const char *s = va_arg(*st.ap, const char *);
        if (hash) {
            Py_ssize_t n = va_arg(*st.ap, Py_ssize_t);
            if (!s)
                return Py_NewRef(py_none());
            if (n < 0)
                n = (Py_ssize_t)strlen(s);
            return PyBytes_FromStringAndSize(s, n);
        }
        if (!s)
            return Py_NewRef(py_none());
        return PyBytes_FromString(s);
    }
    case 'O':
        if (*st.p == '!') {
            ++st.p;
            PyObject *obj = va_arg(*st.ap, PyObject *);
            PyTypeObject *tp = va_arg(*st.ap, PyTypeObject *);
            if (!obj)
                obj = py_none();
            if (tp && obj->ob_type != tp && !PyType_IsSubtype(obj->ob_type, tp)) {
                st.err = true;
                set_pyerr_msg("TypeError: object has wrong type");
                return nullptr;
            }
            return Py_NewRef(obj);
        }
        if (*st.p == '&') {
            ++st.p;
            void *converter = va_arg(*st.ap, void *);
            void *addr = va_arg(*st.ap, void *);
            (void)converter;
            (void)addr;
            st.err = true;
            set_pyerr_msg("NotImplementedError: O& build format");
            return nullptr;
        } else {
            PyObject *obj = va_arg(*st.ap, PyObject *);
            if (!obj)
                obj = py_none();
            return Py_NewRef(obj);
        }
    case 'N': {
        PyObject *obj = va_arg(*st.ap, PyObject *);
        return obj ? obj : Py_NewRef(py_none());
    }
    case 'U': {
        PyObject *obj = va_arg(*st.ap, PyObject *);
        if (!obj)
            return Py_NewRef(py_none());
        return Py_NewRef(obj);
    }
    case 'b': {
        signed char v = (signed char)va_arg(*st.ap, int);
        return PyLong_FromLong((long)v);
    }
    case 'B': {
        unsigned char v = (unsigned char)va_arg(*st.ap, unsigned int);
        return PyLong_FromLong((long)v);
    }
    case 'h': {
        short v = (short)va_arg(*st.ap, int);
        return PyLong_FromLong((long)v);
    }
    case 'H': {
        unsigned short v = (unsigned short)va_arg(*st.ap, unsigned int);
        return PyLong_FromLong((long)v);
    }
    case 'i': {
        int v = va_arg(*st.ap, int);
        return PyLong_FromLong((long)v);
    }
    case 'I': {
        unsigned int v = va_arg(*st.ap, unsigned int);
        return PyLong_FromUnsignedLong((unsigned long)v);
    }
    case 'l': {
        long v = va_arg(*st.ap, long);
        return PyLong_FromLong(v);
    }
    case 'k': {
        unsigned long v = va_arg(*st.ap, unsigned long);
        return PyLong_FromUnsignedLong(v);
    }
    case 'L': {
        long long v = va_arg(*st.ap, long long);
        return PyLong_FromLongLong(v);
    }
    case 'K': {
        unsigned long long v = va_arg(*st.ap, unsigned long long);
        return PyLong_FromUnsignedLongLong(v);
    }
    case 'n': {
        Py_ssize_t v = va_arg(*st.ap, Py_ssize_t);
        return PyLong_FromSsize_t(v);
    }
    case 'p': {
        int v = va_arg(*st.ap, int);
        return PyBool_FromLong(v != 0);
    }
    case 'f': {
        double v = (double)va_arg(*st.ap, double);
        return PyFloat_FromDouble(v);
    }
    case 'd': {
        double v = va_arg(*st.ap, double);
        return PyFloat_FromDouble(v);
    }
    case 'c': {
        int v = va_arg(*st.ap, int);
        char buf[1] = {(char)v};
        return PyBytes_FromStringAndSize(buf, 1);
    }
    default:
        st.err = true;
        set_pyerr_msg("SystemError: bad format char in Py_BuildValue");
        return nullptr;
    }
}

static PyObject *build_value_va(const char *format, va_list ap) {
    if (!format) {
        set_pyerr_msg("TypeError: NULL format");
        return nullptr;
    }
    va_list copy;
    va_copy(copy, ap);
    BVState st{format, &copy, false};
    std::vector<PyObject *> items;
    bv_skip_ws(st);
    while (*st.p && *st.p != ':') {
        if (*st.p == ',') {
            ++st.p;
            continue;
        }
        PyObject *v = bv_parse_one(st);
        if (!v) {
            for (PyObject *o : items)
                Py_DecRef(o);
            va_end(copy);
            return nullptr;
        }
        items.push_back(v);
        bv_skip_ws(st);
    }
    va_end(copy);
    if (items.empty()) {
        return Py_NewRef(py_none());
    }
    if (items.size() == 1)
        return items[0];
    return bv_make_tuple(items);
}

PyObject *build_value_va_pub(const char *format, va_list ap) { return build_value_va(format, ap); }

// ---------- PyArg_ParseTuple(AndKeywords) ----------
struct ParseUnit {
    char c = 0;
    bool hash = false;
    bool bang = false;
    bool amp = false;
    bool star = false;
    bool optional = false;
    bool kwonly = false;
    std::vector<ParseUnit> sub;
};

static bool scan_parse_units_range(const char *&p, std::vector<ParseUnit> &units, bool in_parens,
                                   bool &optional, bool &kwonly) {
    while (*p) {
        char c = *p++;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            continue;
        if (c == ':' || c == ';') {
            while (*p)
                ++p;
            break;
        }
        if (c == '|') {
            optional = true;
            continue;
        }
        if (c == '$') {
            kwonly = true;
            continue;
        }
        if (c == '(') {
            ParseUnit u;
            u.c = '(';
            u.optional = optional;
            u.kwonly = kwonly;
            bool sub_opt = false;
            bool sub_kw = false;
            if (!scan_parse_units_range(p, u.sub, true, sub_opt, sub_kw))
                return false;
            units.push_back(std::move(u));
            continue;
        }
        if (c == ')') {
            return in_parens;
        }
        if (c == '[' || c == ']' || c == '{' || c == '}')
            continue;
        ParseUnit u;
        u.c = c;
        u.optional = optional;
        u.kwonly = kwonly;
        if (*p == '#') {
            u.hash = true;
            ++p;
        } else if (*p == '!') {
            u.bang = true;
            ++p;
        } else if (*p == '&') {
            u.amp = true;
            ++p;
        } else if (*p == '*') {
            u.star = true;
            ++p;
        }
        units.push_back(std::move(u));
    }
    return !in_parens;
}

static bool scan_parse_units(const char *format, std::vector<ParseUnit> &units) {
    if (!format)
        return false;
    const char *p = format;
    bool optional = false;
    bool kwonly = false;
    return scan_parse_units_range(p, units, false, optional, kwonly);
}

static bool get_tuple_items(PyObject *args, std::vector<PyObject *> &out) {
    if (!args)
        return true;
    if (args->ob_type != &PyTuple_Type) {
        set_pyerr_msg("TypeError: argument list must be a tuple");
        return false;
    }
    auto *t = (CapiExtTuple *)args;
    out.reserve((size_t)t->ob_base.ob_size);
    for (Py_ssize_t i = 0; i < t->ob_base.ob_size; ++i)
        out.push_back(t->ob_item[i]);
    return true;
}

// Parse one unit from obj, reading extra arguments from ap and writing outputs.
static void skip_one_args(ParseUnit &u, va_list *ap) {
    if (u.c == '(') {
        for (auto &su : u.sub)
            skip_one_args(su, ap);
        return;
    }
    int nptrs = 1;
    if (u.hash || u.bang || u.amp)
        nptrs = 2;
    for (int i = 0; i < nptrs; ++i)
        (void)va_arg(*ap, void *);
}

static bool parse_one_obj(ParseUnit &u, PyObject *obj, bool present, va_list *ap) {
    if (!present) {
        if (u.optional) {
            skip_one_args(u, ap);
            return true;
        }
        set_pyerr_msg("TypeError: missing required argument");
        return false;
    }
    switch (u.c) {
    case '(': {
        PyObject *tup = nullptr;
        bool own = false;
        if (obj && obj->ob_type == &PyTuple_Type) {
            tup = obj;
        } else if (obj && PySequence_Check(obj)) {
            tup = PySequence_Tuple(obj);
            if (!tup)
                return false;
            own = true;
        } else {
            set_pyerr_msg("TypeError: expected tuple or sequence");
            return false;
        }
        Py_ssize_t n = PyTuple_Size(tup);
        if (n != (Py_ssize_t)u.sub.size()) {
            if (own)
                Py_DecRef(tup);
            set_pyerr_msg("TypeError: tuple unpack size mismatch");
            return false;
        }
        for (size_t i = 0; i < u.sub.size(); ++i) {
            PyObject *it = PyTuple_GetItem(tup, (Py_ssize_t)i);
            if (!parse_one_obj(u.sub[i], it, true, ap)) {
                if (own)
                    Py_DecRef(tup);
                return false;
            }
        }
        if (own)
            Py_DecRef(tup);
        return true;
    }
    case 'p': {
        int t = PyObject_IsTrue(obj);
        if (t < 0)
            return false;
        int *out = va_arg(*ap, int *);
        if (out)
            *out = t ? 1 : 0;
        return true;
    }
    case 'y': {
        if (u.star) {
            Py_buffer *view = va_arg(*ap, Py_buffer *);
            if (!view)
                return false;
            return PyObject_GetBuffer(obj, view, 0) == 0;
        }
        if (u.hash) {
            const char **out = va_arg(*ap, const char **);
            Py_ssize_t *outn = va_arg(*ap, Py_ssize_t *);
            if (obj && obj->ob_type == &PyBytes_Type) {
                char *buf = nullptr;
                Py_ssize_t len = 0;
                if (PyBytes_AsStringAndSize(obj, &buf, &len) != 0)
                    return false;
                if (out) *out = buf;
                if (outn) *outn = len;
                return true;
            }
            if (obj && obj->ob_type == &PyByteArray_Type) {
                if (out) *out = PyByteArray_AsString(obj);
                if (outn) *outn = PyByteArray_Size(obj);
                return true;
            }
            set_pyerr_msg("TypeError: expected bytes-like object");
            return false;
        }
        if (!obj || obj->ob_type != &PyBytes_Type) {
            set_pyerr_msg("TypeError: expected bytes");
            return false;
        }
        const char **out = va_arg(*ap, const char **);
        if (out)
            *out = PyBytes_AsString(obj);
        return true;
    }
    case 's':
    case 'u': {
        if (u.star) {
            Py_buffer *view = va_arg(*ap, Py_buffer *);
            if (!view)
                return false;
            if (obj && obj->ob_type == &PyUnicode_Type) {
                Py_ssize_t len = 0;
                const char *p = PyUnicode_AsUTF8AndSize(obj, &len);
                if (!p)
                    return false;
                memset(view, 0, sizeof(*view));
                view->buf = (void *)p;
                view->obj = Py_NewRef(obj);
                view->len = len;
                view->itemsize = 1;
                view->readonly = 1;
                view->ndim = 1;
                view->format = (char *)"B";
                return true;
            }
            return PyObject_GetBuffer(obj, view, 0) == 0;
        }
        if (!obj || obj->ob_type != &PyUnicode_Type) {
            set_pyerr_msg("TypeError: expected str");
            return false;
        }
        Py_ssize_t n = 0;
        const char *p = PyUnicode_AsUTF8AndSize(obj, &n);
        if (!p)
            return false;
        if (u.hash) {
            const char **out = va_arg(*ap, const char **);
            Py_ssize_t *outn = va_arg(*ap, Py_ssize_t *);
            if (out)
                *out = p;
            if (outn)
                *outn = n;
        } else {
            const char **out = va_arg(*ap, const char **);
            if (out)
                *out = p;
        }
        return true;
    }
    case 'z': {
        if (!obj || obj == py_none()) {
            const char **out = va_arg(*ap, const char **);
            if (out)
                *out = nullptr;
            if (u.hash) {
                Py_ssize_t *outn = va_arg(*ap, Py_ssize_t *);
                if (outn)
                    *outn = 0;
            }
            return true;
        }
        if (obj->ob_type != &PyUnicode_Type) {
            set_pyerr_msg("TypeError: expected str or None");
            return false;
        }
        Py_ssize_t n = 0;
        const char *p = PyUnicode_AsUTF8AndSize(obj, &n);
        if (!p)
            return false;
        const char **out = va_arg(*ap, const char **);
        if (out)
            *out = p;
        if (u.hash) {
            Py_ssize_t *outn = va_arg(*ap, Py_ssize_t *);
            if (outn)
                *outn = n;
        }
        return true;
    }
    case 'c': {
        if (!obj || obj->ob_type != &PyUnicode_Type) {
            set_pyerr_msg("TypeError: expected a character");
            return false;
        }
        Py_ssize_t n = 0;
        const char *p = PyUnicode_AsUTF8AndSize(obj, &n);
        if (!p)
            return false;
        if (n != 1) {
            set_pyerr_msg("TypeError: expected a character");
            return false;
        }
        char *out = va_arg(*ap, char *);
        if (out)
            *out = p[0];
        return true;
    }
    case 'b':
    case 'B':
    case 'h':
    case 'H':
    case 'i':
    case 'I':
    case 'l':
    case 'L':
    case 'k':
    case 'K':
    case 'n': {
        long long v = PyLong_AsLongLong(obj);
        if (v == -1 && PyErr_Occurred())
            return false;
        switch (u.c) {
        case 'b': { signed char *o = va_arg(*ap, signed char *); if (o) *o = (signed char)v; break; }
        case 'B': { unsigned char *o = va_arg(*ap, unsigned char *); if (o) *o = (unsigned char)v; break; }
        case 'h': { short *o = va_arg(*ap, short *); if (o) *o = (short)v; break; }
        case 'H': { unsigned short *o = va_arg(*ap, unsigned short *); if (o) *o = (unsigned short)v; break; }
        case 'i': { int *o = va_arg(*ap, int *); if (o) *o = (int)v; break; }
        case 'I': { unsigned int *o = va_arg(*ap, unsigned int *); if (o) *o = (unsigned int)v; break; }
        case 'l': { long *o = va_arg(*ap, long *); if (o) *o = (long)v; break; }
        case 'L': { long long *o = va_arg(*ap, long long *); if (o) *o = (long long)v; break; }
        case 'k': { unsigned long *o = va_arg(*ap, unsigned long *); if (o) *o = (unsigned long)v; break; }
        case 'K': { unsigned long long *o = va_arg(*ap, unsigned long long *); if (o) *o = (unsigned long long)v; break; }
        case 'n': { Py_ssize_t *o = va_arg(*ap, Py_ssize_t *); if (o) *o = (Py_ssize_t)v; break; }
        }
        return true;
    }
    case 'f':
    case 'd': {
        double d = PyFloat_AsDouble(obj);
        if (d == -1.0 && PyErr_Occurred())
            return false;
        if (u.c == 'f') {
            float *o = va_arg(*ap, float *);
            if (o)
                *o = (float)d;
        } else {
            double *o = va_arg(*ap, double *);
            if (o)
                *o = d;
        }
        return true;
    }
    case 'O': {
        if (u.bang) {
            PyTypeObject *tp = va_arg(*ap, PyTypeObject *);
            PyObject **out = va_arg(*ap, PyObject **);
            if (!obj || (tp && obj->ob_type != tp && !PyType_IsSubtype(obj->ob_type, tp))) {
                set_pyerr_msg("TypeError: argument has wrong type");
                return false;
            }
            if (out)
                *out = obj;
            return true;
        }
        if (u.amp) {
            void *converter = va_arg(*ap, void *);
            void *addr = va_arg(*ap, void *);
            using Conv = int (*)(PyObject *, void *);
            Conv cvt = (Conv)converter;
            if (!cvt || !cvt(obj, addr)) {
                if (!PyErr_Occurred())
                    set_pyerr_msg("TypeError: O& converter failed");
                return false;
            }
            return true;
        }
        PyObject **out = va_arg(*ap, PyObject **);
        if (out)
            *out = obj;
        return true;
    }
    case 'S': {
        if (!obj || obj->ob_type != &PyBytes_Type) {
            set_pyerr_msg("TypeError: expected bytes");
            return false;
        }
        PyObject **out = va_arg(*ap, PyObject **);
        if (out)
            *out = obj;
        return true;
    }
    case 'U': {
        if (!obj || obj->ob_type != &PyUnicode_Type) {
            set_pyerr_msg("TypeError: expected str");
            return false;
        }
        PyObject **out = va_arg(*ap, PyObject **);
        if (out)
            *out = obj;
        return true;
    }
    default:
        set_pyerr_msg("SystemError: bad format char in PyArg_ParseTuple");
        return false;
    }
}

static int parse_tuple_common(PyObject *args, PyObject *kw, const char *format, char *const *kwlist, va_list *ap) {
    std::vector<ParseUnit> units;
    if (!scan_parse_units(format, units)) {
        set_pyerr_msg("TypeError: NULL format");
        return 0;
    }
    std::vector<PyObject *> pos;
    if (!get_tuple_items(args, pos))
        return 0;
    std::vector<PyObject *> objs(units.size(), nullptr);
    std::vector<bool> present(units.size(), false);
    size_t max_pos = 0;
    while (max_pos < units.size() && !units[max_pos].kwonly)
        ++max_pos;
    if (pos.size() > max_pos) {
        set_pyerr_msg("TypeError: too many arguments");
        return 0;
    }
    for (size_t i = 0; i < pos.size(); ++i) {
        objs[i] = pos[i];
        present[i] = true;
    }
    if (kw && kw != py_none()) {
        if (kw->ob_type != &PyDict_Type) {
            set_pyerr_msg("TypeError: keywords must be a dict");
            return 0;
        }
        int64_t dpos = 0;
        PyObject *k = nullptr, *v = nullptr;
        while (PyDict_Next(kw, &dpos, &k, &v)) {
            if (!k || k->ob_type != &PyUnicode_Type) {
                set_pyerr_msg("TypeError: keywords must be strings");
                return 0;
            }
            const char *ks = PyUnicode_AsUTF8(k);
            if (!ks)
                return 0;
            int found = -1;
            if (kwlist) {
                for (size_t i = 0; i < units.size(); ++i) {
                    if (kwlist[i] && strcmp(kwlist[i], ks) == 0) {
                        found = (int)i;
                        break;
                    }
                }
            }
            if (found < 0) {
                std::string msg = "TypeError: unexpected keyword argument '";
                msg += ks;
                msg += "'";
                set_pyerr_msg(msg.c_str());
                return 0;
            }
            if (present[(size_t)found]) {
                std::string msg = "TypeError: multiple values for argument '";
                msg += ks;
                msg += "'";
                set_pyerr_msg(msg.c_str());
                return 0;
            }
            objs[(size_t)found] = v;
            present[(size_t)found] = true;
        }
    }
    for (size_t i = 0; i < units.size(); ++i) {
        if (!parse_one_obj(units[i], objs[i], present[i], ap))
            return 0;
    }
    return 1;
}

// ---------- module / native callback bridge ----------
struct CFunctionData {
    PyMethodDef def;
    PyObject *self = nullptr;
};

static void cfunc_data_free(void *p) {
    auto *cd = (CFunctionData *)p;
    if (!cd)
        return;
    if (cd->self)
        Py_DecRef(cd->self);
    delete cd;
}

static PyObject *make_args_tuple(VM &vm, uint32_t args_base, int nargs) {
    PyObject *t = nullptr;
    {
        auto guard = [&]() -> PyObject * {
            PyObject *tup = PyTuple_New((Py_ssize_t)nargs);
            if (!tup)
                return nullptr;
            auto *to = (CapiExtTuple *)tup;
            for (int i = 0; i < nargs; ++i) {
                Value v = vm.co->vs.slots[args_base + (uint32_t)i];
                PyObject *o = value_to_pyobject(vm, v);
                if (!o) {
                    Py_DecRef(tup);
                    return nullptr;
                }
                to->ob_item[i] = o;
            }
            return tup;
        };
        t = capi_guard_ret(vm, guard, (PyObject *)nullptr);
    }
    return t;
}

static PyObject *make_kwargs_dict(VM &vm, Handle<Dict> kw) {
    if (!kw)
        return nullptr;
    if (!kw.value() || kw.value() == VAL_NONE)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        pyl::Root<Value> pin(vm, kw.value());
        return value_to_pyobject(vm, pin.get());
    };
    return capi_guard_ret(vm, guard, (PyObject *)nullptr);
}

static Value cfunc_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Native *self = (Native *)pyl::v_ptr(vm.co->vs.slots[args_base - 1]);
    auto *cd = (CFunctionData *)self->user;
    PyObject *py_self = cd->self;
    int flags = cd->def.ml_flags;
    PyObject *args_tuple = nullptr;
    PyObject *kwargs_dict = nullptr;
    PyObject *fast_args = nullptr;
    std::vector<PyObject *> fast_buf;
    PyObject *result = nullptr;
    if (flags & METH_FASTCALL) {
        fast_buf.reserve((size_t)nargs);
        // Build argument wrappers for fastcall path.
        bool failed = false;
        for (int i = 0; i < nargs; ++i) {
            Value v = vm.co->vs.slots[args_base + (uint32_t)i];
            PyObject *o = nullptr;
            {
                auto guard = [&]() -> PyObject * { return value_to_pyobject(vm, v); };
                o = capi_guard_ret(vm, guard, (PyObject *)nullptr);
            }
            if (!o) {
                failed = true;
                break;
            }
            fast_buf.push_back(o);
        }
        if (failed) {
            for (PyObject *o : fast_buf)
                Py_DecRef(o);
            throw_pyerr_as_pylua(vm);
        }
        kwargs_dict = make_kwargs_dict(vm, kw);
        PyObject *kwnames = nullptr;
        if ((flags & METH_KEYWORDS) && kwargs_dict && kwargs_dict->ob_type == &PyDict_Type) {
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
        auto fn = (PyObject *(*)(PyObject *, PyObject *const *, Py_ssize_t, PyObject *))cd->def.ml_meth;
        if (flags & METH_KEYWORDS) {
            result = fn(py_self, fast_buf.data(), (Py_ssize_t)nargs, kwnames);
        } else {
            auto fn2 = (PyObject *(*)(PyObject *, PyObject *const *, Py_ssize_t))cd->def.ml_meth;
            result = fn2(py_self, fast_buf.data(), (Py_ssize_t)nargs);
        }
        if (kwnames)
            Py_DecRef(kwnames);
    } else if (flags & METH_NOARGS) {
        auto fn = (PyObject *(*)(PyObject *, PyObject *))cd->def.ml_meth;
        result = fn(py_self, nullptr);
    } else if (flags & METH_O) {
        PyObject *arg = nullptr;
        if (nargs < 1) {
            set_pyerr_msg("TypeError: expected one argument");
            throw_pyerr_as_pylua(vm);
        }
        {
            Value v = vm.co->vs.slots[args_base];
            auto guard = [&]() -> PyObject * { return value_to_pyobject(vm, v); };
            arg = capi_guard_ret(vm, guard, (PyObject *)nullptr);
        }
        if (!arg)
            throw_pyerr_as_pylua(vm);
        auto fn = (PyObject *(*)(PyObject *, PyObject *))cd->def.ml_meth;
        result = fn(py_self, arg);
        Py_DecRef(arg);
    } else {
        args_tuple = make_args_tuple(vm, args_base, nargs);
        if (!args_tuple)
            throw_pyerr_as_pylua(vm);
        if (flags & METH_KEYWORDS) {
            kwargs_dict = make_kwargs_dict(vm, kw);
            auto fn = (PyObject *(*)(PyObject *, PyObject *, PyObject *))cd->def.ml_meth;
            result = fn(py_self, args_tuple, kwargs_dict);
        } else {
            auto fn = (PyObject *(*)(PyObject *, PyObject *))cd->def.ml_meth;
            result = fn(py_self, args_tuple);
        }
    }
    if (kwargs_dict)
        Py_DecRef(kwargs_dict);
    if (args_tuple)
        Py_DecRef(args_tuple);
    for (PyObject *o : fast_buf)
        Py_DecRef(o);

    if (!result) {
        if (PyErr_Occurred())
            throw_pyerr_as_pylua(vm);
        pyl::pyl_error(vm, pyl::EXC_RUNTIME, "%s() returned NULL without setting an exception",
                       cd->def.ml_name ? cd->def.ml_name : "function");
    }
    if (PyErr_Occurred())
        clear_pyerr();
    PyObject *res_obj = result;
    Value out = VAL_NONE;
    {
        auto guard = [&]() -> Value {
            bool ok = false;
            Value v = pyobject_to_value(vm, res_obj, &ok);
            if (!ok)
                return VAL_UNDEF;
            return v;
        };
        out = capi_guard_ret(vm, guard, (Value)VAL_UNDEF);
    }
    Py_DecRef(res_obj);
    if (out == VAL_UNDEF) {
        if (!PyErr_Occurred())
            set_pyerr_msg("TypeError: cannot convert return value");
        throw_pyerr_as_pylua(vm);
    }
    refresh_live_containers();
    return out;
}

static Module *module_from_pyobj(PyObject *mod) {
    if (!mod || mod->ob_type != &PyModule_Type)
        return nullptr;
    ObjMeta *m = meta_of(mod);
    if (!m || !m->has_handle)
        return nullptr;
    Value v = value_from_handle(m->handle);
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_MODULE)
        return nullptr;
    return (Module *)pyl::v_ptr(v);
}

static PyObject *module_wrapper_cached(const std::string &name, PyObject *wrapper) {
    if (!name.empty()) {
        auto it = g_module_cache.find(name);
        if (it != g_module_cache.end()) {
            Py_IncRef(it->second);
            if (wrapper)
                Py_DecRef(wrapper);
            return it->second;
        }
        if (wrapper) {
            Py_IncRef(wrapper); // cache owns one ref
            g_module_cache[name] = wrapper;
        }
    }
    return wrapper;
}

static PyObject *create_module_object(const char *name, const char *doc, PyModuleDef *def) {
    VM &vm = *g.vm;
    auto guard = [&]() -> PyObject * {
        pyl::RootScope scope(vm);
        auto *m0 = (Module *)pyl::gc_alloc(vm, pyl::T_MODULE, sizeof(Module));
        m0->name = nullptr;
        m0->globals = nullptr;
        auto sm = scope.slot(pyl::v_ptrv(m0));
        const char *nmstr = (name && *name) ? name : "__capi_module__";
        Str *nm0 = pyl::pyl_str_new(vm, nmstr, (uint32_t)strlen(nmstr), false);
        auto snm = scope.slot(pyl::v_ptrv(nm0));
        Dict *g0 = pyl::pyl_new_dict(vm);
        auto sg = scope.slot(pyl::v_ptrv(g0));
        auto *m = (Module *)pyl::v_ptr(scope.get(sm));
        auto *nm = (Str *)pyl::v_ptr(scope.get(snm));
        auto *globals = (Dict *)pyl::v_ptr(scope.get(sg));
        m->name = nm;
        m->globals = globals;
        pyl::gc_barrier(vm, (GCObject *)m, pyl::v_ptrv(nm));
        pyl::gc_barrier(vm, (GCObject *)m, pyl::v_ptrv(globals));
        Str *kname = pyl::pyl_str_c(vm, "__name__");
        auto skn = scope.slot(pyl::v_ptrv(kname));
        pyl::dict_set_str_internal(vm, pyl::root_arg<Dict>(vm, (Dict *)pyl::v_ptr(scope.get(sg))),
                                   (Str *)pyl::v_ptr(scope.get(skn)), scope.get(snm));
        if (doc) {
            Str *ds0 = pyl::pyl_str_new(vm, doc, (uint32_t)strlen(doc), false);
            auto sds = scope.slot(pyl::v_ptrv(ds0));
            Str *kdoc = pyl::pyl_str_c(vm, "__doc__");
            auto skd = scope.slot(pyl::v_ptrv(kdoc));
            pyl::dict_set_str_internal(vm, pyl::root_arg<Dict>(vm, (Dict *)pyl::v_ptr(scope.get(sg))),
                                       (Str *)pyl::v_ptr(scope.get(skd)), scope.get(sds));
        }
        PyObject *w = pyobject_new_raw(&PyModule_Type, CK_MODULE);
        if (!w)
            return nullptr;
        ObjMeta &mm = ensure_meta(w);
        mm.kind = CK_MODULE;
        mm.moddef = def;
        mm.mod_name = nmstr;
        mm.handle = bind_value(scope.get(sm));
        mm.has_handle = true;
        return w;
    };
    return capi_guard_ret(vm, guard, (PyObject *)nullptr);
}

static int module_add_object_impl(PyObject *module, const char *name, PyObject *value, bool steal) {
    if (!module || module->ob_type != &PyModule_Type || !name || !value) {
        set_pyerr_msg("TypeError: invalid module add arguments");
        return -1;
    }
    if (!g.vm)
        return -1;
    VM &vm = *g.vm;
    auto guard = [&]() -> int {
        Module *pm = module_from_pyobj(module);
        if (!pm) {
            set_pyerr_msg("SystemError: object is not a valid module");
            return -1;
        }
        pyl::Root<Value> rmod(vm, pyl::v_ptrv(pm));
        Value cur = rmod.get();
        pm = (Module *)pyl::v_ptr(cur);
        Dict *globals = pm->globals;
        pyl::Root<Dict> rg(vm, globals);
        Str *key = pyl::pyl_str_new(vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> rk(vm, pyl::v_ptrv(key));
        bool ok = false;
        Value vv = pyobject_to_value(vm, value, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> rv(vm, vv);
        pyl::dict_set_str_internal(vm, rg.handle(), (Str *)pyl::v_ptr(rk.get()), rv.get());
        // Keep the cached CAPI dict-wrappers consistent later via sync_dict_from_value.
        if (steal)
            Py_DecRef(value);
        return 0;
    };
    int rc = capi_guard_ret(vm, guard, -1);
    return rc;
}

void clear_module_cache() {
    auto cache = std::move(g_module_cache);
    g_module_cache.clear();
    for (auto &pr : cache) {
        if (pr.second)
            Py_DecRef(pr.second);
    }
}

void ensure_inittab_loaded() {
    if (!g.initialized || !g.vm)
        return;
    std::vector<InittabEnt> copy = g.inittab;
    for (auto &e : copy) {
        PyObject *m = e.initfunc();
        if (!m)
            continue;
        Module *pm = module_from_pyobj(m);
        if (pm) {
            pyl::Root<Value> rmod(*g.vm, pyl::v_ptrv(pm));
            Str *nm = pyl::pyl_str_new(*g.vm, e.name.c_str(), (uint32_t)e.name.size(), false);
            pyl::Root<Value> rn(*g.vm, pyl::v_ptrv(nm));
            pyl::dict_set_str_internal(*g.vm, pyl::root_arg<Dict>(*g.vm, g.vm->modules),
                                       (Str *)pyl::v_ptr(rn.get()), rmod.get());
        }
        m = module_wrapper_cached(e.name, m);
        Py_DecRef(m);
    }
}

} // namespace capi

extern "C" {

// ---------------- module API ----------------
PyObject *PyModule_New(const char *name) {
    if (!capi::g.vm)
        return nullptr;
    return capi::create_module_object(name ? name : "", nullptr, nullptr);
}
PyObject *PyModule_NewObject(PyObject *name) {
    if (!name || name->ob_type != &PyUnicode_Type) {
        capi::set_pyerr_msg("TypeError: module name must be str");
        return nullptr;
    }
    const char *s = PyUnicode_AsUTF8(name);
    return PyModule_New(s ? s : "");
}
PyObject *PyModuleDef_Init(PyModuleDef *def) {
    if (!def) {
        capi::set_pyerr_msg("SystemError: NULL module def");
        return nullptr;
    }
    PyObject *ob = (PyObject *)def;
    if (!ob->ob_type)
        ob->ob_type = &PyModuleDef_Type;
    return ob;
}
PyObject *PyModule_Create2(PyModuleDef *def, int module_api_version) {
    (void)module_api_version;
    if (!def || !capi::g.vm) {
        capi::set_pyerr_msg("SystemError: invalid module definition");
        return nullptr;
    }
    PyModuleDef_Init(def);
    PyObject *m = capi::create_module_object(def->m_name ? def->m_name : "", def->m_doc, def);
    if (!m)
        return nullptr;
    if (def->m_methods) {
        if (PyModule_AddFunctions(m, def->m_methods) != 0) {
            Py_DecRef(m);
            return nullptr;
        }
    }
    if (def->m_name)
        m = capi::module_wrapper_cached(def->m_name, m);
    return m;
}
PyObject *PyModule_FromDefAndSpec2(PyModuleDef *def, PyObject *spec, int module_api_version) {
    (void)module_api_version;
    if (!def || !capi::g.vm) {
        capi::set_pyerr_msg("SystemError: invalid module definition");
        return nullptr;
    }
    PyModuleDef_Init(def);
    const char *mname = def->m_name ? def->m_name : "";
    PyObject *sname_obj = spec ? PyObject_GetAttrString(spec, "name") : nullptr;
    std::string sname_buf;
    if (sname_obj) {
        const char *s = PyUnicode_AsUTF8(sname_obj);
        if (s && *s) {
            sname_buf = s;
            mname = sname_buf.c_str();
        }
        Py_DecRef(sname_obj);
    } else {
        PyErr_Clear();
    }
    if (def->m_slots) {
        for (PyModuleDef_Slot *sl = def->m_slots; sl->slot != 0; ++sl) {
            if (sl->slot == Py_mod_create && sl->value) {
                auto fn = (PyObject *(*)(PyObject *, PyModuleDef *))sl->value;
                PyObject *m = fn(spec, def);
                if (m) {
                    capi::ObjMeta *meta = capi::meta_of(m);
                    if (meta)
                        meta->moddef = def;
                }
                return m;
            }
        }
    }
    PyObject *m = capi::create_module_object(mname, def->m_doc, def);
    if (m && *mname)
        m = capi::module_wrapper_cached(mname, m);
    return m;
}
int PyModule_ExecDef(PyObject *module, PyModuleDef *def) {
    if (!module || !def) {
        capi::set_pyerr_msg("SystemError: invalid module exec");
        return -1;
    }
    if (def->m_methods) {
        if (PyModule_AddFunctions(module, def->m_methods) != 0)
            return -1;
    }
    if (def->m_slots) {
        for (PyModuleDef_Slot *sl = def->m_slots; sl->slot != 0; ++sl) {
            if (sl->slot == Py_mod_exec && sl->value) {
                auto fn = (int (*)(PyObject *))sl->value;
                if (fn(module) != 0)
                    return -1;
            }
        }
    }
    return 0;
}
PyObject *PyModule_GetDict(PyObject *module) {
    if (!module || module->ob_type != &PyModule_Type) {
        capi::set_pyerr_msg("TypeError: expected module");
        return nullptr;
    }
    if (!capi::g.vm)
        return nullptr;
    capi::ObjMeta *m = capi::meta_of(module);
    if (m && m->mod_dict_cache)
        return m->mod_dict_cache;
    auto guard = [&]() -> PyObject * {
        Module *pm = capi::module_from_pyobj(module);
        if (!pm)
            return nullptr;
        pyl::Root<Value> rmod(*capi::g.vm, pyl::v_ptrv(pm));
        auto *cur = (Module *)pyl::v_ptr(rmod.get());
        pyl::Value gv = pyl::v_ptrv(cur->globals);
        pyl::Root<Value> rg(*capi::g.vm, gv);
        PyObject *d = gv ? capi::value_to_pyobject(*capi::g.vm, rg.get()) : nullptr;
        if (d && m)
            m->mod_dict_cache = d; // cached borrowed reference (released on module dealloc)
        return d;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}
PyObject *PyModule_GetNameObject(PyObject *module) {
    if (!capi::g.vm)
        return nullptr;
    return capi::capi_guard_ret(*capi::g.vm, [&]() -> PyObject * {
        Module *pm = capi::module_from_pyobj(module);
        if (!pm)
            return nullptr;
        pyl::Root<Value> rmod(*capi::g.vm, pyl::v_ptrv(pm));
        auto *cur = (Module *)pyl::v_ptr(rmod.get());
        if (!cur->name)
            return nullptr;
        return PyUnicode_FromStringAndSize(cur->name->data, cur->name->len);
    }, (PyObject *)nullptr);
}
const char *PyModule_GetName(PyObject *module) {
    if (!module || module->ob_type != &PyModule_Type) {
        capi::set_pyerr_msg("TypeError: expected module");
        return nullptr;
    }
    capi::ObjMeta *m = capi::meta_of(module);
    if (m && !m->mod_name.empty())
        return m->mod_name.c_str();
    if (!capi::g.vm)
        return nullptr;
    return capi::capi_guard_ret(*capi::g.vm, [&]() -> const char * {
        Module *pm = capi::module_from_pyobj(module);
        if (!pm || !pm->name)
            return nullptr;
        if (m)
            m->mod_name.assign(pm->name->data, pm->name->len);
        return m ? m->mod_name.c_str() : "";
    }, (const char *)nullptr);
}
PyModuleDef *PyModule_GetDef(PyObject *module) {
    capi::ObjMeta *m = capi::meta_of(module);
    return m ? m->moddef : nullptr;
}
void *PyModule_GetState(PyObject *module) {
    capi::ObjMeta *m = capi::meta_of(module);
    if (!m)
        return nullptr;
    if (!m->moddef || m->moddef->m_size <= 0)
        return nullptr;
    if (!m->module_state) {
        size_t sz = (size_t)m->moddef->m_size;
        m->module_state = calloc(1, sz);
    }
    return m->module_state;
}
const char *PyModule_GetFilename(PyObject *module) {
    capi::ObjMeta *m = capi::meta_of(module);
    if (m && !m->mod_file.empty())
        return m->mod_file.c_str();
    PyObject *fo = PyModule_GetFilenameObject(module);
    if (!fo)
        return nullptr;
    const char *s = PyUnicode_AsUTF8(fo);
    if (s && m)
        m->mod_file = s;
    Py_DecRef(fo);
    return (m && !m->mod_file.empty()) ? m->mod_file.c_str() : nullptr;
}
PyObject *PyModule_GetFilenameObject(PyObject *module) {
    PyObject *d = PyModule_GetDict(module);
    if (!d)
        return nullptr;
    PyObject *v = PyDict_GetItemString(d, "__file__");
    Py_DecRef(d);
    if (!v) {
        capi::set_pyerr_msg("AttributeError: module has no __file__");
        return nullptr;
    }
    return Py_NewRef(v);
}
int PyModule_AddObject(PyObject *module, const char *name, PyObject *value) {
    return capi::module_add_object_impl(module, name, value, true);
}
int PyModule_AddObjectRef(PyObject *module, const char *name, PyObject *value) {
    if (!value) {
        capi::set_pyerr_msg("TypeError: NULL object");
        return -1;
    }
    return capi::module_add_object_impl(module, name, value, false);
}
int PyModule_AddStringConstant(PyObject *module, const char *name, const char *value) {
    PyObject *v = PyUnicode_FromString(value ? value : "");
    if (!v)
        return -1;
    int rc = PyModule_AddObject(module, name, v);
    if (rc != 0)
        Py_DecRef(v);
    return rc;
}
int PyModule_AddIntConstant(PyObject *module, const char *name, long value) {
    PyObject *v = PyLong_FromLong(value);
    if (!v)
        return -1;
    int rc = PyModule_AddObject(module, name, v);
    if (rc != 0)
        Py_DecRef(v);
    return rc;
}
int PyModule_AddType(PyObject *module, PyTypeObject *type) {
    if (!module || !type) {
        capi::set_pyerr_msg("TypeError: invalid module/type");
        return -1;
    }
    const char *name = type->tp_name ? strrchr(type->tp_name, '.') : nullptr;
    name = name ? name + 1 : (type->tp_name ? type->tp_name : "type");
    return PyModule_AddObjectRef(module, name, (PyObject *)type);
}
int PyModule_SetDocString(PyObject *module, const char *doc) {
    PyObject *v = PyUnicode_FromString(doc ? doc : "");
    if (!v)
        return -1;
    int rc = PyModule_AddObject(module, "__doc__", v);
    if (rc != 0)
        Py_DecRef(v);
    return rc;
}
int PyModule_AddFunctions(PyObject *module, PyMethodDef *functions) {
    if (!module || module->ob_type != &PyModule_Type || !functions) {
        capi::set_pyerr_msg("TypeError: invalid module/functions");
        return -1;
    }
    if (!capi::g.vm)
        return -1;
    VM &vm = *capi::g.vm;
    auto guard = [&]() -> int {
        Module *pm = capi::module_from_pyobj(module);
        if (!pm)
            return -1;
        pyl::Root<Value> rmod(vm, pyl::v_ptrv(pm));
        pm = (Module *)pyl::v_ptr(rmod.get());
        pyl::Root<Dict> rg(vm, pm->globals);
        for (PyMethodDef *md = functions; md->ml_name; ++md) {
            auto *cd = new capi::CFunctionData();
            cd->def = *md;
            cd->self = module;
            Py_IncRef(module);
            pyl::Native *n = pyl::pyl_reg_native(vm, rg.handle(), md->ml_name, capi::cfunc_trampoline, cd);
            n->user = cd;
            n->user_free = capi::cfunc_data_free;
            n->flags |= pyl::NF_MAY_REENTER;
        }
        return 0;
    };
    return capi::capi_guard_ret(vm, guard, -1);
}

// ---------------- import / inittab ----------------
int PyImport_AppendInittab(const char *name, PyObject *(*initfunc)(void)) {
    if (!name || !initfunc)
        return -1;
    capi::capi_static_init();
    for (auto &e : capi::g.inittab) {
        if (e.name == name) {
            e.initfunc = initfunc;
            return 0;
        }
    }
    capi::g.inittab.push_back({name, initfunc});
    // If already initialized, eagerly create + register so PyLua's import cache sees it.
    if (capi::g.initialized && capi::g.vm) {
        PyObject *m = initfunc();
        if (!m)
            return -1;
        int rc = capi::capi_guard_ret(*capi::g.vm, [&]() -> int {
            Module *pm = capi::module_from_pyobj(m);
            if (pm) {
                pyl::Root<Value> rmod(*capi::g.vm, pyl::v_ptrv(pm));
                Str *nm = pyl::pyl_str_new(*capi::g.vm, name, (uint32_t)strlen(name), false);
                pyl::Root<Value> rn(*capi::g.vm, pyl::v_ptrv(nm));
                pyl::dict_set_str_internal(*capi::g.vm, pyl::root_arg<Dict>(*capi::g.vm, capi::g.vm->modules),
                                           (Str *)pyl::v_ptr(rn.get()), rmod.get());
            }
            return 0;
        }, -1);
        m = capi::module_wrapper_cached(name, m);
        Py_DecRef(m);
        if (rc != 0)
            return -1;
    }
    return 0;
}
int PyImport_ExtendInittab(PyInittab *newtab) {
    if (!newtab)
        return 0;
    for (PyInittab *e = newtab; e->name; ++e) {
        if (PyImport_AppendInittab(e->name, e->initfunc) != 0)
            return -1;
    }
    return 0;
}
PyObject *PyImport_ImportModule(const char *name) {
    if (!name || !capi::g.vm) {
        capi::set_pyerr_msg("ImportError: invalid module name");
        return nullptr;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        std::string s(name);
        auto cached = capi::g_module_cache.find(s);
        if (cached != capi::g_module_cache.end()) {
            Py_IncRef(cached->second);
            return cached->second;
        }
        // inittab module?
        for (auto &e : capi::g.inittab) {
            if (e.name == s) {
                PyObject *m = e.initfunc();
                if (!m)
                    return nullptr;
                Module *pm = capi::module_from_pyobj(m);
                if (pm) {
                    pyl::Root<Value> rmod(vm, pyl::v_ptrv(pm));
                    Str *nm = pyl::pyl_str_new(vm, name, (uint32_t)strlen(name), false);
                    pyl::Root<Value> rn(vm, pyl::v_ptrv(nm));
                    pyl::dict_set_str_internal(vm, pyl::root_arg<Dict>(vm, vm.modules), (Str *)pyl::v_ptr(rn.get()),
                                               rmod.get());
                }
                return capi::module_wrapper_cached(s, m);
            }
        }
        Str *nm = pyl::pyl_str_new(vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> rn(vm, pyl::v_ptrv(nm));
        pyl::Module *m = pyl::pyl_import_module(vm, (Str *)pyl::v_ptr(rn.get()));
        if (!m) {
            capi::set_pyerr_msg("ImportError: module not found");
            return nullptr;
        }
        pyl::Root<Value> rmod(vm, pyl::v_ptrv(m));
        PyObject *w = capi::value_to_pyobject(vm, rmod.get());
        if (!w)
            return nullptr;
        return capi::module_wrapper_cached(s, w);
    }, (PyObject *)nullptr);
}
PyObject *PyImport_ImportModuleLevel(const char *name, PyObject *globals, PyObject *locals, PyObject *fromlist,
                                     int level) {
    (void)globals;
    (void)locals;
    (void)fromlist;
    (void)level;
    return PyImport_ImportModule(name);
}
PyObject *PyImport_Import(PyObject *name) {
    if (!name || name->ob_type != &PyUnicode_Type) {
        capi::set_pyerr_msg("TypeError: module name must be str");
        return nullptr;
    }
    const char *s = PyUnicode_AsUTF8(name);
    if (!s)
        return nullptr;
    return PyImport_ImportModule(s);
}
PyObject *PyImport_AddModule(const char *name) {
    if (!name || !capi::g.vm) {
        capi::set_pyerr_msg("ImportError: invalid module name");
        return nullptr;
    }
    auto cached = capi::g_module_cache.find(name);
    if (cached != capi::g_module_cache.end())
        return cached->second; // borrowed
    VM &vm = *capi::g.vm;
    PyObject *w = capi::capi_guard_ret(vm, [&]() -> PyObject * {
        Str *nm = pyl::pyl_str_new(vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> rn(vm, pyl::v_ptrv(nm));
        pyl::Value mv;
        if (pyl::dict_get_str_internal(vm, pyl::root_arg<Dict>(vm, vm.modules), (Str *)pyl::v_ptr(rn.get()), &mv) &&
            pyl::v_is_ptr(mv) && pyl::v_ptr(mv)->tt == pyl::T_MODULE) {
            pyl::Root<Value> rm(vm, mv);
            PyObject *o = capi::value_to_pyobject(vm, rm.get());
            return o;
        }
        PyObject *m = capi::create_module_object(name, nullptr, nullptr);
        if (!m)
            return nullptr;
        Module *pm = capi::module_from_pyobj(m);
        if (pm) {
            pyl::Root<Value> rmod(vm, pyl::v_ptrv(pm));
            pyl::dict_set_str_internal(vm, pyl::root_arg<Dict>(vm, vm.modules), (Str *)pyl::v_ptr(rn.get()), rmod.get());
        }
        return m;
    }, (PyObject *)nullptr);
    if (!w)
        return nullptr;
    // AddModule returns a borrowed reference; the cache owns the initial reference.
    capi::g_module_cache[name] = w;
    return w;
}
PyObject *PyImport_AddModuleObject(PyObject *name) {
    if (!name || name->ob_type != &PyUnicode_Type) {
        capi::set_pyerr_msg("TypeError: module name must be str");
        return nullptr;
    }
    const char *s = PyUnicode_AsUTF8(name);
    if (!s)
        return nullptr;
    return PyImport_AddModule(s);
}
PyObject *PyImport_GetModuleDict(void) {
    if (!capi::g.vm)
        return nullptr;
    if (capi::g.sys_modules_dict)
        return capi::g.sys_modules_dict;
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        PyObject *d = capi::value_to_pyobject(vm, pyl::v_ptrv(vm.modules));
        if (d)
            capi::g.sys_modules_dict = d;
        return d;
    }, (PyObject *)nullptr);
}
PyObject *PyImport_GetModule(PyObject *name) {
    if (!name || name->ob_type != &PyUnicode_Type || !capi::g.vm)
        return nullptr;
    VM &vm = *capi::g.vm;
    const char *s = PyUnicode_AsUTF8(name);
    if (!s)
        return nullptr;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        Str *nm = pyl::pyl_str_new(vm, s, (uint32_t)strlen(s), false);
        pyl::Root<Value> rn(vm, pyl::v_ptrv(nm));
        pyl::Value mv;
        if (!pyl::dict_get_str_internal(vm, pyl::root_arg<Dict>(vm, vm.modules), (Str *)pyl::v_ptr(rn.get()), &mv) ||
            !pyl::v_is_ptr(mv) || pyl::v_ptr(mv)->tt != pyl::T_MODULE)
            return nullptr;
        pyl::Root<Value> rm(vm, mv);
        return capi::value_to_pyobject(vm, rm.get());
    }, (PyObject *)nullptr);
}

// ---------------- argument parsing / building ----------------
int PyArg_ParseTuple(PyObject *args, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int rc = capi::parse_tuple_common(args, nullptr, format, nullptr, &ap);
    va_end(ap);
    return rc;
}
int PyArg_ParseTuple_SizeT(PyObject *args, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int rc = capi::parse_tuple_common(args, nullptr, format, nullptr, &ap);
    va_end(ap);
    return rc;
}
int PyArg_ParseTupleAndKeywords(PyObject *args, PyObject *kw, const char *format, char *const *kwlist, ...) {
    va_list ap;
    va_start(ap, kwlist);
    int rc = capi::parse_tuple_common(args, kw, format, kwlist, &ap);
    va_end(ap);
    return rc;
}
int PyArg_ParseTupleAndKeywords_SizeT(PyObject *args, PyObject *kw, const char *format, char *const *kwlist, ...) {
    va_list ap;
    va_start(ap, kwlist);
    int rc = capi::parse_tuple_common(args, kw, format, kwlist, &ap);
    va_end(ap);
    return rc;
}
int PyArg_UnpackTuple(PyObject *args, const char *name, Py_ssize_t min, Py_ssize_t max, ...) {
    if (!args || args->ob_type != &PyTuple_Type) {
        capi::set_pyerr_msg("TypeError: expected tuple");
        return 0;
    }
    auto *t = (CapiExtTuple *)args;
    Py_ssize_t n = t->ob_base.ob_size;
    if (n < min || n > max) {
        char buf[160];
        snprintf(buf, sizeof(buf), "TypeError: %s expected %zd to %zd arguments, got %zd", name ? name : "function",
                 min, max, n);
        capi::set_pyerr_msg(buf);
        return 0;
    }
    va_list ap;
    va_start(ap, max);
    for (Py_ssize_t i = 0; i < max; ++i) {
        PyObject **out = va_arg(ap, PyObject **);
        if (out)
            *out = i < n ? t->ob_item[i] : nullptr;
    }
    va_end(ap);
    return 1;
}
int PyArg_ValidateKeywordArguments(PyObject *kw) {
    if (!kw || kw == capi::py_none())
        return 1;
    if (kw->ob_type != &PyDict_Type) {
        capi::set_pyerr_msg("TypeError: keywords must be a dict");
        return 0;
    }
    Py_ssize_t pos = 0;
    PyObject *k = nullptr;
    while (PyDict_Next(kw, &pos, &k, nullptr)) {
        if (!k || k->ob_type != &PyUnicode_Type) {
            capi::set_pyerr_msg("TypeError: keywords must be strings");
            return 0;
        }
    }
    return 1;
}
PyObject *Py_BuildValue(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    PyObject *r = capi::build_value_va(format, ap);
    va_end(ap);
    return r;
}
PyObject *Py_BuildValue_SizeT(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    PyObject *r = capi::build_value_va(format, ap);
    va_end(ap);
    return r;
}

} // extern "C"
