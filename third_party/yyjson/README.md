# yyjson 0.13.0（vendored）

- 上游：https://github.com/ibireme/yyjson （tag `0.13.0`，2026-09-08，commit 6447536）
- 许可：MIT（见 LICENSE；Copyright (c) 2020 YaoYuan <ibireme@gmail.com>）
- 用途：`json` 模块底座（技术方案 D9——效率优先保留 native，数据交换热路径）

## 形态：哈希锁定的发布归档

仓库不直接检入 `yyjson.h`/`yyjson.c` 源文件，而是保存官方发布 tarball，由
`build.sh` 在构建期做三件事：

1. **SHA256 校验**（防篡改/防替换）：
   `34e0f62a2bc11ab20d601e8ca1cc2b2079503aa45119a19133d89d19b94a0fae  yyjson-0.13.0.tar.gz`
2. 解压仅取 `src/yyjson.c` + `src/yyjson.h` 至 `build/yyjson/`
3. 以 C 编译器（`${CC:-gcc}`）编译为 `build/yyjson.o` 参与链接（C89 代码不经 C++ 编译器）

## 升级流程

替换 tarball → 更新本文件与 `build.sh` 内的 SHA256 → `./build/pylua --test-suite tests/suite`
（170 号为 json 语义冻结）→ 全量门禁。

## 桥层

`src/runtime/stdlib.cpp` 的 json 段为 PyLua↔yyjson 桥：
自定义分配器接 VM 统一分配器；loads 整数超 i64 走 bigint 精确解析（v0.5）；
dumps 保留 PyLua 语义（dict 键 str() 化、实例 `__str__` 降级、深度 64 截断 null、
浮点沿用 dbl_repr 口径经 raw 写出）。
