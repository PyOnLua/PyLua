// rt_reflect.cpp — 反射与动态执行内置函数
#include "runtime_internal.h"

namespace pyl {

// ---------------- 反射与动态执行内建 ----
// dir / globals / vars / ascii / assert_ / compile / eval / exec。

// 当前脚本调用方的模块 env dict。
Dict *caller_env(VM &vm) {
    for (Frame *ci = vm.co->ci; ci; ci = ci->prev) {
        if (!ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION)
            continue;
        Function *fn = (Function *)v_ptr(*ci->func);
        if (fn->nupvals < 1 || !fn->upvals[0])
            continue;
        Value ev = *fn->upvals[0]->slot;
        if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT)
            return (Dict *)v_ptr(ev);
    }
    return nullptr;
}

Value n_globals(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    NARGC(nargs, 0);
    Dict *env = caller_env(vm);
    if (!env)
        pyl_error(vm, EXC_RUNTIME, "globals(): no module environment in scope");
    return v_ptrv(env);
}

Value n_locals(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    NARGC(nargs, 0);
    Frame *ci = nullptr;
    for (Frame *f = vm.co->ci; f; f = f->prev) {
        if (f->func && v_is_ptr(*f->func) && v_ptr(*f->func)->tt == T_FUNCTION && f->proto) {
            ci = f;
            break;
        }
    }
    if (!ci || (ci->proto->name && ci->proto->name->len == 8 && memcmp(ci->proto->name->data, "<module>", 8) == 0)) {
        Dict *env = caller_env(vm);
        if (!env)
            pyl_error(vm, EXC_RUNTIME, "locals(): no module environment in scope");
        return v_ptrv(pyl_new_mappingproxy(vm, env));
    }
    Proto *p = ci->proto;
    uint32_t off = 0;
    if (ci->saved_pc && p->code && ci->saved_pc >= p->code) {
        uint32_t raw = (uint32_t)(ci->saved_pc - p->code);
        off = raw > 0 ? raw - 1 : 0;
    }
    Dict *d = pyl_new_dict(vm);
    if (!p->varnames || !p->localvars) {
        for (uint32_t i = 0; i < p->nparam_names && i < p->maxstack; i++) {
            Value v = ci->base[i];
            if (v != VAL_UNDEF)
                dict_set_str_internal(vm, ::pyl::root_arg(vm, d), p->param_names[i], v);
        }
    } else {
        for (uint32_t i = 0; i < p->nlocalvars; i++) {
            const ProtoLocalVar &lv = p->localvars[i];
            if (lv.name >= p->nvarnames)
                continue;
            if (off < lv.start || off >= lv.end)
                continue;
            if (lv.reg >= p->maxstack)
                continue;
            Value v = ci->base[lv.reg];
            if (v == VAL_UNDEF)
                continue;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, d), p->varnames[lv.name], v);
        }
    }
    return v_ptrv(pyl_new_mappingproxy(vm, d));
}

// vars([obj])：无参≡globals
Value n_vars(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 0) {
        Dict *env = caller_env(vm);
        if (!env)
            pyl_error(vm, EXC_RUNTIME, "vars(): no module environment in scope");
        return v_ptrv(env);
    }
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "vars() takes at most 1 argument");
    Value v = ARG(0);
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        if (o->tt == T_INSTANCE) {
            // 经正常属性协议取 __dict__：尊重实例/类的 __getattribute__ 与 __dict__ 覆盖
            Value dv = pyl_getattr(vm, v, pyl_str_c(vm, "__dict__"));
            if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT))
                pyl_error(vm, EXC_TYPE, "vars() argument must have __dict__");
            return dv;
        }
        if (o->tt == T_MODULE)
            return v_ptrv(((Module *)o)->globals);
        if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            if (!t->dict) {
                t->dict = pyl_new_dict(vm);
                gc_barrier(vm, o, v_ptrv(t->dict)); // 首建边屏障（同上）
            }
            // vars(cls) 与 cls.__dict__ 同型：只读视图（CPython mappingproxy），每次返回新对象
            return v_ptrv(pyl_new_mappingproxy(vm, t->dict));
        }
    }
    pyl_error(vm, EXC_TYPE, "vars() argument must have __dict__");
}

// dir(obj)：聚合各命名面键为排序去重 List。
static void dir_collect(std::vector<Value> &out, Dict *d) {
    if (!d)
        return;
    for (uint32_t i = 0; i < d->esize; i++) {
        Value k = d->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        if (!(v_is_ptr(k) && v_ptr(k)->tt == T_STR))
            continue;
        out.push_back(k);
    }
}
static bool dir_str_lt(Value a, Value b) {
    Str *x = (Str *)v_ptr(a);
    Str *y = (Str *)v_ptr(b);
    uint32_t n = x->len < y->len ? x->len : y->len;
    int c = memcmp(x->data, y->data, n);
    return c ? c < 0 : x->len < y->len;
}
Value n_dir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE,
                  "dir() takes exactly 1 argument (no-argument form unsupported: no locals to enumerate)");
    Value v = ARG(0);
    std::vector<Value> ks;
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        if (o->tt == T_INSTANCE) {
            pyl_materialize_lazy_traceback(vm, v);
            pyl_inst_materialize(vm, ARG(0)); // dir() 需要合并实例属性：先物化（幂等）
            Instance *in = (Instance *)v_ptr(ARG(0));
            dir_collect(ks, in->attrs);
            for (uint32_t i = 0; i < in->type->nmro; i++)
                dir_collect(ks, in->type->mro[i]->dict);
        } else if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            for (uint32_t i = 0; i < t->nmro; i++)
                dir_collect(ks, t->mro[i]->dict);
            if (t->prim_kind != 0xFF) { // prim 类型对象：实例方法表 + 类方法 dict
                dir_collect(ks, vm.method_tables[t->prim_kind]);
                if (vm.prim_types[t->prim_kind])
                    dir_collect(ks, vm.prim_types[t->prim_kind]->dict);
            }
        } else if (o->tt == T_MODULE) {
            dir_collect(ks, ((Module *)o)->globals);
        } else if (o->tt == T_FUNCTION) {
            dir_collect(ks, ((Function *)o)->attrs); // 函数属性字典（方法表由下方内建值分支收）
        }
    }
    { // 内建值：方法表 + prim 类型类方法（int/float 无方法表则空——注册面子集）
        PrimKind k = pyl_prim_kind(vm, v);
        if (k != PK_NONE &&
            !(v_is_ptr(v) && (v_ptr(v)->tt == T_INSTANCE || v_ptr(v)->tt == T_TYPE || v_ptr(v)->tt == T_MODULE))) {
            dir_collect(ks, vm.method_tables[k]);
            if (vm.prim_types[k])
                dir_collect(ks, vm.prim_types[k]->dict);
        }
    }
    std::sort(ks.begin(), ks.end(), dir_str_lt);
    List *out = pyl_new_list(vm);
    for (size_t i = 0; i < ks.size(); i++) {
        if (i && dir_str_lt(ks[i - 1], ks[i]) == false && dir_str_lt(ks[i], ks[i - 1]) == false)
            continue;
        list_push(vm, out, ks[i]);
    }
    return v_ptrv(out);
}

// ascii(obj)：repr 后非 ASCII 码点转义（\xXX / \uXXXX / \UXXXXXXXX 小写十六进制，CPython 同形）
Value n_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Str *r = pyl_repr(vm, ARG(0));
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // 异常长跳自动反注册并释放缓冲（M14）
    uint32_t i = 0;
    while (i < r->len) {
        uint32_t adv;
        uint32_t cp = pyl_utf8_get((const uint8_t *)r->data + i, r->len - i, &adv);
        if (cp < 0x80) {
            sb.putc1(vm, r->data[i]);
        } else if (cp < 0x100) {
            sb.printfmt(vm, "\\x%02x", cp);
        } else if (cp < 0x10000) {
            sb.printfmt(vm, "\\u%04x", cp);
        } else {
            sb.printfmt(vm, "\\U%08x", cp);
        }
        i += adv;
    }
    Value _sb_r = v_ptrv(sb.finish(vm, false));
    return _sb_r;
}

// assert_(v[, msg])——Lua assert 函数语义（Python 生态口径）。
Value n_assert(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (pyl_truthy(vm, ARG(0)))
        return ARG(0);
    if (nargs >= 2 && !v_is_none(ARG(1))) {
        Value m = ARG(1);
        Value base;
        if (v_is_ptr(m) && v_ptr(m)->tt == T_INSTANCE &&
            dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "BaseException"), &base) &&
            isinstance_impl(vm, m, base)) {
            pyl_throw(vm, m); // Lua：错误值原样上抛（m 驻调用方实参区=已生根）
        }
        Str *s = pyl_strvalue(vm, m);
        pyl_error(vm, EXC_ASSERT, "%s", s->data);
    }
    pyl_error(vm, EXC_ASSERT, "assertion failed!");
}

// 编译失败 → 脚本层 SyntaxError（_prelude 类；pyl_compile 已打 stderr 诊断，异常只携粗粒度消息）。
static void raise_syntax(VM &vm, const char *chunk) {
    Value cls;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "SyntaxError"), &cls) && v_is_ptr(cls) &&
        v_ptr(cls)->tt == T_TYPE) {
        char msg[96];
        snprintf(msg, sizeof msg, "invalid syntax (%s)", chunk);
        Value arg = v_ptrv(pyl_str_c(vm, msg));
        Value exc = pyl_call(vm, cls, &arg, 1);
        pyl_throw(vm, exc);
    }
    pyl_error(vm, EXC_VALUE, "SyntaxError: compilation failed (%s)", chunk);
}

// eval/exec 公共段：源（str 按 mode 即时编译 / 编译产物函数校验）+ env 解析（globals 须 dict，缺省=调用方模块 env；无
// locals 参数——Proto 无局部名表，公开差异记档）。GC：gc_alloc 不触发回收（回收仅在显式 gc_check 点）——proto/fn/env 间的
// C 局部窗口安全；pyl_call 压参后 fn 及其引用链驻栈生根
static Proto *eval_src_or_fn(VM &vm, Value srcv, bool eval_mode, const char *chunk) {
    if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_STR) {
        Str *src = (Str *)v_ptr(srcv);
        std::string source(src->data, src->len);
        if (eval_mode) {
            // 行尾注释需要换行才能不吞右括号；无注释时保持原单行包裹（错误行号/文案与旧golden一致）。
            const bool tail_comment = !source.empty() && source.back() != '\n' && source.find('#') != std::string::npos;
            source = "return (" + source + (tail_comment ? "\n)" : ")");
        }
        return pyl_compile(vm, source.data(), (uint32_t)source.size(), chunk, "__main__", eval_mode);
    }
    if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_FUNCTION) {
        Function *fn = (Function *)v_ptr(srcv);
        // 仅收编译产物（模块顶层闭包 nupvals==1）：普通用户函数 proto 可有额外捕获 upval，pyl_make_module_fn 造 1-upval
        // 壳执行会 OOB 读
        if (fn->nupvals != 1 || !fn->p || fn->p->nupvals != 1)
            pyl_error(vm, EXC_TYPE, "argument must be a compiled chunk or str");
        return fn->p;
    }
    pyl_error(vm, EXC_TYPE, "argument must be a str or compiled chunk");
}
static Dict *eval_env(VM &vm, Value gv) {
    if (v_is_none(gv)) {
        Dict *env = caller_env(vm);
        if (!env)
            pyl_error(vm, EXC_RUNTIME, "no module environment in scope");
        return env;
    }
    if (!(v_is_ptr(gv) && v_ptr(gv)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "globals must be a dict");
    return (Dict *)v_ptr(gv);
}

// compile(source, filename, mode) → 零参模块函数（env=新空 dict；eval/exec 以"同一 Proto 换 env 重建"复执行——code 对象
// env 无关性）。三参必填（CPython 同型签名）。mode：'exec' / 'eval'（单表达式）/ 'single'（≡exec，REPL 交互语义不提供）
Value n_compile(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "compile() filename must be a str");
    if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "compile() mode must be a str");
    const char *chunk = ((Str *)v_ptr(ARG(1)))->data;
    const char *mode = ((Str *)v_ptr(ARG(2)))->data;
    bool is_eval = !strcmp(mode, "eval");
    if (!is_eval && strcmp(mode, "exec") && strcmp(mode, "single"))
        pyl_error(vm, EXC_VALUE, "compile() mode must be 'exec', 'eval' or 'single'");
    Proto *p = eval_src_or_fn(vm, ARG(0), is_eval, chunk);
    if (!p)
        raise_syntax(vm, chunk);
    // p 与 env 到入闭包（pyl_make_module_fn）之间只有分配——不是 GC 点，无需 pin
    Dict *env = pyl_new_dict(vm);
    Value r = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
    return r;
}

// eval(src|fn[, globals])——单表达式求值，返回表达式值
Value n_eval(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "eval() takes at most 2 arguments (locals not supported)");
    Proto *p = eval_src_or_fn(vm, ARG(0), true, "<string>");
    if (!p)
        raise_syntax(vm, "<string>");
    RootScope scope(vm);
    // p 跨 eval_env（实参映射的拷贝可重入）；env 跨下面的脚本调用
    scope.pin(v_ptrv(p));
    Dict *env = eval_env(vm, nargs >= 2 ? ARG(1) : VAL_NONE);
    scope.pin(v_ptrv(env));
    Value r = pyl_call(vm, pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env)), nullptr, 0);
    return r;
}

// exec(src|fn[, globals])——语句执行，弃返回值（CPython 同返 None）
Value n_exec(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "exec() takes at most 2 arguments (locals not supported)");
    Proto *p = eval_src_or_fn(vm, ARG(0), false, "<string>");
    if (!p)
        raise_syntax(vm, "<string>");
    RootScope scope(vm);
    // p 跨 eval_env（实参映射的拷贝可重入）；env 跨下面的脚本调用
    scope.pin(v_ptrv(p));
    Dict *env = eval_env(vm, nargs >= 2 ? ARG(1) : VAL_NONE);
    scope.pin(v_ptrv(env));
    pyl_call(vm, pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env)), nullptr, 0);
    return VAL_NONE;
}

// breakpoint() / sys.breakpointhook：PYTHONBREAKPOINT=0 关闭；否则调用 breakpointhook(*args, **kwds)
Value n_breakpoint(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *bp = getenv("PYTHONBREAKPOINT");
    if (bp && strcmp(bp, "0") == 0)
        return VAL_NONE;
    Value sv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) || !v_is_ptr(sv) ||
        v_ptr(sv)->tt != T_MODULE)
        return VAL_NONE;
    Value hook;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(sv))->globals), pyl_str_c(vm, "breakpointhook"), &hook))
        return VAL_NONE;
    Value *args = nargs > 0 ? &vm.co->vs.slots[args_base] : nullptr;
    return pyl_call_kw(vm, hook, args, (uint32_t)nargs, kw);
}
// maybe-reentrant: pyl_import_module/pyl_call 可执行模块/用户代码；modname 由 import 入口内部锚根。
Value sy_breakpointhook(VM &vm, uint32_t, int, Handle<Dict>) {
    Str *modname = pyl_str_c(vm, "pdb");
    Module *m = pyl_import_module(vm, modname);
    Value f;
    if (!m || !dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "set_trace"), &f))
        return VAL_NONE;
    return pyl_call(vm, f, nullptr, 0);
}


} // namespace pyl
