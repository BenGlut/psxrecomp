/* The loop-breaker stamp of one setup program.
 *
 * A project may hold several programs (one per disc), all in one folder. With a
 * single stamp, the Generate of the first made the second one warn that running
 * Generate "will very likely loop" before it had ever run. So each program has
 * its own stamp, named after its game.toml. The default "game.toml" keeps the
 * old name. */
#ifndef PSXRECOMP_LOOP_STAMP_H
#define PSXRECOMP_LOOP_STAMP_H

#include <stdio.h>
#include <string.h>

#define PSX_LOOP_STAMP_BASE ".psxrecomp_last_generate"

static inline void psx_loop_stamp_name(const char* game_toml_relpath,
                                       char* out, size_t cap) {
    char* p;
    if (!game_toml_relpath || !game_toml_relpath[0] ||
        strcmp(game_toml_relpath, "game.toml") == 0) {
        snprintf(out, cap, "%s", PSX_LOOP_STAMP_BASE);
        return;
    }
    snprintf(out, cap, "%s.%s", PSX_LOOP_STAMP_BASE, game_toml_relpath);
    /* One file in the project folder, also for a game.toml in a subfolder. */
    for (p = out; *p; p++)
        if (*p == '/' || *p == '\\' || *p == ':')
            *p = '_';
}

#endif /* PSXRECOMP_LOOP_STAMP_H */
