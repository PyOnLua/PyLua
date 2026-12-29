# -*- coding: utf-8 -*-
# _prelude.pyi — _prelude 的类型存根（仅供外部 IDE / 类型检查 / 文档工具读取）。
# pylua 运行时不读取 .pyi；运行时实现见 stdlib/_prelude.pyl。
# 2026-12-29：_prelude.pyl 在每次 VM bootstrap（含线程子 VM）执行，已将其类型标注与
# docstring 外移至本文件以降低启动期开销。
from typing import Any

class BaseException:
    """所有内建异常的基类。"""
    args: tuple[object, ...]
    def __init__(self, *args: object) -> None: ...
    def __str__(self) -> str: ...
    def __repr__(self) -> str: ...
    def __getattr__(self, name: str) -> Any: ...
    def add_note(self, note: str) -> None:
        """向异常添加一条 PEP 678 备注字符串。"""

class Exception(BaseException):
    """常规非系统退出异常的基类。"""

class ArithmeticError(Exception):
    """算术运算错误的基类。"""

class AssertionError(Exception):
    """assert 断言失败时抛出的异常。"""

class AttributeError(Exception):
    """对象缺少所访问属性时抛出的异常。"""

class ImportError(Exception):
    """导入模块或名称失败时抛出的异常。"""

class LookupError(Exception):
    """下标或键查找失败异常的基类。"""

class IndexError(LookupError):
    """序列下标越界时抛出的异常。"""

class KeyError(LookupError):
    """映射中找不到键时抛出的异常。"""
    def __str__(self) -> str: ...

class OSError(Exception):
    """操作系统调用或 I/O 相关错误的基类（按 errno 派生子类）。"""
    errno: int
    strerror: str
    filename: object
    def __new__(cls, *args: object) -> OSError: ...
    def __init__(self, *args: object) -> None: ...
    def __str__(self) -> str: ...

IOError = OSError

class NameError(Exception):
    """找不到名称时抛出的异常。"""

class EOFError(Exception):
    """读取到文件或输入结尾时抛出的异常。"""

class OverflowError(ArithmeticError):
    """数值运算结果超出可表示范围时抛出的异常。"""

class RuntimeError(Exception):
    """无法归类到其他类别的运行时错误。"""

class StopIteration(Exception):
    """迭代器没有更多元素时抛出的异常。"""

class SyntaxError(Exception):
    """解析或编译源代码时发现语法错误抛出的异常。"""

class TypeError(Exception):
    """操作或函数接收到类型不合适的对象时抛出的异常。"""

class ValueError(Exception):
    """操作接收到类型正确但值不合适的参数时抛出的异常。"""

class UnicodeError(ValueError):
    """Unicode 编解码或转换错误的基类。"""

class UnicodeEncodeError(UnicodeError):
    """Unicode 编码失败时抛出的异常。"""

class UnicodeDecodeError(UnicodeError):
    """Unicode 解码失败时抛出的异常。"""

class ZeroDivisionError(ArithmeticError):
    """除数为零时抛出的异常。"""

class MemoryError(Exception):
    """内存分配失败（OOM）时抛出的异常。"""

class GeneratorExit(BaseException):
    """生成器/协程被要求关闭时注入的异常。"""

class StopAsyncIteration(Exception):
    """异步迭代器没有更多元素时抛出的异常。"""

class CancelledError(BaseException):
    """异步任务被取消时抛出的异常。"""

class TimeoutError(OSError):
    """操作超时时抛出的异常。"""

class SystemExit(BaseException):
    """请求退出解释器时抛出的异常。"""
    @property
    def code(self) -> int | str | None:
        """返回退出码（单参数时为其值，否则为 None）。"""

class KeyboardInterrupt(BaseException):
    """用户中断（如 Ctrl+C）时抛出的异常。"""

class ReferenceError(Exception):
    """弱引用对象已被回收但仍被使用时抛出的异常。"""

class BufferError(Exception):
    """缓冲区操作失败时抛出的异常。"""

class SystemError(Exception):
    """解释器内部错误时抛出的异常。"""

class NotImplementedError(RuntimeError):
    """抽象方法或尚未实现的操作被调用时抛出的异常。"""

class RecursionError(RuntimeError):
    """递归深度超过最大限制时抛出的异常。"""

class UnboundLocalError(NameError):
    """引用尚未绑定的局部变量时抛出的异常。"""

class ModuleNotFoundError(ImportError):
    """找不到要导入的模块时抛出的异常。"""

class IndentationError(SyntaxError):
    """源代码缩进错误时抛出的异常。"""

class TabError(IndentationError):
    """混用制表符和空格导致缩进不一致时抛出的异常。"""

class FloatingPointError(ArithmeticError):
    """浮点运算失败时抛出的异常。"""

class UnicodeTranslateError(UnicodeError):
    """Unicode 转换失败时抛出的异常。"""

class BlockingIOError(OSError):
    """非阻塞 I/O 操作无法立即完成时抛出的异常。"""

class ChildProcessError(OSError):
    """子进程相关操作失败时抛出的异常。"""

class FileExistsError(OSError):
    """创建文件或目录时目标已存在抛出的异常。"""

class FileNotFoundError(OSError):
    """请求的文件或目录不存在时抛出的异常。"""

class InterruptedError(OSError):
    """系统调用被信号中断时抛出的异常。"""

class IsADirectoryError(OSError):
    """期望文件路径但实际为目录时抛出的异常。"""

class NotADirectoryError(OSError):
    """期望目录路径但实际非目录时抛出的异常。"""

class PermissionError(OSError):
    """缺少执行操作所需权限时抛出的异常。"""

class ProcessLookupError(OSError):
    """找不到指定进程时抛出的异常。"""

class ConnectionError(OSError):
    """连接相关错误的基类。"""

class BrokenPipeError(ConnectionError):
    """向已关闭管道写入或对端关闭时抛出的异常。"""

class ConnectionAbortedError(ConnectionError):
    """连接被对端中止时抛出的异常。"""

class ConnectionRefusedError(ConnectionError):
    """连接请求被拒绝时抛出的异常。"""

class ConnectionResetError(ConnectionError):
    """连接被对端重置时抛出的异常。"""

class Warning(Exception):
    """警告类异常的基类。"""

class UserWarning(Warning):
    """用户代码发出的警告。"""

class DeprecationWarning(Warning):
    """已弃用功能发出的警告。"""

class PendingDeprecationWarning(Warning):
    """将来会被弃用的功能发出的警告。"""

class SyntaxWarning(Warning):
    """源代码语法可疑时发出的警告。"""

class RuntimeWarning(Warning):
    """可疑的运行时行为发出的警告。"""

class FutureWarning(Warning):
    """面向最终用户的未来行为变化警告。"""

class ImportWarning(Warning):
    """导入模块时可疑行为发出的警告。"""

class UnicodeWarning(Warning):
    """Unicode 相关问题发出的警告。"""

class BytesWarning(Warning):
    """bytes/str 使用可疑时发出的警告。"""

class ResourceWarning(Warning):
    """资源未正确关闭等发出的警告。"""

class EncodingWarning(Warning):
    """编码相关可疑行为发出的警告。"""

class BaseExceptionGroup(BaseException):
    """包含多个异常的异常组（PEP 654）。"""
    message: object
    exceptions: list[object]
    def __init__(self, message: object, exceptions: object) -> None: ...

class ExceptionGroup(Exception, BaseExceptionGroup):
    """仅包含普通 Exception 的异常组。"""

class finalize:
    """弱引用终结器：对象被回收时调用注册函数，可显式 detach/peek 或 atexit 控制。"""
    def __init__(self, obj: object, func: object, *args: object, **kwargs: object) -> None: ...
    def __call__(self, _: object = None) -> object: ...
    def detach(self) -> tuple[object, object, tuple[object, ...], dict[object, object]] | None:
        """取消注册并返回 (对象, 回调, 参数, 关键字参数)；对象已死亡时返回 None。"""
    def peek(self) -> tuple[object, object, tuple[object, ...], dict[object, object]] | None:
        """在保留注册的情况下查看 (对象, 回调, 参数, 关键字参数)，对象已死亡时返回 None。"""
    @property
    def alive(self) -> bool:
        """终结器是否仍处于已注册且存活状态。"""
    @property
    def atexit(self) -> bool:
        """是否在解释器退出时自动调用该终结器。"""
    @atexit.setter
    def atexit(self, value: bool) -> None:
        """设置终结器是否在解释器退出时运行。"""
    def __repr__(self) -> str: ...
    @classmethod
    def _select_for_exit(cls) -> list[finalize]: ...
    @classmethod
    def _exitfunc(cls) -> None: ...

class ellipsis:
    """Ellipsis（...）字面量的类型。"""
    def __repr__(self) -> str: ...

Ellipsis: ellipsis

class __NoDefaultType__:
    def __repr__(self) -> str: ...

__NoDefault__: __NoDefaultType__

class __TypeVar__:
    """类型变量（PEP 695 语法建的，或 typing.TypeVar(...) 建的）。按对象身份比较 / 哈希（默认语义）。"""
    def __init__(self, name: str, *constraints: object, bound: object = None,
                 default: object = ..., covariant: bool = False,
                 contravariant: bool = False, infer_variance: bool = False) -> None: ...
    def __repr__(self) -> str: ...
    def __or__(self, other: object) -> object: ...
    def __ror__(self, other: object) -> object: ...
    @property
    def __bound__(self) -> object: ...
    @property
    def __default__(self) -> object: ...
    def has_default(self) -> bool: ...
    def evaluate_bound(self) -> object: ...
    def evaluate_constraints(self) -> object: ...
    def evaluate_default(self) -> object: ...
    def __typing_subst__(self, arg: object) -> object: ...
    def __typing_prepare_subst__(self, alias: object, args: object) -> object: ...

class __ParamSpec__:
    """参数规格 **P（PEP 612）。"""
    def __init__(self, name: str, default: object = ..., *, bound: object = None) -> None: ...
    def __repr__(self) -> str: ...
    def __or__(self, other: object) -> object: ...
    def __ror__(self, other: object) -> object: ...
    @property
    def __default__(self) -> object: ...
    def has_default(self) -> bool: ...
    def evaluate_default(self) -> object: ...
    def __typing_subst__(self, arg: object) -> object: ...
    def __typing_prepare_subst__(self, alias: object, args: object) -> object: ...
    @property
    def args(self) -> object: ...
    @property
    def kwargs(self) -> object: ...

class __TypeVarTuple__:
    """类型变量元组 *Ts（PEP 646）。"""
    def __init__(self, name: str, default: object = ...) -> None: ...
    def __repr__(self) -> str: ...
    def __or__(self, other: object) -> object: ...
    def __ror__(self, other: object) -> object: ...
    @property
    def __default__(self) -> object: ...
    def has_default(self) -> bool: ...
    def evaluate_default(self) -> object: ...
    def __typing_subst__(self, arg: object) -> object: ...
    def __typing_prepare_subst__(self, alias: object, args: object) -> object: ...

class __AliasThunk__:
    """编译器 type X = ... 的右值惰性 thunk 标记（公开 TypeAliasType(name, value)
    的第二参是值本身，不能当函数调用）。"""
    fn: object
    def __init__(self, fn: object) -> None: ...

class __TypeAliasType__:
    def __init__(self, name: str, value_thunk: object, qualname: str | None = None,
                 type_params: object = ()) -> None: ...
    def evaluate_value(self) -> object: ...
    @property
    def __value__(self) -> object: ...
    @property
    def __parameters__(self) -> object: ...
    def __reduce__(self) -> object: ...
    def __repr__(self) -> str: ...
    def __or__(self, other: object) -> object: ...
    def __ror__(self, other: object) -> object: ...
    def __getitem__(self, args: object) -> object: ...

def sentinel(name: str, /, *, repr: str | None = None) -> object:
    """Create a unique sentinel object with the given name."""

def help(obj: object) -> None:
    """打印对象 obj 的文档字符串，未找到文档时输出提示。"""

def aiter(it: object) -> object:
    """返回异步可迭代对象 it 的异步迭代器（调用 __aiter__）。"""

async def anext(it: object, default: object = ...) -> object:
    """等待异步迭代器 it 的下一个值；迭代结束时返回 default 或重抛 StopAsyncIteration。"""

class NotImplementedType:
    """NotImplemented 单例的类型。"""
    def __repr__(self) -> str: ...

NotImplemented: NotImplementedType

class _GcPaused:
    def __init__(self) -> None: ...
    def __enter__(self) -> _GcPaused: ...
    def __exit__(self, *exc: object) -> bool: ...
