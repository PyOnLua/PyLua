# hiredis 1.5.1（vendored 最小集，供 `_redis.pil` 使用）

来源：hiredis 1.5.1 发布版（BSD-3-Clause，见 `COPYING`）。
唯一本地修改：`net.c` 的 `redisPollMillis()` 将 `#ifndef _MSC_VER` 改为 `#ifndef _WIN32`，Windows 下统一使用 `QueryPerformanceCounter` 单调时钟（避免 MinGW/Clang 依赖 `winpthreads` 的 `clock_gettime`）；`MANIFEST.sha256` 锁定本目录全部文件，`build.sh` 构建前
`sha256sum -c MANIFEST.sha256` 校验，不匹配 fail-fast。

## 剪枝说明

只 vendor RESP 解析/同步连接/异步上下文所需的最小核心集：

- `hiredis.h/.c`、`read.h/.c`、`sds.h/.c`、`sdsalloc.h`、`alloc.h/.c`
- `net.h/.c`、`sockcompat.h/.c`、`win32.h`、`fmacros.h`、`ffc.h`
- `async.h/.c`、`async_private.h`、`dict.h/.c`（`async.c` 内部 `#include "dict.c"`，
  因此 `dict.c` 只随 vendor 保留、**不单独编译**）
- `COPYING`

不 vendor：`ssl.c`、`hiredis_ssl.*`、`adapters/`、`examples/`、测试与构建脚本。
TLS 由插件 `redis_tls.cpp` 运行期动态加载 OpenSSL 实现（不链接 OpenSSL 头件）。

## 编译方式

由仓库 `build.sh` / `CMakeLists.txt` 以 C 编译器编为对象文件再与
`src/ext/redis/*.cpp` 链接成 `build/Lib/_redis.pil`：

```
alloc.c async.c hiredis.c net.c read.c sds.c sockcompat.c
```

Windows 需要 `-lws2_32`；POSIX 按需 `-lpthread`。
