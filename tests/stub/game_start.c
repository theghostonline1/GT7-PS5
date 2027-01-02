// The patcher (server/src/patcher.c) against a simulated console: a game process that starts, the console's linker
// filling its import slots library by library, a crash and the start after it. Time is simulated, every call to the
// console takes some, and the linker goes on in between: that is where the patcher and the linker met.
//
// What the simulation does is what a console was seen to do (the times in server.log, and the SDK's source):
//  - the import slots are in a segment that is read-only. For each library the linker opens it, writes that library's
//    slots and closes it again. libSceNpManager comes first, libSceNpWebApi2 right after, libSceNpAuth 0.1 s later.
//  - when the segment isn't writable at the moment the linker writes, the start fails ("rtld reloc_jmpslot copyout()
//    failed", PRX_PROCESS_STARTUP_FAILURE) and the console starts the game again.
//  - kernel_mprotect changes the protection of the whole map entry the address is in, not of one page.
//  - a debugger write doesn't land on read-only data; it does on code.
//  - while the console app is in front the game is stopped (SSTOP in the process list).
//
// usage: game_start [-v]     exit 0 when every check passed
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int sim_usleep(unsigned us);
#define usleep sim_usleep
#define __PROSPERO__ 1
#ifndef PATCHER_C
#define PATCHER_C "../../server/src/patcher.c"
#endif
#include PATCHER_C
#include "../../server/src/signin.c"
#undef usleep

#define BASE      0x400000
#define IMAGE     0x7800000
#define MS        1000
#define NLIBS     83        // libraries the game imports from
#define LIB_US    2500      // from one library to the next
#define OPEN_US   90        // how long the segment stays open for one: a quarter of the starts die with 0.2.3's patcher
#define REAL_FN   0x800cf0000  // where a bound slot points

enum { E_TEXT, E_RO, E_IMPORTS, E_RW, NENTRIES };
typedef struct {
  pid_t          pid;
  int64_t        start, link_at, linked, dead, gone;  // simulated us; 0 = not (yet)
  int64_t        dies_at;                             // it crashes by itself then
  int64_t        keys_at;                             // the channel keys are made then
  const build_t *b;
  uint8_t       *mem;
  struct { intptr_t lo, hi; int prot; } e[NENTRIES];
  int            lib;       // the library the linker is at
  bool           open;
  int64_t        seen;      // the patcher's diag_game for it
  int64_t        stubs_at;  // every PLT entry jumps to the stub area
  int64_t        urls_at;   // every URL template is ours
  int            early;     // writes and protection changes in the import segment before the linker was done
  int            touched;   // the same, ever
  int64_t        hit_at, heal_at;  // something else is written over hit_va then, and taken back
  intptr_t       hit_va;
  uint8_t        hit[16], healed[16];
  int64_t        behind, front;    // behind the console app from .. to
} proc_t;

static int64_t g_now;
static proc_t  g_proc[4];
static int     g_nproc;
static bool    g_old_first = true;  // order of the process list
static int64_t g_dump = 4000 * MS;  // a crashed process stays this long
static int64_t g_until;
static jmp_buf g_out;
static bool    g_verbose;
static int     g_bad, g_checks;
static char    g_log[1 << 18];
static size_t  g_logn;
hs_config_t    g_cfg;

// ---------------------------------------------------------------- what patcher.c needs from the server
int64_t now_micros(void) { return g_now; }
void iso8601_now(char *out, size_t n) { snprintf(out, n, "T%.3f", (double)g_now / 1e6); }
void log_msg(int level, const char *fmt, ...) {
  if (level < LOG_INFO) return;
  char line[600];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  g_logn += (size_t)snprintf(g_log + g_logn, g_logn < sizeof(g_log) ? sizeof(g_log) - g_logn : 0, "%7.3f %s\n", (double)g_now / 1e6, line);
  if (g_logn >= sizeof(g_log)) g_logn = sizeof(g_log) - 1;
  if (g_verbose) printf("    %7.3f %s\n", (double)g_now / 1e6, line);
}
static int g_popups;  // "the game isn't signed in"
void notify(const char *fmt, ...) { g_popups += strstr(fmt, "isn't signed in") != NULL; }
bool str_ieq(const char *a, const char *b) { return !strcasecmp(a, b); }
bool str_iprefix(const char *s, const char *prefix) { return !strncasecmp(s, prefix, strlen(prefix)); }
void diag_phase(const char *fmt, ...) { (void)fmt; }
void diag_site(const char *name, const char *fmt, ...) { (void)name; (void)fmt; }
void diag_sites_clear(void) {}
void diag_warn(const char *fmt, ...) { (void)fmt; }
void diag_game(pid_t pid, const char *title) {
  (void)title;
  for (int i = 0; i < g_nproc; i++)
    if (g_proc[i].pid == pid && !g_proc[i].seen) g_proc[i].seen = g_now;
}
static int g_keys_read;
void channel_set_keys(const uint8_t *enc, size_t en, const uint8_t *mac, size_t mn) {
  (void)enc; (void)en; (void)mac; (void)mn;
  g_keys_read++;
}
int sceUserServiceInitialize(void *p) { (void)p; return 0; }
int sceUserServiceGetForegroundUser(int *u) { *u = 0x10000000; return 0; }
int sceUserServiceGetUserName(int u, char *name, size_t n) { (void)u; snprintf(name, n, "TestPlayer"); return 0; }

// ---------------------------------------------------------------- the game's image, made from its g_builds entry
static uint8_t *img(proc_t *p, intptr_t va) { return p->mem + va; }
static void put64(proc_t *p, intptr_t va, uint64_t v) { memcpy(img(p, va), &v, 8); }
static uint64_t get64(proc_t *p, intptr_t va) { uint64_t v; memcpy(&v, img(p, va), 8); return v; }

// Libraries in the linker's order; where ours are is how far apart their slots were seen filled.
static int lib_of(size_t hook) {
  switch (hook) {
  case H_WEBAPI_SEND: case H_WEBAPI_READ: return 24;
  case H_AUTH_CREATE: case H_AUTH_CODE: case H_AUTH_POLL: case H_AUTH_DELETE: case H_AUTH_TIMEOUT: case H_ID_TOKEN: return 62;
  case H_NAT_INFO: return 70;
  default: return 20;
  }
}

static proc_t *spawn(const build_t *b, int64_t at, int64_t link_after) {
  proc_t *p = &g_proc[g_nproc];
  memset(p, 0, sizeof(*p));
  p->pid = 100 + 3 * g_nproc++;
  p->b = b;
  p->start = at;
  p->link_at = at + link_after - 20 * LIB_US;  // link_after is when libSceNpManager's turn comes
  p->mem = mmap(NULL, IMAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  intptr_t lo = INTPTR_MAX, hi = 0;
  for (size_t i = 0; i < NHOOKS; i++) {
    if (!b->got[i]) continue;
    if (b->got[i] < lo) lo = b->got[i];
    if (b->got[i] > hi) hi = b->got[i];
    int32_t rel = (int32_t)(b->got[i] - (b->plt[i] + 6)), idx = (int32_t)i;
    memcpy(img(p, b->plt[i]), "\xFF\x25", 2);
    memcpy(img(p, b->plt[i] + 2), &rel, 4);
    *img(p, b->plt[i] + 6) = 0x68;
    memcpy(img(p, b->plt[i] + 7), &idx, 4);
    put64(p, b->got[i], (uint64_t)(BASE + b->plt[i] + 6));  // not bound: back into the PLT entry
  }
  for (int i = 0; i < b->ntrace; i++) {
    int32_t rel = (int32_t)(b->trace[i].got - (b->trace[i].plt + 6));
    if (*img(p, b->trace[i].plt)) continue;
    memcpy(img(p, b->trace[i].plt), "\xFF\x25", 2);
    memcpy(img(p, b->trace[i].plt + 2), &rel, 4);
  }
  intptr_t text = (b->stub_area + PAGE - 1) & ~(intptr_t)(PAGE - 1);
  lo &= ~(intptr_t)(PAGE - 1);
  hi = (hi + PAGE) & ~(intptr_t)(PAGE - 1);
  p->e[E_TEXT].hi = text;
  p->e[E_TEXT].prot = PROT_EXEC;
  p->e[E_RO].lo = text, p->e[E_RO].hi = lo, p->e[E_RO].prot = PROT_READ;
  p->e[E_IMPORTS].lo = lo, p->e[E_IMPORTS].hi = hi, p->e[E_IMPORTS].prot = PROT_READ;
  p->e[E_RW].lo = hi, p->e[E_RW].hi = IMAGE, p->e[E_RW].prot = PROT_READ | PROT_WRITE;
  for (size_t k = 0; k < NBUILDS; k++)  // where another build has its URLs this one has something else
    for (int j = 0; j < g_builds[k].nsites; j++) memset(img(p, g_builds[k].sites[j].va), 'x', 64);
  for (int j = 0; j < b->nsites; j++) {
    char orig[96], repl[96];
    site_text(&b->sites[j], orig, sizeof(orig), repl, sizeof(repl));
    memcpy(img(p, b->sites[j].va), orig, strlen(orig) + 1);
  }
  for (int j = 0; j < b->ncode; j++) memcpy(img(p, b->code[j].va), b->code[j].orig, b->code[j].n);
  if (b->cache_jae) memcpy(img(p, b->cache_jae), "\x73\x08", 2);
  return p;
}

static proc_t *alive(pid_t pid) {
  for (int i = 0; i < g_nproc; i++)
    if (g_proc[i].pid == pid && g_now >= g_proc[i].start && !(g_proc[i].gone && g_now >= g_proc[i].gone)) return &g_proc[i];
  return NULL;
}

static int entry(proc_t *p, intptr_t addr) {
  for (int i = 0; i < NENTRIES; i++)
    if (addr - BASE >= p->e[i].lo && addr - BASE < p->e[i].hi) return i;
  return -1;
}

static bool mine(proc_t *p, size_t hook) {  // the hook's PLT entry jumps into the stub area
  int32_t rel;
  memcpy(&rel, img(p, p->b->plt[hook] + 1), 4);
  intptr_t to = p->b->plt[hook] + 5 + rel;
  return *img(p, p->b->plt[hook]) == 0xE9 && to >= p->b->stub_area && to < p->b->stub_area + (intptr_t)STUB_LEN(p->b);
}

static void die(proc_t *p) {
  p->dead = g_now;
  p->gone = g_now + g_dump;
}

// One process up to g_now.
static void run(proc_t *p) {
  if (g_now < p->start || p->dead) return;
  if (p->dies_at && g_now >= p->dies_at) {
    die(p);
    return;
  }
  if (p->hit_at && g_now >= p->hit_at) {
    memcpy(p->healed, img(p, p->hit_va), sizeof(p->healed));
    memcpy(img(p, p->hit_va), p->hit, sizeof(p->hit));
    p->hit_at = 0;
  }
  if (p->heal_at && !p->hit_at && g_now >= p->heal_at) {
    memcpy(img(p, p->hit_va), p->healed, sizeof(p->healed));
    p->heal_at = 0;
  }
  if (p->keys_at && g_now >= p->keys_at) {  // both vectors get their end
    put64(p, p->b->chan_enc + 8, get64(p, p->b->chan_enc) + 32);
    put64(p, p->b->chan_mac + 8, get64(p, p->b->chan_mac) + 32);
    p->keys_at = 0;
  }
  while (!p->linked && !p->dead) {
    int64_t at = p->link_at + (int64_t)p->lib * LIB_US;
    if (!p->open) {
      if (g_now < at) break;
      p->e[E_IMPORTS].prot = PROT_READ | PROT_WRITE;
      p->open = true;
    }
    if (g_now < at + OPEN_US) break;  // its slots are written now
    if (!(p->e[E_IMPORTS].prot & PROT_WRITE)) {
      if (g_verbose) printf("    %7.3f [console] rtld reloc_jmpslot copyout() failed, library %d\n", (double)g_now / 1e6, p->lib);
      die(p);
      return;
    }
    for (size_t i = 0; i < NHOOKS; i++)
      if (p->b->got[i] && lib_of(i) == p->lib) put64(p, p->b->got[i], REAL_FN + 0x100 * i);
    p->e[E_IMPORTS].prot = PROT_READ;
    p->open = false;
    if (++p->lib == NLIBS) p->linked = g_now;
  }
  if (!p->stubs_at) {
    size_t n = 0;
    for (size_t i = 0; i < NHOOKS; i++) n += !p->b->got[i] || mine(p, i);
    if (n == NHOOKS) p->stubs_at = g_now;
  }
  if (!p->urls_at) {
    int n = 0;
    for (int j = 0; j < p->b->nsites; j++) n += !memcmp(img(p, p->b->sites[j].va), "http://", 7);
    if (n == p->b->nsites) p->urls_at = g_now;
  }
}

static void pass(int64_t us) {  // simulated time goes by, from one thing the linker does to the next
  for (int64_t to = g_now + us; g_now < to;) {
    int64_t next = to;
    for (int i = 0; i < g_nproc; i++) {
      const proc_t *p = &g_proc[i];
      int64_t       at = p->linked || p->dead ? to : p->link_at + (int64_t)p->lib * LIB_US + (p->open ? OPEN_US : 0);
      if (at > g_now && at < next) next = at;
    }
    g_now = next;
    for (int i = 0; i < g_nproc; i++) run(&g_proc[i]);
  }
}
static int sim_usleep(unsigned us) {
  pass(us);
  if (g_now >= g_until) longjmp(g_out, 1);
  return 0;
}

// ---------------------------------------------------------------- the console's calls
#define CALL_US 250  // the patcher's slot writes were 2 ms apart on a console, at 6 to 8 calls each
static void touch(proc_t *p, int e) {
  if (e != E_IMPORTS) return;
  p->touched++;
  if (!p->linked) p->early++;
}
static int copy(pid_t pid, intptr_t addr, void *out, const void *in, size_t n, bool debugger) {
  pass(CALL_US);
  proc_t *p = alive(pid);
  int     e = p ? entry(p, addr) : -1;
  if (e < 0 || p->dead) return -1;
  if (out) memcpy(out, img(p, addr - BASE), n);
  if (in) {
    if (debugger && !(p->e[e].prot & (PROT_WRITE | PROT_EXEC))) return -1;
    touch(p, e);
    memcpy(img(p, addr - BASE), in, n);
  }
  return 0;
}
int mdbg_copyout(pid_t pid, intptr_t addr, void *buf, size_t n) { return copy(pid, addr, buf, NULL, n, true); }
int mdbg_copyin(pid_t pid, const void *buf, intptr_t addr, size_t n) { return copy(pid, addr, NULL, buf, n, true); }
int kernel_proc_copyout(pid_t pid, intptr_t addr, void *buf, size_t n) { return copy(pid, addr, buf, NULL, n, false); }
int kernel_proc_copyin(pid_t pid, const void *buf, intptr_t addr, size_t n) { return copy(pid, addr, NULL, buf, n, false); }
int kernel_get_vmem_protection(pid_t pid, intptr_t addr, size_t n) {
  (void)n;
  pass(CALL_US);
  proc_t *p = alive(pid);
  int     e = p ? entry(p, addr) : -1;
  return e < 0 ? -1 : p->e[e].prot;
}
int kernel_mprotect(pid_t pid, intptr_t addr, size_t n, int prot) {
  (void)n;
  pass(CALL_US);
  proc_t *p = alive(pid);
  int     e = p ? entry(p, addr) : -1;
  if (e < 0) return -1;
  touch(p, e);
  p->e[e].prot = prot;
  return 0;
}
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t h) { (void)h; return alive(pid) ? BASE : 0; }
int kernel_dynlib_handle(pid_t pid, const char *name, uint32_t *h) { (void)pid; (void)name; (void)h; return -1; }
intptr_t kernel_dynlib_dlsym(pid_t pid, uint32_t h, const char *sym) { (void)pid; (void)h; (void)sym; return 0; }

int sysctl(const int *mib, unsigned n, void *out, size_t *len, const void *in, size_t inlen) {
  (void)mib; (void)n; (void)in; (void)inlen;
  pass(CALL_US);
  struct kinfo_proc k[5];
  int count = 0;
  for (int j = 0; j < g_nproc; j++) {
    proc_t *p = &g_proc[g_old_first ? j : g_nproc - 1 - j];
    if (!alive(p->pid)) continue;
    struct kinfo_proc *o = &k[count++];
    memset(o, 0, sizeof(*o));
    o->ki_structsize = sizeof(*o);
    o->ki_pid = p->pid;
    o->ki_start.tv_sec = 1000 + p->start / 1000000;
    o->ki_start.tv_usec = (int)(p->start % 1000000);
    o->ki_stat = p->behind && g_now >= p->behind && g_now < p->front ? SSTOP : 2;
    snprintf(o->ki_comm, sizeof(o->ki_comm), "eboot.bin");
  }
  if (out) memcpy(out, k, (size_t)count * sizeof(k[0]));
  *len = (size_t)count * sizeof(k[0]);
  return 0;
}
int sceKernelGetAppInfo(pid_t pid, app_info_t *info) {
  if (!alive(pid)) return -1;
  snprintf(info->title_id, sizeof(info->title_id), "%.9s", "PPSA01316");
  return 0;
}

// ---------------------------------------------------------------- the checks
static char g_case[160];
static void check(const char *what, bool ok) {
  g_checks++;
  if (ok) return;
  g_bad++;
  printf("FAIL %s: %s\n", g_case, what);
}
static bool logged(const char *text) { return strstr(g_log, text) != NULL; }
static bool in_stubs(proc_t *p, intptr_t addr) {
  return addr >= BASE + p->b->stub_area && addr < BASE + p->b->stub_area + (intptr_t)STUB_LEN(p->b);
}
static intptr_t lead(proc_t *p, size_t hook) {  // where the game's call to this import ends up
  const uint8_t *e = img(p, p->b->plt[hook]);
  int32_t        rel;
  memcpy(&rel, e + (e[0] == 0xE9 ? 1 : 2), 4);
  return e[0] == 0xE9 ? BASE + p->b->plt[hook] + 5 + rel : (intptr_t)get64(p, p->b->plt[hook] + 6 + rel);
}

static void reset(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_case, sizeof(g_case), fmt, ap);
  va_end(ap);
  for (int i = 0; i < g_nproc; i++) munmap(g_proc[i].mem, IMAGE);
  memset(g_proc, 0, sizeof(g_proc));
  g_nproc = 0;
  g_now = 1;
  g_logn = 0;
  g_log[0] = 0;
  g_keys_read = g_popups = 0;
  g_old_first = true;
  g_dump = 4000 * MS;
  g_hooked_pid = -1;
  memset(&g_in, 0, sizeof(g_in));
  if (g_verbose) printf("--- %s\n", g_case);
}
static void play(int64_t until) {
  g_until = until;
  if (!setjmp(g_out)) patcher_main(NULL);
}

// A start that went well: the linker was left alone, and the stubs and URLs were there before the game ran.
static void good_start(proc_t *p, const char *who) {
  char w[200];
  #define SAY(...) (snprintf(w, sizeof(w), __VA_ARGS__), w)
  check(SAY("%s: the game gets through linking", who), p->linked && !p->dead);
  check(SAY("%s: nothing is written to the import slots' page before they are bound (%d times)", who, p->early), !p->early);
  check(SAY("%s: the stubs are in before the linker is done", who), p->stubs_at && p->linked && p->stubs_at < p->linked);
  check(SAY("%s: the URLs are in before the linker is done", who), p->urls_at && p->linked && p->urls_at < p->linked);
  // These two run the real function from their stub, through the slot.
  for (size_t i = 0; i < NHOOKS; i++)
    if (p->b->got[i] && (i == H_CHECK_CALLBACK || i == H_NAT_INFO))
      check(SAY("%s: %s's slot still leads to the real function", who, HOOK_NAMES[i]), get64(p, p->b->got[i]) == REAL_FN + 0x100 * i);
}

// How long after the patcher found the game libSceNpManager's slots were bound, in ms, in starts on a console.
static const int STARTS[] = {843, 854, 863, 830, 763, 784, 868, 786, 1324, 509, 574, 563, 555,  559,
                             537, 567, 320, 458, 491, 1030, 573, 467, 569, 575, 1330, 551, 566, 551};
#define NSTARTS (sizeof(STARTS) / sizeof(STARTS[0]))

int main(int argc, char **argv) {
  g_verbose = argc > 1 && !strcmp(argv[1], "-v");
  g_cfg.psn_bypass = g_cfg.patch_enabled = true;
  snprintf(g_cfg.title_id, sizeof(g_cfg.title_id), "PPSA01316");
  snprintf(g_cfg.patch_domain, sizeof(g_cfg.patch_domain), "127.0.0.1:8077");
  snprintf(g_cfg.psn_online_id, sizeof(g_cfg.psn_online_id), "TestPlayer");
  snprintf(g_cfg.psn_country, sizeof(g_cfg.psn_country), "gb");
  snprintf(g_cfg.psn_language, sizeof(g_cfg.psn_language), "en-GB");

  for (size_t bi = 0; bi < NBUILDS; bi++) {
    const build_t *b = &g_builds[bi];
    int            died = 0;

    // 1. Starts as they were timed, and each a little later.
    for (size_t s = 0; s < NSTARTS; s++)
      for (int shift = 0; shift < 4; shift++) {
        reset("%s, linked after %d ms, shift %d", b->version, STARTS[s], shift);
        proc_t *p = spawn(b, 10 * MS, STARTS[s] * MS + shift * 700);
        play(4000 * MS);
        died += p->dead != 0;
        good_start(p, "start");
      }
    printf("%s: %zu starts, %d of them died\n", b->version, NSTARTS * 4, died);

    // 2. The game crashes in its first seconds (here on its own) and is started again: the old process is still being
    // dumped, or just gone, and comes first or last in the list. The new one is patched as early as any other.
    for (int crash = 300; crash <= 9300; crash += 1500)
      for (int variant = 0; variant < 4; variant++) {
        reset("%s, crashed after %d ms and started again, variant %d", b->version, crash, variant);
        g_old_first = variant & 1;
        g_dump = variant & 2 ? 15000 * MS : 500 * MS;
        proc_t *one = spawn(b, 10 * MS, 560 * MS), *two = spawn(b, (crash + 1000) * MS, 560 * MS);
        one->dies_at = crash * MS;
        play((crash + 4000) * MS);
        check("the second start is seen within 0.2 s", two->seen && two->seen - two->start < 200 * MS);
        good_start(two, "second start");
        if (crash == 300) check("the log says the first one ended while it was being linked", logged("ended before the console was done linking it"));
      }

    // 2b. The stubs fit in this version's padding, also with the longest name, and tracing never costs the sign-in: what
    // doesn't fit isn't traced (1.700 has 3664 bytes of padding).
    for (int trace = 0; trace < 2; trace++) {
      reset("%s, the longest name, trace %s", b->version, trace ? "on" : "off");
      snprintf(g_cfg.psn_online_id, sizeof(g_cfg.psn_online_id), "Sixteen_Letters_");
      g_cfg.trace = trace;
      proc_t *p = spawn(b, 10 * MS, 560 * MS);
      play(4000 * MS);
      good_start(p, "start");
      size_t bytes = 0;
      char  *at = strstr(g_log, " bytes of PSN stubs");
      while (at && at > g_log && at[-1] != ' ') at--;
      check("the log says how many bytes the stubs take", at && sscanf(at, "%zu", &bytes) == 1 && bytes);
      check("they fit in the padding", bytes < STUB_LEN(b));
      int traced = 0;
      for (int i = 0; i < b->ntrace; i++) traced += img(p, b->trace[i].plt)[0] == 0xE9;
      check("imports are traced only when that is on", trace ? traced > 0 || !b->ring : !traced);
      printf("%s: %zu bytes of stubs in %zu, %d of %d imports traced\n", b->version, bytes, STUB_LEN(b), traced, b->ntrace);
      snprintf(g_cfg.psn_online_id, sizeof(g_cfg.psn_online_id), "TestPlayer");
      g_cfg.trace = false;
    }

    // 3. An entry the patcher can't use (other bytes in it): that import goes through its slot, after the linker.
    for (int shift = 0; shift < 8; shift++) {
      reset("%s, one PLT entry holds other bytes, shift %d", b->version, shift);
      proc_t *p = spawn(b, 10 * MS, 560 * MS + shift * 300);
      memset(img(p, b->plt[H_STATE]), 0x90, 6);
      play(6000 * MS);
      check("the game gets through linking", p->linked && !p->dead);
      check("nothing is written to the import slots' page before they are bound", !p->early);
      check("the import's slot leads to its stub in the end", in_stubs(p, (intptr_t)get64(p, b->got[H_STATE])));
      check("the slots' page is read-only again", p->e[E_IMPORTS].prot == PROT_READ);
      check("the other imports' slots are left alone", get64(p, b->got[H_ACCOUNT_ID]) == REAL_FN + 0x100 * H_ACCOUNT_ID);
    }

    // 4. The server is loaded when the game already runs, and loaded again (an update) with other stubs in place.
    reset("%s, the game was running before the server", b->version);
    proc_t *p = spawn(b, 10 * MS, 560 * MS);
    pass(20000 * MS);
    play(g_now + 2000 * MS);
    for (size_t i = 0; i < NHOOKS; i++)
      if (b->got[i]) check("every import leads to its stub", in_stubs(p, lead(p, i)));
    check("the import slots' page is left alone", !p->touched);
    for (size_t i = 0; i < NHOOKS; i++) {  // an older server had this stub 16 bytes further on
      int32_t rel;
      memcpy(&rel, img(p, b->plt[i] + 1), 4);
      rel += 16;
      if (b->got[i]) memcpy(img(p, b->plt[i] + 1), &rel, 4);
    }
    g_hooked_pid = -1;
    play(g_now + 2000 * MS);
    for (size_t i = 0; i < NHOOKS; i++)
      if (b->got[i]) check("after an update every import leads to its new stub", lead(p, i) == g_stub_addr[i]);

    // 5. The channel keys, which the game makes later: read soon after they are there, also in the first 15 s.
    if (b->chan_enc) {
      reset("%s, channel keys", b->version);
      p = spawn(b, 10 * MS, 560 * MS);
      intptr_t at = b->chan_mac + 0x400;  // any writable place
      p->keys_at = 5000 * MS;
      for (int k = 0; k < 2; k++) {
        intptr_t v = k ? b->chan_mac : b->chan_enc;
        put64(p, v, (uint64_t)(BASE + at));
        put64(p, v + 8, (uint64_t)(BASE + at));
      }
      play(5200 * MS);
      check("keys read once, within 0.2 s", g_keys_read == 1);
    }

    // 6. What we keep in the game's memory is looked at once a second. The text that lands there is from a crash report:
    // pieces of a save upload in the registers.
    static const char JSON_BIT[17] = "=\",\"magic\":\"Sav";
    struct { const char *name; intptr_t va; } own[] = {{"sign-in token", b->strdata}, {"sign-in code", b->strdata + 0x100}, {"callback slots", slots_va(b)}};
    char line[256];
    reset("%s, what is ours stays ours", b->version);
    p = spawn(b, 10 * MS, 560 * MS);
    play(3000 * MS);
    put64(p, slots_va(b), BASE + 0x1000);  // the game registers its callbacks
    put64(p, slots_va(b) + 8, 0xe400001000);
    put64(p, slots_va(b) + 0x10, BASE + 0x2000);
    *img(p, slots_va(b) + 0x20) = 3;
    play(20000 * MS);
    patcher_own(line, sizeof(line));
    check("all three are ours, and it says when it looked", !strncmp(line, "sign-in token ours, sign-in code ours, callback slots ours; last looked at T19.", 79) ||
                                                                 !strncmp(line, "sign-in token ours, sign-in code ours, callback slots ours; last looked at T18.", 79));
    check("and the log says nothing", !logged("isn't ours any more"));
    // Memory of the game's that it clears or hands out while it runs. Ours was in both of them once.
    static const struct { const char *version, *what; intptr_t va; size_t n; } THEIRS[] = {
        {"01.710.000", "the table it clears when it first uses it (0x3e70fe0)", 0x6c0d140, 0x2e00},
        {"01.690.000", "its 5 MiB memory pool, full", 0x708f1a0, 0x500000},
    };
    for (size_t i = 0; i < sizeof(THEIRS) / sizeof(THEIRS[0]); i++)
      if (!strcmp(THEIRS[i].version, b->version)) {
        reset("%s, the game uses %s", b->version, THEIRS[i].what);
        p = spawn(b, 10 * MS, 560 * MS);
        play(3000 * MS);
        memset(img(p, THEIRS[i].va), i ? 0x5a : 0, THEIRS[i].n);
        play(8000 * MS);
        patcher_own(line, sizeof(line));
        check("what we keep in its memory is still ours", !strstr(line, "NOT OURS"));
        check("and the log says nothing about it", !logged("isn't ours any more"));
      }
    for (int i = 0; i < 3; i++)
      for (int heal = 0; heal < 3; heal++) {  // for good, for 4 s, for a moment (a game behind an app reads back as zeros)
        reset("%s, the %s is written over, variant %d", b->version, own[i].name, heal);
        p = spawn(b, 10 * MS, 560 * MS);
        p->hit_va = own[i].va;
        if (heal < 2 || i == 2) memcpy(p->hit, JSON_BIT, 16);
        p->hit_at = 5000 * MS;
        p->heal_at = heal ? (heal == 1 ? 9000 : 5900) * MS : 0;
        play(12000 * MS);
        char want[80];
        patcher_own(line, sizeof(line));
        snprintf(want, sizeof(want), "%s NOT OURS since T5.", own[i].name);
        check("the state names it, with the time", (strstr(line, want) != NULL) == (heal == 0) || (heal == 0 && strstr(line, "NOT OURS since T6.0")));
        check("the log names it once", logged("isn't ours any more") == (heal < 2));
        if (heal < 2) check("with what is there now", logged("it starts with 3d 22 2c 22 6d 61 67 69 63"));
        check("and when it is back", logged("is ours again") == (heal == 1));
        char *first = strstr(g_log, "isn't ours any more");
        check("not every second", !first || !strstr(first + 1, "isn't ours any more"));
      }

    // 7. Patched is not signed in. A game that stays quiet is named after it ran for 60 s, and what its sign-in takes from
    // us is in the log with it. The time it was behind the console app doesn't count.
    for (int seen = 0; seen < 3; seen++) {  // its callbacks: registered with the console before the patch, with us, and called
      reset("%s, it never signs in, callbacks %d", b->version, seen);
      p = spawn(b, 10 * MS, 560 * MS);
      p->behind = 20000 * MS, p->front = 50000 * MS;
      play(3000 * MS);
      check("it is signing in", !strcmp(state_of(&g_in), "signing in") && g_in.pid == p->pid);
      if (seen) {
        put64(p, slots_va(b), BASE + 0x1000);
        put64(p, slots_va(b) + 0x10, BASE + 0x2000);
        *img(p, slots_va(b) + 0x20) = seen == 1 ? 3 : 0;
      }
      play(85000 * MS);  // 55 s without the time behind the app
      check("not named too early", !strcmp(state_of(&g_in), "signing in") && !logged("isn't signed in") && !g_popups);
      play(95000 * MS);
      check("then it isn't signed in", !strcmp(state_of(&g_in), "not signed in") && g_popups == 1);
      check("the log says so, and that nothing was asked for", logged("the game isn't signed in after 60 s (no request yet; "));
      static const char *const CB[] = {"signed-in callback never registered with us, network callback never registered with us",
                                       "signed-in callback registered, not told yet, network callback registered, not told yet",
                                       "signed-in callback told, network callback told"};
      check("and how the game's callbacks stand", logged(CB[seen]));
      check("and the issuer id", !b->issuer_var || logged("NP issuer id 0x100, written 1 times"));
      play(200000 * MS);
      char *first = strstr(g_log, "the game isn't signed in");
      check("once", first && !strstr(first + 1, "the game isn't signed in") && g_popups == 1);
      signin_request("/analytics/report_error_code", false, "CE-210716");
      check("a code that comes later is named too, without another popup", logged("it reports error CE-210716") && g_popups == 1);
      signin_request("/reward/get_list", true, NULL);
      check("and when it signs in after all", !strcmp(state_of(&g_in), "signed in") && logged("the game signed in, "));
    }
    reset("%s, it signs in, crashes and is started again", b->version);
    p = spawn(b, 10 * MS, 560 * MS);
    p->dies_at = 100000 * MS;
    proc_t *next = spawn(b, 101000 * MS, 560 * MS);
    play(9000 * MS);
    signin_request("/portal/connect", false, NULL);
    signin_request("/auth/sign_in", false, NULL);
    signin_request("/save/get_save_history", true, NULL);
    play(99000 * MS);
    check("signed in, and nothing else is said", !strcmp(state_of(&g_in), "signed in") && !logged("isn't signed in") && !g_popups);
    play(103000 * MS);
    check("the next start has to sign in by itself", g_in.pid == next->pid && !strcmp(state_of(&g_in), "signing in"));
  }
  printf("%s: %d checks, %d failed\n", g_bad ? "FAIL" : "ok", g_checks, g_bad);
  return g_bad != 0;
}
