# 内嵌 stdlib 显式开关化 + 表压缩评估记档

## Context

体积分析轮发现两个问题：

1. **构建形态被静默翻转**：v0.15 裁定"文件为主、内嵌可选"，但内嵌的实际开关是 `prelude.cpp:28` 的 `__has_include("prelude_src.inc")`——纯文件存在性驱动。当前磁盘残留一份本地生成的 `prelude_src.inc`（153KB，未跟踪、已 gitignore、2026-11-23 02:08 生成），导致近期所有"正常"构建实际都是内嵌形态（prelude.o 多出 148KB rdata）。任何未来误留的 .inc 都会再次静默翻转构建形态。
2. **codec/unicase 常量表压缩**：用户问是否可 zlib 压缩+首次使用解压。勘察结论=**可行但用户裁定暂不实施**，仅记档。

用户决策（2026-11-23）：内嵌开关 = `./build.sh <mode> embed` 第二位置参数；embed 模式自动运行 embed_stdlib.py gen；表压缩暂不实施。

## 改动一：内嵌显式开关（宏守卫替代文件存在性）

### 1. `src/runtime/prelude.cpp`
- `:28-36` 守卫改双层：
  ```cpp
  #ifdef PYLUA_EMBED_STDLIB
  #  if __has_include("prelude_src.inc")
  #    include "prelude_src.inc"
  #  else
  #    error "PYLUA_EMBED_STDLIB defined but prelude_src.inc missing — run: python tools/embed_stdlib.py gen"
  #  endif
  #else
  // 默认构建：恒 miss → 文件装载（.inc 即便存在也不生效——防陈旧产物静默翻转形态）
  static int pyl_embedded_std(...) { return 0; }
  #endif
  ```
  显式请求却缺文件 → `#error` 带修复指引（响亮失败）；未定义宏 → .inc 存在也被忽略。
- `:9-11` 头注释机制描述同步（内嵌须显式 `./build.sh <mode> embed`）。

### 2. `build.sh`
- 参数区（`:13` 附近）：`EMBED="${2:-}"`；非空且非 `embed` → usage 报错退出（`usage: ./build.sh [release|debug|apicheck|trace] [embed]`）；顶部注释补 usage。
- `EMBED=embed` 时：编译前 `python tools/embed_stdlib.py gen`（自动新鲜）+ CXXFLAGS 追加 `-DPYLUA_EMBED_STDLIB`。附裁定注释（2026-11-23：文件存在不再自动生效）。
- 普通构建遇 `src/runtime/prelude_src.inc` 存在 → 打一行非致命提示（存在但被忽略，内嵌需显式 embed）。
- heredoc 生成的 kit README（`:134` 附近）：内嵌说明改为新命令形态。

### 3. 删除残留物
`rm src/runtime/prelude_src.inc`（未跟踪生成物，随时可由脚本再生；`.gitignore:20` 保留）。

### 4. 文档同步（六处 + 生成器注释）
- `docs/标准库说明.md:30`（§2 装载与发现）
- `docs/嵌入指南.md:49-52`（补一句：CMake 形态暂无内嵌开关，可手工 gen + CXXFLAGS 加宏）
- `docs/使用说明.md:136-140`（§6）
- `README.md:97`
- `技术方案.md:27`（D9 行）
- `tools/embed_stdlib.py` 头注释（`:8-9`）：入口改为 `./build.sh <mode> embed`，本脚本为生成器（build.sh 自动调，亦可手工）

统一口径：**缺省纯文件装载；内嵌须显式 `./build.sh <mode> embed`（自动 gen + 宏守卫）；.inc 存在不再自动生效**。

## 改动二：表压缩评估记档（不改仓库代码）

写入会话记忆（新 memory 文件 + MEMORY.md 索引行）：可行性结论（两组表均仅脚本运行路径触碰、bootstrap 零接触、全 internal linkage、`tinfl_decompress_mem_to_mem`（miniz.h:940）纯 C 单发解压现成可用、uni_*_full 指针成员需改 offset 形态为主要障碍、生成器=tools/gen_codec_tables.py + gen_case_tables.py）+ 预估收益（.rdata 425KB+32.6KB → 约 165-220KB，strip 后二进制再省 8-10%，压缩率待实施实测）+ 用户裁定暂不实施。

## 验证

1. `./build.sh release`：
   - `nm build/libpylua.a | grep -c EMB_` = 0；prelude.cpp.o rdata 从 ~148KB 缩回 ~1KB 量级
   - suite 315/315 + tests + stress + 6 demo 门禁全过（build/Lib 文件装载路径）
2. `./build.sh release embed`：
   - 自动 gen 输出可见；`nm` 中 EMB_ 符号存在
   - demo 门禁过；追加内嵌自足性检查：临时移开 build/Lib 后 demo 仍 OK（证明确实走内嵌），验完还原
3. 宏守卫负路径：定义宏但删 .inc → 编译期 #error 出现（可临时验证）
4. `git status` 复核：无意外产物入库；`PYLUA_NO_PRELUDE=1` 语义不变

预估工作量：约 1 小时。