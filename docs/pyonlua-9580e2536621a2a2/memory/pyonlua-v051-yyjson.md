---
name: pyonlua-v051-yyjson
description: v0.5.1 json 换 yyjson 0.13.0 的 vendored 形态、桥契约与安全钩子处置
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.5.1（2026-11-19）json 底座由手写实现换 **yyjson 0.13.0**（D9 效率优先执行）。门禁 122 + 23/23 套件（新增 170_json）+ stress 23/23 + embed/readme/mods。

**vendored 形态（🔴2026-11-21 已被取代——两文件直接检入为终态）：**
- 终态（用户裁定）：`third_party/yyjson/yyjson.c`+`yyjson.h` **两文件即唯一事实源**（自官方 tarball 原样提取检入），文件级 SHA256 锁定（c=`d2d58ef0…`，h=`ef803cda…`），tarball 已移除出仓、构建零解压步骤，miniz 同型
- 废除原因：原"tarball+构建期解压"形态的提取线 strip 错位自引入即存在，历次构建实消费 build/ 残留文件（干净重建即失败）——见 [[pyonlua-cleanbuild-residue]]
- **用户裁定：yyjson 验证不采用 mimosa 扫描**（曾跑过一次，结论已从项目记录撤除；后续依赖引入也不以 mimosa 为验收步骤）
- CMakeLists 旧配置期解压逻辑如仍存 tarball 引用需同步（build.sh 为准）

**桥契约（stdlib.cpp json 段）：**
- **编码恒 UTF-8（2026-11-20 核实）**：yyjson 本身是纯 UTF-8 库（不做 UTF-16/32），pylua str 内部恒 UTF-8 → 桥全拷贝即零转码直通；仓库无单独一行记载（隐含契约），显式记录的是"json 不收 bytes 出入参"差异（CPython loads 可收 bytes 自动侦测）——将来放开 bytes 入参的现成路线：`b.decode(...)` 走 v0.11 `pyl_codec_decode`
- 自定义分配器接 `vm.alloc_fn`（json 内存进 VM 记账；字段序 malloc/realloc/free/ctx）
- **全拷贝构造**：yyjson mut doc 为 GC 不可见 C 内存 → 一律 strncpy/rawncpy，**禁零拷贝 API**（yyjson_mut_str/raw 引 GC Str 会悬空）
- 浮点经 dbl_repr + rawncpy 写出（保口径，不用 yyjson dtoa）；GC Str 无 NUL 终止 → 一切带 len 的 API
- loads：`YYJSON_READ_BIGNUM_AS_RAW` + RAW 值经 bi_from_dec → **超界整数精确 bigint**；u64>i64max 同路；深度上限 1024 防 C 栈溢出；零拷贝串引用输入 → doc 存活期 pin 输入 Str
- pyl_error 自实现格式器**不认 %zu**（cast unsigned）

**行为变化（170 冻结）：** 尾部残余输入报错（原静默忽略）；Int64 常量 dumps 精确数字（原降级字符串）；错误消息 yyjson 英文口径带位置；`-0.0`→`0.0`（dbl_repr）；`1e999`→inf。

**Why:** 首个第三方依赖，其 vendored 形态与桥契约是后续依赖引入/升级的模板；D9 是用户拍板的架构决策。
**How to apply:** 引第三方库（新模板）：两文件直接检入+文件级 SHA256 锁定+零构建期解压（tarball 形态已废除）；升级 yyjson：上游 release 取 src 两文件替换→更新 README 与 build.sh 指纹→跑 170。相关：[[pyonlua-v05-bigint]]、[[pyonlua-v04-diag-match-stdlib]]、[[pyonlua-cleanbuild-residue]]
