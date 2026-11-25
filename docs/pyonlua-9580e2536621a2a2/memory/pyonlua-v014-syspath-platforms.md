---
name: pyonlua-v014-syspath-platforms
description: v0.14 sys.path 四平台默认序（Win/POSIX 新序+iOS/Android 宿主注入 pyl_add_path）+
  PYLUA_VERSION 宏，门禁全绿
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3471f912-c81f-4410-836f-c4a5fcdcc269
---

# v0.14 sys.path 四平台默认序（2026-11-22 交付，用户设计+裁定）

用户提出新默认序并裁定"连桌面新序一起实现"：

- **Win**：`.` → `Lib` → `<exe目录>/Lib`（exe 目录 = GetModuleFileNameA/readlink，抽 `current_exe_dir()` helper 与 sys.prefix 共用，stdlib.cpp）
- **POSIX 桌面**：`.` → `Lib` → `/usr/lib/pylua<PYLUA_VERSION>`（CPython 风格无连字符；**版本三段位裁定（2026-11-22）**：`PYLUA_VERSION` 取 `0.14.0` 形 → `/usr/lib/pylua0.14.0`）
- **iOS/Android**：`.` → `Lib`（沙盒无系统槽）——**宿主注入**：`pyl_add_path(vm,dir)`（import.cpp，仿 pyl_set_script_dir：追加尾+字面查重+可多次）/ `Engine::add_path`（pylua_api.h）
- 旧小写 `"lib"` 项**移除**；PYLUAPATH 项与 script_dir[0]、venv 插入位不动

## 关键决策与坑

- **`pyl_str_c(vm, "..." PYLUA_VERSION)`** 字面量拼接可用；PYLUA_VERSION 宏在 pyl.h 顶部（单一来源，sys.version 串同步改宏——原滞留 v0.12）
- **pyl_add_path 是 per-VM**：threads spawn 子 VM **不继承**（子 VM 重建 sys.path）——跨 VM 统一走 PYLUAPATH（VM 创建期读取）；已注释+写进嵌入指南
- iOS/Android 布局表写进嵌入指南 §6（iOS bundle/pylua-<版本>/ + Frameworks；Android filesDir 首启提取 + nativeLibraryDir——**assets 非文件系统、zip 通道只读真文件**是提取路线的根因）
- **suite 274 断言旧 `'lib' in sys.path`**——存量依赖，已改断言新序；改默认序类特性前先 grep tests
- 测试管道 `| tail` 下 stdout/stderr 交错会**吞 summary 行假象**（RC=0 才是真相判据）；tests.exe 单测用文件重定向验证
- Edit 工具替换注释行时曾把函数签名并上同一行（编译错暴露）——**编辑后必看构建结果**

## 门禁

suite 98/98（97+299_syspath_defaults，win32 分支验 exe-Lib 尾槽）+ tests 156/0（+add_path：注入/查重/import 命中三断言）+ examples×5 + stress×2 全绿。`pylua -c "print(sys.path)"` 实测 `['.', 'Lib', 'D:\\...\\build/Lib']`。

相关：[[pyonlua-v014-initpkg]]（同日另一交付）、[[pyonlua-v012-syspath-venv]]（v0.12 旧序——已被本轮取代）
