// zip.cpp — .plz（zip 归档）import 通道与 zipfile 模块底座（v0.13，miniz 3.1.2）。
// 容器层全走 mz_zip_reader/writer API（不手写 EOCD/中央目录解析）：
//   - 读者 per-VM 缓存持常开 mz_zip_archive（mtime+size 失效重开；VM 销毁统一 end）
//   - .pil-in-.plz 解包缓存：PYLUAPLZCACHE（缺省 %TEMP%/pylua_plz）下按
//     "zip路径|条目" 散列 + 内容 crc + 长度 建子目录，tmp+rename 原子落盘，跨运行复用
//     （复用前核对内容）
//   - 写态 per-VM map（mz_zip_writer）；close/vm_destroy finalize
// 错误双语义：import 通道（pyl_zip_read_entry/locate/extract）报 EXC_IMPORT
//（sys.path 上的坏 .plz 必须显式可诊断，不静默跳过）；zipfile 底座 natives 报
// EXC_VALUE（脚本层转 BadZipFile/ValueError）。

#include "../pyl.h"
#include "miniz.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <filesystem>
#include <ctime>
#include <atomic>

#ifdef _WIN32
#include <process.h>
#define ZIP_GETPID _getpid
#else
#include <unistd.h>
#include <sys/stat.h>
#define ZIP_GETPID getpid
#endif

namespace fs = std::filesystem;

namespace pyl {

namespace {

// 条目解压上限（单条目）——恶意/损坏归档的 usize 防线
constexpr uint64_t ZIP_ENTRY_MAX = 256ull * 1024 * 1024;

struct ZipArc {
  mz_zip_archive arc{};
  fs::file_time_type mtime{};
  uintmax_t fsize = 0;
};

struct ZipState {
  std::unordered_map<std::string, ZipArc> readers;   // 路径 → 常开读者
  std::unordered_map<std::string, mz_zip_archive*> writers;  // 路径 → 写态
};

ZipState* zstate(VM& vm) {  // notneedpin
  if (!vm.zip_state) vm.zip_state = new ZipState();
  return (ZipState*)vm.zip_state;
}

// 取或重开读者。文件不可访问 → false（探测路径的"未命中"）；
// 存在但 mz 解不开（非 zip/损坏）→ *corrupt 置 true（调用方按各自语义报错）
static mz_zip_archive* get_reader(VM& vm, const char* path, bool* corrupt) {
  *corrupt = false;
  ZipState* zs = zstate(vm);
  std::error_code ec;
  fs::path fp(path);
  fs::file_time_type mtime = fs::last_write_time(fp, ec);
  if (ec) return nullptr;
  uintmax_t fsize = fs::file_size(fp, ec);
  if (ec) return nullptr;
  auto it = zs->readers.find(path);
  if (it != zs->readers.end()) {
    if (it->second.mtime == mtime && it->second.fsize == fsize)
      return &it->second.arc;
    mz_zip_reader_end(&it->second.arc);  // 戳变化：关旧开新
    zs->readers.erase(it);
  }
  ZipArc za;
  za.mtime = mtime;
  za.fsize = fsize;
  // 必须在 map 节点内原地 init：mz 内部 state 持有指回宿主 mz_zip_archive 的回指针
  //（m_pZip）——先栈上 init 再拷入会使回指针悬空（central dir 首读幸存、后续 extract
  // 经回指针读错 FILE* → "file read failed"）
  auto ins = zs->readers.emplace(path, za);
  if (!mz_zip_reader_init_file(&ins.first->second.arc, path, 0)) {
    zs->readers.erase(ins.first);
    *corrupt = true;
    return nullptr;
  }
  return &ins.first->second.arc;
}

// 条目定位 + 提取（共享核）：未命中返回 nullptr 且 *miss=true；
// 加密/超大/提取失败按 ek 报错。返回 malloc 缓冲（调用方 free）
static void* extract_entry(VM& vm, mz_zip_archive* arc, const char* zip_path,  // notneedpin
                           const char* entry, ExcKind ek, bool* miss, uint32_t* out_len) {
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
    pyl_error(vm, ek, "zip: entry '%s' in '%s' too large (%llu bytes, limit %llu)",
              entry, zip_path, (unsigned long long)st.m_uncomp_size,
              (unsigned long long)ZIP_ENTRY_MAX);
  size_t n = 0;
  void* data = mz_zip_reader_extract_to_heap(arc, (mz_uint)idx, &n, 0);
  if (!data)
    pyl_error(vm, ek, "zip: extract failed for '%s' in '%s' (%s)", entry, zip_path,
              mz_zip_get_error_string(mz_zip_get_last_error(arc)));
  *out_len = (uint32_t)n;
  return data;
}

// ---------------- zipfile 模块底座 natives（挂 builtins，脚本层转语义）----------------

#define ARG(i) (vm.co->stack[args_base + (i)])

static Str* z_arg_str(VM& vm, Value v, const char* who) {  // notneedpin
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s expects a str argument", who);
  return (Str*)v_ptr(v);
}

// __zip_stat(path) → [(name, method, crc, csize, usize, (y,m,d,H,M,S)), ...]
//（mtime 在 C 侧 localtime 展开——脚本层免历法换算）。文件缺失/非 zip → ValueError
static Value zn_stat(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__zip_stat expects (path)");
  Str* p = z_arg_str(vm, ARG(0), "__zip_stat");
  bool corrupt = false;
  mz_zip_archive* arc = get_reader(vm, p->data, &corrupt);
  if (!arc)
    pyl_error(vm, EXC_VALUE, "zip: '%s' is not a readable zip archive", p->data);
  List* out = pyl_new_list(vm);
  // 循环内只有分配（串/元组/push 扩容）——不是 GC 点，out 与 row 无需 pin（2026-11-25 起）
  mz_uint n = mz_zip_reader_get_num_files(arc);
  for (mz_uint i = 0; i < n; i++) {
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(arc, i, &st))
      pyl_error(vm, EXC_VALUE, "zip: stat failed in '%s'", p->data);
    // m_time 为 unix time_t（miniz 3.1.2 stat 侧 mz_zip_dos_to_time_t 已把中央
    // 目录 DOS 位域换算完毕——miniz.c:4328 同源）。A9 曾误判为原样 DOS 位域做二次
    // 位域展开：time_t 位模式当日历字段 → 垃圾值随机落入合法区间（hour 命中
    // 0..23 概率 24/32，字段每 ~38 分钟跳变）→ suite 296 flaky 假绿后翻红。
    // C 侧 localtime 展开本地历法字段（CPython zip date_time 同为本地时）。线程安全变体
    //（2026-11-26，审核报告高危 16：localtime 返回的静态缓冲，多 VM 并发读取 infrolist 时互踩）
    time_t tt = (time_t)st.m_time;
    struct tm tmbuf;
#ifdef _WIN32
    struct tm* lt = localtime_s(&tmbuf, &tt) == 0 ? &tmbuf : nullptr;
#else
    struct tm* lt = localtime_r(&tt, &tmbuf);
#endif
    struct tm blank = {};
    if (!lt) lt = &blank;
    Value dt[6] = { pyl_int(vm, lt->tm_year + 1900), pyl_int(vm, lt->tm_mon + 1),
                    pyl_int(vm, lt->tm_mday),      pyl_int(vm, lt->tm_hour),
                    pyl_int(vm, lt->tm_min),       pyl_int(vm, lt->tm_sec) };
    Value fn = v_ptrv(pyl_str_new(vm, st.m_filename, (uint32_t)strlen(st.m_filename), false));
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

// __zip_read(path, name) → bytes | None（条目缺失）
static Value zn_read(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 2) pyl_error(vm, EXC_TYPE, "__zip_read expects (path, name)");
  Str* p = z_arg_str(vm, ARG(0), "__zip_read");
  Str* e = z_arg_str(vm, ARG(1), "__zip_read");
  bool corrupt = false;
  mz_zip_archive* arc = get_reader(vm, p->data, &corrupt);
  if (!arc)
    pyl_error(vm, EXC_VALUE, "zip: '%s' is not a readable zip archive", p->data);
  // 先建结果对象、再就地解压进它的数据区（2026-11-26，审核报告高危 38）：原先解到 malloc 的
  // 临时块再拷进对象，建对象时内存不足抛错走 longjmp、跳过 free——一次漏掉整条目（上限 256MB）。
  // 现在没有临时块：各项校验照旧，顺序同 extract_entry
  int idx = mz_zip_reader_locate_file(arc, e->data, nullptr, 0);
  if (idx < 0) return VAL_NONE;  // 未命中
  mz_zip_archive_file_stat st;
  if (!mz_zip_reader_file_stat(arc, (mz_uint)idx, &st))
    pyl_error(vm, EXC_VALUE, "zip: stat failed for '%s' in '%s'", e->data, p->data);
  if (st.m_bit_flag & 1)
    pyl_error(vm, EXC_VALUE, "zip: entry '%s' in '%s' is encrypted (unsupported)", e->data, p->data);
  if (st.m_uncomp_size > ZIP_ENTRY_MAX)
    pyl_error(vm, EXC_VALUE, "zip: entry '%s' in '%s' too large (%llu bytes, limit %llu)",
              e->data, p->data, (unsigned long long)st.m_uncomp_size,
              (unsigned long long)ZIP_ENTRY_MAX);
  uint32_t len = (uint32_t)st.m_uncomp_size;
  Bytes* b = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + len);
  b->len = len;
  b->hash = 0;  // 先清字段（gc_alloc 不清零）
  if (!mz_zip_reader_extract_to_mem(arc, (mz_uint)idx, b->data, st.m_uncomp_size, 0))
    pyl_error(vm, EXC_VALUE, "zip: extract failed for '%s' in '%s' (%s)", e->data, p->data,
              mz_zip_get_error_string(mz_zip_get_last_error(arc)));
  b->hash = str_hash(b->data, len);
  return v_ptrv(b);
}

// __zipw_begin(path) → True。已开写/建失败 → ValueError
static Value zn_wbegin(VM& vm, uint32_t args_base, int nargs, Dict*) {  // notneedpin
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__zipw_begin expects (path)");
  Str* p = z_arg_str(vm, ARG(0), "__zipw_begin");
  ZipState* zs = zstate(vm);
  // 同路径常开读者会挡写者初始化（miniz 写句柄与读句柄不共存）——先释放；
  // 语义即"开写作废读快照"，finalize 后读者按 mtime/size 失效自然重开
  auto rit = zs->readers.find(std::string(p->data, p->len));
  if (rit != zs->readers.end()) {
    mz_zip_reader_end(&rit->second.arc);
    zs->readers.erase(rit);
  }
  if (zs->writers.count(p->data))
    pyl_error(vm, EXC_VALUE, "zip: '%s' is already open for writing", p->data);
  mz_zip_archive* wz = new mz_zip_archive{};
  if (!mz_zip_writer_init_file(wz, p->data, 0)) {
    delete wz;
    pyl_error(vm, EXC_VALUE, "zip: cannot create '%s'", p->data);
  }
  zs->writers.emplace(std::string(p->data, p->len), wz);
  return VAL_TRUE;
}

// __zipw_add(path, name, data, level) → True。level 0=stored，1..9=deflate
static Value zn_wadd(VM& vm, uint32_t args_base, int nargs, Dict*) {  // notneedpin
  if (nargs != 4) pyl_error(vm, EXC_TYPE, "__zipw_add expects (path, name, data, level)");
  Str* p = z_arg_str(vm, ARG(0), "__zipw_add");
  Str* e = z_arg_str(vm, ARG(1), "__zipw_add");
  if (!v_is_byteslike(ARG(2)))
    pyl_error(vm, EXC_TYPE, "__zipw_add expects bytes-like data");
  int64_t level = 0;
  if (!v_as_int64(vm, ARG(3), &level) || level < 0 || level > 9)
    pyl_error(vm, EXC_VALUE, "__zipw_add level must be 0..9");
  ZipState* zs = zstate(vm);
  auto it = zs->writers.find(std::string(p->data, p->len));
  if (it == zs->writers.end())
    pyl_error(vm, EXC_VALUE, "zip: '%s' is not open for writing", p->data);
  mz_uint fl = (mz_uint)level;  // A9：miniz 低字节即压缩档（0=STORED，1..9 分级；原恒 DEFAULT 档）
  if (!mz_zip_writer_add_mem(it->second, e->data, v_bl_data(ARG(2)), v_bl_len(ARG(2)), fl))
    pyl_error(vm, EXC_VALUE, "zip: add '%s' to '%s' failed", e->data, p->data);
  return VAL_TRUE;
}

// __zipw_end(path) → True（finalize + 落盘中央目录）
static Value zn_wend(VM& vm, uint32_t args_base, int nargs, Dict*) {  // notneedpin
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__zipw_end expects (path)");
  Str* p = z_arg_str(vm, ARG(0), "__zipw_end");
  ZipState* zs = zstate(vm);
  auto it = zs->writers.find(std::string(p->data, p->len));
  if (it == zs->writers.end())
    pyl_error(vm, EXC_VALUE, "zip: '%s' is not open for writing", p->data);
  mz_zip_archive* wz = it->second;
  zs->writers.erase(it);
  mz_bool ok = mz_zip_writer_finalize_archive(wz);
  mz_zip_writer_end(wz);
  delete wz;
  wz = nullptr;  // R12：规范 §8 释放后置空
  if (!ok) pyl_error(vm, EXC_VALUE, "zip: finalize '%s' failed", p->data);
  return VAL_TRUE;
}

// __zip_close(path)：释放该归档的常开读者（ZipFile.close() 调用——Windows 下持句柄
// 不可删/改文件；未打开则静默）。写态不动（由 __zipw_end 收口）
static Value zn_close(VM& vm, uint32_t args_base, int nargs, Dict*) {  // notneedpin
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "__zip_close expects (path)");
  Str* p = z_arg_str(vm, ARG(0), "__zip_close");
  ZipState* zs = zstate(vm);
  auto it = zs->readers.find(std::string(p->data, p->len));
  if (it != zs->readers.end()) {
    mz_zip_reader_end(&it->second.arc);
    zs->readers.erase(it);
  }
  return VAL_NONE;
}

static void z_reg_native(VM& vm, const char* name, NativeFn fn) {  // notneedpin
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;  // 先清：gc_alloc 不清零，半建对象被回收扫到时不读垃圾字段
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set_str(vm, vm.builtins, n->name, v_ptrv(n));
}

}  // namespace

// ---------------- import 通道（EXC_IMPORT 语义；import.cpp 消费）----------------

// 读条目为 malloc 缓冲（调用方 free；同 pyl_read_file 契约）。
// 未命中（条目不存在）返回 nullptr；归档损坏/条目加密/超大 → EXC_IMPORT
char* pyl_zip_read_entry(VM& vm, const char* zip_path, const char* entry, uint32_t* out_len) {
  bool corrupt = false;
  mz_zip_archive* arc = get_reader(vm, zip_path, &corrupt);
  if (!arc) {
    if (corrupt)
      pyl_error(vm, EXC_IMPORT, "zip: '%s' is not a readable zip archive (on sys.path)", zip_path);
    return nullptr;  // 文件不可访问——按未命中继续下一 root
  }
  bool miss = false;
  uint32_t len = 0;
  void* data = extract_entry(vm, arc, zip_path, entry, EXC_IMPORT, &miss, &len);
  if (miss) return nullptr;
  *out_len = len;
  return (char*)data;
}

// 仅探测条目存在（.pil 第二轮用）。未命中 false；损坏 → EXC_IMPORT
bool pyl_zip_locate(VM& vm, const char* zip_path, const char* entry) {
  bool corrupt = false;
  mz_zip_archive* arc = get_reader(vm, zip_path, &corrupt);
  if (!arc) {
    if (corrupt)
      pyl_error(vm, EXC_IMPORT, "zip: '%s' is not a readable zip archive (on sys.path)", zip_path);
    return false;
  }
  return mz_zip_reader_locate_file(arc, entry, nullptr, 0) >= 0;
}

// 条目名防线（zip slip）：只收相对路径——各级分量非空、不是 "." / ".."、不含反斜杠、
// 盘符冒号与控制字符。解包目标是"缓存目录 / 末级分量"：fs::path::operator/ 遇绝对路径会
// 整体替换，末级分量过检后目标必落在缓存目录内
static bool zip_entry_name_ok(const char* entry) {
  if (!*entry) return false;
  for (const char* p = entry;;) {
    const char* q = strchr(p, '/');
    size_t n = q ? (size_t)(q - p) : strlen(p);
    if (n == 0 || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
      return false;
    for (size_t i = 0; i < n; i++) {
      unsigned char c = (unsigned char)p[i];
      if (c < 0x20 || c == 0x7f || c == '\\' || c == ':') return false;
    }
    if (!q) return true;
    p = q + 1;
  }
}

// 复用前核对：已存在的缓存文件必须与归档内容逐位一致（大小 + CRC32）。缓存目录名由可
// 预测的 CRC32 构成——被预置或篡改过的文件不得交给动态加载器
static bool zip_cached_file_ok(const fs::path& dest, uint32_t len, uint32_t crc) {
  std::string p = dest.string();
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return false;
  uint32_t total = 0;
  mz_ulong c = 0;
  bool err = false;
  unsigned char buf[16384];
  for (;;) {
    size_t n = fread(buf, 1, sizeof(buf), f);
    if (n == 0) {
      err = ferror(f) != 0;
      break;
    }
    c = mz_crc32(c, buf, n);
    total += (uint32_t)n;
  }
  fclose(f);
  return !err && total == len && (uint32_t)c == crc;
}

// .pil-in-.plz：条目解包到缓存目录，返回真实路径（malloc；调用方 free）。
// 目录名 = crc32("zip路径|条目") + 内容 crc32 + 长度——归档原地更新后条目内容一变即换目录，
// 不再命中陈旧 .pil；tmp+rename 原子落盘；已存在（跨运行缓存）的文件先核对内容再复用
char* pyl_zip_extract(VM& vm, const char* zip_path, const char* entry) {
  uint32_t len = 0;
  char* data = pyl_zip_read_entry(vm, zip_path, entry, &len);
  if (!data)
    pyl_error(vm, EXC_IMPORT, "zip: entry '%s' missing in '%s'", entry, zip_path);

  if (!zip_entry_name_ok(entry)) {
    free(data);  // 错误路径先释放（对齐 357/361 形态）
    pyl_error(vm, EXC_IMPORT, "zip: invalid entry name '%s'", entry);
  }

  const char* env = getenv("PYLUAPLZCACHE");
  std::string base;
  if (env && *env) base = env;
  else {
    const char* tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = getenv("TMP");
    if (!tmp || !*tmp) tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    base = std::string(tmp) + "/pylua_plz";
  }
  std::string key = std::string(zip_path) + "|" + entry;
  uint32_t content_crc = (uint32_t)mz_crc32(0, (const mz_uint8*)data, len);
  char sub[48];
  snprintf(sub, sizeof(sub), "%08x-%08x-%x",
           (unsigned)mz_crc32(0, (const mz_uint8*)key.data(), (mz_uint)key.size()),
           (unsigned)content_crc, (unsigned)len);
  const char* slash = strrchr(entry, '/');
  const char* base_name = slash ? slash + 1 : entry;

  std::error_code ec;
  fs::path dir = fs::path(base) / sub;
  fs::path dest = dir / base_name;
#ifndef _WIN32
  auto cache_dir_safe = [&](const fs::path& d) -> bool {
    std::string dp = d.string();
    struct stat sb;
    return lstat(dp.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode) && sb.st_uid == geteuid();
  };
#endif
  if (fs::exists(dest, ec) &&
#ifndef _WIN32
      cache_dir_safe(dir) &&
#endif
      zip_cached_file_ok(dest, len, content_crc)) {
    free(data);
    data = nullptr;  // R12：规范 §8 释放后置空
  } else {
    fs::create_directories(dir, ec);
    if (ec) {
      free(data);
      pyl_error(vm, EXC_IMPORT, "zip: cannot create cache dir '%s'", dir.string().c_str());
    }
#ifndef _WIN32
    // 多用户主机：目录名可预测，他人预建或符号链接目录不往里写（写进去的文件事后可被换掉）
    {
      if (!cache_dir_safe(dir)) {
        free(data);
        pyl_error(vm, EXC_IMPORT, "zip: unsafe cache dir '%s'", dir.string().c_str());
      }
      std::error_code pec;
      fs::permissions(dir, fs::perms::owner_all, pec);
      if (pec) {
        free(data);
        pyl_error(vm, EXC_IMPORT, "zip: cannot protect cache dir '%s'", dir.string().c_str());
      }
    }
#endif
    fs::path tmpf = dest;
    // 临时名 = pid + 进程内自增序号（2026-11-26，审核报告高危 16：原先只带 pid——同进程多线程
    // 解同一 .plz 条目时写同一个临时文件，先完成者的 rename 因对方仍持有句柄而失败）
    static std::atomic<uint64_t> tmp_seq{0};
    tmpf += ".tmp" + std::to_string((unsigned)ZIP_GETPID()) + "_" +
            std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    {
      std::string tp = tmpf.string();
      FILE* f = fopen(tp.c_str(), "wb");
      if (!f) {
        free(data);
        pyl_error(vm, EXC_IMPORT, "zip: cannot write '%s'", tp.c_str());
      }
      size_t wr = fwrite(data, 1, len, f);
      int c_rc = fclose(f);
      f = nullptr;  // R12：规范 §8 释放后置空
      free(data);
      data = nullptr;  // R12：规范 §8 释放后置空
      if (wr != (size_t)len || c_rc != 0) {
        std::error_code rec;
        fs::remove(tmpf, rec);
        pyl_error(vm, EXC_IMPORT, "zip: short write '%s'", tp.c_str());
      }
    }
    fs::rename(tmpf, dest, ec);
    if (ec) {
      // 竞态：他进程已落同名 → 内容核对通过即复用；对不上（被占住换不掉的异种文件）不得交给加载器
      std::error_code rec;
      fs::remove(tmpf, rec);
      if (!zip_cached_file_ok(dest, len, content_crc))
        pyl_error(vm, EXC_IMPORT, "zip: cannot place '%s'", dest.string().c_str());
    }
  }
  std::string out = dest.string();
  return strdup(out.c_str());
}

// VM 销毁：读者统一 end、落魄写态 finalize（防半写归档）、释放状态
void pyl_zip_destroy(VM& vm) {  // notneedpin
  if (!vm.zip_state) return;
  ZipState* zs = (ZipState*)vm.zip_state;
  for (auto& kv : zs->writers) {
    mz_zip_writer_finalize_archive(kv.second);  // best effort
    mz_zip_writer_end(kv.second);
    delete kv.second;
  }
  for (auto& kv : zs->readers) mz_zip_reader_end(&kv.second.arc);
  delete zs;
  zs = nullptr;  // R12：规范 §8 释放后置空
  vm.zip_state = nullptr;
}

// zipfile 底座 natives 注入（rt_register_stdlib 尾部调用，先于脚本层执行）
void rt_register_zip(VM& vm) {  // notneedpin
  z_reg_native(vm, "__zip_stat", zn_stat);
  z_reg_native(vm, "__zip_read", zn_read);
  z_reg_native(vm, "__zip_close", zn_close);
  z_reg_native(vm, "__zipw_begin", zn_wbegin);
  z_reg_native(vm, "__zipw_add", zn_wadd);
  z_reg_native(vm, "__zipw_end", zn_wend);
}

}  // namespace pyl

