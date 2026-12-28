# csv 模块（原生内核 `_csv` + 脚本前端 `csv`）设计与使用说明

> 原生内核：`_csv`（外置 `.pil`：`src/ext/csv/csv_core.cpp`，构建为 `build/Lib/_csv.pil`）
> 脚本前端：`stdlib/csv.pyl`
> 相关：[io](io.md)（`StringIO`）、[标准库说明](../标准库说明.md)

## 1. 定位与设计

`csv` 采用“**C++ 状态机插件 + 脚本方言/字典读写前端**”：

- **`_csv` 内核**（2026-12-23 从内置 `runtime/csv_mod.cpp` 迁出为 `.pil` 插件，函数名/参数形状/错误文案与内置版一致）：
  - CPython `_csv.c` 的 reader/writer 状态机移植：九态解析机、两遍 writer join、方言校验、注册表、`field_size_limit`；
  - 三个插件对象：`Dialect`、`reader`、`writer`；模块导出 `QUOTE_*`（`MINIMAL/ALL/NONNUMERIC/NONE/STRINGS/NOTNULL`）、`Error`、`__version__`（`"1.0"`）、`__doc__`、`reader/writer/Dialect`、`register_dialect/unregister_dialect/get_dialect/list_dialects/field_size_limit`；
  - `_dialects` 注册表是普通 `dict`；内置 `excel`/`excel-tab`/`unix` 方言由脚本层注册；
  - 插件对象不可脚本继承（`Dialect`/reader/writer 为专有原生类型）；`type(r).__name__` 为 `'reader'`（CPython 为 `'_csv.reader'`）；
  - 错误类 `Error` 由插件用 `Exception` 动态创建，异常消息文案对齐 CPython。
- **`csv` 脚本前端**：
  - 导出 `_csv` 公共面，并实现脚本类 `Dialect`（校验合法属性）、`excel`/`excel_tab`/`unix_dialect`、`DictReader`/`DictWriter`、`Sniffer`；
  - 注册内置方言到 `_csv` 注册表；
  - 适配本仓语言差异：`max(key=)` 缺失用 `_maxby`、`dict.keys() - list` 先转 `set`、`complex` 兜底 `float`、`self.__class__` → `type(self)`、正则占有量词改贪婪、raw string 改普通字符串双反斜杠；
  - `csv` 模块的 `__all__` 不被 `from csv import *` 识别（本仓通用行为，会多带出 `re`/`StringIO`）。
- **依赖**：`import csv` 触发脚本前端，加载 `build/Lib/_csv.pil`；构建未产出时导入失败。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `reader(csvfile, dialect='excel', **fmtparams)` | 返回行迭代器（每行 `list`） |
| `writer(csvfile, dialect='excel', **fmtparams)` | 返回 writer；`writerow(row)` / `writerows(rows)` |
| `DictReader(f, fieldnames=None, restkey=None, restval=None, dialect='excel', **kw)` | 字典行读取（`fieldnames`/`restkey`/`restval`/`line_num`） |
| `DictWriter(f, fieldnames, restval='', extrasaction='raise', dialect='excel', **kw)` | 字典行写出（`writeheader()`/`writerow`/`writerows`） |
| `Dialect` / `excel` / `excel_tab` / `unix_dialect` | 方言类/预置方言 |
| `Sniffer` | 方言嗅探（`sniff`/`has_header`） |
| `register_dialect` / `unregister_dialect` / `get_dialect` / `list_dialects` | 方言注册表 |
| `field_size_limit([new_limit])` | 字段长度上限 |
| `QUOTE_MINIMAL` `QUOTE_ALL` `QUOTE_NONNUMERIC` `QUOTE_NONE` `QUOTE_STRINGS` `QUOTE_NOTNULL` | 引号策略 |
| `Error` | CSV 异常类 |

方言属性：`delimiter`、`quotechar`、`escapechar`、`doublequote`、`skipinitialspace`、`lineterminator`、`quoting`、`strict`。

## 3. 使用示例

```python
import csv
import io

buf = io.StringIO()
w = csv.writer(buf)
w.writerow(['name', 'qty'])
w.writerow(['apple', 3])
w.writerow(['a,b', 'say "hi"'])
text = buf.getvalue()
print(len(text) > 0)

buf.seek(0)
rows = list(csv.reader(buf))
print(rows)

# DictReader
data = 'name,qty\napple,3\nbanana,5\n'
drows = list(csv.DictReader(io.StringIO(data)))
print(drows[0]['name'], drows[1]['qty'])

# DictWriter
out = io.StringIO()
dw = csv.DictWriter(out, fieldnames=['name', 'qty'])
dw.writeheader()
dw.writerow({'name': 'pear', 'qty': 7})
print(out.getvalue().splitlines())

# 自定义方言
csv.register_dialect('pipe', delimiter='|', lineterminator='\n')
pout = io.StringIO()
csv.writer(pout, 'pipe').writerow(['a', 'b'])
print(pout.getvalue().strip())
csv.unregister_dialect('pipe')

# Sniffer
print(csv.Sniffer().sniff('a;b\n1;2\n').delimiter)
```

预期输出（换行/引号按状态机结果）：

```
True
[['name', 'qty'], ['apple', '3'], ['a,b', 'say "hi"']]
apple 5
['name,qty', 'pear,7']
a|b
;
```

## 4. 限制与注意事项

- **依赖 `.pil`**：`_csv.pil` 是构建产物；发布时需随 `Lib/` 携带。
- **不可脚本继承**：`_csv.reader`/`writer`/`Dialect` 为专有原生对象，不能 `class MyReader(csv.reader)`；需要扩展请包装组合。
- **`Dialect` 校验**：脚本 `Dialect` 子类须合法设置方言属性；`delimiter`/`quotechar` 等长度/取值校验按实现，非法抛 `TypeError`/`ValueError`。
- **`DictReader`/`DictWriter` 行为**：`restkey`/`restval` 处理多余/缺失列；`DictWriter` 默认 `extrasaction='raise'`，多余键抛 `ValueError`；`writeheader()` 仅写表头一次。
- **`field_size_limit`**：超限字段抛 `_csv.Error`；设置新上限返回旧值（CPython 语义）。
- **`__all__`**：`from csv import *` 会多带出 `re`/`StringIO`（本仓通用限制）。
- **`Sniffer`**：启发式嗅探，复杂/歧义输入可能误判；生产解析建议显式指定 dialect。
- **编码**：CSV 文本层由传入文件对象决定（`StringIO` 为 `str`；二进制文件需自行解码/编码）；本仓 `open()` 文本模式支持 `encoding`/`newline`。
- **线程**：方言注册表是模块级（每 VM）；不同 VM 各有注册表；不要跨 VM 线程共享 `reader`/`writer` 对象。

## 5. 相关文档

- [io 模块](io.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)（csv 偏差清单）
- [嵌入指南](../嵌入指南.md)（`.pil` 随包分发）
