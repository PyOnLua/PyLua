// cachestore_mod.cpp — _cachestore 模块：缓存注解 store 内核。
// store/node 均为普通 list/dict 容器（不新增 GC 类型），数据布局见
// docs/缓存注解设计_2026-12-09.md §4.2。

#include "../pyl.h"
#include "../nat_args.h"
#include "cachestore_mod.h"

#include <chrono>
#include <cstring>

namespace pyl {

namespace {

static const char CS_MAGIC[] = "__pylua_cachestore_magic_v1__";
static const char CS_MISS[] = "__pylua_cachestore_MISS_sentinel_v1__";

enum {
  CS_MAP = 0,
  CS_HEAD = 1,
  CS_TAIL = 2,
  CS_HITS = 3,
  CS_MISSES = 4,
  CS_MAXSIZE = 5,
  CS_TTL = 6,
  CS_MAGIC_F = 7,
  CS_SCAN = 8,
  CS_NFIELDS = 9
};

enum {
  ND_KEY = 0,
  ND_VAL = 1,
  ND_EXPIRE = 2,
  ND_PREV = 3,
  ND_NEXT = 4,
  ND_NFIELDS = 5
};

static void cs_no_kw(VM& vm, Dict* kw, const char* who) {
  if (kw && kw->elive)
    pyl_error(vm, EXC_TYPE, "cachestore: %s() takes no keyword arguments", who);
}

static double cs_now() {
  return std::chrono::duration<double>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

static void cs_set(VM& vm, List* l, uint32_t i, Value v) {
  l->items[i] = v;
  gc_barrier(vm, (GCObject*)l, v);
}

static bool cs_is_magic(Value v) {
  if (!v_is_ptr(v) || v_ptr(v)->tt != T_STR) return false;
  Str* s = (Str*)v_ptr(v);
  return s->len == sizeof(CS_MAGIC) - 1 &&
         memcmp(s->data, CS_MAGIC, s->len) == 0;
}

static List* cs_as_store(VM& vm, Value v, const char* who) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
    List* l = (List*)v_ptr(v);
    if (l->size == CS_NFIELDS && cs_is_magic(l->items[CS_MAGIC_F])) return l;
  }
  pyl_error(vm, EXC_TYPE, "cachestore: %s expects a cache store", who);
}

static List* cs_as_node(VM& vm, Value v) {
  (void)vm;
  if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
    List* l = (List*)v_ptr(v);
    if (l->size == ND_NFIELDS) return l;
  }
  return nullptr;
}

static int64_t cs_int_field(VM& vm, List* l, int idx) {
  int64_t iv = 0;
  if (!v_as_int64(vm, l->items[idx], &iv))
    pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store field");
  return iv;
}

static double cs_num_val(VM& vm, Value v) {
  if (v_is_double(v)) return v_dbl(v);
  if (v_is_int(v)) return (double)v_int(v);
  int64_t i = 0;
  if (v_as_int64(vm, v, &i)) return (double)i;
  double d = 0;
  if (v_as_double_chk(vm, v, &d)) return d;
  pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt numeric field");
}

static double cs_expire_of(VM& vm, List* node) {
  return cs_num_val(vm, node->items[ND_EXPIRE]);
}

static bool cs_ttl_of(VM& vm, List* st, double* out) {
  Value tv = st->items[CS_TTL];
  if (v_is_none(tv)) return false;
  *out = cs_num_val(vm, tv);
  return true;
}

static Value cs_miss(VM& vm) { return v_ptrv(pyl_str_c(vm, CS_MISS)); }

static void cs_inc(VM& vm, RootScope& rs, RootScope::Slot s_store, int field) {
  List* st = (List*)v_ptr(rs.get(s_store));
  int64_t n = cs_int_field(vm, st, field);
  Value nv = pyl_int(vm, n + 1);
  st = (List*)v_ptr(rs.get(s_store));
  cs_set(vm, st, (uint32_t)field, nv);
}

static void cs_unlink(VM& vm, List* st, List* node) {
  Value prevv = node->items[ND_PREV];
  Value nextv = node->items[ND_NEXT];
  if (v_is_ptr(prevv) && v_ptr(prevv)->tt == T_LIST)
    cs_set(vm, (List*)v_ptr(prevv), ND_NEXT, nextv);
  else
    cs_set(vm, st, CS_HEAD, nextv);
  if (v_is_ptr(nextv) && v_ptr(nextv)->tt == T_LIST)
    cs_set(vm, (List*)v_ptr(nextv), ND_PREV, prevv);
  else
    cs_set(vm, st, CS_TAIL, prevv);
  cs_set(vm, node, ND_PREV, VAL_NONE);
  cs_set(vm, node, ND_NEXT, VAL_NONE);
}

static void cs_link_tail(VM& vm, List* st, List* node) {
  Value nodev = v_ptrv(node);
  Value tailv = st->items[CS_TAIL];
  cs_set(vm, node, ND_PREV, tailv);
  cs_set(vm, node, ND_NEXT, VAL_NONE);
  if (v_is_ptr(tailv) && v_ptr(tailv)->tt == T_LIST)
    cs_set(vm, (List*)v_ptr(tailv), ND_NEXT, nodev);
  else
    cs_set(vm, st, CS_HEAD, nodev);
  cs_set(vm, st, CS_TAIL, nodev);
}

static void cs_touch(VM& vm, List* st, List* node) {
  if (st->items[CS_TAIL] == v_ptrv(node)) return;
  cs_unlink(vm, st, node);
  cs_link_tail(vm, st, node);
}

// 摘链并删除单个键（node[0] 为键）。调用方保证 node 已从链上摘下或由本函数摘。
static void cs_drop_node(VM& vm, RootScope& rs, RootScope::Slot s_store,
                         RootScope::Slot s_node, RootScope::Slot s_tmpkey) {
  List* st = (List*)v_ptr(rs.get(s_store));
  List* node = cs_as_node(vm, rs.get(s_node));
  if (!node) return;
  rs.set(s_tmpkey, node->items[ND_KEY]);
  cs_unlink(vm, st, node);
  st = (List*)v_ptr(rs.get(s_store));
  Value mapv = st->items[CS_MAP];
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
    dict_del(vm, (Dict*)v_ptr(mapv), rs.get(s_tmpkey));
  st = (List*)v_ptr(rs.get(s_store));
  cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
}

static void cs_clear_entries(VM& vm, List* st) {
  Value cur = st->items[CS_HEAD];
  uint32_t guard = 0;
  while (v_is_ptr(cur) && v_ptr(cur)->tt == T_LIST) {
    List* n = (List*)v_ptr(cur);
    Value nxt = n->items[ND_NEXT];
    cs_set(vm, n, ND_PREV, VAL_NONE);
    cs_set(vm, n, ND_NEXT, VAL_NONE);
    cur = nxt;
    if (++guard > 0x3FFFFFFFu) break;
  }
  cs_set(vm, st, CS_HEAD, VAL_NONE);
  cs_set(vm, st, CS_TAIL, VAL_NONE);
  Value mapv = st->items[CS_MAP];
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT) dict_clear(vm, (Dict*)v_ptr(mapv));
  cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
}

static Value cs_new(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "new");
  int64_t maxsize = -1;
  if (nargs >= 1 && !v_is_none(ARG(0))) {
    if (!v_as_int64(vm, ARG(0), &maxsize))
      pyl_error(vm, EXC_TYPE, "cachestore: maxsize must be an int or None");
    if (maxsize < 0) maxsize = 0;
  }
  bool has_ttl = false;
  double ttl = 0.0;
  if (nargs >= 2 && !v_is_none(ARG(1))) {
    if (!v_as_double_chk(vm, ARG(1), &ttl))
      pyl_error(vm, EXC_TYPE, "cachestore: ttl must be a number or None");
    has_ttl = true;
  }
  RootScope rs(vm);
  List* st = pyl_new_list_tmp(vm);
  auto s_st = rs.slot(v_ptrv(st));
  Dict* map = pyl_new_dict_tmp(vm);
  auto s_map = rs.slot(v_ptrv(map));
  auto s_magic = rs.slot(v_ptrv(pyl_str_c(vm, CS_MAGIC)));
  auto s_ttl = rs.slot(has_ttl ? pyl_float(vm, ttl) : VAL_NONE);
  auto s_max = rs.slot(pyl_int(vm, maxsize));
  auto s_zero = rs.slot(pyl_int(vm, 0));
  st = (List*)v_ptr(rs.get(s_st));
  list_push(vm, st, rs.get(s_map));
  list_push(vm, (List*)v_ptr(rs.get(s_st)), VAL_NONE);  // head
  list_push(vm, (List*)v_ptr(rs.get(s_st)), VAL_NONE);  // tail
  list_push(vm, (List*)v_ptr(rs.get(s_st)), rs.get(s_zero));  // hits
  list_push(vm, (List*)v_ptr(rs.get(s_st)), rs.get(s_zero));  // misses
  list_push(vm, (List*)v_ptr(rs.get(s_st)), rs.get(s_max));
  list_push(vm, (List*)v_ptr(rs.get(s_st)), rs.get(s_ttl));
  list_push(vm, (List*)v_ptr(rs.get(s_st)), rs.get(s_magic));
  list_push(vm, (List*)v_ptr(rs.get(s_st)), rs.get(s_zero));  // scan_pos
  return rs.get(s_st);
}

static Value cs_get(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "get");
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "cachestore: get() takes at least 2 arguments");
  RootScope rs(vm);
  auto s_store = rs.slot(ARG(0));
  auto s_key = rs.slot(ARG(1));
  auto s_node = rs.slot(VAL_NONE);
  auto s_tmp = rs.slot(VAL_NONE);
  bool refresh = false;
  if (nargs >= 3) refresh = pyl_truthy(vm, ARG(2));
  List* st = cs_as_store(vm, rs.get(s_store), "get");
  Value mapv = st->items[CS_MAP];
  if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
    pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
  Value nodev;
  bool hit = dict_get(vm, (Dict*)v_ptr(mapv), rs.get(s_key), &nodev);
  st = cs_as_store(vm, rs.get(s_store), "get");
  if (!hit) {
    cs_inc(vm, rs, s_store, CS_MISSES);
    return cs_miss(vm);
  }
  rs.set(s_node, nodev);
  List* node = cs_as_node(vm, rs.get(s_node));
  if (!node) {
    cs_inc(vm, rs, s_store, CS_MISSES);
    return cs_miss(vm);
  }
  double exp = cs_expire_of(vm, node);
  double now = cs_now();
  if (exp >= 0.0 && now >= exp) {
    cs_drop_node(vm, rs, s_store, s_node, s_tmp);
    cs_inc(vm, rs, s_store, CS_MISSES);
    return cs_miss(vm);
  }
  if (refresh) {
    st = cs_as_store(vm, rs.get(s_store), "get");
    double ttl = 0.0;
    bool has_ttl = cs_ttl_of(vm, st, &ttl);
    Value nev = pyl_float(vm, has_ttl ? now + ttl : -1.0);
    node = cs_as_node(vm, rs.get(s_node));
    if (node) cs_set(vm, node, ND_EXPIRE, nev);
  }
  st = cs_as_store(vm, rs.get(s_store), "get");
  node = cs_as_node(vm, rs.get(s_node));
  if (!node) {
    cs_inc(vm, rs, s_store, CS_MISSES);
    return cs_miss(vm);
  }
  cs_touch(vm, st, node);
  cs_inc(vm, rs, s_store, CS_HITS);
  node = cs_as_node(vm, rs.get(s_node));
  return node ? node->items[ND_VAL] : VAL_NONE;
}

static Value cs_put(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "put");
  if (nargs < 3) pyl_error(vm, EXC_TYPE, "cachestore: put() takes at least 3 arguments");
  RootScope rs(vm);
  auto s_store = rs.slot(ARG(0));
  auto s_key = rs.slot(ARG(1));
  auto s_val = rs.slot(ARG(2));
  auto s_node = rs.slot(VAL_NONE);
  auto s_tmp = rs.slot(VAL_NONE);
  List* st = cs_as_store(vm, rs.get(s_store), "put");
  int64_t maxsize = cs_int_field(vm, st, CS_MAXSIZE);
  if (maxsize == 0) return VAL_NONE;
  double ttl = 0.0;
  bool has_ttl = cs_ttl_of(vm, st, &ttl);
  Value mapv = st->items[CS_MAP];
  if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
    pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
  Value existing;
  bool hit = dict_get(vm, (Dict*)v_ptr(mapv), rs.get(s_key), &existing);
  st = cs_as_store(vm, rs.get(s_store), "put");
  if (hit) {
    rs.set(s_node, existing);
    List* node = cs_as_node(vm, rs.get(s_node));
    if (!node) pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt node");
    cs_set(vm, node, ND_VAL, rs.get(s_val));
    cs_set(vm, node, ND_EXPIRE, pyl_float(vm, has_ttl ? cs_now() + ttl : -1.0));
    node = cs_as_node(vm, rs.get(s_node));
    st = cs_as_store(vm, rs.get(s_store), "put");
    if (node) cs_touch(vm, st, node);
    return VAL_NONE;
  }
  // 有界缓存：摘头淘汰至有空间
  uint32_t guard = 0;
  for (;;) {
    st = cs_as_store(vm, rs.get(s_store), "put");
    mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
      pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
    Dict* map = (Dict*)v_ptr(mapv);
    if (maxsize < 0 || (int64_t)map->elive < maxsize) break;
    Value headv = st->items[CS_HEAD];
    if (!v_is_ptr(headv) || v_ptr(headv)->tt != T_LIST) break;
    rs.set(s_tmp, headv);
    List* victim = cs_as_node(vm, rs.get(s_tmp));
    if (!victim) break;
    Value vkey = victim->items[ND_KEY];
    LocalPin lpkey(vm, vkey);
    cs_unlink(vm, st, victim);
    st = cs_as_store(vm, rs.get(s_store), "put");
    mapv = st->items[CS_MAP];
    if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
      dict_del(vm, (Dict*)v_ptr(mapv), lpkey.get());
    st = cs_as_store(vm, rs.get(s_store), "put");
    cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
    if (++guard > 0x3FFFFFFFu) break;
  }
  // 建节点并挂尾
  List* node = pyl_new_list_tmp(vm);
  rs.set(s_node, v_ptrv(node));
  for (int i = 0; i < ND_NFIELDS; i++)
    list_push(vm, (List*)v_ptr(rs.get(s_node)), VAL_NONE);
  List* nd = (List*)v_ptr(rs.get(s_node));
  cs_set(vm, nd, ND_KEY, rs.get(s_key));
  cs_set(vm, nd, ND_VAL, rs.get(s_val));
  cs_set(vm, nd, ND_EXPIRE, pyl_float(vm, has_ttl ? cs_now() + ttl : -1.0));
  cs_set(vm, nd, ND_PREV, VAL_NONE);
  cs_set(vm, nd, ND_NEXT, VAL_NONE);
  st = cs_as_store(vm, rs.get(s_store), "put");
  nd = cs_as_node(vm, rs.get(s_node));
  if (!nd) pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt node");
  cs_link_tail(vm, st, nd);
  st = cs_as_store(vm, rs.get(s_store), "put");
  mapv = st->items[CS_MAP];
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
    dict_set(vm, (Dict*)v_ptr(mapv), rs.get(s_key), rs.get(s_node));
  // 重入后一致性检查：map 与链表的登记必须一致
  st = cs_as_store(vm, rs.get(s_store), "put");
  mapv = st->items[CS_MAP];
  Value cur;
  bool mapped = false;
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
    mapped = dict_get(vm, (Dict*)v_ptr(mapv), rs.get(s_key), &cur) &&
             cur == rs.get(s_node);
  st = cs_as_store(vm, rs.get(s_store), "put");
  nd = cs_as_node(vm, rs.get(s_node));
  if (nd) {
    Value ndv = rs.get(s_node);
    bool linked = (st->items[CS_HEAD] == ndv || st->items[CS_TAIL] == ndv ||
                   nd->items[ND_PREV] != VAL_NONE || nd->items[ND_NEXT] != VAL_NONE);
    if (linked && !mapped) {
      cs_unlink(vm, st, nd);
    } else if (mapped && !linked) {
      mapv = st->items[CS_MAP];
      if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
        dict_del(vm, (Dict*)v_ptr(mapv), rs.get(s_key));
    }
  }
  st = cs_as_store(vm, rs.get(s_store), "put");
  cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
  return VAL_NONE;
}

static Value cs_evict(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "evict");
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "cachestore: evict() takes at least 2 arguments");
  RootScope rs(vm);
  auto s_store = rs.slot(ARG(0));
  auto s_key = rs.slot(ARG(1));
  auto s_node = rs.slot(VAL_NONE);
  List* st = cs_as_store(vm, rs.get(s_store), "evict");
  Value mapv = st->items[CS_MAP];
  if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
    pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
  Value nodev;
  bool hit = dict_get(vm, (Dict*)v_ptr(mapv), rs.get(s_key), &nodev);
  st = cs_as_store(vm, rs.get(s_store), "evict");
  if (!hit) return VAL_FALSE;
  rs.set(s_node, nodev);
  List* node = cs_as_node(vm, rs.get(s_node));
  if (!node) return VAL_FALSE;
  cs_unlink(vm, st, node);
  st = cs_as_store(vm, rs.get(s_store), "evict");
  mapv = st->items[CS_MAP];
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
    dict_del(vm, (Dict*)v_ptr(mapv), rs.get(s_key));
  st = cs_as_store(vm, rs.get(s_store), "evict");
  cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
  return VAL_TRUE;
}

static Value cs_evict_all(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "evict_all");
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "cachestore: evict_all() takes 1 argument");
  List* st = cs_as_store(vm, ARG(0), "evict_all");
  cs_clear_entries(vm, st);
  return VAL_NONE;
}

static Value cs_clear(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "clear");
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "cachestore: clear() takes 1 argument");
  List* st = cs_as_store(vm, ARG(0), "clear");
  cs_clear_entries(vm, st);
  cs_set(vm, st, CS_HITS, pyl_int(vm, 0));
  cs_set(vm, st, CS_MISSES, pyl_int(vm, 0));
  return VAL_NONE;
}

static Value cs_purge_expired(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "purge_expired");
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "cachestore: purge_expired() takes at least 1 argument");
  int64_t limit = 64;
  if (nargs >= 2) {
    if (!v_as_int64(vm, ARG(1), &limit))
      pyl_error(vm, EXC_TYPE, "cachestore: purge_expired limit must be an int");
  }
  if (limit <= 0) return pyl_int(vm, 0);
  RootScope rs(vm);
  auto s_store = rs.slot(ARG(0));
  List* st = cs_as_store(vm, rs.get(s_store), "purge_expired");
  Value mapv = st->items[CS_MAP];
  if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
    pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
  int64_t pos = cs_int_field(vm, st, CS_SCAN);
  if (pos < 0) pos = 0;
  Value* entries0 = (Value*)((Dict*)v_ptr(mapv))->entries;
  uint32_t esize0 = ((Dict*)v_ptr(mapv))->esize;
  uint32_t removed = 0;
  uint32_t checked = 0;
  double now = cs_now();
  while (checked < (uint32_t)limit) {
    st = cs_as_store(vm, rs.get(s_store), "purge_expired");
    mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT) break;
    Dict* map = (Dict*)v_ptr(mapv);
    if (pos >= (int64_t)map->esize) {
      pos = 0;
      break;
    }
    Entry& e = map->entries[pos];
    if (e.k != VAL_UNDEF) {
      List* node = cs_as_node(vm, e.v);
      if (node) {
        double exp = cs_expire_of(vm, node);
        if (exp >= 0.0 && now >= exp) {
          cs_unlink(vm, st, node);
          dict_del_at(vm, map, (uint32_t)pos);
          removed++;
          st = cs_as_store(vm, rs.get(s_store), "purge_expired");
          mapv = st->items[CS_MAP];
          if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT) break;
          map = (Dict*)v_ptr(mapv);
          if ((Value*)map->entries != entries0 || map->esize != esize0) {
            pos = 0;  // rehash/压缩：游标失效归零并结束本轮
            break;
          }
        }
      }
    }
    pos++;
    checked++;
  }
  st = cs_as_store(vm, rs.get(s_store), "purge_expired");
  mapv = st->items[CS_MAP];
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT) {
    Dict* map = (Dict*)v_ptr(mapv);
    if (pos < 0 || pos >= (int64_t)map->esize) pos = 0;
  } else {
    pos = 0;
  }
  cs_set(vm, st, CS_SCAN, pyl_int(vm, pos));
  return pyl_int(vm, (int64_t)removed);
}

static Value cs_info(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  cs_no_kw(vm, kw, "info");
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "cachestore: info() takes 1 argument");
  List* st = cs_as_store(vm, ARG(0), "info");
  int64_t hits = cs_int_field(vm, st, CS_HITS);
  int64_t misses = cs_int_field(vm, st, CS_MISSES);
  int64_t maxsize = cs_int_field(vm, st, CS_MAXSIZE);
  int64_t currsize = 0;
  Value mapv = st->items[CS_MAP];
  if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
    currsize = (int64_t)((Dict*)v_ptr(mapv))->elive;
  RootScope rs(vm);
  auto s0 = rs.slot(pyl_int(vm, hits));
  auto s1 = rs.slot(pyl_int(vm, misses));
  auto s2 = rs.slot(pyl_int(vm, maxsize));
  auto s3 = rs.slot(pyl_int(vm, currsize));
  Value arr[4] = {rs.get(s0), rs.get(s1), rs.get(s2), rs.get(s3)};
  return v_ptrv(pyl_new_tuple(vm, arr, 4));
}

static void cs_mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  pyl_reg_native(vm, m->globals, name, fn);
}

}  // namespace

void rt_register_cachestore_core(VM& vm) {
  Module* m = (Module*)v_ptr(native_register_module(vm, "_cachestore"));
  cs_mod_fn(vm, m, "new", cs_new);
  cs_mod_fn(vm, m, "get", cs_get);
  cs_mod_fn(vm, m, "put", cs_put);
  cs_mod_fn(vm, m, "evict", cs_evict);
  cs_mod_fn(vm, m, "evict_all", cs_evict_all);
  cs_mod_fn(vm, m, "clear", cs_clear);
  cs_mod_fn(vm, m, "purge_expired", cs_purge_expired);
  cs_mod_fn(vm, m, "info", cs_info);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "MISS"),
               v_ptrv(pyl_str_c(vm, CS_MISS)));
}

}  // namespace pyl
