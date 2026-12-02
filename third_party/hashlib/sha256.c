// sha256.c — FIPS 180-4 SHA-224/SHA-256（流式，共用压缩函数）
#include "hashlib_impl.h"
#include <string.h>

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static uint32_t rd32be(const unsigned char* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr32be(unsigned char* p, uint32_t v) {
  p[0] = (unsigned char)(v >> 24);
  p[1] = (unsigned char)(v >> 16);
  p[2] = (unsigned char)(v >> 8);
  p[3] = (unsigned char)v;
}

static void sha256_block(sha256_ctx* c, const unsigned char* p) {
  uint32_t w[64];
  uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
  uint32_t e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
  int i;
  for (i = 0; i < 16; i++) w[i] = rd32be(p + i * 4);
  for (i = 16; i < 64; i++) {
    uint32_t s0 = ROTR32(w[i - 15], 7) ^ ROTR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROTR32(w[i - 2], 17) ^ ROTR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  for (i = 0; i < 64; i++) {
    uint32_t S1 = ROTR32(e, 6) ^ ROTR32(e, 11) ^ ROTR32(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
    uint32_t S0 = ROTR32(a, 2) ^ ROTR32(a, 13) ^ ROTR32(a, 22);
    uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
    uint32_t t2 = S0 + maj;
    hh = g;
    g = f;
    f = e;
    e = d + t1;
    d = cc;
    cc = b;
    b = a;
    a = t1 + t2;
  }
  c->h[0] += a;
  c->h[1] += b;
  c->h[2] += cc;
  c->h[3] += d;
  c->h[4] += e;
  c->h[5] += f;
  c->h[6] += g;
  c->h[7] += hh;
}

void sha256_init(sha256_ctx* c) {
  c->h[0] = 0x6a09e667u;
  c->h[1] = 0xbb67ae85u;
  c->h[2] = 0x3c6ef372u;
  c->h[3] = 0xa54ff53au;
  c->h[4] = 0x510e527fu;
  c->h[5] = 0x9b05688cu;
  c->h[6] = 0x1f83d9abu;
  c->h[7] = 0x5be0cd19u;
  c->total = 0;
  c->buflen = 0;
}

void sha224_init(sha256_ctx* c) {
  c->h[0] = 0xc1059ed8u;
  c->h[1] = 0x367cd507u;
  c->h[2] = 0x3070dd17u;
  c->h[3] = 0xf70e5939u;
  c->h[4] = 0xffc00b31u;
  c->h[5] = 0x68581511u;
  c->h[6] = 0x64f98fa7u;
  c->h[7] = 0xbefa4fa4u;
  c->total = 0;
  c->buflen = 0;
}

void sha256_update(sha256_ctx* c, const void* data, size_t len) {
  const unsigned char* p = (const unsigned char*)data;
  c->total += (uint64_t)len;
  if (c->buflen) {
    size_t need = 64 - c->buflen;
    size_t take = len < need ? len : need;
    memcpy(c->buf + c->buflen, p, take);
    c->buflen += take;
    p += take;
    len -= take;
    if (c->buflen == 64) {
      sha256_block(c, c->buf);
      c->buflen = 0;
    }
  }
  while (len >= 64) {
    sha256_block(c, p);
    p += 64;
    len -= 64;
  }
  if (len) {
    memcpy(c->buf, p, len);
    c->buflen = len;
  }
}

static void sha256_final_impl(sha256_ctx* c, unsigned char* out, int outlen) {
  uint64_t bits = c->total * 8;
  unsigned char pad[72];
  size_t padlen;
  int i;
  pad[0] = 0x80;
  padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
  memset(pad + 1, 0, padlen - 1);
  wr32be(pad + padlen, (uint32_t)(bits >> 32));
  wr32be(pad + padlen + 4, (uint32_t)bits);
  sha256_update(c, pad, padlen + 8);
  for (i = 0; i * 4 < outlen; i++) wr32be(out + i * 4, c->h[i]);
}

void sha256_final(sha256_ctx* c, unsigned char out[32]) {
  sha256_final_impl(c, out, 32);
}

void sha224_final(sha256_ctx* c, unsigned char out[28]) {
  sha256_final_impl(c, out, 28);
}
