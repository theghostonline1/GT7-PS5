// SHA-1 (the WebSocket handshake), SHA-256 / HMAC-SHA256, base64 and ChaCha20 (the push channel's
// message filter). Small portable implementations; none of this is performance sensitive.
#include <stdint.h>
#include <string.h>

#include "hs.h"

#define ROL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

// ---------------------------------------------------------------- SHA-1

static void sha1_block(uint32_t h[5], const uint8_t *p) {
  uint32_t w[80];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 80; i++) w[i] = ROL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
  for (int i = 0; i < 80; i++) {
    uint32_t f, k;
    if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
    else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
    else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
    else f = b ^ c ^ d, k = 0xCA62C1D6;
    uint32_t t = ROL32(a, 5) + f + e + k + w[i];
    e = d, d = c, c = ROL32(b, 30), b = a, a = t;
  }
  h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}

void sha1(const void *data, size_t n, uint8_t out[20]) {
  uint32_t       h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  const uint8_t *p = data;
  size_t         left = n;
  for (; left >= 64; left -= 64, p += 64) sha1_block(h, p);
  uint8_t tail[128] = {0};
  memcpy(tail, p, left);
  tail[left] = 0x80;
  size_t   tn = left < 56 ? 64 : 128;
  uint64_t bits = (uint64_t)n * 8;
  for (int i = 0; i < 8; i++) tail[tn - 1 - i] = (uint8_t)(bits >> (8 * i));
  for (size_t o = 0; o < tn; o += 64) sha1_block(h, tail + o);
  for (int i = 0; i < 5; i++) out[4 * i] = (uint8_t)(h[i] >> 24), out[4 * i + 1] = (uint8_t)(h[i] >> 16), out[4 * i + 2] = (uint8_t)(h[i] >> 8), out[4 * i + 3] = (uint8_t)h[i];
}

// ---------------------------------------------------------------- SHA-256 / HMAC

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static void sha256_block(uint32_t h[8], const uint8_t *p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = hh + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
    uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
  }
  h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
}

typedef struct {
  uint32_t h[8];
  uint8_t  buf[64];
  size_t   nbuf;
  uint64_t total;
} sha256_t;

static void sha256_init(sha256_t *s) {
  static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memcpy(s->h, iv, sizeof(iv));
  s->nbuf = 0;
  s->total = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t n) {
  const uint8_t *p = data;
  s->total += n;
  while (n) {
    size_t take = 64 - s->nbuf < n ? 64 - s->nbuf : n;
    memcpy(s->buf + s->nbuf, p, take);
    s->nbuf += take, p += take, n -= take;
    if (s->nbuf == 64) sha256_block(s->h, s->buf), s->nbuf = 0;
  }
}

static void sha256_final(sha256_t *s, uint8_t out[32]) {
  uint64_t bits = s->total * 8;
  uint8_t  pad = 0x80, zero = 0;
  sha256_update(s, &pad, 1);
  while (s->nbuf != 56) sha256_update(s, &zero, 1);
  uint8_t len[8];
  for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
  sha256_update(s, len, 8);
  for (int i = 0; i < 8; i++) out[4 * i] = (uint8_t)(s->h[i] >> 24), out[4 * i + 1] = (uint8_t)(s->h[i] >> 16), out[4 * i + 2] = (uint8_t)(s->h[i] >> 8), out[4 * i + 3] = (uint8_t)s->h[i];
}

void sha256(const void *data, size_t n, uint8_t out[32]) {
  sha256_t s;
  sha256_init(&s);
  sha256_update(&s, data, n);
  sha256_final(&s, out);
}

void hmac_sha256(const void *key, size_t kn, const void *data, size_t n, uint8_t out[32]) {
  uint8_t k[64] = {0}, ipad[64], opad[64], inner[32];
  if (kn > 64) sha256(key, kn, k);
  else memcpy(k, key, kn);
  for (int i = 0; i < 64; i++) ipad[i] = k[i] ^ 0x36, opad[i] = k[i] ^ 0x5c;
  sha256_t s;
  sha256_init(&s);
  sha256_update(&s, ipad, 64);
  sha256_update(&s, data, n);
  sha256_final(&s, inner);
  sha256_init(&s);
  sha256_update(&s, opad, 64);
  sha256_update(&s, inner, 32);
  sha256_final(&s, out);
}

// ---------------------------------------------------------------- base64

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t base64_encode(const void *data, size_t n, char *out) {
  const uint8_t *p = data;
  size_t         o = 0;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
    out[o++] = B64[v >> 18 & 63];
    out[o++] = B64[v >> 12 & 63];
    out[o++] = i + 1 < n ? B64[v >> 6 & 63] : '=';
    out[o++] = i + 2 < n ? B64[v & 63] : '=';
  }
  out[o] = '\0';
  return o;
}

// Standard and URL-safe alphabets, padding optional, whitespace skipped. -1 on a bad character.
long base64_decode(const char *s, size_t n, uint8_t *out) {
  uint32_t acc = 0;
  int      bits = 0;
  size_t   o = 0;
  for (size_t i = 0; i < n; i++) {
    int ch = (unsigned char)s[i], v;
    if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
    else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
    else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
    else if (ch == '+' || ch == '-') v = 62;
    else if (ch == '/' || ch == '_') v = 63;
    else if (ch == '=' || ch == ' ' || ch == '\r' || ch == '\n') continue;
    else return -1;
    acc = acc << 6 | (uint32_t)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out[o++] = (uint8_t)(acc >> bits);
    }
  }
  return (long)o;
}

// ---------------------------------------------------------------- ChaCha20 (RFC 8439 layout)

static void chacha_block(const uint32_t in[16], uint8_t out[64]) {
  uint32_t x[16];
  memcpy(x, in, sizeof(x));
#define QR(a, b, c, d) \
  x[a] += x[b], x[d] = ROL32(x[d] ^ x[a], 16), x[c] += x[d], x[b] = ROL32(x[b] ^ x[c], 12), \
  x[a] += x[b], x[d] = ROL32(x[d] ^ x[a], 8), x[c] += x[d], x[b] = ROL32(x[b] ^ x[c], 7)
  for (int i = 0; i < 10; i++) {
    QR(0, 4, 8, 12), QR(1, 5, 9, 13), QR(2, 6, 10, 14), QR(3, 7, 11, 15);
    QR(0, 5, 10, 15), QR(1, 6, 11, 12), QR(2, 7, 8, 13), QR(3, 4, 9, 14);
  }
#undef QR
  for (int i = 0; i < 16; i++) {
    uint32_t v = x[i] + in[i];
    out[4 * i] = (uint8_t)v, out[4 * i + 1] = (uint8_t)(v >> 8), out[4 * i + 2] = (uint8_t)(v >> 16), out[4 * i + 3] = (uint8_t)(v >> 24);
  }
}

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// 32-byte key, 12-byte nonce, 32-bit block counter starting at counter.
void chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter, uint8_t *buf, size_t n) {
  uint32_t st[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
  for (int i = 0; i < 8; i++) st[4 + i] = le32(key + 4 * i);
  st[12] = counter;
  for (int i = 0; i < 3; i++) st[13 + i] = le32(nonce + 4 * i);
  uint8_t ks[64];
  for (size_t o = 0; o < n; o += 64) {
    chacha_block(st, ks);
    st[12]++;
    for (size_t i = 0; i < 64 && o + i < n; i++) buf[o + i] ^= ks[i];
  }
}

// ---------------------------------------------------------------- zstd (stored blocks only)

// A zstd frame holding data in raw blocks: no compression, but any zstd decoder reads it. Single
// segment, 4-byte content size, no checksum. Returns the frame length; out needs zstd_raw_bound(n).
size_t zstd_raw_bound(size_t n) { return 4 + 1 + 4 + 3 * (n / 131072 + 1) + n; }

size_t zstd_raw_frame(const void *data, size_t n, uint8_t *out) {
  const uint8_t *p = data;
  size_t         o = 0;
  out[o++] = 0x28, out[o++] = 0xB5, out[o++] = 0x2F, out[o++] = 0xFD;  // magic 0xFD2FB528
  out[o++] = 0xA0;                                                      // FCS 4 bytes, single segment
  for (int i = 0; i < 4; i++) out[o++] = (uint8_t)(n >> (8 * i));
  size_t left = n;
  do {
    size_t   take = left > 131072 ? 131072 : left;
    uint32_t h = (uint32_t)(take << 3) | (left == take ? 1u : 0u);   // block type 0 = raw
    out[o++] = (uint8_t)h, out[o++] = (uint8_t)(h >> 8), out[o++] = (uint8_t)(h >> 16);
    memcpy(out + o, p, take);
    o += take, p += take, left -= take;
  } while (left);
  return o;
}
