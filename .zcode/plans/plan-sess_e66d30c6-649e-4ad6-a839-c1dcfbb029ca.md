# v0.13 增补轮：第三方嵌入引入（嵌入指南 + 静态/动态库分发 + Conv<Value>/hold 能力补齐）

## Context

用户问题："第三方应用如何引入本项目，嵌入脚本执行？" 勘察结论：`src/host/pylua_api.h` 的 `pylua::Engine`（560 行 header-only）**已完整可用**（def/def_fn/def_class/run_source/run_file/global/call/try_call/call_async），4 个示例齐备（examples/embed_demo 等）；但"第三方引入"存在五处真实摩擦：

1. **使用说明.md:189 编译命令不成立**——漏 `-Ibuild/yyjson/src -Ithird_party/miniz`、yyjson.o/miniz.o、`-lws2_32`（stdlib.cpp:845 / zip.cpp:12 / zlib_mod.cpp:9 的必然依赖）
2. **示例不进任何构建门禁**（历史手工验证）
3. **无库产物**——只能拉全源码一起编；无 install/kit
4. **Conv 层标量-only**（pylua_api.h:31-68 仅 6 特化，无 `Conv<Value>`）——宿主传/收 dict/list/对象即编译期撞 incomplete type；且 `Engine::call` 返回的 Value 落 C++ 局部后不在任何根集（gc.cpp:319-358 根集无宿主挂点），**下次 GC 即可能被回收**（QA 轮已定位的两硬缺口）
5. **pylua_api.h:19 `#include <io.h>`** Windows 专有、未使用、无守卫——POSIX 嵌入编译即失败

用户裁定：**补齐两硬缺口**；分发形态为**静态库 + 头件包，并增加动态链接库**。

## 实施步骤

### 1. pylua_api.h 能力补齐与修复

- 删除未使用的 `#include <io.h>`（:19，可移植性修复，POSIX 可编）
- **`Conv<Value>` 特化**（to/from 原样透传，约 4 行）——`eng.call<Value>("make")`、`def_fn` 返回/收参 Value 全通；复合值组装经 `raw()` + pyl.h 的 pyl_new_list/dict/dict_set（指南示例展示）
- **`Engine::hold(Value) -> int64_t` / `Engine::release(int64_t)` / `Engine::held(int64_t) -> Value`**：per-Engine 持久根表——懒建隐藏"模块" `__embed_roots__` 挂 `vm_->modules`（modules 是 GC 根集，dict 即根——builtins/modules 现存证明），handle=自增 int 键，release=dict_del，held=dict_get；Engine 析构随 VM 销毁自然释放（hold 的对象生存期=Engine）
- **`Engine::def_native(name, NativeFn fn, void* user)`** public（把现 private 的 reg_builtin 调用暴露，~5 行）——裸 NativeFn 通道（宿主直接收 `(VM&, args_base, nargs, kw*)` 签名），闭合 QA 记的缺口 B

### 2. 构建与分发（build.sh 权威 + CMake 备用）

build.sh 中等重构（顺带把现状"每个 exe 全量重编 src 三遍"改为一遍对象编译）：
- **对象化编译**：`src/**/*.cpp` 循环编到 `build/obj/*.o`（一次），四个产物改链 `build/obj/*.o + yyjson.o + miniz.o`
- **静态库**：`ar rcs build/libpylua.a build/obj/*.o build/yyjson.o build/miniz.o`
- **动态库**：MinGW `g++ -shared -fPIC ... -o build/pylua.dll`（默认可见性全导出；`-static-libgcc -static-libstdc++` 自含 CRT 免运行时 DLL 依赖）；POSIX `build/libpylua.so`（-fPIC）。.pil 插件与宿主零符号耦合（设计使然），DLL 化不影响
- **embed-kit 分发包** `build/embed-kit/`：`include/pyl.h` + `include/host/pylua_api.h` + `include/host/pylua_ext.h`（**原相对布局拷贝，零头文件改动**——pylua_api.h 的 `../pyl.h` 与 pyl.h 的 `host/pylua_ext.h` 均成立）+ `lib/libpylua.a` + `lib/pylua.dll(.so)` + `README.md`（静态/动态两条编译命令）
- **示例门禁**：build.sh 编译并运行 examples 四件（embed_demo/trycall_demo/asyncio_embed_demo/asyncio_host_demo），运行输出含 OK 标记才算过
- CMakeLists：加 `pylua_shared SHARED` 目标与四示例目标（与 build.sh 产物对齐；CMake 路仍为备用）

### 3. 文档

- **新增 `docs/嵌入指南.md`**（第三方视角独立成篇）：
  - 三条引入路径与精确命令：源码级（全量命令修正版）/ 静态库 kit / 动态库 kit（Win MinGW + POSIX 双栏）
  - Engine 全 API 面（含新增 call<Value>/hold/release/held/def_native）；对象绑定（ClassBinder、`__ptr` 句柄、生存期=Engine）
  - async 两形态（call_async 阻塞驱动 vs Future 注入 §9i 契约）
  - 纪律章：GC（gc_pin 临时根/hold 持久根/自定义类型 gc_register_type）、单线程 D7（工作线程不触 VM）、每线程一 VM（channel.cpp thread_body 为参考实现）、用过 threads 须 `pyl_threads_shutdown(true)`、**宿主 C++ 异常不得穿越 pyl_\* 边界**（setjmp/longjmp 通道）
  - 限制清单：MSVC 不支持（存量）、def_property 读写属性缺、多继承宿主类缺、`-fno-exceptions -fno-rtti` 混编边界说明
- 使用说明 §9 编译命令修正 + 指向指南；技术方案 §10（:353-369 旧设计稿）标注"以 pylua_api.h Engine 实发为准"修订；已知问题 v0.13 增补节（两缺口闭合 + kit 形态 + 门禁 + io.h 修复）；README 嵌入段与产物清单更新

### 4. 测试

- examples 运行门禁（build.sh 内，主验收面）——embed_demo 增加 `call<Value>` + hold 跨 `gc.collect()` 存活断言（hold 后强制回收、held 取回完好）
- tests/test_all.cpp 加小单测：hold/release 根表（hold → gc_full → held 完好；release → 回收）、Conv<Value> 往返
- suite 语言面无改动，77/77 回归即可

## 验证

1. `./build.sh` → 四件套 + build/libpylua.a + build/pylua.dll + build/embed-kit/ + 四示例编译并运行全 OK
2. `./build/pylua --test-suite tests/suite` 77/77 ×（常态 + PYLUA_GC_STRESS=1）；`./build/tests`（含新单测）
3. **第三方干净目录模拟**（指南命令即门禁）：拷 embed-kit 到独立空目录，仅凭 kit + 一个 my_app.cpp 分别以静态、动态两种方式编译链接并运行成功
4. `./build/pylua tests/doc_audit.pyl` 不回归

## 关键文件

- `src/host/pylua_api.h`（Conv<Value>/hold/def_native/删 io.h）
- `build.sh`（对象化 + 双库 + kit + 示例门禁）、`CMakeLists.txt`（SHARED + 示例目标）
- 新增 `docs/嵌入指南.md`；修正 `docs/使用说明.md` §9、`技术方案.md` §10、`docs/已知问题.md`、`README.md`
- `examples/embed_demo.cpp`（补 Value/hold 断言）、`tests/test_all.cpp`（根表单测）