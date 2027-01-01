// The public lobby as the game sees it (net/net_client.h, "public games"; docs/lobby.md): the list of open rooms, the
// best one to join at a press, and hosting a room that is on the list.
//
// The list is fetched by a short-lived thread of its own, so it can be refreshed while the player is in a room and the
// present thread never waits. Joining is net_connect with the room's address (ol_address): net_client.c asks the lobby
// for the way in and then talks to the room as to any server, and it only accepts the room whose key the list showed.
//
// Hosting starts the room server (totk-server, next to the game) with --with-host and joins it over this computer's own
// loopback address. The server connects out to the lobby, so the player opens no port. It ends by itself a minute after
// the host left, also when the game crashed.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET lsock;
#define LSOCK_BAD INVALID_SOCKET
#define lsock_close closesocket
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int lsock;
#define LSOCK_BAD (-1)
#define lsock_close close
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "net/net_client.h"
#include "ol_lobby.h"
#include "ow_wire.h"
#include "platform/platform.h"

#define NL_WAIT_MS 6000      // a connect, and then the whole list, each take at most this long

static struct {
    PlatMutex mx;
    int running;             // a fetch is on its way
    char lobby[128];
    NetRoomsState state;
    char status[NET_TEXT_MAX];
    NetRoom room[NET_MAX_ROOMS];
    int nroom;
    uint64_t done_ns;        // when the last fetch ended
} R;

static void finish(NetRoomsState st, const char *why, const NetRoom *room, int n) {
    plat_mutex_lock(&R.mx);
    R.state = st;
    snprintf(R.status, sizeof R.status, "%s", why);
    if (st == NET_ROOMS_READY) {
        memcpy(R.room, room, (size_t)n * sizeof *room);
        R.nroom = n;
    }
    R.done_ns = plat_now_ns();
    R.running = 0;
    plat_mutex_unlock(&R.mx);
}

// ---- a socket with time limits

static int again(void) {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
#endif
}

// Waits until s can be read (or written), at most until the clock reads end. 1 ready, 0 not in time or failed.
static int ready(lsock s, int write, uint64_t end) {
    for (;;) {
        uint64_t now = plat_now_ns();
        if (now >= end) return 0;
        int ms = (int)((end - now) / 1000000u) + 1;
#ifdef _WIN32
        WSAPOLLFD p = {.fd = s, .events = (SHORT)(write ? POLLWRNORM : POLLRDNORM)};
        int r = WSAPoll(&p, 1, ms);
#else
        struct pollfd p = {.fd = s, .events = (short)(write ? POLLOUT : POLLIN)};
        int r = poll(&p, 1, ms);
#endif
        if (r > 0) return 1;
        if (r < 0 && !again()) return 0;
    }
}

static lsock dial(const char *host, const char *port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) || !res) return LSOCK_BAD;
    lsock got = LSOCK_BAD;
    for (struct addrinfo *a = res; a && got == LSOCK_BAD; a = a->ai_next) {
        lsock s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == LSOCK_BAD) continue;
#ifdef _WIN32
        u_long on = 1;
        ioctlsocket(s, FIONBIO, &on);
#else
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
        int err = 0;
        socklen_t len = sizeof err;
        int ok = connect(s, a->ai_addr, (int)a->ai_addrlen) == 0 ||
                 (again() && ready(s, 1, plat_now_ns() + NL_WAIT_MS * 1000000ull) &&
                  !getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) && !err);
        if (ok) got = s;
        else lsock_close(s);
    }
    freeaddrinfo(res);
    return got;
}

// ---- the list

static int by_players(const void *a, const void *b) {
    const NetRoom *x = a, *y = b;
    if (x->fits != y->fits) return y->fits - x->fits;             // rooms this game can join first
    int xfull = x->players >= x->max_players, yfull = y->players >= y->max_players;
    if (xfull != yfull) return xfull - yfull;
    if (x->locked != y->locked) return x->locked - y->locked;     // then those anyone can join
    if (x->players != y->players) return y->players - x->players; // then the liveliest
    return strcmp(x->name, y->name);
}

static void fetch(void *arg) {
    (void)arg;
    static NetRoom room[NET_MAX_ROOMS];   // one fetch runs at a time
    char lobby[128], host[128], port[8];
    plat_mutex_lock(&R.mx);
    snprintf(lobby, sizeof lobby, "%s", R.lobby);
    plat_mutex_unlock(&R.mx);
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    if (!net_address_split(lobby, OL_PORT, host, sizeof host, port, sizeof port)) {
        finish(NET_ROOMS_FAILED, "The lobby's address is not host:port.", NULL, 0);
        return;
    }
    lsock s = dial(host, port);
    if (s == LSOCK_BAD) {
        finish(NET_ROOMS_FAILED, "The lobby can't be reached right now.", NULL, 0);
        return;
    }
    uint8_t buf[4 * OL_FRAME_MAX];
    size_t have = 0, n = ol_opening(buf, OL_ROLE_LIST);
    uint64_t end = plat_now_ns() + NL_WAIT_MS * 1000000ull;
    int count = 0, done = send(s, (const char *)buf, (int)n, MSG_NOSIGNAL) == (int)n ? 0 : -1;
    const char *why = "The lobby did not answer.";
    while (!done) {
        if (!ready(s, 0, end)) break;
        int k = (int)recv(s, (char *)buf + have, (int)(sizeof buf - have), 0);
        if (k < 0 && again()) continue;
        if (k <= 0) break;
        have += (size_t)k;
        size_t at = 0;
        while (!done) {
            int type, used;
            const uint8_t *p;
            size_t len;
            used = ol_frame_read(buf + at, have - at, &type, &p, &len);
            if (!used) break;
            ol_room r;
            if (used < 0) {
                done = -1;
            } else if (type == OL_T_ROOM && ol_room_read(p, len, &r)) {
                if (count < NET_MAX_ROOMS) {
                    NetRoom *o = &room[count++];
                    memset(o, 0, sizeof *o);
                    memcpy(o->key, r.key, sizeof o->key);
                    snprintf(o->name, sizeof o->name, "%s", r.name);
                    o->players = r.players;
                    o->max_players = r.max_players;
                    o->locked = (r.flags & OL_ROOM_LOCKED) != 0;
                    o->fits = r.protocol == OW_VERSION;
                }
            } else if (type == OL_T_END) {
                done = 1;
            } else if (type == OL_T_NO && len == 1) {
                why = ol_no_text(p[0]);
                done = -1;
            }   // an entry this game cannot read, or a later lobby's extra frame, is passed over
            if (used > 0) at += (size_t)used;
        }
        memmove(buf, buf + at, have - at);
        have -= at;
    }
    lsock_close(s);
    if (done != 1) {
        finish(NET_ROOMS_FAILED, why, NULL, 0);
        return;
    }
    qsort(room, (size_t)count, sizeof *room, by_players);
    finish(NET_ROOMS_READY, "", room, count);
}

static int fake_rooms(void) {
    const char *e = cfg_get("TOTK_NET_FAKE");
    return e && !strcmp(e, "1");
}

const char *net_lobby(void) {
    const char *l = cfg_get("TOTK_NET_LOBBY");
    return l && *l ? l : OL_DEFAULT_LOBBY;
}

void net_rooms_refresh(void) {
    if (fake_rooms()) {
        static const struct { const char *name; uint8_t players, max, locked, fits; } f[] = {
            {"Lookout Landing", 7, 8, 0, 1}, {"Chill exploration FR", 5, 16, 0, 1}, {"Shrine hunters", 2, 8, 0, 1},
            {"Ultrahand builders", 8, 8, 0, 1}, {"Friends only", 3, 4, 1, 1}, {"Older version", 1, 8, 0, 0}};
        NetRoom r[sizeof f / sizeof *f];
        memset(r, 0, sizeof r);
        for (size_t i = 0; i < sizeof f / sizeof *f; i++) {
            r[i].key[0] = (uint8_t)(i + 1);
            snprintf(r[i].name, sizeof r[i].name, "%s", f[i].name);
            r[i].players = f[i].players, r[i].max_players = f[i].max, r[i].locked = f[i].locked, r[i].fits = f[i].fits;
        }
        finish(NET_ROOMS_READY, "", r, (int)(sizeof f / sizeof *f));
        return;
    }
    const char *lobby = net_lobby();
    plat_mutex_lock(&R.mx);
    int start = !R.running && *lobby;
    if (!*lobby) {
        R.state = NET_ROOMS_FAILED;
        R.nroom = 0;
        snprintf(R.status, sizeof R.status, "No lobby is set: enter one below.");
    }
    if (start) {
        if (strcmp(R.lobby, lobby)) R.nroom = 0;   // another lobby's rooms
        snprintf(R.lobby, sizeof R.lobby, "%s", lobby);
        R.running = 1;
        if (R.state != NET_ROOMS_READY || !R.nroom) R.state = NET_ROOMS_LOADING;   // else the old list stays meanwhile
    }
    plat_mutex_unlock(&R.mx);
    if (start && !plat_thread_spawn(fetch, NULL, "lobby", 0))
        finish(NET_ROOMS_FAILED, "The network thread could not be started.", NULL, 0);
}

NetRoomsState net_rooms(NetRoom *out, int max, int *count, const char **status, uint32_t *age_ms) {
    static char text[NET_TEXT_MAX];
    plat_mutex_lock(&R.mx);
    NetRoomsState st = R.state;
    int n = R.nroom < max ? R.nroom : max;
    memcpy(out, R.room, (size_t)n * sizeof *out);
    *count = n;
    snprintf(text, sizeof text, "%s", R.status);
    *age_ms = R.running || !R.done_ns ? 0 : (uint32_t)((plat_now_ns() - R.done_ns) / 1000000u);
    plat_mutex_unlock(&R.mx);
    *status = text;
    return st;
}

int net_rooms_best(const NetRoom *r, int n) {
    int best = -1;
    for (int i = 0; i < n; i++)
        if (r[i].fits && !r[i].locked && r[i].players < r[i].max_players && (best < 0 || r[i].players > r[best].players)) best = i;
    return best;
}

int net_room_join(const NetRoom *r, const char *player, const char *password) {
    NetConfig c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "%s", player);
    snprintf(c.token, sizeof c.token, "%s", r->locked ? password : "");   // an open room never gets to see it
    if (!ol_address(c.address, sizeof c.address, r->key, net_lobby())) return 0;
    return net_connect(&c);
}

// ---- hosting

// A port nothing on this computer listens on right now.
static int free_port(void) {
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    lsock s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == LSOCK_BAD) return 0;
    struct sockaddr_in a;
    socklen_t len = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int port = bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &len) ? 0 : ntohs(a.sin_port);
    lsock_close(s);
    return port;
}

const char *net_host_public(const char *player, const char *room, int max_players) {
    if (fake_rooms()) return "";
    const char *lobby = net_lobby();
    if (!*lobby) return "No lobby is set: enter one below.";
    char exe[PLAT_PATH_MAX], dir[PLAT_PATH_MAX], data[PLAT_PATH_MAX], name[OL_NAME_MAX + 1], ports[8], size[8];
    if (!plat_exe_path(dir, sizeof dir)) return "The game's folder was not found.";
    char *cut = plat_last_sep(dir);
    if (!cut) return "The game's folder was not found.";
    cut[1] = 0;
#ifdef _WIN32
    int fits = snprintf(exe, sizeof exe, "%stotk-server.exe", dir) < (int)sizeof exe;
#else
    int fits = snprintf(exe, sizeof exe, "%stotk-server", dir) < (int)sizeof exe;
#endif
    if (!fits || !plat_file_exists(exe)) return "To host, put totk-server from the server download next to the game.";
    const RtConfig *rc = rt_config();
    const char *profile = rc && rc->profile && *rc->profile ? rc->profile : rt_default_profile;
    snprintf(data, sizeof data, "%s/online", profile);
    plat_file_mkdir_p(data);
    snprintf(data, sizeof data, "%s/online/room", profile);
    int port = free_port();
    if (!port) return "No free port on this computer.";
    snprintf(ports, sizeof ports, "%d", port);
    snprintf(size, sizeof size, "%d", max_players < 2 ? 2 : max_players > OW_PLAYERS_MAX ? OW_PLAYERS_MAX : max_players);
    ol_name_clean(name, room);
    // Loopback only: players come in through the lobby, and nothing of this computer is open to the network.
    const char *argv[] = {exe, "--data", data, "--bind", "127.0.0.1", "--port", ports, "--public", "--lobby", lobby,
                          "--name", name, "--max-players", size, "--with-host", NULL};
    // The profile folder may be relative to the working folder, which the server therefore keeps.
    if (!plat_spawn(argv, ".")) return "The room server could not be started.";
    rt_log("net: hosting \"%s\" on the public list of %s, local port %d", name, lobby, port);
    NetConfig c;
    memset(&c, 0, sizeof c);
    snprintf(c.name, sizeof c.name, "%s", player);
    snprintf(c.address, sizeof c.address, "127.0.0.1:%d", port);
    c.own_room = 1;
    return net_connect(&c) ? "" : "The connection to the new room could not be started.";
}
