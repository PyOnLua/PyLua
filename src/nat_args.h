// nat_args.h — native 函数实参访问宏簇（内部实现头；不入 embed kit——kit 只拷 pyl.h）
// 前置条件：使用点的词法作用域内已有 NativeFn 签名的 vm / args_base / nargs 形参。
// 各文件的元数检查体系（runtime NARGC / stdlib NA1·NA2 / channel TARG）命名与消息
// 机制不同，保持文件本地，不并入本头。
#ifndef PYL_NAT_ARGS_H
#define PYL_NAT_ARGS_H

// 索引式读栈参数（防扩容搬移：每次下标重取，不缓存派生指针）
#define ARG(i) (vm.co->stack[args_base + (i)])
#define MSELF ARG(0)          // 绑定方法：self 占 ARG(0)
#define MARG(n) ARG(n)        // 第一实参即 ARG(1)（MARG(1)）
#define MNARG(n) ((nargs - 1) >= (n))
// 实参个数下限（2026-11-26，审核报告高危 27）：方法表不带元数、检查全靠函数体——漏检的方法
// 按下标读到实参区之外（调用方寄存器的残留值）。MNEED(k, 名)：除 self 外至少 k 个实参
#define MNEED(k, name)                                                     \
  do {                                                                     \
    if ((nargs - 1) < (k))                                                 \
      pyl_error(vm, EXC_TYPE, "%s() takes at least %d argument%s (%d given)", name, \
                (int)(k), (k) == 1 ? "" : "s", (nargs - 1) < 0 ? 0 : nargs - 1); \
  } while (0)

#endif  // PYL_NAT_ARGS_H
