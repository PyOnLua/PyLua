#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""trav_check.py — GC traverse 覆盖离线核查 + 构造窗防再发检查（R5-R8）

【R1-R4】GC traverse 覆盖（param_names 事故类结构性检测）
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

【R5-R8】防再发扩展（2026-11-23 计划 L4，悬垂审计修复轮 1211c4b 的静态执法）
  R5 _tmp 构造窗：2026-11-25 保活表轮起，同名构造函数（pyl_new_list 等）与 gc_alloc
     创建即入保活表，跨重入自动保活——R5 只查**不入表**的产物：pyl_new_*_tmp 与
     gc_alloc_tmp 赋值局部（含强转形态），活跃窗（定义→末次提及）内存在重入调用（可跑
     用户 __hash__/__eq__/__str__/__next__ 的入口，见 REENTRY_CALLS）而首个重入行之前
     无 var 级保护事件（gc_pin 提及该 var / Rooted/PinGuard/IterGuard 构造 /
     gc_pin_frame 水位 / 写入栈槽/寄存器/已根对象字段 / 首个重入行自身即挂入容器值位）
     → 报。字段写定义形态（`X->f = pyl_new_dict_tmp`）天然通过。豁免：行内
     `// nopin: 理由` 或 FUNC_WHITELIST（freeze 窗等，须写理由）。
     历史：R5 原查全部 pyl_new_{list,dict,set,bytearray}；R5b（2026-11-24 移除
     emergency GC）原判"再次构造分配"为危险行，现不变式"GC 只在安全点发生"，分配点
     不再是 GC 点，危险行只认重入调用。
  R6 迭代器（2026-11-25 退役）：原查 pyl_getiter 结果局部无根。现 pyl_getiter 建出的
     迭代器经 gc_alloc 入保活表、用户 __iter__ 的返回值经 pyl_call 收养——自动保活，
     规则无对象可查。
  R7 StrBuf：声明局部 StrBuf 的函数须有 pyl_sb_register/SbGuard（codec.cpp 文件
     级白名单=手工 free_buf 纪律；行内 `// nosb: 理由` 豁免；StrBuf 成员函数签名
     引用不算局部声明）。
  R8 OP 体裸 base 写：vm.cpp pylV_execute 内 `R(..) =` 作左值且同行含重入调用
     （注释行除外）→ 报（B 轨 dst 重载纪律执法）。

【R9-R11（2026-11-24 GC 中止定谳轮，用户裁定实施）——本轮实战缺陷的规则化】
  R9 _tmp 元组实参窗：pyl_new_tuple(vm, arr, n) 的实参数组/标量含**不入表**的 fresh
     值（由 _tmp 构造 / gc_alloc_tmp 直接填充、或引用"定义行含 _tmp 构造"的局部变量）
     而填充与元组创建之间无 pin/Rooted/PinGuard → 报。历史根因族=make_exc（args 元组
     自身 gc_alloc 失败的 emergency GC 扫走 fresh 消息串——2026-11-24 移除 emergency GC
     后纯分配窗不再成立，R9_HAZARD_CALL 收窄为重入调用）。pyl_int 不计入 hazard。
     2026-11-25 保活表轮：重入调用的返回值已自动收养入表，危险源只剩 _tmp 产物，
     R9_HAZARD_CALL 随之改为只认 _tmp 构造。豁免：函数体含 `// notupin: 理由`。
  R10 unpin 后使用：gc_unpin(摘根) 后被钉变量在函数内再出现"解引用（->/[）或
     位于含 GC 点的行" → 报（rsplit 形态）。2026-11-24 起 GC 点=重入调用
     （REENTRY_CALLS/R10_HAZARD_CALL）或安全点 gc_check；纯分配（list_push 的
     realloc、stack_grow）不再计入。豁免：行内 `// nouse: 理由`；重钉后视为已处置。
  R11 半建窗（弱形态）：裸 gc_alloc / gc_alloc_tmp 强转赋值后、下一个可失败分配
     （gc_alloc / gc_alloc_tmp / pyl_new_* / pyl_str_* / pyl_realloc_checked /
     vm.alloc_fn）之前，须有字段清写（X->f = nullptr/0/VAL_NONE，含 X->arr[i] = 0）或
     memset(X) 或 pin/Rooted——否则 emergency traverse/free 读垃圾字段（协程 base_ci
     关停崩溃形态）。与保活表无关（入不入表都要清字段），所以 gc_alloc_tmp 同样受检。
     🔴 已知边界：内联尾部槽（如 Function.upvals[0]）不是命名字段，模块闭包
     历史案**抓不到**（构造点自律清槽）。豁免：定义行 `// noclear: 理由`。
  R19 循环内重入无释放点——**已退役**（keep 表删除后无判定对象，见下方 R19/R20 退役说明）。
  R20 调度循环指令体须截断保活表——**已退役**（同上）。

启发式为 grep 级窗口判定，取舍=基线零误报优先；
src/compiler/ 整目录豁免（编译 freeze 窗契约）。
用法：python tools/trav_check.py / ./build.sh check
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PYL_H = ROOT / "src" / "pyl.h"
GC_CPP = ROOT / "src" / "core" / "gc.cpp"
# R14（冗余 pin：活窗内无 GC 点）——2026-11-25 存量清零后启用
R14_ENABLED = True

# tag → 结构体名（gc_register_type(T_X, ...) 的 T_X 映射；仅 trav_none 反查用）
TAG_STRUCT = {
    "T_STR": "Str", "T_LIST": "List", "T_DICT": "Dict", "T_TUPLE": "Tuple",
    "T_INT64": "Int64", "T_RANGE": "Range", "T_SLICE": "Slice", "T_BIGINT": "BigInt",
    "T_PROTO": "Proto", "T_FUNCTION": "Function", "T_NATIVE": "Native",
    "T_BOUND": "Bound", "T_WRAPPER": "Wrapper", "T_UPVAL": "Upvalue",
    "T_TYPE": "Type", "T_INSTANCE": "Instance", "T_MODULE": "Module",
    "T_COROUTINE": "FiberCore", "T_ITER": "Iter", "T_SET": "Set",
    "T_BYTES": "Bytes", "T_BYTEARRAY": "ByteArray", "T_FILE": "File",
    "T_REGEX": "Regex", "T_REMATCH": "ReMatch", "T_DICTVIEW": "DictView",
    "T_SUPER": "Super", "T_WEAKREF": "WeakRef", "T_PLUGIN": "PluginObj",
    "T_CHANNEL": "Channel", "T_THREAD": "ThreadH",
    "T_DECIMAL": "Decimal", "T_DECCTX": "DecCtx",
    "T_ARRAY": "Array",  # 2026-11-28 批次3b：数据面 raw 字节（uint8_t* 非托管）——trav_none 同 ByteArray,
    "T_LRU": "LruCache",  # 2026-11-28 批次5B-B8：fn/map/槽位 key·val（gc_trav_lru）
    "T_SHARED": "SharedObj",  # thread_shared 轮：region 数据在 GC 堆外，句柄无 GC 子引用（trav_none）
    "T_TIMEDELTA": "TimeDelta",  # datetime 原生值对象：__int128 标量（trav_none）
    "T_DATETIME": "DateTime",    # datetime 原生值对象：tzinfo（gc_trav_datetime）
    "T_STRINGIO": "StringIo",    # io.StringIO 原生缓冲：外部 uint32_t 缓冲非 GC 引用（trav_none）
    "T_BYTESIO": "BytesIo",      # io.BytesIO 原生缓冲：外部 uint8_t 缓冲非 GC 引用（trav_none）
}

# 有意不 traverse 的 (结构体, 字段) → 理由。新增豁免必须写理由（复核用）。
WHITELIST = {
    ("Upvalue", "next_open"): "open 链本体经 per-Coroutine co->open_upvals 根链逐节点挂（gc_trav_coroutine / gc_mark_roots）",
    ("WeakRef", "referent"): "弱引用语义本体：强遍历即 referent 永不死；存活性由 "
    "Heap::process_weak_slots 在标记收尾经 note_weak_slot 专用路径判定（弱键表/WKD 同族）",
    ("FiberCore", "prev"): "恢复者链：协程全体经 co_roots 注册表每轮 mark_obj_gray 强保活"
    "（永续重扫设计），prev 所指协程必活；唯一读取点=YIELD 返回路径（此刻恢复者必在执行链上）",
    ("List", "inline_items"): "内联小列表槽：cap<=4 时 items 指向本数组（object.cpp 的 "
    "list_is_inline 判定），gc_trav_list 逐元素扫 items[0,size)——同一块存储，字段名不出现在 "
    "trav 体里；增长后 items 改指堆块、本数组内容作废且无人再读（只比指针）",
    ("Instance", "inline_slots"): "内联实例槽：slot_cap<=4 时 slots 指向本数组（pyl.h 的 "
    "inst_slots_inline 判定），gc_trav_instance 沿 slots[0,shape->nslots) 逐元素标记——同一块 "
    "存储，字段名不出现在 trav 体里；增长到 >4 后 slots 改指堆块、本数组内容作废（只比指针）",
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


# ======================= 防再发检查（R5-R8，2026-11-23 计划 L4） =======================

# 重入调用集：可执行用户脚本钩子（__hash__/__eq__/__str__/__bool__/__len__/__next__/
# __getitem__...）的入口。构造窗/迭代器风险=活跃窗内出现这些调用而 fresh 对象无根。
# dict_rehash 2026-11-25 移出：rehash 改按哈希备注重建索引、不再调 pyl_hash——不跑用户
# 代码（用户 __hash__/__eq__ 再入只发生在探测环的 pyl_hash/pyl_eq 调用点）
REENTRY_CALLS = [
    "pyl_call", "pyl_pcall", "pyl_hash", "pyl_eq", "pyl_ne", "pyl_cmp",
    "pyl_strvalue", "pyl_repr", "dict_set", "dict_get", "dict_del",
    "dict_find_index", "pyl_contains", "pyl_arith",
    "format_value", "pyl_getattr", "pyl_setattr", "pyl_getitem",
    "pyl_setitem", "pyl_delitem", "pyl_truthy", "pyl_len",
]

# 首个重入行自身即"挂入容器值位"的受信任调用（fresh 作 value/key 进容器）
STORE_CALLEES = ("dict_set", "list_push", "set_add")

# 函数级豁免 (函数名, 文件名) → 理由。新增必须写理由（复核用）。
FUNC_WHITELIST = {
    ("vm_create", "rt_lifecycle.cpp"): "bootstrap 全程 gc.freeze（GC 不可达，无构造窗）",
    ("vm_destroy", "rt_lifecycle.cpp"): "关停路径：gc_free_all 前无用户代码重入",
}

# 2026-11-25 保活表轮：同名构造函数（pyl_new_list 等）与 gc_alloc 创建即入保活表，跨重入
# 自动保活——R5 只查不入表的产物：pyl_new_*_tmp 与 gc_alloc_tmp（含 `(T*)gc_alloc_tmp(`
# 强转形态）。它们只该用在"产物立即写回、其间没有 GC 点"的位置
FRESH_CTOR = re.compile(r"^(?!\s*//).*?(\w+)\s*=\s*(?:\(\s*[A-Za-z_]\w*\s*\*\s*\)\s*)?"
                        r"(pyl_new_(?:list|dict|set|bytearray)_tmp|gc_alloc_tmp)\s*\(")
# R6 迭代器（2026-11-25 退役）：pyl_getiter 建出的迭代器入保活表、用户 __iter__ 的返回值经
# pyl_call 收养——自动保活，无需再查（原 GETITER_ASSIGN）
GUARD_CTOR_LINE = re.compile(r"\b(?:Root<|RootScope|IterGuard)\b")
# 作用域根的取用（RootScope::pin/slot，2026-11-25 去句柄化轮）——R5/R6/R9 认作保护事件
SCOPE_KEEP_RE = re.compile(r"\.\s*(?:pin|slot)\s*\(")
CONTROL_KW = re.compile(r"^\s*(?:if|for|while|switch|else|do|namespace|extern|struct|enum|}|#)")

# ---- R9-R11（2026-11-24 GC 中止定谳轮）----
NEWTUPLE_CALL = re.compile(r"\bpyl_new_tuple\s*\(\s*vm\s*,\s*(&?[A-Za-z_]\w*)\s*,")
# 危险源（2026-11-25 保活表轮改为 _tmp 产物）：不入表的 fresh 值只可能来自 _tmp 构造 /
# gc_alloc_tmp——重入调用（pyl_getiter/pyl_iternext/pyl_call…）的返回值已自动收养入表。
# （2026-11-24 移除 emergency GC 后曾收窄为重入调用；纯分配函数 pyl_str_new/pyl_new_*
# 从来不是 GC 点，不在集合里）
R9_HAZARD_CALL = re.compile(r"\b(?:[A-Za-z_]\w*_tmp|gc_alloc_tmp)\s*\(")
# R10 的 GC 点口径不变（重入调用）：REENTRY_CALLS 之外再认这几个会跑用户代码的入口。
# 2026-11-25 之前 R10 直接复用 R9_HAZARD_CALL；R9 改认 _tmp 产物后两者语义不同，拆开
R10_HAZARD_CALL = re.compile(
    r"\b(pyl_getiter|pyl_iternext|pyl_strvalue|pyl_repr|pyl_call|pyl_codec_decode|"
    r"pyl_codec_encode)\s*\(")
R9_STOPWORDS = {"vm", "v_ptrv", "pyl_int", "Value", "uint32_t", "true", "false", "VAL_NONE",
                "VAL_TRUE", "VAL_FALSE", "nargs", "nullptr", "sizeof"}
R10_PIN_PAIR = re.compile(
    r"\b([A-Za-z_]\w*)\s*=\s*gc_pin\s*\(\s*vm\s*,\s*(?:v_ptrv\s*\(\s*&?\s*)?([A-Za-z_]\w*)")
R10_UNPIN = re.compile(r"gc_unpin\s*\(\s*vm\s*,\s*([A-Za-z_]\w*)\s*\)")
R11_CAST_ALLOC = re.compile(r"\b([A-Za-z_]\w*)\s*=\s*\(\s*[A-Za-z_]\w*\s*\*\s*\)\s*gc_alloc(?:_tmp)?\s*\(")
R11_HAZARD = re.compile(
    r"\b(gc_alloc(?:_tmp)?|pyl_realloc_checked|pyl_str_new|pyl_str_c|pyl_str_fmt|"
    r"pyl_new_\w+)\s*\(|\bvm\s*\.\s*alloc_fn\s*\(")

# ---- R12（2026-11-24 规则化续轮：编码规范 §8 指针置空纪律的机制化——规范预留执法位）----
# 两clause：(a) 创建即 nullptr——局部裸指针声明必须带初始化（static/thread_local 语言级
# 零初始化可免；豁免 `// noinit: 理由`）；(b) 释放后置空——delete/free/fclose/dlclose/
# vm.alloc_fn(..,0) 后须 `= nullptr`（换持 `= 新值` 亦认）——除非紧邻 return/作用域终点
# （尾部可免）；后续仍引用的悬垂形态归 check_ptr_hygiene P1，本规则只管"无引用但非尾部
# 未置空"的防御缺失（豁免 `// nonull: 理由`）。结构体指针成员的构造期初始化由 P2（信息
# 级）+ R11（构造点清写）联合覆盖——记边界。
R12_PTR_DECL = re.compile(
    r"^\s*(?:const\s+|volatile\s+|unsigned\s+|struct\s+)*"
    r"(?:[A-Za-z_][\w:<>,\s]*?[*&]\s*|\bvoid\s*\*\s*)"
    r"(?:const\s+)?([A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)*;")
R12_RELEASE = re.compile(
    r"\b(?:free|fclose|dlclose)\s*\(\s*([A-Za-z_]\w*)\s*\)\s*;|"
    r"\bdelete\s+(?:\[\]\s*)?([A-Za-z_]\w*)\s*;|"
    r"vm\s*\.\s*alloc_fn\s*\(\s*[\w.]+(?:\([^)]*\))?\s*,\s*"
    r"(?:\([^)]*\)\s*)?&?\s*([A-Za-z_]\w*)\s*,[^;]*?,\s*0\s*\)\s*;")
R12_NULLIFY = re.compile(r"^\s*\w+(?:\.\w+|->\w+|\[[^\]]*\])?\s*=\s*(?:nullptr|NULL|0)\s*;")


def split_functions(text):
    """顶层/namespace 内函数块启发式切分：[(header, body_text)]。"""
    funcs, depth, buf, header = [], 0, None, None
    for line in text.splitlines():
        if buf is None:
            opens = line.count("{") - line.count("}")
            if (opens > 0 and "(" in line and ")" in line
                    and not CONTROL_KW.match(line) and not line.rstrip().endswith(";")):
                buf, header, depth = [line], line, opens
                if depth == 0:
                    funcs.append((header, "\n".join(buf)))
                    buf = None
                continue
        else:
            buf.append(line)
            depth += line.count("{") - line.count("}")
            if depth <= 0:
                funcs.append((header, "\n".join(buf)))
                buf, depth = None, 0
    return funcs


def fn_name_of(header):
    head = header.split("{")[0]
    m = re.search(r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{?\s*$", head)
    if not m:
        m = re.search(r"([A-Za-z_]\w*)\s*\(", head)
    return m.group(1) if m else None


def check_construct_window(files_text):
    """R5：_tmp 构造窗未挂根（窗口级启发式）。R6（迭代器）2026-11-25 退役。

    窗口=定义行→var 末次提及行；首个重入行之前须有 var 级保护事件：
    gc_pin 提及 / 写栈槽 / 写寄存器 R(..) / 值位写已根对象字段 / gc_pin_frame
    水位 / 守卫构造；首个重入行自身即挂入容器（STORE_CALLEES 值位）亦算保护。
    """
    fails = []
    for path, text in files_text:
        parts = path.replace("\\", "/").split("/")
        if "compiler" in parts:
            continue  # 编译 freeze 窗契约豁免
        fname_short = parts[-1]
        for header, body in split_functions(text):
            fn = fn_name_of(header) or "?"
            if (fn, fname_short) in FUNC_WHITELIST:
                continue
            if "// nopin:" in body:
                continue
            lines = body.split("\n")
            code = [ln.split("//")[0] for ln in lines]  # 注释剥离（英文单词误拉长活跃窗）
            re_lines = [i for i, ln in enumerate(code)
                        if any(re.search(rf"\b{c}\s*\(", ln) for c in REENTRY_CALLS)]
            # R5b 已退役（2026-11-24 移除 emergency GC）：不变式"GC 只在安全点发生"，
            # 分配点不再是 GC 点——"再次构造分配"不再是危险行，危险行只认重入调用
            ctor_lines = []
            haz_lines = re_lines
            if not haz_lines:
                continue
            for i, line in enumerate(code):
                # R6（pyl_getiter 结果）2026-11-25 退役：迭代器入保活表，自动保活
                for pat, tag in ((FRESH_CTOR, "R5 _tmp 构造窗"),):
                    m = pat.match(line)
                    if not m:
                        continue
                    if GUARD_CTOR_LINE.search(line):
                        continue  # 守卫构造行（Rooted<..> x(vm, pyl_new_..) 形态）
                    if "->" in line.split("=")[0] or "." in line.split("=")[0]:
                        continue  # 字段写定义形态（挂入对象字段=即刻有根）
                    var = m.group(1)
                    ve = re.escape(var)
                    mentions = [j for j, ln in enumerate(code)
                                if re.search(rf"\b{ve}\b", ln)]
                    last = max(mentions, default=i)
                    # 同名复用夹断：窗口不得越过该 var 的下一次（重）赋值行
                    next_def = next((j for j in mentions
                                     if j > i and (pat.match(code[j])
                                                   or re.search(rf",\s*{ve}\b\s*=", code[j])
                                                   or re.search(rf"\b{ve}\s*=[^=]", code[j]))), None)
                    if next_def is not None and next_def <= last:
                        last = next_def - 1
                    first_re = next((j for j in haz_lines if i < j <= last), None)
                    if first_re is None:
                        continue  # 活跃窗内无危险行
                    is_ctor_hazard = first_re in ctor_lines and first_re not in re_lines
                    what_h = ("再次构造分配（gc_alloc 紧急窗）" if is_ctor_hazard else "重入调用")
                    window = "\n".join(code[i:first_re])
                    re_line = code[first_re]
                    if re.search(rf"gc_pin\s*\([^;]*\b{ve}\b", window):
                        continue
                    if re.search(rf"stack\[[^\]]*\]\s*=[^;]*\b{ve}\b", window):
                        continue
                    if re.search(rf"\bR\(.*\)\s*=[^;]*\b{ve}\b", window):
                        continue  # 寄存器写回（vm 域即刻有根；贪婪括号容嵌套）
                    if re.search(rf"(?:ci->base|co->stack)\[[^\]]*\]\s*=[^;]*\b{ve}\b", window):
                        continue  # B 轨恒稳栈槽写回（2026-11-23：NEWSET/NEWTUPLE 等
                                  # 经 vm.co->ci->base[i_a] 形态——语义同写栈槽）
                    if re.search(rf"->\w+\s*=[^;]*\b{ve}\b", window):
                        continue  # 值位写入字段（挂入已根 holder）
                    if "gc_pin_frame(" in window:
                        continue  # 水位（须先于首个重入）
                    if re.search(rf"\b(?:Root<[^>]+>|IterGuard)\s+\w+\s*\([^;]*\b{ve}\b",
                                 window):
                        continue
                    # 作用域根（RootScope::pin/slot，2026-11-25 去句柄化轮）：
                    # pin/slot 的实参列表里出现该变量才算保护（不放宽到"窗口里任意 pin"）
                    if re.search(r"\.\s*(?:pin|slot)\s*\([^;]*\b" + ve + r"\b", window):
                        continue
                    if re.search(rf"\b(?:dict_set|set_add)\s*\([^;]*,[^;]*,[^;]*\b{ve}\b", re_line) or \
                            re.search(rf"\blist_push\s*\([^;]*,[^;]*\b{ve}\b", re_line):
                        continue  # 首个重入行自身即挂入容器（值/键位入根；容器位不算）
                    what = m.group(2)
                    tag2 = tag
                    fails.append(
                        f"[{tag2}] {fname_short} {fn}(): 局部 `{var}`（{what}）活跃窗内"
                        f"{what_h}（函数体 L+{first_re}）前无 var 级保护")
    return fails


def check_tuple_args_window(files_text):
    """R9：pyl_new_tuple 实参数组/标量含 fresh 无根值（make_exc 根因族）。

    数组形态=填充行（`arr[..] =` 或 `Value arr[..] = {`）含分配调用，或引用了
    "定义行含分配调用"的局部；标量形态（`pyl_new_tuple(vm, &m, 1)`）=m 的定义行
    含分配调用。填充与元组创建行之间须有 gc_pin/Rooted/PinGuard 覆盖（提及 arr
    或该 fresh 局部）。
    """
    fails = []
    for path, text in files_text:
        parts = path.replace("\\", "/").split("/")
        if "compiler" in parts:
            continue
        fname_short = parts[-1]
        for header, body in split_functions(text):
            if "// notupin:" in body:
                continue
            fn = fn_name_of(header) or "?"
            code = [ln.split("//")[0] for ln in body.split("\n")]
            for i, ln in enumerate(code):
                m = NEWTUPLE_CALL.search(ln)
                if not m:
                    continue
                arr = m.group(1).lstrip("&")
                if arr == "nullptr":
                    continue
                scalar = m.group(1).startswith("&")
                ve = re.escape(arr)
                if scalar:
                    fill_ids = [j for j in range(i) if re.search(rf"\b{ve}\s*=[^=]", code[j])]
                    hazards = [j for j in fill_ids if R9_HAZARD_CALL.search(code[j])]
                    fresh = set()
                else:
                    fill_ids = [j for j in range(i)
                                if re.search(rf"\b{ve}\s*\[", code[j])]
                    hazards = [j for j in fill_ids if R9_HAZARD_CALL.search(code[j])]
                    fresh = set()
                    for j in fill_ids:
                        for tok in re.findall(r"\b[A-Za-z_]\w*\b", code[j]):
                            if tok in R9_STOPWORDS or tok == arr or len(tok) < 2:
                                continue
                            dj = next((j2 for j2 in range(j - 1, -1, -1)
                                       if re.search(rf"\b{re.escape(tok)}\s*=[^=]", code[j2])), None)
                            if dj is not None and R9_HAZARD_CALL.search(code[dj]):
                                fresh.add(tok)
                    if not fill_ids:
                        continue  # 数组非本函数填充（传入/限定源）——不判
                if not hazards and not fresh:
                    continue
                fresh_defs = []
                for tok in fresh:
                    dj = next((j2 for j2 in range(i - 1, -1, -1)
                               if re.search(rf"\b{re.escape(tok)}\s*=[^=]", code[j2])), None)
                    if dj is not None:
                        fresh_defs.append(dj)
                start = min(hazards + fresh_defs)
                window = "\n".join(code[start:i])
                prot_names = [arr] + sorted(fresh)
                prot = any(((("gc_pin" in w or "Root<" in w or "IterGuard" in w
                              or SCOPE_KEEP_RE.search(w))
                             or re.search(r"stack\[[^\]]*\]\s*=", w))
                            and re.search(rf"\b(?:{'|'.join(map(re.escape, prot_names))})\b", w))
                           for w in window.split("\n"))
                if prot:
                    continue
                fails.append(
                    f"[R9 元组实参窗] {fname_short} {fn}(): `{arr}` 的 fresh 实参跨"
                    f" pyl_new_tuple（函数体 L+{i}）无 pin/守卫")
    return fails


def check_unpin_use(files_text):
    """R10：gc_unpin 后被钉变量仍被解引用/进入分配调用行（rsplit 形态）。"""
    fails = []
    for path, text in files_text:
        parts = path.replace("\\", "/").split("/")
        if "compiler" in parts:
            continue
        fname_short = parts[-1]
        for header, body in split_functions(text):
            fn = fn_name_of(header) or "?"
            # 形参名集：形参被钉后他分支再用=跨分支噪声，不判（行级无分支感知）
            args_m = re.search(r"\(([^()]*)\)", header)
            params = set()
            if args_m:
                for part in args_m.group(1).split(","):
                    toks = part.strip().split()
                    if toks:
                        params.add(toks[-1].lstrip("*&").strip())
            raw = body.split("\n")
            code = [ln.split("//")[0] for ln in raw]
            slot_var = {}
            for u, uln in enumerate(code):
                um = R10_UNPIN.search(uln)
                if um:
                    slot = um.group(1)
                    var = slot_var.get(slot)
                    if var is None or var in params:
                        continue
                    ve = re.escape(var)
                    saw_hazard = False  # unpin 与使用之间须真有 GC 点才可能悬垂
                    for k in range(u + 1, min(u + 9, len(code))):  # 距离钳 8
                        kln = code[k]
                        if re.search(rf"\b{ve}\s*=[^=]", kln):
                            break  # 变量重定义——旧窗口终结
                        if "VM_CASE" in kln or re.match(r"\s*(case\b|default:)", kln):
                            break  # 分支边界
                        # GC 点=重入调用或安全点（2026-11-24 移除 emergency GC：
                        # list_push/dict_set 的 realloc、stack_grow 等纯分配不再是 GC 点）
                        if R10_HAZARD_CALL.search(kln) or \
                                any(re.search(rf"\b{c}\s*\(", kln) for c in REENTRY_CALLS) or \
                                re.search(r"\bgc_check\s*\(", kln):
                            saw_hazard = True
                        if not re.search(rf"\b{ve}\b", kln):
                            continue
                        if "gc_pin" in kln:
                            break  # 重钉=已处置
                        if "// nouse:" in raw[k] or "// nouse:" in raw[u]:
                            break  # 豁免注记（使用行或摘根行均可）
                        if saw_hazard and (re.search(rf"\b{ve}\s*(?:->|\[)", kln) or
                                           R10_HAZARD_CALL.search(kln)):
                            fails.append(
                                f"[R10 unpin 后使用] {fname_short} {fn}(): `{var}` 在"
                                f" gc_unpin（函数体 L+{u}）后跨分配点仍于 L+{k} 使用")
                            break
                    continue
                pm = R10_PIN_PAIR.search(uln)
                if pm:
                    slot_var[pm.group(1)] = pm.group(2)
    return fails


def check_halfbuilt(files_text):
    """R11（弱形态）：裸 gc_alloc 强转赋值后、下一可失败分配前无字段清写/memset/pin。"""
    fails = []
    for path, text in files_text:
        parts = path.replace("\\", "/").split("/")
        if "compiler" in parts:
            continue
        fname_short = parts[-1]
        for header, body in split_functions(text):
            fn = fn_name_of(header) or "?"
            if (fn, fname_short) in FUNC_WHITELIST:
                continue
            raw = body.split("\n")
            code = [ln.split("//")[0] for ln in raw]
            for d, dln in enumerate(code):
                dm = R11_CAST_ALLOC.search(dln)
                if not dm or "// noclear:" in raw[d]:
                    continue
                var = dm.group(1)
                ve = re.escape(var)
                for h in range(d + 1, len(code)):
                    hln = code[h]
                    if re.search(rf"\b{ve}\s*=[^=]", hln):
                        break  # 变量重定义——旧对象窗口终结
                    if "VM_CASE" in hln or re.match(r"\s*(case\b|default:)", hln):
                        break  # 分支边界（跨 case 死路径不判）
                    if "return" in hln and re.search(rf"\b{ve}\b", hln):
                        break  # 构造完成随返回值逃逸（调用方寄存器/栈即根）
                    fw = re.search(rf"\b{ve}\s*->\s*\w+\s*=([^;]*)", hln)
                    if fw and not R11_HAZARD.search(hln) and \
                            not re.fullmatch(r"\s*(?:nullptr|NULL|0[xX][0-9a-fA-F]+|\d+|"
                                             r"VAL_NONE|true|false)\s*", fw.group(1)):
                        break  # 非字面量字段写=以有根值即时完成构造（n_create_class 形态）
                    if not R11_HAZARD.search(hln):
                        continue
                    cleared = False
                    for w in range(d + 1, h):
                        wln = code[w]
                        if re.search(rf"\b{ve}\s*->\s*\w+(?:\s*\[\s*\w+\s*\])?\s*="
                                     rf"\s*(?:nullptr|NULL|0|VAL_NONE)\b", wln) or \
                                ("memset" in wln and re.search(rf"\b{ve}\b", wln)):
                            cleared = True
                            break
                        if ("gc_pin" in wln or "Root<" in wln or "IterGuard" in wln) and \
                                re.search(rf"\b{ve}\b", wln):
                            cleared = True
                            break
                    if not cleared:
                        fails.append(
                            f"[R11 半建窗] {fname_short} {fn}(): `{var}`（gc_alloc，函数体"
                            f" L+{d}）至下一分配点 L+{h} 前无字段清写/memset/pin")
                    break
    return fails


def check_ptr_null_discipline(files_text):
    """R12：编码规范 §8 指针置空纪律（创建即 nullptr + 释放后置空）。

    (a) 局部裸指针声明未初始化 → 报（声明即赋真实值/`= nullptr` 均可；static/
        thread_local 语言级零初始化可免；豁免行内 `// noinit:`）。
    (b) 释放（delete/free/fclose/dlclose/alloc_fn(..,0)）后未置空且非尾部
        （紧邻 return/作用域终点可免；后续仍引用/换持的形态归 P1/换持语义）
        → 报（豁免行内 `// nonull:`）。
    """
    fails = []
    for path, text in files_text:
        parts = path.replace("\\", "/").split("/")
        fname_short = parts[-1]
        for header, body in split_functions(text):
            fn = fn_name_of(header) or "?"
            raw = body.split("\n")
            code = [ln.split("//")[0] for ln in raw]
            # 行前块深（release 尾部判定用）
            depth_before = []
            cur = 0
            for ln in code:
                depth_before.append(cur)
                cur += ln.count("{") - ln.count("}")
            # (a) 未初始化局部裸指针
            for i, ln in enumerate(code):
                if "=" in ln or "// noinit:" in raw[i]:
                    continue
                if "static" in ln or "thread_local" in ln or "extern" in ln:
                    continue  # 语言级零初始化/外部声明
                if ln.lstrip().startswith("#"):
                    continue  # 预处理行（goto *disp[op] 宏体不是声明）
                if re.match(r"\s*(?:return|throw|goto|case|else|do)\b", ln):
                    continue  # 语句形（return *this; 等——* 作解引用）
                m = R12_PTR_DECL.match(ln)
                if m and m.group(1) != "this":
                    fails.append(
                        f"[R12 指针置空纪律] {fname_short} {fn}(): 局部裸指针 `{m.group(1)}`"
                        f" 声明未初始化（函数体 L+{i}）——规范 §8 创建即 nullptr")
            # (b) 释放后未置空（无后续引用 + 非尾部）
            for i, ln in enumerate(code):
                rm = R12_RELEASE.search(ln)
                if not rm:
                    continue
                name = rm.group(1) or rm.group(2) or rm.group(3)
                if not name or name == "this" or "// nonull:" in raw[i]:
                    continue
                ve = re.escape(name)
                # 后续任意提及（置空/换持/引用）→ 归 P1/换持域，不报
                if any(re.search(rf"\b{ve}\b", code[j]) for j in range(i + 1, len(code))):
                    continue
                # 尾部判定：同行余下 + 后续行，遇 return/块闭合/函数尾前无实义语句则免
                blk = depth_before[i]
                tail_ok = False
                for j in range(i, len(code)):
                    l2 = code[j].strip()
                    if j == i:
                        l2 = ln.split(rm.group(0), 1)[1].strip() if rm.group(0) in ln else ""
                    if not l2:
                        continue
                    if l2.startswith("}") or re.match(r"^(return|break|continue|else)\b", l2) \
                            or l2.startswith("VM_BREAK"):
                        tail_ok = True
                        break
                    if l2.startswith("#"):
                        continue
                    break  # 实义语句先于收尾 → 非尾部
                if tail_ok:
                    continue
                fails.append(
                    f"[R12 指针置空纪律] {fname_short} {fn}(): `{name}` 释放后未置空且非尾部"
                    f"（函数体 L+{i}）——规范 §8 释放后立即 = nullptr")
    return fails


def check_strbuf(files_text):
    """R7：局部 StrBuf 未登记（codec.cpp 文件级白名单；成员函数签名引用不算）。"""
    fails = []
    for path, text in files_text:
        fname_short = path.replace("\\", "/").rsplit("/", 1)[-1]
        if fname_short == "codec.cpp":
            continue  # 手工"raise 前 free_buf"纪律（2026-11-23 裁定保留）
        for header, body in split_functions(text):
            if not re.search(r"^\s*StrBuf\s+\w+\s*;", body, re.M):
                continue  # 无局部 StrBuf 声明（成员函数签名/参数引用不算）
            if "pyl_sb_register" in body or "SbGuard" in body or "// nosb:" in body:
                continue
            fn = fn_name_of(header) or "?"
            fails.append(
                f"[R7 StrBuf] {fname_short} {fn}(): 局部 StrBuf 未登记"
                f"（SbGuard/register 或 `// nosb: 理由`）")
    return fails


def check_vm_op_bare_base(files_text):
    """R8：pylV_execute 内 `R(..) =` 左值同行含重入调用（注释行除外）。"""
    fails = []
    for path, text in files_text:
        if not path.replace("\\", "/").endswith("vm/vm_exec.cpp"):
            continue
        for header, body in split_functions(text):
            if "pylV_execute" not in header:
                continue
            for i, line in enumerate(body.split("\n")):
                stripped = line.strip()
                if stripped.startswith("//"):
                    continue
                if re.search(r"\bR\(.*\)\s*=[^=]", stripped) and \
                        any(re.search(rf"\b{c}\s*\(", stripped) for c in REENTRY_CALLS):
                    fails.append(f"[R8 OP 裸 base 写] vm.cpp pylV_execute +{i}: {stripped[:90]}")
    return fails


# ---- R18（2026-11-25 去句柄化轮：「传不钉」契约的静态面）----
# pyl_call_status / pyl_resume 的实参在"压栈 / 写入 resume_arg"之后才成根；此前若有任何重入
#（脚本执行/GC），调用方"只传不留"的值就会被扫。前序只许调白名单内的不重入函数；
# 锚点行找不到一律报（fail-closed：函数被改名/改写时门禁不能静默失效）。
# 动态面：APICHECK 档的 reentry_seq 断言（vm.cpp 两入口）
# 2026-12-08：PYL_APICHECK_* / pyl_apicheck_* 不计重入——它们是断言/校验，release 下是空宏，
# APICHECK 下只读状态（不分配、不跑用户代码、不推进 reentry_seq），前序里出现属误报。
R18_ENTRIES = [
    # P0 深度守卫构造器：只改 vm.call_depth/reentry_depth（超限在自增前经 pyl_error 抛出），
    # 不分配/不跑用户代码，故可与 stack_grow 同列于成根前白名单。
    ("pyl_call_status", re.compile(r"\bstack_raise_top\s*\("),
     {"stack_grow", "call_depth_guard", "reentry_guard"}),
    ("pyl_resume", re.compile(r"co->resume_arg\s*=\s*arg\b"),
     {"pyl_error", "pyl_make_exc", "call_depth_guard", "reentry_guard", "fib_ensure_ctx"}),
]
R18_CXX_KEYWORDS = {"if", "for", "while", "switch", "sizeof", "return", "else", "do"}
R18_APICHECK_RE = re.compile(r"^(?:PYL_APICHECK_|pyl_apicheck_)")


def check_call_entry_prologue(files_text):
    """R18：调用入口在实参成根之前不得调用白名单以外的任何函数。"""
    fails = []
    for path, text in files_text:
        if not (path.replace("\\", "/").endswith("vm/vm_call.cpp") or
                path.replace("\\", "/").endswith("vm/vm_coro.cpp")):
            continue
        for header, body in split_functions(text):
            name = fn_name_of(header)
            for entry, anchor_re, allowed in R18_ENTRIES:
                if name != entry:
                    continue
                lines = [ln.split("//")[0] for ln in body.split("\n")]
                idx = next((i for i, ln in enumerate(lines) if anchor_re.search(ln)), None)
                if idx is None:
                    fails.append(f"[R18 调用入口前序] vm.cpp {entry}: 找不到锚点行——函数被改写？"
                                 f"更新 R18_ENTRIES（fail-closed）")
                    continue
                for i in range(1, idx):
                    for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", lines[i]):
                        callee = m.group(1)
                        if (callee in allowed or callee in R18_CXX_KEYWORDS
                                or R18_APICHECK_RE.match(callee)):
                            continue
                        fails.append(f"[R18 调用入口前序] vm.cpp {entry} +{i}: 实参成根之前调了 "
                                     f"`{callee}`——{lines[i].strip()[:70]}")
    return fails


# ---- R19 / R20 已退役（2026-12-08）----
# 两条规则都以「创建即入表」的保活表（KeepRelease / keep_trim / gc_check_tail）为前提：R19 要求
# native 循环每轮放表，R20 要求调度循环每条指令体截断表。精确根轮删除保活表后这些 API 已不
# 存在（全仓唯一残留是 vm.cpp 一句注释），规则的对象消失：临时值改由 Coroutine.stack/roots
# 与 PinGuard/地址锚根 承担，循环每轮覆写寄存器即等价于释放，不会随迭代线性增长。
# 因此连同判定实现（reentry_map.check_keep_loops 与 trav_check.check_vm_keep_trim）和对照用例
# 一并删除；编号不前移（同 R6/R13 退役先例），R21 起保持原号。

# ---- R21（2026-11-25 禁 GC 守卫轮）：每个 setjmp 落点都恢复 GcPause 登记 ----
# 禁 GC 计数漏恢复一次，那个 VM 的自动回收就永久停用；而 native 的错误走 longjmp，恰好跳过
# 守卫的析构。所以每个带 setjmp 的函数都要：① 在 setjmp 之前记下登记栈深度（= vm.pause_n）；
# ② 落点调 pyl_gc_pause_land(vm, 那个深度）。漏掉恢复的后果不是崩溃，是那个 VM 从此不再回收
# ——静态检查与常规测试都看不出来，所以立规则。
# 例外：CLI 的装载期致命锚（落点之后打印并退出进程）。
# fail-closed：识别出的带 setjmp 的函数数少于下限同样报（写法被改写 / 切分器失灵）。
# 扫描范围比其它规则多两个目录：src/compiler（编译期本地 setjmp）与 cli。
R21_SCAN = ("src/core", "src/runtime", "src/vm", "src/host", "src/compiler", "cli")
R21_SKIP_FILES = {"pylua_main.cpp": "装载期致命锚：落点之后打印并退出进程"}
# 落点恢复委托给另一个函数的（函数名 → 被委托函数名）：规则沿委托链查到确有恢复调用为止
#（2026-11-26：pcall 的收口动作抽成 pyl_land_recover——pcall_land 与宿主侧 guarded_from 都委托给它）
R21_DELEGATE = {
    "pyl_pcall": "pcall_land",
    "pyl_pcall_native": "pcall_land",
    "pcall_land": "pyl_land_recover",
    "guarded_from": "pyl_land_recover",
    "pyl_deserialize": "pyl_land_recover",
    "exec_module_proto": "pyl_land_recover",  # 模块体抛错的本地落点（import.cpp，摘缓存后重抛）
    "m_list_sort": "pyl_land_recover",
    "js_dumps": "pyl_land_recover",
    "js_loads": "pyl_land_recover",
    "csv_writerow_val": "pyl_land_recover",
    "pyl_ser_dumps": "pyl_land_recover",
    "pyl_ser_loads": "pyl_land_recover",
    "ext_trampoline": "pyl_land_recover",
    "pyl_ext_plugin_call": "pyl_land_recover",  # ABI v5 插件 __call__ 钩子落点（loadlib.cpp 跨文件委托）
}
# 被委托函数不在同一文件时：只有这些文件里的委托可以跨文件去找（按 R21_DELEGATE_FILE 定位）。
# 收窄到具体文件，合成文本的对照用例才不会被真实源码"接力"救成假阴性
#（serial.cpp：pyl_deserialize 的本地落点；import.cpp：exec_module_proto 的本地落点，2026-11-26）
R21_CROSS_FILE_FROM = {"pylua_api.h", "serial.cpp", "import.cpp", "methods.cpp", "stdlib.cpp", "csv_mod.cpp", "serialize.cpp", "loadlib.cpp"}
R21_DELEGATE_FILE = {"pyl_land_recover": "src/vm/vm_call.cpp"}
R21_DELEGATE_MAX_DEPTH = 4
R21_MIN_FUNCTIONS = 16
R21_DEPTH_RE = re.compile(r"=\s*vm\.pause_n\s*;")


def _fn_body_named(text, name):
    """按名字找函数定义，返回它的函数体（第一个 '{' 到配对的 '}'）；找不到返回空串。
    不走 split_functions：pcall_land 这类签名带属性注记、参数表中间夹注释的，切分器不认。"""
    m = re.search(r"(?:^|\n)[^\n;]*?\b" + re.escape(name) + r"\([^;]*?\)\s*\{", text, flags=re.S)
    if not m:
        return ""
    i = m.end() - 1
    depth = 0
    for j in range(i, len(text)):
        c = text[j]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    return ""


def _delegated_recovers(text, callee, fname_short, _depth=0, _seen=None):
    """被委托函数里是否确有恢复调用：先在当前文件找；找不到再按 R21_DELEGATE_FILE 跨文件找
   （仅 R21_CROSS_FILE_FROM 里的文件）；它自己还可以再委托（有界深度、防环）。"""
    if _depth > R21_DELEGATE_MAX_DEPTH or not callee:
        return False
    _seen = _seen if _seen is not None else set()
    if callee in _seen:
        return False
    _seen.add(callee)
    body = _fn_body_named(text, callee)
    if not body and fname_short in R21_CROSS_FILE_FROM and callee in R21_DELEGATE_FILE:
        try:
            ext = (ROOT / R21_DELEGATE_FILE[callee]).read_text(encoding="utf-8")
            body = _fn_body_named(ext, callee)
        except OSError:
            body = ""
    if not body:
        return False
    code = "\n".join(ln.split("//")[0] for ln in body.split("\n"))
    if "pyl_gc_pause_land(" in code:
        return True
    return _delegated_recovers(text, R21_DELEGATE.get(callee), fname_short, _depth + 1, _seen)


def pause_landing_hits(text, fname_short):
    """R21 判定主体（供 check_pause_landings 与阳性对照调用）。返回 (问题清单, 带 setjmp 的函数数)。
    pyl_resume 这类一个函数里有多个 setjmp 的：只要求"恢复调用之前最近的那一个 setjmp"之前记了
    栈深（生成器 yield 的落点不是异常落点，不需要恢复）。"""
    fails, seen = [], 0
    blocks = {fn_name_of(h) or "?": b for h, b in split_functions(text)}
    for fn, body in blocks.items():
        code = [ln.split("//")[0] for ln in body.split("\n")]
        joined = "\n".join(code)
        if "setjmp(" not in joined:
            continue
        seen += 1
        if fname_short in R21_SKIP_FILES:
            continue
        if "pyl_gc_pause_land(" not in joined:
            if _delegated_recovers(text, R21_DELEGATE.get(fn), fname_short):
                continue  # 恢复在共用的落点函数里（已沿委托链核对其函数体）
            fails.append(f"{fn}(): 带 setjmp，却没有调 pyl_gc_pause_land(vm, 记下的深度)——"
                         f"落点第一句调它（guarded_from 这类落点之后还会跑脚本的，尤其要放在最前）")
            continue
        land = next((i for i, ln in enumerate(code) if "pyl_gc_pause_land(" in ln), 0)
        # 对应的 setjmp：恢复调用所在行之前的最后一个；与恢复调用同一行时，须在该行里位于它之前
        #（`if (setjmp(jb)) { pyl_gc_pause_land(vm, pause_d0); ... }` 这种写法）
        anchors = [i for i, ln in enumerate(code) if "setjmp(" in ln and
                   (i < land or ln.index("setjmp(") < ln.index("pyl_gc_pause_land("))]
        first = anchors[-1] if anchors else 0
        if not any(R21_DEPTH_RE.search(ln) for ln in code[:first]):
            fails.append(f"{fn}(): 调了 pyl_gc_pause_land，但对应的 setjmp 之前没有记栈深"
                         f"（`uint32_t pause_d0 = vm.pause_n;`，且 setjmp 之后不再改它）")
    return fails, seen


def check_pause_landings():
    """R21（供 trav_check 调用）：每个带 setjmp 的函数都要在落点恢复 GcPause 登记。"""
    fails, total = [], 0
    for sub in R21_SCAN:
        d = ROOT / sub
        for p in sorted(d.glob("*.cpp")) + sorted(d.glob("*.h")):
            hits, seen = pause_landing_hits(p.read_text(encoding="utf-8"), p.name)
            total += seen
            rel = p.relative_to(ROOT).as_posix()
            fails.extend(f"[R21 setjmp 落点未恢复 GcPause] {rel} {h}" for h in hits)
    if total == 0 and not fails:
        return []  # 新轨（PylThrown）已无 setjmp：规则语义空
    if total < R21_MIN_FUNCTIONS:
        fails.append(f"[R21 setjmp 落点未恢复 GcPause] 全仓只识别出 {total} 个带 setjmp 的函数"
                     f"（下限 {R21_MIN_FUNCTIONS}）——切分器失灵或写法被改写？更新 R21（fail-closed）")
    return fails


# ---- R22（2026-11-26 第二轮审计）：本地 setjmp 落点统一走 pyl_land_recover ----
# 除 VM 执行主循环（pylV_execute/pyl_resume）、不跑脚本的纯编译/内部反序列化函数、以及 CLI 致命锚外，
# 所有本地 setjmp 落点必须调 pyl_land_recover（或经 pcall_land 委托），确保 recover/co/ci/stack_top/
# host_calls/pause_n/StrBuf 七项状态无遗漏恢复。
R22_ALLOW = {
    ("vm.cpp", "pylV_execute"): "主调度循环自带完整异常分派与恢复",
    ("vm.cpp", "pyl_resume"): "协程恢复器自带双 setjmp（yield/异常）与完整栈/host_calls 恢复",
    ("cg_driver.cpp", "pyl_compile"): "纯编译期落点，不执行用户脚本",
    ("cg_driver.cpp", "pyl_repl_is_expr"): "纯编译期落点，不执行用户脚本",
    ("serial.cpp", "pyl_deserialize_buf"): "内部反序列化辅助，不执行用户脚本",
}
R22_MIN_FUNCTIONS = 16


def local_setjmp_recover_hits(text, fname_short):
    """R22 判定主体（供 check_local_setjmp_recover 与对照测试调用）。返回 (问题清单, setjmp 函数数)。"""
    fails, seen = [], 0
    for h, body in split_functions(text):
        fn = fn_name_of(h) or "?"
        code = "\n".join(ln.split("//")[0] for ln in body.split("\n"))
        if "setjmp(" not in code:
            continue
        seen += 1
        if fname_short in R21_SKIP_FILES or (fname_short, fn) in R22_ALLOW:
            continue
        if "pyl_land_recover(" in code or "pcall_land(" in code:
            continue
        fails.append(f"{fn}(): 带本地 setjmp，但未调用 pyl_land_recover / pcall_land——"
                     f"统一走 pyl_land_recover 恢复 recover/co/ci/stack_top/host_calls/pause_n/StrBuf")
    return fails, seen


def check_local_setjmp_recover():
    """R22（供 trav_check 调用）：本地 setjmp 落点统一走 pyl_land_recover。"""
    fails, total = [], 0
    for sub in R21_SCAN:
        d = ROOT / sub
        for p in sorted(d.glob("*.cpp")) + sorted(d.glob("*.h")):
            hits, seen = local_setjmp_recover_hits(p.read_text(encoding="utf-8"), p.name)
            total += seen
            rel = p.relative_to(ROOT).as_posix()
            fails.extend(f"[R22 本地 setjmp 未走 pyl_land_recover] {rel} {h}" for h in hits)
    if total == 0 and not fails:
        return []  # 新轨（PylThrown）已无 setjmp：规则语义空
    if total < R22_MIN_FUNCTIONS:
        fails.append(f"[R22 本地 setjmp 未走 pyl_land_recover] 全仓只识别出 {total} 个带 setjmp 的函数"
                     f"（下限 {R22_MIN_FUNCTIONS}）——切分器失灵？更新 R22（fail-closed）")
    return fails


# ---- R23（2026-11-26 第二轮审计）：native 函数下标读参须做 nargs 校验 ----
# 扫描 src/runtime 与 src/core 中签名为 (VM&, uint32_t args_base/ab, int nargs, ...) 的 native 函数：
# 若函数体内存在未由同行 nargs/MNARG 守卫保护的 ARG(k)/MARG(k)/TARG(k)/SR_ARG(k)/ZARG(k)/DARG(k)，
# 则函数必须包含 nargs 最小实参校验（或显式 `// nonargs: 理由` 豁免）。
R23_SCAN = ("src/runtime", "src/core")
R23_SIG_RE = re.compile(r"\(\s*VM\s*&\s*\w+\s*,\s*uint32_t\s+(?:args_base|ab)\s*,\s*int\s+nargs\b")
R23_ARG_RE = re.compile(r"\b(?:ARG|MARG|TARG|SR_ARG|ZARG|DARG)\(\s*(\d+)\s*\)")
R23_GUARD_RE = re.compile(
    r"\b(?:NARGC|NA1|NA2|MNEED|MNARG|TNARG|need_args|b_arg_bool|z_opt_int|arg_maxsplit)\b"
    r"|nargs\s*(?:<|<=|!=|==|>|>=)"
)
R23_MIN_FUNCTIONS = 300


def native_nargs_hits(text, fname_short):
    """R23 判定主体（供 check_native_nargs 与对照测试调用）。返回 (问题清单, native 函数数)。"""
    fails, seen = [], 0
    for h, body in split_functions(text):
        if not R23_SIG_RE.search(h):
            continue
        seen += 1
        fn = fn_name_of(h) or "?"
        if "// nonargs:" in body:
            continue
        lines = [ln.split("//")[0] for ln in body.split("\n")]
        code = "\n".join(lines)
        min_idx = None
        for ln in lines:
            for m in R23_ARG_RE.finditer(ln):
                k = int(m.group(1))
                if re.search(rf"\b(?:MNARG\(\s*{k}\s*\)|nargs\s*(?:>|>=)\s*{k}\b)", ln):
                    continue
                if min_idx is None or k < min_idx:
                    min_idx = k
        if min_idx is not None and not R23_GUARD_RE.search(code):
            fails.append(f"{fn}(): 读取参数下标 {min_idx} 但函数内缺少 nargs 校验（补 MNEED/NARGC/NA1/NA2/nargs < 检查）")
    return fails, seen


def check_native_nargs():
    """R23（供 trav_check 调用）：native 下标读参须做 nargs 最小实参校验。"""
    fails, total = [], 0
    for sub in R23_SCAN:
        d = ROOT / sub
        for p in sorted(d.glob("*.cpp")):
            hits, seen = native_nargs_hits(p.read_text(encoding="utf-8"), p.name)
            total += seen
            rel = p.relative_to(ROOT).as_posix()
            fails.extend(f"[R23 native 缺 nargs 校验] {rel} {h}" for h in hits)
    if total < R23_MIN_FUNCTIONS:
        fails.append(f"[R23 native 缺 nargs 校验] 全仓只识别出 {total} 个 native 函数"
                     f"（下限 {R23_MIN_FUNCTIONS}）——切分器失灵？更新 R23（fail-closed）")
    return fails


# R25（2026-12-22 GCObject 8 字节头 + Str 码点长度槽）：T_STR 的分配只允许出现在 src/core/string.cpp
# （pyl_str_new / pyl_str_raw / pyl_str_alloc）与 src/vm/vm_exec.cpp 的 CONCAT 链快路径，且大小一律经
# pyl_str_alloc_size 计算——非 ASCII 串尾部多 4 字节码点长度槽，是否带槽在分配时就定死（无存在标志位）。
# 别处出现 gc_alloc*(.., T_STR, ..)，或分配表达式里手写 sizeof(Str) +，即报。
STR_ALLOC_ALLOW = {"src/core/string.cpp", "src/vm/vm_exec.cpp"}


def check_str_alloc_gate(src_files):
    out = []
    for path, text in src_files:
        try:
            rel = Path(path).resolve().relative_to(ROOT.resolve()).as_posix()
        except ValueError:
            rel = Path(path).as_posix()
        code = strip_comments(text)
        for m in re.finditer(r"\bgc_alloc(?:_tmp|_old)?\s*\([^;]*?\bT_STR\b", code):
            line = code.count("\n", 0, m.start()) + 1
            stmt_end = code.find(";", m.end())
            stmt = code[m.start():stmt_end if stmt_end >= 0 else len(code)]
            if rel not in STR_ALLOC_ALLOW:
                out.append(f"[R25 T_STR 分配门禁] {rel}:{line}: T_STR 只能在 core/string.cpp / "
                           f"vm_exec.cpp CONCAT 链分配（非 ASCII 串的码点长度槽）")
            elif not re.search(r"\bpyl_str_alloc_size\s*\(", stmt):
                out.append(f"[R25 T_STR 分配门禁] {rel}:{line}: T_STR 分配大小须经 pyl_str_alloc_size")
    return out


def load_src_files():
    """防再发检查的源码面：src/{core,runtime,vm,host} 的 .cpp/.h + src/pyl.h（顺序稳定）。"""
    src_files = []
    for sub in ("core", "runtime", "vm", "host"):
        d = ROOT / "src" / sub
        for p in sorted(d.glob("*.cpp")) + sorted(d.glob("*.h")):
            src_files.append((str(p), p.read_text(encoding="utf-8")))
    src_files.append((str(PYL_H), PYL_H.read_text(encoding="utf-8")))
    return src_files


# R26（2026-12-24 容器快路径 crash 轮）：禁止用裸 gc_is_young_object 判断跳过写屏障。
# crash 根因：已发布的年轻容器在增量 major 标记期也可能已标黑；`if (!gc_is_young_object(...))
# { gc_barrier... }` 会跳过对白色子对象的标脏，造成漏标/提前回收。新建未发布产物如需省屏障，
# 统一走 pyl.h 的 gc_fill_barrier_needed(vm, o)（非 young 或 major_marking 都返回 true），
# 或在条件里显式带 major_marking()/gc_fill_barrier_needed；缓存变量 young=... 的 if (!young)
# 守卫同样检查（同函数别名）。
R26_BARRIER = re.compile(r"\bgc_barrier(?:_chunk|_holder)?\s*\(")
R26_YOUNG = re.compile(r"\bgc_is_young_object\s*\(")
R26_SAFE = re.compile(r"\b(?:major_marking|gc_fill_barrier_needed)\b")
R26_ALIAS = re.compile(r"\b([A-Za-z_]\w*)\s*=\s*!?\s*gc_is_young_object\s*\(")


def _strip_comments_keep_lines(text: str) -> str:
    def repl(m):
        return "".join("\n" if ch == "\n" else " " for ch in m.group(0))
    text = re.sub(r"/\*.*?\*/", repl, text, flags=re.S)
    return "\n".join(ln.split("//")[0] for ln in text.splitlines())


def _r26_stmt(code: str, i: int):
    n = len(code)
    while i < n and code[i].isspace():
        i += 1
    if i < n and code[i] == "{":
        j, depth = i, 0
        while j < n:
            if code[j] == "{":
                depth += 1
            elif code[j] == "}":
                depth -= 1
                if depth == 0:
                    return code[i:j + 1], j + 1
            j += 1
        return code[i:], n
    j, depth = i, 0
    while j < n:
        ch = code[j]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                break
            depth -= 1
        elif ch == ";" and depth == 0:
            return code[i:j + 1], j + 1
        j += 1
    return code[i:j], j


def young_barrier_hits(path_name: str, text: str):
    """R26 判定主体：返回 [(函数名, 函数体行号, 守卫原因)]。"""
    hits = []
    code_all = _strip_comments_keep_lines(text)
    for header, body in split_functions(code_all):
        fn = fn_name_of(header) or "?"
        aliases = set(R26_ALIAS.findall(body))
        for m in re.finditer(r"\bif\s*\(", body):
            op = body.find("(", m.start())
            j, depth = op, 0
            close = -1
            while j < len(body):
                if body[j] == "(":
                    depth += 1
                elif body[j] == ")":
                    depth -= 1
                    if depth == 0:
                        close = j
                        break
                j += 1
            if close < 0:
                continue
            cond = body[op + 1:close]
            then_body, after = _r26_stmt(body, close + 1)
            else_body = ""
            k = after
            while k < len(body) and body[k].isspace():
                k += 1
            if re.match(r"else\b", body[k:]):
                else_body, _ = _r26_stmt(body, k + 4)
            if R26_SAFE.search(cond):
                continue
            uses_young = bool(R26_YOUNG.search(cond))
            uses_alias = any(re.search(rf"\b{re.escape(a)}\b", cond) for a in aliases)
            if not (uses_young or uses_alias):
                continue
            if R26_BARRIER.search(then_body) or R26_BARRIER.search(else_body):
                ln = body.count("\n", 0, m.start()) + 1
                why = "gc_is_young_object" if uses_young else "young 缓存变量"
                hits.append((fn, ln, why))
    return hits


def check_young_barrier_skip(files_text):
    fails = []
    for path, text in files_text:
        fname = Path(path).name
        for fn, ln, why in young_barrier_hits(path, text):
            fails.append(
                f"[R26 屏障跳过门禁] {fname} {fn}(): 条件用 {why} 跳过 gc_barrier"
                f"（函数体 L+{ln}）；须改用 gc_fill_barrier_needed 或条件含 major_marking()")
    return fails


def main():
    h_text = strip_comments(PYL_H.read_text(encoding="utf-8"))
    gc_text = GC_CPP.read_text(encoding="utf-8")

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

    # ---- 防再发检查（R5-R8）----
    src_files = load_src_files()

    print("\n---- 防再发检查（R5 _tmp 构造窗/R7 StrBuf/R8 OP 裸 base 写"
          "/R9 _tmp 元组实参窗/R10 unpin 后使用/R11 半建窗）----")
    r5r6 = check_construct_window(src_files)
    r7 = check_strbuf(src_files)
    r8 = check_vm_op_bare_base(src_files)
    r9 = check_tuple_args_window(src_files)
    r10 = check_unpin_use(src_files)
    r11 = check_halfbuilt(src_files)
    r12 = check_ptr_null_discipline(src_files)
    # R18 调用入口前序（2026-11-25「传不钉」契约）：实参成根之前不得重入
    r18 = check_call_entry_prologue(src_files)
    # R21 每个 setjmp 落点都恢复 GcPause 登记（2026-11-25 禁 GC 守卫轮）：对照同在 r16_r17_controls.py
    r21 = check_pause_landings()
    # R22 本地 setjmp 统一走 pyl_land_recover / R23 native 下标读参须做 nargs 校验（2026-11-26 第二轮审计）
    r22 = check_local_setjmp_recover()
    r23 = check_native_nargs()
    # R25 T_STR 分配门禁（2026-12-22 Str 码点长度槽）：分配点集中在 string.cpp + CONCAT 链
    r25 = check_str_alloc_gate(src_files)
    # R26 屏障跳过门禁（2026-12-24 容器快路径 crash）：禁止裸 gc_is_young_object 跳过 gc_barrier
    r26 = check_young_barrier_skip(src_files)
    # R13（notneedpin 标记一致性）已退役（2026-11-27，用户裁定）：`// notneedpin` 标记连同
    # 分类器的标记校验、动态审计一并移除；规则编号不前移，R14 起保持原号
    try:
        import reentry_map
        # R14 冗余 pin（活窗内无 GC 点）：存量冗余 pin 清零后启用（开关在文件头）
        r14 = reentry_map.check_pins() if R14_ENABLED else []
        # R15 字符串键未用 _str 变体（2026-11-25：dict_*_str 整函数不重入）
        r15 = reentry_map.check_str_sites()
        # R16 裸 pin 例外清单 / R17 只传不留（2026-11-25 去句柄化轮：「传不钉」+「要留的
        # 放进作用域」落地后的防再发闸门）。对照用例：tools/r16_r17_controls.py
        r16 = reentry_map.check_raw_pin_allowlist()
        r17 = reentry_map.check_passthrough()
        # R19 已退役（2026-12-08，keep 表删除后无判定对象）：编号不前移，R21 起保持原号
        # R24 重入闭包交叉校验（M-5，2026-11-28 接回）：a9798d6 退役 notneedpin 时误删了对
        # check_reentry_calls 的调用——REENTRY_CALLS 手工名单不在重入闭包内须报错（防分类器
        # 根集合漏入口）。内存管理.md §R13→R24 记载同步
        r24 = reentry_map.check_reentry_calls()
    except Exception as ex:  # 分类器自身异常=门禁失效，按失败处理
        r14, r15, r16, r17 = [], [], [], []
        r24 = [f"[R24 重入闭包交叉校验] 分类器异常：{ex!r}"]
    print(f"  R5 命中 {len(r5r6)}（R6 已退役）；R7 命中 {len(r7)}；R8 命中 {len(r8)}；"
          f"R9 命中 {len(r9)}；R10 命中 {len(r10)}；R11 命中 {len(r11)}；R12 命中 {len(r12)}；"
          f"R13 已退役；R14 命中 {len(r14)}{'' if R14_ENABLED else '（未启用）'}；R15 命中 {len(r15)}；"
          f"R16 命中 {len(r16)}；R17 命中 {len(r17)}；R18 命中 {len(r18)}；R19 已退役；"
          f"R20 已退役；R21 命中 {len(r21)}；R22 命中 {len(r22)}；R23 命中 {len(r23)}；"
          f"R24 命中 {len(r24)}；R25 命中 {len(r25)}；R26 命中 {len(r26)}")
    fails.extend(r5r6)
    fails.extend(r7)
    fails.extend(r8)
    fails.extend(r9)
    fails.extend(r10)
    fails.extend(r11)
    fails.extend(r12)
    fails.extend(r14)
    fails.extend(r15)
    fails.extend(r16)
    fails.extend(r17)
    fails.extend(r18)
    fails.extend(r21)
    fails.extend(r22)
    fails.extend(r23)
    fails.extend(r24)
    fails.extend(r25)
    fails.extend(r26)

    if fails:
        print("\n==== 未覆盖（需处置：补保护 / 豁免写理由）====")
        for f in fails:
            print(f"  🔴 {f}")
        print(f"\nFAIL: {len(fails)} 项")
        return 1
    print("\nPASS: 托管结构体 GC 引用字段全覆盖（白名单外零缺口）+ 防再发规则零命中")
    return 0


if __name__ == "__main__":
    sys.exit(main())
