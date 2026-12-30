// stdlib_os.cpp — _os、os.path 与 subprocess 原生底座

#include "stdlib_internal.h"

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
// ---- 进程执行底座 ----
// 统一显式进程创建（Win: CreateProcessW + "cmd.exe /c"；POSIX: fork +
// execl(_PATH_BSHELL,"-c")——paths.h：Linux/macOS/BSD=/bin/sh、Android= /system/bin/sh、iOS 编译期拒绝），不经 C 运行库
// system/popen——语义同源、进程/句柄可控。捕获用临时文件重定向（免双管道死锁；等完成读回，字节原样入 str 不转码——Windows
// 控制台非 UTF-8 代码页时乱码风险与 CPython 不指定encoding 时一致，文档注明）。mode 位：1=捕获 stdout 2=捕获 stderr
// 4=隐藏窗口（Win: CREATE_NO_WINDOW；直通+隐藏组合输出无处去=丢弃，文档注明）8=stdout→丢弃 16=stderr→丢弃返回 (rc,
// stdout, stderr)；未捕获流为 ''。rc：Win=退出码；POSIX=退出码（正）或 128+信号——os.system 的 POSIX wait-status
// 原值差异记入已知问题。 子进程环境：env 为 None 时继承；否则用脚本层拼好的 "K=V" 列表整体替换。
struct SpawnEnv {
    bool set = false;
    std::vector<std::string> entries;
};

static Value pyl_spawn_run(VM &vm, Str *cmd, int64_t mode, Str *enc = nullptr, Str *errs = nullptr,
                           const SpawnEnv *env = nullptr);

static Value os_system(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "system expects str");
    Str *cmd = (Str *)v_ptr(ARG(0));
    // CPython os.system 语义：直通父进程 stdio，返回退出码。
    Value r = pyl_spawn_run(vm, cmd, 0);
    return ((Tuple *)v_ptr(r))->items[0];
}

// subprocess 底座（prelude SUBPROCESS_SRC 经 builtins 注入调用）v0.11
static Value sub_spawn(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__sub_spawn expects (str, int)");
    if (memchr(((Str *)v_ptr(ARG(0)))->data, '\0', ((Str *)v_ptr(ARG(0)))->len))
        pyl_error(vm, EXC_VALUE, "__sub_spawn: embedded null character in command"); // 审计-11 H15
    int64_t mode = 0;
    if (!v_as_int64(vm, ARG(1), &mode))
        pyl_error(vm, EXC_TYPE, "__sub_spawn mode must be int"); // 审计-11 M12：静默按 0 处理会错走捕获路径
    Str *enc = nullptr;
    Str *errs = nullptr;
    if (nargs >= 3 && !v_is_none(ARG(2))) {
        if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "__sub_spawn encoding must be str");
        enc = (Str *)v_ptr(ARG(2));
    }
    if (nargs >= 4 && !v_is_none(ARG(3))) {
        if (!(v_is_ptr(ARG(3)) && v_ptr(ARG(3))->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "__sub_spawn errors must be str");
        errs = (Str *)v_ptr(ARG(3));
    }
    SpawnEnv se;
    const SpawnEnv *envp = nullptr;
    if (nargs >= 5 && !v_is_none(ARG(4))) {
        if (!(v_is_ptr(ARG(4)) && v_ptr(ARG(4))->tt == T_LIST))
            pyl_error(vm, EXC_TYPE, "__sub_spawn env must be list[str] or None");
        List *L = (List *)v_ptr(ARG(4));
        se.set = true;
        for (uint32_t i = 0; i < L->size; i++) {
            Value e = L->items[i];
            if (!(v_is_ptr(e) && v_ptr(e)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "__sub_spawn env entries must be str");
            Str *s = (Str *)v_ptr(e);
            // 环境条目必须是 KEY=VALUE：拒绝空串、内嵌 NUL、空键与缺等号（M31）
            const void *eq = s->len ? memchr(s->data, '=', s->len) : nullptr;
            if (s->len == 0 || memchr(s->data, '\0', s->len) || !eq || eq == (const void *)s->data)
                pyl_error(vm, EXC_VALUE, "__sub_spawn env entry must be 'KEY=VALUE'");
            se.entries.emplace_back(s->data, s->len);
        }
        envp = &se;
    }
    return pyl_spawn_run(vm, (Str *)v_ptr(ARG(0)), mode, enc, errs, envp);
}

#ifdef _WIN32
// spawn 重定向临时文件属主：readback 内 OOM 异常时经清理链善后（关句柄 + 删临时文件）。
// 旧实现的 CloseHandle / DeleteFileW 全在 readback 之后，被异常展开跳过（C 调用无清理）——每次泄漏一个句柄与一个
// pl*.tmp。 正常出口手动关闭/删除后把成员复位，析构即无事可做
struct SpawnTmp {
    HANDLE h = INVALID_HANDLE_VALUE;
    wchar_t path[MAX_PATH] = {};
    ~SpawnTmp() {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
        if (path[0]) {
            DeleteFileW(path);
            path[0] = 0;
        }
    }
};
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST 资源属主（M31）：异常路径经 CxxGuard 释放
struct SubAttrListHold {
    LPPROC_THREAD_ATTRIBUTE_LIST p = nullptr;
    bool init = false;
    ~SubAttrListHold() {
        if (init)
            DeleteProcThreadAttributeList(p);
        if (p)
            free(p);
    }
};

static Value pyl_spawn_run(VM &vm, Str *cmd, int64_t mode, Str *enc, Str *errs, const SpawnEnv *env) {
    if (memchr(cmd->data, '\0', cmd->len))
        pyl_error(vm, EXC_VALUE, "embedded null character in command");
    int wn = MultiByteToWideChar(CP_UTF8, 0, cmd->data, (int)cmd->len + 1, nullptr, 0);
    // 非法 UTF-8（宿主直传）时 MultiByteToWideChar 返回 0：下方 (size_t)wn-1 会无符号下溢成
    // 巨大 resize（审计-11 H15）。
    if (wn <= 0)
        pyl_error(vm, EXC_VALUE, "subprocess: command contains invalid UTF-8");
    // 用系统目录下的 cmd.exe 全路径：env= 整体替换时子进程 PATH 可能没有系统目录，
    // 靠 lpApplicationName=NULL 的搜索会失败（CPython 的 comspec 处理同因）。
    std::wstring line;
    wchar_t sysdir[MAX_PATH];
    UINT sl = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (sl > 0 && sl < MAX_PATH) {
        line.assign(sysdir, sl);
        line += L"\\cmd.exe /c ";
    } else {
        line = L"cmd.exe /c ";
    }
    size_t plen = line.size();
    line.resize(plen + (size_t)wn - 1);
    if (MultiByteToWideChar(CP_UTF8, 0, cmd->data, (int)cmd->len + 1, line.data() + plen, wn) != wn)
        pyl_error(vm, EXC_VALUE, "subprocess: command contains invalid UTF-8");
    bool useo = (mode & (1 | 8)) != 0, usee = (mode & (2 | 16)) != 0;
    SpawnTmp oo, oe; // stdout / stderr 重定向（R12：句柄创建即 INVALID_HANDLE_VALUE）
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    if (useo) { // 可继承临时文件句柄（捕获读回 / 丢弃即弃）；创建失败必须报错（M31）
        wchar_t dir[MAX_PATH];
        if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"pl", 0, oo.path) ||
            (oo.h = CreateFileW(oo.path, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE)
            pyl_error(vm, EXC_IO, "subprocess: cannot create temporary stdout file");
    }
    if (usee) {
        wchar_t dir[MAX_PATH];
        if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"pl", 0, oe.path) ||
            (oe.h = CreateFileW(oe.path, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE)
            pyl_error(vm, EXC_IO, "subprocess: cannot create temporary stderr file");
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    bool use_handles = useo || usee;
    if (use_handles) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = useo ? oo.h : GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = usee ? oe.h : GetStdHandle(STD_ERROR_HANDLE);
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    // 捕获/丢弃（无 console 输出需求）或显式隐藏 → 不建新窗；纯直通 → 共享父console（CPython os.system 行为）
    DWORD flags = (use_handles || (mode & 4)) ? CREATE_NO_WINDOW : 0;
    // 自定义环境块是 UTF-16，必须带 CREATE_UNICODE_ENVIRONMENT，否则系统按 ANSI
    // 解释并对宽字符块报 ERROR_INVALID_PARAMETER (87)。
    flags |= CREATE_UNICODE_ENVIRONMENT;
    // env 给出时整体替换环境块（"K=V\0...\0\0"）；CxxGuard 管内存，含转换失败路径。
    std::wstring envblock;
    LPVOID env_ptr = nullptr;
    if (env && env->set) {
        // CreateProcessW 要求环境块按名称（不区分大小写）排序。
        std::vector<std::wstring> evs;
        for (const std::string &e : env->entries) {
            wchar_t *we = pyl_u8_to_wide(e.data(), (uint32_t)e.size());
            if (!we)
                pyl_error(vm, EXC_VALUE, "subprocess: bad environment entry");
            evs.emplace_back(we);
            free(we);
            we = nullptr; // R12：规范 §8 释放后置空
        }
        std::sort(evs.begin(), evs.end(),
                  [](const std::wstring &a, const std::wstring &b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
        for (const std::wstring &w : evs) {
            envblock.append(w);
            envblock.push_back(0);
        }
        envblock.push_back(0);
        env_ptr = (LPVOID)envblock.data();
    }
    int64_t rc = -1;
    // 无重定向不继承任何句柄；有重定向时用句柄白名单只继承显式标准句柄（M31）
    BOOL inherit = use_handles ? TRUE : FALSE;
    STARTUPINFOEXW siEx;
    memset(&siEx, 0, sizeof(siEx));
    STARTUPINFOW *psi = &si;
    SubAttrListHold attr;
    DWORD cp_flags = flags;
    if (use_handles) {
        SIZE_T asz = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &asz);
        if (!asz)
            pyl_error(vm, EXC_RUNTIME, "subprocess: attribute list size failed");
        attr.p = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(asz);
        if (!attr.p) {
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, asz);
        }
        if (!InitializeProcThreadAttributeList(attr.p, 1, 0, &asz))
            pyl_error(vm, EXC_RUNTIME, "subprocess: attribute list init failed");
        attr.init = true;
        HANDLE inherit_list[5];
        DWORD inherit_n = 0;
        auto add_handle = [&](HANDLE h) {
            if (!h || h == INVALID_HANDLE_VALUE)
                return;
            // 句柄列表只允许可继承的真实句柄：未设 HANDLE_FLAG_INHERIT 的 std 句柄与控制台
            // 伪句柄会让 CreateProcessW 报 ERROR_INVALID_PARAMETER。
            DWORD info = 0;
            if (!GetHandleInformation(h, &info) || !(info & HANDLE_FLAG_INHERIT))
                return;
            DWORD cmode = 0;
            if (GetConsoleMode(h, &cmode))
                return; // 控制台句柄由子进程共享父控制台，不入白名单
            for (DWORD k = 0; k < inherit_n; k++)
                if (inherit_list[k] == h)
                    return;
            inherit_list[inherit_n++] = h;
        };
        add_handle(si.hStdInput);
        add_handle(si.hStdOutput);
        add_handle(si.hStdError);
        add_handle(oo.h);
        add_handle(oe.h);
        if (!UpdateProcThreadAttribute(attr.p, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit_list,
                                       inherit_n * sizeof(HANDLE), nullptr, nullptr))
            pyl_error(vm, EXC_RUNTIME, "subprocess: handle list setup failed");
        siEx.StartupInfo = si;
        siEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        siEx.lpAttributeList = attr.p;
        psi = &siEx.StartupInfo;
        cp_flags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, inherit, cp_flags, env_ptr, nullptr, psi, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        rc = (int64_t)code;
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        DWORD e = GetLastError();
        pyl_error(vm, EXC_IO, "subprocess: CreateProcessW failed (GetLastError=%lu)", (unsigned long)e);
    }
    auto readback = [&](HANDLE h) { // 读回临时文件（句柄以读写打开，seek 0 重读）
        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        char buf[8192];
        DWORD got;
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
            sb.put(vm, buf, got);
        Str *_sb_r = sb.finish(vm, false);
        return _sb_r;
    };
    // 先读回并关闭句柄/删临时文件，再做解码——解码可抛（异常跳过后续 CloseHandle/DeleteFile）；
    // readback 自身的 OOM 异常（sb.put/sb.finish 分配失败）由上方 CxxGuard 登记的属主善后
    Str *rawo = nullptr; // R12：规范 §8 创建即 nullptr
    Str *rawe = nullptr;
    if (oo.h != INVALID_HANDLE_VALUE) {
        if (mode & 1)
            rawo = readback(oo.h);
        CloseHandle(oo.h);
        oo.h = INVALID_HANDLE_VALUE;
        if (oo.path[0]) {
            DeleteFileW(oo.path);
            oo.path[0] = 0;
        }
    }
    if (oe.h != INVALID_HANDLE_VALUE) {
        if (mode & 2)
            rawe = readback(oe.h);
        CloseHandle(oe.h);
        oe.h = INVALID_HANDLE_VALUE;
        if (oe.path[0]) {
            DeleteFileW(oe.path);
            oe.path[0] = 0;
        }
    }
    Value dummy = v_ptrv(pyl_str_new(vm, "", 0, false));
    Value out =
        rawo ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t *)rawo->data, rawo->len, enc, errs) : rawo) : dummy;
    Value errv =
        rawe ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t *)rawe->data, rawe->len, enc, errs) : rawe) : dummy;
    // notupin: out/errv 产自 pyl_codec_decode（不重入）；到元组构造之间无 GC 点
    Value items[3] = {pyl_int(vm, rc), out, errv};
    return v_ptrv(pyl_new_tuple(vm, items, 3));
}
#else
// 平台矩阵：Linux/macOS/BSD
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
static Value pyl_spawn_run(VM &vm, Str *, int64_t, Str *, Str *, const SpawnEnv *) {
    pyl_error(vm, EXC_RUNTIME, "subprocess/os.system is not available on iOS (sandbox)");
}
#else
#include <errno.h>
#include <paths.h>
// spawn 重定向临时文件属主（Windows 版 SpawnTmp 同型）：readfd 内 OOM 异常时经清理链善后
// （关 fd + 删临时文件）。正常出口手动关闭/删除后把成员复位，析构即无事可做
// 重定向临时 fd 必须 >=3：若父进程 stdin/stdout/stderr 有已关闭者，mkstemp 可能拿到 0/1/2，
// 子进程先 dup2 一侧会覆写另一侧仍要 dup2 的 fd（L18）；F_DUPFD 抬到 >=3 后再重定向。
static bool spawn_fd_ge3(int *fdp) {
    if (*fdp < 0)
        return false;
    while (*fdp < 3) {
        int nf = fcntl(*fdp, F_DUPFD, 3);
        if (nf < 0)
            return false;
        close(*fdp);
        *fdp = nf;
    }
    return true;
}
struct SpawnTmp {
    int fd = -1;
    char path[64] = "";
    ~SpawnTmp() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        if (path[0]) {
            unlink(path);
            path[0] = 0;
        }
    }
};
static Value pyl_spawn_run(VM &vm, Str *cmd, int64_t mode, Str *enc, Str *errs, const SpawnEnv *env) {
    if (memchr(cmd->data, '\0', cmd->len)) // execv 以 C 串收尾：内嵌 NUL 会静默截断命令
        pyl_error(vm, EXC_VALUE, "embedded null character in command");
    bool useo = (mode & (1 | 8)) != 0, usee = (mode & (2 | 16)) != 0;
    SpawnTmp oo, oe; // stdout / stderr 重定向
    if (useo) {
        snprintf(oo.path, sizeof(oo.path), "/tmp/pylua_sub_XXXXXX");
        oo.fd = mkstemp(oo.path);
        if (oo.fd < 0) {
            oo.path[0] = 0;
            pyl_os_error(vm, errno);
        } // guard 负责关另一侧/清路径
        if (!spawn_fd_ge3(&oo.fd)) {
            int e = errno;
            pyl_os_error(vm, e);
        }
    }
    if (usee) {
        snprintf(oe.path, sizeof(oe.path), "/tmp/pylua_sub_XXXXXX");
        oe.fd = mkstemp(oe.path);
        if (oe.fd < 0) {
            oe.path[0] = 0;
            pyl_os_error(vm, errno);
        }
        if (!spawn_fd_ge3(&oe.fd)) {
            int e = errno;
            pyl_os_error(vm, e);
        }
    }
    // env= 整体替换：envp 必须在 fork 前构造——fork 后子进程不得再分配（多线程下 malloc 锁
    // 可死锁；审计-11 H15）。字符串本体在 fork 的 COW 副本里，子进程只填指针数组。
    char **envp = nullptr;
    if (env && env->set) {
        size_t n = env->entries.size();
        envp = (char **)malloc((n + 1) * sizeof(char *));
        if (!envp) {
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, (n + 1) * sizeof(char *));
        }
        for (size_t i = 0; i < n; i++)
            envp[i] = const_cast<char *>(env->entries[i].c_str());
        envp[n] = nullptr;
    }
    pid_t pid = fork();
    if (pid < 0) {
        free(envp);
        envp = nullptr;
        pyl_os_error(vm, errno); // 原实现落到 waitpid(-1) 把 status=0 误判为成功
    }
    if (pid == 0) { // 子：重定向后 exec（失败 _exit 127）
        if (useo) {
            dup2(oo.fd, STDOUT_FILENO);
            if (oo.fd != STDOUT_FILENO)
                close(oo.fd); // 子进程不继承临时文件 fd
        }
        if (usee) {
            dup2(oe.fd, STDERR_FILENO);
            if (oe.fd != STDERR_FILENO)
                close(oe.fd);
        }
        if (envp) {
            char *argv[] = {(char *)"sh", (char *)"-c", cmd->data, (char *)nullptr};
            execve(_PATH_BSHELL, argv, envp);
        } else {
            execl(_PATH_BSHELL, "sh", "-c", cmd->data, (char *)nullptr);
        }
        _exit(127);
    }
    free(envp);
    envp = nullptr;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    } // 信号中断重试
    int64_t rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    auto readfd = [&](int fd) {
        lseek(fd, 0, SEEK_SET);
        char buf[8192];
        ssize_t got;
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        while ((got = read(fd, buf, sizeof(buf))) > 0)
            sb.put(vm, buf, (uint32_t)got);
        Str *_sb_r = sb.finish(vm, false);
        return _sb_r;
    };
    // out/errv 仅存 C 局部直到元组构造；其间只有读回/解码/关句柄（不跑用户代码）——没有GC 点，无需 pin。
    // readfd 自身的 OOM 异常（sb.put/sb.finish 分配失败）由上方 CxxGuard 登记的属主善后
    Str *rawo = nullptr;
    Str *rawe = nullptr;
    if (oo.fd >= 0) {
        if (mode & 1)
            rawo = readfd(oo.fd);
        close(oo.fd);
        oo.fd = -1;
        if (oo.path[0]) {
            unlink(oo.path);
            oo.path[0] = 0;
        }
    }
    if (oe.fd >= 0) {
        if (mode & 2)
            rawe = readfd(oe.fd);
        close(oe.fd);
        oe.fd = -1;
        if (oe.path[0]) {
            unlink(oe.path);
            oe.path[0] = 0;
        }
    }
    // 句柄已关/临时文件已删，再解码（编码错误异常不再泄漏 fd/文件）
    Value dummy = v_ptrv(pyl_str_new(vm, "", 0, false));
    Value out =
        rawo ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t *)rawo->data, rawo->len, enc, errs) : rawo) : dummy;
    Value errv =
        rawe ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t *)rawe->data, rawe->len, enc, errs) : rawe) : dummy;
    // notupin: out/errv 产自 pyl_codec_decode（不重入）；到元组构造之间无 GC 点
    Value items[3] = {pyl_int(vm, rc), out, errv};
    return v_ptrv(pyl_new_tuple(vm, items, 3));
}
#endif // TARGET_OS_IPHONE
#endif // _WIN32 / POSIX
// 路径边界层前向声明
#ifdef _WIN32
static std::wstring path_wide(Str *p);
#else
static std::string path_narrow(Str *p);
#endif
static Value os_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "remove expects str");
    Str *p = (Str *)v_ptr(ARG(0));
    if (memchr(p->data, '\0', p->len))
        pyl_error(vm, EXC_VALUE, "remove(): embedded null character in path");
#ifdef _WIN32
    std::wstring wp = path_wide(p);
    if (_wremove(wp.c_str()) != 0) {
        // Windows：句柄未关闭时删除可能失败，仅权限/占用失败时触发一次 gc_full 重试
        if (errno == EACCES || errno == EBUSY || errno == EPERM) {
            gc_full(vm);
            p = (Str *)v_ptr(ARG(0)); // gc_full 搬迁：错误路径按栈槽重取路径字符串
            if (_wremove(wp.c_str()) == 0)
                return VAL_NONE;
        }
        pyl_os_error(vm, errno, p);
    }
#else
    if (unlink(path_narrow(p).c_str()) != 0)
        pyl_os_error(vm, errno, p);
#endif
    return VAL_NONE;
}
static Value os_chdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "chdir expects str");
    Str *p = (Str *)v_ptr(ARG(0));
    if (memchr(p->data, '\0', p->len))
        pyl_error(vm, EXC_VALUE, "chdir(): embedded null character in path");
#ifdef _WIN32
    if (_wchdir(path_wide(p).c_str()) != 0)
#else
    if (chdir(path_narrow(p).c_str()) != 0)
#endif
        pyl_os_error(vm, errno, p);
    return VAL_NONE;
}

static Value os_raw_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "stat expects str");
    Str *p = (Str *)v_ptr(ARG(0));
    if (memchr(p->data, '\0', p->len))
        pyl_error(vm, EXC_VALUE, "stat(): embedded null character in path");
#ifdef _WIN32
    struct _stat64 st;
    if (_wstat64(path_wide(p).c_str(), &st) != 0)
#else
    struct stat st;
    if (stat(path_narrow(p).c_str(), &st) != 0)
#endif
        pyl_os_error(vm, errno, p);
    Value t[10] = {
        pyl_int(vm, (int64_t)st.st_mode),  pyl_int(vm, (int64_t)st.st_ino),   pyl_int(vm, (int64_t)st.st_dev),
        pyl_int(vm, (int64_t)st.st_nlink), pyl_int(vm, (int64_t)st.st_uid),   pyl_int(vm, (int64_t)st.st_gid),
        pyl_int(vm, (int64_t)st.st_size),  pyl_int(vm, (int64_t)st.st_atime), pyl_int(vm, (int64_t)st.st_mtime),
        pyl_int(vm, (int64_t)st.st_ctime),
    };
    // 超 int48 字段（巨文件 st_size 等）经 pyl_int 落堆 Int64
    return v_ptrv(pyl_new_tuple(vm, t, 10));
}

static Value stat_result_getitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "stat_result.__getitem__() takes exactly 1 argument");
    Value self = ARG(0);
    if (!(v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE))
        pyl_error(vm, EXC_TYPE, "stat_result.__getitem__ expects stat_result instance");
    Value tup = inst_payload((Instance *)v_ptr(self));
    if (!(v_is_ptr(tup) && v_ptr(tup)->tt == T_TUPLE))
        pyl_error(vm, EXC_RUNTIME, "stat_result payload missing");
    return pyl_getitem(vm, tup, ARG(1));
}

static Value stat_result_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, 10);
}

// os.stat：原生 _os 直接返回 stat_result（字段与序列下标/长度均为原生实现；
// prelude 不再导入 _os / 定义 stat_result 形状层）。
static Value os_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value tupv = os_raw_stat(vm, args_base, nargs, Handle<Dict>());
    RootScope scope(vm);
    RootScope::Slot stup = scope.slot(tupv);
    RootScope::Slot k_os = scope.slot(v_ptrv(pyl_str_c(vm, "_os")));
    Value modv;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), (Str *)v_ptr(scope.get(k_os)), &modv) ||
        !(v_is_ptr(modv) && v_ptr(modv)->tt == T_MODULE))
        pyl_error(vm, EXC_RUNTIME, "_os module missing");
    RootScope::Slot smod = scope.slot(modv);
    RootScope::Slot k_sr = scope.slot(v_ptrv(pyl_str_c(vm, "stat_result")));
    Value clsv;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(scope.get(smod)))->globals),
                      (Str *)v_ptr(scope.get(k_sr)), &clsv))
        pyl_error(vm, EXC_RUNTIME, "_os.stat_result missing");
    RootScope::Slot scls = scope.slot(clsv);
    RootScope::Slot k_nt = scope.slot(v_ptrv(pyl_str_c(vm, "__pyl_nt_new")));
    Value ntv;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), (Str *)v_ptr(scope.get(k_nt)), &ntv))
        pyl_error(vm, EXC_RUNTIME, "__pyl_nt_new missing");
    RootScope::Slot snt = scope.slot(ntv);
    Tuple *t = (Tuple *)v_ptr(scope.get(stup));
    Value args[11];
    args[0] = scope.get(scls);
    for (int i = 0; i < 10; i++)
        args[i + 1] = t->items[i];
    return pyl_call(vm, scope.get(snt), args, 11);
}

static Value os_utime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "utime expects str path");
    Str *p = (Str *)v_ptr(ARG(0));
    if (memchr(p->data, '\0', p->len))
        pyl_error(vm, EXC_VALUE, "utime(): embedded null character in path");
#ifdef _WIN32
    struct _utimbuf buf, *bp = nullptr;
#else
    struct utimbuf buf, *bp = nullptr;
#endif
    if (nargs >= 2 && !v_is_none(ARG(1))) {
        // 非 None 的 times 必须是二元组：指针型无效值（如 int/str）此前被静默忽略并改成"当前时间"
        // （审计-11 M12）
        if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TUPLE))
            pyl_error(vm, EXC_TYPE, "utime: times must be (atime, mtime) tuple or None");
        Tuple *t = (Tuple *)v_ptr(ARG(1));
        if (t->len != 2)
            pyl_error(vm, EXC_TYPE, "utime: times must be a 2-tuple");
        double at, mt;
        if (!v_as_double_chk(vm, t->items[0], &at) || !v_as_double_chk(vm, t->items[1], &mt))
            pyl_error(vm, EXC_TYPE, "utime: times must be numbers");
        // 浮点→time_t 越界/NaN 是 UB：先界检（±9.2e18 覆盖 64 位 time_t）
        if (!(at == at) || at < -9.2e18 || at > 9.2e18 || !(mt == mt) || mt < -9.2e18 || mt > 9.2e18)
            pyl_error(vm, EXC_OVERFLOW, "utime: times out of range");
        buf.actime = (time_t)at;
        buf.modtime = (time_t)mt;
        bp = &buf;
    }
#ifdef _WIN32
    if (_wutime(path_wide(p).c_str(), bp) != 0)
#else
    if (utime(path_narrow(p).c_str(), bp) != 0)
#endif
        pyl_os_error(vm, errno, p);
    return VAL_NONE;
}

// ---------------- os 扩容 + os.path（std::filesystem，error_code 重载防异常） ----
namespace fs = std::filesystem;
static Str *arg_str(VM &vm, uint32_t args_base, int i, const char *who) {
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
static std::wstring path_wide(Str *p) { return u8s_to_wide(std::string(p->data, p->len)); }
// wide 结果（listdir 名/getcwd/walk 根）→ UTF-8；失败按 US-ASCII 直落
static std::string wide_result_u8(const std::wstring &w) {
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
static std::string path_narrow(Str *p) { return u8s_to_narrow(std::string(p->data, p->len)); }
static std::string narrow_result_u8(const std::string &s) {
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "mode"), &kv) && !v_is_none(kv)) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "makedirs() got multiple values for argument 'mode'");
            if (!v_as_int64(vm, kv, &mode))
                pyl_error(vm, EXC_TYPE, "makedirs: mode must be int, not %s", pyl_type_name(vm, kv));
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "exist_ok"), &kv)) {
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
static fs::path osp_path(Str *p) {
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

// ---- os.path 热路径小函数（join/basename/dirname/splitext/abspath）：保留原生 ----

#ifdef _WIN32
// 路径段切分，同 ntpath.splitroot（/ 与 \ 都当分隔符）
static void osp_splitroot_win(const char *p, uint32_t n, std::string &drv, std::string &root, std::string &tail) {
    auto issep = [](char c) { return c == '/' || c == '\\'; };
    drv.clear();
    root.clear();
    tail.clear();
    if (n >= 1 && issep(p[0])) {
        if (n >= 2 && issep(p[1])) {
            int index = -1, index2 = -1; // 主机名后的分隔符 / 共享名后的分隔符
            for (uint32_t i = 2; i < n && index < 0; i++)
                if (issep(p[i]))
                    index = (int)i;
            for (uint32_t i = (uint32_t)(index + 1); index >= 0 && i < n && index2 < 0; i++)
                if (issep(p[i]))
                    index2 = (int)i;
            if (index < 0 || index2 < 0) { // "//"、"//host"、"//host/share"：整体是盘符
                drv.assign(p, n);
                return;
            }
            drv.assign(p, (size_t)index2);
            root.assign(p + index2, 1);
            tail.assign(p + index2 + 1, n - (size_t)index2 - 1);
            return;
        }
        root.assign(p, 1); // 有根、无盘符
        tail.assign(p + 1, n - 1);
        return;
    }
    if (n >= 2 && p[1] == ':') {
        drv.assign(p, 2);
        if (n >= 3 && issep(p[2])) {
            root.assign(p + 2, 1);
            tail.assign(p + 3, n - 3);
        } else {
            tail.assign(p + 2, n - 2);
        }
        return;
    }
    tail.assign(p, n);
}
#endif
static Value osp_join(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
#ifdef _WIN32
    std::string drv, root, body;
    auto same_drive = [](const std::string &a, const std::string &b) {
        if (a.size() != b.size())
            return false;
        for (size_t q = 0; q < a.size(); q++)
            if (tolower((unsigned char)a[q]) != tolower((unsigned char)b[q]))
                return false;
        return true;
    };
    for (int i = 0; i < nargs; i++) {
        Str *part = arg_str(vm, args_base, i, "join");
        std::string pd, pr, pt;
        osp_splitroot_win(part->data, part->len, pd, pr, pt);
        if (i == 0) {
            drv = pd;
            root = pr;
            body = pt;
            continue;
        }
        if (!pr.empty()) { // 绝对路径（有根）：根与余部换掉；带盘符或原本无盘符时连盘符一起换
            if (!pd.empty() || drv.empty())
                drv = pd;
            root = pr;
            body = pt;
            continue;
        } else if (!pd.empty() && pd != drv) { // 相对路径但带盘符
            if (!same_drive(pd, drv)) {        // 另一个盘：整段换掉
                drv = pd;
                root = pr;
                body = pt;
                continue;
            }
            drv = pd; // 同一个盘、大小写不同：以本段为准
        }
        if (!body.empty() && body.back() != '\\' && body.back() != '/')
            body += '\\';
        body += pt;
    }
    std::string out = drv; // 余部非空、无根、盘符不以冒号或分隔符结尾（UNC 头）→ 中间补一个分隔符
    if (!body.empty() && root.empty() && !drv.empty() && drv.back() != ':' && drv.back() != '/' && drv.back() != '\\')
        out += '\\';
    out += root;
    out += body;
#else
    std::string body;
    for (int i = 0; i < nargs; i++) {
        Str *part = arg_str(vm, args_base, i, "join");
        std::string piece;
        piece.assign(part->data, part->len);
        if (i == 0) {
            body = piece;
            continue;
        }
        if (!piece.empty() && piece[0] == '/')
            body = piece; // 绝对路径：整段换掉
        else if (body.empty() || body.back() == '/')
            body += piece;
        else
            body += "/" + piece;
    }
    std::string out = body;
#endif
    return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
#ifdef _WIN32
#define OSP_SEPS "/\\"
#else
#define OSP_SEPS "/"
#endif
static inline bool osp_issep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}
// basename/dirname 按 CPython ntpath.split / posixpath.split
static void osp_tail(Str *p, std::string &prefix, std::string &tail) {
#ifdef _WIN32
    std::string drv, root;
    osp_splitroot_win(p->data, p->len, drv, root, tail);
    prefix = drv + root;
#else
    tail.clear();
    if (p->len && p->data[0] == '/') {
        prefix = "/";
        tail.assign(p->data + 1, p->len - 1);
    } else {
        prefix.clear();
        tail.assign(p->data, p->len);
    }
#endif
}
static Value osp_basename(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::string prefix, tail;
    osp_tail(arg_str(vm, args_base, 0, "basename"), prefix, tail);
    size_t i = tail.find_last_of(OSP_SEPS);
    std::string out = i == std::string::npos ? tail : tail.substr(i + 1);
    return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
static Value osp_dirname(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::string prefix, tail;
    osp_tail(arg_str(vm, args_base, 0, "dirname"), prefix, tail);
    size_t i = tail.find_last_of(OSP_SEPS);
    std::string head = i == std::string::npos ? std::string() : tail.substr(0, i);
    while (!head.empty() && osp_issep(head.back()))
        head.pop_back();
    std::string out = prefix + head;
    return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
static Value osp_splitext(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    Str *p = arg_str(vm, args_base, 0, "splitext");
    // 文件名内最后一个 '.'；名首到点之间若全是点（".bashrc"、".."）不算扩展名
    size_t sep = p->len;
    while (sep > 0 && !osp_issep(p->data[sep - 1]))
        sep--;
    size_t dot = p->len;
    while (dot > sep && p->data[dot - 1] != '.')
        dot--;
    bool has_ext = false; // 点之前（文件名内）有非点字符才算扩展名
    for (size_t i = sep; dot > sep && i < dot - 1; i++)
        if (p->data[i] != '.') {
            has_ext = true;
            break;
        }
    Value items[2];
    if (!has_ext) {
        items[0] = v_ptrv(p);
        items[1] = v_ptrv(pyl_str_c(vm, ""));
    } else {
        items[0] = v_ptrv(pyl_str_new(vm, p->data, (uint32_t)(dot - 1), false));
        items[1] = v_ptrv(pyl_str_new(vm, p->data + dot - 1, p->len - (uint32_t)(dot - 1), false));
    }
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}

static Value osp_abspath(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::error_code ec;
    Str *in = arg_str(vm, args_base, 0, "abspath");
    fs::path p = fs::absolute(osp_path(in->len ? in : pyl_str_c(vm, ".")), ec).lexically_normal();
#ifdef _WIN32
    std::string s = wide_result_u8(p.wstring());
    // CPython ntpath.abspath 输出反斜杠：lexically_normal 产出的 '/' 统一改写
    for (auto &ch : s)
        if (ch == '/')
            ch = '\\';
    // 去尾分隔符到根为止（CPython：abspath("x/") 得 "...\\x"；根 "D:\\"、"\\"、UNC 头 "\\\\host\\share\\"
    // 保留）。rootlen = 根长度
    size_t rootlen = 0;
    if (s.size() >= 2 && s[1] == ':')
        rootlen = (s.size() >= 3 && s[2] == '\\') ? 3 : 2;
    else if (s.size() >= 2 && s[0] == '\\' && s[1] == '\\') {
        rootlen = 2;
        int n = 0;
        for (size_t k = 2; k < s.size() && n < 2; k++)
            if (s[k] == '\\') {
                n++;
                rootlen = k + 1;
            }
    } else if (!s.empty() && s[0] == '\\')
        rootlen = 1;
    while (s.size() > rootlen && s.back() == '\\')
        s.pop_back();
#else
    std::string s = narrow_result_u8(p.string());
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
#endif
    return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}

static Value osp_getsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::error_code ec;
    uintmax_t sz = fs::file_size(osp_path(arg_str(vm, args_base, 0, "getsize")), ec);
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), arg_str(vm, args_base, 0, "getsize"));
    return pyl_int(vm, (int64_t)sz);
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
                dict_set_str(vm, ::pyl::root_arg(vm, d), k, v_ptrv(v));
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
            dict_set_str(vm, ::pyl::root_arg(vm, d), k, v_ptrv(v));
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
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "sep"), sep);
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
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "F_OK"), pyl_int(vm, 0));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "X_OK"), pyl_int(vm, 1));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "W_OK"), pyl_int(vm, 2));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "R_OK"), pyl_int(vm, 4));
    }
    stdlib_mod_fn(vm, os, "getpid", os_getpid);
    stdlib_mod_fn(vm, os, "islink", os_islink);
    stdlib_mod_fn(vm, os, "chdir", os_chdir);
    {
        // stat_result 原生类：_fields 供 __pyl_nt_new 建实例，__getitem__/__len__ 原生实现。
        Value cc;
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc)) {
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
            dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "_fields"), scope.get(sfields));
            pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, d), "__getitem__", stat_result_getitem);
            pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, d), "__len__", stat_result_len);
            Value args[3] = {scope.get(sname), scope.get(sbases), scope.get(sdict)};
            Value cls = pyl_call(vm, scope.get(scc), args, 3);
            RootScope::Slot scls = scope.slot(cls);
            dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "stat_result"), scope.get(scls));
        }
    }
    stdlib_mod_fn(vm, os, "_os_stat", os_raw_stat);
    stdlib_mod_fn(vm, os, "stat", os_stat);
    stdlib_mod_fn(vm, os, "utime", os_utime);
    {
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_SET"), pyl_int(vm, 0));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_CUR"), pyl_int(vm, 1));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_END"), pyl_int(vm, 2));
#ifdef _WIN32
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDONLY"), pyl_int(vm, _O_RDONLY));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_WRONLY"), pyl_int(vm, _O_WRONLY));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDWR"), pyl_int(vm, _O_RDWR));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_APPEND"), pyl_int(vm, _O_APPEND));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_CREAT"), pyl_int(vm, _O_CREAT));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TRUNC"), pyl_int(vm, _O_TRUNC));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_EXCL"), pyl_int(vm, _O_EXCL));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_BINARY"), pyl_int(vm, _O_BINARY));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TEXT"), pyl_int(vm, _O_TEXT));
#else
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDONLY"), pyl_int(vm, O_RDONLY));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_WRONLY"), pyl_int(vm, O_WRONLY));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDWR"), pyl_int(vm, O_RDWR));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_APPEND"), pyl_int(vm, O_APPEND));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_CREAT"), pyl_int(vm, O_CREAT));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TRUNC"), pyl_int(vm, O_TRUNC));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_EXCL"), pyl_int(vm, O_EXCL));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_BINARY"), pyl_int(vm, 0));
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TEXT"), pyl_int(vm, 0));
#endif
    }
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "environ"), v_ptrv(make_environ(vm)));
#ifdef _WIN32
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "name"), v_ptrv(pyl_str_new(vm, "nt", 2, true)));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ";", 1, true)));
#else
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "name"),
                 v_ptrv(pyl_str_new(vm, "posix", 5, true)));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ":", 1, true)));
#endif
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "curdir"), v_ptrv(pyl_str_new(vm, ".", 1, true)));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pardir"), v_ptrv(pyl_str_new(vm, "..", 2, true)));
    { // os.path：Module 子对象（挂 os 模块 globals）
        Module *osp = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        // 不经 new_module（不进 modules 注册）：挂进 os->globals 之前只有分配（mod_fn 登记全是不重入的构造）——不是 GC
        // 点，无需挂根
        osp->name = nullptr;
        osp->globals = nullptr;
        osp->name = pyl_str_c(vm, "_os.path");
        osp->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)osp, v_ptrv(osp->globals)); // 清扫期 Module 出生即 OLD
        dict_set_str(vm, ::pyl::root_arg(vm, osp->globals), pyl_str_c(vm, "__name__"), v_ptrv(osp->name));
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
        dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "path"), v_ptrv(osp));
    }

    // subprocess 底座入 builtins
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "__sub_spawn", sub_spawn);
}

} // namespace pyl
