---
name: pyonlua-v07-core-cond-libuv
description: v0.7 语言核心七项+条件组+libuv 的语义契约与五条排障教训（寄存器重叠/语境判定/MSB-first/补码恒等式实证）；libuv Windows 九链接集实证全必须
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.7（2026-11-19）：按用户次序 #7→4→3→1→5→6→8 实施语言核心补全 + re 条件组（撤销 D10 暂缓）+ libuv 1.53.0 底座。门禁 122 + **33/33 套件**（168/182/190/195/205/210/215/220 新增）+ stress 33/33 + embed/readme/mods(relmain)。

**语义契约（要点）：**
- match：字面量模式中 **None/True/False 按 identity（OP_ISID）**——`1` 不匹配 `True`（PEP 634）；`**rest` 拒绝 `**_`（同 CPython）；重复捕获按顶层 `|` 各备选独立集合报 SyntaxError；位置类模式经 `__match_posattr(cls, ma, i, npos)`（越界 TypeError 报**总模式数**）
- `:=`：ternary 入口前探 NAME':'=' 三连 token；语句级裸形式为 **PyLua 扩展**（文档化）
- 相对导入：`pyl_resolve_import` 读**当前帧 Proto→module_name**；`__main__`→顶层（脚本目录）为扩展；`from . import x` = `__import_rel__` 双路（子模块→包属性回落，基包无自身文件时 ensure_package 空包）
- 嵌套星号目标：**LHS 语境 = 逻辑行深度 0 含 P_ASSIGN/AUG***（`stmt_is_assignment` 前瞻扫描；否则表达式语句走全运算符）
- bigint 位运算：base-2^32 肢往返；补码恒等式（**CPython 实证**，勿信手推）：`x&y(n,n) = -(ma|mb)-1`、`x|y(n,n) = -(ma&mb)-1`、`x^y(n,n) = ma^mb`、`p&n = p-(p&m)`、`p|n = -(m-(m&p))-1`、`p^n = -(p^m)-1`（m=-n-1）
- re 条件组：R_COND 指令（x=组号 y=no 起点；caps[2g]≥0 = 参与）；id 须已定义（数字 ≤ngroups / 名查 names）
- libuv：vendored 同 yyjson 模式（**用户裁定不用 mimosa**）；平台分支 gcc -dumpmachine；Windows 链接集 **ws2_32 psapi user32 iphlpapi synchronization dbghelp ole32 shell32 userenv**；`::uv_version()` 限定防同名遮蔽
- **Windows 九链接集实证（2026-11-19 只读核查，build.sh:41）：全部必须、无可省项**——即使桥当时只用 uv_default_loop/uv_now 内省 API，exe 导入表九 DLL 全现。拉入链：`uv_default_loop`→core.o(loop init)→强制 util.o（WSAStartup→ws2_32、GetAdaptersAddresses→iphlpapi、GetProcessMemoryInfo→psapi、GetUserProfileDirectory→userenv）+ tty.o（`uv__console_init`→user32：GetMessage/MapVirtualKey 控制台按键解码）+ thread.o（SRWLock）/pipe.o（WaitOnAddress）→synchronization + process.o（SymSetOptions→dbghelp、CoTaskMemFree→ole32、SHGetKnownFolderPath→shell32）。**四件套 ws2_32/iphlpapi/psapi/userenv 是 libuv 官方 CMake 经典集**，user32/tty、synchronization/pipe(1.4x+)、dbghelp+ole32+shell32/process(1.5x+) 为版本演进增量——升 libuv 时随其 CMakeLists 核对。ADVAPI32.dll 在导入表但**不在 -l 列表**（MinGW gcc 驱动默认带入，无需处理）。静态 .a 对象粒度拉入不可瘦身（core 交叉引用 console init/endgame 钩子，剔除 tty/process 源即断链；stub 符号破坏升级路径）。核查方法：`objdump -p exe | grep "DLL Name"`（哪些被拉）+ `nm -A *.o | grep " U 符号"`（谁引用）——升版/改桥后复用此法验证

**排障教训（五条，全是静默错）：**
1. **CALL 帧寄存器重叠**：native 调用序列中，先 `fs->reg()` 占名值槽再开 `__match_attr` 帧——中途 reg() 返回与已 MOVE 实参重叠（两次翻车：LIST_APPEND 方向 A=list B=elem 反转发致段错误；属性名求值覆写 obj 实参）
2. **语境切换需判定式**：赋值 LHS 换目标解析器后，纯表达式语句（`1/0`）走目标路径语法错——解析器分路必须有显式语境判定（本例：行内深度 0 赋值符扫描）
3. **base 转换竖式方向**：`v = v*B + limb` 迭代必须 **MSB-first**（limbs 为小端→倒序遍历）；LSB-first 会把低位肢推高（`2^64` hex 出 24 位垃圾）
4. **补码位运算恒等式两次手推皆反**——AND(n,n) 对应 uor、OR 对应 uand（由 x&y=~(~x|~y) 推）；此类恒等式一律 CPython 实证后落码
5. **neg_dec(v)=-(v+1) 与公式内 +1 重复扣减**——复合恒等式展开时逐项核对最终 ±1

**Why:** v0.7 后语言面基本对齐 CPython 常用子集；libuv 为 async 远期地基；五条教训覆盖寄存器分配/解析器分路/进制转换/补码运算四类高频错源。
**How to apply:** codegen 发 native 调用链时画寄存器占用表；新增语法改变语句头部解析时先写语境判定；进制/补码类算法先写 CPython 实证小例。相关：[[pyonlua-v06-icslots-serialize]]、[[pyonlua-v05-bigint]]、[[pyonlua-v051-yyjson]]
