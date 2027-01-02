// Development-only host fixture for the CPython 3.15 binary-compat library.
// Compiled against official CPython headers, run against build/capi/libpython3.15.so.
#include <Python.h>
#include <stdio.h>
#include <string.h>

static PyObject *py_add(PyObject *self, PyObject *args) {
    long a = 0, b = 0;
    (void)self;
    if (!PyArg_ParseTuple(args, "ll", &a, &b))
        return NULL;
    return PyLong_FromLong(a + b);
}
static PyObject *py_greet(PyObject *self, PyObject *args, PyObject *kw) {
    const char *name = "world";
    char *kwlist[] = {"name", NULL};
    (void)self;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "|s", kwlist, &name))
        return NULL;
    return Py_BuildValue("(si)", name, 42);
}
static PyObject *py_fail(PyObject *self, PyObject *args) {
    (void)self;
    (void)args;
    PyErr_SetString(PyExc_ValueError, "boom from C");
    return NULL;
}
static PyMethodDef methods[] = {
    {"add", py_add, METH_VARARGS, "add two ints"},
    {"greet", (PyCFunction)py_greet, METH_VARARGS | METH_KEYWORDS, "greet"},
    {"fail", py_fail, METH_NOARGS, "raise"},
    {NULL, NULL, 0, NULL},
};
static struct PyModuleDef moddef = {
    PyModuleDef_HEAD_INIT, "_myhost", "host test module", -1, methods,
};
PyMODINIT_FUNC PyInit__myhost(void) { return PyModule_Create(&moddef); }

int main(void) {
    if (Py_IsInitialized()) { fprintf(stderr, "FAIL: already initialized\n"); return 1; }
    PyImport_AppendInittab("_myhost", PyInit__myhost);
    Py_Initialize();
    if (!Py_IsInitialized()) { fprintf(stderr, "FAIL: init\n"); return 1; }
    int rc = PyRun_SimpleString(
        "print('hello', 1 + 2)\n"
        "import _myhost, math, json\n"
        "print('add=', _myhost.add(10, 32))\n"
        "print('greet=', _myhost.greet(name='abc'))\n"
        "print('sqrt=', math.sqrt(9.0))\n"
        "print('json=', json.dumps({'a': 1}))\n"
        "try:\n"
        "    _myhost.fail()\n"
        "except ValueError as e:\n"
        "    print('caught=', e)\n");
    if (rc != 0) { fprintf(stderr, "FAIL: script rc=%d\n", rc); return 1; }
    PyObject *r = PyRun_String("1 + 2 * 3", Py_eval_input, NULL, NULL);
    if (!r) { PyErr_Print(); return 1; }
    if (PyLong_AsLong(r) != 7) { fprintf(stderr, "FAIL: eval\n"); return 1; }
    Py_DECREF(r);
    PyObject *m = PyImport_ImportModule("_myhost");
    if (!m) { PyErr_Print(); return 1; }
    PyObject *c = PyObject_CallMethod(m, "add", "ii", 2, 3);
    if (!c || PyLong_AsLong(c) != 5) { fprintf(stderr, "FAIL: callmethod\n"); return 1; }
    Py_DECREF(c);
    Py_DECREF(m);
    PyObject *d = PyDict_New();
    PyObject *k = PyUnicode_FromString("answer");
    PyObject *v = PyLong_FromLong(42);
    PyDict_SetItem(d, k, v);
    Py_DECREF(k); Py_DECREF(v);
    PyObject *got = PyDict_GetItemString(d, "answer");
    if (!got || PyLong_AsLong(got) != 42 || PyDict_Size(d) != 1 || !PyDict_ContainsString(d, "answer")) {
        fprintf(stderr, "FAIL: dict\n"); return 1;
    }
    Py_DECREF(d);
    PyObject *lst = PyList_New(2);
    PyObject *a = PyLong_FromLong(11), *b = PyLong_FromLong(22);
    PyList_SET_ITEM(lst, 0, a);
    PyList_SET_ITEM(lst, 1, b);
    if (PyList_GET_SIZE(lst) != 2 || PyLong_AsLong(PyList_GET_ITEM(lst, 0)) != 11 ||
        PyLong_AsLong(PyList_GET_ITEM(lst, 1)) != 22) {
        fprintf(stderr, "FAIL: list\n"); return 1;
    }
    Py_DECREF(lst);
    PyObject *t = Py_BuildValue("(s#,[ii],{s:i})", "hi", (Py_ssize_t)2, 1, 2, "z", 9);
    if (!t || PyTuple_Size(t) != 3) { fprintf(stderr, "FAIL: buildvalue\n"); return 1; }
    Py_DECREF(t);
    // stub first-call logging check (PyEval_SetProfile is intentionally unimplemented)
    PyEval_SetProfile(NULL, NULL);
    PyEval_SetProfile(NULL, NULL);
    printf("ALL OK\n");
    Py_Finalize();
    return 0;
}
