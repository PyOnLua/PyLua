// Windows C-API P0 end-to-end host fixture linked directly against build/capi/python315.dll.
#include "capi_abi.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

struct PointObj {
    PyObject ob_base;
    double x;
    double y;
    int tag;
};

static int g_point_dealloc_count = 0;

static void point_dealloc(PyObject *self) {
    g_point_dealloc_count++;
    PyObject_Free(self);
}

static int point_init(PyObject *self, PyObject *args, PyObject *kwds) {
    (void)kwds;
    auto *p = (PointObj *)self;
    double x = 0.0, y = 0.0;
    if (!PyArg_ParseTuple(args, "dd", &x, &y))
        return -1;
    p->x = x;
    p->y = y;
    p->tag = 77;
    return 0;
}

static PyObject *point_sum(PyObject *self, PyObject *args) {
    (void)args;
    auto *p = (PointObj *)self;
    return PyFloat_FromDouble(p->x + p->y);
}

static PyObject *point_scale(PyObject *self, PyObject *arg) {
    auto *p = (PointObj *)self;
    double k = PyFloat_AsDouble(arg);
    if (k == -1.0 && PyErr_Occurred())
        return nullptr;
    p->x *= k;
    p->y *= k;
    return Py_NewRef(Py_TYPE(self) ? self : self);
}

static PyObject *point_repr(PyObject *self) {
    auto *p = (PointObj *)self;
    char buf[128];
    snprintf(buf, sizeof(buf), "Point(%.1f, %.1f)", p->x, p->y);
    return PyUnicode_FromString(buf);
}

static PyObject *point_get_x(PyObject *self, void *closure) {
    (void)closure;
    return PyFloat_FromDouble(((PointObj *)self)->x);
}

static int point_set_x(PyObject *self, PyObject *val, void *closure) {
    (void)closure;
    double d = PyFloat_AsDouble(val);
    if (d == -1.0 && PyErr_Occurred())
        return -1;
    ((PointObj *)self)->x = d;
    return 0;
}

static PyMethodDef point_methods[] = {
    {"sum", (void *)point_sum, METH_NOARGS, "x + y"},
    {"scale", (void *)point_scale, METH_O, "scale by k"},
    {nullptr, nullptr, 0, nullptr},
};

static PyGetSetDef point_getset[] = {
    {"x", (void *(*)(PyObject *, void *))point_get_x, point_set_x, "x coord", nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

static PyMemberDef point_members[] = {
    {"y", Py_T_DOUBLE, (Py_ssize_t)offsetof(PointObj, y), 0, "y coord"},
    {"tag", Py_T_INT, (Py_ssize_t)offsetof(PointObj, tag), Py_READONLY, "tag"},
    {nullptr, 0, 0, 0, nullptr},
};

static PyTypeObject Point_Type = {};

static PyObject *mod_ping(PyObject *self, PyObject *args) {
    (void)self;
    long v = 0;
    if (!PyArg_ParseTuple(args, "l", &v))
        return nullptr;
    return PyLong_FromLong(v + 1);
}

static PyMethodDef mod_methods[] = {
    {"ping", (void *)mod_ping, METH_VARARGS, "ping"},
    {nullptr, nullptr, 0, nullptr},
};

static PyModuleDef moddef = {
    { {1}, nullptr }, "_p0mod", "p0 test module", -1, mod_methods, nullptr, nullptr, nullptr, nullptr
};

static PyObject *PyInit__p0mod(void) {
    Point_Type.tp_name = "_p0mod.Point";
    Point_Type.tp_basicsize = sizeof(PointObj);
    Point_Type.tp_flags = Py_TPFLAGS_BASETYPE;
    Point_Type.tp_dealloc = (void *)point_dealloc;
    Point_Type.tp_repr = (void *)point_repr;
    Point_Type.tp_init = (void *)point_init;
    Point_Type.tp_methods = point_methods;
    Point_Type.tp_getset = point_getset;
    Point_Type.tp_members = point_members;
    if (PyType_Ready(&Point_Type) != 0)
        return nullptr;
    PyObject *m = PyModule_Create2(&moddef, 3);
    if (!m)
        return nullptr;
    if (PyModule_AddType(m, &Point_Type) != 0) {
        Py_DecRef(m);
        return nullptr;
    }
    return m;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    printf("[P0] step 1: PyConfig init\n");
    // 1. Modern PyConfig initialization
    PyPreConfig pre;
    PyPreConfig_InitPythonConfig(&pre);
    PyStatus st = Py_PreInitialize(&pre);
    CHECK(!PyStatus_Exception(st));

    PyConfig cfg;
    PyConfig_InitPythonConfig(&cfg);
    const char *argv_c[] = {"test_p0_win", "--arg1"};
    st = PyConfig_SetBytesArgv(&cfg, 2, const_cast<char *const *>(argv_c));
    CHECK(!PyStatus_Exception(st));
    st = Py_InitializeFromConfig(&cfg);
    CHECK(!PyStatus_Exception(st));
    PyConfig_Clear(&cfg);
    CHECK(Py_IsInitialized() == 1);
    printf("[P0] step 2: borrowed refs\n");

    // 2. Borrowed ref pointer stability
    PyObject *md1 = PyImport_GetModuleDict();
    PyObject *md2 = PyImport_GetModuleDict();
    CHECK(md1 != nullptr && md1 == md2);
    PyObject *b1 = PyEval_GetBuiltins();
    PyObject *b2 = PyEval_GetBuiltins();
    CHECK(b1 != nullptr && b1 == b2);
    PyObject *s1 = PySys_GetObject("argv");
    PyObject *s2 = PySys_GetObject("argv");
    CHECK(s1 != nullptr && s1 == s2);
    printf("[P0] step 3: custom PyTypeObject\n");

    // 3. Register & test custom PyTypeObject in Python
    CHECK(PyImport_AppendInittab("_p0mod", PyInit__p0mod) == 0);
    int rc = PyRun_SimpleString(
        "import _p0mod\n"
        "assert _p0mod.ping(41) == 42\n"
        "p = _p0mod.Point(3.0, 4.0)\n"
        "assert isinstance(p, _p0mod.Point)\n"
        "assert repr(p) == 'Point(3.0, 4.0)'\n"
        "assert p.sum() == 7.0\n"
        "assert p.x == 3.0 and p.y == 4.0 and p.tag == 77\n"
        "p.x = 10.0\n"
        "p.y = 20.0\n"
        "assert p.sum() == 30.0\n"
        "p.scale(2.0)\n"
        "assert p.sum() == 60.0\n"
        "print('P0_TYPE_OK')\n");
    CHECK(rc == 0);
    printf("[P0] step 4: Unicode & ByteArray & Buffer\n");

    // 4. Non-ASCII Unicode & ByteArray & Buffer protocol
    PyObject *u = PyUnicode_FromString("你好PyLua🚀");
    CHECK(u != nullptr);
    const char *u8 = PyUnicode_AsUTF8(u);
    CHECK(u8 != nullptr && strcmp(u8, "你好PyLua🚀") == 0);
    auto *cu = (CapiExtCompactUnicode *)u;
    CHECK(cu->_base.length == 8);
    CHECK(((cu->_base.state.raw >> 2) & 7u) == 4u); // UCS4 due to 🚀
    Py_DecRef(u);

    PyObject *ba = PyByteArray_FromStringAndSize("abc", 3);
    CHECK(ba != nullptr && PyByteArray_Size(ba) == 3);
    Py_buffer view{};
    CHECK(PyObject_GetBuffer(ba, &view, 0) == 0);
    CHECK(view.len == 3 && view.readonly == 0);
    ((char *)view.buf)[0] = 'Z';
    CHECK(memcmp(PyByteArray_AsString(ba), "Zbc", 3) == 0);
    PyBuffer_Release(&view);
    Py_DecRef(ba);
    printf("[P0] step 5: multi-threaded GIL\n");

    // 5. Multi-threaded GIL serialization
    PyThreadState *saved = PyEval_SaveThread();
    std::vector<std::thread> threads;
    int thread_fail = 0;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([i, &thread_fail]() {
            PyGILState_STATE gs = PyGILState_Ensure();
            PyObject *d = PyDict_New();
            PyObject *k = PyLong_FromLong(i);
            PyDict_SetItem(d, k, k);
            if (PyDict_Size(d) != 1)
                thread_fail = 1;
            Py_DecRef(k);
            Py_DecRef(d);
            PyGILState_Release(gs);
        });
    }
    for (auto &t : threads)
        t.join();
    PyEval_RestoreThread(saved);
    CHECK(thread_fail == 0);
    printf("[P0] step 6: Py_FinalizeEx\n");

    CHECK(Py_FinalizeEx() == 0);
    printf("ALL P0 TESTS OK (deallocs=%d)\n", g_point_dealloc_count);
    return 0;
}
