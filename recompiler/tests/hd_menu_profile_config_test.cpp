/* hd_menu_profile_config_test: game.toml [video] hd_menu_profile.
 *
 *   1. absent means no game's menu code runs;
 *   2. "none" and "micro-machines-v3" are the two values;
 *   3. anything else is an error, not a silent default. */
#include "config_loader.h"
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

int main() {
    const auto root = fs::temp_directory_path() /
        ("hd-menu-profile-config-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    const auto config = root / "game.toml";
    auto load = [&](const std::string& video) {
        {
            std::ofstream f(config);
            f << "[game]\nname=\"Test\"\nid=\"SLUS-TEST\"\nexe=\"stock.exe\"\n"
                 "load_address=\"0x80010000\"\nentry_pc=\"0x80010000\"\ntext_size=\"0x1000\"\n"
                 "stack_base=\"0x801ffff0\"\n[recompiler]\nseeds=\"seeds.txt\"\n"
              << video;
        }
        return PSXRecompV4::load_game_config(config);
    };

    check(load("").runtime.video_hd_menu_profile == 0, "absent: none");
    check(load("[video]\ninteger_scaling=true\n").runtime.video_hd_menu_profile == 0,
          "a [video] block without the key: none");
    check(load("[video]\nhd_menu_profile=\"none\"\n").runtime.video_hd_menu_profile == 0, "none");
    check(load("[video]\nhd_menu_profile=\"micro-machines-v3\"\n").runtime.video_hd_menu_profile == 1,
          "micro-machines-v3");
    bool refused = false;
    try { load("[video]\nhd_menu_profile=\"other\"\n"); }
    catch (const std::exception&) { refused = true; }
    check(refused, "an unknown profile is refused");

    fs::remove(config);
    fs::remove(root);
    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::puts("hd_menu_profile_config_test: ok");
    return 0;
}
