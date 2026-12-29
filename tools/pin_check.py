#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""pin_check.py — 根槽/局部值纪律静态检查（本轮 A/B）

规则：
  K1 RootScope::keep 已删除：源码出现 `.keep(` → 报。
  P1 裸根值源在声明之后、首个重入调用之后仍被直接使用 → 报。正确形态是每次从根槽
     取当前值：Root<Value>/RootScope::Slot 的 value()/get()/raw(NoGCGuard)，或地址锚根
     自动更新局部变量。
        Value v = ARG(0);
        Root<Value> pv(RootLocalTag{}, vm, v); // 地址锚根自动更新 v
        pyl_setattr(vm, v, ...);               // 重入
        use(v);                                // 地址锚根已写回当前值
     豁免：声明/使用行含 `// pinlocal: 理由` 或 `// nonmoving: 理由`。
  L1 地址锚根 构造实参必须是简单局部标识符（`Root<Value> p(RootLocalTag{}, vm, x)`）；表达式/指针到
     临时量会悬垂 → 报。

启发式 grep 级，目标=对新增代码零误报（存量按需豁免）。用法：
  python tools/pin_check.py
退出码：发现问题=1。
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"

CONST_IDS = {"VAL_NONE", "VAL_UNDEF", "VAL_TRUE", "VAL_FALSE", "nullptr", "NULL"}

# 与 trav_check.REENTRY_CALLS 同口径；直接内联以免跨脚本导入副作用。
REENTRY = [
    "pyl_call", "pyl_call_kw", "pyl_pcall", "pyl_pcall_native", "pyl_hash",
    "pyl_eq", "pyl_ne", "pyl_cmp", "pyl_strvalue", "pyl_repr", "dict_set",
    "dict_get", "dict_del", "dict_find_index", "set_add", "set_has", "set_del",
    "set_discard", "set_pop", "pyl_contains", "pyl_arith", "pyl_unary",
    "format_value", "pyl_getattr", "pyl_trygetattr", "pyl_lookup_attr",
    "pyl_setattr", "pyl_delattr", "pyl_getitem", "pyl_setitem", "pyl_delitem",
    "pyl_truthy", "pyl_len", "pyl_iternext", "pyl_getiter", "pyl_resume",
    "gc_check", "gc_safepoint", "gc_safepoint_blocked", "gc_collect",
    "gc_full", "gc_minor", "pyl_gc_poll",
]
REENTRY_RE = re.compile(r"\b(?:" + "|".join(REENTRY) + r")\s*\(")
GUARD_RE = re.compile(r"\bRoot\s*<[^;{}()]*>\s+([A-Za-z_]\w*)\s*\(\s*\*?vm\s*,\s*([A-Za-z_]\w*)\s*\)")
ANCHOR_RE = re.compile(r"\bRoot\s*<[^;{}()]*>\s+([A-Za-z_]\w*)\s*\(\s*RootLocalTag\{\}\s*,\s*\*?vm\s*,\s*([^)]*)\)")
KEEP_RE = re.compile(r"\.keep\s*\(")


def strip_line_comment(s: str) -> str:
    i = s.find("//")
    return s[:i] if i >= 0 else s


def brace_delta(s: str) -> int:
    s = strip_line_comment(s)
    # 粗略去掉字符串字面量（只处理不嵌套的引号）
    s = re.sub(r'"([^"\\]|\\.)*"', '""', s)
    s = re.sub(r"'([^'\\]|\\.)*'", "''", s)
    return s.count("{") - s.count("}")


def find_scope(lines, idx):
    """返回声明所在块的 (start, end) 行号（近似：向前找最近块开口，向后配平）。"""
    depth = 0
    start = idx
    # 向前找最近一个“开口后到声明行仍为正”的块
    for j in range(idx, max(-1, idx - 200), -1):
        depth += brace_delta(lines[j])
        if depth > 0:
            start = j
            break
    depth = 0
    end = min(len(lines) - 1, idx + 300)
    for j in range(start, end + 1):
        depth += brace_delta(lines[j])
        if j >= idx and depth <= 0:
            end = j
            break
    return start, end


def check_file(path: Path, fails):
    rel = path.relative_to(ROOT)
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except Exception as ex:
        # 非 UTF-8 不能静默跳过（审计-15 H-17 fail-closed）
        fails.append(f"{rel}:0: 无法按 UTF-8 读取源文件：{ex}")
        return
    for i, ln in enumerate(lines):
        if KEEP_RE.search(ln):
            fails.append(f"{rel}:{i+1}: RootScope::keep 已删除——改用 pin()/slot()/keep_nonmoving()")
        m = GUARD_RE.search(ln)
        if m:
            guard, ident = m.group(1), m.group(2)
            if ident in CONST_IDS:
                continue
            if "// pinlocal:" in ln or "// nonmoving:" in ln:
                continue
            start, end = find_scope(lines, i)
            first_reentry = None
            for j in range(i + 1, end + 1):
                code = strip_line_comment(lines[j])
                if REENTRY_RE.search(code):
                    first_reentry = j
                    break
            if first_reentry is None:
                continue
            # 首个重入调用本行的实参在调用前求值，pin 已生效——从下一行起才算“之后”。
            # 同一行多个重入调用（dict_get(...) && dict_set(...)）由人工复核，不在 grep 级硬判。
            for j in range(first_reentry + 1, end + 1):
                code = strip_line_comment(lines[j])
                if "// pinlocal:" in lines[j] or "// nonmoving:" in lines[j]:
                    continue
                if re.search(rf"\b{re.escape(ident)}\b", code):
                    fails.append(
                        f"{rel}:{j+1}: Root {guard} 之后仍直接使用 '{ident}'"
                        f"（重入调用自 L{first_reentry+1}）——改用 {guard}.get()/Root 地址锚"
                    )
        lm = ANCHOR_RE.search(ln)
        if lm:
            expr = lm.group(2).strip()
            if not re.fullmatch(r"[A-Za-z_]\w*", expr):
                fails.append(
                    f"{rel}:{i+1}: Root 地址锚 {lm.group(1)} 的实参不是简单局部变量（{expr}）"
                    f"——指针到临时量会悬垂"
                )


def diff_added_lines():
    """当前工作区 vs HEAD（含 staged+unstaged）的新增行：{relpath: set(line)}；
    未跟踪文件全量纳入；git 不可用返回 None（调用方 fail-closed）。"""
    try:
        # 与 HEAD 比较含 staged+unstaged；旧 blob 可能是历史编码，仅解析 diff 头/行号，
        # 用 replace 解码输出不影响行号；被检查的源文件本身仍严格 UTF-8。
        out = subprocess.check_output(
            ["git", "diff", "HEAD", "--unified=0", "--", "src"],
            cwd=str(ROOT), stderr=subprocess.DEVNULL,
        ).decode("utf-8", errors="replace")
        untracked = subprocess.check_output(
            ["git", "ls-files", "--others", "--exclude-standard", "--", "src"],
            cwd=str(ROOT), stderr=subprocess.DEVNULL,
        ).decode("utf-8", errors="replace")
    except Exception:
        return None
    added = {}
    cur = None
    for ln in out.splitlines():
        if ln.startswith("+++ b/"):
            cur = ln[6:]
            added.setdefault(cur, set())
        elif ln.startswith("@@") and cur:
            m = re.search(r"\+(\d+)(?:,(\d+))?", ln)
            if not m:
                continue
            start = int(m.group(1))
            n = int(m.group(2) or "1")
            for x in range(start, start + n):
                added[cur].add(x)
    for rel in untracked.splitlines():
        rel = rel.strip().replace("\\", "/")
        if not rel:
            continue
        fp = ROOT / rel
        try:
            count = len(fp.read_text(encoding="utf-8").splitlines())
        except Exception:
            count = 1
        added.setdefault(rel, set()).update(range(1, count + 1))
    return added


def main():
    strict = "--strict" in sys.argv
    diff_only = "--diff" in sys.argv
    added = diff_added_lines() if diff_only else None
    if diff_only and added is None:
        print("== pin_check: FAIL (git diff unavailable) ==")
        return 1
    files = sorted(list(SRC.rglob("*.cpp")) + list(SRC.rglob("*.h")))
    fails = []
    for f in files:
        check_file(f, fails)
    hard = [x for x in fails if "RootScope::keep 已删除" in x or "无法按 UTF-8" in x]
    if diff_only and added is not None:
        # 只把“新增行”上的 P1/L1 视为门禁失败；旧存量仅统计。
        def is_new(msg):
            m = re.match(r"(src[\\/][^:]+):(\d+):", msg)
            if not m:
                return False
            rel = m.group(1).replace("\\", "/")
            return int(m.group(2)) in added.get(rel, set())
        gate = hard + [x for x in fails if is_new(x)]
        legacy = [x for x in fails if x not in gate]
        for x in gate:
            print(x)
        if legacy:
            print(f"== pin_check: {len(legacy)} legacy issue(s) (not gating; --strict to fail) ==")
        if gate:
            print(f"== pin_check: {len(gate)} gating issue(s) ==")
            return 1
        print("== pin_check: PASS (diff) ==")
        return 0
    if fails:
        for x in fails:
            print(x)
        print(f"== pin_check: {len(fails)} issue(s) ==")
        return 1 if strict else 0
    print("== pin_check: PASS ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
