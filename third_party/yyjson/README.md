# yyjson 0.13.0（vendored）

- 上游：https://github.com/ibireme/yyjson （tag `0.13.0`，2026-09-08，commit 6447536）
- 许可：MIT（见 LICENSE；Copyright (c) 2020 YaoYuan <ibireme@gmail.com>）
- 用途：`json` 模块底座（技术方案 D9——效率优先保留 native，数据交换热路径）

## 形态：两文件直接检入（2026-11-21 起，miniz 同型）

`yyjson.c`/`yyjson.h` 是**唯一事实源**（无归档、无构建期解压），以文件 SHA256
作防篡改锁定：

```
d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e  yyjson.c
ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca  yyjson.h
```

来源：上游 tag `0.13.0` 官方 `src/` 两文件原样（见顶部链接）。历史：v0.5.1
起的"tarball + 构建期解压"形态已于 2026-11-21 废除——其提取线 strip 错位自
引入即存在，历次构建实消费 build/ 残留文件（干净重建即失败），归档随之移除。

## 构建接入

`build.sh` 校验两文件 SHA256 后以 C 编译器（`${CC:-gcc}`）编为 `build/yyjson.o`
参与链接（C89 代码不经 C++ 编译器）；include 路径 `-Ithird_party/yyjson`。

## 升级流程

自上游 release 取 `src/yyjson.c` + `src/yyjson.h` 替换本目录两文件 → 更新
本文件与 `build.sh` 内的 SHA256 → `./build/pylua --test-suite tests/suite`
（170 号为 json 语义冻结）→ 全量门禁。

## 桥层

`src/runtime/stdlib.cpp` 的 json 段为 PyLua↔yyjson 桥：
自定义分配器接 VM 统一分配器；loads 整数超 i64 走 bigint 精确解析（v0.5）；
dumps 保留 PyLua 语义（dict 键 str() 化、实例 `__str__` 降级、深度 64 截断 null、
浮点沿用 dbl_repr 口径经 raw 写出）。
