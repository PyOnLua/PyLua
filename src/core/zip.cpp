// zip.cpp — .plz（zip 归档）import 通道与 zipfile 模块底座。

#include "../nat_args.h"
#include "../pyl.h"
#include "fs_path.h"
#include "miniz.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#include <process.h>
#define ZIP_GETPID _getpid
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define ZIP_GETPID getpid
#endif

namespace fs = std::filesystem;

namespace pyl {

namespace {

// 条目解压上限（单条目）——恶意/损坏归档的 usize 防线
constexpr uint64_t ZIP_ENTRY_MAX = 256ull * 1024 * 1024;

struct ZipArc {
    mz_zip_archive arc{};
    FILE *fp = nullptr;
    fs::file_time_type mtime{};
    uintmax_t fsize = 0;
};

struct ZipWriter {
    mz_zip_archive arc{};
    FILE *fp = nullptr;
};

struct ZipState {
    std::unordered_map<std::string, ZipArc> readers;      // 路径 → 常开读者
    std::unordered_map<std::string, ZipWriter *> writers; // 路径 → 写态
};

static void zip_reader_close(ZipArc &za) {
    mz_zip_reader_end(&za.arc);
    if (za.fp) {
        fclose(za.fp);
        za.fp = nullptr;
    }
}

ZipState *zstate(VM &vm) {
    if (!vm.zip_state)
        vm.zip_state = new ZipState();
    return (ZipState *)vm.zip_state;
}

// 取或重开读者。文件不可访问 → false（探测路径的"未命中"）
static mz_zip_archive *get_reader(VM &vm, const char *path, bool *corrupt) {
    *corrupt = false;
    ZipState *zs = zstate(vm);
    std::error_code ec;
    fs::path fp = fs_path_of(path ? path : ""); // 归档路径来自 argv/sys.path/str：经 UTF-8/ACP 转宽（fs_path.h）
    fs::file_time_type mtime = fs::last_write_time(fp, ec);
    if (ec)
        return nullptr;
    uintmax_t fsize = fs::file_size(fp, ec);
    if (ec)
        return nullptr;
    auto it = zs->readers.find(path);
    if (it != zs->readers.end()) {
        if (it->second.mtime == mtime && it->second.fsize == fsize)
            return &it->second.arc;
        zip_reader_close(it->second); // 戳变化：关旧开新
        zs->readers.erase(it);
    }
    FILE *fh = fs_fopen_path(fp, "rb");
    if (!fh)
        return nullptr;
    ZipArc za;
    za.fp = fh;
    za.mtime = mtime;
    za.fsize = fsize;
    // 必须在 map 节点内原地 init
    auto ins = zs->readers.emplace(path, za);
    if (!mz_zip_reader_init_cfile(&ins.first->second.arc, fh, 0, 0)) {
        fclose(fh);
        fh = nullptr;
        ins.first->second.fp = nullptr;
        zs->readers.erase(ins.first);
        *corrupt = true;
        return nullptr;
    }
    return &ins.first->second.arc;
}

// 流式解压缓冲：不按中央目录声明的 usize 预分配，按实际解出字节增长，
// 总量仍受 ZIP_ENTRY_MAX 限制（防"声明 256MB、实际 1KB"的分配放大）。
// 缓冲走块分配器（≤512 B 进 OldSpace 原始块页，更大回落 alloc_fn）；属主是提取用的 VM。
struct ZipDynBuf {
    VM *vm;
    char *p = nullptr;
    size_t len = 0;
    size_t cap = 0;
    explicit ZipDynBuf(VM &v) : vm(&v) {}
    ~ZipDynBuf() {
        gc_block_free(*vm, p, 0);
        p = nullptr; // R12：规范 §8 释放后置空
    }
};

static size_t zip_dyn_write(void *op, mz_uint64, const void *buf, size_t n) {
    ZipDynBuf *b = (ZipDynBuf *)op;
    if (n > ZIP_ENTRY_MAX || b->len + n > ZIP_ENTRY_MAX)
        return 0;
    size_t need = b->len + n;
    if (need > b->cap) {
        size_t nc = b->cap ? b->cap : 65536;
        while (nc < need) {
            nc *= 2;
            if (nc > ZIP_ENTRY_MAX) {
                nc = ZIP_ENTRY_MAX;
                break;
            }
        }
        char *np = (char *)gc_block_grow(*b->vm, b->p, b->cap, nc);
        if (!np)
            return 0;
        b->p = np;
        b->cap = nc;
    }
    if (n)
        memcpy(b->p + b->len, buf, n);
    b->len += n;
    return n;
}

// 条目定位 + 提取（共享核）：未命中返回 nullptr 且 *miss=true。
// 流式解压（ZipDynBuf + callback）：不信任中央目录声明的 usize 预分配——防"声明 256MB、
// 实际 1KB"的分配放大与未初始化堆内存泄露；comp_size==0 且 usize>0 的畸形条目直接拒绝
// （miniz 会"成功"但不写缓冲）。与 read_entry_at 同型（审计-11 H11）。
static void *extract_entry(VM &vm, mz_zip_archive *arc, const char *zip_path, const char *entry, ExcKind ek, bool *miss,
                           uint32_t *out_len) {
    *miss = false;
    int idx = mz_zip_reader_locate_file(arc, entry, nullptr, 0);
    if (idx < 0) {
        *miss = true;
        return nullptr;
    }
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(arc, (mz_uint)idx, &st))
        pyl_error(vm, ek, "zip: stat failed for '%s' in '%s'", entry, zip_path);
    if (st.m_bit_flag & 1)
        pyl_error(vm, ek, "zip: entry '%s' in '%s' is encrypted (unsupported)", entry, zip_path);
    if (st.m_uncomp_size > ZIP_ENTRY_MAX)
        pyl_error(vm, ek, "zip: entry '%s' in '%s' too large (%llu bytes, limit %llu)", entry, zip_path,
                  (unsigned long long)st.m_uncomp_size, (unsigned long long)ZIP_ENTRY_MAX);
    if (st.m_comp_size == 0 && st.m_uncomp_size > 0)
        pyl_error(vm, ek, "zip: entry '%s' in '%s' has no compressed data", entry, zip_path);
    ZipDynBuf db(vm);
    if (!mz_zip_reader_extract_to_callback(arc, (mz_uint)idx, zip_dyn_write, &db, 0))
        pyl_error(vm, ek, "zip: extract failed for '%s' in '%s' (%s)", entry, zip_path,
                  mz_zip_get_error_string(mz_zip_get_last_error(arc)));
    *out_len = (uint32_t)db.len;
    char *out = db.p;
    if (!out) { // 空条目：调用方以非 null 判定命中、按 len=0 使用
        out = (char *)gc_block_alloc(vm, 1);
        if (!out) {
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, 1);
        }
    }
    db.p = nullptr; // 所有权移交调用方（块分配器契约同 pyl_read_file(vm != null)）
    return out;
}

// ---------------- zipfile 模块底座 natives（挂 builtins，脚本层转语义） ----

static Str *z_arg_str(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s expects a str argument", who);
    Str *s = (Str *)v_ptr(v);
    // 路径/条目名一律以 C 串交给 miniz/CRT：内嵌 NUL 会让 map 键（按 len）与实际文件
    // （截断处）分叉，绕过重复写者检查甚至泄漏 FILE*。CPython zipfile 同拒。
    if (memchr(s->data, '\0', s->len))
        pyl_error(vm, EXC_VALUE, "%s: embedded null character", who);
    return s;
}

// ZIP 文件名 → 合法 UTF-8 Str：非法字节按 U+FFFD 替换，保持 Str 不变量（M11）
static Str *zip_name_str(VM &vm, const char *raw) {
    uint32_t n = (uint32_t)strlen(raw);
    uint32_t i = 0;
    while (i < n && (unsigned char)raw[i] < 0x80)
        i++;
    if (i == n)
        return pyl_str_new(vm, raw, n, false);
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    i = 0;
    while (i < n) {
        uint32_t adv = 1;
        uint32_t cp = pyl_utf8_decode_tolerant(raw + i, raw + n, &adv);
        if (cp < 0x80) {
            sb.putc1(vm, (char)cp);
        } else {
            char enc[4];
            uint32_t m = pyl_utf8_enc(enc, cp);
            sb.put(vm, enc, m);
        }
        i += adv ? adv : 1;
    }
    return sb.finish(vm, false);
}

// __zip_stat(path) → [(name, method, crc, csize, usize, (y,m,d,H,M,S)), ...]（mtime 在 C 侧 localtime
// 展开——脚本层免历法换算）。文件缺失/非 zip → ValueError
static Value zn_stat(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "__zip_stat expects (path)");
    Str *p = z_arg_str(vm, ARG(0), "__zip_stat");
    bool corrupt = false;
    mz_zip_archive *arc = get_reader(vm, p->data, &corrupt);
    if (!arc)
        pyl_error(vm, EXC_VALUE, "zip: '%s' is not a readable zip archive", p->data);
    List *out = pyl_new_list(vm);
    // 循环内只有分配（串/元组/push 扩容）——不是 GC 点，out 与 row 无需 pin
    mz_uint n = mz_zip_reader_get_num_files(arc);
    for (mz_uint i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(arc, i, &st))
            pyl_error(vm, EXC_VALUE, "zip: stat failed in '%s'", p->data);
        time_t tt = (time_t)st.m_time;
        struct tm tmbuf;
#ifdef _WIN32
        struct tm *lt = localtime_s(&tmbuf, &tt) == 0 ? &tmbuf : nullptr;
#else
        struct tm *lt = localtime_r(&tt, &tmbuf);
#endif
        struct tm blank = {};
        if (!lt)
            lt = &blank;
        Value dt[6] = {pyl_int(vm, lt->tm_year + 1900), pyl_int(vm, lt->tm_mon + 1), pyl_int(vm, lt->tm_mday),
                       pyl_int(vm, lt->tm_hour),        pyl_int(vm, lt->tm_min),     pyl_int(vm, lt->tm_sec)};
        if (st.m_comp_size > (mz_uint64)INT64_MAX || st.m_uncomp_size > (mz_uint64)INT64_MAX)
            pyl_error(vm, EXC_OVERFLOW, "zip: entry '%s' size too large", st.m_filename);
        Value fn = v_ptrv(zip_name_str(vm, st.m_filename));
        Value dtv = v_ptrv(pyl_new_tuple(vm, dt, 6));
        Value items[6] = {
            fn,
            pyl_int(vm, (int64_t)st.m_method),
            pyl_int(vm, (int64_t)st.m_crc32),
            pyl_int(vm, (int64_t)st.m_comp_size),
            pyl_int(vm, (int64_t)st.m_uncomp_size),
            dtv,
        };
        Value row = v_ptrv(pyl_new_tuple(vm, items, 6));
        list_push(vm, out, row);
    }
    return v_ptrv(out);
}

// 按索引提取条目（重复名/按 ZipInfo 精确抽取共用；越界返回 None）
static Value read_entry_at(VM &vm, mz_zip_archive *arc, const char *zip_path, int64_t idx) {
    mz_uint n = mz_zip_reader_get_num_files(arc);
    if (idx < 0 || (mz_uint64)idx >= (mz_uint64)n)
        return VAL_NONE;
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(arc, (mz_uint)idx, &st))
        pyl_error(vm, EXC_VALUE, "zip: stat failed for index %lld in '%s'", (long long)idx, zip_path);
    if (st.m_bit_flag & 1)
        pyl_error(vm, EXC_VALUE, "zip: entry '%s' in '%s' is encrypted (unsupported)", st.m_filename, zip_path);
    if (st.m_uncomp_size > ZIP_ENTRY_MAX)
        pyl_error(vm, EXC_VALUE, "zip: entry '%s' in '%s' too large (%llu bytes, limit %llu)", st.m_filename, zip_path,
                  (unsigned long long)st.m_uncomp_size, (unsigned long long)ZIP_ENTRY_MAX);
    // 非空条目必须有压缩数据：miniz 对 comp_size==0 直接返回成功且不写缓冲，
    // gc_alloc 不清零——否则会把未初始化堆内存当内容交给脚本。
    if (st.m_comp_size == 0 && st.m_uncomp_size > 0)
        pyl_error(vm, EXC_VALUE, "zip: entry '%s' in '%s' has no compressed data", st.m_filename, zip_path);
    ZipDynBuf db(vm);
    if (!mz_zip_reader_extract_to_callback(arc, (mz_uint)idx, zip_dyn_write, &db, 0))
        pyl_error(vm, EXC_VALUE, "zip: extract failed for '%s' in '%s' (%s)", st.m_filename, zip_path,
                  mz_zip_get_error_string(mz_zip_get_last_error(arc)));
    uint32_t len = (uint32_t)db.len;
    Bytes *b = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + len);
    b->len = len;
    b->hash = 0; // 先清字段（gc_alloc 不清零）
    if (len)
        memcpy(b->data, db.p, len);
    b->hash = 0;
    return v_ptrv(b);
}

// __zip_read(path, name) → bytes | None（条目缺失）
static Value zn_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "__zip_read expects (path, name)");
    Str *p = z_arg_str(vm, ARG(0), "__zip_read");
    Str *e = z_arg_str(vm, ARG(1), "__zip_read");
    bool corrupt = false;
    mz_zip_archive *arc = get_reader(vm, p->data, &corrupt);
    if (!arc)
        pyl_error(vm, EXC_VALUE, "zip: '%s' is not a readable zip archive", p->data);
    int idx = mz_zip_reader_locate_file(arc, e->data, nullptr, 0);
    if (idx < 0)
        return VAL_NONE; // 未命中
    return read_entry_at(vm, arc, p->data, idx);
}

// __zip_read_at(path, index) → bytes | None（越界/缺失）。重复条目按出现在中央
// 目录中的位置精确读取（按名重查只能拿到 miniz 选中的那一个）。
static Value zn_read_at(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "__zip_read_at expects (path, index)");
    Str *p = z_arg_str(vm, ARG(0), "__zip_read_at");
    int64_t idx = 0;
    if (!v_as_int64(vm, ARG(1), &idx))
        pyl_error(vm, EXC_TYPE, "__zip_read_at index must be int");
    p = (Str *)v_ptr(ARG(0)); // v_as_int64 可能触发 __index__ 搬迁 Str
    bool corrupt = false;
    mz_zip_archive *arc = get_reader(vm, p->data, &corrupt);
    if (!arc)
        pyl_error(vm, EXC_VALUE, "zip: '%s' is not a readable zip archive", p->data);
    return read_entry_at(vm, arc, p->data, idx);
}

// __zipw_begin(path) → True。已开写/建失败 → ValueError
static Value zn_wbegin(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "__zipw_begin expects (path)");
    Str *p = z_arg_str(vm, ARG(0), "__zipw_begin");
    ZipState *zs = zstate(vm);
    // 同路径常开读者会挡写者初始化（miniz 写句柄与读句柄不共存）——先释放
    auto rit = zs->readers.find(std::string(p->data, p->len));
    if (rit != zs->readers.end()) {
        zip_reader_close(rit->second);
        zs->readers.erase(rit);
    }
    if (zs->writers.count(std::string(p->data, p->len)))
        pyl_error(vm, EXC_VALUE, "zip: '%s' is already open for writing", p->data);
    FILE *fp = fs_fopen(p->data, "wb");
    if (!fp)
        pyl_error(vm, EXC_VALUE, "zip: cannot create '%s'", p->data);
    ZipWriter *wz = new ZipWriter{};
    wz->fp = fp;
    if (!mz_zip_writer_init_cfile(&wz->arc, fp, 0)) {
        fclose(fp);
        fp = nullptr;
        delete wz;
        pyl_error(vm, EXC_VALUE, "zip: cannot create '%s'", p->data);
    }
    zs->writers.emplace(std::string(p->data, p->len), wz);
    return VAL_TRUE;
}

// __zipw_add(path, name, data, level[, mtime]) → True。level 0=stored，1..9=deflate；
// mtime 缺省 None 时由 miniz 取当前时间，给出时按 unix 秒写入条目（ZipInfo.date_time）。
static Value zn_wadd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 4 || nargs > 5)
        pyl_error(vm, EXC_TYPE, "__zipw_add expects (path, name, data, level[, mtime])");
    Str *p = z_arg_str(vm, ARG(0), "__zipw_add");
    Str *e = z_arg_str(vm, ARG(1), "__zipw_add");
    if (!v_is_byteslike(ARG(2)))
        pyl_error(vm, EXC_TYPE, "__zipw_add expects bytes-like data");
    int64_t level = 0;
    if (!v_as_int64(vm, ARG(3), &level) || level < 0 || level > 9)
        pyl_error(vm, EXC_VALUE, "__zipw_add level must be 0..9");
    bool has_mtime = false;
    MZ_TIME_T mtime = 0;
    if (nargs >= 5 && !v_is_none(ARG(4))) {
        int64_t t = 0;
        if (!v_as_int64(vm, ARG(4), &t))
            pyl_error(vm, EXC_TYPE, "__zipw_add mtime must be int or None");
        mtime = (MZ_TIME_T)t;
        has_mtime = true;
    }
    p = (Str *)v_ptr(ARG(0)); // v_as_int64 可能触发 __index__ 搬迁 Str
    e = (Str *)v_ptr(ARG(1));
    ZipState *zs = zstate(vm);
    auto it = zs->writers.find(std::string(p->data, p->len));
    if (it == zs->writers.end())
        pyl_error(vm, EXC_VALUE, "zip: '%s' is not open for writing", p->data);
    mz_uint fl = (mz_uint)level; // miniz 低字节即压缩档（0=STORED，1..9 分级）
    mz_bool ok = has_mtime ? mz_zip_writer_add_mem_ex_v2(&it->second->arc, e->data, v_bl_data(ARG(2)), v_bl_len(ARG(2)),
                                                         nullptr, 0, fl, 0, 0, &mtime, nullptr, 0, nullptr, 0)
                           : mz_zip_writer_add_mem(&it->second->arc, e->data, v_bl_data(ARG(2)), v_bl_len(ARG(2)), fl);
    if (!ok)
        pyl_error(vm, EXC_VALUE, "zip: add '%s' to '%s' failed", e->data, p->data);
    return VAL_TRUE;
}

// __zipw_end(path) → True（finalize + 落盘中央目录）
static Value zn_wend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "__zipw_end expects (path)");
    Str *p = z_arg_str(vm, ARG(0), "__zipw_end");
    ZipState *zs = zstate(vm);
    auto it = zs->writers.find(std::string(p->data, p->len));
    if (it == zs->writers.end())
        pyl_error(vm, EXC_VALUE, "zip: '%s' is not open for writing", p->data);
    ZipWriter *wz = it->second;
    zs->writers.erase(it);
    mz_bool ok = mz_zip_writer_finalize_archive(&wz->arc);
    mz_zip_writer_end(&wz->arc);
    if (wz->fp) {
        fclose(wz->fp);
        wz->fp = nullptr;
    }
    delete wz;
    wz = nullptr; // R12：规范 §8 释放后置空
    if (!ok)
        pyl_error(vm, EXC_VALUE, "zip: finalize '%s' failed", p->data);
    return VAL_TRUE;
}

// __zip_close(path)：释放该归档的常开读者（ZipFile.close 调用——Windows 下持句柄不可删/改文件；未打开则静默）。
static Value zn_close(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "__zip_close expects (path)");
    Str *p = z_arg_str(vm, ARG(0), "__zip_close");
    ZipState *zs = zstate(vm);
    auto it = zs->readers.find(std::string(p->data, p->len));
    if (it != zs->readers.end()) {
        zip_reader_close(it->second);
        zs->readers.erase(it);
    }
    return VAL_NONE;
}

static void z_reg_native(VM &vm, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), name, fn);
}

} // namespace

// ---------------- import 通道（EXC_IMPORT 语义；import.cpp 消费） ----

// 读条目为块分配器缓冲（调用方 gc_block_free(vm, p, 0)；同 pyl_read_file(vm != null) 契约）。
char *pyl_zip_read_entry(VM &vm, const char *zip_path, const char *entry, uint32_t *out_len) {
    bool corrupt = false;
    mz_zip_archive *arc = get_reader(vm, zip_path, &corrupt);
    if (!arc) {
        if (corrupt)
            pyl_error(vm, EXC_IMPORT, "zip: '%s' is not a readable zip archive (on sys.path)", zip_path);
        return nullptr; // 文件不可访问——按未命中继续下一 root
    }
    bool miss = false;
    uint32_t len = 0;
    void *data = extract_entry(vm, arc, zip_path, entry, EXC_IMPORT, &miss, &len);
    if (miss)
        return nullptr;
    *out_len = len;
    return (char *)data;
}

// 仅探测条目存在（.pil 第二轮用）。未命中 false；损坏 → EXC_IMPORT
bool pyl_zip_locate(VM &vm, const char *zip_path, const char *entry) {
    bool corrupt = false;
    mz_zip_archive *arc = get_reader(vm, zip_path, &corrupt);
    if (!arc) {
        if (corrupt)
            pyl_error(vm, EXC_IMPORT, "zip: '%s' is not a readable zip archive (on sys.path)", zip_path);
        return false;
    }
    return mz_zip_reader_locate_file(arc, entry, nullptr, 0) >= 0;
}

// 条目名防线（zip slip）：只收相对路径——各级分量非空、不是 "." / ".."、不含反斜杠、盘符冒号与控制字符。
static bool zip_entry_name_ok(const char *entry) {
    if (!*entry)
        return false;
    for (const char *p = entry;;) {
        const char *q = strchr(p, '/');
        size_t n = q ? (size_t)(q - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
            return false;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            if (c < 0x20 || c == 0x7f || c == '\\' || c == ':')
                return false;
        }
        if (!q)
            return true;
        p = q + 1;
    }
}

// 复用前核对：已存在的缓存文件必须与归档内容逐字节一致（不再只比 CRC32；M28）。
// POSIX 以 O_NOFOLLOW 打开并 fstat 校验普通文件/属主，避免跟随符号链接或被他人替换。
static bool zip_cached_file_ok(const fs::path &dest, const char *expect, uint32_t len) {
    FILE *f = nullptr;
#ifndef _WIN32
    std::string dp = dest.string();
    int flags = O_RDONLY;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(dp.c_str(), flags);
    if (fd < 0)
        return false;
    struct stat sb;
    if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_uid != geteuid() || sb.st_size != (off_t)len) {
        close(fd);
        return false;
    }
    f = fdopen(fd, "rb");
    if (!f) {
        close(fd);
        return false;
    }
#else
    std::error_code lec;
    fs::file_status st = fs::symlink_status(dest, lec);
    if (lec || fs::is_symlink(st) || !fs::is_regular_file(st))
        return false;
    f = fs_fopen_path(dest, "rb");
    if (!f)
        return false;
#endif
    bool ok = true;
    uint32_t off = 0;
    unsigned char buf[16384];
    while (off < len) {
        size_t want = sizeof(buf);
        if ((uint64_t)want > (uint64_t)(len - off))
            want = (size_t)(len - off);
        size_t n = fread(buf, 1, want, f);
        if (n != want || memcmp(buf, expect + off, n) != 0) {
            ok = false;
            break;
        }
        off += (uint32_t)n;
    }
    if (ok) {
        int extra = fgetc(f);
        if (extra != EOF || ferror(f))
            ok = false; // 文件不得比预期长/读错
    }
    fclose(f);
    return ok;
}

// .pil-in-.plz：条目解包到缓存目录，返回真实路径（malloc；调用方 free）。
char *pyl_zip_extract(VM &vm, const char *zip_path, const char *entry) {
    uint32_t len = 0;
    char *data = pyl_zip_read_entry(vm, zip_path, entry, &len);
    if (!data)
        pyl_error(vm, EXC_IMPORT, "zip: entry '%s' missing in '%s'", entry, zip_path);

    if (!zip_entry_name_ok(entry)) {
        gc_block_free(vm, data, 0); // 错误路径先释放（对齐 357/361 形态）
        pyl_error(vm, EXC_IMPORT, "zip: invalid entry name '%s'", entry);
    }

    const char *env = getenv("PYLUAPLZCACHE");
    std::string base;
    bool base_is_default = !(env && *env);
    if (!base_is_default)
        base = env;
    else {
        const char *tmp = getenv("TEMP");
        if (!tmp || !*tmp)
            tmp = getenv("TMP");
        if (!tmp || !*tmp)
            tmp = getenv("TMPDIR");
        if (!tmp || !*tmp)
            tmp = "/tmp";
#ifdef _WIN32
        base = std::string(tmp) + "/pylua_plz";
#else
        // 多用户主机：默认缓存父目录带 uid（/tmp 全局可写，固定名可被他人先占并整目录替换）。
        base = std::string(tmp) + "/pylua_plz_" + std::to_string((unsigned)geteuid());
#endif
    }
    std::string key = std::string(zip_path) + "|" + entry;
    uint32_t content_crc = (uint32_t)mz_crc32(0, (const mz_uint8 *)data, len);
    char sub[48];
    snprintf(sub, sizeof(sub), "%08x-%08x-%x", (unsigned)mz_crc32(0, (const mz_uint8 *)key.data(), (mz_uint)key.size()),
             (unsigned)content_crc, (unsigned)len);
    const char *slash = strrchr(entry, '/');
    const char *base_name = slash ? slash + 1 : entry;

    std::error_code ec;
    fs::path dir = fs_path_of(base) / sub; // base 来自 getenv（ACP 字节；%TEMP% 可含非 ASCII 用户名）
    fs::path dest = dir / base_name;
#ifndef _WIN32
    auto cache_dir_owned = [&](const fs::path &d) -> bool {
        std::string dp = d.string();
        struct stat sb;
        return lstat(dp.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode) && sb.st_uid == geteuid();
    };
    auto cache_dir_safe = [&](const fs::path &d) -> bool {
        std::string dp = d.string();
        struct stat sb;
        return lstat(dp.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode) && sb.st_uid == geteuid() &&
               (sb.st_mode & 0777) == 0700;
    };
    // 默认父目录同样校验属主/非符号链接并收紧到 0700：仅校验叶子目录不足以阻止
    // “父目录被他人持有 → 整目录替换后再 dlopen”的劫持（审计-11 H12）。
    if (base_is_default) {
        fs::create_directories(fs_path_of(base), ec);
        if (ec) {
            gc_block_free(vm, data, 0);
            data = nullptr;
            std::string ds = fs_path_u8(fs_path_of(base));
            pyl_error(vm, EXC_IMPORT, "zip: cannot create cache dir '%s'", ds.c_str());
        }
        if (!cache_dir_owned(fs_path_of(base))) {
            gc_block_free(vm, data, 0);
            data = nullptr;
            std::string ds = fs_path_u8(fs_path_of(base));
            pyl_error(vm, EXC_IMPORT, "zip: unsafe cache dir '%s'", ds.c_str());
        }
        std::error_code pec0;
        fs::permissions(fs_path_of(base), fs::perms::owner_all, pec0);
        if (pec0 || !cache_dir_safe(fs_path_of(base))) { // chmod 后重新 lstat 校验
            gc_block_free(vm, data, 0);
            data = nullptr;
            std::string ds = fs_path_u8(fs_path_of(base));
            pyl_error(vm, EXC_IMPORT, "zip: cannot protect cache dir '%s'", ds.c_str());
        }
    }
#endif
    if (fs::exists(dest, ec) &&
#ifndef _WIN32
        cache_dir_safe(dir) &&
#endif
        zip_cached_file_ok(dest, data, len)) {
    } else {
        fs::create_directories(dir, ec);
        if (ec) {
            gc_block_free(vm, data, 0);
            std::string ds = fs_path_u8(dir);
            pyl_error(vm, EXC_IMPORT, "zip: cannot create cache dir '%s'", ds.c_str());
        }
#ifndef _WIN32
        // 多用户主机：目录名可预测，他人预建或符号链接目录不往里写（写进去的文件事后可被换掉）
        {
            if (!cache_dir_owned(dir)) {
                gc_block_free(vm, data, 0);
                std::string ds = fs_path_u8(dir);
                pyl_error(vm, EXC_IMPORT, "zip: unsafe cache dir '%s'", ds.c_str());
            }
            std::error_code pec;
            fs::permissions(dir, fs::perms::owner_all, pec);
            if (pec || !cache_dir_safe(dir)) { // chmod 后重新 lstat 复核 0700
                gc_block_free(vm, data, 0);
                std::string ds = fs_path_u8(dir);
                pyl_error(vm, EXC_IMPORT, "zip: cannot protect cache dir '%s'", ds.c_str());
            }
        }
#endif
        fs::path tmpf = dest;
        static std::atomic<uint64_t> tmp_seq{0};
        tmpf += ".tmp" + std::to_string((unsigned)ZIP_GETPID()) + "_" +
                std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
        {
            std::string tp = fs_path_u8(tmpf);
            FILE *f = fs_fopen_path(tmpf, "wb");
            if (!f) {
                gc_block_free(vm, data, 0);
                pyl_error(vm, EXC_IMPORT, "zip: cannot write '%s'", tp.c_str());
            }
            size_t wr = fwrite(data, 1, len, f);
            int c_rc = fclose(f);
            f = nullptr; // R12：规范 §8 释放后置空
            if (wr != (size_t)len || c_rc != 0) {
                std::error_code rec;
                fs::remove(tmpf, rec);
                gc_block_free(vm, data, 0);
                data = nullptr;
                pyl_error(vm, EXC_IMPORT, "zip: short write '%s'", tp.c_str());
            }
        }
        fs::rename(tmpf, dest, ec);
        if (ec) {
            // 竞态：他进程已落同名 → 内容逐字节核对通过即复用；对不上不得交给加载器
            std::error_code rec;
            fs::remove(tmpf, rec);
            if (!zip_cached_file_ok(dest, data, len)) {
                gc_block_free(vm, data, 0);
                data = nullptr;
                std::string ds = fs_path_u8(dest);
                pyl_error(vm, EXC_IMPORT, "zip: cannot place '%s'", ds.c_str());
            }
        }
    }
    gc_block_free(vm, data, 0);
    data = nullptr; // R12：规范 §8 释放后置空
    std::string out = fs_path_u8(dest);
    return strdup(out.c_str());
}

// VM 销毁：读者统一 end、落魄写态 finalize（防半写归档）、释放状态
void pyl_zip_destroy(VM &vm) {
    if (!vm.zip_state)
        return;
    ZipState *zs = (ZipState *)vm.zip_state;
    for (auto &kv : zs->writers) {
        mz_zip_writer_finalize_archive(&kv.second->arc); // best effort
        mz_zip_writer_end(&kv.second->arc);
        if (kv.second->fp) {
            fclose(kv.second->fp);
            kv.second->fp = nullptr;
        }
        delete kv.second;
    }
    for (auto &kv : zs->readers)
        zip_reader_close(kv.second);
    delete zs;
    zs = nullptr; // R12：规范 §8 释放后置空
    vm.zip_state = nullptr;
}

// zipfile 底座 natives 注入（rt_register_stdlib 尾部调用，先于脚本层执行）
void rt_register_zip(VM &vm) {
    z_reg_native(vm, "__zip_stat", zn_stat);
    z_reg_native(vm, "__zip_read", zn_read);
    z_reg_native(vm, "__zip_read_at", zn_read_at);
    z_reg_native(vm, "__zip_close", zn_close);
    z_reg_native(vm, "__zipw_begin", zn_wbegin);
    z_reg_native(vm, "__zipw_add", zn_wadd);
    z_reg_native(vm, "__zipw_end", zn_wend);
}

} // namespace pyl
