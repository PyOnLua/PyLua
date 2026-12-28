# serialize v4 二进制协议设计（2026-12-11）

> 状态：已实施（2026-12-15，`src/core/serialize.cpp` 为二进制 v4：`dumps()` 返回 bytes、`loads()` 只收 bytes/bytearray、首字节 0x04；回归用例 743/744；旧 v2/v3 文本载荷不再兼容）。
> 2026-12-22 补注：`u32str` 类型已删除，v4 的 `0x08`（原 `U32Str`）编号保留不复用、解码按未知标记报错；下文涉及 `U32Str` 的设计描述均为历史。
> 关联文档：[serialize 模块](serialize_序列化.md)（用户可见接口）、[标准库说明](../标准库说明.md)。历史优化条目已合并在本文与当前实现中。

## 1. 背景与决策

### 1.1 改造前现状（历史背景）

`serialize` 模块（`src/core/serialize.cpp`，注册于 `src/runtime/stdlib.cpp`）当前是**文本协议**：

- `dumps()` 返回 `Str*` 文本，`loads()` 只接受 `Str`；
- 结构用单字符 tag（`N/T/F/i/f/s/D/U/B/A/y/R/l/u/d/S/Z/K/r`）+ ASCII 十进制长度前缀 + `e` 终结符；
- `bytes`/`bytearray`/`array` 用十六进制文本（`put_hex`/`dec_hex`），体积翻倍；
- `float` 先 `dbl_repr_to` 转十进制字符串，解码再 `std::from_chars`；
- 整数与长度前缀用 `std::to_chars` 十进制；
- 容器没有元素个数前缀，解码靠 `while (peek() != 'e')` 边读边扩容/rehash；
- `tuple` 解码先建临时 `List*` 再整块拷贝；
- memo 用 `std::unordered_map<GCObject*, uint32_t>`，每个容器一次节点分配。

历史性能优化分析指出：对多线程 `channel` 传业务数据的路径，换成二进制协议是**收益最悬殊**的优化（体积与吞吐同时改善）。

### 1.2 已确认决策

| 决策项 | 结论 |
|---|---|
| 旧格式兼容 | **仅 v4 二进制**；`loads` 不再接受 v3 文本载荷，旧文本/未知版本一律报错 |
| 首字节 | **版本号 `0x04`** |
| `dumps` 返回类型 | **`bytes`**（`T_BYTES`） |
| `loads` 入参 | **`bytes` / `bytearray`**；`str` 明确报错 |
| 整数编码 | **ZigZag + LEB128** |
| 定界方式 | 变长载荷（str/bytes/容器/实例名）**前置长度或数量**；定长标量自定界 |
| 其他建议 | 历史优化分析中 serialize 侧 5 项建议**全部一起做**（含 channel 快路径） |
| `.plc` 容器 | `src/compiler/serial.cpp` 是另一个二进制字节码容器，**本轮完全不动** |

## 2. v4 线格式规范

### 2.1 总体

```
[0]  0x04               // 版本字节（必须）
[1..] Value             // 根值
```

- 多字节整数一律 little-endian（与平台无关，按字节写出）。
- 变长整数（tag/长度/count/memo 索引/BigInt 肢）用 **ULEB128**；有符号整数用 **ZigZag + ULEB128**。
- 不做对齐；不设文件头/CRC；总长度由调用方传入的字节串长度界定。
- `loads` 必须校验：首字节、版本、tag、所有长度/数量不超过剩余输入、尾部无多余字节。

### 2.2 Value tag 表

| tag | 名称 | 载荷 |
|---|---|---|
| `0x00` | None | — |
| `0x01` | False | — |
| `0x02` | True | — |
| `0x03` | Int | ZigZag(i64) + ULEB128 |
| `0x04` | BigInt | sign `u8`（0=正/1=负）+ ULEB128 limb_count + limb_count × ULEB128（内部 base-1e9 小端肢） |
| `0x05` | Float | 8 字节 IEEE-754 little-endian（NaN/-0.0 比特保真） |
| `0x06` | Str | ULEB128 byte_len + 原始字节（UTF-8/原样，长度按字节） |
| `0x07` | Decimal | ULEB128 len + ASCII 十进制文本（`dec_to_str` 产物；mpd 精度稳定） |
| `0x08` | （保留） | 原 `U32Str`（ULEB128 cp_count + cp_count × ULEB128 码点）；该类型已于 2026-12-22 删除，编号保留不复用，解码按未知标记报错 |
| `0x09` | Bytes | ULEB128 len + 原始字节 |
| `0x0A` | ByteArray | ULEB128 len + 原始字节 |
| `0x0B` | Array | `u8` typecode + ULEB128 element_count + element_count × **规范固定宽度** little-endian 元素（见 §2.7） |
| `0x0C` | Range | ZigZag start + ZigZag stop + ZigZag step（固定三元组，自定界） |
| `0x0D` | List | ULEB128 count + count × Value |
| `0x0E` | Tuple | ULEB128 count + count × Value |
| `0x0F` | Dict | ULEB128 pair_count + pair_count × (Value key, Value val) |
| `0x10` | Set | ULEB128 count + count × Value |
| `0x11` | Frozenset | 同 Set |
| `0x12` | Instance | ULEB128 module_len + module 字节 + ULEB128 qualname_len + qualname 字节 + Value state |
| `0x13` | Ref | ULEB128 memo_index（memo 回引） |

### 2.3 ZigZag / LEB128

- ZigZag：`u = (uint64_t)((x << 1) ^ (x >> 63))`；解码 `x = (int64_t)(u >> 1) ^ -(int64_t)(u & 1)`。
- ULEB128：每字节低 7 位数据、bit7 续位，小端先出。
- 解码上界：
  - 最多 10 字节；
  - 第 10 字节只允许 `0x00`/`0x01`（u64 溢出即报错）；
  - 长度/count 为 u32 时，值 > `0xFFFFFFFF` 报错。
- 规范编码应为最短形式；解码允许接受非最短形式，但必须做上述溢出/边界校验。

### 2.4 BigInt

- 编码前：若 `bi_as_i64_signed()` 成功，按 `0x03 Int` 编码（与现文本路径“十进制 `i…e` 解码后归一化为 int”的语义一致）。
- 否则按 `0x04 BigInt`：符号 + 肢数 + 每肢 ULEB128（内部 `uint32_t limbs[]`，基数 `BI_BASE=1e9`，低肢在前）。
- 解码：`gc_alloc(T_BIGINT, sizeof(BigInt) + count*4)` → 填 `len/neg/limbs` → `bi_canonical(vm, b)`。
- 校验：`count ≤ 剩余字节`（每肢至少 1 字节）、长度乘法不溢出；解码时去除前导零肢（`bi_trim` 语义）。

### 2.5 容器 count 与 memo

- 容器 count 是前置元素/键值对数量；**取消 `e` 终结符**。
- memo 编号与登记时机**保持现协议不变**：
  - `List` / `Dict` / 非 frozen `Set`：先 `memo_put()` 再编码子元素（支持循环引用）；
  - `Instance`：先调用 `__getstate__` 求 state，再 `memo_put()`，再写 tag/类名/state；
  - `Tuple` / `Range` / `Frozenset` / `Str` / `Decimal` / `U32Str` / `Bytes` / `ByteArray` / `Array` 不登记；
  - `Ref` 的索引 = 登记序号（插入序），编码端与解码端必须逐步一致。
- 解码端 `refs` 向量按同样时机 `push_back`，`Ref` 直接取 `refs[idx]`。

### 2.6 校验与错误

- 首字节非 `0x04` → `ValueError("serialize: unsupported version …")`；
- 未知 tag / 截断 varint / 长度越界 / count 超上界 / 非法 typecode / 引用越界 / 深度 > 512 / 尾部多余字节 → `ValueError("serialize: … at <byte-offset>")`；
- count 预分配上界（防恶意载荷触发巨量分配）：
  - List/Tuple/Set：`count ≤ 剩余字节数`；
  - Dict：`pair_count ≤ 剩余字节数 / 2`；
  - Array：`element_count ≤ 剩余字节数 / 规范宽度`，且 `element_count × 规范宽度` 用 64 位不溢出（不再使用原生 `itemsize`）；
  - U32Str：`cp_count ≤ 剩余字节数`。
- `dumps` 对不支持的类型仍报 `TypeError`（沿用 `fail_type`）。

### 2.7 Array 规范化编码（按 typecode 固定宽度 + little-endian）

v4 不再直接转储 `Array::data` 的原生字节（旧文本协议用 hex 原样转储，受 CPU 字节序与 ABI `sizeof(long)` 影响，跨平台不可读）。改为**按 typecode 的规范固定宽度逐元素写出，统一 little-endian**：

| typecode | 规范宽度（字节） | 说明 |
|---|---|---|
| `b` / `B` | 1 | signed char / unsigned char |
| `h` / `H` | 2 | short，LE |
| `i` / `I` | 4 | int，LE |
| `l` / `L` | **8** | 规范按 LP64 语义固定 8 字节；不受 `sizeof(long)` 影响 |
| `q` / `Q` | 8 | long long，LE |
| `f` | 4 | IEEE-754 binary32，LE |
| `d` | 8 | IEEE-754 binary64，LE |
| `u` | — | 已弃用/不支持，遇到报错 |

- 线上长度 = `element_count × 规范宽度`；`element_count` 仍是 ULEB128 计数前缀。
- **编码**：
  - 若本平台 `arr_itemsize == 规范宽度`、整数为小端、且有符号性一致（`b/B/h/H/i/I/q/Q/b` 等），可整块 `memcpy` 快路径；
  - `l`/`L` 在 LLP64（Windows x64，`sizeof(long)==4`）必须逐元素符号/零扩展到 8 字节再写；
  - `f`/`d` 按 IEEE 位模式写（x86/ARM 均为 IEEE，写 LE 即可）。
- **解码**：
  - 先校验 `element_count ≤ 剩余字节 / 规范宽度`；
  - 逐元素从 LE 读规范宽度，再转成目标平台原生 `Array::data` 表示（必要时截断/扩展）；
  - `l`/`L` 在原生 `sizeof(long)==4` 的平台上，若值超出 32 位范围 → `OverflowError`（值不可表示；与 CPython `array` 赋值越界同型），**不静默截断**；
  - 'f'/'d' 直接按 IEEE 位模式构造。
- 收益：同一 v4 载荷在 x86_64/ARM64、Windows/Linux、大端/小端实现间都能读出相同数值（受目标平台 `array` 原生可表示范围限制的极端值除外）；同时消除“`itemsize` 随 ABI 变化导致数组长度不一致”的问题。

## 3. 实施步骤

### 3.1 `src/core/serialize.cpp`（核心）

**编码器 `SerEnc`**

- 保留：`StrBuf sb`、`gc.freeze` 窗口、`__getstate__` 类型缓存、depth=512。
- 删除文本原语：`put_i64`/`put_u32`/`put_strraw`/`put_hex`/`emit_memo_get`。
- 新增原语：
  - `put_uleb(uint64_t)`、`put_zigzag(int64_t)`；
  - `put_bytes_raw(const void*, uint32_t)`（`sb.need` 预留后原样写）；
  - `put_len_u32(uint32_t)`（ULEB 长度前缀）。
- `enc` 按 §2.2 输出；`pyl_ser_dumps`：
  - 首先 `sb.putc1(vm, 0x04)`；
  - 产物 `pyl_new_bytes(vm, e.sb.p, e.sb.len)`；
  - 返回值类型 `T_BYTES`。
- memo：`SerEnc::memo` 换成开放寻址扁平表（64 槽内联 + 70% 堆扩容 + 指针哈希），首次遇到可变容器/实例才启用；id 仍用插入计数。
- `bytes`/`bytearray`：原样 `put_bytes_raw`；`array`：按 §2.7 规范宽度逐元素写 little-endian（同宽小端整数走整块 memcpy 快路径，`l`/`L` 在 LLP64 逐元素扩展）；`float`：`memcpy` 8 字节；`BigInt`：肢数组；`U32Str`：码点 ULEB。

**解码器 `SerDec`**

- 入参改为 `const char*` + `uint32_t`（来自 `T_BYTES`/`T_BYTEARRAY`），`loads` 拒绝 `T_STR`。
- 首字节必须 `0x04`；新增 `uleb64()`/`uleb32()`/`count()`/`zigzag()` 并做 §2.3/§2.6 校验。
- 容器：
  - List：`pyl_new_list` + `list_reserve(count)` + `PinGuard` + `refs.push_back` + `list_push`；
  - Dict：`pyl_new_dict` + `dict_reserve(pair_count)` + `PinGuard` + `refs.push_back` + `dict_set`；
  - Set/Frozenset：`pyl_new_set(vm, frozen)` + `dict_reserve(st->items, count)` + 对应 `refs` 规则；
  - Tuple：`pyl_new_tuple_n(vm, count)`（新增，`len=0` 分配）→ 逐项填 `items[i]` → 最后置 `len=count`，删除临时 `List`；
  - Array：`pyl_new_array(vm, typecode)` + `arr_reserve(count)` + `size=count`，按 §2.7 从 LE 规范宽度逐元素解码到原生表示；同宽小端可整块 memcpy，`l`/`L` 在 32 位长平台超范围报 `OverflowError`；
  - Bytes/ByteArray：`pyl_new_bytes`/`pyl_new_bytearray` 直接按输入指针构造，**删除临时 `Bytes*` 与 `dec_hex`**；
  - U32Str/Decimal：按 §2.2 直接构造（Decimal 走 `dec_construct`）。
- 类解析：`find_class` 的限定键与裸 qualname 键改 O(1)（见 3.2），唯一后缀扫描保留为 miss 冷路径；保留 8 槽 `cls_cache`。
- 保留 `make_instance` 的构造顺序（无参构造 → `refs.push_back` → 解 state → `__setstate__`）。

**入口与管理 API**

- `pyl_ser_dumps` / `pyl_ser_loads` 签名不变（脚本层 `dumps/loads/register/registry` 名称不变）。
- `loads` 第二参数 `classes` 语义不变（显式表优先、缺省查 `ser_registry`）。

### 3.2 支撑 API（最小新增）

- `src/core/object.cpp` + `src/pyl.h`：
  - `bool dict_get_str_join_view(VM&, Dict*, const char* a, uint32_t an, char sep, const char* b, uint32_t bn, Value* out)`：按 `a<sep>b` 字节序列直接哈希探测，不分配临时 `Str`；供实例限定名/裸名查找。若现实现不便复用内部探测，可先落到 `dict_find_index_str` 等价逻辑，suffix 回退仍线性。
  - `Tuple* pyl_new_tuple_n(VM&, uint32_t n)`：分配 `sizeof(Tuple)+n*Value`、`len=0` 返回，解码填完后置 `len=n`（避免半初始化元组被 traverse）。
- `src/core/u32str.cpp` + `src/pyl.h`：`U32Str* pyl_new_u32str(VM&, const uint32_t* cps, uint32_t n)`（若已有等价构造则复用，设置 `hash/len/data`）。
- 复用现有：`list_reserve`、`dict_reserve`、`pyl_new_bytes`、`pyl_new_bytearray`、`pyl_new_array`/`arr_reserve`、`bi_from_i64`/`bi_canonical`、`dec_to_str`/`dec_construct`。

### 3.3 channel 零拷贝快路径（文档建议 5）

- `serialize.cpp` 增加内部字节入口（不进脚本 API）：
  - `bool pyl_ser_dumps_buf(VM&, Value, char** p, uint32_t* n)`：把编码缓冲所有权交给调用方（调用方 `free`）；
  - `Value pyl_ser_loads_buf(VM&, const char* p, uint32_t n, Dict* classes)`：直接从外部字节解析，不创建 Str/Bytes。
- `src/core/channel.cpp`：
  - `ChanImpl::q` 从 `std::deque<std::string>` 改为持有 malloc 缓冲的消息（移动语义；close/destroy 时释放）；
  - 新增 natives：`__th_send_ser(ch, value)`、`__th_recv_ser(ch, timeout)`、`__th_watch_ser(obj)`、`__th_result_ser(t)`，内部走 `pyl_ser_dumps_buf`/`pyl_ser_loads_buf`；
  - `spawn` 的 `args_ser` 改 bytes/owned buffer（worker 端一次 Bytes 包装）；
  - 旧 `__th_send/__th_recv` 保留给内部原样字节载荷。
- `stdlib/threads.pyl`：
  - `send/try_recv/recv/arecv/ajoin/join` 改用 `__th_*_ser`；
  - `spawn` 用 `serialize.dumps`（bytes）传参；`__th_main` 的 `args` 改为 bytes 交给 `serialize.loads`。
- 约束：`Str`/`Bytes` 载荷内联，脚本层 `dumps` 仍有一次 `StrBuf → Bytes` 拷贝；跨线程零拷贝通过内部 owned-buffer 实现。

### 3.4 测试

- 重写 `tests/suite/185_serialize.pyl`：
  - 断言 `dumps` 返回 `bytes`、首字节 4；
  - 保留全部往返断言（基础类型、BigInt、float、实例、循环引用、共享引用、dict 任意键）；
  - 删除 `print(s[:60])` 与 v3 手工文本坏载荷；坏载荷改 bytes（未知版本/坏 tag/截断 varint/坏引用/尾部多余）。
- 重写 `tests/suite/613_serialize_qualname.pyl`：`startswith('K')`/`'module' in s` 改二进制断言（版本字节、`s.find(b'helper_ser_qual_a')`、往返/注册表）；旧 `'C'` 文本载荷改为 bytes 报错。
- 重写 `tests/suite/614_serialize_perf_paths.pyl`：删除文本 float/hex/长度公式断言；改为往返 + `dumps` 长度上界、`-0.0`/NaN 比特保真、LEB128 边界（±2⁶/±2¹³/±2²⁰/±2²⁷/±2³⁴/i64 极值）、长度 0/127/128/16383/16384；新增 array 规范宽度用例（`l`/`L` 在 LLP64 的 4→8 字节往返、`f`/`d` 位模式、全型码）。
- 新增 `tests/suite/718_serialize_binary.pyl`：精确字节 golden（版本、各 tag、ZigZag、memo 回引、list/tuple/dict count、实例载荷、array 规范 LE 字节）+ 非法输入矩阵。
- `tests/test_all.cpp` 中 serialize 相关回归按新输出更新期望；线程/通道用例（236/240/241/253/329/330/380）作为端到端验收。
- `.out` golden 用 release 构建逐用例捕获确定性输出（打印 `bytes` 的 repr，避免直接输出原始二进制）。

### 3.5 文档

- [标准库说明](../标准库说明.md)：serialize 协议从 v3 文本改为 v4 二进制线格式表（版本字节、tag 表、memo 规则、`dumps` 返回 bytes）。
- 历史优化分析：标注 serialize 侧 5 项建议已落地；`.plc` 侧建议不在本轮范围。

## 4. 性能与体积估算

> 静态估算，最终以 614 + 1 MB bytes/大 BigInt/1 万次 channel 消息基准实测为准。

### 4.1 序列化后大小（相对现文本协议）

| 类型 | 现文本 | v4 二进制 | 变化 |
|---|---|---|---|
| None/True/False | 1 B | 1 B | 持平 |
| 小整数 0/1/42 | 3–4 B | 2 B | −33% ~ −50% |
| 中等整数 ≤2²⁰ | 5–8 B | 3–4 B | −35% ~ −50% |
| i64 极值 | 最长 21 B | 11 B | −48% |
| BigInt（31 位十进制） | ~33 B | ~19–23 B | −30% ~ −42% |
| BigInt（1500 位） | ~1502 B | ~740 B | −51% |
| 随机 float（17 位 repr） | ~20 B | 9 B | −55% |
| “好数” float（0.5/-0.25） | 6 B | 9 B | +50% |
| str（n 字节 ASCII） | n+3 ~ n+6 | n+2 ~ n+3 | −1~3 B/串 |
| bytes / bytearray | 2n+4~6 | n+2~3 | ≈ −50% |
| array | 2n+5（按原生 `itemsize`，hex） | n+3（按规范宽度，LE） | ≈ −50%；`l`/`L` 在 Windows 由原生 4 B 规范为 8 B（该型体积 ×2） |
| Decimal | 文本+4 | 文本+2~3 | −2 B 左右 |
| U32Str | 文本+len | 码点 ULEB | 基本持平；非 ASCII 略小 |
| range | ~10 B | 4–7 B | ≈ −40% |
| list/tuple/set | Σ + 2 B | Σ + 2–4 B | 基本持平（空/单元素可能 +1 B） |
| dict（10 对小整数） | ~62 B | ~42 B | ≈ −32% |
| 实例（短类名） | state+类名+4~6 | state+类名+2~4 | −2 B 左右 |
| memo 回引 | 3–5 B | 2–3 B | −1~2 B |

**典型整体**：
- bytes/bytearray/array 主导：≈ −50%
- 整数/大整数主导：−30% ~ −55%
- 随机浮点主导：−50% ~ −65%；“好数”浮点主导：+30% ~ +50%
- 纯长 ASCII 字符串主导：−1% ~ −3%
- 混合 list/dict/实例消息：−20% ~ −35%
- 极小消息（2–3 个小 int）：−20% ~ −40%

### 4.2 性能

| 操作 | 预计提升 | 原因 |
|---|---|---|
| dumps：bytes/bytearray | 5–10× | hex 查表 → memcpy，体积减半 |
| dumps：array | 3–10×（同宽小端快路径 memcpy；`l`/`L` 在 LLP64 逐元素扩展，约 1.5–3×） | 去 hex + 规范 LE；宽度转换随平台 |
| dumps：整数 | 3–8× | `to_chars` 十进制 → ZigZag+LEB128 |
| dumps：float | 2–5× | `dbl_repr_to` → 8 B memcpy |
| dumps：BigInt | 10×+ | 十进制 `str(v)` → 肢数组 O(n) |
| dumps：str/容器 | 1.3–4× | 长度/数量前缀 + 预留 |
| loads：bytes/bytearray | 5–10× | hex 解码 → memcpy；无临时 Bytes |
| loads：array | 3–10×（同宽 memcpy；`l`/`L` 逐元素扩展/截断检查） | 规范 LE 解码；宽度可能与原生不同 |
| loads：整数/float | 3–8× | varint/定长位模式替代文本解析 |
| loads：list/dict | 1.5–3× | count 前缀 + reserve，免扩容/rehash |
| loads：tuple | ~2× | 按 n 直填，删临时 List |
| loads：实例类解析 | 冷路径 2–5×；热路径持平 | 8 槽缓存已快，miss 改 O(1) |
| memo 表 | 对象密集消息 10–25% | unordered_map 每容器 malloc → 64 槽内联表 |
| channel：小消息 | +20–50% | 去掉 send/recv 两次 GC Str/Bytes 往返 |
| channel：1 KB–1 MB | 1.5–4× | 拷贝次数与文本转换下降，收益随载荷增大 |

**下限与代价**：
- 目标对象（list/dict/实例）的分配无法消除，decode 绝对耗时仍受分配器/GC 限制；
- `dumps` 仍有一次 `StrBuf → Bytes` 拷贝（Bytes 载荷内联）；
- 空/单元素容器可能 +1 B；
- float 固定 8 B 对“好数”体积变大，换取比特精确与速度。

## 5. 验证方案

1. `./build.sh release` → `build/tests.exe`（默认）；再 `set PYLUA_IMMIX=1 && build/tests.exe`（当前 Immix 为 opt-in，两档都须绿）。
2. `"C:\Tools\Git\bin\bash.exe" tools/run_suite_parallel.sh`：4 分片全绿（含 185/613/614/718 与线程/通道 236/240/241/253/329/330/380）。
3. `./build.sh apicheck` → `build/tests.exe`：确认序列化/反序列化无 GC 不变式告警。
4. `./build.sh check`：静态门禁。
5. 手工冒烟：
   - `dumps` 返回 `bytes`、首字节 4；
   - 旧文本/未知版本/截断 varint/坏 tag/尾部多余 → `ValueError`；
   - 循环引用与共享引用 identity 保持；
   - 跨线程 `threads.send/recv/join` 1 万次消息无泄漏/崩溃。
6. 性能抽查（可选）：614 的 2000 实例与 1 MB bytes 路径对比文本基线。

## 6. 风险与边界

- **API 变更**：`dumps` 由 `str` 变 `bytes`；仓库内调用点仅 `stdlib/threads.pyl`（已纳入改动），用户脚本需同步。
- **不做 v3 兼容**（已确认）；`loads` 对旧文本直接报版本/类型错误。
- **`.plc` 不动**：`src/compiler/serial.cpp` 的二进制字节码容器与 `serialize` 模块无关，避免混淆。
- **Decimal 保持文本载荷**：mpd 无稳定二进制序列化，沿用十进制字符串保证精度与跨版本稳定。
- **float 体积代价**：固定 8 B 对短“好数”变大；如后续更重视体积，可评估“可逆 4 B float / 否则 8 B”的变体。
- **array 跨平台**：v4 已规范化为“typecode 固定宽度 + little-endian 元素”（§2.7），跨 CPU/OS/字节序可读；`l`/`L` 规范宽度固定 8 B，在 `sizeof(long)==4` 的平台（Windows LLP64/32 位）上超出原生 32 位范围的值解码报 `OverflowError`（值不可表示），其余类型不受 ABI 影响。
- **channel 零拷贝边界**：跨 VM 无共享堆，`Str/Bytes` 内联；真正零拷贝只通过内部 owned-buffer 接口实现，脚本层 `serialize.dumps/loads` 仍各有一次 GC 对象拷贝。
- **恶意输入**：所有 count 都受剩余字节上界约束，避免解码期巨量预分配；深度、varint 宽度、乘法溢出均有显式校验。
