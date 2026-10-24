// The push channel. Right after auth/sign_in the game opens a WebSocket to the API host,
// wss://channel.<domain>/ in the retail game; the patcher makes it ws://<patch_domain>/ so it lands here.
// If it cannot open, login fails (CE-2107xx), signs out and retries.
//
// Messages are text frames. One that starts with '{' is plain JSON; anything else is base64 of a
// "FilterType1" envelope: a 0x30-byte header (01 01 flags 00, a 12-byte nonce at +4, a 32-byte MAC at
// +0x10) and a ChaCha20 body. The two keys are built by the game at run time; the patcher reads them out
// of the game's memory (channel_set_keys).
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "hs.h"

#define WS_MAX_MESSAGE (4 * 1024 * 1024)
#define WS_PING_S      30
#define FILTER_HDR     0x30

static pthread_mutex_t g_key_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t         g_enc_key[64], g_mac_key[64];
static size_t          g_enc_n, g_mac_n;

void channel_set_keys(const uint8_t *enc, size_t en, const uint8_t *mac, size_t mn) {
  pthread_mutex_lock(&g_key_lock);
  g_enc_n = en <= sizeof(g_enc_key) ? en : 0;
  g_mac_n = mn <= sizeof(g_mac_key) ? mn : 0;
  memcpy(g_enc_key, enc, g_enc_n);
  memcpy(g_mac_key, mac, g_mac_n);
  pthread_mutex_unlock(&g_key_lock);
}

// Seals plain into a FilterType1 envelope (malloc'd into *out). The keys come from the running game, so
// a request that arrives before the patcher has read them waits up to wait_ms. 0 ok, -1 no keys/memory.
int filter1_seal(const void *plain, size_t n, uint8_t **out, size_t *on, int wait_ms) {
  return filter1_seal_ex(plain, n, out, on, wait_ms, true);
}

int filter1_seal_ex(const void *plain, size_t n, uint8_t **out, size_t *on, int wait_ms, bool zstd) {
  uint8_t ek[64], mk[64];
  size_t  en = 0, mn = 0;
  for (int waited = 0;; waited += 50) {
    pthread_mutex_lock(&g_key_lock);
    en = g_enc_n, mn = g_mac_n;
    memcpy(ek, g_enc_key, en);
    memcpy(mk, g_mac_key, mn);
    pthread_mutex_unlock(&g_key_lock);
    if (en == 32 && mn) break;
    if (waited >= wait_ms) return -1;
    usleep(50 * 1000);
  }
  // Body = ChaCha20(zstd frame of the plaintext), or of the plaintext itself with header[2] bit 7 set.
  uint8_t *m = malloc(FILTER_HDR + zstd_raw_bound(n));
  if (!m) return -1;
  memset(m, 0, FILTER_HDR);
  m[0] = 1;  // filter type 1
  m[1] = 1;  // version 1
  m[2] = zstd ? 0 : 0x80;
  arc4random_buf(m + 4, 12);
  size_t bn = zstd ? zstd_raw_frame(plain, n, m + FILTER_HDR) : (memcpy(m + FILTER_HDR, plain, n), n);
  chacha20_xor(ek, m + 4, 0, m + FILTER_HDR, bn);
  hmac_sha256(mk, mn, m + FILTER_HDR, bn, m + 0x10);
  *out = m;
  *on = FILTER_HDR + bn;
  return 0;
}

static void hex(const uint8_t *p, size_t n, char *out) {
  for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]);
  out[2 * n] = '\0';
}

// ---------------------------------------------------------------- framing

typedef struct {
  int    fd;
  char  *buf;
  size_t len, cap;
  char   peer[64];
} ws_t;

static int send_all(int fd, const void *p, size_t n) {
  const char *c = p;
  while (n > 0) {
    ssize_t w = send(fd, c, n, 0);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return -1;
    c += w;
    n -= (size_t)w;
  }
  return 0;
}

static int ws_send(ws_t *w, int opcode, const void *data, size_t n) {
  uint8_t h[10];
  size_t  hn = 2;
  h[0] = (uint8_t)(0x80 | opcode);
  if (n < 126) h[1] = (uint8_t)n;
  else if (n < 65536) h[1] = 126, h[2] = (uint8_t)(n >> 8), h[3] = (uint8_t)n, hn = 4;
  else {
    h[1] = 127, hn = 10;
    for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i));
  }
  return send_all(w->fd, h, hn) || (n && send_all(w->fd, data, n)) ? -1 : 0;
}

// Ensures len >= need. 0 ok, -1 closed/error, 1 receive timeout (nothing lost).
static int ws_fill(ws_t *w, size_t need) {
  while (w->len < need) {
    if (need > w->cap) {
      size_t nc = w->cap ? w->cap : 16384;
      while (nc < need) nc *= 2;
      char *nb = realloc(w->buf, nc);
      if (!nb) return -1;
      w->buf = nb, w->cap = nc;
    }
    ssize_t r = recv(w->fd, w->buf + w->len, w->cap - w->len, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
    if (r <= 0) return -1;
    w->len += (size_t)r;
  }
  return 0;
}

// One frame: 0 ok (opcode, fin, payload malloc'd), -1 closed, 1 timeout before a frame started.
static int ws_frame(ws_t *w, int *opcode, bool *fin, uint8_t **payload, size_t *n) {
  int r;
  if ((r = ws_fill(w, 2))) return r;
  uint8_t *p = (uint8_t *)w->buf;
  *fin = p[0] & 0x80;
  *opcode = p[0] & 0x0F;
  bool     masked = p[1] & 0x80;
  uint64_t len = p[1] & 0x7F;
  size_t   hn = 2;
  if (len == 126) hn = 4;
  else if (len == 127) hn = 10;
  hn += masked ? 4 : 0;
  while ((r = ws_fill(w, hn)) == 1) {}
  if (r) return -1;
  p = (uint8_t *)w->buf;
  if (len == 126) len = (uint64_t)p[2] << 8 | p[3];
  else if (len == 127) {
    len = 0;
    for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i];
  }
  if (len > WS_MAX_MESSAGE) return -1;
  while ((r = ws_fill(w, hn + (size_t)len)) == 1) {}
  if (r) return -1;
  p = (uint8_t *)w->buf;
  uint8_t *out = malloc((size_t)len + 1);
  if (!out) return -1;
  const uint8_t *mask = masked ? p + hn - 4 : NULL;
  for (uint64_t i = 0; i < len; i++) out[i] = p[hn + i] ^ (mask ? mask[i & 3] : 0);
  out[len] = 0;
  memmove(w->buf, w->buf + hn + len, w->len - hn - (size_t)len);
  w->len -= hn + (size_t)len;
  *payload = out;
  *n = (size_t)len;
  return 0;
}

// ---------------------------------------------------------------- messages

// Logs a FilterType1 envelope and, with the keys, its plaintext. Which MAC construction the game uses is
// not known yet: every candidate is checked and the match logged.
static void log_envelope(const char *dir, const uint8_t *m, size_t n) {
  char hx[2 * FILTER_HDR + 1];
  hex(m, n < FILTER_HDR ? n : FILTER_HDR, hx);
  LOGI("channel %s: envelope %zu bytes, header %s", dir, n, hx);
  api_traffic_note("WS %s envelope %zu bytes header %s", dir, n, hx);
  if (n < FILTER_HDR || m[0] != 1 || m[1] != 1) return;
  pthread_mutex_lock(&g_key_lock);
  uint8_t ek[64], mk[64];
  size_t  en = g_enc_n, mn = g_mac_n;
  memcpy(ek, g_enc_key, en);
  memcpy(mk, g_mac_key, mn);
  pthread_mutex_unlock(&g_key_lock);
  if (en != 32) {
    LOGW("channel: no channel keys from the game yet (%zu bytes), cannot decrypt", en);
    return;
  }
  size_t   bn = n - FILTER_HDR;
  uint8_t *body = malloc(bn + 1);
  if (!body) return;
  if (mn) {
    struct { const char *what; const uint8_t *p; size_t n; } cand[] = {
        {"body", m + FILTER_HDR, bn}, {"hdr16+body", m, 0}, {"nonce+body", m + 4, 0}};
    uint8_t tmp[32];
    for (size_t k = 0; k < sizeof(cand) / sizeof(cand[0]); k++) {
      const uint8_t *src = cand[k].p;
      size_t         sn = cand[k].n;
      uint8_t       *joined = NULL;
      if (k == 1 || k == 2) {
        size_t pre = k == 1 ? 16 : 12;
        joined = malloc(pre + bn);
        if (!joined) continue;
        memcpy(joined, k == 1 ? m : m + 4, pre);
        memcpy(joined + pre, m + FILTER_HDR, bn);
        src = joined, sn = pre + bn;
      }
      hmac_sha256(mk, mn, src, sn, tmp);
      if (!memcmp(tmp, m + 0x10, 32)) LOGI("channel %s: MAC = HMAC-SHA256(mac key, %s)", dir, cand[k].what);
      free(joined);
    }
  }
  for (uint32_t ctr = 0; ctr < 2; ctr++) {
    memcpy(body, m + FILTER_HDR, bn);
    chacha20_xor(ek, m + 4, ctr, body, bn);
    body[bn] = 0;
    if (bn && (body[0] == '{' || body[0] == '[')) {
      LOGI("channel %s (counter %u): %.*s", dir, ctr, (int)(bn > 1500 ? 1500 : bn), body);
      api_traffic_note("WS %s plaintext (ctr %u) %.*s", dir, ctr, (int)(bn > 8000 ? 8000 : bn), body);
      free(body);
      return;
    }
  }
  char bx[2 * 48 + 1];
  memcpy(body, m + FILTER_HDR, bn);
  chacha20_xor(ek, m + 4, 0, body, bn);
  hex(body, bn < 48 ? bn : 48, bx);
  LOGW("channel %s: decrypted body is not JSON (flags %02x), first bytes %s", dir, m[2], bx);
  free(body);
}

static void on_text(ws_t *w, const uint8_t *p, size_t n) {
  if (n && p[0] == '{') {
    LOGI("channel <- %.*s", (int)(n > 1500 ? 1500 : n), p);
    api_traffic_note("WS <- %.*s", (int)(n > 8000 ? 8000 : n), p);
    return;
  }
  uint8_t *raw = malloc(n + 1);
  long     rn = raw ? base64_decode((const char *)p, n, raw) : -1;
  if (rn < 0) {
    LOGW("channel <- text that is neither JSON nor base64 (%zu bytes): %.*s", n, (int)(n > 200 ? 200 : n), p);
    api_traffic_note("WS <- raw %.*s", (int)(n > 2000 ? 2000 : n), p);
  } else {
    log_envelope("<-", raw, (size_t)rn);
  }
  free(raw);
}

// ---------------------------------------------------------------- connection

void channel_serve(int fd, const char *pre, size_t npre, const http_req_t *req) {
  const char *key = http_header(req, "Sec-WebSocket-Key");
  const char *proto = http_header(req, "Sec-WebSocket-Protocol");
  {
    char hdrs[2048];
    size_t o = 0;
    for (int i = 0; i < req->nheaders && o < sizeof(hdrs) - 1; i++)
      o += (size_t)snprintf(hdrs + o, sizeof(hdrs) - o, "%s%s: %s", i ? " | " : "", req->headers[i].name,
                            req->headers[i].value);
    LOGI("channel: %s opens %s %s (%s)", req->peer, req->method, req->target, hdrs);
    api_traffic_note("WS open %s %s | %s", req->method, req->target, hdrs);
  }
  if (!key) {
    static const char bad[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send_all(fd, bad, sizeof(bad) - 1);
    LOGW("channel: upgrade without Sec-WebSocket-Key");
    return;
  }
  char    cat[128], accept[32];
  uint8_t dig[20];
  snprintf(cat, sizeof(cat), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
  sha1(cat, strlen(cat), dig);
  base64_encode(dig, 20, accept);
  char resp[512], protohdr[160] = "";
  if (proto) {
    size_t pl = strcspn(proto, ", ");
    snprintf(protohdr, sizeof(protohdr), "Sec-WebSocket-Protocol: %.*s\r\n", (int)pl, proto);
  }
  int rn = snprintf(resp, sizeof(resp),
                    "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: %s\r\n%s\r\n",
                    accept, protohdr);
  if (send_all(fd, resp, (size_t)rn)) return;

  ws_t w = {.fd = fd};
  snprintf(w.peer, sizeof(w.peer), "%s", req->peer);
  if (npre) {
    w.buf = malloc(npre);
    if (!w.buf) return;
    memcpy(w.buf, pre, npre);
    w.len = w.cap = npre;
  }
  struct timeval tv = {WS_PING_S, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  uint8_t *msg = NULL;
  size_t   mlen = 0;
  int      mop = 0, frames = 0;
  for (;;) {
    int      op;
    bool     fin;
    uint8_t *p;
    size_t   n;
    int      r = ws_frame(&w, &op, &fin, &p, &n);
    if (r == 1) {  // idle: keep the connection warm
      if (ws_send(&w, 9, "gt7", 3)) break;
      continue;
    }
    if (r) break;
    frames++;
    if (op == 8) {
      unsigned code = n >= 2 ? (unsigned)p[0] << 8 | p[1] : 0;
      LOGI("channel: %s closed the channel (code %u%s%.*s)", w.peer, code, n > 2 ? ", " : "", (int)(n > 2 ? n - 2 : 0),
           n > 2 ? (const char *)p + 2 : "");
      ws_send(&w, 8, p, n >= 2 ? 2 : 0);
      free(p);
      break;
    }
    if (op == 9) {
      ws_send(&w, 10, p, n);
      free(p);
      continue;
    }
    if (op == 10) {
      free(p);
      continue;
    }
    // Data frames, possibly fragmented (continuation opcode 0).
    if (op != 0) mop = op, mlen = 0;
    uint8_t *nm = realloc(msg, mlen + n + 1);
    if (!nm) { free(p); break; }
    msg = nm;
    memcpy(msg + mlen, p, n);
    mlen += n;
    msg[mlen] = 0;
    free(p);
    if (!fin) continue;
    if (mop == 1) on_text(&w, msg, mlen);
    else log_envelope("<- (binary)", msg, mlen);
    mlen = 0;
  }
  LOGI("channel: %s gone after %d frames", w.peer, frames);
  api_traffic_note("WS closed after %d frames", frames);
  free(msg);
  free(w.buf);
}
