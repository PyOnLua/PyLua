# builtins 模块设计与使用说明

> 模块名：`builtins`（内建命名空间模块）
> 源码：`src/runtime/prelude.cpp`（模块对象注册）、`src/runtime/rt_lifecycle.cpp`（内建注册）
> 相关：[sys](sys.md)、[loadlib](loadlib.md)、[语言规范](../语言规范.md)

## 1. 定位与设计

`builtins` 不是一个独立实现的 C++ 模块，而是**VM 内建命名空间的模块视图**：

- VM 在 `vm_create` 时创建 `vm.builtins` 字典；`prelude.cpp` 随后创建一个 `T_MODULE` 对象：
  - `name = "builtins"`；
  - `globals = vm.builtins`（**同一字典**，不是副本）；
  - 注册进 `vm.modules`（即 `sys.modules['builtins']`）。
- 因此：
  - `import builtins; builtins.len` 与全局 `len` 是同一对象；
  - 修改 `builtins.x = 1` 等价于在当前 VM 的内建命名空间新增全局名 `x`（会影响后续名称查找，谨慎使用）；
  - `builtins.__dict__`/`vars(builtins)` 视图指向 `vm.builtins`（按模块通用属性访问）。
- 内建内容在 `vm_create`/`vm_bootstrap`/`prelude` 中分批注册：
  1. 基础类型对象（`object/type/int/str/list/dict/...`）与内建函数（`len/print/range/open/...`）；
  2. `rt_reg_builtins`、`rt_reg_async_match`、`rt_reg_class`；
  3. `rt_register_loadlib` 挂载 `loadlib`；
  4. `_prelude.pyl` 注入异常层级、`NotImplemented`、`Ellipsis`、`aiter/anext`、`help`、`gc.paused` 等脚本层内建对象。
- `builtins` 模块本身不负责 GC 根：`vm.builtins` 是 VM 的根字典；模块对象由 `vm.modules` 持有。
- 在子线程独立 VM 中，`builtins` 是该 VM 自己的内建命名空间；不同 VM 的 `builtins` 不是同一字典，修改互不影响。

## 2. 接口

`builtins` 没有自定义 C++ API；其内容即 VM 的内建命名空间。常用成员包括：

- **类型**：`object` `type` `int` `float` `bool` `str` `bytes` `bytearray` `list` `tuple` `dict` `set` `frozenset` `range` `slice` `memoryview` `array` 等；
- **函数**：`len` `print` `range` `open` `iter` `next` `enumerate` `zip` `map` `filter` `sorted` `reversed` `sum` `min` `max` `abs` `round` `isinstance` `issubclass` `getattr` `setattr` `hasattr` `delattr` `id` `hash` `repr` `chr` `ord` `input` `format` `compile` `eval` `exec` `__import__` `loadlib` 等；
- **异常**：`BaseException` `Exception` `ValueError` `TypeError` `RuntimeError` `OSError` 及其子类（由 `_prelude.pyl` 建立）；
- **特殊/内部**：`__create_class__`、`__build_class__`、`__import__`、`__name__` 等（第三方/标准库依赖）；
- **协议对象**：`NotImplemented`、`Ellipsis`、`aiter`、`anext`、`help`。

> 完整内建函数与类型方法见[语言规范 §8](../语言规范.md)与[标准库说明](../标准库说明.md)。

## 3. 使用示例

```python
import builtins

print(builtins.len([1, 2, 3]) == len([1, 2, 3]))
print(builtins.__name__)
print(hasattr(builtins, 'loadlib'), hasattr(builtins, '__import__'))
print(builtins.int('42') + 1)

# 模块视图与全局内建共享同一字典：可动态探测内建是否存在
names = [n for n in ('print', 'len', 'range', 'loadlib', 'open') if hasattr(builtins, n)]
print(sorted(names))

# 不推荐：污染内建命名空间（仅演示，实际代码请避免）
builtins._demo_flag = 123
print(_demo_flag)
del builtins._demo_flag
print(hasattr(builtins, '_demo_flag'))
```

预期输出：

```
True
builtins
True True
43
['len', 'loadlib', 'open', 'print', 'range']
123
False
```

## 4. 限制与注意事项

- **修改内建是全局性的（当前 VM）**：`builtins.foo = ...` 会影响该 VM 内所有模块的名称解析；标准库/第三方库可能依赖既有内建，生产代码不要随意覆盖或删除内建名。
- **不要依赖未公开内部名**：`__create_class__` 等是引擎/脚本前端内部协议，可能随版本调整；用户代码应使用常规类定义语法。
- **每 VM 独立**：不同线程 VM 的 `builtins` 不共享；主 VM 注入的全局名不会自动出现在 worker VM。
- **`builtins` 模块只读性**：当前实现允许属性写删（因为 `globals` 就是 `vm.builtins`）；与某些“只读模块视图”的预期不同，需要保护时由宿主/脚本自行约束。
- **`__builtins__` 与 `builtins`**：模块全局中的 `__builtins__` 可能是字典或模块对象（取决于执行上下文）；需要稳定访问请 `import builtins`。
- **GC/根**：`vm.builtins` 是根字典；向其中塞入大量对象会延长其生命周期，注意清理。

## 5. 相关文档

- [sys 模块](sys.md)
- [loadlib 内建](loadlib.md)
- [语言规范](../语言规范.md)
- [标准库说明](../标准库说明.md)
- [VM 整体架构与程序流程](../VM整体架构与程序流程.md)
