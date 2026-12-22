# psycopg_compliance — psycopg 联机用例的公共辅助（无 .out：辅助模块，不算用例）
# ============================================================================
# 连接参数取环境变量 PYLUA_TEST_POSTGRES（URI 形式，不进仓库）：
#     postgresql://user:password@host:port/dbname
# 显式运行：pylua --test-suite tests/db（未设环境变量时各用例以提示信息退出）。
# 用例只建 TEMP 表，不污染数据库；输出只打印与服务器无关的确定性内容（布尔、
# 规范化的值的 repr、异常类名）；.out 为自录基线。设计见 docs/psycopg驱动设计.md。

import os
import psycopg

URI = os.environ.get("PYLUA_TEST_POSTGRES") or ""


def need_uri():
    if not URI:
        raise SystemExit(
            "PYLUA_TEST_POSTGRES is not set"
            " (postgresql://user:password@host:port/dbname)"
        )
    return URI


def connect(**kw):
    """按环境变量里的 URI 建连接；kw 透传 autocommit/prepare_threshold 等。"""
    need_uri()
    return psycopg.connect(URI, **kw)


def section(title):
    print("--", title, "--")


def etype(fn):
    """只取异常类名（成功返回 'no-error'）。"""
    try:
        fn()
        return "no-error"
    except Exception as e:
        return type(e).__name__


def attempt(label, fn):
    """执行 fn 并打印确定性结果/异常。"""
    try:
        r = fn()
        print(label, "->", r)
    except Exception as e:
        print(label, "->", type(e).__name__ + ":", e)
