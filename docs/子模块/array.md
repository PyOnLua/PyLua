# array 模块设计与使用说明

> 模块名：`array`（公开原生模块，惰性注册）
> 源码：`src/runtime/array_mod.cpp`
> 相关：[serialize](serialize_序列化.md)（`array` 规范宽度序列化）、`memoryview`（缓冲视图）

## 1. 定位与设计

`array` 提供**连续原生数值存储**，适合数值批量存储、二进制 I/O 与内存视图交互：

- **12 种类型码**：`b B h H i I l L q Q f d`（`typecodes == "bBhHiIlLqQfd"`）；`l/L` 宽度按宿主 `sizeof(long)`（Windows 4，LP64 8），`q/Q` 恒 8，`f` 4，`d` 8；
- **内存布局**：`Array` 是 `GCObject` 子类（`T_ARRAY`），`data` 为可增长原生缓冲（`gc_block_grow_checked` 管理），元素按宿主字节序/对齐紧凑存放；
- **导出保护**：`buffer_info()`/`memoryview` 导出期间（`exports > 0`）拒绝改变长度的操作（`BufferError: Existing exports of data: object cannot be re-sized`），与 CPython 契约一致；
- **构造**：`array(typecode[, initializer])`；`initializer` 可为 `bytes`（按 `frombytes` 语义直接装载，要求长度为元素大小整数倍）、任意可迭代对象（逐元素写入，越界/类型错抛异常）或 `None`；关键字参数不接受；
- **比较/哈希**：跨类型码按值比较相等（`array('i',[1,2]) == array('l',[1,2])` 为 `True`）；不可哈希（`__hash__` 不可用）；
- **切片**：切片返回同类型码的新 `array`；支持负索引、步长（按通用序列语义）；
- **迭代**：逐元素返回 `int`/`float`（`f`/`d` 返回 `float`，其余返回 `int`）；
- **属性**：`typecode`、`itemsize` 为数据属性（非方法），由对象查找路径直接拦截；
- **GC**：元素为原生数值，不含 `Value`/GC 指针；`Array` 本身可随 GC 移动/回收，`data` 外置缓冲由 GC 回调释放。

## 2. 接口

### 2.1 类型与模块属性

| 接口 | 说明 |
|---|---|
| `array.array(typecode[, initializer])` | 构造数组；`typecode` 必须是单字符类型码 |
| `array.typecodes` | 字符串 `"bBhHiIlLqQfd"` |

### 2.2 实例属性/方法

| 成员 | 说明 |
|---|---|
| `typecode` / `itemsize` | 类型码与单元素字节数 |
| `append(x)` | 追加一个元素（越界/类型错抛异常） |
| `extend(iterable)` | 追加可迭代对象所有元素 |
| `insert(i, x)` | 在索引 `i` 插入 |
| `pop([i])` | 弹出并返回元素（默认末尾） |
| `remove(x)` | 删除首个等于 `x` 的元素；不存在抛 `ValueError` |
| `reverse()` | 原地反转 |
| `count(x)` / `index(x)` | 计数/查找（`index` 不存在抛 `ValueError`） |
| `tolist()` | 转 `list` |
| `fromlist(list)` | 从 `list` 追加（逐元素） |
| `tobytes()` | 返回原生字节 `bytes` |
| `frombytes(bytes)` | 追加原始字节（长度须为 `itemsize` 整数倍） |
| `buffer_info()` | 返回 `(address, length)`：底层缓冲地址（int）与元素个数 |

## 3. 使用示例

```python
import array

a = array.array('i', [1, 2, 3])
print(a.typecode, a.itemsize, a.tolist())
a.append(4)
a.extend([5, 6])
print(a[0], a[-1], a[1:3])
print(a.pop(), a.tolist())
a.reverse()
print(a.tolist())

# 跨类型码按值比较
print(a == array.array('l', a.tolist()))

# 字节互转
raw = array.array('h', [258, -1]).tobytes()
b = array.array('h')
b.frombytes(raw)
print(raw, b.tolist())

# 从 bytes 直接构造
c = array.array('i', array.array('i', [7, 8]).tobytes())
print(c.tolist())

# buffer_info
addr, n = a.buffer_info()
print(addr > 0, n == len(a))

try:
    array.array('x')
except ValueError:
    print('bad typecode')
```

预期输出：

```
i 4 [1, 2, 3]
1 6 array('i', [2, 3])
6 [1, 2, 3, 4, 5]
[5, 4, 3, 2, 1]
True
b'\x02\x01\xff\xff' [258, -1]
[7, 8]
True True
bad typecode
```

> `array('h', [258, -1]).tobytes()` 按宿主小端写出 `b'\x02\x01\xff\xff'`；大端平台字节序相反。

## 4. 限制与注意事项

- **数值范围**：写入超出类型码范围的值抛 `OverflowError`（如 `array('b').append(200)`）；浮点写整数型会截断/转换（按实现），建议显式 `int()`。
- **`l/L` 平台宽度**：Windows 下 `itemsize == 4`，LP64 下为 8；跨平台二进制协议请用 `i/I/q/Q` 明确宽度，或依赖 [serialize](serialize_序列化.md) 的规范宽度。
- **不可哈希**：`array` 不能作为 dict key/set 元素；需要键请转 `bytes` 或 `tuple`。
- **导出期间改长度**：持有 `memoryview`/`buffer_info` 导出时，`append/extend/insert/pop/remove/frombytes/fromlist` 等改变长度的操作抛 `BufferError`；先释放视图再修改。
- **切片类型**：切片返回同类型码 `array`，不是 `list`；跨类型码比较按值而非按类型码。
- **`buffer_info()` 地址**：返回底层缓冲地址，仅在无并发/无重分配期间有效；不要把它当稳定句柄跨 GC/跨线程保存。
- **`frombytes` 字节序**：按宿主字节序解释；跨平台数据请显式 `struct`/字节交换。
- **线程**：`Array` 属于创建它的 VM，不可跨 VM 线程共享；跨线程共享请用 `thread_shared.array`（见 [thread_shared.md](thread_shared.md)）。

## 5. 相关文档

- [thread_shared 模块](thread_shared.md)
- [serialize 模块](serialize_序列化.md)
- [标准库说明](../标准库说明.md)
- [语言规范：序列与缓冲](../语言规范.md)
