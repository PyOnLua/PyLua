// badlayout.c — ABI 版本门禁负例（loadlib 拒绝新于宿主的插件）。
// pyl_abi_version 返回 999（高于宿主当前 ABI v9）时，loadlib 必须在 dlsym 入口之后、
// 包装 Native 之前报 ImportError（不依赖布局签名）。
#include "host/pylua_ext.h"

int pyl_abi_version(void) { return 999; }

pyl_value pyl_module_badlayout(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                               int nargs, pyl_kw* kw, void* user) {
  (void)api; (void)vm; (void)ab; (void)nargs; (void)kw; (void)user;
  return PYL_NONE;  // 不可达：宿主在入口包装前就拒绝加载
}
