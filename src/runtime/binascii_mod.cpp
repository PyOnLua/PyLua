// binascii_mod.cpp — _binascii 原生核（hex / unhex / quoted-printable）
// ============================================================================
// 2026-12-25 性能轮：binascii.pyl 的纯 Python 热点下沉为原生 C++：
//   hexlify(data, sep=None, bytes_per_sep=1) / unhexlify(data)
//   b2a_qp(data, quotetabs=False, istext=True, header=False) / a2b_qp(data, header=False)
// 单次扫描 + 静态表；QP 行宽/软换行语义对齐 CPython binascii。
// ============================================================================

#include "../nat_args.h"
#include "../pyl.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace pyl {

namespace {

static const char HEX_LC[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
static const char HEX_UP[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};

static void b_arg_bytes(VM &vm, Value v, const uint8_t **d, uint32_t *n, const char *who) {
    const uint8_t *p = nullptr;
    if (pyl_buffer_view(vm, v, &p, n)) {
        *d = p;
        return;
    }
    pyl_error(vm, EXC_TYPE, "%s expects bytes-like data", who);
}

static int hexval(uint8_t c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static Value bn_hexlify(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "hexlify() takes at least 1 argument");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "hexlify() takes at most 3 arguments (%d given)", nargs - 1);
    const uint8_t *d = nullptr;
    uint32_t n = 0;
    b_arg_bytes(vm, ARG(0), &d, &n, "hexlify");
    bool has_sep = nargs >= 2 && ARG(1) != VAL_NONE;
    uint32_t sep_n = 0;
    const uint8_t *sep = nullptr;
    if (has_sep) {
        b_arg_bytes(vm, ARG(1), &sep, &sep_n, "hexlify");
        if (sep_n != 1)
            pyl_error(vm, EXC_VALUE, "sep must be length 1.");
    }
    int64_t bps = 1;
    if (nargs >= 3) {
        if (!v_as_int64(vm, ARG(2), &bps))
            pyl_error(vm, EXC_TYPE, "bytes_per_sep must be int");
    }
    if (bps == 0)
        pyl_error(vm, EXC_VALUE, "bytes_per_sep cannot be zero");
    uint64_t npairs = n;
    if (!has_sep) {
        if (n > 0x3FFFFFFFu)
            pyl_error(vm, EXC_OVERFLOW, "hex string too large");
        Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + (size_t)n * 2);
        out->hash = 0;
        out->len = n * 2;
        uint8_t *w = (uint8_t *)out->data;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t b = d[i];
            w[2 * i] = (uint8_t)HEX_LC[b >> 4];
            w[2 * i + 1] = (uint8_t)HEX_LC[b & 15];
        }
        return v_ptrv(out);
    }
    uint64_t step = bps < 0 ? (~(uint64_t)bps + 1u) : (uint64_t)bps;
    if (step == 0)
        pyl_error(vm, EXC_VALUE, "bytes_per_sep cannot be zero");
    // 分组：正数从右对齐（首组 (n % step) 或 step）；负数从左按 step 个字节一组（与 CPython / memoryview.hex 一致）
    uint64_t ngroups;
    uint64_t first_group = 0;
    if (bps > 0) {
        uint64_t rem = npairs % step;
        ngroups = (npairs + step - 1) / step;
        first_group = rem ? rem : step;
    } else {
        ngroups = (npairs + step - 1) / step;
        first_group = step;
    }
    if (npairs == 0) {
        return v_ptrv(pyl_new_bytes(vm, nullptr, 0));
    }
    uint64_t total = npairs * 2 + (ngroups - 1);
    if (total > 0x3FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "hex string too large");
    std::unique_ptr<uint8_t, decltype(&std::free)> buf(
        (uint8_t *)std::malloc((size_t)total ? (size_t)total : 1), &std::free);
    if (!buf)
        pyl_error(vm, EXC_MEMORY, "memory error");
    uint64_t w = 0, idx = 0; // idx = byte pos
    uint64_t cur_group = 0;
    uint64_t group_limit = first_group;
    uint64_t groups_done = 0;
    while (idx < npairs) {
        if (cur_group == group_limit && groups_done + 1 < ngroups) {
            buf.get()[w++] = sep[0];
            groups_done++;
            cur_group = 0;
            group_limit = step;
        }
        uint8_t b = d[idx++];
        buf.get()[w++] = (uint8_t)HEX_LC[b >> 4];
        buf.get()[w++] = (uint8_t)HEX_LC[b & 15];
        cur_group++;
    }
    return v_ptrv(pyl_new_bytes(vm, buf.get(), (uint32_t)w));
}

static Value bn_unhexlify(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "unhexlify() takes exactly one argument");
    const uint8_t *d = nullptr;
    uint32_t n = 0;
    b_arg_bytes(vm, ARG(0), &d, &n, "unhexlify");
    if (n % 2 != 0)
        pyl_error(vm, EXC_VALUE, "Odd-length string");
    static const uint8_t HEXV[256] = {
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
          0,  1,  2,  3,  4,  5,  6,  7,  8,  9,255,255,255,255,255,255,
        255, 10, 11, 12, 13, 14, 15,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255, 10, 11, 12, 13, 14, 15,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,
        255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255};
    uint32_t outn = n / 2;
    Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + outn);
    out->hash = 0;
    out->len = outn;
    uint8_t *w = (uint8_t *)out->data;
    // 快路径：无空白/纯 hex（常见）；含空白或非法字符回落逐字节扫描。
    bool simple = true;
    for (uint32_t k = 0; k < n; k += 2) {
        uint8_t hi = HEXV[d[k]], lo = HEXV[d[k + 1]];
        if ((hi | lo) == 255) { simple = false; break; } // 255 任一 → bitwise OR 仍 255? 255|x=255 yes
        w[k >> 1] = (uint8_t)((hi << 4) | lo);
    }
    if (simple)
        return v_ptrv(out);
    // CPython binascii.unhexlify 不接受空白/非 hex 字符：统一报 Non-hexadecimal digit found
    pyl_error(vm, EXC_VALUE, "Non-hexadecimal digit found");
}

static Value bn_a2b_qp(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "a2b_qp() takes 1 or 2 arguments");
    const uint8_t *d = nullptr;
    uint32_t n = 0;
    b_arg_bytes(vm, ARG(0), &d, &n, "a2b_qp");
    bool header = nargs >= 2 && v_truthy_raw(ARG(1));
    std::vector<uint8_t> out;
    out.reserve(n);
    uint32_t i = 0;
    while (i < n) {
        uint8_t b = d[i];
        if (b == '=') {
            if (i + 1 < n && d[i + 1] == '\n') {
                i += 2;
                continue;
            }
            if (i + 2 < n) {
                int hi = hexval(d[i + 1]), lo = hexval(d[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back((uint8_t)((hi << 4) | lo));
                    i += 3;
                    continue;
                }
            }
            pyl_error(vm, EXC_VALUE, "Incomplete or invalid multibyte sequence");
        }
        if (b == '_' && header)
            out.push_back(' ');
        else
            out.push_back(b);
        i++;
    }
    return v_ptrv(pyl_new_bytes(vm, out.empty() ? (const uint8_t *)"" : out.data(), (uint32_t)out.size()));
}

static Value bn_b2a_qp(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 4)
        pyl_error(vm, EXC_TYPE, "b2a_qp() takes 1 to 4 arguments");
    const uint8_t *d = nullptr;
    uint32_t n = 0;
    b_arg_bytes(vm, ARG(0), &d, &n, "b2a_qp");
    bool quotetabs = nargs >= 2 && v_truthy_raw(ARG(1));
    bool istext = nargs < 3 || v_truthy_raw(ARG(2));
    bool header = nargs >= 4 && v_truthy_raw(ARG(3));
    std::vector<uint8_t> out;
    out.reserve(n + n / 16 + 8);
    int col = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = d[i];
        if (c == '\n' && istext && !header) {
            out.push_back('\n');
            col = 0;
            continue;
        }
        bool enc;
        if (c == ' ' || c == '\t') {
            bool at_end = (i + 1 == n) || (istext && d[i + 1] == '\n');
            enc = quotetabs || at_end;
        } else {
            enc = (c == '=' || c < 0x21 || c > 0x7e);
        }
        uint8_t piece[3];
        int plen;
        if (header && c == ' ' && !enc) {
            piece[0] = '_';
            plen = 1;
        } else if (header && c == '_') {
            enc = true;
            piece[0] = '=';
            piece[1] = (uint8_t)HEX_UP[0];
            piece[2] = (uint8_t)HEX_UP[0]; // placeholder overwritten below
            plen = 3;
        } else if (enc) {
            piece[0] = '=';
            piece[1] = (uint8_t)HEX_UP[c >> 4];
            piece[2] = (uint8_t)HEX_UP[c & 15];
            plen = 3;
        } else {
            piece[0] = c;
            plen = 1;
        }
        if (header && c == '_') { // '_' -> =5F
            piece[0] = '=';
            piece[1] = '5';
            piece[2] = 'F';
            plen = 3;
        }
        if (col + plen > 75) {
            out.push_back('=');
            out.push_back('\n');
            col = 0;
        }
        out.insert(out.end(), piece, piece + plen);
        col += plen;
    }
    return v_ptrv(pyl_new_bytes(vm, out.empty() ? (const uint8_t *)"" : out.data(), (uint32_t)out.size()));
}

static void b_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}

} // namespace

void rt_register_binascii(VM &vm) {
    Module *m = (Module *)v_ptr(native_register_module(vm, "_binascii"));
    b_mod_fn(vm, m, "hexlify", bn_hexlify);
    b_mod_fn(vm, m, "unhexlify", bn_unhexlify);
    b_mod_fn(vm, m, "b2a_qp", bn_b2a_qp);
    b_mod_fn(vm, m, "a2b_qp", bn_a2b_qp);
}

} // namespace pyl
