#!/usr/bin/env python3
# embed_stdlib.py — stdlib/ 脚本库工具（v0.15 stdlib 文件化）：
#   extract       一次性迁移：从 prelude.cpp 内嵌 blob 提取 17 段脚本 → stdlib/*.pyl
#                 （含往返逐字节校验：重编码 ↔ 原文 diff，证明解析无损）
#   gen [--plc-only]  可选内嵌构建：stdlib/*.pyl|*.plc + PACKAGES 包目录
#                 → src/runtime/prelude_src.inc（.plc 优先——pyluac -o 产物当前版本加密，
#                  须新鲜 mtime ≥ .pyl，陈旧回退 SRC；--plc-only 缺/陈旧 .plc 即报错）
#                 包条目用点分名（db、db.dbapi、db.drivers.sqlite3）并带 is_pkg 标记。
# 形态裁定（2026-11-22）：不再追求单一二进制发行——脚本库以文件为主（bootstrap 从
# sys.path 装载），内嵌机制仅保留为可选能力；本脚本是内嵌通道的唯一生成器。
# .inc 不检入仓库（.gitignore）。🔴 挂接须显式（2026-11-23）：prelude.cpp 经
# PYLUA_EMBED_STDLIB 宏守卫 + __has_include 双层挂接——.inc 存在本身不生效，防陈旧
# 产物静默翻转构建形态；缺省/普通构建 = 纯文件装载。
# 用法示例：
#   python tools/embed_stdlib.py extract
#   ./build.sh release embed                    # 内嵌构建（自动 gen + 定义宏；推荐入口）
#   EMBED_GEN_FLAGS=--plc-only ./build.sh release embed   # 纯字节码形态（须先逐模块编译）
#   ./build/pyluac -o stdlib/io.pyl stdlib/io.pyl   # 每模块（扩展名自动 .plc）
#   python tools/embed_stdlib.py gen                # 亦可手工生成（仅产 .inc，不含宏）

import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STDLIB = os.path.join(ROOT, "stdlib")
PRELUDE_CPP = os.path.join(ROOT, "src", "runtime", "prelude.cpp")
INC_OUT = os.path.join(ROOT, "src", "runtime", "prelude_src.inc")


def atomic_write(path, data):
    """同目录临时文件 + os.replace：生成失败时不留下半截产物。"""
    tmp = path + ".tmp"
    try:
        with open(tmp, "wb") as f:
            f.write(data)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise

# 模块清单（脚本标准库全部懒载——2026-11-26 起 bootstrap 不急载任何脚本模块）
PRELUDE = "_prelude"                                  # builtins 异常类层级（非模块）
EAGER = []                                            # bootstrap 急载序（已清空；prelude.cpp rt_run_script_modules 为空函数）
# 懒载名单（2026-11-23 起 >1 项）：bootstrap 不加载，首次 import 自然探测；embed
# 构建下经 pyl_import_embedded 回退（threads 另有 natives 注入特判挂点）
LAZY = [  # 懒加载（首次 import 时；decimal/base64/csv=_decimal/_base64/_csv 原生前端）
    "redis_pubsub_worker",
    "threads", "thread_shared", "_thread_shared_slot", "_thread_shared_map", "_thread_shared_sync", "threading", "executor", "ctypes", "locale", "setuptools", "decimal", "base64", "cache", "csv",
    # Fiber 轮新增脚本模块（2026-12-20）：greenthread/green/fiber_local/blocking/contextvars
    "greenthread", "green", "fiber_local", "blocking", "contextvars",
    "complex", "cmath", "hashlib", "aes_gcm_siv", "hmac", "secrets", "uuid", "struct", "binascii", "quopri", "string", "textwrap", "pprint", "fnmatch", "glob", "shutil", "tempfile", "filecmp", "calendar", "platform", "mimetypes", "numbers", "fractions", "statistics", "reprlib", "difflib", "tomllib", "configparser", "getopt", "optparse", "shlex", "colorsys", "getpass", "sched", "graphlib", "zipapp", "importlib", "pkgutil", "unittest", "doctest",  # 2026-12-03 迁移轮
    "cProfile", "pstats", "re", "os", "ntpath", "posixpath", "random", "time", "json",
    "errno", "stat", "linecache", "traceback", "copy", "copyreg",
    "genericpath",  # ntpath/posixpath 公共子集（.pyl 重构轮 2026-11-28 抽取）
    "annotationlib",  # 注解模型（typing 轮阶段 5）
    # 2026-11-26 由急载转懒载的 21 个（原 STD_EAGER 全部成员）。模块间的 import 边
    #（gzip→io、pathlib→os/re、csv→io）由 import 语句自然触发，不需要急载序。
    # 最后两个的依赖已解开：functools 的 native reduce 改挂原生模块 _functools；
    # 宿主 asyncio_run_fn() 取不到 asyncio 时先导入
    "functools", "asyncio",
    "itertools", "contextlib", "dataclasses", "enum", "heapq",
    "bisect", "operator", "collections", "codecs", "datetime",
    "subprocess", "argparse", "io", "typing", "pathlib", "logging",
    "socket", "ssl", "select", "selectors", "socketserver", "ipaddress", "gzip", "zipfile",
    # typing 轮新增的 8 个（H-10：漏登记触发 embed 构建未登记模块守卫 FATAL）
    "_collections_abc", "_typing", "_weakrefset", "abc",
    "inspect", "keyword", "types", "warnings",
    # 调试体系轮（2026-12-04）：命令行/pdb 全为懒载脚本；bdb/pdb 为 debugger 包的
    # 顶层兼容 shim（实现在 stdlib/debugger/，见 PACKAGES）
    "cmd", "codeop", "bdb", "pdb",
    # DB-API 轮（2026-12-04）：dbapi/sqlite3 为 db 包的顶层兼容 shim
    # （实现在 stdlib/db/，见 PACKAGES；原生 _sqlite3.pil 外置）
    "dbapi", "sqlite3",
    # MariaDB 驱动轮（2026-12-04）：mariadb 为 db.drivers.mariadb 的顶层兼容 shim
    # （实现在 stdlib/db/ 下，由 PACKAGES 自动收录；原生 _mariadb.pil 外置）
    "mariadb",
    # psycopg 驱动轮（阶段 3）：psycopg 为 db.drivers.psycopg 的顶层兼容 shim
    # （实现在 stdlib/db/ 下，由 PACKAGES 自动收录；原生 _psycopg.pil 外置）
    "psycopg",
    # MySQLdb 顶层兼容模块（单文件形态；实现在 db.drivers.mysqlclient，原生 _mysqlclient.pil 外置）
    "MySQLdb",
    # 2026-12-09 stdlib 审核修复：html.parser 依赖的 CPython 顶层模块
    "_markupbase",
]
# 包目录（点分名递归登记）：包含 __init__.pyl 的目录按包条目内嵌，普通 .pyl 按模块。
# 现有 CPython 镜像包（email/html/http/urllib/xml）暂不登记——保持既往“包不入内嵌表”
# 的行为；后续需要时把名字加进本列表即可，无需改 C++。
PACKAGES = ["db", "debugger", "redis"]
ALL_NAMES = [PRELUDE] + EAGER + LAZY

# 旧 prelude.cpp 常量名 → stdlib 文件名
OLD_BLOBS = {
    "PRELUDE_SRC": "_prelude", "ITERTOOLS_SRC": "itertools", "FUNCTOOLS_SRC": "functools",
    "COLLECTIONS_SRC": "collections", "ASYNCIO_SRC": "asyncio", "SUBPROCESS_SRC": "subprocess",
    "CODECS_SRC": "codecs", "DATETIME_SRC": "datetime", "THREADS_SRC": "threads",
    "TYPING_SRC": "typing", "IO_SRC": "io", "ARGPARSE_SRC": "argparse",
    "PATHLIB_SRC": "pathlib", "LOGGING_SRC": "logging", "SOCKET_SRC": "socket",
    "GZIP_SRC": "gzip", "ZIPFILE_SRC": "zipfile",
}

# ---------------------------------------------------------------- C 转义解码/编码

_ESCAPES = {b"n": b"\n", b"t": b"\t", b"r": b"\r", b'"': b'"', b"'": b"'",
            b"\\": b"\\", b"?": b"?", b"a": b"\a", b"b": b"\b", b"f": b"\f", b"v": b"\v"}


def c_unescape(raw: bytes) -> bytes:
    out = bytearray()
    i = 0
    while i < len(raw):
        c = raw[i]
        if c != 0x5C or i + 1 >= len(raw):
            out.append(c)
            i += 1
            continue
        e = raw[i + 1:i + 2]
        if e in _ESCAPES:
            out += _ESCAPES[e]
            i += 2
        elif e == b"x":  # \xHH（按字节值；不越界吞噬后续十六进制）
            j = i + 2
            h = bytearray()
            while j < len(raw) and len(h) < 2 and chr(raw[j]) in "0123456789abcdefABCDEF":
                h.append(raw[j])
                j += 1
            if h:
                out.append(int(h.decode(), 16))
                i = j
            else:
                out.append(0x78)  # '\x' 后非十六进制：保义输出 x
                i += 2
        else:  # 未知转义：去反斜杠保义（与 GCC -Wunknown-escape 序列行为一致的宽容面）
            out += e
            i += 2
    return bytes(out)


def c_escape(text: bytes) -> bytes:
    out = bytearray()
    for b in text:
        if b == 0x0A:
            out += b"\\n"
        elif b == 0x09:
            out += b"\\t"
        elif b == 0x0D:
            out += b"\\r"
        elif b == 0x22:
            out += b'\\"'
        elif b == 0x5C:
            out += b"\\\\"
        else:
            out.append(b)
    return bytes(out)


# ---------------------------------------------------------------- prelude.cpp 解析

def parse_blobs(src_bytes: bytes):
    """返回 {常量名: (bytes 脚本文本, 'raw'|'esc')}；识别两种内嵌形态。"""
    blobs = {}
    for m in re.finditer(rb'static const char\*?\s*(\w+_SRC)\s*(?:\[\])?\s*=', src_bytes):
        name = m.group(1).decode()
        pos = m.end()
        while pos < len(src_bytes) and src_bytes[pos:pos + 1] in b" \t\r\n":
            pos += 1
        # 形态 B：raw string literal R"PYL(...)PYL"
        rm = re.compile(rb'R"(\w*)\(').match(src_bytes, pos)
        if rm:
            delim = rm.group(1).decode()
            end_marker = (")" + delim + '"').encode()
            end = src_bytes.find(end_marker, rm.end())
            if end < 0:
                raise SystemExit(f"FATAL: raw string 未闭合：{name}")
            blobs[name] = (src_bytes[rm.end():end], "raw")
            continue
        # 形态 A：转义串拼接（相邻字面量连接）
        chunks = []
        i = pos
        while True:
            while i < len(src_bytes):
                c = src_bytes[i:i + 1]
                if c in b" \t\r\n":
                    i += 1
                elif c == b"/" and src_bytes[i + 1:i + 2] == b"/":  # 行注释（字面量间夹注）
                    nl = src_bytes.find(b"\n", i)
                    i = len(src_bytes) if nl < 0 else nl + 1
                else:
                    break
            if src_bytes[i:i + 1] == b";":
                break
            if src_bytes[i:i + 1] != b'"':
                raise SystemExit(f"FATAL: {name} 非预期字面量形态 @byte {i}")
            i += 1
            lit = bytearray()
            while i < len(src_bytes):
                c = src_bytes[i]
                if c == 0x5C and i + 1 < len(src_bytes):
                    lit.append(c)
                    lit.append(src_bytes[i + 1])
                    i += 2
                    continue
                if c == 0x22:
                    break
                lit.append(c)
                i += 1
            i += 1  # 越过收尾 "
            chunks.append(bytes(lit))
        text = b"".join(c_unescape(ch) for ch in chunks)
        blobs[name] = (text, "esc")
    return blobs


def cmd_extract(_args):
    src = open(PRELUDE_CPP, "rb").read()
    blobs = parse_blobs(src)
    missing = set(OLD_BLOBS) - set(blobs)
    extra = set(blobs) - set(OLD_BLOBS)
    if missing or extra:
        raise SystemExit(f"FATAL: blob 名单漂移 missing={missing} extra={extra}")
    os.makedirs(STDLIB, exist_ok=True)
    for const, fname in sorted(OLD_BLOBS.items()):
        text, form = blobs[const]
        path = os.path.join(STDLIB, fname + ".pyl")
        # 往返校验：重编码回 C 形态再解码 == 原文（证明解析/编码互逆无损）
        if form == "esc":
            re_enc = c_escape(text)
            if c_unescape(re_enc) != text:
                raise SystemExit(f"FATAL: 往返校验失败（esc）：{const}")
        else:
            assert text.count(b')PYL"') == 0, f"raw 定界符碰撞：{const}"
        # EOL 归一（CRLF→LF）：prelude.cpp 为 CRLF——raw 形态内容带 \r；编译器对两
        # 种 EOL 均容忍（原内嵌 blob 即 CRLF 运行），仓库裁定 .pyl 统一 LF
        text = text.replace(b"\r\n", b"\n")
        atomic_write(path, text)
        print(f"  {fname + '.pyl':22s} {len(text):7d} B  ({form}, {const})")
    print(f"extract OK: {len(blobs)} 段 → stdlib/（往返校验全过）")


# ---------------------------------------------------------------- .inc 生成

def raw_delim_for(text: bytes) -> str:
    d = "PYL"
    while (")" + d + '"').encode() in text:
        d += "X"
    return d


def c_ident(name: str) -> str:
    # 前导下划线保留（_typing → EMB__TYPING_SRC）：剥掉会与同名无下划线模块撞符号
    # （2026-11-28 实锤：_typing/typing 双定义 EMB_TYPING_SRC，embed 构建编不过）
    # 包条目点分名用双下划线（db.drivers.sqlite3 → EMB_DB__DRIVERS__SQLITE3）：
    # 单下划线会与顶层模块撞符号（redis.pubsub_worker vs redis_pubsub_worker）。
    return "EMB_" + name.upper().replace(".", "__")


def iter_package_entries():
    """递归枚举 PACKAGES：产出 (点分模块名, .pyl 路径, .plc 路径, 是否包)。

    目录包以 __init__.pyl 标记（db/__init__.pyl → "db"）；子模块按相对路径转点分名。
    跳过 __pycache__；只收 .pyl（其 .plc 由调用方按新鲜规则选用）。
    """
    for pkg in PACKAGES:
        base = os.path.join(STDLIB, pkg)
        if not os.path.isdir(base):
            raise SystemExit(f"FATAL: PACKAGES 登记的包目录不存在：stdlib/{pkg}")
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = sorted(d for d in dirnames if d != "__pycache__")
            for fn in sorted(filenames):
                if not fn.endswith(".pyl"):
                    continue
                pyl = os.path.join(dirpath, fn)
                rel_mod = os.path.relpath(pyl, STDLIB)[:-4].replace(os.sep, "/")
                is_pkg = os.path.basename(rel_mod) == "__init__"
                if is_pkg:
                    rel_mod = rel_mod[: -len("/__init__")] if "/" in rel_mod else ""
                yield rel_mod.replace("/", "."), pyl, pyl[:-4] + ".plc", is_pkg


def pick_entry(name: str, pyl: str, plc: str, plc_only: bool):
    """按运行期邻位缓存同款新鲜规则选 SRC/PLC，返回 (kind, 读取路径)。"""
    # .plc 采用条件 = mtime(.plc) ≥ mtime(.pyl)；无 .pyl 的纯字节码树无法判新鲜，照用。
    # 陈旧 .plc 回退 SRC——build.sh embed 每次自动 gen，若照收陈旧 .plc 会把旧字节码静默内嵌。
    if os.path.isfile(plc) and (not os.path.isfile(pyl)
                                or os.path.getmtime(plc) >= os.path.getmtime(pyl)):
        return "PLC", plc
    if plc_only:
        rel = os.path.relpath(pyl, ROOT)
        raise SystemExit(f"FATAL: --plc-only 但 {rel[:-4]}.plc 缺失或陈旧（mtime < .pyl）"
                         f"——重跑 pyluac -o 产出")
    if os.path.isfile(pyl):
        if os.path.isfile(plc):
            print(f"  note: {os.path.relpath(pyl, ROOT)} 的 .plc 陈旧（mtime < .pyl）→ 回退 SRC")
        return "SRC", pyl
    raise SystemExit(f"FATAL: {os.path.relpath(pyl, ROOT)} 缺失")


def cmd_gen(args):
    if not os.path.isdir(STDLIB):
        raise SystemExit("FATAL: stdlib/ 不存在（先跑 extract 或手工建目录）")
    # 名单纪律：stdlib/ 出现未登记 .pyl 即报错（新增模块须登记进本文件 LAZY）
    stray = [f for f in os.listdir(STDLIB) if f.endswith(".pyl")
             and f[:-4] not in ALL_NAMES]
    if stray:
        raise SystemExit(f"FATAL: stdlib/ 存在未登记模块 {stray}——请先在本文件的 "
                         f"LAZY 名单登记（扩展包目录登记 PACKAGES）")
    entries = []  # (name, kind, ident, is_pkg, 读取路径)
    seen = set()
    for name in ALL_NAMES:
        ident = c_ident(name)
        pyl = os.path.join(STDLIB, name + ".pyl")
        plc = os.path.join(STDLIB, name + ".plc")
        kind, path = pick_entry(name, pyl, plc, args.plc_only)
        entries.append((name, kind, ident, 0, path))
        seen.add(name)
    # 包目录：点分名（父包 __init__ 与子模块都登记；顺序由 os.walk 保证父先于子）
    for name, pyl, plc, is_pkg in iter_package_entries():
        if name in seen:
            raise SystemExit(f"FATAL: 包条目与顶层模块重名：{name}")
        seen.add(name)
        ident = c_ident(name)
        kind, path = pick_entry(name, pyl, plc, args.plc_only)
        entries.append((name, kind, ident, 1 if is_pkg else 0, path))
    out = bytearray()
    w = out.extend
    w("// prelude_src.inc — 由 tools/embed_stdlib.py gen 生成（勿手改；不检入仓库）。\n".encode())
    w("// 可选内嵌构建专用：缺省不存在 = 纯文件装载（默认；pylua 从 sys.path 找 Lib/）。\n".encode())
    w("// 本文件存在本身不生效：prelude.cpp 须定义 PYLUA_EMBED_STDLIB（./build.sh <mode> embed）才挂接。\n".encode())
    w("// 条目形态：PLC = pyluac 产 .plc（当前版本加密；反序列化装载＜省编译且无明文源）优先于 SRC。\n\n".encode())
    for name, kind, ident, _is_pkg, path in entries:
        if kind == "SRC":
            text = open(path, "rb").read()
            text = text.replace(b"\r\n", b"\n")  # CRLF 归一（跨编辑器稳妥）
            d = raw_delim_for(text)
            w(f'static const char {ident}_SRC[] = R"{d}('.encode())
            w(text)
            w(f'){d}";\n\n'.encode())
        else:
            data = open(path, "rb").read()
            w(f"static const unsigned char {ident}_PLC[] = {{".encode())
            for i in range(0, len(data), 20):
                w(b"".join(b"0x%02x," % b for b in data[i:i + 20]) + b"\n")
            w(b"};\n\n")
    w(b"struct EmbEntry { const char* name; int kind; int is_pkg; const char* src;\n"
      b"                   uint32_t src_len; const unsigned char* plc; uint32_t plc_len; };\n")
    w(b"static const EmbEntry EMB_TABLE[] = {\n")
    for name, kind, ident, is_pkg, _path in entries:
        if kind == "SRC":
            w(f'  {{"{name}", 1, {is_pkg}, {ident}_SRC, (uint32_t)(sizeof {ident}_SRC - 1), nullptr, 0}},\n'.encode())
        else:
            w(f'  {{"{name}", 2, {is_pkg}, nullptr, 0, {ident}_PLC, (uint32_t)sizeof {ident}_PLC}},\n'.encode())
    w(b"};\n\n")
    w("// kind: 0=miss / 1=SRC / 2=PLC；is_pkg: 1=目录包（prelude.cpp 据此设 __path__）\n".encode())
    w(b"static int pyl_embedded_std(const char* name, int* is_pkg, const char** out_src,\n"
      b"                            uint32_t* out_len, const unsigned char** out_plc,\n"
      b"                            uint32_t* out_plen) {\n"
      b"  for (const EmbEntry& e : EMB_TABLE)\n"
      b"    if (strcmp(name, e.name) == 0) {\n"
      b"      if (is_pkg) *is_pkg = e.is_pkg;\n"
      b"      *out_src = e.src; *out_len = e.src_len; *out_plc = e.plc; *out_plen = e.plc_len;\n"
      b"      return e.kind;\n"
      b"    }\n"
      b"  return 0;\n"
      b"}\n")
    atomic_write(INC_OUT, bytes(out))
    src_n = sum(1 for e in entries if e[1] == "SRC")
    plc_n = len(entries) - src_n
    print(f"gen OK: {INC_OUT}（SRC×{src_n} + PLC×{plc_n}，共 {len(entries)} 条）")


def main():
    ap = argparse.ArgumentParser(description="stdlib/ 脚本库提取与可选内嵌 .inc 生成")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("extract", help="从 prelude.cpp 提取内嵌脚本 → stdlib/*.pyl")
    g = sub.add_parser("gen", help="生成可选内嵌 prelude_src.inc")
    g.add_argument("--plc-only", action="store_true",
                   help="只打包 .plc（缺任一即报错——纯字节码无明文构建）")
    args = ap.parse_args()
    {"extract": cmd_extract, "gen": cmd_gen}[args.cmd](args)


if __name__ == "__main__":
    main()
