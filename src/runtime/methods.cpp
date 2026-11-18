// methods.cpp — 内建类型方法表：str / list / dict / tuple / generator。
// 调用约定（precall T_BOUND 展开）：ARG(0) 恒为 self，真实参数自 ARG(1) 起。

#include "../pyl.h"
#include <string>
#include <io.h>

namespace pyl {

#define ARG(i) (vm.co->stack[args_base + (i)])
#define MSELF ARG(0)          // 绑定方法：self 占 ARG(0)
#define MARG(n) ARG(n)        // 第一实参即 ARG(1)（MARG(1)）
#define MNARG(n) ((nargs - 1) >= (n))

static Str* as_str(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s: expected str, got '%s'", who, pyl_type_name(vm, v));
  return (Str*)v_ptr(v);
}
static List* as_list(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "%s: expected list, got '%s'", who, pyl_type_name(vm, v));
  return (List*)v_ptr(v);
}
static Dict* as_dict(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "%s: expected dict, got '%s'", who, pyl_type_name(vm, v));
  return (Dict*)v_ptr(v);
}

static void reg_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set(vm, vm.method_tables[k], v_ptrv(n->name), v_ptrv(n));
}

// ---------------- str ----------------
static Value m_str_upper(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "upper");
  if (s->len == 0) return v_ptrv(pyl_str_new(vm, "", 0, false));
  char* buf = (char*)malloc(s->len);
  if (!buf) pyl_error(vm, EXC_RUNTIME, "out of memory");
  for (uint32_t i = 0; i < s->len; i++) {
    char c = s->data[i];
    buf[i] = (c >= 'a' && c <= 'z') ? c - 32 : c;
  }
  Value r = v_ptrv(pyl_str_new(vm, buf, s->len, false));
  free(buf);
  return r;
}
static Value m_str_lower(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "lower");
  if (s->len == 0) return v_ptrv(pyl_str_new(vm, "", 0, false));
  char* buf = (char*)malloc(s->len);
  if (!buf) pyl_error(vm, EXC_RUNTIME, "out of memory");
  for (uint32_t i = 0; i < s->len; i++) {
    char c = s->data[i];
    buf[i] = (c >= 'A' && c <= 'Z') ? c + 32 : c;
  }
  Value r = v_ptrv(pyl_str_new(vm, buf, s->len, false));
  free(buf);
  return r;
}
static Value m_str_strip(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "strip");
  uint32_t b = 0, e = s->len;
  while (b < e && (s->data[b] == ' ' || s->data[b] == '\t' || s->data[b] == '\n' || s->data[b] == '\r')) b++;
  while (e > b && (s->data[e - 1] == ' ' || s->data[e - 1] == '\t' || s->data[e - 1] == '\n' || s->data[e - 1] == '\r')) e--;
  return v_ptrv(pyl_str_new(vm, s->data + b, e - b, false));
}
static Value m_str_split(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Str* s = as_str(vm, MSELF, "split");
  List* out = pyl_new_list(vm);
  Str* sep = nullptr;
  if (MNARG(1) && MARG(1) != VAL_NONE) sep = as_str(vm, MARG(1), "split");
  if (!sep || sep->len == 0) {  // 按空白切分（含 \r，与 CPython 空白集一致）
    uint32_t i = 0;
    while (i < s->len) {
      while (i < s->len && (s->data[i] == ' ' || s->data[i] == '\t' || s->data[i] == '\n' || s->data[i] == '\r')) i++;
      uint32_t st = i;
      while (i < s->len && !(s->data[i] == ' ' || s->data[i] == '\t' || s->data[i] == '\n' || s->data[i] == '\r')) i++;
      if (i > st) list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + st, i - st, false)));
    }
    return v_ptrv(out);
  }
  uint32_t start = 0;
  while (start <= s->len) {
    int64_t found = -1;
    for (uint32_t i = start; i + sep->len <= s->len; i++)
      if (memcmp(s->data + i, sep->data, sep->len) == 0) { found = i; break; }
    if (found < 0) {
      list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, s->len - start, false)));
      break;
    }
    list_push(vm, out, v_ptrv(pyl_str_new(vm, s->data + start, (uint32_t)found - start, false)));
    start = (uint32_t)found + sep->len;
  }
  return v_ptrv(out);
}
static Value m_str_join(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "join");
  StrBuf sb;
  sb.init();
  Value it = pyl_getiter(vm, MARG(1)), out;
  bool first = true;
  while (pyl_iternext(vm, it, &out)) {
    if (!first) sb.put(vm, s->data, s->len);
    first = false;
    Str* piece = pyl_strvalue(vm, out);
    sb.put(vm, piece->data, piece->len);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_find(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Str* s = as_str(vm, MSELF, "find");
  Str* sub = as_str(vm, MARG(1), "find");
  if (sub->len == 0) return pyl_int(vm, 0);
  for (uint32_t i = 0; i + sub->len <= s->len; i++)
    if (memcmp(s->data + i, sub->data, sub->len) == 0) return pyl_int(vm, i);
  return pyl_int(vm, -1);
}
static Value m_str_replace(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "replace");
  Str* from = as_str(vm, MARG(1), "replace");
  Str* to = as_str(vm, MARG(2), "replace");
  if (from->len == 0) return v_ptrv(s);
  StrBuf sb;
  sb.init();
  uint32_t i = 0;
  while (i < s->len) {
    if (i + from->len <= s->len && memcmp(s->data + i, from->data, from->len) == 0) {
      sb.put(vm, to->data, to->len);
      i += from->len;
    } else {
      sb.putc1(vm, s->data[i]);
      i++;
    }
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value m_str_startswith(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "startswith");
  Str* p = as_str(vm, MARG(1), "startswith");
  if (p->len > s->len) return VAL_FALSE;
  return memcmp(s->data, p->data, p->len) == 0 ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_endswith(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "endswith");
  Str* p = as_str(vm, MARG(1), "endswith");
  if (p->len > s->len) return VAL_FALSE;
  return memcmp(s->data + s->len - p->len, p->data, p->len) == 0 ? VAL_TRUE : VAL_FALSE;
}
static Value m_str_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "count");
  Str* sub = as_str(vm, MARG(1), "count");
  int64_t cnt = 0;
  if (sub->len == 0) return pyl_int(vm, s->len + 1);
  for (uint32_t i = 0; i + sub->len <= s->len; i++)
    if (memcmp(s->data + i, sub->data, sub->len) == 0) { cnt++; i += sub->len - 1; }
  return pyl_int(vm, cnt);
}
static Value m_str_format(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Str* s = as_str(vm, MSELF, "format");
  StrBuf sb;
  sb.init();
  int auto_idx = 1;  // ARG(0)=self
  uint32_t i = 0;
  while (i < s->len) {
    if (s->data[i] == '{') {
      if (i + 1 < s->len && s->data[i + 1] == '{') { sb.putc1(vm, '{'); i += 2; continue; }
      uint32_t j = i + 1;
      std::string key, spec;
      while (j < s->len && s->data[j] != '}' && s->data[j] != ':') { key.push_back(s->data[j]); j++; }
      if (j < s->len && s->data[j] == ':') {
        j++;
        while (j < s->len && s->data[j] != '}') { spec.push_back(s->data[j]); j++; }
      }
      if (j >= s->len) pyl_error(vm, EXC_VALUE, "unmatched '{' in format");
      Value v = VAL_NONE;
      if (key.empty()) {
        if (auto_idx >= nargs) pyl_error(vm, EXC_INDEX, "Replacement index out of range");
        v = ARG(auto_idx++);
      } else {
        bool digit = !key.empty();
        for (char c : key)
          if (c < '0' || c > '9') digit = false;
        if (digit) {
          int64_t idx = strtoll(key.c_str(), nullptr, 10);  // 用户索引 0 基 → ARG(idx+1)（ARG0 为 self）
          if (idx < 0 || idx + 1 >= nargs) pyl_error(vm, EXC_INDEX, "Replacement index out of range");
          v = ARG((uint32_t)idx + 1);
        } else {
          Value kv = v_ptrv(pyl_str_new(vm, key.data(), (uint32_t)key.size(), true));
          if (!kw || !dict_get(vm, kw, kv, &v))
            pyl_error(vm, EXC_KEY, "'%s'", key.c_str());
        }
      }
      Str* sv = format_value(vm, v, pyl_str_new(vm, spec.data(), (uint32_t)spec.size(), false));
      sb.put(vm, sv->data, sv->len);
      i = j + 1;
      continue;
    }
    if (s->data[i] == '}' && i + 1 < s->len && s->data[i + 1] == '}') { sb.putc1(vm, '}'); i += 2; continue; }
    sb.putc1(vm, s->data[i]);
    i++;
  }
  return v_ptrv(sb.finish(vm, false));
}

// ---------------- list ----------------
static Value m_list_append(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  list_push(vm, as_list(vm, MSELF, "append"), MARG(1));
  return VAL_NONE;
}
static Value m_list_extend(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "extend");
  Value it = pyl_getiter(vm, MARG(1)), out;
  while (pyl_iternext(vm, it, &out)) list_push(vm, l, out);
  return VAL_NONE;
}
static void list_make_room(VM& vm, List* l) {
  if (l->size == l->cap) {
    uint32_t nc = l->cap ? l->cap * 2 : 8;
    l->items = (Value*)vm.alloc_fn(vm.alloc_ud, l->items, l->cap * sizeof(Value), nc * sizeof(Value));
    l->cap = nc;
  }
}
static Value m_list_insert(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "insert");
  int64_t idx;
  if (!v_as_int64(vm, MARG(1), &idx)) pyl_error(vm, EXC_TYPE, "insert index must be int");
  if (idx < 0) idx += l->size;
  if (idx < 0) idx = 0;
  if (idx > (int64_t)l->size) idx = l->size;
  list_make_room(vm, l);
  memmove(l->items + idx + 1, l->items + idx, (l->size - (uint32_t)idx) * sizeof(Value));
  l->items[idx] = MARG(2);
  l->size++;
  gc_barrier(vm, (GCObject*)l, MARG(2));
  return VAL_NONE;
}
static Value m_list_pop(VM& vm, uint32_t args_base, int nargs, Dict*) {
  List* l = as_list(vm, MSELF, "pop");
  int64_t idx = l->size - 1;
  if (MNARG(1) && !v_as_int64(vm, MARG(1), &idx)) pyl_error(vm, EXC_TYPE, "pop index must be int");
  if (idx < 0) idx += l->size;
  if (idx < 0 || idx >= (int64_t)l->size) pyl_error(vm, EXC_INDEX, "pop index out of range");
  Value r = l->items[idx];
  memmove(l->items + idx, l->items + idx + 1, (l->size - (uint32_t)idx - 1) * sizeof(Value));
  l->size--;
  return r;
}
static Value m_list_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "index");
  for (uint32_t i = 0; i < l->size; i++)
    if (pyl_eq(vm, l->items[i], MARG(1))) return pyl_int(vm, i);
  pyl_error(vm, EXC_VALUE, "value not in list");
}
static Value m_list_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "count");
  int64_t c = 0;
  for (uint32_t i = 0; i < l->size; i++)
    if (pyl_eq(vm, l->items[i], MARG(1))) c++;
  return pyl_int(vm, c);
}
static Value m_list_remove(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "remove");
  for (uint32_t i = 0; i < l->size; i++) {
    if (pyl_eq(vm, l->items[i], MARG(1))) {
      memmove(l->items + i, l->items + i + 1, (l->size - i - 1) * sizeof(Value));
      l->size--;
      return VAL_NONE;
    }
  }
  pyl_error(vm, EXC_VALUE, "list.remove(x): x not in list");
}
static Value m_list_reverse(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "reverse");
  if (l->size > 1) {  // 空表 j=size-1 会无符号下溢
    for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
      Value t = l->items[i];
      l->items[i] = l->items[j];
      l->items[j] = t;
    }
  }
  return VAL_NONE;
}
static Value m_list_sort(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "sort");
  bool reverse = false;
  Value keyf = VAL_NONE;
  if (kw) {
    Value v;
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "reverse")), &v)) reverse = v_truthy_raw(v);
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "key")), &v)) keyf = v;
  }
  uint32_t sz = l->size;
  if (sz < 2) return VAL_NONE;
  // 键缓存 + 归并（稳定）：items 与 keys 同步重排
  Value* items = l->items;
  Value* keys = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sz * sizeof(Value));
  Value* titem = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sz * sizeof(Value));
  Value* tkey = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sz * sizeof(Value));
  // key 函数/比较器可能抛异常（longjmp）：裸缓冲需保护区，防止每次失败泄漏 3 块内存。
  // 缓冲指针在 setjmp 前定型，longjmp 后仍可安全释放。
  jmp_buf sort_jb;
  jmp_buf* volatile saved_recover = vm.recover;
  Value pending_exc = VAL_NONE;
  if (setjmp(sort_jb)) {
    vm.recover = saved_recover;
    pending_exc = vm.err;  // volatile 语义经结构成员/参数规避：此值仅在 longjmp 后写一次
  } else {
    vm.recover = &sort_jb;
    for (uint32_t i = 0; i < sz; i++) keys[i] = keyf == VAL_NONE ? items[i] : pyl_call(vm, keyf, &items[i], 1);
    Value* src_i = items;
    Value* src_k = keys;
    Value* dst_i = titem;
    Value* dst_k = tkey;
    for (uint32_t width = 1; width < sz; width *= 2) {
      for (uint32_t lo = 0; lo < sz; lo += width * 2) {
        uint32_t mid = lo + width < sz ? lo + width : sz;
        uint32_t hi = lo + width * 2 < sz ? lo + width * 2 : sz;
        uint32_t i = lo, j = mid, k = lo;
        while (i < mid && j < hi) {
          int c = pyl_cmp(vm, src_k[i], src_k[j]);
          bool take_left = (c == 2) || (reverse ? c > 0 : c <= 0);  // NaN 无序按相等：取左保稳定
          dst_i[k] = take_left ? src_i[i] : src_i[j];
          dst_k[k] = take_left ? src_k[i] : src_k[j];
          k++;
          if (take_left) i++; else j++;
        }
        while (i < mid) { dst_i[k] = src_i[i]; dst_k[k] = src_k[i]; k++; i++; }
        while (j < hi) { dst_i[k] = src_i[j]; dst_k[k] = src_k[j]; k++; j++; }
      }
      Value* sw;
      sw = src_i; src_i = dst_i; dst_i = sw;
      sw = src_k; src_k = dst_k; dst_k = sw;
    }
    if (src_i != items) memcpy(items, src_i, sz * sizeof(Value));
    vm.recover = saved_recover;
  }
  vm.alloc_fn(vm.alloc_ud, titem, sz * sizeof(Value), 0);
  vm.alloc_fn(vm.alloc_ud, tkey, sz * sizeof(Value), 0);
  vm.alloc_fn(vm.alloc_ud, keys, sz * sizeof(Value), 0);
  if (pending_exc != VAL_NONE) pyl_throw(vm, pending_exc);
  return VAL_NONE;
}
static Value m_list_clear(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "clear");
  l->size = 0;
  return VAL_NONE;
}
static Value m_list_copy(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  List* l = as_list(vm, MSELF, "copy");
  List* out = pyl_new_list(vm);
  for (uint32_t i = 0; i < l->size; i++) list_push(vm, out, l->items[i]);
  return v_ptrv(out);
}

// ---------------- dict ----------------
static Value m_dict_get(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "get");
  Value out;
  if (dict_get(vm, d, MARG(1), &out)) return out;
  return MNARG(2) ? MARG(2) : VAL_NONE;
}
static Value m_dict_keys(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "keys");
  List* out = pyl_new_list(vm);
  for (uint32_t i = 0; i < d->esize; i++)
    if (d->entries[i].k != VAL_UNDEF) list_push(vm, out, d->entries[i].k);
  return v_ptrv(out);
}
static Value m_dict_values(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "values");
  List* out = pyl_new_list(vm);
  for (uint32_t i = 0; i < d->esize; i++)
    if (d->entries[i].k != VAL_UNDEF) list_push(vm, out, d->entries[i].v);
  return v_ptrv(out);
}
static Value m_dict_items(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "items");
  List* out = pyl_new_list(vm);
  for (uint32_t i = 0; i < d->esize; i++) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    Value kv[2] = {d->entries[i].k, d->entries[i].v};
    list_push(vm, out, v_ptrv(pyl_new_tuple(vm, kv, 2)));
  }
  return v_ptrv(out);
}
static Value m_dict_setdefault(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "setdefault");
  Value out;
  if (dict_get(vm, d, MARG(1), &out)) return out;
  Value def = MNARG(2) ? MARG(2) : VAL_NONE;
  dict_set(vm, d, MARG(1), def);
  return def;
}
static Value m_dict_update(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "update");
  if (v_is_ptr(MARG(1)) && v_ptr(MARG(1))->tt == T_DICT) {
    Dict* src = (Dict*)v_ptr(MARG(1));
    for (uint32_t i = 0; i < src->esize; i++) {
      if (src->entries[i].k == VAL_UNDEF) continue;
      dict_set(vm, d, src->entries[i].k, src->entries[i].v);
    }
  } else {
    Value it = pyl_getiter(vm, MARG(1)), kv;
    while (pyl_iternext(vm, it, &kv)) {
      if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_TUPLE && ((Tuple*)v_ptr(kv))->len == 2))
        pyl_error(vm, EXC_TYPE, "update expects (k, v) pairs");
      Tuple* t = (Tuple*)v_ptr(kv);
      dict_set(vm, d, t->items[0], t->items[1]);
    }
  }
  return VAL_NONE;
}
static Value m_dict_pop(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "pop");
  Value out;
  if (dict_get(vm, d, MARG(1), &out)) {
    dict_del(vm, d, MARG(1));
    return out;
  }
  if (MNARG(2)) return MARG(2);
  Str* r = pyl_repr(vm, MARG(1));
  pyl_error(vm, EXC_KEY, "%s", r->data);
}
static Value m_dict_popitem(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "popitem");
  for (int64_t i = (int64_t)d->esize - 1; i >= 0; i--) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    Value kv[2] = {d->entries[i].k, d->entries[i].v};
    dict_del(vm, d, d->entries[i].k);
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
  }
  pyl_error(vm, EXC_KEY, "popitem(): dictionary is empty");
}
static Value m_dict_clear(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "clear");
  for (uint32_t i = 0; i < d->esize; i++) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    dict_del(vm, d, d->entries[i].k);
  }
  d->gen++;
  return VAL_NONE;
}
static Value m_dict_copy(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "copy");
  Dict* out = pyl_new_dict(vm);
  for (uint32_t i = 0; i < d->esize; i++) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    dict_set(vm, out, d->entries[i].k, d->entries[i].v);
  }
  return v_ptrv(out);
}

// ---------------- tuple / generator ----------------
static Value m_tuple_index(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Tuple* t = (Tuple*)v_ptr(MSELF);
  for (uint32_t i = 0; i < t->len; i++)
    if (pyl_eq(vm, t->items[i], MARG(1))) return pyl_int(vm, i);
  pyl_error(vm, EXC_VALUE, "tuple.index(x): x not in tuple");
}
static Value m_tuple_count(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Tuple* t = (Tuple*)v_ptr(MSELF);
  int64_t c = 0;
  for (uint32_t i = 0; i < t->len; i++)
    if (pyl_eq(vm, t->items[i], MARG(1))) c++;
  return pyl_int(vm, c);
}
// 生成器辅助：从 builtins 取 GeneratorExit 类并构造实例
static Value make_genexit(VM& vm) {
  Value cls;
  if (!dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, "GeneratorExit")), &cls) ||
      !(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
    pyl_error(vm, EXC_RUNTIME, "GeneratorExit class missing");
  return pyl_call(vm, cls, nullptr, 0);
}
static bool exc_is_genexit(VM& vm, Value exc) {
  if (!(v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE)) return false;
  Value cls;
  if (!dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, "GeneratorExit")), &cls)) return false;
  Instance* in = (Instance*)v_ptr(exc);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == (Type*)v_ptr(cls)) return true;
  return false;
}
static Value m_gen_send(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "send: expected generator");
  bool err;
  return pyl_resume(vm, (Coroutine*)v_ptr(MSELF), MNARG(1) ? MARG(1) : VAL_NONE, &err);
}
static Value m_gen_close(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "close: expected generator");
  Coroutine* co = (Coroutine*)v_ptr(MSELF);
  if (co->status == CO_SUSPENDED) {
    co->pending_exc = make_genexit(vm);
    gc_barrier(vm, (GCObject*)co, co->pending_exc);
    bool errored;
    Value r = pyl_resume(vm, co, VAL_NONE, &errored);
    if (errored) {
      if (exc_is_genexit(vm, r)) return VAL_NONE;  // 未捕获的正常退出
      pyl_throw(vm, r);  // finally 抛出的其他异常传播
    }
    if (co->status == CO_SUSPENDED)
      pyl_error(vm, EXC_RUNTIME, "generator ignored GeneratorExit");
  } else if (co->status == CO_NEW) {
    co->status = CO_DEAD;
  }
  return VAL_NONE;
}
static Value m_gen_throw(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
    pyl_error(vm, EXC_TYPE, "throw: expected generator");
  Coroutine* co = (Coroutine*)v_ptr(MSELF);
  if (co->status == CO_DEAD) {
    Value e = MARG(1);
    if (v_is_ptr(e) && v_ptr(e)->tt == T_TYPE) e = pyl_call(vm, e, nullptr, 0);
    pyl_throw(vm, e);
  }
  Value e = MARG(1);
  if (v_is_ptr(e) && v_ptr(e)->tt == T_TYPE) e = pyl_call(vm, e, nullptr, 0);
  if (!(v_is_ptr(e) && v_ptr(e)->tt == T_INSTANCE))
    pyl_error(vm, EXC_TYPE, "throw() expects an exception instance");
  co->pending_exc = e;
  gc_barrier(vm, (GCObject*)co, e);
  bool errored;
  Value r = pyl_resume(vm, co, VAL_NONE, &errored);
  if (errored) pyl_throw(vm, r);
  return r;
}

void rt_register_methods(VM& vm) {
  reg_method(vm, PK_STR, "upper", m_str_upper);
  reg_method(vm, PK_STR, "lower", m_str_lower);
  reg_method(vm, PK_STR, "strip", m_str_strip);
  reg_method(vm, PK_STR, "split", m_str_split);
  reg_method(vm, PK_STR, "join", m_str_join);
  reg_method(vm, PK_STR, "find", m_str_find);
  reg_method(vm, PK_STR, "replace", m_str_replace);
  reg_method(vm, PK_STR, "startswith", m_str_startswith);
  reg_method(vm, PK_STR, "endswith", m_str_endswith);
  reg_method(vm, PK_STR, "count", m_str_count);
  reg_method(vm, PK_STR, "format", m_str_format);

  reg_method(vm, PK_LIST, "append", m_list_append);
  reg_method(vm, PK_LIST, "extend", m_list_extend);
  reg_method(vm, PK_LIST, "insert", m_list_insert);
  reg_method(vm, PK_LIST, "pop", m_list_pop);
  reg_method(vm, PK_LIST, "index", m_list_index);
  reg_method(vm, PK_LIST, "count", m_list_count);
  reg_method(vm, PK_LIST, "remove", m_list_remove);
  reg_method(vm, PK_LIST, "reverse", m_list_reverse);
  reg_method(vm, PK_LIST, "sort", m_list_sort);
  reg_method(vm, PK_LIST, "clear", m_list_clear);
  reg_method(vm, PK_LIST, "copy", m_list_copy);

  reg_method(vm, PK_DICT, "get", m_dict_get);
  reg_method(vm, PK_DICT, "keys", m_dict_keys);
  reg_method(vm, PK_DICT, "values", m_dict_values);
  reg_method(vm, PK_DICT, "items", m_dict_items);
  reg_method(vm, PK_DICT, "setdefault", m_dict_setdefault);
  reg_method(vm, PK_DICT, "update", m_dict_update);
  reg_method(vm, PK_DICT, "pop", m_dict_pop);
  reg_method(vm, PK_DICT, "popitem", m_dict_popitem);
  reg_method(vm, PK_DICT, "clear", m_dict_clear);
  reg_method(vm, PK_DICT, "copy", m_dict_copy);

  reg_method(vm, PK_TUPLE, "index", m_tuple_index);
  reg_method(vm, PK_TUPLE, "count", m_tuple_count);

  reg_method(vm, PK_GENERATOR, "send", m_gen_send);
  reg_method(vm, PK_GENERATOR, "close", m_gen_close);
  reg_method(vm, PK_GENERATOR, "throw", m_gen_throw);
}

}  // namespace pyl
