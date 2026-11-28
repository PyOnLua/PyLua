// string.cpp — 字符串驻留池（技术方案 §4.3.3）与 StrBuf。
// ≤40 字节与标识符/属性名强制驻留：比较退化为指针比较；hash 创建时预算。
// 驻留但可回收（2026-11-22 批2，Lua string table 同型）：strtab 非 GC 根——未引用
// 驻留串随 sweep 回收（sweep_release→strtab_remove）；表内活串恒为唯一实例。

#include "../pyl.h"

namespace pyl {

// 开放寻址，key = (hash, len, memcmp)；槽空 = nullptr
static uint32_t strtab_probe(VM& vm, uint32_t hash) { return hash & (vm.strtab_cap - 1); }

static void strtab_grow(VM& vm) {
  uint32_t ncap = vm.strtab_cap ? vm.strtab_cap * 2 : 1024;
  // 2026-11-25：改走 pyl_realloc_checked（同走 alloc_fn，失败抛预置 MemoryError 单例——
  // 此前 gc_realloc_fatal 打印+abort）。新表先建后换，失败时旧表完好；单例未建的启动
  // 窗口由 pyl_throw_oom 回退。realloc 不清零，"槽空 = nullptr" 语义需显式 memset 补齐。
  // gc.freeze 窗内（终结/弱回调 drain）不再有 intern 点：drain 用预解析 del_str，用户
  // 回调跑在 pyl_pcall 内——抛错不会越过 freeze--
  Str** nt = (Str**)pyl_realloc_checked(vm, nullptr, 0, (size_t)ncap * sizeof(Str*));
  memset(nt, 0, (size_t)ncap * sizeof(Str*));
  uint32_t nused = 0;
  for (uint32_t i = 0; i < vm.strtab_cap; i++) {
    Str* s = vm.strtab[i];
    if (!s) continue;
    // home 槽按【新】cap 掩码计算（修复：旧掩码会让约半数条目迁入错误位置——
    // 扩容后 strtab_find 按新掩码探测永远走不到 → 同名重复驻留 → 指针身份
    // 失效 → 编译器局部绑定错乱（参数被编译成 GETGLOBAL；v0.10 datetime 轮定位）
    uint32_t j = s->hash & (ncap - 1);
    while (nt[j]) j = (j + 1) & (ncap - 1);
    nt[j] = s;
    nused++;
  }
  vm.alloc_fn(vm.alloc_ud, vm.strtab, 0, 0);
  vm.strtab = nt;
  vm.strtab_cap = ncap;
  vm.strtab_used = nused;
}

static Str* strtab_find(VM& vm, uint32_t hash, const char* p, uint32_t n) {
  if (!vm.strtab_cap) return nullptr;
  uint32_t j = strtab_probe(vm, hash);
  while (vm.strtab[j]) {
    Str* s = vm.strtab[j];
    if (s->hash == hash && s->len == n && memcmp(s->data, p, n) == 0) return s;
    j = (j + 1) & (vm.strtab_cap - 1);
  }
  return nullptr;
}

void strtab_remove(VM& vm, Str* s) {
  if (!vm.strtab_cap) return;
  uint32_t mask = vm.strtab_cap - 1;
  uint32_t j = strtab_probe(vm, s->hash);
  while (vm.strtab[j]) {
    if (vm.strtab[j] == s) {
      vm.strtab[j] = nullptr;
      vm.strtab_used--;
      // 反向迁移（Knuth Alg R）：把探测路径穿过空洞的后续项前移，
      // 否则清洞会截断探测链 → 同名串重复驻留 → 指针比较优化全部失效
      uint32_t k = (j + 1) & mask;
      while (vm.strtab[k]) {
        Str* m = vm.strtab[k];
        uint32_t home = strtab_probe(vm, m->hash);
        if (((j - home) & mask) < ((k - home) & mask)) {  // j 在 home→k 的探测路径上
          vm.strtab[j] = m;
          j = k;
          vm.strtab[k] = nullptr;
        }
        k = (k + 1) & mask;
      }
      return;
    }
    j = (j + 1) & mask;
  }
}

// Rid 名表（批次5B-B1 驻留缓存；与 pyl.h enum Rid 逐一对应——尾加同步）
const char* pyl_rid_name(Rid rid) {
  static const char* const N[RID_COUNT] = {
    "__eq__", "__ne__", "__lt__", "__le__", "__gt__", "__ge__",
    "__hash__", "__str__", "__repr__", "__iter__", "__next__", "__len__", "__bool__", "__call__",
    "__getitem__", "__setitem__", "__delitem__", "__contains__",
    "__init__", "__new__", "__getattr__", "__class__", "__dict__",
    "__add__", "__sub__", "__mul__", "__truediv__", "__floordiv__", "__mod__", "__pow__",
    "__and__", "__or__", "__xor__", "__lshift__", "__rshift__",
    "__radd__", "__rsub__", "__rmul__", "__rtruediv__", "__rfloordiv__", "__rmod__", "__rpow__",
    "__rand__", "__ror__", "__rxor__", "__rlshift__", "__rrshift__",
    "__iadd__", "__isub__", "__imul__", "__itruediv__", "__ifloordiv__", "__imod__", "__ipow__",
    "__iand__", "__ior__", "__ixor__", "__ilshift__", "__irshift__",
  };
  return N[rid];
}

Str* pyl_str_new(VM& vm, const char* p, uint32_t n, bool intern) {
  uint32_t hash = str_hash(p, n);
  if (intern || n <= 40) {
    if (Str* s = strtab_find(vm, hash, p, n)) return s;
    if (vm.strtab_cap == 0 || vm.strtab_used * 4 >= vm.strtab_cap * 3) strtab_grow(vm);
    Str* s = (Str*)gc_alloc(vm, T_STR, sizeof(Str) + n + 1);
    s->hash = hash;
    s->len = n;
    memcpy(s->data, p, n);
    s->data[n] = 0;
    s->h.marked |= GC_INTERNED;
    uint32_t j = strtab_probe(vm, hash);
    while (vm.strtab[j]) j = (j + 1) & (vm.strtab_cap - 1);
    vm.strtab[j] = s;
    vm.strtab_used++;
    return s;
  }
  Str* s = (Str*)gc_alloc(vm, T_STR, sizeof(Str) + n + 1);
  s->hash = hash;
  s->len = n;
  memcpy(s->data, p, n);
  s->data[n] = 0;
  return s;
}

// ---------------- 码点计数 / 定位（2026-11-24 u32str 轮 Part A）----------------
// str 填充（zfill/ljust/rjust/center）、strip(chars)、format 宽度/精度、%s/%r 宽度精度
// 的单位底座——此前这些路径直接拿 s->len（字节数）当字符数，多字节文本下算错
//（"中".zfill(3) 不补零、"%5s" % "中文" 不补位）。
// 解码走 pyl_utf8_get（容错：截断/非法→adv=1+U+FFFD，恒前进不挂死——与 len(s)/s[i]
// 的码点口径同源：str 不变量破口下三处计数仍自洽）
uint32_t pyl_str_cplen(Str* s) {
  uint32_t n = s->len;
  const uint8_t* p = (const uint8_t*)s->data;
  uint32_t i = 0;
  // ASCII 快路径：无高位字节时字节数即码点数（常见热点）
  while (i < n && p[i] < 0x80) i++;
  if (i == n) return n;
  uint32_t cnt = i;
  while (i < n) {
    uint32_t adv;
    pyl_utf8_get(p + i, n - i, &adv);
    i += adv;
    cnt++;
  }
  return cnt;
}

uint32_t pyl_str_cp_to_byte(Str* s, uint32_t cps) {
  uint32_t n = s->len;
  const uint8_t* p = (const uint8_t*)s->data;
  uint32_t bo = 0;
  while (cps > 0 && bo < n) {
    if (p[bo] < 0x80) bo += 1;  // ASCII 快路径
    else {
      uint32_t adv;
      pyl_utf8_get(p + bo, n - bo, &adv);
      bo += adv;
    }
    cps--;
  }
  return bo;
}

// 运行期临时串（拼接/format 产物）：不驻留、不查池——直建（≤40B 强制驻留会撑爆驻留池）
Str* pyl_str_raw(VM& vm, const char* p, uint32_t n) {
  Str* s = (Str*)gc_alloc(vm, T_STR, sizeof(Str) + n + 1);
  s->hash = 0;  // 惰性（批次5B-B3）：hash 就绪由 GC_HASH_OK 标记，首触经 str_hash_lazy
  s->len = n;
  memcpy(s->data, p, n);
  s->data[n] = 0;
  return s;
}

Str* pyl_str_fmt(VM& vm, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char buf[1024];
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n < 0) n = 0;
  if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
  return pyl_str_new(vm, buf, (uint32_t)n, false);
}

// ---------------- StrBuf ----------------
// 扩容冷路径（noinline）：🔴 2026-11-24 A/B 实测教训——把本块并进 need 后 GCC 不再内联
// need，put/putc1 每次写入多一次真实调用（拼字符串负载回退）；拆出后 need 恢复为
// 可内联的小函数。不抛错扩容（预置 OOM 单例轮）：nofail=1（仅 vm.tb）时直接走
// alloc_fn——不走 pyl_realloc_checked（其失败会 pyl_error，异常展开期再抛=再 longjmp
// 回同一落地→同帧重来死循环）。失败只置 failed，旧块完好
__attribute__((noinline)) static void sb_grow(VM& vm, StrBuf* sb, uint32_t n) {
  // 需求量按 64 位算并设上限（2026-11-25，审核报告"高危 9"）：len + n 是 uint32 相加，回绕后
  // (a) 这里的倍增循环翻到 2^31 再乘 2 回绕成 0 永不退出；(b) need() 里回绕成小值则不扩容，
  // put 直接 memcpy 越界。上限 2^31——与 StrBuf 各调用方的 uint32 长度域一致
  uint64_t want = (uint64_t)sb->len + n;
  if (want > 0x7FFFFFFFull) {
    if (sb->nofail) { sb->failed = 1; return; }  // 不抛错扩容（vm.tb）：置失败位，旧块完好
    pyl_error(vm, EXC_OVERFLOW, "string too large");
  }
  uint32_t nc = sb->cap ? sb->cap : 64;
  while (nc < want) nc *= 2;
  if (sb->nofail) {
    char* q = (char*)vm.alloc_fn(vm.alloc_ud, sb->p, sb->cap, nc);
    if (!q) { sb->failed = 1; return; }
    sb->p = q;
  } else {
    sb->p = (char*)pyl_realloc_checked(vm, sb->p, sb->cap, nc);  // 失败旧块完好（realloc 语义）——此前覆写指针即丢缓冲
  }
  sb->cap = nc;
}
// 截断标记按"段"复位：failed 且缓冲非空=本段已截断，后续写入丢弃；缓冲为空（len==0，
// 调用方开启新一段输出）即复位重试——硬 OOM 过后不得永久截断后续 Traceback
void StrBuf::need(VM& vm, uint32_t n) {
  if (failed) {
    if (len) return;
    failed = 0;
  }
  if ((uint64_t)len + n <= cap) return;  // 64 位比较：len + n 回绕成小值会误判为无需扩容
  sb_grow(vm, this, n);
}
void StrBuf::put(VM& vm, const char* s, uint32_t n) {
  need(vm, n);
  if (failed) return;
  memcpy(p + len, s, n);
  len += n;
}
void StrBuf::putc1(VM& vm, char c) {
  need(vm, 1);
  if (failed) return;
  p[len++] = c;
}
void StrBuf::printfmt(VM& vm, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char buf[1024];
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n > 0) put(vm, buf, (uint32_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}
Str* StrBuf::finish(VM& vm, bool intern) {
  Str* s = intern ? pyl_str_new(vm, p ? p : "", len, true)
                  : pyl_str_raw(vm, p ? p : "", len);
  free_buf(vm);
  return s;
}
void StrBuf::free_buf(VM& vm) {
  if (p) vm.alloc_fn(vm.alloc_ud, p, cap, 0);
  p = nullptr; len = cap = 0;
}

}  // namespace pyl
