# The public lobby

`totk-lobby` is a small program that keeps a list of open rooms, so that players can find one in the game's Online tab
and join it without a code, an address or an open port on the host's side. It is separate from the room server
([server.md](server.md)): one lobby serves many rooms, and each room is a `totk-server` on its host's computer.

| Part | Where |
|---|---|
| The lobby | `lobby/lb_main.c` |
| Its wire | `online/proto/ol_lobby.h` and `.c`, described below |
| A room's side | `server/sv_lobby.c` |
| The game's side | `runtime/net/net_lobby.c` (list, Play now, hosting), `runtime/net/net_client.c` (joining) |
| Tests | `tests/net_lobby_check.py` |

## For players

F1, Online tab, "Public games":

- **Play now** joins the open room with the most players that still has a place.
- **Join** on a line of the list joins that room. A room marked "password" asks for it on the first visit.
- **Host a public game** starts a room on this computer, puts it on the list and makes you its host. It needs
  `totk-server` next to the game's program. The room ends a minute after you leave it.

Which lobby the game asks is `net_lobby` in `totk.ini`, or the one built into the game.

## For who hosts a room

Set `public = true` in `server-data/server.toml` (and `lobby`, when none is built in), or type `public on` in the
console. The room connects out to the lobby and stays on the list as long as it runs. Everyone who comes through the
lobby shows up as `guest-...` instead of an address: the tag is the same for one address in one room, so the limits
per address work, and it says nothing about who it is. Kicks, mutes and bans work as for any player; they go by the
player's key. A banned player can make a new key and come back: with a public room, set a password or `open = false`
when that becomes a problem.

A player from the list never becomes the host by being the first to join. Join your own room once by its address, or
set `host` in the settings.

## Running a lobby

It needs a machine with a public address, one open TCP port (27140) and no game files. It keeps nothing on disk. The
server download holds the program (`totk-lobby`, on Windows `totk-lobby.exe`): start it, and it listens. From the
source:

```bash
python3 tools/build_server.py
build/server/totk-lobby
```

| Option | Default | What |
|---|---|---|
| `--port N` | `27140` | TCP port |
| `--bind ADDR` | `0.0.0.0` | address to listen on; `::` for IPv4 and IPv6 |
| `--max-rooms N` | `200` | rooms listed at once (at most 1024) |
| `--max-players N` | `1000` | players joined to rooms at once (at most 3072) |
| `--rooms-per-address N` | `4` | rooms one address may list |
| `--players-per-address N` | `12` | connections one address may have open, its players and its rooms |
| `--blocklist FILE` | none | what to refuse; read again when the file changes |

All traffic of the players passes through the lobby's machine. Give it bandwidth accordingly.

The blocklist has one block per line; `#` starts a comment. A listed room that matches is taken off at once.

```
key 1a587f18e13e7c3593db695237ae79c39cfda233c8a0251b7d7c7b21db6b8221
name part of a room's name
address 203.0.113.7
```

Under systemd, with the program in `/opt/totk-lobby`:

```ini
[Unit]
Description=TotK Recomp Multiplayer public lobby
After=network-online.target
Wants=network-online.target

[Service]
ExecStart=/opt/totk-lobby/totk-lobby --bind :: --blocklist /etc/totk-lobby/blocklist.txt
DynamicUser=yes
LimitNOFILE=16384
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

To make it the lobby of a build, so that players and hosts set nothing, put its address into `OL_DEFAULT_LOBBY` in
`online/proto/ol_lobby.h` before building the game and the server.

## What it protects, and what it does not

- The game and the room speak the online wire through the lobby, encrypted from end to end
  ([online-wire.md](online-wire.md), section 6). The list names each room by its key and the game accepts only that
  key behind the lobby, so the lobby can neither read or change what passes nor put another room in its place.
- Players do not learn the host's address, the host does not learn the players'. The lobby's operator sees both.
- A room can only be listed by who holds its key. Names are checked for length, UTF-8 and invisible characters, but
  anyone can choose any name: a name says nothing about who runs a room.
- Connections, new connections per minute and rooms are limited per address (per /64 for IPv6), an opening has five
  seconds, and a side that does not read stops the other side instead of filling the lobby's memory.

## The wire, version 1

TCP. A connection starts with eight bytes: the magic `TKLB`, the version (1), the role, two zero bytes. Frames follow:
`u16` payload length (at most 512), `u8` type, payload. Numbers are little-endian.

A **room** on the wire is its key (32 bytes), `u16` protocol version of the online wire, `u8` flags (1: a new player
needs a password or code), `u8` players, `u8` places, `u8` length of the name and the name (1 to 32 bytes of UTF-8).

| Role | What happens |
|---|---|
| 1 list | The lobby sends a ROOM (1) per room and END (2) with their `u16` number, and closes. |
| 2 join | The game sends JOIN (3) with the room's key. The lobby answers READY (4); every byte after it is the room's. |
| 3 room | The lobby sends NONCE (6), 32 bytes. The room answers REGISTER (7): a signature and a room. The lobby says LISTED (8). From then on the room sends STATE (9), a room, after a change and at least every 10 s, answered by OK (10). |
| 4 answer | The room sends ANSWER (12) with a ticket; every byte after it is the player's. |

For each join the lobby sends the room a KNOCK (11): a random 16-byte ticket and an 8-byte tag of the player's
address. The room opens a new connection with role 4 and that ticket within 6 seconds, and the lobby joins the two.

The signature is Ed25519 by the room's key, over a fixed text, the nonce and the room as sent (`ol_register_frame`).

NO (5) carries one byte and ends the connection: 1 another version, 2 malformed, 3 the room is not listed, 4 the room
did not answer, 5 the lobby is full, 6 too much from this address, 7 bad signature, 8 unusable name, 9 blocked. Either
side gives up after 30 s without a frame on a room's connection. A reader passes over frame types it does not know in
the list.
