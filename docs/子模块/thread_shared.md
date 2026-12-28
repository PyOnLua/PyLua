# thread_shared 模块（原生内核 `_thread_shared` + 脚本前端 `thread_shared`）设计与使用说明

> 原生内核：`_thread_shared`，源码 `src/core/thread_shared.cpp`，惰性注册
> 脚本前端：`stdlib/thread_shared.pyl`
> 使用文档：[多线程使用说明与示例](../多线程使用说明与示例.md)、[线程共享数据结构](../线程共享数据结构.md)

## 1. 定位与设计

`thread_shared` 提供**进程内、跨独立 VM 线程**的共享内存与同步原语，解决“每个 OS 线程独立 VM、Python 对象不能跨线程共享”的问题：

- **数据在 GC 堆外**：每个共享区（region）是进程级 `malloc` 内存，不在任何 VM 的 GC 堆；VM 内只持 `T_SHARED` 句柄（非移动、无 traverse）；共享区按引用计数管理，句柄/命名引用归零后释放。
- **零拷贝视图**：`Buffer`/`Array` 可创建 `memoryview` 零拷贝视图；跨线程只传 region `id`（int）或注册名（str），不传 Python 对象。
- **四类数据区**：
  - `Buffer(size)`：定长字节区；支持 `view/read/write/fill`、`load_i64/i32/f64`、`store_i64/i32/f64`、`add_i64`、`cas_i64`、`exchange_i64`；
  - `Array(typecode, count)`：定长类型数组（型码 `b B h H i I l L q Q f d`）；`load/store/add/cas`、`reserve/acquire/commit/abort/release` 槽位事务；
  - `Queue(capacity, slot_size)`：Vyukov 有界 MPMC 无锁环（`capacity` 向上取 2 的幂，单槽 `slot_size` 字节）；`put/recv/qsize/empty/full/reserve/acquire/commit/abort/release`；`Slot` 封装生命周期与上下文管理；阻塞等待走同进程等待节点（非跨进程）；
  - `SharedMap(capacity, arena_size)`：固定容量桶表 + Arena 单锁映射；key/value 为原生字节（脚本 `map_*` 薄函数自动把 `str` 转 UTF-8）；支持 `get/get_str/delete/contains/size/clear/keys/values/items` 与 `load_i8..i64/u8..u64/f32/f64`、`store_*`、`add_*`；无 Python 对象。
- **线程级同步对象**（包装类 + 共享 region 原子状态 + 进程内等待节点）：
  - `Mutex`/`RLock`/`RWLock`/`SpinLock`/`Semaphore`/`Event`/`Condition`/`Barrier`/`Latch`/`Counter`；
  - 仅同进程多 VM 线程；阻塞方法阻塞当前 VM 的整个 OS 线程（含同 VM 内 Fiber）；不跨进程；超时统一返回 `False`（不抛 `TimeoutError`），shutdown 时等待抛 `RuntimeError('thread_shared is shutting down')`；`blocking=False` 与 `timeout` 同时传抛 `ValueError`。
- **命名与统计**：`open(name)`/`unlink(name)` 进程级名字表；`id(block)`/`attach(region_id)` 匿名区跨线程传递；`stats()` 返回 `regions/named/allocated_bytes/data_bytes/overhead_bytes/by_kind` 内存统计。
- **并发细节**：`Buffer`/`Array` 的原子读写通过 C++ `std::atomic`/平台原子；`Queue` 为 Vyukov 环 + 代际字；`SharedMap` 单锁保护桶表/Arena；`Condition` 等使用进程内 `TsWaitPark`（mutex+condvar）与 `WaitOnAddress`/futex 分片等待。

## 2. 接口概览

### 2.1 创建/打开/统计

| 接口 | 说明 |
|---|---|
| `buffer(size, name=None)` | 创建定长字节区 |
| `array(typecode, count, name=None)` | 创建定长类型数组 |
| `queue(capacity, slot_size, name=None)` | 创建有界 MPMC 队列 |
| `shared_map(capacity=1024, arena_size=1048576, name=None)` | 创建共享映射 |
| `open(name)` | 按名字打开（引用计数 +1） |
| `attach(region_id)` | 按进程内 id 打开匿名区 |
| `id(block)` | 返回 region id |
| `unlink(name)` | 删除名字引用（已有句柄继续有效） |
| `stats()` | 进程内共享区内存统计 |

### 2.2 数据区方法

- `Buffer`：`view()`、`read(off,n)`、`write(off,data)`、`fill(v)`、`load_i64/i32/f64(off)`、`store_i64/i32/f64(off,v)`、`add_i64(off,delta)`、`cas_i64(off,old,new)`、`exchange_i64(off,v)`。
- `Array`：`load/store/add/cas(idx,...)`、`reserve/acquire/commit/abort/release`。
- `Queue`：`put(data[, timeout])`、`recv([timeout])`、`qsize()`、`empty()`、`full()`、`reserve([timeout])`、`acquire([timeout])`、`commit(token,n)`、`abort(token)`、`release(token)`；`Slot` 封装 `view/commit/abort/release` 与 `with`。
- `SharedMap`：`get/get_str/delete/contains/size/clear/keys/values/items`、`load_*/store_*/add_*`（i8/i16/i32/i64/u8/u16/u32/u64/f32/f64；部分方法按实现）；脚本薄函数 `map_put/map_set/map_get/map_get_str/map_delete/map_contains/map_len/map_clear/map_keys/map_values/map_items/map_load_*/map_store_*/map_add_*`。
- 同步对象：`Mutex`/`RLock`/`RWLock`/`SpinLock`/`Semaphore`/`Event`/`Condition`/`Barrier`/`Latch`/`Counter`，以及工厂 `mutex/recursive_mutex/rlock/rwlock/spinlock/semaphore/event/condition/barrier/latch/counter`。

## 3. 使用示例

```python
import thread_shared as ts

# Buffer + 原子读写
b = ts.buffer(16)
b.store_i64(0, 42)
print(b.load_i64(0), len(b.view()))

# Queue（单槽 16 字节）
q = ts.queue(4, 16)
q.put(b'hi')
print(q.qsize(), q.recv())

# SharedMap（str 自动 UTF-8）
m = ts.shared_map(16, 1024)
ts.map_put(m, 'a', b'1')
print(ts.map_get(m, 'a'), ts.map_len(m))

# 同步对象
lock = ts.Mutex()
with lock:
    print(lock.locked())

# 统计
st = ts.stats()
print('regions' in st, st['regions'] >= 1)
```

预期输出：

```
42 16
1 b'hi'
b'1' 1
True
True True
```

## 4. 限制与注意事项

- **只放原生字节/标量**：共享区不能放 Python 对象/`Value`/`GCObject*`；字符串由脚本 `map_*` 薄函数转 UTF-8 字节；跨线程传结构请用 `serialize` 到 `Buffer` 或拆成标量字段。
- **同进程限定**：命名表、等待节点、`WaitOnAddress`/futex 都只保证同进程；不能跨进程共享；进程退出时未释放 region 由 OS 回收。
- **阻塞语义**：同步对象与 `Queue.recv` 阻塞当前 VM 的整个 OS 线程；不要在 `asyncio` 事件循环线程或 Fiber 协作任务中直接阻塞等待，应使用 `threads.arecv/ajoin`、`executor`/`blocking` 或跨线程唤醒。
- **超时返回值**：同步对象（锁/信号量/Event/Condition 等）等待超时返回 `False`（不抛 `TimeoutError`）；`Queue.put/recv/reserve/acquire` 超时抛 `TimeoutError`；`blocking=False` 与 `timeout` 同时传抛 `ValueError`；shutdown 时等待抛 `RuntimeError('thread_shared is shutting down')`。
- **Queue 容量与返回值**：`capacity` 向上取 2 的幂；槽大小固定，单条消息不得超过 `slot_size`（超限抛 `ValueError`）；`put` 成功返回 `None`，`recv` 返回 `bytes`；`reserve/acquire` 返回 `(memoryview, token)`；`full()`/`empty()` 返回布尔值。
- **SharedMap 容量**：固定桶表 + Arena；容量/arena 满时 `map_put` 抛 `MemoryError`/`RuntimeError`（按实现）；没有自动扩容；键值总大小受 `arena_size` 限制。
- **同步对象归属**：包装对象属于创建 VM，不能跨线程传包装对象；跨线程只传 `id`/名字后 `attach`/`open`（同步对象 `open` 返回对应包装类）。
- **RLock/RWLock owner token**：`RLock` 同 owner 可递归；`RWLock` 写者 owner token 校验，非 owner/未加锁 release 抛 `RuntimeError`；读写锁写者优先，有等待写者时新读者阻塞。
- **SpinLock**：仅适合极短临界区；长持锁会烧 CPU；长时间等待会辅以 OS 等待（按实现）。
- **Barrier/Latch/Condition**：进程内等待节点，参与者必须同进程；`Barrier` 的 `parties` 固定；`Latch` 计数归零后不可重置（按实现）。
- **生命周期**：`unlink(name)` 只删名字引用；已有句柄继续有效，句柄/引用归零后释放；`stats()` 可观察 `regions/named/allocated_bytes/data_bytes/overhead_bytes/by_kind`。

## 5. 相关文档

- [多线程使用说明与示例](../多线程使用说明与示例.md)
- [线程共享数据结构](../线程共享数据结构.md)
- [executor 使用说明与示例](../executor使用说明与示例.md)
- [asyncio 使用说明与示例](../asyncio使用说明与示例.md)
- [标准库说明](../标准库说明.md)
