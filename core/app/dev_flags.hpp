// [dev panel] Global tester flags (key `5`). One instance per process.
//
// These are NOT gameplay state: they are forced outcomes the tester toggles
// from the cheat panel (`dev_panel_*` in screens.cpp). The fight reads them at
// the shock decision so "100% shock" is testable without editing data.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>

namespace sf2::app {

struct DevFlags {
    bool shock_player = false;   // every enemy hit shocks the PLAYER
    bool shock_enemy = false;    // every player hit shocks the ENEMY
    bool immortal_player = false;  // the player takes no HP damage
    bool one_hit_enemy = false;    // every player hit kills the enemy
    // [dev] cheat-panel row "Открыть весь магазин": `shop_visible_items` must
    // list EVERY catalogue row - including the `ShopHide`/`Hidden` base items
    // and the pack-locked rows - and the shop withholds nothing. Normal play
    // never reads it (false by default), so the shop stays JS-exact.
    bool unlock_shop = false;
};

// [dev] The shop-unlock override survives a restart, because the player uses the
// cheat once and expects the shop to stay open. It is deliberately NOT a save
// field (that would invent XML the original never writes): one line in a
// sidecar file next to the save, read at boot by `dev_flags()`. The file does
// not exist by default, so normal runs and the gates are unaffected - delete it
// to switch the override off.
inline const char* dev_flags_path() { return "reference/saves/dev_flags.txt"; }

inline DevFlags& dev_flags();

inline void dev_flags_save() {
    std::FILE* f = std::fopen(dev_flags_path(), "wb");
    if (f == nullptr) return;
    const DevFlags& d = dev_flags();
    std::fprintf(f, "unlock_shop=%d\n", d.unlock_shop ? 1 : 0);
    std::fclose(f);
}

inline DevFlags& dev_flags() {
    static DevFlags f = []() {
        DevFlags d;
        std::FILE* fp = std::fopen(dev_flags_path(), "rb");
        if (fp == nullptr) return d;
        char buf[128] = {0};
        const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
        std::fclose(fp);
        buf[n] = '\0';
        const std::string s(buf);
        const std::size_t p = s.find("unlock_shop=");
        if (p != std::string::npos) {
            d.unlock_shop = std::atoi(s.c_str() + p + 12) != 0;
        }
        return d;
    }();
    return f;
}

}  // namespace sf2::app
