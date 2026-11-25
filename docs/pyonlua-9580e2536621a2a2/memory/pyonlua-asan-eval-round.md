---
name: pyonlua-asan-eval-round
description: 🔄2026-11-24 ASan 档实施中(任务冻结,仅后台续装 ucrt64 gcc)——方案定谳+代码全落：🔴scoop
  gcc 与 MSYS2 mingw64(msvcrt) gcc 均无 libasan，ASan 补丁仅在 UCRT64 环境；恢复=验证 libasan→canary
  烟测→asan 档验收
metadata:
  node_type: memory
  type: project
  originSessionId: sess_151bf868-e743-4e1f-90a3-787b0ba337e0
---

2026-11-24 ASan 调试档引入轮。**用户裁定四条**：①纯 ASan 档（不叠 APICHECK，归因干净；合体档手改一行可得）；②门禁化（canary 自检+nth_sweep 签名+文档记档）；③🔴**ASan 测试默认不启动——不进默认验收矩阵，仅明确要求时执行**（性能/时间原因）；④🔴**vendored C 库（yyjson/miniz/libmpdec）不插桩**，三处维持纯 $OPT。工作树有 base64 轮未提交改动（勿动勿混提交）。

**勘察定谳（勿重查）**：
- 分配底座=default_alloc（runtime.cpp:49）realloc/free 直通，无 arena/自由链表/对象池，sweep 死对象即真 free()（gc.cpp:834）⇒ ASan 原生拦截即覆盖 GC 全生命周期，**无需** __asan_poison 注解；quarantine 缓解"尸体地址复用成活对象"的 gdb 掩盖（[[pyonlua-gcabort-forensics-round]] 苦战点）。
- 工具链=GCC 15.2 MinGW-w64（scoop），build.sh 是唯一权威（CMake 非权威）；exe 链接走 $CXXFLAGS（SAN 自动生效）。
- 性能答案：ASan 开销=每访存插桩+红区+隔离区，与优化级别无关，-O2 下也 1.7~3× 慢 2~3× 内存——release 档恒零影响（本改动不碰 release OPT 路径），asan 档用 -O1。

**🔴工具链实况（本轮最硬发现）**：libasan 随编译器发行版分发非独立可装库——①scoop gcc 15.2.0 整目录零 asan 文件（ld: cannot find -lasan）；②MSYS2 mingw64(msvcrt) 环境 gcc 16.2 **同样没有**（实证 -print-file-name 回显裸名+find 零命中）；MSYS2 的 GCC ASan 补丁据查仅落 **UCRT64** 环境——**2026-11-24 用户指令"暂停任务，但继续后台安装 ucrt64 gcc，暂不做其它修改"：pacman 续装命令已在后台重跑（可同命令续，若 ucrt64 也无则备选 clang64/LLVM），除安装外一切修改冻结**。MSYS2 经 scoop 装在 ~/scoop/apps/msys2/current；镜像 mirror.msys2.org 403 已 sed 换 repo.msys2.org，keyring 已初始化。ucrt64 工具链不在 PATH ⇒ ASAN_LIB 含三 static（-static-libasan -static-libgcc -static-libstdc++）保 exe 自含。

**已落代码（bash -n 过；🔴提交状态更新 2026-11-24：已随 csv 轮提交 `45c9ff4` 入库——用户指令"直接全量提交代码"，build.sh/cli/pylua_main.cpp/nth_sweep.py/asan_canary.c 被同批收编；`asan` 档本身仍未验证，常规档 release/check/apicheck/embed 已在该 build.sh 上跑通）**：
- build.sh：asan 档（OPT=-O1 -g；SAN/-fsanitize=address -fno-omit-frame-pointer 进 CXXFLAGS→仅 src 内核+cli/tests/embed 示例插桩）+ libasan 快速失败探针（-print-file-name 裸名判定+提示 ucrt64 路径）+ canary 门禁（build/tmp/asan_canary 期望输出含 ERROR: AddressSanitizer，grep 2>&1 合流）+ dll/embed-kit asan 档跳过守卫（if asan/else 包住 dll+kit 两段，ar 静态库照建）+ 尾部条件 echo。
- tools/asan_canary.c（新）：volatile char* malloc→free→读，防优化消触雷访存。
- tools/nth_sweep.py：FORENSIC_SIGS +"ERROR: AddressSanitizer"（自愈形态渗出=FAIL-法证）。
- docs/使用说明.md §1 ASan 节（默认不跑+ucrt64 命令+按需验证命令清单+边界+ASAN_OPTIONS：abort_on_error/降 quarantine/MinGW LSan 不可用）+ README 一行。
- 🔴build.sh 结构教训：dll/kit 守卫曾用 elif 接外层导致孤立 fi 语法错——守卫须 if/else 完整包住两段再收口。

**恢复待办**：①续装 ucrt64 gcc 验证 libasan；②canary 烟测（UAF 报出+三 static 链接形态）；③CXX=~/scoop/apps/msys2/current/ucrt64/bin/g++ CC=…ucrt64…/gcc ./build.sh asan 全量验收（canary PASS+单测+套件+release 回归——build.sh 被改默认路径须证不回归）；④docs/已知问题.md 轮次条目（带实测倍率）；⑤memory 补终态。
