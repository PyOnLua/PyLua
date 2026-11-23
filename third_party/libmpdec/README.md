# libmpdec 2.5.1（vendored）

来源：mpdecimal-2.5.1.zip（https://www.bytereef.org/software/mpdecimal/releases/mpdecimal-2.5.1.zip，
Simplified BSD，见 COPYRIGHT.txt）。CPython 3.10-3.12 `_decimal` 同源底座。

## 剪枝集

仅取 `libmpdec/` 编译必需文件：15 个 .c（官方 Makefile OBJS 全集，bench/bench_full/examples/
literature/vcbuild 剔除）+ 全部私有头 + 生成的 `mpdecimal.h`。

## mpdecimal.h 生成方式

发布包内为模板 `mpdecimal.h.in`（`@MPD_HEADER_CONFIG@` 占位）。生成命令（产物已检入，勿重复生成）：

```
mkdir _build && cd _build && ../configure   # x86_64-pc-mingw32/gcc
# 产物 _build/libmpdec/mpdecimal.h 拷贝为本目录 mpdecimal.h
```

库源**不依赖** configure 的 config.h——平台配置经 `-DCONFIG_64 -DASM` 编译宏 +
mpdecimal.h 内嵌配置块生效。

## 编译要点（build.sh / CMakeLists 消费）

`gcc -std=c99 -DCONFIG_64 -DASM -DNDEBUG -O2 -c *.c` → `build/libmpdec.a`

- `CONFIG_64`：64 位配置（mpd_uint_t=uint64_t）；`ASM`：x64 gcc 内联汇编乘法
- 本仓全程显式 context 调用 mpd API，不使用 libmpdec 内部 thread-local 当前上下文
- 更新版本时：重跑 configure 生成 mpdecimal.h，同步本 README 与 MANIFEST.sha256
