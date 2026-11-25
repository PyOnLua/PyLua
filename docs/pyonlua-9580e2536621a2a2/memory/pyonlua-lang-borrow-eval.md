---
name: pyonlua-lang-borrow-eval
description: 脚本语言借鉴轮盘点+五语对照+逐件深展（2026-11-22）：裁定已大量落定（方言五件全选/async族推荐案/dataclass-json三层全采/C①+描述符合并），计划三次ExitPlanMode被拒未获批，执行暂停于基线构建；eval族/except*/Lua系/数值塔留档待裁定
metadata:
  node_type: memory
  type: project
  originSessionId: sess_6c447085-47c9-490b-b020-da3241245860
---

用户问"脚本语言层次还有哪些可从 Python/Lua 等学习"（2026-11-22）。三路 Explore 实证盘点（语法/语义/prelude），呈报四类候选菜单 + 实施计划（ExitPlanMode 被拒，**未获批实施，全部待裁定**）。永久排除清单（[[pyonlua-excluded-features]]）已全部剔除未列。

**基线**：语言核心已多处 Python 超集（?./??.阶梯/|>/f-string{x=}/loop-else有/C3多继承有/TCO/Unicode标识符）；f-string·str.format·printf% 三层全有。

## 一、CPython 对齐洞（近缺陷级，~1-2天）
- 🔴**位运算 dunder 全缺**：`__and__/__or__/__xor__/__lshift__/__rshift__`普通+r变体无，i变体反而有（vm.cpp:175-184 dunder_arith 只7算术；i变体 :339-341）→ 自定义类 `a & b` 不走协议
- 🔴**基本内建全无**：map/filter/pow/hex/oct/bin（runtime.cpp:1276-1348 注册表；仅 itertools.filterfalse/math.pow/bytes.hex）
- 转换钩子缺：`__int__/__float__/__index__/__pos__/__invert__/__format__/__ne__`（format 为纯 native runtime.cpp:611）
- match `as` 模式无（parser.h:785-851）；lambda `*args/**kwargs` 显式拒绝（parser.h:1672-1674）；`...` Ellipsis 词法有语法不可达（lexer.cpp:599）；`/` positional-only 无；**字面量星号解包 `[*a]/{**b}` 无**（仅调用实参侧有 unpack 标志 parser.h:1452）；`@` matmul 词法有 codegen.cpp:330 显式拒绝
- complex 复数无；`__getattribute__/__setattr__/__delattr__` 空白（[[pyonlua-attr-interception-qa]]）；描述符协议/__slots__ 无；不可继承内建类型（runtime.cpp:818）
- 🔴文档 bug：语言规范.md:67 声称语句级海象被接受，代码拒绝（parser.h:1139 为准，待修）

## 二、协议级大件（每件1-3天，含裁定项）
描述符协议 `__get__/__set__/__set_name__`（cached_property 前提）；except\*+原生 BaseExceptionGroup（现状 TaskGroup 抛脚本级 ExceptionGroup prelude.cpp:1028 只能整组粗捕）；async 生成器(asend/aclose/athrow)+async 推导式（asyncio 最后一块）；**eval/exec/compile+globals/locals/dir/vars**（宿主 API pyl_compile/pyl_run_source pyl.h:639 已有，暴露即搬运，🔴与 M6 防逆向有张力需配禁用开关）；add_note 小件。

## 三、脚本层库补齐（零VM改动纯prelude，~3-4天，性价比最高⭐）
contextlib 整模块无（@contextmanager/suppress/closing/ExitStack/nullcontext）；@dataclass（__annotations__ 底座已有）；enum 模块（match 值模式天然搭档）；functools 补 wraps/cmp_to_key/cache/total_ordering（cached_property 归描述符轮）；itertools 补 permutations/combinations/groupby/tee/batched/pairwise；collections 补 OrderedDict/ChainMap+namedtuple(_replace/_make/迭代)+Counter算术+deque maxlen；heapq/bisect/operator/string 无；time 缺 strftime/strptime/monotonic（格式化引擎独立小轮）；math 缺 gcd/lcm/isqrt/factorial/hypot；typing 补 cast/Literal/Final/TypeVar哑。

## 四、Lua 系更新（2026-11-22 复评）
goto 降级（continue 已有，剩余用途≈break n 与用户裁定有张力）；const 维持待裁定；close 与 with 重叠维持不推荐；多返回值维持搁置。JS/Ruby 对照已全被超集覆盖无新推荐。

**计划要点**（若获批）：批次一=对齐洞9项；批次二=脚本层9项；明确不带出=描述符/except*/async gen/eval族/cached_property/Lua系；suite 新号从 299 起（298_initpkg 在途）；本轮无新 Op 应零 .plc 格式变更；pyl.h 若动必全清重建；文档速查表同轮同步。

## 五、五语对照轮（2026-11-22 追问 JS/PHP/Ruby/Scala/Lisp，AskUserQuestion 两次无应答+第二次 ExitPlanMode 仍被拒）

**五语汇流项**：属性拦截三件套 ← JS Proxy/PHP `__get/__set`/Ruby method_missing/CLOS `:around` 四门佐证，建议协议级**提级首选**（~1天+压测；可用"类含钩子才走慢路径"IC门卫把开销只付给用者）。

**逐语言候选**：
- JS：**带标签 f-string**（tag收(字面片段[],值[])，安全插值DSL=SQL防注入/HTML转义/i18n，与嵌入+M6定位契合，中成本方言件）；**`??=` 条件赋值**（12种增量赋值无此族，~0.5天，与?.??同族，⭐建议采纳；&&=/||=不收falsy语义）；Object.freeze→见Ruby freeze
- PHP：`??=` 同上；**匿名类**（备选，低-中成本）；不建议：`@`抑制符(与?.??.窗口原则冲突藏bug)/$$可变变量(getattr覆盖)/traits(多继承C3取代)
- Ruby：**freeze 冻结协议**（dict/list/实例浅冻结只读化，嵌入安全刚需=宿主交脚本只读配置，与Lua const同族可合并一轮裁定，中成本）；endless def/attr_accessor=极小件备选；不建议：block隐式yield(大语义增量)/unless·until(已排除族)/Refinements(metaclass同族)
- Scala：**match 表达式化**（现仅语句形态；表达式路线一致性成立但偏离CPython，中成本单议）；**dataclass 自动生成 `__match_args__`**（协议已有parser.h:817，case class精华零增量搭车⭐）；lazy val=thunk小件(基建已有)；🔴静态类型已裁定外部工具勿自建；implicit/persistent DS 不建议
- Lisp：**functools.singledispatch**（CLOS现代Python化身，纯脚本~0.5天搭车⭐）；🔴**`__doc__` docstring 全仓零命中=新发现 Python 本位缺口**（可复用 __annotations__ 的 Token.src_pos 源码回切基建，~1天⭐）；不建议：defmacro(需AST暴露/编译器宏系统,研究级;若eval族落地再议)/call\cc(async·生成器已覆盖)/dynamic scope/TCO已交付

**已确认被超集覆盖勿再查**：JS(?.??且??.更强/spread调用侧/**/async/gen/getter-setter)、PHP(插值/heredoc≈三引号/nowdoc≈raw/enum计划)、Ruby(插值/&./method_missing/pattern match/开放类)、Scala(s""/命名默认参/trait≈C3/dunder)。

**核查补证**（本轮 grep 实证）：`__doc__`/docstring 零命中；match=语句（NK_Match codegen:2068）；`??=`/singledispatch 零命中；map/filter 内建确无（仅 itertools.filterfalse prelude.cpp:257）；字面量 `[*a]/{**b}` 确无（parse_list_or_comp 逐元素 parse_expr 无星号分支）。

**合并计划最终形态**（三次被拒未获批；执行暂停于基线构建前，用户"先停在这里"，仓库未动）：轮A=对齐洞+`??=`+`__doc__` docstring；轮B=脚本层库+singledispatch+dataclass(自动__match_args__+json三层)+attr_accessor+json桥`__json__`；轮C=属性系统大件C①+/freeze A·B/tagged f-string(.plc v8)/match表达式(MatchError)/匿名类；轮D=async生成器路线A。

## 六、逐件裁定累计（AskUserQuestion 应答，2026-11-22）
- **方言五件全选**：①属性拦截三件套（Type标志位,读object.cpp:1066/写:1367,逃生舱=原生object.__getattribute__·__setattr__,AttributeError按?./??.窗口契约吞其余保留）②freeze（A段frozendict~1天→B段原地frozen位~2天,跨serialize/threads保真,写链序:__setattr__钩子→数据描述符__set__→frozen检查→存储）③tagged f-string（`sql"...{x}"`标识符紧贴引号,保留f/r/b/rb/br/u,fparts加tag lexer.cpp:468-594,codegen.cpp:976组装(literals,*values),**.plc v7→v8**）④match表达式化（表达式位match,case体限单表达式,**no-match抛MatchError**,statement形态不变）⑤匿名类（parse_atom认KW_CLASS,NK_Class codegen.cpp:1925本就建类到寄存器,~0.5天）
- **async生成器族采纳推荐案**：路线A值打标（见[[pyonlua-asyncgen-routeb-ayield]]）+loop.close扫尾aclose无GC hooks；产出侧关键事实：async def+yield现为**静默误编**（async_fn恒协程codegen.cpp:1206,用户值混入await通道）;async for消费侧已完备（codegen.cpp:1829）
- **C①+描述符+cached_property合并=属性系统大件**（推荐口径,~2.5-3.5天）：完整查找链一次成型（拦截→数据描述符__get__→实例字典→非数据描述符→类值→__getattr__;类访问T_TYPE路径:1100-1115同型）；__set_name__/__init_subclass__类创建期（runtime.cpp:805）；Type flags与C①共建一次pyl.h改动；分先后做则C①原生默认要重写一遍
- **dataclass↔json三层全采**（用户裁定2026-11-22）：层1=asdict/astuple+`cls(**loads(s))`（CPython对齐,零增量）；层2=自动`to_json(**kw)`/`from_json(s)`类方法（多余键忽略/缺键走默认/**嵌套dataclass字段注解递归**——注解源码串解析复用@typed先例,首版直接字段+Optional[X]/List[X]薄壳,+0.5天）；层3=**json桥`__json__`实例协议**（编码位stdlib.cpp:1046-1057,default=之前TypeError之前插一步,实例带__json__()取返回值继续编码,@dataclass默认__json__=asdict→dumps任意dataclass零样板,+0.5天方言件）；**不做loads端类型标签重建**（serialize通道领地/pickle裁撤同面,json维持无类型互换定位）；边界：bigint往返无损/datetime手工fromisoformat
- 另按推荐口径并入：OP_AYIELD留档、codegen落点注释指向路线B

## 七、三件协议级深展锚点（2026-11-22,eval族留档待裁定）
- **eval/exec/compile族**（~2-2.5天）：机器全在（pyl.h:644-647 pyl_compile/pyl_run_source_env/pyl_run_proto；import.cpp:413脚本执行期运行时编译先例=reentrancy已验证）→纯暴露；eval限单表达式包`return (expr)`；globals()经帧env（codegen.cpp:2086 __delglobal__同机制）；🔴**proto无局部名（pyl.h零命中）→locals()函数域不可能重建=硬约束**（裁定口径：返globals()务实 vs raise诚实,未定）；编译错误须异常化SyntaxError；setjmp先清err_pending；**M6裁定项未定**（默认开+宿主开关 vs 默认关——eval不削弱.plc,风险仅运行时动态源码规避审计）
- **描述符协议**：非metaclass（metaclass永久排除不冲突）；优先级链是实施微妙处
- **cached_property**：无描述符时native路线=W_CACHEDPROP（Wrapper枚举pyl.h:218三成员+1,读路径实例字典命中即返/未命中调fn写实例字典,写路径零改动=非数据语义,~0.5天）；有描述符则functools 10行附赠

**留档待裁定（勿顺手实施）**：eval族（M6取向+locals()口径）、except\*+原生ExceptionGroup、Lua系（const/goto/close/多返回值）、数值塔（complex/fractions/decimal）。

相关：[[pyonlua-lua-syntax-candidates]]、[[pyonlua-stdlib-gaps-qa]]、[[pyonlua-decorators-stdlib-qa]]、[[pyonlua-v014-initpkg]]、[[pyonlua-attr-interception-qa]]。
