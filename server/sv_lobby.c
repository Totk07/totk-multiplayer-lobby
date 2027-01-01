/* The room's connection to the public lobby (sv_lobby.h). The wire is online/proto/ol_lobby.h.
 *
 * The lobby is not trusted with more than it needs: it learns the room's name, its public key and how many play. What
 * it hands over are knocks; each becomes a connection out to the same lobby that the room then treats as hostile, as
 * it does any new connection. The name lookup runs on a thread (sv_resolve_start), since a slow name server would
 * otherwise stop the room's loop for everyone in it.
 */
#include "sv_lobby.h"

#include <stdlib.h>
#include <string.h>

#include "../online/proto/ol_lobby.h"

#define SEC 1000000ull
#define CONNECT_US (10 * SEC)
#define ANSWERS 16 /* players on their way in at once; the lobby sends no more knocks than this unanswered */

enum { L_OFF, L_IDLE, L_RESOLVING, L_CONNECTING, L_OPENING, L_REGISTERING, L_LISTED };

typedef struct answer {
    int used;
    sv_sock s;
    uint64_t since;
    size_t sent;
    uint8_t out[OL_OPENING + OL_HEADER + 16];
    char tag[24];
} answer;

static struct {
    int state;
    char lobby[128];   /* "host:port" as configured */
    char host[112], ip[64];
    uint16_t port;
    sv_sock s;
    uint64_t since, retry_at, heard, said;
    unsigned tries;
    uint8_t in[OL_FRAME_MAX];
    size_t in_len;
    uint8_t out[2 * OL_FRAME_MAX];
    size_t out_len;
    ol_room told;      /* the state the lobby last got */
    char why[160];     /* why the room is not listed */
    answer a[ANSWERS];
} B = { .s = SV_BAD_SOCK };

/* "host", "host:port", "[v6]:port" */
static int lobby_parse(const char *a) {
    const char *end = a + strlen(a), *colon = strrchr(a, ':');
    if (*a == '[') {
        a++;
        end = strchr(a, ']');
        if (!end) return -1;
        colon = end[1] == ':' ? end + 1 : NULL;
    } else if (colon) {
        end = colon;
    }
    size_t n = (size_t)(end - a);
    long port = colon ? strtol(colon + 1, NULL, 10) : OL_PORT;
    if (!n || n >= sizeof B.host || port < 1 || port > 65535) return -1;
    memcpy(B.host, a, n);
    B.host[n] = 0;
    B.port = (uint16_t)port;
    return 0;
}

static void room_now(ol_room *r) {
    memset(r, 0, sizeof *r);
    int players, max, locked;
    const char *name;
    sv_room_summary(&name, &players, &max, &locked);
    memcpy(r->key, g_store.identity.pub, 32);
    r->protocol = OW_VERSION;
    r->flags = locked ? OL_ROOM_LOCKED : 0;
    r->players = (uint8_t)players;
    r->max_players = (uint8_t)max;
    ol_name_clean(r->name, name);
}

/* Off the lobby, to try again after a while: 2 s, doubling to a minute. */
static void lost(uint64_t now, const char *why) {
    if (B.state == L_LISTED || strcmp(B.why, why)) sv_log("lobby %s: %s", B.lobby, why);
    snprintf(B.why, sizeof B.why, "%s", why);
    sv_close(B.s);
    B.s = SV_BAD_SOCK;
    if (B.state == L_LISTED) B.tries = 0;
    B.retry_at = now + (B.tries >= 5 ? 60 : 2u << B.tries) * SEC;
    if (B.tries < 5) B.tries++;
    B.in_len = B.out_len = 0;
    B.state = L_IDLE;
}

/* 0 when the lobby does not read: it is then given up. */
static int queue(const uint8_t *p, size_t n) {
    if (B.out_len + n > sizeof B.out) return 0;
    memcpy(B.out + B.out_len, p, n);
    B.out_len += n;
    return 1;
}

int sv_lobby_set(int on, const char *lobby) {
    uint64_t now = sv_now_us();
    if (!on) {
        if (B.state != L_OFF) sv_log("the room is off the public list");
        sv_lobby_stop();
        return 0;
    }
    if (!*lobby) lobby = B.lobby[0] ? B.lobby : OL_DEFAULT_LOBBY;
    char want[sizeof B.lobby];
    snprintf(want, sizeof want, "%s", lobby);
    if (!want[0] || lobby_parse(want)) return -1;
    sv_lobby_stop();
    snprintf(B.lobby, sizeof B.lobby, "%s", want);
    B.state = L_IDLE;
    B.retry_at = now;
    B.tries = 0;
    snprintf(B.why, sizeof B.why, "connecting");
    return 0;
}

void sv_lobby_stop(void) {
    sv_close(B.s);
    B.s = SV_BAD_SOCK;
    for (int i = 0; i < ANSWERS; i++)
        if (B.a[i].used) sv_close(B.a[i].s), B.a[i].used = 0;
    B.in_len = B.out_len = 0;
    B.state = L_OFF;
}

void sv_lobby_status(char *out, size_t n) {
    if (B.state == L_OFF) snprintf(out, n, "not on the public list (public on lists it)");
    else if (B.state == L_LISTED) snprintf(out, n, "on the public list of %s", B.lobby);
    else snprintf(out, n, "not on the public list of %s yet: %s", B.lobby, B.why);
}

/* ---- knocks ---- */

static void on_knock(const uint8_t *p, uint64_t now) {
    for (int i = 0; i < ANSWERS; i++) {
        answer *a = &B.a[i];
        if (a->used) continue;
        a->s = sv_connect(B.ip, B.port);
        if (a->s == SV_BAD_SOCK) return;
        a->used = 1;
        a->since = now;
        a->sent = 0;
        size_t n = ol_opening(a->out, OL_ROLE_ANSWER);
        ol_frame(a->out + n, OL_T_ANSWER, p, 16);
        memcpy(a->tag, "guest-", 6);
        sv_hex(a->tag + 6, p + 16, 8);
        return;
    }
}

static void answers_poll(uint64_t now) {
    for (int i = 0; i < ANSWERS; i++) {
        answer *a = &B.a[i];
        if (!a->used) continue;
        sv_pollfd f;
        sv_pollfd_set(&f, a->s, 0, 1);
        int k = sv_poll(&f, 1, 0) > 0 && (sv_poll_writable(&f) || sv_poll_readable(&f))
                    ? sv_send(a->s, a->out + a->sent, sizeof a->out - a->sent) : 0;
        if (k > 0) a->sent += (size_t)k;
        if (a->sent == sizeof a->out) {
            a->used = 0;
            sv_room_adopt(a->s, a->tag);
        } else if (k < 0 || now - a->since > CONNECT_US) {
            a->used = 0;
            sv_close(a->s);
        }
    }
}

/* ---- the standing connection ---- */

static void tell(uint64_t now) {
    uint8_t f[OL_FRAME_MAX];
    ol_room r;
    room_now(&r);
    /* A change goes out at most once a second, so players coming and going cannot flood the lobby. */
    int changed = memcmp(&r, &B.told, sizeof r) != 0;
    if (now - B.said < (changed ? SEC : OL_STATE_S * SEC)) return;
    if (!queue(f, ol_room_frame(f, OL_T_STATE, &r))) {
        lost(now, "the lobby stopped reading");
        return;
    }
    B.told = r;
    B.said = now;
}

/* 0 when the connection is over. */
static int on_lobby_frame(int type, const uint8_t *p, size_t n, uint64_t now) {
    B.heard = now;
    if (type == OL_T_NO && n == 1) {
        lost(now, ol_no_text(p[0]));
        /* These answers do not change by asking again soon. */
        if (p[0] == OL_NO_BLOCKED || p[0] == OL_NO_NAME || p[0] == OL_NO_VERSION) B.retry_at = now + 600 * SEC;
        return 0;
    }
    if (type == OL_T_NONCE && n == 32 && B.state == L_OPENING) {
        uint8_t f[OL_FRAME_MAX];
        room_now(&B.told);
        queue(f, ol_register_frame(f, &B.told, g_store.identity.secret, p));
        B.state = L_REGISTERING;
    } else if (type == OL_T_LISTED && B.state == L_REGISTERING) {
        B.state = L_LISTED;
        B.said = now;
        B.tries = 0;
        B.why[0] = 0;
        sv_log("\"%s\" is on the public list of %s: anyone can join%s", B.told.name, B.lobby,
               B.told.flags & OL_ROOM_LOCKED ? " who has the password or a claim code" : " without a code");
    } else if (type == OL_T_KNOCK && n == 24 && B.state == L_LISTED) {
        on_knock(p, now);
    } else if (type != OL_T_OK) {
        lost(now, "the lobby sent something this server does not understand");
        return 0;
    }
    return 1;
}

static void lobby_read(uint64_t now) {
    for (;;) {
        int k = sv_recv(B.s, B.in + B.in_len, sizeof B.in - B.in_len);
        if (k == -1) return;
        if (k <= 0) {
            lost(now, "the connection to the lobby ended");
            return;
        }
        B.in_len += (size_t)k;
        for (;;) {
            int type;
            const uint8_t *p;
            size_t n;
            uint8_t body[OL_PAYLOAD_MAX];
            int used = ol_frame_read(B.in, B.in_len, &type, &p, &n);
            if (used < 0) {
                lost(now, "the lobby sent something this server does not understand");
                return;
            }
            if (!used) break;
            memcpy(body, p, n);
            memmove(B.in, B.in + used, B.in_len - (size_t)used);
            B.in_len -= (size_t)used;
            if (!on_lobby_frame(type, body, n, now)) return;
        }
    }
}

void sv_lobby_poll(uint64_t now) {
    if (B.state == L_OFF) return;
    answers_poll(now);
    if (B.state == L_IDLE) {
        if (now < B.retry_at || sv_resolve_start(B.host)) return;
        B.state = L_RESOLVING;
        B.since = now;
        return;
    }
    if (B.state == L_RESOLVING) {
        int r = sv_resolve_get(B.ip, sizeof B.ip);
        if (r < 0) lost(now, "its name could not be looked up");
        if (r <= 0) return;
        B.s = sv_connect(B.ip, B.port);
        if (B.s == SV_BAD_SOCK) {
            lost(now, "no connection");
            return;
        }
        B.state = L_CONNECTING;
        B.since = B.heard = now;
        return;
    }
    if (B.state == L_CONNECTING) {
        sv_pollfd f;
        sv_pollfd_set(&f, B.s, 0, 1);
        int ready = sv_poll(&f, 1, 0) > 0;
        if (ready) {
            uint8_t o[OL_OPENING];
            if (sv_poll_readable(&f) || sv_send(B.s, o, ol_opening(o, OL_ROLE_ROOM)) != OL_OPENING) {
                lost(now, "no connection");
                return;
            }
            B.state = L_OPENING;
            B.heard = now;
        } else if (now - B.since > CONNECT_US) {
            lost(now, "no connection");
        }
        return;
    }
    lobby_read(now);
    if (B.state == L_LISTED) tell(now);
    if (B.state < L_OPENING) return;
    if (B.out_len) {
        int k = sv_send(B.s, B.out, B.out_len);
        if (k < 0) {
            lost(now, "the connection to the lobby ended");
            return;
        }
        memmove(B.out, B.out + k, B.out_len - (size_t)k);
        B.out_len -= (size_t)k;
    }
    if (now - B.heard > OL_SILENCE_S * SEC) lost(now, "the lobby went silent");
}
