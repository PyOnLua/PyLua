#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""R27 非重入防回退清单 阳性·阴性对照（P0 门禁）：
1. 真实 NON_REENTRANT_GOLDEN 必须全数通过；
2. 注入已知重入函数 pyl_call 必须报错；
3. 注入不存在的函数名必须报错（防改名静默失效）。
"""
import sys
import reentry_map as rm

fails = 0


def check(name, cond, detail=""):
    global fails
    if not cond:
        fails += 1
        print(f"  FAIL {name}" + (f": {detail}" if detail else ""))
    else:
        print(f"  OK   {name}")


print("R27 非重入清单对照")
real_fails = rm.check_non_reentrant_golden()
check("阴性对照·真实 NON_REENTRANT_GOLDEN 通过", real_fails == [], str(real_fails))

reentrant_inj = rm.check_non_reentrant_golden(("pyl_call",))
check("阳性对照·注入已知重入函数 pyl_call 须报错",
      len(reentrant_inj) == 1 and "落入重入闭包" in reentrant_inj[0], str(reentrant_inj))

missing_inj = rm.check_non_reentrant_golden(("nonexistent_primitive_xyz_123",))
check("阳性对照·注入不存在函数须报错",
      len(missing_inj) == 1 and "未在源码中找到" in missing_inj[0], str(missing_inj))

sys.exit(1 if fails else 0)
