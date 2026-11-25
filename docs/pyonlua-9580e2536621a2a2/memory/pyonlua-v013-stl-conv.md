---
name: pyonlua-v013-stl-conv
description: v0.13嵌入轮追加：Conv STL容器族四件套+Engine即转即pin加固+GC真触发模型勘误(gc_alloc从不回收)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b2edfe1f-60a7-46d7-b35e-794d48762e60
---

# PyOnLua v0.13 Conv STL 容器族（2026-11-21 交付）

✅ 已交付：`src/host/pylua_api.h`（纯头文件，零 VM 改动）——四族特化 `vector<T>↔list`、`map/unordered_map<K,V>↔dict`（共用 map_conv_to/from 辅助）、`optional<T>↔T|None`、`pair/tuple↔tuple`（经 pinned List 中转再 pyl_new_tuple 拷贝）+ `Conv<const T&> : Conv<T>` 引用剥壳（def_fn 常引用形参必需；非 const T& 故意不匹配）+ `PinnedCallArgs` 即转即 pin 加固 call_of/try_call_of/call_async_of/try_call_async_of 四点。from 严格口径（vector 只收 list、tuple 只收 tuple，TypeError）。门禁：examples/stlconv_demo.cpp 19 项检查（build.sh 注册）；suite 154/0；嵌入指南 5 处同步。

**🔴 GC 真触发模型（本轮勘误，勿再犯）**：`gc_alloc` 从不回收（gc.cpp:915 明示"对象构造中不一致窗口"），回收一律经 `gc_check()` 只在解释器指令安全点发动；`gc_barrier` 仅记账；`pyl_call` 入口先压参后抬栈顶（安全点之前实参已上栈）。推论：**纯 C++ 转换窗口（无脚本重入）当下不可达 GC**——对抗验证（去 pin 变体跑全绿）实证。Conv 代码内唯一真安全点入口是 `dict_set→pyl_eq/pyl_hash` 脚本钩子，STL 键全为原生可哈希型 → 不可达。**pin 保留的定位是契约纪律**（嵌入指南 §5.2 无条件要求；不依赖内核实现细节——Lua 5.4 就在分配点步进），不是当下必需。内核侧 json_from_yy/rd_sample 的 pin 同理（它们的重入通道：iternext→__next__、迭代可重入脚本）。

**Why:** 我最初按"分配即可能回收"建模并宣称"GC stress 必现"，对抗测试不咬人才暴露模型错误——该 VM 是 safe-point-only 设计。

**How to apply:** ①给宿主层写 GC 压力测试时，纯标量/字符串填装压不出窗口（vector<int> 填装零元素级分配；string 元素逐个 gc_alloc 但仍不回收）；要触发必须制造脚本重入（__eq__/__next__ 类钩子）。②注释/文档不得写"分配点触发回收"。③[[pyonlua-v013-embed-kit]] 的 Conv 白名单已扩容，旧表述"复合值经 Value/raw 通道"仅剩异形结构。

杂项教训：宏 CHECK 里 braced-init 逗号须括号包裹；def_fn 只收 lambda/std::function（取 &F::operator()），裸函数走 def；tests/test_all.cpp include pylua_api.h → 头改动被 suite 二进制连带编译验证；gc.set_threshold(1)=幼年阈值 1% 强收档。

## try_call Ret 转换保护缺口：✅方案A已交付（2026-11-21 同日）

曾呈报四案（A 宿主 setjmp 保护帧/B 汇流原生蹦床/C 干跑 check 对/D 仅文档），用户拍板 A。已实施：Engine 私有 `guarded_from(vm, r, out)` 复刻 pyl_pcall 的 setjmp 纪律（`jmp_buf* volatile saved`），接 try_call_of/try_call_async_of 尾部；demo 增两条负向门禁（`try_call(&vec,"conf")` 断言 false+last_error 含 TypeError），21/21；suite 154/0；指南 try_call 行补"返回值转换失败也转 false"。

**🔴 落地时的真坑（比方案本身值钱）——catch 分支必须先清 `vm.err_pending` 再取消息**：`pyl_strvalue` 不是裸访问器而是 str()（会重入 pylV_execute）；execute 入口见 err_pending=1 当作异常注入，entry 处无 handler 时经 pyl_call_kw 尾部 `if (err_pending) pyl_throw` 二次上抛——此刻 catch 已把 recover 还原为 null → "pylua internal: throw outside execution" abort。内核 pyl_pcall catch 的顺序（先 `err_pending=0` 再把 err 值交给调用方取消息）即为此设计，复刻时漏抄顺序即炸。排障路径备忘：-O0 也炸（排除优化/内联）→ 复刻体在 main 里成功 → Conv::from 打点证明 recover 装填完好 → 差异只剩 catch 分支自身 → 锁定 pyl_strvalue 重入。边界：call/call_async 系错误走 longjmp 是文档化契约不动；所有 Conv::to 现状零 pyl_error 无窗不必扩。
