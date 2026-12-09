// handles.cpp — ABI v8 句柄表。
//
// ABI 对插件/宿主暴露的 pyl_value 有两种形态：
//   · 立即数：None/True/False/int48/double —— 直接按值传，不受搬迁影响；
//   · 句柄：0x7FF9 标签 + [持久位 | 代际 | 槽号]，指向本表的一项。
// 表项是 GC 根，搬迁时就地更新 AbiHandle::v；因此插件 C 局部/结构体里保存的句柄
// 在整个 native/插件调用帧内（临时句柄）或显式持久化后（持久句柄）都保持有效。
//
// 生命周期：
//   · 每次插件函数/钩子入口记 abi_frame_mark；返回或 longjmp 落点截断到该水位。
//   · 临时句柄只属于当前帧；要跨调用保存，必须 abi_handle_retain_slot 升级为持久句柄。
//   · 持久句柄由持有者 abi_handle_release；插件对象在 free/清理钩子里释放自己的字段。
//
// 句柄表是单线程 VM 的 owner 线程数据；aio 跨线程只允许立即数。
#include "../pyl.h"

namespace pyl {

namespace {

constexpr uint64_t H_KIND = 1ull << 47;
constexpr uint32_t H_GEN_MASK = 0x7FFFu;
constexpr uint32_t H_IDX_MASK = 0xFFFFFFFFu;

inline bool is_handle(pyl_value h) { return ((uint64_t)h >> 48) == box::TAG_HANDLE; }
inline pyl_value make_handle(bool perm, uint32_t idx, uint32_t gen) {
  return (box::TAG_HANDLE << 48) | (perm ? H_KIND : 0) |
         ((uint64_t)(gen & H_GEN_MASK) << 32) | (uint64_t)idx;
}
inline bool handle_perm(pyl_value h) { return ((uint64_t)h & (H_KIND)) != 0; }
inline uint32_t handle_gen(pyl_value h) {
  return (uint32_t)(((uint64_t)h >> 32) & H_GEN_MASK);
}
inline uint32_t handle_idx(pyl_value h) { return (uint32_t)((uint64_t)h & H_IDX_MASK); }

inline uint32_t next_gen(uint32_t g) {
  g = (g + 1) & H_GEN_MASK;
  return g ? g : 1;
}

static void h_oom(VM& vm) {
  pyl_error(vm, EXC_MEMORY, "out of memory (ABI handle table)");
}

static void grow_temp(VM& vm) {
  if (vm.abi_temp_cap >= 0x40000000u) h_oom(vm);
  uint32_t ncap = vm.abi_temp_cap ? vm.abi_temp_cap * 2 : 64;
  size_t oldb = (size_t)vm.abi_temp_cap * sizeof(AbiHandle);
  size_t newb = (size_t)ncap * sizeof(AbiHandle);
  AbiHandle* p = (AbiHandle*)vm.alloc_fn(vm.alloc_ud, vm.abi_temp, oldb, newb);
  if (!p) h_oom(vm);
  vm.abi_temp = p;
  for (uint32_t i = vm.abi_temp_cap; i < ncap; i++)
    p[i] = AbiHandle{VAL_NONE, 1, 0};
  vm.abi_temp_cap = ncap;
}

static void grow_perm(VM& vm) {
  if (vm.abi_perm_cap >= 0x40000000u) h_oom(vm);
  uint32_t ncap = vm.abi_perm_cap ? vm.abi_perm_cap * 2 : 64;
  size_t oldb = (size_t)vm.abi_perm_cap * sizeof(AbiHandle);
  size_t newb = (size_t)ncap * sizeof(AbiHandle);
  AbiHandle* p = (AbiHandle*)vm.alloc_fn(vm.alloc_ud, vm.abi_perm, oldb, newb);
  if (!p) h_oom(vm);
  vm.abi_perm = p;
  for (uint32_t i = vm.abi_perm_cap; i < ncap; i++)
    p[i] = AbiHandle{VAL_NONE, 1, 0};
  vm.abi_perm_cap = ncap;
}

}  // namespace

uint32_t abi_frame_mark(VM& vm) { return vm.abi_temp_n; }

void abi_frame_release(VM& vm, uint32_t mark) {
  // 外层插件帧的临时句柄不属于当前帧：内层 release(0) 不得销毁它们。
  if (mark < vm.abi_temp_floor) mark = vm.abi_temp_floor;
  if (mark >= vm.abi_temp_n) return;
  for (uint32_t i = mark; i < vm.abi_temp_n; i++) {
    AbiHandle& e = vm.abi_temp[i];
    e.v = VAL_NONE;
    e.gen = next_gen(e.gen);
    e.next_free = 0;
  }
  vm.abi_temp_n = mark;
}

pyl_value abi_handle_temp(VM& vm, Value v) {
  if (!v_is_ptr(v)) return (pyl_value)v;
  if (vm.abi_temp_n == vm.abi_temp_cap) grow_temp(vm);
  uint32_t idx = vm.abi_temp_n++;
  AbiHandle& e = vm.abi_temp[idx];
  e.v = v;
  e.next_free = 0;
  return make_handle(false, idx, e.gen);
}

pyl_value abi_handle_perm(VM& vm, Value v) {
  if (!v_is_ptr(v)) return (pyl_value)v;
  uint32_t idx;
  if (vm.abi_perm_free) {
    idx = vm.abi_perm_free - 1;
    vm.abi_perm_free = vm.abi_perm[idx].next_free;
    vm.abi_perm[idx].next_free = 0;
  } else {
    if (vm.abi_perm_n == vm.abi_perm_cap) grow_perm(vm);
    idx = vm.abi_perm_n++;
  }
  AbiHandle& e = vm.abi_perm[idx];
  e.v = v;
  return make_handle(true, idx, e.gen);
}

pyl_value abi_handle_retain(VM& vm, pyl_value h) {
  if (!is_handle(h)) return h;
  Value v = abi_handle_get(vm, h);
  if (handle_perm(h)) return h;
  return abi_handle_perm(vm, v);
}

Value abi_handle_get(VM& vm, pyl_value h) {
  if (!is_handle(h)) return (Value)h;
  bool perm = handle_perm(h);
  uint32_t idx = handle_idx(h), gen = handle_gen(h);
  AbiHandle* tab = perm ? vm.abi_perm : vm.abi_temp;
  uint32_t n = perm ? vm.abi_perm_n : vm.abi_temp_n;
  if (idx >= n || tab[idx].gen != gen || tab[idx].v == VAL_NONE)
    pyl_error(vm, EXC_RUNTIME, "stale ABI handle");
  return tab[idx].v;
}

int abi_handle_retain_slot(VM& vm, pyl_value* slot) {
  if (!slot) return 0;
  pyl_value h = *slot;
  if (!is_handle(h)) return 0;
  if (handle_perm(h)) return 0;
  uint32_t idx = handle_idx(h), gen = handle_gen(h);
  if (idx >= vm.abi_temp_n || vm.abi_temp[idx].gen != gen ||
      vm.abi_temp[idx].v == VAL_NONE)
    pyl_error(vm, EXC_RUNTIME, "stale ABI handle");
  *slot = abi_handle_perm(vm, vm.abi_temp[idx].v);
  return 1;
}

void abi_handle_release(VM& vm, pyl_value h) {
  if (!is_handle(h) || !handle_perm(h)) return;
  uint32_t idx = handle_idx(h), gen = handle_gen(h);
  if (idx >= vm.abi_perm_n || vm.abi_perm[idx].gen != gen) return;  // 幂等
  AbiHandle& e = vm.abi_perm[idx];
  e.v = VAL_NONE;
  e.gen = next_gen(e.gen);
  e.next_free = vm.abi_perm_free;
  vm.abi_perm_free = idx + 1;
}

int abi_handle_same(VM& vm, pyl_value a, pyl_value b) {
  return abi_handle_get(vm, a) == abi_handle_get(vm, b);
}

uint64_t abi_handle_identity(VM& vm, pyl_value h) {
  Value v = abi_handle_get(vm, h);
  if (v_is_ptr(v)) return gc_obj_uid(vm, v_ptr(v));
  return (uint64_t)v;
}

void abi_handles_destroy(VM& vm) {
  if (vm.abi_temp) {
    vm.alloc_fn(vm.alloc_ud, vm.abi_temp,
                (size_t)vm.abi_temp_cap * sizeof(AbiHandle), 0);
    vm.abi_temp = nullptr;
  }
  if (vm.abi_perm) {
    vm.alloc_fn(vm.alloc_ud, vm.abi_perm,
                (size_t)vm.abi_perm_cap * sizeof(AbiHandle), 0);
    vm.abi_perm = nullptr;
  }
  vm.abi_temp_n = vm.abi_temp_cap = 0;
  vm.abi_perm_n = vm.abi_perm_cap = vm.abi_perm_free = 0;
  vm.abi_temp_floor = 0;
}

}  // namespace pyl
