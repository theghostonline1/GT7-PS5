// The Showcase: everything you share (liveries, decals, helmets and suits, photos, scapes, replays),
// kept on the console in <data_dir>/ugc/. What the 1.710 client does, and what this answers:
//   1. file/get_upload_url {type: 1 (UGC), hash}: the result is a plain string, the URL to upload to.
//   2. The uploader sends the files to that URL in one body: several files back to back (their sizes
//      go in binary_size_list), or one file on its own, maybe compressed. Stored as it comes, with its
//      Content-Type and Content-Encoding.
//   3. ugc/put {type, scope, title, description, tags, keywords, upload_url, suffix_list,
//      binary_size_list, meta, previous}: the body is split into its files and the result is the new
//      common/ugc. An id carries its type (id >> 47 is the UgcType, the client checks it).
//   4. Files come back from ugc_uri's host with the path set to /<type>/<id>/<md5(id + suffix) in
//      hex>_<suffix> (the client replaces ugc_uri's path), the suffix being the file's name (thumb.jpg,
//      edit.json, 2k.dat, ...).
// Lists (ugc/get_list, discover/*, collection/get_list) are pages {"list": [ugc_item], "total": n},
// ugc_item = {ugc, user, item}; item holds the like, share and comment counts.
//
// Numbers the client uses: UgcType 10 car style, 11 helmet, 12 suit, 13 car livery, 14/15 sport
// helmet/suit, 20 scapes, 21 race photo, 22-25 avatar/driver/cover/player photo, 30 decal, 40 replay,
// 41 ranking replay. Status 0 temporary, 1 closed, 2 open, 3 migrated, 9 deleted. Scope 0 public,
// 1 friends, 2 only me. Selection filter 1 cool picks, 2 trending, 3 recent.
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hs.h"

#define TYPE_SHIFT  47
#define LIST_LIMIT  200  // one page holds everything up to this; later pages are empty
#define STATUS_OPEN 2
#define SEQ(id)     ((id) & ((1LL << TYPE_SHIFT) - 1))

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static json_t         *g_db;  // {"next": n, "items": [record], "collection": [id]}

// A record: {"ugc": common/ugc, "files": {suffix: {size, type, encoding}}, "item": counts}.

static void db_path(char *out, size_t n) {
  snprintf(out, n, "%s/ugc/db.json", g_cfg.data_dir);
}

static void db_load(void) {
  if (g_db) return;
  char path[600];
  db_path(path, sizeof(path));
  json_error_t err;
  g_db = json_load_file(path, 0, &err);
  if (!json_is_object(g_db)) {
    if (g_db || access(path, F_OK) == 0) LOGE("ugc: %s is unreadable (%s), starting an empty Showcase", path, err.text);
    json_decref(g_db);
    g_db = json_pack("{s:I, s:[], s:[]}", "next", (json_int_t)1, "items", "collection");
  }
  if (!json_is_array(json_object_get(g_db, "items"))) json_object_set_new(g_db, "items", json_array());
  if (!json_is_array(json_object_get(g_db, "collection"))) json_object_set_new(g_db, "collection", json_array());
}

// Same as the save: a temporary file, flushed, then renamed over the old one.
static void db_store(void) {
  char dir[600], path[600], tmp[640];
  snprintf(dir, sizeof(dir), "%s/ugc", g_cfg.data_dir);
  mkdirs(dir);
  db_path(path, sizeof(path));
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "w");
  if (!f) {
    LOGE("ugc: cannot write %s: %s", tmp, strerror(errno));
    return;
  }
  int rc = json_dumpf(g_db, f, JSON_COMPACT);
  if (fflush(f) || fsync(fileno(f))) rc = -1;
  if (fclose(f)) rc = -1;
  if (rc == 0 && rename(tmp, path)) rc = -1;
  if (rc) LOGE("ugc: storing %s failed: %s", path, strerror(errno));
}

static json_int_t num(json_t *o, const char *key) {
  json_t *v = json_object_get(o, key);
  return json_is_integer(v) ? json_integer_value(v) : json_is_real(v) ? (json_int_t)json_real_value(v) : 0;
}

static const char *str(json_t *o, const char *key) {
  const char *s = json_string_value(json_object_get(o, key));
  return s ? s : "";
}

static json_t *strings_or_empty(json_t *a) {
  json_t *out = json_array(), *v;
  size_t  i;
  json_array_foreach(a, i, v) {
    if (json_is_string(v)) json_array_append(out, v);
  }
  return out;
}

static json_t *record(json_int_t id) {
  json_t *r;
  size_t  i;
  json_array_foreach(json_object_get(g_db, "items"), i, r) {
    if (num(json_object_get(r, "ugc"), "id") == id) return r;
  }
  return NULL;
}

static json_int_t rec_id(json_t *r) { return num(json_object_get(r, "ugc"), "id"); }
static json_int_t rec_type(json_t *r) { return num(json_object_get(r, "ugc"), "type"); }
static json_int_t rec_status(json_t *r) { return num(json_object_get(r, "ugc"), "status"); }
static json_int_t rec_scope(json_t *r) { return num(json_object_get(r, "ugc"), "scope"); }

static json_t *item_json(json_t *r) {
  json_t *c = json_object_get(r, "item");
  char    id[24];
  snprintf(id, sizeof(id), "%lld", (long long)rec_id(r));
  return json_pack("{s:s, s:I, s:I, s:b, s:I, s:b}", "id", id, "comment_count", num(c, "comment_count"),
                   "like_count", num(c, "like_count"), "liked", json_is_true(json_object_get(c, "liked")),
                   "share_count", num(c, "share_count"), "shared", json_is_true(json_object_get(c, "shared")));
}

static json_t *ugc_item_json(json_t *r) {
  return json_pack("{s:o, s:O, s:o}", "item", item_json(r), "ugc", json_object_get(r, "ugc"), "user",
                   api_user_json());
}

// ---------------------------------------------------------------- files
static bool safe_name(const char *s) {
  if (!*s || strlen(s) > 120 || s[0] == '.') return false;
  for (; *s; s++)
    if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' && *s != '-') return false;
  return true;
}

static void upload_path(const char *token, const char *ext, char *out, size_t n) {
  snprintf(out, n, "%s/ugc/uploads/%s%s", g_cfg.data_dir, token, ext);
}

static void file_path(json_int_t id, const char *suffix, char *out, size_t n) {
  snprintf(out, n, "%s/ugc/files/%lld/%s", g_cfg.data_dir, (long long)id, suffix);
}

static int write_file(const char *path, const void *data, size_t n) {
  char tmp[720];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "wb");
  if (!f) return -1;
  int rc = n && fwrite(data, 1, n, f) != n ? -1 : 0;
  if (fflush(f) || fsync(fileno(f))) rc = -1;
  if (fclose(f)) rc = -1;
  if (rc == 0 && rename(tmp, path)) rc = -1;
  return rc;
}

static char *read_file(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  char *buf = NULL;
  long  len = -1;
  if (!fseek(f, 0, SEEK_END) && (len = ftell(f)) >= 0 && !fseek(f, 0, SEEK_SET) && (buf = malloc((size_t)len + 1)) &&
      fread(buf, 1, (size_t)len, f) != (size_t)len)
    len = -1;
  fclose(f);
  if (len < 0) {
    free(buf);
    return NULL;
  }
  *n = (size_t)len;
  return buf;
}

static const char *content_type_for(const char *suffix) {
  const char *dot = strrchr(suffix, '.');
  if (!dot) return "application/octet-stream";
  if (str_ieq(dot, ".jpg") || str_ieq(dot, ".jpeg")) return "image/jpeg";
  if (str_ieq(dot, ".png")) return "image/png";
  if (str_ieq(dot, ".webp")) return "image/webp";
  if (str_ieq(dot, ".svg")) return "image/svg+xml";
  if (str_ieq(dot, ".json")) return "application/json";
  return "application/octet-stream";
}

// memmem, which the PS5 libc doesn't have.
static const char *find(const char *hay, size_t n, const char *needle, size_t nn) {
  for (size_t i = 0; nn && i + nn <= n; i++)
    if (hay[i] == needle[0] && !memcmp(hay + i, needle, nn)) return hay + i;
  return NULL;
}

// The file part of a multipart/form-data body (S3 style POST uploads), else the whole body.
static void multipart_file(const http_req_t *req, const char **data, size_t *n) {
  *data = req->body;
  *n = req->body_len;
  const char *ct = http_header(req, "content-type");
  const char *b = ct ? strstr(ct, "boundary=") : NULL;
  if (!ct || !str_iprefix(ct, "multipart/form-data") || !b) return;
  char delim[200];
  b += strlen("boundary=");
  size_t bl = strcspn(b, ";");
  if (bl && b[0] == '"') b++, bl -= 2;
  if (!bl || bl > 160) return;
  snprintf(delim, sizeof(delim), "--%.*s", (int)bl, b);
  const char *end = req->body + req->body_len, *p = req->body, *best = NULL, *best_end = NULL;
  size_t      dl = strlen(delim);
  while ((p = find(p, (size_t)(end - p), delim, dl))) {
    const char *head = p + dl;
    if (head + 2 > end || !memcmp(head, "--", 2)) break;
    const char *body = find(head, (size_t)(end - head), "\r\n\r\n", 4);
    if (!body) break;
    body += 4;
    const char *next = find(body, (size_t)(end - body), delim, dl);
    if (!next) break;
    // the part with a filename is the file (S3 POST puts it last, after the form fields)
    if (find(head, (size_t)(body - head), "filename=", 9) || !best) {
      best = body;
      best_end = next >= body + 2 ? next - 2 : next;  // drop the CRLF before the delimiter
    }
    p = next;
  }
  if (best) {
    *data = best;
    *n = (size_t)(best_end - best);
  }
}

// PUT or POST <base>/ugc_upload/<token>[/<suffix>]. Answered like S3: 200 and an ETag.
static void h_upload(const char *rest, http_req_t *req, http_res_t *res) {
  char token[80] = "", suffix[128] = "";
  if (sscanf(rest, "%79[0-9a-f]/%127s", token, suffix) < 1 || strlen(token) != 32 ||
      (suffix[0] && !safe_name(suffix))) {
    http_res_error(res, 400, "bad_upload_path", NULL);
    return;
  }
  const char *data;
  size_t      n;
  multipart_file(req, &data, &n);
  char dir[600], path[700], meta[700];
  snprintf(dir, sizeof(dir), "%s/ugc/uploads", g_cfg.data_dir);
  mkdirs(dir);
  char ext[140];
  snprintf(ext, sizeof(ext), "%s%s", suffix[0] ? "." : "", suffix);
  upload_path(token, ext, path, sizeof(path));
  if (write_file(path, data, n)) {
    LOGE("ugc: cannot store the upload %s: %s", path, strerror(errno));
    http_res_error(res, 500, "store_failed", NULL);
    return;
  }
  const char *enc = http_header(req, "content-encoding"), *type = http_header(req, "content-type");
  json_t     *m = json_pack("{s:s, s:s, s:s, s:I}", "suffix", suffix, "type",
                            type && !str_iprefix(type, "multipart/") ? type : "", "encoding", enc ? enc : "", "size",
                            (json_int_t)n);
  snprintf(meta, sizeof(meta), "%s.json", path);
  json_dump_file(m, meta, JSON_COMPACT);
  json_decref(m);
  LOGI("ugc: upload %s%s%s: %zu bytes%s%s", token, suffix[0] ? "/" : "", suffix, n, enc ? ", encoding " : "",
       enc ? enc : "");
  uint8_t h[20];
  sha1(data, n, h);
  http_res_empty(res, 200);
  snprintf(res->extra_headers, sizeof(res->extra_headers),
           "ETag: \"%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\"\r\n", h[0], h[1], h[2], h[3],
           h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
}

// GET /<type>/<id>/<hash>_<suffix> (or under /ugc_file/). A file the uploader never sent falls back to
// one of the same kind (another thumbnail of the same format), then to the only file there is: the
// retail server makes some thumbnail sizes itself.
static void h_file(const char *rest, http_req_t *req, http_res_t *res) {
  long long type = 0, id = 0;
  char      name[200] = "";
  if (sscanf(rest, "%lld/%lld/%199s", &type, &id, name) != 3 || strlen(name) < 34 || name[32] != '_' ||
      !safe_name(name + 33)) {
    http_res_error(res, 404, "not_found", NULL);
    return;
  }
  const char *suffix = name + 33;
  pthread_mutex_lock(&g_lock);
  db_load();
  json_t     *r = record(id), *files = json_object_get(r, "files");
  const char *pick = NULL, *k;
  json_t     *v;
  if (json_object_get(files, suffix)) pick = suffix;
  const char *dot = strrchr(suffix, '.');
  if (!pick && dot && str_iprefix(suffix, "thumb")) {
    json_object_foreach(files, k, v) {
      const char *kd = strrchr(k, '.');
      if (str_iprefix(k, "thumb") && kd && str_ieq(kd, dot)) {
        pick = k;
        break;
      }
    }
  }
  if (!pick && json_object_size(files) == 1) {
    json_object_foreach(files, k, v) pick = k;
  }
  char path[700] = "", encoding[64] = "";
  if (pick && rec_status(r) != 9) {
    file_path(id, pick, path, sizeof(path));
    snprintf(encoding, sizeof(encoding), "%s", str(json_object_get(files, pick), "encoding"));
  }
  pthread_mutex_unlock(&g_lock);
  struct stat st;
  if (!path[0] || stat(path, &st)) {
    LOGW("ugc: no file %s for %lld (type %lld)", suffix, id, type);
    http_res_error(res, 404, "not_found", NULL);
    return;
  }
  free(res->body);
  res->body = NULL;
  res->body_len = 0;
  res->status = 200;
  res->content_type = content_type_for(suffix);
  snprintf(res->file_path, sizeof(res->file_path), "%s", path);
  res->file_size = st.st_size;
  if (encoding[0]) snprintf(res->extra_headers, sizeof(res->extra_headers), "Content-Encoding: %s\r\n", encoding);
}

// The uploaded body for upload_url, split into the files ugc/put lists. 0 when the files are stored.
static int take_upload(json_int_t id, json_t *put, json_t *files) {
  const char *url = str(put, "upload_url"), *t = strstr(url, "/ugc_upload/");
  char        token[40] = "";
  if (!t || sscanf(t + strlen("/ugc_upload/"), "%32[0-9a-f]", token) != 1 || strlen(token) != 32) {
    LOGW("ugc: put without one of our upload URLs (%s)", url);
    return -1;
  }
  char dir[600];
  snprintf(dir, sizeof(dir), "%s/ugc/files/%lld", g_cfg.data_dir, (long long)id);
  mkdirs(dir);
  json_t *suffixes = json_object_get(put, "suffix_list"), *sizes = json_object_get(put, "binary_size_list");
  char    path[700], meta[720], dst[700];
  // files uploaded one by one, to <url>/<suffix>
  int moved = 0;
  for (size_t i = 0; i < json_array_size(suffixes); i++) {
    const char *s = json_string_value(json_array_get(suffixes, i));
    if (!s || !safe_name(s)) continue;
    char ext[140];
    snprintf(ext, sizeof(ext), ".%s", s);
    upload_path(token, ext, path, sizeof(path));
    if (access(path, F_OK)) continue;
    snprintf(meta, sizeof(meta), "%s.json", path);
    json_t *m = json_load_file(meta, 0, NULL);
    file_path(id, s, dst, sizeof(dst));
    if (!rename(path, dst)) {
      json_object_set_new(files, s, json_pack("{s:I, s:s, s:s}", "size", num(m, "size"), "type", str(m, "type"),
                                              "encoding", str(m, "encoding")));
      moved++;
    }
    json_decref(m);
    unlink(meta);
  }
  if (moved) return 0;
  // one body for the whole upload
  upload_path(token, "", path, sizeof(path));
  snprintf(meta, sizeof(meta), "%s.json", path);
  size_t n;
  char  *body = read_file(path, &n);
  if (!body) {
    LOGW("ugc: put for %s, which was never uploaded", token);
    return -1;
  }
  json_t *m = json_load_file(meta, 0, NULL);
  size_t  ns = json_array_size(suffixes), nz = json_array_size(sizes), off = 0, total = 0;
  for (size_t i = 0; i < nz; i++) total += (size_t)json_integer_value(json_array_get(sizes, i));
  int rc = 0;
  if (ns > 1 && nz == ns && total == n) {
    for (size_t i = 0; i < ns && !rc; i++) {
      const char *s = json_string_value(json_array_get(suffixes, i));
      size_t      len = (size_t)json_integer_value(json_array_get(sizes, i));
      if (!s || !safe_name(s)) continue;
      file_path(id, s, dst, sizeof(dst));
      rc = write_file(dst, body + off, len);
      off += len;
      if (!rc) json_object_set_new(files, s, json_pack("{s:I, s:s, s:s}", "size", (json_int_t)len, "type", "",
                                                       "encoding", ""));
    }
  } else {
    // one file, kept with the encoding it came with
    const char *s = ns ? json_string_value(json_array_get(suffixes, 0)) : NULL;
    if (!s || !safe_name(s)) s = "data";
    if (ns > 1 || (nz && total != n))
      LOGW("ugc: %zu suffixes, %zu sizes (%zu bytes) for a %zu byte upload, kept as one file %s", ns, nz, total, n, s);
    file_path(id, s, dst, sizeof(dst));
    rc = write_file(dst, body, n);
    if (!rc) json_object_set_new(files, s, json_pack("{s:I, s:s, s:s}", "size", (json_int_t)n, "type", str(m, "type"),
                                                     "encoding", str(m, "encoding")));
  }
  free(body);
  json_decref(m);
  if (!rc) {
    unlink(path);
    unlink(meta);
  }
  return rc;
}

// ---------------------------------------------------------------- lists
typedef bool (*match_fn)(json_t *r, json_t *req);

static json_t *page(match_fn match, json_t *q, int sort, bool items) {
  json_t *list = json_array(), *r;
  size_t  i, total = 0;
  json_t *picked = json_array();
  json_array_foreach(json_object_get(g_db, "items"), i, r) {
    if (match(r, q)) json_array_append(picked, r);
  }
  // newest first; trending and cool picks by likes, downloads and shares, then newest
  size_t n = json_array_size(picked);
  for (size_t a = 1; a < n; a++) {
    for (size_t b = a; b > 0; b--) {
      json_t    *x = json_array_get(picked, b - 1), *y = json_array_get(picked, b);
      json_t    *cx = json_object_get(x, "item"), *cy = json_object_get(y, "item");
      json_int_t sx = num(cx, "like_count") * 4 + num(cx, "download_count") * 2 + num(cx, "share_count");
      json_int_t sy = num(cy, "like_count") * 4 + num(cy, "download_count") * 2 + num(cy, "share_count");
      bool       swap = sort == 3 || sx == sy ? SEQ(rec_id(x)) < SEQ(rec_id(y)) : sx < sy;
      if (!swap) break;
      json_incref(x);
      json_array_set(picked, b - 1, y);
      json_array_set_new(picked, b, x);
    }
  }
  json_int_t want = num(q, "page");
  json_array_foreach(picked, i, r) {
    total++;
    if (want == 0 && json_array_size(list) < LIST_LIMIT)
      json_array_append_new(list, items ? ugc_item_json(r) : json_incref(json_object_get(r, "ugc")));
  }
  json_decref(picked);
  return json_pack("{s:o, s:I}", "list", list, "total", (json_int_t)total);
}

static bool in_numbers(json_t *list, json_int_t v) {
  json_t *x;
  size_t  i;
  if (!json_array_size(list)) return true;
  json_array_foreach(list, i, x) {
    if (json_integer_value(x) == v) return true;
  }
  return false;
}

static bool has_all_tags(json_t *r, json_t *tags) {
  json_t *t, *have = json_object_get(json_object_get(r, "ugc"), "tags");
  size_t  i, j;
  json_array_foreach(tags, i, t) {
    bool found = false;
    json_t *h;
    json_array_foreach(have, j, h) {
      if (json_is_string(t) && json_is_string(h) && str_ieq(json_string_value(t), json_string_value(h))) found = true;
    }
    if (!found) return false;
  }
  return true;
}

// Discover types are the UgcTypes the Showcase browses (0 = all); the variants of a kind come along.
static bool discover_type(json_int_t want, json_int_t type) {
  if (want == 0) return type != 41;
  if (want == 10) return type == 10 || type == 13;
  if (want == 11) return type == 11 || type == 14;
  if (want == 12) return type == 12 || type == 15;
  if (want == 21) return type >= 21 && type <= 25;
  if (want == 40) return type == 40 || type == 41;
  return want == type;
}

static bool shown(json_t *r) { return rec_status(r) == STATUS_OPEN && rec_scope(r) == 0; }

static bool m_mine(json_t *r, json_t *q) {
  json_int_t st = rec_status(r);
  return (st == 1 || st == STATUS_OPEN) && in_numbers(json_object_get(q, "type_list"), rec_type(r)) &&
         in_numbers(json_object_get(q, "scope_list"), rec_scope(r)) && has_all_tags(r, json_object_get(q, "tags"));
}

static bool m_selection(json_t *r, json_t *q) { return shown(r) && discover_type(num(q, "type"), rec_type(r)); }

static bool contains_ci(const char *hay, const char *needle) {
  size_t n = strlen(needle);
  if (!n) return true;
  for (; *hay; hay++)
    if (!strncasecmp(hay, needle, n)) return true;
  return false;
}

static bool m_search(json_t *r, json_t *q) {
  json_t     *u = json_object_get(r, "ugc");
  const char *text = str(q, "text");
  if (!shown(r) || !discover_type(num(q, "type"), rec_type(r)) || !has_all_tags(r, json_object_get(q, "tags")))
    return false;
  if (text[0] && !contains_ci(str(u, "title"), text) && !contains_ci(str(u, "description"), text) &&
      !contains_ci(str(json_object_get(u, "author"), "name"), text))
    return false;
  json_t *kw = json_object_get(q, "keywords"), *k, *have = json_object_get(u, "keywords"), *h;
  size_t  i, j;
  json_array_foreach(kw, i, k) {
    bool found = false;
    json_array_foreach(have, j, h) {
      if (json_is_string(k) && json_is_string(h) && str_ieq(json_string_value(k), json_string_value(h))) found = true;
    }
    if (!found) return false;
  }
  return true;
}

static bool m_replay(json_t *r, json_t *q) {
  json_int_t t = rec_type(r);
  return shown(r) && (t == 40 || t == 41) && has_all_tags(r, json_object_get(q, "tags"));
}

static bool m_collection(json_t *r, json_t *q) {
  json_t *id;
  size_t  i;
  if (rec_status(r) == 9 || !discover_type(num(q, "type"), rec_type(r))) return false;
  json_array_foreach(json_object_get(g_db, "collection"), i, id) {
    if (json_integer_value(id) == rec_id(r)) return true;
  }
  return false;
}

static bool m_none(json_t *r, json_t *q) { return false; }

// ---------------------------------------------------------------- routes
static void ok(http_res_t *res, json_t *result) {
  http_res_json(res, 200, json_pack("{s:o}", "result", result ? result : json_object()));
}

static json_int_t body_id(json_t *b, const char *key) {
  json_t *v = json_object_get(b, key);
  if (json_is_string(v)) return strtoll(json_string_value(v), NULL, 10);
  return num(b, key);
}

static void put(json_t *b, http_res_t *res) {
  json_int_t type = num(b, "type"), scope = num(b, "scope");
  if (type < 10 || type > 41 || !((0xc010fc3fULL >> (type - 10)) & 1)) {
    LOGW("ugc: put with unknown type %lld", (long long)type);
    http_res_error(res, 400, "bad_type", NULL);
    return;
  }
  if (scope < 0 || scope > 2) scope = 0;
  json_int_t seq = num(g_db, "next");
  json_object_set_new(g_db, "next", json_integer(seq + 1));
  json_int_t id = (type << TYPE_SHIFT) | seq;
  char       now[32];
  iso8601_now(now, sizeof(now));
  json_t *author = json_object_get(b, "author");
  json_t *u = json_pack("{s:I, s:s, s:I, s:I, s:I, s:s, s:s, s:o, s:o, s:[], s:{s:s, s:b, s:s, s:s}, s:s, s:s}",
                        "id", id, "user_id", api_user_id(), "type", type, "status", (json_int_t)STATUS_OPEN, "scope",
                        scope, "title", str(b, "title"), "description", str(b, "description"), "tags",
                        strings_or_empty(json_object_get(b, "tags")), "keywords",
                        strings_or_empty(json_object_get(b, "keywords")), "hidden_list", "author", "name",
                        str(author, "name")[0] ? str(author, "name") : api_online_id(), "is_official",
                        json_is_true(json_object_get(author, "is_official")), "user_id", api_user_id(),
                        "np_account_id", api_account_id(), "create_time", now, "update_time", now);
  if (json_is_object(json_object_get(b, "meta"))) json_object_set(u, "meta", json_object_get(b, "meta"));
  json_t *files = json_object();
  take_upload(id, b, files);
  json_t *rec = json_pack("{s:o, s:o, s:{s:I, s:I, s:I, s:I, s:b, s:b}}", "ugc", u, "files", files, "item",
                          "like_count", (json_int_t)0, "share_count", (json_int_t)0, "comment_count", (json_int_t)0,
                          "download_count", (json_int_t)0, "liked", 0, "shared", 0);
  // a new version of an earlier upload replaces it
  json_t *prev = record(num(json_object_get(b, "previous"), "id"));
  if (prev) json_object_set_new(json_object_get(prev, "ugc"), "status", json_integer(3));
  json_array_append_new(json_object_get(g_db, "items"), rec);
  db_store();
  LOGI("ugc: put %lld (type %lld, scope %lld, %zu files) \"%s\"", (long long)id, (long long)type, (long long)scope,
       json_object_size(files), str(b, "title"));
  ok(res, json_incref(u));
}

static void open_ugc(json_t *b, http_res_t *res) {
  json_t *r = record(body_id(b, "id"));
  if (!r) {
    http_res_error(res, 404, "ugc_not_found", NULL);
    return;
  }
  json_t *u = json_object_get(r, "ugc");
  json_int_t scope = num(b, "scope");
  json_object_set_new(u, "scope", json_integer(scope >= 0 && scope <= 2 ? scope : 0));
  json_object_set_new(u, "status", json_integer(STATUS_OPEN));
  if (json_is_string(json_object_get(b, "title"))) json_object_set(u, "title", json_object_get(b, "title"));
  if (json_is_string(json_object_get(b, "description")))
    json_object_set(u, "description", json_object_get(b, "description"));
  if (json_is_array(json_object_get(b, "tags")))
    json_object_set_new(u, "tags", strings_or_empty(json_object_get(b, "tags")));
  if (json_is_array(json_object_get(b, "keywords")))
    json_object_set_new(u, "keywords", strings_or_empty(json_object_get(b, "keywords")));
  char now[32];
  iso8601_now(now, sizeof(now));
  json_object_set_new(u, "update_time", json_string(now));
  db_store();
  ok(res, json_incref(u));
}

static void delete_ugc(json_t *b, http_res_t *res) {
  json_int_t id = body_id(b, "id");
  json_t    *r = record(id);
  if (r) {
    json_object_set_new(json_object_get(r, "ugc"), "status", json_integer(9));
    const char *k;
    json_t     *v;
    char        path[700];
    json_object_foreach(json_object_get(r, "files"), k, v) {
      file_path(id, k, path, sizeof(path));
      unlink(path);
    }
    snprintf(path, sizeof(path), "%s/ugc/files/%lld", g_cfg.data_dir, (long long)id);
    rmdir(path);
    json_object_set_new(r, "files", json_object());
    db_store();
  }
  ok(res, NULL);
}

static json_t *ugc_list_by_ids(json_t *ids) {
  json_t *out = json_array(), *x;
  size_t  i;
  json_array_foreach(ids, i, x) {
    json_t *r = record(json_is_string(x) ? strtoll(json_string_value(x), NULL, 10) : json_integer_value(x));
    if (r && rec_status(r) != 9) json_array_append(out, json_object_get(r, "ugc"));
  }
  return out;
}

static json_t *inspect(json_t *ids) {
  json_t *out = json_array(), *x;
  size_t  i;
  json_array_foreach(ids, i, x) {
    json_int_t id = json_integer_value(x);
    json_t    *r = record(id);
    json_array_append_new(out, json_pack("{s:I, s:b, s:b}", "id", id, "exists", r && rec_status(r) != 9, "hidden", 0));
  }
  return out;
}

static void collection(json_t *b, bool add) {
  json_int_t id = body_id(b, "id");
  json_t    *c = json_object_get(g_db, "collection"), *x;
  size_t     i;
  json_array_foreach(c, i, x) {
    if (json_integer_value(x) == id) {
      if (!add) json_array_remove(c, i);
      db_store();
      return;
    }
  }
  if (add && record(id)) json_array_append_new(c, json_integer(id));
  db_store();
}

static json_t *collection_ids(json_t *b) {
  json_t *out = json_array(), *x;
  size_t  i;
  json_array_foreach(json_object_get(g_db, "collection"), i, x) {
    json_t *r = record(json_integer_value(x));
    if (r && rec_status(r) != 9 && discover_type(num(b, "type"), rec_type(r))) json_array_append(out, x);
  }
  return out;
}

// item/*: one item per shared thing, the item id being the ugc id in decimal.
static json_t *item_counts(json_t *b) {
  json_t *r = record(body_id(b, "item_id"));
  return r ? json_object_get(r, "item") : NULL;
}

static void bump(json_t *c, const char *count, const char *flag, int by) {
  if (!c) return;
  json_int_t v = num(c, count) + by;
  json_object_set_new(c, count, json_integer(v < 0 ? 0 : v));
  if (flag) json_object_set_new(c, flag, json_boolean(by > 0));
  db_store();
}

bool ugc_handle(http_req_t *req, http_res_t *res) {
  const char *p = req->path;
  if (str_iprefix(p, "/ugc_upload/")) {
    if (!strcmp(req->method, "PUT") || !strcmp(req->method, "POST")) h_upload(p + strlen("/ugc_upload/"), req, res);
    else http_res_error(res, 405, "method_not_allowed", NULL);
    return true;
  }
  if (str_iprefix(p, "/ugc_file/")) {
    h_file(p + strlen("/ugc_file/"), req, res);
    return true;
  }
  long long t, i;
  char      c;
  if (sscanf(p, "/%lld/%lld/%c", &t, &i, &c) == 3 && t >= 10 && t <= 41 && (i >> TYPE_SHIFT) == t) {
    h_file(p + 1, req, res);
    return true;
  }
  if (str_iprefix(p, "/static/discover/hot_keywords/")) {
    ok(res, json_array());
    return true;
  }
  if (!str_iprefix(p, "/ugc/") && !str_iprefix(p, "/discover/") && !str_iprefix(p, "/collection/") &&
      !str_iprefix(p, "/item/") && !str_ieq(p, "/file/get_upload_url"))
    return false;

  json_t *b = json_loadb(req->body, req->body_len, 0, NULL);
  if (!json_is_object(b)) {
    json_decref(b);
    b = json_object();
  }
  if (str_ieq(p, "/file/get_upload_url")) {
    char token[33];
    random_hex(token, 16);
    char url[160];
    snprintf(url, sizeof(url), "http://%s/ugc_upload/%s", g_cfg.patch_domain, token);
    if (num(b, "type") != 1) LOGW("ugc: upload URL for type %lld (not UGC)", (long long)num(b, "type"));
    ok(res, json_string(url));
    json_decref(b);
    return true;
  }

  pthread_mutex_lock(&g_lock);
  db_load();
  if (str_ieq(p, "/ugc/put")) put(b, res);
  else if (str_ieq(p, "/ugc/open")) open_ugc(b, res);
  else if (str_ieq(p, "/ugc/delete")) delete_ugc(b, res);
  else if (str_ieq(p, "/ugc/get") || str_ieq(p, "/ugc/get_ugc")) {
    json_t *r = record(body_id(b, "id"));
    if (r && rec_status(r) != 9) ok(res, json_incref(json_object_get(r, "ugc")));
    else http_res_error(res, 404, "ugc_not_found", NULL);
  } else if (str_ieq(p, "/ugc/get_list")) ok(res, page(m_mine, b, 3, true));
  else if (str_ieq(p, "/ugc/get_list_by_ids")) ok(res, ugc_list_by_ids(json_object_get(b, "ids")));
  else if (str_ieq(p, "/ugc/inspect")) ok(res, inspect(json_object_get(b, "ids")));
  else if (str_ieq(p, "/discover/get_selection")) ok(res, page(m_selection, b, (int)num(b, "filter"), true));
  else if (str_ieq(p, "/discover/search_ugc")) ok(res, page(m_search, b, 3, true));
  else if (str_ieq(p, "/discover/search_replay")) ok(res, page(m_replay, b, 3, false));
  else if (str_ieq(p, "/discover/get_following")) ok(res, page(m_none, b, 3, true));
  else if (str_ieq(p, "/discover/get_hot_users") || str_ieq(p, "/discover/get_hot_keywords") ||
           str_ieq(p, "/discover/get_ugc_hot_keywords"))
    ok(res, json_array());
  else if (str_ieq(p, "/collection/add")) { collection(b, true); ok(res, NULL); }
  else if (str_ieq(p, "/collection/delete")) { collection(b, false); ok(res, NULL); }
  else if (str_ieq(p, "/collection/get_list")) ok(res, page(m_collection, b, 3, true));
  else if (str_ieq(p, "/collection/get_id_list")) ok(res, collection_ids(b));
  else if (str_ieq(p, "/item/get_item")) {
    json_t     *r = record(body_id(b, "item_id"));
    const char *id = str(b, "item_id");
    ok(res, r ? item_json(r)
              : json_pack("{s:s, s:i, s:i, s:b, s:i, s:b}", "id", id, "comment_count", 0, "like_count", 0, "liked", 0,
                          "share_count", 0, "shared", 0));
  } else if (str_ieq(p, "/item/post_like")) { bump(item_counts(b), "like_count", "liked", 1); ok(res, NULL); }
  else if (str_ieq(p, "/item/delete_like")) { bump(item_counts(b), "like_count", "liked", -1); ok(res, NULL); }
  else if (str_ieq(p, "/item/post_share")) { bump(item_counts(b), "share_count", "shared", 1); ok(res, NULL); }
  else if (str_ieq(p, "/item/increase_download_count")) {
    bump(item_counts(b), "download_count", NULL, 1);
    ok(res, NULL);
  }
  else if (str_ieq(p, "/item/get_acted_friends")) ok(res, json_pack("{s:[], s:[]}", "like_friends", "share_friends"));
  else if (str_ieq(p, "/item/get_liked_users") || str_ieq(p, "/item/get_shared_users"))
    ok(res, json_pack("{s:[], s:i}", "list", "total", 0));
  else if (str_ieq(p, "/item/get_comment_list")) ok(res, json_array());
  else ok(res, NULL);
  pthread_mutex_unlock(&g_lock);
  json_decref(b);
  return true;
}

// stats/get social: how many things of each kind you've shared, and their likes.
void ugc_social_counts(json_t *social) {
  static const struct {
    const char *kind;
    int         lo, hi;
  } KINDS[] = {{"car_style", 10, 13}, {"helmet", 11, 14}, {"suit", 12, 15}, {"photo", 20, 25}, {"decal", 30, 30},
               {"replay", 40, 41}};
  pthread_mutex_lock(&g_lock);
  db_load();
  for (size_t k = 0; k < sizeof(KINDS) / sizeof(KINDS[0]); k++) {
    json_int_t open = 0, shared = 0, liked = 0;
    json_t    *r;
    size_t     i;
    json_array_foreach(json_object_get(g_db, "items"), i, r) {
      json_int_t t = rec_type(r);
      bool       kind = k == 0 ? (t == 10 || t == 13)
                    : k == 1 ? (t == 11 || t == 14)
                    : k == 2 ? (t == 12 || t == 15)
                             : (t >= KINDS[k].lo && t <= KINDS[k].hi);
      if (!kind || rec_status(r) != STATUS_OPEN) continue;
      shared++;
      if (rec_scope(r) == 0) open++;
      liked += num(json_object_get(r, "item"), "like_count");
    }
    json_object_set_new(social, KINDS[k].kind,
                        json_pack("{s:I, s:I, s:I}", "liked_count", liked, "open_count", open, "shared_count", shared));
  }
  pthread_mutex_unlock(&g_lock);
}
