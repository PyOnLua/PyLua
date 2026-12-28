# str 字符串系统设计和使用说明

> 范围：`str` 的内部表示、UTF-8 编码字符集、纯 ASCII 优化、码点长度槽、码点位置侧表、自动码点表索引，以及与 CPython 3.15.2 的最近性能对比。
> 主要源码：`src/pyl.h`、`src/core/string.cpp`、`src/core/obj_primitives.cpp`、`src/core/obj_proto.cpp`、`src/runtime/methods_str.cpp`、`src/core/strconv.cpp`、`src/runtime/stdlib_math.cpp`。
> 相关文档：[语言规范](语言规范.md)、[已知问题](已知问题.md)、[GC内存管理机制](GC内存管理机制.md)、[GCObject头与Str码点槽设计_2026-12-22](GCObject头与Str码点槽设计_2026-12-22.md)、[str侧表优化设计_2026-12-10](str侧表优化设计_2026-12-10.md)、[str侧表对比CPython3.15.2_2026-12-21](str侧表对比CPython3.15.2_2026-12-21.md)、[性能对比_CPython3.15.2_2026-12-28](性能对比_CPython3.15.2_2026-12-28.md)。

---

## 1. 设计目标与总体取舍

PyOnLua 的 `str` 采用 **内部统一 UTF-8 + Python 码点语义** 的方案，而不是 CPython 的 PEP 393（按字符串最大码点选择 1/2/4 字节宽的紧凑表示）。核心取舍如下：

| 维度 | PyOnLua UTF-8 `str` | CPython PEP 393 `str` | 说明 |
|---|---|---|---|
| ASCII 存储 | 1 字节/字符 | 1 字节/字符 | 两者相同，ASCII 均走最快路径 |
| CJK（BMP） | 3 字节/字符 | 2 字节/字符 | UTF-8 更占内存；换取统一表示 |
| Emoji（非 BMP） | 4 字节/字符 | 4 字节/字符 | 相同 |
| 表示切换 | 无，始终 UTF-8 | 按最大码点选 1/2/4 字节 | 无需 per-string kind 分支/转换 |
| C ABI / I/O / 源码 / JSON | 直接 UTF-8 字节，无转换 | 视 kind 转换 | 与 `.pil` ABI、文件、JSON、网络边界一致 |
| 长度/下标语义 | 按 Unicode 码点 | 按 Unicode 码点 | 对外语义与 Python 对齐 |
| 码点下标成本 | 需要码点↔字节换算（见 §5–§7） | 定宽下可直接下标 | UTF-8 的主要代价，用码点长度槽+侧表/自动索引弥补 |

设计原则：

1. **对外语义按码点**：`len(s)`、`s[i]`、`s[a:b]`、`find`/`count` 的窗口、`center`/`format` 的宽度与精度均按 Unicode 码点计数。
2. **对内保持 UTF-8 字节**：`Str.len` 始终是 UTF-8 **字节数**；所有系统边界、插件 ABI、序列化/JSON、文件读写直接使用 UTF-8，避免重复表示与转换。
3. **ASCII 零额外成本**：纯 ASCII 串通过 `GC_ASCII` 标志走字节等价快路径，不分配码点长度槽，不建侧表。
4. **非 ASCII 只按需付费**：
   - `len(s)` 用对象尾部 4 字节码点长度槽缓存，首次解码后 O(1)；
   - 码点位置侧表是显式 opt-in（`_enable_side_table()`），只对热点长串付费；
   - 自动步进检查点索引（stride-32）是长串随机定位时的惰性兜底，内存约为全量表的 1/32。
5. **不引入第二套字符串类型**：原 `u32str` 已于 2026-12-22 删除；非 ASCII 密集访问使用 UTF-8 `str` + 侧表/自动索引。

---

## 2. UTF-8 编码字符集设计

### 2.1 字节形态

UTF-8 是变长编码，码点范围与字节序列如下：

| 字节数 | 字节模式 | 码点范围 |
|---:|---|---|
| 1 | `0xxxxxxx` | `U+0000..U+007F`（ASCII） |
| 2 | `110xxxxx 10xxxxxx` | `U+0080..U+07FF` |
| 3 | `1110xxxx 10xxxxxx 10xxxxxx` | `U+0800..U+FFFF` |
| 4 | `11110xxx 10xxxxxx 10xxxxxx 10xxxxxx` | `U+10000..U+10FFFF` |

- 编码函数：`pyl_utf8_enc(buf, cp)`（`src/pyl.h`），按码点输出 1–4 字节。
- 解码函数：`pyl_utf8_decode_tolerant(p, end, &adv)`（`src/pyl.h`）是唯一容错实现；`obj_primitives.cpp` 的 `utf8_decode` 与 `codec.cpp` 的 `pyl_utf8_get` 共用它。
- 对非法/截断/坏续字节/孤立续字节/`0xF5+` 前导：返回 `U+FFFD`，`adv=1`；对超长编码（含 `0xC0/0xC1` 前导）、代理项（`U+D800..U+DFFF`）、`> U+10FFFF`：返回 `U+FFFD`，`adv=need`（按整序列前进）。
- 因此 `len(s)`、`s[i]`、迭代的码点口径与“容错解码后的码点序列”一致；例如 `b"a\xff\xfeb".decode("utf-8", "replace")` 得到 `"a\ufffd\ufffdb"`，`len` 为 4。

### 2.2 NUL 终止与内嵌 NUL

`Str.data` 在 `data[len]` 处写 `0`（NUL 终止），满足插件 ABI/C 字符串接口需要；但 `len` 显式记录长度，**字符串内部允许包含 `\0`**（例如 `"a\0b"` 的 `len` 为 3），所有按长度的操作不会在 NUL 处截断。

### 2.3 与外部边界的关系

- `sys.getdefaultencoding()` 恒为 `"utf-8"`；源码默认 UTF-8（可跳过 BOM）。
- `str.encode(encoding, errors)` / `bytes.decode(encoding, errors)` 支持 UTF-8/16/32、ASCII、Latin-1、GBK、Big5、Shift-JIS、GB18030 与平台编码，错误策略支持 `strict`/`ignore`/`replace`。
- `os` 环境变量/路径、`open()` 等系统边界：内部保持 UTF-8，与 OS 交互时按 `locale.getpreferredencoding()`（Windows 宽字符 API / POSIX iconv）双向转码。
- JSON、`serialize`、`.plc`、`_socket` 等直接以 UTF-8 字节交换；跨语言/跨进程无需中间码点表。

### 2.4 码点数与字节数示例

```python
s = "A中🙂"
print(len(s), s.byte_len(), len(s.encode("utf-8")))
print(s[0], s[1], s[2], s[1:3])
```

预期输出：

```
3 8 8
A 中 🙂 中🙂
```

`len(s)` 是 3 个码点；`A` 占 1 字节、`中` 占 3 字节、`🙂` 占 4 字节，共 8 字节；`s.byte_len()` 与 `len(s.encode("utf-8"))` 均为 8。

---

## 3. 内存布局与 GC 关系

### 3.1 `Str` 布局

`GCObject` 头在 2026-12-22 缩为 8 字节（`tt/flags/marked/size`），`Str` 为 16 字节：

```cpp
struct Str {
    GCObject h;      // 8 B: tt/flags/marked/size
    uint32_t hash;   // 0 = 尚未计算（懒哈希）；驻留串建串时预计算
    uint32_t len;    // UTF-8 字节长度（不是码点数）
    char data[];     // UTF-8 字节；data[len] 为 NUL
};
```

非 ASCII 串在 NUL 之后额外带 4 字节码点长度槽：

| 串类型 | 分配大小 | 尾部槽 |
|---|---|---|
| ASCII | `sizeof(Str) + n + 1` | 无（码点数 == `len`） |
| 非 ASCII | `sizeof(Str) + n + 1 + 4` | `data[n+1..n+4]`，`uint32_t`，0 = 尚未计算 |

分配统一经 `pyl_str_alloc_size(n, may_non_ascii)`；两段式构造使用 `pyl_str_alloc(vm, n, may_non_ascii)` + 写入数据 + `pyl_str_finalize(vm, s, n, ascii, cplen_hint)`。`may_non_ascii=false` 只允许在输入能证明结果必为 ASCII 时使用，拿不准就传 `true`（结果若为 ASCII，槽空着不用，最多多占 4 字节）。

### 3.2 关键标志与 GC

- `GC_ASCII`（`mm::OBJ_ASCII`）：全字节 `< 0x80`，字节数 == 码点数。
- `GC_STR_SIDE`（`mm::OBJ_STR_SIDE`，复用 `marked` 位 12）：该 `Str` 已启用码点位置侧表（全量表或自动 stride-32 表）。
- `Str` 可随 GC 搬迁；尾部码点槽在对象内、`h.size` 覆盖范围内，**随对象一起复制**，搬迁后仍有效。
- 哈希懒计算：非驻留串建串时 `hash=0`，首次需要时由 `str_hash_lazy` 计算并缓存；驻留串建串时预计算并置 `GC_HASH_OK`。
- 驻留串（`sys.intern`、标识符形短串自动驻留）分配在老年代，地址稳定；单字节 ASCII 字符复用 `small_char_strs[128]` 常驻单例。
- 启用侧表的串会 `pin_forever` 固定地址（侧表键是 `Str*` 地址，不迁移侧表条目）；这是侧表的内存/搬迁取舍，见 §6.4。

---

## 4. 纯 ASCII 字符串优化

### 4.1 ASCII 判定与标记

- 建串时先判 ASCII 再分配（`str_bytes_are_ascii`）：
  - `n >= 16` 走 SIMD `pyl::simd::is_ascii`；
  - 短串走 8 字节 SWAR（`w & 0x8080808080808080`）与逐字节兜底。
- 已证明纯 ASCII 的构造点走 `pyl_str_new_ascii` / `pyl_str_new_ascii_raw`，跳过 ASCII 扫描。
- 结果置 `GC_ASCII`，不分配尾部码点长度槽。

### 4.2 ASCII 快路径

由于 `GC_ASCII` 下“字节偏移 == 码点偏移”，以下操作直接走字节路径：

- `len(s)` 直接返回 `s->len`；
- `s[i]`、`s[a:b]`、`s[a:b:c]`（含负步长）按字节下标直接取，不建偏移表；
- `find`/`rfind`/`index`/`count`/`startswith`/`endswith` 的窗口换算直接用字节偏移；
- 比较/哈希/搜索走 `memcmp`/SIMD 字节算法；
- `upper`/`lower`/`capitalize`/`swapcase`/`title` 等 ASCII 大小写映射走字节表；
- `join`/`repeat`/`+` 等在操作数均为 ASCII 时保持 `GC_ASCII`，结果不分配码点槽；
- `str.encode("ascii")` / `bytes.decode("ascii")` 有对应 ASCII 快路径；
- 单字节 ASCII 复用 `small_char_strs[c]`；短标识符形串自动驻留（`str_ident_like`，`PYLUA_STR_INTERN_ALL` 可切换为“≤40B 全部驻留”）。

ASCII 优化的边界：

- 一旦串中混入任一非 ASCII 字节，整体不再有 `GC_ASCII`，只能走 UTF-8 码点路径；
- `upper/lower` 对非 ASCII 文本需要 Unicode full case mapping（含 final sigma 等），不能使用 ASCII 字节表；
- 创建 ASCII 串时的 `str_bytes_are_ascii` 扫描成本只付一次，换来后续所有操作免解码。

---

## 5. 非 ASCII 码点长度槽

### 5.1 取值规则

`pyl_str_cplen_vm(vm, s)` 是码点计数的统一入口：

```
GC_ASCII                     → s->len（字节数即码点数）
非 ASCII 且尾部槽值非 0      → 槽值（O(1)）
非 ASCII 且槽值为 0          → str_cplen_slow(s) 计算并写回槽
无槽（防御回退）             → str_cplen_slow(s)
```

`str_cplen_slow`：

- 纯循环，不分配、不过安全点（因此“计算→写槽”之间 `s` 不会失效，无需写屏障）；
- `n >= 32` 优先 `simd::validate_and_count_utf8` 一次校验并计数；
- 否则用 8 字节 SWAR 跳过 ASCII 段，遇到非 ASCII 再按 `pyl_utf8_decode_tolerant` 逐码点计数；
- 容错解码口径与 `s[i]`/迭代一致。

### 5.2 建串时顺手填槽

若调用方已知结果的码点数，`pyl_str_finalize(..., cplen_hint)` 直接写槽，避免首次 `len()` 全串解码：

- 拼接（`+` / 链式 `OP_CONCAT`）：各段码点数之和；
- `repeat`：源码点数 × 次数；
- `join`：各段之和 + 分隔符码点数 × 分隔次数；
- 连续切片：`hi - lo`；步长切片：实际拷入码点数；
- 其他构造（从裸字节建串、decode 等）留 0，首次 `len()` 再算。

### 5.3 不变量与内存口径

- 非 ASCII 串必带槽（不设独立存在标志位，分配时由 `may_non_ascii` 决定）；`h.size >= sizeof(Str) + len + 1 + 4`。
- 槽值为 0 或等于实际码点数（容错解码口径）。
- `sys.getsizeof(non_ascii)` 比同字节数的 ASCII 串多 4 字节（尾部槽）；例如：

```python
import sys
a = "a" * 30
b = "中" * 10
print(sys.getsizeof(b) - sys.getsizeof(a))
```

预期输出：`4`。

- APICHECK 档 `pyl_str_pos_check` 会对全部 `T_STR` 校验槽存在性与槽值一致性；两段式构造还会用 `STR_DBG_NO_CP_SLOT` 在 `pyl_str_finalize` 精确拦截“无槽分配却得到非 ASCII 结果”。

---

## 6. UTF-8 码点位置侧表（显式 `_enable_side_table`）

### 6.1 为什么需要

码点长度槽只解决 `len(s)`；`s[i]`、按码点切片、`find(sub, start, end)` 等还需要 **码点下标 ↔ 字节偏移** 的换算。没有侧表时：

- 非 ASCII 的 `s[i]` 从字节 0 解码到第 `i` 个码点：O(i)，循环下标退化为 O(N²)；
- 按码点切片/步长切片要预先扫描或建临时偏移表；
- `rfind` 命中后把字节位置转回码点下标也要从头计数。

侧表把“每个码点的字节偏移”缓存下来，使定位 O(1)、连续切片 O(结果字节数)。

### 6.2 数据结构与生命周期

每个 VM 有一张开放寻址侧表（`vm.str_pos`，非 GC 根）：

```cpp
struct StrPosEnt {
    Str *s;          // 键：启用后 pin_forever 固定地址
    uint64_t uid;    // 建表时的 gc_obj_uid（APICHECK/地址复用防御）
    uint32_t cplen;  // 码点数 == len(s)
    uint32_t stride; // 1 = 全量偏移表（_enable_side_table）；32 = 自动检查点索引
    uint32_t *offs;  // stride==1: cplen+1 个；stride>1: ceil(cplen/stride)+1 个字节偏移
};
```

- 表本身与 `offs` 经 `gc_block_alloc` 分配，计入 `vm.gc.payload_bytes`（`gc_payload_add/sub`）；`offs` 字节数记录在 `vm.str_pos_bytes`。
- 键是 `Str*`；启用后对字符串 `pin_forever`，使其地址在存活期稳定（不参与年轻代搬迁）。
- `GC_STR_SIDE` 置位表示“该串在侧表中有条目”；字符串死亡时 `gc_note_dead` 调 `pyl_str_pos_erase` 删除条目、释放 `offs`（不分配、不抛错）。
- 墓碑复用：`s == (Str*)1` 表示墓碑；负载（活+墓碑）超过 50% 时扩容或同容量重哈希；`vm_destroy` 由 `pyl_str_pos_clear` 整体释放。
- 热路径 4 槽直接映射缓存：`str_pos_cache_tag/gen`、`str_pos_cache_s`、`str_pos_cache_offs`，按 `(uintptr_t)s >> 4 & 3` 索引；`str_pos_gen` 在插入/删除/清空时递增使缓存失效。
- 侧表不参与 GC 根扫描；字符串死亡即删除条目，地址复用由 `uid` + `GC_STR_SIDE` 新对象清零保证安全。

### 6.3 使用 API

```python
s._enable_side_table() -> bool
```

| 接收者/状态 | 返回值 | 说明 |
|---|---|---|
| 非 ASCII、UTF-8 字节数 >= 64、首次调用 | `True` | 建全量表（stride=1），`offs` 有 `cplen+1` 个 `uint32` |
| 已启用全量表 | `True` | 幂等，不重建 |
| 已启用自动 stride-32 表 | `True` | 升级为全量表（释放旧 `offs` 后替换） |
| ASCII（`GC_ASCII` 或实际全 ASCII） | `False` | 字节偏移==码点偏移，无需表 |
| UTF-8 字节数 < 64 | `False` | 短串线性扫描更快，避免 4B/码点开销 |
| 非 `str` 接收者 | `TypeError` | 类型错误 |
| 传入多余实参 | `TypeError` | `_enable_side_table() takes no arguments (N given)` |
| 分配失败 | `MemoryError` | 不置位、不插入半成品条目 |

说明：

- 阈值常量 `STR_POS_MIN_BYTES = 64`；判定按 **UTF-8 字节数**，不是码点数。
- `str` 子类实例可调用（经 `payload_self` 作用于内部 `Str` 载荷）。
- `_enable_side_table` 是引擎专有扩展，单下划线命名；会出现在 `dir(s)` 中。
- 派生结果（切片、拼接、replace 等新串）**不继承**侧表状态；需要继续受益要对新串重新调用。
- 每个码点额外约 4 字节（`offs`）+ 侧表条目开销；且启用后该串被 `pin_forever`，不要对大量临时串滥用。

### 6.4 使用示例

```python
s = "中文🙂abc" * 1000
print(len(s), s.byte_len())
print(s._enable_side_table(), s._enable_side_table())
print(s[0], s[-1], len(s[100:110]))
print(s[::997] == "".join(list(s)[::997]))
print("abc"._enable_side_table(), ("中" * 21)._enable_side_table(), ("中" * 22)._enable_side_table())
```

预期输出：

```
6000 13000
True True
中 c 10
True
False False True
```

### 6.5 受益范围

启用全量表后直接受益的操作（代码中查 `pyl_str_pos_offsets` 或走 `pyl_str_cp_to_byte_vm`）：

- `s[i]` / 负下标：`offs[i]` 直接定位；
- 连续切片 `s[a:b]`：两端查表，O(结果字节数)；
- 步长切片 / 反转 `s[a:b:c]`：每个码点 `offs[i]` 取长度并内联拷贝，不再建临时偏移表；
- `find`/`rfind`/`index`/`count`/`startswith`/`endswith` 的 `start/end` 窗口换算；
- `rfind` 等命中后“字节位置→码点下标”的换算（`pyl_str_byte_to_cp_vm` 的全量表路径）；
- `center`/`ljust`/`rjust`/`zfill`/`format` 宽度与精度截断、`insert_boundaries`、正则 `pos/endpos` 窗口等。

**不直接受益**的操作：`hash`、比较、`upper/lower`、`replace`、`split`、`join` 等主要按字节扫描/映射的路径。侧表只解决“码点↔字节”换算，不改变这些算法本身；2026-12-21 对比中 `cjk_split` 开表后反而慢约 23%（1.49× → 1.84×），属于额外查表/内存开销。

---

## 7. 自动码点表索引（惰性 stride-32 检查点）

### 7.1 定位

显式全量表需要用户知道热点串并主动调用 `_enable_side_table()`。为覆盖“没有手动开表的长非 ASCII 串”，实现增加了 **自动惰性步进检查点索引**（`str_pos_ensure_stride`，提交 `b9d2a863`）：

- 不是对所有字符串建表，也不是全量 `cplen+1` 表；
- 在首次需要“码点↔字节”定位的路径上按需建立；
- 每 32 个码点记录 1 个字节偏移，内存约为全量表的 1/32；
- 建表失败静默回退线性扫描（不抛错），不影响语义。

### 7.2 触发条件

`pyl_str_cp_to_byte_vm` / `pyl_str_byte_to_cp_vm` 在以下条件满足时调用 `str_pos_ensure_stride`：

1. 串不是 ASCII（`GC_ASCII` 未置位）；
2. 串尚未启用侧表（`GC_STR_SIDE` 未置位）；
3. `s->len >= STR_POS_AUTO_MIN_BYTES`（`128` 字节）；
4. 实际码点数 `cplen != s->len`（确实是多字节 UTF-8）。

成功时：

- 分配 `(ceil(cplen / 32) + 1) * sizeof(uint32_t)` 字节的 `offs`；
- 写入 `offs[cp >> 5]`（每 32 个码点的起始字节偏移）以及末尾 `offs[n-1] = s->len`；
- 以 `stride = STR_POS_AUTO_STRIDE = 32` 插入侧表，置 `GC_STR_SIDE`，`pin_forever`；
- 计入 `gc_payload_add` / `vm.str_pos_bytes`。

若 `gc_obj_uid`、表扩容或 `offs` 分配失败：直接返回 `nullptr`，调用方退回 `pyl_str_cp_to_byte` / 逐字节扫描，**不抛异常**。

### 7.3 查询算法

**码点 → 字节（`pyl_str_cp_to_byte_vm`）**：

- 全量表（`stride == 1`）：直接 `offs[cps]`；
- 自动表（`stride == 32`）：
  - `bo = offs[cps >> 5]` 取所在 32 码点块起点；
  - `rem = cps & 31`，从 `data + bo` 解码至多 31 个码点；
  - 返回当前字节偏移。
- 越界 `cps >= cplen` 返回 `s->len`。

**字节 → 码点（`pyl_str_byte_to_cp_vm`）**：

- 全量表：`lower_bound(offs, offs + cplen + 1, byte_off)`；
- 自动表：对块起点数组 `offs[0..n)` 做 `upper_bound` 找到所在块 `blk`，`cp = blk << 5`，再从块起点解码到 `byte_off`（至多 31 个码点）；
- `byte_off == s->len` 直接返回 `cplen`。

因此自动索引把长串的随机定位从“从 0 扫到目标”降为“O(log(cplen/32)) + 至多 31 次局部解码”（块起点数组很小，通常近似 O(1)）。

### 7.4 与全量表的关系

- 两者共用同一张 per-VM 侧表和 `GC_STR_SIDE` 位；`pyl_str_pos_offsets()` 只返回 `stride == 1` 的全量表，自动表返回 `nullptr`。
- 对已自动建表的串调用 `_enable_side_table()`：会升级为全量表（`str_pos_insert` 发现同地址旧条目，释放旧 `offs` 后替换为 `stride=1`）。
- 自动表主要服务 `pyl_str_cp_to_byte_vm` / `pyl_str_byte_to_cp_vm` 的调用路径：`s[i]`、连续切片端点、`find`/`startswith` 窗口、`rfind` 结果换算、正则 `pos/endpos`、`random.choice` 等。
- **步长切片/反转** 在代码中优先查 `pyl_str_pos_offsets()`（全量表）；只有自动 stride-32 表时仍会回退“整串临时偏移表”路径。对密集步长/反转，显式 `_enable_side_table()` 的全量表收益更直接。
- 自动表是“长串兜底”，不是替代全量表：热点串仍建议显式 `_enable_side_table()`；短串（<128 字节）不会自动建表。

### 7.5 示例

```python
# 未显式调用 _enable_side_table 的长 CJK 串：
# 首次 s[i] / 切片 / 带窗口查找触发自动 stride-32 检查点索引
t = "汉" * 1000
print(t[500], t[999], len(t))
```

预期输出：

```
汉 汉 1000
```

结果与未建表路径完全一致；差异仅在内部定位成本与内存占用（自动表约 1/8 字节/码点，CJK 3 字节/码点下约 3–4%）。

---

## 8. 最近一次与 Python 的字符串性能比较（2026-12-28）

完整报告见 [性能对比_CPython3.15.2_2026-12-28](性能对比_CPython3.15.2_2026-12-28.md)；上次对照见 [性能对比_CPython3.15.2_2026-12-28_上次对照](性能对比_CPython3.15.2_2026-12-28_上次对照.md)。

### 8.1 口径

- 机器：12th Gen Intel Core i5-12500，12 逻辑核；Windows 10.0.26300。
- CPython：3.15.2（GIL 版，JIT 可用但未启用）；PyLua：0.14.0 release（-O2，mimalloc 默认开）。
- 计时：`time.monotonic`，每侧独立进程，校准到约 40 ms 一轮，每轮 3 次取最小，两侧交错 2 轮再取最小。
- 耗时比 = `t(PyOnLua) / t(CPython)`，**大于 1 表示 PyLua 更慢**；相对速度 = `1 / 耗时比`。
- 字符串相关分两组：
  - **字符串组（76 项）**：`str.*` 通用 ASCII 字符串用例；
  - **utf8 字符串比较组（25 项）**：UTF-8/CJK 专用用例。按 `benchmarks/vs_cpython/bench_cases_utf8.py` 约定，CJK 用例在计时前统一调用 `_enable_side_table()`（即“开全量侧表”），纯 ASCII 用例不建表；CPython 侧 `getattr` 回退为无操作。该组测的是**显式全量表**路径，不是自动 stride-32 表。

### 8.2 总览

| 分组 | 用例数 | PyLua/CPython 几何平均 | 中位 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 与上次（12-27）对比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 字符串（`str.*`） | 76 | **1.07×** | 1.19× | 28 | 48 | 0 | 1.18× → 1.07× |
| utf8 字符串比较（`utf8.*`，CJK 开全量侧表） | 25 | **1.41×** | 1.25× | 7 | 18 | 0 | 1.45× → 1.41× |

> 2026-12-28 报告为 PyLua 侧复测（CPython 沿用 12-27 结果）；全量 807 个可比用例几何平均 0.99×，字符串组相对上次 PyLua raw 为 0.91×（变快）。

### 8.3 字符串组代表项（ASCII 为主）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | 说明 |
|---|---:|---:|---:|---|
| `str.upper.100k` | 25.42 µs | 4.22 µs | **0.17×** | ASCII 字节表快路径，明显更快 |
| `str.lower.100k` | 19.80 µs | 4.22 µs | **0.21×** | 同上 |
| `str.count.100k` | 47.00 µs | 12.01 µs | **0.26×** | 字节/SIMD 扫描 |
| `str.find_last.100k` | 9.10 µs | 3.09 µs | **0.34×** | 搜索快路径 |
| `str.replace.100k` | 37.81 µs | 24.18 µs | **0.64×** | 替换快路径 |
| `str.hash.100` | 42.86 µs | 37.54 µs | 0.88× | 哈希缓存/算法 |
| `str.join.10k` | 51.32 µs | 52.05 µs | 1.01× | 大块 join 基本持平 |
| `str.concat_plus.1k` | 45.17 µs | 85.88 µs | 1.90× | 小段拼接/分配开销 |
| `str.iter.10k` | 112.71 µs | 281.75 µs | 2.50× | 迭代器开销 |
| `str.slice.10k` | 214 ns | 804 ns | 3.76× | 短切片分配开销 |
| `str.encode_ascii.10k` | 231 ns | 822 ns | 3.55× | ASCII 编码分配/调用开销 |
| `str.repeat.10k` | 349 ns | 1.83 µs | **5.23×** | 小串 repeat 分配开销 |

结论：纯 ASCII 的扫描/映射类操作（`upper/lower/count/find/replace/hash`）普遍快于或接近 CPython；差距主要在**小对象分配/短操作调用开销**（`repeat`、短 `slice`、短 `encode`、`iter`）以及 `concat_plus` 小段拼接。

### 8.4 utf8/CJK 组代表项（开全量侧表）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | 说明 |
|---|---:|---:|---:|---|
| `utf8.cjk_len.100k` | 2.65 ms | 2.53 ms | **0.95×** | 码点长度槽 O(1) 后与 CPython 持平略快 |
| `utf8.cjk_join.10k` | 10.27 ms | 4.76 ms | **0.46×** | 大块 UTF-8 拼接快于 CPython |
| `utf8.cjk_lower.10k` | 23.47 ms | 12.08 ms | **0.51×** | 中英混排 lower 快于 CPython |
| `utf8.cjk_iter_ord.10k` | 24.08 ms | 8.93 ms | **0.37×** | `map(ord, s)` 快于 CPython |
| `utf8.cjk_find.100k` | 338 ns | 259 ns | **0.77×** | 搜索快路径 |
| `utf8.cjk_rfind.100k` | 1.12 ms | 879.38 µs | **0.79×** | 侧表 + 搜索 |
| `utf8.cjk_index10k.10k` | 4.64 ms | 5.81 ms | 1.25× | 侧表下随机下标接近 CPython |
| `utf8.cjk_step.10k` | 69.47 µs | 235.80 µs | 3.39× | 步长切片：逐码点拷贝/分配 |
| `utf8.cjk_reverse.10k` | 457.26 µs | 1.11 ms | 2.42× | 反转：逐码点拷贝/分配 |
| `utf8.cjk_slice.1k` | 118 ns | 452 ns | 3.84× | 短切片分配开销 |
| `utf8.cjk_slice.10k` | 408 ns | 2.40 µs | **5.88×** | 结果串分配 + `len` 解码（结果不带侧表） |
| `utf8.cjk_replace.10k` | 84.03 µs | 520.93 µs | **6.20×** | 非 ASCII 替换/解码查表长尾 |

### 8.5 侧表开关对比（2026-12-21 专项）

[侧表专项对比](str侧表对比CPython3.15.2_2026-12-21.md) 对 21 个 CJK 用例比较了“不开侧表 / 开全量侧表”：

| 指标 | 不开侧表 | 开全量侧表 |
|---|---:|---:|
| PyLua/CPython 几何平均 | 9.51× | **4.20×** |
| 中位 | 7.20× | **2.97×** |
| 慢 ≥50× 用例数 | 5 | **0** |

典型变化：

- `cjk_index.100k`：62.5× → 2.14×；
- `cjk_rfind.100k`：212× → 2.63×；
- `cjk_slice.10k`：218× → 40.0×；
- `cjk_step.10k`：60.0× → 7.85×；
- `cjk_split.100k`：1.49× → 1.84×（开表反而慢约 23%，字节扫描操作不受益）。

结论：**侧表只对“码点下标 ↔ 字节偏移”换算有效**；对 `hash/cmp/upper/lower/count/split/join` 等字节扫描/映射操作没有收益，甚至可能因额外表/内存开销变慢。2026-12-28 的 utf8 组已统一在计时前开全量表，因此其上表反映的是“开侧表后的最新结果”，不是自动 stride-32 表或不开表结果。

---

## 9. 使用建议与限制

### 9.1 使用建议

1. **区分长度口径**：`len(s)` 是码点数，`s.byte_len()` 是 UTF-8 字节数；与 C/IO 缓冲区打交道时用 `byte_len()`，与 Python 语义对齐时用 `len(s)`。
2. **优先保持 ASCII**：纯 ASCII 文本天然走字节等价快路径；避免在 ASCII 热点路径中混入不必要的非 ASCII 字符。
3. **非 ASCII 热点长串显式开侧表**：
   - 对需要反复 `s[i]`、按码点切片/步长切片/反转、带窗口查找、`center/format` 的**长非 ASCII 串**，调用一次 `s._enable_side_table()`；
   - 不要对短串（<64B）或 ASCII 串调用（返回 `False`）；不要对大量临时串滥用（每码点约 4B，且 `pin_forever` 固定地址）。
4. **派生串不继承**：切片/拼接/替换产生的新串默认不带侧表；需要继续受益请对新串重新调用 `_enable_side_table()`。
5. **自动索引无需手动开启**：未开表的长非 ASCII 串（≥128B）在首次随机定位/切片/查找路径会自动建立 stride-32 检查点索引；若随后显式调用 `_enable_side_table()`，会升级为全量表。
6. **避免 O(N²)**：对未开表且短于自动阈值的非 ASCII 串，`for i in range(len(s)): s[i]` 仍是 O(N²)；先开侧表或改用 `for ch in s` 迭代（迭代按字节顺序扫描，无需逐次下标定位）。
7. **结果串 `len` 的成本**：侧表只加速源串定位；新切出的非 ASCII 结果串若没有预填码点槽（部分路径会预填），首次 `len()` 仍可能触发一次解码，这是 CJK 切片仍慢于 CPython 的原因之一。

### 9.2 限制与已知偏差

- **`str` 不是定宽码点数组**：UTF-8 下码点下标/偏移定位本质需要换算；侧表/自动索引是缓存优化，不改变“结果串不继承侧表”“侧表条目按串地址固定”的语义。
- **`_enable_side_table` / `byte_len` / `insert_boundaries` 是引擎专有扩展**：非 CPython 可移植 API；可移植代码应使用 `getattr` 探测或避免依赖。
- **`s.replace('', X)` 有意分歧**：返回原串；等价 CPython 的“每个码点边界插入”由 `s.insert_boundaries(to[, count])` 提供。
- **非 ASCII 大小写/替换/分割仍可能慢于 CPython**：Unicode full case mapping、非 ASCII `replace`/`split` 等需要解码/映射，字节表不适用；2026-12-28 中 `utf8.cjk_replace.10k` 仍为 6.20×。
- **`upper/lower` 等 Unicode 语义**：支持 full case mapping 与 final sigma；`isdigit/isalpha/isalnum/isspace` 等字符分类维持 ASCII 范围（见[语言规范](语言规范.md)）。
- **侧表内存与 pin 代价**：全量表约 `4 * (cplen + 1)` 字节 + 侧表条目；自动表约 `4 * (ceil(cplen/32)+1)` 字节；启用侧表的串 `pin_forever`，不参与年轻代搬迁；内存计入 `gc.payload_bytes`。
- **线程/VM 归属**：`str` 对象、侧表、码点槽均属于创建它的 VM；不能跨 VM 线程传 `Value`/`Str*`，跨线程传字符串请用 `threads` channel（序列化）或 `thread_shared.Buffer`（UTF-8 字节）。
- **`sys.getsizeof`**：非 ASCII 串比同字节 ASCII 串多 4 字节（码点长度槽）；侧表 `offs` 不在单个 `Str` 对象大小内，而计入 GC payload 记账。
- **APICHECK**：`pyl_str_pos_check` 校验码点槽不变量与侧表条目一致性；Release 构建该检查为空操作。

---

## 10. 相关文档

- [语言规范](语言规范.md)：`str` 语义、方法列表与扩展方法
- [已知问题 §3.2](已知问题.md)：字符串复杂度与偏差记录
- [GC内存管理机制](GC内存管理机制.md)：对象布局、搬迁与 payload 记账
- [GCObject头与Str码点槽设计_2026-12-22](GCObject头与Str码点槽设计_2026-12-22.md)：8B 头与码点长度槽设计/实施
- [str侧表优化设计_2026-12-10](str侧表优化设计_2026-12-10.md)：侧表原始设计与阈值取舍
- [str侧表对比CPython3.15.2_2026-12-21](str侧表对比CPython3.15.2_2026-12-21.md)：开/不开侧表专项对比
- [性能对比_CPython3.15.2_2026-12-28](性能对比_CPython3.15.2_2026-12-28.md)：最新全量对比报告（§4.2 字符串、§4.51 utf8 字符串比较）
- [性能优化-2026-12-23](性能优化-2026-12-23.md)：自动步进检查点索引等优化背景
