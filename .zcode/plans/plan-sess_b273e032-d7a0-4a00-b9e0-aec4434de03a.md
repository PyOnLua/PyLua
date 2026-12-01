## 本轮动作（仅保存文档，不实施）

新建 `docs/Python兼容路线图.md`，把已讨论定稿的兼容路线固化下来。**不修改任何代码、测试、构建脚本**；是否实施由后续单独决定。

文档内容（对应已确认的全部决策）：

1. 背景与定位：接口级兼容、纯 `.pyl` 优先、语义基线 3.12/局部 3.15、三层标准库、不支持 `.pyd` C-ABI。
2. 现状盘点与 P0 共用底座缺口（12 项：os 面、time 面、回溯、io、内建原语、datetime、sys、json、hashlib/binascii、copy/copyreg、inspect/importlib、文本工具）。
3. 语言层：`slice` 一等类型；`complex` 不在核心引入；**`1j` 不支持**并记偏差。
4. `.pil` 外置策略：新原生模块默认 `.pil`；现有内置不迁；写明 `.pil` 固有限制。
5. Phase D 外置参考实现：`hashlib.pil`（CPython C 实现参考、核心零改动）与 `complex.pil`（需插件数值协议钩子、约 300–600 行核心；无 `1j`），以及 `hmac/secrets/uuid`、`cmath` 的后置依赖。
6. mimalloc：探测到即默认全进程 override（构建注入、`-fno-exceptions` 下的 operator new/delete、DLL/CRT 边界与风险）；不引入 `mi_stl_allocator`。
7. `OrderedDict` 补接口；`serialize` 为唯一序列化底座（无 pickle/marshal）；`tarfile` 暂缓、网络/TLS 以后、threading/GUI/pip 不做。
8. 分阶段实施计划（Phase A/B/C/D）、C++ 规模估算（核心约 750–1,550 行，不含外部插件代码）、验收与维护约定。

## 校验

- 仅新增一篇 Markdown；内部链接指向现有 `docs/已知问题.md`、`docs/标准库说明.md`、`docs/插件开发.md`。
- 完成后 `git status` 只出现该新增文档，确认未改动代码、测试与构建脚本。