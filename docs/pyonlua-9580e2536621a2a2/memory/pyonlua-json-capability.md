---
name: pyonlua-json-capability
description: json 互转能力终态：v0.11 口径（default=/循环VE/indent·ascii·sort）+✅2026-11-21 深度不对称
  缺陷已修（dumps 64 静默null → 与 loads 对称的 1024 ValueError，170/文档同步）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

PyOnLua json（yyjson 桥，stdlib.cpp `json_to_yy`/`js_dumps` ~947/1071、`json_from_yy`/`js_loads` ~870/1125）互转能力（2026-11-20 首查，2026-11-21 两轮更新）：

**dumps 现口径（v0.11 后，旧"单参数无钩子"已过时）**：None/bool/int48+Int64/**bigint 精确数字**/str/list/tuple→数组/dict（键一律 `str()` 化，sort_keys 按化后字典序）✅；NaN/±inf→null；`dumps(obj, *, default=, indent=, ensure_ascii=, sort_keys=)` 已交付——**实例/set/bytes 落 default 分支：有钩子走钩子（产物不再过钩子，CPython 语义），无钩子 TypeError**（v0.11 起替代 `__str__` 降级，170 同步）；list 循环引用 → ValueError（tuple 不作环根）。GC 纪律：yyjson doc 为 C 内存不可见，全拷贝（strncpy/rawncpy）+每层 pin。

**loads 现口径**：str 或 bytes/bytearray（BOM 嗅探 utf-16/32 双序、UTF-8 BOM 手剥）→ `YYJSON_READ_BIGNUM_AS_RAW` → `json_from_yy`：uint>i64max→bigint、raw 大数先 bigint 后 float（1e999→inf）、数组→list、对象→dict、**深度>1024 → ValueError "too deeply nested"**；无 object_hook（类还原正道 serialize.loads 查 register 表）。

**✅ 深度不对称缺陷已修（2026-11-21 用户裁定即时实施）**：dumps 侧 `depth > 64 → 静默 null` 判为不合适（①静默丢数据 CPython 从不截断；②与 loads 1024/ValueError 不对称——`dumps(loads(x))` 对 65~1024 层无声损毁；③护栏过紧）→ 已改为 **`depth > 1024 → pyl_error(EXC_VALUE, "json: too deeply nested")` 与 loads 完全对称**（stdlib.cpp json_to_yy 一行）。同步：170_json 深度段重写（80 层完整输出 81 个 `[`；1100 层 caught ValueError）+.out 重生成（diff 恰为深度两行）、170 头注释、docs/已知问题.md:152 旧"64 截断保留"划除。删旧二进制净构建后 suite **96/96 全绿**。剩两处已记档 json 差异不动：nan/inf→null、非 str 键宽松 str() 化。

三通道矩阵不变：json 跨语言✅实例❌；serialize 实例✅跨语言❌（pickle 已移除）。

**2026-11-22 裁定（未实施，随借鉴轮B）——`__json__` 实例协议**：json 桥实例编码位（json_to_yy 实例路径 stdlib.cpp:~1046、TypeError :1057）在 default= 钩子之前插一步：实例带 `__json__()` → 取返回值继续编码；@dataclass 将默认提供 `__json__`=asdict 语义 → `dumps(任意dataclass)` 零样板（方言件，json已有nan→null/非str键str()化两差异先例）。配套 @dataclass 自动 `to_json(**kw)`/`from_json(s)`（多余键忽略/缺键走默认/嵌套dataclass注解递归）。🔴**不做 loads 端类型标签重建**（serialize 领地+pickle裁撤同面，json 维持无类型互换）。详见[[pyonlua-lang-borrow-eval]]。

相关：[[pyonlua-v051-yyjson]]、[[pyonlua-v011-json-divmod]]、[[pyonlua-audit-20261121]]。
