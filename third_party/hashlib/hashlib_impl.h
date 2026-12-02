// hashlib_impl.h — MD5/SHA1/SHA224/SHA256/SHA384/SHA512 流式摘要底座
// 2026-12-03 hashlib 迁移轮：供 src/ext/hashlib/hashlib_core.c（_hashlib.pil）使用。
// 端口语义与 RFC 1321 / FIPS 180-4 一致；仅标准 C99 + stdint。
#ifndef PYL_HASHLIB_IMPL_H
#define PYL_HASHLIB_IMPL_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
  uint32_t h[4];
  uint64_t total;       /* 已处理字节数 */
  unsigned char buf[64];
  size_t buflen;
} md5_ctx;

typedef struct {
  uint32_t h[5];
  uint64_t total;
  unsigned char buf[64];
  size_t buflen;
} sha1_ctx;

typedef struct {
  uint32_t h[8];
  uint64_t total;
  unsigned char buf[64];
  size_t buflen;
} sha256_ctx;

typedef struct {
  uint64_t h[8];
  uint64_t total;
  unsigned char buf[128];
  size_t buflen;
} sha512_ctx;

void md5_init(md5_ctx* c);
void md5_update(md5_ctx* c, const void* data, size_t len);
void md5_final(md5_ctx* c, unsigned char out[16]);

void sha1_init(sha1_ctx* c);
void sha1_update(sha1_ctx* c, const void* data, size_t len);
void sha1_final(sha1_ctx* c, unsigned char out[20]);

void sha256_init(sha256_ctx* c);
void sha256_update(sha256_ctx* c, const void* data, size_t len);
void sha256_final(sha256_ctx* c, unsigned char out[32]);

/* SHA-224 用同一压缩函数，不同 IV 与截断长度 */
void sha224_init(sha256_ctx* c);
void sha224_final(sha256_ctx* c, unsigned char out[28]);

void sha512_init(sha512_ctx* c);
void sha512_update(sha512_ctx* c, const void* data, size_t len);
void sha512_final(sha512_ctx* c, unsigned char out[64]);

/* SHA-384 用同一压缩函数，不同 IV 与截断长度 */
void sha384_init(sha512_ctx* c);
void sha384_final(sha512_ctx* c, unsigned char out[48]);

#endif
