// cachestore_mod.h — 内置原生模块 _cachestore 注册入口。
#pragma once

namespace pyl {

struct VM;

void rt_register_cachestore_core(VM& vm);

}  // namespace pyl
