# 计划：`.py` 后缀源码支持（Python 兼容）

## Context

为让 PyLua 直接跑 Python 源码树，`.py` 须被当作与 `.pyl` 同格式的源码（同一方言、同一编译器）。经勘察：

- **已可用、无需改**：`pylua foo.py`、`pyluac foo.py`、嵌入 `run_file("x.py")`——入口只特判 `.plc`（`cli/pylua_main.cpp:237`），其余一律按源码读。traceback 源码回显、`compile()`、stdlib 脚本、构建/打包脚本均不依赖 `.pyl` 后缀做判断。
- **真正的缺口在 import 链**：`src/runtime/import.cpp` 的探测序把后缀硬编码在 4 处，`.py` 模块目前完全不可导入。

**已确认的两项裁定**
1. **探测序 = 源码层内殿后**：`.pyl` 两形态 → `.py` 两形态 → `.plc` 两形态 → `.pil`。保住现有"源码优先"不变式（`import.cpp:357`），陈旧 `.plc` 不会遮蔽较新的 `.py`。
2. **`.py` 享受同 `.pyl` 的邻位 `.plc` 缓存**，并加**来源一致性校验**（`.plc` 已持久化源文件名，`serial.cpp:120-123`，零格式变更）。

## 实施

### 1. `src/runtime/import.cpp`（核心，6 处）

**(a) 源码后缀表**——`module_locatable` 前新增文件级常量，探测循环与文档共用同一口径：
```cpp
// 源码后缀（序即优先级）：.pyl 原生 / .py Python 兼容后缀（同 .pyl 方言，源码层殿后）
static const char* const SRC_EXTS[] = {".pyl", ".py"};
```

**(b) 探测循环 ①②（`import.cpp:354-384`）**——两个平铺循环改为"后缀 × 形态"嵌套循环，FS 与 `.plz` 归档共用同一循环体（条目名同源，归档内 `.py` 自动支持）：
```cpp
for (const char* ext : SRC_EXTS) {                 // ①-④ 源码：两后缀 × 两形态
  for (int form = 0; form < 2 && !src; form++) {   // 0=目录包（包优先） 1=模块文件
    std::string ent = form == 0 ? rel + "/__init__" + ext : rel + ext;
    for (auto& r : roots) {
      std::string cand = r + "/" + ent;
      from_archive = is_plz_root(r);
      src = from_archive ? pyl_zip_read_entry(vm, r.c_str(), ent.c_str(), &len)
                         : read_file(cand.c_str(), &len);
      if (src) { found = cand; is_pkg = (form == 0); break; }
    }
  }
  if (src) break;
}
```
同步改上方注释块为"七步探测"（原③④⑤顺延为⑤⑥⑦，原注释内容保留）；`import.cpp:173-175`、`:334-336` 的"五形态"改"七形态"。

**(c) `module_locatable`（`import.cpp:176-187`）**——`cands[5]` 扩为 7 项，追加 `rel + ".py"`、`rel + "/__init__.py"`。漏改的后果是静默的：`import nest.deep` 会对 `__init__.py` 包走空壳父回退，父 `__init__` 不执行。

**(d) `plc_neighbor_of`（`import.cpp:217-222`）——必修坑**——现只认 `.pyl`，对 `x.py` 原样返回；快路径会把源码本身当 `.plc` 反序列化，失败后 `pyl_serialize` **把字节码写回 `x.py`，覆盖用户源码**。改为 `.pyl`/`.py` 均映射 `.plc`，非源码后缀返回空串；调用点 `:395` 与写回点 `:421` 加 `!plc_path.empty()` 守卫。

**(e) 邻位缓存来源一致性校验（`import.cpp:403-410`）**——同茎双源码形态共用一个 `x.plc`，缓存可能产自其后被删的另一形态。新增小助手并在快路径使用：
```cpp
// 邻位缓存须产自当前命中的源码：.plc 持久化的源文件名 basename == found 的 basename。
// 不一致 = 非本源码所出 → 视同陈旧，重编译覆写。只比 basename（缓存恒为同目录邻位，
// 目录拼法差异不触发）；空源名 / strip 产物 "<script>" = 来源未知 → 不拦（维持旧行为）。
static bool plc_cache_from(const Proto* q, const std::string& found);
```
```cpp
if (q && !plc_cache_from(q, found)) q = nullptr;   // 落回重编译覆写
```
校验在 `pyl_deserialize_buf` 之后、任何分配点之前完成（纯字符串比较，无 GC 窗口）。对现有纯 `.pyl` 场景零行为变化。

**(f) `__path__` 切片（`import.cpp:434`）**——`found.size() - strlen("/__init__.pyl")` 硬编码 13 字符，`__init__.py` 会多切 1 个字符。改为按最后一个 `/` 截断：`found.substr(0, found.rfind('/'))`。

### 2. `cli/pyluac_main.cpp:1,23`（各一行）

用法文本 `file.pyl` → `file.pyl|file.py`。功能本就可用，仅提示文本。

### 3. 文档同步（只改描述现行探测序/缓存规则的约束性语句）

| 文件 | 位置 | 改动 |
|---|---|---|
| `docs/使用说明.md` | L103 | "模块是 `<name>.pyl` 文件" → 加 `.py`（兼容后缀，同茎并存 `.pyl` 优先） |
| | L105 / L107 | "父五形态"→七形态；"五步同序"→七步同序，列出完整序 |
| | L109 / L111 | 邻位缓存"命中 `.pyl` 后"→"命中 `.pyl`/`.py` 后"+来源校验一句；`.plz` 条目类型加 `.py` |
| | 快速开始 L32-60 | 补一句 `.py` 可直接运行/导入 |
| `docs/语言规范.md` | L176 / L177 | "父五形态"；"五步探测"→七步；缓存"①②命中"→"①-④命中"+来源校验 |
| | L228-229 | "同位 `.pyl` 恒优先"→"同位源码（`.pyl`/`.py`）恒优先"；`.plz` 共容类型加 `.py` |
| `README.md` | L12 / L86 | 运行示例加 `script.py` 一行；`.plz` 条目类型加 `.py` |
| `docs/已知问题.md` | L134 quirk ② | 同上措辞；按现行体例补本项交付/验收条目 |
| `技术方案.md` | L273 附近 | 沿 v0.13 增补行体例补一行 |

版本标注沿用 docs 现行最新口径 v0.15（不新造版本号）。

### 4. 测试：`tests/suite/316_py_ext.pyl` + `316_py_ext.out`（号空闲）

期望输出为 PyLua 特有口径，**手冻**、纯 ASCII。夹具运行期产 `build/_316_pyext/`，suite 自仓库根运行，写法照 `298_initpkg` / `300_plccache` / `280_plz_import` 先例（幂等 mkdir + 覆写）。覆盖：

1. **模块**：`pymod.py` 导入；`__file__` 以 `pymod.py` 结尾；邻位 `pymod.plc` 落位；重导走快路径（`.plc` mtime 不变）；改源后回拨 `.plc` → 重编译。
2. **优先级**：`both.pyl`+`both.py` → `.pyl`；`mix.pyl`+`mix/__init__.py` → `.pyl`；`amb.py`+`amb/__init__.py` → 包；**源码先于字节码**：pyluac 产的有效 `shadow.plc`（内容不同）+ 较新的 `shadow.py` → 取 `.py`。
3. **目录包**：`pypkg/__init__.py` + `leaf.py` 相对导入，`__file__`/`__path__` 正确（抓 f 的切片坑）；不先 `import nest2` 直接 `import nest2.deep`，父 `__init__.py` 先执行（抓 c 的漏登记）。
4. **来源一致性校验（双向，抓 e）**：缓存产自 `dup.pyl` → 删 `.pyl` → 写 `dup.py` 并把 mtime 回拨到早于 `.plc` → 导入须得 `.py` 内容；反向 `rev.py` → 删 → `rev.pyl`（回拨）→ 得 `.pyl` 内容。
5. **`.plz` 归档**：条目 `zpy.py` + `zpkg/__init__.py` + `zpkg/leaf.py`。
6. **CLI 冒烟**：`subprocess` 起 `build\pylua` 跑 `hello.py`（内 import 同目录 `.py`），断言 rc 与输出。
7. **未命中**：仍抛 `ImportError: No module named`。

## 明确不做（留档）

- **stdlib 引导探测链**（`prelude.cpp:85-116` `probe_stdlib_file`）不扩 `.py`：标准库已裁定 `stdlib/*.pyl` 单一源头，扩了只给每次 VM 创建的约 22 个名字各添一次落空探测。
- **`--test-suite` runner**（`cli/pylua_main.cpp:67,79`）仍只收 `.pyl`：测试组织方式，非源码查找优先级；且其 `.out` 配对硬编码剥 4 字符，收 `.py` 须一并改。
- **构建/打包**（`build.sh:47,118`、`tools/embed_stdlib.py`）不动：stdlib 保持 `.pyl`。
- **PEP 263 编码声明**仍不识别：非 UTF-8 的 `.py` 照旧走 `--source-encoding`（存量行为）。

**行为说明**：脚本目录里的同名 `.py`（如 `json.py`）会像 CPython 一样遮蔽懒载标准库模块（急载名单内的模块不受影响，存量行为）。`.plc` 与 `.pil` 的探测前多出至多 2 次落空的 `fopen`，无需性能门禁。

## 验证

```bash
bash build.sh release                                   # 全量重编（未动 pyl.h，无需额外清二进制）
./build/pylua --test-suite tests/suite                  # 常态：期望 116/116（115 + 316）
PYLUA_GC_STRESS=1 ./build/pylua --test-suite tests/suite  # stress 档同绿
./build/tests                                           # C++ 单测基线不回归
```

重点回归：`274_syspath`、`280_plz_import`、`298_initpkg`、`300_plccache`、`301_stdlib_files`（现有 `.pyl` 行为零变化）。

手工冒烟：临时目录放带 BOM+CRLF 的 `.py`，直接 `pylua` 运行并用 `-c "import ..."` 导入；同目录并存 `x.pyl`/`x.py` 确认取 `.pyl`；导入 `.py` 后确认源码文件未被改写、旁边生成 `x.plc`。