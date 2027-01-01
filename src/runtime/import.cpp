// import.cpp — 模块加载：sys.path 查找（目录与 .plz zip
// 归档对称）、.pyl/.plc/.pil三轮探测、模块缓存、循环导入（部分初始化模块）。

#include "../core/fs_path.h"
#include "../pyl.h"
#include <errno.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <direct.h> // _getcwd（模块 __file__ 绝对化）
#define PYL_PATH_SEP '\\'
#else
#include <unistd.h>
#define PYL_PATH_SEP '/'
#endif

namespace fs = std::filesystem;

namespace pyl {

// 主脚本所在目录
void pyl_set_script_dir(VM &vm, const char *dir) {
    if (!dir)
        return;
    // 悬垂修复：alloc-first-swap
    size_t n = strlen(dir);
    char *d = (char *)malloc(n + 1);
    if (!d)
        return; // OOM：保留旧值
    memcpy(d, dir, n + 1);
    free(vm.script_dir);
    vm.script_dir = d;
    Value sv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) && v_is_ptr(sv) &&
        v_ptr(sv)->tt == T_MODULE) {
        Module *sm = (Module *)v_ptr(sv);
        Value pv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, sm->globals), pyl_str_c(vm, "path"), &pv) && v_is_ptr(pv) &&
            v_ptr(pv)->tt == T_LIST) {
            List *path = (List *)v_ptr(pv);
            Str *ds = pyl_str_new(vm, d, (uint32_t)n, false);
            if (!(path->size > 0 && v_is_ptr(path->items[0]) && v_ptr(path->items[0])->tt == T_STR &&
                  str_eq((Str *)v_ptr(path->items[0]), ds))) {
                list_push(vm, path, v_ptrv(ds)); // 先保容量（size 已 +1）
                memmove(path->items + 1, path->items, (path->size - 1) * sizeof(Value));
                path->items[0] = v_ptrv(ds);
                gc_barrier_holder(vm, (GCObject *)path); // 插入移位：全块标脏
            }
        }
    }
}

// 宿主注入库路径：追加至 sys.path尾部（字面查重；可多次调用——iOS bundle 资源位 + Frameworks、Android filesDir +
// nativeLibraryDir 两注入形态）。per-VM——threads spawn 的子 VM 不继承（子 VM 重建sys.path；跨 VM 统一请走 PYLUAPATH
// 环境变量，VM 创建期读取）。sys 未建时静默忽略（bootstrap 前调用——宿主时序自担）
void pyl_add_path(VM &vm, const char *dir) {
    if (!dir || !*dir)
        return;
    Value sv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) || !v_is_ptr(sv) ||
        v_ptr(sv)->tt != T_MODULE)
        return;
    Value pv;
    Module *sm = (Module *)v_ptr(sv);
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, sm->globals), pyl_str_c(vm, "path"), &pv) || !v_is_ptr(pv) ||
        v_ptr(pv)->tt != T_LIST)
        return;
    List *path = (List *)v_ptr(pv);
    Str *ds = pyl_str_new(vm, dir, (uint32_t)strlen(dir), false);
    for (uint32_t i = 0; i < path->size; i++)
        if (v_is_ptr(path->items[i]) && v_ptr(path->items[i])->tt == T_STR && str_eq((Str *)v_ptr(path->items[i]), ds))
            return; // 字面查重（大小写异形视为不同——CPython sys.path 同语义）
    list_push(vm, path, v_ptrv(ds));
}

// 读整个文件（vm 非空：块分配器，调用方 gc_block_free(vm, p, 0)；vm 空：malloc，调用方 free）
// ——import 加载与诊断回显共用（pyl.h 导出）
char *pyl_read_file(VM *vm, const char *path, uint32_t *out_len) {
    FILE *f = fs_fopen(path, "rb"); // A10：UTF-8（Python 域）优先，非法则回落 ACP（argv 域）
    if (!f)
        return nullptr;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 64 * 1024 * 1024) {
        fclose(f);
        return nullptr;
    }
    char *buf = vm ? (char *)gc_block_alloc(*vm, (size_t)sz + 1) : (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return nullptr;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = 0;
    fclose(f);
    f = nullptr; // R12：规范 §8 释放后置空
    *out_len = (uint32_t)rd;
    return buf;
}

static char *read_file(VM *vm, const char *path, uint32_t *out_len) { return pyl_read_file(vm, path, out_len); }

// 已是绝对路径：POSIX 根 '/'；Windows 另收根相对（'\' 开头）与盘符（"X:"）
static bool path_is_absolute(const char *p) {
    if (p[0] == '/' || p[0] == '\\')
        return true;
#ifdef _WIN32
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':')
        return true;
#endif
    return false;
}

static bool path_is_sep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

// 路径词法规范化（os.path.normpath 同型：不触盘）：丢弃 "." 段与空段，".." 抵消前一个普通段（已在根上
// 则丢弃），连续分隔符合一；分隔符种类不互换。原地进行、长度不减，返回新长度
static size_t path_norm(char *s, size_t n) {
    size_t i = 0;
#ifdef _WIN32
    if (n >= 2 && ((s[0] | 32) >= 'a' && (s[0] | 32) <= 'z') && s[1] == ':')
        i = 2; // 盘符
#endif
    size_t seps = 0;
    while (i + seps < n && path_is_sep(s[i + seps]))
        seps++;
    size_t keep = seps < 2 ? seps : 2; // 前导分隔符：至多 2 个（UNC）
    if (i > 0 && keep > 1)
        keep = 1;      // 已有盘符则只留 1 个
    if (keep < seps) { // 多余的删去（后续各段整体前移）
        memmove(s + i + keep, s + i + seps, n - i - seps);
        n -= seps - keep;
    }
    i += keep;
    const size_t root = i; // 根之后为各段
    size_t w = root;       // 写指针：每段连同其后的一个分隔符写入
    while (i < n) {
        size_t j = i;
        while (j < n && !path_is_sep(s[j]))
            j++;
        const size_t len = j - i;
        size_t k = j;
        while (k < n && path_is_sep(s[k]))
            k++;
        const char sep = j < n ? s[j] : PYL_PATH_SEP;
        i = k;
        if (len == 1 && s[j - 1] == '.')
            continue;
        if (len == 2 && s[j - 2] == '.' && s[j - 1] == '.') {
            if (w == root)
                continue;      // 根上的 ".."：丢弃
            size_t st = w - 1; // 末段起点（s[w-1] 是它后面的分隔符）
            while (st > root && !path_is_sep(s[st - 1]))
                st--;
            if (!(w - 1 - st == 2 && s[st] == '.' && s[st + 1] == '.')) { // 前一段不是 ".." → 抵消
                w = st;
                continue;
            }
        }
        // 写指针 w 恒 <= 读指针 j-len，但 "." 段被跳过 / ".." 抵消前置段后二者可重叠
        // （如 "a/../bcdefgh"：w=0、源起点 5、长度 7）——memcpy 对重叠区间是 UB，用 memmove
        memmove(s + w, s + j - len, len);
        w += len;
        s[w++] = sep;
    }
    if (w > root)
        w--; // 末段后的分隔符去掉
    return w;
}

char *pyl_abs_path(const char *path) {
    if (!path || !*path)
        return nullptr;
    size_t n = strlen(path);
    if (!path_is_absolute(path)) {
#ifdef _WIN32
        size_t wcap = 512;
        for (;;) {
            wchar_t *wbuf = (wchar_t *)malloc(wcap * sizeof(wchar_t));
            if (!wbuf)
                break;
            if (_wgetcwd(wbuf, (int)wcap)) {
                char *cwd_u8 = pyl_wide_to_u8(wbuf, (uint32_t)wcslen(wbuf));
                free(wbuf);
                wbuf = nullptr;
                if (!cwd_u8)
                    break;
                size_t cn = strlen(cwd_u8);
                size_t need = cn + 1 + n + 1;
                char *out = (char *)realloc(cwd_u8, need);
                if (!out) {
                    free(cwd_u8);
                    break;
                }
                out[cn++] = PYL_PATH_SEP;
                memcpy(out + cn, path, n + 1);
                out[path_norm(out, cn + n)] = 0;
                return out;
            }
            int e = errno;
            free(wbuf);
            wbuf = nullptr;
            if (e != ERANGE || wcap > (1u << 20))
                break;
            wcap *= 2;
        }
#else
        size_t cap = 512;
        for (;;) { // 相对路径：当前目录 + 平台分隔符 + path，再做词法规范化
            char *cwd = (char *)malloc(cap);
            if (!cwd)
                break;
            char *got = getcwd(cwd, cap);
            if (got) {
                size_t cn = strlen(cwd);
                size_t need = cn + 1 + n + 1;
                if (need > cap) {
                    char *big = (char *)realloc(cwd, need);
                    if (!big) {
                        free(cwd);
                        cwd = nullptr;
                        break;
                    }
                    cwd = big;
                }
                cwd[cn++] = PYL_PATH_SEP;
                memcpy(cwd + cn, path, n + 1);
                cwd[path_norm(cwd, cn + n)] = 0;
                return cwd;
            }
            int e = errno; // ERANGE = 缓冲不足：加倍重试（上限 1 MiB）
            free(cwd);
            cwd = nullptr;
            if (e != ERANGE || cap > (1u << 20))
                break;
            cap *= 2;
        }
#endif
    }
    // 已是绝对路径，或取不到当前目录 / OOM：原样副本（仍做词法规范化；__file__ 非关键路径——不抛）
    char *d = (char *)malloc(n + 1);
    if (d) {
        memcpy(d, path, n + 1);
        d[path_norm(d, n)] = 0;
    }
    return d;
}

Str *pyl_str_abs_path(VM &vm, const char *path) {
    char *a = pyl_abs_path(path);
    if (!a)
        return nullptr;
    RawBufOwner bo; // pyl_str_new 可 OOM 异常：缓冲经清理链释放
    bo.p = a;
    Str *s = pyl_str_new(vm, a, (uint32_t)strlen(a), false);
    free(a);
    a = nullptr;    // R12：释放后置空
    bo.p = nullptr; // 正常出口先释放再置空（否则清理链二次释放）
    return s;
}

// 取或建空包 Module（点分父段："a"、"a.b"）
static Module *ensure_package(VM &vm, const char *pkgname) {
    Str *key = pyl_str_c(vm, pkgname);
    Value cached;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), key, &cached) && v_is_ptr(cached) &&
        v_ptr(cached)->tt == T_MODULE)
        return (Module *)v_ptr(cached);
    Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
    m->name = nullptr;
    m->globals = nullptr;
    m->name = key;
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));
    m->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals)); // 清扫窗口：Module 为 OLD、globals 可为幼年
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), v_ptrv(key));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), key, v_ptrv(m));
    return m;
}

// 模块名安全校验（M38）：仅允许点分、非空段；拒绝内嵌 NUL、路径分隔符（/ \）与控制字符，
// 防止 \0 截断路径后缀校验或 `..\`/`a/b` 逃出 sys.path 根与绕过父包先行初始化。
static void validate_import_name(VM &vm, Str *name) {
    uint32_t n = name->len;
    if (n == 0)
        pyl_error(vm, EXC_IMPORT, "invalid module name: empty name");
    uint32_t seg = 0;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name->data[i];
        if (c == 0 || c == '/' || c == '\\' || c < 0x20 || c == 0x7f)
            pyl_error(vm, EXC_IMPORT, "invalid module name");
        if (c == '.') {
            if (seg == 0)
                pyl_error(vm, EXC_IMPORT, "invalid module name: empty component");
            seg = 0;
        } else {
            seg++;
        }
    }
    if (seg == 0)
        pyl_error(vm, EXC_IMPORT, "invalid module name: empty component");
}
static Module *import_pil_module(VM &vm, Str *name, const std::string &path) {
    validate_import_name(vm, name);
    // name 是可搬 Str：入口 pcall（插件初始化可跑脚本）后仍要用它注册/拼父包名，全程按地址锚根重取
    Value nv = v_ptrv(name);
    Root<Value> lpn(RootLocalTag{}, vm, nv);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(nv); };
    char errbuf[256];
    void *lib = pyl_dylib_open(path.c_str(), errbuf, (int)sizeof errbuf);
    if (!lib)
        pyl_error(vm, EXC_IMPORT, "loadlib: could not load library '%s': %s", path.c_str(),
                  errbuf[0] ? errbuf : "unknown error");
    std::string sym = "pyl_module_";
    {
        Str *nm = NAME();
        for (uint32_t i = 0; i < nm->len; i++)
            sym.push_back(nm->data[i] == '.' ? '_' : nm->data[i]);
    }
    void *fn = pyl_dylib_sym(lib, sym.c_str());
    if (!fn)
        pyl_error(vm, EXC_IMPORT, "loadlib: symbol '%s' not found in library '%s'", sym.c_str(), path.c_str());
    void *vfn = pyl_dylib_sym(lib, "pyl_abi_version");
    // v8 是兼容下限：v1–v7 的值语义与句柄语义不兼容；未导出视为 v1。与 n_loadlib 同口径。
    int pv = vfn ? ((int (*)(void))vfn)() : 1;
    if (pv < PYL_ABI_MIN_VERSION || pv > PYL_ABI_VERSION)
        pyl_error(vm, EXC_IMPORT, "loadlib: ABI version mismatch in library '%s' (plugin %d, host %d, min %d)",
                  path.c_str(), pv, PYL_ABI_VERSION, PYL_ABI_MIN_VERSION);
    // 经 loadlib 同一包装路径调用入口（ExtFn 盒 + 保护调用——入口内 raise 照常上抛）
    // 先放占位模块：入口执行期间回导同一 .pil 时返回占位而非重跑入口（与 .pyl 先注册后执行同型）。
    Module *ph = ensure_package(vm, std::string(NAME()->data, NAME()->len).c_str());
    Value entry = pyl_ext_wrap_entry(vm, fn, nullptr, sym.c_str());
    // 传不钉：entry 只作为被调函数传给 pyl_pcall（入口先压栈成根）
    Value out;
    int rc = pyl_pcall(vm, entry, nullptr, 0, &out);
    auto rollback_ph = [&]() {
        Value cur;
        Str *nm = NAME();
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), nm, &cur) && cur == v_ptrv(ph))
            dict_del_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME());
    };
    if (rc) {
        rollback_ph(); // 失败：仅撤掉仍是占位模块的项，允许下次重试
        pyl_throw(vm, out);
    }
    if (!(v_is_ptr(out) && v_ptr(out)->tt == T_MODULE)) {
        rollback_ph();
        pyl_error(vm, EXC_IMPORT, "entry '%s' of library '%s' did not return a module", sym.c_str(), path.c_str());
    }
    Root<Value> rout(vm, out);
    Module *m = (Module *)v_ptr(rout.get());
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), rout.get()); // 先挂根（后续 ensure_package 分配的安全点）
    {
        // __file__ = 插件库路径（CPython 扩展模块同型；.plz 内条目为解包缓存的真实路径）；入口自设的不覆盖
        Value have;
        if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__file__"), &have)) {
            Str *pf = pyl_str_abs_path(vm, path.c_str()); // nopin: 到写入之间无 GC 点（dict_set_str 不重入）
            if (!pf)
                pf = pyl_str_c(vm, path.c_str());
            dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__file__"), v_ptrv(pf));
        }
    }
    {
        // 父包挂接：与 .pyl 路径同待遇（import a.b 绑定 a 的语义基础）
        Str *nm = NAME();
        std::string full(nm->data, nm->len);
        size_t dot = full.rfind('.');
        if (dot != std::string::npos) {
            std::string parent = full.substr(0, dot);
            std::string seg = full.substr(dot + 1);
            Module *pm = ensure_package(vm, parent.c_str());
            pyl_setattr(vm, v_ptrv(pm), pyl_str_c(vm, seg.c_str()), v_ptrv(m));
        }
    }
    return m;
}

static bool is_plz_root(const std::string &r) {
    if (r.size() < 4)
        return false;
    const char *e = r.c_str() + (r.size() - 4);
    if (e[0] != '.' || (e[1] | 32) != 'p' || (e[2] | 32) != 'l' || (e[3] | 32) != 'z')
        return false;
    std::error_code ec;
    return fs::is_regular_file(fs_path_of(r), ec);
}

// 点分模块名 → 相对路径段（"a.b.c" → "a/b/c"；无点原样）
static std::string dots_to_rel(const char *s, uint32_t n) {
    std::string r;
    r.reserve(n);
    for (uint32_t i = 0; i < n; i++)
        r.push_back(s[i] == '.' ? '/' : s[i]);
    return r;
}

// 源码后缀（序即优先级，七步探测的源码层）：.pyl 原生 / .py Python 兼容后缀（同 .pyl
// 方言、同一编译器；源码层内殿后——陈旧 .plc 不遮蔽较新 .py）
static const char *const SRC_EXTS[] = {".pyl", ".py"};

// 名字可寻性探测：七形态存在性（文件级，不读内容不执行）——父包先行判定用。
static bool module_locatable(VM &vm, const std::vector<std::string> &roots, const std::string &rel) {
    std::vector<std::string> cands = {rel + ".pyl",          rel + ".py",          rel + ".plc",         rel + ".pil",
                                      rel + "/__init__.pyl", rel + "/__init__.py", rel + "/__init__.plc"};
    for (auto &r : roots) { // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
        bool z = is_plz_root(r);
        for (const auto &c : cands) { // nogc: zip 查找不跑用户代码（分类器保守判重入）
            if (z) {
                if (pyl_zip_locate(vm, r.c_str(), c.c_str()))
                    return true;
                continue;
            }
            std::error_code ec;
            if (fs::is_regular_file(fs_path_of(r + "/" + c), ec))
                return true;
        }
    }
    return false;
}

// ---- 邻位 .plc 缓存 ----
// 命中 .pyl/.py 源码时：邻位 .plc 新鲜（mtime >= 源码）→ 直接反序列化执行（快路径，省编译）
static std::mutex g_plccache_mu;
static std::unordered_map<std::string, bool> g_plccache_bad_dir; // dir → 写失败（记忆）
static constexpr size_t kPlcBadDirCap = 1024;                    // 进程级 memo 上限：异常多的目录不再记忆，避免无界增长

static bool plc_cache_enabled() {
    static const bool off = [] {
        const char *e = getenv("PYLUA_NO_PLC_CACHE");
        return e && e[0] == '1';
    }();
    return !off;
}

static bool plc_dir_remembered_bad(const std::string &dir) {
    std::lock_guard<std::mutex> lk(g_plccache_mu);
    return g_plccache_bad_dir.count(dir) != 0;
}

static void plc_remember_bad(const std::string &dir) {
    std::lock_guard<std::mutex> lk(g_plccache_mu);
    if (g_plccache_bad_dir.size() >= kPlcBadDirCap)
        return; // 到顶后放弃记忆（只影响重复尝试的开销）
    g_plccache_bad_dir[dir] = true;
}

// 源码路径 → 同目录 .plc 路径（foo.pyl/foo.py → foo.plc；__init__ 两后缀同理）。
static std::string plc_neighbor_of(const std::string &src_path) {
    for (const char *ext : SRC_EXTS) {
        size_t el = strlen(ext);
        if (src_path.size() >= el && src_path.compare(src_path.size() - el, el, ext) == 0) {
            std::string s = src_path;
            s.replace(s.size() - el, el, ".plc");
            return s;
        }
    }
    return std::string();
}

// 邻位缓存来源一致性（同茎 .pyl/.py 共用同目录 .plc）
static bool plc_cache_from(const Proto *q, const std::string &found) {
    if (!q->source || !q->source->len)
        return true;
    const char *s = q->source->data;
    uint32_t sl = q->source->len;
    if (sl == 8 && memcmp(s, "<script>", 8) == 0)
        return true;
    size_t fb = found.find_last_of("/\\");
    std::string fbase = fb == std::string::npos ? found : found.substr(fb + 1);
    size_t sb = 0;
    for (uint32_t i = 0; i < sl; i++)
        if (s[i] == '/' || s[i] == '\\')
            sb = i + 1;
    return sl - sb == fbase.size() && memcmp(s + sb, fbase.data(), fbase.size()) == 0;
}

static Module *exec_module_proto(VM &vm, Str *name, Proto *p, const char *file = nullptr,
                                 const char *pkgdir = nullptr) {
    // 装载器挂根（作用域统一回收）：name/p 为裸传参，m/fn 在入根之前仅存 C
    // 局部——它们都要跨下面的模块体执行（pyl_call——GC 点）。 守卫先于本地落点
    // 建立，且落点必重抛（帧被抛弃）——不依赖析构；落点 entry_top ≥ wm，收缩由 pyl_land_recover/外层统一收。
    RootScope scope(vm);
    Value name_v = v_ptrv(name);
    Root<Value> lp_name(RootLocalTag{}, vm, name_v); // 可搬模块名：跨模块体执行按地址锚根重取
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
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
    m->name = NAME();
    m->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals)); // 同上：清扫期 Module 出生即 OLD
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));    // name 同可为幼年可搬 Str
    setg("__name__", v_ptrv(NAME()));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), v_ptrv(m)); // 注册先于执行（循环导入）
    if (file) {
        Str *f = pyl_str_abs_path(vm, file); // __file__：绝对路径（CPython 3.9+ 同语义）
        if (f) {
            scope.pin(v_ptrv(f));
            setg("__file__", v_ptrv(f));
        }
    }
    if (pkgdir) {
        Str *pd =
            pyl_str_abs_path(vm, pkgdir); // __path__：与 __file__ 同为绝对路径（恒有 dirname(__file__) == __path__）
        if (pd) {
            scope.pin(v_ptrv(pd));
            setg("__path__", v_ptrv(pd));
        }
    }
    Module *pm = nullptr; // R12：规范 §8 创建即 nullptr（落点里要摘父包属性）
    Value pseg_v = VAL_NONE;
    Root<Value> lp_pseg(RootLocalTag{}, vm, pseg_v);
    auto PSEG = [&]() -> Str * { return v_is_ptr(pseg_v) ? (Str *)v_ptr(pseg_v) : nullptr; };
    {
        // 父包挂接：a.b 加载后，包 a 获得 attr b（import a.b 绑定 a 的语义基础）
        Str *nm = NAME();
        std::string full(nm->data, nm->len);
        size_t dot = full.rfind('.');
        if (dot != std::string::npos) {
            std::string parent = full.substr(0, dot);
            Str *ps = pyl_str_c(vm, full.substr(dot + 1).c_str()); // interned 固定老年代
            pseg_v = v_ptrv(ps);
            pm = ensure_package(vm, parent.c_str());
            scope.pin(v_ptrv(pm)); // 跨模块体执行（可 del sys.modules[parent] + gc.collect）保活
            pyl_setattr(vm, v_ptrv(pm), PSEG(), v_ptrv(m));
        }
    }
    Function *fn = (Function *)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue *));
    scope.pin(v_ptrv(fn));
    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function)); // 数组指针先定（后经它预清）
    fn->p = nullptr;
    fn->nupvals = 0; // 计数字段先行归零（垃圾上界=trav 越界读；upvals[0] 预空配 trav 判空）
    fn->upvals[0] = nullptr;
    fn->p = p;
    gc_barrier(vm, (GCObject *)fn, v_ptrv(fn->p));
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
    gc_barrier(vm, (GCObject *)fn, v_ptrv(u));
    // 本地收口：模块体抛错时从 modules/父包摘除，避免半初始化模块留在缓存。
    Coroutine *volatile entry_co = vm.co;
    Frame *volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    try {
        pyl_call(vm, v_ptrv(fn), nullptr, 0);
        return m; // m 已注册 modules、fn 执行毕——作用域出口统一回收
    } catch (const PylThrown &) {
        pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
        Value cur;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), &cur) && v_is_ptr(cur) &&
            v_ptr(cur) == (GCObject *)m)
            dict_del_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME());
        if (pm && dict_get_str_internal(vm, ::pyl::root_arg(vm, pm->globals), PSEG(), &cur) && v_is_ptr(cur) &&
            v_ptr(cur) == (GCObject *)m)
            dict_del_str_internal(vm, ::pyl::root_arg(vm, pm->globals), PSEG());
        throw;
    } catch (...) {
        // 非 PylThrown（std::bad_alloc 等）：同样恢复落点、清半初始化模块，再以 pending 收口。
        pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
        Value cur;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), &cur) && v_is_ptr(cur) &&
            v_ptr(cur) == (GCObject *)m)
            dict_del_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME());
        if (pm && dict_get_str_internal(vm, ::pyl::root_arg(vm, pm->globals), PSEG(), &cur) && v_is_ptr(cur) &&
            v_ptr(cur) == (GCObject *)m)
            dict_del_str_internal(vm, ::pyl::root_arg(vm, pm->globals), PSEG());
        if (!vm.err_pending)
            pyl_set_pending_error(vm,
                                  v_is_ptr(vm.mem_err) ? vm.mem_err : pyl_make_exc(vm, EXC_MEMORY, "out of memory"));
        throw PylThrown{};
    }
}

Module *pyl_import_module(VM &vm, Str *name) {
    validate_import_name(vm, name);
    // name 是可搬 Str：编译/反序列化/父包递归/模块体执行都是 GC 点；入口即地址锚根，全程按 NAME() 重取
    Value nv = v_ptrv(name);
    Root<Value> lpn(RootLocalTag{}, vm, nv);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(nv); };
    // 缓存命中
    Value cached;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), &cached) && v_is_ptr(cached) &&
        v_ptr(cached)->tt == T_MODULE)
        return (Module *)v_ptr(cached);

    // 惰性原生模块：首次 import 才构造（bootstrap 不再预建全部原生模块）
    if (rt_lazy_register_native_module(vm, NAME())) {
        Value c2;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), &c2) && v_is_ptr(c2) &&
            v_ptr(c2)->tt == T_MODULE)
            return (Module *)v_ptr(c2);
    }

    // 点分名的"父属性即子模块"检查下移到"父包先行"之后

    // 内建脚本模块：threads——bootstrap 不加载（控制默认编译足迹，规避存量 codegen 跨编译单元寄存器基址泄漏），首次
    // import 时编译+注入 natives
    if (NAME()->len == 7 && memcmp(NAME()->data, "threads", 7) == 0) {
        pyl_run_threads_module(vm);
        Value tv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), &tv) && v_is_ptr(tv) && v_ptr(tv)->tt == T_MODULE)
            return (Module *)v_ptr(tv);
    }

    std::string rel = dots_to_rel(NAME()->data, NAME()->len);
    std::vector<std::string> roots;
    {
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
                    if (v_is_ptr(e) && v_ptr(e)->tt == T_STR && ((Str *)v_ptr(e))->len)
                        roots.push_back(std::string(((Str *)v_ptr(e))->data, ((Str *)v_ptr(e))->len));
                }
            }
        }
        if (roots.empty()) { // 兜底（sys.path 异常缺失——bootstrap 保证不发生）
            if (vm.script_dir && *vm.script_dir)
                roots.push_back(vm.script_dir);
            roots.push_back(".");
            roots.push_back("Lib");
        }
    }

    // 父包先行：import a.b 先真导入 a——a/__init__ 得以先于子模块执行
    {
        Str *nm = NAME();
        std::string full(nm->data, nm->len);
        size_t dot = full.rfind('.');
        if (dot != std::string::npos && dot > 0) {
            std::string parent = full.substr(0, dot);
            Str *pkey = pyl_str_new(vm, parent.data(), (uint32_t)parent.size(), false);
            Root<Value> pp(vm, v_ptrv(pkey)); // 递归内多分配点，钉住父名
            Value pv;
            bool cached = dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pkey, &pv) && v_is_ptr(pv) &&
                          v_ptr(pv)->tt == T_MODULE;
            std::string rel = dots_to_rel(parent.data(), (uint32_t)parent.size());
            if (!cached && module_locatable(vm, roots, rel))
                pyl_import_module(vm, pkey);
            else if (!cached) {
                // embed 构建：父段是内嵌标准库的懒载模块/包（os、db、db.drivers 等——无磁盘
                // 文件时七形态均不可寻）→ 经内嵌回退通道导入（点分名由该通道递归父链），
                // 下方"父属性即子模块"检查才看得到 os.path / db.drivers。
                pyl_import_embedded(vm, parent.c_str());
            }
        }
    }

    // 父段为已入表模块且其属性即子模块（os.path、os.ntpath 这类脚本前端挂接的子模块，以及 native 子模块）→ 直接返回。
    {
        Str *nm = NAME();
        std::string full(nm->data, nm->len);
        size_t dot = full.rfind('.');
        if (dot != std::string::npos && dot > 0 && dot + 1 < full.size()) {
            Str *parent = pyl_str_new(vm, full.data(), (uint32_t)dot, false);
            Value pv;
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), parent, &pv) && v_is_ptr(pv) &&
                v_ptr(pv)->tt == T_MODULE) {
                Str *seg = pyl_str_new(vm, full.c_str() + dot + 1, (uint32_t)(full.size() - dot - 1), false);
                Value sub;
                if (dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(pv))->globals), seg, &sub) && v_is_ptr(sub) &&
                    v_ptr(sub)->tt == T_MODULE)
                    return (Module *)v_ptr(sub);
            }
        }
    }

    // 七步探测：① a/__init__.pyl（目录包源码）② a.pyl 源码（源码优先——开发树不被旧 .plc 遮蔽）③
    // a/__init__.py（目录包源码，Python 兼容后缀）④ a.py 源码（Python 兼容后缀）⑤ a/__init__.plc（目录包字节码）⑥ a.plc
    // 字节码（无 __pycache__ 式新鲜度校验——分发者保证内容；坏版本/CRC已由反序列化校验拒绝，stderr
    // 注记后按未命中继续，不遮蔽后续 root）⑦ a.pil 二进制扩展（无包形态；.plz 内条目经解包缓存目录转真实路径）
    char *src = nullptr;
    RawBufOwner srco;
    uint32_t len = 0;
    std::string found;
    bool is_pkg = false;
    bool from_archive = false;
    for (const char *ext :
         SRC_EXTS) { // ①-④ 源码：两后缀 × 两形态 // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
        for (int form = 0; form < 2 && !src;
             form++) { // 0=目录包（包优先） 1=模块文件 // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
            std::string ent = form == 0 ? rel + "/__init__" + ext : rel + ext;
            for (auto &r : roots) { // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
                from_archive = is_plz_root(r);
                src = from_archive ? pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &len)
                                   : read_file(&vm, (r + "/" + ent).c_str(), &len);
                if (src) {
                    found = r + "/" + ent;
                    is_pkg = (form == 0);
                    srco.p = src;
                    srco.vm = &vm;
                    break;
                }
            }
        }
        if (src)
            break;
    }
    if (src) {
        // 包的 module_name 加尾点（"demo."）
        Str *nm = NAME();
        std::string mn(nm->data, nm->len);
        if (is_pkg)
            mn.push_back('.');
        Proto *p = nullptr;
        std::string plc_path = from_archive ? std::string() : plc_neighbor_of(found);
        std::error_code e1, e2;
        if (!from_archive && !plc_path.empty() && fs::is_regular_file(fs_path_of(plc_path), e1)) {
            auto tp = fs::last_write_time(fs_path_of(plc_path), e1); // .plc mtime
            auto ty = fs::last_write_time(fs_path_of(found), e2);    // 源码 mtime
            if (!e1 && !e2 && tp >= ty) {                            // 陈旧判据：plc < 源码（用户口径）
                uint32_t blen = 0;
                char *bc = read_file(&vm, plc_path.c_str(), &blen);
                RawBufOwner bco;
                if (bc) {
                    bco.p = bc;
                    bco.vm = &vm;
                    // 版本不是当前 v18/v19 的缓存（旧二进制所留）→ 视同陈旧，重编译覆写
                    const uint32_t pver = pyl_plc_version((const uint8_t *)bc, blen);
                    Proto *q = (pver == PYL_PLC_VER_PLAIN || pver == PYL_PLC_VER_CRYPT)
                                   ? pyl_deserialize_buf(vm, (const uint8_t *)bc, blen, plc_path.c_str())
                                   : nullptr;
                    gc_block_free(vm, bc, 0);
                    bco.p = nullptr;
                    if (q && !plc_cache_from(q, found))
                        q = nullptr; // 来源不一致（同茎 .pyl/.py 共用 .plc——非本源码所出）→ 视同陈旧
                    if (q) {         // 坏 .plc 自愈：deser 失败 → q=null → 落回重编译覆写
                        q->module_name = pyl_str_new(vm, mn.data(), (uint32_t)mn.size(), false);
                        gc_barrier(vm, (GCObject *)q,
                                   v_ptrv(q->module_name)); // 清扫期 Proto 为 OLD、module_name 可为幼年
                        p = q;
                    }
                }
            }
        }
        if (!p) {
            p = pyl_compile(vm, src, len, found.c_str(), mn.c_str());
            if (!p) {
                gc_block_free(vm, src, 0);
                src = nullptr;
                srco.p = nullptr;
                pyl_error(vm, EXC_IMPORT, "compilation failed for module '%s'", NAME()->data);
            }
            gc_block_free(vm, src, 0); // 源码已消费：先释放再落 .plc（序列化 OOM 异常不再泄漏）
            src = nullptr;
            srco.p = nullptr;
            // 尝试写邻位 .plc（目录可写性只判一次：失败即 memo，进程内不再尝试）
            if (!from_archive && !plc_path.empty() && plc_cache_enabled()) {
                size_t sl = found.find_last_of("/\\");
                std::string dir = sl == std::string::npos ? std::string(".") : found.substr(0, sl);
                if (!plc_dir_remembered_bad(dir)) {
                    bool ok = pyl_serialize(vm, p, plc_path.c_str(), false, false); // v7 加密，保行号
                    if (!ok)
                        plc_remember_bad(dir); // 只读目录/权限——记住，不再反复试
                }
            }
        } else {
            gc_block_free(vm, src, 0);
            src = nullptr;
            srco.p = nullptr;
        }
        std::string pkgdir;
        if (is_pkg) { // __path__ = 目录包根（按末个 '/' 截断——.pyl/.py 两后缀通吃）
            size_t sl = found.rfind('/');
            pkgdir = sl == std::string::npos ? std::string(".") : found.substr(0, sl);
        }
        return exec_module_proto(vm, NAME(), p, found.c_str(), is_pkg ? pkgdir.c_str() : nullptr);
    }
    {
        const char *suffixes[2] = {"/__init__.plc", ".plc"}; // ⑤⑥ 字节码两形态
        for (int f = 0; f < 2; f++) {                        // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
            bool pkg = f == 0;
            std::string ent = rel + suffixes[f];
            for (auto &r : roots) { // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
                std::string cand = r + "/" + ent;
                uint32_t blen = 0;
                char *bc = is_plz_root(r) ? pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &blen)
                                          : read_file(&vm, cand.c_str(), &blen);
                if (!bc)
                    continue;
                RawBufOwner bco2;
                bco2.p = bc;
                bco2.vm = &vm;
                Proto *p = pyl_deserialize_buf(vm, (const uint8_t *)bc, blen, cand.c_str());
                gc_block_free(vm, bc, 0);
                bc = nullptr; // R12：规范 §8 释放后置空
                bco2.p = nullptr;
                if (!p)
                    continue;
                // p 到装入模块体（exec_module_proto——跑脚本）之前仅存 C 局部：先钉住
                Root<Value> pq(vm, v_ptrv(p));
                // module_name 重锚：pyluac 恒盖 "__main__"——导入语境须还原为模块名（包加尾点），否则 .plc
                // 内相对导入错解到顶层
                Str *nm = NAME();
                std::string mn(nm->data, nm->len);
                if (pkg)
                    mn.push_back('.');
                p->module_name = pyl_str_new(vm, mn.data(), (uint32_t)mn.size(), false);
                gc_barrier(vm, (GCObject *)p, v_ptrv(p->module_name)); // 清扫期 Proto 为 OLD、module_name 可为幼年
                std::string pkgdir;
                if (pkg)
                    pkgdir = cand.substr(0, cand.size() - strlen("/__init__.plc"));
                return exec_module_proto(vm, NAME(), p, cand.c_str(), pkg ? pkgdir.c_str() : nullptr);
            }
        }
    }
    for (auto &r : roots) { // ⑦ 二进制扩展 // nogc: zip 查找 / 读取不跑用户代码（分类器保守判重入）
        std::string cand = r + "/" + rel + ".pil";
        if (is_plz_root(r)) {
            std::string ent = rel + ".pil";
            if (!pyl_zip_locate(vm, r.c_str(), ent.c_str()))
                continue;
            char *real = pyl_zip_extract(vm, r.c_str(), ent.c_str()); // R12：规范 §8——判空后使用
            if (!real)
                continue; // 解包失败（校验不过 / 写盘失败）：换下一个根，不拿空指针建串
            std::string keep(real);
            free(real);
            real = nullptr; // R12：规范 §8 释放后置空
            return import_pil_module(vm, NAME(), keep);
        }
        std::error_code ec;
        if (fs::is_regular_file(fs_path_of(cand), ec))
            return import_pil_module(vm, NAME(), cand);
    }
    // 内嵌懒载回退：embed 构建下 LAZY 名单模块/包（threads、db.dbapi…）无磁盘文件也可
    // import——七步探测全落空才到此（文件形态恒优先）。点分名同样尝试：父包已由上方
    // 父包先行逻辑经内嵌通道导入，子模块按点分名命中内嵌表。
    {
        Str *nm = NAME();
        std::string emb_name(nm->data, nm->len); // Str 数据不保证 NUL 结尾
        Module *em = pyl_import_embedded(vm, emb_name.c_str());
        if (em)
            return em;
    }
    pyl_error(vm, EXC_IMPORT, "No module named '%s'", NAME()->data);
}

// 当前帧所属模块（相对导入定基用；CPython 取 globals['__package__'] 同型）：帧函数的 0 号
// upvalue 恒为其所在模块的 globals——__name__ 为模块名、带 __path__ 即包自身。嵌套函数/类体/
// 生成器帧的 Proto 不带 module_name（只有模块顶层 Proto 有），按帧函数取与嵌套层级无关。
// 兜底：宿主自建 env 可无 __name__（pyl_run_source_env）→ 退回当前帧 Proto 的 module_name。
static void frame_module(VM &vm, std::string &mod, bool &is_pkg) {
    mod.clear();
    is_pkg = false;
    Frame *ci = vm.co->ci;
    if (!ci)
        return;
    Str *k_name = pyl_str_c(vm, "__name__");
    if (ci->func && v_is_ptr(*ci->func) && v_ptr(*ci->func)->tt == T_FUNCTION) {
        Function *fn = (Function *)v_ptr(*ci->func);
        if (fn->nupvals > 0 && fn->upvals[0]) {
            Value ev = *fn->upvals[0]->slot; // 帧函数/env 经调用栈为根；下面两次查表可能经 generic 键重入搬迁
            Root<Value> lev(RootLocalTag{}, vm, ev);
            if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT) {
                Value nv;
                if (dict_get_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(ev)), k_name, &nv) && v_is_ptr(nv) &&
                    v_ptr(nv)->tt == T_STR)
                    mod.assign(((Str *)v_ptr(nv))->data, ((Str *)v_ptr(nv))->len);
                is_pkg = dict_get_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(ev)), pyl_str_c(vm, "__path__"), &nv);
            }
        }
    }
    if (mod.empty() && ci->proto && ci->proto->module_name)
        mod.assign(ci->proto->module_name->data, ci->proto->module_name->len);
}

// 相对导入解析：name 以 '.' 开头 → 按当前帧所属模块定基包（CPython importlib._resolve_name 同型）。
Str *pyl_resolve_import(VM &vm, Str *name) {
    if (!name->len || name->data[0] != '.')
        return name;
    // name 可搬：frame_module 里的查表可能经 generic 键重入搬迁，按地址锚根重取
    Value name_v = v_ptrv(name);
    Root<Value> ln(RootLocalTag{}, vm, name_v);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
    int level = 0;
    while (level < (int)NAME()->len && NAME()->data[level] == '.')
        level++;
    std::string m, base, rest, full;
    bool is_pkg = false;
    frame_module(vm, m, is_pkg);
    if (!m.empty() && m.back() == '.') { // Proto 形态的包名带尾点（"pkg."）
        m.pop_back();
        is_pkg = true;
    }
    if (m.empty() || m == "__main__")
        pyl_error(vm, EXC_IMPORT, "attempted relative import with no known parent package");
    // 包 = 当前模块的父包（包自身即本包）；level 个点须向上 level-1 级，不够即越过顶层包——
    // 不得回落成顶层导入（静默成功会把别的模块当本包成员绑定）
    if (is_pkg) {
        base = m;
    } else {
        size_t dot = m.rfind('.');
        if (dot == std::string::npos)
            pyl_error(vm, EXC_IMPORT, "attempted relative import with no known parent package");
        base = m.substr(0, dot);
    }
    for (int i = 1; i < level; i++) {
        size_t l2 = base.rfind('.');
        if (l2 == std::string::npos)
            pyl_error(vm, EXC_IMPORT, "attempted relative import beyond top-level package");
        base.resize(l2);
    }
    Str *nm = NAME();
    rest.assign(nm->data + level, nm->len - level);
    full = rest.empty() ? base : base + "." + rest;
    return pyl_str_new(vm, full.data(), (uint32_t)full.size(), false);
}

// 相对 from . import x（rest 空）：先试导入子模块 base.x；不存在则回落包属性 x
static Value n_import_rel(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2 || !(v_is_ptr(vm.co->vs.slots[args_base]) && v_ptr(vm.co->vs.slots[args_base])->tt == T_STR) ||
        !(v_is_ptr(vm.co->vs.slots[args_base + 1]) && v_ptr(vm.co->vs.slots[args_base + 1])->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__import_rel__ expects (str, str)");
    Value dots_v = vm.co->vs.slots[args_base]; // "." × level
    Value item_v = vm.co->vs.slots[args_base + 1];
    Root<Value> lp_dots(RootLocalTag{}, vm, dots_v), lp_item(RootLocalTag{}, vm, item_v);
    auto DOTS = [&]() -> Str * { return (Str *)v_ptr(dots_v); };
    auto ITEM = [&]() -> Str * { return (Str *)v_ptr(item_v); };
    // full = dots + item → 绝对名
    std::string di(DOTS()->data, DOTS()->len);
    di.append(ITEM()->data, ITEM()->len);
    Str *rel = pyl_str_new(vm, di.data(), (uint32_t)di.size(), false);
    Value full_v = v_ptrv(pyl_resolve_import(vm, rel));
    Root<Value> lp_full(RootLocalTag{}, vm, full_v);
    auto FULL = [&]() -> Str * { return (Str *)v_ptr(full_v); };
    // 尝试一：full 作模块导入（失败/非模块 → 回落）
    Value fnv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__import__"), &fnv)) {
        Value args[1] = {v_ptrv(FULL())};
        Value out;
        int rc = pyl_pcall(vm, fnv, args, 1, &out);
        if (rc == 0 && v_is_ptr(out) && v_ptr(out)->tt == T_MODULE) {
            return out;
        }
        if (rc != 0 && !exc_is(vm, out, EXC_IMPORT)) {
            pyl_throw(vm, out); // 子模块体内 SyntaxError/RuntimeError 等不得吞为 AttributeError
        }
    }
    // 尝试二：dots → 基包
    Value base_v = v_ptrv(pyl_resolve_import(vm, pyl_str_new(vm, DOTS()->data, DOTS()->len, false)));
    Root<Value> lp_base(RootLocalTag{}, vm, base_v);
    auto BASE = [&]() -> Str * { return (Str *)v_ptr(base_v); };
    Module *bm = nullptr;
    Value bmv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), BASE(), &bmv) && v_is_ptr(bmv) && v_ptr(bmv)->tt == T_MODULE) {
        bm = (Module *)v_ptr(bmv);
    } else {
        Value fnv2;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__import__"), &fnv2)) {
            Value bargs[1] = {v_ptrv(BASE())};
            int rc2 = pyl_pcall(vm, fnv2, bargs, 1, &bmv);
            if (rc2 == 0 && v_is_ptr(bmv) && v_ptr(bmv)->tt == T_MODULE)
                bm = (Module *)v_ptr(bmv);
            else if (rc2 != 0 && !exc_is(vm, bmv, EXC_IMPORT))
                pyl_throw(vm, bmv);
        }
        if (!bm)
            bm = ensure_package(vm, BASE()->data); // 目录包（无自身 .pyl）
    }
    return pyl_getattr(vm, v_ptrv(bm), ITEM());
}

static Value n_import(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) && v_ptr(vm.co->vs.slots[args_base])->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__import__ expects module name");
    Value name_v = v_ptrv(pyl_resolve_import(vm, (Str *)v_ptr(vm.co->vs.slots[args_base])));
    // 相对名新建产物无根：pyl_str_c 首驻留 / pyl_import_module 全程（父包递归、exec_module_proto→pyl_call 常规 GC
    // 点）均在 name 挂入 modules 之前——按地址锚根重取全程
    Root<Value> pn(RootLocalTag{}, vm, name_v);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
    if (str_eq(NAME(), pyl_str_c(vm, "__future__"))) {
        // future 特性不逐项区分
        Value fv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), &fv))
            return fv; // 缓存同对象
        Module *fm = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        fm->name = nullptr;
        fm->globals = nullptr;
        fm->name = NAME();
        fm->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)fm, v_ptrv(fm->globals)); // 清扫期 Module 出生即 OLD
        gc_barrier(vm, (GCObject *)fm, v_ptrv(fm->name));
        static const char *FLAGS[] = {                       // 常见 future 名（值恒 True——语义已内建或忽略）
                                      "annotations",     "division",      "print_function", "unicode_literals",
                                      "generator_stop",  "nested_scopes", "generators",     "with_statement",
                                      "absolute_import", "barry_as_FLUFL"};
        for (const char *fl : FLAGS)
            dict_set_str_internal(vm, ::pyl::root_arg(vm, fm->globals), pyl_str_c(vm, fl), VAL_TRUE);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), NAME(), v_ptrv(fm));
        return v_ptrv(fm);
    }
    return v_ptrv(pyl_import_module(vm, NAME()));
}

// __import_from__(module, modname, name)：`from modname import name` 的取值（CPython IMPORT_FROM
// 同型）——先取模块属性；属性缺失且模块为包（带 __path__）时回退导入子模块 modname.name。
// modname 为相对名时按当前帧定基（与 __import__ 同口径）。
static Value n_import_from(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 3 || !(v_is_ptr(vm.co->vs.slots[args_base]) && v_ptr(vm.co->vs.slots[args_base])->tt == T_MODULE) ||
        !(v_is_ptr(vm.co->vs.slots[args_base + 1]) && v_ptr(vm.co->vs.slots[args_base + 1])->tt == T_STR) ||
        !(v_is_ptr(vm.co->vs.slots[args_base + 2]) && v_ptr(vm.co->vs.slots[args_base + 2])->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__import_from__ expects (module, str, str)");
    Value mv = vm.co->vs.slots[args_base];
    Value modname_v = vm.co->vs.slots[args_base + 1];
    Value name_v = vm.co->vs.slots[args_base + 2];
    Root<Value> lpmv(RootLocalTag{}, vm, mv), lpmodname(RootLocalTag{}, vm, modname_v),
        lpname(RootLocalTag{}, vm, name_v);
    auto MV = [&]() -> Value { return mv; };
    auto MODNAME = [&]() -> Str * { return (Str *)v_ptr(modname_v); };
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
    Value out;
    if (pyl_trygetattr(vm, MV(), NAME(), &out))
        return out;
    Module *m = (Module *)v_ptr(MV());
    Value pv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__path__"), &pv))
        pyl_getattr(vm, MV(), NAME()); // 非包：原样抛模块的 AttributeError
    // 包的子模块：交给 __import__（完整导入协议——父包先行/缓存/循环导入），受保护调用。
    // 相对名定基的新串只在本块内拷字节（无 GC 点），无需钉
    std::string full;
    {
        Value base_v = v_ptrv(pyl_resolve_import(vm, MODNAME()));
        Root<Value> lp_base(RootLocalTag{}, vm, base_v);
        Str *base = (Str *)v_ptr(base_v);
        full.assign(base->data, base->len);
        full += '.';
        full.append(NAME()->data, NAME()->len);
    }
    Value fnv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__import__"), &fnv)) {
        Str *fs = pyl_str_new(vm, full.data(), (uint32_t)full.size(), false);
        Root<Value> pf(vm, v_ptrv(fs)); // 跨 pyl_pcall（子模块体执行）
        Value args[1] = {v_ptrv(fs)};
        Value sub;
        int rc = pyl_pcall(vm, fnv, args, 1, &sub);
        if (rc == 0 && v_is_ptr(sub) && v_ptr(sub)->tt == T_MODULE)
            return sub;
        if (rc != 0 && !exc_is(vm, sub, EXC_IMPORT))
            pyl_throw(vm, sub); // 子模块体内的 SyntaxError/RuntimeError 等不得吞成 AttributeError
    }
    pyl_getattr(vm, MV(), NAME()); // 无此子模块：沿用模块属性的 AttributeError
    return VAL_NONE;
}

void rt_register_import(VM &vm) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "__import__", n_import);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "__import_rel__", n_import_rel);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "__import_from__", n_import_from);
}

} // namespace pyl
