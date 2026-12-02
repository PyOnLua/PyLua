// sha512.c — FIPS 180-4 SHA-384/SHA-512（流式，共用压缩函数）
#include "hashlib_impl.h"
#include <string.h>

#define ROTR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full,
    0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull, 0x59f111f1b605d019ull,
    0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull,
    0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull,
    0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull, 0x2de92c6f592b0275ull,
    0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full,
    0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull,
    0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull,
    0x92722c851482353bull, 0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull,
    0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull,
    0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull,
    0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull,
    0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull,
    0xc67178f2e372532bull, 0xca273eceea26619cull, 0xd186b8c721c0c207ull,
    0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull,
    0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull,
    0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};

static uint64_t rd64be(const unsigned char* p) {
  return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
         ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
         ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
         ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static void wr64be(unsigned char* p, uint64_t v) {
  p[0] = (unsigned char)(v >> 56);
  p[1] = (unsigned char)(v >> 48);
  p[2] = (unsigned char)(v >> 40);
  p[3] = (unsigned char)(v >> 32);
  p[4] = (unsigned char)(v >> 24);
  p[5] = (unsigned char)(v >> 16);
  p[6] = (unsigned char)(v >> 8);
  p[7] = (unsigned char)v;
}

static void sha512_block(sha512_ctx* c, const unsigned char* p) {
  uint64_t w[80];
  uint64_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
  uint64_t e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
  int i;
  for (i = 0; i < 16; i++) w[i] = rd64be(p + i * 8);
  for (i = 16; i < 80; i++) {
    uint64_t s0 = ROTR64(w[i - 15], 1) ^ ROTR64(w[i - 15], 8) ^ (w[i - 15] >> 7);
    uint64_t s1 = ROTR64(w[i - 2], 19) ^ ROTR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  for (i = 0; i < 80; i++) {
    uint64_t S1 = ROTR64(e, 14) ^ ROTR64(e, 18) ^ ROTR64(e, 41);
    uint64_t ch = (e & f) ^ (~e & g);
    uint64_t t1 = hh + S1 + ch + K512[i] + w[i];
    uint64_t S0 = ROTR64(a, 28) ^ ROTR64(a, 34) ^ ROTR64(a, 39);
    uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
    uint64_t t2 = S0 + maj;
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

void sha512_init(sha512_ctx* c) {
  c->h[0] = 0x6a09e667f3bcc908ull;
  c->h[1] = 0xbb67ae8584caa73bull;
  c->h[2] = 0x3c6ef372fe94f82bull;
  c->h[3] = 0xa54ff53a5f1d36f1ull;
  c->h[4] = 0x510e527fade682d1ull;
  c->h[5] = 0x9b05688c2b3e6c1full;
  c->h[6] = 0x1f83d9abfb41bd6bull;
  c->h[7] = 0x5be0cd19137e2179ull;
  c->total = 0;
  c->buflen = 0;
}

void sha384_init(sha512_ctx* c) {
  c->h[0] = 0xcbbb9d5dc1059ed8ull;
  c->h[1] = 0x629a292a367cd507ull;
  c->h[2] = 0x9159015a3070dd17ull;
  c->h[3] = 0x152fecd8f70e5939ull;
  c->h[4] = 0x67332667ffc00b31ull;
  c->h[5] = 0x8eb44a8768581511ull;
  c->h[6] = 0xdb0c2e0d64f98fa7ull;
  c->h[7] = 0x47b5481dbefa4fa4ull;
  c->total = 0;
  c->buflen = 0;
}

void sha512_update(sha512_ctx* c, const void* data, size_t len) {
  const unsigned char* p = (const unsigned char*)data;
  c->total += (uint64_t)len;
  if (c->buflen) {
    size_t need = 128 - c->buflen;
    size_t take = len < need ? len : need;
    memcpy(c->buf + c->buflen, p, take);
    c->buflen += take;
    p += take;
    len -= take;
    if (c->buflen == 128) {
      sha512_block(c, c->buf);
      c->buflen = 0;
    }
  }
  while (len >= 128) {
    sha512_block(c, p);
    p += 128;
    len -= 128;
  }
  if (len) {
    memcpy(c->buf, p, len);
    c->buflen = len;
  }
}

static void sha512_final_impl(sha512_ctx* c, unsigned char* out, int outlen) {
  uint64_t bits_lo = c->total << 3;
  uint64_t bits_hi = c->total >> 61;
  unsigned char pad[144];
  size_t padlen;
  int i;
  pad[0] = 0x80;
  padlen = (c->buflen < 112) ? (112 - c->buflen) : (240 - c->buflen);
  memset(pad + 1, 0, padlen - 1);
  wr64be(pad + padlen, bits_hi);
  wr64be(pad + padlen + 8, bits_lo);
  sha512_update(c, pad, padlen + 16);
  for (i = 0; i * 8 < outlen; i++) wr64be(out + i * 8, c->h[i]);
}

void sha512_final(sha512_ctx* c, unsigned char out[64]) {
  sha512_final_impl(c, out, 64);
}

void sha384_final(sha512_ctx* c, unsigned char out[48]) {
  sha512_final_impl(c, out, 48);
}
