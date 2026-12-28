# SIMD 向量库性能优化使用说明与参考示例

本文说明 PyOnLua 内部跨架构 SIMD 向量基础层（`src/simd`）的架构、API、性能优化使用方式与参考示例。

> **重要定位**：`src/simd` 是 **C++ 内部库**（`namespace pyl::simd`），**不是 Python 模块**——没有 `import simd`，也不暴露脚本 API。Python 脚本通过内建/标准库操作（`str`/`bytes` 查找、大小写、比较、编码、`dict` 查找、`sum(list[int])`、`base64` 等）**间接**享受 SIMD 加速；引擎 C++ 代码（`src/core`、`src/runtime`、`src/mm`、`src/compiler` 等）直接包含 `simd/simd.h` 调用统一接口。新增 SIMD 快路径需要修改 C++ 代码并按本文第 6 节补充测试。

适用实现：`fiber` 分支，`src/simd/simd.h`、`simd_internal.h`、`simd_dispatch.cpp`、`simd_scalar.cpp`、`simd_x86.cpp`、`simd_arm64.cpp`。相关文档：[技术方案 §4.5](file:///D:/RSocket/PyOnLua/技术方案.md)、[性能对比报告（2026-12-28）](性能对比_CPython3.15.2_2026-12-28.md)、[性能优化方案（2026-12-25 二轮）](性能优化方案_2026-12-25_二轮.md)。

---

## 0. 一分钟速查

| 需求 | API | 备注 |
| --- | --- | --- |
| 判断 ASCII / 找首个非 ASCII | `is_ascii` / `find_first_nonascii` | 大量 Unicode 慢路径的前置分流 |
| UTF-8 校验 / 码点计数 / 融合 | `validate_utf8` / `count_utf8_codepoints` / `validate_and_count_utf8` | 严格 RFC 3629；融合版一次遍历 |
| 字节查找/反向查找/计数 | `find_byte` / `rfind_byte` / `count_byte` | 支持 NUL/0xFF；返回 `-1`/`n` 约定 |
| ASCII 大小写 / 字符类 | `ascii_to_lower` / `ascii_to_upper` / `ascii_all_digits/alpha/alnum/space` | 仅 ASCII 变换，其余字节原样复制；空串 `all_*` 为 false |
| 子串查找 | `find_substr` | 引擎调用点常用 `m∈[2,64]`、`n≥64`；函数本身支持任意 `m` |
| 等长字节比较 | `bytes_equal` | 长串/长 bytes 比较快路径 |
| UTF-8 ↔ UTF-16/32/Latin-1 | `utf8_to_utf16_ascii` / `utf16_to_utf8_ascii` / `utf8_to_utf32_ascii` / `latin1_to_utf8` | 只转换 ASCII 前缀；遇到非 ASCII 返回已转换数量，剩余由调用方慢路径处理 |
| 确定性块哈希 | `hash_bytes` | 跨后端比特一致；`n<32` FNV-1a，`n>=32` 4-lane 混合 |
| GC 批量扫描 | `scan_tagged_ptrs` | 一次收集命中下标，最多 `out_cap` 个 |
| Immix 位图全零 | `is_all_zero_u64` | 位图/清零页快速判定 |
| NaN-box int48 批量求和 | `sum_int48_values` | 全为 int48 且在 48 位范围内返回 true；否则 false 回退 |
| 同质 u64 查找/计数 | `find_u64_tagged` / `count_u64_tagged` | 遇到非目标 tag 返回失败/停止位置 |
| SwissTable 控制组匹配 | `swiss_match_tag` / `swiss_match_empty` 及 `*_inline` | 16 字节控制组 → 16 位掩码 |
| 词法 4 字符扫描 | `find_any_of_4` | 返回首个命中下标，否则 `n` |
| 后端/CPU 特性 | `cpu_features` / `active_backend` / `backend_supported` / `set_forced_backend` / `clear_forced_backend` | 运行时自动分派；强制后端仅测试/调优用 |

---

## 1. 架构与分派机制

### 1.1 文件与分层

```text
脚本层（Python）
  str / bytes / dict / list / sum / base64 / codec / lexer ...
        │ 通过内建/标准库 C++ 实现间接使用
        ▼
引擎 C++ 调用点（src/core, src/runtime, src/mm, src/compiler）
  codec.cpp / strfind.h / obj_dict.cpp / obj_attr.cpp / methods_*.cpp
  mm/gc.cpp / mm/immix.cpp / rt_builtins.cpp / vm_exec.cpp / lexer.cpp
        │ #include "simd/simd.h" → pyl::simd::xxx(...)
        ▼
统一分派层  src/simd/simd_dispatch.cpp
  - cpu_features / has_feature / active_backend / backend_supported
  - set_forced_backend / clear_forced_backend
  - 每个 pyl::simd::xxx 调用 active_ops()->xxx 间接分派
        │
        ├── Scalar 基线      src/simd/simd_scalar.cpp   （全平台正确性基准）
        ├── x86-64 后端      src/simd/simd_x86.cpp      （SSE2 / AVX2 / AVX-512）
        └── AArch64 后端     src/simd/simd_arm64.cpp    （NEON / SVE / SVE2）
```

- **独立性**：`src/simd` 只依赖标准 C/C++ 头与对应架构 intrinsic 头，不依赖 VM/Fiber/GC 类型；可独立编译/测试（见第 4 节示例）。
- **统一接口**：对外只有 `simd.h` 中 `pyl::simd::` 的函数；后端实现与 `Ops` 函数表在 `simd_internal.h` 中，不对外暴露。
- **标量基线**：`simd_scalar.cpp` 是全平台兼容实现，也是所有后端的语义基准；正确性测试会强制切换每个受支持后端与标量逐项对比。

### 1.2 运行时分派与后端优先级

`simd_dispatch.cpp` 在首次使用时用 `std::call_once` 初始化：

1. 读取 CPU 特性（x86：CPUID + XCR0；ARM64：NEON 基线 + Linux `getauxval` 的 SVE/SVE2）。
2. 按优先级选择默认 `Ops` 表：

| 架构 | 默认后端优先级（高 → 低） | 选择条件 |
| --- | --- | --- |
| x86-64 | AVX-512 → AVX2 → SSE2 → Scalar | AVX-512 需 `AVX512F + AVX512BW + AVX512VL + POPCNT` 且 OS 支持 ZMM 状态（XCR0 `0xE6`）；AVX2 需 `AVX2 + POPCNT` 且 OS 支持 YMM 状态（XCR0 `0x6`）；SSE2 需 CPUID SSE2；否则 Scalar |
| AArch64 / ARM64 | SVE2 → SVE → NEON | Linux 下 `getauxval(AT_HWCAP/AT_HWCAP2)` 检测 SVE/SVE2；非 Linux 仅 NEON；SVE 后端需编译期 `PYL_HAS_SVE_TARGET`，否则 `get_sve_ops()` 回退 NEON |
| 其他平台 | Scalar | 无平台 SIMD 后端 |

- `g_active_ops` 是原子指针，初始化后读取路径为一次 acquire load + 间接调用；`set_forced_backend`/`clear_forced_backend` 通过原子 store 切换（**仅用于测试/调优；生产运行期间不要与并发使用切换**）。
- `backend_supported(b)` 只回答“当前 CPU 与编译配置是否支持该后端”；`set_forced_backend(b)` 不支持时返回 `false`，不改变当前后端。
- 强制后端是**进程级全局状态**（不是 per-VM/per-thread）；测试结束务必 `clear_forced_backend()` 恢复默认，避免影响后续用例。

### 1.3 编译与目标属性

- CMake 通过 `file(GLOB_RECURSE PYL_MM_SRC ... src/simd/*.cpp)` 把 SIMD 源文件纳入构建；`build.sh` 的 `mm` 目标也直接编译 `src/simd/*.cpp`。
- x86-64 的 AVX2 / AVX-512 实现使用逐函数 `__attribute__((target("avx2,popcnt"))` / `target("avx512f,avx512bw,avx512vl,popcnt")`（GCC/Clang），**不需要全局 `-mavx2`/`-mavx512`**；不支持该属性的编译环境无法编译这些函数（当前发布构建使用 llvm-mingw/Clang）。
- AArch64 的 SVE/SVE2 实现由 `PYL_HAS_SVE_TARGET` 保护：Clang ≥ 15 或定义了 `__ARM_FEATURE_SVE` 时启用 `<arm_sve.h>` 与 `target("+sve")`；否则 `get_sve_ops/get_sve2_ops` 返回 NEON 表。
- 后端函数均 `noexcept`，内部不做堆分配、不抛异常、不调用 VM/GC/用户代码。

### 1.4 Fiber 与 SIMD/FPU 控制状态隔离

Fiber 切换（`src/vm/fiber_ctx.cpp`）保存/恢复平台 ABI 要求的 SIMD/FPU 控制寄存器：

- x86-64：`MXCSR`（舍入模式、FTZ/DAZ 等）；
- AArch64：`FPCR`（舍入、FZ 等）。

`tests/test_all.cpp::test_simd_backends` 末尾验证：子 Fiber 修改 FTZ/FZ 位后切回，不影响主 Fiber 的控制状态；再次进入子 Fiber 时其状态仍保持。SIMD 原语本身不修改 MXCSR/FPCR；若业务代码自行修改浮点控制状态，Fiber 切换不会把污染带回其他 Fiber。

### 1.5 语义契约

所有 `pyl::simd` 函数保持与标量实现**精确一致**的语义：

- **不改变输入**：除 `ascii_to_lower/upper`（写 `dst`）与编码转换函数（写 `dst`）外，输入缓冲区只读。
- **允许非对齐访问**：后端使用未对齐 load/store（x86 `loadu`、ARM `vld1q`/`ld1`）；调用方无需额外对齐（性能上 32/64 字节对齐更友好）。
- **不越界读写**：向量主循环后都有标量尾块；输入 `n` 可任意（含 0），但缓冲区必须至少 `n` 字节可读；输出缓冲区容量由调用方保证。
- **不做堆分配/不抛异常**：全部 `noexcept`；返回失败用布尔/哨兵值（`-1`、`false`、`n`）表示，由调用方决定回退或报错。
- **不接触 GC/VM 对象**：只处理裸指针/标量；NaN-boxing 相关函数按约定的 `tag_mask`/`tag_val` 纯位运算处理。
- **跨后端确定性**：`hash_bytes` 在所有后端（含 Scalar）产生相同 32 位结果；其他函数在边界/非法输入上与 Scalar 一致。

---

## 2. API 速查

所有 API 位于 `#include "simd/simd.h"` 的 `namespace pyl::simd` 下。

### 2.1 CPU 特性与后端管理

```cpp
enum CpuFeature : uint32_t {
    FEAT_NONE, FEAT_SSE2, FEAT_SSSE3, FEAT_SSE4_2, FEAT_POPCNT,
    FEAT_AVX2, FEAT_AVX512F, FEAT_AVX512BW, FEAT_AVX512VL,
    FEAT_NEON, FEAT_SVE, FEAT_SVE2,
};
enum class Backend : uint8_t { Scalar, SSE2, AVX2, AVX512, NEON, SVE, SVE2 };

uint32_t cpu_features() noexcept;          // 已检测到的特性位图
bool has_feature(uint32_t feat) noexcept;  // 是否包含 feat（feat 可为组合位）
Backend active_backend() noexcept;         // 当前生效后端
const char *backend_name(Backend b) noexcept; // "Scalar"/"SSE2"/"AVX2"/"AVX-512"/"NEON"/"SVE"/"SVE2"
bool backend_supported(Backend b) noexcept;
bool set_forced_backend(Backend b) noexcept;  // 成功返回 true；不支持返回 false
void clear_forced_backend() noexcept;         // 恢复默认后端
```

### 2.2 ASCII / UTF-8

| API | 返回 / 语义 | 边界 |
| --- | --- | --- |
| `bool is_ascii(const char *p, size_t n)` | `[p, p+n)` 是否全部 `< 0x80` | `n==0` 返回 `true` |
| `size_t find_first_nonascii(const char *p, size_t n)` | 首个 `>=0x80` 字节下标；全 ASCII 返回 `n` | `n==0` 返回 `0` |
| `bool validate_utf8(const char *p, size_t n)` | 严格 RFC 3629 UTF-8 校验（拒绝孤立 continuation、过长编码、代理区、越界码点、截断序列） | `n==0` 返回 `true` |
| `size_t count_utf8_codepoints(const char *p, size_t n)` | 统计非 continuation 字节数（假定合法 UTF-8；非法串请先校验） | `n==0` 返回 `0` |
| `bool validate_and_count_utf8(const char *p, size_t n, size_t *out_cp)` | 融合校验+计数：合法返回 `true` 并写 `*out_cp`；非法返回 `false`（不保证写 `out_cp`） | `out_cp` 可为 `nullptr`（只校验） |

实现特点：ASCII 段 16/32/64 字节向量快跳；UTF-8 校验使用 simdutf 9.6.0 风格 3-table nibble DFA，向量循环尾部未完结多字节序列回退标量处理，保证跨向量边界正确。

### 2.3 字节查找 / 反向查找 / 计数

| API | 语义 | 边界 |
| --- | --- | --- |
| `ptrdiff_t find_byte(const char *p, size_t n, uint8_t ch)` | 首个等于 `ch` 的下标；未找到 `-1` | 支持 `ch==0`/`0xFF`；`n==0` 返回 `-1` |
| `ptrdiff_t rfind_byte(const char *p, size_t n, uint8_t ch)` | 最后一个等于 `ch` 的下标；未找到 `-1` | 同上 |
| `size_t count_byte(const char *p, size_t n, uint8_t ch)` | 等于 `ch` 的字节数 | `n==0` 返回 `0` |

### 2.4 ASCII 大小写与字符类

| API | 语义 | 边界 |
| --- | --- | --- |
| `void ascii_to_lower(const char *src, char *dst, size_t n)` | `A-Z` 转 `a-z`；其他字节原样复制 | `src==dst` 原地可用；不要部分重叠 |
| `void ascii_to_upper(const char *src, char *dst, size_t n)` | `a-z` 转 `A-Z`；其他字节原样复制 | 同上 |
| `bool ascii_all_digits(const char *p, size_t n)` | 全部为 `0-9` | `n==0` 返回 `false` |
| `bool ascii_all_alpha(const char *p, size_t n)` | 全部为 ASCII 字母 | `n==0` 返回 `false` |
| `bool ascii_all_alnum(const char *p, size_t n)` | 全部为 ASCII 字母或数字 | `n==0` 返回 `false` |
| `bool ascii_all_space(const char *p, size_t n)` | 全部为 `' '` 或 `\t \n \v \f \r`（0x09..0x0D） | `n==0` 返回 `false` |

注意：这些函数只做 **ASCII** 变换/判定；非 ASCII 字节原样复制（大小写）或判为 false（字符类）。Unicode 大小写/字符类由 `case_tables.inc`/`unicase.cpp` 等慢路径负责，SIMD 只加速“全 ASCII 快路径”。

### 2.5 子串查找与等长比较

| API | 语义 | 边界 |
| --- | --- | --- |
| `ptrdiff_t find_substr(const char *haystack, size_t n, const char *needle, size_t m)` | 在 `haystack[0..n)` 找 `needle[0..m)` 首次出现；未找到 `-1` | `m==0` 返回 `0`；`m>n` 返回 `-1`；`m==1` 走 `find_byte` |
| `bool bytes_equal(const char *a, const char *b, size_t n)` | 比较 `n` 字节是否相等 | `a==b` 立即 `true`；`n==0` 返回 `true`；不可越界读 |

实现特点：`find_substr` 用首字节/尾字节向量比较 + 命中后 `memcmp` 中间部分，重叠候选安全；`bytes_equal` 用 XOR/OR 归约（x86 `testz` / AVX-512 mask / ARM `vmaxvq`），尾块用 8 字节字 + 逐字节。

### 2.6 编码转换快路径

| API | 语义 / 返回值 | 边界 |
| --- | --- | --- |
| `size_t utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian)` | 把 UTF-8 中开头连续 ASCII 字节转成 UTF-16 码元，返回已转换字节数（=码元数）；遇到非 ASCII 停止 | `dst` 至少 `n` 个 `uint16_t`；支持大小端 |
| `size_t utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian)` | 把 UTF-16 开头连续 ASCII 码元转成 UTF-8 字节，返回已转换码元数；遇到 `>=0x80` 停止 | `dst` 至少 `n_units` 字节；支持大小端 |
| `size_t utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian)` | 把 UTF-8 开头连续 ASCII 字节转成 UTF-32 码点，返回已转换字节数；遇到非 ASCII 停止 | `dst` 至少 `n` 个 `uint32_t`；支持大小端 |
| `size_t latin1_to_utf8(const uint8_t *src, size_t n, char *dst)` | Latin-1 → UTF-8：ASCII 前缀向量复制，非 ASCII 每字节扩成 2 字节；返回写入的 UTF-8 字节数 | `dst` 至少 `2*n` 字节；可处理全部 Latin-1（非 ASCII 部分标量/半向量扩展） |

典型用法：调用方先用快路径转换连续 ASCII 前缀，返回值 `got` 之后若 `< n`（或 `< n_units`）再用完整 Unicode 慢路径从该位置继续；不要假设整个字符串都是 ASCII。

### 2.7 确定性块哈希

```cpp
uint32_t hash_bytes(const char *p, size_t n) noexcept;
```

- `n < 32`：FNV-1a（64 位偏移基/素数，最终折叠为 32 位），与标量实现逐字节一致。
- `n >= 32`：4-lane 64 位混合（每 32 字节一块），尾部逐字节；最终折叠为 32 位。
- **所有后端结果比特一致**（当前 SIMD 后端共用标量 `hash_bytes`，保证与 Scalar 一致；不要依赖其作为密码学哈希，仅用于哈希表/`hash()`）。
- 与 `bytes`/`memoryview` 内容哈希、`str` 哈希等引擎路径对应；跨后端一致性由 `test_simd_backends` 校验。

### 2.8 GC / Immix / 同质数组批量原语

| API | 语义 | 边界 |
| --- | --- | --- |
| `size_t scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val, uint32_t *out_indices, size_t out_cap)` | 扫描 `values[0..count)`，对 `(v & tag_mask)==tag_val` 的槽位写下标到 `out_indices`，最多 `out_cap` 个，返回命中数 | 命中达到 `out_cap` 即停止；`out_indices` 元素为 `uint32_t`；`out_cap==0` 返回 `0` |
| `bool is_all_zero_u64(const uint64_t *p, size_t count)` | 所有 64 位字是否为 0 | `count==0` 返回 `true` |
| `bool sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum)` | 要求所有槽位都是 int48 NaN-box（tag 匹配 `0x7FFD<<48`），按 48 位有符号值求和并加 `init`；成功返回 `true` 并写 `*out_sum` | 遇到非 int48、或总和超出 `[-(1<<47), 1<<47)` 返回 `false`；AVX2/AVX512 按 16384 元素分块并用 `__int128` 汇总防 int64 溢出 |
| `ptrdiff_t find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val, uint64_t target, size_t *out_stopped_at)` | 在全部槽位满足 tag 的前提下查找 `v == target` 的首个下标；找到返回下标 | 遇到非目标 tag 时写 `*out_stopped_at=i` 并返回 `-1`；全部扫描完无命中写 `*out_stopped_at=count` 并返回 `-1`；`out_stopped_at` 可空 |
| `bool count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val, uint64_t target, size_t *out_count)` | 统计满足 tag 且等于 `target` 的个数 | 遇到任意非目标 tag 返回 `false`（不保证写 `out_count`） |

用途对应：`mm/gc.cpp` 批量扫描 NaN-box 指针槽；`mm/immix.cpp` 位图全零/行标记；`rt_builtins.cpp` 的 `sum(list[int]/tuple)` 快路径；`methods_seq.cpp` 的 `list.index/count` 同质 int48 快路径。

### 2.9 SwissTable 16 字节控制组匹配

```cpp
uint16_t swiss_match_tag(const uint8_t *ctrl16, uint8_t tag) noexcept;
uint16_t swiss_match_empty(const uint8_t *ctrl16) noexcept; // tag = 0x80
uint16_t swiss_match_tag_inline(const uint8_t *ctrl16, uint8_t tag) noexcept;
uint16_t swiss_match_empty_inline(const uint8_t *ctrl16) noexcept;
```

- 输入 `ctrl16` 必须可读 16 字节（非对齐允许）；返回 16 位掩码，bit `i` 表示 `ctrl16[i] == tag`（`swiss_match_empty` 为 `== 0x80`）。
- `*_inline` 在头文件内按编译目标提供 SSE2/NEON/标量内联实现，适合 `obj_dict.cpp`/`obj_attr.cpp` 这种 16 字节探测热点；非 inline 版本经运行时分派（AVX-512 表当前复用 SSE2 16 字节实现）。
- 典型用法：`uint16_t m = swiss_match_tag_inline(ctrl + pos, tag); while (m) { int i = __builtin_ctz(m); ...; m &= m - 1; }`。

### 2.10 词法 4 字符扫描

```cpp
size_t find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept;
```

返回 `[p, p+n)` 中首个等于 `c0/c1/c2/c3` 任一字节的下标；未命中返回 `n`。用于 `lexer.cpp` 扫描字符串/注释中的 `"`、`\\`、`\n`、`\r` 等终止字符；`n==0` 返回 `0`。

---

## 3. 性能优化使用指南

### 3.1 调用粒度：按缓冲区调用，不要按元素调用

SIMD 分派是**每调用一次间接函数调用**，向量化收益来自一次处理 16/32/64 字节：

- ✅ 好：`if (is_ascii(s->data, s->len)) { ... }`、`find_substr(hay, n, needle, m)`、`bytes_equal(a, b, n)` 一次处理整段。
- ❌ 差：在逐元素循环里调用 `find_byte(p + i, 1, ch)` 或 `ascii_to_lower(src + i, dst + i, 1)`——分派/函数调用开销远大于收益，短长度会走标量尾块。
- 小数据（< 16/32 字节）通常标量/字操作更快；引擎在调用点设阈值（例如 `pyl_bytes_equal`/`str` 等长比较在 `n>=128` 才走 SIMD `bytes_equal`，`find_substr` 在 `n>=64 && 2<=m<=64` 走 SIMD）。新增快路径也应先判断长度阈值，短输入走原有标量代码。

### 3.2 融合遍历与减少重复扫描

- **融合校验+计数**：需要“是否合法 UTF-8 + 码点数”时用 `validate_and_count_utf8` 一次扫描；不要先 `validate_utf8` 再 `count_utf8_codepoints`（两次遍历）。
- **ASCII 快路径分流**：`is_ascii` / `find_first_nonascii` 先判断整段是否 ASCII；ASCII 走无需 Unicode 表的快路径（如大小写、编码、字符类），非 ASCII 再走 `case_tables`/Unicode 慢路径。
- **一次收集**：GC 批量扫描用 `scan_tagged_ptrs` 一次写命中下标，不要逐槽判断后再分配/复制；`out_cap` 按当前缓冲区容量给足，避免反复截断重扫。
- **先定位再切片**：查找类操作用 `find_*` 拿到偏移后直接 `memcpy`/切片，避免逐字节构造结果；`str.replace` 这类多匹配操作用“单遍收集/计数 + 定长直填”，而不是 `StrBuf` 逐字符 `put`。
- **融合比较/哈希**：相等比较用 `bytes_equal`；内容哈希用 `hash_bytes`；不要用通用 `memcmp` 循环或逐字节比较长串。

### 3.3 数据布局、缓存与内存

- **连续缓冲区优先**：SIMD 快路径适用于连续 `char*`/`uint64_t*`/`uint16_t*`；链式/分散结构（链表、对象指针追逐）先转换为连续数组再批量处理。
- **避免多余拷贝**：能用只读指针（`const char*`）直接扫描就不要先复制到临时 `std::string`；需要输出时按最大容量一次性分配，再用快路径填充。
- **缓存友好**：向量宽度越大（AVX-512 64B）越依赖连续内存与缓存；对超大数组按块处理（如 `sum_int48_values` 按 16384 元素分块用 `__int128` 汇总）可避免累加溢出并保持缓存局部性。
- **原地转换**：`ascii_to_lower/upper` 支持 `src==dst` 原地转换；避免部分重叠（`dst` 与 `src` 交叉）——向量块先读后写，部分重叠可能覆盖未读数据。
- **不要跨层持有派生指针**：`src/simd` 只处理裸指针；在 VM 代码中，若输入来自可搬 GC 对象（`Str`/`Bytes`/`List` 等），应在同一 GC 安全窗口内取出指针并完成 SIMD 调用，不要在调用之间触发分配/GC。

### 3.4 快路径集成模板

```cpp
#include "simd/simd.h"

using namespace pyl::simd;

// 以“UTF-8 校验+码点计数”为例：快路径 + 标量回退，保持语义完全一致
bool utf8_info(const char *s, size_t n, size_t *out_cp) {
    if (is_ascii(s, n)) {          // 纯 ASCII：无需 Unicode 表，码点数 == 字节数
        if (out_cp) *out_cp = n;
        return true;
    }
    return validate_and_count_utf8(s, n, out_cp); // 非 ASCII：SIMD DFA + 标量尾块
}
```

集成检查清单：

1. 先判断长度阈值/ASCII 前置条件；短输入走标量路径。
2. 明确输入/输出缓冲区容量、`n==0`、`m==0`、`m>n`、`out_cap==0` 等边界。
3. 处理返回值失败（`false`/`-1`）并回退到通用实现（例如 `sum_int48_values` 返回 false 时走通用 Python `sum` 逻辑）。
4. 不引入 VM 分配/异常/用户回调；保持 `noexcept` 与纯计算语义。
5. 对可搬 GC 对象注意取指针的 GC 安全窗口（见 3.3）。
6. 补充 `test_simd_backends` 风格的多后端/边界测试（见第 6 节）。

### 3.5 后端选择、强制与基准测试

- **默认自动分派**：生产代码不要硬编码 AVX2/AVX-512 或调用 `set_forced_backend`；让运行期 CPU 特性检测选择。
- **测试强制**：正确性测试遍历 `Scalar/SSE2/AVX2/AVX512/NEON/SVE/SVE2` 中 `backend_supported(b)` 为真的后端，`set_forced_backend(b)` 后跑同一批用例，最后 `clear_forced_backend()`。
- **性能 A/B**：想量化某个后端收益时，可在独立 C++ 微基准中 `set_forced_backend(Backend::Scalar)` 与目标后端各测一轮（注意强制后端是进程全局状态，单线程基准/测试用）。
- **不要假设 AVX-512**：很多机器只有 AVX2（例如本机 `build/tests.exe simd_backends` 输出 `[simd] features=0x1f active=AVX2`）；SVE/SVE2 还受编译期 `PYL_HAS_SVE_TARGET` 与 Linux 运行时支持限制。
- **Python 侧基准**：Python 测量包含解释器/分配/GC 开销，适合看端到端收益；纯后端对比用 C++ 微基准或 `build/tests.exe simd_backends` 风格测试。

### 3.6 参考实测（方向性数据）

以下取自 [性能对比_CPython3.15.2_2026-12-28.md](性能对比_CPython3.15.2_2026-12-28.md)（i5-12500 / Windows / release `-O2` / mimalloc，单机单次报告，仅作方向参考，实际以本机测量为准）：

| 用例 | CPython 3.15.2 | PyOnLua | PyOnLua 相对速度 | 相关 SIMD/快路径 |
| --- | ---: | ---: | ---: | --- |
| `str.upper.100k` | 25.42 µs | 4.22 µs | 6.03× | `ascii_to_upper` + 直写结果 |
| `str.lower.100k` | 19.80 µs | 4.22 µs | 4.69× | `ascii_to_lower` + 直写结果 |
| `base64.decode.100k` | 37.43 µs | 10.34 µs | 3.62× | 独立 AVX2 decode（`src/ext/base64/base64_core.cpp`，非 `pyl::simd` 分派） |
| `str.find_last.100k` | 9.10 µs | 3.09 µs | 2.95× | `rfind_byte`/`find_substr` 等向量搜索 |
| `str.find_miss.100k` | 8.97 µs | 3.10 µs | 2.90× | `find_byte`/`find_substr` |
| `utf8.cjk_find.10k` | 336 ns | 254 ns | 1.32× | `find_substr`（3 字节 UTF-8 针） |

同时注意 SIMD 不是万能的：

- `utf8.cjk_replace.10k` 在该报告中仍为 CPython 84.03 µs vs PyOnLua 520.93 µs（6.20× 慢），瓶颈在匹配/收集/分配算法，而非单次字节扫描；优化这类路径需要减少遍历与 `StrBuf` 逐字符写入，不能只依赖现有 SIMD 原语。
- `utf8.cjk_cmp.10k` 约 4.14 ms vs 6.52 ms（1.57× 慢），虽已使用 `bytes_equal`，仍受 UTF-8 字节量（相对 CPython UCS2）与对象/调用开销影响。
- 不同机器/编译器（AVX2 vs AVX-512 vs NEON/SVE）收益不同；先跑 `build/tests.exe simd_backends` 确认本机 active 后端，再用本机基准评估。

### 3.7 常见误区

| 误区 | 说明 / 正确做法 |
| --- | --- |
| 以为 Python 可以 `import simd` | `src/simd` 是内部 C++ 库，没有脚本模块；Python 通过内建/标准库间接受益 |
| 在逐元素循环里调用 SIMD API | 分派+函数调用开销大；按整段缓冲区调用 |
| 短串/短 bytes 强行走 SIMD | 低于 16/32 字节常不如标量/字操作；调用点先设长度阈值 |
| 用 `count_utf8_codepoints` 校验非法 UTF-8 | 它只数非 continuation 字节，不校验合法性；先 `validate_utf8`/用 `validate_and_count_utf8` |
| 认为 `ascii_to_lower/upper` 处理 Unicode | 只变换 ASCII `A-Z`/`a-z`，其他字节原样复制；Unicode 走 `case_tables` 慢路径 |
| 认为 `hash_bytes` 可做密码学哈希 | 仅确定性块哈希（哈希表/`hash()` 口径），非安全哈希 |
| 生产代码调用 `set_forced_backend` | 全局测试/调优开关；生产让运行时自动分派 |
| 忽略 Fiber 的 FPU 控制状态 | Fiber 切换会保存/恢复 MXCSR/FPCR；不要在跨 Fiber 共享的浮点模式下假设控制状态不变 |

---

## 4. 参考示例（C++）

以下示例只依赖 `src/simd`（可独立编译；x86/ARM 源文件在非目标平台为空编译单元）。示例中的 `tag_mask`/`tag_val` 为通用示意，引擎实际使用 `mm::box` 的 NaN-box 常量。

### 4.1 查询/强制后端（测试风格）

```cpp
#include "simd/simd.h"
#include <cstdio>

using namespace pyl::simd;

int main() {
    uint32_t feats = cpu_features();
    Backend def = active_backend();
    std::printf("features=0x%x active=%s\n", feats, backend_name(def));

    const Backend all[] = {Backend::Scalar, Backend::SSE2, Backend::AVX2, Backend::AVX512,
                           Backend::NEON, Backend::SVE, Backend::SVE2};
    for (Backend b : all) {
        if (!backend_supported(b)) continue;
        if (!set_forced_backend(b)) continue;
        // 同一批用例在各后端上运行，结果应与 Scalar 完全一致
        // ... checks ...
        std::printf("tested %s\n", backend_name(b));
    }
    clear_forced_backend();
    return active_backend() == def ? 0 : 1;
}
```

### 4.2 UTF-8 校验 + 码点计数快路径

```cpp
#include "simd/simd.h"
using namespace pyl::simd;

bool parse_utf8(const char *s, size_t n, size_t *codepoints) {
    if (is_ascii(s, n)) {
        if (codepoints) *codepoints = n;   // 纯 ASCII：码点数 == 字节数
        return true;
    }
    return validate_and_count_utf8(s, n, codepoints);
}

// 示例：先找非 ASCII 起点，再只对后缀做 Unicode 处理
size_t ascii_prefix_len(const char *s, size_t n) {
    return find_first_nonascii(s, n);       // 全 ASCII 返回 n
}
```

### 4.3 字符串/字节查找、大小写、字符类、比较

```cpp
#include "simd/simd.h"
#include <vector>
using namespace pyl::simd;

ptrdiff_t find_needle(const char *hay, size_t n, const char *needle, size_t m) {
    if (m == 0) return 0;
    if (m > n) return -1;
    if (m == 1) return find_byte(hay, n, static_cast<uint8_t>(needle[0]));
    return find_substr(hay, n, needle, m);
}

void ascii_lower_copy(const char *src, size_t n, std::vector<char> &out) {
    out.resize(n);
    ascii_to_lower(src, out.data(), n);     // 也可 src==out.data() 原地
}

bool is_ascii_identifier(const char *p, size_t n) {
    return n > 0 && ascii_all_alnum(p, n);  // 示例：仅 ASCII 判定；空串返回 false
}

bool same_content(const std::string &a, const std::string &b) {
    return a.size() == b.size() && bytes_equal(a.data(), b.data(), a.size());
}
```

### 4.4 编码转换快路径（ASCII 前缀 + 慢路径剩余）

```cpp
#include "simd/simd.h"
#include <vector>
using namespace pyl::simd;

// 只演示 ASCII 前缀转换；got 之后若 < n 需要调用完整 Unicode 编码器处理剩余部分
std::vector<uint16_t> utf8_to_utf16_prefix(const char *s, size_t n, size_t *got) {
    std::vector<uint16_t> out(n);
    *got = utf8_to_utf16_ascii(s, n, out.data(), false); // 返回已转换字节/码元数
    return out;
}

size_t latin1_to_utf8_buf(const uint8_t *src, size_t n, std::vector<char> &out) {
    out.resize(n * 2);                                   // 最坏每字节 2 字节
    return latin1_to_utf8(src, n, out.data());           // 返回实际写入字节数
}
```

### 4.5 GC 批量扫描 / Immix 全零 / int48 求和

```cpp
#include "simd/simd.h"
#include <vector>
using namespace pyl::simd;

// 扫描 NaN-box 槽位中的指针（掩码/值按引擎 mm::box 约定传入）
size_t collect_ptr_slots(const uint64_t *vals, size_t n,
                         uint64_t tag_mask, uint64_t tag_val,
                         std::vector<uint32_t> &out) {
    out.resize(n);
    return scan_tagged_ptrs(vals, n, tag_mask, tag_val, out.data(), out.size());
}

bool page_all_zero(const uint64_t *bits, size_t count) {
    return is_all_zero_u64(bits, count);
}

bool fast_sum_int48(const uint64_t *items, size_t n, int64_t init, int64_t *sum) {
    if (sum_int48_values(items, n, init, sum))
        return true;                 // 全 int48 且未溢出：使用快路径结果
    return false;                    // 含非 int48 或结果越界：调用方回退通用 sum
}
```

### 4.6 同质 u64 查找/计数（`list.index`/`count` 风格）

```cpp
#include "simd/simd.h"
using namespace pyl::simd;

// 返回首个等于 target 的下标；-1 表示未找到或中途遇到非目标 tag
ptrdiff_t fast_find_int48(const uint64_t *items, size_t n,
                          uint64_t tag_mask, uint64_t tag_val,
                          uint64_t target, size_t *stopped_at) {
    return find_u64_tagged(items, n, tag_mask, tag_val, target, stopped_at);
}

bool fast_count_int48(const uint64_t *items, size_t n,
                      uint64_t tag_mask, uint64_t tag_val,
                      uint64_t target, size_t *out_count) {
    return count_u64_tagged(items, n, tag_mask, tag_val, target, out_count);
}
```

### 4.7 SwissTable 16 字节控制组探测

```cpp
#include "simd/simd.h"
using namespace pyl::simd;

// 在 16 字节控制组中查找 tag；命中位图逐位消费
template <class Probe>
void probe_group(const uint8_t *ctrl16, uint8_t tag, Probe &&on_hit) {
    uint16_t m = swiss_match_tag_inline(ctrl16, tag);
    while (m) {
        int i = __builtin_ctz(static_cast<unsigned>(m));
        on_hit(i);
        m &= static_cast<uint16_t>(m - 1);
    }
}

bool has_empty_slot(const uint8_t *ctrl16) {
    return swiss_match_empty_inline(ctrl16) != 0;   // 0x80 表示空槽
}
```

### 4.8 词法 4 字符扫描

```cpp
#include "simd/simd.h"
using namespace pyl::simd;

// 找字符串/注释终止字符：引号、反斜杠、换行、回车
size_t scan_token_end(const char *src, size_t pos, size_t len, char quote) {
    return find_any_of_4(src + pos, len - pos,
                         static_cast<uint8_t>(quote), '\\', '\n', '\r');
}
```

### 4.9 综合示例：带标量回退的完整函数

```cpp
#include "simd/simd.h"
#include <cstddef>
#include <cstdint>

using namespace pyl::simd;

// 统计 UTF-8 字符串码点数：纯 ASCII 直接返回长度；非法返回 false；
// 合法非 ASCII 走融合校验+计数；不分配、不抛异常。
bool count_codepoints(const char *s, size_t n, size_t *out) noexcept {
    if (!out) return false;
    if (n == 0) { *out = 0; return true; }
    if (is_ascii(s, n)) { *out = n; return true; }
    return validate_and_count_utf8(s, n, out);
}

// 在字节串中查找子串并返回首次偏移；空针返回 0，针长于串返回 -1。
ptrdiff_t find_in_bytes(const char *hay, size_t n, const char *needle, size_t m) noexcept {
    if (m == 0) return 0;
    if (m > n) return -1;
    if (m == 1) return find_byte(hay, n, static_cast<uint8_t>(needle[0]));
    return find_substr(hay, n, needle, m);
}
```

独立编译示例（GCC/Clang，x86-64 或 AArch64；Windows 下用对应工具链）：

```bash
g++ -std=c++17 -O2 -Isrc example.cpp \
    src/simd/simd_dispatch.cpp src/simd/simd_scalar.cpp \
    src/simd/simd_x86.cpp src/simd/simd_arm64.cpp -o example
```

---

## 5. Python 层参考示例与基准方法

再次强调：**Python 没有 `simd` 模块/后端开关**。脚本层通过以下内建/标准库操作受益：

| Python 操作 | 引擎内使用的 SIMD 路径 |
| --- | --- |
| `str`/`bytes` 解码、编码（`encode/decode`、UTF-16/UTF-32/Latin-1） | `is_ascii`/`find_first_nonascii`/`validate_utf8`/`validate_and_count_utf8`/`utf8_to_utf16_ascii`/`utf8_to_utf32_ascii`/`latin1_to_utf8` |
| `str.find/rfind/count/index/startswith/endswith/==`、`bytes.find/rfind/count/==` | `find_byte`/`rfind_byte`/`count_byte`/`find_substr`/`bytes_equal` |
| `str.upper/lower`（ASCII 快路径）、`str.isalpha/isdigit/isalnum/isspace` | `ascii_to_lower/upper`、`ascii_all_*` |
| `str.split`（ASCII 空白扫描）、`str.replace` 单遍收集 | `find_byte`/`find_any_of_4`/`bytes_equal` 等 |
| `dict`/属性查找（SwissTable 16B 控制组） | `swiss_match_tag_inline`/`swiss_match_empty_inline` |
| `sum(list[int]/tuple)`、`list.index/count` 同质 int48 | `sum_int48_values`/`find_u64_tagged`/`count_u64_tagged` |
| `hash(bytes/memoryview)` | `hash_bytes` |
| `base64.decode`（单遍 SIMD） | 独立 AVX2 实现（`src/ext/base64/base64_core.cpp`，不经 `pyl::simd` 分派） |
| GC 标记/Immix 清扫（不可见） | `scan_tagged_ptrs`/`is_all_zero_u64` |

### 5.1 Python 端基准示例

```python
import time


def bench(fn, rounds=5):
    best = None
    for _ in range(rounds):
        t0 = time.monotonic()
        fn()
        dt = time.monotonic() - t0
        if best is None or dt < best:
            best = dt
    return best


s = 'A' * 100_000
b = b'x' * 100_000
print('upper', bench(lambda: s.upper()))
print('lower', bench(lambda: s.lower()))
print('isalpha', bench(lambda: s.isalpha()))
print('bytes.find', bench(lambda: b.find(b'y')))
print('str ==', bench(lambda: s == s))
```

- 使用 `time.monotonic`、多次取最小、固定输入长度（例如 100k 与 100 对比），避免首次 JIT/缓存/GC 抖动。
- Python 端测量包含对象分配、方法分派、GC；想看纯 SIMD 后端差异，用 C++ 微基准 + `set_forced_backend`（第 4.1 节）或运行 `build/tests.exe simd_backends` 验证正确性与 active 后端。
- 全量对比可运行 `benchmarks/vs_cpython/run_compare.py`（见 [性能对比报告](性能对比_CPython3.15.2_2026-12-28.md) 头部说明）。

---

## 6. 正确性、测试与扩展清单

### 6.1 现有测试覆盖

`tests/test_all.cpp::test_simd_backends`（`build/tests.exe simd_backends`）会：

1. 打印 `features`/`active_backend`，检查 `Scalar` 与默认后端受支持、基线特性（x86 SSE2 / ARM NEON）。
2. 遍历所有 `backend_supported(b)` 为真的后端：`set_forced_backend(b)` 后跑完整用例，再 `clear_forced_backend()` 恢复默认。
3. 覆盖：
   - `is_ascii`/`find_first_nonascii` 长度 0..257、非 ASCII 位置 0..70；
   - UTF-8 合法样本（1/2/3/4 字节、边界码点、中英 emoji 混合、跨 128/256 边界长串）、码点计数、融合校验计数；
   - 非法 UTF-8 全类拒绝（孤立 continuation、过长 2/3/4B、代理区、越界、截断/中断、多前缀偏移）；
   - `find_byte`/`rfind_byte`/`count_byte`（含 NUL/0xFF）；
   - `bytes_equal` 长度/失配位置覆盖 32/64/128 向量与尾块边界（0/1/7/8/15/16/17/31/32/33/63/64/65/127/128/129/257/1024）；
   - `scan_tagged_ptrs` 混合 NaN-box 槽位与容量限制；
   - ASCII 大小写转换与字符类判定（含空串、非 ASCII 字节保持、长度 1..130）；
   - `find_substr`（m=2/5/16/33/64，多种 n，含无匹配/中间命中）；
   - UTF-8↔UTF-16/UTF-32（大小端）、Latin-1；
   - `hash_bytes` 跨后端与 Scalar 逐长度对比（0/1/15/31/32/33/63/64/129/257）；
   - `is_all_zero_u64`；
   - `sum_int48_values`/`find_u64_tagged`/`count_u64_tagged`（混合非 int48、溢出、目标未命中、停止位置）；
   - `swiss_match_tag`/`swiss_match_empty` 掩码、`find_any_of_4`；
   - Fiber 切换 MXCSR/FPCR 控制状态隔离（x86/ARM64）。
4. 本机示例输出（机器相关）：

```text
[t] simd_backends...
[simd] features=0x1f active=AVX2
== tests: 11777 passed, 0 failed, 0 skipped ==
```

### 6.2 新增 SIMD 原语的扩展清单

1. **公开声明**：在 `src/simd/simd.h` 的 `namespace pyl::simd` 增加 `noexcept` 函数声明与语义注释（边界/返回约定）。
2. **Ops 表**：在 `src/simd/simd_internal.h` 的 `struct Ops` 增加函数指针字段。
3. **标量基线**：在 `src/simd/simd_scalar.cpp` 实现精确标量版本并填入 `kScalarOps`（这是正确性基准）。
4. **各后端**：在 `simd_x86.cpp`（SSE2/AVX2/AVX-512）和 `simd_arm64.cpp`（NEON/SVE/SVE2）实现并填入对应 `Ops` 表；无优化的后端可显式回退 `get_scalar_ops()->xxx` 或调用已有后端函数，但必须保证语义一致。
5. **统一分派**：在 `simd_dispatch.cpp` 增加 `active_ops()->xxx(...)` 包装。
6. **调用点**：在引擎热路径（`strfind.h`/`codec.cpp`/`methods_*.cpp`/`obj_dict.cpp`/`mm/*` 等）加长度/前置条件判断，保留标量/慢路径回退；注意 GC 可搬对象的取指针窗口。
7. **测试**：在 `tests/test_all.cpp::test_simd_backends` 增加边界用例（长度 0/1/向量宽-1/向量宽/宽+1/跨块/尾块、非法输入、溢出/失败返回），确保所有受支持后端与 Scalar 结果一致；跑 `build/tests.exe simd_backends`、全量 `build/tests`、suite 与静态门禁（`build.sh check`）。
8. **文档**：更新本文 API 表与示例，必要时在性能报告中记录基准结果。

---

## 7. 参考与测试索引

- 源码：
  - `src/simd/simd.h`：公开 API、CPU 特性/后端枚举、SwissTable inline 实现。
  - `src/simd/simd_internal.h`：`Ops` 分派表、后端入口声明、尾块比较辅助。
  - `src/simd/simd_dispatch.cpp`：CPUID/XCR0/getauxval 检测、默认后端优先级、强制后端、统一分派。
  - `src/simd/simd_scalar.cpp`：标量基线实现（全函数语义基准）。
  - `src/simd/simd_x86.cpp`：SSE2 / AVX2 / AVX-512 后端（含 simdutf 风格 UTF-8 DFA）。
  - `src/simd/simd_arm64.cpp`：NEON / SVE / SVE2 后端。
- 主要调用点：
  - `src/core/codec.cpp`、`src/core/strfind.h`、`src/core/obj_dict.cpp`、`src/core/obj_attr.cpp`、`src/core/obj_primitives.cpp`、`src/core/obj_memview.cpp`。
  - `src/runtime/methods_str.cpp`、`methods_bytes_io.cpp`、`methods_seq.cpp`、`rt_builtins.cpp`。
  - `src/mm/gc.cpp`、`src/mm/immix.cpp`、`src/compiler/lexer.cpp`、`src/vm/vm_exec.cpp`、`src/vm/fiber_ctx.cpp`。
- 测试与报告：
  - `tests/test_all.cpp::test_simd_backends`（`build/tests.exe simd_backends`）。
  - [性能对比_CPython3.15.2_2026-12-28.md](性能对比_CPython3.15.2_2026-12-28.md)、[性能对比_CPython3.15.2_2026-12-24_simd.md](性能对比_CPython3.15.2_2026-12-24_simd.md)。
  - [性能优化方案_2026-12-25_二轮.md](性能优化方案_2026-12-25_二轮.md)、[技术方案 §4.5](file:///D:/RSocket/PyOnLua/技术方案.md)。
