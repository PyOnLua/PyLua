---
name: pyonlua-abi-object-passthrough-qa
description: 宿主ABI对象传参/返回能力——两硬缺口已于v0.13嵌入轮闭合(Conv<Value>透传+hold持久根+def_native)；指南/kit分发形态见pyonlua-v013-embed-kit
metadata:
  node_type: memory
  type: reference
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

宿主嵌入 ABI（src/host/pylua_api.h，header-only）对象传参/返回能力——**2026-11-21 QA 轮定位的两硬缺口已于同日 v0.13 嵌入轮全部闭合**：

**已闭合（v0.13，见 [[pyonlua-v013-embed-kit]]）**：
1. ~~跨调用长期持有无机制~~ → `Engine::hold(Value)→int64 句柄 / held / release`：隐藏模块 `__embed_roots__` 挂 vm.modules（GC 根集）+ dict_set/del；hold 内部 gc_pin 包裹懒建分配点；`call<Value>` 返回值"落 C++ 局部即裸奔"缺口闭合（test_embed_roots：hold 跨 gc.collect 存活锁死）。
2. ~~裸 NativeFn 未暴露~~ → `Engine::def_native(name, NativeFn, user)` public（转调原 private reg_builtin）。
3. Conv 层标量-only → 补 `Conv<Value>` 裸透传（to/from 原样）；复合值组装仍走 `raw()` + pyl.h（vector/map 模板特化未做——按需再加）。

**仍开放（存量，非缺口级）**：绑定方法 Args 无 Instance*/Dict* 特化（`Vec2::dot(const Vec2&)` 类签名仍编不过——对象实参走 Value/`__ptr` 句柄路线）；def_property（读写 setter）与宿主类多继承缺；pyl_ext_api_v1 进程内复用（pyl_ext_wrap_entry 无需 dylib）仍未文档化为宿主通道（指南已划界为插件专用）。

**Why:** 嵌入场景（宿主应用互调脚本对象）的能力边界判定依据。
**How to apply:** 用户问对象跨 ABI 即引此结论——传/持复合值与对象已通（指南 docs/嵌入指南.md §2）；类绑定方法收对象实参仍是标量白名单。相关：[[pyonlua-plugin-arch-stdlib-roadmap]]。
