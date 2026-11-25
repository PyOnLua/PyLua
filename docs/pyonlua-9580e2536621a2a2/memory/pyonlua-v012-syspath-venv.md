---
name: pyonlua-v012-syspath-venv
description: v0.12
  sys.path真数据源+PYLUAPATH拆分+venv消费端交付；import读活list/set_script_dir反射path[0]/pyvenv.cfg三形态site-packages；.pyl扩展CPython不识别故274/275手冻
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 sys.path/venv 轮（2026-11-21）：

- **sys.path 真数据源**：import.cpp roots 构建改为**每次 import 读 sys.path 活 list**（modules→sys→globals['path'] 逐 Str 项；空兜底旧静态序）——`sys.path.append/remove` + `del sys.modules[名]` 运行期即时生效 ✓。原 PYLUAPATH 拆分**已存在**（`;`/`:`），sys.path 构建侧从整串单元素改为拆分多元素 + `lib` 入列（原 roots 静态项并入数据源）。
- **pyl_set_script_dir 反射 sys.path[0]**（头插 memmove，重复不插）——CLI 两处调用点天然生效；**channel.cpp spawn 继承改走统一入口**（原直接写 vm->script_dir 字段，子 VM sys.path 现也正确建 [0]）。
- **venv 消费端**：`init_venv_impl(vm, root)`——pyvenv.cfg（INI：`home`/`include-system-site-packages`）解析 → `sys.prefix`=root、`base_prefix`=home、site-packages（**三形态候选**：`Lib/`、`lib/python3.10/`、`lib/`，fs::exists 探测）插在 `.` 前（查重+幂等）；`sys._init_venv(path)` 运行期可调（重入重读 cfg，include 切换 true/false 均验证）。启动自动：`PYLUAVENV` env 显式 → exe 目录 pyvenv.cfg。`sys.prefix/base_prefix/exec_prefix` 无 venv 时=exe 目录。
- **🔴手冻原因**：CPython 不识别 `.pyl` 扩展（find_spec 不命中）→ 274/275 无法对拍生成，手冻 .out（253 先例）。
- **os.makedirs 不存在**——测试用逐层 os.mkdir。
- **PYLUAPATH×PYLUAVENV 无冲突（实测 2026-11-21）**：合成序 = 脚本目录[0] → PYLUAPATH 拆分项 → venv site-packages → base（include=true）→ `.` → lib——与 CPython 的 PYTHONPATH vs site-packages 惯例一致；PYLUAVENV 空/未设才落 exe 目录探测（互斥不叠加）；无效目录静默忽略（prefix 保持默认）。**小瑕疵**：Windows 大小写不敏感文件系统下 `Lib/` 与 `lib/` 两形态候选同时 exists→同目录入 path 两次（字面查重拦不住大小写异形，无害；收敛可在 TAILS 命中一处后跳过同根候选）。

**验收**：suite 72/72（274 syspath 动态、275 venv 隔离/包含切换）×常规+guard×stress、147 单测、stress 10/10、poison×stress 5/5、gc_bug_repro 100×。PYLUAPATH 拆分直跑验证 ✓。

**Why:** 嵌入场景插件加载/多项目隔离需运行期改查找序；venv 让第三方 .pyl 包有安装位。
**How to apply:** 动 import 查找序先看 sys.path 数据源路径（勿回静态 roots）；新 venv 布局形态加 TAILS 候选。相关：[[pyonlua-v012-sys-attrs]]（sys 属性面）、[[pyonlua-v010-threads]]（spawn 继承）。
