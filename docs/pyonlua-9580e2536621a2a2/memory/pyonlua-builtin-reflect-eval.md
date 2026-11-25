---
name: pyonlua-builtin-reflect-eval
description: 2026-11-23 反射与动态执行轮：object
  根类+dir/globals/vars/ascii/assert_+aiter/anext+compile/eval/exec
  十一件内建交付（三裁定+315 手冻再生序+零 pin 依据）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_d541ec98-fa03-4a51-8cc9-5974f747c360
---

反射与动态执行轮（2026-11-23，luagc 分支，未提交时点）：

- **三问裁定**：assert 关键字表达式位不可达（parser "unexpected keyword in expression"）→ **换名 `assert_`**（Lua assert 语义+Python 异常口径：真值返 v；假值异常实例原样上抛/字符串包 AssertionError/缺省 "assertion failed!"）；eval/exec **不收 locals**（Proto 无局部名表代码级证实：LocalVar 向量 finish_proto 丢弃，无任何按名取局部指令）；compile **返回零参可调用函数**（不造 T_CODE）且**三参必填**（原设计 filename/mode 可选，对拍发现 CPython 缺参即 TypeError——收紧消除兼容陷阱）。
- **object 根类机制**：native Type（dict 空/mro=[object]/prim_kind=0xFF）+ prim 类型 mro 尾接靠 **new_prim_type 容量预留 +1 槽**（mro 是 Type 块内联分配不能 realloc；GC 遍历只读 [0,nmro) 故预留槽无痕）；🔴PK_BOUND 别名 PK_NATIVEFN（同对象）尾接循环须去重否则越界写邻块；n_create_class 零基类注入走 C3。**语言面变化：isinstance(x, object) 从 NameError 变恒真**（113 既有用例零回归）。
- **globals() 帧回溯依据**：native 执行期 `vm.co->ci` 即**脚本调用方帧**（n_super 零参同型）→ 取 `fn->upvals[0]`（恒 closed，<env> 不变量）的 env dict；沿 prev 链覆盖 native 嵌套。
- **eval 族零 pin 依据**：gc_alloc 从不触发回收（回收仅显式 gc_check 点）→ proto/fn/env 间 C 局部窗口安全；pyl_call 压参后整链驻栈生根。编译期 freeze 罩；**nupvals==1 校验必须**（嵌套函数 proto 也有 upvals[0]=<env> 但 nupvals>1，1-upval 壳执行 OOB）。eval 'eval' 模式=`"return (" + src + ")"` 包层（parser 顶层 return 合法+模块函数返回值通路现成，零新编译模式）；同一 Proto 换 env 重建（pyl_make_module_fn 公共化）= code 对象 env 无关性。编译失败=syn_diag stderr 先行+脚本层 SyntaxError（_prelude 补类，无 ExcKind——raise_syntax 经类可调用 pyl_call 构造+pyl_throw OP_RAISE 同型；vm.err 先置再分配 __context__ 故免 pin）。
- **aiter/anext 在 _prelude 用 async def 写**（自然位：协程体惰性=await 时才调 __anext__，CPython 观感一致；default 走哨兵类，调用期求值 thunk 语义下全局哨兵名每次查找生效）。改 _prelude 后必跑 `python tools/embed_stdlib.py gen` 再生 prelude_src.inc（构建优先内嵌）。
- **ascii**：pyl_repr 后码点级转义（pyl_utf8_get 公共化——🔴codec.cpp 全体在匿名命名空间内，直接加定义=内链不导出，须收口→pyl 作用域定义→重开）；与 CPython 逐字节同形。🔴Windows 冒烟陷阱：`-c` 实参 ANSI 坑会伪装成转义 bug（GBK 字节按 UTF-8 误读出 \u0590 类假象）——非 ASCII 验证必须走脚本文件。
- **🔴suite 315 手冻再生序技巧（机制级，用户追问后已详解——适用于一切写 errout 的未来用例）**：run_suite 把 `vm->out` 与 `vm->errout` 指向**同一 tmpfile**（单一 FILE\* 单一缓冲 → 捕获流=真程序序，errout 诊断混入比对流）；而 shell `>out 2>&1` 合流的是**两个 fd**——stderr 不缓冲立即落盘、stdout 块缓冲退出才 flush → 合流文件恒为 [全部 stderr][全部 stdout]，与程序序无关。两者在"诊断与 print 交错"时必然错位。**解法=把流整成两段连续**：触发 errout 的调用（eval('1 +') 等语法错误，syn_diag 先打 stderr 再抛可捕获异常）全部置文件最前、结果存变量、"先触发后打印"——程序序变为 [diag1][diag2][全部 print]，与 shell 合流序恰好重合，`pylua file >out 2>&1` 一条命令精确再生手冻 .out（后来者改测试无需手工拼装）。CPython 生不了的原因：被 except 捕获的语法错误 CPython 不打 stderr 且 traceback 格式不同=诊断文本方言专有。手冻自证风险对冲：stdout 段另行人工 diff CPython 零差（除方言诊断文本外期望值仍由 CPython 背书）。assert_ 等本仓特有名用**静默强断言**形态（成功零输出/失败 print BAD*，两解释器输出恒同，.out 仍可 CPython 再生）。
- **验收**：suite 314/315 新增，**115/115×（常态+GC stress）**+tests 95/95；dir 对拍用 dunder 过滤后强相等（CPython object 携 ~20 dunder=注册面差异非语义差异）；`type` 名字解析到 native 函数非 Type 对象（既有 quirk，issubclass(type,·) 不可用）。
- **同日双修复（验收途中发现的既有问题，已修）**：①**`type` 改类对象暴露**——原 `reg_native("type")` 覆盖 prim_type 位致 `print(type)` 报 `<built-in function type>`、`issubclass(type, object)` TypeError、`isinstance(x, type)` 不可用（**range 偏差详解 #4 同病理同修法**：注册换 dict_set 暴露 prim_types[PK_TYPE] + 构造语义移 prim_type_call PK_TYPE——default 落 VAL_UNDEF 会写空槽必须显式接住；pyl_type_of/pyl_create_class_call 公共化导出，顺带解锁 **type(name, bases, dict) 三参动态建类**=__create_class__ 同体；消费者面安全：argparse `self.type = type` 存引用照常可调用）。②**Windows `-c` 实参 ANSI→UTF-8**（pylua_main，CRT 的 argv 是 ACP 编码而 str 域恒 UTF-8）——**只转 -c 之后实参、路径位不转**（fopen 路径层 ANSI 直通全仓无 u8→wide 通道，全面转换反破坏非 ASCII 脚本路径）；残差=GBK 不可表示码位（astral emoji）在 CRT 宽→ACP 步已损不可逆，走脚本文件不受影响；全面宽字符 argv+u8 路径层=独立工程未立项。314 补 type 断言 5 行（CPython 可对拍）。
- 文档五处同步：语言规范 §10 内建清单+异常层级 SyntaxError、使用说明轮次节+suite 计数 95→115、标准库说明 prelude 计数 225/33→245/35+异常 29 类、已知问题交付记录。

**Why:** 用户点名补齐内建反射面与动态执行族；eval 族是此前借鉴评估留档项（M6 取向+locals 硬约束）的落地。
**How to apply:** 新增 native 内建照 rt_register_core reg_native 路径；改 _prelude 后必 regen inc；带 stderr 诊断的 suite 用"前置触发+后置打印"保手冻可再生。相关：[[pyonlua-lang-borrow-eval]]（eval 族留档已落地）、[[pyonlua-v012-sys-attrs]]（264 同期）。
