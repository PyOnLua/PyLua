// stdlib_subprocess.cpp — 进程执行底座与 _subprocess 原生接口
#include "stdlib_os_internal.h"

namespace pyl {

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

Value pyl_spawn_run(VM &vm, Str *cmd, int64_t mode, Str *enc = nullptr, Str *errs = nullptr,
                           const SpawnEnv *env = nullptr);

Value os_system(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value sub_spawn(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value pyl_spawn_run(VM &vm, Str *cmd, int64_t mode, Str *enc, Str *errs, const SpawnEnv *env) {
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
Value pyl_spawn_run(VM &vm, Str *, int64_t, Str *, Str *, const SpawnEnv *) {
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
Value pyl_spawn_run(VM &vm, Str *cmd, int64_t mode, Str *enc, Str *errs, const SpawnEnv *env) {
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
// 路径边界层由 stdlib_os_internal.h 声明
Value os_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value os_chdir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value os_raw_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value stat_result_getitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value stat_result_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, 10);
}

// os.stat：原生 _os 直接返回 stat_result（字段与序列下标/长度均为原生实现；
// prelude 不再导入 _os / 定义 stat_result 形状层）。
Value os_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value tupv = os_raw_stat(vm, args_base, nargs, Handle<Dict>());
    RootScope scope(vm);
    RootScope::Slot stup = scope.slot(tupv);
    RootScope::Slot k_os = scope.slot(v_ptrv(pyl_str_c(vm, "_os")));
    Value modv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), (Str *)v_ptr(scope.get(k_os)), &modv) ||
        !(v_is_ptr(modv) && v_ptr(modv)->tt == T_MODULE))
        pyl_error(vm, EXC_RUNTIME, "_os module missing");
    RootScope::Slot smod = scope.slot(modv);
    RootScope::Slot k_sr = scope.slot(v_ptrv(pyl_str_c(vm, "stat_result")));
    Value clsv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(scope.get(smod)))->globals),
                      (Str *)v_ptr(scope.get(k_sr)), &clsv))
        pyl_error(vm, EXC_RUNTIME, "_os.stat_result missing");
    RootScope::Slot scls = scope.slot(clsv);
    RootScope::Slot k_nt = scope.slot(v_ptrv(pyl_str_c(vm, "__pyl_nt_new")));
    Value ntv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), (Str *)v_ptr(scope.get(k_nt)), &ntv))
        pyl_error(vm, EXC_RUNTIME, "__pyl_nt_new missing");
    RootScope::Slot snt = scope.slot(ntv);
    Tuple *t = (Tuple *)v_ptr(scope.get(stup));
    Value args[11];
    args[0] = scope.get(scls);
    for (int i = 0; i < 10; i++)
        args[i + 1] = t->items[i];
    return pyl_call(vm, scope.get(snt), args, 11);
}

Value os_utime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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


} // namespace pyl
