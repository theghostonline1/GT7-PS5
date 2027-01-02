// The game's online API, answered on the console. Every request is appended to
// <data_dir>/traffic.log (method, target, headers, body) so the protocol can be followed.
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "hs.h"

#define TRAFFIC_ROTATE_BYTES (8 * 1024 * 1024)  // traffic.log moves to traffic.log.1 past this

static pthread_mutex_t g_traffic_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_traffic_path[600];
static unsigned long   g_requests;

int api_init(void) {
  snprintf(g_traffic_path, sizeof(g_traffic_path), "%s/traffic.log", g_cfg.data_dir);
  return 0;
}

void api_status(char *out, size_t n) {
  snprintf(out, n, "local backend, %lu requests", g_requests);
}

static void traffic(const http_req_t *req, int status, const char *resp, size_t resp_len) {
  pthread_mutex_lock(&g_traffic_lock);
  g_requests++;
  struct stat st;
  if (stat(g_traffic_path, &st) == 0 && st.st_size > TRAFFIC_ROTATE_BYTES) {
    char old[620];
    snprintf(old, sizeof(old), "%s.1", g_traffic_path);
    rename(g_traffic_path, old);
  }
  FILE *f = fopen(g_traffic_path, "a");
  if (f) {
    char ts[32];
    iso8601_now(ts, sizeof(ts));
    fprintf(f, "=== %s %s %s%s%s -> %d\n", ts, req->method, req->path, req->query[0] ? "?" : "", req->query, status);
    for (int i = 0; i < req->nheaders; i++) {
      const char *v = req->headers[i].value;
      if (str_ieq(req->headers[i].name, "authorization") && strlen(v) > 24)
        fprintf(f, "  %s: %.24s...\n", req->headers[i].name, v);
      else
        fprintf(f, "  %s: %s\n", req->headers[i].name, v);
    }
    if (req->body_len && (str_iprefix(req->path, "/ugc_upload/") || memchr(req->body, 0, req->body_len))) {
      fprintf(f, "  > [%zu bytes binary]\n", req->body_len);
    } else if (req->body_len) {
      size_t n = req->body_len > 8192 ? 8192 : req->body_len;
      fprintf(f, "  > %.*s%s\n", (int)n, req->body, req->body_len > n ? " [...]" : "");
    }
    if (resp_len) fprintf(f, "  < %.*s\n", (int)(resp_len > 2048 ? 2048 : resp_len), resp);
    fclose(f);
  }
  pthread_mutex_unlock(&g_traffic_lock);
}

void api_traffic_note(const char *fmt, ...) {
  char    ts[32], line[8300];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  iso8601_now(ts, sizeof(ts));
  pthread_mutex_lock(&g_traffic_lock);
  FILE *f = fopen(g_traffic_path, "a");
  if (f) {
    fprintf(f, "=== %s %s\n", ts, line);
    fclose(f);
  }
  pthread_mutex_unlock(&g_traffic_lock);
}

// Asset and static files (asset host, static host). The game keeps its own copy of each one and
// asks with its ETag: 304 tells it that copy is current. A file it has never had is a 404, which it
// treats like a server without that file.
static void h_file(http_req_t *req, http_res_t *res) {
  const char *etag = http_header(req, "if-none-match");
  if (etag && strlen(etag) > 2) {
    http_res_empty(res, 304);
    snprintf(res->extra_headers, sizeof(res->extra_headers), "ETag: %s\r\n", etag);
    return;
  }
  http_res_error(res, 404, "not_found", "no such file on the local server");
}

// ---------------------------------------------------------------- identity
// One local player: the PSN identity the patcher gives the game. user_id is a stable decimal string.
typedef struct {
  char     online_id[17];
  char     country[4];
  uint64_t account_id;
  char     account_str[24];
  char     user_id[HS_ID_LEN + 1];
  char     access_token[HS_TOKEN_LEN + 1];
  char     refresh_token[HS_TOKEN_LEN + 1];
} player_t;

static player_t        g_player;
static pthread_once_t  g_player_once = PTHREAD_ONCE_INIT;

static void player_init(void) {
  psn_identity(g_player.online_id, &g_player.account_id, g_player.country);
  snprintf(g_player.account_str, sizeof(g_player.account_str), "%llu", (unsigned long long)g_player.account_id);
  // User ids are UUIDs: the save_data schema checks params.user_id with format "uuid", and a
  // numeric id makes the save download fail validation (CE-210776, "RequestDownloadSaveData result=false").
  // Stable per account: name-based (version 5 layout) from the account id.
  char    name[64];
  uint8_t h[20];
  snprintf(name, sizeof(name), "gt7-local-user:%s", g_player.account_str);
  sha1(name, strlen(name), h);
  h[6] = (uint8_t)((h[6] & 0x0f) | 0x50);
  h[8] = (uint8_t)((h[8] & 0x3f) | 0x80);
  snprintf(g_player.user_id, sizeof(g_player.user_id),
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", h[0], h[1], h[2], h[3], h[4], h[5],
           h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
  random_hex(g_player.access_token, HS_TOKEN_LEN / 2);
  random_hex(g_player.refresh_token, HS_TOKEN_LEN / 2);
  LOGI("api: player %s (account %s, user %s, %s)", g_player.online_id, g_player.account_str, g_player.user_id,
       g_player.country);
}

static const player_t *player(void) {
  pthread_once(&g_player_once, player_init);
  return &g_player;
}

// sign_in returns a common/user_identity (user_id, np ids, country, group_ids[] array), not the full user above.
static json_t *user_identity_json(const player_t *p) {
  return json_pack("{s:s, s:s, s:s, s:s, s:[]}", "user_id", p->user_id, "np_account_id", p->account_str,
                   "np_online_id", p->online_id, "country_code", p->country, "group_ids");
}

static json_t *token_json(const player_t *p) {
  return json_pack("{s:s, s:s, s:s, s:i, s:i}", "access_token", p->access_token, "refresh_token", p->refresh_token,
                   "token_type", "Bearer", "expires_in", 86400, "refresh_token_expires_in", 2592000);
}

json_t *api_user_json(void) {
  const player_t *p = player();
  return json_pack("{s:s, s:s, s:s, s:s, s:s, s:b}", "user_id", p->user_id, "np_account_id", p->account_str,
                   "np_online_id", p->online_id, "nick_name", p->online_id, "country_code", p->country,
                   "is_valid_user", 1);
}

const char *api_user_id(void) { return player()->user_id; }
const char *api_online_id(void) { return player()->online_id; }
const char *api_account_id(void) { return player()->account_str; }

static void ok(http_res_t *res, json_t *result) {
  http_res_json(res, 200, json_pack("{s:o}", "result", result));
}

// ---------------------------------------------------------------- routes
// portal/connect: one server, every service on this console. url_variables only matter for the asset
// host, which the patcher leaves at PDI's delivery network, so they hold the game's own defaults.
// static_file_uri is where the game fetches delivery/data/<file>: this server unless content_uri says
// otherwise (PDI's own delivery network turns the console away).
static void h_portal_connect(http_req_t *req, http_res_t *res) {
  char base[96], content[200];
  snprintf(base, sizeof(base), "http://%s", g_cfg.patch_domain);
  if (g_cfg.content_uri[0]) snprintf(content, sizeof(content), "%s", g_cfg.content_uri);
  else snprintf(content, sizeof(content), "%s/static/", base);
  json_t *server = json_pack("{s:s, s:s, s:{s:s, s:s}, s:{s:s, s:s, s:s}, s:s, s:s+, s:s, s:s}", "key", "local",
                             "name", "Local", "descriptions", "en", "Local server", "jp", "Local server",
                             "url_variables", "service", "api", "stage", "develop-stable", "base_domain",
                             "vegas.granturismo-online.net", "static_file_uri", content, "ugc_uri", base,
                             "/ugc_file/", "gtcom_base_uri", "https://www.gran-turismo.com/", "gtcom_sso_base_uri",
                             "https://www.gran-turismo.com/");
  ok(res, json_pack("{s:{s:s, s:[o]}, s:{s:s, s:s}}", "server_list", "name", "local", "servers", server,
                    "gtcom_user_settings", "manual_locale", "gb/", "news_locale", "gb/"));
}

static void h_sign_in(http_req_t *req, http_res_t *res) {
  const player_t *p = player();
  // auth/sign_in_result: notices (array), token, user (a user_identity with group_ids array).
  ok(res, json_pack("{s:[], s:o, s:o}", "notices", "token", token_json(p), "user", user_identity_json(p)));
}

static void h_get_token(http_req_t *req, http_res_t *res) {
  ok(res, token_json(player()));
}

// static/server: no maintenance, and an empty config list (every config falls back to the game's
// built-in defaults).
static void h_server_info(http_req_t *req, http_res_t *res) {
  char now[32];
  iso8601_now(now, sizeof(now));
  ok(res, json_pack("{s:i, s:i, s:[], s:s}", "status", 0, "maintenance_id", 0, "maintenance_list", "update_time", now));
}

// The static host serves config/all.json in a FilterType1 envelope, and the game decodes it whatever
// host it came from (anything but PDI's api./portal. hosts); a plain body fails with CE-210720. The
// plaintext is a get_config_list_response: {"result": {<name>: {"version", "body"}}}. Login picks the entry
// named by the debug setting vegas_config, else "default" (missing: CE-210780; version 0: CE-210781), and
// merges its body.prefs into the game's settings; an empty body keeps every built-in default.
static void h_config_all(http_req_t *req, http_res_t *res) {
  static const char plain[] = "{\"result\":{\"default\":{\"version\":1,\"body\":{}}}}";
  uint8_t *env;
  size_t   n;
  if (filter1_seal(plain, sizeof(plain) - 1, &env, &n, 5000)) {
    LOGW("api: no channel keys from the game yet, config/all.json sent plain");
    ok(res, json_object());
    return;
  }
  free(res->body);
  res->status = 200;
  res->content_type = "application/octet-stream";
  res->body = (char *)env;
  res->body_len = n;
}

// user/get_user_profile: a common/user_profile, i.e. a common/user (user_id, np ids, nick_name and
// country_code required) plus the profile part (about_me, greetings, hidden_list array and the social
// names required). A bare {} fails the parser with CE-230111.
static void h_user_profile(http_req_t *req, http_res_t *res) {
  const player_t *p = player();
  ok(res, json_pack("{s:s, s:s, s:s, s:s, s:s, s:b, s:s, s:s, s:s, s:[], s:s, s:s}", "user_id", p->user_id,
                    "np_account_id", p->account_str, "np_online_id", p->online_id, "nick_name", p->online_id,
                    "country_code", p->country, "is_valid_user", 1, "about_me", "", "greeting", "",
                    "greeting_post_race", "", "hidden_list", "instagram_user_name", "", "twitter_user_name", ""));
}

// The sport fields on a user (sport_user parser 0x39ea760, sport profile 0xa32b20): every one is required
// apart from real_name. driver_rating is 0..7, sportsmanship_rating 0..6.
void api_sport_fields(json_t *u) {
  json_object_set_new(u, "driver_rating", json_integer(0));
  json_object_set_new(u, "sportsmanship_rating", json_integer(0));
  json_object_set_new(u, "dr_point", json_integer(0));
  json_object_set_new(u, "sr_point", json_integer(0));
  json_object_set_new(u, "is_star_player", json_false());
  json_object_set_new(u, "manufacturer_id", json_integer(0));
  json_object_set_new(u, "main_area", json_integer(0));
  json_object_set_new(u, "secondary_area", json_integer(0));
  json_object_set_new(u, "race_count", json_integer(0));
}

// user/get_sport_profile: the lobby reads it with the sport fields.
static void h_sport_profile(http_req_t *req, http_res_t *res) {
  json_t *u = json_pack("{s:s}", "user_id", player()->user_id);
  api_sport_fields(u);
  ok(res, u);
}

// stats/get: the profile page's numbers. Every group is required and every number in it too; zeros
// until the server keeps stats, apart from social: a {liked,open,shared}_count per kind of thing you've
// shared to the Showcase (ugc.c). user is a sport user (a common/user plus the ratings).
static void h_stats(http_req_t *req, http_res_t *res) {
  json_t         *social = json_pack("{s:i, s:i, s:i}", "followers", 0, "followings", 0, "friends", 0);
  static const char *const KINDS[] = {"car_style", "decal", "helmet", "photo", "replay", "suit"};
  for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); i++)
    json_object_set_new(social, KINDS[i],
                        json_pack("{s:i, s:i, s:i}", "liked_count", 0, "open_count", 0, "shared_count", 0));
  ugc_social_counts(social);
  json_t *user = api_user_json();
  api_sport_fields(user);
  ok(res, json_pack("{s:{s:i, s:i, s:i, s:i, s:i}, s:{s:i, s:i, s:i, s:i}, s:{s:i, s:i, s:i}, s:{s:i, s:i, s:i},"
                    " s:i, s:{s:i, s:i, s:i}, s:{}, s:{s:i, s:i, s:i, s:s, s:i}, s:o,"
                    " s:{s:i, s:i, s:i, s:i, s:i}, s:o}",
                    "car_life", "buy_car_count", 0, "buy_car_credit_amount", 0, "car_dictionary_progress", 0,
                    "customize_credit_amount", 0, "tuning_credit_amount", 0,
                    "driving", "average_fuel_consumption", 0, "driving_distance", 0, "driving_time", 0,
                    "total_fuel_consumption", 0,
                    "game_play", "credit_amount", 0, "photo_count", 0, "play_time", 0,
                    "gt_world", "circuit_experience_progress", 0, "drift_point", 0, "episode_progress", 0,
                    "login_day_count", 0,
                    "medal", "bronze", 0, "gold", 0, "silver", 0,
                    "other",
                    "profile", "driver_level", 0, "exp", 0, "license", 0, "ride_car_id", "", "badge", 0,
                    "social", social,
                    "sports_mode", "clean_race_count", 0, "fastest_lap_count", 0, "pole_position_count", 0,
                    "race_count", 0, "win_count", 0,
                    "user", user));
}

// Results with nothing in them yet, each one the smallest value the game's parser accepts (arrays where
// the result is a list). Every route not listed here gets {"result":{}}.
// A page is {"list": [...], "total": n}, and total is required. The friend lists answer for both result
// classes the game has for them (users[] and user_profiles[]).
typedef struct {
  const char *path;
  const char *result;
} empty_t;

#define PAGE  "{\"list\":[],\"total\":0}"
#define USERS "{\"users\":[],\"user_profiles\":[]}"

static const empty_t EMPTY[] = {
    {"/user/get_extended_user_info", "{\"nick_name_changes_left\":0}"},
    {"/user/search_user", PAGE},
    {"/user/search_user_profile", "{\"list\":[],\"total\":0,\"user_profiles\":[]}"},
    {"/user/get_friend", USERS},
    {"/user/get_follower", USERS},
    {"/user/get_following", USERS},
    {"/user/get_blocking", USERS},
    {"/user/check_friend", "false"},
    {"/user/check_blocking", "false"},
    {"/user/check_following_user", "false"},
    {"/user/get_sport_users", "[]"},
    {"/activity/news_feed", "[]"},
    {"/activity/get_list", "[]"},
    {"/notice/get_list", "[]"},
    {"/stats/get_sport_race", "[]"},
    {"/reward/get_list", "{\"rewards\":[],\"has_more\":false}"},
    {"/entitlement/get_reward_list", "{\"rewards\":[],\"has_more\":false}"},
    {"/entitlement/get_list", "[]"},
    {"/entitlement/get_consumable_list", "{\"list\":[]}"},
    {"/stats/get_cluster", "{\"id\":0}"},
    {"/stats/get_history",
     "{\"driver_rating\":[],\"driving_distance\":[],\"driving_marathon_count\":[],\"sportsmanship_rating\":[]}"},
    {"/championship/get_prize_result", "[]"},
    {"/championship/get_user_rank_list", "[]"},
    {"/ranking/get_time_trial_result", "[]"},
    {"/ranking/get_list", "[]"},
    {"/ranking/get_list_friend", "[]"},
    {"/ranking/get_record_count", "{\"count\":0}"},
    {"/milestone/get", "[]"},
    {"/notice/exists", "false"},
};

static void h_save_history(http_req_t *req, http_res_t *res) { save_get_history(player()->user_id, req, res); }
static void h_save_put(http_req_t *req, http_res_t *res) { save_put_update(player()->user_id, req, res); }
static void h_save_reset(http_req_t *req, http_res_t *res) { save_reset(player()->user_id, req, res); }

typedef void (*route_fn)(http_req_t *req, http_res_t *res);
typedef struct {
  const char *path;
  route_fn    fn;
} route_t;

static const route_t ROUTES[] = {
    {"/portal/connect", h_portal_connect},
    {"/auth/sign_in", h_sign_in},
    {"/auth/get_token", h_get_token},
    {"/static/server/info.json", h_server_info},
    {"/static/server/config/all.json", h_config_all},
    {"/save/get_save_history", h_save_history},
    {"/save/put_update_data", h_save_put},
    {"/save/reset_save_data", h_save_reset},
    {"/user/get_user_profile", h_user_profile},
    {"/user/get_user_profile_by_user_id", h_user_profile},
    {"/user/get_sport_profile", h_sport_profile},
    {"/stats/get", h_stats},
};

void api_handle(http_req_t *req, http_res_t *res) {
  // The code the game shows the player is the only thing that says why it isn't signed in: it goes into the log.
  char code[24] = "", note[72] = "";
  bool reports = str_ieq(req->path, "/analytics/report_error_code");
  bool known = reports && signin_code(req->body, req->body_len, code);
  if (known) snprintf(note, sizeof(note), ": %s", code);
  else if (reports) {
    size_t at = (size_t)snprintf(note, sizeof(note), ": no code in it: ");
    for (size_t i = 0; i < req->body_len && at + 1 < sizeof(note); i++) note[at++] = req->body[i] >= 32 && req->body[i] < 127 ? req->body[i] : '.';
    note[at] = 0;
  }
  LOGI("api: %s %s (%zu bytes)%s", req->method, req->path, req->body_len, note);
  if (req->peer_loopback && (known || !reports)) {  // the game on this console, not a lobby guest's
    const char *token = http_header(req, "authorization");
    signin_request(req->path, token && str_iprefix(token, "Bearer "), known ? code : NULL);
  }
  route_fn fn = NULL;
  for (size_t i = 0; i < sizeof(ROUTES) / sizeof(ROUTES[0]); i++)
    if (str_ieq(req->path, ROUTES[i].path)) fn = ROUTES[i].fn;
  if (fn) fn(req, res);
  else if (mp_handle(req, res) || ugc_handle(req, res)) {
  } else if (str_iprefix(req->path, "/save_file/")) save_download(player()->user_id, req, res);
  else if (str_iprefix(req->path, "/static/delivery/data/"))
    delivery_handle(req->path + strlen("/static/delivery/data/"), req, res);
  else if (str_iprefix(req->path, "/asset/") || str_iprefix(req->path, "/static/")) h_file(req, res);
  else {
    json_t *r = NULL;
    for (size_t i = 0; i < sizeof(EMPTY) / sizeof(EMPTY[0]) && !r; i++)
      if (str_ieq(req->path, EMPTY[i].path)) r = json_loads(EMPTY[i].result, JSON_DECODE_ANY, NULL);
    ok(res, r ? r : json_object());
  }
  if (res->content_type && strstr(res->content_type, "octet-stream")) {
    char note[64];
    int  nn = snprintf(note, sizeof(note), "[%zu bytes binary]", res->body_len);
    traffic(req, res->status, note, (size_t)nn);
  } else {
    traffic(req, res->status, res->body, res->body_len);
  }
}
