#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""指针生命周期卫生门禁（2026-11-23 审计修复轮配套）。

三类启发式检查（对 src/ 全量 C++ 源）：
  P1(fail)  delete/free/fclose 释放后未置空，且同函数内后续仍引用该指针
            ——悬垂使用/双删风险（用户"删除后赋 nullptr"基础纪律的机制化）
  P3(fail)  vm.alloc_fn 的 realloc 形态结果直接覆写旧指针变量
            ——失败即丢旧块（list_make_room 历史形态）
  P2(info)  类成员裸指针无 NSDMI（= nullptr / {} 缺失）
            ——GC 结构体按"构造点字段全初始化"约定走人工审计，此处仅提示

用法：python tools/check_ptr_hygiene.py [--strict]（--strict 时 P2 也计入失败）
退出码：有 P1/P3 命中 → 1。
"""
import re
import sys
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
STRICT = "--strict" in sys.argv

RELEASE_RE = re.compile(r"\b(free|fclose)\s*\(\s*([A-Za-z_]\w*)\s*\)|\bdelete\s+(?! \()([A-Za-z_]\w*)\s*;|\bdelete\s*\[\]\s+([A-Za-z_]\w*)\s*;")
ALLOC_RE = re.compile(r"\b(\w+)\s*=\s*\([^)]*\)\s*vm\s*\.\s*alloc_fn\s*\([^;]*?\b\1\b[^;]*\)")
NULLIFY_RE = re.compile(r"^\s*(?:if\s*\(\s*!?\s*\w+\s*\)\s*)?\w+(?:\.\w+|->\w+)?\s*=\s*(?:nullptr|NULL|0)\s*;")
MEMBER_RE = re.compile(r"^\s+(?!return\b|delete\b|throw\b|case\b|else\b|co_return\b|co_yield\b)(?:const\s+)?(?:unsigned\s+|struct\s+)?[\w:]+\s*\*\s*\*?\s*([A-Za-z_]\w*)\s*;\s*(?://.*)?$")
CLASS_RE = re.compile(r"^\s*(?:class|struct)\s+\w+[^;]*\{")
# P1 免报：释放即函数尾/仅注释（后续引用只出现在同一语句行内）
SKIP_TOKENS = {"this", "p", "q"}  # 过短名不单独豁免——按位置判断


def function_spans(lines):
    """启发式切函数：'{' 开块且所在行或前行含 '('（函数签名特征）。

    2026-11-24 重大修复：原版要求深度 0→1 起点——`namespace pyl {` 内的一切函数
    （即 src/core|runtime|vm 的全部运行时代码）从不入跨度，P1/P3 对其一直空转
    （报 0 是真空）。改为：任意深度可开函数跨度（排除 namespace/class 等关键字行），
    记起始深度，深度回退到起始值即闭合。
    计深前剥离注释与字符串/字符字面量（防消息文本内花括号带偏深度）。"""
    spans = []
    depth = 0
    start = None
    start_depth = 0
    sig = False
    for i, raw in enumerate(lines):
        ln = strip_code(raw)
        if ln.lstrip().startswith("#"):
            continue  # 预处理行不参与签名/深度（#if defined(..) 的括号会误置 sig）
        sig = sig or ("(" in ln)
        for ch in ln:
            if ch == "{":
                if start is None and sig and "(" in ln and \
                        not re.match(r"\s*(namespace|extern|class|struct|enum|union)\b", ln) and \
                        not re.match(r"\s*(if|for|while|switch|else|do)\b", ln):
                    start = i
                    start_depth = depth
                depth += 1
            elif ch == "}":
                depth -= 1
                if start is not None and depth == start_depth:
                    spans.append((start, i))
                    start = None
                    sig = False
                if depth == 0:
                    sig = False
        if depth == 0 and ln.strip().endswith(";"):
            sig = False
    return spans


def strip_code(ln, state=None):
    """去注释（含 /* */ 跨行状态）+ 去字符串/字符字面量内容。
    state 为长度 1 的 list（[in_block_comment]），跨行保持。"""
    if state is None:
        state = [False]
    out = []
    i, n = 0, len(ln)
    while i < n:
        ch = ln[i]
        if state[0]:
            if ch == "*" and i + 1 < n and ln[i + 1] == "/":
                state[0] = False
                i += 2
                continue
            i += 1
            continue
        if ch == "/" and i + 1 < n and ln[i + 1] == "*":
            state[0] = True
            out.append(" ")
            i += 2
            continue
        if ch == "/" and i + 1 < n and ln[i + 1] == "/":
            break
        if ch == '"' or ch == "'":
            q = ch
            i += 1
            while i < n and ln[i] != q:
                i += 2 if ln[i] == "\\" else 1
            out.append(q + q)
            i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def strip_comment(ln):
    return ln.split("//", 1)[0] if "//" in ln else ln


def check_file(path):
    p1, p3, p4, p2 = [], [], [], []
    raw = path.read_text(encoding="utf-8").splitlines()  # 严格 UTF-8（H-17 fail-closed）
    st = [False]
    lines = [strip_code(r, st) for r in raw]  # 统一剥离注释/字符串后再分析
    spans = function_spans(lines)

    for a, b in spans:
        body = [(i, lines[i]) for i in range(a, b + 1)]
        # 行级块深表（函数体开行记 1）。首行自身记 0：单行函数体（如 `~T() { free(p); }`）
        # 的释放语句就落在首行，缺这一项即 KeyError（2026-11-25 实锤）
        depth_before = {a: 0}
        cur = 1
        for k in range(a + 1, b + 1):
            c = strip_code(lines[k])
            depth_before[k] = cur
            cur += c.count("{") - c.count("}")

        # P1：释放点扫描。支配近似：释放块内(≥块深)的后续引用恒计；块外引用
        # 仅当释放块正常 fallthrough（无 return/throw/pyl_error 拦截）时计。
        for idx, (i, ln) in enumerate(body):
            for m in RELEASE_RE.finditer(ln):
                name = m.group(2) or m.group(3) or m.group(4)
                if not name or name == "this":
                    continue
                c0 = strip_code(lines[i])
                if "~" in lines[i]:
                    continue  # 单行内联析构体（析构在执行点晚于文本位置，不可按线性后续判悬垂）
                opens, closes = c0.count("{"), c0.count("}")
                same_line_block = opens > 0 and closes > 0
                blk = depth_before[i] + (1 if same_line_block else 0)
                # 释放块出口 = 深度首次降回 blk-1 之下
                exit_j = b + 1
                for j in range(i + 1, b + 1):
                    if depth_before[j] < blk:
                        exit_j = j
                        break
                # 块内（或同块深）是否拦死（return/pyl_error/throw/abort）
                noreturn = True
                for j in range(i, min(exit_j, b + 1)):
                    l2 = strip_code(lines[j])
                    if re.search(r"\b(return|pyl_error|pyl_throw|codec_err|zthrow|abort|exit)\b", l2):
                        noreturn = False
                        break
                cleared = False
                used = False
                for j in range(i + 1, b + 1):
                    l2 = strip_code(lines[j])
                    if NULLIFY_RE.match(l2) and name in l2.split("=")[0]:
                        if not used:
                            cleared = True  # 释放后未使用即置空：不是 P1
                        break
                    if re.search(r"\b" + re.escape(name) + r"\b", l2):
                        inside = j < exit_j
                        if not inside and not noreturn:
                            cleared = True  # 块外代码不被释放路径支配
                            break
                        if re.search(r"\b" + re.escape(name) + r"\b\s*=[^=]", l2):
                            if not used:
                                cleared = True  # 使用前换持（重新赋值）
                            break
                        used = True
                if used and not cleared:
                    p1.append((i + 1, name, ln.strip()[:90]))
        # P3：alloc_fn 覆写旧指针
        for i, ln in body:
            for m in ALLOC_RE.finditer(ln):
                p3.append((i + 1, m.group(1), ln.strip()[:90]))

        # P4（2026-11-24 GC 中止定谳轮）：vm.alloc_fn 结果未判空即解引用——分配失败
        # （NULL）路径直接写/读即访问违例（slice_container 偏移表历史形态；应改走
        # pyl_realloc_checked 或显式判空后使用）。P3 的覆写形态由 P3 报，此处只管
        # "取结果→先解引用后判空/全程无判空"
        for i, ln in body:
            for m in re.finditer(r"(\w+)\s*=\s*(?:\([^)]*\)\s*)?vm\s*\.\s*alloc_fn\s*\(", ln):
                name = m.group(1)
                if "// nonull:" in ln:
                    continue
                checked = False
                for j in range(i + 1, min(i + 13, b + 1)):
                    l2 = strip_code(lines[j])
                    if re.search(rf"if\s*\(\s*(!\s*)?(?:\w+(?:->|\.)\s*)*\b{re.escape(name)}\b", l2) or \
                            re.search(rf"\b{re.escape(name)}\b\s*==\s*(?:nullptr|NULL|0)\b", l2) or \
                            re.search(r"\b(?:nullptr|NULL|0)\b\s*==\s*" + re.escape(name), l2):
                        checked = True
                        break
                    if re.search(rf"(?:->|\[)\s*$", l2) or \
                            re.search(rf"\b{re.escape(name)}\s*(?:->|\[)", l2) or \
                            re.search(rf"(?:memcpy|memset|memmove)\s*\([^;]*\b{re.escape(name)}\b", l2):
                        p4.append((i + 1, name, ln.strip()[:90]))
                        break
                    if re.search(rf"\b{re.escape(name)}\s*=[^=]", l2):
                        break  # 换持

    # P2：类成员裸指针无 NSDMI（class 体内）
    in_class = 0
    for i, ln in enumerate(lines):
        if CLASS_RE.match(strip_comment(ln)):
            in_class += 1
            continue
        if in_class:
            if strip_comment(ln).strip().startswith("}"):
                in_class -= 1
                continue
            m = MEMBER_RE.match(ln)
            if m and "= nullptr" not in ln and "= {}" not in ln and "(" not in ln:
                p2.append((i + 1, m.group(1), ln.strip()[:90]))
    return p1, p3, p4, p2


def main():
    total_fail = 0
    files = sorted(p for p in (ROOT / "src").rglob("*") if p.suffix in (".cpp", ".h"))
    for f in files:
        rel = f.relative_to(ROOT)
        try:
            p1, p3, p4, p2 = check_file(f)
        except UnicodeDecodeError as ex:
            print(f"P1 {rel}:0 无法按 UTF-8 读取源文件：{ex}")
            total_fail += 1
            continue
        for ln, name, code in p1:
            print(f"P1 {rel}:{ln} 悬垂/双删风险：释放 '{name}' 后未置空仍被引用 | {code}")
        for ln, name, code in p3:
            print(f"P3 {rel}:{ln} alloc_fn 覆写旧指针：'{name}' 失败即丢旧块 | {code}")
        for ln, name, code in p4:
            print(f"P4 {rel}:{ln} alloc_fn 结果未判空即解引用：'{name}'（NULL 路径访问违例）| {code}")
        for ln, name, code in p2:
            print(f"P2 {rel}:{ln} 成员裸指针无 NSDMI（信息级）：'{name}' | {code}")
        total_fail += len(p1) + len(p3) + len(p4) + (len(p2) if STRICT else 0)
    print(f"== check_ptr_hygiene: P1/P3/P4={total_fail} "
          f"({'FAIL' if total_fail else 'PASS'}{' +strict' if STRICT else ''}) ==")
    return 1 if total_fail else 0


if __name__ == "__main__":
    sys.exit(main())
