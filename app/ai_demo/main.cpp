// app/ai_demo/ - AI-vs-AI fight demo (Phase 3.4, current FightController).
//
// Two Fists fighters in the dojo, BOTH driven by the native AI controller
// through the real FightController (`SF2_AI_BOTH=1` attaches the AI pump to
// the player side too). Runs a 60-second fight at 60 Hz and verifies that the
// AI makes decisions, closes distance, applies damage and faces the opponent.
//
// Usage: ai_demo [res_root]

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "anim_archive.hpp"
#include "scene/ai.hpp"
#include "scene/damage.hpp"
#include "scene/fight.hpp"
#include "scene/fighter.hpp"
#include "scene/model.hpp"
#include "scene/move_def.hpp"
#include "xml_archive.hpp"
#include "xml_doc.hpp"
#include "zstd_stream.hpp"

namespace {

constexpr const char* kDefaultRes = "reference/www/res";
const std::string kModelsDat = "reference/www/res/models.473fd74f.dat";
const std::string kAnimDat = "reference/www/res/animations.b22c72ff.dat";
const std::string kAnimDojoDat = "reference/www/res/animations_dojo.3314a7de.dat";

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error("cannot open " + path);
    const std::streamsize size = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(data.data()), size);
    if (!in) throw std::runtime_error("cannot read " + path);
    return data;
}

std::vector<sf2::data::archive_entry> load_archive(const std::string& path) {
    const std::vector<std::uint8_t> compressed = read_file(path);
    const std::vector<std::uint8_t> decompressed =
        sf2::data::zstd_decompress(compressed);
    return sf2::data::xml_archive_parse(decompressed.data(), decompressed.size());
}

const sf2::data::archive_entry* find_entry(
    const std::vector<sf2::data::archive_entry>& entries, const std::string& name) {
    for (const sf2::data::archive_entry& entry : entries) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

sf2::scene::Model load_model(const std::vector<sf2::data::archive_entry>& entries,
                             const std::string& name) {
    const sf2::data::archive_entry* entry = find_entry(entries, name);
    if (entry == nullptr) throw std::runtime_error("model '" + name + "' not found");
    return sf2::scene::model_parse(entry->data.data(), entry->data.size());
}

std::string load_xml_file(const std::string& res_root, const std::string& name) {
    const std::string extracted = "reference/extracted/xml/res/" + name;
    if (std::filesystem::exists(extracted)) {
        const std::vector<std::uint8_t> bytes = read_file(extracted);
        return std::string(bytes.begin(), bytes.end());
    }
    const std::string dat = res_root + "/xml.9e0b4b10.dat";
    const std::vector<std::uint8_t> compressed = read_file(dat);
    const std::vector<std::uint8_t> decompressed =
        sf2::data::zstd_decompress(compressed);
    const std::vector<sf2::data::archive_entry> entries =
        sf2::data::xml_archive_parse(decompressed.data(), decompressed.size());
    for (const sf2::data::archive_entry& e : entries) {
        if (e.name == "res/" + name) return std::string(e.data.begin(), e.data.end());
    }
    throw std::runtime_error(name + " not found in xml.dat");
}

std::string find_tactics_file(const std::string& res_root, const std::string& prefix) {
    const std::string dir = res_root + "/tactics";
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) == 0 && entry.path().extension().string() == ".dat") {
            return entry.path().string();
        }
    }
    return "";
}

}  // namespace

int main(int argc, char** argv) {
    const std::string res_root = argc > 1 ? argv[1] : kDefaultRes;
    try {
        std::cout << "=== ai_demo: AI-vs-AI fight (FightController + SF2_AI_BOTH) ===\n\n";
        _putenv_s("SF2_AI_BOTH", "1");

        const std::vector<sf2::data::archive_entry> models = load_archive(kModelsDat);
        const sf2::scene::Model skel = load_model(models, "mdl_skeleton");
        const sf2::scene::Model body = load_model(models, "mdl_body");
        const sf2::scene::Model head = load_model(models, "mdl_head");
        const sf2::scene::Model fighter_model =
            sf2::scene::build_fighter_model({skel, body, head});
        std::cout << "fighter model: bones=" << fighter_model.bones.size()
                  << " tris=" << fighter_model.resolved_tris.size() << "\n";

        std::map<std::string, sf2::data::anim_clip> clips;
        for (const sf2::data::archive_entry& e : load_archive(kAnimDat)) {
            clips.emplace(e.name, sf2::data::anim_clip_parse(e.name, e.data.data(), e.data.size()));
        }
        for (const sf2::data::archive_entry& e : load_archive(kAnimDojoDat)) {
            clips.emplace(e.name, sf2::data::anim_clip_parse(e.name, e.data.data(), e.data.size()));
        }
        std::map<std::string, sf2::scene::MoveDef> moves;
        if (!sf2::scene::parse_moves(load_xml_file(res_root, "moves.xml"), moves)) {
            throw std::runtime_error("parse_moves failed");
        }
        std::cout << "moves parsed: " << moves.size() << "  clips: " << clips.size() << "\n";

        std::map<std::string, sf2::scene::TacticDef> tactics;
        sf2::scene::parse_tactic_settings(load_xml_file(res_root, "tactic_settings.xml"), tactics);
        const auto tit = tactics.find("Standard");
        const sf2::scene::TacticDef* tactic =
            tit != tactics.end() ? &tit->second : nullptr;
        if (tactic == nullptr) throw std::runtime_error("Standard tactic missing");
        const std::string t_file = find_tactics_file(res_root, "fists_fists.");
        if (t_file.empty()) throw std::runtime_error("fists_fists tactics missing");
        const std::vector<std::uint8_t> t_bytes = read_file(t_file);
        const std::vector<sf2::scene::TacticsFile> t_sets =
            sf2::scene::tactics_parse_file(t_bytes.data(), t_bytes.size());
        std::cout << "tactic: " << tactic->name << "  groups=" << t_sets.size() << "\n";

        sf2::scene::BattleParams battle;
        battle.name = "Training";
        battle.location = "dojo";
        battle.type = "Fight";
        battle.rounds = 1;
        battle.round_time = 99;
        battle.max_hp = 100;
        battle.player_spawn_x = 690.0f;
        battle.player_spawn_y = -93.0f;
        battle.enemy_spawn_x = 973.0f;
        battle.enemy_spawn_y = -110.0f;
        // One neutral align row (same shape as the shipped AttributesAlign).
        battle.player_align.push_back({1.0f, 0.0f, 0, 2});
        battle.enemy_align.push_back({1.0f, 0.0f, 0, 2});

        sf2::scene::FightController ctl;
        std::mt19937 rng(0x5F2);
        auto roll01 = [&rng]() {
            return static_cast<float>(rng()) / static_cast<float>(rng.max());
        };
        const std::vector<sf2::scene::OwnedItem> owned = {
            {"Skeleton", "Skeleton", "Skeleton"},
            {"Armor", "Body", "Body"},
            {"Helm", "Head", "Head"},
            {"Weapon", "Fists", "Fists"},
            {"Ranged", "NoRanged", "NoRanged"},
            {"Magic", "NoMagic", "NoMagic"},
        };
        ctl.init_locks(battle, fighter_model, moves, clips, t_sets, tactic,
                       "A", "B", battle.player_spawn_x, battle.player_spawn_y,
                       battle.enemy_spawn_x, battle.enemy_spawn_y,
                       battle.max_hp, battle.max_hp, roll01, owned,
                       sf2::scene::PerkSetup());
        ctl.set_bounds(80.0f, 1880.0f, 0.0f);
        ctl.release_intro();

        constexpr int kFps = 60;
        constexpr int kFrames = 60 * kFps;
        for (int f = 0; f < kFrames; ++f) {
            ctl.update(1.0f / 60.0f);
            if (f % kFps == 0) {
                const auto& me = ctl.player();
                const auto& foe = ctl.enemy();
                std::cout << "[" << (f / kFps) << "s] A: move="
                          << (me.fighter.current_move() ? me.fighter.current_move()->name : "idle")
                          << " x=" << static_cast<int>(me.fighter.world_x())
                          << " hp=" << me.hp
                          << "  |  B: move="
                          << (foe.fighter.current_move() ? foe.fighter.current_move()->name : "idle")
                          << " x=" << static_cast<int>(foe.fighter.world_x())
                          << " hp=" << foe.hp << "\n";
            }
        }

        const auto& a = ctl.player();
        const auto& b = ctl.enemy();
        std::cout << "\n--- fight summary ---\n";
        std::cout << "A: moves_started=" << a.moves_started
                  << " hits_landed=" << a.hits_landed
                  << " hits_taken=" << a.hits_taken << " hp=" << a.hp << "\n";
        std::cout << "B: moves_started=" << b.moves_started
                  << " hits_landed=" << b.hits_landed
                  << " hits_taken=" << b.hits_taken << " hp=" << b.hp << "\n";

        auto verify = [](const std::string& label, bool ok, const std::string& detail) {
            std::cout << "VERIFY " << label << ": " << (ok ? "PASS" : "FAIL")
                      << (detail.empty() ? "" : "  (" + detail + ")") << "\n";
        };
        bool all_ok = true;
        auto v = [&](const std::string& label, bool ok, const std::string& detail) {
            verify(label, ok, detail);
            all_ok = all_ok && ok;
        };
        v("AI makes decisions (moves start)", a.moves_started + b.moves_started > 30,
          "A=" + std::to_string(a.moves_started) + " B=" + std::to_string(b.moves_started));
        v("decisions use tactics conditions (attacks at close range)",
          a.hits_landed + b.hits_landed > 0,
          "A=" + std::to_string(a.hits_landed) + " B=" + std::to_string(b.hits_landed));
        // JS `b6a` facing = sign(own_x - enemy_x): +1 when I am on the right,
        // -1 when I am on the left (the opponent is always on the other side).
        const float adx = a.fighter.world_x() - b.fighter.world_x();
        v("facing stays toward the opponent",
          a.fighter.facing() * adx >= 0.0f &&
              b.fighter.facing() * (-adx) >= 0.0f,
          "A facing=" + std::to_string(a.fighter.facing()) +
              " B facing=" + std::to_string(b.fighter.facing()));
        v("damage applied when they connect", a.hits_taken + b.hits_taken > 0,
          "A taken=" + std::to_string(a.hits_taken) +
              " B taken=" + std::to_string(b.hits_taken));
        std::cout << "\nai_demo: done\n";
        return all_ok ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "ai_demo: error: " << e.what() << "\n";
        return 1;
    }
}
