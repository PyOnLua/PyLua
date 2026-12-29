# -*- coding: utf-8 -*-
# threads.pyi — threads 模块的类型存根（仅供外部 IDE / 类型检查 / 文档工具读取）。
# pylua 运行时不读取 .pyi；运行时实现见 stdlib/threads.pyl。
# 2026-12-29：threads.pyl 作为线程子 VM 启动热模块，已将其类型标注与 docstring 外移至本文件。
from typing import Any

class Closed(Exception):
    """channel 已关闭且已排空（recv 侧 EOF）。"""

def _get_serialize() -> Any:
    """按需导入并缓存 serialize 模块。"""

def _get_deque() -> Any:
    """按需导入 collections.deque 并返回一个新实例。"""

def _attach_asyncio() -> Any:
    """按需导入 asyncio 并接上线程事件收割钩子后返回该模块。"""

def _cls_table(m: Any) -> dict[Any, Any]:
    """合并 serialize 全局注册表与模块 m 自动收集的类，返回类还原表。"""

def channel(cap: int = 0) -> Any:
    """创建 channel（cap>0 有界：满则 send 等待至腾位/超时）。"""

def _to_ms(timeout: float | None) -> int:
    """timeout 秒 → native 侧毫秒参数（None → -1 恒等待；负超时按 0 立即超时）。"""

def send(ch: Any, v: Any, timeout: float | None = None) -> None:
    """向 channel 发送一个值（v4 编码入队；有界满则等待）。"""

def recv(ch: Any, timeout: float | None = None) -> Any:
    """阻塞接收一个值；关闭抛 Closed、超时抛 RuntimeError。"""

def try_recv(ch: Any) -> Any:
    """非阻塞接收：无消息/关闭/超时皆返回 None。"""

def close(ch: Any) -> None:
    """关闭 channel（接收侧排空后收到 Closed）。"""

def spawn(ref: str, args: tuple[Any, ...] | Any = (), channels: Any = (),
          daemon: bool = False) -> Any:
    """以 'module.func' 引用起新线程（每线程独立 VM，传值模型）。"""

def join(t: Any, timeout: float | None = None) -> Any:
    """等待线程结束并取回结果（超时/失败抛 RuntimeError）。"""

def is_alive(t: Any) -> bool:
    """线程是否仍在运行。"""

def _peek(q: Any) -> Any:
    """返回队列 q 的队头元素（不弹出），空队列返回 None。"""

def _drain() -> None:
    """事件循环轮首收割全部等待中的 channel/thread 结果并完成对应 Future。"""

def _waiting() -> bool:
    """是否存在等待中的异步 channel/thread 操作。"""

def arecv(ch: Any) -> Any:
    """await 接收：channel 有消息或关闭（threads.Closed）时恢复（返回 Future）。
    就绪即关闭/失败同样返回已置异常的 Future——同步 raise 会在 gather() 建任务前炸穿调用方。"""

def ajoin(t: Any) -> Any:
    """await 等待线程结束并返回其结果（返回 Future；失败以 RuntimeError 传播）。"""

def __th_main(mod: str, qual: str, args_ser: Any, cids: Any) -> Any:
    """子线程入口：反序列化参数、调用 mod.qual 并序列化返回值。"""
