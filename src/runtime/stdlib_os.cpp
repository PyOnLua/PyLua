// stdlib_os.cpp — _os、os.path 与 subprocess 原生底座

#include "stdlib_os_internal.h"

namespace pyl {

// ---------------- os（最小集） ----
static Value os_getenv(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "getenv() takes 1 or 2 arguments (%d given)", nargs);
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "getenv expects str");
    Str *name = (Str *)v_ptr(ARG(0));
    if (memchr(name->data, '\0', name->len))
        pyl_error(vm, EXC_VALUE, "getenv(): embedded null character in name");
    Value dflt = nargs >= 2 ? ARG(1) : VAL_NONE;
#ifdef _WIN32
    wchar_t *wn = pyl_u8_to_wide(name->data, name->len);
    if (!wn)
        return dflt;
    const wchar_t *wv = _wgetenv(wn);
    free(wn);
    wn = nullptr; // R12：规范 §8 释放后置空
    if (!wv)
        return dflt;
    char *v = pyl_wide_to_u8(wv, (uint32_t)wcslen(wv));
    if (!v)
        return dflt;
    RawBufOwner vo;
    vo.p = v;
    Value r = v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
    free(v);
    v = nullptr;
    vo.p = nullptr;
    return r;
#else
    // POSIX：preferred 编码（UTF-8 locale 直通；否则尽力转码——编码驱动边界层）
    const char *v = getenv(name->data);
    if (!v)
        return dflt;
    if (pyl_boundary_is_utf8())
        return v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
    char *u = pyl_boundary_to_u8(v, strlen(v));
    RawBufOwner uo;
    uo.p = u;
    Value r = v_ptrv(pyl_str_new(vm, u ? u : v, (uint32_t)strlen(u ? u : v), false));
    free(u);
    u = nullptr;
    uo.p = nullptr;
    return r;
#endif
}
static Value os_putenv(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA2();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) || !(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "putenv expects (str, str)");
    Str *k = (Str *)v_ptr(ARG(0));
    Str *v = (Str *)v_ptr(ARG(1));
    if (k->len == 0 || memchr(k->data, '=', k->len) || memchr(k->data, '\0', k->len) || memchr(v->data, '\0', v->len))
        pyl_error(vm, EXC_VALUE, "putenv: illegal value");
#ifdef _WIN32
    wchar_t *wk = pyl_u8_to_wide(k->data, k->len);
    wchar_t *wv = pyl_u8_to_wide(v->data, v->len);
    int ok = 0;
    if (wk && wv) {
        // _wputenv 同时更新 PEB 与 CRT（os.getenv 走 _wgetenv）；SetEnvironmentVariableW 只改 PEB。
        std::wstring kv(wk);
        kv.push_back(L'=');
        kv.append(wv);
        ok = _wputenv(kv.c_str()) == 0;
    }
    free(wk);
    free(wv);
    wk = nullptr;
    wv = nullptr;
#else
    std::string ks(k->data, k->len), vs(v->data, v->len);
    int ok = setenv(ks.c_str(), vs.c_str(), 1) == 0;
#endif
    if (!ok)
        pyl_error(vm, EXC_VALUE, "putenv failed");
    return VAL_NONE;
}

static Value os_unsetenv(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "unsetenv expects str");
    Str *k = (Str *)v_ptr(ARG(0));
    if (k->len == 0 || memchr(k->data, '=', k->len) || memchr(k->data, '\0', k->len)) // 内嵌 NUL 会被 C 串接口静默截断
        pyl_error(vm, EXC_VALUE, "unsetenv: illegal name");
#ifdef _WIN32
    wchar_t *wk = pyl_u8_to_wide(k->data, k->len);
    int ok = 0;
    if (wk) {
        // CRT 语义：name= 删除变量；_wputenv 同步 PEB 与 CRT。
        std::wstring kv(wk);
        kv.push_back(L'=');
        ok = _wputenv(kv.c_str()) == 0;
    }
    free(wk);
    wk = nullptr;
#else
    std::string ks(k->data, k->len);
    int ok = unsetenv(ks.c_str()) == 0;
#endif
    if (!ok)
        pyl_error(vm, EXC_VALUE, "unsetenv failed");
    return VAL_NONE;
}
static Value os_sep(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)vm;
    (void)args_base;
    (void)nargs;
#ifdef _WIN32
    return v_ptrv(pyl_str_new(vm, "\\", 1, true));
#else
    return v_ptrv(pyl_str_new(vm, "/", 1, true));
#endif
}
Value os_system(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value sub_spawn(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value os_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value os_chdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value os_raw_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value stat_result_getitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value stat_result_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value os_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value os_utime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value osp_join(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value osp_basename(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value osp_dirname(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value osp_splitext(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value osp_abspath(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value osp_getsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

// ---------------- os 扩容 + os.path（std::filesystem，error_code 重载防异常） ----
Str *arg_str(VM &vm, uint32_t args_base, int i, const char *who) {
    if (!(v_is_ptr(ARG(i)) && v_ptr(ARG(i))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s() argument must be str, not %s", who, pyl_type_name(vm, ARG(i)));
    Str *s = (Str *)v_ptr(ARG(i));
    // 路径参数统一拒绝内嵌 NUL（CRT/POSIX 只看 C 串会静默截断；审计-11 H15）
    if (memchr(s->data, '\0', s->len))
        pyl_error(vm, EXC_VALUE, "%s(): embedded null character in path", who);
    return s;
}
// ---- v0.13 台账④：路径边界层（编码驱动，内部恒 UTF-8 → OS 原生表示） ----
// Windows：u8→wide（W API 消费，尽力 U+FFFD——非法输入报"查无此文件"而非挂死）POSIX
#ifdef _WIN32
static std::wstring u8s_to_wide(const std::string &s) {
    if (wchar_t *t = pyl_u8_to_wide(s.data(), (uint32_t)s.size())) {
        std::wstring w(t, wcslen(t));
        free(t);
        return w;
    }
    return std::wstring(s.begin(), s.end());
}
std::wstring path_wide(Str *p) { return u8s_to_wide(std::string(p->data, p->len)); }
// wide 结果（listdir 名/getcwd/walk 根）→ UTF-8；失败按 US-ASCII 直落
std::string wide_result_u8(const std::wstring &w) {
    if (char *u = pyl_wide_to_u8(w.c_str(), (uint32_t)w.size())) {
        std::string s(u, strlen(u));
        free(u);
        return s;
    }
    return std::string(w.begin(), w.end());
}
#else
static std::string u8s_to_narrow(const std::string &s) {
    if (pyl_boundary_is_utf8())
        return s;
    if (char *t = pyl_boundary_from_u8(s.data(), s.size())) {
        std::string r(t, strlen(t));
        free(t);
        return r;
    }
    return s;
}
std::string path_narrow(Str *p) { return u8s_to_narrow(std::string(p->data, p->len)); }
std::string narrow_result_u8(const std::string &s) {
    if (pyl_boundary_is_utf8())
        return s;
    if (char *u = pyl_boundary_to_u8(s.data(), s.size())) {
        std::string r(u, strlen(u));
        free(u);
        return r;
    }
    return s;
}
#endif
static Value os_getcwd(VM &vm, uint32_t, int, Handle<Dict>) {
    std::error_code ec;
#ifdef _WIN32
    std::string s = wide_result_u8(fs::current_path(ec).wstring());
#else
    std::string s = narrow_result_u8(fs::current_path(ec).string());
#endif
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec));
    return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}
static Value os_listdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Str *dirarg = nargs >= 1 ? arg_str(vm, args_base, 0, "listdir") : nullptr;
    std::error_code ec;
#ifdef _WIN32
    fs::path fp = dirarg ? fs::path(path_wide(dirarg)) : fs::path(L".");
#else
    fs::path fp = dirarg ? fs::path(path_narrow(dirarg)) : fs::path(".");
#endif
    if (!fs::is_directory(fp, ec))
        pyl_os_error(vm, ec ? stdlib_ec_errno(ec) : ENOTDIR, dirarg);
    Root<List> l(vm, pyl_new_list(vm));
    std::vector<std::string> names; // 目录句柄存活期间不产生 GC 对象 → 先收集再入表
    for (fs::directory_iterator it(fp, ec), end; !ec && it != end;
         it.increment(ec)) { // nogc: 只做路径转码并建串，建出的串随即入列表
#ifdef _WIN32
        names.push_back(wide_result_u8(it->path().filename().wstring()));
#else
        names.push_back(narrow_result_u8(it->path().filename().string()));
#endif
    }
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), dirarg);
    std::sort(names.begin(), names.end()); // 平台序不稳定 → 排序保证可测
    for (auto &n : names)
        list_push(vm, l, v_ptrv(pyl_str_new(vm, n.data(), (uint32_t)n.size(), false)));
    return v_ptrv(l);
}
static Value os_mkdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    Str *pdir = arg_str(vm, args_base, 0, "mkdir");
    std::error_code ec;
#ifdef _WIN32
    if (!fs::create_directory(fs::path(path_wide(pdir)), ec) || ec)
#else
    if (!fs::create_directory(fs::path(path_narrow(pdir)), ec) || ec)
#endif
        pyl_os_error(vm, ec ? stdlib_ec_errno(ec) : EEXIST,
                     pdir); // 返回 false 且 ec 空 = 已存在 → EEXIST（CPython 同）
    return VAL_NONE;
}
static Value os_rmdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    Str *pdir = arg_str(vm, args_base, 0, "rmdir");
    std::error_code ec;
#ifdef _WIN32
    fs::path p(path_wide(pdir));
#else
    fs::path p(path_narrow(pdir));
#endif
    // fs::remove 对“空目录或普通文件”都成功：rmdir 必须先确认目标是目录
    // （CPython：文件 → NotADirectoryError，符号链接 → ENOTDIR，不跟随）。
    const fs::file_status st = fs::symlink_status(p, ec);
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), pdir);
    if (st.type() == fs::file_type::not_found)
        pyl_os_error(vm, ENOENT, pdir);
    if (!fs::is_directory(st))
        pyl_os_error(vm, ENOTDIR, pdir);
    if (!fs::remove(p, ec) || ec)
        pyl_os_error(vm, ec ? stdlib_ec_errno(ec) : ENOENT,
                     pdir); // false 且 ec 空 = 不存在 → ENOENT（CPython FileNotFoundError 同）
    return VAL_NONE;
}
static Value os_rename_impl(VM &vm, uint32_t args_base, int nargs, const char *who) {
    NA2();
    Str *sa = arg_str(vm, args_base, 0, who);
    Str *sb = arg_str(vm, args_base, 1, who);
    std::error_code ec;
#ifdef _WIN32
    fs::path a(path_wide(sa)), b(path_wide(sb));
    fs::rename(a, b, ec);
    if (ec) {
        int err = stdlib_ec_errno(ec);
        if (err == EACCES || err == EBUSY || err == EIO || err == EPERM) {
            // Windows：源句柄未关闭时 MoveFileW 返回 ERROR_SHARING_VIOLATION（MinGW 映为 EIO/EACCES），仅失败时触发一次
            // gc_full 重试
            gc_full(vm);
            ec.clear();
            fs::rename(a, b, ec);
        }
    }
#else
    fs::path a(path_narrow(sa)), b(path_narrow(sb));
    fs::rename(a, b, ec);
#endif
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), arg_str(vm, args_base, 0, who));
    return VAL_NONE;
}
static Value os_rename(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return os_rename_impl(vm, args_base, nargs, "rename");
}
// os.replace：原子覆盖目标（与 os.rename 同底座；std::filesystem::rename 在 Windows 走
// MOVEFILE_REPLACE_EXISTING、POSIX 走 rename(2)）。审计-15 F-03：pathlib.Path.replace 用。
static Value os_replace(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return os_rename_impl(vm, args_base, nargs, "replace");
}
// ---------------- os：Phase A 文件系统/熵源面 ----------------
static Value os_makedirs(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NA1();
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Str *pdir = arg_str(vm, args_base, 0, "makedirs");
    int64_t mode = 0777;
    bool exist_ok = false;
    if (nargs >= 2 && !v_is_none(ARG(1))) {
        if (!v_as_int64(vm, ARG(1), &mode))
            pyl_error(vm, EXC_TYPE, "makedirs: mode must be int, not %s", pyl_type_name(vm, ARG(1)));
    }
    if (nargs >= 3)
        exist_ok = v_truthy_raw(ARG(2));
    if (KW()) {
        Value kv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "mode"), &kv) && !v_is_none(kv)) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "makedirs() got multiple values for argument 'mode'");
            if (!v_as_int64(vm, kv, &mode))
                pyl_error(vm, EXC_TYPE, "makedirs: mode must be int, not %s", pyl_type_name(vm, kv));
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "exist_ok"), &kv)) {
            if (nargs >= 3)
                pyl_error(vm, EXC_TYPE, "makedirs() got multiple values for argument 'exist_ok'");
            exist_ok = v_truthy_raw(kv);
        }
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "mode")) || str_eq(kn, pyl_str_c(vm, "exist_ok"))))
                pyl_error(vm, EXC_TYPE, "makedirs() got an unexpected keyword argument '%s'", kn->data);
        }
        pdir = arg_str(vm, args_base, 0, "makedirs"); // KW() 若为 generic 字典可触发搬迁 GC，重取最新 Str*
    }
#ifdef _WIN32
    fs::path fp(path_wide(pdir));
#else
    fs::path fp(path_narrow(pdir));
#endif
    std::error_code ec;
    bool created = fs::create_directories(fp, ec);
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), pdir);
    if (!created) { // 已存在（目录）——exist_ok=False 时 CPython 报 FileExistsError
        if (!exist_ok)
            pyl_os_error(vm, EEXIST, pdir);
        return VAL_NONE;
    }
#ifndef _WIN32
    if (mode != 0777)
        (void)::chmod(fp.c_str(), (mode_t)mode); // 建目录期权限（Win 由 ACL 决定，忽略 mode——CPython 同）
#else
    (void)mode;
#endif
    return VAL_NONE;
}
static Value os_realpath(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    Str *p = arg_str(vm, args_base, 0, "realpath");
#ifdef _WIN32
    fs::path fp(path_wide(p));
#else
    fs::path fp(path_narrow(p));
#endif
    std::error_code ec;
    fs::path rp = fs::weakly_canonical(fp, ec);
    if (ec) { // 不存在路径：退到 absolute（CPython strict=False 同口径：不解析尾段符号链接）
        ec.clear();
        rp = fs::absolute(fp, ec);
    }
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), p);
#ifdef _WIN32
    std::string s = wide_result_u8(rp.wstring());
#else
    std::string s = narrow_result_u8(rp.string());
#endif
    return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}
static Value os_chmod(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA2();
    Str *p = arg_str(vm, args_base, 0, "chmod");
    int64_t mode;
    if (!v_as_int64(vm, ARG(1), &mode))
        pyl_error(vm, EXC_TYPE, "chmod: mode must be int, not %s", pyl_type_name(vm, ARG(1)));
#ifdef _WIN32
    if (_wchmod(path_wide(p).c_str(), (int)mode) != 0)
#else
    if (::chmod(path_narrow(p).c_str(), (mode_t)mode) != 0)
#endif
        pyl_os_error(vm, errno, p);
    return VAL_NONE;
}
static Value os_access(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA2();
    Str *p = arg_str(vm, args_base, 0, "access");
    int64_t mode;
    if (!v_as_int64(vm, ARG(1), &mode))
        pyl_error(vm, EXC_TYPE, "access: mode must be int, not %s", pyl_type_name(vm, ARG(1)));
#ifdef _WIN32
    // _waccess 只接受 {0,2,4,6}：X_OK(1) 会触发 UCRT invalid-parameter 终止进程。
    // CPython posixmodule.c 同型：Windows 用文件属性判定（存在 && (未请求写 || 非只读 || 目录)）。
    DWORD attr = GetFileAttributesW(path_wide(p).c_str());
    return (attr != INVALID_FILE_ATTRIBUTES &&
            (!(mode & 2) || !(attr & FILE_ATTRIBUTE_READONLY) || (attr & FILE_ATTRIBUTE_DIRECTORY)))
               ? VAL_TRUE
               : VAL_FALSE;
#else
    return ::access(path_narrow(p).c_str(), (int)mode) == 0 ? VAL_TRUE : VAL_FALSE;
#endif
}
static Value os_strerror(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    int64_t e;
    if (!v_as_int64(vm, ARG(0), &e))
        pyl_error(vm, EXC_TYPE, "strerror: errno must be int, not %s", pyl_type_name(vm, ARG(0)));
    // 线程安全：POSIX strerror() 返回共享静态缓冲（L15）；generic_category::message 内部用 strerror_r
    std::string msg = std::error_code((int)e, std::generic_category()).message();
    if (msg.empty())
        msg = "Unknown error";
    return v_ptrv(pyl_str_new(vm, msg.data(), (uint32_t)msg.size(), false));
}
static Value os_cpu_count(VM &vm, uint32_t, int, Handle<Dict>) {
    unsigned n = std::thread::hardware_concurrency();
    return n ? pyl_int(vm, (int64_t)n) : VAL_NONE;
}
// 熵源：Win=RtlGenRandom（advapi32 动态载入，免链接项）；POSIX=/dev/urandom。
static bool os_random_fill(uint8_t *p, uint32_t n) {
#ifdef _WIN32
    typedef BOOLEAN(WINAPI * RtlGenRandomFn)(PVOID, ULONG);
    static RtlGenRandomFn fn = []() -> RtlGenRandomFn {
        HMODULE h = LoadLibraryW(L"advapi32.dll");
        return h ? (RtlGenRandomFn)(void *)GetProcAddress(h, "SystemFunction036") : nullptr;
    }();
    if (!fn)
        return false;
    while (n) {
        ULONG chunk = n > (1u << 30) ? (1u << 30) : n;
        if (!fn(p, chunk))
            return false;
        p += chunk;
        n -= chunk;
    }
    return true;
#else
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return false;
    uint32_t off = 0;
    while (off < n) {
        ssize_t r = ::read(fd, p + off, n - off);
        if (r <= 0) {
            if (r < 0 && errno == EINTR)
                continue;
            ::close(fd);
            return false;
        }
        off += (uint32_t)r;
    }
    ::close(fd);
    return true;
#endif
}
static Value os_urandom(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    int64_t n;
    if (!v_as_int64(vm, ARG(0), &n) || n < 0)
        pyl_error(vm, EXC_VALUE, "urandom: negative or non-integer size");
    if (n > 0x7FFFFFF0ll)
        pyl_error(vm, EXC_OVERFLOW, "urandom: size too large");
    Bytes *b = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)n);
    b->len = (uint32_t)n;
    b->hash = 0;
    if (n && !os_random_fill((uint8_t *)b->data, (uint32_t)n))
        pyl_error(vm, EXC_IO, "urandom: no entropy source available");
    return v_ptrv(b);
}
// ---- fd 原语（tempfile.mkstemp / os.fdopen 底座） ----
static Value os_open_fd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "open() missing required argument 'flags'");
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "open() expects file path str");
    Str *path = (Str *)v_ptr(ARG(0));
    // 内嵌 NUL：CRT/POSIX 只看 C 串，语义被静默截断——拒绝（审计-11 H15）
    if (memchr(path->data, '\0', path->len))
        pyl_error(vm, EXC_VALUE, "open(): embedded null character in path");
    int64_t flags, mode = 0777;
    if (!v_as_int64(vm, ARG(1), &flags))
        pyl_error(vm, EXC_TYPE, "open() flags must be int");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &mode))
        pyl_error(vm, EXC_TYPE, "open() mode must be int");
    if (flags < INT_MIN || flags > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "open() flags out of range");
    if (mode < 0 || mode > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "open() mode out of range");
    int fd;
#ifdef _WIN32
    int fl = (int)flags;
    if (!(fl & (_O_BINARY | _O_TEXT)))
        fl |= _O_BINARY; // CPython Windows 缺省二进制
    {
        std::wstring wp = path_wide(path);
        IphGuard iph; // 非法 flags/mode 由 IPH 终止改为 errno 报错（审计-11 C7）
        fd = _wopen(wp.c_str(), fl, (int)mode);
    }
#else
    fd = ::open(path_narrow(path).c_str(), (int)flags, (mode_t)mode);
#endif
    if (fd < 0)
        pyl_os_error(vm, errno, path);
    return pyl_int(vm, fd);
}
static Value os_close_fd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int64_t fd;
    if (!v_as_int64(vm, ARG(0), &fd))
        pyl_error(vm, EXC_TYPE, "close() fd must be int");
    if (fd < INT_MIN || fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "close() fd out of range");
#ifdef _WIN32
    int r;
    {
        IphGuard iph;
        r = _close((int)fd);
    }
    if (r != 0)
        pyl_os_error(vm, errno, nullptr);
#else
    if (close((int)fd) != 0)
        pyl_os_error(vm, errno, nullptr);
#endif
    return VAL_NONE;
}
static Value os_read_fd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "read() missing required argument 'n'");
    int64_t fd, n;
    if (!v_as_int64(vm, ARG(0), &fd) || !v_as_int64(vm, ARG(1), &n) || n < 0)
        pyl_error(vm, EXC_TYPE, "read() expects fd and non-negative n");
    if (fd < INT_MIN || fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "read() fd out of range");
    if (n > 0x7FFFFFF0ll)
        pyl_error(vm, EXC_OVERFLOW, "read() size too large");
    std::string buf((size_t)n, '\0');
#ifdef _WIN32
    int r;
    {
        IphGuard iph;
        r = _read((int)fd, buf.data(), (unsigned)n);
    }
#else
    ssize_t r = read((int)fd, buf.data(), (size_t)n);
#endif
    if (r < 0)
        pyl_os_error(vm, errno, nullptr);
    return v_ptrv(pyl_new_bytes(vm, buf.data(), (uint32_t)r));
}
static Value os_write_fd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "write() missing required argument 'data'");
    int64_t fd;
    if (!v_as_int64(vm, ARG(0), &fd))
        pyl_error(vm, EXC_TYPE, "write() fd must be int");
    if (fd < INT_MIN || fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "write() fd out of range");
    if (!v_is_byteslike(ARG(1)))
        pyl_error(vm, EXC_TYPE, "write() argument must be bytes-like");
    uint32_t n = v_bl_len(ARG(1));
    const char *p = (const char *)v_bl_data(ARG(1));
    if (n == 0)
        return pyl_int(vm, 0);
#ifdef _WIN32
    unsigned wn = n > (uint32_t)INT_MAX ? (unsigned)INT_MAX : (unsigned)n;
    int r;
    {
        IphGuard iph;
        r = _write((int)fd, p, wn);
    }
#else
    ssize_t r = write((int)fd, p, (size_t)n);
#endif
    if (r < 0)
        pyl_os_error(vm, errno, nullptr);
    return pyl_int(vm, (int64_t)r);
}
static Value os_lseek_fd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t fd, off, whence = 0;
    if (nargs < 2 || !v_as_int64(vm, ARG(0), &fd) || !v_as_int64(vm, ARG(1), &off))
        pyl_error(vm, EXC_TYPE, "lseek() expects fd and offset");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &whence))
        pyl_error(vm, EXC_TYPE, "lseek() whence must be int");
    if (fd < INT_MIN || fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "lseek() fd out of range");
    // whence 只有三个合法值：CRT 对越界 whence 走 invalid-parameter（审计-11 C7）
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
        pyl_error(vm, EXC_VALUE, "lseek() whence must be 0, 1, or 2");
#ifdef _WIN32
    __int64 r;
    {
        IphGuard iph;
        r = _lseeki64((int)fd, off, (int)whence);
    }
#else
    off_t r = lseek((int)fd, (off_t)off, (int)whence);
#endif
    if (r < 0)
        pyl_os_error(vm, errno, nullptr);
    return pyl_int(vm, (int64_t)r);
}
static Value os_fdopen_fd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t fd;
    if (nargs < 1 || !v_as_int64(vm, ARG(0), &fd))
        pyl_error(vm, EXC_TYPE, "fdopen() expects an int fd");
    if (fd < INT_MIN || fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "fdopen() fd out of range");
    Str *mode_s = pyl_str_c(vm, "r");
    if (nargs >= 2) {
        if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "fdopen() mode must be str");
        mode_s = (Str *)v_ptr(ARG(1));
    }
    // 模式语法校验（C/CRT 同型：[rwa] 后跟可选的 '+' 与 'b'/'t'）：非法模式在 UCRT
    // 直接走 invalid-parameter 终止（审计-11 C7）。
    if (mode_s->len == 0 || mode_s->len > 7 || memchr(mode_s->data, '\0', mode_s->len))
        pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
    {
        char m0 = mode_s->data[0];
        if (m0 != 'r' && m0 != 'w' && m0 != 'a')
            pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
        bool plus = false, bt = false;
        for (uint32_t i = 1; i < mode_s->len; i++) {
            char c = mode_s->data[i];
            if (c == '+') {
                if (plus)
                    pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
                plus = true;
            } else if (c == 'b' || c == 't') {
                if (bt)
                    pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
                bt = true;
            } else {
                pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
            }
        }
    }
    char mode_c[8] = "r";
    for (uint32_t i = 0; i < mode_s->len && i < 7; i++)
        mode_c[i] = mode_s->data[i];
    bool binary = strchr(mode_c, 'b') != nullptr;
    bool writable = strchr(mode_c, 'w') || strchr(mode_c, 'a') || strchr(mode_c, '+');
#ifdef _WIN32
    FILE *fp = nullptr;
    {
        IphGuard iph;
        fp = _fdopen((int)fd, mode_c);
    }
#else
    FILE *fp = fdopen((int)fd, mode_c);
#endif
    if (!fp) {
        const int saved_errno = errno;
        // fdopen 失败时不关闭调用方的 fd：fd 所有权仍归调用方（M30）
        pyl_os_error(vm, saved_errno, nullptr);
    }
    struct FileHold {
        FILE *fp = nullptr;
        ~FileHold() {
            if (fp) {
                fclose(fp);
                fp = nullptr;
            }
        }
    };
    FileHold fh{fp};
    Value fv = v_ptrv(pyl_new_file(vm, fp, writable, binary, nullptr, nullptr, nullptr, mode_s));
    fh.fp = nullptr;
    return fv;
}
// os.path（Module 子对象）
fs::path osp_path(Str *p) {
#ifdef _WIN32
    return fs::path(path_wide(p));
#else
    return fs::path(path_narrow(p));
#endif
}
static bool osp_exists_impl(VM &vm, uint32_t args_base, const char *who) {
    std::error_code ec;
    return fs::exists(osp_path(arg_str(vm, args_base, 0, who)), ec);
}
static Value osp_exists(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    return osp_exists_impl(vm, args_base, "exists") ? VAL_TRUE : VAL_FALSE;
}
static Value osp_isfile(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::error_code ec;
    fs::path p = osp_path(arg_str(vm, args_base, 0, "isfile"));
    return (fs::exists(p, ec) && fs::is_regular_file(p, ec)) ? VAL_TRUE : VAL_FALSE;
}
static Value osp_isdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::error_code ec;
    return fs::is_directory(osp_path(arg_str(vm, args_base, 0, "isdir")), ec) ? VAL_TRUE : VAL_FALSE;
}


// ---- v0.12 补全：getpid / environ 快照 / walk / abspath / 常量 ----
static Value os_getpid(VM &vm, uint32_t, int, Handle<Dict>) {
#ifdef _WIN32
    return pyl_int(vm, (int64_t)GetCurrentProcessId());
#else
    return pyl_int(vm, (int64_t)getpid());
#endif
}

// environ：进程启动时快照 dict（变更不回写进程环境——CPython 需 putenv 同步，本仓不提供写路径；os.getenv
// 取实时值仍可读）
static Dict *make_environ(VM &vm) {
    Dict *d = pyl_new_dict(vm);
#ifdef _WIN32
    struct EnvBlock {
        wchar_t *p = nullptr;
        ~EnvBlock() {
            if (p)
                FreeEnvironmentStringsW(p);
            p = nullptr;
        }
    } eb;
    eb.p = GetEnvironmentStringsW();
    LPWCH env = eb.p;
    if (env) {
        for (wchar_t *p = env; *p; p += wcslen(p) + 1) {
            wchar_t *eq = wcschr(p, L'=');
            if (eq && eq != p) { // 跳过 Windows 兼容层以 '=' 开头的伪条目
                RawBufOwner ko, vo;
                ko.p = pyl_wide_to_u8(p, (uint32_t)(eq - p));
                Str *k = pyl_str_new(vm, ko.p ? ko.p : "", ko.p ? (uint32_t)strlen(ko.p) : 0, false);
                free(ko.p);
                ko.p = nullptr;
                vo.p = pyl_wide_to_u8(eq + 1, (uint32_t)wcslen(eq + 1));
                Str *v = pyl_str_new(vm, vo.p ? vo.p : "", vo.p ? (uint32_t)strlen(vo.p) : 0, false);
                free(vo.p);
                vo.p = nullptr;
                dict_set_str_internal(vm, ::pyl::root_arg(vm, d), k, v_ptrv(v));
            }
        }
        FreeEnvironmentStringsW(env);
        eb.p = nullptr;
    }
#else
    for (char **e = ::environ; e && *e; e++) {
        char *eq = strchr(*e, '=');
        if (eq && eq != *e) {
            Str *k = pyl_str_new(vm, *e, (uint32_t)(eq - *e), false);
            const char *rv = eq + 1;
            size_t rn = strlen(rv);
            RawBufOwner ro;
            ro.p = pyl_boundary_is_utf8() ? nullptr : pyl_boundary_to_u8(rv, rn);
            const char *fv = ro.p ? ro.p : rv;
            Str *v = pyl_str_new(vm, fv, (uint32_t)(ro.p ? strlen(ro.p) : rn), false);
            free(ro.p);
            ro.p = nullptr;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, d), k, v_ptrv(v));
        }
    }
#endif
    return d;
}

static Value os_islink(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
#ifdef _WIN32
    // MinGW 的 std::filesystem::is_symlink 对 NTFS 符号链接/目录联接点不可靠
    // （实测恒 false）：直接按 reparse tag 判定。符号链接与联接点算链接；
    // 云端占位符等其他 reparse 点不算，避免改变普通文件语义。
    fs::path p = osp_path(arg_str(vm, args_base, 0, "islink"));
    std::wstring w = p.wstring();
    // Windows 文件名不允许通配符：FindFirstFileW 会按通配展开导致误报（M33）
    if (w.find_first_of(L"*?") != std::wstring::npos)
        return VAL_FALSE;
    // 审计-15 F-05：尾随分隔符会让 FindFirstFileW 落到目标目录（junction/符号链接
    // 判假），先剥离尾随分隔符（保留盘符根与裸 UNC 根）。
    while (w.size() > 1 && (w.back() == L'\\' || w.back() == L'/')) {
        if (w.size() == 3 && w[1] == L':')
            break;
        if (w.size() == 2 && w[0] == L'\\' && w[1] == L'\\')
            break;
        w.pop_back();
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(w.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return VAL_FALSE;
    FindClose(h);
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return VAL_FALSE;
    return (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT) ? VAL_TRUE
                                                                                                      : VAL_FALSE;
#else
    std::error_code ec;
    std::string s = osp_path(arg_str(vm, args_base, 0, "islink")).string();
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
    return fs::is_symlink(fs::path(s), ec) ? VAL_TRUE : VAL_FALSE;
#endif
}

// 本进程可执行文件所在目录：sys.prefix 基点 + Win sys.path默认第三槽（<exe目录>/Lib）。

void stdlib_reg_os(VM &vm) {
    // 模块名 _os（单下划线=原生内核：系统调用 + 平台常量 + os.stat 底座）
    Module *os = stdlib_new_module(vm, "_os");
    stdlib_mod_fn(vm, os, "getenv", os_getenv);
    stdlib_mod_fn(vm, os, "putenv", os_putenv);
    stdlib_mod_fn(vm, os, "unsetenv", os_unsetenv);
    {
        Value sep = os_sep(vm, 0, 0, Handle<Dict>());
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "sep"), sep);
    }
    stdlib_mod_fn(vm, os, "system", os_system);
    stdlib_mod_fn(vm, os, "remove", os_remove);
    stdlib_mod_fn(vm, os, "getcwd", os_getcwd);
    stdlib_mod_fn(vm, os, "listdir", os_listdir);
    stdlib_mod_fn(vm, os, "mkdir", os_mkdir);
    stdlib_mod_fn(vm, os, "rmdir", os_rmdir);
    stdlib_mod_fn(vm, os, "rename", os_rename);
    stdlib_mod_fn(vm, os, "replace", os_replace);
    stdlib_mod_fn(vm, os, "makedirs", os_makedirs);
    stdlib_mod_fn(vm, os, "realpath", os_realpath);
    stdlib_mod_fn(vm, os, "chmod", os_chmod);
    stdlib_mod_fn(vm, os, "access", os_access);
    stdlib_mod_fn(vm, os, "strerror", os_strerror);
    stdlib_mod_fn(vm, os, "cpu_count", os_cpu_count);
    stdlib_mod_fn(vm, os, "urandom", os_urandom);
    stdlib_mod_fn(vm, os, "open", os_open_fd);
    stdlib_mod_fn(vm, os, "close", os_close_fd);
    stdlib_mod_fn(vm, os, "read", os_read_fd);
    stdlib_mod_fn(vm, os, "write", os_write_fd);
    stdlib_mod_fn(vm, os, "lseek", os_lseek_fd);
    stdlib_mod_fn(vm, os, "fdopen", os_fdopen_fd);
    {
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "F_OK"), pyl_int(vm, 0));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "X_OK"), pyl_int(vm, 1));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "W_OK"), pyl_int(vm, 2));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "R_OK"), pyl_int(vm, 4));
    }
    stdlib_mod_fn(vm, os, "getpid", os_getpid);
    stdlib_mod_fn(vm, os, "islink", os_islink);
    stdlib_mod_fn(vm, os, "chdir", os_chdir);
    {
        // stat_result 原生类：_fields 供 __pyl_nt_new 建实例，__getitem__/__len__ 原生实现。
        Value cc;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc)) {
            RootScope scope(vm);
            RootScope::Slot scc = scope.slot(cc);
            RootScope::Slot sname = scope.slot(v_ptrv(pyl_str_c(vm, "stat_result")));
            Value basev[1] = {v_ptrv(vm.object_type)};
            RootScope::Slot sbases = scope.slot(v_ptrv(pyl_new_tuple(vm, basev, 1)));
            RootScope::Slot sdict = scope.slot(v_ptrv(pyl_new_dict(vm)));
            static const char *FIELDS[10] = {"st_mode", "st_ino", "st_dev", "st_nlink", "st_uid",
                                             "st_gid", "st_size", "st_atime", "st_mtime", "st_ctime"};
            RootScope::Slot sf[10];
            for (int i = 0; i < 10; i++)
                sf[i] = scope.slot(v_ptrv(pyl_str_c(vm, FIELDS[i])));
            Value fv[10];
            for (int i = 0; i < 10; i++)
                fv[i] = scope.get(sf[i]);
            RootScope::Slot sfields = scope.slot(v_ptrv(pyl_new_tuple(vm, fv, 10)));
            Dict *d = (Dict *)v_ptr(scope.get(sdict));
            dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "_fields"), scope.get(sfields));
            pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, d), "__getitem__", stat_result_getitem);
            pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, d), "__len__", stat_result_len);
            Value args[3] = {scope.get(sname), scope.get(sbases), scope.get(sdict)};
            Value cls = pyl_call(vm, scope.get(scc), args, 3);
            RootScope::Slot scls = scope.slot(cls);
            dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "stat_result"), scope.get(scls));
        }
    }
    stdlib_mod_fn(vm, os, "_os_stat", os_raw_stat);
    stdlib_mod_fn(vm, os, "stat", os_stat);
    stdlib_mod_fn(vm, os, "utime", os_utime);
    {
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_SET"), pyl_int(vm, 0));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_CUR"), pyl_int(vm, 1));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_END"), pyl_int(vm, 2));
#ifdef _WIN32
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDONLY"), pyl_int(vm, _O_RDONLY));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_WRONLY"), pyl_int(vm, _O_WRONLY));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDWR"), pyl_int(vm, _O_RDWR));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_APPEND"), pyl_int(vm, _O_APPEND));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_CREAT"), pyl_int(vm, _O_CREAT));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TRUNC"), pyl_int(vm, _O_TRUNC));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_EXCL"), pyl_int(vm, _O_EXCL));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_BINARY"), pyl_int(vm, _O_BINARY));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TEXT"), pyl_int(vm, _O_TEXT));
#else
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDONLY"), pyl_int(vm, O_RDONLY));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_WRONLY"), pyl_int(vm, O_WRONLY));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDWR"), pyl_int(vm, O_RDWR));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_APPEND"), pyl_int(vm, O_APPEND));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_CREAT"), pyl_int(vm, O_CREAT));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TRUNC"), pyl_int(vm, O_TRUNC));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_EXCL"), pyl_int(vm, O_EXCL));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_BINARY"), pyl_int(vm, 0));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TEXT"), pyl_int(vm, 0));
#endif
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "environ"), v_ptrv(make_environ(vm)));
#ifdef _WIN32
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "name"), v_ptrv(pyl_str_new(vm, "nt", 2, true)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ";", 1, true)));
#else
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "name"),
                 v_ptrv(pyl_str_new(vm, "posix", 5, true)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ":", 1, true)));
#endif
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "curdir"), v_ptrv(pyl_str_new(vm, ".", 1, true)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pardir"), v_ptrv(pyl_str_new(vm, "..", 2, true)));
    { // os.path：Module 子对象（挂 os 模块 globals）
        Module *osp = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        // 不经 new_module（不进 modules 注册）：挂进 os->globals 之前只有分配（mod_fn 登记全是不重入的构造）——不是 GC
        // 点，无需挂根
        osp->name = nullptr;
        osp->globals = nullptr;
        osp->name = pyl_str_c(vm, "_os.path");
        osp->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)osp, v_ptrv(osp->globals)); // 清扫期 Module 出生即 OLD
        dict_set_str_internal(vm, ::pyl::root_arg(vm, osp->globals), pyl_str_c(vm, "__name__"), v_ptrv(osp->name));
        // 热小函数（join/basename/dirname/splitext/abspath）与访问文件系统的谓词都在此
        stdlib_mod_fn(vm, osp, "exists", osp_exists);
        stdlib_mod_fn(vm, osp, "isfile", osp_isfile);
        stdlib_mod_fn(vm, osp, "isdir", osp_isdir);
        stdlib_mod_fn(vm, osp, "join", osp_join);
        stdlib_mod_fn(vm, osp, "basename", osp_basename);
        stdlib_mod_fn(vm, osp, "dirname", osp_dirname);
        stdlib_mod_fn(vm, osp, "splitext", osp_splitext);
        stdlib_mod_fn(vm, osp, "getsize", osp_getsize);
        stdlib_mod_fn(vm, osp, "abspath", osp_abspath);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "path"), v_ptrv(osp));
    }

    // subprocess 底座入 builtins
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "__sub_spawn", sub_spawn);
}

} // namespace pyl
