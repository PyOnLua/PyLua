# locale 模块（原生内核 `_locale` + 脚本前端 `locale`）设计与使用说明

> 原生内核：`_locale`，源码 `src/runtime/stdlib_sys.cpp`（`loc_getpreferredencoding`），启动期注册
> 脚本前端：`stdlib/locale.pyl`
> 相关：[os](os.md)、`sys.getdefaultencoding()`（见 [sys](sys.md)）

## 1. 定位与设计

`locale` 当前只提供一个核心能力：**系统首选编码名** `getpreferredencoding()`。

- **`_locale` 原生实现**：
  - Windows：取 `GetACP()`，返回 `"cp<代码页>"` 形态（如 `cp936`、`cp1252`、`cp65001`）；
  - POSIX：取 `nl_langinfo(CODESET)`，空值兜底 `"UTF-8"`；
  - 结果**进程级缓存**：系统值进程内不变，首次调用计算后命中缓存，后续调用零成本。
- **编码契约**：本仓 `str` 内部恒 UTF-8，`sys.getdefaultencoding() == 'utf-8'`；文件名、环境变量、路径等系统边界按 `getpreferredencoding()` 与 UTF-8 互转（`native os` 族与 `open()` 已按此实现，转换归口 `codec.cpp`）。
- **脚本前端 `locale.pyl`**：仅 `from _locale import getpreferredencoding`，不提供完整 `locale` 模块的 `setlocale`/`localeconv`/`format_string` 等（见限制）。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `locale.getpreferredencoding(do_setlocale=True)` | 返回系统首选编码名字符串；当前实现忽略 `do_setlocale` 参数（兼容占位） |

## 3. 使用示例

```python
import locale

enc = locale.getpreferredencoding()
print(isinstance(enc, str), len(enc) > 0)
print(enc == locale.getpreferredencoding())

# 与 UTF-8 内部契约配合：系统边界编码转换
text = '中文abc'
raw = text.encode('utf-8')
print(raw.decode('utf-8') == text)
```

预期输出（`enc` 具体值随系统区域设置）：

```
True True
True
True
```

## 4. 限制与注意事项

- **不是完整 `locale` 模块**：没有 `setlocale`、`localeconv`、`strcoll`、`strxfrm`、`format_string`、`normalize`、`getlocale`、`getencoding` 等；需要这些 API 的第三方库需适配或使用替代方案。
- **`do_setlocale` 参数**：接受但不改变行为；`getpreferredencoding(False)` 与无参结果相同。
- **缓存**：进程级缓存，运行期修改系统区域设置不会刷新；需要新值需重启进程。
- **边界转换**：`os`/`open()` 等系统边界使用该编码与 UTF-8 互转；若系统编码与文件实际编码不符，可能出现乱码/解码错误；跨平台数据建议显式 `encoding='utf-8'`。
- **线程安全**：只读缓存，首次初始化由 C++ 静态/原子保护；多 VM 线程并发安全。

## 5. 相关文档

- [os 模块](os.md)
- [sys 模块](sys.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
