# serialize 序列化模块设计与使用说明

> 模块名：`serialize`（公开原生模块，启动期注册）
> 源码：`src/core/serialize.cpp`、`src/runtime/stdlib_sys.cpp`
> 协议细节：[serialize v4 二进制协议设计](../serialize_v4二进制协议设计_2026-12-11.md)
> 相关：[json](json.md)、[weakref](weakref.md)、`threads`/`executor`（跨线程参数/结果）

## 1. 定位与设计

`serialize` 是 PyOnLua 自研的**二进制对象序列化协议 v4**，不是 `pickle` 的兼容实现：

- **线格式**：首字节版本号 `0x04`，随后是类型 tag + 变长整数/定长 LE 数据；`dumps` 返回 `bytes`，`loads` 只接受 `bytes`/`bytearray`（传 `str` 抛 `TypeError`）；不兼容旧 v2/v3 文本载荷。
- **覆盖范围**：`None`、`bool`、`int`（含 `BigInt`）、`float`、`str`、`Decimal`、`bytes`/`bytearray`、`array`（按 typecode 规范宽度，`l/L` 固定 8 字节）、`range`、`list`/`tuple`/`dict`/`set`/`frozenset`、类实例（需协议）以及循环引用（memo/REF）。
- **实例类**：实例必须有无参构造、`__getstate__`/`__setstate__`；类标记携带 `__module__.__qualname__`，解码时按注册表（`register(cls)`）或 `loads(..., classes)` 白名单解析；同名类在不同模块可共存，同一限定名重复注册不同类抛 `ValueError`。
- **循环引用**：编码期维护 `MemoTable`（栈内 64 槽开放寻址，超过 70% 负载后堆扩容），首次访问的容器/实例分配序号，后续以 `REF` 指回；解码期用 `refs` 向量原地填槽（tuple 也支持原地填槽）。
- **GC/内存**：`dumps`/`loads` 期间 `vm.gc.freeze++` 防止搬迁；异常出口统一恢复 freeze 与 VM 栈/根水位；解码输入若为 `bytearray` 会先复制稳定输入（`__setstate__` 可能修改/重分配它）。
- **顶层快路**：顶层 `bytes`/`bytearray` 的 `dumps` 与 `loads` 有直接分配/拷贝快路，避免通用编码器/解码器开销。
- **线程用途**：`threads` channel、`executor` 跨 VM 任务参数/结果都使用该协议（或由其派生的合成基底）；跨线程只传字节，不传 `Value`/`GCObject*`。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `dumps(obj) -> bytes` | 序列化单个对象；只收 1 个位置参数 |
| `loads(data[, classes]) -> obj` | 反序列化；`data` 为 `bytes`/`bytearray`；`classes` 为可选的 `dict` 白名单/覆盖表 |
| `register(cls)` | 将类登记到 VM 级注册表；可一次传多个类；同一类重复登记幂等，同名不同类抛 `ValueError` |
| `registry()` | 返回注册表（只读约定，勿修改） |

### 实例协议

```python
class Point:
    def __init__(self, x=0, y=0):
        self.x = x
        self.y = y
    def __getstate__(self):
        return (self.x, self.y)
    def __setstate__(self, state):
        self.x, self.y = state
```

要求：

- 类必须有 `__module__` 与 `__qualname__`；
- 解码时需能通过注册表或 `classes` 找到类；
- 实例必须能无参构造（解码器先创建空实例再调用 `__setstate__`）；
- `__getstate__` 返回可序列化对象；`__setstate__` 接收同一状态。

## 3. 使用示例

```python
import serialize

# 基础容器与循环引用
obj = {'a': [1, 2, 3], 'b': b'hi', 'c': (4, 5)}
data = serialize.dumps(obj)
print(type(data).__name__, data[0] == 4)
back = serialize.loads(data)
print(back['a'], back['b'], back['c'])

cyc = []
cyc.append(cyc)
cyc2 = serialize.loads(serialize.dumps(cyc))
print(cyc2[0] is cyc2)

# 实例
class Point:
    def __init__(self, x=0, y=0):
        self.x = x
        self.y = y
    def __getstate__(self):
        return (self.x, self.y)
    def __setstate__(self, state):
        self.x, self.y = state

serialize.register(Point)
p = serialize.loads(serialize.dumps(Point(3, 4)))
print(type(p).__name__, p.x, p.y)

# 显式白名单
p2 = serialize.loads(serialize.dumps(Point(5, 6)), {'__main__.Point': Point})
print(p2.x, p2.y)
```

预期输出：

```
bytes True
[1, 2, 3] b'hi' (4, 5)
True
Point 3 4
5 6
```

> 注意：不同运行方式下顶层模块名可能是 `__main__` 或其他名字；`classes` 的键必须与类的 `__module__ + '.' + __qualname__` 一致。示例在 `pylua script.pyl` 下 `__module__` 为 `__main__`。

## 4. 限制与注意事项

- **不是 pickle**：不会序列化任意函数、模块、类对象、生成器、文件句柄、线程锁等；只支持上述数据模型与显式实现 `__getstate__/__setstate__` 的实例。
- **不兼容旧载荷**：v4 与 v3 文本协议不互通；不要用旧数据直接喂给 `loads`。
- **`loads` 类型限制**：只接受 `bytes`/`bytearray`，不接受 `str`/`memoryview`；`bytearray` 会被复制以避免解码期间被 `__setstate__` 改动。
- **`array` 宽度**：`l`/`L` 固定按 8 字节规范宽度写出，与宿主 `sizeof(long)` 无关；`'u'` 等不支持的类型码无法序列化。
- **循环引用与 tuple**：tuple 的循环引用通过原地填槽支持，但构造期需谨慎；不要依赖未文档化的内部 tag 布局。
- **安全边界**：`loads` 不是沙箱；恶意构造的载荷可能触发大量分配/深递归。只对可信数据或受限长度输入使用。
- **注册表是 VM 级**：不同 VM/线程各有注册表；跨线程任务在 worker 侧需能导入类（`executor` 自动扫描模块类）。
- **版本**：首字节必须为 `0x04`；未来协议升级可能不兼容旧载荷。

## 5. 相关文档

- [serialize v4 二进制协议设计](../serialize_v4二进制协议设计_2026-12-11.md)
- [json 模块](json.md)
- [多线程使用说明与示例](../多线程使用说明与示例.md)
- [executor 使用说明与示例](../executor使用说明与示例.md)
- [标准库说明](../标准库说明.md)
