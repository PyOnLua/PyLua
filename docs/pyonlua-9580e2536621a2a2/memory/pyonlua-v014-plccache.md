---
name: pyonlua-v014-plccache
description: v0.14 邻位 .plc 自动缓存（同目录同名/mtime 新鲜快路径/写失败目录 memo/PYLUA_NO_PLC_CACHE）+ 夹具副产物陷阱
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3471f912-c81f-4410-836f-c4a5fcdcc269
---

# v0.14 邻位 .plc 自动缓存（2026-11-22 交付，用户规格逐条实现）

用户规格：pyl 所在目录可写→同目录生成 plc；plc 已存在则比时间（plc 早于 pyl→重生成）；优先加载 plc；**可写性只判一次并记住**。

## 实现要点（import.cpp）

- **位置**：五步探测 ①② 命中 .pyl 后（不是改探测序——源码优先不变）：邻位 .plc 新鲜（`fs::last_write_time` plc>=pyl，用户口径"小于才重生成"）→ `pyl_deserialize_buf` 快路径（module_name 一并重锚——第三方工具产 .plc 亦可正确相对导入）；陈旧/缺失 → 编译执行内存 Proto + `pyl_serialize(v7 加密带行号，strip=false 保 traceback)`。
- **memo**：进程级 `g_plccache_bad_dir`（mutex 锁，threads 多 VM 并发）——写失败目录记一次永不再试；成功无需记（新鲜检查天然短路）。`PYLUA_NO_PLC_CACHE=1` 全局关（env 静态读一次）。
- **自愈**：坏 .plc（垃圾字节/半截/版本错）deser 返 null → 落回重编译覆写（无需 tmp+rename 原子写）。
- `.plz` 归档源码不缓存（from_archive 标记）；③④ 轮语义不动（无 .pyl 藏源分发仍无新鲜度校验）。
- pin 纪律：新编译 Proto 跨 pyl_serialize 分配窗 gc_pin（防御性——gc_alloc 从不回收，见 [[pyonlua-v013-stl-conv]] 勘误）。

## 🔴 夹具副产物陷阱（本轮三处撞车）

**凡 suite/test 夹具 import FS 模块后清理目录的，必须连带删 .plc 再 rmdir**——邻位缓存让目录多出文件：
- suite 274（_sp_test）/275（_vt 两处 site-packages）/test_all add_path（_ap_test）均已补 `os.path.exists(x+'.plc') → remove`；300 自身 mkdir 幂等守卫（298 先例）。
- **mkdir 幂等 + 夹具覆写自愈**是夹具测试的标准形：残留 .plc mtime 早于新写 .pyl → 陈旧 → 自动重编覆写。

## 门禁

suite 99/99（+300_plccache：生成/新鲜快路径无重写观测（mtime 不变⇔deser）/utime 回拨陈旧重编/垃圾自愈/包 __init__ 同待遇；两轮幂等）+ tests 156/0（两轮）+ examples×5 + stress×2 全绿。kill-switch 实测（PYLUA_NO_PLC_CACHE=1 无 .plc 落盘）。

相关：[[pyonlua-v014-initpkg]]、[[pyonlua-v014-syspath-platforms]]（同日 v0.14 三连）
