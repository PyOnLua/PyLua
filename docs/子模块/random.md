# random 模块（原生内核 `_random` + 脚本前端 `random`）设计与使用说明

> 原生内核：`_random`，源码 `src/runtime/stdlib_math.cpp`，惰性注册
> 脚本前端：`stdlib/random.pyl`
> 相关：[math](math.md)、`os.urandom`（见 [os](os.md)）

## 1. 定位与设计

`random` 采用“**原生高频小函数 + 脚本分布层**”：

- **`_random` 原生内核**：
  - 生成器为 **xorshift64\***（非梅森旋转），每 VM 一份状态 `vm.rng_state`，初值 `0x9E3779B97F4A7C15`；
  - `random()` 取高 53 位映射到 `[0,1)`；`getrandbits(k)` 限制 `k ∈ [1, 63]`（避免无符号 64 位需 BigInt）；`randbytes(n)` 逐 8 字节生成；
  - `seed()` 无参用当前时间与 VM 地址混合；传 int/BigInt 可设状态（0 映射到默认常量）；`seed(str/float)` 由脚本前端折成 int；
  - `choice` 对 `range/list/tuple/str/bytes/bytearray` 走 O(1) 直取，其他可迭代物化后选择；空序列抛 `IndexError`；
  - `shuffle` 原地 Fisher-Yates；`sample` 返回新 `list`；`randrange/uniform` 做边界检查；
  - 状态归属 **每 VM**：同一 VM 内多个 `Random` 实例共享同一全局状态（与 CPython 每实例独立不同）；不同线程/VM 各自独立。
- **`random` 脚本前端**：
  - 转出内核的 `seed/random/randint/randrange/choice/shuffle/uniform/sample/getrandbits`；
  - 提供 `Random` 类、`SystemRandom`（基于 `os.urandom`，无状态、加密安全）、`randbytes/choices/triangular/normalvariate/gauss/lognormvariate/expovariate/vonmisesvariate/gammavariate/betavariate/paretovariate/weibullvariate` 等分布函数；
  - `Random.seed` 支持 `None/int/float/str`（`str` 走 CPython version=1 多项式哈希，非 SHA-512）；
  - 模块级 `seed` 绑定到隐藏 `_inst` 实例，因此支持 `str/float` 种子。
- 与 CPython 偏差：生成器算法不同（同 seed 序列不保证与 CPython 相同，但本实现内可复现）；同 VM 多实例共享状态；`getrandbits(k)` 仅 1..63。

## 2. 接口概览

### 2.1 原生内核 `_random`

| 函数 | 说明 |
|---|---|
| `random()` | `[0.0, 1.0)` 浮点 |
| `seed([n])` | 设置/重置状态；`n` 为 int/BigInt |
| `randint(a, b)` | 闭区间 `[a, b]` 整数 |
| `randrange(start[, stop[, step]])` | 半开区间随机整数 |
| `uniform(a, b)` | 均匀分布浮点 |
| `choice(seq)` | 随机取一个元素 |
| `shuffle(list)` | 原地洗牌 |
| `sample(population, k)` | 不放回抽样 |
| `getrandbits(k)` | `k` 位随机整数（1..63） |
| `randbytes(n)` | `n` 字节随机 `bytes` |

### 2.2 脚本前端 `random`

- `Random(x=None)`、`SystemRandom(x=None)`；
- `Random` 方法：`seed/random/getrandbits/randrange/randint/choice/choices/shuffle/sample/uniform/triangular/normalvariate/gauss/lognormvariate/expovariate/vonmisesvariate/gammavariate/betavariate/paretovariate/weibullvariate`；
- 模块级便捷函数：`seed/random/randint/randrange/choice/choices/shuffle/sample/uniform/randbytes/triangular/normalvariate/gauss/...`；
- `SystemRandom`：`random/getrandbits/randbytes/randrange/randint/choice/shuffle/sample/...`，`seed` 为空操作，`getstate/setstate` 抛 `NotImplementedError`。

## 3. 使用示例

```python
import random

random.seed(12345)
a = random.random()
random.seed(12345)
b = random.random()
print(a == b, 0.0 <= a < 1.0)

random.seed(7)
print(1 <= random.randint(1, 10) <= 10)
print(0 <= random.randrange(0, 100, 5) < 100)

seq = [1, 2, 3, 4, 5]
random.shuffle(seq)
print(sorted(seq) == [1, 2, 3, 4, 5], len(seq))

print(len(random.sample(range(10), 3)) == 3)
print(0 <= random.getrandbits(8) < 256)
print(len(random.randbytes(16)) == 16)

# 分布函数与 Random 实例
r = random.Random(42)
print(0.0 <= r.random() < 1.0)
print(0 <= r.randint(0, 9) <= 9)

sr = random.SystemRandom()
print(len(sr.randbytes(8)) == 8, 0 <= sr.random() < 1.0)
```

预期输出（随机值不固定，断言/布尔为 True）：

```
True True
True
True
True 5
True
True
True
True
True
True True
```

## 4. 限制与注意事项

- **算法不是 MT19937**：同一 seed 的序列与 CPython 不同；需要跨语言/跨平台复现同一随机序列时，不要依赖本模块的具体序列。
- **同 VM 多 `Random` 实例共享状态**：`r1 = Random(1); r2 = Random(2)` 会互相影响；需要独立流请用不同 VM 或自行实现生成器。
- **`getrandbits` 范围**：只接受 1..63；`k=0` 或 `k>=64` 抛 `ValueError`；需要 64 位以上随机数请组合调用或使用 `SystemRandom.getrandbits`（脚本层基于 `os.urandom`，无 63 位限制）。
- **`seed` 的字符串**：走 version=1 多项式哈希，非 CPython 默认 version=2 的 SHA-512；结果与 CPython 不同。
- **`SystemRandom`**：依赖 `os.urandom`；`seed` 无效，不能 `getstate/setstate`；适合令牌/盐等安全场景。
- **`sample` 大小**：`k > len(population)` 抛 `ValueError`；`sample` 返回新列表，不改原序列。
- **线程**：生成器状态属于 VM；跨 VM 线程不要共享同一个 `Random` 对象（对象本身不能跨 VM 传递）；各线程 `random` 独立，除非显式传同一 seed。
- **可复现性**：`random.seed(int)` 后同 VM 内序列可复现；`seed()` 无参依赖时间/地址，不可复现。

## 5. 相关文档

- [math 模块](math.md)
- [os 模块](os.md)（`os.urandom`）
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
