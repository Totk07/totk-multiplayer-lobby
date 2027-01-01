/* The lobby's wire: writing and reading its opening, frames and room entries (ol_lobby.h, docs/lobby.md). */
#include "ol_lobby.h"

#include <stdio.h>
#include <string.h>

#include "../third_party/monocypher/monocypher-ed25519.h"

static const char LABEL_ROOM[] = "TKLB1 room registers";

size_t ol_opening(uint8_t out[OL_OPENING], int role) {
    for (int i = 0; i < 4; i++) out[i] = (uint8_t)(OL_MAGIC >> (8 * i));
    out[4] = OL_VERSION;
    out[5] = (uint8_t)role;
    out[6] = out[7] = 0;
    return OL_OPENING;
}

int ol_opening_read(const uint8_t in[OL_OPENING]) {
    for (int i = 0; i < 4; i++)
        if (in[i] != (uint8_t)(OL_MAGIC >> (8 * i))) return -OL_NO_PROTOCOL;
    if (in[4] != OL_VERSION) return -OL_NO_VERSION;
    if (in[5] < OL_ROLE_LIST || in[5] > OL_ROLE_ANSWER || in[6] || in[7]) return -OL_NO_PROTOCOL;
    return in[5];
}

size_t ol_frame(uint8_t *out, int type, const void *payload, size_t n) {
    out[0] = (uint8_t)n;
    out[1] = (uint8_t)(n >> 8);
    out[2] = (uint8_t)type;
    if (n) memcpy(out + OL_HEADER, payload, n);
    return OL_HEADER + n;
}

int ol_frame_read(const uint8_t *in, size_t have, int *type, const uint8_t **payload, size_t *n) {
    if (have < OL_HEADER) return 0;
    size_t len = (size_t)in[0] | (size_t)in[1] << 8;
    if (len > OL_PAYLOAD_MAX) return -1;
    if (have < OL_HEADER + len) return 0;
    *type = in[2];
    *payload = in + OL_HEADER;
    *n = len;
    return (int)(OL_HEADER + len);
}

/* key, protocol, flags, players, max_players, name */
static size_t room_put(uint8_t *p, const ol_room *r) {
    size_t n = strlen(r->name);
    if (n > OL_NAME_MAX) n = OL_NAME_MAX;
    memcpy(p, r->key, 32);
    p[32] = (uint8_t)r->protocol;
    p[33] = (uint8_t)(r->protocol >> 8);
    p[34] = r->flags;
    p[35] = r->players;
    p[36] = r->max_players;
    p[37] = (uint8_t)n;
    memcpy(p + 38, r->name, n);
    return 38 + n;
}

int ol_room_read(const uint8_t *p, size_t n, ol_room *r) {
    memset(r, 0, sizeof *r);
    if (n < 38 || p[37] > OL_NAME_MAX || n != 38u + p[37]) return 0;
    memcpy(r->key, p, 32);
    r->protocol = (uint16_t)(p[32] | p[33] << 8);
    r->flags = p[34];
    r->players = p[35];
    r->max_players = p[36];
    if (!ol_name_ok((const char *)p + 38, p[37])) return 0;
    memcpy(r->name, p + 38, p[37]);
    return 1;
}

size_t ol_room_frame(uint8_t *out, int type, const ol_room *r) {
    uint8_t p[OL_PAYLOAD_MAX];
    return ol_frame(out, type, p, room_put(p, r));
}

/* What a registration signs: the label, the lobby's nonce and the entry, so it cannot be replayed on another
 * connection or reused for another entry. */
static size_t signed_bytes(uint8_t *out, const uint8_t nonce[32], const uint8_t *entry, size_t n) {
    size_t l = sizeof LABEL_ROOM - 1;
    memcpy(out, LABEL_ROOM, l);
    memcpy(out + l, nonce, 32);
    memcpy(out + l + 32, entry, n);
    return l + 32 + n;
}

size_t ol_register_frame(uint8_t *out, const ol_room *r, const uint8_t secret[64], const uint8_t nonce[32]) {
    uint8_t p[OL_PAYLOAD_MAX], msg[OL_PAYLOAD_MAX];
    size_t n = room_put(p + 64, r);
    crypto_ed25519_sign(p, secret, msg, signed_bytes(msg, nonce, p + 64, n));
    return ol_frame(out, OL_T_REGISTER, p, 64 + n);
}

int ol_register_read(const uint8_t *p, size_t n, const uint8_t nonce[32], ol_room *r) {
    uint8_t msg[OL_PAYLOAD_MAX];
    if (n < 64 || !ol_room_read(p + 64, n - 64, r)) return 0;
    return crypto_ed25519_check(p, r->key, msg, signed_bytes(msg, nonce, p + 64, n - 64)) ? -1 : 1;
}

/* ---- names ---- */

/* The character at s (n bytes left): its length, with its code point in *cp, or 0 when it is not UTF-8. */
static size_t utf8_at(const unsigned char *s, size_t n, uint32_t *cp) {
    static const uint32_t least[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    size_t k = s[0] < 0x80 ? 1 : (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!k || k > n) return 0;
    uint32_t c = k == 1 ? s[0] : s[0] & (0x7Fu >> k);
    for (size_t i = 1; i < k; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        c = c << 6 | (s[i] & 0x3F);
    }
    if (c < least[k] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return 0;
    *cp = c;
    return k;
}

/* Control characters, and the formatting ones that show nothing or turn the text around them. */
static int unseen(uint32_t c) {
    return c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0x61C || c == 0x180E || (c >= 0x200B && c <= 0x200F) ||
           (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF || (c >= 0xFFF0 && c <= 0xFFFB) ||
           (c >= 0xE0000 && c <= 0xE0FFF);
}

static int blank(uint32_t c) {
    return c == ' ' || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F ||
           c == 0x3000 || c == 0x3164 || c == 0x2800;
}

int ol_name_ok(const char *name, size_t n) {
    int seen = 0;
    if (!n || n > OL_NAME_MAX) return 0;
    for (size_t i = 0; i < n;) {
        uint32_t c;
        size_t k = utf8_at((const unsigned char *)name + i, n - i, &c);
        if (!k || unseen(c)) return 0;
        seen |= !blank(c);
        i += k;
    }
    return seen;
}

void ol_name_clean(char out[OL_NAME_MAX + 1], const char *in) {
    size_t n = strlen(in), w = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c;
        size_t k = utf8_at((const unsigned char *)in + i, n - i, &c);
        if (!k) {
            i++;
            continue;
        }
        if (w + k > OL_NAME_MAX) break;
        if (!unseen(c) && (w || !blank(c))) {
            memcpy(out + w, in + i, k);
            w += k;
        }
        i += k;
    }
    while (w && out[w - 1] == ' ') w--;
    out[w] = 0;
    if (!ol_name_ok(out, w)) snprintf(out, OL_NAME_MAX + 1, "TotK room");
}

const char *ol_no_text(int why) {
    switch (why) {
    case OL_NO_VERSION: return "The lobby speaks another version: update the game or the lobby.";
    case OL_NO_PROTOCOL: return "The lobby did not understand the request.";
    case OL_NO_GONE: return "That room has closed.";
    case OL_NO_SILENT: return "That room did not answer.";
    case OL_NO_FULL: return "The lobby is full right now: try again later.";
    case OL_NO_LIMIT: return "Too many requests from your address: wait a minute.";
    case OL_NO_AUTH: return "The lobby could not check the room's key.";
    case OL_NO_NAME: return "The lobby does not take this room name: choose another.";
    case OL_NO_BLOCKED: return "The lobby's operator blocked this room.";
    }
    return "The lobby refused.";
}

/* ---- addresses ---- */

int ol_address(char *out, size_t cap, const uint8_t key[32], const char *lobby) {
    if (cap < 66 || strlen(lobby) > cap - 66) return 0;
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", key[i]);
    snprintf(out + 64, cap - 64, "@%s", lobby);
    return 1;
}

static int hex_digit(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int ol_address_read(const char *a, uint8_t key[32], char *lobby, size_t cap) {
    while (*a == ' ') a++;
    for (int i = 0; i < 32; i++) {
        int h = hex_digit((unsigned char)a[2 * i]), l = h < 0 ? -1 : hex_digit((unsigned char)a[2 * i + 1]);
        if (h < 0 || l < 0) return 0;
        key[i] = (uint8_t)(h << 4 | l);
    }
    if (a[64] != '@' || !a[65] || strlen(a + 65) >= cap) return 0;
    snprintf(lobby, cap, "%s", a + 65);
    return 1;
}
