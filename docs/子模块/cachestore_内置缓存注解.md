# _cachestore 内置缓存注解 模块设计与使用说明（`cache` 装饰器存储内核）

> 模块名：`_cachestore`（私有原生内核，惰性注册）
> 源码：`src/runtime/cachestore_mod.cpp`
> 公开前端：`stdlib/cache.pyl`（`@Cacheable` / `@CachePut` / `@CacheEvict`）
> 使用文档：[缓存注解使用说明](../缓存注解使用说明.md)、[缓存注解设计](../缓存注解设计_2026-12-09.md)

## 1. 定位与设计

`_cachestore` 是 `cache` 装饰器前端的**LRU + TTL 存储内核**，不直接面向业务脚本（通常只用 `cache` 模块）：

- **不新增 GC 类型**：store 和 node 都是普通 `list`/`dict` 容器：
  - store 是 10 元 list：`[map, head, tail, hits, misses, maxsize, ttl, magic, scan_pos, busy]`；
  - map 是 `dict`（key → node）；node 是 6 元 list：`[key, value, expire, prev, next]`（按 `ND_*` 索引）；
  - LRU 链表用 node 的 `prev/next` 字段维护，`head` 最旧、`tail` 最新；命中 `get` 时 `cs_touch` 移到尾；`put` 超 `maxsize` 从头部淘汰。
- **语义**：
  - `maxsize`：`None` 表示无界（存 `-1`）；负值按 0 处理；`0` 时 `put` 直接忽略；`info()` 的 `maxsize=-1` 表示无界；
  - `ttl`：秒，`None` 表示不过期；非负有限数；过期判断用单调时钟；`get(..., refresh=True)` 命中时把过期时间刷新为 `now + ttl`；
  - `MISS`：`get` 未命中/已过期/节点损坏时返回模块级 `MISS` 哨兵（脚本前端按身份判断）；
  - `get` 命中会更新 hits 并 touch；未命中/过期更新 misses；过期节点顺手摘除；
  - `evict` 删除单键，返回是否删除；`evict_all` 清空条目但保留 hits/misses；`clear` 清空条目并重置 hits/misses；
  - `purge_expired(store[, limit=64])`：按 map 条目游标分批扫描，最多检查 `limit` 项，返回删除数；rehash/压缩时游标归零并结束本轮。
- **重入防护**：store 的 `busy` 标志在原生更新窗口内置位；若 `key` 的 `__hash__`/`__eq__` 重入同一 store，`cs_check_idle` 抛 `RuntimeError` 拒绝（避免链表/map 分叉）。
- **异常安全**：`put` 先完成可能回调/抛错的 `dict_set`，成功后再挂链；删除先删 map 再摘链；失败时节点未入链，随根槽释放，避免“链表有、map 无”的孤儿。
- **类型限制**：原生键/值接受普通 `Value`（容器/对象等），但**原生不接受 BigInt 作为 maxsize/ttl/数值参数**；脚本 `cache` 前端限制 int64 并给出提示。
- **状态归属**：store 是普通容器，属于创建 VM；不跨线程共享；不同 VM 各自独立。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `new(maxsize=None, ttl=None)` | 创建 store；`maxsize=None` 无界，`ttl=None` 不过期 |
| `get(store, key[, refresh])` | 命中返回值，未命中返回 `MISS`；`refresh=True` 刷新 TTL |
| `put(store, key, value)` | 写入/更新；超限淘汰最旧；`maxsize=0` 忽略 |
| `evict(store, key)` | 删除单键，返回 `True`/`False` |
| `evict_all(store)` | 清空所有条目（保留 hits/misses） |
| `clear(store)` | 清空条目并重置 hits/misses |
| `purge_expired(store[, limit=64])` | 分批清理过期项，返回删除数 |
| `info(store)` | 返回 `(hits, misses, maxsize, currsize)` |
| `MISS` | 未命中哨兵（按 `is` 比较） |

## 3. 使用示例

```python
import _cachestore as cs

st = cs.new(2, None)
cs.put(st, 'a', 1)
cs.put(st, 'b', 2)
cs.put(st, 'c', 3)          # 超 maxsize=2，淘汰最旧 'a'
print(cs.info(st))          # (hits, misses, maxsize, currsize)
print(cs.get(st, 'a') is cs.MISS)
print(cs.get(st, 'b'))
print(cs.evict(st, 'b'), cs.get(st, 'b') is cs.MISS)
print(cs.purge_expired(st))

# TTL 示例：ttl 秒；过期后 get 返回 MISS
import time
st2 = cs.new(4, 0.01)
cs.put(st2, 'x', 9)
print(cs.get(st2, 'x'))
time.sleep(0.02)
print(cs.get(st2, 'x') is cs.MISS)

cs.clear(st2)
print(cs.info(st2)[0], cs.info(st2)[1], cs.info(st2)[3])
```

预期输出（`info` 的 hits/misses 随调用变化，仅结构断言）：

```
(0, 0, 2, 2)
True
2
True True
0
9
True
0 0 0
```

> `info` 的 hits/misses 只统计 `get`；`put/evict/purge_expired` 不改变计数；`clear` 会重置 hits/misses，因此最后一行统计归零。

## 4. 限制与注意事项

- **私有内核**：仅 `stdlib/cache.pyl` 使用；业务代码应使用 `cache` 装饰器或自行封装，不要直接依赖 `_cachestore` 的 list 布局（内部字段顺序可能调整）。
- **重入**：`key` 的 `__hash__`/`__eq__` 或 `value` 相关回调若重入同一 store 的更新窗口，会抛 `RuntimeError`（busy）；不要在 key 的哈希/比较回调里操作同一个 cache store。
- **`MISS` 身份判断**：必须用 `is cs.MISS`，不要用 `==`（避免与用户值相等冲突）。
- **`maxsize`/`ttl` 类型**：原生只接受 int/float/None（BigInt 不支持）；脚本前端限制 int64；非法负数/NaN/无穷按错误或夹取处理（见 `cs_new`）。
- **TTL 精度**：基于单调时钟的秒级浮点；测试过期需留足时间余量；`refresh=True` 只刷新命中项。
- **`purge_expired` 分批**：默认每次最多检查 64 项，适合在请求路径做小步清理；全量清理可循环调用或 `clear`。
- **`evict_all` vs `clear`**：前者保留统计，后者重置 hits/misses；按观测需求选择。
- **并发**：store 属于单 VM，不是线程安全容器；跨线程共享请用 `thread_shared`，不要在多个 VM 间传 store。
- **`cache` 前端**：`@Cacheable` 的 `maxsize=0` 全旁路、`ttl`/`refresh`、`condition`/`unless`、async single-flight 等语义见[缓存注解使用说明](../缓存注解使用说明.md)。

## 5. 相关文档

- [缓存注解使用说明](../缓存注解使用说明.md)
- [缓存注解设计](../缓存注解设计_2026-12-09.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
