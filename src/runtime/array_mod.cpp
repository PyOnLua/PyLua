// array_mod.cpp — array 类型化数组模块（2026-11-28 批次3b）。
// CPython array 对齐（3.15.2 语义；'u' 型码已弃用不实现——弃用功能裁定）：typecode
// 'bBhHiIlLqQfd' 十二型连续原生存储（int8..uint64/float32/float64——非 Value 装箱，
// 数值密集负载免逐元素 GC 压力）。结构同 ByteArray（指针+size/cap 元素计+导出计数门禁）；
// data 无脚本引用（trav no-op，free 钩子放数据面）。
// 语义要点（CPython 3.12.8 实测锚定）：
//   - == 按元素值跨型码比较（array('i',[1]) == array('q',[1]) 为 True——非 memcmp）；
//   - 'l'/'L' itemsize = sizeof(long)（Windows=4，CPython 同）；'q'/'Q'=8；
//   - 整型写溢出文案 "signed char is greater than maximum" 族 / 负数入无符号
//     "can't convert negative int to unsigned"；浮点入整型 TypeError
//     "'float' object cannot be interpreted as an integer"；
//   - + 仅同型码（异码 TypeError: bad argument type for built-in operation）；
//   - 报 IndexError "array index out of range" / ValueError "array.remove(x): x not in array"
//     / "bytes length not a multiple of item size" / "bad typecode (must be b, B, ...)"；
//   - 不可哈希（unhashable type: 'array'）；
//   - 'Q' 域超 i64（如 2**63）装箱 bigint（bi_from_u64 通道）。
// 模块构成：`import array` → array（类型对象，isinstance/构造经 prim_type_call PK_ARRAY
// 分支）+ typecodes 串。方法表经 reg_method 挂本文件（csv_mod 同型）。

#include "../pyl.h"
#include "../nat_args.h"

#include <cstdint>
#include <cstring>
#include <string>

namespace pyl {

namespace {

// ---- 型码表 -------------------------------------------------------------
// cname 用于溢出报错文案（CPython _array_deserialize 域名同源）
struct ArrTcDef { char code; uint8_t isz; uint8_t is_float; uint8_t is_signed; const char* cname; };
static const ArrTcDef k_tcs[] = {
    {'b', 1, 0, 1, "signed char"},   {'B', 1, 0, 0, "unsigned byte integer"},
    {'h', 2, 0, 1, "short"},         {'H', 2, 0, 0, "unsigned short integer"},
    {'i', 4, 0, 1, "int"},           {'I', 4, 0, 0, "unsigned int integer"},
    {'l', (uint8_t)sizeof(long), 0, 1, "long"},
    {'L', (uint8_t)sizeof(long), 0, 0, "unsigned long integer"},
    {'q', 8, 0, 1, "long long"},     {'Q', 8, 0, 0, "unsigned long long integer"},
    {'f', 4, 1, 0, "float"},         {'d', 8, 1, 0, "double"},
};
static constexpr uint32_t k_ntc = (uint32_t)(sizeof(k_tcs) / sizeof(k_tcs[0]));

int8_t arr_tc_index(Str* s) {
  if (s->len != 1) return -1;
  for (uint32_t i = 0; i < k_ntc; i++)
    if (k_tcs[i].code == s->data[0]) return (int8_t)i;
  return -1;
}

}  // namespace

uint8_t arr_itemsize(const Array* a) { return k_tcs[a->tc].isz; }
char arr_typecode_char(const Array* a) { return k_tcs[a->tc].code; }

Array* pyl_new_array(VM& vm, char tc) {
  int8_t ix = -1;
  for (uint32_t i = 0; i < k_ntc; i++)
    if (k_tcs[i].code == tc) { ix = (int8_t)i; break; }
  if (ix < 0)
    pyl_error(vm, EXC_VALUE, "bad typecode (must be b, B, h, H, i, I, l, L, q, Q, f or d)");
  Array* a = (Array*)gc_alloc(vm, T_ARRAY, sizeof(Array));
  a->data = nullptr;  // 先清（gc_alloc 不清零——半建对象被回收扫到不读垃圾字段）
  a->size = 0;
  a->cap = 0;
  a->exports = 0;
  a->tc = (uint8_t)ix;
  return a;
}

void arr_reserve(VM& vm, Array* a, uint32_t need_elems) {
  if (need_elems <= a->cap) return;
  if (a->exports)
    pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
  if (need_elems > 0x7FFFFFFFu)
    pyl_error(vm, EXC_OVERFLOW, "array size overflow");
  uint32_t nc = a->cap ? a->cap : 8;
  while (nc < need_elems) nc *= 2;
  size_t isz = k_tcs[a->tc].isz;
  a->data = (uint8_t*)pyl_realloc_checked(vm, a->data, (size_t)a->cap * isz, (size_t)nc * isz);
  a->cap = nc;
}

static inline int64_t arr_load_i64(const Array* a, uint32_t i) {
  int64_t v = 0;
  memcpy(&v, a->data + (size_t)i * k_tcs[a->tc].isz, k_tcs[a->tc].isz);  // 小端主机原生
  return v;
}

// ---- 元素读写（object.cpp getitem/setitem/迭代共用） ----------------------

Value arr_get_elem(VM& vm, Array* a, uint32_t i) {
  const ArrTcDef& d = k_tcs[a->tc];
  if (d.is_float) {
    double x;
    if (d.isz == 4) {
      float f;
      memcpy(&f, a->data + (size_t)i * 4, 4);
      x = f;
    } else {
      memcpy(&x, a->data + (size_t)i * 8, 8);
    }
    return v_dblv(x);
  }
  int64_t v = arr_load_i64(a, i);
  if (!d.is_signed && v < 0) {
    // 无符号域按 64 位读回（'B' 等窄型零扩展入 v 恒非负；仅 'Q' 高位可达此路）
    uint64_t u;
    memcpy(&u, a->data + (size_t)i * d.isz, d.isz);
    if (u > (uint64_t)INT64_MAX) return v_ptrv(bi_from_u64(vm, u));
    return pyl_int(vm, (int64_t)u);
  }
  return pyl_int(vm, v);
}

void arr_set_elem(VM& vm, Array* a, uint32_t i, Value v) {
  const ArrTcDef& d = k_tcs[a->tc];
  uint8_t* p = a->data + (size_t)i * d.isz;
  if (d.is_float) {
    double x = v_as_double(vm, v);  // int/double 全收（CPython：float 型码收数值）
    if (d.isz == 4) {
      float f = (float)x;
      memcpy(p, &f, 4);
    } else {
      memcpy(p, &x, 8);
    }
    return;
  }
  int64_t x;
  if (!v_as_int64(vm, v, &x)) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_BIGINT) {
      // 无符号域收 bigint（'Q' 到 2^64-1；有符号超 i64 恒溢出）
      uint64_t u;
      if (d.is_signed || !bi_as_u64((BigInt*)v_ptr(v), &u))
        pyl_error(vm, EXC_OVERFLOW, "int too large to convert");
      uint64_t umax0 = (d.isz >= 8) ? UINT64_MAX : ((uint64_t)1 << (d.isz * 8)) - 1;
      if (u > umax0)
        pyl_error(vm, EXC_OVERFLOW, "%s is greater than maximum", d.cname);
      memcpy(p, &u, d.isz);
      return;
    }
    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, v));
  }
  if (!d.is_signed) {
    if (x < 0) pyl_error(vm, EXC_OVERFLOW, "can't convert negative int to unsigned");
    uint64_t umax = (d.isz >= 8) ? UINT64_MAX : ((uint64_t)1 << (d.isz * 8)) - 1;
    if ((uint64_t)x > umax)
      pyl_error(vm, EXC_OVERFLOW, "%s is greater than maximum", d.cname);
    uint64_t u = (uint64_t)x;
    memcpy(p, &u, d.isz);
    return;
  }
  int64_t smin = -(d.isz >= 8 ? ((int64_t)1 << 62) * 2 : ((int64_t)1 << (d.isz * 8 - 1)));
  int64_t smax = (d.isz >= 8) ? INT64_MAX : ((int64_t)1 << (d.isz * 8 - 1)) - 1;
  if (x > smax) pyl_error(vm, EXC_OVERFLOW, "%s is greater than maximum", d.cname);
  if (x < smin) pyl_error(vm, EXC_OVERFLOW, "%s is less than minimum", d.cname);
  memcpy(p, &x, d.isz);
}

bool arr_elem_eq(VM& vm, Array* a, uint32_t i, Value v) {
  // == 按元素值（跨型码等值语义的底座：元素装箱后 pyl_eq——int/double 数值等值）
  return pyl_eq(vm, arr_get_elem(vm, a, i), v);
}

bool arr_eq(VM& vm, Array* a, Array* b) {
  if (a == b) return true;
  if (a->size != b->size) return false;
  for (uint32_t i = 0; i < a->size; i++) {
    KeepRelease kr(vm);  // R19：元素装箱/pyl_eq __eq__ 可重入分配（水位在本轮取值之前）
    if (!pyl_eq(vm, arr_get_elem(vm, a, i), arr_get_elem(vm, b, i))) return false;
  }
  return true;
}

namespace {

// ---- 方法（MSELF=Array*） -----------------------------------------------

static Value m_arr_append(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "append");
  Array* a = (Array*)v_ptr(MSELF);
  arr_reserve(vm, a, a->size + 1);
  arr_set_elem(vm, a, a->size, MARG(1));
  a->size += 1;
  return VAL_NONE;
}

static Value m_arr_extend(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "extend");
  Array* a = (Array*)v_ptr(MSELF);
  Value src = MARG(1);
  if (v_is_ptr(src) && v_ptr(src)->tt == T_ARRAY) {
    Array* o = (Array*)v_ptr(src);
    if (o->tc != a->tc)
      pyl_error(vm, EXC_TYPE, "can only extend with array of same kind");
    arr_reserve(vm, a, a->size + o->size);
    memcpy(a->data + (size_t)a->size * arr_itemsize(a), o->data, (size_t)o->size * arr_itemsize(o));
    a->size += o->size;
    return VAL_NONE;
  }
  IterGuard ig(vm, src);  // 任意可迭代：逐元素 append（__iter__ 可重入——守卫化）
  Value out;
  while (true) {
    KeepRelease kr(vm);
    if (!ig.next(&out)) break;
    arr_reserve(vm, a, a->size + 1);
    arr_set_elem(vm, a, a->size, out);
    a->size += 1;
  }
  return VAL_NONE;
}

static Value m_arr_tobytes(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  return v_ptrv(pyl_new_bytes(vm, a->data, (uint32_t)((size_t)a->size * arr_itemsize(a))));
}

static Value m_arr_frombytes(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "frombytes");
  Array* a = (Array*)v_ptr(MSELF);
  const uint8_t* d = nullptr;  // R12：创建即 nullptr（pyl_buffer_view 出参填充）
  uint32_t n = 0;
  pyl_buffer_view(vm, MARG(1), &d, &n);  // bytes/bytearray/memoryview 同收
  uint8_t isz = arr_itemsize(a);
  if (n % isz != 0)
    pyl_error(vm, EXC_VALUE, "bytes length not a multiple of item size");
  arr_reserve(vm, a, a->size + n / isz);
  memcpy(a->data + (size_t)a->size * isz, d, n);
  a->size += n / isz;
  return VAL_NONE;
}

static Value m_arr_fromlist(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "fromlist");
  Array* a = (Array*)v_ptr(MSELF);
  IterGuard ig(vm, MARG(1));
  Value out;
  while (true) {
    KeepRelease kr(vm);
    if (!ig.next(&out)) break;
    arr_reserve(vm, a, a->size + 1);
    arr_set_elem(vm, a, a->size, out);
    a->size += 1;
  }
  return VAL_NONE;
}

static Value m_arr_tolist(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  List* l = pyl_new_list(vm);  // gc_alloc 即入保活表（R14：Rooted 冗余）
  for (uint32_t i = 0; i < a->size; i++) {
    KeepRelease kr(vm);  // R19：arr_get_elem 装箱可分配（水位在本轮取值之前）
    list_push(vm, l, arr_get_elem(vm, a, i));
  }
  return v_ptrv(l);
}

static Value m_arr_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "count");
  Array* a = (Array*)v_ptr(MSELF);
  uint32_t c = 0;
  for (uint32_t i = 0; i < a->size; i++) {
    KeepRelease kr(vm);  // R19：元素装箱/pyl_eq 可重入分配
    if (arr_elem_eq(vm, a, i, MARG(1))) c++;
  }
  return pyl_int(vm, (int64_t)c);
}

static Value m_arr_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "index");
  Array* a = (Array*)v_ptr(MSELF);
  int64_t st = 0, en = (int64_t)a->size;
  if (MNARG(2)) {
    v_as_int64(vm, MARG(2), &st);
    if (st < 0) st += a->size;
    if (st < 0) st = 0;
  }
  if (MNARG(3)) {
    v_as_int64(vm, MARG(3), &en);
    if (en < 0) en += a->size;
    if (en > (int64_t)a->size) en = a->size;
  }
  for (int64_t i = st; i < en; i++) {
    KeepRelease kr(vm);  // R19：元素装箱/pyl_eq 可重入分配
    if (arr_elem_eq(vm, a, (uint32_t)i, MARG(1))) return pyl_int(vm, i);
  }
  pyl_error(vm, EXC_VALUE, "array.index(x): x not in array");
  return VAL_NONE;
}

static Value m_arr_insert(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "insert");
  Array* a = (Array*)v_ptr(MSELF);
  int64_t i;
  if (!v_as_int64(vm, MARG(1), &i))
    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
  if (i < 0) i += a->size;
  if (i < 0) i = 0;
  if (i > (int64_t)a->size) i = a->size;
  uint8_t isz = arr_itemsize(a);
  arr_reserve(vm, a, a->size + 1);
  memmove(a->data + (size_t)(i + 1) * isz, a->data + (size_t)i * isz, (size_t)(a->size - (uint32_t)i) * isz);
  a->size += 1;
  arr_set_elem(vm, a, (uint32_t)i, MARG(2));
  return VAL_NONE;
}

static Value m_arr_pop(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  if (a->size == 0) pyl_error(vm, EXC_INDEX, "pop from empty array");
  int64_t i = (int64_t)a->size - 1;
  if (MNARG(1)) {
    if (!v_as_int64(vm, MARG(1), &i))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
    if (i < 0) i += a->size;
    if (i < 0 || i >= (int64_t)a->size)
      pyl_error(vm, EXC_INDEX, "pop index out of range");
  }
  uint8_t isz = arr_itemsize(a);
  Value out = arr_get_elem(vm, a, (uint32_t)i);
  memmove(a->data + (size_t)i * isz, a->data + (size_t)(i + 1) * isz,
          (size_t)(a->size - (uint32_t)i - 1) * isz);
  a->size -= 1;
  return out;
}

static Value m_arr_remove(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "remove");
  Array* a = (Array*)v_ptr(MSELF);
  for (uint32_t i = 0; i < a->size; i++) {
    KeepRelease kr(vm);  // R19：元素装箱/pyl_eq 可重入分配
    if (arr_elem_eq(vm, a, i, MARG(1))) {
      uint8_t isz = arr_itemsize(a);
      memmove(a->data + (size_t)i * isz, a->data + (size_t)(i + 1) * isz,
              (size_t)(a->size - i - 1) * isz);
      a->size -= 1;
      return VAL_NONE;
    }
  }
  pyl_error(vm, EXC_VALUE, "array.remove(x): x not in array");
  return VAL_NONE;
}

static Value m_arr_reverse(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  uint8_t isz = arr_itemsize(a);
  uint8_t tmp[8];
  for (uint32_t i = 0, j = a->size - 1; i < j; i++, j--) {
    memcpy(tmp, a->data + (size_t)i * isz, isz);
    memcpy(a->data + (size_t)i * isz, a->data + (size_t)j * isz, isz);
    memcpy(a->data + (size_t)j * isz, tmp, isz);
  }
  return VAL_NONE;
}

static Value m_arr_buffer_info(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  // CPython 3.12 实测：(address, length) 二元组（3.15 同型——非 dict）
  Value kv[2] = {pyl_len_val(vm, (uint64_t)(uintptr_t)a->data), pyl_int(vm, (int64_t)a->size)};
  return v_ptrv(pyl_new_tuple(vm, kv, 2));
}

// typecode / itemsize 只读属性：经方法表登记为无参方法返回值（CPython 是数据属性，
// 本引擎 prim 类型属性面走方法表先例——range.start 同思路走 getattr 拦截，此处取方法形态）
static Value m_arr_typecode(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  return v_ptrv(pyl_str_new(vm, &k_tcs[a->tc].code, 1, true));
}
static Value m_arr_itemsize(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Array* a = (Array*)v_ptr(MSELF);
  return pyl_int(vm, arr_itemsize(a));
}

}  // namespace

// repr / 拼接 / 重复（object.cpp pyl_repr/pyl_arith 调用）
Str* arr_repr(VM& vm, Array* a) {
  std::string s = "array('";
  s.push_back(k_tcs[a->tc].code);
  if (a->size == 0) {
    s += "')";  // 空数组无列表部（CPython：repr(array('d')) == "array('d')"）
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
  }
  s += "', [";
  for (uint32_t i = 0; i < a->size; i++) {
    KeepRelease kr(vm);  // R19：装箱/pyl_repr 可重入分配（水位在本轮取值之前）
    if (i) s += ", ";
    Str* r = pyl_repr(vm, arr_get_elem(vm, a, i));
    s.append(r->data, r->len);
  }
  s += "])";
  return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

Array* arr_concat(VM& vm, Array* a, Array* b) {
  if (a->tc != b->tc)
    pyl_error(vm, EXC_TYPE, "bad argument type for built-in operation");
  Array* r = pyl_new_array(vm, k_tcs[a->tc].code);
  arr_reserve(vm, r, a->size + b->size);
  uint8_t isz = arr_itemsize(a);
  memcpy(r->data, a->data, (size_t)a->size * isz);
  memcpy(r->data + (size_t)a->size * isz, b->data, (size_t)b->size * isz);
  r->size = a->size + b->size;
  return r;
}

Array* arr_repeat(VM& vm, Array* a, int64_t n) {
  if (n < 0) n = 0;
  Array* r = pyl_new_array(vm, k_tcs[a->tc].code);
  uint64_t total = (uint64_t)a->size * (uint64_t)n;
  if (total > 0x7FFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "array size overflow");
  arr_reserve(vm, r, (uint32_t)total);
  uint8_t isz = arr_itemsize(a);
  for (int64_t i = 0; i < n; i++)
    memcpy(r->data + (size_t)((uint64_t)a->size * (uint64_t)i) * isz, a->data, (size_t)a->size * isz);
  r->size = (uint32_t)total;
  return r;
}

// 切片读：array[a:b:c] → 同型码新数组（object.cpp slice_bounds 供界算）
Array* arr_slice(VM& vm, Array* a, int64_t lo, int64_t hi, int64_t st) {
  int64_t n = 0;
  for (int64_t i = lo; st > 0 ? i < hi : i > hi; i += st) n++;
  if (n < 0) n = 0;
  Array* r = pyl_new_array(vm, k_tcs[a->tc].code);
  arr_reserve(vm, r, (uint32_t)n);
  int64_t out = 0;
  for (int64_t i = lo; st > 0 ? i < hi : i > hi; i += st) {
    memcpy(r->data + (size_t)out * arr_itemsize(r), a->data + (size_t)i * arr_itemsize(a), arr_itemsize(a));
    out++;
  }
  r->size = (uint32_t)n;
  return r;
}

namespace {

// 构造：array(typecode[, initializer])——prim_type_call PK_ARRAY 分支转发
Value array_ctor(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "array() takes at least 1 argument (0 given)");
  Value tcv = ARG(0);
  if (!(v_is_ptr(tcv) && v_ptr(tcv)->tt == T_STR && ((Str*)v_ptr(tcv))->len == 1))
    pyl_error(vm, EXC_TYPE, "array() argument 1 must be a unicode character, not %s",
              pyl_type_name(vm, tcv));
  Rooted<Array*> a(vm, pyl_new_array(vm, ((Str*)v_ptr(tcv))->data[0]));
  if (nargs >= 2) {
    Value init = ARG(1);
    if (v_is_ptr(init) && v_ptr(init)->tt == T_BYTES && a->size == 0) {
      // bytes 初始化走 frombytes 语义（CPython：array('h', b'\x01\x00') 直接装载）
      const ArrTcDef& d = k_tcs[a->tc];
      const uint8_t* bd = nullptr;  // R12：创建即 nullptr（pyl_buffer_view 出参填充）
      uint32_t bn = 0;
      pyl_buffer_view(vm, init, &bd, &bn);
      if (bn % d.isz != 0)
        pyl_error(vm, EXC_VALUE, "bytes length not a multiple of item size");
      arr_reserve(vm, a, bn / d.isz);
      memcpy(a->data, bd, bn);
      a->size = bn / d.isz;
    } else if (!v_is_none(init)) {
      IterGuard ig(vm, init);  // 任意可迭代（list/generator/range 等：逐元素）
      Value out;
      while (true) {
        KeepRelease kr(vm);
        if (!ig.next(&out)) break;
        arr_reserve(vm, a, a->size + 1);
        arr_set_elem(vm, a, a->size, out);
        a->size += 1;
      }
    }
  }
  return v_ptrv((Array*)a);
}

}  // namespace

void rt_register_array_core(VM& vm) {
  // 类型对象 + 方法表（csv_mod 同型：方法表挂模块文件内）
  reg_method(vm, PK_ARRAY, "append", m_arr_append);
  reg_method(vm, PK_ARRAY, "extend", m_arr_extend);
  reg_method(vm, PK_ARRAY, "tobytes", m_arr_tobytes);
  reg_method(vm, PK_ARRAY, "frombytes", m_arr_frombytes);
  reg_method(vm, PK_ARRAY, "fromlist", m_arr_fromlist);
  reg_method(vm, PK_ARRAY, "tolist", m_arr_tolist);
  reg_method(vm, PK_ARRAY, "count", m_arr_count);
  reg_method(vm, PK_ARRAY, "index", m_arr_index);
  reg_method(vm, PK_ARRAY, "insert", m_arr_insert);
  reg_method(vm, PK_ARRAY, "pop", m_arr_pop);
  reg_method(vm, PK_ARRAY, "remove", m_arr_remove);
  reg_method(vm, PK_ARRAY, "reverse", m_arr_reverse);
  reg_method(vm, PK_ARRAY, "buffer_info", m_arr_buffer_info);
  // typecode/itemsize 是数据属性（object.cpp lookup/getattr 双路拦截），不作方法登记

  Module* m = (Module*)v_ptr(native_register_module(vm, "array"));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "array"), v_ptrv(vm.prim_types[PK_ARRAY]));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "typecodes"),
               v_ptrv(pyl_str_new(vm, "bBhHiIlLqQfd", 12, true)));
}

// prim_type_call PK_ARRAY 分支转发（vm.cpp）
Value arr_type_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (kw && kw->elive)
    pyl_error(vm, EXC_TYPE, "array() takes no keyword arguments");
  return array_ctor(vm, args_base, nargs, nullptr);
}

}  // namespace pyl
