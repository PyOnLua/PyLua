# GC 可配置化（软设置语义）实施计划

## Context

`newgc` 分支的可移动分代 GC 目前只有 `gc.set_threshold(t0, t1)` 和启动期 `PYLUA_GC_NURSERY_KB` 两个旋钮：没有 CLI、没有运行时 `gc.set_nursery`、没有老年代上限，major 触发硬编码（2× 存活、16 次 minor、1 MiB），晋升年龄固定两次 minor。

本轮实现 Java 风格配置面（env/CLI/脚本/宿主），覆盖新生代与老年代大小、GC 触发比例和自动扩缩。所有配置按**请求值**处理，运行时安全判定优先（软设置）；老年代上限只触发 major，不阻断分配。用户明确：**本轮跳过 `PYLUA_GC_STRESS/POISON/MOVE_CHECK` 压力门禁**，只做功能测试；配置说明必须落到文档。

## 配置面

| 配置项 | 环境变量 | CLI（`=` 形式） | 脚本 API | 宿主 API | 默认 |
|---|---|---|---|---|---|
| 新生代每侧大小 | `PYLUA_GC_NURSERY_KB` | `--gc-nursery=KB` | `gc.set_nursery(bytes)` / `gc.get_nursery()` | `pyl_gc_set_nursery(VM&, size_t)` / `pyl_gc_get_nursery` | 256 KiB；`0`=请求关闭 |
| semispace 填充触发比 | `PYLUA_GC_FILL_PCT` | `--gc-fill-pct=N` | `gc.set_nursery_fill(pct)` / `gc.get_nursery_fill()` | `pyl_gc_set_nursery_fill` | 90% |
| minor 触发比 | `PYLUA_GC_MINOR_PCT` | `--gc-minor-pct=N` | `gc.set_threshold(t0)` / `gc.get_threshold()` | `pyl_gc_set_minor_pct` | 25% |
| major 步进倍率 | `PYLUA_GC_STEPMUL_PCT` | `--gc-stepmul-pct=N` | `gc.set_threshold(_, t1)` / `gc.get_threshold()` | `pyl_gc_set_stepmul_pct` | 50% |
| 老年代软上限 | `PYLUA_GC_OLD_LIMIT_KB` | `--gc-old-limit=KB` | `gc.set_old_limit(bytes)` / `gc.get_old_limit()` | `pyl_gc_set_old_limit` | `0`=不限 |
| major 增长比 | `PYLUA_GC_MAJOR_GROWTH_PCT` | `--gc-major-growth-pct=N` | `gc.set_major_threshold(...)` / `gc.get_major_threshold()` | `pyl_gc_set_major_policy` | 200 |
| major 最小 minor 数 | `PYLUA_GC_MAJOR_MIN_MINORS` | `--gc-major-minors=N` | 同上 | 同上 | 16 |
| major 最小字节 | `PYLUA_GC_MAJOR_MIN_KB` | `--gc-major-min-kb=N` | 同上 | 同上 | 1024 KiB |
| 自动扩缩新生代 | `PYLUA_GC_NURSERY_AUTO` | `--gc-nursery-auto=0/1` | `gc.set_nursery_auto(bool)` / `gc.get_nursery_auto()` | `pyl_gc_set_nursery_auto` | 0（关） |

优先级（后写者胜）：脚本运行中 > 宿主运行中 > CLI > env > 默认。env 在 `vm_create` 读取；CLI 在 `vm_create` 后用宿主 setter 覆盖；脚本可再次覆盖。

## 软设置语义

**硬约束（配置不可覆盖）**
- `no_move`、自定义分配器 / `PYLUA_NO_POOL` / 故障注入：nursery 硬禁用，脚本 setter 报 `RuntimeError`，宿主 setter 返回 false。
- semispace 夹紧 64 KiB–64 MiB、64 KiB 对齐；minor 阈值下限 256 KiB；`old_limit >= 0`。
- GC 冻结期、`user_pause`、`phase != PAUSE` 不切换。

**运行时安全判定优先于请求值**
- 扩容：新容量必然 ≥ `nrs_used[active]`，复制进 pending to-space 可应用。
- 缩容：仅当 `pending_cap >= nrs_used[active]`（当前已分配对象上界）才应用；否则保持旧尺寸，`resize_status="deferred"`，下次 minor 再试。
- 关闭（`set_nursery(0)`）：仅当 nursery 为空时落地；否则 deferred，等 `gc.collect()` 把存活者全部晋升后关闭。
- 新 pair 分配失败：保持旧 pair，状态 `oom`；脚本显式 set 预分配失败抛 `MemoryError`。
- 不做“强制 promote_all 来缩容”；装不下就原地不动。
- 老年代上限：超限只在 safepoint 启动增量 major，不抛错；回收后仍超只累计 `old_limit_hits`，冷却到回落至上限 7/8 或又发生一次 minor 才重新武装。

**请求值 / 生效值**
- `gc.get_nursery()` 返回生效值；`gc.stats()` 同时给 `nursery_requested`、`nursery_size`（生效）、`nursery_pending_size`、`resize_status`（`idle/pending/applied/deferred/rejected/oom`）、`last_resize_reason`。
- 生效值可长期不等于请求值，原因必须可从 stats 读出。

**触发公式**
- minor：`young_bytes > max(total_bytes × minor_pct/100, 256 KiB)` 或 `nursery_used >= nrs_cap × fill_pct/100`。
- major：`total_bytes > live_bytes_last_major × growth_pct/100`（溢出安全比较）或 `minor_since_major >= min_minors && total_bytes > min_bytes`。
- 大对象：`large_obj_max = clamp(nursery_size/16, 4 KiB, 16 KiB)`，尺寸切换后重算。

**自动调节（默认关闭）**
- 非 full、非 promote_all 的 minor 收尾且 `phase==PAUSE` 时评估：`survivor_bytes > cap/2` → 请求 2×；`survivor < cap/8` 连续 8 轮 → 请求 ½；两次调整至少间隔 4 个 minor；自动请求同样走软判定，deferred 时保留请求下次再试；显式 `set_nursery` 覆盖一次并重置计数。

## 实现步骤

### 阶段 1：字段、触发公式、env/CLI/脚本/宿主 API（无运行时扩缩）

1. `src/pyl.h`（`GC`，约 601-670）新增 `nursery_fill_pct`、`old_limit_bytes`、`major_growth_pct`、`major_min_minors`、`major_min_bytes`、`large_obj_max`、`nursery_requested`、`resize_status`、`resize_count`、`last_resize_reason`、`old_limit_hits`、`old_limit_armed`、`nursery_auto`、`survivor_bytes`、`auto_low_streak`、`auto_last_resize_minor` 及阶段 2 的 pending 字段；公开区声明 `pyl_gc_*` setter/getter。
2. `src/core/gc.cpp`：`gc_check` 改用可配 minor/major 公式 + fill 触发 + 老年代软上限与冷却；`gc_alloc_tmp` 用 `large_obj_max`；实现宿主 setter/getter（夹紧；`set_nursery` 阶段 1 仅记录请求，未分配时直接更新 `nrs_target`）。
3. `src/runtime/runtime.cpp`：解析新增 env、写默认值；`PYLUA_GC_NURSERY_KB=0` 记请求关闭；非法值回退。
4. `src/runtime/stdlib.cpp`：注册 `gc.set_nursery/get_nursery`、`set_nursery_fill/get_nursery_fill`、`set_old_limit/get_old_limit`、`set_major_threshold/get_major_threshold`、`set_nursery_auto/get_nursery_auto`、`get_threshold`；扩展 `gc.stats()`（生效/请求/pending/status/old/阈值/大对象阈值等字段）。
5. `cli/pylua_main.cpp`：新增 `--gc-*` 解析（`--opt=值`），集中为 `GcCliConfig` + `apply_gc_config(vm, cfg)`，在 5 处 `vm_create()` 后调用。
6. `src/host/pylua_api.h`：`Engine` 增加 `set_gc_nursery/get_gc_nursery/set_gc_old_limit/set_gc_major_policy/set_gc_nursery_auto` 薄包装。

### 阶段 2：运行时 semispace 待切（软应用）

1. `GC` 新增 `nrs_pending[2]`、`nrs_pending_cap`、`nrs_pending_used`、`nrs_pending_reason`、`nrs_from/nrs_to`、`nrs_survivor_bytes`。
2. `gc_request_nursery(vm, bytes, reason)`：夹紧/对齐、预分配新 pair、替换旧 pending、失败保持旧尺寸；只记录请求。
3. 改造 `gc_copy_nursery` 与 `gc_in_nursery_from/to/dead` 使用 `nrs_from/nrs_to`，允许 to 指向 pending。
4. `gc_minor_impl` 入口应用 pending：`pending_cap >= nrs_used[active]` → 用 pending 作 to-space 复制并在收尾安装；否则 deferred 用旧 pair；关闭请求仅当 nursery 为空时落地；`gc_full` nursery 为空时直接应用。
5. `gc_nursery_finish`/`gc_nursery_destroy` 增加 pending 安装/释放；APICHECK 死半区含 pending 块；`resize_count++`、`last_resize_reason` 记录 `manual/grow/shrink/off/oom/deferred`。
6. `gc.set_nursery`/宿主 setter 接入；`gc.get_nursery()` 返回生效值。

### 阶段 3：自动调节

1. `gc_copy_nursery` 统计 `nrs_survivor_bytes`（仅 to-space 复制，不含晋升）。
2. `gc_minor_impl` 非 full 收尾调用 `gc_nursery_auto_step(vm)`：2×/½、连续 8 轮、冷却 4 轮；full/promote_all/resize 轮跳过。
3. 统计 `nursery_requested/survivor_bytes/auto_low_streak/resize_status/resize_count/last_resize_reason`。

### 文档（本轮必做）

- 新增 `docs/GC配置.md`：完整配置表、优先级、软设置语义（请求值 vs 生效值）、缩容 deferred / 关闭 deferred 规则、自动调节策略、stats 字段、CLI/env 示例、与 Java `-Xmn/-Xmx/NewRatio` 的对应关系与差异（老年代为软上限）。
- 更新 `docs/内存管理.md`：加“GC 配置”入口并链接新文档；修正“不移动 GC”的过期表述。
- 更新 `docs/标准库说明.md`：补全 `gc` API，修正 `stats()` 有 `keep` 的过期描述。
- 更新 `docs/使用说明.md`：env 表补齐 `PYLUA_GC_NURSERY_KB/FILL_PCT/MINOR_PCT/STEPMUL_PCT/OLD_LIMIT_KB/MAJOR_*/NURSERY_AUTO`。
- 更新 `docs/移动式分代GC_2026-12-06.md` §3.1/§3.2：标记实施状态，写明软设置与原设计的差异（缩容不再强制 promote_all）。

## 测试

- `tests/test_all.cpp` 新增：`gc_tuning_defaults`、`gc_tuning_env`、`gc_tuning_api`、`gc_tuning_fill`、`gc_tuning_old_limit`、`gc_tuning_major_policy`、`gc_tuning_resize`、`gc_tuning_shrink_deferred`、`gc_tuning_disable_deferred`、`gc_tuning_auto`。
- `tests/suite/668_gc_tuning.pyl` + `.out`：set/get 往返、stats 新键与类型、非法参数报错、`gc.collect()` 后 pending 生效。
- `tests/suite/669_gc_auto.pyl` + `.out`：自动调节的请求/生效/原因字段。
- CLI 冒烟：`set "PYLUA_GC_NURSERY_KB=512"` 后运行
  `build\pylua --gc-nursery=128 --gc-old-limit=1024 -c "import gc; x=[]; s=gc.stats(); print(s['nursery_size']//1024, s['old_limit']//1024)"`
  期望 `128 1024`。

## 验证（按用户要求，本轮不做压力档）

- `./build.sh release`、`./build.sh apicheck`。
- `build/tests` release 与 APICHECK 两档。
- `build/pylua --test-suite tests/suite` 两档。
- `PYLUA_NO_MOVE=1` 对照跑新增 tuning 用例，确认硬禁用/报错行为。
- `./build.sh check` 只允许既有 R19/R20 红项。
- **不运行** `PYLUA_GC_STRESS=1`、`PYLUA_GC_POISON=1`、`PYLUA_GC_GUARD=1`、`PYLUA_GC_MOVE_CHECK=1`；在交付说明中明确标注“压力档未跑，留待后续任务”。

## 风险与边界

- 运行时切换仍是最高风险点，但软语义消除了强制 promote_all 缩容：只有 `pending_cap >= nrs_used[active]` 才切换，复制不溢出；关闭仅在 nursery 空时落地；失败保持旧 pair。剩余风险在 `gc_copy_nursery` 目标重定向、旧 pair 释放时机与 APICHECK 死半区判定。
- 缩容/关闭可能长期 deferred，这是“运行态优先”的预期行为，必须通过 `resize_status/last_resize_reason` 可见。
- 老年代上限是软上限；`old_bytes` 在两次 major 之间是含死对象的上界，触发偏早。
- `PYLUA_GC_NURSERY_KB=0` 语义从“忽略”改为“请求关闭（软）”，需在文档与交付说明中写明。
- `gc.set_threshold` 保持百分比语义；`gc.get_threshold()` 返回 `(minor_frac_pct, stepmul_pct)`。
