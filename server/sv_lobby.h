/* The room's side of the public lobby (docs/lobby.md): with `public = true` the server keeps one connection to the
 * lobby, says there who it is and how many play, and opens one more for each player the lobby brings. Those arrive in
 * the room as connections like any other (sv_room_adopt), so nothing listens on the internet and no port is forwarded.
 */
#ifndef SV_LOBBY_H
#define SV_LOBBY_H

#include "sv.h"

/* One turn: connects, reads, answers knocks, reports the room's state. Never waits. */
void sv_lobby_poll(uint64_t now);
/* Lists the room or takes it off the list. lobby "": the one in the settings, or the build's own. Returns 0, or -1 when
 * no lobby is known. */
int sv_lobby_set(int on, const char *lobby);
/* A line for the console's `status`. */
void sv_lobby_status(char *out, size_t n);
void sv_lobby_stop(void);

#endif
