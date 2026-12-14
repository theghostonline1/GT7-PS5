// The PSN identity the game and the backend use (online id, account id, country).
//
// With psn_online_id and psn_account_id unset it is derived from the PS5 user name, and the save's
// user_id is derived from that account id (api.c), so renaming the PS5 user, or starting the server
// under another user, changed the user_id and the player's saves seemed gone. The identity derived
// on the first run is now kept in <data_dir>/player_identity ("<account id> <online id>") and used
// from then on. Config values still win, and deleting the file derives a new one.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hs.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            g_have;  // g_online/g_account hold the kept identity
static char            g_online[17];
static uint64_t        g_account;

static bool online_id_ok(const char *s) {
  size_t n = strlen(s);
  if (n < 3 || n > 16) return false;
  for (; *s; s++)
    if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '-' || *s == '_'))
      return false;
  return true;
}

static void identity_path(char *out, size_t n) { snprintf(out, n, "%s/player_identity", g_cfg.data_dir); }

static bool load_kept(char online_id[17], uint64_t *account_id) {
  char path[600], line[128] = "", acc[32] = "", oid[32] = "";
  identity_path(path, sizeof(path));
  FILE *f = fopen(path, "r");
  if (!f) return false;
  bool ok = fgets(line, sizeof(line), f) != NULL;
  fclose(f);
  if (!ok || sscanf(line, "%31s %31s", acc, oid) != 2 || !online_id_ok(oid)) {
    LOGW("identity: %s is not \"<account id> <online id>\", deriving the identity again", path);
    return false;
  }
  char *end = NULL;
  errno = 0;
  unsigned long long v = strtoull(acc, &end, 10);
  if (errno || !end || *end || !v) {
    LOGW("identity: %s has no valid account id, deriving the identity again", path);
    return false;
  }
  memset(online_id, 0, 17);
  memcpy(online_id, oid, strlen(oid));  // 3..16 characters (online_id_ok)
  *account_id = (uint64_t)v;
  return true;
}

static void keep(const char *online_id, uint64_t account_id) {
  char path[600], tmp[620];
  identity_path(path, sizeof(path));
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "w");
  if (!f) {
    LOGW("identity: cannot write %s: %s", tmp, strerror(errno));
    return;
  }
  bool ok = fprintf(f, "%llu %s\n", (unsigned long long)account_id, online_id) > 0;
  if (fclose(f) != 0) ok = false;
  if (!ok || rename(tmp, path) != 0) {
    LOGW("identity: cannot write %s: %s", path, strerror(errno));
    remove(tmp);
    return;
  }
  LOGI("identity: kept %s / %llu in %s, so the player stays the same if the PS5 user name changes", online_id,
       (unsigned long long)account_id, path);
}

void psn_identity(char online_id[17], uint64_t *account_id, char country[4]) {
  // Either config value set: the player chose the identity, nothing is kept.
  if (g_cfg.psn_online_id[0] || strtoull(g_cfg.psn_account_id, NULL, 10)) {
    psn_identity_derive(online_id, account_id, country);
    return;
  }
  pthread_mutex_lock(&g_lock);
  if (!g_have) {
    if (load_kept(g_online, &g_account)) {
      LOGI("identity: using %s / %llu from %s/player_identity", g_online, (unsigned long long)g_account, g_cfg.data_dir);
    } else {
      char c[4];
      psn_identity_derive(g_online, &g_account, c);
      // "GT7Driver" is the stand-in when no PS5 user name could be read: not kept, so a later start
      // that can read the name still gets the player's usual identity.
      if (strcmp(g_online, "GT7Driver")) keep(g_online, g_account);
      else LOGW("identity: no PS5 user name available, using GT7Driver for this run without keeping it");
    }
    g_have = true;
  }
  memset(online_id, 0, 17);
  memcpy(online_id, g_online, sizeof(g_online));
  *account_id = g_account;
  pthread_mutex_unlock(&g_lock);
  memset(country, 0, 4);
  memcpy(country, g_cfg.psn_country, strlen(g_cfg.psn_country) < 2 ? strlen(g_cfg.psn_country) : 2);
}
