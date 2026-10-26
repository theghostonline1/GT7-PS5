// The game's delivery files (static_file_uri + delivery/data/<file>), which the retail game downloads
// from PDI's delivery network. That network turns the console away, so they come from here:
//   - any file in <data_dir>/content/delivery/data/ is served as it is;
//   - shop_info/<yyyymmdd>.json (dealership stock) and trade_in/<yyyymmdd>.json (legend car price
//     history) are built from a car catalog, see below;
//   - hotevents/<yyyymmdd>.json (weekly challenges) and seasonalcc/schedule.json (seasonal café menus)
//     are valid schedules with nothing on them;
//   - anything else is a 404, which the game treats like a server without that file.
//
// shop_info holds the used car and legend car dealers' stock, Brand Central's extra cars and the
// trade-in prices. Without it the used car dealership shows "failed to get sales list".
// The cars come from the first of these that exists:
//   <data_dir>/shop_catalog.json                 your own list (same format as either file below)
//   /data/gt7offline/shop_catalog_1710.json      written by the GT7 offline patch for ps-patch-system
// A dealer or trade-in list that is missing or empty there comes from the built-in file (content.c),
// so the dealerships have stock with or without the offline patch.
//
// A catalog can hold more cars than a dealer shows, and a car can have "_variants" (the same car
// with other mileage or paint). Each day picks its own set and variants, the same all day long.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hs.h"

#define USED_PER_DAY   36
#define LEGEND_PER_DAY 16

static const char *const OFFLINE_CATALOG = "/data/gt7offline/shop_catalog_1710.json";

static json_t *load_catalog(char *from, size_t n) {
  char mine[600];
  snprintf(mine, sizeof(mine), "%s/shop_catalog.json", g_cfg.data_dir);
  const char *paths[] = {mine, OFFLINE_CATALOG};
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    json_error_t err;
    json_t      *c = json_load_file(paths[i], 0, &err);
    if (json_is_object(c)) {
      snprintf(from, n, "%s", paths[i]);
      return c;
    }
    if (c || err.line > 0) LOGW("delivery: %s is not a JSON object (%s), skipped", paths[i], err.text);
    json_decref(c);
  }
  snprintf(from, n, "the built-in list");
  return NULL;
}

// The built-in dealership file, parsed for each request like the catalog (no shared state between
// connections).
static json_t *load_builtin(void) {
  json_error_t err;
  json_t      *doc = json_loads(content_shop_info, 0, &err);
  if (!json_is_object(doc)) LOGE("delivery: the built-in dealership file does not parse (%s)", err.text);
  return doc;
}

// A dealer's cars: the catalog's, or the built-in file's when the catalog has none.
static json_t *dealer_cars(json_t *catalog, json_t *builtin, const char *dealer) {
  json_t *cars = json_object_get(json_object_get(json_object_get(catalog, dealer), "online_car_shop"), "cars");
  if (json_array_size(cars)) return cars;
  return json_object_get(json_object_get(json_object_get(builtin, dealer), "online_car_shop"), "cars");
}

// Trade-in prices, kept as trade_in.trade_in.cars like the game's own shop_info.
static json_t *trade_in_cars(json_t *catalog, json_t *builtin) {
  json_t *cars = json_object_get(json_object_get(json_object_get(catalog, "trade_in"), "trade_in"), "cars");
  if (json_array_size(cars)) return cars;
  return json_object_get(json_object_get(json_object_get(builtin, "trade_in"), "trade_in"), "cars");
}

static json_t *array_or_empty(json_t *a) {
  return json_is_array(a) ? json_incref(a) : json_array();
}

static uint64_t next(uint64_t *s) {  // xorshift64*
  *s ^= *s >> 12;
  *s ^= *s << 25;
  *s ^= *s >> 27;
  return *s * 0x2545f4914f6cdd1dULL;
}

// Up to `keep` of the dealer's cars, in catalog order, each with one of its variants.
static json_t *pick_cars(json_t *cars, size_t keep, uint64_t *seed) {
  json_t *out = json_array();
  size_t  n = json_array_size(cars);
  if (!n) return out;
  size_t *idx = malloc(n * sizeof(*idx));
  if (!idx) return out;
  for (size_t i = 0; i < n; i++) idx[i] = i;
  for (size_t i = n - 1; i > 0; i--) {
    size_t j = (size_t)(next(seed) % (i + 1)), t = idx[i];
    idx[i] = idx[j];
    idx[j] = t;
  }
  if (keep > n) keep = n;
  char *chosen = calloc(n, 1);
  for (size_t i = 0; chosen && i < keep; i++) chosen[idx[i]] = 1;
  for (size_t i = 0; chosen && i < n; i++) {
    json_t *car = json_array_get(cars, i);
    if (!chosen[i] || !json_is_object(car)) continue;
    json_t     *c = json_object(), *v;
    const char *k;
    json_object_foreach(car, k, v) {
      if (k[0] != '_') json_object_set(c, k, v);
    }
    json_t *variants = json_object_get(car, "_variants");
    size_t  nv = json_array_size(variants);
    if (nv) json_object_set(c, "car_parameter", json_array_get(variants, (size_t)(next(seed) % nv)));
    json_array_append_new(out, c);
  }
  free(chosen);
  free(idx);
  return out;
}

static json_t *shop_info(const char *date, char *from, size_t n) {
  json_t *catalog = load_catalog(from, n), *builtin = load_builtin();
  uint8_t h[20];
  sha1(date, strlen(date), h);
  uint64_t seed;
  memcpy(&seed, h, sizeof(seed));
  seed |= 1;
  json_t *legend = pick_cars(dealer_cars(catalog, builtin, "legend_car_dealer"), LEGEND_PER_DAY, &seed);
  json_t *used = pick_cars(dealer_cars(catalog, builtin, "used_car_dealer"), USED_PER_DAY, &seed);
  json_t *doc = json_pack("{s:{s:{s:o}, s:s}, s:{s:{s:o}}, s:{s:{s:o}}, s:{s:{s:o}}}",
                          "brand_central_dealer", "online_car_shop", "cars",
                          array_or_empty(dealer_cars(catalog, builtin, "brand_central_dealer")), "date", date,
                          "trade_in", "trade_in", "cars", array_or_empty(trade_in_cars(catalog, builtin)),
                          "legend_car_dealer", "online_car_shop", "cars", legend, "used_car_dealer",
                          "online_car_shop", "cars", used);
  json_decref(catalog);
  json_decref(builtin);
  return doc;
}

// Always the whole file: the game sends back the ETag of files it has not kept, and a 304 for one of
// those is a failed download. With an ETag, like PDI's delivery servers send: 1.670's downloader only keeps
// a file in its cache when it has one, and without a cached copy the game gets an empty body ("failed to
// get sales list"). Takes ownership of body.
static void send(http_req_t *req, http_res_t *res, char *body, size_t n, const char *type) {
  free(res->body);
  res->status = 200;
  res->content_type = type;
  res->body = body;
  res->body_len = n;
  uint8_t h[20];
  sha1(body, n, h);
  snprintf(res->extra_headers, sizeof(res->extra_headers), "ETag: \"%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\"\r\n",
           h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9]);
}

static void send_json(http_req_t *req, http_res_t *res, json_t *doc) {
  char *text = json_dumps(doc, JSON_COMPACT);
  json_decref(doc);
  if (text) send(req, res, text, strlen(text), "application/json");
  else http_res_error(res, 500, "encode_failed", NULL);
}

// A file from <data_dir>/content/delivery/data/, or -1 when there is none.
static int send_content(const char *file, http_req_t *req, http_res_t *res) {
  if (strstr(file, "..")) return -1;
  char path[700];
  snprintf(path, sizeof(path), "%s/content/delivery/data/%s", g_cfg.data_dir, file);
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  char  *buf = NULL;
  long   n = -1;
  if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && !fseek(f, 0, SEEK_SET) && (buf = malloc((size_t)n + 1)) &&
      fread(buf, 1, (size_t)n, f) != (size_t)n)
    n = -1;
  fclose(f);
  if (n < 0) {
    free(buf);
    LOGW("delivery: cannot read %s", path);
    return -1;
  }
  LOGI("delivery: %s from %s (%ld bytes)", file, path, n);
  send(req, res, buf, (size_t)n, strstr(file, ".json") ? "application/json" : "application/octet-stream");
  return 0;
}

// The game counts schedule times in seconds since the start of the Julian day count.
#define JULIAN_EPOCH_OFFSET 210866760000LL

// Weekly challenges for the week starting on the requested day, with no events.
static json_t *hotevents(const char *date) {
  struct tm t = {0};
  if (sscanf(date, "%4d%2d%2d", &t.tm_year, &t.tm_mon, &t.tm_mday) != 3) return NULL;
  t.tm_year -= 1900;
  t.tm_mon -= 1;
  time_t start = timegm(&t), end = start + 7 * 86400 - 1, now = time(NULL);
  char   s[24], e[24], u[24];
  strftime(s, sizeof(s), "%Y-%m-%dT%H:%M:%S", gmtime(&start));
  strftime(e, sizeof(e), "%Y-%m-%dT%H:%M:%S", gmtime(&end));
  strftime(u, sizeof(u), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
  return json_pack("{s:{s:s, s:s, s:I, s:I, s:[], s:[], s:[], s:s, s:s}, s:s, s:s}", "schedule_", "title_", "",
                   "desc_", "", "startGMT_", (json_int_t)start + JULIAN_EPOCH_OFFSET, "endGMT_",
                   (json_int_t)end + JULIAN_EPOCH_OFFSET, "events_", "rewards_", "powerpackRewards_", "startGMT_dt_", s,
                   "endGMT_dt_", e, "lastUpdate_", u, "rewardExpireGMT_dt_", e);
}

void delivery_handle(const char *file, http_req_t *req, http_res_t *res) {
  if (!send_content(file, req, res)) return;
  char date[16];
  if (sscanf(file, "shop_info/%8[0-9].json", date) == 1 && strlen(date) == 8) {
    char    from[600];
    json_t *doc = shop_info(date, from, sizeof(from));
    json_t *used = json_object_get(json_object_get(json_object_get(doc, "used_car_dealer"), "online_car_shop"), "cars");
    json_t *legend = json_object_get(json_object_get(json_object_get(doc, "legend_car_dealer"), "online_car_shop"), "cars");
    LOGI("delivery: shop_info %s from %s: %zu used, %zu legend cars", date, from, json_array_size(used),
         json_array_size(legend));
    send_json(req, res, doc);
    return;
  }
  json_t *doc = NULL;
  if (sscanf(file, "trade_in/%8[0-9].json", date) == 1 && strlen(date) == 8) {
    char    from[600];
    json_t *catalog = load_catalog(from, sizeof(from)), *builtin = load_builtin();
    doc = json_pack("{s:{s:o}}", "trade_in", "cars", array_or_empty(trade_in_cars(catalog, builtin)));
    json_decref(catalog);
    json_decref(builtin);
  } else if (sscanf(file, "hotevents/%8[0-9].json", date) == 1 && strlen(date) == 8) doc = hotevents(date);
  else if (!strcmp(file, "seasonalcc/schedule.json")) doc = json_array();
  if (doc) send_json(req, res, doc);
  else http_res_error(res, 404, "not_found", "no such file on the local server");
}
