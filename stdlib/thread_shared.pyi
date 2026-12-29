# -*- coding: utf-8 -*-
# thread_shared.pyi — thread_shared 模块的类型存根（仅供外部 IDE / 类型检查 / 文档工具读取）。
# pylua 运行时不读取 .pyi；运行时实现见 stdlib/thread_shared.pyl。
# 2026-12-29：thread_shared.pyl 在线程子 VM 启动时被 worker 导入，已将其类型标注与
# docstring 外移至本文件以降低导入/启动开销。
import typing

def buffer(size: int, name: typing.Optional[str] = None) -> typing.Any:
    """创建定长字节区（size 字节）；可选 name 注册到进程级名字表。"""
    ...

def array(typecode: str, count: int, name: typing.Optional[str] = None) -> typing.Any:
    """创建定长类型数组（型码 b B h H i I l L q Q f d）。"""
    ...

def queue(capacity: int, slot_size: int, name: typing.Optional[str] = None) -> typing.Any:
    """创建有界 MPMC 无锁队列（capacity 向上取 2 的幂；单槽 slot_size 字节）。"""
    ...

def open(name: str) -> typing.Any:
    """按名字打开已注册共享区，返回新句柄（引用计数 +1）；同步对象返回对应包装类。"""
    ...

def attach(region_id: int) -> typing.Any:
    """按进程内 id 打开匿名共享区（跨线程经 threads.spawn 参数传 id）。"""
    ...

def id(block: typing.Any) -> int:
    """返回共享区进程内唯一 id（int，可跨线程传递；包装类自动解包）。"""
    ...

def unlink(name: str) -> typing.Any:
    """删除名字引用（已有句柄继续有效；引用归零释放共享区）。"""
    ...

def stats() -> typing.Dict[str, typing.Any]:
    """返回进程内共享区内存统计快照（regions/named/allocated_bytes/data_bytes/overhead_bytes/by_kind）。"""
    ...

class Slot:
    """Queue 槽位生命周期封装：view()/commit(n)/abort()/release() + 上下文管理。"""
    def __init__(self, block, token, mv=None):
        ...
    def view(self) -> typing.Any:
        """返回槽位内存的 memoryview（首次调用时创建并缓存）。"""
        ...
    def _finish(self):
        ...
    def commit(self, n: int) -> None:
        """提交 n 字节数据并结束槽位。"""
        ...
    def abort(self) -> None:
        """中止当前槽位并释放。"""
        ...
    def release(self) -> None:
        """释放已获取的槽位。"""
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...
    def __del__(self):
        ...

def reserve_slot(q: typing.Any, timeout: typing.Optional[float] = None) -> Slot:
    """reserve + 包装为 Slot 的便捷路径。"""
    ...

def acquire_slot(q: typing.Any, timeout: typing.Optional[float] = None) -> Slot:
    """acquire + 包装为 Slot 的便捷路径。"""
    ...

def _to_bytes(v):
    ...

def shared_map(capacity: int = 1024, arena_size: int = 1048576, name: typing.Optional[str] = None) -> typing.Any:
    """创建固定容量共享 Map（桶表 capacity 向上取 2 的幂；arena_size 字节键值区）。"""
    ...

SharedMap = shared_map

def map_put(m: typing.Any, key: typing.Any, value: typing.Any) -> typing.Any:
    """插入/更新键值；key/value 支持 str（自动 UTF-8 编码为 bytes）或 bytes-like。"""
    ...

def map_set(m: typing.Any, key: typing.Any, value: typing.Any) -> typing.Any:
    """设置键值，等价于 map_put(m, key, value)。"""
    ...

def map_get(m: typing.Any, key: typing.Any, default: typing.Any = None, as_str: bool = False) -> typing.Any:
    """按键取值；缺失返回 default。as_str=True 时 bytes 值按 UTF-8 解码为 str。"""
    ...

def map_get_str(m: typing.Any, key: typing.Any, default: typing.Any = None) -> typing.Any:
    """按键取 str（值按 UTF-8 解码；缺失返回 default）。"""
    ...

def map_delete(m: typing.Any, key: typing.Any) -> typing.Any:
    """删除键并返回底层删除结果。"""
    ...

def map_contains(m: typing.Any, key: typing.Any) -> bool:
    """判断键是否存在。"""
    ...

def map_len(m: typing.Any) -> int:
    """返回 Map 当前键值对数。"""
    ...

def map_clear(m: typing.Any) -> typing.Any:
    """清空 Map 全部键值。"""
    ...

def map_keys(m: typing.Any, as_str: bool = False) -> typing.List[typing.Any]:
    """返回全部键列表；as_str=True 时解码为 str。"""
    ...

def map_values(m: typing.Any, as_str: bool = False) -> typing.List[typing.Any]:
    """返回全部值列表；as_str=True 时解码为 str。"""
    ...

def map_items(m: typing.Any, as_str: bool = False) -> typing.List[typing.Tuple[typing.Any, typing.Any]]:
    """返回全部 (key, value) 对列表；as_str=True 时解码为 str。"""
    ...

def map_load_i8(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 int8 值（小端），缺失返回 default。"""
    ...

def map_store_i8(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 int8 值（小端），返回底层写入结果。"""
    ...

def map_add_i8(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 int8 值加上 delta 并返回旧值。"""
    ...

def map_load_i16(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 int16 值（小端），缺失返回 default。"""
    ...

def map_store_i16(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 int16 值（小端），返回底层写入结果。"""
    ...

def map_add_i16(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 int16 值加上 delta 并返回旧值。"""
    ...

def map_load_i32(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 int32 值（小端），缺失返回 default。"""
    ...

def map_store_i32(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 int32 值（小端），返回底层写入结果。"""
    ...

def map_add_i32(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 int32 值加上 delta 并返回旧值。"""
    ...

def map_load_i64(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 int64 值（小端），缺失返回 default。"""
    ...

def map_store_i64(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 int64 值（小端），返回底层写入结果。"""
    ...

def map_add_i64(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 int64 值加上 delta 并返回旧值。"""
    ...

def map_load_u8(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 uint8 值（小端），缺失返回 default。"""
    ...

def map_store_u8(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 uint8 值（小端），返回底层写入结果。"""
    ...

def map_add_u8(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 uint8 值加上 delta 并返回旧值。"""
    ...

def map_load_u16(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 uint16 值（小端），缺失返回 default。"""
    ...

def map_store_u16(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 uint16 值（小端），返回底层写入结果。"""
    ...

def map_add_u16(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 uint16 值加上 delta 并返回旧值。"""
    ...

def map_load_u32(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 uint32 值（小端），缺失返回 default。"""
    ...

def map_store_u32(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 uint32 值（小端），返回底层写入结果。"""
    ...

def map_add_u32(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 uint32 值加上 delta 并返回旧值。"""
    ...

def map_load_u64(m: typing.Any, key: typing.Any, default: int = 0) -> int:
    """读取键对应的 uint64 值（小端），缺失返回 default。"""
    ...

def map_store_u64(m: typing.Any, key: typing.Any, value: int) -> typing.Any:
    """写入键对应的 uint64 值（小端），返回底层写入结果。"""
    ...

def map_add_u64(m: typing.Any, key: typing.Any, delta: int = 1) -> int:
    """在 Map 锁内将键对应 uint64 值加上 delta 并返回旧值。"""
    ...

def map_load_f32(m: typing.Any, key: typing.Any, default: float = 0.0) -> float:
    """读取键对应的 float32 值（小端），缺失返回 default。"""
    ...

def map_store_f32(m: typing.Any, key: typing.Any, value: float) -> typing.Any:
    """写入键对应的 float32 值（小端），返回底层写入结果。"""
    ...

def map_add_f32(m: typing.Any, key: typing.Any, delta: float = 1.0) -> float:
    """在 Map 锁内将键对应 float32 值加上 delta 并返回旧值。"""
    ...

def map_load_f64(m: typing.Any, key: typing.Any, default: float = 0.0) -> float:
    """读取键对应的 float64 值（小端），缺失返回 default。"""
    ...

def map_store_f64(m: typing.Any, key: typing.Any, value: float) -> typing.Any:
    """写入键对应的 float64 值（小端），返回底层写入结果。"""
    ...

def map_add_f64(m: typing.Any, key: typing.Any, delta: float = 1.0) -> float:
    """在 Map 锁内将键对应 float64 值加上 delta 并返回旧值。"""
    ...

class _Base:
    def __init__(self, block):
        ...
    def __repr__(self):
        ...

def _unblock(x):
    ...

class Mutex(_Base):
    """跨 VM 线程互斥锁（Python Lock 语义，非递归）。"""
    def __init__(self, name=None, _block=None):
        ...
    def acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取互斥锁；返回是否成功获取。"""
        ...
    def try_acquire(self) -> bool:
        """非阻塞尝试获取锁，成功返回 True。"""
        ...
    def release(self) -> None:
        """释放互斥锁。"""
        ...
    def locked(self) -> bool:
        """返回互斥锁当前是否已被持有。"""
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...

class RLock(_Base):
    """跨 VM 线程递归锁（owner token + depth；同 owner 可递归获取）。"""
    def __init__(self, name=None, _block=None):
        ...
    def acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取递归锁；同 owner 可重入，返回是否成功获取。"""
        ...
    def try_acquire(self) -> bool:
        """非阻塞尝试获取递归锁，成功返回 True。"""
        ...
    def release(self) -> None:
        """释放一层递归锁。"""
        ...
    def locked(self) -> bool:
        """返回递归锁当前是否已被持有。"""
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...

RecursiveMutex = RLock

class SpinLock(_Base):
    """短临界区自旋锁（纯原子 CAS；不进入等待层）。"""
    def __init__(self, name=None, _block=None):
        ...
    def acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取自旋锁；返回是否成功获取。"""
        ...
    def try_acquire(self) -> bool:
        """非阻塞尝试获取自旋锁，成功返回 True。"""
        ...
    def release(self) -> None:
        """释放自旋锁。"""
        ...
    def locked(self) -> bool:
        """返回自旋锁当前是否已被持有。"""
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...

class _RWLockGuard:
    def __init__(self, lock, write):
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...

class RWLock(_Base):
    """跨 VM 线程读写锁（写者优先；写者 owner token 校验）。"""
    def __init__(self, name=None, _block=None):
        ...
    def read_acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取读锁；返回是否成功获取。"""
        ...
    def try_read(self) -> bool:
        """非阻塞尝试获取读锁，成功返回 True。"""
        ...
    def read_release(self) -> None:
        """释放读锁。"""
        ...
    def write_acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取写锁；返回是否成功获取。"""
        ...
    def try_write(self) -> bool:
        """非阻塞尝试获取写锁，成功返回 True。"""
        ...
    def write_release(self) -> None:
        """释放写锁。"""
        ...
    def read_lock(self) -> typing.Any:
        """返回自动获取并释放读锁的上下文管理器。"""
        ...
    def write_lock(self) -> typing.Any:
        """返回自动获取并释放写锁的上下文管理器。"""
        ...

class Semaphore(_Base):
    """跨 VM 线程计数信号量；max_value 非 None 时为有界信号量。"""
    def __init__(self, value=1, max_value=None, name=None, _block=None):
        ...
    def acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取信号量；返回是否成功获取。"""
        ...
    def try_acquire(self) -> bool:
        """非阻塞尝试获取信号量，成功返回 True。"""
        ...
    def release(self, n: int = 1) -> typing.Any:
        """释放 n 个计数。"""
        ...
    @property
    def value(self) -> int:
        """当前信号量计数值。"""
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...

class Event(_Base):
    """跨 VM 线程事件；manual=True 为手动复位（notify_all），False 为自动复位（单等待者消费）。"""
    def __init__(self, manual=True, name=None, _block=None):
        ...
    def set(self) -> None:
        """将事件置为已触发状态。"""
        ...
    def clear(self) -> None:
        """将事件复位为未触发状态。"""
        ...
    def is_set(self) -> bool:
        """返回事件是否已触发。"""
        ...
    def wait(self, timeout: typing.Optional[float] = None) -> bool:
        """等待事件触发，超时返回 False。"""
        ...

class Condition(_Base):
    """跨 VM 线程条件变量；绑定一个 Mutex/RLock；wait 原子释放并重新获取绑定锁。"""
    def __init__(self, lock=None, name=None, _block=None):
        ...
    @property
    def lock(self) -> typing.Any:
        """返回条件变量绑定的锁对象。"""
        ...
    def acquire(self, blocking: bool = True, timeout: typing.Optional[float] = None) -> bool:
        """获取绑定的锁。"""
        ...
    def release(self) -> None:
        """释放绑定的锁。"""
        ...
    def wait(self, timeout: typing.Optional[float] = None) -> bool:
        """等待通知，释放并重新获取绑定锁；超时返回 False。"""
        ...
    def wait_for(self, predicate: typing.Callable[[], typing.Any], timeout: typing.Optional[float] = None) -> typing.Any:
        """等待 predicate 返回真值，超时返回最后一次 predicate 结果。"""
        ...
    def notify(self, n: int = 1) -> None:
        """唤醒至多 n 个等待者。"""
        ...
    def notify_all(self) -> None:
        """唤醒全部等待者。"""
        ...
    def __enter__(self):
        ...
    def __exit__(self, exc_type, exc, tb):
        ...

class Barrier(_Base):
    """跨 VM 线程可复用栅栏；wait 成功返回参与者索引，超时/破坏返回 False。"""
    def __init__(self, parties=None, name=None, _block=None):
        ...
    def wait(self, timeout: typing.Optional[float] = None) -> typing.Any:
        """等待所有参与者到达；成功返回参与者索引，超时或破坏返回 False。"""
        ...
    def reset(self) -> None:
        """重置栅栏以便复用。"""
        ...
    @property
    def parties(self) -> int:
        """返回参与者数量。"""
        ...
    @property
    def broken(self) -> bool:
        """返回栅栏是否已处于破坏状态。"""
        ...

class Latch(_Base):
    """跨 VM 线程一次性门闩（倒计时到 0 后所有等待者返回 True）。"""
    def __init__(self, count=None, name=None, _block=None):
        ...
    def count_down(self, n: int = 1) -> None:
        """将门闩计数减少 n。"""
        ...
    def wait(self, timeout: typing.Optional[float] = None) -> bool:
        """等待计数归零，超时返回 False。"""
        ...
    @property
    def count(self) -> int:
        """返回门闩当前剩余计数。"""
        ...

class Counter(_Base):
    """跨 VM 线程 64 位有符号原子计数器（溢出按二补码回绕）。"""
    def __init__(self, value=0, name=None, _block=None):
        ...
    @property
    def value(self) -> int:
        """当前计数值。"""
        ...
    def load(self) -> int:
        """读取当前计数值。"""
        ...
    def store(self, value: int) -> None:
        """写入计数值。"""
        ...
    def add(self, delta: int = 1) -> int:
        """增加 delta 并返回旧值。"""
        ...
    def sub(self, delta: int = 1) -> int:
        """减少 delta 并返回旧值。"""
        ...
    def inc(self) -> int:
        """增加 1 并返回新值。"""
        ...
    def dec(self) -> int:
        """减少 1 并返回新值。"""
        ...
    def exchange(self, value: int) -> int:
        """原子替换为 value 并返回旧值。"""
        ...
    def cas(self, old: int, new: int) -> bool:
        """仅当当前值等于 old 时替换为 new，返回是否成功。"""
        ...

def mutex(name: typing.Optional[str] = None) -> Mutex:
    """创建（或按 name 打开）跨 VM 线程互斥锁。"""
    ...

def recursive_mutex(name: typing.Optional[str] = None) -> RLock:
    """创建（或按 name 打开）跨 VM 线程递归锁。"""
    ...

def rlock(name: typing.Optional[str] = None) -> RLock:
    """创建（或按 name 打开）跨 VM 线程递归锁，等价于 recursive_mutex。"""
    ...

def rwlock(name: typing.Optional[str] = None) -> RWLock:
    """创建（或按 name 打开）跨 VM 线程读写锁。"""
    ...

def spinlock(name: typing.Optional[str] = None) -> SpinLock:
    """创建（或按 name 打开）跨 VM 线程自旋锁。"""
    ...

def semaphore(value: int = 1, max_value: typing.Optional[int] = None, name: typing.Optional[str] = None) -> Semaphore:
    """创建（或按 name 打开）跨 VM 线程计数信号量。"""
    ...

def event(manual: bool = True, name: typing.Optional[str] = None) -> Event:
    """创建（或按 name 打开）跨 VM 线程事件。"""
    ...

def condition(lock: typing.Optional[typing.Any] = None, name: typing.Optional[str] = None) -> Condition:
    """创建（或按 name 打开）跨 VM 线程条件变量，可绑定 Mutex/RLock。"""
    ...

def barrier(parties: int, name: typing.Optional[str] = None) -> Barrier:
    """创建（或按 name 打开）跨 VM 线程栅栏。"""
    ...

def latch(count: int, name: typing.Optional[str] = None) -> Latch:
    """创建（或按 name 打开）跨 VM 线程一次性门闩。"""
    ...

def counter(value: int = 0, name: typing.Optional[str] = None) -> Counter:
    """创建（或按 name 打开）跨 VM 线程原子计数器。"""
    ...

def _wrap(block):
    ...
