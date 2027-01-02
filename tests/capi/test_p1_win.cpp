// Windows C-API P1 end-to-end host fixture linked directly against build/capi/python315.dll.
#include "capi_abi.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

static PyObject *p1_parse_test(PyObject *self, PyObject *args, PyObject *kw) {
    (void)self;
    int a = 0, b = 0, flag = 0;
    const char *yptr = nullptr;
    Py_ssize_t ylen = 0;
    Py_buffer sbuf{};
    static char *kwlist[] = {
        (char *)"pair", (char *)"bytes_arg", (char *)"str_arg", (char *)"flag", nullptr
    };
    if (!PyArg_ParseTupleAndKeywords(args, kw, "(ii)y#s*$p", kwlist,
                                     &a, &b, &yptr, &ylen, &sbuf, &flag))
        return nullptr;
    long long sum = (long long)a + b + ylen + sbuf.len + (flag ? 100 : 0);
    PyBuffer_Release(&sbuf);
    return PyLong_FromLongLong(sum);
}

static int p1_mod_exec(PyObject *m) {
    return PyModule_AddIntConstant(m, "PEP489_VAL", 489);
}

static PyMethodDef p1_methods[] = {
    {"parse_test", (void *)p1_parse_test, METH_VARARGS | METH_KEYWORDS, "parse test"},
    {nullptr, nullptr, 0, nullptr},
};

static PyModuleDef_Slot p1_slots[] = {
    {Py_mod_exec, (void *)p1_mod_exec},
    {0, nullptr},
};

static PyModuleDef p1_moddef = {
    { {1}, nullptr }, "_p1mod", "p1 test module", 0, p1_methods, p1_slots, nullptr, nullptr, nullptr
};

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    Py_Initialize();
    CHECK(Py_IsInitialized() == 1);

    // 1. Set & FrozenSet
    printf("[P1] step 1: Set & FrozenSet\n");
    PyObject *lst_init = PyList_New(2);
    PyList_SetItem(lst_init, 0, PyLong_FromLong(10));
    PyList_SetItem(lst_init, 1, PyLong_FromLong(20));
    PyObject *s = PySet_New(lst_init);
    CHECK(s != nullptr && PySet_Size(s) == 2);
    PyObject *k30 = PyLong_FromLong(30);
    PyObject *k10 = PyLong_FromLong(10);
    CHECK(PySet_Add(s, k30) == 0);
    CHECK(PySet_Size(s) == 3);
    CHECK(PySet_Contains(s, k30) == 1);
    CHECK(PySet_Discard(s, k10) == 1);
    CHECK(PySet_Size(s) == 2);
    PyObject *popped = PySet_Pop(s);
    CHECK(popped != nullptr);
    Py_DecRef(popped);
    CHECK(PySet_Size(s) == 1);
    CHECK(PySet_Clear(s) == 0);
    CHECK(PySet_Size(s) == 0);

    PyObject *fs = PyFrozenSet_New(lst_init);
    CHECK(fs != nullptr && PySet_Size(fs) == 2);
    CHECK(PySet_Add(fs, k30) == -1 && PyErr_Occurred() != nullptr);
    PyErr_Clear();
    Py_DecRef(fs);
    Py_DecRef(s);
    Py_DecRef(k30);
    Py_DecRef(k10);
    Py_DecRef(lst_init);

    // 2. Sequence protocol
    printf("[P1] step 2: Sequence protocol\n");
    PyObject *seq = PyList_New(3);
    PyList_SetItem(seq, 0, PyLong_FromLong(1));
    PyList_SetItem(seq, 1, PyLong_FromLong(2));
    PyList_SetItem(seq, 2, PyLong_FromLong(3));
    CHECK(PySequence_Check(seq) == 1);
    CHECK(PySequence_Size(seq) == 3);
    PyObject *last = PySequence_GetItem(seq, -1);
    CHECK(last != nullptr && PyLong_AsLong(last) == 3);
    Py_DecRef(last);
    PyObject *v99 = PyLong_FromLong(99);
    CHECK(PySequence_SetItem(seq, 1, v99) == 0);
    CHECK(PySequence_Contains(seq, v99) == 1);
    Py_DecRef(v99);
    PyObject *sl = PySequence_GetSlice(seq, 1, 3);
    CHECK(sl != nullptr && PySequence_Size(sl) == 2);
    PyObject *cat = PySequence_Concat(sl, sl);
    CHECK(cat != nullptr && PySequence_Size(cat) == 4);
    PyObject *rep = PySequence_Repeat(sl, 3);
    CHECK(rep != nullptr && PySequence_Size(rep) == 6);
    PyObject *tup = PySequence_Tuple(sl);
    CHECK(tup != nullptr && tup->ob_type == &PyTuple_Type && PyTuple_Size(tup) == 2);
    PyObject *fast = PySequence_Fast(sl, "err");
    CHECK(fast != nullptr);
    CHECK(PySequence_DelItem(seq, 0) == 0);
    CHECK(PySequence_Size(seq) == 2);
    Py_DecRef(fast);
    Py_DecRef(tup);
    Py_DecRef(rep);
    Py_DecRef(cat);
    Py_DecRef(sl);
    Py_DecRef(seq);

    // 3. Mapping protocol
    printf("[P1] step 3: Mapping protocol\n");
    PyObject *mp = PyDict_New();
    CHECK(PyMapping_Check(mp) == 1);
    PyObject *mv = PyLong_FromLong(123);
    CHECK(PyMapping_SetItemString(mp, "alpha", mv) == 0);
    Py_DecRef(mv);
    CHECK(PyMapping_Size(mp) == 1);
    CHECK(PyMapping_HasKeyString(mp, "alpha") == 1);
    CHECK(PyMapping_HasKeyString(mp, "beta") == 0);
    PyObject *got = PyMapping_GetItemString(mp, "alpha");
    CHECK(got != nullptr && PyLong_AsLong(got) == 123);
    Py_DecRef(got);
    PyObject *ks = PyMapping_Keys(mp);
    PyObject *vs = PyMapping_Values(mp);
    PyObject *its = PyMapping_Items(mp);
    CHECK(ks && PyList_Size(ks) == 1);
    CHECK(vs && PyList_Size(vs) == 1);
    CHECK(its && PyList_Size(its) == 1);
    Py_DecRef(ks);
    Py_DecRef(vs);
    Py_DecRef(its);
    Py_DecRef(mp);

    // 4. Vectorcall
    printf("[P1] step 4: Vectorcall\n");
    CHECK(PyRun_SimpleString(
        "def vc_fn(a, b, c=10):\n"
        "    return a * 100 + b * 10 + c\n"
        "class VCBox:\n"
        "    def __init__(self, base):\n"
        "        self.base = base\n"
        "    def add(self, x, y=1):\n"
        "        return self.base + x + y\n") == 0);
    PyObject *globs = PyEval_GetGlobals();
    PyObject *vc_fn = PyDict_GetItemString(globs, "vc_fn");
    CHECK(vc_fn != nullptr);
    PyObject *a1 = PyLong_FromLong(2);
    PyObject *a2 = PyLong_FromLong(3);
    PyObject *a3 = PyLong_FromLong(7);
    PyObject *vc_args[4] = {nullptr, a1, a2, a3};
    PyObject *kwnames = PyTuple_New(1);
    PyTuple_SetItem(kwnames, 0, PyUnicode_FromString("c"));
    PyObject *vc_res = PyObject_Vectorcall(vc_fn, vc_args + 1, 2 | PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames);
    CHECK(vc_res != nullptr && PyLong_AsLong(vc_res) == 237);
    Py_DecRef(vc_res);
    Py_DecRef(kwnames);

    PyObject *vc_cls = PyDict_GetItemString(globs, "VCBox");
    PyObject *box_arg = PyLong_FromLong(1000);
    PyObject *box = PyObject_VectorcallDict(vc_cls, &box_arg, 1, nullptr);
    CHECK(box != nullptr);
    Py_DecRef(box_arg);
    PyObject *mname = PyUnicode_FromString("add");
    PyObject *m_args[2] = {box, a2};
    PyObject *m_res = PyObject_VectorcallMethod(mname, m_args, 2, nullptr);
    CHECK(m_res != nullptr && PyLong_AsLong(m_res) == 1004);
    Py_DecRef(m_res);
    Py_DecRef(mname);
    Py_DecRef(box);
    Py_DecRef(a1);
    Py_DecRef(a2);
    Py_DecRef(a3);

    // 5. Compile & Eval
    printf("[P1] step 5: Compile & Eval\n");
    PyObject *co_eval = Py_CompileString("6 * 7", "<eval>", Py_eval_input);
    CHECK(co_eval != nullptr && co_eval->ob_type == &PyCode_Type);
    PyObject *ev_res = PyEval_EvalCode(co_eval, globs, globs);
    CHECK(ev_res != nullptr && PyLong_AsLong(ev_res) == 42);
    Py_DecRef(ev_res);
    Py_DecRef(co_eval);

    PyObject *custom_g = PyDict_New();
    PyObject *co_exec = Py_CompileString("x_compiled = 123 + 456", "<exec>", Py_file_input);
    CHECK(co_exec != nullptr);
    PyObject *ex_res = PyEval_EvalCode(co_exec, custom_g, custom_g);
    CHECK(ex_res != nullptr);
    Py_DecRef(ex_res);
    PyObject *xc = PyDict_GetItemString(custom_g, "x_compiled");
    CHECK(xc != nullptr && PyLong_AsLong(xc) == 579);
    Py_DecRef(co_exec);
    Py_DecRef(custom_g);

    // 6. ArgParse ((...), $, p, y#, s*) & PEP 489
    printf("[P1] step 6: ArgParse & PEP 489\n");
    PyObject *spec = PyObject_CallMethod(globs, "get", "s", "__spec__");
    if (spec) Py_DecRef(spec);
    PyErr_Clear();
    PyObject *p1mod = PyModule_FromDefAndSpec2(&p1_moddef, nullptr, 3);
    CHECK(p1mod != nullptr);
    CHECK(PyModule_ExecDef(p1mod, &p1_moddef) == 0);
    PyObject *p489 = PyObject_GetAttrString(p1mod, "PEP489_VAL");
    CHECK(p489 != nullptr && PyLong_AsLong(p489) == 489);
    Py_DecRef(p489);

    PyObject *parse_fn = PyObject_GetAttrString(p1mod, "parse_test");
    CHECK(parse_fn != nullptr);
    PyObject *pair = PyTuple_New(2);
    PyTuple_SetItem(pair, 0, PyLong_FromLong(10));
    PyTuple_SetItem(pair, 1, PyLong_FromLong(20));
    PyObject *b_arg = PyBytes_FromStringAndSize("abcde", 5);
    PyObject *s_arg = PyUnicode_FromString("hello!");
    PyObject *pargs = PyTuple_New(3);
    PyTuple_SetItem(pargs, 0, pair);
    PyTuple_SetItem(pargs, 1, b_arg);
    PyTuple_SetItem(pargs, 2, s_arg);
    PyObject *pkw = PyDict_New();
    PyDict_SetItemString(pkw, "flag", PyBool_FromLong(1));
    PyObject *pres = PyObject_Call(parse_fn, pargs, pkw);
    // 10 + 20 + 5 + 6 + 100 = 141
    CHECK(pres != nullptr && PyLong_AsLong(pres) == 141);
    Py_DecRef(pres);
    Py_DecRef(pkw);
    Py_DecRef(pargs);
    Py_DecRef(parse_fn);
    Py_DecRef(p1mod);

    // 7. Exception hierarchy & errno
    printf("[P1] step 7: Exceptions\n");
    CHECK(PyErr_GivenExceptionMatches(PyExc_FileNotFoundError, PyExc_OSError) == 1);
    CHECK(PyErr_GivenExceptionMatches(PyExc_FileNotFoundError, PyExc_Exception) == 1);
    CHECK(PyErr_GivenExceptionMatches(PyExc_ZeroDivisionError, PyExc_ArithmeticError) == 1);
    CHECK(PyErr_GivenExceptionMatches(PyExc_ZeroDivisionError, PyExc_LookupError) == 0);
    errno = ENOENT;
    CHECK(PyErr_SetFromErrnoWithFilename(PyExc_OSError, "missing.txt") == nullptr);
    CHECK(PyErr_ExceptionMatches(PyExc_FileNotFoundError) == 1);
    CHECK(PyErr_ExceptionMatches(PyExc_OSError) == 1);
    PyErr_Clear();

    // 8. Unicode & uint64_t
    printf("[P1] step 8: Unicode & uint64_t\n");
    PyObject *ufs = PyUnicode_DecodeFSDefault("path/test.txt");
    CHECK(ufs != nullptr && strcmp(PyUnicode_AsUTF8(ufs), "path/test.txt") == 0);
    PyObject *eb = PyUnicode_EncodeFSDefault(ufs);
    CHECK(eb != nullptr && strcmp(PyBytes_AsString(eb), "path/test.txt") == 0);
    Py_DecRef(eb);
    Py_DecRef(ufs);

    const uint16_t u16[] = {0x4F60, 0x597D}; // "你好"
    PyObject *uk2 = PyUnicode_FromKindAndData(PyUnicode_2BYTE_KIND, u16, 2);
    CHECK(uk2 != nullptr && strcmp(PyUnicode_AsUTF8(uk2), "你好") == 0);
    PyObject *enc = PyUnicode_AsEncodedString(uk2, "utf-8", "strict");
    CHECK(enc != nullptr && PyBytes_Size(enc) == 6);
    Py_DecRef(enc);
    Py_DecRef(uk2);

    uint64_t big = 0xFFFFFFFFFFFFFFF5ULL;
    PyObject *u64o = PyLong_FromUnsignedLongLong(big);
    CHECK(u64o != nullptr);
    uint64_t got_u64 = PyLong_AsUnsignedLongLong(u64o);
    CHECK(!PyErr_Occurred() && got_u64 == big);
    Py_DecRef(u64o);

    CHECK(Py_FinalizeEx() == 0);
    printf("ALL P1 TESTS OK\n");
    return 0;
}
