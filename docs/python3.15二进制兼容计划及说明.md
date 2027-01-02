# Python 3.15 二进制兼容计划及说明

> 状态：基础版本已实现并通过宿主冒烟验证（2027-01-02）
> 范围：场景 B —— 外部原生组件通过 CPython C API 驱动内嵌 PyLua 执行 Python 脚本
> 产物：仅二进制库（`libpython3.15.so.1.0` / `python315.dll`），不交付头文件与导入库

---

## 结论

先下结论：做个玩具还行，实际可以从python直接拷贝库文件过来使用。

## 1. 背景与目标

PyOnLua/PyLua 以 Lua 风格寄存器虚拟机承载精简 Python 3 语义。本兼容层的目标是在**不修改 PyLua 内核**的前提下，提供一个与 CPython 3.15 二进制 ABI 基本兼容的共享库，让已按 CPython 3.15 头文件/导入库编译好的外部宿主程序（嵌入器）在运行期直接加载本库，通过 `Py_Initialize`、`PyRun_*`、`PyImport_*`、`PyObject_*` 等 C API 驱动内嵌 PyLua 执行 Python 脚本。

### 1.1 范围

**做（场景 B）：**
- 外部 C/C++ 宿主链接或动态加载本库，初始化内嵌解释器；
- 执行源码字符串/文件，求值表达式；
- 导入 PyLua 标准库模块并调用其函数/访问属性；
- 宿主通过 C API 注册内置模块与 C 函数（`PyImport_AppendInittab` + `PyModule_Create2` + `PyMethodDef`），供脚本 `import` 调用；
- 常用对象构造/转换/属性/下标/调用/迭代 API、参数解析与返回值构造、异常双向转换、基础引用计数；
- 基础线程/GIL 兼容接口（可重入锁语义，不承诺真并行）。

**不做（场景 A）：**
- 不在 `pylua` 的 `import` 链中探测或加载磁盘上的 CPython 扩展二进制（`.pyd`、`.cpython-315-*.so`）；
- 不修改 `src/runtime/import.cpp`；
- 不实现 CPython 字节码（`.pyc`）、完整 C API、私有 `_Py*` 行为、子解释器、自由线程 GIL 语义。

### 1.2 交付边界

| 平台 | 交付产物 | 说明 |
|---|---|---|
| Linux | `libpython3.15.so.1.0`、`libpython3.15.so` | SONAME 与官方 CPython 3.15.3 一致；可直接替换加载 |
| Windows | `python315.dll`（必要时 `python3.dll`） | 仅 DLL，不生成/分发 `.lib` |

不交付：
- `Python.h` 及任何对外头文件；
- `.lib` / `.a` 导入库、pkg-config、CMake 包、源码 SDK。

实现代码全部位于 `src/capi/`，内部 ABI 镜像头仅作构建输入，不进入交付目录。

### 1.3 未支持功能策略

- 导出官方 CPython 3.15 基线中的全部符号名（函数与数据符号），保证既有宿主导入表可解析；
- 未实现符号采用占位返回（桩）：
  - `void` → 无操作；
  - `int` 状态/布尔 → 返回成功/默认值；
  - `PyObject*` → 返回合法占位对象（`Py_None` 或空容器）；
  - `const char*` → 返回合法静态字符串；
  - 原始指针/函数指针 → `NULL`；
  - 数据符号 → 导出真实存储并初始化合法指针；
- **每个桩符号在第一次被调用时记录一次日志**（写入 stderr，线程安全、仅一次），之后仍占位返回；
- 日志格式示例：`[pylua-capi] unimplemented: PyFoo (first call, returning placeholder)`；
- 支持环境变量控制日志（`PYLUA_CAPI_STUB_LOG=0` 关闭，默认开启）。

---

## 2. ABI 基线（实测）

基线取自本机 `~/.local/share/uv/python/cpython-3.15.3-linux-x86_64-gnu/`：

| 项目 | 实测结果 |
|---|---|
| 版本 | `Python 3.15.3`（`PY_MAJOR/MINOR/MICRO = 3/15/3`） |
| 头文件 | `include/python3.15/`（仅开发/测试期使用，不分发） |
| 共享库 | `lib/libpython3.15.so.1.0`，`SONAME = libpython3.15.so.1.0` |
| 符号链接 | `lib/libpython3.15.so -> libpython3.15.so.1.0` |
| 稳定别名库 | `lib/libpython3.so`（壳体，NEEDED `$ORIGIN/../lib/libpython3.15.so.1.0`） |
| 扩展后缀 | `.cpython-315-x86_64-linux-gnu.so`（场景 B 不加载磁盘扩展） |
| `PYTHON_ABI_VERSION` | 3 |
| 动态导出符号总数 | 2046 个：函数 `T` 1814 个，数据符号 232 个（`D` 194 + `B` 24 + `R` 14） |
| 关键数据符号 | `PyExc_*`、`Py*_Type`、`_Py_NoneStruct`、`Py_*Flag` 等 |

开发期内部 ABI 镜像结构（`PyObject`、`PyVarObject`、`PyTypeObject`、`PyModuleDef`、`PyMethodDef`、`Py_buffer` 等）按该 3.15.3 头文件布局对齐，并用静态断言校验字段偏移。

> 版本字符串口径：C API 侧 `Py_GetVersion` 返回 3.15.3 基线字符串（与宿主编译期头文件一致）；PyLua 脚本层 `sys.version` 维持现有 3.15.2，差异记录在已知限制中。

---

## 3. 总体架构

```text
外部 C/C++ 宿主程序（官方 CPython 3.15 头文件编译）
   │  链接/动态加载（同名 SONAME 替换）
   ▼
libpython3.15.so.1.0 / python315.dll   ── 全部实现位于 src/capi/
  ├─ 导出层：官方 2046 符号全量导出（版本脚本/.def），内部 C++ 符号隐藏
  ├─ 桩层：占位返回 + 首次调用日志
  ├─ C-API 对象层：CPython ABI 布局对象 ⇄ PyLua Value / 持久根句柄
  ├─ 解释器状态层：Py_Initialize / Py_Finalize / 线程状态 / 兼容锁
  ├─ 执行层：PyRun_* / PyImport_* / PyEval_*
  └─ 转换层：参数解析、返回值构造、异常双向映射、内存域
   ▼
PyLua 内核（build/libpylua.a 或内核对象，仅通过公开头文件调用）
```

### 3.1 对象桥

- CAPI 侧 `PyObject` 按 CPython 3.15 ABI 布局分配，头部含引用计数与 `ob_type`；
- **PyLua 值 → C**：包装为 CAPI 对象，内部保存指向 PyLua 值的持久句柄（`abi_handle_perm`，GC 根），引用计数归零时 `abi_handle_release`；
- **C → PyLua**：按类型转换/包装为 PyLua Value；模块、函数、容器等通过既有运行时 API 构造；
- 对象身份：CAPI 侧对象表维护 `PyObject* ↔ Value/句柄` 映射；引用计数保证对象存活期间对应 PyLua 值不被 GC 回收；
- 核心类型对象（`Py*_Type`）与异常对象（`PyExc_*`）作为导出数据符号提供，必要时初始化合法静态占位。

### 3.2 解释器状态与线程

- 进程级 CAPI 上下文：主 `pylua::Engine`、inittab 模块表、已初始化标志、退出回调；
- `Py_Initialize` 创建内嵌 Engine、配置模块搜索路径与 `sys.argv` 等；
- `Py_FinalizeEx` 释放 Engine 与对象桥；
- TLS 保存当前线程上下文，使用可重入兼容锁串行化解释器访问，提供 `PyGILState_*` / `PyEval_SaveThread` / `PyEval_RestoreThread` 等基础接口（不实现真并行 GIL）。

### 3.3 执行与模块

- 源码执行通过 PyLua 既有编译/运行接口（`pyl_run_source_env`、`pyl_compile` 等）完成；
- `PyImport_ImportModule`：优先查 inittab 内置模块表，其次走 PyLua 标准库导入；
- `PyModule_Create2` 依据 `PyModuleDef` 创建模块对象并共享 globals 字典；
- `PyMethodDef` 函数包装为 PyLua 可调用对象，支持 `METH_VARARGS` / `METH_VARARGS|METH_KEYWORDS` / `METH_NOARGS` / `METH_O` 基础路径；参数解析支持 `PyArg_ParseTuple(AndKeywords)`、`Py_BuildValue` 常用格式子集。

### 3.4 异常与内存

- `PyExc_*` 为核心异常对象；`PyErr_SetString/SetObject/Occurred/Clear/Fetch/Restore/Print` 与 PyLua 异常状态双向转换；
- C 回调返回 `NULL` 且 `PyErr_Occurred()` 非空时转为 PyLua 异常；
- PyLua 脚本异常回到宿主时转换为 PyErr 对象并返回 `NULL`/`-1`；
- `PyMem_*` / `PyObject_*` 分配函数统一封装，避免跨 CRT 混用。

---

## 4. 实现目录与构建

```text
src/capi/
  capi_abi.h          # 内部 CPython 3.15 ABI 镜像结构（仅构建期，不交付）
  capi_internal.h     # CAPI 上下文与内部接口
  capi_core.cpp       # 初始化/终结/线程状态/兼容锁/桩日志框架
  capi_objects.cpp    # PyObject 分配、引用计数、桥接、类型对象
  capi_convert.cpp    # Value ⇄ PyObject 转换、常用构造/读取 API
  capi_errors.cpp     # PyErr_* 与 PyExc_* 数据符号
  capi_args.cpp       # PyArg_ParseTuple*/Py_BuildValue* 常用子集
  capi_module.cpp     # PyModule_* / PyImport_* / PyMethodDef 回调包装
  capi_run.cpp        # PyRun_* / 求值 / 文件执行 / PyEval_* / GIL 接口
  capi_symbols.inc    # 从官方 3.15.3 导出表生成的符号基线
  capi_stubs.inc      # 未实现符号占位实现（首次调用日志）
  capi_exports.map    # Linux 导出脚本（只导出 Py* 与约定数据符号）
  capi_exports.def    # Windows 导出列表
```

构建集成（最小改动，全部构建逻辑置于 `src/capi/`）：
- 新增独立脚本 `src/capi/build_capi.sh`：编译 `src/capi/*.cpp` 至 `build/capi/obj/*.o`（`-O2 -std=c++20 -fexceptions -fno-rtti -fPIC -Isrc`），链接现有内核对象（`build/obj/*.o`、`build/yyjson.o`、`build/miniz.o`、`build/obj_mpdec/*.o`，存在 `build/libmimalloc.a` 时一并链接）；
- Linux 产出 `build/capi/libpython3.15.so.1.0`（SONAME `libpython3.15.so.1.0`）与 `libpython3.15.so` symlink；
- Windows 分支产出 `build/capi/python315.dll`（使用生成的 `capi_exports.def`，不产出交付用 `.lib`；当前环境未实测 Windows）；
- `build.sh` 仅做一处必要改动：内核源集 `find src -name '*.cpp'` 增加 `! -path 'src/capi/*'`，避免把兼容层编进 PyLua 内核；
- 不修改 `src/core`、`src/vm`、`src/compiler`、`src/runtime` 源文件；
- `src/capi/gen_capi_symbols.py` 从官方 `libpython3.15.so.1.0` 生成符号清单/桩文件/导出表（开发期工具，交付物不含生成器）。

### 4.1 当前实现状态（2027-01-02）

已落地（`src/capi/`）：
- `capi_abi.h`：CPython 3.15.3 ABI 镜像结构（`PyObject` 16B、`PyVarObject` 24B、`PyTypeObject` 424B、`PyListObject`/`PyTupleObject`/`PyDictObject`/`PyLongObject`/`PyFloatObject`/`PyBytesObject`/Unicode 紧凑布局、`PyModuleDef`、`PyMethodDef`、`Py_buffer`），带 `static_assert` 校验偏移；
- `capi_core.cpp`：全局状态、静态类型/数据符号、引用计数、内存分配、桩调用首次日志、导出符号；
- `capi_errors.cpp`：全部 `PyExc_*` 数据符号、异常类型对象、`PyErr_*` 状态与 PyLua 异常双向映射；
- `capi_objects.cpp`：`Value ⇄ PyObject` 桥接、元数据侧表、持久根句柄、容器缓存同步（list/dict）、析构、属性/下标/调用/迭代/真值/长度/哈希/比较/类型检查/缓冲最小实现；
- `capi_builtins.cpp`：int/float/bool/str/bytes/bytearray/list/tuple/dict/capsule 构造与访问、数值运算；
- `capi_module.cpp`：`PyModule_*`、`PyImport_*`（inittab 外部 C 模块注册与导入）、`PyMethodDef` 回调桥、`PyArg_ParseTuple(AndKeywords)` / `Py_BuildValue` 常用格式子集；
- `capi_call.cpp`：`PyObject_Call*`、`PyEval_Call*`；
- `capi_run.cpp`：`Py_Initialize`/`Py_FinalizeEx`、`PyRun_*`（文件/字符串/求值）、`PySys_*`、`PyEval_*`/`PyGILState_*` 基础占位、`Py_GetVersion` 等；
- `capi_stubs.inc`/`capi_data_generic.inc`/`capi_exports.map`/`capi_exports.def`：全量导出 CPython 3.15.3 的 2041 个 `Py*`/`_Py*` 符号（另含 3 个 `*_SizeT` 兼容别名）；未实现符号按占位返回，首次调用向 stderr 输出一次 `[pylua-capi] unimplemented: <name> (first call, returning placeholder)`。

验证结果：
- 符号对比：官方 2041 个 `Py*`/`_Py*` 符号零缺失（额外 3 个 `PyArg_ParseTuple_SizeT`/`PyArg_ParseTupleAndKeywords_SizeT`/`Py_BuildValue_SizeT` 别名）；
- 宿主夹具 `tests/capi/run_test.sh`（官方 CPython 3.15.3 头文件编译）：初始化/关闭、`PyRun_SimpleString`、`PyRun_String` 求值、导入 `sys`/`math`/`json`、`PyImport_AppendInittab` 注册 C 模块、`PyModule_Create2`、`PyMethodDef` 回调（含关键字参数）、`PyArg_ParseTuple(AndKeywords)`、`Py_BuildValue`、C 回调 `PyErr_SetString` 转 Python 异常并被脚本捕获、`PyDict_*`/`PyList_*` 及 CPython 宏（`PyList_GET_ITEM` 等）、桩首次调用日志一次；
- 静态门禁：`trav_check`、`pin_check --diff`、`reentry_ptr_check`、`safepoint_check`、`check_ptr_hygiene` 通过（新代码未引入失败）。

---

## 5. 使用方式（场景 B）

### 5.1 已有宿主直接替换

宿主按官方 CPython 3.15 开发环境编译（开发期使用官方头文件/导入库），运行期将本库置于 `LD_LIBRARY_PATH`（Linux）：

```bash
# 编译宿主（开发期，使用官方 CPython 3.15）
CPY="$HOME/.local/share/uv/python/cpython-3.15.3-linux-x86_64-gnu"
clang "$CPY/bin/python3.15-config" --embed ...
clang host.c -I"$CPY/include/python3.15" -L"$CPY/lib" -lpython3.15 -Wl,-rpath,"$CPY/lib" -o host

# 运行期替换为兼容库
LD_LIBRARY_PATH="$PWD/build/capi" ./host
```

### 5.2 宿主示例（嵌入 + 注册 C 模块）

```c
#include <Python.h>

static PyObject *py_add(PyObject *self, PyObject *args) {
    long a = 0, b = 0;
    if (!PyArg_ParseTuple(args, "ll", &a, &b))
        return NULL;
    return PyLong_FromLong(a + b);
}

static PyMethodDef methods[] = {
    {"add", py_add, METH_VARARGS, "add two ints"},
    {NULL, NULL, 0, NULL},
};

static struct PyModuleDef moddef = {
    PyModuleDef_HEAD_INIT, "_myhost", NULL, -1, methods,
};

PyMODINIT_FUNC PyInit__myhost(void) { return PyModule_Create(&moddef); }

int main(void) {
    PyImport_AppendInittab("_myhost", PyInit__myhost);
    Py_Initialize();
    PyRun_SimpleString("import _myhost\nprint(_myhost.add(1, 2))");
    Py_FinalizeEx();
    return 0;
}
```

---

## 6. 分阶段计划与验收

- **Phase 0（骨架）**：目录、ABI 镜像、符号清单与全量桩导出、构建产出、最小宿主加载验证。
- **Phase 1（初始化与执行）**：`Py_Initialize`/`Py_FinalizeEx`、`PyRun_*`、对象桥、核心构造/转换、`PyImport_ImportModule`、基础 `PyErr_*`。
- **Phase 2（模块回调）**：`PyImport_AppendInittab`、`PyModule_Create2`、`PyMethodDef` 回调、`PyArg_ParseTuple`/`Py_BuildValue`、异常双向。
- **Phase 3（常用面补齐）**：容器/字符串/数值 API、属性/下标/调用、迭代、capsule、线程/GIL 基础、真实嵌入样例。
- **Phase 4（门禁与文档）**：符号导出门禁、ABI 断言、GC 压力测试、交付物检查、文档与已知问题同步。

验收门禁：
1. 导出符号与官方 CPython 3.15.3 清单一致（零缺失），内部符号隐藏；
2. 宿主测试夹具在 Linux（及 Windows 构建可用时）完成初始化、脚本执行、模块导入、C 模块注册回调、异常往返、容器操作；
3. 桩符号首次调用日志仅输出一次，返回占位值不崩溃；
4. 交付目录仅含二进制库文件，无 `.h`/`.lib`/`.a`；
5. `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1` 下基本用例通过。

---

## 7. 已知限制

- 仅实现场景 B，不支持加载磁盘 CPython 扩展；
- 不追求 100% 兼容，未实现 API 为占位返回 + 首次日志；
- 线程/GIL 为兼容锁语义，不提供 CPython 真正并行 GIL；
- 跨边界引用环首版不保证回收，`Py_FinalizeEx` 统一清理；
- 非 ASCII 字符串/自定义类型宏等高级布局未完全镜像时，优先保证函数 API；
- 交付不含开发文件，宿主需使用官方 CPython 3.15 头文件/导入库编译；
- 实际验证以 Linux x86_64 为准；Windows `.dll` 构建分支/导出表已准备但本环境未实测；
- `PyGILState_*`/`PyEval_*Thread` 为单线程兼容占位（无真并行 GIL）；`PyObject_IsInstance/IsSubclass`、`PyObject_GetBuffer`（仅 bytes）、`PyUnicode_FromFormat`、`PyArg_ParseTuple` 的部分格式（如 `O&`）为最小实现或占位；
- 跨边界可变容器通过引用句柄 + 缓存同步，在 Python 执行返回后由 `refresh_live_containers` 刷新 C 侧视图；直接改写 CPython 结构字段宏的复杂场景属于已知识别边界；
- 宿主模块定义的自定义 `PyTypeObject` 构造/槽分派未完整实现（`PyType_Ready` 仅置 READY 标志；模块函数/对象按基础 API 工作）；
- 版本字符串：C API 侧 `Py_GetVersion` 报 3.15.3，脚本侧 `sys.version` 仍为 PyLua 3.15.2；
- 交付目录为 `build/capi/libpython3.15.so.1.0` + `libpython3.15.so`，不含任何 `Python.h`/`.lib`/`.a`。
