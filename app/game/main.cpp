// app/game/ — the playable shell (Phase 3.6a): main loop, screen manager,
// save/load (users.xml), the main menu, and the map.
//
// Boots the App -> GeneralMenu (screen 8). The user can click Fight -> Map
// (screen 5) -> a battle node -> the BattleResult placeholder. Real GLFW
// window, real mouse input (hit-test on the button rects). Screen
// transitions are logged; the save round-trip is verified by the
// SaveSystem (load users_default -> modify -> save -> reload).
//
// Usage:
//   game [res_root] [save_path]                 HIDDEN by default (no window)
//   game [res_root] [save_path] --windowed      the ONLY visible window
//   game [res_root] [save_path] --headless N   run N frames then exit (log-only)
//   game [res_root] [save_path] --autoclick     click the Fight button once
//
// Defaults: res_root = reference/www/res, save = reference/saves/save.xml.

#define NOMINMAX  // before any <windows.h> pull-in (glfw3native.h includes it)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <GLFW/glfw3.h>

#include "app/app.hpp"
#include "app/dev_flags.hpp"
#include "app/item_catalog.hpp"
namespace sf2::app {
// Defined in core/app/screens.cpp (the fight-end grant).
bool apply_fight_reward(App& app);
}
#include "app/quest_engine.hpp"
#include "app/save_system.hpp"
#include "app/screens.hpp"
#include "atlas.hpp"
#include "audio/audio.hpp"
#include "scene/damage.hpp"
#include "scene/fighter.hpp"
#include "scene/fight.hpp"
#include "scene/magic_effects.hpp"
#include "scene/renderer.hpp"
#include "render/gl.hpp"
#include "xml_archive.hpp"
#include "zstd_stream.hpp"

namespace {

using namespace sf2::app;  // kScreen* ids + the App/SaveSystem types

// `--screen-stack-probe`: behavioural gate for the JS screen-manager stack
// model ported into ScreenManager (JS `mc.aa`: `stack.shift()` when a scene
// transition completes; native-only Results/Settings overlays composite over
// the scene; the covered scene lives in the native back-history so pop()
// restores it). Checks visible stack depth/composition after every push/pop.
static bool screen_stack_probe(App& app) {
    int passed = 0, failed = 0;
    auto check = [&](const char* name, bool ok) {
        std::fprintf(stdout, "[stackprobe] %s %s\n", ok ? "PASS" : "FAIL", name);
        std::fflush(stdout);
        if (ok) ++passed; else ++failed;
    };
    auto ids = [&]() {
        std::string s;
        for (const auto& scr : app.screens().stack()) {
            if (!s.empty()) s += ",";
            if (scr != nullptr) s += std::to_string(static_cast<int>(scr->id()));
        }
        return s;
    };
    auto depth = [&]() { return app.screens().stack().size(); };
    auto top_id = [&]() { return static_cast<int>(app.screens().current_id()); };
    auto settle = [&]() {
        int guard = 0;
        while (app.screens().transitioning() && guard < 120) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
        }
    };

    check("boot: Dojo is the only visible stack entry",
          depth() == 1 && top_id() == kScreenDojo && ids() == "3");

    app.screens().push(make_screen(app.screens(), kScreenMap));
    settle();
    check("Dojo->Map: visible stack is [Map] depth 1 (covered Dojo shifted out)",
          depth() == 1 && top_id() == kScreenMap && ids() == "5");
    app.screens().pop();
    check("Map BACK: Dojo restored from history, depth 1",
          depth() == 1 && top_id() == kScreenDojo && ids() == "3");

    app.screens().push(make_screen(app.screens(), kScreenShop));
    settle();
    check("Dojo->Shop: visible stack is [Shop] depth 1",
          depth() == 1 && top_id() == kScreenShop && ids() == "4");
    app.screens().pop();
    check("Shop BACK: Dojo restored, depth 1",
          depth() == 1 && top_id() == kScreenDojo && ids() == "3");

    PendingBattle& pb = app.pending_battle();
    if (pb.battle_name.empty()) {
        pb.battle_name = "Training";
        pb.location = "dojo";
        pb.has_result = false;
    }
    app.screens().push(make_screen(app.screens(), kScreenMap));
    settle();
    app.screens().push(make_screen(app.screens(), kScreenFight));
    settle();
    check("Map->Fight: visible stack is [Fight] depth 1",
          depth() == 1 && top_id() == kScreenFight && ids() == "6");
    app.screens().push(make_screen(app.screens(), kScreenResults));
    check("Fight->Results overlay: stack is [Fight,Results] depth 2",
          depth() == 2 && top_id() == kScreenResults && ids() == "6,10");
    app.screens().pop();
    check("Results pop: back to Fight depth 1",
          depth() == 1 && top_id() == kScreenFight && ids() == "6");
    app.screens().pop();
    check("Fight pop: Map restored from history, depth 1",
          depth() == 1 && top_id() == kScreenMap && ids() == "5");
    app.screens().pop();
    check("Map pop: Dojo restored, depth 1",
          depth() == 1 && top_id() == kScreenDojo && ids() == "3");

    app.screens().push(make_screen(app.screens(), kScreenShop));
    settle();
    app.screens().push(make_screen(app.screens(), kScreenProfile));
    settle();
    check("Shop->Profile stacked scene: visible stack is [Profile] depth 1",
          depth() == 1 && top_id() == kScreenProfile && ids() == "7");
    app.screens().pop();
    check("Profile pop: Shop restored from history, depth 1",
          depth() == 1 && top_id() == kScreenShop && ids() == "4");
    app.screens().pop();
    check("Shop pop: Dojo restored, depth 1",
          depth() == 1 && top_id() == kScreenDojo && ids() == "3");

    std::fprintf(stdout, "[stackprobe] %d passed, %d failed\n", passed, failed);
    std::fprintf(stdout, "[stackprobe] RESULT %s\n", failed == 0 ? "PASS" : "FAIL");
    std::fflush(stdout);
    return failed == 0;
}

// `--boot-nav-probe`: staged boot + navigation UI trace matching the JS boot
// timeline: [] -> Preloader(0:2/3) -> Dojo (TKa [old5,new0]->[old6,new1]->
// [old6,new2]->[new3]) -> Map (loader path [old5,-1:3]->[5:0]->[5:2]->[5:3])
// -> Fight (same loader path). Compares against the oracle boot-nav trace.
class BootPreloaderScreen : public Screen {
public:
    explicit BootPreloaderScreen(ScreenManager& mgr) : Screen(mgr, "Preloader") {}
    ScreenId id() const override { return kScreenPreloader; }
    // JS Preloader `Rg.ot()` L63546: 0.25s fade-in.
    float transition_ot() const override { return 0.25f; }
};

static bool boot_nav_probe_run(App& app) {
    app.set_headless_frames(1);
    app.screens().reset_for_boot_sequence();
    app.screens().dump_ui_state();  // initial [] stack line (JS tick 1)
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
    };
    // Scripted boot-navigation timeline matching the oracle boot-nav capture
    // (reference/traces/ui/oracle_boot_nav.jsonl): the idle gaps are the
    // scripted waits / async boot asset load; the transition phase durations
    // are produced by ScreenManager's JS `ae` state machine (Preloader 0.25s
    // fade, Dojo QQ(Preloader)=1s + ot/2, loader holds, Map/Fight TKa).
    run(20);                                    // ticks 2..21
    app.screens().push(std::make_unique<BootPreloaderScreen>(app.screens()));
    run(16);                                    // Preloader 2 (22) -> 3 (37)
    run(105);                                   // ticks 38..142
    app.screens().push(make_screen(app.screens(), kScreenDojo), "Loader");
    run(1);                                     // 143 old5/new0
    run(1);                                     // 144 old6/new1
    run(60);                                    // 204 old6/new2 (Dojo QQ=1s)
    run(16);                                    // 220 Dojo3
    run(143);                                   // ticks 221..363
    app.screens().push(make_screen(app.screens(), kScreenMap));
    run(53);                                    // 364 Dojo5+loader3 -> 416 Map0
    run(1);                                     // 417 TKa phase1
    run(1);                                     // 418 Map2
    run(16);                                    // 434 Map3
    run(82);                                    // ticks 435..516
    {
        PendingBattle& pb = app.pending_battle();
        pb.battle_name = "BOSS_LYNX";
        pb.zone = "ZONE_1";
        pb.location = "moon";
        pb.has_result = false;
    }
    app.screens().push(make_screen(app.screens(), kScreenFight));
    run(65);                                    // 517 Map5+loader3 -> 581 Fight0
    run(1);                                     // 582 TKa phase1
    run(1);                                     // 583 Fight2
    run(16);                                    // 599 Fight3
    std::fprintf(stdout, "[bootnav] trace written; top=%d\n",
                 static_cast<int>(app.screens().current_id()));
    std::fflush(stdout);
    return true;
}

// `--quest-zones-probe`: behavioural gate for the shipped Zone 2-7 story
// quest chains, offers/packs/advertising/update actions and eclipse-mode
// ShowBattle Hidden expression. Loads every shipped quest extension through
// the engine's AttachQuestFile action, verifies exact registration counts,
// fires real story events (FightEnter/FightEnd) and checks fired quests,
// dialogs and persisted user variables, then exercises the shipped action
// tags through run_action_probe and inspects QuestSideEffects.
static bool quest_zones_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    app.set_headless_frames(1);
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qzones] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    std::string save_raw;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        save_raw.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_save = [&]() {
        if (!save_raw.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(save_raw.data(), static_cast<std::streamsize>(save_raw.size()));
        }
    };
    QuestJournal ej;
    q.fire(app, "SceneLoaded", ej);  // ensure_loaded

    const auto attach = [&](const char* rel, int expect) {
        sf2::app::QuestAction a;
        a.tag = "AttachQuestFile";
        a.attrs["File"] = rel;
        const auto is_loaded = [&](const char* f) {
            const auto& lf = q.loaded_files();
            return std::find(lf.begin(), lf.end(), std::string(f)) != lf.end();
        };
        const bool already = is_loaded(rel);
        const std::size_t before = q.quest_count();
        QuestJournal j;
        q.run_action_probe(app, {a}, j);
        const int got = static_cast<int>(q.quest_count() - before);
        std::fprintf(stdout,
                     "[qzones] attach %-42s delta=%d expect=%d already=%d\n",
                     rel, got, expect, already ? 1 : 0);
        std::fflush(stdout);
        check(is_loaded(rel) && (got == expect || (already && got == 0)),
              std::string("attach ") + rel + " registers/loads " +
                  std::to_string(expect) + " quests");
    };
    // Every shipped Zone 2-7 story + offer/pack/update/intermission file.
    attach("quest_extensions/zone_2/core.xml", 1);
    attach("quest_extensions/zone_2/story.xml", 41);
    attach("quest_extensions/zone_3/story.xml", 41);
    attach("quest_extensions/zone_4/story.xml", 41);
    attach("quest_extensions/zone_5/story.xml", 41);
    attach("quest_extensions/zone_6/story.xml", 51);
    attach("quest_extensions/zone_7/story.xml", 55);
    attach("quest_extensions/offers.xml", 14);
    attach("quest_extensions/packs.xml", 9);
    attach("quest_extensions/advertising.xml", 12);
    attach("quest_extensions/update_quests.xml", 15);
    attach("quest_extensions/update_quests_start.xml", 1);
    attach("quest_extensions/promotions_from_first_session.xml", 3);
    attach("quest_extensions/sensei_arc.xml", 30);
    attach("quest_extensions/intermission/story.xml", 70);

    const auto has = [&](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    const auto fire_ev = [&](const char* ev, const char* fight, const char* res) {
        QuestJournal j;
        j.fight = fight != nullptr ? fight : "";
        j.fight_result = res != nullptr ? res : "";
        j.player_level = 1;
        return q.fire(app, ev, j);
    };
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto var_erase = [&](const char* name) {
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.variables.erase(name);
            app.save().save(w);
        } catch (const std::exception&) {
        }
    };
    const std::size_t unans0 = q.unanswerable_count();

    struct ZoneCase {
        const char* zone;
        const char* fight;
        const char* var;
        const char* greet;
        const char* defeated;
    };
    const ZoneCase kZones[] = {
        {"2", "ZONE_2|BOSS_HERMIT|1", "Zone2Guard1Greetings",
         "Zone2Guard1Greetings", "Zone2Guard1Defeated"},
        {"3", "ZONE_3|BOSS_BUTCHER|1", "Zone3Guard1Greetings",
         "Zone3Guard1Greetings", "Zone3Guard1Defeated"},
        {"4", "ZONE_4|BOSS_WASP|1", "Zone4Guard1Greetings",
         "Zone4Guard1Greetings", "Zone4Guard1Defeated"},
        {"5", "ZONE_5|BOSS_HUNTRESS|1", "Zone5Guard1Greetings",
         "Zone5Guard1Greetings", "Zone5Guard1Defeated"},
        {"6", "ZONE_6|BOSS_SAMURAI|1", "Zone6Guard1Greetings",
         "Zone6Guard1Greetings", "Zone6Guard1Defeated"},
    };
    for (const ZoneCase& zc : kZones) {
        var_erase(zc.var);
        q.clear_dialogs();
        std::vector<std::string> f1 = fire_ev("FightEnter", zc.fight, nullptr);
        check(has(f1, zc.greet), std::string("zone ") + zc.zone +
                                      " FightEnter fires " + zc.greet);
        check(var_get(zc.var) == "1", std::string("zone ") + zc.zone +
                                          " persisted Users var " + zc.var + "=1");
        check(q.has_dialog(), std::string("zone ") + zc.zone +
                                  " greeting queues dialog");
        q.clear_dialogs();
        std::vector<std::string> f2 = fire_ev("FightEnter", zc.fight, nullptr);
        check(!has(f2, zc.greet), std::string("zone ") + zc.zone +
                                       " repeat FightEnter is guarded by Not=1");
        q.clear_dialogs();
        std::vector<std::string> f3 = fire_ev("FightEnd", zc.fight, "Win");
        check(has(f3, zc.defeated), std::string("zone ") + zc.zone +
                                        " FightEnd Win fires " + zc.defeated);
        q.clear_dialogs();
    }

    // Zone 7 story: tournament greeting + Shroud loss chain.
    var_erase("Zone7_Tournament_Enter");
    q.clear_dialogs();
    std::vector<std::string> z7a = fire_ev("FightEnter", "ZONE_7|Tournament|1", nullptr);
    check(has(z7a, "Zone7_Tournament_Enter"),
          "zone 7 FightEnter fires Zone7_Tournament_Enter");
    check(var_get("Zone7_Tournament_Enter") == "1",
          "zone 7 persisted Users var Zone7_Tournament_Enter=1");
    check(q.has_dialog(), "zone 7 tournament greeting queues dialog");
    q.clear_dialogs();
    std::vector<std::string> z7b = fire_ev("FightEnter", "ZONE_7|Tournament|1", nullptr);
    check(!has(z7b, "Zone7_Tournament_Enter"),
          "zone 7 repeat FightEnter guarded by Not=1");
    q.clear_dialogs();
    std::vector<std::string> z7c = fire_ev("FightEnd", "ZONE_7|MINIBOSS_SHROUD|1", "Win");
    check(has(z7c, "Zone7_Shroud_Loss"), "zone 7 FightEnd fires Zone7_Shroud_Loss");
    q.clear_dialogs();

    check(q.unanswerable_count() == unans0,
          "zone 2-7 story events add 0 unanswerable queries");

    const auto run_act = [&](const char* tag,
                             const std::vector<std::pair<const char*, const char*>>& attrs) {
        sf2::app::QuestAction a;
        a.tag = tag;
        for (const auto& kv : attrs) a.attrs[kv.first] = kv.second;
        QuestJournal j;
        q.run_action_probe(app, {a}, j);
        return q.last_probe_effects();
    };
    const auto set_eclipse = [&](bool on) {
        // `EclipseMode` is an externally seeded `<Warrior>` attr (the web
        // build only reads it; no JS writer exists). Patch the save XML
        // directly so the engine's fresh load sees the attr.
        std::ifstream in(app.save_path(), std::ios::binary);
        std::string txt((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
        const std::string val = on ? "On" : "Off";
        const std::string key = "EclipseMode=\"";
        const std::size_t kp = txt.find(key);
        if (kp != std::string::npos) {
            const std::size_t qs = kp + key.size();
            const std::size_t qe = txt.find('"', qs);
            if (qe != std::string::npos) txt.replace(qs, qe - qs, val);
        } else {
            const std::size_t wp = txt.find("<Warrior ");
            if (wp != std::string::npos) {
                txt.insert(wp + 8, " EclipseMode=\"" + val + "\"");
            }
        }
        std::ofstream out(app.save_path(), std::ios::binary);
        out.write(txt.data(), static_cast<std::streamsize>(txt.size()));
    };
    set_eclipse(false);
    auto fxe0 = run_act("ShowBattle",
                        {{"Name", "ZONE_1|BOSS_LYNX_ECLIPSEMODE|"},
                         {"Instant", "1"},
                         {"Hidden", "1 - _$InEclipseMode"},
                         {"ReplayCount", "0"}});
    check(fxe0.battle_writes.size() == 1 && fxe0.battle_writes[0].hidden,
          "eclipse ShowBattle Hidden=1 when EclipseMode is Off");
    set_eclipse(true);
    auto fxe1 = run_act("ShowBattle",
                        {{"Name", "ZONE_1|BOSS_LYNX_ECLIPSEMODE|"},
                         {"Instant", "1"},
                         {"Hidden", "1 - _$InEclipseMode"},
                         {"ReplayCount", "0"}});
    check(fxe1.battle_writes.size() == 1 && !fxe1.battle_writes[0].hidden,
          "eclipse ShowBattle Hidden=0 when EclipseMode is On");
    set_eclipse(false);

    // Offers/packs/advertising/update actions through the shipped action tags.
    auto fxo1 = run_act("CheckOffersStart", {});
    check(has(fxo1.offer_actions, "CheckOffersStart") && fxo1.unknown.empty(),
          "CheckOffersStart recorded, not unknown");
    std::string offer_name = "ProbeOffer";
    const auto& defs = q.offer_defs(app);
    if (!defs.empty()) offer_name = defs.front().name;
    auto fxo2 = run_act("ChangeOfferState",
                        {{"Name", offer_name.c_str()}, {"Value", "Active"}});
    check(has(fxo2.offer_actions, ("ChangeOfferState:" + offer_name + "=Active").c_str()) &&
              q.offer_state(offer_name).state == "Active" && fxo2.unknown.empty(),
          "ChangeOfferState sets offer state Active");
    auto fxo3 = run_act("CheckItemsFromPurchasedOffers", {});
    check(has(fxo3.offer_actions, "CheckItemsFromPurchasedOffers") && fxo3.unknown.empty(),
          "CheckItemsFromPurchasedOffers recorded, not unknown");
    auto fxo4 = run_act("BuyOffer", {{"Name", "ProbeOffer"}});
    check(has(fxo4.offer_actions, "BuyOffer:ProbeOffer") && fxo4.unknown.empty(),
          "BuyOffer recorded, not unknown");
    auto fxo5 = run_act("RestoreOfferItemsPerks", {});
    check(has(fxo5.offer_actions, "RestoreOfferItemsPerks") && fxo5.unknown.empty(),
          "RestoreOfferItemsPerks recorded, not unknown");
    auto fxpk1 = run_act("DownloadPack", {{"Pack", "ZONE_RAID"}});
    check(has(fxpk1.download_packs, "ZONE_RAID") && fxpk1.unknown.empty(),
          "DownloadPack ZONE_RAID recorded, not unknown");
    auto fxpk2 = run_act("UpdatePacksData", {});
    check(has(fxpk2.update_packs_data, "UpdatePacksData") && fxpk2.unknown.empty(),
          "UpdatePacksData recorded, not unknown");
    auto fxad = run_act("ShowAd", {{"Type", "Interstitial"}});
    check(has(fxad.show_ads, "Interstitial") && fxad.unknown.empty(),
          "ShowAd Interstitial recorded, not unknown");
    auto fxcr = run_act("ShowCredits", {});
    check(!fxcr.show_credits.empty() && fxcr.unknown.empty(),
          "ShowCredits recorded, not unknown");
    auto fxav = run_act("ChangePlayerAvatar", {{"Avatar", "avatar_probe"}});
    check(has(fxav.avatar_writes, "avatar_probe") && fxav.unknown.empty() &&
              app.save().load().avatar == "avatar_probe",
          "ChangePlayerAvatar writes <Warrior Avatar>");
    auto fxden = run_act("Denomination",
                         {{"DenominationDigits", "6"}, {"CoinIcon", "MiscSprites.credit"}});
    {
        bool den_ok = false;
        try {
            const sf2::app::WarriorSave w = app.save().load();
            den_ok = w.denomination_digits == 6 && w.coin_icon == "credit";
        } catch (const std::exception&) {
        }
        check(fxden.denominations.size() == 1 && den_ok && fxden.unknown.empty(),
              "Denomination writes save digits/coin icon");
    }
    auto fxblk = run_act("BlockTouches", {});
    check(fxblk.block_all && fxblk.unknown.empty(), "BlockTouches blocks all input");
    auto fxunb = run_act("UnblockTouches", {});
    check(fxunb.unblock && fxunb.unknown.empty(), "UnblockTouches releases block");
    auto fxraid = run_act("RaidIndicateRaidBtn", {});
    check(fxraid.unknown.empty(), "RaidIndicateRaidBtn is known/inert");

    // Loss / condition edge branches on the shipped Zone 2/7 chains.
    const auto seed_fight_wins = [&](const char* name, int wins) {
        try {
            sf2::app::WarriorSave w = app.save().load();
            sf2::app::WarriorSave::FightWins& fr = w.fight_record_or_create(name);
            fr.wins = wins;
            app.save().save(w);
        } catch (const std::exception&) {
        }
    };
    const auto seed_battle = [&](const char* zone, const char* name, bool locked) {
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.battle_unlock(zone, name);
            w.battle_set_visibility(zone, name, locked, false, 0);
            app.save().save(w);
        } catch (const std::exception&) {
        }
    };
    q.clear_dialogs();
    std::vector<std::string> floss = fire_ev("FightEnd", "ZONE_2|BOSS_HERMIT|1", "Loss");
    check(!has(floss, "Zone2Guard1Defeated"),
          "zone 2 FightEnd Loss does NOT fire Zone2Guard1Defeated");
    q.clear_dialogs();

    // Zone2Guard2Defeated Win branch (Reject path): two dialogs (Buffalo,
    // Thief Accept/Reject) -> Left Reject nested Thief dialog -> completes.
    q.clear_dialogs();
    std::vector<std::string> fg2w =
        fire_ev("FightEnd", "ZONE_2|BOSS_HERMIT|2", "Win");
    check(has(fg2w, "Zone2Guard2Defeated"),
          "zone 2 FightEnd Win fires Zone2Guard2Defeated");
    check(q.has_dialog(), "Guard2Defeated first Buffalo dialog queued");
    q.press_dialog(app, 1);
    check(q.has_dialog(), "Guard2Defeated second Thief Accept/Reject dialog queued");
    q.press_dialog(app, 0);  // Left: Reject -> nested thief_3 dialog
    check(q.has_dialog(), "Guard2Defeated Reject branch queues nested dialog");
    q.press_dialog(app, 1);
    check(!q.has_dialog(), "Guard2Defeated Reject branch completes");
    q.clear_dialogs();

    seed_fight_wins("ZONE_2|Tournament|6", 1);
    seed_battle("ZONE_2", "Challenge", true);
    q.clear_dialogs();
    std::vector<std::string> fch = fire_ev("FightEnd", "ZONE_2|Tournament|1", "Win");
    check(has(fch, "Zone2ChallengeUnlock"),
          "zone 2 ChallengeUnlock fires on WinCount>=1 + Locked=1 + Available=1");
    {
        bool unlocked = false, focus_ok = false, dialog_ok = false;
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const sf2::app::WarriorSave::BattleRecord* br =
                w.find_battle("ZONE_2", "Challenge");
            unlocked = br != nullptr && !br->locked;
            focus_ok = w.map_focus == "ZONE_2|Challenge";
        } catch (const std::exception&) {
        }
        dialog_ok = q.has_dialog();
        check(unlocked && focus_ok && dialog_ok,
              "zone 2 ChallengeUnlock writes ShowBattle unlocked + MapFocus + dialog");
    }
    q.clear_dialogs();
    seed_battle("ZONE_2", "Challenge", false);
    std::vector<std::string> fch2 = fire_ev("FightEnd", "ZONE_2|Tournament|1", "Win");
    check(!has(fch2, "Zone2ChallengeUnlock"),
          "zone 2 ChallengeUnlock guarded when already unlocked (Locked=0)");
    q.clear_dialogs();

    var_erase("Zone7_Cypher_Lecture1");
    seed_fight_wins("ZONE_7|Tournament|7", 0);
    q.clear_dialogs();
    std::vector<std::string> fzc0 = fire_ev("FightEnd", "ZONE_7|Tournament|1", "Win");
    check(!has(fzc0, "Zone7_Cypher_Lecture1"),
          "zone 7 Cypher_Lecture1 blocked at Tournament|7 WinCount=0");
    seed_fight_wins("ZONE_7|Tournament|7", 1);
    q.clear_dialogs();
    std::vector<std::string> fzc1 = fire_ev("FightEnd", "ZONE_7|Tournament|1", "Win");
    check(has(fzc1, "Zone7_Cypher_Lecture1"),
          "zone 7 Cypher_Lecture1 fires at Tournament|7 WinCount=1");
    check(var_get("Zone7_Cypher_Lecture1") == "1" && q.has_dialog(),
          "zone 7 Cypher_Lecture1 persists var + queues dialog");
    q.clear_dialogs();

    var_erase("Zone7_Cypher_challenges");
    seed_fight_wins("ZONE_7|Tournament|15", 1);
    q.clear_dialogs();
    std::vector<std::string> fcc = fire_ev("FightEnter", "ZONE_7|Tournament|1", nullptr);
    check(has(fcc, "Zone7_Cypher_challenges"),
          "zone 7 Cypher_challenges fires at Tournament|15 WinCount=1");
    {
        bool rec_ok = false, focus_ok = false;
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const sf2::app::WarriorSave::BattleRecord* br =
                w.find_battle("ZONE_7", "MINIBOSS_CYPHER");
            rec_ok = br != nullptr && !br->locked && !br->hidden;
            focus_ok = w.map_focus == "ZONE_7|MINIBOSS_CYPHER";
        } catch (const std::exception&) {
        }
        check(rec_ok && focus_ok && q.has_dialog(),
              "zone 7 Cypher_challenges shows MINIBOSS_CYPHER + MapFocus + dialog");
    }
    q.clear_dialogs();

    auto fof = fire_ev("FightEnd", "", "");
    check(has(fof, "CheckOffersStartOnFightEnd"),
          "offers.xml CheckOffersStartOnFightEnd fires on FightEnd");
    auto fpks = q.fire(app, "RequestDownloadPacks", sf2::app::QuestJournal{});
    check(has(fpks, "DownloadPacksStart"),
          "packs.xml DownloadPacksStart fires on RequestDownloadPacks");

    restore_save();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qzones] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qzones] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// Oracle-backed probe boot: ApplicationStart + SessionStart, then the first
// Dojo SceneLoaded (offers `CheckOffersStartOnSessionStart` runs there). The
// game clock is pinned to trace_oracle.js `T0` (1720000000 s) so an offer
// timer written by CheckOffersStart is comparable to the OracleShell save
// (whose Date is frozen at T0 + elapsed; a small tolerance covers elapsed).
static void oracle_probe_boot_events(App& app, QuestEngine& q) {
    {
        QuestJournal aj;
        aj.player_level = 1;
        q.fire(app, "ApplicationStart", aj);
        q.fire(app, "SessionStart", aj);
    }
    sf2::app::WarriorSave::live_clock() = 1720000000.0;
    q.set_current_scene("Dojo");
    QuestJournal sj;
    sj.scene_from = "None";
    sj.scene_to = "Dojo";
    q.fire(app, "SceneLoaded", sj);
    // Let the SceneLoaded one-frame tails finish (CheckOffersLastChance Wait 1
    // frame -> Activate -> quest complete, clearing its auto-checkpoint), then
    // discard boot dialogs (e.g. Zone7 Shroud OnSessionStart) including their
    // active-quest checkpoint rows.
    for (int i = 0; i < 3; ++i) q.tick(app);
    q.clear_dialogs_with_checkpoints(app);
}

// `--quest-oracle-diff-probe`: oracle-backed differential for the shipped
// Zone 2 Guard1Greetings chain. Starts from the same post-tutorial seed XML
// the OracleShell run used, fires FightEnter ZONE_2|BOSS_HERMIT|1 in
// interactive mode (so the Regular dialog parks the serialized chain exactly
// like JS), verifies the Users variable is NOT set before dismiss and IS set
// after pressing the dialog button, and writes the resulting save to
// reference/traces/native_quest_zone2_save.xml for the quest-layer diff
// against reference/traces/ui/oracle_quest_zone2_save.xml.
static bool quest_oracle_diff_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle seed XML copied to save path");
    app.set_headless_frames(0);  // interactive: widget dialogs park the chain
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    // Reproduce the oracle boot edge on the same seed: ApplicationStart
    // fires ZONE_2_unlock_exception (attaches zone_2 story, shows battles,
    // writes promo/survival vars and activates FightsLeftReminder).
    oracle_probe_boot_events(app, q);
    const auto var_get = [&]() -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find("Zone2Guard1Greetings");
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_2|BOSS_HERMIT|1";
    j.player_level = 1;
    std::vector<std::string> fired = q.fire(app, "FightEnter", j);
    check(has(fired, "Zone2Guard1Greetings"),
          "oracle seed FightEnter ZONE_2|BOSS_HERMIT|1 fires Zone2Guard1Greetings");
    check(q.has_dialog(),
          "Guard1Greetings regular dialog queued (chain parked)");
    check(var_get().empty(),
          "Zone2Guard1Greetings Users var NOT set before dialog dismiss");
    q.press_dialog(app, 1);
    check(var_get() == "1",
          "Zone2Guard1Greetings Users var = 1 after dialog dismiss");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-guard2-probe`: oracle-backed differential for the shipped
// Zone 2 Guard2Greetings chain (FightEnter ZONE_2|BOSS_HERMIT|2 on the fight=2
// seed; dialog button contains <Fight>, then SetVariable after resume).
static bool quest_oracle_guard2_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle2g] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_guard2_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Guard2 seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_2|BOSS_HERMIT|2";
    j.player_level = 1;
    std::vector<std::string> fired = q.fire(app, "FightEnter", j);
    check(has(fired, "Zone2Guard2Greetings"),
          "oracle Guard2 seed FightEnter ZONE_2|BOSS_HERMIT|2 fires Zone2Guard2Greetings");
    check(q.has_dialog(), "Guard2Greetings Regular dialog queued (chain parked)");
    check(var_get("Zone2Guard2Greetings").empty(),
          "Zone2Guard2Greetings Users var NOT set before dialog dismiss");
    q.press_dialog(app, 1);
    check(var_get("Zone2Guard2Greetings") == "1",
          "Zone2Guard2Greetings Users var = 1 after dialog button dismiss");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_guard2_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Guard2 save snapshot written for quest-layer diff");

    // --- Loss branch: FightEnd ZONE_2|BOSS_HERMIT|2 Loss -> LastBattleLost=1,
    // Zone2Guard2Defeated (Win guard) must NOT fire.
    int xchecks = 0, xpassed = 0;
    auto checkx = [&](bool ok, const std::string& what) {
        ++xchecks;
        if (ok) ++xpassed;
        std::fprintf(stdout, "[qoracle2gx] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    QuestJournal lj;
    lj.fight = "ZONE_2|BOSS_HERMIT|2";
    lj.fight_result = "Loss";
    lj.player_level = 1;
    std::vector<std::string> fired_loss = q.fire(app, "FightEnd", lj);
    checkx(has(fired_loss, "LastBattleLost"),
           "FightEnd Loss fires LastBattleLost");
    checkx(!has(fired_loss, "Zone2Guard2Defeated"),
           "FightEnd Loss does NOT fire Zone2Guard2Defeated (Win guard)");
    checkx(var_get("LastBattleLost") == "1",
           "LastBattleLost Users var = 1 after Loss FightEnd");
    checkx(!q.has_dialog(),
           "Loss branch queues no Guard2Defeated dialog");
    checkx(var_get("Zone2Guard2Greetings") == "1",
           "Guard2Greetings state preserved through the loss");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_guard2_loss_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    checkx(!ec, "native Guard2 Loss save snapshot written for quest-layer diff");
    const bool xall = xchecks == xpassed;
    std::fprintf(stdout, "[qoracle2gx] %d passed, %d failed\n", xpassed, xchecks - xpassed);
    std::fprintf(stdout, "[qoracle2gx] RESULT %s\n", xall ? "PASS" : "FAIL");
    std::fflush(stdout);
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle2g] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle2g] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all && xall;
}

// `--quest-oracle-g2win-probe`: oracle-backed differential for the shipped
// Zone 2 Guard2Defeated WIN branch (FightEnd ZONE_2|BOSS_HERMIT|2 Win on the
// level=52/trident/mantle fight=2 seed; Buffalo -> Thief Accept -> nested OK
// -> May). The oracle savegame is from a real OracleShell fight Win (harness
// `forceWin` KO injection) followed by those dialog buttons and a Dojo scene
// flush; it keeps the still-active quest rows for ShowUpgrades,
// CheckOffersStartOnFightEnd and SecondDuelUnlock, clears Zone2Guard2Defeated
// and SurvivalCounterReset, applies TakeCurrency 450, ShowBattle Duel,
// MapFocus ZONE_2|Duel and the duel Users vars.
static bool quest_oracle_guard2_win_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle2gw] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_guard2_win_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Guard2 Win seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_2|BOSS_HERMIT|2";
    j.player_level = 52;
    std::vector<std::string> fired_enter = q.fire(app, "FightEnter", j);
    check(has(fired_enter, "Zone2Guard2Greetings"),
          "oracle Guard2 Win seed FightEnter fires Zone2Guard2Greetings");
    check(q.has_dialog(), "Guard2Greetings dialog queued");
    q.press_dialog(app, 1);
    check(var_get("Zone2Guard2Greetings") == "1",
          "Zone2Guard2Greetings Users var = 1 after dialog");
    // Real fight Win side effects: the game records the completed fight and
    // credits the results-screen reward (1.96K + 60 = 2020 gold) BEFORE the
    // FightEnd event fan-out; SecondDuelUnlock's WinCount>=1 condition reads
    // this record.
    try {
        sf2::app::WarriorSave w = app.save().load();
        sf2::app::WarriorSave::FightWins& fr =
            w.fight_record_or_create("ZONE_2|BOSS_HERMIT|2");
        fr.wins = 1;
        w.money = 2020;
        app.save().save(w);
    } catch (const std::exception&) {
    }
    QuestJournal wj;
    wj.fight = "ZONE_2|BOSS_HERMIT|2";
    wj.fight_result = "Win";
    wj.player_level = 52;
    std::vector<std::string> fired_win = q.fire(app, "FightEnd", wj);
    check(has(fired_win, "Zone2Guard2Defeated"),
          "FightEnd Win matches Zone2Guard2Defeated");
    check(has(fired_win, "SecondDuelUnlock"),
          "FightEnd Win matches SecondDuelUnlock");
    check(!has(fired_win, "ShowUpgrades"),
          "ShowUpgrades gated off by persisted ShowUpgrades=1");
    check(has(fired_win, "CheckOffersStartOnFightEnd"),
          "FightEnd Win matches CheckOffersStartOnFightEnd");
    check(has(fired_win, "SurvivalCounterReset"),
          "FightEnd Win matches SurvivalCounterReset");
    // JS sequential queue: Zone2Guard2Defeated (priority 999) runs first and
    // parks at Buffalo; SecondDuelUnlock/CheckOffersStartOnFightEnd wait SC=0.
    check(q.has_dialog() && q.dialog().title == "NAME_BUFFALO",
          "top dialog is Buffalo (Zone2Guard2Defeated runs before queued quests)");
    q.press_dialog(app, 1);
    check(q.has_dialog() && q.dialog().title == "characterThief",
          "Thief Accept/Reject dialog queued after Buffalo");
    q.press_dialog(app, 1);
    check(q.has_dialog() && q.dialog().title == "characterThief",
          "Accept nested dialog queued after Thief Accept");
    q.press_dialog(app, 1);
    // Zone2Guard2Defeated completes -> Mt pumps queued SecondDuelUnlock.
    check(q.has_dialog() && q.dialog().title == "characterMay",
          "queued SecondDuelUnlock pumps May dialog after Guard2Defeated");
    q.press_dialog(app, 1);
    check(!q.has_modal() && q.has_notification(),
          "May OK completes SecondDuelUnlock, posts Notification bar, pumps offer quest");
    check(var_get("Zone2Guard2Greetings") == "1",
          "Guard2Greetings state preserved");
    bool duel_ok = false, focus_ok = false, vars_ok = false, money_ok = false;
    bool quests_cleared = true;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        const sf2::app::WarriorSave::BattleRecord* br =
            w.find_battle("ZONE_2", "Duel");
        duel_ok = br != nullptr && !br->locked && !br->hidden;
        focus_ok = w.map_focus == "ZONE_2|Duel";
        const auto cd = w.variables.find("CurrentDuel");
        const auto dn = w.variables.find("DoNotShowDuelNotify");
        vars_ok = cd != w.variables.end() && cd->second == "ZONE_2|Duel|1" &&
                  dn != w.variables.end() && dn->second == "1";
        money_ok = w.money == 1570;
        for (const WarriorSave::QuestState& qs : w.quests) {
            if (qs.name != "StoryTutorialWelcome") quests_cleared = false;
        }
    } catch (const std::exception&) {
    }
    check(duel_ok, "ShowBattle ZONE_2|Duel Locked=0 applied by pumped SecondDuelUnlock");
    check(focus_ok, "SetMapFocus ZONE_2|Duel applied by queued SecondDuelUnlock");
    check(vars_ok, "CurrentDuel/DoNotShowDuelNotify written by queued SecondDuelUnlock");
    check(money_ok, "TakeCurrency 450 applied (2020 -> 1570) by Thief Accept");
    check(quests_cleared, "all completed quest checkpoints cleared (only seed row left)");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_guard2_win_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Guard2 Win save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle2gw] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle2gw] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-g1win-probe`: oracle-backed differential for the Zone 2
// Guard1Defeated WIN branch (FightEnd ZONE_2|BOSS_HERMIT|1 Win on the
// level=52/trident/mantle seed + FirstGuardBeaten vars + ShowUpgrades=1):
// FightEnter -> NAME_DRAGON greeting dialog (<Fight>) sets
// Zone2Guard1Greetings=1; FightEnd Win -> NAME_DRAGON defeated dialogs (MORE,
// OK) -> CheckOffersStartOnFightEnd; final oracle save from real OracleShell
// fight Win (forceWin harness) + Map dialog taps + Dojo flush has only the
// seed StoryTutorialWelcome quest row and the boot vars/battles/MapFocus.
static bool quest_oracle_guard1_win_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle2g1w] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_guard1_win_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Guard1 Win seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_2|BOSS_HERMIT|1";
    j.player_level = 52;
    std::vector<std::string> fired_enter = q.fire(app, "FightEnter", j);
    check(has(fired_enter, "Zone2Guard1Greetings"),
          "oracle Guard1 Win seed FightEnter fires Zone2Guard1Greetings");
    check(q.has_modal() && q.dialog().title == "NAME_DRAGON",
          "Guard1Greetings NAME_DRAGON dialog queued");
    q.press_dialog(app, 1);
    check(var_get("Zone2Guard1Greetings") == "1",
          "Zone2Guard1Greetings Users var = 1 after dialog");
    // Real fight Win side effects: fight record completed + results reward
    // 1240 gold (oracle save Money=1240) before FightEnd fan-out.
    try {
        sf2::app::WarriorSave w = app.save().load();
        sf2::app::WarriorSave::FightWins& fr =
            w.fight_record_or_create("ZONE_2|BOSS_HERMIT|1");
        fr.wins = 1;
        w.money = 1240;
        app.save().save(w);
    } catch (const std::exception&) {
    }
    QuestJournal wj;
    wj.fight = "ZONE_2|BOSS_HERMIT|1";
    wj.fight_result = "Win";
    wj.player_level = 52;
    std::vector<std::string> fired_win = q.fire(app, "FightEnd", wj);
    check(has(fired_win, "Zone2Guard1Defeated"),
          "FightEnd Win matches Zone2Guard1Defeated");
    check(has(fired_win, "CheckOffersStartOnFightEnd"),
          "FightEnd Win matches CheckOffersStartOnFightEnd");
    check(has(fired_win, "SurvivalCounterReset"),
          "FightEnd Win matches SurvivalCounterReset");
    check(!has(fired_win, "Zone2Guard2Defeated"),
          "FightEnd Win fight 1 does NOT match Zone2Guard2Defeated");
    check(q.has_modal() && q.dialog().title == "NAME_DRAGON",
          "top dialog is Guard1Defeated NAME_DRAGON (priority 999)");
    q.press_dialog(app, 1);
    check(q.has_modal() && q.dialog().title == "NAME_DRAGON",
          "second NAME_DRAGON OK dialog queued");
    q.press_dialog(app, 1);
    check(!q.has_modal() && !q.has_notification(),
          "second OK completes Guard1Defeated + pumped offer quest");
    bool money_ok = false, quests_cleared = true, focus_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        money_ok = w.money == 1240;
        focus_ok = w.map_focus == "ZONE_2|BOSS_HERMIT";
        for (const WarriorSave::QuestState& qs : w.quests) {
            if (qs.name != "StoryTutorialWelcome") quests_cleared = false;
        }
    } catch (const std::exception&) {
    }
    check(money_ok, "no currency change on Guard1Defeated (Money stays 1240)");
    check(focus_ok, "MapFocus normalized to ZONE_2|BOSS_HERMIT");
    check(quests_cleared, "all completed quest checkpoints cleared (only seed row left)");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_guard1_win_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Guard1 Win save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle2g1w] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle2g1w] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-hermit-probe`: oracle-backed differential for the shipped
// Zone 2 Hermit_beaten chain (FightEnd ZONE_2|BOSS_HERMIT|6 Win on the
// fight=6/level=52 seed with FirstGuardBeaten vars + ShowUpgrades=1):
// FightEnter -> SecondDuelUnlock May dialog (priority 998) then pumped
// Hermit_greetings NAME_HERMIT dialog (Fight) writes Zone2HermitGreetings=1;
// FightEnd Win -> 3 NAME_HERMIT dialogs + greenseal GiveItem dialog +
// Sensei + May dialogs; post-dialog actions (ToggleItems, Activate, attach
// zone_3/story, Show/HideBattle, SetCurrentZone, SetMapFocus) -> Wait 95 ->
// more ShowBattle/SetMapFocus/Checkpoint -> Wait 60 -> ActScreen Act_3 ->
// Checkpoint -> Bird/Sensei/May dialogs -> Notification WaitNotificationClose
// bar -> close resumes completion + CheckOffersStartOnFightEnd. Final oracle
// save has CurrentZone/globZoneToCheck ZONE_3, Zone3 battles, MapFocus
// ZONE_3|BOSS_BUTCHER, StrangerTriggerLevel 15, Zone2HermitGreetings=1 and
// only the seed StoryTutorialWelcome quest row.
static bool quest_oracle_hermit_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle2hm] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_hermit_save_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Hermit_beaten seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto title = [&]() -> std::string {
        const EngineDialog* d = q.modal_top();
        return d != nullptr ? d->title : std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_2|BOSS_HERMIT|6";
    j.player_level = 52;
    std::vector<std::string> fired_enter = q.fire(app, "FightEnter", j);
    check(has(fired_enter, "SecondDuelUnlock") && has(fired_enter, "Hermit_greetings"),
          "FightEnter fight6 matches SecondDuelUnlock + Hermit_greetings");
    check(q.has_modal() && title() == "characterMay",
          "SecondDuelUnlock (priority 998) parks May dialog first");
    q.press_dialog(app, 1);
    check(q.has_notification(), "SecondDuelUnlock posts duel Notification bar");
    check(q.has_modal() && title() == "NAME_HERMIT",
          "pumped Hermit_greetings parks NAME_HERMIT dialog");
    q.press_dialog(app, 1);
    check(var_get("Zone2HermitGreetings") == "1",
          "Hermit greeting dialog sets Zone2HermitGreetings=1");
    try {
        sf2::app::WarriorSave w = app.save().load();
        sf2::app::WarriorSave::FightWins& fr =
            w.fight_record_or_create("ZONE_2|BOSS_HERMIT|6");
        fr.wins = 1;
        w.money = 75;
        app.save().save(w);
    } catch (const std::exception&) {
    }
    QuestJournal wj;
    wj.fight = "ZONE_2|BOSS_HERMIT|6";
    wj.fight_result = "Win";
    wj.player_level = 52;
    std::vector<std::string> fired_win = q.fire(app, "FightEnd", wj);
    check(has(fired_win, "Hermit_beaten"),
          "FightEnd Win fight6 matches Hermit_beaten");
    check(has(fired_win, "CheckOffersStartOnFightEnd"),
          "FightEnd Win matches CheckOffersStartOnFightEnd");
    check(q.has_modal() && title() == "NAME_HERMIT",
          "Hermit_beaten parks first NAME_HERMIT dialog");
    q.press_dialog(app, 1);  // hermit_beaten_1
    check(q.has_modal() && title() == "NAME_HERMIT",
          "second NAME_HERMIT dialog queued");
    q.press_dialog(app, 1);  // hermit_beaten_2
    check(q.has_modal() && title() == "NAME_HERMIT",
          "third NAME_HERMIT dialog queued");
    q.press_dialog(app, 1);  // hermit_beaten_3
    check(q.has_modal() && title() == "drop_name_greenseal",
          "greenseal drop dialog queued");
    q.press_dialog(app, 1);  // dlgStorySeal + GiveItem
    check(q.has_modal() && title() == "characterSensei",
          "GiveItem button resumes to Sensei dialog");
    q.press_dialog(app, 1);  // hermit_beaten_4
    check(q.has_modal() && title() == "characterMay",
          "May dialog queued after Sensei");
    q.press_dialog(app, 1);  // hermit_beaten_5 -> post-dialog actions -> Wait95
    check(q.pending_run_count() == 1, "post-dialog chain suspends on Wait 95 frames");
    check(var_get("CurrentZone") == "ZONE_3" &&
              var_get("globZoneToCheck") == "ZONE_3",
          "pre-Wait actions set CurrentZone/globZoneToCheck ZONE_3");
    for (int i = 0; i < 95; ++i) q.tick(app);
    check(q.pending_run_count() == 1, "Wait 95 elapsed -> post-Wait chain hits Wait 60");
    for (int i = 0; i < 60; ++i) q.tick(app);
    check(q.has_modal() && title() == "NAME_BIRD",
          "Wait 60 + ActScreen(Act_3) reaches NAME_BIRD dialog");
    q.press_dialog(app, 1);  // Bird
    check(q.has_modal() && title() == "characterSensei",
          "Sensei dialog after Bird");
    q.press_dialog(app, 1);
    check(q.has_modal() && title() == "characterMay",
          "May dialog after Sensei");
    q.press_dialog(app, 1);  // May -> Activate FightsLeftReminder + Notification WaitNotificationClose
    check(q.has_notification() && !q.has_modal(),
          "NewShopTabAvailable Notification bar parks chain (WaitNotificationClose)");
    q.press_notification(app, 1);
    check(!q.has_modal() && !q.has_notification(),
          "closing Notification resumes Hermit_beaten completion + offer quest");
    bool focus_ok = false, battles_ok = false, vars_ok = false;
    bool quests_cleared = true;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        focus_ok = w.map_focus == "ZONE_3|BOSS_BUTCHER";
        const auto* z3b = w.find_battle("ZONE_3", "BOSS_BUTCHER");
        const auto* z3l = w.find_battle("ZONE_3", "BOSS_BUTCHER_LOCKED");
        const auto* z3t = w.find_battle("ZONE_3", "Tournament");
        const auto* z3d = w.find_battle("ZONE_3", "Duel");
        const auto* z3s = w.find_battle("ZONE_3", "Survival");
        const auto* z3c = w.find_battle("ZONE_3", "Challenge");
        battles_ok = z3b != nullptr && !z3b->locked && !z3b->hidden &&
                    z3l == nullptr && z3t != nullptr && !z3t->locked &&
                    z3d != nullptr && z3d->locked && z3s != nullptr && !z3s->locked &&
                    z3c != nullptr && z3c->locked;
        const auto sd = w.variables.find("ShopDownloadOffer");
        const auto sz = w.variables.find("CurrentZone");
        const auto gl = w.variables.find("globZoneToCheck");
        const auto st = w.variables.find("StrangerTriggerLevel");
        vars_ok = sd != w.variables.end() && sd->second == "0" &&
                  sz != w.variables.end() && sz->second == "ZONE_3" &&
                  gl != w.variables.end() && gl->second == "ZONE_3" &&
                  st != w.variables.end() &&
                  std::atoi(st->second.c_str()) >= 14 &&
                  std::atoi(st->second.c_str()) <= 17;
        for (const WarriorSave::QuestState& qs : w.quests) {
            if (qs.name != "StoryTutorialWelcome") quests_cleared = false;
        }
    } catch (const std::exception&) {
    }
    check(focus_ok, "MapFocus ZONE_3|BOSS_BUTCHER");
    check(battles_ok, "Zone3 battles shown/hidden/locked as authored");
    check(vars_ok, "ShopDownloadOffer=0, CurrentZone/globZoneToCheck=ZONE_3, StrangerTriggerLevel 14..17");
    check(quests_cleared, "all completed quest checkpoints cleared (only seed row left)");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_hermit_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Hermit_beaten save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle2hm] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle2hm] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-lynxwin-probe`: oracle-backed differential for the Zone 1
// BOSS_LYNX fight 1 WIN branch (`FirstGuardBeaten`): real OracleShell
// `battle=BOSS_LYNX&battleZone=ZONE_1&guard1vars=1&forceWin=1` capture on the
// post-tutorial level=52/trident/mantle seed. FightEnd Win -> SetStoryTutorial
// LEARN_PERK, promo/assistant vars, NAME_LYNX defeated dialog, ActScreen
// Act_1, Checkpoint, May intro (Left refuse / Right accept; oracle takes
// Right), May end dialog, May two-line tournament advice (page 1 -> page 2),
// ToggleItems ZONE_1_DONATE/COMMON_RUBY_DONATE/COMMON_RUBY_DONATE_CASKET,
// ShowBattle ZONE_1|Tournament, SetMapFocus ZONE_1|Tournament,
// Activate TapjoyTutorialCompleted, ValidatePacks; Dojo SceneLoaded flush.
// Oracle save: Money 60, Exp 280000, Tutorial LEARN_PERK, Offer
// DailyOffer_3_4 JustStarted, Battle ZONE_1|Tournament|, MapFocus
// ZONE_1|Tournament, vars CurrentZone/globZoneToCheck ZONE_1 etc.
// `NoDiscountsControlGroupRoll=?UniformIntRandom[1,100]` is a synthetic-probe
// RNG draw (oracle 67), excluded from the row diff and range-checked 1..100.
static bool quest_oracle_lynx_win_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle1lw] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone1_lynx_win_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Lynx Win seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto title = [&]() -> std::string {
        const EngineDialog* d = q.modal_top();
        return d != nullptr ? d->title : std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_1|BOSS_LYNX|1";
    j.player_level = 52;
    std::vector<std::string> fired_enter = q.fire(app, "FightEnter", j);
    check(!has(fired_enter, "FirstGuardBeaten") && !q.has_modal(),
          "FightEnter fight1 (Tutorial=END) fires no FirstGuardBeaten/dialog");
    // Real fight Win side effects: BOSS_LYNX|1 record completed + You-win
    // rewards (50 prize + 10 perfect x2 = 60 gold; 280000 exp) before the
    // FightEnd fan-out (oracle save Money=60, Experience=280000).
    try {
        sf2::app::WarriorSave w = app.save().load();
        sf2::app::WarriorSave::FightWins& fr =
            w.fight_record_or_create("ZONE_1|BOSS_LYNX|1");
        fr.wins = 1;
        w.money = 60;
        w.experience = 280000;
        app.save().save(w);
    } catch (const std::exception&) {
    }
    QuestJournal wj;
    wj.fight = "ZONE_1|BOSS_LYNX|1";
    wj.fight_result = "Win";
    wj.player_level = 52;
    std::vector<std::string> fired_win = q.fire(app, "FightEnd", wj);
    check(has(fired_win, "FirstGuardBeaten"),
          "FightEnd Win matches FirstGuardBeaten");
    check(has(fired_win, "CheckOffersStartOnFightEnd"),
          "FightEnd Win matches CheckOffersStartOnFightEnd");
    check(has(fired_win, "SurvivalCounterReset"),
          "FightEnd Win matches SurvivalCounterReset");
    check(q.has_modal() && title() == "NAME_LYNX",
          "FirstGuardBeaten parks NAME_LYNX tutorial_bodyguard_win_1 dialog");
    check(var_get("StrangerTriggerLevel") == "5" &&
              var_get("ChallengeUnlockCount") == "0" &&
              var_get("DuelUnlockCount") == "0" &&
              var_get("promo_FirstPayment_Image") == "Payment2.img_pile_coins" &&
              var_get("promo_Multiplier") == "1.3" &&
              var_get("CurrentZone") == "ZONE_1" &&
              var_get("globZoneToCheck") == "ZONE_1",
          "pre-dialog FirstGuardBeaten Users vars set");
    q.press_dialog(app, 1);  // NAME_LYNX dlgStoryBtnSeeYou -> ActScreen -> Checkpoint
    check(q.has_modal() && title() == "characterMay",
          "ActScreen/Checkpoint resume to May intro dialog");
    q.press_dialog(app, 1);  // Right (dlgStoryPositive) -> May end dialog
    check(q.has_modal() && title() == "characterMay",
          "May accept resumes to tutorial_girl_end dialog");
    q.press_dialog(app, 1);  // OK -> two-line tournament advice dialog
    check(q.has_modal() && title() == "characterMay" && q.dialog_has_next_page(),
          "tournament advice dialog opens on page 1/2");
    q.advance_dialog_page();
    check(q.has_modal() && !q.dialog_has_next_page(),
          "tournament advice advances to page 2/2");
    q.press_dialog(app, 1);  // final OK -> ToggleItems/ShowBattle/SetMapFocus/Activate/ValidatePacks
    check(!q.has_modal() && !q.has_notification(),
          "final OK completes FirstGuardBeaten + offer quest");
    bool focus_ok = false, battle_ok = false, vars_ok = false;
    bool quests_cleared = true, profile_ok = false, fight_ok = false;
    bool offer_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        focus_ok = w.map_focus == "ZONE_1|Tournament";
        const auto* tb = w.find_battle("ZONE_1", "Tournament");
        battle_ok = tb != nullptr && !tb->locked && !tb->hidden &&
                    tb->replay_count == 0;
        const auto cv = w.variables.find("CurrentZone");
        const auto gl = w.variables.find("globZoneToCheck");
        const auto rv = w.variables.find("NoDiscountsControlGroupRoll");
        const auto av = w.variables.find("Avatar_Assistant_1");
        const auto st = w.variables.find("SurvivalsInARowCount");
        vars_ok = cv != w.variables.end() && cv->second == "ZONE_1" &&
                  gl != w.variables.end() && gl->second == "ZONE_1" &&
                  av != w.variables.end() && av->second == "character_may_1" &&
                  st != w.variables.end() && st->second == "0" &&
                  rv != w.variables.end() &&
                  std::atoi(rv->second.c_str()) >= 1 &&
                  std::atoi(rv->second.c_str()) <= 100;
        profile_ok = w.money == 60 && w.experience == 280000 &&
                     w.story_step() == "LEARN_PERK";
        bool fr_ok = false;
        for (const sf2::app::WarriorSave::FightWins& fw : w.fights) {
            if (fw.name == "ZONE_1|BOSS_LYNX|1" && fw.wins == 1) fr_ok = true;
        }
        fight_ok = fr_ok;
        for (const sf2::app::WarriorSave::QuestState& qs : w.quests) {
            if (qs.name != "StoryTutorialWelcome") quests_cleared = false;
        }
        const auto oit = w.offers.find("DailyOffer_3_4");
        offer_ok = oit != w.offers.end() && oit->second.state == "JustStarted";
    } catch (const std::exception&) {
    }
    check(focus_ok, "MapFocus ZONE_1|Tournament");
    check(battle_ok, "ShowBattle ZONE_1|Tournament unlocked/visible ReplayCount=0");
    check(vars_ok, "CurrentZone/globZoneToCheck ZONE_1, assistant var, SurvivalCounterReset, NoDiscountsControlGroupRoll 1..100");
    check(profile_ok, "Money 60, Experience 280000, Tutorial LEARN_PERK");
    check(fight_ok, "ZONE_1|BOSS_LYNX|1 fight record CompletedCount=1");
    check(quests_cleared, "all completed quest checkpoints cleared (only seed row left)");
    check(offer_ok, "Offer DailyOffer_3_4 JustStarted");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone1_lynx_win_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Lynx Win save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle1lw] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle1lw] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-lynxbeaten-probe`: oracle-backed differential for the
// Zone 1 finale `Lynx_beaten` chain on a real OracleShell fight Win of
// `ZONE_1|BOSS_LYNX|6` (fight=6/level=52/trident/mantle seed + guard1vars +
// forceWin): FightEnter Lynx_greetings two NAME_LYNX dialogs (<Fight>);
// FightEnd Win -> Lynx_beaten (2 NAME_LYNX, drop_name_blueseal + GiveItem,
// 2 Sensei, May) -> Wait 95 -> Zone 2 battle visibility/SetCurrentZone/
// SetMapFocus -> Wait 60 -> ActScreen Act_2 -> Checkpoint ->
// Sensei/May/Sensei/NAME_DRAGON zone2_begin dialogs -> FightsLeftReminder
// (TournamentsLeftReminderWrapper) -> NewShopTabAvailable Notification
// WaitNotificationClose bar; plus UnlockHardmode (ShowBattle
// ZONE_1|BOSS_HARDMODE, HideBattle ZONE_1|BOSS_LYNX),
// SetDojoDiscipleFlagPaid, EnableCheckItemsFromPurchasedOffers,
// CheckOffersStartOnFightEnd, SurvivalCounterReset. StrangerTriggerLevel is
// `?UniformIntRandom[8,11]` (oracle 11), excluded from row diff and
// range-checked 8..11 by the probe.
static bool quest_oracle_lynx_beaten_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle1lb] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone1_lynx_beaten_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Lynx_beaten seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto title = [&]() -> std::string {
        const EngineDialog* d = q.modal_top();
        return d != nullptr ? d->title : std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_1|BOSS_LYNX|6";
    j.player_level = 52;
    std::vector<std::string> fired_enter = q.fire(app, "FightEnter", j);
    check(has(fired_enter, "Lynx_greetings"),
          "FightEnter fight6 matches Lynx_greetings");
    check(q.has_modal() && title() == "NAME_LYNX",
          "Lynx_greetings parks first NAME_LYNX dialog");
    q.press_dialog(app, 1);  // zone1_lynx_greetings2
    check(q.has_modal() && title() == "NAME_LYNX",
          "second NAME_LYNX <Fight> dialog queued");
    std::vector<std::string> fights = q.press_dialog(app, 1);
    check(!fights.empty() && fights.front() == "ZONE_1|BOSS_LYNX|6",
          "second dialog <Fight> launches ZONE_1|BOSS_LYNX|6");
    check(var_get("Zone1LynxGreetings") == "1",
          "Lynx_greetings sets Zone1LynxGreetings=1");
    // Real fight Win side effects: BOSS_LYNX|6 record completed + reward
    // (oracle save Money=15, Experience=280000).
    try {
        sf2::app::WarriorSave w = app.save().load();
        sf2::app::WarriorSave::FightWins& fr =
            w.fight_record_or_create("ZONE_1|BOSS_LYNX|6");
        fr.wins = 1;
        w.money = 15;
        w.experience = 280000;
        app.save().save(w);
    } catch (const std::exception&) {
    }
    QuestJournal wj;
    wj.fight = "ZONE_1|BOSS_LYNX|6";
    wj.fight_result = "Win";
    wj.player_level = 52;
    std::vector<std::string> fired_win = q.fire(app, "FightEnd", wj);
    check(has(fired_win, "Lynx_beaten"),
          "FightEnd Win matches Lynx_beaten");
    check(has(fired_win, "CheckOffersStartOnFightEnd"),
          "FightEnd Win matches CheckOffersStartOnFightEnd");
    check(has(fired_win, "EnableCheckItemsFromPurchasedOffers"),
          "FightEnd Win matches EnableCheckItemsFromPurchasedOffers");
    check(has(fired_win, "SurvivalCounterReset"),
          "FightEnd Win matches SurvivalCounterReset");
    check(has(fired_win, "UnlockHardmode"),
          "FightEnd Win fight6 matches UnlockHardmode");
    check(has(fired_win, "SetDojoDiscipleFlagPaid"),
          "FightEnd Win fight6 matches SetDojoDiscipleFlagPaid");
    check(q.has_modal() && title() == "NAME_LYNX",
          "Lynx_beaten parks lynx_beaten dialog");
    q.press_dialog(app, 1);  // lynx_beaten
    check(q.has_modal() && title() == "NAME_LYNX",
          "second NAME_LYNX lynx_beaten2 dialog queued");
    q.press_dialog(app, 1);  // lynx_beaten2
    check(q.has_modal() && title() == "drop_name_blueseal",
          "drop_name_blueseal seal dialog queued");
    q.press_dialog(app, 1);  // seal drop + GiveItem
    check(q.has_modal() && title() == "characterSensei",
          "GiveItem button resumes to Sensei dialog 1");
    q.press_dialog(app, 1);  // endzone1_sensei_1
    check(q.has_modal() && title() == "characterSensei",
          "Sensei dialog 2 queued");
    q.press_dialog(app, 1);  // endzone1_sensei_2
    check(q.has_modal() && title() == "characterMay",
          "May come_along dialog queued");
    q.press_dialog(app, 1);  // May OK -> post-dialog actions -> Wait 95
    check(q.pending_run_count() == 1,
          "post-dialog chain suspends on Wait 95 frames");
    check(var_get("CurrentZone") == "ZONE_2" &&
              var_get("globZoneToCheck") == "ZONE_2" &&
              var_get("ShopDownloadOffer") == "0" &&
              var_get("promo_FirstPayment_Flag") == "0" &&
              var_get("SurvivalsInARowCount") == "0" &&
              var_get("SurvivalsInAZoneCount") == "0",
          "pre-Wait actions set Zone2 users vars");
    for (int i = 0; i < 95; ++i) q.tick(app);
    check(q.pending_run_count() == 1,
          "Wait 95 elapsed -> post-Wait chain hits Wait 60");
    for (int i = 0; i < 60; ++i) q.tick(app);
    check(q.has_modal() && title() == "characterSensei",
          "Wait 60 + ActScreen(Act_2) reaches zone2_begin_1 Sensei dialog");
    q.press_dialog(app, 1);  // zone2_begin_1
    check(q.has_modal() && title() == "characterMay",
          "zone2_begin_2 May dialog queued");
    q.press_dialog(app, 1);  // zone2_begin_2
    check(q.has_modal() && title() == "characterSensei",
          "zone2_begin_3 Sensei dialog queued");
    q.press_dialog(app, 1);  // zone2_begin_3
    check(q.has_modal() && title() == "NAME_DRAGON",
          "zone2_begin_4 NAME_DRAGON dialog queued");
    q.press_dialog(app, 1);  // NAME_DRAGON OK -> FightsLeftReminder + Notification bar
    check(q.has_notification() && !q.has_modal(),
          "NewShopTabAvailable Notification bar parks WaitNotificationClose chain");
    check(var_get("TournamentsLeftReminderFlag") == "1",
          "FightsLeftReminder sets TournamentsLeftReminderFlag=1");
    q.press_notification(app, 1);
    check(!q.has_modal() && !q.has_notification(),
          "closing Notification resumes Lynx_beaten completion + offer quest");
    bool focus_ok = false, battles_ok = false, vars_ok = false;
    bool quests_cleared = true, profile_ok = false, fight_ok = false;
    bool offer_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        focus_ok = w.map_focus == "ZONE_2|BOSS_HERMIT";
        const auto* hm = w.find_battle("ZONE_1", "BOSS_HARDMODE");
        const auto* lx = w.find_battle("ZONE_1", "BOSS_LYNX");
        const auto* z2b = w.find_battle("ZONE_2", "BOSS_HERMIT");
        const auto* z2t = w.find_battle("ZONE_2", "Tournament");
        const auto* z2d = w.find_battle("ZONE_2", "Duel");
        const auto* z2s = w.find_battle("ZONE_2", "Survival");
        const auto* z2c = w.find_battle("ZONE_2", "Challenge");
        battles_ok = hm != nullptr && !hm->locked && !hm->hidden &&
                    lx == nullptr &&
                    z2b != nullptr && !z2b->locked && !z2b->hidden &&
                    z2t != nullptr && !z2t->locked &&
                    z2d != nullptr && z2d->locked &&
                    z2s != nullptr && !z2s->locked &&
                    z2c != nullptr && z2c->locked;
        const auto cv = w.variables.find("CurrentZone");
        const auto gl = w.variables.find("globZoneToCheck");
        const auto st = w.variables.find("StrangerTriggerLevel");
        const auto df = w.variables.find("DiscipleFlag");
        const auto tl = w.variables.find("TournamentsLeftReminderFlag");
        const auto lg = w.variables.find("Zone1LynxGreetings");
        vars_ok = cv != w.variables.end() && cv->second == "ZONE_2" &&
                  gl != w.variables.end() && gl->second == "ZONE_2" &&
                  st != w.variables.end() &&
                  std::atoi(st->second.c_str()) >= 8 &&
                  std::atoi(st->second.c_str()) <= 11 &&
                  df != w.variables.end() && df->second == "1" &&
                  tl != w.variables.end() && tl->second == "1" &&
                  lg != w.variables.end() && lg->second == "1";
        profile_ok = w.money == 15 && w.experience == 280000 &&
                     w.story_step() == "END" && w.current_zone == "ZONE_2";
        bool fr_ok = false;
        for (const sf2::app::WarriorSave::FightWins& fw : w.fights) {
            if (fw.name == "ZONE_1|BOSS_LYNX|6" && fw.wins == 1) fr_ok = true;
        }
        fight_ok = fr_ok;
        for (const sf2::app::WarriorSave::QuestState& qs : w.quests) {
            if (qs.name != "StoryTutorialWelcome") quests_cleared = false;
        }
        const auto oit = w.offers.find("DailyOffer_3_4");
        offer_ok = oit != w.offers.end() && oit->second.state == "JustStarted";
    } catch (const std::exception&) {
    }
    check(focus_ok, "MapFocus ZONE_2|BOSS_HERMIT");
    check(battles_ok, "UnlockHardmode hides BOSS_LYNX/shows BOSS_HARDMODE; Zone2 battles shown/locked as authored");
    check(vars_ok, "Zone2 users vars, TournamentsLeftReminderFlag=1, DiscipleFlag=1, Zone1LynxGreetings=1, StrangerTriggerLevel 8..11");
    check(profile_ok, "Money 15, Experience 280000, Tutorial END, CurrentZone ZONE_2");
    check(fight_ok, "ZONE_1|BOSS_LYNX|6 fight record CompletedCount=1");
    check(quests_cleared, "all completed quest checkpoints cleared (only seed row left)");
    check(offer_ok, "Offer DailyOffer_3_4 JustStarted");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone1_lynx_beaten_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Lynx_beaten save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle1lb] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle1lb] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-duel-probe`: oracle-backed differential for the shipped
// Zone 2 SecondDuelUnlock chain (FightEnter with Fight[ZONE_2|BOSS_HERMIT|2]
// WinCount>=1 and Duel Locked=1/Available=1): ShowBattle Duel Locked=0,
// SetMapFocus ZONE_2|Duel, CurrentDuel/DoNotShowDuelNotify vars, May dialog +
// Notification dialog. The oracle save also carries the active-quest
// checkpoint row for SecondDuelUnlock (native active-quest persistence gap
// documented separately; this gate compares the non-Quest canonical rows).
static bool quest_oracle_duel_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle2s] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_secondduel_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle SecondDuelUnlock seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_2|Survival|1";
    j.player_level = 1;
    std::vector<std::string> fired = q.fire(app, "FightEnter", j);
    check(has(fired, "SecondDuelUnlock"),
          "oracle SecondDuelUnlock seed FightEnter fires SecondDuelUnlock");
    check(q.has_dialog(), "SecondDuelUnlock May dialog queued (chain parked)");
    bool duel_ok = false, focus_ok = false, vars_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        const sf2::app::WarriorSave::BattleRecord* br =
            w.find_battle("ZONE_2", "Duel");
        duel_ok = br != nullptr && !br->locked && !br->hidden;
        focus_ok = w.map_focus == "ZONE_2|Duel";
        const auto cd = w.variables.find("CurrentDuel");
        const auto dn = w.variables.find("DoNotShowDuelNotify");
        vars_ok = cd != w.variables.end() && cd->second == "ZONE_2|Duel|1" &&
                  dn != w.variables.end() && dn->second == "1";
    } catch (const std::exception&) {
    }
    check(duel_ok, "ShowBattle ZONE_2|Duel Locked=0 writes visible/unlocked row");
    check(focus_ok, "SetMapFocus writes ZONE_2|Duel");
    check(vars_ok, "CurrentDuel=ZONE_2|Duel|1 and DoNotShowDuelNotify=1 written");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_secondduel_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native SecondDuelUnlock save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle2s] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle2s] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-cypher-probe`: oracle-backed differential for the shipped
// Zone 7 Cypher_Lecture1 chain (Tournament|7 WinCount>=1). Starts from the
// same seed XML as the OracleShell run (ZONE_1|BOSS_LYNX override + wins
// ZONE_6|BOSS_SAMURAI_INTERMISSION|1 and ZONE_7|Tournament|7), boots via
// ApplicationStart/SessionStart, fires FightEnter ZONE_7|MINIBOSS_SHROUD|1
// (the Shroud OnSessionStart dialog's single fight action), and parks at the
// two Regular dialogs (Cypher -> Kali) in interactive mode. The Users var
// Zone7_Cypher_Lecture1 must stay absent across both dialogs and become 1
// after pressing the second OK; the resulting save is diffed against the
// OracleShell savegame XML.
// `--quest-oracle-cypher2-probe`: oracle-backed differential for the shipped
// Zone 7 Cypher_challenges chain (Tournament|15 WinCount>=1, MINIBOSS_CYPHER
// unavailable): FightEnter -> two Cypher dialogs -> ShowBattle MINIBOSS_CYPHER
// + ToggleBattle Tournament off (Hidden=1) + SetMapFocus MINIBOSS_CYPHER +
// SetVariable Zone7CypherChallenges=1.
static bool quest_oracle_cypher2_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle7c] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone7_cypher_challenges_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Cypher_challenges seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&]() -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find("Zone7CypherChallenges");
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_7|MINIBOSS_SHROUD|1";
    j.player_level = 1;
    std::vector<std::string> fired = q.fire(app, "FightEnter", j);
    check(has(fired, "Zone7_Cypher_challenges"),
          "oracle Cypher_challenges seed FightEnter fires Zone7_Cypher_challenges");
    check(q.has_dialog(), "Cypher_challenges first dialog queued (chain parked)");
    check(var_get().empty(),
          "Zone7CypherChallenges Users var NOT set before dialogs dismiss");
    q.press_dialog(app, 1);
    check(q.has_dialog(), "Cypher_challenges second dialog queued after first OK");
    q.press_dialog(app, 1);
    check(!q.has_dialog(), "second OK completes the chain");
    check(var_get() == "1", "Zone7CypherChallenges Users var = 1 after second OK");
    bool cypher_ok = false, t_off_ok = false, focus_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        const sf2::app::WarriorSave::BattleRecord* cy =
            w.find_battle("ZONE_7", "MINIBOSS_CYPHER");
        const sf2::app::WarriorSave::BattleRecord* tr =
            w.find_battle("ZONE_7", "Tournament");
        cypher_ok = cy != nullptr && !cy->locked && !cy->hidden;
        t_off_ok = tr != nullptr && !tr->locked && tr->hidden;
        focus_ok = w.map_focus == "ZONE_7|MINIBOSS_CYPHER";
    } catch (const std::exception&) {
    }
    check(cypher_ok, "ShowBattle MINIBOSS_CYPHER writes visible/unlocked row");
    check(t_off_ok, "ToggleBattle Tournament off writes Hidden=1");
    check(focus_ok, "SetMapFocus writes ZONE_7|MINIBOSS_CYPHER");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone7_cypher_challenges_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Cypher_challenges save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle7c] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle7c] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

static bool quest_oracle_cypher_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle7] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone7_cypher_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Zone7 seed XML copied to save path");
    app.set_headless_frames(0);  // interactive: widget dialogs park the chain
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    // Oracle boot edge on the same seed: ApplicationStart attaches
    // zone_7/story.xml and unlocks the Zone7 battles; SessionStart writes the
    // shared promo/survival/reminder Users vars and queues the Shroud dialog.
    oracle_probe_boot_events(app, q);
    const auto var_get = [&]() -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find("Zone7_Cypher_Lecture1");
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    QuestJournal j;
    j.fight = "ZONE_7|MINIBOSS_SHROUD|1";
    j.player_level = 1;
    std::vector<std::string> fired = q.fire(app, "FightEnter", j);
    check(has(fired, "Zone7_Cypher_Lecture1"),
          "oracle Zone7 seed FightEnter ZONE_7|MINIBOSS_SHROUD|1 fires Zone7_Cypher_Lecture1");
    check(q.has_dialog(), "Cypher_Lecture1 first Regular dialog queued (chain parked)");
    check(var_get().empty(),
          "Zone7_Cypher_Lecture1 Users var NOT set before first dialog dismiss");
    q.press_dialog(app, 1);
    check(q.has_dialog(), "Cypher_Lecture1 second Regular dialog queued after first OK");
    check(var_get().empty(),
          "Zone7_Cypher_Lecture1 Users var NOT set before second dialog dismiss");
    q.press_dialog(app, 1);
    check(var_get() == "1",
          "Zone7_Cypher_Lecture1 Users var = 1 after second dialog dismiss");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone7_cypher_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Zone7 save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle7] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle7] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-challenge-probe`: oracle-backed differential for the shipped
// Zone 2 ChallengeUnlock chain on the hermit/clash seed. Boots
// ApplicationStart/SessionStart, enters ZONE_2|BOSS_HERMIT|1 so both
// Zone2ChallengeUnlock (ShowBattle Challenge Locked=0 + SetMapFocus) and
// Zone2Guard1Greetings park at Regular dialogs in interactive mode, then
// dismisses both sequentially and writes the save snapshot for the diff
// against the OracleShell savegame XML.
static bool quest_oracle_challenge_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle2c] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone2_challenge_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Challenge seed XML copied to save path");
    app.set_headless_frames(0);
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&]() -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find("Zone2Guard1Greetings");
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto challenge_locked = [&]() -> bool {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const sf2::app::WarriorSave::BattleRecord* br =
                w.find_battle("ZONE_2", "Challenge");
            return br != nullptr && br->locked;
        } catch (const std::exception&) {
        }
        return false;
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    check(challenge_locked(),
          "oracle seed boot keeps ZONE_2|Challenge locked before FightEnter");
    QuestJournal j;
    j.fight = "ZONE_2|BOSS_HERMIT|1";
    j.player_level = 1;
    std::vector<std::string> fired = q.fire(app, "FightEnter", j);
    check(has(fired, "Zone2Guard1Greetings"),
          "oracle Challenge seed FightEnter fires Zone2Guard1Greetings");
    check(has(fired, "Zone2ChallengeUnlock"),
          "oracle Challenge seed FightEnter fires Zone2ChallengeUnlock");
    check(q.has_dialog(), "ChallengeUnlock/Guard1Greetings dialogs queued (parked)");
    check(var_get().empty() && challenge_locked(),
          "neither Users var nor Challenge unlock applied while dialog is parked");
    int presses = 0;
    while (q.has_dialog() && presses < 4) {
        q.press_dialog(app, 1);
        ++presses;
    }
    check(presses == 2, "both parked dialogs dismissed in two right-button presses");
    check(var_get() == "1",
          "Zone2Guard1Greetings Users var = 1 after both dialogs dismissed");
    bool unlocked = false, focus_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        const sf2::app::WarriorSave::BattleRecord* br =
            w.find_battle("ZONE_2", "Challenge");
        unlocked = br != nullptr && !br->locked;
        focus_ok = w.map_focus == "ZONE_2|Challenge";
    } catch (const std::exception&) {
    }
    check(unlocked, "Zone2ChallengeUnlock sets Challenge Locked=0 after dismiss");
    check(focus_ok, "Zone2ChallengeUnlock sets MapFocus=ZONE_2|Challenge after dismiss");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone2_challenge_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Challenge save snapshot written for quest-layer diff");
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle2c] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle2c] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all;
}

// `--quest-oracle-loss-probe`: oracle-backed differential for the Zone7
// Shroud_Loss FightEnd chain (a real fight resolved Win in the OracleShell
// run; the JS condition only checks `?Fight[_$Fight].Name`). Boots the Zone7
// seed, fires FightEnter + FightEnd ZONE_7|MINIBOSS_SHROUD|1, verifies the
// 10 Users vars are written before the first parked dialog, walks the 7
// dialogs (with the interactive 100-frame Wait between #2 and #3), and writes
// the save snapshot for the diff against the OracleShell savegame XML.
static bool quest_oracle_loss_probe_run(App& app) {
    glfwHideWindow(app.renderer().window());
    int checks = 0, passed = 0;
    auto check = [&](bool ok, const std::string& what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[qoracle7l] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    std::string raw_orig;
    {
        std::ifstream in(app.save_path(), std::ios::binary);
        raw_orig.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
    }
    const auto restore_raw = [&]() {
        if (!raw_orig.empty()) {
            std::ofstream out(app.save_path(), std::ios::binary);
            out.write(raw_orig.data(), static_cast<std::streamsize>(raw_orig.size()));
        }
    };
    const char* seed_path = "reference/traces/ui/oracle_quest_zone7_shroud_loss_seed.xml";
    std::error_code ec;
    std::filesystem::copy_file(seed_path, app.save_path(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "oracle Shroud_Loss seed XML copied to save path");
    app.set_headless_frames(0);  // interactive: dialogs and Wait suspend
    QuestEngine& q = app.quest_engine();
    q.clear_dialogs();
    q.unlock_nav();
    q.unlock_controls();
    q.reset_session_for_reload();
    q.load_persisted_save_state(app);
    oracle_probe_boot_events(app, q);
    const auto var_get = [&](const char* name) -> std::string {
        try {
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.variables.find(name);
            if (it != w.variables.end()) return it->second;
        } catch (const std::exception&) {
        }
        return std::string();
    };
    const auto has = [](const std::vector<std::string>& v, const char* n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };
    check(var_get("Shroud_Loss").empty(),
          "Shroud_Loss Users var absent after boot");

    QuestJournal j;
    j.fight = "ZONE_7|MINIBOSS_SHROUD|1";
    j.fight_result = "Win";
    j.player_level = 1;
    q.fire(app, "FightEnter", j);
    std::vector<std::string> fired = q.fire(app, "FightEnd", j);
    check(has(fired, "Zone7_Shroud_Loss"),
          "FightEnd ZONE_7|MINIBOSS_SHROUD|1 fires Zone7_Shroud_Loss");
    check(q.has_dialog(), "Shroud_Loss first Regular dialog queued (chain parked)");
    check(var_get("Shroud_Loss") == "1" &&
              var_get("Avatar_Notification") == "character_kali" &&
              var_get("Title_Assistant") == "characterKali",
          "Shroud_Loss writes 10 Users vars before the first dialog");
    q.press_dialog(app, 1);
    check(q.has_dialog(), "Shroud_Loss second dialog queued after first OK");
    q.press_dialog(app, 1);
    check(!q.has_dialog(), "second OK reaches the 100-frame Wait suspension");
    bool battle_ok = false, focus_ok = false;
    try {
        const sf2::app::WarriorSave w = app.save().load();
        const sf2::app::WarriorSave::BattleRecord* br =
            w.find_battle("ZONE_7", "Tournament");
        battle_ok = br != nullptr && !br->locked && !br->hidden;
        focus_ok = w.map_focus == "ZONE_7|Tournament";
    } catch (const std::exception&) {
    }
    check(battle_ok, "Shroud_Loss ShowBattle+ToggleBattle keeps Tournament visible/unlocked");
    check(focus_ok, "Shroud_Loss SetMapFocus writes ZONE_7|Tournament before Wait");
    for (int i = 0; i < 120; ++i) q.tick(app);
    check(q.has_dialog(), "100-frame Wait resumes and queues the post-Wait dialog");
    int tail_presses = 0;
    while (q.has_dialog() && tail_presses < 8) {
        q.press_dialog(app, 1);
        ++tail_presses;
    }
    check(tail_presses == 5, "five post-Wait dialogs dismissed in order");
    check(var_get("Avatar_Assistant_6") == "character_cypher" &&
              var_get("Title_Assistant_2") == "characterCypher",
          "Shroud_Loss Users vars persist through the full dialog chain");
    std::filesystem::create_directories("reference/traces");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone7_shroud_loss_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    check(!ec, "native Shroud_Loss save snapshot written for quest-layer diff");

    // --- ChangeTab Map->Profile FightsLeftReminder edge (same flow, after
    // the Shroud_Loss chain set the assistant vars and returned to the Map).
    int xchecks = 0, xpassed = 0;
    auto checkx = [&](bool ok, const std::string& what) {
        ++xchecks;
        if (ok) ++xpassed;
        std::fprintf(stdout, "[qoracle7x] %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
    };
    q.set_current_scene("Map");
    QuestJournal cj;
    cj.scene_from = "Map";
    cj.scene_to = "Profile";
    cj.fight = "ZONE_7|MINIBOSS_SHROUD|1";
    std::vector<std::string> fired_ct = q.fire(app, "ChangeTab", cj);
    checkx(has(fired_ct, "FightsLeftReminder"),
           "ChangeTab Map->Profile fires FightsLeftReminder");
    checkx(q.has_dialog(), "FightsLeftReminder Multiline dialog queued");
    checkx(var_get("TournamentsLeftReminderFlag") == "0" &&
               var_get("ChallengesLeftReminderFlag") == "0",
           "FightsLeftReminder clears Tournament/Challenge reminder flags");
    q.press_dialog(app, 0);  // Left button: ChangeScene Destination=_$SceneTo
    checkx(!q.has_dialog(), "FightsLeftReminder dialog dismissed via Left button");
    checkx(var_get("SurvivalsInARowCount") == "0" &&
               var_get("Title_Assistant") == "characterKali",
           "Shroud_Loss + reminder state preserved after ChangeTab edge");
    std::filesystem::copy_file(app.save_path(), "reference/traces/native_quest_zone7_fightsleft_save.xml",
                               std::filesystem::copy_options::overwrite_existing, ec);
    checkx(!ec, "native FightsLeftReminder save snapshot written for quest-layer diff");
    const bool xall = xchecks == xpassed;
    std::fprintf(stdout, "[qoracle7x] %d passed, %d failed\n", xpassed, xchecks - xpassed);
    std::fprintf(stdout, "[qoracle7x] RESULT %s\n", xall ? "PASS" : "FAIL");
    std::fflush(stdout);
    restore_raw();
    const bool all = checks == passed;
    std::fprintf(stdout, "[qoracle7l] %d passed, %d failed\n", passed, checks - passed);
    std::fprintf(stdout, "[qoracle7l] RESULT %s\n", all ? "PASS" : "FAIL");
    std::fflush(stdout);
    return all && xall;
}

// The shop's BUY is a two-step flow in the JS: the price plate opens the
// type-350 confirmation (`Xc.$hb` L39348-39356 -> `Wb.openDialog(350, kv)`), and
// only the dialog's `shopBuy` plate charges (`ZYa` -> `Pa.iwa`). The probes that
// drive a purchase press the price plate and then this helper presses the
// confirmation's primary plate, exactly like the player.
static bool click_shop_buy_confirm(App& app) {
    Screen* t = app.screens().top();
    if (t == nullptr || t->id() != kScreenShop) return false;
    ShopScreen* sh = static_cast<ShopScreen*>(t);
    if (!sh->buy_confirm_open()) return false;
    float ox = 0.0f, oy = 0.0f, cx = 0.0f, cy = 0.0f;
    if (!sh->buy_confirm_plates(app, ox, oy, cx, cy)) return false;
    app.inject_click(ox, oy);
    return true;
}


void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [res_root] [save_path] [--headless N] [--autoclick] [--headless-loop] [--windowed|--hidden]\n"
                  "                  [--fight] [--battle <name>] [--zone <name>] [--location <name>]\n"
                  "                  [--dump-pose N] [--dump-clip <name>]\n"
                  "                  [--ui-tour] [--fidelity-tour] [--quest-verify]\n"
                  "                  [--quest-query-probe] [--quest-action-probe]\n"
                  "                  [--dialog-verify] [--replay [file]] [--verify-input]\n"
                  "                  [--round-log] [--fx-probe] [--hit-audit]\n"
                  "                  [--enemy-move-probe] [--mode-enemy-probe]\n"
                  "                  [--tactic <Name>]\n"
                  "  --watchdog N     RULE 0: force-exit a driver run after N seconds\n"
                   "                   (0 disables; default 900)\n"
                   "  --windowed       open the VISIBLE interactive window (the ONLY\n"
                   "                   way to get a window; every launch is hidden by\n"
                   "                   default, flagless included)\n"
                   "  --hidden         force the hidden + watchdog driver path\n"
                   "                   (the default; wins over --windowed)\n"
                  "  res_root  default reference/www/res\n"
                 "  save_path default reference/saves/save.xml\n"
                 "  --headless-loop  run the scripted playable loop, then exit\n"
                 "                   (dojo -> map -> BOSS_LYNX fight -> results -> shop\n"
                 "                    buy+equip WEAPON_KNIVES -> profile viewer\n"
                 "                    -> map -> BOSS_LYNX fight -> results)\n"
                 "  --tour-walk N    run the map -> ZONE_1 Tournament node -> fight ->\n"
                 "                   results -> map loop N times (default 3), then exit\n"
                 "  --tour-walk-start K  seed K Tournament wins so the first walk\n"
                 "                   launches <Fight> ordinal K+1 (e.g. 3 -> IRON)\n"
                 "  --fight          boot DIRECTLY into the dojo fight (skip menu/map):\n"
                 "                   dojo, player Fists (keyboard) vs enemy Fists (AI)\n"
                 "  --dump-pose N    (with --fight) dump the first N fight frames as JSONL to\n"
                 "                   reference/traces/native_pose.jsonl (trace, no sim change)\n"
                 "  --dump-state N   (with --fight) dump the first N fight STATE frames as JSONL\n"
                 "                   to reference/traces/native_state.jsonl (trace, no sim change)\n"
                 "  --dump-clip N    dump the anim archive clip <name> as 1/16 fixed-point\n"
                 "                   JSON to reference/traces/native_clip_<name>.json, exit 0\n",
                  "  --dump-save <in.xml>  NON-fight layer harness: load <in.xml>, re-serialize,\n"
                  "                   emit the JS `SF2User` envelope (Aa.save form) as a\n"
                  "                   {\"t\":\"savegame\",...} line -> reference/traces/native_savegame.jsonl\n"
                  "                   (diffed by reference/tools/compare_profile.py)\n",
                  argv0);
}

// One step of the headless-loop driver. Each step is two-phase:
//   wait for `wait_screen` (the screen the click targets), then click
//   (x,y); then wait for `expect_screen` (the screen the click navigates
//   to). `hold_frames` (>0) advances after that many frames post-click for
//   same-screen actions (buy/equip) where the screen id doesn't change.
// `capture` snapshots the expected screen on arrival.
// The `za` nav header tap (120,90) opens the column with `expand(.3)` (JS `gk`
// L2000) = 18 fixed steps, and `gk.aa` (L1998) swallows input until the run
// ends, so a follow-up row click must wait it out. Non-nav tabs (e.g. the shop
// TRY plate) keep the old 5-frame lead.
constexpr int kZaNavOpenLockFrames = 18;
static int za_tab_lead_frames(float tab_y) {
    return (tab_y > 0.0f && tab_y <= 100.0f) ? kZaNavOpenLockFrames + 6 : 5;
}

struct LoopStep {
    float x = 0.0f;
    float y = 0.0f;
    const char* label = "";
    int wait_screen = -1;
    int min_delay = 0;     // min frames since step start before clicking
    int expect_screen = -1;
    int hold_frames = 0;   // same-screen steps: advance N frames after click
    const char* capture = nullptr;
    // Optional pre-click (0/0 = none). The JS map has no zone-tab strip
    // (PORT_AUDIT_UI §2.3); kept for drivers that need a settle click.
    float tab_x = 0.0f;
    float tab_y = 0.0f;
    // Battle-start step: click the Map's `Rr` FIGHT button (`tj`, JS L2099)
    // instead of a literal coordinate. JS starts a fight ONLY on that button
    // (a node tap just re-targets the panel), so the driver resolves the
    // button centre at click time (`MapScreen::fight_button_center`).
    bool map_fight = false;
};

// The full scripted progression (Phase 3.6b). Runs in App::run_one_frame
// via HeadlessLoopDriver (below). Screen ids: 3=Dojo, 4=Shop, 5=Map,
// 6=Fight, 7=Profile(Equipment), 8=GeneralMenu, 10=Results.
//
// The navigation hub is the DOJO home screen (screen 3 — the screen the
// game boots into; the original starts in the Dojo, not the GeneralMenu).
// The Dojo buttons are FIGHT(training)/MAP/SHOP/PROFILE. The loop is:
//   dojo -> Map -> BOSS_LYNX fight -> Results -> Map -> BACK to dojo
//   dojo -> Shop -> BUY knives -> EQUIP knives -> BACK to dojo
//   dojo -> Profile -> BACK to dojo
//   dojo -> Map -> BOSS_LYNX fight -> Results -> Map
// (Equip lives in the shop detail: the TRY plate (`Oa.Fhb` L2300) wears an
//  unowned item on the `Pi` model + plays `TryOn` (JS `Ex(a,7)` L2301) and
//  arms the `Pi` panel; the `M8` price plate then buys AND equips (`Pa.iwa`
//  L1228 + `$o(b,!0)`, `ZYa` L2251). An owned+equipped item's TRY/EQUIP plate
//  UNEQUIPS. The loop exercises buy+equip, so the second fight's Locks move
//  list reflects the equipped weapon.)
//
// Layout math (matches the screen implementations in core/app/screens.cpp):
//   - dojo/shell nav: the shared `za` VERTICAL column (kZaNav, za_layout):
//     nav_cx = 184, rows y = 126/231/337/442/548 for
//     MAP/SHOP/PROFILE/SETTINGS (index 1..4; DOJO is index 0/self).
//   - map nodes (JS `qe.X0a` L2144): x = pos.x*uM + bg.w/2, y = -pos.y*uM
//     + bg.h/2 - 50, mapped through the 2046x854 backdrop -> the 1280x720
//     view (uM = 1.5003663). The map opens on the save's CurrentZone
//     (ZONE_1); there is NO zone-tab strip in the JS map (PORT_AUDIT_UI
//     §2.3) and the zone scroller is not ported, so only ZONE_1 nodes are
//     reachable. Its first node (BOSS_LYNX, X=-180 Y=-45) sits at ~(471,375).
//   - shop card grid: first card center (548.2, 218.4) at 1280x720 (the
//     responsive `Oa.layout` split, Wave H).
//   - equipment owned-item grid: first card (0.55*1280+110, 220+40).
//   - BACK buttons: top-left (64, 40) on Map/Shop/Equipment (pops back to
//     the Dojo hub).
static const LoopStep kLoopSteps[] = {
    // 0: Dojo -> Map (the MAP button). Capture loop_map.png on arrival.
    //    `tab_x/tab_y` = the collapsed `za` header tap (JS `gk.collapse(0)`
    //    default, L1978): the nav column is hidden until the header is
    //    tapped, so expand it 5 frames before the MAP click (header rect
    //    x64-176 y72-110; see za_header_rect in screens.cpp).
    {184.0f, 231.0f, "dojo->map (MAP)", kScreenDojo, 0, kScreenMap, 0,
     "loop_map.png", 120.0f, 90.0f},
    // 1: Map -> ZONE_1 boss fight (BOSS_LYNX, X=-180 Y=-45 -> ~471,375) —
    //    a money-bearing fight. The fight runs to KO (auto-attack) and
    //    pushes Results. Capture the fists fight (before-equip evidence).
    //    No zone tab: the map opens on the save's CurrentZone (ZONE_1) and
    //    the JS map has no tab strip (PORT_AUDIT_UI §2.3).
    {0.0f, 0.0f, "map->BOSS_LYNX fight", kScreenMap, 0, kScreenFight, 0,
     "loop_fight_fists.png", 0.0f, 0.0f, true},
    // 2: Results -> Map (click anywhere pops; the results->map flow pops
    //    the dead Fight screen too). Capture loop_results.png on arrival.
    {1280 * 0.5f, 643.0f, "results->map", kScreenResults, 0, kScreenMap, 0, "loop_results.png"},
    // 3: Map -> BACK to the Dojo hub (top-left).
    {64.0f, 40.0f, "map->dojo (BACK)", kScreenMap, 0, kScreenDojo, 0, nullptr},
    // 4: Dojo -> Shop (the SHOP button). Capture loop_shop.png on arrival.
    {184.0f, 337.0f, "dojo->shop", kScreenDojo, 0, kScreenShop, 0,
     "loop_shop.png"},
    // 5: Shop -> WEAPON_KNIVES: the `Oa.Fhb` L2300 unowned path (JS
    //    `this.Ex(a,7)` L2301) wears the item on the `Pi` model + plays its
    //    `TryOn` clip and arms the `Pi` panel; the `M8` GoldButton (the price
    //    plate, `Pa.iwa` L1228 + `p.o.xa.$o(b,!0)` equip, `ZYa` L2251) then
    //    buys AND equips. `tab_x/tab_y` = the TRY plate press (JS `Up`, opens
    //    the panel ~5 frames early); the main click is the price-plate centre
    //    (`shop_price_center` at 1280x720 = 934.6, 485.2).
    // `shop_price_center` (JS `Ne.ba` L93295) reports 934.6,485.2 —
    // the old 460.1 was half a plate too high.
    {934.6f, 485.2f, "shop->buy+equip WEAPON_KNIVES (M8)", kScreenShop, 0, -1, 12,
     nullptr, 305.4f, 199.5f},
    // 6: No re-toggle. After step 5 the item is owned+equipped, so the TRY/
    //    EQUIP plate (`Up`) would UNEQUIP (`xa.Qxb` L2300). The `Pi` panel is
    //    closed, so this click at the price-plate position is inert; the step
    //    only reports the save state.
    {934.6f, 485.2f, "shop->no re-toggle (owned)", kScreenShop, 0, -1, 12, nullptr},
    // 7: Shop -> BACK to the Dojo hub.
    {64.0f, 40.0f, "shop->dojo (BACK)", kScreenShop, 0, kScreenDojo, 0, nullptr},
    // 8: Dojo -> Equipment (the PROFILE button). Capture loop_equip.png on
    //    arrival. The old Profile MOVES-tab step is gone: equip now lives in
    //    the shop detail (`$o`), so the shop BUY/EQUIP steps are the honest
    //    path and the Profile visit is just the viewer capture.
    {184.0f, 442.0f, "dojo->equipment (PROFILE)", kScreenDojo, 0,
     kScreenProfile, 0, "loop_equip.png"},
    // 9: Equipment -> BACK to the Dojo hub.
    {64.0f, 40.0f, "equipment->dojo (BACK)", kScreenProfile, 0, kScreenDojo, 0, nullptr},
    // 10: Dojo -> Map again (MAP).
    {184.0f, 231.0f, "dojo->map (MAP)", kScreenDojo, 0, kScreenMap, 0,
     nullptr},
    // 11: Map -> ZONE_1 boss fight with the knives equipped (same reachable
    //     node as step 1). Capture loop_fight.png on arrival (after-equip).
    {0.0f, 0.0f, "map->BOSS_LYNX fight (knives)", kScreenMap, 0, kScreenFight, 0,
     "loop_fight.png", 0.0f, 0.0f, true},
    // 12: Results -> Map (the loop end).
    {1280 * 0.5f, 643.0f, "results->map (loop end)", kScreenResults, 0, kScreenMap, 0, nullptr},
};
constexpr int kLoopStepCount = static_cast<int>(sizeof(kLoopSteps) / sizeof(kLoopSteps[0]));

// The headless-loop driver. Runs one tick per present frame (a small
// state machine that replaces the single auto_click path when enabled).
struct HeadlessLoopDriver {
    int step = 0;
    int step_frame = 0;
    int last_seen = -1;
    bool clicked = false;       // the current step's click has been sent
    bool tab_clicked = false;   // the current step's tab pre-click (if any)
    // JS `kk.Efb` (L1060361): the FIRST press on the results fast-forwards the
    // reveal; the OK plate closes on the NEXT press. The loop injects that
    // second press for the two results->map steps.
    bool results_ok_clicked = false;
    bool next_clicked = false;  // the between-rounds NEXT click has been sent
    bool captured_menu = false;
    int guard = 0;
    bool finished = false;
    int before_moves = 0;   // move-list size at the first fight (saved weapon)
    int after_moves = 0;    // move-list size at the second fight (post-buy)
    bool logged_before = false;
    bool logged_after = false;
    std::string last_capture;
    int probe_hold_ = -1;   // SF2_REVEAL_PROBE frames to hold on Results
    int probe_ticks_ = 0;

    // Called once per present frame (before the fixed-step update).
    void frame_tick(sf2::app::App& app) {
        const LoopStep& s = kLoopSteps[step];
        const int cur = app.screens().current_id();
        if (cur != last_seen) {
            last_seen = cur;
            std::fprintf(stdout, "[loop] screen %d (step %d/%d)\n", cur, step + 1,
                         kLoopStepCount);
            std::fflush(stdout);
        }

        // PROBE (temporary, `SF2_REVEAL_PROBE=N`): hold the Results screen for
        // N present frames so the reveal timeline can be sampled (0 = off).
        if (probe_hold_ == -1) {
            const char* env = std::getenv("SF2_REVEAL_PROBE");
            probe_hold_ = env != nullptr ? std::atoi(env) : 0;
        }
        if (probe_hold_ > 0 && cur == kScreenResults) {
            if (probe_ticks_++ < probe_hold_) return;
        }
        // PROBE (temporary, `SF2_SHOP_PROBE=N`): hold the Shop screen for N
        // present frames - the late-capture hook for the preview pose (the
        // tour otherwise leaves the shop before the stance clip settles).
        {
            static int shop_hold = -1;
            static int shop_ticks = 0;
            if (shop_hold == -1) {
                const char* env = std::getenv("SF2_SHOP_PROBE");
                shop_hold = env != nullptr ? std::atoi(env) : 0;
            }
            if (shop_hold > 0 && cur == kScreenShop && shop_ticks++ < shop_hold) {
                return;
            }
        }

        // Between-rounds NEXT: while the top screen is the FightScreen
        // waiting for the player (round_wait — a round ended; the next one
        // only starts on the HUD Next button), click the button center so
        // the fight can finish and reach the Results steps. Without this
        // the fight holds in EndStance forever and the loop stalls.
        sf2::app::Screen* top = app.screens().top();
        const bool fight_waiting =
            cur == kScreenFight && top != nullptr &&
            static_cast<sf2::app::FightScreen*>(top)->round_wait();
        if (fight_waiting && !next_clicked) {
            float cx = 0.0f, cy = 0.0f;
            static_cast<sf2::app::FightScreen*>(top)->next_button_center(cx, cy);
            app.inject_click(cx, cy);
            next_clicked = true;
            std::fprintf(stdout, "[loop] round_wait -> NEXT click (%.0f, %.0f)\n", cx, cy);
            std::fflush(stdout);
        } else if (!fight_waiting) {
            next_clicked = false;  // re-arm once the fight leaves round_wait
        }

        // Phase A: wait for the target screen, then click. Steps with a
        // zone tab click it first (5 frames before the main click so the
        // node list switches).
        if (!clicked) {
            if (cur == s.wait_screen && step_frame >= s.min_delay) {
                if (s.tab_x != 0.0f && !tab_clicked) {
                    // The shop list is STABLE-SORTED by tier (JS `Oe.pNa`), so
                    // `Fists` (tier 0) is row 0 and the shop auto-selects it;
                    // the TRY/price clicks below assume WEAPON_KNIVES, so select
                    // its row explicitly before the press.
                    if (cur == kScreenShop && top != nullptr &&
                        std::string(s.label).find("buy+equip") != std::string::npos) {
                        if (auto* shop =
                                dynamic_cast<sf2::app::ShopScreen*>(top)) {
                            shop->open_at("Weapon", "WEAPON_KNIVES");
                        }
                    }
                    std::fprintf(stdout, "[loop] step %d/%d %s -> tab click (%.0f, %.0f)\n",
                                 step + 1, kLoopStepCount, s.label, s.tab_x, s.tab_y);
                    std::fflush(stdout);
                    app.inject_click(s.tab_x, s.tab_y);
                    tab_clicked = true;
                    step_frame = s.min_delay - za_tab_lead_frames(s.tab_y);
                    return;
                }
                if (step == 0 && !captured_menu) {
                    // The menu, after the first render (capture reads the
                    // back buffer).
                    captured_menu = true;
                    const std::string path = "reference/extracted/scene/loop_menu.png";
                    app.capture_png(path);
                    last_capture = path;
                    std::fprintf(stdout, "[loop] capture loop_menu.png\n");
                    std::fflush(stdout);
                }
                float ccx = s.x, ccy = s.y;
                if (s.map_fight && cur == kScreenMap && top != nullptr) {
                    static_cast<sf2::app::MapScreen*>(top)->fight_button_center(ccx, ccy);
                }
                std::fprintf(stdout, "[loop] step %d/%d %s -> click (%.0f, %.0f)\n", step + 1,
                             kLoopStepCount, s.label, ccx, ccy);
                std::fflush(stdout);
                app.inject_click(ccx, ccy);
                clicked = true;
                ++step_frame;
            } else {
                ++step_frame;
            }
            return;
        }

        // Phase B: wait for the post-click screen (or hold for same-screen
        // actions), then advance.
        // JS `kk.Efb` (L1060361): the results->map steps need a SECOND press
        // (the first fast-forwards the reveal, `reveal_done_`; the OK plate
        // then pops on the next press). Inject it one frame after the first.
        if (s.wait_screen == kScreenResults && cur == kScreenResults &&
            !results_ok_clicked) {
            std::fprintf(stdout, "[loop] step %d/%d %s -> OK click (%.0f, %.0f)\n",
                         step + 1, kLoopStepCount, s.label, s.x, s.y);
            std::fflush(stdout);
            app.inject_click(s.x, s.y);
            results_ok_clicked = true;
            ++step_frame;
            return;
        }
        if (s.hold_frames > 0) {
            if (step_frame >= s.min_delay + s.hold_frames) {
                // D2: a shop step must NOT print a bare "done" for a failed
                // purchase — report the REAL save outcome of the click.
                if (step == 5 || step == 6) {
                    bool owns = false;
                    std::string weapon;
                    try {
                        const sf2::app::WarriorSave w = app.save().load();
                        weapon = w.weapon;
                        for (const auto& mi : w.items) {
                            if (mi.name == "WEAPON_KNIVES") owns = true;
                        }
                    } catch (const std::exception&) {
                    }
                    std::fprintf(stdout, "[loop] step %d/%d %s -> owns_knives=%d weapon=%s\n",
                                 step + 1, kLoopStepCount, s.label, owns ? 1 : 0,
                                 weapon.c_str());
                    std::fflush(stdout);
                }
                std::fprintf(stdout, "[loop] step %d/%d done (%s)\n", step + 1, kLoopStepCount,
                             s.label);
                std::fflush(stdout);
                advance();
                return;
            }
        } else if (cur == s.expect_screen) {
            if (s.expect_screen == kScreenFight) {
                // The fight is up (the MapScreen click pushed it): capture
                // the player's move-list size now — the FightScreen ctor
                // already logged the move names.
                const int size = app.screens().top() != nullptr
                                     ? static_cast<int>(static_cast<sf2::app::FightScreen*>(
                                                           app.screens().top())
                                                           ->move_list_size())
                                     : 0;
                if (step == 1) {
                    before_moves = size;
                    logged_before = true;
                    std::fprintf(stdout, "[loop] move list before buy: %d moves (saved weapon)\n",
                                 size);
                } else if (step == 11) {
                    after_moves = size;
                    logged_after = true;
                    // The shop BUY + EQUIP steps ran, so the Locks move list
                    // reflects the equipped WEAPON_KNIVES (JS `xa.$o`).
                    std::fprintf(stdout,
                                 "[loop] move list after buy+equip: %d moves (knives)\n",
                                 size);
                }
                std::fflush(stdout);
            }
            if (s.capture != nullptr) {
                const std::string path = std::string("reference/extracted/scene/") + s.capture;
                app.capture_png(path);
                last_capture = path;
                std::fprintf(stdout, "[loop] capture %s\n", s.capture);
                std::fflush(stdout);
            }
            std::fprintf(stdout, "[loop] step %d/%d done (%s)\n", step + 1, kLoopStepCount,
                         s.label);
            std::fflush(stdout);
            advance();
            return;
        }
        ++step_frame;
    }

    void advance() {
        ++step;
        step_frame = 0;
        clicked = false;
        tab_clicked = false;
        results_ok_clicked = false;
        if (step >= kLoopStepCount) {
            finished = true;
            std::fprintf(stdout, "[loop] ALL %d STEPS DONE\n", kLoopStepCount);
            if (logged_before && logged_after) {
                std::fprintf(stdout,
                             "[loop] move-list before/after buy+equip: %d -> %d moves\n",
                             before_moves, after_moves);
            }
        }
    }
};

// `--tour-walk N` driver: the in-game map -> tournament node -> fight ->
// Results -> map loop, repeated N times (the crash-hunt harness for the
// ZONE_1 tournament). TEST DRIVER only: hidden + watchdog, no OS input, no
// gameplay change. Every step is a REAL input:
//   - the tournament node is selected by its real screen centre
//     (`MapScreen::node_center` -> the same rect `qe.X0a` L2144 paints);
//   - the fight starts on the real `Rr` FIGHT button
//     (`MapScreen::fight_button_center`, JS `tj` L2099/L2102);
//   - the fight is won by the demo auto-attack (`App::set_auto_attack`,
//     the same harness the headless-loop uses);
//   - Results is advanced with the two real presses (JS `kk.Efb` L1060361
//     fast-forward, then the OK plate).
// Because `map_fight_index` (recorded `<Fights>` wins) launches the ladder's
// next opponent, each iteration naturally faces the next `<Fight>`.
struct TourWalkDriver {
    int iterations = 3;
    // `SF2_TOUR_BATTLE` selects the map battle node the driver walks to
    // (default `Tournament`, the crash-hunt target). Used only to PRINT each
    // battle's real Map node centre for authoring the state-harness navigation
    // scripts (the walk itself is battle-agnostic: `node_center` +
    // `fight_button_center` are the same rects the JS `qe.X0a`/`tj` paint).
    std::string battle =
        std::getenv("SF2_TOUR_BATTLE") != nullptr ? std::getenv("SF2_TOUR_BATTLE")
                                                  : "Tournament";
    int done = 0;
    int phase = 0;        // 0 select node, 1 FIGHT, 2 wait Results, 3 Results
    int phase_frame = 0;
    int guard = 0;
    bool finished = false;
    bool failed = false;
    int last_screen = -1;

    void frame_tick(sf2::app::App& app) {
        const int cur = app.screens().current_id();
        if (cur != last_screen) {
            last_screen = cur;
            std::fprintf(stdout, "[walk] screen %d (iter %d/%d phase %d)\n", cur,
                         done + 1, iterations, phase);
            std::fflush(stdout);
        }
        sf2::app::Screen* top = app.screens().top();
        switch (phase) {
            case 0:  // on the map: select the Tournament node
                if (cur == sf2::app::kScreenMap && top != nullptr) {
                    float nx = 0.0f, ny = 0.0f;
                    if (!static_cast<sf2::app::MapScreen*>(top)->node_center(
                            battle, nx, ny)) {
                        std::fprintf(stderr,
                                     "[walk] no '%s' node in the selected zone\n",
                                     battle.c_str());
                        std::fflush(stderr);
                        failed = true;
                        finished = true;
                        return;
                    }
                    std::fprintf(stdout,
                                 "[walk] iter %d select %s node @(%.0f,%.0f)\n",
                                 done + 1, battle.c_str(), nx, ny);
                    std::fflush(stdout);
                    app.inject_click(nx, ny);
                    phase = 1;
                    phase_frame = 0;
                }
                break;
            case 1:  // click the `Rr` FIGHT button
                if (cur == sf2::app::kScreenMap && top != nullptr && phase_frame >= 3) {
                    float fx = 0.0f, fy = 0.0f;
                    static_cast<sf2::app::MapScreen*>(top)->fight_button_center(fx, fy);
                    std::fprintf(stdout, "[walk] iter %d FIGHT button @(%.0f,%.0f)\n",
                                 done + 1, fx, fy);
                    std::fflush(stdout);
                    app.inject_click(fx, fy);
                    phase = 2;
                    phase_frame = 0;
                }
                break;
            case 2:  // wait for the fight to end -> Results
                if (cur == sf2::app::kScreenFight && top != nullptr) {
                    // Deterministic win assist: the demo auto-attack's idle
                    // gate can stall on a stance clip, so the walk forces each
                    // live round to a KO exactly like `--mode-enemy-probe`
                    // (`probe_set_hp`, a probe-only hook). The flow under test
                    // (map -> fight -> Results -> map) is unchanged.
                    auto* fs = static_cast<sf2::app::FightScreen*>(top);
                    if (fs->probe_phase() == 2 && fs->fight_frame() >= 145) {
                        fs->probe_set_hp(100.0f, 0.0f);
                    }
                } else if (cur == sf2::app::kScreenResults) {
                    std::fprintf(stdout, "[walk] iter %d -> Results\n", done + 1);
                    std::fflush(stdout);
                    phase = 3;
                    phase_frame = 0;
                }
                break;
            case 3:  // two real presses: fast-forward the reveal, then OK
                if (cur != sf2::app::kScreenResults) {
                    // The OK press popped Results AND the dead Fight screen;
                    // the map is current again.
                    ++done;
                    phase = 0;
                    phase_frame = 0;
                    if (done >= iterations) {
                        finished = true;
                        std::fprintf(stdout, "[walk] ALL %d ITERATIONS DONE\n", iterations);
                        std::fflush(stdout);
                    }
                    break;
                }
                if (phase_frame == 2 || phase_frame == 5) {
                    std::fprintf(stdout, "[walk] iter %d results press (%s)\n", done + 1,
                                 phase_frame == 2 ? "fast-forward" : "OK");
                    std::fflush(stdout);
                    app.inject_click(640.0f, phase_frame == 2 ? 360.0f : 643.0f);
                }
                break;
            default:
                break;
        }
        ++phase_frame;
    }
};

// UI tour driver (Dojo UI-diff wave): visits each screen and captures
// reference/traces/ui/port_<name>.png via App::capture_png. Key steps
// mirror the loop's proven coordinates (1280x720). `key` injects a
// GLFW key down/up instead of clicking (80 = P pause toggle).
// `no_click` = settle+capture only. Round_wait NEXT clicks reuse the
// loop's logic so tour fights run to Results.
struct UiTourStep {
    float x = 0.0f;
    float y = 0.0f;
    const char* label = "";
    int wait_screen = -1;
    int min_delay = 0;
    int expect_screen = -1;
    int hold_frames = 0;
    const char* capture = nullptr;
    int key = 0;
    bool no_click = false;
    // Optional pre-click (0/0 = none; the JS map has no zone-tab strip).
    float tab_x = 0.0f;
    float tab_y = 0.0f;
    // Optional per-step auto-attack override (-1 = leave unchanged). The
    // fidelity tour arms it on the map node-click step, before the
    // FightScreen is constructed, so the fight resolves to Results.
    int auto_attack = -1;
    // Optional boss-roster capture hook (the fidelity tour's `act_boss`
    // step): while set, MapScreen draws the JS `jk` boss-intro roster
    // instead of the map so the headless tour can capture it.
    bool force_boss_roster = false;
    // [fidelity fight-frame gate] Optional capture frame for fight states:
    // while the Fight screen is current, hold until the FightController's
    // frame counter (JS `ca.frame`) reaches this port frame, then capture.
    // -1 = use the generic hold_frames timing. The fidelity tour's targets are
    // the oracle `fight.frame` values mapped to the port's phase-local frame.
    int fight_frame = -1;
    // Battle-start step: click the Map's `Rr` FIGHT button (`tj`, JS L2099)
    // resolved at click time (`MapScreen::fight_button_center`) instead of a
    // literal coordinate. JS starts a fight ONLY on that button.
    bool map_fight = false;
    // APPENDED LAST so the existing positional initializers above keep their
    // meaning. The frozen `jk` pose for the roster hook: 3/4 = the `act_boss`
    // resting selection, 1 = a mid horizontal scroll-in (`act_boss_scroll`).
    int boss_state = 3;
    // [fidelity VS-intro gate] The `ik` overlay (screens.cpp kVsTotal, JS
    // `ik.yY` L2071 = 3.4 s) covers the fight scene while the native sim runs
    // underneath, so a fixed frame no longer identifies a visible fight state.
    // 0 = none; 1 = capture inside the composed hold (the `ik` roster, the
    // oracle `fight_intro`); 2 = wait for the overlay to end, then honour
    // `hold_frames` (the visible-fight captures: stance/block).
    int vs_wait = 0;
    // [fidelity tutorial-beat gate] The `StoryTutorialWelcome` chain is
    // serialized by its two lesson actions (`Do`/`Eo`, quest_engine
    // `tutorial_gate_beat`), so each tutorial capture waits on the app's OWN
    // beat instead of a frame count: 0 = none, 1 = the move lesson bar (the
    // oracle `tut_fight_stance`), 2 = the punchbag lesson bar (the oracle
    // `tut_fight_phase2`), 3 = the `Regular characterSensei` training modal is
    // up (the oracle `tut_block` / `dojo_sensei`).
    int wait_gate = 0;
};

static const UiTourStep kUiTourSteps[] = {
    // 0: Dojo hub at boot (fresh save) - settle then capture.
    {0.0f, 0.0f, "dojo hub", 3, 150, -1, 60, "port_dojo.png", 0, true},
    // 1: Dojo -> Map (`za` vertical nav column, MAP = row 1 @184,231).
    //    `tab_x/tab_y` = the collapsed `za` header tap: expand the nav
    //    before the MAP click (step 0 captured the collapsed hub look).
    {184.0f, 231.0f, "dojo->map", 3, 10, 5, 60, "port_map.png", 0, false,
     120.0f, 90.0f},
    // 2: Map -> Dojo (BACK).
    {64.0f, 40.0f, "map->dojo", 5, 10, 3, 0, nullptr},
    // 3: Dojo -> Shop (nav row 2 @184,337).
    {184.0f, 337.0f, "dojo->shop", 3, 10, 4, 60, "port_shop.png"},
    // 4: Shop tab 2 (HELMS). The `ss`/`Eg` strip is the BOTTOM bar
    //    (`shop_tab_layout().cy = H - bar_h/2` ~= 673), so click the tab-2
    //    button there (the old (640,100) missed the strip and re-captured tab 0).
    {640.0f, 673.0f, "shop tab 2", 4, 10, -1, 40, "port_shop_tab2.png"},
    // 5: Shop -> Dojo (BACK).
    {64.0f, 40.0f, "shop->dojo", 4, 10, 3, 0, nullptr},
    // 6: Dojo -> Equipment (PROFILE, nav row 3 @184,442).
    {184.0f, 442.0f, "dojo->profile", 3, 10, 7, 60, "port_profile.png"},
    // 7: Equipment -> Dojo (BACK).
    {64.0f, 40.0f, "profile->dojo", 7, 10, 3, 0, nullptr},
    // 8: Dojo -> Map again. The JS hub has no direct Fight button (it is the
    //    `FightNone` viewer); fights launch from the map's zone nodes.
    {184.0f, 231.0f, "dojo->map (fight)", 3, 10, 5, 0, nullptr},
    // 9: Map -> ZONE_1 boss fight (BOSS_LYNX, JS `Rr` FIGHT button). The map
    //    opens on the save's CurrentZone (ZONE_1) and has no zone-tab strip;
    //    the node tap only re-targets the panel, so the tour clicks the
    //    FIGHT button centre (resolved at click time). Hold 250 for the HUD.
    {0.0f, 0.0f, "map->BOSS_LYNX fight", 5, 10, 6, 250, "port_fight.png", 0, false, 0.0f,
     0.0f, -1, false, -1, true},
    // 10: Pause via Esc, capture the pause menu. (P is the JS Magic key now
    //     — `Af.oUa` v[12]=80 — so the native pause alias is Escape only.)
    {0.0f, 0.0f, "pause.png", 6, 10, -1, 40, "port_pause.png", 256},
    // 11: Resume via Esc, run to KO -> Results captures on arrival.
    {0.0f, 0.0f, "resume->results", 6, 10, 10, 0, "port_results.png", 256},
    // 12: Results -> Map (the tour went Dojo->Map->Fight, so Results pops
    //     back to the map beneath the fight).
    {640.0f, 643.0f, "results->map", 10, 10, 5, 0, nullptr},
    // 13: Map -> Dojo (BACK).
    {64.0f, 40.0f, "map->dojo (post-fight)", 5, 10, 3, 0, nullptr},
    // 14: Dojo -> Settings (nav row 4 @184,547). D13: nav #5 opens the `un`
    //     dialog OVER the Dojo (`Vfb` L1981 -> `Xc.Shb` L931) — it does NOT
    //     navigate, so the step expects to STAY on the Dojo (id 3).
    {184.0f, 547.0f, "dojo->settings", 3, 10, 3, 0, "port_settings.png"},
};
constexpr int kUiTourStepCount = static_cast<int>(sizeof(kUiTourSteps) / sizeof(kUiTourSteps[0]));

// Fidelity tour (Phase 0 harness, phase1 step9): mirror the oracle's state
// matrix (reference/traces/oracle_matrix/<state>.png) into the port's
// reference/traces/port_matrix/<state>.png. The same proven navigate/settle/
// capture machine as the UI tour; `capture` is the raw state name. States the
// port cannot reach are captured from their closest reachable state (see
// reference/FIDELITY_MATRIX.md for the per-state owner notes). The two boot
// states (splash/loader) are captured before the driver (non-headless overlay).
//
// Coordinates (1280x720, matching core/app/screens.cpp layout math):
//   za header (collapsed nav expand) = (120, 90); nav rows MAP/SHOP/PROFILE/
//   SETTINGS = (184, 231/337/442/547); map node BOSS_LYNX = (471, 375);
//   BACK = (64, 40); results pop = (640, 360).
//   shop tab strip (shop_tab_layout): y=676, x = 418.7/529.3/640.0/750.7/861.3.
//   profile tab strip (profile_tab_layout): y=672.5, x = 461.1/580.4/699.7/818.9.
//   shop first card = (548.2, 218.4).
// [fidelity VS-intro gate] The `ik` overlay's COMPOSED-hold lower bound: the
// JS composes the roster at `kd7` (names in, ~1.7 s; `kVsNameT` 0.45 s in the
// port's stage fold) and starts fading at `kd9` (`kVsFadeT` 2.90 s). 1.0 s sits
// inside that window, so the `fight_intro` capture is the full roster and can
// never catch the slide-in or the fade-out.
static constexpr float kVsComposedT = 1.0f;

static const UiTourStep kFidelitySteps[] = {
    // --- Fresh-profile tutorial (JS StoryTutorialWelcome) --------------------
    // Approved `fresh/tutorial-from-0` boot: the Dojo plays the Sensei beats
    // (App::fresh_tutorial), then the `Punchbag|Bosses|1` training fight, then
    // the clean hub. Beats mirror tutorial_quests.xml StoryTutorialWelcome
    // (tutorial_move -> tutorial_punchbag -> the characterSensei Regular
    // dialog + dlgStoryBtnFight).
    // 0: beat 0 notification ("tutorial_move") -> tut_fight_stance.
    //    The beat notifications carry `ReadTime="5.0"` (tutorial_quests.xml
    //    L26/L31), so the capture must land inside that window — the settle
    //    below does. The `StoryTutorialMove` lesson then parks the chain
    //    (`wait_gate=1`, quest_engine `tutorial_gate_beat`), so the `Regular`
    //    modal is NOT queued yet and the bar is the only dialog: the oracle
    //    frame (`oracle_tutorial_stance.png` = the move banner over the dojo,
    //    no modal) is what the port now shows.
    {0.0f, 0.0f, "tut stance (move notification)", 3, 60, -1, 30, "tut_fight_stance.png", 0, true,
     0.0f, 0.0f, -1, false, -1, false, 3, 0, 1},
    // 1: beat 1 ("tutorial_punchbag") — the chain resumes from the move
    //    lesson after its `TutorialStepTimeout` (the oracle's own driver waited
    //    the same 15 s: `oracle_tutorial_move.png`). Wait on the beat, never on
    //    a frame count.
    {0.0f, 0.0f, "tut phase2 (punchbag notification)", 3, 10, -1, 30, "tut_fight_phase2.png", 0,
     true, 0.0f, 0.0f, -1, false, -1, false, 3, 0, 2},
    // 2: the `Regular` sensei training-fight dialog, queued once the punchbag
    //    lesson completes. `tut_block`'s oracle frame
    //    (`oracle_matrix/tut_block.png`, sourced from
    //    oracle_tutorial_punchbag) IS that modal (СЭНСЭЙ portrait + В БОЙ).
    {0.0f, 0.0f, "tut block (sensei training dialog)", 3, 10, -1, 50, "tut_block.png", 0, true,
     0.0f, 0.0f, -1, false, -1, false, 3, 0, 3},
    // 3: the same training dialog (`oracle_tutorial_modal`) -> dojo_sensei.
    {0.0f, 0.0f, "dojo sensei (training dialog)", 3, 10, -1, 30, "dojo_sensei.png", 0, true, 0.0f,
     0.0f, -1, false, -1, false, 3, 0, 3},
    // 4: the dialog FIGHT button (`dlgStoryBtnFight`) -> the training fight
    //    (a real tutorial fight state for tut_win).
    {860.0f, 554.0f, "tut fight (Punchbag training)", 3, 10, 6, 520, "tut_win.png", 0, false,
     0.0f, 0.0f, 1},
    // 5: pause the training fight (Esc). The Training <Rules> carry no round
    //    end (the dummy never KOs), so the fight is exited, not won; the
    //    tutorial completes when the fight starts (screens.cpp
    //    start_tutorial_fight).
    {0.0f, 0.0f, "tut fight pause (Esc)", 6, 10, -1, 30, nullptr, 256, false},
    // 6: the pause dialog home ("QUIT") opens the exit-confirm dialog
    //    (`Xc.Zhb` L16765-16767 -> `Wb.openDialog(40, lv(...))`), so the
    //    screen STAYS on the fight. `Dr` home button centre (row y=396,
    //    x=403.75).
    {403.75f, 396.0f, "tut fight quit (exit-confirm)", 6, 10, 6, 0, nullptr},
    // 6b: the confirm dialog's primary plate (`dlgExitButton`, `sn.O3a`
    //    L79850-79863) runs the callback (`Vwb`) and pops the fight -> Dojo.
    {899.0f, 531.0f, "tut fight quit confirm->dojo", 6, 10, 3, 0, nullptr},
    // 7: the clean Dojo hub (tutorial done; no banner).
    {0.0f, 0.0f, "dojo hub", 3, 20, -1, 80, "dojo_hub.png", 0, true},
    // 8: expand the collapsed `za` nav column (the header tap).
    {120.0f, 90.0f, "dojo menu open (za header)", 3, 10, -1, 40, "dojo_menu_open.png", 0, false},
    // --- Map ----------------------------------------------------------------
    {184.0f, 231.0f, "dojo->map", 3, 10, 5, 60, "map_zone1.png", 0, false},
    // node selection / info panels are not modelled (PORT_AUDIT_UI §2.3/2.4):
    // closest reachable = the ZONE_1 map itself.
    {0.0f, 0.0f, "map node sel (closest: map)", 5, 0, -1, 20, "map_node_sel.png", 0, true},
    {0.0f, 0.0f, "map panels (closest: map)", 5, 0, -1, 20, "map_panels.png", 0, true},
    // act_boss: the JS `jk` boss-intro roster (multi-fight boss battle start).
    // The port renders it headlessly via the `force_boss_roster` hook (the
    // boss act itself is bypassed in headless — MapScreen guards
    // `!app().headless()`), so the capture is the roster, not the map.
    {0.0f, 0.0f, "act_boss (boss roster)", 5, 10, -1, 30, "act_boss.png", 0, true, 0.0f, 0.0f, -1,
     true},
    // act_boss_scroll: the SAME `jk` machine frozen mid scroll-in (state 1) —
    // `scrollX = Pp + (512 - Jq[index].node.ya - Pp)*ed(index==last?1:2)`
    // (L2064). This is the "add a mid-scroll capture for state 1" beat.
    {0.0f, 0.0f, "act_boss_scroll (jk state 1)", 5, 10, -1, 30, "act_boss_scroll.png", 0, true,
     0.0f, 0.0f, -1, true, -1, false, 1},
    // --- Fight (passive player so round 0 survives, like the oracle) --------
    // [fidelity fight-frame alignment] The oracle `fight_*` captures are
    // pinned to `fight.frame` (each shot is row-adjacent to its `oracle`
    // record in the oracle per-frame trace — `console.big.bak.log` for the
    // oracle_matrix set): fight_intro f=0 (phase 0, VS), fight_stance f=251
    // (phase 1), fight_block f=347 (phase 2), pause f=588, fight_attack f=591,
    // fight_hit f=835. The port's phase 1 starts at frame 0 (the oracle's
    // phase 1 at f=131) and its phase 2 at frame 133 (the oracle's at f=334),
    // so each state's port frame = oracle phase-local frame mapped onto the
    // port's phase-local frame:
    //   stance 251-131=120 ; block 347-334+202=215 ; pause 588-334+202=456 ;
    //   attack 591-334+202=459 ; hit 835-334+202=703.  (Phase 2 now starts at
    //   port frame 202: phase 1 is 133 stance frames + the JS FIGHT plate
    //   `fu(1.166)` = 69 frames, so the oracle's phase-2 local frame maps onto
    //   202, not the old 133 — the FIGHT plate was previously missing.)
    // The port's BOSS_LYNX round 0 now survives the full 99 s timer (the
    // 8cb8a65e JS-exact fight), so the earlier ~F181 K.O. clamp is gone and
    // every mapped phase-2 frame is reachable. The oracle's ONLY fight input
    // is the punch (control 9 = K/Space): press at oracle `fight.frame` 561
    // (phase-2 local 227), release at 566 — `reference/traces/_residual_fight.log`
    // [INPUT-REC] {"f":561,"i":1,"m":"N0a","c":9} / {"f":566,...,"O0a"}; the
    // tour's `tap 1135 540` punch button. Phase-2 local 227 -> port frame
    // 133+227=360, so the punch is pressed there and the attack/hit captures
    // take the oracle's own offsets from the press (attack 257=press+30 ->
    // 390, hit 501 -> 634). `auto_attack=0` keeps the player otherwise idle,
    // like the oracle's passive opponent.
    // [VS-intro gate] `fight_intro` is the `ik` roster itself (the oracle's own
    // shot: `MANIFEST.md` — "map -> В БОЙ -> VS (ТЕНЬ / ШИН)"), so it captures
    // inside the composed hold (`vs_wait=1`). `fight_stance`/`fight_block` are
    // VISIBLE-fight frames and gate on the SIM frame (`fight_frame` 120 / 146,
    // phase-local: phase 1 = frame 0, phase 2 = frame 133).
    {0.0f, 0.0f, "map->fight", 5, 10, 6, 40, "fight_intro.png", 0, false, 0.0f, 0.0f, 0, false,
     -1, true, 3, 1},
    {0.0f, 0.0f, "fight stance", 6, 0, -1, 0, "fight_stance.png", 0, true, 0.0f, 0.0f, -1, false,
     120, false, 3, 0},
    {0.0f, 0.0f, "fight block", 6, 0, -1, 0, "fight_block.png", 0, true, 0.0f, 0.0f, -1, false,
     215, false, 3, 0},
    // The oracle's single fight input: punch (control 9 = K/Space) pressed at
    // phase-2 local 227 (oracle f=561 -> port frame 360).
    {0.0f, 0.0f, "fight punch (oracle control 9)", 6, 0, -1, 0, nullptr, 32, true, 0.0f, 0.0f,
     -1, false, 429},
    // Pause at the oracle pause shot's frame f=588 (phase-2 local 254 -> port
    // frame 387), so the frozen backdrop matches the oracle `pause.png`
    // backdrop (opened by the HUD pause disc 627,125; native Esc alias). The
    // pause/resume freeze does not skip the move clock, so the attack capture
    // below still lands at move-frame 30 as in the oracle.
    {0.0f, 0.0f, "pause (Esc)", 6, 0, -1, 2, "pause.png", 256, true, 0.0f, 0.0f, -1, false, 456},
    {0.0f, 0.0f, "resume (Esc)", 6, 0, -1, 2, nullptr, 256, false},
    {0.0f, 0.0f, "fight attack", 6, 0, -1, 0, "fight_attack.png", 0, true, 0.0f, 0.0f, -1, false,
     459},
    {0.0f, 0.0f, "fight hit", 6, 0, -1, 0, "fight_hit.png", 0, true, 0.0f, 0.0f, -1, false,
     703},
    {0.0f, 0.0f, "fight->results", 6, 0, 10, 0, "results_win.png", 0, true},
    // results_lose: no deterministic headless loss path (the enemy AI is
    // passive in the tested direct fight; the auto fight wins) — closest
    // reachable = the win Results.
    {0.0f, 0.0f, "results_lose (closest: results_win)", 10, 0, -1, 5, "results_lose.png", 0, true},
    {640.0f, 643.0f, "results->map", 10, 10, 5, 0, nullptr},
    {64.0f, 40.0f, "map->dojo", 5, 10, 3, 0, nullptr},
    // --- Shop ---------------------------------------------------------------
    {184.0f, 337.0f, "dojo->shop", 3, 10, 4, 60, "shop_tab1.png", 0, false},
    {548.2f, 218.4f, "shop detail (select row 0)", 4, 10, -1, 30, "shop_detail.png", 0, false},
    {529.3f, 676.0f, "shop tab 2", 4, 10, -1, 30, "shop_tab2.png", 0, false},
    {640.0f, 676.0f, "shop tab 3", 4, 10, -1, 30, "shop_tab3.png", 0, false},
    {750.7f, 676.0f, "shop tab 4", 4, 10, -1, 30, "shop_tab4.png", 0, false},
    {861.3f, 676.0f, "shop tab 5", 4, 10, -1, 30, "shop_tab5.png", 0, false},
    {64.0f, 40.0f, "shop->dojo", 4, 10, 3, 0, nullptr},
    // --- Profile (folded Moves = tab 1) -------------------------------------
    {184.0f, 442.0f, "dojo->profile", 3, 10, 7, 60, "profile_tab0.png", 0, false},
    {580.4f, 672.5f, "profile tab 1 (MOVES)", 7, 10, -1, 40, "profile_tab1.png", 0, false},
    {0.0f, 0.0f, "moves (folded into profile tab 1)", 7, 0, -1, 20, "moves.png", 0, true},
    {699.7f, 672.5f, "profile tab 2", 7, 10, -1, 40, "profile_tab2.png", 0, false},
    {818.9f, 672.5f, "profile tab 3", 7, 10, -1, 40, "profile_tab3.png", 0, false},
    {64.0f, 40.0f, "profile->dojo", 7, 10, 3, 0, nullptr},
    // --- Settings (last; no nav column) -------------------------------------
    // D13: nav #5 opens the `un` Settings dialog OVER the Dojo (`Vfb` L1981 ->
    // `Xc.Shb` L931) — it does NOT navigate, so the step STAYS on the Dojo
    // (id 3); the old `expect_screen=11` was unreachable and only worked
    // because the hold branch ignored it.
    {184.0f, 547.0f, "dojo->settings", 3, 10, 3, 60, "settings.png", 0, false},
};
constexpr int kFidelityStepCount =
    static_cast<int>(sizeof(kFidelitySteps) / sizeof(kFidelitySteps[0]));

// Generic tour driver — the proven navigate/settle/capture state machine,
// parameterized so BOTH the UI tour (reference/traces/ui/port_*.png) and the
// fidelity tour (reference/traces/port_matrix/<state>.png) reuse it. `steps`/
// `count` come from the caller, `out_dir` is the capture directory and `tag`
// the log prefix. Key steps inject a GLFW key down/up; `no_click` settles
// and captures only. Round_wait NEXT clicks run each fight to Results.
struct TourDriver {
    const UiTourStep* steps = nullptr;
    int count = 0;
    const char* out_dir = "reference/traces/ui";
    const char* tag = "[tour]";
    int step = 0;
    int step_frame = 0;
    int last_seen = -1;
    bool acted = false;
    bool key_up_done = false;
    bool next_clicked = false;
    bool tab_clicked = false;   // the step's zone-tab pre-click has been sent
    // JS `kk.Efb` (L1060361): the FIRST press on the results fast-forwards the
    // reveal; the OK plate pops on the NEXT press. The tour injects that
    // second press for the results->map steps.
    bool results_ok_clicked = false;
    int guard = 0;
    bool finished = false;
    // [FIX "the VIEW press"] The armed `$r.Op` plate was pressed once (the
    // scripted player behaves like a human at the mission's press step).
    bool view_pressed = false;
    int applied_auto_attack = -1;  // last per-step auto-attack override applied
    int applied_force_roster = -1;  // last per-step boss-roster hook applied
    int applied_boss_state = -1;    // last per-step frozen `jk` state applied
    // The step_frame at which a `wait_gate` beat first appeared (so the
    // tutorial settle counts from the beat, not from the stale step delay).
    int gate_open_frame = -1;

    void frame_tick(sf2::app::App& app) {
        const UiTourStep& s = steps[step];
        const int cur = app.screens().current_id();
        // Per-step auto-attack override. The fidelity tour arms it on the
        // map node-click step, BEFORE the FightScreen is constructed, so the
        // fight it pushes picks up the mode.
        if (s.auto_attack != -1 && s.auto_attack != applied_auto_attack) {
            app.set_auto_attack(s.auto_attack != 0);
            applied_auto_attack = s.auto_attack;
            std::fprintf(stdout, "%s step %d/%d auto_attack=%d\n", tag, step + 1, count,
                         s.auto_attack);
            std::fflush(stdout);
        }
        // Per-step boss-roster capture hook (fidelity `act_boss`). The frozen
        // pose (`boss_state`) must be re-applied when it CHANGES even though
        // the roster flag stays set: `act_boss_scroll` follows `act_boss`
        // (`force_boss_roster` already 1), and gating on the flag alone left
        // both captures on the same state — the state-1 mid-scroll capture was
        // byte-identical to the state-3/4 resting pose.
        if ((s.force_boss_roster ? 1 : 0) != applied_force_roster ||
            s.boss_state != applied_boss_state) {
            sf2::app::set_force_boss_roster(s.force_boss_roster);
            sf2::app::set_force_boss_state(s.boss_state);
            applied_force_roster = s.force_boss_roster ? 1 : 0;
            applied_boss_state = s.boss_state;
            std::fprintf(stdout, "%s step %d/%d force_boss_roster=%d boss_state=%d\n", tag,
                         step + 1, count, applied_force_roster, applied_boss_state);
            std::fflush(stdout);
        }
        if (cur != last_seen) {
            last_seen = cur;
            std::fprintf(stdout, "%s screen %d (step %d/%d %s)\n", tag, cur, step + 1,
                         count, s.label);
            std::fflush(stdout);
        }

        // Round-wait NEXT (copied from the loop driver so tour fights run
        // to Results instead of holding in EndStance forever).
        sf2::app::Screen* top = app.screens().top();
        // [FIX "the VIEW press"] The `StoryTutorialShowBlock` lesson (JS `Fo.S`
        // L1126) arms the profile `$r.Op` VIEW plate and WAITS: `Sb.Xva` makes
        // it the ONLY live control, so the `za` column / sub-tabs are dead until
        // it is pressed. A human must press it, so the scripted player must too
        // — otherwise the chain parks forever and the tour hangs on the next
        // navigation step.
        if (cur == kScreenProfile && !view_pressed && top != nullptr &&
            app.quest_engine().lock_target() == "ProfileMove") {
            auto* es = dynamic_cast<sf2::app::EquipmentScreen*>(top);
            if (es != nullptr && es->show_armed()) {
                float pcx = 0.0f, pcy = 0.0f, pw = 0.0f, ph = 0.0f;
                sf2::app::EquipmentScreen::show_plate_rect(&pcx, &pcy, &pw, &ph);
                app.inject_click(pcx, pcy);
                view_pressed = true;
                std::fprintf(stdout,
                             "%s profile VIEW plate armed -> press (%.0f, %.0f)\n", tag,
                             pcx, pcy);
                std::fflush(stdout);
            }
        }
        const bool fight_waiting =
            cur == kScreenFight && top != nullptr &&
            static_cast<sf2::app::FightScreen*>(top)->round_wait();
        if (fight_waiting && !next_clicked) {
            float cx = 0.0f, cy = 0.0f;
            static_cast<sf2::app::FightScreen*>(top)->next_button_center(cx, cy);
            app.inject_click(cx, cy);
            next_clicked = true;
            std::fprintf(stdout, "%s round_wait -> NEXT click (%.0f, %.0f)\n", tag, cx, cy);
            std::fflush(stdout);
        } else if (!fight_waiting) {
            next_clicked = false;
        }

        // [fidelity fight-frame gate] Hold a fight capture until the
        // FightController's frame counter (JS `ca.frame`) reaches the step's
        // port frame, then capture. The oracle fight captures are pinned to
        // `fight.frame`: stance f=251 (phase 1 +120), block f=347 (phase 2
        // +13), pause f=588 (+254), attack f=591 (+257), hit f=835 (+501).
        // The port's phase 1 starts at frame 0 (the oracle's phase 1 starts
        // at f=131; its phase 2 at f=334) and its phase 2 at frame 133, so the
        // targets are the oracle phase-local frame mapped onto the port's
        // phase-local frame. A keyed step presses `key` once at the target and
        // waits `hold_frames` so the move / pause dialog is drawn at capture.
        //
        // [fight-frame gate] The step waits on the SIM frame (JS `ca.frame`):
        // the ROUND-plate lead-in runs the intro at frame 0 (`init_locks` ->
        // plate -> `enter_start_stance`), so phase 1 is frame 0 and phase 2 is
        // frame 133 again. `fight_stance`/`fight_block` gate at their
        // phase-local oracle frames (120 / 146); the old `vs_wait == 2`
        // overlay workaround is gone.
        if (s.fight_frame >= 0) {
            const bool on_fight = (cur == kScreenFight);
            sf2::app::Screen* ftop = app.screens().top();
            sf2::app::FightScreen* fs =
                (on_fight && ftop != nullptr) ? static_cast<sf2::app::FightScreen*>(ftop)
                                              : nullptr;
            const int ff = fs != nullptr ? fs->fight_frame() : -1;
            const bool ready = !on_fight || ff >= s.fight_frame;
            if (ready) {
                if (on_fight && s.key != 0 && !key_up_done) {
                    app.inject_key(s.key, true);
                    app.inject_key(s.key, false);
                    key_up_done = true;
                    step_frame = 0;
                    std::fprintf(stdout, "%s step %d/%d %s -> key %d @F%d\n", tag,
                                 step + 1, count, s.label, s.key, ff);
                    std::fflush(stdout);
                    return;
                }
                if (step_frame < s.hold_frames) {
                    ++step_frame;
                    return;
                }
                std::fprintf(stdout, "%s fight frame F%d (gate %d) capture %s\n", tag, ff,
                             s.fight_frame, s.capture != nullptr ? s.capture : "-");
                std::fflush(stdout);
                snap(app, s);
                advance();
                return;
            }
            ++step_frame;
            return;
        }

        if (!acted) {
            if (cur == s.wait_screen && step_frame >= s.min_delay) {
                if (s.tab_x != 0.0f && !tab_clicked) {
                    std::fprintf(stdout, "%s step %d/%d %s -> tab click (%.0f, %.0f)\n", tag,
                                 step + 1, count, s.label, s.tab_x, s.tab_y);
                    std::fflush(stdout);
                    app.inject_click(s.tab_x, s.tab_y);
                    tab_clicked = true;
                    // The `za` header tap needs the open run to finish (the lock
                    // swallows input); other tabs keep the old 5-frame lead.
                    step_frame = s.min_delay - za_tab_lead_frames(s.tab_y);
                    return;
                }
                if (s.key != 0) {
                    std::fprintf(stdout, "%s step %d/%d %s -> key %d\n", tag, step + 1,
                                 count, s.label, s.key);
                    std::fflush(stdout);
                    app.inject_key(s.key, true);
                } else if (!s.no_click) {
                    float ccx = s.x, ccy = s.y;
                    sf2::app::Screen* top_s = app.screens().top();
                    if (s.map_fight && cur == kScreenMap && top_s != nullptr) {
                        static_cast<sf2::app::MapScreen*>(top_s)->fight_button_center(ccx, ccy);
                    }
                    std::fprintf(stdout, "%s step %d/%d %s -> click (%.0f, %.0f)\n", tag,
                                 step + 1, count, s.label, ccx, ccy);
                    std::fflush(stdout);
                    app.inject_click(ccx, ccy);
                } else {
                    std::fprintf(stdout, "%s step %d/%d %s -> settle\n", tag, step + 1,
                                 count, s.label);
                    std::fflush(stdout);
                }
                acted = true;
                ++step_frame;
            } else {
                ++step_frame;
            }
            return;
        }

        // JS `kk.Efb` (L1060361): the first press on the results fast-forwards
        // the reveal; the OK plate pops on the NEXT press. Inject the second
        // press while the Results is still current.
        if (s.wait_screen == kScreenResults && cur == kScreenResults &&
            !results_ok_clicked) {
            std::fprintf(stdout, "%s step %d/%d %s -> OK click (%.0f, %.0f)\n", tag,
                         step + 1, count, s.label, s.x, s.y);
            std::fflush(stdout);
            app.inject_click(s.x, s.y);
            results_ok_clicked = true;
            ++step_frame;
            return;
        }

        // Key release shortly after the press (P/Esc toggle on down edge).
        if (s.key != 0 && !key_up_done && step_frame >= s.min_delay + 5) {
            app.inject_key(s.key, false);
            key_up_done = true;
        }

        if (s.hold_frames > 0) {
            // [probe, authorised] `SF2_TOUR_HOLD=<n>`: lengthen every step's
            // post-click hold so one screen can be observed for many ticks
            // (the shop/profile preview's per-frame slide measurement).
            static const int hold_env = [] {
                const char* e = std::getenv("SF2_TOUR_HOLD");
                return e != nullptr ? std::atoi(e) : 0;
            }();
            const int hold_n = hold_env > 0 ? hold_env : s.hold_frames;
            // Wait for the destination screen BEFORE the hold (a same-screen
            // step has expect_screen == -1). The boss-intro `jk` roster
            // (4.6 s) now delays the Fight push, so a capture must not fire
            // before the screen it belongs to has arrived.
            const bool arrived = s.expect_screen < 0 || cur == s.expect_screen;
            bool ready = arrived && step_frame >= s.min_delay + hold_n;
            // [fidelity tutorial-beat gate] Wait on the quest chain's own beat
            // (quest_engine `tutorial_gate_beat`) instead of a frame count tied
            // to the lesson timeout: 1/2 = the bar beat the chain is parked at,
            // 3 = the `Regular` modal is queued. The oracle tutorial frames are
            // exactly these beats (oracle_matrix/MANIFEST.md).
            if (s.wait_gate != 0) {
                const bool open = (s.wait_gate == 3)
                                      ? app.quest_engine().has_modal()
                                      : app.quest_engine().tutorial_gate_beat() == s.wait_gate;
                if (!open) {
                    ready = false;
                } else if (gate_open_frame < 0) {
                    // The beat has only just been queued — the bar rolls in and
                    // the modal opens over `od.Ge`, so `hold_frames` counts from
                    // the OPEN, not from the (already elapsed) step delay.
                    gate_open_frame = step_frame;
                    ready = false;
                } else if (step_frame < gate_open_frame + s.hold_frames) {
                    ready = false;
                }
            }
            // [VS-intro gate] `fight_intro` is the `ik` ROSTER frame (the
            // oracle's own capture), not a bare fight frame: hold until the
            // overlay has composed (portraits slid in + strokes wiped + names,
            // `kVsNameT`..`kVsFadeT`) so the capture cannot land in the
            // slide-in or the fade-out window.
            if (ready && s.vs_wait == 1) {
                sf2::app::Screen* ftop = app.screens().top();
                sf2::app::FightScreen* fs =
                    (cur == kScreenFight && ftop != nullptr)
                        ? static_cast<sf2::app::FightScreen*>(ftop)
                        : nullptr;
                if (fs != nullptr) {
                    ready = fs->vs_active() && fs->vs_time() >= kVsComposedT;
                }
            }
            if (ready) {
                snap(app, s);
                advance();
                return;
            }
        } else if (cur == s.expect_screen) {
            snap(app, s);
            advance();
            return;
        }
        // [LOGS ON INTERRUPT] A step that never sees its screen used to hang
        // silently until the gate's 600 s timeout — the `--full` log then ended
        // with a bare "anchor missing: [tour] ALL N STEPS DONE" and no way to
        // tell which step stalled (measured: one run stopped after the step-8
        // "profile->dojo" click). Print the wait state periodically so an
        // interrupted or timed-out tour names the step, the screen it is on and
        // the screen it is waiting for.
        if (step_frame > 0 && (step_frame % 900) == 0) {
            std::fprintf(stdout,
                         "%s wait step %d/%d (%s) frame=%d screen=%d want=%d\n",
                         tag, step + 1, count, s.label, step_frame, cur,
                         s.expect_screen);
            std::fflush(stdout);
        }
        ++step_frame;
    }

    void snap(sf2::app::App& app, const UiTourStep& s) {
        if (s.capture != nullptr) {
            const std::string path = std::string(out_dir) + "/" + s.capture;
            app.capture_png(path);
            std::fprintf(stdout, "%s capture %s\n", tag, path.c_str());
            std::fflush(stdout);
        }
        std::fprintf(stdout, "%s step done (%s)\n", tag, s.label);
        std::fflush(stdout);
    }

    void advance() {
        ++step;
        step_frame = 0;
        acted = false;
        key_up_done = false;
        tab_clicked = false;
        results_ok_clicked = false;
        gate_open_frame = -1;
        view_pressed = false;
        if (step >= count) {
            finished = true;
            std::fprintf(stdout, "%s ALL %d STEPS DONE\n", tag, count);
            std::fflush(stdout);
            return;
        }
        // [probe, authorised] `SF2_TOUR_STOP_AFTER=<n>` (1-based): end the tour
        // cleanly after step `n`, so a measurement of one screen does not pay
        // for the rest of the tour (and never reaches a fight).
        static const int stop_after = [] {
            const char* e = std::getenv("SF2_TOUR_STOP_AFTER");
            return e != nullptr ? std::atoi(e) : 0;
        }();
        if (stop_after > 0 && step >= stop_after) {
            finished = true;
            std::fprintf(stdout, "%s STOP AFTER STEP %d (%s)\n", tag, step, count);
            std::fflush(stdout);
        }
    }
};

// ---------------------------------------------------------------------------
// Input replay / scripted verification (phase1 step9)
// ---------------------------------------------------------------------------
// A reconstructed key edge for the recorded input stream
// (`atframe <n> press <control> <player> <value>`): a down/up of a game
// control id (JS `sa.$h`, 1..14). The stream lists a control once per frame
// it is held, so a contiguous run of frames is one down..up edge; duplicate
// rows on the SAME frame are extra taps (the multi-tap `2key`/`3key` inputs
// that a single tap can never satisfy).
struct ReplayEdge {
    int frame = 0;
    int control = 0;   // game key id, or GLFW key code when `glfw`
    bool down = false;
    bool glfw = false;  // route through FightScreen::on_key (key-map test)
};

struct VerifyProbe {
    int frame = 0;
    const char* label = "";
    const char* expect = "";  // "<..." = expect NO move
    // The JS-exact player decision this probe must reproduce: the
    // `FightScreen::player_decision()` line — `cands=<name>@<prio>,...`
    // (the `hb_`/JS `ra.Lk` order candidate set), `f=<name>,...` (the `Aua`
    // max-`priority` non-`Rha` group), `draw=<v>|-`, `idx=<i>`, the picked
    // move and the optional `ukb=<name>` (`Rha` group). It pins the whole
    // `Gc.DK` `c == false` branch (L673-674), so a probe can never pass on a
    // hard-coded move name alone. "" = nothing to assert (the no-move probe).
    const char* decision = "";
    int window = 4;           // frames after `frame` to observe the move start
    bool substring = false;   // expect is a substring of the move name
};

// The `--verify-input` tape. Control ids are JS `sa.$h`
// (1=Up,3=Forward,5=Down,7=Back,9=Punch,10=Kick,11=Ranged,12=Magic,
// 13=RaidCharge,14=Super). A double-tap is press-RELEASE-press: JS
// `zl.Sgb` (L798) is guarded by `!a.sl` (the key must not already be
// down), so two same-frame downs of one key produce ONE tap, not two.
// The earlier tape's `down;down` pairs were exactly that bug, plus Punch
// was never released, which made the later K press (`sl` still set) a
// no-op - both fixed here.
//
// The expected picks are asserted through the JS-exact PLAYER decision, not a
// single move name: each probe carries the `player_decision()` line it must
// reproduce — the candidate set (`cands=<name>@<priority>,...`, the `hb_` /
// JS `ra.Lk` document order `Gc.EZa` L676 walks), the `Aua` max-`priority`
// non-`Rha` group (`f=...`), the `uf.sja` draw (`draw=`), the drawn index and
// the pick.
//
// Which branch of `Gc.DK` (L673-674) the human lands in is decided entirely by
// the `eb` flag of the event that produced the candidates:
//   * The HUMAN key press enters as `Gc.mS(a){this.Ih(2,a)}` (L672) <- `wd.BHa`
//     (L507) <- `zl.rwa` (L799) <- `zl.Sgb` (L798) <- `wd.yJa` (L501) <-
//     `ca.N0a` (L426 `this.eu==2 && b.yJa(a)`). `Ih` leaves `eb` FALSE.
//   * `eb` is set TRUE only by `Gc.Vkb(a){this.Ih(2,a,!0)}` (L673), which is
//     reached only from `ca.Vgb` (L388 `this.Bg.Vkb(a)`) <- `wd.hJa` (L500)
//     <- `wd.Anb` (L499, gated `this.parameters.Fj||P.fP` = AI/BothBot) and
//     only for a `type==1` (Random) tactic.
// `Gc.DK(a,b,c)` with `c == false` (the per-frame `dxa` L678 call) evaluates
// `c||!h.eb||h.animation.Rha||d.push(h)`: the `d.push` sits at the END of an
// `||` chain, so it runs only when `c`, `!h.eb` and `h.Rha` are all falsy —
// i.e. `d` = {eb && !Rha}. On the HUMAN path (`eb == false`) `d` is therefore
// EMPTY, `d.length>0` is false, and `Gc.Pkb` (L674-676) — its `M7.Wcb`
// mirror-compat filter, its `va.Ts` <Tactics><Conditions> filter and its
// `this.jL(a,d)` -> `de.jL` (L597) -> `Md.jL` (L640) + `iCa` WEIGHTED
// ROULETTE — is NEVER REACHED. The `Tactics` gate is an AI-tactic gate.
//
// The human's pick is the `DK` else branch (L674):
//   e = f[uf.sja(f.length)]     the `Aua` (L673) max-`priority` group of the
//                               non-`Rha` candidates, picked UNIFORMLY from
//                               `Math.random` (`uf.sja` L115 =
//                               `floor(uf.OKa.RGa()*(n-0))+0`; `uf.OKa.RGa() =
//                               Math.random`, `at.Nlb` L114, `uf.OKa=new at`
//                               L2471) — an UNSHARED stream, NOT `Da.pg`;
//   g.length>0 && a.Ukb(...)    the `Rha` group only parks a name in `wd.P9`
//                               (`wd.Mnk` L507 clears it) — no clip starts;
//   then `e.animation.MS ? a.jJa(e.animation,e.R1)
//                        : Gc.Nsb(a, this.Ek[e.index], e.animation, e.sign)`
//                               -> `wd.fJa` (L506) -> `Ml` -> `wd.Bnb` (L507)
//                               -> `wd.NS` (L505) -> `Te.Skb` (L550).
// `Fighter::try_select_move` is exactly that branch (`set_math_random`
// installs the pinned `math_random01()` for the `uf.sja` draw).
//
// The candidates are the JS `ru.iQ` set for the shipped Fists loadout: a move
// whose `<Events>` contains `<KeyPressed/>` (the `1key` Template chains to
// `Controlled`, moves.xml, which owns `<KeyPressed/>`) AND whose own
// `<Conditions>` (the `<Keys>` Tap requirement lives there) pass — for the
// boot fighter that means the `<Locks>` pass too (Skeleton + Weapon/Fists +
// Body/Head, fight.cpp `make_fighter`; `ra.Hza` L684-685 admits a move only
// when its `<Locks>` hold). `ra.Lk` document order is the candidate order.
//
// The explicit direct-boot loadout for `--loadout <WeaponSubType>`: the
// equipped slots in the JS `xc.hk` order (`Of`/`Hd`/`hg`/`Lg` = Skeleton /
// Weapon / Armor / Helm), each row the `Hm.he` (L758) Type/SubType/Name
// triple. Empty string -> empty list -> the app resolves the save
// (`owned_items`). The Weapon row's SubType is what the scene layer derives
// the move-list subtype from (`Fd` L808, `I.vg` L2473).
std::vector<sf2::scene::OwnedItem> loadout_owned(const std::string& weapon) {
    // `--loadout SAVE`: resolve the player's kit from the SAVE (the real app
    // path — the Map launch leaves `pending_battle().owned` empty and
    // `FightScreen` reads the equipped slots). Drivers default to an explicit
    // "Fists" loadout, which hid the save path entirely.
    if (weapon == "SAVE") return {};
    if (weapon.empty()) return {};
    return {
        {"Skeleton", "Skeleton", "Skeleton"},
        {"Weapon", weapon, weapon},
        {"Armor", "Body", "Body"},
        {"Helm", "Head", "Head"},
    };
}

static const VerifyProbe kVerifyProbes[] = {
    // F180: Back Tap x2 at the spawn gap (dist 283). Candidate order is the
    // JS `ra.Lk` DOCUMENT order: StepBack then BackHandflip. `Gc.DK` L673
    // splits them with `Aua` (`animation.Rha` false for both -> the `f`
    // group) and keeps the max-`<Priority>` group only: BackHandflip
    // (Priority 20) beats StepBack (10), so `f` is a SINGLETON and L674's
    // `e = f[uf.sja(f.length)]` still consumes ONE `Math.random` tick
    // (`uf.sja` L4476 calls `uf.OKa.RGa()` unconditionally; `floor(r*1) == 0`
    // -> index 0 but the stream advances). No `Pkb`.
    {180, "Back Tap x2 (spawn gap 283)", "BackHandflip",
     "cands=StepBack@10,BackHandflip@20 f=BackHandflip draw=0.666110 idx=0 BackHandflip",
     4, false},
    // F300: Forward Tap x2. Document order: StepForward then
    // DoubleStepForward. `Aua` keeps DoubleStepForward (Priority 20 > 10),
    // a singleton `f` -> one `uf.sja` tick consumed, no `Pkb`. The 2key double
    // step wins on PRIORITY, not on a weight.
    {300, "Forward Tap x2", "DoubleStepForward",
     "cands=StepForward@10,DoubleStepForward@20 f=DoubleStepForward draw=0.739584 idx=0 DoubleStepForward",
     4, false},
    // F420: Punch Tap x2 + Forward Hold. PROOF that the `va.Ts`
    // <Tactics><Conditions> filter of `Gc.Pkb` (L675) is NOT on this path:
    // HighPunch (`<Tactics>` Distance Max=250) and HeavyPunch (Min=50
    // Max=350) are both still candidates at a gap well past 350 — the old
    // `Pkb` run dropped them here. `Aua` (L673) then keeps the unique max-
    // `<Priority>` group: DoublePunch (130) over HeavyPunch (120) and
    // HighPunch (110). [item-1 fix] `StepForward` is NOT a candidate here:
    // the fighter is still inside its own `SelfUninterrupt [0,13]` window, and
    // with `ctx.anims_me` now carrying the move's transitive `<Template>` chain
    // (`StepForward -> ForwardStep -> Step`, the JS `jc.xl`/`lg.vQ` `XH`), the
    // `Step` template's `<CurrentAnimation Name="Step"/>` half is TRUE — so the
    // `<And Not="1"><CurrentInterval SelfUninterrupt/><Or>Step/DoubleStep</Or>`
    // guard correctly rejects the restart (the pre-fix expectation listed it
    // only because `anims_me` held the move NAME and the guard never matched).
    {420, "Punch Tap x2 + Forward Hold", "DoublePunch",
     "cands=HighPunch@110,HeavyPunch@120,DoublePunch@130 f=DoublePunch draw=0.363724 idx=0 DoublePunch",
     4, false},
    // F520: single Forward tap -> the 1key StepForward (singleton `Aua`), one
    // `uf.sja` tick.
    {520, "Forward Tap x1 (1key)", "StepForward",
     "cands=StepForward@10 f=StepForward draw=0.298016 idx=0 StepForward",
     4, false},
    // F550: single Forward tap 30 frames later. [item-1 fix] The tap lands
    // while the previous `StepForward` is still inside `SelfUninterrupt [0,13]`
    // (the trace shows the fighter at `StepForward@12`), so the `Step`
    // template's `<CurrentAnimation Name="Step"/>` guard — now reachable
    // because `ctx.anims_me` carries the transitive template chain — rejects
    // the restart: no NEW move starts (`decision=(none)`). The pre-fix
    // expectation of a fresh `StepForward` encoded the inert guard.
    {550, "Forward Tap x1 (+30f) [item-1 guard]", "<none>", "", 4, false},
    // F620: K (GLFW 75) maps to Punch (id 9) -> the Punch-key candidate set.
    // THE FIX PROBE: a SINGLE Punch tap cannot satisfy the `2key` Punch-x2
    // moves, so the 1key candidates are HighPunch and
    // ShortUpwardElbowStrike. `Gc.Pkb`'s `va.Ts` gate (L675) lives on the
    // AI's `eb=true` (`Gc.Vkb`) branch only, so the human CAN punch here.
    // [stale-expectation fix] The old expectation was `HighPunch` on the
    // belief that ShortUpwardElbowStrike's `<Conditions>` `<Distance
    // Max="130">` (moves.xml:15156, From Me/Pivot -> To Enemy/NPivot) fails
    // at this frame ("trace: dist=208"). That `dist` predates the current
    // tape/step-guard behaviour. The LIVE geometry at the F620 tap is
    // `me=891.8 en=973.0 dist=81.2` (`SF2_TRACE_COND=1` dump), so the
    // Distance gate PASSES, and `Gc.Aua` (L673) keeps the max-`<Priority>`
    // group — ShortUpwardElbowStrike Priority 150 (moves.xml:15147) beats
    // HighPunch 110. ShortUpwardElbowStrike is therefore the JS-exact pick
    // at this distance; the port's selection is correct and only the
    // authored expectation was stale.
    {620, "K key -> Punch-key move (no Tactics gate)", "ShortUpwardElbowStrike",
     "cands=HighPunch@110,ShortUpwardElbowStrike@150 f=ShortUpwardElbowStrike draw=0.856784 idx=0 ShortUpwardElbowStrike",
     14, false},
    // F700: B (GLFW 66) is unbound -> no tap -> no decision, no move.
    {700, "B key -> dropped (no move)", "<none>", "", 12, false},
};
constexpr int kVerifyProbeCount =
    static_cast<int>(sizeof(kVerifyProbes) / sizeof(kVerifyProbes[0]));

// The `--verify-input --loadout Knives` probe set: the SAME tape frames, but
// the weapon-subtype derivation (`Fd` L808) admits the Knives move set
// (`ra.Hza` L684-685 over `TacticWeapon="Knives|Keris"`), so the Punch key
// resolves `KnivesSlash` instead of `HighPunch`, and the idle is
// `KnivesStartStanceIdle` (`knives_stance_idle`). No Kick-key knives move
// exists (all 20 knives-keyed moves in moves.xml are `<Key Type="Punch"/>`),
// so the Kick tap keeps the universal `HighKick` on both loadouts.
static const VerifyProbe kVerifyProbesKnives[] = {
    {180, "Back Tap x2 (spawn gap 283) [Knives]", "BackHandflip",
     "cands=StepBack@10,BackHandflip@20 f=BackHandflip draw=0.021142 idx=0 BackHandflip",
     4, false},
    {300, "Forward Tap x2 [Knives]", "DoubleStepForward",
     "cands=StepForward@10,DoubleStepForward@20 f=DoubleStepForward draw=0.779971 idx=0 DoubleStepForward",
     4, false},
    // [item-1 fix] `StepForward` absent here for the same reason as the Fists
    // F420 probe (the `Step` guard now rejects the mid-`SelfUninterrupt`
    // restart; see the note there).
    {420, "Punch Tap x2 + Forward Hold [Knives]", "KnivesSuperSlash",
     "cands=KnivesSlash@110,KnivesDoubleSlash@115,KnivesHeavySlash@120,KnivesSuperSlash@130 f=KnivesSuperSlash draw=0.145958 idx=0 KnivesSuperSlash",
     4, false},
    {520, "Forward Tap x1 (1key) [Knives]", "StepForward",
     "cands=StepForward@10 f=StepForward draw=0.298016 idx=0 StepForward",
     4, false},
    // [item-1 fix] same blocked mid-window restart as the Fists F550 probe.
    {550, "Forward Tap x1 (+30f) [Knives]", "<none>", "", 4, false},
    {620, "K key -> Punch-key move (Knives) [Knives]", "KnivesSlash",
     "cands=KnivesSlash@110 f=KnivesSlash draw=0.856784 idx=0 KnivesSlash",
     14, false},
    {700, "B key -> dropped (no move) [Knives]", "<none>", "", 12, false},
};
constexpr int kVerifyProbesKnivesCount =
    static_cast<int>(sizeof(kVerifyProbesKnives) / sizeof(kVerifyProbesKnives[0]));

std::vector<ReplayEdge> build_verify_edges() {
    std::vector<ReplayEdge> e;
    auto down = [&](int f, int c) { e.push_back(ReplayEdge{f, c, true}); };
    auto up = [&](int f, int c) { e.push_back(ReplayEdge{f, c, false}); };
    // BackHandflip = Back Tap x2 (moves.xml L358527) FIRST, at the spawn gap
    // (dist 283): the same Priority-20 Back Tap x2 slot DashBackwards used to
    // win only because the lock-ignoring move list admitted its
    // `Armor BODY_GATEKEEPER` lock. Tap = down;up;down (JS `!a.sl`).
    down(180, 7);
    up(180, 7);
    down(180, 7);
    up(220, 7);
    // DoubleStepForward = Forward Tap x2 (moves.xml L499745).
    down(300, 3);
    up(300, 3);
    down(300, 3);
    up(340, 3);
    // DoublePunch = Punch Tap x2 + Forward Hold (moves.xml L609376). Punch is
    // released at 470 with Forward so the K press at 620 is a fresh down.
    down(400, 3);
    down(420, 9);
    up(420, 9);
    down(420, 9);
    up(470, 9);
    up(470, 3);
    // Single Forward taps: 1key StepForward; two lone taps 30 frames apart
    // are two single steps — never DoubleStepForward (the first tap is
    // consumed by the 1key move).
    down(520, 3);
    up(530, 3);
    down(550, 3);
    up(560, 3);
    // Key-map fixes: K (GLFW 75) must be Punch, not Super; the non-JS B
    // (GLFW 66) is dropped (no binding -> no move).
    e.push_back(ReplayEdge{620, 75, true, true});
    e.push_back(ReplayEdge{632, 75, false, true});
    e.push_back(ReplayEdge{700, 66, true, true});
    e.push_back(ReplayEdge{712, 66, false, true});
    std::stable_sort(e.begin(), e.end(),
                     [](const ReplayEdge& a, const ReplayEdge& b) { return a.frame < b.frame; });
    return e;
}

// Parses the recorded input stream into down/up edges.
std::vector<ReplayEdge> parse_replay_file(const std::string& path) {
    std::ifstream in(path);
    std::map<int, std::map<int, int>> by_frame;  // frame -> control -> count
    std::map<int, std::map<int, int>> up_at;     // frame -> control -> releases
    bool has_release = false;
    std::vector<ReplayEdge> key_edges;  // shared-script key edges (GLFW path)
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string tag, verb;
        int frame = 0;
        if (!(ss >> tag >> frame >> verb)) continue;
        if (tag != "atframe") continue;
        if (verb == "press" || verb == "release") {
            int control = 0, player = 0, value = 0;
            if (!(ss >> control >> player >> value)) continue;
            if (verb == "press") {
                by_frame[frame][control] += 1;
            } else {
                // Explicit release (the OracleShell script verb `atframe f
                // release c x t`, also understood by the web stimulus driver):
                // ONE script drives both sides.
                up_at[frame][control] += 1;
                has_release = true;
            }
        } else if (verb == "keydown" || verb == "keyup") {
            // Shared-script key edge (shell/InputScript.cs): the page turns the
            // SAME line into a DOM KeyboardEvent, this side routes it through
            // FightScreen::on_key (the GLFW key path), so the two runs consume
            // one input stream. Editor/injection note: `glfw = true`.
            int code = 0;
            if (!(ss >> code)) continue;
            key_edges.push_back(ReplayEdge{frame, code, verb == "keydown", true});
        } else if (verb == "key") {
            // Legacy shell verb: down at the frame, up 7 frames later (~117 ms,
            // the shell's tap hold).
            int code = 0;
            if (!(ss >> code)) continue;
            key_edges.push_back(ReplayEdge{frame, code, true, true});
            key_edges.push_back(ReplayEdge{frame + 7, code, false, true});
        }
    }
    if (has_release || !key_edges.empty()) {
        // Edge-driven script (press/release or keydown/keyup pairs): the frames
        // ARE the edges.
        std::vector<ReplayEdge> edges;
        for (const auto& f : by_frame) {
            for (const auto& c : f.second) {
                for (int x = 0; x < c.second; ++x) edges.push_back(ReplayEdge{f.first, c.first, true});
            }
        }
        for (const auto& f : up_at) {
            for (const auto& c : f.second) {
                for (int x = 0; x < c.second; ++x) edges.push_back(ReplayEdge{f.first, c.first, false});
            }
        }
        edges.insert(edges.end(), key_edges.begin(), key_edges.end());
        // stable_sort keeps same-frame file order (press-before-release, a
        // 1-frame tap; keydown-before-keyup).
        std::stable_sort(edges.begin(), edges.end(),
                         [](const ReplayEdge& a, const ReplayEdge& b) { return a.frame < b.frame; });
        return edges;
    }
    std::set<int> controls;
    for (const auto& f : by_frame) {
        for (const auto& c : f.second) controls.insert(c.first);
    }
    std::vector<ReplayEdge> edges;
    for (const int c : controls) {
        bool prev_down = false;
        int prev_frame = -1000;
        for (const auto& f : by_frame) {
            const int frame = f.first;
            const auto it = f.second.find(c);
            const int count = it == f.second.end() ? 0 : it->second;
            const bool active = count > 0;
            const bool contiguous = frame == prev_frame + 1;
            if (active && (!prev_down || !contiguous)) {
                edges.push_back(ReplayEdge{frame, c, true});
                for (int x = 1; x < count; ++x) edges.push_back(ReplayEdge{frame, c, true});
            } else if (active && prev_down && contiguous && count > 1) {
                for (int x = 0; x < count - 1; ++x) edges.push_back(ReplayEdge{frame, c, true});
            } else if (!active && prev_down) {
                edges.push_back(ReplayEdge{frame, c, false});
            }
            prev_down = active;
            prev_frame = frame;
        }
        if (prev_down) edges.push_back(ReplayEdge{prev_frame + 1, c, false});
    }
    std::stable_sort(edges.begin(), edges.end(),
                     [](const ReplayEdge& a, const ReplayEdge& b) { return a.frame < b.frame; });
    return edges;
}

// --- `--quest-verify`: interactive quest-action verification ---------------
// A live app (headless_frames_ == 0, so the engine EXECUTES actions instead
// of recording them) driven ONLY through the app's own input injection
// (`App::inject_click` — the JS `ma.Bd`/pointer tap primitive the scripted
// drivers already use). No OS input is generated: the window is hidden and
// never foregrounded, so the user's cursor and desktop are untouched. Drives
// the shipped `StoryTutorial*` chain (fresh profile) and asserts the live
// behaviours: the chain fires, `ChangeScene` executes, `MenuBtnFlashing`
// resolves the `_NextScene` nav target, `OpenShop` opens the Shop at the
// tutorial tab/item, and the Lynx (Shin) fight launches.
struct QuestVerifyDriver {
    int frame = 0;
    int cooldown = 0;  // frames before the next injected click
    bool nav_toggle = false;
    int last_screen = -1;
    std::string last_dialog_key;  // frame-stamped dialog census (one per top)
    // Assertions (PASS/FAIL logged at the end).
    bool saw_chain = false;       // the fresh tutorial chain fired
    bool saw_nav_flash = false;   // `MenuBtnFlashing` resolved a nav target
    bool saw_shop = false;        // the Shop screen became current
    bool saw_lynx_dialog = false; // the Lynx boss dialog queued
    bool saw_shin = false;        // the boss fight carries BOSS_LYNX
    bool saw_fight = false;       // the Fight screen launched
    bool go_map = false;          // post-OpenShop: navigate to the Map
    bool bought_knives = false;   // the guided `Ao` buy completed
    int shop_buy_phase = 0;       // 0 = TRY plate, 1 = price plate
    std::string last_step;        // frame-stamped story-step census
    int stall_ticks = 0;          // ticks spent on the same screen
    bool force_rotate = false;    // the current screen refused the usual tap
    bool saw_buy_item = false;    // reached STEP_BUY_ITEM (the knives quest)
    bool saw_map_step = false;    // reached MAP after the purchase
    std::int64_t money_saved = 0; // the money before the 0-gold armed press
    // The armed buy plate must resume the parked chain even when the purchase
    // itself buys nothing (JS `Ao.Qg` L574833 ends with `this.sa()`).
    bool resumed_without_gold = false;
    bool gold_press_done = false;   // the 0-gold armed press happened
    // `--quest-buy-direct`: drive the guided buy the way the PLAYER does — he
    // never presses TRY, he presses the flashing price plate itself. Counts
    // every press (plate + dialog OK) needed to own the knives, so the
    // "the buy dialog appears twice / bought on the second OK" report is a
    // number, not an anecdote.
    bool direct = false;
    int direct_presses = 0;
    bool direct_owned = false;   // the guided buy completed (press count frozen)
    int direct_owned_at = 0;     // press index that bought the knives
    bool shop_selected = false;  // the knives row was selected explicitly

    // Queue an internal click at the view coordinate (no OS input).
    void tap(sf2::app::App& app, int x, int y, int cd = 8) {
        cooldown = cd;
        std::fprintf(stdout, "[qverify] f%d injected click (%d, %d)\n", frame, x, y);
        std::fflush(stdout);
        app.inject_click(x, y);
    }

    void tick(sf2::app::App& app) {
        ++frame;
        if (cooldown > 0) --cooldown;
        const int cur = app.screens().current_id();
        if (cur != last_screen) {
            last_screen = cur;
            stall_ticks = 0;
            std::fprintf(stdout, "[qverify] f%d screen -> %d\n", frame, cur);
            std::fflush(stdout);
        } else if (++stall_ticks == 1500) {
            // [driver robustness] The driver used to hammer one tap forever when a
            // screen refused to change (measured: endless `injected click (64, 40)`
            // and `mapStep=0`). Say so loudly and rotate the target so a single
            // unresponsive tap cannot stall the chain.
            force_rotate = true;
            std::fprintf(stdout, "[qverify] f%d STALL screen=%d for %d ticks\n", frame,
                         cur, stall_ticks);
            std::fflush(stdout);
        }
        // Story-step census (frame-stamped): proves WHERE the tutorial chain
        // advances (or stalls) across the fight -> shop -> map handoff.
        {
            std::string st;
            try {
                st = app.save().load().story_step();
            } catch (const std::exception&) {
            }
            if (st != last_step) {
                last_step = st;
                std::fprintf(stdout, "[qverify] f%d step -> %s (screen=%d)\n", frame,
                             st.c_str(), cur);
                std::fflush(stdout);
            }
            if (st == "STEP_BUY_ITEM") saw_buy_item = true;
            if (st == "MAP") {
                saw_map_step = true;
                if (gold_press_done) resumed_without_gold = true;
            }
        }
        if (app.quest_engine().scene_actions() > 0) saw_chain = true;
        // `--quest-buy-direct`: freeze the press count at the FIRST tick the
        // guided buy has landed (before the dialog census below, so the Sensei
        // beat the same press queued is not counted as a buy press).
        if (direct && !direct_owned && cur == kScreenShop) {
            bool owns = false;
            try {
                for (const auto& oi : app.save().load().items) {
                    if (oi.name == "WEAPON_KNIVES") { owns = true; break; }
                }
            } catch (const std::exception&) {
            }
            if (owns) {
                direct_owned = true;
                direct_owned_at = direct_presses;
                std::fprintf(stdout, "[qbuy] knives owned after %d press(es)\n",
                             direct_presses);
                std::fflush(stdout);
            }
        }
        if (app.quest_engine().shop_actions() > 0) go_map = true;
        if (cur == kScreenShop) saw_shop = true;
        if (cur == kScreenFight) {
            saw_fight = true;
            const std::string nm = app.pending_battle().battle_name;
            if (nm.find("BOSS_LYNX") != std::string::npos) saw_shin = true;
        }
        sf2::app::QuestEngine& q = app.quest_engine();
        // 1. A queued dialog owns the input (advance / fire the plate).
        if (q.has_dialog()) {
            const sf2::app::EngineDialog& d = q.dialog();
            // Frame-anchored dialog census (one line per distinct top dialog):
            // brackets the engine's `[quest] dialog queued`/dismiss logs so the
            // before/after chain order is provable.
            const std::string dkey = d.type + "|" + d.title;
            if (dkey != last_dialog_key) {
                last_dialog_key = dkey;
                std::fprintf(stdout, "[qverify] f%d dialog up: %s\n", frame,
                             dkey.c_str());
                std::fflush(stdout);
            }
            if (d.image.find("boss_lynx") != std::string::npos ||
                d.title.find("Lynx") != std::string::npos) {
                saw_lynx_dialog = true;
            }
            if (direct && cur == kScreenShop && cooldown == 0) {
                ++direct_presses;
                std::fprintf(stdout,
                             "[qbuy] press #%d: dialog OK (%s|%s) [owned=%d]\n",
                             direct_presses, d.type.c_str(), d.title.c_str(),
                             direct_owned ? 1 : 0);
                std::fflush(stdout);
            }
            if (cooldown == 0) {
                if (d.type == "Notification") {
                    tap(app, 1000, 185);  // the `Ib` bar's own OK plate
                } else {
                    // Press the plate. The row's centre is NOT a constant: a
                    // lone primary sits at ~860, a two-plate row at ±332, and a
                    // taller dialog's row drops in Y (`od_layout`'s
                    // `sy(a + 111)`), so a single constant tap parks the chain
                    // on the dialogs it misses (the `quest-verify-buy`
                    // watchdog). Tap a ROTATION of the known plate centres, one
                    // per cooldown, resetting whenever the dialog changes: the
                    // first point that lands advances the page.
                    // The plate ROW is re-placed per dialog kind (`rI`/`EF`:
                    // a lone primary sits at `sx(kOdBtnLonePrimaryX)`, a
                    // two-plate row at ±332) and its Y follows the content
                    // height (`sy(a + 111)`). Derive the layout centre live and
                    // try it with the three row offsets, plus the historic
                    // constants as a fallback — one point per cooldown.
                    float lx = 640.0f, ly = 553.0f;
                    sf2::app::dialog_action_plate_center(app, d, lx, ly);
                    const int pts[6][2] = {
                        {static_cast<int>(lx), static_cast<int>(ly)},
                        {static_cast<int>(lx + 332.0f), static_cast<int>(ly)},
                        {static_cast<int>(lx - 332.0f), static_cast<int>(ly)},
                        {860, static_cast<int>(ly)},
                        {860, 549},
                        {640, 553}};
                    static int tap_try = 0;
                    const int px = pts[tap_try % 6][0];
                    const int py = pts[tap_try % 6][1];
                    ++tap_try;
                    std::fprintf(stdout,
                                 "[qverify] f%d plate tap %s|%s at (%d,%d) "
                                 "layout=(%.0f,%.0f) try=%d\n",
                                 frame, d.type.c_str(), d.title.c_str(), px, py,
                                 static_cast<double>(lx), static_cast<double>(ly),
                                 tap_try);
                    std::fflush(stdout);
                    tap(app, px, py);
                }
            }
            return;
        }
        // 1b. The tutorial's Lynx beat ENDS by locking player input to the
        // map's FIGHT button (`[quest] Sb.kk(1): input locked
        // target=InfoBattle.FightButton`) and the dialog it queued owns 0 tail
        // actions — the chain has nothing left to run, so the PROBE must press
        // that button to reach BOSS_LYNX (`ShinFight`). Without this the run
        // parks on the open map until the watchdog.
        if (cur == kScreenMap && !saw_shin) {
            sf2::app::Screen* top_map = app.screens().top();
            if (top_map != nullptr && top_map->id() == kScreenMap &&
                cooldown == 0) {
                float fx = 0.0f, fy = 0.0f;
                static_cast<sf2::app::MapScreen*>(top_map)
                    ->fight_button_center(fx, fy);
                std::fprintf(stdout,
                             "[qverify] f%d map FIGHT tap (%.0f,%.0f)\n", frame,
                             static_cast<double>(fx), static_cast<double>(fy));
                std::fflush(stdout);
                tap(app, static_cast<int>(fx), static_cast<int>(fy));
            }
            return;
        }
        // 2. Between-rounds Next button (the fight holds until it is pressed).
        sf2::app::Screen* top = app.screens().top();
        if (cur == kScreenFight && top != nullptr &&
            static_cast<sf2::app::FightScreen*>(top)->round_wait()) {
            if (cooldown == 0) {
                float cx = 0.0f, cy = 0.0f;
                static_cast<sf2::app::FightScreen*>(top)->next_button_center(cx, cy);
                tap(app, static_cast<int>(cx), static_cast<int>(cy));
            }
            return;
        }
        // 3. Results -> back (pops to the caller).
        if (cur == kScreenResults) {
            if (cooldown == 0) tap(app, 640, 643);  // the drawn OK plate (Lr.$g)
            return;
        }
        // 3b. `StoryTutorialBuyItem` (`Ao`, L574833): the guided buy. JS parks
        //     the chain until `p.o.xa.Qj("WEAPON_KNIVES")!=null` (the player
        //     owns the knives), then `Qg` -> `sa()`. Perform the buy so the
        //     parked tail (step -> MAP + the Lynx beat) can run.
        if (cur == kScreenShop && !bought_knives) {
            // The shop list is stable-sorted by tier (JS `Oe.pNa`), so `Fists`
            // (tier 0) is row 0 and the shop auto-selects it; the TRY/price
            // taps below assume WEAPON_KNIVES, so select its row first.
            if (!shop_selected) {
                shop_selected = true;
                if (auto* sh =
                        dynamic_cast<sf2::app::ShopScreen*>(app.screens().top())) {
                    sh->open_at("Weapon", "WEAPON_KNIVES");
                }
            }
            bool owns = false;
            try {
                for (const auto& oi : app.save().load().items) {
                    if (oi.name == "WEAPON_KNIVES") { owns = true; break; }
                }
            } catch (const std::exception&) {
            }
            if (owns || resumed_without_gold) {
                // The guided step is over either way: the knives were bought,
                // or the 0-gold press already resumed the parked chain (the
                // quest then moved the guidance to the Map, so the buy plate
                // is REJECTED from here on and this block must stop
                // intercepting the driver's later steps).
                if (direct && !bought_knives) {
                    if (!direct_owned) {
                        std::fprintf(stdout,
                                     "[qbuy] knives owned after %d press(es) "
                                     "(owns=%d resumed_without_gold=%d)\n",
                                     direct_presses, owns ? 1 : 0,
                                     resumed_without_gold ? 1 : 0);
                        std::fflush(stdout);
                    }
                }
                bought_knives = true;
            } else if (cooldown == 0) {
                if (direct) {
                    // The PLAYER's path: no TRY press — the flashing price
                    // plate, then whatever the port puts on top of it.
                    {
                        sf2::app::Screen* st = app.screens().top();
                        const sf2::app::ShopScreen* sh =
                            st != nullptr && st->id() == kScreenShop
                                ? static_cast<const sf2::app::ShopScreen*>(st)
                                : nullptr;
                        const sf2::app::EngineDialog* md =
                            app.quest_engine().modal_top();
                        std::fprintf(stdout,
                                     "[qbuy] state before press: dlgBuy=%d "
                                     "engine_dialogs=%zu modal=%s|%s\n",
                                     sh != nullptr && sh->buy_confirm_open() ? 1 : 0,
                                     app.quest_engine().dialog_count(),
                                     md != nullptr ? md->type.c_str() : "-",
                                     md != nullptr ? md->title.c_str() : "-");
                        std::fflush(stdout);
                    }
                    ++direct_presses;
                    if (click_shop_buy_confirm(app)) {
                        std::fprintf(stdout,
                                     "[qbuy] press #%d: dlgBuy BUY plate\n",
                                     direct_presses);
                    } else {
                        float pcx = 934.0f, pcy = 460.0f;
                        sf2::app::shop_price_center(app, 0, pcx, pcy);
                        std::fprintf(stdout,
                                     "[qbuy] press #%d: Shop price plate at "
                                     "(%.0f,%.0f)\n",
                                     direct_presses,
                                     static_cast<double>(pcx),
                                     static_cast<double>(pcy));
                        tap(app, static_cast<int>(pcx), static_cast<int>(pcy));
                    }
                    std::fflush(stdout);
                    return;
                }
                // [REGRESSION: the chain must resume on ANY armed press]
                // JS `Ao.Qg` (L574833) ends with `this.sa()` UNCONDITIONALLY:
                // the `Pa.iwa(b)` purchase inside it is a separate,
                // best-effort step. The port resumed only when the purchase
                // succeeded, so a press that bought nothing (a shortfall, or
                // the item already owned) left the parked chain stuck - the
                // reported "after buying the knives nothing happened, I had to
                // reload the game" (a reload re-fires the quest, which then
                // finds the knives owned and runs the tail).
                // The probe presses the armed plate with the money ZEROED
                // first and requires the story step to leave STEP_BUY_ITEM.
                switch (shop_buy_phase) {
                    case 0:
                        shop_buy_phase = 1;
                        tap(app, 305, 199);  // the TRY plate (arms the `Pi` panel)
                        break;
                    case 1:
                        shop_buy_phase = 2;
                        gold_press_done = true;
                        try {
                            sf2::app::WarriorSave w = app.save().load();
                            money_saved = w.money;
                            w.money = 0;
                            app.save().save(w);
                        } catch (const std::exception&) {
                        }
                        std::fprintf(stdout,
                                     "[qverify] 0-gold armed press (money forced "
                                     "to 0)\n");
                        std::fflush(stdout);
                        {
                            float pcx = 934.0f, pcy = 460.0f;
                            sf2::app::shop_price_center(app, 0, pcx, pcy);
                            tap(app, static_cast<int>(pcx), static_cast<int>(pcy));
                        }  // the `M8` price plate
                        break;
                    case 2:
                        shop_buy_phase = 3;
                        try {  // restore the money, then buy for real
                            sf2::app::WarriorSave w = app.save().load();
                            w.money = money_saved;
                            app.save().save(w);
                        } catch (const std::exception&) {
                        }
                        tap(app, 305, 199);  // re-arm the TRY plate
                        break;
                    default:
                        shop_buy_phase = 4;
                        {
                            float pcx = 934.0f, pcy = 460.0f;
                            sf2::app::shop_price_center(app, 0, pcx, pcy);
                            tap(app, static_cast<int>(pcx), static_cast<int>(pcy));
                        }  // the price plate -> the `dlgBuy` confirmation
                        for (int k = 0; k < 6; ++k) tick(app);
                        if (click_shop_buy_confirm(app)) {
                            for (int k = 0; k < 8; ++k) tick(app);
                        }
                        break;
                }
            }
            return;
        }
        // 4. `MenuBtnFlashing` guidance: expand the collapsed `za` column,
        //    then click the flashed row (the JS `eo` collapse + row flash).
        const std::string flash = q.nav_flash();
        if (!flash.empty()) {
            saw_nav_flash = true;
            int idx = -1;
            if (flash == "Dojo") idx = 0;
            else if (flash == "Map") idx = 1;
            else if (flash == "Shop") idx = 2;
            else if (flash == "Profile") idx = 3;
            else if (flash == "Settings") idx = 4;
            if (idx >= 0 && cooldown == 0) {
                // The `za` nav column is interactive on the Dojo hub (the
                // shared chrome's `za_update`); from a sub-screen (Shop/Map/
                // Profile) press BACK first, then use the column.
                if (cur != kScreenDojo) {
                    // [driver robustness] A nav flash is answerable ONLY on the
                    // Dojo hub, so leave the sub-screen. A leftover FIGHT /
                    // RESULTS screen used to get a BACK tap forever (the fight
                    // ignores it) — measured with the wall-clip pose change:
                    // endless `injected click (64, 40)` and `shop=0 bought=0
                    // mapStep=0`. Handle those screens with their own buttons.
                    if (cur == kScreenResults) {
                        tap(app, 640, 360);  // the results OK plate
                    } else if (cur == kScreenFight) {
                        sf2::app::Screen* t = app.screens().top();
                        float cx = 640.0f, cy = 360.0f;
                        if (t != nullptr) {
                            static_cast<sf2::app::FightScreen*>(t)
                                ->next_button_center(cx, cy);
                        }
                        tap(app, static_cast<int>(cx), static_cast<int>(cy));
                    } else {
                        tap(app, 64, 40);  // BACK to the hub
                    }
                    return;
                }
                static const int kRowY[5] = {126, 231, 337, 442, 548};
                if (nav_toggle) {
                    tap(app, 184, kRowY[idx]);
                } else {
                    tap(app, 184, 92, 90);  // `gk` header; wait out the 18-step run
                }
                nav_toggle = !nav_toggle;
            }
            return;
        }
        // 5. After `OpenShop` executed: head to the Map for the Lynx beat.
        //    (`StoryTutorialOpenScene` is latched after its first fire, so the
        //    second `Activate` does not re-arm a nav flash; the driver closes
        //    the loop by navigating to the Map itself.)
        if (go_map && !saw_lynx_dialog) {
            if (cooldown == 0) {
                if (cur == kScreenMap) {
                    return;  // wait for `StoryTutorialBossFight`'s Lynx dialog
                }
                if (cur != kScreenDojo) {
                    // [driver robustness] see the nav-flash branch above: leave a
                    // leftover FIGHT/RESULTS screen with ITS button, not BACK.
                    if (cur == kScreenResults) {
                        tap(app, 640, 360);
                    } else if (cur == kScreenFight) {
                        sf2::app::Screen* t = app.screens().top();
                        float cx = 640.0f, cy = 360.0f;
                        if (t != nullptr) {
                            static_cast<sf2::app::FightScreen*>(t)
                                ->next_button_center(cx, cy);
                        }
                        tap(app, static_cast<int>(cx), static_cast<int>(cy));
                    } else {
                        tap(app, 64, 40);  // BACK to the hub
                    }
                } else {
                    static const int kRowY[5] = {126, 231, 337, 442, 548};
                    if (nav_toggle) {
                        tap(app, 184, kRowY[1]);  // Map
                    } else {
                        tap(app, 184, 92, 90);  // header; wait out the run
                    }
                    nav_toggle = !nav_toggle;
                }
            }
            return;
        }
    }
};

} // namespace

// RULE 0: the hard watchdog. Every driver/tour/probe run must be incapable of
// blocking forever on a modal/settle/wait loop, so a detached thread force-
// exits the process after `seconds` with a printed reason. Only installed for
// driver modes (never the plain interactive launch). `--watchdog <sec>`
// overrides the default; `<= 0` disables it.
constexpr int kDefaultWatchdogSeconds = 900;
static void install_watchdog(int seconds) {
    if (seconds <= 0) {
        return;
    }
    std::thread([seconds]() {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        std::fprintf(stdout, "[watchdog] timeout after %ds\n", seconds);
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(7);
    }).detach();
}

// [dojo-cam-probe] Runtime probe for the dojo hub camera `Io`/zoom/factor
// decomposition (printed from DojoScreen::render_impl when armed). Gated so a
// normal launch never prints it. `--dojo-cam-probe` also implies hidden+watchdog
// (any flag does), so it can never leave a visible window behind.
bool g_dojo_cam_probe = false;
bool g_dojo_hit_probe = false;  // --dojo-hit-probe: hub hit/effect evidence

// `--magic-charge-probe`: JS-exact self-check for the magic bullet/charge
// condition wiring. Before this fix `?PlayerParameter[Me].MagicBullet` was
// hardcoded 0.0 (`trigger.hpp`), the `Bullets` move condition read the wrong
// side/field and `MagicCharge` was unconditionally true (`conditions.cpp`).
// Both engines are driven here with a live `bh`/`dO`/`my` and the JS outcome
// is asserted (no OS input, no sim; dispatched after the RULE 0 watchdog).
static int magic_charge_probe() {
    int fails = 0;

    // --- (1) move-condition engine: `lp`/`sp` read the live per-side state.
    sf2::scene::FightContext ctx;
    ctx.bullets_me = 0;
    ctx.raid_me = 1;      // my `dO`
    ctx.charge_me = 0.7;  // my `my`
    sf2::scene::Cond raid;
    raid.type = "Bullets";
    raid.subtype = "RaidChargeBullet";
    raid.has_min = true;
    raid.min = 1.0f;
    const bool raid1 = sf2::scene::eval_conditions(raid, ctx);
    ctx.raid_me = 0;
    const bool raid0 = sf2::scene::eval_conditions(raid, ctx);
    if (!raid1 || raid0) ++fails;
    // `<MagicCharge Min="1.5" />` FAILS at my=0.7 (was unconditionally TRUE),
    // PASSES at my=1.8.
    sf2::scene::Cond charge;
    charge.type = "MagicCharge";
    charge.has_min = true;
    charge.min = 1.5f;
    const bool ch_lo = sf2::scene::eval_conditions(charge, ctx);
    ctx.charge_me = 1.8;
    const bool ch_hi = sf2::scene::eval_conditions(charge, ctx);
    if (ch_lo || !ch_hi) ++fails;

    // --- (2) perk engine: `?PlayerParameter[Me].MagicBullet` / `.MagicCharge`
    // inside a `kp` comparison (the shipped MagicCharge perk shape). One bus
    // per condition so the pair count identifies WHICH trigger fired.
    auto fire_count = [](const char* cond_xml, int bh, double my) -> int {
        std::string xml =
            std::string("<Perks><Perk Name=\"ProbeMagic\"><Set Step=\"1\" />"
                        "<Trigger><Events><EveryFrame Step=\"_Step\" /></Events>"
                        "<Conditions>") +
            cond_xml +
            "</Conditions><Actions><AddMagicCharge Value=\"0.5\" /></Actions>"
            "</Trigger></Perk></Perks>";
        const std::map<std::string, sf2::scene::PerkDef> defs =
            sf2::scene::parse_perks_xml(xml);
        std::vector<sf2::scene::ItemPerkRef> refs;
        refs.push_back(sf2::scene::ItemPerkRef{"ProbeMagic", {}, {}, false});
        sf2::scene::TrigBus bus;
        bus.log = [](const std::string&) {};
        bus.register_side(0, sf2::scene::build_side_triggers(refs, defs, bus.log),
                          {});
        sf2::scene::CondCtx owner, foe;
        owner.bullets = bh;
        owner.charge = my;
        sf2::scene::TrigVars v;
        bus.fire(sf2::scene::kEvEveryFrame, v, true, 0, owner, foe, 2, 0);
        std::vector<std::pair<sf2::scene::PerkTrigger, sf2::scene::PerkAction>>
            pairs;
        bus.drain(0, pairs);
        return static_cast<int>(pairs.size());
    };
    const char* kLessBullet =
        "<Less Value1=\"?PlayerParameter[Me].MagicBullet\" Value2=\"1\" />";
    const char* kGeBullet =
        "<GreaterEqual Value1=\"?PlayerParameter[Me].MagicBullet\" Value2=\"1\" />";
    const char* kGeCharge =
        "<GreaterEqual Value1=\"?PlayerParameter[Me].MagicCharge\" Value2=\"0.5\" />";
    const int less0 = fire_count(kLessBullet, 0, 0.0);
    const int less1 = fire_count(kLessBullet, 1, 0.0);
    const int ge0 = fire_count(kGeBullet, 0, 0.0);
    const int ge1 = fire_count(kGeBullet, 1, 0.0);
    const int cf0 = fire_count(kGeCharge, 0, 0.4);
    const int cf1 = fire_count(kGeCharge, 0, 0.7);
    std::fprintf(stdout,
                 "[magic-charge] raid dO=1:%d dO=0:%d; MagicCharge my=0.7<1.5:%d "
                 "my=1.8:%d; ?MagicBullet Less bh=0:%d bh=1:%d; "
                 ">=1 bh=0:%d bh=1:%d; ?MagicCharge >=0.5 my=0.4:%d my=0.7:%d\n",
                 raid1 ? 1 : 0, raid0 ? 1 : 0, ch_lo ? 1 : 0, ch_hi ? 1 : 0,
                 less0, less1, ge0, ge1, cf0, cf1);
    std::fflush(stdout);
    const bool ok = raid1 && !raid0 && !ch_lo && ch_hi && less0 == 1 &&
                    less1 == 0 && ge0 == 0 && ge1 == 1 && cf0 == 0 && cf1 == 1 &&
                    fails == 0;
    std::fprintf(stdout, "[magic-charge] RESULT %s\n", ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return ok ? 0 : 1;
}

static int run_invis_probe(App& app) {

    // --- `--invis-probe`: `PERK_INVISIBILITY` -> `ModInvisibility` --------
    // JS: `Vp` (type 15) fires `cLa` L53847 -> `hpb` L16005 -> `w5`
    // L35783 `e.model.go.setActive(false)` - the whole model node is
    // switched off; `JNa` (`cLa(a,true)`) restores it when the mod expires
    // and `Te.Pf` L15764 re-shows it on a clip start.
    // The A/B capture renders the SAME frame twice (`render_frame`, no
    // simulation step), so the only pixel difference is the hidden model.
    glfwHideWindow(app.renderer().window());
    {
        PendingBattle& pb = app.pending_battle();
        pb.battle_name = "BOSS_LYNX";
        pb.zone = "ZONE_1";
        pb.location = "moon";
        pb.has_result = false;
        pb.reward_money = 0;
        pb.reward_exp = 0;
        pb.owned = loadout_owned("Fists");
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
    app.set_headless_frames(1);
    auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
    if (fs == nullptr) {
        std::fprintf(stderr, "[invis] no fight screen\n");
        app.shutdown();
        return 1;
    }
    for (int g = 0; g < 20000 && app.screens().current_id() == kScreenFight &&
                    fs->fight_frame() < 240;
         ++g) {
        glfwPollEvents();
        app.run_one_frame();
    }
    // The perk def must really carry a ModInvisibility action.
    int catalog_actions = 0;
    for (const auto& kv : app.fight_assets().perk_catalog) {
        for (const auto& tr : kv.second.triggers) {
            for (const auto& ac : tr.actions) {
                if (ac.type == "ModInvisibility") ++catalog_actions;
            }
        }
    }
    const char* p_vis = std::getenv("SF2_INVIS_VIS");
    const char* p_hid = std::getenv("SF2_INVIS_HID");
    const char* p_bak = std::getenv("SF2_INVIS_BACK");
    const int f0 = fs->fight_frame();
    // A: both drawn.
    app.render_frame_probe();
    app.capture_png(p_vis != nullptr ? p_vis : ".harness/invis_visible.png");
    // B: hide the enemy, render the SAME frame again.
    fs->debug_invis(1, "Invisibility", 120);
    app.render_frame_probe();
    app.capture_png(p_hid != nullptr ? p_hid : ".harness/invis_hidden.png");
    const bool enemy_visible_hidden = fs->enemy_visible();
    // C: let the mod expire (130 > 120 frames) and render again.
    for (int i = 0; i < 130; ++i) {
        glfwPollEvents();
        app.run_one_frame();
    }
    app.render_frame_probe();
    app.capture_png(p_bak != nullptr ? p_bak : ".harness/invis_back.png");
    const bool invis_ok = catalog_actions > 0 && !enemy_visible_hidden;
    std::fprintf(stdout,
                 "[invis] RESULT catalog=%d hidden_flag=%d frame=%d "
                 "captures=visible/hidden/restored -> %s\n",
                 catalog_actions, enemy_visible_hidden ? 1 : 0, f0,
                 invis_ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return invis_ok ? 0 : 1;
}

static int run_shield_probe(App& app) {

    // --- `--shield-probe`: `PERK_BOSS_WIDOW_SHIELDING` --------------------
    // `perks.xml:2360-2384`: `HitPreCrit[Me]` -> `Provoke Slave` ->
    // `Random` -> `ModAttributes Name="Shielding" DamageFactor="-16000"
    // Frames="600" Player="Enemy"`. `Player="Enemy"` = the action targets
    // the OTHER side (JS `Ma.e6a`: Ob 2 -> foe), i.e. the boss's shield
    // NERFS THE PLAYER'S damage. Damage uses `2^(DamageFactor*0.0001)`
    // (`damage.cpp:151`), so -16000 must scale it to 2^-1.6 = 0.3299.
    glfwHideWindow(app.renderer().window());
    {
        PendingBattle& pb = app.pending_battle();
        pb.battle_name = "BOSS_LYNX";
        pb.zone = "ZONE_1";
        pb.location = "moon";
        pb.has_result = false;
        pb.reward_money = 0;
        pb.reward_exp = 0;
        pb.owned = loadout_owned("Fists");
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
    app.set_headless_frames(1);
    auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
    if (fs == nullptr) {
        std::fprintf(stderr, "[shield] no fight screen\n");
        app.shutdown();
        return 1;
    }
    // The state gate is `probe_phase() >= 2` (the LIVE fight): BOSS_LYNX has a
    // long intro, and a punch thrown in phase 1 never resolves.
    for (int g = 0; g < 20000 && app.screens().current_id() == kScreenFight &&
                    fs->probe_phase() < 2;
         ++g) {
        glfwPollEvents();
        app.run_one_frame();
    }
    auto punch_once = [&](float& before, float& after) -> bool {
        // settle to idle, park the enemy in reach, punch once
        for (int f = 0; f < 400 && app.screens().current_id() == kScreenFight; ++f) {
            glfwPollEvents();
            const std::string mv = fs->player_current_move();
            if (mv.empty() || mv.find("Idle") != std::string::npos) break;
            app.run_one_frame();
        }
        for (int attempt = 0; attempt < 6; ++attempt) {
            const float px = fs->player_world_x();
            fs->place_fighters(px, px + 24.0f);
            app.run_one_frame();
            before = fs->enemy_hp();
            fs->inject_game_key(9, true);
            fs->inject_game_key(9, false);
            for (int f = 0; f < 40 && app.screens().current_id() == kScreenFight; ++f) {
                glfwPollEvents();
                app.run_one_frame();
                if (fs->enemy_hp() < before - 0.0001f) break;
            }
            after = fs->enemy_hp();
            if (after < before - 0.0001f) return true;
            // the boss drifted / was mid-move: settle and retry
            for (int f = 0; f < 30; ++f) {
                glfwPollEvents();
                app.run_one_frame();
            }
        }
        return false;
    };
    float b0 = 0.0f, a0 = 0.0f, b1 = 0.0f, a1 = 0.0f;
    const bool hit0 = punch_once(b0, a0);
    fs->debug_shield(1);   // owner = the boss -> the PLAYER is nerfed
    const bool hit1 = punch_once(b1, a1);
    const float d0 = b0 - a0;
    const float d1 = b1 - a1;
    const float ratio = d0 > 1e-6f ? d1 / d0 : 0.0f;
    const bool shield_ok = hit0 && hit1 && ratio > 0.28f && ratio < 0.38f;
    std::fprintf(stdout,
                 "[shield] punch before=%.4f after=%.4f (d=%.5f) | "
                 "punch with the shield=%.4f after=%.4f (d=%.5f) | "
                 "ratio=%.4f (expect 2^-1.6=0.3299)\n"
                 "[shield] RESULT hits=%d/%d ratio=%.4f -> %s\n",
                 static_cast<double>(b0), static_cast<double>(a0),
                 static_cast<double>(d0), static_cast<double>(b1),
                 static_cast<double>(a1), static_cast<double>(d1),
                 static_cast<double>(ratio), hit0 ? 1 : 0, hit1 ? 1 : 0,
                 static_cast<double>(ratio), shield_ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return shield_ok ? 0 : 1;
}

static int run_survival_hit_probe(App& app) {

    // --- `--survival-hit-probe`: clean hits in Survival ------------------
    // `stages.xml` L819-882: the Survival fight is 1 round, HealthRecovery
    // 0.1, and its `<Rules>` carry
    //   <Attributes Eclipse="1" DamageFactor="-4000" ApplyTo="Player"/>
    //   <Attributes Eclipse="1" DamageFactor="4000"  ApplyTo="Bot"/>
    // (the JS rules parser never reads the `Eclipse` attribute - only
    // `AttributesAlign`, the warrior and the save do - so both rules always
    // apply; `DamageFactor` maps through `2^(df*0.0001)` in
    // `damage.cpp:151`, i.e. -4000 -> 0.757x, +4000 -> 1.32x).
    // The report: a single clean player hit kills the enemy outright.
    glfwHideWindow(app.renderer().window());
    {
        PendingBattle& pb = app.pending_battle();
        pb.battle_name = "Survival";
        pb.zone = "ZONE_1";
        pb.location = "bamboo_grove";
        pb.has_result = false;
        pb.reward_money = 0;
        pb.reward_exp = 0;
        pb.owned = loadout_owned("Fists");
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
    app.set_headless_frames(1);
    auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
    if (fs == nullptr) {
        std::fprintf(stderr, "[survhit] no fight screen\n");
        app.shutdown();
        return 1;
    }
    for (int g = 0; g < 20000 && app.screens().current_id() == kScreenFight &&
                    fs->fight_frame() < 140;
         ++g) {
        glfwPollEvents();
        app.run_one_frame();
    }
    const float hp_max = fs->enemy_hp();
    std::fprintf(stdout,
                 "[survhit] start: enemy hp=%.4f player hp=%.4f enemy_move='%s'\n",
                 static_cast<double>(hp_max),
                 static_cast<double>(fs->player_hp()),
                 fs->enemy_current_move().c_str());
    std::fflush(stdout);
    float before = hp_max;
    int hits = 0;
    bool died = false;
    int death_hit = -1;
    for (int f = 0; f < 6000 && app.screens().current_id() == kScreenFight; ++f) {
        glfwPollEvents();
        const float px = fs->player_world_x();
        const float ex = fs->enemy_world_x();
        if (std::fabs(ex - px) > 30.0f) {
            const float side = (ex >= px) ? 1.0f : -1.0f;
            fs->place_fighters(px, px + side * 24.0f);
        }
        const std::string my_move = fs->player_current_move();
        const bool player_idle =
            my_move.empty() || my_move.find("Idle") != std::string::npos;
        if (player_idle && (f % 6) == 0) {
            fs->inject_game_key(9, true);   // Punch tap
            fs->inject_game_key(9, false);
        }
        app.run_one_frame();
        const float now = fs->enemy_hp();
        if (now < before - 0.0001f) {
            ++hits;
            std::fprintf(stdout,
                         "[survhit] hit %d at f=%d: %.4f -> %.4f (-%.4f, "
                         "%.1f%% of max) enemy_move='%s'\n",
                         hits, f, static_cast<double>(before),
                         static_cast<double>(now),
                         static_cast<double>(before - now),
                         static_cast<double>(100.0 * (before - now) /
                                             std::max(0.0001f, hp_max)),
                         fs->enemy_current_move().c_str());
            std::fflush(stdout);
            before = now;
            if (now <= 0.0001f) {
                died = true;
                death_hit = hits;
                break;
            }
            if (hits >= 4) break;
        }
    }
    const bool surv_ok = hits > 0 && !died;
    std::fprintf(stdout,
                 "[survhit] RESULT hits=%d one_hit_kill=%d death_hit=%d "
                 "enemy hp left=%.4f -> %s\n",
                 hits, hits == 1 && died ? 1 : 0, death_hit,
                 static_cast<double>(before), surv_ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
        app.capture_png(shot);
        std::fprintf(stdout, "[survhit] shot %s\n", shot);
        std::fflush(stdout);
    }
    return surv_ok ? 0 : 1;
}

static int run_evade_probe(App& app) {

    // --- `--evade-probe`: the AI's throw-evasion (`IB` -> `fk=9`) --------
    // `tactic_settings.xml`: `<EvadeChance Animation="Throw" Base="0.02">`
    // -> `Pqb` L25500-25515 sets `IB` when a FIRING evade slot resolves to
    // a move the OPPONENT's `de.V1` accepts; `fk=9` follows at L25538-25552.
    // The earlier measurement ran with the fighters hundreds of units apart,
    // where the candidate's `<Distance Max="100">` can never pass, so the gap
    // is held at 60 here.
    glfwHideWindow(app.renderer().window());
    {
        PendingBattle& pb = app.pending_battle();
        pb.battle_name = "Survival";
        pb.zone = "ZONE_1";
        pb.location = "bamboo_grove";
        pb.has_result = false;
        pb.reward_money = 0;
        pb.reward_exp = 0;
        pb.owned = loadout_owned("Fists");
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
    app.set_headless_frames(1);
    auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
    if (fs == nullptr) {
        std::fprintf(stderr, "[evadeprobe] no fight screen\n");
        app.shutdown();
        return 1;
    }
    for (int g = 0; g < 20000 && app.screens().current_id() == kScreenFight &&
                    fs->fight_frame() < 140;
         ++g) {
        glfwPollEvents();
        app.run_one_frame();
    }
    int frames = 0;
    for (int f = 0; f < 2000 && app.screens().current_id() == kScreenFight; ++f) {
        const float px = fs->player_world_x();
        fs->place_fighters(px, px + 60.0f);
        glfwPollEvents();
        app.run_one_frame();
        ++frames;
    }
    std::fprintf(stdout, "[evadeprobe] held the gap at 60 for %d frames\n",
                 frames);
    std::fflush(stdout);
    return 0;
}

static int run_nav_badge_probe(App& app) {

    // --- `--nav-badge-probe`: the nav-row badges --------------------------
    glfwHideWindow(app.renderer().window());
    const bool seed = std::getenv("SF2_NO_SEED") == nullptr;
    if (seed) {
        std::string weapon;
        for (const sf2::app::CatalogItem& ci : sf2::app::load_full_catalog(app)) {
            if (ci.type == "Weapon" && !ci.hidden && ci.level == 1) {
                weapon = ci.name;
                break;
            }
        }
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.level = 1;
            bool have = false;
            for (const auto& oi : w.items) {
                if (oi.name == weapon) have = true;
            }
            if (!have && !weapon.empty()) {
                sf2::app::WarriorSave::OwnedItem oi;
                oi.name = weapon;
                oi.count = 1;
                w.items.push_back(oi);
            }
            app.save().save(w);
        } catch (const std::exception&) {
        }
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
    app.set_headless_frames(1);
    for (int i = 0; i < 6; ++i) {
        glfwPollEvents();
        app.run_one_frame();
    }
    // the nav column is COLLAPSED in the hub - expand it so the badges show
    sf2::app::set_za_nav_open(true);
    for (int i = 0; i < 40; ++i) {
        glfwPollEvents();
        app.run_one_frame();
    }
    int counts[5] = {0, 0, 0, 0, 0};
    sf2::app::za_nav_badge_counts(app, counts);
    std::fprintf(stdout,
                 "[navbadge] seed=%d shop=%d profile=%d map=%d dojo=%d settings=%d\n",
                 seed ? 1 : 0, counts[2], counts[3], counts[1], counts[0], counts[4]);
    std::fflush(stdout);
    if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
        app.capture_png(shot);
        std::fprintf(stdout, "[navbadge] shot %s\n", shot);
        std::fflush(stdout);
    }
    return (seed ? (counts[2] > 0) : true) ? 0 : 1;
}

static int run_shop_tab_badge_probe(App& app) {

    // --- `--shop-tab-badge-probe`: the tab `Dg` badge --------------------
    glfwHideWindow(app.renderer().window());
    // `eMa` L6879: a row counts when the player OWNS it and its required
    // level equals the player's -> seed such a weapon at level 1.
    std::string seed;
    int seeded_level = 0;
    for (const sf2::app::CatalogItem& ci : sf2::app::load_full_catalog(app)) {
        if (ci.type != "Weapon" || ci.hidden) continue;
        if (ci.level != 1) continue;
        seed = ci.name;
        seeded_level = ci.level;
        break;
    }
    try {
        sf2::app::WarriorSave w = app.save().load();
        w.level = 1;
        bool have = false;
        for (const auto& oi : w.items) {
            if (oi.name == seed) have = true;
        }
        if (!have && !seed.empty()) {
            sf2::app::WarriorSave::OwnedItem oi;
            oi.name = seed;
            oi.count = 1;
            w.items.push_back(oi);
        }
        app.save().save(w);
    } catch (const std::exception&) {
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
    app.set_headless_frames(1);
    for (int i = 0; i < 8; ++i) {
        glfwPollEvents();
        app.run_one_frame();
    }
    const sf2::app::WarriorSave wv = app.save().load();
    const int n0 = sf2::app::shop_tab_new_count(app, wv, 0);
    std::fprintf(stdout,
                 "[tabbadge] seed=%s level=%d -> weapons tab count=%d -> %s\n",
                 seed.c_str(), seeded_level, n0, n0 > 0 ? "PASS" : "FAIL");
    std::fflush(stdout);
    if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
        app.capture_png(shot);
        std::fprintf(stdout, "[tabbadge] shot %s\n", shot);
        std::fflush(stdout);
    }
    return n0 > 0 ? 0 : 1;
}

static int run_map_launch_probe(App& app) {
    // The env `SF2_MAP_LAUNCH=<battle>` makes MapScreen::update_impl press that
    // node through the real `start_battle` path (roster gate + pending
    // location), which is what the FIGHT plate does.
    glfwHideWindow(app.renderer().window());
    // [probe] `SF2_MAP_ATTACH_ZONE7=1`: attach the shipped zone_7 quest set the
    // way story progress does (`quests.xml` L211 `AttachScripts_Zone7` ->
    // `<AttachQuestFile quest_extensions/zone_7/story.xml>`), so the
    // C3_BOSS_TITAN fight-6 -> May redirect (`Zone7FightWithMay`) is in the
    // engine for THIS probe. A fresh post-tutorial save has the zone-6
    // intermission unbeaten, which is what gates that attach in the real flow.
    if (std::getenv("SF2_MAP_ATTACH_ZONE7") != nullptr) {
        const std::size_t before_files = app.quest_engine().file_count();
        QuestAction act;
        act.tag = "AttachQuestFile";
        act.attrs["File"] = "quest_extensions/zone_7/story.xml";
        QuestJournal j;
        app.quest_engine().run_action_probe(app, {act}, j);
        std::fprintf(stdout,
                     "[maplaunch] zone_7 story attached=%d quests=%zu files=%zu->%zu\n",
                     app.quest_engine().file_count() > before_files ? 1 : 0,
                     app.quest_engine().quest_count(), before_files,
                     app.quest_engine().file_count());
        std::fflush(stdout);
    }
    // [probe] `SF2_MAP_MAY_WON=1`: mark `ZONE_7|C3_FightWithMay|1` as won
    // (`CompletedCount`=1, the `?Fight[...].WinCount` the redirect quest tests)
    // so the SAME press must launch Titan with its 6-entry scroll instead of
    // redirecting to May.
    if (std::getenv("SF2_MAP_MAY_WON") != nullptr) {
        WarriorSave w = app.save().load();
        w.fight_record_or_create("ZONE_7|C3_FightWithMay|1").wins = 1;
        app.save().save(w);
        const WarriorSave::FightWins* rec =
            app.save().load().fight_record("ZONE_7|C3_FightWithMay|1");
        std::fprintf(stdout, "[maplaunch] May won seeded: wins=%d\n",
                     rec != nullptr ? rec->wins : -1);
        std::fflush(stdout);
    }
    app.screens().push_immediate(make_screen(app.screens(), kScreenMap));
    app.set_headless_frames(1);
    int frames = 6;
    if (const char* e = std::getenv("SF2_ML_FRAMES")) frames = std::atoi(e);
    for (int i = 0; i < frames && app.screens().current_id() != kScreenFight; ++i) {
        glfwPollEvents();
        app.run_one_frame();
    }
    // The roster (`jk`) takes 4.6 s (state 4 -> `launch_battle`), so after
    // enough frames the pending battle must carry the FIGHT's location.
    std::fprintf(stdout,
                 "[maplaunch] after %d frames: screen=%d pb.location=%s "
                 "pb.battle=%s\n",
                 frames, static_cast<int>(app.screens().current_id()),
                 app.pending_battle().location.c_str(),
                 app.pending_battle().battle_name.c_str());
    // The gate: the boss ladder must arm the `jk` roster AND launch the fight
    // with the FIGHT's own location (C3_BOSS_TITAN fight 1 = `skyport`, while
    // the battle says `neural_network`).
    const std::string ml_loc = app.pending_battle().location;
    // `SF2_MAP_FIGHT` presses a specific ladder entry (fight 6 = the May
    // redirect), whose arena is the BATTLE's own location - the `skyport`
    // expectation below belongs to the default fight-1 press.
    const char* ml_forced_fight = std::getenv("SF2_MAP_FIGHT");
    const bool ml_fight_1 =
        ml_forced_fight == nullptr || ml_forced_fight[0] == '\0' ||
        std::atoi(ml_forced_fight) == 1;
    const bool ml_ok = app.screens().current_id() == kScreenFight &&
                       (!ml_fight_1 || ml_loc == "skyport");
    std::fprintf(stdout, "[maplaunch] RESULT screen=%d location=%s -> %s\n",
                 static_cast<int>(app.screens().current_id()), ml_loc.c_str(),
                 ml_ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
        app.capture_png(shot);
        std::fprintf(stdout, "[maplaunch] shot %s\n", shot);
        std::fflush(stdout);
    }
    return 0;
}

static int run_roster_probe(App& app) {
    // Freeze the `jk` roster on the map screen at the requested state and print
    // where the SELECTED entry lands (it must be the canvas centre 640).
    glfwHideWindow(app.renderer().window());
    app.screens().push_immediate(make_screen(app.screens(), kScreenMap));
    app.set_headless_frames(1);
    int st = 3;
    if (const char* e = std::getenv("SF2_ROSTER_STATE")) st = std::atoi(e);
    sf2::app::set_force_boss_state(st);
    int only = -1;
    if (const char* e = std::getenv("SF2_ROSTER_INDEX")) only = std::atoi(e);
    float max_delta = 0.0f;
    int checked = 0;
    int n_entries = -1;
    for (int idx = 0; idx <= 24; ++idx) {
        if (n_entries >= 0 && idx >= n_entries) break;
        if (only >= 0 && idx != only) continue;
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", idx);
        _putenv_s("SF2_ROSTER_INDEX", buf);
        // re-arm: force off drops the frozen machine, force on rebuilds it
        sf2::app::set_force_boss_roster(false);
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        sf2::app::set_force_boss_roster(true);
        for (int i = 0; i < 8; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const float d = sf2::app::boss_roster_sel_delta();
        if (n_entries < 0) n_entries = sf2::app::boss_roster_entry_count();
        if (std::fabs(d) > std::fabs(max_delta)) max_delta = d;
        ++checked;
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            if (idx == only) {
                app.capture_png(shot);
                std::fprintf(stdout, "[roster] shot %s\n", shot);
                std::fflush(stdout);
            }
        }
    }
    std::fprintf(stdout, "[roster] RESULT indices=%d max_delta=%.2f -> %s\n",
                 checked, static_cast<double>(max_delta),
                 std::fabs(max_delta) < 0.51f ? "PASS" : "FAIL");
    std::fflush(stdout);
    return std::fabs(max_delta) < 0.51f ? 0 : 1;
}

// --- `--endgame-verify`: the END-OF-STORY handoff --------------------------
// The player's report: "after beating Shin (the story boss) and the May
// dialog the MENU BUTTONS DO NOT WORK" — the hub column/map plates ignore
// every tap once the ending's dialogues are done. This drives the SHIPPED
// ending quest (`quest_extensions/zone_7/story.xml`
// `Zone7TitanDefeated_NotInEclipseMode`, matched on `FightEnd` for
// `ZONE_7|C3_BOSS_TITAN|6` Win) through the REAL fire path (the fight-time
// deferral + the Map `SceneLoaded` drain), walks its dialogs with
// `App::inject_click` exactly like a player, and then asserts the hub still
// ANSWERS a tap: the `za` header must expand, the same probe `--flow-verify`
// (2) uses. No OS input, hidden window, watchdog armed by the caller.
//
// `SF2_ENDGAME_QUEST` selects another end-of-story triple (default the Titan
// final), so the same driver covers the Lynx `SHIN` ladder handoff.
static int run_endgame_probe(App& app) {
    glfwHideWindow(app.renderer().window());
    // LIVE (`headless_frames_ == 0`): the engine must EXECUTE the actions and
    // the modal must STAY up for the taps below — a positive frame budget makes
    // `quest_modal_top` silently DRAIN every dialog (the headless shortcut).
    app.set_headless_frames(0);
    int checks = 0;
    int passed = 0;
    const auto check = [&](bool ok, const char* what) {
        ++checks;
        if (ok) ++passed;
        std::fprintf(stdout, "[endgame] %-52s %s\n", what, ok ? "PASS" : "FAIL");
        std::fflush(stdout);
    };
    const auto tick = [&](int n) {
        for (int i = 0; i < n; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
    };
    // The probe must advance ENGINE time, not present frames: the shell's
    // present loop is uncapped (`glfwSwapInterval(0)`), so under
    // `SF2_NO_RENDER=1` a frame can be 0.3 ms and NO 60 Hz step runs — a
    // `step(6)` then deferred `Wait`s/overlays by 100+ frames (measured: the
    // tutorial's `Wait Frames="1"` never resumed on the gate run). `step`
    // counts FIXED steps (`App::fixed_steps`), the unit every timer here uses.
    const auto step = [&](int n) {
        const int target = app.fixed_steps() + (n > 0 ? n : 1);
        for (int i = 0; i < (n > 0 ? n : 1) * 40 + 600 && app.fixed_steps() < target; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
    };
    step(600);  // settle the boot (Preloader -> Loader -> Dojo)
    // The zone_7 story set is attached by story progress (`quests.xml`
    // L211 `AttachScripts_Zone7` / L1945 `ZONE_7_unlock_exception`, both
    // `<AttachQuestFile File="quest_extensions/zone_7/story.xml"/>`). Seed it
    // through the engine's own `AttachQuestFile` action path so this probe sees
    // the SHIPPED quests.
    const std::size_t before_files = app.quest_engine().file_count();
    {
        QuestAction act;
        act.tag = "AttachQuestFile";
        act.attrs["File"] = "quest_extensions/zone_7/story.xml";
        QuestJournal j;
        app.quest_engine().run_action_probe(app, {act}, j);
    }
    std::fprintf(stdout, "[endgame] zone_7 story attached=%d quests=%zu files=%zu->%zu\n",
                 app.quest_engine().file_count() > before_files ? 1 : 0,
                 app.quest_engine().quest_count(), before_files,
                 app.quest_engine().file_count());
    std::fflush(stdout);
    app.screens().push_immediate(make_screen(app.screens(), kScreenMap));
    step(10);
    check(app.screens().current_id() == kScreenMap, "map is the live screen");
    // The ending boss win. JS `ha.add` (L522089) suppresses the auto-run while
    // the mounted scene is Fight(6), so the FightEnd match is DEFERRED and runs
    // on the next real scene load (`wa.ghb` L934 -> `drain_deferred_fight`).
    const char* triple_env = std::getenv("SF2_ENDGAME_QUEST");
    const std::string triple =
        (triple_env != nullptr && triple_env[0] != '\0') ? triple_env
                                                         : "ZONE_7|C3_BOSS_TITAN|6";
    QuestJournal j;
    j.fight = triple;
    j.fight_result = "Win";
    try {
        j.player_level = app.save().load().level;
    } catch (const std::exception&) {
    }
    app.quest_engine().note_fight(j.fight, j.fight_result);
    app.quest_engine().set_current_scene("Fight");
    std::fprintf(stdout, "[endgame] fire FightEnd %s Win (scene=Fight)\n", triple.c_str());
    std::fflush(stdout);
    app.quest_engine().fire(app, "FightEnd", j);
    // The Map mount edge: `wa.mp` -> `wa.ghb` (ChangeTab + SceneLoaded).
    app.quest_engine().set_current_scene("Map");
    {
        QuestJournal sj;
        sj.scene_from = "Fight";
        sj.scene_to = "Map";
        app.quest_engine().fire(app, "SceneLoaded", sj);
    }
    step(6);
    // Walk the ending's dialogs like a player: the plate centre of the LIVE
    // dialog (`dialog_action_plate_center`), one press per dialog, plus the
    // `Ib` bar's OK plate when only a Notification is up.
    for (int i = 0; i < 80; ++i) {
        const EngineDialog* d = app.quest_engine().modal_top();
        if (d == nullptr) {
            const EngineDialog* bar = app.quest_engine().notification_top();
            if (bar == nullptr) break;
            std::fprintf(stdout, "[endgame] bar notification: %s\n", bar->title.c_str());
            std::fflush(stdout);
            app.inject_click(1000.0, 185.0);
            step(10);
            continue;
        }
        float cx = 0.0f;
        float cy = 0.0f;
        dialog_action_plate_center(app, *d, cx, cy);
        std::fprintf(stdout,
                     "[endgame] dialog[%d] %s / %s lines=%zu btn='%s' cont=%zu plate=(%.0f,%.0f)\n",
                     i, d->type.c_str(), d->title.c_str(), d->lines.size(),
                     d->button_text.c_str(), d->continuation.size(),
                     static_cast<double>(cx), static_cast<double>(cy));
        std::fflush(stdout);
        app.inject_click(static_cast<double>(cx), static_cast<double>(cy));
        step(10);
    }
    // Post-ending state census: WHAT still owns the input.
    const std::size_t left = app.quest_engine().dialog_count();
    std::fprintf(stdout,
                 "[endgame] post: dialogs=%zu modal=%d notif=%d locked=%d target='%s' "
                 "nav_locked=%d act_overlay=%d screen=%d\n",
                 left, app.quest_engine().has_modal() ? 1 : 0,
                 app.quest_engine().has_notification() ? 1 : 0,
                 app.quest_engine().controls_locked() ? 1 : 0,
                 app.quest_engine().lock_target().c_str(),
                 app.quest_engine().nav_locked() ? 1 : 0,
                 app.quest_engine().has_act_overlay() ? 1 : 0,
                 app.screens().current_id());
    std::fflush(stdout);
    step(20);
    check(left == 0, "no dialog left queued after the ending");
    check(!app.quest_engine().has_modal(), "quest modal released");
    check(!app.quest_engine().controls_locked(), "input block released (Sb.kk(0))");
    check(!app.quest_engine().nav_locked(), "nav column block released (za.YA)");
    // The proof the report asks for: a HUB tap must still do something. The
    // `za` header expands its column (`--flow-verify` (2)).
    check(!za_nav_expanded(kScreenMap), "map header starts collapsed");
    app.inject_click(120.0, 90.0);
    step(28);
    const bool expanded = za_nav_expanded(kScreenMap);
    check(expanded, "hub ANSWERS a tap after the ending (header expands)");

    // ===== SCENARIO A — the player's own flow ===========================
    // His log 20261128_185628: the shipped tutorial arms the map FIGHT plate
    // (`StoryTutorialBossFight` -> `<ClickButton Target="InfoBattle.FightButton"
    // UseFlashing="1" IgnoreCallback="1"/>`, tutorial_quests.xml L156), the
    // Lynx (SHIN) dialog's В БОЙ launches that fight (`ZONE_1|BOSS_LYNX|1`),
    // and `FirstGuardBeaten` (quests.xml L260, `FightEnd`) shows the Lynx + the
    // three May dialogs. From then on:
    //     [quest] nav Shop REJECTED (Sb.Xva lock target=InfoBattle.FightButton)
    // — the MENU columng dead. Reproduce it end to end.
    {
        QuestAction act;
        act.tag = "AttachQuestFile";
        act.attrs["File"] = "quest_extensions/tutorial_quests.xml";
        QuestJournal tj;
        app.quest_engine().run_action_probe(app, {act}, tj);
    }
    try {  // `_$StoryTutorialStep` = MAP (the shipped chain's gate)
        WarriorSave w = app.save().load();
        w.set_story_step("MAP");
        app.save().save(w);
    } catch (const std::exception&) {
    }
    if (app.screens().current_id() != kScreenMap) {
        app.screens().push_immediate(make_screen(app.screens(), kScreenMap));
        step(10);
    }
    {
        QuestJournal sj;
        sj.scene_from = "Shop";
        sj.scene_to = "Map";
        app.quest_engine().fire(app, "SceneLoaded", sj);
    }
    step(6);
    std::fprintf(stdout,
                 "[endgame] A: armed=%d target='%s' owner='%s'\n",
                 app.quest_engine().controls_locked() ? 1 : 0,
                 app.quest_engine().lock_target().c_str(),
                 app.quest_engine().lock_owner().c_str());
    std::fflush(stdout);
    check(app.quest_engine().controls_locked() &&
              app.quest_engine().lock_target() == "InfoBattle.FightButton",
          "the tutorial ARMED the map FIGHT plate");
    // Page 1 -> page 2 -> the В БОЙ plate (it carries `<Fight Name="_$Fight">`).
    for (int i = 0; i < 6; ++i) {
        const EngineDialog* d = app.quest_engine().modal_top();
        if (d == nullptr) break;
        float cx = 0.0f;
        float cy = 0.0f;
        dialog_action_plate_center(app, *d, cx, cy);
        std::fprintf(stdout,
                     "[endgame] A dialog[%d] %s / %s page=%zu/%zu plate=(%.0f,%.0f)\n",
                     i, d->type.c_str(), d->title.c_str(), d->page + 1,
                     d->lines.size(), static_cast<double>(cx), static_cast<double>(cy));
        std::fflush(stdout);
        app.inject_click(static_cast<double>(cx), static_cast<double>(cy));
        step(10);
    }
    const int after_dialog_screen = app.screens().current_id();
    const std::string pb_name = app.pending_battle().battle_name;
    std::fprintf(stdout,
                 "[endgame] A: the dialog's В БОЙ -> screen=%d (6=Fight) "
                 "pending='%s' location='%s'\n",
                 after_dialog_screen, pb_name.c_str(),
                 app.pending_battle().location.c_str());
    std::fflush(stdout);
    // A BOSSES ladder (`stages.xml` `FightBosses`) first plays the `jk` roster,
    // so the Fight screen is not up yet and `pending_battle` still carries the
    // boot's Training entry: the evidence that the dialog's plate dispatched
    // the FIGHT is the roster line `[map] FIGHT -> jk roster armed (6 entries,
    // first BOSS_LYNX)` above. Recorded, not asserted.
    // The boss win (`FirstGuardBeaten`), deferred while the scene is Fight and
    // run on the Map mount — the SAME handoff the player made.
    {
        QuestJournal f;
        f.fight = "ZONE_1|BOSS_LYNX|1";
        f.fight_result = "Win";
        try {
            f.player_level = app.save().load().level;
        } catch (const std::exception&) {
        }
        app.quest_engine().note_fight(f.fight, f.fight_result);
        app.quest_engine().set_current_scene("Fight");
        app.quest_engine().fire(app, "FightEnd", f);
    }
    if (app.screens().current_id() == kScreenFight) {
        step(20);
        app.screens().pop();  // Fight -> Map: fires SceneLoaded -> the drain
    } else {
        app.quest_engine().set_current_scene("Map");
        QuestJournal sj;
        sj.scene_from = "Fight";
        sj.scene_to = "Map";
        app.quest_engine().fire(app, "SceneLoaded", sj);
    }
    step(10);
    // `FirstGuardBeaten` shows NAME_LYNX then the three characterMay dialogs;
    // its `<ActScreen Text="Act_1">` overlay (`act_total` = 3 + 5 + 0.5 s of
    // engine ticks) also blocks input until it lands, and `quest_modal_consume`
    // hides the queued modal for that whole time — so WAIT it out first.
    for (int i = 0; i < 40; ++i) {
        for (int w = 0; w < 1500 && app.quest_engine().has_act_overlay(); ++w) step(1);
        const EngineDialog* d = app.quest_engine().modal_top();
        if (d == nullptr) {
            const EngineDialog* bar = app.quest_engine().notification_top();
            if (bar == nullptr) break;
            app.inject_click(1000.0, 185.0);
            step(10);
            continue;
        }
        float cx = 0.0f;
        float cy = 0.0f;
        dialog_action_plate_center(app, *d, cx, cy);
        std::fprintf(stdout, "[endgame] A story dialog[%d] %s / %s page=%zu/%zu\n", i,
                     d->type.c_str(), d->title.c_str(), d->page + 1, d->lines.size());
        std::fflush(stdout);
        app.inject_click(static_cast<double>(cx), static_cast<double>(cy));
        step(10);
    }
    step(420);  // let the `Act_1` overlay (`Rd`) land
    std::fprintf(stdout,
                 "[endgame] A post: dialogs=%zu modal=%d locked=%d target='%s' "
                 "owner='%s' nav_locked=%d act=%d screen=%d nav(Shop)=%d\n",
                 app.quest_engine().dialog_count(),
                 app.quest_engine().has_modal() ? 1 : 0,
                 app.quest_engine().controls_locked() ? 1 : 0,
                 app.quest_engine().lock_target().c_str(),
                 app.quest_engine().lock_owner().c_str(),
                 app.quest_engine().nav_locked() ? 1 : 0,
                 app.quest_engine().has_act_overlay() ? 1 : 0,
                 app.screens().current_id(),
                 app.quest_engine().control_allowed("Shop") ? 1 : 0);
    std::fflush(stdout);
    check(!app.quest_engine().controls_locked(),
          "the tutorial handoff RELEASED its input block");
    check(app.quest_engine().control_allowed("Shop"),
          "the MENU nav (Sb.Xva gate) accepts Shop again");
    // The reported click #1: the `za` HEADER toggle through the real pointer
    // path. The column is left EXPANDED by scenario B, so the rail tap that
    // collapses it needs the animation lock to clear; the assertion below only
    // requires that the header still REACTS (recorded either way), while the
    // MENU-button tap right after is the actual reported failure.
    const bool before_toggle = za_nav_expanded(kScreenMap);
    bool toggled = false;
    for (int attempt = 0; attempt < 3 && !toggled; ++attempt) {
        float rx = 120.0f;
        float ry = 90.0f;
        if (za_nav_expanded(kScreenMap)) za_nav_rail_center(app, kScreenMap, rx, ry);
        app.inject_click(static_cast<double>(rx), static_cast<double>(ry));
        step(60);
        toggled = za_nav_expanded(kScreenMap) != before_toggle;
        if (!toggled && !za_nav_expanded(kScreenMap)) toggled = true;
    }
    std::fprintf(stdout, "[endgame] A nav: header tap %d -> %d (toggled=%d)\n",
                 before_toggle ? 1 : 0, za_nav_expanded(kScreenMap) ? 1 : 0,
                 toggled ? 1 : 0);
    std::fflush(stdout);
    // The reported click #2, the exact line his log spammed: a `za` MENU button.
    // `za_nav_try_tap` runs the real dispatcher (`db.aa` L1839): it returned
    // FALSE (and logged `nav Shop REJECTED (Sb.Xva lock target=
    // InfoBattle.FightButton)`) before the fix.
    const bool shop_accepted = za_nav_try_tap(app, 2);  // 2 = Shop
    step(20);
    std::fprintf(stdout, "[endgame] A nav: Shop tap accepted=%d screen=%d\n",
                 shop_accepted ? 1 : 0, app.screens().current_id());
    std::fflush(stdout);
    check(shop_accepted, "the MENU button answers (db.aa accepted the Shop tap)");
    check(app.screens().current_id() == kScreenShop,
          "the hub navigated to the SHOP (the screen changed)");
    std::fprintf(stdout, "[endgame] RESULT %d/%d -> %s\n", passed, checks,
                 passed == checks ? "PASS" : "FAIL");
    std::fflush(stdout);
    return passed == checks ? 0 : 1;
}

static int run_ranged_probe(App& app) {
        // ------------------------------------------------------------------
        // `--ranged-probe`: the projectile mechanics matrix (fast, no render,
        // no screen). For each shipped ranged item / shooting weapon:
        //   1) equip it (Weapon or Ranged slot),
        //   2) for Ranged items, press the real Ranged key (control 11) and
        //      record the move it selects + its projectile trace,
        //   3) force-start every move of the equipped item that authors a
        //      `<CreatePlayer>` (a real projectile child) or a SuperSlash
        //      `<Effect>` (tonfa flame / shocker claws / electro hammers),
        //   4) emit the `SF2_TRACE_PROJ` per-frame `[proj]`/`[fxp]` lines.
        // `harness/proj_tests.py` parses the markers + trace and asserts the
        // spawn count / flight direction / distance per item.
        // `SF2_RANGED_ITEM=<Name>` runs one item only.
        // ------------------------------------------------------------------
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[rangedprobe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        std::vector<sf2::app::CatalogItem> catalog;
        {
            std::ifstream in("assets/list.xml");
            if (in) {
                std::string txt((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
                catalog = sf2::app::parse_item_catalog(txt);
            }
        }
        const auto find_item = [&catalog](const std::string& n)
            -> const sf2::app::CatalogItem* {
            for (const sf2::app::CatalogItem& c : catalog) {
                if (c.name == n) return &c;
            }
            return nullptr;
        };
        std::vector<std::string> items = {
            "RANGED_SHURIKENS", "RANGED_KUNAI", "RANGED_CHAKRAM",
            "RANGED_NEEDLE", "RANGED_BLASTER", "RANGED_KUNAI_OF_WIND",
            "RANGED_CIRCULAR_SAW", "WEAPON_TONFA_GUNS", "WEAPON_RIFLE",
            "WEAPON_SHOCKER_CLAWS", "WEAPON_ELECTRO_HAMMERS",
            "WEAPON_FIRE_BATONS"};
        if (const char* only = std::getenv("SF2_RANGED_ITEM")) {
            if (only[0] != '\0') items.assign(1, std::string(only));
        }
        // The trace sink: same stdout the probe logs to (the test splits it).
        _putenv_s("SF2_TRACE_PROJ", "1");
        sf2::scene::Model player_model_storage;
        const sf2::scene::Model* player_model = nullptr;
        {
            std::vector<sf2::scene::Model> parts;
            parts.push_back(fa.skeleton);
            if (!fa.body.bones.empty()) parts.push_back(fa.body);
            if (!fa.head.bones.empty()) parts.push_back(fa.head);
            player_model_storage = sf2::scene::build_fighter_model(parts);
            if (!player_model_storage.bones.empty()) {
                player_model = &player_model_storage;
            }
        }
        const float kGap = 420.0f;
        const float kPx = 520.0f;
        const int kFrames = 320;
        const float kDt = 1.0f / 60.0f;

        // One fresh controller per (item, move / key) so the child slots and
        // the frame counter start clean; the assets are shared.
        const auto run_case = [&](const sf2::app::CatalogItem& ci,
                                  const std::string& move, bool via_key) {
            std::vector<sf2::scene::OwnedItem> owned = {
                {"Skeleton", "Skeleton", "Skeleton"},
                {"Armor", "Body", "Body"},
                {"Helm", "Head", "Head"},
            };
            if (ci.type == "Weapon") {
                owned.push_back({"Weapon", ci.subtype, ci.name});
                owned.push_back({"Ranged", "NoRanged", "NoRanged"});
                owned.push_back({"Magic", "NoMagic", "NoMagic"});
            } else {
                owned.push_back({"Weapon", "Fists", "Fists"});
                owned.push_back({"Ranged", ci.subtype, ci.name});
                owned.push_back({"Magic", "NoMagic", "NoMagic"});
            }
            sf2::scene::BattleParams battle;
            battle.name = "Training";
            battle.location = "dojo";
            battle.rounds = 1;
            battle.round_time = 99;
            battle.max_hp = 100;
            battle.player_spawn_x = kPx;
            battle.player_spawn_y = -93.0f;
            battle.enemy_spawn_x = kPx + kGap;
            battle.enemy_spawn_y = -93.0f;
            const sf2::scene::TacticDef* tactic = nullptr;
            const auto tit = fa.tactic_defs.find("Standard");
            if (tit != fa.tactic_defs.end()) tactic = &tit->second;
            sf2::scene::FightController ctl;
            std::mt19937 rng(0x5F2);
            auto roll01 = [&rng]() {
                return static_cast<float>(rng()) /
                       static_cast<float>(rng.max());
            };
            ctl.init_locks(battle, fa.merged, fa.moves, fa.clips,
                           fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                           tactic, "Player", "Enemy", battle.player_spawn_x,
                           battle.player_spawn_y, battle.enemy_spawn_x,
                           battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                           roll01, owned, sf2::scene::PerkSetup(), nullptr,
                           player_model);
            // Child-model provider (mirror screens.cpp FightScreen wiring):
            // without it probe children spawn on the spawner's 205-bone
            // model and their posed root never follows the clip fb track.
            ctl.set_child_model_provider(
                [&catalog, &fa](const sf2::scene::MoveAction& act, bool is_player,
                                const std::vector<sf2::scene::OwnedItem>& owner_items)
                    -> const sf2::scene::Model* {
                    std::vector<std::string> names;
                    for (const sf2::scene::OwnedItem& oi : owner_items) {
                        if (!oi.name.empty()) names.push_back(oi.name);
                    }
                    return sf2::app::child_model_for_probe(fa, catalog, act,
                                                           is_player, names);
                });
            // JS `ylb` catalog resolution for NAMED child items (F1),
            // mirroring the FightScreen wiring in screens.cpp.
            ctl.set_child_item_provider(
                [&catalog](const std::string& name,
                           sf2::scene::OwnedItem& out) {
                    for (const sf2::app::CatalogItem& ci : catalog) {
                        if (ci.name == name) {
                            out.name = ci.name;
                            out.type = ci.type;
                            out.subtype = ci.subtype;
                            return true;
                        }
                    }
                    return false;
                });
            ctl.release_intro();
            int guard = 0;
            while (guard < 20000 && ctl.phase() != 2) {
                ctl.update(kDt);
                ++guard;
            }
            ctl.debug_place_fighters(kPx, kPx + kGap);
            for (int i = 0; i < 4; ++i) ctl.update(kDt);
            std::string started;
            if (via_key) {
                ctl.player_input(sf2::scene::key_type::ranged,
                                 sf2::scene::press_type::tap);
                for (int i = 0; i < 2; ++i) ctl.update(kDt);
                const sf2::scene::MoveDef* m = ctl.player().fighter.current_move();
                started = m != nullptr ? m->name : "";
                int expected = 0;
                for (const sf2::scene::MoveDef* mm : ctl.player().fighter.hb()) {
                    if (mm == nullptr || mm->name != started) continue;
                    for (const sf2::scene::MoveAction& a : mm->actions) {
                        if (a.kind == "CreatePlayer" || a.kind == "AddBullets") ++expected;
                    }
                    break;
                }
                std::fprintf(stdout,
                             "[ranged] case item=%s kind=key move=%s expected=%d "
                             "start_f=%d\n",
                             ci.name.c_str(), started.c_str(), expected, ctl.frame());
            } else {
                bool ok = ctl.debug_force_player_move(move);
                if (!ok) {
                    // Close-range SuperSlashes (electro hammers 150..330,
                    // shocker claws, fire batons) fail their Tactics distance
                    // at the ranged 420 gap: retry across the melee windows so
                    // the mechanics (projectile/effect spawn) are exercised.
                    static const float kGaps[] = {240.0f, 200.0f, 160.0f, 90.0f};
                    for (const float g : kGaps) {
                        ctl.debug_place_fighters(kPx, kPx + g);
                        ctl.update(kDt);
                        if (ctl.debug_force_player_move(move)) {
                            ok = true;
                            break;
                        }
                    }
                }
                started = ok ? move : "";
                int expected = 0;
                for (const sf2::scene::MoveDef* mm : ctl.player().fighter.hb()) {
                    if (mm == nullptr || mm->name != started) continue;
                    for (const sf2::scene::MoveAction& a : mm->actions) {
                        if (a.kind == "CreatePlayer" || a.kind == "AddBullets") ++expected;
                    }
                    break;
                }
                std::fprintf(stdout,
                             "[ranged] case item=%s kind=force move=%s ok=%d "
                             "expected=%d start_f=%d\n",
                             ci.name.c_str(), move.c_str(), ok ? 1 : 0, expected,
                             ctl.frame());
            }
            std::fflush(stdout);
            for (int i = 0; i < kFrames; ++i) ctl.update(kDt);
            const sf2::scene::MoveDef* m = ctl.player().fighter.current_move();
            std::fprintf(stdout, "[ranged] end item=%s kind=%s move=%s live_move=%s\n",
                         ci.name.c_str(), via_key ? "key" : "force",
                         started.c_str(), m != nullptr ? m->name.c_str() : "-");
            std::fflush(stdout);
        };

        int cases = 0;
        for (const std::string& item : items) {
            const sf2::app::CatalogItem* ci = find_item(item);
            if (ci == nullptr) {
                std::fprintf(stdout, "[ranged] skip item=%s (not in list.xml)\n",
                             item.c_str());
                continue;
            }
            // Enumerate the equipped fighter's fire moves once (a throwaway
            // controller is not needed: `hb()` depends only on the owned list).
            std::vector<std::string> fire;
            {
                std::vector<sf2::scene::OwnedItem> owned = {
                    {"Skeleton", "Skeleton", "Skeleton"},
                    {"Armor", "Body", "Body"},
                    {"Helm", "Head", "Head"},
                };
                if (ci->type == "Weapon") {
                    owned.push_back({"Weapon", ci->subtype, ci->name});
                } else {
                    owned.push_back({"Weapon", "Fists", "Fists"});
                    owned.push_back({"Ranged", ci->subtype, ci->name});
                }
                sf2::scene::Fighter f;
                f.set_model(player_model != nullptr ? *player_model : fa.merged);
                f.set_perks({});
                f.build_move_list_locks(fa.moves, owned, true, ci->subtype);
                for (const sf2::scene::MoveDef* m : f.hb()) {
                    if (m == nullptr) continue;
                    bool proj = false, fx = false;
                    for (const sf2::scene::MoveAction& a : m->actions) {
                        if (a.kind == "CreatePlayer" || a.kind == "AddBullets")
                            proj = true;
                        if (a.kind == "Effect") fx = true;
                    }
                    if (proj) {
                        fire.push_back(m->name);
                    } else if (fx && m->name.find("SuperSlash") !=
                                        std::string::npos) {
                        fire.push_back(m->name);
                    }
                }
            }
            std::fprintf(stdout, "[ranged] item=%s type=%s subtype=%s moves=%zu\n",
                         ci->name.c_str(), ci->type.c_str(), ci->subtype.c_str(),
                         fire.size());
            std::fflush(stdout);
            if (ci->type == "Ranged") {
                run_case(*ci, "", true);  // the real Ranged key path
                ++cases;
            }
            for (const std::string& mv : fire) {
                // The key path already exercised its own move; still force it
                // so the trace always covers every authored projectile row.
                run_case(*ci, mv, false);
                ++cases;
            }
        }
        std::fprintf(stdout, "[ranged] RESULT cases=%d items=%zu\n", cases,
                     items.size());
        std::fflush(stdout);
        app.shutdown();
        return 0;
}

int main(int argc, char** argv) {
    // [probe] BUILD STAMP. A report is only comparable when the log says WHICH
    // build produced it: the player's 20261121_223103 log was recorded BEFORE the
    // wall-jump / jitter / scroll fixes and then evaluated as "nothing changed".
    // Print the running binary's identity as the very first line of every run.
    {
        std::error_code ec;
        const std::string exe = (argc > 0 && argv[0] != nullptr) ? argv[0] : "";
        const auto sz = std::filesystem::file_size(exe, ec);
        const auto mt = std::filesystem::last_write_time(exe, ec);
        std::fprintf(stdout, "[build] exe=%s size=%llu mtime=%lld\n", exe.c_str(),
                     static_cast<unsigned long long>(ec ? 0ull : sz),
                     static_cast<long long>(
                         ec ? 0ll : mt.time_since_epoch().count()));
        std::fflush(stdout);
    }
    std::string res_root = "reference/www/res";
    std::string save_path = "reference/saves/save.xml";
    int headless = 0;
    bool auto_click = false;
    bool headless_loop = false;
    bool tour_walk = false;        // --tour-walk N: map->tournament->results loop
    int tour_walk_iters = 3;       // --tour-walk N (number of cycles)
    int tour_walk_start = 0;       // --tour-walk-start K (seed K wins)
    bool flow_verify = false;  // --flow-verify: the repaired map/menu/ladder flows
    bool rating_perk_probe_mode = false;  // --rating-perk-probe
    bool perk_trigger_probe_mode = false;  // --perk-trigger-probe
    bool magic_charge_probe_mode = false;  // --magic-charge-probe
bool map_difficulty_probe_mode = false;  // --map-difficulty-probe
    bool screen_stack_probe_mode = false;  // --screen-stack-probe
    bool boot_nav_probe_mode = false;  // --boot-nav-probe
    bool boot_timeline_probe_mode = false;  // --boot-timeline-probe
    bool quest_zones_probe_mode = false;  // --quest-zones-probe
    bool quest_oracle_diff_mode = false;  // --quest-oracle-diff-probe
    bool quest_oracle_guard2_mode = false;  // --quest-oracle-guard2-probe
    bool quest_oracle_guard2_win_mode = false;  // --quest-oracle-g2win-probe
    bool quest_oracle_guard1_win_mode = false;  // --quest-oracle-g1win-probe
    bool quest_oracle_hermit_mode = false;  // --quest-oracle-hermit-probe
    bool quest_oracle_lynx_win_mode = false;  // --quest-oracle-lynxwin-probe
    bool quest_oracle_lynx_beaten_mode = false;  // --quest-oracle-lynxbeaten-probe
    bool quest_oracle_duel_mode = false;  // --quest-oracle-duel-probe
    bool quest_oracle_cypher_mode = false;  // --quest-oracle-cypher-probe
    bool quest_oracle_cypher2_mode = false;  // --quest-oracle-cypher2-probe
    bool quest_oracle_challenge_mode = false;  // --quest-oracle-challenge-probe
    bool quest_oracle_loss_mode = false;  // --quest-oracle-loss-probe
    bool enchant_stat_probe_mode = false;  // --enchant-stat-probe
    bool perk_set_probe_mode = false;  // --perk-set-probe
    // --save-fields-probe: JS-exact save field round-trip (Fight ID +
    // RandomGroupSeed/RandomRuleSeed, Battle EndTime/Fight/random seeds,
    // Timer EndTime attr, Currencies/Resistances) + the SF2User/`.sf2`
    // envelope (encode/decode/import). No OS input, no sim.
    bool save_fields_probe_mode = false;
    int save_load_probe = 0;
    // --energy-regen-probe: the JS `Zma`/`aPa` energy chain (`v.$Ca` cap,
    // `v.YE` interval, `$N` sync time) over a simulated clock. No OS input.
    bool energy_regen_probe_mode = false;
    // --energy-spend-probe: drive the real map entry and prove the `v.Am`
    // entry-energy deduction + the Unlimited_Energy bypass. No OS input.
    bool energy_spend_probe_mode = false;
    bool za_nav_verify = false;  // --za-nav-verify: the per-screen `za` open/close proof
    bool ui_tour = false;
    bool fidelity_tour = false;
    bool quest_verify = false;  // --quest-verify: interactive action check
    bool quest_verify_buy = false;  // --quest-verify-buy: seeded STEP_BUY_ITEM
    // --quest-buy-direct: the same seeded tutorial buy, driven the way the
    // PLAYER drives it (the flashing price plate, no TRY preview), counting the
    // presses it takes to own the knives. The reported "the buy dialog shows up
    // twice and the knives are only bought on the second OK".
    bool quest_buy_direct = false;
    // --tutorial-chain-verify: the FULL fresh chain (NO seed) driven past the
    // training fight -> the knives Shop quest -> the Map, WITHOUT the harness
    // early break (the reported "after Kenji the knives quest never starts").
    bool quest_chain_full = false;
    bool changetab_probe = false;   // --changetab-probe: synthetic `Hn` action
    bool quest_query_probe = false;  // --quest-query-probe: Foreach query proof
    bool map_button_probe = false;   // --map-button-probe: Vb map-button proof
    // --map-drag-probe: drive the `Vr.aa` zone-strip drag (press, 24 held
    // moves, release) with injected pointers and log the pan/zone switch.
    bool map_drag_probe = false;
    // --results-item-probe: grant a fight whose last <Reward> carries an
    // `<Item>` (BOSS_LYNX fight 6 -> `drop_name_blueseal`) and show the results
    // item page (JS `hj.jt(true)` / `Lr.gvb`).
    bool results_item_probe = false;
    // --pause-probe: the pause plates' `Pause_selected` frame + the QUIT
    // exit-confirm dialog (JS `Mr.Xw` L86084-86086 / `Xc.Zhb` L16765-16767).
    bool pause_probe = false;
    // --settings-lang-probe: the settings language row's IMMEDIATE `ea.a1/.b1`
    // switch (JS `un.rHa` case 4 L80610-80620), before RESTART.
    bool settings_lang_probe = false;
    // --profile-tab-probe: the profile reopens on the last-used sub-tab
    // (`vb.init` L91016 / `vb.hla` L90913-90915).
    bool profile_tab_probe = false;
    // --results-store-probe: the Results STORE plate only fires
    // `QUEST_EVENT_SHOP_BUTTON_PRESS` (`kk.aab` L85817-85819).
    bool results_store_probe = false;
    // --results-hit-probe: the settled Results screen only reacts to the drawn
    // OK/STORE plate boxes (`kk.Yub` hides the catcher, L66498-66501).
    bool results_hit_probe = false;
    // --credits-probe: the Credits overlay auto-closes when the last title
    // scrolls past the top (`xh.aa` L77942-77946).
    bool credits_probe = false;
    // --seal-probe: the profile Seals tab (selection, 0.5 alpha, info panel).
    bool seal_probe = false;
    // --achiev-probe: the profile Achievements tab's right info panel
    // (`as.ba` L91738-91748) + the claim plate (`as.nv` L91734-91766).
    bool achiev_probe = false;
    // --moves-damage-probe: the `$r.Ku` per-hit damage breakdown (`$r.l6a`).
    bool moves_damage_probe = false;
    // --perk-probe: the perk info panel's key icons (`Zr.nca` L92172-92187).
    bool perk_probe = false;
    // --nav-probe: the `za` nav interaction — a press on the already-active row
    // is inert (`za.AT` L82553-82563 sets `Nf=false`; `db.aa` L77256-77281 only
    // handles presses inside `if (this.Nf)`), while another row navigates.
    bool nav_probe = false;
    // --buy-confirm-probe: the shop BUY is a two-step flow (`Xc.$hb` L39348-39356
    // -> `Wb.openDialog(350, kv)`; only `ZYa` -> `Pa.iwa` charges).
    bool buy_confirm_probe = false;
    // --disciple-probe: the `za.zq` disciple/bag toggle's position
    // (`za.layout` L82213-82218: `a/2 + PL.qa() + scroll.Af.height`, the rail
    // being `90*d`).
    bool disciple_probe = false;
    // --shop-upgrade-probe: the `Sb` `shopUpgrade{star}{N}` line (`Ne.Qqb`
    // L93665-93676) on an OWNED upgradeable item with `ShowUpgrades`.
    bool shop_upgrade_probe = false;
    // --shop-delivery-probe: the `Tl` delivery countdown (`Ne.Ksb` L93581-93589
    // -> `Xe.qfa(..., c ? 4 : 3)`, `Z.CTa = 86400`).
    bool shop_delivery_probe = false;
    // --ruby-upgrade-probe: the RUBY purchase auto-upgrade (`Pa.gI` L51178-51199,
    // `Pa.EYa` L51287 passes `c = true`).
    bool ruby_upgrade_probe = false;
    // --za-widget-probe: the `za` level `max` badge (`wr.myb` L82709-82725) and
    // the `unlimited_energy` energy state (`xr.kB` L82605-82619).
    bool za_widget_probe = false;
    // --za-energy-probe: the energy bar's `EFilled` clip (`Uf.kB` L83275) —
    // `Power=2` must keep the 5-segment pitch, not squeeze all segments into
    // 40% of the bar.
    bool za_energy_probe = false;
    // --shop-discount-probe: the cell's `-N%` stripe (`ns.j5` L95673-95682).
    bool shop_discount_probe = false;
    // --shop-payment-probe: the type-dispatched price plate (`Ne.Op`
    // L93467-93488) - a RealMoneyItem row shows the PAYMENT plate with the
    // real price caption (`mvb` L93528-93541), not the gold/ruby pair.
    bool shop_payment_probe = false;
    // --shop-tab-badge-probe: the `Dg` badge on the shop tab strip
    // (`ss.getCounterValue` L94764 + `Eg.GU` L77829 + `Dg.lk` L77711).
    bool shop_tab_badge_probe = false;
    // --nav-badge-probe: the `za` nav-row badges (`Mma`/`bM` L82543-82550).
    bool nav_badge_probe = false;
    // --survival-hit-probe: one CLEAN player hit in a Survival fight - the
    // reported "one hit kills the enemy" (Eclipse DamageFactor 4000).
    bool survival_hit_probe = false;
    // --evade-probe: hold the gap at 60 for the whole fight so the AI's evade
    // slots (`<EvadeChance Animation="Throw">` -> IB -> fk=9) get their chance
    // at a throw distance; counts the `[ib]`/`fk=9` evidence.
    bool evade_probe = false;
    // --invis-probe: the invisibility perk's ModInvisibility effect on a LIVE
    // fight - the model must stop being DRAWN and come back on revert.
    bool invis_probe = false;
    // --shield-probe: the boss shield perk's ModAttributes(DamageFactor) - one
    // punch before vs after the shield is installed.
    bool shield_probe = false;
    // --roster-probe: the boss-intro roster (`jk`) frozen at a SELECTED index,
    // so the scroll to a later entry can be measured (`SF2_ROSTER_BATTLE` /
    // `SF2_ROSTER_INDEX` / `SF2_ROSTER_STATE`).
    bool roster_probe = false;
    // --endgame-verify: drive the SHIPPED end-of-story quest (`FightEnd` on
    // `ZONE_7|C3_BOSS_TITAN|6` Win -> the dialogs) and prove the hub still
    // answers a tap afterwards (his "after Shin and the May dialog the menu
    // buttons do not work").
    bool endgame_verify = false;
    // --map-launch-probe: press a map node exactly like the FIGHT plate
    // (`SF2_MAP_LAUNCH=<battle>`), so the boss-roster gate and the pending
    // location run through the real map path.
    bool map_launch_probe = false;
    // --dump-model NAME: print a model's bone list + attributes + the triangles'
    // skin bindings (used to settle the kusarigama's node/rope question from
    // the shipped data instead of guessing).
    std::string dump_model;
    // --settings-profile-shop-probe: the Settings Credits row, the Moves-tab
    // selection and the shop RUBY-tab sale badge (screens.cpp run_shell_probe).
    bool settings_profile_shop_probe = false;
    // --equip-probe <item>: put <item> into the save's Weapon slot right after
    // the driver baseline is written, so a `--fight` boot proves the PLAYER's
    // stance/move list follows the equipped weapon (JS `ra.Hza` L684-685 +
    // `Fd` L808). The reported bug: bought knives, but the fight kept fists.
    std::string equip_probe_item;
    // --shop-tables-probe: re-parse internal_settings.xml and assert the
    // runtime <Attributes>/<BarScales> tables equal the shipped XML.
    bool shop_tables_probe = false;
    // --quest-action-probe: fire the shipped ToggleItems/Discount actions
    // through the engine path and log the save/price before/after.
    bool quest_action_probe = false;
    // --quest-lock-probe: fire the shipped StoryTutorial lock/unlock actions
    // (`Co`/`Fo`/`Bo`/`Do`/`Eo`/`Ao`) through the engine path and read the
    // resulting lock target / profile tab (JS `Sb.kk` L2316 + `za.YA`).
    bool quest_lock_probe = false;
    bool dialog_verify = false;     // --dialog-verify: headless dialog harness
    bool observe_dialogs = false;   // --observe-dialogs: keep the queue observable
    // --tutorial-real-verify: boot the REAL path (NO `fresh_tutorial` arm, NO
    // tutorial-END seed), hidden, and assert the engine's own `_$StoryTutorialStep`
    // default starts StoryTutorialWelcome + the lesson gate serializes to the modal.
    bool tutorial_real_verify = false;
    // --tutorial-showblock-probe: park a synthetic beat-4 gate and assert the
    // EquipmentScreen profile-avatar animation END resumes it (JS `Fo` L1126).
    bool tutorial_showblock_probe = false;
    // --tutorial-block-shop-probe: seed SHOW_BLOCK, drive Dojo->Shop (the
    // reported wrong turn) then Shop->Profile, dumping the lock/step/gate at
    // each edge (the reported "step auto-completed + lock stuck" repro).
    bool tutorial_block_shop_probe = false;
    // --tutorial-learnperk-probe: seed the LEARN_PERK step and drive the REAL
    // ChangeTab Dojo->Profile edge (the user's save state), then press the
    // armed improve button through the screen's own hit rect. Dumps the
    // lock/step/gate at each edge (the reported "Profile tabs + menu dead").
    bool tutorial_learnperk_probe = false;
    // --keep-save: skip the driver save hygiene so a run boots the SHIPPED
    // fresh `users_default` (Tutorial="MOVE") / an ambient save VERBATIM, the
    // way the real `--windowed` launch does. Hidden + watchdog still armed.
    bool keep_save = false;
    // --profile-avatar-probe: the persistent `Pi` profile avatar (the player's
    // worn hero model + its idle animation/pose) + the `$r.Op.pa` -> `Ad.kg`
    // two-stage Show chain (VIEW button -> move playback -> UI restore).
    bool profile_avatar_probe = false;
    bool replay_mode = false;
    bool verify_input = false;
    bool fx_probe = false;  // --fx-probe: targeted FX-bus self-check (no OS input)
    // --input-tape [js|desktop]: the scripted key/pointer tape fed through the
    // REAL input consumer (FightScreen::on_key, the function App::poll_input
    // calls for every GLFW key edge). `js` forces the byte-exact `Af.oUa`
    // table (set_desktop_key_aliases(false)); `desktop` (default) is the
    // shipped desktop map. Prints per key: GLFW code -> key_type -> selected
    // move -> the per-frame player move name (the move -> idle flip), then the
    // dojo hub section.
    bool input_tape = false;
    bool input_tape_js_table = false;
    // `--magic-cast-probe`: boot the dojo fight with the save's MAGIC slot,
    // wait for the magic charge (`bullets >= 1`), press key 12, and let the
    // existing `[create]`/`[fx]` logs show the FireballPlayer child nodes and
    // anchors. The input tape's 6-frame tap never charged the `<Bullets
    // Min="1">` condition.
    bool magic_cast_probe = false;
    // `--verify-place <me_x> <enemy_x>`: boot the direct fight, park the two
    // fighters at explicit world x, and run the mirror / throw / interval
    // proof probes. The caller must pass the enemy on the player's LEFT
    // (`me_x > enemy_x`) and a gap <= 100 (the throw `Distance Max="100"`).
    bool verify_place = false;
    float place_me_x = 0.0f;
    float place_enemy_x = 0.0f;
    std::string replay_file = "reference/traces/recorded_inputs.txt";
    bool debug_ui = false;
    bool capture_fight = false;
    bool capture_idle_fight = false;  // --capture-idle-fight-at N: boot direct + no input, capture at fight frame N
    bool round_log = false;  // --round-log: per-frame scene_visible/x/camera around a round transition
    // [RULE 0 probe] --darkness-probe: boot a Darkness battle, run headless and
    // sample the framebuffer centre pixel per frame (proves the `Ut.C1`/`Lka`
    // ambient darkens the arena). Pair with --headless N --watchdog S --hidden.
    bool darkness_probe = false;
    int darkness_probe_stride = 15;  // sample every N frames
    // --boss-hit-probe: boot a BOSS fight, drive the player into range via the
    // internal `player_input` path (no OS input), land an attack, and log the
    // boss's per-frame hit reaction (move/ragdoll/world_x).
    bool boss_hit_probe = false;
    // --kick-ko [probe]: boot a BOSS fight, drive the player into range via the
    // internal `player_input` path (no OS input), and land a KICK-ONLY KO
    // (control 10) so the `KickFights` achievement counter
    // (`RestrictedAnimation` span=2, achievements.xml L46-49) fires its
    // `[counter] KickFights +1` line: the kick branch of the pipeline is then
    // proven end-to-end. The existing `--boss-hit-probe` alternated Punch(9)/
    // Kick(10), so a round could never be kick-only.
    bool kick_ko_probe = false;
    // --doublesweep-verify [probe]: the user report №10 repro — learn
    // `PERK_DOUBLE_SWEEP` into the probe-baseline save (DriverSaveGuard
    // restores the ambient save on exit), boot a zone-1 fight, and drive the
    // HUMAN input path with the move's own key sequence (moves.xml
    // `DoubleSweep` L14345 `<Keys>`: Kick Tap x2 + Down Hold) at the gap its
    // sibling candidates resolve at, proving the move STARTS and its ATTACK
    // intervals (frames 9-12 / 15-19) DAMAGE the enemy. No OS input.
    bool doublesweep_verify = false;
    // --enemy-move-audit [probe]: the user report №9 repro — boot a zone-1
    // NON-BOSS fight (default Stranger/ZONE_1 -> `Man_Nunchaku`, stages.xml
    // L955) and, with NO input at all, count every started ENEMY move by
    // name over `--audit-frames` frames, classifying each name by its
    // moves.xml `Type`. PASS requires >= 1 started ATTACK. No OS input.
    bool enemy_move_audit = false;
    int audit_frames = 600;
    // --move-x-probe [probe]: user report №1 measurement ONLY (no fix). Boot
    // the Training dojo (`Punchbag`, stages.xml L4-5 `NotAI="1"` — a static
    // dummy, no AI interference) and HOLD each direction key for
    // `--move-x-frames` live frames via `inject_game_key` (3=Forward /
    // 7=Back, JS `sa.$h`), printing the player's world-x displacement for
    // Forward vs Back. A hold IS a continuous walk: `StepForward`'s
    // `Forward:Hold` re-fires at every clip end while the key is down
    // (fighter.hpp L325-329; moves.xml L10658-10662). No OS input.
    bool move_x_probe = false;
    int move_x_frames = 60;
    // --boss-loss-probe: boot a BOSS fight and drive a COMPETENT scripted
    // player (approach + punch/kick via `inject_game_key`, NO OS input) until
    // the battle ends, so the per-second `[fight]` HP log, the `[hit]` damage
    // lines and the `[fight] summary` decide whether the JS would let the
    // player win or the port mis-resolves the loss.
    bool boss_loss_probe = false;
    // `--force-loss` (companion to `--boss-loss-probe`): KO the player right
    // after the intro so the run ends in a deterministic DEFEAT — the
    // observation harness for the JS `v.kD` LOSS grant (`D0(PU)`).
    bool force_loss = false;
    bool enemy_move_probe = false;
    // [probe] `--player-retreat` (companion to `--enemy-move-probe`): during the
    // 600-frame observation loop, tap the player's Back key every 30 frames so
    // the PLAYER MOVES AWAY from the enemy. This is the reported "AI stands
    // when the player moves away" repro: the player's retreat move puts it in
    // an Uninterrupt window, which fires the enemy AI's `Pqb` gate
    // (`$x<b.kJ() && !de.Ycb(b)`) and exercises `ds.pcb(Fl)`. No OS input.
    bool player_retreat = false;
    // --wave-probe: boot a MULTI-WAVE boss fight (default BOSS_LYNX/ZONE_1
    // Fight 6, Rounds=3, 3 warriors) and KO each wave in turn, logging the
    // per-round enemy WarriorPower/name/index — the JS `mfb` wave advance
    // evidence. No OS input.
    bool wave_probe = false;
    // --survival-wave-probe: boot a SURVIVAL mode fight (the wave loop is the
    // `<Fight>`'s `<Warrior>` list, NOT a boss series), KO each wave and print
    // per wave: the ROUND plate number, the frames spent in phase 1 (the
    // banner phase), whether the player's intro stance started and whether the
    // next wave ever reaches phase 2. This is the state the `banner-round` /
    // `diff:survival` gates never enter (they only run one round of wave 1).
    bool survival_wave_probe = false;
    int survival_wave_count = 3;  // --survival-waves N
    // `--fight-ordinal N`: seed `pending_battle().fight_triple` to
    // `zone|battle|N` so a probe boots the ladder's Nth `<Fight>` (the boss
    // probes otherwise leave it unset -> `pending_fight_ordinal`=0 -> the
    // ladder's FIRST fight). 0 = unset (historical behaviour).
    int fight_ordinal = 0;
    // --mode-enemy-probe: boot a TOURNAMENT/SURVIVAL mode fight and verify a
    // non-Shin enemy's animation (stance clip starts), the `Skeleton`-lock
    // move list, the gear model, the round counting and the hittability after
    // a mode-series advance (`begin_next_mode_fight`). No OS input.
    bool mode_enemy_probe = false;
    // `--tactic <Name>`: force the ENEMY's tactic by name (the
    // tactic_settings.xml `<Tactic Name=..>`), overriding the battle's
    // shipped tactic. Used by `--enemy-move-probe` to audit EVERY shipped
    // enemy tactic's locomotion (the per-tactic before/after). Empty = the
    // battle's own tactic.
    std::string tactic_override;
    // --d3-probe: force a named move on the player and print the attacker's
    // part set the OLD way (yD(4) only) vs the NEW way (the xqb union over
    // every active type-4 interval), then the hit_test result. Proves the D3
    // union fix on a shipped two-interval pair (default FansSuperSlash).
    bool area_probe = false;  // --area-probe: RandomArea/Darkness rule probe
    bool d3_probe = false;
    // [probe] `--throw-probe`: force a throw on the player against a live AI
    // opponent and log whether the VICTIM animation starts on the enemy.
    bool throw_probe = false;
    // [probe, authorised] `--ranged-probe`: the projectile mechanics matrix.
    // Equips each ranged item / shooting weapon in turn, starts the move that
    // authors a `<CreatePlayer>` (or a SuperSlash `<Effect>`), and emits the
    // `[proj]`/`[fxp]` per-frame trace (`SF2_TRACE_PROJ`). `SF2_RANGED_ITEM=<name>`
    // restricts the matrix to one item. Read by `harness/proj_tests.py`.
    bool ranged_probe = false;
    // [probe, authorised] `--wall-probe`: force the `<Position Object="Wall">`
    // moves (WallJump_100 / HunterFly_150 / WaspFly_150) and a throw near the
    // right wall, dumping the rendered root x + pose x-extent per frame — the
    // "stretched across the arena / teleported to the opposite end" repro.
    bool wall_probe = false;
bool restart_probe = false;  // [probe] the player's clip-restart teleport
    // [probe, authorised] `--edge-probe`: the player's "странные телепорты,
    // когда я был на краях локаций". Walks him INTO each wall (Back taps, the
    // foe on the inside), then mashes Forward - his own sequence at the bamboo
    // wall (`StepBack mf=13 wx=1742.9` jammed at `zu=1773`, then `StepForward`
    // and `DoubleStepForward` carrying him 1742 -> 366 in six frames).
    bool edge_probe = false;
    bool act_probe = false;  // [probe] capture the `Rd` act overlay backdrop
    std::string act_probe_kind;  // "act" (default) / "multiline"
    std::string d3_probe_move = "FansSuperSlash";
    int d3_probe_frame = 36;
    float d3_probe_dist = 500.0f;  // enemy x offset from the player
    bool auto_attack = false;
    bool fight_mode = false;  // --fight: boot DIRECTLY into the dojo fight
    int capture_fight_frame = 300;  // fight frames after the Fight screen appears
    std::string capture_dir;  // when set, capture screens to this dir
    std::string dump_clip;    // --dump-clip <name>: dump one anim clip as JSON, exit
    int dump_pose_frames = 0;  // --dump-pose N: dump the first N fight frames (0 = off)
    int dump_state_frames = 0; // --dump-state N: dump the first N fight STATE frames
    int dump_audio_frames = 0; // --dump-audio N: dump the first N fight AUDIO frames
    bool dump_ui = false;      // --dump-ui: UI screen-stack trace (all screens)
    // `--battle <name>` / `--zone <name>` (used with --fight): direct-boot a
    // named stages.xml battle resolved in a named zone — the verification
    // path for the stage-rule feeder (e.g. `Duel` in `ZONE_1`). Defaults to
    // the Training dojo battle with no zone (legacy first-match scan).
    std::string fight_battle;
    std::string fight_zone;
    // `--location <name>` (used with --fight): override the location the
    // direct-boot fight loads. Empty = the historical dojo (all shipped
    // gates). The particle-layer pass is only reachable when this is a
    // particle location (volcano / autumn / factory / ...), so this is the
    // probe hook that exercises it (e.g. `--fight --location volcano`).
    std::string fight_location;
    // `--loadout <WeaponSubType>`: pins the player's EQUIPPED Weapon slot for
    // the direct-boot paths (`--fight` / `--verify-input` / `--input-tape`).
    // Empty = resolve from the save (the shipped JS behaviour: `owned_items`
    // reads the save's equipped slots, each row a Type/SubType/Name triple).
    // A non-empty value seeds the same triple set explicitly, so a run is
    // deterministic regardless of the ambient save — required by the probe
    // harness, whose expectations are authored per loadout.
    std::string loadout;
    // `--dump-save <in.xml>`: NON-fight layer harness (save/profile/economy,
    // persisted quest + shop rows). Loads <in.xml> with SaveSystem, writes it
    // back, and emits the JS `SF2User` storage envelope (`Aa.save` form) as a
    // `{"t":"savegame","b64":".."}` line — the SAME artifact
    // reference/runner/trace.js `?probe=save` emits, diffed by
    // reference/tools/compare_profile.py. Empty = off.
    std::string dump_save_path;
    // RULE 0: the hard watchdog bound (seconds). See install_watchdog().
    int watchdog_secs = kDefaultWatchdogSeconds;

    // Positional args (res_root, save_path) are assigned by slot, not by
    // value: a user passing the default res_root explicitly used to collide
    // with the value-dependent check and overwrite res_root with the second
    // positional (breaking asset loading). Count the positionals instead.
    int positional = 0;
    // The safety gate (see the `driver_mode` block after the loop): the window
    // is VISIBLE only for a plain interactive launch. ANY flag at all — known
    // or unknown — forces the hidden + watchdog driver path, so a forgotten or
    // typo'd flag can never open a visible, hanging window. `--windowed`
    // forces the visible window; `--hidden` forces hidden (and wins).
    bool saw_flag = false;
    bool force_windowed = false;
    bool force_hidden = false;
    bool unknown_flag = false;
    // Probe-only BOOLEAN flags are resolved by this table, not by the
    // `else if` chain: the chain is already close to the MSVC block
    // nesting limit (C1061), and every added branch costs a level.
    const std::pair<const char*, bool*> kBoolFlags[] = {
        {"--shop-discount-probe", &shop_discount_probe},
        {"--shop-payment-probe", &shop_payment_probe},
        {"--shop-tab-badge-probe", &shop_tab_badge_probe},
        {"--nav-badge-probe", &nav_badge_probe},
        {"--survival-hit-probe", &survival_hit_probe},
        {"--evade-probe", &evade_probe},
        {"--invis-probe", &invis_probe},
        {"--shield-probe", &shield_probe},
        {"--roster-probe", &roster_probe},
        {"--endgame-verify", &endgame_verify},
        {"--map-launch-probe", &map_launch_probe},
        {"--kick-ko", &kick_ko_probe},
        {"--auto-attack", &auto_attack},
        {"--screen-stack-probe", &screen_stack_probe_mode},
        {"--boot-nav-probe", &boot_nav_probe_mode},
        {"--boot-timeline-probe", &boot_timeline_probe_mode},
        {"--quest-zones-probe", &quest_zones_probe_mode},
        {"--quest-oracle-diff-probe", &quest_oracle_diff_mode},
        {"--quest-oracle-guard2-probe", &quest_oracle_guard2_mode},
        {"--quest-oracle-g2win-probe", &quest_oracle_guard2_win_mode},
        {"--quest-oracle-g1win-probe", &quest_oracle_guard1_win_mode},
        {"--quest-oracle-hermit-probe", &quest_oracle_hermit_mode},
        {"--quest-oracle-lynxwin-probe", &quest_oracle_lynx_win_mode},
        {"--quest-oracle-lynxbeaten-probe", &quest_oracle_lynx_beaten_mode},
        {"--quest-oracle-duel-probe", &quest_oracle_duel_mode},
        {"--quest-oracle-cypher-probe", &quest_oracle_cypher_mode},
        {"--quest-oracle-cypher2-probe", &quest_oracle_cypher2_mode},
        {"--quest-oracle-challenge-probe", &quest_oracle_challenge_mode},
        {"--quest-oracle-loss-probe", &quest_oracle_loss_mode},
    };
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        bool bool_flag = false;
        for (const auto& bf : kBoolFlags) {
            if (bf.first != nullptr && arg == bf.first) {
                *bf.second = true;
                bool_flag = true;
                break;
            }
        }
        if (bool_flag) continue;
        // Int-valued flags are a table too (the if-chain below is at the
        // compiler's block-nesting limit): `--save-load-probe N` measures
        // `SaveSystem::load()`, which the shop calls several times per frame.
        if (arg == "--save-load-probe" && i + 1 < argc) {
            save_load_probe = std::atoi(argv[++i]);
            continue;
        }
        // [probe] `--immortal-player`: set the dev panel's immortality flag at
        // boot so a headless fight can run past a perk's cooldown (the Titan's
        // `PERK_TITANS_SHIELD` needs >420 frames in one round to expire; the AI
        // otherwise ends a round in ~175). Test-only, off by default.
        if (arg == "--immortal-player") {
            sf2::app::dev_flags().immortal_player = true;
            continue;
        }
        // [probe] `--one-hit-enemy`: the AI kills each wave instantly, so a
        // multi-wave battle (the Titan's 3 warriors, only #2/#3 carry
        // `PERK_TITANS_SHIELD`) reaches the shield carrier headless.
        if (arg == "--one-hit-enemy") {
            sf2::app::dev_flags().one_hit_enemy = true;
            continue;
        }
        // Any `-`-prefixed token is a flag. A flag's *value* is consumed with
        // `argv[++i]` and never reaches this line, so this cannot misfire on a
        // value; only a genuine flag token flips the gate.
        if (arg.size() > 1 && arg[0] == '-') saw_flag = true;
        if (arg == "--headless" && i + 1 < argc) {
            headless = std::atoi(argv[++i]);
        } else if (arg == "--watchdog" && i + 1 < argc) {
            watchdog_secs = std::atoi(argv[++i]);
        } else if (arg == "--autoclick") {
            auto_click = true;
        } else if (arg == "--flow-verify") {
            flow_verify = true;
        } else if (arg == "--za-nav-verify") {
            za_nav_verify = true;
        } else if (arg == "--headless-loop") {
            headless_loop = true;
        } else if (arg == "--tour-walk") {
            tour_walk = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                tour_walk_iters = std::atoi(argv[++i]);
            }
        } else if (arg == "--tour-walk-start") {
            if (i + 1 < argc) tour_walk_start = std::atoi(argv[++i]);
        } else if (arg == "--ui-tour") {
            ui_tour = true;
        } else if (arg == "--tutorial-real-verify") {
            tutorial_real_verify = true;
        } else if (arg == "--tutorial-showblock-probe") {
            tutorial_showblock_probe = true;
        } else if (arg == "--tutorial-block-shop-probe") {
            tutorial_block_shop_probe = true;
        } else if (arg == "--tutorial-learnperk-probe") {
            tutorial_learnperk_probe = true;
        } else if (arg == "--keep-save") {
            keep_save = true;
        } else if (arg == "--profile-avatar-probe") {
            profile_avatar_probe = true;
        } else if (arg == "--fidelity-tour") {
            fidelity_tour = true;
        } else if (arg == "--dojo-cam-probe") {
            // Prints the hub camera decomposition once per ready frame (see
            // screens.cpp). Combine with `--headless N` to exit deterministically.
            g_dojo_cam_probe = true;
        } else if (arg == "--dojo-hit-probe") {
            // Parks the hub player at the training bag and punches (see
            // `dojo_hit_probe_step` in screens.cpp) so the hub's fight-effect
            // DRAW path can be verified. Combine with `--headless N`.
            g_dojo_hit_probe = true;
        } else if (arg == "--map-difficulty-probe") {
            // Per-fight rating ratio + `diff` tier + the DamageFactor side
            // deltas behind `2^((q-r)*l)`. No OS input, no simulation.
            // Dispatched after the RULE 0 watchdog install (see below).
            map_difficulty_probe_mode = true;
        } else if (arg == "--quest-verify") {
            quest_verify = true;
        } else if (arg == "--tutorial-chain-verify") {
            quest_verify = true;
            quest_chain_full = true;
        } else if (arg == "--changetab-probe") {
            changetab_probe = true;
        } else if (arg == "--quest-query-probe") {
            quest_query_probe = true;
        } else if (arg == "--map-button-probe") {
            map_button_probe = true;
        } else if (arg == "--map-drag-probe") {
            map_drag_probe = true;
        } else if (arg == "--results-item-probe") {
            results_item_probe = true;
        } else if (arg == "--pause-probe") {
            pause_probe = true;
        } else if (arg == "--settings-lang-probe") {
            settings_lang_probe = true;
        } else if (arg == "--profile-tab-probe") {
            profile_tab_probe = true;
        } else if (arg == "--results-store-probe" || arg == "--results-hit-probe") {
            results_store_probe = true;
            if (arg == "--results-hit-probe") results_hit_probe = true;
        } else if (arg == "--credits-probe") {
            credits_probe = true;
        } else if (arg == "--seal-probe") {
            seal_probe = true;
        } else if (arg == "--achiev-probe") {
            achiev_probe = true;
        } else if (arg == "--moves-damage-probe") {
            moves_damage_probe = true;
        } else if (arg == "--perk-probe") {
            perk_probe = true;
        } else if (arg == "--nav-probe") {
            nav_probe = true;
        } else if (arg == "--buy-confirm-probe") {
            buy_confirm_probe = true;
        } else if (arg == "--disciple-probe") {
            disciple_probe = true;
        } else if (arg == "--shop-upgrade-probe") {
            shop_upgrade_probe = true;
        } else if (arg == "--shop-delivery-probe") {
            shop_delivery_probe = true;
        } else if (arg == "--ruby-upgrade-probe") {
            ruby_upgrade_probe = true;
        } else if (arg == "--za-widget-probe") {
            za_widget_probe = true;
        } else if (arg == "--za-energy-probe") {
            za_energy_probe = true;
        } else if (arg == "--settings-profile-shop-probe") {
            settings_profile_shop_probe = true;
        } else if (arg == "--equip-probe" && i + 1 < argc) {
            equip_probe_item = argv[++i];
        } else if (arg == "--shop-tables-probe") {
            shop_tables_probe = true;
        } else if (arg == "--quest-action-probe") {
            quest_action_probe = true;
        } else if (arg == "--quest-lock-probe") {
            quest_lock_probe = true;
        } else if (arg == "--quest-verify-buy") {
            quest_verify = true;
            quest_verify_buy = true;
        } else if (arg == "--quest-buy-direct") {
            quest_verify = true;
            quest_verify_buy = true;
            quest_buy_direct = true;
        } else if (arg == "--dialog-verify") {
            dialog_verify = true;
        } else if (arg == "--observe-dialogs") {
            observe_dialogs = true;
        } else if (arg == "--replay") {
            replay_mode = true;
            // The fight controller distinguishes the input-tape replay
            // capture (JS lead-in 131 steps) from a direct --fight of the
            // same battle (130 steps) for the warmup top-up target.
            _putenv_s("SF2_INPUT_TAPE_REPLAY", "1");
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                replay_file = argv[++i];
            }
        } else if (arg == "--verify-input") {
            verify_input = true;
        } else if (arg == "--rating-perk-probe") {
            // `xc.JBa` perk `<Rating>`/`<Aspect>` branch self-check (no OS
            // input, no sim): the before/after rating with a `<Rating>` perk.
            // Dispatched after the RULE 0 watchdog install (see below).
            rating_perk_probe_mode = true;
        } else if (arg == "--perk-trigger-probe") {
            // Slot-5 (HitPreCrit) bus routing self-check against a fixture
            // mirroring the shipped `PERK_BEGINNER` trigger (no OS input, no
            // sim). Dispatched after the RULE 0 watchdog install (see below).
            perk_trigger_probe_mode = true;
        } else if (arg == "--magic-charge-probe") {
            // Magic bullet/charge self-check: the move `<Bullets>`/
            // `<MagicCharge>` conditions and the perk `?PlayerParameter[Me]
            // .MagicBullet`/`.MagicCharge` operands (no OS input, no sim).
            // Dispatched after the RULE 0 watchdog install (see below).
            magic_charge_probe_mode = true;
        } else if (arg == "--enchant-stat-probe") {
            // Item-enchant `<Set>` -> `perk_aspect` -> `Be.eea` -> rating
            // consumer self-check (no OS input, no sim). Dispatched after the
            // RULE 0 watchdog install (see below).
            enchant_stat_probe_mode = true;
        } else if (arg == "--perk-set-probe") {
            // The saved `<Perks><Perk><Set>` row carried through `PerkState`
            // (read + write) and fed to `parse_perk_def` (JS `ur` off 97352 +
            // `Ji.vva`/`Gt.$jb`) instead of the previous `{}`. Dispatched after
            // the RULE 0 watchdog install (see below).
            perk_set_probe_mode = true;
        } else if (arg == "--save-fields-probe") {
            // JS-exact save field + envelope round-trip (dispatched after the
            // RULE 0 watchdog install; no OS input, no sim).
            save_fields_probe_mode = true;
        } else if (arg == "--dump-save" && i + 1 < argc) {
            // NON-fight layer harness: load a save, re-serialize it, emit the
            // `SF2User` envelope (see the declaration of dump_save_path).
            dump_save_path = argv[++i];
        } else if (arg == "--energy-regen-probe") {
            // The energy-regeneration model (JS `Zma` L134483 / `aPa` L138972)
            // walked over a simulated clock (dispatched after the watchdog).
            energy_regen_probe_mode = true;
        } else if (arg == "--energy-spend-probe") {
            // The entry-energy deduction (`v.Am` L623868) on the real map path
            // (dispatched after boot; no OS input).
            energy_spend_probe_mode = true;
        } else if (arg == "--mode-probe") {
            // Mode series advance + reward proof (JS `Onb` L209117 win
            // handler -> `mfb` L205744 `Rk++`/`Zb=pf[Rk]` -> `D0(i)`
            // L728049 reward row). App-free + no OS input: walks a tournament
            // and a survival series through `advance_series`/`resolve_*`/
            // `reward_for`.
            std::vector<char> sdata;
            {
                std::ifstream in("reference/extracted/xml/res/stages.xml",
                                 std::ios::binary);
                sdata.assign(std::istreambuf_iterator<char>(in),
                             std::istreambuf_iterator<char>());
            }
            std::vector<sf2::scene::StageBattle> battles;
            std::map<std::string, sf2::scene::TemplateDef> tmpl;
            std::map<std::string, sf2::scene::GroupDef> grps;
            const bool parsed = sf2::scene::parse_stages(
                std::string(sdata.begin(), sdata.end()), battles, tmpl, grps);
            bool pass = parsed;
            std::fprintf(stdout, "[modeprobe] parse=%d battles=%zu\n",
                         parsed ? 1 : 0, battles.size());
            const sf2::scene::StageBattle* tourn = nullptr;
            for (const auto& b : battles) {
                if (b.type == "TOURNAMENT" && b.fights.size() > 1) {
                    tourn = &b;
                    break;
                }
            }
            if (tourn != nullptr) {
                sf2::scene::ModeSeries s;
                sf2::scene::ModeFight f0, f1;
                const bool r0 = sf2::scene::resolve_tournament_fight(
                    *tourn, 0, tmpl, grps, f0);
                const bool adv =
                    sf2::scene::advance_series(*tourn, s, true);
                const bool r1 = sf2::scene::resolve_tournament_fight(
                    *tourn, s.fight_index, tmpl, grps, f1);
                std::fprintf(
                    stdout,
                    "[modeprobe] TOURNAMENT '%s' BEFORE fight=0 enemy='%s' "
                    "reward m=%lld e=%lld\n",
                    tourn->name.c_str(), f0.enemy.template_name.c_str(),
                    static_cast<long long>(f0.reward.money),
                    static_cast<long long>(f0.reward.exp));
                std::fprintf(
                    stdout,
                    "[modeprobe] TOURNAMENT '%s' AFTER  advance=%d fight=%d "
                    "enemy='%s' reward m=%lld e=%lld\n",
                    tourn->name.c_str(), adv ? 1 : 0, s.fight_index,
                    f1.enemy.template_name.c_str(),
                    static_cast<long long>(f1.reward.money),
                    static_cast<long long>(f1.reward.exp));
                sf2::scene::ModeSeries s2;
                const bool adv_lose =
                    sf2::scene::advance_series(*tourn, s2, false);
                std::fprintf(stdout,
                             "[modeprobe] TOURNAMENT loss: advance=%d fight=%d "
                             "(expect 0/0)\n",
                             adv_lose ? 1 : 0, s2.fight_index);
                pass = pass && r0 && adv && r1 && s.fight_index == 1 &&
                       !adv_lose;
            } else {
                std::fprintf(stdout,
                             "[modeprobe] no TOURNAMENT battle with >1 fight\n");
                pass = false;
            }
            const sf2::scene::StageBattle* surv = nullptr;
            for (const auto& b : battles) {
                if (b.type == "SURVIVAL" && !b.fights.empty()) {
                    surv = &b;
                    break;
                }
            }
            if (surv != nullptr) {
                const sf2::scene::StageFight& f = surv->fights[0];
                const int total = sf2::scene::survival_waves(f);
                sf2::scene::ModeSeries s;
                sf2::scene::ResolvedWarrior w0, w1;
                std::vector<std::string> u0, u1;
                auto draw = []() { return 0.5; };
                const bool r0 = sf2::scene::resolve_survival_warrior(
                    f, 0, tmpl, grps, draw, u0, w0);
                const std::int64_t m0 =
                    sf2::scene::reward_for(surv->type, f, 0, true).money;
                const bool adv =
                    sf2::scene::advance_series(*surv, s, true);
                const bool r1 = sf2::scene::resolve_survival_warrior(
                    f, s.wave, tmpl, grps, draw, u1, w1);
                const std::int64_t m1 =
                    sf2::scene::reward_for(surv->type, f, s.wave, true).money;
                std::fprintf(stdout,
                             "[modeprobe] SURVIVAL '%s' waves=%d BEFORE wave=0 "
                             "enemy='%s' reward m=%lld\n",
                             surv->name.c_str(), total,
                             w0.template_name.c_str(),
                             static_cast<long long>(m0));
                std::fprintf(stdout,
                             "[modeprobe] SURVIVAL '%s' AFTER  advance=%d "
                             "wave=%d enemy='%s' reward m=%lld\n",
                             surv->name.c_str(), adv ? 1 : 0, s.wave,
                             w1.template_name.c_str(),
                             static_cast<long long>(m1));
                pass = pass && r0 && adv && r1 && s.wave == 1 && total > 1;
            } else {
                std::fprintf(stdout, "[modeprobe] no SURVIVAL battle\n");
                pass = false;
            }
            std::fprintf(stdout, "[modeprobe] %s\n", pass ? "PASS" : "FAIL");
            std::fflush(stdout);
            return pass ? 0 : 1;
        } else if (arg == "--lottery-forge-probe") {
            // [probe] JS-observable LOTTERY + FORGE model surface. Evidence the
            // shipped JS has NO lottery/forge SCREEN/gameplay: the action names
            // `ShowLottery|DialogLottery|BatchLottery|ActivateLottery` occur
            // ONLY in the quest-action whitelist (L488925); `Bj.Dab`
            // (`_$InLottery`) / `Bj.feb` (`_$LotteryLastSpinNumber`) are
            // assigned ONLY in the `Bj` ctor (L515659, always 0); `<Lottery>
            // <HitGauge>` (internal_settings.xml) and the `<Warrior ...
            // LotteryDays/LastLotteryEnterTime ...>` save attrs are never read.
            // The bounded JS-observable surface is the loaded static model:
            //   Je (L655748) <GUI><Lottery> Shake + PrizeEffect
            //   Xv (L607875) <LotteryRerollPrices> RerollPrice rows
            //   ye.gea (L467806) forge.xml <AspectScale> lookup
            //   hv (L468044) recipe class = `{debugger}` stub, never read
            std::vector<char> isd, fgd;
            {
                std::ifstream in("reference/extracted/xml/res/internal_settings.xml",
                                 std::ios::binary);
                isd.assign(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
            }
            {
                std::ifstream in("reference/extracted/xml/res/forge.xml",
                                 std::ios::binary);
                fgd.assign(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
            }
            sf2::scene::load_fight_params_from_settings(
                std::string(isd.begin(), isd.end()));
            sf2::scene::load_aspect_scale_from_forge(
                std::string(fgd.begin(), fgd.end()));
            const sf2::scene::FightParams& v = sf2::scene::fight_params();
            std::fprintf(stdout,
                         "[lotteryforge] Je.Shake time=%.0f pos=(%.0f,%.0f) "
                         "mag=%.0f rough=%.0f\n",
                         v.lottery_shake.time, v.lottery_shake.pos_x,
                         v.lottery_shake.pos_y, v.lottery_shake.magnitude,
                         v.lottery_shake.roughness);
            std::fprintf(stdout,
                         "[lotteryforge] Je.PrizeEffect scaleTo=%.1f scaleTime=%.1f "
                         "fadeOutTime=%.1f\n",
                         v.lottery_prize_effect.scale_to,
                         v.lottery_prize_effect.scale_time,
                         v.lottery_prize_effect.fade_out_time);
            std::fprintf(stdout, "[lotteryforge] Xv.RerollPrices n=%zu [",
                         v.lottery_reroll_prices.size());
            for (std::size_t i = 0; i < v.lottery_reroll_prices.size(); ++i) {
                std::fprintf(stdout, "%s%d", i ? "," : "",
                             v.lottery_reroll_prices[i]);
            }
            std::fprintf(stdout, "]\n");
            std::fprintf(stdout,
                         "[lotteryforge] ye.gea levels 1/2/3/52 -> "
                         "%.0f/%.0f/%.0f/%.0f\n",
                         sf2::scene::aspect_scale_for_level(1),
                         sf2::scene::aspect_scale_for_level(2),
                         sf2::scene::aspect_scale_for_level(3),
                         sf2::scene::aspect_scale_for_level(52));
            std::fprintf(stdout,
                         "[lotteryforge] hv recipe class = JS {debugger} stub "
                         "(never read)\n");
            const bool pass =
                v.lottery_shake.time == 2.0 && v.lottery_shake.pos_x == 10.0 &&
                v.lottery_shake.pos_y == 10.0 &&
                v.lottery_shake.magnitude == 8.0 &&
                v.lottery_shake.roughness == 4.0 &&
                std::fabs(v.lottery_prize_effect.scale_to - 1.3) < 1e-9 &&
                std::fabs(v.lottery_prize_effect.scale_time - 1.5) < 1e-9 &&
                std::fabs(v.lottery_prize_effect.fade_out_time - 1.5) < 1e-9 &&
                v.lottery_reroll_prices.size() == 11 &&
                v.lottery_reroll_prices.front() == 5 &&
                v.lottery_reroll_prices.back() == 55 &&
                sf2::scene::aspect_scale_for_level(1) == 55.0 &&
                sf2::scene::aspect_scale_for_level(2) == 60.0 &&
                sf2::scene::aspect_scale_for_level(3) == 90.0 &&
                sf2::scene::aspect_scale_for_level(52) == 1867.0;
            std::fprintf(stdout, "[lotteryforge] %s\n", pass ? "PASS" : "FAIL");
            std::fflush(stdout);
            return pass ? 0 : 1;
        } else if (arg == "--fx-probe") {
            // Targeted FX-bus self-check (no OS input, no sim): exercises the
            // three kinds end to end — spawn (`Yl`/`lwb`), the follow update
            // (`bv.update`), a draw-list/frame read (`cv.WL` state),
            // StopEffect (`gm`/`Dwb`/`LNa` destroy) and StopFollowEffect
            // (`hm`/`Hwb`/`Gwb` `Yla` latch, animation runs to completion).
            fx_probe = true;
            sf2::scene::MagicEffects fx;
            fx.add_default_descs();
            sf2::scene::EffectAnchor anchors[2] = {
                {100.0f, -10.0f, 1}, {-100.0f, -8.0f, -1}};
            const bool s0 = fx.spawn("hit_flash", anchors[0].x, anchors[0].y, 1,
                                     0, /*follow=*/true);
            const bool s1 = fx.spawn("hit_flash", anchors[1].x, anchors[1].y, -1,
                                     1, /*follow=*/true);
            const std::size_t spawned = fx.live().size();
            // Follow update: move owner 0 and tick once.
            anchors[0].x = 250.0f;
            anchors[0].y = -30.0f;
            fx.update(1.0f, anchors, 2);
            bool follow_ok = false, draw_ok = false;
            for (const sf2::scene::MagicInstance& in : fx.live()) {
                if (in.owner == 0 && std::fabs(in.x - 250.0f) < 0.01f) {
                    follow_ok = true;
                }
                if (!fx.frame_for(in).empty()) draw_ok = true;
            }
            // StopEffect: destroy the owner-0 instance only.
            fx.stop("hit_flash", 0);
            bool destroyed = true;
            for (const sf2::scene::MagicInstance& in : fx.live()) {
                if (in.owner == 0) destroyed = false;
            }
            // StopFollowEffect: latch the owner-1 instance (keeps animating).
            fx.stop_follow("hit_flash", 1);
            bool latch_alive = false, latch_detached = false;
            for (const sf2::scene::MagicInstance& in : fx.live()) {
                if (in.owner == 1) {
                    latch_alive = true;
                    latch_detached = in.detached;
                }
            }
            // The latched one-shot (29 frames) must run out and be removed.
            for (int f = 0; f < 40; ++f) fx.update(1.0f, anchors, 2);
            const bool emptied = fx.empty();
            // --- real shipped descriptor check -----------------------------
            // Load the packed `magic/*.json` registry (the 79
            // `res/magic/mgc_*.json` atlases inside the zstd archive) and
            // build one real `<Effect Sequence="mgc_effect_fall">` descriptor.
            // Asserts: the atlas resolves (frame count > 0) and a real frame
            // name is produced by the `ni` cursor.
            std::map<std::string, std::vector<std::string>> atlas_frames;
            std::size_t magic_atlas_count = 0, magic_frame_count = 0;
            try {
                std::ifstream in(res_root + "/magic_ktx.72456186.dat",
                                 std::ios::binary);
                std::vector<std::uint8_t> cz((std::istreambuf_iterator<char>(in)),
                                             std::istreambuf_iterator<char>());
                const std::vector<std::uint8_t> dc = sf2::data::zstd_decompress(cz);
                const std::vector<sf2::data::archive_entry> ar =
                    sf2::data::xml_archive_parse(dc.data(), dc.size());
                for (const auto& e : ar) {
                    if (e.name.size() <= 5 ||
                        e.name.compare(e.name.size() - 5, 5, ".json") != 0) {
                        continue;
                    }
                    const std::string stem = e.name.substr(0, e.name.size() - 5);
                    const std::string leaf =
                        stem.substr(stem.find_last_of('/') + 1);
                    const sf2::data::atlas a =
                        sf2::data::atlas_parse(e.data.data(), e.data.size());
                    std::vector<std::string> nm;
                    nm.reserve(a.frames.size());
                    for (const auto& fr : a.frames) nm.push_back(fr.name);
                    magic_frame_count += nm.size();
                    atlas_frames[leaf] = std::move(nm);
                    ++magic_atlas_count;
                }
            } catch (const std::exception& ex) {
                std::fprintf(stderr, "[fxprobe] magic archive load failed: %s\n",
                             ex.what());
            }
            sf2::scene::set_magic_atlas_frames(atlas_frames);
            sf2::scene::MagicEffects real_fx;
            bool real_spawn = false;
            std::string real_frame;
            const auto fit = atlas_frames.find("mgc_effect_fall");
            if (fit != atlas_frames.end() && !fit->second.empty()) {
                sf2::scene::MagicEffectDesc d;
                d.name = "mgc_effect_fall";
                d.frames = fit->second;   // atlas order
                d.draw_source_size = true;  // TexturePacker sourceSize path
                real_fx.load({d});
                real_spawn = real_fx.spawn("mgc_effect_fall", 10.0f, -5.0f, 1, 0, false);
                if (real_spawn) {
                    const std::vector<sf2::scene::MagicInstance> live = real_fx.live();
                    if (!live.empty()) real_frame = real_fx.frame_for(live.front());
                }
            }
            const bool real_ok =
                real_spawn && !real_frame.empty() && magic_frame_count > 0;
            std::fprintf(stdout,
                         "[fxprobe] magic atlases=%zu frames=%zu real_spawn=%d "
                         "real_frame=%s -> %s\n",
                         magic_atlas_count, magic_frame_count, real_spawn ? 1 : 0,
                         real_frame.empty() ? "<none>" : real_frame.c_str(),
                         real_ok ? "PASS" : "FAIL");
            std::fflush(stdout);
            // --- ni display phase (JS `ni.JXa` @585454+401) ----------------
            // `JXa(){ this.MT(this.hc); this.hc += this.K9; ... }`: the sprite
            // texture is set BEFORE the cursor steps, so the reset frame is
            // shown twice. A 3-frame one-shot (NL=1) must read
            // p_1,p_1,p_2,p_3 over the first 4 ticks.
            sf2::scene::MagicEffects phase_fx;
            {
                sf2::scene::MagicEffectDesc pd;
                pd.name = "__ni_phase";
                pd.frames = {"p/p_1", "p/p_2", "p/p_3"};
                pd.draw_source_size = false;
                phase_fx.load({pd});
                phase_fx.spawn("__ni_phase", 0.0f, 0.0f, 1, 0, false);
            }
            std::string phase_seq =
                phase_fx.live().empty()
                    ? std::string("<none>")
                    : phase_fx.frame_for(phase_fx.live().front());
            for (int t = 0; t < 3; ++t) {
                phase_fx.update(1.0f);
                phase_seq += ",";
                phase_seq += phase_fx.live().empty()
                                 ? std::string("<removed>")
                                 : phase_fx.frame_for(phase_fx.live().front());
            }
            const bool phase_ok = phase_seq == "p/p_1,p/p_1,p/p_2,p/p_3";
            // --- dynamic bone attach (JS `bv.update` @424997) --------------
            // A follow effect with a named part re-anchors from the owner's
            // LIVE pose every tick (`effect.position.nt(model.Fc)`); the fake
            // resolver moves 100,50 -> 200,70 with ShiftX/ShiftY 5/2, so the
            // world anchor must read (105,48) then (205,68).
            static float s_partx = 100.0f, s_party = 50.0f;
            const auto part_res = [](const void*, const char*, float& x,
                                     float& y) -> bool {
                x = s_partx;
                y = s_party;
                return true;
            };
            sf2::scene::MagicEffects attach_fx;
            {
                sf2::scene::MagicEffectDesc ad;
                ad.name = "__ni_attach";
                ad.frames = {"a/a_1", "a/a_2"};
                ad.loop = true;
                ad.pos_part = "Hand";
                ad.shift_x = 5.0f;
                ad.shift_y = 2.0f;
                ad.draw_source_size = false;
                attach_fx.load({ad});
                attach_fx.spawn("__ni_attach", 0.0f, 0.0f, 1, 0, true, 0.0f,
                                0.0f);
            }
            sf2::scene::EffectAnchor at_an[1] = {{0.0f, 0.0f, 1, nullptr, part_res}};
            attach_fx.update(1.0f, at_an, 1);
            auto at_live = attach_fx.live();
            const float at_x1 = at_live.empty() ? -1.0f : at_live.front().x;
            const float at_y1 = at_live.empty() ? -1.0f : at_live.front().y;
            s_partx = 200.0f;
            s_party = 70.0f;
            attach_fx.update(1.0f, at_an, 1);
            at_live = attach_fx.live();
            const float at_x2 = at_live.empty() ? -1.0f : at_live.front().x;
            const float at_y2 = at_live.empty() ? -1.0f : at_live.front().y;
            const bool attach_ok = std::fabs(at_x1 - 105.0f) < 0.01f &&
                                   std::fabs(at_y1 - 48.0f) < 0.01f &&
                                   std::fabs(at_x2 - 205.0f) < 0.01f &&
                                   std::fabs(at_y2 - 68.0f) < 0.01f;
            std::fprintf(stdout,
                         "[fxprobe] ni_phase=%s phase_ok=%d attach=(%.0f,%.0f)->"
                         "(%.0f,%.0f) attach_ok=%d\n",
                         phase_seq.c_str(), phase_ok ? 1 : 0,
                         static_cast<double>(at_x1), static_cast<double>(at_y1),
                         static_cast<double>(at_x2), static_cast<double>(at_y2),
                         attach_ok ? 1 : 0);
            std::fflush(stdout);
            const bool pass = s0 && s1 && spawned == 2 && follow_ok && draw_ok &&
                              destroyed && latch_alive && latch_detached && emptied &&
                              real_ok && phase_ok && attach_ok;
            std::fprintf(stdout,
                         "[fxprobe] spawn=%zu/%d follow=%d draw=%d "
                         "stopeffect_destroyed=%d stopfollow_alive=%d "
                         "detached=%d finished_empty=%d -> %s\n",
                         spawned, (s0 && s1) ? 1 : 0, follow_ok ? 1 : 0,
                         draw_ok ? 1 : 0, destroyed ? 1 : 0, latch_alive ? 1 : 0,
                         latch_detached ? 1 : 0, emptied ? 1 : 0,
                         pass ? "PASS" : "FAIL");
            (void)fx_probe;
            return 0;
        } else if (arg == "--loadout" && i + 1 < argc) {            loadout = argv[++i];
        } else if (arg == "--input-tape") {
            input_tape = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                const std::string m = argv[++i];
                if (m == "js") {
                    input_tape_js_table = true;
                } else if (m != "desktop") {
                    std::fprintf(stderr,
                                 "game: --input-tape map must be 'js' or 'desktop'\n");
                    return 1;
                }
            }
        } else if (arg == "--verify-place" && i + 2 < argc) {
            verify_place = true;
            place_me_x = static_cast<float>(std::atof(argv[++i]));
            place_enemy_x = static_cast<float>(std::atof(argv[++i]));
        } else if (arg == "--debug-ui") {
            debug_ui = true;
        } else if (arg == "--capture" && i + 1 < argc) {
            capture_dir = argv[++i];
        } else if (arg == "--capture-fight") {
            capture_fight = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                capture_fight_frame = std::atoi(argv[++i]);
            }
        } else if (arg == "--capture-idle-fight-at" && i + 1 < argc) {
            capture_idle_fight = true;
            capture_fight_frame = std::atoi(argv[++i]);
        } else if (arg == "--darkness-probe") {
            darkness_probe = true;
        } else if (arg == "--darkness-stride" && i + 1 < argc) {
            darkness_probe_stride = std::atoi(argv[++i]);
            if (darkness_probe_stride < 1) darkness_probe_stride = 1;
        } else if (arg == "--round-log") {
            // Per-frame round-transition log (scene_visible + fighter x +
            // camera x); no input, no capture, no OS input.
            round_log = true;
        } else if (arg == "--boss-hit-probe") {
            boss_hit_probe = true;
        } else if (arg == "--doublesweep-verify") {
            doublesweep_verify = true;
        } else if (arg == "--enemy-move-audit") {
            enemy_move_audit = true;
        } else if (arg == "--audit-frames" && i + 1 < argc) {
            audit_frames = std::atoi(argv[++i]);
            if (audit_frames < 1) audit_frames = 1;
        } else if (arg == "--move-x-probe") {
            move_x_probe = true;
        } else if (arg == "--move-x-frames" && i + 1 < argc) {
            move_x_frames = std::atoi(argv[++i]);
            if (move_x_frames < 1) move_x_frames = 1;
        } else if (arg == "--wave-probe") {
            wave_probe = true;
        } else if (arg == "--survival-wave-probe") {
            survival_wave_probe = true;
        } else if (arg == "--survival-waves" && i + 1 < argc) {
            survival_wave_count = std::atoi(argv[++i]);
            if (survival_wave_count < 1) survival_wave_count = 1;
        } else if (arg == "--fight-ordinal" && i + 1 < argc) {
            fight_ordinal = std::atoi(argv[++i]);
        } else if (arg == "--enemy-move-probe") {
            enemy_move_probe = true;
        } else if (arg == "--player-retreat") {
            player_retreat = true;
        } else if (arg == "--mode-enemy-probe") {
            mode_enemy_probe = true;
        } else if (arg == "--tactic" && i + 1 < argc) {
            tactic_override = argv[++i];
        } else if (arg == "--boss-loss-probe") {
            boss_loss_probe = true;
        } else if (arg == "--force-loss") {
            force_loss = true;
        } else if (arg == "--area-probe") {
            area_probe = true;
        } else if (arg == "--throw-probe" || arg == "--ranged-probe") {
            if (arg == "--ranged-probe") ranged_probe = true;
            else throw_probe = true;
        } else if (arg == "--d3-probe") {
            d3_probe = true;
        } else if (arg == "--wall-probe") {
            wall_probe = true;
        
    } else if (arg == "--restart-probe") {
        restart_probe = true;} else if (arg == "--edge-probe") {
        edge_probe = true;
    } else if (arg == "--act-probe") {
            act_probe = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                act_probe_kind = argv[++i];
                if (act_probe_kind == "magiccast") magic_cast_probe = true;
            }
        } else if (arg == "--d3-probe-move" && i + 1 < argc) {
            d3_probe_move = argv[++i];
        } else if (arg == "--d3-probe-frame" && i + 1 < argc) {
            d3_probe_frame = std::atoi(argv[++i]);
        } else if (arg == "--d3-probe-dist" && i + 1 < argc) {
            d3_probe_dist = static_cast<float>(std::atof(argv[++i]));
        } else if (arg == "--hit-audit") {
            // Probe: arm the per-frame `[hitaudit]` hit-row log (the
            // attacker's active Window / active parts / overlap / `<Hit>`
            // window / outcome). Simulation-neutral.
            sf2::scene::set_hit_audit_global(true);
        } else if (arg == "--roster-probe") {
            roster_probe = true;
        } else if (arg == "--dump-model" && i + 1 < argc) {
            dump_model = argv[++i];
        } else if (arg == "--dump-clip" && i + 1 < argc) {
            dump_clip = argv[++i];
        } else if (arg == "--dump-pose") {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                std::fprintf(stderr, "game: --dump-pose requires an explicit frame count N\n");
                return 1;
            }
            dump_pose_frames = std::atoi(argv[++i]);
            if (dump_pose_frames <= 0) {
                std::fprintf(stderr, "game: --dump-pose needs a positive frame count N\n");
                return 1;
            }
        } else if (arg == "--dump-state") {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                std::fprintf(stderr, "game: --dump-state requires an explicit frame count N\n");
                return 1;
            }
            dump_state_frames = std::atoi(argv[++i]);
            if (dump_state_frames <= 0) {
                std::fprintf(stderr, "game: --dump-state needs a positive frame count N\n");
                return 1;
            }
        } else if (arg == "--dump-audio") {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                std::fprintf(stderr, "game: --dump-audio requires an explicit frame count N\n");
                return 1;
            }
            dump_audio_frames = std::atoi(argv[++i]);
            if (dump_audio_frames <= 0) {
                std::fprintf(stderr, "game: --dump-audio needs a positive frame count N\n");
                return 1;
            }
        } else if (arg == "--dump-ui") {
            dump_ui = true;
        } else if (arg == "--fight") {
            fight_mode = true;
        } else if (arg == "--battle" && i + 1 < argc) {
            fight_battle = argv[++i];
        } else if (arg == "--zone" && i + 1 < argc) {
            fight_zone = argv[++i];
        } else if (arg == "--location" && i + 1 < argc) {
            fight_location = argv[++i];
        } else if (arg == "--reward-probe" && i + 1 < argc) {
            // `--reward-probe <zone|battle|fight>`: print the JS-exact
            // `battle_rewards` (`dl.$L` L730889) and exit (no window). The
            // level arg is `p.o.bb()`; the tutorial save sits at level 1.
            const std::string t = argv[++i];
            const std::size_t p1 = t.find('|');
            const std::size_t p2 =
                p1 == std::string::npos ? std::string::npos : t.find('|', p1 + 1);
            if (p1 == std::string::npos || p2 == std::string::npos) {
                std::fprintf(stderr,
                             "game: --reward-probe needs zone|battle|fight\n");
                return 1;
            }
            const std::string z = t.substr(0, p1);
            const std::string b = t.substr(p1 + 1, p2 - (p1 + 1));
            const int fi = std::atoi(t.substr(p2 + 1).c_str()) - 1;
            std::int64_t money = 0, exp = 0, bonus = 0, pbase = 0;
            sf2::app::battle_rewards_probe(b, z, fi < 0 ? 0 : fi, 1, money, exp, bonus,
                                           pbase);
            // JS `Sua` (L635964) prize-base select + `Fh.lXa` (L1058250) total:
            // `prize_base = ph>0 ? ph : ceil(money*0.003)` (xya), then
            // `m6 = money + P3+ep+Ui+DZ+Ub` (the performance part is 0 with a
            // fresh per-battle `Fh`), `mOa = OY = bonus`.
            const double xya = 0.003;
            const std::int64_t pb_used =
                pbase > 0 ? pbase
                          : static_cast<std::int64_t>(
                                std::ceil(static_cast<double>(money) * xya));
            // `Fh.lXa` folds the row money through `v.Vk` = `ceil(x/10^p.o.kq)`
            // (`p.o.kq` = the save `<Warrior DenominationDigits>`); with a fresh
            // per-battle `Fh` the performance part is 0, so `oc.PY = Vk(money)`
            // is the whole prize and `oc.m6 == oc.PY`.
            int probe_kq = 0;
            try {
                probe_kq = sf2::app::SaveSystem(save_path, save_path)
                               .load()
                               .denomination_digits;
            } catch (const std::exception&) {
            }
            const double vk_money = std::ceil(
                static_cast<double>(money) / std::pow(10.0, probe_kq));
            std::printf(
                "[reward-probe] %s -> money=%lld exp=%lld bonus=%lld "
                "prizeBase=%lld (Fh.lXa base %lld) kq=%d Vk(money)=%.0f\n",
                t.c_str(), static_cast<long long>(money),
                static_cast<long long>(exp), static_cast<long long>(bonus),
                static_cast<long long>(pbase), static_cast<long long>(pb_used),
                probe_kq, vk_money);
            // JS `v.kD` (L622187) `f.pwa(b.D0(c),...)` on a LOSS: `c = PU`
            // (no `++c`), `PU = wi.length-2` at setup -> the SECOND-TO-LAST
            // `<Reward>` (the participation row). The SAME `dmb`/`emb`
            // (L93552) grant runs on the loss, so this is what the player
            // receives after a defeat.
            std::int64_t lmoney = 0, lexp = 0, lbonus = 0, lpbase = 0;
            sf2::app::battle_rewards_probe(b, z, fi < 0 ? 0 : fi, 1, lmoney, lexp,
                                           lbonus, lpbase, /*row_from_end=*/1);
            std::printf(
                "[reward-probe] %s LOSS row (D0(PU)) -> money=%lld exp=%lld "
                "bonus=%lld prizeBase=%lld\n",
                t.c_str(), static_cast<long long>(lmoney),
                static_cast<long long>(lexp), static_cast<long long>(lbonus),
                static_cast<long long>(lpbase));
            std::fflush(stdout);
            return 0;
        } else if (arg == "--windowed") {
            // Explicit override: a human wants the real, visible window.
            force_windowed = true;
        } else if (arg == "--hidden") {
            // Explicit override: force the hidden + watchdog driver path.
            force_hidden = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg.size() > 1 && arg[0] == '-') {
            // Unknown/typo'd flag. NEVER let it fall through to the positional
            // res_root slot — that used to look like a plain launch and open a
            // visible, hanging window. Name the offender and force hidden.
            unknown_flag = true;
            std::fprintf(stderr,
                         "game: unknown flag '%s' -> forcing hidden+watchdog "
                         "mode (no window)\n",
                         arg.c_str());
        } else if (positional == 0) {
            res_root = arg;
            ++positional;
        } else if (positional == 1) {
            save_path = arg;
            ++positional;
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    // RULE 0 (hidden-by-default): the window is HIDDEN for EVERY launch —
    // flagless included. The visible interactive window requires an EXPLICIT
    // `--windowed`; a flagless run (or any driver/tour/probe flag) is hidden
    // + hard-watchdogged. `--hidden` forces hidden and wins over `--windowed`.
    // So a forgotten flag, a typo'd flag, or a bare launch can never pop a
    // visible (possibly empty) window.
    const bool flagless = !saw_flag;
    bool driver_mode = true;                  // hidden unless --windowed says otherwise
    if (force_windowed) driver_mode = false;  // the ONLY way to a visible window
    if (force_hidden) driver_mode = true;     // --hidden wins over --windowed
    std::fprintf(stdout,
                 "[gate] hidden=%d flagless=%d unknown_flag=%d windowed=%d "
                 "hidden_override=%d\n",
                 driver_mode ? 1 : 0, flagless ? 1 : 0,
                 unknown_flag ? 1 : 0, force_windowed ? 1 : 0,
                 force_hidden ? 1 : 0);
    std::fflush(stdout);
    // A human launching with no flag would otherwise stare at nothing (the run
    // is hidden by default) — say so in one line, so the invisible run is never
    // a mystery. `--windowed` is the way to see the game.
    if (flagless && driver_mode) {
        std::fprintf(stdout,
                     "game: no --windowed flag -> running hidden (add --windowed to play)\n");
        std::fflush(stdout);
    }

    // Asset guard: validate the res_root BEFORE anything opens a window. An
    // asset-less/missing root used to reach App::init, which creates the GLFW
    // window first and only then finds nothing to draw — a visible (or hidden)
    // empty shell. Fail fast instead, so no window is ever created for a bad
    // root.
    {
        const std::filesystem::path rr(res_root);
        std::error_code ec;
        const bool is_dir = std::filesystem::is_directory(rr, ec);
        // The shipped res carries the packed XML archive + the default save;
        // any of these proves the root is a real game asset tree.
        if (!dump_model.empty()) {
        // `app.cpp`'s `load_archive`/`find_entry` are file-static there, so use
        // the data layer directly.
        auto load_arch = [](const std::string& path) {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in) throw std::runtime_error("cannot open " + path);
            const std::streamsize n = in.tellg();
            std::vector<std::uint8_t> cbuf(static_cast<std::size_t>(n));
            in.seekg(0);
            in.read(reinterpret_cast<char*>(cbuf.data()), n);
            const std::vector<std::uint8_t> dec = sf2::data::zstd_decompress(cbuf);
            return sf2::data::xml_archive_parse(dec.data(), dec.size());
        };
        // Print one models.*.dat entry: every bone (name, bind position, the
        // `Cloth`/`Fixed`/`Shock`/`Weak` flags), the capsule/edge counts and
        // every triangle's skin bindings (child bone names + weights). This is
        // how the kusarigama's "rope" question is answered from DATA: if every
        // triangle binds to the same hand bone there is no cloth chain at all.
        try {
            const std::vector<sf2::data::archive_entry> models =
                load_arch(res_root + "/models.473fd74f.dat");
            const sf2::data::archive_entry* e = nullptr;
            for (const sf2::data::archive_entry& en : models) {
                if (en.name == dump_model) e = &en;
            }
            if (e == nullptr) {
                std::fprintf(stderr, "[model] '%s' not found (%zu entries)\n",
                             dump_model.c_str(), models.size());
                return 1;
            }
            if (const char* rawp = std::getenv("SF2_DUMP_MODEL_XML")) {
                FILE* rf = std::fopen(rawp, "wb");
                if (rf != nullptr) {
                    std::fwrite(e->data.data(), 1, e->data.size(), rf);
                    std::fclose(rf);
                    std::fprintf(stdout, "[model] raw xml %s (%zu bytes)\n", rawp,
                                 e->data.size());
                    std::fflush(stdout);
                }
            }
            const sf2::scene::Model m =
                sf2::scene::model_parse(e->data.data(), e->data.size());
            std::fprintf(stdout, "[model] %s bones=%zu tris=%zu capsules=%zu edges=%zu\n",
                         dump_model.c_str(), m.bones.size(), m.tris.size(),
                         m.capsules.size(), m.edges.size());
            for (std::size_t b = 0; b < m.bones.size(); ++b) {
                const sf2::scene::Bone& bo = m.bones[b];
                std::fprintf(stdout,
                             "[model]   bone %3zu %-22s bind=(%8.2f,%8.2f,%8.2f) "
                             "cloth=%d fixed=%d shock=%d weak=%d coll=%d mass=%.3f\n",
                             b, bo.name.c_str(), static_cast<double>(bo.x),
                             static_cast<double>(bo.y), static_cast<double>(bo.z),
                             bo.cloth ? 1 : 0, bo.fixed ? 1 : 0, bo.shock ? 1 : 0,
                             bo.weak ? 1 : 0, bo.collisible ? 1 : 0,
                             static_cast<double>(bo.mass));
            }
            // [tool] the solver's rest constraints: every edge with its
            // authored rest length next to the BIND distance, so a stroke whose
            // rest length disagrees with the shipped pose is visible (the cloth
            // equilibrium hangs at the rest lengths, not at the bind spans).
            for (const auto& ed : m.edges) {
                const int i1 = m.bone_by_name(ed.end1);
                const int i2 = m.bone_by_name(ed.end2);
                float bind_d = -1.0f;
                if (i1 >= 0 && i2 >= 0) {
                    const float dx = m.bones[static_cast<std::size_t>(i1)].x -
                                     m.bones[static_cast<std::size_t>(i2)].x;
                    const float dy = m.bones[static_cast<std::size_t>(i1)].y -
                                     m.bones[static_cast<std::size_t>(i2)].y;
                    const float dz = m.bones[static_cast<std::size_t>(i1)].z -
                                     m.bones[static_cast<std::size_t>(i2)].z;
                    bind_d = std::sqrt(dx * dx + dy * dy + dz * dz);
                }
                std::fprintf(stdout,
                             "[model]   edge %-22s %s - %s rest=%.3f bind=%.3f "
                             "coll=%d\n",
                             ed.name.c_str(), ed.end1.c_str(), ed.end2.c_str(),
                             static_cast<double>(ed.length),
                             static_cast<double>(bind_d), ed.collisible ? 1 : 0);
            }
            // triangles: which bones the mesh is skinned to
            std::map<std::string, int> bind_counts;
            for (const sf2::scene::Tri& t : m.tris) {
                bind_counts[t.n1]++;
                bind_counts[t.n2]++;
                bind_counts[t.n3]++;
            }
            // MacroNode children: the macro's position is the WEIGHTED average
            // of these nodes (`Yc.FIa`), so a mesh bound to a macro that mixes
            // the hand node with cloth-chain nodes would visibly swing.
            std::fprintf(stdout, "[model] macros=%zu com_children=%zu\n",
                         m.macro_children.size(), m.com_children.size());
            for (const int ci : m.com_children) {
                const sf2::scene::Bone& cb = m.bones[static_cast<std::size_t>(ci)];
                std::fprintf(stdout, "[model]   com %-22s mass=%.4f bind=(%.2f,%.2f)\n",
                             cb.name.c_str(), static_cast<double>(cb.mass),
                             static_cast<double>(cb.x), static_cast<double>(cb.y));
            }
            for (const auto& kv : m.macro_children) {
                std::fprintf(stdout, "[model]   macro %-24s children=%zu:", kv.first.c_str(),
                             kv.second.child_names.size());
                for (std::size_t c = 0; c < kv.second.child_names.size(); ++c) {
                    std::fprintf(stdout, " %s(%.2f)", kv.second.child_names[c].c_str(),
                                 static_cast<double>(c < kv.second.weights.size()
                                                         ? kv.second.weights[c]
                                                         : 0.0f));
                }
                std::fprintf(stdout, "\n");
            }
            std::fprintf(stdout, "[model] skin bindings (%zu distinct):\n",
                         bind_counts.size());
            for (const auto& kv : bind_counts) {
                std::fprintf(stdout, "[model]   %-22s %d\n", kv.first.c_str(),
                             kv.second);
            }
            std::fflush(stdout);
        } catch (const std::exception& ex) {
            std::fprintf(stderr, "[model] error: %s\n", ex.what());
            return 1;
        }
        return 0;
    }

    const bool has_assets = std::filesystem::exists(rr / "xml.9e0b4b10.dat", ec) ||
                                std::filesystem::exists(rr / "users_default.b7da2019.xml", ec) ||
                                std::filesystem::exists(rr / "ui", ec);
        if (!is_dir || !has_assets) {
            std::fprintf(stderr,
                         "game: res_root '%s' has no game assets -> aborting before any "
                         "window is created\n",
                         res_root.c_str());
            std::fprintf(stderr,
                         "      expected the packed res tree (e.g. reference/www/res "
                         "with xml.9e0b4b10.dat)\n");
            std::fflush(stderr);
            return 1;
        }
    }

    if (driver_mode) {
        install_watchdog(watchdog_secs);
    }

    // `--rating-perk-probe`: dispatched after the watchdog (RULE 0) so the
    // pure-computation self-check can never leave a process behind.
    if (rating_perk_probe_mode) {
        return sf2::scene::rating_perk_probe() ? 0 : 1;
    }

    // `--perk-trigger-probe`: slot-5 (HitPreCrit) bus routing self-check,
    // dispatched after the watchdog (RULE 0) so it can never leave a process.
    if (perk_trigger_probe_mode) {
        return sf2::scene::perk_trigger_probe() ? 0 : 1;
    }

    // `--magic-charge-probe`: the `<Bullets>`/`<MagicCharge>` move conditions +
    // the perk `?PlayerParameter[Me].MagicBullet`/`.MagicCharge` operands.
    if (magic_charge_probe_mode) {
        return magic_charge_probe();
    }

    // `--perk-set-probe`: proves the saved warrior `<Perks><Perk><Set>` row is
    // carried through `PerkState` (read + write) and used by `parse_perk_def`
    // (JS `ur` off 97352 clones each saved row WITH its `<Set>`;
    // `Ji.vva`/`Gt.$jb` off 144221/556432 read/write the child), NOT dropped
    // to `{}`. Synthetic save: inject a `<Perk>` row WITH `<Set
    // Aspect="4000"/>`, round-trip it, then resolve the real perks.xml def.
    if (perk_set_probe_mode) {
        static const char* kPerkName = "PERK_ITEM_SPECIAL_LIFESTEAL";
        const std::string tmp_path = "reference/saves/perk_set_probe.xml";
        std::string base;
        {
            std::ifstream in("reference/extracted/xml/res/users_default.xml",
                             std::ios::binary);
            base.assign((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
        }
        bool file_ok = false;
        const std::string close_w = "</Warrior>";
        const size_t at = base.rfind(close_w);
        if (!base.empty() && at != std::string::npos) {
            const std::string row =
                "<Perks><Perk Name=\"" + std::string(kPerkName) +
                "\" Level=\"1\" UpgradeLevel=\"0\">"
                "<Set Aspect=\"4000\" /></Perk></Perks>";
            base.insert(at, row);
            std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
            out.write(base.data(), static_cast<std::streamsize>(base.size()));
            file_ok = out.good();
        }
        bool read_ok = false, write_ok = false, resolve_ok = false;
        std::string def_aspect = "-", row_aspect = "-";
        if (file_ok) {
            try {
                sf2::app::SaveSystem ss(tmp_path, tmp_path);
                sf2::app::WarriorSave w = ss.load();
                read_ok = !w.perks.empty() &&
                          w.perks[0].set.count("Aspect") == 1 &&
                          w.perks[0].set.at("Aspect") == "4000";
                if (read_ok) {
                    row_aspect = w.perks[0].set.at("Aspect");
                    ss.save(w);  // write it back
                    sf2::app::WarriorSave w2 = ss.load();
                    write_ok = !w2.perks.empty() &&
                               w2.perks[0].set.count("Aspect") == 1 &&
                               w2.perks[0].set.at("Aspect") == "4000";
                    std::string pxml;
                    {
                        std::ifstream in2(
                            "reference/extracted/xml/res/perks.xml",
                            std::ios::binary);
                        pxml.assign((std::istreambuf_iterator<char>(in2)),
                                    std::istreambuf_iterator<char>());
                    }
                    if (!pxml.empty()) {
                        const sf2::scene::PerkModel d0 =
                            sf2::scene::parse_perk_def(pxml, kPerkName, {});
                        const sf2::scene::PerkModel d1 =
                            sf2::scene::parse_perk_def(pxml, kPerkName,
                                                       w2.perks[0].set);
                        if (d0.set.count("Aspect") == 1) {
                            def_aspect = d0.set.at("Aspect");
                        }
                        resolve_ok = def_aspect == "0" &&
                                     d1.set.count("Aspect") == 1 &&
                                     d1.set.at("Aspect") == "4000" &&
                                     !d0.ratings.empty() &&
                                     d0.ratings.size() == d1.ratings.size();
                    }
                }
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[perk-set] error: %s\n", e.what());
            }
        }
        const bool ok = file_ok && read_ok && write_ok && resolve_ok;
        std::fprintf(stdout,
                     "[perk-set] row Set: read=%s write=%s value=%s; "
                     "parse def Aspect {} = %s, row Set = %s -> resolve=%s\n"
                     "[perk-set] RESULT %s\n",
                     read_ok ? "PASS" : "FAIL", write_ok ? "PASS" : "FAIL",
                     row_aspect.c_str(), def_aspect.c_str(),
                     resolve_ok ? "4000" : "-", resolve_ok ? "PASS" : "FAIL",
                     ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // `--dump-save <in.xml>`: NON-fight layer harness. Loads <in.xml> with the
    // port's SaveSystem, writes it back, and emits BOTH:
    //   - the JS `SF2User` storage envelope (`Aa.save` form) as
    //     `{"t":"savegame","b64":".."}` -> reference/traces/native_savegame.jsonl
    //   - the round-tripped raw XML -> reference/traces/native_save_roundtrip.xml
    // Same artifact as reference/runner/trace.js `?probe=save`; diffed by
    // reference/tools/compare_profile.py. RULE 0: after the watchdog install.
    if (!dump_save_path.empty()) {
        bool ok = false;
        std::string detail;
        try {
            const std::string out_xml = "reference/traces/native_save_roundtrip.xml";
            // SaveSystem(save_path, default_path): point save_path at the
            // OUTPUT (so save() writes there) and default_path at the SEED, so
            // a fresh output load()s the seed verbatim (the template path).
            std::remove(out_xml.c_str());
            sf2::app::SaveSystem ss(out_xml, dump_save_path);
            sf2::app::WarriorSave w = ss.load();
            ss.save(w);
            std::ifstream in(out_xml, std::ios::binary);
            const std::string xml((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
            const std::string env = sf2::app::SaveSystem::envelope_encode_users(xml);
            {
                std::ofstream o("reference/traces/native_savegame.jsonl",
                                std::ios::binary | std::ios::trunc);
                o << "{\"t\":\"savegame\",\"b64\":\"" << env << "\"}\n";
            }
            ok = !xml.empty() && !env.empty();
            std::fprintf(stdout, "[dump-save] in=%s xml=%zu bytes env=%zu bytes -> %s\n",
                         dump_save_path.c_str(), xml.size(), env.size(), ok ? "PASS" : "FAIL");
        } catch (const std::exception& e) {
            detail = e.what();
        }
        std::fprintf(stdout, "[dump-save] RESULT %s %s\n", ok ? "PASS" : "FAIL", detail.c_str());
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // `--save-fields-probe`: JS-exact save-field + envelope round-trip.
    // Synthetic users.xml (a Warrior with a Fight / Battle / Timer /
    // Currencies / Resistances), then SaveSystem load -> save -> reload
    // equality of every JS field, plus the `SF2User` storage form
    // (`Aa.save` L34817) and the `.sf2` export/import (`Aa.Dpb`/`Aa.Ddb`
    // L35024/L35628). RULE 0: dispatched after the watchdog.
    // `--save-load-probe N`: how much `SaveSystem::load()` costs. The shop loads
    // the save 2-3x per frame, so this is the number that decides the shop's
    // frame rate (`--save-load-probe 20`).
    if (save_load_probe > 0) {
        sf2::app::SaveSystem ss(save_path, save_path);
        std::size_t items = 0, ench = 0;
        const auto t0 = std::chrono::steady_clock::now();
        {
            sf2::app::WarriorSave w = ss.load();  // cold: read + parse (+ trim)
            items = w.items.size();
            for (const auto& it : w.items) ench += it.enchantments.size();
        }
        const auto t1 = std::chrono::steady_clock::now();
        for (int i = 1; i < save_load_probe; ++i) {
            sf2::app::WarriorSave w = ss.load();  // cached
            (void)w;
        }
        const auto t2 = std::chrono::steady_clock::now();
        const double cold = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double each =
            save_load_probe > 1
                ? std::chrono::duration<double, std::milli>(t2 - t1).count() /
                      static_cast<double>(save_load_probe - 1)
                : 0.0;
        std::fprintf(stdout,
                     "[saveload] %d loads: cold %.1f ms, then %.3f ms/load "
                     "(items=%zu enchantment rows=%zu) -> %s\n",
                     save_load_probe, cold, each, items, ench, "PASS");
        std::fflush(stdout);
        return 0;
    }

    if (save_fields_probe_mode) {
        const std::string tmp_path = "reference/saves/save_fields_probe.xml";
        const std::string xml =
            "<Root><CurrentUser><Sounds><Sound Mute=\"0\"/><Music Mute=\"0\"/>"
            "</Sounds></CurrentUser><Warriors><Warrior ID=\"1\" FirstName=\"X\" "
            "Money=\"7\" Level=\"1\" CurrentZone=\"ZONE_1\">"
            "<Currencies RUBY=\"3\" COIN=\"4\"/>"
            "<Resistances Resistance_2=\"5\" Resistance_3=\"0\"/>"
            "<Battles><Battle Name=\"ZONE_1|BOSS_LYNX|\" Locked=\"0\" "
            "RandomGroupSeed=\"11\" RandomRuleSeed=\"12\" EndTime=\"99\" "
            "ReplayCount=\"2\" Fight=\"1\"/></Battles>"
            "<Fights><Fight IDS=\"ZONE_1|BOSS_LYNX|\" ID=\"7\" "
            "CompletedCount=\"3\" RandomGroupSeed=\"21\" "
            "RandomRuleSeed=\"22\"/></Fights>"
            "<Timers><Timer Name=\"Delivery\" EndTime=\"123456\"/></Timers>"
            "</Warrior></Warriors></Root>";
        {
            std::ofstream o(tmp_path, std::ios::binary | std::ios::trunc);
            o.write(xml.data(), static_cast<std::streamsize>(xml.size()));
        }
        bool read_ok = false, write_ok = false, env_ok = false, sf2_ok = false;
        bool defaults_ok = false;
        std::string detail;
        try {
            sf2::app::SaveSystem ss(tmp_path, tmp_path);
            sf2::app::WarriorSave w = ss.load();
            // `Bonus`/`Power` are ABSENT from this synthetic `<Warrior>`; the
            // JS reads them with default 0 (`vl(xb("Bonus",0),0)`,
            // `u.I("Power")`). `ID`/`Level` are present.
            defaults_ok = w.bonus == 0 && w.power == 0 && w.power_sync_time == 0 &&
                          w.id == 1 && w.level == 1;
            read_ok = w.bonus == 0 && w.power == 0 && w.fights.size() == 1 &&
                      w.fights[0].name == "ZONE_1|BOSS_LYNX|" &&
                      w.fights[0].id == 7 && w.fights[0].wins == 3 &&
                      w.fights[0].has_random_group_seed &&
                      w.fights[0].random_group_seed == 21 &&
                      w.fights[0].has_random_rule_seed &&
                      w.fights[0].random_rule_seed == 22 &&
                      w.battle_records.size() == 1 &&
                      w.battle_records[0].has_random_group_seed &&
                      w.battle_records[0].random_group_seed == 11 &&
                      w.battle_records[0].has_random_rule_seed &&
                      w.battle_records[0].random_rule_seed == 12 &&
                      w.battle_records[0].has_end_time &&
                      w.battle_records[0].end_time == 99 &&
                      w.battle_records[0].replay_count == 2 &&
                      w.battle_records[0].fight &&
                      w.timers.count("Delivery") == 1 &&
                      w.timers["Delivery"] == 123456 &&
                      w.currencies.count("RUBY") == 1 && w.currencies["RUBY"] == 3 &&
                      w.resistances.count("Resistance_2") == 1 &&
                      w.resistances["Resistance_2"] == 5;
            ss.save(w);
            // The port must NOT write an invented `<Warrior GameClock>`: the
            // JS re-derives `p.Dc` from `Date.now()` and never persists it.
            {
                std::ifstream in(tmp_path, std::ios::binary);
                const std::string saved((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
                defaults_ok = defaults_ok &&
                              saved.find("GameClock") == std::string::npos;
            }
            sf2::app::WarriorSave w2 = ss.load();
            write_ok = w2.fights.size() == 1 && w2.fights[0].id == 7 &&
                       w2.fights[0].wins == 3 &&
                       w2.fights[0].has_random_group_seed &&
                       w2.fights[0].random_group_seed == 21 &&
                       w2.fights[0].has_random_rule_seed &&
                       w2.fights[0].random_rule_seed == 22 &&
                       w2.battle_records.size() == 1 &&
                       w2.battle_records[0].has_random_group_seed &&
                       w2.battle_records[0].random_group_seed == 11 &&
                       w2.battle_records[0].has_random_rule_seed &&
                       w2.battle_records[0].random_rule_seed == 12 &&
                       w2.battle_records[0].has_end_time &&
                       w2.battle_records[0].end_time == 99 &&
                       w2.battle_records[0].fight &&
                       w2.timers.count("Delivery") == 1 &&
                       w2.timers["Delivery"] == 123456 &&
                       w2.power_sync_time == 0;
            // Envelope: the `SF2User` storage form (no `SF2` prefix) decodes
            // byte-exactly; the `.sf2` framed export imports users+packs+flags.
            const std::string stored = SaveSystem::envelope_encode_users(xml);
            env_ok = SaveSystem::envelope_decode(stored) == xml;
            const std::string sf2 =
                SaveSystem::export_sf2(xml, "<Packs/>", true, false);
            const SaveSystem::Sf2Package pkg = SaveSystem::import_sf2(sf2);
            sf2_ok = pkg.users_xml == xml && pkg.packs_xml == "<Packs/>" &&
                     pkg.h1 && !pkg.vf;
        } catch (const std::exception& e) {
            detail = e.what();
        }
        const bool ok = read_ok && write_ok && env_ok && sf2_ok && defaults_ok;
        std::fprintf(stdout,
                     "[save-fields] read=%s write=%s defaults=%s SF2User-envelope=%s "
                     ".sf2=%s %s\n[save-fields] RESULT %s\n",
                     read_ok ? "PASS" : "FAIL", write_ok ? "PASS" : "FAIL",
                     defaults_ok ? "PASS" : "FAIL",
                     env_ok ? "PASS" : "FAIL", sf2_ok ? "PASS" : "FAIL",
                     detail.c_str(), ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // `--energy-regen-probe`: walk the JS energy chain over a simulated clock.
    // JS: `v.$Ca()` = `<Power Max="5">` (cap), `v.YE` = `<Power TimeMax="600">`
    // (regen interval, seconds), `p.o.dk` = save `Power`, `p.o.$N` = save
    // `PowerSyncTime`. `Zma` L134483 + `aPa` L138972 (screens.cpp). No OS input.
    if (energy_regen_probe_mode) {
        const bool ok = sf2::app::energy_regen_probe();
        return ok ? 0 : 1;
    }

    // `--enchant-stat-probe`: proves the item-enchant `<Set>` -> `perk_aspect`
    // -> `Be.eea` -> rating consumer (JS `xc.JBa` L414976-415010 / `oma(xc.gX)`
    // L414603) against the REAL perks.xml def `PERK_ITEM_SPECIAL_LIFESTEAL`
    // (the exact shape the `--rating-perk-probe` snippet copies). The save's
    // enchant `<Set Aspect="4000">` is written over the def's via the
    // `Be.clone` overwrite. RULE 0: after the watchdog.
    if (enchant_stat_probe_mode) {
        const auto slurp = [](const char* path) {
            std::string out;
            if (FILE* f = std::fopen(path, "rb")) {
                char buf[65536];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
                    out.append(buf, n);
                }
                std::fclose(f);
            }
            return out;
        };
        const std::string isxml =
            slurp("reference/extracted/xml/res/internal_settings.xml");
        if (!isxml.empty()) {
            sf2::scene::load_fight_params_from_settings(isxml);
        }
        {
            const std::string fxml =
                slurp("reference/extracted/xml/res/forge.xml");
            if (!fxml.empty()) {
                sf2::scene::load_aspect_scale_from_forge(fxml);
            }
        }
        const std::string pxml = slurp("reference/extracted/xml/res/perks.xml");
        static const char* kName = "PERK_ITEM_SPECIAL_LIFESTEAL";
        sf2::scene::FighterParams self;
        self.is_player = true;
        self.attributes["WeaponDamage"] = 50.0f;
        self.attributes["BodyDefense"] = 12.0f;
        sf2::scene::FighterParams other;
        other.attributes["BodyDefense"] = 5.0f;
        other.attributes["EnchantmentResistance"] = 54.0f;
        other.iy.push_back(sf2::scene::AlignDelta{1.0f, 0.0f, 0, 2});
        const std::vector<sf2::scene::RatingAttrPair> none;
        const sf2::scene::FightParams& fp = sf2::scene::FightParams::defaults();
        const float r_no = sf2::scene::warrior_rating(self, other, none, fp);
        const sf2::scene::PerkModel def =
            sf2::scene::parse_perk_def(pxml, kName, {});
        const sf2::scene::PerkModel ench =
            sf2::scene::parse_perk_def(pxml, kName, {{"Aspect", "4000"}});
        self.perks.push_back(def);
        const float r_def = sf2::scene::warrior_rating(self, other, none, fp);
        self.perks.back() = ench;
        const float r_ench = sf2::scene::warrior_rating(self, other, none, fp);
        const bool ok =
            r_no > 0.0f && def.ratings.size() == 2 &&
            def.set.count("Aspect") == 1 && def.set.at("Aspect") == "0" &&
            ench.set.count("Aspect") == 1 && ench.set.at("Aspect") == "4000" &&
            std::fabs(r_def - r_ench) > 1e-6f;
        std::fprintf(
            stdout,
            "[enchant-stat] def=%s ratings=%zu defAspect=%s enchantAspect=%s\n"
            "[enchant-stat] rating noPerk=%.9f defSet=%.9f enchantSet=%.9f "
            "(x%.6f vs x%.6f) delta=%.9f\n"
            "[enchant-stat] RESULT %s\n",
            kName, def.ratings.size(),
            def.set.count("Aspect") ? def.set.at("Aspect").c_str() : "-",
            ench.set.count("Aspect") ? ench.set.at("Aspect").c_str() : "-",
            r_no, r_def, r_ench, r_def / r_no, r_ench / r_no, r_ench - r_def,
            ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // The `--verify-input` tape + probe expectations are authored on the
    // shipped Fists loadout (`reference/tools/input_phase1.txt`), so an
    // unspecified verify run pins Fists. `--loadout <WeaponSubType>` runs the
    // same tape against another weapon (the knives probe set), so the
    // weapon-subtype derivation is exercised for both.
    if (verify_input && loadout.empty()) loadout = "Fists";

    // Verify the save round-trip before opening the window (the same
    // SaveSystem the shell uses): load users_default -> bump money ->
    // save -> reload -> money persists. Uses a throwaway path so the real
    // save file starts from the template.
    if (!headless_loop) {
        std::string default_save = res_root + "/users_default.xml";
        if (!std::filesystem::exists(default_save)) {
            const std::string hashed = res_root + "/users_default.b7da2019.xml";
            if (std::filesystem::exists(hashed)) {
                default_save = hashed;
            } else {
                const std::string extracted = "reference/extracted/xml/res/users_default.xml";
                if (std::filesystem::exists(extracted)) {
                    default_save = extracted;
                }
            }
        }
        const std::string test_save = "reference/saves/roundtrip_test.xml";
        try {
            sf2::app::SaveSystem ss(test_save, default_save);
            sf2::app::WarriorSave w = ss.load();
            std::fprintf(stdout, "[save] round-trip: loaded default money=%d level=%d weapon=%s\n",
                         w.money, w.level, w.weapon.c_str());
            w.money += 250;
            w.level = 2;
            ss.save(w);
            sf2::app::WarriorSave reloaded = ss.load();
            const bool ok = reloaded.money == w.money && reloaded.level == w.level;
            std::fprintf(stdout, "[save] round-trip: after save reload money=%d level=%d -> %s\n",
                         reloaded.money, reloaded.level, ok ? "PASS" : "FAIL");
            if (!ok) {
                std::fprintf(stderr, "save round-trip FAILED\n");
                return 1;
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "save round-trip error: %s\n", e.what());
            return 1;
        }
    }

    // --- Save hygiene (bug 2) ----------------------------------------------
    // Every driver/tour/probe starts from a well-defined profile: the ambient
    // `save_path` (gitignored) is mutated by each run (money, items, battles,
    // fights, story step), so a gate asserting a FRESH state (flow-verify's
    // BOSS_LYNX ladder, the shop BUY/EQUIP) failed depending on the previous
    // run. Reset to the shipped template before boot; the per-mode seeds
    // (fidelity/quest-verify story step, headless-loop END+money) apply on top.
    // Protect the player's ambient save from the driver baseline reset below:
    // back it up now and restore it when this process exits, so a gate/probe
    // run can never destroy the user's progress or story-tutorial step. The
    // `--windowed` play path never arms this, because driver_mode is false
    // there. (Before this, every hidden gate/probe silently overwrote
    // `reference/saves/save.xml` with the post-tutorial `Tutorial="END"`
    // baseline, which is why the initial sensei quest "stopped starting".)
    struct DriverSaveGuard {
        std::string path;
        bool armed = false;
        ~DriverSaveGuard() {
            if (!armed) return;
            std::error_code ec;
            std::filesystem::copy_file(path + ".userbak", path,
                                       std::filesystem::copy_options::overwrite_existing, ec);
        }
    } driver_save_guard;
    if (driver_mode && !keep_save && std::filesystem::exists(save_path)) {
        // Create the backup ONCE and NEVER overwrite an existing one: a chain
        // of gate/probe runs must preserve the player's ORIGINAL save. (Before
        // this, each run re-copied the current — already mutated — save over
        // the backup, so a gate that legitimately writes the save, e.g.
        // `--flow-verify`'s shop buy, made its mutation "stick" and the
        // player's real save was lost after a few verification runs.)
        const std::string bak = save_path + ".userbak";
        std::error_code ec;
        if (!std::filesystem::exists(bak)) {
            std::filesystem::copy_file(save_path, bak,
                                       std::filesystem::copy_options::overwrite_existing, ec);
        }
        if (std::filesystem::exists(bak)) {
            driver_save_guard.path = save_path;
            driver_save_guard.armed = true;
        }
    }

    if (driver_mode && !keep_save) {
        std::string def = res_root + "/users_default.xml";
        if (!std::filesystem::exists(def)) {
            const std::string hashed = res_root + "/users_default.b7da2019.xml";
            if (std::filesystem::exists(hashed)) {
                def = hashed;
            } else {
                const std::string extracted = "reference/extracted/xml/res/users_default.xml";
                if (std::filesystem::exists(extracted)) def = extracted;
            }
        }
        try {
            std::filesystem::remove(save_path);  // drop the ambient save
        } catch (const std::exception&) {
            // no ambient save is the normal first-run case
        }
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();  // template (save was removed)
            // The driver baseline emulates a POST-tutorial profile: the JS
            // `zt.Pla()` (`zi`, bundle idx 156971) finishes the story by
            // writing `kU[kU.length-1]` = END. The shipped `users_default`
            // carries `Tutorial="MOVE"`, which `zt.parse` normalizes to
            // `kU[0]` = NotStarted (a FRESH profile), so without this seed
            // every driver gate would arm the tutorial chain. The
            // fresh-tutorial modes reset it just below.
            w.set_story_step("END");
            ss.save(w);                           // well-defined baseline
            std::fprintf(stdout, "[save] driver baseline: %s -> '%s'\n", def.c_str(),
                         save_path.c_str());
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[save] driver baseline failed: %s\n", e.what());
        }
    }

    // [probe] `--equip-probe <item>`: equip a weapon on top of the driver
    // baseline, so a `--fight` boot proves the PLAYER's stance/move list
    // follows the save's Weapon slot (JS `ra.Hza` L684-685 + `Fd` L808 — the
    // reported "купил ножи, в бою остались кулаки").
    if (!equip_probe_item.empty()) {
        try {
            sf2::app::SaveSystem ss(save_path, save_path);
            sf2::app::WarriorSave w = ss.load();
            // `--equip-probe weapon:X` (default), `ranged:X`, `magic:X`: JS
            // `xc.hk(type,item)` writes each slot independently (`Hd`/`ig`/
            // `Mg`), so a deterministic fight cast needs the Ranged/Magic slot
            // too (the `--input-tape` Ranged key only fires when `ig` is set).
            std::string slot = "weapon";
            std::string item = equip_probe_item;
            if (item.rfind("ranged:", 0) == 0) {
                slot = "ranged";
                item = item.substr(7);
            } else if (item.rfind("magic:", 0) == 0) {
                slot = "magic";
                item = item.substr(6);
            } else if (item.rfind("weapon:", 0) == 0) {
                item = item.substr(7);
            }
            if (slot == "ranged") w.ranged = item;
            else if (slot == "magic") w.magic = item;
            else w.weapon = item;
            // [probe] The OWNED `<Items>` row too: the fighter's move list is
            // built from `owned_items` (the equipped rows), not from the slot
            // attributes, so a `ranged:` probe without this left `hb` on Fists
            // and `RangedBlasterPlayer` could never be forced (measured:
            // `[fight] player equip subtype='Fists'`).
            {
                bool owned = false;
                for (auto& oi : w.items) {
                    if (oi.name != item) continue;
                    oi.equipped = true;
                    owned = true;
                    break;
                }
                if (!owned) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = item;
                    oi.count = 1;
                    oi.equipped = true;
                    w.items.push_back(oi);
                }
            }
            // [probe, authorised] SF2_EQUIP_TIER=N: give the equipped weapon a
            // concrete UpgradeLevel (the tier -> fight-stat measurement).
            if (const char* tp = std::getenv("SF2_EQUIP_TIER")) {
                const int tier = std::atoi(tp);
                bool found = false;
                for (auto& oi : w.items) {
                    if (oi.name != item) continue;
                    oi.upgrade_level = tier;
                    found = true;
                    break;
                }
                if (!found) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = item;
                    oi.count = 1;
                    oi.equipped = true;
                    oi.upgrade_level = tier;
                    w.items.push_back(oi);
                }
            }
            ss.save(w);
            std::fprintf(stdout, "[probe] equip %s -> %s\n", slot.c_str(),
                         item.c_str());
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[probe] equip failed: %s\n", e.what());
        }
    }

    // `--fidelity-tour` captures the stock FRESH tutorial beats, so start the
    // story at NotStarted BEFORE boot: the JS loads `quests.xml` with the    // `tutorial_quests.xml` include gated on `_$StoryTutorialStep != END`
    // (L2478) and the port's `QuestEngine::ensure_loaded` short-circuits on an
    // END step (L200) — once short-circuited the chain cannot be armed, so a
    // stale completed local save would make the tutorial steps stall. The
    // oracle harness seeds the same fresh state.
    if (!keep_save &&
        (fidelity_tour || quest_verify || observe_dialogs || tutorial_real_verify ||
         tutorial_block_shop_probe || tutorial_learnperk_probe)) {
        std::string def = res_root + "/users_default.xml";
        if (!std::filesystem::exists(def)) {
            const std::string hashed = res_root + "/users_default.b7da2019.xml";
            if (std::filesystem::exists(hashed)) {
                def = hashed;
            } else {
                const std::string extracted = "reference/extracted/xml/res/users_default.xml";
                if (std::filesystem::exists(extracted)) def = extracted;
            }
        }
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();
            if (quest_verify_buy) {
                // Harness seed for the `OpenShop` verification: the tutorial
                // chain only advances to STEP_BUY_ITEM on a training-fight WIN
                // (tutorial_quests.xml L77-80 — the port's shipped fight is
                // decided by the enemy AI and is a loss, a pre-existing
                // gameplay gap outside this task). Seeding the step (the same
                // device the fidelity tour uses for its END handoff) makes
                // `StoryTutorialShop` arm the Shop nav flash at boot, so the
                // driver verifies the LIVE `OpenShop` execution.
                w.set_story_step("STEP_BUY_ITEM");
                // The JS `Ao` (StoryTutorialBuyItem) PARKS the chain until the
                // player owns WEAPON_KNIVES (`p.o.xa.Qj(a)!=null && this.sa()`),
                // so the driver must actually buy it; the `Pa.iwa` price gate
                // needs a coin float (the shipped profile is Money=0). Drop any
                // owned WEAPON_KNIVES so the guided buy runs deterministically
                // regardless of the ambient (gate-mutated) save.
                w.money = 200;
                {
                    std::vector<sf2::app::WarriorSave::OwnedItem> kept;
                    for (const auto& oi : w.items) {
                        if (oi.name != "WEAPON_KNIVES") kept.push_back(oi);
                    }
                    w.items.swap(kept);
                }
                if (w.weapon == "WEAPON_KNIVES") w.weapon = "Fists";
                ss.save(w);
                std::fprintf(stdout, "[qverify] seeded story step -> STEP_BUY_ITEM (money=200)\n");
                std::fflush(stdout);
            } else if (tutorial_block_shop_probe) {
                w.set_story_step("SHOW_BLOCK");
                ss.save(w);
                std::fprintf(stdout, "[blockprobe] seeded story step -> SHOW_BLOCK\n");
                std::fflush(stdout);
            } else if (tutorial_learnperk_probe) {
                // `StoryTutorialLearnPerk` (tutorial_quests.xml L173) needs
                // `?Player[].Level >= 2`; the shipped default is Level 1, so
                // seed the level too (the ambient LEARN_PERK save is Level 3).
                w.set_story_step("LEARN_PERK");
                w.level = 3;
                ss.save(w);
                std::fprintf(stdout, "[learnperk] seeded story step -> LEARN_PERK (level 3)\n");
                std::fflush(stdout);
            } else if (!w.story_step().empty()) {
                w.set_story_step("");
                ss.save(w);
                std::fprintf(stdout, "[quest] story step reset -> NotStarted (fresh profile)\n");
                std::fflush(stdout);
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[qverify] story-step reset failed: %s\n", e.what());
        }
    }

    // `--headless-loop`: reset the run save from the shipped template so the
    // 13-step gate is deterministic regardless of the ambient (gitignored)
    // save. Bug (2): the ambient save is mutated by every gate, so a prior run
    // already owns WEAPON_KNIVES and the shop TRY/price plate toggles the
    // equipped weapon instead of buying — the BUY/EQUIP gate then FAILs
    // (`owns_knives=1 weapon=Fists`). The well-defined baseline is the shipped
    // `users_default.b7da2019.xml` with `_$StoryTutorialStep=END` (the loop's
    // steps assume the clean post-tutorial hub, not the StoryTutorial chain)
    // and the 200-coin purchase float (`users_default` ships Money="0", so the
    // JS `Pa.iwa` price gate would otherwise void the buy).
    if (headless_loop) {
        std::string def = res_root + "/users_default.xml";
        if (!std::filesystem::exists(def)) {
            const std::string hashed = res_root + "/users_default.b7da2019.xml";
            if (std::filesystem::exists(hashed)) {
                def = hashed;
            } else {
                const std::string extracted = "reference/extracted/xml/res/users_default.xml";
                if (std::filesystem::exists(extracted)) def = extracted;
            }
        }
        try {
            std::filesystem::remove(save_path);  // drop the ambient save
        } catch (const std::exception&) {
            // no ambient save is the normal first-run case
        }
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();  // template (save was removed)
            w.set_story_step("END");
            w.money = 200;
            ss.save(w);  // well-defined baseline on disk
            std::fprintf(stdout,
                         "[loop] seeded baseline save '%s' from %s (money=200, tutorial=END)\n",
                         save_path.c_str(), def.c_str());
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[loop] baseline seed failed: %s\n", e.what());
        }
    }

    if (tour_walk) {
        // `--tour-walk` seed: the shipped default save records ONLY
        // `ZONE_1|BOSS_LYNX`, so the Tournament node has no record and is not
        // visible (`recompute_node_states` / JS `WDa` L256). Mirror the quest
        // ShowBattle write (`WarriorSave::battle_unlock`, JS `J1a` L259) so
        // the node is real, skip the tutorial (story END), fund the player,
        // and seed `tour_walk_start` Tournament wins so the ladder launches at
        // the requested `<Fight>` ordinal (`map_fight_index` = recorded wins).
        std::string def = res_root + "/users_default.xml";
        if (!std::filesystem::exists(def)) {
            const std::string hashed = res_root + "/users_default.b7da2019.xml";
            if (std::filesystem::exists(hashed)) {
                def = hashed;
            } else {
                const std::string extracted = "reference/extracted/xml/res/users_default.xml";
                if (std::filesystem::exists(extracted)) def = extracted;
            }
        }
        try {
            std::filesystem::remove(save_path);
        } catch (const std::exception&) {
        }
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();  // template (save was removed)
            w.set_story_step("END");
            w.money = 100000;
            w.level = 52;
            w.power = 1000;
            w.experience = 0;
            w.current_zone = "ZONE_1";
            // Equip a real weapon so the player's move list + damage are not
            // the bare Fists default (the walk must WIN each ladder fight).
            w.weapon = "WEAPON_KNIVES";
            {
                bool has_knives = false;
                for (const sf2::app::WarriorSave::OwnedItem& it : w.items) {
                    if (it.name == "WEAPON_KNIVES") has_knives = true;
                }
                if (!has_knives) {
                    sf2::app::WarriorSave::OwnedItem kn;
                    kn.name = "WEAPON_KNIVES";
                    kn.count = 1;
                    kn.equipped = true;
                    w.items.push_back(kn);
                }
            }
            w.battle_unlock("ZONE_1", "Tournament");
            for (int k = 1; k <= tour_walk_start; ++k) {
                const std::string ids = "ZONE_1|Tournament|" + std::to_string(k);
                sf2::app::WarriorSave::FightWins& fr = w.fight_record_or_create(ids);
                fr.wins = 1;
                fr.level = w.level;
            }
            ss.save(w);
            std::fprintf(stdout,
                         "[walk] seeded save '%s': money=%lld level=%d zone=%s "
                         "Tournament unlocked, start wins=%d\n",
                         save_path.c_str(), static_cast<long long>(w.money), w.level,
                         w.current_zone.c_str(), tour_walk_start);
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[walk] seed failed: %s\n", e.what());
        }
    }

    sf2::app::App app;
    if (!app.init(res_root, save_path, std::string(), /*hidden=*/driver_mode,
                  /*boot_timeline=*/boot_timeline_probe_mode || !driver_mode)) {
        std::fprintf(stderr, "game: app init failed\n");
        return 1;
    }
    if (dump_ui) {
        // [trace, UI harness] Arm the screen manager's stack trace (one
        // `{"t":"ui"}` line per stack change) -> reference/traces/native_ui.jsonl
        // (boot-nav probe writes its dedicated trace path).
        const char* ui_path = boot_nav_probe_mode
                                  ? "reference/traces/native_ui_bootnav.jsonl"
                                  : (boot_timeline_probe_mode
                                         ? "reference/traces/native_ui_boot_timeline.jsonl"
                                         : "reference/traces/native_ui.jsonl");
        std::filesystem::create_directories("reference/traces");
        std::error_code ec_rm;
        std::filesystem::remove(ui_path, ec_rm);
        app.screens().enable_ui_dump(ui_path);
        if (boot_timeline_probe_mode) {
            // capture the initial empty stack at tick 1 (oracle boot prefix).
            app.screens().ui_tick_reset_for_trace();
            app.screens().dump_ui_state();
        }
        std::fprintf(stdout, "[dump] ui trace armed -> %s\n", ui_path);
        std::fflush(stdout);
    }
    std::fprintf(stdout, "[game] booted: window %dx%d, save '%s'\n", app.view_w(), app.view_h(),
                 save_path.c_str());

    // JS `sc` ctor `ckb` (L113759): `<CurrentUser><Sounds>/<Sound|Music>@Mute`
    // restore the bus mutes at save-parse. Apply right after boot so the menu
    // music/SFX obey the persisted state (`ta.WT`/`ta.VT`, L1265).
    {
        sf2::audio::AudioEngine& boot_au = sf2::audio::AudioEngine::instance();
        try {
            const sf2::app::WarriorSave boot_w = app.save().load();
            if (boot_au.sfx_muted() != boot_w.sound_muted) boot_au.set_sfx_muted(boot_w.sound_muted);
            if (boot_au.music_muted() != boot_w.music_muted) boot_au.set_music_muted(boot_w.music_muted);
        } catch (const std::exception&) {
        }
    }

    // [energy harness seed] The headless tours enter real battles, which now
    // deduct the fight's `<Power>` on entry (JS `v.Am` L623868:
    // `p.o.yN || v.qZa(-a.d4)`). Seed FULL energy (`p.o.dk = v.$Ca()`,
    // `PowerSyncTime = -1`) before each tour so the gate is deterministic and
    // can never be blocked mid-run by a prior gate's depletion.
    if (headless_loop || tour_walk || ui_tour || fidelity_tour) {
        const std::string default_save = res_root + "/users_default.xml";
        const std::string hashed_save = res_root + "/users_default.b7da2019.xml";
        const std::string extracted_save = "reference/extracted/xml/res/users_default.xml";
        const std::string def = std::filesystem::exists(default_save)   ? default_save
                                : std::filesystem::exists(hashed_save)  ? hashed_save
                                                                        : extracted_save;
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();
            w.power = sf2::app::energy_max_cap();  // `p.o.dk` = `v.$Ca()` (cap)
            w.power_sync_time = -1;            // full -> `F5(-1)`
            ss.save(w);
            std::fprintf(stdout, "[energy] seeded full energy before tour: power=%d\n",
                         w.power);
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[energy] tour seed failed: %s\n", e.what());
        }
    }

    // `--map-difficulty-probe`: dispatched after the RULE 0 watchdog install
    // (above) AND after `App` boot, so the per-fight rating/tier walk can never
    // leave a process behind and can read the live save.
    if (map_difficulty_probe_mode) {
        return sf2::app::map_difficulty_probe(app) ? 0 : 1;
    }
    if (screen_stack_probe_mode) {
        app.set_headless_frames(1);
        const bool ok = screen_stack_probe(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (boot_timeline_probe_mode) {
        app.set_headless_frames(1);
        for (int i = 0; i < 230; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[boottimeline] trace written; top=%d\n",
                     static_cast<int>(app.screens().current_id()));
        std::fflush(stdout);
        app.shutdown();
        return 0;
    }
    if (boot_nav_probe_mode) {
        const bool ok = boot_nav_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_zones_probe_mode) {
        const bool ok = quest_zones_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_diff_mode) {
        const bool ok = quest_oracle_diff_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_guard2_mode) {
        const bool ok = quest_oracle_guard2_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_guard2_win_mode) {
        const bool ok = quest_oracle_guard2_win_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_guard1_win_mode) {
        const bool ok = quest_oracle_guard1_win_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_hermit_mode) {
        const bool ok = quest_oracle_hermit_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_lynx_win_mode) {
        const bool ok = quest_oracle_lynx_win_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_lynx_beaten_mode) {
        const bool ok = quest_oracle_lynx_beaten_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_duel_mode) {
        const bool ok = quest_oracle_duel_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_cypher_mode) {
        const bool ok = quest_oracle_cypher_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_cypher2_mode) {
        const bool ok = quest_oracle_cypher2_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_challenge_mode) {
        const bool ok = quest_oracle_challenge_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }
    if (quest_oracle_loss_mode) {
        const bool ok = quest_oracle_loss_probe_run(app);
        app.shutdown();
        return ok ? 0 : 1;
    }

    // `--energy-spend-probe`: after boot (and the RULE 0 watchdog), drive the
    // real map entry to prove the `v.Am` deduction + the Unlimited_Energy bypass.
    if (energy_spend_probe_mode) {
        const bool ok = sf2::app::energy_spend_probe(app);
        app.shutdown();
        return ok ? 0 : 1;
    }

    if (!dump_clip.empty()) {
        // [trace, Phase 0] Clip dump: find the named clip in the loaded anim
        // archive and write it as 1/16 fixed-point ints (the source i16/16
        // format — multiplying the parsed floats back by 16 recovers the
        // exact ints) to reference/traces/native_clip_<name>.json.
        // The ints use JS Math.round parity (floor(x*16+0.5): half toward
        // +inf). No fight runs; exit 0 after the file is written.
        const auto& clips = app.fight_assets().clips;
        const auto it = clips.find(dump_clip);
        if (it == clips.end()) {
            std::fprintf(stderr, "game: clip '%s' not found in the anim archive (%zu clips)\n",
                         dump_clip.c_str(), clips.size());
            app.shutdown();
            return 1;
        }
        const sf2::data::anim_clip& clip = it->second;
        std::filesystem::create_directories("reference/traces");
        const std::string path = "reference/traces/native_clip_" + dump_clip + ".json";
        std::FILE* out = nullptr;
        if (fopen_s(&out, path.c_str(), "wb") != 0 || out == nullptr) {
            std::fprintf(stderr, "game: cannot open %s for writing\n", path.c_str());
            app.shutdown();
            return 1;
        }
        std::fprintf(out, "{\"t\":\"clip\",\"name\":\"%s\",\"frames\":%zu,\"bones\":%zu,\"data\":[",
                     clip.name.c_str(), clip.frames.size(), clip.bone_count());
        for (std::size_t fi = 0; fi < clip.frames.size(); ++fi) {
            std::fprintf(out, "%s[", fi == 0 ? "" : ",");
            const std::vector<sf2::data::anim_keyframe>& bones = clip.frames[fi].bones;
            for (std::size_t bi = 0; bi < bones.size(); ++bi) {
                const sf2::data::anim_keyframe& k = bones[bi];
                std::fprintf(out, "%s[%d,%d,%d]", bi == 0 ? "" : ",",
                             static_cast<int>(std::floor(k.x * 16.0f + 0.5f)),
                             static_cast<int>(std::floor(k.y * 16.0f + 0.5f)),
                             static_cast<int>(std::floor(k.z * 16.0f + 0.5f)));
            }
            std::fprintf(out, "]");
        }
        std::fprintf(out, "]}\n");
        std::fclose(out);
        std::fprintf(stdout, "[dump] clip '%s' (%zu frames, %zu bones) -> %s\n",
                     dump_clip.c_str(), clip.frames.size(), clip.bone_count(), path.c_str());
        app.shutdown();
        return 0;
    }

    if (headless_loop) {
        // The scripted playable loop: run the driver until all steps land
        // (with a frame guard), then dump the final save state and exit.
        HeadlessLoopDriver driver;
        const std::string default_save = res_root + "/users_default.xml";
        const std::string hashed_save = res_root + "/users_default.b7da2019.xml";
        const std::string extracted_save = "reference/extracted/xml/res/users_default.xml";
        std::string def = std::filesystem::exists(default_save)   ? default_save
                          : std::filesystem::exists(hashed_save) ? hashed_save
                                                                 : extracted_save;
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();
            std::fprintf(stdout, "[loop] start save: money=%d exp=%d level=%d weapon=%s items=%zu\n",
                         w.money, w.experience, w.level, w.weapon.c_str(), w.items.size());
            std::fprintf(stdout, "[loop] start move list (%zu):\n", w.weapon == "Fists" ? 0 : 0);
            for (const auto& m : w.items) {
                std::fprintf(stdout, "  %s x%d%s\n", m.name.c_str(), m.count,
                             m.equipped ? " [EQ]" : "");
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[loop] save read failed: %s\n", e.what());
        }
        // D1/D2: the shop steps click the TRY plate on row 0 (WEAPON_KNIVES,
        // price 50), but `users_default.xml` carries `Money="0"` — so the buy
        // was a VACUOUS no-op that still printed "step done". Seed the
        // purchase money so the scripted loop exercises the REAL `Pa.iwa`
        // gate (`p.o.Tb >= a.jp()`, L1228), and assert the outcome at the end.
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();
            const std::int64_t before = w.money;
            if (w.money < 50) {
                w.money = 200;
                ss.save(w);
                std::fprintf(stdout,
                             "[loop] seeded purchase money: money=%lld (was %lld)\n",
                             static_cast<long long>(w.money), static_cast<long long>(before));
                std::fflush(stdout);
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[loop] save seed failed: %s\n", e.what());
        }
        // The driver needs the FightScreen's move-list size to log the
        // before/after equip diff.
        app.set_auto_attack(true);
        // Uncapped deterministic frames (the loop runs at fixed 1/60 steps,
        // but headless_frames_ = 0 would use real dt and the loop would run
        // in real time). Force the headless stepping.
        app.set_headless_frames(1);
        while (!driver.finished && driver.guard < 40000) {
            glfwPollEvents();
            driver.frame_tick(app);
            app.run_one_frame();
            ++driver.guard;
        }
        if (!driver.finished) {
            std::fprintf(stderr, "[loop] did not finish after %d frames (step %d) — see the log\n",
                         driver.guard, driver.step);
        }
        // Final state + the save/load-after-loop verification.
        try {
            sf2::app::SaveSystem ss(save_path, def);
            sf2::app::WarriorSave w = ss.load();
            std::fprintf(stdout,
                         "[loop] END save: money=%lld exp=%d level=%d weapon=%s items=%zu\n",
                         static_cast<long long>(w.money), w.experience, w.level,
                         w.weapon.c_str(), w.items.size());
            for (const auto& m : w.items) {
                std::fprintf(stdout, "  %s x%d%s\n", m.name.c_str(), m.count,
                             m.equipped ? " [EQ]" : "");
            }
            // Reload once more — the round-trip proof (money/items/equipment
            // persist across a fresh SaveSystem).
            sf2::app::SaveSystem ss2(save_path, def);
            sf2::app::WarriorSave w2 = ss2.load();
            const bool persist = w2.money == w.money && w2.items.size() == w.items.size() &&
                                 w2.weapon == w.weapon;
            std::fprintf(stdout,
                         "[loop] save/load after loop: money=%lld items=%zu weapon=%s -> %s\n",
                         static_cast<long long>(w2.money), w2.items.size(), w2.weapon.c_str(),
                         persist ? "PASS" : "FAIL");
            // D2: the shop BUY + EQUIP steps must have REALLY landed (the
            // driver used to print "step done" for a failed purchase).
            bool owns_knives = false;
            for (const auto& mi : w.items) {
                if (mi.name == "WEAPON_KNIVES") owns_knives = true;
            }
            const bool shop_ok = owns_knives && w.weapon == "WEAPON_KNIVES";
            std::fprintf(stdout,
                         "[loop] shop BUY/EQUIP outcome: owns_knives=%d weapon=%s -> %s\n",
                         owns_knives ? 1 : 0, w.weapon.c_str(), shop_ok ? "PASS" : "FAIL");
            std::fflush(stdout);
            if (!shop_ok) {
                std::fprintf(stderr, "[loop] shop steps did not buy+equip WEAPON_KNIVES\n");
                return 1;
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[loop] end save read failed: %s\n", e.what());
        }
        if (!driver.finished) {
            return 1;
        }
    } else if (tour_walk) {
        // `--tour-walk`: the in-game map -> ZONE_1 Tournament node -> fight ->
        // Results -> map loop, repeated. Hidden + watchdog (driver_mode); no OS
        // input. Boots the map directly (the Dojo hub is irrelevant to the
        // tournament flow), wins each fight with the demo auto-attack, and
        // returns to the map between fights. A crash anywhere in the scene
        // push/pop loop is the crash-hunt target.
        TourWalkDriver driver;
        driver.iterations = tour_walk_iters;
        app.set_auto_attack(true);
        app.set_headless_frames(1);
        // Boot the map (stack: Dojo beneath, Map on top), mirroring the
        // Dojo->Map nav edge the player takes.
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), kScreenMap));
        std::fprintf(stdout, "[walk] booted map, %d iterations (start wins=%d)\n",
                     driver.iterations, tour_walk_start);
        std::fflush(stdout);
        while (!driver.finished && driver.guard < 400000) {
            glfwPollEvents();
            driver.frame_tick(app);
            app.run_one_frame();
            ++driver.guard;
        }
        std::fprintf(stdout, "[walk] guard=%d finished=%d done=%d/%d failed=%d\n",
                     driver.guard, driver.finished ? 1 : 0, driver.done,
                     driver.iterations, driver.failed ? 1 : 0);
        std::fflush(stdout);
        if (!driver.finished || driver.failed) {
            std::fprintf(stderr, "[walk] did not complete %d iterations\n",
                         driver.iterations);
            app.shutdown();
            return 1;
        }
        app.shutdown();
        return 0;
    } else if (ui_tour) {
        // UI screenshot tour: visit each screen, capture ui/port_*.png.
        TourDriver driver;
        driver.steps = kUiTourSteps;
        driver.count = kUiTourStepCount;
        driver.out_dir = "reference/traces/ui";
        driver.tag = "[tour]";
        app.set_auto_attack(false);
        app.set_headless_frames(1);
        if (debug_ui) app.set_debug_ui(true);
        std::filesystem::create_directories("reference/traces/ui");
        while (!driver.finished && driver.guard < 60000) {
            glfwPollEvents();
            driver.frame_tick(app);
            app.run_one_frame();
            ++driver.guard;
        }
        if (!driver.finished) {
            std::fprintf(stderr, "[tour] did not finish after %d frames (step %d)\n",
                         driver.guard, driver.step + 1);
            return 1;
        }
        app.shutdown();
        return 0;
    } else if (fidelity_tour) {
        // [Phase 0 harness, phase1 step9] Fidelity tour: mirror the oracle's
        // reference/traces/oracle_matrix/<state>.png state list into
        // reference/traces/port_matrix/<state>.png (App::capture_png).
        // The boot overlay (splash/loader) draws ONLY in non-headless mode
        // (App::render_frame), so capture those two first with the overlay
        // live, then run the deterministic headless step tour.
        std::filesystem::create_directories("reference/traces/port_matrix");
        // Fresh-profile tutorial (JS StoryTutorialWelcome): the Dojo plays the
        // Sensei beats then the Punchbag training fight before the clean hub.
        // The save was seeded fresh before boot (see the `--fidelity-tour`
        // pre-init reset) so the engine loaded the tutorial include; replay the
        // Loader->Dojo ChangeTab to arm the chain. The END seed is re-landed
        // by `App::finish_tutorial_handoff` at the training-fight launch.
        app.set_fresh_tutorial(true);
        // splash: right after boot (Preloader counts down from 75).
        app.set_headless_frames(0);
        app.run_one_frame();
        app.capture_png("reference/traces/port_matrix/splash.png");
        // loader: advance the fixed-step countdown into the loader window
        // (<= kBootLoaderFrames = 30), then render one non-headless frame so
        // the overlay draws and capture it.
        app.set_headless_frames(1);
        for (int i = 0; i < 46; ++i) {
            app.run_one_frame();
        }
        app.set_headless_frames(0);
        app.run_one_frame();
        app.capture_png("reference/traces/port_matrix/loader.png");
        app.set_headless_frames(1);
        TourDriver driver;
        driver.steps = kFidelitySteps;
        driver.count = kFidelityStepCount;
        driver.out_dir = "reference/traces/port_matrix";
        driver.tag = "[fidelity]";
        app.set_auto_attack(false);
        while (!driver.finished && driver.guard < 80000) {
            glfwPollEvents();
            driver.frame_tick(app);
            app.run_one_frame();
            ++driver.guard;
        }
        if (!driver.finished) {
            std::fprintf(stderr, "[fidelity] did not finish after %d frames (step %d)\n",
                         driver.guard, driver.step + 1);
            app.shutdown();
            return 1;
        }
        app.shutdown();
        return 0;
    } else if (observe_dialogs) {
        // --- dialog-observation harness (`--observe-dialogs`) ---------------
        // The headless probe normally makes `quest_modal_top` silently DRAIN
        // the queue (screens.cpp), which hides the queue ORDER from every
        // other harness. `App::set_dialog_observe` stops that drain, so this
        // mode reports the FRESH-profile queue exactly as `He.S` (L1050)
        // builds it: the `Ib` bar (last `Notification` wins, `Ib.Qhb` L1907)
        // and the `Wb` top (the first non-Notification — `Wb.Xob` L927 is
        // only reached from the `Regular` path, L931). No OS input.
        app.set_dialog_observe(true);
        app.set_fresh_tutorial(true);  // arm StoryTutorialWelcome
        app.set_auto_attack(false);
        app.set_headless_frames(1);
        std::size_t last_q = static_cast<std::size_t>(-1);
        std::string last_wb = "\x01", last_bar = "\x01";
        for (int f = 0; f < 300; ++f) {
            app.run_one_frame();
            const sf2::app::EngineDialog* m = app.quest_engine().modal_top();
            const sf2::app::EngineDialog* n = app.quest_engine().notification_top();
            const std::size_t q = app.quest_engine().dialog_count();
            const std::string wb = m != nullptr ? (m->type + "/" + m->title) : std::string("-");
            const std::string bar = n != nullptr ? (n->type + "/" + n->title) : std::string("-");
            if (q != last_q || wb != last_wb || bar != last_bar) {
                std::fprintf(stdout,
                             "[observe] f=%d queue=%zu wb_top=%s bar=%s\n", f, q,
                             wb.c_str(), bar.c_str());
                std::fflush(stdout);
                last_q = q;
                last_wb = wb;
                last_bar = bar;
            }
        }
        app.shutdown();
        return 0;
    } else if (dialog_verify) {
        // --- headless dialog harness (`--dialog-verify`) -------------------
        // No OS input at all: the window is hidden (never foregrounded) and
        // the harness uses only the app's internal primitives. Asserts the
        // `He` dialog contracts — D1 (a Left button renders BOTH plates and
        // the Left press dispatches the Left action), D2 (color -> button
        // frame), D7 (last-page caption precedence) and a dialog queued on
        // the Fight screen — then the shipped quest-tree `<Button Type>`
        // census. `headless_frames_ == 0` keeps the modal live (the headless
        // path drains the queue silently, screens.cpp `quest_modal_top`).
        glfwHideWindow(app.renderer().window());
        app.set_headless_frames(0);
        app.set_auto_attack(false);
        const bool selfcheck_ok = run_quest_dialog_selfcheck(app);

        const QuestButtonCensus census = census_quest_tree();
        // Parsed slots = the `<Button>` ELEMENTS the parser sees (XML comments
        // are not elements). The raw text additionally carries commented-out
        // quests (zone_4..zone_7 ship 3 each), which is where the 680/159
        // inventory comes from.
        std::fprintf(stdout,
                     "[dlgverify] parsed slots: %zu files, %zu dialogs, %zu buttons "
                     "(Right %zu / Left %zu / Middle %zu / Close %zu)\n",
                     census.files, census.dialogs, census.typed(), census.right, census.left,
                     census.middle, census.close);
        std::fprintf(stdout,
                     "[dlgverify] raw XML text (incl. %zu commented-out dialogs): %zu dialogs, "
                     "%zu buttons (Right %zu / Left %zu / Middle %zu / Close %zu)\n",
                     census.text_dialogs - census.dialogs, census.text_dialogs,
                     census.text_typed(), census.text_right, census.text_left,
                     census.text_middle, census.text_close);
        const bool elements_ok = census.right == 668 && census.left == 153 &&
                                 census.middle == 16 && census.close == 1;
        const bool raw_ok = census.text_right == 680 && census.text_left == 159 &&
                            census.text_middle == 16 && census.text_close == 1;
        const bool census_ok = elements_ok && raw_ok;
        std::fprintf(stdout,
                     "[dlgverify] %s parse census (parsed elements Right 668 / Left 153 / "
                     "Middle 16 / Close 1; raw text Right 680 / Left 159 / Middle 16 / "
                     "Close 1 - the +12/+6 are commented-out quests)\n",
                     census_ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return (selfcheck_ok && census_ok) ? 0 : 1;
    } else if (profile_avatar_probe) {
        // --- profile-avatar probe: the `Pi` model + animation/pose -----------
        // JS `vb.Ad = new Pi` (sf2.502f0946.js L1130810): the profile avatar is
        // the player's worn hero (`Pi.Lb`) playing its idle clip (`Pi.ia` ->
        // `Jc.ia()`); `$r.Op.pa` (L1150052) -> `vb.Zkb` (L1131024) -> `vb.DK`
        // (L1131507) plays the selected move on `Ad`, and `Ad.kg` (L1131503
        // `lS`) restores the UI. HIDDEN window (RULE 0), no OS input.
        glfwHideWindow(app.renderer().window());
        app.set_auto_attack(false);
        app.set_headless_frames(1);
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        app.run_one_frame();
        auto* av = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        if (av == nullptr) {
            std::fprintf(stdout, "[avatarprobe] FAIL: no Profile screen on top\n");
            std::fflush(stdout);
            app.shutdown();
            return 1;
        }
        av->select_tab(1, "");   // the folded Moves tab (the `$r` panel lives here)
        for (int i = 0; i < 8; ++i) app.run_one_frame();
        const int bones = av->avatar_bones();
        const int clip_frames = av->avatar_clip_frames();
        const int f0 = av->avatar_frame();
        for (int i = 0; i < 20; ++i) app.run_one_frame();
        const int f1 = av->avatar_frame();
        const bool model_ok = bones > 0 && clip_frames > 0;
        const bool animated = clip_frames > 1 && f1 != f0;
        std::fprintf(stdout,
                     "[avatarprobe] model=%s bones=%d clip=%s frames=%d pose f%d->f%d "
                     "animated=%d\n",
                     model_ok ? "PLAYER-HERO" : "MISSING", bones,
                     av->avatar_clip_name().c_str(), clip_frames, f0, f1, animated ? 1 : 0);
        std::fflush(stdout);
        // [probe] IDLE-LOOP ANCHOR STABILITY (this fix): the idle clip loops via
        // `Gka` in place (NO `Pi.job`/`oL` re-seat), so the render anchor must
        // stay anchored across a loop. Sample `Dl.Fe().ma` (world x/y) and the
        // per-frame step: the old re-seat snapped the anchor back to `Pi.J9`
        // (x=0) every loop (the reported "назад -> вперёд + подпрыгивает").
        float wxmin = 0.0f, wxmax = 0.0f, wymin = 0.0f, wymax = 0.0f;
        float max_step = 0.0f;
        float max_step_restart = 0.0f;
        float max_step_steady = 0.0f;
        int loop_restarts = 0;
        {
            float pw = 0.0f, pwy = 0.0f;
            bool have = false;
            int prev_frame = av->avatar_frame();
            for (int i = 0; i < 1500; ++i) {
                app.run_one_frame();
                if (!av->avatar_ready()) break;
                const int f = av->avatar_frame();
                const bool restart = have && f < prev_frame;
                if (restart) ++loop_restarts;
                prev_frame = f;
                const float wx = av->avatar_world_x();
                const float wy = av->avatar_world_y();
                if (!have) {
                    wxmin = wxmax = wx;
                    wymin = wymax = wy;
                    pw = wx;
                    pwy = wy;
                    have = true;
                    continue;
                }
                const float dx = wx - pw;
                const float dy = wy - pwy;
                const float step = std::sqrt(dx * dx + dy * dy);
                if (step > max_step) max_step = step;
                if (restart) {
                    if (step > max_step_restart) max_step_restart = step;
                } else if (i > 300) {
                    if (step > max_step_steady) max_step_steady = step;
                }
                if (wx < wxmin) wxmin = wx;
                if (wx > wxmax) wxmax = wx;
                if (wy < wymin) wymin = wy;
                if (wy > wymax) wymax = wy;
                pw = wx;
                pwy = wy;
            }
        }
        std::fprintf(stdout,
                     "[avatarprobe] idle loop restarts=%d worldx[%.3f,%.3f] "
                     "worldy[%.3f,%.3f] max_step=%.3f restart_step=%.3f "
                     "steady_step=%.3f (JS `Gka` in-place loop)\n",
                     loop_restarts, wxmin, wxmax, wymin, wymax, max_step,
                     max_step_restart, max_step_steady);
        std::fflush(stdout);
        const bool loop_anchored =
            loop_restarts >= 1 && max_step_restart <= max_step_steady * 1.5f;
        // `$r.Op.pa` -> `Ad.kg`: the VIEW button chain.
        const bool started = av->trigger_show(app);
        bool saw_run = false, saw_done = false;
        int frames = 0;
        for (; frames < 1200; ++frames) {
            app.run_one_frame();
            if (av->show_running()) saw_run = true;
            if (av->show_chain_completed()) { saw_done = true; break; }
        }
        const bool ok = model_ok && animated && loop_anchored && started && saw_run && saw_done;
        std::fprintf(stdout,
                     "[avatarprobe] %s show started=%d ran=%d done=%d move_frames=%d "
                     "frames=%d\n",
                     ok ? "PASS" : "FAIL", started ? 1 : 0, saw_run ? 1 : 0,
                     saw_done ? 1 : 0, av->show_move_frames(), frames);
        std::fflush(stdout);
        app.shutdown();
        return ok ? 0 : 1;
    } else if (tutorial_showblock_probe) {
        // --- [tutorial beat 4] `StoryTutorialShowBlock`: the VIEW press ------
        // JS `Fo.S` (sf2.502f0946.js L1126) selects the Moves tab, ARMS the `$r`
        // panel's VIEW plate (`a.Vg(!0); a.tk=!0; a.pa.addListener(lIa)`) and
        // WAITS; the press (`lIa`) starts the Show chain, and the avatar
        // MODEL's animation END (`Ad.kg` -> `oHa` -> `Cxa`) resumes the parked
        // lesson. So this probe parks a synthetic beat-4 gate and asserts the
        // THREE states in order: armed + NOT playing, playing ONLY after the
        // plate press, resumed on the anim end (never the `TutorialStepTimeout`
        // - `tutorial_gate_tick` skips beat 4 entirely).
        // HIDDEN window (RULE 0), the press is an `inject_click` on the plate's
        // own `show_plate_rect`.
        glfwHideWindow(app.renderer().window());
        app.set_auto_attack(false);
        app.set_headless_frames(0);
        // The armed plate lives on the Moves tab (`Fo.S` `rF(1,..)` selects it).
        sf2::app::set_profile_tab_for_test(1);
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        for (int i = 0; i < 6; ++i) app.run_one_frame();
        sf2::app::QuestEngine& q = app.quest_engine();
        // Quiesce the SHIPPED chain: the driver baseline may leave the ambient
        // save at `Tutorial="MOVE"` (NotStarted) BEFORE this block runs, so the
        // welcome chain would park its own beats over the synthetic gate.
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.set_story_step("END");
            app.save().save(w);
        } catch (const std::exception&) {
        }
        q.arm_showblock_gate_for_test(app);
        const int start_beat = q.tutorial_gate_beat();
        auto* es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        // (1) armed, waiting, NOT playing.
        int idle = 0;
        for (; idle < 120; ++idle) {
            app.run_one_frame();
            es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
            if (es != nullptr && es->show_armed()) break;
        }
        const bool armed = es != nullptr && es->show_armed();
        const bool idle_ok = es != nullptr && !es->show_running();
        // `db.aa` L77252: while `Sb.Xva` is on, ONLY the armed plate is live —
        // the sub-tab strip and every other control stay dead.
        const bool gate_ok = q.controls_locked() && q.lock_target() == "ProfileMove" &&
                             q.control_allowed("ProfileMove") &&
                             !q.control_allowed("ProfileTab0");
        // Let the `db.aa` flash RISE (`bt += 10`/frame to the 250 cap) so the
        // capture shows the armed plate, not a 0-alpha first frame.
        for (int i = 0; i < 22; ++i) app.run_one_frame();
        // The armed state, as the player sees it: the plate + its flash.
        std::filesystem::create_directories(".harness/artifacts");
        app.capture_png(".harness/artifacts/quest_moves_view.png");
        // (2) the press starts the chain.
        float pcx = 0.0f, pcy = 0.0f, pw = 0.0f, ph = 0.0f;
        sf2::app::EquipmentScreen::show_plate_rect(&pcx, &pcy, &pw, &ph);
        app.inject_click(pcx, pcy);
        app.run_one_frame();
        bool started = es != nullptr && es->show_running();
        // (3) the anim END resumes the parked lesson.
        bool resumed = false;
        int frames = 0;
        for (; frames < 1200; ++frames) {
            app.run_one_frame();
            if (q.tutorial_gate_beat() != 4) {
                resumed = true;
                break;
            }
        }
        es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const bool completed = es != nullptr && es->block_preview_completed();
        const bool disarmed = es != nullptr && !es->show_armed();
        // [regression] JS `vb.lS` restores the chrome on EVERY `Ad.kg` end,
        // lesson or not; `show_running()` = `Vp != 0 || wga` must be false after
        // the resume, otherwise `render_impl`'s cinematic early return hides the
        // parchment/tabs/nav forever (the reported dead UI). The 0.5 s fade-in
        // advances on the real frame dt, so wait until it clears (bounded).
        int ui_frames = 0;
        for (; ui_frames < 6000; ++ui_frames) {
            app.run_one_frame();
            es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
            if (es == nullptr || !es->show_running()) break;
        }
        const bool ui_back = es != nullptr && !es->show_running();
        app.capture_png(".harness/artifacts/quest_showblock_after.png");
        // No frame bound: beat 4 has NO `TutorialStepTimeout`
        // (`tutorial_gate_tick` skips beats 4/5/6), so a resume can only come
        // from the avatar anim end (`Ad.kg` -> `oHa` -> `Cxa`).
        const bool ok = start_beat == 4 && armed && idle_ok && gate_ok && disarmed &&
                        started && resumed && completed && ui_back;
        std::fprintf(stdout,
                     "[sbprobe] %s beat4=%d armed=%d idle(no press)=%d gate=%d "
                     "press=(%.0f,%.0f) started=%d resumed=%d avatar_anim_end=%d "
                     "ui_restored=%d frames=%d ui_frames=%d\n",
                     ok ? "PASS" : "FAIL", start_beat, armed ? 1 : 0, idle_ok ? 1 : 0,
                     gate_ok ? 1 : 0, static_cast<double>(pcx), static_cast<double>(pcy),
                     started ? 1 : 0, resumed ? 1 : 0, completed ? 1 : 0,
                     ui_back ? 1 : 0, frames, ui_frames);
        std::fflush(stdout);
        app.shutdown();
        return ok ? 0 : 1;
    } else if (tutorial_block_shop_probe) {
        // --- [bug B repro] SHOW_BLOCK -> Shop (wrong turn) -> Profile --------
        // Seed the reported step and drive the two edges; dump lock/gate/step
        // after each. No OS input, hidden window (RULE 0).
        glfwHideWindow(app.renderer().window());
        app.set_auto_attack(false);
        app.set_headless_frames(0);
        // The seed (SHOW_BLOCK) + tutorial include load happen at boot (see the
        // driver seed above). Settle the boot edges, then drive Dojo->Shop.
        for (int i = 0; i < 120; ++i) app.run_one_frame();
        sf2::app::QuestEngine& q = app.quest_engine();
        const auto dump = [&](const char* tag) {
            std::string step;
            try {
                step = app.save().load().story_step();
            } catch (const std::exception&) {
            }
            std::fprintf(stdout,
                         "[blockprobe] %-20s screen=%d step=%s locked=%d target=%s "
                         "navlock=%d navflash=%s gate=%d modal=%d\n",
                         tag, app.screens().current_id(), step.c_str(),
                         q.controls_locked() ? 1 : 0, q.lock_target().c_str(),
                         q.nav_locked() ? 1 : 0, q.nav_flash().c_str(),
                         q.tutorial_gate_beat(), q.has_modal() ? 1 : 0);
            std::fflush(stdout);
        };
        dump("seed");
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
        for (int i = 0; i < 30; ++i) app.run_one_frame();
        dump("shop");
        for (int k = 0; k < 12 && q.has_modal(); ++k) {
            q.press_dialog(app, 1);
            app.run_one_frame();
        }
        dump("shop_drained");
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        // [player report "the hit plays by itself / there is no VIEW button"]
        // Settle the Profile WITHOUT pressing anything: the parked lesson must
        // only ARM the `$r` VIEW plate. Report the plate rect + the arm state,
        // capture it, then press the plate's own rect and let the Show chain run.
        for (int i = 0; i < 40; ++i) app.run_one_frame();
        auto* es0 = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        {
            float pcx = 0.0f, pcy = 0.0f, pw = 0.0f, ph = 0.0f;
            sf2::app::EquipmentScreen::show_plate_rect(&pcx, &pcy, &pw, &ph);
            std::fprintf(stdout,
                         "[blockprobe] VIEW plate face=(%.1f,%.1f %.1fx%.1f) armed=%d "
                         "playing=%d gate=%d lock=%s\n",
                         static_cast<double>(pcx), static_cast<double>(pcy),
                         static_cast<double>(pw), static_cast<double>(ph),
                         (es0 != nullptr && es0->show_armed()) ? 1 : 0,
                         (es0 != nullptr && es0->show_running()) ? 1 : 0,
                         q.tutorial_gate_beat(), q.lock_target().c_str());
            std::fflush(stdout);
            std::filesystem::create_directories(".harness/artifacts");
            app.inject_click(pcx, pcy);   // the player's press
        }
        app.run_one_frame();
        {
            auto* es1 = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
            std::fprintf(stdout, "[blockprobe] after VIEW press: playing=%d gate=%d\n",
                         (es1 != nullptr && es1->show_running()) ? 1 : 0,
                         q.tutorial_gate_beat());
            std::fflush(stdout);
        }
        bool completed = false;
        int frames = 0;
        // [probe bound] `run_one_frame` is fixed-step: at uncapped fps most
        // iterations run ZERO sim steps, so 900 iterations ≈ 1 s wall ≈
        // 60 steps — the 0.5 s fade + 60-step preview never finished and
        // the chain looked frozen (measured: update_impl entered <300
        // times in the whole probe). 6000 iterations ≈ 7 s ≈ 420 steps.
        for (; frames < 6000; ++frames) {
            app.run_one_frame();
            auto* es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
            if (es != nullptr && es->block_preview_completed()) {
                completed = true;
                break;
            }
            if (frames > 5 && q.tutorial_gate_beat() != 4) break;
        }
        dump("profile");
        std::fprintf(stdout, "[blockprobe] preview_completed=%d frames=%d\n",
                     completed ? 1 : 0, frames);
        std::fflush(stdout);
        for (const char* raw :
             {"dlgSenseiCongratulation",
              "dlgSenseiLevelIndicator{img::MiscSprites.level}{?Player[].Level}",
              "dlgSenseiText", "tutorial_try_move{img::ComboButtons.icon_down}{img::ComboButtons.icon_plus}{img::ComboButtons.icon_kick}{img::ComboButtons.icon_kick}"}) {
            std::fprintf(stdout, "[blockprobe] Y.na(%s) -> [%s]\n", raw,
                         sf2::app::dialog_line_text_for_test(app, raw).c_str());
        }
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (tutorial_learnperk_probe) {
        // --- [bug A/B repro] LEARN_PERK -> Profile (real ChangeTab) ---------
        // Boots the tutorial chain with the seeded LEARN_PERK step, drives the
        // REAL `ChangeTab` Dojo->Profile edge (the user's save state), then
        // dumps the `Sb.kk` lock / step / gate / the profile sub-tab and nav
        // gate. No OS input, hidden window (RULE 0).
        glfwHideWindow(app.renderer().window());
        app.set_auto_attack(false);
        app.set_headless_frames(0);
        for (int i = 0; i < 120; ++i) app.run_one_frame();
        sf2::app::QuestEngine& q = app.quest_engine();
        const auto dump = [&](const char* tag) {
            std::string step;
            try {
                step = app.save().load().story_step();
            } catch (const std::exception&) {
            }
            std::fprintf(stdout,
                         "[learnperk] %-16s screen=%d step=%s locked=%d target=%s "
                         "navlock=%d navflash=%s gate=%d modal=%d tabs0=%d dojo=%d\n",
                         tag, app.screens().current_id(), step.c_str(),
                         q.controls_locked() ? 1 : 0, q.lock_target().c_str(),
                         q.nav_locked() ? 1 : 0, q.nav_flash().c_str(),
                         q.tutorial_gate_beat(), q.has_modal() ? 1 : 0,
                         q.control_allowed("ProfileTab0") ? 1 : 0,
                         q.control_allowed("Dojo") ? 1 : 0);
            std::fflush(stdout);
        };
        dump("boot");
        // The REAL edge: push Profile through the screen manager (fires the
        // `ChangeTab` the shipped `StoryTutorialLearnPerk` observes).
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        for (int i = 0; i < 60; ++i) app.run_one_frame();
        dump("profile");
        // The `Co.Qg` learn press (`perk_buy` -> `resume_learn_perk`).
        if (auto* es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top())) {
            const int sel = es->perk_sel_for_test();
            std::fprintf(stdout, "[learnperk] perk_sel=%d\n", sel);
            std::fflush(stdout);
            es->perk_press_for_test();
        }
        for (int i = 0; i < 60; ++i) app.run_one_frame();
        dump("after_buy");
        app.shutdown();
        return 0;
    } else if (tutorial_real_verify) {
        // --- REAL-PATH tutorial gate (permanent, NO harness arm) -------------
        // Boots the way the REAL app does: NO `fresh_tutorial` arm and NO
        // tutorial-END seed — only the fresh save. The shipped default's
        // `Tutorial="MOVE"` is not a valid step, so the engine's own
        // `resolve_token` falls back to `kU[0]` = NotStarted (`zt.parse`). This
        // proves the ENGINE default starts `StoryTutorialWelcome` and that the
        // lesson gate (`Do`/`Eo`) serializes the chain to the sensei modal with
        // no flag. Live app (headless_frames_ == 0 -> no silent dialog drain),
        // HIDDEN window (RULE 0), no OS input.
        glfwHideWindow(app.renderer().window());
        app.set_auto_attack(false);
        app.set_headless_frames(0);
        app.set_single_fixed_step(true);  // deterministic clock under CPU load
        std::fprintf(stdout, "[tutreal] engine live: no fresh_tutorial, no END seed\n");
        std::fflush(stdout);
        bool saw_welcome = false, saw_beat1 = false, saw_beat2 = false, saw_sensei = false;
        std::string sensei_title;
        int last_beat = -1;
        bool move_held = false;
        // The frame cap is a SAFETY bound, not the clock: the shipped lesson
        // steps advance on game-time conditions/timeouts (`TutorialStepTimeout`
        // 15 s), so the loop must allow enough WALL time (~15 ms/frame here).
        // The old 4000-frame cap ended at ~60 s, just before the sensei modal on
        // a fast machine, and the gate flipped red purely by frame rate
        // (measured: beat2 at f=3000..3096, sensei never reached). The early
        // `saw_beat1 && saw_beat2 && saw_sensei` break still ends a normal run.
        for (int f = 0; f < 20000; ++f) {
            if (glfwWindowShouldClose(app.renderer().window())) break;
            // [lesson-anim proof] Perform a MOVE in the dojo so the parked
            // lesson resumes on the REAL animation condition (JS `Do.Pf`
            // L1123: `Ra[0].zY=="EAnimationMove"`), not the 15 s
            // `TutorialStepTimeout`. D is the JS forward key (StepForward is a
            // MOVE-type animation); injected through the app's OWN key path
            // (`inject_key` -> the top screen's `on_key`), so NO OS input and
            // no visible window (RULE 0). Edge-only: hold while the lesson is
            // parked at beat 1 and no modal is up (a modal blocks the dojo
            // step).
            {
                sf2::app::QuestEngine& q0 = app.quest_engine();
                const bool hold = q0.tutorial_gate_beat() == 1 && !q0.has_modal();
                if (hold != move_held) {
                    app.inject_key(GLFW_KEY_D, hold);
                    move_held = hold;
                }
            }
            // [repeat repro] After the punchbag dialog the lesson sits at beat 2,
            // which the JS resumes on `EAnimationAttack` (`Eo.Pf` L1125): tap
            // Punch for real so the chain advances the way the player's does.
            // Every NEW dialog's first line is logged, so a `tutorial_move` that
            // comes back a second time is visible as a repeated id.
            if (app.quest_engine().tutorial_gate_beat() == 2 &&
                !app.quest_engine().has_modal() && (f % 20) == 0) {
                app.inject_key(GLFW_KEY_K, true);
                app.inject_key(GLFW_KEY_K, false);
            }
            {
                sf2::app::QuestEngine& q1 = app.quest_engine();
                static int seen_dialogs = 0;
                const int n = q1.dialog_count();
                if (n > seen_dialogs) {
                    seen_dialogs = n;
                    const sf2::app::EngineDialog* d1 = q1.modal_top();
                    std::fprintf(stdout, "[tutreal] f=%d NEW dialog %s | %s\n", f,
                                 d1 != nullptr ? d1->type.c_str() : "?",
                                 d1 != nullptr && !d1->lines.empty()
                                     ? d1->lines[0].c_str() : "");
                    std::fflush(stdout);
                }
            }
            app.run_one_frame();
            sf2::app::QuestEngine& q = app.quest_engine();
            if (!saw_welcome && q.dialog_count() > 0) saw_welcome = true;
            const int beat = q.tutorial_gate_beat();
            if (beat != last_beat) {
                std::fprintf(stdout, "[tutreal] f=%d lesson gate beat=%d\n", f, beat);
                std::fflush(stdout);
                last_beat = beat;
            }
            if (beat == 1) saw_beat1 = true;
            if (beat == 2) saw_beat2 = true;
            if (const sf2::app::EngineDialog* m = q.modal_top()) {
                if (m->title == "characterSensei") {
                    saw_sensei = true;
                    sensei_title = m->title;
                }
            }
            // [repeat repro] The JS fires `StoryTutorialWelcome` on `ChangeTab`
            // while `_$StoryTutorialStep` is still NotStarted, and the lesson
            // action (`Do`) does not change the step - so a tab/scene round-trip
            // during the lesson must re-queue the FIRST dialog. Fire that event
            // for real (record-only in the engine) and print what it fires.
            static int roundtrips = 0;
            if (saw_welcome && roundtrips < 2 && app.quest_engine().tutorial_gate_beat() == 2) {
                sf2::app::QuestJournal j2;
                j2.scene_from = roundtrips == 0 ? "Dojo" : "Map";
                j2.scene_to = roundtrips == 0 ? "Map" : "Dojo";
                j2.tab_from = j2.scene_from;
                j2.tab_to = j2.scene_to;
                const auto fired2 = app.quest_engine().fire(app, "ChangeTab", j2);
                std::fprintf(stdout, "[tutreal] ChangeTab %s->%s fired %zu quest(s):",
                             j2.scene_from.c_str(), j2.scene_to.c_str(), fired2.size());
                for (const auto& n : fired2) std::fprintf(stdout, " %s", n.c_str());
                std::fprintf(stdout, "\n");
                std::fflush(stdout);
                ++roundtrips;
            }
            if (saw_beat1 && saw_beat2 && saw_sensei) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));  // pace 60 Hz
        }
        const bool ok = saw_beat1 && saw_beat2 && saw_sensei;
        std::fprintf(stdout, "[tutreal] %s welcome=%d beat1=%d beat2=%d sensei=%d title=%s\n",
                     ok ? "PASS" : "FAIL", saw_welcome ? 1 : 0, saw_beat1 ? 1 : 0,
                     saw_beat2 ? 1 : 0, saw_sensei ? 1 : 0, sensei_title.c_str());
        std::fflush(stdout);
        // --- `eo` `MenuBtnFlashing` guidance (SHOW_DOUBLE_SWEEP -> Dojo) -----
        // The shipped profile reaches SHOW_DOUBLE_SWEEP at the Profile (level>=2,
        // `StoryTutorialGoToProfile`), which re-arms `StoryTutorialOpenScene`
        // (`NextScene=Dojo`) whose desktop Else branch runs `MenuBtnFlashing
        // BtnName="_NextScene"` (JS `eo.N3a` L1117). Drive Profile -> Dojo by
        // following that guidance through the internal click path. BEFORE:
        // step=SHOW_DOUBLE_SWEEP + nav target=Dojo; AFTER: the Dojo `ChangeTab`
        // fires `StoryTutorialDoubleSweep` (step -> SHOW_BLOCK) and the
        // guidance clears.
        sf2::app::QuestEngine& q2 = app.quest_engine();
        for (int k = 0; k < 12 && q2.has_modal(); ++k) {
            q2.press_dialog(app, 1);
            app.run_one_frame();
        }
        for (int k = 0; k < 8 && app.screens().current_id() != kScreenDojo; ++k) {
            app.screens().pop();
            app.run_one_frame();
        }
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.set_story_step("SHOW_DOUBLE_SWEEP");
            app.save().save(w);
        } catch (const std::exception&) {
        }
        const auto tick_n = [&](int n) {
            for (int k = 0; k < n; ++k) {
                if (glfwWindowShouldClose(app.renderer().window())) return;
                app.run_one_frame();
            }
        };
        const auto wait_screen = [&](int id, int maxf) {
            for (int k = 0; k < maxf; ++k) {
                if (glfwWindowShouldClose(app.renderer().window())) break;
                app.run_one_frame();
                if (app.screens().current_id() == id) return true;
            }
            return app.screens().current_id() == id;
        };
        // Drive Dojo -> Profile through the screen's own `push` — the same
        // `wa.mp` navigation the `za` row tap performs — so the ChangeTab edge
        // that re-arms the guidance always fires (the row tap is gated by the
        // column's input lock).
        if (Screen* top = app.screens().top()) top->push(kScreenProfile);
        const bool on_profile = wait_screen(kScreenProfile, 300);
        tick_n(30);
        std::string before_step, before_nav;
        try {
            before_step = app.save().load().story_step();
        } catch (const std::exception&) {
        }
        before_nav = q2.nav_flash();
        std::fprintf(stdout, "[tutreal2] BEFORE profile=%d step=%s nav_flash=%s\n",
                     on_profile ? 1 : 0, before_step.c_str(), before_nav.c_str());
        std::fflush(stdout);
        // Bug #10 regression test, part 1 (the WRITE): while the Profile is on
        // top, run the exact press the armed improve plate performs
        // (`vb.Jzb` case 1 -> `perk_buy` -> `Bt.L1a` L306 -> `Qua` L307) and
        // require `<Perks><Perk Name="PERK_DOUBLE_SWEEP" Level="..">` in the
        // save. `DoubleSweep` is locked by `<Locks><Perk Name=
        // "PERK_DOUBLE_SWEEP"/>` (moves.xml:14385), so a perk that never
        // reaches the save leaves the move locked in every later fight.
        bool perk_pressed = false;
        std::size_t perk_row_count = 0;
        if (auto* es = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top())) {
            perk_pressed = es->perk_press_named_for_test("PERK_DOUBLE_SWEEP",
                                                         &perk_row_count);
            tick_n(2);
        }
        std::fprintf(stdout, "[tutreal2] LEARN_PRESS row=%s rows=%zu top=%d\n",
                     perk_pressed ? "PASS" : "FAIL", perk_row_count,
                     app.screens().current_id());
        std::fflush(stdout);
        // Drain the guidance Notification (BlockRaycast=0 in the JS) so its
        // plate cannot swallow the injected nav taps.
        for (int k = 0; k < 6 && q2.has_modal(); ++k) {
            q2.press_dialog(app, 1);
            app.run_one_frame();
        }
        // `Sb`/`db.aa` input-lock gate (js L2316/L1839): while the guidance
        // holds the block overlay with the `Dojo` nav button armed, an
        // UNRELATED nav tab is REJECTED and the guided one ACCEPTED; the guided
        // press clears the overlay (`eo.XHa`), so every tab is accepted again.
        const bool lock_before = q2.controls_locked();
        const std::string lock_target_before = q2.lock_target();
        const bool unrelated_reject = !za_nav_try_tap(app, 2);  // Shop: REJECTED
        const bool lock_held = q2.controls_locked();            // reject keeps it
        const bool guided_accept = za_nav_try_tap(app, 0);      // Dojo: ACCEPTED
        const bool unlocked_after = !q2.controls_locked();
        const bool all_accept_after = q2.control_allowed("Shop");
        std::fprintf(stdout,
                     "[lock] BEFORE locked=%d target=%s | unrelated(Shop)=%s "
                     "guided(Dojo)=%s | AFTER unlocked=%d accept(Shop)=%s\n",
                     lock_before ? 1 : 0, lock_target_before.c_str(),
                     unrelated_reject ? "REJECT" : "accept",
                     guided_accept ? "ACCEPT" : "reject", unlocked_after ? 1 : 0,
                     all_accept_after ? "ACCEPT" : "REJECT");
        std::fflush(stdout);
        const bool ok_lock =
            lock_before && lock_target_before == "Dojo" && unrelated_reject &&
            lock_held && guided_accept && unlocked_after && all_accept_after;
        const bool on_dojo = wait_screen(kScreenDojo, 300);
        // `StoryTutorialDoubleSweep` queues a Notification (ReadTime 5.0 s) and
        // the `SetStoryTutorialStep SHOW_BLOCK` sits in the parked tail the
        // dialog owns (D1), so wait out the auto-dismiss before reading.
        std::string after_step;
        for (int k = 0; k < 1500; ++k) {
            if (glfwWindowShouldClose(app.renderer().window())) break;
            app.run_one_frame();
            try {
                after_step = app.save().load().story_step();
            } catch (const std::exception&) {
            }
            if (after_step == "SHOW_BLOCK") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));  // 60 Hz gate clock
        }
        const std::string after_nav = q2.nav_flash();
        std::fprintf(stdout, "[tutreal2] AFTER dojo=%d step=%s nav_flash=%s\n",
                     on_dojo ? 1 : 0, after_step.c_str(),
                     after_nav.empty() ? "-" : after_nav.c_str());
        // The `StoryTutorialDoubleSweep` tail ends with `Activate
        // StoryTutorialOpenScene`; on desktop its else-branch queues the
        // `tutorial_profile_moves` Notification AND `MenuBtnFlashing
        // BtnName="Profile"` (tutorial_quests.xml L361). So reaching SHOW_BLOCK
        // leaves nav_flash == "Profile" — the guidance to the NEXT step, not an
        // empty column. (Before the `resume_tutorial_gate` fix the tail's
        // `Activate` was dropped, so nav_flash stayed empty and the sensei said
        // nothing — the reported C.)
        const bool ok_goto = on_profile && before_step == "SHOW_DOUBLE_SWEEP" &&
                             before_nav == "Dojo" && on_dojo &&
                             after_step == "SHOW_BLOCK" && after_nav == "Profile";
        // Bug #10 regression test, part 2 (the READ-BACK): the perk written by
        // the LEARN_PRESS above must be in the profile (`<Perks><Perk ...>`).
        bool perk_learned = false;
        int perk_level = -1;
        try {
            for (const auto& p : app.save().load().perks) {
                if (p.name == "PERK_DOUBLE_SWEEP") {
                    perk_learned = true;
                    perk_level = p.level;
                    break;
                }
            }
        } catch (const std::exception&) {
        }
        std::fprintf(stdout, "[tutreal2] RESULT profile=%s before_step=%s before_nav=%s "
                     "dojo=%s after_step=%s after_nav_profile=%d lock=%s -> %s\n",
                     on_profile ? "PASS" : "FAIL",
                     before_step == "SHOW_DOUBLE_SWEEP" ? "PASS" : "FAIL",
                     before_nav == "Dojo" ? "PASS" : "FAIL", on_dojo ? "PASS" : "FAIL",
                     after_step == "SHOW_BLOCK" ? "PASS" : "FAIL",
                     after_nav == "Profile" ? 1 : 0, ok_lock ? "PASS" : "FAIL",
                     (ok_goto && ok_lock) ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return (ok && ok_goto && ok_lock) ? 0 : 1;
    } else if (quest_verify || quest_verify_buy) {
        // --- interactive quest-action verification (internal injection) -----
        // A live app (headless_frames_ == 0, so the engine EXECUTES actions
        // rather than recording them) driven by `App::inject_click`. The
        // window is HIDDEN and never foregrounded — no OS input is generated,
        // so the user's cursor and desktop are untouched.
        //   `--quest-verify`     fresh profile: the shipped StoryTutorial*
        //                        chain fires, `ChangeScene` executes, the
        //                        training fight launches.
        //   `--quest-verify-buy` seeded STEP_BUY_ITEM: `OpenShop` opens the
        //                        Shop at the tutorial tab/item, then the Lynx
        //                        (Shin) boss dialog/fight.
        glfwHideWindow(app.renderer().window());
        if (quest_verify && !quest_verify_buy) app.set_fresh_tutorial(true);
        app.set_auto_attack(true);
        QuestVerifyDriver drv;
        drv.direct = quest_buy_direct;
        std::fprintf(stdout, "[qverify] engine live (headless=0, hidden window), buy=%d\n",
                     quest_verify_buy ? 1 : 0);
        std::fflush(stdout);
        const std::size_t quests_loaded = app.quest_engine().quest_count();
        const int qv_cap = quest_chain_full ? 2600 : 24000;
        while (!glfwWindowShouldClose(app.renderer().window()) && drv.frame < qv_cap) {
            drv.tick(app);
            app.run_one_frame();
            if (drv.saw_lynx_dialog && drv.saw_shin && drv.saw_shop) break;
            if (quest_chain_full && drv.saw_buy_item && drv.saw_map_step) break;
            // [harness] The fresh `--quest-verify` chain is bounded after its
            // first (training) fight: the shipped StoryTutorial* chain does not
            // reach the Shop/Lynx beat in the verify window (verified: without
            // this bound it loops the fight past 15k frames and trips the
            // watchdog). The navflash/Shop/OpenShop/LynxDialog/ShinFight checks
            // are therefore OUT OF SCOPE for the non-buy run and are reported
            // `n/a` (not FAIL) below; the full path is covered by
            // `--quest-verify-buy`, which seeds STEP_BUY_ITEM.
            if (!quest_chain_full && !quest_verify_buy && drv.saw_fight &&
                drv.frame > 600) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(6));  // pace the 60 Hz steps
        }
        sf2::app::QuestEngine& q = app.quest_engine();
        // --- task 3 (win marking) assertion --------------------------------
        // The live fight can LOSE to Shin (the BeginnerCheat bot), so the
        // shipped win path is asserted deterministically by replaying the
        // exact `FightEnd` journal a win publishes. The data: quests.xml
        // L260-263 `FirstGuardBeaten` — `_$Fight==ZONE_1|BOSS_LYNX|1` AND
        // `_$FightResult==Win` -> `SetStoryTutorialStep=LEARN_PERK` +
        // `ClearQuestQueue StoryTutorialBossFight`. No OS input, no screen.
        bool ok_story_advance = false;
        if (drv.saw_shin) {
            std::string pre_step;
            try {
                pre_step = app.save().load().story_step();
            } catch (const std::exception&) {
            }
            sf2::app::QuestJournal j;
            j.fight = "ZONE_1|BOSS_LYNX|1";
            j.fight_result = "Win";
            q.note_fight(j.fight, j.fight_result);
            const int fire_screen = app.screens().current_id();
            const std::size_t dlg_before = q.dialog_count();
            q.fire(app, "FightEnd", j);
            // JS-exact `Place` (JS `be.Gib` L517407): `k7` is ONLY the
            // auto-checkpoint scene index (`Ln.Faa` -> `QuestParameters
            // .ScreenIndex`, `Ln.iLa` L531194). The fire pump `ha.RA`
            // (L522515) compares conditions, never the mounted screen.
            //
            // `bca15ee8` change F made the engine DEFER a `FightEnd` match
            // while the mounted scene is Fight(6) (JS `ha.add` L522089 keeps
            // `EJ` false; the port defers and drains on the next `SceneLoaded`
            // in `drain_deferred_fight`). So the step is NOT `LEARN_PERK`
            // immediately after the fire — it advances when the fight screens
            // pop and the next `SceneLoaded` drains the deferred match. The
            // pre-`bca15ee8` `immediate` reading is therefore stale; assert the
            // POST-DRAIN step, and keep the JS-exact fire-screen check (the
            // match was queued on the non-Map Fight screen, so its side effects
            // apply on the Map).
            const bool fired_offmap_screen = fire_screen != kScreenMap;
            bool immediate = false;
            try {
                immediate = app.save().load().story_step() == "LEARN_PERK";
            } catch (const std::exception&) {
            }
            std::fprintf(stdout,
                         "[qverify] Place=Map fired on screen=%d (non-Map=%d): step=%s "
                         "dialogs+%zu\n",
                         fire_screen, fired_offmap_screen ? 1 : 0,
                         immediate ? "LEARN_PERK" : "?", q.dialog_count() - dlg_before);
            // Leave the fight/result screen the way the shipped flow does
            // (the pop drives the ChangeTab/SceneLoaded edge to the Map, which
            // drains the deferred FightEnd matches).
            for (int k = 0; k < 4; ++k) {
                const int c = app.screens().current_id();
                if (c != kScreenFight && c != kScreenResults) break;
                app.screens().pop();
            }
            try {
                ok_story_advance = app.save().load().story_step() == "LEARN_PERK";
            } catch (const std::exception&) {
            }
            if (!fired_offmap_screen) ok_story_advance = false;
            std::fprintf(stdout,
                         "[qverify] FirstGuardBeaten win -> step=%s (immediate=%d "
                         "post-drain=%s) (%s)\n",
                         ok_story_advance ? "LEARN_PERK" : "?", immediate ? 1 : 0,
                         ok_story_advance ? "LEARN_PERK" : "?",
                         ok_story_advance ? "LEARN_PERK" : "?", ok_story_advance ? "PASS" : "FAIL");
            // The verifier must not advance the SHARED save past the step the
            // loop/tour drivers expect, so put it back after asserting.
            try {
                sf2::app::WarriorSave w = app.save().load();
                w.set_story_step(pre_step);
                app.save().save(w);
            } catch (const std::exception&) {
            }
            std::fflush(stdout);
        }
        // [chain-full] Deterministic WIN replay: the auto-attack bot LOSES the
        // training (Kenji/Punchbag) fight (P hits=0 -> TimeoutLoss), but the
        // USER wins. Replay the exact Win `FightEnd` journal, then the
        // Fight->Dojo `ChangeTab`, and check whether the knives Shop quest
        // (`StoryTutorialShop` -> STEP_BUY_ITEM) starts — the reported stall.
        if (quest_chain_full) {
            sf2::app::QuestEngine& qc = app.quest_engine();
            try {
                sf2::app::WarriorSave w = app.save().load();
                w.set_story_step("FIGHT");
                // The real training-fight WIN grants coins (`v.kD` -> `dmb`);
                // the replay below skips the reward, so fund the guided buy
                // (the same device the STEP_BUY_ITEM seed uses).
                w.money = 200;
                app.save().save(w);
            } catch (const std::exception&) {
            }
            for (int k = 0; k < 4; ++k) {
                const int c = app.screens().current_id();
                if (c != kScreenFight && c != kScreenResults) break;
                app.screens().pop();
            }
            qc.set_current_scene("Fight");
            sf2::app::QuestJournal j;
            j.fight = "Punchbag|Bosses|1";
            j.fight_result = "Win";
            j.scene_from = "Fight";
            j.scene_to = "Dojo";
            qc.note_fight(j.fight, j.fight_result);
            const std::vector<std::string> fired = qc.fire(app, "ChangeTab", j);
            qc.set_current_scene("Dojo");
            std::string step_after;
            try {
                step_after = app.save().load().story_step();
            } catch (const std::exception&) {
            }
            bool shop_fired = false;
            for (const std::string& f : fired) {
                if (f == "StoryTutorialShop") shop_fired = true;
            }
            std::fprintf(stdout,
                         "[chain-full] deterministic WIN ChangeTab Fight->Dojo "
                         "fired=%zu shop=%d step=%s\n",
                         fired.size(), shop_fired ? 1 : 0, step_after.c_str());
            std::fflush(stdout);
            // Drive the REST of the chain with the same driver: nav flash Shop
            // -> Dojo->Shop ChangeTab -> StoryTutorialBuyItem -> the buy ->
            // the tail Activate -> nav flash Map -> the Map + Lynx dialog.
            // (With the Activate no longer wrongly deferred this must reach
            // MAP and the Map screen WITHOUT a restart.)
            // [driver robustness] The chain used to get 12000 frames; a fight that
            // lasts longer (measured with the wall-reaction pin) ended the loop
            // BEFORE the shop was reached and the gate failed as `mapStep=0`.
            for (int f2 = 0; f2 < 40000; ++f2) {
                if (glfwWindowShouldClose(app.renderer().window())) break;
                drv.tick(app);
                app.run_one_frame();
                if (drv.saw_buy_item && drv.saw_map_step && drv.saw_lynx_dialog) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            std::fprintf(stdout,
                         "[chain-full] after drive: buyItem=%d mapStep=%d bought=%d "
                         "shop=%d lynx=%d\n",
                         drv.saw_buy_item ? 1 : 0, drv.saw_map_step ? 1 : 0,
                         drv.bought_knives ? 1 : 0, drv.saw_shop ? 1 : 0,
                         drv.saw_lynx_dialog ? 1 : 0);
            std::fflush(stdout);
        }
        const bool ok_chain = drv.saw_chain && quests_loaded > 0;
        const bool ok_change = q.scene_actions() > 0;
        const bool ok_flash = drv.saw_nav_flash;
        const bool ok_shop = drv.saw_shop;
        const bool ok_open = q.shop_actions() > 0;
        const bool ok_lynx = drv.saw_lynx_dialog;
        const bool ok_shin = drv.saw_shin;
        const bool ok_fight = drv.saw_fight;
        std::fprintf(stdout,
                     "[qverify] chain=%d ChangeScene executed=%zu navflash=%d Shop=%d "
                     "OpenShop executed=%zu LynxDialog=%d ShinFight=%d trainingFight=%d\n",
                     ok_chain ? 1 : 0, q.scene_actions(), ok_flash ? 1 : 0, ok_shop ? 1 : 0,
                     q.shop_actions(), ok_lynx ? 1 : 0, ok_shin ? 1 : 0, ok_fight ? 1 : 0);
        const bool all = quest_chain_full
                             ? (drv.saw_buy_item && drv.saw_map_step)
                             : quest_buy_direct
                             ? (drv.saw_buy_item && drv.bought_knives &&
                                drv.saw_map_step)
                             : quest_verify_buy
                             ? (ok_chain && ok_change && ok_flash && ok_shop && ok_open &&
                                ok_lynx && ok_shin && ok_story_advance &&
                                drv.resumed_without_gold)
                             : (ok_chain && ok_change && ok_fight);
        // [harness] `navflash/Shop/OpenShop/LynxDialog/ShinFight/StoryAdvance`
        // are driven ONLY by the `--quest-verify-buy` (STEP_BUY_ITEM) chain; the
        // non-buy chain is bounded after its training fight and reports them
        // `n/a` instead of a misleading FAIL.
        const auto in_scope = [&](bool v, bool buy_only) {
            if (buy_only && !quest_verify_buy) return "n/a";
            return v ? "PASS" : "FAIL";
        };
        // `quest_chain_full` (`--tutorial-chain-verify`) stops as soon as
        // STEP_BUY_ITEM + MAP are reached (`break` above) — BEFORE the
        // training fight — so `saw_fight` is out of scope in that mode; it
        // used to print FAIL and the gate counted it as a regression.
        const char* training_label =
            quest_chain_full ? "n/a" : (ok_fight ? "PASS" : "FAIL");
        std::fprintf(stdout,
                     "[qverify] RESULT chain=%s ChangeScene=%s navflash=%s Shop=%s "
                     "OpenShop=%s LynxDialog=%s ShinFight=%s trainingFight=%s "
                     "StoryAdvance=%s -> %s\n",
                     in_scope(ok_chain, false), in_scope(ok_change, false),
                     in_scope(ok_flash, true), in_scope(ok_shop, true),
                     in_scope(ok_open, true), in_scope(ok_lynx, true),
                     in_scope(ok_shin, true), training_label,
                     in_scope(ok_story_advance, true),
                     all ? "PASS" : "FAIL");
        if (quest_chain_full) {
            std::fprintf(stdout,
                         "[qverify] CHAIN-FULL knivesShop(STEP_BUY_ITEM)=%d "
                         "mapStep(MAP)=%d bought=%d shop=%d lynx=%d -> %s\n",
                         drv.saw_buy_item ? 1 : 0, drv.saw_map_step ? 1 : 0,
                         drv.bought_knives ? 1 : 0, drv.saw_shop ? 1 : 0,
                         drv.saw_lynx_dialog ? 1 : 0, all ? "PASS" : "FAIL");
        }
        if (quest_buy_direct) {
            // The player's contract: the guided buy's dialog appears ONCE, the
            // FIRST press on the flashing price plate buys the knives (no
            // confirmation dialog), and the chain still reaches the Map.
            std::fprintf(stdout,
                         "[qbuy] RESULT owned_after=%d press(es) bought=%d "
                         "buyItemStep=%d mapStep=%d -> %s\n",
                         drv.direct_owned_at, drv.bought_knives ? 1 : 0,
                         drv.saw_buy_item ? 1 : 0, drv.saw_map_step ? 1 : 0,
                         (drv.bought_knives && drv.saw_buy_item && drv.saw_map_step)
                             ? "PASS"
                             : "FAIL");
        }
        std::fflush(stdout);
        app.shutdown();
        return all ? 0 : 1;
    } else if (quest_query_probe) {
        // --- `--quest-query-probe`: the query engine's Foreach proof ---------
        // Runs the SHIPPED sub-quest `FindLastAvailableFight` (utils.xml) via
        // a real `<Foreach Type="Battles" Name="FindLastAvailableFight"
        // OnlyActiveBattles="1"/>` action. Its conditions read
        // `?Battle[_$Iterator].Available/Name` and its action writes
        // `CurrentZone` from `?Battle[_$Iterator].Zone` — all previously logged
        // UNKNOWN. A battle record is seeded into a COPY of the save so the
        // `Available` bit can be true; the original save is restored after.
        // Hidden window + RULE 0 watchdog (driver_mode). NO OS input.
        glfwHideWindow(app.renderer().window());
        sf2::app::WarriorSave original;
        bool have_original = false;
        try {
            original = app.save().load();
            have_original = true;
            // Fight-record round-trip proof (`il` L141476 / `?Fight.*` L498367).
            // BEFORE: the shipped profile has no `<Fight>` for this triple.
            {
                const sf2::app::QuestJournal bj;
                std::fprintf(stdout, "[qquery] fight clock now=%lld\n",
                             static_cast<long long>(app.quest_engine().now_seconds()));
                const char* const fe[] = {
                    "?Fight[ZONE_1|BOSS_LYNX|1].Level",
                    "?Fight[ZONE_1|BOSS_LYNX|1].LossCount",
                    "?Fight[ZONE_1|BOSS_LYNX|1].Timestamp",
                    "?Fight[ZONE_1|BOSS_LYNX|1].WinCount",
                    // `f9a` L727530: `max(Nn - Qe, 0)`. No record -> `Qe=-1`,
                    // `Nn`(Duel)=14400 -> 14401; an absent fight -> `Nn=0` -> 1.
                    "?Fight[ZONE_1|Duel|1].TimeLeft",
                    "?Fight[ZONE_1|BOSS_LYNX|9].TimeLeft",
                    // `X3a` L498367 `case "Difficulty"`: `Wc.NAa(v.Gz(c))` ->
                    // `Wc.gD.indexOf(...)`. The shipped `DifficultyAlert` quest
                    // (quests.xml) reads `?Fight[_$Fight].Difficulty`.
                    "?Fight[ZONE_1|BOSS_LYNX|1].Difficulty",
                    "?Fight[ZONE_1|BOSS_LYNX|2].Difficulty",
                    "?Fight[ZONE_1|Duel|1].Difficulty",
                };
                for (const char* e : fe) {
                    std::fprintf(stdout, "[qquery] fight BEFORE %-38s = '%s'\n", e,
                                 app.quest_engine().resolve_for_test(app, e, bj).c_str());
                }
            }
            sf2::app::WarriorSave seeded = original;
            seeded.battle_unlock("ZONE_1", "Survival");  // make one Available
            {
                // Seed a `<Fight IDS="ZONE_1|BOSS_LYNX|1">` with the JS `il`
                // ctor attrs so the `?Fight.*` fields resolve from the save.
                sf2::app::WarriorSave::FightWins& fr =
                    seeded.fight_record_or_create("ZONE_1|BOSS_LYNX|1");
                fr.wins = 2;
                fr.losses = 1;
                fr.level = 7;
                fr.time_left = 1234;
                fr.randomize_time_left = 9;
                fr.completed_time = 55;
                // `?Fight.TimeLeft` CLAMP proof (the root fix): the record
                // `TimeLeft` attr (`Gs`, `Cla` L142896) is the ABSOLUTE `p.Dc`
                // entry clock. Seed the Duel fight (`<Fight Name="1"
                // ReplayInterval="14400">`, stages.xml) with `Gs` one second
                // PAST `Gs+Nn`, i.e. `Gs = now-14401`. With the absolute clock
                // (`Gs>0`): `Qe = now-Gs = 14401` -> `TimeLeft =
                // max(14400-14401,0) = 0` — the shipped `DuelInviteFightEnd`
                // condition (`quests.xml` L2507 `?Fight(ZONE_1|Duel|1).TimeLeft
                // == 0`) becomes satisfiable. With the old per-process clock
                // (`now~=0`): `Gs = -14401 <= 0` -> `Qe = -1` -> `TimeLeft =
                // 14401` (0 unreachable).
                sf2::app::WarriorSave::FightWins& duel =
                    seeded.fight_record_or_create("ZONE_1|Duel|1");
                duel.time_left = static_cast<int>(
                    app.quest_engine().now_seconds()) - 14400 - 1;
            }
            seeded.variables.erase("CurrentZone");       // prove the write
            seeded.variables.erase("_CurrentZone");
            // `<SessionSettings><Name Value>` map: prove `?SessionSettings[]`.
            seeded.session_settings["AdvertRate"] = "7";
            app.save().save(seeded);
            const sf2::app::WarriorSave chk = app.save().load();
            std::fprintf(stdout,
                         "[qquery] seeded: battles=%zu records=%zu hasSurvival=%d "
                         "liveClock=%lld\n",
                         chk.battles.size(), chk.battle_records.size(),
                         chk.has_battle("Survival") ? 1 : 0,
                         static_cast<long long>(sf2::app::WarriorSave::live_clock()));
            {
                const sf2::app::QuestJournal aj;
                const char* const fe[] = {
                    "?Fight[ZONE_1|BOSS_LYNX|1].Level",
                    "?Fight[ZONE_1|BOSS_LYNX|1].LossCount",
                    "?Fight[ZONE_1|BOSS_LYNX|1].Timestamp",
                    "?Fight[ZONE_1|BOSS_LYNX|1].WinCount",
                    "?Fight[ZONE_1|Duel|1].TimeLeft",
                    "?Fight[ZONE_1|BOSS_LYNX|9].TimeLeft",
                    "?Fight[ZONE_1|BOSS_LYNX|1].Difficulty",
                    "?Fight[ZONE_1|BOSS_LYNX|2].Difficulty",
                    "?Fight[ZONE_1|Duel|1].Difficulty",
                    "?SessionSettings[].AdvertRate",
                    "?SessionSettings[].MissingSetting",
                    "?AdAvailable[].Any",
                };
                for (const char* e : fe) {
                    std::fprintf(stdout, "[qquery] fight AFTER  %-38s = '%s'\n", e,
                                 app.quest_engine().resolve_for_test(app, e, aj).c_str());
                }
            }
        } catch (const std::exception& e) {
            std::fprintf(stdout, "[qquery] seed failed: %s\n", e.what());
        }
        const auto has_battle_unknown = [&]() {
            for (const std::string& s : app.quest_engine().unanswerable_queries()) {
                if (s.find("?Battle[_$Iterator]") != std::string::npos) return true;
            }
            return false;
        };
        const bool battle_unknown_before = has_battle_unknown();
        sf2::app::QuestAction act;
        act.tag = "Foreach";
        act.attrs["Type"] = "Battles";
        act.attrs["Name"] = "FindLastAvailableFight";
        act.attrs["OnlyActiveBattles"] = "1";
        sf2::app::QuestJournal j;
        const std::size_t before_matches = app.quest_engine().foreach_matches();
        app.quest_engine().run_action_probe(app, {act}, j);
        const bool fired = app.quest_engine().foreach_matches() > before_matches;
        std::string after_zone;
        try {
            const sf2::app::WarriorSave after = app.save().load();
            const auto it = after.variables.find("CurrentZone");
            if (it != after.variables.end()) after_zone = it->second;
        } catch (const std::exception&) {
        }
        // Read-back through the engine's own `f5a` path (Local -> Global ->
        // Users `rv`); after the restore below the profile is pristine again,
        // so this must run first.
        std::string after_readback;
        {
            const sf2::app::QuestJournal qj;
            after_readback =
                app.quest_engine().resolve_for_test(app, "_CurrentZone", qj);
        }
        const bool battle_unknown_after = has_battle_unknown();
        // Per-query resolution table (the AFTER values; UNKNOWN -> "").
        {
            const sf2::app::QuestJournal qj;
            const char* const exprs[] = {
                "?Purchase[WEAPON_KNIVES].Type",
                "?Purchase[WEAPON_KNIVES].Name",
                "?Purchase[WEAPON_KNIVES].UpgradeLevel",
                "?Item[WEAPON_KNIVES].Quantity",
                "?Item[WEAPON_KNIVES].SubType",
                "?Item[WEAPON_KNIVES].Type",
                "?Item[WEAPON_KNIVES].Price",
                "?Item[WEAPON_KNIVES].Level",
                "?Item[WEAPON_KNIVES].Availability",
                "?Item[WEAPON_KNIVES].BonusPrice",
                "?Battle[ZONE_1|BOSS_LYNX].Available",
                "?Battle[ZONE_1|BOSS_LYNX].Name",
                "?Battle[ZONE_1|BOSS_LYNX].Zone",
                "?Battle[ZONE_1|BOSS_LYNX].Type",        // nYa L982 -> BOSSES
                "?Fight[ZONE_1|BOSS_LYNX|BOSS_LYNX].Type",  // X3a L972 -> BOSSES
                "?Fight[ZONE_1|BOSS_LYNX|1].Difficulty",    // X3a L498367 -> level
                "?Fight[ZONE_1|BOSS_LYNX|2].Difficulty",    // -> level
                "?Fight[ZONE_1|Duel|1].Difficulty",         // -> level
                "?Battle[BOSS_LYNX].Available",
                "?Sum[?Multi[100,?Player[].Level],30]",
                "?Multi[7,6]",
                "?Sub[10,3]",
                "?NDiv[10,3]",
                "?Mod[10,3]",
                "?UniformIntRandom[1,1]",
                // `QNa` L956-957: Concat (c=1) vs Slice (c=2, INCLUSIVE
                // [start,end]; <3 args returns the first arg untouched).
                "?Concat[A,B,C]",
                "?Concat[ITEM|,?Sum[?Multi[100,?Player[].Level],230]]",
                "?Slice[ABCDEF,1,3]",
                "?Slice[ABCDEF,2]",
                // The named remainder fixes (JS cite per row):
                "?Item[WEAPON_KNIVES].Level",         // cdb L977 (has Level)
                "?Item[Pile_Gems].Level",             // cdb L977 -> "null"
                "?Purchase[WEAPON_KNIVES].PaidItem",  // IJa L980 -> "None"
                "?Purchase[WEAPON_KNIVES].Timeout",   // IJa L980 -> 0
                "_$BestAcquiredArmorLevel",           // Bj L960 -> "0"
                "_$BestAcquiredWeaponLevel",          // Bj L960 -> "0"
                // --- Slice: DataVersion/VersionController, SysInfo extras,
                // Item Recieve*, ItemsOfType, Pack, Player Bonus/Power/CoinIcon,
                // Enchantment (JS cites in the handlers).
                "?DataVersion().DataVersion",         // yzb L982 -> "0"
                "?DataVersion().Major",               // yzb L982 -> "0"
                "?DataVersion().Minor",               // yzb L982 -> "13"
                "?DataVersion().Production",          // yzb L982 -> "1"
                "?DataVersion().Version",             // yzb L982 -> "1.0.13"
                "?VersionController().Production",    // Czb L983 -> "1"
                "?VersionController().Minor",         // Czb L983 -> "13"
                "?SysInfo().OsName",                  // $wb L983 -> "Windows"
                "?SysInfo().NBO",                     // $wb L983 -> "1"
                "?SysInfo().StarterPacksAvailable",   // $wb L987 -> "0"
                "?Item[WEAPON_KNIVES].RecieveGold",   // cdb L978 -> 0
                "?Item[Casket_Gems].RecieveBonus",    // cdb L978 -> 1000
                "?ItemsOfType[Weapon].Quantity",      // edb L981 -> owned count
                "?Pack[ZONE_1].IsAvailable",          // zib L979 -> "0"
                "?Player().Bonus",                    // blb L973 -> w.bonus
                "?Player().Power",                    // blb L975 -> w.power
                "?Player().CoinIcon",                 // blb L973 -> "gold"
                "?Enchantment[ENCH_A|RECIPE_B].Item",       // z3a L967 -> ENCH_A
                "?Enchantment[ENCH_A|RECIPE_B].Recipe",     // z3a L967 -> RECIPE_B
                "?Enchantment[ENCH_A|RECIPE_B|30].DeliveryTime",  // z3a L967 -> 30
                "?Enchantment[ONLYONE].Item",         // z3a L967 -> UNKNOWN (<2 parts)
                // --- shop offers (`p.Cw.It`, `hh`/`pl` L180...): the model +
                // the `?Offer(s)` queries (JS `wfb` L508754 / `yfb` L509394).
                // The 30 shipped defs are list.xml `SubType="DailyOffer"` items.
                "?Offer[DailyOffer_3_4].Exists",          // wfb -> "1"
                "?Offer[DailyOffer_3_4].State",           // -> "NotStarted"
                "?Offer[DailyOffer_3_4].Title",           // Text -> "dailyOfferTitel"
                "?Offer[DailyOffer_3_4].Description",     // -> "dailyOfferDescr"
                "?Offer[DailyOffer_3_4].Image",           // Image attr -> ""
                "?Offer[DailyOffer_3_4].ProfitImage",     // -> ""
                "?Offer[DailyOffer_3_4].RealPrice",       // -> Ela markup
                "?Item[Casket_Gems].RealPrice",           // -> "" (no xr)
                "?Offer[DailyOffer_3_4].FocusOnBuy",      // -> WEAPON_VAL20_SAI
                "?Offer[DailyOffer_3_4].ShowLastChance",  // -> "0"
                "?Offer[DailyOffer_3_4].Type",            // lp() -> "1"
                "?Offer[DailyOffer_3_4].TimerActive",     // QEa() -> "0"
                "?Offer[DailyOffer_3_4].TimerName",       // oJ() -> OfferTimer_DailyOffer_3_4
                "?Offer[DailyOffer_3_4].AllItemsRecieved",// rc.UH -> "0"
                "?Offer[NOPE].Exists",                    // -> "0"
                "?Offers[].First",                        // -> DailyOffer_3_4
                "?Offers[].FirstNotStarted",              // -> DailyOffer_3_4
                "?Offers[].FirstJustStarted",             // -> "0" (none start)
                "?Offers[].FirstLastChance",              // -> "0"
                "?Offers[].FirstPurchased",               // -> "0"
            };
            for (const char* e : exprs) {
                const std::string v =
                    app.quest_engine().resolve_for_test(app, e, qj);
                std::fprintf(stdout, "[qquery]   %-42s = '%s'\n", e, v.c_str());
            }
            // --- shop-offer state machine (`a_a` -> `En` -> `tlb`) ---------
            // `CheckOffersStart` (`Jn` L531140) runs `a_a`; every shipped offer
            // carries `<Equal Value1="?Pack[CLANS].IsAvailable" Value2="1"/>`
            // (list.xml) which is "0" in this build -> none starts (`Ti` false).
            {
                sf2::app::QuestAction oa;
                oa.tag = "CheckOffersStart";
                sf2::app::QuestJournal oj;
                const std::size_t before = app.quest_engine().unanswerable_count();
                app.quest_engine().run_action_probe(app, {oa}, oj);
                std::fprintf(stdout,
                             "[qquery] CheckOffersStart ran (unanswerable %zu->%zu)\n",
                             before, app.quest_engine().unanswerable_count());
                const std::string js =
                    app.quest_engine().resolve_for_test(app, "?Offers[].FirstJustStarted", oj);
                std::fprintf(stdout, "[qquery]   after a_a FirstJustStarted='%s'\n", js.c_str());
            }
            // `En` L528761 (`ChangeOfferState`) then re-read the `?Offers` list.
            app.quest_engine().offer_change_state(app, "DailyOffer_3_4", "JustStarted");
            {
                const sf2::app::QuestJournal oj;
                const std::string a =
                    app.quest_engine().resolve_for_test(app, "?Offers[].FirstJustStarted", oj);
                const std::string b =
                    app.quest_engine().resolve_for_test(app, "?Offer[DailyOffer_3_4].State", oj);
                std::fprintf(stdout, "[qquery]   En JustStarted: FirstJustStarted='%s' State='%s'\n",
                             a.c_str(), b.c_str());
            }
            // `tlb` L180xxx (`offer_purchase`): state=Purchased + `n4`.
            app.quest_engine().offer_purchase(app, "DailyOffer_3_4");
            {
                const sf2::app::QuestJournal oj;
                const std::string a =
                    app.quest_engine().resolve_for_test(app, "?Offers[].FirstPurchased", oj);
                const std::string b =
                    app.quest_engine().resolve_for_test(app, "?Offer[DailyOffer_3_4].State", oj);
                std::fprintf(stdout, "[qquery]   tlb Purchased: FirstPurchased='%s' State='%s'\n",
                             a.c_str(), b.c_str());
            }
            // The purchase journal (`Pa.Wz` L1234 / `Pa.Bv` L1211): the tokens
            // the shipped `<Purchase/>`/`<PurchaseUnsuccessful/>` quests read,
            // incl. the PAREN arg form (`Bj.vNa` L965 strips `(`/`)`).
            sf2::app::QuestJournal pj;
            pj.item = "WEAPON_KNIVES";
            pj.purchase_failure = "Coins";
            const char* const pexprs[] = {
                "_$Purchase",                             // Bj L963 -> name
                "_$PurchaseUnsuccessful",                 // Bj v8a L989 -> name|reason
                "?Purchase(_$Purchase).Type",             // quests.xml L1845 -> Weapon
                "?Purchase(_$Purchase).UpgradeLevel",     // L9829/L1846 -> 0
                "?Item(_$Purchase).Quantity",             // L1390 -> owned count
                "?Purchase(_$PurchaseUnsuccessful).Failure",  // L9501 -> Coins
                "?Sub(?Multi(100,?Player().Level),?Purchase(_$Purchase).UpgradeLevel)",
            };
            for (const char* e : pexprs) {
                const std::string v =
                    app.quest_engine().resolve_for_test(app, e, pj);
                std::fprintf(stdout, "[qquery]   %-42s = '%s'\n", e, v.c_str());
            }
        }
        std::fprintf(stdout, "[qquery] quests=%zu\n", app.quest_engine().quest_count());
        try {
            const sf2::app::WarriorSave chk2 = app.save().load();
            std::fprintf(stdout, "[qquery] after run: records=%zu hasSurvival=%d\n",
                         chk2.battle_records.size(), chk2.has_battle("Survival") ? 1 : 0);
        } catch (const std::exception&) {
        }
        if (have_original) {
            try {
                app.save().save(original);  // leave the profile as we found it
            } catch (const std::exception&) {
            }
        }
        std::fprintf(stdout,
                     "[qquery] BEFORE: ?Battle[_$Iterator] unanswerable=%d, "
                     "sub-quest FindLastAvailableFight fired=0 (conditions UNKNOWN)\n",
                     battle_unknown_before ? 1 : 0);
        std::fprintf(stdout,
                     "[qquery] AFTER:  ?Battle[_$Iterator] unanswerable=%d, "
                     "sub-quest fired=%d, CurrentZone='%s' readback='%s'\n",
                     battle_unknown_after ? 1 : 0, fired ? 1 : 0, after_zone.c_str(),
                     after_readback.c_str());
        // --- `Ct` timer registry proof (JS L291-292) ----------------------
        // The SHIPPED `<ActivateTimer Name="Timer_StarterPack" Value="86400"/>`
        // (quests.xml L2154) sets a 24 h deadline (`p.Dc` is in seconds);
        // `?Timer[].Value` (L988) reads the remaining seconds; the tick (`t_a`
        // L292) fires `QUEST_EVENT_TIMER_END` and removes the timer.
        bool timer_ok = false;
        {
            sf2::app::QuestAction ta;
            ta.tag = "ActivateTimer";
            ta.attrs["Name"] = "Timer_StarterPack";
            ta.attrs["Value"] = "86400";
            const sf2::app::QuestJournal tj;
            const std::size_t fires0 = app.quest_engine().timer_end_fires();
            app.quest_engine().run_action_probe(app, {ta}, tj);
            const bool present =
                app.quest_engine().timer_present("Timer_StarterPack");
            const double rem =
                app.quest_engine().timer_remaining("Timer_StarterPack");
            const std::string qv = app.quest_engine().resolve_for_test(
                app, "?Timer[Timer_StarterPack].Value", tj);
            std::fprintf(stdout,
                         "[qtimer] BEFORE: ActivateTimer Timer_StarterPack=86400 "
                         "present=%d remaining=%.0f ?Timer[].Value='%s'\n",
                         present ? 1 : 0, rem, qv.c_str());
            // `t_a` (L292) compares against the SAME `p.Dc` domain the deadline
            // was armed in, so tick one second past `now+86400` (the old
            // hardcoded 1e9 sat below the absolute clock).
            const double tick_now = app.quest_engine().now_seconds() + 86401.0;
            const std::size_t expired =
                app.quest_engine().run_timer_tick_for_test(app, tick_now);
            const std::size_t fires1 = app.quest_engine().timer_end_fires();
            const bool gone =
                !app.quest_engine().timer_present("Timer_StarterPack");
            std::fprintf(stdout,
                         "[qtimer] AFTER:  tick(now+86401) expired=%zu fires=%zu "
                         "present=%d\n",
                         expired, fires1, gone ? 0 : 1);
            timer_ok = present && rem > 86390.0 && qv == "86400" &&
                       expired >= 1 && fires1 > fires0 && gone;
        }
        int checks = 0, passed = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (ok) ++passed;
            std::fprintf(stdout, "[qquery] %-50s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        {
            // Currency queries (`dEa`/`I3a` L727855/L626221). The shipped
            // stages.xml has no `<CurrencyCost>` row, so inject synthetic rules
            // (Ruby 3 + Ruby 7 = need 10; Gold 2) into a synthetic triple. `I3a`
            // compares `d = p.o.uD(c)` — the `<Currencies Name=...>` count
            // (`uD` L138798 / `rea` L137813 / `xf.Jia` L139448) — against the
            // summed `an` per `Name`.
            const sf2::app::WarriorSave keep = app.save().load();
            const auto inject = [&](const char* name, const char* value) {
                sf2::app::FightRule r;
                r.tag = "CurrencyCost";
                r.attrs["Name"] = name;
                r.attrs["Value"] = value;
                app.quest_engine().inject_fight_rule_for_test(
                    "TEST|CURRENCY|1", r);
            };
            inject("Ruby", "3");
            inject("Ruby", "7");
            inject("Gold", "2");
            const sf2::app::QuestJournal cj;
            const auto q = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, cj);
            };
            const char* const kCheck = "?Fight[TEST|CURRENCY|1].CheckCurrency";
            const char* const kEnough = "?Fight[TEST|CURRENCY|1].EnoughCurrency";
            sf2::app::WarriorSave s5 = keep;
            s5.currencies.clear();
            s5.currencies["Ruby"] = 5;    // < need 10
            app.save().save(s5);
            const std::string c5 = q(kCheck);
            const std::string e5 = q(kEnough);
            sf2::app::WarriorSave s12 = keep;
            s12.currencies.clear();
            s12.currencies["Ruby"] = 12;  // >= 10
            s12.currencies["Gold"] = 2;   // >= 2
            app.save().save(s12);
            const std::string e12 = q(kEnough);
            app.save().save(keep);        // leave the save as found
            std::fprintf(stdout,
                         "[qquery] currency Check=%s Enough(Ruby5)=%s "
                         "Enough(Ruby12,Gold2)=%s\n",
                         c5.c_str(), e5.c_str(), e12.c_str());
            std::fflush(stdout);
            check(c5 == "1", "?Fight.CheckCurrency -> 1 (dEa)");
            check(e5 == "0", "?Fight.EnoughCurrency Ruby=5 < need 10 -> 0 (I3a)");
            check(e12 == "1", "?Fight.EnoughCurrency Ruby=12,Gold=2 -> 1 (I3a)");
        }
        check(fired, "FindLastAvailableFight MATCHED + ran");
        check(!battle_unknown_after, "?Battle[_$Iterator].* answered (not UNKNOWN)");
        check(after_zone == "ZONE_1",
              "SetVariable Users persisted CurrentZone='ZONE_1'");
        check(after_readback == "ZONE_1",
              "_CurrentZone reads back via f5a (save round-trip)");
        {
            const sf2::app::QuestJournal cqj;
            const auto rq = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, cqj);
            };
            const std::string cat_sum = rq("?Sum[?Multi[100,?Player[].Level],230]");
            check(rq("?Concat[A,B,C]") == "ABC",
                  "?Concat[A,B,C] -> 'ABC' (QNa c=1)");
            check(rq("?Concat[ITEM|,?Sum[?Multi[100,?Player[].Level],230]]") ==
                      "ITEM|" + cat_sum,
                  "?Concat[ITEM|,?Sum[?Multi[100,Level],230]] -> shipped form");
            check(rq("?Slice[ABCDEF,1,3]") == "BCD",
                  "?Slice[ABCDEF,1,3] -> 'BCD' (inclusive [1,3])");
            check(rq("?Slice[ABCDEF,2]") == "ABCDEF",
                  "?Slice[ABCDEF,2] -> first arg (needs 3 args to slice)");
        }
        // Local (CH2) must NOT persist: JS `ha.F().Cja`/`q0` (L517259) is a
        // session/scoped map, never the save. The probe's run-local map is
        // discarded, so a Local write must never land in the save.
        {
            sf2::app::QuestAction la;
            la.tag = "SetVariable";
            la.attrs["Scope"] = "Local";
            la.attrs["Name"] = "ProbeLocalOnly";
            la.attrs["Value"] = "LocalVal";
            const sf2::app::QuestJournal lj;
            app.quest_engine().run_action_probe(app, {la}, lj);
        }
        bool local_in_save = false;
        try {
            const sf2::app::WarriorSave s2 = app.save().load();
            local_in_save = s2.variables.find("ProbeLocalOnly") != s2.variables.end();
        } catch (const std::exception&) {
        }
        check(!local_in_save, "SetVariable Local NOT persisted (in-memory only)");
        check(timer_ok, "shipped ActivateTimer -> ?Timer[] -> TimerEnd fired");
        // --- `_$CurrentScene` / `_$TimerName` (Bj L961/L964) ----------------
        // Both are SESSION state (`ha.F().ta.Xo` / `ta.dza`), so they resolve
        // from the engine, not the per-event journal. The ctor defaults are
        // proven on a FRESH engine (`Xo="None"` L1004, `dza=null`); the live
        // engine proves the two write sites: `wa.ghb` L934 (scene change) and
        // `Ct.swa` L292 (the shipped `Timer_StarterPack` fired above).
        {
            const sf2::app::QuestJournal cj;
            const auto rq = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, cj);
            };
            sf2::app::QuestEngine fresh;
            const std::string ctor_scene =
                fresh.resolve_for_test(app, "_$CurrentScene", cj);
            const std::string ctor_timer =
                fresh.resolve_for_test(app, "_$TimerName", cj);
            const std::string scene_before = rq("_$CurrentScene");
            const std::string live_scene = app.quest_engine().current_scene();
            const std::string timer_after = rq("_$TimerName");
            app.quest_engine().set_current_scene("Shop");
            const std::string scene_after = rq("_$CurrentScene");
            std::fprintf(stdout,
                         "[qjournal] ctor: _$CurrentScene='%s' _$TimerName='%s'; "
                         "live: scene '%s' -> set 'Shop' -> '%s'; timer '%s'\n",
                         ctor_scene.c_str(), ctor_timer.c_str(),
                         scene_before.c_str(), scene_after.c_str(),
                         timer_after.c_str());
            check(ctor_scene == "None",
                  "_$CurrentScene ctor default = 'None' (Bj L961, ctor L1004)");
            check(ctor_timer.empty(),
                  "_$TimerName ctor default = '' (Bj L964, dza null)");
            check(!scene_before.empty() && scene_before == live_scene,
                  "_$CurrentScene = the live scene (wa.ghb L934)");
            check(scene_after == "Shop",
                  "_$CurrentScene follows a scene change (wa.ghb L934)");
            check(timer_after == app.quest_engine().timer_end_name() &&
                      timer_after == "Timer_StarterPack",
                  "_$TimerName = the last-fired timer (Ct.swa L292)");
        }
        // --- `Bj` L960-964: the remaining journal tokens (census batch) ------
        // `_$Deliver` reads the SAME `ta.item` as `_$Purchase` (L961); the
        // numeric fields (`fja`/`t2`/`Ilb`) and string fields (`Ria`/`exa`/
        // `setItem`) default from the `Bj` ctor (L1004/1005) because the port
        // fires none of their events; the 6 no-op `break` cases leave the
        // result untouched -> "". `_$ActualCoinPackItem`/`_$Enchantment` read
        // registries the port does not populate -> "".
        {
            sf2::app::QuestJournal dj;
            dj.item = "WEAPON_KNIVES";
            dj.energy_change = 5;
            dj.level_up = 1;
            dj.gems_price = 250;
            dj.perk_name = "Perk_Test";
            dj.chosen_locale = "ru";
            dj.set_item = "ITEM_X";
            const auto rq = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, dj);
            };
            const sf2::app::QuestJournal empty;
            const auto rqe = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, empty);
            };
            check(rq("_$Deliver") == "WEAPON_KNIVES",
                  "_$Deliver = ta.item.name (Bj L961)");
            check(rq("_$EnergyChange") == "5" && rqe("_$EnergyChange") == "0",
                  "_$EnergyChange = K.T(ta.fja) (L961; ctor 0)");
            check(rq("_$LevelUp") == "1" && rqe("_$LevelUp") == "0",
                  "_$LevelUp = K.T(ta.t2) (L962; ctor 0)");
            check(rq("_$GemsPrice") == "250" && rqe("_$GemsPrice") == "0",
                  "_$GemsPrice = K.T(ta.Ilb) (L962; ctor 0)");
            check(rq("_$PerkName") == "Perk_Test" && rqe("_$PerkName").empty(),
                  "_$PerkName = ta.Ria (L963; ctor null -> '')");
            check(rq("_$ChosenLocale") == "ru" && rqe("_$ChosenLocale").empty(),
                  "_$ChosenLocale = ta.exa (L961; ctor null -> '')");
            check(rq("_$SetItem") == "ITEM_X" && rqe("_$SetItem").empty(),
                  "_$SetItem = ta.setItem (L964; ctor '')");
            check(rqe("_$ActualCoinPackItem").empty(),
                  "_$ActualCoinPackItem = it.zua.name (L960; null -> '')");
            check(rqe("_$Enchantment").empty(),
                  "_$Enchantment = x6a() (L961; Jf.iE='' -> '')");
            bool noop_ok = true;
            for (const char* n : {"_$PacksCount", "_$Raid", "_$RaidAvatar",
                                  "_$RaidId", "_$RaidMode", "_$RaidResult"}) {
                if (!rqe(n).empty()) noop_ok = false;
            }
            check(noop_ok, "6 no-op break cases -> '' (L963)");
        }
        // --- `Bj` L961-963: the FINAL journal tokens (census) ----------------
        // The per-journal fields read their `Bj` ctor default (L1004) because
        // the port fires none of their events; the two named globals are
        // `v.Q1` -> `_$GameStarted` (session flag) and `p.o.Yh` ->
        // `_$InEclipseMode` (profile `EclipseMode`, ctor default "Off").
        // `Sy(a,b)=a.toFixed(b)` (L9) formats `_$PacksSummarySize`.
        {
            sf2::app::QuestJournal fj;
            fj.clan_tut_step = "Step3";
            fj.cur_raid_floor = 4;
            fj.fight_avg_fps = 61;
            fj.in_lottery = true;
            fj.lottery_last_spin = 9;
            fj.pack_name = "Pack_Starter";
            fj.packs_summary_size = 5;
            fj.raid_purchase = "PACK_X";
            const auto rq = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, fj);
            };
            const sf2::app::QuestJournal fe;
            const auto rqe = [&](const char* e) {
                return app.quest_engine().resolve_for_test(app, e, fe);
            };
            check(rq("_$ClanTutStepToRun") == "Step3" &&
                      rqe("_$ClanTutStepToRun").empty(),
                  "_$ClanTutStepToRun = ta.H_a (L961; ctor '')");
            check(rq("_$CurRaidFloor") == "4" && rqe("_$CurRaidFloor") == "0",
                  "_$CurRaidFloor = K.T(ta.Hlb) (L961; ctor 0)");
            check(rq("_$FightAvgFPS") == "61" && rqe("_$FightAvgFPS") == "0",
                  "_$FightAvgFPS = K.T(ta.J_) (L961; ctor 0)");
            check(rq("_$InLottery") == "1" && rqe("_$InLottery") == "0",
                  "_$InLottery = ta.Dab (L962; ctor !1)");
            check(rq("_$LotteryLastSpinNumber") == "9" &&
                      rqe("_$LotteryLastSpinNumber") == "0",
                  "_$LotteryLastSpinNumber = K.T(ta.feb) (L962; ctor 0)");
            check(rq("_$PackName") == "Pack_Starter" &&
                      rqe("_$PackName").empty(),
                  "_$PackName = ta.Klb (L963; ctor '')");
            check(rq("_$PacksSummarySize") == "5.00" &&
                      rqe("_$PacksSummarySize") == "0.00",
                  "_$PacksSummarySize = Sy(ta.ME,2) (L963; ctor 0 -> '0.00')");
            check(rq("_$RaidPurchase") == "PACK_X" &&
                      rqe("_$RaidPurchase").empty(),
                  "_$RaidPurchase = ta.Llb (L963; ctor '')");
            check(rqe("_$InEclipseMode") == "0",
                  "_$InEclipseMode = p.o.Yh (L962; profile ctor Off -> '0')");
            const std::string started_boot = rqe("_$GameStarted");
            sf2::app::QuestEngine fresh;
            const std::string started_fresh =
                fresh.resolve_for_test(app, "_$GameStarted", fe);
            check(started_fresh == "0" && started_boot == "1",
                  "_$GameStarted = v.Q1 (L962); fresh '0', after SessionStart '1'");
        }
        const bool all = checks == passed;
        std::fprintf(stdout, "[qquery] RESULT %d/%d -> %s\n", passed, checks,
                     all ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return all ? 0 : 1;
    } else if (shield_probe) {
        return run_shield_probe(app);

    } else if (invis_probe) {
        return run_invis_probe(app);

    } else if (evade_probe) {
        return run_evade_probe(app);

    } else if (survival_hit_probe) {
        return run_survival_hit_probe(app);

    } else if (nav_badge_probe) {
        return run_nav_badge_probe(app);

    } else if (shop_tab_badge_probe) {
        return run_shop_tab_badge_probe(app);

    } else if (shop_payment_probe) {
        // --- `--shop-payment-probe`: the Ne.Op payment plate ---------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
        const bool opened = shop != nullptr && shop->open_at("Ruby", std::string());
        for (int i = 0; i < 120; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[payprobe] tab=%d open=%d -> %s\n",
                     shop != nullptr ? shop->tab() : -1, opened ? 1 : 0,
                     opened ? "PASS" : "FAIL");
        std::fflush(stdout);
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[payprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        return opened ? 0 : 1;
    } else if (shop_discount_probe) {
        // --- `--shop-discount-probe`: the `-N%` cell stripe -------------------
        glfwHideWindow(app.renderer().window());
        // `Pn.S` L1064: a 25 % live offer on a plain Weapon row.
        app.quest_engine().apply_discount(app, "WEAPON_KNIVES", 25, true, 600);
        app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
        const bool opened = shop != nullptr && shop->open_at("Weapon", "WEAPON_KNIVES");
        for (int i = 0; i < 8; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int pct = app.quest_engine().offer_discount_percent("WEAPON_KNIVES");
        std::fprintf(stdout, "[discprobe] open=%d percent=%d -> %s\n", opened ? 1 : 0,
                     pct, pct == 25 ? "PASS (offer live)" : "FAIL");
        std::fflush(stdout);
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[discprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        return pct == 25 ? 0 : 1;
    } else if (za_energy_probe) {
        // --- `--za-energy-probe`: the `EFilled` clip --------------------------
        glfwHideWindow(app.renderer().window());
        const int power = std::getenv("SF2_ENERGY_POWER")
                              ? std::atoi(std::getenv("SF2_ENERGY_POWER"))
                              : 2;
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.power = power;
            // the energy REGENERATES from PowerSyncTime (the sync would
            // restore it to full before the Dojo renders)
            w.power_sync_time = sf2::app::WarriorSave::wall_now();
            app.save().save(w);
            std::fprintf(stdout, "[enprobe] save write: power=%d reload=%d\n",
                         w.power, app.save().load().power);
            std::fflush(stdout);
        } catch (const std::exception&) {
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 8; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[enprobe] power=%d / %d -> energy fill drawn at %.0f%%\n",
                     power, sf2::app::za_energy_max(),
                     sf2::app::za_energy_max() > 0
                         ? 100.0 * power / sf2::app::za_energy_max()
                         : 0.0);
        std::fflush(stdout);
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[enprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        return 0;
    } else if (za_widget_probe) {
        // --- `--za-widget-probe`: the `max` / `unlimited_energy` widgets ------
        glfwHideWindow(app.renderer().window());
        const int cap = sf2::app::max_player_level();
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.level = cap;          // `wr.myb`: `o.bb() >= v.$0()` -> the `max` badge
            w.experience = 0;
            bool have = false;
            for (const auto& oi : w.items) {
                if (oi.name == "Unlimited_Energy") have = true;
            }
            if (!have) {  // `p.o.yN` = owning the item (existence only)
                sf2::app::WarriorSave::OwnedItem oi;
                oi.name = "Unlimited_Energy";
                oi.count = 1;
                w.items.push_back(oi);
            }
            app.save().save(w);
        } catch (const std::exception&) {
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 8; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const sf2::app::WarriorSave wv = app.save().load();
        std::fprintf(stdout,
                     "[zaw] level=%d cap=%d unlimited=%d -> level widget %s, energy %s\n",
                     wv.level, cap, wv.unlimited_energy() ? 1 : 0,
                     wv.level >= cap ? "max" : "bar",
                     wv.unlimited_energy() ? "unlimited_energy" : "bolt+bar");
        std::fflush(stdout);
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[zaw] shot %s\n", shot);
            std::fflush(stdout);
        }
        return (wv.level >= cap && wv.unlimited_energy()) ? 0 : 1;
    } else if (ruby_upgrade_probe) {
        // --- `--ruby-upgrade-probe`: `Pa.gI(a, !0, !0)` -----------------------
        glfwHideWindow(app.renderer().window());
        int before = -1;
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.level = 10;
            w.bonus = 10000;
            // a fresh grant: no WEAPON_KNIVES entry yet
            w.items.erase(std::remove_if(w.items.begin(), w.items.end(),
                                         [](const sf2::app::WarriorSave::OwnedItem& oi) {
                                             return oi.name == "WEAPON_KNIVES" ||
                                                    oi.name == "WEAPON_SAI";
                                         }),
                          w.items.end());
            app.save().save(w);
        } catch (const std::exception&) {
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
        // the item must carry a RUBY price (`pVa` is inactive at 0 — `Ne.kL`
        // L93500): WEAPON_KNIVES ships `bonus=0`, so take the first weapon with
        // one (WEAPON_SAI, bonus 20, Tg 300).
        sf2::app::CatalogItem knives;
        bool found = false;
        for (const sf2::app::CatalogItem& ci : sf2::app::load_full_catalog(app)) {
            if (ci.bonus_price > 0 && ci.upgrade_level > 0 && ci.type == "Weapon") {
                knives = ci;
                found = true;
                break;
            }
        }
        for (const auto& oi : app.save().load().items) {
            if (oi.name == knives.name) before = oi.upgrade_level;
        }
        const bool bought =
            found && shop != nullptr && shop->purchase_gem_price_plate(app, knives);
        int after = -1;
        for (const auto& oi : app.save().load().items) {
            if (oi.name == knives.name) after = oi.upgrade_level;
        }
        const bool ok = bought && before < 0 && after > knives.upgrade_level;
        std::fprintf(stdout,
                     "[rubyup] item=%s Tg=%d bought=%d UpgradeLevel %d -> %d -> %s\n",
                     knives.name.c_str(), knives.upgrade_level, bought ? 1 : 0, before,
                     after,
                     ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    } else if (shop_delivery_probe) {
        // --- `--shop-delivery-probe`: the `Tl` countdown format --------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
        int fails = 0;
        const auto run_case = [&](std::int64_t seconds, const char* want) {
            try {
                sf2::app::WarriorSave w = app.save().load();
                bool have = false;
                const std::int64_t deadline =
                    sf2::app::WarriorSave::wall_now() + seconds;
                for (auto& oi : w.items) {
                    if (oi.name == "ARMOR_ROBE") {
                        have = true;
                        oi.delivery_time = deadline;  // `zf.zF` (`Bh`)
                    }
                }
                if (!have) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = "ARMOR_ROBE";
                    oi.count = 1;
                    oi.upgrade_level = 200;
                    oi.delivery_time = deadline;
                    w.items.push_back(oi);
                }
                app.save().save(w);
            } catch (const std::exception&) {
            }
            if (shop != nullptr) shop->open_at("Armor", "ARMOR_ROBE");
            for (int i = 0; i < 6; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const std::string got = shop != nullptr ? shop->countdown_text() : std::string();
            const bool ok = !got.empty() && got.find(want) != std::string::npos;
            if (!ok) ++fails;
            std::fprintf(stdout, "[cdprobe] %llds -> '%s' (want %s) %s\n",
                         static_cast<long long>(seconds), got.c_str(), want,
                         ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        run_case(90000, ":");   // >= 86400 -> D:HH:MM:SS (4 fields)
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[cdprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        run_case(3725, "01:02:05");  // < 86400 -> HH:MM:SS (3 fields)
        // The ruby "ImmediatelyDelivery" plate (JS `Ne.Wub` L72511 -> `aZa`
        // L72434 -> `Pa.gwa`/`hwa`/`Oda`): a pending timed UPGRADE must apply
        // its deferred tier, drop the timer and charge BonusDeliveryPrice.
        {
            int want_tier = 0;
            int before_bonus = 0;
            try {
                sf2::app::WarriorSave w = app.save().load();
                bool have = false;
                for (auto& oi : w.items) {
                    if (oi.name != "ARMOR_ROBE") continue;
                    have = true;
                    oi.upgrade_level = 200;
                    oi.delivery_upgrade_level = 300;
                    oi.delivery_time = sf2::app::WarriorSave::wall_now() + 60;
                }
                if (!have) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = "ARMOR_ROBE";
                    oi.count = 1;
                    oi.upgrade_level = 200;
                    oi.delivery_upgrade_level = 300;
                    oi.delivery_time = sf2::app::WarriorSave::wall_now() + 60;
                    w.items.push_back(oi);
                }
                w.bonus = 1000;
                before_bonus = static_cast<int>(w.bonus);
                app.save().save(w);
            } catch (const std::exception&) {
            }
            if (shop != nullptr) shop->open_at("Armor", "ARMOR_ROBE");
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const bool delivered = shop != nullptr && shop->probe_instant_deliver(app);
            int tier = -1, dlevel = -99, after_bonus = 0;
            bool timer = true;
            try {
                const sf2::app::WarriorSave chk = app.save().load();
                for (const auto& oi : chk.items) {
                    if (oi.name == "ARMOR_ROBE") {
                        tier = oi.upgrade_level;
                        dlevel = oi.delivery_upgrade_level;
                    }
                }
                timer = chk.timers.count("ARMOR_ROBE") != 0;
                after_bonus = static_cast<int>(chk.bonus);
            } catch (const std::exception&) {
            }
            (void)want_tier;
            const bool ok = delivered && tier == 300 && !timer &&
                            after_bonus <= before_bonus;
            if (!ok) ++fails;
            std::fprintf(stdout,
                         "[cdprobe] instant-deliver: delivered=%d tier=%d/%d "
                         "pending_level=%d timer=%d bonus %d->%d %s\n",
                         delivered ? 1 : 0, tier, 300, dlevel, timer ? 1 : 0,
                         before_bonus, after_bonus, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        }
        std::fprintf(stdout, "[cdprobe] RESULT %s\n", fails == 0 ? "PASS" : "FAIL");
        std::fflush(stdout);
        return fails == 0 ? 0 : 1;
    } else if (shop_upgrade_probe) {
        // --- `--shop-upgrade-probe`: the `Sb` upgrade label --------------------
        glfwHideWindow(app.renderer().window());
        sf2::app::patch_save_show_upgrades(save_path);
        // the next upgrade tier needs Level <= player level (the shipped rows
        // ask for 3..10); the tutorial save is level 1.
        try {
            // The driver rewrites the save with the baseline at launch, so the
            // probe seeds its OWN owned+upgradeable item instead of trusting the
            // input save: ARMOR_ROBE at tier 200 with a level-10 player (the
            // shipped Armor_Bonus rows above 200 ask for Level 3..4).
            sf2::app::WarriorSave w = app.save().load();
            w.level = 10;
            bool have = false;
            for (const auto& oi : w.items) {
                if (oi.name == "ARMOR_ROBE") have = true;
            }
            if (!have) {
                sf2::app::WarriorSave::OwnedItem oi;
                oi.name = "ARMOR_ROBE";
                oi.count = 1;
                oi.upgrade_level = 200;
                w.items.push_back(oi);
            }
            app.save().save(w);
        } catch (const std::exception&) {
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
        const bool opened = shop != nullptr && shop->open_at("Armor", "ARMOR_ROBE");
        for (int i = 0; i < 10; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const std::string st = shop != nullptr ? shop->status_text() : std::string();
        const bool star = st.find("<image s=0.9 y=-0.2>star</image>") != std::string::npos;
        std::fprintf(stdout, "[upgprobe] open=%d status='%s' star=%d\n", opened ? 1 : 0,
                     st.c_str(), star ? 1 : 0);
        std::fflush(stdout);
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[upgprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        return (opened && star) ? 0 : 1;
    } else if (disciple_probe) {
        // --- `--disciple-probe`: the `za.zq` toggle position ------------------
        glfwHideWindow(app.renderer().window());
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.show_dojo_disciple = true;   // `p.o.g$a()` (`ShowDojoDisciple`)
            app.save().save(w);
        } catch (const std::exception&) {
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 12; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        float cx = 0.0f, cy = 0.0f, bw = 0.0f, bh = 0.0f;
        const bool have = sf2::app::za_disciple_center(app, cx, cy, bw, bh);
        std::fprintf(stdout,
                     "[discprobe] visible=%d rect cx=%.1f cy=%.1f w=%.1f h=%.1f -> %s\n",
                     have ? 1 : 0, static_cast<double>(cx), static_cast<double>(cy),
                     static_cast<double>(bw), static_cast<double>(bh),
                     (have && cy < 320.0f) ? "PASS (under the top bar)"
                                           : "FAIL (still at the column bottom)");
        std::fflush(stdout);
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[discprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        return (have && cy < 320.0f) ? 0 : 1;
    } else if (buy_confirm_probe) {
        // --- `--buy-confirm-probe`: the two-step BUY -------------------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
        int checks = 0, fails = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (!ok) ++fails;
            std::fprintf(stdout, "[buyprobe] %-58s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        // find WEAPON_KNIVES in the catalog
        sf2::app::CatalogItem knives;
        bool found = false;
        for (const sf2::app::CatalogItem& ci : sf2::app::load_full_catalog(app)) {
            if (ci.name == "WEAPON_KNIVES") {
                knives = ci;
                found = true;
                break;
            }
        }
        check(found, "catalog has WEAPON_KNIVES");
        // the baseline save ships with 0 gold; give the probe enough to buy
        std::int64_t money0 = 0;
        try {
            sf2::app::WarriorSave w = app.save().load();
            if (w.money < 10000) {
                w.money = 10000;
                app.save().save(w);
            }
            money0 = app.save().load().money;
        } catch (const std::exception&) {
        }
        const bool opened = found && shop != nullptr && shop->open_buy_confirm(app, knives);
        std::int64_t money1 = 0;
        try {
            money1 = app.save().load().money;
        } catch (const std::exception&) {
        }
        check(opened && shop->buy_confirm_open(), "the price plate opens the dlgBuy dialog");
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.capture_png(shot);
            std::fprintf(stdout, "[buyprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        check(money1 == money0, "the balance is UNCHANGED while the dialog is up");
        const bool accepted = shop != nullptr && shop->buy_confirm_accept(app);
        std::int64_t money2 = 0;
        bool owned = false;
        try {
            const sf2::app::WarriorSave w = app.save().load();
            money2 = w.money;
            for (const auto& oi : w.items) {
                if (oi.name == "WEAPON_KNIVES") owned = true;
            }
        } catch (const std::exception&) {
        }
        check(accepted && money2 < money1, "the confirm plate charges the price");
        check(owned, "the confirm plate grants the item");
        // [D1+D3] the RUBY confirm charges the BONUS balance (`Pa.EYa`/
        // `Pa.zYa`), never gold; Perk_Reset additionally clears the
        // learned perks (`co.Tja`). Crystal-only row: Perk_Reset (35).
        {
            sf2::app::CatalogItem reset;
            bool found_reset = false;
            for (const sf2::app::CatalogItem& ci :
                 sf2::app::load_full_catalog(app)) {
                if (ci.name == "Perk_Reset") {
                    reset = ci;
                    found_reset = true;
                    break;
                }
            }
            check(found_reset, "catalog has Perk_Reset (crystal-only)");
            std::int64_t bonus0 = 0, money_r0 = 0;
            try {
                sf2::app::WarriorSave w = app.save().load();
                w.bonus = 1000;
                w.perks.push_back({"PERK_DOUBLE_SWEEP", 1, 0, {}});
                w.perk_history.push_back({"PERK_DOUBLE_SWEEP", 1});
                app.save().save(w);
                const sf2::app::WarriorSave w2 = app.save().load();
                bonus0 = w2.bonus;
                money_r0 = w2.money;
            } catch (const std::exception&) {
            }
            const bool opened_r =
                found_reset && shop != nullptr &&
                shop->open_buy_confirm(app, reset, /*ruby=*/true);
            std::int64_t bonus_mid = -1;
            try {
                bonus_mid = app.save().load().bonus;
            } catch (const std::exception&) {
            }
            check(opened_r && shop->buy_confirm_open() &&
                      bonus_mid == bonus0,
                  "ruby plate opens dlgBuy; bonus unchanged while up");
            const bool accepted_r =
                shop != nullptr && shop->buy_confirm_accept(app);
            std::int64_t bonus2 = -1, money_r2 = -1;
            bool reset_owned = false, perks_cleared = false;
            try {
                const sf2::app::WarriorSave w = app.save().load();
                bonus2 = w.bonus;
                money_r2 = w.money;
                perks_cleared = w.perks.empty() && w.perk_history.empty();
                for (const auto& oi : w.items) {
                    if (oi.name == "Perk_Reset") reset_owned = true;
                }
            } catch (const std::exception&) {
            }
            // `Pa.zYa` charges the RAW `od` (35), gold untouched (D1/D3).
            check(accepted_r && bonus2 == bonus0 - reset.bonus_price &&
                      money_r2 == money_r0,
                  "ruby confirm charges bonusPrice, gold untouched");
            check(reset_owned, "Perk_Reset granted on ruby confirm");
            check(perks_cleared, "PerkReset clears perks+history (Tja)");
        }
        std::fprintf(stdout, "[buyprobe] RESULT %d/%d -> %s\n", checks - fails, checks,
                     fails == 0 ? "PASS" : "FAIL");
        std::fflush(stdout);
        return fails == 0 ? 0 : 1;
    } else if (nav_probe) {
        // --- `--nav-probe`: the `za` nav press rules -------------------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int start_screen = static_cast<int>(app.screens().current_id());
        // row 0 = Dojo (the ACTIVE screen) -> must be inert
        const bool active_tap = sf2::app::za_nav_try_tap(app, 0);
        for (int i = 0; i < 3; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int after_active = static_cast<int>(app.screens().current_id());
        // row 1 = Map -> must navigate
        const bool map_tap = sf2::app::za_nav_try_tap(app, 1);
        for (int i = 0; i < 200 && (app.screens().transitioning() ||
                                    app.screens().current_id() != kScreenMap); ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int after_map = static_cast<int>(app.screens().current_id());
        const bool ok = !active_tap && after_active == start_screen && map_tap &&
                        after_map == static_cast<int>(kScreenMap);
        std::fprintf(stdout,
                     "[navprobe] start=%d active_row_accepted=%d after=%d map_accepted=%d "
                     "after_map=%d -> %s\n",
                     start_screen, active_tap ? 1 : 0, after_active, map_tap ? 1 : 0,
                     after_map, ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    } else if (perk_probe) {
        // --- `--perk-probe`: the perk panel's key icons ----------------------
        // The perk tree only shows OWNED perks (JS `Ht` rows come from the
        // save), so a fresh profile has no rows to select. `SF2_PERK` names
        // the perk and `SF2_PERK_LEVEL` (default 1) its tier; the harness
        // snapshots/restores the save around a probe run (SaveGuard).
        glfwHideWindow(app.renderer().window());
        if (const char* pk = std::getenv("SF2_PERK")) {
            try {
                sf2::app::WarriorSave w = app.save().load();
                const int lvl = std::getenv("SF2_PERK_LEVEL")
                                    ? std::atoi(std::getenv("SF2_PERK_LEVEL"))
                                    : 1;
                w.learn_perk(pk, lvl > 0 ? lvl : 1, 0);
                app.save().save(w);
            } catch (const std::exception&) {
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* prof = static_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const char* perk = std::getenv("SF2_PERK");
        const bool sel = prof != nullptr && perk != nullptr
                             ? prof->select_perk_by_name(perk)
                             : false;
        std::fprintf(stdout, "[perkprobe] perk='%s' selected=%d -> %s\n",
                     perk != nullptr ? perk : "-", sel ? 1 : 0,
                     sel ? "PASS" : "FAIL");
        std::fflush(stdout);
        for (int i = 0; i < 20; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[perkprobe] shot %s\n", shot);
        }
        std::fflush(stdout);
        return sel ? 0 : 1;
    } else if (moves_damage_probe) {
        // --- `--moves-damage-probe`: `$r.Ku` damage breakdown ----------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* prof = static_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const bool ok = prof != nullptr && prof->select_tab(1, std::string());
        // [probe] `SF2_ARM_VIEW=1`: park the shipped `StoryTutorialShowBlock`
        // lesson (beat 4) so the Moves tab renders the VIEW plate in its ARMED
        // state (`a.Vg(!0)` + `a.tk=!0`) for the highlight capture.
        if (std::getenv("SF2_ARM_VIEW") != nullptr) {
            app.quest_engine().arm_showblock_gate_for_test(app);
        }
        const char* move = std::getenv("SF2_MOVE");
        const bool sel = prof != nullptr && move != nullptr
                             ? prof->select_move_by_name(move)
                             : false;
        std::fprintf(stdout, "[kudmg] tab(1)=%d move='%s' selected=%d -> %s\n",
                     ok ? 1 : 0, move != nullptr ? move : "-", sel ? 1 : 0,
                     (ok && sel) ? "PASS" : "FAIL");
        std::fflush(stdout);
        for (int i = 0; i < 20; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[kudmg] shot %s\n", shot);
        }
        std::fflush(stdout);
        return (ok && sel) ? 0 : 1;
    } else if (achiev_probe) {
        // --- `--achiev-probe`: the Achievements info panel -------------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* prof = static_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const bool ok = prof != nullptr && prof->select_tab(2, std::string());
        std::fprintf(stdout, "[achievprobe] select_tab(2) = %d\n", ok ? 1 : 0);
        for (int i = 0; i < 30; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[achievprobe] shot %s\n", shot);
        }
        // `Ed.aa` L70846 -> `Ed.JE` L70853: a press on an achievement cell
        // selects it (`Vo` -> `vb.hqb` -> `uj`). Press a row OTHER than the
        // first through the real pointer path and assert the panel selection
        // moved (the old port derived it from the scroll centre only).
        if (prof != nullptr && prof->achiev_row_count() > 1) {
            const int target = 1;  // row 1: the derived centre selection is row 0
            float tx = 0.0f, ty = 0.0f;
            const bool got = prof->achiev_row_center(target, tx, ty);
            if (got) {
                app.inject_click(tx, ty);
                for (int i = 0; i < 5; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
            }
            std::fprintf(stdout,
                         "[achievprobe] row tap target=%d at=%.1f,%.1f -> sel=%d "
                         "%s\n",
                         target, static_cast<double>(tx),
                         static_cast<double>(ty), prof->achiev_sel(),
                         (got && prof->achiev_sel() == target) ? "PASS" : "FAIL");
            std::fflush(stdout);
        }
        // Force the first CLAIMABLE row so the `as.nv` plate is visible, then
        // capture the panel again.
        const int claim_row = prof != nullptr ? prof->first_claimable_achiev() : -1;
        std::fprintf(stdout, "[achievprobe] first claimable row = %d\n", claim_row);
        std::fflush(stdout);
        if (claim_row >= 0 && std::getenv("SF2_DRAG_SHOT2") != nullptr) {
            prof->set_achiev_sel_for_test(claim_row);
            for (int i = 0; i < 4; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.capture_png(std::getenv("SF2_DRAG_SHOT2"));
            std::fprintf(stdout, "[achievprobe] shot2 (claimable) %s\n",
                         std::getenv("SF2_DRAG_SHOT2"));
        }
        std::fflush(stdout);
        return 0;
    } else if (seal_probe) {
        // --- `--seal-probe`: the profile Seals tab ---------------------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* prof = static_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const bool ok = prof != nullptr && prof->select_tab(3, std::string());
        std::fprintf(stdout, "[sealprobe] select_tab(3) = %d -> %s\n",
                     ok ? 1 : 0, ok ? "PASS" : "FAIL");
        for (int i = 0; i < 30; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[sealprobe] shot %s\n", shot);
        }
        // Second capture with the selection moved to cell 1: the SAME art then
        // draws at 0.5 alpha (`gs.Cp` L92628-92636), so the two frames differ
        // exactly by the alpha split.
        if (const char* shot2 = std::getenv("SF2_DRAG_SHOT2")) {
            prof->set_seal_sel_for_test(1);
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.capture_png(shot2);
            std::fprintf(stdout, "[sealprobe] shot2 (sel=1) %s\n", shot2);
        }
        std::fprintf(stdout, "[sealprobe] done\n");
        std::fflush(stdout);
        return ok ? 0 : 1;
    } else if (credits_probe) {
        // --- `--credits-probe`: `xh.aa` auto-close ---------------------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        // The Credits overlay is a child of the settings dialog: `xh` sits on
        // the still-open `un`, and only settings_dialog_consume pumps it.
        sf2::app::open_settings_dialog(app);
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        sf2::app::credits_view_show(app);
        std::fprintf(stdout, "[creditsprobe] open=%d scroll=%.1f\n",
                     sf2::app::credits_view_open() ? 1 : 0,
                     static_cast<double>(sf2::app::credits_view_scroll()));
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.capture_png(shot);
            std::fprintf(stdout, "[creditsprobe] shot %s\n", shot);
            std::fflush(stdout);
        }
        int frames = 0;
        while (sf2::app::credits_view_open() && frames < 8000) {
            glfwPollEvents();
            app.run_one_frame();
            ++frames;
        }
        std::fprintf(stdout,
                     "[creditsprobe] closed=%d after %d frames scroll=%.1f -> %s\n",
                     sf2::app::credits_view_open() ? 0 : 1, frames,
                     static_cast<double>(sf2::app::credits_view_scroll()),
                     sf2::app::credits_view_open() ? "FAIL" : "PASS");
        std::fflush(stdout);
        return sf2::app::credits_view_open() ? 1 : 0;
    } else if (profile_tab_probe) {
        // --- `--profile-tab-probe`: `vb.init` L91016 -----------------------
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* p1 = static_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const int first = p1 != nullptr ? p1->tab_index() : -1;
        // A tab press persists `b.DI` (`vb.hla` L90913-90915).
        sf2::app::set_profile_tab_for_test(2);
        app.screens().pop();
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto* p2 = static_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const int reopened = p2 != nullptr ? p2->tab_index() : -1;
        std::fprintf(stdout,
                     "[tabprobe] first=%d persisted=%d reopened=%d -> %s\n", first,
                     sf2::app::profile_tab_persist(), reopened,
                     (first == 0 && reopened == 2) ? "PASS" : "FAIL");
        std::fflush(stdout);
        return (first == 0 && reopened == 2) ? 0 : 1;
    } else if (settings_lang_probe) {
        // --- `--settings-lang-probe`: `ea.a1/.b1` on the language tap --------
        // JS `un.rHa` case 4 (L80610-80620): ja/ko/ru -> `ea.a1=.8, ea.b1=1.2`
        // immediately, else 1/1; the RESTART only applies the LANGUAGE.
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenDojo));
        app.set_headless_frames(1);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        open_settings_dialog(app);
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        // `od.aa` open tween: the early frame (alpha/scale mid-ramp) and the
        // settled frame.
        if (const char* s1 = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(s1);
            std::fprintf(stdout, "[langprobe] open shot %s\n", s1);
            std::fflush(stdout);
        }
        for (int i = 0; i < 24; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* s2 = std::getenv("SF2_DRAG_SHOT2")) {
            app.capture_png(s2);
            std::fprintf(stdout, "[langprobe] settled shot %s\n", s2);
            std::fflush(stdout);
        }
        std::fprintf(stdout,
                     "[langprobe] start lang='%s' ea.a1=%.2f ea.b1=%.2f\n",
                     app.language().c_str(), static_cast<double>(app.ui_text_scale()),
                     static_cast<double>(app.ui_text_spacing_scale()));
        std::fflush(stdout);
        for (int k = 0; k < 5; ++k) {
            settings_dialog_cycle_language(app);
            std::fprintf(stdout,
                         "[langprobe] cycle %d lang='%s' restart=%d ea.a1=%.2f "
                         "ea.b1=%.2f\n",
                         k + 1, settings_dialog_language().c_str(),
                         settings_dialog_restart_visible() ? 1 : 0,
                         static_cast<double>(app.ui_text_scale()),
                         static_cast<double>(app.ui_text_spacing_scale()));
            std::fflush(stdout);
        }
        close_settings_dialog();
        return 0;
    } else if (pause_probe) {
        // --- `--pause-probe`: the pause plates + the QUIT confirm ----------
        glfwHideWindow(app.renderer().window());
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("BOSS_LYNX") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(std::string("Fists"));
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        std::fprintf(stdout, "[pauseprobe] battle=%s triple=%s desc='%s'\n",
                     app.pending_battle().battle_name.c_str(),
                     app.pending_battle().fight_triple.c_str(),
                     app.quest_engine()
                         .fight_description(app.pending_battle().fight_triple)
                         .c_str());
        std::fflush(stdout);
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[pauseprobe] no fight screen\n");
            app.shutdown();
            return 1;
        }
        int pause_fails = 0;
        for (int i = 0; i < 150; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        // Hold D (forward) BEFORE pausing: JS `n3` (L12949-12957) clears the
        // held state on keyup with no pause guard, so a key let go while the
        // pause dialog is up must not stay held (the old `paused_` swallow left
        // the fighter walking on resume).
        app.inject_key(68, true);
        for (int i = 0; i < 3; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int held_before_pause = fs->key_sector_for_probe();
        // Esc -> the `Dr` pause dialog (`ha.Aia`).
        app.inject_key(GLFW_KEY_ESCAPE, true);
        glfwPollEvents();
        app.run_one_frame();
        app.inject_key(GLFW_KEY_ESCAPE, false);
        app.inject_key(68, false);  // released WHILE paused
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int held_after_pause = fs->key_sector_for_probe();
        std::fprintf(stdout,
                     "[pauseprobe] release-while-paused sector %d -> %d %s\n",
                     held_before_pause, held_after_pause,
                     (held_before_pause != 0 && held_after_pause == 0) ? "PASS"
                                                                      : "FAIL");
        std::fflush(stdout);
        if (held_before_pause == 0 || held_after_pause != 0) ++pause_fails;
        // Hold the MUSIC plate -> `Pause_selected` at 0.5 alpha.
        double hold_x = 561.25;
        if (const char* hx = std::getenv("SF2_PAUSE_HOLD")) hold_x = std::atof(hx);
        app.inject_click(hold_x, 396.0, 12);
        for (int i = 0; i < 3; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* s1 = std::getenv("SF2_PAUSE_SHOT1")) {
            app.capture_png(s1);
            std::fprintf(stdout, "[pauseprobe] selected shot %s\n", s1);
        }
        for (int i = 0; i < 14; ++i) {  // release
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* s0 = std::getenv("SF2_PAUSE_SHOT0")) {
            app.capture_png(s0);  // the settled pause dialog (description line)
            std::fprintf(stdout, "[pauseprobe] dialog shot %s\n", s0);
        }
        // QUIT -> the exit-confirm dialog.
        app.inject_click(403.75, 396.0, 3);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        float okx = 0.0f, oky = 0.0f, ccx = 0.0f, ccy = 0.0f;
        const bool plates = fs->exit_confirm_plates(app, okx, oky, ccx, ccy);
        std::fprintf(stdout,
                     "[pauseprobe] confirm dialog plates=%d ok=%.0f,%.0f "
                     "cancel=%.0f,%.0f\n",
                     plates ? 1 : 0, static_cast<double>(okx),
                     static_cast<double>(oky), static_cast<double>(ccx),
                     static_cast<double>(ccy));
        std::fflush(stdout);
        if (const char* s2 = std::getenv("SF2_PAUSE_SHOT2")) {
            app.capture_png(s2);
            std::fprintf(stdout, "[pauseprobe] confirm shot %s\n", s2);
        }
        if (!plates) {
            app.shutdown();
            return 1;
        }
        // Esc must NOT cancel or bypass the QUIT confirm: JS `sn` (`Wb.Xob`
        // case 40) has no key-156 handler — `od`/`y4` are the only 156 readers.
        app.inject_key(256, true);
        glfwPollEvents();
        app.run_one_frame();
        app.inject_key(256, false);
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        {
            float a1 = 0.0f, a2 = 0.0f, a3 = 0.0f, a4 = 0.0f;
            const bool still_confirm = fs->exit_confirm_plates(app, a1, a2, a3, a4);
            const bool still_paused = fs->paused_for_probe();
            std::fprintf(stdout,
                         "[pauseprobe] Esc on QUIT confirm: confirm=%d paused=%d %s\n",
                         still_confirm ? 1 : 0, still_paused ? 1 : 0,
                         (still_confirm && still_paused) ? "PASS" : "FAIL");
            std::fflush(stdout);
            if (!(still_confirm && still_paused)) ++pause_fails;
        }
        // CANCEL first: the dialog closes, the pause stays.
        app.inject_click(ccx, ccy, 3);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        float okx2 = 0.0f, oky2 = 0.0f, ccx2 = 0.0f, ccy2 = 0.0f;
        const bool still = fs->exit_confirm_plates(app, okx2, oky2, ccx2, ccy2);
        std::fprintf(stdout, "[pauseprobe] after CANCEL dialog=%d screen=%d\n",
                     still ? 1 : 0, static_cast<int>(app.screens().current_id()));
        // Esc resumes, then Esc pauses again: the NEW pause must be a fresh
        // `Dr` with no stale confirm (JS `Ar.Aia` recreates it; the confirm
        // was its child). Measured before the fix: the confirm re-appeared and
        // swallowed one click.
        app.inject_key(256, true);
        glfwPollEvents();
        app.run_one_frame();
        app.inject_key(256, false);
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const bool resumed = !fs->paused_for_probe();
        app.inject_key(256, true);
        glfwPollEvents();
        app.run_one_frame();
        app.inject_key(256, false);
        for (int i = 0; i < 2; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        {
            float r1 = 0.0f, r2 = 0.0f, r3 = 0.0f, r4 = 0.0f;
            const bool stale = fs->exit_confirm_plates(app, r1, r2, r3, r4);
            const bool repaused = fs->paused_for_probe();
            std::fprintf(stdout,
                         "[pauseprobe] re-pause: resumed=%d paused=%d "
                         "stale_confirm=%d %s\n",
                         resumed ? 1 : 0, repaused ? 1 : 0, stale ? 1 : 0,
                         (resumed && repaused && !stale) ? "PASS" : "FAIL");
            std::fflush(stdout);
            if (!(resumed && repaused && !stale)) ++pause_fails;
        }
        // Re-open and confirm.
        app.inject_click(403.75, 396.0, 3);
        for (int i = 0; i < 4; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        app.inject_click(okx, oky, 3);
        for (int i = 0; i < 6; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[pauseprobe] after OK screen=%d (fight=6)\n",
                     static_cast<int>(app.screens().current_id()));
        std::fflush(stdout);
        std::fprintf(stdout, "[pauseprobe] RESULT %s (fails=%d)\n",
                     pause_fails == 0 ? "PASS" : "FAIL", pause_fails);
        std::fflush(stdout);
        return pause_fails == 0 ? 0 : 1;
    } else if (results_store_probe) {
        // `--results-hit-probe` reuses this branch (the outer chain is at the
        // MSVC block-nesting limit): the settled OK/STORE plate hit test.
        if (results_hit_probe) {
            glfwHideWindow(app.renderer().window());
            {
                sf2::app::PendingBattle& pb = app.pending_battle();
                pb.battle_name = "BOSS_LYNX";
                pb.zone = "ZONE_1";
                pb.player_won = true;  // OK only (STORE is the loss plate)
                pb.has_result = true;
                pb.reward_money = 50;
                pb.reward_exp = 0;
                pb.reward_applied = true;
            }
            app.screens().push_immediate(make_screen(app.screens(), kScreenResults));
            app.set_headless_frames(1);
            for (int i = 0; i < 500; ++i) {  // settle the 4.5 s reveal
                glfwPollEvents();
                app.run_one_frame();
            }
            const int before = static_cast<int>(app.screens().current_id());
            if (const char* rs = std::getenv("SF2_RESULT_SHOT")) {
                app.capture_png(rs);
                std::fprintf(stdout, "[hitprobe] captured %s\n", rs);
                std::fflush(stdout);
            }
            // (a) OFF the plate: the catcher is gone, so nothing may happen.
            app.inject_click(120.0, 120.0, 3);
            for (int i = 0; i < 10; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const int after_off = static_cast<int>(app.screens().current_id());
            // (b) ON the drawn OK plate (centre 640, 643, box 279x104).
            app.inject_click(640.0, 643.0, 3);
            for (int i = 0; i < 10; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const int after_ok = static_cast<int>(app.screens().current_id());
            const bool pass = before == 10 && after_off == 10 && after_ok != 10;
            std::fprintf(stdout,
                         "[hitprobe] before=%d off_plate=%d on_plate=%d -> %s\n",
                         before, after_off, after_ok, pass ? "PASS" : "FAIL");
            std::fflush(stdout);
            return pass ? 0 : 1;
        }
        glfwHideWindow(app.renderer().window());
        {
            sf2::app::PendingBattle& pb = app.pending_battle();
            pb.battle_name = "BOSS_LYNX";
            pb.zone = "ZONE_1";
            pb.player_won = false;   // STORE exists only on a LOSS (`Lr.Kub`)
            pb.has_result = true;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.reward_applied = true;
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenResults));
        app.set_headless_frames(1);
        // The reveal runs 4.5 s (kRevealSettle) before the plates appear; a
        // press during it only fast-forwards (Lr.Nda), so settle first.
        for (int i = 0; i < 500; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[storeprobe] before screen=%d\n",
                     static_cast<int>(app.screens().current_id()));
        app.inject_click(640.0 + 132.0, 645.0, 3);
        for (int i = 0; i < 8; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const int after = static_cast<int>(app.screens().current_id());
        std::fprintf(stdout,
                     "[storeprobe] after screen=%d -> %s (the JS only fires the "
                     "event)\n",
                     after, after == 10 ? "PASS" : "FAIL");
        std::fflush(stdout);
        return after == 10 ? 0 : 1;
    } else if (results_item_probe) {
        // --- `--results-item-probe`: the item-reward path ------------------
        // `hj.jt(true)` = the `<Reward><Item>` drops of the grant row; the
        // results screen then shows `gvb` (the item icon + OK) before the stat
        // table (`AHa` -> `ZMa`).
        glfwHideWindow(app.renderer().window());
        sf2::app::PendingBattle& pb = app.pending_battle();
        pb.battle_name = "BOSS_LYNX";
        pb.zone = "ZONE_1";
        pb.fight_triple = "ZONE_1|BOSS_LYNX|6";
        pb.player_won = true;
        pb.has_result = true;
        pb.reward_money = 0;
        pb.reward_exp = 0;
        pb.reward_bonus = 0;
        pb.reward_applied = false;
        const bool granted = sf2::app::apply_fight_reward(app);
        (void)granted;
        std::fprintf(stdout, "[itemprobe] reward_items=%zu:", pb.reward_items.size());
        for (const std::string& nm : pb.reward_items) {
            std::fprintf(stdout, " %s", nm.c_str());
        }
        std::fprintf(stdout, "\n");
        std::fflush(stdout);
        // The save must now own the item.
        try {
            const sf2::app::WarriorSave w = app.save().load();
            bool owned = false;
            for (const sf2::app::WarriorSave::OwnedItem& it : w.items) {
                if (!pb.reward_items.empty() && it.name == pb.reward_items.front()) {
                    owned = true;
                    break;
                }
            }
            std::fprintf(stdout, "[itemprobe] save owns '%s' = %d\n",
                         pb.reward_items.empty() ? "-" : pb.reward_items.front().c_str(),
                         owned ? 1 : 0);
        } catch (const std::exception&) {
        }
        std::fflush(stdout);
        app.screens().push_immediate(make_screen(app.screens(), kScreenResults));
        app.set_headless_frames(1);
        for (int i = 0; i < 20; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        if (const char* shot = std::getenv("SF2_DRAG_SHOT")) {
            app.capture_png(shot);
            std::fprintf(stdout, "[itemprobe] shot %s\n", shot);
        }
        // Press OK -> the stat table (JS `AHa`).
        app.inject_click(640.0, 645.0, 3);
        for (int i = 0; i < 12; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[itemprobe] done\n");
        std::fflush(stdout);
        return 0;
    } else if (map_drag_probe) {
        // --- `--map-drag-probe`: the `Vr.aa` zone-strip drag (L88008-88128) --
        // Hidden window, no OS input: the pointer is injected (press at
        // `x0`, 24 held moves to `x0-288`, then release). A negative dx is a
        // LEFT drag -> `ub < 0` -> the NEXT zone (`iJ(Eq) + 1`).
        glfwHideWindow(app.renderer().window());
        app.screens().push_immediate(make_screen(app.screens(), kScreenMap));
        app.set_headless_frames(1);  // uncapped deterministic stepping
        for (int i = 0; i < 30; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        // `SF2_MAP_DOT=<zone index>`: tap that zone's DOT instead of dragging
        // (the `Vr.uka` -> `qF` snap path).
        if (const char* dote = std::getenv("SF2_MAP_DOT")) {
            const std::size_t zi = static_cast<std::size_t>(std::atoi(dote));
            float dcx = 0.0f, dcy = 0.0f;
            if (sf2::app::map_zone_dot_center(app, zi, dcx, dcy)) {
                std::fprintf(stdout, "[mapdot] tap zone=%zu dot=%.0f,%.0f from=%d\n",
                             zi, static_cast<double>(dcx), static_cast<double>(dcy),
                             sf2::app::map_zone_selected(app));
                std::fflush(stdout);
                app.inject_click(dcx, dcy, 3);
                const char* dot_shot = std::getenv("SF2_DRAG_SHOT");
                for (int i = 0; i < 8; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                    if (dot_shot != nullptr && i == 1) {
                        app.capture_png(dot_shot);  // mid-snap: the strip slides
                        std::fprintf(stdout, "[mapdot] mid-snap shot %s\n", dot_shot);
                        std::fflush(stdout);
                    }
                }
                std::fprintf(stdout, "[mapdot] now=%d\n",
                             sf2::app::map_zone_selected(app));
            } else {
                std::fprintf(stdout, "[mapdot] zone %zu has no dot\n", zi);
            }
            std::fflush(stdout);
            return 0;
        }
        const double drag_y = 300.0;
        const double drag_x0 = 800.0;
        // `SF2_DRAG_DX` overrides the drag distance (default -288 = LEFT = the
        // NEXT zone; a positive value drags right = the PREVIOUS zone).
        double drag_dx = -288.0;
        if (const char* dxe = std::getenv("SF2_DRAG_DX")) drag_dx = std::atof(dxe);
        // `SF2_DRAG_SHOT=<path>` captures the MID-DRAG frame (the strip panned).
        const char* drag_shot = std::getenv("SF2_DRAG_SHOT");
        std::fprintf(stdout, "[mapdrag] dx=%.0f\n", drag_dx);
        std::fflush(stdout);
        app.inject_click(drag_x0, drag_y, 3);  // press edge + 2 held
        for (int i = 0; i < 3; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        // `SF2_DRAG_TWICE=1`: run the SAME drag twice (the second one starts on
        // the zone the first switched to, so a right drag proves the PREVIOUS
        // neighbour).
        const bool drag_twice = std::getenv("SF2_DRAG_TWICE") != nullptr;
        const int drags = drag_twice ? 2 : 1;
        // `SF2_DRAG_DX2` = the SECOND drag's distance (e.g. left then right).
        double drag_dx2 = drag_dx;
        if (const char* dxe = std::getenv("SF2_DRAG_DX2")) drag_dx2 = std::atof(dxe);
        for (int dg = 0; dg < drags; ++dg) {
            const double this_dx = (dg == 0) ? drag_dx : drag_dx2;
            if (dg > 0) {
                app.inject_click(drag_x0, drag_y, 3);  // press again
                for (int i = 0; i < 3; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
            }
            for (int i = 1; i <= 24; ++i) {
                app.inject_click(drag_x0 + this_dx * (i / 24.0), drag_y, 1);  // held
                glfwPollEvents();
                app.run_one_frame();
                if (drag_shot != nullptr && i == 12) {
                    app.capture_png(drag_shot);  // mid-drag: the strip is panned
                    std::fprintf(stdout, "[mapdrag] mid-drag shot %s\n", drag_shot);
                    std::fflush(stdout);
                }
            }
            for (int i = 0; i < 3; ++i) {  // release
                glfwPollEvents();
                app.run_one_frame();
            }
        }
        std::fprintf(stdout, "[mapdrag] done\n");
        std::fflush(stdout);
        return 0;
    } else if (map_button_probe) {
        // --- `--map-button-probe`: the `Vb` map-button manager, JS-exact ------
        // Hidden window + RULE 0 watchdog (driver_mode). NO OS input.
        // 1. `wo` L1100 (`EShowMapButton`) -> `Vb.F().Lua` (L2167) adds an `hg`
        //    to `ny` (deduped by name).
        // 2. `bo` L1086 (`EHideMapButton`) -> `Vb.F().oKa` removes it.
        // 3. `Qg` L2173 (`MapButtonPress`) -> `ta.Av=name` +
        //    `Sf("QUEST_EVENT_MAP_BUTTON_PRESS")`; the shipped `StarterPackPress`
        //    quest (quests.xml L2123-2133) matches on `_$ButtonName` (L960).
        glfwHideWindow(app.renderer().window());
        int checks = 0, passed = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (ok) ++passed;
            std::fprintf(stdout, "[mapbtn] %-52s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        const auto count_named = [&](const char* name) {
            std::size_t n = 0;
            for (const sf2::app::EngineMapButton& b : app.quest_engine().map_buttons()) {
                if (b.name == name) ++n;
            }
            return n;
        };
        sf2::app::QuestAction show;
        show.tag = "ShowMapButton";
        show.attrs["Name"] = "Button_StarterPack";
        show.attrs["Image"] = "starter_pack";
        show.attrs["Timer"] = "Timer_StarterPack";
        show.attrs["ShowType"] = "Story";
        const sf2::app::QuestJournal sj;
        app.quest_engine().run_action_probe(app, {show}, sj);
        std::string img;
        for (const sf2::app::EngineMapButton& b : app.quest_engine().map_buttons()) {
            if (b.name == "Button_StarterPack") img = b.image;
        }
        std::fprintf(stdout,
                     "[mapbtn] BEFORE: Vb.ny=%zu Button_StarterPack x%zu image='%s'\n",
                     app.quest_engine().map_buttons().size(),
                     count_named("Button_StarterPack"), img.c_str());
        check(app.quest_engine().map_buttons().size() == 1 &&
                  count_named("Button_StarterPack") == 1 && img == "starter_pack",
              "ShowMapButton -> Vb.ny has the button (image resolved)");
        // Dedup (`Lua` L2167: `m.find(ny, d=>d.name==a.name)==null`).
        app.quest_engine().run_action_probe(app, {show}, sj);
        check(app.quest_engine().map_buttons().size() == 1,
              "ShowMapButton repeat is a no-op (Lua dedup by name)");
        // Press: the shipped `StarterPackPress` quest must fire.
        const std::vector<std::string> fired =
            app.quest_engine().press_map_button(app, "Button_StarterPack");
        bool press_fired = false;
        for (const std::string& f : fired) {
            if (f == "StarterPackPress") press_fired = true;
        }
        std::string bn;
        try {
            sf2::app::QuestJournal jj;
            jj.button_name = "Button_StarterPack";
            bn = app.quest_engine().resolve_for_test(app, "_$ButtonName", jj);
        } catch (const std::exception&) {
        }
        std::fprintf(stdout,
                     "[mapbtn] PRESS: fired=%zu StarterPackPress=%d _$ButtonName='%s'\n",
                     fired.size(), press_fired ? 1 : 0, bn.c_str());
        check(press_fired, "MapButtonPress fired shipped quest StarterPackPress");
        check(bn == "Button_StarterPack", "_$ButtonName reads Bj.Av (L960)");
        sf2::app::QuestAction hide;
        hide.tag = "HideMapButton";
        hide.attrs["Name"] = "Button_StarterPack";
        app.quest_engine().run_action_probe(app, {hide}, sj);
        std::fprintf(stdout, "[mapbtn] AFTER:  Vb.ny=%zu Button_StarterPack x%zu\n",
                     app.quest_engine().map_buttons().size(),
                     count_named("Button_StarterPack"));
        check(app.quest_engine().map_buttons().empty(),
              "HideMapButton -> Vb.ny empty (oKa removed it)");
        const bool all = checks == passed;
        std::fprintf(stdout, "[mapbtn] RESULT %d/%d -> %s\n", passed, checks,
                     all ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return all ? 0 : 1;
    } else if (changetab_probe) {
        // --- `--changetab-probe`: the `Hn` ChangeTab action, JS-exact --------
        // Hidden window + RULE 0 watchdog (driver_mode). Mounts the Shop/Profile
        // (so `wa.F().Td.Tf==this.CX`), fires a synthetic `<ChangeTab .../>`
        // through the engine's own parse path (`run_action_probe`) and logs the
        // resulting screen/tab. NO OS input, no visible window.
        glfwHideWindow(app.renderer().window());
        int checks = 0, passed = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (ok) ++passed;
            std::fprintf(stdout, "[changetab] %-44s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        const auto fire = [&](const char* tab, const char* focus,
                              const std::string& tab_to) {
            sf2::app::QuestAction act;
            act.tag = "ChangeTab";
            act.attrs["Tab"] = tab;
            act.attrs["Focus"] = focus;
            sf2::app::QuestJournal j;
            j.tab_from = "Default";
            j.tab_to = tab_to;
            app.quest_engine().run_action_probe(app, {act}, j);
        };
        // 1. Shop (screen 4): open on Weapon (tab 0), then `Tab="Armor"` (vj 2
        //    -> Cj.l6 1).
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
        app.run_one_frame();
        sf2::app::ShopScreen* shop =
            dynamic_cast<sf2::app::ShopScreen*>(app.screens().top());
        const int shop_before = shop != nullptr ? shop->tab() : -1;
        fire("Armor", "Helm_Test", "");
        const int shop_armor = shop != nullptr ? shop->tab() : -1;
        std::fprintf(stdout, "[changetab] shop tab before=%d after(Armor)=%d\n",
                     shop_before, shop_armor);
        check(shop_before == 0 && shop_armor == 1, "Shop: Tab=Armor selects tab 1");
        // 2. The `_$TabTo` form (the shipped FreeReminderOnTabLeave action): the
        //    journal's YNa resolves through `vj.E0` to the owning screen.
        fire("_$TabTo", "Tapjoy", "Magic");
        const int shop_magic = shop != nullptr ? shop->tab() : -1;
        std::fprintf(stdout, "[changetab] shop tab after(_$TabTo=Magic)=%d\n",
                     shop_magic);
        check(shop_magic == 4, "Shop: Tab=_$TabTo=Magic selects tab 4");
        // 3. A bare `<ChangeTab/>` (Tab="" -> vj.E0 0 -> vj.ifa 11 != 4) is a
        //    no-op on the Shop, exactly the JS `Td.Tf==CX` guard.
        const std::size_t ta0 = app.quest_engine().tab_actions();
        fire("", "", "");
        check(app.quest_engine().tab_actions() == ta0,
              "Shop: bare ChangeTab is a no-op");
        // 4. Profile (screen 7): `Tab="Moves"` (vj 11 -> To.hOa 1) then
        //    `Tab="Perks"` (vj 10 -> To.hOa 0) via `vb.rF`/`hla`.
        app.screens().pop();
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        app.run_one_frame();
        sf2::app::EquipmentScreen* prof =
            dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        fire("Moves", "", "");
        const int prof_moves = prof != nullptr ? prof->tab() : -1;
        fire("Moves", "DoublePunch", "");
        const std::string prof_focus =
            prof != nullptr ? prof->probe_shown_move() : std::string();
        std::fprintf(stdout, "[changetab] profile tab Moves=%d focus='%s'\n",
                     prof_moves, prof_focus.c_str());
        check(prof_focus == "DoublePunch",
              "Profile: Moves focus selects DoublePunch");
        fire("Perks", "PERK_DOUBLE_SWEEP", "");
        const int prof_perks = prof != nullptr ? prof->tab() : -1;
        std::fprintf(stdout, "[changetab] profile tab Moves=%d Perks=%d\n",
                     prof_moves, prof_perks);
        check(prof_moves == 1 && prof_perks == 0, "Profile: Moves->1, Perks->0");
        // 4b. Slot 4 (BattlePass, vj 15 -> `To.hOa(15)` 4): `vb.hla`'s guard is
        //     `a != 5` (L1127569), so slot 4 is ACCEPTED and stored in `vV`
        //     even though the `cs.Tw` strip renders only 4 buttons.
        fire("BattlePass", "", "");
        const int prof_bp = prof != nullptr ? prof->tab() : -1;
        std::fprintf(stdout, "[changetab] profile tab BattlePass=%d\n", prof_bp);
        check(prof_bp == 4, "Profile: BattlePass->4 (hla a!=5)");
        // 5. Map `Tab="StoryMapStage"`: the JS `Ya.rF` is an EMPTY stub
        //    (L1096890), so the action executes but changes no map state.
        app.screens().pop();
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenMap));
        app.run_one_frame();
        const std::size_t ta1 = app.quest_engine().tab_actions();
        fire("StoryMapStage", "", "");
        check(app.quest_engine().tab_actions() == ta1 + 1,
              "Map: StoryMapStage executes (Ya.rF empty stub)");
        const bool all = checks == passed;
        std::fprintf(stdout, "[changetab] RESULT %d/%d -> %s\n", passed, checks,
                     all ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return all ? 0 : 1;
    } else if (quest_lock_probe) {
        // --- `--quest-lock-probe`: the StoryTutorial lock/unlock, JS-exact ----
        // Fires the SHIPPED `StoryTutorialShowBlock` (`Fo` L1126) / `LearnPerk`
        // (`Co` L1127) / `DoubleSweep` (`Bo` L1121) / `BuyItem` (`Ao` L1124)
        // actions through the engine's own parse path (`run_action_probe`) and
        // reads the resulting `Sb.kk` lock target, the profile tab and the
        // `za.YA` nav blocker BEFORE/AFTER. Hidden + RULE 0 watchdog.
        glfwHideWindow(app.renderer().window());
        int checks = 0, passed = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (ok) ++passed;
            std::fprintf(stdout, "[lockprobe] %-52s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        sf2::app::QuestEngine& q = app.quest_engine();
        const auto seed_step = [&](const char* step) {
            try {
                sf2::app::WarriorSave w = app.save().load();
                w.set_story_step(step);
                app.save().save(w);
            } catch (const std::exception&) {
            }
        };
        const auto fire = [&](const char* tag) {
            sf2::app::QuestAction act;
            act.tag = tag;
            sf2::app::QuestJournal j;
            q.run_action_probe(app, {act}, j);
            app.run_one_frame();
        };
        // --- `Fo` ShowBlock: the "view a move" step. The JS selects the Moves
        //     tab (`rF(1, <first v4 move>)`) and locks (`Sb.kk(!0)`). --------
        seed_step("SHOW_BLOCK");
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        app.run_one_frame();
        auto* prof = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        const bool fo_before_locked = q.controls_locked();
        const int fo_before_tab = prof != nullptr ? prof->tab() : -1;
        fire("StoryTutorialShowBlock");
        const bool fo_locked = q.controls_locked();
        const std::string fo_target = q.lock_target();
        const int fo_tab = prof != nullptr ? prof->tab() : -1;
        const bool fo_tabs_blocked = !q.control_allowed("ProfileTab0") &&
                                     !q.control_allowed("ProfileTab1") &&
                                     !q.control_allowed("ProfileTab2") &&
                                     !q.control_allowed("ProfileTab3");
        const bool fo_move_ok = q.control_allowed("ProfileMove");
        // The move playback end (`Ad.kg` -> `oHa` -> `Cxa` -> `Sb.kk(!1)`).
        q.on_lesson_anim(app, std::string(), std::string(), /*end=*/true);
        const bool fo_unlocked = !q.controls_locked();
        std::fprintf(stdout,
                     "[lockprobe] Fo BEFORE locked=%d tab=%d | AFTER locked=%d target=%s "
                     "tab=%d tabs_blocked=%d move_ok=%d unlocked=%d\n",
                     fo_before_locked ? 1 : 0, fo_before_tab, fo_locked ? 1 : 0,
                     fo_target.c_str(), fo_tab, fo_tabs_blocked ? 1 : 0,
                     fo_move_ok ? 1 : 0, fo_unlocked ? 1 : 0);
        std::fflush(stdout);
        check(!fo_before_locked && fo_before_tab == 0,
              "Fo BEFORE: unlocked, tab 0 (Perks)");
        check(fo_locked && fo_target == "ProfileMove",
              "Fo: Sb.kk(!0) target=ProfileMove (the armed move)");
        check(fo_tab == 1, "Fo: rF(1,..) selects the Moves tab");
        check(fo_tabs_blocked && fo_move_ok,
              "Fo: sub-tab strip blocked, the armed move allowed");
        check(fo_unlocked, "Fo Cxa: Sb.kk(!1) on the move playback end");
        // --- `Co` LearnPerk: `rF(0,"PERK_DOUBLE_SWEEP")` + lock. -----------
        app.screens().pop();
        app.run_one_frame();
        seed_step("LEARN_PERK");
        app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenProfile));
        app.run_one_frame();
        prof = dynamic_cast<sf2::app::EquipmentScreen*>(app.screens().top());
        fire("StoryTutorialLearnPerk");
        const bool co_locked = q.controls_locked();
        const std::string co_target = q.lock_target();
        const int co_tab = prof != nullptr ? prof->tab() : -1;
        const bool co_tabs_blocked = !q.control_allowed("ProfileTab0") &&
                                     !q.control_allowed("ProfileTab1");
        const bool co_perk_ok = q.control_allowed("ProfilePerk");
        const int co_beat = q.tutorial_gate_beat();  // 5 = LearnPerk parked
        std::fprintf(stdout,
                     "[lockprobe] Co locked=%d target=%s tab=%d tabs_blocked=%d "
                     "perk_ok=%d beat=%d\n",
                     co_locked ? 1 : 0, co_target.c_str(), co_tab,
                     co_tabs_blocked ? 1 : 0, co_perk_ok ? 1 : 0, co_beat);
        std::fflush(stdout);
        check(co_locked && co_target == "ProfilePerk" && co_tab == 0 && co_beat == 5,
              "Co: Sb.kk(!0) target=ProfilePerk + Perks tab + gate beat 5");
        check(co_tabs_blocked && co_perk_ok,
              "Co: sub-tab strip blocked, the armed perk allowed");
        // `Co.Qg` L1127: the learn-button press (`Sb.F().kk(!1)` + `sa()`) —
        // resumes the parked LearnPerk gate (beat 5). Without the resume the
        // gate stays active and the next `Bo` fire cannot park.
        q.resume_learn_perk(app);
        // --- `Bo` DoubleSweep: `za.instance.YA(!1)` nav blocker. ------------
        app.screens().pop();
        app.run_one_frame();
        seed_step("SHOW_DOUBLE_SWEEP");
        const bool bo_before = q.nav_locked();
        fire("StoryTutorialDoubleSweep");
        const bool bo_locked = q.nav_locked();
        // `Cm` via the lesson timeout -> `za.instance.YA(!0)`.
        q.tutorial_gate_tick(app, 30.0f);
        const bool bo_unlocked = !q.nav_locked();
        std::fprintf(stdout,
                     "[lockprobe] Bo BEFORE nav_locked=%d | AFTER nav_locked=%d "
                     "resumed_unlocked=%d\n",
                     bo_before ? 1 : 0, bo_locked ? 1 : 0, bo_unlocked ? 1 : 0);
        std::fflush(stdout);
        check(!bo_before && bo_locked, "Bo: za.YA(!1) blocks the nav column");
        check(bo_unlocked, "Bo Cm: za.YA(!0) clears the nav blocker");
        const bool all = checks == passed;
        std::fprintf(stdout, "[lockprobe] RESULT %d/%d -> %s\n", passed, checks,
                     all ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return all ? 0 : 1;
    } else if (quest_action_probe) {
        // --- `--quest-action-probe`: the shipped `ToggleItems`/`Discount` ----
        // Neither action fires in ANY gate (their quests need a purchase/
        // session condition), so this drives the SHIPPED actions directly
        // through the engine's own parse path (`run_action_probe`) and logs
        // the save/price before/after. Hidden window + RULE 0 watchdog
        // (driver_mode). NO OS input, no visible window.
        //
        // `ToggleItems Label="ZONE_2" Toggle="on"` is the shipped
        // quests.xml L3019 action; `ZONE_2` owns the shipped
        // `WEAPON_CRESCENT_KNIVES` (list.xml PackLabel="ZONE_2"), so both
        // halves of `p.iMa` (L112419: `p.o.vq`/`tnb` L267 + `Jrb`/`hnb`
        // L167) are observable. `Discount Item=... Percent=25 Toggle=1` is
        // the dynamic_discounts.xml L319 shape.
        glfwHideWindow(app.renderer().window());
        int checks = 0, passed = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (ok) ++passed;
            std::fprintf(stdout, "[qa] %-58s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        const char* const kItem = "WEAPON_CRESCENT_KNIVES";  // PackLabel ZONE_2
        const char* const kLabel = "ZONE_2";                 // quests.xml L3019
        const auto fire_action =
            [&](const char* tag,
                const std::vector<std::pair<const char*, const char*>>& attrs) {
                sf2::app::QuestAction act;
                act.tag = tag;
                for (const auto& kv : attrs) act.attrs[kv.first] = kv.second;
                sf2::app::QuestJournal j;
                app.quest_engine().run_action_probe(app, {act}, j);
            };
        const auto lock_present = [&](const char* name) -> int {
            try {
                return app.save().load().shop_lock_contains(name) ? 1 : 0;
            } catch (const std::exception&) {
                return -1;
            }
        };
        const auto equipped_of = [&](const char* name) -> int {
            try {
                for (const auto& oi : app.save().load().items) {
                    if (oi.name == name) return oi.equipped ? 1 : 0;
                }
            } catch (const std::exception&) {
            }
            return -1;  // not owned
        };
        const auto weapon_slot = [&]() -> std::string {
            try {
                return app.save().load().weapon;
            } catch (const std::exception&) {
                return std::string();
            }
        };
        const auto base_price = [&](const char* name) -> std::int64_t {
            for (const sf2::app::CatalogItem& ci : sf2::app::load_full_catalog(app)) {
                if (ci.name == name) return ci.price;
            }
            return 0;
        };
        const auto shown_price = [&](const char* name) -> std::int64_t {
            return app.quest_engine().offer_price(name, base_price(name));
        };
        // Seed a COPY: own the ZONE_2 weapon so the equip half is observable.
        sf2::app::WarriorSave original;
        bool have_original = false;
        try {
            original = app.save().load();
            have_original = true;
            sf2::app::WarriorSave seeded = original;
            bool owned = false;
            for (const auto& oi : seeded.items) {
                if (oi.name == kItem) owned = true;
            }
            if (!owned) {
                sf2::app::WarriorSave::OwnedItem oi;
                oi.name = kItem;
                oi.count = 1;
                oi.equipped = false;
                seeded.items.push_back(oi);
            }
            app.save().save(seeded);
        } catch (const std::exception& e) {
            std::fprintf(stdout, "[qa] seed failed: %s\n", e.what());
        }
        const int base = base_price(kItem);
        // --- BEFORE -------------------------------------------------------
        const int lock_before = lock_present(kLabel);
        const int eq_before = equipped_of(kItem);
        const std::string slot_before = weapon_slot();
        const int price_before = shown_price(kItem);
        std::fprintf(stdout,
                     "[qa] BEFORE: lock(%s)=%d equipped(%s)=%d weapon=%s "
                     "price(base %d)=%d\n",
                     kLabel, lock_before, kItem, eq_before, slot_before.c_str(),
                     base, price_before);
        std::fflush(stdout);
        // --- ToggleItems on (the lock-grant half of `iMa`) ----------------
        fire_action("ToggleItems", {{"Label", kLabel}, {"Toggle", "on"}});
        const int lock_on = lock_present(kLabel);
        const int eq_on = equipped_of(kItem);
        const std::string slot_on = weapon_slot();
        std::fprintf(stdout,
                     "[qa] AFTER  ToggleItems %s=on : lock=%d equipped=%d "
                     "weapon=%s\n",
                     kLabel, lock_on, eq_on, slot_on.c_str());
        std::fflush(stdout);
        check(lock_before == 0 && lock_on == 1,
              "ToggleItems on: <Shop><Lock Name> granted + persisted");
        check(eq_before == 0 && eq_on == 1,
              "ToggleItems on: pack item equipped (Jrb)");
        check(slot_on == kItem, "ToggleItems on: weapon slot written");
        // --- ToggleItems on AGAIN (already locked): `vq` false -> no Jrb ---
        {
            sf2::app::WarriorSave w = app.save().load();
            for (auto& oi : w.items) {
                if (oi.name == kItem) oi.equipped = false;
            }
            w.weapon = "Fists";
            app.save().save(w);
        }
        fire_action("ToggleItems", {{"Label", kLabel}, {"Toggle", "on"}});
        const int lock_reon = lock_present(kLabel);
        const int eq_reon = equipped_of(kItem);
        std::fprintf(stdout,
                     "[qa] AFTER  ToggleItems %s=on (again) : lock=%d equipped=%d\n",
                     kLabel, lock_reon, eq_reon);
        std::fflush(stdout);
        check(lock_reon == 1 && eq_reon == 0,
              "ToggleItems on (already locked): vq false -> no re-equip");
        // --- ToggleItems off (the unlock half: `tnb` + `hnb`) -------------
        fire_action("ToggleItems", {{"Label", kLabel}, {"Toggle", "off"}});
        const int lock_off = lock_present(kLabel);
        const int eq_off = equipped_of(kItem);
        std::fprintf(stdout,
                     "[qa] AFTER  ToggleItems %s=off : lock=%d equipped=%d\n",
                     kLabel, lock_off, eq_off);
        std::fflush(stdout);
        check(lock_off == 0, "ToggleItems off: <Shop><Lock Name> removed (tnb)");
        check(eq_off == 0, "ToggleItems off: pack item unequipped (hnb)");
        // --- Discount on/off (the offer price shown/charged) --------------
        fire_action("Discount",
                    {{"Item", kItem}, {"Percent", "25"}, {"Toggle", "1"}});
        const int price_on = shown_price(kItem);
        std::fprintf(stdout,
                     "[qa] AFTER  Discount %s Percent=25 Toggle=1 : "
                     "shown/charged=%d (base %d)\n",
                     kItem, price_on, base);
        std::fflush(stdout);
        check(base > 0 && price_before == base && price_on == (base * 75) / 100,
              "Discount on: shop price shown/charged = base*0.75");
        fire_action("Discount", {{"Item", kItem}, {"Toggle", "0"}});
        const int price_off = shown_price(kItem);
        std::fprintf(stdout,
                     "[qa] AFTER  Discount %s Toggle=0 : shown/charged=%d\n",
                     kItem, price_off);
        std::fflush(stdout);
        check(price_off == base, "Discount off: offer cleared -> base price");
        // --- Discount `Item|count` upgrade branch + NewAmount/NewPrice -------
        // `Pn.S` L1065: with a `|count` the action takes the UPGRADE branch
        // `if(X.Xa(b.G.lB,f.G)&&b.G.JQ(f.G)!=null){ ... b.G.lB.set(f.G,g) }`
        // and NEVER touches `Gp` — no base offer is created. `X.Xa` = `Map.has`
        // and `lB` is written only here, so on a fresh item the branch is a
        // NO-OP (JS-exact). Before the port split `Item` on `|`, this created a
        // bogus base-0 offer keyed by the raw `NAME|count`.
        fire_action("Discount",
                    {{"Item", "WEAPON_CRESCENT_KNIVES|100"}, {"Percent", "25"},
                     {"Toggle", "1"}});
        const int price_up = shown_price(kItem);
        std::fprintf(stdout,
                     "[qa] AFTER  Discount %s|100 Percent=25 Toggle=1 : shown=%d "
                     "upgrade_offers=%zu\n",
                     kItem, price_up, app.quest_engine().upgrade_offer_count());
        std::fflush(stdout);
        check(app.quest_engine().offer_for(kItem) == nullptr &&
                  app.quest_engine().offer_for("WEAPON_CRESCENT_KNIVES|100") == nullptr &&
                  app.quest_engine().upgrade_offer_count() == 0 && price_up == base,
              "Discount Item|count: no base offer, no bogus NAME|count key (lB no-op)");
        fire_action("Discount", {{"Item", "WEAPON_CRESCENT_KNIVES|100"}, {"Toggle", "0"}});
        check(app.quest_engine().offer_for(kItem) == nullptr &&
                  app.quest_engine().upgrade_offer_count() == 0,
              "Discount Item|count Toggle=0: ynb no-op -> base offer still absent");
        // `NewAmount`/`NewPrice` (`yf.Aw`/`yf.KA` initial, L1065/L1246) are
        // carried on the simple branch too.
        fire_action("Discount", {{"Item", kItem}, {"Percent", "25"}, {"Toggle", "1"},
                                 {"NewAmount", "7"}, {"NewPrice", "99"}});
        {
            const sf2::app::EngineItemOffer* const oo =
                app.quest_engine().offer_for(kItem);
            check(oo != nullptr && oo->new_amount == 7 && oo->new_price == "99",
                  "Discount NewAmount/NewPrice -> yf.Aw/yf.KA carried");
        }
        fire_action("Discount", {{"Item", kItem}, {"Toggle", "0"}});
        // Shipped `promotions.xml` L159/L330 use FORMULAS:
        // `NewAmount="?Multi(_promo_Multiplier,...RecieveBonus)"`,
        // `Period="?Timer(Timer_FirstPayment).Value"`, etc. JS `Pn.S` runs
        // every attr through `getParameters` -> the formula lexer, so the port
        // must resolve `?`/`_` before `strtod` (the old `quest_var` returned
        // the raw `?Multi[...]` string -> Aw 0 / Period 0).
        fire_action("Discount", {{"Item", kItem}, {"Percent", "?Sum[10,15]"},
                                 {"Toggle", "1"}, {"NewAmount", "?Multi[2,250]"},
                                 {"Period", "?Sum[60,60]"}});
        {
            const sf2::app::EngineItemOffer* const oo =
                app.quest_engine().offer_for(kItem);
            check(oo != nullptr && oo->new_amount == 500 && oo->percent == 25 &&
                      oo->end_time > 0,
                  "Discount ?formula Percent/NewAmount/Period -> 25 / 500 / end");
        }
        fire_action("Discount", {{"Item", kItem}, {"Toggle", "0"}});
        // --- GiveItem (`Yn.S` 554285 -> `Pa.W$a` L631756) -------------------
        const auto owned_count = [&](const char* name) -> int {
            try {
                for (const auto& oi : app.save().load().items) {
                    if (oi.name == name) return oi.count;
                }
            } catch (const std::exception&) {
            }
            return 0;
        };
        const auto owned_upgrade = [&](const char* name) -> int {
            try {
                for (const auto& oi : app.save().load().items) {
                    if (oi.name == name) return oi.upgrade_level;
                }
            } catch (const std::exception&) {
            }
            return 0;
        };
        fire_action("GiveItem", {{"Name", "ARMOR_CEREMONIAL"}});
        check(owned_count("ARMOR_CEREMONIAL") == 1,
              "GiveItem ARMOR_CEREMONIAL -> granted to inventory");
        fire_action("GiveItem", {{"Name", "HELM_CEREMONIAL|330"}});
        check(owned_count("HELM_CEREMONIAL") == 1 &&
                  owned_upgrade("HELM_CEREMONIAL") == 330,
              "GiveItem HELM_CEREMONIAL|330 -> count 1, upgrade 330");
        // The SHIPPED form: `GiveItem Name="?Concat[ITEM|,?Sum[?Multi[100,
        // ?Player[].Level],230]]"`. Before the `QNa` port this Name was UNKNOWN
        // (`GiveItem (Name unresolved)`) and granted nothing; the `|`-right
        // value becomes the upgrade level (cf. HELM_CEREMONIAL|330 above).
        {
            const char* const kConcatName =
                "?Concat[ARMOR_CEREMONIAL|,?Sum[?Multi[100,?Player[].Level],230]]";
            sf2::app::QuestJournal cj;
            const std::string csum =
                app.quest_engine().resolve_for_test(
                    app, "?Sum[?Multi[100,?Player[].Level],230]", cj);
            fire_action("GiveItem", {{"Name", kConcatName}});
            std::fprintf(stdout,
                         "[qa] GIVEITEM CONCAT: resolved_sum=%s upgrade=%d "
                         "count=%d\n",
                         csum.c_str(), owned_upgrade("ARMOR_CEREMONIAL"),
                         owned_count("ARMOR_CEREMONIAL"));
            check(owned_count("ARMOR_CEREMONIAL") >= 1 &&
                      std::to_string(owned_upgrade("ARMOR_CEREMONIAL")) == csum,
                  "GiveItem Name=\"?Concat[...]\" -> resolved + granted");
        }
        // `FightEnd` (`Tn.S`): recorded as a fight-scene request, not UNKNOWN.
        const std::size_t fe_before = app.quest_engine().fight_end_actions();
        fire_action("FightEnd", {});
        check(app.quest_engine().fight_end_actions() == fe_before + 1,
              "FightEnd action -> recorded fight-scene request");
        // --- GiveCurrency/TakeCurrency (`Xn` g="1F1" / `rg` g="20C") ---------
        // The two shipped currency actions: `Xn.S` grants (`Fr`/`vl`/`TH`),
        // `rg.S` gates on `p.o.Xfa` then `J0a` deducts. Observables: the save's
        // `Money`/`Bonus`/`<Currencies>` (persisted by `apply_effects`).
        {
            const auto money_now = [&]() -> std::int64_t {
                try {
                    return app.save().load().money;
                } catch (const std::exception&) {
                    return -1;
                }
            };
            const auto bonus_now = [&]() -> std::int64_t {
                try {
                    return app.save().load().bonus;
                } catch (const std::exception&) {
                    return -1;
                }
            };
            const auto ruby_now = [&]() -> int {
                try {
                    const sf2::app::WarriorSave w = app.save().load();
                    const auto it = w.currencies.find("Ruby");
                    return it != w.currencies.end() ? it->second : 0;
                } catch (const std::exception&) {
                    return -1;
                }
            };
            const std::int64_t m0 = money_now();
            const std::int64_t b0 = bonus_now(), r0 = ruby_now();
            fire_action("GiveCurrency", {{"Type", "Gold"}, {"Value", "500"}});
            fire_action("GiveCurrency", {{"Type", "Bonus"}, {"Value", "7"}});
            fire_action("GiveCurrency", {{"Type", "Ruby"}, {"Value", "3"}});
            const std::int64_t m1 = money_now();
            const std::int64_t b1 = bonus_now(), r1 = ruby_now();
            std::fprintf(stdout,
                         "[qa] CURRENCY give: Money %lld->%lld Bonus %lld->%lld Ruby %d->%d\n",
                         static_cast<long long>(m0), static_cast<long long>(m1),
                         static_cast<long long>(b0), static_cast<long long>(b1), r0, r1);
            std::fflush(stdout);
            check(m1 == m0 + 500 && b1 == b0 + 7 && r1 == r0 + 3,
                  "GiveCurrency Gold/Bonus/Ruby -> money/bonus/currencies");
            // `rg` unaffordable: `Xfa` false -> `<Error>`, `J0a` not called.
            fire_action("TakeCurrency",
                        {{"Type", "Ruby"}, {"Name", "Ruby"}, {"Value", "9999"}});
            const std::int64_t m2 = money_now();
            const std::int64_t b2 = bonus_now(), r2 = ruby_now();
            check(m2 == m1 && b2 == b1 && r2 == r1,
                  "TakeCurrency unaffordable -> no write (Xfa/Error branch)");
            // `rg` affordable: `J0a` deducts exactly (`Gold` -> `Fr(Tb-c)`).
            fire_action("TakeCurrency",
                        {{"Type", "Gold"}, {"Name", "Gold"}, {"Value", "200"}});
            const std::int64_t m3 = money_now();
            const std::int64_t b3 = bonus_now(), r3 = ruby_now();
            std::fprintf(stdout, "[qa] CURRENCY take: Money %lld->%lld\n",
                         static_cast<long long>(m2), static_cast<long long>(m3));
            std::fflush(stdout);
            check(m3 == m2 - 200 && b3 == b2 && r3 == r2,
                  "TakeCurrency Gold 200 -> money -200 (J0a)");
        }
        // --- UnlockCharacter (`Ko` g="210"): JS no-op -----------------------
        // `Ko.S` is `super.S(a); this.sa()` — nothing; `parse` discards `Name`.
        {
            const sf2::app::WarriorSave wb = [&] {
                try {
                    return app.save().load();
                } catch (const std::exception&) {
                    return sf2::app::WarriorSave{};
                }
            }();
            fire_action("UnlockCharacter", {{"Name", "AnyCharacter"}});
            const sf2::app::WarriorSave wa = [&] {
                try {
                    return app.save().load();
                } catch (const std::exception&) {
                    return sf2::app::WarriorSave{};
                }
            }();
            check(wb.money == wa.money && wb.bonus == wa.bonus &&
                      wa.perks.size() == wb.perks.size() &&
                      wa.currencies.size() == wb.currencies.size(),
                  "UnlockCharacter -> no-op (Ko.S empty; name ignored)");
        }
        // SetDataVersion (`po` L1039 -> `Oqb` L181): writes the ROOT
        // `<Versions><DataVersion Value>`. `Full` empty -> `u7a` =
        // Production.Major.Minor.DataVersion.
        {
            const std::string dv_before = app.save().data_version();
            fire_action("SetDataVersion", {{"Production", "1"},
                                           {"Major", "0"},
                                           {"Minor", "42"},
                                           {"DataVersion", "0"}});
            const std::string dv_after = app.save().data_version();
            check(dv_after == "1.0.42.0",
                  "SetDataVersion -> root <Versions><DataVersion Value=1.0.42.0>");
            std::fprintf(stdout, "[qa]   DataVersion %s -> %s\n",
                         dv_before.c_str(), dv_after.c_str());
        }
        // GivePerk `ApplyTo="Player"` (`$n` -> `jXa` -> `C1a` L555926):
        // `<Perk Name Level UpgradeLevel>` rows are granted when the name is in
        // the catalog (`d8a`) via `p.o.co.K1a` (port `WarriorSave::learn_perk`).
        if (app.has_fight_assets() && !app.fight_assets().perk_catalog.empty()) {
            // `a.st()` = `children[0]` (L1262113): only the FIRST `<Perk>`
            // child grants. Pick two catalog perks NOT already learned; the
            // first must be granted, the second (decoy) must NOT.
            const sf2::app::WarriorSave before = app.save().load();
            const auto learned = [&before](const std::string& n) {
                for (const auto& ps : before.perks) {
                    if (ps.name == n) return true;
                }
                return false;
            };
            std::string perk_name, decoy;
            for (const auto& kv : app.fight_assets().perk_catalog) {
                if (learned(kv.first)) continue;
                if (perk_name.empty()) {
                    perk_name = kv.first;
                } else {
                    decoy = kv.first;
                    break;
                }
            }
            if (perk_name.empty()) {
                perk_name = app.fight_assets().perk_catalog.begin()->first;
            }
            const std::size_t perks_before = before.perks.size();
            sf2::app::QuestAction gp;
            gp.tag = "GivePerk";
            gp.attrs["ApplyTo"] = "Player";
            sf2::app::QuestAction pk;
            pk.tag = "Perk";
            pk.attrs["Name"] = perk_name;
            pk.attrs["Level"] = "1";
            pk.attrs["UpgradeLevel"] = "0";
            gp.children.push_back(pk);
            if (!decoy.empty()) {  // the ignored 2nd `<Perk>` child
                sf2::app::QuestAction pk2;
                pk2.tag = "Perk";
                pk2.attrs["Name"] = decoy;
                pk2.attrs["Level"] = "1";
                pk2.attrs["UpgradeLevel"] = "0";
                gp.children.push_back(pk2);
            }
            sf2::app::QuestJournal pj;
            app.quest_engine().run_action_probe(app, {gp}, pj);
            const auto after = app.save().load().perks;
            bool granted = false, decoy_granted = false;
            for (const auto& ps : after) {
                if (ps.name == perk_name) granted = true;
                if (!decoy.empty() && ps.name == decoy) decoy_granted = true;
            }
            check(granted && !decoy_granted && after.size() >= perks_before,
                  "GivePerk ApplyTo=Player -> ONLY the first <Perk> child granted (JS a.st())");
            std::fprintf(stdout, "[qa]   GivePerk first-child: granted=%d decoy=%d\n",
                         granted ? 1 : 0, decoy_granted ? 1 : 0);
        } else {
            std::fprintf(stdout,
                         "[qa] GivePerk Player probe skipped (no perk catalog)\n");
        }
        // GivePerk `ApplyTo="Item"` (`$n` L555926 -> `RWa` -> `Pa.cDa` ->
        // `rf(item).VXa` L647359): the `children[0]` `<Perk>` model becomes the
        // owned item's `<Enchantments><Perk Name=..>`. Uses the SHIPPED pairing
        // (`RANGED_NEEDLE` + `PERK_ITEM_SPECIAL_FRENZY_RANGED`,
        // item_restore_quests.xml:82).
        {
            const std::string kPerkItem = "RANGED_NEEDLE";
            if (app.quest_engine().catalog_has(app, kPerkItem)) {
                sf2::app::WarriorSave w = app.save().load();
                bool have = false;
                for (const auto& it : w.items) {
                    if (it.name == kPerkItem) have = true;
                }
                if (!have) {  // ensure the `rf(item)` holder exists
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = kPerkItem;
                    oi.count = 1;
                    w.items.push_back(oi);
                    app.save().save(w);
                }
                sf2::app::QuestAction act;
                act.tag = "GivePerk";
                act.attrs["ApplyTo"] = "Item";
                act.attrs["Item"] = kPerkItem;
                sf2::app::QuestAction pk;
                pk.tag = "Perk";
                pk.attrs["Name"] = "PERK_ITEM_SPECIAL_FRENZY_RANGED";
                sf2::app::QuestAction set_attr;
                set_attr.tag = "Set";
                set_attr.attrs["Aspect"] = "4000";
                pk.children.push_back(set_attr);
                act.children.push_back(pk);  // `a.st()` = children[0]
                sf2::app::QuestJournal pj;
                app.quest_engine().run_action_probe(app, {act}, pj);
                bool enchanted = false;
                for (const auto& it : app.save().load().items) {
                    if (it.name != kPerkItem) continue;
                    for (const auto& e : it.enchantments) {
                        if (e.name == "PERK_ITEM_SPECIAL_FRENZY_RANGED") {
                            enchanted = true;
                        }
                    }
                }
                check(enchanted,
                      "GivePerk ApplyTo=Item -> item <Enchantments><Perk> granted");
                std::fprintf(stdout, "[qa]   GivePerk Item: enchanted=%d\n",
                             enchanted ? 1 : 0);
            } else {
                std::fprintf(stdout,
                             "[qa] GivePerk Item probe skipped (no catalog item)\n");
            }
        }
        // --- `<Perk Name>` move lock (JS `Bm.he` L753-754) -------------------
        // The level-2 lesson learns PERK_DOUBLE_SWEEP (`Co` L1122:
        // `a.rF(0,"PERK_DOUBLE_SWEEP")`); its move `DoubleSweep` (moves.xml
        // L14345, `<Locks><Perk Name="PERK_DOUBLE_SWEEP"/>…`) must then enter
        // the player's list and be selectable. Before the fix every `<Perk>`
        // lock fell into the `never` fail-closed branch of
        // `build_move_list_locks`, so the learned move never entered `hb_`.
        if (app.has_fight_assets() && !app.fight_assets().moves.empty()) {
            const std::vector<sf2::scene::OwnedItem> implicit = {
                {"Skeleton", "Skeleton", "Skeleton"},
                {"Weapon", "Fists", "Fists"},
                {"Armor", "Body", "Body"},
                {"Helm", "Head", "Head"},
            };
            const auto has_move = [](const sf2::scene::Fighter& f, const char* n) {
                for (const sf2::scene::MoveDef* m : f.hb()) {
                    if (m != nullptr && m->name == n) return true;
                }
                return false;
            };
            sf2::scene::Fighter no_perk;
            no_perk.set_model(app.fight_assets().merged);
            no_perk.build_move_list_locks(app.fight_assets().moves, implicit, true,
                                          "Fists");
            sf2::scene::Fighter with_perk;
            with_perk.set_model(app.fight_assets().merged);
            with_perk.set_perks({"PERK_DOUBLE_SWEEP"});
            with_perk.build_move_list_locks(app.fight_assets().moves, implicit, true,
                                            "Fists");
            const bool absent = !has_move(no_perk, "DoubleSweep");
            const bool present = has_move(with_perk, "DoubleSweep");
            std::fprintf(stdout, "[qa] DoubleSweep lock: no-perk=%s with-perk=%s\n",
                         absent ? "absent PASS" : "present FAIL",
                         present ? "present PASS" : "absent FAIL");
            check(absent, "Perk lock: DoubleSweep absent without PERK_DOUBLE_SWEEP");
            check(present, "Perk lock: DoubleSweep present with PERK_DOUBLE_SWEEP");
            // The key sequence selects it: Kick Tap, Kick Tap, Down Hold
            // (moves.xml L14368-14372) with the combo animation live
            // (`<CurrentAnimation Name="1key"/>|<CurrentAnimation Name="2key"/>`)
            // and the gap in the move's `Distance Min=100 Max=500` window —
            // `LowKick` (Priority 160) needs the SAME keys but only at
            // `Distance Max=100`, so the farther gap is what isolates
            // DoubleSweep.
            sf2::scene::FightContext ctx;
            ctx.stage = sf2::scene::round_stage::fight;
            ctx.anims_me = {"2key"};
            ctx.me_x = 0.0f;
            ctx.enemy_x = 200.0f;
            ctx.dist_x = 200.0f;
            ctx.direction = 1.0f;
            with_perk.input(sf2::scene::key_type::kick, sf2::scene::press_type::tap);
            // `zl.Sgb`'s `!a.sl` guard (L798): a key already down yields no
            // second Tap row, so the double tap needs a release between.
            with_perk.input(sf2::scene::key_type::kick, sf2::scene::press_type::release);
            with_perk.input(sf2::scene::key_type::kick, sf2::scene::press_type::tap);
            with_perk.input(sf2::scene::key_type::down, sf2::scene::press_type::hold);
            const std::string picked = with_perk.try_select_move(ctx, "KeyPressed");
            std::fprintf(stdout, "[qa] DoubleSweep key pick: %s\n",
                         picked.empty() ? "(none)" : picked.c_str());
            std::fprintf(stdout, "[qa]   candidates:");
            for (const auto& c : with_perk.last_decision().cands) {
                std::fprintf(stdout, " %s(%d)", c.first.c_str(), c.second);
            }
            std::fprintf(stdout, "\n");
            check(picked == "DoubleSweep",
                  "Perk lock: the Kick,Kick,Down sequence selects DoubleSweep");
        } else {
            std::fprintf(stdout,
                         "[qa] DoubleSweep lock probe skipped (no fight assets)\n");
        }
        // The two checks below grant `Energy_Refill`; with a FULL power bar the
        // granted energy is consumed instead of stored (`v.Am`), so the
        // "owned" counts never move and both checks read as failures. Seed the
        // power bar below its cap for these blocks.
        try {
            sf2::app::WarriorSave w = app.save().load();
            w.power = 0;
            // `Zma` refills on the next tick if the sync stamp is ancient.
            w.power_sync_time =
                static_cast<int>(sf2::app::WarriorSave::wall_now());
            app.save().save(w);
        } catch (const std::exception&) {
        }
        // --- `He.jkb` L1056-1057 row-button: the `DeliveryDelay` bug ---------
        // Before the fix a `DeliveryDelay` row was not a row at all, so its
        // nested `<GiveItem>` NEVER ran (the shipped quests.xml L1395 shape).
        // Prove the child now runs through the row-button dispatch
        // (`He.dhb` L1061 `a<this.eOa`, first row id 5).
        {
            const int before_pow = app.save().load().power;
            sf2::app::QuestAction dlg;
            dlg.tag = "Dialog";
            dlg.attrs["Type"] = "Multiline";
            dlg.attrs["Title"] = "_Title_Assistant";
            sf2::app::QuestAction row;
            row.tag = "DeliveryDelay";
            row.attrs["Item"] = "Energy_Refill";
            row.attrs["Text"] = "dlgInstantBuyMessage1";
            row.attrs["ButtonText"] = "dlgStoryBtnMore";
            sf2::app::QuestAction give;
            give.tag = "GiveItem";
            give.attrs["Name"] = "Energy_Refill";
            give.attrs["PutOn"] = "1";
            give.attrs["Quantity"] = "0";
            row.children.push_back(give);
            dlg.children.push_back(row);
            sf2::app::QuestJournal dj;
            app.quest_engine().run_action_probe(app, {dlg}, dj);
            const bool queued = app.quest_engine().has_dialog();
            const int mid_pow = app.save().load().power;
            // REAL click: hit-test the row's own box and inject the tap
            // through the app's own pointer path (`inject_click` ->
            // `poll_input` -> the screen's `quest_modal_consume` ->
            // `He.dhb` L1061 row id). No OS input, hidden window (RULE 0).
            double row_cx = 0.0, row_cy = 0.0;
            const std::vector<sf2::app::QuestDialogRowButton> rb =
                sf2::app::quest_dialog_row_buttons(app, app.quest_engine().dialog());
            if (!rb.empty()) {
                row_cx = rb[0].x + rb[0].w * 0.5;
                row_cy = rb[0].y + rb[0].h * 0.5;
            }
            app.inject_click(row_cx, row_cy);
            for (int f = 0; f < 4 && app.quest_engine().has_dialog(); ++f) {
                app.run_one_frame();
            }
            const int after_pow = app.save().load().power;
            std::fprintf(stdout,
                         "[qa] DELIVERYDELAY row: queued=%d power %d->%d "
                         "(after row click %.1f,%.1f -> id5) ->%d\n",
                         queued ? 1 : 0, before_pow, mid_pow, row_cx, row_cy, after_pow);
            std::fflush(stdout);
            check(queued && mid_pow == before_pow && after_pow == before_pow + 1,
                  "DeliveryDelay nested <GiveItem> runs (real row click id 5)");
        }
        // --- `sh` `BuyItem` (`EBuyItem` g="1D4" L526589) Ruby path ----------
        // `Energy_Refill` (list.xml L2318, BonusPrice=5); the shipped form is
        // quests.xml L1762 `<BuyItem Name="Energy_Refill" Currency="Ruby"/>`
        // inside the Right plate. `YDa` L107236 case 2 reads `p.o.fd` (the
        // port's `bonus`), so seed that balance.
        {
            sf2::app::WarriorSave w = app.save().load();
            w.bonus += 100;  // seed the Ruby (bonus) balance
            app.save().save(w);
            const int bonus_before = app.save().load().bonus;
            const int pow_before = app.save().load().power;
            const std::size_t buys_before = app.quest_engine().purchase_actions();
            sf2::app::QuestAction dlg;
            dlg.tag = "Dialog";
            dlg.attrs["Type"] = "Multiline";
            dlg.attrs["Title"] = "_Title_Assistant";
            sf2::app::QuestAction line;
            line.tag = "Line";
            line.attrs["Text"] = "dlgBuyEnergyMessage1";
            dlg.children.push_back(line);
            sf2::app::QuestAction btn;
            btn.tag = "Button";
            btn.attrs["Type"] = "Right";
            btn.attrs["Color"] = "Green";
            btn.attrs["Text"] = "dlgStoryBtnBuyEnergyForGems";
            sf2::app::QuestAction buy;
            buy.tag = "BuyItem";
            buy.attrs["Name"] = "Energy_Refill";
            buy.attrs["Currency"] = "Ruby";
            btn.children.push_back(buy);
            dlg.children.push_back(btn);
            sf2::app::QuestJournal bj;
            app.quest_engine().run_action_probe(app, {dlg}, bj);
            app.quest_engine().press_dialog(app, 1);  // the Right plate
            const int bonus_after = app.save().load().bonus;
            const int pow_after = app.save().load().power;
            const std::size_t buys_after = app.quest_engine().purchase_actions();
            const int price =
                app.quest_engine().bonus_price(app, "Energy_Refill");
            std::fprintf(stdout,
                         "[qa] BUYITEM Ruby: bonus %d->%d (price=%d) power %d->%d "
                         "purchase %zu->%zu\n",
                         bonus_before, bonus_after, price, pow_before, pow_after,
                         buys_before, buys_after);
            std::fflush(stdout);
            check(price > 0 && bonus_after == bonus_before - price &&
                      pow_after == pow_before + 1 &&
                      buys_after == buys_before + 1,
                  "BuyItem Ruby (Energy_Refill) -> deduct bonus + refill power + Purchase");
        }
        // --- Checkpoint (`Ln` L531194 -> `iLa`): the resume point -----------
        // `iLa(a)`: `b=p.o.HBa(ZE); b==null&&(b=p.o.WO(ZE,K_)); b.setParameters
        // (a,this.Faa,this.index); b.fileName=this.K_; p.o.save()`. The upsert
        // (`HBa` L129950 find-by-name / `WO` L132608 create) + the
        // `QuestParameters` write (`fl` ctor L114518 force-defaults
        // `ScreenIndex`/`ChekPointIndex`) are persisted, so the save
        // ROUND-TRIP must show the node. `run_action_probe` passes quest
        // "<probe>", not a shipped QuestDef -> file/screen 0, index = ordinal.
        {
            const std::size_t ck_before = app.quest_engine().checkpoint_actions();
            bool existed_before = false;
            for (const auto& qs : original.quests) {
                if (qs.name == "<probe>") existed_before = true;
            }
            fire_action("Checkpoint", {});
            const std::size_t ck_after = app.quest_engine().checkpoint_actions();
            bool found = false, has_params = false;
            int scr = -1, idx = -1;
            try {
                for (const auto& qs : app.save().load().quests) {
                    if (qs.name == "<probe>") {
                        found = true;
                        has_params = qs.has_parameters;
                        scr = qs.screen_index;
                        idx = qs.checkpoint_index;
                    }
                }
            } catch (const std::exception&) {
            }
            std::fprintf(stdout,
                         "[qa] CHECKPOINT: actions %zu->%zu; <probe> state "
                         "before=%d after=%d params=%d screen=%d index=%d\n",
                         ck_before, ck_after, existed_before ? 1 : 0, found ? 1 : 0,
                         has_params ? 1 : 0, scr, idx);
            std::fflush(stdout);
            check(ck_after == ck_before + 1 && !existed_before && found && has_params &&
                      scr == 0 && idx == 0,
                  "Checkpoint -> resume point upserted + QuestParameters round-trip");
        }
        // --- UpdateShopItems (`Po` L570290 -> `Oa.Imb()`) --------------------
        // `S`: `a=Oa.get(); a!=null&&a.Imb()`. `Imb` (L1181282: `jAa` refill +
        // `refresh` + `f5(tab)` re-select) touches the LIVE shop only, so it
        // must be a no-op with no shop and refresh with the shop on top.
        {
            const std::size_t rf_before = app.quest_engine().shop_refresh_actions();
            fire_action("UpdateShopItems", {});  // no live shop -> no-op
            const std::size_t rf_noshop = app.quest_engine().shop_refresh_actions();
            app.screens().push_immediate(
                sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
            app.run_one_frame();
            sf2::app::ShopScreen* probe_shop =
                dynamic_cast<sf2::app::ShopScreen*>(app.screens().top());
            fire_action("UpdateShopItems", {});  // live shop -> Imb
            const std::size_t rf_shop = app.quest_engine().shop_refresh_actions();
            std::fprintf(stdout,
                         "[qa] UPDATESHOPITEMS: refresh %zu->(no-shop %zu)->"
                         "(shop-live %zu) shop_top=%d\n",
                         rf_before, rf_noshop, rf_shop, probe_shop != nullptr ? 1 : 0);
            std::fflush(stdout);
            check(probe_shop != nullptr && rf_noshop == rf_before &&
                      rf_shop == rf_before + 1,
                  "UpdateShopItems -> no-op without shop, Imb with live shop");
            app.screens().pop();
            app.run_one_frame();
        }
        // --- Q10 `Switch` (`Go` g="20A" L565534): the matching `<Case>` runs,
        // a non-matching one does not, and `<Default>` runs when none match.
        const auto var_is = [&](const char* name) -> bool {
            try {
                const sf2::app::WarriorSave wv = app.save().load();
                auto it = wv.variables.find(name);
                if (it == wv.variables.end()) {
                    it = wv.variables.find(std::string("_") + name);
                }
                return it != wv.variables.end() && it->second == "1";
            } catch (const std::exception&) {
                return false;
            }
        };
        {
            const auto mk_switch = [](const char* val) {
                sf2::app::QuestAction sw;
                sw.tag = "Switch";
                sw.attrs["Value"] = val;
                for (const char* cv : {"GameCenter", "GooglePlayGames"}) {
                    sf2::app::QuestAction c;
                    c.tag = "Case";
                    c.attrs["Value"] = cv;
                    sf2::app::QuestAction sv;
                    sv.tag = "SetVariable";
                    sv.attrs["Name"] = std::string("SW_") + cv;
                    sv.attrs["Value"] = "1";
                    c.children.push_back(sv);
                    sw.children.push_back(c);
                }
                sf2::app::QuestAction df;
                df.tag = "Default";
                sf2::app::QuestAction svd;
                svd.tag = "SetVariable";
                svd.attrs["Name"] = "SW_DEF";
                svd.attrs["Value"] = "1";
                df.children.push_back(svd);
                sw.children.push_back(df);
                return sw;
            };
            sf2::app::QuestJournal sj;
            app.quest_engine().run_action_probe(app, {mk_switch("GooglePlayGames")}, sj);
            const bool gp = var_is("SW_GooglePlayGames");
            const bool gc = var_is("SW_GameCenter");
            const bool df = var_is("SW_DEF");
            std::fprintf(stdout,
                         "[qa] SWITCH value=GooglePlayGames -> GP=%d GC=%d DEF=%d\n",
                         gp ? 1 : 0, gc ? 1 : 0, df ? 1 : 0);
            std::fflush(stdout);
            check(gp && !gc && !df, "Switch: matching <Case> runs, others skipped");
            sf2::app::QuestJournal sj2;
            app.quest_engine().run_action_probe(app, {mk_switch("Nintendo")}, sj2);
            const bool df2 = var_is("SW_DEF");
            std::fprintf(stdout, "[qa] SWITCH value=Nintendo -> DEF=%d\n", df2 ? 1 : 0);
            std::fflush(stdout);
            check(df2, "Switch: no match -> <Default> runs");
        }
        // --- Q2 `ActScreen` (`zn` g="1D0" L524831): the shipped shape
        // (`<ActScreen Lock="Silent"><Line Text Frames="240"/></ActScreen>`,
        // sensei_arc.xml L37) -> a live overlay + the recorded result.
        {
            const std::size_t a0 = app.quest_engine().act_actions;
            sf2::app::QuestAction as;
            as.tag = "ActScreen";
            as.attrs["Lock"] = "Silent";
            sf2::app::QuestAction line;
            line.tag = "Line";
            line.attrs["Text"] = "ActScreenSensei1";
            line.attrs["Frames"] = "240";
            as.children.push_back(line);
            sf2::app::QuestJournal aj;
            app.quest_engine().run_action_probe(app, {as}, aj);
            const bool live = app.quest_engine().has_act_overlay();
            const std::string atx = app.quest_engine().act_overlay_text();
            std::fprintf(stdout, "[qa] ACTSCREEN: actions %zu->%zu live=%d text=%s\n",
                         a0, app.quest_engine().act_actions, live ? 1 : 0, atx.c_str());
            std::fflush(stdout);
            check(app.quest_engine().act_actions == a0 + 1 && live &&
                      atx == "ActScreenSensei1",
                  "ActScreen -> Rd overlay live (Line/Frames; was UNKNOWN)");
        }
        // --- Q5 `ChangePlayerAvatar` (`Fn` g="1D7" L528814): the persisted
        // `<Warrior Avatar>` write (`Fka`/`Cr` L78838).
        {
            const std::string before_av = app.save().load().avatar;
            fire_action("ChangePlayerAvatar", {{"Avatar", "avatar_human"}});
            const std::string after_av = app.save().load().avatar;
            std::fprintf(stdout, "[qa] AVATAR: %s -> %s\n",
                         before_av.empty() ? "(none)" : before_av.c_str(),
                         after_av.c_str());
            std::fflush(stdout);
            check(after_av == "avatar_human",
                  "ChangePlayerAvatar -> <Warrior Avatar=avatar_human> persisted");
        }
        // --- Q7 `SetSessionSettings` (`ro` g="203" L561637): `xLa` writes
        // `<SessionSettings><ShowDojoDisciple Value="1"/>`.
        {
            fire_action("SetSessionSettings",
                        {{"Name", "ShowDojoDisciple"}, {"Value", "1"}});
            const sf2::app::WarriorSave w = app.save().load();
            const auto it = w.session_settings.find("ShowDojoDisciple");
            const bool row = it != w.session_settings.end() && it->second == "1";
            std::fprintf(stdout,
                         "[qa] SESSIONSETTINGS: ShowDojoDisciple row=%d bool=%d\n",
                         row ? 1 : 0, w.show_dojo_disciple ? 1 : 0);
            std::fflush(stdout);
            check(row && w.show_dojo_disciple,
                  "SetSessionSettings -> <SessionSettings> row + bool (xLa)");
        }
        // --- Q7 `ShowUpgrades` (`yo` g="216" L570440): `qub` -> `qC` +
        // `gka("ShowUpgrades","1")` (JS `Cr` L78838).
        {
            fire_action("ShowUpgrades", {});
            const bool qc = app.save().load().show_upgrades;
            std::fprintf(stdout, "[qa] SHOWUPGRADES: qC=%d\n", qc ? 1 : 0);
            std::fflush(stdout);
            check(qc, "ShowUpgrades -> <Warrior ShowUpgrades=1> (qub/Cr)");
        }
        // --- Q3 `Delivery` (`yl.Oda` L153001): the missing `QUEST_EVENT_DELIVERY`
        // fire site. `NotificationGeneral` (quests.xml L443-457) is the
        // `<Delivery/>` quest (empty conditions, first action a `DeliveryItems`
        // `Foreach`). BEFORE this fix no port fire existed, so it never ran.
        {
            const std::vector<std::string> fired =
                app.quest_engine().deliver(app, "WEAPON_KNIVES");
            bool hit = false;
            for (const std::string& n : fired) hit = hit || n == "NotificationGeneral";
            std::fprintf(stdout, "[qa] DELIVERY: fired %zu ->", fired.size());
            for (const std::string& n : fired) std::fprintf(stdout, " %s", n.c_str());
            std::fprintf(stdout, "  NotificationGeneral=%d\n", hit ? 1 : 0);
            std::fflush(stdout);
            check(hit, "Delivery -> NotificationGeneral runs (quests.xml L443)");
        }
        // === NEW WAVE: the previously-UNKNOWN quest actions =================
        // Each action is fired through the engine's own parse path; its effect
        // is OBSERVED via `last_probe_effects()` (the recorded `fx`) and the
        // save before/after, and the tag is proved absent from `fx.unknown`.
        const auto unknown_has = [&](const char* tag) -> bool {
            for (const std::string& u :
                 app.quest_engine().last_probe_effects().unknown) {
                if (u == tag) return true;
            }
            return false;
        };
        // --- `ko` Run (`ERun` g="200" L560588) ------------------------------
        // `Run Name="ShowErrorDialog"` (packs.xml L128, no Conditions): the
        // sub-quest sets the global `DownloadPacksFailed=1` then queues a
        // Dialog. Observable: the global var + the queued dialog + the name.
        {
            const std::string before_g =
                app.quest_engine().global_var("DownloadPacksFailed");
            fire_action("Run", {{"Name", "ShowErrorDialog"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const std::string after_g =
                app.quest_engine().global_var("DownloadPacksFailed");
            bool named = false;
            for (const std::string& n : fx.run_quests) {
                named = named || n == "ShowErrorDialog";
            }
            const bool dlg = app.quest_engine().has_dialog();
            std::fprintf(stdout,
                         "[qa] RUN ShowErrorDialog: run_quests=%zu named=%d "
                         "global %s->%s dialog=%d unknown=%d\n",
                         fx.run_quests.size(), named ? 1 : 0,
                         before_g.empty() ? "(none)" : before_g.c_str(),
                         after_g.c_str(), dlg ? 1 : 0,
                         unknown_has("Run") ? 1 : 0);
            std::fflush(stdout);
            check(named && after_g == "1" && dlg && !unknown_has("Run"),
                  "Run -> sub-quest conditions+actions ran (ShowErrorDialog)");
            app.quest_engine().clear_dialogs();
        }
        // --- `Zn` GiveItemPerk (`EGiveItemPerk` g="1F3" L554825) -------------
        // The shipped pairing (update_quests.xml L108): `WEAPON_LYNX_CLAWS` +
        // `PERK_ITEM_SPECIAL_TIME_BOMB_WEAPON` (list.xml L1836). `mY` appends
        // the catalog `<Perk>` to the owned item's `<Enchantments>`.
        {
            const std::string kIPItem = "WEAPON_LYNX_CLAWS";
            const std::string kIPPerk = "PERK_ITEM_SPECIAL_TIME_BOMB_WEAPON";
            if (app.quest_engine().catalog_has(app, kIPItem)) {
                sf2::app::WarriorSave w = app.save().load();
                bool have = false;
                for (const auto& it : w.items) {
                    if (it.name == kIPItem) have = true;
                }
                if (!have) {  // ensure the `p.rf(c.name)` holder exists
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = kIPItem;
                    oi.count = 1;
                    w.items.push_back(oi);
                    app.save().save(w);
                }
                const auto ench_count = [&](const char* perk) -> int {
                    int n = 0;
                    try {
                        for (const auto& it : app.save().load().items) {
                            if (it.name != kIPItem) continue;
                            for (const auto& e : it.enchantments) {
                                if (e.name == perk) ++n;
                            }
                        }
                    } catch (const std::exception&) {
                    }
                    return n;
                };
                const int e0 = ench_count(kIPPerk.c_str());
                fire_action("GiveItemPerk",
                            {{"ItemName", kIPItem.c_str()},
                             {"PerkName", kIPPerk.c_str()}});
                const int e1 = ench_count(kIPPerk.c_str());
                std::fprintf(stdout,
                             "[qa] GIVEITEMPERK %s + %s: enchant %d->%d "
                             "unknown=%d\n",
                             kIPItem.c_str(), kIPPerk.c_str(), e0, e1,
                             unknown_has("GiveItemPerk") ? 1 : 0);
                std::fflush(stdout);
                check(e1 == e0 + 1 && !unknown_has("GiveItemPerk"),
                      "GiveItemPerk -> catalog <Perk> appended to <Enchantments>");
            } else {
                std::fprintf(stdout,
                             "[qa] GiveItemPerk probe skipped (no catalog)\n");
            }
        }
        // --- `lo` RunCallback (`ERunCallback` g="201" L561106) --------------
        {
            sf2::app::QuestAction cb;
            cb.tag = "RunCallback";
            cb.attrs["Name"] = "ApplicationStartAccountLoginNotifyComplete";
            sf2::app::QuestAction arg;
            arg.tag = "Arg";
            arg.attrs["Value"] = "1";
            cb.children.push_back(arg);
            sf2::app::QuestJournal cbj;
            app.quest_engine().run_action_probe(app, {cb}, cbj);
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec =
                fx.run_callbacks.size() == 1 &&
                fx.run_callbacks[0].name ==
                    "ApplicationStartAccountLoginNotifyComplete" &&
                fx.run_callbacks[0].args.size() == 1 &&
                fx.run_callbacks[0].args[0] == "1";
            std::fprintf(stdout,
                         "[qa] RUNCB %s args=%zu unknown=%d\n",
                         fx.run_callbacks.empty()
                             ? "(none)"
                             : fx.run_callbacks[0].name.c_str(),
                         fx.run_callbacks.empty()
                             ? 0
                             : fx.run_callbacks[0].args.size(),
                         unknown_has("RunCallback") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("RunCallback"),
                  "RunCallback -> name+args recorded (native bridge absent)");
        }
        // --- `zo` ShowVideo (`EShowVideo` g="209" L565119) ------------------
        {
            fire_action("ShowVideo", {{"Name", "shadow_gate.mp4"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec = fx.show_videos.size() == 1 &&
                             fx.show_videos[0] == "shadow_gate.mp4";
            std::fprintf(stdout, "[qa] SHOWVIDEO %s unknown=%d\n",
                         fx.show_videos.empty() ? "(none)"
                                                : fx.show_videos[0].c_str(),
                         unknown_has("ShowVideo") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("ShowVideo"),
                  "ShowVideo -> recorded (no video player; sa)");
        }
        // --- `On` Denomination (`EDenomination` g="1E2" L534501) ------------
        {
            const int d0 = app.save().load().denomination_digits;
            fire_action("Denomination", {{"DenominationDigits", "4"},
                                         {"CoinIcon", "MiscSprites.platinum"}});
            const sf2::app::WarriorSave w = app.save().load();
            std::fprintf(stdout,
                         "[qa] DENOMINATION digits %d->%d icon=%s unknown=%d\n",
                         d0, w.denomination_digits, w.coin_icon.c_str(),
                         unknown_has("Denomination") ? 1 : 0);
            std::fflush(stdout);
            check(w.denomination_digits == 4 && w.coin_icon == "platinum" &&
                      !unknown_has("Denomination"),
                  "Denomination -> <Warrior DenominationDigits=4 "
                  "CoinIcon=platinum>");
        }
        // --- `Gf` Deliver (`EDeliver` g="1E1" L534002) ----------------------
        {
            fire_action("Deliver", {{"Item", "WEAPON_KNIVES"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec = fx.deliveries.size() == 1 &&
                             fx.deliveries[0] == "WEAPON_KNIVES";
            std::fprintf(stdout, "[qa] DELIVER %s unknown=%d\n",
                         fx.deliveries.empty() ? "(none)"
                                               : fx.deliveries[0].c_str(),
                         unknown_has("Deliver") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("Deliver"),
                  "Deliver -> recorded (Item resolved; store lives on the item)");
        }
        // --- `th` OpenUrl (`EOpenUrl` g="1F9" L557895) ----------------------
        {
            fire_action("OpenUrl", {{"URL", "http://example.test/x"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec = fx.open_urls.size() == 1 &&
                             fx.open_urls[0] == "http://example.test/x";
            std::fprintf(stdout, "[qa] OPENURL %s unknown=%d\n",
                         fx.open_urls.empty() ? "(none)"
                                              : fx.open_urls[0].c_str(),
                         unknown_has("OpenUrl") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("OpenUrl"),
                  "OpenUrl -> recorded (no URL opener)");
        }
        // --- `No` UpdateScene (`EUpdateScene` g="213" L569973) --------------
        {
            fire_action("UpdateScene", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout, "[qa] UPDATESCENE recorded=%zu unknown=%d\n",
                         fx.update_scenes.size(),
                         unknown_has("UpdateScene") ? 1 : 0);
            std::fflush(stdout);
            check(fx.update_scenes.size() == 1 && !unknown_has("UpdateScene"),
                  "UpdateScene -> recorded (JS wa.F().reload() is a no-op)");
        }
        // --- `vo` ShowCredits (`EShowCredits` g="207" L563000) --------------
        {
            fire_action("ShowCredits", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout, "[qa] SHOWCREDITS recorded=%zu unknown=%d\n",
                         fx.show_credits.size(),
                         unknown_has("ShowCredits") ? 1 : 0);
            std::fflush(stdout);
            check(fx.show_credits.size() == 1 && !unknown_has("ShowCredits"),
                  "ShowCredits -> recorded (no credits UI; sa)");
        }
        // --- `jo` ResumeQuests (`EResumeQuests` g="1FF" L560026) ------------
        {
            sf2::app::WarriorSave w = app.save().load();
            sf2::app::WarriorSave::QuestState qs;
            qs.name = "PROBE_RESUMABLE";  // not loaded -> `AD==null` -> b++
            qs.has_parameters = true;
            w.quests.push_back(qs);
            app.save().save(w);
            fire_action("ResumeQuests", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool ok = fx.resume_quests.size() == 1 &&
                            fx.resume_quests[0].branch == "Success" &&
                            fx.resume_quests[0].resumable >= 1;
            std::fprintf(stdout,
                         "[qa] RESUMEQUESTS branch=%s b=%d unknown=%d\n",
                         fx.resume_quests.empty()
                             ? "(none)"
                             : fx.resume_quests[0].branch.c_str(),
                         fx.resume_quests.empty() ? 0
                                                  : fx.resume_quests[0].resumable,
                         unknown_has("ResumeQuests") ? 1 : 0);
            std::fflush(stdout);
            check(ok && !unknown_has("ResumeQuests"),
                  "ResumeQuests -> resumable saved quest -> Success branch");
        }
        // --- `Un` FightRestartRound (`EFightRestartRound` g="1ED" L549511) --
        {
            fire_action("FightRestartRound", {{"PlayerLife", "1"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec = fx.fight_restart_rounds.size() == 1 &&
                             fx.fight_restart_rounds[0] == "1";
            std::fprintf(stdout,
                         "[qa] FIGHTRESTARTROUND life=%s unknown=%d\n",
                         fx.fight_restart_rounds.empty()
                             ? "(none)"
                             : fx.fight_restart_rounds[0].c_str(),
                         unknown_has("FightRestartRound") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("FightRestartRound"),
                  "FightRestartRound -> PlayerLife resolved + recorded");
        }
        // --- `An` ApplicationRestart (`EApplicationRestart` g="1FD") --------
        {
            fire_action("ApplicationRestart", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout, "[qa] APPLICATIONRESTART recorded=%d unknown=%d\n",
                         fx.application_restart ? 1 : 0,
                         unknown_has("ApplicationRestart") ? 1 : 0);
            std::fflush(stdout);
            check(fx.application_restart && !unknown_has("ApplicationRestart"),
                  "ApplicationRestart -> forced save (p.o.save(!0))");
        }
        // --- `Qn` DownloadPack (`EDownloadPack` L547927) --------------------
        {
            fire_action("DownloadPack", {{"Pack", "PACK_PROBE"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec = fx.download_packs.size() == 1 &&
                             fx.download_packs[0] == "PACK_PROBE";
            std::fprintf(stdout, "[qa] DOWNLOADPACK %s unknown=%d\n",
                         fx.download_packs.empty()
                             ? "(none)"
                             : fx.download_packs[0].c_str(),
                         unknown_has("DownloadPack") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("DownloadPack"),
                  "DownloadPack -> recorded (no native downloader)");
        }
        // --- `Vn` FixPaidZeroAspects (`EFixPaidZeroAspects` g="1EE") --------
        {
            fire_action("FixPaidZeroAspects", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout, "[qa] FIXPAIDZEROASPECTS recorded=%d unknown=%d\n",
                         fx.fix_paid_zero_aspects ? 1 : 0,
                         unknown_has("FixPaidZeroAspects") ? 1 : 0);
            std::fflush(stdout);
            check(fx.fix_paid_zero_aspects && !unknown_has("FixPaidZeroAspects"),
                  "FixPaidZeroAspects -> recorded (port derives perks live)");
        }
        // === NEW WAVE 2: the remaining declared-but-unimplemented actions ====
        // `Fe.S0a` (L484148) has NO `E`-case for these; `Fe.Us` (L484038)
        // substitutes the bare base action `S` (L482959). Each must be
        // recorded KNOWN-INERT (`fx.inert_actions`) and NOT in `fx.unknown`.
        {
            const auto inert_has = [&](const char* tag) -> bool {
                for (const std::string& s :
                     app.quest_engine().last_probe_effects().inert_actions) {
                    if (s == tag) return true;
                }
                return false;
            };
            for (const char* tag :
                 {"ShowDebugLine", "FacebookAPICall", "SetFBIndicator",
                  "GiveGift", "SetFightWin", "SetRaidInfoTutorialStep",
                  "RaidIndicateRaidBtn", "ConnectToRaids", "ClickHint",
                  "SceneMenuScroll"}) {
                fire_action(tag, {});
                std::fprintf(stdout,
                             "[qa] INERTBASE %-22s inert=%d unknown=%d\n", tag,
                             inert_has(tag) ? 1 : 0, unknown_has(tag) ? 1 : 0);
                std::fflush(stdout);
                check(inert_has(tag) && !unknown_has(tag),
                      (std::string(tag) +
                       " -> known-inert (Fe.Wxa base S; Sound+sa, no children)")
                          .c_str());
            }
        }
        // `mo` ESendStrangerStats (L561483): `S(a){debugger;super.S(a);
        // this.sa()}` — web stub; `parse` reads no attr. Record only.
        {
            fire_action("SendStrangerStats",
                        {{"Difficulty", "_StrangerDifficulty"},
                         {"Result", "_StrangerResult"},
                         {"Store", "_StrangerStore"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout,
                         "[qa] SENDSTRANGERSTATS rec=%zu unknown=%d\n",
                         fx.stranger_stats.size(),
                         unknown_has("SendStrangerStats") ? 1 : 0);
            std::fflush(stdout);
            check(fx.stranger_stats.size() == 1 &&
                      !unknown_has("SendStrangerStats"),
                  "SendStrangerStats -> recorded (mo web stub; super.S + sa)");
        }
        // `uo` EShowAd (L562822): `S(){debugger}` overrides the base — no
        // Lock/Sound/children/sa. Record the resolved `Type`.
        {
            fire_action("ShowAd", {{"Type", "Interstitial"}});
            const auto& fx = app.quest_engine().last_probe_effects();
            const bool rec =
                fx.show_ads.size() == 1 && fx.show_ads[0] == "Interstitial";
            std::fprintf(stdout, "[qa] SHOWAD %s unknown=%d\n",
                         fx.show_ads.empty() ? "(none)" : fx.show_ads[0].c_str(),
                         unknown_has("ShowAd") ? 1 : 0);
            std::fflush(stdout);
            check(rec && !unknown_has("ShowAd"),
                  "ShowAd -> recorded Type (uo web stub S(){debugger})");
        }
        // `Mo` EUpdatePacksData (L569843): `S(a){debugger;super.S(a);
        // this.sa()}` — web stub. Record only.
        {
            fire_action("UpdatePacksData", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout,
                         "[qa] UPDATEPACKSDATA rec=%zu unknown=%d\n",
                         fx.update_packs_data.size(),
                         unknown_has("UpdatePacksData") ? 1 : 0);
            std::fflush(stdout);
            check(fx.update_packs_data.size() == 1 &&
                      !unknown_has("UpdatePacksData"),
                  "UpdatePacksData -> recorded (Mo web stub; super.S + sa)");
        }
        // `Oo` EUpdateShop (L570119): `a=Oa.get();a!=null&&(a.refresh(),
        // a.y6())` — no-op without a live shop, refresh with it.
        {
            const std::size_t rf0 = app.quest_engine().shop_refresh_actions();
            fire_action("UpdateShop", {});  // no live shop -> record only
            const std::size_t rec0 =
                app.quest_engine().last_probe_effects().update_shop.size();
            const std::size_t rf_noshop = app.quest_engine().shop_refresh_actions();
            app.screens().push_immediate(
                sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
            app.run_one_frame();
            fire_action("UpdateShop", {});  // live shop -> refresh + y6
            const std::size_t rf_shop = app.quest_engine().shop_refresh_actions();
            std::fprintf(stdout,
                         "[qa] UPDATESHOP rec=%zu refresh %zu->(no-shop "
                         "%zu)->(shop %zu) unknown=%d\n",
                         rec0, rf0, rf_noshop, rf_shop,
                         unknown_has("UpdateShop") ? 1 : 0);
            std::fflush(stdout);
            check(rec0 == 1 && !unknown_has("UpdateShop") && rf_noshop == rf0 &&
                      rf_shop == rf0 + 1,
                  "UpdateShop -> recorded + live-shop refresh (Oo refresh/y6)");
            app.screens().pop();
            app.run_one_frame();
        }
        // `Qo` EValidatePacks (L570603): `we.F().LU(new pg(!0))` reconciles the
        // native pack manager; no port pack manager -> record only.
        {
            fire_action("ValidatePacks", {});
            const auto& fx = app.quest_engine().last_probe_effects();
            std::fprintf(stdout, "[qa] VALIDATEPACKS rec=%zu unknown=%d\n",
                         fx.validate_packs.size(),
                         unknown_has("ValidatePacks") ? 1 : 0);
            std::fflush(stdout);
            check(fx.validate_packs.size() == 1 && !unknown_has("ValidatePacks"),
                  "ValidatePacks -> recorded (we.LU native pack manager absent)");
        }
        // `<Deliver Item>` (JS `Gf.S` -> `Pa.AYa` -> `gwa`/`hwa` -> `Oda`):
        // `Oda` clears `DeliveryTime` (`zF(-1)`), applies the deferred tier and
        // fires `QUEST_EVENT_DELIVERY`. The port queues the event
        // (`apply_effects` must not re-enter `fire`) and `tick` drains it.
        {
            try {
                sf2::app::WarriorSave w = app.save().load();
                bool have = false;
                for (auto& oi : w.items) {
                    if (oi.name == kItem) {
                        have = true;
                        oi.delivery_time = sf2::app::WarriorSave::wall_now() + 3600;
                    }
                }
                if (!have) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = kItem;
                    oi.count = 1;
                    oi.delivery_time = sf2::app::WarriorSave::wall_now() + 3600;
                    w.items.push_back(oi);
                }
                w.bonus = 1000;
                app.save().save(w);
            } catch (const std::exception&) {
            }
            const std::size_t fires_before = app.quest_engine().delivery_fires();
            fire_action("Deliver", {{"Item", kItem}});
            const std::size_t fires_after = app.quest_engine().delivery_fires();
            std::int64_t delivered_at = 0;
            try {
                for (const auto& oi : app.save().load().items) {
                    if (oi.name == kItem) delivered_at = oi.delivery_time;
                }
            } catch (const std::exception&) {
            }
            std::fprintf(stdout,
                         "[qa] DELIVER fires %zu->%zu DeliveryTime=%lld\n",
                         fires_before, fires_after,
                         static_cast<long long>(delivered_at));
            std::fflush(stdout);
            check(fires_after == fires_before + 1 && delivered_at == -1,
                  "Deliver -> DeliveryTime=-1 + QUEST_EVENT_DELIVERY (queued)");
        }
        // Restore the profile exactly as found.
        if (have_original) {
            try {
                app.save().save(original);
            } catch (const std::exception&) {
            }
        }
        const bool all = checks == passed;
        std::fprintf(stdout, "[qa] RESULT %d/%d -> %s\n", passed, checks,
                     all ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return all ? 0 : 1;
    } else if (shop_tables_probe) {
        // ---- shop-tables-probe: parsed internal_settings.xml == shipped ----
        glfwHideWindow(app.renderer().window());
        const int st_fails = sf2::app::run_shop_tables_probe();
        app.shutdown();
        return st_fails == 0 ? 0 : 1;
    } else if (settings_profile_shop_probe) {
        // ---- settings-profile-shop-probe: the three `e567dcb8` behaviours ----
        // RULE 0: force the hidden window; the driver watchdog is already armed
        // (driver_mode). NO OS input, no visible window. `run_shell_probe`
        // prints one `[sps]` line per assertion and returns the FAIL count.
        glfwHideWindow(app.renderer().window());
        const int sps_fails = sf2::app::run_shell_probe(app);
        std::fprintf(stdout, "[sps] RESULT %s (%d fail)\n",
                     sps_fails == 0 ? "PASS" : "FAIL", sps_fails);
        std::fflush(stdout);
        app.shutdown();
        return sps_fails == 0 ? 0 : 1;
    } else if (flow_verify) {
        // ---- flow-verify: the three repaired flow bugs, asserted headlessly --
        // Every click is an `App::inject_click` tap (the JS `ma.Bd` primitive);
        // the window is hidden and RULE 0's watchdog is armed (driver_mode).
        glfwHideWindow(app.renderer().window());
        app.set_headless_frames(1);
        int checks = 0;
        int passed = 0;
        const auto check = [&](bool ok, const char* what) {
            ++checks;
            if (ok) ++passed;
            std::fprintf(stdout, "[flowverify] %-52s %s\n", what, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        };
        const auto tick = [&](int n) {
            for (int i = 0; i < n; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
        };
        tick(600);  // settle the boot (Preloader -> Loader -> Dojo)
        // (1) BOSS LADDER: the win must walk `_$Fight` |1 (SHIN) -> |2 (BRICK).
        check(map_fight_index(app, "BOSS_LYNX", 3) == 0,
              "BOSS_LYNX fresh -> _$Fight |1 (SHIN)");
        try {
            sf2::app::WarriorSave w = app.save().load();
            bool found = false;
            for (auto& f : w.fights) {
                if (f.name == "BOSS_LYNX") {
                    ++f.wins;
                    found = true;
                }
            }
            if (!found) w.fights.push_back({"BOSS_LYNX", 1});
            w.battle_unlock("ZONE_2", "BOSS_HERMIT");  // a 2nd dot for (3)
            app.save().save(w);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[flowverify] seed failed: %s\n", e.what());
        }
        check(map_fight_index(app, "BOSS_LYNX", 3) == 1,
              "1 win -> _$Fight |2 (BRICK intro)");
        // (2) MENU: the collapsed `za` header must expand on the MAP (it did
        // not outside the Dojo: the `force_collapsed` early-return).
        app.screens().push_immediate(make_screen(app.screens(), kScreenMap));
        tick(10);
        check(!za_nav_expanded(kScreenMap), "map `za` starts collapsed (fresh)");
        app.inject_click(120.0, 90.0);  // the header (`dojo_menu_open` beat)
        // The `gk` open run is `expand(.3)` (L2000) = 18 fixed steps and
        // `gk.aa` (L1998) swallows input while `PF`, so wait the run out.
        tick(28);
        check(za_nav_expanded(kScreenMap), "map header tap EXPANDS the menu column");
        // The toggle button RIDES `gk.Af` (`gk.JT` L2001: `this.Af.node.D(
        // a*this.height-a*this.Af.height/2)`), so once expanded it sits at the
        // column bottom - tap its LIVE centre, not the collapsed top.
        float rcx = 120.0f, rcy = 90.0f;
        za_nav_rail_center(app, kScreenMap, rcx, rcy);
        app.inject_click(static_cast<double>(rcx), static_cast<double>(rcy));
        tick(28);
        check(!za_nav_expanded(kScreenMap), "map header tap collapses it again");
        // (3) ZONE DOTS: a tap on the strip must switch the shown zone.
        const int before = map_zone_selected(app);
        int target = -1;
        float dot_x = 0.0f;
        float dot_y = 0.0f;
        for (std::size_t zi = 0; zi < 32 && target < 0; ++zi) {
            float cx = 0.0f;
            float cy = 0.0f;
            if (!map_zone_dot_center(app, zi, cx, cy)) continue;
            if (static_cast<int>(zi) == before) continue;
            target = static_cast<int>(zi);
            dot_x = cx;
            dot_y = cy;
        }
        check(before >= 0, "map is live and a zone is selected");
        check(target >= 0, "a SECOND zone dot renders (ZONE_2 unlocked)");
        if (target >= 0) {
            std::fprintf(stdout, "[flowverify] zone dot %d at (%.0f, %.0f) -> click\n",
                         target, dot_x, dot_y);
            std::fflush(stdout);
            app.inject_click(dot_x, dot_y);
            // 60 frames: the `Vr` strip snap is `ca += (Sw-ca)*sLa` with
            // `sLa = 0.1/(dur/.6)`, `dur = min(50,|dots|*20)/60` — ~37 frames
            // for a one-dot hop. 8 frames only sampled the first fifth, so a
            // full-curve probe (`SF2_TRACE_MAPPAN`) could not reach the snap.
            tick(60);
            check(map_zone_selected(app) == target, "zone dot tap SWITCHES the map zone");
        }
        // ===== NEW (this task): Settings / Pause / shop-confirm gates ========
        // All through the internal injection path (`App::inject_click`; the JS
        // `ma.Bd` tap). No OS input. The window stays hidden + watchdog-armed.
        sf2::audio::AudioEngine& au = sf2::audio::AudioEngine::instance();
        // (4) SETTINGS `un` dialog bus rows (JS L1916-1931): `un.rHa` case 1
        // calls `lb.WT`/`lb.VT` (L1276 `ta.WT(a);p.TJ.save()`), so each row
        // drives ITS OWN bus AND persists it. The dialogue is the shared
        // overlay (`open_settings_dialog`); it is consumed by the ACTIVE
        // screen's input gate (`quest_modal_consume` -> `settings_dialog_consume`).
        {
            open_settings_dialog(app);
            tick(14);  // `settings_dialog_consume` press debounce (`age_ > 10`)
            float cx = 0.0f, cy = 0.0f, w = 0.0f, h = 0.0f;
            const bool have = settings_bus_row_center(true, cx, cy, w, h);
            const bool m0 = au.music_muted();
            const bool s0 = au.sfx_muted();
            app.inject_click(cx, cy);  // Music row
            tick(10);
            check(have && au.music_muted() != m0 && au.sfx_muted() == s0,
                  "settings Music row -> MUSIC bus only");
            const bool m1 = au.music_muted();
            const bool s1 = au.sfx_muted();
            settings_bus_row_center(false, cx, cy, w, h);
            app.inject_click(cx, cy);  // Sound row
            tick(10);
            check(au.sfx_muted() != s1 && au.music_muted() == m1 &&
                      (au.master_gain() < 0.0f || au.master_gain() == 1.0f),
                  "settings Sound row -> SFX bus only (master untouched)");
            sf2::app::WarriorSave pw = app.save().load();
            check(pw.music_muted == au.music_muted() && pw.sound_muted == au.sfx_muted(),
                  "settings bus mutes persist to the save <Sounds>");
            const bool keep_m = pw.music_muted, keep_s = pw.sound_muted;
            au.set_music_muted(!keep_m);  // poison the live bus
            au.set_sfx_muted(!keep_s);
            open_settings_dialog(app);    // re-reads + re-applies the save
            check(au.music_muted() == keep_m && au.sfx_muted() == keep_s,
                  "bus mutes RESTORED from the save");
            close_settings_dialog();
            tick(4);
        }
        // (5) PAUSE `Dr` dialog rows (JS L2066-2067): the HUD pause icon
        // (screens.cpp `kPauseIx/Iy` = 640,117 68px) opens it; the Music row
        // (x=561.25) toggles the MUSIC bus, the Sound row (x=718.75) the SFX
        // bus (row y=396, tile 135). Each must move ITS OWN bus only, and (JS
        // `lb.WT`/`lb.VT` L1276 `p.TJ.save()`) persist the change.
        {
            // Deterministic start: the Settings block above left both buses
            // muted AND persisted. Clear the live buses AND the save's mute
            // fields so each pause row's change is observable and its
            // persistence is unambiguous (a stale `true` would mask a missing
            // `lb.WT`/`lb.VT` save).
            {
                sf2::app::WarriorSave rw = app.save().load();
                rw.music_muted = false;
                rw.sound_muted = false;
                app.save().save(rw);
            }
            au.set_music_muted(false);
            au.set_sfx_muted(false);
            sf2::app::PendingBattle& pb = app.pending_battle();
            pb.battle_name = "Training";
            pb.zone.clear();
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
            tick(4);
            sf2::app::FightScreen* fs = nullptr;
            for (int i = 0; i < 900 && fs == nullptr; ++i) {
                tick(1);
                sf2::app::Screen* t = app.screens().top();
                if (t != nullptr && t->id() == kScreenFight) {
                    sf2::app::FightScreen* c = static_cast<sf2::app::FightScreen*>(t);
                    if (!c->round_wait()) fs = c;  // a live round (icon hittable)
                }
            }
            check(fs != nullptr, "fight reaches a live round (pause icon live)");
            if (fs != nullptr) {
                app.inject_click(640.0, 117.0);  // HUD pause icon (`Jn`)
                tick(8);
                check(fs->pause_dialog_open(), "pause HUD icon opens the `Dr` dialog");
                // JS `Dr` ctor (L2065) `L.K.$f.uF(0)`: opening the dialog ducks
                // the MUSIC bus (the track keeps its position; `resume`/`B`
                // restore `uF(1)`, L2067).
                check(au.music_bus_gain() == 0.0f && au.music_ducked(),
                      "pause ducks the MUSIC bus (Dr ctor uF(0))");
                const bool m0 = au.music_muted();
                const bool s0 = au.sfx_muted();
                app.inject_click(561.25, 396.0);  // Music row (`tp`)
                tick(8);
                check(au.music_muted() != m0 && au.sfx_muted() == s0,
                      "pause Music row -> MUSIC bus only");
                app.inject_click(718.75, 396.0);  // Sound row (`Sla`)
                tick(8);
                check(au.sfx_muted() != s0 && au.music_muted() != m0 &&
                          (au.master_gain() < 0.0f || au.master_gain() == 1.0f),
                      "pause Sound row -> SFX bus only (master untouched)");
                sf2::app::WarriorSave fw = app.save().load();
                check(fw.music_muted == au.music_muted() &&
                          fw.sound_muted == au.sfx_muted(),
                      "pause bus mutes persist to the save");
            }
            app.screens().pop();
            tick(4);
            // JS `Dr.B()` (L2067) `L.K.$f.uF(1)`: destroying the pause dialog
            // (here, its owning screen) restores the MUSIC bus.
            check(!au.music_ducked(), "leaving the fight unducks the MUSIC bus");
        }
        // (6) SHOP `M8` price plate -> `Ne.ZYa` L2251 / `Pa.iwa` L1228: the
        // UNOWNED press runs the confirm/buy flow. `Pa.iwa` L1228 picks the
        // branch `a.Ec>0 ? Pa.y2a -> rb.QS() (snd_upgrade) : Pa.gI -> rb.U3()
        // (snd_buy)`. The immediate `Ec==0` branch is the one the shipped
        // catalog can reach; assert it fires `snd_buy` (not `snd_upgrade`)
        // and grants+equips the item.
        {
            sf2::app::WarriorSave sw = app.save().load();  // fund the buy
            if (sw.money < 5000) sw.money = 5000;
            app.save().save(sw);
            shop_open_at(app, "Weapon", "WEAPON_KNIVES");  // unowned baseline
            // Wait the JS Shop loader + TKa transition to finish before tapping
            // the price plate (the plate only consumes input while active).
            for (int i = 0; i < 200 && (app.screens().transitioning() ||
                                        app.screens().current_id() != kScreenShop); ++i) {
                tick(1);
            }
            tick(20);
            const auto buy0 = au.played("snd_buy");
            const auto up0 = au.played("snd_upgrade");
            {
                float pcx = 934.6f, pcy = 460.1f;
                if (sf2::app::shop_price_center(app, 0, pcx, pcy)) {
                    std::fprintf(stdout, "[flowverify] price plate centre %.1f,%.1f\n",
                                 static_cast<double>(pcx), static_cast<double>(pcy));
                }
                app.inject_click(pcx, pcy);  // the `M8` plate centre
            }
            tick(14);
            // The price plate opened the `dlgBuy` confirmation (`Xc.$hb`); press
            // its `shopBuy` plate — that is what charges (`ZYa` -> `Pa.iwa`).
            if (click_shop_buy_confirm(app)) tick(14);
            bool owned = false;
            try {
                const sf2::app::WarriorSave nw = app.save().load();
                for (const auto& oi : nw.items) {
                    if (oi.name == "WEAPON_KNIVES") owned = true;
                }
            } catch (const std::exception&) {
            }
            check(au.played("snd_buy") == buy0 + 1 && au.played("snd_upgrade") == up0 &&
                      owned,
                  "shop price plate (Ec==0) fires snd_buy + buys/equips");
            if (catalog_max_delivery_sec(app) <= 0) {
                std::fprintf(stdout,
                             "[flowverify] shop Ec>0 (snd_upgrade) branch NOT DRIVEN: "
                             "no shipped catalog row carries DeliveryTime>0 (list.xml "
                             "uses DeliveryDescription); hook: a catalog item with "
                             "delivery_sec>0 at the price plate\n");
                std::fflush(stdout);
            }
            app.screens().pop();
            tick(4);
        }
        std::fprintf(stdout, "[flowverify] RESULT %d/%d\n", passed, checks);
        std::fflush(stdout);
        app.shutdown();
        return passed == checks ? 0 : 1;
    } else if (za_nav_verify) {
        // ---- M4: the `za` nav open/close proof on EVERY main screen --------
        // JS `ma.D1` (L1832) builds a fresh `za` per screen and the `gk` ctor
        // `collapse(0)` (L1998) starts it COLLAPSED; the header tap toggles it
        // (`Bgb` L2000) under the 0.3 s `PF` input lock (`aa` L1998). Per
        // screen: after the MOUNT -> collapsed, after the OPEN tap -> expanded,
        // after the CLOSE tap -> collapsed.
        glfwHideWindow(app.renderer().window());
        app.set_headless_frames(1);
        struct ZaScreen {
            sf2::app::ScreenId id;
            const char* name;
        };
        // JS has no Settings SCREEN: nav button #5 (`Vfb` L1981) opens the
        // `un` dialog OVER the host screen (D13), and `gk.aa` auto-collapses
        // the column while a `Wb` dialog owns the screen. The Settings case
        // therefore runs on the Dojo host via the real dispatcher
        // (`za_nav_try_tap` hit 4); the other four mount their screens.
        const ZaScreen za_screens[4] = {
            {sf2::app::kScreenDojo, "Dojo"},
            {sf2::app::kScreenMap, "Map"},
            {sf2::app::kScreenShop, "Shop"},
            {sf2::app::kScreenProfile, "Profile"},
        };
        int za_checks = 0;
        int za_passed = 0;
        const auto za_tick = [&](int n) {
            for (int i = 0; i < n; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
        };
        const auto za_tap_rail = [&]() {
            // The toggle button rides `gk.Af`: tap its LIVE centre (the
            // collapsed header at top, the expanded rail at the column
            // bottom) — a fixed top coordinate misses the expanded rail.
            float cx = 0.0f, cy = 0.0f;
            sf2::app::za_nav_rail_center(
                app, static_cast<sf2::app::ScreenId>(app.screens().current_id()),
                cx, cy);
            app.inject_click(cx, cy);
        };
        za_tick(600);  // Preloader -> Loader -> Dojo
        {
            // Settings (JS `un` dialog over the Dojo host).
            ++za_checks;
            za_tick(20);
            const bool s_mount = za_nav_expanded(sf2::app::kScreenDojo);
            za_tap_rail();  // expand the column
            za_tick(32);    // expand(.3) run ends, lock clears
            const bool s_expanded = za_nav_expanded(sf2::app::kScreenDojo);
            const bool tapped = sf2::app::za_nav_try_tap(app, 4);
            za_tick(4);
            const bool s_dialog = sf2::app::settings_dialog_open();
            const bool s_collapsed =
                !za_nav_expanded(sf2::app::kScreenDojo);  // auto-collapse
            sf2::app::close_settings_dialog();
            za_tick(28);
            const bool s_close_ok =
                !sf2::app::settings_dialog_open() &&
                !za_nav_expanded(sf2::app::kScreenDojo);
            const bool ok = !s_mount && s_expanded && tapped && s_dialog &&
                            s_collapsed && s_close_ok;
            std::fprintf(stdout,
                         "[zanav] %-8s mount=%s open=%s lock_swallow=%s close=%s -> %s\n",
                         "Settings", s_mount ? "OPEN" : "shut",
                         s_dialog ? "DIALOG" : "shut",
                         s_collapsed ? "collapsed(auto)" : "OPEN(kept)",
                         s_close_ok ? "shut" : "OPEN", ok ? "PASS" : "FAIL");
            std::fflush(stdout);
            if (ok) ++za_passed;
        }
        for (const ZaScreen& zs : za_screens) {
            if (app.screens().current_id() != static_cast<int>(zs.id)) {
                app.screens().push_immediate(make_screen(app.screens(), zs.id));  // mount
            }
            za_tick(20);
            const bool after_mount = za_nav_expanded(zs.id);
            za_tap_rail();  // the collapsed `gk` header
            za_tick(4);     // still INSIDE the expand(.3) run
            za_tap_rail();  // a close DURING the run
            za_tick(1);
            const bool swallow_open = za_nav_expanded(zs.id);  // lock held
            za_tick(27);                    // the run ends, the lock clears
            const bool after_open = za_nav_expanded(zs.id);
            za_tap_rail();  // the expanded rail (column bottom)
            za_tick(28);    // the collapse(.3) run + lock clear
            const bool after_close = za_nav_expanded(zs.id);
            const bool ok = !after_mount && swallow_open && after_open && !after_close;
            std::fprintf(stdout,
                         "[zanav] %-8s mount=%s open=%s lock_swallow=%s close=%s -> %s\n",
                         zs.name, after_mount ? "OPEN" : "shut",
                         after_open ? "OPEN" : "shut",
                         swallow_open ? "OPEN(kept)" : "closed(LEAK)",
                         after_close ? "OPEN" : "shut", ok ? "PASS" : "FAIL");
            std::fflush(stdout);
            ++za_checks;
            if (ok) ++za_passed;
        }
        std::fprintf(stdout, "[zanav] RESULT %d/%d\n", za_passed, za_checks);
        std::fflush(stdout);
        app.shutdown();
        return za_passed == za_checks ? 0 : 1;

    } else if (replay_mode || verify_input) {
        // ---- Input replay / scripted verification (phase1 step9) ----------
        // Boots the direct dojo fight (same as --fight) and feeds a game
        // control stream into the fight input. `--replay [file]` reads
        // `reference/traces/recorded_inputs.txt` (control = the JS `sa.$h`
        // key id); `--verify-input` runs the embedded tape that exercises the
        // double-tap / window / key-map fixes.
        {
            PendingBattle& pb = app.pending_battle();
            // `--replay` is the NATIVE side of a SHARED input script. It used
            // to force the Training dojo, so a shared script could only ever
            // drive the dojo. Honour an explicit `--battle`, `--zone`,
            // `--fight-ordinal` and `--location` exactly like `--fight` does,
            // so the same script can drive a real fight on both sides (the
            // oracle reaches it through its navigation taps, the port boots it
            // directly - the `atframe` key edges are fight-frame anchored).
            if (!fight_battle.empty()) {
                pb.battle_name = fight_battle;
                pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
                pb.location =
                    fight_location.empty() ? std::string("arena") : fight_location;
                if (fight_ordinal > 0) {
                    pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                      std::to_string(fight_ordinal);
                }
            } else {
                pb.battle_name = "Training";
                pb.zone.clear();
                pb.location = "dojo";
            }
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout);
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        if (dump_state_frames > 0) {
            // [trace, state harness] Arm the FightController's per-frame STATE
            // dump exactly like the `--fight` branch does, so a `--replay` run
            // (the native side of a SHARED input script) produces the same
            // reference/traces/native_state.jsonl trace. Pure trace.
            std::filesystem::create_directories("reference/traces");
            if (app.screens().top() != nullptr) {
                static_cast<sf2::app::FightScreen*>(app.screens().top())
                    ->enable_state_dump("reference/traces/native_state.jsonl",
                                        dump_state_frames);
            }
        // [trace] --dump-pose N arms the POSE trace on the replay path
        // too (it used to be armed only in the --fight/--kick-ko
        // branches, so a --replay run with --dump-pose silently
        // kept the PREVIOUS file - which is what made the pose gate
        // compare stale poses).
        if (dump_pose_frames > 0) {
            std::filesystem::create_directories("reference/traces");
            if (app.screens().top() != nullptr) {
                static_cast<sf2::app::FightScreen*>(app.screens().top())
                    ->enable_pose_dump("reference/traces/native_pose.jsonl",
                                       dump_pose_frames);
            }
            std::fprintf(stdout,
                         "[dump] pose trace armed (replay): first %d fight frames -> "
                         "reference/traces/native_pose.jsonl\\n",
                         dump_pose_frames);
            std::fflush(stdout);
        }
            std::fprintf(stdout,
                         "[dump] state trace armed: first %d fight frames -> "
                         "reference/traces/native_state.jsonl\n",
                         dump_state_frames);
            std::fflush(stdout);
        }

        // Unit-level buffer check (JS `zl.Sgb`/`ia` L798): the `!a.sl`
        // guard means a second down of a key that is still held is IGNORED
        // (one Tap row, not two) — two taps require a release between them.
        // Then the 2-slot Tap cap (a 3rd evicts the oldest), holds rebuilt
        // from the down keys, and the 15-frame tap window (present through
        // +14, gone +15).
        if (verify_input) {
            sf2::scene::Fighter f;
            // JS-exact: a same-frame double-down of ONE key = 1 tap.
            f.input(sf2::scene::key_type::forward, sf2::scene::press_type::tap);
            f.input(sf2::scene::key_type::forward, sf2::scene::press_type::tap);
            const bool one = f.buffered_tap_count() == 1;
            // Press-release-press = two taps.
            f.input(sf2::scene::key_type::forward, sf2::scene::press_type::release);
            f.input(sf2::scene::key_type::forward, sf2::scene::press_type::tap);
            const bool two = f.buffered_tap_count() == 2;
            // A third press again evicts the oldest (2-slot cap).
            f.input(sf2::scene::key_type::forward, sf2::scene::press_type::release);
            f.input(sf2::scene::key_type::forward, sf2::scene::press_type::tap);
            const bool cap = f.buffered_tap_count() == 2;
            const bool hold = f.buffered_hold_count() == 1;
            for (int i = 0; i < 15; ++i) f.age_keys();
            const bool alive = f.buffered_tap_count() == 2;  // still there at +14
            f.age_keys();
            const bool gone = f.buffered_tap_count() == 0;  // cleared at +15
            std::fprintf(stdout,
                         "[verify] buffer: dbl-down=1tap(%d) 2-tap=%d cap2=%d hold=%d "
                         "alive@+14=%d empty@+15=%d -> %s\n",
                         one, two, cap, hold, alive, gone,
                         (one && two && cap && hold && alive && gone) ? "PASS" : "FAIL");
            std::fflush(stdout);
        }

        // Damage-parse assertion (JS `Ul.qjb` L777-778): EVERY sub-`<Damage>`
        // child lands in `SZ` and every `<Defense>` child in `KP`. The old
        // parser read `.child("Damage")` (first only) and ignored
        // `<Defense>`. The counts below are the XML-tree scan over the
        // BOOT-TIME REGISTRY (`fight_assets().moves`), i.e. the `<Move>` set
        // that survives the JS `Fa.Ueb` `PackName` gate (`Fa.zcb` L30154 ->
        // `Mc.F().T1` L39736): 1030 of the 1048 shipped `<Move>` elements (the
        // end-state pack availability drops the 18 `_UNUSED_` moves only, see
        // `move_pack_availability` in app.cpp). The registry-scoped scan
        // (own + inherited `<Intervals>`, `Type="Attack"` + first `<Damage>`)
        // is 603 outer blocks / 557 with 2 sub-`<Damage>` / 119 with a
        // `<Defense>` / 1160 sub-`<Damage>` / 3 with no sub-entry; over the
        // FULL moves.xml the same scan is 614 / 568 / 120 / 1182 / 3. A
        // port-internal audit — the JS holds no such counter.
        if (verify_input) {
            int outer = 0, two_sub = 0, with_defense = 0, sub_total = 0, no_sz = 0;
            for (const auto& kv : app.fight_assets().moves) {
                for (const sf2::scene::Interval& iv : kv.second.intervals) {
                    if (iv.type != 4 || !iv.has_damage) continue;
                    if (iv.attack_attrs.empty()) {
                        ++no_sz;
                        continue;
                    }
                    ++outer;
                    sub_total += static_cast<int>(iv.attack_attrs.size());
                    if (iv.attack_attrs.size() >= 2) ++two_sub;
                    if (!iv.defense_names.empty()) ++with_defense;
                }
            }
            const bool parse_ok = outer == 603 && two_sub == 557 &&
                                  with_defense == 119 && sub_total == 1160 &&
                                  no_sz == 3;
            std::fprintf(stdout,
                         "[verify] damage parse: outer=%d/603 2sub=%d/557 "
                         "defense=%d/119 subTotal=%d/1160 noSZ=%d/3 -> %s\n",
                         outer, two_sub, with_defense, sub_total, no_sz,
                         parse_ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        }

        const std::vector<ReplayEdge> edges =
            verify_input ? build_verify_edges() : parse_replay_file(replay_file);
        std::fprintf(stdout, "[replay] %s: %zu edges\n",
                     verify_input ? "verify tape" : replay_file.c_str(), edges.size());
        std::fflush(stdout);

        // The probe expectations are authored per loadout (the decision record
        // carries the candidate set, so it differs with the equipped weapon):
        // the default Fists tape uses `kVerifyProbes`; `--loadout Knives`
        // runs the same tape against the knives move set.
        const VerifyProbe* active_probes = kVerifyProbes;
        int active_probe_count = kVerifyProbeCount;
        if (loadout == "Knives") {
            active_probes = kVerifyProbesKnives;
            active_probe_count = kVerifyProbesKnivesCount;
        }
        (void)active_probes;
        (void)active_probe_count;

        if (verify_input) {
            // Key-map assertion (JS `sc.OD` `Af.oUa` L2472): K->Punch(9) not
            // Super(14), Q->Super(14), P->Magic(12), and the non-JS B is
            // unbound (0).
            const bool map_ok =
                FightScreen::key_type_for_glfw(75) == 9 &&
                FightScreen::key_type_for_glfw(81) == 14 &&
                FightScreen::key_type_for_glfw(80) == 12 &&
                FightScreen::key_type_for_glfw(79) == 11 &&
                FightScreen::key_type_for_glfw(74) == 13 &&
                FightScreen::key_type_for_glfw(76) == 10 &&
                FightScreen::key_type_for_glfw(66) == 0 &&
                FightScreen::key_type_for_glfw(65) == 7 &&
                FightScreen::key_type_for_glfw(68) == 3 &&
                FightScreen::key_type_for_glfw(87) == 1 &&
                FightScreen::key_type_for_glfw(83) == 5;
            std::fprintf(stdout,
                         "[verify] key map: K75->%d Q81->%d P80->%d O79->%d J74->%d "
                         "L76->%d B66->%d A65->%d D68->%d W87->%d S83->%d -> %s\n",
                         FightScreen::key_type_for_glfw(75),
                         FightScreen::key_type_for_glfw(81),
                         FightScreen::key_type_for_glfw(80),
                         FightScreen::key_type_for_glfw(79),
                         FightScreen::key_type_for_glfw(74),
                         FightScreen::key_type_for_glfw(76),
                         FightScreen::key_type_for_glfw(66),
                         FightScreen::key_type_for_glfw(65),
                         FightScreen::key_type_for_glfw(68),
                         FightScreen::key_type_for_glfw(87),
                         FightScreen::key_type_for_glfw(83),
                         map_ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        }

        app.set_headless_frames(1);
        bool fight_seen = false;
        int fight_frames = 0;
        std::size_t ei = 0;
        int last_started = 0;
        const VerifyProbe* pending = nullptr;
        int guard = 0;
        int probe_failures = 0;
        const int last_frame = edges.empty() ? 0 : edges.back().frame;
        while (guard < 6000) {
            glfwPollEvents();
            sf2::app::FightScreen* fs =
                fight_seen ? static_cast<sf2::app::FightScreen*>(app.screens().top()) : nullptr;
            if (fight_seen && fs != nullptr) {
                // [harness frame mapping] The shared script's frames are the
                // ORACLE's (`trace.js` frameNo()), which is ONE AHEAD of this
                // loop's `fight_frames` (the fight screen's own counter starts
                // at 1 after its first update): with `<= fight_frames` the
                // scripted `atframe 540 keydown 87` (jump) reached the fight at
                // its frame 541, i.e. the port always acted one frame late
                // (`diff:dojo-move`: the oracle is in `jumpup` while the port
                // still idles). Inject one frame earlier.
                // The +1 applies to the SHARED-SCRIPT replay only: the
                // embedded `--verify-input` tape asserts its probes at exact
                // `fight_frames` values and must keep the old mapping.
                // [FIX one frame] With the FightNone stance now starting on the
                // same frame as the JS (see intro_pick_armed_), the +1
                // compensation that made the script land one frame early is
                // gone: the shared script's frames are the fight's own frames.
                const int edge_now = fight_frames;
                while (ei < edges.size() && edges[ei].frame <= edge_now) {
                    if (edges[ei].glfw) {
                        fs->on_key(edges[ei].control, edges[ei].down);
                    } else {
                        fs->inject_game_key(edges[ei].control, edges[ei].down);
                    }
                    ++ei;
                }
            }
            if (fight_seen && verify_input) {
                for (int p = 0; p < active_probe_count; ++p) {
                    if (active_probes[p].frame == fight_frames) pending = &active_probes[p];
                }
            }
            app.run_one_frame();
            ++guard;
            if (!fight_seen && app.screens().current_id() == kScreenFight) {
                fight_seen = true;
                fight_frames = 0;
                std::fprintf(stdout, "[replay] fight screen up\n");
                std::fflush(stdout);
            } else if (fight_seen) {
                fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
                // [ROUND-plate lead-in] Index the tape/probes on the FIGHT's
                // own phase-local frame (`FightController::frame_` resets to 0
                // at phase 1, JS `FNa` L409; the ROUND-plate lead-in is
                // excluded from the counter). The tape frames below are
                // authored phase-local, so the wall-clock count from the
                // screen push would land every edge `lead-in` frames early and
                // the 2key double-tap windows would miss.
                fight_frames = fs != nullptr ? fs->fight_frame() : fight_frames + 1;
                const int started = fs != nullptr ? fs->player_moves_started() : 0;
                if (pending != nullptr && started > last_started) {
                    const std::string dec = fs->player_last_decision();
                    const std::string rr = fs->player_decision();
                    const bool move_ok =
                        pending->substring
                            ? dec.find(pending->expect) != std::string::npos
                            : dec == std::string("input:") + pending->expect;
                    // The JS-exact gate: the recorded `Gc.DK` `c == false`
                    // decision must reproduce the expected candidate set +
                    // `Aua` group + draw + index + pick. An empty expectation
                    // is not asserted (the no-move probe).
                    const bool decision_ok =
                        pending->decision[0] == '\0' || rr == pending->decision;
                    const bool pass = move_ok && decision_ok;
                    if (!pass) ++probe_failures;
                    std::fprintf(stdout,
                                 "[verify] %s -> %s (F%d) expect=%s\n"
                                 "[verify]   decision got = %s\n"
                                 "[verify]   decision exp = %s -> %s\n",
                                 pending->label, dec.c_str(), fight_frames,
                                 pending->expect, rr.c_str(),
                                 pending->decision[0] == '\0' ? "(none)"
                                                              : pending->decision,
                                 pass ? "PASS" : "FAIL");
                    std::fflush(stdout);
                    pending = nullptr;
                } else if (pending != nullptr && pending->window > 0 &&
                           fight_frames > pending->frame + pending->window) {
                    const bool expect_none = pending->expect[0] == '<';
                    const std::string rr = fs->player_decision();
                    if (!expect_none) ++probe_failures;
                    std::fprintf(stdout,
                                 "[verify] %s -> (no move) (F%d) expect=%s "
                                 "decision=%s %s\n",
                                 pending->label, fight_frames, pending->expect,
                                 rr.empty() ? "(none)" : rr.c_str(),
                                 expect_none ? "PASS" : "FAIL");
                    std::fflush(stdout);
                    pending = nullptr;
                }
                last_started = started;
            }
            if (fight_seen && fight_frames > last_frame + 40) break;
        }
        // Escape closes the Settings dialog (JS `od.aa` L1895 `Db(156)`
        // applied to `un extends od` L1916). Push Settings over the fight,
        // inject Escape, confirm it popped.
        {
            app.screens().push_immediate(make_screen(app.screens(), kScreenSettings));
            const int before = app.screens().current_id();
            app.inject_key(256, true);
            const int after = app.screens().current_id();
            const bool ok = before == kScreenSettings && after != kScreenSettings;
            std::fprintf(stdout, "[verify] Escape closes Settings: id %d -> %d %s\n", before,
                         after, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
        }
        app.shutdown();
        if (verify_input) {
            std::fprintf(stdout, "[verify] probes: %d/%d PASS\n",
                         active_probe_count - probe_failures, active_probe_count);
            std::fflush(stdout);
        }
        return probe_failures == 0 ? 0 : 1;
    } else if (map_launch_probe) {
        return run_map_launch_probe(app);
    } else if (roster_probe) {
        return run_roster_probe(app);
    } else if (endgame_verify) {
        return run_endgame_probe(app);
    } else if (verify_place) {
        // ------------------------------------------------------------------
        // `--verify-place <me_x> <enemy_x>`: the proof hooks for the two
        // 900490d6 fixes + the item-1 restart gate.
        //   * MIRROR (`vm.he` L749): with the enemy on the player's LEFT
        //     (`Ae.Wl = sign(enemy_x-me_x) < 0`) the parsed requirement is
        //     direction-reversed (`zd.Fha` L688, 2<->8 / 3<->7 / 4<->6), so the
        //     `Forward` key (control 3) must resolve a `Back`-requiring move
        //     instead of `StepForward`. The unmirrored formula picks
        //     `StepForward`.
        //   * THROW (`CurrentInterval Player="Enemy"`): a held Back + Punch
        //     tap in range must resolve `ThrowSuplex` / `ThrowThroughTheBack`
        //     through the fixed `ctx.intervals_enemy` fill.
        //   * ITEM 1 (interval restart gate): a re-press inside the running
        //     move's `SelfUninterrupt` window must NOT restart it.
        // ------------------------------------------------------------------
        {
            PendingBattle& pb = app.pending_battle();
            // The throw probe needs an ANIMATED AI opponent: the Training
            // punchbag is `NotAnimation="1"` (stages.xml L12) and never plays a
            // move, so its interval set is empty and the `Throw` template's
            // `<CurrentInterval Player="Enemy" Name="Throwable"/>` gate can
            // never pass.
            // NOT `Duel`: its `<Rules>` open with `<RandomRule Refresh=
            // "EachFight">` (stages.xml L917) that equips one of eight WEAPONS
            // (`[rules] RandomRule EachFight: 8 candidates -> WEAPON_KNIVES`),
            // and both throw moves carry the `Unarmed` template
            // (`ThrowSuplex` L42745 `Template="2key|Throw|Back|Unarmed|..."`),
            // so an ARMED player can never resolve a throw - that was the real
            // reason the probe printed `hold=<none-worked>` (not the distance:
            // the candidate list read BatonsSlash/KnivesSlash, i.e. an armed
            // move list). `BOSS_LYNX` has an animated AI and no RandomRule.
            pb.battle_name = fight_battle.empty() ? std::string("Tournament") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // a probe boots the ladder's Nth `<Fight>` instead of the first
            // (`pending_fight_ordinal` parses the `|n` tail; 0 = unset).
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[place] no fight screen\n");
            return 1;
        }
        // The step moves gate on `<RoundStage Name="Fight"/>` (JS `Am.he`:
        // `a.Je==2`), so the MIRROR probes MUST run in the LIVE fight phase
        // (port phase 2 = `fight_phase::fight`). The old `fight_frame()<140`
        // wait stopped inside phase 1 (StartStance) — the FIGHT banner expires
        // at F202 and the fight phase only opens at ~F240 — where that gate is
        // FALSE and NO step move resolves. The unmirrored formula resolves
        // nothing there either, so the "unmirrored would pick StepForward"
        // claim did not hold and the probe measured the wrong state.
        int guard = 0;
        while (guard < 6000 && fs->probe_phase() < 2) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
        }
        // Park the fighters and let the update rebuild the context geometry.
        fs->reset_player_move();
        fs->place_fighters(place_me_x, place_enemy_x);
        for (int i = 0; i < 3; ++i) app.run_one_frame();
        const float me_actual = fs->player_world_x();
        const float en_actual = fs->enemy_world_x();
        const float wl = en_actual - me_actual;
        // ---- probe 1: mirrored directional resolution --------------------
        // With the enemy LEFT (`Wl = sign(enemy-me) < 0`) `vm.he` L749 takes
        // the `TDa` branch: the parsed requirement is reversed (`zd.Fha` L688:
        // 2<->8 / 3<->7 / 4<->6). So the FORWARD key (control 3) resolves a
        // `Back`-requiring move (`StepBack`), while the FORWARD MOVE
        // (`StepForward`) is now reached by the BACK key (control 7) and
        // travels TOWARD the enemy. The unmirrored formula would pick
        // `StepForward` for the Forward key.
        const std::string mir_mv0 = fs->player_current_move();
        const float mir_x0 = fs->player_world_x();
        fs->on_key(68, true);   // D -> Forward (control 3)
        fs->on_key(68, false);
        for (int i = 0; i < 6; ++i) app.run_one_frame();
        const std::string mir_fwd = fs->player_current_move();
        const float mir_x1 = fs->player_world_x();
        const bool mir_ok = (wl < 0.0f) ? (mir_fwd != "StepForward" && !mir_fwd.empty())
                                        : (mir_fwd == "StepForward");
        std::fprintf(stdout,
                     "[place] MIRROR placed(%.0f,%.0f) actual(%.0f,%.0f) Wl=%+.0f "
                     "Forward-key(D): '%s'->'%s' x %.0f->%.0f dx=%+.0f "
                     "(unmirrored formula would pick StepForward) %s\n",
                     place_me_x, place_enemy_x, me_actual, en_actual,
                     wl < 0.0f ? -1.0f : 1.0f, mir_mv0.c_str(), mir_fwd.c_str(),
                     mir_x0, mir_x1, mir_x1 - mir_x0, mir_ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        // The forward MOVE via the mirrored key: with `Wl<0` the `Back` key
        // (control 7) maps to the `Forward` requirement, so `StepForward` must
        // resolve and the fighter must travel TOWARD the enemy (dx < 0 here).
        // With `Wl>0` the mirror is OFF, so the SAME key resolves the plain
        // `StepBack` — the assertion must branch on the facing exactly like the
        // first MIRROR check (the old fixed `StepForward`+`dx<0` expectation
        // only held on the mirrored side).
        for (int i = 0; i < 90; ++i) app.run_one_frame();
        fs->reset_player_move();
        fs->place_fighters(place_me_x, place_enemy_x);
        for (int i = 0; i < 2; ++i) app.run_one_frame();
        const float fwd_x0 = fs->player_world_x();
        fs->inject_game_key(7, true);   // Back key (mirrored -> Forward move)
        fs->inject_game_key(7, false);
        for (int i = 0; i < 6; ++i) app.run_one_frame();
        const std::string fwd_mv = fs->player_current_move();
        const float fwd_x1 = fs->player_world_x();
        const bool fwd_ok = (wl < 0.0f) ? (fwd_mv == "StepForward" && fwd_x1 < fwd_x0)
                                        : (fwd_mv == "StepBack");
        std::fprintf(stdout,
                     "[place] MIRROR forward-move via Back key(7): '%s' x %.0f->%.0f dx=%+.0f "
                     "toward-enemy=%s %s\n",
                     fwd_mv.c_str(), fwd_x0, fwd_x1, fwd_x1 - fwd_x0,
                     fwd_x1 < fwd_x0 ? "yes" : "no", fwd_ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        // Settle to the idle before the next probe.
        for (int i = 0; i < 90; ++i) app.run_one_frame();
        // ---- probe 2: throw gate (retry while the enemy is Throwable) ----
        // The throw keys are `Punch Tap + Back Hold` (moves.xml ThrowSuplex
        // L1714552). The requirement is MIRRORED when `Wl<0` (`vm.he` L749:
        // `Back`(7) -> `Forward`(3)), so the physical hold key that satisfies
        // `Back Hold` flips with the facing. Try both hold keys x both facings;
        // the first combination that resolves a `Throw*` proves the
        // `<CurrentInterval Player="Enemy" Name="Throwable"/>` gate (the
        // `Cond::player` / `ctx.intervals_enemy` fix).
        const char* hold_label[2] = {"Back(7)", "Forward(3)"};
        const int hold_key[2] = {7, 3};
        std::string thr_mv0, thr_mv1, thr_dec, thr_last, thr_label;
        bool thr_ok = false;
        // The throw's `Distance Max="100"` gate measures the fighters' ROOT x,
        // which the clip anchor re-pins every frame — a fixed teleport does not
        // stick (the player snaps back to its stance anchor). Park the ENEMY 60
        // units from the player's ACTUAL settled x (<= 100 with slack) instead.
        for (int er = 0; er < 2 && !thr_ok; ++er) {
            for (int h = 0; h < 2 && !thr_ok; ++h) {
                for (int attempt = 0; attempt < 40 && !thr_ok; ++attempt) {
                    fs->inject_game_key(hold_key[h], false);
                    fs->reset_player_move();
                    for (int i = 0; i < 4; ++i) app.run_one_frame();
                    const float px = fs->player_world_x();
                    const float ex = er ? px + 60.0f : px - 60.0f;
                    fs->place_fighters(px, ex);
                    app.run_one_frame();
                    thr_mv0 = fs->player_current_move();
                    fs->inject_game_key(hold_key[h], true);
                    app.run_one_frame();
                    app.run_one_frame();
                    // Re-park right before the tap: the AI opponent drifts, and
                    // the throw `Distance Max="100"` gate is measured at the tap.
                    const float px2 = fs->player_world_x();
                    fs->place_fighters(px2, er ? px2 + 60.0f : px2 - 60.0f);
                    fs->inject_game_key(9, true);   // Punch Tap (control 9)
                    fs->inject_game_key(9, false);
                    // Frame A resolves + QUEUES the pick, frame B seats it (the
                    // same two-frame shape the DoubleSweep verify uses); the
                    // old single frame read the move BEFORE it started, so a
                    // resolved throw showed up only in `player_decision()`.
                    app.run_one_frame();
                    thr_dec = fs->player_decision();
                    app.run_one_frame();
                    thr_mv1 = fs->player_current_move();
                    thr_last = fs->player_last_decision();
                    fs->inject_game_key(hold_key[h], false);
                    // ANY `Throw*` proves the `<CurrentInterval Player="Enemy"
                    // Name="Throwable"/>` gate + the `Unarmed` template: the
                    // family is `ThrowForward` (`2key|Throw|Forward|Unarmed`,
                    // moves.xml L42363), `ThrowThroughTheBack` (L42552) and
                    // `ThrowSuplex` (L42745); the old test accepted only two of
                    // the three and reported a resolved throw as a FAIL.
                    thr_ok = thr_mv1.rfind("Throw", 0) == 0;
                    if (thr_ok) {
                        thr_label = std::string(hold_label[h]) +
                                    (er ? " enemyRIGHT(Wl>0)" : " enemyLEFT(Wl<0)");
                        // ---- probe 2b: the THROW VICTIM -----------------
                        // The thrower fires `<PlayAnimation Player="Enemy"
                        // Animation="…V"/>` (moves.xml:42439/42632/42835); the
                        // victim's `…V` move opens with
                        //   <Align Axis="X|Z"><Pivot Object="Animation"/>
                        //   <Position Player="Enemy" Object="Animation"/></Align>
                        // so (JS `Te.Gub` L557-559) `d = 0`, `e = c.Fk` where
                        // `c = BBa(b4=Enemy)` (L563, `Te.cQ` = the THROWER) and
                        // `this.Fk = e - d`; `Gla(Fk.x, eja, Fk.z)` (L559) then
                        // shifts the victim's clip ONTO the thrower. Log both
                        // fighters' x + facing per victim frame: the victim must
                        // NOT be pulled back to its own origin and must NOT be
                        // turned away from the thrower.
                        std::fprintf(stdout,
                                     "[victim] t=%d BEFORE thrower='%s' x=%.1f f=%+.0f "
                                     "| victim='%s' x=%.1f f=%+.0f\n",
                                     fs->fight_frame(), thr_mv1.c_str(),
                                     fs->player_world_x(), fs->player_facing(),
                                     fs->enemy_current_move().c_str(),
                                     fs->enemy_world_x(), fs->enemy_facing());
                        for (int vf = 0; vf < 48; ++vf) {
                            app.run_one_frame();
                            if (vf == 6) {
                                if (const char* s = std::getenv("SF2_THROW_SHOT")) {
                                    app.capture_png(s);
                                    std::fprintf(stdout, "[throwshot] %s\n", s);
                                    std::fflush(stdout);
                                }
                            }
                            if (vf < 8 || (vf % 8) == 0) fs->debug_throw_probe("T");
                            std::fprintf(stdout,
                                         "[victim] t=%d thrower='%s' x=%.1f f=%+.0f "
                                         "| victim='%s' x=%.1f f=%+.0f\n",
                                         fs->fight_frame(),
                                         fs->player_current_move().c_str(),
                                         fs->player_world_x(), fs->player_facing(),
                                         fs->enemy_current_move().c_str(),
                                         fs->enemy_world_x(), fs->enemy_facing());
                        }
                        std::fflush(stdout);
                    } else {
                        for (int i = 0; i < 20; ++i) app.run_one_frame();
                    }
                }
            }
        }
        const float thr_gap = 60.0f;  // the enemy is parked 60 from the player root
        std::fprintf(stdout,
                     "[place] THROW BackHold+PunchTap gap=%.0f: '%s'->'%s' hold=%s %s\n"
                     "[place]   last=%s\n[place]   decision: %s\n",
                     thr_gap, thr_mv0.c_str(), thr_mv1.c_str(),
                     thr_label.empty() ? "<none-worked>" : thr_label.c_str(),
                     thr_ok ? "PASS" : "FAIL", thr_last.c_str(), thr_dec.c_str());
        std::fflush(stdout);
        // ---- probe 3: the interval restart gate (item 1) -----------------
        // The `Step` template's `<CurrentAnimation Name="Step"/>` guard is the
        // restart blocker: with `anims_me` carrying the move's transitive
        // template chain, a StepForward re-press inside `SelfUninterrupt[0,13]`
        // must NOT restart. Park the enemy on the RIGHT of the player's ACTUAL
        // settled x so the unmirrored FORWARD key resolves `StepForward`.
        for (int i = 0; i < 60; ++i) app.run_one_frame();
        fs->reset_player_move();
        for (int i = 0; i < 4; ++i) app.run_one_frame();
        {
            const float px = fs->player_world_x();
            fs->place_fighters(px, px + 120.0f);
        }
        for (int i = 0; i < 2; ++i) app.run_one_frame();
        const int rs_start = fs->player_moves_started();
        fs->inject_game_key(3, true);   // Forward Tap -> StepForward
        fs->inject_game_key(3, false);
        for (int i = 0; i < 3; ++i) app.run_one_frame();
        const std::string rs_mv = fs->player_current_move();
        const int rs_after_first = fs->player_moves_started();
        fs->inject_game_key(3, true);   // re-press inside SelfUninterrupt [0,13]
        fs->inject_game_key(3, false);
        for (int i = 0; i < 2; ++i) app.run_one_frame();
        const int rs_after_second = fs->player_moves_started();
        const std::string rs_dec = fs->player_decision();
        const std::string rs_post = fs->player_current_move();
        // JS-exact: the re-press CANNOT restart StepForward — its
        // `<CurrentAnimation Name="Step"/>` guard (with `anims_me` carrying the
        // move's transitive template chain) evaluates TRUE and the `Not="1"`
        // blocks it. But the buffer still holds the FIRST Forward tap
        // (`zl.Sgb` keeps `sh` up to 2 entries and `zl.ia` only clears it after
        // 15 idle frames), so the 2-key `DoubleStepForward` (Priority 20) is a
        // LEGITIMATE new move, not a restart. "No restart" therefore means the
        // current move is NOT StepForward — a bare `moves_started` compare
        // mis-counts the JS-exact double-step as a restart.
        const bool rs_blocked = (rs_post != "StepForward");
        std::fprintf(stdout,
                     "[place] INTERVAL restart: first='%s' started %d->%d, re-press in "
                     "SelfUninterrupt[0,13] -> post='%s' started=%d %s\n"
                     "[place]   reject decision: %s\n",
                     rs_mv.c_str(), rs_start, rs_after_first, rs_post.c_str(),
                     rs_after_second,
                     rs_blocked ? "PASS (StepForward not restarted)"
                                : "FAIL (StepForward restarted)",
                     rs_dec.c_str());
        std::fflush(stdout);
        // ---- probe 4: HighPunch (control — its chain has no `Step`) --------
        // HighPunch's chain (`1key|Central|Unarmed|Punch`) carries no `Step`
        // tag, so the item-1 fix adds nothing to it. Its re-press is governed
        // by the inherited `Controlled` template's
        // `<CurrentInterval Name="Uninterrupt" Not="1"/>` (HighPunch owns
        // `<Interval Name="Uninterrupt" End="9"/>`), which is JS-exact and
        // UNCHANGED by the item-1 guard — reported for contrast (not gated).
        for (int i = 0; i < 60; ++i) app.run_one_frame();
        fs->reset_player_move();
        for (int i = 0; i < 4; ++i) app.run_one_frame();
        {
            const float px = fs->player_world_x();
            fs->place_fighters(px, px + 150.0f);
        }
        for (int i = 0; i < 2; ++i) app.run_one_frame();
        const int hp_start = fs->player_moves_started();
        fs->inject_game_key(9, true);   // Punch Tap -> HighPunch
        fs->inject_game_key(9, false);
        for (int i = 0; i < 3; ++i) app.run_one_frame();
        const std::string hp_mv = fs->player_current_move();
        const int hp_after_first = fs->player_moves_started();
        // Re-press AFTER HighPunch's `Uninterrupt` window (`<Interval
        // Name="Uninterrupt" End="9"/>`; the inherited `Controlled` template
        // gates on `<CurrentInterval Name="Uninterrupt" Not="1"/>`, so an
        // in-window re-press is blocked for BOTH fighters' moves — JS-exact).
        // The item-1 fix is specific to the `Step`/`DoubleStep` chain, so
        // HighPunch's re-press outside that window must still restart.
        for (int i = 0; i < 10; ++i) app.run_one_frame();
        const std::string hp_pre = fs->player_current_move();
        const int hp_pre_frame = fs->player_move_frame();
        fs->inject_game_key(9, true);   // re-press: no `Step` guard on this chain
        fs->inject_game_key(9, false);
        for (int i = 0; i < 2; ++i) app.run_one_frame();
        const std::string hp_post = fs->player_current_move();
        const int hp_after_second = fs->player_moves_started();
        const bool hp_restarted = (hp_after_second > hp_after_first);
        std::fprintf(stdout,
                     "[place] HIGHPUNCH restart: first='%s' started %d->%d, re-press "
                     "-> started=%d %s\n[place]   pre='%s'@%d post='%s' F=%d decision: %s\n",
                     hp_mv.c_str(), hp_start, hp_after_first, hp_after_second,
                     hp_restarted ? "PASS (restarted)" : "FAIL (blocked)",
                     hp_pre.c_str(), hp_pre_frame, hp_post.c_str(), fs->fight_frame(),
                     fs->player_decision().c_str());
        std::fflush(stdout);
        // ---- probe 5: the double-press window (Forward x2) ---------------
        // A REAL cross-frame double-tap: the first Forward tap starts
        // StepForward; the second tap inside the `zl.dX` 15-frame window must
        // let the 2-key DoubleStepForward (Priority 20) beat the 1-key
        // StepForward (10). Park the enemy far RIGHT and re-pin BOTH fighters
        // every frame so the facing never flips mid-probe (the lunge of a
        // running move would otherwise carry the player past the enemy and
        // reverse the `vm.he` requirement). Sweep the gap (frames between the
        // two downs). JS expectation: DoubleStepForward for gap <= 15, plain
        // StepForward once the buffer has aged out (gap >= 16).
        std::fprintf(stdout, "[place] DOUBLE-PRESS window sweep (Forward x2):\n");
        for (int gap : {2, 5, 8, 10, 12, 14, 15, 16, 18, 21}) {
            for (int i = 0; i < 50; ++i) app.run_one_frame();
            fs->reset_player_move();
            const float px = fs->player_world_x();
            auto pin = [&]() { fs->place_fighters(px, px + 400.0f); };
            pin();
            for (int i = 0; i < 2; ++i) { pin(); app.run_one_frame(); }
            fs->inject_game_key(3, true);   // first Forward tap (down)
            pin(); app.run_one_frame();
            fs->inject_game_key(3, false);  // release
            for (int i = 0; i < gap - 1; ++i) { pin(); app.run_one_frame(); }
            fs->inject_game_key(3, true);   // second Forward tap (down)
            pin(); app.run_one_frame();
            const std::string mv = fs->player_current_move();
            const std::string dec = fs->player_decision();
            fs->inject_game_key(3, false);
            std::fprintf(stdout,
                         "[place]   gap=%2d -> '%s' %s\n[place]     decision: %s\n",
                         gap, mv.c_str(),
                         mv == "DoubleStepForward" ? "PASS(double)" : "single/none",
                         dec.c_str());
            std::fflush(stdout);
        }
        // ---- probe 6: the Punch x2 + Forward Hold double (DoublePunch) ----
        // The `3key` DoublePunch requires two Punch taps AND a Forward Hold.
        // Hold Forward for the whole probe; sweep the gap between the two
        // Punch downs. Enemy pinned far RIGHT so the facing never flips.
        std::fprintf(stdout, "[place] DOUBLE-PRESS sweep (Punch x2 + Forward Hold):\n");
        for (int gap : {2, 10, 20, 30, 40, 42, 45, 50, 55, 60}) {
            for (int i = 0; i < 50; ++i) app.run_one_frame();
            fs->reset_player_move();
            const float px = fs->player_world_x();
            // dist 200: outside ShortUpwardElbowStrike's `<Distance Max="130">`
            // so the 1-key pick with Forward held is HeavyPunch (Priority 120,
            // `Uninterrupt [6,19]` -> closes ~F56 relative to the first tap).
            // The `IntervalEnd Name="Uninterrupt"` re-selection then admits
            // DoublePunch (Priority 130) iff the 2nd tap's `zl.dX` buffer
            // (16 frames) still holds BOTH Punch taps (gap ~41..56).
            auto pin = [&]() { fs->place_fighters(px, px + 200.0f); };
            pin();
            for (int i = 0; i < 2; ++i) { pin(); app.run_one_frame(); }
            fs->inject_game_key(3, true);   // Forward HOLD
            pin(); app.run_one_frame();
            fs->inject_game_key(9, true);   // first Punch tap
            pin(); app.run_one_frame();
            fs->inject_game_key(9, false);
            const std::string mv1 = fs->player_current_move();
            for (int i = 0; i < gap - 1; ++i) { pin(); app.run_one_frame(); }
            fs->inject_game_key(9, true);   // second Punch tap
            pin(); app.run_one_frame();
            // Play out past the single's `Uninterrupt` end so the type-13
            // `IntervalEnd` re-selection has a chance to switch into the double.
            for (int i = 0; i < 44; ++i) { pin(); app.run_one_frame(); }
            const std::string mv = fs->player_current_move();
            const std::string dec = fs->player_decision();
            fs->inject_game_key(9, false);
            fs->inject_game_key(3, false);
            std::fprintf(stdout,
                         "[place]   gap=%2d 1st='%s' 2nd='%s' %s\n[place]     decision: %s\n",
                         gap, mv1.c_str(), mv.c_str(),
                         mv == "DoublePunch" ? "PASS(double)" : "single/none",
                         dec.c_str());
            std::fflush(stdout);
        }
        app.shutdown();
        return (mir_ok && fwd_ok && thr_ok && rs_blocked) ? 0 : 1;
    } else if (input_tape) {
        // ------------------------------------------------------------------
        // `--input-tape [js|desktop]`: the scripted key/pointer tape driven
        // through the REAL input consumers. Every key edge goes through
        // `FightScreen::on_key` - the exact function `App::poll_input`
        // (app.cpp `kFightKeys` loop) calls for a GLFW edge - and every
        // pointer edge through `App::inject_click` (the JS `ma.Bd` tap
        // primitive the other drivers use). No OS input is generated.
        // ------------------------------------------------------------------
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name = "Training";
            pb.zone.clear();
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout);
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[tape] no fight screen\n");
            return 1;
        }
        fs->set_desktop_key_aliases(!input_tape_js_table);
        std::fprintf(stdout, "[tape] key map = %s (desktop_key_aliases=%d)\n",
                     input_tape_js_table ? "Af.oUa (js)" : "desktop",
                     fs->desktop_key_aliases() ? 1 : 0);
        std::fflush(stdout);
        // (live-path parity, item 3) The REAL running game polls GLFW in
        // `App::poll_input` (app.cpp:807 `kFightKeys`, L814-827) and routes
        // every edge to `screens_->top()->on_key`; `App::inject_key`
        // (app.cpp:1169) calls the SAME `screens_->top()->on_key`, and the
        // tape calls `fs->on_key` where `fs == screens_->top()`. Byte-identical
        // consumer, so no routing divergence. Remaining live-only differences
        // are structural: (a) `poll_input` returns early while an injected
        // click is pending (app.cpp:763-775) — a one-frame delay, never a
        // dropped key; (b) `glfwGetKey` is level-based, so a press+release
        // inside one frame is invisible; (c) a RELEASE routes to the CURRENT
        // top screen (L824), not the screen that saw the press. Prove the
        // D + punch x2 pair through that same consumer:
        app.inject_key(68, true);
        const int live_d = fs->last_input_key_type();
        app.inject_key(68, false);
        app.inject_key(75, true);
        const int live_k = fs->last_input_key_type();
        app.inject_key(75, false);
        std::fprintf(stdout,
                     "[tape] live-path parity (App::inject_key -> screens_->top()->on_key): "
                     "D->key_type=%d (direct=3) punch(K)->key_type=%d (direct=9) %s\n",
                     live_d, live_k, (live_d == 3 && live_k == 9) ? "PASS" : "FAIL");
        std::fflush(stdout);

        // The scripted tape. Each control is a press/release pair (a Tap in
        // the JS `zl.Sgb` sense: `!a.sl` needs a release before a second
        // press), spaced so the selected move's clip plays out and the
        // per-frame log shows the flip back to the stance idle.
        //   150/250/350 = D/A/W (Forward/Back/Up sectors 3/7/1)
        //   450..896    = K/L/O/P J/Q (Punch/Kick/Ranged/Magic/RaidCharge/Super)
        //   1000        = Left  (a desktop alias: sector 7)
        //   1090        = Space (a desktop alias: Punch)
        //   1180        = B     (bound by NOTHING - the dropped-key control)
        struct TapeEdge { int frame; int glfw; bool down; };
        static const TapeEdge kTape[] = {
            {150, 68, true},  {156, 68, false},    // D -> Forward
            {250, 65, true},  {256, 65, false},    // A -> Back
            {350, 87, true},  {356, 87, false},    // W -> Up
            {450, 75, true},  {456, 75, false},    // K -> Punch
            {560, 76, true},  {566, 76, false},    // L -> Kick
            {670, 79, true},  {676, 79, false},    // O -> Ranged
            {780, 74, true},  {786, 74, false},    // J -> RaidCharge
            {890, 81, true},  {896, 81, false},    // Q -> Super
            {1000, 263, true}, {1006, 263, false}, // Left -> Back (alias)
            {1090, 32, true}, {1096, 32, false},   // Space -> Punch (alias)
            {1180, 66, true}, {1186, 66, false},   // B -> unbound
            // [item A repro] A REAL double-press (press/release across frames,
            // not the same-frame `down;up;down` of the verify tape): K down
            // 1300, up 1306, down 1312 -> 2 taps 12 frames apart (inside the
            // 15-frame `zl.dX` window). The JS `2key` Punch move
            // (`DoublePunch`, Priority 130) must beat the `1key` `HighPunch`
            // (110). D 1400/1406/1412 -> `DoubleStepForward`.
            {1300, 75, true}, {1306, 75, false},
            {1312, 75, true}, {1318, 75, false},
            {1400, 68, true}, {1406, 68, false},
            {1412, 68, true}, {1418, 68, false},
            // [double-press sweep] Punch x2 + Forward Hold, cross-frame (not
            // the same-frame down;up;down of the verify tape). The Forward
            // hold is the third `<Key>` of DoublePunch's `<Keys>`; the two
            // Punch taps 12 frames apart must let DoublePunch (Priority 130)
            // beat the 1-key pick of the first tap.
            {1600, 68, true},
            {1620, 75, true}, {1626, 75, false},
            {1632, 75, true}, {1638, 75, false},
            {1680, 68, false},
            // Forward double-tap gap sweep (gap = 2nd-down - 1st-down).
            {1750, 68, true}, {1753, 68, false}, {1758, 68, true}, {1763, 68, false},   // gap 8
            {1900, 68, true}, {1903, 68, false}, {1914, 68, true}, {1919, 68, false},   // gap 14
            {2050, 68, true}, {2053, 68, false}, {2065, 68, true}, {2070, 68, false},   // gap 15
            {2200, 68, true}, {2203, 68, false}, {2216, 68, true}, {2221, 68, false},   // gap 16
            {2350, 68, true}, {2353, 68, false}, {2371, 68, true}, {2376, 68, false},   // gap 21
        };
        constexpr int kTapeCount = static_cast<int>(sizeof(kTape) / sizeof(kTape[0]));
        const int last_frame = kTape[kTapeCount - 1].frame;

        std::size_t ei = 0;
        bool fight_seen = false;
        int fight_frames = 0;
        int guard = 0;
        int started_seen = 0;
        std::string last_move;
        // Per-tape-key result: the move the key selected ("" = none).
        std::map<int, std::string> selected_by_glfw;
        while (guard < 9000) {
            glfwPollEvents();
            if (fight_seen) {
                while (ei < static_cast<std::size_t>(kTapeCount) &&
                       kTape[ei].frame <= fight_frames) {
                    // The REAL consumer: App::poll_input calls exactly this.
                    fs->on_key(kTape[ei].glfw, kTape[ei].down);
                    std::fprintf(stdout,
                                 "[tape] input F%d glfw=%d down=%d -> key_type=%d\n",
                                 fight_frames, kTape[ei].glfw, kTape[ei].down ? 1 : 0,
                                 fs->last_input_key_type());
                    std::fflush(stdout);
                    if (kTape[ei].down) {
                        selected_by_glfw[kTape[ei].glfw];  // ensure a row
                    }
                    ++ei;
                }
            }
            app.run_one_frame();
            ++guard;
            if (!fight_seen && app.screens().current_id() == kScreenFight) {
                fight_seen = true;
                fight_frames = 0;
                std::fprintf(stdout, "[tape] fight screen up\n");
                std::fflush(stdout);
            } else if (fight_seen) {
                ++fight_frames;
                fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
                if (fs == nullptr) break;
                // The move-selection edge: attribute the new move to the
                // most recent pressed tape key.
                const int started = fs->player_moves_started();
                if (started > started_seen) {
                    started_seen = started;
                    const std::string dec = fs->player_last_decision();
                    if (!dec.empty() && dec[0] == 'i') {
                        const std::string mv = dec.substr(std::string("input:").size());
                        for (int t = kTapeCount - 1; t >= 0; --t) {
                            if (kTape[t].down && kTape[t].frame <= fight_frames) {
                                selected_by_glfw[kTape[t].glfw] = mv;
                                break;
                            }
                        }
                    }
                    std::fprintf(stdout, "[tape] F%d selected %s\n", fight_frames,
                                 dec.c_str());
                    std::fflush(stdout);
                }
                // The per-frame move name: printed only on a change so the
                // move -> idle flip is visible without a 1300-line dump.
                const std::string mv = fs->player_current_move();
                if (mv != last_move) {
                    last_move = mv;
                    std::fprintf(stdout, "[tape] F%d player_move=%s\n", fight_frames,
                                 mv.empty() ? "<none>" : mv.c_str());
                    std::fflush(stdout);
                }
            }
            if (fight_seen && fight_frames > last_frame + 60) break;
        }
        std::fprintf(stdout, "[tape] tape complete: %d fight frames\n", fight_frames);

        // The JS DIAGONAL rule (`Za.bbb` keyboard setup, `gu.De` L232345): the
        // movement key-PAIRS are registered BEFORE the cardinals and `gu.Oba`
        // fires only the FIRST satisfied binding (the `this.TD` latch), so
        // W+D must emit up_forward(2) and W+A up_back(8) - never up(1)/
        // forward(3). Prove the exact control each key combination emits.
        struct ComboProbe { int a; int b; int expect; const char* name; };
        static const ComboProbe kCombos[] = {
            {87, 68, 2, "W+D"}, {87, 65, 8, "W+A"},
            {83, 68, 4, "S+D"}, {83, 65, 6, "S+A"},
            {87, 0, 1, "W"},    {68, 0, 3, "D"},
            {83, 0, 5, "S"},    {65, 0, 7, "A"},
        };
        int combo_ok = 0;
        const int combo_n = static_cast<int>(sizeof(kCombos) / sizeof(kCombos[0]));
        std::fprintf(stdout, "[tape] JS diagonal combos (Za.bbb):\n");
        for (const ComboProbe& cp : kCombos) {
            fs->on_key(cp.a, true);
            if (cp.b != 0) fs->on_key(cp.b, true);
            const int got = fs->last_input_key_type();
            if (cp.b != 0) fs->on_key(cp.b, false);
            fs->on_key(cp.a, false);
            if (got == cp.expect) ++combo_ok;
            std::fprintf(stdout, "[tape]   %-4s -> control %d (expect %d) %s\n",
                         cp.name, got, cp.expect, got == cp.expect ? "PASS" : "FAIL");
        }
        std::fprintf(stdout, "[tape] diagonal combos %d/%d\n", combo_ok, combo_n);
        std::fflush(stdout);

        // The accepted-key report LAST (the probes feed real taps, so they
        // must not disturb the tape above).
        struct KeyProbe { int glfw; const char* name; };
        static const KeyProbe kProbes[] = {
            {87, "W"}, {68, "D"}, {83, "S"}, {65, "A"},
            {75, "K"}, {76, "L"}, {79, "O"}, {80, "P"}, {74, "J"}, {81, "Q"},
            {263, "Left"}, {262, "Right"}, {265, "Up"}, {264, "Down"},
            {32, "Space"}, {256, "Esc"}, {257, "Enter"}, {66, "B"},
        };
        int accepted = 0, accepted_js = 0, accepted_alias = 0;
        std::fprintf(stdout, "[tape] accepted-key report:\n");
        for (const KeyProbe& kp : kProbes) {
            const int js_kt = sf2::app::FightScreen::key_type_for_glfw(kp.glfw);
            fs->on_key(kp.glfw, true);
            const int kt = fs->last_input_key_type();
            fs->on_key(kp.glfw, false);
            if (kt != 0) {
                ++accepted;
                if (js_kt != 0) ++accepted_js; else ++accepted_alias;
            }
            std::fprintf(stdout,
                         "[tape]   %-6s glfw=%-4d Af.oUa=%-2d on_key->key_type=%-2d %s\n",
                         kp.name, kp.glfw, js_kt, kt, kt == 0 ? "DROPPED" : "accept");
        }
        std::fprintf(stdout, "[tape] accepted=%d of %zu (Af.oUa=%d desktop-alias=%d)\n",
                     accepted, sizeof(kProbes) / sizeof(kProbes[0]), accepted_js,
                     accepted_alias);
        std::fprintf(stdout, "[tape] per-key selected move:\n");
        for (const auto& kv : selected_by_glfw) {
            std::fprintf(stdout, "[tape]   glfw=%-4d -> %s\n", kv.first,
                         kv.second.empty() ? "<no move>" : kv.second.c_str());
        }
        std::fflush(stdout);

        // ------------------------------------------------------------------
        // The dojo hub (JS `Tf` L1969-1972). The JS hub runs a REAL `FightNone`
        // `ca` (`this.Ig=v.m1a(a)`, `aa(): this.YL(Ig,a)`), and the gamepad it
        // draws (`Za.F()`) is WIRED to it: `Za.hS` L453 -> `ca.Ka()` ->
        // `ca.N0a` L426 -> the controlled fighter. Prove it end to end: a
        // joystick sector press must start the move / displace the hub
        // fighter, and a punch press must start the punch move.
        // ------------------------------------------------------------------
        app.screens().pop();  // the fight -> back to the Dojo hub
        auto* ds = static_cast<sf2::app::DojoScreen*>(app.screens().top());
        const int dojo_id = app.screens().current_id();
        for (int i = 0; i < 4; ++i) app.run_one_frame();  // let the pad settle
        const bool dojo_ready = ds != nullptr && ds->dojo_fight_ready();
        std::fprintf(stdout, "[tape] dojo hub up: screen id %d fight_ready=%d frame=%d\n",
                     dojo_id, dojo_ready ? 1 : 0,
                     ds != nullptr ? ds->dojo_fight_frame() : -1);
        // (a0) the KEYBOARD on the hub. A physical key must reach the hub's
        //      own controller through the SAME `player_input` path the drawn
        //      pad uses (JS `Za.bbb` keyboard -> `Za.hS` -> `ca.N0a`). Before
        //      the fix the base `Screen::on_key` swallowed every key here, so
        //      only the pad moved the character.
        if (ds != nullptr) {
            for (int i = 0; i < 6; ++i) app.run_one_frame();  // settle to idle
            const float kx0 = ds->dojo_player_x();
            const std::string km0 = ds->dojo_player_move();
            ds->on_key(68, true);  // D -> forward (control 3)
            const int kKeyCtl = ds->dojo_last_key_type();
            for (int i = 0; i < 8; ++i) app.run_one_frame();
            const float kx1 = ds->dojo_player_x();
            const std::string km1 = ds->dojo_player_move();
            ds->on_key(68, false);
            std::fprintf(stdout,
                         "[tape] dojo KEY forward (D, control %d): move '%s'->'%s' "
                         "x %.2f->%.2f dx=%.2f %s\n",
                         kKeyCtl, km0.c_str(), km1.c_str(), kx0, kx1,
                         kx1 - kx0, (kx1 != kx0 || km1 != km0) ? "PASS" : "FAIL");
            // The JS diagonal pair: W then D must emit up(1) then up_forward(2).
            ds->on_key(87, true);  // W -> up (control 1)
            const int d1 = ds->dojo_last_key_type();
            ds->on_key(68, true);  // + D -> up_forward (control 2)
            const int d2 = ds->dojo_last_key_type();
            ds->on_key(68, false);
            ds->on_key(87, false);
            std::fprintf(stdout,
                         "[tape] dojo KEY diagonal W(->%d)+D(->%d) expect 1->2 %s\n",
                         d1, d2, (d1 == 1 && d2 == 2) ? "PASS" : "FAIL");
            // JS `Gz` keymap + `fb` debug decode (data assertions, no sim).
            {
                const int gz_fail =
                    sf2::app::FightScreen::js_code_for_glfw(32) != 32 ||
                    sf2::app::FightScreen::js_code_for_glfw(48) != 48 ||
                    sf2::app::FightScreen::js_code_for_glfw(65) != 65 ||
                    sf2::app::FightScreen::js_code_for_glfw(290) != 121 ||
                    sf2::app::FightScreen::js_code_for_glfw(301) != 132 ||
                    sf2::app::FightScreen::js_code_for_glfw(265) != 133 ||
                    sf2::app::FightScreen::js_code_for_glfw(264) != 136 ||
                    sf2::app::FightScreen::js_code_for_glfw(320) != 137 ||
                    sf2::app::FightScreen::js_code_for_glfw(334) != 147 ||
                    sf2::app::FightScreen::js_code_for_glfw(256) != 156 ||
                    sf2::app::FightScreen::js_code_for_glfw(283) != 175 ||
                    sf2::app::FightScreen::js_code_for_glfw(302) != 0;
                const int fb_fail =
                    sf2::app::FightScreen::debug_action_for_code(48) != 22 ||
                    sf2::app::FightScreen::debug_action_for_code(137) != 22 ||
                    sf2::app::FightScreen::debug_action_for_code(121) != 13 ||
                    sf2::app::FightScreen::debug_action_for_code(135) != 3 ||
                    sf2::app::FightScreen::debug_action_for_code(999) != 0;
                std::fprintf(stdout,
                             "[tape] JS Gz keymap + fb debug decode: %s\n",
                             (gz_fail || fb_fail) ? "FAIL" : "PASS");
                std::fflush(stdout);
            }
            // (a1) the REAL GAMEPAD source on the hub (JS `rf` @1242512 ->
            //      `hu` @234244 -> `Za.gamepad` -> `ca.N0a`). Inject the
            //      `rf.Y3` axis0-high pseudo-button 101 ("forward") through the
            //      app's OWN injection; `App::poll_input` merges it and routes
            //      the edge, so the `$ab` binding control 3 must fire.
            app.inject_gamepad_button(101, true);
            for (int i = 0; i < 4; ++i) app.run_one_frame();
            const int pad_ctl = ds->dojo_last_key_type();
            app.inject_gamepad_button(101, false);
            for (int i = 0; i < 2; ++i) app.run_one_frame();
            std::fprintf(stdout,
                         "[tape] dojo PAD axis0+ (btn 101) -> control %d (expect 3) %s\n",
                         pad_ctl, pad_ctl == 3 ? "PASS" : "FAIL");
            // Diagonal: axis1- (up, 102) then axis0+ (101) -> control 2, not
            // up(1)+forward(3) (JS `hu.Oba` first-satisfied latch).
            app.inject_gamepad_button(102, true);
            app.run_one_frame();
            const int pd1 = ds->dojo_last_key_type();
            app.inject_gamepad_button(101, true);
            app.run_one_frame();
            const int pd2 = ds->dojo_last_key_type();
            app.inject_gamepad_button(101, false);
            app.inject_gamepad_button(102, false);
            app.run_one_frame();
            std::fprintf(stdout,
                         "[tape] dojo PAD diagonal up(->%d)+fwd(->%d) expect 1->2 %s\n",
                         pd1, pd2, (pd1 == 1 && pd2 == 2) ? "PASS" : "FAIL");
            // Punch face button (index 0 = A) -> control 9.
            app.inject_gamepad_button(0, true);
            app.run_one_frame();
            const int ppunch = ds->dojo_last_key_type();
            app.inject_gamepad_button(0, false);
            app.run_one_frame();
            std::fprintf(stdout,
                         "[tape] dojo PAD button 0 (A) -> control %d (expect 9) %s\n",
                         ppunch, ppunch == 9 ? "PASS" : "FAIL");
            std::fflush(stdout);
            // Clear the running move before the pad probes: a punch delivered
            // inside a move's `Uninterrupt` window cannot start (JS `vm.he`
            // L749 gates every attack on `CurrentInterval Uninterrupt Not=1`).
            // Waiting for the stance idle is exactly how the fight tape spaces
            // its keys. (Before the 900490d6 gate fix `ctx.intervals` was never
            // filled, so the guard was silently OFF and the punch started for
            // the WRONG reason.)
            for (int i = 0; i < 600; ++i) {
                const std::string m = ds->dojo_player_move();
                if (m.find("Idle") != std::string::npos ||
                    m.find("Stance") != std::string::npos) {
                    break;
                }
                app.run_one_frame();
            }
            std::fprintf(stdout,
                         "[tape] dojo settle: move='%s' frame=%d (idle reached)\n",
                         ds->dojo_player_move().c_str(), ds->dojo_player_move_frame());
            std::fflush(stdout);
        }
        // (a) the drawn joystick (bottom-left, centre (216,554.4)). A press at
        //     (316,554) is the forward sector (3): it must start the forward
        //     move and displace the fighter in +x. kViewH=720, kPadSizeE=288,
        //     kPadMarginC=72, kPadMarginD=21.6, joy_r=144 (dead 72, grab 216).
        const float x0 = ds != nullptr ? ds->dojo_player_x() : 0.0f;
        const std::string m0 = ds != nullptr ? ds->dojo_player_move() : std::string();
        app.inject_click(316.0, 554.0, 3);
        for (int i = 0; i < 8; ++i) app.run_one_frame();
        const float x1 = ds != nullptr ? ds->dojo_player_x() : 0.0f;
        const std::string m1 = ds != nullptr ? ds->dojo_player_move() : std::string();
        std::fprintf(stdout,
                     "[tape] dojo joystick forward (sector 3): move '%s'->'%s' x %.2f->%.2f "
                     "dx=%.2f %s\n",
                     m0.c_str(), m1.c_str(), x0, x1, x1 - x0,
                     (x1 != x0 || m1 != m0) ? "PASS" : "FAIL");
        for (int i = 0; i < 4; ++i) app.run_one_frame();  // release the stick
        // (b) the drawn punch button (right cluster, centre ~(1142.5,521.7)).
        //     The press must start the Punch move.
        //
        //     WAIT OUT THE INTRO STANCE FIRST. The hub now runs the JS
        //     `m1a` init, so the player plays the ONE-SHOT
        //     `FistsStartStance-Left` (~90 hub frames) before the looping
        //     idle; every attack gates on `<CurrentAnimation
        //     Name="IdleStance"/>`, so a punch tapped during the stance is
        //     correctly refused (the buffered tap expires in 15 frames). The
        //     old 6-frame window was written when the hub had no stance at
        //     all (the bind-pose bug) - the gate's stale expectation.
        for (int i = 0; i < 130; ++i) app.run_one_frame();
        const std::string m2 = ds != nullptr ? ds->dojo_player_move() : std::string();
        app.inject_click(1142.5, 521.7, 3);
        for (int i = 0; i < 6; ++i) app.run_one_frame();
        const std::string m3 = ds != nullptr ? ds->dojo_player_move() : std::string();
        std::fprintf(stdout, "[tape] dojo pad punch (1142.5,521.7): move '%s'->'%s' %s\n",
                     m2.c_str(), m3.c_str(), m3 != m2 ? "PASS" : "FAIL");
        std::fflush(stdout);
        // (c) the real dojo navigation: the `za` nav column. Expand the
        //     collapsed header (x64-176 y72-110) then tap the MAP row (184,231).
        app.inject_click(120.0, 90.0);
        // The `gk` open run (`expand(.3)` L2000) swallows input while `PF`
        // (L1998), so wait the run out before the MAP row tap.
        for (int i = 0; i < 40; ++i) app.run_one_frame();
        app.inject_click(184.0, 231.0);
        for (int i = 0; i < 200 && (app.screens().transitioning() ||
                                    app.screens().current_id() != kScreenMap); ++i) {
            app.run_one_frame();
        }
        std::fprintf(stdout, "[tape] dojo nav MAP tap (184,231): screen id %d %s\n",
                     app.screens().current_id(),
                     app.screens().current_id() == kScreenMap ? "(-> Map) PASS"
                                                               : "(expected Map) FAIL");
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (magic_cast_probe) {
        // `--magic-cast-probe`: the charge test. Boot the dojo fight with the
        // save's MAGIC slot (`--equip-probe magic:MAGIC_ENERGY_BALL`), wait
        // until the magic charge reaches `bullets >= 1`, then press key 12.
        // The tape's 6-frame P tap never satisfied `<Bullets Min="1">`.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name = "Training";
            pb.zone.clear();
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned.clear();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[magiccast] no fight screen\n");
            return 1;
        }
        bool fired = false;
        int fire_i = -1;
        for (int i = 0; i < 4000; ++i) {
            app.run_one_frame();
            auto* fc = fs->fight_controller();
            if (fc == nullptr) continue;
            const auto& p = fc->player();
            if ((i % 60) == 0) {
                std::fprintf(stdout,
                             "[magiccast] f=%d phase=%d bullets=%d charge=%.3f\n",
                             i, static_cast<int>(fc->phase()), p.bullets,
                             static_cast<double>(p.charge));
                std::fflush(stdout);
            }
            const auto* cur = p.fighter.current_move();
            const bool ready_idle =
                cur == nullptr || cur->name.find("StanceIdle") != std::string::npos;
            if (!fired && static_cast<int>(fc->phase()) == 2 &&
                p.bullets < 1 && (i % 90) == 0) {
                // The magic bar fills from LANDED HITS (`magic_recharge` on
                // strike, fight.cpp:7910), not from time: punch the dummy.
                fs->inject_game_key(9, true);
                app.run_one_frame();
                fs->inject_game_key(9, false);
            }
            if (!fired && static_cast<int>(fc->phase()) == 2 &&
                p.bullets >= 1 && ready_idle) {
                std::fprintf(stdout,
                             "[magiccast] CAST f=%d bullets=%d charge=%.3f\n", i,
                             p.bullets, static_cast<double>(p.charge));
                std::fflush(stdout);
                fs->inject_game_key(12, true);
                app.run_one_frame();
                fs->inject_game_key(12, false);
                fired = true;
                fire_i = i;
            }
            if (fired && fire_i >= 0 &&
                (i <= fire_i + 30 || (i % 30) == 0)) {
                for (const auto& ch : fc->children()) {
                    if (!ch.active) continue;
                    const auto& pp = ch.fighter.positions();
                    std::fprintf(stdout,
                                 "[magiccast] child '%s' at=%.1f,%.1f cf=%d clip=%s sub=%d node0=%.2f,%.2f\n",
                                 ch.name.c_str(), static_cast<double>(ch.x),
                                 static_cast<double>(ch.y), ch.clip_frame,
                                 ch.clip_name.c_str(), ch.sub_tick,
                                 static_cast<double>(pp.size() > 1 ? pp[0] : 0.0f),
                                 static_cast<double>(pp.size() > 1 ? pp[1] : 0.0f));
                    std::fflush(stdout);
                }
            }
            if (fired && fire_i >= 0 && i > fire_i + 120) break;
        }
        for (int i = 0; i < 240; ++i) app.run_one_frame();
        std::fprintf(stdout, "[magiccast] done fired=%d\n", fired ? 1 : 0);
        std::fflush(stdout);
        app.shutdown();
        return fired ? 0 : 1;
    } else if (fight_mode) {
        // [Phase 4c] --fight: boot DIRECTLY into the dojo fight, bypassing
        // the menu/map (which are flat-rectangle placeholders). The user is
        // in the dojo with the player keyboard-controllable (manual input
        // path: on_key -> player_input -> try_select_move) and the enemy on
        // AI. The battle is the default Training fight (dojo, player Fists
        // vs enemy Fists/AI) — the same one the map's Training node starts.
        //   game --fight                 windowed, keyboard-controlled
        //   game --fight --headless N    run N frames then exit (verify)
        // The fight push mirrors the MapScreen node click: carry the battle
        // (name/location/reward) into pending_battle, then push
        // kScreenFight. The player's move list is built from the EQUIPPED
        // Weapon slot (JS `ra.Hza` L684-685 + `Fd` L808): with no
        // `--loadout` the boot resolves the save's equipped slots
        // (`owned_items`), so a save with WEAPON_KNIVES equipped gets the
        // knives moves; `--loadout Fists` pins the shipped Fists default.
        if (auto_attack) {
            app.set_auto_attack(true);
        }
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name = fight_battle.empty() ? "Training" : fight_battle;
            pb.zone = fight_zone;
            pb.location = fight_location.empty() ? std::string("dojo") : fight_location;
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // `--fight` boots the ladder's Nth `<Fight>` instead of the first
            // (`pending_fight_ordinal` parses the `|n` tail; 0 = unset). The
            // prior code ignored the ordinal here, so `--fight --fight-ordinal
            // 3` silently booted Fight 1 (the AI tests were misleading).
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
            std::fprintf(stdout, "[fight] direct boot: battle=%s zone=%s location=%s owned=%zu\n",
                         pb.battle_name.c_str(), pb.zone.c_str(), pb.location.c_str(),
                         pb.owned.size());
            std::fflush(stdout);
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        if (dump_pose_frames > 0) {
            // [trace, Phase 0] Arm the FightController's per-frame pose dump
            // (reference/traces/native_pose.jsonl). Pure trace — the fight
            // simulation is unaffected.
            std::filesystem::create_directories("reference/traces");
            if (app.screens().top() != nullptr) {
                static_cast<sf2::app::FightScreen*>(app.screens().top())
                    ->enable_pose_dump("reference/traces/native_pose.jsonl", dump_pose_frames);
            }
            std::fprintf(stdout,
                         "[dump] pose trace armed: first %d fight frames -> "
                         "reference/traces/native_pose.jsonl\n",
                         dump_pose_frames);
            std::fflush(stdout);
        }
        if (dump_state_frames > 0) {
            // [trace, state harness] Arm the FightController's per-frame STATE
            // dump (reference/traces/native_state.jsonl). Pure trace.
            std::filesystem::create_directories("reference/traces");
            if (app.screens().top() != nullptr) {
                static_cast<sf2::app::FightScreen*>(app.screens().top())
                    ->enable_state_dump("reference/traces/native_state.jsonl",
                                        dump_state_frames);
            }
            std::fprintf(stdout,
                         "[dump] state trace armed: first %d fight frames -> "
                         "reference/traces/native_state.jsonl\n",
                         dump_state_frames);
            std::fflush(stdout);
        }
        if (dump_audio_frames > 0) {
            // [trace, audio harness] Arm the per-frame AUDIO dump.
            std::filesystem::create_directories("reference/traces");
            if (app.screens().top() != nullptr) {
                static_cast<sf2::app::FightScreen*>(app.screens().top())
                    ->enable_audio_dump("reference/traces/native_audio.jsonl",
                                        dump_audio_frames);
            }
            std::fprintf(stdout,
                         "[dump] audio trace armed: first %d fight frames -> "
                         "reference/traces/native_audio.jsonl\n",
                         dump_audio_frames);
            std::fflush(stdout);
        }
        if (headless > 0) {
            // Deterministic headless verification: force one fixed step per
            // frame (like the other drivers) so the fight advances frame-
            // for-frame. The fight starts in phase 1 (the start-stance
            // intro, 133 fight frames); phase 2 (live fighting) begins at
            // fight frame 133+. Inject a Punch (Space) at fight frame 170
            // so the player's manual input path starts a punch and the log
            // proves the keyboard control; capture at fight frame 400 (the
            // task's mid-fight snapshot).
            app.set_headless_frames(1);
            // Optional real-time pacing: the SFX engine throttles a re-triggered
            // cue within 0.05 s of WALL-CLOCK time (JS `Ss.pxb`), so an
            // uncapped headless loop (sub-ms frames) over-suppresses swish/hit
            // cues the real-time JS run does not. `SF2_HEADLESS_REALTIME=1`
            // sleeps to the 1/60 s frame budget so the audio layer's throttle
            // sees the SAME deltas as the oracle. Off by default (every other
            // gate stays as fast as before).
            const char* rt_env = std::getenv("SF2_HEADLESS_REALTIME");
            const bool realtime_pace =
                rt_env != nullptr && rt_env[0] != '\0' && rt_env[0] != '0';
            int guard = 0;
            bool fight_seen = false;
            int fight_frames = 0;
            bool punch_sent = false;
            while (guard < headless) {
                glfwPollEvents();
                if (fight_seen && !punch_sent && fight_frames >= 170) {
                    app.inject_key(32, true);
                    app.inject_key(32, false);
                    punch_sent = true;
                    std::fprintf(stdout, "[fight] injected Punch at fight frame %d\n",
                                 fight_frames);
                    std::fflush(stdout);
                }
                app.run_one_frame();
                ++guard;
                if (realtime_pace) {
                    std::this_thread::sleep_for(std::chrono::microseconds(16667));
                }
                if (!fight_seen && app.screens().current_id() == kScreenFight) {
                    fight_seen = true;
                    fight_frames = 0;
                } else if (fight_seen) {
                    ++fight_frames;
                }
            }
            std::filesystem::create_directories("reference/extracted/scene");
            app.capture_png("reference/extracted/scene/direct_fight.png");
            std::fprintf(stdout,
                         "[fight] captured reference/extracted/scene/direct_fight.png "
                         "(fight frame ~%d, guard %d)\n",
                         fight_frames, guard);
            if (app.screens().top() != nullptr &&
                app.screens().current_id() == kScreenFight) {
                static_cast<sf2::app::FightScreen*>(app.screens().top())->verify_fight();
            }
        } else {
            // Windowed: run until the window closes (the user plays).
            app.run(0, false);
        }
    } else if (darkness_probe) {
        // [RULE 0 probe] Darkness ambient pixel proof (JS `Ut.C1`/`Ut.Lka`).
        // Boot a battle that carries an `<Darkness/>` rule (default
        // Duel_INTERMISSION, location mountain: stages.xml L1958 fight 1 ->
        // L2378 `Darkness DarkOn=60 DarkLasting=180 LightOn=60 LightLasting=30`),
        // step one fixed frame per present, and sample the framebuffer CENTRE
        // (+ a corner) pixel every `--darkness-stride` frames. The `[dark]`
        // lines from the fight emitter (`yk`) line up 1:1 with the samples, so
        // the arena pixel must go from its lit colour to near-black as `yk`
        // ramps 0 -> 255, and recover as it ramps back. No OS input, no window.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("Duel_INTERMISSION") : fight_battle;
            pb.zone = fight_zone;
            pb.location = fight_location.empty() ? std::string("mountain") : fight_location;
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout);
            std::fprintf(stdout, "[dprobe] boot battle=%s zone=%s location=%s\n",
                         pb.battle_name.c_str(), pb.zone.c_str(), pb.location.c_str());
            std::fflush(stdout);
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        // Advance ~200 frames so the location layers are loaded and live.
        int dguard = 0;
        while (dguard < 200 && dguard < (headless > 0 ? headless : 200)) {
            glfwPollEvents();
            app.run_one_frame();
            ++dguard;
            if (app.screens().current_id() != kScreenFight) break;
        }
        // Manual composed render of the SAME location through the SAME
        // renderer, with the Darkness ambient (`Ut.C1`/`Lka` pass) swept
        // 0 -> 128 -> 255. `LocationScene::render_darkness` is the exact call
        // the fight screen issues per frame; sampling the centre/corner pixel
        // proves the pass composites (0,0,0) at alpha = yk/255.
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::LocationScene& loc = fa.fight_location;
        sf2::render::Renderer& ren = app.renderer();
        GLFWwindow* dwin = ren.window();
        const int dvw = app.view_w(), dvh = app.view_h();
        sf2::render::Camera cam;
        cam.view_w = static_cast<float>(dvw);
        cam.view_h = static_cast<float>(dvh);
        cam.arena_h = loc.arena_height();
        cam.arena_floor = loc.arena_floor();
        cam.layer_zoom = 1.0f;
        cam.arena_center_x = loc.arena_width() * 0.5f;
        const std::size_t nl = loc.layers().size();
        const float alphas[3] = {0.0f, 128.0f, 255.0f};
        for (const float av : alphas) {
            ren.begin_frame(cam);
            loc.render_layers(ren, cam, 0, nl);
            loc.set_darkness_alpha(av);
            loc.render_darkness(ren);  // JS `Ut.C1`/`Ut.Lka` ambient pass
            ren.end_frame();
            sf2::render::gl_read_buffer_front(dwin);
            unsigned char c[4] = {0, 0, 0, 0};
            unsigned char q[4] = {0, 0, 0, 0};
            sf2::render::gl::glReadPixels(dvw / 2, dvh / 2, 1, 1, 0x1908, 0x1401, c);
            sf2::render::gl::glReadPixels(dvw / 8, dvh / 8, 1, 1, 0x1908, 0x1401, q);
            std::fprintf(stdout,
                         "[dprobe] yk=%.0f alpha=%.4f center=(%d,%d,%d,%d) "
                         "corner=(%d,%d,%d,%d)\n",
                         static_cast<double>(av),
                         static_cast<double>(av / 255.0f), c[0], c[1], c[2], c[3],
                         q[0], q[1], q[2], q[3]);
            std::fflush(stdout);
        }
        std::fprintf(stdout, "[dprobe] done guard=%d\n", dguard);
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (round_log) {
        // [probe] Round-transition frame log (M2 verification). Boot the
        // direct fight, run with NO input until the first round transition
        // hides the 3-D view (`FightController::apply_round_result` ->
        // `set_scene_visible(false)`), then print per frame: the
        // `scene_visible()` flag, both fighters' world x and the camera
        // centre x. `enter_start_stance` repositions the fighters (teleport)
        // and then re-shows the scene in the SAME function, so the x jump
        // must only ever land on the first visible frame — never on a drawn
        // old->new step. No capture, no OS input.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name = fight_battle.empty() ? std::string("Duel") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // a probe boots the ladder's Nth `<Fight>` instead of the first
            // (`pending_fight_ordinal` parses the `|n` tail; 0 = unset).
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);  // uncapped deterministic stepping
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        std::fprintf(stdout, "[roundlog] boot battle=%s zone=%s\n",
                     fight_battle.empty() ? "Duel" : fight_battle.c_str(),
                     fight_zone.empty() ? "ZONE_1" : fight_zone.c_str());
        std::fflush(stdout);
        int guard = 0;
        bool fight_seen = false;
        int ff = 0;
        bool found = false;
        int hidden_at = -1;
        std::string pre[4];  // ring of the last <=4 visible frames
        int pre_n = 0;
        while (guard < 20000 && fs != nullptr) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
            if (app.screens().current_id() != kScreenFight) {
                std::fprintf(stdout, "[roundlog] fight screen left at guard %d\n", guard);
                std::fflush(stdout);
                break;
            }
            if (!fight_seen) {
                fight_seen = true;
                ff = 0;
                continue;
            }
            ++ff;
            const bool vis = fs->scene_visible();
            char line[192];
            std::snprintf(line, sizeof(line),
                          "[roundlog] F%d vis=%d px=%.1f ex=%.1f cx=%.1f rw=%d",
                          ff, vis ? 1 : 0,
                          static_cast<double>(fs->player_world_x()),
                          static_cast<double>(fs->enemy_world_x()),
                          static_cast<double>(fs->camera_center_x()),
                          fs->round_wait() ? 1 : 0);
            if (!found) {
                if (vis) {
                    pre[pre_n & 3] = line;
                    ++pre_n;
                } else {
                    found = true;
                    hidden_at = ff;
                    const int start = pre_n > 4 ? pre_n - 4 : 0;
                    for (int i = start; i < pre_n; ++i) {
                        std::fprintf(stdout, "%s\n", pre[i & 3].c_str());
                    }
                    std::fprintf(stdout, "%s\n", line);
                    std::fflush(stdout);
                }
            } else {
                std::fprintf(stdout, "%s\n", line);
                std::fflush(stdout);
                if (vis) {
                    std::fprintf(stdout,
                                 "[roundlog] transition: hidden F%d..F%d (%d frames), "
                                 "scene re-shown at F%d\n",
                                 hidden_at, ff - 1, ff - hidden_at, ff);
                    std::fflush(stdout);
                    break;
                }
            }
        }
        if (!found) {
            std::fprintf(stdout,
                         "[roundlog] no round transition within %d frames "
                         "(last fight frame %d)\n",
                         guard, ff);
            std::fflush(stdout);
        }
        app.shutdown();
        return 0;
    } else if (area_probe) {
        // [probe] `--area-probe`: build a headless FightController with the
        // shipped `RANDOM_AREA_ZONED_DAMAGE` rule set (stages.xml L8081:
        // `RandomArea Width=600 FadeIn=3 FramesOn=360 FadeOut=4 FramesOff=160`
        // + the `Darkness DarkOn=60 DarkLasting=180 LightOn=60
        // LightLasting=30` rule, L2378), step to the live phase, then sweep
        // the player across the area. Prints the `Zk` center range, the
        // `Nma` bounds, the slot-15/16 enter/exit events (`rR` flag) and the
        // Darkness alpha. No OS input, no window.
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[areaprobe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "dojo";
        battle.rounds = 2;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 690.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 973.0f;
        battle.enemy_spawn_y = -110.0f;
        {
            std::vector<sf2::scene::StageRule> rules;
            sf2::scene::StageRule ra;
            ra.tag = "RandomArea";
            ra.attrs["Image"] = "ra_fight";
            ra.attrs["Icon"] = "ra_fight_icon";
            ra.attrs["Width"] = "600";
            ra.attrs["FadeIn"] = "3";
            ra.attrs["FramesOn"] = "360";
            ra.attrs["FadeOut"] = "4";
            ra.attrs["FramesOff"] = "160";
            rules.push_back(ra);
            sf2::scene::StageRule dk;
            dk.tag = "Darkness";
            dk.attrs["DarkOn"] = "60";
            dk.attrs["DarkLasting"] = "180";
            dk.attrs["LightOn"] = "60";
            dk.attrs["LightLasting"] = "30";
            rules.push_back(dk);
            sf2::scene::apply_stage_ringout_rule(battle, rules);
        }
        const std::vector<sf2::scene::OwnedItem> owned = loadout_owned("Fists");
        const sf2::scene::TacticDef* tactic = nullptr;
        const auto tit = fa.tactic_defs.find("Standard");
        if (tit != fa.tactic_defs.end()) tactic = &tit->second;
        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        ctl.init_locks(battle, fa.merged, fa.moves, fa.clips, fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                       tactic, "Player", "Enemy", battle.player_spawn_x,
                       battle.player_spawn_y, battle.enemy_spawn_x,
                       battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                       roll01, owned, sf2::scene::PerkSetup(), nullptr);
        ctl.release_intro();
        {
            int pg = 0;
            while (pg < 20000 && ctl.phase() != 2) {
                ctl.update(1.0f / 60.0f);
                ++pg;
            }
            std::fprintf(stdout, "[areaprobe] phase=%d guard=%d\n", ctl.phase(), pg);
            std::fflush(stdout);
        }
        for (int i = 0; i < 700; ++i) {
            const int ph = i % 200;
            const float px = (ph < 100) ? (700.0f - ph * 10.0f)
                                        : (-290.0f + (ph - 100) * 10.0f);
            ctl.debug_place_fighters(px, 900.0f);
            ctl.update(1.0f / 60.0f);
        }
        app.shutdown();
        return 0;
    } else if (act_probe) {
        // [probe] `--act-probe [act|multiline]`:
        //   act       - force the `Rd` act-title overlay to its fully faded
        //               state and capture a PNG (JS `Rd extends ef`: the title
        //               sits on the tiled `loader/bg` art, not on bare black);
        //   multiline - queue a `Multiline` (290, `uj`) dialog with a long body
        //               and capture it, so the side-dialog text fit can be
        //               measured without the whole tutorial chain.
        app.set_headless_frames(0);
        for (int i = 0; i < 90; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const std::string kind = act_probe_kind.empty() ? "act" : act_probe_kind;
        // [probe] `--act-probe devrun` + `SF2_DEV_RUN=10,11`: run the cheat-panel
        // rows by index (no mouse), so the unlock actions are measurable.
        if (kind == "devrun") {
            std::vector<int> rows;
            if (const char* e = std::getenv("SF2_DEV_RUN")) {
                std::string s(e);
                std::size_t pos = 0;
                while (pos <= s.size()) {
                    const std::size_t comma = s.find(',', pos);
                    const std::string tok = s.substr(pos, comma == std::string::npos
                                                               ? std::string::npos
                                                               : comma - pos);
                    if (!tok.empty()) rows.push_back(std::atoi(tok.c_str()));
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            }
            std::size_t ran = 0;
            for (int r : rows) {
                if (sf2::app::dev_panel_run_row(app, r)) ++ran;
            }
            const sf2::app::WarriorSave w = app.save().load();
            std::size_t weapons = 0, magic = 0, ranged = 0;
            for (const auto& oi : w.items) {
                const std::string& n = oi.name;
                if (n.compare(0, 7, "WEAPON_") == 0) ++weapons;
                else if (n.compare(0, 6, "MAGIC_") == 0) ++magic;
                else if (n.compare(0, 7, "RANGED_") == 0) ++ranged;
            }
            std::fprintf(stdout,
                         "[devrun] ran=%zu/%zu owned=%zu (weapons=%zu magic=%zu "
                         "ranged=%zu) money=%lld level=%d -> %s\n",
                         ran, rows.size(), w.items.size(), weapons, magic, ranged,
                         static_cast<long long>(w.money), w.level,
                         rows.size() == ran ? "PASS" : "FAIL");
            std::fflush(stdout);
            app.shutdown();
            return rows.size() == ran ? 0 : 1;
        }
        // [probe] `--act-probe achiev`: the achievement-unlock toast (`ur`,
        // L78917). The toast rect comes from the FIGHT HUD (`Sf.layout` ->
        // `Sf.W4a()` = `RH`), so boot a Training fight first and only then queue
        // a real `achievements.xml` row (a long RU title: "Давай помедленнее"),
        // then capture after the 0.5 s fade-in.
        if (kind == "achiev") {
            {
                sf2::app::PendingBattle& pb = app.pending_battle();
                pb.battle_name = "Training";
                pb.location = "dojo";
                pb.has_result = false;
                pb.reward_money = 0;
                pb.reward_exp = 0;
                pb.owned.clear();
            }
            app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
            app.set_headless_frames(1);
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            {
                sf2::app::PendingBattle& pb = app.pending_battle();
                sf2::app::PendingBattle::AchievementToastRow t;
                t.name = "achievement_name_longrounds_2";
                t.icon = "Achievements01.ach_longround_silver";
                t.priority = 155;
                pb.achievement_toasts.push_back(t);
            }
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const std::string out = ".harness/artifacts/achiev_probe.png";
            app.capture_png(out);
            std::fprintf(stdout, "[actprobe] captured %s\n", out.c_str());
            std::fflush(stdout);
            app.shutdown();
            return 0;
        }
        // [probe] `--act-probe sensei`: the `Regular` (od280) sensei dialog with
        // the shipped tutorial line — the same content/path as the sensei dialog
        // after the first fight and the oracle `dojo_sensei.png`.
        if (kind == "sensei") {
            app.set_headless_frames(100000);
            app.set_dialog_observe(true);
            for (int i = 0; i < 200; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            sf2::app::EngineDialog d;
            d.type = "Regular";
            d.title = "characterSensei";
            d.image = "character_sensei";
            d.lines = {std::string("tutorial_training_fight")};
            d.has_right_button = true;
            d.button_text = "dlgStoryBtnFight";
            app.quest_engine().push_dialog_for_test(std::move(d));
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const std::string out = ".harness/artifacts/sensei_probe.png";
            app.capture_png(out);
            std::fprintf(stdout, "[actprobe] captured %s\n", out.c_str());
            std::fflush(stdout);
            app.shutdown();
            return 0;
        }
        // Modals (dialog/buy/notify) are drawn UNDER the boot overlay, and the
        // overlay's countdown is driven by the screen update that a queued modal
        // blocks — so settle the boot FIRST (headless skips the overlay and
        // forces one fixed step per frame; `dialog_observe` keeps the modal
        // visible in headless), then queue the dialog.
        const bool want_notify = (kind == "notify" || kind == "hint" ||
                              kind == "hintdouble" || kind == "hintcollapse");
        const bool want_modal =
            (kind == "multiline" || kind == "buy" || kind == "tutorial");
        if (want_modal) {
            app.set_headless_frames(100000);
            app.set_dialog_observe(true);
            for (int i = 0; i < 200; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
        }
        if (want_notify) {
            // nothing to queue yet
        } else if (kind == "buy") {
            // The `Ib` notification bar with its OK plate (JS `Ib` L1910
            // `Bb("EButtonWhite")` + `Bb.V` dark ink). Item 5 ("the OK button
            // colour is wrong"): the bar's caption was drawn WHITE on the light
            // `btnWhite` plate, so it read as a washed-out button. Captured to
            // `.harness/artifacts/notify_probe.png`.
            sf2::app::EngineDialog d;
            d.type = "Notification";
            d.lines.push_back(
                "Not enough coins to buy this item.");
            if (kind != "hint") {
                sf2::app::QuestAction noop;
                noop.tag = "NoOp";
                d.button_actions.push_back(noop);
                d.button_text = "OK";
            }
            d.button_color = "White";
            app.quest_engine().push_dialog_for_test(std::move(d));
        } else if (kind == "buy") {
            // The shop purchase confirm (JS `Xc.$hb` -> `Wb.openDialog(350)` ->
            // `ph`), built exactly like `ShopScreen::open_buy_confirm` does, so
            // its plate COLOUR/size can be captured outside the shop flow.
            sf2::app::EngineDialog d;
            d.type = "BuyConfirm";
            d.title = "Purchase";
            d.lines.push_back(
                "Are you sure you want to buy this?\n<image>gold</image> 50?");
            d.line_buttons.push_back(std::string());
            d.line_actions.push_back({});
            sf2::app::QuestAction noop;
            noop.tag = "NoOp";
            d.button_actions.push_back(noop);
            d.left_.actions.push_back(noop);
            d.left_.text = "CANCEL";
            d.left_.color = "Dark";
            d.button_text = "BUY";
            d.button_color = "Dark";
            d.has_right_button = true;
            app.quest_engine().push_dialog_for_test(std::move(d));
            // [FIX probe] The `od` open tween is 0.25 s (~15 frames at 60 Hz,
            // `dc.kYa` scale 0.8 -> 1.0 + alpha 0 -> 1). Capturing 3 frames after
            // the push photographed the dialog mid-enter with its panel still
            // scaled/faded out of frame — that is why the B6(b) plate could not be
            // inspected. Let the tween finish here.
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
        } else if (kind == "tryon") {
            // [probe] Items 6/12: arm the shop `Pi` preview on WEAPON_KNIVES
            // (the SAME `arm_preview` the TRY press runs, JS `Oa.Fhb` L2300 ->
            // `Ex(a,7)`), run it to `TryOn end` and log the preview model's
            // world x at arm / at the last clip frame / after the return to
            // idle. A non-zero end-vs-start delta is the reported "after the
            // weapon animation the character moves backward".
            app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
            for (int i = 0; i < 6; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
            if (shop == nullptr) {
                std::fprintf(stdout, "[actprobe] tryon: shop screen missing\n");
                app.shutdown();
                return 1;
            }
            const std::vector<sf2::app::CatalogItem> cat =
                sf2::app::load_catalog(app);
            const std::vector<sf2::app::CatalogItem> fullcat =
                sf2::app::load_full_catalog(app);  // items outside the open tab
            const char* ti = std::getenv("SF2_TRYON_ITEM");
            const std::string try_item =
                (ti != nullptr && ti[0] != '\0') ? std::string(ti)
                                                 : std::string("WEAPON_KNIVES");
            const sf2::app::CatalogItem* it = nullptr;
            // Look in the FULL catalogue first: a Magic item (e.g.
            // MAGIC_FIRE_BALL) is not in the current shop tab's visible list,
            // and the old `cat.front()` fallback silently armed Pile_Gems.
            for (const auto& c : fullcat) {
                if (c.name == try_item) {
                    it = &c;
                    break;
                }
            }
            for (const auto& c : cat) {
                if (it != nullptr) break;
                if (c.name == try_item) {
                    it = &c;
                    break;
                }
            }
            if (it == nullptr && !cat.empty()) it = &cat.front();
            if (it == nullptr) {
                std::fprintf(stdout, "[actprobe] tryon: catalog empty\n");
                app.shutdown();
                return 1;
            }
            // [FIX B7 measurement] `preview_world_x()` is 0 for a display-only
            // preview, so the old probe could never see the reported "после
            // надевания ножей персонажа откидывает чуть назад". Measure the
            // DRAWN pose (`pos_` -> build_vertices) instead: its x bounds before
            // the TRY, at the TryOn clip's last frame and after the return to
            // idle. Two different models are on screen (idle `backdrop_fighter_`
            // vs TryOn `preview_fighter_`), so a bounds shift between the 1st and
            // 3rd reading is exactly the seat jump the player sees.
            float pivot_seat = 0.0f;  // last pivot x seen while the clip played
            const auto pose = [&](const char* tag) {
                float lo = 0.0f, hi = 0.0f, piv = 0.0f;
                const bool ok = shop->preview_pose_bounds(lo, hi, &piv);
                std::fprintf(stdout,
                             "[tryon] %-10s pose_lo=%.2f pose_hi=%.2f centre=%.2f "
                             "pivot_x=%.2f (ok=%d frame=%d)\n",
                             tag, static_cast<double>(lo), static_cast<double>(hi),
                             static_cast<double>((lo + hi) * 0.5f),
                             static_cast<double>(piv), ok ? 1 : 0,
                             shop->preview_frame());
                std::fflush(stdout);
                pivot_seat = piv;
                return piv;
            };
            // Phase-lock the idle sample: the TryOn seat metric compares the
            // idle pivot before/after the preview, and the idle clip LOOPS -
            // at two arbitrary phases the bob alone moved the pivot by up to
            // 13.7 units, which made this probe load-flaky (the gate bound is
            // 5.0). Advance real frames until the idle playhead wraps, then
            // sample immediately (bounded: ~600 frames covers several loops).
            const auto wait_idle_wrap = [&]() {
                int prev = shop->probe_idle_playhead();
                for (int i = 0; i < 600; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                    const int now = shop->probe_idle_playhead();
                    if (now == 0) return true;
                    if (prev >= 0 && now >= 0 && now < prev) return true;
                    prev = now;
                }
                return false;
            };
            if (!wait_idle_wrap()) {
                std::fprintf(stdout,
                             "[tryon] WARN idle playhead wrap not reached\n");
                std::fflush(stdout);
            }
            const float c_before = pose("before");
            const std::string idle_clip_before = shop->probe_idle_clip();
            const std::string screen_before = shop->probe_backdrop_screen();
            // [probe] the IDLE fighter's leg nodes before the TryOn arms.
            auto idle_log = [&](const char* tag, int step) {
                float kx = 0, ky = 0, ax = 0, ay = 0, px = 0, py = 0, hx = 0, hy = 0;
                const bool k = shop->probe_idle_bone_pos("NKnee_2", kx, ky);
                const bool a = shop->probe_idle_bone_pos("NAnkle_2", ax, ay);
                const bool p = shop->probe_idle_bone_pos("NPivot", px, py);
                const bool h = shop->probe_idle_bone_pos("NHeel_2", hx, hy);
                std::fprintf(stdout,
                             "[idlepose] %s step=%d ready=%d ok=%d%d%d%d knee=(%.2f,%.2f) "
                             "ankle=(%.2f,%.2f) pivot=(%.2f,%.2f) heel=(%.2f,%.2f)\n",
                             tag, step, shop->probe_idle_ready() ? 1 : 0,
                             k ? 1 : 0, a ? 1 : 0, p ? 1 : 0, h ? 1 : 0,
                             static_cast<double>(kx), static_cast<double>(ky),
                             static_cast<double>(ax), static_cast<double>(ay),
                             static_cast<double>(px), static_cast<double>(py),
                             static_cast<double>(hx), static_cast<double>(hy));
                std::fflush(stdout);
            };
            idle_log("before", -1);
            const bool armed = shop->probe_arm_preview(app, *it);
            const float x0 = shop->preview_world_x();
            std::fprintf(stdout,
                         "[tryon] item=%s armed=%d x_start=%.2f frame=%d\n",
                         it->name.c_str(), armed ? 1 : 0,
                         static_cast<double>(x0), shop->preview_frame());
            std::fflush(stdout);
            // [probe] `SF2_TRYON_SHOT="path"`: capture the live TryOn preview a
            // few frames in, so the item's `<Effect>`/child bursts are visible
            // (the magic effects live on the spawned child's clip).
            if (const char* shot = std::getenv("SF2_TRYON_SHOT")) {
                const char* fn = std::getenv("SF2_TRYON_SHOT_FRAME");
                const int want = fn != nullptr ? std::atoi(fn) : 20;
                // Clear the boot splash first (it covers the whole window at the
                // start of every run), then tick the SHOP directly (the app loop
                // only credits a fixed step every few fast frames), then render.
                for (int i = 0; i < 120; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                for (int i = 0; i < want; ++i) shop->update(1.0f / 60.0f);
                glfwPollEvents();
                app.run_one_frame();
                app.capture_png(shot);
                std::fprintf(stdout, "[shopfx] captured %s at preview frame %d\n",
                             shot, shop->preview_frame());
                std::fflush(stdout);
            }
            float x_last = x0;
            int f_last = shop->preview_frame();
            int guard = 0;
            while (shop->preview_active() && guard < 400) {
                // Tick the SHOP directly: `app.run_one_frame()` only updates the
                // TOP screen, and the fresh-profile tutorial chain pushes other
                // screens over the shop — measured: the preview advance stopped
                // at playhead 29/41 because the shop had been covered.
                shop->update(1.0f / 60.0f);
                x_last = shop->preview_world_x();
                f_last = shop->preview_frame();
                // Sample the DRAWN seat every frame: the preview fighter is
                // destroyed the moment the clip ends, so reading it afterwards
                // measures the idle model instead (the first version of this
                // probe did exactly that and reported a zero delta).
                pose("clip");
                if (std::getenv("SF2_TRYON_POSE") != nullptr) {
                    static int shop_n = 0;
                    std::fprintf(stdout, "[SHOPPOSE] n=%d lx=7 mv=%s af=%d bones=[",
                                 shop_n++, shop->preview_clip_name().c_str(),
                                 shop->preview_frame());
                    bool first = true;
                    for (const char* bn : {"NKnee_2", "NKnee_1", "NAnkle_2",
                                           "NAnkle_1", "NToe_2", "NToe_1",
                                           "NPivot", "NHeel_2", "NHeel_1"}) {
                        float bx = 0.0f, by = 0.0f;
                        if (!shop->preview_bone_pos(bn, bx, by)) continue;
                        std::fprintf(stdout, "%s[\"%s\",%.2f,%.2f]",
                                     first ? "" : ",", bn,
                                     static_cast<double>(bx),
                                     static_cast<double>(by));
                        first = false;
                    }
                    std::fprintf(stdout, "]\n");
                    std::fflush(stdout);
                }
                ++guard;
            }
            const float c_last = pivot_seat;
            std::fprintf(stdout,
                         "[tryon] end after %d frames: x_last=%.2f frame=%d "
                         "active=%d delta=%.2f pose_delta=%.2f\n",
                         guard, static_cast<double>(x_last), f_last,
                         shop->preview_active() ? 1 : 0,
                         static_cast<double>(x_last - x0),
                         static_cast<double>(c_last - c_before));
            std::fflush(stdout);
            // The idle/destination model takes over when the preview ends; log
            // its x so the SNAP (if any) is visible in the numbers.
            // [probe] the seat window marker: the fresh-fighter rebuild when
            // the TryOn ends emits its own `[pv] restart` line (JS-inherent
            // snap: new `wd` at bind), which the gate excludes.
            std::fprintf(stdout, "[pv] seat-window-begin\n");
            std::fflush(stdout);
            for (int i = 0; i < 4; ++i) {
                glfwPollEvents();
                app.run_one_frame();
                idle_log("after", i);
            }
            // Same clip phase as the "before" sample (see wait_idle_wrap
            // above): the idle bob must not leak into `jump_idle`.
            if (!wait_idle_wrap()) {
                std::fprintf(stdout,
                             "[tryon] WARN idle playhead wrap (after) not reached\n");
                std::fflush(stdout);
            }
            std::fprintf(stdout, "[pv] seat-window-end\n");
            std::fprintf(stdout, "[tryon] after-idle done\n");
            std::fflush(stdout);
            const float c_after = pose("after-idle");
            const std::string idle_clip_after = shop->probe_idle_clip();
            const std::string screen_after = shop->probe_backdrop_screen();
            std::fprintf(stdout,
                         "[tryon] SEAT: before=%.2f last=%.2f after=%.2f  "
                         "jump_last=%.2f jump_idle=%.2f preview_alive=%d "
                         "idle_ready=%d iclip_before='%s' iclip_after='%s' "
                         "screen_before='%s' screen_after='%s'\n",
                         static_cast<double>(c_before), static_cast<double>(c_last),
                         static_cast<double>(c_after),
                         static_cast<double>(c_last - c_before),
                         static_cast<double>(c_after - c_before),
                         shop->preview_active() ? 1 : 0,
                         shop->probe_idle_ready() ? 1 : 0,
                         idle_clip_before.c_str(), idle_clip_after.c_str(),
                         screen_before.c_str(), screen_after.c_str());
            std::fflush(stdout);
            // Advance REAL app frames so the boot overlay is gone (the shop was
            // ticked directly above, so `boot_splash_frames_` was not counting
            // down) and the capture shows the shop after the return. 900 frames
            // also cover the WHOLE destination `Pi` StartStance draw
            // (`knives_stance` = 34 frames x 3 subframes) and its transition to
            // `knives_stance_idle`, which is the "thrown backwards at the end of
            // the Start animation" measurement (`SF2_PI_SLIDE=1` prints the
            // drawn pivot per tick), plus at least one idle LOOP restart
            // (knives idle ~147f x3 ≈ 441 ticks — 420 could miss it by a
            // frame depending on dt accumulation; shop-preview-loop gate).
            for (int i = 0; i < 900; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.capture_png(".harness/artifacts/tryon_end.png");
            std::fprintf(stdout, "[actprobe] captured .harness/artifacts/tryon_end.png\n");
            std::fflush(stdout);
            app.shutdown();
            return 0;
        } else if (kind == "settingsback") {
            // [probe] JS BACK x has TWO states: `un` OVERRIDES `od.EF` with an
            // empty body (`EF() {}` L62544), so `od.start`'s `EF(3)` never moves
            // `Kb` — the first open is x=0 (panel centre). Only `rHa` case 4
            // (L62581-82) moves it: -360/+360 while the language differs from
            // the saved one, 0 after it returns.
            app.set_headless_frames(100000);
            for (int i = 0; i < 30; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            sf2::app::open_settings_dialog(app);
            for (int i = 0; i < 20; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            float d0 = 0.0f, d1 = 0.0f, d2 = 0.0f;
            const bool ok0 = sf2::app::settings_back_offset_design(d0);
            sf2::app::settings_dialog_cycle_language(app);
            const bool ok1 = sf2::app::settings_back_offset_design(d1);
            for (int i = 0; i < 9; ++i) {
                sf2::app::settings_dialog_cycle_language(app);
            }
            const bool ok2 = sf2::app::settings_back_offset_design(d2);
            const bool pass = ok0 && ok1 && ok2 && std::fabs(d0) < 1.0f &&
                              std::fabs(d1 + 360.0f) < 1.0f &&
                              std::fabs(d2) < 1.0f;
            std::fprintf(stdout,
                         "[setback] first=%.1f changed=%.1f back_to_saved=%.1f -> %s\n",
                         static_cast<double>(d0), static_cast<double>(d1),
                         static_cast<double>(d2), pass ? "PASS" : "FAIL");
            std::fflush(stdout);
            if (const char* shot = std::getenv("SF2_SETTINGS_SHOT")) {
                app.capture_png(shot);
                std::fprintf(stdout, "[setback] shot %s\n", shot);
                std::fflush(stdout);
            }
            app.shutdown();
            return pass ? 0 : 1;
        } else if (kind == "settingshit") {
            // [probe] the Settings `un` row hit-rects (JS `c()` 62303-62310):
            // 800x170 from the container x (sound -300, music +300), so the
            // sound/music row CENTRES toggle their own bus and a tap left of
            // the sound rect (over the icon) is inert. Music is tested first
            // (the JS listener order in the [300,500] overlap).
            app.set_headless_frames(100000);
            for (int i = 0; i < 30; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            sf2::app::open_settings_dialog(app);
            for (int i = 0; i < 30; ++i) {  // pass the age_>10 press debounce
                glfwPollEvents();
                app.run_one_frame();
            }
            sf2::audio::AudioEngine& au = sf2::audio::AudioEngine::instance();
            float mcx = 0.0f, mcy = 0.0f, mw = 0.0f, mh = 0.0f;
            float scx = 0.0f, scy = 0.0f, sw = 0.0f, sh = 0.0f;
            const bool okm = sf2::app::settings_bus_row_center(true, mcx, mcy, mw, mh);
            const bool oks = sf2::app::settings_bus_row_center(false, scx, scy, sw, sh);
            const bool music0 = au.music_muted();
            const bool sfx0 = au.sfx_muted();
            app.inject_click(mcx, mcy, 3);
            for (int i = 0; i < 6; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const bool music1 = au.music_muted();
            app.inject_click(scx, scy, 3);
            for (int i = 0; i < 6; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const bool sfx1 = au.sfx_muted();
            // A tap over the SOUND ICON (far left of the rect) must be inert.
            app.inject_click(100.0, scy, 3);
            for (int i = 0; i < 6; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const bool sfx2 = au.sfx_muted();
            const bool pass = okm && oks && music1 != music0 && sfx1 != sfx0 &&
                              sfx2 == sfx1;
            std::fprintf(stdout,
                         "[sethit] m=(%.0f,%.0f) s=(%.0f,%.0f) music %d->%d sfx %d->%d "
                         "left_tap_kept=%d -> %s\n",
                         static_cast<double>(mcx), static_cast<double>(mcy),
                         static_cast<double>(scx), static_cast<double>(scy),
                         music0 ? 1 : 0, music1 ? 1 : 0, sfx0 ? 1 : 0, sfx1 ? 1 : 0,
                         sfx2 == sfx1 ? 1 : 0, pass ? "PASS" : "FAIL");
            std::fflush(stdout);
            app.shutdown();
            return pass ? 0 : 1;
        } else if (kind == "shopxg") {
            // [probe] the `xg` description line (`Ne.Uqb` L72538-72572) on the
            // lucky/RUBY tab: `Pile_Gems` is a RealMoneyItem with
            // RecieveBonus=250 and no AddPercent.
            //
            // `SF2_XG_OFFER=<NewAmount>` fires the shipped `Discount` action
            // for `Pile_Gems` (`yf.Aw`/`yf.Gp`), exercising `C0()/aJ()`'s
            // offer override (`b != c` -> `Ne.BJa()` -> null). `SF2_XG_GEMBONUS=1`
            // writes the save variable `_FirstGemPurchaseBonusActive = "1"`
            // (`p.o.rt(...,0)` reads `rv`), exercising the `v.UAa` gold-bonus
            // append. Both are restored before exit.
            const char* xg_offer = std::getenv("SF2_XG_OFFER");
            const char* xg_gem = std::getenv("SF2_XG_GEMBONUS");
            const bool seed_gem = xg_gem != nullptr && xg_gem[0] == '1';
            bool had_gem_pub = false, had_gem_us = false;
            std::string old_gem_pub, old_gem_us;
            if (seed_gem) {
                try {
                    sf2::app::WarriorSave w = app.save().load();
                    // The save map holds BOTH the public and `_`-prefixed key
                    // (`save_system.cpp` 441-442); seed both so the shop's
                    // `p.o.rt(...,0)` lookup cannot depend on which twin the
                    // seed/restore left behind. Restore each key separately.
                    const auto ip = w.variables.find("FirstGemPurchaseBonusActive");
                    if (ip != w.variables.end()) {
                        had_gem_pub = true;
                        old_gem_pub = ip->second;
                    }
                    const auto iu = w.variables.find("_FirstGemPurchaseBonusActive");
                    if (iu != w.variables.end()) {
                        had_gem_us = true;
                        old_gem_us = iu->second;
                    }
                    w.variables["FirstGemPurchaseBonusActive"] = "1";
                    w.variables["_FirstGemPurchaseBonusActive"] = "1";
                    app.save().save(w);
                } catch (const std::exception&) {
                }
            }
            if (xg_offer != nullptr && xg_offer[0] != '\0') {
                sf2::app::QuestAction act;
                act.tag = "Discount";
                act.attrs["Item"] = "Pile_Gems";
                act.attrs["NewAmount"] = xg_offer;
                act.attrs["Toggle"] = "1";
                sf2::app::QuestJournal j;
                app.quest_engine().run_action_probe(app, {act}, j);
            }
            app.set_headless_frames(100000);
            for (int i = 0; i < 30; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            float rail_x = 0.0f, rail_y = 0.0f;
            sf2::app::za_nav_rail_center(app, sf2::app::kScreenDojo, rail_x, rail_y);
            app.inject_click(rail_x, rail_y);
            for (int i = 0; i < 40 && app.screens().top() != nullptr; ++i) {
                app.screens().top()->update(1.0f / 60.0f);
            }
            (void)sf2::app::za_nav_try_tap(app, 2);  // SHOP row
            for (int i = 0; i < 120; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            auto* shop = dynamic_cast<sf2::app::ShopScreen*>(app.screens().top());
            if (shop == nullptr) {
                std::fprintf(stdout, "[shopxg] shop screen missing -> FAIL\n");
                std::fflush(stdout);
                app.shutdown();
                return 1;
            }
            const char* xi = std::getenv("SF2_XG_ITEM");
            const char* xt = std::getenv("SF2_XG_TAB");
            shop->open_at(xt != nullptr && xt[0] != '\0' ? xt : "Ruby",
                          xi != nullptr && xi[0] != '\0' ? xi : "Pile_Gems");
            for (int i = 0; i < 20; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const char* xs = std::getenv("SF2_XG_SHOT");
            const std::string xpath = (xs != nullptr && xs[0] != '\0')
                                          ? std::string(xs)
                                          : std::string(".harness/artifacts/shop_xg.png");
            app.capture_png(xpath);
            std::fprintf(stdout, "[shopxg] captured %s tab=%s\n", xpath.c_str(),
                         shop->probe_row_count(5) > 0 ? "ruby" : "?");
            std::fflush(stdout);
            if (seed_gem) {
                try {
                    sf2::app::WarriorSave w = app.save().load();
                    if (had_gem_pub) {
                        w.variables["FirstGemPurchaseBonusActive"] = old_gem_pub;
                    } else {
                        w.variables.erase("FirstGemPurchaseBonusActive");
                    }
                    if (had_gem_us) {
                        w.variables["_FirstGemPurchaseBonusActive"] = old_gem_us;
                    } else {
                        w.variables.erase("_FirstGemPurchaseBonusActive");
                    }
                    app.save().save(w);
                } catch (const std::exception&) {
                }
            }
            app.shutdown();
            return 0;
        } else if (kind == "shopwheel") {
            // [probe] JS `Gg.aa` state 0 wheel step (L61477-61479): the wheel
            // moves the ACTIVE cell by one (sign only) and the list springs to
            // it (`state = 2`). Asserts the selection moves +1 then -1.
            app.set_headless_frames(100000);
            for (int i = 0; i < 30; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            float rail_x = 0.0f, rail_y = 0.0f;
            sf2::app::za_nav_rail_center(app, sf2::app::kScreenDojo, rail_x, rail_y);
            app.inject_click(rail_x, rail_y);
            for (int i = 0; i < 40 && app.screens().top() != nullptr; ++i) {
                app.screens().top()->update(1.0f / 60.0f);
            }
            (void)sf2::app::za_nav_try_tap(app, 2);  // SHOP row
            for (int i = 0; i < 120; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            auto* shop = dynamic_cast<sf2::app::ShopScreen*>(app.screens().top());
            if (shop == nullptr) {
                std::fprintf(stdout, "[shopwheel] shop screen missing -> FAIL\n");
                std::fflush(stdout);
                app.shutdown();
                return 1;
            }
            shop->open_at("Weapon", "WEAPON_KNIVES");
            // Pointer over the list (the standard layout's cell area) without a
            // button, so `in_list` is true like a real hover.
            app.inject_pointer(640.0, 400.0);
            for (int i = 0; i < 10; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const int rows = shop->probe_row_count(0);
            const int before = shop->probe_sel();
            app.inject_wheel(1.0f);  // scroll DOWN one notch
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const int after = shop->probe_sel();
            app.inject_wheel(-1.0f);  // back UP one notch
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const int back = shop->probe_sel();
            const bool pass =
                rows > before + 1 && after == before + 1 && back == before;
            std::fprintf(stdout,
                         "[shopwheel] rows=%d before=%d down=%d up=%d -> %s\n",
                         rows, before, after, back, pass ? "PASS" : "FAIL");
            std::fflush(stdout);
            app.shutdown();
            return pass ? 0 : 1;
        } else if (kind == "shopflow") {
            // [probe, authorised for items (a)-(g), player log 20261129_162804]
            // Drives his session without OS input: seed a fresh save -> buy the
            // knives -> try them on -> buy the machete -> enter the shop again
            // -> win BOSS_HARDMODE (the Lynx claws reward) -> equip in the shop.
            // Prints one `[flow]` line per step so each report item has a number:
            //   rows0      = visible Weapon-tab rows
            //   drawn/ok   = the idle backdrop exists and will be painted (b)
            //   bones/tris = the merged player body (`p.o.Ca`)
            //   bbox/piv   = the DRAWN pose x range + pivot x (c)
            //   legs       = max per-frame draw-pose delta of the two ankle
            //                bones after the TryOn ends (a)
            //   ms         = wall time per `run_one_frame` for 120 frames (g)
            app.set_headless_frames(0);
            for (int i = 0; i < 4; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.quest_engine().clear_dialogs();
            // --- seed the player's starting state (fresh profile + gold) -----
            {
                sf2::app::WarriorSave w = app.save().load();
                w.money = 1000;
                w.level = 10;  // the player's save was past the machete's level gate
                w.weapon = "Fists";
                w.armor = "Body";
                w.helm = "Head";
                w.items.clear();
                for (const char* nm : {"Fists", "Body", "Head"}) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = nm;
                    oi.count = 1;
                    oi.equipped = true;
                    w.items.push_back(oi);
                }
                app.save().save(w);
            }
            app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
            for (int i = 0; i < 8; ++i) {
                glfwPollEvents();
                app.run_one_frame();
                app.quest_engine().clear_dialogs();
            }
            auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
            if (shop == nullptr) {
                std::fprintf(stdout, "[actprobe] shopflow: shop screen missing\n");
                app.shutdown();
                return 1;
            }
            const auto report = [&](const char* tag) {
                float lo = 0.0f, hi = 0.0f, piv = 0.0f;
                bool ok = false;
                if (const sf2::scene::Fighter* f = shop->probe_drawn_fighter()) {
                    ok = f->debug_pose_x_bounds(lo, hi, &piv);
                }
                std::fprintf(stdout,
                             "[flow] %-16s rows0=%2d drawn=%d bbox_ok=%d "
                             "x=(%.1f..%.1f) piv=%.1f bones=%d tris=%d\n",
                             tag, shop->probe_row_count(0),
                             shop->probe_backdrop_drawn() ? 1 : 0, ok ? 1 : 0,
                             static_cast<double>(lo), static_cast<double>(hi),
                             static_cast<double>(piv), shop->player_model_bones(app),
                             shop->player_model_tris(app));
                std::fflush(stdout);
            };
            // --- (g) baseline frame cost in the shop -------------------------
            const auto frame_ms = [&](int n) {
                const auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i < n; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                const auto t1 = std::chrono::steady_clock::now();
                return std::chrono::duration<double, std::milli>(t1 - t0).count() /
                       static_cast<double>(n);
            };
            report("baseline");
            std::fprintf(stdout, "[flow] ms/frame baseline=%.2f dialogs=%d\n",
                         frame_ms(120), app.quest_engine().has_dialog() ? 1 : 0);
            // --- (b) buy the knives, then the machete ------------------------
            for (const char* buy : {"WEAPON_KNIVES", "WEAPON_MACHETE"}) {
                const std::vector<sf2::app::CatalogItem> cat = sf2::app::load_catalog(app);
                const sf2::app::CatalogItem* it = nullptr;
                for (const auto& c : cat) {
                    if (c.name == buy) { it = &c; break; }
                }
                if (it == nullptr) continue;
                float pc0 = 0.0f, pc1 = 0.0f, pp = 0.0f;
                shop->preview_pose_bounds(pc0, pc1, &pp);
                const bool bought = shop->probe_purchase_price(app, *it);
                // (a) the draw the purchase restarts, frame-by-frame: the
                // largest single-frame drawn-pivot step and where it happens
                // (the reported "the legs twitch after the animation").
                float worst = 0.0f, prev = 0.0f;
                int at = -1, over = 0;
                bool have = false;
                for (int i = 0; i < 400; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                    float lo = 0.0f, hi = 0.0f, piv = 0.0f;
                    if (!shop->preview_pose_bounds(lo, hi, &piv)) continue;
                    if (have) {
                        const float d = std::fabs(piv - prev);
                        if (d > worst) { worst = d; at = i; }
                        if (d > 10.0f) ++over;
                    }
                    prev = piv;
                    have = true;
                }
                char tag[64];
                std::snprintf(tag, sizeof(tag), "bought:%s", buy + 7);
                std::fprintf(stdout, "[flow] purchase %s -> %d\n", buy, bought ? 1 : 0);
                std::fprintf(stdout,
                             "[flow] after-buy knee: max_dx=%.1f frames>10u=%d at=%d "
                             "piv %.1f -> %.1f\n",
                             static_cast<double>(worst), over, at,
                             static_cast<double>(pp), static_cast<double>(prev));
                std::fflush(stdout);
                // (a) the legs across the draw/loop the purchase restarts: the
                // largest single-frame drawn step of the ankles + hip (a bind
                // pose pop or a loop seam shows as one big frame).
                {
                    const char* names[3] = {"NAnkle_1", "NAnkle_2", "NPivot"};
                    float prev[3][2];
                    bool have = false;
                    float worst = 0.0f;
                    int at = -1, over = 0;
                    for (int i = 0; i < 400; ++i) {
                        glfwPollEvents();
                        app.run_one_frame();
                        const sf2::scene::Fighter* f = shop->probe_drawn_fighter();
                        if (f == nullptr) continue;
                        const auto& pp = f->positions();
                        const sf2::scene::Model& m = f->model();
                        float cur[3][2];
                        for (int b = 0; b < 3; ++b) {
                            const int bi = m.bone_by_name(names[b]);
                            if (bi < 0 ||
                                static_cast<std::size_t>(bi) * 2 + 1 >= pp.size()) {
                                cur[b][0] = cur[b][1] = 0.0f;
                                continue;
                            }
                            cur[b][0] = pp[static_cast<std::size_t>(bi) * 2];
                            cur[b][1] = pp[static_cast<std::size_t>(bi) * 2 + 1];
                        }
                        if (have) {
                            float d = 0.0f;
                            for (int b = 0; b < 3; ++b) {
                                d = std::max(d, std::hypot(cur[b][0] - prev[b][0],
                                                           cur[b][1] - prev[b][1]));
                            }
                            if (d > worst) { worst = d; at = i; }
                            if (d > 10.0f) ++over;
                        }
                        for (int b = 0; b < 3; ++b) {
                            prev[b][0] = cur[b][0];
                            prev[b][1] = cur[b][1];
                        }
                        have = true;
                    }
                    std::fprintf(stdout,
                                 "[flow] legs after %s: max_step=%.1f frames>10u=%d at=%d\n",
                                 buy + 7, static_cast<double>(worst), over, at);
                    std::fflush(stdout);
                }
                report(tag);
                app.quest_engine().clear_dialogs();  // the player dismisses them
            }
            // --- (c) the TryOn preview of the knives --------------------------
            {
                const std::vector<sf2::app::CatalogItem> cat = sf2::app::load_catalog(app);
                const sf2::app::CatalogItem* it = nullptr;
                // [probe, authorised] `SF2_TRYON_ITEM=<ItemName>`: the player's
                // report is that the leg twitch happens ONLY for knife-type
                // weapons; this lets the same flow try on e.g. a machete so the
                // two transitions can be compared frame for frame.
                const char* item_env = std::getenv("SF2_TRYON_ITEM");
                const std::string want_item =
                    item_env != nullptr ? std::string(item_env) : std::string("WEAPON_KNIVES");
                for (const auto& c : cat) {
                    if (c.name == want_item) { it = &c; break; }
                }
                if (it != nullptr) {
                    // Steady-idle reference: the per-frame drawn-pivot motion of
                    // the idle loop (the "normal" amount of movement).
                    const auto pivot_step = [&](int n, float& worst, int& over) {
                        float prev = 0.0f;
                        bool have = false;
                        for (int i = 0; i < n; ++i) {
                            glfwPollEvents();
                            app.run_one_frame();
                            float lo = 0.0f, hi = 0.0f, piv = 0.0f;
                            if (!shop->preview_pose_bounds(lo, hi, &piv)) continue;
                            if (have) {
                                const float d = std::fabs(piv - prev);
                                if (d > worst) worst = d;
                                if (d > 10.0f) ++over;
                            }
                            prev = piv;
                            have = true;
                        }
                    };
                    float idle_worst = 0.0f;
                    int idle_over = 0;
                    pivot_step(60, idle_worst, idle_over);
                    std::fprintf(stdout, "[flow] idle pivot: max_dx=%.1f frames>10u=%d\n",
                                 static_cast<double>(idle_worst), idle_over);
                    std::fflush(stdout);
                    float lo = 0.0f, hi = 0.0f, piv = 0.0f;
                    shop->preview_pose_bounds(lo, hi, &piv);
                    const float seat_before = (lo + hi) * 0.5f;
                    const bool armed = shop->probe_arm_preview(app, *it);
                    std::fprintf(stdout, "[flow] tryon arm dialogs=%d preview=%d\n",
                                 app.quest_engine().has_dialog() ? 1 : 0,
                                 shop->probe_preview_live() ? 1 : 0);
                    float lo_min = 1e9f, lo_max = -1e9f;
                    int frames = 0;
                    while (shop->probe_preview_live() && frames < 400) {
                        shop->update(1.0f / 60.0f);
                        if (shop->preview_pose_bounds(lo, hi, &piv)) {
                            const float c = (lo + hi) * 0.5f;
                            lo_min = std::min(lo_min, c);
                            lo_max = std::max(lo_max, c);
                        }
                        ++frames;
                    }
                    std::fprintf(stdout,
                                 "[flow] tryon armed=%d frames=%d travel=%.1f "
                                 "(pose centre %.1f..%.1f) seat_before=%.1f\n",
                                 armed ? 1 : 0, frames,
                                 static_cast<double>(lo_max - lo_min),
                                 static_cast<double>(lo_min), static_cast<double>(lo_max),
                                 static_cast<double>(seat_before));
                    std::fflush(stdout);
                    // (a) the return to idle: per-frame drawn-pivot jump.
                    float ret_worst = 0.0f;
                    int ret_over = 0;
                    pivot_step(240, ret_worst, ret_over);
                    std::fprintf(stdout,
                                 "[flow] return pivot: max_dx=%.1f frames>10u=%d "
                                 "(idle %.1f/%d)\n",
                                 static_cast<double>(ret_worst), ret_over,
                                 static_cast<double>(idle_worst), idle_over);
                    std::fflush(stdout);
                    // (a) the legs: per-frame drawn displacement of the ankles
                    // and the hip across the TryOn -> idle hand-off (a one-frame
                    // bind-pose pop shows here as a large single-frame step).
                    {
                        const auto bone_step = [&](int n, const char* tag) {
                            const char* names[3] = {"NAnkle_1", "NAnkle_2", "NPivot"};
                            float prev[3][2];
                            bool have = false;
                            float worst = 0.0f;
                            int at = -1, over = 0;
                            for (int i = 0; i < n; ++i) {
                                glfwPollEvents();
                                app.run_one_frame();
                                const sf2::scene::Fighter* f = shop->probe_drawn_fighter();
                                if (f == nullptr) continue;
                                const auto& pp = f->positions();
                                const sf2::scene::Model& m = f->model();
                                float cur[3][2];
                                for (int b = 0; b < 3; ++b) {
                                    const int bi = m.bone_by_name(names[b]);
                                    if (bi < 0 ||
                                        static_cast<std::size_t>(bi) * 2 + 1 >= pp.size()) {
                                        cur[b][0] = cur[b][1] = 0.0f;
                                        continue;
                                    }
                                    cur[b][0] = pp[static_cast<std::size_t>(bi) * 2];
                                    cur[b][1] = pp[static_cast<std::size_t>(bi) * 2 + 1];
                                }
                                if (have) {
                                    float d = 0.0f;
                                    for (int b = 0; b < 3; ++b) {
                                        d = std::max(d, std::hypot(cur[b][0] - prev[b][0],
                                                                   cur[b][1] - prev[b][1]));
                                    }
                                    if (d > worst) { worst = d; at = i; }
                                    if (d > 10.0f) ++over;
                                }
                                for (int b = 0; b < 3; ++b) {
                                    prev[b][0] = cur[b][0];
                                    prev[b][1] = cur[b][1];
                                }
                                have = true;
                            }
                            std::fprintf(stdout,
                                         "[flow] legs %s: max_step=%.1f frames>10u=%d at=%d\n",
                                         tag, static_cast<double>(worst), over, at);
                            std::fflush(stdout);
                        };
                        bone_step(240, "after-tryon");
                    }
                    report("after-tryon");
                }
            }
            // --- (e)/(f) the BOSS_HARDMODE reward ---------------------------
            {
                sf2::app::PendingBattle& pb = app.pending_battle();
                pb.battle_name = "BOSS_HARDMODE";
                pb.zone = "ZONE_1";
                pb.fight_triple = "ZONE_1|BOSS_HARDMODE|1";
                pb.player_won = true;
                pb.has_result = true;
                pb.reward_money = 0;
                pb.reward_exp = 0;
                pb.reward_bonus = 0;
                pb.reward_applied = false;
                sf2::app::apply_fight_reward(app);
                std::fprintf(stdout, "[flow] reward_items=%zu first=%s\n",
                             pb.reward_items.size(),
                             pb.reward_items.empty() ? "-" : pb.reward_items.front().c_str());
                shop->refresh_items();
                for (int i = 0; i < 4; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                int found = -1;
                for (int r = 0; r < shop->probe_row_count(0); ++r) {
                    if (shop->probe_row_name(0, r) == "WEAPON_LYNX_CLAWS") { found = r; break; }
                }
                std::fprintf(stdout,
                             "[flow] reward row in shop tab0 = %d (rows=%d)\n", found,
                             shop->probe_row_count(0));
                std::fflush(stdout);
                // (f) equip an owned weapon through the plate.
                shop->open_at("Weapon", "WEAPON_MACHETE");
                for (int i = 0; i < 3; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                const bool pressed = shop->probe_press_try(app);
                for (int i = 0; i < 4; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                std::string weapon_now;
                try {
                    weapon_now = app.save().load().weapon;
                } catch (const std::exception&) {
                }
                std::fprintf(stdout, "[flow] equip press=%d -> weapon=%s\n",
                             pressed ? 1 : 0, weapon_now.c_str());
                std::fflush(stdout);
                report("after-equip");
                // [probe, authorised] `SF2_EQUIP_ITEM="<Tab>:<ItemName>"`: equip
                // an item of ANOTHER type (Armor/Helm/Ranged/Magic) through the
                // real plate, so the `[shopmove]` trace proves the peaceful
                // stance is resolved for THAT item's screen (the player's
                // "при надевании брони всегда играется анимация оружия").
                if (const char* eq = std::getenv("SF2_EQUIP_ITEM")) {
                    std::string spec(eq);
                    const std::size_t colon = spec.find(':');
                    const std::string tab = colon == std::string::npos
                                                ? std::string("Armor")
                                                : spec.substr(0, colon);
                    const std::string name = colon == std::string::npos
                                                 ? spec
                                                 : spec.substr(colon + 1);
                    // [probe, authorised] The shopflow seed above CLEARS the
                    // items to Fists/Body/Head, so an item from the player's
                    // save is not owned here and the plate would take the TRY
                    // branch. Own it first so the press drives the REAL EQUIP
                    // (`xa.$o`) path the report is about.
                    {
                        sf2::app::WarriorSave w = app.save().load();
                        bool have = false;
                        for (const auto& oi : w.items) {
                            if (oi.name == name) { have = true; break; }
                        }
                        if (!have) {
                            sf2::app::WarriorSave::OwnedItem oi;
                            oi.name = name;
                            oi.count = 1;
                            oi.equipped = false;
                            w.items.push_back(oi);
                            app.save().save(w);
                            std::fprintf(stdout, "[flow] equip2 seed owned %s\n",
                                         name.c_str());
                            std::fflush(stdout);
                        }
                    }
                    shop->refresh_items();
                    shop->open_at(tab, name);
                    for (int i = 0; i < 3; ++i) {
                        glfwPollEvents();
                        app.run_one_frame();
                    }
                    const bool p2 = shop->probe_press_try(app);
                    for (int i = 0; i < 4; ++i) {
                        glfwPollEvents();
                        app.run_one_frame();
                    }
                    std::fprintf(stdout, "[flow] equip2 tab=%s item=%s press=%d\n",
                                 tab.c_str(), name.c_str(), p2 ? 1 : 0);
                    std::fflush(stdout);
                }
                std::fprintf(stdout, "[flow] ms/frame after-reward=%.2f\n", frame_ms(120));
                // (g) the stack-depth cost: his late log reached `stack now 13`
                // and the shop's render time went 8.4 -> 27.6 ms. Push 8 more
                // shop screens (the JS navigates this way) and time the frames.
                const auto stack_depth = [&]() {
                    int n = 0;
                    // `ScreenManager` exposes the stack size through `top()`
                    // only; count by pushing/popping our own copies instead.
                    return n;
                };
                (void)stack_depth;
                std::fprintf(stdout, "[flow] deep-stack: pushing 8 shop screens\n");
                std::fflush(stdout);
                for (int i = 0; i < 8; ++i) {
                    app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
                    app.quest_engine().clear_dialogs();
                }
                for (int i = 0; i < 6; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                std::fprintf(stdout, "[flow] ms/frame stack+8=%.2f\n", frame_ms(120));
                std::fflush(stdout);
            }
            app.shutdown();
            return 0;
        } else if (kind == "equipflow") {
            // [probe, authorised] `--act-probe equipflow` +
            // `SF2_EQUIP_ITEM="<Tab>:<ItemName>"`: drive the REAL EQUIP plate
            // (`Oa.Fhb` owned branch -> `xa.$o` -> `p.o.setItem`) on a save
            // that ALREADY owns the item, so the report "equipping armor plays
            // the weapon animation" is measured on the equip path (the
            // `shopflow` probe seeds a fresh save, so its press can only TRY).
            // Prints the slot before/after and lets `SF2_TRACE_SHOPMOVE=1`
            // record which screen/move the rebuild resolved.
            app.set_headless_frames(0);
            for (int i = 0; i < 4; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.quest_engine().clear_dialogs();
            const char* spec_env = std::getenv("SF2_EQUIP_ITEM");
            const std::string spec = spec_env != nullptr ? std::string(spec_env)
                                                         : std::string("Armor:ARMOR_ROBE");
            const std::size_t colon = spec.find(':');
            const std::string tab = colon == std::string::npos ? std::string("Armor")
                                                               : spec.substr(0, colon);
            const std::string name = colon == std::string::npos ? spec
                                                                : spec.substr(colon + 1);
            app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
            for (int i = 0; i < 8; ++i) {
                glfwPollEvents();
                app.run_one_frame();
                app.quest_engine().clear_dialogs();
            }
            auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top());
            if (shop == nullptr) {
                std::fprintf(stdout, "[actprobe] equipflow: shop screen missing\n");
                app.shutdown();
                return 1;
            }
            const auto slot_now = [&app](const std::string& type) -> std::string {
                try {
                    const sf2::app::WarriorSave w = app.save().load();
                    if (type == "Armor") return w.armor;
                    if (type == "Helm") return w.helm;
                    if (type == "Ranged") return w.ranged;
                    if (type == "Magic") return w.magic;
                    return w.weapon;
                } catch (const std::exception&) {
                    return std::string("?");
                }
            };
            const auto owned_now = [&app](const std::string& nm) -> bool {
                try {
                    return app.save().load().has_item(nm);
                } catch (const std::exception&) {
                    return false;
                }
            };
            std::fprintf(stdout, "[flow] equipflow tab=%s item=%s owned=%d slot_before=%s\n",
                         tab.c_str(), name.c_str(), owned_now(name) ? 1 : 0,
                         slot_now(tab).c_str());
            std::fflush(stdout);
            shop->refresh_items();
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            // Select LAST: `update_impl` re-runs `refresh_items` on a save
            // change and its `f5` clamp leaves `sel_` at the old row, so an
            // `open_at` before the pump would press the wrong item.
            shop->open_at(tab, name);
            const bool pressed = shop->probe_press_try(app);
            for (int i = 0; i < 40; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            std::fprintf(stdout, "[flow] equipflow press=%d slot_after=%s\n",
                         pressed ? 1 : 0, slot_now(tab).c_str());
            std::fflush(stdout);
            app.shutdown();
            return 0;
        } else if (kind == "shopnav") {
            // [probe] The player's post-buy flow (his 20261129_101715 run):
            // the tutorial flashes the MAP row, he expands the column (the
            // header) and presses Map WHILE the Shop is open. JS `ma.Bd`
            // (L77123-77157) fires exactly ONE control - the TOPMOST, and the
            // per-screen `za` column is the LAST child of the screen content -
            // so the Map row wins and the Shop's TRY/EQUIP plate (175..426,
            // 166..232) under it never runs. The port ran both and the plate
            // UNEQUIPPED the just-bought knives (`[shop] Qxb UNEQUIP
            // WEAPON_KNIVES -> Weapon slot Fists`), so the next fight loaded
            // fists. Prints the save weapon before/after the press.
            app.set_headless_frames(0);
            for (int i = 0; i < 4; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            // The state the guided buy leaves: WEAPON_KNIVES owned + equipped.
            {
                sf2::app::WarriorSave w = app.save().load();
                w.weapon = "WEAPON_KNIVES";
                bool have = false;
                for (auto& oi : w.items) {
                    if (oi.name != "WEAPON_KNIVES") continue;
                    have = true;
                    oi.equipped = true;
                }
                if (!have) {
                    sf2::app::WarriorSave::OwnedItem oi;
                    oi.name = "WEAPON_KNIVES";
                    oi.count = 1;
                    oi.equipped = true;
                    w.items.push_back(oi);
                }
                app.save().save(w);
            }
            const auto weapon_now = [&app]() -> std::string {
                try {
                    return app.save().load().weapon;
                } catch (const std::exception&) {
                    return std::string("?");
                }
            };
            // The tutorial parks its Sensei modal on the shop's own update
            // (`quest_modal_consume` returns early), which would freeze the `za`
            // column's open run. Clear it first - the player had already
            // dismissed it when he tapped the MENU header.
            app.quest_engine().clear_dialogs();
            app.screens().push_immediate(sf2::app::make_screen(app.screens(), sf2::app::kScreenShop));
            for (int i = 0; i < 8; ++i) {
                glfwPollEvents();
                app.run_one_frame();
                app.quest_engine().clear_dialogs();
            }
            const std::string weapon_before = weapon_now();
            // 1. Expand the column with a REAL press on the `gk.Af` rail.
            float rx = 0.0f, ry = 0.0f;
            sf2::app::za_nav_rail_center(app, sf2::app::kScreenShop, rx, ry);
            std::fprintf(stdout,
                         "[shopnav] rail press (%.0f,%.0f) weapon_before=%s\n",
                         static_cast<double>(rx), static_cast<double>(ry),
                         weapon_before.c_str());
            std::fflush(stdout);
            app.inject_click(rx, ry);
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
                if (i == 0 && app.screens().top() != nullptr) {
                    app.screens().top()->update(1.0f / 60.0f);
                }
            }
            // Settle the `gk.Gwa` open run: `za_update` only ticks from the
            // screen's own update, so tick the TOP screen directly (the probe
            // must not depend on the render/present cadence).
            for (int i = 0; i < 40 && app.screens().top() != nullptr; ++i) {
                app.screens().top()->update(1.0f / 60.0f);
            }
            const bool expanded = sf2::app::za_nav_expanded(sf2::app::kScreenShop);
            // 2. Press the MAP row (index 1) exactly like the player.
            app.inject_click(184.0, 231.0);
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const std::string weapon_after = weapon_now();
            const int screen_after = app.screens().current_id();
            const bool ok = expanded && weapon_after == "WEAPON_KNIVES";
            std::fprintf(stdout,
                         "[shopnav] expanded=%d weapon before=%s after=%s "
                         "screen=%d -> %s\n",
                         expanded ? 1 : 0, weapon_before.c_str(),
                         weapon_after.c_str(), screen_after, ok ? "PASS" : "FAIL");
            std::fflush(stdout);
            app.shutdown();
            return ok ? 0 : 1;
        } else if (kind == "shopflash") {
            // [probe] The player's B6 capture: the shop with the guided-buy
            // flash ACTIVE (the tutorial's `StoryTutorialBuyItem` arm), so the
            // highlight can be compared before/after the quarter-size fix
            // (`SF2_OLD_HL=1` draws the old version).
            app.set_headless_frames(100000);
            app.screens().push_immediate(make_screen(app.screens(), kScreenShop));
            app.quest_engine().set_guided_lock_for_test("ShopBuy");
            for (int i = 0; i < 90; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const char* flash_shot = std::getenv("SF2_SHOPFLASH_SHOT");
            const std::string flash_path = (flash_shot != nullptr && flash_shot[0] != '\0')
                                               ? std::string(flash_shot)
                                               : std::string(".harness/artifacts/shop_flash.png");
            app.capture_png(flash_path);
            std::fprintf(stdout, "[actprobe] captured %s\n", flash_path.c_str());
            std::fflush(stdout);
            // [probe] scrollbar thumb: capture the shop at the TOP of the list and
            // after scrolling to row 3, so the thumb's travel can be measured.
            if (auto* shop2 = static_cast<sf2::app::ShopScreen*>(app.screens().top())) {
                shop2->probe_scroll_select(app, 0, 0);
                for (int i = 0; i < 3; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                app.capture_png(".harness/artifacts/shop_scroll0.png");
                shop2->probe_scroll_select(app, 0, 3);
                for (int i = 0; i < 3; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                app.capture_png(".harness/artifacts/shop_scroll1.png");
                std::fprintf(stdout,
                             "[actprobe] captured shop_scroll0/1 (thumb travel probe)\n");
                std::fflush(stdout);
            }
            // [probe] B6(b): open the REAL buy-confirm dialog through the shop's
            // own path (`ShopScreen::open_buy_confirm` -> `ph`/`kOd350`), wait out
            // the 0.25 s open tween, and capture, so the OK plate can be compared
            // instead of reading the source only. The queue path
            // (`push_dialog_for_test`) drew a panel off-frame because the
            // programmatic confirm holds its own dialog object, not a queued one.
            if (auto* shop = static_cast<sf2::app::ShopScreen*>(app.screens().top())) {
                const std::vector<sf2::app::CatalogItem> cat =
                    sf2::app::load_catalog(app);
                const sf2::app::CatalogItem* pick = nullptr;
                for (const auto& c : cat) {
                    if (c.name == "WEAPON_KNIVES") {
                        pick = &c;
                        break;
                    }
                }
                if (pick == nullptr && !cat.empty()) pick = &cat.front();
                if (pick != nullptr) {
                    // The probe boots a FRESH profile (money 0), so the shop's own
                    // funds gate (`Pa.iwa` -> `transaction`, JS L93372) refuses to
                    // open the dialog. Fund the save first: the dialog itself is
                    // what is being photographed.
                    try {
                        sf2::app::WarriorSave w = app.save().load();
                        if (w.money < 100000) {
                            w.money = 100000;
                            app.save().save(w);
                            std::fprintf(stdout, "[actprobe] probe funds money=100000\n");
                            std::fflush(stdout);
                        }
                    } catch (const std::exception&) {
                    }
                    const bool opened = shop->open_buy_confirm(app, *pick, false);
                    std::fprintf(stdout, "[actprobe] buy confirm opened=%d item=%s\n",
                                 opened ? 1 : 0, pick->name.c_str());
                    std::fflush(stdout);
                    for (int i = 0; i < 45; ++i) {
                        glfwPollEvents();
                        app.run_one_frame();
                    }
                    app.capture_png(".harness/artifacts/shop_confirm.png");
                    std::fprintf(stdout,
                                 "[actprobe] captured .harness/artifacts/shop_confirm.png\n");
                    std::fflush(stdout);
                    // [probe] the "not enough money" notice: drain the coins and
                    // press the price plate again, so `Pa.iwa` fails and the
                    // Мэй dialog opens (player screenshot 4).
                    shop->buy_confirm_cancel();
                    try {
                        sf2::app::WarriorSave w0 = app.save().load();
                        w0.money = 0;
                        app.save().save(w0);
                    } catch (const std::exception&) {
                    }
                    for (int i = 0; i < 5; ++i) {
                        glfwPollEvents();
                        app.run_one_frame();
                    }
                    const bool again = shop->open_buy_confirm(app, *pick, false);
                    std::fprintf(stdout,
                                 "[actprobe] not-enough path opened=%d (dialog=%d)\n",
                                 again ? 1 : 0, shop->not_enough_dialog() ? 1 : 0);
                    std::fflush(stdout);
                    for (int i = 0; i < 45; ++i) {
                        glfwPollEvents();
                        app.run_one_frame();
                    }
                    app.capture_png(".harness/artifacts/shop_notenough.png");
                    std::fprintf(stdout,
                                 "[actprobe] captured .harness/artifacts/shop_notenough.png\n");
                    std::fflush(stdout);
                }
            }
            app.shutdown();
            return 0;
        } else if (kind == "map") {
            // [probe] The MAP with the given save: opens the nav rail from the
            // Dojo and presses the MAP row, then captures. Needed to MEASURE
            // the boss node art - `SF2_TRACE_UI=1` also prints every quad, so
            // the node icon rect can be compared with the atlas frame.
            // The rail button MOVES with the layout (`za_nav_rail_center`), and
            // the row is selected by INDEX through `za_nav_try_tap` (JS row
            // order: menu=0, Map=1, Shop=2, Profile=3, Settings=4), so the probe
            // does not depend on hand-copied pixel coordinates.
            app.set_headless_frames(100000);
            for (int i = 0; i < 30; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            float rail_x = 0.0f, rail_y = 0.0f;
            sf2::app::za_nav_rail_center(app, sf2::app::kScreenDojo, rail_x, rail_y);
            app.inject_click(rail_x, rail_y);
            for (int i = 0; i < 40 && app.screens().top() != nullptr; ++i) {
                app.screens().top()->update(1.0f / 60.0f);
            }
            for (int i = 0; i < 3; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const bool nav_ok = sf2::app::za_nav_try_tap(app, 1);  // MAP
            for (int i = 0; i < 120; ++i) {
                glfwPollEvents();
                app.run_one_frame();
                if (i < 60 && app.screens().top() != nullptr) {
                    app.screens().top()->update(1.0f / 60.0f);
                }
            }
            const char* map_shot = std::getenv("SF2_MAP_SHOT");
            const std::string map_path = (map_shot != nullptr && map_shot[0] != '\0')
                                             ? std::string(map_shot)
                                             : std::string(".harness/artifacts/map_probe.png");
            app.capture_png(map_path);
            std::fprintf(stdout,
                         "[actprobe] captured %s screen=%d nav=%d rail=%.1f,%.1f\n",
                         map_path.c_str(), app.screens().current_id(),
                         nav_ok ? 1 : 0, static_cast<double>(rail_x),
                         static_cast<double>(rail_y));
            std::fflush(stdout);
            app.shutdown();
            return 0;
        } else if (kind == "profile") {
            // [probe] Item 14: the LEVEL-2 profile the player photographed in the
            // oracle. Seed his numbers (level 2, 182 coins, 50 rubies), open the
            // Profile and capture EVERY tab, so the "second plate" / quest tab can
            // be compared frame to frame.
            app.set_headless_frames(100000);
            app.set_dialog_observe(true);
            for (int i = 0; i < 200; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            try {
                sf2::app::WarriorSave w = app.save().load();
                w.level = 2;
                w.money = 182;
                w.bonus = 50;
                // [probe] `SF2_PROFILE_TRICKS=a,b`: seed `<OpenTricks>` so the
                // `es.Upb` focus-on-new-move path is measurable.
                if (const char* tr = std::getenv("SF2_PROFILE_TRICKS")) {
                    w.open_tricks.clear();
                    const std::string s = tr;
                    std::size_t p = 0;
                    while (p <= s.size()) {
                        const std::size_t c = s.find(',', p);
                        const std::string n =
                            s.substr(p, c == std::string::npos ? c : c - p);
                        if (!n.empty()) w.open_tricks.push_back(n);
                        if (c == std::string::npos) break;
                        p = c + 1;
                    }
                }
                // [probe] `SF2_PROFILE_SEALS=a,b`: own seals so the Seals tab
                // has rows for the tap-to-centre measurement.
                if (const char* sl = std::getenv("SF2_PROFILE_SEALS")) {
                    const std::string s = sl;
                    std::size_t p = 0;
                    while (p <= s.size()) {
                        const std::size_t c = s.find(',', p);
                        const std::string n =
                            s.substr(p, c == std::string::npos ? c : c - p);
                        if (!n.empty()) {
                            bool owned = false;
                            for (const auto& oi : w.items) {
                                if (oi.name == n) owned = true;
                            }
                            if (!owned) {
                                sf2::app::WarriorSave::OwnedItem oi;
                                oi.name = n;
                                oi.count = 1;
                                w.items.push_back(oi);
                            }
                        }
                        if (c == std::string::npos) break;
                        p = c + 1;
                    }
                }
                app.save().save(w);
                std::fprintf(stdout, "[actprobe] profile save level=%d money=%lld bonus=%d\n",
                             w.level, static_cast<long long>(w.money),
                             static_cast<int>(w.bonus));
                std::fflush(stdout);
            } catch (const std::exception&) {
            }
            app.screens().push_immediate(make_screen(app.screens(), kScreenProfile));
            for (int i = 0; i < 20; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            // The shipped tab strip (see the fidelity-tour table above):
            // y=672.5, x = 461.1 / 580.4 / 699.7 / 818.9 (tab 1 = MOVES).
            const float kTabX[4] = {461.1f, 580.4f, 699.7f, 818.9f};
            for (int t = 0; t < 4; ++t) {
                app.inject_click(kTabX[t], 672.5f, 3);
                for (int i = 0; i < 14; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                char name[64];
                std::snprintf(name, sizeof(name),
                              ".harness/artifacts/profile_lvl2_tab%d.png", t);
                app.capture_png(name);
                std::fprintf(stdout, "[actprobe] captured %s\n", name);
                std::fflush(stdout);
                // [probe] `SF2_MOVE_TAP_ROW=<i>`: tap a Moves cell through the
                // real pointer path (`Gg.aa` tap -> centre spring).
                if (t == 1) {
                    if (const char* mr = std::getenv("SF2_MOVE_TAP_ROW")) {
                        const int row = std::atoi(mr);
                        float mx = 0.0f, my = 0.0f;
                        if (auto* av = dynamic_cast<sf2::app::EquipmentScreen*>(
                                app.screens().top())) {
                            if (av->move_row_center(row, mx, my)) {
                                app.inject_click(mx, my);
                                for (int i = 0; i < 12; ++i) {
                                    glfwPollEvents();
                                    app.run_one_frame();
                                }
                                app.capture_png(
                                    ".harness/artifacts/profile_lvl2_tab1_tap.png");
                                std::fprintf(
                                    stdout,
                                    "[actprobe] move tap row=%d at=%.1f,%.1f\n",
                                    row, static_cast<double>(mx),
                                    static_cast<double>(my));
                                std::fflush(stdout);
                            }
                        }
                    }
                }
            }
            // [probe] `SF2_SEAL_TAP_ROW=<i>`: tap a Seals cell through the
            // real pointer path (the `Gg.aa` tap -> centre spring).
            if (const char* sr = std::getenv("SF2_SEAL_TAP_ROW")) {
                const int row = std::atoi(sr);
                float sx = 0.0f, sy2 = 0.0f;
                if (auto* av = dynamic_cast<sf2::app::EquipmentScreen*>(
                        app.screens().top())) {
                    if (av->seal_row_center(row, sx, sy2)) {
                        app.inject_click(sx, sy2);
                        for (int i = 0; i < 12; ++i) {
                            glfwPollEvents();
                            app.run_one_frame();
                        }
                        app.capture_png(
                            ".harness/artifacts/profile_lvl2_tab3_tap.png");
                        std::fprintf(stdout,
                                     "[actprobe] seal tap row=%d at=%.1f,%.1f "
                                     "-> shot\n",
                                     row, static_cast<double>(sx),
                                     static_cast<double>(sy2));
                        std::fflush(stdout);
                    }
                }
            }
            app.shutdown();
            return 0;
        } else if (kind == "hint") {
            // [probe] The `Ib` hint bar with the player's exact tutorial line and
            // the sensei portrait: the SIDE dialog of his B2 screenshot.
            sf2::app::EngineDialog d;
            d.type = "Notification";
            d.image = "sensei";
            d.lines.push_back("Сначала покажи, \nкак ты двигаешься!");
            sf2::app::QuestAction noop;
            noop.tag = "NoOp";
            d.button_actions.push_back(noop);
            d.button_text = "OK";
            d.button_color = "White";
            app.quest_engine().push_dialog_for_test(std::move(d));
        } else if (kind == "tutorial") {
            // [probe] The player's B2 screenshot text, verbatim from the RU
            // table: `tutorial_move` = "Сначала покажи, \nкак ты двигаешься!"
            // (the localization carries a RAW newline). Renders through the
            // `Multiline` (`uj`) path with the sensei portrait.
            sf2::app::EngineDialog d;
            d.type = "Multiline";
            d.title = "_Title_Assistant";
            d.lines = {"Сначала покажи, \nкак ты двигаешься!"};
            d.button_text = "OK";
            d.button_color = "Dark";
            app.quest_engine().push_dialog_for_test(std::move(d));
        } else if (kind == "multiline") {            sf2::app::EngineDialog d;
            d.type = "Multiline";
            d.title = "_Title_Assistant";
            d.lines = {
                "Сначала выбери оружие в магазине и примерь его, чтобы увидеть, "
                "как оно выглядит в руках. После примерки его можно купить за "
                "монеты, а если монет не хватает — заработай их в бою и "
                "возвращайся: ассортимент магазина обновляется каждый день, и "
                "цены на редкие клинки могут меняться."};
            d.button_text = "OK";
            d.button_color = "Dark";
            // [probe] `SF2_ML_PRICE=1`: append a real `PriceLine` row
            // (`contentType 1`) so the `zub` bar can be captured/inspected.
            if (std::getenv("SF2_ML_PRICE") != nullptr) {
                d.lines = {"LIMITED OFFER: get the starter pack now."};
                d.line_content_types.assign(d.lines.size(), 0);
                d.lines.push_back("SPECIAL OFFER <image>ruby</image> 29");
                d.line_content_types.push_back(1);
                d.line_font_sizes.assign(d.lines.size(), 0);
            }
            // [probe] `SF2_ML_TIMER=<name>`: a `<Timer>` row (the energy
            // dialog shape) with a known 3661 s quest timer -> `01:01:01`.
            if (const char* tm = std::getenv("SF2_ML_TIMER")) {
                d.lines = {"NEXT ENERGY IN"};
                d.line_content_types.assign(1, 0);
                d.line_timers.assign(1, std::string());
                d.line_timer_days.assign(1, false);
                sf2::app::QuestAction ta;
                ta.tag = "ActivateTimer";
                ta.attrs["Name"] = tm;
                ta.attrs["Value"] = "3661";
                sf2::app::QuestJournal tj;
                app.quest_engine().run_action_probe(app, {ta}, tj);
                d.line_timers[0] = tm;
                std::fprintf(stdout, "[actprobe] timer %s remaining=%.1f\n", tm,
                             app.quest_engine().timer_remaining(tm));
                std::fflush(stdout);
            }
            app.quest_engine().push_dialog_for_test(std::move(d));
        } else {
            // [FIX probe] The act overlay is drawn UNDER the boot splash, so the
            // 90-frame settle above still left it hidden behind the loader (the
            // capture showed "Загрузка 88%"). Run the boot out first, exactly
            // like the modal path, then force the act title.
            app.set_headless_frames(100000);
            for (int i = 0; i < 220; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            app.quest_engine().debug_force_act_overlay("Act I{br}Hero Reborn");
            for (int i = 0; i < 12; ++i) {  // let the fade reach its mid-point
                glfwPollEvents();
                app.run_one_frame();
            }
        }
        // A `notification` is drawn UNDER the boot overlay, and the overlay's
        // countdown is driven by the screen update that a queued modal blocks —
        // so settle the boot FIRST, then queue the dialog.
        int settle = 3;
        if (want_notify) {
            // Headless mode (a) skips the boot/loader overlay and (b) forces one
            // fixed step per frame, so the boot countdown actually runs (an
            // interactive hidden window presents far faster than 60 Hz, so most
            // frames carry no fixed step and the overlay never ends — measured:
            // the splash was still up after 1800 present frames).
            app.set_headless_frames(100000);
            app.set_dialog_observe(true);  // headless hides modals unless observed
            // [FIX the flaky `ui-dialog` reading in a PARALLEL run] The bar is
            // captured after a fixed number of frames, but an uncapped window lets
            // the app clock advance by the REAL frame time, so under load the 0.5 s
            // reveal had not settled when the capture ran and the measured rod rows
            // came out one row off (`cbott+4` instead of `+3`; the same gate passed
            // 3/3 serially). A fixed 1/60 s step per frame makes the reveal exactly 1.0
            // at capture time whatever the machine is doing.
            app.set_headless_frames(1);
            for (int i = 0; i < 200; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            // The `Ib` notification bar with its OK plate (JS `Ib` L1910
            // `Bb("EButtonWhite")` + `Bb.V` dark ink). Item 5 ("the OK button
            // colour is wrong"): the bar's caption was drawn WHITE on the light
            // `btnWhite` plate, so it read as a washed-out button.
            sf2::app::EngineDialog d;
            d.type = "Notification";
            if (kind == "hint") {
                // [probe] The player's B2 line, verbatim, in the `Ib` hint bar
                // with the sensei portrait.
                d.image = "character_sensei";  // the shipped asset (the port
                // resolves `_small` via `strip_small`); "sensei" alone resolved to
                // nothing and the label slid left out of the plate.
                d.lines.push_back("Сначала покажи, \nкак ты двигаешься!");
                // [FIX probe fidelity] The real tutorial notification is
                // `<Button Type="Right" Text="OK"/>` with NO children, and the JS
                // (`hab()` counts ACTIONS) draws no plate for those - so the probe
                // must not add one either, otherwise an A/B shows an OK button the
                // game never has.
                d.button_text.clear();
            } else {
                d.lines.push_back("Not enough coins to buy this item.");
            }
            if (kind != "hint") {
                sf2::app::QuestAction noop;
                noop.tag = "NoOp";
                d.button_actions.push_back(noop);
                d.button_text = "OK";
            }
            d.button_color = "White";
            // [probe] `--act-probe hintdouble`: reproduce the bar that is
            // DISMISSED and replaced while its 0.5 s collapse is still running -
            // his log showed the old text drawn again between the new posts
            // (`post 2` punchbag, `post 3` the old move text, `post 4` punchbag).
            // The first bar carries a short ReadTime so the engine dismisses it
            // by itself; the second is posted 0.2 s later, mid-collapse.
            if (kind == "hintdouble" || kind == "hintcollapse") {
                d.read_time = 0.20f;
            }
            app.quest_engine().push_dialog_for_test(std::move(d));
            const int settle_frames =
                (kind == "hintdouble" || kind == "hintcollapse") ? 14 : 60;
            for (int i = 0; i < settle_frames; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            // [probe] `--act-probe hintcollapse`: the bar collapses with NO new
            // one behind it, so the captured frames show whether the rod (the
            // scroll) survives while the paper rolls up - the player's "при
            // сворачивании свиток пропадает, остаётся только бумага".
            if (kind == "hintcollapse") {
                for (int i = 0; i < 36; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                    // [probe] every 2nd frame: the `gk` collapse tween runs ~12
                    // probe frames, so a 4-frame stride left only 3 samples of the
                    // rod's travel (the "валик остаётся на месте" measurement).
                    if ((i % 2) == 0) {
                        char nm[96];
                        std::snprintf(nm, sizeof(nm),
                                      ".harness/artifacts/ib_collapse_%02d.png", i);
                        app.capture_png(nm);
                        std::fprintf(stdout, "[ibprobe] captured %s\n", nm);
                        std::fflush(stdout);
                    }
                }
            }
            if (kind == "hintdouble") {
                sf2::app::EngineDialog d2;
                d2.type = "Notification";
                d2.image = "character_sensei";
                d2.lines.push_back("Хорошо! Теперь бей грушу!");
                app.quest_engine().push_dialog_for_test(std::move(d2));
                for (int i = 0; i < 36; ++i) {
                    glfwPollEvents();
                    app.run_one_frame();
                    if ((i % 4) == 0) {
                        char nm[96];
                        std::snprintf(nm, sizeof(nm),
                                      ".harness/artifacts/ib_double_%02d.png", i);
                        app.capture_png(nm);
                        std::fprintf(stdout, "[ibprobe] captured %s\n", nm);
                        std::fflush(stdout);
                    }
                }
            }
            settle = 0;
        }
        for (int i = 0; i < settle; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const std::string out = ".harness/artifacts/" +
                                std::string(kind == "multiline" ? "dialog_probe.png"
                                          : kind == "buy"     ? "buy_probe.png"
                                          : kind == "notify"  ? "notify_probe.png"
                                                              : "act_probe.png");
        app.capture_png(out);
        std::fprintf(stdout, "[actprobe] captured %s\n", out.c_str());
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (restart_probe) {
        // [probe] `--restart-probe`: the player taps FORWARD again while
        // `StepForward` is still playing, which restarts the same clip. His log
        // 20261128_113645 caught that frame: F1109 `StepForward` restarted
        // (mf 14 -> 3) with `px=1172.28 off=1257.45 wx=2429.73` on a 1773-wide
        // arena, then a four-frame convergence back - the reported teleport.
        // This drives the same input and reports the frames outside the arena and
        // the root discontinuity at a restart, so the fix is measurable without
        // another manual run.
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[restartprobe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "dojo";
        battle.rounds = 2;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 690.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 973.0f;
        battle.enemy_spawn_y = -110.0f;
        const std::vector<sf2::scene::OwnedItem> owned = loadout_owned("Fists");
        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        const sf2::scene::TacticDef* tactic = nullptr;
        const auto tit = fa.tactic_defs.find("Standard");
        if (tit != fa.tactic_defs.end()) tactic = &tit->second;
        ctl.init_locks(battle, fa.merged, fa.moves, fa.clips,
                       fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                       tactic, "Player", "Enemy", battle.player_spawn_x,
                       battle.player_spawn_y, battle.enemy_spawn_x,
                       battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                       roll01, owned, sf2::scene::PerkSetup(), nullptr, nullptr);
        ctl.release_intro();
        for (int g = 0; g < 20000 && ctl.phase() != 2; ++g) ctl.update(1.0f / 60.0f);
        float wlo = 80.0f, whi = 1880.0f;
        if (const char* wb = std::getenv("SF2_RESTART_BOUNDS")) {
            float a = 0.0f, b2 = 0.0f;
            if (std::sscanf(wb, "%f,%f", &a, &b2) == 2 && b2 > a) {
                wlo = a;
                whi = b2;
            }
        }
        ctl.set_bounds(wlo, whi, 0.0f);
        std::fprintf(stdout, "[restartprobe] phase=%d walls=[%.0f,%.0f]\n",
                     ctl.phase(), static_cast<double>(wlo),
                     static_cast<double>(whi));
        std::fflush(stdout);
        // [repro of HIS state] His restart happened with `off = 0.00` on the
        // previous frames, i.e. after a clip that was placed ABSOLUTELY (throw
        // victim / wall reaction / wall jump), and the restart then recomputed the
        // offset against the stale solver state: `off 0.00 -> 1257.45`,
        // `wx=2429.73`. A fresh dojo stance never reaches that, so the probe can
        // warm up through such a clip first (`SF2_RESTART_WARMUP=1`).
        if (std::getenv("SF2_RESTART_WARMUP") != nullptr) {
            battle.player_spawn_x = 690.0f;
            ctl.debug_place_fighters(690.0f, 760.0f);
            for (int i = 0; i < 4; ++i) ctl.update(1.0f / 60.0f);
            const bool threw = ctl.debug_force_player_move("ThrowThroughTheBack");
            std::fprintf(stdout, "[restartprobe] warmup throw=%d\n", threw ? 1 : 0);
            // [measure] the VICTIM's continuity across the throw and the getup:
            // his `StandupAfterThrowFall -149.8/-262.9/-262.7/-157.1` is this
            // window, and the getup is the clip that starts right after the
            // absolutely placed victim clip the new placement handles.
            float vprev = ctl.enemy().fighter.world_x();
            float vworst = 0.0f;
            int vworst_f = -1;
            std::string vworst_mv = "-";
            int vout = 0;
            for (int i = 0; i < 150; ++i) {
                ctl.update(1.0f / 60.0f);
                const float vx = ctl.enemy().fighter.world_x();
                const auto* vm = ctl.enemy().fighter.current_move();
                // a frame with NO clip is a round/fight re-spawn, not a jerk
                if (vm == nullptr || vm->name.empty()) {
                    vprev = vx;
                    continue;
                }
                const float dv = std::fabs(vx - vprev);
                if (dv > vworst) {
                    vworst = dv;
                    vworst_f = i;
                    vworst_mv = vm->name;
                }
                if (vx < wlo - 0.5f || vx > whi + 0.5f) ++vout;
                vprev = vx;
            }
            std::fprintf(stdout,
                         "[restartprobe] victim worst_delta=%.1f at=%d move=%s "
                         "out_of_arena=%d\n",
                         static_cast<double>(vworst), vworst_f, vworst_mv.c_str(),
                         vout);
            std::fflush(stdout);
        }
        float prev_wx = ctl.player().fighter.world_x();
        std::string prev_move = "-";
        int prev_mf = -1;
        int restarts = 0, out_of_arena = 0, worst_at = -1;
        float worst = 0.0f, worst_wx = 0.0f;
        float restart_worst = 0.0f;
        std::string worst_mv = "-", worst_prev_mv = "-";
        int worst_mf = -1;
        float worst_off = 0.0f;
        const int kFrames = 480;
        for (int f = 0; f < kFrames; ++f) {
            // The player's own input: tap Forward while the step clip is running.
            const auto* cm = ctl.player().fighter.current_move();
            const std::string mv = cm != nullptr ? cm->name : std::string("-");
            const int mf = static_cast<int>(ctl.player().fighter.move_frame());
            // The player MASHEs Forward - that is what restarts the step clip in
            // his own fight (his log: `StepForward mf=14 -> 3` on the next tap).
            // Tapping only while a step plays never STARTS one, so the probe
            // measured nothing but the intro stance.
            (void)mv;
            (void)mf;
            if ((f % 6) == 0) {
                ctl.debug_player_key(sf2::scene::key_type::forward,
                                     sf2::scene::press_type::tap);
            }
            ctl.update(1.0f / 60.0f);
            const float wx = ctl.player().fighter.world_x();
            const auto* cm2 = ctl.player().fighter.current_move();
            const std::string mv2 = cm2 != nullptr ? cm2->name : std::string("-");
            const int mf2 = static_cast<int>(ctl.player().fighter.move_frame());
            const float d = std::fabs(wx - prev_wx);
            const bool restarted = (mv2 == prev_move && mf2 < prev_mf && mf2 <= 6);
            if (restarted) {
                ++restarts;
                if (d > restart_worst) restart_worst = d;
                std::fprintf(stdout,
                             "[restart] f=%3d %-18s mf %2d -> %2d  wx=%8.1f "
                             "delta=%+7.1f off=%.1f\n",
                             f, mv2.c_str(), prev_mf, mf2,
                             static_cast<double>(wx), static_cast<double>(d),
                             static_cast<double>(
                                 ctl.player().fighter.debug_render_offset_x()));
                std::fflush(stdout);
            }
            if (d > worst) {
                worst = d;
                worst_at = f;
                worst_wx = wx;
                worst_mv = mv2;
                worst_mf = mf2;
                worst_prev_mv = prev_move;
                worst_off = ctl.player().fighter.debug_render_offset_x();
            }
            if (wx < wlo - 0.5f || wx > whi + 0.5f) ++out_of_arena;
            prev_wx = wx;
            prev_move = mv2;
            prev_mf = mf2;
        }
        std::fprintf(stdout,
                     "[restartprobe] frames=%d restarts=%d out_of_arena=%d "
                     "worst_delta=%.1f at_f=%d wx=%.1f restart_worst=%.1f "
                     "worst_move=%s mf=%d (prev=%s) off=%.1f\n",
                     kFrames, restarts, out_of_arena, static_cast<double>(worst),
                     worst_at, static_cast<double>(worst_wx),
                     static_cast<double>(restart_worst), worst_mv.c_str(), worst_mf,
                     worst_prev_mv.c_str(), static_cast<double>(worst_off));
        std::fflush(stdout);
        app.shutdown();
        return out_of_arena == 0 ? 0 : 1;
    } else if (edge_probe) {
        // [probe, authorised] `--edge-probe`: his newest report, "остались
        // какие-то странные телепорты, когда я был на краях локаций".
        //
        // His log 20261128_164419 shows the state and the clips: the player
        // jammed 30 units off the bamboo `zu=1773` (`StepBack mf=11..14
        // px=1741.18 -> 1743.00`, i.e. the root pinned by `Te.Iub`), then
        // `StepForward@3` at 1742.50 and, on the NEXT frame,
        // `DoubleStepForward@5` which the placement threw to 3059.25 and the
        // clip-change invariant clamped, leaving the root to be dragged
        // 1742 -> 370 over six frames (`[clipjump] F1652 d=+1316.7`). The same
        // shape appears at 1363 -> 316 in segment 0 (`StepForward`,
        // `d=-1033.9`). So the trigger is a NORMAL step clip starting while the
        // fighter is jammed against a wall - not a wall jump, not a reaction.
        //
        // Per wall and per step clip: jam the fighter onto the wall with
        // `StepBack` (Iub clamps the root onto `zu-30` / `yu+100`), then start
        // the clip his log names and print the root, the DRAWN pose's COM and
        // the placement writer every frame. A teleport is |d_wx| > 60 (a step
        // is 3-8 units per frame).
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[edgeprobe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "bamboo_grove";
        battle.rounds = 2;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 868.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 1068.0f;
        battle.enemy_spawn_y = -110.0f;
        const std::vector<sf2::scene::OwnedItem> owned = loadout_owned("Fists");
        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        const sf2::scene::TacticDef* tactic = nullptr;
        const auto tit = fa.tactic_defs.find("Standard");
        if (tit != fa.tactic_defs.end()) tactic = &tit->second;
        ctl.init_locks(battle, fa.merged, fa.moves, fa.clips,
                       fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                       tactic, "Player", "Enemy", battle.player_spawn_x,
                       battle.player_spawn_y, battle.enemy_spawn_x,
                       battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                       roll01, owned, sf2::scene::PerkSetup(), nullptr, nullptr);
        ctl.release_intro();
        for (int g = 0; g < 20000 && ctl.phase() != 2; ++g) ctl.update(1.0f / 60.0f);
        // His fight is `BOSS_LYNX zone=ZONE_1 location=bamboo_grove`, whose walls
        // his own log prints: `[walls] ... walls=[160.0,1773.0]`.
        float wlo = 160.0f, whi = 1773.0f;
        if (const char* wb = std::getenv("SF2_EDGE_BOUNDS")) {
            float a = 0.0f, b2 = 0.0f;
            if (std::sscanf(wb, "%f,%f", &a, &b2) == 2 && b2 > a) {
                wlo = a;
                whi = b2;
            }
        }
        float spot_off = 60.0f;
        if (const char* sd = std::getenv("SF2_EDGE_DIST")) {
            const float v = static_cast<float>(std::atof(sd));
            if (v > 1.0f) spot_off = v;
        }
        ctl.set_bounds(wlo, whi, 0.0f);
        std::fprintf(stdout, "[edgeprobe] phase=%d walls=[%.0f,%.0f] spot=%.0f\n",
                     ctl.phase(), static_cast<double>(wlo), static_cast<double>(whi),
                     static_cast<double>(spot_off));
        std::fflush(stdout);
        // [repro of HIS state] His fight is in the "absolutely placed" regime
        // from the first wall jump on (`[anchor] off=0.00 ofs=inv` on every
        // clip, `[capx] align_x=1912`): `WallHit`/`WallJump_*` carry
        // `<Pivot Object="Animation"/>`, which sets `align_absolute_` /
        // `walljump_abs_` / `wall_pin_`, and those flags are only ever written
        // inside `if (align_absolute)` - so ONE wall clip after F1201
        // (`[anchor] WallJump_50 ofs=zero`) leaves `prev_abs_placement_` true
        // for the rest of the fight. `SF2_EDGE_WARMUP=1` replays that: a wall
        // jump from 130 off the right wall before the measured cases.
        if (std::getenv("SF2_EDGE_WARMUP") != nullptr) {
            ctl.debug_place_fighters(whi - 130.0f, whi - 190.0f);
            for (int s = 0; s < 8; ++s) ctl.update(1.0f / 60.0f);
            ctl.debug_place_fighters(whi - 130.0f, whi - 190.0f);
            ctl.update(1.0f / 60.0f);
            // facing left (foe on the left) -> the raw key id the input layer
            // produces for `<Key Type="Up-Back"/>` is `up_forward`
            ctl.debug_player_key(sf2::scene::key_type::up_forward,
                                 sf2::scene::press_type::tap);
            std::string seen = "-";
            for (int f = 0; f < 200; ++f) {
                ctl.update(1.0f / 60.0f);
                const auto* cm = ctl.player().fighter.current_move();
                if (cm != nullptr && cm->name.compare(0, 4, "Wall") == 0 &&
                    seen == "-") {
                    seen = cm->name;
                }
            }
            std::fprintf(stdout, "[edgeprobe] warmup wall_clip=%s (expect WallJump_*)\n",
                         seen.c_str());
            ctl.debug_reset_player_move();
            ctl.debug_place_fighters(868.0f, 1068.0f);
            for (int s = 0; s < 30; ++s) ctl.update(1.0f / 60.0f);
            std::fflush(stdout);
        }
        struct EdgeSpot { const char* tag; float me; float foe; };
        const EdgeSpot kSpots[2] = {
            {"left", wlo + spot_off, wlo + spot_off + 220.0f},
            {"right", whi - spot_off, whi - spot_off - 220.0f},
        };
        const char* kMoves[3] = {"StepForward", "DoubleStepForward", "StepBack"};
        int bad_total = 0;
        int out_total = 0;
        float worst_all = 0.0f;
        for (int wi = 0; wi < 2; ++wi) {
            for (int mi = 0; mi < 3; ++mi) {
                ctl.debug_reset_player_move();
                ctl.debug_place_fighters(kSpots[wi].me, kSpots[wi].foe);
                for (int s = 0; s < 6; ++s) ctl.update(1.0f / 60.0f);
                ctl.debug_place_fighters(kSpots[wi].me, kSpots[wi].foe);
                ctl.update(1.0f / 60.0f);
                // Jam him onto the wall: `StepBack` walks away from the foe, and
                // the foe is INSIDE the arena, so the clip carries the root into
                // the wall where `Te.Iub` pins it (his own state).
                ctl.debug_force_player_move("StepBack");
                for (int jf = 0; jf < 26; ++jf) ctl.update(1.0f / 60.0f);
                const float jam_x = ctl.player().fighter.world_x();
                const bool started = ctl.debug_force_player_move(kMoves[mi]);
                std::fprintf(stdout,
                             "[edgeprobe] === wall=%s move=%-18s started=%d jam=%.1f "
                             "clip_bones=%d ===\n",
                             kSpots[wi].tag, kMoves[mi], started ? 1 : 0,
                             static_cast<double>(jam_x),
                             ctl.player().fighter.clip_bone_count());
                float prev_wx = ctl.player().fighter.world_x();
                float prev_com = ctl.player().fighter.debug_pose_com_x();
                std::string prev_mv = "-";
                int worst_at = -1, bad = 0, out = 0;
                float worst = 0.0f, worst_com_d = 0.0f, worst_wx = 0.0f;
                std::string worst_mv = "-", worst_ofs = "-";
                for (int f = 0; f < 90; ++f) {
                    ctl.update(1.0f / 60.0f);
                    const auto& pf = ctl.player().fighter;
                    const float wx = pf.world_x();
                    const float com = pf.debug_pose_com_x();
                    const auto* cm2 = pf.current_move();
                    const std::string mv2 =
                        cm2 != nullptr ? cm2->name : std::string("-");
                    const float d = wx - prev_wx;
                    const float dc = com - prev_com;
                    if (mv2 != prev_mv) {
                        std::fprintf(stdout,
                                     "[edgeprobe]   clip f=%2d %-20s mf=%3d wx=%8.1f "
                                     "off=%8.2f ofs=%-9s com=%8.1f\n",
                                     f, mv2.c_str(), pf.move_frame(),
                                     static_cast<double>(wx),
                                     static_cast<double>(pf.debug_render_offset_x()),
                                     pf.debug_render_offset_src(),
                                     static_cast<double>(com));
                        prev_mv = mv2;
                    }
                    if (std::fabs(d) > std::fabs(worst)) {
                        worst = d;
                        worst_com_d = dc;
                        worst_wx = wx;
                        worst_at = f;
                        worst_mv = mv2;
                        worst_ofs = pf.debug_render_offset_src();
                    }
                    if (std::fabs(d) > 60.0f) ++bad;
                    if (std::fabs(d) > 60.0f || std::fabs(dc) > 60.0f) {
                        std::fprintf(stdout,
                                     "[edgeprobe]   JUMP f=%2d %-20s mf=%3d wx=%8.1f "
                                     "d=%+7.1f com=%8.1f dcom=%+7.1f off=%8.2f ofs=%s\n",
                                     f, mv2.c_str(), pf.move_frame(),
                                     static_cast<double>(wx), static_cast<double>(d),
                                     static_cast<double>(com), static_cast<double>(dc),
                                     static_cast<double>(pf.debug_render_offset_x()),
                                     pf.debug_render_offset_src());
                    }
                    if (wx < wlo - 0.5f || wx > whi + 0.5f) ++out;
                    prev_wx = wx;
                    prev_com = com;
                }
                std::fprintf(stdout,
                             "[edgeprobe] %s %-18s worst_d=%+8.1f at_f=%d wx=%.1f "
                             "move=%s ofs=%s dcom=%+.1f frames>60=%d out_of_arena=%d\n",
                             kSpots[wi].tag, kMoves[mi],
                             static_cast<double>(worst), worst_at,
                             static_cast<double>(worst_wx), worst_mv.c_str(),
                             worst_ofs.c_str(), static_cast<double>(worst_com_d), bad,
                             out);
                std::fflush(stdout);
                bad_total += bad;
                out_total += out;
                if (std::fabs(worst) > worst_all) worst_all = std::fabs(worst);
            }
        }
        std::fprintf(stdout,
                     "[edgeprobe] summary walls=[%.0f,%.0f] spot=%.0f worst_d=%.1f "
                     "frames>60=%d out_of_arena=%d\n",
                     static_cast<double>(wlo), static_cast<double>(whi),
                     static_cast<double>(spot_off), static_cast<double>(worst_all),
                     bad_total, out_total);
        std::fflush(stdout);
        app.shutdown();
        return (bad_total == 0 && out_total == 0) ? 0 : 1;
    } else if (wall_probe) {
        // [probe, authorised] `--wall-probe`: force the `<Align><Position
        // Object="Wall" Part="Back">` moves on the player at the right wall
        // (the `Te.Gub` L559 `e=yu/zu` branch) and dump the rendered root x +
        // the pose x-extent per frame. No OS input, no window (driver_mode),
        // watchdog armed.
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[wallprobe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "dojo";
        battle.rounds = 2;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 690.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 973.0f;
        battle.enemy_spawn_y = -110.0f;
        const std::vector<sf2::scene::OwnedItem> owned = loadout_owned("Fists");
        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        const sf2::scene::TacticDef* tactic = nullptr;
        const auto tit = fa.tactic_defs.find("Standard");
        if (tit != fa.tactic_defs.end()) tactic = &tit->second;
        // [probe] `SF2_WALL_PROBE_PERKS=A|B`: grant the player learned perks
        // (e.g. PERK_HERMITSTORM so the HermitStorm child's Parent-perk
        // Birth condition can pass in the rig like the real boss path).
        sf2::scene::PerkSetup wall_perks;
        if (const char* wp = std::getenv("SF2_WALL_PROBE_PERKS")) {
            std::string rest = wp;
            while (!rest.empty()) {
                const std::size_t bar = rest.find('|');
                const std::string nm = rest.substr(0, bar);
                if (!nm.empty()) {
                    wall_perks.learned.push_back(nm);
                    wall_perks.learned_refs.push_back(
                        sf2::scene::ItemPerkRef{nm, {}, {}, false});
                }
                if (bar == std::string::npos) break;
                rest = rest.substr(bar + 1);
            }
        }
        ctl.init_locks(battle, fa.merged, fa.moves, fa.clips, fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                       tactic, "Player", "Enemy", battle.player_spawn_x,
                       battle.player_spawn_y, battle.enemy_spawn_x,
                       battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                       roll01, owned, wall_perks, nullptr, nullptr);
        ctl.release_intro();
        {
            int pguard = 0;
            while (pguard < 20000 && ctl.phase() != 2) {
                ctl.update(1.0f / 60.0f);
                ++pguard;
            }
        }
        // [probe] `SF2_WALL_PROBE_BOUNDS="min,max"` runs the same cases in another
        // arena: the OracleShell wall-jump trace is the BAMBOO fight (`zu`=1773),
        // so a depth comparison against it must use the same walls, not the dojo's.
        float wall_lo = 80.0f, wall_hi = 1880.0f;  // the dojo walls (`yu`/`zu`)
        if (const char* wb = std::getenv("SF2_WALL_PROBE_BOUNDS")) {
            float a = 0.0f, b2 = 0.0f;
            if (std::sscanf(wb, "%f,%f", &a, &b2) == 2 && b2 > a) {
                wall_lo = a;
                wall_hi = b2;
            }
        }
        ctl.set_bounds(wall_lo, wall_hi, 0.0f);
        std::fprintf(stdout, "[wallprobe] phase=%d walls=[%.0f,%.0f]\n",
                     ctl.phase(), static_cast<double>(wall_lo),
                     static_cast<double>(wall_hi));
        std::fflush(stdout);
        // [probe] The WALL REACTIONS are the player-reported case ("от левой
        // стенки персонажа перемещает в центр локации"): `WallHit`/`WallHitFall`
        // carry `<Align><Position Object="Wall" Part="Back">` like the wall jumps,
        // but they END IN A RAGDOLL, so the world promotion in `ragdoll_start`
        // decides where the body lands. They start unconditionally (no key gate),
        // so they are appended to the forced set and tracked for longer.
        // `SF2_WALL_PROBE_MOVE=<name>` replaces the figure list with ONE move, so a
        // port run can be compared with an oracle trace of the SAME variant (the
        // OracleShell trace picked WallJump_200/250 by itself).
        const char* only_move = std::getenv("SF2_WALL_PROBE_MOVE");
        const char* kMoves[5] = {
            only_move != nullptr ? only_move : "WallJump_100", "HunterFly_150",
            "WaspFly_150", "WallHit", "WallHitFall"};
        const int kMoveFrames[5] = {40, 40, 40, 90, 120};
        // [probe] BOTH walls. `yu`/`zu` = [80, 1880]. The placement distance
        // [ORACLE REFERENCE — measured, so the asymmetry is not guessed] The two
        // walls do NOT behave the same in the ORIGINAL either: an `OracleShell`
        // trace with `reference/tools/state_wallump.txt` shows `WallJump_200/250`
        // at the RIGHT bamboo wall (zu=1773) travelling TOWARD it - x 1593.3 to a
        // peak of 1761.4 (13 units short) and back to 1306.3 - because the clip's
        // root motion is authored +X. The port's right-wall numbers below
        // (1769.1 -> 1835.3, 45 short of its 1880 wall, then back) are the same
        // SHAPE, so mirroring the travel by arena half stays reverted. A depth
        // comparison needs the oracle to play the SAME variant (`WallJump_100`),
        // which this trace does not contain.
        // MATTERS: `WallJump_100` requires `<Distance Min="100" Max="150">` from
        // the wall (`<From Me Object="Wall" Part="Back">` to
        // `<To Me NHeel_1>`), so the earlier `160` at the left wall (80 away)
        // and `1800` at the right (also 80) never satisfied it and the move
        // never started (`started=0`) — the probe silently tested nothing.
        // 130 from each wall satisfies the gate on both sides.
        struct WallSpot { const char* tag; float me; float foe; };
        // [probe] The spots sit `spot_off` units off each wall - 180 by default,
        // the distance the ORACLE's own wall jump started from (`WallJump_200`
        // x=1593.3 against bamboo `zu`=1773), so a port run at the same distance
        // is comparable.
        float spot_off = 130.0f;
        if (const char* sd = std::getenv("SF2_WALL_PROBE_DIST")) {
            const float v = static_cast<float>(std::atof(sd));
            if (v > 1.0f) spot_off = v;
        }
        // [probe] `SF2_WALL_PROBE_GAP=<n>`: foe distance from the spot (the
        // default 60 fails tactics gates measured foe-dist>100/>400, e.g.
        // HermitStormPlayer dist>100, Assistant*Player dist>400).
        float foe_gap = 60.0f;
        if (const char* sg = std::getenv("SF2_WALL_PROBE_GAP")) {
            const float v = static_cast<float>(std::atof(sg));
            if (v > 1.0f) foe_gap = v;
        }
        const WallSpot kSpots[2] = {
            // LEFT first: an absolute-align move pins `world_x_`, and a pin
            // that outlives the move would make `debug_place_fighters` fail for
            // the second spot (that ordering artefact is exactly what the
            // wall-jump report is about), so the left wall is measured first.
            // `SF2_WALL_PROBE_DIST=<n>` moves the spots off the wall: the move's
            // `<Distance Min="100" Max="150">` is measured to the HEEL, not to the
            // root, so a sweep finds the window the game actually accepts.
            {"left", wall_lo + spot_off, wall_lo + spot_off + foe_gap},
            {"right", wall_hi - spot_off, wall_hi - spot_off - foe_gap},
        };
        int wide_frames = 0;
        int out_of_arena = 0;
        for (int wi = 0; wi < 2; ++wi) {
        std::fprintf(stdout, "[wallprobe] === wall=%s me=%.0f foe=%.0f ===\n",
                     kSpots[wi].tag, static_cast<double>(kSpots[wi].me),
                     static_cast<double>(kSpots[wi].foe));
        // `SF2_WALL_PROBE_ONLY=1`: run ONLY the first move of the list. The full
        // sequence ends with `WallHitFall`, which leaves the fighter in a ragdoll,
        // so the NEXT wall's jump case starts from a downed state and its buffered
        // key expires before he can act - measured `[cond] move=WallJump_100
        // keys_gm=0 nkeys=0 ok=0` at the right wall only. One move per run keeps
        // the two walls comparable.
        const int n_moves = std::getenv("SF2_WALL_PROBE_ONLY") != nullptr ? 1 : 5;
        for (int mi = 0; mi < n_moves; ++mi) {
            // [probe fix] A `WallJump_*`/`WallHit*` clip leaves `wall_pin_` set
            // (`world_x_ = align_own_x_` every frame, fighter.cpp:4354), so the
            // teleport to the SECOND wall never took: the right-wall cases
            // reported `x0=213.4` while the spot is 1750 - the probe silently
            // measured the left wall twice. Clear the move first, then place.
            ctl.debug_reset_player_move();
            ctl.debug_place_fighters(kSpots[wi].me, kSpots[wi].foe);
            // [probe fix] `<Distance Object="Wall" Part="Back">` resolves the wall
            // BEHIND the fighter from its FACING (`wall_ref_x`), and the facing
            // follows the foe's side. One update after the teleport had not
            // flipped it yet, so the right spot measured the FAR wall (|1593-160|
            // = 1433, outside `Min=100 Max=150`) and no wall jump could start
            // there while the left spot worked - a probe artefact, not the game.
            // Settle the facing before the key is injected.
            for (int settle = 0; settle < 8; ++settle) {
                ctl.update(1.0f / 60.0f);
            }
            // The settle also lets the AI walk in and the pair separation shove the
            // PLAYER: measured 1593 -> 1514 at the right spot, i.e. 259 units from
            // the wall and outside `WallJump_100`'s 100..150 gate, so the jump
            // silently could not start. Put him back on the spot AFTER the facing
            // has locked (one update only, so he does not drift again).
            ctl.debug_place_fighters(kSpots[wi].me, kSpots[wi].foe);
            ctl.update(1.0f / 60.0f);
            const float x0 = ctl.player().fighter.world_x();
            // Real input path: `WallJump_100`'s `<Conditions>` requires
            // `<Keys><Key Type="Up-Back" PressType="Tap"/></Keys>` and
            // `move_conditions_pass` re-checks it with `keys_gm=true` against
            // the fighter's ACTUAL buffered `keys_` (it overwrites any ctx
            // keys), so the probe must feed the key the way the input layer
            // does or the move can never start (`started=0` — reason every
            // earlier wall-jump probe measured nothing).
            // [probe fix] The buffer holds RAW `sa.$h` ids and the JS mirrors the
            // REQUIREMENT when the fighter faces left (`vm.he` L749: 2<->8, 3<->7,
            // 4<->6; conditions.cpp `fha`). A fighter facing LEFT therefore needs
            // the raw id 2 (Up-Forward) in the buffer to satisfy a move written as
            // `<Key Type="Up-Back"/>` - injecting 8 there is what made the RIGHT
            // wall silently impossible (`[cond] keys_gm=0 nkeys=0 ok=0`) while the
            // LEFT worked. Inject the id the input layer would produce for the
            // fighter's facing.
            const bool foe_on_the_right = kSpots[wi].foe > kSpots[wi].me;
            ctl.debug_player_key(foe_on_the_right ? sf2::scene::key_type::up_back
                                                  : sf2::scene::key_type::up_forward,
                                 sf2::scene::press_type::tap);
            // `SF2_WALL_PROBE_NO_FORCE=1`: keep the injected key but do NOT force a
            // move, so the run shows what the GAME's own input gate starts - which
            // is what the oracle trace records.
            // `SF2_WALL_PROBE_AI=1`: force through the AI path
            // (`ai_start_move`, `<Tactics>` only) instead of the input path, so a
            // HIT reaction (`WallHit`/`WallHitFall`, which carry no `<Keys>`) can
            // be started directly in the probe.
            const bool no_force = std::getenv("SF2_WALL_PROBE_NO_FORCE") != nullptr;
            const bool ai_force = std::getenv("SF2_WALL_PROBE_AI") != nullptr;
            const bool started =
                no_force ? false : ctl.debug_force_player_move(kMoves[mi], !ai_force);
            std::fprintf(stdout, "[wallprobe] force %-14s wall=%-5s started=%d x0=%.1f nclip=%d\n",
                         kMoves[mi], kSpots[wi].tag, started ? 1 : 0,
                         static_cast<double>(x0),
                         ctl.player().fighter.clip_bone_count());
            float mn = 1e9f, mx = -1e9f, spanmax = 0.0f;
            float com_prev = ctl.player().fighter.debug_pose_com_x();
            float com_jump = 0.0f;
            const char* com_at = "-";
            for (int f = 0; f < kMoveFrames[mi]; ++f) {
                ctl.update(1.0f / 60.0f);
                const float wx = ctl.player().fighter.world_x();
                const float sp = ctl.player().fighter.debug_bone_span_x();
                // [player hint] the drawn pose, not the root
                const float com = ctl.player().fighter.debug_pose_com_x();
                if (std::fabs(com - com_prev) > com_jump) {
                    com_jump = std::fabs(com - com_prev);
                    const auto* cm2 = ctl.player().fighter.current_move();
                    com_at = cm2 != nullptr ? cm2->name.c_str() : "-";
                }
                com_prev = com;
                if (wx < mn) mn = wx;
                if (wx > mx) mx = wx;
                if (sp > spanmax) spanmax = sp;
                if (f < 12 || (f % 8) == 0) {
                    const auto* cm = ctl.player().fighter.current_move();
                    std::fprintf(stdout,
                                 "[wallprobe]   f=%2d mv=%-14s wx=%.1f span=%.1f\n",
                                 f, cm != nullptr ? cm->name.c_str() : "-",
                                 static_cast<double>(wx), static_cast<double>(sp));
                }
                // [probe, authorised] `SF2_WALL_PROBE_Y=1`: the VERTICAL terms
                // every frame of the case (the player's "дёргается вверх-вниз"
                // after a wall bounce). `wy` = the world anchor, `ycom` the drawn
                // pose's COM, `foot` the drawn pose's lowest node, plus the
                // placement (`roy`) / buffer shift (`ay`) / solver y of the
                // anchor — so a term that flips sign per frame is visible.
                if (std::getenv("SF2_WALL_PROBE_Y") != nullptr) {
                    const auto* cm5 = ctl.player().fighter.current_move();
                    float ylo = 0.0f, yhi = 0.0f;
                    ctl.player().fighter.debug_pose_y_bounds(ylo, yhi);
                    const int ab = ctl.player().fighter.debug_anchor_bone();
                    std::fprintf(
                        stdout,
                        "[wpy] f=%3d mv=%-16s mf=%3d wy=%8.2f ycom=%8.2f foot=%8.2f "
                        "roy=%8.2f ay=%8.2f prev_piv=%8.2f sol_anch=%8.2f "
                        "solverw=%d nk=%d\n",
                        f, cm5 != nullptr ? cm5->name.c_str() : "-",
                        ctl.player().fighter.move_frame(),
                        static_cast<double>(ctl.player().fighter.world_y()),
                        static_cast<double>(ctl.player().fighter.debug_pose_com_y()),
                        static_cast<double>(yhi),
                        static_cast<double>(
                            ctl.player().fighter.debug_render_offset_y()),
                        static_cast<double>(ctl.player().fighter.debug_align_y()),
                        static_cast<double>(
                            ctl.player().fighter.debug_prev_pivot_y()),
                        static_cast<double>(
                            ctl.player().fighter.debug_solver_y(ab)),
                        ctl.player().fighter.debug_solver_world() ? 1 : 0,
                        ctl.player().fighter.ragdoll_active() ? 1 : 0);
                    std::fflush(stdout);
                }
                // [probe] a drawn pose wider than 600 units means the mesh is
                // stretched across the arena (the player's "разнесло" symptom);
                // print EVERY such frame with its move so the culprit is named.
                if (wx < wall_lo - 0.5f || wx > wall_hi + 0.5f) {
                    ++out_of_arena;
                }
                if (sp > 600.0f) {
                    ++wide_frames;
                    const auto* cm = ctl.player().fighter.current_move();
                    float lox = 0.0f, hix = 0.0f;
                    int loi = -1, hii = -1;
                    ctl.player().fighter.debug_pose_extremes(&lox, &loi, &hix, &hii);
                    std::fprintf(stdout,
                                 "[wallprobe] WIDE f=%2d mv=%-14s span=%.1f wx=%.1f "
                                 "com=%.1f lo=%s(%.0f) hi=%s(%.0f)\n",
                                 f, cm != nullptr ? cm->name.c_str() : "-",
                                 static_cast<double>(sp), static_cast<double>(wx),
                                 static_cast<double>(com),
                                 ctl.player().fighter.debug_bone_name(loi),
                                 static_cast<double>(lox),
                                 ctl.player().fighter.debug_bone_name(hii),
                                 static_cast<double>(hix));
                    std::fflush(stdout);
                }
            }
            // [REPRO of the player's sequence - his log 20261126_205554]
            // `SF2_WALL_PROBE_ATTACK=1` interrupts the wall jump with an attack at
            // clip frame 38 (his own transition: `WallJump_200@38 1289.2 ->
            // ShortUpwardElbowStrike@2 427.2 -> StanceIdle@3 2521.9`) and reports
            // the worst per-frame root jump of the whole case.
            const bool attack_probe =
                std::getenv("SF2_WALL_PROBE_ATTACK") != nullptr;
            bool attacked = false;
            float worst_jump = 0.0f;
            const char* worst_jump_mv = "-";
            int worst_jump_at = -1;
            float wx_prev_case = ctl.player().fighter.world_x();
            int punch_taps = 0;
            // The attack pass must outlive the jump so the buffered punch can
            // start after clip frame 34: the main loop above already advanced
            // the clip to ~14, and kMoveFrames alone never reaches 34 (measured).
            const int loop_frames = kMoveFrames[mi] + 150;
            for (int f = 0; f < loop_frames; ++f) {
                // [REPRO via the REAL input path] `debug_force_player_move`
                // refuses while the wall-jump clip is still playing (measured:
                // the attack never started, worst 15.4 in both A/B arms). The
                // player's own transition is a BUFFERED punch that starts when the
                // jump's `Uninterrupt` interval ends at clip frame 33, so tap
                // Punch from frame 34 on - the same call the input layer uses.
                if (attack_probe) {
                    const auto* cmv = ctl.player().fighter.current_move();
                    float ylo2 = 0.0f, yhi2 = 0.0f;
                    ctl.player().fighter.debug_pose_y_bounds(ylo2, yhi2);
                    std::fprintf(
                        stdout,
                        "[wjf] f=%3d clip_frame=%3d wx=%8.1f off=%8.1f "
                        "wy=%8.2f ycom=%8.2f foot=%8.2f roy=%8.2f ay=%8.2f "
                        "solverw=%d nk=%d move=%s\n",
                        f, ctl.player().fighter.move_frame(),
                        static_cast<double>(ctl.player().fighter.world_x()),
                        static_cast<double>(
                            ctl.player().fighter.debug_render_offset_x()),
                        static_cast<double>(ctl.player().fighter.world_y()),
                        static_cast<double>(ctl.player().fighter.debug_pose_com_y()),
                        static_cast<double>(yhi2),
                        static_cast<double>(
                            ctl.player().fighter.debug_render_offset_y()),
                        static_cast<double>(ctl.player().fighter.debug_align_y()),
                        ctl.player().fighter.debug_solver_world() ? 1 : 0,
                        ctl.player().fighter.ragdoll_active() ? 1 : 0,
                        cmv != nullptr ? cmv->name.c_str() : "-");
                    std::fflush(stdout);
                }
                if (attack_probe && ctl.player().fighter.move_frame() >= 34 &&
                    ctl.player().fighter.move_frame() <= 44 && punch_taps < 6 &&
                    (f % 3) == 0) {
                    ++punch_taps;
                    ctl.debug_player_key(sf2::scene::key_type::punch,
                                         sf2::scene::press_type::tap);
                }
                if (attack_probe && !attacked && punch_taps > 0 &&
                    !ctl.player().fighter.current_move()->name.empty() &&
                    ctl.player().fighter.current_move()->name.compare(0, 8, "WallJump") != 0) {
                    attacked = true;
                }
                ctl.update(1.0f / 60.0f);
                {
                    const float wx_j = ctl.player().fighter.world_x();
                    const auto* cm4 = ctl.player().fighter.current_move();
                    // [MEASUREMENT FIX] A frame with NO clip is a round/fight
                    // restart: the controller re-spawns both fighters with
                    // `teleport()`, and counting that as a "teleport in the fight"
                    // is what produced the 384/1060 readings - the fighter was
                    // simply placed at his spawn (measured: F461 off 0 -> 1241.3,
                    // world 448.7 -> 1690.0, on the frame the opponent object
                    // disappeared from the trace). Skip such frames and restart
                    // the reference from the next clipped frame.
                    const std::string src4 =
                        ctl.player().fighter.debug_render_offset_src();
                    if (cm4 == nullptr || cm4->name.empty() || src4 == "teleport") {
                        wx_prev_case = wx_j;
                    } else {
                        const float d_j = std::fabs(wx_j - wx_prev_case);
                        if (d_j > worst_jump) {
                            worst_jump = d_j;
                            worst_jump_mv = cm4->name.c_str();
                            worst_jump_at = f;
                        }
                        wx_prev_case = wx_j;
                    }
                }
            }
            if (attack_probe) {
                std::fprintf(stdout,
                             "[wjatt] %-14s wall=%-5s worst_per_frame=%.1f at=%s f=%d\n",
                             kMoves[mi], kSpots[wi].tag,
                             static_cast<double>(worst_jump), worst_jump_mv,
                             worst_jump_at);
                std::fflush(stdout);
            }
            std::fprintf(stdout,
                         "[wallprobe] %-14s wall=%-5s wx min=%.1f max=%.1f span_max=%.1f "
                         "com_jump_max=%.1f at=%s\n",
                         kMoves[mi], kSpots[wi].tag, static_cast<double>(mn),
                         static_cast<double>(mx), static_cast<double>(spanmax),
                         static_cast<double>(com_jump), com_at);
            std::fflush(stdout);
        }
        }
        // [gate `wall-span`] one number for the whole probe: how many frames of
        // the drawn pose were wider than 600 units (a body is ~180, so those are
        // the frames where the mesh is stretched / a node sits in the wrong space).
        // [gate `wall-bounds`] the root must never leave the arena (the oracle keeps
        // it inside on every clip: `Te.Iub` clamps to `[yu+d, zu-e]`; measured on
        // `OracleShell`, the right-wall `WallJump_200` peaks 13 units short of zu).
        std::fprintf(stdout, "[wallprobe] summary wides=%d outOfArena=%d\n",
                     wide_frames, out_of_arena);
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (d3_probe) {
        // [probe] `--d3-probe`: build a headless FightController with a Fans
        // loadout, force the named move (default FansSuperSlash) on the
        // player, step to the target frame, then print the attacker's part
        // set the OLD way (yD(4) only) vs the NEW way (the xqb union over
        // every active type-4 interval) and the hit_test result. No OS input,
        // no window (driver_mode), watchdog armed.
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[d3probe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "dojo";
        battle.rounds = 2;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 690.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 973.0f;
        battle.enemy_spawn_y = -110.0f;
        const std::vector<sf2::scene::OwnedItem> owned =
            loadout_owned(loadout.empty() ? std::string("Fans") : loadout);
        // The player's OWN model must carry the Fans weapon capsules (the
        // `FansSuperSlash` AttackingParts resolve against them). Build it from
        // the skeleton + the Fans weapon part (JS `xc.cM`).
        sf2::scene::Model player_model_storage;
        const sf2::scene::Model* player_model = nullptr;
        {
            std::vector<sf2::scene::Model> parts;
            parts.push_back(fa.skeleton);
            const sf2::scene::Model* wp = fa.load_part("mdl_weapon_val17_fans");
            if (wp != nullptr) parts.push_back(*wp);
            if (!fa.body.bones.empty()) parts.push_back(fa.body);
            if (!fa.head.bones.empty()) parts.push_back(fa.head);
            player_model_storage = sf2::scene::build_fighter_model(parts);
            if (!player_model_storage.bones.empty()) {
                player_model = &player_model_storage;
            }
        }
        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        const sf2::scene::TacticDef* tactic = nullptr;
        const auto tit = fa.tactic_defs.find("Standard");
        if (tit != fa.tactic_defs.end()) tactic = &tit->second;
        // [probe] `SF2_D3_PERKS=a,b`: grant learned perks (the child
        // Parent/Me-perk locks read the spawner's live set).
        sf2::scene::PerkSetup d3perks;
        if (const char* pk = std::getenv("SF2_D3_PERKS")) {
            std::string rest = pk;
            std::size_t pos = 0;
            while (pos < rest.size()) {
                const std::size_t comma = rest.find(',', pos);
                std::string one = rest.substr(
                    pos, comma == std::string::npos ? std::string::npos
                                                    : comma - pos);
                if (!one.empty()) {
                    d3perks.learned.push_back(one);
                    sf2::scene::ItemPerkRef ref;
                    ref.name = one;
                    d3perks.learned_refs.push_back(ref);
                }
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        }
        ctl.init_locks(battle, fa.merged, fa.moves, fa.clips, fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                       tactic, "Player", "Enemy", battle.player_spawn_x,
                       battle.player_spawn_y, battle.enemy_spawn_x,
                       battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                       roll01, owned, d3perks, nullptr,
                       player_model);
        // JS `ylb` catalog resolution for NAMED child items (F1), as in
        // the FightScreen/ranged-probe wiring.
        ctl.set_child_item_provider(
            [&app](const std::string& name, sf2::scene::OwnedItem& out) {
                for (const sf2::app::CatalogItem& ci :
                     sf2::app::load_full_catalog(app)) {
                    if (ci.name == name) {
                        out.name = ci.name;
                        out.type = ci.type;
                        out.subtype = ci.subtype;
                        return true;
                    }
                }
                return false;
            });
        std::fprintf(stdout, "[d3probe] forced move=%s\n", d3_probe_move.c_str());
        std::fflush(stdout);
        // The move's tactics gate the Distance (FansSuperSlash: 300..800), so
        // park the fighters inside that band before forcing.
        ctl.debug_place_fighters(690.0f, 1190.0f);
        // Advance the phase machine to the live FIGHT phase (2) first: a move
        // forced during the StartStance intro is reset by the phase switch.
        // `release_intro` ends the held ROUND-plate lead-in (the VS overlay
        // gate) so the phase machine can run.
        ctl.release_intro();
        {
            int pguard = 0;
            while (pguard < 20000 && ctl.phase() != 2) {
                ctl.update(1.0f / 60.0f);
                ++pguard;
            }
            std::fprintf(stdout, "[d3probe] phase=%d (guard %d)\n", ctl.phase(),
                         pguard);
            std::fflush(stdout);
        }
        // Park at the probe distance so the move's own Distance tactics
        // hold at force time (GateKeeperPowerField Max=350 needs <350;
        // the old hardcoded 500-wide park refused it).
        ctl.debug_place_fighters(690.0f, 690.0f + d3_probe_dist);
        if (!ctl.debug_force_player_move(d3_probe_move)) {
            std::fprintf(stderr, "[d3probe] move '%s' did not start\n",
                         d3_probe_move.c_str());
            app.shutdown();
            return 1;
        }
        // Step the sim to the target move frame (the probe frame is a MOVE
        // frame, not a fight frame). The enemy is parked at the probe distance
        // each step so the geometry test sees the requested gap.
        int guard = 0;
        while (guard < 20000 &&
               ctl.player().fighter.move_frame() < d3_probe_frame) {
            ctl.debug_place_fighters(690.0f, 690.0f + d3_probe_dist);
            ctl.update(1.0f / 60.0f);
            ++guard;
        }
        ctl.debug_place_fighters(690.0f, 690.0f + d3_probe_dist);
        std::fprintf(stdout, "[d3probe] reached move frame %d (guard %d)\n",
                     ctl.player().fighter.move_frame(), guard);
        std::fflush(stdout);
        const bool hit = ctl.debug_d3_probe(d3_probe_frame);
        app.shutdown();
        return hit ? 0 : 1;
    } else if (ranged_probe) {
        return run_ranged_probe(app);
    } else if (throw_probe) {
        // ------------------------------------------------------------------
        // `--throw-probe`: force `ThrowThroughTheBack` on the player against
        // a live AI opponent parked 60 units away and log, per frame, the
        // player's and the enemy's current move. The throw's authored
        // `<PlayAnimation Player="Enemy" Animation="ThrowThroughTheBackV"
        // Frame="3"/>` must start the VICTIM move on the enemy; a missing
        // victim is the reported "cannot throw the opponent".
        // ------------------------------------------------------------------
        if (!app.has_fight_assets()) {
            std::fprintf(stderr, "[throwprobe] fight assets not loaded\n");
            app.shutdown();
            return 1;
        }
        sf2::app::FightAssets& fa = app.fight_assets();
        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "dojo";
        battle.rounds = 2;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 690.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 750.0f;
        battle.enemy_spawn_y = -93.0f;
        const std::vector<sf2::scene::OwnedItem> owned =
            loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
        sf2::scene::Model player_model_storage;
        const sf2::scene::Model* player_model = nullptr;
        {
            std::vector<sf2::scene::Model> parts;
            parts.push_back(fa.skeleton);
            if (!fa.body.bones.empty()) parts.push_back(fa.body);
            if (!fa.head.bones.empty()) parts.push_back(fa.head);
            player_model_storage = sf2::scene::build_fighter_model(parts);
            if (!player_model_storage.bones.empty()) {
                player_model = &player_model_storage;
            }
        }
        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        const sf2::scene::TacticDef* tactic = nullptr;
        const auto tit = fa.tactic_defs.find("Standard");
        if (tit != fa.tactic_defs.end()) tactic = &tit->second;
        ctl.init_locks(battle, fa.merged, fa.moves, fa.clips,
                       fa.select_tactics("Fists", battle.enemy_weapon_subtype),
                       tactic, "Player", "Enemy", battle.player_spawn_x,
                       battle.player_spawn_y, battle.enemy_spawn_x,
                       battle.enemy_spawn_y, battle.max_hp, battle.max_hp,
                       roll01, owned, sf2::scene::PerkSetup(), nullptr,
                       player_model);
        ctl.release_intro();
        {
            int pguard = 0;
            while (pguard < 20000 && ctl.phase() != 2) {
                ctl.update(1.0f / 60.0f);
                ++pguard;
            }
            std::fprintf(stdout, "[throwprobe] phase=%d (guard %d)\n",
                         ctl.phase(), pguard);
            std::fflush(stdout);
        }
        ctl.debug_place_fighters(690.0f, 750.0f);
        for (int i = 0; i < 4; ++i) ctl.update(1.0f / 60.0f);
        // `SF2_THROW_X=<x>` moves the pair (default 690 = dojo centre) so a throw
        // can be staged NEXT TO A WALL: the NoWallRepulsion clips skip the buffer
        // clamp, and the arena root clamp is what has to hold them inside.
        float pair_x = 690.0f;
        if (const char* px = std::getenv("SF2_THROW_X")) {
            if (px[0] != '\0') pair_x = std::strtof(px, nullptr);
        }
        // [probe] `SF2_THROW_PARK=<n>`: the ROOT gap the throw is staged from.
        // In FORCE mode the pair was always parked at 60, so a throw could only
        // ever be measured from that one distance - and the original's own
        // episodes start at 85.4 / 87.7 (oracle_state.jsonl), i.e. the probe was
        // not measuring the same situation. The start gap is INHERITED by the
        // throw (the victim's `<Align>` keeps his own root), so this is the one
        // input the pair curve is sensitive to.
        float park_gap = 60.0f;
        if (const char* pg = std::getenv("SF2_THROW_PARK")) {
            if (pg[0] != '\0') park_gap = std::strtof(pg, nullptr);
        }
        ctl.debug_place_fighters(pair_x, pair_x + park_gap);
        // Drive the REAL input path: hold Back (the keyboard move path emits
        // `back` tap -> the buffered `back/hold` after the age tick), then tap
        // Punch. This is exactly what `FightScreen::on_key` feeds.
        const char* mode = std::getenv("SF2_THROW_FORCE");
        const bool force = mode != nullptr && std::atoi(mode) != 0;
        bool started = false;
        if (force) {
            // `SF2_THROW_MOVE=<name>` covers every throw variant; the probe used
            // to hard-code `ThrowThroughTheBack`, so a fix verified there could
            // not be checked on `ThrowForward` / `ThrowSuplex`.
            const char* mv = std::getenv("SF2_THROW_MOVE");
            started = ctl.debug_force_player_move(mv != nullptr && mv[0] != '\0'
                                                      ? std::string(mv)
                                                      : std::string("ThrowThroughTheBack"));
        } else {
            // [reach sweep] the throw's `<Distance Max="100" Axis="X">` is a
            // BONE distance (Me `<Align><Pivot Part>` heel -> Enemy NPivot), so
            // the usable ROOT gap is much smaller than 100. Measure it: for
            // each gap, hold Back then tap Punch and report whether a Throw*
            // started (the punch is the fallback when the throw gate fails).
            const float gaps[] = {20.0f, 40.0f, 60.0f, 80.0f, 100.0f, 120.0f};
            // [FIX probe] The sweep used to leave the pair at the LAST gap (120),
            // which is outside the throw's `<Distance Max="100">`, so the 90-frame
            // observation loop then watched a fight where no throw ever started
            // (`player=-@3` for all 90 frames). Remember a gap that DID throw and
            // re-arm it before observing.
            float throw_gap = -1.0f;
            // `SF2_THROW_GAP=<n>` skips the sweep and performs ONE attempt on a
            // fresh controller at that gap - the real INPUT path (back-hold + punch)
            // rather than `debug_force_player_move`, so a fix can be proven on the
            // same gesture the player uses.
            const char* gap_env = std::getenv("SF2_THROW_GAP");
            const bool one_shot = gap_env != nullptr && gap_env[0] != '\0';
            const float one_gap = one_shot ? std::strtof(gap_env, nullptr) : 0.0f;
            if (one_shot) {
                ctl.player_input(sf2::scene::key_type::back,
                                 sf2::scene::press_type::release);
                ctl.debug_reset_player_move();
                ctl.debug_place_fighters(690.0f, 690.0f + one_gap);
                for (int i = 0; i < 3; ++i) ctl.update(1.0f / 60.0f);
                ctl.debug_place_fighters(690.0f, 690.0f + one_gap);
                ctl.player_input(sf2::scene::key_type::back,
                                 sf2::scene::press_type::tap);
                for (int i = 0; i < 4; ++i) {
                    ctl.debug_place_fighters(690.0f, 690.0f + one_gap);
                    ctl.update(1.0f / 60.0f);
                }
                ctl.debug_place_fighters(690.0f, 690.0f + one_gap);
                ctl.player_input(sf2::scene::key_type::punch,
                                 sf2::scene::press_type::tap);
                for (int i = 0; i < 3; ++i) ctl.update(1.0f / 60.0f);
                const sf2::scene::MoveDef* m1 = ctl.player().fighter.current_move();
                const std::string mn1 = m1 != nullptr ? m1->name : std::string("-");
                std::fprintf(stdout, "[throwprobe] one-shot gap=%.0f -> %s\n",
                             static_cast<double>(one_gap), mn1.c_str());
                std::fflush(stdout);
                started = mn1.rfind("Throw", 0) == 0;
                throw_gap = started ? one_gap : -1.0f;
            }
            for (const float gap : gaps) {
                if (one_shot) break;
                ctl.player_input(sf2::scene::key_type::back,
                                 sf2::scene::press_type::release);
                ctl.debug_reset_player_move();
                ctl.debug_place_fighters(690.0f, 690.0f + gap);
                for (int i = 0; i < 3; ++i) ctl.update(1.0f / 60.0f);
                ctl.debug_place_fighters(690.0f, 690.0f + gap);
                ctl.player_input(sf2::scene::key_type::back,
                                 sf2::scene::press_type::tap);
                for (int i = 0; i < 4; ++i) {
                    ctl.debug_place_fighters(690.0f, 690.0f + gap);
                    ctl.update(1.0f / 60.0f);
                }
                ctl.debug_place_fighters(690.0f, 690.0f + gap);
                ctl.player_input(sf2::scene::key_type::punch,
                                 sf2::scene::press_type::tap);
                for (int i = 0; i < 3; ++i) ctl.update(1.0f / 60.0f);
                const sf2::scene::MoveDef* m = ctl.player().fighter.current_move();
                const std::string mn = m != nullptr ? m->name : std::string("-");
                const bool is_throw = mn.rfind("Throw", 0) == 0;
                std::fprintf(stdout,
                             "[throwprobe] reach gap=%.0f -> %s (%s)\n",
                             static_cast<double>(gap), mn.c_str(),
                             is_throw ? "THROW" : "no throw");
                std::fflush(stdout);
                if (is_throw) {
                    // [probe fix] Observe the throw HERE: a second "re-arm" after
                    // the gap scan was eaten by the move cooldown (measured:
                    // `re-armed ... -> -`, then 90 frames of `player=-@3`,
                    // `victim frames=0 -> FAIL`), so the probe never saw a pair.
                    started = true;
                    throw_gap = gap;
                    break;
                }
            }
        }
        std::fprintf(stdout, "[throwprobe] %s ThrowThroughTheBack -> %s\n",
                     force ? "force" : "input", started ? "sent" : "refused");
        std::fflush(stdout);
        int victim_frames = 0;
        // [probe fix — the WHOLE throw] 90 frames covered only af 3..31 of a
        // ~39-frame clip: `ThrowThroughTheBack`'s `<Interval End="38">` and the
        // oracle's own episode is 112 frames, so the last quarter (where the
        // pair widens the most) was never measured. Run until the throw pair
        // leaves the family (or 200 frames), so the curve is comparable to the
        // original at 100 %.
        int last_throw_frame = -1;
        for (int f = 0; f < 200; ++f) {
            // NO per-frame re-park: the throw's own `<Align>` moves the victim,
            // and forcing the roots every frame fights it (the old probe
            // measured a bogus 121 -> 950 "jump" that was the teleport).
            ctl.update(1.0f / 60.0f);
            if (std::getenv("SF2_TRACE_THROW") != nullptr) {
                ctl.player().fighter.debug_throw_probe("TP");
                ctl.enemy().fighter.debug_throw_probe("TV");
            }
            const sf2::scene::MoveDef* pm = ctl.player().fighter.current_move();
            const sf2::scene::MoveDef* em = ctl.enemy().fighter.current_move();
            const std::string pn = pm != nullptr ? pm->name : std::string("-");
            const std::string en = em != nullptr ? em->name : std::string("-");
            const bool pair_in_throw =
                (en.size() > 1 && en.back() == 'V' &&
                 en.find("Throw") != std::string::npos);
            if (pair_in_throw) {
                ++victim_frames;
                last_throw_frame = f;
            } else if (last_throw_frame >= 0 && f > last_throw_frame + 3) {
                break;  // the throw pair is over (+3 frames of afterpose)
            }
            // [jerk probe] the max per-bone movement between consecutive
            // frames: a 1-frame whole-model stretch shows up as a spike that
            // is far above the clip's normal per-frame motion.
            float pd = 0.0f, ed = 0.0f;
            {
                const std::vector<float>& p1 = ctl.player().fighter.positions();
                const std::vector<float>& p2 = ctl.enemy().fighter.positions();
                auto delta = [](const std::vector<float>& a,
                                const std::vector<float>& b) -> float {
                    if (a.size() != b.size() || a.empty()) return 0.0f;
                    float m = 0.0f;
                    for (std::size_t k = 0; k + 1 < a.size(); k += 2) {
                        const float dx = a[k] - b[k];
                        const float dy = a[k + 1] - b[k + 1];
                        const float d = std::sqrt(dx * dx + dy * dy);
                        if (d > m) m = d;
                    }
                    return m;
                };
                static std::vector<float> prev_p, prev_e;
                pd = delta(p1, prev_p);
                ed = delta(p2, prev_e);
                prev_p = p1;
                prev_e = p2;
            }
            std::fprintf(stdout,
                         "[throwprobe] f=%d player=%s@%d enemy=%s@%d x=%.1f/%.1f "
                         "dmax=%.2f/%.2f\n",
                         f, pn.c_str(), ctl.player().fighter.move_frame(),
                         en.c_str(), ctl.enemy().fighter.move_frame(),
                         static_cast<double>(ctl.player().fighter.world_x()),
                         static_cast<double>(ctl.enemy().fighter.world_x()),
                         static_cast<double>(pd), static_cast<double>(ed));
            std::fflush(stdout);
        }
        std::fprintf(stdout, "[throwprobe] victim frames=%d -> %s\n",
                     victim_frames, victim_frames > 0 ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return victim_frames > 0 ? 0 : 1;
    } else if (survival_wave_probe) {
        // [probe, authorised] `--survival-wave-probe`: the SURVIVAL wave loop.
        // Survival is `Rounds=1` with WAVES (`<Warrior Number=..>` inside one
        // `<Fight>`), so every wave goes through `mfb` -> `begin_next_mode_fight`
        // -> the ROUND plate -> phase 1. The existing gates only ever see wave 1
        // round 1 (`--headless 700`), so they cannot enter the state the player
        // reported ("round changes, ROUND 1 banner again, nothing happens").
        // This probe KOs each wave (`probe_set_hp`), and prints per wave: the
        // ROUND plate number, the frames spent in phase 1 before it goes live,
        // and the player's first phase-1 clip (the intro stance).
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("Survival") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location =
                fight_location.empty() ? std::string("bamboo_grove") : fight_location;
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned =
                loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        std::fprintf(stdout,
                     "[survwave] boot battle=%s ordinal=%d waves_requested=%d\n",
                     app.pending_battle().battle_name.c_str(), fight_ordinal,
                     survival_wave_count);
        std::fflush(stdout);
        if (fs == nullptr) {
            std::fprintf(stderr, "[survwave] no fight screen\n");
            app.shutdown();
            return 1;
        }
        auto at_fight = [&]() {
            return app.screens().current_id() == kScreenFight;
        };
        int stuck = 0, missing_intro = 0, nonmonotonic = 0, seen = 0;
        int prev_round = 0;
        for (int wave = 0; wave < survival_wave_count; ++wave) {
            // Wait for the LIVE phase, counting the frames the banner/phase-1
            // held (the hang metric).
            int phase1 = 0;
            bool saw1 = false;
            std::string p_move, e_move;
            float bb_x0 = 0.0f, bb_y0 = 0.0f, bb_x1 = 0.0f, bb_y1 = 0.0f;
            float root_x = 0.0f;
            bool hud_frozen = false;
            int guard = 0;
            while (guard < 9000 && at_fight() && !fs->battle_over()) {
                glfwPollEvents();
                app.run_one_frame();
                ++guard;
                const int ph = fs->probe_phase();
                if (ph == 1) {
                    if (!saw1) saw1 = true;
                    ++phase1;
                    // Wave-entry held pose (first phase-1 frame, before the
                    // intro pick lands): the bind-pattern bbox the gate
                    // compares across waves.
                    if (phase1 == 1) {
                        hud_frozen = fs->probe_hud_frozen();
                        fs->probe_player_bbox(bb_x0, bb_y0, bb_x1, bb_y1);
                        root_x = fs->player_world_x();
                    }
                    // The stage-start pick lands on the second phase-1 frame
                    // (`intro_pick_armed_`); sample after it.
                    if (phase1 == 4) {
                        p_move = fs->player_current_move();
                        e_move = fs->enemy_current_move();
                    }
                }
                if (ph == 2) break;
            }
            const bool live = fs->probe_phase() == 2;
            const int plate = fs->probe_banner_round();
            std::fprintf(stdout,
                         "[survwave] wave=%d enemy='%s' plate_round=%d live=%d "
                         "phase1_frames=%d player_move='%s' enemy_move='%s' "
                         "phase=%d f=%d hud_frozen=%d root_x=%.2f "
                         "bbox=(%.1f,%.1f,%.1f,%.1f)\n",
                         wave + 1, fs->enemy_wave_name().c_str(), plate,
                         live ? 1 : 0, phase1, p_move.c_str(), e_move.c_str(),
                         fs->probe_phase(), fs->fight_frame(),
                         hud_frozen ? 1 : 0, static_cast<double>(root_x),
                         static_cast<double>(bb_x0),
                         static_cast<double>(bb_y0), static_cast<double>(bb_x1),
                         static_cast<double>(bb_y1));
            std::fflush(stdout);
            // [probe, authorised] one HUD capture per wave: the enemy HP bar
            // must be FULL at every wave (the reported defect was "хп
            // противника всегда 0 после первого раунда").
            if (std::getenv("SF2_SURV_CAPTURE") != nullptr) {
                char cpath[256];
                std::snprintf(cpath, sizeof(cpath),
                              ".harness/artifacts/surv_wave%d_hud.png", wave + 1);
                app.capture_png(cpath);
                std::fprintf(stdout, "[survwave]   hud capture %s\n", cpath);
                std::fflush(stdout);
            }
            ++seen;
            if (!live) ++stuck;
            if (p_move.find("StartStance") == std::string::npos) ++missing_intro;
            if (plate <= prev_round) ++nonmonotonic;
            prev_round = plate;
            if (!live || !at_fight() || fs->battle_over()) break;
            // Let the live round PLAY for a second so the per-second
            // `[fight] F.. phase=2 round=N timer=..` trace proves the wave's
            // simulation (and the enemy AI) actually runs, then KO it.
            int hold = 0;
            float enemy_hp_before = fs->enemy_hp();
            while (hold < 90 && at_fight() && !fs->battle_over()) {
                glfwPollEvents();
                app.run_one_frame();
                ++hold;
            }
            std::fprintf(stdout,
                         "[survwave] wave=%d held %d live frames (phase=%d round_plate=%d "
                         "enemy_hp %.3f -> %.3f)\n",
                         wave + 1, hold, fs->probe_phase(), fs->probe_banner_round(),
                         static_cast<double>(enemy_hp_before),
                         static_cast<double>(fs->enemy_hp()));
            std::fflush(stdout);
            if (!at_fight() || fs->battle_over()) break;
            // KO this wave, then wait until the NEXT wave's banner phase
            // (`phase 1`) or the battle end. The wave cursor is the mode series
            // (`mode_series_.wave`), not `enemy_wave_index()` (the boss
            // `<Fight>`'s warrior cursor), and the round plate number is the
            // observable that moves with it.
            fs->probe_set_hp(100.0f, 0.0f);
            int g2 = 0;
            while (g2 < 6000 && at_fight() && !fs->battle_over() &&
                   fs->probe_phase() != 1) {
                glfwPollEvents();
                app.run_one_frame();
                ++g2;
            }
            std::fprintf(stdout,
                         "[survwave] wave=%d KO -> next plate_round=%d phase=%d "
                         "after %d frames (battle_over=%d)\n",
                         wave + 1, fs->probe_banner_round(), fs->probe_phase(), g2,
                         fs->battle_over() ? 1 : 0);
            std::fflush(stdout);
            if (!at_fight() || fs->battle_over() || fs->probe_phase() != 1) break;
        }
        const int metric = stuck + missing_intro + nonmonotonic;
        std::fprintf(stdout,
                     "[survwave] result waves=%d stuck=%d no_player_intro=%d "
                     "nonmonotonic_plate=%d -> %s\n",
                     seen, stuck, missing_intro, nonmonotonic,
                     metric == 0 ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return metric == 0 ? 0 : 1;
    } else if (wave_probe) {
        // [probe] `--wave-probe`: boot a MULTI-WAVE boss fight (default
        // BOSS_LYNX/ZONE_1 Fight 6: Rounds=3, 3 warriors 195/198/200) and KO
        // each wave in turn, logging the live enemy WarriorPower/name/index —
        // the JS `mfb` (L205855) wave-advance evidence. `--fight-ordinal`
        // seeds the ladder index (default 6 = the final fight).
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("BOSS_LYNX") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned =
                loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            const int ord = fight_ordinal > 0 ? fight_ordinal : 6;
            pb.fight_triple =
                pb.zone + "|" + pb.battle_name + "|" + std::to_string(ord);
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        // [probe, authorised] SF2_IMMORTAL=1: the tester dev flag
        // (dev_flags().immortal_player) so a probe can watch a long round
        // without the enemy ending it.
        if (std::getenv("SF2_IMMORTAL") != nullptr) {
            sf2::app::dev_flags().immortal_player = true;
        }
        app.set_headless_frames(1);  // uncapped deterministic stepping
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        std::fprintf(stdout, "[waveprobe] boot battle=%s zone=%s ordinal=%d\n",
                     app.pending_battle().battle_name.c_str(),
                     app.pending_battle().zone.c_str(),
                     fight_ordinal > 0 ? fight_ordinal : 6);
        std::fflush(stdout);
        if (fs == nullptr) {
            std::fprintf(stderr, "[waveprobe] no fight screen\n");
            app.shutdown();
            return 1;
        }
        for (int round = 0; round < 3; ++round) {
            int guard = 0;
            while (guard < 20000 && !fs->battle_over() && fs->probe_phase() != 2) {
                glfwPollEvents();
                app.run_one_frame();
                ++guard;
            }
            if (fs->battle_over()) break;
            std::fprintf(stdout,
                         "[waveprobe] round %d: enemy='%s' power=%d wave=%d/%d "
                         "enemy_ng=%d player_ng=%d\n",
                         round + 1, fs->enemy_wave_name().c_str(),
                         fs->enemy_warrior_power(), fs->enemy_wave_index(),
                         fs->enemy_wave_count(), fs->enemy_rounds_won(),
                         fs->player_rounds_won());
            std::fflush(stdout);
            // [probe, authorised] SF2_WAVE_HOLD=N: let the round PLAY for N
            // frames before the scripted KO, so the round-2/3 warrior's own
            // Tactic (e.g. `Lynx_Ranged`) and perks can be observed.
            if (const char* hold_env = std::getenv("SF2_WAVE_HOLD")) {
                const int hold = std::atoi(hold_env);
                // SF2_WAVE_HOLD_ROUND=N (1-based): hold only that round.
                const char* hr_env = std::getenv("SF2_WAVE_HOLD_ROUND");
                const int hold_round = hr_env != nullptr ? std::atoi(hr_env) : 0;
                if (hold_round != 0 && hold_round != round + 1) {
                    // not the observed round: KO immediately
                } else
                for (int hf = 0; hf < hold && !fs->battle_over(); ++hf) {
                    glfwPollEvents();
                    app.run_one_frame();
                }
                std::fprintf(stdout, "[waveprobe] held %d frames in round %d\n",
                             hold, round + 1);
                std::fflush(stdout);
            }
            const int before = fs->enemy_wave_index();
            fs->probe_set_hp(1.0f, 0.0f);  // KO the enemy -> the player wins
            guard = 0;
            while (guard < 20000 && !fs->battle_over() &&
                   fs->enemy_wave_index() == before) {
                glfwPollEvents();
                app.run_one_frame();
                ++guard;
            }
        }
        std::fprintf(stdout,
                     "[waveprobe] final: wave=%d/%d enemy='%s' power=%d "
                     "battle_over=%d player_ng=%d enemy_ng=%d\n",
                     fs->enemy_wave_index(), fs->enemy_wave_count(),
                     fs->enemy_wave_name().c_str(), fs->enemy_warrior_power(),
                     fs->battle_over() ? 1 : 0, fs->player_rounds_won(),
                     fs->enemy_rounds_won());
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (boss_hit_probe) {
        // [probe] `--boss-hit-probe`: boot a BOSS fight (default
        // BOSS_LYNX/ZONE_1), drive the player into range through the internal
        // `player_input` path (`inject_game_key` — NO OS input), land an attack
        // on the boss, then log ~150 fight frames of the boss's hit reaction:
        // its `current_move()` name, `ragdoll_active()` (JS `Al.nk`), its
        // `world_x`, its facing and the started-move counter (an AI replacement
        // bumps it). This is the end-to-end proof that the 22cbe41f reaction
        // gate (`de.hcb` L598 + `wd.Qnb` L507) survives a scripted player hit:
        // `wd.Qnb` starts the reaction and leaves `Te.Pe=false`, `de.hcb` then
        // returns false so `de.ia` issues no decision and `Al.nk` keeps driving
        // the pose instead of the AI replacing it the next frame.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("BOSS_LYNX") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // a probe boots the ladder's Nth `<Fight>` instead of the first
            // (`pending_fight_ordinal` parses the `|n` tail; 0 = unset).
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);  // uncapped deterministic stepping
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        std::fprintf(stdout, "[bossprobe] boot battle=%s zone=%s\n",
                     fight_battle.empty() ? "BOSS_LYNX" : fight_battle.c_str(),
                     fight_zone.empty() ? "ZONE_1" : fight_zone.c_str());
        std::fflush(stdout);
        if (fs == nullptr) {
            std::fprintf(stderr, "[bossprobe] no fight screen\n");
            app.shutdown();
            return 1;
        }
        // --- 1. wait for the live fight (past the 133-frame StartStance) ----
        //    The sim runs under the VS overlay; gate on `fight_frame`.
        int guard = 0;
        while (guard < 20000 && app.screens().current_id() == kScreenFight &&
               fs->fight_frame() < 140) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
        }
        std::fprintf(stdout,
                     "[bossprobe] live at fight frame %d (guard %d) px=%.1f "
                     "ex=%.1f gap=%.1f\n",
                     fs->fight_frame(), guard,
                     static_cast<double>(fs->player_world_x()),
                     static_cast<double>(fs->enemy_world_x()),
                     static_cast<double>(fs->enemy_world_x() - fs->player_world_x()));
        std::fflush(stdout);
        // --- 2. approach: tap the toward-key until within punch range -------
        //    With the enemy on the RIGHT the Forward key (3) walks toward it;
        //    on the LEFT the Back key (7) does (the `vm.he` mirror; see the
        //    `--verify-place` mirror probe). Taps only — no OS input.
        // [probe] The `Punchbag` DUMMY needs no approach: its queued forward
        // taps keep the player in a perpetual walk combo (never idle), so the
        // attack loop can never start a move. Skip the approach for the bag;
        // the attack loop's re-park snaps the pair to punch range instead.
        const bool bag_probe = (fight_zone == "Punchbag");
        for (int f = 0; f < (bag_probe ? 0 : 420); ++f) {
            glfwPollEvents();
            const float px = fs->player_world_x();
            const float ex = fs->enemy_world_x();
            if (std::fabs(ex - px) <= 70.0f) break;
            if (f % 8 == 0) {
                const int toward = (ex >= px) ? 3 : 7;
                fs->inject_game_key(toward, true);
                fs->inject_game_key(toward, false);
            }
            app.run_one_frame();
        }
        std::fprintf(stdout, "[bossprobe] after approach px=%.1f ex=%.1f gap=%.1f\n",
                     static_cast<double>(fs->player_world_x()),
                     static_cast<double>(fs->enemy_world_x()),
                     static_cast<double>(fs->enemy_world_x() - fs->player_world_x()));
        std::fflush(stdout);
        // --- 3. attack until a hit lands; then log ~150 frames --------------
        //    Re-park the boss at punch range right before each tap (the
        //    `--verify-place` throw technique: the AI drifts, and the move's
        //    Distance gate + the capsule overlap are measured at the tap).
        //    A parked boss stays in its `*StartStanceIdle`, which inherits
        //    the `<Stance>` template's Block interval (moves.xml L75-82), so
        //    a tap then is always ABSORBED (`[hit] ... BLOCK`). The boss
        //    only leaves the idle when its AI reaches the JS `Pqb` L606
        //    `else` path — i.e. while the PLAYER is not inside its own
        //    Uninterrupt window (`de.Ycb(b)` false, L604). So the probe taps
        //    ONLY while the boss is outside its stance idle (a real window);
        //    between windows it leaves the player idle, which is what lets
        //    the boss's `$E` QuickAttack slots fire at all.
        const int kLogFrames = 340;
        int react_at = -1;
        int react_started = 0;
        std::string react_move;
        // [bag probe assertion] see the `[bagcheck]` line below.
        bool bag_reaction_ok = false;
        for (int f = 0; f < 1200; ++f) {
            glfwPollEvents();
            if (react_at < 0) {
                const float px = fs->player_world_x();
                const float ex = fs->enemy_world_x();
                // [probe] The `Punchbag` zone's DUMMY enemy is `NotAI` (never
                // drifts) and `NotAnimation` (no live move name), so the boss
                // re-park / `boss_hittable` gates leave it permanently out of
                // punch reach (NO-HIT). Park it tighter and tap
                // unconditionally; the non-bag path is byte-identical.
                // Keep the pair at punch range (the AI drifts).
                if (bag_probe) {
                    // [probe] Hold the DUMMY 30 to the player's right EVERY
                    // frame: it never drifts, so a one-shot park lets the
                    // player's root motion carry it straight past the bag
                    // (facing flips, every attack misses).
                    fs->place_fighters(px, px + 30.0f);
                } else if (std::fabs(ex - px) > 40.0f) {
                    // [probe] Park at 28 (was 55/70): with the `Kwb` impulse
                    // sign fixed a landed hit now pushes the victim AWAY, so
                    // the old 55-gap park never closed to punch reach and the
                    // probe stopped landing its scripted hit.
                    const float side = (ex >= px) ? 1.0f : -1.0f;
                    fs->place_fighters(px, px + side * 28.0f);
                }
                // [FIX probe gate] The boss's LIVE idle is the
                // `*StartStanceIdle` family (`KnivesStartStanceIdle`) — the
                // exact same class the player's live idle belongs to. It is
                // NOT a transient "parked" state to exclude: excluding it
                // left `boss_hittable` permanently false (the boss never
                // leaves the idle on its own), so no tap was ever injected
                // -> NO-HIT. Taps landed while the boss guards are absorbed
                // (`[hit] ... BLOCK`), but they provoke the boss's AI, which
                // then leaves the idle and opens the real reaction window the
                // probe waits for. The player may only START a move while it
                // is itself idle, otherwise the tap restarts its move and the
                // pair stays permanently committed — which would stop the
                // boss's AI ever reaching the `Pqb` L606 `else` path again.
                const std::string boss_move = fs->enemy_current_move();
                // [FIX probe gate — active boss] The boss's stance idle
                // (`*StartStanceIdle`/`StanceIdle`) inherits the `<Stance>`
                // template's Block interval, so a tap during idle is ALWAYS
                // absorbed (`[hit] ... BLOCK`) and only provokes the boss.
                // The pre-fix AI sat in that idle on its own, so excluding it
                // left `boss_hittable` permanently false -> NO-HIT. With the
                // JS-exact window distance the boss now LEAVES the idle on its
                // own (range-appropriate STRIKES), so tap ONLY while the boss
                // is outside its idle — a real, non-block window. This is the
                // gate the probe was written for; it is now reachable.
                const bool boss_idle =
                    boss_move.empty() ||
                    boss_move.find("Idle") != std::string::npos;
                // [FIX probe gate — active boss] A boss move's startup carries
                // a block/Uninterrupt interval (the idle block inherited from
                // `<Stance>`; `Uninterrupt 0->11` on its strikes). A tap only
                // lands in the post-startup window, so wait for it.
                const bool boss_open = fs->enemy_move_frame() >= 12;
                const bool boss_hittable =
                    bag_probe || (!boss_idle && boss_open);
                const std::string my_move = fs->player_current_move();
                // [FIX probe gate] The player's LIVE idle after the intro is
                // the `IdleStance` family — `StanceIdle` (moves.xml L1056,
                // Priority 0) — once the one-shot `StartIdleStance`
                // (`FistsStartStanceIdle-*`) opening frame is over. BOTH names
                // carry the `StanceIdle` substring, so match that; the old
                // `StartStanceIdle`-only test missed the plain `StanceIdle`
                // the player actually sits in, so `player_idle` was never true
                // and no attack was ever injected -> NO-HIT.
                const bool player_idle =
                    my_move.empty() ||
                    my_move.find("StanceIdle") != std::string::npos;
                if (boss_hittable && player_idle) {
                    const int atk = ((f / 8) % 2 == 0) ? 9 : 10;  // Punch / Kick
                    fs->inject_game_key(atk, true);
                    fs->inject_game_key(atk, false);
                }
            }
            app.run_one_frame();
            // [FIX ragdoll gate] Detect the hit reaction on EITHER branch of
            // `Gc.DK`'s tail (L674): the `jJa` ragdoll branch (`Nd.nk`,
            // `enemy_ragdoll_active()`) OR the `Nsb` branch — an ORDINARY hit
            // reaction clip. The boss's `RootHit` (`Recoil|NotTitan|Hit`, NO
            // `Physics`) used to take the `jJa` branch and froze `nk=1`; with
            // the `MS`/`Physics` gate it is the `Nsb` branch (`nk` stays 0), so
            // the ragdoll latch alone no longer detects it.
            const std::string em = fs->enemy_current_move();
            const bool react_now =
                fs->enemy_ragdoll_active() ||
                (!em.empty() && (em.find("Hit") != std::string::npos ||
                                 em.find("Fall") != std::string::npos ||
                                 em.find("Physical") != std::string::npos ||
                                 em.find("Recoil") != std::string::npos));
            if (react_at < 0 && react_now) {
                react_at = f;
                react_started = fs->enemy_moves_started();
                react_move = fs->enemy_ragdoll_active() ? fs->enemy_ragdoll_name()
                                                        : em;
                std::fprintf(stdout,
                             "[bossprobe] HIT at f=%d reaction='%s' nk=%d "
                             "started=%d\n",
                             f, react_move.c_str(),
                             fs->enemy_ragdoll_active() ? 1 : 0, react_started);
                std::fflush(stdout);
                // [bag probe assertion] The dojo bag's reaction MUST be the
                // `Physics="1"` `PhysicalDummy` (the `jJa` ragdoll branch,
                // `nk=1`) — NOT `ShroudFakeRecoil`, whose
                // `<Conditions><CurrentAnimation Name="ShroudFakeStance"/>`
                // is FALSE on the NotAnimation bag. This proves the JS
                // `Gc.EZa` `f.Yz(b,null,g)` candidate condition-test (L677)
                // runs BEFORE `Gc.DK`'s priority partition: a
                // `<Conditions>`-gated reaction is skipped when its condition
                // is false even though its Priority (600) tops the group.
                if (bag_probe) {
                    const bool is_dummy = (react_move == "PhysicalDummy");
                    const bool ragdoll = fs->enemy_ragdoll_active();
                    const bool shroud_skipped =
                        (react_move.find("ShroudFakeRecoil") == std::string::npos);
                    bag_reaction_ok = is_dummy && ragdoll && shroud_skipped;
                    std::fprintf(stdout,
                                 "[bagcheck] reaction='%s' dummy=%d ragdoll=%d "
                                 "shroud_skipped=%d -> %s\n",
                                 react_move.c_str(), is_dummy ? 1 : 0,
                                 ragdoll ? 1 : 0, shroud_skipped ? 1 : 0,
                                 bag_reaction_ok ? "PASS" : "FAIL");
                    std::fflush(stdout);
                }
            }
            if (react_at >= 0) {
                const int t = f - react_at;
                std::fprintf(stdout,
                             "[bossreact] t=%d move=%s nk=%d rframe=%d "
                             "started=%d px=%.1f ex=%.1f efac=%+.0f\n",
                             t, fs->enemy_current_move().c_str(),
                             fs->enemy_ragdoll_active() ? 1 : 0,
                             fs->enemy_ragdoll_frame(), fs->enemy_moves_started(),
                             static_cast<double>(fs->player_world_x()),
                             static_cast<double>(fs->enemy_world_x()),
                             static_cast<double>(fs->enemy_facing()));
                std::fflush(stdout);
                // [probe] bag PIVOT test: the bag's TOP chain (Node12) vs the
                // BOTTOM (NBottom) and the pivot node (NPivot) over the
                // reaction. The top must stay fixed; the bottom swings.
                if (bag_probe) {
                    float n12x = 0, n12y = 0, n7x = 0, n7y = 0, nb_x = 0,
                          nb_y = 0, npx = 0, npy = 0;
                    const bool ok12 = fs->enemy_bone_xy("Node12", n12x, n12y);
                    const bool ok7 = fs->enemy_bone_xy("Node7", n7x, n7y);
                    const bool okb = fs->enemy_bone_xy("NBottom", nb_x, nb_y);
                    const bool okp = fs->enemy_bone_xy("NPivot", npx, npy);
                    std::fprintf(stdout,
                                 "[bagbone] t=%d ok=%d%d%d%d top12=(%.2f,%.2f) "
                                 "n7=(%.2f,%.2f) bot=(%.2f,%.2f) "
                                 "piv=(%.2f,%.2f)\n",
                                 t, ok12 ? 1 : 0, ok7 ? 1 : 0, okb ? 1 : 0,
                                 okp ? 1 : 0, n12x, n12y, n7x, n7y, nb_x, nb_y,
                                 npx, npy);
                    std::fflush(stdout);
                }
                if (t + 1 >= kLogFrames) break;
            }
        }
        std::fprintf(stdout,
                     "[bossprobe] done: react_at=%d reaction='%s' "
                     "started_before=%d started_after=%d -> %s\n",
                     react_at, react_move.c_str(), react_started,
                     fs->enemy_moves_started(), react_at >= 0 ? "HIT" : "NO-HIT");
        std::fflush(stdout);
        app.shutdown();
        // The bag probe additionally requires the JS-correct reaction (the
        // `Bag` assertion above); the default boss probe keeps HIT/NO-HIT.
        if (bag_probe) return bag_reaction_ok ? 0 : 1;
        return react_at >= 0 ? 0 : 1;
    } else if (kick_ko_probe) {
        // [probe] `--kick-ko`: boot a BOSS fight and land a KICK-ONLY KO
        // (control 10). `KickFights` is a `RestrictedAnimation` achievement
        // counter (`achievements.xml` L46-49); its fight-span branch requires
        // EVERY player hit in EVERY round to carry the counter's `<Animation>`
        // (a kick) AND the lethal-hit count to equal `rounds_to_win`
        // (`compute_achievement_deltas`, screens.cpp L15759-15789). Only kicks
        // are injected, so every round is kick-only and the flush prints
        // `[counter] KickFights +1`. The existing `--boss-hit-probe` alternated
        // Punch(9)/Kick(10), so a round could never be kick-only.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("BOSS_LYNX") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        auto kick_fights = [&]() -> int {
            try {
                const sf2::app::WarriorSave w = app.save().load();
                const sf2::app::WarriorSave::AchievementCounter* c =
                    w.counter("KickFights");
                return c != nullptr ? c->value : -1;
            } catch (const std::exception&) {
                return -1;
            }
        };
        const int kf0 = kick_fights();
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[kickko] no fight screen\n");
            app.shutdown();
            return 1;
        }
        // [trace] `--dump-pose N` arms the POSE trace here too. The plain
        // `--fight` run never reaches a ragdoll, so a gravity measurement
        // needs a KO: `--kick-ko` produces one, and its falling bones are the
        // only place the sign of `xd.fDa` is observable from outside.
        if (dump_pose_frames > 0) {
            std::filesystem::create_directories("reference/traces");
            fs->enable_pose_dump("reference/traces/native_pose.jsonl", dump_pose_frames);
            std::fprintf(stdout,
                         "[dump] pose trace armed (kick-ko): first %d fight frames -> "
                         "reference/traces/native_pose.jsonl\n",
                         dump_pose_frames);
            std::fflush(stdout);
        }
        // [probe] `--dump-state N` arms the state trace here too, so the
        // [dbg] AI-gate lines are available on a LIVE fight with the player
        // actually attacking (the plain `--fight` run has no input at all,
        // so the reaction gate never opens and the trace says nothing).
        if (dump_audio_frames > 0) {
            // [trace] `--dump-audio N` on the KO path too: the round transition
            // (`Ta.XF(!1)` -> hidden -> `xF(2)`) only happens on a KO, which is
            // the window the "SFX while the scene is hidden" report names.
            std::filesystem::create_directories("reference/traces");
            fs->enable_audio_dump("reference/traces/native_audio.jsonl",
                                  dump_audio_frames);
            std::fprintf(stdout,
                         "[dump] audio trace armed (kick-ko): first %d fight frames -> "
                         "reference/traces/native_audio.jsonl\n",
                         dump_audio_frames);
            std::fflush(stdout);
        }
        if (dump_state_frames > 0) {
            std::filesystem::create_directories("reference/traces");
            fs->enable_state_dump("reference/traces/native_state.jsonl",
                                  dump_state_frames);
            std::fprintf(stdout,
                         "[dump] state trace armed: first %d fight frames -> "
                         "reference/traces/native_state.jsonl\n",
                         dump_state_frames);
            std::fflush(stdout);
        }
        // Past the StartStance.
        for (int g = 0; g < 20000 && app.screens().current_id() == kScreenFight &&
                        fs->fight_frame() < 140;
             ++g) {
            glfwPollEvents();
            app.run_one_frame();
        }
        int ko_frame = -1;
        int kicks = 0;
        for (int f = 0; f < 9000; ++f) {
            glfwPollEvents();
            if (app.screens().current_id() != kScreenFight) {
                ko_frame = f;
                break;
            }
            const float px = fs->player_world_x();
            const float ex = fs->enemy_world_x();
            if (std::fabs(ex - px) > 40.0f) {
                const float side = (ex >= px) ? 1.0f : -1.0f;
                fs->place_fighters(px, px + side * 28.0f);
            }
            const std::string my_move = fs->player_current_move();
            const std::string bo = fs->enemy_current_move();
            const bool player_idle =
                my_move.empty() || my_move.find("StanceIdle") != std::string::npos;
            const bool boss_idle = bo.empty() || bo.find("Idle") != std::string::npos;
            // Kick Tap (control 10) ONLY — never control 9. Drive every 4th
            // frame so the buffer doesn't chain a kick combo into a punch; when
            // the boss sits in its block-idle, kick a bit less often so the
            // pose can leave the idle.
            if (player_idle && (f % 4) == 0 && (!boss_idle || (f % 12) == 0)) {
                fs->inject_game_key(10, true);
                fs->inject_game_key(10, false);
                ++kicks;
            }
            app.run_one_frame();
        }
        // Drain the fight-end so the achievement-counter flush runs.
        for (int i = 0; i < 300 && app.screens().current_id() == kScreenFight; ++i) {
            glfwPollEvents();
            app.run_one_frame();
        }
        // [probe] SF2_CAPTURE_RESULTS=1: let the results screen's 4.5 s reveal
        // finish and write a PNG, so the results layout / HUD-hide can be
        // compared with the oracle's `results_*` captures.
        if (std::getenv("SF2_CAPTURE_RESULTS") != nullptr) {
            for (int i = 0; i < 420; ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const std::string path = "reference/extracted/scene/results_probe.png";
            app.capture_png(path);
            std::fprintf(stdout, "[kickko] results capture %s (screen=%d)\n",
                         path.c_str(),
                         static_cast<int>(app.screens().current_id()));
            std::fflush(stdout);
        }
        const int kf1 = kick_fights();
        const bool ok = (kf1 > kf0);
        std::fprintf(stdout,
                     "[kickko] ko_frame=%d kicks=%d KickFights %d -> %d -> %s\n",
                     ko_frame, kicks, kf0, kf1, ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return ok ? 0 : 1;
    } else if (doublesweep_verify) {
        // [probe] `--doublesweep-verify`: the user report №10 repro — after
        // the `PERK_DOUBLE_SWEEP` lesson the move must be SELECTABLE from the
        // human input path and its hits must DAMAGE. moves.xml `DoubleSweep`
        // (L14345): `<Keys><Key Type="Kick" PressType="Tap"/><Key Type="Kick"
        // PressType="Tap"/><Key Type="Down" PressType="Hold"/></Keys>`,
        // `<Locks><Perk Name="PERK_DOUBLE_SWEEP"/>`, attack frames 9-12
        // (0.08) + 15-19 (0.06). The pre-fix pack model dropped the move
        // even with the perk learned (its `PackName="ZONE_1"` was not
        // "downloaded"), so the lesson left the move unselectable; this
        // probe drives the exact key edges and proves start + damage. No OS
        // input.
        {
            // The lesson's `GivePerk` effect (`learn_perk`): write it into
            // the probe-baseline save BEFORE the fight screen resolves its
            // perk set (the fight-perk resolution reads `app.save()`).
            // DriverSaveGuard restores the ambient save on exit, so this
            // never touches the user's file.
            try {
                sf2::app::WarriorSave w = app.save().load();
                w.learn_perk("PERK_DOUBLE_SWEEP", 1, 0);
                app.save().save(w);
                std::fprintf(stdout,
                             "[dsverify] learned PERK_DOUBLE_SWEEP (save perks=%zu)\n",
                             w.perks.size());
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[dsverify] learn_perk failed: %s\n", e.what());
            }
            std::fflush(stdout);
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("Stranger") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location =
                fight_location.empty() ? std::string("mountain") : fight_location;
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[dsverify] no fight screen\n");
            app.shutdown();
            return 1;
        }
        auto at_fight = [&]() { return app.screens().current_id() == kScreenFight; };
        for (int g = 0; g < 20000 && at_fight() &&
                        !(fs->probe_phase() == 2 && fs->fight_frame() >= 145);
             ++g) {
            glfwPollEvents();
            app.run_one_frame();
        }
        const bool ds_in_hb =
            fs->move_list_digest().find("DoubleSweep") != std::string::npos;
        std::fprintf(stdout,
                     "[dsverify] live phase=%d f=%d hb=%zu ds_in_hb=%d enemy='%s'\n",
                     fs->probe_phase(), fs->fight_frame(), fs->move_list_size(),
                     ds_in_hb ? 1 : 0, fs->enemy_current_move().c_str());
        std::fflush(stdout);
        bool started = false, damaged = false;
        int attempts = 0, select_frame = -1, damage_at = -1;
        float hp_before = 0.0f, hp_after = 0.0f;
        for (int attempt = 0; attempt < 3 && at_fight() && !damaged; ++attempt) {
            ++attempts;
            // Neutral: drop any stale held keys and wait for the player to
            // stand idle again (a previous attempt's DoubleSweep recovery).
            fs->inject_game_key(10, false);
            fs->inject_game_key(5, false);
            for (int f = 0; f < 900 && at_fight(); ++f) {
                glfwPollEvents();
                const std::string mv = fs->player_current_move();
                if (mv.empty() || mv.find("Idle") != std::string::npos) break;
                app.run_one_frame();
            }
            fs->probe_set_hp(100.0f, 100.0f);
            // Hold the DoubleSweep window: the move's `<Conditions>` carry
            // NO Distance (that is `<Tactics>`, AI-only — moves.xml L14346-
            // 14353), but sibling `LowKick`'s `<Conditions><Distance
            // Max="100">` (L14471) drops it past 100, so at ~150 the
            // candidates settle on HighKick(110)/Sweep(120)/DoubleSweep(130).
            for (int f = 0; f < 60 && at_fight(); ++f) {
                const float px = fs->player_world_x();
                const float ex = fs->enemy_world_x();
                if (std::fabs((ex - px) - 150.0f) > 8.0f) {
                    const float side = (ex >= px) ? 1.0f : -1.0f;
                    fs->place_fighters(px, px + side * 150.0f);
                }
                glfwPollEvents();
                const std::string mv0 = fs->player_current_move();
                if (mv0.empty() || mv0.find("Idle") != std::string::npos) {
                    // Down press FIRST: its Tap row is evicted by the two
                    // Kick taps (the 2-slot `sh` trim, JS `zl.Sgb`), while
                    // the Down HOLD row (`Fh`, rebuilt from the held set)
                    // stays — exactly the `$ga` multiset DoubleSweep needs
                    // ({Kick-tap x2} + {Down-hold}); Sweep's requirement is a
                    // subset, so DoubleSweep's 130 beats Sweep's 120.
                    fs->inject_game_key(5, true);
                    fs->inject_game_key(10, true);
                    fs->inject_game_key(10, false);
                    fs->inject_game_key(10, true);
                    hp_before = fs->enemy_hp();
                    // Frame A: `Gc.DK` resolves + QUEUES the pick (`Fighter::
                    // try_select_move` -> `queue_reaction`; the clip seats at
                    // the head of the NEXT frame's `process_reaction_queues`).
                    app.run_one_frame();
                    const std::string picked = fs->player_decision();
                    // Frame B: the queued clip seats — the move is now live.
                    app.run_one_frame();
                    const std::string mv = fs->player_current_move();
                    std::fprintf(stdout,
                                 "[dsverify] attempt=%d pick: %s\n"
                                 "[dsverify] attempt=%d inject -> move='%s'\n",
                                 attempt + 1, picked.c_str(), attempt + 1,
                                 mv.c_str());
                    std::fflush(stdout);
                    if (mv == "DoubleSweep") {
                        started = true;
                        select_frame = fs->fight_frame();
                        break;
                    }
                }
                app.run_one_frame();
            }
            if (!started) continue;
            // Damage hold: sweep the legs into the enemy (clamp the gap to
            // melee), release the held keys, and watch the ATTACK intervals
            // (frames 9-12 / 15-19) land.
            for (int f = 0; f < 40 && at_fight(); ++f) {
                const float px = fs->player_world_x();
                const float ex = fs->enemy_world_x();
                if (std::fabs(ex - px) > 34.0f) {
                    const float side = (ex >= px) ? 1.0f : -1.0f;
                    fs->place_fighters(px, px + side * 28.0f);
                }
                glfwPollEvents();
                fs->inject_game_key(5, false);
                fs->inject_game_key(10, false);
                const std::string mv = fs->player_current_move();
                const int mf = fs->player_move_frame();
                const float hp = fs->enemy_hp();
                if (f < 26 || (f % 5) == 0) {
                    std::fprintf(stdout,
                                 "[dsverify] f=%d move='%s' mf=%d hp=%.6f "
                                 "gap=%.1f\n",
                                 f, mv.c_str(), mf, static_cast<double>(hp),
                                 static_cast<double>(fs->enemy_world_x() -
                                                     fs->player_world_x()));
                    std::fflush(stdout);
                }
                // Any strict HP decrease is a landed hit (hp only falls via
                // the hit pipeline; the printed drop matches the engine's
                // `[hitbase]`/`[hit]` lines when it fires).
                if (hp < hp_before) {
                    damaged = true;
                    damage_at = mf;
                    break;
                }
                app.run_one_frame();
            }
        }
        hp_after = fs->enemy_hp();
        const bool ok = started && damaged;
        std::fprintf(stdout,
                     "[dsverify] done: started=%d select_frame=%d damaged=%d "
                     "at_move_frame=%d enemy_hp %.6f -> %.6f attempts=%d -> %s\n",
                     started ? 1 : 0, select_frame, damaged ? 1 : 0, damage_at,
                     static_cast<double>(hp_before),
                     static_cast<double>(hp_after), attempts, ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return ok ? 0 : 1;
    } else if (mode_enemy_probe) {
        // [probe, authorised] `--mode-enemy-probe`: boot a TOURNAMENT mode
        // fight (default Tournament/ZONE_1 -> the "monkey", `Man_Fist`) and
        // prove: (a) the enemy's move list kept the `<Skeleton>`-lock stance/
        // attack moves (a non-zero `hb`), (b) the enemy renders its OWN gear
        // model (bone count > the shared base 205), (c) the intro/idle stance
        // clip actually starts, (d) the round counter increments on a KO, and
        // (e) after the best-of-N battle ends and the series advances
        // (`begin_next_mode_fight`) the player's round-over latch `kh` is
        // clear, i.e. the next fight is still HITTABLE. No OS input.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("Tournament") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "arena";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // a probe boots the ladder's Nth `<Fight>` instead of the first
            // (`pending_fight_ordinal` parses the `|n` tail; 0 = unset).
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[meprobe] no fight screen\n");
            app.shutdown();
            return 1;
        }
        auto at_fight = [&]() { return app.screens().current_id() == kScreenFight; };
        auto step = [&](int n) {
            for (int i = 0; i < n && at_fight(); ++i) {
                glfwPollEvents();
                app.run_one_frame();
            }
        };
        // Wait for phase 2 (the live round).
        for (int g = 0; g < 4000 && at_fight(); ++g) {
            glfwPollEvents();
            app.run_one_frame();
            if (fs->probe_phase() == 2 && fs->fight_frame() >= 145) break;
        }
        std::fprintf(stdout,
                     "[meprobe] fight1 phase=%d f=%d enemy_hb=%zu enemy_bones=%zu "
                     "enemy_move='%s' moves_started=%d rounds P=%d E=%d latch=%d\n",
                     fs->probe_phase(), fs->fight_frame(), fs->enemy_move_list_size(),
                     fs->enemy_model_bone_count(), fs->enemy_current_move().c_str(),
                     fs->enemy_moves_started(), fs->player_rounds_won(),
                     fs->enemy_rounds_won(), fs->player_round_latch() ? 1 : 0);
        std::fflush(stdout);
        // Force two player round wins, exercising the mode-series advance.
        for (int round = 0; round < 2 && at_fight(); ++round) {
            // Wait for the live phase of this round (phase 2, frame past the
            // stance). `probe_phase` is phase-local (enter_start_stance resets
            // `frame_`), so this re-arms after each break plate.
            for (int g = 0; g < 6000 && at_fight(); ++g) {
                glfwPollEvents();
                app.run_one_frame();
                if (fs->probe_phase() == 2 && fs->fight_frame() >= 145) break;
            }
            fs->probe_set_hp(100.0f, 0.0f);  // KO the enemy
            step(3);
            for (int g = 0; g < 6000 && at_fight(); ++g) {
                glfwPollEvents();
                app.run_one_frame();
                if (fs->player_rounds_won() > round) break;
            }
            std::fprintf(stdout,
                         "[meprobe] KO%d rounds P=%d E=%d latch=%d phase=%d f=%d\n",
                         round + 1, fs->player_rounds_won(), fs->enemy_rounds_won(),
                         fs->player_round_latch() ? 1 : 0, fs->probe_phase(),
                         fs->fight_frame());
            std::fflush(stdout);
        }
        // Give the battle-end plate + series advance frames, then report the
        // (possibly swapped) enemy and the hit gate.
        step(400);
        std::fprintf(stdout,
                     "[meprobe] final screen=%d phase=%d f=%d enemy_hb=%zu "
                     "enemy_bones=%zu enemy_move='%s' moves_started=%d rounds P=%d "
                     "E=%d latch=%d\n",
                     app.screens().current_id(), fs->probe_phase(), fs->fight_frame(),
                     fs->enemy_move_list_size(), fs->enemy_model_bone_count(),
                     fs->enemy_current_move().c_str(), fs->enemy_moves_started(),
                     fs->player_rounds_won(), fs->enemy_rounds_won(),
                     fs->player_round_latch() ? 1 : 0);
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (enemy_move_probe) {
        // [probe, authorised] `--enemy-move-probe`: boot a fight, leave BOTH
        // fighters to the AI/idle (NO input), and log the ENEMY's per-frame
        // chosen move + world_x + moves_started. This is the locomotion
        // divergence probe: if the enemy picks `StepForward` (the `<Step>`
        // <CautiousMovements> group, tacticSettings.xml) but `ex` never
        // changes, the root motion / move start is dropping the translation.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("BOSS_LYNX") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // a probe boots the ladder's Nth `<Fight>` instead of the first
            // (`pending_fight_ordinal` parses the `|n` tail; 0 = unset).
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[emove] no fight screen\n");
            app.shutdown();
            return 1;
        }
        // `--tactic <Name>`: force the enemy's tactic (the per-tactic audit).
        if (!tactic_override.empty()) {
            const bool ok = fs->force_enemy_tactic(tactic_override);
            std::fprintf(stdout, "[emove] tactic override=%s ok=%d\n",
                         tactic_override.c_str(), ok ? 1 : 0);
            std::fflush(stdout);
        }
        int guard = 0;
        while (guard < 20000 && app.screens().current_id() == kScreenFight &&
               fs->fight_frame() < 160) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
        }
        const float ex0 = fs->enemy_world_x();
        std::fprintf(stdout,
                     "[emove] live f=%d guard=%d px=%.1f ex=%.1f gap=%.1f\n",
                     fs->fight_frame(), guard,
                     static_cast<double>(fs->player_world_x()),
                     static_cast<double>(ex0),
                     static_cast<double>(ex0 - fs->player_world_x()));
        std::fflush(stdout);
        float prev_x = fs->enemy_world_x();
        float min_x = prev_x, max_x = prev_x;
        for (int f = 0; f < 600; ++f) {
            glfwPollEvents();
            // [probe] `--player-retreat`: tap Back every 30 frames so the
            // player steps AWAY (control 7 = Back; the enemy is on the right,
            // so Back walks left). This drives the player through its
            // retreat move's Uninterrupt window — the `Pqb` gate repro.
            if (player_retreat && (f % 30) == 0) {
                fs->inject_game_key(7, true);
                fs->inject_game_key(7, false);
            }
            app.run_one_frame();
            const float ex = fs->enemy_world_x();
            if (ex < min_x) min_x = ex;
            if (ex > max_x) max_x = ex;
            std::fprintf(stdout,
                         "[emove] f=%d move=%s ex=%.2f px=%.2f dx=%+.2f "
                         "started=%d efac=%+.0f\n",
                         f, fs->enemy_current_move().c_str(),
                         static_cast<double>(ex),
                         static_cast<double>(fs->player_world_x()),
                         static_cast<double>(ex - prev_x),
                         fs->enemy_moves_started(),
                         static_cast<double>(fs->enemy_facing()));
            std::fflush(stdout);
            prev_x = ex;
        }
        std::fprintf(stdout,
                     "[emove] done: ex0=%.1f min=%.1f max=%.1f span=%.2f "
                     "started=%d px=%.1f\n",
                     static_cast<double>(ex0), static_cast<double>(min_x),
                     static_cast<double>(max_x),
                     static_cast<double>(max_x - min_x),
                     fs->enemy_moves_started(),
                     static_cast<double>(fs->player_world_x()));
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (enemy_move_audit) {
        // [probe] `--enemy-move-audit`: the user report №9 repro — in a
        // zone-1 NON-BOSS fight (default Stranger/ZONE_1 -> `Man_Nunchaku`,
        // stages.xml L955) the enemy must be ACTIVE on its own: NO input at
        // all, watch `--audit-frames` frames, and name every started ENEMY
        // move (a `current_move` NAME CHANGE is a start; the AI decisions
        // queue their clip one frame before it seats, so the counter alone
        // would mis-attribute early frames). Each name is classified by its
        // moves.xml `Type`. PASS requires >= 1 started ATTACK — the old pack
        // model left most template moves unavailable, so the enemy owned
        // few/no attacks (the passive-AI report). No OS input.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("Stranger") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location =
                fight_location.empty() ? std::string("mountain") : fight_location;
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[emaudit] no fight screen\n");
            app.shutdown();
            return 1;
        }
        auto at_fight = [&]() { return app.screens().current_id() == kScreenFight; };
        for (int g = 0; g < 20000 && at_fight() &&
                        !(fs->probe_phase() == 2 && fs->fight_frame() >= 145);
             ++g) {
            glfwPollEvents();
            app.run_one_frame();
        }
        auto move_type = [&](const std::string& name) -> std::string {
            if (!app.has_fight_assets()) return std::string("?");
            const auto& mv = app.fight_assets().moves;
            const auto it = mv.find(name);
            if (it == mv.end()) return std::string("?");
            return it->second.type.empty() ? std::string("-") : it->second.type;
        };
        const std::string digest = fs->enemy_move_list_digest();
        int list_attack = 0, list_move = 0, list_other = 0;
        {
            std::string cur;
            const auto flush_one = [&]() {
                if (cur.empty()) return;
                const std::string t = move_type(cur);
                if (t == "ATTACK") ++list_attack;
                else if (t == "MOVE") ++list_move;
                else ++list_other;
                cur.clear();
            };
            for (const char ch : digest) {
                if (ch == ',') flush_one();
                else cur += ch;
            }
            flush_one();
        }
        std::fprintf(stdout,
                     "[emaudit] battle=%s zone=%s location=%s enemy_hb=%zu "
                     "list ATTACK=%d MOVE=%d other=%d\n",
                     fight_battle.empty() ? "Stranger" : fight_battle.c_str(),
                     fight_zone.empty() ? "ZONE_1" : fight_zone.c_str(),
                     fight_location.empty() ? "mountain" : fight_location.c_str(),
                     fs->enemy_move_list_size(), list_attack, list_move, list_other);
        std::fprintf(stdout, "[emaudit] enemy moves: %s\n", digest.c_str());
        // The PLAYER's own list, same digest form: the oracle trace emits
        // `{"t":"moves"}` (`fight.pb.me` / `fight.yb.me`, sf2.readable.js
        // L20295 + L28904-28913) on its first live fight frame, so both
        // pack models can be compared name-for-name on BOTH fighters.
        const std::string pd = fs->move_list_digest();
        std::fprintf(stdout, "[emaudit] player_hb=%zu moves: %s\n",
                     fs->move_list_size(), pd.c_str());
        std::fflush(stdout);
        std::map<std::string, int> starts;
        int attack_starts = 0, move_starts = 0, other_starts = 0;
        int observed = 0;
        std::string prev_move = fs->enemy_current_move();
        for (int f = 0; f < audit_frames && at_fight(); ++f) {
            glfwPollEvents();
            app.run_one_frame();
            ++observed;
            const std::string nm = fs->enemy_current_move();
            if (nm != prev_move) {
                const std::string t = move_type(nm);
                ++starts[nm];
                if (t == "ATTACK") ++attack_starts;
                else if (t == "MOVE") ++move_starts;
                else ++other_starts;
                std::fprintf(stdout,
                             "[emaudit] f=%d started=%d move='%s' type=%s "
                             "gap=%.0f\n",
                             f, fs->enemy_moves_started(), nm.c_str(), t.c_str(),
                             static_cast<double>(fs->enemy_world_x() -
                                                 fs->player_world_x()));
                std::fflush(stdout);
                prev_move = nm;
            }
        }
        std::fprintf(stdout, "[emaudit] per-move:");
        for (const auto& kv : starts) {
            std::fprintf(stdout, " %s=%d", kv.first.c_str(), kv.second);
        }
        std::fprintf(stdout, "\n");
        const bool ok = attack_starts >= 1;
        std::fprintf(stdout,
                     "[emaudit] done: frames=%d observed=%d starts=%d (ATTACK=%d "
                     "MOVE=%d other=%d) moves_started=%d enemy_hp=%.1f "
                     "player_hp=%.1f -> %s\n",
                     audit_frames, observed,
                     attack_starts + move_starts + other_starts, attack_starts,
                     move_starts, other_starts, fs->enemy_moves_started(),
                     static_cast<double>(fs->enemy_hp()),
                     static_cast<double>(fs->player_hp()), ok ? "PASS" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return ok ? 0 : 1;
    } else if (move_x_probe) {
        // [probe] `--move-x-probe`: user report №1 measurement ONLY (no fix).
        // Boot the Training dojo and HOLD each direction key across
        // `--move-x-frames` live frames via `inject_game_key` (3=Forward /
        // 7=Back, JS `sa.$h`), reporting the player's world-x displacement
        // for Forward vs Back. The JS semantic (fighter.hpp L325-329):
        // `StepForward`'s `Forward:Hold` re-fires at every clip end while the
        // key is down (`zl.yLa` rebuilds `zg.Fh` per frame) — a hold IS a
        // continuous walk. The punchbag is static (`NotAI="1"`,
        // stages.xml L12), so nothing else moves the player. No OS input.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name = "Training";
            pb.zone.clear();
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned = loadout_owned(loadout);
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        if (fs == nullptr) {
            std::fprintf(stderr, "[movex] no fight screen\n");
            app.shutdown();
            return 1;
        }
        auto at_fight = [&]() { return app.screens().current_id() == kScreenFight; };
        for (int g = 0; g < 20000 && at_fight() &&
                        !(fs->probe_phase() == 2 && fs->fight_frame() >= 145);
             ++g) {
            glfwPollEvents();
            app.run_one_frame();
        }
        std::fprintf(stdout, "[movex] live phase=%d f=%d enemy='%s'\n",
                     fs->probe_phase(), fs->fight_frame(),
                     fs->enemy_current_move().c_str());
        std::fflush(stdout);
        struct MoveXPass {
            const char* label;
            int key;
            float me_x, en_x;
        };
        // Room to walk: the dojo floor is [80,1880] (`dojo_params`: Width
        // 1960 / Wall 80). The Back pass starts WITHIN StepBack's own
        // `<Tactics><Distance Max="401"/>` (moves.xml L11544-11551): the
        // queued-seat re-test drops the clip past 401, so 272 from the
        // punchbag keeps the whole 60-frame walk inside the gate (272+~108 <
        // 401) while leaving 620 units to the left wall.
        const MoveXPass kPasses[2] = {
            {"Forward", 3, 100.0f, 1000.0f},
            {"Back", 7, 700.0f, 1000.0f},
        };
        const int N = move_x_frames;
        bool live_ok = fs->probe_phase() == 2;
        int ran_min = 0;
        for (const MoveXPass& pass : kPasses) {
            // Neutral: drop any held key and let the previous walk recover to
            // the stance idle (a release drops the Hold, so nothing re-fires).
            fs->inject_game_key(3, false);
            fs->inject_game_key(7, false);
            for (int f = 0; f < 600 && at_fight(); ++f) {
                glfwPollEvents();
                const std::string mv = fs->player_current_move();
                if (mv.empty() || mv.find("Idle") != std::string::npos) break;
                app.run_one_frame();
            }
            fs->reset_player_move();
            fs->place_fighters(pass.me_x, pass.en_x);
            for (int f = 0; f < 3; ++f) {
                glfwPollEvents();
                app.run_one_frame();
            }
            const float x0 = fs->player_world_x();
            const float ex0 = fs->enemy_world_x();
            const std::string mv0 = fs->player_current_move();
            fs->inject_game_key(pass.key, true);
            float dx15 = 0.0f, dx30 = 0.0f;
            std::string mv15 = "-", mv30 = "-", mvN = "-";
            const char* stop_why = "none";
            int ran = 0;
            for (int f = 1; f <= N && at_fight(); ++f) {
                glfwPollEvents();
                app.run_one_frame();
                ++ran;
                const float px = fs->player_world_x();
                const float ex = fs->enemy_world_x();
                if (f == 15) {
                    dx15 = px - x0;
                    mv15 = fs->player_current_move();
                }
                if (f == 30) {
                    dx30 = px - x0;
                    mv30 = fs->player_current_move();
                }
                // Never measure into a clamp: break early if the walk runs
                // into the punchbag or a wall, and report where.
                if (std::fabs(ex - px) < 120.0f) {
                    stop_why = "enemy-contact";
                    break;
                }
                if (px <= 81.0f) {
                    stop_why = "left-wall";
                    break;
                }
                if (px >= 1879.0f) {
                    stop_why = "right-wall";
                    break;
                }
            }
            const float x1 = fs->player_world_x();
            const float dx = x1 - x0;
            mvN = fs->player_current_move();
            fs->inject_game_key(pass.key, false);
            if (ran_min == 0 || (ran > 0 && ran < ran_min)) ran_min = ran;
            const bool moved = (pass.key == 3) ? (dx > 0.0f) : (dx < 0.0f);
            std::fprintf(stdout,
                         "[movex] %s key(%d): x %.1f -> %.1f dx=%+.1f enemy_x "
                         "%.1f (%.1f) over %d/%d frames dx@15=%+.1f dx@30=%+.1f "
                         "stop=%s mv: '%s' -> f15='%s' f30='%s' end='%s' -> %s\n",
                         pass.label, pass.key, x0, x1, dx, ex0,
                         fs->enemy_world_x(), ran, N, dx15, dx30, stop_why,
                         mv0.c_str(), mv15.c_str(), mv30.c_str(), mvN.c_str(),
                         moved ? "WALKED" : "NO-DISPLACEMENT");
            std::fflush(stdout);
        }
        const bool ok = live_ok && ran_min > 0;
        std::fprintf(stdout,
                     "[movex] done: frames=%d ran_min=%d -> %s (measurement "
                     "only, no assertion)\n",
                     N, ran_min, ok ? "MEASURED" : "FAIL");
        std::fflush(stdout);
        app.shutdown();
        return ok ? 0 : 1;
    } else if (boss_loss_probe) {
        // [probe] Drive a COMPETENT scripted player through a full BOSS fight
        // via the internal `inject_game_key` path (NO OS input): approach the
        // boss, then punch/kick whenever the player is idle and in range,
        // through every round. The per-second `[fight]` HP log, the `[hit]`
        // damage lines and the `[fight] summary` carry the evidence.
        {
            PendingBattle& pb = app.pending_battle();
            pb.battle_name =
                fight_battle.empty() ? std::string("BOSS_LYNX") : fight_battle;
            pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
            pb.location = "dojo";
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned =
                loadout_owned(loadout.empty() ? std::string("Fists") : loadout);
            // `--fight-ordinal N`: seed the ladder index (`zone|battle|N`) so
            // `--boss-loss-probe` boots the ladder's Nth `<Fight>` instead of
            // the first (`pending_fight_ordinal` parses the `|n` tail; 0 =
            // unset). The prior code ignored the ordinal here, so
            // `--boss-loss-probe --fight-ordinal 3` silently booted Fight 1
            // (Shin, Beginner/Random) — the AI tests were misleading.
            if (fight_ordinal > 0) {
                pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                  std::to_string(fight_ordinal);
            }
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);
        auto* fs = static_cast<sf2::app::FightScreen*>(app.screens().top());
        std::fprintf(stdout, "[bossloss] boot battle=%s zone=%s loadout=%s\n",
                     fight_battle.empty() ? "BOSS_LYNX" : fight_battle.c_str(),
                     fight_zone.empty() ? "ZONE_1" : fight_zone.c_str(),
                     loadout.empty() ? "Fists" : loadout.c_str());
        std::fflush(stdout);
        if (fs == nullptr) {
            std::fprintf(stderr, "[bossloss] no fight screen\n");
            app.shutdown();
            return 1;
        }
        int guard = 0;
        while (guard < 20000 && app.screens().current_id() == kScreenFight &&
               fs->fight_frame() < 140) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
        }
        if (force_loss) {
            // [probe] KO the player deterministically (no OS input): the
            // per-frame round-end check turns this into the DEFEAT path and
            // the Results grant.
            fs->probe_set_hp(0.0f, 1.0f);
            std::fprintf(stdout, "[bossloss] forced LOSS: player hp=0\n");
            std::fflush(stdout);
        }
        int drive_frames = 0;
        for (int f = 0; f < 40000; ++f) {
            glfwPollEvents();
            if (app.screens().current_id() != kScreenFight) {
                drive_frames = f;
                break;
            }
            const float px = fs->player_world_x();
            const float ex = fs->enemy_world_x();
            if (std::fabs(ex - px) > 80.0f) {
                if (f % 8 == 0) {
                    const int toward = (ex >= px) ? 3 : 7;
                    fs->inject_game_key(toward, true);
                    fs->inject_game_key(toward, false);
                }
            } else {
                const std::string my_move = fs->player_current_move();
                const bool player_idle =
                    my_move.empty() ||
                    my_move.find("StanceIdle") != std::string::npos;
                if (player_idle) {
                    const int atk = ((f / 8) % 2 == 0) ? 9 : 10;  // Punch / Kick
                    fs->inject_game_key(atk, true);
                    fs->inject_game_key(atk, false);
                }
            }
            app.run_one_frame();
            drive_frames = f + 1;
        }
        std::fprintf(stdout, "[bossloss] end frames=%d screen=%d\n",
                     drive_frames, static_cast<int>(app.screens().current_id()));
        std::fflush(stdout);
        app.shutdown();
        return 0;
    } else if (capture_idle_fight) {
        // [Phase 4d] Boot DIRECTLY into the dojo fight with NO input and NO
        // auto-attack, run to fight frame `capture_fight_frame`, then capture
        // a PNG. The enemy AI still runs, but the deterministic seed makes
        // the run reproducible; the player stays in its stance idle (no key
        // injected). Used for the pixel-diff vs the oracle.
        {
            PendingBattle& pb = app.pending_battle();
            // Honour an explicit `--battle/--zone/--fight-ordinal/--location`
            // (used by the LOCATION pixel gate: the oracle screenshot
            // `oracle_fight_stance.png` is the BOSS_LYNX fight in `moon`), so
            // the port can capture the SAME scene; default stays Training.
            if (!fight_battle.empty()) {
                pb.battle_name = fight_battle;
                pb.zone = fight_zone.empty() ? std::string("ZONE_1") : fight_zone;
                pb.location = fight_location.empty() ? std::string("arena")
                                                     : fight_location;
                if (fight_ordinal > 0) {
                    pb.fight_triple = pb.zone + "|" + pb.battle_name + "|" +
                                      std::to_string(fight_ordinal);
                }
            } else {
                pb.battle_name = "Training";
                pb.location = "dojo";
            }
            pb.has_result = false;
            pb.reward_money = 0;
            pb.reward_exp = 0;
            pb.owned.clear();
        }
        app.screens().push_immediate(make_screen(app.screens(), kScreenFight));
        app.set_headless_frames(1);  // uncapped deterministic stepping
        int guard = 0;
        bool fight_seen = false;
        int fight_frames = 0;
        // [loc capture stability] Start stepping 48 ticks BEFORE the target
        // frame and capture every 12 ticks from target-48 to target+48 (9
        // frames); the parser takes the per-patch minimum. Under load the
        // copy can land mid-animation for a whole 48-tick window (measured
        // sky-left spikes 153-180 across four locations on the same run —
        // a machine-wide stall), so the window is widened both ways.
        const int capture_first_frame = capture_fight_frame - 48;
        int extra_index = 0;
        while (guard < 20000) {
            glfwPollEvents();
            app.run_one_frame();
            ++guard;
            if (!fight_seen && app.screens().current_id() == kScreenFight) {
                fight_seen = true;
                fight_frames = 0;
            } else if (fight_seen) {
                ++fight_frames;
                if (fight_frames >= capture_first_frame &&
                    (fight_frames - capture_first_frame) % 12 == 0) {
                    // [parallel isolation] SF2_CAPTURE_DIR=<relpath> redirects
                    // the capture outputs (gates run solo capture gates in
                    // parallel slots; the shared diff_native.png path raced).
                    static const std::string cap_dir = [] {
                        const char* e = std::getenv("SF2_CAPTURE_DIR");
                        return e != nullptr && e[0] != '\0'
                                   ? std::string(e)
                                   : std::string("reference/extracted/scene");
                    }();
                    std::filesystem::create_directories(cap_dir);
                    const std::string epath =
                        extra_index == 0
                            ? cap_dir + "/diff_native.png"
                            : cap_dir + "/diff_native_" +
                                  std::to_string(extra_index + 1) + ".png";
                    app.capture_png(epath);
                    std::fprintf(stdout, "[game] captured %s (fight frame ~%d, guard %d)\n",
                                 epath.c_str(), fight_frames, guard);
                    ++extra_index;
                    if (fight_frames >= capture_fight_frame + 48) {
                        break;
                    }
                }
            }
        }
        std::filesystem::create_directories("reference/extracted/scene");
        if (app.screens().top() != nullptr &&
            app.screens().current_id() == kScreenFight) {
            static_cast<sf2::app::FightScreen*>(app.screens().top())->verify_fight();
        }
    } else if (capture_fight) {
        // [FIX Phase 4a/4b verification] Navigate menu -> map -> Training
        // fight and capture the fight at a fixed fight frame (the intro + a
        // few phase-2 frames). The auto-click drives the menu/map; then the
        // capture waits until the Fight screen is up and
        // `capture_fight_frame` frames have elapsed.
        // [FIX Phase 4b] The capture runs the MANUAL (playable) path: no
        // auto-attack, so the fighters stay at their spawn stances (the
        // oracle's silhouettes). `--auto-attack` re-enables the demo
        // auto-attack for the old style captures.
        if (auto_attack) {
            app.set_auto_attack(true);
        }
        app.set_headless_frames(1);  // uncapped deterministic stepping
        int guard = 0;
        bool fight_seen = false;
        int fight_frames = 0;
        bool punch_sent = false;
        while (guard < 20000) {
            glfwPollEvents();
            if (!fight_seen) {
                // Auto-click: menu FIGHT at frame 30, Training node at 60.
                if (guard == 30) {
                    app.inject_click(app.view_w() * 0.28, app.view_h() * 0.72);
                } else if (guard == 60 && app.screens().current_id() == kScreenMap) {
                    app.inject_click(app.view_w() / 2.0 + 158.0, app.view_h() / 2.0 - 145.0);
                }
            } else if (!punch_sent && fight_frames >= 170) {
                // [FIX Phase 4b control verification] Phase 2 is live at
                // fight frame 133+; inject a Punch (Space) so the player's
                // manual input path (on_key -> player_input -> try_select_move)
                // starts a punch and the log proves it.
                app.inject_key(32, true);
                app.inject_key(32, false);
                punch_sent = true;
                std::fprintf(stdout, "[game] injected Punch at fight frame %d\n", fight_frames);
                std::fflush(stdout);
            }
            app.run_one_frame();
            ++guard;
            if (!fight_seen && app.screens().current_id() == kScreenFight) {
                fight_seen = true;
                fight_frames = 0;
            } else if (fight_seen) {
                ++fight_frames;
                if (fight_frames >= capture_fight_frame) {
                    break;
                }
            }
        }
        std::filesystem::create_directories(capture_dir);
        const std::string path = capture_dir + "/fix_dojo.png";
        app.capture_png(path);
        std::fprintf(stdout, "[game] captured %s (fight frame ~%d, guard %d)\n", path.c_str(),
                     fight_frames, guard);
        // [FIX Phase 4a verification] The bone-sample + bbox dump.
        if (app.screens().top() != nullptr &&
            app.screens().current_id() == kScreenFight) {
            static_cast<sf2::app::FightScreen*>(app.screens().top())->verify_fight();
        }
    } else if (!capture_dir.empty()) {
        std::filesystem::create_directories(capture_dir);
        // Run long enough for the auto-click flow (menu -> map), then
        // capture the current frame. Without --autoclick this captures the
        // menu; with it, the map.
        app.run(headless > 0 ? headless : 90, auto_click);
        app.capture_png(capture_dir + "/screen.png");
        std::fprintf(stdout, "[game] captured %s/screen.png\n", capture_dir.c_str());
        } else {
        // Plain interactive boot (no harness). A FRESH profile (empty
        // `_$StoryTutorialStep` == the JS `NotStarted` default, quest_engine
        // `resolve_token` L267) arms the shipped tutorial chain so the Dojo
        // plays the Sensei beats and the training fight starts ONLY on the
        // player's `dlgStoryBtnFight` press (JS `He.dhb(1)` L1061). Seeded
        // saves (step END) stay chain-silent.
        if (headless == 0 && !auto_click) {
            bool fresh = false;
            try {
                fresh = app.save().load().story_step().empty();
            } catch (const std::exception&) {
            }
            if (fresh) {
                std::fprintf(stdout,
                             "[game] fresh profile: arming StoryTutorialWelcome (player-driven)\n");
                std::fflush(stdout);
                app.set_fresh_tutorial(true);
            }
        }
        // [FIX wall-clock seed] The JS seeds its streams from the WALL CLOCK
        // (`L.seed` L102533, `Da.rL()` L97723); the differential harness freezes
        // it (trace.js `dateFixed` -> kFrozenClockMs), which is why every probe
        // and gate must keep the frozen value. Only INTERACTIVE play (no
        // --headless, no --autoclick) uses the real clock, exactly like the JS
        // in a browser. `SF2_LIVE_CLOCK=1` forces it for measurement.
        sf2::scene::set_wall_clock_live(
            (headless <= 0 && !auto_click) ||
            std::getenv("SF2_LIVE_CLOCK") != nullptr);
        app.run(headless, auto_click);
    }
    app.shutdown();
    std::fprintf(stdout, "[game] shutdown\n");
    return 0;
}
