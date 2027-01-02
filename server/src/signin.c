// Did the game sign in? For /__status (state.signIn), server.log and the console app.
//
// A patched game isn't online yet. It signs in by itself about 10 s after its start: portal/connect, auth/sign_in, and
// from then on its requests carry the token auth/sign_in gave it ("Authorization: Bearer"). A login the game can't use
// asks for auth/sign_in too, five times in half a minute, but never uses the token and ends with
// analytics/report_error_code {"code":"CE-..."}. So only a used token counts. A game that gives up before it asks for
// anything sends the code after about 20 s.
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "hs.h"
#include "diag.h"

#define QUIET_US (60 * 1000000LL)  // a game that ran this long without signing in says nothing by itself any more
#define GAP_US   (5 * 1000000LL)   // not looked at for longer: it was behind an app, and that time doesn't count
#define CODES    16

typedef struct {
  char     code[24], first[32], last[32];
  unsigned count;
} ce_t;

typedef struct {
  pid_t    pid;
  int64_t  looked_at, ran;  // how long it has been running since it was patched
  bool     in, refused;
  bool     told, told_code;  // said that it isn't signed in, and with which code
  bool     portal;
  unsigned asked, other;    // auth/sign_in requests, and requests that have nothing to do with signing in
  char     in_at[32], code[24];
  ce_t     codes[CODES];
  int      ncodes;
} signin_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static signin_t        g_in;

static const char *state_of(const signin_t *s) {
  return s->in ? "signed in" : s->refused || s->ran >= QUIET_US ? "not signed in" : "signing in";
}

static void step_of(const signin_t *s, char *out, size_t n) {
  if (s->in) snprintf(out, n, "signed in at %s", s->in_at);
  else if (s->asked) snprintf(out, n, "asked to sign in %u time%s and never used the answer", s->asked, s->asked == 1 ? "" : "s");
  else if (s->portal) snprintf(out, n, "asked for the server list, never to sign in");
  else if (s->other || s->ncodes) snprintf(out, n, "never asked for the server list, %u other requests", s->other);
  else snprintf(out, n, "no request yet");
}

// Once per start, and once more when a code comes after that. s is a copy: nothing is logged under the lock.
static void tell(const signin_t *s, bool popup) {
  char step[120], game[256];
  step_of(s, step, sizeof(step));
  patcher_login(game, sizeof(game));
  if (s->refused) {
    LOGW("signin: the game isn't signed in, it reports error %s (%s; %s)", s->code, step, game);
    diag_phase("the game isn't signed in: error %s", s->code);
    if (popup) notify("GT7 local server: the game isn't signed in, error %s", s->code);
  } else {
    LOGW("signin: the game isn't signed in after %d s (%s; %s)", (int)(s->ran / 1000000), step, game);
    diag_phase("the game isn't signed in yet: %s", step);
    if (popup) notify("GT7 local server: the game isn't signed in yet");
  }
}

bool signin_code(const char *body, size_t len, char out[24]) {
  json_t     *j = len ? json_loadb(body, len, 0, NULL) : NULL;
  const char *v = json_string_value(json_object_get(j, "code"));
  size_t      n = v ? strlen(v) : 0;
  bool        ok = n > 0 && n < 24;
  for (size_t i = 0; ok && i < n; i++) ok = isalnum((unsigned char)v[i]) || v[i] == '-';
  if (ok) memcpy(out, v, n + 1);
  json_decref(j);
  return ok;
}

void signin_request(const char *path, bool token, const char *code) {
  signin_t was;
  bool     came_in = false, say = false, popup = false;
  pthread_mutex_lock(&g_lock);
  signin_t *s = &g_in;
  if (str_ieq(path, "/portal/connect")) s->portal = true;
  else if (str_ieq(path, "/auth/sign_in")) s->asked++;
  else if (str_ieq(path, "/auth/sign_out")) {
    if (s->in) {  // it signs in again after this: count from the start
      s->in = s->portal = false;
      s->asked = 0;
      s->ran = 0;
    }
  } else if (code) {
    int i = 0;
    while (i < s->ncodes && strcmp(s->codes[i].code, code)) i++;
    if (i == s->ncodes && s->ncodes < CODES) snprintf(s->codes[s->ncodes++].code, sizeof(s->codes[0].code), "%s", code);
    if (i < s->ncodes) {
      iso8601_now(s->codes[i].last, sizeof(s->codes[i].last));
      if (!s->codes[i].count++) memcpy(s->codes[i].first, s->codes[i].last, sizeof(s->codes[i].first));
    }
    if (!s->in) {
      s->refused = true;
      snprintf(s->code, sizeof(s->code), "%s", code);
      say = !s->told_code;
      popup = !s->told;
      s->told = s->told_code = true;
    }
  } else if (token || str_iprefix(path, "/save/")) {  // the career is only asked for by a player who is signed in
    came_in = !s->in;
    s->in = s->told = s->told_code = true;
    s->refused = false;
    if (came_in) iso8601_now(s->in_at, sizeof(s->in_at));
  } else {
    s->other++;
  }
  was = *s;
  pthread_mutex_unlock(&g_lock);
  if (say) tell(&was, popup);
  if (came_in) {
    LOGI("signin: the game signed in, %d s after it was patched", (int)(was.ran / 1000000));
    diag_phase("the game signed in");
  }
}

void signin_watch(pid_t pid) {
  signin_t was;
  int64_t  now = now_micros();
  pthread_mutex_lock(&g_lock);
  signin_t *s = &g_in;
  if (s->pid != pid) {
    memset(s, 0, sizeof(*s));
    s->pid = pid;
  } else if (now - s->looked_at < GAP_US) {
    s->ran += now - s->looked_at;
  }
  s->looked_at = now;
  bool say = !s->told && s->ran >= QUIET_US;
  if (say) s->told = true;
  was = *s;
  pthread_mutex_unlock(&g_lock);
  if (say) tell(&was, true);
}

void signin_status(json_t *state, pid_t pid) {
  char step[120];
  pthread_mutex_lock(&g_lock);
  signin_t s = g_in;
  pthread_mutex_unlock(&g_lock);
  if (!pid || s.pid != pid) return;  // not patched (yet): nothing to say
  step_of(&s, step, sizeof(step));
  json_object_set_new(state, "signIn", json_string(state_of(&s)));
  json_object_set_new(state, "signInStep", json_string(step));
  if (s.refused) json_object_set_new(state, "errorCode", json_string(s.code));
  if (!s.ncodes) return;
  json_t *codes = json_object();
  for (int i = 0; i < s.ncodes; i++)
    json_object_set_new(codes, s.codes[i].code, json_pack("{s:i, s:s, s:s}", "count", (int)s.codes[i].count, "first",
                                                          s.codes[i].first, "last", s.codes[i].last));
  json_object_set_new(state, "errorCodes", codes);
}

void signin_line(char *out, size_t n) {
  char step[120];
  pthread_mutex_lock(&g_lock);
  signin_t s = g_in;
  pthread_mutex_unlock(&g_lock);
  step_of(&s, step, sizeof(step));
  size_t at = (size_t)snprintf(out, n, "pid %d %s, %s", (int)s.pid, state_of(&s), step);
  for (int i = 0; i < s.ncodes && at < n; i++)
    at += (size_t)snprintf(out + at, n - at, "%s%s x%u", i ? ", " : "; error codes ", s.codes[i].code, s.codes[i].count);
}
