// prelude.cpp — 内嵌 PyLua 预置脚本：异常类层级（VM 错误通道依赖）。
// 在 vm_bootstrap 时编译执行，产物直接注入 builtins。

#include "../pyl.h"

namespace pyl {

static const char* PRELUDE_SRC =
    "class BaseException:\n"
    "    def __init__(self, *args):\n"
    "        self.args = args\n"
    "    def __str__(self):\n"
    "        if len(self.args) == 1:\n"
    "            return str(self.args[0])\n"
    "        return str(tuple(self.args))\n"
    "    def __repr__(self):\n"
    "        return '<' + type(self).__name__ + ' object>'\n"
    "class Exception(BaseException):\n"
    "    pass\n"
    "class ArithmeticError(Exception):\n"
    "    pass\n"
    "class AssertionError(Exception):\n"
    "    pass\n"
    "class AttributeError(Exception):\n"
    "    pass\n"
    "class ImportError(Exception):\n"
    "    pass\n"
    "class IndexError(Exception):\n"
    "    pass\n"
    "class IOError(Exception):\n"
    "    pass\n"
    "class OSError(IOError):\n"
    "    pass\n"
    "class KeyError(Exception):\n"
    "    pass\n"
    "class LookupError(Exception):\n"
    "    pass\n"
    "class IndexError(LookupError):\n"
    "    pass\n"
    "class KeyError(LookupError):\n"
    "    pass\n"
    "class NameError(Exception):\n"
    "    pass\n"
    "class OverflowError(ArithmeticError):\n"
    "    pass\n"
    "class RuntimeError(Exception):\n"
    "    pass\n"
    "class StopIteration(Exception):\n"
    "    pass\n"
    "class TypeError(Exception):\n"
    "    pass\n"
    "class ValueError(Exception):\n"
    "    pass\n"
    "class ZeroDivisionError(ArithmeticError):\n"
    "    pass\n"
    "class GeneratorExit(BaseException):\n"
    "    pass\n";

void rt_run_prelude(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;  // 调试开关：跳过 prelude（异常类不可用）
  Proto* p = pyl_compile(vm, PRELUDE_SRC, (uint32_t)strlen(PRELUDE_SRC), "<prelude>", "__prelude__");
  if (!p) {
    fprintf(stderr, "pylua: FATAL prelude compilation failed\n");
    abort();
  }
  // 环境直接绑定 builtins：类定义落入内建命名空间
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(vm.builtins);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  // 缓存异常类型
  static const struct { ExcKind k; const char* name; } EXC_MAP[] = {
    {EXC_BASE, "BaseException"}, {EXC_EXCEPTION, "Exception"}, {EXC_TYPE, "TypeError"},
    {EXC_VALUE, "ValueError"}, {EXC_NAME, "NameError"}, {EXC_ATTRIBUTE, "AttributeError"},
    {EXC_KEY, "KeyError"}, {EXC_INDEX, "IndexError"}, {EXC_ZERODIV, "ZeroDivisionError"},
    {EXC_OVERFLOW, "OverflowError"}, {EXC_ARITH, "ArithmeticError"}, {EXC_STOPITER, "StopIteration"},
    {EXC_RUNTIME, "RuntimeError"}, {EXC_ASSERT, "AssertionError"}, {EXC_IO, "IOError"},
    {EXC_IMPORT, "ImportError"},
  };
  for (auto& e : EXC_MAP) {
    Value v;
    if (dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, e.name)), &v) && v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
      vm.exc_types[e.k] = (Type*)v_ptr(v);
    } else {
      fprintf(stderr, "pylua: FATAL prelude missing exception class %s\n", e.name);
      abort();
    }
  }
}

}  // namespace pyl
