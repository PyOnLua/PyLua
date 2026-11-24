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
  python tools/reentry_map.py --dump-names    输出已标注函数名（动态核验用）

标记 `// notneedpin` 写在函数定义行行尾（定义行已有注释时放上一行）。trav_check R13
调用本模块的 check_marks()：标记过期/孤立标记/REENTRY_CALLS 交叉校验。
"""
import argparse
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
_rwrite _write _snprintf _vsnprintf _fileno _setmode _dup _dup2 _close _read _open _get_osfhandle
_getch _isatty _unlink _putenv _stricmp _strnicmp _snprintf_s sscanf
WideCharToMultiByte MultiByteToWideChar GetModuleHandle GetProcAddress LoadLibrary FreeLibrary
GetLastError FormatMessage GetCommandLine GetEnvironmentVariable SetEnvironmentVariable
GetCurrentProcessId GetCurrentThreadId GetSystemTimeAsFileTime QueryPerformanceCounter
QueryPerformanceFrequency CreateFile ReadFile WriteFile CloseHandle GetFileType GetConsoleMode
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
# 值=键实参在调用实参里的下标。调用点键实参"显然为 str/int"则不算重入边（见 evident_key）
CONDITIONAL_KEY = {"dict_get": 2, "dict_set": 2, "dict_del": 2, "dict_find_index": 2,
                   "set_has": 1, "set_add": 1, "set_del": 1}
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
        for gtype, real in (("Rooted", "gc_pin"), ("PinGuard", "gc_pin"),
                            ("IterGuard", "pyl_getiter"), ("SbGuard", "pyl_sb_register")):
            gm = re.compile(r"\b%s(?:<[^<>]*>)?\s+[A-Za-z_]\w*\s*\(" % gtype)
            if gm.search(bt):
                callees.add(real)
                bt = gm.sub(" ", bt)
        svars = str_typed_names(bt)
        for m in CALL_RE.finditer(bt):
            c = m.group(1)
            if c == f["name"] or c in KEYWORDS:
                continue
            # 条件重入族：键实参显然为 str/int → 该调用点不是重入边
            if c in CONDITIONAL_KEY and c in names:
                args = split_args(bt, m.end() - 1)
                ki = CONDITIONAL_KEY[c]
                if len(args) > ki and evident_key(args[ki], svars):
                    continue
            for e in expand(c, macros):
                if e in names:
                    callees.add(e)
                elif e in allow or e in EXTERNAL_METHODS or e.startswith(EXTERNAL_PREFIX):
                    continue
                elif re.search(LAMBDA_DEF_RE % re.escape(e), bt):
                    continue  # 本函数内定义的局部 lambda：其函数体已含在 bt 内
                else:
                    unres.add(e)
        f["callees"], f["unres"] = callees, unres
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
    return funcs, re_names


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
    ap.add_argument("--apply", action="store_true")
    ap.add_argument("--scope", default="all", choices=["all", "external"])
    ap.add_argument("--unresolved", action="store_true")
    ap.add_argument("--dump-names", action="store_true")
    ap.add_argument("--why", nargs="*", default=[], help="打印指定函数名的判定与原因")
    args = ap.parse_args()
    funcs, re_names = analyze()
    if args.dump_names:  # 仅供机器消费（动态核验生成区间表）：只输出名字
        for f in funcs:
            if f["marked"]:
                print(f["name"])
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
        by_path = {}
        for f in cand:
            by_path.setdefault(f["path"], []).append(f)
        n_done = 0
        for path, fs in by_path.items():
            p = Path(path)
            raw = p.read_bytes()
            eol = b"\r\n" if b"\r\n" in raw else b"\n"
            lines = raw.decode("utf-8").split(eol.decode())
            before = strip_code(lines)
            touched = set()
            # 行号从后往前：上方插入独立注释行不影响更早函数的下标
            for f in sorted(fs, key=lambda x: -x["line"]):
                li = f["line"]
                if li in touched or lines[li].rstrip().endswith("\\"):
                    continue
                # 行号自检：该行的代码必须确实是这个函数的签名（防下标漂移误写）
                if not re.search(rf"\b{re.escape(f['name'])}\s*\(", before[li]):
                    print(f"SKIP {p.name}:{li + 1} {f['name']}（行号与签名不符）")
                    continue
                code_line = before[li]
                after_brace = code_line.split("{", 1)[1] if "{" in code_line else ""
                indent = re.match(r"\s*", lines[li]).group(0)
                # 定义行已有注释 → 标记放上一行（独立注释行）；否则追加行尾（单行函数亦然）
                if "//" in lines[li]:
                    lines.insert(li, indent + "// " + MARK)
                    touched.add(li)
                else:
                    lines[li] = lines[li].rstrip() + "  // " + MARK
                    touched.add(li)
            after = strip_code(lines)
            new_code = [ln for ln in after]
            old_code = list(before)
            # 只允许差异是新增的纯注释行
            added = 0
            ok = True
            j = 0
            for ln in new_code:
                if j < len(old_code) and ln.rstrip() == old_code[j].rstrip():
                    j += 1
                elif ln.strip() == "":
                    added += 1
                else:
                    ok = False
                    break
            ok = ok and j == len(old_code)
            if not ok:
                print(f"REFUSE {p}: 去注释文本不一致")
                continue
            p.write_bytes(eol.decode().join(lines).encode("utf-8"))
            n_done += len(fs)
        print(f"已插入标记 {n_done} 处")
    if args.dump_names:
        for f in marked:
            print(f["name"])
    return 1 if (stale or miss) else 0


if __name__ == "__main__":
    sys.exit(main())
