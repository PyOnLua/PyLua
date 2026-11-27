// zlib_mod.cpp — zlib 模块（v0.13，miniz 3.1.2 底座）。
// compress/decompress（wbits 15/-15/31/47，CPython 3.11+ 签名）、crc32/adler32、
// zlib.error（自定义类，仿 re 模块 __create_class__ 先例）。
// gzip 容器（wbits=31/47）头尾解析在本层：mz_inflate 流式（可回报输入消耗量——
// 尾部 CRC/ISIZE 定位与多成员拼接所需）；tdefl/tinfl 单发 API 无消耗量回报，不适用。
// 压缩字节与官方 zlib 不同（DEFLATE 标准互操作不受影响；测试只断言 roundtrip/crc）。

#include "../pyl.h"
#include "miniz.h"

#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>

namespace pyl {

namespace {

#define ARG(i) (vm.co->stack[args_base + (i)])

constexpr uint64_t Z_OUT_MAX = 256ull * 1024 * 1024;  // 单次解压输出上限（防线）

// 抛 zlib.error 实例（类从 vm.modules["zlib"].globals 取——rt_register_zlib 已建）；
// 类异常缺失时兜底 ValueError（bootstrap 期不会发生）
[[noreturn]] static void zthrow(VM& vm, const char* fmt, ...) {
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  Value cls = VAL_NONE;
  Value mv;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "zlib"), &mv) &&
      v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)
    dict_get_str(vm, ((Module*)v_ptr(mv))->globals, pyl_str_c(vm, "error"), &cls);
  if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
    Value args[1] = {v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false))};
    Value inst = pyl_call(vm, cls, args, 1);  // 传不钉：实参在 pyl_call 入口压栈成根
    pyl_throw(vm, inst);
  }
  pyl_error(vm, EXC_VALUE, "zlib: %s", msg);
}

static void z_arg_bytes(VM& vm, Value v, const uint8_t** d, uint32_t* n, const char* who) {
  // memoryview 轮：视图同收（C 连续限定，CPython PyBUF_SIMPLE 同判；released ValueError）
  const uint8_t* p = nullptr;  // R12
  if (pyl_buffer_view(vm, v, &p, n)) {
    *d = p;
    return;
  }
  pyl_error(vm, EXC_TYPE, "%s expects bytes-like data", who);
}

// kw 覆盖（位置参缺省时查同名 kw；js_dumps 惯用法）
static void z_opt_int(VM& vm, Dict* kw, int64_t* out, int nargs, int pos_slot,
                      uint32_t args_base, const char* name, int64_t dflt) {
  *out = dflt;
  if (nargs > pos_slot) {
    if (!v_as_int64(vm, ARG(pos_slot), out))
      pyl_error(vm, EXC_TYPE, "zlib: '%s' must be int", name);
    return;
  }
  if (kw) {
    Value v;
    if (dict_get_str(vm, kw, pyl_str_c(vm, name), &v)) {
      if (!v_as_int64(vm, v, out))
        pyl_error(vm, EXC_TYPE, "zlib: '%s' must be int", name);
    }
  }
}

// 流式 inflate：单流（15/-15）或 gzip 成员体（raw），输出进 out；
// *consumed 回报输入消耗（gzip 尾部定位用；单流传入 nullptr）
static void z_inflate_stream(VM& vm, const uint8_t* src, size_t n, int wbits,
                             std::string& out, size_t* consumed,
                             std::string* outer_out = nullptr) {
  auto cleanup = [&]() {
    std::string().swap(out);
    if (outer_out) std::string().swap(*outer_out);
  };
  mz_stream zs;
  memset(&zs, 0, sizeof(zs));
  if (mz_inflateInit2(&zs, wbits) != MZ_OK) {
    cleanup();
    zthrow(vm, "inflate init failed");
  }
  zs.next_in = const_cast<mz_uint8*>(src);
  zs.avail_in = (mz_uint32)n;
  char buf[65536];
  bool done = false;
  while (!done) {  // nokeep: 解压循环不产 GC 对象，zthrow 只在出错路径
    zs.next_out = (mz_uint8*)buf;
    zs.avail_out = sizeof(buf);
    int rc = mz_inflate(&zs, MZ_NO_FLUSH);
    out.append(buf, sizeof(buf) - zs.avail_out);
    if (out.size() > Z_OUT_MAX) {
      mz_inflateEnd(&zs);
      cleanup();
      zthrow(vm, "decompressed data too large (limit %llu bytes)", (unsigned long long)Z_OUT_MAX);
    }
    if (rc == MZ_STREAM_END) {
      done = true;
    } else if (rc == MZ_OK) {
      if (zs.avail_out == 0) continue;        // 缓冲满：继续扩
      if (zs.avail_in == 0) {                 // 输入耗尽仍非 STREAM_END：截断
        mz_inflateEnd(&zs);
        cleanup();
        zthrow(vm, "invalid or truncated data");
      }
      continue;
    } else {
      mz_inflateEnd(&zs);
      cleanup();
      zthrow(vm, "invalid or corrupted data (inflate rc=%d)", rc);
    }
  }
  size_t used = n - zs.avail_in;  // inflateEnd 前取值（尾部定位用）
  mz_inflateEnd(&zs);
  if (consumed) *consumed = used;
}

// gzip 多成员解压（wbits=31 通道）：逐成员头解析 + raw inflate + CRC32/ISIZE 尾校验
static void z_gzip_decompress(VM& vm, const uint8_t* src, size_t n, std::string& out) {
  auto fail_hdr = [&](const char* msg) {
    std::string().swap(out);
    zthrow(vm, "%s", msg);
  };
  size_t pos = 0;
  while (pos < n) {  // nokeep: 解压循环不产 GC 对象，zthrow 只在出错路径
    if (n - pos < 18 || src[pos] != 0x1f || src[pos + 1] != 0x8b || src[pos + 2] != 8)
      fail_hdr(pos == 0 ? "not in gzip format" : "trailing garbage after gzip member");
    uint8_t flg = src[pos + 3];
    size_t p = pos + 10;  // 魔数2+CM1+FLG1+MTIME4+XFL1+OS1
    if (flg & 4) {  // FEXTRA
      if (n - p < 2) fail_hdr("truncated gzip header (FEXTRA)");
      uint32_t xl = src[p] | (src[p + 1] << 8);
      if (n - p < 2 + xl) fail_hdr("truncated gzip header (FEXTRA)");
      p += 2 + xl;
    }
    if (flg & 8) {  // FNAME（z 终止）
      while (p < n && src[p]) p++;
      if (p >= n) fail_hdr("truncated gzip header (FNAME)");
      p++;
    }
    if (flg & 16) {  // FCOMMENT（z 终止）
      while (p < n && src[p]) p++;
      if (p >= n) fail_hdr("truncated gzip header (FCOMMENT)");
      p++;
    }
    if (flg & 2) {  // FHCRC
      if (n - p < 2) fail_hdr("truncated gzip header (FHCRC)");
      p += 2;
    }
    std::string body;
    size_t consumed = 0;
    z_inflate_stream(vm, src + p, n - p, -15, body, &consumed, &out);
    size_t t = p + consumed;
    // 成员解出之后的任何报错都先放掉 body / out（同上：longjmp 不跑析构，body 可达 256MB）
    auto fail = [&](const char* msg) {
      std::string().swap(body);
      std::string().swap(out);
      zthrow(vm, "%s", msg);
    };
    if (n - t < 8) fail("truncated gzip trailer");
    uint32_t crc = (uint32_t)src[t] | ((uint32_t)src[t + 1] << 8) |
                   ((uint32_t)src[t + 2] << 16) | ((uint32_t)src[t + 3] << 24);
    uint32_t isize = (uint32_t)src[t + 4] | ((uint32_t)src[t + 5] << 8) |
                     ((uint32_t)src[t + 6] << 16) | ((uint32_t)src[t + 7] << 24);
    if (crc != (uint32_t)mz_crc32(0, (const mz_uint8*)body.data(), body.size()))
      fail("CRC check failed");
    if (isize != (uint32_t)body.size()) fail("length check failed");
    // 多成员的总量上限（2026-11-26，审核报告高危 33）：z_inflate_stream 只管单个成员，原先
    // 逐成员 append 对总量没有限制——3 个 90MB 的成员解出 283MB，越过 256MB 上限
    if (out.size() + body.size() > Z_OUT_MAX) {
      std::string().swap(body);
      std::string().swap(out);
      zthrow(vm, "decompressed data too large (limit %llu bytes)", (unsigned long long)Z_OUT_MAX);
    }
    out.append(body);
    pos = t + 8;
  }
}

// ---------------- 模块函数 ----------------

// raw deflate（flags 由调用方定——窗口尺寸；保守上界起步，失败倍增重试）
static void z_raw_deflate_f(VM& vm, const uint8_t* d, uint32_t dn, mz_uint flags,
                            std::string& out) {
  size_t cap = (size_t)dn + dn / 16 + 4096;
  for (int attempt = 0; attempt < 8; attempt++) {
    uint8_t* buf = (uint8_t*)malloc(cap);
    if (!buf) pyl_error(vm, EXC_VALUE, "zlib: out of memory");
    size_t got = tdefl_compress_mem_to_mem(buf, cap, d, dn, (int)flags);
    if (got > 0) {
      out.assign((const char*)buf, got);
      free(buf);
      return;
    }
    free(buf);
    cap *= 2;
  }
  zthrow(vm, "raw deflate failed");
}

static void z_raw_deflate(VM& vm, const uint8_t* d, uint32_t dn, int lvl, std::string& out) {
  mz_uint flags = tdefl_create_comp_flags_from_zip_params(lvl, -15, 0);
  z_raw_deflate_f(vm, d, dn, flags, out);
}

// compress(data, level=-1, wbits=15)：15=zlib 头 / -15=raw / 31=gzip 容器（mtime=0，
// 对齐 CPython 3.11+ 语义——头 10 字节 + raw deflate + LE CRC32 + LE ISIZE）
static Value zn_compress(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "zlib.compress(data, level=-1, wbits=15)");
  const uint8_t* d = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t dn;
  z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.compress");
  int64_t level = -1, wbits = 15;
  z_opt_int(vm, kw, &level, nargs, 1, args_base, "level", -1);
  z_opt_int(vm, kw, &wbits, nargs, 2, args_base, "wbits", 15);
  if (level < -1 || level > 9)
    pyl_error(vm, EXC_VALUE, "zlib: level must be -1..9");
  // wbits 语义对齐 CPython：9..15 zlib（窗口尺寸）、-15..-9 raw、25..31 gzip
  if (!((wbits >= 9 && wbits <= 15) || (wbits >= -15 && wbits <= -9) ||
        (wbits >= 25 && wbits <= 31)))
    pyl_error(vm, EXC_VALUE, "zlib: invalid wbits value %lld", (long long)wbits);
  bool gz = wbits >= 25;                 // gzip 容器
  int lvl = level < 0 ? MZ_DEFAULT_LEVEL : (int)level;
  std::string out;
  if (wbits == 15) {
    mz_ulong cap = mz_compressBound(dn);
    uint8_t* buf = (uint8_t*)malloc(cap ? (size_t)cap : 1);
    if (!buf) pyl_error(vm, EXC_VALUE, "zlib: out of memory");
    mz_ulong ol = cap;
    int rc = mz_compress2(buf, &ol, d, dn, lvl);
    if (rc != MZ_OK) {
      free(buf);
      zthrow(vm, "compress failed (rc=%d)", rc);
    }
    Value v = v_ptrv(pyl_new_bytes(vm, buf, (uint32_t)ol));
    free(buf);
    return v;
  }
  int win = gz ? -15 : (int)wbits;  // raw 窗口（9..15 用 mz_compress2 固定 15——
                                     // 窗口差异只影响压缩字节，不断言）
  mz_uint flags = tdefl_create_comp_flags_from_zip_params(lvl, win, 0);
  z_raw_deflate_f(vm, d, dn, flags, out);
  if (gz) {  // gzip 容器（RFC 1952；FLG=0、mtime=0、OS=255）
    uint32_t crc = (uint32_t)mz_crc32(0, d, dn);
    std::string gz;
    gz.push_back((char)0x1f);
    gz.push_back((char)0x8b);
    gz.push_back((char)8);
    gz.push_back((char)0);                       // FLG
    gz.append(5, (char)0);                       // MTIME(4)=0 + XFL(1)
    gz.push_back((char)0xff);                    // OS=unknown
    gz += out;
    for (int i = 0; i < 4; i++) gz.push_back((char)((crc >> (8 * i)) & 0xff));
    uint32_t dn32 = (uint32_t)dn;
    for (int i = 0; i < 4; i++) gz.push_back((char)((dn32 >> (8 * i)) & 0xff));
    out.swap(gz);
  }
  return v_ptrv(pyl_new_bytes(vm, out.data(), (uint32_t)out.size()));
}

// decompress(data, wbits=15)：15/-15 单流；31=gzip 多成员；47=首字节嗅探
static Value zn_decompress(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "zlib.decompress(data, wbits=15)");
  const uint8_t* d = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t dn;
  z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.decompress");
  int64_t wbits = 15;
  z_opt_int(vm, kw, &wbits, nargs, 1, args_base, "wbits", 15);
  if (wbits == 47) {  // auto：仅辨 gzip/zlib（CPython 语义——raw 不在自动集）
    if (dn == 0) zthrow(vm, "empty input");
    wbits = d[0] == 0x1f ? 31 : 15;
  }
  if (wbits == 0) wbits = 15;  // zlib 语义：0=按头（对齐结果）
  std::string out;
  if (wbits == 31) {
    z_gzip_decompress(vm, d, dn, out);
  } else if ((wbits >= 9 && wbits <= 15) || (wbits >= -15 && wbits <= -9)) {
    // 注：底座不强制窗口上限（wbits<15 的流 CPython 报错、PyLua 可解——观察项记档）
    z_inflate_stream(vm, d, dn, (int)wbits, out, nullptr);
  } else {
    zthrow(vm, "invalid wbits value %lld", (long long)wbits);  // CPython 亦 zlib.error
  }
  return v_ptrv(pyl_new_bytes(vm, out.data(), (uint32_t)out.size()));
}

// crc32(data, value=0) / adler32(data, value=1)——数值与 CPython 恒等
static Value zn_crc32(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "zlib.crc32(data, value=0)");
  const uint8_t* d = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t dn;
  z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.crc32");
  int64_t v = 0;
  z_opt_int(vm, kw, &v, nargs, 1, args_base, "value", 0);
  return pyl_int(vm, (int64_t)(uint32_t)mz_crc32((mz_ulong)(uint32_t)v, d, dn));
}

static Value zn_adler32(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "zlib.adler32(data, value=1)");
  const uint8_t* d = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t dn;
  z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.adler32");
  int64_t v = 1;
  z_opt_int(vm, kw, &v, nargs, 1, args_base, "value", 1);
  return pyl_int(vm, (int64_t)(uint32_t)mz_adler32((mz_ulong)(uint32_t)v, d, dn));
}

static void z_mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  // B 级（2026-11-23 NTH 收口轮）：构造窗挂根（reg_native 同型）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;  // 先清（2026-11-23）：gc_alloc 不清零，半建对象被回收扫到时不读垃圾字段
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set_str(vm, m->globals, n->name, v_ptrv(n));
}

}  // namespace

void rt_register_zlib(VM& vm) {
  // 注册期挂根：模块对象 m 要跨下面的 __create_class__ 调用（跑 prelude 脚本）——作用域
  // 统一回收。其余构造（类实参/cls/版本键）在各自用完之前只有分配，不是 GC 点
  //（2026-11-25 起；原"逐个即 pin/必留"的 emergency 理由随之退役）
  RootScope scope(vm);
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  scope.keep(v_ptrv(m));
  m->name = nullptr;  // 先清（2026-11-23）：半建对象任何一次回收扫到都不读垃圾字段
  m->globals = nullptr;
  m->name = pyl_str_c(vm, "zlib");
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(m->name));
  dict_set_str(vm, vm.modules, m->name, v_ptrv(m));

  // zlib.error（继承 Exception；压缩/解压失败抛其实例——仿 re.error）
  {
    Value cc;
    if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, "__create_class__"), &cc) &&
        vm.exc_types[EXC_EXCEPTION]) {
      Value bases[1] = {v_ptrv(vm.exc_types[EXC_EXCEPTION])};
      Value args[3] = {v_ptrv(pyl_str_c(vm, "error")),
                       v_ptrv(pyl_new_tuple(vm, bases, 1)),
                       v_ptrv(pyl_new_dict(vm))};
      Value cls = pyl_call(vm, cc, args, 3);  // 实参在 pyl_call 入口复制入栈即成根
      dict_set_str(vm, m->globals, pyl_str_c(vm, "error"), cls);
    }
  }

  z_mod_fn(vm, m, "compress", zn_compress);
  z_mod_fn(vm, m, "decompress", zn_decompress);
  z_mod_fn(vm, m, "crc32", zn_crc32);
  z_mod_fn(vm, m, "adler32", zn_adler32);
  // 底座是 miniz（非官方 zlib）——版本串如实上报，quirk 记档
  dict_set_str(vm, m->globals, pyl_str_c(vm, "ZLIB_VERSION"), v_ptrv(pyl_str_c(vm, "3.1.2")));
}

}  // namespace pyl

