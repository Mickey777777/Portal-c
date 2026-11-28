/* main.c - command-line options and subsystem startup/shutdown. */
#include "lobby.h"
#include "menu.h"
#include "net.h"
#include "pool.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *argv0)
{
    printf("Portal-c %s - a first-person rift puzzle game played inside the terminal (also over SSH)\n\n"
           "usage: %s [options]\n"
           "  --ascii          ASCII-only glyphs\n"
           "  --no-mouse       disable mouse reporting (mouse look / click to fire)\n"
           "  --truecolor      force 24-bit colour   (default: from $COLORTERM)\n"
           "  --256            force 256-colour output\n"
           "  --name NAME      player name used for records and co-op\n"
           "  --host [PORT]    host a co-op game right away (first chamber, port 4620)\n"
           "  --chamber N      with --host: the chamber to start with\n"
           "  --join HOST[:PORT]  join a co-op game right away\n"
           "  --levels DIR     campaign level directory (default: <exe dir>/levels)\n"
           "  --play FILE      play a single .lvl file and exit\n"
           "  --replay FILE    watch a .rpl replay and exit\n"
           "  --unlock-all     unlock every campaign level\n"
           "  --help           this text\n\n"
           "data directory: ~/.portal-c  (records.dat, levels/, replays/)\n"
           "gamepad: /dev/input/js0 (override with PORTAL_C_JOYSTICK)\n",
           APP_VERSION, argv0);
}

int main(int argc, char **argv)
{
    bool unlock_all = false;
    const char *play_file = NULL, *replay_file = NULL, *join_addr = NULL;
    int host_port = 0, host_first = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--tty"))
            continue; /* from when there also was a window mode: accepted, means nothing now */
        else if (!strcmp(a, "--ascii"))
            g_ascii = true;
        else if (!strcmp(a, "--no-mouse"))
            g_mouse = false;
        else if (!strcmp(a, "--truecolor"))
            setenv("PORTAL_C_TRUECOLOR", "1", 1);
        else if (!strcmp(a, "--256"))
            setenv("PORTAL_C_256", "1", 1);
        else if (!strcmp(a, "--unlock-all"))
            unlock_all = true;
        else if (!strcmp(a, "--name") && i + 1 < argc)
            set_player_name(argv[++i]);
        else if (!strcmp(a, "--levels") && i + 1 < argc)
            set_levels_dir(argv[++i]);
        else if (!strcmp(a, "--play") && i + 1 < argc)
            play_file = argv[++i];
        else if (!strcmp(a, "--replay") && i + 1 < argc)
            replay_file = argv[++i];
        else if (!strcmp(a, "--host"))
            host_port = i + 1 < argc && atoi(argv[i + 1]) > 0 ? atoi(argv[++i]) : NET_DEFAULT_PORT;
        else if (!strcmp(a, "--chamber") && i + 1 < argc)
            host_first = atoi(argv[++i]) > 0 ? atoi(argv[i]) - 1 : 0;
        else if (!strcmp(a, "--join") && i + 1 < argc)
            join_addr = argv[++i];
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(a, "--version")) {
            printf("portal-c %s\n", APP_VERSION);
            return 0;
        } else {
            fprintf(stderr, "unknown option: %s (try --help)\n", a);
            return 2;
        }
    }
    data_dir();
    if (term_init() < 0)
        return 1;
    pool_init(0); /* renderer worker threads, one per spare CPU core */
    if (input_start() < 0) {
        term_restore();
        fprintf(stderr, "portal-c: cannot start the input thread\n");
        return 1;
    }
    if (play_file) {
        menu_play_file(play_file);
    } else if (replay_file) {
        menu_watch_replay(replay_file);
    } else if (host_port) {
        lobby_host(host_first, host_port);
    } else if (join_addr) {
        lobby_join(join_addr);
    } else {
        menu_run(unlock_all);
    }
    input_stop();
    term_restore();
    return 0;
}
