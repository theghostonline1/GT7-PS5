// Diagnostics for the server's console app and its problem reports (diag.c). The same two files are
// in the HITMAN, 007 and GT7 servers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#include <jansson.h>

#include "hs.h"

// name/version of this payload, its data folder and log file, the Payload Manager folders that may
// hold its ELF (comma separated, e.g. "hitman-server,hitman-qjs"), and the titles it serves.
void diag_init(const char *name, const char *version, const char *data_dir, const char *log_path,
               const char *pm_slots, const char *titles);

// log.c: every line that reaches server.log, under log.c's lock (diag never logs while it holds its own).
void diag_log_line(const char *stamp, const char *level, const char *msg);

// http.c: one finished request. in is the size of what it sent; body is the response body (may be NULL), kept for
// non-2xx/3xx answers. status 0: it was not read to the end, and in is how much of its body came.
void diag_request(const char *peer, const char *method, const char *path, const char *query, size_t in, int status,
                  long ms, size_t bytes, const char *body, size_t body_len);
// Requests under this path are also kept apart: a crash record has the last of them, however many others came after.
void diag_keep(const char *prefix);
// The repo's own lines for a crash record, written after the kernel's.
void diag_on_crash(void (*fill)(FILE *f));

// The console's libraries the server's patch works with (comma separated, without .sprx): for these, /__status says whether
// the running game has the console's own copy or one that came with the game.
void diag_libs(const char *names);

// The patcher's timeline: "waiting", "pid N seen", "patched", each hook's state... Repeats are dropped.
void diag_phase(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// One build-table or patch site and what was found there (upserted by name). clear starts a new game.
void diag_site(const char *name, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void diag_sites_clear(void);
// Something the player should see named in the app (a hook that failed, an unsupported build...).
void diag_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// A game-specific value for the app (HITMAN online state, 007 HSM state, GT7 login step / CE code).
void diag_set(const char *key, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void diag_set_json(const char *key, json_t *value);  // steals value
// The patcher saw the game: pid > 0 running (once per pid), 0 gone (the kernel's lines are kept).
void diag_game(pid_t pid, const char *title);

// The repo's own fields for /__status (patcher line, backend...), added to the object it is given.
void diag_on_status(void (*fill)(json_t *status));

// /__status, /__log, /__file, /__klog and POST /__launch, for the console only. True when handled.
bool diag_handle(http_req_t *req, http_res_t *res);

// The console's path for p: on the Mac, $DIAG_ROOT + p, so tests can stand in for the console.
const char *diag_path(const char *p, char *out, size_t n);
