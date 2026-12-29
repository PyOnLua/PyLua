# -*- coding: utf-8 -*-
# gen_case_tables.py — 由 CPython 生成 Unicode 大小写映射/判定表（v0.12 #5）
# 产物：src/core/case_tables.inc（vendored 提交仓库——codec_tables.inc 同型先例）
# 运行：python tools/gen_case_tables.py（在仓库根）
# 范围：0..0x2FFFF（有 case 语义的最大码点为 Adlam 0x1E943——断言封顶）
import unicodedata, io, os

MAX = 0x30000

upper_pairs, lower_pairs, title_pairs = {}, {}, {}
upper_full, lower_full, title_full = {}, {}, {}
isupper_f, islower_f, istitle_f, cased_f = [], [], [], []

for c in range(MAX):
    ch = chr(c)
    u, l, t = ch.upper(), ch.lower(), ch.title()
    if len(u) == 1:
        if u != ch: upper_pairs[c] = ord(u)
    else:
        upper_full[c] = u
    if len(l) == 1:
        if l != ch: lower_pairs[c] = ord(l)
    else:
        lower_full[c] = l
    if len(t) == 1:
        if t != u: title_pairs[c] = ord(t)     # title 专属（Lt 结果，upper 不同）
    else:
        title_full[c] = t
    isupper_f.append(ch.isupper())
    islower_f.append(ch.islower())
    istitle_f.append(ch.istitle())
    cased_f.append(ch.isupper() or ch.islower() or u != ch or l != ch)

assert max(list(upper_pairs) + list(lower_pairs) + list(title_pairs) +
           list(upper_full) + list(lower_full) + list(title_full)) < MAX, "范围封顶失效"

# XID_Start / XID_Continue（str.isidentifier 语义；全 Unicode 0x80..0x10FFFF）
id_start_f, id_cont_f = [], []
for c in range(0x80, 0x110000):
    ch = chr(c)
    id_start_f.append(ch.isidentifier())
    id_cont_f.append(('a' + ch).isidentifier())

def seg_delta(pairs):
    """连续 cp 且同 delta → 段；其余例外"""
    segs, exc = [], []
    keys = sorted(pairs)
    i = 0
    while i < len(keys):
        start = keys[i]
        delta = pairs[start] - start
        count = 1
        while (start + count) in pairs and pairs[start + count] - (start + count) == delta:
            count += 1
        if count >= 2:
            segs.append((start, count, delta))
            i += count
        else:
            exc.append((start, pairs[start]))
            i += 1
    return segs, exc

def seg_flags(flags, base=0):
    segs = []
    start = None
    for i, f in enumerate(flags):
        if f and start is None: start = i
        elif not f and start is not None:
            segs.append((base + start, i - start)); start = None
    if start is not None: segs.append((base + start, len(flags) - start))
    return segs

us, ue = seg_delta(upper_pairs)
ls, le = seg_delta(lower_pairs)
ts, te = seg_delta(title_pairs)
iup = seg_flags(isupper_f)
ilo = seg_flags(islower_f)
iti = seg_flags(istitle_f)
ica = seg_flags(cased_f)
ids = seg_flags(id_start_f, 0x80)
idc = seg_flags(id_cont_f, 0x80)

def emit_pairs(name, segs, exc):
    out = []
    out.append("static const struct { uint32_t start; uint32_t count; int32_t delta; } %s_segs[] = {" % name)
    for s in segs:
        out.append("  {0x%X,%d,%d}," % s)
    out.append("};")
    out.append("static const struct { uint32_t cp; uint32_t to; } %s_exc[] = {" % name)
    for e in exc:
        out.append("  {0x%X,0x%X}," % e)
    out.append("};")
    return out, len(segs) * 12 + len(exc) * 8

def emit_full(name, mp):
    out = []
    out.append("static const struct { uint32_t cp; const char* s; uint32_t len; } %s_full[] = {" % name)
    for c in sorted(mp):
        b = mp[c].encode("utf-8")
        esc = "".join("\\x%02x" % x for x in b)
        out.append('  {0x%X,"%s",%d},' % (c, esc, len(b)))
    out.append("};")
    return out, len(mp) * 16 + sum(len(mp[c].encode()) for c in mp)

def emit_flag(name, segs):
    out = []
    out.append("static const struct { uint32_t start; uint32_t count; } %s_segs[] = {" % name)
    for s in segs:
        out.append("  {0x%X,%d}," % s)
    out.append("};")
    return out, len(segs) * 8

lines = ["// case_tables.inc — Unicode 大小写映射/判定表（v0.12 #5）",
         "// 由 tools/gen_case_tables.py 从 CPython %s 生成——勿手改" % unicodedata.unidata_version,
         "// 覆盖 0..0x2FFFF（有 case 语义最大码点 Adlam 0x1E943）；查询走二分（core/unicase.cpp）",
         "#pragma once", ""]
total = 0
for name, (segs, exc) in (("uni_upper", (us, ue)), ("uni_lower", (ls, le)), ("uni_title", (ts, te))):
    lsout, sz = emit_pairs(name, segs, exc)
    lines += lsout + [""]; total += sz
for name, mp in (("uni_upper", upper_full), ("uni_lower", lower_full), ("uni_title", title_full)):
    lsout, sz = emit_full(name, mp)
    lines += lsout + [""]; total += sz
for name, segs in (("uni_isupper", iup), ("uni_islower", ilo), ("uni_istitle", iti), ("uni_cased", ica)):
    lsout, sz = emit_flag(name, segs)
    lines += lsout + [""]; total += sz
for name, segs in (("uni_id_start", ids), ("uni_id_cont", idc)):
    lsout, sz = emit_flag(name, segs)
    lines += lsout + [""]; total += sz

out_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "core", "case_tables.inc")
tmp_path = out_path + ".tmp"
try:
    with io.open(tmp_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(tmp_path, out_path)
except BaseException:
    try:
        os.remove(tmp_path)
    except OSError:
        pass
    raise
print("written src/core/case_tables.inc  ~%d bytes data; segs: upper=%d(+%d exc,%d full) "
      "lower=%d(+%d,%d) title=%d(+%d,%d) flags: up=%d lo=%d ti=%d cased=%d id_start=%d id_cont=%d"
      % (total, len(us), len(ue), len(upper_full), len(ls), len(le), len(lower_full),
         len(ts), len(te), len(title_full), len(iup), len(ilo), len(iti), len(ica),
         len(ids), len(idc)))
