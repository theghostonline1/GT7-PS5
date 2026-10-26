// config.ini loader: "key = value" lines, '#' comments. Unknown keys are reported, not fatal.
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hs.h"

hs_config_t g_cfg;

static void defaults(void) {
  memset(&g_cfg, 0, sizeof(g_cfg));
  snprintf(g_cfg.bind, sizeof(g_cfg.bind), "0.0.0.0");
  g_cfg.port = 8077;
  snprintf(g_cfg.data_dir, sizeof(g_cfg.data_dir), "%s", HS_DEFAULT_DATA);
  g_cfg.log_level = LOG_INFO;
  g_cfg.patch_enabled = true;
  snprintf(g_cfg.title_id, sizeof(g_cfg.title_id), "PPSA01316");
  g_cfg.psn_bypass = true;
  snprintf(g_cfg.psn_country, sizeof(g_cfg.psn_country), "gb");
  snprintf(g_cfg.psn_language, sizeof(g_cfg.psn_language), "en-GB");
}

static char *trim(char *s) {
  while (isspace((unsigned char)*s)) s++;
  char *e = s + strlen(s);
  while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
  return s;
}

static int parse_int(const char *key, const char *v, int *out, int min, int max) {
  char *end;
  errno = 0;
  long n = strtol(v, &end, 10);
  if (errno || *end || end == v || n < min || n > max) {
    fprintf(stderr, "config: %s must be an integer in [%d, %d], got \"%s\"\n", key, min, max, v);
    return -1;
  }
  *out = (int)n;
  return 0;
}

static int parse_bool(const char *key, const char *v, bool *out) {
  if (!strcmp(v, "1") || str_ieq(v, "true") || str_ieq(v, "yes") || str_ieq(v, "on")) { *out = true; return 0; }
  if (!strcmp(v, "0") || str_ieq(v, "false") || str_ieq(v, "no") || str_ieq(v, "off")) { *out = false; return 0; }
  fprintf(stderr, "config: %s must be true or false, got \"%s\"\n", key, v);
  return -1;
}

#define COPY(field) snprintf(g_cfg.field, sizeof(g_cfg.field), "%s", v)

static int apply(const char *k, const char *v) {
  if (!strcmp(k, "bind")) COPY(bind);
  else if (!strcmp(k, "port")) return parse_int(k, v, &g_cfg.port, 0, 65535);
  else if (!strcmp(k, "data_dir")) COPY(data_dir);
  else if (!strcmp(k, "log_path")) COPY(log_path);
  else if (!strcmp(k, "log_level")) {
    if (str_ieq(v, "debug")) g_cfg.log_level = LOG_DEBUG;
    else if (str_ieq(v, "info")) g_cfg.log_level = LOG_INFO;
    else if (str_ieq(v, "warn")) g_cfg.log_level = LOG_WARN;
    else if (str_ieq(v, "error")) g_cfg.log_level = LOG_ERROR;
    else { fprintf(stderr, "config: log_level must be debug|info|warn|error\n"); return -1; }
  } else if (!strcmp(k, "patch")) return parse_bool(k, v, &g_cfg.patch_enabled);
  else if (!strcmp(k, "title_id")) COPY(title_id);
  else if (!strcmp(k, "patch_domain")) COPY(patch_domain);
  else if (!strcmp(k, "psn_bypass")) return parse_bool(k, v, &g_cfg.psn_bypass);
  else if (!strcmp(k, "psn_language")) COPY(psn_language);
  else if (!strcmp(k, "trace")) return parse_bool(k, v, &g_cfg.trace);
  else if (!strcmp(k, "psn_online_id")) COPY(psn_online_id);
  else if (!strcmp(k, "psn_account_id")) COPY(psn_account_id);
  else if (!strcmp(k, "psn_country")) COPY(psn_country);
  else if (!strcmp(k, "content_uri")) COPY(content_uri);
  else if (!strcmp(k, "mp_host")) COPY(mp_host);
  else if (!strcmp(k, "mps_address")) COPY(mps_address);
  else if (!strcmp(k, "mps_port")) return parse_int(k, v, &g_cfg.mps_port, 0, 65535);
  else if (!strcmp(k, "lan_access")) {
    if (str_ieq(v, "health")) g_cfg.lan_full = false;
    else if (str_ieq(v, "full")) g_cfg.lan_full = true;
    else { fprintf(stderr, "config: lan_access must be health or full\n"); return -1; }
  }
  else fprintf(stderr, "config: ignoring unknown key \"%s\"\n", k);
  return 0;
}

// Returns 0 on success. A missing file is fine (defaults are used).
int config_load(const char *path) {
  defaults();
  FILE *f = fopen(path, "r");
  int rc = 0;
  if (f) {
    char line[1024];
    int lineno = 0;
    while (fgets(line, sizeof(line), f)) {
      lineno++;
      char *s = trim(line);
      if (!*s || *s == '#' || *s == ';') continue;
      char *eq = strchr(s, '=');
      if (!eq) {
        fprintf(stderr, "config: %s:%d: expected key = value\n", path, lineno);
        rc = -1;
        continue;
      }
      *eq = '\0';
      if (apply(trim(s), trim(eq + 1))) rc = -1;
    }
    fclose(f);
  }

  if (!g_cfg.log_path[0]) snprintf(g_cfg.log_path, sizeof(g_cfg.log_path), "%s/server.log", g_cfg.data_dir);
  if (!g_cfg.patch_domain[0]) snprintf(g_cfg.patch_domain, sizeof(g_cfg.patch_domain), "127.0.0.1:%d", g_cfg.port);

  // The patcher writes "http://" + domain over the game's URL templates in place, so it has to fit.
  if (strlen(g_cfg.patch_domain) > 15) {
    fprintf(stderr, "config: patch_domain must be at most 15 characters\n");
    rc = -1;
  }
  return rc;
}
