// prelude.cpp — 预置脚本装载：builtins 异常类层级（_prelude）+ 脚本标准库模块。

#include "../core/fs_path.h"
#include "../pyl.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace pyl {

// 内嵌挂接 = 双层守卫：须显式定义 PYLUA_EMBED_STDLIB（./build.sh <mode> embed）且 .inc 在位。
#ifdef PYLUA_EMBED_STDLIB
#if __has_include("prelude_src.inc")
#include "prelude_src.inc" // 可选内嵌构建（tools/embed_stdlib.py gen 产物；勿手改）
#else
#error "PYLUA_EMBED_STDLIB defined but src/runtime/prelude_src.inc is missing — run: python tools/embed_stdlib.py gen"
#endif
#else
// 默认构建（无内嵌）：恒 miss → 文件装载
static int pyl_embedded_std(const char *, int *, const char **, uint32_t *, const unsigned char **, uint32_t *) {
    return 0;
}
#endif

// ---- sys.path → 查找根（import.cpp 同源语义的轻量副本：bootstrap 期与pyl_load_stdlib 后期调用共用——读活表，PYLUAPATH
// 拆分项/宿主注入即时生效）
static bool stdlib_is_plz(const std::string &r) {
    if (r.size() < 4)
        return false;
    const char *e = r.c_str() + r.size() - 4;
    if (e[0] != '.' || (e[1] | 32) != 'p' || (e[2] | 32) != 'l' || (e[3] | 32) != 'z')
        return false;
    std::error_code ec;
    return fs::is_regular_file(fs_path_of(r), ec);
}

// stdlib/prelude 只从可信绝对根装载：cwd 下同名 _prelude.pyl/os.pyl 不得劫持。
static bool trusted_stdlib_root(const std::string &r) {
    if (r.empty())
        return false;
#ifdef _WIN32
    // C:\... 才算绝对；"C:foo"/"C:." 是盘符相对路径，不得作为可信 stdlib 根。
    if (r.size() >= 3 && r[1] == ':' && (r[2] == '\\' || r[2] == '/'))
        return true;
    if (r.size() >= 2 && r[0] == '\\' && r[1] == '\\')
        return true; // UNC
    return r[0] == '/' || r[0] == '\\';
#else
    return r[0] == '/';
#endif
}

static void stdlib_roots(VM &vm, std::vector<std::string> &roots) {
    Value sv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) && v_is_ptr(sv) &&
        v_ptr(sv)->tt == T_MODULE) {
        Value pv;
        Module *sm = (Module *)v_ptr(sv);
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, sm->globals), pyl_str_c(vm, "path"), &pv) && v_is_ptr(pv) &&
            v_ptr(pv)->tt == T_LIST) {
            List *path = (List *)v_ptr(pv);
            for (uint32_t i = 0; i < path->size; i++) {
                Value e = path->items[i];
                if (v_is_ptr(e) && v_ptr(e)->tt == T_STR && ((Str *)v_ptr(e))->len) {
                    std::string r(((Str *)v_ptr(e))->data, ((Str *)v_ptr(e))->len);
                    if (trusted_stdlib_root(r))
                        roots.push_back(r);
                }
            }
        }
    }
    if (roots.empty() && vm.script_dir && *vm.script_dir) { // 兜底也必须是绝对路径
        std::string r(vm.script_dir);
        if (trusted_stdlib_root(r))
            roots.push_back(r);
    }
}

struct CachedStdPlc {
    fs::file_time_type mtime{};
    std::vector<uint8_t> bytes;
};
static std::mutex g_std_plc_mu;
static std::unordered_map<std::string, CachedStdPlc> g_std_plc_cache;

// 文件探测：各 root 下优先新鲜 <stem>.plc（mtime >= .pyl 或仅有 .plc）→ 反序列化，
// 否则/失败回落 <stem>.pyl 编译（坏/陈旧 .plc 自愈）；命中时 *file = 命中路径（模块 __file__ 用）
static Proto *probe_stdlib_file(VM &vm, const char *stem, const char *chunk, const char *modname, std::string *file) {
    std::vector<std::string> roots;
    stdlib_roots(vm, roots);
    RawBufOwner bo;
    bo.vm = &vm;
    auto load_buf = [&](char *buf, uint32_t len, bool is_pyl, const std::string &ent,
                        const std::string &r) -> Proto * {
        bo.p = buf;
        Proto *p = nullptr;
        if (is_pyl) { // .pyl 源码
            p = pyl_compile(vm, buf, len, chunk, modname);
            if (!p) {
                gc_block_free(vm, buf, 0);
                bo.p = nullptr;
                fprintf(stderr, "pylua: FATAL std module '%s' compilation failed (%s)\n", stem, ent.c_str());
                abort();
            }
        } else { // .plc 字节码：module_name 重锚（pyluac 恒盖 "__main__"）
            p = pyl_deserialize_buf(vm, (const uint8_t *)buf, len, ent.c_str());
            if (p) {
                p->module_name = pyl_str_c(vm, modname);
                gc_barrier(vm, (GCObject *)p, v_ptrv(p->module_name)); // 清扫期 Proto 为 OLD、名字可为幼年
            }
        }
        gc_block_free(vm, buf, 0);
        buf = nullptr;
        bo.p = nullptr;
        if (p && file)
            *file = r + "/" + ent;
        return p;
    };
    std::string pyl_ent = std::string(stem) + ".pyl";
    std::string plc_ent = std::string(stem) + ".plc";
    for (auto &r : roots) { // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
        bool z = stdlib_is_plz(r);
        if (!z) {
            std::error_code ec;
            bool have_pyl = fs::is_regular_file(fs_path_of(r + "/" + pyl_ent), ec);
            ec.clear();
            bool have_plc = fs::is_regular_file(fs_path_of(r + "/" + plc_ent), ec);
            if (have_plc) {
                std::error_code ec1;
                auto tp = fs::last_write_time(fs_path_of(r + "/" + plc_ent), ec1);
                bool fresh = !ec1;
                if (fresh && have_pyl) {
                    std::error_code ec2;
                    auto ty = fs::last_write_time(fs_path_of(r + "/" + pyl_ent), ec2);
                    fresh = !ec2 && tp >= ty;
                }
                if (fresh) {
                    const std::string full_plc = r + "/" + plc_ent;
                    std::vector<uint8_t> cached_bytes;
                    {
                        std::lock_guard<std::mutex> lk(g_std_plc_mu);
                        auto it = g_std_plc_cache.find(full_plc);
                        if (it != g_std_plc_cache.end() && it->second.mtime == tp)
                            cached_bytes = it->second.bytes;
                    }
                    if (!cached_bytes.empty()) {
                        Proto *p = pyl_deserialize_buf(vm, cached_bytes.data(), (uint32_t)cached_bytes.size(),
                                                       plc_ent.c_str());
                        if (p) {
                            p->module_name = pyl_str_c(vm, modname);
                            gc_barrier(vm, (GCObject *)p, v_ptrv(p->module_name));
                            if (file)
                                *file = full_plc;
                            return p;
                        }
                    }
                    uint32_t len = 0;
                    char *buf = pyl_read_file(&vm, full_plc.c_str(), &len);
                    if (buf) {
                        std::vector<uint8_t> raw_copy((const uint8_t *)buf, (const uint8_t *)buf + len);
                        Proto *p = load_buf(buf, len, false, plc_ent, r);
                        if (p) {
                            std::lock_guard<std::mutex> lk(g_std_plc_mu);
                            g_std_plc_cache[full_plc] = CachedStdPlc{tp, std::move(raw_copy)};
                            return p;
                        }
                    }
                }
            }
            if (have_pyl) {
                uint32_t len = 0;
                char *buf = pyl_read_file(&vm, (r + "/" + pyl_ent).c_str(), &len);
                if (buf)
                    return load_buf(buf, len, true, pyl_ent, r);
            }
        } else {
            // zip：无 mtime 可比，先试 .plc 再 .pyl（与内嵌 .plc 优先口径一致）
            for (int k = 0; k < 2; k++) {
                const std::string &ent = k == 0 ? plc_ent : pyl_ent;
                uint32_t len = 0;
                char *buf = pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &len);
                if (!buf)
                    continue;
                Proto *p = load_buf(buf, len, k == 1, ent, r);
                if (p)
                    return p;
            }
        }
    }
    return nullptr;
}

// 统一解析链（先到先用）：内嵌 PLC →（deser 失败自愈降级）内嵌 SRC → 文件探测。
// file：文件形态命中时带出落盘路径（内嵌形态不写——无磁盘文件，模块不设 __file__）
static Proto *resolve_std_proto(VM &vm, const char *stem, const char *chunk, const char *modname, std::string *file) {
    const char *esrc = nullptr;
    uint32_t elen = 0;
    const unsigned char *eplc = nullptr;
    uint32_t eplen = 0;
    // 顶层预置模块（_prelude/threads）不是包；is_pkg 传 nullptr（生成器内部判空）。
    int kind = pyl_embedded_std(stem, nullptr, &esrc, &elen, &eplc, &eplen);
    if (kind == 2) {
        Proto *q = pyl_deserialize_buf(vm, eplc, eplen, chunk);
        if (q) {
            q->module_name = pyl_str_c(vm, modname);
            gc_barrier(vm, (GCObject *)q, v_ptrv(q->module_name)); // 清扫期 Proto 为 OLD、名字可为幼年
            return q;
        }
        // 坏内嵌 .plc 自愈：降级 SRC / 文件
    }
    if (kind == 1) {
        Proto *p = pyl_compile(vm, esrc, elen, chunk, modname);
        if (!p) {
            fprintf(stderr, "pylua: FATAL embedded std '%s' compilation failed\n", stem);
            abort();
        }
        return p;
    }
    return probe_stdlib_file(vm, stem, chunk, modname, file);
}

// builtins 异常类层级（_prelude）：类定义/args/__str__/继承链全在脚本层
// ============================================================
void rt_run_prelude(VM &vm) {
    if (getenv("PYLUA_NO_PRELUDE"))
        return; // 调试开关：跳过 prelude（异常类不可用）
    if (vm.exc_types[EXC_BASE])
        return; // 幂等（pyl_load_stdlib 重入）
    Proto *p = resolve_std_proto(vm, "_prelude", "<prelude>", "__prelude__", nullptr);
    if (!p) {
        // 裸 VM：无异常类（首个 raise 即崩）。stderr 提示部署形态。
        fprintf(stderr, "pylua: stdlib not found on sys.path (bare VM; place Lib/ beside "
                        "the executable, set PYLUAPATH, or build embedded: ./build.sh release embed)\n");
        return;
    }
    // 环境直接绑定 builtins：类定义落入内建命名空间。
    // p 到挂入 fn->p 前只有分配；fn 在 pyl_call 入口压栈成根。
    Function *fn = (Function *)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue *));
    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function)); // 数组指针先定（后经它预清）
    fn->p = nullptr;
    fn->nupvals = 0; // 计数字段先行归零（垃圾上界=trav 越界读；upvals[0] 预空配 trav 判空）
    fn->upvals[0] = nullptr;
    fn->p = p;
    fn->nupvals = 1;
    fn->defaults = nullptr;
    fn->kw_defaults = nullptr; // 字段不归零：漏初始化 = bind_args 解引用垃圾指针（本轮教训）
    fn->attrs = nullptr;       // 函数属性字典：惰性建（同上，不归零即垃圾指针）
    fn->slots = nullptr;       // 槽位属性覆写：惰性建（同上）
    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function));
    Upvalue *u = (Upvalue *)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
    u->closed = v_ptrv(vm.builtins);
    gc_barrier(vm, (GCObject *)u, u->closed); // 清扫期 Upvalue 为 OLD：幼年 builtins 边须入记忆集
    u->slot = &u->closed;
    u->next_open = nullptr;
    fn->upvals[0] = u;                             // u 已链入 fn——无中间分配点，无需单独 pin
    gc_barrier(vm, (GCObject *)fn, v_ptrv(u));     // fn 可为 OLD（清扫期）：幼年 Upvalue 边须入记忆集
    gc_barrier(vm, (GCObject *)fn, v_ptrv(fn->p)); // 同上：p 可为幼年 Proto
    pyl_call(vm, v_ptrv(fn), nullptr, 0);
    static const struct {
        ExcKind k;
        const char *name = nullptr;
    } EXC_MAP[] = {
        {EXC_BASE, "BaseException"},
        {EXC_EXCEPTION, "Exception"},
        {EXC_TYPE, "TypeError"},
        {EXC_VALUE, "ValueError"},
        {EXC_NAME, "NameError"},
        {EXC_ATTRIBUTE, "AttributeError"},
        {EXC_KEY, "KeyError"},
        {EXC_INDEX, "IndexError"},
        {EXC_ZERODIV, "ZeroDivisionError"},
        {EXC_OVERFLOW, "OverflowError"},
        {EXC_ARITH, "ArithmeticError"},
        {EXC_STOPITER, "StopIteration"},
        {EXC_RUNTIME, "RuntimeError"},
        {EXC_ASSERT, "AssertionError"},
        {EXC_IO, "OSError"},
        {EXC_IMPORT, "ImportError"},
        {EXC_LOOKUP, "LookupError"},
        {EXC_UNICODE_ENC, "UnicodeEncodeError"},
        {EXC_UNICODE_DEC, "UnicodeDecodeError"},
        {EXC_MEMORY, "MemoryError"},
        {EXC_NOT_IMPL, "NotImplementedError"}, // 本次轮 memoryview：多维子视图/不支持格式
        {EXC_BUFFER, "BufferError"},           // 本次轮 memoryview：bytearray 导出计数门禁
        // OSError 细分子类：类本体 _prelude 已有——这里只登记 exc_types 查表项（native pyl_os_error 按 errno 选类用）
        {EXC_FILENOTFOUND, "FileNotFoundError"},
        {EXC_FILEEXISTS, "FileExistsError"},
        {EXC_PERMISSION, "PermissionError"},
        {EXC_INTERRUPT, "InterruptedError"},
        {EXC_ISADIR, "IsADirectoryError"},
        {EXC_NOTADIR, "NotADirectoryError"},
        {EXC_CHILDPROCESS, "ChildProcessError"},
        {EXC_PROCESSLOOKUP, "ProcessLookupError"},
        {EXC_BROKENPIPE, "BrokenPipeError"},
        {EXC_CONNRESET, "ConnectionResetError"},
        {EXC_CONNABORTED, "ConnectionAbortedError"},
        {EXC_CONNREFUSED, "ConnectionRefusedError"},
        {EXC_BLOCKINGIO, "BlockingIOError"},
        {EXC_TIMEOUT, "TimeoutError"},
        {EXC_EOF, "EOFError"},
        {EXC_SYSTEMEXIT, "SystemExit"},
        {EXC_RECURSION, "RecursionError"},      // P0：深度/重入/栈预算守卫
        {EXC_KEYBOARDINT, "KeyboardInterrupt"}, // SIGINT 安全点（独立于 OSError 族 InterruptedError）
    };
    for (auto &e : EXC_MAP) {
        Value v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, e.name), &v) && v_is_ptr(v) &&
            v_ptr(v)->tt == T_TYPE) {
            vm.exc_types[e.k] = (Type *)v_ptr(v);
        } else {
            fprintf(stderr, "pylua: FATAL prelude missing exception class %s\n", e.name);
            abort();
        }
    }
    // 默认异常构造快路判据：BaseException.__init__（脚本层 def __init__(self,*args): self.args = args）
    if (vm.exc_types[EXC_BASE] && vm.exc_types[EXC_BASE]->dict) {
        Value di = VAL_UNDEF;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.exc_types[EXC_BASE]->dict), pyl_rstr(vm, RID_INIT), &di))
            vm.exc_default_init = di;
    }
    // OSError errno→子类映射表：CPython errnomap 同表（CRT errno 键、prelude 类对象值）。
    {
        static const struct {
            int eno;
            ExcKind k;
        } ERRNOMAP[] = {
            {ENOENT, EXC_FILENOTFOUND},      {EEXIST, EXC_FILEEXISTS},    {EACCES, EXC_PERMISSION},
            {EPERM, EXC_PERMISSION},         {EINTR, EXC_INTERRUPT},      {EISDIR, EXC_ISADIR},
            {ENOTDIR, EXC_NOTADIR},          {ECHILD, EXC_CHILDPROCESS},  {ESRCH, EXC_PROCESSLOOKUP},
            {EPIPE, EXC_BROKENPIPE},         {ECONNRESET, EXC_CONNRESET}, {ECONNABORTED, EXC_CONNABORTED},
            {ECONNREFUSED, EXC_CONNREFUSED}, {EAGAIN, EXC_BLOCKINGIO},    {EALREADY, EXC_BLOCKINGIO},
            {EINPROGRESS, EXC_BLOCKINGIO},   {ETIMEDOUT, EXC_TIMEOUT},
        };
        Dict *m = pyl_new_dict(vm);
        for (auto &e : ERRNOMAP) {
            Type *t = vm.exc_types[e.k];
            if (t)
                dict_set(vm, ::pyl::root_arg(vm, m), pyl_int(vm, e.eno), v_ptrv(t));
        }
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__os_errnomap__"), v_ptrv(m));
    }
    // 类型标志轮：内建异常类与 ellipsis 在 CPython 是静态类型
    {
        Type *base_exc = vm.exc_types[EXC_BASE];
        for (uint32_t i = 0; i < vm.builtins->esize; i++) { // 🔴esize 非 ecap：ecap 尾段是未初始化
            if (vm.builtins->entries[i].k == VAL_UNDEF)
                continue;                         // 垃圾槽（gc_alloc 不清零）
            Value cv = vm.builtins->entries[i].v; // 读垃圾 Entry 在子 VM 堆上必炸
            if (!(v_is_ptr(cv) && v_ptr(cv)->tt == T_TYPE))
                continue;
            Type *t = (Type *)v_ptr(cv);
            bool is_exc = false;
            for (uint32_t m = 0; m < t->nmro; m++)
                if (t->mro[m] == base_exc) {
                    is_exc = true;
                    break;
                }
            if (is_exc)
                t->tp_flags = 1073763586;
        }
        // ellipsis：类名在 prelude 里已 del——经 Ellipsis 单例反查其类型；
        // 另存内部 builtin 槽供 `...` 字面量使用（GETGLOBAL 查找，不惧全局 Ellipsis 遮蔽）。
        Value ev;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "Ellipsis"), &ev)) {
            if (v_is_ptr(ev) && v_ptr(ev)->tt == T_INSTANCE)
                ((Instance *)v_ptr(ev))->type->tp_flags = 4354;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "<ellipsis>"), ev);
        }
    }
    // 预置 MemoryError 单例：分配器失败时零分配直抛（pyl_throw_oom）——现场构造异常在硬 OOM 下再分配即败。
    if (!v_is_ptr(vm.mem_err))
        vm.mem_err = pyl_make_exc(vm, EXC_MEMORY, "out of memory");
    // NotImplemented 单例：prelude 以脚本类 NotImplementedType 的唯一实例落入builtins
    vm.not_impl = VAL_NONE;
    dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "NotImplemented"), &vm.not_impl);
    // <late-default> 单例：取回后从 builtins 移除，仅通过 __defaults__/__kwdefaults__/inspect.LATE_DEFAULT 暴露
    vm.late_default = VAL_NONE;
    {
        Root<Str> ldk(vm, pyl_str_c(vm, "__late_default__"));
        dict_get(vm, ::pyl::root_arg(vm, vm.builtins), ldk.value(), &vm.late_default);
        dict_del(vm, ::pyl::root_arg(vm, vm.builtins), ldk.value());
    }

    // 注册 builtins 模块（sys.modules['builtins']；globals 指向 vm.builtins，属性写删只读）
    {
        Module *bm = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        bm->name = nullptr;
        bm->globals = nullptr;
        Str *bname = pyl_str_c(vm, "builtins");
        bm->name = bname;
        gc_barrier(vm, (GCObject *)bm, v_ptrv(bname));
        bm->globals = vm.builtins;
        gc_barrier(vm, (GCObject *)bm, v_ptrv(vm.builtins));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), bname, v_ptrv(bm));
    }
}

// 脚本标准库模块：以独立模块 env 编译/反序列化执行——与用户 .pyl 同一条语义路径（生成器/闭包/装饰器均可用）。
// ============================================================
static Module *exec_std_module(VM &vm, const char *name, Proto *p, const char *file = nullptr, bool is_pkg = false) {
    // 装载器挂根（作用域统一回收，import.cpp exec_module_proto 同型）：p 裸传参
    RootScope scope(vm);
    scope.pin(v_ptrv(p));
    Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
    scope.pin(v_ptrv(m));
    m->name = nullptr;
    m->globals = nullptr;
    auto setg = [&](const char *kn, Value vv) { // 临时键进作用域
        Str *k = pyl_str_c(vm, kn);
        scope.pin(v_ptrv(k));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), k, vv);
    };
    m->name = pyl_str_c(vm, name);
    if (m->name)
        gc_barrier(vm, (GCObject *)m, v_ptrv(m->name)); // Module 出生即 OLD、name 可为幼年（L10）
    m->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals)); // 清扫期 Module 出生即 OLD
    setg("__name__", v_ptrv(m->name));
    if (is_pkg) {
        // 内嵌包无磁盘目录：__path__ 只作“包识别”标记（n_import_from/frame_module/pkgutil），
        // 子模块仍经内嵌表按点分名装载，不做目录枚举。
        std::string rel(name);
        for (char &c : rel)
            if (c == '.')
                c = '/';
        std::string pdir = "<embedded>/" + rel;
        Str *pd = pyl_str_c(vm, pdir.c_str());
        if (pd) {
            scope.pin(v_ptrv(pd));
            setg("__path__", v_ptrv(pd));
        }
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), m->name, v_ptrv(m)); // 注册先于执行（循环导入）
    struct StdModRollback {
        VM *vm = nullptr;
        Module *m = nullptr;
        RootScope *rs = nullptr;
        RootScope::Slot parent_slot{0};
        bool has_parent = false;
        RootScope::Slot pseg_slot{0};
        ~StdModRollback() {
            if (!vm || !m)
                return;
            // 析构可能在异常展开期运行：清理失败/重入抛错不得逸出（否则 std::terminate）。
            try {
                Value cur;
                Str *name = m->name;
                if (name && dict_get_str_internal(*vm, ::pyl::root_arg(*vm, vm->modules), name, &cur) && v_is_ptr(cur) &&
                    v_ptr(cur) == (GCObject *)m)
                    dict_del_str_internal(*vm, ::pyl::root_arg(*vm, vm->modules), name);
                if (rs && has_parent) {
                    // parent 与 pseg 从根槽每次重取（GC 搬迁/回收后裸指针可能失效；H25）。
                    Value pv = rs->get(parent_slot);
                    Value segv = rs->get(pseg_slot);
                    if (v_is_ptr(pv) && v_ptr(pv)->tt == T_MODULE && v_is_ptr(segv) && v_ptr(segv)->tt == T_STR) {
                        Module *parent = (Module *)v_ptr(pv);
                        Str *pseg = (Str *)v_ptr(segv);
                        if (dict_get_str_internal(*vm, ::pyl::root_arg(*vm, parent->globals), pseg, &cur) && v_is_ptr(cur) &&
                            v_ptr(cur) == (GCObject *)m)
                            dict_del_str_internal(*vm, ::pyl::root_arg(*vm, parent->globals), pseg);
                    }
                }
            } catch (...) {
            }
        }
    };
    StdModRollback mod_rb;
    mod_rb.vm = &vm;
    mod_rb.m = m;
    mod_rb.rs = &scope;
    { // 父包挂接：a.b 加载后包 a 获得属性 b（与 import.cpp exec_module_proto 同型）
        std::string full(name);
        size_t dot = full.rfind('.');
        if (dot != std::string::npos && dot > 0) {
            std::string parent = full.substr(0, dot);
            std::string seg = full.substr(dot + 1);
            Value pv;
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, parent.c_str()), &pv) && v_is_ptr(pv) &&
                v_ptr(pv)->tt == T_MODULE) {
                Str *ps = pyl_str_c(vm, seg.c_str());
                if (ps) {
                    mod_rb.pseg_slot = scope.slot(v_ptrv(ps));
                    mod_rb.parent_slot = scope.slot(pv);
                    mod_rb.has_parent = true;
                    pyl_setattr(vm, scope.get(mod_rb.parent_slot), (Str *)v_ptr(scope.get(mod_rb.pseg_slot)), v_ptrv(m));
                }
            }
        }
    }
    if (file) { // __file__：仅文件形态（内嵌构建无磁盘文件 → 不设，CPython 冻结模块同型）
        Str *f = pyl_str_abs_path(vm, file);
        if (f) {
            scope.pin(v_ptrv(f));
            setg("__file__", v_ptrv(f));
        }
    }
    Function *fn = (Function *)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue *));
    scope.pin(v_ptrv(fn));
    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function)); // 数组指针先定（后经它预清）
    fn->p = nullptr;
    fn->nupvals = 0; // 计数字段先行归零（垃圾上界=trav 越界读；upvals[0] 预空配 trav 判空）
    fn->upvals[0] = nullptr;
    fn->p = p;
    fn->nupvals = 1;
    fn->defaults = nullptr;
    fn->kw_defaults = nullptr;
    fn->attrs = nullptr; // 函数属性字典：惰性建
    fn->slots = nullptr; // 槽位属性覆写：惰性建
    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function));
    Upvalue *u = (Upvalue *)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
    u->closed = v_ptrv(m->globals);
    gc_barrier(vm, (GCObject *)u, u->closed); // 清扫期 Upvalue 为 OLD、globals 可为幼年
    u->slot = &u->closed;
    u->next_open = nullptr;
    fn->upvals[0] = u;
    gc_barrier(vm, (GCObject *)fn, v_ptrv(u));     // fn 可为 OLD（清扫期）：幼年 Upvalue 边须入记忆集
    gc_barrier(vm, (GCObject *)fn, v_ptrv(fn->p)); // 同上：p 可为幼年 Proto
    pyl_call(vm, v_ptrv(fn), nullptr, 0);
    mod_rb.vm = nullptr;
    return m; // m 已注册 modules、fn 执行毕——作用域出口统一回收
}

// 名字 → 统一解析链 → 注册执行；未命中（内嵌/文件皆无）返回 nullptr
static Module *run_script_module(VM &vm, const char *name) {
    char chunk[64];
    snprintf(chunk, sizeof(chunk), "<std:%s>", name);
    std::string file; // 文件形态标准库模块的命中路径（内嵌形态保持为空）
    Proto *p = resolve_std_proto(vm, name, chunk, name, &file);
    if (!p)
        return nullptr;
    return exec_std_module(vm, name, p, file.empty() ? nullptr : file.c_str());
}

// 懒载内嵌回退：embed 构建下 LAZY 名单模块/包（threads、db.dbapi…）无磁盘文件也可 import。
// 支持点分名：先递归确保父包；包条目（is_pkg）由 exec_std_module 设 __path__ 并挂父属性。
Module *pyl_import_embedded(VM &vm, const char *stem) {
    if (!stem || !*stem)
        return nullptr;
    // 已加载（重复 import / 父链递归）
    {
        Value cached;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, stem), &cached) && v_is_ptr(cached) &&
            v_ptr(cached)->tt == T_MODULE)
            return (Module *)v_ptr(cached);
    }
    std::string full(stem);
    std::string parent;
    size_t dot = full.rfind('.');
    if (dot != std::string::npos && dot > 0) {
        // 父包先行：import.cpp 的父包回退可能直接传 db.drivers（祖父包尚未导入）
        parent = full.substr(0, dot);
        Value pv;
        if (!(dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, parent.c_str()), &pv) && v_is_ptr(pv) &&
              v_ptr(pv)->tt == T_MODULE)) {
            if (!pyl_import_embedded(vm, parent.c_str()))
                return nullptr;
        }
    }
    const char *esrc = nullptr;
    uint32_t elen = 0;
    const unsigned char *eplc = nullptr;
    uint32_t eplen = 0;
    int is_pkg = 0;
    int kind = pyl_embedded_std(stem, &is_pkg, &esrc, &elen, &eplc, &eplen);
    if (kind == 0)
        return nullptr;
    char chunk[80];
    snprintf(chunk, sizeof chunk, "<std:%s>", stem);
    // 包与文件包一致：module_name 加尾点（相对导入定基/包识别）
    std::string mn = full;
    if (is_pkg)
        mn.push_back('.');
    if (kind == 2) {
        Proto *q = pyl_deserialize_buf(vm, eplc, eplen, chunk);
        if (q) {
            q->module_name = pyl_str_c(vm, mn.c_str());
            gc_barrier(vm, (GCObject *)q, v_ptrv(q->module_name)); // 清扫期 Proto 为 OLD、名字可为幼年
            return exec_std_module(vm, stem, q, nullptr, is_pkg != 0);
        }
        // 坏内嵌 .plc 自愈：降级 SRC（与 resolve_std_proto 同契约）
    }
    // 纯字节码内嵌（kind == 2 且无源码）而字节码读不出：没有源码可退。返回空 → 调用方按"找不到模块"处理
    if (!esrc) {
        fprintf(stderr, "pylua: embedded std '%s': bytecode unreadable, no source fallback\n", stem);
        return nullptr;
    }
    Proto *p = pyl_compile(vm, esrc, elen, chunk, mn.c_str());
    if (!p) {
        fprintf(stderr, "pylua: FATAL embedded std '%s' compilation failed\n", stem);
        abort();
    }
    return exec_std_module(vm, stem, p, nullptr, is_pkg != 0);
}

// 脚本标准库装载。全部脚本模块一律懒载
void rt_run_script_modules(VM &vm) { (void)vm; }

// threads 懒加载入口（import.cpp 挂点）：解析 threads 脚本 + 注入 natives。
void pyl_run_threads_module(VM &vm) {
    if (getenv("PYLUA_NO_PRELUDE"))
        return;
    Value mv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "threads"), &mv))
        return; // 已加载
    Module *m = run_script_module(vm, "threads");
    if (m)
        rt_register_threads(vm);
}

// 宿主补装载：vm_create 期 bootstrap 找不到 stdlib（移动端随包资源位、自定义 Lib 布局）时
void pyl_load_stdlib(VM &vm) {
    rt_run_prelude(vm);
    rt_run_script_modules(vm);
}

} // namespace pyl
