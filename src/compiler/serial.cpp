// serial.cpp — .plc 字节码序列化/反序列化（技术方案 §6.4）。
// 格式：magic "PyL\0" | version | Proto 树（code/常量/嵌套/描述符/行号/异常表）| CRC32。
// 常量池 Value：int48 / double / Str（字节串，加载时重新驻留）；嵌套 Proto 以索引引用。

#include "../pyl.h"
#include <vector>
#include <string>

namespace pyl {

// ---------------- CRC32（IEEE，查表免生成——逐位多项式，文件小可接受） ----------------
static uint32_t crc32_buf(const uint8_t* p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) {
    c ^= p[i];
    for (int k = 0; k < 8; k++)
      c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
  }
  return c ^ 0xFFFFFFFFu;
}

struct Writer {
  std::vector<uint8_t> b;
  void w8(uint8_t v) { b.push_back(v); }
  void w32(uint32_t v) {
    for (int i = 0; i < 4; i++) w8((uint8_t)(v >> (i * 8)));
  }
  void w64(uint64_t v) {
    for (int i = 0; i < 8; i++) w8((uint8_t)(v >> (i * 8)));
  }
  void wstr(const char* p, uint32_t n) {
    w32(n);
    for (uint32_t i = 0; i < n; i++) w8((uint8_t)p[i]);
  }
};

struct Reader {
  const uint8_t* p;
  size_t n, pos = 0;
  bool bad = false;
  uint8_t r8() { return pos < n ? p[pos++] : (bad = true, 0); }
  uint32_t r32() {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)r8() << (i * 8);
    return v;
  }
  uint64_t r64() {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)r8() << (i * 8);
    return v;
  }
  bool rstr(char** out, uint32_t* len) {
    uint32_t l = r32();
    if (bad || l > 16 * 1024 * 1024 || pos + l > n) { bad = true; return false; }
    *out = (char*)(p + pos);
    pos += l;
    *len = l;
    return true;
  }
};

// ---------------- 序列化 ----------------
static void ser_proto(Writer& w, Proto* p) {
  // 名称/源名/模块名（可空）
  if (p->name) { w.w8(1); w.wstr(p->name->data, p->name->len); } else w.w8(0);
  if (p->source) { w.w8(1); w.wstr(p->source->data, p->source->len); } else w.w8(0);
  if (p->module_name) { w.w8(1); w.wstr(p->module_name->data, p->module_name->len); } else w.w8(0);
  w.w32(p->ncode);
  for (uint32_t i = 0; i < p->ncode; i++) w.w32(p->code[i]);
  for (uint32_t i = 0; i < p->ncode; i++) w.w32(p->lines[i]);
  // 常量池（int48/double/str；不支持其他类型——编译产物只含这三类）
  w.w32(p->nk);
  for (uint32_t i = 0; i < p->nk; i++) {
    Value v = p->k[i];
    if (v_is_int(v)) {
      w.w8(1);
      w.w64((uint64_t)v_int(v));
    } else if (v_is_double(v)) {
      w.w8(2);
      w.w64(__builtin_bit_cast(uint64_t, v_dbl(v)));
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
      Str* s = (Str*)v_ptr(v);
      w.w8(3);
      w.wstr(s->data, s->len);
    } else {
      w.w8(0);  // 未知类型占位（不应出现）
    }
  }
  // 嵌套 Proto
  w.w32(p->nprotos);
  for (uint32_t i = 0; i < p->nprotos; i++) ser_proto(w, p->protos[i]);
  // upvalue 描述符
  w.w32(p->nupvals);
  for (uint32_t i = 0; i < p->nupvals; i++) {
    UpvalDesc& d = p->upvals[i];
    if (d.name) { w.w8(1); w.wstr(d.name->data, d.name->len); } else w.w8(0);
    w.w8(d.instack);
    w.w8(d.idx);
  }
  // 参数名
  w.w32(p->nparam_names);
  for (uint32_t i = 0; i < p->nparam_names; i++) {
    Str* s = p->param_names[i];
    if (s) { w.w8(1); w.wstr(s->data, s->len); } else w.w8(0);
  }
  // 异常表
  w.w32(p->ntry);
  for (uint32_t i = 0; i < p->ntry; i++) {
    w.w32(p->tryb[i].start);
    w.w32(p->tryb[i].end);
    w.w32(p->tryb[i].handler);
    w.w8(p->tryb[i].depth);
  }
  w.w8(p->numparams);
  w.w8(p->is_vararg);
  w.w8(p->has_kwargs);
  w.w8(p->maxstack);
  w.w32(p->flags);
}

bool pyl_serialize(VM& vm, Proto* p, const char* path) {
  (void)vm;
  Writer w;
  w.b.push_back('P'); w.b.push_back('y'); w.b.push_back('L'); w.b.push_back(0);
  w.w32(1);  // format version
  ser_proto(w, p);
  uint32_t crc = crc32_buf(w.b.data(), w.b.size());
  w.w32(crc);
  FILE* f = fopen(path, "wb");
  if (!f) return false;
  size_t wr = fwrite(w.b.data(), 1, w.b.size(), f);
  fclose(f);
  return wr == w.b.size();
}

// ---------------- 反序列化 ----------------
static Proto* deser_proto(VM& vm, Reader& r);

static Proto* alloc_proto(VM& vm, uint32_t ncode, uint32_t nk, uint32_t nprotos,
                          uint32_t nupvals, uint32_t nparams, uint32_t ntry) {
  Proto* p = (Proto*)gc_alloc(vm, T_PROTO, sizeof(Proto));
  memset((char*)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
  p->ncode = ncode;
  p->code = (Instruction*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (ncode + 1) * sizeof(Instruction));
  p->lines = (uint32_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (ncode + 1) * sizeof(uint32_t));
  p->nk = nk;
  p->k = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (nk + 1) * sizeof(Value));
  p->nprotos = (uint16_t)nprotos;
  p->protos = (Proto**)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (nprotos + 1) * sizeof(Proto*));
  p->nupvals = (uint8_t)nupvals;
  p->upvals = (UpvalDesc*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (nupvals + 1) * sizeof(UpvalDesc));
  p->nparam_names = (uint8_t)nparams;
  p->param_names = (Str**)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (nparams + 1) * sizeof(Str*));
  p->ntry = (uint16_t)ntry;
  p->tryb = (TryBlock*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (ntry + 1) * sizeof(TryBlock));
  return p;
}

static Proto* deser_proto(VM& vm, Reader& r) {
  char* s;
  uint32_t sl;
  Str* name = nullptr;
  if (r.r8() && r.rstr(&s, &sl)) name = pyl_str_new(vm, s, sl, true);
  Str* source = nullptr;
  if (r.r8() && r.rstr(&s, &sl)) source = pyl_str_new(vm, s, sl, true);
  Str* modname = nullptr;
  if (r.r8() && r.rstr(&s, &sl)) modname = pyl_str_new(vm, s, sl, true);
  if (r.bad) return nullptr;
  uint32_t ncode = r.r32();
  if (r.bad || ncode > 16 * 1024 * 1024) return nullptr;
  std::vector<uint32_t> code(ncode), lines(ncode);
  for (uint32_t i = 0; i < ncode && !r.bad; i++) code[i] = r.r32();
  for (uint32_t i = 0; i < ncode && !r.bad; i++) lines[i] = r.r32();
  uint32_t nk = r.r32();
  if (r.bad || nk > 0x1FFFF) return nullptr;
  struct KEnt { uint8_t tag; uint64_t u; std::string s; };
  std::vector<KEnt> ks(nk);
  for (uint32_t i = 0; i < nk && !r.bad; i++) {
    ks[i].tag = r.r8();
    if (ks[i].tag == 1 || ks[i].tag == 2) ks[i].u = r.r64();
    else if (ks[i].tag == 3) {
      char* kp; uint32_t kl;
      if (!r.rstr(&kp, &kl)) break;
      ks[i].s.assign(kp, kl);
    }
  }
  // 嵌套 Proto（流式顺序：先于 upvals）
  uint32_t nprotos = r.r32();
  if (r.bad || nprotos > 4096) return nullptr;
  std::vector<Proto*> children;
  for (uint32_t i = 0; i < nprotos && !r.bad; i++) {
    Proto* c = deser_proto(vm, r);
    if (!c) return nullptr;
    children.push_back(c);
  }
  // upvalue 描述符（临时）
  uint32_t nup = r.r32();
  if (r.bad || nup > 255) return nullptr;
  struct UEnt { Str* name; uint8_t instack, idx; };
  std::vector<UEnt> us(nup);
  for (uint32_t i = 0; i < nup && !r.bad; i++) {
    if (r.r8()) {
      if (!r.rstr(&s, &sl)) break;
      us[i].name = pyl_str_new(vm, s, sl, true);
    } else {
      us[i].name = nullptr;
    }
    us[i].instack = r.r8();
    us[i].idx = r.r8();
  }
  // 参数名（临时）
  uint32_t npn = r.r32();
  if (r.bad || npn > 255) return nullptr;
  std::vector<Str*> pns(npn, nullptr);
  for (uint32_t i = 0; i < npn && !r.bad; i++) {
    if (r.r8()) {
      if (!r.rstr(&s, &sl)) break;
      pns[i] = pyl_str_new(vm, s, sl, true);
    }
  }
  // 异常表（临时）
  uint32_t ntry = r.r32();
  if (r.bad || ntry > 4096) return nullptr;
  std::vector<TryBlock> tbs(ntry);
  for (uint32_t i = 0; i < ntry && !r.bad; i++) {
    tbs[i].start = r.r32();
    tbs[i].end = r.r32();
    tbs[i].handler = r.r32();
    tbs[i].depth = r.r8();
  }
  uint8_t numparams = r.r8();
  uint8_t is_vararg = r.r8();
  uint8_t has_kwargs = r.r8();
  uint8_t maxstack = r.r8();
  uint32_t flags = r.r32();
  if (r.bad) return nullptr;
  // 结构校验（CRC 只保证完整、不保证合法；畸形 .plc 会让 VM 跳飞）
  if (numparams > 250 || maxstack > 250 ||
      (uint32_t)numparams + is_vararg + has_kwargs + 2 > maxstack)
    return nullptr;
  for (uint32_t i = 0; i < ntry; i++) {
    if (tbs[i].start > tbs[i].end || tbs[i].end > ncode || tbs[i].handler > ncode)
      return nullptr;
  }
  // 组装
  Proto* p = alloc_proto(vm, ncode, nk, nprotos, nup, npn, ntry);
  p->name = name;
  p->source = source;
  p->module_name = modname;
  memcpy(p->code, code.data(), (size_t)ncode * sizeof(uint32_t));
  memcpy(p->lines, lines.data(), (size_t)ncode * sizeof(uint32_t));
  for (uint32_t i = 0; i < nk; i++) {
    if (ks[i].tag == 1) p->k[i] = pyl_int(vm, (int64_t)ks[i].u);
    else if (ks[i].tag == 2) p->k[i] = v_dblv(__builtin_bit_cast(double, ks[i].u));
    else if (ks[i].tag == 3) p->k[i] = v_ptrv(pyl_str_new(vm, ks[i].s.data(), (uint32_t)ks[i].s.size(), true));
    else p->k[i] = VAL_NONE;
  }
  for (uint32_t i = 0; i < nprotos; i++) p->protos[i] = children[i];
  for (uint32_t i = 0; i < nup; i++) {
    p->upvals[i].name = us[i].name;
    p->upvals[i].instack = us[i].instack;
    p->upvals[i].idx = us[i].idx;
  }
  for (uint32_t i = 0; i < npn; i++) p->param_names[i] = pns[i];
  for (uint32_t i = 0; i < ntry; i++) p->tryb[i] = tbs[i];
  p->numparams = numparams;
  p->is_vararg = is_vararg;
  p->has_kwargs = has_kwargs;
  p->maxstack = maxstack;
  p->flags = flags;
  return p;
}

Proto* pyl_deserialize(VM& vm, const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz < 16 || sz > 64 * 1024 * 1024) { fclose(f); return nullptr; }
  uint8_t* buf = (uint8_t*)malloc((size_t)sz);
  if (!buf) { fclose(f); return nullptr; }
  size_t rd = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  if (rd != (size_t)sz) { free(buf); return nullptr; }
  if (memcmp(buf, "PyL\0", 4) != 0) { free(buf); return nullptr; }
  uint32_t crc_stored = 0;
  memcpy(&crc_stored, buf + sz - 4, 4);
  if (crc_stored != crc32_buf(buf, (size_t)sz - 4)) {
    free(buf);
    fprintf(stderr, "pylua: %s: bytecode CRC mismatch (corrupted or tampered)\n", path);
    return nullptr;
  }
  Reader r{buf + 4, (size_t)sz - 8, 0, false};  // 偏移 4：version(u32)，其后 proto 流；尾 4 字节 CRC 不入流
  uint32_t ver = r.r32();
  if (r.bad || ver != 1) { free(buf); return nullptr; }
  Proto* p = deser_proto(vm, r);
  free(buf);
  return p;
}

}  // namespace pyl
