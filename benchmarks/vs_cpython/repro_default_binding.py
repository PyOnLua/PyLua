# -*- coding: utf-8 -*-
# PyOnLua 引擎问题复现：默认参数晚绑定（2026-12-21 与 CPython 做性能对比时发现）。
#
# 现象：def / lambda 的默认值表达式在“调用时”才于定义作用域求值，而不是定义时求值一次。
# 影响面：def 与 lambda 都受影响，模块级与函数内都一样；循环里用 `c=循环变量` 注册回调 / 用例 /
# 工厂时会全部拿到循环结束后的值。
# 对照运行：
#   build\pylua.exe benchmarks\vs_cpython\repro_default_binding.py
#   C:\Python\Python315\python.exe -B benchmarks\vs_cpython\repro_default_binding.py
# 每行末尾注释是 CPython 的输出；PyOnLua 0.14.0 上 A / B / C / F / G / J 六项不符。
fs = []
for k in range(3):
    def f(x, c=k):
        return c
    fs.append(f)
print('A def-in-loop      ', [f(0) for f in fs])        # [0, 1, 2]

gs = []
for k in range(3):
    gs.append(lambda x, c=k: c)
print('B lambda-in-loop   ', [f(0) for f in gs])        # [0, 1, 2]

k = 99
print('C after-loop       ', [f(0) for f in gs])        # [0, 1, 2]   <- PyOnLua 输出 [99, 99, 99]


def mk(k):
    return lambda x, c=k: c


print('D factory-param    ', [mk(k)(0) for k in range(3)])   # [0, 1, 2]

hs = [mk(k) for k in range(3)]
k = 99
print('E factory-then-mut ', [f(0) for f in hs])        # [0, 1, 2]


def scope():
    out = []
    for k in range(3):
        out.append(lambda x, c=k: c)
    k = 99
    return [f(0) for f in out]


print('F in-function      ', scope())                    # [0, 1, 2]   <- PyOnLua 输出 [99, 99, 99]

base = 5
fs2 = []
for k in range(3):
    fs2.append(lambda x, c=base + k: c)
base = 500
print('G expr-default     ', [f(0) for f in fs2])       # [5, 6, 7]   <- PyOnLua 输出 [502, 502, 502]

fs3 = []
for k in range(3):
    fs3.append(lambda x, c=(lambda: k): c())
print('H default-is-lambda', [f(0) for f in fs3])       # [2, 2, 2]（闭包晚绑定，两侧一致）

fs4 = []
for k in range(3):
    fs4.append(lambda x, c=[k]: len(c))
print('I list-default     ', [f(0) for f in fs4])       # [1, 1, 1]

fs5 = []
for k in range(3):
    fs5.append(lambda x, c=k * 10: c)
k = 7
print('J mul-default      ', [f(0) for f in fs5])       # [0, 10, 20] <- PyOnLua 输出 [70, 70, 70]
