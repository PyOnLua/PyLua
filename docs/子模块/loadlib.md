# loadlib 内建设计与使用说明

> 名称：`loadlib`（内建函数，不是模块）
> 源码：`src/runtime/loadlib.cpp`
> 相关：[插件开发](../插件开发.md)、[插件 C++ 封装](../插件C++封装.md)、[嵌入指南](../嵌入指南.md)、[标准库说明](../标准库说明.md)

## 1. 定位与设计

`loadlib(path, symbol)` 是 PyOnLua 的**二进制扩展库装载原语**，语义参考 Lua `package.loadlib`：

- `.pil` 本质是平台动态库（Windows DLL / POSIX SO），导出 `pyl_abi_version()` 与一个或多个 `pyl_module_*` 入口；
- `loadlib` 打开动态库、解析符号并做 **ABI 版本检查**：
  - 未导出 `pyl_abi_version` 视为 v1（已不兼容，拒绝）；
  - 导出值必须落在 `[PYL_ABI_MIN_VERSION, PYL_ABI_VERSION]`（当前 ABI v12，70 槽）；
- 返回一个**可调用原生包装对象**：调用它即执行插件入口（`pyl_cfun_t` 签名，经 `ext_trampoline` 桥接，自动设置 `ext_args_base/ext_nargs/ext_kw/ext_self`，处理异常与根帧）；
- 特殊符号 `"*"`：只加载/链接动态库并做 ABI 校验，返回 `True`（Lua 语义），不解析具体入口；
- 动态库**进程级不卸载**（与 Lua 类似，避免已注册函数/类型悬空）；`vm_destroy` 只释放 VM 侧包装与私有状态，不 `dlclose`；
- 路径必须是真实文件系统路径（不做 `sys.path`/`Lib` 搜索）；`import` 机制加载 `.pil` 时复用同一套 `pyl_ext_wrap_entry` 桥接；
- 插件私有状态：per-VM 节点由 `vm_destroy` 统一释放；`pyl_obj_hooks` 对象由插件自管生命周期；异常通过 `PylThrown`/`err_pending` 单通道传播。

## 2. 接口

```python
f = loadlib(path: str, symbol: str)
```

| 参数 | 说明 |
|---|---|
| `path` | 动态库真实路径（`.pil`/`.dll`/`.so`/`.dylib`） |
| `symbol` | 导出入口名，或 `"*"` 仅链接 |
| 返回 | 可调用原生包装对象；`"*"` 时返回 `True` |
| 失败 | 打开失败/符号缺失/ABI 不匹配抛 `ImportError`；参数类型错误抛 `TypeError` |

插件入口符号通常命名为 `pyl_module_<name>`，签名遵循 C99 `pyl_ApiV1`（见[插件开发](../插件开发.md)）。

## 3. 使用示例

最小用法（路径按实际构建调整）：

```python
import os

# 仅链接并做 ABI 校验
ok = loadlib('build/Lib/_base64.pil', '*')
print('linked:', ok)

# 取得模块入口并调用（返回模块对象）
entry = loadlib('build/Lib/_base64.pil', 'pyl_module__base64')
print('callable:', callable(entry))
m = entry()
print(m.__name__)
```

典型插件（C 侧）：

```c
/* mylib.c：导出 pyl_abi_version 与模块入口 */
int pyl_abi_version(void) { return 12; }

pyl_value pyl_module_mylib(const pyl_ApiV1 *api, pyl_vm *vm,
                           uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    pyl_value m = api->new_module(vm, "mylib");
    /* api->module_set(...) 挂函数/常量 */
    return m;
}
```

```python
m = loadlib('path/to/mylib.pil', 'pyl_module_mylib')()
```

> 示例依赖构建产物存在；若 `_base64.pil` 未构建，`loadlib` 会抛 `ImportError`（"could not load library"）。模块入口调用约定见 `src/host/pylua_ext.h` 与[插件开发](../插件开发.md)。

## 4. 限制与注意事项

- **ABI 版本必须匹配**：当前宿主 `PYL_ABI_VERSION == 12`，`PYL_ABI_MIN_VERSION` 可能拒绝过旧插件；升级 ABI 后需用新头文件重建 `.pil`。
- **不卸载**：进程内动态库保持映射；若宿主显式 `dlclose(pylua.dll)`，须确保所有 VM 已销毁且无存活 `.pil` 引用。
- **依赖库搜索**：`.pil` 依赖的第三方动态库须位于系统 DLL/库搜索路径，或静态链接进 `.pil`；`loadlib` 不改变搜索路径。
- **路径**：只接受真实文件系统路径；不会像 `import` 那样按 `sys.path`/`Lib` 搜索。
- **`"*"` 语义**：只验证可加载与 ABI，不检查入口符号；适合预加载/探测。
- **错误诊断**：`loadlib` 错误信息包含路径、符号或版本；详细插件调试见[插件开发](../插件开发.md)。
- **线程**：插件入口在调用它的 VM 线程执行；插件不得跨 VM 线程共享 `Value`/`GCObject*`，跨线程数据用 `serialize`/`thread_shared`。
- **安全**：插件是受信任原生代码，拥有宿主进程全部权限；不要加载不可信 `.pil`。

## 5. 相关文档

- [插件开发](../插件开发.md)
- [插件 C++ 封装](../插件C++封装.md)
- [嵌入指南](../嵌入指南.md)
- [标准库说明 §3.1](../标准库说明.md)
- [ABI 版本与句柄说明](../ABI-v7-移除pin-unpin与布局清理_2026-12-05.md)（历史布局文档，当前以源码 `pyl.h` 为准）
