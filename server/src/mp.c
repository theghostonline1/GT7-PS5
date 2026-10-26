// Multiplayer, part one: the lobby (room service), matching and multiplay sessions.
//
// One gt7-server is the lobby host and keeps every room in memory. On the other consoles mp_host =
// <ip>[:<port>] in config.ini sends these routes to the host (which needs lan_access = full), with the
// caller's identity in an X-GT7-Player header, so every console sees the same rooms. With no mp_host
// the console is its own host. The host build (make host) can be the lobby host on a computer too.
//
// What the 1.710 client sends and parses (models from the client, see docs/RE-NOTES.md "Multiplayer"):
//   room/create {room_type, game_ticket, name, capacity, attributes, search_criteria, app_data,
//     rtt_samples[], np_session_id, room_version} -> Room {room_id, code, name, room_type, room_version,
//     capacity, full, game_ticket, session_stats, owner {user: sport_user}, hidden_list[], last_updated,
//     rtt_samples[], attributes}; code, name, room_type, game_ticket and session_stats are required strings
//     (the ticket and stats are base64 the client makes).
//   room/search -> {rooms[], matched_count}; room/get_detail {room_id | code} -> {room, members[{user}],
//     has_friend, app_data}; room/update_* change a room; room/heartbeat keeps it alive.
//   multiplay/create_session -> Session {id, game_ticket, automobile_net_conf, mps {address, port}}.
// RoomType: 1 LanRoom, 2 OpenMatch, 3 QuickMatch, 4 PrivateLounge, 5 SportMode.
//
// Not done yet: the race connection. Players connect peer to peer through PDI's "stime" messenger
// after signaling (multiplay/get_signaling_instance_list), with a race session server (MPS) from
// create_session; both protocols still have to be worked out on the console.
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "hs.h"

#define ROOM_TTL_S     120  // a room nobody heartbeats for this long is gone
#define CHAT_KEEP      50   // messages kept per room
#define FORWARD_S      8    // connect/send/receive timeout towards the lobby host

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static json_t         *g_rooms;  // [room record]
static json_int_t      g_next_room = 1;

// A record: {"room": Room, "members": [sport_user], "app_data": {}, "chat": [], "seen": unix time,
// "np_session_id": ""}.

static json_int_t num(json_t *o, const char *key) {
  json_t *v = json_object_get(o, key);
  return json_is_integer(v) ? json_integer_value(v) : json_is_real(v) ? (json_int_t)json_real_value(v) : 0;
}

static const char *str(json_t *o, const char *key) {
  const char *s = json_string_value(json_object_get(o, key));
  return s ? s : "";
}

static void ok(http_res_t *res, json_t *result) {
  http_res_json(res, 200, json_pack("{s:o}", "result", result ? result : json_object()));
}

// ---------------------------------------------------------------- who is calling
// A sport_user: a common/user plus the sport fields.
static json_t *sport_user(json_t *user) {
  json_t *u = json_deep_copy(user);
  api_sport_fields(u);
  return u;
}

// The local player, or the forwarding console's player (X-GT7-Player, a common/user in JSON).
static json_t *caller(const http_req_t *req) {
  const char *h = http_header(req, "x-gt7-player");
  if (h && !req->peer_loopback) {
    json_t *u = json_loads(h, 0, NULL);
    if (json_is_object(u) && json_is_string(json_object_get(u, "user_id"))) {
      json_t *s = sport_user(u);
      json_decref(u);
      return s;
    }
    json_decref(u);
  }
  json_t *me = api_user_json(), *s = sport_user(me);
  json_decref(me);
  return s;
}

// ---------------------------------------------------------------- forwarding to the lobby host
static int host_addr(struct sockaddr_in *sa) {
  char host[64];
  int  port = 8077;
  snprintf(host, sizeof(host), "%s", g_cfg.mp_host);
  char *colon = strchr(host, ':');
  if (colon) {
    *colon = '\0';
    port = atoi(colon + 1);
  }
  memset(sa, 0, sizeof(*sa));
  sa->sin_family = AF_INET;
  sa->sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, host, &sa->sin_addr) == 1) return 0;
  struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
  if (getaddrinfo(host, NULL, &hints, &ai) || !ai) return -1;
  sa->sin_addr = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
  freeaddrinfo(ai);
  return 0;
}

static int send_all(int fd, const char *p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, 0);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return -1;
    p += w;
    n -= (size_t)w;
  }
  return 0;
}

// Sends the request to the lobby host and relays its answer. The host builds the same JSON answers,
// so only the status and body come back.
static void forward(http_req_t *req, http_res_t *res) {
  struct sockaddr_in sa;
  if (host_addr(&sa)) {
    LOGW("mp: cannot resolve mp_host %s", g_cfg.mp_host);
    http_res_error(res, 502, "mp_host_unknown", NULL);
    return;
  }
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct timeval tv = {FORWARD_S, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
    LOGW("mp: lobby host %s unreachable: %s", g_cfg.mp_host, strerror(errno));
    if (fd >= 0) close(fd);
    http_res_error(res, 502, "mp_host_unreachable", NULL);
    return;
  }
  json_t *me = api_user_json();
  char   *who = json_dumps(me, JSON_COMPACT);
  json_decref(me);
  char head[2048];
  int  hn = snprintf(head, sizeof(head),
                     "%s %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                     "X-GT7-Player: %s\r\nConnection: close\r\n\r\n",
                     req->method, req->path, g_cfg.mp_host, req->body_len, who ? who : "{}");
  free(who);
  char  *buf = NULL;
  size_t len = 0, cap = 0;
  bool sent = hn > 0 && hn < (int)sizeof(head) && !send_all(fd, head, (size_t)hn) &&
              !send_all(fd, req->body, req->body_len);
  if (sent) {
    for (;;) {
      if (len + 4096 > cap) {
        cap = cap ? cap * 2 : 16384;
        if (cap > 16 * 1024 * 1024) break;
        char *nb = realloc(buf, cap);
        if (!nb) break;
        buf = nb;
      }
      ssize_t r = recv(fd, buf + len, cap - len - 1, 0);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) break;
      len += (size_t)r;
    }
  }
  close(fd);
  int   status = 0;
  char *body = buf ? (buf[len] = '\0', strstr(buf, "\r\n\r\n")) : NULL;
  if (!body || sscanf(buf, "HTTP/1.%*d %d", &status) != 1) {
    free(buf);
    LOGW("mp: no answer from the lobby host %s for %s", g_cfg.mp_host, req->path);
    http_res_error(res, 502, "mp_host_no_answer", NULL);
    return;
  }
  body += 4;
  free(res->body);
  res->status = status;
  res->content_type = "application/json";
  res->body_len = len - (size_t)(body - buf);
  res->body = malloc(res->body_len + 1);
  memcpy(res->body, body, res->body_len);
  res->body[res->body_len] = '\0';
  free(buf);
}

// ---------------------------------------------------------------- rooms
static void rooms_init(void) {
  if (!g_rooms) g_rooms = json_array();
}

static void expire(void) {
  time_t now = time(NULL);
  for (size_t i = json_array_size(g_rooms); i-- > 0;) {
    json_t *r = json_array_get(g_rooms, i);
    if (now - (time_t)num(r, "seen") > ROOM_TTL_S) {
      LOGI("mp: room %lld timed out", (long long)num(json_object_get(r, "room"), "room_id"));
      json_array_remove(g_rooms, i);
    }
  }
}

static json_t *find_room(json_t *b) {
  json_int_t  id = num(b, "room_id");
  const char *code = str(b, "code"), *np = str(b, "np_session_id");
  json_t     *r;
  size_t      i;
  json_array_foreach(g_rooms, i, r) {
    json_t *room = json_object_get(r, "room");
    if ((id && num(room, "room_id") == id) || (code[0] && !strcmp(str(room, "code"), code)) ||
        (np[0] && !strcmp(str(r, "np_session_id"), np)))
      return r;
  }
  return NULL;
}

static bool is_owner(json_t *r, json_t *who) {
  return !strcmp(str(json_object_get(json_object_get(json_object_get(r, "room"), "owner"), "user"), "user_id"),
                 str(who, "user_id"));
}

static void touch(json_t *r) {
  char now[32];
  iso8601_now(now, sizeof(now));
  json_object_set_new(json_object_get(r, "room"), "last_updated", json_string(now));
  json_object_set_new(r, "seen", json_integer((json_int_t)time(NULL)));
}

static json_t *object_or_new(json_t *b, const char *key) {
  json_t *v = json_object_get(b, key);
  return json_is_object(v) ? json_deep_copy(v) : json_object();
}

static json_t *room_detail(json_t *r) {
  json_t *members = json_array(), *m;
  size_t  i;
  json_array_foreach(json_object_get(r, "members"), i, m) {
    json_array_append_new(members, json_pack("{s:O}", "user", m));
  }
  return json_pack("{s:O, s:o, s:b, s:o}", "room", json_object_get(r, "room"), "members", members, "has_friend", 0,
                   "app_data", object_or_new(r, "app_data"));
}

static void add_member(json_t *r, json_t *who) {
  json_t *m;
  size_t  i;
  json_array_foreach(json_object_get(r, "members"), i, m) {
    if (!strcmp(str(m, "user_id"), str(who, "user_id"))) return;
  }
  json_array_append(json_object_get(r, "members"), who);
  json_t *room = json_object_get(r, "room");
  json_int_t cap = num(room, "capacity"), n = (json_int_t)json_array_size(json_object_get(r, "members"));
  json_object_set_new(room, "full", json_boolean(cap > 0 && n >= cap));
}

static void copy_if(json_t *dst, json_t *src, const char *key, json_type type) {
  json_t *v = json_object_get(src, key);
  if (v && json_typeof(v) == type) json_object_set(dst, key, v);
}

static json_t *create_room(json_t *b, json_t *who) {
  char code[8], now[32];
  random_hex(code, 3);  // 6 characters, what the client shows to share a room
  for (char *c = code; *c; c++)
    if (*c >= 'a' && *c <= 'f') *c = (char)(*c - 'a' + 'A');
  iso8601_now(now, sizeof(now));
  json_t    *rtt = json_object_get(b, "rtt_samples");
  json_int_t cap = num(b, "capacity") > 0 ? num(b, "capacity") : 16;
  json_t *room = json_pack("{s:I, s:s, s:s, s:s, s:I, s:I, s:b, s:s, s:s, s:{s:O}, s:[], s:s, s:o, s:o}",
                           "room_id", g_next_room++, "code", code, "name",
                           str(b, "name")[0] ? str(b, "name") : str(who, "nick_name"), "room_type",
                           str(b, "room_type"), "room_version", num(b, "room_version"), "capacity", cap, "full", 0,
                           "game_ticket", str(b, "game_ticket"), "session_stats", str(b, "session_stats"), "owner",
                           "user", who, "hidden_list", "last_updated", now, "rtt_samples",
                           json_is_array(rtt) ? json_deep_copy(rtt) : json_array(), "attributes",
                           object_or_new(b, "attributes"));
  json_t *r = json_pack("{s:o, s:[O], s:o, s:[], s:I, s:s, s:o}", "room", room, "members", who, "app_data",
                        object_or_new(b, "app_data"), "chat", "seen", (json_int_t)time(NULL), "np_session_id",
                        str(b, "np_session_id"), "search_criteria", object_or_new(b, "search_criteria"));
  json_array_append_new(g_rooms, r);
  LOGI("mp: %s made room %lld (%s, type %s)", str(who, "np_online_id"), (long long)num(room, "room_id"), code,
       str(room, "room_type"));
  return r;
}

static json_t *search(json_t *b) {
  json_t     *rooms = json_array(), *r;
  size_t      i, matched = 0;
  json_int_t  offset = num(b, "offset"), limit = num(b, "limit") > 0 ? num(b, "limit") : 50;
  const char *owner = str(b, "owner_id");
  json_array_foreach(g_rooms, i, r) {
    json_t *room = json_object_get(r, "room");
    if (owner[0] && strcmp(str(json_object_get(json_object_get(room, "owner"), "user"), "user_id"), owner)) continue;
    if ((json_int_t)matched++ < offset || (json_int_t)json_array_size(rooms) >= limit) continue;
    json_array_append(rooms, room);
  }
  return json_pack("{s:o, s:I}", "rooms", rooms, "matched_count", (json_int_t)matched);
}

static void room_route(const char *p, json_t *b, json_t *who, http_res_t *res) {
  json_t *r = find_room(b);
  if (str_ieq(p, "/room/create")) {
    ok(res, json_incref(json_object_get(create_room(b, who), "room")));
  } else if (str_ieq(p, "/room/search")) {
    ok(res, search(b));
  } else if (str_ieq(p, "/room/get_detail")) {
    if (!r) http_res_error(res, 404, "room_not_found", NULL);
    else {
      add_member(r, who);  // the detail is what a joining player asks for
      ok(res, room_detail(r));
    }
  } else if (str_ieq(p, "/room/get_members")) {
    if (!r) http_res_error(res, 404, "room_not_found", NULL);
    else {
      json_t *d = room_detail(r), *room = json_object_get(r, "room");
      ok(res, json_pack("{s:I, s:O, s:O, s:I}", "capacity", num(room, "capacity"), "members",
                        json_object_get(d, "members"), "owner", json_object_get(room, "owner"), "room_id",
                        num(room, "room_id")));
      json_decref(d);
    }
  } else if (str_ieq(p, "/room/delete")) {
    size_t n = 0;
    if (r && is_owner(r, who)) {
      json_t *x;
      size_t  i;
      json_array_foreach(g_rooms, i, x) {
        if (x == r) {
          json_array_remove(g_rooms, i);
          n = 1;
          break;
        }
      }
    }
    ok(res, json_pack("{s:I}", "deleted_count", (json_int_t)n));
  } else if (str_ieq(p, "/room/heartbeat")) {
    if (r) touch(r);
    ok(res, NULL);
  } else if (str_ieq(p, "/room/update_info") || str_ieq(p, "/room/update_ticket") ||
             str_ieq(p, "/room/update_members")) {
    if (r) {
      json_t *room = json_object_get(r, "room");
      copy_if(room, b, "game_ticket", JSON_STRING);
      copy_if(room, b, "session_stats", JSON_STRING);
      copy_if(room, b, "attributes", JSON_OBJECT);
      copy_if(room, b, "rtt_samples", JSON_ARRAY);
      copy_if(room, b, "full", JSON_TRUE);
      copy_if(room, b, "full", JSON_FALSE);
      copy_if(r, b, "app_data", JSON_OBJECT);
      copy_if(r, b, "search_criteria", JSON_OBJECT);
      copy_if(r, b, "np_session_id", JSON_STRING);
      touch(r);
    }
    ok(res, NULL);
  } else if (str_ieq(p, "/room/post_chat")) {
    if (r) {
      json_t *chat = json_object_get(r, "chat");
      json_array_append_new(chat, json_pack("{s:O, s:O}", "from", who, "chat", b));
      while (json_array_size(chat) > CHAT_KEEP) json_array_remove(chat, 0);
    }
    char id[33];
    random_hex(id, 16);
    ok(res, json_pack("{s:s, s:O}", "message_id", id, "chat", b));
  } else if (str_ieq(p, "/room/search_place")) {
    json_t *places = json_array(), *k;
    size_t  i;
    json_array_foreach(json_object_get(b, "place_keys"), i, k) {
      if (json_is_string(k)) json_array_append_new(places, json_pack("{s:O}", "key", k));
    }
    ok(res, json_pack("{s:o, s:i}", "places", places, "total_member_count", 0));
  } else if (str_ieq(p, "/room/list_place_event")) {
    char now[32];
    iso8601_now(now, sizeof(now));
    ok(res, json_pack("{s:[], s:s}", "events", "update_time", now));
  } else if (str_ieq(p, "/room/get_place_folders")) {
    ok(res, json_pack("{s:[]}", "folders"));
  } else {
    // enter_place, leave_place, open_place, update_block_list: nothing to keep yet
    ok(res, NULL);
  }
}

// ---------------------------------------------------------------- matching, multiplay
static void multiplay_route(const char *p, json_t *b, http_res_t *res) {
  if (str_ieq(p, "/multiplay/create_session")) {
    json_t *inst = json_object_get(json_object_get(b, "config"), "instance");
    json_t *mps = json_is_object(inst) ? json_incref(inst) : json_object();
    if (!json_is_object(inst)) {
      json_object_set_new(mps, "address", json_string(g_cfg.mps_address));
      if (g_cfg.mps_port) json_object_set_new(mps, "port", json_integer(g_cfg.mps_port));
    }
    if (!g_cfg.mps_address[0] && !json_is_object(inst))
      LOGW("mp: create_session without a race server (mps_address is not set): the race can't start yet");
    static json_int_t next_session = 1;
    ok(res, json_pack("{s:I, s:s, s:{}, s:o}", "id", next_session++, "game_ticket", str(b, "game_ticket"),
                      "automobile_net_conf", "mps", mps));
  } else if (str_ieq(p, "/multiplay/create_match")) {
    char id[33];
    random_hex(id, 16);
    ok(res, json_pack("{s:s}", "match_id", id));
  } else if (g_cfg.mps_address[0] && (str_ieq(p, "/multiplay/get_signaling_instance_list") ||
                                      str_ieq(p, "/multiplay/get_mps_instance_list") ||
                                      str_ieq(p, "/multiplay/get_mps_instance"))) {
    // signaling sits next to the race server, one port up
    int port = g_cfg.mps_port + (strstr(p, "signaling") ? 1 : 0);
    json_t *inst = json_pack("{s:s, s:i}", "address", g_cfg.mps_address, "port", port);
    ok(res, str_ieq(p, "/multiplay/get_mps_instance") ? inst : json_pack("[o]", inst));
  } else if (str_iprefix(p, "/multiplay/get_") || str_iprefix(p, "/multiplay/search_")) {
    ok(res, json_array());  // mps, mrtt and signaling instance lists, sessions, net replays: none yet
  } else {
    ok(res, NULL);
  }
}

static void matching_route(const char *p, json_t *b, http_res_t *res) {
  // enter_quick / enter_event wait for a "matched" push on the channel, which isn't sent yet.
  if (str_ieq(p, "/matching/enter_quick") || str_ieq(p, "/matching/enter_event"))
    ok(res, json_pack("{s:i}", "remaining_time", 60));
  else
    ok(res, NULL);
}

bool mp_handle(http_req_t *req, http_res_t *res) {
  const char *p = req->path;
  if (!str_iprefix(p, "/room/") && !str_iprefix(p, "/matching/") && !str_iprefix(p, "/multiplay/") &&
      !str_iprefix(p, "/team_matching/"))
    return false;
  // a console with a lobby host sends everything there; the host answers for everyone
  if (g_cfg.mp_host[0] && req->peer_loopback) {
    forward(req, res);
    return true;
  }
  json_t *b = json_loadb(req->body, req->body_len, 0, NULL);
  if (!json_is_object(b)) {
    json_decref(b);
    b = json_object();
  }
  json_t *who = caller(req);
  pthread_mutex_lock(&g_lock);
  rooms_init();
  expire();
  if (str_iprefix(p, "/room/")) room_route(p, b, who, res);
  else if (str_iprefix(p, "/multiplay/")) multiplay_route(p, b, res);
  else if (str_iprefix(p, "/matching/")) matching_route(p, b, res);
  else ok(res, NULL);  // team_matching: not yet
  pthread_mutex_unlock(&g_lock);
  json_decref(who);
  json_decref(b);
  return true;
}
