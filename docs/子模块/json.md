# json 模块（原生内核 `_json` + 脚本前端 `json`）设计与使用说明

> 原生内核：`_json`，源码 `src/runtime/stdlib_json.cpp`（基于 yyjson 0.13.0），惰性注册
> 脚本前端：`stdlib/json.pyl`
> 相关：[serialize](serialize_序列化.md)（二进制序列化，不是 JSON）

## 1. 定位与设计

`json` 分为**高速 C++ 内核**与**兼容前端**：

- **`_json` 原生内核**：
  - `dumps(obj, *, default=None, indent=None, ensure_ascii=True, sort_keys=False)`：yyjson 写出；
  - `loads(str|bytes|bytearray)`：yyjson 解析，支持 `BIGNUM_AS_RAW`，超过 `int64/uint64` 的整数与超 `double` 的浮点保留原文并由桥层转成 `BigInt`/`float`；
  - 支持容器、字符串、整数（含 BigInt）、浮点、布尔、`None`；拒绝 `instance`/`set`/`bytes`/`memoryview`（可用 `default=` 转换）；循环引用抛 `ValueError`；
  - `loads` 接受 UTF-8/UTF-16/UTF-32 带 BOM 的字节串，`memoryview` 明确拒绝（`TypeError`）。
- **`json` 脚本前端**：
  - `dumps/loads` 的 CPython 风格参数：`skipkeys/ensure_ascii/check_circular/allow_nan/cls/indent/separators/default/sort_keys`；
  - `dump/load` 文件接口、`JSONEncoder`/`JSONDecoder`（别名 `Encoder`/`Decoder`）、`JSONDecodeError`（带 `msg/doc/pos/lineno/colno`）；
  - `parse_int/parse_float/parse_constant/object_hook/object_pairs_hook/strict`、`raw_decode` 等完整脚本解析路径；当使用这些扩展钩子时，前端走脚本 JSON 解析器而不是 `_json.loads`。
- 内存与 GC：内核在 yyjson 分配器上使用 VM 的临时分配器（`yy_alc_of(vm)`）；解析失败/异常时释放 `yyjson_doc` 并恢复 VM 状态；`dumps` 内部使用 `vm.gc.freeze++` 保护编码期对象不搬迁（或使用根句柄），异常出口恢复 freeze 计数。

## 2. 接口

### 2.1 原生内核 `_json`

| 函数 | 说明 |
|---|---|
| `dumps(obj, default=None, indent=None, ensure_ascii=True, sort_keys=False)` | 返回 JSON `str`；`default(obj)` 返回可序列化对象 |
| `loads(s)` | 接受 `str`/`bytes`/`bytearray`；返回 Python 对象 |

### 2.2 脚本前端 `json`

| 接口 | 说明 |
|---|---|
| `dumps(obj, **kw)` / `dump(obj, fp, **kw)` | 序列化到字符串/文件 |
| `loads(s, **kw)` / `load(s, **kw)` | 从字符串/文件解析 |
| `JSONEncoder` / `Encoder` | 可配置编码器（`encode/iterencode`） |
| `JSONDecoder` / `Decoder` | 可配置解码器（`decode/raw_decode`） |
| `JSONDecodeError` | `ValueError` 子类，带位置信息 |

## 3. 使用示例

```python
import json

s = json.dumps({'a': [1, 2, 3], 'b': True, 'c': None}, sort_keys=True)
print(s)

obj = json.loads('{"x": 10, "y": [1, 2], "z": "中文"}')
print(obj['x'], obj['y'][1], obj['z'])

big = json.loads('{"n": 12345678901234567890}')['n']
print(big, big > 2 ** 63)

def to_list(o):
    return list(o)

print(json.dumps({'s': {1, 2}}, default=to_list))

try:
    json.dumps({'x': {1, 2}})
except TypeError:
    print('set rejected without default')

try:
    json.loads('{bad}')
except json.JSONDecodeError as e:
    print('decode error at', e.pos)
```

预期输出（`set` 转 list 的顺序可能随实现变化）：

```
{"a": [1, 2, 3], "b": true, "c": null}
10 2 中文
12345678901234567890 True
{"s": [1, 2]}
set rejected without default
decode error at 1
```

## 4. 限制与注意事项

- **不是 pickle/serialize**：JSON 只覆盖 JSON 数据模型；类实例、`bytes`、`set`、`Decimal` 等需 `default=` 或使用 [serialize](serialize_序列化.md)。
- **大整数**：`_json.loads` 对超 `int64/uint64` 的整数走 `BIGINT` 路径，精确返回 `BigInt`；但 JSON 规范本身不限制整数宽度，输出时 `BigInt` 按十进制文本写出。
- **浮点特殊值**：`allow_nan` 默认允许 `NaN/Infinity`（CPython 兼容）；严格 JSON 消费者可能拒绝，跨系统传输建议设 `allow_nan=False`（前端检查）。
- **`indent`**：整数或字符串缩进；`separators` 仅前端/脚本路径完整生效，`_json` 内核只接受 `indent`。
- **`ensure_ascii=True`** 默认把非 ASCII 转义为 `\uXXXX`；需要原样 UTF-8 输出时传 `ensure_ascii=False`。
- **循环引用**：`_json.dumps` 检测到循环引用抛 `ValueError`；`check_circular=False` 仅在前端脚本路径可能跳过检测，谨慎使用。
- **`memoryview`**：`loads` 明确拒绝 `memoryview`，请先转 `bytes` 或 `str`。
- 线程安全：内核无每 VM 之外的可变状态；同一 VM 内调用是单线程的，跨 VM 线程各自独立。

## 5. 相关文档

- [serialize 模块](serialize_序列化.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [性能对比文档](../性能对比_CPython3.15.2_2026-12-28.md)
