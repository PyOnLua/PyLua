# -*- coding: utf-8 -*-
# PyOnLua 兼容性偏差复现：json.dumps 的默认分隔符（2026-12-21 与 CPython 做性能对比时发现）。
#
# 现象：不传 separators 时，CPython 默认 (', ', ': ')，PyOnLua 默认紧凑的 (',', ':')，
#       两边默认输出不同；显式传 separators 时 PyOnLua 会照做。
# 对照运行：
#   build\pylua.exe benchmarks\vs_cpython\repro_json_separators.py
#   C:\Python\Python315\python.exe -B benchmarks\vs_cpython\repro_json_separators.py
# 每行末尾注释是 CPython 的输出；PyOnLua 0.14.0 上只有前两行不同（'[1,2,3]' / '{"a":1,"b":[1,2]}'）。
import json

print('default list  ', repr(json.dumps([1, 2, 3])))                                   # '[1, 2, 3]'
print('default dict  ', repr(json.dumps({'a': 1, 'b': [1, 2]})))                       # '{"a": 1, "b": [1, 2]}'
print('py default    ', repr(json.dumps([1, 2, 3], separators=(', ', ': '))))          # '[1, 2, 3]'
print('py default    ', repr(json.dumps({'a': 1, 'b': [1, 2]}, separators=(', ', ': '))))   # '{"a": 1, "b": [1, 2]}'
print('compact       ', repr(json.dumps({'a': 1, 'b': [1, 2]}, separators=(',', ':'))))     # '{"a":1,"b":[1,2]}'
print('indent        ', repr(json.dumps({'a': 1, 'b': [1, 2]}, indent=2)))             # 多行缩进，两侧相同
