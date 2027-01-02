// capi_abi.h — internal CPython 3.15 ABI mirror for the binary-compat library.
// Build-time only; NOT distributed. Layouts match CPython 3.15.3 public headers
// on x86_64 LP64 (PyObject 16B, PyVarObject 24B, PyTypeObject 424B, etc.).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>

typedef intptr_t Py_ssize_t;
typedef Py_ssize_t Py_hash_t;
typedef unsigned char Py_UCS1;
typedef uint16_t Py_UCS2;
typedef uint32_t Py_UCS4;

struct _typeobject;
typedef struct _typeobject PyTypeObject;
typedef struct _object PyObject;
struct _object;
struct _ts;
typedef struct _ts PyThreadState;
struct _is;
typedef struct _is PyInterpreterState;
struct _frame;
typedef struct _frame PyFrameObject;
typedef struct _code PyCodeObject;

// ---- CPython 3.15 PyObject header (non-GIL build, little endian) ----
struct _object {
    union {
        int64_t ob_refcnt_full;
        struct {
            uint32_t ob_refcnt;
            uint16_t ob_overflow;
            uint16_t ob_flags;
        };
    };
    PyTypeObject *ob_type;
};
static_assert(sizeof(PyObject) == 16, "PyObject ABI size");
static_assert(offsetof(PyObject, ob_type) == 8, "PyObject ABI ob_type offset");

struct PyVarObject {
    PyObject ob_base;
    Py_ssize_t ob_size;
};
static_assert(sizeof(PyVarObject) == 24, "PyVarObject ABI size");

struct PyMethodDef {
    const char *ml_name;
    void *ml_meth;
    int ml_flags;
    const char *ml_doc;
};
static_assert(sizeof(PyMethodDef) == 32, "PyMethodDef ABI size");

struct PyModuleDef_Slot {
    int slot;
    void *value;
};

typedef struct PyModuleDef_Base {
    PyObject ob_base; // PyObject_HEAD
    PyObject *(*m_init)(void);
    Py_ssize_t m_index;
    PyObject *m_copy;
} PyModuleDef_Base;
static_assert(sizeof(PyModuleDef_Base) == 40, "PyModuleDef_Base ABI size");

struct PyModuleDef {
    PyModuleDef_Base m_base;
    const char *m_name;
    const char *m_doc;
    Py_ssize_t m_size;
    PyMethodDef *m_methods;
    PyModuleDef_Slot *m_slots;
    void *m_traverse;
    void *m_clear;
    void *m_free;
};
static_assert(sizeof(PyModuleDef) == 104, "PyModuleDef ABI size");
static_assert(offsetof(PyModuleDef, m_methods) == 64, "PyModuleDef m_methods offset");

// ---- PyTypeObject (424 bytes in CPython 3.15) ----
// Only common public fields are named; callback fields use void* (same size/alignment).
struct _typeobject {
    PyVarObject ob_base; // 0..23
    const char *tp_name; // 24
    Py_ssize_t tp_basicsize, tp_itemsize; // 32, 40
    void *tp_dealloc; // 48
    Py_ssize_t tp_vectorcall_offset; // 56
    void *tp_getattr; // 64
    void *tp_setattr; // 72
    void *tp_as_async; // 80
    void *tp_repr; // 88
    void *tp_as_number; // 96
    void *tp_as_sequence; // 104
    void *tp_as_mapping; // 112
    void *tp_hash; // 120
    void *tp_call; // 128
    void *tp_str; // 136
    void *tp_getattro; // 144
    void *tp_setattro; // 152
    void *tp_as_buffer; // 160
    unsigned long tp_flags; // 168
    const char *tp_doc; // 176
    void *tp_traverse; // 184
    void *tp_clear; // 192
    void *tp_richcompare; // 200
    Py_ssize_t tp_weaklistoffset; // 208
    void *tp_iter; // 216
    void *tp_iternext; // 224
    PyMethodDef *tp_methods; // 232
    void *tp_members; // 240
    void *tp_getset; // 248
    PyTypeObject *tp_base; // 256
    PyObject *tp_dict; // 264
    void *tp_descr_get; // 272
    void *tp_descr_set; // 280
    Py_ssize_t tp_dictoffset; // 288
    void *tp_init; // 296
    void *tp_alloc; // 304
    void *tp_new; // 312
    void *tp_free; // 320
    void *tp_is_gc; // 328
    PyObject *tp_bases; // 336
    PyObject *tp_mro; // 344
    PyObject *tp_cache; // 352
    void *tp_subclasses; // 360
    PyObject *tp_weaklist; // 368
    void *tp_del; // 376
    unsigned int tp_version_tag; // 384
    void *tp_finalize; // 392
    void *tp_vectorcall; // 400
    unsigned char tp_watched; // 408
    uint16_t tp_versions_used; // 410
    void *_tp_iteritem; // 416
};
static_assert(sizeof(PyTypeObject) == 424, "PyTypeObject ABI size");
static_assert(offsetof(PyTypeObject, tp_name) == 24, "tp_name offset");
static_assert(offsetof(PyTypeObject, tp_basicsize) == 32, "tp_basicsize offset");
static_assert(offsetof(PyTypeObject, tp_dealloc) == 48, "tp_dealloc offset");
static_assert(offsetof(PyTypeObject, tp_as_number) == 96, "tp_as_number offset");
static_assert(offsetof(PyTypeObject, tp_call) == 128, "tp_call offset");
static_assert(offsetof(PyTypeObject, tp_flags) == 168, "tp_flags offset");
static_assert(offsetof(PyTypeObject, tp_methods) == 232, "tp_methods offset");
static_assert(offsetof(PyTypeObject, tp_base) == 256, "tp_base offset");

// ---- Container public layouts matching CPython 3.15 ----
struct CapiExtList { // PyListObject
    PyVarObject ob_base; // 0..23
    PyObject **ob_item; // 24
    Py_ssize_t allocated; // 32
};
static_assert(sizeof(CapiExtList) == 40, "PyListObject ABI size");
static_assert(offsetof(CapiExtList, ob_item) == 24, "PyListObject ob_item offset");

struct CapiExtTuple { // PyTupleObject
    PyVarObject ob_base; // 0..23
    Py_hash_t ob_hash; // 24
    PyObject *ob_item[1]; // 32
};
static_assert(offsetof(CapiExtTuple, ob_item) == 32, "PyTupleObject ob_item offset");

struct CapiExtDict { // PyDictObject
    PyObject ob_base; // 0..15
    Py_ssize_t ma_used; // 16
    uint64_t _ma_watcher_tag; // 24
    void *ma_keys; // 32
    void *ma_values; // 40
};
static_assert(sizeof(CapiExtDict) == 48, "PyDictObject ABI size");
static_assert(offsetof(CapiExtDict, ma_used) == 16, "PyDictObject ma_used offset");

struct CapiExtLong { // PyLongObject (32 bytes)
    PyObject ob_base; // 0..15
    uintptr_t long_tag; // 16 (opaque placeholder of _PyLongValue)
    uint32_t ob_digit0; // 24
    uint32_t _pad;
};
static_assert(sizeof(CapiExtLong) == 32, "PyLongObject ABI size");

struct CapiExtFloat { // PyFloatObject
    PyObject ob_base;
    double ob_fval;
};
static_assert(sizeof(CapiExtFloat) == 24, "PyFloatObject ABI size");
static_assert(offsetof(CapiExtFloat, ob_fval) == 16, "PyFloatObject ob_fval offset");

struct CapiExtBytes { // PyBytesObject (flexible)
    PyVarObject ob_base; // 0..23
    Py_hash_t ob_shash; // 24
    char ob_sval[1]; // 32
};
static_assert(offsetof(CapiExtBytes, ob_sval) == 32, "PyBytesObject ob_sval offset");

struct CapiExtByteArray { // PyByteArrayObject (56 bytes)
    PyVarObject ob_base; // 0..23
    Py_ssize_t ob_alloc; // 24
    char *ob_bytes;      // 32
    char *ob_start;      // 40
    Py_ssize_t ob_exports; // 48
};
static_assert(sizeof(CapiExtByteArray) == 56, "PyByteArrayObject ABI size");

struct CapiExtUnicodeState { // opaque state word in PyASCIIObject
    uint32_t raw;
};
struct CapiExtASCII { // PyASCIIObject
    PyObject ob_base; // 0..15
    Py_ssize_t length; // 16
    Py_hash_t hash; // 24
    CapiExtUnicodeState state; // 32
    uint32_t _pad; // 36..39
};
static_assert(sizeof(CapiExtASCII) == 40, "PyASCIIObject ABI size");
static_assert(offsetof(CapiExtASCII, length) == 16, "PyASCIIObject length offset");

struct CapiExtCompactUnicode { // PyCompactUnicodeObject
    CapiExtASCII _base; // 0..39
    Py_ssize_t utf8_length; // 40
    char *utf8; // 48
};
static_assert(sizeof(CapiExtCompactUnicode) == 56, "PyCompactUnicodeObject ABI size");

struct CapiExtUnicode { // PyUnicodeObject
    CapiExtCompactUnicode _base; // 0..55
    void *data; // 56
};
static_assert(sizeof(CapiExtUnicode) == 64, "PyUnicodeObject ABI size");

// Py_buffer (80 bytes)
struct Py_buffer {
    void *buf;
    PyObject *obj;
    Py_ssize_t len;
    Py_ssize_t itemsize;
    int readonly;
    int ndim;
    char *format;
    Py_ssize_t *shape;
    Py_ssize_t *strides;
    Py_ssize_t *suboffsets;
    void *internal;
};
static_assert(sizeof(Py_buffer) == 80, "Py_buffer ABI size");

typedef struct {
    int cf_flags;
    int cf_feature_version;
} PyCompilerFlags;

// ---- constants ----
#define METH_VARARGS 0x0001
#define METH_KEYWORDS 0x0002
#define METH_NOARGS 0x0004
#define METH_O 0x0008
#define METH_CLASS 0x0010
#define METH_STATIC 0x0020
#define METH_COEXIST 0x0040
#define METH_FASTCALL 0x0080
#define METH_METHOD 0x0200

#define Py_single_input 256
#define Py_file_input 257
#define Py_eval_input 258

#define Py_TPFLAGS_HEAPTYPE (1UL << 9)
#define Py_TPFLAGS_BASETYPE (1UL << 10)
#define Py_TPFLAGS_READY (1UL << 12)
#define Py_TPFLAGS_HAVE_GC (1UL << 14)
#define Py_TPFLAGS_LONG_SUBCLASS (1UL << 24)
#define Py_TPFLAGS_LIST_SUBCLASS (1UL << 25)
#define Py_TPFLAGS_TUPLE_SUBCLASS (1UL << 26)
#define Py_TPFLAGS_BYTES_SUBCLASS (1UL << 27)
#define Py_TPFLAGS_UNICODE_SUBCLASS (1UL << 28)
#define Py_TPFLAGS_DICT_SUBCLASS (1UL << 29)
#define Py_TPFLAGS_BASE_EXC_SUBCLASS (1UL << 30)
#define Py_TPFLAGS_TYPE_SUBCLASS (1UL << 31)

#define Py_LT 0
#define Py_LE 1
#define Py_EQ 2
#define Py_NE 3
#define Py_GT 4
#define Py_GE 5

// CPython 3.15 static immortal refcount header (low 32 bits = 0xc0000000,
// plus static marker in high bits).
#define CAPI_STATIC_IMMORTAL_INIT (int64_t)0x00050000c0000000LL

typedef enum { PyGILState_LOCKED = 0, PyGILState_UNLOCKED = 1 } PyGILState_STATE;

typedef struct {
    int slot;
    void *pfunc;
} PyType_Slot;

typedef struct {
    const char *name;
    int basicsize;
    int itemsize;
    unsigned int flags;
    PyType_Slot *slots;
} PyType_Spec;

typedef struct {
    const char *name;
    void *(*getter)(PyObject *, void *);
    int (*setter)(PyObject *, PyObject *, void *);
    const char *doc;
    void *closure;
} PyGetSetDef;

typedef struct {
    const char *name;
    int type;
    Py_ssize_t offset;
    int flags;
    const char *doc;
} PyMemberDef;

// PyMemberDef types & flags
#define Py_T_SHORT 0
#define Py_T_INT 1
#define Py_T_LONG 2
#define Py_T_FLOAT 3
#define Py_T_DOUBLE 4
#define Py_T_STRING 5
#define Py_T_OBJECT 6
#define Py_T_CHAR 7
#define Py_T_BYTE 8
#define Py_T_UBYTE 9
#define Py_T_USHORT 10
#define Py_T_UINT 11
#define Py_T_ULONG 12
#define Py_T_STRING_INPLACE 13
#define Py_T_BOOL 14
#define Py_T_LONGLONG 17
#define Py_T_ULONGLONG 18
#define Py_T_PYSSIZET 19
#define Py_T_OBJECT_EX 16
#define Py_READONLY 1

typedef struct {
    int _type; // 0=OK, 1=ERROR, 2=EXIT
    const char *func;
    const char *err_msg;
    int exitcode;
} PyStatus;

typedef struct {
    Py_ssize_t length;
    wchar_t **items;
} PyWideStringList;

typedef struct {
    int _config_init;
    int parse_argv;
    int isolated;
    int use_environment;
    int configure_locale;
    int coerce_c_locale;
    int coerce_c_locale_warn;
    int utf8_mode;
    int dev_mode;
    int allocator;
} PyPreConfig;

typedef struct {
    int _config_init;
    int isolated;
    int use_environment;
    int dev_mode;
    int install_signal_handlers;
    int use_hash_seed;
    unsigned long hash_seed;
    int faulthandler;
    int tracemalloc;
    int import_time;
    int code_debug_ranges;
    int show_ref_count;
    int dump_refs;
    int dump_refs_file;
    int malloc_stats;
    wchar_t *filesystem_encoding;
    wchar_t *filesystem_errors;
    wchar_t *pycache_prefix;
    int parse_argv;
    PyWideStringList orig_argv;
    PyWideStringList argv;
} PyConfig;

// ---- core type objects exported with CPython symbol names ----
#define CAPI_CORE_TYPE(n) extern "C" PyTypeObject n;
#include "capi_core_types.inc"
#undef CAPI_CORE_TYPE

// internal convenience macros (host compiles with CPython headers; these only
// serve our own implementation translation units).
static inline PyTypeObject *capi_py_typeof(PyObject *o) { return o ? o->ob_type : nullptr; }
#define Py_TYPE(o) capi_py_typeof((PyObject *)(o))
#define PyUnicode_Check(o) (Py_TYPE(o) == &PyUnicode_Type)
#define PyLong_Check(o) (Py_TYPE(o) == &PyLong_Type || Py_TYPE(o) == &PyBool_Type)
#define PyBytes_Check(o) (Py_TYPE(o) == &PyBytes_Type)
#define PyList_Check(o) (Py_TYPE(o) == &PyList_Type)
#define PyTuple_Check(o) (Py_TYPE(o) == &PyTuple_Type)
#define PyDict_Check(o) (Py_TYPE(o) == &PyDict_Type)
#define PyBool_Check(o) (Py_TYPE(o) == &PyBool_Type)
#define PyFloat_Check(o) (Py_TYPE(o) == &PyFloat_Type)
#define PyModule_Check(o) (Py_TYPE(o) == &PyModule_Type)
#define PyCFunction_Check(o) (Py_TYPE(o) == &PyCFunction_Type)

// ---- exported data symbols (defined in generated/capi_core.cpp) ----
#define CAPI_EXC_DATA(n) extern "C" PyObject *n;
#include "capi_exc_data.inc"
#undef CAPI_EXC_DATA


// ---- C API prototypes (implemented subset) ----
extern "C" {
// init / state
void Py_Initialize(void);
void Py_InitializeEx(int initsigs);
int Py_IsInitialized(void);
void Py_Finalize(void);
int Py_FinalizeEx(void);
void Py_FatalError(const char *message);
const char *Py_GetVersion(void);
const char *Py_GetPlatform(void);
const char *Py_GetCopyright(void);
const char *Py_GetCompiler(void);
const char *Py_GetBuildInfo(void);
wchar_t *Py_GetProgramName(void);
void Py_SetProgramName(const wchar_t *name);
wchar_t *Py_GetPythonHome(void);
void Py_SetPythonHome(const wchar_t *home);
void Py_SetPath(const wchar_t *path);
wchar_t *Py_GetPath(void);
int Py_AtExit(void (*func)(void));
int PyImport_AppendInittab(const char *name, PyObject *(*initfunc)(void));
PyObject *PyImport_ImportModule(const char *name);
PyObject *PyImport_ImportModuleLevel(const char *name, PyObject *globals, PyObject *locals, PyObject *fromlist, int level);
PyObject *PyImport_Import(PyObject *name);
PyObject *PyImport_AddModule(const char *name);
PyObject *PyImport_AddModuleObject(PyObject *name);
PyObject *PyImport_GetModuleDict(void);
PyObject *PyImport_GetModule(PyObject *name);

// run / eval
int PyRun_SimpleString(const char *s);
int PyRun_SimpleStringFlags(const char *s, PyCompilerFlags *flags);
PyObject *PyRun_String(const char *str, int start, PyObject *globals, PyObject *locals);
PyObject *PyRun_StringFlags(const char *str, int start, PyObject *globals, PyObject *locals, PyCompilerFlags *flags);
int PyRun_SimpleFile(FILE *fp, const char *filename);
int PyRun_SimpleFileEx(FILE *fp, const char *filename, int closeit);
PyObject *PyRun_File(FILE *fp, const char *filename, int start, PyObject *globals, PyObject *locals);
PyObject *PyRun_FileEx(FILE *fp, const char *filename, int start, PyObject *globals, PyObject *locals, int closeit);

// refcount / memory
void Py_IncRef(PyObject *o);
void Py_DecRef(PyObject *o);
void _Py_IncRef(PyObject *o);
void _Py_DecRef(PyObject *o);
PyObject *Py_NewRef(PyObject *o);
PyObject *Py_XNewRef(PyObject *o);
Py_ssize_t Py_REFCNT(PyObject *o);
void _Py_SetRefcnt(PyObject *o, Py_ssize_t refcnt);
void _Py_Dealloc(PyObject *o);
void _Py_NewReference(PyObject *o);
void _Py_NewReferenceNoTotal(PyObject *o);
int Py_Is(PyObject *x, PyObject *y);
void *PyMem_Malloc(size_t n);
void *PyMem_Calloc(size_t nelem, size_t elsize);
void *PyMem_Realloc(void *p, size_t n);
void PyMem_Free(void *p);
void *PyMem_RawMalloc(size_t n);
void *PyMem_RawCalloc(size_t nelem, size_t elsize);
void *PyMem_RawRealloc(void *p, size_t n);
void PyMem_RawFree(void *p);
void *PyObject_Malloc(size_t n);
void *PyObject_Calloc(size_t nelem, size_t elsize);
void *PyObject_Realloc(void *p, size_t n);
void PyObject_Free(void *p);

// errors / exceptions
PyObject *PyErr_Occurred(void);
void PyErr_SetString(PyObject *type, const char *message);
void PyErr_SetObject(PyObject *type, PyObject *value);
void PyErr_SetNone(PyObject *type);
void PyErr_Format(PyObject *type, const char *format, ...);
void PyErr_FormatV(PyObject *type, const char *format, va_list vargs);
void PyErr_Clear(void);
void PyErr_Fetch(PyObject **ptype, PyObject **pvalue, PyObject **ptraceback);
void PyErr_Restore(PyObject *type, PyObject *value, PyObject *traceback);
void PyErr_Print(void);
void PyErr_PrintEx(int set_sys_last_vars);
int PyErr_ExceptionMatches(PyObject *exc);
int PyErr_GivenExceptionMatches(PyObject *given, PyObject *exc);
PyObject *PyErr_NewException(const char *name, PyObject *base, PyObject *dict);
PyObject *PyErr_NewExceptionWithDoc(const char *name, const char *doc, PyObject *base, PyObject *dict);
PyObject *PyErr_NoMemory(void);
void PyErr_BadArgument(void);
void PyErr_BadInternalCall(void);
PyObject *PyErr_GetRaisedException(void);
void PyErr_SetRaisedException(PyObject *exc);

// objects
PyObject *PyObject_Repr(PyObject *o);
PyObject *PyObject_Str(PyObject *o);
int PyObject_Print(PyObject *o, FILE *fp, int flags);
PyObject *PyObject_Type(PyObject *o);
int PyObject_IsTrue(PyObject *o);
int PyObject_Not(PyObject *o);
PyObject *PyObject_GetAttr(PyObject *o, PyObject *name);
PyObject *PyObject_GetAttrString(PyObject *o, const char *name);
int PyObject_SetAttr(PyObject *o, PyObject *name, PyObject *v);
int PyObject_SetAttrString(PyObject *o, const char *name, PyObject *v);
int PyObject_HasAttr(PyObject *o, PyObject *name);
int PyObject_HasAttrString(PyObject *o, const char *name);
PyObject *PyObject_GetItem(PyObject *o, PyObject *key);
int PyObject_SetItem(PyObject *o, PyObject *key, PyObject *v);
int PyObject_DelItem(PyObject *o, PyObject *key);
PyObject *PyObject_Call(PyObject *callable, PyObject *args, PyObject *kwargs);
PyObject *PyObject_CallObject(PyObject *callable, PyObject *args);
PyObject *PyObject_CallNoArgs(PyObject *callable);
PyObject *PyObject_CallOneArg(PyObject *callable, PyObject *arg);
PyObject *PyObject_CallFunction(PyObject *callable, const char *format, ...);
PyObject *PyObject_CallFunctionObjArgs(PyObject *callable, ...);
PyObject *PyObject_CallMethod(PyObject *obj, const char *name, const char *format, ...);
PyObject *PyObject_CallMethodObjArgs(PyObject *obj, PyObject *name, ...);
Py_ssize_t PyObject_Length(PyObject *o);
Py_ssize_t PyObject_Size(PyObject *o);
Py_hash_t PyObject_Hash(PyObject *o);
PyObject *PyObject_RichCompare(PyObject *o1, PyObject *o2, int opid);
int PyObject_RichCompareBool(PyObject *o1, PyObject *o2, int opid);
int PyObject_IsInstance(PyObject *inst, PyObject *cls);
int PyObject_IsSubclass(PyObject *derived, PyObject *cls);
int PyCallable_Check(PyObject *o);
PyObject *PyObject_GetIter(PyObject *o);
PyObject *PyIter_Next(PyObject *o);
int PyIter_Check(PyObject *o);
int PyObject_GetBuffer(PyObject *obj, Py_buffer *view, int flags);
void PyBuffer_Release(Py_buffer *view);
int PyObject_CheckBuffer(PyObject *obj);

// types
int PyType_Ready(PyTypeObject *type);
int PyType_IsSubtype(PyTypeObject *a, PyTypeObject *b);

// numbers
PyObject *PyLong_FromLong(long v);
PyObject *PyLong_FromLongLong(long long v);
PyObject *PyLong_FromUnsignedLong(unsigned long v);
PyObject *PyLong_FromUnsignedLongLong(unsigned long long v);
PyObject *PyLong_FromSsize_t(Py_ssize_t v);
PyObject *PyLong_FromSize_t(size_t v);
PyObject *PyLong_FromDouble(double v);
long PyLong_AsLong(PyObject *o);
long long PyLong_AsLongLong(PyObject *o);
unsigned long PyLong_AsUnsignedLong(PyObject *o);
unsigned long long PyLong_AsUnsignedLongLong(PyObject *o);
Py_ssize_t PyLong_AsSsize_t(PyObject *o);
size_t PyLong_AsSize_t(PyObject *o);
double PyLong_AsDouble(PyObject *o);
long PyLong_AsLongAndOverflow(PyObject *o, int *overflow);
long long PyLong_AsLongLongAndOverflow(PyObject *o, int *overflow);
PyObject *PyBool_FromLong(long v);
PyObject *PyFloat_FromDouble(double v);
double PyFloat_AsDouble(PyObject *o);
double PyFloat_GetMax(void);
double PyFloat_GetMin(void);
PyObject *PyNumber_Add(PyObject *o1, PyObject *o2);
PyObject *PyNumber_Subtract(PyObject *o1, PyObject *o2);
PyObject *PyNumber_Multiply(PyObject *o1, PyObject *o2);
PyObject *PyNumber_TrueDivide(PyObject *o1, PyObject *o2);
PyObject *PyNumber_FloorDivide(PyObject *o1, PyObject *o2);
PyObject *PyNumber_Remainder(PyObject *o1, PyObject *o2);
PyObject *PyNumber_Power(PyObject *o1, PyObject *o2, PyObject *o3);
PyObject *PyNumber_Negative(PyObject *o);
PyObject *PyNumber_Positive(PyObject *o);
PyObject *PyNumber_Absolute(PyObject *o);
int PyNumber_Check(PyObject *o);
PyObject *PyNumber_Long(PyObject *o);
PyObject *PyNumber_Float(PyObject *o);
PyObject *PyNumber_Index(PyObject *o);
PyObject *PyNumber_Invert(PyObject *o);

// strings / bytes
PyObject *PyUnicode_FromString(const char *u);
PyObject *PyUnicode_FromStringAndSize(const char *u, Py_ssize_t size);
PyObject *PyUnicode_FromObject(PyObject *o);
PyObject *PyUnicode_DecodeUTF8(const char *s, Py_ssize_t size, const char *errors);
const char *PyUnicode_AsUTF8(PyObject *unicode);
const char *PyUnicode_AsUTF8AndSize(PyObject *unicode, Py_ssize_t *size);
PyObject *PyUnicode_AsUTF8String(PyObject *unicode);
Py_ssize_t PyUnicode_GetLength(PyObject *unicode);
Py_ssize_t PyUnicode_GetSize(PyObject *unicode);
int PyUnicode_Compare(PyObject *left, PyObject *right);
int PyUnicode_CompareWithASCIIString(PyObject *unicode, const char *string);
int PyUnicode_EqualToUTF8(PyObject *unicode, const char *string);
int PyUnicode_EqualToUTF8AndSize(PyObject *unicode, const char *string, Py_ssize_t size);
PyObject *PyUnicode_Concat(PyObject *left, PyObject *right);
PyObject *PyUnicode_FromFormat(const char *format, ...);
PyObject *PyBytes_FromString(const char *v);
PyObject *PyBytes_FromStringAndSize(const char *v, Py_ssize_t len);
char *PyBytes_AsString(PyObject *o);
int PyBytes_AsStringAndSize(PyObject *obj, char **buffer, Py_ssize_t *length);
Py_ssize_t PyBytes_Size(PyObject *o);
PyObject *PyByteArray_FromStringAndSize(const char *string, Py_ssize_t len);
char *PyByteArray_AsString(PyObject *o);
Py_ssize_t PyByteArray_Size(PyObject *o);

// containers
PyObject *PyList_New(Py_ssize_t len);
Py_ssize_t PyList_Size(PyObject *o);
PyObject *PyList_GetItem(PyObject *o, Py_ssize_t i);
int PyList_SetItem(PyObject *o, Py_ssize_t i, PyObject *item);
int PyList_Append(PyObject *o, PyObject *item);
int PyList_Insert(PyObject *o, Py_ssize_t where, PyObject *item);
int PyList_Clear(PyObject *o);
int PyList_Reverse(PyObject *o);
PyObject *PyList_GetSlice(PyObject *o, Py_ssize_t low, Py_ssize_t high);
int PyList_SetSlice(PyObject *o, Py_ssize_t low, Py_ssize_t high, PyObject *list);
PyObject *PyList_AsTuple(PyObject *o);
int PyList_Extend(PyObject *o, PyObject *iterable);
PyObject *PyTuple_New(Py_ssize_t len);
Py_ssize_t PyTuple_Size(PyObject *o);
PyObject *PyTuple_GetItem(PyObject *o, Py_ssize_t i);
int PyTuple_SetItem(PyObject *o, Py_ssize_t i, PyObject *item);
PyObject *PyTuple_GetSlice(PyObject *o, Py_ssize_t low, Py_ssize_t high);
PyObject *PyTuple_Pack(Py_ssize_t n, ...);
PyObject *PyTuple_FromArray(PyObject *const *array, Py_ssize_t size);
PyObject *PyDict_New(void);
PyObject *PyDict_GetItem(PyObject *mp, PyObject *key);
PyObject *PyDict_GetItemWithError(PyObject *mp, PyObject *key);
int PyDict_GetItemRef(PyObject *mp, PyObject *key, PyObject **result);
PyObject *PyDict_GetItemString(PyObject *dp, const char *key);
int PyDict_GetItemStringRef(PyObject *dp, const char *key, PyObject **result);
int PyDict_SetItem(PyObject *mp, PyObject *key, PyObject *item);
int PyDict_SetItemString(PyObject *dp, const char *key, PyObject *item);
int PyDict_DelItem(PyObject *mp, PyObject *key);
int PyDict_DelItemString(PyObject *dp, const char *key);
int PyDict_Contains(PyObject *mp, PyObject *key);
int PyDict_ContainsString(PyObject *dp, const char *key);
Py_ssize_t PyDict_Size(PyObject *mp);
void PyDict_Clear(PyObject *mp);
int PyDict_Next(PyObject *mp, Py_ssize_t *pos, PyObject **key, PyObject **value);
PyObject *PyDict_Keys(PyObject *mp);
PyObject *PyDict_Values(PyObject *mp);
PyObject *PyDict_Items(PyObject *mp);
PyObject *PyDict_Copy(PyObject *mp);
int PyDict_Update(PyObject *mp, PyObject *other);
PyObject *PyDict_SetDefault(PyObject *mp, PyObject *key, PyObject *defaultobj);

// capsules
PyObject *PyCapsule_New(void *pointer, const char *name, void (*destructor)(PyObject *));
int PyCapsule_IsValid(PyObject *capsule, const char *name);
void *PyCapsule_GetPointer(PyObject *capsule, const char *name);
const char *PyCapsule_GetName(PyObject *capsule);
void *PyCapsule_GetContext(PyObject *capsule);
int PyCapsule_SetPointer(PyObject *capsule, void *pointer);
int PyCapsule_SetName(PyObject *capsule, const char *name);
int PyCapsule_SetContext(PyObject *capsule, void *context);
void *PyCapsule_GetDestructor(PyObject *capsule);
int PyCapsule_SetDestructor(PyObject *capsule, void (*destructor)(PyObject *));

// modules
PyObject *PyModule_New(const char *name);
PyObject *PyModule_NewObject(PyObject *name);
PyObject *PyModule_Create2(PyModuleDef *def, int module_api_version);
PyObject *PyModuleDef_Init(PyModuleDef *def);
PyObject *PyModule_GetDict(PyObject *module);
PyObject *PyModule_GetNameObject(PyObject *module);
const char *PyModule_GetName(PyObject *module);
PyModuleDef *PyModule_GetDef(PyObject *module);
const char *PyModule_GetFilename(PyObject *module);
PyObject *PyModule_GetFilenameObject(PyObject *module);
void *PyModule_GetState(PyObject *module);
int PyModule_AddObject(PyObject *module, const char *name, PyObject *value);
int PyModule_AddObjectRef(PyObject *module, const char *name, PyObject *value);
int PyModule_AddFunctions(PyObject *module, PyMethodDef *functions);
int PyModule_AddStringConstant(PyObject *module, const char *name, const char *value);
int PyModule_AddIntConstant(PyObject *module, const char *name, long value);
int PyModule_AddType(PyObject *module, PyTypeObject *type);
int PyModule_SetDocString(PyObject *module, const char *doc);

// arg parsing / building
int PyArg_ParseTuple(PyObject *args, const char *format, ...);
int PyArg_ParseTuple_SizeT(PyObject *args, const char *format, ...);
int PyArg_ParseTupleAndKeywords(PyObject *args, PyObject *kw, const char *format, char *const *kwlist, ...);
int PyArg_ParseTupleAndKeywords_SizeT(PyObject *args, PyObject *kw, const char *format, char *const *kwlist, ...);
int PyArg_UnpackTuple(PyObject *args, const char *name, Py_ssize_t min, Py_ssize_t max, ...);
int PyArg_ValidateKeywordArguments(PyObject *kw);
PyObject *Py_BuildValue(const char *format, ...);
PyObject *Py_BuildValue_SizeT(const char *format, ...);

// sys / eval / GIL
PyObject *PySys_GetObject(const char *name);
int PySys_SetObject(const char *name, PyObject *v);
void PySys_SetArgv(int argc, wchar_t **argv);
void PySys_SetArgvEx(int argc, wchar_t **argv, int updatepath);
void PySys_WriteStdout(const char *format, ...);
void PySys_WriteStderr(const char *format, ...);
PyObject *PyEval_GetBuiltins(void);
PyObject *PyEval_GetGlobals(void);
PyObject *PyEval_GetLocals(void);
PyObject *PyEval_CallObjectWithKeywords(PyObject *func, PyObject *args, PyObject *kwargs);
PyObject *PyEval_CallFunction(PyObject *func, const char *format, ...);
PyObject *PyEval_CallMethod(PyObject *obj, const char *name, const char *format, ...);
PyThreadState *PyEval_SaveThread(void);
void PyEval_RestoreThread(PyThreadState *tstate);
void PyEval_AcquireLock(void);
void PyEval_ReleaseLock(void);
void PyEval_InitThreads(void);
int PyEval_ThreadsInitialized(void);
PyGILState_STATE PyGILState_Ensure(void);
void PyGILState_Release(PyGILState_STATE state);
int PyGILState_Check(void);
PyThreadState *PyGILState_GetThisThreadState(void);
PyThreadState *PyThreadState_Get(void);
PyThreadState *PyThreadState_GetUnchecked(void);

// import inittab struct
typedef struct _inittab {
    const char *name;
    PyObject *(*initfunc)(void);
} PyInittab;
int PyImport_ExtendInittab(PyInittab *newtab);

// PyStatus / PyPreConfig / PyConfig (modern initialization)
PyStatus PyStatus_Ok(void);
PyStatus PyStatus_Error(const char *err_msg);
PyStatus PyStatus_NoMemory(void);
PyStatus PyStatus_Exit(int exitcode);
int PyStatus_Exception(PyStatus err);
int PyStatus_IsError(PyStatus err);
int PyStatus_IsExit(PyStatus err);
PyStatus PyWideStringList_Append(PyWideStringList *list, const wchar_t *item);
PyStatus PyWideStringList_Insert(PyWideStringList *list, Py_ssize_t index, const wchar_t *item);
void PyPreConfig_InitPythonConfig(PyPreConfig *config);
void PyPreConfig_InitIsolatedConfig(PyPreConfig *config);
PyStatus Py_PreInitialize(const PyPreConfig *src_config);
PyStatus Py_PreInitializeFromBytesArgs(const PyPreConfig *src_config, Py_ssize_t argc, char **argv);
PyStatus Py_PreInitializeFromArgs(const PyPreConfig *src_config, Py_ssize_t argc, wchar_t **argv);
void PyConfig_InitPythonConfig(PyConfig *config);
void PyConfig_InitIsolatedConfig(PyConfig *config);
void PyConfig_Clear(PyConfig *config);
PyStatus PyConfig_SetString(PyConfig *config, wchar_t **config_str, const wchar_t *str);
PyStatus PyConfig_SetBytesString(PyConfig *config, wchar_t **config_str, const char *str);
PyStatus PyConfig_SetArgv(PyConfig *config, Py_ssize_t argc, wchar_t *const *argv);
PyStatus PyConfig_SetBytesArgv(PyConfig *config, Py_ssize_t argc, char *const *argv);
PyStatus PyConfig_SetWideStringList(PyConfig *config, PyWideStringList *list, Py_ssize_t length, wchar_t **items);
PyStatus PyConfig_Read(PyConfig *config);
PyStatus Py_InitializeFromConfig(const PyConfig *config);
void Py_ExitStatusException(PyStatus err);

// custom type & object allocation
PyObject *PyType_GenericAlloc(PyTypeObject *type, Py_ssize_t nitems);
PyObject *PyType_GenericNew(PyTypeObject *type, PyObject *args, PyObject *kwds);
PyObject *PyObject_GenericGetAttr(PyObject *obj, PyObject *name);
int PyObject_GenericSetAttr(PyObject *obj, PyObject *name, PyObject *value);
PyObject *_PyObject_New(PyTypeObject *type);
PyVarObject *_PyObject_NewVar(PyTypeObject *type, Py_ssize_t nitems);
PyObject *PyObject_Init(PyObject *op, PyTypeObject *type);
PyVarObject *PyObject_InitVar(PyVarObject *op, PyTypeObject *type, Py_ssize_t size);

// P1: types & constants
extern PyTypeObject PySet_Type;
extern PyTypeObject PyFrozenSet_Type;
extern PyTypeObject PyCode_Type;
#define Py_mod_create 1
#define Py_mod_exec 2
#define PyUnicode_1BYTE_KIND 1
#define PyUnicode_2BYTE_KIND 2
#define PyUnicode_4BYTE_KIND 4
#define PY_VECTORCALL_ARGUMENTS_OFFSET ((size_t)1 << (8 * sizeof(size_t) - 1))

// P1: Set / FrozenSet
PyObject *PySet_New(PyObject *iterable);
PyObject *PyFrozenSet_New(PyObject *iterable);
Py_ssize_t PySet_Size(PyObject *anyset);
int PySet_Contains(PyObject *anyset, PyObject *key);
int PySet_Add(PyObject *set, PyObject *key);
int PySet_Discard(PyObject *set, PyObject *key);
int PySet_Clear(PyObject *set);
PyObject *PySet_Pop(PyObject *set);

// P1: Sequence protocol
int PySequence_Check(PyObject *o);
Py_ssize_t PySequence_Size(PyObject *o);
Py_ssize_t PySequence_Length(PyObject *o);
PyObject *PySequence_GetItem(PyObject *o, Py_ssize_t i);
int PySequence_SetItem(PyObject *o, Py_ssize_t i, PyObject *v);
int PySequence_DelItem(PyObject *o, Py_ssize_t i);
PyObject *PySequence_GetSlice(PyObject *o, Py_ssize_t i1, Py_ssize_t i2);
int PySequence_Contains(PyObject *seq, PyObject *ob);
PyObject *PySequence_Concat(PyObject *o1, PyObject *o2);
PyObject *PySequence_Repeat(PyObject *o, Py_ssize_t count);
PyObject *PySequence_Tuple(PyObject *v);
PyObject *PySequence_List(PyObject *v);
PyObject *PySequence_Fast(PyObject *v, const char *m);

// P1: Mapping protocol
int PyMapping_Check(PyObject *o);
Py_ssize_t PyMapping_Size(PyObject *o);
Py_ssize_t PyMapping_Length(PyObject *o);
int PyMapping_HasKeyString(PyObject *o, const char *key);
int PyMapping_HasKey(PyObject *o, PyObject *key);
PyObject *PyMapping_GetItemString(PyObject *o, const char *key);
int PyMapping_SetItemString(PyObject *o, const char *key, PyObject *value);
PyObject *PyMapping_Keys(PyObject *o);
PyObject *PyMapping_Values(PyObject *o);
PyObject *PyMapping_Items(PyObject *o);

// P1: Vectorcall
PyObject *PyObject_Vectorcall(PyObject *callable, PyObject *const *args, size_t nargsf, PyObject *kwnames);
PyObject *PyObject_VectorcallDict(PyObject *callable, PyObject *const *args, size_t nargsf, PyObject *kwargs);
PyObject *PyObject_VectorcallMethod(PyObject *name, PyObject *const *args, size_t nargsf, PyObject *kwnames);
PyObject *PyVectorcall_Call(PyObject *callable, PyObject *tuple, PyObject *dict);

// P1: Compile & Eval
PyObject *Py_CompileString(const char *str, const char *filename, int start);
PyObject *Py_CompileStringExFlags(const char *str, const char *filename, int start, void *flags, int optimize);
PyObject *Py_CompileStringObject(const char *str, PyObject *filename, int start, void *flags, int optimize);
PyObject *PyEval_EvalCode(PyObject *co, PyObject *globals, PyObject *locals);
PyObject *PyEval_EvalCodeEx(PyObject *co, PyObject *globals, PyObject *locals,
                            PyObject *const *args, int argcount,
                            PyObject *const *kws, int kwcount,
                            PyObject *const *defs, int defcount,
                            PyObject *kwdefs, PyObject *closure);

// P1: PEP 489 multi-phase init
PyObject *PyModuleDef_Init(PyModuleDef *def);
PyObject *PyModule_FromDefAndSpec2(PyModuleDef *def, PyObject *spec, int module_api_version);
int PyModule_ExecDef(PyObject *module, PyModuleDef *def);

// P1: Exceptions
PyObject *PyErr_SetFromErrno(PyObject *exc);
PyObject *PyErr_SetFromErrnoWithFilename(PyObject *exc, const char *filename);
PyObject *PyErr_SetFromErrnoWithFilenameObject(PyObject *exc, PyObject *filenameObject);
void PyErr_NormalizeException(PyObject **exc, PyObject **val, PyObject **tb);
void PyErr_WriteUnraisable(PyObject *obj);

// P1: Unicode & Int
PyObject *PyUnicode_DecodeFSDefault(const char *s);
PyObject *PyUnicode_DecodeFSDefaultAndSize(const char *s, Py_ssize_t size);
PyObject *PyUnicode_EncodeFSDefault(PyObject *unicode);
PyObject *PyUnicode_AsEncodedString(PyObject *unicode, const char *encoding, const char *errors);
PyObject *PyUnicode_FromKindAndData(int kind, const void *buffer, Py_ssize_t size);
void PyUnicode_InternInPlace(PyObject **unicode);
unsigned long long PyLong_AsUnsignedLongLongMask(PyObject *o);
}
