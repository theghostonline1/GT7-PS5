// Gran Turismo 7 (PS5) local server: in-memory game patch + the game's online API (api.c). Shared declarations.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <jansson.h>

#define HS_NAME    "gt7-server"
#define HS_VERSION "0.2.2"

#ifdef __PROSPERO__
#define HS_DEFAULT_CONFIG "/data/gt7-server/config.ini"
#define HS_DEFAULT_DATA   "/data/gt7-server"
#else
#define HS_DEFAULT_CONFIG "config.ini"
#define HS_DEFAULT_DATA   "data"
#endif

#define HS_ID_LEN    36  // uuid
#define HS_TOKEN_LEN 64  // 32 random bytes, hex

// ---------------------------------------------------------------- config.c
typedef struct {
  char   bind[64];
  int    port;
  char   data_dir[256];
  char   log_path[512];
  int    log_level;
  bool   patch_enabled;     // in-memory URL patch of the running game (PS5 only)
  char   title_id[16];
  char   patch_domain[64];  // empty: 127.0.0.1:<port>
  bool   psn_bypass;        // make the game's PSN checks succeed (PS5 only)
  bool   trace;             // diagnostics: log return codes of selected game imports, keep raw save uploads
  char   psn_online_id[17]; // fallback online id; empty: the PS5 user name
  char   psn_account_id[24];// fallback account id (decimal); empty: derived from the online id
  char   psn_country[4];    // fallback account country
  char   psn_language[8];   // account language the game is told (BCP-47, 5 characters: "en-GB")
  char   content_uri[160];  // where the game gets its delivery files (dealership stock, weekly challenges);
                            // empty: this server (delivery.c)
  bool   lan_full;          // lan_access = full: LAN peers may use every route, not just /healthz
  char   mp_host[64];       // multiplayer lobby host ("ip" or "ip:port"); empty: this console is the host
  char   mps_address[64];   // race session server handed out by multiplay/create_session; empty: none yet
  int    mps_port;
} hs_config_t;

extern hs_config_t g_cfg;

int config_load(const char *path);

// ---------------------------------------------------------------- log.c
enum { LOG_DEBUG, LOG_INFO, LOG_WARN, LOG_ERROR };

void log_open(const char *path, int level);
void log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define LOGD(...) log_msg(LOG_DEBUG, __VA_ARGS__)
#define LOGI(...) log_msg(LOG_INFO, __VA_ARGS__)
#define LOGW(...) log_msg(LOG_WARN, __VA_ARGS__)
#define LOGE(...) log_msg(LOG_ERROR, __VA_ARGS__)

// ---------------------------------------------------------------- util.c
void    random_hex(char *out, size_t nbytes);  // writes 2*nbytes hex chars + NUL
void    uuid_v4(char out[HS_ID_LEN + 1]);
int64_t now_seconds(void);
int64_t now_micros(void);
void    iso8601_now(char *out, size_t n);       // 2026-10-15T03:00:00.000Z
bool    str_ieq(const char *a, const char *b);
bool    str_iprefix(const char *s, const char *prefix);
int     mkdirs(const char *path);

// ---------------------------------------------------------------- http.c
#define HTTP_MAX_HEADERS 64

typedef struct {
  const char *name;
  const char *value;
} http_header_t;

typedef struct {
  char          method[16];
  char          path[1024];     // percent-decoded, duplicate slashes collapsed, no trailing slash
  const char   *query;          // raw query string without '?', never NULL
  http_header_t headers[HTTP_MAX_HEADERS];
  int           nheaders;
  char         *body;           // NUL-terminated, may contain NULs before body_len
  size_t        body_len;
  char          peer[64];
  bool          peer_loopback;
  bool          is_head;        // the client sent HEAD (method is rewritten to GET for routing)
  char          target[2048];   // raw request target as sent (origin-form), for forwarding
} http_req_t;

typedef struct {
  int         status;
  const char *content_type;
  char       *body;             // malloc'd, owned
  size_t      body_len;
  char        file_path[1024];  // when set, the file is streamed instead of body
  off_t       file_size;
  char        extra_headers[512];  // extra response header lines, each ending in CRLF
  char       *more_headers;     // malloc'd extra header lines (forwarded upstream headers), owned
  long long   head_length;      // Content-Length to report for HEAD when >= 0 (proxied HEAD)
  bool        close;            // close the connection after this response
} http_res_t;

typedef void (*http_handler_t)(http_req_t *req, http_res_t *res);

const char *http_header(const http_req_t *req, const char *name);
// Looks up key in an application/x-www-form-urlencoded string. Returns false when absent.
bool http_form_get(const char *form, const char *key, char *out, size_t outlen);
void http_res_json(http_res_t *res, int status, json_t *body);  // steals body
void http_res_empty(http_res_t *res, int status);
void http_res_error(http_res_t *res, int status, const char *error, const char *description);
int  http_listen(const char *bind_addr, int port);  // 0, or an errno value
void http_run(http_handler_t handler);                // accept loop, returns after http_stop()
void http_stop(void);
// The query string with the values of secret-looking keys replaced, for logging.
void http_redact_query(const char *query, char *out, size_t n);
// Form body (key=value&...) with every value outside a small allowlist replaced, for logging.
void http_redact_form(const char *form, char *out, size_t n);

// ---------------------------------------------------------------- api.c
// The game's online API on the console: every route the game calls, answered locally.
int  api_init(void);
void api_handle(http_req_t *req, http_res_t *res);
void api_status(char *out, size_t n);
void api_traffic_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  // one line in traffic.log
json_t     *api_user_json(void);  // the local player as a common/user
void        api_sport_fields(json_t *u);  // adds the sport_user fields (ratings, points, areas) to a user
const char *api_user_id(void);
const char *api_online_id(void);
const char *api_account_id(void);
// ---------------------------------------------------------------- signin.c
// Whether the running game signed in to this server.
bool signin_code(const char *body, size_t len, char out[24]);               // the code in a report_error_code body
void signin_request(const char *path, bool token, const char *code);        // one request of the game's (code: NULL, or what it reports)
void signin_watch(pid_t pid);                // the patched game runs and isn't behind an app: called on and on
void signin_status(json_t *state, pid_t pid);  // adds signIn, signInStep, errorCode and errorCodes for that start
void signin_line(char *out, size_t n);       // the same in one line, for a crash record
// ---------------------------------------------------------------- ugc.c
// The Showcase (ugc, discover, collection, item, file/get_upload_url, uploads and UGC files). false: not
// one of its routes.
bool ugc_handle(http_req_t *req, http_res_t *res);
void ugc_social_counts(json_t *social);  // stats/get social counts of what the player has shared
// ---------------------------------------------------------------- mp.c
// Multiplayer: the lobby (room service), matching and multiplay sessions, shared between consoles
// through mp_host. false: not one of its routes.
bool mp_handle(http_req_t *req, http_res_t *res);

// ---------------------------------------------------------------- delivery.c
// static_file_uri + delivery/data/<file>: dealership stock, schedules, files from <data_dir>/content.
void delivery_handle(const char *file, http_req_t *req, http_res_t *res);
// ---------------------------------------------------------------- content.c
extern const char content_shop_info[];  // built-in dealership file (JSON, NUL-terminated)

// ---------------------------------------------------------------- channel.c
// Serves the game's push-channel WebSocket on an upgraded connection (pre: bytes already read past the
// request head). Returns when the channel closes; the caller closes fd.
void channel_serve(int fd, const char *pre, size_t npre, const http_req_t *req);
void channel_set_keys(const uint8_t *enc, size_t en, const uint8_t *mac, size_t mn);
// FilterType1 envelope (static files such as server/config/all.json are served in it). 0 ok.
int  filter1_seal(const void *plain, size_t n, uint8_t **out, size_t *on, int wait_ms);
int  filter1_seal_ex(const void *plain, size_t n, uint8_t **out, size_t *on, int wait_ms, bool zstd);

// ---------------------------------------------------------------- save.c
void save_get_history(const char *user_id, http_req_t *req, http_res_t *res);
void save_download(const char *user_id, http_req_t *req, http_res_t *res);   // GET /save_file/<user_id>
void save_put_update(const char *user_id, http_req_t *req, http_res_t *res);
void save_reset(const char *user_id, http_req_t *req, http_res_t *res);

// ---------------------------------------------------------------- crypto.c
void   sha1(const void *data, size_t n, uint8_t out[20]);
void   sha256(const void *data, size_t n, uint8_t out[32]);
void   hmac_sha256(const void *key, size_t kn, const void *data, size_t n, uint8_t out[32]);
size_t base64_encode(const void *data, size_t n, char *out);  // out: 4*ceil(n/3)+1 bytes
long   base64_decode(const char *s, size_t n, uint8_t *out);   // out: n bytes; -1 on bad input
void   chacha20_xor(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter, uint8_t *buf, size_t n);
size_t zstd_raw_bound(size_t n);
size_t zstd_raw_frame(const void *data, size_t n, uint8_t *out);  // stored-block zstd frame

// ---------------------------------------------------------------- app.c
void app_handle(http_req_t *req, http_res_t *res);
void app_status_fill(json_t *status);  // GT7's fields in /__status
void app_crash_fill(FILE *f);          // and its lines in a crash record

// ---------------------------------------------------------------- patcher.c
void patcher_start(void);
void patcher_status(char *out, size_t n);  // one line for /healthz
void patcher_own(char *out, size_t n);     // whether our text and callback slots in the game's memory are still ours
void patcher_login(char *out, size_t n);   // what the game's sign-in takes from the patch, as last seen in its memory
// The PSN identity the game is given (config values, else the PS5 user name; the host build uses config).
void psn_identity(char online_id[17], uint64_t *account_id, char country[4]);
