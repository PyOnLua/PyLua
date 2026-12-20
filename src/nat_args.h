// nat_args.h — native 函数实参访问宏簇（内部实现头；不入 embed kit——kit 只拷 pyl.h）前置条件：使用点的词法作用域内已有
// NativeFn 签名的 vm / args_base / nargs 形参。各文件的元数检查体系（runtime NARGC / stdlib NA1·NA2 / channel
// TARG）命名与消息机制不同，保持文件本地，不并入本头。
#ifndef PYL_NAT_ARGS_H
#define PYL_NAT_ARGS_H

// 索引式读栈参数（防扩容搬移：每次下标重取，不缓存派生指针）
#define ARG(i) (vm.co->vs.slots[args_base + (i)])
#define MSELF ARG(0)   // 绑定方法：self 占 ARG(0)
#define MARG(n) ARG(n) // 第一实参即 ARG(1)（MARG(1)）
#define MNARG(n) ((nargs) > (int)(n))
#define MNEED(k, name)                                                                                                 \
    do {                                                                                                               \
        const int _mn_k = (int)(k);                                                                                    \
        if ((nargs) <= _mn_k)                                                                                          \
            pyl_error(vm, EXC_TYPE, "%s() takes at least %d argument%s (%d given)", name, _mn_k,                       \
                      _mn_k == 1 ? "" : "s", (nargs) > 0 ? (nargs) - 1 : 0);                                           \
    } while (0)

#endif // PYL_NAT_ARGS_H
