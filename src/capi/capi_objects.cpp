// capi_objects.cpp — object metadata, Value<->PyObject bridge, container cache
// synchronization, deallocation, and generic object protocol operations.
#include "capi_internal.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace capi {

// ---------- live container registry ----------
void register_live(PyObject *o) {
    if (!o)
        return;
    std::lock_guard<std::recursive_mutex> lk(g_meta_mu);
    ObjMeta *m = meta_of(o);
    if (m && m->in_live)
        return;
    g.live_containers.push_back(o);
    if (m)
        m->in_live = true;
}
void unregister_live(PyObject *o) {
    if (!o)
        return;
    std::lock_guard<std::recursive_mutex> lk(g_meta_mu);
    auto it = std::find(g.live_containers.begin(), g.live_containers.end(), o);
    if (it != g.live_containers.end())
        g.live_containers.erase(it);
    ObjMeta *m = meta_of(o);
    if (m)
        m->in_live = false;
}

// ---------- generic object allocation ----------
PyObject *pyobject_new_raw(PyTypeObject *tp, CapiKind kind) {
    auto *o = (PyObject *)calloc(1, sizeof(PyObject));
    if (!o) {
        set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_refcnt = 1;
    o->ob_type = tp;
    ObjMeta &m = ensure_meta(o);
    m.kind = kind;
    return o;
}

bool value_matches(PyObject *o, Value v) {
    if (!o)
        return false;
    if (o == py_none())
        return v == VAL_NONE;
    if (o == py_true())
        return v == VAL_TRUE;
    if (o == py_false())
        return v == VAL_FALSE;
    ObjMeta *m = meta_of(o);
    if (!m || !m->has_handle)
        return false;
    if (m->kind == CK_TUPLE)
        return false;
    return value_from_handle(m->handle) == v;
}

// ---------- container syncing ----------
void sync_list_from_value(PyObject *o) {
    if (!o || !g.vm)
        return;
    ObjMeta *m = meta_of(o);
    if (!m || m->kind != CK_LIST || !m->has_handle)
        return;
    Value lv = value_from_handle(m->handle);
    if (!pyl::v_is_ptr(lv) || pyl::v_ptr(lv)->tt != pyl::T_LIST)
        return;
    pyl::Root<Value> pin(*g.vm, lv);
    Value cur = pin.get();
    if (!pyl::v_is_ptr(cur) || pyl::v_ptr(cur)->tt != pyl::T_LIST)
        return;
    auto *l = (pyl::List *)pyl::v_ptr(cur);
    uint32_t n = l->size;
    auto *lo = (CapiExtList *)o;
    Py_ssize_t old_n = lo->ob_base.ob_size;
    if (n > lo->allocated) {
        Py_ssize_t ncap = n < 8 ? 8 : n;
        PyObject **ni = (PyObject **)realloc(lo->ob_item, (size_t)ncap * sizeof(PyObject *));
        if (!ni) {
            set_pyerr_no_memory();
            return;
        }
        for (Py_ssize_t i = lo->allocated; i < ncap; ++i)
            ni[i] = nullptr;
        lo->ob_item = ni;
        lo->allocated = ncap;
    }
    for (uint32_t i = 0; i < n; ++i) {
        cur = pin.get();
        if (!pyl::v_is_ptr(cur) || pyl::v_ptr(cur)->tt != pyl::T_LIST)
            return;
        l = (pyl::List *)pyl::v_ptr(cur);
        Value item = l->items[i];
        PyObject *old = (i < (uint32_t)old_n) ? lo->ob_item[i] : nullptr;
        if (old && value_matches(old, item))
            continue;
        PyObject *np = value_to_pyobject(*g.vm, item);
        if (!np)
            return;
        if (old)
            Py_DecRef(old);
        lo->ob_item[i] = np;
    }
    for (Py_ssize_t i = n; i < old_n; ++i) {
        if (lo->ob_item[i]) {
            Py_DecRef(lo->ob_item[i]);
            lo->ob_item[i] = nullptr;
        }
    }
    lo->ob_base.ob_size = (Py_ssize_t)n;
}

void sync_list_to_value(PyObject *o) {
    if (!o || !g.vm)
        return;
    ObjMeta *m = meta_of(o);
    if (!m || m->kind != CK_LIST || !m->has_handle)
        return;
    Value lv = value_from_handle(m->handle);
    if (!pyl::v_is_ptr(lv) || pyl::v_ptr(lv)->tt != pyl::T_LIST)
        return;
    pyl::Root<Value> pin(*g.vm, lv);
    auto *l = (pyl::List *)pyl::v_ptr(pin.get());
    auto *lo = (CapiExtList *)o;
    l->size = 0;
    pyl::list_set_strat(l, pyl::LIST_STRAT_GENERIC);
    Py_ssize_t n = lo->ob_base.ob_size;
    for (Py_ssize_t i = 0; i < n; ++i) {
        Value iv = VAL_NONE;
        if (lo->ob_item[i]) {
            bool ok = false;
            iv = pyobject_to_value(*g.vm, lo->ob_item[i], &ok);
            if (!ok)
                return;
        }
        Value cur = pin.get();
        if (!pyl::v_is_ptr(cur) || pyl::v_ptr(cur)->tt != pyl::T_LIST)
            return;
        l = (pyl::List *)pyl::v_ptr(cur);
        pyl::list_push(*g.vm, l, iv);
    }
}

void sync_dict_from_value(PyObject *o) {
    if (!o || !g.vm)
        return;
    ObjMeta *m = meta_of(o);
    if (!m || m->kind != CK_DICT || !m->has_handle)
        return;
    Value dv = value_from_handle(m->handle);
    if (!pyl::v_is_ptr(dv) || pyl::v_ptr(dv)->tt != pyl::T_DICT)
        return;
    pyl::Root<Value> pin(*g.vm, dv);
    Value cur = pin.get();
    auto *d = (pyl::Dict *)pyl::v_ptr(cur);
    std::vector<std::pair<PyObject *, PyObject *>> old;
    old.swap(m->dict_entries);
    std::vector<bool> used(old.size(), false);
    std::vector<std::pair<PyObject *, PyObject *>> out;
    cur = pin.get();
    d = (pyl::Dict *)pyl::v_ptr(cur);
    for (uint32_t i = 0;; ++i) {
        d = (pyl::Dict *)pyl::v_ptr(pin.get());
        if (i >= d->esize)
            break;
        pyl::Entry e = d->entries[i];
        if (e.k == VAL_UNDEF)
            continue;
        pyl::Root<Value> rk_pin(*g.vm, e.k);
        pyl::Root<Value> rv_pin(*g.vm, e.v);
        PyObject *nk = nullptr;
        PyObject *nv = nullptr;
        for (size_t j = 0; j < old.size(); ++j) {
            if (used[j] || !old[j].first)
                continue;
            if (value_matches(old[j].first, rk_pin.get())) {
                nk = old[j].first;
                old[j].first = nullptr;
                used[j] = true;
                if (old[j].second && value_matches(old[j].second, rv_pin.get())) {
                    nv = old[j].second;
                    old[j].second = nullptr;
                } else if (old[j].second) {
                    Py_DecRef(old[j].second);
                    old[j].second = nullptr;
                }
                break;
            }
        }
        if (!nk) {
            nk = value_to_pyobject(*g.vm, rk_pin.get());
            if (!nk)
                break;
        }
        if (!nv) {
            nv = value_to_pyobject(*g.vm, rv_pin.get());
            if (!nv) {
                Py_DecRef(nk);
                break;
            }
        }
        out.push_back({nk, nv});
    }
    for (auto &pr : old) {
        if (pr.first)
            Py_DecRef(pr.first);
        if (pr.second)
            Py_DecRef(pr.second);
    }
    m = meta_of(o);
    if (!m) {
        for (auto &pr : out) {
            Py_DecRef(pr.first);
            Py_DecRef(pr.second);
        }
        return;
    }
    m->dict_entries.swap(out);
    auto *do_ = (CapiExtDict *)o;
    do_->ma_used = (Py_ssize_t)m->dict_entries.size();
}

void sync_dict_to_value(PyObject *o) {
    if (!o || !g.vm)
        return;
    ObjMeta *m = meta_of(o);
    if (!m || m->kind != CK_DICT || !m->has_handle)
        return;
    Value dv = value_from_handle(m->handle);
    if (!pyl::v_is_ptr(dv) || pyl::v_ptr(dv)->tt != pyl::T_DICT)
        return;
    pyl::Root<Value> pin(*g.vm, dv);
    Value cur = pin.get();
    auto *d = (pyl::Dict *)pyl::v_ptr(cur);
    pyl::Root<pyl::Dict> rd(*g.vm, d);
    pyl::dict_clear(*g.vm, rd.handle());
    auto entries = m->dict_entries; // copy pairs (borrowed during loop; objects alive via C refs)
    for (auto &pr : entries) {
        bool ok = false;
        Value k = pyobject_to_value(*g.vm, pr.first, &ok);
        if (!ok)
            return;
        pyl::Root<Value> rk(*g.vm, k);
        Value v = pyobject_to_value(*g.vm, pr.second, &ok);
        if (!ok)
            return;
        pyl::Root<Value> rv(*g.vm, v);
        pyl::dict_set(*g.vm, rd.handle(), rk.get(), rv.get());
    }
}

void refresh_live_containers() {
    if (!g.vm)
        return;
    std::vector<PyObject *> copy;
    {
        std::lock_guard<std::recursive_mutex> lk(g_meta_mu);
        copy = g.live_containers;
    }
    for (PyObject *o : copy) {
        ObjMeta *m = meta_of(o);
        if (!m)
            continue;
        if (m->kind == CK_LIST)
            sync_list_from_value(o);
        else if (m->kind == CK_DICT)
            sync_dict_from_value(o);
    }
}

// ---------- deallocation ----------
void capi_dealloc_object(PyObject *o) {
    if (!o || is_immortal_obj(o))
        return;
    ObjMeta *m = meta_of(o);
    if (!m) {
        // Host-created raw object (_PyObject_New or similar)
        PyTypeObject *tp = o->ob_type;
        if (tp && tp->tp_dealloc) {
            auto fn = (void (*)(PyObject *))tp->tp_dealloc;
            if (fn != &capi_tp_dealloc_entry) {
                fn(o);
            } else {
                free(o);
                o = nullptr;
            }
        } else {
            free(o);
            o = nullptr;
        }
        return;
    }
    CapiKind kind = m->kind;
    if (kind == CK_LIST) {
        auto *lo = (CapiExtList *)o;
        for (Py_ssize_t i = 0; i < lo->ob_base.ob_size; ++i) {
            if (lo->ob_item[i])
                Py_DecRef(lo->ob_item[i]);
        }
        free(lo->ob_item);
        unregister_live(o);
    } else if (kind == CK_TUPLE) {
        auto *to = (CapiExtTuple *)o;
        for (Py_ssize_t i = 0; i < to->ob_base.ob_size; ++i) {
            if (to->ob_item[i])
                Py_DecRef(to->ob_item[i]);
        }
    } else if (kind == CK_DICT) {
        for (auto &pr : m->dict_entries) {
            if (pr.first)
                Py_DecRef(pr.first);
            if (pr.second)
                Py_DecRef(pr.second);
        }
        m->dict_entries.clear();
        unregister_live(o);
    } else if (kind == CK_MODULE) {
        if (m->mod_dict_cache) {
            Py_DecRef(m->mod_dict_cache);
            m->mod_dict_cache = nullptr;
        }
        if (m->module_state) {
            free(m->module_state);
            m->module_state = nullptr;
        }
    } else if (kind == CK_BYTEARRAY) {
        auto *ba = (CapiExtByteArray *)o;
        if (ba->ob_bytes) {
            free(ba->ob_bytes);
            ba->ob_bytes = nullptr;
            ba->ob_start = nullptr;
        }
    } else if (kind == CK_UNICODE) {
        if (m->unicode_utf8_buf) {
            free(m->unicode_utf8_buf);
            m->unicode_utf8_buf = nullptr;
        }
    } else if (kind == CK_CAPSULE) {
        if (m->cap_dtor) {
            auto dtor = m->cap_dtor;
            m->cap_dtor = nullptr;
            dtor(o);
        }
    }
    if (m->has_handle)
        release_handle(m->handle);
    erase_meta(o);
    free(o);
}

void capi_tp_dealloc_entry(PyObject *o) {
    if (!o || is_immortal_obj(o))
        return;
    capi_dealloc_object(o);
}

// ---------- Value -> PyObject ----------
PyObject *make_long_pyobj(VM &vm, Value v) {
    auto *o = (CapiExtLong *)calloc(1, sizeof(CapiExtLong));
    if (!o) {
        set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_base.ob_refcnt = 1;
    o->ob_base.ob_type = &PyLong_Type;
    ObjMeta &m = ensure_meta((PyObject *)o);
    m.kind = CK_LONG;
    m.handle = bind_value(v);
    m.has_handle = true;
    return (PyObject *)o;
}

PyObject *make_unicode_pyobj(VM &vm, Value v) {
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_STR) {
        set_pyerr_msg("TypeError: expected str");
        return nullptr;
    }
    auto *s = (pyl::Str *)pyl::v_ptr(v);
    const char *data = s->data;
    uint32_t len = s->len;
    bool ascii = true;
    for (uint32_t i = 0; i < len; ++i)
        if ((unsigned char)data[i] & 0x80) {
            ascii = false;
            break;
        }
    uint32_t cplen = 0;
    if (ascii)
        cplen = len;
    else {
        for (uint32_t i = 0; i < len; ++i)
            if (((unsigned char)data[i] & 0xC0) != 0x80)
                cplen++;
    }
    PyObject *res;
    if (ascii) {
        size_t sz = sizeof(CapiExtASCII) + len + 1;
        auto *o = (CapiExtASCII *)calloc(1, sz);
        if (!o) {
            set_pyerr_no_memory();
            return nullptr;
        }
        o->ob_base.ob_refcnt = 1;
        o->ob_base.ob_type = &PyUnicode_Type;
        o->length = (Py_ssize_t)cplen;
        o->hash = -1;
        o->state.raw = (1u << 2) | (1u << 5) | (1u << 6); // kind=1, compact, ascii
        char *dst = (char *)o + sizeof(CapiExtASCII);
        if (len)
            memcpy(dst, data, len);
        dst[len] = 0;
        res = (PyObject *)o;
    } else {
        // Decode UTF-8 to codepoints and pick UCS1 / UCS2 / UCS4 kind
        std::vector<uint32_t> cps;
        cps.reserve(cplen);
        uint32_t max_cp = 0;
        const unsigned char *p = (const unsigned char *)data;
        uint32_t i = 0;
        while (i < len) {
            uint32_t cp = 0;
            unsigned char b = p[i];
            if (b < 0x80) {
                cp = b;
                i += 1;
            } else if ((b & 0xE0) == 0xC0 && i + 1 < len) {
                cp = ((uint32_t)(b & 0x1F) << 6) | (p[i + 1] & 0x3F);
                i += 2;
            } else if ((b & 0xF0) == 0xE0 && i + 2 < len) {
                cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F);
                i += 3;
            } else if ((b & 0xF8) == 0xF0 && i + 3 < len) {
                cp = ((uint32_t)(b & 0x07) << 18) | ((uint32_t)(p[i + 1] & 0x3F) << 12) |
                     ((uint32_t)(p[i + 2] & 0x3F) << 6) | (p[i + 3] & 0x3F);
                i += 4;
            } else {
                cp = 0xFFFD;
                i += 1;
            }
            if (cp > max_cp)
                max_cp = cp;
            cps.push_back(cp);
        }
        uint32_t kind = (max_cp <= 0xFF) ? 1u : (max_cp <= 0xFFFF) ? 2u : 4u;
        size_t data_bytes = (cps.size() + 1) * (size_t)kind;
        size_t sz = sizeof(CapiExtCompactUnicode) + data_bytes;
        auto *o = (CapiExtCompactUnicode *)calloc(1, sz);
        if (!o) {
            set_pyerr_no_memory();
            return nullptr;
        }
        char *u8 = (char *)malloc(len + 1);
        if (!u8) {
            free(o);
            set_pyerr_no_memory();
            return nullptr;
        }
        if (len)
            memcpy(u8, data, len);
        u8[len] = 0;
        o->_base.ob_base.ob_refcnt = 1;
        o->_base.ob_base.ob_type = &PyUnicode_Type;
        o->_base.length = (Py_ssize_t)cps.size();
        o->_base.hash = -1;
        o->_base.state.raw = (kind << 2) | (1u << 5); // kind=1/2/4, compact=1, ascii=0
        o->utf8_length = (Py_ssize_t)len;
        o->utf8 = u8;
        char *dst = (char *)o + sizeof(CapiExtCompactUnicode);
        if (kind == 1) {
            auto *d1 = (Py_UCS1 *)dst;
            for (size_t k = 0; k < cps.size(); ++k)
                d1[k] = (Py_UCS1)cps[k];
            d1[cps.size()] = 0;
        } else if (kind == 2) {
            auto *d2 = (Py_UCS2 *)dst;
            for (size_t k = 0; k < cps.size(); ++k)
                d2[k] = (Py_UCS2)cps[k];
            d2[cps.size()] = 0;
        } else {
            auto *d4 = (Py_UCS4 *)dst;
            for (size_t k = 0; k < cps.size(); ++k)
                d4[k] = (Py_UCS4)cps[k];
            d4[cps.size()] = 0;
        }
        res = (PyObject *)o;
        ObjMeta &m = ensure_meta(res);
        m.kind = CK_UNICODE;
        m.unicode_utf8_buf = u8;
        m.handle = bind_value(v);
        m.has_handle = true;
        return res;
    }
    ObjMeta &m = ensure_meta(res);
    m.kind = CK_UNICODE;
    m.handle = bind_value(v);
    m.has_handle = true;
    return res;
}

PyObject *make_bytes_pyobj(VM &vm, Value v) {
    if (!pyl::v_is_ptr(v) || (pyl::v_ptr(v)->tt != pyl::T_BYTES && pyl::v_ptr(v)->tt != pyl::T_BYTEARRAY)) {
        set_pyerr_msg("TypeError: expected bytes");
        return nullptr;
    }
    auto *b = (pyl::Bytes *)pyl::v_ptr(v);
    size_t sz = offsetof(CapiExtBytes, ob_sval) + b->len + 1;
    auto *o = (CapiExtBytes *)calloc(1, sz);
    if (!o) {
        set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_base.ob_base.ob_refcnt = 1;
    o->ob_base.ob_base.ob_type = (pyl::v_ptr(v)->tt == pyl::T_BYTEARRAY) ? &PyByteArray_Type : &PyBytes_Type;
    o->ob_base.ob_size = (Py_ssize_t)b->len;
    o->ob_shash = -1;
    if (b->len)
        memcpy(o->ob_sval, b->data, b->len);
    o->ob_sval[b->len] = 0;
    ObjMeta &m = ensure_meta((PyObject *)o);
    m.kind = (pyl::v_ptr(v)->tt == pyl::T_BYTEARRAY) ? CK_BYTEARRAY : CK_BYTES;
    m.handle = bind_value(v);
    m.has_handle = true;
    return (PyObject *)o;
}

PyObject *make_list_pyobj(VM &vm, Value v) {
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_LIST) {
        set_pyerr_msg("TypeError: expected list");
        return nullptr;
    }
    pyl::Root<Value> pin(vm, v);
    auto *lo = (CapiExtList *)calloc(1, sizeof(CapiExtList));
    if (!lo) {
        set_pyerr_no_memory();
        return nullptr;
    }
    lo->ob_base.ob_base.ob_refcnt = 1;
    lo->ob_base.ob_base.ob_type = &PyList_Type;
    ObjMeta &m = ensure_meta((PyObject *)lo);
    m.kind = CK_LIST;
    m.handle = bind_value(pin.get());
    m.has_handle = true;
    register_live((PyObject *)lo);
    sync_list_from_value((PyObject *)lo);
    return (PyObject *)lo;
}

PyObject *make_tuple_pyobj(VM &vm, Value v) {
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_TUPLE) {
        set_pyerr_msg("TypeError: expected tuple");
        return nullptr;
    }
    pyl::Root<Value> pin(vm, v);
    Value cur = pin.get();
    auto *t = (pyl::Tuple *)pyl::v_ptr(cur);
    uint32_t n = t->len;
    size_t sz = offsetof(CapiExtTuple, ob_item) + (size_t)n * sizeof(PyObject *);
    auto *o = (CapiExtTuple *)calloc(1, sz);
    if (!o) {
        set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_base.ob_base.ob_refcnt = 1;
    o->ob_base.ob_base.ob_type = &PyTuple_Type;
    o->ob_base.ob_size = (Py_ssize_t)n;
    o->ob_hash = -1;
    ObjMeta &m = ensure_meta((PyObject *)o);
    m.kind = CK_TUPLE;
    m.handle = bind_value(cur);
    m.has_handle = true;
    for (uint32_t i = 0; i < n; ++i) {
        cur = pin.get();
        if (!pyl::v_is_ptr(cur) || pyl::v_ptr(cur)->tt != pyl::T_TUPLE)
            break;
        t = (pyl::Tuple *)pyl::v_ptr(cur);
        PyObject *it = value_to_pyobject(vm, t->items[i]);
        if (!it) {
            o->ob_item[i] = py_none();
            Py_IncRef(o->ob_item[i]);
            continue;
        }
        o->ob_item[i] = it;
    }
    return (PyObject *)o;
}

PyObject *make_dict_pyobj(VM &vm, Value v) {
    if (!pyl::v_is_ptr(v) || pyl::v_ptr(v)->tt != pyl::T_DICT) {
        set_pyerr_msg("TypeError: expected dict");
        return nullptr;
    }
    auto *o = (CapiExtDict *)calloc(1, sizeof(CapiExtDict));
    if (!o) {
        set_pyerr_no_memory();
        return nullptr;
    }
    o->ob_base.ob_refcnt = 1;
    o->ob_base.ob_type = &PyDict_Type;
    ObjMeta &m = ensure_meta((PyObject *)o);
    m.kind = CK_DICT;
    m.handle = bind_value(v);
    m.has_handle = true;
    register_live((PyObject *)o);
    sync_dict_from_value((PyObject *)o);
    return (PyObject *)o;
}

PyObject *make_generic_pyobj(VM &vm, Value v, PyTypeObject *tp, CapiKind kind) {
    if (kind == CK_TYPE) {
        auto *t = (PyTypeObject *)calloc(1, sizeof(PyTypeObject));
        if (!t) {
            set_pyerr_no_memory();
            return nullptr;
        }
        PyObject *ob = (PyObject *)t;
        ob->ob_refcnt = 1;
        ob->ob_type = &PyType_Type;
        t->tp_flags = 0x80804c00UL;
        t->tp_basicsize = 16;
        t->tp_dealloc = reinterpret_cast<void *>(&capi_tp_dealloc_entry);
        ObjMeta &m = ensure_meta(ob);
        m.kind = CK_TYPE;
        m.handle = bind_value(v);
        m.has_handle = true;
        if (pyl::v_is_ptr(v) && pyl::v_ptr(v)->tt == pyl::T_TYPE) {
            auto *ty = (pyl::Type *)pyl::v_ptr(v);
            if (ty->name) {
                m.type_name.assign(ty->name->data, ty->name->len);
                t->tp_name = m.type_name.c_str();
            }
        }
        return ob;
    }
    PyObject *o = pyobject_new_raw(tp, kind);
    if (!o)
        return nullptr;
    ObjMeta &m = ensure_meta(o);
    m.handle = bind_value(v);
    m.has_handle = true;
    return o;
}

PyObject *value_to_pyobject(VM &vm, Value v) {
    if (v == VAL_NONE) {
        PyObject *o = py_none();
        Py_IncRef(o);
        return o;
    }
    if (v == VAL_TRUE) {
        PyObject *o = py_true();
        Py_IncRef(o);
        return o;
    }
    if (v == VAL_FALSE) {
        PyObject *o = py_false();
        Py_IncRef(o);
        return o;
    }
    if (pyl::v_is_int(v))
        return make_long_pyobj(vm, v);
    if (pyl::v_is_double(v)) {
        auto *o = (CapiExtFloat *)calloc(1, sizeof(CapiExtFloat));
        if (!o) {
            set_pyerr_no_memory();
            return nullptr;
        }
        o->ob_base.ob_refcnt = 1;
        o->ob_base.ob_type = &PyFloat_Type;
        o->ob_fval = pyl::v_dbl(v);
        ObjMeta &m = ensure_meta((PyObject *)o);
        m.kind = CK_FLOAT;
        m.handle = bind_value(v);
        m.has_handle = true;
        return (PyObject *)o;
    }
    if (!pyl::v_is_ptr(v)) {
        set_pyerr_msg("TypeError: unsupported value");
        return nullptr;
    }
    switch (pyl::v_ptr(v)->tt) {
    case pyl::T_STR:
        return make_unicode_pyobj(vm, v);
    case pyl::T_BYTES:
    case pyl::T_BYTEARRAY:
        return make_bytes_pyobj(vm, v);
    case pyl::T_LIST:
        return make_list_pyobj(vm, v);
    case pyl::T_TUPLE:
        return make_tuple_pyobj(vm, v);
    case pyl::T_DICT:
        return make_dict_pyobj(vm, v);
    case pyl::T_SET: {
        auto *s = (pyl::Set *)pyl::v_ptr(v);
        return make_generic_pyobj(vm, v, s->frozen ? &PyFrozenSet_Type : &PySet_Type, CK_SET);
    }
    case pyl::T_PROTO:
        return make_generic_pyobj(vm, v, &PyCode_Type, CK_CODE);
    case pyl::T_INT64:
    case pyl::T_BIGINT:
        return make_long_pyobj(vm, v);
    case pyl::T_MODULE:
        return make_generic_pyobj(vm, v, &PyModule_Type, CK_MODULE);
    case pyl::T_FUNCTION:
    case pyl::T_NATIVE:
    case pyl::T_BOUND:
        return make_generic_pyobj(vm, v, &PyCFunction_Type, CK_FUNCTION);
    case pyl::T_TYPE:
        return make_generic_pyobj(vm, v, &PyType_Type, CK_TYPE);
    case pyl::T_PLUGIN:
        if (PyObject *co = pylua_to_custom_obj(v))
            return co;
        return make_generic_pyobj(vm, v, &PyBaseObject_Type, CK_OTHER);
    default:
        return make_generic_pyobj(vm, v, &PyBaseObject_Type, CK_OTHER);
    }
}

// ---------- PyObject -> Value ----------
Value pyobject_to_value(VM &vm, PyObject *o, bool *ok) {
    if (ok)
        *ok = false;
    if (!o) {
        set_pyerr_msg("TypeError: NULL object");
        return VAL_NONE;
    }
    if (o == py_none()) {
        if (ok)
            *ok = true;
        return VAL_NONE;
    }
    if (o == py_true()) {
        if (ok)
            *ok = true;
        return VAL_TRUE;
    }
    if (o == py_false()) {
        if (ok)
            *ok = true;
        return VAL_FALSE;
    }
    if (o == py_notimpl() || o == py_ellipsis()) {
        set_pyerr_msg("TypeError: unsupported singleton object");
        return VAL_NONE;
    }
    ObjMeta *m = meta_of(o);
    if (m) {
        if (m->kind == CK_LIST)
            sync_list_to_value(o);
        if (m->has_handle) {
            Value v = value_from_handle(m->handle);
            if (ok)
                *ok = true;
            return v;
        }
        if (m->kind == CK_TUPLE) {
            auto *t = (CapiExtTuple *)o;
            Py_ssize_t n = t->ob_base.ob_size;
            pyl::RootScope scope(vm);
            std::vector<pyl::RootScope::Slot> slots;
            slots.reserve((size_t)n);
            for (Py_ssize_t i = 0; i < n; ++i) {
                bool iok = false;
                Value iv = t->ob_item[i] ? pyobject_to_value(vm, t->ob_item[i], &iok) : VAL_NONE;
                if (!iok)
                    return VAL_NONE;
                slots.push_back(scope.slot(iv));
            }
            pyl::Tuple *tp = pyl::pyl_new_tuple_n(vm, (uint32_t)n);
            auto stp = scope.slot(pyl::v_ptrv(tp));
            tp = (pyl::Tuple *)pyl::v_ptr(scope.get(stp));
            for (Py_ssize_t i = 0; i < n; ++i)
                tp->items[i] = scope.get(slots[(size_t)i]);
            tp->len = (uint32_t)n;
            if (n > 0 && pyl::gc_fill_barrier_needed(vm, (GCObject *)tp))
                pyl::gc_barrier_holder(vm, (GCObject *)tp);
            if (ok)
                *ok = true;
            return pyl::v_ptrv(tp);
        }
    }
    // Fallback for simple objects not created by us.
    if (o->ob_type == &PyLong_Type || o->ob_type == &PyBool_Type) {
        long v = PyLong_AsLong(o);
        if (v == -1 && PyErr_Occurred())
            return VAL_NONE;
        if (ok)
            *ok = true;
        return pyl::pyl_int(vm, (int64_t)v);
    }
    if (o->ob_type == &PyType_Type) {
        Value tv = custom_type_to_pylua(vm, (PyTypeObject *)o);
        if (ok)
            *ok = true;
        return tv;
    }
    if (o->ob_type && o->ob_type != &PyBaseObject_Type) {
        Value pv = custom_obj_to_pylua(vm, o);
        if (ok)
            *ok = true;
        return pv;
    }
    set_pyerr_msg("NotImplementedError: cannot convert object to PyLua value");
    return VAL_NONE;
}

bool pyobject_to_value_safe(PyObject *o, Value *out) {
    if (!g.vm || !out)
        return false;
    bool ok = false;
    Value v = pyobject_to_value(*g.vm, o, &ok);
    if (!ok)
        return false;
    *out = v;
    return true;
}

} // namespace capi

// ---------- generic object protocol ----------
extern "C" {
PyObject *PyObject_Type(PyObject *o) {
    if (!o) {
        capi::set_pyerr_msg("TypeError: NULL object");
        return nullptr;
    }
    PyObject *t = (PyObject *)o->ob_type;
    Py_IncRef(t);
    return t;
}

PyObject *PyObject_Repr(PyObject *o) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value vv = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pin(*capi::g.vm, vv);
        pyl::Str *s = pyl::pyl_repr(*capi::g.vm, pin.get());
        pyl::Root<Value> rs(*capi::g.vm, pyl::v_ptrv(s));
        return capi::value_to_pyobject(*capi::g.vm, rs.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

PyObject *PyObject_Str(PyObject *o) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value vv = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pin(*capi::g.vm, vv);
        pyl::Str *s = pyl::pyl_strvalue(*capi::g.vm, pin.get());
        pyl::Root<Value> rs(*capi::g.vm, pyl::v_ptrv(s));
        return capi::value_to_pyobject(*capi::g.vm, rs.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

int PyObject_Print(PyObject *o, FILE *fp, int flags) {
    (void)flags;
    if (!fp)
        fp = stderr;
    PyObject *s = PyObject_Str(o);
    if (!s)
        return -1;
    const char *u = PyUnicode_AsUTF8(s);
    if (u)
        fputs(u, fp);
    Py_DecRef(s);
    return 0;
}

int PyObject_IsTrue(PyObject *o) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value vv = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> pin(*capi::g.vm, vv);
        return pyl::pyl_truthy(*capi::g.vm, pin.get()) ? 1 : 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}

int PyObject_Not(PyObject *o) {
    int t = PyObject_IsTrue(o);
    return t < 0 ? -1 : !t;
}

PyObject *PyObject_GetAttr(PyObject *o, PyObject *name) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value nv = capi::pyobject_to_value(*capi::g.vm, name, &ok);
        if (!ok)
            return nullptr;
        if (!pyl::v_is_ptr(nv) || pyl::v_ptr(nv)->tt != pyl::T_STR) {
            capi::set_pyerr_msg("TypeError: attribute name must be string");
            return nullptr;
        }
        pyl::Root<Value> pn(*capi::g.vm, nv);
        pyl::Value r = pyl::pyl_getattr(*capi::g.vm, po.get(), (pyl::Str *)pyl::v_ptr(pn.get()));
        pyl::Root<Value> pr(*capi::g.vm, r);
        return capi::value_to_pyobject(*capi::g.vm, pr.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

PyObject *PyObject_GetAttrString(PyObject *o, const char *name) {
    if (!capi::g.vm || !name) {
        capi::set_pyerr_msg("TypeError: attribute name cannot be NULL");
        return nullptr;
    }
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Str *ns = pyl::pyl_str_new(*capi::g.vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> pn(*capi::g.vm, pyl::v_ptrv(ns));
        pyl::Value r = pyl::pyl_getattr(*capi::g.vm, po.get(), (pyl::Str *)pyl::v_ptr(pn.get()));
        pyl::Root<Value> pr(*capi::g.vm, r);
        return capi::value_to_pyobject(*capi::g.vm, pr.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

int PyObject_SetAttr(PyObject *o, PyObject *name, PyObject *v) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value nv = capi::pyobject_to_value(*capi::g.vm, name, &ok);
        if (!ok)
            return -1;
        if (!pyl::v_is_ptr(nv) || pyl::v_ptr(nv)->tt != pyl::T_STR) {
            capi::set_pyerr_msg("TypeError: attribute name must be string");
            return -1;
        }
        pyl::Root<Value> pn(*capi::g.vm, nv);
        pyl::Value vv = VAL_NONE;
        if (v) {
            vv = capi::pyobject_to_value(*capi::g.vm, v, &ok);
            if (!ok)
                return -1;
        }
        pyl::Root<Value> pv(*capi::g.vm, vv);
        pyl::pyl_setattr(*capi::g.vm, po.get(), (pyl::Str *)pyl::v_ptr(pn.get()), pv.get());
        capi::refresh_live_containers();
        return 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}

int PyObject_SetAttrString(PyObject *o, const char *name, PyObject *v) {
    if (!capi::g.vm || !name) {
        capi::set_pyerr_msg("TypeError: attribute name cannot be NULL");
        return -1;
    }
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Str *ns = pyl::pyl_str_new(*capi::g.vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> pn(*capi::g.vm, pyl::v_ptrv(ns));
        pyl::Value vv = VAL_NONE;
        if (v) {
            vv = capi::pyobject_to_value(*capi::g.vm, v, &ok);
            if (!ok)
                return -1;
        }
        pyl::Root<Value> pv(*capi::g.vm, vv);
        pyl::pyl_setattr(*capi::g.vm, po.get(), (pyl::Str *)pyl::v_ptr(pn.get()), pv.get());
        capi::refresh_live_containers();
        return 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}

int PyObject_HasAttr(PyObject *o, PyObject *name) {
    if (!capi::g.vm)
        return 0;
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return 0;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value nv = capi::pyobject_to_value(*capi::g.vm, name, &ok);
        if (!ok)
            return 0;
        if (!pyl::v_is_ptr(nv) || pyl::v_ptr(nv)->tt != pyl::T_STR)
            return 0;
        pyl::Root<Value> pn(*capi::g.vm, nv);
        pyl::Value out = VAL_NONE;
        bool hit = pyl::pyl_trygetattr(*capi::g.vm, po.get(), (pyl::Str *)pyl::v_ptr(pn.get()), &out);
        return hit ? 1 : 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, 0);
}

int PyObject_HasAttrString(PyObject *o, const char *name) {
    if (!capi::g.vm || !name)
        return 0;
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return 0;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Str *ns = pyl::pyl_str_new(*capi::g.vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> pn(*capi::g.vm, pyl::v_ptrv(ns));
        pyl::Value out = VAL_NONE;
        return pyl::pyl_trygetattr(*capi::g.vm, po.get(), (pyl::Str *)pyl::v_ptr(pn.get()), &out) ? 1 : 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, 0);
}

PyObject *PyObject_GetItem(PyObject *o, PyObject *key) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value kv = capi::pyobject_to_value(*capi::g.vm, key, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pk(*capi::g.vm, kv);
        pyl::Value r = pyl::pyl_getitem(*capi::g.vm, po.get(), pk.get());
        pyl::Root<Value> pr(*capi::g.vm, r);
        return capi::value_to_pyobject(*capi::g.vm, pr.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

int PyObject_SetItem(PyObject *o, PyObject *key, PyObject *v) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value kv = capi::pyobject_to_value(*capi::g.vm, key, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> pk(*capi::g.vm, kv);
        pyl::Value vv = VAL_NONE;
        if (v) {
            vv = capi::pyobject_to_value(*capi::g.vm, v, &ok);
            if (!ok)
                return -1;
        }
        pyl::Root<Value> pv(*capi::g.vm, vv);
        pyl::pyl_setitem(*capi::g.vm, po.get(), pk.get(), pv.get());
        capi::refresh_live_containers();
        return 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}

int PyObject_DelItem(PyObject *o, PyObject *key) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> int {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value kv = capi::pyobject_to_value(*capi::g.vm, key, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> pk(*capi::g.vm, kv);
        pyl::pyl_delitem(*capi::g.vm, po.get(), pk.get());
        capi::refresh_live_containers();
        return 0;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, -1);
}

Py_ssize_t PyObject_Length(PyObject *o) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> Py_ssize_t {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> po(*capi::g.vm, ov);
        return (Py_ssize_t)pyl::pyl_len(*capi::g.vm, po.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (Py_ssize_t)-1);
}
Py_ssize_t PyObject_Size(PyObject *o) { return PyObject_Length(o); }

Py_hash_t PyObject_Hash(PyObject *o) {
    if (!capi::g.vm)
        return -1;
    auto guard = [&]() -> Py_hash_t {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return -1;
        pyl::Root<Value> po(*capi::g.vm, ov);
        return (Py_hash_t)pyl::pyl_hash(*capi::g.vm, po.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (Py_hash_t)-1);
}

PyObject *PyObject_RichCompare(PyObject *o1, PyObject *o2, int opid) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value a = capi::pyobject_to_value(*capi::g.vm, o1, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pa(*capi::g.vm, a);
        pyl::Value b = capi::pyobject_to_value(*capi::g.vm, o2, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pb(*capi::g.vm, b);
        bool res = false;
        if (opid == Py_EQ)
            res = pyl::pyl_eq(*capi::g.vm, pa.get(), pb.get());
        else if (opid == Py_NE)
            res = pyl::pyl_ne(*capi::g.vm, pa.get(), pb.get());
        else {
            int c = pyl::pyl_cmp(*capi::g.vm, pa.get(), pb.get(), 0);
            bool unordered = (c == 2);
            if (unordered)
                res = false;
            else if (opid == Py_LT)
                res = c < 0;
            else if (opid == Py_LE)
                res = c <= 0;
            else if (opid == Py_GT)
                res = c > 0;
            else if (opid == Py_GE)
                res = c >= 0;
        }
        PyObject *r = res ? capi::py_true() : capi::py_false();
        Py_IncRef(r);
        return r;
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

int PyObject_RichCompareBool(PyObject *o1, PyObject *o2, int opid) {
    PyObject *r = PyObject_RichCompare(o1, o2, opid);
    if (!r)
        return -1;
    int t = PyObject_IsTrue(r);
    Py_DecRef(r);
    return t;
}

int PyObject_IsInstance(PyObject *inst, PyObject *cls) {
    (void)inst;
    (void)cls;
    capi::set_pyerr_msg("NotImplementedError: PyObject_IsInstance");
    return -1;
}

int PyObject_IsSubclass(PyObject *derived, PyObject *cls) {
    (void)derived;
    (void)cls;
    capi::set_pyerr_msg("NotImplementedError: PyObject_IsSubclass");
    return -1;
}

int PyCallable_Check(PyObject *o) {
    if (!o)
        return 0;
    ObjMeta *m = capi::meta_of(o);
    if (m && m->kind == capi::CK_FUNCTION)
        return 1;
    if (o->ob_type == &PyType_Type || o->ob_type == &PyCFunction_Type || o->ob_type == &PyMethod_Type ||
        o->ob_type == &PyFunction_Type)
        return 1;
    return 0;
}

PyObject *PyObject_GetIter(PyObject *o) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value ov = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> po(*capi::g.vm, ov);
        pyl::Value it = pyl::pyl_getiter(*capi::g.vm, po.get());
        pyl::Root<Value> pit(*capi::g.vm, it);
        return capi::value_to_pyobject(*capi::g.vm, pit.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

PyObject *PyIter_Next(PyObject *o) {
    if (!capi::g.vm)
        return nullptr;
    auto guard = [&]() -> PyObject * {
        bool ok = false;
        pyl::Value itv = capi::pyobject_to_value(*capi::g.vm, o, &ok);
        if (!ok)
            return nullptr;
        pyl::Root<Value> pit(*capi::g.vm, itv);
        pyl::Value out = VAL_NONE;
        bool more = pyl::pyl_iternext(*capi::g.vm, pit.get(), &out);
        if (!more)
            return nullptr; // StopIteration / exhaustion; no error
        pyl::Root<Value> pout(*capi::g.vm, out);
        return capi::value_to_pyobject(*capi::g.vm, pout.get());
    };
    return capi::capi_guard_ret(*capi::g.vm, guard, (PyObject *)nullptr);
}

int PyIter_Check(PyObject *o) {
    (void)o;
    return 0;
}

int PyType_IsSubtype(PyTypeObject *a, PyTypeObject *b) {
    if (!a || !b)
        return 0;
    if (a == b)
        return 1;
    for (PyTypeObject *p = a; p;) {
        if (p == b)
            return 1;
        p = p->tp_base;
    }
    return 0;
}

void PyBuffer_Release(Py_buffer *view) {
    if (!view)
        return;
    if (view->obj) {
        if (view->obj->ob_type == &PyByteArray_Type) {
            auto *ba = (CapiExtByteArray *)view->obj;
            if (ba->ob_exports > 0)
                ba->ob_exports--;
        }
        Py_DecRef(view->obj);
        view->obj = nullptr;
    }
    view->buf = nullptr;
}
int PyObject_CheckBuffer(PyObject *obj) {
    return (obj && (obj->ob_type == &PyBytes_Type || obj->ob_type == &PyByteArray_Type)) ? 1 : 0;
}
int PyObject_GetBuffer(PyObject *obj, Py_buffer *view, int flags) {
    (void)flags;
    if (!view) {
        capi::set_pyerr_msg("TypeError: NULL buffer view");
        return -1;
    }
    memset(view, 0, sizeof(*view));
    if (!obj) {
        capi::set_pyerr_msg("TypeError: NULL object");
        return -1;
    }
    if (obj->ob_type == &PyBytes_Type) {
        char *p = PyBytes_AsString(obj);
        if (!p)
            return -1;
        view->buf = p;
        view->obj = obj;
        Py_IncRef(obj);
        view->len = PyBytes_Size(obj);
        view->itemsize = 1;
        view->readonly = 1;
        view->ndim = 1;
        view->format = (char *)"B";
        return 0;
    }
    if (obj->ob_type == &PyByteArray_Type) {
        auto *ba = (CapiExtByteArray *)obj;
        ba->ob_exports++;
        view->buf = ba->ob_start ? ba->ob_start : ba->ob_bytes;
        view->obj = obj;
        Py_IncRef(obj);
        view->len = ba->ob_base.ob_size;
        view->itemsize = 1;
        view->readonly = 0;
        view->ndim = 1;
        view->format = (char *)"B";
        return 0;
    }
    capi::set_pyerr_msg("TypeError: object does not support the buffer protocol");
    return -1;
}
}
