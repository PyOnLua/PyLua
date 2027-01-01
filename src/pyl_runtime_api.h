// pyl_runtime_api.h — 核心/运行时/标准库/AIO/插件内部 API 声明
#pragma once
#include "pyl_vm.h"

namespace pyl {

Value pyl_int(VM &vm, int64_t i); // int48 快路径，溢出走堆 Int64（non-reentrant: 无用户代码/GC 点）
Value pyl_float(VM &vm, double d);
// v_as_* / v_is_* 契约：纯数值判断，不调用 __index__、不抛异常、不重入。
bool v_as_int64(VM &vm, Value v, int64_t *out);     // int48 / bool / Int64对象（BigInt 恒 false）
bool v_as_double(VM &vm, Value v, double *out);     // double/int/bool/Int64/BigInt → double；非数值或 BigInt 超出 double 范围返回 false
bool v_is_int_kind(VM &vm, Value v);                // int48/bool/Int64

// ---------------- 任意精度整数 ----
inline bool v_is_bigint(Value v) { return v_is_ptr(v) && ((BigInt *)v_ptr(v))->h.tt == T_BIGINT; }
BigInt *bi_of_value(VM &vm, Value v);                             // int48/Int64/BigInt → BigInt（借用指针）
BigInt *bi_from_i64(VM &vm, int64_t v);                           // |v| 可超 i64 界（如 INT64_MIN 取幅度）
BigInt *bi_from_u64(VM &vm, uint64_t v);                          // u64 正域（>INT64_MAX 唯一通道；new_int_u64 槽内供）
bool bi_as_u64(BigInt *b, uint64_t *out);                         // u64 正域读回（as_int_u64 槽内供；负/超域 false）
BigInt *bi_from_dec(VM &vm, const char *s, uint32_t n, bool *ok); // 十进制（含 ± 与 _）
BigInt *bi_from_base(VM &vm, int base, const char *digits, uint32_t n);             // 2/8/10/16 无符号数字串
BigInt *bi_from_int_literal(VM &vm, const char *s, uint32_t n, int base, bool *ok); // int(str, base) 全串校验
Str *bi_to_str(VM &vm, BigInt *b);
double bi_to_double(VM &vm, BigInt *b);                   // |v|≥1.8e308 抛 OverflowError
Value bi_canonical(VM &vm, BigInt *b);                    // fits i64 → pyl_int；否则 BigInt 值
Value big_arith(VM &vm, Op op, BigInt *a, BigInt *b);     // + - * / // % **（Python 语义）
Value big_pow_i(VM &vm, int64_t base, int64_t exp);       // 整幂（exp ≥ 0）
Value big_shift(VM &vm, BigInt *a, int64_t n, bool left); // a<<n / a>>n（n ≥ 0）
int bi_cmp_i64(BigInt *b, int64_t v);                     // -1/0/1（精确）
Value big_bitwise_op(VM &vm, Op op, BigInt *a, BigInt *b);
Value big_bnot(VM &vm, BigInt *a);                // ~bigint = -x-1
Str *bi_to_base_str(VM &vm, BigInt *b, int base); // hex(16)/oct(8)/bin(2) 字符串（%x/%o 与内建进制函数）
// int.to_bytes / int.from_bytes 底座（bigint.cpp）
Bytes *bi_mag_bytes(VM &vm, BigInt *b);                                       // |b| 的最小大端字节串（零 → 长度 0）
BigInt *bi_from_mag_bytes(VM &vm, const uint8_t *p, uint32_t n, bool little); // 无符号幅度按字节序装 BigInt（已 trim）
bool bi_fill_be(VM &vm, BigInt *b, uint8_t *out, uint32_t length);            // |b| 填大端 length 字节；false=放不下

// ---------------- decimal ----
// 一切触 mpd_t 的路径在本 TU
inline bool v_is_decimal(Value v) { return v_is_ptr(v) && ((Decimal *)v_ptr(v))->h.tt == T_DECIMAL; }
inline bool v_is_decctx(Value v) { return v_is_ptr(v) && ((DecCtx *)v_ptr(v))->h.tt == T_DECCTX; }
void dec_free_mpd(void *p);                        // GC sweep 调（mpd_del；禁碰 VM）
void dec_register_exc(VM &vm, int idx, Value cls); // 脚本注册信号类（idx=信号序号 0..8）
Value dec_exc_cls(VM &vm, int idx);                // VAL_NONE=未注册（raise 回落内建异常）
DecCtx *dec_ctx_current(VM &vm);                   // vm.dec_ctx（懒建默认 preset；隐式 context 快路径）
void dec_ctx_set_current(VM &vm, Value ctx);
Value dec_ctx_new_value(VM &vm);                         // 新 Context（默认 preset；T_DECCTX 值）
Value dec_construct(VM &vm, Value arg, DecCtx *use_ctx); // str/int/float(精确)/tuple/Decimal
Value dec_from_int_exact(VM &vm, Value v);               // int48/Int64/BigInt → Decimal（不舍入）
Value dec_arith(VM &vm, Op op, Value a, Value b);        // + - * / // % **（Decimal×{Decimal,int}）
bool dec_eq_values(VM &vm, Value a, Value b);            // 数值相等（qNaN→False；其余走信号语义）
int dec_cmp_values(VM &vm, Value a, Value b);            // -1/0/1；2=无序（NaN——有序比较按陷阱语义抛）
uint64_t dec_hash(VM &vm, Decimal *d);                   // CPython 数值哈希（与 float/int 对齐；NaN 抛）
Str *dec_to_str(VM &vm, Decimal *d);                     // sci 形态（str；capitals 经当前 ctx）
Str *dec_to_repr(VM &vm, Decimal *d);                    // Decimal('...') 形态
bool dec_truthy(Decimal *d);                             // 仅零值 False（NaN/Inf 为 True）
Value dec_to_int(VM &vm, Decimal *d);                    // 截断（int；非整值截向零，CPython 同）
double dec_to_double(VM &vm, Decimal *d);                // float（超界抛 OverflowError）
Value dec_unary(VM &vm, Op op, Value a);                 // OP_SUB→-d / OP_ADD→+d（施 context 舍入）
Value dec_abs(VM &vm, Value a);                          // abs(d)（Context 舍入施 final）
Value dec_divmod(VM &vm, Value a, Value b);              // divmod（(q,r) Python 符号；非 decimal 对 VAL_UNDEF）
// Context 属性拦截（object.cpp get/setattr 咽喉点）+ 构造器（prim_type_call 分发）
bool dec_ctx_getattr(VM &vm, DecCtx *c, Str *name, Value *out);
void dec_ctx_setattr(VM &vm, DecCtx *c, Str *name, Value v);
Value dec_ctx_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value dec_round_builtin(VM &vm, Value d, int64_t nd, bool has_nd);

// 容器构造：全部返回【未根】对象；调用方必须立即写回栈槽/容器，或显式 Root<...> 后再跨 safepoint。
// non-reentrant: 仅分配/初始化，不跑用户代码、无 GC 点。
List *pyl_new_list(VM &vm);
// 已知元素数：总大小 ≤ kListInlineMax 时整个列表内联在对象里（容量由分配大小推出，≥ n），
// 否则默认对象 + 外置块。同样返回未根对象。
List *pyl_new_list_n(VM &vm, uint32_t n);
List *pyl_new_list_tmp(VM &vm);
void list_push_slow(VM &vm, List *l, Value v);
// 热路径：容量未满时直接写入并走内联屏障；扩容/溢出/报错回落冷路径。
// non-reentrant: 仅分配/写屏障或报错，不跑用户代码、无 GC 点。
inline void list_push(VM &vm, List *l, Value v) {
    if (PYL_MM_LIKELY(l->size < l->cap)) {
        list_observe_val(l, v);
        l->items[l->size++] = v;
        gc_barrier_chunk(vm, (GCObject *)l, (l->size - 1u) >> 6, v);
        return;
    }
    list_push_slow(vm, l, v);
}
void list_reserve(VM &vm, List *l, uint32_t need); // 一次性预留容量（已知元素数的批量填充）
void list_extend_bulk(VM &vm, List *l, Value src); // 原位批量追加（src=T_LIST|T_TUPLE，带写屏障）
Tuple *pyl_new_tuple(VM &vm, const Value *items, uint32_t n);
Tuple *pyl_new_tuple_n(VM &vm, uint32_t n); // 半建元组：len=0 分配，调用方填 items[0..n) 后置 len=n
Dict *pyl_new_dict(VM &vm);
Dict *pyl_new_dict_tmp(VM &vm);
Dict *pyl_new_dict_old(VM &vm); // 直接落老年代（非移动）：宿主/引擎长期裸 Dict* 缓存
bool dict_get(VM &vm, Handle<Dict> d, Value k, Value *out);
void dict_reserve(VM &vm, Handle<Dict> d, uint32_t n); // 预置容量（字面量/kwargs 已知条目数）
int32_t dict_find_index(VM &vm, Handle<Dict> d, Value k);
void dict_set(VM &vm, Handle<Dict> d, Value k, Value v); // 覆盖或插入（保序）
// 查找即插入：单趟探测——未命中插入并返回 true，命中返回 false 且值不动。
bool dict_add_if_absent(VM &vm, Handle<Dict> d, Value k, Value v);
bool dict_del(VM &vm, Handle<Dict> d, Value k);
void dict_clear(VM &vm, Handle<Dict> d);               // 清空：释放条目块与索引表（不跑用户代码、不分配）
void dict_del_at(VM &vm, Handle<Dict> d, uint32_t ei); // 按条目下标删（不重入；ei 须是当前活条目）
// 字符串键专用变体：键恒为 Str*。generic 表上回退通用路径（可重入 __hash__/__eq__）。
// 仅保留兼容（无内部调用方）；内部一律用下方 *_internal 变体。
bool dict_get_str(VM &vm, Handle<Dict> d, Str *k, Value *out);
// 不重入：VM 内部按名访问（属性字典 / 模块全局 / 类字典 / 方法表 / kwargs / 注册表）一律用 *_internal：
// generic 表也只按 str 键探测，不执行用户 __hash__/__eq__，不触发 GC。
bool dict_get_str_internal(VM &vm, Handle<Dict> d, Str *k, Value *out);
void dict_set_str_internal(VM &vm, Handle<Dict> d, Str *k, Value v);
bool dict_del_str_internal(VM &vm, Handle<Dict> d, Str *k);
int32_t dict_find_index_str_internal(VM &vm, Handle<Dict> d, Str *k);
bool dict_get_str_join_view(VM &vm, Handle<Dict> d, const char *a, uint32_t an, char sep, const char *b, uint32_t bn,
                            Value *out);                                               // 无临时 Str 查找 a<sep>b
bool dict_get_str_view(VM &vm, Handle<Dict> d, const char *p, uint32_t n, Value *out); // 无临时 Str 查找 p
void dict_set_str(VM &vm, Handle<Dict> d, Str *k, Value v);
bool dict_del_str(VM &vm, Handle<Dict> d, Str *k);
// 批量快路径：仅收非 generic 且键全为可无重入复制的 plain 类型（int/float/bool/None/str/bytes/...）；
// 不满足返回 false 且目标未改动（调用方回退逐项 dict_set）。dst 须为空 / 可追加。
bool dict_clone_plain(VM &vm, Value dst, Value src);
bool dict_merge_plain(VM &vm, Value dst, Value src);
// 无分配语义快路径（int48/str 键、非 generic 表；调用方保证无 GC 点/重入）：
// 返回 0=未处理（回退慢路径）、1=命中覆盖、2=新插入；dict_try_get_fast 命中返回 true。
int dict_try_set_fast(VM &vm, Dict *d, Value k, Value v, uint32_t *ei_out = nullptr);
bool dict_try_setdefault_fast(VM &vm, Dict *d, Value k, Value v, Value *out);
bool dict_try_get_fast(Dict *d, Value k, Value *out, uint32_t *ei_out = nullptr);
// 集合/成员快路径：has 返回 true=已判定（*found），false=回落；del 同；键限 int48/str 且表非 generic。
bool dict_try_has_fast(Dict *d, Value k, bool *found);
bool dict_try_del_fast(VM &vm, Dict *d, Value k, bool *found);
// 全部活键是否同型快速键（1=int48, 2=str, 0=空表）；非 generic 且无重入/异型键返回 true。
bool dict_keys_homogeneous_fast(const Dict *d, int *kind);
bool dict_setdefault_plain_fast(VM &vm, Handle<Dict> d, Value k, Value v, Value *out);
bool dict_pop_fast(VM &vm, Handle<Dict> d, Value k, Value *out, bool *applied);
bool dict_fill_keys_plain(VM &vm, Value dst, Value src, Value fill);
// 清扫/析构路径专用：删 int 键且不做删除后整理（不 rehash、不分配、不抛错）。
bool dict_del_int_no_rehash(VM &vm, Handle<Dict> d, int64_t k);
int32_t dict_find_index_str(VM &vm, Handle<Dict> d, Str *k);
Range *pyl_new_range(VM &vm, int64_t a, int64_t b, int64_t step);
uint64_t range_count(Range *r);
Slice *pyl_new_slice(VM &vm, Value start, Value stop, Value step);
Value pyl_slice_indices(VM &vm, Handle<Slice> s, int64_t len); // slice.indices(length)（CPython AdjustIndices 同型）
// SLICE_GET 快路：精确 str/bytes/bytearray + None/精确 int 分量时直接切片（不建 Slice 对象）；
// 非法分量/step=0/越界错误情形返回 false，由调用方走通用 Slice + pyl_getitem 路径。
bool pyl_slice_get_fast(VM &vm, Value obj, Value start, Value stop, Value step, Value *out);
Set *pyl_new_set(VM &vm, bool frozen);
Set *pyl_new_set_tmp(VM &vm, bool frozen);
bool set_add(VM &vm, Handle<Set> s, Value v); // 已存在返回 false
bool set_has(VM &vm, Handle<Set> s, Value v);
bool set_add_str(VM &vm, Handle<Set> s, Str *k); // 已存在返回 false
File *pyl_new_file(VM &vm, FILE *fp, bool writable, bool binary = false, Str *enc = nullptr, Str *errs = nullptr,
                   Str *name = nullptr, Str *mode_s = nullptr);
FILE *file_stream(VM &vm, File *f);
// 文本编码解析：显式 f->enc 优先；标准流在 Win 控制台下取当前控制台代码页对应 "cp<N>"（新分配 Str，
// 调用方须保证跨 safepoint 存活）；否则 nullptr（文本默认 UTF-8 / binary）。
Str *file_text_encoding(VM &vm, File *f, FILE *stream);
Value file_readline_value(VM &vm, File *f); // binary 模式产 bytes；EOF 返回 VAL_UNDEF
// ---------------- Unicode 大小写 ----
// 码点级 simple/full case mapping 与判定（表由 tools/gen_case_tables.py 生成；full 优先——CPython str.upper/lower 即
// full case 语义，如 ß→SS）
uint32_t pyl_uni_upper1(uint32_t cp); // 无映射返回 cp
uint32_t pyl_uni_lower1(uint32_t cp);
bool pyl_uni_upper_mapped(uint32_t cp); // 该码点是否存在 upper 映射（full/simple 任一）
bool pyl_uni_lower_mapped(uint32_t cp); // 该码点是否存在 lower 映射（full/simple 任一）
uint32_t pyl_uni_title1(uint32_t cp);                       // 无 title 专属映射返回 0xFFFFFFFF（回落 upper）
const char *pyl_uni_upper_full(uint32_t cp, uint32_t *len); // nullptr = 无
const char *pyl_uni_lower_full(uint32_t cp, uint32_t *len);
const char *pyl_uni_title_full(uint32_t cp, uint32_t *len);
bool pyl_uni_case_isupper(uint32_t cp);
bool pyl_uni_case_islower(uint32_t cp);
bool pyl_uni_case_istitle(uint32_t cp);
bool pyl_uni_case_cased(uint32_t cp);
bool pyl_uni_id_start(uint32_t cp);    // XID_Start（非 ASCII；str.isidentifier 首字符）
bool pyl_uni_id_continue(uint32_t cp); // XID_Continue（非 ASCII；后续字符）

// ---------------- bytes / bytearray ----
// 高频构造点内联：调用方直接展开 gc_alloc（其内再内联 Heap 小对象快路径）
inline Bytes *pyl_new_bytes(VM &vm, const void *p, uint32_t n) {
    Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + n);
    b->hash = 0;
    b->len = n;
    if (n)
        memcpy(b->data, p, n);
    return b;
}
Bytes *pyl_bytes_concat(VM &vm, const void *a, uint32_t an, const void *b, uint32_t bn);
// ---------------- 多编码转换 ----
// errors: "strict"(默认)/"ignore"/"replace"
Bytes *pyl_codec_encode(VM &vm, Str *s, Str *enc, Str *errors);
Str *pyl_codec_decode(VM &vm, const uint8_t *p, uint32_t n, Str *enc, Str *errors);
bool pyl_enc_is_utf8(Str *enc);  // 编码别名解析后是否 UTF-8（file 直写/直读快路）
bool pyl_enc_is_ascii(Str *enc); // 编码别名解析后是否 ascii
// 内置表探针（强制走 codec_tables.inc，绕过平台 API——单测/诊断锁兜底路径）
// ---------------- 进程边界转码 ----
// 系统边界（文件名/环境变量等）↔ pyl str(UTF-8) 唯一通道，内部处理恒 UTF-8：Windows 走宽字符 API（UTF-16 中转）
const char *pyl_preferred_encoding(); // 进程级缓存（Win=GetACP"cp%d" / POSIX=nl_langinfo）
// 标准流控制台编码（Win 控制台且 CP≠65001 时 "cp<N>"；重定向/POSIX 返回 nullptr=UTF-8）
const char *pyl_console_stream_encoding(FILE *fp);
// 原始文本写标准流：Win 控制台按 CP 转码（不可映射退化为 '?'，无 GC/无异常）；其余直写
void pyl_console_fwrite(FILE *fp, const char *s, size_t n);
#ifdef _WIN32
wchar_t *pyl_u8_to_wide(const char *s, uint32_t n);  // UTF-8 → NUL 结尾宽串（尽力 U+FFFD）
char *pyl_wide_to_u8(const wchar_t *w, uint32_t wn); // 宽串 → NUL 结尾 UTF-8
char *pyl_acp_to_u8(const char *s);                  // ACP 字节 → NUL 结尾 UTF-8（CLI -c 同型）
wchar_t *pyl_acp_to_wide(const char *s);             // ACP 字节 → NUL 结尾宽串（窄路径转 fs::path 用）；失败 nullptr
#else
bool pyl_boundary_is_utf8();                         // preferred 为 UTF-8/ascii 族 → 边界字节直通零拷贝
char *pyl_boundary_to_u8(const char *s, size_t n);   // preferred → UTF-8（EILSEQ→U+FFFD 尽力）
char *pyl_boundary_from_u8(const char *s, size_t n); // UTF-8 → preferred（EILSEQ→'?' 尽力）
#endif
// ---------------- 进程级崩溃转储（排障） ----------------
// Windows：PYLUA_CRASH_DUMP opt-in（"1"=默认名 <tag>_crash_<pid>.dmp，其它=显式路径；空/0=不装）。
// 安装未处理异常过滤器：写 minidump（dbghelp 动态载入，无链接依赖）+ 线程/异常摘要，然后转调
// 先前已装的过滤器（CLI/tests 各有自己的文本法证）。PYLUA_CRASH_DUMP_FULL=1 追加整堆内存。
// 非 Windows 空实现。须在既有 SetUnhandledExceptionFilter 之后调用（本函数保存并转调它）。
void pyl_install_crash_dump(const char *tag);
// ---------------- native 方法 doc 旁表 ----
// 静态 C 常量表（零 GC 足迹，不动 struct Native 布局/traverse）
const char *pyl_native_doc(const char *owner, const char *name);
ByteArray *pyl_new_bytearray(VM &vm, const void *p, uint32_t n);
Array *pyl_new_array(VM &vm, char tc);
Value arr_get_elem(VM &vm, Array *a, uint32_t i);
void arr_encode_elem(VM &vm, uint8_t tc, uint8_t *p, Value v);
void arr_set_elem(VM &vm, Array *a, uint32_t i, Value v);
uint8_t arr_itemsize(const Array *a);
char arr_typecode_char(const Array *a);
void arr_reserve(VM &vm, Array *a, uint32_t need_elems);
bool arr_eq(VM &vm, Handle<Array> a, Handle<Array> b);
bool arr_elem_eq(VM &vm, Handle<Array> a, uint32_t i, Value v);
Str *arr_repr(VM &vm, Handle<Array> a);
Array *arr_concat(VM &vm, Array *a, Array *b);
Array *arr_repeat(VM &vm, Array *a, int64_t n);
Array *arr_slice(VM &vm, Array *a, int64_t lo, int64_t hi, int64_t st);
Value arr_type_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
void rt_register_array_core(VM &vm); // array 模块（runtime/array_mod.cpp）
Value lru_call(VM &vm, uint32_t func_idx, int nargs, Handle<Dict> kw);
void rt_register_lru(VM &vm); // lru_cache 内核（runtime/lru_mod.cpp）
void bytearray_reserve(VM &vm, ByteArray *b, uint32_t need);
void bytearray_push(VM &vm, ByteArray *b, uint8_t c);
// 导出计数门禁（memoryview 轮）：bytearray 被视图导出期间禁止变长（CPython _canresize 同款BufferError）
void bytearray_check_resize(VM &vm, const ByteArray *b);
inline bool v_is_byteslike(Value v) { // bytes | bytearray（承载层等价）
    return v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY);
}
inline bool v_is_memview(Value v) {                  // memoryview——单独判据，勿并入 v_is_byteslike
    return v_is_ptr(v) && v_ptr(v)->tt == T_MEMVIEW; // （后者是 eq/cmp/slice 的"切片产同型"语义域）
}
inline const uint8_t *v_bl_data(Value v) { // 内容访问（两型统一）
    return v_ptr(v)->tt == T_BYTES ? (const uint8_t *)((Bytes *)v_ptr(v))->data : ((ByteArray *)v_ptr(v))->data;
}
inline uint32_t v_bl_len(Value v) {
    return v_ptr(v)->tt == T_BYTES ? ((Bytes *)v_ptr(v))->len : ((ByteArray *)v_ptr(v))->size;
}
DictView *pyl_new_dictview(VM &vm, Dict *d, uint8_t kind); // 0 keys/1 values/2 items
MappingProxy *pyl_new_mappingproxy(VM &vm, Dict *d);       // 类 __dict__ 的只读视图
Set *pyl_dictview_as_set(VM &vm, Handle<DictView> v);      // keys/items 物化（调用方挂根）
// ---------------- memoryview ----
// 1 维 'B' 视图：owner=bytes（只读）|bytearray（可写，导出计数 +1）。调用方保证 owner 已挂根
MemView *pyl_new_memview(VM &vm, Value owner);
// 供 mv_ctor / cast / slice 复用的元素解包（unpack_single）
Value mv_unpack_one(VM &vm, const uint8_t *p, uint8_t fmt, uint32_t itemsize);
// 元素写入（pack_single）：按 fmt 校验并写 *p
void mv_pack_one(VM &vm, uint8_t *p, uint8_t fmt, uint32_t itemsize, Value v);
// 原生格式码 → 元素字节数（0=非原生；cast 校验用；'Zf'/'Zd' 不收——无 complex）
uint32_t mv_itemsize_of(uint8_t fmt);
// ---- memoryview 辅助函数（object.cpp 定义） ----
void mv_check_live(VM &vm, MemView *m);             // released → ValueError（CPython CHECK_RELEASED）
const uint8_t *mv_elem1(MemView *m, int64_t k);     // 1 维第 k 元素地址（k 已在界内）
const uint8_t *mv_flat_addr(MemView *m, int64_t k); // C 序扁平下标 → 元素地址（ND 逐维商余）
uint8_t mv_contig_of(uint8_t ndim, uint32_t itemsize, const int64_t *shape,
                     const int64_t *strides); // CPython init_flags 同型连续位
Value mv_derive(VM &vm, MemView *m, const uint8_t *data, uint32_t len, uint8_t readonly, const int64_t *shape,
                const int64_t *strides); // 派生视图（切片/cast/toreadonly）
// 消费端统一解包（bytes|bytearray|memoryview → 数据指针+字节数）
bool pyl_buffer_view(VM &vm, Value v, const uint8_t **data, uint32_t *len);

// ---------------- thread_shared（进程内共享区 + memoryview 零拷贝视图） ----------------
// 共享区句柄视图构造（object.cpp 实现）：offset/count 以元素为单位（Buffer itemsize=1；
// Array 按型码），step 为元素步长；Queue 拒绝（只能经 reserve/acquire 取槽视图）。
Value pyl_new_shared_view(VM &vm, Value block, uint32_t offset, uint32_t count, int64_t step, uint8_t readonly);
// 字节偏移视图（Queue 槽视图用；相对 block->data 的字节偏移，itemsize=1/'B'）
Value pyl_new_shared_byte_view(VM &vm, Value block, uint64_t byte_off, uint32_t count, uint8_t readonly);
void pyl_thread_shared_region_release(void *region); // 句柄回收：refs--，归零释放 region
void pyl_thread_shared_shutdown(void);               // 进程退出：置关闭标志，唤醒等待者
void rt_register_thread_shared(VM &vm);              // 注册 _thread_shared 原生模块
void rt_register_thread_shared_methods(VM &vm);      // PK_SHARED 方法表登记
void pyl_thread_shared_clear_shutdown(void);         // 全部线程 join 后清除关闭标志（新 VM 周期）
uint64_t pyl_thread_shared_new_owner_token(void);    // 分配进程内唯一 64 位执行上下文 owner token（不复用）
uint64_t pyl_thread_shared_owner_token(VM &vm);      // 取当前执行上下文 owner token（缺失时惰性补发）
bool pyl_thread_shared_getattr(VM &vm, SharedObj *s, Str *name, Value *out); // capacity/kind 等
// SharedMap（thread_shared 轮 SharedMap 扩展）：键/值为 bytes（str 按 UTF-8 自动转换），
// 所有操作在 region 内单自旋锁下完成；数值辅助在锁内解包/回写。
uint64_t pyl_thread_shared_map_count(SharedObj *s); // entry_count（加锁快照）
Value pyl_thread_shared_map_get(VM &vm, Value block, Value key, Value def, bool has_def);
void pyl_thread_shared_map_set(VM &vm, Value block, Value key, Value value);
bool pyl_thread_shared_map_del(VM &vm, Value block, Value key);
bool pyl_thread_shared_map_contains(VM &vm, Value block, Value key);

uint64_t pyl_hash(VM &vm, Value v);
// object.__hash__ 的身份哈希：指针对象取稳定身份号，立即数走纯值哈希；不经过 __hash__ 分派。
uint64_t pyl_identity_hash(VM &vm, Value v);
// ============ B 轨写回：重入调用族的结果写回收进被调函数 ============
// 背景：元方法/property/__iter__ 等用户代码重入可触发 stack_grow 搬栈——调用方的缓存
// base（解释器循环唯一内部指针）跨调用即陈旧。
#define PYL_NO_SLOT 0xFFFFFFFFu
#define PYL_WB(vm, dst, val)                                                                                           \
    do {                                                                                                               \
        if ((dst) != PYL_NO_SLOT)                                                                                      \
            (vm).co->ci->base[dst] = (val);                                                                            \
    } while (0)
bool pyl_eq(VM &vm, Value a, Value b);               // Python ==
bool pyl_ne(VM &vm, Value a, Value b);               // Python !=（__ne__ 优先，回落 !pyl_eq）
bool pyl_eq(VM &vm, Value a, Value b, uint32_t dst); // B 轨：结果写 ci->base[dst]
bool pyl_ne(VM &vm, Value a, Value b, uint32_t dst);
// cmpop（dst 重载的 bool 映射，Lua luaT_order 同型收编）
int pyl_cmp(VM &vm, Value a, Value b, uint8_t cmpop = 0);
bool pyl_set_subset(VM &vm, Value a, Value b); // a ⊆ b（集合偏序；两侧须是 T_SET）
Value pyl_payload(VM &vm, Value v, uint8_t kind);
int pyl_cmp(VM &vm, Value a, Value b, uint32_t dst, uint8_t cmpop); // B 轨
PrimKind pyl_prim_kind(VM &vm, Value v);
// 元类判定：类的 MRO 里含 type（type 自身除外——它由内建构造入口接住；object 的 MRO 不含 type）。
bool type_is_meta(VM &vm, Type *t);
Value type_find_attr(VM &vm, Type *t, Str *name); // mro 顺序类属性查找，未命中 VAL_UNDEF
// ---- 对象布局 shape（item 2）----
Shape *shape_root_for(VM &vm, Type *t);                                    // 类空布局根（惰性建）
Shape *shape_child(VM &vm, Shape *base, Str *key, uint32_t *slot_out);     // 转移/共享；nullptr=超限（调用方物化）
int32_t shape_find_slot(Shape *s, Str *name);                              // 沿父链查键 → 槽下标；-1=无
void pyl_inst_materialize(VM &vm, Value obj);                              // 快速模式 → 字典模式（幂等；含 barrier）
bool pyl_inst_attr_get(VM &vm, Value obj, Str *name, Value *out);          // 实例自有属性（attrs 或 shape 槽）
bool pyl_inst_attr_get_internal(VM &vm, Value obj, Str *name, Value *out); // 元数据读：不跑用户键回调
// type.__getattribute__ / __setattr__ 对类对象的默认实现（typing 轮 3c-4）
Value type_getattr_default(VM &vm, Value cls, Str *name);
void type_setattr_default(VM &vm, Value cls, Str *name, Value v);
void type_delattr_default(VM &vm, Value cls, Str *name);
void pyl_delattr(VM &vm, Value obj, Str *name); // delattr 的兜底入口：类对象（问元类）等
// 实例通用属性写/删（CPython generic setattro 同型）：object.__setattr__/__delattr__ 与
// 类型 MRO 上无自定义 __setattr__/__delattr__ 时的公共落点（property setter / __dict__ / attrs）
void pyl_inst_setattr_generic(VM &vm, Value obj, Str *name, Value v);
void pyl_inst_delattr_generic(VM &vm, Value obj, Str *name);
bool pyl_type_custom_hook(VM &vm, Type *t, Str *name); // MRO 上自定义了具名实例钩子（object 自带原生不算）
bool pyl_type_has_custom_setattr(VM &vm, Type *t);
bool pyl_type_has_custom_delattr(VM &vm, Type *t);
bool pyl_type_has_custom_getattribute(VM &vm, Type *t); // MRO 上有 object 之外的 __getattribute__
bool pyl_type_has_finalizer(VM &vm, Type *t);           // MRO 上有 __del__（GC 终结预扫快判）
// 通用描述符能力位（TF_HAS_GET/SET/DELETE）：T_WRAPPER 原生三件套 + 脚本类实例（含 property/
// classmethod/staticmethod 子类）按其类型标志；非描述符返回 0。属性读/写/删路径共用（P4 统一）。
uint32_t pyl_descr_kind(VM &vm, Value v);
// 取/填 (owner type, name) 的描述符目标缓存：描述符返回 true 并给出 descr/get_fn/kind 位；
// 非描述符返回 false。缓存按 vm.type_dict_epoch 失效。
bool pyl_descr_cache_get(VM &vm, Type *t, Str *name, Value *descr, Value *get_fn, Value *set_fn, Value *del_fn,
                         uint32_t *kind);
// 已取得 __set__ 目标的数据描述符写（SETFIELD kind13 热路径；异常原样上抛）
void pyl_descr_set_call_fn(VM &vm, Value descr, Value fn, Value obj, Value v);
// CPython _PyObject_LookupSpecial 同型：沿 type(self) 的 MRO 查 name（不看实例字典），
// 结果按描述符/普通函数绑定到 self；未命中返回 VAL_UNDEF。用于 __set_name__ 等类创建钩子。
Value pyl_lookup_special(VM &vm, Value self, Str *name);
// 三描述符构造（prim_type_call PK_PROPERTY/PK_CLASSMETHOD/PK_STATICMETHOD 承接；pk 取 PrimKind）
Value pyl_descr_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint8_t pk);
int pyl_lookup_attr(VM &vm, Value obj, Str *name, Value *raw); // IC 消费：1=方法 2=值 3=慢路径（自身不重入）
// super 代理的“未绑定方法”快查：只处理 obj 常规实例且 MRO 命中原始脚本/native 函数；
// 描述符/可重入路径返回 false 由调用方回落完整 super_getattr。
bool pyl_super_method_lookup(VM &vm, Super *sp, Str *name, Value *fn_out, Value *self_out);
void pyl_prepare_throw(VM &vm, Value exc);                     // 登记 pending + 隐式 __context__，不抛
void exc_link(VM &vm, Value exc, const char *key, Value val); // 挂接 __cause__ / __context__ / __suppress_context__
[[noreturn]] void pyl_throw(VM &vm, Value exc);
int pyl_pcall(VM &vm, Value f, Value *args, uint32_t nargs, Value *out); // 0 ok / 1 err(out=exc)
// 原生保护调用：pyl_pcall 同款落点下运行 fn(vm, ud)——fn 内抛错（分配失败/脚本异常上抛）被本层接住，*out=异常值、返回 1
int pyl_pcall_native(VM &vm, void (*fn)(VM &, void *), void *ud, Value *out);
// 落点收口：供宿主侧"自带保护帧、落点后继续执行"的调用复用 pcall 的状态恢复动作
// （roots_n 收口 / 弹半压帧 / 收缩栈顶；RAII 资源已由 C++ 展开析构）。
// 不消费 vm.err。快照在受保护调用之前取，落点之后调用。
void pyl_land_recover(VM &vm, Coroutine *entry_co, Frame *entry_ci, uint32_t entry_top, uint32_t entry_roots_n,
                      uint32_t pause_depth0, uint32_t addr_root_n0);
bool exc_is(VM &vm, Value exc, ExcKind kind);                         // 异常实例是否属于该内建类别
bool pyl_contains(VM &vm, Value item, Value container);               // item in container
bool pyl_contains(VM &vm, Value item, Value container, uint32_t dst); // B 轨
bool pyl_truthy(VM &vm, Value v);
bool pyl_truthy(VM &vm, Value v, uint32_t dst, bool invert); // B 轨（NOT：invert=true 写反转布尔）
uint64_t pyl_len(VM &vm, Value v);
uint64_t pyl_len(VM &vm, Value v, uint32_t dst); // B 轨：写 pyl_int(len)
Value pyl_len_val(VM &vm, uint64_t n);           // 长度 → 值：≤ INT64_MAX 给 int，否则升 bigint

Value pyl_getattr(VM &vm, Value obj, Str *name);               // 含方法绑定/property
Value pyl_getattr(VM &vm, Value obj, Str *name, uint32_t dst); // B 轨
// object.__getattribute__(obj, name) 默认语义：完整描述符协议，但不回落 __getattr__
Value pyl_getattr_default(VM &vm, Value obj, Str *name);
// 全吞读取（??. / getattr 三参）：命中返回 true 并写 *out
bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out);
bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out);
bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out, uint32_t dst); // B 轨：ok?out:None
bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out, uint32_t dst);
void pyl_setattr(VM &vm, Value obj, Str *name, Value v);
Value pyl_getitem(VM &vm, Value obj, Value key);
Value pyl_getitem(VM &vm, Value obj, Value key, uint32_t dst); // B 轨
void pyl_setitem(VM &vm, Value obj, Value key, Value v);
void pyl_delitem(VM &vm, Value obj, Value key);

Value pyl_getiter(VM &vm, Value v);                // 迭代器/可迭代对象
bool pyl_iternext(VM &vm, Value iter, Value *out); // false=耗尽；实例 __next__ 经此调用
// 内建容器迭代器快路（T_ITER 源为 list/tuple/str/bytes/bytearray/range）：
// 判定可快路 / 单步推进（1=产出，0=耗尽；不执行用户代码、不触发 GC）。
bool pyl_iter_fast_builtin(Value iter);
int pyl_iter_fast_step(VM &vm, Value iter, Value *out);
bool pyl_is_builtin_ord(Value v); // v 是内建 ord 原生函数（map(ord, str) 特化用）
// yield from 单步委托：返回 1=产出（*out 为产出值），0=子耗尽（*out 为子 return 值/NONE）；
// 子异常以 pyl_throw 抛出（由外层 try handler 处理）。it 来自脚本寄存器根。
int pyl_yield_from_step(VM &vm, Value it, Value sendv, Value *out);
// 惰性原生迭代器单步推进——定义在 runtime.cpp（用ScratchMem/pyl_pcall）。
bool natiter_next(VM &vm, Value self, Value *out);
// 原生迭代器构造（NatIter；_itertools 内核共用）与 kind>=8 的步进分派。
Value pyl_natiter_new(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
                      int64_t aux = 0);
bool itertools_natiter_next(VM &vm, Value self, Value *out);
Value pyl_getiter(VM &vm, Value v, uint32_t dst);                // B 轨
bool pyl_iternext(VM &vm, Value iter, Value *out, uint32_t dst); // B 轨：命中写 out

Str *pyl_repr(VM &vm, Value v);
Str *pyl_strvalue(VM &vm, Value v);         // str
const char *pyl_type_name(VM &vm, Value v); // 临时缓冲，立即使用

Value pyl_call(VM &vm, Value f, Value *args, uint32_t nargs); // 通用调用（native/脚本）
Value pyl_call_kw(VM &vm, Value f, Value *args, uint32_t nargs, Handle<Dict> kw);
int pyl_call_status(VM &vm, Value f, Value *args, uint32_t nargs, Handle<Dict> kw, Value *out);
Value pyl_make_module_fn(VM &vm, Proto *p,
                         Handle<Dict> env); // 模块顶层闭包：proto 包 0 号 upvalue=env 的零参函数（eval/exec/REPL 同型）
// 容错 UTF-8 解码唯一实现（object.cpp 的 str 码点口径与 codec.cpp 的 pyl_utf8_get 共用）：
// 非法/截断/坏续字节/孤立续字节/0xF5+ 前导 → U+FFFD 且 adv=1；
// 超长编码（含 0xC0/0xC1 前导）/代理项/>U+10FFFF → U+FFFD 且 adv=need（按整序列前进）。
inline uint32_t pyl_utf8_decode_tolerant(const char *p, const char *end, uint32_t *adv) {
    const unsigned char c = (unsigned char)p[0];
    if (c < 0x80) {
        *adv = 1;
        return c;
    }
    if (c >= 0xF5) {
        *adv = 1;
        return 0xFFFD;
    }
    const uint32_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    const size_t avail = end > p ? (size_t)(end - p) : 0;
    if (need == 1 || avail < need) {
        *adv = 1;
        return 0xFFFD;
    }
    uint32_t cp = c & (0xFFu >> (need + 1));
    for (uint32_t i = 1; i < need; i++) {
        const unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) {
            *adv = 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    static const uint32_t kMin[5] = {0, 0, 0x80u, 0x800u, 0x10000u};
    if (cp < kMin[need] || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
        *adv = need;
        return 0xFFFD;
    }
    *adv = need;
    return cp;
}
uint32_t pyl_utf8_get(const uint8_t *p, uint32_t avail,
                      uint32_t *adv); // 容错解码包装（codec.cpp；底层同 pyl_utf8_decode_tolerant）
// 码点 → UTF-8（1-4 字节，返回字节数）。
inline uint32_t pyl_utf8_enc(char *buf, uint32_t cp) {
    if (cp < 0x80) {
        buf[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    buf[0] = (char)(0xF0 | (cp >> 18));
    buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}
// 十六进制小工具（全仓 hexval×6 份/表×5 张的唯一实身；bigint/serialize/methods/base64/lexer/regex 共用）
inline constexpr char PYL_HEX_LC[17] = "0123456789abcdef"; // 值→小写字符
inline constexpr char PYL_HEX_UC[17] = "0123456789ABCDEF"; // 值→大写字符（base64.b16 输出恒大写）
inline int pyl_hexval(int c) {                             // 字符→值；非法返回 -1
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
Value pyl_type_of(VM &vm, Value v);
Value pyl_create_class_call(
    VM &vm, uint32_t args_base, int nargs,
    Handle<Dict> kw); // type(name, bases, dict, **kwds) 三参建类（__create_class__ 同体；可重入）
// 调用元类 = 建类：meta 是被直接调用的元类（M('C',, {})）——它的身份参与元类推导，新类的元类即它
Value pyl_create_class_as(VM &vm, Value meta, uint32_t args_base, int nargs, Handle<Dict> kw);
[[noreturn]] void pyl_throw(VM &vm, Value exc);
void pyl_set_pending_error(VM &vm, Value exc); // 非抛出投递（C 插件边界用）
[[noreturn]] void pyl_error(VM &vm, ExcKind kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
// 非抛出错误：登记 err/err_pending 后返回 VAL_UNDEF；调用方须立即向上返回错误状态，
// VM 调用点在 native/precall 返回后检查 vm.err_pending 统一落点。
Value pyl_error_soft(VM &vm, ExcKind kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
// 预置 MemoryError 单例直抛
[[noreturn]] void pyl_throw_oom(VM &vm, size_t size);
// 关键区禁 GC：disable 计数加一
void pyl_gc_disable(VM &vm);
void pyl_gc_enable(VM &vm);
bool pyl_gc_is_disabled(const VM &vm);
// 落点所在帧的出口断言（APICHECK 档）：本层之下不该还有没析构的 GcPause 守卫。
inline void pyl_gc_pause_exit_check(VM &vm, uint32_t depth0, const char *where) {
#ifdef PYLUA_APICHECK
    if (vm.pause_n != depth0) {
        fprintf(stderr, "[apicheck] %s: 禁 GC 守卫析构残留（%u 项，进入时 %u）\n", where, vm.pause_n, depth0);
        abort();
    }
#else
    (void)vm;
    (void)depth0;
    (void)where;
#endif
}
Value pyl_make_exc(VM &vm, ExcKind kind, const char *msg);
[[noreturn]] void pyl_throw_system_exit(VM &vm, Value *args, uint32_t nargs);
// OSError 带 errno 抛出
[[noreturn]] void pyl_os_error(VM &vm, int eno, Str *filename = nullptr);
Value pyl_resume(VM &vm, Coroutine *co, Value arg, bool *errored);
Coroutine *pyl_new_coroutine_tmp(VM &vm, Value func, Handle<List> args);
bool pyl_fiber_ctx_init_main(VM &vm);
void pyl_fiber_ctx_destroy_main(VM &vm);
void rt_fiber_green_destroy(VM &vm);
void pyl_fiber_count_release(VM &vm, Coroutine *co);
void pyl_event_register(VM &vm, Coroutine *co);
void pyl_event_unregister(VM &vm, Coroutine *co);
void pyl_event_destroy(VM &vm);
bool pyl_event_has_pending(VM &vm);
int pyl_event_dispatch(VM &vm);
bool pyl_event_post_raw(VM &vm, uint64_t target_id, uint32_t target_gen, uint8_t type, uint64_t a,
                        uint64_t b, uint64_t wait_token);
Native *pyl_reg_blocking_native(VM &vm, Handle<Dict> target, const char *name, BlockingNativeFn fn,
                                uint32_t flags = 0x08u);
Value pyl_native_invoke(VM &vm, Native *n, uint32_t args_base, int nargs, Handle<Dict> kw);
int pyl_blocking_poll(VM &vm, uint64_t task_id, uint64_t *out, int *err);
int pyl_blocking_run_sync(VM &vm, int (*fn)(void *), void *ud, int *err);
void pyl_blocking_destroy(VM &vm);
// Fiber 协作等待（内部 / 插件 ABI slot）：返回值与错误码见 host/pylua_ext.h 的 PYL_FIBER_WAIT_ERR_*。
// >0=就绪位（1 可读 / 2 可写），0=超时，-1=失败（*err 置错误码）。
// *err==ABORTED 时表示被取消/异常唤醒且 vm 已置 pending 异常，调用方应立即返回待宿主重抛。
int pyl_fiber_event_wait(VM &vm, intptr_t fd, uint32_t mask, double timeout_s, int *err);
int pyl_fiber_external_wait(VM &vm, double timeout_s, int *err);
void pyl_fiber_executor_destroy(VM &vm); // Fiber 执行器：停止/join workers，释放队列与唤醒引用
void rt_register_fiber_executor(VM &vm);
void pyl_blocking_set_queue_limit(VM &vm, uint64_t limit);
void pyl_gen_close_for_gc(VM &vm, Coroutine *co); // GC 终结：执行 finally（静默吞异常）
void co_finalize_dead(VM &vm, Coroutine *co);
Value pyl_arith(VM &vm, Op op, Value a, Value b);
Value pyl_arith_inplace(VM &vm, Op op, Value a, Value b);
Value pyl_unary(VM &vm, Op op, Value a);
Value pyl_arith(VM &vm, Op op, Value a, Value b, uint32_t dst); // B 轨：算毕写回 ci->base[dst]
Value pyl_arith_inplace(VM &vm, Op op, Value a, Value b, uint32_t dst);
Value pyl_unary(VM &vm, Op op, Value a, uint32_t dst);
int pyl_run_function(VM &vm, Value f); // 0 ok / 1 未捕获（已打印 traceback）

Module *pyl_import_module(VM &vm, Str *name);
bool rt_lazy_register_native_module(VM &vm, Str *name); // 惰性原生模块注册（import.cpp 未命中缓存时调用）
Str *pyl_resolve_import(VM &vm, Str *name);
void pyl_set_script_dir(VM &vm, const char *dir); // import 查找序中的脚本目录（sys.path[0]；per-VM）
void pyl_add_path(VM &vm, const char *dir);
char *pyl_read_file(VM *vm, const char *path, uint32_t *out_len); // 整文件读入（vm 非空：块分配器，调用方 gc_block_free(vm,p,0)；vm 空：malloc，调用方 free；诊断回显共用）
// 路径绝对化（模块 __file__ 用；CPython 3.9+ 同语义）：相对路径按当前目录展开，再做词法规范化
// （os.path.normpath 同型：丢弃 "." 段、".." 抵消、连续分隔符合一；分隔符种类不互换）。
// 已是绝对路径同样规范化；字节直通（不经编码转换）。返回 malloc 缓冲（调用方 free）；path 为空返回 nullptr
char *pyl_abs_path(const char *path);
// pyl_abs_path 的 Str 形态（__file__ 注入用）；path 为空返回 nullptr
Str *pyl_str_abs_path(VM &vm, const char *path);
// 诊断：从文件缓冲提取 1 基第 line 行（去 \r\n，截断至 outcap-1）；成功返回 true
bool pyl_diag_extract_line(const char *buf, uint32_t len, uint32_t line, char *out, uint32_t outcap);
int pyl_run_source(VM &vm, const char *src, uint32_t len, const char *chunkname);
int pyl_run_source_env(VM &vm, const char *src, uint32_t len, const char *chunkname, Handle<Dict> env); // REPL 持久 env
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> env); // 执行已编译 Proto（.plc）
// 脚本文件入口（同上三者的重载）：另把 file 的绝对路径写入执行环境的 __file__（每次调用按 file 覆写）。
// 无 file 的重载不定义 __file__——-c / REPL / 宿主 run_source 语义（CPython 同）
int pyl_run_source(VM &vm, const char *src, uint32_t len, const char *chunkname, const char *file);
int pyl_run_source_env(VM &vm, const char *src, uint32_t len, const char *chunkname, Handle<Dict> env,
                       const char *file);
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> env, const char *file);
void pyl_print_exc(VM &vm, Value exc); // 宿主 / CLI 层：按顶层未捕获异常的格式打印已捕获的异常（须在保护调用下）

// 编译 API（compiler/）
Proto *pyl_compile(VM &vm, const char *src, uint32_t len, const char *chunkname, const char *modname,
                   bool allow_top_return = false, bool strip = false);
bool pyl_repl_is_expr(VM &vm, const char *src, uint32_t len, const char *chunkname); // REPL：顶层单表达式判定
void pyl_dump_proto(Proto *p, FILE *f, int indent);                                  // 反汇编
// 字节码寄存器上界：单条指令 / 整段代码触及的最高寄存器 + 1。
int pyl_inst_reg_hi(Instruction inst);
int pyl_code_reg_bound(const Instruction *code, uint32_t n);

// .plc 序列化（compiler/serial.cpp）
#define PYL_PLC_VER_PLAIN                                                                                              \
    28 // v28：新增 MISC_YIELD_FROM（yield from 单步 opcode）；只接受当前版本（明文 v28 / 加密 v29）
#define PYL_PLC_VER_CRYPT 29 // 同步 bump（避免旧版 VM 读取新布局常量）
bool pyl_serialize(VM &vm, Proto *p, const char *path, bool plain = false, bool strip = false);
Proto *pyl_deserialize(VM &vm, const char *path);
Proto *pyl_deserialize_buf(VM &vm, const uint8_t *data, size_t sz, const char *origin);
// .plc 版本号（"PyL\0" 之后的 u32）
uint32_t pyl_plc_version(const uint8_t *data, size_t sz);

int pyl_aio_socket(VM &vm);
int pyl_aio_listen(VM &vm, int port); // 仅环回监听（安全默认）；-1 失败
int pyl_aio_local_port(VM &vm, int fd);
int pyl_aio_connect(VM &vm, int fd, const char *host, int port);  // → token；-1 失败
int pyl_aio_recv(VM &vm, int fd, int maxlen);                     // → token
int pyl_aio_send(VM &vm, int fd, const char *data, uint32_t len); // → token
int pyl_aio_accept(VM &vm, int lfd);                              // → token
void pyl_aio_close(VM &vm, int fd);
size_t pyl_aio_pending(VM &vm);
void pyl_aio_poll_take(VM &vm, int timeout_ms, Handle<List> out); // poll+取事件（tuple 列表）
// Fiber I/O 桥：poll + 执行就绪回调；cb 返回非 0 消费事件、0 保留（留给 asyncio/插件）。
typedef int (*PylAioEventFn)(void *ud, int64_t token, int status, const char *data, uint32_t len);
size_t pyl_aio_poll_events(VM &vm, int timeout_ms, PylAioEventFn cb, void *ud);
// 跨线程唤醒：warm=登记等待前置（owner 线程，保证唤醒通道就绪）
void *pyl_aio_warm(VM &vm);
void *pyl_aio_wake_handle(VM &vm); // 本 VM 的唤醒句柄；未 warm 过返回 nullptr
bool pyl_aio_wake(void *wake_handle);
void pyl_aio_wake_ref(void *wake_handle);
void pyl_aio_wake_unref(void *wake_handle);
void pyl_aio_destroy(VM &vm);

// ---- v6：asyncio 事件桥 ----
int pyl_aio_watch(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags);
int pyl_aio_watch_cb(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags, pyl_cfun_t fn,
                     void *user, PluginObj *owner_obj = nullptr);
int pyl_aio_unwatch(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token);
int pyl_aio_post(void *wake_handle, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags);
int pyl_aio_drain_posts(VM &vm); // 返回本次执行的回调数
// GC 标记期枚举 aio_post 队列的 payload（回调只准置灰/改写槽，禁分配/禁 VM api；持 w->m 锁）
void pyl_aio_mark_posts(VM &vm, void (*cb)(void *ud, Value *slot), void *ud);
void pyl_aio_release_owner(VM &vm, void *owner); // GC 回收插件对象：摘登记 + 丢排队回调
int pyl_aio_running(VM &vm);                     // 1 = 事件循环运行中

// 同步（阻塞）socket 底座与 async 族隔离：不经 AioState/IOCP，fd 恒阻塞
int pyl_net_connect(const char *host, int port);          // → fd；-1 失败
int pyl_net_send(int fd, const char *data, uint32_t len); // → 已发字节数；-1 失败
int pyl_net_recv(int fd, char *buf, int maxlen);          // >0 数据；0 对端关闭；-1 错误
void pyl_net_close(int fd);
int pyl_net_listen(const char *host, int port, int *out_port); // → lfd；host ''=全接口
int pyl_net_accept(int lfd);                                   // → conn fd；-1 失败

// threads 模块底座：Lua 式多 universe——每线程独立 VM（vm_create 全隔离），消息传递拷贝语义（serialize 编码字节）。
void pyl_channel_unref(int cid);          // T_CHANNEL GC 回收（refs--；0 → 删除实体）
void pyl_thread_unref(int tid);           // T_THREAD GC 回收（done 且无人 join → 清理）
void pyl_threads_note_vm_destroy(VM &vm); // vm_destroy 前：清除指向该 VM 的等待登记
void pyl_threads_shutdown(bool join_all); // 进程退出：join 非守护线程 / detach 守护线程
void pyl_vm_state_destroy(VM &vm);        // vm_destroy：释放插件私有状态链（在 gc_free_all 之后）
void rt_register_threads(VM &vm);         // natives 注入 threads 模块（模块由 prelude 建立）
void pyl_run_threads_module(VM &vm);      // threads 懒加载（首次 import 时编译+注入；prelude.cpp）

void rt_register_core(VM &vm);
void rt_register_methods(VM &vm);
void rt_register_stdlib(VM &vm);
Value sy_breakpointhook(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw); // breakpoint() 默认钩子

// ---- 调试体系（runtime/monitoring.cpp） ----
void rt_register_monitoring(VM &vm);                                     // sys.monitoring / sys._getframe 等
MonitorState *mon_state(VM &vm);                                         // 懒建 vm.mon
void mon_destroy(VM &vm);                                                // vm_destroy：丢弃监控状态
void mon_proto_free(VM &vm, Proto *p);                                   // gc_free_proto：释放 ProtoMon/dis 位图（块分配器）
// 轻量模板 JIT（src/vm/vm_jit.cpp）：编译/运行/释放。失败/不支持时返回 false，由解释器继续执行。
bool pyl_jit_try_compile(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc);
uint32_t pyl_jit_run(VM &vm, Frame *ci, Proto *p);
bool pyl_jit_try_run(VM &vm, Frame *ci, Proto *p, uint32_t entry_pc, uint32_t backedge_pc, uint32_t *next_pc);
void pyl_jit_free_proto(VM &vm, Proto *p);
bool mon_instruction_head(VM &vm, Proto *p, Frame *ci, uint32_t off); // LINE/INSTRUCTION
void mon_py_start(VM &vm, Frame *ci, bool resume);                    // PY_START/PY_RESUME
bool mon_call_event(VM &vm, Proto *p, uint32_t off, Value callable, Value arg0);
bool mon_return_event(VM &vm, Proto *p, uint32_t off, Value value);
bool mon_yield_event(VM &vm, Proto *p, uint32_t off, Value value);
bool mon_branch_event(VM &vm, Proto *p, uint32_t off, uint32_t dest, bool unconditional);
void mon_raise_landing(VM &vm);              // 落点：RAISE/RERAISE
void mon_unwind_frame(VM &vm, Frame *ci); // 帧被异常弹出：PY_UNWIND + 帧失效
void mon_exception_handled(VM &vm, Frame *ci, uint32_t off);
void mon_stop_iteration(VM &vm, Proto *p, uint32_t off, Value value); // FORITER/FORLOOP 耗尽
bool mon_c_events_active(VM &vm);                                     // C_RETURN/C_RAISE 活跃（IC 让路）
Value mon_native_call(VM &vm, Native *native, uint32_t args_base, int nargs, Handle<Dict> kw, Value callable,
                      Proto *p, uint32_t off);
void mon_frame_pop(VM &vm, Frame *ci);      // 正常弹帧：移出帧缓存并失效
void mon_frame_pop_dead(VM &vm, Frame *ci); // 协程回收路径：失效缓存项但不 rehash 字典
                                               // （GC 清扫回调内禁止可抛错的分配）
Value mon_frame_for(VM &vm, Frame *ci, Coroutine *owner = nullptr);
Value mon_frame_at_depth(VM &vm, int64_t depth);
Value mon_code_for(VM &vm, Proto *p);
bool mon_frame_getattr(VM &vm, FrameObj *f, Str *name, Value *out);
bool mon_frame_setattr(VM &vm, FrameObj *f, Str *name, Value v);
Str *mon_frame_repr(VM &vm, FrameObj *f);
// 函数 __code__ 载体（object.cpp；monitoring 的 Code 缓存复用同一构造）
Value pyl_code_from_proto(VM &vm, Proto *p);
Value pyl_ser_dumps(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_ser_loads(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_ser_register(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_ser_registry(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);

// collections / functools 原生类型（collections_native.cpp / functools_native.cpp）
DefaultDict *pyl_new_defaultdict(VM &vm);
Value pyl_dd_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
void pyl_defaultdict_init_args(VM &vm, Value self, uint32_t args_base, int nargs, Handle<Dict> kw);
void pyl_defaultdict_set_factory(VM &vm, Value self, Value factory);
Value pyl_defaultdict_getitem(VM &vm, Value self, Value key);
Value pyl_defaultdict_missing(VM &vm, Value self, Value key);
Str *pyl_defaultdict_repr(VM &vm, Value v);
Value pyl_deque_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_deque_getitem(VM &vm, Value self, Value key);
void pyl_deque_setitem(VM &vm, Value self, Value key, Value val);
void pyl_deque_delitem(VM &vm, Value self, Value key);
Str *pyl_deque_repr(VM &vm, Value v);
Value pyl_partial_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_cmp_to_key_native(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Str *pyl_partial_repr(VM &vm, Value v);

// datetime / timedelta 原生值对象（datetime_core.cpp）
Value pyl_timedelta_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_datetime_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_timedelta_from_us(VM &vm, __int128 us);
Value pyl_datetime_from_fields(VM &vm, int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s,
                               int64_t us, Value tz, int64_t fold);
Value pyl_datetime_arith(VM &vm, Op op, Value a, Value b);
bool pyl_datetime_eq(VM &vm, Value a, Value b);
int pyl_datetime_cmp(VM &vm, Value a, Value b);
uint64_t pyl_datetime_hash(VM &vm, Value v);
bool pyl_datetime_truthy(VM &vm, Value v);
Str *pyl_datetime_repr(VM &vm, Value v);
Str *pyl_datetime_str(VM &vm, Value v);
Str *pyl_timedelta_repr(VM &vm, Value v);
Str *pyl_timedelta_str(VM &vm, Value v);
bool pyl_dt_getattr(VM &vm, Value obj, Str *name, Value *out);
bool pyl_dt_mk_t(VM &vm, Value obj, Value *out);
void rt_register_datetime_native(VM &vm);
// io.StringIO / io.BytesIO 原生缓冲（io_native.cpp）
Value pyl_stringio_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_bytesio_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
bool pyl_io_getattr(VM &vm, Value obj, Str *name, Value *out);
bool pyl_io_next_line(VM &vm, Value obj, Value *line);
void rt_register_io_native(VM &vm);
Value pyl_timedelta_abs(VM &vm, Value v);
Value pyl_timedelta_neg(VM &vm, Value v);
// 内部字节入口（不进脚本 API）：编码缓冲所有权交调用方（malloc/free）；loads 直接解析外部字节。
bool pyl_ser_dumps_buf(VM &vm, Value v, char **p, uint32_t *n);
Value pyl_ser_loads_buf(VM &vm, const char *p, uint32_t n, Handle<Dict> classes);
void rt_register_re(VM &vm);                                      // re 模块（regex.cpp）
void *pyl_dylib_open(const char *path, char *errbuf, int errcap); // → LibCtx；失败 nullptr+errbuf
void *pyl_dylib_sym(void *lib, const char *sym);                  // → 符号地址；失败 nullptr
void rt_register_loadlib(VM &vm); // loadlib 内建 + 插件入口包装助手（runtime/loadlib.cpp）
// import .pil 分支共用：把已解析的插件入口符号包成可调用 Native（ExtFn 盒随 Native 回收）
Value pyl_ext_wrap_entry(VM &vm, void *fn, void *user, const char *name);
// C ABI 表实例（v5 = v1 表尾追加 v2–v5 槽；runtime/loadlib.cpp 定义；object.cpp T_PLUGIN 分发共用）
extern const pyl_ApiV1 pyl_ext_api_v1;
// ---- ABI v5：插件对象类型/属性/GC ----
// hooks->flags 是否置了 PYL_OBJ_ALLOW_ATTRS（旧 v4 表 struct_size 尚未覆盖 flags → 恒 false）
inline bool plugin_allows_attrs(const pyl_obj_hooks *hk) {
    return hk && PYL_OBJ_HAS(hk, flags) && (hk->flags & PYL_OBJ_ALLOW_ATTRS) != 0;
}
Type *pyl_plugin_type(VM &vm, const pyl_obj_hooks *hooks); // 懒建/命中 per-VM 类型缓存（runtime.cpp）
void pyl_plugin_types_destroy(VM &vm);                     // vm_destroy：释放缓存节点（Type 随 GC）
void gc_barrier_value(VM &vm, Value v);                    // 插件 barrier 槽：增量 major 把新值置灰
// 插件 __call__ 钩子分发：设置/恢复 ext 帧上下文，异常在本地保护帧恢复后重抛（vm.cpp precall）
Value pyl_ext_plugin_call(VM &vm, PluginObj *po, uint32_t args_base, int nargs, Handle<Dict> kw);
// ABI v8 钩子桥：内部 Value ↔ 句柄转换、临时帧建立/回收、ext_self 设置/恢复。
Value pyl_ext_hook_getattr(VM &vm, PluginObj *po, Str *name, int *err);
int pyl_ext_hook_setattr(VM &vm, PluginObj *po, Str *name, Value v);
Value pyl_ext_hook_getitem(VM &vm, PluginObj *po, Value key, int *err);
int pyl_ext_hook_contains(VM &vm, PluginObj *po, Value item, int *err);
int pyl_ext_hook_iter(VM &vm, PluginObj *po, Value *out);
int pyl_ext_hook_next(VM &vm, PluginObj *po, Value *out);
int64_t pyl_ext_hook_len(VM &vm, PluginObj *po, int *err);
Value pyl_ext_hook_repr(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_setitem(VM &vm, PluginObj *po, Value key, Value val);
int pyl_ext_hook_delitem(VM &vm, PluginObj *po, Value key);
int pyl_ext_hook_delattr(VM &vm, PluginObj *po, Str *name);
Value pyl_ext_hook_str(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_bool(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_equal(VM &vm, PluginObj *po, Value other, int *err);
uint64_t pyl_ext_hook_hash(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_buffer(VM &vm, PluginObj *po, pyl_buffer_info *out);
Value pyl_ext_make_ctx_method(VM &vm, PluginObj *po, bool is_exit);
char *pyl_zip_read_entry(VM &vm, const char *zip_path, const char *entry, uint32_t *out_len);
bool pyl_zip_locate(VM &vm, const char *zip_path, const char *entry);
char *pyl_zip_extract(VM &vm, const char *zip_path, const char *entry); // 返回真实路径（malloc）
void pyl_zip_destroy(VM &vm);                                           // vm_destroy：读者 end + 落魄写态 finalize
void rt_register_zip(VM &vm);          // zipfile 底座 natives（__zip_* / __zipw_*；core/zip.cpp）
void rt_register_zlib(VM &vm);         // zlib 模块（runtime/zlib_mod.cpp）
void rt_register_decimal_core(VM &vm); // _decimal 模块（decimal 核心原语；runtime/decimal_mod.cpp）
void rt_run_prelude(VM &vm);
void pyl_load_stdlib(VM &vm);
// 懒载内嵌回退：embed 构建下LAZY 名单模块无磁盘文件也可 import；非 embed 构建恒 nullptr
Module *pyl_import_embedded(VM &vm, const char *stem);
void pyl_set_argv(VM &vm, int argc, char **argv);
Value native_register_module(VM &vm, const char *modname); // 返回 Module，往其 globals 塞函数

// number↔string（core/strconv.cpp）
Str *int_to_str(VM &vm, int64_t i);
Str *dbl_repr(VM &vm, double d);
uint32_t dbl_repr_to(char *buf, double d);                  // 最少 64 字节缓冲；写入最短往返 repr，返回长度（不分配）
uint32_t pyl_i64_to_dec_buf(char *out, int64_t i);          // 最少 24 字节缓冲；快速十进制整数（含负号），返回长度
bool str_to_int64(const char *s, uint32_t n, int64_t *out); // 十进制整数
bool str_to_double(VM &vm, const char *s, uint32_t n, double *out); // 长输入的去下划线缓冲走块分配器
// locale 无关的 strtod：宿主 setlocale 后 '.' 可能不再是小数点（如德/法 locale），
// 直接用 strtod 会把 "1.5" 静默解析成 1。要求整串被消费（词法字面量/PLC/float() 同口径）。
bool str_to_double_l10n(const char *s, double *out);
bool num_underscores_ok(const char *s, uint32_t n, int base); // 数字串下划线位置：只能夹在两个数字之间

// format 精简规格（core/strconv.cpp）：[[fill]align][width][.prec][type]
Str *format_value(VM &vm, Value v, Str *spec);
// printf 风格 "fmt % ..."（%s %r %d %i %f %g %e %x %X %o %c %%，含宽/精度/对齐）
Str *str_percent_format(VM &vm, Str *fmt, Value rhs);

// ---------------- GC pin：native 内新建对象的临时根 ----------------
// native（构造器/内置函数）在 C 局部新建容器后
void stack_ensure(VM &vm, Coroutine *co, uint32_t need);
void stack_shrink_memory(VM &vm, Coroutine *co);
// 预留虚拟地址栈（item 6）：os_out=1 时栈永不搬移（grow=commit）；失败返回 nullptr 由调用方回退 alloc_fn。
Value *stack_reserve(VM &vm, uint32_t want, uint32_t *size_out, uint8_t *os_out);
void stack_release(VM &vm, Value *p, uint32_t size, uint8_t os);
// 裸缓冲属主（pyl_read_file / pyl_zip_read_entry / pyl_zip_extract 等的返回值）：
// 依赖标准 C++ RAII（~RawBufOwner()）在异常展开/作用域退出时确定性释放；正常出口必须先释放再置空 p。
// vm 非空：缓冲来自块分配器（gc_block_free(vm, p, 0)）；vm 空：malloc 缓冲（free(p)）。
struct RawBufOwner {
    char *p = nullptr;
    VM *vm = nullptr;
    ~RawBufOwner() {
        if (vm)
            gc_block_free(*vm, p, 0);
        else
            free(p);
    }
};

} // namespace pyl
