---
name: pyonlua-table-compression-verdict
description: 2026-11-23 表压缩评估=可行但用户裁定暂不实施（勿主动重开）；含 release DLL
  真实体积构成（5.1MB：符号表37.8%/text 38.7%）与量体积先看档位教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_959dae6e-8202-49fd-b1f8-4badf88e62fd
---

**裁定（2026-11-23 用户）：codec/unicase 常量表 zlib 压缩 + 首次使用解压 = 暂不实施，仅记档。** 勿主动重开；重开触发 = 用户明确要求进一步缩小二进制体积。

**可行性勘察结论（Explore 实证，零修改）：**
- 表清单：`src/core/codec_tables.inc` 25 张（codec.cpp 匿名 ns 内，≈425KB .rdata——GBK/Big5/SJIS/GB18030-双字节各 5 表 FWD1/LEADS/FWD/REV_UNI/REV_CODE + GB18030 四字节 5 表 GBQ_*）；`src/core/case_tables.inc` 13 张（unicase.cpp 文件级 static，≈32.6KB）。
- 惰性解压安全性：两组表**仅脚本运行路径触碰**（encode/decode、str.upper 等），bootstrap/注册期零接触；全 internal linkage 无跨 TU 引用 → magic static 惰性解压不改启动语义。
- 设施现成：miniz `tinfl_decompress_mem_to_mem`（miniz.h:940，纯 C 无 VM/GC 依赖，配 `TINFL_FLAG_PARSE_ZLIB_HEADER`）；zlib_mod 的流式 helper 依赖 VM（zthrow）不可复用；zip.cpp 走容器层不适用。
- 障碍：① sizeof 计数点（codec MBT 宏 codec.cpp:165 + gbq_* 4 处；unicase 13 处）→ 解压到定长静态数组则原样可用；② MB_* 聚合静态初始化取 20 个表地址（codec.cpp:163-166）→ 改 magic static 惰性构造；③ **uni_*_full 表含 `const char* s` 指针成员（151 条）= 主要障碍**，生成器须改产 {cp,off,len}+串池；④ 生成器同改：tools/gen_codec_tables.py、tools/gen_case_tables.py（.inc 为生成物勿手改）。
- 预估收益（🔴**压缩率未实测**——plan mode 拦截了压缩工具）：.rdata 425+32.6KB → 约 165-220KB，strip 后二进制省 8-10%。代价：表不可直读、首用亚毫秒解压、解压产物常驻堆（进程级永不释放，不挂 VM）、新增"一次性惰性初始化的进程级只读堆"类别（[[pyonlua-process-shared-state-audit]] 口径需更新：magic static guard 线程安全）。
- 可选延伸：embed 形态的 EMB_*_SRC（~150KB 文本）同法压缩 → 约 40KB。

**release DLL 真实构成（2026-11-23 实测，build/pylua.dll = 5,095,804 B，非内嵌形态）：**

| 成分 | 大小 | 占比 |
|---|---|---|
| .text | 1,926 KB | 38.7% |
| COFF 符号表 + 字符串表（44,202 符号） | 1,880 KB | 37.8% |
| .rdata | 586 KB | 11.8% |
| DWARF（来自 -static-libstdc++ 预编译对象） | 378 KB | 7.6% |
| .pdata/.xdata（SEH） | 148 KB | 3.0% |
| 其它（导出/导入/重定位/头/对齐） | ~130 KB | 2.6% |

- 🔴 **量体积先看档位**：曾把 apicheck/debug 档（-g，17.4MB，其中 DWARF 12.7MB）的残留产物当成 release 汇报，并反说用户的"5M 多"是旧版——用户说的才是 release 真值。build/ 目录里的产物档位以最近一次 build.sh 实参为准， obj 里有 .debug_loclists 即带 -g 档。
- 最大可回收项 = 符号表：`strip` 回收约 2.2MB（符号表 + DWARF）→ ≈2.9MB；build.sh:8-11 有用户自注（strip / objcopy --strip-debug 为事后手工步骤，构建脚本仅做记录）。
- .rdata 三大头：codec 表 417KB / unicase 32KB /（内嵌形态另有 stdlib 源 ~150KB）。

**Why:** 用户关心 DLL 体积；评估后裁定收益（8-10%）不值这份复杂度。
**How to apply:** 再被问"表能否压缩"直接引此结论；重开时按障碍清单实施（约半天），动手前先实测压缩率。内嵌开关已显式化，见 [[pyonlua-v015-stdlib-files]]。
