/* The lobby's wire, version 1: how a room lists itself, how a game reads the list, and how the lobby joins the two.
 *
 * Described in docs/lobby.md. The same file compiles into the lobby (lobby/), the room server (server/sv_lobby.c) and
 * the game (runtime/net/net_lobby.c, runtime/net/net_client.c). It is separate from the online wire (ow_wire.h): once
 * the lobby has joined a game to a room it only moves bytes, and the game and the room speak the online wire, sealed
 * end to end, through it.
 *
 * Every connection opens with OL_OPENING bytes: u32 magic, u8 version, u8 role, u16 zero. Then frames follow: u16
 * payload length, u8 type, payload. Numbers are little-endian, a text is a u8 length and its bytes.
 */
#ifndef OL_LOBBY_H
#define OL_LOBBY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OL_VERSION 1
#define OL_MAGIC 0x424C4B54u /* the bytes "TKLB" */
#define OL_PORT 27140        /* the lobby's default TCP port */
#define OL_OPENING 8
#define OL_HEADER 3
#define OL_PAYLOAD_MAX 512
#define OL_FRAME_MAX (OL_HEADER + OL_PAYLOAD_MAX)
#define OL_NAME_MAX 32       /* bytes of a room's name, the room server's own limit (OW_NICK_MAX) */
#define OL_ADDRESS_MAX 192   /* "<64 hex>@host:port" and its NUL fit */

/* The lobby a game or a room uses when its settings name none, as "host:port". A build for the public sets it here (or
 * with -DOL_DEFAULT_LOBBY='"play.example.org:27140"'); empty, the player has to enter one. */
#ifndef OL_DEFAULT_LOBBY
#define OL_DEFAULT_LOBBY ""
#endif

/* What a connection is for. */
enum {
    OL_ROLE_LIST = 1,   /* a game asks for the rooms */
    OL_ROLE_JOIN = 2,   /* a game wants to be joined to a room */
    OL_ROLE_ROOM = 3,   /* a room lists itself; the connection stays while it is listed */
    OL_ROLE_ANSWER = 4, /* a room answers a knock: this connection becomes one player's */
};

/* Frame types, with the payload of each. */
enum {
    OL_T_ROOM = 1,     /* lobby to list: an ol_room */
    OL_T_END = 2,      /* lobby to list: u16 number of rooms sent; the lobby then closes */
    OL_T_JOIN = 3,     /* join to lobby: 32 bytes, the room's key */
    OL_T_READY = 4,    /* lobby to join: joined; every byte after this frame is the room's */
    OL_T_NO = 5,       /* lobby to anyone: u8 OL_NO_*; the lobby then closes */
    OL_T_NONCE = 6,    /* lobby to room: 32 random bytes the registration signs */
    OL_T_REGISTER = 7, /* room to lobby: 64 bytes signature, then an ol_room */
    OL_T_LISTED = 8,   /* lobby to room: the room is in the list */
    OL_T_STATE = 9,    /* room to lobby: an ol_room, after every change and at least every OL_STATE_S */
    OL_T_OK = 10,      /* lobby to room: a state arrived */
    OL_T_KNOCK = 11,   /* lobby to room: 16 bytes ticket, 8 bytes guest tag */
    OL_T_ANSWER = 12,  /* answer to lobby: 16 bytes ticket; every byte after this frame is the player's */
};

/* Why the lobby says no. Numbers keep their meaning; new ones go at the end. */
enum {
    OL_NO_VERSION = 1,  /* another version of this wire */
    OL_NO_PROTOCOL = 2, /* a malformed or unexpected frame */
    OL_NO_GONE = 3,     /* the room is not listed (any more) */
    OL_NO_SILENT = 4,   /* the room did not answer the knock */
    OL_NO_FULL = 5,     /* the lobby has no place for another room or player */
    OL_NO_LIMIT = 6,    /* too much from this address */
    OL_NO_AUTH = 7,     /* the registration's signature did not check */
    OL_NO_NAME = 8,     /* the room's name is empty, malformed or blocked */
    OL_NO_BLOCKED = 9,  /* the lobby's operator blocked this room */
};

#define OL_STATE_S 10   /* a room says its state at least this often */
#define OL_SILENCE_S 30 /* either end gives up on the other after this long without a frame */

enum { OL_ROOM_LOCKED = 1 }; /* a new player needs the room's password or a claim code */

/* One room as the list shows it. */
typedef struct ol_room {
    uint8_t key[32];   /* the room server's Ed25519 identity: what a game expects to meet behind the lobby */
    uint16_t protocol; /* OW_VERSION of the room */
    uint8_t flags;     /* OL_ROOM_* */
    uint8_t players, max_players;
    char name[OL_NAME_MAX + 1];
} ol_room;

/* Writers return the number of bytes written; out holds OL_FRAME_MAX. */
size_t ol_opening(uint8_t out[OL_OPENING], int role);
size_t ol_frame(uint8_t *out, int type, const void *payload, size_t n);
size_t ol_room_frame(uint8_t *out, int type, const ol_room *r); /* OL_T_ROOM or OL_T_STATE */
size_t ol_register_frame(uint8_t *out, const ol_room *r, const uint8_t secret[64], const uint8_t nonce[32]);

/* Reads the opening: its role, or -OL_NO_VERSION or -OL_NO_PROTOCOL. */
int ol_opening_read(const uint8_t in[OL_OPENING]);
/* The frame at the start of in: returns its whole size with *type, *payload and *n set, 0 while it is not whole, -1
 * when it is over OL_PAYLOAD_MAX. */
int ol_frame_read(const uint8_t *in, size_t have, int *type, const uint8_t **payload, size_t *n);
/* Readers return 1, or 0 for a malformed payload or an unusable name. */
int ol_room_read(const uint8_t *p, size_t n, ol_room *r);
/* Also checks that the room holds the key it names: 1, 0 malformed, -1 a bad signature. */
int ol_register_read(const uint8_t *p, size_t n, const uint8_t nonce[32], ol_room *r);

/* A room's name: 1 to OL_NAME_MAX bytes of UTF-8 without control or invisible formatting characters, not only spaces. */
int ol_name_ok(const char *name, size_t n);
/* Makes any text into such a name, cut at a character; "TotK room" when nothing usable is left. */
void ol_name_clean(char out[OL_NAME_MAX + 1], const char *in);
/* What players read for an OL_NO_* reason. */
const char *ol_no_text(int why);

/* A listed room as an address net_connect takes: "<64 hex>@host:port". It names the room's key, so the game knows whom
 * it must meet and nobody, the lobby included, can pass another room off as it. ol_address_read: 1 when a is one, with
 * the key and the lobby's "host:port" taken from it. */
int ol_address(char *out, size_t cap, const uint8_t key[32], const char *lobby);
int ol_address_read(const char *a, uint8_t key[32], char *lobby, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
