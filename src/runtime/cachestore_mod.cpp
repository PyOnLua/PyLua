// cachestore_mod.cpp — _cachestore 模块：缓存注解 store 内核。
// store/node 均为普通 list/dict 容器（不新增 GC 类型），数据布局见
// docs/缓存注解设计_2026-12-09.md §4.2。

#include "cachestore_mod.h"
#include "../nat_args.h"
#include "../pyl.h"

#include <chrono>
#include <cmath>
#include <cstring>

namespace pyl {

namespace {

static const char CS_MAGIC[] = "__pylua_cachestore_magic_v1__";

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
    CS_BUSY = 9, // 内部事务标志：原生操作窗口内拒绝同一 store 的脚本重入
    CS_NFIELDS = 10
};

enum { ND_KEY = 0, ND_VAL = 1, ND_EXPIRE = 2, ND_PREV = 3, ND_NEXT = 4, ND_NFIELDS = 5 };

static void cs_no_kw(VM &vm, Handle<Dict> kw, const char *who) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "cachestore: %s() takes no keyword arguments", who);
}

static double cs_now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void cs_set(VM &vm, List *l, uint32_t i, Value v) {
    l->items[i] = v;
    gc_barrier_chunk(vm, (GCObject *)l, i >> 6, v);
}

// 原生临界段标记：只在 store 的 list 槽里写立即数，不分配、不回调。嵌套入口看到
// CS_BUSY 直接报错；RAII 从根槽重取 store（dict key __hash__/__eq__ 可触发搬迁）。
struct CsBusyGuard {
    VM &vm;
    RootScope &rs;
    RootScope::Slot s_store;
    CsBusyGuard(VM &v, RootScope &r, RootScope::Slot s) : vm(v), rs(r), s_store(s) {
        List *st = (List *)v_ptr(rs.get(s_store));
        cs_set(vm, st, CS_BUSY, VAL_TRUE);
    }
    ~CsBusyGuard() {
        Value sv = rs.get(s_store);
        if (v_is_ptr(sv) && v_ptr(sv)->tt == T_LIST) {
            List *st = (List *)v_ptr(sv);
            if (st->size == CS_NFIELDS)
                cs_set(vm, st, CS_BUSY, VAL_FALSE);
        }
    }
    CsBusyGuard(const CsBusyGuard &) = delete;
    CsBusyGuard &operator=(const CsBusyGuard &) = delete;
};
static void cs_check_idle(VM &vm, List *st, const char *who) {
    if (st->items[CS_BUSY] == VAL_TRUE)
        pyl_error(vm, EXC_RUNTIME, "cachestore: reentrant %s() during native update", who);
}

static bool cs_is_magic(Value v) {
    if (!v_is_ptr(v) || v_ptr(v)->tt != T_STR)
        return false;
    Str *s = (Str *)v_ptr(v);
    return s->len == sizeof(CS_MAGIC) - 1 && memcmp(s->data, CS_MAGIC, s->len) == 0;
}

static bool cs_is_node_val(Value v) {
    return v_is_ptr(v) && v_ptr(v)->tt == T_LIST && ((List *)v_ptr(v))->size == ND_NFIELDS;
}

static List *cs_as_store(VM &vm, Value v, const char *who) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
        List *l = (List *)v_ptr(v);
        if (l->size == CS_NFIELDS && cs_is_magic(l->items[CS_MAGIC_F])) {
            Value mapv = l->items[CS_MAP];
            Value headv = l->items[CS_HEAD];
            Value tailv = l->items[CS_TAIL];
            if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT || (!v_is_none(headv) && !cs_is_node_val(headv)) ||
                (!v_is_none(tailv) && !cs_is_node_val(tailv))) {
                pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
            }
            return l;
        }
    }
    pyl_error(vm, EXC_TYPE, "cachestore: %s expects a cache store", who);
}

static List *cs_as_node(VM &vm, Value v) {
    (void)vm;
    if (cs_is_node_val(v))
        return (List *)v_ptr(v);
    return nullptr;
}

// node 是否仍挂在 store 的 LRU 链表上（重入清空/篡改链表后防止越界/错链摘除；H27）。
static bool cs_node_in_store(List *st, List *node) {
    if (!st || !node || st->size != CS_NFIELDS)
        return false;
    Value cur = st->items[CS_HEAD];
    uint32_t guard = 0;
    while (!v_is_none(cur)) {
        if (!cs_is_node_val(cur))
            return false;
        List *n = (List *)v_ptr(cur);
        if (n == node)
            return true;
        cur = n->items[ND_NEXT];
        if (++guard > 0x3FFFFFFFu)
            return false;
    }
    return false;
}

// 节点是否以自洽的相邻指针挂在链上（O(1) 反向校验；防伪造/失链节点在命中 touch 时清空整链）。
// prev/next 类型非法时不在此判定，交 cs_unlink 抛 corrupt link，保持既有校验行为。
static bool cs_node_linked(List *st, List *node) {
    if (!st || !node || st->size != CS_NFIELDS || node->size != ND_NFIELDS)
        return false;
    Value nodev = v_ptrv(node);
    Value prevv = node->items[ND_PREV];
    Value nextv = node->items[ND_NEXT];
    if (v_is_none(prevv)) {
        if (st->items[CS_HEAD] != nodev)
            return false;
    } else if (cs_is_node_val(prevv)) {
        if (((List *)v_ptr(prevv))->items[ND_NEXT] != nodev)
            return false;
    }
    if (v_is_none(nextv)) {
        if (st->items[CS_TAIL] != nodev)
            return false;
    } else if (cs_is_node_val(nextv)) {
        if (((List *)v_ptr(nextv))->items[ND_PREV] != nodev)
            return false;
    }
    return true;
}

// 删除 map 中指向 node 的条目（L-01）。返回：
//   1 = 已删除条目；0 = map 中没有指向该 node 的条目；-1 = 结构无效无法判断。
// 正常路径只做一次 dict_del（会跑 key 的 __hash__/__eq__）；异常键使 dict_del 未命中时，
// 回退为按条目值 == node 身份扫描并 dict_del_at（不回调），避免 map/链分叉。
static int cs_map_del_node(VM &vm, RootScope &rs, RootScope::Slot s_store, RootScope::Slot s_node,
                           Value key) {
    List *st = cs_as_store(vm, rs.get(s_store), "cachestore");
    List *node = cs_as_node(vm, rs.get(s_node));
    if (!node)
        return -1;
    Value mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
        return -1;
    if (dict_del(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(mapv)), key))
        return 1;
    // dict_del 的 __hash__/__eq__ 可重入：从根槽重取并校验后再回退扫描。
    st = cs_as_store(vm, rs.get(s_store), "cachestore");
    node = cs_as_node(vm, rs.get(s_node));
    if (!node)
        return -1;
    mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
        return -1;
    Dict *map = (Dict *)v_ptr(mapv);
    Value nodev = v_ptrv(node);
    for (uint32_t i = 0; i < map->esize; i++) {
        Entry &e = map->entries[i];
        if (e.k != VAL_UNDEF && e.v == nodev) {
            dict_del_at(vm, ::pyl::root_arg(vm, map), i);
            return 1;
        }
    }
    return 0;
}

static int64_t cs_int_field(VM &vm, Handle<List> hl, int idx) {
    Root<List> l(vm, hl.value());
    int64_t iv = 0;
    if (!v_as_int64(vm, l->items[idx], &iv))
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store field");
    return iv;
}

static double cs_num_val(VM &vm, Value v) {
    if (v_is_double(v))
        return v_dbl(v);
    if (v_is_int(v))
        return (double)v_int(v);
    int64_t i = 0;
    if (v_as_int64(vm, v, &i))
        return (double)i;
    double d = 0;
    if (v_as_double_chk(vm, v, &d))
        return d;
    pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt numeric field");
}

static double cs_expire_of(VM &vm, List *node) { return cs_num_val(vm, node->items[ND_EXPIRE]); }

static bool cs_ttl_of(VM &vm, List *st, double *out) {
    Value tv = st->items[CS_TTL];
    if (v_is_none(tv))
        return false;
    *out = cs_num_val(vm, tv);
    return true;
}

static Value cs_miss(VM &vm) { return v_ptrv(pyl_rstr(vm, RID_CS_MISS)); }

static void cs_inc(VM &vm, RootScope &rs, RootScope::Slot s_store, int field) {
    List *st = cs_as_store(vm, rs.get(s_store), "cachestore");
    int64_t n = cs_int_field(vm, ::pyl::root_arg<List>(vm, st), field);
    Value nv = pyl_int(vm, n == INT64_MAX ? n : n + 1); // 饱和，避免 n+1 有符号溢出 UB
    st = cs_as_store(vm, rs.get(s_store), "cachestore"); // 重取并重新校验 store 结构（H27）
    cs_set(vm, st, (uint32_t)field, nv);
}

static void cs_unlink(VM &vm, List *st, List *node) {
    Value prevv = node->items[ND_PREV];
    Value nextv = node->items[ND_NEXT];
    if (!v_is_none(prevv) && !cs_is_node_val(prevv))
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt link");
    if (!v_is_none(nextv) && !cs_is_node_val(nextv))
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt link");
    if (v_is_none(prevv))
        cs_set(vm, st, CS_HEAD, nextv);
    else
        cs_set(vm, (List *)v_ptr(prevv), ND_NEXT, nextv);
    if (v_is_none(nextv))
        cs_set(vm, st, CS_TAIL, prevv);
    else
        cs_set(vm, (List *)v_ptr(nextv), ND_PREV, prevv);
    cs_set(vm, node, ND_PREV, VAL_NONE);
    cs_set(vm, node, ND_NEXT, VAL_NONE);
}

static void cs_link_tail(VM &vm, List *st, List *node) {
    Value nodev = v_ptrv(node);
    Value tailv = st->items[CS_TAIL];
    if (!v_is_none(tailv) && !cs_is_node_val(tailv))
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt link");
    cs_set(vm, node, ND_PREV, tailv);
    cs_set(vm, node, ND_NEXT, VAL_NONE);
    if (v_is_none(tailv))
        cs_set(vm, st, CS_HEAD, nodev);
    else
        cs_set(vm, (List *)v_ptr(tailv), ND_NEXT, nodev);
    cs_set(vm, st, CS_TAIL, nodev);
}

static void cs_touch(VM &vm, List *st, List *node) {
    if (!cs_node_linked(st, node))
        return;
    if (st->items[CS_TAIL] == v_ptrv(node))
        return;
    cs_unlink(vm, st, node);
    cs_link_tail(vm, st, node);
}

// 摘链并删除单个键（node[0] 为键）。调用方保证 node 已从链上摘下或由本函数摘。
static void cs_drop_node(VM &vm, RootScope &rs, RootScope::Slot s_store, RootScope::Slot s_node,
                         RootScope::Slot s_tmpkey) {
    List *st = cs_as_store(vm, rs.get(s_store), "get");
    List *node = cs_as_node(vm, rs.get(s_node));
    if (!node || !cs_node_in_store(st, node))
        return;
    rs.set(s_tmpkey, node->items[ND_KEY]);
    // 先完成只可能重入/抛错的 map 删除；成功后再摘链（摘链只做立即数写，不回调）。
    // 反过来先摘链再 dict_del，会让 key 的 __hash__/__eq__ 观察到 map 有、链表无的状态。
    int deleted = cs_map_del_node(vm, rs, s_store, s_node, rs.get(s_tmpkey));
    // dict_del 的 __hash__/__eq__ 可重入清空/篡改 store 列表：重取并重新校验（H27）。
    st = cs_as_store(vm, rs.get(s_store), "get");
    node = cs_as_node(vm, rs.get(s_node));
    if (deleted >= 0 && node && cs_node_in_store(st, node))
        cs_unlink(vm, st, node);
    st = cs_as_store(vm, rs.get(s_store), "get");
    cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
}

static void cs_clear_entries(VM &vm, List *st) {
    Value cur = st->items[CS_HEAD];
    uint32_t guard = 0;
    while (!v_is_none(cur)) {
        if (!cs_is_node_val(cur))
            pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt node");
        List *n = (List *)v_ptr(cur);
        Value nxt = n->items[ND_NEXT];
        if (!v_is_none(nxt) && !cs_is_node_val(nxt))
            pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt link");
        cs_set(vm, n, ND_PREV, VAL_NONE);
        cs_set(vm, n, ND_NEXT, VAL_NONE);
        cur = nxt;
        if (++guard > 0x3FFFFFFFu)
            break;
    }
    cs_set(vm, st, CS_HEAD, VAL_NONE);
    cs_set(vm, st, CS_TAIL, VAL_NONE);
    Value mapv = st->items[CS_MAP];
    if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
        dict_clear(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(mapv)));
    cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
}

static Value cs_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "new");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "cachestore: new() takes at most 2 arguments");
    int64_t maxsize = -1;
    if (nargs >= 1 && !v_is_none(ARG(0))) {
        if (ARG(0) == VAL_TRUE || ARG(0) == VAL_FALSE || !v_as_int64(vm, ARG(0), &maxsize))
            pyl_error(vm, EXC_TYPE, "cachestore: maxsize must be an int or None");
        if (maxsize < 0)
            maxsize = 0;
    }
    bool has_ttl = false;
    double ttl = 0.0;
    if (nargs >= 2 && !v_is_none(ARG(1))) {
        if (ARG(1) == VAL_TRUE || ARG(1) == VAL_FALSE || v_is_bigint(ARG(1)) ||
            !v_as_double_chk(vm, ARG(1), &ttl))
            pyl_error(vm, EXC_TYPE, "cachestore: ttl must be a number or None");
        if (!std::isfinite(ttl) || ttl < 0.0)
            pyl_error(vm, EXC_VALUE, "cachestore: ttl must be a non-negative finite number");
        has_ttl = true;
    }
    RootScope rs(vm);
    List *st = pyl_new_list_tmp(vm);
    auto s_st = rs.slot(v_ptrv(st));
    Dict *map = pyl_new_dict_tmp(vm);
    auto s_map = rs.slot(v_ptrv(map));
    auto s_magic = rs.slot(v_ptrv(pyl_str_c(vm, CS_MAGIC)));
    auto s_ttl = rs.slot(has_ttl ? pyl_float(vm, ttl) : VAL_NONE);
    auto s_max = rs.slot(pyl_int(vm, maxsize));
    auto s_zero = rs.slot(pyl_int(vm, 0));
    st = (List *)v_ptr(rs.get(s_st));
    list_push(vm, st, rs.get(s_map));
    list_push(vm, (List *)v_ptr(rs.get(s_st)), VAL_NONE);       // head
    list_push(vm, (List *)v_ptr(rs.get(s_st)), VAL_NONE);       // tail
    list_push(vm, (List *)v_ptr(rs.get(s_st)), rs.get(s_zero)); // hits
    list_push(vm, (List *)v_ptr(rs.get(s_st)), rs.get(s_zero)); // misses
    list_push(vm, (List *)v_ptr(rs.get(s_st)), rs.get(s_max));
    list_push(vm, (List *)v_ptr(rs.get(s_st)), rs.get(s_ttl));
    list_push(vm, (List *)v_ptr(rs.get(s_st)), rs.get(s_magic));
    list_push(vm, (List *)v_ptr(rs.get(s_st)), rs.get(s_zero)); // scan_pos
    list_push(vm, (List *)v_ptr(rs.get(s_st)), VAL_FALSE);      // busy
    return rs.get(s_st);
}

static Value cs_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "get");
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "cachestore: get() takes at least 2 arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "cachestore: get() takes at most 3 arguments");
    RootScope rs(vm);
    auto s_store = rs.slot(ARG(0));
    auto s_key = rs.slot(ARG(1));
    auto s_node = rs.slot(VAL_NONE);
    auto s_tmp = rs.slot(VAL_NONE);
    List *st = cs_as_store(vm, rs.get(s_store), "get");
    cs_check_idle(vm, st, "get");
    CsBusyGuard busy(vm, rs, s_store);
    bool refresh = false;
    if (nargs >= 3)
        refresh = pyl_truthy(vm, ARG(2));
    st = cs_as_store(vm, rs.get(s_store), "get");
    Value mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
    Value nodev;
    bool hit = dict_get(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(mapv)), rs.get(s_key), &nodev);
    st = cs_as_store(vm, rs.get(s_store), "get");
    if (!hit) {
        cs_inc(vm, rs, s_store, CS_MISSES);
        return cs_miss(vm);
    }
    rs.set(s_node, nodev);
    List *node = cs_as_node(vm, rs.get(s_node));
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
        if (node)
            cs_set(vm, node, ND_EXPIRE, nev);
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

static Value cs_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "put");
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "cachestore: put() takes at least 3 arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "cachestore: put() takes 3 arguments");
    RootScope rs(vm);
    auto s_store = rs.slot(ARG(0));
    auto s_key = rs.slot(ARG(1));
    auto s_val = rs.slot(ARG(2));
    auto s_node = rs.slot(VAL_NONE);
    auto s_tmp = rs.slot(VAL_NONE);
    List *st = cs_as_store(vm, rs.get(s_store), "put");
    cs_check_idle(vm, st, "put");
    CsBusyGuard busy(vm, rs, s_store);
    st = cs_as_store(vm, rs.get(s_store), "put");
    int64_t maxsize = cs_int_field(vm, ::pyl::root_arg<List>(vm, st), CS_MAXSIZE);
    if (maxsize == 0)
        return VAL_NONE;
    double ttl = 0.0;
    bool has_ttl = cs_ttl_of(vm, st, &ttl);
    Value mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
    Value existing;
    bool hit = dict_get(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(mapv)), rs.get(s_key), &existing);
    st = cs_as_store(vm, rs.get(s_store), "put");
    if (hit) {
        rs.set(s_node, existing);
        List *node = cs_as_node(vm, rs.get(s_node));
        if (!node)
            pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt node");
        cs_set(vm, node, ND_VAL, rs.get(s_val));
        cs_set(vm, node, ND_EXPIRE, pyl_float(vm, has_ttl ? cs_now() + ttl : -1.0));
        node = cs_as_node(vm, rs.get(s_node));
        st = cs_as_store(vm, rs.get(s_store), "put");
        if (node)
            cs_touch(vm, st, node);
        return VAL_NONE;
    }
    // 有界缓存：摘头淘汰至有空间
    uint32_t guard = 0;
    for (;;) {
        st = cs_as_store(vm, rs.get(s_store), "put");
        mapv = st->items[CS_MAP];
        if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
            pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
        Dict *map = (Dict *)v_ptr(mapv);
        if (maxsize < 0 || (int64_t)map->elive < maxsize)
            break;
        Value headv = st->items[CS_HEAD];
        if (!v_is_ptr(headv) || v_ptr(headv)->tt != T_LIST)
            break;
        rs.set(s_tmp, headv);
        List *victim = cs_as_node(vm, rs.get(s_tmp));
        if (!victim)
            break;
        Value vkey = victim->items[ND_KEY];
        Root<Value> lpkey(RootLocalTag{}, vm, vkey);
        // map 删除可能跑 key 的 __hash__/__eq__；先删 map，成功后再摘链。
        int deleted = cs_map_del_node(vm, rs, s_store, s_tmp, lpkey.get());
        if (deleted < 0)
            break;
        st = cs_as_store(vm, rs.get(s_store), "put");
        victim = cs_as_node(vm, rs.get(s_tmp));
        if (victim && cs_node_in_store(st, victim))
            cs_unlink(vm, st, victim);
        st = cs_as_store(vm, rs.get(s_store), "put");
        cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
        if (st->items[CS_HEAD] == rs.get(s_tmp)) // 头部未推进（篡改链/删除未生效）：退出防死转
            break;
        if (++guard > 0x3FFFFFFFu)
            break;
    }
    // 建节点并挂尾
    List *node = pyl_new_list_tmp(vm);
    [[maybe_unused]] Root<Value> pnode(vm, v_ptrv(node)); // R5：dict_set 的 key 回调可重入/搬迁
    rs.set(s_node, v_ptrv(node));
    for (int i = 0; i < ND_NFIELDS; i++)
        list_push(vm, (List *)v_ptr(rs.get(s_node)), VAL_NONE);
    List *nd = (List *)v_ptr(rs.get(s_node));
    cs_set(vm, nd, ND_KEY, rs.get(s_key));
    cs_set(vm, nd, ND_VAL, rs.get(s_val));
    cs_set(vm, nd, ND_EXPIRE, pyl_float(vm, has_ttl ? cs_now() + ttl : -1.0));
    cs_set(vm, nd, ND_PREV, VAL_NONE);
    cs_set(vm, nd, ND_NEXT, VAL_NONE);
    st = cs_as_store(vm, rs.get(s_store), "put");
    nd = cs_as_node(vm, rs.get(s_node));
    if (!nd)
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt node");
    // 先完成可能回调/抛错的 map 插入，再挂链。dict_set 成功后挂链只做立即数写；
    // 失败时节点未入链表，随根槽释放即可，不会留下“链表有、map 无”的孤儿。
    mapv = st->items[CS_MAP];
    if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
        dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(mapv)), rs.get(s_key), rs.get(s_node));
    st = cs_as_store(vm, rs.get(s_store), "put");
    nd = cs_as_node(vm, rs.get(s_node));
    if (!nd)
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt node");
    cs_link_tail(vm, st, nd);
    st = cs_as_store(vm, rs.get(s_store), "put");
    cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
    return VAL_NONE;
}

static Value cs_evict(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "evict");
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "cachestore: evict() takes at least 2 arguments");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "cachestore: evict() takes 2 arguments");
    RootScope rs(vm);
    auto s_store = rs.slot(ARG(0));
    auto s_key = rs.slot(ARG(1));
    auto s_node = rs.slot(VAL_NONE);
    List *st = cs_as_store(vm, rs.get(s_store), "evict");
    cs_check_idle(vm, st, "evict");
    CsBusyGuard busy(vm, rs, s_store);
    st = cs_as_store(vm, rs.get(s_store), "evict");
    Value mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
    Value nodev;
    bool hit = dict_get(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(mapv)), rs.get(s_key), &nodev);
    st = cs_as_store(vm, rs.get(s_store), "evict");
    if (!hit)
        return VAL_FALSE;
    rs.set(s_node, nodev);
    List *node = cs_as_node(vm, rs.get(s_node));
    if (!node)
        return VAL_FALSE;
    // 先删 map，再摘链（同 cs_drop_node）。
    int deleted = cs_map_del_node(vm, rs, s_store, s_node, rs.get(s_key));
    st = cs_as_store(vm, rs.get(s_store), "evict");
    node = cs_as_node(vm, rs.get(s_node));
    if (deleted >= 0 && node && cs_node_in_store(st, node))
        cs_unlink(vm, st, node);
    st = cs_as_store(vm, rs.get(s_store), "evict");
    cs_set(vm, st, CS_SCAN, pyl_int(vm, 0));
    return deleted == 1 ? VAL_TRUE : VAL_FALSE;
}

static Value cs_evict_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "evict_all");
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "cachestore: evict_all() takes 1 argument");
    RootScope rs(vm);
    auto s_store = rs.slot(ARG(0));
    List *st = cs_as_store(vm, rs.get(s_store), "evict_all");
    cs_check_idle(vm, st, "evict_all");
    CsBusyGuard busy(vm, rs, s_store);
    st = cs_as_store(vm, rs.get(s_store), "evict_all");
    cs_clear_entries(vm, st);
    return VAL_NONE;
}

static Value cs_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "clear");
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "cachestore: clear() takes 1 argument");
    RootScope rs(vm);
    auto s_store = rs.slot(ARG(0));
    List *st = cs_as_store(vm, rs.get(s_store), "clear");
    cs_check_idle(vm, st, "clear");
    CsBusyGuard busy(vm, rs, s_store);
    st = cs_as_store(vm, rs.get(s_store), "clear");
    cs_clear_entries(vm, st);
    cs_set(vm, st, CS_HITS, pyl_int(vm, 0));
    cs_set(vm, st, CS_MISSES, pyl_int(vm, 0));
    return VAL_NONE;
}

static Value cs_purge_expired(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "purge_expired");
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "cachestore: purge_expired() takes at least 1 argument");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "cachestore: purge_expired() takes at most 2 arguments");
    int64_t limit = 64;
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &limit))
            pyl_error(vm, EXC_TYPE, "cachestore: purge_expired limit must be an int");
    }
    RootScope rs(vm);
    auto s_store = rs.slot(ARG(0));
    List *st = cs_as_store(vm, rs.get(s_store), "purge_expired");
    cs_check_idle(vm, st, "purge_expired");
    if (limit <= 0)
        return pyl_int(vm, 0);
    CsBusyGuard busy(vm, rs, s_store);
    st = cs_as_store(vm, rs.get(s_store), "purge_expired");
    Value mapv = st->items[CS_MAP];
    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
        pyl_error(vm, EXC_RUNTIME, "cachestore: corrupt store");
    int64_t pos = cs_int_field(vm, ::pyl::root_arg<List>(vm, st), CS_SCAN);
    if (pos < 0)
        pos = 0;
    Value *entries0 = (Value *)((Dict *)v_ptr(mapv))->entries;
    uint32_t esize0 = ((Dict *)v_ptr(mapv))->esize;
    uint32_t removed = 0;
    int64_t checked = 0;
    double now = cs_now();
    while (checked < limit) { // L20：limit 保持 64 位比较，不截断为 uint32_t
        st = cs_as_store(vm, rs.get(s_store), "purge_expired");
        mapv = st->items[CS_MAP];
        if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
            break;
        Dict *map = (Dict *)v_ptr(mapv);
        if (pos >= (int64_t)map->esize) {
            pos = 0;
            break;
        }
        Entry &e = map->entries[pos];
        if (e.k != VAL_UNDEF) {
            List *node = cs_as_node(vm, e.v);
            if (node) {
                double exp = cs_expire_of(vm, node);
                if (exp >= 0.0 && now >= exp) {
                    // 先按条目下标删 map（不回调），再摘链；dict_del_at 只改 map，st/node 仍有效。
                    dict_del_at(vm, ::pyl::root_arg(vm, map), (uint32_t)pos);
                    if (cs_node_in_store(st, node))
                        cs_unlink(vm, st, node);
                    removed++;
                    st = cs_as_store(vm, rs.get(s_store), "purge_expired");
                    mapv = st->items[CS_MAP];
                    if (!v_is_ptr(mapv) || v_ptr(mapv)->tt != T_DICT)
                        break;
                    map = (Dict *)v_ptr(mapv);
                    if ((Value *)map->entries != entries0 || map->esize != esize0) {
                        pos = 0; // rehash/压缩：游标失效归零并结束本轮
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
        Dict *map = (Dict *)v_ptr(mapv);
        if (pos < 0 || pos >= (int64_t)map->esize)
            pos = 0;
    } else {
        pos = 0;
    }
    cs_set(vm, st, CS_SCAN, pyl_int(vm, pos));
    return pyl_int(vm, (int64_t)removed);
}

static Value cs_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    cs_no_kw(vm, kw, "info");
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "cachestore: info() takes 1 argument");
    List *st = cs_as_store(vm, ARG(0), "info");
    int64_t hits = cs_int_field(vm, ::pyl::root_arg<List>(vm, st), CS_HITS);
    int64_t misses = cs_int_field(vm, ::pyl::root_arg<List>(vm, st), CS_MISSES);
    int64_t maxsize = cs_int_field(vm, ::pyl::root_arg<List>(vm, st), CS_MAXSIZE);
    int64_t currsize = 0;
    Value mapv = st->items[CS_MAP];
    if (v_is_ptr(mapv) && v_ptr(mapv)->tt == T_DICT)
        currsize = (int64_t)((Dict *)v_ptr(mapv))->elive;
    RootScope rs(vm);
    auto s0 = rs.slot(pyl_int(vm, hits));
    auto s1 = rs.slot(pyl_int(vm, misses));
    auto s2 = rs.slot(pyl_int(vm, maxsize));
    auto s3 = rs.slot(pyl_int(vm, currsize));
    Value arr[4] = {rs.get(s0), rs.get(s1), rs.get(s2), rs.get(s3)};
    return v_ptrv(pyl_new_tuple(vm, arr, 4));
}

static void cs_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}

} // namespace

void rt_register_cachestore_core(VM &vm) {
    Module *m = (Module *)v_ptr(native_register_module(vm, "_cachestore"));
    cs_mod_fn(vm, m, "new", cs_new);
    cs_mod_fn(vm, m, "get", cs_get);
    cs_mod_fn(vm, m, "put", cs_put);
    cs_mod_fn(vm, m, "evict", cs_evict);
    cs_mod_fn(vm, m, "evict_all", cs_evict_all);
    cs_mod_fn(vm, m, "clear", cs_clear);
    cs_mod_fn(vm, m, "purge_expired", cs_purge_expired);
    cs_mod_fn(vm, m, "info", cs_info);
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MISS"), v_ptrv(pyl_rstr(vm, RID_CS_MISS)));
}

} // namespace pyl
