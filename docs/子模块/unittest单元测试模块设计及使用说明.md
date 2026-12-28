# unittest 单元测试模块设计及使用说明

> 模块名：`unittest`（纯脚本单文件 `stdlib/unittest.pyl`，同文件末尾注册 `unittest.mock` 子模块）
> 接口基线：CPython 3.15.2 `unittest` / `unittest.mock` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/547_unittest.pyl`、`573_unittest_mock_discover.pyl`、`647_stdlib_longtail.pyl`、`703_stdlib_round6.pyl`、`773_audit_unittest_email.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[使用说明](../使用说明.md)、[子模块文档索引](README.md)

---

## 1. 定位与设计

### 1.1 分层与组成

```text
stdlib/unittest.pyl（纯脚本单文件）
  ├─ 异常/装饰器：SkipTest / _UnexpectedSuccess /
  │                skip / skipIf / skipUnless / expectedFailure
  ├─ 断言上下文：_AssertRaisesContext / _AssertWarnsContext
  ├─ 用例层：TestCase / FunctionTestCase / _FailedTest / _ErrorHolder
  ├─ 组织层：TestSuite / TestLoader / defaultTestLoader
  ├─ 结果层：TestResult / TextTestResult / TextTestRunner
  ├─ 入口：main(module, argv, verbosity, exit, failfast)
  └─ unittest.mock（ModuleType，导入时写入 sys.modules['unittest.mock']）
       ├─ Mock / MagicMock / _MockOpenHandle
       ├─ call / _Call / _CallFactory / ANY / sentinel / DEFAULT
       ├─ patch / patch.object / patch.dict / _Patch / _PatchDict
       └─ mock_open
```

- **单文件纯脚本**：`unittest` 不依赖原生模块或外置 `.pil`；导入 `difflib`、`fnmatch`、`os`、`re`、`sys`、`time`、`types`，并在需要时懒导入 `traceback`、`pprint`、`warnings`、`importlib`。
- **`unittest.mock` 是内嵌子模块**：文件末尾构造 `types.ModuleType('unittest.mock')`，写入 `Mock`/`MagicMock`/`patch`/`call`/`ANY`/`sentinel`/`mock_open`/`DEFAULT`，再执行 `sys.modules['unittest.mock'] = mock`。它不是独立文件/包；使用 `from unittest import mock` 或 `import unittest.mock as mock`（测试覆盖两种写法）。顶层 `unittest.__all__` 只列 unittest 本体符号，不含 mock 名称。
- **执行模型**：
  - `TestCase.run(result=None)` 直接按顺序执行 `setUp` → 测试方法 → `tearDown` → 清理函数，把结果写入 `TestResult`；
  - `TestSuite.run` 顺序运行测试，并对**连续的同类型 TestCase** 调用 `setUpClass`/`tearDownClass`；
  - `TestLoader` 按前缀 `test` 收集方法，支持类、模块、点分名称、`discover` 目录扫描；
  - `TextTestRunner` 把进度/摘要写到 `stream`（默认 `sys.stderr`），并用 `time.monotonic()` 计算耗时；
  - `main` 解析命令行参数，默认模块 `__main__`，`exit=True` 时通过 `sys.exit` 抛 `SystemExit`。
- **状态与线程**：模块级只有 `defaultTestLoader = TestLoader()` 这一无状态配置实例；`TestCase` 实例保存 `_testMethodName` 与 `_cleanups`；`TestResult` 保存结果列表；`Mock`/`MagicMock` 的状态挂在各自实例上；`patch` 会临时修改目标对象的属性并在退出时恢复，属于进程/VM 内全局修改，非线程安全。测试执行是同步的，无线程池/并行 runner/signal 超时。
- **部署形态**：纯脚本，位于 `build/Lib/unittest.py`（或 `.plc`）；无外置 `.pil`。embed 裁剪时保留 `unittest` 及上述依赖模块即可。

### 1.2 能力边界

- **已支持**：
  - 用例：`TestCase`、`FunctionTestCase`、`setUp`/`tearDown`、`setUpClass`/`tearDownClass`、`addCleanup`/`doCleanups`、`skipTest`、`skip`/`skipIf`/`skipUnless`、`expectedFailure`、常用 `assert*`、`assertRaises`/`assertRaisesRegex`/`assertWarns`/`assertWarnsRegex`、自定义 `failureException`；
  - 组织/结果：`TestSuite`、`TestLoader`（类/模块/名称/多名称/`discover`）、`TestResult`、`TextTestResult`、`TextTestRunner`、`main`、`defaultTestLoader`；
  - mock：`Mock`、`MagicMock`、`call`、`ANY`、`sentinel`、`DEFAULT`、`patch`、`patch.object`、`patch.dict`、`mock_open`、常用 `assert_called*`/`assert_has_calls`/`reset_mock`、`side_effect`（异常/可调用/可迭代）。
- **未实现/限制**：
  - 无 `subTest`、`IsolatedAsyncioTestCase`、signal 超时、`assertLogs`/`assertNoLogs`、`assertNotAlmostEqual`、`assertRegexpMatches` 等；无 `setUpModule`/`tearDownModule`；
  - `TestResult` 的 `(test, exc_info)` 中第三项是 `sys.exc_info()` 的**文本快照**（实测类型为 `str`），不是 CPython traceback 对象；
  - `unittest.mock` 是常用子集：无 `AsyncMock`、`PropertyMock`、`create_autospec`、`seal`、`patch.multiple`、`patch.stopall` 等；`MagicMock` 只实现常用魔术方法；
  - `Mock(spec=...)` 的 `spec` 参数接收但不做属性/签名约束；`mock_open` 仅面向文本读接口；
  - `TextTestRunner` 摘要含运行耗时（`Ran N tests in X.XXXs`），套件测试中不要逐字节比对该行；`main(exit=True)` 抛 `SystemExit`，套件内请用 `main(exit=False)` 或直接使用 `TestResult`。

---

## 2. 接口与语义

### 2.1 装饰器与异常

| 名称 | 说明 |
|---|---|
| `SkipTest(Exception)` | 跳过测试的内部控制异常；`TestCase.skipTest(reason)` 抛出 |
| `skip(reason)` | 装饰器：给对象设置 `__unittest_skip__ = True`、`__unittest_skip_why__ = reason`，返回原对象；可用于方法/函数/类 |
| `skipIf(condition, reason)` | `condition` 为真时等价 `skip(reason)`，否则恒等装饰器 |
| `skipUnless(condition, reason)` | 等价 `skipIf(not condition, reason)` |
| `expectedFailure(func)` | 给函数/方法设置 `__unittest_expecting_failure__ = True` 并返回原对象 |
| `_UnexpectedSuccess` | 内部异常类型（未导出） |

- 跳过判定在 `TestCase.run` 中检查实例、类、绑定方法、原始类方法上的 `__unittest_skip__`；原因依次取实例/类/原始方法的 `__unittest_skip_why__`。
- `expectedFailure` 只在 `TestCase.run` 检查原始方法/绑定方法；类级别 `@expectedFailure` 不生效（类级别 `@skip` 生效）。

### 2.2 `TestCase`

```python
class TestCase:
    failureException = AssertionError
    longMessage = True
    maxDiff = 80 * 8

    def __init__(self, methodName='runTest')
```

| 成员 | 说明 |
|---|---|
| `setUp()` / `tearDown()` | 默认空实现；子类覆盖 |
| `addCleanup(function, *args, **kwargs)` | 追加清理项，后进先出执行；返回 `None` |
| `doCleanups()` | 手动执行全部清理项（`result=None`）；清理函数异常被静默吞掉，不中断后续清理 |
| `skipTest(reason)` | 抛 `SkipTest(reason)` |
| `id()` / `__str__()` | `'<ClassName>.<methodName>'` |
| `__repr__()` | `'<ClassName testMethod=<methodName>>'` |
| `run(result=None)` | 执行用例并把结果写入 `result`（为 `None` 时新建 `TestResult`），返回 `result` |
| `__call__(result=None)` | 等价 `run(result)` |
| `countTestCases()` | 返回 `1` |
| `fail(msg=None)` | 抛 `failureException(msg)` |

#### `run` 生命周期

1. `result.startTest(self)`：`testsRun += 1`。
2. 跳过检查：若实例/类/绑定方法/原始方法带 `__unittest_skip__`，`result.addSkip(self, reason)`、`stopTest` 后返回；不执行 `setUp`/`tearDown`/cleanup。
3. 记录 `expecting_failure`（原始/绑定方法的 `__unittest_expecting_failure__`）。
4. `setUp()`：
   - 抛 `SkipTest` → `addSkip`，返回（不执行 `tearDown`；已登记的 cleanup 仍执行，`stopTest` 仍调用）；
   - 抛 `failureException` → `addFailure`（即使带 `expectedFailure` 也不改判 expectedFailure）；
   - 抛其他 `Exception` → `addError`；
   - 上述提前返回仍会进入 `finally`：`setup_ok` 为假时不调 `tearDown`，但会执行 `_run_cleanups(result)` 与 `stopTest`。
5. 调用测试方法：
   - `SkipTest` → `addSkip`；
   - `failureException` → `expecting_failure` 时 `addExpectedFailure`，否则 `addFailure`；
   - 其他 `Exception` → `addError`；
   - 正常返回且 `expecting_failure` → `addUnexpectedSuccess`。
6. `finally`：若 `setUp` 成功，调用 `tearDown()`（任何 `Exception` 记为 `addError`，不记为 failure）；随后 `_run_cleanups(result)`（倒序执行所有 cleanup；单个抛 `Exception` 记 `addError` 并继续执行剩余项）；最后 `stopTest(self)`。

- 清理函数只捕获 `Exception`；`KeyboardInterrupt`/`SystemExit` 等 `BaseException` 不捕获。
- 手动 `doCleanups()` 使用 `result=None`，cleanup 的 `Exception` 被吞掉；自动 `run` 中则逐条记入 `result.errors`。
- `setUp` 失败/跳过时已登记的 cleanup 会运行，`tearDown` 不运行；正常用例的 cleanup 在 `tearDown` 之后运行。

#### 常用断言

| 断言 | 语义 |
|---|---|
| `assertTrue(expr, msg=None)` / `assertFalse(expr, msg=None)` | 真/假判断 |
| `assertEqual(first, second, msg=None)` | `first == second`；两个 `str` 不相等时附加 `difflib.ndiff` 行差异；`assertNotEqual` 相反 |
| `assertIs(expr1, expr2)` / `assertIsNot` | 身份比较 |
| `assertIsNone(obj)` / `assertIsNotNone` | `None` 判断 |
| `assertIn(member, container)` / `assertNotIn` | 成员判断 |
| `assertIsInstance(obj, cls)` / `assertNotIsInstance` | 类型判断 |
| `assertAlmostEqual(first, second, places=7, msg=None, delta=None)` | 给 `delta` 时 `abs(a-b) <= delta`；否则 `round(abs(a-b), places) == 0` |
| `assertGreater` / `assertGreaterEqual` / `assertLess` / `assertLessEqual` | 大小比较 |
| `assertRaises(excClass, callableObj=None, *args, **kwargs)` | 无 callable 时返回上下文管理器（`.exception` 保存异常）；有 callable 时执行并返回上下文；未抛目标异常抛 `AssertionError` |
| `assertRaisesRegex(expected_exception, expected_regex, callableObj=None, *args, **kwargs)` | 同上，并校验异常消息匹配正则；`assertRaisesRegexp` 为别名 |
| `assertRegex(text, expected_regex)` / `assertNotRegex` | 正则搜索/不匹配；字符串正则自动 `re.compile` |
| `assertWarns(expected_warning, callableObj=None, *args, **kwargs)` / `assertWarnsRegex` | 用 `warnings.catch_warnings(record=True)` + `simplefilter('always')` 捕获警告；上下文 `.warning` 保存匹配项；未触发抛 `AssertionError` |
| `assertCountEqual(first, second)` | 忽略顺序比较元素多重集（O(n²) 配对） |
| `assertSetEqual(set1, set2)` | `set(set1) == set(set2)` |
| `assertListEqual` / `assertTupleEqual` / `assertSequenceEqual` | 序列比较；List/Tuple 版本额外检查类型；`assertSequenceEqual(seq1, seq2, msg=None, seq_type=None)` 可显式指定类型 |
| `assertMultiLineEqual(first, second)` | 直接委托 `assertEqual`（无额外 diff 截断） |
| `assertDictEqual(d1, d2)` | 字典相等比较 |
| `assertIsSubclass(cls, class_or_tuple)` / `assertNotIsSubclass` | 子类关系判断 |

- 消息格式：`msg is None` 时用标准消息；否则 `'<标准消息> : <msg>'`。
- `longMessage` 与 `maxDiff` 作为类属性存在，但当前实现未在 `_formatMessage`/diff 中实际使用（始终附加 `msg`，不按 `maxDiff` 截断）。
- 未提供 `assertNotAlmostEqual`、`assertLogs`/`assertNoLogs`、`assertRegexpMatches`、`assertItemsEqual` 等；`assertWarns` 只检查 `warnings` 记录，不提供日志捕获。

### 2.3 `FunctionTestCase`、`TestSuite` 与类级 fixture

- `FunctionTestCase(testFunc, setUp=None, tearDown=None, description=None)`：继承 `TestCase`，`runTest()` 调用 `testFunc`；`setUp`/`tearDown` 调用传入的函数；`description` 仅保存不使用，`id()` 为 `FunctionTestCase.runTest`。
- `TestSuite(tests=())`：
  - `addTest(test)` 要求 `callable(test)`，否则 `TypeError`；`addTests(tests)` 拒绝字符串（`TypeError`），逐项 `addTest`；支持 `len`/迭代/`repr`/`countTestCases`。
  - `run(result=None)` 顺序执行 `test(result)`；遇到 `result.shouldStop` 停止；对连续的同类型 `TestCase` 实例调用类级 fixture：
    - 进入新类时先调用上一个类的 `tearDownClass`（若未 setup 失败），再调用新类 `setUpClass`；
    - `setUpClass` 抛 `Exception` → `result.addError(_ErrorHolder('setUpClass (Cls)'), exc_info)`，该类所有用例被跳过（不执行），且不调用该类的 `tearDownClass`；
    - `tearDownClass` 抛 `Exception` → `result.addError(_ErrorHolder('tearDownClass (Cls)'), exc_info)`；
    - 不提供 `setUpModule`/`tearDownModule`；
    - 嵌套 `TestSuite` 作为 callable 直接调用，由内层 suite 处理自己的类级 fixture。
  - `__call__(result=None)` 等价 `run`。

### 2.4 结果、Runner 与 `main`

| 接口 | 说明 |
|---|---|
| `TestResult()` | 属性：`failures`（`[(test, exc_info)]`）、`errors`（同型）、`skipped`（`[(test, reason)]`）、`expectedFailures`（`[(test, exc_info)]`）、`unexpectedSuccesses`（`[test]`）、`testsRun`、`shouldStop`、`failfast` |
| `TestResult` 方法 | `startTest`（`testsRun += 1`）、`stopTest`、`addSuccess`、`addFailure`、`addError`、`addSkip`、`addExpectedFailure`、`addUnexpectedSuccess`、`stop()`、`wasSuccessful()` |
| `wasSuccessful()` | 仅当 `failures`、`errors`、`unexpectedSuccesses` 均为空时返回 `True`；`skipped`/`expectedFailures` 不影响成功 |
| `failfast` | 为真时 `addFailure`/`addError`/`addUnexpectedSuccess` 调用 `stop()` 置 `shouldStop=True`，suite 停止后续用例 |
| `TextTestResult(stream=None, descriptions=True, verbosity=1)` | 继承 `TestResult`；`stream` 默认 `sys.stderr`；`descriptions` 当前未使用；`addSuccess`：`verbosity>1` 输出 `str(test) + ' ... ok\n'`，`verbosity>0` 输出 `.`；`addFailure`/`addError`/`addSkip` 分别输出 `F`/`E`/`s`；`printErrors()` 输出 ERROR/FAIL 详情及 `UNEXPECTED SUCCESS` 行 |
| `TextTestRunner(stream=None, descriptions=True, verbosity=1, failfast=False, buffer=False)` | `stream` 默认 `sys.stderr`；`buffer` 仅收参不生效；`run(test)` 创建 `TextTestResult`，设置 `failfast`，用 `time.monotonic()` 计时，运行后 `printErrors()`，输出 70 个 `-`、`Ran N test(s) in X.XXXs\n\n`，成功写 `OK\n`，失败写 `FAILED (failures=..., errors=..., skipped=..., expected failures=..., unexpected successes=...)`（只列非零项）；返回结果对象 |
| `main(module=None, argv=None, verbosity=1, exit=True, failfast=False)` | `module` 默认 `__main__`；`argv` 默认 `sys.argv[1:]` 或 `[]`；显式传入 `argv` 时**丢弃 `argv[0]`**（按程序名处理）；支持 `-v/--verbose`（verbosity=2）、`-q/--quiet`（0）、`-f/--failfast`、`-k NAME`（把下一个参数作为测试名，不是子串过滤）、位置测试名；未知 `-` 选项忽略；无名称时 `loadTestsFromModule(module)`，有名称时 `loadTestsFromNames(names, module)`；`exit=True` 时 `sys.exit(0 if result.wasSuccessful() else 1)` 抛 `SystemExit`，否则返回结果 |

- `TestResult` 的 `exc_info` 来自 `sys.exc_info()`，但本仓第三项是**文本快照字符串**（实测 `type(err[2]).__name__ == 'str'`），不是 traceback 对象；`TextTestResult._print_list` 通过 `traceback.format_exception(err[0], err[1], err[2])` 输出，使用方不要假定第三项是 traceback。
- `TextTestResult` 没有为 `addExpectedFailure`/`addUnexpectedSuccess` 输出进度符号；unexpected success 在 `printErrors()` 中以 `UNEXPECTED SUCCESS: <test>` 行显示；`skipped`/expected failures 不在错误详情中展开。
- `TextTestRunner` 摘要含实际耗时，回归测试/文档示例不要比对时间数字；`TextTestRunner.run` 的结果对象可通过 `result.failures` 等检查。

### 2.5 `TestLoader`

| 接口 | 说明 |
|---|---|
| `testMethodPrefix = 'test'`；`suiteClass = TestSuite` | 可覆盖类属性 |
| `getTestCaseNames(testCaseClass)` | 取 `dir(testCaseClass)` 中名称以 `test` 开头且可调用的属性，排序返回 |
| `loadTestsFromTestCase(testCaseClass)` | 为每个测试方法构造 `testCaseClass(name)` 并返回 suite |
| `loadTestsFromModule(module)` | 遍历 `dir(module)`，收集 `isinstance(obj, type) and issubclass(obj, TestCase) and obj is not TestCase` 的类，返回包含各子 suite 的 suite（会包含模块中导入的 TestCase 子类） |
| `loadTestsFromName(name, module=None)` | `module` 默认 `sys.modules['__main__']`；按点分路径解析：属性/模块导入/子模块导入；空名称抛 `ValueError('empty test name')`；模块 → `loadTestsFromModule`；TestCase 类 + 方法名 → 单方法 suite；TestCase 类无剩余部分 → `loadTestsFromTestCase`；可调用对象 → 单元素 suite；无法解析抛 `TypeError('cannot load ...')` |
| `loadTestsFromNames(names, module=None)` | 对每个名称调用 `loadTestsFromName`，返回包含各子 suite 的 suite |
| `discover(start_dir, pattern='test*.py', top_level_dir=None)` | `top_level_dir` 默认 `start_dir`；若 `top_level_dir` 不在 `sys.path` 则插入 `sys.path[0]`；用 `os.walk` 扫描 `start_dir`；默认 `pattern='test*.py'` 同时匹配 `.pyl`（pattern 以 `.py` 结尾时额外匹配 `pattern + 'l'`）；按相对 `top_level_dir` 的路径生成模块名（去掉 `.py`/`.pyl`、去掉 `.__init__`）；导入成功则 `loadTestsFromModule`，导入异常则加入 `_FailedTest(modname, sys.exc_info())`（运行时记为一条 ERROR，不中止发现）；返回 suite |
| `defaultTestLoader` | 默认 `TestLoader()` 实例 |

- `discover` 的 `sys.path` 插入会保留到调用结束后；建议使用临时目录或明确 `top_level_dir`。
- `discover` 按文件 `sorted(filenames)` 顺序遍历目录，但 `os.walk` 的子目录顺序由文件系统决定；测试顺序在跨平台/目录布局变化时不应依赖。
- `loadTestsFromModule` 不要求类定义在模块自身，会收集导入到模块命名空间的 TestCase 子类。
- `_FailedTest` 是 `TestCase` 子类，`id()` 为模块名，`run()` 直接 `addError`；`_ErrorHolder` 用于 `setUpClass`/`tearDownClass` 错误条目。

### 2.6 `unittest.mock`

#### 模块导出

`unittest.mock` 暴露：`Mock`、`MagicMock`、`patch`、`call`、`ANY`、`sentinel`、`mock_open`、`DEFAULT`；`patch.object`、`patch.dict` 为 `patch` 的属性。无 `AsyncMock`、`PropertyMock`、`create_autospec`、`patch.multiple`、`patch.stopall`。

#### `Mock` 与 `MagicMock`

```python
class Mock:
    def __init__(self, spec=None, return_value=_DEFAULT, side_effect=None, **kwargs)
```

| 行为 | 说明 |
|---|---|
| 初始化 | `spec` 接收但忽略；`kwargs` 逐项 `setattr(self, k, v)`；初始化 `called=False`、`call_count=0`、`call_args=None`、`call_args_list=[]`、`method_calls=[]`、`mock_calls=[]` |
| 子属性 | `__getattr__` 访问未知属性时创建并缓存 `type(self)()`（`MagicMock` 的子对象仍是 `MagicMock`），记录 `_mock_name`/`_mock_parent`；`_mock_*`、`called` 等内部名抛 `AttributeError`；任何以 `assert` 开头的未知属性直接 `AttributeError`（不会静默变成子 Mock） |
| `return_value` | 属性；未显式设置时惰性创建 `type(self)()`；setter 直接替换 |
| `side_effect` | 属性；setter 会重置迭代器状态；构造参数直接赋值（首次调用时惰性创建迭代器） |
| `__call__` | 记录 `called=True`、`call_count += 1`、`call_args = _Call('', args, kwargs)`、`call_args_list.append`、`mock_calls.append`；作为子 Mock 调用时同时向父级 `method_calls` 与逐级 `mock_calls` 追加路径调用（根可见 `call.foo(...)`、`call.foo.bar(...)` 形状）；随后按 `side_effect` 决定抛异常/返回值，否则返回 `self.return_value` |
| `side_effect` 语义 | 异常实例：直接抛出；异常类：`raise se(*args, **kwargs)`；可调用对象：调用后若返回非 `DEFAULT` 则返回该值，否则落回 `return_value`；可迭代对象：每次 `next(it)`，非 `DEFAULT` 则返回，迭代耗尽时 `StopIteration` 传播；重新赋值 `side_effect` 或源对象变化会重建迭代器 |
| 断言 | `assert_called()`、`assert_not_called()`、`assert_called_once()`、`assert_called_with(*args, **kwargs)`、`assert_called_once_with(*args, **kwargs)`、`assert_has_calls(calls, any_order=False)`、`assert_any_call(*args, **kwargs)`；失败抛 `AssertionError` |
| `assert_has_calls` | 按 `mock_calls`（含子调用路径）做有序子序列匹配；`any_order=True` 时逐项检查成员存在 |
| `assert_any_call` | 只检查直接调用记录 `call_args_list` |
| `reset_mock(visited=None)` | 清零 `called`/`call_count`/`call_args`、清空 `call_args_list`/`method_calls`/`mock_calls`，并递归重置所有子 Mock；不重置 `return_value`/`side_effect` |
| `__repr__` | `'<Mock id=...>'` |

- `MagicMock` 继承 `Mock`，额外提供常用魔术方法：
  - `__len__() -> 0`、`__iter__() -> iter([])`、`__contains__ -> False`、`__bool__ -> True`；
  - `__getitem__(key)` 每次返回新的 `MagicMock()`；`__setitem__` 无操作返回 `None`；
  - `__enter__()` 返回**新的** `MagicMock()`（不是 `self`）；`__exit__()` 返回 `False`；
  - `__str__`/`__repr__` 为 `'<MagicMock id=...>'`。
  - 未实现算术、比较、哈希、`__int__` 等其余魔术方法；需要时请显式设置或使用普通类。

#### `call`、`ANY`、`sentinel`

- `call(*args, **kwargs)` 返回 `_Call('', args, kwargs)`；`call.foo(*args, **kwargs)` 返回 `_Call('foo', args, kwargs)`（仅支持一级属性；`call.foo.bar` 不可用）。`_Call` 的相等比较检查 `name`、`args` 元组、`kwargs` 字典；`repr` 形如 `call(1, a=2)` / `call.foo(1)`。
- `ANY`：单例 `_Any`，与任意对象相等（`==` 返回 `True`，`!=` 返回 `False`），`repr` 为 `'ANY'`。
- `sentinel`：`_Sentinel('sentinel')`，属性访问返回链式 `_Sentinel`（如 `sentinel.x`），`repr` 为点分名称。
- `DEFAULT`：内部哨兵 `_DEFAULT`，`mock.DEFAULT` 暴露同一对象；`side_effect` 可返回它表示落回 `return_value`；`patch(..., new=mock.DEFAULT)` 等同于省略 `new`。

#### `patch` / `patch.object` / `patch.dict`

```python
patch(target, new=DEFAULT, **kwargs) -> _Patch
patch.object(obj, attribute, new=DEFAULT, **kwargs) -> _Patch
patch.dict(mapping, values=None, clear=False) -> _PatchDict
```

| 接口 | 说明 |
|---|---|
| `patch(target, ...)` | `target` 为点分路径（至少两段，否则 `ValueError`）；`_resolve` 尝试最长可导入模块前缀，再逐级 `getattr`；`new` 省略时创建 `MagicMock(**kwargs)`；`create` 从 `kwargs` 弹出（不传给 `MagicMock`） |
| `patch.object(obj, attribute, ...)` | 直接对给定对象属性打补丁；`create=True` 时属性不存在也允许创建，退出时删除；否则缺失抛 `AttributeError` |
| `_Patch` 上下文/装饰器 | `__enter__` 保存原值（`create=True` 用 `getattr(..., _DEFAULT)`）、写入临时对象并返回它；`__exit__` 恢复原值或删除新建属性，返回 `False`（不吞异常）；支持 `start()`/`stop()` 与 `@patch(...)` 装饰器（wrapper 内 `with self`） |
| `patch.dict(mapping, values=None, clear=False)` | 进入时保存 `dict(mapping)`；`clear=True` 先清空；再 `update(values)`；返回 `mapping`；退出时清空并恢复保存的副本；支持 `start()`/`stop()` 与装饰器 |
| 限制 | 无 `patch.multiple`/`patch.stopall`；装饰器 wrapper 不复制被装饰函数元数据；同一个 `_Patch`/`_PatchDict` 实例不应并发/重入使用；修改是进程/VM 内全局属性，非线程安全 |

#### `mock_open`

```python
mock_open(read_data='') -> MagicMock
```

- 返回一个 `MagicMock`，其 `return_value` 是一个 `_MockOpenHandle(MagicMock)`；`mo()` 返回该句柄，多次调用返回同一句柄，共享同一读状态。
- 句柄提供：
  - `read(size=-1)`：`size < 0` 或 `None` 读完剩余；否则消费 `size` 字符；
  - `readline(size=-1)`：按 `\n` 切行，`size` 限制返回长度并将余下部分放回状态；
  - `readlines(hint=-1)`：逐行读取，累计长度达到 `hint` 时停止；
  - `__enter__()` 返回句柄自身，`__exit__` 返回 `False`；`__iter__` 返回自身，`__next__` 逐行直到 EOF 抛 `StopIteration`。
- `read_data` 按字符串处理（内部用 `''` 和 `find('\n')`）；不模拟写、seek、编码、二进制字节流等接口。

---

## 3. 使用示例

### 3.1 `TestCase`、`TestSuite`、`TestLoader` 与 `TestResult`

```python
import unittest


class Demo(unittest.TestCase):
    events = []

    @classmethod
    def setUpClass(cls):
        cls.events = ['setupclass']

    @classmethod
    def tearDownClass(cls):
        cls.events.append('teardownclass')

    def setUp(self):
        self.x = 1

    def test_ok(self):
        self.assertEqual(self.x, 1)
        self.assertIn(2, [1, 2])
        self.assertRaises(ZeroDivisionError, lambda: 1 // 0)

    def test_fail(self):
        self.assertEqual(1, 2)

    def test_err(self):
        raise ValueError('boom')

    @unittest.skip('nope')
    def test_skip(self):
        pass

    @unittest.expectedFailure
    def test_xfail(self):
        self.assertEqual(1, 2)

    @unittest.expectedFailure
    def test_xpass(self):
        pass


suite = unittest.TestLoader().loadTestsFromTestCase(Demo)
res = unittest.TestResult()
suite.run(res)
print(res.testsRun, len(res.failures), len(res.errors), len(res.skipped),
      len(res.expectedFailures), len(res.unexpectedSuccesses))
print(res.wasSuccessful())
print([t._testMethodName for t, e in res.failures])
print([t._testMethodName for t, e in res.errors])
print(Demo.events)
```

实测输出：

```text
6 1 1 1 1 1
False
['test_fail']
['test_err']
['setupclass', 'teardownclass']
```

- `test_fail` 记 failure、`test_err` 记 error、`test_skip` 记 skipped、`test_xfail` 记 expectedFailure、`test_xpass` 记 unexpectedSuccess；`wasSuccessful()` 因 failure/error/unexpectedSuccess 为 `False`。
- `setUpClass`/`tearDownClass` 在 suite 运行前后各执行一次。

### 3.2 断言、清理函数与 `FunctionTestCase`

```python
import unittest

tc = unittest.TestCase('runTest')
tc.assertEqual(1, 1)
tc.assertIn(2, [1, 2])
tc.assertRegex('abc123', '[0-9]+')
tc.assertAlmostEqual(1.0, 1.05, delta=0.1)
with tc.assertRaises(KeyError) as cm:
    raise KeyError('k')
print(type(cm.exception).__name__)


class C(unittest.TestCase):
    def test_a(self):
        self.addCleanup(lambda: print('cleanup1'))
        self.addCleanup(lambda: print('cleanup2'))
        print('body')


C('test_a').run(unittest.TestResult())


def bare():
    assert 1 + 1 == 2


r = unittest.TestResult()
unittest.FunctionTestCase(bare).run(r)
print(r.testsRun, r.wasSuccessful())
```

实测输出：

```text
KeyError
body
cleanup2
cleanup1
1 True
```

- `assertRaises` 上下文在成功后把异常保存到 `cm.exception`；`addCleanup` 后进先出，`body` 后先执行 `cleanup2` 再 `cleanup1`。
- `FunctionTestCase` 可直接包装普通函数并记入 `TestResult`。

### 3.3 `unittest.mock`：`Mock`、`MagicMock`、`patch`、`mock_open`

```python
import os
import unittest
from unittest import mock

m = mock.Mock(return_value=3)
print(m(), m.called, m.call_count)
m.assert_called_once_with()
m(1, a=2)
print(m.call_count, m.call_args_list == [mock.call(), mock.call(1, a=2)])
m.reset_mock()
print(m.called, m.call_count)

child = mock.Mock()
child.foo.return_value = 7
print(child.foo(), child.foo.call_count, child.mock_calls)

mg = mock.MagicMock()
print(len(mg), list(mg), bool(mg), mg.__enter__() is mg,
      isinstance(mg.foo, mock.MagicMock))
print(mock.ANY == 1, repr(mock.sentinel.x), repr(mock.call.foo(1, a=2)))

with mock.patch('os.getcwd', return_value='/x'):
    print(os.getcwd())

d = {'a': 1}
with mock.patch.dict(d, {'b': 2}):
    print(d)
print(d)

mo = mock.mock_open(read_data='a\nb\nc')
with mo() as fh:
    print(fh.readlines())
mo2 = mock.mock_open(read_data='x\ny')
with mo2() as fh:
    print(list(fh))
```

实测输出：

```text
3 True 1
2 True
False 0
7 1 [call.foo()]
0 [] True False True
True sentinel.x call.foo(1, a=2)
/x
{'a': 1, 'b': 2}
{'a': 1}
['a\n', 'b\n', 'c']
['x\n', 'y']
```

- `Mock(return_value=3)` 调用返回 3；`call_args_list` 与 `mock.call(...)` 相等；`reset_mock` 清零直接调用记录。
- 子 Mock 调用记录为 `call.foo()`；`MagicMock` 的 `len/iter/bool/enter` 按实现返回（`__enter__` 返回新的 MagicMock，故 `is mg` 为 `False`）。
- `patch` 在退出后恢复原函数；`patch.dict` 在退出后恢复原字典；`mock_open` 支持 `readlines` 和迭代。

### 3.4 `side_effect` 与 `patch.object(create=True)`

```python
from unittest import mock

se = mock.Mock(side_effect=[1, 2])
print(se(), se())

se2 = mock.Mock(side_effect=ValueError('x'))
try:
    se2()
except ValueError as e:
    print(str(e))


class O:
    a = 1


with mock.patch.object(O, 'missing', 2, create=True):
    print(O.missing)
print(hasattr(O, 'missing'))
```

实测输出：

```text
1 2
x
2
False
```

- `side_effect` 列表按顺序返回值；异常实例直接抛出；`patch.object(..., create=True)` 可临时创建不存在的属性，退出时删除。

---

## 4. 构建、部署与测试

- **无需编译**：`unittest` 为纯脚本，`unittest.mock` 同文件内注册，无 `.pil` 依赖。
- **embed 裁剪**：保留 `unittest` 脚本及 `difflib`/`fnmatch`/`os`/`re`/`sys`/`time`/`types` 等依赖；按需保留 `traceback`/`pprint`/`warnings`/`importlib`。
- **回归测试**：

```bat
build\pylua.exe tests\suite\547_unittest.pyl
build\pylua.exe tests\suite\573_unittest_mock_discover.pyl
build\pylua.exe tests\suite\647_stdlib_longtail.pyl
build\pylua.exe tests\suite\703_stdlib_round6.pyl
build\pylua.exe tests\suite\773_audit_unittest_email.pyl
```

  覆盖：TestCase/Suite/Loader/Result/asserts/skip/expectedFailure、cleanup 顺序与异常、`failureException` 自定义、setUp 失败分类、`setUpClass`/`tearDownClass` 顺序、failfast、unexpectedSuccess、discover（含导入失败 ERROR 条目）、`loadTestsFromName`、`main(exit=False)`、Mock/MagicMock/patch/patch.object/patch.dict/mock_open、未知 `assert*` 守卫、`patch.object(create=True)`、`mock_open` 迭代/行读取等。

---

## 5. 已知偏差与使用限制

1. **纯脚本子集**：无 `subTest`、`IsolatedAsyncioTestCase`、signal 超时、`setUpModule`/`tearDownModule`、`assertLogs`/`assertNoLogs`、`assertNotAlmostEqual`、`assertRegexpMatches` 等；不要移植依赖这些接口的 CPython 测试。
2. **`TestResult` 的 `exc_info` 非 traceback**：`(test, exc_info)` 中 `exc_info` 是 `sys.exc_info()`，第三项在本仓为文本快照字符串（实测 `str`）；`TextTestResult` 用 `traceback.format_exception` 处理。自定义 Result 不要对 `err[2]` 调用 traceback 对象方法。
3. **断言细节**：`assertEqual` 仅对两个 `str` 生成 `difflib.ndiff` 行差异；`assertMultiLineEqual` 直接委托 `assertEqual`；`assertSequenceEqual` 仅比较 `list(seq1) == list(seq2)`（`seq_type` 只做类型检查）；`assertCountEqual` 为 O(n²) 配对；`longMessage`/`maxDiff` 属性未实际参与行为；`assertAlmostEqual` 传 `delta` 时忽略 `places`，失败消息仍用 places 文案；`assertWarns` 依赖 `warnings.catch_warnings(record=True)` 且 `simplefilter('always')`，不捕获日志。
4. **`setUp`/`tearDown`/cleanup 语义**：`setUp` 抛 `failureException` 记 failure（即使 `@expectedFailure` 也不改判）；其他 `Exception` 记 error；`setUp` 失败/跳过时不调 `tearDown`，但已登记 cleanup 仍执行；`tearDown` 的 `Exception` 记 error（不记 failure）；cleanup 倒序执行，自动运行时异常记入 `result.errors` 并继续，手动 `doCleanups()` 时异常被吞；cleanup 只捕获 `Exception`；`skip` 在 `setUp` 前命中时不执行任何 fixture/cleanup。
5. **类级 fixture**：`TestSuite` 只对连续的同类型 `TestCase` 调用 `setUpClass`/`tearDownClass`；`setUpClass` 失败后该类用例全部跳过且不调 `tearDownClass`；`tearDownClass` 异常记 error；嵌套 suite 自己处理类级 fixture；不提供 module 级 fixture；`@expectedFailure` 只检查方法级，类级不生效（类级 `@skip` 生效）。
6. **`TextTestRunner`/`TextTestResult`**：`TextTestResult` 不覆盖 expectedFailure/unexpectedSuccess 的进度符号，unexpected success 在 `printErrors()` 中输出 `UNEXPECTED SUCCESS: ...`；`skipped`/expected failures 不展开详情；`descriptions`、`buffer` 参数仅接收不生效；摘要含实际耗时 `Ran ... in X.XXXs`，套件测试不要逐字节比对；`TextTestRunner` 默认写 `sys.stderr`，需要捕获时传入 `stream`（如 `io.StringIO()`）。
7. **`main` 参数解析**：`argv` 显式传入时丢弃 `argv[0]`（按程序名）；默认用 `sys.argv[1:]`；支持 `-v/--verbose`、`-q/--quiet`、`-f/--failfast`、`-k NAME`（NAME 直接作为测试名，不是 CPython 的子串过滤）、位置名称；未知 `-` 选项忽略；无 `-c`/`--locals` 等；`exit=True` 抛 `SystemExit`（顶层按 code 退出），套件内用 `main(exit=False)` 或 `TestResult`。
8. **`TestLoader`/`discover`**：`loadTestsFromModule` 会收集模块命名空间中导入的 TestCase 子类；`loadTestsFromName` 按点分路径解析模块/类/方法/可调用对象，空名称 `ValueError`，失败 `TypeError`；`loadTestsFromNames` 返回嵌套 suite；`discover` 默认 `test*.py` 同时匹配 `.pyl`，会把 `top_level_dir` 插入 `sys.path`（持续到调用后），导入失败生成 `_FailedTest` ERROR 条目而非中止，目录遍历顺序不保证跨平台稳定；无 `testNamePatterns`。
9. **Mock 限制**：`spec` 参数忽略，不校验属性/签名；`kwargs` 直接 `setattr`；未知属性自动创建子 Mock；未知 `assert*` 属性直接 `AttributeError`（unsafe guard）；`call` 工厂只支持一级 `call.foo(...)`；`ANY` 只做相等比较；`reset_mock` 不重置 `return_value`/`side_effect`；`side_effect` 可迭代耗尽时 `StopIteration` 直接传播，重设 setter 才会重置迭代器；`assert_has_calls` 基于 `mock_calls`（含子路径），`assert_any_call` 只看直接调用；子调用路径传播记录在根 `mock_calls` 中。
10. **MagicMock 限制**：只实现 `len/iter/contains/bool/getitem/setitem/enter/exit/str/repr` 等常用魔术方法；`__enter__` 返回**新的** `MagicMock` 而非 `self`；`__getitem__` 每次返回新 `MagicMock`；`__iter__` 恒空；`__setitem__` 无操作；不支持算术/比较/哈希/数值转换等其余魔术方法；子 Mock 和默认 `return_value` 与父同型（`MagicMock`）。
11. **patch 限制**：`patch` 目标必须是点分路径（至少两段），按最长可导入模块前缀解析；缺失属性默认 `AttributeError`，仅 `create=True` 可创建并在退出时删除；`new` 省略时用 `MagicMock(**kwargs)`；`patch.dict` 用 `dict(mapping)` 快照恢复（要求 mapping 支持 `dict()`/`clear`/`update`）；无 `patch.multiple`/`patch.stopall`；装饰器 wrapper 不保留函数元数据；同一个 patch 实例不可重入/并发；属性修改为 VM 内全局状态，非线程安全。
12. **mock_open 限制**：`read_data` 按字符串处理，仅支持 `read`/`readline`/`readlines`/迭代/上下文管理；不支持写入、`seek`、编码、二进制字节流、文件描述符等；`mo()` 每次返回同一句柄且共享读状态；`read_data` 非字符串（如 bytes）时内部字符串操作可能报错。
13. **`unittest.mock` 导入形态**：`unittest.mock` 是在导入 `unittest` 时创建并写入 `sys.modules` 的 `ModuleType`，不是独立包文件；请使用 `from unittest import mock` 或 `import unittest.mock as mock`；顶层 `unittest.__all__` 不包含 mock 名称；`unittest.mock` 自身无 `__all__`。
14. **并发与隔离**：测试执行是同步单线程；无并行 runner、无 signal 超时/中断、无进程隔离；`patch` 会临时改全局属性，`Mock`/`MagicMock` 状态挂在实例上；同一 VM 内并发使用 `patch`/runner 需自行同步。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [使用说明](../使用说明.md)
- [子模块文档索引](README.md)
