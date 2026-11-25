---
name: pyonlua-auto-root-nursery-qa
description: 2026-11-25 只读问答：能否用"new 即自动入根"免去
  gc_pin/gc_unpin——结论=能免去绝大多数但须补"安全点截断+返回值收养"两条，旧对象与长循环 native 两类仍要显式根；已含性能估算与释放点接口设计（gc_keep_mark/gc_keep_release）；未实施、未获裁定
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e435a077-005f-479b-a838-4c18fd277665
---

2026-11-25，用户问：一线程一 VM、无线程冲突的环境下，能否免去 gc_pin/gc_unpin，比如每个变长对象 new 的时候自动加入根。全程只读（plan mode），没有改代码，没有构建或跑测试，只是读码后直接回答。用户没有表示要不要做。

**回答要点（勿重新推演）**

- 线程模型只带来"保活表放 VM 里不用加锁"；pin 的成因是 GC 看不见 C++ 局部变量，与线程无关。
- 直接做都不行的两种：加进去不移除=泄漏；下次回收时移除=不安全（一次 native 调用窗内会回收多次，stress 模式每个安全点全量回收，第二次回收时对象已出根）。
- 成立的版本三条：
  1. 分配即入表：所有 GC 对象都走 `gc_alloc` 单一入口（`src/core/gc.cpp`），加一个分支。
  2. 安全点截断：调度循环在每个安全点把表截回本层入口位置；脚本自己的垃圾照常回收，native 手里未写回的对象保活到 native 返回。
  3. 返回值收养：脚本返回给 native 的值自动入表；`pylV_execute` 只有 3 个调用点（`pyl_call_kw` 一处、`pyl_resume` 两处），改这两个函数。
- 做完后 fresh 对象漏钉的后果从崩溃变成多占内存。
- 仍要显式根的两类：**旧对象**（非本次调用产生、最后引用被重入代码或自己抹掉，例 `vm.cpp` precall T_TYPE 分支钉的类对象、`stdlib.cpp` json "原键先钉（重入可删键+GC）"）；**长循环 native 为控内存保留的根**（`''.join(gen)`、`max`、`re.sub` 函数替换会 O(1)→O(n)；join/min·max/reduce/zip/sort 每轮换持的根要留）。
- 全免只有保守 C++ 栈扫描一条路，此前已否决。
- 未验证：17 个安全点只核对了 7 个（precall 两处 + NEWLIST/NEWTUPLE/NEWDICT/NEWSET/CLOSURE，都是结果写回后才回收的指令尾形态），CALL/TAILCALL/CONCAT 的 10 个没看；保活表扩容失败怎么处理没设计；128 处守卫"绝大多数属可自动覆盖类"是按注释判断、没有逐处分类。

**同日两追问（已答，勿重答）**

- 性能：预期很小，读码估算未实测——每次分配多一分支+一次入表（纳秒级）、每个安全点多一次比较（调度循环每条指令零新增）、每次回收多走一遍保活表（通常几十项，每项 8 字节）；反向收益是上百处守卫的入栈出栈省掉。会明显变差的只有"长循环 native 不加释放点"（保活表随数据量线性增长、嵌套每次回收都遍历它）。未量化项：浮动垃圾晋升老年代让 major 略大。实测须同批交错 A/B（gc.cpp 热点函数挪 192 字节就差 5%）。
- 保留 gc_unpin 与 gc.disable/enable 能否优化浮动垃圾：**一个有用一个没用**。
  - 单槽 `gc_unpin` 摘不到自动入表的对象（native 没有句柄）；有用的是作用域形式——先显式钉住还要用的值（栈槽，不受截断影响），再调一次"截断到水位"放掉本轮其余项，浮动垃圾从"保活到 native 返回"变成"保活到本轮结束"。`n_zip`/`n_filter`/集合运算已是"外层作用域+每轮内层作用域"，接上即可；min/max、reduce、regex、join、sort 每轮要加一行释放。
  - 🔴释放要做成显式调用，不要绑在作用域析构上：靠自动挂根写的代码会在作用域结束时悄悄丢根，回到漏钉崩溃。
  - `gc.disable/enable` 帮不上忙：只暂停自动回收，保活表照常增长，真垃圾也一起堆着；也不能赋予"释放"含义——脚本自己能调，回调里一句 `gc.enable()` 就会放掉 native 的根。
  - 一句话：浮动垃圾的问题不是回收没发生，而是回收时它们被当成活的。

**释放点的具体接口（第三追问，设计示意、未实现未构建）**

- 两个函数，放 `src/pyl.h` 紧邻 `gc_pin_frame`，名字示意：`uint32_t gc_keep_mark(VM&) { return vm.keep_n; }`；`void gc_keep_release(VM&, uint32_t km)` 把 `keep_n` 截到 `km`，APICHECK 档断言 `km >= keep_mark`（越过外层会放掉别人的根）。不配对。
- 前提四处：VM **尾部**加 `GCObject** keep; uint32_t keep_n, keep_cap, keep_mark;`（`GC` 结构体在 VM 头部，往里加会后移热点字段）；`gc_alloc` 末尾 `gc_keep_push`，扩容失败走 `pyl_throw_oom`；`gc_check` 入口先截到 `keep_mark`、`gc_mark_roots` 标 `[0, keep_n)`；`pylV_execute` 三个出口恢复 `keep_mark`（最外层实例取 0，否则宿主层入表的项没人截），`pyl_call_kw`/`pyl_resume` 返回值是指针就入表。
- 调用三步：`RootScope s(vm)` + `s.keep(跨轮还要用的值)`；循环内本轮开头 `km = gc_keep_mark(vm)`；轮末 `gc_keep_release(vm, km)`。`n_filter` 示例：`it`/`out` 显式 keep，轮内的 `v`/`r` 不用钉（本轮产出在水位之上），轮末随释放点放掉；现有"每轮内层 RootScope"写法不用改，两种可并存。单槽 `gc_unpin` 原样只管显式 pin。
- 三条规则：水位必须本轮开头取（循环外取一次、循环内反复放会放掉前几轮留在 C 局部的值）；释放前跨轮还要用的值必须已显式挂根；忘调良性、放过头致命，异常跳过释放点也良性。

**Why:** 用户觉得 pin 心智负担大，在 [[pyonlua-pin-avoidance-patterns]] 的 RootScope 迁移之后继续追问能否彻底自动化。

**How to apply:** 用户若要推进，从这三条规则起步，先补看剩余 10 个安全点是否都是指令尾形态；不要重新论证"能否"。plan mode 下 `git`、`date`、`awk`、`sed`、`for`/`$()` 的 Bash 命令会被拦，纯 grep/ls/cut 管道可用。
