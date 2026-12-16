#!/usr/bin/env python3
"""gen_mariadb_err.py -- 从 MariaDB Connector/C 头文件生成 mariadb.constants.ERR。

生成物：stdlib/db/drivers/mariadb/constants/ERR.pyl（ER_*/WARN_* 来自 mysqld_error.h，
CR_* 来自 errmsg.h；服务器码在前、客户端码在后，各按数值升序）。

用法（仓库根目录；<include> 为 Connector/C 的 include 目录，本仓库约定放在
tools/mariadb-win/x64/include）：

    python -I tools/gen_mariadb_err.py tools/mariadb-win/x64/include

只读取两个头文件里的 `#define 名 数值` 行，不执行头文件目录中的任何代码。
更换 Connector/C 大版本后重跑并核对差异。
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "stdlib", "db", "drivers", "mariadb", "constants", "ERR.pyl")

DEFINE_RE = re.compile(r"^\s*#define\s+((?:ER|WARN|CR)_[A-Z0-9_]+)\s+(\d+)\s*(?:/\*.*\*/)?\s*$")
VER_RE = re.compile(r'#define\s+MARIADB_PACKAGE_VERSION\s+"([^"]+)"')


def client_version(inc):
    try:
        with open(os.path.join(inc, "mariadb_version.h"), encoding="utf-8",
                  errors="replace") as f:
            m = VER_RE.search(f.read())
            return m.group(1) if m else "未知版本"
    except OSError:
        return "未知版本"


def collect(path):
    out = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = DEFINE_RE.match(line)
            if m:
                out[m.group(1)] = int(m.group(2))
    return out


def main(argv):
    if len(argv) != 2:
        sys.stderr.write(__doc__)
        return 2
    inc = argv[1]
    er = collect(os.path.join(inc, "mysqld_error.h"))   # ER_* 与 WARN_*
    cr = collect(os.path.join(inc, "errmsg.h"))         # CR_*
    if not er or not cr:
        sys.stderr.write("gen_mariadb_err: no definitions found in %s\n" % inc)
        return 1
    lines = [
        "# ERR -- MariaDB 服务器错误码（ER_* / WARN_*）与客户端错误码（CR_*）",
        "# ============================================================================",
        "# 由 tools/gen_mariadb_err.py 从 MariaDB Connector/C %s 的头文件生成，勿手改。" % client_version(inc),
        "# 业务侧惯用写法：except mariadb.IntegrityError as e: if e.errno == mariadb.constants.ERR.ER_DUP_ENTRY",
        "",
    ]
    for name in sorted(er, key=lambda k: (er[k], k)):
        lines.append("%s = %d" % (name, er[name]))
    lines.append("")
    for name in sorted(cr, key=lambda k: (cr[k], k)):
        lines.append("%s = %d" % (name, cr[name]))
    lines.append("")
    tmp = OUT + ".tmp"
    try:
        with open(tmp, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(lines))
        os.replace(tmp, OUT)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise
    print("gen_mariadb_err: wrote %s (ER=%d, CR=%d)" % (OUT, len(er), len(cr)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
