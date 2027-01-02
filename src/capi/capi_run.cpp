// capi_run.cpp — interpreter lifecycle, PyRun_*, PySys_*, PyEval/GIL basics.
#include "capi_internal.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace capi {

static std::wstring g_getpath_storage = L"Lib";

static std::string wide_to_utf8(const wchar_t *w) {
    if (!w)
        return "";
    std::string out;
    for (const wchar_t *p = w; *p; ++p) {
        uint32_t cp = (uint32_t)*p;
        if (sizeof(wchar_t) == 2 && cp >= 0xD800 && cp <= 0xDBFF && p[1] >= 0xDC00 && p[1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + ((uint32_t)p[1] - 0xDC00);
            ++p;
        }
        if (cp < 0x80) {
            out.push_back((char)cp);
        } else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

static void add_existing_path(const std::string &dir) {
    if (!g.vm || dir.empty())
        return;
#ifndef _WIN32
    if (access(dir.c_str(), R_OK) != 0)
        return;
#else
    if (_access(dir.c_str(), 0) != 0)
        return;
#endif
    try {
        pyl::pyl_add_path(*g.vm, dir.c_str());
    } catch (...) {
    }
}

static void preinit_paths_env() {
    std::vector<std::string> cands;
#ifndef _WIN32
    Dl_info info;
    if (dladdr((void *)&Py_Initialize, &info) && info.dli_fname) {
        std::string libpath(info.dli_fname);
        size_t slash = libpath.rfind('/');
        std::string dir = slash == std::string::npos ? "/" : libpath.substr(0, slash);
        cands.push_back(dir + "/../../stdlib");
        cands.push_back(dir + "/../Lib");
        cands.push_back(dir + "/../../build/Lib");
        cands.push_back(dir + "/Lib");
    }
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) {
        std::string c(cwd);
        cands.push_back(c + "/stdlib");
        cands.push_back(c + "/build/Lib");
    }
#else
    HMODULE hm = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&Py_Initialize, &hm) &&
        hm) {
        char mod[MAX_PATH];
        DWORD n = GetModuleFileNameA(hm, mod, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::string lp(mod, n);
            size_t sl = lp.find_last_of("/\\");
            std::string dir = sl == std::string::npos ? "." : lp.substr(0, sl);
            cands.push_back(dir + "\\..\\..\\stdlib");
            cands.push_back(dir + "\\..\\Lib");
            cands.push_back(dir + "\\..\\..\\build\\Lib");
            cands.push_back(dir + "\\Lib");
        }
    }
    char cwd[4096];
    if (_getcwd(cwd, sizeof(cwd))) {
        std::string c(cwd);
        cands.push_back(c + "\\stdlib");
        cands.push_back(c + "\\build\\Lib");
    }
#endif
    std::string all;
    const char *old = getenv("PYLUAPATH");
    if (old && *old)
        all = old;
    const char sep =
#ifdef _WIN32
        ';'
#else
        ':'
#endif
        ;
    for (const auto &d : cands) {
        if (d.empty())
            continue;
        bool absolute = d[0] == '/'
#ifdef _WIN32
                        || (d.size() > 2 && d[1] == ':')
#endif
            ;
        if (!absolute)
            continue;
#ifndef _WIN32
        if (access(d.c_str(), R_OK) != 0)
            continue;
#else
        if (_access(d.c_str(), 0) != 0)
            continue;
#endif
        if (all.find(d) != std::string::npos)
            continue;
        if (!all.empty())
            all.push_back(sep);
        all.append(d);
    }
    if (!all.empty()) {
#ifdef _WIN32
        _putenv_s("PYLUAPATH", all.c_str());
#else
        setenv("PYLUAPATH", all.c_str(), 1);
#endif
    }
}

static void setup_paths() {
    if (!g.vm)
        return;
#ifndef _WIN32
    Dl_info info;
    if (dladdr((void *)&Py_Initialize, &info) && info.dli_fname) {
        std::string libpath(info.dli_fname);
        size_t slash = libpath.rfind('/');
        std::string dir = slash == std::string::npos ? "." : libpath.substr(0, slash);
        add_existing_path(dir + "/Lib");
        add_existing_path(dir + "/../Lib");
        add_existing_path(dir + "/../stdlib");
    }
#else
    add_existing_path("Lib");
#endif
    add_existing_path("Lib");
    add_existing_path("build/Lib");
    add_existing_path("stdlib");
    const char *envp = getenv("PYLUAPATH");
    if (envp && *envp) {
        std::string all(envp);
        const char sep =
#ifdef _WIN32
            ';'
#else
            ':'
#endif
            ;
        size_t start = 0;
        while (start <= all.size()) {
            size_t end = all.find(sep, start);
            if (end == std::string::npos)
                end = all.size();
            if (end > start)
                add_existing_path(all.substr(start, end - start));
            if (end == all.size())
                break;
            start = end + 1;
        }
    }
}

static Module *sys_module(VM &vm) {
    Value mv;
    Str *sysn = pyl::pyl_str_c(vm, "sys");
    pyl::Root<Value> rn(vm, pyl::v_ptrv(sysn));
    if (!pyl::dict_get_str_internal(vm, pyl::root_arg<Dict>(vm, vm.modules), (Str *)pyl::v_ptr(rn.get()), &mv))
        return nullptr;
    if (!pyl::v_is_ptr(mv) || pyl::v_ptr(mv)->tt != pyl::T_MODULE)
        return nullptr;
    return (Module *)pyl::v_ptr(mv);
}

static void apply_argv() {
    if (!g.vm || g.argv_store.empty())
        return;
    VM &vm = *g.vm;
    try {
        Module *sysm = sys_module(vm);
        if (!sysm)
            return;
        pyl::Root<Dict> rg(vm, sysm->globals);
        std::vector<pyl::Root<Value> *> pins;
        auto *l = pyl::pyl_new_list(vm);
        pyl::Root<Value> rl(vm, pyl::v_ptrv(l));
        for (const auto &w : g.argv_store) {
            std::string u = wide_to_utf8(w.c_str());
            Str *s = pyl::pyl_str_new(vm, u.data(), (uint32_t)u.size(), false);
            pyl::list_push(vm, (List *)pyl::v_ptr(rl.get()), pyl::v_ptrv(s));
        }
        pyl::dict_set_str_internal(vm, rg.handle(), pyl::pyl_str_c(vm, "argv"), rl.get());
    } catch (...) {
        if (g.vm)
            g.vm->err_pending = 0;
    }
}

static int run_source_impl(VM &vm, const char *src, size_t len, int start, const char *chunk, PyObject *globals,
                           PyObject *locals, Value *out_val) {
    std::string code;
    bool is_eval = (start == Py_eval_input);
    const char *use_src = src;
    size_t use_len = len;
    if (is_eval) {
        code.reserve(len + 64);
        code.append("__capi_eval_result__ = (\n");
        code.append(src, len);
        code.append("\n)\n");
        use_src = code.data();
        use_len = code.size();
    }
    // Choose execution environment dict
    Value envv = VAL_NONE;
    if (globals && globals != py_none()) {
        if (globals->ob_type != &PyDict_Type) {
            set_pyerr_msg("TypeError: globals must be a dict");
            return -1;
        }
        bool ok = false;
        envv = pyobject_to_value(vm, globals, &ok);
        if (!ok)
            return -1;
        if (!pyl::v_is_ptr(envv) || pyl::v_ptr(envv)->tt != pyl::T_DICT) {
            set_pyerr_msg("TypeError: globals must be a dict");
            return -1;
        }
    } else if (locals && locals != py_none()) {
        if (locals->ob_type != &PyDict_Type) {
            set_pyerr_msg("TypeError: locals must be a dict");
            return -1;
        }
        bool ok = false;
        envv = pyobject_to_value(vm, locals, &ok);
        if (!ok)
            return -1;
        if (!pyl::v_is_ptr(envv) || pyl::v_ptr(envv)->tt != pyl::T_DICT) {
            set_pyerr_msg("TypeError: locals must be a dict");
            return -1;
        }
    } else {
        Dict *ed = g.engine->env();
        envv = pyl::v_ptrv(ed);
    }
    pyl::Root<Value> penv(vm, envv);
    Dict *envd = (Dict *)pyl::v_ptr(penv.get());
    pyl::Root<Dict> rd(vm, envd);
    Proto *p = pyl::pyl_compile(vm, use_src, (uint32_t)use_len, chunk ? chunk : "<string>", "__main__", false, false);
    if (!p) {
        set_pyerr_msg("SyntaxError: invalid syntax");
        return -1;
    }
    pyl::Root<Value> rproto(vm, pyl::v_ptrv(p));
    Proto *pp = (Proto *)pyl::v_ptr(rproto.get());
    Value fnv = pyl::pyl_make_module_fn(vm, pp, rd.handle());
    pyl::Root<Value> rfn(vm, fnv);
    Value call_out = VAL_NONE;
    Value dummy = VAL_NONE;
    int rc = pyl::pyl_pcall(vm, rfn.get(), &dummy, 0, &call_out);
    if (rc != 0) {
        pyl::Root<Value> pe(vm, call_out);
        set_pyerr_from_exc(vm, pe.get());
        return -1;
    }
    refresh_live_containers();
    if (is_eval && out_val) {
        Str *key = pyl::pyl_str_c(vm, "__capi_eval_result__");
        pyl::Root<Value> rk(vm, pyl::v_ptrv(key));
        Value res = VAL_NONE;
        bool hit = pyl::dict_get_str_internal(vm, rd.handle(), (Str *)pyl::v_ptr(rk.get()), &res);
        pyl::dict_del_str_internal(vm, rd.handle(), (Str *)pyl::v_ptr(rk.get()));
        *out_val = hit ? res : VAL_NONE;
    } else if (out_val) {
        *out_val = VAL_NONE;
    }
    return 0;
}

static PyObject *run_string_common(const char *str, int start, PyObject *globals, PyObject *locals) {
    if (!g.vm || !str) {
        set_pyerr_msg("TypeError: NULL source");
        return nullptr;
    }
    VM &vm = *g.vm;
    auto guard = [&]() -> PyObject * {
        Value out = VAL_NONE;
        int rc = run_source_impl(vm, str, strlen(str), start, "<string>", globals, locals, &out);
        if (rc != 0)
            return nullptr;
        pyl::Root<Value> po(vm, out);
        return value_to_pyobject(vm, po.get());
    };
    return capi_guard_ret(vm, guard, (PyObject *)nullptr);
}

static bool read_stream(FILE *fp, std::string &out) {
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        out.append(buf, n);
    return !ferror(fp);
}

} // namespace capi

extern "C" {

static thread_local int tls_gil_depth = 0;

// ---------------- lifecycle ----------------
void Py_InitializeEx(int initsigs) {
    (void)initsigs;
    capi::capi_static_init();
    if (capi::g.initialized)
        return;
    capi::preinit_paths_env();
    try {
        capi::g.engine = std::make_unique<pylua::Engine>();
    } catch (const std::exception &e) {
        fprintf(stderr, "[pylua-capi] Py_Initialize failed: %s\n", e.what());
        return;
    } catch (...) {
        fprintf(stderr, "[pylua-capi] Py_Initialize failed: unknown error\n");
        return;
    }
    capi::g.vm = &capi::g.engine->raw();
    capi::g.initialized = true;
    if (tls_gil_depth == 0) {
        capi::g.lock.lock();
        tls_gil_depth = 1;
    }
    capi::setup_paths();
    if (!capi::g.argv_store.empty())
        capi::apply_argv();
    capi::capi_guard_ret(*capi::g.vm, [&]() -> int {
        capi::ensure_inittab_loaded();
        return 0;
    }, -1);
}
void Py_Initialize(void) { Py_InitializeEx(1); }
int Py_IsInitialized(void) { return capi::g.initialized ? 1 : 0; }

int Py_FinalizeEx(void) {
    if (!capi::g.initialized)
        return 0;
    // atexit callbacks (reverse registration order like CPython)
    auto funcs = capi::g.atexit_funcs;
    capi::g.atexit_funcs.clear();
    for (auto it = funcs.rbegin(); it != funcs.rend(); ++it) {
        try {
            (*it)();
        } catch (...) {
        }
    }
    capi::clear_pyerr();
    capi::clear_module_cache();
    if (capi::g.sys_modules_dict) {
        Py_DecRef(capi::g.sys_modules_dict);
        capi::g.sys_modules_dict = nullptr;
    }
    if (capi::g.builtins_dict) {
        Py_DecRef(capi::g.builtins_dict);
        capi::g.builtins_dict = nullptr;
    }
    for (auto &kv : capi::g.sys_obj_cache) {
        if (kv.second)
            Py_DecRef(kv.second);
    }
    capi::g.sys_obj_cache.clear();
    capi::g.initialized = false;
    capi::g.vm = nullptr;
    capi::g.engine.reset();
    capi::clear_capi_types();
    {
        std::lock_guard<std::recursive_mutex> lk(capi::g_meta_mu);
        capi::g_meta.clear();
    }
    capi::g.live_containers.clear();
    capi::g.inittab.clear();
    capi::g.argv_store.clear();
    capi::g.path_override.clear();
    capi::g.threads_initialized = false;
    while (tls_gil_depth > 0) {
        tls_gil_depth--;
        capi::g.lock.unlock();
    }
    return 0;
}
void Py_Finalize(void) { Py_FinalizeEx(); }

const char *Py_GetVersion(void) { return "3.15.3 (main, Dec 15 2026) [PyOnLua binary-compat]"; }
const char *Py_GetPlatform(void) {
#ifdef _WIN32
    return "win32";
#else
    return "linux";
#endif
}
const char *Py_GetCopyright(void) { return "Copyright (c) Python Software Foundation. PyOnLua binary-compat."; }
const char *Py_GetCompiler(void) {
#ifdef __clang__
    return "[Clang]";
#else
    return "[GCC]";
#endif
}
const char *Py_GetBuildInfo(void) { return "PyOnLua binary-compat"; }
wchar_t *Py_GetProgramName(void) {
    if (capi::g.progname.empty())
        capi::g.progname = L"python3.15";
    return const_cast<wchar_t *>(capi::g.progname.c_str());
}
void Py_SetProgramName(const wchar_t *name) {
    if (name)
        capi::g.progname = name;
}
wchar_t *Py_GetPythonHome(void) {
    return capi::g.pythonhome.empty() ? nullptr : const_cast<wchar_t *>(capi::g.pythonhome.c_str());
}
void Py_SetPythonHome(const wchar_t *home) {
    if (home)
        capi::g.pythonhome = home;
}
void Py_SetPath(const wchar_t *path) {
    if (path)
        capi::g.path_override = capi::wide_to_utf8(path);
}
wchar_t *Py_GetPath(void) { return const_cast<wchar_t *>(capi::g_getpath_storage.c_str()); }
int Py_AtExit(void (*func)(void)) {
    if (!func)
        return -1;
    if (capi::g.atexit_funcs.size() >= 32)
        return -1;
    capi::g.atexit_funcs.push_back(func);
    return 0;
}
void Py_FatalError(const char *message) {
    fprintf(stderr, "Fatal Python error: %s\n", message ? message : "(null)");
    fflush(stderr);
    abort();
}

// ---------------- run / exec ----------------
int PyRun_SimpleStringFlags(const char *s, PyCompilerFlags *flags) {
    (void)flags;
    if (!capi::g.vm || !s)
        return -1;
    VM &vm = *capi::g.vm;
    int rc = capi::capi_guard_ret(vm, [&]() -> int {
        Value out = VAL_NONE;
        return capi::run_source_impl(vm, s, strlen(s), Py_file_input, "<string>", nullptr, nullptr, &out);
    }, -1);
    if (rc != 0) {
        if (PyErr_Occurred())
            PyErr_Print();
        return -1;
    }
    return 0;
}
int PyRun_SimpleString(const char *s) { return PyRun_SimpleStringFlags(s, nullptr); }

PyObject *PyRun_StringFlags(const char *str, int start, PyObject *globals, PyObject *locals, PyCompilerFlags *flags) {
    (void)flags;
    return capi::run_string_common(str, start, globals, locals);
}
PyObject *PyRun_String(const char *str, int start, PyObject *globals, PyObject *locals) {
    return PyRun_StringFlags(str, start, globals, locals, nullptr);
}

static PyObject *run_file_common(FILE *fp, const char *filename, int start, PyObject *globals, PyObject *locals,
                                 int closeit, bool simple_mode) {
    if (!fp) {
        capi::set_pyerr_msg("OSError: NULL file");
        (void)simple_mode;
        return nullptr;
    }
    std::string src;
    bool ok = capi::read_stream(fp, src);
    if (closeit)
        fclose(fp);
    if (!ok) {
        capi::set_pyerr_msg("OSError: failed to read file");
        return nullptr;
    }
    const char *chunk = filename ? filename : "<string>";
    if (simple_mode) {
        if (!capi::g.vm)
            return nullptr;
        VM &vm = *capi::g.vm;
        int rc = capi::capi_guard_ret(vm, [&]() -> int {
            Value out = VAL_NONE;
            return capi::run_source_impl(vm, src.data(), src.size(), start, chunk, nullptr, nullptr, &out);
        }, -1);
        if (rc != 0) {
            if (PyErr_Occurred())
                PyErr_Print();
            return nullptr;
        }
        return Py_NewRef(capi::py_none());
    }
    if (!capi::g.vm) {
        capi::set_pyerr_msg("Error: interpreter not initialized");
        return nullptr;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        Value out = VAL_NONE;
        int rc = capi::run_source_impl(vm, src.data(), src.size(), start, chunk, globals, locals, &out);
        if (rc != 0)
            return nullptr;
        pyl::Root<Value> po(vm, out);
        return capi::value_to_pyobject(vm, po.get());
    }, (PyObject *)nullptr);
}

int PyRun_SimpleFileEx(FILE *fp, const char *filename, int closeit) {
    PyObject *r = run_file_common(fp, filename, Py_file_input, nullptr, nullptr, closeit, true);
    if (!r)
        return -1;
    Py_DecRef(r);
    return 0;
}
int PyRun_SimpleFile(FILE *fp, const char *filename) { return PyRun_SimpleFileEx(fp, filename, 0); }
PyObject *PyRun_FileEx(FILE *fp, const char *filename, int start, PyObject *globals, PyObject *locals, int closeit) {
    return run_file_common(fp, filename, start, globals, locals, closeit, false);
}
PyObject *PyRun_File(FILE *fp, const char *filename, int start, PyObject *globals, PyObject *locals) {
    return PyRun_FileEx(fp, filename, start, globals, locals, 0);
}

// ---------------- sys ----------------
void PySys_SetArgvEx(int argc, wchar_t **argv, int updatepath) {
    (void)updatepath;
    capi::g.argv_store.clear();
    for (int i = 0; i < argc; ++i)
        capi::g.argv_store.push_back(argv && argv[i] ? argv[i] : L"");
    if (capi::g.initialized)
        capi::apply_argv();
}
void PySys_SetArgv(int argc, wchar_t **argv) { PySys_SetArgvEx(argc, argv, 1); }
PyObject *PySys_GetObject(const char *name) {
    if (!capi::g.vm || !name)
        return nullptr;
    auto it = capi::g.sys_obj_cache.find(name);
    if (it != capi::g.sys_obj_cache.end())
        return it->second;
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        Module *sm = capi::sys_module(vm);
        if (!sm)
            return nullptr;
        pyl::Root<Dict> rg(vm, sm->globals);
        Value out;
        if (!pyl::dict_get_str_view(vm, rg.handle(), name, (uint32_t)strlen(name), &out))
            return nullptr;
        pyl::Root<Value> rv(vm, out);
        PyObject *o = capi::value_to_pyobject(vm, rv.get());
        if (o)
            capi::g.sys_obj_cache[name] = o;
        return o;
    }, (PyObject *)nullptr);
}
int PySys_SetObject(const char *name, PyObject *v) {
    if (!capi::g.vm || !name)
        return -1;
    auto cit = capi::g.sys_obj_cache.find(name);
    if (cit != capi::g.sys_obj_cache.end()) {
        if (cit->second)
            Py_DecRef(cit->second);
        capi::g.sys_obj_cache.erase(cit);
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> int {
        Module *sm = capi::sys_module(vm);
        if (!sm)
            return -1;
        bool ok = false;
        Value vv = VAL_NONE;
        if (v) {
            vv = capi::pyobject_to_value(vm, v, &ok);
            if (!ok)
                return -1;
        }
        pyl::Root<Value> rv(vm, vv);
        Str *key = pyl::pyl_str_new(vm, name, (uint32_t)strlen(name), false);
        pyl::Root<Value> rk(vm, pyl::v_ptrv(key));
        pyl::Root<Dict> rg(vm, sm->globals);
        pyl::dict_set_str_internal(vm, rg.handle(), (Str *)pyl::v_ptr(rk.get()), rv.get());
        return 0;
    }, -1);
}
void PySys_WriteStdout(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vfprintf(stdout, format, ap);
    va_end(ap);
}
void PySys_WriteStderr(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vfprintf(stderr, format, ap);
    va_end(ap);
}

// ---------------- compile / eval code ----------------
PyObject *Py_CompileStringExFlags(const char *str, const char *filename, int start, void *flags, int optimize) {
    (void)flags;
    (void)optimize;
    if (!capi::g.vm || !str) {
        capi::set_pyerr_msg("TypeError: NULL source");
        return nullptr;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        std::string wrapped;
        const char *use_src = str;
        size_t use_len = strlen(str);
        if (start == Py_eval_input) {
            wrapped.reserve(use_len + 32);
            wrapped.append("__capi_eval_result__ = (\n");
            wrapped.append(str, use_len);
            wrapped.append("\n)\n");
            use_src = wrapped.data();
            use_len = wrapped.size();
        }
        Proto *p = pyl::pyl_compile(vm, use_src, (uint32_t)use_len, filename ? filename : "<string>", "__main__", false, false);
        if (!p) {
            capi::set_pyerr_msg("SyntaxError: invalid syntax");
            return nullptr;
        }
        pyl::Root<Value> rp(vm, pyl::v_ptrv(p));
        return capi::value_to_pyobject(vm, rp.get());
    }, (PyObject *)nullptr);
}

PyObject *Py_CompileString(const char *str, const char *filename, int start) {
    return Py_CompileStringExFlags(str, filename, start, nullptr, -1);
}

PyObject *Py_CompileStringObject(const char *str, PyObject *filename, int start, void *flags, int optimize) {
    const char *fn = filename ? PyUnicode_AsUTF8(filename) : "<string>";
    if (filename && !fn)
        return nullptr;
    return Py_CompileStringExFlags(str, fn, start, flags, optimize);
}

PyObject *PyEval_EvalCode(PyObject *co, PyObject *globals, PyObject *locals) {
    if (!capi::g.vm || !co) {
        capi::set_pyerr_msg("TypeError: NULL code object");
        return nullptr;
    }
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        bool ok = false;
        Value cv = capi::pyobject_to_value(vm, co, &ok);
        if (!ok || !pyl::v_is_ptr(cv) || pyl::v_ptr(cv)->tt != pyl::T_PROTO) {
            if (!PyErr_Occurred())
                capi::set_pyerr_msg("TypeError: expected code object");
            return nullptr;
        }
        pyl::Root<Value> rproto(vm, cv);
        Value envv = VAL_NONE;
        if (globals && globals != capi::py_none()) {
            bool gok = false;
            envv = capi::pyobject_to_value(vm, globals, &gok);
            if (!gok || !pyl::v_is_ptr(envv) || pyl::v_ptr(envv)->tt != pyl::T_DICT) {
                if (!PyErr_Occurred())
                    capi::set_pyerr_msg("TypeError: globals must be a dict");
                return nullptr;
            }
        } else if (locals && locals != capi::py_none()) {
            bool lok = false;
            envv = capi::pyobject_to_value(vm, locals, &lok);
            if (!lok || !pyl::v_is_ptr(envv) || pyl::v_ptr(envv)->tt != pyl::T_DICT) {
                if (!PyErr_Occurred())
                    capi::set_pyerr_msg("TypeError: locals must be a dict");
                return nullptr;
            }
        } else {
            envv = pyl::v_ptrv(capi::g.engine->env());
        }
        pyl::Root<Value> penv(vm, envv);
        pyl::Root<Dict> rd(vm, (Dict *)pyl::v_ptr(penv.get()));
        Proto *pp = (Proto *)pyl::v_ptr(rproto.get());
        Value fnv = pyl::pyl_make_module_fn(vm, pp, rd.handle());
        pyl::Root<Value> rfn(vm, fnv);
        Value call_out = VAL_NONE;
        Value dummy = VAL_NONE;
        int rc = pyl::pyl_pcall(vm, rfn.get(), &dummy, 0, &call_out);
        if (rc != 0) {
            pyl::Root<Value> pe(vm, call_out);
            capi::set_pyerr_from_exc(vm, pe.get());
            return nullptr;
        }
        capi::refresh_live_containers();
        Str *key = pyl::pyl_str_c(vm, "__capi_eval_result__");
        pyl::Root<Value> rk(vm, pyl::v_ptrv(key));
        Value res = VAL_NONE;
        bool hit = pyl::dict_get_str_internal(vm, rd.handle(), (Str *)pyl::v_ptr(rk.get()), &res);
        if (hit) {
            pyl::dict_del_str_internal(vm, rd.handle(), (Str *)pyl::v_ptr(rk.get()));
            pyl::Root<Value> rres(vm, res);
            return capi::value_to_pyobject(vm, rres.get());
        }
        return Py_NewRef(capi::py_none());
    }, (PyObject *)nullptr);
}

PyObject *PyEval_EvalCodeEx(PyObject *co, PyObject *globals, PyObject *locals,
                            PyObject *const *args, int argcount,
                            PyObject *const *kws, int kwcount,
                            PyObject *const *defs, int defcount,
                            PyObject *kwdefs, PyObject *closure) {
    (void)args; (void)argcount; (void)kws; (void)kwcount;
    (void)defs; (void)defcount; (void)kwdefs; (void)closure;
    return PyEval_EvalCode(co, globals, locals);
}

// ---------------- eval / GIL / threads ----------------

PyObject *PyEval_GetBuiltins(void) {
    if (!capi::g.vm)
        return nullptr;
    if (capi::g.builtins_dict)
        return capi::g.builtins_dict;
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        PyObject *d = capi::value_to_pyobject(vm, pyl::v_ptrv(vm.builtins));
        if (d)
            capi::g.builtins_dict = d;
        return d;
    }, (PyObject *)nullptr);
}
PyObject *PyEval_GetGlobals(void) {
    if (!capi::g.vm)
        return nullptr;
    VM &vm = *capi::g.vm;
    return capi::capi_guard_ret(vm, [&]() -> PyObject * {
        Dict *d = capi::g.engine->env();
        return capi::value_to_pyobject(vm, pyl::v_ptrv(d));
    }, (PyObject *)nullptr);
}
PyObject *PyEval_GetLocals(void) { return PyEval_GetGlobals(); }
void PyEval_InitThreads(void) { capi::g.threads_initialized = true; }
int PyEval_ThreadsInitialized(void) { return 1; }
PyThreadState *PyEval_SaveThread(void) {
    if (!capi::g.initialized)
        return nullptr;
    if (tls_gil_depth > 0) {
        tls_gil_depth--;
        capi::g.lock.unlock();
    }
    return capi::g.dummy_tstate;
}
void PyEval_RestoreThread(PyThreadState *tstate) {
    (void)tstate;
    if (!capi::g.initialized)
        return;
    capi::g.lock.lock();
    tls_gil_depth++;
}
void PyEval_AcquireLock(void) {
    capi::g.lock.lock();
    tls_gil_depth++;
}
void PyEval_ReleaseLock(void) {
    if (tls_gil_depth > 0) {
        tls_gil_depth--;
        capi::g.lock.unlock();
    }
}
PyGILState_STATE PyGILState_Ensure(void) {
    capi::g.threads_initialized = true;
    if (tls_gil_depth > 0) {
        tls_gil_depth++;
        return PyGILState_LOCKED;
    }
    capi::g.lock.lock();
    tls_gil_depth = 1;
    return PyGILState_UNLOCKED;
}
void PyGILState_Release(PyGILState_STATE state) {
    (void)state;
    if (tls_gil_depth > 0) {
        tls_gil_depth--;
        if (tls_gil_depth == 0)
            capi::g.lock.unlock();
    }
}
int PyGILState_Check(void) { return (capi::g.initialized && tls_gil_depth > 0) ? 1 : 0; }
PyThreadState *PyGILState_GetThisThreadState(void) { return capi::g.initialized ? capi::g.dummy_tstate : nullptr; }
PyThreadState *PyThreadState_Get(void) { return capi::g.initialized ? capi::g.dummy_tstate : nullptr; }
PyThreadState *PyThreadState_GetUnchecked(void) {
    return capi::g.initialized ? capi::g.dummy_tstate : nullptr;
}

} // extern "C"
