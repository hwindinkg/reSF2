// Save system implementation — users.xml save/load (JS `Aa`/`SF2User`).
//
// The save document mirrors users_default.xml (see save_system.hpp for the
// JS line refs). On first run (no save file) the template is parsed and
// returned; `save()` rewrites the current Warrior's progression into the
// document and writes it to `save_path`.

#include "app/save_system.hpp"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

#include "codec.hpp"
#include "sf2_envelope.hpp"
#include "xml_doc.hpp"
#include "zstd_stream.hpp"

namespace sf2::app {

// [FIX runaway `<Enchantments>`] counters for the duplicate/cap trim in the
// loader (see the enchantment loop). A save that hits them is an exploded one;
// the count is printed so the next such file is visible instead of silent.
namespace {
std::size_t g_trimmed_enchantments = 0;
std::size_t g_dropped_enchantments = 0;
}  // namespace

// The live `sc.OD` override map: action id -> `Gz` key code. `input_bind_get`
// returns the `Af.oUa` default for any action with no override, so an empty
// map is byte-for-byte the shipped default table (see the header cite).
namespace {
std::map<int, int> g_input_bind;
}  // namespace

void input_bind_reset() { g_input_bind.clear(); }  // `Af.Tqb()` (L113188)

void input_bind_override(int action, int code) {  // `Af.load` row (L113300)
    g_input_bind[action] = code;
}

int input_bind_get(int action) {  // `Af.get` (L113180)
    const auto it = g_input_bind.find(action);
    if (it != g_input_bind.end()) return it->second;
    // `Af.oUa` (char 1271751): the ten shipped defaults.
    switch (action) {
        case 1: return 87;   // W
        case 3: return 68;   // D
        case 5: return 83;   // S
        case 7: return 65;   // A
        case 9: return 75;   // K
        case 10: return 76;  // L
        case 11: return 79;  // O
        case 12: return 80;  // P
        case 13: return 74;  // J
        case 14: return 81;  // Q
        default: return -1;  // `Af.errorCode`
    }
}

// `v.su.kU` — the shared story-step universe (JS `nw.parse`, `sf2.502f0946.js`
// idx 614997). ONE parse of `internal_settings.xml` `<Tutorial><StepsNames>`
// (the extracted res root the quest engine also reads); the save validity
// check and the quest engine both consult THIS list, so the data is the only
// source. Falls back to the shipped 9-step list when the file is unreadable.
const std::vector<std::string>& story_step_names() {
    static std::vector<std::string> steps;
    static bool cached = false;
    if (cached) return steps;
    cached = true;
    try {
        sf2::data::xml_doc doc;
        std::ifstream in("reference/extracted/xml/res/internal_settings.xml",
                         std::ios::binary);
        if (in) {
            std::vector<char> data((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            doc.parse(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
            const pugi::xml_node root = doc.root().first_child();
            const pugi::xml_node names =
                root ? root.child("Tutorial").child("StepsNames") : pugi::xml_node();
            if (names) {
                for (pugi::xml_node step : names.children("Step")) {
                    const char* n = step.attribute("Name").as_string(nullptr);
                    if (n != nullptr) steps.emplace_back(n);
                }
            }
        }
    } catch (const std::exception&) {
    }
    if (steps.empty()) {
        steps = {"NotStarted", "FIGHT",          "STEP_BUY_ITEM", "STEP_BUY_ITEM_FINISH",
                 "MAP",        "LEARN_PERK",     "SHOW_DOUBLE_SWEEP", "SHOW_BLOCK",
                 "END"};
    }
    return steps;
}

namespace {

std::string read_file_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        throw std::runtime_error("SaveSystem: cannot open " + path);
    }
    const std::streamsize size = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<char> data(static_cast<std::size_t>(size));
    in.read(data.data(), size);
    if (!in) {
        throw std::runtime_error("SaveSystem: cannot read " + path);
    }
    return std::string(data.begin(), data.end());
}

void write_file_text(const std::string& path, const std::string& text) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("SaveSystem: cannot write " + path);
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!out) {
        throw std::runtime_error("SaveSystem: write failed " + path);
    }
}

// Locates the first <Warrior> under <Root>/<Warriors>.
pugi::xml_node find_warrior(pugi::xml_node root) {
    pugi::xml_node warriors = root.child("Warriors");
    if (!warriors) {
        return {};
    }
    return warriors.child("Warrior");
}

} // namespace

SaveSystem::SaveSystem(std::string save_path, std::string default_path)
    : save_path_(std::move(save_path)), default_path_(std::move(default_path)) {}

bool SaveSystem::has_save() const {
    std::error_code ec;
    return std::filesystem::exists(save_path_, ec);
}

namespace {

// Parses one already-decoded save document (`path` is only for the errors).
WarriorSave parse_save_text(const std::string& text_in, const std::string& path) {
    std::string text = text_in;
    sf2::data::xml_doc doc;
    doc.parse(text);

    const pugi::xml_node root = doc.root().first_child();
    if (root == nullptr || std::string(root.name()) != "Root") {
        throw std::runtime_error("SaveSystem: save root element missing in " + path);
    }
    const pugi::xml_node warrior = find_warrior(root);
    if (!warrior) {
        throw std::runtime_error("SaveSystem: no <Warrior> in " + path);
    }

    WarriorSave out;
    out.id = sf2::data::xml_attr_int(warrior, "ID", 0);  // `u.I(attr,0)`
    if (warrior.attribute("FirstName")) out.first_name = warrior.attribute("FirstName").value();
    out.money = warrior.attribute("Money") ? warrior.attribute("Money").as_llong() : 0;
    out.bonus = warrior.attribute("Bonus") ? warrior.attribute("Bonus").as_llong() : 0;  // `xb(..,0)`
    // `this.hC=xb(a.attributes.get("PaidMoney"))` (JS world ctor char 124803).
    out.paid_money =
        warrior.attribute("PaidMoney") ? warrior.attribute("PaidMoney").as_llong() : 0;
    out.strength = sf2::data::xml_attr_int(warrior, "Strength", 3);
    out.stamina = sf2::data::xml_attr_int(warrior, "Stamina", 3);
    out.level = sf2::data::xml_attr_int(warrior, "Level", 0);       // `u.I(attr)`
    out.experience = sf2::data::xml_attr_int(warrior, "Experience", 0);
    out.power = sf2::data::xml_attr_int(warrior, "Power", 0);       // `u.I(attr)`
    // `this.$N=u.I(a.attributes.get("PowerSyncTime"))` (L125109), default 0.
    out.power_sync_time = sf2::data::xml_attr_int(warrior, "PowerSyncTime", 0);
    if (warrior.attribute("Skeleton")) out.skeleton = warrior.attribute("Skeleton").value();
    if (warrior.attribute("Armor")) out.armor = warrior.attribute("Armor").value();
    if (warrior.attribute("Helm")) out.helm = warrior.attribute("Helm").value();
    if (warrior.attribute("Weapon")) out.weapon = warrior.attribute("Weapon").value();
    if (warrior.attribute("Ranged")) out.ranged = warrior.attribute("Ranged").value();
    if (warrior.attribute("Magic")) out.magic = warrior.attribute("Magic").value();
    if (warrior.attribute("Tutorial")) out.tutorial = warrior.attribute("Tutorial").value();
    if (warrior.attribute("Tactic")) out.tactic = warrior.attribute("Tactic").value();
    if (warrior.attribute("CurrentZone")) out.current_zone = warrior.attribute("CurrentZone").value();
    if (warrior.attribute("FightIDS")) out.fight_ids = warrior.attribute("FightIDS").value();
    out.show_upgrades = sf2::data::xml_attr_bool(warrior, "ShowUpgrades", false);
    // `p.o.Yh` (char 125468): the WARRIOR `EclipseMode` attr, default "Off"
    // when absent, true only for the literal "On".
    out.eclipse_mode = std::string(warrior.attribute("EclipseMode").value()) == "On";
    if (warrior.attribute("Voice")) out.voice = warrior.attribute("Voice").value();
    // `p.o.kq`/`p.o.Vf` (JS world ctor L124074/L124...) — the Denomination
    // save attrs (`On` -> `xtb`/`mtb`). Absent in the seed -> 0/"".
    out.denomination_digits = warrior.attribute("DenominationDigits").as_int(0);
    out.coin_icon = warrior.attribute("CoinIcon").as_string("");
    // JS world ctor reads `Money` then `DenominationDigits` then calls `Bya()`
    // (ceil divide by 10^digits) to get the in-memory `Tb`; the raw XML attr
    // stays in base units until `Fr` rewrites it.
    if (out.denomination_digits > 0 && out.money > 0) {
        const double scale = std::pow(10.0, out.denomination_digits);
        const std::int64_t raw = out.money;
        out.money = static_cast<std::int64_t>(
            std::ceil(static_cast<double>(raw) / scale));
        out.money_raw_override = raw;
        out.money_override_internal = out.money;
    }
    // NOTE: there is no `GameClock` save attribute in the JS (the clock is
    // derived from `Date.now()` each boot, see `live_clock`). Nothing to read.

    // Bus mutes (JS `sc.ckb` L113759): `<CurrentUser><Sounds>/<Sound|Music>@Mute`.
    // where `a` is the CurrentUser node (`sc.Ju`, `Aa.save(sc.Ju.parent)`).
    if (pugi::xml_node cu = root.child("CurrentUser")) {
        if (pugi::xml_node snd_root = cu.child("Sounds")) {
            out.sound_muted =
                sf2::data::xml_attr_bool(snd_root.child("Sound"), "Mute", false);
            out.music_muted =
                sf2::data::xml_attr_bool(snd_root.child("Music"), "Mute", false);
        }
        // The persisted language (JS `Aa.load().st().attributes.get("Language")`
        // off 0x7d0b; `st()` = the first child = `<CurrentUser>`). Absent -> "".
        if (cu.attribute("Language")) out.language = cu.attribute("Language").value();

        // `<InputBind>` custom key map (JS `sc.vjb` L225: `this.bW=
        // a.A("InputBind"); sc.OD.Tqb(); this.bW==null ? a.appendChild(
        // "InputBind") : sc.OD.load(this.bW)`). `Tqb` re-seeds `Af.oUa`; each
        // `<... Name="action" Value="code">` row overrides it (`Af.load`
        // L113300). `Name` defaults -1 (skip), `Value` to `Af.errorCode` (-1).
        sf2::app::input_bind_reset();  // `Af.Tqb()` (L113188)
        out.input_bind.clear();
        if (pugi::xml_node ib = cu.child("InputBind")) {
            out.input_bind_present = true;
            for (pugi::xml_node row : ib.children()) {
                const pugi::xml_attribute n = row.attribute("Name");
                if (!n) continue;
                int action = -1;
                try {
                    action = std::stoi(n.value());
                } catch (const std::exception&) {
                    continue;
                }
                if (action == -1) continue;  // `u.I(attr,-1)` miss
                const int code = sf2::data::xml_attr_int(row, "Value", -1);
                out.input_bind[action] = code;             // `rN.set(d,c)`
                sf2::app::input_bind_override(action, code);  // `Af.load`
            }
        }
    }

    // The owned items (JS `$g.parse` reads the Warrior <Items> children).
    out.items.clear();
    for (pugi::xml_node item : warrior.child("Items").children("Item")) {
        WarriorSave::OwnedItem oi;
        if (item.attribute("Name")) oi.name = item.attribute("Name").value();
        oi.count = sf2::data::xml_attr_int(item, "Count", 1);
        oi.equipped = sf2::data::xml_attr_bool(item, "Equipped", false);
        oi.upgrade_level = sf2::data::xml_attr_int(item, "UpgradeLevel", 0);
        if (item.attribute("AcquireType")) oi.acquire_type = item.attribute("AcquireType").value();
        oi.delivery_upgrade_level = item.attribute("DeliveryUpgradeLevel")
                                        ? item.attribute("DeliveryUpgradeLevel").as_int(-1)
                                        : -1;
        // JS `zf.oqb` L40837: `f = xb(a.attributes.get("DeliveryTime"))` —
        // default 0, the `Bh` the `Bma` sweep and `?Purchase[].Timeout` use.
        oi.delivery_time = item.attribute("DeliveryTime")
                               ? item.attribute("DeliveryTime").as_llong()
                               : 0;
        // `<Enchantments>` rows (JS item `aJa` via `Kia`, `xe.Qd` L692882):
        // each `<Perk Name>` + its `<Set>` override attrs. Mirrors the
        // `<Perks>` read just above. `<Set>` attr values are raw expressions
        // (`?RandomAspect[-30,30]`), so they are kept verbatim, in order.
        for (pugi::xml_node enc : item.child("Enchantments").children("Perk")) {
            WarriorSave::ItemEnchantment ie;
            if (enc.attribute("Name")) ie.name = enc.attribute("Name").value();
            if (enc.attribute("ItemType")) {
                const std::string it = enc.attribute("ItemType").value();
                std::size_t start = 0;
                for (;;) {  // `m.addRange(b.g2, c.split("|"))`
                    const std::size_t bar = it.find('|', start);
                    if (bar == std::string::npos) {
                        ie.item_types.push_back(it.substr(start));
                        break;
                    }
                    ie.item_types.push_back(it.substr(start, bar - start));
                    start = bar + 1;
                }
            }
            for (const pugi::xml_attribute a : enc.child("Set").attributes()) {
                ie.sets.push_back({a.name(), a.value()});
            }
            if (!ie.name.empty()) {
                // [FIX runaway `<Enchantments>`] The save held 1 048 576 rows of
                // the SAME perk on one item (51 MB file): every `load()` parsed
                // them, every write kept them, and the shop's per-frame
                // `load()` dropped the game to 4 fps. The shipped content has at
                // most one row per perk name on an item (the `GivePerk
                // ApplyTo="Item"` path erases the old row first), so identical
                // rows are a duplicate artifact: drop them and cap the list.
                // Logged once per trim so a recurrence is visible.
                constexpr std::size_t kMaxEnchantments = 32;
                bool dup = false;
                for (const WarriorSave::ItemEnchantment& have : oi.enchantments) {
                    if (have.name != ie.name || have.sets.size() != ie.sets.size()) {
                        continue;
                    }
                    bool same = true;
                    for (std::size_t si = 0; si < have.sets.size(); ++si) {
                        if (have.sets[si].key != ie.sets[si].key ||
                            have.sets[si].value != ie.sets[si].value) {
                            same = false;
                            break;
                        }
                    }
                    if (same) {
                        dup = true;
                        break;
                    }
                }
                if (dup) {
                    ++g_trimmed_enchantments;
                } else if (oi.enchantments.size() >= kMaxEnchantments) {
                    ++g_dropped_enchantments;
                } else {
                    oi.enchantments.push_back(std::move(ie));
                }
            }
        }
        out.items.push_back(std::move(oi));
    }

    // Shop locks (JS `p.o.R$`, ctor L124103; the `sc` parse L126188 walks
    // every `<Shop>` child's `Name` -> `vq(name)` -> `R$.add`). The writer
    // emits `<Shop><Lock Name="...">`.
    out.shop_locks.clear();
    for (pugi::xml_node lock : warrior.child("Shop").children("Lock")) {
        if (lock.attribute("Name")) {
            out.shop_locks.push_back(lock.attribute("Name").value());
        }
    }

    // Battle records (JS `iF`): `<Battles><Battle Name="...">` presence.
    out.battles.clear();
    for (pugi::xml_node b : warrior.child("Battles").children("Battle")) {
        if (b.attribute("Name")) out.battles.push_back(b.attribute("Name").value());
    }

    // Battle progress records (JS `hl`): split Name "ZONE|BATTLE|" and read
    // the Locked/Hidden flags that drive `Qr.lla` (L2094) visibility.
    out.battle_records.clear();
    for (pugi::xml_node b : warrior.child("Battles").children("Battle")) {
        WarriorSave::BattleRecord r;
        const std::string raw = b.attribute("Name").value();
        const std::size_t p1 = raw.find('|');
        if (p1 == std::string::npos) {
            r.name = raw;
        } else {
            r.zone = raw.substr(0, p1);
            const std::size_t p2 = raw.find('|', p1 + 1);
            r.name = raw.substr(p1 + 1, p2 == std::string::npos ? std::string::npos
                                                                : p2 - (p1 + 1));
        }
        if (r.name.empty()) continue;
        r.has_locked = b.attribute("Locked") != nullptr;
        r.has_hidden = b.attribute("Hidden") != nullptr;
        r.has_replay = b.attribute("ReplayCount") != nullptr;
        r.locked = sf2::data::xml_attr_bool(b, "Locked", false);
        r.hidden = sf2::data::xml_attr_bool(b, "Hidden", false);
        r.replay_count = sf2::data::xml_attr_int(b, "ReplayCount", 0);
        // `hl` (L140070) optional attrs. `RandomGroupSeed`/`RandomRuleSeed`
        // presence is the JS `UV`/`VV` (`!Xa(attr)`) test; `EndTime` is
        // `xb(attr,-1)`; `Fight` is `!Xa(attr)` (`Sqa`).
        if (const pugi::xml_attribute a = b.attribute("RandomGroupSeed")) {
            r.has_random_group_seed = true;
            r.random_group_seed = a.as_int(0);
        }
        if (const pugi::xml_attribute a = b.attribute("RandomRuleSeed")) {
            r.has_random_rule_seed = true;
            r.random_rule_seed = a.as_int(0);
        }
        if (const pugi::xml_attribute a = b.attribute("EndTime")) {
            r.has_end_time = true;
            r.end_time = a.as_int(-1);
        }
        r.fight = b.attribute("Fight") != nullptr;
        out.battle_records.push_back(std::move(r));
    }

    // Fight records (JS `yc` = `il`, L141476): `<Fights><Fight .../></Fights>`.
    // Identity = `IDS` (`il.Atb` L143548), and the ctor (L141476) guarantees
    // `CompletedCount`/`LossCount`/`EclipseCompletedCount`/`EclipseLossCount`/
    // `StoryCount`/`CompletedTime`/`TimeLeft`/`RandomizeTimeLeft`/`Level`.
    // The win/loss/level writers are `Fab`/`Lab`/`xL` (L143548); `Pz` (L143548)
    // is the `TimeLeft` attr the `?Fight.Timestamp` query reads (L498369).
    out.fights.clear();
    for (pugi::xml_node f : warrior.child("Fights").children("Fight")) {
        WarriorSave::FightWins fw;
        if (f.attribute("IDS")) fw.name = f.attribute("IDS").value();
        fw.wins = sf2::data::xml_attr_int(f, "CompletedCount", 0);
        fw.losses = sf2::data::xml_attr_int(f, "LossCount", 0);
        fw.eclipse_completed =
            sf2::data::xml_attr_int(f, "EclipseCompletedCount", 0);
        fw.eclipse_loss = sf2::data::xml_attr_int(f, "EclipseLossCount", 0);
        fw.story_count = sf2::data::xml_attr_int(f, "StoryCount", 0);
        fw.completed_time = sf2::data::xml_attr_int(f, "CompletedTime", 0);
        fw.time_left = sf2::data::xml_attr_int(f, "TimeLeft", 0);
        fw.randomize_time_left =
            sf2::data::xml_attr_int(f, "RandomizeTimeLeft", 0);
        fw.level = sf2::data::xml_attr_int(f, "Level", 0);
        // `ID` (il ctor L141476 force-materializes it, default "-1").
        fw.id = sf2::data::xml_attr_int(f, "ID", -1);
        // `RandomGroupSeed`/`RandomRuleSeed` (`il.fv`/`il.Qm`, default 0;
        // written only by `vla`/`wla`). Presence mirrors the JS `Xa` test.
        if (const pugi::xml_attribute a = f.attribute("RandomGroupSeed")) {
            fw.has_random_group_seed = true;
            fw.random_group_seed = a.as_int(0);
        }
        if (const pugi::xml_attribute a = f.attribute("RandomRuleSeed")) {
            fw.has_random_rule_seed = true;
            fw.random_rule_seed = a.as_int(0);
        }
        out.fights.push_back(std::move(fw));
    }

    // Quests + variables (JS `kF`/`rv`). Absent in the seed -> empty.
    // The quest list is the NESTED `<Quests><Quests>` (sc parse L126400:
    // `a.A("Quests").A("Quests")`), and each `<Quest>` carries `Name` +
    // `FileName` (`Et` ctor L144813); there is no `State` attribute.
    out.quests.clear();
    out.variables.clear();
    if (pugi::xml_node quests = warrior.child("Quests")) {
        for (pugi::xml_node q : quests.child("Quests").children("Quest")) {
            WarriorSave::QuestState qs;
            if (q.attribute("Name")) qs.name = q.attribute("Name").value();
            if (q.attribute("FileName")) qs.file_name = q.attribute("FileName").value();
            // `Et.parameters` (`fl`, L144813): `ScreenIndex`/`ChekPointIndex`.
            if (pugi::xml_node qp = q.child("QuestParameters")) {
                qs.has_parameters = true;  // `Et` ctor: `A("QuestParameters")!=null`
                try {
                    if (qp.attribute("ScreenIndex"))
                        qs.screen_index = std::stoi(qp.attribute("ScreenIndex").value());
                    if (qp.attribute("ChekPointIndex"))
                        qs.checkpoint_index =
                            std::stoi(qp.attribute("ChekPointIndex").value());
                } catch (const std::exception&) {
                }
            }
            out.quests.push_back(std::move(qs));
        }
        if (pugi::xml_node vars = quests.child("Variables")) {
            for (pugi::xml_node v : vars.children("Variable")) {
                if (v.attribute("Name")) {
                    const std::string name = v.attribute("Name").value();
                    const std::string val =
                        v.attribute("Value") ? v.attribute("Value").value() : "";
                    // `wkb` (L132880) stores `"_" + Name`; the port also keeps
                    // the raw name so its unprefixed readers still resolve.
                    out.variables[WarriorSave::variable_key_for(name)] = val;
                    out.variables[name] = val;
                }
            }
        }
    }

    // MapFocus (`ys` attr; absent in seed -> ""). JS `m5` persists `hb.jCa()`
    // = `zone|battle` (the fight index is dropped): a seeded raw attr
    // `ZONE_1|BOSS_LYNX|1` loads and re-saves as `ZONE_1|BOSS_LYNX`.
    out.map_focus.clear();
    if (warrior.attribute("MapFocus")) {
        std::string mf = warrior.attribute("MapFocus").value();
        const std::size_t p1 = mf.find('|');
        const std::size_t p2 =
            p1 == std::string::npos ? std::string::npos : mf.find('|', p1 + 1);
        if (p2 != std::string::npos) mf.resize(p2);
        out.map_focus = std::move(mf);
    }

    // Currencies (`pG`): ATTRIBUTES on `<Currencies>` keyed by currency name
    // (`xf.Jia` L139448 reads `a.attributes.get(d.name)`); no child elements.
    out.currencies.clear();
    if (pugi::xml_node cur = warrior.child("Currencies")) {
        for (pugi::xml_attribute a : cur.attributes()) {
            try {
                out.currencies[a.name()] = std::stoi(a.value());
            } catch (const std::exception&) {
            }
        }
    }

    // Resistances (`Pw`): ATTRS on <Resistances> (`Resistance_2="0"`).
    out.resistances.clear();
    if (pugi::xml_node res = warrior.child("Resistances")) {
        for (pugi::xml_attribute a : res.attributes()) {
            try {
                out.resistances[a.name()] = std::stoi(a.value());
            } catch (const std::exception&) {
            }
        }
    }

    // Perk progression (`Bt.KS`/`Ht.parse` L1327): `<PerkHistory><Level
    // Perk="NAME" Value="N"/>`.
    out.perk_history.clear();
    for (pugi::xml_node lvl : warrior.child("PerkHistory").children("Level")) {
        WarriorSave::PerkLevel pl;
        if (lvl.attribute("Perk")) pl.name = lvl.attribute("Perk").value();
        pl.level = sf2::data::xml_attr_int(lvl, "Value", 0);
        if (!pl.name.empty()) out.perk_history.push_back(std::move(pl));
    }

    // Perk unlock/upgrade records (JS `Bt.jF`/`Ji` L284-285):
    // `<Perks><Perk Name=".." Level=".." UpgradeLevel="..">`.
    out.perks.clear();
    for (pugi::xml_node p : warrior.child("Perks").children("Perk")) {
        WarriorSave::PerkState ps;
        if (p.attribute("Name")) ps.name = p.attribute("Name").value();
        ps.level = sf2::data::xml_attr_int(p, "Level", 0);
        ps.upgrade_level = sf2::data::xml_attr_int(p, "UpgradeLevel", 0);
        // JS `Gt.$jb` (off 556432): read the row's `<Set>` attribute map.
        if (pugi::xml_node s = p.child("Set")) {
            for (pugi::xml_attribute a : s.attributes()) {
                ps.set[a.name()] = a.value();
            }
        }
        if (!ps.name.empty()) out.perks.push_back(std::move(ps));
    }

    // Achievement counters (`kl`/`yi.mC`, L1249/L294): `<Counters><Counter
    // Name=".." CurrentValue=".."/>`.
    out.counters.clear();
    for (pugi::xml_node c : warrior.child("Counters").children("Counter")) {
        WarriorSave::AchievementCounter ac;
        if (c.attribute("Name")) ac.name = c.attribute("Name").value();
        ac.value = sf2::data::xml_attr_int(c, "CurrentValue", 0);
        if (!ac.name.empty()) out.counters.push_back(std::move(ac));
    }

    // Achievement unlocks (`ll`/`yi.jO`, L1247/L294): `<Achievements>
    // <Achievement Name=".." ObtainedReward=".."/>`.
    out.achievement_unlocks.clear();
    for (pugi::xml_node a : warrior.child("Achievements").children("Achievement")) {
        WarriorSave::AchievementUnlock au;
        if (a.attribute("Name")) au.name = a.attribute("Name").value();
        au.obtained_reward = sf2::data::xml_attr_bool(a, "ObtainedReward", false);
        if (!au.name.empty()) out.achievement_unlocks.push_back(std::move(au));
    }

    // "New move" trick list (JS `Bt.lsa`, L250: `this.lsa = a.A("OpenTricks");
    // this.lsa != null && for each child -> this.Nua(name, false)`). `Nua`
    // (L268) pushes `Bt.NN` and flips `aE` on the matching `Ru` catalog
    // entry; `Bt.sCa` (L256) - the profile tab 1 badge - counts the current
    // weapon's `v.uQ()` (L1218) entries with `aE`. Absent in the seed -> 0.
    out.open_tricks.clear();
    for (pugi::xml_node t : warrior.child("OpenTricks").children("Trick")) {
        if (t.attribute("Name")) {
            const std::string n = t.attribute("Name").value();
            if (!n.empty()) out.open_tricks.push_back(n);
        }
    }

    // "New item" list (JS `Bt.Gjb` L269: `a = this.ga.A("CounterItems")` ->
    // `a.A("Items")` -> each `<Item Name>` -> `p.items.$b(name)` ->
    // `b.gU == 0 && b.Ir(true)`). `Bt.vCa` (L256) - the profile tab 3 badge -
    // counts the owned `I.Vr` (Seal) rows with `pd() > 0` and `ib.yj`.
    // Absent in the seed -> 0.
    out.counter_items.clear();
    for (pugi::xml_node i : warrior.child("CounterItems").child("Items").children("Item")) {
        if (i.attribute("Name")) {
            const std::string n = i.attribute("Name").value();
            if (!n.empty()) out.counter_items.push_back(n);
        }
    }

    // Session settings (JS `jfa` L256 / `Aka` L264): `<SessionSettings>
    // <Disciple Value="0|1"/>` (`Y0` L271) + `<ShowDojoDisciple Value="0|1"/>`
    // (`g$a` L271). Absent in the seed -> both default 0.
    out.disciple = false;
    out.show_dojo_disciple = false;
    out.session_settings.clear();
    if (pugi::xml_node ss = warrior.child("SessionSettings")) {
        if (pugi::xml_node d = ss.child("Disciple")) {
            out.disciple = sf2::data::xml_attr_int(d, "Value", 0) > 0;
        }
        if (pugi::xml_node s = ss.child("ShowDojoDisciple")) {
            out.show_dojo_disciple = sf2::data::xml_attr_int(s, "Value", 0) > 0;
        }
        // `xLa` L133949 generic rows: keep every child's raw `Value` so an
        // unknown `<Name Value>` written by a `SetSessionSettings` action
        // round-trips.
        for (pugi::xml_node c : ss.children()) {
            if (c.type() != pugi::node_element) continue;
            out.session_settings[c.name()] = c.attribute("Value").as_string("");
        }
    }
    // `p.o.ga.set("Avatar", a)` (JS `Fn`/`Fka` -> `Cr` L78838): the player
    // avatar name on the `<Warrior>` node; absent in the seed -> "".
    out.avatar = warrior.attribute("Avatar").as_string("");

    // Delivery timers (`yl`/`Ct` under save `<Timers>`, L250; the timer
    // record `bh` L147227 writes/reads `<Timer Name EndTime>` — `bh.hi`
    // `set("EndTime",K.T(b))`, `bh.Qd` `xb(attributes.get("EndTime"))`).
    // Legacy native saves used a `Due` attribute; accepted as a fallback.
    out.timers.clear();
    if (pugi::xml_node timers = warrior.child("Timers")) {
        for (pugi::xml_node t : timers.children("Timer")) {
            if (!t.attribute("Name")) continue;
            const pugi::xml_attribute at =
                t.attribute("EndTime") ? t.attribute("EndTime") : t.attribute("Due");
            if (!at) continue;
            try {
                out.timers[t.attribute("Name").value()] = std::stoll(at.value());
            } catch (const std::exception&) {
            }
        }
    }

    // Shop offers (`xf.Ldb` L250522 reads `<Offers><Offer>`; `ox==0` with a
    // non-NotStarted/Unknown state becomes 1).
    out.offers.clear();
    if (pugi::xml_node offers = warrior.child("Offers")) {
        for (pugi::xml_node o : offers.children("Offer")) {
            WarriorSave::OfferSave rec;
            rec.name = o.attribute("Name").as_string("");
            if (rec.name.empty()) continue;
            rec.state = o.attribute("State").as_string("NotStarted");
            rec.purchase_time = o.attribute("PurchaseTime")
                                    ? std::atoll(o.attribute("PurchaseTime").value())
                                    : 0;
            rec.all_items_received =
                std::string(o.attribute("AllItemsRecieved").as_string("")) == "1" ||
                std::string(o.attribute("AllItemsRecieved").as_string("")) == "true";
            rec.start_count = o.attribute("StartCount")
                                  ? std::atoi(o.attribute("StartCount").value())
                                  : 0;
            if (rec.start_count == 0 && rec.state != "NotStarted" &&
                rec.state != "Unknown") {
                rec.start_count = 1;
            }
            out.offers.emplace(rec.name, std::move(rec));
        }
    }

    // Map buttons (`Vb.parse` L69689): preserve every `<Button>`'s raw
    // attributes in file order (existing seed offers carry ImagePath/Item).
    out.map_buttons.clear();
    if (pugi::xml_node mbs = warrior.child("MapButtons")) {
        for (pugi::xml_node btn : mbs.children("Button")) {
            WarriorSave::MapButton mb;
            for (pugi::xml_attribute at : btn.attributes()) {
                mb.attrs.emplace_back(at.name(), at.value());
            }
            out.map_buttons.push_back(std::move(mb));
        }
    }

    // Seed the live `p.Dc` on the FIRST load only (a later `load` must not
    // rewind the tick-advanced clock). The JS RE-DERIVES `p.Dc` from
    // `Date.now()` every boot (`Hb.khb` L2351 -> `N$=ed.rfa()` with
    // `ed.axb=0`); it is never persisted. So seed from the wall clock — a
    // fresh/template save and a resumed save both start at real epoch.
    if (WarriorSave::live_clock() <= 0.0) {
        WarriorSave::live_clock() = static_cast<double>(WarriorSave::wall_now());
    }
    return out;
}

}  // namespace

WarriorSave SaveSystem::load() {
    const std::string path = has_save() ? save_path_ : default_path_;
    // [perf] Parse once per (path, size, mtime). Call sites do
    // `WarriorSave w = app.save().load();` several times per frame (the shop
    // alone loads 2-3x), and each call used to read + parse the whole
    // document: with a 51 MB save that was ~200 ms per call and the game sat at
    // 4 fps ("0 fps" in the player's words). The copy below is a struct copy;
    // it is cheap once the parse is cached and the enchantment list is capped.
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    int64_t mtime = 0;
    {
        std::error_code tec;
        const auto ft = std::filesystem::last_write_time(path, tec);
        if (!tec) mtime = static_cast<int64_t>(ft.time_since_epoch().count());
    }
    if (!cache_.valid || cache_.path != path || cache_.size != size ||
        cache_.mtime != mtime || !cache_.value) {
        // Dual-format boot read: plain XML starts with `<` (after whitespace);
        // otherwise it is an SF2User envelope (base64+zstd).
        std::string text = read_file_text(path);
        const std::size_t first = text.find_first_not_of(" \t\r\n");
        if (first != std::string::npos && text[first] != '<') {
            text = envelope_decode(text);
        }
        g_trimmed_enchantments = 0;
        g_dropped_enchantments = 0;
        cache_.value = std::make_shared<WarriorSave>(parse_save_text(text, path));
        cache_.path = path;
        cache_.size = size;
        cache_.mtime = mtime;
        cache_.valid = true;
        if (g_trimmed_enchantments != 0 || g_dropped_enchantments != 0) {
            std::fprintf(stdout,
                         "[save] enchantment rows trimmed on load: %zu duplicate, "
                         "%zu over the per-item cap (%zu bytes on disk)\n",
                         g_trimmed_enchantments, g_dropped_enchantments,
                         static_cast<std::size_t>(size));
            std::fflush(stdout);
            // Repair the FILE too: the trimmed list lives in `cache_.value`,
            // but until it is written the 51 MB document (1M duplicate rows)
            // stays on disk and every writer re-serializes it. One write here
            // makes the file small for good. NOTE: `save()` resets `cache_`,
            // so pass a COPY (passing `*cache_.value` would dangle inside it).
            if (has_save()) {
                WarriorSave trimmed = *cache_.value;
                save(trimmed);
                // `save()` resets the cache (the file changed) - re-seat it with
                // exactly what was written, otherwise the `return *cache_.value`
                // below dereferences a cleared shared_ptr (0xC0000005).
                cache_.value = std::make_shared<WarriorSave>(std::move(trimmed));
                std::error_code rec;
                const std::uintmax_t nsize = std::filesystem::file_size(path, rec);
                int64_t nmt = 0;
                {
                    std::error_code tec;
                    const auto ft = std::filesystem::last_write_time(path, tec);
                    if (!tec) nmt = static_cast<int64_t>(ft.time_since_epoch().count());
                }
                cache_.path = path;
                cache_.size = nsize;
                cache_.mtime = nmt;
                cache_.valid = true;
                std::fprintf(stdout,
                             "[save] trimmed save rewritten: %zu bytes on disk\n",
                             static_cast<std::size_t>(nsize));
                std::fflush(stdout);
            }
        }
    }
    return *cache_.value;
}

std::int64_t WarriorSave::wall_now() {
    return static_cast<std::int64_t>(std::time(nullptr));
}

// The live `p.Dc` backing store (see `WarriorSave::live_clock`). A process
// singleton: seeded at the first `load`, advanced by the app tick.
double& WarriorSave::live_clock() {
    static double c = 0.0;
    return c;
}

// JS `Oqb` (L181): `p.o.EB.A("Root").A("Versions").A("DataVersion")
// .set("Value", a); p.o.save(!0)`. Reads the current document (save or
// template), sets the ROOT `<Versions><DataVersion Value>`, and writes the
// whole document back (plain XML, like every other port save).
void SaveSystem::set_data_version(const std::string& value) {
    const std::string src_path = has_save() ? save_path_ : default_path_;
    sf2::data::xml_doc doc;
    doc.parse(read_file_text(src_path));
    pugi::xml_node root = doc.root().first_child();
    if (root == nullptr || std::string(root.name()) != "Root") {
        throw std::runtime_error(
            "SaveSystem: cannot set DataVersion - root element missing");
    }
    pugi::xml_node versions = root.child("Versions");
    if (!versions) versions = root.append_child("Versions");
    pugi::xml_node dv = versions.child("DataVersion");
    if (!dv) dv = versions.append_child("DataVersion");
    dv.attribute("Value").set_value(value.c_str());
    std::ostringstream oss;
    doc.save(oss, "\t", pugi::format_default, pugi::encoding_auto);
    write_file_text(save_path_, oss.str());
}

std::string SaveSystem::data_version() {
    const std::string src_path = has_save() ? save_path_ : default_path_;
    sf2::data::xml_doc doc;
    doc.parse(read_file_text(src_path));
    const pugi::xml_node root = doc.root().first_child();
    if (root == nullptr || std::string(root.name()) != "Root") return std::string();
    const pugi::xml_node versions = root.child("Versions");
    if (!versions) return std::string();
    const pugi::xml_node dv = versions.child("DataVersion");
    if (!dv) return std::string();
    const pugi::xml_attribute v = dv.attribute("Value");
    return v ? std::string(v.value()) : std::string();
}

// JS `Aa.load().st().attributes.get("Language")` (off 0x7d0b): `st()` is the
// document's first child (`<CurrentUser>`). Empty when no save / absent.
std::string SaveSystem::save_language() {
    if (!has_save()) return std::string();
    sf2::data::xml_doc doc;
    doc.parse(read_file_text(save_path_));
    const pugi::xml_node root = doc.root().first_child();
    if (root == nullptr || std::string(root.name()) != "Root") return std::string();
    const pugi::xml_node cu = root.child("CurrentUser");
    if (!cu) return std::string();
    const pugi::xml_attribute a = cu.attribute("Language");
    return a ? std::string(a.value()) : std::string();
}

void SaveSystem::save(const WarriorSave& w) {
    // Load the current document (the save, or the template when none yet),
    // patch the Warrior attributes, and write back. This preserves the
    // full users.xml structure (Items/Battles/Versions/...) exactly like
    // the game's `Aa.save` (which re-serializes the whole Rb document).
    const std::string src_path = has_save() ? save_path_ : default_path_;
    sf2::data::xml_doc doc;
    doc.parse(read_file_text(src_path));

    const pugi::xml_node root = doc.root().first_child();
    if (root == nullptr || std::string(root.name()) != "Root") {
        throw std::runtime_error("SaveSystem: cannot save — root element missing");
    }
    pugi::xml_node warrior = find_warrior(root);
    if (!warrior) {
        throw std::runtime_error("SaveSystem: cannot save — no <Warrior>");
    }

    {
        pugi::xml_attribute m = warrior.attribute("Money");
        if (!m) m = warrior.append_attribute("Money");
        if (w.money_raw_override >= 0 && w.money == w.money_override_internal) {
            m.set_value(w.money_raw_override);
        } else {
            long long scale = 1;
            for (int i = 0; i < w.denomination_digits && scale < 1000000000000LL; ++i) {
                scale *= 10;
            }
            m.set_value(w.money * scale);
        }
    }
    // `IMa` (L127907) writes `PaidMoney` via `hL`; the seed carries no attr, so
    // append only when the field is set (a present-but-zero attr is preserved).
    {
        pugi::xml_attribute pm = warrior.attribute("PaidMoney");
        if (pm || w.paid_money != 0) {
            if (!pm) pm = warrior.append_attribute("PaidMoney");
            pm.set_value(w.paid_money);
        }
    }
    warrior.attribute("Bonus").set_value(w.bonus);
    warrior.attribute("Strength").set_value(w.strength);
    warrior.attribute("Stamina").set_value(w.stamina);
    warrior.attribute("Level").set_value(w.level);
    warrior.attribute("Experience").set_value(w.experience);
    warrior.attribute("Power").set_value(w.power);
    // `F5(a){this.$N=a;this.hL("PowerSyncTime",a)}` (L128868) via `Cr` ->
    // `this.ga.set(a,b); this.save()` (L78838).
    warrior.attribute("PowerSyncTime").set_value(w.power_sync_time);
    warrior.attribute("Armor").set_value(w.armor.c_str());
    warrior.attribute("Helm").set_value(w.helm.c_str());
    warrior.attribute("Weapon").set_value(w.weapon.c_str());
    warrior.attribute("Ranged").set_value(w.ranged.c_str());
    warrior.attribute("Magic").set_value(w.magic.c_str());
    warrior.attribute("Tutorial").set_value(w.tutorial.c_str());
    warrior.attribute("Tactic").set_value(w.tactic.c_str());
    warrior.attribute("CurrentZone").set_value(w.current_zone.c_str());
    warrior.attribute("ShowUpgrades").set_value(w.show_upgrades ? "1" : "0");
    // `On` (`EDenomination`): `nF("DenominationDigits", kq)` + `Cr("CoinIcon")`.
    // Both are written only when the corresponding action runs; the seed
    // carries neither attr, and the JS's own save therefore has neither.
    // Materializing them unconditionally was an invention (see `mtb` L10274 /
    // `xtb` L10257).
    {
        pugi::xml_attribute dd = warrior.attribute("DenominationDigits");
        if (dd || w.denomination_digits != 0) {
            if (!dd) dd = warrior.append_attribute("DenominationDigits");
            dd.set_value(w.denomination_digits);
        }
        // `mtb(a)` (L10274): `this.Cr("CoinIcon", this.Vf)` — written ONLY
        // when the coin icon is set. The seed carries no attr and `mtb` never
        // runs at boot, so the JS's own save has NO `CoinIcon`; materializing
        // an empty one is an invention.
        pugi::xml_attribute ci = warrior.attribute("CoinIcon");
        if (ci || !w.coin_icon.empty()) {
            if (!ci) ci = warrior.append_attribute("CoinIcon");
            ci.set_value(w.coin_icon.c_str());
        }
    }

    // Bus mutes (JS `sc.Gpb` L114249): `<Sounds>/<Sound|Music>@Mute` from `ta.$D`
    // (SFX bus = `sound_muted`, `lb.Mz()`) / `ta.ZD` (music bus, `lb.Lz()`).
    if (pugi::xml_node cu = root.child("CurrentUser")) {
        pugi::xml_node snd_root = cu.child("Sounds");
        if (!snd_root) snd_root = cu.append_child("Sounds");
        pugi::xml_node snd = snd_root.child("Sound");
        if (!snd) snd = snd_root.append_child("Sound");
        snd.attribute("Mute").set_value(w.sound_muted ? "1" : "0");
        pugi::xml_node mus = snd_root.child("Music");
        if (!mus) mus = snd_root.append_child("Music");
        mus.attribute("Mute").set_value(w.music_muted ? "1" : "0");

        // The persisted language (JS `sc.oF` off 0x1bdda: `G.Rq()!="en" ?
        // this.Ju.set("Language", G.Rq()) : this.Ju.removeAttribute("Language")`
        // — this.Ju = `<CurrentUser>`, saved via `Aa.save(this.Ju.parent)`).
        // A native reconstructed `WarriorSave{}` (not via `load`) leaves
        // `language` empty; keep any existing attribute then so a partial save
        // cannot silently wipe the persisted language.
        if (w.language == "en") {
            cu.remove_attribute("Language");
        } else if (!w.language.empty()) {
            pugi::xml_attribute la = cu.attribute("Language");
            if (!la) la = cu.append_attribute("Language");
            la.set_value(w.language.c_str());
        }

        // `<InputBind>` (JS `sc.vjb` L225): the `sc` ctor ALWAYS materializes
        // the node (`this.bW==null ? a.appendChild("InputBind")`), so `Aa.save`
        // re-serializes it. There is no JS remap writer (`Af` carries only
        // get/Tqb/load), so any existing rows are preserved and an absent node
        // becomes empty here.
        if (!cu.child("InputBind")) cu.append_child("InputBind");
    }

    // The owned items (JS `$g` + `Aa.save`): replace the <Items> children.
    // The template always has an <Items> element (the Warrior's equipped
    // Body/Head/Fists/NoRanged/NoMagic); append missing items, patch
    // Count/Equipped on the ones already present. Collect the children into
    // a stable vector first — pugixml's range iterator skips every other
    // node when remove_child is called mid-iteration, so a live loop leaks
    // items across saves (accumulating duplicates).
    pugi::xml_node items = warrior.child("Items");
    if (!items) {
        items = warrior.append_child("Items");
    }
    // Patch the existing rows IN PLACE (match by `Name`) so every attribute
    // the JS never touches on an existing row survives `Aa.save` (the JS keeps
    // the LIVE document node and only writes the attributes it tracks:
    // `lk`/`zF`/`UT`/`Np`/`gla`, L52489-52527). A genuinely new item gets the
    // full JS-shaped row the oracle's own `Aa.save` output carries for the
    // post-tutorial seed: `[Name Count UpgradeLevel Equipped DeliveryTime
    // DeliveryUpgradeLevel AcquireType]`.
    std::vector<std::string> placed_items;
    for (const WarriorSave::OwnedItem& oi : w.items) {
        pugi::xml_node item;
        for (pugi::xml_node e : items.children("Item")) {
            if (oi.name == e.attribute("Name").value()) {
                item = e;
                break;
            }
        }
        if (!item) {
            item = items.append_child("Item");
            item.append_attribute("Name").set_value(oi.name.c_str());
            item.append_attribute("Count").set_value(oi.count);
            item.append_attribute("UpgradeLevel").set_value(oi.upgrade_level);
            item.append_attribute("Equipped").set_value(oi.equipped ? "1" : "0");
            item.append_attribute("DeliveryTime")
                .set_value(static_cast<long long>(oi.delivery_time));
            item.append_attribute("DeliveryUpgradeLevel")
                .set_value(oi.delivery_upgrade_level);
            item.append_attribute("AcquireType")
                .set_value(oi.acquire_type.c_str());
        } else {
            item.attribute("Count").set_value(oi.count);
            {
                pugi::xml_attribute a = item.attribute("UpgradeLevel");
                if (!a) a = item.append_attribute("UpgradeLevel");
                a.set_value(oi.upgrade_level);
            }
            item.attribute("Equipped").set_value(oi.equipped ? "1" : "0");
            // `gla` (`AcquireType`) — the JS writes the field whenever it is
            // set; "Item" is the parse default, so only a real change is
            // written onto a row that already carries the attribute.
            if (!item.attribute("AcquireType") || oi.acquire_type != "Item") {
                pugi::xml_attribute a = item.attribute("AcquireType");
                if (!a) a = item.append_attribute("AcquireType");
                a.set_value(oi.acquire_type.c_str());
            }
            // `UT` (`DeliveryUpgradeLevel`) — parse default -1 = unset.
            if (oi.delivery_upgrade_level >= 0) {
                pugi::xml_attribute a = item.attribute("DeliveryUpgradeLevel");
                if (!a) a = item.append_attribute("DeliveryUpgradeLevel");
                a.set_value(oi.delivery_upgrade_level);
            }
            // `zf.zF` (`DeliveryTime` = `Bh`): the pending-delivery deadline,
            // the store the JS `Bma` sweep and `?Purchase[].Timeout` read.
            if (oi.delivery_time != 0 || item.attribute("DeliveryTime")) {
                pugi::xml_attribute a = item.attribute("DeliveryTime");
                if (!a) a = item.append_attribute("DeliveryTime");
                a.set_value(static_cast<long long>(oi.delivery_time));
            }
        }
        placed_items.push_back(oi.name);
        // `<Enchantments>` (JS `xe` L692882; writer L646621 emits
        // `<Enchantments><Perk Name=".."><Set k="v"/>...</Perk>`). Materialize
        // the node only when the item carries enchantments (mirrors the lazy
        // `<Perks>`/`<PerkHistory>` rule above).
        if (!oi.enchantments.empty()) {
            // [FIX runaway `<Enchantments>`] REPLACE the node, do not append to
            // it: the old code appended the rows onto whatever the document
            // already carried, so a save never shrank and a duplicated list
            // grew on every write (his file: 1 048 576 identical rows on one
            // item, 51 MB, and the shop's per-frame `load()` sat at 4 fps).
            pugi::xml_node stale = item.child("Enchantments");
            while (stale) {
                item.remove_child(stale);
                stale = item.child("Enchantments");
            }
            pugi::xml_node enc = item.append_child("Enchantments");
            for (const WarriorSave::ItemEnchantment& ie : oi.enchantments) {
                pugi::xml_node p = enc.append_child("Perk");
                p.append_attribute("Name").set_value(ie.name.c_str());
                // JS writer emits `<Set>` only when `ll` is non-empty.
                if (!ie.sets.empty()) {
                    pugi::xml_node s = p.append_child("Set");
                    for (const WarriorSave::ItemEnchantment::SetAttr& kv : ie.sets) {
                        s.append_attribute(kv.key.c_str()).set_value(kv.value.c_str());
                    }
                }
            }
        } else {
            // The model carries none: drop any stale `<Enchantments>` so the
            // document matches the live list (JS writer only materializes it
            // when `ll` is non-empty).
            pugi::xml_node stale = item.child("Enchantments");
            while (stale) {
                item.remove_child(stale);
                stale = item.child("Enchantments");
            }
        }
    }
    // A row the model no longer carries is removed with it (the JS `$g` list
    // IS the document's `<Items>` list).
    {
        std::vector<pugi::xml_node> gone;
        for (pugi::xml_node e : items.children("Item")) {
            bool keep = false;
            const std::string nm = e.attribute("Name").value();
            for (const std::string& n : placed_items) {
                if (n == nm) {
                    keep = true;
                    break;
                }
            }
            if (!keep) gone.push_back(e);
        }
        for (const pugi::xml_node& g : gone) items.remove_child(g);
    }

    // Shop locks (`p.o.R$` -> `<Shop><Lock Name>`; `vq` L267 appends, `tnb`
    // L267 removes). Replace the `<Lock>` children; the `<Shop>` node is
    // created lazily (`vq` L267 `ga.A("Shop") ?? ga.appendChild("Shop")`).
    {
        pugi::xml_node shop = warrior.child("Shop");
        if (shop) {
            std::vector<pugi::xml_node> old;
            for (pugi::xml_node l : shop.children("Lock")) old.push_back(l);
            for (const pugi::xml_node& l : old) shop.remove_child(l);
        }
        if (!w.shop_locks.empty()) {
            if (!shop) shop = warrior.append_child("Shop");
            for (const std::string& n : w.shop_locks) {
                shop.append_child("Lock").append_attribute("Name").set_value(n.c_str());
            }
        }
    }

    // `FightIDS`: `Qtb`/`Cr("FightIDS", hb.toString())` writes the launched
    // fight triple. Keep absent when never set.
    {
        pugi::xml_attribute fids = warrior.attribute("FightIDS");
        if (fids || !w.fight_ids.empty()) {
            if (!fids) fids = warrior.append_attribute("FightIDS");
            fids.set_value(w.fight_ids.c_str());
        }
    }

    // MapFocus (`ys`): `m5` (L10283) writes `this.Cr("MapFocus", ..)` ONLY when
    // the focus actually changes. The seed carries no attr and `m5` never runs
    // at boot, so the JS's own save has NO `MapFocus`; materializing an empty
    // one is an invention.
    {
        pugi::xml_attribute mf = warrior.attribute("MapFocus");
        if (mf || !w.map_focus.empty()) {
            if (!mf) mf = warrior.append_attribute("MapFocus");
            mf.set_value(w.map_focus.c_str());
        }
    }

    // NOTE: the JS does NOT persist the game clock — there is no `GameClock`
    // save attribute; `p.Dc` is re-derived from `Date.now()` on every boot.
    // Nothing is written here.

    // Battles (`iF`): the JS keeps the LIVE `<Battle>` node, so any attribute
    // the record does not change (e.g. `Locked="0"`) survives `Aa.save`.
    // Patch the existing rows IN PLACE (match by `Name`); append only a
    // genuinely new battle. Recreating the list dropped `Locked` (divergence).
    {
        pugi::xml_node battles = warrior.child("Battles");
        if (!battles) battles = warrior.append_child("Battles");
        for (const std::string& name : w.battles) {
            bool found = false;
            for (pugi::xml_node b : battles.children("Battle")) {
                if (name == b.attribute("Name").value()) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                battles.append_child("Battle").append_attribute("Name").set_value(
                    name.c_str());
            }
        }
        {
            std::vector<pugi::xml_node> gone;
            for (pugi::xml_node b : battles.children("Battle")) {
                const std::string nm = b.attribute("Name").value();
                bool keep = false;
                for (const std::string& n : w.battles) {
                    if (n == nm) {
                        keep = true;
                        break;
                    }
                }
                if (!keep) gone.push_back(b);
            }
            for (const pugi::xml_node& g : gone) battles.remove_child(g);
        }
        // `hl` Locked/Hidden flags (L277-278): patch the matching row (the
        // Name list above already carries the zone-qualified "ZONE|BATTLE|").
        for (const WarriorSave::BattleRecord& r : w.battle_records) {
            const std::string raw =
                r.zone.empty() ? r.name : (r.zone + "|" + r.name + "|");
            pugi::xml_node node;
            for (pugi::xml_node b : battles.children("Battle")) {
                if (raw == b.attribute("Name").value()) {
                    node = b;
                    break;
                }
            }
            if (!node) {
                node = battles.append_child("Battle");
                node.append_attribute("Name").set_value(raw.c_str());
            }
            // Battle-record flags (`CMa` L11235 `set("Locked", zo?"1":"0")`,
            // `gx` L11245 `set("Hidden", d9?"1":"0")`). The JS keeps the LIVE
            // document node, so an attribute the record does NOT change is
            // never REMOVED (`Aa.save` re-serializes the document as-is) — the
            // oracle's own output keeps `Locked="0"` on an unlocked battle.
            // Write the flag when set; otherwise leave the attribute untouched
            // (the previous remove-when-off was a divergence).
            auto patch_flag = [&node](const char* key, bool on, bool present) {
                pugi::xml_attribute a = node.attribute(key);
                // JS `CMa`/`gx` materialize the attribute as "0"/"1" when a
                // setter runs; a loaded row that never ran a setter keeps it
                // absent. An existing attribute is always updated (clearing a
                // prior "1" writes "0").
                if (!present && !on && !a) return;
                if (!a) a = node.append_attribute(key);
                a.set_value(on ? "1" : "0");
            };
            patch_flag("Locked", r.locked, r.has_locked);
            patch_flag("Hidden", r.hidden, r.has_hidden);
            if (r.has_replay || r.replay_count > 0 ||
                node.attribute("ReplayCount") != nullptr) {
                pugi::xml_attribute a = node.attribute("ReplayCount");
                if (!a) a = node.append_attribute("ReplayCount");
                a.set_value(r.replay_count);
            }
            // `hl` optional attrs (L140070): presence-tracked seeds + EndTime,
            // and the boolean `Fight` marker (`hl.Sqa`). Same rule: patch when
            // set, never remove.
            const auto patch_opt_int =
                [&node](const char* key, bool present, int value) {
                    if (!present) return;
                    pugi::xml_attribute a = node.attribute(key);
                    if (!a) a = node.append_attribute(key);
                    a.set_value(value);
                };
            patch_opt_int("RandomGroupSeed", r.has_random_group_seed,
                          r.random_group_seed);
            patch_opt_int("RandomRuleSeed", r.has_random_rule_seed,
                          r.random_rule_seed);
            patch_opt_int("EndTime", r.has_end_time, r.end_time);
            if (r.fight) {
                pugi::xml_attribute fa = node.attribute("Fight");
                if (!fa) fa = node.append_attribute("Fight");
                fa.set_value("1");
            }
        }
    }

    // Fights (`yc` = `il`): replace the <Fight> children. Identity = `IDS`
    // (`il.Atb` L143548); the full ctor attr set (`il` L141476) is written so
    // the record round-trips the JS shape.
    {
        pugi::xml_node fights = warrior.child("Fights");
        if (!fights) fights = warrior.append_child("Fights");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node f : fights.children("Fight")) old.push_back(f);
        for (const pugi::xml_node& f : old) fights.remove_child(f);
        for (const WarriorSave::FightWins& fw : w.fights) {
            pugi::xml_node f = fights.append_child("Fight");
            f.append_attribute("IDS").set_value(fw.name.c_str());
            // `ID` (il ctor L141476 force-materializes it, default "-1").
            f.append_attribute("ID").set_value(fw.id);
            f.append_attribute("CompletedCount").set_value(fw.wins);
            f.append_attribute("LossCount").set_value(fw.losses);
            f.append_attribute("EclipseCompletedCount")
                .set_value(fw.eclipse_completed);
            f.append_attribute("EclipseLossCount").set_value(fw.eclipse_loss);
            f.append_attribute("StoryCount").set_value(fw.story_count);
            f.append_attribute("CompletedTime").set_value(fw.completed_time);
            f.append_attribute("TimeLeft").set_value(fw.time_left);
            f.append_attribute("RandomizeTimeLeft")
                .set_value(fw.randomize_time_left);
            f.append_attribute("Level").set_value(fw.level);
            // `il.vla`/`wla`: only materialize when the seed was set/present.
            if (fw.has_random_group_seed) {
                f.append_attribute("RandomGroupSeed").set_value(fw.random_group_seed);
            }
            if (fw.has_random_rule_seed) {
                f.append_attribute("RandomRuleSeed").set_value(fw.random_rule_seed);
            }
        }
    }

    // Quests + variables (`kF`/`rv`). The quest list is the NESTED
    // `<Quests><Quests><Quest Name FileName/></Quests>` (`WO` L132600:
    // `c.A("Quests") ?? c.appendChild("Quests")` then `appendChild("Quest")`,
    // setting `Name` + `FileName`); the variables stay direct children of the
    // outer `<Quests><Variables>` (`WA` L133404).
    {
        pugi::xml_node quests = warrior.child("Quests");
        if (!quests) quests = warrior.append_child("Quests");
        pugi::xml_node quest_list = quests.child("Quests");
        if (!quest_list) quest_list = quests.append_child("Quests");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node q : quest_list.children("Quest")) old.push_back(q);
        for (const pugi::xml_node& q : old) quest_list.remove_child(q);
        for (const WarriorSave::QuestState& qs : w.quests) {
            // JS `xf.xnb` drops every kF entry whose `parameters == null`
            // (quest completed via `clearParameters`, or a row loaded without
            // `<QuestParameters>`) before serializing the profile.
            if (!qs.has_parameters) continue;
            pugi::xml_node q = quest_list.append_child("Quest");
            q.append_attribute("Name").set_value(qs.name.c_str());
            q.append_attribute("FileName").set_value(qs.file_name.c_str());
            // `fl` (L114518): the `QuestParameters` row written by `Ln`
            // `Checkpoint` (`setParameters`). Present whenever `setParameters`
            // ran (`has_parameters`), even at 0/0 - the JS ctor force-defaults
            // both indices rather than omitting the node.
            {
                pugi::xml_node qp = q.append_child("QuestParameters");
                qp.append_attribute("ScreenIndex").set_value(qs.screen_index);
                qp.append_attribute("ChekPointIndex").set_value(qs.checkpoint_index);
                // The `fl` ctor (L9303-9329) force-materializes these children
                // the first time the node is touched, so the JS's own save
                // always carries them (the oracle artifact does). Omitting them
                // was a divergence.
                qp.append_child("FightResult")
                    .append_attribute("Name")
                    .set_value("");
                qp.append_child("RaidResult")
                    .append_attribute("Name")
                    .set_value("");
                qp.append_child("Fight").append_attribute("Name").set_value("");
                qp.append_child("LevelUp").append_attribute("Value").set_value("0");
                qp.append_child("PowerAmount")
                    .append_attribute("Value")
                    .set_value("0");
                qp.append_child("FightAvgFPS")
                    .append_attribute("Value")
                    .set_value("0");
            }
        }
        pugi::xml_node vars = quests.child("Variables");
        if (!vars) vars = quests.append_child("Variables");
        std::vector<pugi::xml_node> old_vars;
        for (pugi::xml_node v : vars.children("Variable")) old_vars.push_back(v);
        for (const pugi::xml_node& v : old_vars) vars.remove_child(v);
        // `WA` (L133404) writes the PUBLIC name (`c.set("Name", a)`), i.e. the
        // `rv` key without its leading `_`. The parse keeps both forms, so the
        // `_`-prefixed twin is skipped when the raw key is also present.
        for (const auto& kv : w.variables) {
            const std::string& key = kv.first;
            const bool prefixed = !key.empty() && key[0] == '_';
            // `WA` (L133404) writes the PUBLIC name (the `rv` key minus its
            // leading `_`). The parse keeps both forms, so a `_`-prefixed key
            // whose raw twin is present is already emitted by the twin.
            if (prefixed && w.variables.find(key.substr(1)) != w.variables.end()) {
                continue;
            }
            pugi::xml_node v = vars.append_child("Variable");
            v.append_attribute("Name").set_value(key.c_str());
            v.append_attribute("Value").set_value(kv.second.c_str());
        }
    }

    // Currencies (`pG`): counts are ATTRIBUTES on `<Currencies>` keyed by the
    // currency name (`GLa` L137813: `this.pG.set(a, "" + b)`).
    {
        pugi::xml_node cur = warrior.child("Currencies");
        if (!cur) cur = warrior.append_child("Currencies");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node c : cur.children("Currency")) old.push_back(c);
        for (const pugi::xml_node& c : old) cur.remove_child(c);
        for (const auto& kv : w.currencies) {
            pugi::xml_attribute a = cur.attribute(kv.first.c_str());
            if (!a) a = cur.append_attribute(kv.first.c_str());
            a.set_value(kv.second);
        }
    }

    // Resistances (`Pw`): attributes on <Resistances>.
    {
        pugi::xml_node res = warrior.child("Resistances");
        if (!res) res = warrior.append_child("Resistances");
        for (const auto& kv : w.resistances) {
            pugi::xml_attribute a = res.attribute(kv.first.c_str());
            if (!a) a = res.append_attribute(kv.first.c_str());
            a.set_value(kv.second);
        }
    }

    // Delivery timers (`yl` under `<Timers>`): rewrite rows.
    {
        pugi::xml_node timers = warrior.child("Timers");
        if (!timers) timers = warrior.append_child("Timers");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node t : timers.children("Timer")) old.push_back(t);
        for (const pugi::xml_node& t : old) timers.remove_child(t);
        for (const auto& kv : w.timers) {
            pugi::xml_node t = timers.append_child("Timer");
            t.append_attribute("Name").set_value(kv.first.c_str());
            // `bh.hi` (L147227): `set("EndTime", K.T(b))`.
            t.append_attribute("EndTime").set_value(kv.second);
        }
    }

    // Shop offers (`xf.Wyb` L250900): clear `<Offers>` and rewrite rows sorted
    // by name, skipping `NotStarted`. Optional attrs only when set.
    {
        pugi::xml_node offers = warrior.child("Offers");
        if (!offers) offers = warrior.append_child("Offers");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node o : offers.children("Offer")) old.push_back(o);
        for (const pugi::xml_node& o : old) offers.remove_child(o);
        for (const auto& kv : w.offers) {
            const WarriorSave::OfferSave& rec = kv.second;
            if (rec.name.empty() || rec.state == "NotStarted") continue;
            pugi::xml_node o = offers.append_child("Offer");
            o.append_attribute("Name").set_value(rec.name.c_str());
            o.append_attribute("State").set_value(rec.state.c_str());
            if (rec.purchase_time > 0) {
                o.append_attribute("PurchaseTime").set_value(rec.purchase_time);
            }
            if (rec.all_items_received) {
                o.append_attribute("AllItemsRecieved").set_value("1");
            }
            if (rec.start_count > 0) {
                o.append_attribute("StartCount").set_value(rec.start_count);
            }
        }
    }

    // Map buttons (`Vb.Ipb` L69736 / `enb` L69763): rewrite `<MapButtons>`
    // children from the parsed + action-mutated list, preserving attr order
    // for existing rows and JS `Ipb` append order for new ShowMapButton rows.
    {
        pugi::xml_node mbs = warrior.child("MapButtons");
        if (!mbs && !w.map_buttons.empty()) mbs = warrior.append_child("MapButtons");
        if (mbs) {
            std::vector<pugi::xml_node> old;
            for (pugi::xml_node b : mbs.children("Button")) old.push_back(b);
            for (const pugi::xml_node& b : old) mbs.remove_child(b);
            for (const WarriorSave::MapButton& mb : w.map_buttons) {
                pugi::xml_node b = mbs.append_child("Button");
                for (const auto& kv : mb.attrs) {
                    b.append_attribute(kv.first.c_str()).set_value(kv.second.c_str());
                }
            }
        }
    }

    // Perk progression (`Bt.Epb` L307 appends a <Level> per perk level):
    // rewrite <PerkHistory> (create only when there is something to hold —
    // `Bt.parse` appends it lazily via `Epb`).
    {
        pugi::xml_node ph = warrior.child("PerkHistory");
        if (!ph && !w.perk_history.empty()) ph = warrior.append_child("PerkHistory");
        if (ph) {
            std::vector<pugi::xml_node> old;
            for (pugi::xml_node l : ph.children("Level")) old.push_back(l);
            for (const pugi::xml_node& l : old) ph.remove_child(l);
            for (const WarriorSave::PerkLevel& pl : w.perk_history) {
                pugi::xml_node l = ph.append_child("Level");
                l.append_attribute("Perk").set_value(pl.name.c_str());
                l.append_attribute("Value").set_value(pl.level);
            }
        }
    }

    // Perk unlock/upgrade records (JS `Bt.parse` L305 / `Ji` L284): rewrite
    // `<Perks><Perk Name Level UpgradeLevel>`. Materialize only when there
    // is something to hold (same lazy rule as `<PerkHistory>`).
    {
        pugi::xml_node pk = warrior.child("Perks");
        if (!pk && !w.perks.empty()) pk = warrior.append_child("Perks");
        if (pk) {
            std::vector<pugi::xml_node> old;
            for (pugi::xml_node p : pk.children("Perk")) old.push_back(p);
            for (const pugi::xml_node& p : old) pk.remove_child(p);
            for (const WarriorSave::PerkState& ps : w.perks) {
                pugi::xml_node p = pk.append_child("Perk");
                p.append_attribute("Name").set_value(ps.name.c_str());
                p.append_attribute("Level").set_value(ps.level);
                p.append_attribute("UpgradeLevel").set_value(ps.upgrade_level);
                // JS `Ji.vva` (off 144221): write the row's `<Set>` back.
                if (!ps.set.empty()) {
                    pugi::xml_node s = p.append_child("Set");
                    for (const auto& kv : ps.set) {
                        s.append_attribute(kv.first.c_str())
                            .set_value(kv.second.c_str());
                    }
                }
            }
        }
    }

    // `Fn`/`Fka` -> `Cr("Avatar", a)` (L78838): write the `<Warrior Avatar>`
    // attribute only when set (the seed has none, so an unset avatar leaves
    // the file byte-identical).
    if (!w.avatar.empty()) {
        pugi::xml_attribute av = warrior.attribute("Avatar");
        if (!av) av = warrior.append_attribute("Avatar");
        av.set_value(w.avatar.c_str());
    }
    // Session settings (JS `Aka`/`xLa` L264): `Y0`/`g$a` (L271) materialize
    // their defaults on read, so the known two rows are always written; every
    // other loaded/written `<Name Value>` row round-trips too.
    {
        pugi::xml_node ss = warrior.child("SessionSettings");
        if (!ss) ss = warrior.append_child("SessionSettings");
        std::map<std::string, std::string> rows = w.session_settings;
        rows["Disciple"] = w.disciple ? "1" : "0";
        rows["ShowDojoDisciple"] = w.show_dojo_disciple ? "1" : "0";
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node c : ss.children()) {
            if (c.type() == pugi::node_element) old.push_back(c);
        }
        for (const pugi::xml_node& c : old) ss.remove_child(c);
        for (const auto& kv : rows) {
            pugi::xml_node n = ss.append_child(kv.first.c_str());
            n.append_attribute("Value").set_value(kv.second.c_str());
        }
    }

    // Achievement counters (`yt.parse` L294 always materializes <Counters>).
    {
        pugi::xml_node ctr = warrior.child("Counters");
        if (!ctr) ctr = warrior.append_child("Counters");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node c : ctr.children("Counter")) old.push_back(c);
        for (const pugi::xml_node& c : old) ctr.remove_child(c);
        for (const WarriorSave::AchievementCounter& ac : w.counters) {
            pugi::xml_node c = ctr.append_child("Counter");
            c.append_attribute("Name").set_value(ac.name.c_str());
            c.append_attribute("CurrentValue").set_value(ac.value);
        }
    }

    // Achievement unlocks (`yt.parse` L294 always materializes <Achievements>).
    {
        pugi::xml_node ach = warrior.child("Achievements");
        if (!ach) ach = warrior.append_child("Achievements");
        std::vector<pugi::xml_node> old;
        for (pugi::xml_node a : ach.children("Achievement")) old.push_back(a);
        for (const pugi::xml_node& a : old) ach.remove_child(a);
        for (const WarriorSave::AchievementUnlock& au : w.achievement_unlocks) {
            pugi::xml_node a = ach.append_child("Achievement");
            a.append_attribute("Name").set_value(au.name.c_str());
            a.append_attribute("ObtainedReward").set_value(au.obtained_reward ? "true" : "false");
        }
    }

    // "New move" tricks (JS `Bt.Nua` L268 appends `<OpenTricks><Trick
    // Name>`; `Bt.inb` L269 removes one row per cleared name). Materialize
    // only when something is flagged, mirroring `es.zha` (L2239) which
    // leaves an empty `<OpenTricks>` behind only if it already existed.
    {
        pugi::xml_node ot = warrior.child("OpenTricks");
        if (!ot && !w.open_tricks.empty()) ot = warrior.append_child("OpenTricks");
        if (ot) {
            std::vector<pugi::xml_node> old;
            for (pugi::xml_node t : ot.children("Trick")) old.push_back(t);
            for (const pugi::xml_node& t : old) ot.remove_child(t);
            for (const std::string& name : w.open_tricks) {
                ot.append_child("Trick").append_attribute("Name").set_value(name.c_str());
            }
        }
    }

    // "New item" counters (JS `Bt.bM` L269: drop the existing
    // `<CounterItems>`, then re-create `<CounterItems><Items><Item Name>`
    // only when at least one def carries `yj`).
    {
        pugi::xml_node ci = warrior.child("CounterItems");
        if (ci) warrior.remove_child(ci);
        if (!w.counter_items.empty()) {
            pugi::xml_node items_node = warrior.append_child("CounterItems").append_child("Items");
            for (const std::string& name : w.counter_items) {
                items_node.append_child("Item").append_attribute("Name").set_value(name.c_str());
            }
        }
    }

    std::ostringstream oss;
    doc.save(oss, "\t", pugi::format_default, pugi::encoding_auto);
    write_file_text(save_path_, oss.str());
    // [perf] The file just changed under the parse cache; force the next
    // `load()` to re-read it (a size+mtime key alone can collide inside one
    // mtime tick on a fast write).
    cache_.valid = false;
    cache_.value.reset();
}

std::string SaveSystem::envelope_decode(const std::string& envelope_text) {
    // `Aa.load` (L70-71) shape: strip whitespace; a leading `SF2` selects
    // the `.sf2` framed form (`Ddb`); otherwise it is the `SF2User` STORAGE
    // form `base64(ke(compressed-len)+compressed)` (also one framed chunk).
    // A raw whole-blob `base64(compressed)` is accepted as a legacy fallback.
    std::string b64;
    for (char c : envelope_text) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') b64.push_back(c);
    }
    if (b64.size() >= 3 && b64[0] == 'S' && b64[1] == 'F' && b64[2] == '2') {
        return sf2::data::envelope_decode_users(
            sf2::data::base64_decode(b64.substr(3)));
    }
    const std::vector<std::uint8_t> raw = sf2::data::base64_decode(b64);
    try {
        return sf2::data::envelope_decode_users(raw);  // `Yt(ti())` frame
    } catch (const std::exception&) {
        const std::vector<std::uint8_t> xml =
            sf2::data::zstd_decompress(raw.data(), raw.size());
        return std::string(xml.begin(), xml.end());
    }
}

std::string SaveSystem::envelope_encode_users(const std::string& users_xml) {
    return sf2::data::envelope_encode_storage(users_xml);
}

SaveSystem::Sf2Package SaveSystem::import_sf2(const std::string& envelope_text) {
    // `Aa.Ddb` (L35024): a leading `SF2` + base64 payload; a bare base64
    // payload (the `SF2User` storage form) yields users + empty packs.
    std::string b64;
    for (char c : envelope_text) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') b64.push_back(c);
    }
    Sf2Package out;
    if (b64.size() >= 3 && b64[0] == 'S' && b64[1] == 'F' && b64[2] == '2') {
        const sf2::data::EnvelopePackage p =
            sf2::data::envelope_import(sf2::data::base64_decode(b64.substr(3)));
        out.users_xml = p.users;
        out.packs_xml = p.packs;
        out.h1 = p.h1;
        out.vf = p.vf;
    } else {
        out.users_xml = sf2::data::envelope_decode_users(
            sf2::data::base64_decode(b64));
    }
    return out;
}

std::string SaveSystem::export_sf2(const std::string& users_xml,
                                   const std::string& packs_xml, bool h1, bool vf) {
    return sf2::data::envelope_export(users_xml, packs_xml, h1, vf);
}

} // namespace sf2::app
