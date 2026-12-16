#!/usr/bin/env python3
# gen_codec_tables.py — 生成 src/core/codec_tables.inc（内置 CJK 码表，v0.11）
# 数据源：CPython 内置 codec（gbk/big5/shift_jis/gb18030）全量枚举（标准映射，非 Windows API）。
# 形态（.rodata 直读零解压；分块稀疏页表即压缩形态）：
#   单字节   CT_<X>_FWD1[128]   0x80..0xFF → uint16 BMP 码点（0 = 无效）
#   双字节   CT_<X>_LEADS[256]  {off,lo,hi}（lo>hi = lead 无效）+ CT_<X>_FWD[] 紧凑块（uint16，0 = 无效）
#   反向     CT_<X>_REV_UNI[]（uint16 升序）+ CT_<X>_REV_CODE[]（平行数组，二分查）
#   GB18030 四字节：CT_GBQ_LIN[] 线性段（uni/b4 双连续，公式覆盖 ~95% 空间）
#                  + CT_GBQ_B4[]/CT_GBQ_UNI[]（b4 升序不规则，decode 二分）
#                  + CT_GBQ_SUNI[]/CT_GBQ_SB4[]（uni 升序视图，encode 二分）
# 用法：python tools/gen_codec_tables.py   （约 20-60s；体积统计输出 stderr）

import sys, os

def enum_2byte(enc):
    fwd1 = [0] * 128
    m2 = {}
    for b in range(0x80, 0x100):
        try:
            s = bytes([b]).decode(enc)
            if len(s) == 1:
                fwd1[b - 0x80] = ord(s)
        except UnicodeDecodeError:
            pass
    for a in range(0x80, 0x100):
        for c in range(0x00, 0x100):
            try:
                s = bytes([a, c]).decode(enc)
                if len(s) == 1:
                    u = ord(s)
                    if u > 0xFFFF:
                        raise RuntimeError(f"{enc}: BMP 外双字节 0x{a:02X}{c:02X}")
                    m2[(a, c)] = u
            except UnicodeDecodeError:
                pass
    return fwd1, m2

def b4_val(q):
    return (q[0] << 24) | (q[1] << 16) | (q[2] << 8) | q[3]

def b4_next(v):  # 四字节（整数形）+1：d/c/b/a 依次进位（b,d∈0x30-0x39，a,c∈0x81-0xFE）
    a, b, c, d = (v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF
    d += 1
    if d > 0x39: d = 0x30; c += 1
    if c > 0xFE: c = 0x81; b += 1
    if b > 0x39: b = 0x30; a += 1
    assert a <= 0xFE, "b4 overflow"
    return (a << 24) | (b << 16) | (c << 8) | d

def b4_seq(v):
    # b4 → 混合进制序号（d/c/b/a 权重 1/10/1260/12600——b,d 是十进制位，a,c 是 126 进制位）。
    # 线性段内 uni ↔ seq 严格线性；seq ↔ b4 经 seq_b4 反解（整数加减不成立，勿"优化"）。
    a, b, c, d = (v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF
    return (d - 0x30) + 10 * (c - 0x81) + 1260 * (b - 0x30) + 12600 * (a - 0x81)

def enum_gb18030_quad():
    # 反向枚举（GB18030 四字节空间与 Unicode 一一对应，反向 = 正向全集）；
    # key 一律整数形（b4_val），避免 bytes/tuple 比较型不匹配
    pairs = {}
    for cp in range(0x80, 0x110000):
        if 0xD800 <= cp <= 0xDFFF:
            continue
        try:
            b = chr(cp).encode('gb18030')
            if len(b) == 4:
                pairs[b4_val(b)] = cp
        except UnicodeEncodeError:
            pass
    # 抽验往返
    for v, cp in list(pairs.items())[:1000]:
        assert v.to_bytes(4, 'big').decode('gb18030') == chr(cp)
    return pairs

def split_ranges(pairs, min_run=16):
    items = sorted(pairs.items())  # key 已是整数 b4，升序
    ranges, irregular = [], []
    i = 0
    while i < len(items):
        j = i
        while j + 1 < len(items) and items[j][1] + 1 == items[j + 1][1] \
                and b4_next(items[j][0]) == items[j + 1][0]:
            j += 1
        if j - i + 1 >= min_run:
            ranges.append((items[i][1], items[j][1], b4_seq(items[i][0])))  # b4_lo 存混合进制序号
        else:
            irregular.extend(items[i:j + 1])
        i = j + 1
    return ranges, irregular

def fmt_u16(vals, per=12):
    out = []
    for i in range(0, len(vals), per):
        out.append('  ' + ','.join(f'0x{v:04X}' for v in vals[i:i + per]) + ',')
    return '\n'.join(out)

def fmt_u32(vals, per=8):
    out = []
    for i in range(0, len(vals), per):
        out.append('  ' + ','.join(f'0x{v:08X}' for v in vals[i:i + per]) + ',')
    return '\n'.join(out)

def emit_2byte(w, tag, fwd1, m2):
    leads = []
    fwd = []
    # 反向 = 双字节对 + 单字节区（如 SJIS 半角假名；code<0x100 与双字节不冲突）
    rev = sorted([(u, (a << 8) | c) for (a, c), u in m2.items()]
                 + [(fwd1[b - 0x80], b) for b in range(0x80, 0x100) if fwd1[b - 0x80]])
    for a in range(256):
        trails = sorted(c for (x, c) in m2 if x == a)
        if trails:
            lo, hi = trails[0], trails[-1]
            off = len(fwd)
            fwd.extend([m2.get((a, c), 0) for c in range(lo, hi + 1)])
            leads.append((off, lo, hi))
        else:
            leads.append((0, 1, 0))  # lo>hi = 无效
    w.write(f'static const uint16_t CT_{tag}_FWD1[128] = {{\n{fmt_u16(fwd1)}\n}};\n')
    w.write(f'static const uint16_t CT_{tag}_FWD[{len(fwd)}] = {{\n{fmt_u16(fwd)}\n}};\n')
    w.write(f'static const struct ct_lead CT_{tag}_LEADS[256] = {{\n')
    for i in range(0, 256, 8):
        row = ', '.join(f'{{{o},{l},{h}}}' for o, l, h in leads[i:i + 8])
        w.write('  ' + row + ',\n')
    w.write('};\n')
    w.write(f'static const uint16_t CT_{tag}_REV_UNI[{len(rev)}] = {{\n'
            f'{fmt_u16([u for u, _ in rev])}\n}};\n')
    w.write(f'static const uint16_t CT_{tag}_REV_CODE[{len(rev)}] = {{\n'
            f'{fmt_u16([c for _, c in rev])}\n}};\n')
    return {'fwd1': 256, 'fwd': len(fwd) * 2, 'leads': 256 * 8,
            'rev': len(rev) * 4, 'total': 256 + len(fwd) * 2 + 2048 + len(rev) * 4}

def main():
    out_path = os.path.join(os.path.dirname(__file__), '..', 'src', 'core', 'codec_tables.inc')
    sizes = {}
    parts = []
    class W:
        def write(self, s): parts.append(s)
    w = W()
    w.write('// codec_tables.inc — 内置 CJK 码表（tools/gen_codec_tables.py 生成，勿手改）\n')
    w.write('// 数据：CPython 内置 codec 全量枚举（gbk/big5/shift_jis/gb18030，标准映射）。\n')
    w.write('// GB18030 双字节独立成表（与 GBK 有微量差异，不复用）；四字节 = 线性段 + 不规则双视图。\n\n')
    w.write('struct ct_lead { uint32_t off; uint16_t lo, hi; };  // lo>hi = lead 无效\n')
    w.write('struct ct_lin  { uint32_t uni_lo, uni_hi, b4_lo; };  // GB18030 线性段\n\n')
    for enc, tag in [('gbk', 'GBK'), ('big5', 'BIG5'), ('shift_jis', 'SJIS'), ('gb18030', 'GB2')]:
        fwd1, m2 = enum_2byte(enc)
        sizes[tag] = emit_2byte(w, tag, fwd1, m2)
        print(f'{enc}: 1B={sum(1 for v in fwd1 if v)} 2B={len(m2)}', file=sys.stderr)
    # GB18030 四字节
    quad = enum_gb18030_quad()
    lins, irr = split_ranges(quad)
    irr_b4 = sorted(irr)                      # (b4 int, uni) 升序
    irr_uni = sorted(irr, key=lambda kv: kv[1])
    w.write(f'static const struct ct_lin CT_GBQ_LIN[{len(lins)}] = {{\n')
    for i in range(0, len(lins), 4):
        row = ', '.join(f'{{{u0},{u1},{b}}}' for u0, u1, b in lins[i:i + 4])
        w.write('  ' + row + ',\n')
    w.write('};\n')
    w.write(f'static const uint32_t CT_GBQ_B4[{len(irr)}] = {{\n{fmt_u32([q for q, _ in irr_b4])}\n}};\n')
    w.write(f'static const uint32_t CT_GBQ_UNI[{len(irr)}] = {{\n{fmt_u32([u for _, u in irr_b4])}\n}};\n')
    w.write(f'static const uint32_t CT_GBQ_SUNI[{len(irr_uni)}] = {{\n{fmt_u32([u for _, u in irr_uni])}\n}};\n')
    w.write(f'static const uint32_t CT_GBQ_SB4[{len(irr_uni)}] = {{\n{fmt_u32([q for q, _ in irr_uni])}\n}};\n')
    sizes['GBQ'] = {'lin': len(lins) * 12, 'irr': len(irr) * 16,
                    'total': len(lins) * 12 + len(irr) * 16}
    print(f'gb18030 quad: total={len(quad)} ranges={len(lins)} irregular={len(irr)}',
          file=sys.stderr)
    tmp_path = out_path + '.tmp'
    try:
        with open(tmp_path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(''.join(parts))
        os.replace(tmp_path, out_path)
    except BaseException:
        try:
            os.remove(tmp_path)
        except OSError:
            pass
        raise
    grand = sum(s['total'] for s in sizes.values())
    for k, s in sizes.items():
        print(f"{k}: {s['total']/1024:.1f}KB", file=sys.stderr)
    print(f'TOTAL .rodata ≈ {grand/1024:.1f}KB, inc text = {sum(len(p) for p in parts)/1024:.0f}KB',
          file=sys.stderr)

if __name__ == '__main__':
    main()
