#pragma once
// thread_shared_internal.h — thread_shared Queue 槽环的内部 C++ 复用接口（不暴露脚本 API，
// 不经 GC SharedObj 句柄；调用方负责 create/destroy 生命周期）。
#include <cstdint>
#include <string>

namespace pyl {

struct VM;

// 创建匿名 Queue region（引用计数 1，由调用方 destroy 归还）；容量向上取 2 的幂。
void *pyl_ts_internal_queue_create(VM &vm, uint32_t req_capacity, uint32_t slot_size);
void pyl_ts_internal_queue_destroy(void *queue);
// 非阻塞入队：0=成功，1=满，2=载荷超过 slot_size。
int pyl_ts_internal_queue_push(void *queue, const uint8_t *data, uint32_t len);
// 非阻塞出队：0=成功（out 被填充），1=空。
int pyl_ts_internal_queue_pop(void *queue, std::string &out);

} // namespace pyl
