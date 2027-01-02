// Request router: /healthz and the loopback handoff here, every game request to api.c.
#include <pthread.h>
#include <string.h>
#include <unistd.h>

#include "hs.h"
#include "diag.h"

static void *shutdown_later(void *arg) {
  (void)arg;
  usleep(300 * 1000);
  LOGI("shutting down on request");
  http_stop();
  _exit(0);
  return NULL;
}

// Loopback only: a new build asks the running one to exit before it takes the port (main.c).
static void h_shutdown(http_req_t *req, http_res_t *res) {
  if (strcmp(req->method, "POST")) {
    http_res_error(res, 405, "method_not_allowed", "POST only");
    return;
  }
  if (!req->peer_loopback) {
    http_res_error(res, 403, "forbidden", "only accepted from the console itself");
    return;
  }
  pthread_t th;
  if (pthread_create(&th, NULL, shutdown_later, NULL) == 0) pthread_detach(th);
  res->close = true;
  http_res_json(res, 200, json_pack("{s:b}", "ok", 1));
}

static void h_healthz(http_req_t *req, http_res_t *res) {
  (void)req;
  char patcher[256], backend[512];
  patcher_status(patcher, sizeof(patcher));
  api_status(backend, sizeof(backend));
  http_res_json(res, 200, json_pack("{s:b, s:s, s:s, s:s, s:s}", "ok", 1, "name", HS_NAME, "version", HS_VERSION,
                                    "backend", backend,
                                    "patcher", g_cfg.patch_enabled ? patcher : "disabled in config.ini"));
}

// GT7's own lines in /__status: the backend and the patcher.
void app_status_fill(json_t *o) {
  char patcher[256], backend[512], own[256], login[256];
  patcher_status(patcher, sizeof(patcher));
  patcher_own(own, sizeof(own));
  patcher_login(login, sizeof(login));
  json_object_set_new(o, "inTheGame", json_string(own));
  json_object_set_new(o, "loginInTheGame", json_string(login));
  json_t *game = json_object_get(o, "game");
  pid_t   pid = (pid_t)json_integer_value(json_object_get(game, "pid"));
  // Without our patcher (patch = off, the tests) nobody else looks at the game.
  if (pid && !g_cfg.patch_enabled && json_is_true(json_object_get(game, "running"))) signin_watch(pid);
  signin_status(json_object_get(o, "state"), pid);
  api_status(backend, sizeof(backend));
  json_object_set_new(o, "mode", json_string("console"));
  json_object_set_new(o, "backend", json_string(backend));
  json_object_set_new(o, "patcher", json_string(g_cfg.patch_enabled ? patcher : "disabled in config.ini"));
  json_object_set_new(o, "lanAccess", json_string(g_cfg.lan_full ? "full" : "health"));
  json_object_set_new(o, "logLevel", json_integer(g_cfg.log_level));
}

// And in a crash record: whether what we keep in the game's memory was still ours, and how far its sign-in got.
void app_crash_fill(FILE *f) {
  char line[700];
  patcher_own(line, sizeof(line));
  fprintf(f, "what we keep in the game's memory: %s\n", line);
  signin_line(line, sizeof(line));
  fprintf(f, "sign-in: %s\n", line);
}

void app_handle(http_req_t *req, http_res_t *res) {
  const char *p = req->path;
  // The console app's diagnostics (/__status, /__log, ...), loopback only.
  if (diag_handle(req, res)) return;
  if (str_ieq(p, "/healthz")) { h_healthz(req, res); return; }
  if (str_ieq(p, "/admin/shutdown")) { h_shutdown(req, res); return; }

  // Unless lan_access = full, the LAN only gets /healthz: game routes are for the console.
  if (!req->peer_loopback && !g_cfg.lan_full) {
    LOGW("refused %s %s from %s (lan_access = health)", req->is_head ? "HEAD" : req->method, p, req->peer);
    http_res_error(res, 403, "forbidden", "only /healthz is served to the LAN (lan_access = health)");
    return;
  }
  api_handle(req, res);
}
