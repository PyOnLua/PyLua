# aes_gcm_siv 模块设计与使用说明

> 模块名：`aes_gcm_siv`（脚本前端）+ `_aes_gcm_siv.pil`（外置原生插件）
> 算法基线：**RFC 8452 AES-GCM-SIV**（LINE aes-gcm-siv **1.6.0**，vendored 于 `third_party/aes-gcm-siv/`，`MANIFEST.sha256` 锁定）
> 源码：`stdlib/aes_gcm_siv.pyl`、`src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp`、`third_party/aes-gcm-siv/`
> 回归用例：`tests/suite/541_aes_gcm_siv.pyl`、`tests/suite/702_stdlib_round5.pyl`（短密文 `InvalidTag`）
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[多线程使用说明与示例](../多线程使用说明与示例.md)

---

## 1. 定位与设计

### 1.1 功能定位

`aes_gcm_siv` 提供 RFC 8452 定义的 **AES-GCM-SIV** 认证加密（AEAD）：

- **只做 AES-GCM-SIV**：不提供 AES-GCM、AES-CBC、AES-CTR、ChaCha20 等其他密码算法或通用 cipher 抽象；
- **整段 AEAD**：一次调用完成整段明文加密并生成认证标签，或对整段密文认证解密；**无流式/分段更新接口**（无 `update`/`finalize`/分段 AAD）；
- **密钥**：仅支持 16 字节（AES-128）与 32 字节（AES-256）；
- **nonce**：固定 12 字节（96 位）；
- **标签**：固定 16 字节（128 位），输出格式为 **`ciphertext || tag`**（标签附在密文末尾）；
- **AAD**：可选附加认证数据，参与认证但不加密，也不包含在输出中；
- **认证失败**：抛 `aes_gcm_siv.InvalidTag`（`ValueError` 子类）；
- **确定性**：同一 `(key, nonce, data, aad)` 产生相同密文；`nonce` 不随输出附带，调用方需自行保存/传输 `nonce`（以及 AAD，若解密时需要）。

### 1.2 分层架构

```text
业务代码: import aes_gcm_siv
  ▼
stdlib/aes_gcm_siv.pyl             脚本前端
  │  参数类型/长度校验、AESGCMSIV 上下文类、
  │  模块级 encrypt/decrypt 便捷函数、InvalidTag 异常
  ▼
build/Lib/_aes_gcm_siv.pil         外置原生插件（C++ 胶水，ABI v12）
  │  src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp
  │  new(key) → 插件对象（持有 aes_gcmsiv_ctx，已完成 set_key）
  │  obj.encrypt(nonce, data, aad) / obj.decrypt(nonce, ct, aad) / obj.key_size
  │  输出缓冲由 RAII 属主持有并清零；认证失败返回 None，由前端转 InvalidTag
  ▼
third_party/aes-gcm-siv/           LINE aes-gcm-siv 1.6.0（C11，无外部依赖）
  ├─ generic/                        纯软件实现（全平台兜底）
  ├─ x86_64/                         AES-NI + PCLMUL（运行时 cpuid 检测，不支持则回退 generic）
  └─ arm64/                          ARMv8 Crypto（Linux getauxval / macOS sysctl 检测）
```

- 脚本层负责对外 API 形状与错误分类：`TypeError`（类型不符）、`ValueError`（密钥/nonce/明文/AAD 长度非法）、`InvalidTag`（认证失败或密文长度非法）；
- 原生层负责与 vendored C 库交互、密钥上下文生命周期、输出缓冲清零与异常收口；
- 原生插件仅导出 `_aes_gcm_siv.new(key)`，返回带 `encrypt`/`decrypt`/`key_size` 的只读插件对象；
- 业务代码应直接使用 `aes_gcm_siv`，无需直接调用 `_aes_gcm_siv`（原生层直接调用时的类型/参数错误可能表现为 `RuntimeError`）。

### 1.3 vendored 算法库与多架构后端

- 上游：LINE Corporation `aes-gcm-siv` tag **1.6.0**（Apache-2.0；`generic/aes_generic.{c,h}` 另含 Mbed TLS 版权声明）。
- vendored 范围：仅 `include/`、`src/` 与 `LICENSE`；不包含上游测试/示例/Java/Android 工程；`UPSTREAM-README.md` 原样保留供参考。
- **本地修改（仅 `src/utils.c`）**：
  - 删除 `aes_gcmsiv_has_feature()` 内的进程级 `static` 缓存，每次调用重新做 `cpuid`/`getauxval`/`sysctl` 检测；
  - 编译期定义 `USE_ROM_TABLES`，使用只读 AES 表，消除可写表与惰性初始化标志；
  - 目的：**不引入进程级共享可变状态**，同一 `.pil` 可被多个 `threads` VM 同时加载而不互相污染；`MANIFEST.sha256` 锁定修改后的字节，`build.sh` 编译前校验。
- **多架构后端**：

| 目标 | 编译宏 | 运行时行为 |
|---|---|---|
| `x86_64` | `-DUSE_INTRINSICS -DUSE_ROM_TABLES` | AES-NI + PCLMUL；`cpuid` 检测不支持时回退 generic |
| `aarch64` / `arm64` | `-DUSE_INTRINSICS -DUSE_NEON -DUSE_ROM_TABLES -march=armv8-a+crypto` | Linux/Android `getauxval`、macOS `sysctl` 检测；不支持则回退 generic |
| 其它（含 32 位、Windows ARM64） | `-DUSE_ROM_TABLES` | 纯软件 generic 实现 |

- 三个后端算法语义一致；RFC 8452 KAT 与跨长度往返用例覆盖在 `tests/suite/541_aes_gcm_siv.pyl`。

### 1.4 状态、GC 与线程模型

- **无进程级可变状态**：模块级只有只读常量/函数；可变状态都在每个 `AESGCMSIV` 对象持有的原生 `aes_gcmsiv_ctx` 中。
- **上下文生命周期**：`AESGCMSIV(key)` 在构造时初始化上下文并 `set_key`；对象被 GC 回收时原生 `h_free` 调用 `aes_gcmsiv_free` 释放并清零密钥材料。
- **输出缓冲清零**：原生层加解密输出缓冲由 `OutBuf` 属主管理，正常返回/错误/异常路径析构时均先清零再释放（小包使用内联栈缓冲，大包堆分配）。
- **输入缓冲**：调用方传入的 `key`/明文/密文/AAD 不会被模块清零；敏感明文/密钥副本的清零由调用方负责。
- **线程模型**：
  - 上游 C 库契约：`set_key` 完成后，同一 context 的 `encrypt`/`decrypt` 可并发调用；`init`/`set_key`/`free` 不可并发；
  - 本仓约束：插件对象与脚本对象属于单个 VM，**不可跨 `threads` VM 共享**；每个 VM/线程应各自创建 `AESGCMSIV` 对象（或使用模块级函数）；
  - 同一 VM 内脚本单线程执行；不同 VM 的独立对象可并行，互不共享状态。

---

## 2. 接口

### 2.1 常量

| 名称 | 值 | 说明 |
|---|---|---|
| `NONCE_SIZE` | `12` | 固定 nonce 字节数 |
| `TAG_SIZE` | `16` | 固定认证标签字节数 |
| `KEY_SIZES` | `(16, 32)` | 支持的密钥字节数（AES-128 / AES-256） |

### 2.2 异常

| 名称 | 基类 | 说明 |
|---|---|---|
| `InvalidTag` | `ValueError` | 密文认证失败，或密文长度小于 16 / 超过上限（与 `cryptography` 的 `InvalidTag` 同名） |

### 2.3 `AESGCMSIV` 类

```python
aead = aes_gcm_siv.AESGCMSIV(key)
```

| 成员 | 说明 |
|---|---|
| `AESGCMSIV(key)` | 校验 `key` 为 `bytes`/`bytearray` 且长度为 16 或 32；失败抛 `TypeError`/`ValueError`；内部创建并持有原生上下文 |
| `encrypt(nonce, data, aad=b'')` | 加密并认证，返回 `bytes`，长度 `len(data) + 16`（`ciphertext || tag`） |
| `decrypt(nonce, ciphertext, aad=b'')` | 认证并解密，返回明文 `bytes`；认证失败或密文长度非法抛 `InvalidTag` |
| `key_size`（只读属性） | 构造时密钥长度（`16` 或 `32`） |

- 一个 `AESGCMSIV` 实例可重复用于多次 `encrypt`/`decrypt`（固定同一密钥）；需要换密钥时创建新实例。
- 参数校验：
  - `key`、`nonce`、`data`、`ciphertext`、`aad` 只接受 `bytes` 或 `bytearray`（其他类型如 `str`/`memoryview` 抛 `TypeError`，消息形如 `key must be a bytes-like object`）；
  - `key` 长度不在 `(16, 32)` → `ValueError('key must be 16 or 32 bytes')`；
  - `nonce` 长度不是 12 → `ValueError('nonce must be 12 bytes')`；
  - 加密 `data` 超过 `1 << 36` 字节 → `ValueError('plaintext too large')`；`aad` 超过 `1 << 36` 字节 → `ValueError('aad too large')`；
  - 解密 `ciphertext` 长度 `< 16` 或 `> (1 << 36) + 16` → `InvalidTag('ciphertext length out of range')`（不是 `ValueError`）；
  - `aad` 超过 `1 << 36` 字节 → `ValueError('aad too large')`；
  - 认证失败（标签不匹配、nonce/AAD/密文被篡改）→ `InvalidTag('authentication tag mismatch')`。
- 空明文加密输出为 16 字节 tag（例如 `len(encrypt(...)) == 16`）；解密 16 字节密文（tag）得到 `b''`。
- `decrypt` 会先验证标签再返回明文；认证失败时不会返回任何明文（原生层输出缓冲清零并丢弃）。

### 2.4 模块级便捷函数

| 函数 | 等价于 | 说明 |
|---|---|---|
| `encrypt(key, nonce, data, aad=b'')` | `AESGCMSIV(key).encrypt(nonce, data, aad)` | 每次调用新建上下文并设置密钥 |
| `decrypt(key, nonce, ciphertext, aad=b'')` | `AESGCMSIV(key).decrypt(nonce, ciphertext, aad)` | 每次调用新建上下文并设置密钥 |

- 单次加解密使用模块级函数更简洁；需要连续处理多条消息/分块数据时，复用 `AESGCMSIV` 实例可避免重复 `set_key` 开销。

### 2.5 参数与输出速查

| 项 | 规则 |
|---|---|
| 密钥 | `bytes`/`bytearray`，16 或 32 字节 |
| nonce | `bytes`/`bytearray`，固定 12 字节；不随输出附带，调用方保存 |
| 明文 | `bytes`/`bytearray`，长度 `0 .. 2^36` 字节 |
| AAD | `bytes`/`bytearray`，长度 `0 .. 2^36` 字节；默认 `b''`；参与认证、不输出 |
| 密文输入 | `bytes`/`bytearray`，长度 `16 .. 2^36+16` 字节 |
| 加密输出 | `bytes`，`len(ciphertext) == len(data) + 16`，末尾 16 字节为 tag |
| 解密输出 | `bytes`，`len(plaintext) == len(ciphertext) - 16` |
| 错误 | 类型错 `TypeError`；长度/参数错 `ValueError`；认证/密文长度错 `InvalidTag`（`ValueError` 子类） |

---

## 3. 使用示例

### 3.1 RFC 8452 已知向量（空明文）

```python
import aes_gcm_siv

key = bytes.fromhex('01000000000000000000000000000000')   # 16 字节 AES-128
nonce = bytes.fromhex('030000000000000000000000')         # 12 字节
aead = aes_gcm_siv.AESGCMSIV(key)

ct = aead.encrypt(nonce, b'')
print(len(ct), ct.hex())
# 16 dc20e2d83f25705bb49e439eca56de25

pt = aead.decrypt(nonce, ct)
print(pt == b'')          # True
```

同一向量在测试中还有 AES-128/256 的 8/16/32 字节明文、带 AAD、随机密钥等 RFC 8452 §5 KAT（见 `tests/suite/541_aes_gcm_siv.pyl`）。

### 3.2 加密、解密与 AAD

```python
import aes_gcm_siv

key = b'0' * 16                       # 实际使用请用随机密钥（16 或 32 字节）
nonce = b'\x00' * 12                  # 实际使用请用随机 nonce（12 字节）
aad = b'header:v1'

ct = aes_gcm_siv.encrypt(key, nonce, b'hello world', aad)
print(len(ct))                        # 27 = 11 + 16
print(aes_gcm_siv.decrypt(key, nonce, ct, aad))   # b'hello world'

# 复用上下文（同一密钥处理多条消息）
aead = aes_gcm_siv.AESGCMSIV(key)
print(aead.key_size)                  # 16
for msg in (b'a', b'b', b'c'):
    c = aead.encrypt(nonce, msg)
    assert aead.decrypt(nonce, c) == msg
print('ok')
```

- `aad` 必须与加密时完全一致；解密时 AAD 不同会抛 `InvalidTag`；
- `nonce` 必须与加密时一致；不同 nonce 解密也会 `InvalidTag`；
- 实际协议中把 `nonce` 与密文一起存储/传输（例如 `nonce || ciphertext || tag`），AAD 可放协议头/上下文等需认证但不加密的字段。

### 3.3 篡改检测与错误处理

```python
import aes_gcm_siv

key = b'0' * 16
nonce = b'\x00' * 12
aad = b'hdr'
ct = aes_gcm_siv.encrypt(key, nonce, b'secret', aad)

# 1) 篡改密文/标签
tampered = bytearray(ct)
tampered[-1] ^= 0x01
try:
    aes_gcm_siv.decrypt(key, nonce, bytes(tampered), aad)
except aes_gcm_siv.InvalidTag:
    print('tampered: InvalidTag')

# 2) 错误 AAD / nonce
try:
    aes_gcm_siv.decrypt(key, nonce, ct, b'other')
except aes_gcm_siv.InvalidTag:
    print('wrong aad: InvalidTag')

try:
    aes_gcm_siv.decrypt(key, b'\x00' * 11 + b'\x01', ct, aad)
except aes_gcm_siv.InvalidTag:
    print('wrong nonce: InvalidTag')

# 3) 密文短于 16 字节 → InvalidTag（不是 ValueError）
try:
    aes_gcm_siv.decrypt(key, nonce, b'short')
except aes_gcm_siv.InvalidTag as e:
    print('short:', type(e).__name__, e)

# 4) 密钥/nonce/类型错误
try:
    aes_gcm_siv.AESGCMSIV(b'0' * 15)
except ValueError as e:
    print('bad key:', e)                 # key must be 16 or 32 bytes

try:
    aes_gcm_siv.AESGCMSIV('key')
except TypeError as e:
    print('bad type:', e)                # key must be a bytes-like object

try:
    aes_gcm_siv.encrypt(key, b'\x00' * 11, b'x')
except ValueError as e:
    print('bad nonce:', e)               # nonce must be 12 bytes

print(issubclass(aes_gcm_siv.InvalidTag, ValueError))   # True
```

### 3.4 `bytearray` 输入与模块级函数

```python
import aes_gcm_siv

key = bytearray(b'1' * 32)       # AES-256
nonce = bytearray(b'2' * 12)
pt = bytearray(b'not a secret, just a test')
aad = bytearray(b'aad')

ct = aes_gcm_siv.encrypt(key, nonce, pt, aad)
print(type(ct).__name__, len(ct) == len(pt) + 16)   # bytes True
assert aes_gcm_siv.decrypt(key, nonce, ct, aad) == pt
```

- `bytes`/`bytearray` 都可作为输入；输出恒为 `bytes`。
- `memoryview`、`str`、`int` 等不接受，抛 `TypeError`。

### 3.5 随机 nonce 与安全用法建议

```python
import secrets
import aes_gcm_siv

key = secrets.token_bytes(32)        # 16 或 32 字节密钥
nonce = secrets.token_bytes(aes_gcm_siv.NONCE_SIZE)   # 12 字节随机 nonce
aad = b'v1|user=42'

ct = aes_gcm_siv.encrypt(key, nonce, b'payload', aad)
packet = nonce + ct                  # 示例封装：nonce || ciphertext || tag
# 解密方拆分：
nonce2, ct2 = packet[:12], packet[12:]
assert aes_gcm_siv.decrypt(key, nonce2, ct2, aad) == b'payload'
```

- GCM-SIV 对 nonce 误用有较强鲁棒性，但仍应使用唯一/随机 nonce，避免同一密钥下重复 nonce 带来风险；
- `nonce` 不在密文输出中，必须与密文一起保存/传输；
- 密钥应通过 `secrets`/安全随机源生成并妥善保管，不要硬编码；
- `InvalidTag` 只说明认证失败，不应向对端泄露解密细节；
- 模块内部会清零加解密输出缓冲；应用层持有的密钥/明文/临时缓冲请在用完后自行清理（本仓无内建 `secure_zero` 公共 API）。

---

## 4. 限制与注意事项

1. **仅 RFC 8452 AES-GCM-SIV**：没有 AES-GCM、AES-CBC、AES-CTR、ChaCha20 等通用 cipher API；不是通用加密库。
2. **固定参数**：`key` 仅 16/32 字节（无 24 字节 AES-192）；`nonce` 固定 12 字节；`tag` 固定 16 字节；不支持自定义 nonce/tag 长度。
3. **无流式/分段接口**：每次 `encrypt`/`decrypt` 处理整段数据；没有 `update`/`finalize`/增量 AAD；大消息需一次性放入内存（上限 `2^36` 字节，实际受内存限制）。
4. **输入类型限制**：只收 `bytes`/`bytearray`；不接受 `memoryview`、`str`、`int` 等（`TypeError`）。
5. **密文长度错误分类**：解密输入短于 16 字节或超过 `2^36+16` 字节抛 `InvalidTag`（不是 `ValueError`），与 `cryptography` 行为对齐；加密侧超长明文抛 `ValueError`。
6. **输出格式固定**：`encrypt` 返回 `ciphertext || tag`（标签在末尾 16 字节）；`nonce`/`aad` 不包含在输出中，调用方自行封装。
7. **认证失败语义**：`decrypt` 认证失败抛 `InvalidTag`，不返回明文；原生层认证失败返回 `None` 由前端转换；输出缓冲在失败路径清零。
8. **模块级函数开销**：`encrypt`/`decrypt` 每次调用都会新建 `AESGCMSIV` 并执行 `set_key`；重复使用同一密钥请复用 `AESGCMSIV` 实例。
9. **线程/VM 限制**：对象属于单个 VM，不可跨 `threads` VM 共享；每个 VM 创建自己的上下文。上游 C 库允许已 `set_key` 的上下文并发加解密，但本仓脚本对象不跨 VM 传递。
10. **无密钥派生/管理**：模块只做 AEAD；不提供 PBKDF2/HKDF/密钥轮换/密钥封装；请结合 `secrets` 或上层协议管理密钥。
11. **无算法版本协商/头部**：密文不携带版本/算法/nonce/AAD 信息；协议层需自行设计版本化封装并认证这些元数据（可放入 AAD）。
12. **外置插件**：依赖 `build/Lib/_aes_gcm_siv.pil`；`embed` 单文件构建不包含该插件，`import aes_gcm_siv` 会报 `ImportError`。需要时保留外置插件与 `Lib` 目录。
13. **vendored 许可**：`third_party/aes-gcm-siv/` 为 Apache-2.0（含 Mbed TLS 声明）；分发含 `_aes_gcm_siv.pil` 的产物时需一并附上该目录的 `LICENSE`。
14. **后端差异**：x86_64（AES-NI+PCLMUL）、arm64（NEON Crypto）与 generic 输出逐字节一致；具体性能随 CPU 特性与后端变化；Windows ARM64 走 generic；特性检测每次上下文初始化重新执行（无进程级缓存）。

---

## 5. 构建、分发与验证

### 5.1 构建与分发

- 原生插件：`build/Lib/_aes_gcm_siv.pil`（C++ 胶水 + vendored C 源，ABI v12）；脚本前端：`stdlib/aes_gcm_siv.pyl`。
- 修改 `src/ext/aes_gcm_siv/`、`third_party/aes-gcm-siv/` 或 ABI 头后重建插件：

```bash
PIL=_aes_gcm_siv ./build.sh release
```

- `build.sh` 编译前会按 `third_party/aes-gcm-siv/MANIFEST.sha256` 校验 vendored 源码；不要直接改动 `third_party/` 内文件而不更新 manifest。
- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。
- 发布产物若包含 `_aes_gcm_siv.pil`，请随附 `third_party/aes-gcm-siv/LICENSE`。

### 5.2 验证状态与命令

离线用例：

- `tests/suite/541_aes_gcm_siv.pyl`：RFC 8452 §5 KAT（AES-128/256、空/8/16/32 字节、AAD、随机密钥向量）、0/1/15/16/17/63/64/65/127/128/1000 字节往返、`bytearray` 输入、模块级/类两条路径、非法 key/nonce/类型、密文短于 tag、篡改/错 nonce/错 AAD → `InvalidTag`。
- `tests/suite/702_stdlib_round5.pyl`：短密文 `InvalidTag` 回归（`aes_gcm_siv.decrypt(..., b'short')`）。

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\541_aes_gcm_siv.pyl
build\pylua.exe tests\suite\702_stdlib_round5.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过。
- 性能基准（与 OpenSSL/cryptography 对比）未在本轮文档中固化；不同 CPU 后端（AES-NI/PCLMUL、NEON、generic）性能不同。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)（`aes_gcm_siv` 在标准库三层架构中的位置）
- [已知问题](../已知问题.md)（`aes_gcm_siv` 条目：能力边界、embed 缺失、许可）
- [多线程使用说明与示例](../多线程使用说明与示例.md)（`threads` 多 VM 模型；对象不可跨 VM 共享）
- [使用说明](../使用说明.md)（外置 `.pil` 插件与模块总览）
- [子模块索引](README.md)
- 源码：`stdlib/aes_gcm_siv.pyl`、`src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp`、`third_party/aes-gcm-siv/README.md`、`third_party/aes-gcm-siv/include/aes_gcmsiv.h`
- 用例：`tests/suite/541_aes_gcm_siv.pyl`、`tests/suite/702_stdlib_round5.pyl`
