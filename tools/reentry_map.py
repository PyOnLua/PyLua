#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""reentry_map.py — 重入分类器：判定内核函数是否可能重入（跑用户脚本代码）。

原理：调用图可达性。根=真正执行脚本的入口（pyl_call*/pyl_pcall/pyl_resume/
pylV_execute/->fn(/宿主回调/插件入口）；闭包=调用了闭包内函数的也进闭包。
默认封闭（误差只会少标不会错标）：解析不到的名字、间接调用、未知宏 → 算会重入。
条件重入（dict_get/dict_set/set_has… 只有实例键才跑 __hash__/__eq__）：调用点键实参
显然是 str/int 时不计这条边——否则 gc_alloc 会经 pyl_throw→exc_link→dict_set 进闭包。
同名函数合并：任一同名定义会重入则全部算会重入。

用法：
  python tools/reentry_map.py                 报告 + 校验（标记过期/交叉校验失败则退出 1）
  python tools/reentry_map.py --unresolved    另列未解析名字（维护白名单用）
  python tools/reentry_map.py --suggest       列出未标注的候选（--scope all|external）
  python tools/reentry_map.py --apply         机械插入 // notneedpin（--scope all|external）
  python tools/reentry_map.py --why 名字…     打印指定函数的判定与原因
  python tools/reentry_map.py --dump-marked   输出带标记函数（动态核验生成区间表用）：
                                               每行 文件\t名行\t尾行\t名字（析构带 ~）

标记 `// notneedpin` 写在函数定义行行尾（定义行已有注释时放上一行）。trav_check R13
调用本模块的 check_marks()：标记过期/孤立标记/REENTRY_CALLS 交叉校验。
"""
import argparse
import bisect
import re
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FILES = []
for d in ("src/core", "src/runtime", "src/vm"):
    FILES += sorted((ROOT / d).glob("*.cpp")) + sorted((ROOT / d).glob("*.h"))
FILES.append(ROOT / "src/pyl.h")
MARK = "notneedpin"
NOSTR = "nostr:"   # R15 豁免注记：`// nostr: 理由`


def tag_on(line):
    """该行是否带标记：`//` 之后的注释内容恰为 notneedpin（行尾标记或独立注释行）。
    注释/字符串里只是'提到'这个词（如 notneedpin_audit.py、"`// notneedpin` 标记的函数"）
    不算——否则 R13 孤立标记会把说明文字误报。"""
    i = line.find("//")
    return i >= 0 and line[i + 2:].strip() == MARK


ROOT_PATTERNS = [
    re.compile(r"\bpyl_call\w*\s*\("), re.compile(r"\bpyl_pcall\s*\("),
    re.compile(r"\bpyl_resume\s*\("), re.compile(r"\bpylV_execute\s*\("),
    re.compile(r"->\s*fn\s*\("), re.compile(r"\bext_trampoline\b"),
    re.compile(r"hooks->\s*(?!free\b|type_name\b)\w+\s*\("),
    re.compile(r"\bapi->\w+\s*\("), re.compile(r"\(\s*\*\s*[A-Za-z_]\w*\s*\)\s*\("),
]
KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "alignof", "defined",
            "catch", "assert", "throw", "case", "decltype", "new", "delete"}
CALL_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
SPECIAL_RE = re.compile(r"[{};]")
CTRL_RE = re.compile(r"^\s*(if|for|while|switch|else|do|try|catch)\b")
QUAL_RE = re.compile(r"\b(const|noexcept|override|final)\s*$")
TRAIL_RE = re.compile(r"\)\s*->\s*[^>]+\s*$")

# 外部白名单：定义在 src 之外（libc/std/系统 API/第三方库），不可能跑脚本
EXTERNAL_PREFIX = ("yyjson_", "mz_", "tinfl_", "tdefl_", "mpd_", "mpd", "ffi_", "MPIR_")
EXTERNAL = set("""
memcpy memset memmove memcmp strlen strcmp strncmp strcpy strncpy snprintf vsnprintf
sprintf fprintf printf fputs fgets fopen fclose fread fwrite fseek ftell fflush ferror feof
free malloc calloc realloc abort qsort bsearch strchr strrchr strstr strtol strtoll strtoul
strtoull strtod atoi atol atof isdigit isalpha isalnum isspace isupper islower isxdigit
ispunct isprint toupper tolower abs labs llabs fabs floor ceil sqrt pow fmod frexp ldexp
modf sin cos tan log log10 exp round trunc cbrt fmin fmax fma nan copysign getenv setenv
putenv system exit strerror time clock localtime gmtime mktime strftime rand srand
localtime_s gmtime_s localtime_r gmtime_r
_rwrite _write _snprintf _vsnprintf _fileno _setmode _dup _dup2 _close _read _open _get_osfhandle
_getch _isatty _unlink _putenv _stricmp _strnicmp _snprintf_s sscanf
WideCharToMultiByte MultiByteToWideChar GetModuleHandle GetProcAddress LoadLibrary FreeLibrary
GetLastError FormatMessage GetCommandLine GetEnvironmentVariable SetEnvironmentVariable
GetCurrentProcessId GetCurrentThreadId GetSystemTimeAsFileTime QueryPerformanceCounter
GetTickCount GetTickCount64 QueryPerformanceFrequency CreateFile ReadFile WriteFile CloseHandle GetFileType GetConsoleMode
SetConsoleMode CreateThread WaitForSingleObject ReleaseMutex CreateMutex EnterCriticalSection
InitializeCriticalSection DeleteCriticalSection LeaveCriticalSection SetEvent CreateEvent
ResetMessageQueue VirtualQuery VirtualProtect GetLastError Sleep SwitchToThread TryAcquireSRWLockExclusive
ReleaseSRWLockExclusive AcquireSRWLockExclusive InitializeSRWLock TlsAlloc TlsGetValue TlsSetValue
FlsAlloc FlsGetValue FlsSetValue CreateIoCompletionPort GetQueuedCompletionStatus
PostQueuedCompletionStatus GetQueuedCompletionStatusEx CancelIoEx CancelIo WSAStartup WSACleanup
socket closesocket shutdown getsockopt setsockopt ioctlsocket getsockname getpeername inet_ntop
inet_pton htons ntohs htonl ntohl getaddrinfo freeaddrinfo bind connect listen accept recv send
recvfrom sendto select poll WSAGetLastError WSASetLastError WSAGetLastError
pthread_create pthread_join pthread_mutex_init pthread_mutex_lock pthread_mutex_unlock
pthread_mutex_destroy pthread_cond_init pthread_cond_wait pthread_cond_signal pthread_cond_broadcast
pthread_cond_destroy pthread_cond_timedwait pthread_self pthread_setspecific pthread_getspecific
pthread_key_create epoll_create epoll_create1 epoll_ctl epoll_wait kqueue kevent eventfd
pipe read write close open fopen64 lseek fsync fstat stat ftruncate unlink rename mkdir rmdir
opendir readdir closedir realpath getcwd chdir getpid kill signal sigaction dlopen dlerror dlclose
mmap munmap mprotect clock_gettime nanosleep usleep gettimeofday sysconf
strdup strndup basename dirname isblank toascii iscntrl isgraph wprintf swprintf vswprintf
wcscpy wcslen wcscmp wcscpy_s mbstowcs wcstombs
atof atoi llabs imaxabs div ldiv
max min imin imax
""".split())
EXTERNAL_METHODS = set("""
push_back pop_back size empty clear reserve resize append assign find rfind substr c_str data
begin end cbegin cend erase insert emplace emplace_back at back front length compare starts_with
ends_with capacity shrink_to_fit release reset get count contains top pop push front back
""".split())

# 第二批（首轮未解析名单逐个裁决，2026-11-24）：std 容器/文件系统/线程、语言内建、
# 类型构造、编译器目录的入口（src/compiler 不跑脚本）、系统 API
EXTERNAL_MORE = set("""
alloc_fn string wstring to_string move sort now notify_all wait wait_until milliseconds
is_regular_file is_directory exists readlink last_write_time file_size create_directories
create_directory current_path is_symlink absolute lexically_normal filename remove swap
store load join detach joinable thread increment replace first pop_front push_front
find_last_of find_first_not_of full quiet_NaN time_since_epoch
setjmp longjmp va_start va_end alloca __builtin_bit_cast void int
pyl_compile pyl_deserialize_buf pyl_serialize
fcntl iconv_open iconv iconv_close EV_SET MAKEWORD WSAIoctl WSARecv WSASend FD_ZERO FD_ISSET FD_SET
fgetc memchr strncasecmp atan2 utime fileno fdopen _wfopen _wopen _wfdopen _chsize_s _wgetenv
IsDBCSLeadByteEx GetACP nl_langinfo LoadLibraryW dlsym SetFilePointer CreateFileW GetStdHandle
DeleteFileW CreateProcessW GetExitCodeProcess GetTempPathW GetTempFileNameW fork _exit waitpid
WIFEXITED WTERMSIG WIFSIGNALED WEXITSTATUS dup2 execl readfd _wremove _wchdir _wstat64 _wutime
unsafe_yyjson_get_next wcschr FreeEnvironmentStringsW GetEnvironmentStringsW
ChanImpl AioState ThreadImpl ZipState RNode RParser REmitter RegexProg ProfState
""".split())
LAMBDA_DEF_RE = r"(?:\bauto\s+|\b[{,;(]\s*)%s\s*=\s*\[[^\]]*\]\s*\("
# 条件重入函数：键是 str/int 时不跑用户代码，只有实例键才走 __hash__/__eq__。
# 值=键实参在调用实参里的下标。调用点键实参"显然为 str/int"则不算重入边（见 evident_key）。
# 2026-11-25：另有整函数不重入的字符串键变体 dict_get_str/dict_set_str/dict_del_str/
# dict_find_index_str/set_has_str/set_add_str（不在此表——它们不在闭包内）
CONDITIONAL_KEY = {"dict_get": 2, "dict_set": 2, "dict_del": 2, "dict_find_index": 2,
                   "set_has": 1, "set_add": 1}
STR_CALL_RE = re.compile(r"^v_ptrv\(\s*pyl_(?:str_c|str_new|str_fmt|str_raw|str_value)\s*\(")
INT_ARG_RE = re.compile(r"^(?:v_int48|pyl_int)\s*\(")


def split_args(bt, open_idx):
    """bt[open_idx]=='(' → 顶层实参文本列表（到匹配的 ')' 为止）。"""
    depth, cur, args, i = 0, [], [], open_idx
    while i < len(bt):
        c = bt[i]
        if c == "(":
            depth += 1
            if depth > 1:
                cur.append(c)
        elif c == ")":
            depth -= 1
            if depth == 0:
                break
            cur.append(c)
        elif c == "," and depth == 1:
            args.append("".join(cur))
            cur = []
        elif depth >= 1:
            cur.append(c)
        i += 1
    args.append("".join(cur))
    return args


def evident_key(expr, str_vars):
    e = expr.strip()
    if STR_CALL_RE.match(e) or INT_ARG_RE.match(e) or e in str_vars:
        return True
    m = re.match(r"^v_ptrv\(\s*([A-Za-z_]\w*)\s*\)$", e)
    return bool(m and m.group(1) in str_vars)


def evident_str(expr, str_vars):
    """键实参显然是字符串（不含整数）——R15：该用 _str 变体。"""
    e = expr.strip()
    if INT_ARG_RE.match(e):
        return False
    return evident_key(e, str_vars)


def check_str_sites():
    """R15（供 trav_check 调用）：通用 dict_get/set/del/find_index、set_has/add 的键实参
    显然是 Str* 却没用 _str 变体——返回问题清单，空=通过。豁免行内 `// nostr: 理由`。
    只认"显然"的形态（字符串构造调用、Str* 局部的 v_ptrv 包裹）；看不出类型的不报"""
    funcs, _re_names = analyze()
    probs = []
    for f in funcs:
        for ln, c in f["strsites"]:
            if ln < len(f["raw"]) and NOSTR in f["raw"][ln]:
                continue
            probs.append(f"[R15 字符串键未用变体] {_rel(f['path'])}:{ln + 1} `{c}(...)` 的键显然是"
                         f" Str*——改用 `{c}_str`（不跑用户代码，可标 notneedpin）；"
                         f"确需通用路径则行内 `// nostr: 理由`")
    return probs


def str_typed_names(bt):
    """函数体内的 str 型名字：`Str* name` 声明 + 由字符串构造赋值且未再改写的 Value 局部。"""
    names = set(re.findall(r"\bStr\s*\*\s*([A-Za-z_]\w*)\s*=", bt))
    for m in re.finditer(r"\bValue\s+([A-Za-z_]\w*)\s*=\s*(v_ptrv\([^;]*\))\s*;", bt):
        nm = m.group(1)
        if evident_key(m.group(2), names) and not re.search(rf"\b{nm}\s*=[^=]", bt[m.end():]):
            names.add(nm)
    return names


def strip_code(raw):
    """去注释/字符串内容/预处理行（保留换行与列位置）。"""
    if isinstance(raw, list):
        raw = "\n".join(raw)
    out, in_block, pp_cont = [], False, False
    for line in raw.split("\n"):
        if pp_cont or line.lstrip().startswith("#"):
            out.append(" " * len(line))
            pp_cont = line.rstrip().endswith("\\")
            continue
        res, i, n, in_str = [], 0, len(line), None
        while i < n:
            c = line[i]
            if in_block:
                if c == "*" and i + 1 < n and line[i + 1] == "/":
                    in_block, res, i = False, res + ["  "], i + 2
                else:
                    res, i = res + [" "], i + 1
                continue
            if in_str:
                if c == "\\":
                    res, i = res + ["  "], i + 2
                    continue
                res.append(" ")
                if c == in_str:
                    in_str = None
                i += 1
                continue
            if c == "/" and i + 1 < n and line[i + 1] == "/":
                res += [" "] * (n - i)
                break
            if c == "/" and i + 1 < n and line[i + 1] == "*":
                in_block, res, i = True, res + ["  "], i + 2
                continue
            # GCC/MSVC 属性不是调用（`__attribute__((noinline))` 形似 `name(`）——整段剥掉
            if line.startswith("__attribute__", i) or line.startswith("__declspec", i):
                j = i + (13 if line.startswith("__attribute__", i) else 9)
                res += [" "] * (j - i)
                while j < n and line[j] in " \t":
                    res.append(" ")
                    j += 1
                if j < n and line[j] == "(":
                    depth = 0
                    while j < n:
                        if line[j] == "(":
                            depth += 1
                        elif line[j] == ")":
                            depth -= 1
                            if depth == 0:
                                j += 1
                                res.append(" ")
                                break
                        res.append(" ")
                        j += 1
                i = j
                continue
            if c in "\"'":
                in_str, res, i = c, res + [c], i + 1
                continue
            res.append(c)
            i += 1
        out.append("".join(res))
    return out


def collect_macros(raw_lines):
    """#define NAME body → 宏体里的调用名（函数式与对象式一并收，参数不展开）。"""
    macros, i = {}, 0
    while i < len(raw_lines):
        m = re.match(r"\s*#\s*define\s+([A-Za-z_]\w*)(\([^)]*\))?\s*(.*)$", raw_lines[i])
        if not m:
            i += 1
            continue
        body = m.group(3)
        while body.rstrip().endswith("\\") and i + 1 < len(raw_lines):
            body = body.rstrip()[:-1] + " " + raw_lines[i + 1]
            i += 1
        cleaned = "".join(strip_code([body]))
        names = [c for c in CALL_RE.findall(cleaned) if c != m.group(1) and c not in KEYWORDS]
        macros[m.group(1)] = names
        i += 1
    return macros


def top_level_has_assign(h):
    depth = 0
    for k, c in enumerate(h):
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        elif c == "=" and depth == 0:
            if h[k - 1] not in "=<!>" and h[k + 1:k + 2] != "=":
                return True
    return False


def func_info(h):
    """函数头（含结尾 '{'）→ (name, name_offset_in_h, is_static) 或 None。"""
    body = h[:-1].rstrip()
    m = TRAIL_RE.search(body)
    if m:
        body = body[:m.start() + 1]
    while True:
        m = QUAL_RE.search(body)
        if not m:
            break
        body = body[:m.start()].rstrip()
    if not body.endswith(")"):
        return None
    depth = 0
    for k in range(len(body) - 1, -1, -1):
        if body[k] == ")":
            depth += 1
        elif body[k] == "(":
            depth -= 1
            if depth == 0:
                nm = re.search(r"([A-Za-z_]\w*)\s*$", body[:k])
                if not nm:
                    return None
                name = nm.group(1)
                if name in ("if", "for", "while", "switch", "catch", "return", "sizeof", "defined"):
                    return None
                is_static = re.search(r"\bstatic\b", body[:nm.start()]) is not None
                return name, nm.start(), is_static
    return None


def classify(h, parent):
    if parent == "function":
        return "inner"
    s = h.lstrip()
    if s.startswith("namespace"):
        return "namespace"
    if s.startswith("extern"):
        return "extern"
    if re.match(r"(class|struct|union|enum)\b", s):
        return "type"
    if re.search(r"\]\s*\(", h):
        return "other"   # lambda
    if CTRL_RE.match(h):
        return "other"
    if top_level_has_assign(h):
        return "other"
    return "function" if func_info(h) else "other"


def parse_functions(path, code, raw):
    line_off, off = [], 0
    for ln in code:
        line_off.append(off)
        off += len(ln) + 1
    text = "\n".join(code)
    funcs, stack, cur, cur_start = [], [], "", 0

    def flush_header(h, li):
        nonlocal cur, cur_start
        kind = classify(h, stack[-1][0] if stack else None)
        entry = [kind, li, h]
        if kind == "function":
            fi = func_info(h)
            if fi:
                nm, n_off, is_static = fi
                name_line = cur_start + h[:n_off].count("\n")
                entry += [nm, name_line, is_static]
        stack.append(entry)
        cur, cur_start = "", li

    for li, line in enumerate(code):
        pos = 0
        while pos <= len(line):
            m = SPECIAL_RE.search(line, pos)
            if not m:
                cur += line[pos:]
                break
            cur += line[pos:m.end()]
            c = m.group()
            if c == "{":
                flush_header(cur, li)
            elif c == "}":
                if stack:
                    e = stack.pop()
                    if e[0] == "function" and len(e) > 3:
                        funcs.append({"name": e[3], "line": e[4], "end": li, "static": e[5],
                                      "open": e[1], "header": e[2], "path": path})
                cur, cur_start = "", li
            else:
                cur, cur_start = "", li
            pos = m.end()
        cur += "\n"
    return funcs, text, line_off


def body_text(f, text, line_off):
    """函数体文本：从签名行到结束行（含嵌套块；不含签名之前的 template 行等）。"""
    a = line_off[f["line"]]
    b = line_off[f["end"]] + len(text.split("\n")[f["end"]])
    return text[a:b]


def expand(name, macros, depth=0, seen=None):
    if name in macros and depth < 4:
        seen = seen or set()
        if name in seen:
            return []
        seen.add(name)
        out = []
        for c in macros[name]:
            out += expand(c, macros, depth + 1, seen)
        return out
    return [name]


def analyze(extra_allow=()):
    macros, funcs, texts = {}, [], {}
    for p in FILES:
        raw_lines = p.read_text(encoding="utf-8", errors="replace").split("\n")
        macros.update(collect_macros(raw_lines))
    for p in FILES:
        raw = p.read_text(encoding="utf-8", errors="replace")
        raw_lines = raw.split("\n")
        code = strip_code(raw)
        fs, text, line_off = parse_functions(str(p), code, raw_lines)
        for f in fs:
            f["raw"] = raw_lines
        funcs += fs
        texts[str(p)] = (text, line_off)
    names = set(f["name"] for f in funcs)
    allow = EXTERNAL | EXTERNAL_MORE | set(extra_allow)
    for f in funcs:
        text, line_off = texts[f["path"]]
        bt = body_text(f, text, line_off)
        f["root"] = any(rx.search(bt) for rx in ROOT_PATTERNS)
        callees, unres = set(), set()
        # 守卫变量构造（`Rooted<T*> x(vm, o);`）形似调用：映射到构造期真正执行的函数
        #——IterGuard 构造即 pyl_getiter（可跑 __iter__，重入）；其余仅 gc_pin/登记链
        #（RootScope 构造只记水位、不取栈；gc_pin 是它进入闭包后的首个真实调用）
        for gtype, real in (("Rooted", "gc_pin"), ("PinGuard", "gc_pin"),
                            ("IterGuard", "pyl_getiter"), ("SbGuard", "pyl_sb_register"),
                            ("RootScope", "gc_pin")):
            gm = re.compile(r"\b%s(?:<[^<>]*>)?\s+[A-Za-z_]\w*\s*\(" % gtype)
            if gm.search(bt):
                callees.add(real)
                bt = gm.sub(" ", bt)
        svars = str_typed_names(bt)
        # 调用点行号（0 基文件行）：pin 活窗分析（analyze_pins）要按行判危险调用
        nl = [i for i, ch in enumerate(bt) if ch == "\n"]
        calls = []
        strsites = []
        for m in CALL_RE.finditer(bt):
            c = m.group(1)
            ln = f["line"] + bisect.bisect_right(nl, m.start() - 1)
            if c == f["name"]:
                # 直接递归：闭包计算无需记（自身是否重入已由根/其它调用边决定），但 pin
                # 活窗分析必须把它当作危险行——重入函数里的自调用同样是重入点
                calls.append((ln, c if c in names else "?"))
                continue
            if c in KEYWORDS:
                continue
            # 条件重入族：键实参显然为 str/int → 该调用点不是重入边
            if c in CONDITIONAL_KEY and c in names:
                args = split_args(bt, m.end() - 1)
                ki = CONDITIONAL_KEY[c]
                if len(args) > ki and evident_key(args[ki], svars):
                    ln = f["line"] + bisect.bisect_right(nl, m.start() - 1)
                    # 键显然是字符串却没用 _str 变体 → R15 候选（整数键不在其列）
                    if evident_str(args[ki], svars):
                        strsites.append((ln, c))
                    continue
            for e in expand(c, macros):
                if e in names:
                    callees.add(e)
                    calls.append((f["line"] + bisect.bisect_right(nl, m.start() - 1), e))
                elif e in allow or e in EXTERNAL_METHODS or e.startswith(EXTERNAL_PREFIX):
                    continue
                elif re.search(LAMBDA_DEF_RE % re.escape(e), bt):
                    # 本函数内定义的局部 lambda：其函数体已含在 bt 内（闭包计算无需这条边），
                    # 但对 pin 活窗而言这是一次可能跑用户代码的调用——保守记为危险行
                    calls.append((f["line"] + bisect.bisect_right(nl, m.start() - 1), "?"))
                    continue
                else:
                    unres.add(e)
                    calls.append((f["line"] + bisect.bisect_right(nl, m.start() - 1), "?"))
        f["callees"], f["unres"], f["calls"] = callees, unres, calls
        f["strsites"] = strsites
        rl = f["raw"]
        marked = tag_on(rl[f["line"]])
        if not marked and f["line"] > 0:
            marked = rl[f["line"] - 1].strip().startswith("//") and tag_on(rl[f["line"] - 1])
        f["marked"] = marked
    re_names, changed = set(), True
    for f in funcs:
        f["re"], f["cause"] = False, None
    while changed:
        changed = False
        for f in funcs:
            if f["re"]:
                continue
            cause = None
            if f["root"]:
                cause = "root"
            elif f["unres"]:
                cause = "unres:" + ",".join(sorted(f["unres"])[:3])
            else:
                hit = sorted(c for c in f["callees"] if c in re_names)
                if hit:
                    cause = "callee:" + hit[0]
            if cause:
                f["re"], f["cause"] = True, cause
                re_names.add(f["name"])
                changed = True
    # 同名合并：任一同名函数会重入 → 全部算会重入（保守）
    for f in funcs:
        if not f["re"] and f["name"] in re_names:
            f["re"], f["cause"] = True, "same-name"
    analyze.texts = texts  # 去注释代码（analyze_pins 按行用）
    return funcs, re_names


# ---- pin 活窗分析（2026-11-25：存量冗余 pin 清理 + trav_check R14）----
# 判据（内存管理 §5.3）：pin 活窗内没有任何 GC 点即冗余。GC 点＝重入闭包内的调用
#（gc_check/gc_full 等安全点经 drain 到 pyl_pcall，本就在闭包内）或解析不到的名字。
# 只判"文本上闭合"的窗口：手工配对（pin 行 → 同变量的下一个 unpin 行）、Rooted /
# PinGuard（声明行 → 所在作用域末行）。窗口跨 VM_CASE/case 边界、找不到配对、帧级
# 水位（gc_pin_frame）一律不判，列给人工——误差方向只会是多留，不会错删。
PIN_PAIR_RE = re.compile(
    r"\b([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*=\s*"
    r"(?:[A-Za-z_]\w*(?:\([^()]*\))?\s*\?\s*)?"  # 门控形态：`v_is_ptr(x) ? gc_pin(..) : 0`
    r"gc_pin\s*\(\s*vm\s*,")
UNPIN_RE = re.compile(r"\bgc_unpin\s*\(\s*vm\s*,\s*([A-Za-z_]\w*)")
BARE_PIN_RE = re.compile(r"\bgc_pin\s*\(\s*vm\s*,")  # 无句柄形态（配 PIN_PAIR_RE 排除带句柄的）
# 守卫/作用域根的构造（声明行 → 所在作用域末行为窗口；RootScope 2026-11-25 去句柄化轮）
GUARD_RE = re.compile(r"\b(Rooted<[^<>]*>|PinGuard|RootScope)\s+([A-Za-z_]\w*)\s*\(")
BRANCH_RE = re.compile(r"\bVM_CASE\s*\(|^\s*(?:case\b|default:)")
FRAME_RE = re.compile(r"\bgc_(?:un)?pin_frame\s*\(")
KEEPIN = "keepin:"


def _rel(p):
    return str(Path(p).relative_to(ROOT)).replace("\\", "/")


def analyze_pins():
    """逐 pin 判定。返回 (sites, manual)：每个 site 是 dict：
    path,line(0 基),func,form(pair|guard),var,kind(redundant|needed),why,haz(危险调用描述)。
    manual＝不判的行（帧级水位 / 窗口不闭合 / 跨分支 / 不在已解析函数内）。"""
    funcs, re_names = analyze()
    code = {p: t.split("\n") for p, (t, _lo) in analyze.texts.items()}
    sites, manual, covered = [], [], {p: set() for p in code}
    for f in funcs:
        if f["name"] == "VM_CASE":
            continue  # 调度循环指令体被切成嵌套块：由外层 pylV_execute 统一覆盖（免重复计数）
        if f["name"] in ("gc_pin_frame", "gc_unpin_frame"):
            continue  # 帧级 pin 的定义本身
        lines = code[f["path"]]
        raw = f["raw"]
        a, b = f["line"], f["end"]
        haz = {}
        for ln, nm in f["calls"]:
            if nm == "?" or nm in re_names:
                haz.setdefault(ln, set()).add(nm)
        depth, d = [], 0
        for i in range(a, b + 1):
            depth.append(d)
            d += lines[i].count("{") - lines[i].count("}")
        delta = lambda i: lines[i].count("{") - lines[i].count("}")
        inside = lambda i: a <= i <= b
        cross = lambda lo, hi: any(BRANCH_RE.search(lines[k]) for k in range(lo + 1, hi))

        def scope_end(i):
            """i 行所处花括号作用域的末行（深度首次降回声明行深度之下）。同名局部变量
            （调度循环各指令体都有自己的 `pin`）只有按作用域数才不串。"""
            d0 = depth[i - a]
            return next((k for k in range(i, b + 1) if depth[k - a] + delta(k) < d0), b)

        def other_use(var, i=None, m2=None):
            """句柄在其作用域内的使用超出"声明一次 + 窗口内 unpin"即为另有用途。
            无 i/m2（函数级判据路径）时只数总次数是否恰为 1 次声明。"""
            ve = re.escape(var)
            se = scope_end(i) if i is not None else b
            uses = sum(len(re.findall(rf"\b{ve}\b", lines[k]))
                       for k in range(i if i is not None else a, se + 1))
            exp = 1
            if m2 is not None and "gc_unpin_frame(" not in lines[m2]:  # 帧尾回收：窗内无显式 unpin
                for k in range(i, m2 + 1):
                    exp += sum(1 for u in UNPIN_RE.finditer(lines[k]) if u.group(1) == var)
                    exp += len(re.findall(rf"\bif\s*\(\s*{ve}\s*\)", lines[k]))
            return uses != exp

        def rec(i, form, var, kind, why, h="", end=None):
            covered[f["path"]].add(i)
            sites.append({"path": f["path"], "line": i, "func": f["name"], "form": form,
                          "var": var, "kind": kind, "why": why, "haz": h, "static": f["static"],
                          "end": end})  # end：窗口末行（unpin 行 / 守卫作用域末行；0 基）

        def keepin(i):
            return any(KEEPIN in raw[k] for k in (i, i - 1) if 0 <= k < len(raw))

        for i in range(a, b + 1):
            t = lines[i]
            for m in FRAME_RE.finditer(t):
                covered[f["path"]].add(i)
                manual.append((_rel(f["path"]), i + 1, f["name"], "帧级水位 pin", ""))
            pins = [(m.start(), "pair", m.group(1)) for m in PIN_PAIR_RE.finditer(t)]
            pins += [(m.start(), "guard", m.group(2)) for m in GUARD_RE.finditer(t)]
            # 无句柄 pin（`gc_pin(vm, expr);` 不留句柄，由所在帧的 gc_unpin_frame 统一回收）
            paired = {q.end() for q in PIN_PAIR_RE.finditer(t)}
            bare = [m for m in BARE_PIN_RE.finditer(t) if m.end() not in paired]
            pins += [(m.start(), "bare", t[m.start():m.start() + 60].strip()) for m in bare]
            for pos, form, var in sorted(pins):
                if form == "bare":
                    covered[f["path"]].add(i)
                    f0 = next((k for k in range(i - 1, a - 1, -1) if "gc_pin_frame(" in lines[k]), None)
                    f1 = next((k for k in range(f0 + 1, b + 1) if "gc_unpin_frame(" in lines[k]), None) \
                        if f0 is not None else None
                    if f1 is None or f1 <= i:
                        manual.append((_rel(f["path"]), i + 1, f["name"], "无句柄 pin 不在帧内", ""))
                        continue
                    if not f["re"]:
                        rec(i, form, var, "redundant", "所在函数不在重入闭包内", end=f1)
                        continue
                    hs = {h for k in range(i, f1) for h in haz.get(k, ())}
                    if hs:
                        rec(i, form, var, "needed", "至帧尾有 GC 点", ",".join(sorted(hs)), end=f1)
                    elif cross(i, f1):
                        manual.append((_rel(f["path"]), i + 1, f["name"], "至帧尾跨 VM_CASE/case 边界", ""))
                    else:
                        rec(i, form, var, "redundant", "至帧尾无 GC 点", end=f1)
                    continue
                if form == "pair":
                    m2 = None
                    for k in range(i, b + 1):
                        tk = lines[k]
                        if k > i and (BRANCH_RE.search(tk) or
                                       any(mm.group(1) == var for mm in PIN_PAIR_RE.finditer(tk))):
                            break  # 跨分支 / 变量被重新 pin：窗口不闭合
                        for um in UNPIN_RE.finditer(tk):
                            if um.group(1) == var and (k > i or um.start() > pos):
                                m2 = k
                                break
                        if m2 is not None:
                            break
                    if m2 is None:
                        # 无显式 unpin：若外层有帧级水位（gc_pin_frame … gc_unpin_frame），
                        # 以帧尾为窗口末行——这类 pin 由 gc_unpin_frame 统一回收
                        f0 = next((k for k in range(i - 1, a - 1, -1)
                                   if "gc_pin_frame(" in lines[k]), None)
                        if f0 is not None:
                            f1 = next((k for k in range(f0 + 1, b + 1)
                                       if "gc_unpin_frame(" in lines[k]), None)
                            if f1 is not None and f1 > i and not cross(i, f1):
                                m2 = f1
                    if not f["re"]:  # 函数级判据：不看窗口
                        if m2 is None or other_use(var, i, m2):
                            manual.append((_rel(f["path"]), i + 1, f["name"],
                                           "pin 句柄另有用途" if m2 is not None else "配对 unpin 不在同分支", var))
                            covered[f["path"]].add(i)
                        else:
                            rec(i, form, var, "redundant", "所在函数不在重入闭包内", end=m2)
                        continue
                    if m2 is None:
                        manual.append((_rel(f["path"]), i + 1, f["name"], "配对 unpin 不在同分支", var))
                        covered[f["path"]].add(i)
                        continue
                    hs = {h for k in range(i, m2 + 1) for h in haz.get(k, ())}
                    if m2 == i and hs:  # 同行：pin/unpin 之间无法定序，按需要留
                        rec(i, form, var, "needed", "同行含危险调用", ",".join(sorted(hs)), end=m2)
                    elif hs:
                        rec(i, form, var, "needed", "活窗内有 GC 点", ",".join(sorted(hs)), end=m2)
                    elif keepin(i):
                        rec(i, form, var, "needed", "keepin 豁免", "", end=m2)
                    elif other_use(var, i, m2):
                        # 句柄不只用于 unpin：直接写 pin 槽（vm.co->stack[pin] = ..）、同变量
                        # 重复 pin 等——活窗内虽无 GC 点，删除须连带改写这些用法，交人工
                        manual.append((_rel(f["path"]), i + 1, f["name"], "pin 句柄另有用途", var))
                        covered[f["path"]].add(i)
                    else:
                        rec(i, form, var, "redundant", "活窗内无 GC 点", end=m2)
                else:
                    d0 = depth[i - a]
                    m2 = next((k for k in range(i, b + 1)
                               if depth[k - a] + delta(k) < d0), b)
                    if not f["re"]:
                        rec(i, form, var, "redundant", "所在函数不在重入闭包内", end=m2)
                        continue
                    hs = {h for k in range(i, m2) for h in haz.get(k, ())}
                    if hs:
                        rec(i, form, var, "needed", "作用域内有 GC 点", ",".join(sorted(hs)), end=m2)
                    elif cross(i, m2):
                        manual.append((_rel(f["path"]), i + 1, f["name"], "作用域跨 VM_CASE/case 边界", var))
                        covered[f["path"]].add(i)
                    elif keepin(i):
                        rec(i, form, var, "needed", "keepin 豁免", "", end=m2)
                    else:
                        rec(i, form, var, "redundant", "作用域内无 GC 点", end=m2)
    # 不在任何已解析函数区间内的 pin 行（宿主模板 / 类内联等）：无法判，列给人工
    pin_any = re.compile(r"\bgc_pin\s*\(|\b(?:Rooted<|PinGuard\b|RootScope\b)")
    for p, lines in code.items():
        spans = [(f["line"], f["end"]) for f in funcs if f["path"] == p]
        # pyl.h 的 pin/守卫类自身定义（gc_pin、PinGuard/Rooted/IterGuard 的 ctor）不是 pin 点
        start = 0
        if p.endswith("pyl.h"):  # 锚点是注释文字——须读原文（lines 已去注释）
            raw_h = (ROOT / p).read_text(encoding="utf-8", errors="replace").split("\n")
            start = next((i for i, t in enumerate(raw_h) if "// ---------------- GC pin" in t), 1 << 30)
        for i, t in enumerate(lines):
            if not pin_any.search(t) or i in covered[p]:
                continue
            if any(a <= i <= b for a, b in spans) or not t.strip():
                continue
            if p.endswith("pyl.h") and i >= start:
                continue
            manual.append((_rel(p), i + 1, "?", "不在已解析函数内（人工判）", ""))
    return sites, manual


def check_pins():
    """R14（供 trav_check 调用）：活窗内无 GC 点的 pin 即冗余——返回问题清单，空=通过。
    豁免：pin 行或其上一行带 `// keepin: 理由`。只判文本上闭合的窗口（见 analyze_pins）。"""
    sites, _manual = analyze_pins()
    return [f"[R14 冗余 pin] {_rel(s['path'])}:{s['line'] + 1} {s['func']}(): `{s['var']}`"
            f"（{s['form']}）{s['why']}——删除，或行内 `// keepin: 理由` 说明为何必须留"
            for s in sites if s["kind"] == "redundant"]


# ---- R16（2026-11-25 去句柄化轮）：裸 pin/unpin 例外清单 ----
# 「要留的放进作用域」落地后，src/ 内只许三处保持手工 pin：插件 C ABI（x_pin/x_unpin——
# 句柄是对外契约）、m_list_sort（本地 setjmp 且落点后继续执行，禁 RAII）、调度循环
# pylV_execute 的 NEWDICT（OP 体禁 RAII）。pyl.h 里"GC pin"段起的定义与守卫类成员不受限。
# fail-closed：清单里的函数若已不含裸 pin 同样报——清单须与代码同步，防它腐烂成摆设。
RAW_PIN_RE = re.compile(r"\bgc_(?:un)?pin(?:_frame)?\s*\(")
RAW_PIN_ALLOW = {
    ("loadlib.cpp", "x_pin"): "插件 C ABI：句柄是对外契约（pylua_ext.h 的 abi->pin/unpin）",
    ("loadlib.cpp", "x_unpin"): "插件 C ABI：同上",
    ("methods.cpp", "m_list_sort"): "本地 setjmp 且落点后继续执行——禁 RAII，手工水位",
    ("vm.cpp", "pylV_execute"): "调度循环 OP 体禁 RAII（NEWDICT 的 crafted .plc 分支）",
}
PIN_ANCHOR = "// ---------------- GC pin"


def check_raw_pin_allowlist():
    """R16（供 trav_check 调用）：src/ 内裸 gc_pin/gc_unpin（含 _frame）只许出现在例外清单。"""
    funcs, _ = analyze()
    spans = {}
    for f in funcs:
        sp = str(Path(f["path"]).resolve())
        spans.setdefault(sp, []).append((f["line"], f["end"], f["name"]))
    fails, hit = [], set()
    for p in sorted(ROOT.glob("src/**/*.cpp")) + sorted(ROOT.glob("src/**/*.h")):
        sp = str(p.resolve())
        raw = p.read_text(encoding="utf-8", errors="replace").split("\n")
        anchor = next((i for i, t in enumerate(raw) if PIN_ANCHOR in t), 1 << 30)
        for i, t in enumerate(raw):
            if not RAW_PIN_RE.search(t.split("//")[0]):
                continue
            if p.name == "pyl.h" and i >= anchor:
                continue  # 定义本身与守卫类的成员函数
            inside = [s for s in spans.get(sp, []) if s[0] <= i <= s[1]]
            # 调度循环的指令体被切成嵌套的 VM_CASE 块——归属要落到它外层的真实函数
            fn = next((s for s in inside if s[2] != "VM_CASE"), inside[0] if inside else None)
            key = (p.name, fn[2]) if fn else None
            if key in RAW_PIN_ALLOW:
                hit.add(key)
            else:
                where = f"{fn[2]}()" if fn else "函数体之外"
                fails.append(f"[R16 裸 pin 例外清单] {_rel(sp)}:{i + 1} 裸 pin/unpin 不在例外清单内"
                             f"（{where}）——改用 PinGuard / Rooted / IterGuard / RootScope")
    for key in RAW_PIN_ALLOW:
        if key not in hit:
            fails.append(f"[R16 裸 pin 例外清单] {key[0]} {key[1]}() 已不含裸 pin——"
                         f"从 RAW_PIN_ALLOW 摘除（清单须与代码同步，fail-closed）")
    return fails


# ---- R17（2026-11-25 去句柄化轮）：只传不留 ----
# 「传不钉」：调用入口（pyl_call* / pyl_pcall* / pyl_resume）先把被调函数与全部实参压栈
# 成根（前序受 R18 守护）。所以"纯透传"的值不需要 pin。判定取**可证明**的口径——误报
# 不可接受（照着删就重新引入 UAF），漏报可接受。两条同时成立才报：
#   甲：被钉标识符在函数体内（去注释、调用入口实参位抹空）除钉的这一行外，至多只剩
#       "形参零处 / 局部一处定义"——它从未被 v_ptr / v_ptrv / 成员访问 / 取地址 / 赋给
#       别处，不存在"由它派生的裸指针仍跨重入"的窗；
#   乙：pin 的活窗（钉 → 摘 / 守卫作用域末）内，除"带着它去压栈的调用入口"之外没有任何
#       重入点——否则它会在被压栈之前就被回收。
# 反例（不得报）：pyl_eq 钉 a，而真正跨重入使用的是更早派生的 oa——甲不成立。
# 覆盖面有限是刻意的：只拦"纯透传"这一种形态；其余冗余由 R14 与 --pins 报告处置。
CALL_API_RE = re.compile(r"\bpyl_(?:call\w*|pcall\w*|resume)\s*\(")
R17_STOP = {"vm"}


def blank_call_api_args(code_lines):
    """把调用入口的实参列表抹空（可跨行）：参数位不算"继续持有"。返回等长行表。"""
    out, depth = [], 0
    for line in code_lines:
        code = line.split("//")[0]
        res, pos = [], 0
        while pos < len(code):
            if depth == 0:
                m = CALL_API_RE.search(code, pos)
                if not m:
                    res.append(code[pos:])
                    break
                res.append(code[pos:m.end()])  # 名字与左括号留下
                pos, depth = m.end(), 1
            else:
                ch = code[pos]
                if ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                res.append(")" if depth == 0 else " ")
                pos += 1
        out.append("".join(res))
    return out


def passthrough_hits(code, haz_lines):
    """R17 判定主体（供 check_passthrough 与阳性对照调用）。
    code：函数的去注释代码行（下标 0 = 签名行）；haz_lines：重入调用所在行的下标集合
    （相对 code）。返回 [(行下标, 标识符, 形态)]。"""
    blanked = blank_call_api_args(code)
    depth, d = [], 0
    for ln in code:
        depth.append(d)
        d += ln.count("{") - ln.count("}")
    hits = []
    for k in range(1, len(code)):
        line = code[k]
        cands = []  # (形态, 被钉表达式文本, 窗口末行或 None)
        for pm in PIN_PAIR_RE.finditer(line):
            gm = re.search(r"\bgc_pin\s*\(", line[pm.start():])
            if not gm:
                continue
            args = split_args(line, pm.start() + gm.end() - 1)
            end = next((j for j in range(k, len(code)) if j > k and
                        any(u.group(1) == pm.group(1) for u in UNPIN_RE.finditer(code[j]))), None)
            cands.append(("pair", args[1] if len(args) > 1 else "", end))
        for g in GUARD_RE.finditer(line):
            if "RootScope" in g.group(1):
                continue  # 作用域没有"被钉表达式"——不适用
            args = split_args(line, g.end() - 1)
            d0 = depth[k]
            end = next((j for j in range(k, len(code))
                        if depth[j] + code[j].count("{") - code[j].count("}") < d0), len(code) - 1)
            cands.append(("guard", args[1] if len(args) > 1 else "", end, g.group(2)))
        for form, expr, end, *g in cands:
            gvar = g[0] if g else None  # 守卫变量名（它的"定义"就是钉这一行）
            ids = []
            for t in re.findall(r"[A-Za-z_]\w*", expr):
                if t in R17_STOP or re.search(rf"\b{re.escape(t)}\s*\(", expr) or t in ids:
                    continue  # vm / 调用名 / 重复
                ids.append(t)
            if gvar and gvar not in ids:
                ids.append(gvar)
            if not ids or end is None:
                continue
            # 甲：除钉行外，至多"形参零处 / 局部一处定义"
            #（守卫变量名与形参同待：它要么不再出现，要么出现即保守放行）
            ok = True
            for ident in ids:
                is_param = re.search(rf"\b{re.escape(ident)}\b", code[0]) is not None
                others = [(j, blanked[j]) for j in range(1, end + 1)
                          if j != k and re.search(rf"\b{re.escape(ident)}\b", blanked[j])]
                if is_param or ident == gvar:
                    ok = not others
                else:
                    ok = (len(others) == 1 and
                          re.search(rf"\b{re.escape(ident)}\s*=[^=]", others[0][1]) is not None)
                if not ok:
                    break
            if not ok:
                continue
            # 乙：活窗内的重入点必须都是"带着它去压栈"的调用入口，且至少有一个这样的
            # 调用（窗内压根没有重入点的归 R14 管，不在这里重复报）
            ok, carried = True, False
            for h in sorted(haz_lines):
                if h < k or h > end:
                    continue  # 钉之前 / 窗外
                if h == k or not CALL_API_RE.search(code[h]):
                    ok = False  # 钉行自身的重入，或非调用入口的重入
                    break
                # "带着它去压栈"= 该行原文里有这个标识符、抹空实参位之后没有了
                carrying = any(re.search(rf"\b{re.escape(ident)}\b", code[h]) and
                               not re.search(rf"\b{re.escape(ident)}\b", blanked[h]) for ident in ids)
                if not carrying:
                    ok = False  # 这次重入发生时它还没有根
                    break
                carried = True
            if ok and carried:
                hits.append((k, ",".join(t for t in ids if t != gvar), form))
    return hits


def check_passthrough():
    """R17（供 trav_check 调用）：纯透传的 pin——删除（调用入口先压栈成根）。"""
    funcs, re_names = analyze()
    fails = []
    for f in funcs:
        if f["name"] == "VM_CASE":
            continue  # 调度循环指令体由外层 pylV_execute 统一覆盖
        a, b = f["line"], f["end"]
        code = analyze.texts[f["path"]][0].split("\n")[a:b + 1]
        haz = {ln - a for ln, nm in f["calls"] if (nm == "?" or nm in re_names) and a <= ln <= b}
        for k, ident, form in passthrough_hits(code, haz):
            fails.append(f"[R17 只传不留] {_rel(f['path'])}:{a + k + 1} {f['name']}(): `{ident}`"
                         f"（{form}）只作为调用入口的实参传出、此外从未被解引用或派生，活窗内"
                         f"也无其它重入点——pyl_call 族入口先压栈成根，删除这个 pin")
    return fails


# ---- R19（2026-11-25 保活表轮）：循环内重入须有释放点 ----
# 「创建即入表」之后，native 循环里每轮产出 / 收养的对象都进保活表。循环体里有会跑用户
# 代码的调用时，本轮产出的对象要保活到 native 返回——浮动垃圾从 O(1) 变 O(n)。所以这类
# 循环的循环体里必须有 KeepRelease（RAII；水位须在本轮取值之前）或裸的 gc_keep_release(；
# 确实不产出对象的（字典探测环、freeze 窗内的编解码、被保守判成重入的解析器）行内写
# `// nokeep: 理由`。
# 豁免范围：调度循环 pylV_execute（指令体产物走 _tmp，且禁 RAII）、gc.cpp（GC 自身）。
# 只认"已解析、在重入闭包内"的被调函数——分类器记 ? 的未解析调用 / 本地 lambda 不算
#（误报集中在这里；边界记档：只经本地 lambda 重入的循环不报）。
# 判定是文本级的：循环体（含嵌套循环的文本）里出现释放点 / 豁免即通过。
KEEP_LOOP_RE = re.compile(r"^\s*(?:for|while)\s*\(")
KEEP_RELEASE_RE = re.compile(r"\bKeepRelease\b|\bgc_keep_release\s*\(")
NOKEEP_RE = re.compile(r"//\s*nokeep:")
R19_SKIP_FILES = {"gc.cpp"}
R19_SKIP_FUNCS = {"pylV_execute", "VM_CASE"}


def _brace_block(code, j, k):
    """code[j][k] 是 '{'：按花括号配对到对应的 '}'，返回 (首行, 末行) 下标；配不上返回 None。"""
    j0, depth = j, 0
    while j < len(code):
        while k < len(code[j]):
            ch = code[j][k]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return j0, j
            k += 1
        j += 1
        k = 0
    return None


def loop_spans(code):
    """去注释代码行里的循环：[(循环头行, 体首行, 体末行)]，下标含两端；嵌套循环各自成项。
    体＝循环头括号段之后先遇到的 '{'…'}' 块；先遇到 ';' 则单语句体止于该行。"""
    spans, i, n = [], 0, len(code)
    while i < n:
        if not KEEP_LOOP_RE.match(code[i]):
            i += 1
            continue
        # 1) 跳过循环头的括号段（for (;;) 的分号在括号里，不能当体结束）
        j, k, depth, started = i, len(code[i]) - len(code[i].lstrip()), 0, False
        rest = None
        while j < n and rest is None:
            line = code[j]
            while k < len(line):
                ch = line[k]
                if ch == "(":
                    depth += 1
                    started = True
                elif ch == ")" and started:
                    depth -= 1
                    if depth == 0:
                        k += 1
                        rest = (j, k)
                        break
                k += 1
            if rest is None:
                j += 1
                k = 0
        if rest is None:
            i += 1
            continue
        # 2) 体
        j, k = rest
        body = None
        while j < n and body is None:
            line = code[j]
            while k < len(line):
                ch = line[k]
                if ch == "{":
                    body = _brace_block(code, j, k)
                    break
                if ch == ";":  # 单语句体与循环头同行
                    body = (j, j)
                    break
                k += 1
            if body is None:
                j += 1
                k = 0
                if j < n:  # 下一条语句即体（无花括号）：止于其第一个 ';'
                    semi = code[j].find(";")
                    if semi >= 0 and "{" not in code[j][:semi]:
                        body = (j, j)
        if body is None:
            body = (min(j, n - 1), n - 1)
        spans.append((i, body[0], body[1]))
        i = body[0] + 1 if body[0] > i else i + 1
    return spans


def keep_loop_hits(code, raw, haz_lines, callees=None):
    """R19 判定主体（供 check_keep_loops 与阳性对照调用）。
    code：函数的去注释代码行（下标 0 = 签名行）；raw：同一区间的原始行（豁免注释在这里）；
    haz_lines：重入调用所在行的下标集合（相对 code）；callees：行下标 → 被调函数名。
    返回 [(循环头行, 体首行, 体末行, 首个重入行, 被调函数名或空串)]。"""
    hits = []
    for h, a, b in loop_spans(code):
        inside = sorted(x for x in haz_lines if a <= x <= b)
        if not inside:
            continue
        if any(NOKEEP_RE.search(t) for t in raw[a:b + 1]):
            continue  # 体内行内豁免
        # 循环头行、或其上方紧邻的注释行里的豁免
        exempt = False
        for k in range(h, max(h - 6, -1), -1):
            if NOKEEP_RE.search(raw[k]):
                exempt = True
                break
            if k != h and not raw[k].strip().startswith("//"):
                break
        if exempt:
            continue
        if KEEP_RELEASE_RE.search("\n".join(code[a:b + 1])):
            continue
        first = inside[0]
        name = (callees or {}).get(first, "")
        hits.append((h, a, b, first, name))
    return hits


def check_keep_loops():
    """R19（供 trav_check 调用）：循环体内有重入调用却无释放点 / 豁免。"""
    funcs, re_names = analyze()
    fails = []
    for f in funcs:
        if f["name"] in R19_SKIP_FUNCS or Path(f["path"]).name in R19_SKIP_FILES:
            continue
        a, b = f["line"], f["end"]
        code = analyze.texts[f["path"]][0].split("\n")[a:b + 1]
        raw = f["raw"][a:b + 1]
        callees = {}
        for ln, nm in f["calls"]:
            # 直接递归也算重入点（repr_impl / json_to_yy：递归到深处会跑用户 __repr__ / default）
            if nm != "?" and nm in re_names and a <= ln <= b:
                callees.setdefault(ln - a, nm)
        if not callees:
            continue
        for h, _a, _b, first, nm in keep_loop_hits(code, raw, set(callees), callees):
            fails.append(f"[R19 循环内重入无释放点] {_rel(f['path'])}:{a + h + 1} {f['name']}(): "
                         f"循环体内有重入调用 `{nm or '?'}`（体 L+{first}）——加 KeepRelease"
                         f"（水位须在本轮取值之前），或行内 `// nokeep: 理由`")
    return fails


def print_pins(show_needed):
    sites, manual = analyze_pins()
    red = [s for s in sites if s["kind"] == "redundant"]
    need = [s for s in sites if s["kind"] == "needed"]
    by_file = Counter(_rel(s["path"]) for s in red)
    by_form = Counter(s["form"] for s in red)
    by_fn = sum(1 for s in red if s["why"].startswith("所在函数"))
    print(f"pin 判定：冗余 {len(red)}（函数级 {by_fn} / 窗口级 {len(red) - by_fn}；"
          f"配对 {by_form['pair']} / 守卫 {by_form['guard']}）；需保留 {len(need)}；不判 {len(manual)}")
    for p, n in sorted(by_file.items(), key=lambda kv: -kv[1]):
        print(f"  {n:4d}  {p}")
    print("-- 冗余（可删）--")
    for s in sorted(red, key=lambda s: (s["path"], s["line"])):
        print(f"  {_rel(s['path'])}:{s['line'] + 1}  {s['form']:5s} {s['func']}()  `{s['var']}`  {s['why']}")
    print("-- 不判（人工）--")
    for p, ln, fn, why, var in manual:
        print(f"  {p}:{ln}  {fn}()  {why}" + (f"  `{var}`" if var else ""))
    if show_needed:
        print("-- 需保留 --")
        for s in sorted(need, key=lambda s: (s["path"], s["line"])):
            print(f"  {_rel(s['path'])}:{s['line'] + 1}  {s['form']:5s} {s['func']}()  `{s['var']}`  {s['why']}"
                  + (f"  [{s['haz']}]" if s["haz"] else ""))
    return 0


def load_reentry_calls():
    try:
        sys.path.insert(0, str(ROOT / "tools"))
        import trav_check
        return list(trav_check.REENTRY_CALLS)
    except Exception:
        return []


def check_marks():
    """R13（供 trav_check 调用）：返回问题清单，空=通过。
    标记过期=带标记却在重入闭包内；孤立标记=标记行没附着在函数定义上；
    交叉校验=trav_check 手工维护的 REENTRY_CALLS 必须全在闭包内（防根集合漏入口）。"""
    funcs, re_names = analyze()
    probs, marked_lines = [], {}
    for f in funcs:
        if not f["marked"]:
            continue
        marked_lines.setdefault(f["path"], set()).add(f["line"] if MARK in f["raw"][f["line"]] else f["line"] - 1)
        if f["re"]:
            probs.append(f"[R13 标记过期] {Path(f['path']).relative_to(ROOT)}:{f['line'] + 1} "
                         f"{f['name']}() 已在重入闭包内（{f['cause']}）——删除标记或消除重入路径")
    for p in FILES:
        for i, ln in enumerate(p.read_text(encoding="utf-8", errors="replace").split("\n")):
            # 只认标记形态（注释尾恰为 `// notneedpin`）：注释/字符串里"提到"这个词不算
            if tag_on(ln) and i not in marked_lines.get(str(p), set()):
                probs.append(f"[R13 孤立标记] {p.relative_to(ROOT)}:{i + 1} 标记未附着在函数定义上")
    for n in load_reentry_calls():
        if n not in re_names:
            probs.append(f"[R13 交叉校验] trav_check REENTRY_CALLS 的 `{n}` 不在重入闭包内——分类器根集合可能漏了入口")
    return probs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--suggest", action="store_true")
    ap.add_argument("--apply", action="store_true",
                    help="机械插入缺失标记；配 --prune 时同时摘除过期标记。写回前自检"
                         "「去注释后的非空行序列逐字节一致」")
    ap.add_argument("--prune", action="store_true", help="与 --apply 同用：摘除过期标记")
    ap.add_argument("--scope", default="all", choices=["all", "external"])
    ap.add_argument("--unresolved", action="store_true")
    ap.add_argument("--dump-marked", action="store_true")
    ap.add_argument("--why", nargs="*", default=[], help="打印指定函数名的判定与原因")
    ap.add_argument("--pins", action="store_true",
                    help="pin 活窗报告：列出冗余 pin（活窗内无 GC 点）与不判项，不入检查")
    ap.add_argument("--pins-all", action="store_true", help="报告里连同需保留的 pin 一起列出")
    args = ap.parse_args()
    funcs, re_names = analyze()
    if args.pins:
        return print_pins(args.pins_all)
    if args.dump_marked:  # 仅供机器消费（动态核验按"文件 + 行区间"把符号对回定义）
        for f in funcs:
            if f["marked"]:
                fi = func_info(f["header"])
                dtor = "~" if fi and fi[1] > 0 and f["header"][fi[1] - 1] == "~" else ""
                print(f"{_rel(f['path'])}\t{f['line'] + 1}\t{f['end'] + 1}\t{dtor}{f['name']}")
        return 0
    for want in args.why:
        for f in funcs:
            if f["name"] == want:
                print(f"  {want}: {'重入' if f['re'] else '不重入'}  ({f['cause']})  "
                      f"{Path(f['path']).name}:{f['line'] + 1}")
    refuncs = [f for f in funcs if f["re"]]
    safe = [f for f in funcs if not f["re"]]
    causes = Counter(f["cause"].split(":")[0] for f in refuncs)
    marked = [f for f in funcs if f["marked"]]
    stale = [f for f in marked if f["re"]]
    print(f"函数 {len(funcs)}；会重入 {len(refuncs)}（根 {causes['root']}，经调用 {causes['callee']}，"
          f"未解析 {causes['unres']}，同名合并 {causes['same-name']}）；不重入 {len(safe)}")
    print(f"已标注 {len(marked)}；过期标注（带标记却在闭包内）{len(stale)}")
    for f in stale:
        print(f"  STALE {Path(f['path']).relative_to(ROOT)}:{f['line'] + 1} {f['name']}  ({f['cause']})")
    miss = [n for n in load_reentry_calls() if n not in re_names]
    print(f"交叉校验 REENTRY_CALLS：{len(miss)} 个不在闭包内" + (f" → {miss}" if miss else ""))
    if args.unresolved:
        cnt = Counter()
        for f in funcs:
            for u in f["unres"]:
                cnt[u] += 1
        print(f"未解析名字 {len(cnt)} 个：")
        print(" ".join(f"{k}:{v}" for k, v in cnt.most_common()))
    if args.suggest:
        cand = [f for f in safe if not f["marked"]]
        if args.scope == "external":
            cand = [f for f in cand if not f["static"]]
        print(f"未标注候选（scope={args.scope}）：{len(cand)}")
        for f in cand:
            print(f"  {Path(f['path']).relative_to(ROOT)}:{f['line'] + 1} {f['name']}"
                  f"{'' if not f['static'] else ' [static]'}")
    if args.apply:
        cand = [f for f in safe if not f["marked"]]
        if args.scope == "external":
            cand = [f for f in cand if not f["static"]]
        # --prune：带标记却进了重入闭包的（过期标记）机械摘除——标记是工具生成物，靠手改
        # 几百个标记不现实。摘除与插入同一趟、同一套自检
        stale = [f for f in funcs if f["marked"] and f["re"]] if args.prune else []
        by_path = {}
        for f, kind in [(f, "add") for f in cand] + [(f, "del") for f in stale]:
            by_path.setdefault(f["path"], []).append((f, kind))
        n_add = n_del = 0

        def split_eol(s):  # 行尾的 \r（混合行尾的文件里按 \n 切出的行可能带 \r）须原样保留
            return (s[:-1], "\r") if s.endswith("\r") else (s, "")

        for path, ops in by_path.items():
            p = Path(path)
            raw = p.read_bytes()
            eol = "\r\n" if b"\r\n" in raw else "\n"
            lines = raw.decode("utf-8").split(eol)
            before = strip_code(lines)
            touched = set()
            done_add = done_del = 0
            # 行号从后往前：上方插入/删除独立注释行不影响更早函数的下标
            for f, kind in sorted(ops, key=lambda t: -t[0]["line"]):
                li = f["line"]
                if li >= len(lines):
                    continue
                # 行号自检：该行的代码必须确实是这个函数的签名（防下标漂移误写）
                if not re.search(rf"\b{re.escape(f['name'])}\s*\(", before[li]):
                    print(f"SKIP {p.name}:{li + 1} {f['name']}（行号与签名不符）")
                    continue
                standalone = li > 0 and tag_on(lines[li - 1]) and not before[li - 1].strip()
                if kind == "add":
                    if li in touched or lines[li].rstrip().endswith("\\"):
                        continue
                    indent = re.match(r"\s*", lines[li]).group(0)
                    # 定义行已有注释 → 标记放上一行（独立注释行）；否则追加行尾（单行函数亦然）
                    if "//" in lines[li]:
                        lines.insert(li, indent + "// " + MARK)
                    else:
                        body, cr = split_eol(lines[li])
                        lines[li] = body.rstrip() + "  // " + MARK + cr
                    touched.add(li)
                    done_add += 1
                else:
                    if standalone:
                        del lines[li - 1]
                        done_del += 1
                    elif tag_on(lines[li]):
                        body, cr = split_eol(lines[li][:lines[li].find("//")])
                        lines[li] = body.rstrip() + cr
                        done_del += 1
                    else:
                        print(f"SKIP {p.name}:{li + 1} {f['name']}（找不到标记形态）")
            after = strip_code(lines)
            # 自检：只允许差异是纯注释行的增删——去注释后的非空行序列逐字节一致
            ne = lambda seq: [ln.rstrip() for ln in seq if ln.strip()]
            if ne(before) != ne(after):
                print(f"REFUSE {p}: 去注释文本不一致")
                continue
            p.write_bytes(eol.join(lines).encode("utf-8"))
            n_add += done_add
            n_del += done_del
        print(f"已插入标记 {n_add} 处" + (f"；已摘除过期标记 {n_del} 处" if args.prune else ""))
    return 1 if (stale or miss) else 0


if __name__ == "__main__":
    sys.exit(main())
