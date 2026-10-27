/*
 * main.c - the Hard Truck 2 host: the lifted king.exe on pcrecomp's win32hle.
 *
 *   ht2 [--game DIR] [-- game args...]
 *
 * DIR is the install (default: $HT2_GAME, else ./game). C: is its parent, so
 * the install is C:\<its name> (C:\HardTruck2 for the GOG install, and
 * C:\gamedata in the PortMaster port), and it is the current directory.
 *
 * The boot is permissive: an import nothing answers yet binds to a stub that
 * stops the run naming itself (win32hle README, "What a title still brings")
 * -- implement it in src/shims/, rerun, get the next one.
 */
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "win32hle.h"
#include "host.h"
#include "ht2_shims.h"
#include "profiler.h"

/* A build with -fprofile-generate (-DHT2_PGO, docs/STATUS.md "Performance")
 * writes its profile from exit(), and the game leaves through ExitProcess,
 * which ends with _exit: so dump it on the way out. */
#ifdef HT2_PGO
extern void __gcov_dump(void);
static void dump_profile(int code) { (void)code; __gcov_dump(); }
#endif

int main(int argc, char **argv) {
    const char *game = getenv("HT2_GAME");
#ifdef HT2_PGO
    hle_on_exit = dump_profile;
#endif
    int i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else { fprintf(stderr, "usage: %s [--game DIR] [-- game args...]\n", argv[0]); return 64; }
    }
    ht2_profiler_start();          /* HT2_PROFILE=FILE: before the chdir, so FILE is ours */
    char root[PATH_MAX];
    if (!realpath(game ? game : "game", root)) {
        fprintf(stderr, "[ht2] game directory %s not found (--game or $HT2_GAME)\n",
                game ? game : "game");
        return 66;
    }
    if (chdir(root) != 0) { perror(root); return 66; }

    char exe[PATH_MAX + 16];
    snprintf(exe, sizeof exe, "%s/king.exe", root);

    /* C:\ is the parent of the install, so the install is C:\<its name>. */
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", root);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) *slash = 0;
    hle_set_drive('C', parent);

    char cmdline[1024];
    int n = snprintf(cmdline, sizeof cmdline, "\"C:\\%s\\king.exe\"", strrchr(root, '/') + 1);
    for (; i < argc && n < (int)sizeof cmdline; i++)
        n += snprintf(cmdline + n, sizeof cmdline - n, " %s", argv[i]);
    hle_set_command_line(cmdline);
    hle_set_module_path(exe);

    win32hle_trace = getenv("HT2_TRACE") != NULL;   /* one line per import / COM method */
    ht2_shims_register();          /* first: name lookup is first-match, ours win */

    recomp_host_init();
    if (recomp_host_boot_permissive(exe) != 0) return 2;
    return (int)recomp_host_run();
}
