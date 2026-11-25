---
name: pyonlua-v013-embed-kit
description: v0.13 嵌入轮交付：嵌入指南/静态+动态库+embed-kit 分发/Conv<Value>+hold
  根表+def_native；build.sh 对象化与示例门禁
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e66d30c6-649e-4ad6-a839-c1dcfbb029ca
---

✅ v0.13 增补轮交付（2026-11-21，接 [[pyonlua-v013-zlib-plz]] 同日）：**第三方嵌入引入**。

- **能力**：pylua_api.h 补 `Conv<Value>` 裸透传 + `Engine::hold/held/release` 持久根表（隐藏模块 `__embed_roots__` 挂 vm.modules——dict 即根；hold 内 gc_pin 包懒建分配点）+ `def_native` 裸 NativeFn 通道；删未用 `#include <io.h>`（POSIX 可编）。
- **分发**：build.sh 对象化重构（src 一遍编 build/obj/，三可执行改链对象）→ `build/libpylua.a`（ar 含 yyjson/miniz）+ `build/pylua.dll`（MinGW -static-libgcc -static-libstdc++ 自含 CRT；POSIX .so）+ **embed-kit**（`build/embed-kit/`：include/{pyl.h,host/pylua_api.h,host/pylua_ext.h} **原相对布局拷贝零头文件改动**（pylua_api.h 的 `../pyl.h`、pyl.h 的 `host/pylua_ext.h` 因此零改即成立）+ lib/* + README）。CMake 加 pylua_shared + 四示例目标（备用路径）。
- **门禁**：examples 四件编译+运行含 OK（链接 libpylua.a 兼作静态库门禁）；embed_demo 含 hold 跨 gc.collect 断言；test_all embed_roots 单测；**第三方干净目录模拟**（仅 kit + 单 .cpp 静态/动态双链编跑）。
- **文档**：docs/嵌入指南.md（三路径精确命令/全 API/纪律）；使用说明 §9 编译命令修正（v0.13 前漏 vendored 依赖不成立）；技术方案 §10 旧稿标注"以 Engine 实发为准"。

🔴 教训：① kit 头件布局必须保持 `include/pyl.h` + `include/host/*` 相对结构（`../pyl.h` include 链）——拍平即断；② MinGW DLL 加 -static-libgcc -static-libstdc++ 免目标机运行时依赖；③ 源码级全量命令必须含 `-Ibuild/yyjson/src -Ithird_party/miniz` + 两 .o（stdlib.cpp/zip.cpp/zlib_mod.cpp 的必然依赖）；④ 静态/动态双链验收要在**干净目录**做（仓库内编译会蹭到 -Isrc 假绿）。
