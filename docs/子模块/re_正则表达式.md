# re 正则表达式 模块（原生内核 `_re` + 脚本前端 `re`）设计与使用说明

> 原生内核：`_re`，源码 `src/runtime/regex.cpp`，惰性注册
> 脚本前端：`stdlib/re.pyl`
> 相关：`binascii`/`codecs`（标准库）、[已知问题](../已知问题.md)

## 1. 定位与设计

`re` 采用“**自研回溯引擎 + 脚本编译缓存**”：

- **`_re` 原生内核**：
  - 零外部依赖的回溯正则引擎，支持：字面量、`.`、字符类（含 POSIX `[:alpha:]` 等）、量词（`* + ? {m,n}` 及非贪婪）、分组（捕获/非捕获/命名组）、反向引用、前后顾（lookahead/lookbehind）、条件组、锚点（`^ $ \A \Z \b \B`）、`bytes`/`str` 两种模式；
  - 标志：`I/IGNORECASE`、`M/MULTILINE`、`S/DOTALL`（位值 2/4/8）；`str` 模式字符类按 Unicode 码点区间处理，`bytes` 模式按 256 位图；
  - 安全限制：`RE_STEP_LIMIT = 1_000_000` 步、`RE_DEPTH_LIMIT = 8000` 递归深度、`RE_PARSE_MAXDEPTH = 200` 解析嵌套、`RE_PROG_MAX = 1_000_000` 发射指令；超限抛 `re.error`（防灾难性回溯/炸弹模式）；
  - 类型：`Pattern`（`compile` 返回）、`Match`（匹配结果）；方法含 `match/search/fullmatch/findall/finditer/sub/subn/split` 与 `group/groupdict/groups/start/end/span`；
  - `Pattern.pattern` 与 `Pattern.groupindex()` 是**方法形**（不是属性）；`Match` 方法按通用对象分发；
  - `escape()` 转义特殊字符。
- **`re` 脚本前端**：
  - 编译缓存 `_compile(pattern, flags)`：`MAXCACHE = 512`，同 `(pattern, flags)` 只编译一次；`purge()` 清缓存；
  - 模块级 `match/search/fullmatch/findall/finditer/sub/subn/split/compile/escape`；
  - 标志：`I/IGNORECASE`、`M/MULTILINE`、`S/DOTALL`；`VERBOSE/X` 在脚本层剥除未转义空白与 `#` 注释后再交内核；`A/ASCII`、`U/UNICODE` 接受但不传给内核（引擎本按 ASCII/码点规则）；
  - `Pattern = type(_re.compile(''))`、`Match = type(_re.compile('').match(''))`；`error` 从 `_re` 导出；
  - `subn` 的替换次数由同一模式的 `findall` 计数（匹配走两遍）。
- **GC/重入**：匹配/替换期间使用 `RootScope` 挂根；`sub` 回调里创建的 `Match` 与回调产物由调用方 `RootScope` 覆盖；`bytearray` 主体在 `Match` 建立后可被 `sub` 回调修改/缩短，引擎对主体长度变化有防护（`ReMatch` 创建时校验）。

## 2. 接口概览

### 2.1 原生 `_re`

| 接口 | 说明 |
|---|---|
| `compile(pattern[, flags])` | 返回 `Pattern` |
| `escape(str)` | 转义特殊字符 |
| `error` | 异常类 |
| `I/IGNORECASE` `S/DOTALL` `M/MULTILINE` | 标志常量 |

`Pattern` 方法：`match/search/fullmatch/findall/finditer/sub/subn/split/pattern()/groupindex()`。
`Match` 方法：`group/groupdict/groups/start/end/span`。

### 2.2 脚本 `re`

| 接口 | 说明 |
|---|---|
| `compile(pattern, flags=0)` | 带缓存编译 |
| `match/search/fullmatch(pattern, string, flags=0)` | 模块级匹配 |
| `findall/finditer(pattern, string, flags=0)` | 查找全部 |
| `sub/subn(pattern, repl, string, count=0, flags=0)` | 替换（`repl` 可为字符串或可调用） |
| `split(pattern, string, maxsplit=0, flags=0)` | 分割 |
| `escape(str)` / `purge()` | 转义 / 清编译缓存 |
| `Pattern` / `Match` / `error` | 类型与异常 |
| `I/M/S/X/A/U` 及其长名 | 标志常量 |

## 3. 使用示例

```python
import re

m = re.search(r'(?P<word>[a-z]+)-(\d+)', 'abc-123')
print(m.group('word'), m.group(2), m.span())

print(re.findall(r'\d+', 'a1b22c333'))
print(re.sub(r'\s+', ' ', '  a   b  ').strip())
print(re.split(r'[,;]', 'a,b;c'))

p = re.compile(r'^x', re.M)
print(p.search('y\nx').start())

# 前后顾与条件组
m2 = re.search(r'(?<=@)[a-z]+', '@user')
print(m2.group(0))
print(re.fullmatch(r'a(b)?(?(1)c|d)', 'abc') is not None)
print(re.fullmatch(r'a(b)?(?(1)c|d)', 'ad') is not None)

# 转义
print(re.escape('a+b'))

try:
    re.compile('(')
except re.error:
    print('compile error')
```

预期输出：

```
abc 123 (0, 7)
['1', '22', '333']
a b
['a', 'b', 'c']
2
user
True
True
a\+b
compile error
```

## 4. 限制与注意事项

- **支持范围**：不是 PCRE/CPython `re` 全量实现；不支持 `re.VERBOSE` 原生位（脚本层预处理）、`re.DEBUG`、locale 相关标志、`\p{...}` Unicode 属性类等；`ASCII/UNICODE` 位被接受但不改变引擎行为。
- **回溯预算**：步数/深度/指令数超限抛 `re.error`；复杂嵌套量词可能触发限制，应改写为更确定性的模式。
- **`Pattern.pattern` 与 `groupindex` 是方法**：`p.pattern` 返回绑定方法而不是字符串，需 `p.pattern()`；`p.groupindex()` 返回字典。依赖 CPython 属性的代码需适配。
- **`subn` 两遍匹配**：替换次数通过 `findall` 统计；若替换回调有副作用，注意 `subn` 会多一次匹配扫描（回调只执行一次，但匹配遍历两遍）。
- **`repl` 回调与主体修改**：`sub` 回调中可分配/触发 GC，但不要依赖 `Match` 持有可变的 `bytearray` 原缓冲；主体长度变化时引擎有保护，仍建议用不可变 `str`/`bytes`。
- **编译缓存**：全局（每 VM 模块级）`_cache` 最多 512 项；大量动态模式会淘汰旧项；可用 `re.purge()` 清空。
- **线程**：`Pattern`/`Match` 属于创建 VM；不要跨线程传 `Value`；不同 VM 各有编译缓存。
- **错误类型**：`re.error` 继承 `Exception`（具体基类由 `_prelude` 建立）；非法模式/超限抛 `re.error`。

## 5. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)（`re` 语义偏差清单）
- [语言规范：字符串与正则](../语言规范.md)
- [binascii 模块](binascii.md)
