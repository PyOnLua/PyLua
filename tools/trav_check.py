#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""trav_check.py — GC traverse 覆盖离线核查（param_names 事故类结构性检测）

背景（2026-11-23 防线强化轮 P2）：2026-11-22 撤 strtab 根事故中，Proto.param_names
（bind_args 读的裸 Str** 数组）不在 gc_trav_proto 清单——靠驻留串恒活隐形，撤根后
suite kw 绑定全线崩。此类缺陷的共同形态：**结构体的指针/Value 字段未被对应
gc_trav_* 函数覆盖**。本脚本在源码层做 grep 级 diff：

  1. 解析 src/pyl.h 中含 `GCObject h;` 的托管结构体，抽取 GC 引用候选字段
     （Value 字段、指向托管类型/Value/Entry/ICSlot 的指针字段）；
  2. 解析 src/core/gc.cpp 的 gc_trav_* 函数体（按 `(StructName*)o` 强转归属），
     逐字段做词边界匹配；
  3. 注册表（gc_register_type）中 trav_none 的 tag 反向验证：对应结构体必须
     零 GC 引用候选字段；
  4. 未覆盖且不在白名单 → 报告并以退出码 1 失败（可挂 CI）。

非 GC 指针（FILE*/void*/原生数组/函数指针/非托管类型指针）自动豁免但列出备查。
白名单（有意不 traverse 的字段+理由）见下方 WHITELIST。用法：python tools/trav_check.py
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PYL_H = ROOT / "src" / "pyl.h"
GC_CPP = ROOT / "src" / "core" / "gc.cpp"

# tag → 结构体名（gc_register_type(T_X, ...) 的 T_X 映射；仅 trav_none 反查用）
TAG_STRUCT = {
    "T_STR": "Str", "T_LIST": "List", "T_DICT": "Dict", "T_TUPLE": "Tuple",
    "T_INT64": "Int64", "T_RANGE": "Range", "T_SLICE": "Slice", "T_BIGINT": "BigInt",
    "T_PROTO": "Proto", "T_FUNCTION": "Function", "T_NATIVE": "Native",
    "T_BOUND": "Bound", "T_WRAPPER": "Wrapper", "T_UPVAL": "Upvalue",
    "T_TYPE": "Type", "T_INSTANCE": "Instance", "T_MODULE": "Module",
    "T_COROUTINE": "Coroutine", "T_ITER": "Iter", "T_SET": "Set",
    "T_BYTES": "Bytes", "T_BYTEARRAY": "ByteArray", "T_FILE": "File",
    "T_REGEX": "Regex", "T_REMATCH": "ReMatch", "T_DICTVIEW": "DictView",
    "T_SUPER": "Super", "T_WEAKREF": "WeakRef", "T_PLUGIN": "PluginObj",
    "T_CHANNEL": "Channel", "T_THREAD": "ThreadH",
}

# 有意不 traverse 的 (结构体, 字段) → 理由。新增豁免必须写理由（复核用）。
WHITELIST = {
    ("Upvalue", "next_open"): "open 链本体经 vm.open_upvals 根链逐节点挂（gc_mark_roots）",
    ("WeakRef", "next"): "weak 链由 sweep/weak_pending 管辖（gc.cpp 摘链逻辑遍历）",
    ("WeakRef", "referent"): "弱引用语义本体：强遍历即 referent 永不死；存活性由 "
    "gc_clear_weakrefs 清扫相位经专用路径判定（弱键表/WKD 同族）",
    ("Coroutine", "prev"): "恢复者链：协程全体经 co_roots 注册表每轮 mark_obj_gray 强保活"
    "（永续重扫设计），prev 所指协程必活；唯一读取点=YIELD 返回路径（此刻恢复者必在执行链上）",
}

# 指针基类型属于以下集合 → GC 引用候选（连同 Value 标量字段）
GC_PTR_BASES = {"Value", "Entry", "ICSlot"}  # 其余按是否托管类型判定


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def parse_managed_structs(h_text: str):
    """返回 {结构体名: [(字段名, 类型串), ...]}，仅含 `GCObject h;` 的托管体。"""
    structs = {}
    for m in re.finditer(r"\bstruct\s+(\w+)\s*\{", h_text):
        name = m.group(1)
        depth, i = 1, m.end()
        while i < len(h_text) and depth:
            if h_text[i] == "{":
                depth += 1
            elif h_text[i] == "}":
                depth -= 1
            i += 1
        body = strip_comments(h_text[m.end():i - 1])
        if "GCObject h;" not in body.replace("\n", " "):
            continue  # 非托管（CallInfo/Entry/ICSlot/StrBuf/GC/...）
        fields = []
        for decl in body.split(";"):
            decl = " ".join(decl.split())
            if not decl or decl.strip() == "GCObject h":
                continue
            dm = re.match(r"^(?:const\s+)?([A-Za-z_]\w*(?:\s*\*)*)\s+(.+)$", decl)
            if not dm:
                continue
            typ = dm.group(1).replace(" ", "")
            for fname in dm.group(2).split(","):
                fname = fname.strip()
                fname = re.sub(r"\[.*$", "", fname).strip()  # 柔性数组去 [ ]
                if re.fullmatch(r"\w+", fname):
                    fields.append((fname, typ))
        structs[name] = fields
    return structs


def classify(fieldname: str, typ: str, managed: set):
    """字段分类：'gc'（GC 引用候选）/ 'raw'（非 GC 指针，备查）/ None（标量，忽略）"""
    if not typ.endswith("*"):
        return "gc" if typ == "Value" else None
    base = typ.rstrip("*")
    if base in GC_PTR_BASES or base in managed:
        return "gc"
    return "raw"


def parse_trav_bodies(gc_text: str):
    """返回 (结构体名→trav 函数体, trav_none 注册的 tag 列表)。"""
    bodies = {}
    for m in re.finditer(r"static\s+void\s+(gc_trav_\w+)\s*\([^)]*\)\s*\{", gc_text):
        fn = m.group(1)
        depth, i = 1, m.end()
        while i < len(gc_text) and depth:
            if gc_text[i] == "{":
                depth += 1
            elif gc_text[i] == "}":
                depth -= 1
            i += 1
        body = gc_text[m.end():i - 1]
        cm = re.search(r"\((\w+)\s*\*\)\s*o", body)
        if cm:  # gc_trav_none 无强转、空体——不进表
            bodies[cm.group(1)] = body
    none_tags = [t for t, fn in re.findall(
        r'gc_register_type\((T_\w+),\s*"[^"]*",\s*(gc_trav_\w+)', gc_text)
        if fn == "gc_trav_none"]
    return bodies, none_tags


def main():
    h_text = strip_comments(PYL_H.read_text(encoding="utf-8", errors="replace"))
    gc_text = GC_CPP.read_text(encoding="utf-8", errors="replace")

    structs = parse_managed_structs(h_text)
    managed = set(structs)
    trav, none_tags = parse_trav_bodies(gc_text)

    print(f"托管结构体 {len(structs)} 个；trav_none 注册 tag {len(none_tags)} 个\n")
    fails, raw_notes = [], []

    for sname, fields in sorted(structs.items()):
        gc_fields = [(f, t) for f, t in fields if classify(f, t, managed) == "gc"]
        if not gc_fields:
            continue
        body = trav.get(sname)
        if body is None:
            fails.append(f"{sname}: 有 GC 引用候选字段但找不到 gc_trav_*（强转归属）函数体")
            continue
        for f, t in gc_fields:
            if re.search(rf"\b{f}\b", body):
                continue
            key = (sname, f)
            if key in WHITELIST:
                print(f"  [白名单] {sname}.{f} ({t}): {WHITELIST[key]}")
            else:
                fails.append(f"{sname}.{f} ({t}) 未见于 trav 函数体")

    for sname, fields in sorted(structs.items()):
        for f, t in fields:
            if classify(f, t, managed) == "raw":
                raw_notes.append(f"{sname}.{f} ({t})")

    for tag in none_tags:
        sname = TAG_STRUCT.get(tag)
        if not sname:
            fails.append(f"{tag}: 注册 trav_none 但 TAG_STRUCT 无映射（新 tag？补脚本表）")
            continue
        gc_fields = [f for f, t in structs[sname] if classify(f, t, managed) == "gc"]
        if gc_fields:
            fails.append(f"{tag}→{sname}: 注册 trav_none 但存在 GC 引用候选字段 {gc_fields}")

    print("\n---- 非 GC 指针字段（自动豁免，备查）----")
    for n in raw_notes:
        print(f"  {n}")

    if fails:
        print("\n==== 未覆盖（需处置：补 trav / 加白名单写理由）====")
        for f in fails:
            print(f"  🔴 {f}")
        print(f"\nFAIL: {len(fails)} 项")
        return 1
    print("\nPASS: 托管结构体 GC 引用字段全覆盖（白名单外零缺口）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
