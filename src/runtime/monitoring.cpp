// monitoring.cpp — Python 3.15 风格调试体系：sys.monitoring 事件层、Frame/Code 对象、
// sys._getframe/_current_frames 与 sys.settrace/setprofile 兼容桥（调试体系轮，2026-12-04）。
//
// 设计要点（与 docs/调试体系实施计划.md §3 对应）：
// - MonitorState（GC 对象 T_MONITOR）懒建于 vm.mon，全部脚本引用经 traverse 挂根。
// - Proto 侧只有 ProtoMon*（懒分配）——未启用监控的代码零额外开销。
// - 事件只在指令边界/异常落点分发；分发前回调异常按 CPython 语义传播（unwind 事件除外，
//   见 mon_dispatch 的 prop 参数——落点重入会无限递归，改为吞掉并保留原异常，文档记偏差）。
// - 回调期间按 tool 置 in_cb 位防同 tool 递归；另用 suppress 位屏蔽构造 Code/Frame 时的
//   内部脚本执行（code 类是 prelude 里的脚本类）。

#include "../pyl.h"
#include <cstdio>
#include <cstring>

namespace pyl {

// ---------------- 通用小工具 ----------------
static inline Value ptr_key(VM &vm, const void *p) { return pyl_int(vm, (int64_t)(uintptr_t)p); }
static inline FrameObj *as_frame(Value v) {
    return (v_is_ptr(v) && v_ptr(v)->tt == T_FRAME) ? (FrameObj *)v_ptr(v) : nullptr;
}
static inline Proto *code_proto(Value v) {
    if (!v_is_ptr(v) || v_ptr(v)->tt != T_INSTANCE)
        return nullptr;
    Value pl = inst_payload((Instance *)v_ptr(v));
    if (!v_is_ptr(pl) || v_ptr(pl)->tt != T_PROTO)
        return nullptr;
    return (Proto *)v_ptr(pl);
}
static inline bool str_is(const Str *s, const char *c) {
    return s && s->len == (uint32_t)strlen(c) && memcmp(s->data, c, s->len) == 0;
}
static const char *ev_name(int ev) {
    static const char *N[MON_EV_COUNT] = {"PY_START",
                                          "PY_RESUME",
                                          "PY_RETURN",
                                          "PY_YIELD",
                                          "CALL",
                                          "LINE",
                                          "INSTRUCTION",
                                          "JUMP",
                                          "BRANCH_LEFT",
                                          "BRANCH_RIGHT",
                                          "STOP_ITERATION",
                                          "RAISE",
                                          "EXCEPTION_HANDLED",
                                          "PY_UNWIND",
                                          "PY_THROW",
                                          "RERAISE",
                                          "C_RETURN",
                                          "C_RAISE",
                                          "BRANCH"};
    return (ev >= 0 && ev < MON_EV_COUNT) ? N[ev] : "?";
}
// 事件是否带"位置"语义（DISABLE 按 offset 位图）；其余（PY_* / PY_UNWIND / PY_THROW）整 code 禁用。
static bool ev_local(int ev) {
    switch ((MonEvent)ev) {
    case MEV_CALL:
    case MEV_LINE:
    case MEV_INSTRUCTION:
    case MEV_JUMP:
    case MEV_BRANCH_LEFT:
    case MEV_BRANCH_RIGHT:
    case MEV_RAISE:
    case MEV_EXCEPTION_HANDLED:
    case MEV_STOP_ITERATION:
    case MEV_C_RETURN:
    case MEV_C_RAISE:
        return true;
    default:
        return false;
    }
}

static Instance *new_singleton(VM &vm) {
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = vm.object_type;
    in->attrs = nullptr;
    in->attrs_version = 0;
    return in;
}

MonitorState *mon_state(VM &vm) {
    if (vm.mon)
        return vm.mon;
    MonitorState *m = (MonitorState *)gc_alloc(vm, T_MONITOR, sizeof(MonitorState));
    memset((char *)m + sizeof(GCObject), 0, sizeof(MonitorState) - sizeof(GCObject));
    for (int t = 0; t < MON_TOOL_COUNT; t++) {
        m->names[t] = VAL_NONE;
        for (int e = 0; e < MON_EV_COUNT; e++)
            m->cbs[t][e] = VAL_NONE;
    }
    m->missing = VAL_NONE;
    m->disable = VAL_NONE;
    m->trace_cb = VAL_NONE;
    m->profile_cb = VAL_NONE;
    m->frame_cache = pyl_new_dict(vm);
    m->code_cache = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->frame_cache)); // 清扫期 MonitorState 为 OLD、缓存字典可为幼年
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->code_cache));
    vm.mon = m;
    vm.mon_active = 0;
    vm.mon_frames = 0;
    vm.mon_any = 0;
    return m;
}

void mon_destroy(VM &vm) {
    vm.mon = nullptr;
    vm.mon_active = 0;
    vm.mon_frames = 0;
    vm.mon_any = 0;
}

// ---------------- ProtoMon（本地事件/禁用位） ----------------
static ProtoMon *pm_of(VM &vm, Proto *p, bool create) {
    if (p->mon_data)
        return (ProtoMon *)p->mon_data;
    if (!create)
        return nullptr;
    ProtoMon *pm = (ProtoMon *)gc_block_alloc(vm, sizeof(ProtoMon));
    if (!pm)
        return nullptr;
    memset(pm, 0, sizeof(ProtoMon));
    pm->ncode = p->ncode;
    p->mon_data = pm;
    return pm;
}
// Proto 死亡/销毁：归还 ProtoMon 与 DISABLE 位图（块分配器）
static inline uint32_t pm_bytes(uint32_t ncode) {
    return (uint32_t)MON_TOOL_COUNT * MON_EV_COUNT * ((ncode + 7u) / 8u);
}
void mon_proto_free(VM &vm, Proto *p) {
    if (!p || !p->mon_data)
        return;
    ProtoMon *pm = (ProtoMon *)p->mon_data;
    if (pm->dis)
        gc_block_free(vm, pm->dis, pm_bytes(pm->ncode));
    gc_block_free(vm, pm, sizeof(ProtoMon));
    p->mon_data = nullptr;
}
static bool pm_disabled(VM &vm, ProtoMon *pm, int tool, int ev, uint32_t off) {
    if (pm->dis_code[tool] & mon_bit((MonEvent)ev))
        return true;
    if (!pm->dis)
        return false;
    uint32_t bits = (pm->ncode + 7u) / 8u;
    uint32_t base = ((uint32_t)tool * MON_EV_COUNT + (uint32_t)ev) * bits;
    uint32_t idx = base + (off >> 3);
    if (off >= pm->ncode || idx >= pm_bytes(pm->ncode))
        return false;
    return (pm->dis[idx] >> (off & 7)) & 1u;
}
static void pm_disable(VM &vm, ProtoMon *pm, int tool, int ev, uint32_t off) {
    if (!ev_local(ev)) {
        pm->dis_code[tool] |= mon_bit((MonEvent)ev);
        return;
    }
    if (off >= pm->ncode)
        return;
    if (!pm->dis) {
        uint32_t n = pm_bytes(pm->ncode);
        pm->dis = (uint8_t *)gc_block_alloc(vm, n);
        if (!pm->dis)
            return;
        memset(pm->dis, 0, n);
    }
    uint32_t bits = (pm->ncode + 7u) / 8u;
    uint32_t idx = ((uint32_t)tool * MON_EV_COUNT + (uint32_t)ev) * bits + (off >> 3);
    pm->dis[idx] |= (uint8_t)(1u << (off & 7));
}

// tool 对该 code 的某事件是否启用（全局掩码 ∪ 局部掩码，且未 DISABLE）
static bool tool_enabled(VM &vm, MonitorState *m, int tool, int ev, Proto *p, uint32_t off) {
    uint32_t bit = mon_bit((MonEvent)ev);
    ProtoMon *pm = pm_of(vm, p, false);
    bool on = (m->events[tool] & bit) || (pm && (pm->local[tool] & bit));
    if (!on)
        return false;
    if (pm && pm_disabled(vm, pm, tool, ev, off))
        return false;
    return true;
}

// ---------------- Code / Frame 对象 ----------------
Value mon_code_for(VM &vm, Proto *p) {
    if (!p)
        return VAL_NONE;
    MonitorState *m = mon_state(vm);
    Value k = ptr_key(vm, p);
    Root<Value> lpk(RootLocalTag{}, vm, k); // code 构造可跑 prelude 脚本/GC：T_INT64 键须跨重入保活并更新
    Value cv;
    if (dict_get(vm, ::pyl::root_arg(vm, m->code_cache), lpk.get(), &cv)) {
        if (code_proto(cv) == p)
            return cv; // 地址复用校验：payload 指向同一 Proto 才算命中
    }
    cv = pyl_code_from_proto(vm, p);
    dict_set(vm, ::pyl::root_arg(vm, m->code_cache), lpk.get(), cv);
    return cv;
}

static Value frame_globals(VM &vm, Frame *ci) {
    if (!ci->func)
        return VAL_NONE;
    Value fv = *ci->func;
    if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION))
        return VAL_NONE;
    Function *fn = (Function *)v_ptr(fv);
    if (fn->nupvals > 0 && fn->upvals[0])
        return *fn->upvals[0]->slot;
    return VAL_NONE;
}

static void frame_sync_raw(VM &vm, FrameObj *f) {
    Frame *ci = f->ci;
    if (!ci || !f->proto || !f->proto->code)
        return;
    uint32_t i = 0;
    if (ci->saved_pc && ci->saved_pc > f->proto->code)
        i = (uint32_t)(ci->saved_pc - f->proto->code) - 1;
    if (i >= f->proto->ncode)
        i = f->proto->ncode ? f->proto->ncode - 1 : 0;
    f->lasti = i;
    f->lineno = f->proto->lines ? f->proto->lines[i] : 0;
}
static bool mon_co_alive(VM &vm, uintptr_t p);
static bool frame_still_live(VM &vm, FrameObj *f);
static void frame_sync(VM &vm, FrameObj *f) {
    if (frame_still_live(vm, f))
        frame_sync_raw(vm, f);
}

static void frame_init(VM &vm, FrameObj *f, Coroutine *owner, Frame *ci) {
    memset((char *)f + sizeof(GCObject), 0, sizeof(FrameObj) - sizeof(GCObject));
    f->ci = ci;
    f->co = (uintptr_t)owner;
    f->proto = ci->proto;
    f->func = ci->func ? *ci->func : VAL_NONE;
    f->globals = frame_globals(vm, ci);
    // 清扫期 FrameObj 以 OLD 出生：func/globals 可为幼年（Function/Dict），须登记 OLD→幼年边
    if (v_is_ptr(f->func))
        gc_barrier(vm, (GCObject *)f, f->func);
    if (v_is_ptr(f->globals))
        gc_barrier(vm, (GCObject *)f, f->globals);
    f->trace = VAL_NONE;
    f->code = VAL_NONE; // mon_code_for 抛错前不得以浮点零 0.0 占位（M35）
    f->trace_lines = 1;
    f->trace_opcodes = 0;
    f->dead = 0;
    frame_sync(vm, f);
}

static bool mon_co_alive(VM &vm, uintptr_t p) {
    if (!p)
        return false;
    if (p == (uintptr_t)&vm.main_co)
        return true;
    for (uint32_t i = 0; i < vm.gc.co_roots_n; i++)
        if ((uintptr_t)vm.gc.co_roots[i] == p)
            return true;
    return false;
}

// 帧对象存活复核：协程被回收后 FrameObj::ci 即悬垂（协程销毁不逐帧 mon_frame_pop）。
// 已不在 co_roots → 只能失效（ci 可能已释放，不得再 sync）；仍在但 CO_DEAD → 先快照再失效。
static bool frame_still_live(VM &vm, FrameObj *f) {
    if (!f || f->dead)
        return false;
    if (!f->co)
        return true;
    if (mon_co_alive(vm, f->co)) {
        Coroutine *co = (Coroutine *)f->co;
        if (co->status != CO_DEAD)
            return true;
        frame_sync_raw(vm, f);
    }
    f->dead = 1;
    f->ci = nullptr;
    f->proto = nullptr;
    f->co = 0;
    return false;
}

// 帧缓存清理：协程死亡/已失效的帧移出缓存（缓存超阈值时按批扫一遍；悬空 ci 不会被解引用——
// 协程若已不在 co_roots，直接按死亡失效，避免 UAF）。
static void mon_prune_dead_frames(VM &vm, MonitorState *m) {
    Dict *d = m->frame_cache;
    if (!d || d->elive <= 64)
        return;
    Value keys[64];
    int n = 0;
    for (uint32_t i = d->head; i < d->esize && n < 64; i++) {
        Value k = d->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        FrameObj *f = as_frame(d->entries[i].v);
        if (!f)
            continue;
        bool dead = f->dead != 0;
        if (!dead && f->co) {
            if (!mon_co_alive(vm, f->co)) {
                f->dead = 1;
                f->ci = nullptr;
                f->proto = nullptr;
                f->co = 0;
                dead = true;
            } else {
                Coroutine *co = (Coroutine *)f->co;
                if (co->status == CO_DEAD) {
                    frame_sync(vm, f);
                    f->dead = 1;
                    f->ci = nullptr;
                    f->proto = nullptr;
                    f->co = 0;
                    dead = true;
                }
            }
        }
        if (dead)
            keys[n++] = k;
    }
    for (int i = 0; i < n; i++)
        dict_del(vm, ::pyl::root_arg(vm, d), keys[i]); // nogc: 整数键、无用户代码、无分配
    if (n) {
        vm.mon_frames = d->elive ? 1 : 0; // nopin: 上句 dict_del 仅整数键（无用户代码/无分配）
        vm.mon_any = (vm.mon_active || vm.mon_frames) ? 1 : 0;
    }
}

Value mon_frame_for(VM &vm, Frame *ci, Coroutine *owner) {
    Coroutine *co = owner ? owner : vm.co;
    if (!ci || !co || ci == frame_stack_base(co->fs) || !ci->proto)
        return VAL_NONE;
    if (ci_mon_id(ci) == 0) {
        uint32_t nid = (++vm.mon_next_id) & 0x3FFFFFFFu;
        if (!nid)
            nid = (++vm.mon_next_id) & 0x3FFFFFFFu;
        // 懒分配：保留 started(bit31) 与 CI_INIT_RET(bit30) 位
        ci->mon_id = (ci->mon_id & (0x80000000u | CI_INIT_RET_BIT)) | nid;
    }
    MonitorState *m = mon_state(vm);
    mon_prune_dead_frames(vm, m);
    Value k = pyl_int(vm, (int64_t)ci_mon_id(ci));
    Value fv;
    if (dict_get(vm, ::pyl::root_arg(vm, m->frame_cache), k, &fv))
        return fv;
    FrameObj *f = (FrameObj *)gc_alloc(vm, T_FRAME, sizeof(FrameObj));
    frame_init(vm, f, co, ci);
    fv = v_ptrv(f);
    Root<Value> lpf(RootLocalTag{}, vm, fv); // mon_code_for 可重入/GC：帧须跨构造保活（返回亦用根槽真相）
    // code 对象构造可能跑 prelude 脚本（code 类 __init__）：先入缓存（防重复），再建 code
    dict_set(vm, ::pyl::root_arg(vm, m->frame_cache), k, lpf.get());
    vm.mon_frames = 1;
    vm.mon_any = 1;
    Value code;
    // 内部构造窗口：mon_code_for 期间禁止监控回调重入删改 frame_cache（经 _getframe/f_back 进入时亦然）。
    uint32_t cb0 = m->in_cb_mask;
    m->in_cb_mask = cb0 | 0x80000000u;
    try {
        code = mon_code_for(vm, ci->proto);
        m->in_cb_mask = cb0;
    } catch (...) {
        m->in_cb_mask = cb0;
        // mon_code_for 可重入/抛错：回滚缓存项并复位计数，避免遗留坏帧（M35）
        Value cur;
        if (dict_get(vm, ::pyl::root_arg(vm, m->frame_cache), k, &cur) && cur == lpf.get())
            dict_del_int_no_rehash(vm, ::pyl::root_arg(vm, m->frame_cache), (int64_t)ci_mon_id(ci));
        if (m->frame_cache->elive == 0) {
            vm.mon_frames = 0;
            vm.mon_any = vm.mon_active ? 1 : 0;
        }
        throw;
    }
    Root<Value> lpcode(RootLocalTag{}, vm, code);
    Value cur;
    FrameObj *f2 = nullptr;
    if (dict_get(vm, ::pyl::root_arg(vm, m->frame_cache), k, &cur))
        f2 = as_frame(cur);
    if (f2 == f) { // 缓存项仍指原帧才回填（回调可删改缓存）
        f->code = lpcode.get();
        gc_barrier(vm, (GCObject *)f, lpcode.get());
    }
    return lpf.get();
}

Value mon_frame_at_depth(VM &vm, int64_t depth) {
    Coroutine *co = vm.co;
    Frame *ci = co->ci;
    while (depth-- > 0 && ci) {
        if (ci->prev && ci->prev != frame_stack_base(co->fs)) {
            ci = ci->prev;
        } else if (co->prev && co->prev->ci && co->prev->ci != frame_stack_base(co->prev->fs)) {
            co = co->prev;
            ci = co->ci;
        } else {
            ci = nullptr;
        }
    }
    if (!ci || ci == frame_stack_base(co->fs))
        return VAL_NONE;
    return mon_frame_for(vm, ci, co);
}

void mon_frame_pop(VM &vm, Frame *ci) {
    MonitorState *m = vm.mon;
    if (!m || !m->frame_cache || !ci || ci_mon_id(ci) == 0)
        return;
    Value k = pyl_int(vm, (int64_t)ci_mon_id(ci));
    Value fv;
    if (!dict_get(vm, ::pyl::root_arg(vm, m->frame_cache), k, &fv))
        return;
    FrameObj *f = as_frame(fv);
    if (f) {
        frame_sync(vm, f); // 保留最终行号快照
        f->dead = 1;
        f->ci = nullptr;
        f->co = 0;
        f->proto = nullptr;
    }
    dict_del(vm, ::pyl::root_arg(vm, m->frame_cache), k);
    if (m->frame_cache->elive == 0) {
        vm.mon_frames = 0;
        vm.mon_any = vm.mon_active;
    }
}

// 协程回收（GC sweep 回调）专用：失效帧缓存项但不做删除后整理——dict_del 的墓碑守护
// 可能 rehash 分配，OOM 异常会打断 sweep_young/gc_sweep_step，留下 in_minor=1 与
// 半链状态。墓碑保留到后续正常插入/删除时再整理。
void mon_frame_pop_dead(VM &vm, Frame *ci) {
    MonitorState *m = vm.mon;
    if (!m || !m->frame_cache || !ci || ci_mon_id(ci) == 0)
        return;
    Value k = pyl_int(vm, (int64_t)ci_mon_id(ci));
    Value fv;
    if (!dict_get(vm, ::pyl::root_arg(vm, m->frame_cache), k, &fv))
        return;
    FrameObj *f = as_frame(fv);
    if (f) {
        frame_sync(vm, f); // 保留最终行号快照
        f->dead = 1;
        f->ci = nullptr;
        f->co = 0;
        f->proto = nullptr;
    }
    dict_del_int_no_rehash(vm, ::pyl::root_arg(vm, m->frame_cache), (int64_t)ci_mon_id(ci));
    if (m->frame_cache->elive == 0) {
        vm.mon_frames = 0;
        vm.mon_any = vm.mon_active;
    }
}

// f_locals：按当前指令偏移从局部变量调试信息重建快照字典（同一名字取覆盖当前偏移的最后一条）
static Value frame_locals(VM &vm, FrameObj *f) {
    if (!frame_still_live(vm, f) || !f->ci || !f->proto)
        return v_ptrv(pyl_new_dict(vm));
    Proto *p = f->proto;
    // 模块帧：CPython 的 f_locals 就是 globals 字典
    if (p->name && str_is(p->name, "<module>") && v_is_ptr(f->globals) && v_ptr(f->globals)->tt == T_DICT)
        return f->globals;
    Dict *d = pyl_new_dict(vm);
    // nogc: d 未被根化，但本函数只在 dict_set（无用户代码、无 safepoint）间持有它
    if (!p->varnames || !p->localvars) { // 旧 .plc / --strip：退化为仅形参
        for (uint32_t i = 0; i < p->nparam_names && i < p->maxstack; i++) {
            Value v = f->ci->base[i];
            if (v != VAL_UNDEF)
                dict_set_str_internal(vm, ::pyl::root_arg(vm, d), p->param_names[i], v);
        }
        return v_ptrv(d);
    }
    uint32_t off = f->lasti;
    for (uint32_t i = 0; i < p->nlocalvars; i++) {
        const ProtoLocalVar &lv = p->localvars[i];
        if (lv.name >= p->nvarnames)
            continue;
        if (off < lv.start || off >= lv.end)
            continue;
        if (lv.reg >= p->maxstack)
            continue;
        Value v = f->ci->base[lv.reg];
        if (v == VAL_UNDEF)
            continue;
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), p->varnames[lv.name], v);
    }
    return v_ptrv(d);
}

bool mon_frame_getattr(VM &vm, FrameObj *f, Str *name, Value *out) {
    if (!f)
        return false;
    frame_still_live(vm, f); // 协程已回收：清 ci/proto，后续分支按 dead 处理
    if (str_is(name, "f_lineno")) {
        if (!f->dead)
            frame_sync(vm, f);
        *out = pyl_int(vm, (int64_t)f->lineno);
        return true;
    }
    if (str_is(name, "f_lasti")) {
        if (!f->dead)
            frame_sync(vm, f);
        *out = pyl_int(vm, (int64_t)f->lasti);
        return true;
    }
    if (str_is(name, "f_trace")) {
        *out = f->trace;
        return true;
    }
    if (str_is(name, "f_trace_lines")) {
        *out = f->trace_lines ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (str_is(name, "f_trace_opcodes")) {
        *out = f->trace_opcodes ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (f->dead) {
        pyl_error(vm, EXC_RUNTIME, "frame is no longer executing (cannot access %s)", name->data);
    }
    if (str_is(name, "f_code")) {
        *out = f->code;
        return true;
    }
    if (str_is(name, "f_globals")) {
        *out = f->globals;
        return true;
    }
    if (str_is(name, "f_builtins")) {
        *out = v_ptrv(pyl_new_mappingproxy(vm, vm.builtins));
        return true;
    }
    if (str_is(name, "f_locals")) { // 快照按当前偏移重建：先同步 lasti
        if (!f->dead)
            frame_sync(vm, f);
        *out = frame_locals(vm, f);
        return true;
    }
    if (str_is(name, "f_back")) {
        if (!mon_co_alive(vm, f->co)) {
            *out = VAL_NONE;
            return true;
        }
        Coroutine *co = (Coroutine *)f->co;
        Frame *prev = f->ci ? f->ci->prev : nullptr;
        if (prev && co && prev != frame_stack_base(co->fs)) {
            *out = mon_frame_for(vm, prev, co);
            return true;
        }
        if (co && co->prev && mon_co_alive(vm, (uintptr_t)co->prev) && co->prev->ci &&
            co->prev->ci != frame_stack_base(co->prev->fs)) {
            *out = mon_frame_for(vm, co->prev->ci, co->prev);
            return true;
        }
        *out = VAL_NONE;
        return true;
    }
    return false;
}

bool mon_frame_setattr(VM &vm, FrameObj *f, Str *name, Value v) {
    if (str_is(name, "f_trace")) {
        f->trace = v;
        gc_barrier(vm, (GCObject *)f, v);
        return true;
    }
    if (str_is(name, "f_trace_lines")) {
        f->trace_lines = pyl_truthy(vm, v) ? 1 : 0;
        return true;
    }
    if (str_is(name, "f_trace_opcodes")) {
        f->trace_opcodes = pyl_truthy(vm, v) ? 1 : 0;
        return true;
    }
    return false;
}

Str *mon_frame_repr(VM &vm, FrameObj *f) {
    if (!f)
        return pyl_str_new(vm, "?", 1, false);
    frame_still_live(vm, f);
    uint32_t line = f->lineno;
    if (!f->dead)
        frame_sync(vm, f), line = f->lineno;
    const char *file = "?";
    const char *code = "?";
    if (f->proto) {
        if (f->proto->source)
            file = f->proto->source->data;
        if (f->proto->name)
            code = f->proto->name->data;
    }
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "<frame at 0x%llx, file '%s', line %u, code %s>",
                     (unsigned long long)(uintptr_t)f, file, line, code);
    // snprintf 返回"期望长度"：路径 + 名字超 320 时 n 会大于缓冲，直接当长度会越界读
    uint32_t len = n <= 0 ? 0u : ((size_t)n < sizeof(buf) ? (uint32_t)n : (uint32_t)sizeof(buf) - 1);
    return pyl_str_new(vm, buf, len, false);
}

// ---------------- 事件分发 ----------------
// 分发一次事件。second 是 CPython 的第二实参（offset 或行号），extra/nextra 为附加实参。
// prop=true：回调异常按正常异常传播（指令边界）；false：吞掉并保留原异常（unwind 落点）。
// 返回 true 表示执行过至少一个回调（调用方须重载 ci/base/proto）。
static bool mon_dispatch(VM &vm, MonEvent ev, Proto *p, Frame *ci, Value second, const Value *extra, int nextra,
                         uint32_t off, bool prop) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return false;
    if (m->in_cb_mask & 0x80000000u)
        return false; // 内部构造窗口
    if (!prop && (vm.reentry_depth >= PYL_MAX_REENTRY_DEPTH || pyl_c_stack_over_budget(vm)))
        return false; // 非传播路径（unwind/C_RETURN 等）超深时静默跳过，避免覆盖原异常
    ReentryGuard reentry_guard(vm, "mon_dispatch");
    bool ran = false;
    Value codev = VAL_NONE;
    Root<Value> lp_code(RootLocalTag{}, vm, codev);
    Root<Value> lp_sec(RootLocalTag{}, vm, second);
    int nx = nextra < 4 ? nextra : 4;
    Value e0 = nx > 0 ? extra[0] : VAL_NONE;
    Value e1 = nx > 1 ? extra[1] : VAL_NONE;
    Value e2 = nx > 2 ? extra[2] : VAL_NONE;
    Value e3 = nx > 3 ? extra[3] : VAL_NONE;
    Root<Value> lp_e0(RootLocalTag{}, vm, e0), lp_e1(RootLocalTag{}, vm, e1), lp_e2(RootLocalTag{}, vm, e2),
        lp_e3(RootLocalTag{}, vm, e3);
    struct MonMaskGuard {
        MonitorState *m = nullptr;
        uint32_t bits = 0;
        ~MonMaskGuard() {
            if (m)
                m->in_cb_mask &= ~bits;
        }
    };
    bool code_ready = false;
    for (int t = 0; t < MON_TOOL_COUNT; t++) {
        if (!tool_enabled(vm, m, t, (int)ev, p, off))
            continue;
        if (m->in_cb_mask & (1u << t))
            continue;
        bool is_trace = (t == 3), is_prof = (t == 4);
        if (!is_trace && !is_prof) {
            if (!v_is_ptr(m->cbs[t][ev]))
                continue;
        } else {
            Value cb = is_trace ? m->trace_cb : m->profile_cb;
            if (!v_is_ptr(cb))
                continue;
            // 跟踪桥只处理自己的事件集合
            if (is_trace && !(ev == MEV_PY_START || ev == MEV_PY_RESUME || ev == MEV_LINE || ev == MEV_PY_RETURN ||
                              ev == MEV_PY_YIELD || ev == MEV_RAISE || ev == MEV_INSTRUCTION))
                continue;
            if (is_prof && !(ev == MEV_CALL || ev == MEV_PY_START || ev == MEV_PY_RETURN || ev == MEV_C_RETURN ||
                             ev == MEV_C_RAISE))
                continue;
        }
        if (!code_ready) {
            MonMaskGuard mg{m, 0x80000000u};
            m->in_cb_mask |= 0x80000000u;
            codev = mon_code_for(vm, p);
            code_ready = true;
        }
        Value args[6];
        int n = 0;
        if (is_trace) {
            // sys.settrace：回调帧来自帧缓存；PY_START/PY_RESUME 的返回值成为 f_trace
            Value fv = VAL_NONE;
            {
                MonMaskGuard mg{m, 0x80000000u};
                m->in_cb_mask |= 0x80000000u;
                fv = mon_frame_for(vm, ci);
            }
            FrameObj *fr = as_frame(fv);
            Value evname = VAL_NONE;
            Value arg = VAL_NONE;
            switch (ev) {
            case MEV_PY_START:
            case MEV_PY_RESUME:
                evname = v_ptrv(pyl_str_c(vm, "call"));
                break;
            case MEV_LINE:
                if (!fr || !fr->trace_lines)
                    continue;
                evname = v_ptrv(pyl_str_c(vm, "line"));
                break;
            case MEV_PY_RETURN:
            case MEV_PY_YIELD:
                evname = v_ptrv(pyl_str_c(vm, "return"));
                arg = nx > 0 ? e0 : VAL_NONE;
                break;
            case MEV_RAISE: {
                evname = v_ptrv(pyl_str_c(vm, "exception"));
                // CPython settrace 的 exception 实参 = (type, value, traceback)；本 VM 无 traceback 对象
                Value evv = nx > 0 ? e0 : vm.err;
                Value tup[3] = {pyl_type_of(vm, evv), evv, VAL_NONE};
                arg = v_ptrv(pyl_new_tuple(vm, tup, 3));
                break;
            }
            case MEV_INSTRUCTION:
                if (!fr || !fr->trace_opcodes)
                    continue;
                evname = v_ptrv(pyl_str_c(vm, "opcode"));
                break;
            default:
                continue;
            }
            // 行/返回/异常/opcode 用帧自身的 f_trace；call 用全局 trace 回调
            Value fn = m->trace_cb;
            if (ev != MEV_PY_START && ev != MEV_PY_RESUME) {
                if (!fr || !v_is_ptr(fr->trace))
                    continue;
                fn = fr->trace;
            }
            args[0] = fv;
            args[1] = evname;
            args[2] = arg;
            n = 3;
            Value out = VAL_NONE;
            int rc = 0;
            {
                MonMaskGuard mg{m, 0x80000000u | (1u << t)};
                m->in_cb_mask |= 0x80000000u | (1u << t);
                rc = pyl_pcall(vm, fn, args, n, &out);
            }
            if (rc) {
                if (prop)
                    pyl_throw(vm, out);
                continue;
            }
            if ((ev == MEV_PY_START || ev == MEV_PY_RESUME) && fr && v_is_ptr(out)) {
                fr->trace = out;
                gc_barrier(vm, (GCObject *)fr, out);
            }
            ran = true;
            continue;
        }
        if (is_prof) {
            Value fv = VAL_NONE;
            {
                MonMaskGuard mg{m, 0x80000000u};
                m->in_cb_mask |= 0x80000000u;
                fv = mon_frame_for(vm, ci);
            }
            Value evname = VAL_NONE;
            Value arg = VAL_NONE;
            if (ev == MEV_PY_START || ev == MEV_PY_RESUME) {
                evname = v_ptrv(pyl_str_c(vm, "call"));
            } else if (ev == MEV_CALL) {
                // 3.15 profile：CALL→c_call 仅对 native 可调用（PyCFunction/方法描述符；Python 函数由 PY_START 报
                // call）
                Value callable = nx > 0 ? e0 : VAL_NONE;
                bool native = v_is_ptr(callable) &&
                              (v_ptr(callable)->tt == T_NATIVE ||
                               (v_ptr(callable)->tt == T_BOUND && v_is_ptr(((Bound *)v_ptr(callable))->func) &&
                                v_ptr(((Bound *)v_ptr(callable))->func)->tt == T_NATIVE));
                if (!native)
                    continue;
                evname = v_ptrv(pyl_str_c(vm, "c_call"));
                arg = callable;
            } else if (ev == MEV_PY_RETURN) {
                evname = v_ptrv(pyl_str_c(vm, "return"));
                arg = nx > 0 ? e0 : VAL_NONE;
            } else if (ev == MEV_C_RETURN) {
                evname = v_ptrv(pyl_str_c(vm, "c_return"));
                arg = nx > 0 ? e0 : VAL_NONE;
            } else {
                evname = v_ptrv(pyl_str_c(vm, "c_exception"));
                arg = nx > 0 ? e0 : VAL_NONE;
            }
            args[0] = fv;
            args[1] = evname;
            args[2] = arg;
            n = 3;
            Value out = VAL_NONE;
            int rc = 0;
            {
                MonMaskGuard mg{m, 0x80000000u | (1u << t)};
                m->in_cb_mask |= 0x80000000u | (1u << t);
                rc = pyl_pcall(vm, m->profile_cb, args, n, &out);
            }
            if (rc) {
                if (prop)
                    pyl_throw(vm, out);
                continue;
            }
            ran = true;
            continue;
        }
        // 普通 tool
        args[0] = codev;
        args[1] = second;
        if (nx > 0)
            args[2] = e0;
        if (nx > 1)
            args[3] = e1;
        if (nx > 2)
            args[4] = e2;
        if (nx > 3)
            args[5] = e3;
        n = 2 + nx;
        Value out = VAL_NONE;
        int rc = 0;
        {
            MonMaskGuard mg{m, 0x80000000u | (1u << t)};
            m->in_cb_mask |= 0x80000000u | (1u << t);
            rc = pyl_pcall(vm, m->cbs[t][ev], args, n, &out);
        }
        if (rc) {
            if (prop)
                pyl_throw(vm, out);
            continue;
        }
        if (out == m->disable) {
            ProtoMon *pm = pm_of(vm, p, true);
            if (pm)
                pm_disable(vm, pm, t, (int)ev, off);
        }
        ran = true;
    }
    return ran;
}

bool mon_instruction_head(VM &vm, Proto *p, Frame *ci, uint32_t off) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return false;
    uint32_t active = m->active; // 事件位并集（全局 ∪ 所有 Proto 局部）：具体事件未启用时整段跳过
    bool ran = false;
    // PY_START：帧的首条指令（惰性——未启用监控的调用路径零写入）
    if (!ci_started(ci)) {
        ci_set_started(ci, true);
        ci->last_line = 0;
        if (active & (mon_bit(MEV_PY_START) | mon_bit(MEV_PY_RESUME))) {
            mon_py_start(vm, ci, false);
            ran = true;
            // 回调可动态开启 LINE/INSTRUCTION：后续判定须重读最新掩码（M18）
            m = vm.mon;
            if (!m)
                return ran;
            active = m->active;
        }
    }
    // LINE：行号变化才发（Frame.last_line 记录已分发行）
    if (p->lines && (active & mon_bit(MEV_LINE))) {
        uint32_t line = off < p->ncode ? p->lines[off] : 0;
        if (line != ci->last_line) {
            ci->last_line = line;
            Value second = pyl_int(vm, (int64_t)line);
            ran |= mon_dispatch(vm, MEV_LINE, p, ci, second, nullptr, 0, off, true);
            m = vm.mon;
            active = m ? m->active : 0;
        }
    }
    // INSTRUCTION
    if (active & mon_bit(MEV_INSTRUCTION)) {
        Value second = pyl_int(vm, (int64_t)off);
        ran |= mon_dispatch(vm, MEV_INSTRUCTION, p, ci, second, nullptr, 0, off, true);
    }
    return ran;
}

void mon_py_start(VM &vm, Frame *ci, bool resume) {
    MonitorState *m = vm.mon;
    if (!m || !m->active || !ci->proto)
        return;
    Value second = pyl_int(vm, (int64_t)0);
    mon_dispatch(vm, resume ? MEV_PY_RESUME : MEV_PY_START, ci->proto, ci, second, nullptr, 0, 0, true);
}

bool mon_call_event(VM &vm, Proto *p, uint32_t off, Value callable, Value arg0) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return false;
    Value extra[2] = {callable, arg0};
    Value second = pyl_int(vm, (int64_t)off);
    return mon_dispatch(vm, MEV_CALL, p, vm.co->ci, second, extra, 2, off, true);
}

bool mon_return_event(VM &vm, Proto *p, uint32_t off, Value value) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return false;
    Value extra[1] = {value};
    Value second = pyl_int(vm, (int64_t)off);
    return mon_dispatch(vm, MEV_PY_RETURN, p, vm.co->ci, second, extra, 1, off, true);
}

bool mon_yield_event(VM &vm, Proto *p, uint32_t off, Value value) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return false;
    Value extra[1] = {value};
    Value second = pyl_int(vm, (int64_t)off);
    return mon_dispatch(vm, MEV_PY_YIELD, p, vm.co->ci, second, extra, 1, off, true);
}

bool mon_branch_event(VM &vm, Proto *p, uint32_t off, uint32_t dest, bool unconditional) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return false;
    Value extra[1] = {pyl_int(vm, (int64_t)dest)};
    Value second = pyl_int(vm, (int64_t)off);
    MonEvent ev;
    if (unconditional)
        ev = MEV_JUMP;
    else
        ev = dest < off + 1 ? MEV_BRANCH_LEFT : MEV_BRANCH_RIGHT;
    return mon_dispatch(vm, ev, p, vm.co->ci, second, extra, 1, off, true);
}

// 监控回调异常时恢复 vm.err/err_pending 的 RAII 守卫（不弹帧；M18）
struct MonErrRestoreGuard {
    VM &vm;
    Root<Value> &pexc;
    uint8_t ep;
    MonErrRestoreGuard(VM &vm_, Root<Value> &pexc_, uint8_t ep_) : vm(vm_), pexc(pexc_), ep(ep_) {}
    ~MonErrRestoreGuard() {
        vm.err = pexc.get();
        vm.err_pending = ep;
    }
    MonErrRestoreGuard(const MonErrRestoreGuard &) = delete;
    MonErrRestoreGuard &operator=(const MonErrRestoreGuard &) = delete;
};

void mon_raise_landing(VM &vm) {
    MonitorState *m = vm.mon;
    if (!m || !m->active)
        return;
    Frame *ci = vm.co->ci;
    if (!ci || ci == frame_stack_base(vm.co->fs) || !ci->proto)
        return;
    Proto *p = ci->proto;
    uint32_t off = 0;
    if (ci->saved_pc && ci->saved_pc > p->code)
        off = (uint32_t)(ci->saved_pc - p->code) - 1;
    if (off >= p->ncode)
        off = p->ncode ? p->ncode - 1 : 0;
    Value exc = vm.err;
    Root<Value> pexc(vm, exc);
    // pyl_throw 置了 err_pending：分发回调前暂清（否则回调调用入口会立即把原异常再上抛）
    uint8_t ep = vm.err_pending;
    MonErrRestoreGuard err_guard(vm, pexc, ep);
    vm.err_pending = 0;
    Value extra[1] = {exc};
    Value second = pyl_int(vm, (int64_t)off);
    MonEvent ev = vm.mon_reraise ? MEV_RERAISE : (vm.mon_throw ? MEV_PY_THROW : MEV_RAISE);
    vm.mon_reraise = 0;
    vm.mon_throw = 0;
    mon_dispatch(vm, ev, p, ci, second, extra, 1, off, false);
}

// 守卫确保 mon_dispatch 抛错（OOM/PylThrown）也恢复原异常/挂起标志并弹出帧缓存，
// 避免 FrameObj::ci 悬垂与 err 被回调错误替换（H22）。守卫须在 pexc 之后析构。
struct MonUnwindGuard {
    VM &vm;
    Frame *ci = nullptr;
    Root<Value> &pexc;
    uint8_t ep = 0;
    MonUnwindGuard(VM &vm_, Frame *ci_, Root<Value> &pexc_, uint8_t ep_) : vm(vm_), ci(ci_), pexc(pexc_), ep(ep_) {}
    ~MonUnwindGuard() {
        vm.err = pexc.get();
        vm.err_pending = ep;
        try {
            mon_frame_pop(vm, ci);
        } catch (...) {
        }
    }
    MonUnwindGuard(const MonUnwindGuard &) = delete;
    MonUnwindGuard &operator=(const MonUnwindGuard &) = delete;
};

void mon_unwind_frame(VM &vm, Frame *ci) {
    MonitorState *m = vm.mon;
    if (m && m->active && ci && ci->proto && ci != frame_stack_base(vm.co->fs)) {
        Proto *p = ci->proto;
        uint32_t off = 0;
        if (ci->saved_pc && ci->saved_pc > p->code)
            off = (uint32_t)(ci->saved_pc - p->code) - 1;
        if (off >= p->ncode)
            off = p->ncode ? p->ncode - 1 : 0;
        Value exc = vm.err;
        Root<Value> pexc(vm, exc);
        uint8_t ep = vm.err_pending;
        MonUnwindGuard guard(vm, ci, pexc, ep);
        vm.err_pending = 0;
        Value second = pyl_int(vm, (int64_t)off);
        Value extra[1] = {pexc.get()};
        mon_dispatch(vm, MEV_PY_UNWIND, p, ci, second, extra, 1, off, false);
        return; // guard 析构恢复 vm.err/err_pending 并执行 mon_frame_pop
    }
    mon_frame_pop(vm, ci);
}

void mon_exception_handled(VM &vm, Frame *ci, uint32_t off) {
    MonitorState *m = vm.mon;
    if (!m || !m->active || !ci || !ci->proto)
        return;
    Proto *p = ci->proto;
    // 回调里抛出的异常（prop=false 被吞）会覆盖 vm.err——当前正在"处理"的原异常须原样保留
    Value saved_err = vm.err;
    Root<Value> pe(vm, saved_err);
    uint8_t ep = vm.err_pending;
    MonErrRestoreGuard err_guard(vm, pe, ep);
    Value extra[1] = {saved_err};
    Value second = pyl_int(vm, (int64_t)off);
    mon_dispatch(vm, MEV_EXCEPTION_HANDLED, p, ci, second, extra, 1, off, false);
}

void mon_stop_iteration(VM &vm, Proto *p, uint32_t off, Value value) {
    MonitorState *m = vm.mon;
    if (!m || !m->active || !p)
        return;
    // 分支事件会跑用户回调（可搬迁/回收）：value 是形参局部，需自动搬迁根
    Root<Value> lv(RootLocalTag{}, vm, value);
    // 同一个耗尽出口也是循环条件分支（落向后继 JMP 的 exit 方向）
    mon_branch_event(vm, p, off, off + 1, false);
    Value extra[1] = {value};
    Value second = pyl_int(vm, (int64_t)off);
    mon_dispatch(vm, MEV_STOP_ITERATION, p, vm.co->ci, second, extra, 1, off, true);
}

bool mon_c_events_active(VM &vm) {
    MonitorState *m = vm.mon;
    return m && m->active && m->profile_c_active;
}

// native 调用包裹：发 C_RETURN / C_RAISE（仅 profile 的 C 事件活跃时由 precall 调用）
struct MonNativeCall {
    Native *native;
    uint32_t args_base;
    int nargs;
    Handle<Dict> kw;
    Value result;
};
static void mon_native_shim(VM &vm, void *ud) {
    MonNativeCall *c = (MonNativeCall *)ud;
    c->result = pyl_native_invoke(vm, c->native, c->args_base, c->nargs, c->kw);
}
Value mon_native_call(VM &vm, Native *native, uint32_t args_base, int nargs, Handle<Dict> kw, Value callable,
                      Proto *p, uint32_t off) {
    Root<Value> lp_cal(RootLocalTag{}, vm, callable);
    MonNativeCall c{native, args_base, nargs, kw, VAL_NONE};
    Value out = VAL_NONE;
    if (pyl_pcall_native(vm, mon_native_shim, &c, &out)) {
        Root<Value> pout(vm, out);
        Value extra[1] = {callable};
        Value second = pyl_int(vm, (int64_t)off);
        mon_dispatch(vm, MEV_C_RAISE, p, vm.co->ci, second, extra, 1, off, false);
        pyl_throw(vm, pout.get());
    }
    Root<Value> pres(vm, c.result);
    Value extra[1] = {callable}; // 与 C_RAISE / sys.setprofile 一致：传 C 可调用对象而非返回值（L9）
    Value second = pyl_int(vm, (int64_t)off);
    mon_dispatch(vm, MEV_C_RETURN, p, vm.co->ci, second, extra, 1, off, false);
    return pres.get();
}

// ---------------- sys.monitoring API ----------------
static int arg_int(VM &vm, uint32_t args_base, int nargs, int i, const char *who) {
    if (i >= nargs)
        pyl_error(vm, EXC_TYPE, "%s() missing required argument", who);
    Value v = vm.co->vs.slots[args_base + i];
    int64_t x;
    if (v_is_double(v) || !v_as_int64(vm, v, &x))
        pyl_error(vm, EXC_TYPE, "%s() argument %d must be int", who, i + 1);
    return (int)x;
}
static int check_tool(VM &vm, int t) {
    if (t < 0 || t >= MON_TOOL_COUNT || t == 3 || t == 4)
        pyl_error(vm, EXC_VALUE, "invalid tool id %d", t);
    return t;
}
static MonitorState *mon_used(VM &vm, int t) {
    MonitorState *m = mon_state(vm);
    if (!v_is_ptr(m->names[t]))
        pyl_error(vm, EXC_VALUE, "tool id %d is not in use", t);
    return m;
}

// 增量 GCS_SWEEP 期间：活 Proto 可能还在老年代待扫链上尚未回主链。Heap::for_each_object
// 同时覆盖主链与待扫链，监控状态遍历才不会漏算/漏清这些 Proto 的局部事件与禁用位。
template <class F> static void for_each_proto_gc(VM &vm, F &&f) {
    if (!vm.gc.heap)
        return;
    struct Ctx {
        F *f = nullptr;
    } ctx{&f};
    auto cb = [](void *p, GCObject *o) {
        auto *c = static_cast<Ctx *>(p);
        if (o->tt == T_PROTO)
            (*c->f)(reinterpret_cast<Proto *>(o));
    };
    vm.gc.heap->for_each_object(cb, &ctx);
}

// 重算 active：全局掩码 ∪ 任一 Proto 的局部掩码。保留具体事件位（旧版对局部事件直接置 1，
// 让"启用了任意事件"看起来所有事件都启用，mon_instruction_head 每条指令都完整 dispatch）。
static void mon_recompute_active(VM &vm, MonitorState *m) {
    uint32_t mask = 0;
    for (int q = 0; q < MON_TOOL_COUNT; q++)
        mask |= m->events[q];
    for_each_proto_gc(vm, [&](Proto *p) {
        ProtoMon *pm = (ProtoMon *)p->mon_data;
        if (!pm)
            return;
        for (int q = 0; q < MON_TOOL_COUNT; q++)
            mask |= pm->local[q];
    });
    m->active = mask;
    vm.mon_active = mask ? 1 : 0;
    vm.mon_any = (vm.mon_active || vm.mon_frames) ? 1 : 0;
}

// 清某 tool 在所有 Proto 上的本地状态（free/clear_tool_id 时）
static void mon_clear_tool_local(VM &vm, int t) {
    for_each_proto_gc(vm, [&](Proto *p) {
        ProtoMon *pm = (ProtoMon *)p->mon_data;
        if (!pm)
            return;
        pm->local[t] = 0;
        pm->dis_code[t] = 0;
        // 位图里该 tool 的切片也要清零：tool id 复用后旧 DISABLE 位不得影响新工具
        if (pm->dis) {
            uint32_t bits = (pm->ncode + 7u) / 8u;
            size_t base = (size_t)t * MON_EV_COUNT * bits;
            size_t len = (size_t)MON_EV_COUNT * bits;
            if (base + len <= pm_bytes(pm->ncode))
                memset(pm->dis + base, 0, len);
        }
    });
}

// 3.15 事件集规范化：BRANCH 伪事件展开为 LEFT|RIGHT；C_RETURN/C_RAISE 必须与 CALL 同开
static int64_t mon_norm_event_set(VM &vm, int64_t mask) {
    if (mask & ~((1ll << MON_EV_COUNT) - 1))
        pyl_error(vm, EXC_VALUE, "invalid event set 0x%llx", (unsigned long long)mask);
    int64_t cr = (1ll << MEV_C_RETURN) | (1ll << MEV_C_RAISE);
    if ((mask & cr) && (mask & (cr | (1ll << MEV_CALL))) != (cr | (1ll << MEV_CALL)))
        pyl_error(vm, EXC_VALUE, "cannot set C_RETURN or C_RAISE events independently");
    mask &= ~cr;                                 // CPython：C_RETURN/C_RAISE 不落事件集，由 CALL + 回调子表驱动
    mask |= (mask & (1ll << MEV_CALL)) ? cr : 0; // 内部保留位：C 事件经 CALL 门控
    if (mask & (1ll << MEV_BRANCH)) {
        mask &= ~(1ll << MEV_BRANCH);
        mask |= (1ll << MEV_BRANCH_LEFT) | (1ll << MEV_BRANCH_RIGHT);
    }
    return mask;
}

static Value mo_use_tool(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "use_tool_id"));
    Value nv = nargs >= 2 ? vm.co->vs.slots[ab + 1] : VAL_NONE;
    if (!v_is_ptr(nv) || v_ptr(nv)->tt != T_STR)
        pyl_error(vm, EXC_TYPE, "tool name must be str");
    MonitorState *m = mon_state(vm);
    if (v_is_ptr(m->names[t]))
        pyl_error(vm, EXC_VALUE, "tool id %d is already in use", t);
    m->names[t] = nv;
    gc_barrier(vm, (GCObject *)m, nv);
    return VAL_NONE;
}
static Value mo_free_tool(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "free_tool_id"));
    MonitorState *m = mon_used(vm, t);
    m->names[t] = VAL_NONE;
    m->events[t] = 0;
    for (int e = 0; e < MON_EV_COUNT; e++)
        m->cbs[t][e] = VAL_NONE;
    mon_clear_tool_local(vm, t);
    mon_recompute_active(vm, m);
    return VAL_NONE;
}
static Value mo_get_tool(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "get_tool"));
    MonitorState *m = mon_state(vm);
    return v_is_ptr(m->names[t]) ? m->names[t] : VAL_NONE;
}
static Value mo_clear_tool(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "clear_tool_id"));
    MonitorState *m = mon_used(vm, t);
    m->events[t] = 0;
    for (int e = 0; e < MON_EV_COUNT; e++)
        m->cbs[t][e] = VAL_NONE;
    mon_clear_tool_local(vm, t);
    mon_recompute_active(vm, m);
    return VAL_NONE;
}
static Value mo_get_events(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "get_events"));
    MonitorState *m = mon_used(vm, t);
    int64_t cr = (1ll << MEV_C_RETURN) | (1ll << MEV_C_RAISE);
    return pyl_int(vm, (int64_t)(m->events[t] & ~cr)); // 可见事件集不含 C 附加位（CPython 同）
}
static Value mo_set_events(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "set_events"));
    MonitorState *m = mon_used(vm, t);
    int64_t mask = 0;
    if (nargs < 2 || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &mask))
        pyl_error(vm, EXC_TYPE, "set_events() mask must be int");
    mask = mon_norm_event_set(vm, mask);
    for (int e = 0; e < MON_EV_COUNT; e++)
        if ((mask & mon_bit((MonEvent)e)) && !v_is_ptr(m->cbs[t][e]))
            pyl_error(vm, EXC_VALUE, "tool %d must have a callback registered for event %s", t, ev_name(e));
    m->events[t] = (uint32_t)mask;
    mon_recompute_active(vm, m);
    return VAL_NONE;
}
static Value mo_register_callback(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "register_callback"));
    MonitorState *m = mon_used(vm, t);
    // CPython：第二个参数是事件位值（events.PY_START 等），不是下标
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "register_callback() missing event argument");
    int64_t mask = 0;
    if (v_is_double(vm.co->vs.slots[ab + 1]) || !v_as_int64(vm, vm.co->vs.slots[ab + 1], &mask) || mask <= 0 ||
        (mask & (mask - 1)) != 0 || mask >= (1ll << MON_EV_COUNT))
        pyl_error(vm, EXC_VALUE, "invalid event %lld", (long long)mask);
    int e = __builtin_ctzll((unsigned long long)mask);
    Value fn = nargs >= 3 ? vm.co->vs.slots[ab + 2] : VAL_NONE;
    if (e == MEV_BRANCH) {
        // 伪事件 BRANCH 同时登记左右分支（L16）：set_events 规范化后按 LEFT/RIGHT 分发
        m->cbs[t][MEV_BRANCH_LEFT] = fn;
        gc_barrier(vm, (GCObject *)m, fn);
        m->cbs[t][MEV_BRANCH_RIGHT] = fn;
        gc_barrier(vm, (GCObject *)m, fn);
        return VAL_NONE;
    }
    m->cbs[t][e] = fn;
    gc_barrier(vm, (GCObject *)m, fn);
    return VAL_NONE;
}
static Value mo_get_local_events(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "get_local_events"));
    (void)mon_used(vm, t);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "get_local_events() missing code argument");
    Proto *p = code_proto(vm.co->vs.slots[ab + 1]);
    if (!p)
        pyl_error(vm, EXC_TYPE, "expected a code object");
    ProtoMon *pm = pm_of(vm, p, false);
    int64_t cr = (1ll << MEV_C_RETURN) | (1ll << MEV_C_RAISE);
    return pyl_int(vm, (int64_t)((pm ? pm->local[t] : 0) & ~cr));
}
static Value mo_set_local_events(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int t = check_tool(vm, arg_int(vm, ab, nargs, 0, "set_local_events"));
    MonitorState *m = mon_used(vm, t);
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "set_local_events() missing arguments");
    Proto *p = code_proto(vm.co->vs.slots[ab + 1]);
    if (!p)
        pyl_error(vm, EXC_TYPE, "expected a code object");
    int64_t mask = 0;
    if (!v_as_int64(vm, vm.co->vs.slots[ab + 2], &mask))
        pyl_error(vm, EXC_TYPE, "set_local_events() mask must be int");
    mask = mon_norm_event_set(vm, mask);
    for (int e = 0; e < MON_EV_COUNT; e++)
        if ((mask & mon_bit((MonEvent)e)) && !v_is_ptr(m->cbs[t][e]))
            pyl_error(vm, EXC_VALUE, "tool %d must have a callback registered for event %s", t, ev_name(e));
    ProtoMon *pm = pm_of(vm, p, true);
    if (!pm)
        pyl_throw_oom(vm, sizeof(ProtoMon));
    pm->local[t] = (uint32_t)mask;
    mon_recompute_active(vm, m);
    return VAL_NONE;
}
static Value mo_restart_events(VM &vm, uint32_t, int, Handle<Dict>) {
    // 清空所有 Proto 的 DISABLE 状态（两条 GC 链都走；此时不执行脚本）
    for_each_proto_gc(vm, [&](Proto *p) {
        ProtoMon *pm = (ProtoMon *)p->mon_data;
        if (!pm)
            return;
        memset(pm->dis_code, 0, sizeof(pm->dis_code));
        if (pm->dis)
            memset(pm->dis, 0, pm_bytes(pm->ncode));
    });
    return VAL_NONE;
}
static Value mo_get_tool_name(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    return mo_get_tool(vm, ab, nargs, Handle<Dict>());
}

// sys.settrace / setprofile
static Value sy_settrace(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    MonitorState *m = mon_state(vm);
    Value fn = nargs >= 1 ? vm.co->vs.slots[ab] : VAL_NONE;
    if (v_is_none(fn)) {
        m->trace_cb = VAL_NONE;
        m->events[3] = 0;
    } else {
        m->trace_cb = fn;
        gc_barrier(vm, (GCObject *)m, fn);
        m->events[3] = mon_bit(MEV_PY_START) | mon_bit(MEV_PY_RESUME) | mon_bit(MEV_LINE) | mon_bit(MEV_PY_RETURN) |
                       mon_bit(MEV_PY_YIELD) | mon_bit(MEV_RAISE) | mon_bit(MEV_INSTRUCTION);
        // 已有帧的 f_trace 复位为 None（CPython：settrace 只影响之后的 call）
    }
    mon_recompute_active(vm, m);
    return VAL_NONE;
}
static Value sy_gettrace(VM &vm, uint32_t, int, Handle<Dict>) {
    MonitorState *m = mon_state(vm);
    return v_is_ptr(m->trace_cb) ? m->trace_cb : VAL_NONE;
}
static Value sy_setprofile(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    MonitorState *m = mon_state(vm);
    Value fn = nargs >= 1 ? vm.co->vs.slots[ab] : VAL_NONE;
    if (v_is_none(fn)) {
        m->profile_cb = VAL_NONE;
        m->events[4] = 0;
        m->profile_c_active = 0;
    } else {
        m->profile_cb = fn;
        gc_barrier(vm, (GCObject *)m, fn);
        // 3.15 legacy profile：PY_START/PY_RESUME → call，PY_RETURN/PY_YIELD → return，
        // CALL → c_call（仅 native 可调用），C_RETURN/C_RAISE → c_return/c_exception（须与 CALL 同开）
        m->events[4] = mon_bit(MEV_PY_START) | mon_bit(MEV_PY_RESUME) | mon_bit(MEV_PY_RETURN) | mon_bit(MEV_CALL) |
                       mon_bit(MEV_C_RETURN) | mon_bit(MEV_C_RAISE);
        m->profile_c_active = 1;
    }
    mon_recompute_active(vm, m);
    return VAL_NONE;
}
static Value sy_getprofile(VM &vm, uint32_t, int, Handle<Dict>) {
    MonitorState *m = mon_state(vm);
    return v_is_ptr(m->profile_cb) ? m->profile_cb : VAL_NONE;
}

// sys._getframe / _current_frames
static Value sy_getframe(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int64_t depth = 0;
    if (nargs >= 1) {
        Value d = vm.co->vs.slots[ab];
        if (v_is_double(d) || !v_as_int64(vm, d, &depth) || depth < 0)
            pyl_error(vm, EXC_VALUE, "_getframe() argument must be a non-negative int");
    }
    Value fv = mon_frame_at_depth(vm, depth);
    if (!v_is_ptr(fv))
        pyl_error(vm, EXC_VALUE, "_getframe(): call stack is not deep enough");
    return fv;
}
static Value sy_current_frames(VM &vm, uint32_t, int, Handle<Dict>) {
    Value fv = mon_frame_at_depth(vm, 0);
    Dict *d = pyl_new_dict(vm); // nogc: dict_set 无用户代码/safepoint
    dict_set(vm, ::pyl::root_arg(vm, d), pyl_int(vm, 0), fv);
    return v_ptrv(d);
}

// ---------------- 注册 ----------------
static void mon_fn(VM &vm, Module *mod, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, mod->globals), name, fn);
}
void rt_register_monitoring(VM &vm) {
    Value sv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) || !v_is_ptr(sv) ||
        v_ptr(sv)->tt != T_MODULE)
        return;
    Module *sys = (Module *)v_ptr(sv);
    MonitorState *m = mon_state(vm);
    if (!v_is_ptr(m->missing)) {
        m->missing = v_ptrv(new_singleton(vm));
        gc_barrier(vm, (GCObject *)m, m->missing);
    }
    if (!v_is_ptr(m->disable)) {
        m->disable = v_ptrv(new_singleton(vm));
        gc_barrier(vm, (GCObject *)m, m->disable);
    }

    // sys.monitoring：Module 形态（import sys.monitoring 不可用，接口对齐）
    Module *mon = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
    memset((char *)mon + sizeof(GCObject), 0, sizeof(Module) - sizeof(GCObject));
    mon->name = pyl_str_c(vm, "sys.monitoring");
    mon->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)mon, v_ptrv(mon->globals)); // 清扫期 Module 出生即 OLD
    dict_set_str_internal(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "monitoring"), v_ptrv(mon));
    mon_fn(vm, mon, "use_tool_id", mo_use_tool);
    mon_fn(vm, mon, "free_tool_id", mo_free_tool);
    mon_fn(vm, mon, "get_tool", mo_get_tool);
    mon_fn(vm, mon, "clear_tool_id", mo_clear_tool);
    mon_fn(vm, mon, "get_events", mo_get_events);
    mon_fn(vm, mon, "set_events", mo_set_events);
    mon_fn(vm, mon, "get_local_events", mo_get_local_events);
    mon_fn(vm, mon, "set_local_events", mo_set_local_events);
    mon_fn(vm, mon, "register_callback", mo_register_callback);
    mon_fn(vm, mon, "restart_events", mo_restart_events);
    mon_fn(vm, mon, "get_tool_name", mo_get_tool_name);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "DEBUGGER_ID"), pyl_int(vm, 0));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "COVERAGE_ID"), pyl_int(vm, 1));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "PROFILER_ID"), pyl_int(vm, 2));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "OPTIMIZER_ID"), pyl_int(vm, 5));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "MISSING"), m->missing);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "DISABLE"), m->disable);
    // events 命名空间
    {
        Module *ev = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        memset((char *)ev + sizeof(GCObject), 0, sizeof(Module) - sizeof(GCObject));
        ev->name = pyl_str_c(vm, "sys.monitoring.events");
        ev->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)ev, v_ptrv(ev->globals)); // 同上：清扫期 Module 出生即 OLD
        dict_set_str_internal(vm, ::pyl::root_arg(vm, mon->globals), pyl_str_c(vm, "events"), v_ptrv(ev));
        static const char *N[MON_EV_COUNT] = {"PY_START",
                                              "PY_RESUME",
                                              "PY_RETURN",
                                              "PY_YIELD",
                                              "CALL",
                                              "LINE",
                                              "INSTRUCTION",
                                              "JUMP",
                                              "BRANCH_LEFT",
                                              "BRANCH_RIGHT",
                                              "STOP_ITERATION",
                                              "RAISE",
                                              "EXCEPTION_HANDLED",
                                              "PY_UNWIND",
                                              "PY_THROW",
                                              "RERAISE",
                                              "C_RETURN",
                                              "C_RAISE",
                                              "BRANCH"};
        for (int e = 0; e < MON_EV_COUNT; e++)
            dict_set_str_internal(vm, ::pyl::root_arg(vm, ev->globals), pyl_str_c(vm, N[e]),
                         pyl_int(vm, (int64_t)mon_bit((MonEvent)e)));
    }
    // sys 接口
    mon_fn(vm, sys, "_getframe", sy_getframe);
    mon_fn(vm, sys, "_current_frames", sy_current_frames);
    mon_fn(vm, sys, "settrace", sy_settrace);
    mon_fn(vm, sys, "gettrace", sy_gettrace);
    mon_fn(vm, sys, "setprofile", sy_setprofile);
    mon_fn(vm, sys, "getprofile", sy_getprofile);
}

} // namespace pyl
