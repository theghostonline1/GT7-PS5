// Points the running game at this server, in memory, with no file changes. GT7's generated API
// clients build their base URLs from templates in rodata:
//   "https://{service}.{stage}.{base_domain}/<svc>"  -> "http://<domain>/<svc>"
//   "https://static.{stage}.{base_domain}/<svc>"     -> "http://<domain>/static/<svc>"
//   "https://portal.{stage}.{base_domain}"           -> "http://<domain>/portal"
//   "https://asset.{stage}.{base_domain}"            -> "http://<domain>/asset"
// The host is written into the template itself, so the result does not depend on what the portal's
// url_variables would have filled in. The asset host ("https://asset.{stage}.{base_domain}") is left
// alone: the game fetches PDI's public delivery files (weekly challenges, dealership rotations, event
// images) itself and keeps a cache of them. Plus the PSN stubs below. Addresses differ per game build,
// so each supported build has a table (g_builds); a build is only used when every site holds exactly
// the expected bytes.
#include "hs.h"
#include "diag.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef __PROSPERO__
void patcher_start(void) {
  LOGI("patcher: host build, not patching anything");
}
void patcher_status(char *out, size_t n) {
  snprintf(out, n, "not available in host builds");
}
void patcher_own(char *out, size_t n) {
  snprintf(out, n, "not available in host builds");
}
void patcher_login(char *out, size_t n) {
  snprintf(out, n, "not available in host builds");
}
void psn_identity(char online_id[17], uint64_t *account_id, char country[4]) {
  snprintf(online_id, 17, "%s", g_cfg.psn_online_id[0] ? g_cfg.psn_online_id : "GT7Driver");
  *account_id = strtoull(g_cfg.psn_account_id, NULL, 10);
  if (!*account_id) *account_id = 0x1000000000000001ULL;
  memset(country, 0, 4);
  memcpy(country, g_cfg.psn_country, strlen(g_cfg.psn_country) < 2 ? strlen(g_cfg.psn_country) : 2);
}
#else

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#include "x86stub.h"

// The title id starts at byte 16 (seen on FW 13.60). Oversized so the kernel never writes past it.
typedef struct {
  uint32_t app_id;
  uint32_t unknown1[2];
  uint32_t app_type;
  char     title_id[10];
  char     rest[0x200];
} app_info_t;

int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

// One URL template site: its eboot virtual address (text at VA 0, file offset - 0x4000), the kind of
// template, and the service path it ends in.
enum { T_API, T_STATIC, T_PORTAL, T_ASSET, T_DOMAIN };
typedef struct {
  intptr_t    va;
  int         kind;
  const char *svc;
} site_t;

// The NP imports the online flow goes through.
enum {
  H_ONLINE_ID, H_ACCOUNT_ID, H_COUNTRY, H_STATE, H_SIGNED_UP, H_STATE_CB,
  H_AUTH_CREATE, H_AUTH_CODE, H_AUTH_POLL, H_AUTH_DELETE, H_PREMIUM, H_REACHABILITY,
  H_REQ_CREATE_ASYNC, H_REQ_CREATE, H_REQ_POLL, H_REQ_DELETE, H_PREMIUM_NOTIFY, H_AUTH_TIMEOUT,
  H_REQ_ABORT, H_REACH_CHECK, H_REACH_CB, H_LANGUAGE, H_CHECK_CALLBACK,
  H_WEBAPI_SEND, H_WEBAPI_READ, H_ID_TOKEN, H_NAT_INFO, NHOOKS
};
static const char *const HOOK_NAMES[NHOOKS] = {
    "sceNpGetOnlineId", "sceNpGetAccountIdA", "sceNpGetAccountCountryA", "sceNpGetState", "sceNpHasSignedUp",
    "sceNpRegisterStateCallbackA", "sceNpAuthCreateAsyncRequest", "sceNpAuthGetAuthorizationCodeV3",
    "sceNpAuthPollAsync", "sceNpAuthDeleteRequest", "sceNpCheckPremium", "sceNpGetNpReachabilityState",
    "sceNpCreateAsyncRequest", "sceNpCreateRequest", "sceNpPollAsync", "sceNpDeleteRequest", "sceNpNotifyPremiumFeature",
    "sceNpAuthSetTimeout",
    // Imported by NID only (the names are the NIDs' hash preimages): OzKvTvg3ZYU, KfGZg2y73oM,
    // hw5KNqAAels, 3Tcz5bNCfZQ.
    "sceNpAbortRequest", "sceNpCheckNpReachability", "sceNpRegisterNpReachabilityStateCallback",
    "sceNpGetAccountLanguage2", "sceNpCheckCallback", "sceNpWebApi2SendRequest", "sceNpWebApi2ReadData",
    "sceNpAuthGetIdTokenV3", "sceNetCtlGetNatInfo",
};

typedef struct {
  intptr_t    plt, got;
  const char *name;
  int         deref;  // 1: record the 16 bytes rsi points at (sockaddr); 2: as text; 3: text at rsi + text at rdx
} trace_t;

// A few bytes of game code changed in place: written when they still hold orig, left alone when they
// already hold want, reported when they hold anything else.
typedef struct {
  intptr_t    va;
  uint8_t     n;
  uint8_t     orig[40], want[40];
  const char *what;
} code_patch_t;

typedef struct {
  const char   *version;
  const site_t *sites;
  int           nsites;
  intptr_t      stub_area;  // padding after the end of text, up to the next 16 KiB page
  intptr_t      got[NHOOKS];
  intptr_t      plt[NHOOKS];  // each import's PLT entry ("jmp [rip+got]")
  const trace_t *trace;
  int            ntrace;
  intptr_t       ring;       // spare bytes at the end of the last writable page (the trace ring); 0 = no room for one
  intptr_t       issuer_var; // NP issuer id global (int); 0 = "unknown" makes portal return CE-210716
  intptr_t       cache_jae;  // b102c0 TTL branch (jae): forced to jmp so the auth-token cache always refetches
  intptr_t       idtok_read; // sign_in "mov rbx,[rsp+0x268]; test; je" after the id-token cache read (unused)
  intptr_t       code_read;  // sign_in same, after the auth-code cache read (unused)
  intptr_t       plant;      // scratch bss where we build the id-token/auth-code std::string objects (unused)
  intptr_t       fetch_idtok; // id-token fetcher entry: replaced with a stub that builds the JWT string
  intptr_t       fetch_code;  // auth-code fetcher entry: replaced with a stub that builds the code string
  intptr_t       str_ctor;    // the game's std::string(const char*, size_t) ctor (FUN_009a71e0)
  intptr_t       strdata;     // readable committed data page for the token/code text (code pages are XO)
  const code_patch_t *code;   // in-place code changes (the push channel URL)
  int            ncode;
  intptr_t       chan_enc;    // channel FilterType1 ChaCha20 key: std::vector<u8> {begin, end}, XOR mask (32 bytes) at +0x18
  intptr_t       chan_mac;    // channel FilterType1 MAC key, same layout
  size_t         stub_len;    // bytes of padding at stub_area up to the next page; 0 = STUB_AREA_LEN
  bool           ring_pad;    // the ring's page is padding in the read-only data: make it writable first
  intptr_t       slots;       // the NP callback slots, when they aren't in the ring's page; 0 = ring + CB_SLOTS
} build_t;
// ring, slots and strdata have to be padding: behind the end of a segment's memory, in its last page. An address inside a
// segment is the game's, also when nothing seems to use it (tests/build_table_test.py checks this in a build's eboot).
#define STUB_LEN(b) ((b)->stub_len ? (b)->stub_len : (size_t)STUB_AREA_LEN)

// 01.710.000 (EU PPSA01316), decrypted eboot sha1 e2d62112...4ff6be0f07 (tools/selfdump).
static const site_t SITES_1710[] = {
    {0x476d13f, T_STATIC, "championship"}, {0x476d1a1, T_API, "milestone"},   {0x476d232, T_API, "save"},
    {0x47a22e6, T_API, "auth"},            {0x47a233b, T_API, "discover"},    {0x47bd74e, T_API, "collection"},
    {0x47bd792, T_STATIC, "discover"},     {0x47d8c50, T_API, "analytics"},   {0x47d8cf2, T_API, "notice"},
    {0x47f46e9, T_API, "matching"},        {0x4860b81, T_API, "item"},        {0x4860c14, T_API, "ugc"},
    {0x48b12f9, T_API, "championship"},    {0x48b135b, T_API, "entitlement"}, {0x48cbc8e, T_API, "gtnow"},
    {0x490245c, T_API, "report"},          {0x496dd75, T_API, "team_matching"}, {0x49a3b3e, T_API, "ranking"},
    {0x49be998, T_STATIC, "entitlement"},  {0x49be9d9, T_API, "file"},        {0x49bea70, T_STATIC, "server"},
    {0x49f55e3, T_API, "event"},       {0x49f5676, T_API, "reward"},
    {0x4a0fee3, T_API, "course_record"},   {0x4a0ff90, T_API, "multiplay"},   {0x4a4664f, T_PORTAL, ""},
    {0x4a61238, T_API, "stats"},           {0x4a7ca78, T_API, "activity"},    {0x4a7cbef, T_API, "room"},
    {0x4a7cc52, T_API, "user"},
};

// Imports traced at runtime (diagnostics, config trace = on): the PLT entry jumps to a stub that calls
// the real function through its GOT slot and appends {index, return value} to a ring in the spare tail
// of the game's last writable page.
static const trace_t TRACE_1710[] = {
    {0x3f0b850, 0x55dfa98, "sceNetConnect", 1},
    {0x3f0b9a0, 0x55dfb40, "sceNetResolverStartNtoa", 2},
    {0x3f0b990, 0x55dfb38, "sceNetResolverStartAton", 0},
    {0x3f0ba10, 0x55dfb78, "sceNetSocket", 0},
    {0x3f0c2a0, 0x55dffc0, "sceSslCreateConnection", 0},
    {0x3f0c2c0, 0x55dffd0, "sceSslConnect", 0},
    {0x3f0ba80, 0x55dfbb0, "sceNetCtlGetState", 0},
    {0x3f0ba90, 0x55dfbb8, "sceNetCtlGetInfo", 0},
    {0x3f0ba50, 0x55dfb98, "sceNetCtlRegisterCallback", 0},
    {0x3f0ba70, 0x55dfba8, "sceNetCtlGetResult", 0},
    {0x3f0bcb0, 0x55dfcc8, "sceNpBandwidthTestInitStartUpload", 0},
    {0x3f0bcc0, 0x55dfcd0, "libSceNpUtility:hqzi1IHdQQQ", 0},
    {0x3f0bcf0, 0x55dfce8, "sceNpBandwidthTestAbort", 0},
    {0x3f0bce0, 0x55dfce0, "sceNpBandwidthTestShutdown", 0},
    {0x3f0cc70, 0x55e04a8, "sceNpGameIntentInitialize", 0},
    {0x3f0c220, 0x55dff80, "sceSigninDialogOpen", 0},
    {0x3f0ca90, 0x55e03b8, "sceNpWebApi2CreateRequest", 3},
    {0x3f0ca80, 0x55e03b0, "sceNpWebApi2CreateUserContext", 0},
    {0x3f0cb40, 0x55e0410, "sceNpWebApi2PushEventCreateFilter", 0},
    {0x3f0cb90, 0x55e0438, "sceNpWebApi2PushEventCreatePushContext", 0},
    {0x3f0cbb0, 0x55e0448, "sceNpWebApi2PushEventStartPushContextCallback", 0},
    {0x3f0cbc0, 0x55e0450, "sceNpSessionSignalingInitialize", 0},
    {0x3f0cbd0, 0x55e0458, "sceNpSessionSignalingCreateContext2", 0},
    {0x3f0cbe0, 0x55e0460, "sceNpSessionSignalingRequestPrepare", 0},
    {0x3f0cc00, 0x55e0470, "sceNpSessionSignalingActivateUser", 0},
    {0x3f0cc10, 0x55e0478, "sceNpSessionSignalingActivateSession", 2},
    {0x3f0cc20, 0x55e0480, "sceNpSessionSignalingDeactivate", 0},
    {0x3f0cc30, 0x55e0488, "sceNpSessionSignalingGetConnectionInfo", 0},
    {0x3f0cc40, 0x55e0490, "sceNpSessionSignalingGetConnectionStatus", 0},
    {0x3f0cc50, 0x55e0498, "sceNpSessionSignalingGetConnectionFromPeerAddress2", 0},
    {0x3f0cc60, 0x55e04a0, "sceNpSessionSignalingGetLocalNetInfo", 0},
};
#define NTRACE_1710 (sizeof(TRACE_1710) / sizeof(TRACE_1710[0]))
#define RING_ENTRIES 64  // 32-byte entries after a 16-byte header

// The push channel. After sign_in, login (0xb13f20) turns the notice service URL into the channel URL:
// scheme 4 (wss; the URL scheme table at 0x5d19450 is http 1, https 2, ws 3, wss 4) and the host with its
// first label replaced by "channel" (127.0.0.1 -> channel.0.0.1, which never resolves). Make it ws and
// keep the host and port: jump from the start of the host rewrite to its end (the temporary string it
// would build is zeroed just before, so its cleanup frees nothing). The skipped block also sets
// r12 = rsp+0x40, which the std::function built right after relies on, so the patch does that first.
static const code_patch_t CODE_1710[] = {
    {0xb13fd5, 1, {0x04}, {0x03}, "channel scheme wss -> ws"},
    {0xb1400f, 10, {0x49, 0x8d, 0x47, 0x58, 0x49, 0x83, 0x7f, 0x70, 0x10, 0x4d},
     {0x4c, 0x8d, 0x64, 0x24, 0x40, 0xe9, 0xe2, 0x00, 0x00, 0x00}, "channel host = API host"},  // lea r12,[rsp+0x40]; jmp 0xb140fb
    // The game's downloader keeps its "body is type1" flag (task+0x144) across requests, so after one type1 asset
    // download every later download is run through FilterType1. In memory mode the decoded bytes can then not
    // be read back (0xce210740: the save download fails, "RequestDownloadSaveData Error result=false").
    // Decide it per response: clear the flag, then the Content-Encoding: type1 check sets it again.
    {0x3964cc0, 14, {0x41, 0x83, 0xbe, 0x44, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x85, 0xbb, 0x00, 0x00, 0x00},
     {0x41, 0xc7, 0x86, 0x44, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90}, "downloader: type1 decided per response"},
};

// 01.670.000 (EU PPSA01316), decrypted eboot sha1 9788f67a...b4d5894b (ps5-eboot-dump). Same 30 templates.
static const site_t SITES_1670[] = {
    {0x4880702, T_STATIC, "championship"}, {0x4880764, T_API, "milestone"},   {0x48807fb, T_API, "save"},
    {0x48b50ac, T_API, "auth"},            {0x48b5101, T_API, "discover"},    {0x48d0279, T_API, "collection"},
    {0x48d02cc, T_STATIC, "discover"},     {0x48ea8c7, T_API, "analytics"},   {0x48ea977, T_API, "notice"},
    {0x4905ce7, T_API, "matching"},        {0x496e490, T_API, "item"},        {0x496e542, T_API, "ugc"},
    {0x49bdf54, T_API, "championship"},    {0x49bdfbb, T_API, "entitlement"}, {0x49d8292, T_API, "gtnow"},
    {0x4a0dbd5, T_API, "report"},          {0x4a77d44, T_API, "team_matching"}, {0x4aace7e, T_API, "ranking"},
    {0x4ac7256, T_STATIC, "entitlement"},  {0x4ac7297, T_API, "file"},        {0x4ac7336, T_STATIC, "server"},
    {0x4afc9c6, T_API, "event"},       {0x4afca72, T_API, "reward"},
    {0x4b16b19, T_API, "course_record"},   {0x4b16bc6, T_API, "multiplay"},   {0x4b4c508, T_PORTAL, ""},
    {0x4b669dc, T_API, "stats"},           {0x4b82bfe, T_API, "activity"},    {0x4b82d68, T_API, "room"},
    {0x4b82dc3, T_API, "user"},
};

static const trace_t TRACE_1670[] = {
    {0x3f43250, 0x56f3d78, "sceNetConnect", 1},
    {0x3f431f0, 0x56f3d48, "sceNetResolverStartNtoa", 2},
    {0x3f430f0, 0x56f3cc8, "sceNetResolverStartAton", 0},
    {0x3f431a0, 0x56f3d20, "sceNetSocket", 0},
    {0x3f43b10, 0x56f41d8, "sceSslCreateConnection", 0},
    {0x3f43b40, 0x56f41f0, "sceSslConnect", 0},
    {0x3f432c0, 0x56f3db0, "sceNetCtlGetNatInfo", 0},
    {0x3f432f0, 0x56f3dc8, "sceNetCtlGetState", 0},
    {0x3f432b0, 0x56f3da8, "sceNetCtlGetInfo", 0},
    {0x3f432e0, 0x56f3dc0, "sceNetCtlRegisterCallback", 0},
    {0x3f43290, 0x56f3d98, "sceNetCtlGetResult", 0},
    {0x3f43500, 0x56f3ed0, "sceNpBandwidthTestInitStartUpload", 0},
    {0x3f43530, 0x56f3ee8, "libSceNpUtility:hqzi1IHdQQQ", 0},
    {0x3f43510, 0x56f3ed8, "sceNpBandwidthTestAbort", 0},
    {0x3f43540, 0x56f3ef0, "sceNpBandwidthTestShutdown", 0},
    {0x3f44410, 0x56f4658, "sceNpGameIntentInitialize", 0},
    {0x3f43a50, 0x56f4178, "sceSigninDialogOpen", 0},
    {0x3f44270, 0x56f4588, "sceNpWebApi2CreateRequest", 3},
    {0x3f44330, 0x56f45e8, "sceNpWebApi2CreateUserContext", 0},
    {0x3f44230, 0x56f4568, "sceNpWebApi2PushEventCreateFilter", 0},
    {0x3f442e0, 0x56f45c0, "sceNpWebApi2PushEventCreatePushContext", 0},
    {0x3f442b0, 0x56f45a8, "sceNpWebApi2PushEventStartPushContextCallback", 0},
};
#define NTRACE_1670 (sizeof(TRACE_1670) / sizeof(TRACE_1670[0]))

// The same three changes as 1.710. Login (0x5da4b0) sets the scheme with "mov dword [r14], 4" and rewrites the
// host from 0x5da5eb; the jump starts after the temporary string is zeroed (0x5da5f3), and r12/r13/r15 are
// set before it, so nothing else is needed. The downloader's type1 flag is at [rbx+0x12c] in this build.
static const code_patch_t CODE_1670[] = {
    {0x5da5b5, 1, {0x04}, {0x03}, "channel scheme wss -> ws"},
    {0x5da614, 5, {0xe8, 0x57, 0xbc, 0xb7, 0xff}, {0xe9, 0x56, 0x00, 0x00, 0x00}, "channel host = API host"},  // jmp 0x5da66f
    {0x3ae3631, 13, {0x83, 0xbb, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x85, 0xed, 0x01, 0x00, 0x00},
     {0xc7, 0x83, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90}, "downloader: type1 decided per response"},
};

// 01.690.000 (EU PPSA01316), eboot sha1 af3428c5...67949954d5. Sites, imports, issuer and stub area by
// tools/port_build.py; the code addresses by class and import, as 1.690 is built like 1.670 (std::string is 0x28 bytes
// with the text at +8): the fetchers are the callers of libSceNpAuth's id-token and auth-code imports, the cache is the
// only function with its TTL division, the keys are FilterType1's (vtable 0x5b24d40: decode 0x6a6d60, encode 0x81b3e0).
static const site_t SITES_1690[] = {
    {0x4ce5682, T_STATIC, "championship"}, {0x4ce56e4, T_API, "milestone"}, {0x4ce577b, T_API, "save"},
    {0x4d19d62, T_API, "auth"}, {0x4d19db7, T_API, "discover"}, {0x4d34b3c, T_API, "collection"},
    {0x4d34b8f, T_STATIC, "discover"}, {0x4d4f70f, T_API, "analytics"}, {0x4d4f7bf, T_API, "notice"},
    {0x4d6a8c5, T_API, "matching"}, {0x4dd550d, T_API, "item"}, {0x4dd55bf, T_API, "ugc"},
    {0x4e24dad, T_API, "championship"}, {0x4e24e14, T_API, "entitlement"}, {0x4e3f406, T_API, "gtnow"},
    {0x4e74f7e, T_API, "report"}, {0x4edf607, T_API, "team_matching"}, {0x4f14bca, T_API, "ranking"},
    {0x4f2f2f1, T_STATIC, "entitlement"}, {0x4f2f332, T_API, "file"}, {0x4f2f3d1, T_STATIC, "server"},
    {0x4f65496, T_API, "event"}, {0x4f65542, T_API, "reward"}, {0x4f7f779, T_API, "course_record"},
    {0x4f7f826, T_API, "multiplay"}, {0x4fb572e, T_PORTAL, ""}, {0x4fcfe32, T_API, "stats"},
    {0x4feb1ff, T_API, "activity"}, {0x4feb386, T_API, "room"}, {0x4feb3ef, T_API, "user"},
};

static const trace_t TRACE_1690[] = {
    {0x43a74d0, 0x5b419a8, "sceNetConnect", 1},
    {0x43a7620, 0x5b41a50, "sceNetResolverStartNtoa", 2},
    {0x43a7610, 0x5b41a48, "sceNetResolverStartAton", 0},
    {0x43a7690, 0x5b41a88, "sceNetSocket", 0},
    {0x43a7f20, 0x5b41ed0, "sceSslCreateConnection", 0},
    {0x43a7f40, 0x5b41ee0, "sceSslConnect", 0},
    {0x43a7700, 0x5b41ac0, "sceNetCtlGetState", 0},
    {0x43a7710, 0x5b41ac8, "sceNetCtlGetInfo", 0},
    {0x43a76d0, 0x5b41aa8, "sceNetCtlRegisterCallback", 0},
    {0x43a76f0, 0x5b41ab8, "sceNetCtlGetResult", 0},
    {0x43a7930, 0x5b41bd8, "sceNpBandwidthTestInitStartUpload", 0},
    {0x43a7940, 0x5b41be0, "libSceNpUtility:hqzi1IHdQQQ", 0},
    {0x43a7970, 0x5b41bf8, "sceNpBandwidthTestAbort", 0},
    {0x43a7960, 0x5b41bf0, "sceNpBandwidthTestShutdown", 0},
    {0x43a88d0, 0x5b423a8, "sceNpGameIntentInitialize", 0},
    {0x43a7ea0, 0x5b41e90, "sceSigninDialogOpen", 0},
    {0x43a86f0, 0x5b422b8, "sceNpWebApi2CreateRequest", 3},
    {0x43a86e0, 0x5b422b0, "sceNpWebApi2CreateUserContext", 0},
    {0x43a87a0, 0x5b42310, "sceNpWebApi2PushEventCreateFilter", 0},
    {0x43a87f0, 0x5b42338, "sceNpWebApi2PushEventCreatePushContext", 0},
    {0x43a8810, 0x5b42348, "sceNpWebApi2PushEventStartPushContextCallback", 0},
    {0x43a8820, 0x5b42350, "sceNpSessionSignalingInitialize", 0},
    {0x43a8830, 0x5b42358, "sceNpSessionSignalingCreateContext2", 0},
    {0x43a8840, 0x5b42360, "sceNpSessionSignalingRequestPrepare", 0},
    {0x43a8860, 0x5b42370, "sceNpSessionSignalingActivateUser", 0},
    {0x43a8870, 0x5b42378, "sceNpSessionSignalingActivateSession", 2},
    {0x43a8880, 0x5b42380, "sceNpSessionSignalingDeactivate", 0},
    {0x43a8890, 0x5b42388, "sceNpSessionSignalingGetConnectionInfo", 0},
    {0x43a88a0, 0x5b42390, "sceNpSessionSignalingGetConnectionStatus", 0},
    {0x43a88b0, 0x5b42398, "sceNpSessionSignalingGetConnectionFromPeerAddress2", 0},
    {0x43a88c0, 0x5b423a0, "sceNpSessionSignalingGetLocalNetInfo", 0},
};
#define NTRACE_1690 (sizeof(TRACE_1690) / sizeof(TRACE_1690[0]))

// Login is 0xf32eb0. The temporary string is zeroed at 0xf32ff7, the host is assigned back by 0xf3306a.
static const code_patch_t CODE_1690[] = {
    {0xf32fb5, 1, {0x04}, {0x03}, "channel scheme wss -> ws"},
    {0xf3300f, 5, {0xe8, 0x2c, 0xf5, 0x12, 0xff}, {0xe9, 0x56, 0x00, 0x00, 0x00}, "channel host = API host"},  // jmp 0xf3306a
    {0x3efa22d, 13, {0x83, 0xbb, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x85, 0x66, 0x02, 0x00, 0x00},
     {0xc7, 0x83, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90}, "downloader: type1 decided per response"},
};

// 01.700.000 (US PPSA01317), eboot sha1 124be0cc...1834aed421. Sites, imports, issuer and stub area by tools/port_build.py; the code
// addresses from 1.690, which is built the same way: the fetchers, the string constructor and the cache branch are the same
// instructions there, login is the only function with the channel label, and the keys are FilterType1's (vtable 0x595c408:
// decode 0x6f70b0, encode 0x6f5900). Checked against the eboot, it has not run on a console yet.
static const site_t SITES_1700[] = {
    {0x4b2302b, T_STATIC, "championship"}, {0x4b2308d, T_API, "milestone"}, {0x4b23124, T_API, "save"},
    {0x4b578d7, T_API, "auth"}, {0x4b5792c, T_API, "discover"}, {0x4b72786, T_API, "collection"},
    {0x4b727d9, T_STATIC, "discover"}, {0x4b8d4a5, T_API, "analytics"}, {0x4b8d555, T_API, "notice"},
    {0x4ba8817, T_API, "matching"}, {0x4c1377e, T_API, "item"}, {0x4c13830, T_API, "ugc"},
    {0x4c63233, T_API, "championship"}, {0x4c6329a, T_API, "entitlement"}, {0x4c7d8de, T_API, "gtnow"},
    {0x4cb35e6, T_API, "report"}, {0x4d1df6f, T_API, "team_matching"}, {0x4d53576, T_API, "ranking"},
    {0x4d6dcdc, T_STATIC, "entitlement"}, {0x4d6dd1d, T_API, "file"}, {0x4d6ddbc, T_STATIC, "server"},
    {0x4da40b6, T_API, "event"}, {0x4da4162, T_API, "reward"}, {0x4dbe514, T_API, "course_record"},
    {0x4dbe5c1, T_API, "multiplay"}, {0x4df478a, T_PORTAL, ""}, {0x4e0eed9, T_API, "stats"},
    {0x4e2a2f2, T_API, "activity"}, {0x4e2a479, T_API, "room"}, {0x4e2a4e2, T_API, "user"},
};

static const trace_t TRACE_1700[] = {
    {0x41e8500, 0x5979230, "sceNetConnect", 1},
    {0x41e8650, 0x59792d8, "sceNetResolverStartNtoa", 2},
    {0x41e8640, 0x59792d0, "sceNetResolverStartAton", 0},
    {0x41e86c0, 0x5979310, "sceNetSocket", 0},
    {0x41e8f50, 0x5979758, "sceSslCreateConnection", 0},
    {0x41e8f70, 0x5979768, "sceSslConnect", 0},
    {0x41e8730, 0x5979348, "sceNetCtlGetState", 0},
    {0x41e8740, 0x5979350, "sceNetCtlGetInfo", 0},
    {0x41e8700, 0x5979330, "sceNetCtlRegisterCallback", 0},
    {0x41e8720, 0x5979340, "sceNetCtlGetResult", 0},
    {0x41e8960, 0x5979460, "sceNpBandwidthTestInitStartUpload", 0},
    {0x41e8970, 0x5979468, "libSceNpUtility:hqzi1IHdQQQ", 0},
    {0x41e89a0, 0x5979480, "sceNpBandwidthTestAbort", 0},
    {0x41e8990, 0x5979478, "sceNpBandwidthTestShutdown", 0},
    {0x41e9900, 0x5979c30, "sceNpGameIntentInitialize", 0},
    {0x41e8ed0, 0x5979718, "sceSigninDialogOpen", 0},
    {0x41e9720, 0x5979b40, "sceNpWebApi2CreateRequest", 3},
    {0x41e9710, 0x5979b38, "sceNpWebApi2CreateUserContext", 0},
    {0x41e97d0, 0x5979b98, "sceNpWebApi2PushEventCreateFilter", 0},
    {0x41e9820, 0x5979bc0, "sceNpWebApi2PushEventCreatePushContext", 0},
    {0x41e9840, 0x5979bd0, "sceNpWebApi2PushEventStartPushContextCallback", 0},
    {0x41e9850, 0x5979bd8, "sceNpSessionSignalingInitialize", 0},
    {0x41e9860, 0x5979be0, "sceNpSessionSignalingCreateContext2", 0},
    {0x41e9870, 0x5979be8, "sceNpSessionSignalingRequestPrepare", 0},
    {0x41e9890, 0x5979bf8, "sceNpSessionSignalingActivateUser", 0},
    {0x41e98a0, 0x5979c00, "sceNpSessionSignalingActivateSession", 2},
    {0x41e98b0, 0x5979c08, "sceNpSessionSignalingDeactivate", 0},
    {0x41e98c0, 0x5979c10, "sceNpSessionSignalingGetConnectionInfo", 0},
    {0x41e98d0, 0x5979c18, "sceNpSessionSignalingGetConnectionStatus", 0},
    {0x41e98e0, 0x5979c20, "sceNpSessionSignalingGetConnectionFromPeerAddress2", 0},
    {0x41e98f0, 0x5979c28, "sceNpSessionSignalingGetLocalNetInfo", 0},
};
#define NTRACE_1700 (sizeof(TRACE_1700) / sizeof(TRACE_1700[0]))

// Login is 0xe80c90. The temporary string is zeroed at 0xe80d69, the host is assigned back by 0xe80dda.
static const code_patch_t CODE_1700[] = {
    {0xe80d28, 1, {0x04}, {0x03}, "channel scheme wss -> ws"},
    {0xe80d81, 5, {0xe8, 0x4a, 0x05, 0x1d, 0xff}, {0xe9, 0x54, 0x00, 0x00, 0x00}, "channel host = API host"},  // jmp 0xe80dda
    {0x3c5c8a9, 13, {0x83, 0xbb, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x85, 0x66, 0x02, 0x00, 0x00},
     {0xc7, 0x83, 0x2c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90}, "downloader: type1 decided per response"},
};

static const build_t g_builds[] = {
    // Text ends at 0x43aa18c: 7792 bytes of padding for the stubs. The writable memory ends at 0x758ff20, 224 bytes before
    // its page does: room for the callback slots, not for a trace ring. The sign-in text is only read, so it goes behind the
    // read-only data (ends 0x55d9f78), written like the URL templates in it. Two places that were wrong before:
    //  - the small writable segment's tail (0x55dc000-0x5b48000) is GNU_RELRO: the loader makes it read-only again after
    //    relocation, and writing there crashed the game 15 s after a clean patch (CE-108255-1, a 1.690 report, 2026-12-17).
    //  - 0x7580000 and 0x7584000 are in the last 60 KB of a 5 MiB memory pool of the game's (0x708f1a0-0x758f1a0, set up
    //    at 0x9c9be2), so they were the game's as soon as the pool got that full.
    {"01.690.000", SITES_1690, sizeof(SITES_1690) / sizeof(SITES_1690[0]), 0x43aa190,
     {0x5b41b80, 0x5b41b78, 0x5b41b88, 0x5b41b40, 0x5b41b58, 0x5b41b48, 0x5b41ad8, 0x5b41b00, 0x5b41af8, 0x5b41ae0,
      0x5b41bd0, 0x5b41b60, 0x5b41ba0, 0x5b41b98, 0x5b41bb8, 0x5b41bb0, 0x5b41b90, 0x5b41af0, 0x5b41ba8, 0x5b41bc8,
      0x5b41b68, 0x5b41bc0, 0x5b41b38, 0x5b422d0, 0x5b422d8, 0x5b41b08, 0x5b41ad0},
     {0x43a7880, 0x43a7870, 0x43a7890, 0x43a7800, 0x43a7830, 0x43a7810, 0x43a7730, 0x43a7780, 0x43a7770, 0x43a7740,
      0x43a7920, 0x43a7840, 0x43a78c0, 0x43a78b0, 0x43a78f0, 0x43a78e0, 0x43a78a0, 0x43a7760, 0x43a78d0, 0x43a7910,
      0x43a7850, 0x43a7900, 0x43a77f0, 0x43a8720, 0x43a8730, 0x43a7790, 0x43a7720},
     TRACE_1690, NTRACE_1690, 0, 0x70458f0, 0xd9ef25, 0, 0, 0, 0xb85020, 0xb857e0, 0x1c0bc0, 0x55da000,
     CODE_1690, sizeof(CODE_1690) / sizeof(CODE_1690[0]), 0x703f798, 0x703f7d8, 0, false, 0x758ff40},
    // Text ends at 0x41eb1ac: 3664 bytes of padding, the least of all builds. The writable memory ends at 0x73c6d20; the rest
    // of its page has the sign-in text (+0x20), the ring (0x73c7000, to +0x810) and the callback slots (+0xC00).
    {"01.700.000", SITES_1700, sizeof(SITES_1700) / sizeof(SITES_1700[0]), 0x41eb1b0,
     {0x5979408, 0x5979400, 0x5979410, 0x59793c8, 0x59793e0, 0x59793d0, 0x5979360, 0x5979388, 0x5979380, 0x5979368,
      0x5979458, 0x59793e8, 0x5979428, 0x5979420, 0x5979440, 0x5979438, 0x5979418, 0x5979378, 0x5979430, 0x5979450,
      0x59793f0, 0x5979448, 0x59793c0, 0x5979b58, 0x5979b60, 0x5979390, 0x5979358},
     {0x41e88b0, 0x41e88a0, 0x41e88c0, 0x41e8830, 0x41e8860, 0x41e8840, 0x41e8760, 0x41e87b0, 0x41e87a0, 0x41e8770,
      0x41e8950, 0x41e8870, 0x41e88f0, 0x41e88e0, 0x41e8920, 0x41e8910, 0x41e88d0, 0x41e8790, 0x41e8900, 0x41e8940,
      0x41e8880, 0x41e8930, 0x41e8820, 0x41e9750, 0x41e9760, 0x41e87c0, 0x41e8750},
     TRACE_1700, NTRACE_1700, 0x73c7000, 0x6e7c730, 0xe85655, 0, 0, 0, 0xf26920, 0xf270e0, 0x176dd0, 0x73c6d40,
     CODE_1700, sizeof(CODE_1700) / sizeof(CODE_1700[0]), 0x6e6b6b8, 0x6e6b6f8, 3664, false, 0},
    // Text ends at 0x3f0e72c: 6356 bytes of padding (the offline patch uses them for its own code).
    // GOT slots from ps5_dynlib.py. The writable memory ends at 0x7156ec8; the rest of its page has the ring (to +0x810),
    // the sign-in text (+0x880) and the callback slots (+0xC00). The text was at 0x6c0d380 up to 0.2.3, in a table of 64
    // entries the game has at 0x6c0d140 and clears when it first uses it (0x3e70fe0): the text was gone from then on
    // (found by akoi89).
    {"01.710.000", SITES_1710, sizeof(SITES_1710) / sizeof(SITES_1710[0]), 0x3f0e730,
     {0x55dfc70, 0x55dfc68, 0x55dfc78, 0x55dfc30, 0x55dfc48, 0x55dfc38, 0x55dfbc8, 0x55dfbf0, 0x55dfbe8, 0x55dfbd0,
      0x55dfcc0, 0x55dfc50, 0x55dfc90, 0x55dfc88, 0x55dfca8, 0x55dfca0, 0x55dfc80, 0x55dfbe0,
      0x55dfc98, 0x55dfcb8, 0x55dfc58, 0x55dfcb0, 0x55dfc28, 0x55e03d0, 0x55e03d8, 0x55dfbf8, 0x55dfbc0},
     {0x3f0bc00, 0x3f0bbf0, 0x3f0bc10, 0x3f0bb80, 0x3f0bbb0, 0x3f0bb90, 0x3f0bab0, 0x3f0bb00, 0x3f0baf0, 0x3f0bac0,
      0x3f0bca0, 0x3f0bbc0, 0x3f0bc40, 0x3f0bc30, 0x3f0bc70, 0x3f0bc60, 0x3f0bc20, 0x3f0bae0,
      0x3f0bc50, 0x3f0bc90, 0x3f0bbd0, 0x3f0bc80, 0x3f0bb70, 0x3f0cac0, 0x3f0cad0, 0x3f0bb10, 0x3f0baa0},
     TRACE_1710, NTRACE_1710, 0x7157000, 0x6c0d0e0, 0xb10356, 0, 0, 0, 0xb50570, 0xb4fb10, 0x9a71e0, 0x7157880,
     CODE_1710, sizeof(CODE_1710) / sizeof(CODE_1710[0]), 0x6bfc290, 0x6bfc2c8, 0, false, 0},
    // Text ends at 0x3f45c9c: 9056 bytes of padding. Bss ends at 0x7118850, so the ring is in the spare tail of
    // its 16 KiB page, and so is strdata. Fetchers: IdTokenCache/AuthCodeCache fetch -> 0xda94e0/0xe7fd70, which
    // build the string with str_ctor = std::string(const char*) at 0x1a2e00 (the text is NUL-terminated).
    // Cache TTL branch in CacheBase::get (0x5d8f50); issuer read by the portal request builder (0xff86e0). The
    // channel key globals are {?, begin, end, cap, mask[32]} here: +8 gives the 1.710 layout.
    {"01.670.000", SITES_1670, sizeof(SITES_1670) / sizeof(SITES_1670[0]), 0x3f45ca0,
     {0x56f3eb0, 0x56f3e48, 0x56f3e40, 0x56f3e88, 0x56f3e58, 0x56f3e50, 0x56f3dd0, 0x56f3df0, 0x56f3e00, 0x56f3de8,
      0x56f3e90, 0x56f3e80, 0x56f3ec8, 0x56f3e30, 0x56f3e98, 0x56f3e60, 0x56f3eb8, 0x56f3de0,
      0x56f3ea0, 0x56f3e38, 0x56f3e78, 0x56f3e70, 0x56f3ea8, 0x56f45c8, 0x56f4548, 0x56f3df8},
     {0x3f434c0, 0x3f433f0, 0x3f433e0, 0x3f43470, 0x3f43410, 0x3f43400, 0x3f43300, 0x3f43340, 0x3f43360, 0x3f43330,
      0x3f43480, 0x3f43460, 0x3f434f0, 0x3f433c0, 0x3f43490, 0x3f43420, 0x3f434d0, 0x3f43320,
      0x3f434a0, 0x3f433d0, 0x3f43450, 0x3f43440, 0x3f434b0, 0x3f442f0, 0x3f441f0, 0x3f43350},
     TRACE_1670, NTRACE_1670, 0x711b000, 0x6bce270, 0x5d8fe5, 0, 0, 0, 0xda94e0, 0xe7fd70, 0x1a2e00, 0x711a000,
     CODE_1670, sizeof(CODE_1670) / sizeof(CODE_1670[0]), 0x6bc80f0, 0x6bc8130, 0, false, 0},
};
#define NBUILDS (sizeof(g_builds) / sizeof(g_builds[0]))

#define PAGE       0x4000
#define POLL_US    20000
#define GIVE_UP_US (90 * 1000000)

static pthread_mutex_t g_status_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_status[256] = "not started";

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...) {
  char    buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  pthread_mutex_lock(&g_status_lock);
  bool changed = strcmp(buf, g_status) != 0;
  if (changed) LOGD("patcher: %s", buf);
  snprintf(g_status, sizeof(g_status), "%s", buf);
  pthread_mutex_unlock(&g_status_lock);
  if (changed) diag_phase("%s", buf);
}

void patcher_status(char *out, size_t n) {
  pthread_mutex_lock(&g_status_lock);
  snprintf(out, n, "%s", g_status);
  pthread_mutex_unlock(&g_status_lock);
}

// The template text a site holds in an unpatched eboot, and the text it gets.
static void site_text(const site_t *s, char *orig, size_t on, char *repl, size_t rn) {
  const char *d = g_cfg.patch_domain;
  switch (s->kind) {
  case T_API:
    snprintf(orig, on, "https://{service}.{stage}.{base_domain}/%s", s->svc);
    snprintf(repl, rn, "http://%s/%s", d, s->svc);
    break;
  case T_STATIC:
    snprintf(orig, on, "https://static.{stage}.{base_domain}/%s", s->svc);
    snprintf(repl, rn, "http://%s/static/%s", d, s->svc);
    break;
  case T_PORTAL:
    snprintf(orig, on, "https://portal.{stage}.{base_domain}");
    snprintf(repl, rn, "http://%s/portal", d);
    break;
  case T_ASSET:
    snprintf(orig, on, "https://asset.{stage}.{base_domain}");
    snprintf(repl, rn, "http://%s/asset", d);
    break;
  default:
    snprintf(orig, on, "vegas.granturismo-online.net");
    snprintf(repl, rn, "%s", d);
    break;
  }
}

static char g_title[10] = "PPSA01316";  // the running game's title (EU or US)

// The game is stopped while a Media app (the console app) is in front: its memory reads back
// zeros or stale pages and writes don't land, so the patcher waits (console 11-16).
static bool g_game_stopped;

// The newest GT7 process: one that crashed stays in the list while the console writes its crash report, and the game can
// be started again meanwhile.
static pid_t find_game(void) {
  int    mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t size = 0;
  if (sysctl(mib, 4, NULL, &size, NULL, 0)) return -1;
  size += 32 * sizeof(struct kinfo_proc);
  char *buf = malloc(size);
  if (!buf) return -1;
  pid_t          found = -1;
  struct timeval started = {0, 0};
  int            seen = 0;
  if (sysctl(mib, 4, buf, &size, NULL, 0) != 0) {
    set_status("process scan failed: %s", strerror(errno));
  } else {
    for (char *p = buf; p < buf + size;) {
      struct kinfo_proc *ki = (struct kinfo_proc *)p;
      if (ki->ki_structsize <= 0) break;
      p += ki->ki_structsize;
      if (strcmp(ki->ki_comm, "eboot.bin")) continue;
      app_info_t info;
      memset(&info, 0, sizeof(info));
      int rc = sceKernelGetAppInfo(ki->ki_pid, &info);
      seen++;
      if (rc == 0 && (!strncmp(info.title_id, g_cfg.title_id, 9) || !strncmp(info.title_id, "PPSA01317", 9))) {
        if (found > 0 && !timercmp(&ki->ki_start, &started, >)) continue;
        found = ki->ki_pid;
        started = ki->ki_start;
        g_game_stopped = ki->ki_stat == SSTOP;
        snprintf(g_title, sizeof(g_title), "%.9s", info.title_id);
        continue;
      }
      if (found < 0) set_status("waiting for GT7; eboot.bin pid %d has title \"%.9s\"", ki->ki_pid, info.title_id);
    }
    if (!seen && found < 0) set_status("waiting for GT7; no game running");
  }
  free(buf);
  return found;
}

static int mem_read(pid_t pid, intptr_t addr, void *buf, size_t n) {
  if (mdbg_copyout(pid, addr, buf, n) == 0) return 0;
  return kernel_proc_copyout(pid, addr, buf, n) == 0 ? 0 : -1;
}

// Compared in chunks, so writes longer than the buffer (the id-token text) are verified too.
static bool mem_equals(pid_t pid, intptr_t addr, const void *want, size_t n) {
  char got[128];
  for (size_t at = 0; at < n; at += sizeof(got)) {
    size_t k = n - at < sizeof(got) ? n - at : sizeof(got);
    if (mem_read(pid, addr + (intptr_t)at, got, k) || memcmp(got, (const char *)want + at, k)) return false;
  }
  return true;
}

// Debugger write first (copy-on-write into read-only pages); if it did not take, open the page up
// for a kernel copy and put its protection back.
static int mem_write(pid_t pid, intptr_t addr, const void *buf, size_t n) {
  if (mdbg_copyin(pid, buf, addr, n) == 0 && mem_equals(pid, addr, buf, n)) return 0;
  intptr_t page = addr & ~(intptr_t)(PAGE - 1);
  size_t   span = (size_t)(((addr + (intptr_t)n + PAGE - 1) & ~(intptr_t)(PAGE - 1)) - page);
  int      prot = kernel_get_vmem_protection(pid, page, span);
  if (prot <= 0) return -1;
  if (kernel_mprotect(pid, page, span, prot | PROT_READ | PROT_WRITE)) return -1;
  int rc = kernel_proc_copyin(pid, buf, addr, n);
  if (kernel_mprotect(pid, page, span, prot)) {
    LOGW("patcher: could not restore protection %d on 0x%lx after writing (the page stays writable)", prot, (long)page);
    rc = -1;
  }
  return rc == 0 && mem_equals(pid, addr, buf, n) ? 0 : -1;
}

// 1 patched, 0 original, -1 unreadable, -2 unexpected bytes. The replacement is NUL-padded to the
// original's length so nothing of the old text is left behind it.
static int site_check(pid_t pid, intptr_t base, const site_t *s, char *repl_out, size_t *n_out) {
  char orig[96], repl[96], cur[96];
  site_text(s, orig, sizeof(orig), repl, sizeof(repl));
  size_t n = strlen(orig) + 1;
  memset(repl + strlen(repl), 0, sizeof(repl) - strlen(repl));
  if (repl_out) memcpy(repl_out, repl, n);
  if (n_out) *n_out = n;
  if (mem_read(pid, base + s->va, cur, n)) return -1;
  // A suspended game (a Media app in front) reads back zeros: not readable yet, not another build.
  {
    size_t z = 0;
    while (z < n && !cur[z]) z++;
    if (z == n) return -1;
  }
  if (!memcmp(cur, repl, n)) return 1;
  if (!memcmp(cur, orig, n)) return 0;
  return -2;
}

static int detect_build(pid_t pid, intptr_t base) {
  for (size_t i = 0; i < NBUILDS; i++) {
    const build_t *b = &g_builds[i];
    int            ok = 0, unreadable = 0, other = 0, patched = 0;
    for (int j = 0; j < b->nsites; j++) {
      int st = site_check(pid, base, &b->sites[j], NULL, NULL);
      if (st >= 0) ok++;
      else if (st == -1) unreadable++;
      else other++;
      if (st == 1) patched++;
    }
    if (!unreadable)
      diag_site(b->version, "%d of %d URL sites match (%d patched), %d hold other bytes", ok, b->nsites, patched, other);
    if (ok == b->nsites) return (int)i;
    if (unreadable) return -1;
  }
  return -2;
}

// ---------------------------------------------------------------- PSN bypass
// Before the online flow reaches the API it needs PSN: the sign-in state, the online id, the account id
// and country, a PSN auth code for auth/sign_in, PS Plus and reachability. With the console off PSN
// these fail. The game's PLT entries for those imports are turned into jumps to small stubs written into the unused
// tail of its last code page. Every call the game makes to them goes through these entries: no other code of the game
// uses their GOT slots (tests/build_table_test.py checks that in a build's eboot).
//
// The slots themselves are left alone. The console's linker fills them in the first second of a start, library by
// library. Their segment is read-only: the linker opens it for each library and closes it again. Writing a slot
// takes the same (mem_write), so a write of ours could close the segment under the linker: "rtld reloc_jmpslot
// copyout() failed", and the game dies with PRX_PROCESS_STARTUP_FAILURE or PRX_RUNTIME_ERROR. Versions up to 0.2.3
// did that, and every few starts one crashed. tests/stub/game_start.c plays such starts.

static size_t stub_return(code_t *c, uint32_t value) {
  size_t at = align16(c);
  if (value) {
    E(0xB8);
    e32(c, value);
  } else {
    E(0x31, 0xC0);
  }
  E(0xC3);
  return at;
}

// mov dword [rsi], value; xor eax, eax; ret
static size_t stub_out32(code_t *c, uint32_t value) {
  size_t at = align16(c);
  E(0xC7, 0x06);
  e32(c, value);
  E(0x31, 0xC0, 0xC3);
  return at;
}

// mov byte [rsi], value; xor eax, eax; ret
static size_t stub_out8(code_t *c, uint8_t value) {
  size_t at = align16(c);
  E(0xC6, 0x06, value, 0x31, 0xC0, 0xC3);
  return at;
}

// sceNpCheckPremium(req, param, result*): result->authorized = true. mov byte [rdx], 1; xor eax, eax; ret
static size_t stub_premium(code_t *c) {
  size_t at = align16(c);
  E(0xC6, 0x02, 0x01, 0x31, 0xC0, 0xC3);
  return at;
}

// sceNetCtlGetNatInfo(SceNetCtlNatInfo *info {size, stunStatus, natType, mappedAddr}): the console's NAT check
// asks PSN's STUN servers, which can't be reached here, so the lobby says "NAT Unknown" and won't let anyone
// join. Call the real one through the GOT slot (left alone, only the PLT entry jumps here) and, unless its
// STUN check worked, report STUN ok (2) and NAT type 2.
static size_t stub_nat_info(code_t *c, intptr_t got) {
  size_t at = align16(c);
  E(0x53, 0x48, 0x89, 0xFB);  // push rbx; mov rbx, rdi
  E(0x48, 0xB8);
  e64(c, (uint64_t)got);
  E(0xFF, 0x10);                      // call [rax]
  E(0x85, 0xC0, 0x78, 0x06);          // test eax, eax; js fix
  E(0x83, 0x7B, 0x04, 0x02);          // cmp dword [rbx+4], 2
  E(0x74, 0x10);                      // je done
  E(0xC7, 0x43, 0x04, 2, 0, 0, 0);    // fix: mov dword [rbx+4], 2 (stun ok)
  E(0xC7, 0x43, 0x08, 2, 0, 0, 0);    // mov dword [rbx+8], 2 (NAT type 2)
  E(0x31, 0xC0);                      // xor eax, eax
  E(0x5B, 0xC3);                      // done: pop rbx; ret
  return at;
}

// Calls the import through its GOT slot (the lazy binder still works: an unbound slot points back
// into the PLT entry past the jump we replaced), then records a 32-byte entry in the ring:
// {u32 id, u32 eax, u32 edi, u32 0, 16 bytes at [rsi] when deref}.
static size_t stub_trace(code_t *c, intptr_t got, intptr_t ring, uint32_t id, int deref) {
  size_t at = align16(c);
  E(0x53, 0x52, 0x56, 0x57);  // push rbx; push rdx; push rsi; push rdi
  E(0x48, 0x83, 0xEC, 0x08);  // sub rsp, 8 (16-aligned for the call)
  E(0x48, 0xB8);
  e64(c, (uint64_t)got);
  E(0xFF, 0x10);  // call [rax]
  E(0x48, 0xBB);
  e64(c, (uint64_t)ring);
  E(0x44, 0x8B, 0x1B);              // mov r11d, [rbx]
  E(0xFF, 0x03);                    // inc dword [rbx]
  E(0x41, 0x83, 0xE3, RING_ENTRIES - 1);  // and r11d, 63
  E(0x49, 0xC1, 0xE3, 0x05);        // shl r11, 5
  E(0x4E, 0x8D, 0x5C, 0x1B, 0x10);  // lea r11, [rbx + r11 + 16]
  E(0x41, 0xC7, 0x03);
  e32(c, id);                       // mov dword [r11], id
  E(0x41, 0x89, 0x43, 0x04);        // mov [r11+4], eax
  E(0x4C, 0x8B, 0x54, 0x24, 0x08);  // mov r10, [rsp+8] (rdi)
  E(0x45, 0x89, 0x53, 0x08);        // mov [r11+8], r10d
  // deref 1/2: 16 bytes at rsi. deref 3: 8 bytes at rsi, then 8 bytes at rdx.
  for (int k = 0; k < (deref == 3 ? 2 : deref ? 1 : 0); k++) {
    E(0x4C, 0x8B, 0x54, 0x24, (uint8_t)(k ? 0x18 : 0x10));  // mov r10, [rsp+0x10] (rsi) / [rsp+0x18] (rdx)
    E(0x4D, 0x85, 0xD2);              // test r10, r10
    size_t j = jcc(c, 0x74);          // jz skip
    E(0x4D, 0x8B, 0x0A);              // mov r9, [r10]
    E(0x4D, 0x89, 0x4B, (uint8_t)(k ? 0x18 : 0x10));  // mov [r11+16 or 24], r9
    if (deref != 3) {
      E(0x4D, 0x8B, 0x4A, 0x08);      // mov r9, [r10+8]
      E(0x4D, 0x89, 0x4B, 0x18);      // mov [r11+24], r9
    }
    land(c, j);
  }
  E(0x48, 0x83, 0xC4, 0x08);  // add rsp, 8
  E(0x5F, 0x5E, 0x5A, 0x5B, 0xC3);  // pop rdi; pop rsi; pop rdx; pop rbx; ret
  return at;
}

// NP state and reachability callbacks. Offline, the system never reports "signed in" or "reachable",
// and the game's login waits for those events. Registration stores the callback in a slot (in the
// writable page that also holds the trace ring); the game's next sceNpCheckCallback delivers the good
// state once and then runs the real sceNpCheckCallback.
#define CB_SLOTS 0xC00  // offset in the ring page: {fn, userdata} x2, then u32 pending bits
#define CB_LEN   0x24
static intptr_t slots_va(const build_t *b) { return b->slots ? b->slots : b->ring + CB_SLOTS; }

// mov rax, slots; mov [rax+off], rdi; mov [rax+off+8], rsi; or dword [rax+0x20], bit; mov eax, ret; ret
static size_t stub_register_cb(code_t *c, intptr_t slots, uint8_t off, uint8_t bit, uint32_t ret) {
  size_t at = align16(c);
  E(0x48, 0xB8);
  e64(c, (uint64_t)slots);
  E(0x48, 0x89, 0x78, off);         // mov [rax+off], rdi
  E(0x48, 0x89, 0x70, off + 8);     // mov [rax+off+8], rsi
  E(0x83, 0x48, 0x20, bit);         // or dword [rax+0x20], bit
  E(0xB8);
  e32(c, ret);
  E(0xC3);
  return at;
}

static size_t stub_check_callback(code_t *c, intptr_t slots, uint32_t user_id, intptr_t real_got) {
  size_t at = align16(c);
  E(0x53);  // push rbx (rsp 16-aligned for the calls)
  E(0x48, 0xBB);
  e64(c, (uint64_t)slots);
  for (int k = 0; k < 2; k++) {
    uint8_t bit = (uint8_t)(1 << k), off = (uint8_t)(k * 0x10);
    E(0xF6, 0x43, 0x20, bit);  // test byte [rbx+0x20], bit
    size_t j = jcc(c, 0x74);   // jz skip
    E(0x83, 0x63, 0x20, (uint8_t)~bit);  // and dword [rbx+0x20], ~bit
    E(0xBF);
    e32(c, user_id);           // mov edi, user
    E(0xBE);
    e32(c, 2);                 // mov esi, 2 (SIGNED_IN / REACHABLE)
    E(0x48, 0x8B, 0x53, (uint8_t)(off + 8));  // mov rdx, [rbx+off+8]
    E(0xFF, 0x53, off);        // call [rbx+off]
    land(c, j);
  }
  E(0x5B);  // pop rbx
  E(0x48, 0xB8);
  e64(c, (uint64_t)real_got);
  E(0xFF, 0x20);  // jmp [rax]
  return at;
}

// Replaces the game's id-token / auth-code fetcher wrapper (which calls the SDK and fails offline).
// rdi is the hidden return pointer for the std::string result. Build it with the game's own ctor,
// str_ctor(rdi, text, len) (FUN_009a71e0), so it is a real heap string the game's RAII frees cleanly.
// The game's code pages are execute-only, so the string text must live in a readable data page, not
// inline after the stub: text_addr points there (absolute), written separately by the patcher.
static size_t stub_fetch(code_t *c, intptr_t str_ctor, intptr_t text_addr, size_t len) {
  size_t at = align16(c);
  E(0x41, 0x57);             // push r15 (keeps rsp 16-aligned for the call; holds the out ptr)
  E(0x49, 0x89, 0xFF);       // mov r15, rdi  (save the out std::string*)
  E(0x48, 0xBE);
  e64(c, (uint64_t)text_addr);  // mov rsi, text_addr
  E(0x48, 0xC7, 0xC2);
  e32(c, (uint32_t)len);     // mov rdx, len
  E(0x48, 0xB8);
  e64(c, (uint64_t)str_ctor);  // mov rax, str_ctor
  E(0xFF, 0xD0);             // call rax
  E(0x4C, 0x89, 0xF8);       // mov rax, r15  (struct-return convention: rax = the out ptr)
  E(0x41, 0x5F);             // pop r15
  E(0xC3);                   // ret
  return at;
}

// sceNpWebApi2SendRequest(reqId, body, bodyLen, responseInfo*): the game's first-party PSN calls
// (user profile, communication-restriction status, friends) reach Sony, not this server, and fail
// offline. Report HTTP 200 with no body: *responseInfo (rcx) first dword = 200, return 0.
static size_t stub_webapi_send(code_t *c) {
  size_t at = align16(c);
  E(0xC7, 0x01, 0xC8, 0x00, 0x00, 0x00);  // mov dword [rcx], 200
  E(0x31, 0xC0, 0xC3);
  return at;
}

// sceNpGetAccountLanguage2(req, user, lang*): a BCP-47 code ("en-GB"), 6 bytes with the NUL.
static size_t stub_language(code_t *c, const char lang[6]) {
  size_t at = align16(c);
  uint32_t lo;
  uint16_t hi;
  memcpy(&lo, lang, 4);
  memcpy(&hi, lang + 4, 2);
  E(0xC7, 0x02);
  e32(c, lo);  // mov dword [rdx], lo
  E(0x66, 0xC7, 0x42, 0x04);
  emit(c, &hi, 2);  // mov word [rdx+4], hi
  E(0x31, 0xC0, 0xC3);
  return at;
}

// sceNpAuthGetAuthorizationCodeV3(req, param, code*, issuer*): write the code and the issuer id.
static size_t stub_auth_code(code_t *c, const char code[16], uint32_t issuer) {
  size_t at = align16(c);
  E(0x48, 0xB8);
  emit(c, code, 8);
  E(0x48, 0x89, 0x02);  // mov [rdx], rax
  E(0x48, 0xB8);
  emit(c, code + 8, 8);
  E(0x48, 0x89, 0x42, 0x08);  // mov [rdx+8], rax
  E(0xC7, 0x01);
  e32(c, issuer);  // mov dword [rcx], issuer
  E(0x31, 0xC0, 0xC3);
  return at;
}

typedef enum { FILL_ONLINE_ID, FILL_ACCOUNT_ID, FILL_COUNTRY } fill_t;

// Calls the real function first (when its address is known); if that fails, writes the fallback
// value to *rsi and reports success.
static size_t stub_with_fallback(code_t *c, intptr_t real, fill_t fill, const void *value) {
  size_t at = align16(c);
  size_t jz = 0;
  if (real > 0) {
    E(0x56);  // push rsi (keeps the stack 16-byte aligned for the call)
    E(0x48, 0xB8);
    e64(c, (uint64_t)real);  // mov rax, real
    E(0xFF, 0xD0);           // call rax
    E(0x5E);                 // pop rsi
    E(0x85, 0xC0, 0x74, 0x00);
    jz = c->n - 1;
  }
  const uint8_t *v = value;
  switch (fill) {
    case FILL_ONLINE_ID:  // SceNpOnlineId { char data[16]; char term; char dummy[3]; }
      E(0x48, 0xB8);
      emit(c, v, 8);
      E(0x48, 0x89, 0x06);
      E(0x48, 0xB8);
      emit(c, v + 8, 8);
      E(0x48, 0x89, 0x46, 0x08);
      E(0xC7, 0x46, 0x10);
      e32(c, 0);
      break;
    case FILL_ACCOUNT_ID:  // SceNpAccountId, uint64
      E(0x48, 0xB8);
      emit(c, v, 8);
      E(0x48, 0x89, 0x06);
      break;
    case FILL_COUNTRY:  // SceNpCountryCode { char data[2]; char term; char padding; }
      E(0xC7, 0x06);
      emit(c, v, 4);
      break;
  }
  E(0x31, 0xC0);
  if (jz) c->b[jz] = (uint8_t)(c->n - (jz + 1));
  E(0xC3);
  return at;
}

int sceUserServiceInitialize(void *params);
int sceUserServiceGetForegroundUser(int *user_id);
int sceUserServiceGetUserName(int user_id, char *name, size_t size);

// The identity used when the real NP calls fail: config values, else the PS5 user name.
void psn_identity(char online_id[17], uint64_t *account_id, char country[4]) {
  memset(online_id, 0, 17);
  if (g_cfg.psn_online_id[0]) {
    snprintf(online_id, 17, "%s", g_cfg.psn_online_id);
  } else {
    int  user = -1;
    char name[64] = "";
    sceUserServiceInitialize(NULL);
    if (sceUserServiceGetForegroundUser(&user) == 0) sceUserServiceGetUserName(user, name, sizeof(name));
    size_t o = 0;
    for (const char *p = name; *p && o < 16; p++) {
      char ch = *p;
      if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
        online_id[o++] = ch;
    }
    if (o < 3) snprintf(online_id, 17, "GT7Driver");
  }
  *account_id = strtoull(g_cfg.psn_account_id, NULL, 10);
  if (!*account_id) {  // stable per online id: FNV-1a, kept positive as a signed 64-bit value
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = online_id; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    *account_id = (h & 0x0fffffffffffffffULL) | 0x1000000000000000ULL;
  }
  memset(country, 0, 4);
  memcpy(country, g_cfg.psn_country, strlen(g_cfg.psn_country) < 2 ? strlen(g_cfg.psn_country) : 2);
}

// The stub area starts with this marker (data, never executed), so a reloaded server knows the area
// holds its own stubs and not someone else's code.
static const char STUB_MAGIC[16] = "gt7-server stub";

// The foreground user, as the game's NP callbacks expect it.
static int psn_user_id(void) {
  int user = -1;
  sceUserServiceInitialize(NULL);
  if (sceUserServiceGetForegroundUser(&user)) user = -1;
  return user;
}

static pid_t    g_hooked_pid = -1;
static uint32_t g_trace_seen;
static intptr_t g_stub_addr[NHOOKS];
static bool     g_plt_done[NHOOKS];  // the import's PLT entry jumps to its stub
static bool     g_psn_refused;  // stub area taken (offline patch loaded): no PSN bypass for this pid
static bool     g_planted;      // the sign_in id-token/auth-code strings have been planted + patched
static intptr_t g_plant_addr;   // code-cave address (after the stubs) where the planted strings live

// ---------------------------------------------------------------- is what we keep in the game's memory still ours?
// Looked at once a second and named in /__status and in a crash record (diag.c). When the game crashes on damaged memory
// this says whether our own text and callback slots were hit too, and since when. Only these few bytes are read.
#define OWN_US (1000 * 1000)
typedef struct {
  const char *name;
  intptr_t    va;
  uint8_t     want[320];
  size_t      n;
  int         wrong;      // looks in a row that found something else
  char        since[32];  // when the first of them was; "" = never
} own_t;
static pthread_mutex_t g_own_lock = PTHREAD_MUTEX_INITIALIZER;
static own_t           g_own[3];
static int             g_nown;
static bool            g_own_slots;
static pid_t           g_own_pid = -1;
static int64_t         g_own_at;
static char            g_own_seen[32];
// What the game's sign-in takes from us, as last seen: its two callbacks with their pending bits, and the issuer id.
static uint8_t  g_login_cb[CB_LEN];
static bool     g_login_seen;
static int32_t  g_issuer;
static unsigned g_issuer_set;

static void own_start(pid_t pid, bool slots) {
  pthread_mutex_lock(&g_own_lock);
  memset(g_own, 0, sizeof(g_own));
  g_nown = 0;
  g_own_slots = slots;
  g_own_pid = pid;
  g_own_at = now_micros();
  g_own_seen[0] = 0;
  g_login_seen = false;
  g_issuer = 0;
  g_issuer_set = 0;
  pthread_mutex_unlock(&g_own_lock);
}

static void own_text(const char *name, intptr_t va, const void *want, size_t n) {
  pthread_mutex_lock(&g_own_lock);
  own_t *o = &g_own[g_nown++];
  o->name = name;
  o->va = va;
  o->n = n < sizeof(o->want) ? n : sizeof(o->want);
  memcpy(o->want, want, o->n);
  pthread_mutex_unlock(&g_own_lock);
}

// The game's own registration fills a slot with a function of the game and its argument.
static bool slots_ok(const uint8_t *got, intptr_t base, const build_t *b) {
  uint64_t fn[2];
  uint32_t pending;
  memcpy(&fn[0], got, 8);
  memcpy(&fn[1], got + 0x10, 8);
  memcpy(&pending, got + 0x20, 4);
  for (int i = 0; i < 2; i++)
    if (fn[i] && (fn[i] < (uint64_t)base || fn[i] >= (uint64_t)(base + b->stub_area))) return false;
  return !(pending & ~3u);
}

static void own_watch(pid_t pid, intptr_t base, const build_t *b) {
  if (g_own_pid != pid || now_micros() - g_own_at < OWN_US) return;
  g_own_at = now_micros();
  pthread_mutex_lock(&g_own_lock);
  if (g_own_slots) {
    own_t *o = &g_own[g_nown++];
    o->name = "callback slots";
    o->va = slots_va(b);
    o->n = CB_LEN;
    g_own_slots = false;
  }
  int n = g_nown;
  pthread_mutex_unlock(&g_own_lock);
  for (int i = 0; i < n; i++) {
    own_t  *o = &g_own[i];
    uint8_t got[sizeof(o->want)];
    if (mem_read(pid, base + o->va, got, o->n)) return;  // the game is going away
    size_t differ = 0;
    if (o->want[0]) {
      for (size_t k = 0; k < o->n; k++) differ += got[k] != o->want[k];
    } else if (!slots_ok(got, base, b)) {
      differ = o->n;
    }
    bool was = o->wrong > 1;
    pthread_mutex_lock(&g_own_lock);
    o->wrong = differ ? o->wrong + 1 : 0;
    if (o->wrong == 1) iso8601_now(o->since, sizeof(o->since));
    iso8601_now(g_own_seen, sizeof(g_own_seen));
    if (!o->want[0] && !differ) {
      memcpy(g_login_cb, got, sizeof(g_login_cb));
      g_login_seen = true;
    }
    pthread_mutex_unlock(&g_own_lock);
    // Twice in a row: a game that was just put behind an app reads back as zeros once.
    if (o->wrong == 2) {
      char hex[3 * 16 + 1] = "";
      for (size_t k = 0; k < 16; k++) snprintf(hex + 3 * k, 4, "%02x ", got[k]);
      LOGW("patcher: the %s at 0x%lx isn't ours any more since %s (%zu of %zu bytes), it starts with %s", o->name,
           (long)(base + o->va), o->since, differ, o->n, hex);
    } else if (was && !differ) {
      LOGI("patcher: the %s at 0x%lx is ours again", o->name, (long)(base + o->va));
    }
  }
}

void patcher_own(char *out, size_t n) {
  size_t at = 0;
  out[0] = 0;
  pthread_mutex_lock(&g_own_lock);
  for (int i = 0; i < g_nown && at < n; i++) {
    const own_t *o = &g_own[i];
    at += (size_t)snprintf(out + at, n - at, "%s%s %s%s%s", i ? ", " : "", o->name, o->wrong ? "NOT OURS since " : "ours",
                           o->wrong ? o->since : "", !o->wrong && o->since[0] ? " again" : "");
  }
  if (at < n) snprintf(out + at, n - at, "%s%s", g_nown ? "; last looked at " : "nothing of ours in a game yet", g_nown ? (g_own_seen[0] ? g_own_seen : "never") : "");
  pthread_mutex_unlock(&g_own_lock);
}

// The game waits for "signed in" and "reachable" before it asks for anything. It gets them from our stubs when it
// registered its callbacks with them; a game that registered with the console before the patch stays offline.
void patcher_login(char *out, size_t n) {
  pthread_mutex_lock(&g_own_lock);
  if (!g_login_seen) {
    snprintf(out, n, "its callbacks not looked at yet, NP issuer id 0x%x", (unsigned)g_issuer);
  } else {
    const char *how[2];
    uint32_t    pending;
    memcpy(&pending, g_login_cb + 0x20, 4);
    for (int i = 0; i < 2; i++) {
      uint64_t fn;
      memcpy(&fn, g_login_cb + 0x10 * i, 8);
      how[i] = !fn ? "never registered with us" : pending & (1u << i) ? "registered, not told yet" : "told";
    }
    snprintf(out, n, "signed-in callback %s, network callback %s, NP issuer id 0x%x, written %u times", how[0], how[1],
             (unsigned)g_issuer, g_issuer_set);
  }
  pthread_mutex_unlock(&g_own_lock);
}

// Code writes go through the debugger path, which keeps the page executable.
static int code_write(pid_t pid, intptr_t addr, const void *buf, size_t n) {
  if (mdbg_copyin(pid, buf, addr, n) != 0) {
    intptr_t page = addr & ~(intptr_t)(PAGE - 1);
    size_t   span = (size_t)(((addr + (intptr_t)n + PAGE - 1) & ~(intptr_t)(PAGE - 1)) - page);
    int      prot = kernel_get_vmem_protection(pid, page, span);
    if (prot <= 0 || !(prot & PROT_EXEC)) {
      LOGE("patcher: code page 0x%lx protection %d is not the expected executable mapping", (long)page, prot);
      return -1;
    }
    if (kernel_mprotect(pid, page, span, prot | PROT_READ | PROT_WRITE | PROT_EXEC)) return -1;
    int rc = kernel_proc_copyin(pid, buf, addr, n);
    if (kernel_mprotect(pid, page, span, prot)) {
      LOGE("patcher: could not restore protection %d on code page 0x%lx", prot, (long)page);
      rc = -1;
    }
    if (rc) return -1;
  }
  uint8_t back[STUB_AREA_LEN];
  if (n <= sizeof(back) && mem_read(pid, addr, back, n) == 0 && memcmp(back, buf, n)) return -1;
  return 0;
}

// The NP callback slots and the trace ring are written by the game's own threads. On a build whose last writable page
// has no room they sit in padding behind the read-only data, so that page gets write access.
static void ring_writable(pid_t pid, intptr_t base, const build_t *b) {
  intptr_t page = (base + b->ring) & ~(intptr_t)(PAGE - 1);
  int      prot = kernel_get_vmem_protection(pid, page, PAGE);
  if (prot > 0 && !(prot & PROT_WRITE)) {
    int rc = kernel_mprotect(pid, page, PAGE, prot | PROT_READ | PROT_WRITE);
    LOGI("patcher: page 0x%lx for the NP callbacks: protection %d, made writable (%d)", (long)page, prot, rc);
  }
}

// Only write the stubs where there still is padding (zero or int3 bytes) or these stubs already are.
// Anything else is someone else's code: the offline patch puts its own code exactly there.
static bool stub_area_free(pid_t pid, intptr_t addr, const uint8_t *code, size_t n, size_t len) {
  uint8_t cur[STUB_AREA_LEN];
  if (len > sizeof(cur)) len = sizeof(cur);
  if (mem_read(pid, addr, cur, len)) return true;  // execute-only: the debug write decides
  if (!memcmp(cur, STUB_MAGIC, sizeof(STUB_MAGIC))) return true;  // written by a gt7-server (maybe an older one)
  for (size_t i = 0; i < len; i++)
    if (cur[i] != 0x00 && cur[i] != 0xCC) return false;
  return true;
}

// How far the console's linker is with this game: how many of the hooked imports' slots hold a bound address. Until the
// linker has been there a slot points back into the game's own code (its PLT entry).
#define LINK_SETTLE_US (1000 * 1000)
static int     g_bound, g_nslots;
static int64_t g_found_at;   // when the patcher found this game
static int64_t g_linked_at;  // when all of them were bound; 0: not yet

static void link_watch(pid_t pid, intptr_t base, const build_t *b) {
  if (g_linked_at) return;
  intptr_t lo = 0, hi = 0;
  for (size_t i = 0; i < NHOOKS; i++) {
    if (!b->got[i]) continue;
    if (!lo || b->got[i] < lo) lo = b->got[i];
    if (b->got[i] > hi) hi = b->got[i];
  }
  intptr_t slot[0x1000 / sizeof(intptr_t)];
  size_t   n = (size_t)(hi - lo) + sizeof(intptr_t);
  if (n > sizeof(slot) || mem_read(pid, base + lo, slot, n)) return;
  g_bound = g_nslots = 0;
  for (size_t i = 0; i < NHOOKS; i++) {
    if (!b->got[i]) continue;
    intptr_t to = slot[(size_t)(b->got[i] - lo) / sizeof(intptr_t)];
    g_nslots++;
    if (to && (to < base || to >= base + b->stub_area)) g_bound++;
  }
  if (g_bound < g_nslots) return;
  g_linked_at = now_micros();
  LOGI("patcher: the console is done linking the game's PSN imports (%d), %lld ms after the game was found", g_nslots,
       (long long)(g_linked_at - g_found_at) / 1000);
}

// Turns the PLT entries into jumps to the stubs. Returns how many are.
static int plt_hooks(pid_t pid, intptr_t base, const build_t *b) {
  int done = 0;
  for (size_t i = 0; i < NHOOKS; i++) {
    if (!g_stub_addr[i]) continue;
    intptr_t at = base + b->plt[i];
    uint8_t  cur[6], jmp[5] = {0xE9};
    int32_t  rel = (int32_t)(g_stub_addr[i] - (at + 5));
    memcpy(jmp + 1, &rel, 4);
    if (mem_read(pid, at, cur, sizeof(cur))) continue;
    memcpy(&rel, cur + 1, 4);
    intptr_t to = b->plt[i] + 5 + rel;  // a jump into the stub area is from a gt7-server that was loaded before this one
    bool     ours = cur[0] == 0xE9 && to >= b->stub_area && to < b->stub_area + (intptr_t)STUB_LEN(b);
    if (!memcmp(cur, jmp, 5)) {
      g_plt_done[i] = true;
    } else if (!ours && (cur[0] != 0xFF || cur[1] != 0x25)) {
      LOGW("patcher: PLT entry of %s holds unexpected bytes, using its GOT slot once the game is linked", HOOK_NAMES[i]);
    } else if (code_write(pid, at, jmp, sizeof(jmp)) == 0) {
      g_plt_done[i] = true;
    } else {
      LOGE("patcher: patching the PLT entry of %s failed, using its GOT slot once the game is linked", HOOK_NAMES[i]);
    }
    done += g_plt_done[i];
  }
  return done;
}

// For an import whose PLT entry couldn't be patched: its GOT slot, and only when the linker has been done for a while.
// The callback and NAT hooks run the real function through their slot, so they have no such second way.
static int slot_hooks(pid_t pid, intptr_t base, const build_t *b) {
  int set = 0;
  if (!g_linked_at || now_micros() - g_linked_at < LINK_SETTLE_US) return 0;
  for (size_t i = 0; i < NHOOKS; i++) {
    if (!g_stub_addr[i] || g_plt_done[i] || i == H_CHECK_CALLBACK || i == H_NAT_INFO) continue;
    intptr_t slot = base + b->got[i], now = 0;
    if (mem_read(pid, slot, &now, sizeof(now)) || now == g_stub_addr[i]) continue;
    if (mem_write(pid, slot, &g_stub_addr[i], sizeof(intptr_t))) continue;
    set++;
    LOGI("patcher: GOT slot of %s -> stub (was 0x%lx)", HOOK_NAMES[i], (long)now);
  }
  return set;
}

// Writes the stubs once per game process and leads the game's PSN calls to them. Safe to call on every tick. Returns
// the number of GOT slots set, -1 when the stubs couldn't be written.
static int psn_hooks(pid_t pid, intptr_t base, const build_t *b) {
  if (!g_cfg.psn_bypass) return 0;
  if (g_hooked_pid != pid) {
    if (g_psn_refused) return 0;
    char     online_id[17], country[4];
    uint64_t account_id;
    psn_identity(online_id, &account_id, country);

    uint32_t np = 0;
    bool     have_np = kernel_dynlib_handle(pid, "libSceNpManager.sprx", &np) == 0;
    intptr_t real_online = have_np ? kernel_dynlib_dlsym(pid, np, "sceNpGetOnlineId") : 0;
    intptr_t real_account = have_np ? kernel_dynlib_dlsym(pid, np, "sceNpGetAccountIdA") : 0;
    intptr_t real_country = have_np ? kernel_dynlib_dlsym(pid, np, "sceNpGetAccountCountryA") : 0;
    LOGI("patcher: PSN bypass, fallback identity %s / %llu / %s; real getters %lx %lx %lx", online_id,
         (unsigned long long)account_id, country, (long)real_online, (long)real_account, (long)real_country);

    static code_t code;
    memset(&code, 0, sizeof(code));
    code_t *c = &code;
    emit(c, STUB_MAGIC, sizeof(STUB_MAGIC));
    static const char auth[16] = {'g', 't', '7', '-', 'p', 's', '5', '-', 'l', 'o', 'c', 'a', 'l', '-', '0', '1'};
    size_t stub[NHOOKS];
    stub[H_ONLINE_ID] = stub_with_fallback(c, real_online, FILL_ONLINE_ID, online_id);
    stub[H_ACCOUNT_ID] = stub_with_fallback(c, real_account, FILL_ACCOUNT_ID, &account_id);
    stub[H_COUNTRY] = stub_with_fallback(c, real_country, FILL_COUNTRY, country);
    stub[H_STATE] = stub_out32(c, 2);           // SCE_NP_STATE_SIGNED_IN
    stub[H_SIGNED_UP] = stub_out8(c, 1);        // has signed up
    intptr_t slots = base + slots_va(b);
    if (b->ring_pad) ring_writable(pid, base, b);
    int      slots_prot = kernel_get_vmem_protection(pid, slots, CB_LEN);
    bool     have_slots = slots_prot > 0 && (slots_prot & PROT_WRITE);
    // Without the writable slots: a callback id and no events (the game then has to poll).
    stub[H_STATE_CB] = have_slots ? stub_register_cb(c, slots, 0x00, 1, 1) : stub_return(c, 0);
    stub[H_AUTH_CREATE] = stub_return(c, 0x1);  // auth request id
    stub[H_AUTH_CODE] = stub_auth_code(c, auth, 256);
    stub[H_AUTH_POLL] = stub_out32(c, 0);       // auth poll finished, result 0
    stub[H_AUTH_DELETE] = stub_return(c, 0);
    stub[H_PREMIUM] = stub_premium(c);          // PS Plus: Sport mode and lobbies check it
    stub[H_REACHABILITY] = stub_out32(c, 2);    // SCE_NP_REACHABILITY_STATE_REACHABLE
    // NP manager requests (sceNpCheckPremium runs on one): a request id, then "finished, result 0".
    stub[H_REQ_CREATE_ASYNC] = stub_return(c, 0x20000101);
    stub[H_REQ_CREATE] = stub_return(c, 0x20000102);
    stub[H_REQ_POLL] = stub_out32(c, 0);
    stub[H_REQ_DELETE] = stub_return(c, 0);
    stub[H_PREMIUM_NOTIFY] = stub_return(c, 0);
    stub[H_AUTH_TIMEOUT] = stub_return(c, 0);   // on the stubbed auth request id
    stub[H_REQ_ABORT] = stub_return(c, 0);
    stub[H_REACH_CHECK] = stub_return(c, 0);    // finished through the poll stub
    stub[H_REACH_CB] = have_slots ? stub_register_cb(c, slots, 0x10, 2, 2) : stub_return(c, 0);
    stub[H_CHECK_CALLBACK] =
        have_slots ? stub_check_callback(c, slots, (uint32_t)psn_user_id(), base + b->got[H_CHECK_CALLBACK]) : SIZE_MAX;
    stub[H_WEBAPI_SEND] = stub_webapi_send(c);
    stub[H_WEBAPI_READ] = stub_return(c, 0);  // end of response body at once (empty)
    stub[H_ID_TOKEN] = stub_id_token(c, online_id);
    char lang[6] = {0};
    snprintf(lang, sizeof(lang), "%s", g_cfg.psn_language);
    stub[H_LANGUAGE] = stub_language(c, lang);
    // Only builds whose table has the NAT import (1.710): the 1.670 lobby isn't tested yet.
    stub[H_NAT_INFO] = b->got[H_NAT_INFO] ? stub_nat_info(c, base + b->got[H_NAT_INFO]) : SIZE_MAX;
    // The id-token / auth-code fetchers: replaced wholesale with stubs that build a real heap std::string
    // (the game's own ctor) so the SDK call is skipped and RAII frees the string cleanly.
    size_t fetch_id_stub = 0, fetch_code_stub = 0;
    int    g_jn = 0;
    char   g_jwt[320];
    static const char g_code[] = "gt7localauthcode0001";
    if (b->fetch_idtok && b->str_ctor && b->strdata) {
      g_jn = local_jwt(g_jwt, sizeof g_jwt, online_id);
      // stub text lives in a readable data page (code pages are execute-only): JWT at strdata, code at +0x100.
      fetch_id_stub = stub_fetch(c, base + b->str_ctor, base + b->strdata, (size_t)g_jn);
      fetch_code_stub = stub_fetch(c, base + b->str_ctor, base + b->strdata + 0x100, strlen(g_code));
    }
    // Trace stubs need a writable ring: the spare tail of the last writable page, when it is one.
    size_t tstub[64];
    int    ntrace = 0;
    if (g_cfg.trace && b->ntrace && !b->ring) {
      LOGW("patcher: no room for the trace ring in game version %s, not tracing", b->version);
    } else if (g_cfg.trace && b->ntrace) {
      int prot = kernel_get_vmem_protection(pid, base + b->ring, 0x1000);
      if (prot > 0 && (prot & PROT_WRITE)) {
        for (; ntrace < b->ntrace && ntrace < 64; ntrace++) {  // as many as the padding has room for after the stubs
          size_t before = code.n;
          tstub[ntrace] = stub_trace(c, base + b->trace[ntrace].got, base + b->ring, (uint32_t)ntrace, b->trace[ntrace].deref);
          if (code.n < STUB_LEN(b)) continue;
          code.n = before;
          LOGW("patcher: room to trace %d of %d imports in game version %s", ntrace, b->ntrace, b->version);
          break;
        }
      } else {
        LOGW("patcher: trace ring page 0x%lx has protection %d, not tracing", (long)(base + b->ring), prot);
      }
    }

    if (code.n >= STUB_LEN(b)) {
      LOGE("patcher: PSN stubs do not fit (%zu bytes, %zu of padding in this build)", code.n, STUB_LEN(b));
      return -1;
    }
    if (!stub_area_free(pid, base + b->stub_area, code.b, code.n, STUB_LEN(b))) {
      LOGW("patcher: the code padding at 0x%lx is in use (the offline patch is loaded?), PSN bypass not installed",
           (long)(base + b->stub_area));
      g_psn_refused = true;
      return 0;
    }
    if (code_write(pid, base + b->stub_area, code.b, code.n)) {
      LOGE("patcher: writing PSN stubs failed");
      return -1;
    }
    for (size_t i = 0; i < NHOOKS; i++) g_stub_addr[i] = stub[i] == SIZE_MAX ? 0 : base + b->stub_area + (intptr_t)stub[i];
    // The id-token/auth-code std::string objects + text are planted in the code cave right after the stubs
    // (code_write reaches it; the game only reads the bytes). 16-byte aligned.
    g_plant_addr = base + b->stub_area + (intptr_t)((code.n + 15) & ~(size_t)15);
    g_hooked_pid = pid;
    own_start(pid, have_slots);
    LOGI("patcher: %zu bytes of PSN stubs at 0x%lx", code.n, (long)(base + b->stub_area));
    // Write the token/code text into the readable data page the stubs reference.
    if (b->strdata && fetch_id_stub) {
      int tw1 = mem_write(pid, base + b->strdata, g_jwt, (size_t)g_jn + 1);
      int tw2 = mem_write(pid, base + b->strdata + 0x100, g_code, strlen(g_code) + 1);
      if (tw1 || tw2) LOGW("patcher: writing stub text failed (%d %d)", tw1, tw2);
      own_text("sign-in token", b->strdata, g_jwt, (size_t)g_jn + 1);
      own_text("sign-in code", b->strdata + 0x100, g_code, strlen(g_code) + 1);
    }
    // Redirect the two fetcher entries to our stubs (jmp rel32), so sign_in's cache reads get a real
    // id-token / auth-code string built by the game's allocator.
    if (b->fetch_idtok && fetch_id_stub) {
      struct { intptr_t at, target; } fr[2] = {{base + b->fetch_idtok, base + b->stub_area + (intptr_t)fetch_id_stub},
                                               {base + b->fetch_code, base + b->stub_area + (intptr_t)fetch_code_stub}};
      int fd = 0;
      for (int k = 0; k < 2; k++) {
        uint8_t jmp[5] = {0xE9};
        int32_t rel = (int32_t)(fr[k].target - (fr[k].at + 5));
        memcpy(jmp + 1, &rel, 4);
        if (code_write(pid, fr[k].at, jmp, sizeof jmp) == 0) fd++;
      }
      if (fd == 2) LOGI("patcher: id-token/auth-code fetchers redirected to local string builders");
      else LOGW("patcher: redirected only %d of 2 fetchers", fd);
    }
    memset(g_plt_done, 0, sizeof(g_plt_done));
    int plt_done = plt_hooks(pid, base, b), plt_all = 0;
    for (size_t i = 0; i < NHOOKS; i++) plt_all += g_stub_addr[i] != 0;
    LOGI("patcher: %d of %d PLT entries jump to the stubs%s", plt_done, plt_all,
         have_slots ? ", NP callbacks delivered" : ", no writable slot page: NP callbacks not delivered");
    int traced = 0;
    for (int i = 0; i < ntrace; i++) {
      intptr_t at = base + b->trace[i].plt, target = base + b->stub_area + (intptr_t)tstub[i];
      uint8_t  cur[6], jmp[5] = {0xE9};
      int32_t  rel = (int32_t)(target - (at + 5));
      memcpy(jmp + 1, &rel, 4);
      if (mem_read(pid, at, cur, sizeof(cur))) continue;
      if (memcmp(cur, jmp, 5) && (cur[0] != 0xFF || cur[1] != 0x25)) continue;
      if (!memcmp(cur, jmp, 5) || code_write(pid, at, jmp, sizeof(jmp)) == 0) traced++;
    }
    if (ntrace) {
      g_trace_seen = 0;
      LOGI("patcher: tracing %d imports into the ring at 0x%lx", traced, (long)(base + b->ring));
    }
  }

  // The auth-token cache (b102c0) returns the first (empty) id token for its whole TTL. Forcing its
  // TTL branch (jae -> jmp) makes every read refetch, so the sign-in read runs our hooked GetIdTokenV3.
  // Only the opcode changes; the displacement differs per build (1.710: +8, 1.670: +0xf).
  if (b->cache_jae) {
    uint8_t cur[2], jmp = 0xEB;
    if (mem_read(pid, base + b->cache_jae, cur, 2) == 0 && cur[0] == 0x73) {
      if (code_write(pid, base + b->cache_jae, &jmp, 1) == 0) LOGI("patcher: auth-token cache set to always refetch");
    }
  }
  // sign_in reads the id-token and auth-code strings from the PSN auth cache; offline they come back
  // null and sign_in aborts (CE-210711 / another). Plant two ready std::string objects in bss and patch
  // the two reads to load their addresses instead of the cache result, skipping the null check. The game
  // uses only the string bytes to build the sign_in HTTP body; the server ignores them and returns a token.
  if (b->idtok_read && g_plant_addr && !g_planted) {
    char online_id[17], country[4];
    uint64_t account_id;
    psn_identity(online_id, &account_id, country);
    // The id token is the JWT the stub already builds; reuse that text here.
    char payload[200], jwt[320], hb[80], pb[280];
    int pn = snprintf(payload, sizeof payload,
                      "{\"ver\":1,\"iss\":\"gt7-local\",\"env_iss_id\":256,\"duid\":\"0000000000000001\",\"sub\":\"%.16s\"}",
                      online_id);
    b64url(hb, "{\"alg\":\"RS256\",\"typ\":\"JWT\"}", 27);
    b64url(pb, payload, (size_t)pn);
    int jn = snprintf(jwt, sizeof jwt, "%s.%s.sig", hb, pb);
    const char *code = "gt7localauthcode0001";
    // Layout in the code cave: two std::string objects (0x20 each) then the two text blobs.
    intptr_t idstr = g_plant_addr, cdstr = g_plant_addr + 0x20;
    intptr_t iddata = g_plant_addr + 0x40, cddata = g_plant_addr + 0x40 + 0x140;
    // std::string object: [0]=data ptr, [0x10]=len, [0x18]=cap (>=0x10 => heap, matching the game's layout).
    uint64_t idhdr[4] = {(uint64_t)iddata, 0, (uint64_t)jn, (uint64_t)jn};
    uint64_t cdhdr[4] = {(uint64_t)cddata, 0, strlen(code), strlen(code)};
    int w1 = code_write(pid, iddata, jwt, (size_t)jn + 1), w2 = code_write(pid, cddata, code, strlen(code) + 1),
        w3 = code_write(pid, idstr, idhdr, sizeof idhdr), w4 = code_write(pid, cdstr, cdhdr, sizeof cdhdr);
    int ok = w1 == 0 && w2 == 0 && w3 == 0 && w4 == 0;
    if (!ok) LOGW("patcher: planting strings failed (writes %d %d %d %d)", w1, w2, w3, w4);
    if (ok) {
      // Patch each read: "mov rbx,[rsp+0x268](8); test rbx,rbx(3); je rel32(6)" (17 bytes) ->
      // "mov rbx, imm64(10)" + nops(7).
      struct { intptr_t at; intptr_t val; } pr[2] = {{base + b->idtok_read, idstr}, {base + b->code_read, cdstr}};
      int done = 0;
      for (int k = 0; k < 2; k++) {
        uint8_t patch[17];
        patch[0] = 0x48; patch[1] = 0xBB;
        memcpy(patch + 2, &pr[k].val, 8);
        memset(patch + 10, 0x90, 7);  // nops over the old test+je
        if (code_write(pid, pr[k].at, patch, sizeof patch) == 0) done++;
      }
      uint8_t vrfy[4] = {0};
      mem_read(pid, base + b->idtok_read, vrfy, 4);
      if (done == 2) { g_planted = true; LOGI("patcher: planted strings, sign_in uses them; idtok_read now %02x %02x %02x %02x (want 48 bb)", vrfy[0], vrfy[1], vrfy[2], vrfy[3]); }
      else LOGW("patcher: planted strings but only patched %d of 2 reads", done);
    }
  }

  // The NP issuer id (sp-int 1 / prod-qa 8 / np 0x100) comes from the ID token, which cannot be had
  // offline; left 0, portal's get_server_list returns 0xce210716 (CE-210716). Force it to np.
  if (b->issuer_var) {
    int32_t iss = 0;
    if (mem_read(pid, base + b->issuer_var, &iss, sizeof(iss)) == 0) {
      int32_t np = 0x100;
      bool    wrote = iss != np && mem_write(pid, base + b->issuer_var, &np, sizeof(np)) == 0;
      if (wrote && iss == 0) LOGI("patcher: NP issuer id 0 -> 0x100 (np)");
      pthread_mutex_lock(&g_own_lock);
      g_issuer = wrote ? np : iss;
      g_issuer_set += wrote;
      pthread_mutex_unlock(&g_own_lock);
    }
  }

  link_watch(pid, base, b);
  return slot_hooks(pid, base, b);
}

// ---------------------------------------------------------------- push channel
static int  g_code_done;  // code patches in place for the current pid
static bool g_keys_done;  // channel keys read for the current pid

static int code_patches(pid_t pid, intptr_t base, const build_t *b) {
  int done = 0;
  for (int i = 0; i < b->ncode; i++) {
    const code_patch_t *p = &b->code[i];
    uint8_t             cur[40];
    bool                readable = mem_read(pid, base + p->va, cur, p->n) == 0;
    if (readable && !memcmp(cur, p->want, p->n)) { done++; continue; }
    if (readable && memcmp(cur, p->orig, p->n)) {
      LOGE("patcher: %s: unexpected bytes at 0x%lx, left alone", p->what, (long)p->va);
      continue;
    }
    if (code_write(pid, base + p->va, p->want, p->n) == 0) {
      done++;
      LOGI("patcher: %s", p->what);
    } else {
      LOGE("patcher: %s: write failed", p->what);
    }
  }
  return done;
}

// key[i] = vector[i] ^ mask[i % 32]; the game builds both at startup.
static int read_masked_key(pid_t pid, intptr_t base, intptr_t var, uint8_t *out, size_t max) {
  uint64_t v[2];
  uint8_t  mask[32];
  if (mem_read(pid, base + var, v, sizeof(v)) || mem_read(pid, base + var + 0x18, mask, sizeof(mask))) return -1;
  size_t n = (size_t)(v[1] - v[0]);
  if (!v[0] || v[1] <= v[0] || n > max) return -1;
  if (mem_read(pid, (intptr_t)v[0], out, n)) return -1;
  for (size_t i = 0; i < n; i++) out[i] ^= mask[i & 31];
  return (int)n;
}

static void channel_prep(pid_t pid, intptr_t base, const build_t *b) {
  if (g_code_done < b->ncode) g_code_done = code_patches(pid, base, b);
  if (!g_keys_done && b->chan_enc) {
    uint8_t enc[64], mac[64];
    int     en = read_masked_key(pid, base, b->chan_enc, enc, sizeof(enc));
    int     mn = read_masked_key(pid, base, b->chan_mac, mac, sizeof(mac));
    if (en > 0 && mn > 0) {
      channel_set_keys(enc, (size_t)en, mac, (size_t)mn);
      g_keys_done = true;
      LOGI("patcher: channel keys read (%d + %d bytes)", en, mn);
    }
  }
}

// Logs the trace entries written since the last call.
static uint64_t g_idtok_seen;
static void trace_poll(pid_t pid, intptr_t base, const build_t *b) {
  if (!g_cfg.trace || !b->ntrace || !b->ring || g_hooked_pid != pid) return;
  uint64_t idn = 0;
  if (mem_read(pid, base + b->ring + 0x700, &idn, sizeof(idn)) == 0 && idn != g_idtok_seen) {
    g_idtok_seen = idn;
    LOGI("trace: GetIdTokenV3 stub calls = %llu", (unsigned long long)idn);
  }
  uint32_t n;
  if (mem_read(pid, base + b->ring, &n, sizeof(n)) || n == g_trace_seen) return;
  if (n - g_trace_seen > RING_ENTRIES) g_trace_seen = n - RING_ENTRIES;
  struct {
    uint32_t id, ret, arg0, pad;
    uint8_t  d[16];
  } ent[RING_ENTRIES];
  if (mem_read(pid, base + b->ring + 16, ent, sizeof(ent))) return;
  for (; g_trace_seen != n; g_trace_seen++) {
    const typeof(ent[0]) *e = &ent[g_trace_seen % RING_ENTRIES];
    const trace_t *t = e->id < (uint32_t)b->ntrace ? &b->trace[e->id] : NULL;
    char extra[64] = "";
    if (t && t->deref == 1 && e->d[1] == 2)  // sockaddr_in
      snprintf(extra, sizeof(extra), " %u.%u.%u.%u:%u", e->d[4], e->d[5], e->d[6], e->d[7], (e->d[2] << 8) | e->d[3]);
    else if (t && t->deref >= 2) {
      char txt[17];
      for (int k = 0; k < 16; k++) txt[k] = e->d[k] >= 32 && e->d[k] < 127 ? (char)e->d[k] : (e->d[k] ? '.' : 0);
      txt[16] = 0;
      snprintf(extra, sizeof(extra), " \"%s\"", txt);
    }
    LOGI("trace: %s(0x%x) -> 0x%x%s", t ? t->name : "?", e->arg0, e->ret, extra);
  }
}

typedef enum { PATCH_OK, PATCH_RETRY, PATCH_GONE, PATCH_WRONG_BUILD } patch_rc_t;

static patch_rc_t patch_process(pid_t pid, intptr_t *base_out, const build_t **build_out) {
  LOGI("patcher: GT7 is running as pid %d", pid);
  set_status("patching pid %d", pid);
  intptr_t       base = 0;
  const build_t *b = NULL;
  for (long waited = 0; waited < GIVE_UP_US; waited += POLL_US, usleep(POLL_US)) {
    if (waited % 1000000 == 0 && waited && find_game() != pid) {
      set_status("pid %d exited before it was patched", pid);
      return PATCH_GONE;
    }
    if (!base) {
      base = kernel_dynlib_mapbase_addr(pid, 0);
      if (base <= 0) { base = 0; continue; }
      LOGI("patcher: eboot base 0x%lx", (long)base);
    }
    if (!b) {
      int idx = detect_build(pid, base);
      if (idx == -1) continue;
      if (idx == -2) {
        LOGE("patcher: this GT7 eboot is not a supported build (01.710.000, 01.700.000, 01.690.000 or 01.670.000), nothing was patched");
        diag_warn("this GT7 build is not supported yet: send its eboot.bin and param.json with Report");
        notify("GT7 local server: unsupported game version, not patched");
        set_status("pid %d: unknown game build, not patched", pid);
        return PATCH_WRONG_BUILD;
      }
      b = &g_builds[idx];
      LOGI("patcher: game build %s", b->version);
    }
    if (!g_psn_refused && g_hooked_pid != pid && psn_hooks(pid, base, b) < 0)
      notify("GT7 local server: PSN bypass failed, see server.log");
    int done = 0;
    for (int j = 0; j < b->nsites; j++) {
      char   repl[96];
      size_t n;
      int    st = site_check(pid, base, &b->sites[j], repl, &n);
      if (st == 1) { done++; continue; }
      if (st == 0 && mem_write(pid, base + b->sites[j].va, repl, n) == 0) done++;
    }
    if (done < b->nsites) {
      set_status("pid %d: %d of %d URL templates written, retrying", pid, done, b->nsites);
      continue;
    }
    LOGI("patcher: %d URL templates point at http://%s", b->nsites, g_cfg.patch_domain);
    notify("Gran Turismo 7 online -> local server");
    signin_watch(pid);  // from here on it can sign in
    set_status("pid %d (%s) patched, game uses http://%s", pid, b->version, g_cfg.patch_domain);
    *base_out = base;
    *build_out = b;
    return PATCH_OK;
  }
  set_status("pid %d: not patched within %d s", pid, GIVE_UP_US / 1000000);
  return PATCH_RETRY;
}

// A site back at its original bytes is written again; anything else is only reported.
static void verify_patch(pid_t pid, intptr_t base, const build_t *b) {
  for (int j = 0; j < b->nsites; j++) {
    char   repl[96];
    size_t n;
    int    st = site_check(pid, base, &b->sites[j], repl, &n);
    if (st == 0) {
      LOGW("patcher: template 0x%lx was back to its original bytes, writing it again", (long)b->sites[j].va);
      if (mem_write(pid, base + b->sites[j].va, repl, n)) LOGE("patcher: rewriting 0x%lx failed", (long)b->sites[j].va);
    } else if (st == -2) {
      LOGE("patcher: template 0x%lx holds unexpected bytes after patching", (long)b->sites[j].va);
    }
  }
}

// What the log should say about a game that went away: whether the console was still linking it.
static void game_over(pid_t pid) {
  diag_game(0, NULL);
  if (g_hooked_pid == pid && !g_linked_at)
    LOGW("patcher: pid %d ended before the console was done linking it (%d of %d PSN imports bound)", pid, g_bound, g_nslots);
}

#define MAX_ATTEMPTS 3
#define EARLY_US     (15 * 1000000)  // a game this young is looked after every 20 ms, later every 100 ms

static void *patcher_main(void *arg) {
  (void)arg;
  bool was_stopped = false;
  pid_t          handled = -1;
  intptr_t       base = 0;
  const build_t *build = NULL;
  int            attempts = 0, ticks = 0;
  bool           final = false;
  for (;;) {
    pid_t pid = find_game();
    if (pid <= 0) {
      if (handled > 0) game_over(handled);
      handled = -1;
      base = 0;
      usleep(50 * 1000);  // catch a new game early: its first PSN calls come within a second
      continue;
    }
    if (pid != handled) {
      if (handled > 0) game_over(handled);
      diag_sites_clear();
      diag_game(pid, g_title);
      handled = pid;
      g_psn_refused = false;
      g_planted = false;
      g_plant_addr = 0;
      g_code_done = 0;
      g_keys_done = false;
      g_bound = g_nslots = 0;
      g_linked_at = 0;
      g_found_at = now_micros();
      ticks = 0;
      base = 0;
      build = NULL;
      attempts = 0;
      final = false;
    }
    if (g_game_stopped) {
      set_status("pid %d is suspended behind an app, waiting", pid);
      was_stopped = true;
      usleep(500 * 1000);
      continue;
    }
    if (was_stopped) {  // back in front: say the state again
      was_stopped = false;
      set_status("pid %d is back in front", pid);
      (void)0;
    }
    if (!base && !final && attempts < MAX_ATTEMPTS) {
      attempts++;
      patch_rc_t rc = patch_process(pid, &base, &build);
      if (rc == PATCH_WRONG_BUILD || rc == PATCH_GONE) {
        final = true;
      } else if (rc == PATCH_RETRY && attempts < MAX_ATTEMPTS) {
        usleep(5 * 1000 * 1000);
      } else if (rc == PATCH_RETRY) {
        LOGE("patcher: pid %d not patched after %d attempts; restart the game to try again", pid, MAX_ATTEMPTS);
        notify("GT7 local server: game not patched, see server.log");
      }
    }
    // Back to find_game() after every pass, also for a young game: when it crashes in its first seconds the next one has to
    // be patched before its own first PSN calls, or it stays offline.
    bool early = now_micros() - g_found_at < EARLY_US;
    if (base && build) {
      psn_hooks(pid, base, build);
      channel_prep(pid, base, build);
      own_watch(pid, base, build);
      signin_watch(pid);
      trace_poll(pid, base, build);
      if (!early && ++ticks % 50 == 0) verify_patch(pid, base, build);
    }
    usleep(early && base ? 20 * 1000 : 100 * 1000);
  }
  return NULL;
}

void patcher_start(void) {
  pthread_t th;
  if (pthread_create(&th, NULL, patcher_main, NULL) == 0) {
    pthread_detach(th);
    LOGI("patcher: watching for GT7 (domain %s)", g_cfg.patch_domain);
  } else {
    LOGE("patcher: cannot start thread");
  }
}

#endif
