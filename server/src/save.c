// Server-side save data (the "save" service). GT7 keeps a player's whole career on the server as JSON
// blobs: blobs[tag][id] = {attr, blob}, one tag per inventory (GarageData, GarageCarData, ...). The game
//  - asks save/get_save_history for {sequence_no, device_id, init_required, download_url, ...};
//  - downloads the save from download_url (S3 in the retail game): save_data {version, params, blobs,
//    event_settings} in a FilterType1 envelope, flagged by "Content-Encoding: type1";
//  - sends its changes with save/put_update_data {sequence_no, device_id, items[{blob {tag, op, id, attr,
//    blob}, attrs, event_settings}]}.
// One file per user in <data_dir>/save/<user_id>.json. With trace = on every upload is also kept in
// save/uploads/ (for working out the blob formats).
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hs.h"

static pthread_mutex_t g_save_lock = PTHREAD_MUTEX_INITIALIZER;

static void save_path(const char *user_id, char *out, size_t n) {
  snprintf(out, n, "%s/save/%s.json", g_cfg.data_dir, user_id);
}

// The stored save, or NULL when the player has none yet.
static json_t *load_save(const char *user_id) {
  char path[600];
  save_path(user_id, path, sizeof(path));
  json_error_t err;
  json_t      *s = json_load_file(path, 0, &err);
  if (!s && access(path, F_OK) == 0) LOGE("save: %s is unreadable (%s), treating the player as new", path, err.text);
  if (s && !json_is_object(s)) {
    json_decref(s);
    s = NULL;
  }
  return s;
}

// Written to a temporary file, flushed, then renamed over the old one: a crash leaves either save.
static int store_save(const char *user_id, json_t *s) {
  char dir[600], path[600], tmp[640];
  snprintf(dir, sizeof(dir), "%s/save", g_cfg.data_dir);
  mkdirs(dir);
  save_path(user_id, path, sizeof(path));
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "w");
  if (!f) {
    LOGE("save: cannot write %s: %s", tmp, strerror(errno));
    return -1;
  }
  int rc = json_dumpf(s, f, JSON_COMPACT);
  if (fflush(f) || fsync(fileno(f))) rc = -1;
  if (fclose(f)) rc = -1;
  if (rc == 0 && rename(tmp, path)) rc = -1;
  if (rc) LOGE("save: storing %s failed: %s", path, strerror(errno));
  return rc;
}

static void keep_upload(const char *user_id, json_int_t seq, const http_req_t *req) {
  char dir[600], path[700];
  snprintf(dir, sizeof(dir), "%s/save/uploads", g_cfg.data_dir);
  mkdirs(dir);
  snprintf(path, sizeof(path), "%s/%s-%06lld.json", dir, user_id, (long long)seq);
  FILE *f = fopen(path, "w");
  if (f) {
    fwrite(req->body, 1, req->body_len, f);
    fclose(f);
  }
}

static void result(http_res_t *res, json_t *r) {
  http_res_json(res, 200, json_pack("{s:o}", "result", r));
}

static const char *str_or(json_t *o, const char *key, const char *dflt) {
  const char *v = json_string_value(json_object_get(o, key));
  return v ? v : dflt;
}

void save_get_history(const char *user_id, http_req_t *req, http_res_t *res) {
  char now[32], url[160];
  iso8601_now(now, sizeof(now));
  snprintf(url, sizeof(url), "http://%s/save_file/%s", g_cfg.patch_domain, user_id);
  pthread_mutex_lock(&g_save_lock);
  json_t *s = load_save(user_id);
  // purpose: 1 or 2 (the parser rejects anything else); 1 = the normal save.
  json_t *h = json_pack("{s:s, s:s, s:s, s:b, s:i, s:I, s:s}", "create_time", s ? str_or(s, "create_time", now) : now,
                        "device_id", s ? str_or(s, "device_id", "") : "", "download_url", url, "init_required", s == NULL,
                        "purpose", 1, "sequence_no", s ? json_integer_value(json_object_get(s, "sequence_no")) : (json_int_t)0,
                        "update_time", s ? str_or(s, "update_time", now) : now);
  LOGI("save: history for %s: %s, sequence %lld", user_id, s ? "stored save" : "new player (init_required)",
       (long long)json_integer_value(json_object_get(h, "sequence_no")));
  json_decref(s);
  pthread_mutex_unlock(&g_save_lock);
  result(res, h);
}

// The save_data document the game downloads; a new player gets one with no blobs.
static json_t *save_document(const char *user_id, json_t *s) {
  char now[32];
  iso8601_now(now, sizeof(now));
  json_t *blobs = s ? json_object_get(s, "blobs") : NULL;
  json_t *doc = json_pack("{s:s, s:{s:s, s:s, s:I, s:s, s:s}, s:O}", "version", "1", "params", "create_time",
                          s ? str_or(s, "create_time", now) : now, "device_id", s ? str_or(s, "device_id", "") : "",
                          "sequence_no", s ? json_integer_value(json_object_get(s, "sequence_no")) : (json_int_t)0,
                          "update_time", s ? str_or(s, "update_time", now) : now, "user_id", user_id, "blobs",
                          blobs ? blobs : json_object());
  json_t *ev = s ? json_object_get(s, "event_settings") : NULL;
  if (ev) json_object_set(doc, "event_settings", ev);
  return doc;
}

void save_download(const char *user_id, http_req_t *req, http_res_t *res) {
  pthread_mutex_lock(&g_save_lock);
  json_t *s = load_save(user_id);
  json_t *doc = save_document(user_id, s);
  json_decref(s);
  pthread_mutex_unlock(&g_save_lock);
  // Plain JSON. The retail S3 object may be a type1 envelope, but the downloader can only read a type1
  // body back in file mode; the patcher makes it decide per response, so a plain body is taken as is.
  char *text = json_dumps(doc, JSON_COMPACT);
  json_decref(doc);
  if (!text) {
    http_res_error(res, 500, "encode_failed", NULL);
    return;
  }
  LOGI("save: download for %s, %zu bytes of JSON", user_id, strlen(text));
  free(res->body);
  res->status = 200;
  res->content_type = "application/json";
  res->body = text;
  res->body_len = strlen(text);
}

// One update_item: a blob change ({tag, op, id, attr, blob}), new summary attrs, or event settings.
static void apply_item(json_t *s, json_t *item, int *sets, int *clears) {
  json_t *b = json_object_get(item, "blob");
  if (json_is_object(b)) {
    const char *tag = str_or(b, "tag", NULL), *id = str_or(b, "id", "0");
    json_t     *op = json_object_get(b, "op");
    const char *ops = json_is_string(op) ? json_string_value(op) : NULL;
    bool        clear = (ops && (!strcmp(ops, "clear") || !strcmp(ops, "delete") || !strcmp(ops, "remove"))) ||
                 (json_is_integer(op) && json_integer_value(op) == 1);
    if (tag) {
      json_t *blobs = json_object_get(s, "blobs");
      if (!blobs) json_object_set_new(s, "blobs", blobs = json_object());
      json_t *ids = json_object_get(blobs, tag);
      if (clear) {
        if (ids) json_object_del(ids, id);
        (*clears)++;
      } else {
        if (!ids) json_object_set_new(blobs, tag, ids = json_object());
        json_t *e = json_object();
        json_t *attr = json_object_get(b, "attr"), *blob = json_object_get(b, "blob");
        if (attr) json_object_set(e, "attr", attr);
        if (blob) json_object_set(e, "blob", blob);
        json_object_set_new(ids, id, e);
        (*sets)++;
      }
    }
  }
  json_t *a = json_object_get(item, "attrs");
  if (json_is_object(a)) json_object_set(s, "attrs", a);
  json_t *ev = json_object_get(item, "event_settings");
  if (json_is_object(ev)) json_object_set(s, "event_settings", ev);
}

void save_put_update(const char *user_id, http_req_t *req, http_res_t *res) {
  json_error_t err;
  json_t      *body = json_loadb(req->body ? req->body : "", req->body_len, 0, &err);
  if (!json_is_object(body)) {
    LOGW("save: put_update_data body is not JSON (%s)", err.text);
    json_decref(body);
    http_res_error(res, 400, "bad_request", "body is not a JSON object");
    return;
  }
  json_int_t seq = json_integer_value(json_object_get(body, "sequence_no"));
  char       now[32];
  iso8601_now(now, sizeof(now));
  pthread_mutex_lock(&g_save_lock);
  if (g_cfg.trace) keep_upload(user_id, seq, req);
  json_t *s = load_save(user_id);
  if (!s) s = json_pack("{s:s, s:o}", "create_time", now, "blobs", json_object());
  int     sets = 0, clears = 0, nitems = 0;
  json_t *items = json_object_get(body, "items");
  if (json_is_array(items)) {
    size_t  i;
    json_t *it;
    json_array_foreach(items, i, it) { apply_item(s, it, &sets, &clears); nitems++; }
  } else if (json_is_object(items)) {
    const char *k;
    json_t     *it;
    json_object_foreach(items, k, it) { apply_item(s, it, &sets, &clears); nitems++; }
  }
  json_object_set_new(s, "sequence_no", json_integer(seq));
  json_t *dev = json_object_get(body, "device_id");
  if (json_is_string(dev)) json_object_set(s, "device_id", dev);
  json_object_set_new(s, "update_time", json_string(now));
  int rc = store_save(user_id, s);
  json_decref(s);
  pthread_mutex_unlock(&g_save_lock);
  json_decref(body);
  LOGI("save: update %lld for %s: %d items, %d blobs set, %d cleared%s", (long long)seq, user_id, nitems, sets, clears,
       rc ? " (NOT STORED)" : "");
  if (rc) http_res_error(res, 500, "storage_failed", "could not store the save");
  else result(res, json_object());
}

void save_reset(const char *user_id, http_req_t *req, http_res_t *res) {
  char path[600], old[640];
  save_path(user_id, path, sizeof(path));
  snprintf(old, sizeof(old), "%s.reset-%lld", path, (long long)now_seconds());
  pthread_mutex_lock(&g_save_lock);
  int rc = rename(path, old);
  pthread_mutex_unlock(&g_save_lock);
  LOGI("save: reset for %s (%s)", user_id, rc ? "there was no save" : "old save kept beside it");
  result(res, json_object());
}
