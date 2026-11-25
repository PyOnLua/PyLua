---
name: pyonlua-defect5-encoding-round
description: ✅2026-11-24 台账五件修复轮全交付勿重复：编码边界层（locale 事实源+codec 归口+os/open
  宽化）+find 码点统一+bytes find 族+IOError 别名+docstring 旁表；勘误"路径转换层死循环"；九坑记档
metadata:
  node_type: memory
  type: project
  originSessionId: sess_cf6879b3-efd9-4013-a283-b40363929f35
---

✅ 2026-11-24 原生缺陷台账五件修复轮**全量交付勿重复**（承接同日 setuptools 轮台账；suite 318-322 新增、122/122 全绿、check/ embed/doc_audit/setuptools/ext/mod/C++ 门禁全过）：

- **边界编码层（裁定架构）**：`locale.getpreferredencoding()`（`__locale` native+stdlib/locale.pyl 薄包装 LAZY）=系统首选编码唯一事实源，**进程级缓存**（magic static；Win=GetACP "cp936"/POSIX=CODESET 兜底 UTF-8）；**内部恒 UTF-8**，文件名/env 按它边界转码；**实现归口 codec.cpp**"进程边界转码"段（纯 C 签名 pyl.h 导出；Win u8↔wide 尽力 U+FFFD/POSIX 直通或 iconv）。
- **修复面**：getenv（`_wgetenv`）/environ（`GetEnvironmentStringsW`）/getcwd·listdir·walk·abspath 回灌/`_wstat64·_wchdir·_wremove·_wutime`/fs::path(wstring) 族/**open() `_wfopen·_wopen·_wfdopen`**；find 族 str 改码点下标+start/end 生效（ASCII 快路径 memcmp 零回归）+bytes/bytearray 补 find 族（字节单位）；IOError=OSError 别名（层级原是反的 OSError(IOError)，EXC_MAP 指 "OSError" 零改动换类）；docstring=NATIVE_DOCS 静态 C 表+pyl_getattr T_NATIVE/T_BOUND `__doc__` 分支（T_BOUND 借 self 判主消歧 count 三主）。

**Why:** 中文 Windows 的 ACP 字节直灌 str 破坏 UTF-8 不变量是五件缺陷的共同根因；用户裁定以 getpreferredencoding 为事实源、内部恒 UTF-8、按系统 wide 化、助手并入 codec。

**How to apply:**
- 🔴 **勘误**：setuptools 轮"stat 族路径转换层死循环"定位不成立——全仓 12+ 转换/步进循环审计恒前进；`_scan_deps` 挂死真因=find 忽略 start 的脚本层循环。同域真缺陷 `utf8_get` 无边界过读≤3B 已修（avail 参数+非法→1B U+FFFD）。
- 🔴 **九坑**：①bash 赋值位不收非 ASCII env 名（`中文=1` 按命令解析）——用 `env` 命令或 ASCII 名+中文值；②本机 CPython 3.15 恒 UTF-8 mode→locale/异常类期望不能拿它生成（319/320 手冻）；③155_diag.out 锁 `type(e).__name__`——IOError→OSError 4 行须同步；④`os_rename` 须 `gc_full` 先行（`open(...).read()` 未关句柄挡 MoveFileW，remove 同款纪律）；⑤.gitignore `*.out`——新 suite .out 提交须 `git add -f`；⑥embed 构建 FATAL 未登记模块——stdlib 新 .pyl 须进 embed_stdlib.py LAZY（本轮连带补了用户 WIP 的 setuptools）；⑦CPython rindex 报错文案是历史 typo "subsection"（本仓统一 "substring"，对拍勿打印该消息）；⑧methods.cpp 工具函数定义位晚于 startswith 使用点会编译炸——sf_* 块放 startswith 前；⑨embed 懒载验证须藏起 build/Lib 否则命中邻位文件非内嵌。
- **遗留开放**：import/.plc/zip/argv 路径位维持窄通道（独立工程）；pathlib mkdir(parents=True) 盘符首件（setuptools 台账第 6 件）；FileNotFoundError/PermissionError 细分类（单 EXC_IO 桶）；T_FUNCTION f.__doc__（函数属性承载基建）；chr(0xD800) 不拒代理对；ctypes POSIX wchar 容量过写隐患。
- 相关：[[pyonlua-v015-stdlib-files]]（embed 清单纪律）、[[pyonlua-ctypes-round]]（ctypes 转码器）、[[pyonlua-doc-audit-202611]]（doc_audit 门禁）。
