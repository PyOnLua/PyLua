// stdlib_gc.cpp — Python gc 模块原生接口
#include "stdlib_internal.h"

namespace pyl {

// ---------------- gc 模块 ----

Value gc_collect(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    gc_full(vm);
    return VAL_NONE;
}
// 仅年轻代回收（搬迁），不做 major：gc_full 走 major，覆盖不到"挂起 Fiber × 年轻代搬迁"的组合。
Value gc_collect_minor(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value gc_stats(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    uint32_t roots_now = vm.co->roots_n; // 入口快照：不把本函数 root_arg 临时根计入
    Dict *d = pyl_new_dict(vm);
    GC &g = vm.gc;
    mm::HeapStats hs{};
    if (g.heap)
        hs = g.heap->stats();
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "objects_bytes"),
                 pyl_int(vm, (int64_t)(hs.young_used + hs.old_bytes)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "payload_bytes"), pyl_int(vm, (int64_t)g.payload_bytes));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "payload_peak"), pyl_int(vm, (int64_t)g.payload_peak));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "objects"), pyl_int(vm, (int64_t)hs.objects));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_used"), pyl_int(vm, (int64_t)hs.young_used));
    // young_cap：配置预算（requested 优先）；kernel 实际 Immix 容量另见 young_cap_effective。
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_cap"),
                 pyl_int(vm, (int64_t)(g.young_target ? g.young_target : hs.young_capacity)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_cap_effective"),
                 pyl_int(vm, (int64_t)hs.young_capacity));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_objects"), pyl_int(vm, (int64_t)hs.young_objects));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_requested"),
                 pyl_int(vm, (int64_t)(g.young_target ? g.young_target : g.minor_threshold)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_peak"), pyl_int(vm, (int64_t)hs.young_capacity));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_auto"), g.young_auto ? VAL_TRUE : VAL_FALSE);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "resize_status"),
                 v_ptrv(pyl_str_c(vm, gc_resize_status_str(g.resize_status))));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "last_resize_reason"),
                 v_ptrv(pyl_str_c(vm, gc_resize_reason_str(g.resize_reason))));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "resize_count"), pyl_int(vm, g.resize_count));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "survivor_bytes"), pyl_int(vm, (int64_t)hs.promoted_bytes));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_bytes"), pyl_int(vm, (int64_t)hs.old_bytes));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_limit"), pyl_int(vm, (int64_t)g.old_limit_bytes));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_limit_hits"), pyl_int(vm, g.old_limit_hits));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_frac_pct"),
                 pyl_int(vm, g.minor_frac_pct ? g.minor_frac_pct : 25));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_count"), pyl_int(vm, hs.minor_count));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_count"), pyl_int(vm, hs.major_count));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_pause_ns_total"),
                 pyl_int(vm, (int64_t)hs.minor_pause_ns_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_pause_ns_last"),
                 pyl_int(vm, (int64_t)hs.minor_pause_ns_last));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_pause_ns_max"),
                 pyl_int(vm, (int64_t)hs.minor_pause_ns_max));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_count"),
                 pyl_int(vm, (int64_t)hs.major_step_count));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_ns_total"),
                 pyl_int(vm, (int64_t)hs.major_step_ns_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_ns_last"),
                 pyl_int(vm, (int64_t)hs.major_step_ns_last));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_step_ns_max"),
                 pyl_int(vm, (int64_t)hs.major_step_ns_max));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_cycle_ns_total"),
                 pyl_int(vm, (int64_t)hs.major_cycle_ns_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_cycle_ns_last"),
                 pyl_int(vm, (int64_t)hs.major_cycle_ns_last));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_cycle_ns_max"),
                 pyl_int(vm, (int64_t)hs.major_cycle_ns_max));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "barrier_checks"),
                 pyl_int(vm, (int64_t)hs.barrier_checks));
    const uint64_t gc_pause_ns = hs.minor_pause_ns_total + hs.major_step_ns_total;
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gc_pause_ns_total"),
                 pyl_int(vm, (int64_t)gc_pause_ns));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gc_pause_pct"),
                 v_dblv(hs.heap_uptime_ns ? (double)gc_pause_ns * 100.0 / (double)hs.heap_uptime_ns : 0.0));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "heap_uptime_ns"),
                 pyl_int(vm, (int64_t)hs.heap_uptime_ns));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "alloc_bytes_total"),
                 pyl_int(vm, (int64_t)hs.alloc_bytes_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "reclaim_bytes_total"),
                 pyl_int(vm, (int64_t)hs.reclaim_bytes_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "copy_bytes_total"),
                 pyl_int(vm, (int64_t)hs.copy_bytes_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "promote_bytes_total"),
                 pyl_int(vm, (int64_t)hs.promote_bytes_total));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "moved"), pyl_int(vm, (int64_t)hs.moved_bytes));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "promoted"), pyl_int(vm, (int64_t)hs.promoted_bytes));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "remembered"),
                 pyl_int(vm, (int64_t)(g.heap ? g.heap->remembered_count() : 0)));
    {
        // payload 原始块走 OldSpace 的原始块页；两个键沿用旧名（pool_outstanding=在外块数，
        // pool_slabs=仍挂着块的原始块页数）
        const mm::Heap &h = *g.heap;
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "pool_outstanding"),
                     pyl_int(vm, (int64_t)h.old_raw_count()));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "pool_slabs"),
                     pyl_int(vm, (int64_t)h.old_raw_pages()));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_scanned"), pyl_int(vm, g.co_scanned));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_skipped"), pyl_int(vm, g.co_skipped));
    {
        size_t co_bytes = 0;
        for (uint32_t i = 0; i < g.co_roots_n; i++) {
            Coroutine *co = (Coroutine *)g.co_roots[i];
            co_bytes += (size_t)co->vs.size * sizeof(Value);
        }
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_stack_bytes"), pyl_int(vm, (int64_t)co_bytes));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_threshold"), pyl_int(vm, (int64_t)g.minor_threshold));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_trigger"), pyl_int(vm, (int64_t)g.young_trigger));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "stepmul_pct"),
                 pyl_int(vm, g.stepmul_pct ? g.stepmul_pct : 150));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_fill_pct"),
                 pyl_int(vm, g.young_fill_pct ? g.young_fill_pct : 90));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_threshold"), pyl_int(vm, (int64_t)g.minor_threshold));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_growth_pct"),
                 pyl_int(vm, g.major_growth_pct ? g.major_growth_pct : 200));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_min_minors"),
                 pyl_int(vm, g.major_min_minors ? g.major_min_minors : 16));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_min_bytes"),
                 pyl_int(vm, (int64_t)(g.major_min_bytes ? g.major_min_bytes : (1024 * 1024))));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_since_major"), pyl_int(vm, g.minor_since_major));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "live_bytes_last_major"),
                 pyl_int(vm, (int64_t)g.live_bytes_last_major));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "large_obj_max"), pyl_int(vm, 8192));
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
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "phase"), pyl_int(vm, phase_code));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gray"),
                 pyl_int(vm, (int64_t)(g.heap ? g.heap->gray_count() : 0)));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "roots"), pyl_int(vm, roots_now));
    return v_ptrv(d);
}

Value gc_stress_on(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    vm.gc.stress = 1;
    vm.gc.eval_breaker = 1;
    return VAL_NONE;
}
Value gc_stress_off(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    vm.gc.stress = 0;
    return VAL_NONE;
}
// 仅 minor 压力档（stress=2）：每个安全点一次年轻代回收，不触发 major。
Value gc_stress_minor_on(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    vm.gc.stress = 2;
    vm.gc.eval_breaker = 1;
    return VAL_NONE;
}
// 关键区禁 GC：CPython gc.disable/enable/isenabled 同名同口径——禁用期不自动回收，显式 gc.collect 仍执行
Value gc_disable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    pyl_gc_disable(vm);
    return VAL_NONE;
}
Value gc_enable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    pyl_gc_enable(vm);
    return VAL_NONE;
}
Value gc_isenabled(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_gc_is_disabled(vm) ? VAL_FALSE : VAL_TRUE;
}
Value gc_set_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value gc_get_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value vals[2] = {pyl_int(vm, vm.gc.minor_frac_pct ? vm.gc.minor_frac_pct : 25),
                     pyl_int(vm, vm.gc.stepmul_pct ? vm.gc.stepmul_pct : 150)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}
Value gc_set_young(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value gc_get_young(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, (int64_t)pyl_gc_get_young(vm));
}
Value gc_set_young_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value gc_get_young_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, vm.gc.young_fill_pct ? vm.gc.young_fill_pct : 90);
}
Value gc_set_old_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value gc_get_old_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return pyl_int(vm, (int64_t)vm.gc.old_limit_bytes);
}
Value gc_set_major_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
Value gc_get_major_threshold(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Value vals[3] = {pyl_int(vm, vm.gc.major_growth_pct ? vm.gc.major_growth_pct : 200),
                     pyl_int(vm, vm.gc.major_min_minors ? vm.gc.major_min_minors : 16),
                     pyl_int(vm, (int64_t)(vm.gc.major_min_bytes ? vm.gc.major_min_bytes : (1024 * 1024)))};
    return v_ptrv(pyl_new_tuple(vm, vals, 3));
}
Value gc_set_young_auto(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "set_young_auto() missing required argument");
    pyl_gc_set_young_auto(vm, pyl_truthy(vm, vm.co->vs.slots[args_base]));
    return VAL_NONE;
}
Value gc_get_young_auto(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return vm.gc.young_auto ? VAL_TRUE : VAL_FALSE; // 占位：自动调参已退役，写入原样读回
}


} // namespace pyl
