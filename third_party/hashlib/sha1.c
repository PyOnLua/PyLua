// sha1.c — FIPS 180-4 SHA-1（流式）
#include "hashlib_impl.h"
#include <string.h>

#define ROTL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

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

static void sha1_block(sha1_ctx* c, const unsigned char* p) {
  uint32_t w[80];
  uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
  int i;
  for (i = 0; i < 16; i++) w[i] = rd32be(p + i * 4);
  for (i = 16; i < 80; i++) w[i] = ROTL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  for (i = 0; i < 80; i++) {
    uint32_t f, k;
    if (i < 20) {
      f = (b & cc) | (~b & d);
      k = 0x5a827999u;
    } else if (i < 40) {
      f = b ^ cc ^ d;
      k = 0x6ed9eba1u;
    } else if (i < 60) {
      f = (b & cc) | (b & d) | (cc & d);
      k = 0x8f1bbcdcu;
    } else {
      f = b ^ cc ^ d;
      k = 0xca62c1d6u;
    }
    {
      uint32_t t = ROTL32(a, 5) + f + e + k + w[i];
      e = d;
      d = cc;
      cc = ROTL32(b, 30);
      b = a;
      a = t;
    }
  }
  c->h[0] += a;
  c->h[1] += b;
  c->h[2] += cc;
  c->h[3] += d;
  c->h[4] += e;
}

void sha1_init(sha1_ctx* c) {
  c->h[0] = 0x67452301u;
  c->h[1] = 0xefcdab89u;
  c->h[2] = 0x98badcfeu;
  c->h[3] = 0x10325476u;
  c->h[4] = 0xc3d2e1f0u;
  c->total = 0;
  c->buflen = 0;
}

void sha1_update(sha1_ctx* c, const void* data, size_t len) {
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
      sha1_block(c, c->buf);
      c->buflen = 0;
    }
  }
  while (len >= 64) {
    sha1_block(c, p);
    p += 64;
    len -= 64;
  }
  if (len) {
    memcpy(c->buf, p, len);
    c->buflen = len;
  }
}

void sha1_final(sha1_ctx* c, unsigned char out[20]) {
  uint64_t bits = c->total * 8;
  unsigned char pad[72];
  size_t padlen;
  int i;
  pad[0] = 0x80;
  padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
  memset(pad + 1, 0, padlen - 1);
  wr32be(pad + padlen, (uint32_t)(bits >> 32));
  wr32be(pad + padlen + 4, (uint32_t)bits);
  sha1_update(c, pad, padlen + 8);
  for (i = 0; i < 5; i++) wr32be(out + i * 4, c->h[i]);
}
