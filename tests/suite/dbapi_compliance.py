# dbapi_compliance — DB-API/SQLite 用例公共辅助（无 .out：辅助模块，不算用例）
# 所有 helper 同时可在 CPython 下运行：589–591 的输出用于与 sqlite3 对拍（基线 CPython 3.15.2；
# 589 的 fetchmany 非正 size 两行为已知差异，见 docs/已知问题.md §3.3）。


def attempt(label, fn):
    """执行 fn 并打印确定性结果/异常（用于对拍）。"""
    try:
        r = fn()
        print(label, '->', r)
    except Exception as e:
        print(label, '->', type(e).__name__ + ':', e)


def etype(fn):
    """只取异常类名（成功返回 'no-error'）。"""
    try:
        fn()
        return 'no-error'
    except Exception as e:
        return type(e).__name__


def expect_raises(label, exc, fn):
    """断言抛出 exc（含子类），打印类名与消息；不抛或抛错类都显式标记。"""
    try:
        fn()
    except exc as e:
        print(label, '->', type(e).__name__ + ':', e)
        return
    except Exception as e:
        print(label, '-> WRONG', type(e).__name__ + ':', e)
        return
    print(label, '-> NO ERROR')


def section(title):
    print('--', title, '--')
