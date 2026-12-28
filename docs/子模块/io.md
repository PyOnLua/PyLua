# io 模块（原生内核 `_io` + 脚本前端 `io`）设计与使用说明

> 原生内核：`_io`（`StringIO`/`BytesIO` 原生类型，源码 `src/runtime/io_native.cpp`），启动期注册
> 脚本前端：`stdlib/io.pyl`（`IOBase`/`RawIOBase`/`BufferedIOBase`/`TextIOBase`/`BufferedReader`/`BufferedWriter`/`TextIOWrapper` 等）
> 相关：[os](os.md)、[csv](csv.md)、`pathlib`（标准库）

## 1. 定位与设计

`io` 采用“**原生内存缓冲类型 + 脚本流协议/包装层**”：

- **原生 `_io`**：
  - `StringIO`：文本面用 **UTF-32 码点连续区**（与 CPython `StringIO` 的码点下标语义一致），写入/读取/定位/截断为 O(1) 位置 + 均摊倍增，避免脚本层逐字符 `join`/`+`；
  - `BytesIO`：字节面用 **UTF-8 原始字节连续区**（即原生 `bytes` 字节流），同样 O(1) 位置 + 均摊写；
  - 方法：`close/readable/writable/seekable/flush/fileno/getvalue/read/readline/readlines/writelines/write/tell/seek/truncate/__iter__/__next__/__enter__/__exit__`；
  - `fileno()` 对内存流抛 `UnsupportedOperation`（脚本类）或 `IOError`/`UnsupportedOperation`（按路径）；
  - 对象本体不可搬（GC 回调释放外部缓冲）；缓冲数据是原生内存，不参与 GC 扫描；
  - `_io` 模块只暴露 `StringIO`、`BytesIO` 两个类型对象（`stdlib/io.pyl` 转发/包装）。
- **脚本前端 `io.pyl`**：
  - `SEEK_SET/CUR/END`、`UnsupportedOperation`、`IOBase`/`RawIOBase`/`BufferedIOBase`/`TextIOBase`；
  - `BufferedReader`/`BufferedWriter`/`TextIOWrapper`：在二进制 `File` 之上做缓冲与换行/编码包装（文本模式 `open()` 走此路径）；
  - `StringIO`/`BytesIO` 兼容包装：`_BufferBase` 公共逻辑 + 原生缓冲底座（部分构造/换行扫描/类型校验在脚本层）。
- **GC/线程**：内存流对象属于创建 VM，不可跨 VM 线程共享；关闭后继续读写抛 `ValueError("I/O operation on closed file")`；`with` 自动 `close()`。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `io.StringIO(initial_value='', newline='\n')` | 文本内存流（码点语义） |
| `io.BytesIO(initial_bytes=b'')` | 字节内存流 |
| `io.IOBase` | 流基类（`closed/readable/writable/seekable/flush/close/fileno/__enter__/__exit__`） |
| `io.RawIOBase` / `BufferedIOBase` / `TextIOBase` | 流协议基类 |
| `io.BufferedReader` / `BufferedWriter` | 缓冲二进制包装 |
| `io.TextIOWrapper` | 文本编码/换行包装 |
| `io.UnsupportedOperation` | 不支持的操作异常 |
| `io.SEEK_SET` / `SEEK_CUR` / `SEEK_END` | `seek` 基准常量 |

### StringIO / BytesIO 常用方法

`read([size])`、`readline([size])`、`readlines([hint])`、`write(s)`、`writelines(lines)`、`getvalue()`、`tell()`、`seek(offset[, whence])`、`truncate([size])`、`close()`、`closed`、`readable/writable/seekable`、`flush`、`fileno`、`__iter__/__next__`、`__enter__/__exit__`。

## 3. 使用示例

```python
import io

s = io.StringIO('hello\nworld\n')
print(s.readline().strip())
print(s.tell() > 0)
s.seek(0)
print(s.read(5))
s.seek(0, 2)
s.write('!')
print(s.getvalue().endswith('!'))

b = io.BytesIO(b'abcdef')
print(b.read(3))
b.seek(0)
print(b.getvalue(), b.read(2))

with io.StringIO() as out:
    out.write('x')
    out.write('y')
    print(out.getvalue())

try:
    b.closed
    print('open')
    b.close()
    b.read(1)
except ValueError as e:
    print('closed:', str(e).startswith('I/O operation on closed file'))
```

预期输出：

```
hello
True
hello
True
b'abc'
b'abcdef' b'ab'
xy
open
closed: True
```

## 4. 限制与注意事项

- **`StringIO` 码点 vs `BytesIO` 字节**：`StringIO` 的 `tell/seek/truncate` 按码点下标（UTF-32 缓冲），`BytesIO` 按字节偏移；不要把两者偏移混用。
- **`fileno()`**：内存流没有真实 fd，调用抛 `UnsupportedOperation`（`IOError`/`ValueError` 子类）；需要真实 fd 请用 `open()`/`os.fdopen`。
- **文本包装**：`TextIOWrapper`/`open(..., encoding=..., newline=...)` 的换行/编码在脚本层实现；极端编码错误/增量解码行为可能比 CPython 简化；关键数据请显式 `encoding='utf-8'` 并校验。
- **`BufferedReader`/`BufferedWriter`**：缓冲策略为脚本实现，性能不如原生文件流；大量 I/O 时适当调大 `buffering` 或直接使用原生 `File` 读写。
- **关闭语义**：`close()` 后 `getvalue/read/write/seek` 等抛 `ValueError`；`closed` 属性可查；`with` 自动关闭。
- **`StringIO` 构造**：`newline` 参数支持换行转换；写入字符串类型校验在脚本/原生层；写 `bytes` 到 `StringIO` 或 `str` 到 `BytesIO` 抛 `TypeError`。
- **线程**：对象属于创建 VM，不可跨 VM 线程共享；跨线程传输用 `threads` channel（序列化）或 `thread_shared.Buffer`。

## 5. 相关文档

- [csv 模块](csv.md)（使用 `StringIO`）
- [os 模块](os.md)（fd 与 `fdopen`）
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
