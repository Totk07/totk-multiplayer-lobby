/* The public lobby: the list of open rooms, and the way into them.
 *
 *   totk-lobby [--port N] [--bind ADDR] [--max-rooms N] [--max-players N] [--rooms-per-address N]
 *              [--players-per-address N] [--blocklist FILE]
 *
 * docs/lobby.md describes running it and the wire (online/proto/ol_lobby.h). Rooms connect out to it and stay
 * connected while they are listed; a game asks for the list, picks a room and asks to be joined. The lobby then knocks
 * at the room over its standing connection, the room opens one more connection for that player, and the lobby moves
 * bytes between the two. So a host opens no port, neither side learns the other's address, and what passes is sealed
 * between the game and the room (docs/online-wire.md): the lobby cannot read or change it.
 *
 * Everyone is treated as hostile. Each address has a limit on connections, new connections per minute and rooms; an
 * opening has to finish in OPEN_US; a room proves it holds the key it is listed under; names are checked; buffers are
 * bounded, and a side that does not read stops the other side's reading instead of filling memory.
 *
 * One process, one thread, one poll loop.
 */
#include "../online/proto/ol_lobby.h"
#include "../online/proto/ow_wire.h"
#include "../online/third_party/monocypher/monocypher.h"
#include "../server/sv_os.h"

#include <ctype.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <sys/resource.h>
#endif

#define SEC 1000000ull
#define OPEN_US (5 * SEC)       /* from accept to the end of the opening frames */
#define KNOCK_US (6 * SEC)      /* a room has this long to answer a knock */
#define LINGER_US (2 * SEC)     /* a closing connection may still send what is queued */
#define HALF_US (5 * SEC)       /* a joined pair after one side ended */
#define PIPE_IDLE_US (60 * SEC) /* games and rooms ping each other every second */
#define PIPE_MAX (32 * 1024)    /* bytes waiting for one side of a pair */
#define OUT_MAX (96 * 1024)     /* bytes waiting for anyone else: the whole list fits */
#define MAX_CONNS 8192
#define MAX_ROOMS 1024
#define ROOM_KNOCKS 16          /* unanswered knocks at one room */
#define MAX_BLOCKS 1024

enum { S_OPEN, S_JOIN, S_REGISTER, S_ANSWER, S_ROOM, S_WAIT, S_PIPE, S_CLOSING, S_DEAD };

typedef struct conn {
    int state;
    sv_sock s;
    char addr[64];      /* as the log shows it */
    char limit[64];     /* what limits count by: the address, or an IPv6 address's /64 */
    uint64_t since;     /* when this state began */
    uint64_t heard;
    uint8_t in[OL_FRAME_MAX];
    size_t in_len;
    uint8_t *out;
    size_t out_off, out_len, out_cap;
    struct conn *peer;  /* S_PIPE: the other side */
    int eof, shut;      /* S_PIPE: this side ended; our sending to it ended */
    int counted;        /* counts towards its address's connections */
    uint8_t nonce[32];  /* S_REGISTER */
    ol_room room;       /* S_ROOM */
    uint8_t ticket[16]; /* S_WAIT */
    struct conn *at;    /* S_WAIT: the room knocked at */
} conn;

typedef struct ip_entry {
    char limit[64];
    double tokens;
    uint64_t at;
} ip_entry;

enum { BLOCK_KEY, BLOCK_NAME, BLOCK_ADDRESS };
typedef struct block {
    int kind;
    uint8_t key[32];
    char text[96];
} block;

static struct {
    int max_rooms, max_players, rooms_per_ip, conns_per_ip;
    const char *blocklist;
    time_t block_mtime;
    block blocks[MAX_BLOCKS];
    int nblocks;
    conn *c[MAX_CONNS];
    int top;            /* slots at and above it are free */
    ip_entry ips[4096];
    uint8_t secret[32]; /* guest tags are made with it, so a room cannot turn one back into an address */
    uint64_t now, next_second, next_refusal_log;
    unsigned refused;
} L;

static volatile sig_atomic_t g_stop;
static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void lb_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lb_log(const char *fmt, ...) {
    char stamp[32];
    time_t t = (time_t)sv_unix_time();
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
    printf("[%s] ", stamp);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/* ---- addresses and limits ---- */

/* One home or one server is one IPv4 address, or one IPv6 /64: a limit per IPv6 address would limit nobody. */
static void limit_of(char out[64], const char *addr) {
    uint8_t b[16];
    if (strchr(addr, ':') && inet_pton(AF_INET6, addr, b) == 1)
        snprintf(out, 64, "%02x%02x:%02x%02x:%02x%02x:%02x%02x::/64", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    else
        snprintf(out, 64, "%s", addr);
}

static ip_entry *ip_of(const char *limit) {
    ip_entry *old = &L.ips[0];
    for (size_t i = 0; i < sizeof L.ips / sizeof *L.ips; i++) {
        ip_entry *e = &L.ips[i];
        if (!strcmp(e->limit, limit)) return e;
        if (!e->limit[0]) {
            old = e;
            break;
        }
        if (e->at < old->at) old = e;
    }
    snprintf(old->limit, sizeof old->limit, "%s", limit);
    old->tokens = 40;
    old->at = L.now;
    return old;
}

/* New connections: 40 at once, then two a second. */
static int ip_take(const char *limit) {
    ip_entry *e = ip_of(limit);
    e->tokens += (double)(L.now - e->at) / 1e6 * 2.0;
    e->at = L.now;
    if (e->tokens > 40) e->tokens = 40;
    if (e->tokens < 1) return 0;
    e->tokens -= 1;
    return 1;
}

/* ---- the blocklist ---- */

static int same_folded(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return 1;
}

static int holds_folded(const char *text, const char *part) {
    size_t n = strlen(text), k = strlen(part);
    for (size_t i = 0; k && i + k <= n; i++)
        if (same_folded(text + i, part, k)) return 1;
    return 0;
}

static int blocked(int kind, const void *what) {
    for (int i = 0; i < L.nblocks; i++) {
        const block *b = &L.blocks[i];
        if (b->kind != kind) continue;
        if (kind == BLOCK_KEY ? !memcmp(b->key, what, 32)
            : kind == BLOCK_NAME ? holds_folded(what, b->text) : !strcmp(b->text, what))
            return 1;
    }
    return 0;
}

/* Why a room may not be listed: 0, OL_NO_BLOCKED or OL_NO_NAME. */
static int room_refused(const conn *c, const ol_room *r) {
    if (blocked(BLOCK_KEY, r->key) || blocked(BLOCK_ADDRESS, c->limit)) return OL_NO_BLOCKED;
    return blocked(BLOCK_NAME, r->name) ? OL_NO_NAME : 0;
}

/* Reads the file when it changed: lines "key <64 hex>", "name <part of a name>", "address <address>". 1 when read. */
static int blocks_load(void) {
    struct stat st;
    if (!L.blocklist || stat(L.blocklist, &st) || st.st_mtime == L.block_mtime) return 0;
    FILE *f = fopen(L.blocklist, "r");
    if (!f) return 0;
    L.block_mtime = st.st_mtime;
    L.nblocks = 0;
    char line[256];
    for (int no = 1; fgets(line, sizeof line, f); no++) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = line + strcspn(line, " ");
        if (*v) *v++ = 0;
        while (*v == ' ') v++;
        if (!line[0] || line[0] == '#') continue;
        block b = { .kind = !strcmp(line, "key") ? BLOCK_KEY : !strcmp(line, "name") ? BLOCK_NAME
                            : !strcmp(line, "address") ? BLOCK_ADDRESS : -1 };
        int ok = b.kind >= 0 && *v && strlen(v) < sizeof b.text && L.nblocks < MAX_BLOCKS;
        if (ok && b.kind == BLOCK_KEY) {
            char as_address[80], rest[8];
            ok = strlen(v) == 64 && snprintf(as_address, sizeof as_address, "%s@x", v) > 0 &&
                 ol_address_read(as_address, b.key, rest, sizeof rest);
        } else if (ok && b.kind == BLOCK_ADDRESS) {
            limit_of(b.text, v);
        } else if (ok) {
            snprintf(b.text, sizeof b.text, "%s", v);
        }
        if (ok) L.blocks[L.nblocks++] = b;
        else lb_log("%s line %d is not a block; skipped", L.blocklist, no);
    }
    fclose(f);
    lb_log("read %d blocks from %s", L.nblocks, L.blocklist);
    return 1;
}

/* ---- connections ---- */

static void set_state(conn *c, int state) {
    c->state = state;
    c->since = L.now;
}

static void drop(conn *c, const char *why);

/* Queues bytes for c; over max the connection is given up. */
static void out_put(conn *c, const void *data, size_t n, size_t max) {
    if (c->state == S_DEAD) return;
    if (c->out_off) {
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    if (c->out_len + n > max) {
        drop(c, "not reading");
        return;
    }
    if (c->out_len + n > c->out_cap) {
        size_t cap = c->out_cap ? c->out_cap : 1024;
        while (cap < c->out_len + n) cap *= 2;
        uint8_t *p = realloc(c->out, cap);
        if (!p) {
            drop(c, "out of memory");
            return;
        }
        c->out = p;
        c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, data, n);
    c->out_len += n;
}

static void say(conn *c, int type, const void *payload, size_t n) {
    uint8_t f[OL_FRAME_MAX];
    out_put(c, f, ol_frame(f, type, payload, n), OUT_MAX);
}

static size_t waiting(const conn *c) { return c->out_len - c->out_off; }

static void room_gone(conn *room, const char *why);

/* Ends c after what is queued for it went out. */
static void finish(conn *c) {
    if (c->state == S_ROOM) room_gone(c, "left");
    if (c->state != S_DEAD) set_state(c, S_CLOSING);
}

static void refuse(conn *c, int why) {
    uint8_t w = (uint8_t)why;
    say(c, OL_T_NO, &w, 1);
    finish(c);
}

static void drop(conn *c, const char *why) {
    if (c->state == S_DEAD) return;
    if (c->state == S_ROOM) room_gone(c, why);
    conn *p = c->peer;
    c->peer = NULL;
    set_state(c, S_DEAD);
    if (p) {
        p->peer = NULL;
        set_state(p, S_DEAD);
    }
}

/* ---- rooms ---- */

static int count_state(int state) {
    int n = 0;
    for (int i = 0; i < L.top; i++) n += L.c[i] && L.c[i]->state == state;
    return n;
}

static conn *room_by_key(const uint8_t key[32]) {
    for (int i = 0; i < L.top; i++)
        if (L.c[i] && L.c[i]->state == S_ROOM && !memcmp(L.c[i]->room.key, key, 32)) return L.c[i];
    return NULL;
}

/* The room's standing connection ended. Players already joined stay: their connections are their own. */
static void room_gone(conn *room, const char *why) {
    room->state = S_CLOSING; /* first, so nothing below finds it listed */
    for (int i = 0; i < L.top; i++) {
        conn *c = L.c[i];
        if (c && c->state == S_WAIT && c->at == room) {
            c->at = NULL;
            refuse(c, OL_NO_GONE);
        }
    }
    lb_log("room \"%s\" is off the list (%s)", room->room.name, why);
}

/* What a room says about itself, made consistent. */
static void room_tidy(ol_room *r) {
    r->flags &= OL_ROOM_LOCKED;
    if (!r->max_players) r->max_players = 1;
    if (r->max_players > OW_PLAYERS_MAX) r->max_players = OW_PLAYERS_MAX;
    if (r->players > OW_PLAYERS_MAX) r->players = OW_PLAYERS_MAX;
}

static void on_register(conn *c, const uint8_t *p, size_t n) {
    ol_room r;
    int ok = ol_register_read(p, n, c->nonce, &r);
    if (ok < 1) {
        refuse(c, ok ? OL_NO_AUTH : OL_NO_NAME);
        return;
    }
    int why = room_refused(c, &r);
    if (why) {
        lb_log("refused room \"%s\" from %s: blocked", r.name, c->addr);
        refuse(c, why);
        return;
    }
    conn *old = room_by_key(r.key);
    if (old) drop(old, "connected again");
    int here = 0;
    for (int i = 0; i < L.top; i++)
        here += L.c[i] && L.c[i]->state == S_ROOM && !strcmp(L.c[i]->limit, c->limit);
    if (here >= L.rooms_per_ip) {
        refuse(c, OL_NO_LIMIT);
        return;
    }
    if (count_state(S_ROOM) >= L.max_rooms) {
        refuse(c, OL_NO_FULL);
        return;
    }
    room_tidy(&r);
    c->room = r;
    set_state(c, S_ROOM);
    say(c, OL_T_LISTED, NULL, 0);
    char hex[17];
    for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", r.key[i]);
    lb_log("room \"%s\" is listed, from %s, key %s...", r.name, c->addr, hex);
}

static void on_state(conn *c, const uint8_t *p, size_t n) {
    ol_room r;
    if (!ol_room_read(p, n, &r) || memcmp(r.key, c->room.key, 32)) {
        refuse(c, OL_NO_PROTOCOL);
        return;
    }
    int why = strcmp(r.name, c->room.name) ? room_refused(c, &r) : 0;
    if (why) {
        refuse(c, why);
        return;
    }
    room_tidy(&r);
    c->room = r;
    say(c, OL_T_OK, NULL, 0);
}

static void on_list(conn *c) {
    unsigned n = 0;
    for (int i = 0; i < L.top; i++) {
        uint8_t f[OL_FRAME_MAX];
        if (!L.c[i] || L.c[i]->state != S_ROOM) continue;
        out_put(c, f, ol_room_frame(f, OL_T_ROOM, &L.c[i]->room), OUT_MAX);
        n++;
    }
    uint8_t count[2] = { (uint8_t)n, (uint8_t)(n >> 8) };
    say(c, OL_T_END, count, 2);
    finish(c);
}

/* ---- joining a player to a room ---- */

static void on_join(conn *c, const uint8_t key[32]) {
    conn *room = room_by_key(key);
    if (!room) {
        refuse(c, OL_NO_GONE);
        return;
    }
    int knocks = 0;
    for (int i = 0; i < L.top; i++) knocks += L.c[i] && L.c[i]->state == S_WAIT && L.c[i]->at == room;
    if (knocks >= ROOM_KNOCKS || count_state(S_PIPE) / 2 >= L.max_players) {
        refuse(c, OL_NO_FULL);
        return;
    }
    uint8_t knock[24];
    if (ow_random(c->ticket, sizeof c->ticket)) {
        refuse(c, OL_NO_FULL);
        return;
    }
    /* The tag lets the room count a guest's tries without learning the address; another room gets another tag. */
    memcpy(knock, c->ticket, 16);
    crypto_blake2b_ctx h;
    crypto_blake2b_keyed_init(&h, 8, L.secret, sizeof L.secret);
    crypto_blake2b_update(&h, room->room.key, 32);
    crypto_blake2b_update(&h, (const uint8_t *)c->limit, strlen(c->limit));
    crypto_blake2b_final(&h, knock + 16);
    c->at = room;
    set_state(c, S_WAIT);
    say(room, OL_T_KNOCK, knock, sizeof knock);
}

static void on_answer(conn *c, const uint8_t ticket[16]) {
    conn *guest = NULL;
    for (int i = 0; i < L.top && !guest; i++)
        if (L.c[i] && L.c[i]->state == S_WAIT && !crypto_verify16(L.c[i]->ticket, ticket)) guest = L.c[i];
    if (!guest) {
        drop(c, "");
        return;
    }
    /* A room with many players answers many knocks: those connections are not its address's to count. */
    c->counted = 0;
    ip_entry *ip = ip_of(c->limit);
    if (ip->tokens < 40) ip->tokens += 1;
    lb_log("a player joins \"%s\"", guest->at->room.name);
    guest->at = NULL;
    say(guest, OL_T_READY, NULL, 0);
    if (guest->state == S_DEAD) {
        drop(c, "");
        return;
    }
    guest->peer = c;
    c->peer = guest;
    set_state(guest, S_PIPE);
    set_state(c, S_PIPE);
    c->heard = guest->heard = L.now;
}

/* ---- reading ---- */

static void on_opening(conn *c, int role) {
    switch (role) {
    case OL_ROLE_LIST: on_list(c); break;
    case OL_ROLE_JOIN: c->state = S_JOIN; break; /* not set_state: the opening's time limit covers the first frame too */
    case OL_ROLE_ANSWER: c->state = S_ANSWER; break;
    case OL_ROLE_ROOM:
        if (ow_random(c->nonce, sizeof c->nonce)) {
            refuse(c, OL_NO_FULL);
            break;
        }
        c->state = S_REGISTER;
        say(c, OL_T_NONCE, c->nonce, sizeof c->nonce);
        break;
    default: refuse(c, -role);
    }
}

static void on_frame(conn *c, int type, const uint8_t *p, size_t n) {
    c->heard = L.now;
    if (c->state == S_JOIN && type == OL_T_JOIN && n == 32) on_join(c, p);
    else if (c->state == S_ANSWER && type == OL_T_ANSWER && n == 16) on_answer(c, p);
    else if (c->state == S_REGISTER && type == OL_T_REGISTER) on_register(c, p, n);
    else if (c->state == S_ROOM && type == OL_T_STATE) on_state(c, p, n);
    else refuse(c, OL_NO_PROTOCOL);
}

static void in_take(conn *c, size_t n) {
    memmove(c->in, c->in + n, c->in_len - n);
    c->in_len -= n;
}

/* Whatever came with the opening frames, until the input runs out or belongs to the other side. */
static void in_parse(conn *c) {
    for (;;) {
        if (c->state == S_OPEN) {
            if (c->in_len < OL_OPENING) return;
            int role = ol_opening_read(c->in);
            in_take(c, OL_OPENING);
            on_opening(c, role);
        } else if (c->state == S_JOIN || c->state == S_ANSWER || c->state == S_REGISTER || c->state == S_ROOM) {
            int type;
            const uint8_t *p;
            size_t n;
            uint8_t frame[OL_FRAME_MAX];
            int k = ol_frame_read(c->in, c->in_len, &type, &p, &n);
            if (k < 0) refuse(c, OL_NO_PROTOCOL);
            if (k <= 0) return;
            memcpy(frame, p, n);
            in_take(c, (size_t)k);
            on_frame(c, type, frame, n);
        } else {
            return;
        }
    }
}

static void conn_read(conn *c) {
    if (c->state == S_PIPE) {
        uint8_t buf[PIPE_MAX];
        conn *p = c->peer;
        size_t space = PIPE_MAX - waiting(p);
        if (c->eof || !space || waiting(p) > PIPE_MAX) return;
        int k = sv_recv(c->s, buf, space);
        if (k > 0) {
            c->heard = p->heard = L.now;
            out_put(p, buf, (size_t)k, OUT_MAX);
        } else if (k == 0) {
            c->eof = 1;
            c->since = p->since = L.now;
        } else if (k == -2) {
            drop(c, "");
        }
        return;
    }
    if (c->state == S_CLOSING || c->state == S_WAIT) {
        /* A player who waits has nothing to say yet; one who closes may still be sending. */
        uint8_t sink[512];
        int k = sv_recv(c->s, sink, sizeof sink);
        if (k == 0 || k == -2) drop(c, "");
        else if (k > 0 && c->state == S_WAIT) refuse(c, OL_NO_PROTOCOL);
        return;
    }
    if (c->in_len == sizeof c->in) return;
    int k = sv_recv(c->s, c->in + c->in_len, sizeof c->in - c->in_len);
    if (k == -1) return;
    if (k <= 0) {
        drop(c, "connection lost");
        return;
    }
    c->in_len += (size_t)k;
    in_parse(c);
    if (c->state == S_PIPE && c->in_len) {
        out_put(c->peer, c->in, c->in_len, OUT_MAX);
        c->in_len = 0;
    }
}

static void conn_flush(conn *c) {
    while (waiting(c)) {
        int k = sv_send(c->s, c->out + c->out_off, waiting(c));
        if (k < 0) {
            drop(c, "connection lost");
            return;
        }
        if (!k) return;
        c->out_off += (size_t)k;
    }
    c->out_off = c->out_len = 0;
    int last = c->state == S_CLOSING || (c->state == S_PIPE && c->peer->eof);
    if (last && !c->shut) {
        sv_shutdown_send(c->s);
        c->shut = 1;
    }
}

/* ---- the loop ---- */

static void accept_new(sv_sock listener) {
    for (int k = 0; k < 64; k++) {
        char addr[64], limit[64];
        sv_sock s = sv_accept(listener, addr, sizeof addr);
        if (s == SV_BAD_SOCK) return;
        limit_of(limit, addr);
        int slot = -1, here = 0;
        for (int i = 0; i < MAX_CONNS && (i < L.top || slot < 0); i++) {
            if (!L.c[i]) {
                if (slot < 0) slot = i;
            } else {
                here += L.c[i]->counted && !strcmp(L.c[i]->limit, limit);
            }
        }
        conn *c = slot >= 0 && here < L.conns_per_ip && !blocked(BLOCK_ADDRESS, limit) && ip_take(limit)
                      ? calloc(1, sizeof *c) : NULL;
        if (!c) {
            sv_close(s);
            L.refused++;
            continue;
        }
        c->s = s;
        c->counted = 1;
        c->heard = L.now;
        snprintf(c->addr, sizeof c->addr, "%s", addr);
        snprintf(c->limit, sizeof c->limit, "%s", limit);
        set_state(c, S_OPEN);
        L.c[slot] = c;
        if (slot >= L.top) L.top = slot + 1;
    }
}

static void timers(void) {
    for (int i = 0; i < L.top; i++) {
        conn *c = L.c[i];
        if (!c) continue;
        uint64_t age = L.now - c->since;
        switch (c->state) {
        case S_OPEN:
        case S_JOIN:
        case S_REGISTER:
        case S_ANSWER:
            if (age > OPEN_US) drop(c, "");
            break;
        case S_WAIT:
            if (age > KNOCK_US) refuse(c, OL_NO_SILENT);
            break;
        case S_ROOM:
            if (L.now - c->heard > OL_SILENCE_S * SEC) drop(c, "silent");
            break;
        case S_PIPE:
            if (L.now - c->heard > PIPE_IDLE_US || ((c->eof || c->peer->eof) && age > HALF_US) || (c->shut && c->peer->shut))
                drop(c, "");
            break;
        case S_CLOSING:
            if (age > LINGER_US) drop(c, "");
            break;
        }
    }
    if (L.now < L.next_second) return;
    L.next_second = L.now + SEC;
    if (L.refused && L.now >= L.next_refusal_log) {
        lb_log("refused %u connections over the limits", L.refused);
        L.refused = 0;
        L.next_refusal_log = L.now + 30 * SEC;
    }
    if (blocks_load())
        for (int i = 0; i < L.top; i++) {
            int why = L.c[i] && L.c[i]->state == S_ROOM ? room_refused(L.c[i], &L.c[i]->room) : 0;
            if (why) refuse(L.c[i], why);
        }
}

static void sweep(void) {
    for (int i = 0; i < L.top; i++) {
        conn *c = L.c[i];
        if (!c || c->state != S_DEAD) continue;
        sv_close(c->s);
        free(c->out);
        free(c);
        L.c[i] = NULL;
    }
    while (L.top && !L.c[L.top - 1]) L.top--;
}

static void turn(sv_sock listener) {
    static sv_pollfd fds[MAX_CONNS + 1];
    static int idx[MAX_CONNS + 1];
    size_t n = 0;
    sv_pollfd_set(&fds[n], listener, 1, 0);
    idx[n++] = -1;
    for (int i = 0; i < L.top; i++) {
        conn *c = L.c[i];
        if (!c) continue;
        int rd = c->state != S_PIPE || (!c->eof && waiting(c->peer) < PIPE_MAX), wr = waiting(c) > 0;
        if (!rd && !wr) continue; /* a hung-up socket would otherwise wake every poll */
        sv_pollfd_set(&fds[n], c->s, rd, wr);
        idx[n++] = i;
    }
    sv_poll(fds, n, 200);
    L.now = sv_now_us();
    for (size_t k = 1; k < n; k++) {
        conn *c = L.c[idx[k]];
        if (c->state != S_DEAD && sv_poll_readable(&fds[k])) conn_read(c);
    }
    if (sv_poll_readable(&fds[0])) accept_new(listener);
    timers();
    for (int i = 0; i < L.top; i++) {
        conn *c = L.c[i];
        if (c && c->state != S_DEAD && (waiting(c) || c->state == S_CLOSING || c->state == S_PIPE)) conn_flush(c);
    }
    sweep();
}

static int number(const char *v, int lo, int hi, int *out) {
    char *end;
    long x = strtol(v, &end, 10);
    if (*end || end == v || x < lo || x > hi) return 0;
    *out = (int)x;
    return 1;
}

static void usage(void) {
    printf("usage: totk-lobby [options]\n"
           "  --port N                 TCP port (default %d)\n"
           "  --bind ADDR              address to listen on (default 0.0.0.0; :: for IPv4 and IPv6)\n"
           "  --max-rooms N            rooms listed at once (default 200)\n"
           "  --max-players N          players joined to rooms at once (default 1000)\n"
           "  --rooms-per-address N    rooms one address may list (default 4)\n"
           "  --players-per-address N  connections one address may have, players and rooms (default 12)\n"
           "  --blocklist FILE         rooms, names and addresses to refuse; read again when it changes\n", OL_PORT);
}

int main(int argc, char **argv) {
    const char *bind_addr = "0.0.0.0";
    int port = OL_PORT;
    L.max_rooms = 200;
    L.max_players = 1000;
    L.rooms_per_ip = 4;
    L.conns_per_ip = 12;
    for (int i = 1; i < argc; i += 2) {
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        int ok = 0;
        if (!strcmp(argv[i], "--port")) ok = number(v, 1, 65535, &port);
        else if (!strcmp(argv[i], "--max-rooms")) ok = number(v, 1, MAX_ROOMS, &L.max_rooms);
        else if (!strcmp(argv[i], "--max-players")) ok = number(v, 1, MAX_CONNS / 2 - MAX_ROOMS, &L.max_players);
        else if (!strcmp(argv[i], "--rooms-per-address")) ok = number(v, 1, MAX_ROOMS, &L.rooms_per_ip);
        else if (!strcmp(argv[i], "--players-per-address")) ok = number(v, 1, MAX_CONNS, &L.conns_per_ip);
        else if (!strcmp(argv[i], "--bind") && *v) bind_addr = v, ok = 1;
        else if (!strcmp(argv[i], "--blocklist") && *v) L.blocklist = v, ok = 1;
        if (!ok) {
            usage();
            return strcmp(argv[i], "--help") && strcmp(argv[i], "-h") ? 2 : 0;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 4096);
    if (sv_net_init() || ow_random(L.secret, sizeof L.secret)) {
        fprintf(stderr, "cannot start networking\n");
        return 1;
    }
#ifndef _WIN32
    /* Every joined player holds two sockets; the usual soft limit of 1024 files would stop at 500 players. */
    struct rlimit rl;
    if (!getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < MAX_CONNS + 64) {
        rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max > MAX_CONNS + 64 ? MAX_CONNS + 64 : rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
#endif
    char err[160];
    sv_sock listener = sv_listen(bind_addr, (uint16_t)port, err, sizeof err);
    if (listener == SV_BAD_SOCK) {
        fprintf(stderr, "cannot listen: %s\n", err);
        return 1;
    }
    L.now = sv_now_us();
    blocks_load();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    lb_log("totk-lobby listening on %s port %d (TCP), lobby protocol %d, up to %d rooms and %d players", bind_addr, port,
           OL_VERSION, L.max_rooms, L.max_players);
    while (!g_stop) turn(listener);
    lb_log("stopping");
    return 0;
}
