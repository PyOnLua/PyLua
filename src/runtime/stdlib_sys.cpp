// stdlib_sys.cpp — sys、gc、weakref、_cProfile 与标准库总注册入口

#include "stdlib_internal.h"

namespace pyl {

// ---------------- sys ----
static Value sy_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    // 抛出 SystemExit（可捕获）；未捕获时由 pyl_run_function 转成进程退出码。
    Value *ap = nargs >= 1 ? &vm.co->vs.slots[args_base] : nullptr;
    pyl_throw_system_exit(vm, ap, nargs >= 1 ? 1u : 0u);
}

// sys.audit：CPython 审计钩子；本仓无钩子，接口桩（http.client 等调用）
static Value sy_audit(VM &, uint32_t, int, Handle<Dict>) { return VAL_NONE; }

// sys._getframemodulename(depth)：走 Frame 实现（f_globals['__name__']；越界/无帧仍返回 None）
static Value sy_getframemodulename(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "_getframemodulename() takes at most 1 argument (%d given)", nargs);
    int64_t depth = 0;
    if (nargs == 1) {
        Value dv = vm.co->vs.slots[args_base];
        if (v_is_double(dv) || !v_as_int64(vm, dv, &depth))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, dv));
    }
    Value fv = mon_frame_at_depth(vm, depth);
    if (!v_is_ptr(fv))
        return VAL_NONE;
    Value gv;
    if (!mon_frame_getattr(vm, (FrameObj *)v_ptr(fv), pyl_str_c(vm, "f_globals"), &gv))
        return VAL_NONE;
    if (v_is_ptr(gv) && v_ptr(gv)->tt == T_DICT) {
        Value mn;
        if (dict_get_str(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(gv)), pyl_str_c(vm, "__name__"), &mn))
            return mn;
    }
    return VAL_NONE;
}

// sys._getframeinfo(depth=0) → (filename, lineno, funcname, module)
// Phase C 扩展（非 CPython API）；调试体系轮起走 Frame 实现，输出口径不变。
static Value sy_getframeinfo(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "_getframeinfo() takes at most 1 argument (%d given)", nargs);
    int64_t depth = 0;
    if (nargs == 1) {
        Value dv = vm.co->vs.slots[args_base];
        if (v_is_double(dv) || !v_as_int64(vm, dv, &depth))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, dv));
    }
    Value fv = mon_frame_at_depth(vm, depth);
    if (!v_is_ptr(fv))
        return VAL_NONE;
    FrameObj *f = (FrameObj *)v_ptr(fv);
    if (!f->proto)
        return VAL_NONE;
    Proto *p = f->proto;
    Value lv;
    uint32_t lineno = 0;
    if (mon_frame_getattr(vm, f, pyl_str_c(vm, "f_lineno"), &lv) && v_is_int(lv))
        lineno = (uint32_t)v_int(lv);
    Value vals[4];
    vals[0] = p->source ? v_ptrv(p->source) : VAL_NONE;
    vals[1] = pyl_int(vm, (int64_t)lineno);
    vals[2] = p->name ? v_ptrv(p->name) : VAL_NONE;
    Value gv = VAL_NONE;
    Value mn = VAL_NONE;
    if (mon_frame_getattr(vm, f, pyl_str_c(vm, "f_globals"), &gv) && v_is_ptr(gv) && v_ptr(gv)->tt == T_DICT)
        dict_get_str(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(gv)), pyl_str_c(vm, "__name__"), &mn);
    vals[3] = mn;
    return v_ptrv(pyl_new_tuple(vm, vals, 4));
}

static Value sy_getsizeof(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "getsizeof() requires an argument");
    Value v = vm.co->vs.slots[args_base];
    if (!v_is_ptr(v))
        return pyl_int(vm, 8);
    GCObject *o = v_ptr(v);
    // 字符串族按逻辑长度报大小：分配尺寸会按 16 字节对齐，短串（''/'abc'）会得到同一数字，
    // 违背 getsizeof 的单调语义。非 ASCII 串多算尾部的码点长度槽（4 字节）。
    int64_t sz;
    if (o->tt == T_STR) {
        Str *st = (Str *)o;
        sz = (int64_t)sizeof(Str) + (int64_t)st->len + 1 + ((st->h.marked & GC_ASCII) ? 0 : kStrCpSlotBytes);
    } else if (o->tt == T_BYTES)
        sz = (int64_t)sizeof(Bytes) + (int64_t)((Bytes *)o)->len;
    else
        sz = o->size;
    if (o->tt == T_LIST) {
        // 内联尾区已含在 h.size 里；只有外置的 items 另算
        List *l = (List *)o;
        if (l->items != l->inline_items)
            sz += (int64_t)l->cap * (int64_t)sizeof(Value);
    } else if (o->tt == T_DICT) {
        Dict *d = (Dict *)o;
        sz += (int64_t)d->esize * (int64_t)sizeof(Entry) + (int64_t)d->ecap * 4;
    }
    return pyl_int(vm, sz);
}
static Value sy_getdefaultencoding(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)vm;
    (void)args_base;
    (void)nargs;
    return v_ptrv(pyl_str_c(vm, "utf-8")); // str 恒 UTF-8（语言不变量）
}
// IC / quickening 观测计数（调优/回归；键名稳定）
static Value sy_ic_stats(VM &vm, uint32_t, int, Handle<Dict>) {
    Dict *d = pyl_new_dict(vm);
    Root<Dict> rd(vm, d);
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "lookups"), pyl_int(vm, (int64_t)vm.ic_lookups));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "hits"), pyl_int(vm, (int64_t)vm.ic_hits));
    const uint64_t misses = vm.ic_lookups >= vm.ic_hits ? vm.ic_lookups - vm.ic_hits : 0;
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "misses"), pyl_int(vm, (int64_t)misses));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "hit_rate"),
                 v_dblv(vm.ic_lookups ? (double)vm.ic_hits / (double)vm.ic_lookups : 0.0));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "fills"), pyl_int(vm, (int64_t)vm.ic_fills));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "alloc_failures"),
                 pyl_int(vm, (int64_t)vm.ic_alloc_failures));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "epoch_resets"),
                 pyl_int(vm, (int64_t)vm.ic_epoch_resets));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "quicken_specializations"),
                 pyl_int(vm, (int64_t)vm.quicken_specializations));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "quicken_deopts"),
                 pyl_int(vm, (int64_t)vm.quicken_deopts));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "quicken_saturations"),
                 pyl_int(vm, (int64_t)vm.quicken_saturations));
    return v_ptrv(d);
}
// ---- Phase A：sys 运行时元信息面 ----
static Value sy_intern(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "intern() argument must be str, not %s", pyl_type_name(vm, ARG(0)));
    Str *s = (Str *)v_ptr(ARG(0));
    return v_ptrv(pyl_str_new(vm, s->data, s->len, true)); // 同串表复用；非驻留长串分配驻留副本
}
static Value sy_getrecursionlimit(VM &vm, uint32_t, int, Handle<Dict>) {
    return pyl_int(vm, (int64_t)vm.recursion_limit);
}
static Value sy_setrecursionlimit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int64_t n;
    if (!v_as_int64(vm, ARG(0), &n))
        pyl_error(vm, EXC_TYPE, "an integer is required (got type %s)", pyl_type_name(vm, ARG(0)));
    if (n < 1)
        pyl_error(vm, EXC_VALUE, "recursion limit must be greater or equal than 1");
    if (n > 1000000000ll)
        pyl_error(vm, EXC_OVERFLOW, "recursion limit too large");
    vm.recursion_limit = (uint32_t)n; // 记录用：实际栈上限仍由 PYL_MAX_STACK 把守（见已知问题）
    return VAL_NONE;
}
static Value sy_exc_info(VM &vm, uint32_t, int, Handle<Dict>) {
    Value t = VAL_NONE, v = VAL_NONE, tb = VAL_NONE;
    Value e = vm.last_exc;
    if (v_is_ptr(e) && v_ptr(e)->tt == T_INSTANCE) {
        pyl_materialize_lazy_traceback(vm, e);
        e = vm.last_exc;
        Instance *in = (Instance *)v_ptr(e);
        t = v_ptrv(in->type);
        v = e;
        Value tv;
        if (in->attrs && dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_TRACEBACK), &tv))
            tb = tv;
    } else if (e != VAL_NONE) {
        v = e;
    }
    Value a[3] = {t, v, tb};
    return v_ptrv(pyl_new_tuple(vm, a, 3));
}
static Value sy_exception(VM &vm, uint32_t, int, Handle<Dict>) { // Python 3.11+
    return vm.last_exc == VAL_NONE ? VAL_NONE : vm.last_exc;
}
static Value sy_getrefcount(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    (void)args_base;
    return pyl_int(vm, 1); // GC 引擎无引用计数；接口桩（见已知问题）
}

static Value loc_getpreferredencoding(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs; // 容忍可选哑参（CPython do_setlocale 形参，忽略）
    return v_ptrv(pyl_str_c(vm, pyl_preferred_encoding()));
}

static bool init_venv_impl(VM &vm, const char *root) {
    std::string cfg_path = std::string(root) + "/pyvenv.cfg";
    uint32_t len = 0;
    char *txt = pyl_read_file(&vm, cfg_path.c_str(), &len);
    if (!txt)
        return false; // 非 venv 目录——静默（启动探测的常态路径）
    std::string home;
    bool include_system = false;
    {
        std::string body(txt, len);
        size_t pos = 0;
        while (pos <= body.size()) {
            size_t nl = body.find('\n', pos);
            std::string line = body.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();
            size_t eq = line.find('=');
            if (eq != std::string::npos) {
                std::string k = line.substr(0, eq), v = line.substr(eq + 1);
                while (!k.empty() && k.back() == ' ')
                    k.pop_back();
                while (!v.empty() && v.front() == ' ')
                    v.erase(v.begin());
                if (k == "home")
                    home = v;
                if (k == "include-system-site-packages")
                    include_system = (v == "true");
            }
            if (nl == std::string::npos)
                break;
            pos = nl + 1;
        }
    }
    gc_block_free(vm, txt, 0);
    txt = nullptr; // R12：规范 §8 释放后置空
    namespace fs = std::filesystem;
    const char *TAILS[2] = {"Lib/site-packages", "lib/site-packages"};
    std::vector<std::string> adds;
    // 每 root 只取首个命中形态：大小写不敏感 FS（Win）下 Lib/ 与 lib/ 同目录，多形态同命中会把同一 site-packages
    // 加两遍（字面查重拦不住大小写异形）
    std::error_code fec;
    for (const char *t : TAILS) {
        std::string cand = std::string(root) + "/" + t;
        if (fs::exists(cand, fec)) {
            adds.push_back(cand);
            break;
        }
    }
    if (include_system && !home.empty())
        for (const char *t : TAILS) {
            std::string cand = home + "/" + t;
            if (fs::exists(cand, fec)) {
                adds.push_back(cand);
                break;
            }
        }
    // 落 sys：prefix 重设 + path 查重后插在 "." 之前（script_dir 首位不动）
    Value sv;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) || !v_is_ptr(sv) ||
        v_ptr(sv)->tt != T_MODULE)
        return false;
    Module *sys = (Module *)v_ptr(sv);
    Str *root_s = pyl_str_new(vm, root, (uint32_t)strlen(root), false);
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "prefix"), v_ptrv(root_s));
    if (!home.empty())
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "base_prefix"),
                     v_ptrv(pyl_str_new(vm, home.data(), (uint32_t)home.size(), false)));
    Value pv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "path"), &pv) && v_is_ptr(pv) &&
        v_ptr(pv)->tt == T_LIST) {
        List *path = (List *)v_ptr(pv);
        uint32_t dot_at = path->size; // "." 位置（无则尾）
        for (uint32_t i = 0; i < path->size; i++)
            if (v_is_ptr(path->items[i]) && v_ptr(path->items[i])->tt == T_STR &&
                str_eq((Str *)v_ptr(path->items[i]), pyl_str_c(vm, "."))) {
                dot_at = i;
                break;
            }
        for (auto &a : adds) {
            Str *as = pyl_str_new(vm, a.data(), (uint32_t)a.size(), false);
            bool dup = false;
            for (uint32_t i = 0; i < path->size; i++)
                if (v_is_ptr(path->items[i]) && v_ptr(path->items[i])->tt == T_STR &&
                    str_eq((Str *)v_ptr(path->items[i]), as)) {
                    dup = true;
                    break;
                }
            if (dup)
                continue;
            list_push(vm, path, v_ptrv(as)); // 尾保容量（size+1）
            memmove(path->items + dot_at + 1, path->items + dot_at, (path->size - dot_at - 1) * sizeof(Value));
            path->items[dot_at] = v_ptrv(as);
            gc_barrier_holder(vm, (GCObject *)path); // 插入移位：全块标脏
            dot_at++;                                // 多项时依次后移
        }
    }
    return true;
}
static Value sys_init_venv(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "_init_venv expects str path");
    Str *root = (Str *)v_ptr(ARG(0));
    std::string r(root->data, root->len);
    if (!init_venv_impl(vm, r.c_str()))
        pyl_error(vm, EXC_VALUE, "_init_venv: no pyvenv.cfg under '%s'", r.c_str());
    return VAL_NONE;
}

void pyl_set_argv(VM &vm, int argc, char **argv) {
    Value v;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &v) || !v_is_ptr(v) ||
        v_ptr(v)->tt != T_MODULE)
        return;
    Dict *g = ((Module *)v_ptr(v))->globals;
    Value av;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, g), pyl_str_c(vm, "argv"), &av) || !v_is_ptr(av) ||
        v_ptr(av)->tt != T_LIST)
        return;
    List *l = (List *)v_ptr(av);
    l->size = 0;
    for (int i = 0; i < argc; i++)
        list_push(vm, l, v_ptrv(pyl_str_new(vm, argv[i], (uint32_t)strlen(argv[i]), false)));
}

// ---- weakref：ref(obj[, callback]) ----
// 仅堆对象可弱引用（标量无堆身份）
static Value wk_ref(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NA1();
    Value target = ARG(0);
    Root<Value> lptarget(RootLocalTag{}, vm, target); // kw 查询可重入搬迁目标
    if (!v_is_ptr(target))
        pyl_error(vm, EXC_TYPE, "cannot create weak reference to '%s' object", pyl_type_name(vm, target));
    // kw 解析（"callback" 键查找）放在 w 创建之前：w 从分配到挂链之间只填字段，不穿插分配
    Value cb = VAL_NONE;
    Root<Value> lpcb(RootLocalTag{}, vm, cb);
    Root<Value> pkw(vm, kw.value());
    if (nargs >= 2 && !v_is_none(ARG(1)))
        cb = ARG(1);
    if (v_is_ptr(pkw.get()) && v_ptr(pkw.get())->tt == T_DICT) {
        Dict *kwc = (Dict *)v_ptr(pkw.get());
        Value k;
        if (dict_get_str(vm, ::pyl::root_arg(vm, kwc), pyl_str_c(vm, "callback"), &k) && !v_is_none(k))
            cb = k;
    }
    WeakRef *w = (WeakRef *)gc_alloc(vm, T_WEAKREF, sizeof(WeakRef));
    w->referent = target;
    w->callback = VAL_NONE;
    if (cb != VAL_NONE) {
        w->callback = cb;
        gc_barrier(vm, (GCObject *)w, cb); // 防极端时序（建即 OLD 场景不存在，防御性）
    }
    return v_ptrv(w);
}

// ---- cProfile 采样器：pc 安全点（gc_check）采样顶帧 proto 名直方图 ----
// 自研 VM 优势：无需插桩——热点函数直出。
struct ProfState {
    bool enabled = false;
    uint32_t countdown = 64; // 采样间隔（gc_check 调用数）
    std::unordered_map<std::string, uint64_t> counts;
    uint64_t total = 0;
};
static ProfState *prof_get(VM &vm, bool create) {
    if (!vm.prof && create)
        vm.prof = new ProfState();
    return (ProfState *)vm.prof;
}
void prof_sample(VM &vm) {
    ProfState *p = (ProfState *)vm.prof;
    if (!p || !p->enabled)
        return;
    if (--p->countdown > 0)
        return;
    p->countdown = 64;
    Frame *ci = vm.co->ci;
    Proto *pr = ci ? ci->proto : nullptr;
    const char *name = (pr && pr->name) ? pr->name->data : "<anon>";
    p->counts[name]++;
    p->total++;
}
void prof_destroy(VM &vm) {
    delete (ProfState *)vm.prof;
    vm.prof = nullptr;
}
static Value pf_enable(VM &vm, uint32_t, int, Handle<Dict>) {
    ProfState *p = prof_get(vm, true);
    p->enabled = true;
    p->countdown = 1; // 首样本即采
    return VAL_NONE;
}
static Value pf_disable(VM &vm, uint32_t, int, Handle<Dict>) {
    ProfState *p = prof_get(vm, false);
    if (p)
        p->enabled = false;
    return VAL_NONE;
}
static Value pf_reset(VM &vm, uint32_t, int, Handle<Dict>) {
    ProfState *p = prof_get(vm, false);
    if (p) {
        p->counts.clear();
        p->total = 0;
    }
    return VAL_NONE;
}
static Value pf_counts(VM &vm, uint32_t, int, Handle<Dict>) {
    ProfState *p = prof_get(vm, false);
    Dict *d = pyl_new_dict(vm);
    if (p)
        for (auto &kv : p->counts)
            dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_new(vm, kv.first.data(), (uint32_t)kv.first.size(), false),
                         pyl_int(vm, (int64_t)kv.second));
    return v_ptrv(d);
}

// print_stats 在脚本前端（stdlib/cProfile.pyl）——报表是展示逻辑，不占原生。

// ---------------- gc 模块 ----

static Value gc_collect(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    gc_full(vm);
    return VAL_NONE;
}
// 仅年轻代回收（搬迁），不做 major：gc_full 走 major，覆盖不到"挂起 Fiber × 年轻代搬迁"的组合。
static Value gc_collect_minor(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    gc_minor(vm);
    return VAL_NONE;
}
static const char *gc_resize_status_str(uint8_t s) {
    switch (s) {
    case GCRS_IDLE:
        return "idle";
    case GCRS_APPLIED:
        return "applied";
    case GCRS_REJECTED:
        return "rejected";
    case GCRS_OOM:
        return "oom";
    default:
        return "unknown";
    }
}
static const char *gc_resize_reason_str(uint8_t r) {
    switch (r) {
    case GCRR_NONE:
        return "none";
    case GCRR_MANUAL:
        return "manual";
    case GCRR_GROW:
        return "grow";
    case GCRR_SHRINK:
        return "shrink";
    case GCRR_OFF:
        return "off";
    case GCRR_OOM:
        return "oom";
    default:
        return "unknown";
    }
}
static Value gc_stats(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    uint32_t roots_now = vm.co->roots_n; // 入口快照：不把本函数 root_arg 临时根计入
    Dict *d = pyl_new_dict(vm);
    GC &g = vm.gc;
    mm::HeapStats hs{};
    if (g.heap)
        hs = g.heap->stats();
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "objects_bytes"),
                 pyl_int(vm, (int64_t)(hs.young_used + hs.old_bytes)));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "payload_bytes"), pyl_int(vm, (int64_t)g.payload_bytes));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "payload_peak"), pyl_int(vm, (int64_t)g.payload_peak));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "objects"), pyl_int(vm, (int64_t)hs.objects));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_used"), pyl_int(vm, (int64_t)hs.young_used));
    // young_cap：配置预算（requested 优先）；kernel 实际 Immix 容量另见 young_cap_effective。
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_cap"),
                 pyl_int(vm, (int64_t)(g.young_target ? g.young_target : hs.young_capacity)));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_cap_effective"),
                 pyl_int(vm, (int64_t)hs.young_capacity));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_objects"), pyl_int(vm, (int64_t)hs.young_objects));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_requested"),
                 pyl_int(vm, (int64_t)(g.young_target ? g.young_target : g.minor_threshold)));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_peak"), pyl_int(vm, (int64_t)hs.young_capacity));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_auto"), g.young_auto ? VAL_TRUE : VAL_FALSE);
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "resize_status"),
                 v_ptrv(pyl_str_c(vm, gc_resize_status_str(g.resize_status))));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "last_resize_reason"),
                 v_ptrv(pyl_str_c(vm, gc_resize_reason_str(g.resize_reason))));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "resize_count"), pyl_int(vm, g.resize_count));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "survivor_bytes"), pyl_int(vm, (int64_t)hs.promoted_bytes));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_bytes"), pyl_int(vm, (int64_t)hs.old_bytes));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_limit"), pyl_int(vm, (int64_t)g.old_limit_bytes));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_limit_hits"), pyl_int(vm, g.old_limit_hits));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_frac_pct"),
                 pyl_int(vm, g.minor_frac_pct ? g.minor_frac_pct : 25));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_count"), pyl_int(vm, hs.minor_count));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_count"), pyl_int(vm, hs.major_count));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_pause_ns_total"),
                 pyl_int(vm, (int64_t)hs.minor_pause_ns_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_pause_ns_last"),
                 pyl_int(vm, (int64_t)hs.minor_pause_ns_last));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_pause_ns_max"),
                 pyl_int(vm, (int64_t)hs.minor_pause_ns_max));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_count"),
                 pyl_int(vm, (int64_t)hs.major_step_count));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_ns_total"),
                 pyl_int(vm, (int64_t)hs.major_step_ns_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_ns_last"),
                 pyl_int(vm, (int64_t)hs.major_step_ns_last));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_ns_max"),
                 pyl_int(vm, (int64_t)hs.major_step_ns_max));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_cycle_ns_total"),
                 pyl_int(vm, (int64_t)hs.major_cycle_ns_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_cycle_ns_last"),
                 pyl_int(vm, (int64_t)hs.major_cycle_ns_last));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_cycle_ns_max"),
                 pyl_int(vm, (int64_t)hs.major_cycle_ns_max));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "barrier_checks"),
                 pyl_int(vm, (int64_t)hs.barrier_checks));
    const uint64_t gc_pause_ns = hs.minor_pause_ns_total + hs.major_step_ns_total;
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gc_pause_ns_total"),
                 pyl_int(vm, (int64_t)gc_pause_ns));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gc_pause_pct"),
                 v_dblv(hs.heap_uptime_ns ? (double)gc_pause_ns * 100.0 / (double)hs.heap_uptime_ns : 0.0));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "heap_uptime_ns"),
                 pyl_int(vm, (int64_t)hs.heap_uptime_ns));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "alloc_bytes_total"),
                 pyl_int(vm, (int64_t)hs.alloc_bytes_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "reclaim_bytes_total"),
                 pyl_int(vm, (int64_t)hs.reclaim_bytes_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "copy_bytes_total"),
                 pyl_int(vm, (int64_t)hs.copy_bytes_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "promote_bytes_total"),
                 pyl_int(vm, (int64_t)hs.promote_bytes_total));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "moved"), pyl_int(vm, (int64_t)hs.moved_bytes));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "promoted"), pyl_int(vm, (int64_t)hs.promoted_bytes));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "remembered"),
                 pyl_int(vm, (int64_t)(g.heap ? g.heap->remembered_count() : 0)));
    {
        // payload 原始块走 OldSpace 的原始块页；两个键沿用旧名（pool_outstanding=在外块数，
        // pool_slabs=仍挂着块的原始块页数）
        const mm::Heap &h = *g.heap;
        dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "pool_outstanding"),
                     pyl_int(vm, (int64_t)h.old_raw_count()));
        dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "pool_slabs"),
                     pyl_int(vm, (int64_t)h.old_raw_pages()));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_scanned"), pyl_int(vm, g.co_scanned));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_skipped"), pyl_int(vm, g.co_skipped));
    {
        size_t co_bytes = 0;
        for (uint32_t i = 0; i < g.co_roots_n; i++) {
            Coroutine *co = (Coroutine *)g.co_roots[i];
            co_bytes += (size_t)co->vs.size * sizeof(Value);
        }
        dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_stack_bytes"), pyl_int(vm, (int64_t)co_bytes));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_threshold"), pyl_int(vm, (int64_t)g.minor_threshold));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_trigger"), pyl_int(vm, (int64_t)g.young_trigger));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "stepmul_pct"),
                 pyl_int(vm, g.stepmul_pct ? g.stepmul_pct : 150));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_fill_pct"),
                 pyl_int(vm, g.young_fill_pct ? g.young_fill_pct : 90));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_threshold"), pyl_int(vm, (int64_t)g.minor_threshold));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_growth_pct"),
                 pyl_int(vm, g.major_growth_pct ? g.major_growth_pct : 200));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_min_minors"),
                 pyl_int(vm, g.major_min_minors ? g.major_min_minors : 16));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_min_bytes"),
                 pyl_int(vm, (int64_t)(g.major_min_bytes ? g.major_min_bytes : (1024 * 1024))));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_since_major"), pyl_int(vm, g.minor_since_major));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "live_bytes_last_major"),
                 pyl_int(vm, (int64_t)g.live_bytes_last_major));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "large_obj_max"), pyl_int(vm, 8192));
    {
        uint8_t phase_code = GCS_PAUSE;
        if (g.heap) {
            switch (g.heap->phase()) {
            case mm::Heap::Phase::Idle:
            case mm::Heap::Phase::MinorMark:
                phase_code = GCS_PAUSE;
                break;
            case mm::Heap::Phase::MajorPropagate:
                phase_code = GCS_PROPAGATE;
                break;
            case mm::Heap::Phase::MajorAtomic:
                phase_code = GCS_ATOMIC;
                break;
            case mm::Heap::Phase::MajorSweep:
                phase_code = GCS_SWEEP;
                break;
            }
        }
        dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "phase"), pyl_int(vm, phase_code));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gray"),
                 pyl_int(vm, (int64_t)(g.heap ? g.heap->gray_count() : 0)));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "roots"), pyl_int(vm, roots_now));
    return v_ptrv(d);
}

static Value gc_stress_on(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    vm.gc.stress = 1;
    vm.gc.eval_breaker = 1;
    return VAL_NONE;
}
static Value gc_stress_off(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    vm.gc.stress = 0;
    return VAL_NONE;
}
// 仅 minor 压力档（stress=2）：每个安全点一次年轻代回收，不触发 major。
static Value gc_stress_minor_on(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    vm.gc.stress = 2;
    vm.gc.eval_breaker = 1;
    return VAL_NONE;
}
// 关键区禁 GC：CPython gc.disable/enable/isenabled 同名同口径——禁用期不自动回收，显式 gc.collect 仍执行
static Value gc_disable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    pyl_gc_disable(vm);
    return VAL_NONE;
}
static Value gc_enable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    pyl_gc_enable(vm);
    return VAL_NONE;
}
static Value gc_isenabled(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_gc_is_disabled(vm) ? VAL_FALSE : VAL_TRUE;
}
static Value gc_set_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs >= 1) {
        int64_t a = 0;
        if (!v_as_int64(vm, vm.co->vs.slots[args_base], &a))
            pyl_error(vm, EXC_TYPE, "threshold0 must be int (minor fraction %%)");
        if (a < 1)
            a = 1;
        if (a > 10000)
            a = 10000;
        vm.gc.minor_frac_pct = (uint32_t)a;
        gc_update_thresholds(vm); // safepoint 门用缓存阈值：setter 必须刷新
    }
    if (nargs >= 2) {
        int64_t b = 0;
        if (!v_as_int64(vm, vm.co->vs.slots[args_base + 1], &b))
            pyl_error(vm, EXC_TYPE, "threshold1 must be int (step mul %%)");
        if (b < 1)
            b = 1;
        if (b > 100000)
            b = 100000;
        vm.gc.stepmul_pct = (uint32_t)b;
    }
    return VAL_NONE;
}
static Value gc_get_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value vals[2] = {pyl_int(vm, vm.gc.minor_frac_pct ? vm.gc.minor_frac_pct : 25),
                     pyl_int(vm, vm.gc.stepmul_pct ? vm.gc.stepmul_pct : 150)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}
static Value gc_set_young(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "set_young() missing required argument");
    int64_t a = 0;
    if (!v_as_int64(vm, vm.co->vs.slots[args_base], &a))
        pyl_error(vm, EXC_TYPE, "set_young() argument must be int");
    if (a < 0)
        pyl_error(vm, EXC_VALUE, "set_young() size must be >= 0");
    if (vm.gc.pool_off)
        pyl_error(vm, EXC_RUNTIME, "young is disabled (custom allocator/PYLUA_NO_POOL)");
    if (!pyl_gc_set_young(vm, (size_t)a))
        pyl_throw_oom(vm, (size_t)a);
    return VAL_NONE;
}
static Value gc_get_young(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, (int64_t)pyl_gc_get_young(vm));
}
static Value gc_set_young_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "set_young_fill() missing required argument");
    int64_t a = 0;
    if (!v_as_int64(vm, vm.co->vs.slots[args_base], &a))
        pyl_error(vm, EXC_TYPE, "set_young_fill() argument must be int");
    if (a < 1 || a > 100)
        pyl_error(vm, EXC_VALUE, "set_young_fill() must be 1..100");
    pyl_gc_set_young_fill(vm, (uint32_t)a);
    return VAL_NONE;
}
static Value gc_get_young_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, vm.gc.young_fill_pct ? vm.gc.young_fill_pct : 90);
}
static Value gc_set_old_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "set_old_limit() missing required argument");
    int64_t a = 0;
    if (!v_as_int64(vm, vm.co->vs.slots[args_base], &a))
        pyl_error(vm, EXC_TYPE, "set_old_limit() argument must be int");
    if (a < 0)
        pyl_error(vm, EXC_VALUE, "set_old_limit() size must be >= 0");
    pyl_gc_set_old_limit(vm, (size_t)a);
    return VAL_NONE;
}
static Value gc_get_old_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, (int64_t)vm.gc.old_limit_bytes);
}
static Value gc_set_major_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "set_major_threshold() missing growth percent");
    int64_t g = 0, mm = 0, mb = 0;
    if (!v_as_int64(vm, vm.co->vs.slots[args_base], &g))
        pyl_error(vm, EXC_TYPE, "growth percent must be int");
    if (g < 1 || g > 100000)
        pyl_error(vm, EXC_VALUE, "growth percent must be 1..100000");
    uint32_t cur_mm = vm.gc.major_min_minors ? vm.gc.major_min_minors : 16;
    size_t cur_mb = vm.gc.major_min_bytes ? vm.gc.major_min_bytes : (1024 * 1024);
    if (nargs >= 2) {
        if (!v_as_int64(vm, vm.co->vs.slots[args_base + 1], &mm))
            pyl_error(vm, EXC_TYPE, "min minors must be int");
        if (mm < 1 || mm > 1000000)
            pyl_error(vm, EXC_VALUE, "min minors must be 1..1000000");
        cur_mm = (uint32_t)mm;
    }
    if (nargs >= 3) {
        if (!v_as_int64(vm, vm.co->vs.slots[args_base + 2], &mb))
            pyl_error(vm, EXC_TYPE, "min bytes must be int");
        if (mb < 0)
            pyl_error(vm, EXC_VALUE, "min bytes must be >= 0");
        cur_mb = (size_t)mb;
    }
    pyl_gc_set_major_policy(vm, (uint32_t)g, cur_mm, cur_mb);
    return VAL_NONE;
}
static Value gc_get_major_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value vals[3] = {pyl_int(vm, vm.gc.major_growth_pct ? vm.gc.major_growth_pct : 200),
                     pyl_int(vm, vm.gc.major_min_minors ? vm.gc.major_min_minors : 16),
                     pyl_int(vm, (int64_t)(vm.gc.major_min_bytes ? vm.gc.major_min_bytes : (1024 * 1024)))};
    return v_ptrv(pyl_new_tuple(vm, vals, 3));
}
static Value gc_set_young_auto(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "set_young_auto() missing required argument");
    pyl_gc_set_young_auto(vm, pyl_truthy(vm, vm.co->vs.slots[args_base]));
    return VAL_NONE;
}
static Value gc_get_young_auto(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return vm.gc.young_auto ? VAL_TRUE : VAL_FALSE; // 占位：自动调参已退役，写入原样读回
}

// ============================================================

static std::string current_exe_dir() {
    char exe[MAX_PATH];
#ifdef _WIN32
    DWORD nn = GetModuleFileNameA(nullptr, exe, sizeof exe);
    if (nn > 0 && nn < sizeof exe) {
        std::string ep(exe, nn);
        size_t sl = ep.find_last_of("/\\");
        return sl == std::string::npos ? "." : ep.substr(0, sl);
    }
#else
    ssize_t nn = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (nn > 0) {
        std::string ep(exe, nn);
        size_t sl = ep.find_last_of('/');
        return sl == std::string::npos ? "." : ep.substr(0, sl);
    }
#endif
    return ".";
}

Value n_reduce(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw); // runtime.cpp：挂 _functools.reduce
Value n_count_elements(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_collections_most_common(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);

void rt_register_stdlib(VM &vm) {
    Module *sys = stdlib_new_module(vm, "sys");
    stdlib_mod_fn(vm, sys, "exit", sy_exit);
    {
        List *path = pyl_new_list(vm);
        Root<List> rpath(vm, path); // NTH 存量案：PYLUAPATH 拆分/默认序填装窗（挂 sys 前裸 List）
        const char *env = getenv("PYLUAPATH");
        if (env) {
            std::string p = env;
            size_t pos = 0;
            while (pos <= p.size()) {
#ifdef _WIN32
                size_t nx = p.find(';', pos);
#else
                size_t nx = p.find(':', pos);
#endif
                std::string one = p.substr(pos, nx == std::string::npos ? std::string::npos : nx - pos);
                if (!one.empty())
                    list_push(vm, path, v_ptrv(pyl_str_new(vm, one.data(), (uint32_t)one.size(), false)));
                if (nx == std::string::npos)
                    break;
                pos = nx + 1;
            }
        }
        list_push(vm, path, v_ptrv(pyl_str_new(vm, ".", 1, true)));
        list_push(vm, path, v_ptrv(pyl_str_c(vm, "Lib")));
#if defined(_WIN32)
        {
            std::string wlib = current_exe_dir() + "/Lib";
            list_push(vm, path, v_ptrv(pyl_str_new(vm, wlib.data(), (uint32_t)wlib.size(), false)));
        }
#elif (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
        // 移动端：不追加系统槽（宿主 pyl_add_path 注入随包资源位；stdlib 缺位可pyl_add_path 后 pyl_load_stdlib 补装载）
#else
        {
            std::string xlib = current_exe_dir() + "/Lib";
            list_push(vm, path, v_ptrv(pyl_str_new(vm, xlib.data(), (uint32_t)xlib.size(), false)));
        }
        list_push(vm, path, v_ptrv(pyl_str_c(vm, "/usr/lib/pylua" PYLUA_VERSION)));
#endif
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "path"), v_ptrv(path));
    }
    { // NTH 存量案：argv 裸表跨键首现分配窗
        List *av = pyl_new_list(vm);
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "argv"), v_ptrv(av));
    }
    {
        // vm.out/vm.errout——suite 捕获重定向兼容；禁 close，print(file=)/write 可用
        File *so =
            pyl_new_file(vm, nullptr, true, false, nullptr, nullptr, pyl_str_c(vm, "stdout"), pyl_str_c(vm, "w"));
        so->std = 1;
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stdout"), v_ptrv(so));
        File *se =
            pyl_new_file(vm, nullptr, true, false, nullptr, nullptr, pyl_str_c(vm, "stderr"), pyl_str_c(vm, "w"));
        se->std = 2;
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stderr"), v_ptrv(se));
    }
    {
        File *si =
            pyl_new_file(vm, nullptr, false, false, nullptr, nullptr, pyl_str_c(vm, "stdin"), pyl_str_c(vm, "r"));
        si->std = 3;
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stdin"), v_ptrv(si));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "modules"), v_ptrv(vm.modules));
    { // NTH 存量案：值串裸跨 "version" 键首现分配窗
        Str *vs = pyl_str_c(vm, "3.15.2 (PyOnLua v" PYLUA_VERSION ")");
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "version"), v_ptrv(vs));
    }
    {
        Str *fin = pyl_str_c(vm, "final");
        Value vi5[5] = {pyl_int(vm, 3), pyl_int(vm, 15), pyl_int(vm, 2), v_ptrv(fin), pyl_int(vm, 0)};
        Tuple *vi = pyl_new_tuple(vm, vi5, 5);
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "version_info"), v_ptrv(vi));
    }
    { // sys.pylua_version_info
        int vmaj = 0, vmin = 0, vpat = 0;
        std::sscanf(PYLUA_VERSION, "%d.%d.%d", &vmaj, &vmin, &vpat);
        Value pv3[3] = {pyl_int(vm, vmaj), pyl_int(vm, vmin), pyl_int(vm, vpat)};
        Tuple *pv = pyl_new_tuple(vm, pv3, 3);
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "pylua_version_info"), v_ptrv(pv));
    }
#ifdef _WIN32
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "platform"), v_ptrv(pyl_str_c(vm, "win32")));
#else
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "platform"), v_ptrv(pyl_str_c(vm, "linux")));
#endif
    // maxsize 超 int48 走堆 Int64（pyl_int 分配）——到挂根之间只有分配，不是 GC 点
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "maxsize"),
                 pyl_int(vm, (int64_t)9223372036854775807LL));
    {
        uint16_t bo = 1;
        bool little = *(const uint8_t *)&bo == 1; // 运行期检测（跨平台不硬编）
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "byteorder"),
                     v_ptrv(pyl_str_c(vm, little ? "little" : "big")));
    }
    {
        char exe[MAX_PATH];
#ifdef _WIN32
        DWORD n = GetModuleFileNameA(nullptr, exe, sizeof exe);
#else
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
#endif
        if (n > 0 && n < sizeof exe) {
            Str *ex = pyl_str_new(vm, exe, (uint32_t)n, false);
            dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "executable"), v_ptrv(ex));
        } else {
            dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "executable"),
                         v_ptrv(pyl_str_c(vm, "pylua")));
        }
    }
    stdlib_mod_fn(vm, sys, "getsizeof", sy_getsizeof);
    stdlib_mod_fn(vm, sys, "getdefaultencoding", sy_getdefaultencoding);
    stdlib_mod_fn(vm, sys, "_ic_stats", sy_ic_stats);
    stdlib_mod_fn(vm, sys, "_init_venv", sys_init_venv);
    stdlib_mod_fn(vm, sys, "_getframemodulename", sy_getframemodulename); // typing 轮 3d-4（typing._caller 用）
    stdlib_mod_fn(vm, sys, "_getframeinfo", sy_getframeinfo);    // Phase C：warnings/logging 调用点（项目扩展）
    stdlib_mod_fn(vm, sys, "audit", sy_audit);                   // 接口桩：无审计钩子
    stdlib_mod_fn(vm, sys, "breakpointhook", sy_breakpointhook); // breakpoint() 默认钩子（导入 pdb）
    // ---- Phase A：sys 元信息 ----
    stdlib_mod_fn(vm, sys, "intern", sy_intern);
    stdlib_mod_fn(vm, sys, "getrecursionlimit", sy_getrecursionlimit);
    stdlib_mod_fn(vm, sys, "setrecursionlimit", sy_setrecursionlimit);
    stdlib_mod_fn(vm, sys, "getrefcount", sy_getrefcount);
    stdlib_mod_fn(vm, sys, "exc_info", sy_exc_info);
    stdlib_mod_fn(vm, sys, "exception", sy_exception);
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "hexversion"), pyl_int(vm, 0x030F02F0));
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "dont_write_bytecode"), pyl_int(vm, 0));
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "path_importer_cache"), v_ptrv(pyl_new_dict(vm)));
    { // sys.implementation：CPython SimpleNamespace 形状（模块对象承载属性；不注册进 sys.modules）
        Module *imp = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        imp->name = nullptr;
        imp->globals = nullptr;
        imp->name = pyl_str_c(vm, "sys.implementation");
        imp->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)imp, v_ptrv(imp->globals)); // 清扫期 Module 出生即 OLD
        dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "name"), v_ptrv(pyl_str_c(vm, "cpython")));
        dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "cache_tag"),
                     v_ptrv(pyl_str_c(vm, "cpython-315")));
        Value iv[5] = {pyl_int(vm, 3), pyl_int(vm, 15), pyl_int(vm, 2), v_ptrv(pyl_str_c(vm, "final")), pyl_int(vm, 0)};
        dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "version"), v_ptrv(pyl_new_tuple(vm, iv, 5)));
        dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "hexversion"), pyl_int(vm, 0x030F02F0));
#ifdef _WIN32
        dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "_multiarch"),
                     v_ptrv(pyl_str_c(vm, "win_amd64")));
#else
        dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "_multiarch"), v_ptrv(pyl_str_c(vm, "")));
#endif
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "implementation"), v_ptrv(imp));
    }
    { // sys.flags：属性只读快照（引擎按模块对象承载；动态字段与 CPython 同名）
        Module *fl = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        fl->name = nullptr;
        fl->globals = nullptr;
        fl->name = pyl_str_c(vm, "sys.flags");
        fl->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)fl, v_ptrv(fl->globals)); // 清扫期 Module 出生即 OLD
        static const char *ZERO_FLAGS[] = {
            "debug",   "inspect",       "interactive", "optimize", "no_user_site", "no_site",   "ignore_environment",
            "verbose", "bytes_warning", "quiet",       "isolated", "dev_mode",     "utf8_mode", "safe_path"};
        for (const char *f : ZERO_FLAGS)
            dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, f), pyl_int(vm, 0));
        dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, "dont_write_bytecode"), pyl_int(vm, 0));
        dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, "hash_randomization"), pyl_int(vm, 1));
        dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, "int_max_str_digits"), pyl_int(vm, 4300));
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "flags"), v_ptrv(fl));
    }
    { // sys.stdlib_module_names：已提供 + 常见 CPython 标准库名（frozenset；接口探测用）
        static const char *NAMES[] = {"builtins",
                                      "sys",
                                      "math",
                                      "json",
                                      "gc",
                                      "serialize",
                                      "weakref",
                                      "zlib",
                                      "array",
                                      "threads",
                                      "thread_shared",
                                      "_thread_shared_slot",
                                      "_thread_shared_map",
                                      "_thread_shared_sync",
                                      "executor",
                                      "ctypes",
                                      "locale",
                                      "setuptools",
                                      "decimal",
                                      "base64",
                                      "cache",
                                      "csv",
                                      "cmath",
                                      "cProfile",
                                      "pstats",
                                      "re",
                                      "os",
                                      "ntpath",
                                      "posixpath",
                                      "random",
                                      "time",
                                      "genericpath",
                                      "annotationlib",
                                      "functools",
                                      "asyncio",
                                      "itertools",
                                      "contextlib",
                                      "dataclasses",
                                      "enum",
                                      "heapq",
                                      "bisect",
                                      "operator",
                                      "collections",
                                      "codecs",
                                      "datetime",
                                      "subprocess",
                                      "argparse",
                                      "io",
                                      "typing",
                                      "pathlib",
                                      "logging",
                                      "socket",
                                      "gzip",
                                      "zipfile",
                                      "_collections_abc",
                                      "_typing",
                                      "_weakrefset",
                                      "abc",
                                      "inspect",
                                      "keyword",
                                      "types",
                                      "warnings",
                                      "errno",
                                      "stat",
                                      "struct",
                                      "binascii",
                                      "hashlib",
                                      "aes_gcm_siv",
                                      "hmac",
                                      "secrets",
                                      "uuid",
                                      "glob",
                                      "fnmatch",
                                      "shutil",
                                      "tempfile",
                                      "filecmp",
                                      "traceback",
                                      "linecache",
                                      "importlib",
                                      "pkgutil",
                                      "unittest",
                                      "doctest",
                                      "calendar",
                                      "platform",
                                      "getopt",
                                      "optparse",
                                      "shlex",
                                      "colorsys",
                                      "getpass",
                                      "sched",
                                      "graphlib",
                                      "zipapp",
                                      "tomllib",
                                      "configparser",
                                      "pprint",
                                      "string",
                                      "textwrap",
                                      "difflib",
                                      "reprlib",
                                      "numbers",
                                      "fractions",
                                      "statistics",
                                      "copy",
                                      "copyreg",
                                      "pickle",
                                      "marshal",
                                      "queue",
                                      "_thread",
                                      "concurrent",
                                      "multiprocessing",
                                      "ipaddress",
                                      "socketserver",
                                      "sqlite3",
                                      "dbm",
                                      "shelve",
                                      "bz2",
                                      "lzma",
                                      "tarfile",
                                      "ssl",
                                      "urllib",
                                      "http",
                                      "email",
                                      "xml",
                                      "tkinter",
                                      "turtle",
                                      "curses",
                                      "venv",
                                      "pip",
                                      "ensurepip"};
        Set *rs = pyl_new_set(vm, false); // nogc: rs 未根，但 set_add_str 不重入、循环内无 safepoint
        for (const char *nm : NAMES)
            set_add_str(vm, ::pyl::root_arg(vm, rs), pyl_str_c(vm, nm));
        Set *sset = rs;
        sset->frozen = 1; // 填充后冻结（set_add_str 拒绝写入冻结表）
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stdlib_module_names"), v_ptrv((Set *)rs));
    }
    {
        std::string exe_dir = current_exe_dir();
        Str *dir_s = pyl_str_new(vm, exe_dir.data(), (uint32_t)exe_dir.size(), false);
        // dir_s 只在下面三条 dict_set_str 里使用——其间只有分配，无需挂根
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "prefix"), v_ptrv(dir_s));
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "base_prefix"), v_ptrv(dir_s));
        dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "exec_prefix"), v_ptrv(dir_s));
        const char *venv_env = getenv("PYLUAVENV"); // 显式指定 → 否则 exe 目录 pyvenv.cfg
        if (venv_env && *venv_env)
            init_venv_impl(vm, venv_env);
        else
            init_venv_impl(vm, exe_dir.c_str()); // 无 cfg 时 impl 内部静默返回
    }

    {
        Module *sm = stdlib_new_module(vm, "serialize");
        stdlib_mod_fn(vm, sm, "dumps", pyl_ser_dumps);
        stdlib_mod_fn(vm, sm, "loads", pyl_ser_loads);
        stdlib_mod_fn(vm, sm, "register", pyl_ser_register);
        stdlib_mod_fn(vm, sm, "registry", pyl_ser_registry); // 只读取表（threads 合成基底等）
    }

    {
        // 缓存
        Module *lm = stdlib_new_module(vm, "_locale");
        stdlib_mod_fn(vm, lm, "getpreferredencoding", loc_getpreferredencoding);
    }

    {
        // functools.pyl 前端 `from _functools import reduce, partial`。
        Module *ft = stdlib_new_module(vm, "_functools");
        stdlib_mod_fn(vm, ft, "reduce", n_reduce);
        stdlib_mod_fn(vm, ft, "cmp_to_key", pyl_cmp_to_key_native);
        dict_set_str(vm, ::pyl::root_arg(vm, ft->globals), pyl_str_c(vm, "partial"),
                     v_ptrv(vm.prim_types[PK_PARTIAL]));
    }

    {
        // （_collectionsmodule.c 的 C 快路径，collections.Counter.update 消费）
        Module *colm = stdlib_new_module(vm, "_collections");
        stdlib_mod_fn(vm, colm, "_count_elements", n_count_elements);
        stdlib_mod_fn(vm, colm, "_most_common", n_collections_most_common);
        dict_set_str(vm, ::pyl::root_arg(vm, colm->globals), pyl_str_c(vm, "deque"),
                     v_ptrv(vm.prim_types[PK_DEQUE]));
        dict_set_str(vm, ::pyl::root_arg(vm, colm->globals), pyl_str_c(vm, "defaultdict"),
                     v_ptrv(vm.prim_types[PK_DEFAULTDICT]));
    }

    {
        // io.StringIO / io.BytesIO 原生缓冲（stdlib/io.pyl 前端转发）
        Module *iom = stdlib_new_module(vm, "_io");
        dict_set_str(vm, ::pyl::root_arg(vm, iom->globals), pyl_str_c(vm, "StringIO"),
                     v_ptrv(vm.prim_types[PK_STRINGIO]));
        dict_set_str(vm, ::pyl::root_arg(vm, iom->globals), pyl_str_c(vm, "BytesIO"),
                     v_ptrv(vm.prim_types[PK_BYTESIO]));
    }

    Module *gcm = stdlib_new_module(vm, "gc");
    stdlib_mod_fn(vm, gcm, "collect", gc_collect);
    stdlib_mod_fn(vm, gcm, "collect_minor", gc_collect_minor);
    stdlib_mod_fn(vm, gcm, "stats", gc_stats);
    stdlib_mod_fn(vm, gcm, "stress_on", gc_stress_on);
    stdlib_mod_fn(vm, gcm, "stress_minor_on", gc_stress_minor_on);
    stdlib_mod_fn(vm, gcm, "stress_off", gc_stress_off);
    stdlib_mod_fn(vm, gcm, "set_threshold", gc_set_threshold);
    stdlib_mod_fn(vm, gcm, "get_threshold", gc_get_threshold);
    stdlib_mod_fn(vm, gcm, "set_young", gc_set_young);
    stdlib_mod_fn(vm, gcm, "get_young", gc_get_young);
    stdlib_mod_fn(vm, gcm, "set_young_fill", gc_set_young_fill);
    stdlib_mod_fn(vm, gcm, "get_young_fill", gc_get_young_fill);
    stdlib_mod_fn(vm, gcm, "set_old_limit", gc_set_old_limit);
    stdlib_mod_fn(vm, gcm, "get_old_limit", gc_get_old_limit);
    stdlib_mod_fn(vm, gcm, "set_major_threshold", gc_set_major_threshold);
    stdlib_mod_fn(vm, gcm, "get_major_threshold", gc_get_major_threshold);
    stdlib_mod_fn(vm, gcm, "set_young_auto", gc_set_young_auto);
    stdlib_mod_fn(vm, gcm, "get_young_auto", gc_get_young_auto);
    stdlib_mod_fn(vm, gcm, "disable", gc_disable); // 关键区禁 GC
    stdlib_mod_fn(vm, gcm, "enable", gc_enable);
    stdlib_mod_fn(vm, gcm, "isenabled", gc_isenabled);

    {
        // GC 清理/回调 drain 见 gc.cpp process_weak_slots(Heap) / gc_drain_weak_callbacks
        Module *wm = stdlib_new_module(vm, "weakref");
        stdlib_mod_fn(vm, wm, "ref", wk_ref);
    }

    {
        // 模块名 _cProfile（单下划线=原生内核）；import cProfile 走 stdlib/cProfile.pyl 前端
        Module *pm = stdlib_new_module(vm, "_cProfile");
        stdlib_mod_fn(vm, pm, "enable", pf_enable);
        stdlib_mod_fn(vm, pm, "disable", pf_disable);
        stdlib_mod_fn(vm, pm, "reset", pf_reset);
        stdlib_mod_fn(vm, pm, "counts", pf_counts);
    }

    rt_register_zip(vm);
    rt_register_monitoring(vm); // 调试体系：sys.monitoring / sys._getframe / settrace 桥
    // _thread_shared 原生核经 import 惰性注册（rt_lazy_register_native_module）
}

} // namespace pyl
