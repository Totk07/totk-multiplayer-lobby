/* The server's entry point: arguments, the data folder, then the poll loop with the host's console.
 *
 *   totk-server [--data DIR] [--port N] [--bind ADDR] [--public] [--lobby HOST:PORT] [--name NAME]
 *               [--max-players N] [--with-host]
 *
 * docs/server.md describes running it, its settings and its console. --with-host is for the game's own "Host a public
 * game" (runtime/net/net_lobby.c): the room then ends a minute after its host left, so closing the game closes it.
 */
#include "sv.h"
#include "sv_lobby.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include "../online/proto/ol_lobby.h"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void usage(void) {
    printf("usage: totk-server [--data DIR] [--port N] [--bind ADDR] [--public] [--lobby HOST:PORT] [--name NAME]\n"
           "                   [--max-players N] [--with-host]\n"
           "  --data DIR   the data folder: settings, key, accounts, bans, log (default: server-data)\n"
           "  --port N     listen on port N instead of the one in server.toml\n"
           "  --bind ADDR  listen on ADDR instead of the one in server.toml\n"
           "  --public     put the room on the public list: anyone can join without a code\n"
           "  --lobby HOST:PORT, --name NAME, --max-players N   instead of those in server.toml\n"
           "  --with-host  end a minute after the host left the room\n");
}

int main(int argc, char **argv) {
    const char *dir = "server-data", *bind_addr = NULL;
    const char *lobby = NULL, *name = NULL;
    long port = -1, max_players = 0;
    int listed = 0, with_host = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--data") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = strtol(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--bind") && i + 1 < argc) bind_addr = argv[++i];
        else if (!strcmp(argv[i], "--lobby") && i + 1 < argc) lobby = argv[++i];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--max-players") && i + 1 < argc) max_players = strtol(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--public")) listed = 1;
        else if (!strcmp(argv[i], "--with-host")) with_host = 1;
        else {
            usage();
            return strcmp(argv[i], "--help") && strcmp(argv[i], "-h") ? 2 : 0;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 4096);
    if (sv_net_init()) {
        fprintf(stderr, "cannot start networking\n");
        return 1;
    }
    if (sv_mkdir(dir)) {
        fprintf(stderr, "cannot make the data folder %s\n", dir);
        return 1;
    }
    sv_config cfg;
    sv_config_defaults(&cfg);
    char path[600];
    snprintf(path, sizeof path, "%s/server.toml", dir);
    if (sv_config_load(&cfg, path)) return 1;
    if (port >= 0) {
        if (port < 1 || port > 65535) {
            fprintf(stderr, "--port takes 1 to 65535\n");
            return 2;
        }
        cfg.port = (uint16_t)port;
    }
    if (bind_addr) snprintf(cfg.bind, sizeof cfg.bind, "%s", bind_addr);
    if (listed) cfg.listed = 1;
    if (lobby) snprintf(cfg.lobby, sizeof cfg.lobby, "%s", lobby);
    if (name) ol_name_clean(cfg.name, name);
    if (max_players) {
        if (max_players < 1 || max_players > OW_PLAYERS_MAX) {
            fprintf(stderr, "--max-players takes 1 to %d\n", OW_PLAYERS_MAX);
            return 2;
        }
        cfg.max_players = (int)max_players;
    }
    if (sv_store_open(dir, &cfg)) return 1;
    if (sv_room_start(&cfg)) return 1;

    char key[65];
    sv_hex(key, g_store.identity.pub, 32);
    sv_log("%s", SV_BUILD);
    sv_log("\"%s\" listening on %s port %u (TCP), protocol %d, up to %d players", cfg.name, cfg.bind, cfg.port,
           OW_VERSION, cfg.max_players);
    sv_log("server key %s", key);
    sv_log("data folder %s; type help for the console's commands", dir);

    if (cfg.listed && sv_lobby_set(1, cfg.lobby))
        sv_log("public = true, but no lobby is known: set lobby = \"host:port\" in server.toml");

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    sv_lines_start();
    char line[2048];
    uint64_t host_seen = sv_now_us();
    while (!g_stop) {
        uint64_t now = sv_now_us();
        sv_lobby_poll(now);
        sv_room_poll(20);
        if (sv_room_has_host()) host_seen = now;
        if (with_host && now - host_seen > 60 * 1000000ull) {
            sv_log("the host left a minute ago: the room ends");
            break;
        }
        int r;
        while (!g_stop && (r = sv_lines_get(line, sizeof line)) == 1)
            if (sv_console(line)) g_stop = 1;
    }
    sv_log("stopping");
    sv_lobby_stop();
    sv_room_stop();
    sv_store_close();
    /* The console thread may still be inside fgets on stdin, holding its lock; exit() would wait for that lock to
     * flush the streams (glibc does), so leave without it. Everything worth keeping is already written. */
    fflush(stdout);
    _Exit(0);
}
