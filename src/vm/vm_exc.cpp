// vm_exc.cpp — 异常构造、因果链、零开销展开与延迟 traceback

#include "vm_internal.h"

namespace pyl {

// ---- 错误通道 ----
// 诊断：1 基第 line 行提取（去 \r\n；超长截断到 outcap-1）
bool pyl_diag_extract_line(const char *buf, uint32_t len, uint32_t line, char *out, uint32_t outcap) {
    if (!buf || line == 0 || outcap == 0)
        return false;
    uint32_t cur = 1, i = 0;
    while (i < len && cur < line)
        if (buf[i++] == '\n')
            cur++;
    if (cur != line)
        return false;
    uint32_t w = 0;
    while (i < len && buf[i] != '\n' && buf[i] != '\r') {
        if (w + 1 < outcap)
            out[w++] = buf[i];
        i++;
    }
    out[w] = 0;
    return true;
}

// ---------------- raise-from：异常因果链 ----
// 隐式 __context__ 判据 = pc ∈ [tb->handler, tb->hend)：子句体仅经 unwind 落入（静态不可达跳过）→ 区间内 ⟺ 该 try 的
// except 正在处理异常（异常值常驻R[tb->depth]）。顶帧 pc = saved_pc-1（分发循环每指令刷新——与 unwind_find 的fault
// 同口径，恒新鲜）；native 溢出场景（pyl_error）顶帧 saved_pc 即发起调用的指令，在区间内则正确归属。嵌套 try 取 depth
// 最大者（内层异常槽水位恒更高）。旧 .plc hend=0 → 区间空恒不命中（安全退化，无隐式链）。
Value find_active_exc(VM &vm) {
    Coroutine *co = vm.co;
    Frame *base_ci = frame_stack_base(co->fs);
    if (co->ci == base_ci)
        return VAL_NONE;
    if (co->active_frames <= 1 && (!co->ci->proto || !co->ci->proto->tryb || co->ci->proto->ntry == 0))
        return VAL_NONE;
    for (Frame *ci = co->ci; ci && ci != base_ci; ci = ci->prev) {
        Proto *p = ci->proto;
        if (!p || !p->tryb || !p->ntry || ci->saved_pc <= p->code)
            continue;
        uint32_t pc = (uint32_t)(ci->saved_pc - p->code) - 1;
        Value hit = VAL_NONE;
        bool found = false;
        uint8_t best = 0;
        for (uint32_t t = 0; t < p->ntry; t++) {
            TryBlock *tb = &p->tryb[t];
            if (!tb->hend)
                continue;
            if (pc >= tb->handler && pc < tb->hend && (!found || tb->depth >= best)) {
                found = true;
                best = tb->depth;
                hit = ci->base[tb->depth];
            }
        }
        if (found)
            return hit;
    }
    return VAL_NONE;
}
// 异常属性挂接（仅异常路径执行，窗口无安全点——同 pyl_make_exc 形态）
static void exc_link_str(VM &vm, Value exc, Str *key, Value val) {
    Instance *in = (Instance *)v_ptr(exc);
    pyl_inst_materialize(vm, exc);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), key, val);
}
void exc_link(VM &vm, Value exc, const char *key, Value val) {
    exc_link_str(vm, exc, pyl_str_c(vm, key), val);
}
static bool exc_linked_str(VM &vm, Value exc, Str *key) {
    Value d;
    return pyl_inst_attr_get_internal(vm, exc, key, &d);
}
static bool exc_linked(VM &vm, Value exc, const char *key) {
    return exc_linked_str(vm, exc, pyl_str_c(vm, key));
}
// PEP 479：StopIteration 逃出生成器/协程帧 → RuntimeError（原异常挂 __cause__/__context__）。
// 旧版内联 resume 直接原样上抛，而 list() 走 pyl_resume 时又被 pyl_iternext 当耗尽吞掉——两条消费路径行为不一致。
Value gen_stopiter_to_runtime(VM &vm, Value exc) {
    if (!exc_is(vm, exc, EXC_STOPITER))
        return exc;
    Value re = pyl_make_exc(vm, EXC_RUNTIME, "generator raised StopIteration");
    exc_link(vm, re, "__cause__", exc);
    exc_link(vm, re, "__context__", exc);
    return re;
}

void pyl_prepare_throw(VM &vm, Value exc) {
    vm.err = exc;
    vm.err_pending = 1;
    // 隐式 __context__：exc_linked/exc_link 可经用户 __setattr__ 重入并搬迁异常实例——
    // vm.err 是根，每步之后从根槽重载（审计-11 M5）。
    Value excv = vm.err;
    if (!(v_is_ptr(vm.mem_err) && excv == vm.mem_err) && v_is_ptr(excv) && v_ptr(excv)->tt == T_INSTANCE &&
        !exc_linked_str(vm, excv, pyl_rstr(vm, RID_CONTEXT))) {
        Value ctx = find_active_exc(vm);
        excv = vm.err;
        if (ctx != VAL_NONE && ctx != excv)
            exc_link_str(vm, excv, pyl_rstr(vm, RID_CONTEXT), ctx);
    }
}
[[noreturn]] void pyl_throw(VM &vm, Value exc) {
    vm.throw_count++;
    pyl_prepare_throw(vm, exc);
#ifdef PYL_VM_TRACE
    {
        char tb[96];
        int tn = snprintf(tb, sizeof(tb), "[throw] err_pending=%d\n", (int)vm.err_pending);
        if (tn > 0)
            _write(2, tb, (unsigned)tn);
    }
#endif
    throw PylThrown{};
}

// 非抛出投递（ABI v9 预备）：登记 pending + 隐式 __context__ 链，不清理 StrBuf、不抛。
// 供 C 插件边界使用：C 帧必须正常返回，由 ext_trampoline/hook 分发点在 C++ 侧重抛。
void pyl_set_pending_error(VM &vm, Value exc) {
    vm.err = exc;
    vm.err_pending = 1;
    Value excv = vm.err;
    if (!(v_is_ptr(vm.mem_err) && excv == vm.mem_err) && v_is_ptr(excv) && v_ptr(excv)->tt == T_INSTANCE &&
        !exc_linked_str(vm, excv, pyl_rstr(vm, RID_CONTEXT))) {
        Value ctx = find_active_exc(vm);
        excv = vm.err;
        if (ctx != VAL_NONE && ctx != excv)
            exc_link_str(vm, excv, pyl_rstr(vm, RID_CONTEXT), ctx);
    }
}

// 预置 MemoryError 单例直抛：零分配——硬 OOM 下不再因异常对象建不出来而 abort，脚本可 except。
[[noreturn]] void pyl_throw_oom(VM &vm, size_t size) {
    vm.gc.eval_breaker = 1;
    if (!v_is_ptr(vm.mem_err)) {
        if (vm.gc.oom) {
            fprintf(stderr, "pylua: out of memory (%llu bytes) — aborting\n", (unsigned long long)size);
            abort();
        }
        vm.gc.oom = 1;
        pyl_error(vm, EXC_MEMORY, "out of memory (%llu bytes)", (unsigned long long)size);
    }
    vm.oom_size = size;
    pyl_throw(vm, vm.mem_err);
}

void pyl_exc_set_args(VM &vm, Value instv, Value args_tuple) {
    Instance *in = (Instance *)v_ptr(instv);
    // 常见路径：与普通实例一致的 shape 快速模式（单属性 args 直接落内联槽 0），
    // 免去每次异常构造一个 ~176B 的 attrs Dict + 哈希索引分配；超限/失败回落字典模式。
    Shape *base = shape_root_for(vm, in->type);
    uint32_t sl = 0;
    Shape *sh = shape_child(vm, base, pyl_rstr(vm, RID_ARGS), &sl);
    if (sh && sl < inst_inline_cap(in)) {
        in->shape = sh;
        in->slots = in->inline_slots;
        const uint32_t cap = inst_inline_cap(in);
        for (uint32_t i = 0; i < cap; i++)
            in->slots[i] = VAL_UNDEF;
        inst_set_cap(in, cap);
        in->attrs_version = 1; // 等价于空实例写入一个属性后的版本
        in->slots[sl] = args_tuple;
        gc_barrier(vm, (GCObject *)in, v_ptrv(sh));
        gc_barrier_chunk(vm, (GCObject *)in, sl >> 6, args_tuple);
    } else {
        in->shape = nullptr;
        in->attrs = pyl_new_dict(vm);
        // 异常实例可能以 OLD 出生（GCS_SWEEP/禁搬窗）：attrs 为 young 字典时必须入记忆集
        gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_ARGS), args_tuple);
    }
}
Value pyl_make_exc(VM &vm, ExcKind kind, const char *msg) {
    Type *t = vm.exc_types[kind];
    if (!t) {
        fprintf(stderr, "pylua internal: exception class #%d not initialized\n%s\n", (int)kind, msg);
        fflush(stderr);
        abort();
    }
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = t;
    in->attrs_version = 0;
    in->attrs = nullptr;
    Value m = v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false));
    Value at = v_ptrv(pyl_new_tuple(vm, &m, 1));
    pyl_exc_set_args(vm, v_ptrv(in), at);
    vm.gc.oom = 0; // P1-1：异常构造成功——恢复正常 OOM 处理（失败分支见 gc_alloc）
    return v_ptrv(in);
}

[[noreturn]] void pyl_throw_system_exit(VM &vm, Value *args, uint32_t nargs) {
    Type *t = vm.exc_types[EXC_SYSTEMEXIT];
    if (t) {
        Value exc = pyl_call(vm, v_ptrv(t), args, nargs);
        pyl_throw(vm, exc);
    }
    // 裸 VM（prelude 未运行）：保持旧行为，进程级硬退出
    int64_t code = 0;
    if (nargs && args)
        v_as_int64(vm, args[0], &code);
    exit((int)code);
}

[[noreturn]] void pyl_error(VM &vm, ExcKind kind, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    pyl_throw(vm, pyl_make_exc(vm, kind, buf));
}

Value pyl_error_soft(VM &vm, ExcKind kind, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    vm.throw_count++;
    pyl_prepare_throw(vm, pyl_make_exc(vm, kind, buf));
    return VAL_UNDEF;
}

// OSError 带 errno 抛出。
[[noreturn]] void pyl_os_error(VM &vm, int eno, Str *filename) {
    ExcKind kind = EXC_IO;
    switch (eno) {
    case ENOENT:
        kind = EXC_FILENOTFOUND;
        break;
    case EEXIST:
        kind = EXC_FILEEXISTS;
        break;
    case EACCES:
    case EPERM:
        kind = EXC_PERMISSION;
        break;
    case EINTR:
        kind = EXC_INTERRUPT;
        break;
    case EISDIR:
        kind = EXC_ISADIR;
        break;
    case ENOTDIR:
        kind = EXC_NOTADIR;
        break;
    case ECHILD:
        kind = EXC_CHILDPROCESS;
        break;
    case ESRCH:
        kind = EXC_PROCESSLOOKUP;
        break;
    case EPIPE:
        kind = EXC_BROKENPIPE;
        break;
    case ECONNRESET:
        kind = EXC_CONNRESET;
        break;
    case ECONNABORTED:
        kind = EXC_CONNABORTED;
        break;
    case ECONNREFUSED:
        kind = EXC_CONNREFUSED;
        break;
    case EAGAIN: // EWOULDBLOCK==EAGAIN（Win CRT / POSIX 同值——不可重复 case）
    case EALREADY:
    case EINPROGRESS:
        kind = EXC_BLOCKINGIO;
        break;
    case ETIMEDOUT:
        kind = EXC_TIMEOUT;
        break;
    default:
        break; // 其余 errno 落 OSError 基类（CPython errnomap 未命中同型）
    }
    Type *t = vm.exc_types[kind];
    if (!t) { // exc_types 缺项 = fail-fast（prelude 漏定义同款处置）
        fprintf(stderr, "pylua internal: exception class #%d not initialized\n", (int)kind);
        fflush(stderr);
        abort();
    }
    const char *stext = strerror(eno);
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = t;
    in->attrs_version = 0;
    in->attrs = nullptr;
    in->attrs = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs)); // OLD 实例 → 幼年 attrs（同 pyl_make_exc）
    Value serr = v_ptrv(pyl_str_new(vm, stext, (uint32_t)strlen(stext), false));
    Value ev[2] = {pyl_int(vm, eno), serr};
    Value at = v_ptrv(pyl_new_tuple(vm, ev, 2));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "args"), at);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "errno"), pyl_int(vm, eno));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "strerror"), serr);
    if (filename)
        dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "filename"), v_ptrv(filename));
    vm.gc.oom = 0; // P1-1：异常构造成功——恢复正常 OOM 处理（同 pyl_make_exc）
    pyl_throw(vm, v_ptrv(in));
}

// ---- 延迟 traceback：unwind 只记 (Proto*, fault)；读取 __traceback__/顶层打印才格式化 ----
void tb_pending_clear(VM &vm) {
    vm.tb_frames_n = 0;
    vm.tb_est = 0;
}
void tb_pending_push(VM &vm, Proto *p, uint32_t fault, bool handler) {
    if (!p || !p->lines)
        return;
    if (vm.tb_est >= 32000u)
        return;
    if (vm.tb_frames_n == vm.tb_frames_cap) {
        uint32_t nc = vm.tb_frames_cap ? vm.tb_frames_cap * 2u : 32u;
        if (nc > 4096u)
            return;
        TbFrame *nf = (TbFrame *)gc_block_grow(vm, vm.tb_frames, (size_t)vm.tb_frames_cap * sizeof(TbFrame),
                                               (size_t)nc * sizeof(TbFrame));
        if (!nf)
            return; // 展开期不抛：仅截断回溯
        vm.tb_frames = nf;
        vm.tb_frames_cap = nc;
    }
    vm.tb_frames[vm.tb_frames_n++] = TbFrame{p, fault, (uint8_t)(handler ? 1 : 0)};
    vm.tb_est += 64u;
}
static void tb_append_frame_line(VM &vm, StrBuf &out, Proto *p, uint32_t fault) {
    if (!p || !p->lines)
        return;
    uint32_t line = fault < p->ncode ? p->lines[fault] : 0;
    uint32_t col = (p->cols && fault < p->ncode) ? p->cols[fault] : 0;
    const char *where = p->name ? p->name->data : "<module>";
    if (line == 0)
        out.printfmt(vm, "  File \"%s\", line ?, in %s\n", p->source ? p->source->data : "?", where);
    else if (col)
        out.printfmt(vm, "  File \"%s\", line %u, col %u, in %s\n", p->source ? p->source->data : "?", line, col,
                     where);
    else
        out.printfmt(vm, "  File \"%s\", line %u, in %s\n", p->source ? p->source->data : "?", line, where);
}
void tb_format_frames(VM &vm, const TbFrame *frames, uint32_t n, StrBuf &out) {
    bool tb_echoed = false;
    for (uint32_t i = 0; i < n; ++i) {
        Proto *p = frames[i].proto;
        if (!p || !p->lines)
            continue;
        uint32_t fault = frames[i].fault;
        if (frames[i].handler) {
            if (fault < p->ncode)
                tb_append_frame_line(vm, out, p, fault);
            continue;
        }
        if (out.len >= 32000u)
            break;
        tb_append_frame_line(vm, out, p, fault);
        uint32_t line = fault < p->ncode ? p->lines[fault] : 0;
        uint32_t col = (p->cols && fault < p->ncode) ? p->cols[fault] : 0;
        // 首帧（错误点）源码回显 + 脱字符：延迟到物化/打印时才读盘
        if (!tb_echoed && line > 0 && p->source) {
            tb_echoed = true;
            if (!vm.diag_cache_buf || !vm.diag_cache_path || !str_eq(vm.diag_cache_path, p->source)) {
                if (vm.diag_cache_buf) {
                    gc_block_free(vm, vm.diag_cache_buf, 0);
                    vm.diag_cache_buf = nullptr;
                }
                vm.diag_cache_len = 0;
                vm.diag_cache_buf = pyl_read_file(&vm, p->source->data, &vm.diag_cache_len);
                vm.diag_cache_path = p->source;
            }
            char lbuf[220];
            if (vm.diag_cache_buf &&
                pyl_diag_extract_line(vm.diag_cache_buf, vm.diag_cache_len, line, lbuf, sizeof(lbuf))) {
                uint32_t ll = (uint32_t)strlen(lbuf);
                out.put(vm, "    ", 4);
                out.put(vm, lbuf, ll);
                out.putc1(vm, '\n');
                if (col > 0) {
                    out.put(vm, "    ", 4);
                    for (uint32_t q = 1; q < col && q < 200; q++)
                        out.putc1(vm, ' ');
                    out.putc1(vm, '^');
                    out.putc1(vm, '\n');
                }
            }
        }
    }
}
bool tb_attach_frames(VM &vm, const TbFrame *frames, uint32_t n) {
    if (!frames || !n)
        return false;
    Value exc = vm.err;
    if (!v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE)
        return false;
    if (v_is_ptr(vm.mem_err) && exc == vm.mem_err)
        return false;
    Instance *in = (Instance *)v_ptr(exc);
    if (!in)
        return false;
    if (!inst_has_ext(in)) {
        // vm.err 本身是 GC 根；inst_ensure_ext 只做块分配/记账（无 GC 点），失败时恢复原异常即可。
        Value saved = exc;
        try {
            // 不物化 shape 异常：tb 帧存 InstanceExt，前缀查询兼容 shape 槽/字典两态；
            // 真正读取 __traceback__ 时才由 pyl_materialize_lazy_traceback 物化。
            inst_ensure_ext(vm, in);
        } catch (const PylThrown &) {
            vm.err = saved;
            return false;
        }
        in = (Instance *)v_ptr(saved);
    }
    InstanceExt *ex = inst_has_ext(in) ? in->ext : nullptr;
    if (!ex)
        return false;
    // 重抛：既有未物化惰性帧与新的展开帧拼接（旧在前、新在后），不覆盖丢帧。
    const uint32_t old_n = (ex->tb_lazy && ex->tb_frames) ? ex->tb_n : 0;
    constexpr uint32_t kMaxTbFrames = 4096u;
    if (old_n >= kMaxTbFrames)
        return true;
    const uint32_t add_n = (n > kMaxTbFrames - old_n) ? (kMaxTbFrames - old_n) : n;
    const uint32_t total = old_n + add_n;
    TbFrame *old_frames = ex->tb_frames;
    const bool old_inline = old_frames == ex->tb_inline;
    TbFrame *arr = nullptr;
    if (total <= 4) {
        arr = ex->tb_inline; // 常见短 traceback：免一次块分配
    } else {
        arr = (TbFrame *)gc_block_alloc(vm, (size_t)total * sizeof(TbFrame));
        if (!arr)
            return false;
    }
    if (old_n && arr != old_frames)
        memcpy(arr, old_frames, (size_t)old_n * sizeof(TbFrame));
    memcpy(arr + old_n, frames, (size_t)add_n * sizeof(TbFrame));
    // 重抛：已物化的 __traceback__ 文本保存在 prefix，物化时前置拼接。
    // 仅有 args 单槽的全新异常（shape->depth <= 1 且无 attrs）不可能有 __traceback__，跳过查询。
    if (!old_n && ex->tb_prefix == VAL_NONE && (in->attrs || (in->shape && in->shape->nslots > 1))) {
        Value tv = VAL_NONE;
        bool got = false;
        if (in->attrs) {
            got = dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_TRACEBACK), &tv);
        } else if (in->shape && in->slots) {
            int32_t sl = shape_find_slot(in->shape, pyl_rstr(vm, RID_TRACEBACK));
            if (sl >= 0 && (uint32_t)sl < inst_cap(in)) {
                Value sv = in->slots[sl];
                if (sv != VAL_UNDEF) {
                    tv = sv;
                    got = true;
                }
            }
        }
        if (got && v_is_ptr(tv) && v_ptr(tv)->tt == T_STR) {
            ex->tb_prefix = tv;
            gc_barrier(vm, (GCObject *)in, tv);
        }
    }
    if (old_frames && !old_inline)
        gc_block_free(vm, old_frames, (size_t)ex->tb_n * sizeof(TbFrame));
    ex->tb_frames = arr;
    ex->tb_n = total;
    ex->tb_lazy = 1;
    for (uint32_t i = old_n; i < total; ++i)
        if (arr[i].proto)
            gc_barrier(vm, (GCObject *)in, v_ptrv(arr[i].proto));
    return true;
}
void pyl_materialize_lazy_traceback(VM &vm, Value exc) {
    if (!v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE)
        return;
    Instance *in0 = (Instance *)v_ptr(exc);
    if (!pyl_has_lazy_traceback(in0))
        return;
    RootScope scope(vm);
    auto es = scope.slot(exc);
    Value ev = scope.get(es);
    Instance *in = (Instance *)v_ptr(ev);
    InstanceExt *ex = (in && inst_has_ext(in)) ? in->ext : nullptr;
    if (!ex || !ex->tb_lazy)
        return;
    StrBuf sb;
    sb.init();
    sb.nofail = 1;
    SbGuard sbg(vm, sb);
    if (v_is_ptr(ex->tb_prefix) && v_ptr(ex->tb_prefix)->tt == T_STR) {
        Str *ps = (Str *)v_ptr(ex->tb_prefix);
        sb.put(vm, ps->data, ps->len);
    }
    tb_format_frames(vm, ex->tb_frames, ex->tb_n, sb);
    Str *text = sb.finish(vm, false);
    Value tv = v_ptrv(text);
    scope.pin(tv);
    ev = scope.get(es);
    pyl_inst_materialize(vm, ev);
    ev = scope.get(es);
    in = (Instance *)v_ptr(ev);
    if (!in->attrs) {
        in->attrs = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs));
    }
    ev = scope.get(es);
    in = (Instance *)v_ptr(ev);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_TRACEBACK), tv);
    ev = scope.get(es);
    in = (Instance *)v_ptr(ev);
    pyl_discard_lazy_traceback(vm, in);
}

// ---- 异常回溯：查零开销异常表；命中返回 true 并设置入口状态 ----
bool unwind_find(VM &vm, Frame *entry_ci, Frame **ci_io, Value **base_io, Proto **proto_io, Instruction **pc_io) {
    // 【隐式不变量声明】下方沿途使用/尾端写出的 ci->base 派生裸指针（base）跨 vm.tb.printfmt / dict_set(__traceback__)
    // 等调用后仍有效，依赖两条全局事实：(a) 仅对非当前运行中的挂起协程执行 stack_shrink_memory（当前协程 vm.co
    // 栈只涨不缩）；(b) 窗口内无用户代码可跑。任一事实被未来变更打破时，此处须改为恒稳 ci 重取。 nogc:
    // 本循环只做异常表查找/记录帧/attach 惰性帧，不执行脚本代码（物化延后到显式读取/打印）
    for (;;) {
        Frame *ci = vm.co->ci;
        if (ci == entry_ci)
            return false; // 本层 execute 责任边界
        if (ci == frame_stack_base(vm.co->fs)) {
            if (vm.co->inline_foriter) {
                Coroutine *g = vm.co;
                g->inline_foriter = 0;
                try {
                    vm.err = gen_stopiter_to_runtime(vm, vm.err);
                } catch (const PylThrown &) {
                }
                g->yield_value = vm.err;
                gc_barrier(vm, (GCObject *)g, g->yield_value);
                g->err_flag = 1;
                g->status = CO_DEAD;
                Coroutine *caller = g->prev;
                g->prev = nullptr;
                co_finalize_dead(vm, g);
                if (!caller)
                    return false;
                vm.last_exc = caller->saved_last_exc;
                caller->saved_last_exc = VAL_NONE;
                caller->status = CO_RUNNING;
                vm.co = caller;
                continue;
            }
            return false;
        }

        Proto *p = ci->proto;
        if (p && ci->saved_pc > p->code) {
            uint32_t fault = (uint32_t)(ci->saved_pc - p->code) - 1;
            for (int t = (int)p->ntry - 1; t >= 0; t--) {
                TryBlock *tb = &p->tryb[t];
                if (fault >= tb->start && fault < tb->end) {
                    if (__builtin_expect(vm.co->open_upvals != nullptr, 0))
                        close_upvals_from(vm, ci->base + tb->depth);
                    stack_shrink_top(vm.co, ci->frame_top);
                    Value *base = ci->base;
                    for (uint32_t i = tb->depth; i < p->maxstack; i++)
                        base[i] = VAL_UNDEF;
                    base[tb->depth] = vm.err;
                    // 最近捕获异常快照（sys.exc_info / traceback 模块用；GC 根见 gc.cpp）
                    if (vm.err != vm.mem_err)
                        vm.last_exc = vm.err;
                    // 捕获帧自身只记录帧行（CPython traceback 含传播帧）；文本延迟到读取/打印时物化。
                    if (p->lines && fault < p->ncode)
                        tb_pending_push(vm, p, fault, true);
                    if (v_is_ptr(vm.err) && v_ptr(vm.err)->tt == T_INSTANCE && vm.tb_frames_n > 0 &&
                        vm.err != vm.mem_err) {
                        tb_attach_frames(vm, vm.tb_frames, vm.tb_frames_n);
                    }
                    tb_pending_clear(vm);
                    vm.tb.len = 0;
                    vm_clear_err_pending(vm);
                    mon_exception_handled(vm, ci, tb->handler); // nogc: 紧随 return true，无下一轮迭代
                    *ci_io = ci;
                    *base_io = ci->base;
                    *proto_io = p;
                    *pc_io = p->code + tb->handler;
                    return true;
                }
            }
            if (p->lines) {
                tb_pending_push(vm, p, fault, false);
            }
        }
        if (ci_foriter_next(ci) && exc_is(vm, vm.err, EXC_STOPITER)) {
            mon_unwind_frame(vm, ci);
            if (__builtin_expect(vm.co->open_upvals != nullptr, 0))
                close_upvals_from(vm, ci->base);
            vm.co->ci = ci->prev;
            if (vm.co->active_frames)
                vm.co->active_frames--;
            vm.co->ci->next = nullptr;
            stack_shrink_top(vm.co, (vm.co->ci == frame_stack_base(vm.co->fs))
                                        ? (uint32_t)(ci->func - vm.co->vs.slots)
                                        : ci->entry_top);
            if (vm.co->ci != frame_stack_base(vm.co->fs)) {
                for (Value *s = ci->base; s < vm.co->vs.slots + ci->entry_top; s++)
                    *s = VAL_NONE;
            }
            if (ci->func >= vm.co->vs.slots + vm.co->vs.top)
                *ci->func = VAL_NONE;
            ci_free(vm, ci);
            tb_pending_clear(vm);
            vm.tb.len = 0;
            vm_clear_err_pending(vm);
            Frame *caller = vm.co->ci;
            *ci_io = caller;
            *base_io = caller->base;
            *proto_io = caller->proto;
            *pc_io = caller->saved_pc;
            return true;
        }
        mon_unwind_frame(vm, ci); // 调试：PY_UNWIND + 帧缓存失效（须在归还 Frame 之前）
        if (__builtin_expect(vm.co->open_upvals != nullptr, 0))
            close_upvals_from(vm, ci->base);
        vm.co->ci = ci->prev;
        if (vm.co->active_frames)
            vm.co->active_frames--;
        vm.co->ci->next = nullptr;
        stack_shrink_top(vm.co, (vm.co->ci == frame_stack_base(vm.co->fs)) ? (uint32_t)(ci->func - vm.co->vs.slots) : ci->entry_top);
        if (vm.co->ci != frame_stack_base(vm.co->fs)) {
            for (Value *s = ci->base; s < vm.co->vs.slots + ci->entry_top; s++)
                *s = VAL_NONE;
        }
        if (ci->ret_active && ci->func >= vm.co->vs.slots + vm.co->vs.top)
            *ci->func = VAL_NONE;
        ci_free(vm, ci);
    }
}

// ---- 顶层运行 ----
// errout 文本输出：Win 控制台按代码页转码（不可映射退化 '?'，不抛异常），其余直写
static void errout_str(VM &vm, const char *s) { pyl_console_fwrite(vm.errout, s, strlen(s)); }

struct PrintExcLineArgs {
    Value exc;
};
static void print_exc_line_guarded(VM &vm, void *ud) {
    PrintExcLineArgs *a = (PrintExcLineArgs *)ud;
    Root<Value> pe(vm, a->exc);
    Str *msg = pyl_strvalue(vm, pe.get());
    errout_str(vm, pyl_type_name(vm, pe.get()));
    errout_str(vm, ": ");
    if (msg)
        pyl_console_fwrite(vm.errout, msg->data, msg->len);
    errout_str(vm, "\n");
}
static void print_exc_line_safe(VM &vm, Value exc) {
    Root<Value> pe(vm, exc);
    PrintExcLineArgs pa{exc};
    Value inner_err = VAL_NONE;
    if (pyl_pcall_native(vm, print_exc_line_guarded, &pa, &inner_err) != 0) {
        errout_str(vm, pyl_type_name(vm, pe.get()));
        errout_str(vm, ": <exception str() failed>\n");
    }
}

// raise-from：链式回溯——旧段（cause/context）先打、终段最后（CPython同序）
static void print_exc_chain(VM &vm, Value exc, const char *final_frames, int depth) {
    Root<Value> pe(RootLocalTag{}, vm, exc); // 跨递归打印 cause/context 与 pyl_strvalue(__str__) 保活并更新 exc
    auto current_instance = [&]() -> Instance * {
        Value ev = pe.get();
        return v_is_ptr(ev) && v_ptr(ev)->tt == T_INSTANCE ? (Instance *)v_ptr(ev) : nullptr;
    };
    // 预置 OOM 单例：直接打固定文案
    if (v_is_ptr(vm.mem_err) && exc == vm.mem_err) {
        errout_str(vm, "Traceback (most recent call last):\n");
        if (final_frames)
            errout_str(vm, final_frames);
        char mbuf[96];
        snprintf(mbuf, sizeof mbuf, "MemoryError: out of memory (%llu bytes)\n", (unsigned long long)vm.oom_size);
        errout_str(vm, mbuf);
        return;
    }
    Value next = VAL_NONE;
    Root<Value> pnext(RootLocalTag{}, vm, next);
    const char *sep = nullptr;
    Instance *in = current_instance();
    if (in && in->attrs) {
        Value cause = VAL_NONE, ctx = VAL_NONE, sup = VAL_FALSE;
        Root<Value> pcause(RootLocalTag{}, vm, cause), pctx(RootLocalTag{}, vm, ctx), psup(RootLocalTag{}, vm, sup);
        // 异常 attrs 可能是 generic 字典：内部读按 str 键直接探测，不跑用户 __eq__/__hash__；
        // 仍每步从根槽重取 in/attrs（前面的元数据读取/字符串驻留可分配搬迁）。
        dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "__cause__"), &cause);
        in = current_instance();
        if (in && in->attrs)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "__context__"), &ctx);
        in = current_instance();
        if (in && in->attrs)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "__suppress_context__"), &sup);
        const Value ecur = pe.get();
        if (cause != VAL_NONE && cause != ecur) {
            next = pcause.get();
            sep = "The above exception was the direct cause of the following exception:";
        } else if (sup != VAL_TRUE && ctx != VAL_NONE && ctx != ecur) {
            next = pctx.get();
            sep = "During handling of the above exception, another exception occurred:";
        }
    }
    if (next != VAL_NONE && depth < 16) {
        print_exc_chain(vm, pnext.get(), nullptr, depth + 1);
        errout_str(vm, "\n");
        errout_str(vm, sep);
        errout_str(vm, "\n\n");
    }
    errout_str(vm, "Traceback (most recent call last):\n");
    const Value ev2 = pe.get(); // H-54：递归打印/用户回调后 exc 可能已搬迁，须从根槽重取
    if (final_frames) {
        errout_str(vm, final_frames);
    } else if (v_is_ptr(ev2) && v_ptr(ev2)->tt == T_INSTANCE) {
        pyl_materialize_lazy_traceback(vm, pe.get());
        const Value evm = pe.get();
        Instance *in2 = (v_is_ptr(evm) && v_ptr(evm)->tt == T_INSTANCE) ? (Instance *)v_ptr(evm) : nullptr;
        Value tbv;
        if (in2 && in2->attrs &&
            dict_get_str_internal(vm, ::pyl::root_arg(vm, in2->attrs), pyl_rstr(vm, RID_TRACEBACK), &tbv) &&
            v_is_ptr(tbv) && v_ptr(tbv)->tt == T_STR) {
            Str *s = (Str *)v_ptr(tbv);
            pyl_console_fwrite(vm.errout, s->data, s->len);
        }
    }
    const Value ev3 = pe.get();
    print_exc_line_safe(vm, ev3);
}

struct PrintExcArgs {
    Value exc;
    const char *frames;
};
static void print_exc_guarded(VM &vm, void *ud) {
    PrintExcArgs *a = (PrintExcArgs *)ud;
    print_exc_chain(vm, a->exc, a->frames, 0);
}
void print_exc_safe(VM &vm, Value exc, const char *frames) {
    Root<Value> pe(vm, exc); // 只作 pcall 窗存活根；回退文本从槽重取
    PrintExcArgs pa{exc, frames};
    Value inner_err = VAL_NONE;
    if (pyl_pcall_native(vm, print_exc_guarded, &pa, &inner_err) != 0) {
        errout_str(vm, pyl_type_name(vm, pe.get()));
        errout_str(vm, ": <exception str() failed>\n");
    }
}

struct ExitCodeArgs {
    Value code;
};
static void print_exit_code_guarded(VM &vm, void *ud) {
    ExitCodeArgs *a = (ExitCodeArgs *)ud;
    Str *s = pyl_strvalue(vm, a->code);
    if (s) {
        pyl_console_fwrite(vm.errout, s->data, s->len);
        errout_str(vm, "\n");
    }
}

// SystemExit.code → 进程退出码（CPython handle_system_exit 语义）：
// 无参/None → 0；int → int；其它类型打印 str 后按 1 退出。
int system_exit_status(VM &vm, Value exc) {
    Value args_v = VAL_UNDEF;
    if (v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE) {
        // 实例自有属性读取：兼容 shape 快速模式（attrs 为 null 时 args 在槽里）
        pyl_inst_attr_get(vm, exc, pyl_str_c(vm, "args"), &args_v);
    }
    if (args_v == VAL_UNDEF || !v_is_ptr(args_v) || v_ptr(args_v)->tt != T_TUPLE)
        return 0;
    Tuple *t = (Tuple *)v_ptr(args_v);
    if (t->len != 1)
        return 0;
    Value code = t->items[0];
    if (v_is_none(code))
        return 0;
    int64_t ic = 0;
    if (v_as_int64(vm, code, &ic))
        return (int)ic;
    Root<Value> pc(vm, code);
    ExitCodeArgs a{code};
    Value inner = VAL_NONE;
    if (pyl_pcall_native(vm, print_exit_code_guarded, &a, &inner) != 0)
        errout_str(vm, "<exception str() failed>\n");
    return 1;
}

} // namespace pyl
