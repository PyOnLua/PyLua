---
name: pyonlua-setuptools-round
description: setuptools 纯脚本编译子集交付（C源→.pil）+ 显影缺陷已修、绕行已撤直通复启；剩 pathlib 盘符一件
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b892b20-c3b3-4262-83a1-3d4d7cbf04e6
---

✅2026-11-24 全量交付勿重复：`stdlib/setuptools.pyl`（Extension/setup/build_extension/find_cc/BuildError/stats）+ `examples/setuptools_demo/` + 门禁 `tests/setuptools_main.pyl` 六用例（🔴不进 suite——依赖本机编译器跨环境假红；跑法=仓库根 `./build/pylua tests/setuptools_main.pyl`）。**包名=setuptools 为用户裁定**；零 native 改动；仅 build_ext 编译功能面；MSVC 只支持 PATH 现成 cl。文档五处同步（插件开发 §1a/标准库说明 §3.2/使用说明 §6+§9p/已知问题 2026-11-24 节）；embed LAZY 名单已含 setuptools（tools/embed_stdlib.py:40，修复轮补）。

**✅撤绕行复启（同日第二轮，用户指令）**：显影缺陷①-⑤已由并行「台账五件修复轮」1684d7f 修复（编码边界层 getenv/environ/os 路径族全 wide 化+str.find 族码点统一 start/end+IOError=OSError 别名；🔴勘误=原判「转换层死循环」不成立，挂死真因=find-start 脚本层循环）→ **find_cc 已恢复 _which PATH 扫描（返全路径）/_scan_deps 已恢复 find 偏移扫描/stat 族已恢复 except OSError**；复验=五探针+门禁六用例+套件 122/122。🔴仍开放的绕行仅剩：**pathlib.Path.mkdir(parents=True) 对 Win 盘符绝对路径失败**（首件 'D:' isdir 误判→mkdir('D:') 报错，相对路径正常；非该轮范围）→ setuptools 维持自实现 `_makedirs`（盘符首件跳过），修复后可换回。

**Why**: 记忆里若留着「回避 find/getenv」的旧绕行法，未来轮次会继续绕已修原语。
**How to apply**: ① str.find 带 start/end 与切片码点单位已统一——偏移扫描可直用，勿再拆 split/startswith 绕行；② getenv/environ/os 路径族已宽通道——PATH 派生串可 isfile 扫描，中文目录无碍；③ except OSError 可接 IOError（已别名）；④仍有效的坑：st_mtime 整秒粒度（增量测试 touch 须 os.utime 显式设时且**锚产物 mtime**）/同进程对已加载 .pil 原地重建必失败（Windows 写锁，增量用例各走独立 build_dir）/nt 路径含 `%` 或内嵌双引号 shell 语义不可用/pathlib parents+盘符仍坏。相关 [[pyonlua-ctypes-round]]（.pil 外置层先例）、[[pyonlua-getenv-encoding-hang-case]]（修复轮详记）。
