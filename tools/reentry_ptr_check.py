#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""reentry_ptr_check.py — P0 内核 VM 重入裸指针静态检查。

背景（2026-12-15 审核 P0）：
  多个 native 入口持有可移动 GC 对象裸指针（Dict*/List*/Instance*/Bound*/Function* 等），
  在跨过一次"可重入调用"（dict_get/dict_set/pyl_call*/pyl_pcall*/pyl_resume/gc_poll/
  pyl_hash/pyl_eq/gc_safepoint_blocked）之后仍直接解引用 → 调用内可跑用户 __hash__/__eq__/
  脚本并触发移动 GC，旧地址悬垂（UAF）。

规则（关键词/作用域启发式，基线零误报优先）：
  - 扫描内核核心层全部 C++ 源：src/vm/*.cpp、src/core/*.cpp、src/runtime/*.cpp
        （2026-12-17 Phase 2 契约门禁扩围：此前仅 vm.cpp/object.cpp/loadlib.cpp）
  - 变量集合 = 函数形参/函数体内声明的可移动 GC 指针类型（与 gc_type_movable 同步：
        BigInt/Int64/Dict/Tuple/List/Set/Instance/Range/Slice/Iter/NatIter/Super/DictView/
        MappingProxy/ByteArray/Array/Function/Bound/Wrapper/Str/Bytes）；
  - 若变量在可重入调用后（同一块/同一分支内）被 `v->`、`v[i]` 或 `v_ptr(v)` 解引用，
    且期间没有重新赋值、Root<Value>/RootScope::Slot 或地址锚根/gc_pin 刷新 → 报；
  - Rule 2 派生数据指针：从 `->data/->items/->entries/->slots/...` 取出的
    `char*/uint8_t*/Value*/Entry*` 等本地指针，跨重入调用后仍解引用/传给 mem* → 报
    （`// nonmoving: 理由` 可豁免经证明不搬的窗口）；
  - 禁止已退役旧根原语（`PinGuard`/`Rooted` 与地址锚根前身类型）出现在内核源；
  - 忽略函数签名行、`return <可重入调用>` 行（直接返回不再有后续解引用）、
    `else`/`case`/`default` 分支边界；`*_plain` 与 `dict_del_int_no_rehash` 是已证明
    键不可重入的纯快路径（见 obj_dict.cpp 注释），整体豁免。

用法：
  python -X utf8 tools/reentry_ptr_check.py
退出码：0=PASS；1=发现疑似裸指针跨重入路径。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCAN_FILES = (
    sorted((ROOT / "src" / "vm").glob("*.cpp"))
    + sorted((ROOT / "src" / "core").glob("*.cpp"))
    + sorted((ROOT / "src" / "runtime").glob("*.cpp"))
)

# 可移动 GC 指针类型（全量：与 gc.cpp gc_type_movable 同步；非移动 Type/Proto/Module/
# Coroutine/Upvalue/Native 等不在此）。
MOV = (r"(?:BigInt|Int64|Dict|Tuple|List|Set|Instance|Range|Slice|Iter|NatIter|Super|DictView|"
       r"MappingProxy|ByteArray|Array|Function|Bound|Wrapper|Str|Bytes)")
DECL_RE = re.compile(rf"\b{MOV}\s*\*\s*&?\s*([A-Za-z_]\w*)")
# dict_find_index_str 在 !generic 时是纯 memcmp 快路径，调用点均先判 generic，
# 不列入可重入触发集合（generic 分支走 dict_get/set/del 会另行命中）。
REENTRY_RE = re.compile(
    r"\b(?:dict_(?:get|set|del)(?!_str_internal\b|_str_view\b|_at\b)\w*|set_(?:add|has|del|contains|discard|pop)\w*|"
    r"pyl_call(?:_kw)?|pyl_pcall(?:_native)?|pyl_resume|gc_poll|pyl_gc_poll|"
    r"gc_full|gc_minor|gc_collect|gc_check|gc_safepoint\w*|"
    r"pyl_hash|pyl_eq|pyl_ne|pyl_cmp|pyl_arith|pyl_unary|pyl_contains|pyl_truthy|pyl_len|"
    r"pyl_getattr(?:_impl)?|pyl_trygetattr|pyl_setattr|pyl_delattr|pyl_getitem|pyl_setitem|pyl_delitem|"
    r"pyl_strvalue|pyl_repr|pyl_lookup_attr|type_find_attr\w*|"
    r"pyl_getiter|pyl_iternext\w*|pyl_descr_\w+_call|descr_\w+_call|"
    r"create_class_impl|inst_attr_get|pyl_desc_get_call|pyl_desc_set_call)\s*\("
)
CTRL_RE = re.compile(
    r"^\s*(?:if|for|while|switch|else|do|try|catch|namespace|extern|struct|enum)\b"
)
# 派生数据指针（Rule 2）：从可搬对象字段取出的内部指针，跨重入会随父对象搬迁/重排悬垂。
DERIVED_RHS_RE = re.compile(
    r"(?:->\s*(?:data|items|entries|slots|index|buf|limbs|inline_items|inline_slots|inline_)\b"
    r"|\.\s*(?:data|items|entries)\s*\()"
)
DERIVED_ASSIGN_RE = re.compile(
    r"\b(?:const\s+)?(?:unsigned\s+)?(?:char|uint8_t|int8_t|uint16_t|int16_t|uint32_t|int32_t|"
    r"uint64_t|int64_t|Value|Entry|ShapeEdge|Str|Bytes|ByteArray|List|Dict)\s*\*+\s*"
    r"(?:const\s+)?([A-Za-z_]\w*)\s*=\s*([^;]+);"
)
DERIVED_USE_RE = re.compile(r"\[|->|\bmemcpy\s*\(|\bmemmove\s*\(|\bmemset\s*\(|\bfwrite\s*\(")
WHITELIST_FUNCS = {
    # 仅处理 dict_key_plain(k) 为真的不可重入键（无非 str 实例键，pyl_hash/pyl_eq 不跑用户代码）
    "dict_get_plain",
    "dict_upsert_plain",
    "dict_find_index_plain",
    "dict_del_plain",
    "dict_del_int_no_rehash",
    # dict_key_copyable(k) 限定为 hash_plain/pyl_eq 不分配不跑用户代码的键类型（非 ptr/str/bytes/int/bigint/range/memview）
    "dict_merge_plain",
}


def split_functions(text):
    """函数块切分：[(header, body, start_line)]（body 首行=header）。"""
    funcs, depth, buf, header, start = [], 0, None, None, 0
    for lineno, line in enumerate(text.splitlines(), 1):
        if buf is None:
            opens = line.count("{") - line.count("}")
            if (opens > 0 and "(" in line and ")" in line
                    and not CTRL_RE.match(line) and not line.rstrip().endswith(";")):
                buf, header, start, depth = [line], line, lineno, opens
                continue
        else:
            buf.append(line)
            depth += line.count("{") - line.count("}")
            if depth <= 0:
                funcs.append((header, "\n".join(buf), start))
                buf, depth = None, 0
    return funcs


def fn_name(header):
    m = re.search(r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*$", header.split("{")[0])
    return m.group(1) if m else "?"


def refreshed(var, code):
    """变量本轮是否被重新赋值/挂根（足以让后续使用重新取得搬迁后地址）。"""
    if re.search(rf"\b{re.escape(var)}\s*=(?!=)", code):
        return True
    if re.search(rf"\bRoot\s*<[^;]+>\b[^;]*\b{re.escape(var)}\b", code):
        return True
    if re.search(rf"\bRootLocalTag\b[^;]*\b{re.escape(var)}\b", code):
        return True
    if re.search(rf"\b(?:scope|rs)\.(?:pin|slot)\s*\([^)]*\b{re.escape(var)}\b", code):
        return True
    if re.search(rf"gc_pin\s*\([^)]*\b{re.escape(var)}\b", code):
        return True
    return False


def scan_file(path):
    hits = []
    text = path.read_text(encoding="utf-8", errors="replace")
    rel = path.relative_to(ROOT)
    for header, body, start in split_functions(text):
        fname = fn_name(header)
        if fname in WHITELIST_FUNCS:
            continue
        hdr = header.split("{")[0]
        pm = re.search(r"\(([^)]*)\)", hdr)
        vars_ = set()
        if pm:
            vars_.update(m.group(1) for m in DECL_RE.finditer(pm.group(1)))
        lines = body.splitlines()
        active = {}  # var -> (reentry_line_idx, block_depth)
        ddecl = {}   # derived var -> declaration/assignment line idx
        dactive = {} # derived var -> (reentry_line_idx, block_depth)
        depth = 0
        for i, ln in enumerate(lines):
            code = ln.split("//")[0].strip()
            # 分支边界：else/case/default 是互斥路径，不能把上分支的重入带到下分支。
            if re.match(r"^(?:case\b|default\s*:)", code) or re.match(r"^}?\s*else\b", code):
                active.clear()
                dactive.clear()
            newdepth = depth + code.count("{") - code.count("}")
            if active:
                for v in [v for v, (_, bd) in active.items() if bd > max(newdepth, 0)]:
                    active.pop(v, None)
            if dactive:
                for v in [v for v, (_, bd) in dactive.items() if bd > max(newdepth, 0)]:
                    dactive.pop(v, None)
            if i == 0 or not code:  # 函数签名行 / 空行
                depth = max(newdepth, 0)
                continue
            if "// nopin" in ln or "// pinlocal" in ln or "// nonmoving" in ln:
                depth = max(newdepth, 0)
                continue
            for dm in DECL_RE.finditer(code):
                vars_.add(dm.group(1))
            for v in list(vars_):
                if refreshed(v, code):
                    active.pop(v, None)
            # Rule 2 派生数据指针：记录来源，赋值/重声明会刷新声明位置。
            for dm in DERIVED_ASSIGN_RE.finditer(code):
                dv, rhs = dm.group(1), dm.group(2)
                dactive.pop(dv, None)
                if DERIVED_RHS_RE.search(rhs):
                    ddecl[dv] = i
            for dv in list(ddecl):
                if re.search(rf"(?<![.\w>]){re.escape(dv)}\s*=(?!=)", code):
                    dactive.pop(dv, None)
                    if DERIVED_RHS_RE.search(code.split("=", 1)[-1]):
                        ddecl[dv] = i
            # `return reentry(...)` / `if (cond) return reentry(...)` 结束后无后续解引用；不置活跃。
            is_return = bool(re.search(r"\breturn\b", code))
            if REENTRY_RE.search(code) and not is_return:
                for v in vars_:
                    # 本行把 v 赋成调用结果/新值：行后 v 已是新值，不算旧裸指针跨重入。
                    if re.search(rf"\b{re.escape(v)}\s*=(?!=)", code):
                        continue
                    active.setdefault(v, (i, depth))
                for dv in ddecl:
                    if re.search(rf"(?<![.\w>]){re.escape(dv)}\s*=(?!=)", code):
                        continue
                    dactive.setdefault(dv, (i, depth))
            else:
                for v in list(active):
                    if (re.search(rf"(?<![.\w>]){re.escape(v)}\s*->", code)
                            or re.search(rf"v_ptr\s*\(\s*{re.escape(v)}\s*\)", code)
                            or re.search(rf"(?<![.\w>]){re.escape(v)}\s*\[", code)):
                        hits.append(
                            f"{rel}:{start + i}: {fname}: '{v}' 在重入调用（L{start + active[v][0]}）"
                            f"之后仍直接使用——需 Root 守卫/重新赋值后重取"
                        )
                        active.pop(v, None)
                for dv in list(dactive):
                    if not re.search(rf"(?<![.\w>]){re.escape(dv)}\b", code):
                        continue
                    # 仅指针身份比较（==/!=）不解引用，安全。
                    if re.search(rf"(?:==|!=)\s*{re.escape(dv)}\b|\b{re.escape(dv)}\s*(?:==|!=)", code):
                        continue
                    if DERIVED_USE_RE.search(code):
                        hits.append(
                            f"{rel}:{start + i}: {fname}: 派生指针 '{dv}'（声明 L{start + ddecl.get(dv, 0)}）"
                            f" 在重入调用（L{start + dactive[dv][0]}）之后仍使用——需每次从根对象重取字段"
                        )
                        dactive.pop(dv, None)
            depth = max(newdepth, 0)
    return hits


OBSOLETE_ROOT_RE = re.compile(r"\b(?:Local" + r"Pin|PinGuard|Rooted)\b")


def main():
    fails = []
    for f in SCAN_FILES:
        if not f.exists():
            fails.append(f"缺少扫描文件：{f}")
            continue
        fails.extend(scan_file(f))
        txt = f.read_text(encoding="utf-8", errors="replace")
        for i, ln in enumerate(txt.splitlines(), 1):
            if OBSOLETE_ROOT_RE.search(ln.split("//")[0]):
                fails.append(f"{f.relative_to(ROOT)}:{i}: 使用已退役根原语，改用 Root<T>/Handle<T>/RootScope/地址锚根")
    if fails:
        print("reentry_ptr_check: FAIL")
        for x in fails:
            print("  🔴", x)
        return 1
    print(f"reentry_ptr_check: PASS ({len(SCAN_FILES)} kernel files, 0 findings)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
