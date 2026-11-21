# miniz 3.1.2（vendored）

- 上游：https://github.com/richgel999/miniz （release `3.1.2`，2026-07-01）
- 许可：MIT（见 LICENSE；Copyright 2013-2014 RAD Game Tools and Valve Software /
  Copyright 2010-2014 Rich Geldreich and Tenacious Software LLC）
- 用途：`zlib`/`gzip`/`zipfile` 模块底座 + `.plz`（zip 归档）import 通道（技术方案
  D9 补行——第二 vendored 依赖；.plz 导入的 inflate 与 zip 容器解析属 import 刚需，
  无法外置 .pil 插件）

## 形态：合并版两文件直接检入

与 yyjson 的"tarball 锁定 + 构建期解压"不同，miniz 官方 release 资产本身就是
**合并版（amalgamated）两文件**，故直接检入源文件（无构建期解压步骤），以文件
SHA256 作防篡改锁定：

```
e2c1aeb66eef9191d8c3feb164db2def2335a61d039bf04ed849f6b042433b30  miniz.c
b53b62ed122e559b8f679e3cb787a0b0035fe87a58f909da0e44931678f4e85f  miniz.h
f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a  miniz-3.1.2.zip（来源资产）
```

来源资产为 GitHub release `miniz-3.1.2.zip`（tag 仓库内的根 miniz.c 是分文件形态、
非合并版，勿用 `codeload` tag 归档替代）。构建：`build.sh` 以 C 编译器（`${CC:-gcc}`）
编译 `third_party/miniz/miniz.c` 为 `build/miniz.o` 参与链接（C 代码不经 C++ 编译器）；
CMake 路径 `add_library(miniz STATIC ...)` 同源。

## 升级流程

替换两文件（从 release 资产提取）→ 更新上方 SHA256 → `./build/pylua --test-suite
tests/suite`（277-280 为 zlib/gzip/zipfile/.plz 语义冻结）→ 全量门禁（常态 + stress）。

## 桥层

- `src/runtime/zlib_mod.cpp`：zlib 模块（tdefl/tinfl ↔ compress/decompress，
  mz_crc32/mz_adler32 ↔ crc32/adler32；gzip 容器（wbits=31/47）头尾解析在桥层 C 侧）
- `src/core/zip.cpp`：`.plz` import 与 zipfile 底座（mz_zip_reader/writer 容器 API，
  不手写 EOCD/中央目录解析）；per-VM 归档缓存持常开 `mz_zip_archive`

让步（记档）：tdefl 压缩字节与官方 zlib 不同（DEFLATE 标准互操作不受影响，测试只
断言 roundtrip/crc）；zlib.compress wbits=31 输出 mtime=0 的 gzip 流（对齐 CPython
3.11+ 语义，OS 字节 255 与 zlib 的 3 不同——不影响格式合法性）。
