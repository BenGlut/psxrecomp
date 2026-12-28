// Two setup programs in one project folder must not share the loop-breaker stamp.
#include "../../host/psxrecomp_loop_stamp.h"

#include <cstdio>
#include <cstring>

static int failures = 0;

static void expect(const char* toml, const char* want) {
    char got[256];
    psx_loop_stamp_name(toml, got, sizeof(got));
    if (std::strcmp(got, want) != 0) {
        std::printf("FAIL %s: got %s, want %s\n", toml ? toml : "(null)", got, want);
        failures++;
    }
}

int main() {
    // One program: the name does not change.
    expect(nullptr, ".psxrecomp_last_generate");
    expect("", ".psxrecomp_last_generate");
    expect("game.toml", ".psxrecomp_last_generate");
    // A second program has its own.
    expect("Game_USA.game.toml", ".psxrecomp_last_generate.Game_USA.game.toml");
    expect("usa/game.toml", ".psxrecomp_last_generate.usa_game.toml");
    expect("usa\\game.toml", ".psxrecomp_last_generate.usa_game.toml");
    if (!failures) std::printf("ok: loop stamp per program\n");
    return failures ? 1 : 0;
}
