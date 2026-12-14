// A copy of the player's data at each start: the saves (save/<user_id>.json) and the shared-content
// index (ugc/db.json) go to <data_dir>/backups/<UTC time>/, and the newest BACKUP_KEEP copies are
// kept. Both are written by rename (save.c, ugc.c), so a copy never catches half a file. The
// uploads the trace option keeps and the shared files themselves are not copied.
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hs.h"

#define BACKUP_KEEP      10
#define BACKUP_MAX_BYTES (64L * 1024 * 1024)  // skip the copy when the data is unexpectedly large

static bool is_json_file(const char *dir, const char *name, long *size) {
  size_t n = strlen(name);
  if (n < 6 || strcmp(name + n - 5, ".json") || name[0] == '.') return false;
  char p[900];
  snprintf(p, sizeof(p), "%s/%s", dir, name);
  struct stat st;
  if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) return false;
  if (size) *size = (long)st.st_size;
  return true;
}

static int copy_file(const char *from, const char *to) {
  FILE *in = fopen(from, "rb");
  if (!in) return -1;
  FILE *out = fopen(to, "wb");
  if (!out) {
    fclose(in);
    return -1;
  }
  char buf[16384];
  size_t n;
  int rc = 0;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
    if (fwrite(buf, 1, n, out) != n) {
      rc = -1;
      break;
    }
  if (ferror(in)) rc = -1;
  fclose(in);
  if (fclose(out) != 0) rc = -1;
  return rc;
}

static void remove_tree(const char *dir, int depth) {
  DIR *d = opendir(dir);
  if (d) {
    for (struct dirent *e; (e = readdir(d));) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      char p[900];
      snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
      struct stat st;
      if (lstat(p, &st) != 0) continue;
      if (S_ISDIR(st.st_mode)) {
        if (depth < 3) remove_tree(p, depth + 1);
      } else {
        unlink(p);
      }
    }
    closedir(d);
  }
  rmdir(dir);
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

// Removes the oldest backups beyond BACKUP_KEEP (the folder names sort by time).
static void prune(const char *root) {
  DIR *d = opendir(root);
  if (!d) return;
  char *names[256];
  int n = 0;
  for (struct dirent *e; (e = readdir(d)) && n < 256;)
    if (e->d_name[0] >= '0' && e->d_name[0] <= '9') names[n++] = strdup(e->d_name);
  closedir(d);
  qsort(names, (size_t)n, sizeof(names[0]), cmp_names);
  for (int i = 0; i < n; i++) {
    if (names[i] && i < n - BACKUP_KEEP) {
      char p[900];
      snprintf(p, sizeof(p), "%s/%s", root, names[i]);
      remove_tree(p, 0);
    }
    free(names[i]);
  }
}

void data_backup(void) {
  char save_dir[700], ugc_db[700], root[700];
  snprintf(save_dir, sizeof(save_dir), "%s/save", g_cfg.data_dir);
  snprintf(ugc_db, sizeof(ugc_db), "%s/ugc/db.json", g_cfg.data_dir);
  snprintf(root, sizeof(root), "%s/backups", g_cfg.data_dir);

  // What there is to copy, and how much.
  long total = 0, sz = 0;
  int  saves = 0;
  DIR *d = opendir(save_dir);
  if (d) {
    for (struct dirent *e; (e = readdir(d));)
      if (is_json_file(save_dir, e->d_name, &sz)) { saves++; total += sz; }
    closedir(d);
  }
  struct stat st;
  bool have_ugc = stat(ugc_db, &st) == 0 && S_ISREG(st.st_mode);
  if (have_ugc) total += (long)st.st_size;
  if (!saves && !have_ugc) return;  // nothing yet
  if (total > BACKUP_MAX_BYTES) {
    LOGW("backup: the saves are %ld bytes, larger than expected; no backup made this start", total);
    return;
  }

  // A folder of our own: a second start within the same second gets a suffix, never an existing copy.
  char stamp[32], dst[800];
  time_t t = time(NULL);
  struct tm tmv;
  gmtime_r(&t, &tmv);
  strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tmv);
  mkdirs(root);
  snprintf(dst, sizeof(dst), "%s/%s", root, stamp);
  for (int i = 1; mkdir(dst, 0755) != 0; i++) {
    if (i > 20) {
      LOGW("backup: cannot create a folder under %s: %s", root, strerror(errno));
      return;
    }
    snprintf(dst, sizeof(dst), "%s/%s-%d", root, stamp, i);
  }

  int rc = 0;
  if (saves) {
    char to_dir[900];
    snprintf(to_dir, sizeof(to_dir), "%s/save", dst);
    rc = mkdir(to_dir, 0755);
    d = rc == 0 ? opendir(save_dir) : NULL;
    if (d) {
      for (struct dirent *e; (e = readdir(d)) && !rc;) {
        if (!is_json_file(save_dir, e->d_name, NULL)) continue;
        char from[900], to[1000];
        snprintf(from, sizeof(from), "%s/%s", save_dir, e->d_name);
        snprintf(to, sizeof(to), "%s/%s", to_dir, e->d_name);
        rc = copy_file(from, to);
      }
      closedir(d);
    } else {
      rc = -1;
    }
  }
  if (!rc && have_ugc) {
    char to_dir[900], to[1000];
    snprintf(to_dir, sizeof(to_dir), "%s/ugc", dst);
    snprintf(to, sizeof(to), "%s/db.json", to_dir);
    rc = mkdir(to_dir, 0755) == 0 ? copy_file(ugc_db, to) : -1;
  }
  if (rc) {
    LOGW("backup: copying to %s failed (%s); removing the partial copy", dst, strerror(errno));
    remove_tree(dst, 0);
    return;
  }
  LOGI("backup: %d save(s)%s copied to %s (%ld bytes)", saves, have_ugc ? " and ugc/db.json" : "", dst, total);
  prune(root);
}
