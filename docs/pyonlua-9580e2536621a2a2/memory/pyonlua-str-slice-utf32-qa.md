---
name: pyonlua-str-slice-utf32-qa
description: str分片=码点级(实证)；UTF-32类否决裁定建议；现分片实现O(n)+双堆分配的浪费与三条低成本优化路径
metadata:
  node_type: memory
  type: project
  originSessionId: sess_6bbf948b-05f7-4fd1-9952-c3e4539c2c83
---

str 分片语义与 UTF-32 评估（2026-11-21 问答轮，仅回答未实施）。

**语义（已实证）**：str 切片/索引/len 全码点级——`slice_container` T_STR 分支（core/object.cpp:1470-1496）先 `str_cplen` 再建码点偏移表；bytes/bytearray 字节级（:1447 分支）。与 CPython 一致。

**UTF-32 str 类：建议不做**——ASCII 内存 4×、双类型波及全链（dict键/hash/serialize/threads/codec/re/PK_STR方法）、CPython 也非 UTF-32 而是 PEP 393 按串选宽。

**现状性能病灶（实现问题非编码问题）**：每次分片 = `str_cplen` O(n) 扫描（Str 无 cplen 缓存字段，仅 hash+len字节）+ 两个 O(cplen) 堆分配（offs/advs 偏移表）+ 全串 utf8_decode 建表——切 1 字符也全串付费；ASCII 串全白付。`str_cplen` 自带 ASCII 快路径（线性扫无解码，object.cpp:78）。

**三条低成本优化（保留 UTF-8）**：① Str 缓存 cplen（构造时算，len/索引 O(1)；concat/切片产新串须维护）；② ASCII 快路径分片=直接 memcpy；③ step=1 免表——走到 lo 即拷到 hi，O(hi) 零分配，仅 step≠1 建表。做完后常见场景与 UTF-32 无实质差距；真要 O(1) 随机索引再评 PEP 393 式变宽存储（单类型内部布局，非新类）。

**Why:** 用户连续两问语义+性能，此为评估裁定快照，防重查。
**How to apply:** 若用户拍板优化，按①②③顺序；相关 [[pyonlua-v010-bytes-datetime-gc]]。**2026-11-24 修订**：并立独立类型 `u32str` 已交付（[[pyonlua-u32str-round]]）——"UTF-32 否决"收窄为仅指 str 内部改宽存储；①②③三条 str 侧低成本优化**仍未实施待拍板**。
