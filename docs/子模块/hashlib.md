# hashlib 模块设计与使用说明

> 模块名：`hashlib`（脚本前端 `stdlib/hashlib.pyl`）+ `_hashlib.pil`（外置原生插件）
> 算法底座：vendored 内置 C 实现（`third_party/hashlib/`，`MANIFEST.sha256` 锁定）+ 运行期可选动态加载的 **OpenSSL 3.x `libcrypto`**（EVP 后端）
> 源码：`stdlib/hashlib.pyl`、`src/ext/hashlib/hashlib_core.cpp`、`third_party/hashlib/`
> 回归用例：`tests/suite/519_hashlib.pyl`、`692_hashlib_update_args.pyl`、`792_audit_hashlib_pbkdf2.pyl`、`961_hashlib_openssl_backend.pyl`
> 相关：[hmac 说明](../标准库说明.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[子模块索引](README.md)

---

## 1. 定位与设计

### 1.1 功能定位

`hashlib` 提供 CPython `hashlib` 接口级子集：

- 哈希算法：**MD5、SHA1、SHA224、SHA256、SHA384、SHA512**；
- 接口：`new()`、`md5()`、`sha1()`、`sha224()`、`sha256()`、`sha384()`、`sha512()`、`pbkdf2_hmac()`、`file_digest()`、`algorithms_guaranteed`、`algorithms_available`；
- 哈希对象：`update()`、`digest()`、`hexdigest()`、`copy()`、`name`、`digest_size`、`block_size`；
- 密钥派生：`pbkdf2_hmac()`（RFC 8018 PBKDF2-HMAC）。

**不支持**：`sha3_*`、`shake_*`、`blake2b/blake2s`、`scrypt`；不接收 `str` 或任意 buffer 协议对象（仅 `bytes`/`bytearray`）；`usedforsecurity` 参数被接受但当前不生效；`algorithms_available` 与 `algorithms_guaranteed` 相同（都是上述 6 种）。

### 1.2 分层架构

```text
业务代码: import hashlib
  ▼
stdlib/hashlib.pyl                脚本前端（API 形状与参数校验）
  │  new / md5 / sha1 / sha224 / sha256 / sha384 / sha512 /
  │  pbkdf2_hmac / file_digest / algorithms_guaranteed / algorithms_available
  │  _Hash 包装：类型校验 + name/digest_size/block_size 只读属性
  ▼
build/Lib/_hashlib.pil            外置原生插件（C++ 胶水 + 内置 C 哈希 + 可选 OpenSSL，ABI v12）
  │  src/ext/hashlib/hashlib_core.cpp
  │  导出：new(name)、hmac_new(name, key, msg=None)、
  │        pbkdf2_hmac(name, password, salt, iterations, dklen)、
  │        algorithms()、backend()、openssl_version()
  │  哈希对象：update/digest/hexdigest/copy/name/digest_size/block_size
  ▼
后端（二选一，输出逐字节一致）：
  ├─ builtin：third_party/hashlib/{md5,sha1,sha256,sha512}.c（vendored，MANIFEST 锁定）
  └─ openssl：运行期动态加载 libcrypto 3.x，使用 EVP_MD_CTX / EVP_Digest* /
              PKCS5_PBKDF2_HMAC（不链接 OpenSSL、不依赖 OpenSSL 头件）
```

- **脚本层**负责 CPython 形状、名称归一、输入类型检查、`file_digest` 分块读取、`pbkdf2_hmac` 参数校验；`_Hash` 包装原生对象并暴露只读属性。
- **原生层**实现流式哈希状态、复制、摘要输出、原生 HMAC（`hmac_new`，供 `hmac` 模块使用）、原生 PBKDF2（长 key/多块/性能优化）以及双后端选择。
- **双后端自动选择**：
  - 引用 `_hashlib` 时执行一次探测（`std::call_once`，进程内一次）：按候选名动态加载 `libcrypto`（Windows：`libcrypto-3-x64.dll` / `libcrypto-3-arm64.dll` / `libcrypto-3.dll`，优先 `.pil` 同目录；POSIX：`libcrypto.so.3` / `libcrypto.so`），解析 `EVP_MD_CTX_new/free/copy_ex`、`EVP_DigestInit_ex/Update/Final_ex`、`EVP_md5/sha1/sha224/sha256/sha384/sha512`、`PKCS5_PBKDF2_HMAC`、`ERR_*`、`OpenSSL_init_crypto` 等符号，并探测算法是否可用；
  - 库缺失、符号不全或算法不可用：**静默回退内置实现**，不报错；
  - 设置环境变量 `PYLUA_HASHLIB_BACKEND=builtin` 可强制使用内置实现（必须在首次探测/导入 `_hashlib` 前设置）；其他值按默认自动探测处理；
  - 两个后端输出逐字节一致；OpenSSL 后端性能通常更好。
- **状态与资源**：
  - 每个哈希对象持有独立原生哈希状态（内置结构体或 `EVP_MD_CTX`）；GC 时释放；`copy()` 深拷贝状态；
  - 摘要/PBKDF2/HMAC 中的敏感中间缓冲由原生 `SecureBuf`/属主管理并在作用域结束/异常展开时清零；
  - 进程级仅有一次性的 OpenSSL 探测结果与函数表（`call_once` 保护）；无每 VM 之外的可变哈希状态；
  - 哈希对象属于单个 VM，不可跨 `threads` VM 共享。
- **加载与分发**：`_hashlib.pil` 是外置插件；`embed` 单文件构建不包含它，此时 `import hashlib` 失败；`embed-kit` 当前自动随包只复制 `_ctypes.pil`，使用 `hashlib` 需自行把 `build/Lib/_hashlib.pil` 随包携带。

---

## 2. 接口

### 2.1 模块级常量

| 名称 | 值 |
|---|---|
| `algorithms_guaranteed` | `frozenset({'md5', 'sha1', 'sha224', 'sha256', 'sha384', 'sha512'})` |
| `algorithms_available` | 同 `algorithms_guaranteed`（两者同一集合） |

### 2.2 构造哈希对象

| 接口 | 说明 |
|---|---|
| `new(name, data=b'', **kwargs)` | 按算法名创建哈希对象；`name` 必须为 `str`，大小写不敏感并忽略 `-`/`_`（如 `'SHA-256'`、`'sha_256'` → `sha256`）；未知算法抛 `ValueError('unsupported hash type ...')` |
| `md5(data=b'', **kwargs)` | `new('md5', data)` |
| `sha1(data=b'', **kwargs)` | `new('sha1', data)` |
| `sha224(data=b'', **kwargs)` | `new('sha224', data)` |
| `sha256(data=b'', **kwargs)` | `new('sha256', data)` |
| `sha384(data=b'', **kwargs)` | `new('sha384', data)` |
| `sha512(data=b'', **kwargs)` | `new('sha512', data)` |

- `data` 可选，默认 `b''`；只接受 `bytes`/`bytearray`：
  - `str` 抛 `TypeError('Strings must be encoded before hashing')`；
  - 其他类型（`memoryview`、`int`、`None` 等）抛 `TypeError('object supporting the buffer API required')`。
- `**kwargs` 被接受但忽略（例如 `usedforsecurity=False` 可传但不改变行为；`md5`/`sha1` 不会被 FIPS 策略禁用）。
- 返回值是 `_Hash` 包装对象，提供统一方法/属性。

### 2.3 哈希对象方法/属性

| 成员 | 说明 |
|---|---|
| `update(data)` | 追加数据；只接受 `bytes`/`bytearray`（`str` 抛 `TypeError`）；可多次调用；空数据安全 |
| `digest()` | 返回当前摘要的 `bytes`；不消耗/不重置状态（可重复调用） |
| `hexdigest()` | 返回小写十六进制摘要 `str`；不消耗状态 |
| `copy()` | 返回独立副本；修改副本不影响原对象（反之亦然） |
| `name`（只读） | 归一化算法名（`'md5'`/`'sha1'`/`'sha224'`/`'sha256'`/`'sha384'`/`'sha512'`） |
| `digest_size`（只读） | 摘要字节数：MD5 16、SHA1 20、SHA224 28、SHA256 32、SHA384 48、SHA512 64 |
| `block_size`（只读） | 内部块大小：MD5/SHA1/SHA224/SHA256 64 字节；SHA384/SHA512 128 字节 |

- `digest()`/`hexdigest()` 调用后可继续 `update()`，状态接着累计；`copy()` 可基于中间状态分叉计算不同消息（`519_hashlib.pyl`、`961_hashlib_openssl_backend.pyl` 覆盖）。
- 哈希对象不提供 `__enter__/__exit__`、`block_size` 修改等额外接口；`copy()` 返回同类型对象。
- 大消息可分块 `update()`，内嵌 NUL 字节完全支持（二进制安全）。

### 2.4 `pbkdf2_hmac`

```python
pbkdf2_hmac(hash_name, password, salt, iterations, dklen=None)
```

| 参数 | 要求 |
|---|---|
| `hash_name` | 同 `new()`：`str`，支持 6 种算法，大小写/分隔符归一 |
| `password` / `salt` | `bytes` 或 `bytearray`；其他类型（含 `str`）抛 `TypeError` |
| `iterations` | `int` 且 `>= 1`；`0`/负数抛 `ValueError('iteration value must be greater than 0.')`；非整数抛 `TypeError` |
| `dklen` | 缺省（`None`）为所选算法摘要长度；否则必须为 `int` 且 `> 0`（`<= 0` 抛 `ValueError('key length must be greater than 0.')`，非整数抛 `TypeError`） |

- 返回 `bytes`，长度 `dklen`；支持 `dklen` 大于摘要长度（多块派生）及长 password（超过块大小时先哈希）。
- 原生实现：OpenSSL 后端可用时走 `PKCS5_PBKDF2_HMAC`；内置后端用优化 HMAC 循环（预计算 ipad/opad 基态，每轮仅复制+更新）；敏感中间缓冲清零。
- 常用向量见 §3.3；大 `iterations` 是 CPU 密集操作，会阻塞当前 VM 线程。

### 2.5 `file_digest`

```python
file_digest(fileobj, digest)
```

- `digest` 可为：
  - 算法名字符串（`'sha256'` 等），内部 `new(digest)`；
  - 可调用构造器（如 `hashlib.sha1`、`lambda: hashlib.new('sha256')`），内部调用 `digest()` 创建哈希对象；
  - 其他类型抛 `TypeError('digest must be a string or a callable')`。
- 循环 `fileobj.read(262144)`（256 KiB 分块）直到读到空块，逐块 `h.update(chunk)`；返回最终的哈希对象（可再 `hexdigest()`/`digest()`）。
- 文件对象需提供 `read(size)`；读错误或 `update` 错误按原异常传播；空文件返回空内容的摘要。

### 2.6 原生 `_hashlib` 低层接口

`_hashlib` 是原生插件模块（不是 CPython `_hashlib` 的完整面），供 `hashlib` 前端与 `hmac` 使用；业务代码通常不直接使用：

| 成员 | 说明 |
|---|---|
| `new(name)` | 返回原生哈希对象（`update`/`digest`/`hexdigest`/`copy`/`name`/`digest_size`/`block_size`）；名称同 `new()` 归一；错误多为 `RuntimeError` |
| `hmac_new(name, key, msg=None)` | 原生 HMAC 对象（RFC 2104）：`name` 为算法名，`key` 为 `bytes`，`msg` 可为 `None`/`bytes`；返回对象有 `update`/`digest`/`hexdigest`/`copy`/`name`（`'hmac-<alg>'`）/`digest_size`/`block_size` |
| `pbkdf2_hmac(name, password, salt, iterations, dklen)` | 原生 PBKDF2 实现（OpenSSL `PKCS5_PBKDF2_HMAC` 或内置） |
| `algorithms()` | 返回 6 种算法名列表 |
| `backend()` | 返回当前探测结果 `'openssl'` 或 `'builtin'` |
| `openssl_version()` | OpenSSL 后端返回版本字符串（如 `'OpenSSL 3.5.9 ...'`），内置后端返回 `None` |

- `_hashlib` 直接对象的 `update()` 缺参/错类型会抛 `RuntimeError`（`692_hashlib_update_args.pyl`），而 `hashlib` 前端 `_Hash.update()` 先做类型检查抛 `TypeError`；业务代码应使用 `hashlib`。
- `hmac` 脚本模块在算法属于 6 种支持范围时优先调用 `_hashlib.hmac_new`，否则回退纯脚本 RFC 2104 实现；因此 `hmac.new(..., hashlib.sha256)` 通常走原生加速。

---

## 3. 使用示例

以下输出与 CPython 3.15.2 对拍一致（见 `519_hashlib.pyl`、`961_hashlib_openssl_backend.pyl`）。

### 3.1 一次性摘要与 `new`

```python
import hashlib

print(hashlib.md5(b'').hexdigest())
# d41d8cd98f00b204e9800998ecf8427e
print(hashlib.md5(b'abc').hexdigest())
# 900150983cd24fb0d6963f7d28e17f72
print(hashlib.sha1(b'abc').hexdigest())
# a9993e364706816aba3e25717850c26c9cd0d89d
print(hashlib.sha224(b'abc').hexdigest())
# 23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7
print(hashlib.sha256(b'abc').hexdigest())
# ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
print(hashlib.sha384(b'abc').hexdigest())
# cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7
print(hashlib.sha512(b'abc').hexdigest())
# ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f

print(hashlib.sha256(bytearray(b'abc')).hexdigest())
# ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
print(hashlib.new('SHA-256', b'abc').hexdigest())
# ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
print(hashlib.new('MD5', b'abc').hexdigest())
# 900150983cd24fb0d6963f7d28e17f72

print(hashlib.md5(b'abc').name, hashlib.md5().digest_size, hashlib.sha512().block_size)
# md5 16 128
print(hashlib.md5(b'abc', usedforsecurity=False).hexdigest())
# 900150983cd24fb0d6963f7d28e17f72（usedforsecurity 被接受但不生效）
```

### 3.2 增量更新、`copy` 与重复摘要

```python
import hashlib

h = hashlib.sha256()
h.update(b'ab')
h.update(b'c')
print(h.hexdigest())          # ba7816bf...f20015ad
print(h.digest().hex())       # 同上（digest 不消耗状态）

c = h.copy()
c.update(b'd')
print(h.hexdigest())          # ba7816bf...f20015ad（原对象不变）
print(c.hexdigest())          # 88d4266fd4e6338d13b845fcf289579d209c897823b9217da3e161936f031589

h.update(b'd')                # digest 后继续 update
print(h.hexdigest() == c.hexdigest())   # True
```

- `digest()`/`hexdigest()` 可重复调用，不重置内部状态；`copy()` 得到独立副本。
- 分块大小任意（包括 0 字节、内嵌 NUL、跨 55/56/63/64/111/112/127/128 等填充边界），结果与一次性输入一致。

### 3.3 `pbkdf2_hmac`

```python
import hashlib

print(hashlib.pbkdf2_hmac('sha1', b'password', b'salt', 1, 20).hex())
# 0c60c80f961f0e71f3a9b524af6012062fe037a6
print(hashlib.pbkdf2_hmac('sha1', b'password', b'salt', 2, 20).hex())
# ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957
print(hashlib.pbkdf2_hmac('sha256', b'password', b'salt', 2, 32).hex())
# ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43
print(hashlib.pbkdf2_hmac('sha256', b'password', b'salt', 2).hex())
# ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43（默认 dklen=32）

# 长 key / 多块 dklen / 空 password·salt
print(hashlib.pbkdf2_hmac('sha256', b'k' * 200, b's', 2, 32).hex())
# c80c12288412427fd9f1d34a147eb3dc75eab1fb420fa7f9255a958597f4cdb8
print(hashlib.pbkdf2_hmac('sha256', b'', b'', 1, 32).hex())
# f7ce0b653d2d72a4108cf5abe912ffdd777616dbbb27a70e8204f3ae2d0f6fad
```

错误示例：

```python
hashlib.pbkdf2_hmac('sha1', b'p', b's', 0, 20)       # ValueError
hashlib.pbkdf2_hmac('sha1', 'p', b's', 1, 20)        # TypeError
hashlib.pbkdf2_hmac('sha256', b'p', b's', 1, 0)      # ValueError
hashlib.pbkdf2_hmac('sha256', b'p', b's', '1')       # TypeError
hashlib.pbkdf2_hmac('nope', b'p', b's', 1)           # ValueError
```

### 3.4 `file_digest`

```python
import hashlib
import io

print(hashlib.file_digest(io.BytesIO(b'abc'), 'sha256').hexdigest())
# ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
print(hashlib.file_digest(io.BytesIO(b'abc'), hashlib.sha1).hexdigest())
# a9993e364706816aba3e25717850c26c9cd0d89d
```

- 也可传自定义构造器：`hashlib.file_digest(f, lambda: hashlib.new('sha512'))`。
- 对真实文件：`with open('data.bin', 'rb') as f: print(hashlib.file_digest(f, 'sha256').hexdigest())`。

### 3.5 后端探测与强制内置实现

```python
import _hashlib

print(_hashlib.backend())          # 'openssl' 或 'builtin'
print(_hashlib.openssl_version())  # OpenSSL 后端：如 'OpenSSL 3.5.9 ...'；内置：None
print(_hashlib.algorithms())
# ['md5', 'sha1', 'sha224', 'sha256', 'sha384', 'sha512']
```

强制内置后端（需在进程首次导入 `_hashlib` 前设置环境变量；Windows cmd 示例）：

```bat
set "PYLUA_HASHLIB_BACKEND=builtin"
build\pylua.exe tests\suite\961_hashlib_openssl_backend.pyl
```

```python
# 在设置 PYLUA_HASHLIB_BACKEND=builtin 的进程中：
import _hashlib
print(_hashlib.backend())          # builtin
print(_hashlib.openssl_version())  # None
# 摘要与 OpenSSL 后端逐字节一致
```

- 环境变量只在 `_hashlib` 首次探测时读取一次（`call_once`）；同一进程内运行中修改环境变量不会切换后端。
- 未设置或设置为其他值时默认自动探测：有可用 OpenSSL 3.x `libcrypto` 就用 EVP，否则回退内置实现。
- OpenSSL 后端不链接 OpenSSL，也不要求安装 OpenSSL 头件/导入库；仅运行期动态加载 `libcrypto`。

### 3.6 与 `hmac` 配合

```python
import hashlib
import hmac

print(hmac.new(b'key', b'msg', hashlib.sha256).hexdigest())
# 2d93cbc1be167bcb1637a4a23cbff01a7878f0c50ee833954ea5221bb1b8c628
hm = hmac.new(b'key', digestmod=hashlib.sha512)
hm.update(b'msg')
print(hm.hexdigest() == hmac.new(b'key', b'msg', hashlib.sha512).hexdigest())  # True
```

- `hmac` 模块对 6 种支持的算法优先使用 `_hashlib.hmac_new` 原生 HMAC；不支持算法（如 `sha3_256`）会按 `ValueError` 报错。
- `hashlib` 本身不提供 `compare_digest`；常数时间比较请使用 `hmac.compare_digest`。

### 3.7 错误处理

```python
import hashlib

hashlib.md5('abc')                     # TypeError：Strings must be encoded before hashing
hashlib.md5().update('abc')            # TypeError
hashlib.new('nope')                    # ValueError：unsupported hash type nope
hashlib.new(123)                       # TypeError：name must be a string
hashlib.md5().update(memoryview(b'x')) # TypeError：object supporting the buffer API required
```

- 哈希对象/`pbkdf2_hmac` 的输入类型错误为 `TypeError`，算法名/参数值错误为 `ValueError`；原生 `_hashlib` 直接调用时部分错误为 `RuntimeError`（内部接口，不推荐直接使用）。

---

## 4. 限制与注意事项

1. **算法子集**：仅 `md5`、`sha1`、`sha224`、`sha256`、`sha384`、`sha512`；不支持 `sha3_*`、`shake_*`、`blake2b/blake2s`、`scrypt`；`algorithms_available` 与 `algorithms_guaranteed` 相同。
2. **输入类型限制**：哈希与 PBKDF2 只收 `bytes`/`bytearray`（不接收 `str`、`memoryview` 或任意 buffer 协议对象）；`str` 必须先 `.encode()`。
3. **`usedforsecurity` 不生效**：`new`/`md5`/`sha*` 接受 `**kwargs` 但忽略；`md5`/`sha1` 不会被禁用；若需要合规策略请在上层自行限制算法。
4. **`pbkdf2_hmac` 参数限制**：`iterations >= 1`、`dklen > 0`（脚本层对 `dklen=0` 也抛 `ValueError`）；`password`/`salt` 必须 `bytes`/`bytearray`；无 `scrypt`。
5. **双后端与输出**：内置实现与 OpenSSL EVP 输出逐字节一致；`backend()` 返回 `'openssl'` 或 `'builtin'`，`openssl_version()` 在内置后端返回 `None`；OpenSSL 库缺失/符号不全/算法不可用时静默回退内置实现，不影响功能。
6. **`PYLUA_HASHLIB_BACKEND=builtin`**：仅在首次探测（首次导入 `_hashlib`）前设置才有效；设置为其他值按默认自动探测；探测结果进程内缓存一次（`call_once`）。
7. **OpenSSL 动态加载**：不链接 OpenSSL、不依赖头件；Windows 候选 `libcrypto-3-x64.dll`/`libcrypto-3-arm64.dll`/`libcrypto-3.dll`，POSIX 候选 `libcrypto.so.3`/`libcrypto.so`；优先 `.pil` 同目录；加载成功后句柄进程常驻不卸载。
8. **原生 `_hashlib` 低层差异**：直接调用 `_hashlib.new(...).update()` 的错误（缺参/类型错）抛 `RuntimeError`（`692_hashlib_update_args.pyl`）；`hashlib` 前端先校验并抛 `TypeError`。业务代码应使用 `hashlib`。
9. **外置插件依赖**：`_hashlib.pil` 为外置构建产物；`embed` 单文件构建不包含它，`import hashlib` 会失败；`embed-kit` 当前自动随包仅 `_ctypes.pil`，使用 `hashlib` 需自行携带 `build/Lib/_hashlib.pil`。
10. **哈希对象生命周期**：`digest()`/`hexdigest()` 不消耗状态，可重复调用；`copy()` 后两对象独立；哈希对象不可跨 `threads` VM 共享；原生对象 GC 释放。
11. **`file_digest` 行为**：按 256 KiB 分块读取；`digest` 参数只接受字符串或可调用构造器；返回哈希对象而非摘要字符串；`fileobj` 需提供 `read(size)`。
12. **性能与阻塞**：大消息、大 `iterations` PBKDF2 为 CPU 密集操作，会阻塞当前 VM 线程；OpenSSL 后端通常更快但输出一致；`pbkdf2_hmac` 已下沉原生实现（`792_audit_hashlib_pbkdf2.pyl` 覆盖 5000 轮性能门槛）。
13. **安全提示**：MD5/SHA1 已不适合抗碰撞场景（仅兼容/校验用途）；密码存储请使用足够迭代次数的 `pbkdf2_hmac` 并配合随机盐；`hashlib` 不提供常数时间比较，请用 `hmac.compare_digest`；`hmac` 模块与 `hashlib` 共享算法支持范围。

---

## 5. 构建与验证

### 5.1 构建

```bash
PIL=_hashlib ./build.sh release
```

- 原生插件：`build/Lib/_hashlib.pil`（`src/ext/hashlib/hashlib_core.cpp` + vendored `third_party/hashlib/{md5,sha1,sha256,sha512}.c`，ABI v12）；脚本前端：`stdlib/hashlib.pyl`。
- `build.sh` 编译前按 `third_party/hashlib/MANIFEST.sha256` 校验 vendored 源；OpenSSL 后端为运行期动态加载，无需链接/头文件。
- ABI 升级时需 `PIL=all` 重建全部 `.pil`。

### 5.2 验证状态与命令

离线用例：

```text
519_hashlib.pyl                 MD5/SHA1/SHA224/SHA256/SHA384/SHA512 向量、
                                填充边界（55/56/63/64/111/112/127/128/1000）、
                                增量/copy/digest 后继续 update、new 名称归一、
                                pbkdf2_hmac 向量、file_digest、错误路径
692_hashlib_update_args.pyl     native update 缺参/str/int 报错回归
792_audit_hashlib_pbkdf2.pyl    pbkdf2 长 key/多块/空 dklen/错误参数/5000 轮性能门槛
961_hashlib_openssl_backend.pyl OpenSSL/builtin 双后端探测、向量一致、增量/copy/
                                大块分片/NUL、hmac_new、pbkdf2、file_digest、
                                PYLUA_HASHLIB_BACKEND=builtin 强制后端
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\519_hashlib.pyl
build\pylua.exe tests\suite\692_hashlib_update_args.pyl
build\pylua.exe tests\suite\792_audit_hashlib_pbkdf2.pyl
build\pylua.exe tests\suite\961_hashlib_openssl_backend.pyl
set "PYLUA_HASHLIB_BACKEND=builtin"
build\pylua.exe tests\suite\961_hashlib_openssl_backend.pyl
```

- 本机 2026-12-28 已运行上述用例（默认自动后端与 `PYLUA_HASHLIB_BACKEND=builtin` 两条路径），均通过；默认后端探测结果为 `openssl`（OpenSSL 3.5.9）。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)（`hashlib`/`hmac`/`secrets` 的定位与算法清单）
- [已知问题](../已知问题.md)（`hashlib` 条目：算法子集、输入类型、usedforsecurity、双后端、embed）
- [嵌入指南](../嵌入指南.md)（`_hashlib.pil` 随包分发）
- [使用说明](../使用说明.md)（外置 `.pil` 插件与模块总览）
- [子模块索引](README.md)
- 源码：`stdlib/hashlib.pyl`、`src/ext/hashlib/hashlib_core.cpp`、`third_party/hashlib/`（`hashlib_impl.h`、`md5.c`、`sha1.c`、`sha256.c`、`sha512.c`）
- 用例：`tests/suite/519_hashlib.pyl`、`692_hashlib_update_args.pyl`、`792_audit_hashlib_pbkdf2.pyl`、`961_hashlib_openssl_backend.pyl`
