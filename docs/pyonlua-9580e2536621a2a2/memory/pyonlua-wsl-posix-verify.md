---
name: pyonlua-wsl-posix-verify
description: 本机可用 WSL Debian 做真实的 POSIX 构建与验证（g++ 14.2 + glibc iconv）——做法、坑、当前
  POSIX 构建状态（2026-11-26 首次打通核心解释器）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_dfd8969c-179f-4bed-86a4-88839d6934cb
---

本机有 WSL（发行版 Debian、Alpine）。**Debian 里有 g++ 14.2 / make / iconv.h**（Alpine 没有编译器），所以 POSIX 分支可以真编译、真运行，不再是"读码修、未实机验证"。

**Why:** 2026-11-26 验证审核报告致命 12（POSIX iconv）时发现并打通；此前所有 POSIX 改动都只能读码。见 [[pyonlua-auditfix-round-20261125]]。

**How to apply:**
- **子系统里的命令一律写进脚本文件再跑**：`wsl.exe -d Debian -- bash -c "tr -d '\r' < /mnt/d/<仓库>/build/tmp/<脚本>.sh | bash -s <参数>"`。经 `bash -c '...$var...'` 传变量会被中间那层 shell 提前展开成空（多次踩坑，表现是"目录没建成 / cp 缺目标文件 / 语法错误"）。
- 脚本要点（build/tmp/posix_sync.sh、posix_run.sh，被 git 忽略，可能被清掉）：从 /mnt/d 的工作区 `cp -r` 源码到 ~/p1；**build.sh 是 CRLF，先 `sed -i 's/\r$//'`**；`git archive` 导出的行尾与工作区不同，会让 yyjson/miniz 的 SHA256 校验失败，所以要拷工作区。
- **子系统只有 3.9GB 内存**：一次并发起全部编译会打满内存、看起来像卡死；用 `xargs -P 4`。`pkill -f "模式"` 的模式若出现在自己命令行里会把自己杀掉，用 `"[c]c1plus"` 写法。
- 跑用例用 `LC_ALL=C.UTF-8`（与 CPython 默认一致）；子进程 `< /dev/null` 免得吃掉脚本流。
- 阳性对照：脚本参数 `head` 让 codec.cpp / serial.cpp 取 HEAD（~/p1 = 修复前二进制），`work` 取工作区。

**当前 POSIX 构建状态（832d6c6 起）**：build/pylua 与 build/tests 能编出并链接。build.sh 随后仍停在 ctypes 插件一步——third_party/libffi/src/x86/ffi64.c 报 FFI_UNIX64 / FFI_EFI64 未声明（裁剪版目标头是 Windows 变体）；之后的步骤（测试靶、embed-kit、demo）在 Linux 上从未跑到。整套 suite 在 Linux 上还没整体跑过。
