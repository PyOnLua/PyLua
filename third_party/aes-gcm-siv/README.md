# aes-gcm-siv 1.6.0（vendored，剪枝集）

LINE Corporation 的 AES-GCM-SIV（RFC 8452）C 实现，作为 PyOnLua 外置插件
`build/Lib/_aes_gcm_siv.pil` 的算法底座（语言层 `stdlib/aes_gcm_siv.pyl`）。

- 上游：<https://github.com/line/aes-gcm-siv>，tag `1.6.0`
- 许可证：Apache-2.0（`LICENSE` 原文随包；`generic/aes_generic.{c,h}` 另含
  Mbed TLS 原始版权与 LINE 修改声明，原头保留）
- 依赖：无（仅 C11 标准库）

## vendored 范围

只取上游 `lib/` 的 C 库（`include/` + `src/`）与许可证；不含 `java/`、`android/`、
`jni/`、`example/`、`benchmark/`、`tests/`。上游构建说明存于
`UPSTREAM-README.md`（原样，仅供参考）。

## 本地修改（仅 `src/utils.c`）

PyOnLua 禁止进程共享可变全局量（同一 `.pil` 可被多个 `threads` VM 同时加载）。
因此对 `aes_gcmsiv_has_feature()` 做了唯一一处源码修改：

- 删除函数内 `static int is_done / has_aes / has_polyval` 缓存；
- 每次调用重新执行 `cpuid` / `getauxval` / `sysctl`（仅在 AES/Polyval 上下文
  初始化时到达，开销可忽略）。

其余进程级可写状态通过构建开关消除：编译时定义 `USE_ROM_TABLES`
（→ `AES_GENERIC_ROM_TABLES`），使 `generic/aes_generic_tables.h` 的
`static const` 表生效，从而不再使用 `generic/aes_generic.c` 里的可写表与
`aes_generic_gen_tables_is_init` 惰性初始化标志。

修改后的文件仍在文件头保留 LINE 原始版权声明，并追加 PyOnLua 修改说明。
`MANIFEST.sha256` 锁定的是**修改后**工作区字节；`build.sh` 在编译前校验。

## 多架构

上游把三套后端放在同一源集里，用编译宏选择，运行时再做 CPU 特性检测并回退到
generic：

| 目标 | 编译宏 | 说明 |
|---|---|---|
| `x86_64` | `-DUSE_INTRINSICS -DUSE_ROM_TABLES` | AES-NI + PCLMUL（GCC/Clang/MinGW；需 `cpuid`） |
| `aarch64`/`arm64` | `-DUSE_INTRINSICS -DUSE_NEON -DUSE_ROM_TABLES -march=armv8-a+crypto` | Linux/Android（getauxval）与 macOS（sysctl） |
| 其它（含 32 位） | `-DUSE_ROM_TABLES` | 纯软件实现；`TARGET_PLATFORM_*` 未定义时特性检测返回 0 |

Windows/ARM64 当前回退 generic：上游 `utils.c` 没有该组合的运行时检测实现，
定义 `USE_INTRINSICS` 会造成链接缺失；generic 路径功能完整。

## 分发注意

Apache-2.0 要求随产品分发许可证副本。发布含 `_aes_gcm_siv.pil` 的产物时，
请一并附上本目录的 `LICENSE`。
