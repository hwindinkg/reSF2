#pragma once

// Save system — the users.xml save (JS `Aa`/`SF2User`, JS_MAP §6).
//
// The web game stores the player save under the storage key `SF2User`
// (JS L2462: `Aa.WU="SF2User"`): a serialized XML document, zstd+base64
// encoded, read/written through the `Ck` storage handle (`Aa.load()` /
// `Aa.save()`, JS L70-71). There is no literal `users.xml` string in the
// JS — "users.xml" of the recovery docs IS the SF2User save. The native
// port keeps the same document (users.xml text) but stores it as a plain
// file on disk instead of localStorage.
//
// The template comes from `reference/www/res/users_default.b7da2019.xml`
// (asset id 9, `G.rq[9]="users_default.xml"`). The Warrior carries the
// progression: Money, Strength, Stamina, Level, Experience, Power,
// Skeleton/Armor/Helm/Weapon/Ranged/Magic, Tutorial, CurrentZone, and the
// equipped Items list.
//
// On first run the native port copies the template (the game's
// `L.aia`: `this.BJ=!Aa.Ue() && Aa.init()`, JS L65) — when no save exists
// the game re-initializes from the default. `SaveSystem` mirrors that:
// `load()` returns the template when no save file exists, `save()` writes
// the current document back.

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace sf2::app {

// `v.su.kU` — the story-step universe (JS `nw.parse`, `sf2.502f0946.js` idx
// 614997: `this.kU.push(c.attributes.get("Name"))` for every `<Step>` child of
// `internal_settings.xml` `<Tutorial><StepsNames>`; `nw.Ucb(a)` is
// `kU.includes(a)`). Parsed ONCE from the shipped data and shared by the save
// validity check (`WarriorSave::is_valid_story_step`) and the quest engine
// (`valid_story_step`), so a data change can never silently diverge. An
// unreadable file falls back to the shipped 9-step list.
const std::vector<std::string>& story_step_names();

// The player's progression fields the shell needs (a trimmed projection of
// the full `<Warrior>` element — the JS `p.o` user state).
struct WarriorSave {
    // `<Warrior ID>` — the save-slot selector (JS L199: `a==u.I(
    // f.attributes.get("ID"))`, `u.I` default 0). The profile `xf` does not
    // read it; the port carries it as a native-only field.
    int id = 0;
    std::string first_name = "NAME_SHADOW";
    // `p.o.Tb` (gold). JS numbers are float64 and the shipped item/upgrade
    // prices reach 1.9e13, so a 32-bit int (2.147e9) cannot represent them.
    // int64 is exact for every JS integer magnitude here (< 2^53).
    std::int64_t money = 0;
    // JS keeps two views of money: internal display units `Tb` (rescaled by
    // `Bya` with 10^DenominationDigits) and the persisted XML `<Warrior
    // Money>` attribute, which `Fr` writes as `Tb * 10^digits`. `Bya` alone
    // does not rewrite XML Money, so after a Denomination action the raw attr
    // can legitimately differ from `money`; keep the raw attr override while
    // `money` still equals `money_override_internal`.
    std::int64_t money_raw_override = -1;
    std::int64_t money_override_internal = 0;
    // `p.o.fd` (the Ruby/Bonus balance). The fight reward's `Uo` is granted
    // here (`Ewa(Uo,3)` -> `vl(fd+Uo,3)`); int64 to match the JS number and
    // the int64 reward flow. JS default 0: `this.vl(xb(a.attributes.get(
    // "Bonus"),0),0)` (X+x) — `xb(x,b)` returns `b` (0) for an absent/NaN attr.
    std::int64_t bonus = 0;
    // `p.o.hC` (PaidMoney, JS world ctor char 124803:
    // `this.hC=xb(a.attributes.get("PaidMoney"))`). The SECOND denomination
    // balance `Bya` (L137565) rescales alongside `Tb`:
    //   `c=this.hC/a; a>1&&(b=trunc(this.hC%a)); 0<b&&++c; this.hC=trunc(c)`.
    // Written by `IMa` (L127907: `this.hC=a; this.hL("PaidMoney",a*b)`).
    // Absent from the shipped seed -> 0. int64 to match the JS number.
    std::int64_t paid_money = 0;
    // JS does NOT read `<Warrior Strength>`/`<Warrior Stamina>` at all: the
    // `ur` attribute loop reads only `v.eo.attributes` (internal_settings.xml
    // `<Attributes>`: HeadDefense/BodyDefense/... — no Strength/Stamina), and
    // no `"Strength"` string exists in the JS. These are vestigial template
    // attributes; the port round-trips them as native pass-through fields.
    int strength = 3;
    int stamina = 3;
    // `this.xL(u.I(a.attributes.get("Level")))` (X+x): `u.I(x,b=0)` returns 0
    // for an absent/NaN attr.
    int level = 0;
    int experience = 0;
    // `this.dk=u.I(a.attributes.get("Power"))` (X+x): default 0.
    int power = 0;
    // `this.$N=u.I(a.attributes.get("PowerSyncTime"))` (JS L125109): the
    // energy-regeneration sync clock in SECONDS. `u.I(x,b=0)` -> 0 for an
    // absent/NaN attr. Written by `F5(a){this.$N=a;this.hL("PowerSyncTime",a)}`
    // (L128868); -1 marks "full" (`q5` L134438 `b==this.wr&&(this.F5(-1),...)`).
    // Read by the regen tick `Zma` (L134483) and the `aPa` timer (L138972).
    int power_sync_time = 0;
    std::string skeleton = "Skeleton";
    std::string armor = "Body";
    std::string helm = "Head";
    std::string weapon = "Fists";
    std::string ranged = "NoRanged";
    std::string magic = "NoMagic";
    std::string tutorial = "MOVE";
    std::string tactic = "Player";
    // `b=a.attributes.get("CurrentZone");this.ro=b!=null?b:""` (char 125603):
    // default "". The seed ships "ZONE_1"; absent -> "" like the JS.
    std::string current_zone;
    // JS `p.o.XG`/`FightIDS` (world ctor L7380 `brb` from `<Warrior
    // FightIDS>`; `Qtb` L7571 writes `Cr("FightIDS", hb.toString())` when a
    // fight is launched). Preserves the current fight triple.
    std::string fight_ids;
    // JS `p.o.qC` (world ctor L247): `u.ka(a.attributes.get("ShowUpgrades"),
    // false)` on the WARRIOR node — a save attribute (`users_default.xml`
    // ships "0"). Gates the shop upgrade plates (`k9 && p.o.qC`, L2255).
    bool show_upgrades = false;
    // JS `p.o.Yh` (world/profile ctor char 125468): `b=a.attributes.get(
    // "EclipseMode"); this.Yh=(b!=null?b:"Off")=="On"` on the WARRIOR node.
    // The `_$InEclipseMode` token (L493856: `p.o.Yh?"1":"0"`) and every
    // EclipseMode quest branch read it. Absent -> "Off" -> false.
    bool eclipse_mode = false;
    // JS `xc.voice` (the WARRIOR `Voice` attr, `users_default.xml`/the seed
    // ship `Voice="Male"`). Read-only in the port (the writer patches known
    // attrs and leaves `Voice` verbatim); it feeds the `Pi` try-on preview's
    // `<Sound Voice=..>` gate (`fm.fka` L735) so the ShopTryOn attack grunt
    // plays (screens.cpp `arm_preview`).
    std::string voice;

    // `p.o.ga.set("Avatar", a)` (JS `Fn`/`Fka` -> `Cr` L78838): the player's
    // avatar name (`<Warrior Avatar="...">`). Absent in the seed -> "".
    std::string avatar;
    // `On` (`EDenomination` g="1E2" L534501): `p.o.xtb(kq)` -> `nF`
    // ("DenominationDigits") and `p.o.mtb(Vf)` -> `Cr` ("CoinIcon", the
    // "MiscSprites." prefix stripped) on the WARRIOR node. `p.o.kq` ctor
    // default 0; `CoinIcon` absent -> "".
    int denomination_digits = 0;
    std::string coin_icon;
    // `p.o.xLa(Name,Value)` (L133949): every raw `<SessionSettings><Name
    // Value>` row. The `disciple`/`show_dojo_disciple` bools above are derived
    // views of the `Disciple`/`ShowDojoDisciple` rows.
    std::map<std::string, std::string> session_settings;

    // One owned-item `<Enchantments><Perk Name>` row (JS `xe`, built by
    // `xe.Qd` L692882): `name` <- `Name`, `item_types` <- `g2`
    // (`ItemType.split("|")`), `sets` <- `ll` (the `<Set>` node's attrs, in
    // document order). E.g. `<Perk Name=".."><Set Aspect="?RandomAspect[-30,30]"/></Perk>`.
    // The JS save writer (L646621) materializes ONLY `Name` + `<Set>`, so
    // `item_types` is read-only (parsed, never written back).
    struct ItemEnchantment {
        struct SetAttr {
            std::string key;
            std::string value;
        };
        std::string name;                    // `<Perk Name="..">`
        std::vector<std::string> item_types; // `g2` (ItemType.split("|"))
        std::vector<SetAttr> sets;           // `ll` (`<Set>` attrs)
    };

    // The owned items (JS `$g.items`, the users.xml `<Items><Item Name=..>`).
    // `equipped` mirrors the JS `Ru` flag (the item's `Equipped="1"` attr).
    struct OwnedItem {
        std::string name;      // the list.xml Item Name ("WEAPON_KNIVES", "Body", ...)
        int count = 1;
        bool equipped = false; // Equipped="1"
        // JS `$g` item `Ce` (upgrade level): `this.Ce =
        // u.I(this.ga.attributes.get("UpgradeLevel"))` — the owned item node's
        // `UpgradeLevel` attr, default 0. Read by `?Purchase[x].UpgradeLevel`.
        int upgrade_level = 0;
        // JS `$g` item `j7` (AcquireType): the node attribute, default
        // "Item" (`oqb`: `h!=null?h:"Item"`). `Pa.Cba`/`Pa.z2a` set it to
        // "Upgrade" (`BF(!0)` -> `gla`).
        std::string acquire_type = "Item";
        // JS `$g` item `by` (DeliveryUpgradeLevel): parse default -1 (`oqb`:
        // `u.I(...,-1)`). `Pa.z2a` writes it (`UT(a.Tg)`) on the timed upgrade
        // path; `Pa.Cba` leaves it untouched.
        int delivery_upgrade_level = -1;
        // JS `$g` item `Bh` (DeliveryTime): the pending-delivery deadline in
        // `p.Dc` seconds, parsed by `zf.oqb` (`xb(attr)`), written by `zF`
        // (`node.set("DeliveryTime", ...)`). `$g.Oo` feeds every row with
        // `Bh > 0` into `d_`, which `Bma` (L6212) sweeps when `Bh <= p.Dc` and
        // `Oda` clears with `zF(-1)`. NOT the quest `<Timers>` store.
        std::int64_t delivery_time = 0;
        // `<Enchantments>` rows (JS item `aJa` via `Kia`/`xe.Qd` L692882;
        // `<Perk Name><Set k=v/>`). Empty for a plain owned row; the writer
        // materializes the `<Enchantments>` node only when non-empty.
        std::vector<ItemEnchantment> enchantments;
    };
    std::vector<OwnedItem> items;

    bool has_item(const std::string& name) const {
        for (const OwnedItem& it : items) {
            if (it.name == name && it.count > 0) return true;
        }
        return false;
    }

    // JS `p.o.yN` — the Unlimited_Energy flag. The save parse derives it
    // `this.XT(this.xa.Qj("Unlimited_Energy")!=null)` (L125833): owning an item
    // named "Unlimited_Energy" (existence only — `Qj(a)=m.find(this.items,
    // b=>b.name==a)`, L151505). `XT(a){this.yN=a}` (L128917) does NOT persist
    // the flag (no `hL`), so it is recomputed from the inventory on every load.
    // `v.Am` (L623868) bypasses the entry-energy deduction when it is set.
    bool unlimited_energy() const {
        for (const OwnedItem& it : items) {
            if (it.name == "Unlimited_Energy") return true;
        }
        return false;
    }

    // Shop locks (JS `p.o.R$`, ctor L124103 `this.R$=new gd`; the `sc` save
    // parse L126188 walks every `<Shop>` child and calls `vq(name)` for its
    // `Name`). `vq(a,b)` L267 appends a `<Lock Name=a>` under `<Shop>` (when
    // `b`) and adds `a`; `tnb(a)` L267 removes the matching `<Lock>` and `a`;
    // `Uga(a)` L267 tests membership; `HJ(a)` L267 = `a!="" ? Uga(a) : true`.
    // Written/read by SaveSystem (the `<Shop><Lock Name>` rows).
    std::vector<std::string> shop_locks;

    // `Uga(a)` L267: `a!="" && R$.contains(a)`.
    bool shop_lock_contains(const std::string& name) const {
        if (name.empty()) return false;
        for (const std::string& s : shop_locks) {
            if (s == name) return true;
        }
        return false;
    }

    // `HJ(a)` L267: `a!="" ? Uga(a) : true` — the empty/absent label is
    // treated as locked (the `eMa`/`LCa` gates rely on this).
    bool shop_is_locked(const std::string& name) const {
        if (name.empty()) return true;
        return shop_lock_contains(name);
    }

    // `vq(a,true)` L267: false when already locked (`HJ(a)`), else add + true.
    bool shop_lock_add(const std::string& name) {
        if (shop_is_locked(name)) return false;
        shop_locks.push_back(name);
        return true;
    }

    // `tnb(a)` L267: true only when it WAS in `R$` (removes the `<Lock>` row).
    bool shop_lock_remove(const std::string& name) {
        if (!shop_lock_contains(name)) return false;
        shop_locks.erase(std::remove(shop_locks.begin(), shop_locks.end(), name),
                         shop_locks.end());
        return true;
    }

    // Battle records (JS `iF`, `<Battles><Battle Name="ZONE_1|BOSS_LYNX|">`).
    // Presence = node progress record for the `WDa` unlock rule.
    std::vector<std::string> battles;

    // A battle is "recorded" when either the raw `<Battle Name>` list carries
    // it (legacy native rows, incl. the zone-qualified raw form) or a parsed
    // `hl` record does (`battle_records` below). JS `WDa` (L256) keys the
    // zone-qualified `hb` triple; the native also accepts the bare name.
    bool has_battle(const std::string& name) const {
        for (const std::string& b : battles) {
            if (b == name) return true;
        }
        for (const BattleRecord& r : battle_records) {
            if (r.name == name) return true;
        }
        return false;
    }

    // Legacy native writer (kept for the old bare-name rows). The JS-exact
    // path is `battle_unlock` below (`J1a` L259, zone-qualified `hb` key).
    void record_battle_win(const std::string& name) {
        if (!has_battle(name)) battles.push_back(name);
    }

    // Battle progress records (JS `hl`, `<Battles><Battle Name="ZONE_1|BOSS_LYNX|"
    // Locked=".." Hidden=".." EndTime="..">`): `hl` ctor L276-277, `tt()` L278
    // (locked art), `li()` L278 (Hidden/expired). The map node button's
    // visibility is `Qr.lla` L2094 `X(hs.isActive && !a)` where
    // `hs.isActive = WDa(zone|battle)` (L205/L256) and `a = li()`.
    // `Name` splits on "|" -> zone / battle; rows written before this existed
    // carry a bare battle name (no "|") -> `zone` empty.
struct BattleRecord {
    std::string zone;      // `hb.Me`
    std::string name;      // `hb.Re`
    bool locked = false;   // `hl.zo` / `tt()` (Locked attr)
    bool hidden = false;   // `hl.d9` / `li()` (Hidden attr)
    int replay_count = 0;  // `hl.zH` / `yla` (ReplayCount attr, L279)
    // Materialized-attribute presence (JS `hl` setters `CMa`/`gx`/`yla` write
    // "0"/"1"/count explicitly; a seed row that never ran a setter keeps the
    // attribute absent). Save writes the attr when present or non-default.
    bool has_locked = false;
    bool has_hidden = false;
    bool has_replay = false;
    // `hl` (L140070) also reads/writes `RandomGroupSeed` (`hl.fv`, presence
    // flag `hl.UV = !Xa(attr)`; written by `vla`), `RandomRuleSeed`
    // (`hl.Qm`/`hl.VV`; written by `wla`), `EndTime` (`hl.D9 = xb(attr,-1)`;
    // read-only, `c$a` compares it to `p.Dc`) and `Fight` (`hl.Sqa = !Xa(attr)`;
    // `P9a()` returns the RandomRule presence). The port carries them so a
    // reconstructed `<Battle>` keeps the JS attributes.
    bool has_random_group_seed = false;
    int random_group_seed = 0;
    bool has_random_rule_seed = false;
    int random_rule_seed = 0;
    bool has_end_time = false;
    int end_time = -1;     // `hl.D9` (`xb(attr,-1)`)
    bool fight = false;    // `hl.Sqa` (`Fight` attr present)
};
    std::vector<BattleRecord> battle_records;

    // The `<Battles>` record for (zone, name) (`At.get` L276 via
    // `WDa(a) = iF.get(a) != null`, L256). A zone-qualified row wins; a
    // bare-name row (empty zone) matches any zone.
    const BattleRecord* find_battle(const std::string& zone,
                                    const std::string& name) const {
        const BattleRecord* loose = nullptr;
        for (const BattleRecord& r : battle_records) {
            if (r.name != name) continue;
            if (r.zone == zone) return &r;
            if (r.zone.empty() && loose == nullptr) loose = &r;
        }
        return loose;
    }

    // Mutable lookup (the `hl` write path). Same match rule as `find_battle`.
    BattleRecord* battle_record(const std::string& zone, const std::string& name) {
        BattleRecord* loose = nullptr;
        for (BattleRecord& r : battle_records) {
            if (r.name != name) continue;
            if (r.zone == zone) return &r;
            if (r.zone.empty() && loose == nullptr) loose = &r;
        }
        return loose;
    }

    // JS `J1a` L259 / `u4a` L260: find-or-append the `<Battles><Battle
    // Name="zone|name|">` row (`hb.toString` L1416: `Me+"|"+Re+"|"`). Record
    // presence IS the `WDa` unlock (L256: `iF.get(a)!=null`). JS `J1a` wraps
    // the node in `hl` and adds it to `iF`; the native stores the parsed
    // `BattleRecord` (the raw `battles` string list is written alongside by
    // `SaveSystem::save`, which re-serializes every `<Battle>` row).
    void battle_unlock(const std::string& zone, const std::string& name) {
        if (name.empty()) return;
        if (find_battle(zone, name) != nullptr) return;
        BattleRecord r;
        r.zone = zone;
        r.name = name;
        battle_records.push_back(std::move(r));
    }

    // JS `Iaa(a,b,c,d,e,f)` L260-261: the `hl` flag write (`uMa/CMa/gx/yla`).
    // Ensures the row first (the `c=true` -> `u4a` path) then sets
    // Locked/Hidden/ReplayCount (`d`/`e`/`f`).
    void battle_set_visibility(const std::string& zone, const std::string& name,
                               bool locked, bool hidden, int replay_count) {
        if (name.empty()) return;
        BattleRecord* rec = battle_record(zone, name);
        if (rec == nullptr) {
            battle_unlock(zone, name);
            rec = battle_record(zone, name);
        }
        if (rec == nullptr) return;
        rec->locked = locked;
        rec->hidden = hidden;
        rec->replay_count = replay_count;
        rec->has_locked = true;
        rec->has_hidden = true;
        rec->has_replay = true;
    }

    // JS `Eja` L261 / `Rmb` L261 (+ `inb`-style row removal): drop the battle
    // record entirely (`HideBattle` -> `Aj(false)` -> `Iaa` `c=false` ->
    // `Eja`). The node's `WDa` bit then reads false.
    void battle_remove(const std::string& zone, const std::string& name) {
        if (name.empty()) return;
        const std::string raw =
            zone.empty() ? name : (zone + "|" + name + "|");
        battles.erase(std::remove(battles.begin(), battles.end(), name), battles.end());
        battles.erase(std::remove(battles.begin(), battles.end(), raw), battles.end());
        for (std::size_t i = 0; i < battle_records.size();) {
            const BattleRecord& r = battle_records[i];
            if (r.name == name && (r.zone == zone || r.zone.empty())) {
                battle_records.erase(battle_records.begin() +
                                     static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }

    // Fight records (JS `yc` = `il`, L141476): `<Fights><Fight .../></Fights>`.
    // The record's identity is the `IDS` attribute (`il.Atb` L143548:
    // `this.yG = a; this.node.set("IDS", a)`; the ctor defaults a missing
    // `IDS` to `"-1|-1|-1"`) and the win count is `CompletedCount`
    // (`il.Fab` L143548: `this.no++; this.node.set("CompletedCount", K.T(no))`).
    // `il` also reads/writes LossCount, EclipseCompletedCount,
    // EclipseLossCount, StoryCount, CompletedTime, TimeLeft,
    // RandomizeTimeLeft and Level. The ctor (L141476) force-materializes
    // `ID` (default "-1"), `IDS` ("-1|-1|-1") and the ten count attrs;
    // `RandomGroupSeed`/`RandomRuleSeed` are read (`il.fv`/`il.Qm`,
    // default 0) but only written by `vla`/`wla`, so their presence is
    // tracked (`Xa` test) to round-trip an explicit value.
    struct FightWins {
        std::string name;            // `IDS` (the JS `il.yG`, `Atb` L143548)
        int wins = 0;                // `CompletedCount` (`il.no`, `Fab`)
        int losses = 0;              // `LossCount` (`il.FW`, `Lab` L143548)
        int eclipse_completed = 0;   // `EclipseCompletedCount` (`il.eN`)
        int eclipse_loss = 0;        // `EclipseLossCount` (`il.uqa`)
        int story_count = 0;         // `StoryCount` (read + defaulted)
        int completed_time = 0;      // `CompletedTime`
        int time_left = 0;           // `TimeLeft` (`il.Gs`; `?Fight.Timestamp`)
        int randomize_time_left = 0; // `RandomizeTimeLeft` (`il.wH`)
        int level = 0;               // `Level` (`il.ZB`, `xL` L143548)
        // `ID` (`il` ctor L141476: `Xa(attr)&&set("ID","-1")`; the value is
        // read with `u.I` and discarded). The ctor always materializes it.
        int id = -1;
        // `RandomGroupSeed`/`RandomRuleSeed` (`il.fv`/`il.Qm`, default 0;
        // `bga = fv!=0 || Qm!=0`). Presence mirrors the JS `Xa` test so an
        // explicit "0" round-trips instead of being dropped.
        bool has_random_group_seed = false;
        int random_group_seed = 0;
        bool has_random_rule_seed = false;
        int random_rule_seed = 0;
    };
    std::vector<FightWins> fights;

    // `il` find by IDS (`il.Sq` L131102: `a.RI(b.yG)`). Null when absent.
    FightWins* fight_record(const std::string& ids) {
        for (FightWins& f : fights) {
            if (f.name == ids) return &f;
        }
        return nullptr;
    }

    // `il.Yea` L131102 (`Sq` else `eya` L131102: append a fresh `<Fight>` with
    // `Atb(IDS)`). The record's `IDS` is the JS `hb.toString()` triple.
    FightWins& fight_record_or_create(const std::string& ids) {
        if (FightWins* r = fight_record(ids)) return *r;
        FightWins fw;
        fw.name = ids;
        fights.push_back(std::move(fw));
        return fights.back();
    }

    // Quest records + story variables (JS `kF`/`rv`). The save shape is
    // `<Quests><Quests><Quest Name FileName/></Quests><Variables>
    // <Variable Name Value/></Variables></Quests>` (`sc` parse L126400:
    // `a.A("Quests").A("Quests")` -> `SIa` -> `new Et`; the quest writer
    // `WO` L132600 appends into the nested `Quests`). `Et` (L144813) reads
    // `FileName`, `Name` and `Type` — there is no `State` attribute.
    struct QuestState {
        std::string name;       // `Et.name` (`Name` attr)
        std::string file_name;  // `Et.fileName` (`FileName` attr)
        // `Et.parameters` (`fl`, L144813): the `QuestParameters` row written by
        // `Ln` `Checkpoint` (`setParameters`, L531194) — `ScreenIndex` (`Faa`)
        // and `ChekPointIndex` (`index`). Absent -> both 0.
        int screen_index = 0;
        int checkpoint_index = 0;
        // `Et.parameters != null` — the `QuestParameters` node EXISTS. The
        // JS `fl` ctor (L114518) appends it on the first `setParameters` and
        // force-defaults both indices, so a 0/0 Checkpoint still writes the
        // node (unlike "never checkpointed", where it is absent).
        bool has_parameters = false;
    };
    std::vector<QuestState> quests;
    // `rv`: the quest variables. JS keys carry a LEADING `_` (`wkb` L132880:
    // `c = "_" + Name`; `WA` L133404 writes the public name back), so the
    // port's map uses the same `_`-prefixed key. See `variable_key_for`.
    std::map<std::string, std::string> variables;  // quest vars (`rv`)

    // The JS `rv` key for a save `<Variable Name>` (L132880: `"_" + Name`).
    // Reading a real authored save therefore stores BOTH the raw `Name` and
    // the `_`-prefixed key, so the port's raw-name readers resolve.
    static std::string variable_key_for(const std::string& name) {
        return name.empty() || name[0] == '_' ? name : ("_" + name);
    }

    // The `v.su.kU` step list (`internal_settings.xml` L116-126
    // `<StepsNames>`, document order). JS `zt.parse` (`zi.g="81"`, bundle
    // line 309-310): `this.HH = v.su.Ucb(a) ? a : v.su.kU[0]` — the value
    // read from the Warrior `Tutorial` attribute, falling back to `kU[0]`
    // = "NotStarted" whenever it is absent or not a member. `zt.PMa` writes
    // the step back to that same attribute (`this.$$.set("Tutorial",
    // this.HH)`), so the `Tutorial` attribute — NOT a quest variable — is
    // the JS storage.
    static bool is_valid_story_step(const std::string& s) {
        // JS `nw.Ucb(a)` = `kU.includes(a)`: membership in the SAME parsed
        // `<StepsNames>` list the quest engine validates against (no second
        // hardcoded copy that can drift from the data).
        const std::vector<std::string>& steps = story_step_names();
        return std::find(steps.begin(), steps.end(), s) != steps.end();
    }

    // Story tutorial step (JS query `_$StoryTutorialStep` -> `p.o.zi.HH`).
    // `zt.parse` normalizes the Warrior `Tutorial` attribute against the
    // `<StepsNames>` list, so an absent/invalid value — the shipped
    // `users_default` carries `Tutorial="MOVE"` — reads as `kU[0]` =
    // "NotStarted". This is the LIVE step the `_$StoryTutorialStep` query
    // and the tutorial-include gate (`quests.xml` L12) resolve.
    std::string story_step() const {
        return is_valid_story_step(tutorial) ? tutorial : std::string("NotStarted");
    }

    // `zt.PMa(a)` (`zi.g="81"`): write the step to the Warrior `Tutorial`
    // attribute (the JS storage). The legacy port-only
    // `_$StoryTutorialStep` quest variable is dropped so a reload cannot
    // resurrect a stale value the JS never had.
    void set_story_step(const std::string& step) {
        tutorial = step;
        variables.erase("_$StoryTutorialStep");
    }

    std::string map_focus;  // `ys` (MapFocus attr; absent in seed)

    // The persisted UI language (JS `sc.oF` off 0x1bdda: `G.Rq()!="en" ?
    // this.Ju.set("Language", G.Rq()) : this.Ju.removeAttribute("Language")`
    // on the `<CurrentUser>` node). Empty = not persisted; the boot reader
    // (`Aa.load().st().attributes.get("Language")` off 0x7d0b) treats it as
    // "use the platform locale". The ten `iv` tokens (off 0x137170) are the
    // only valid values.
    std::string language;

    // Session settings (JS `Aka` -> `xLa` L264: `<SessionSettings><Name
    // Value="0|1"/>`). `Disciple` = `Y0()` (L271) — the dojo disciple toggle
    // (`oub(a)` L271 writes it; `za.Nfb` L1981 flips it); `ShowDojoDisciple`
    // = `g$a()` (L271) — gates the `za.zq` toggle's visibility (`v.FU`
    // L1207: shown only when the active screen is Dojo AND this is > 0).
    bool disciple = false;
    bool show_dojo_disciple = false;

    // The custom key map (JS `sc` ctor L225 `this.vjb(a)` ->
    // `this.bW=a.A("InputBind"); sc.OD.Tqb(); this.bW==null ?
    // a.appendChild("InputBind") : sc.OD.load(this.bW)`). Each `<InputBind>`
    // child carries `Name` (the action id, `Af.oUa` key 1..14) + `Value` (the
    // `Gz` key code). The rows OVERRIDE `Af.oUa` (`Af.load` L113300
    // `X.Xa(rN,d); rN.set(d,c)`). Keyed action id -> key code here.
    std::map<int, int> input_bind;
    // The `<InputBind>` node EXISTS (`this.bW != null`). The JS ctor appends
    // an EMPTY node when absent, so the save re-serializes it. Read-only
    // presence flag for the round-trip; there is no remap writer in the JS
    // (the `Af` class has only get/Tqb/load — no set), so a save only ever
    // carries the row set a prior save/hand-edit put there.
    bool input_bind_present = false;

    // Persisted bus mutes (JS `sc.Gpb` L114249 / `sc.ckb` L113759):
    // `<CurrentUser><Sounds><Sound Mute>` = `ta.$D` (SFX, `lb.Mz()`),
    // `<Music Mute>` = `ta.ZD` (music, `lb.Lz()`). "1" = muted.
    bool sound_muted = false;  // `ta.$D` / `lb.Mz()` (L1265/L1276)
    bool music_muted = false;  // `ta.ZD` / `lb.Lz()` (L1265/L1276)

    // Shop offers (`<Offers><Offer Name State PurchaseTime AllItemsRecieved
    // StartCount>`, JS `xf.Wyb` L250900 / `xf.Ldb` L250522). `state` is the
    // offer state (`NotStarted`..`Purchased`); `start_count` = `ox` (Ldb bumps
    // a 0 to 1 for any non-NotStarted/Unknown record); `purchase_time` = `n4`
    // (only written when > 0); `all_items_received` = `UH` (written "1").
    struct OfferSave {
        std::string name;
        std::string state;
        int start_count = 0;
        long long purchase_time = 0;
        bool all_items_received = false;
    };
    std::map<std::string, OfferSave> offers;

    // Map buttons (`Vb.parse` L69689 / `Ipb` L69736 / `enb` L69763):
    // `<MapButtons><Button .../></MapButtons>` persisted as an ordered
    // attribute list per Button. `ShowMapButton` appends a `<Button>` and
    // `HideMapButton` removes it by `Name`; existing rows keep their original
    // attribute order/values.
    struct MapButton {
        std::vector<std::pair<std::string, std::string>> attrs;
        std::string attr(const std::string& key) const {
            for (const auto& kv : attrs) {
                if (kv.first == key) return kv.second;
            }
            return std::string();
        }
    };
    std::vector<MapButton> map_buttons;

    // Delivery countdowns (JS `yl`/`Ct` timers: `Uaa/BXa/bva` set, `gJ`
    // get, `H4` clear, persisted under save `<Timers>`, L250/291; `Gb`
    // setTime/Tma stamps Cla(now) + save): item name -> wall-clock due
    // epoch (seconds). due <= now means matured (`Bma/Oda` ->
    // QUEST_EVENT_DELIVERY). Wall-clock-delta (no ticking needed).
    std::map<std::string, std::int64_t> timers;

    // Seconds until maturity (<0 = no timer; <=0 with entry = matured).
    std::int64_t timer_remaining(const std::string& name, std::int64_t now) const {
        const auto it = timers.find(name);
        if (it == timers.end()) return -1;
        return it->second - now;
    }

    // Current wall-clock epoch seconds (Cla(now) analog).
    static std::int64_t wall_now();

    // JS `p.Dc` (`Math.round(Hb.instance.getTime())`, char 89801): the game
    // clock in SECONDS — an ABSOLUTE epoch clock, NOT a per-process zero.
    // `Hb.getTime()` (char 1209570) = `Math.trunc(now().getTime()/1E3)` with
    // `now()` = `ed.getDate(N$+(L.K.time-baa))`; `N$` = `ed.rfa()` =
    // `Math.round(ed.axb+Date.now()/1E3)` with `ed.axb=0` — i.e.
    // `p.Dc` is RE-DERIVED FROM `Date.now()` on every boot; it is NOT a save
    // field (no `GameClock` string exists anywhere in the JS). Every persisted
    // deadline the quest tree reads is absolute `p.Dc` seconds — the fight
    // record's `TimeLeft` attr (`Gs`, `?Fight.TimeLeft`/`Timestamp`) and the
    // `Ct` timer `EndTime` (`Nv`). The port seeds the live clock from the wall
    // clock on the first load (`ed.rfa()`) and never persists it.

    // The live `p.Dc` (JS `Hb.instance.getTime()`). Seeded on the first
    // `SaveSystem::load` from `wall_now()` (`ed.rfa()`), advanced by the app
    // tick (`L.K.time`). `quest_now()` returns it.
    static double& live_clock();

    // Currencies (JS `pG`, L126965/L139448). `xf.Jia` (L139448) reads the
    // counts as ATTRIBUTES of `<Currencies>` keyed by the currency's name
    // (`a.attributes.get(d.name)`), and `GLa` (L137813) writes
    // `this.pG.set(a, "" + b)` — there is no `<Currency Name Count>` child
    // and no `Count` attribute. Resistances (JS `Pw`: `<Resistances>` ATTRS,
    // e.g. `Resistance_2="0"` — certain, in the seed).
    std::map<std::string, int> currencies;
    std::map<std::string, int> resistances;

    // Perk progression (JS `Bt.KS` = `Ht`, `<PerkHistory><Level Perk="NAME"
    // Value="N"/>`; `Ht.parse` L1327, exposed as `p.o.co.KS.Oa`). The `ds`
    // perk tree merges it via `id.cPa` (L1353) and `Mw.K1` (L1358).
    struct PerkLevel {
        std::string name;   // `Mj.name` (Perk attr)
        int level = 0;      // `Mj.level` (Value attr)
    };
    std::vector<PerkLevel> perk_history;

    // Perk unlock/upgrade records (JS `Bt.jF` of `Ji`, `<Perks><Perk
    // Name=".." Level=".." UpgradeLevel="..">`; `Ji` ctor L284-285:
    // `Ba`=Name, `ZB`=Level, `Ce`=UpgradeLevel). Written by `Bt.L1a`
    // (L306) -> `Qua` (L307). `learned_level` in the Profile tree is the
    // `<PerkHistory>` max for the name (`id.cPa` L1353).
    struct PerkState {
        std::string name;         // `Ji.Ba`
        int level = 0;            // `Ji.ZB` (the learned tier)
        int upgrade_level = 0;    // `Ji.Ce` (`Ih.PQ()` = the def `Tc`)
        // The row's `<Set>` attribute map (JS `Ji.vva` off 144221 writes it
        // from `Gt.ll`, `Gt.$jb` off 556432 reads it). The saved warrior's
        // `<Perks>` rows are cloned by `ur` (off 97352) WITH this `<Set>`,
        // and `Wk` merges them (`AK`) ahead of the per-item `Oa`.
        std::map<std::string, std::string> set;
    };
    std::vector<PerkState> perks;

    // JS `Ht.xI`/`Epb` L1328/L307: append a `<PerkHistory><Level Perk Value>`
    // row unless that level already exists (`Ht.fcb` L1328), keeping the
    // list sorted (`Ht.parse` L1327 sorts `Oa` by `Wy`).
    void record_perk_level(const std::string& name, int level) {
        if (name.empty() || level <= 0) return;
        for (const PerkLevel& pl : perk_history) {
            if (pl.level == level) return;  // `Ht.fcb(level)` guard
        }
        perk_history.push_back({name, level});
        std::sort(perk_history.begin(), perk_history.end(),
                  [](const PerkLevel& a, const PerkLevel& b) { return a.level < b.level; });
    }

    // JS `Bt.L1a` L306 (create branch) + `Ji` L284-285 + `Ht.xI` L1328: write
    // the `<Perks><Perk>` record (one per name) and its `<PerkHistory>` row.
    void learn_perk(const std::string& name, int level, int upgrade_level) {
        if (name.empty() || level <= 0) return;
        bool found = false;
        for (PerkState& p : perks) {
            if (p.name != name) continue;
            p.level = level;                                   // `Ji.xL`
            if (upgrade_level > 0) p.upgrade_level = upgrade_level;  // `Ji.Np`
            found = true;
            break;
        }
        if (!found) perks.push_back({name, level, upgrade_level});
        record_perk_level(name, level);
    }

    // JS `Bt.L1a` L306 match branch (`e&&f`, existing name + type 2): only
    // `Np(a.PQ())` (UpgradeLevel) is written — `Ji.xL` (Level) is untouched.
    // Falls back to `learn_perk` when no `<Perks>` row exists yet.
    void learn_perk_upgrade(const std::string& name, int tier, int upgrade_level) {
        if (name.empty()) return;
        for (PerkState& p : perks) {
            if (p.name != name) continue;
            if (upgrade_level > 0) p.upgrade_level = upgrade_level;  // `Ji.Np`
            record_perk_level(name, tier);
            return;
        }
        learn_perk(name, tier, upgrade_level);
    }

    // Achievement counter values (JS `kl`, `yi.mC`: `<Counters><Counter
    // Name="PerfectRound" CurrentValue="3"/>`; `kl` ctor L1249, `yt.parse`
    // L294). The `fs` list join keys this Name against achievements.xml's
    // `<Counter Name>` (`fs.uZ` L2214).
    struct AchievementCounter {
        std::string name;   // `kl.Ba` (Name)
        int value = 0;      // `kl.AB` (CurrentValue)
    };
    std::vector<AchievementCounter> counters;

    // JS `yt.rD(a)` (L297): the saved `<Counter Name=a>` row (null when absent).
    AchievementCounter* counter(const std::string& name) {
        for (AchievementCounter& c : counters) {
            if (c.name == name) return &c;
        }
        return nullptr;
    }
    const AchievementCounter* counter(const std::string& name) const {
        for (const AchievementCounter& c : counters) {
            if (c.name == name) return &c;
        }
        return nullptr;
    }

    // JS `yt.ika()` L297 (`f = this.rD(e.name)` branch):
    //   `a = f.AB + e.tP; e.type=="WinBattle" && a>1 && (a=1); f.vMa(a)`
    // plus the create-on-miss `yt.I1a(e.name,a)` (`new kl` + `vMa`). The
    // `WinBattle` cap uses the COUNTER DEF`type` (internal_settings.xml
    // `<AchievementCounter>`, JS `v.iY.Yy`), passed in by the caller as
    // `cap_at_one`. Returns the saved counter's new value.
    int counter_add(const std::string& name, int delta, bool cap_at_one) {
        if (name.empty() || delta <= 0) return counter(name) != nullptr ? counter(name)->value : 0;
        AchievementCounter* c = counter(name);
        int value = (c != nullptr ? c->value : 0) + delta;  // `f.AB + e.tP`
        if (cap_at_one && value > 1) value = 1;             // `WinBattle` cap
        if (c != nullptr) {
            c->value = value;                               // `kl.vMa(a)`
        } else {
            counters.push_back({name, value});              // `yt.I1a`
        }
        return value;
    }

    // Achievement unlock records (JS `ll`, `yi.jO`: `<Achievements>
    // <Achievement Name=".." ObtainedReward="true"/>`; `ll` ctor L1247,
    // `yt.parse` L294). `yt.Yua` L297 sets the def's `completed` + reward
    // flag; `yt.sca` L296 writes it back.
    struct AchievementUnlock {
        std::string name;              // `ll.Ba` (Name)
        bool obtained_reward = false;  // `ll.gO` (ObtainedReward)
    };
    std::vector<AchievementUnlock> achievement_unlocks;

    // JS `vb.exb` L2199 + `yt.sca` L296: claim the achievement reward. Writes
    // `ObtainedReward="true"` (`ll.LMa`), then pays the prizes
    // (`p.o.Fr(p.o.Tb+AE)` money += MoneyPrize, `p.o.vl(p.o.fd+dP,2)` bonus
    // += BonusPrize). Self-guarded by the caller on `reward_available`
    // (JS `exb` `if(!a.bS)`; `bS` = already claimed).
    void claim_achievement(const std::string& name, int money_prize, int bonus_prize) {
        if (name.empty()) return;
        bool found = false;
        for (AchievementUnlock& u : achievement_unlocks) {
            if (u.name == name) {
                u.obtained_reward = true;  // `ll.LMa(true)` L296
                found = true;
                break;
            }
        }
        if (!found) achievement_unlocks.push_back({name, true});
        if (money_prize > 0) money += money_prize;   // `exb` L2199
        if (bonus_prize > 0) bonus += bonus_prize;   // `exb` L2199
    }

    // "New move" trick list (JS `Bt.NN`, `<OpenTricks><Trick Name=".."/>`).
    // On save parse (`ht` L250) every `<Trick Name>` calls `Nua(name, false)`
    // (L268), which pushes `NN` and sets `aE = true` on the matching `Ru`
    // catalog entry (`ra.zfa()`). `Bt.sCa` (L256) - profile tab 1's badge -
    // counts the CURRENT WEAPON's `v.uQ()` entries with `aE`; the Moves tab
    // clears them on entry (`es.zha` L2239 -> `Bt.inb` L269 + save).
    std::vector<std::string> open_tricks;

    bool has_open_trick(const std::string& name) const {
        for (const std::string& t : open_tricks) {
            if (t == name) return true;
        }
        return false;
    }

    void clear_open_tricks() { open_tricks.clear(); }  // `es.zha` L2239

    // "New item" list (JS `Bt.bM`/`Gjb`, `<CounterItems><Items><Item
    // Name=".."/>`). `bM` (L269) persists every `p.items.Xm` def whose `yj`
    // flag is set; `Gjb` (L269) restores `Ir(true)` on the named defs, gated
    // on `gU == 0` (`SilentRecieve`). `Bt.vCa` (L256) - profile tab 3's
    // badge - counts the owned `I.Vr` (Seal) rows with `pd() > 0` and
    // `ib.yj`. All seven shipped `Type="Seal"` rows carry
    // `SilentRecieve="0"`, so the `gU` gate is vacuous for them.
    std::vector<std::string> counter_items;

    bool has_counter_item(const std::string& name) const {
        for (const std::string& i : counter_items) {
            if (i == name) return true;
        }
        return false;
    }
};

// The JS `sc.OD` custom key map (`Af`, L2472 defaults; `sc.vjb` L225). The
// `Af.oUa` default table (char 1271751) is:
//   1:87(W) 3:68(D) 5:83(S) 7:65(A) 9:75(K) 10:76(L) 11:79(O) 12:80(P)
//   13:74(J) 14:81(Q)
// `input_bind_reset()` mirrors `Af.Tqb()`; `input_bind_override(a,c)` mirrors
// the `Af.load` row (`X.Xa(rN,d); rN.set(d,c)` — a later row replaces an
// earlier/default one); `input_bind_get(a)` mirrors `Af.get(a)` (default when
// no override, `Af.errorCode` = -1 when the action is not in the map at all).
void input_bind_reset();
void input_bind_override(int action, int code);
int input_bind_get(int action);

// Loads/saves the users.xml document. Portable C++17 — the path is passed
// in (the app layer resolves the repo-relative location).
class SaveSystem {
public:
    // `save_path` = where the users.xml save file lives (created on first
    // save). `default_path` = the users_default template (copied verbatim
    // when no save exists).
    SaveSystem(std::string save_path, std::string default_path);

    // Returns true if a save file already exists on disk.
    bool has_save() const;

    // Loads the Warrior (incl. the owned items). When no save exists, the
    // template is parsed and returned (nothing is written yet — the game
    // only writes on first real save). Throws std::runtime_error on
    // malformed XML.
    WarriorSave load();

    // Writes `warrior` back into the users.xml document and saves it. The
    // Warrior attributes + the <Items> list are patched (mirroring the JS
    // `Aa.save` re-serializing the whole document).
    void save(const WarriorSave& warrior);

    // JS `Oqb` (L181, the `ESetDataVersion` action `po`, g="1E0"): writes the
    // ROOT-level `<Root><Versions><DataVersion Value="...">` (NOT a Warrior
    // attribute) and re-serializes/saves the whole document. `A(name)` creates
    // a missing child, so absent <Versions>/<DataVersion> nodes are added.
    void set_data_version(const std::string& value);

    // Reads the ROOT-level `<Versions><DataVersion Value>` back (empty when
    // absent). Lets the probe observe `Oqb`.
    std::string data_version();

    // Reads the `<CurrentUser Language>` attribute back (empty when absent —
    // the boot `Aa.load().st().attributes.get("Language")`, off 0x7d0b). Lets
    // the probe observe `sc.oF`'s persisted language.
    std::string save_language();

    // The SF2User envelope (FLOW_STATIC section 3.1 + R7, JS L70-73/L2333):
    // decode: base64 -> `Ug` frames (`ke(len)+yna(bytes)` length-prefixed
    // zstd frames, no separator) -> XML text (`Aa.load`); the `.sf2` export
    // is `"SF2" + base64(ke+yna(users) + ke+yna(packs) + $p(H1) + $p(VF))`
    // (`Aa.Ddb/Dpb`). `ke` = u32 (cP unset in the bundle -> falsy -> LE);
    // `ke` covers the COMPRESSED length (`Aa.save` round-trippable form;
    // `Dpb` writes the string length — latent game inconsistency, noted).
    // `load()` below accepts plain XML (first char `<`), framed envelopes
    // (`SF2` prefix), and legacy whole-blob envelopes (transparent read);
    // `save()` keeps writing plain XML (existing saves keep working).
    static std::string envelope_decode(const std::string& envelope_text);
    static std::string export_sf2(const std::string& users_xml,
                                  const std::string& packs_xml, bool h1, bool vf);

    // JS `Aa.save` (L34817): the `SF2User` STORAGE form —
    // `base64(ke(len)+yna(xml))` with `len` = the COMPRESSED byte count
    // (`b = kb.f3(a,qf.aG).length`). `envelope_decode` accepts this form
    // (and the `.sf2` framed form).
    static std::string envelope_encode_users(const std::string& users_xml);

    // JS `Aa.Ddb` (L35024) import: `"SF2" + base64(ke+yna(users) +
    // ke+yna(packs) + $p(H1) + $p(VF))` -> the decoded users XML, the packs
    // XML, and the two flag bytes (`Aa.flags.H1`/`VF`).
    struct Sf2Package {
        std::string users_xml;
        std::string packs_xml;
        bool h1 = false;
        bool vf = false;
    };
    static Sf2Package import_sf2(const std::string& envelope_text);

    // Path of the save file (for logging/tests).
    const std::string& save_path() const { return save_path_; }

private:
    std::string save_path_;
    std::string default_path_;
    // [perf] Parse cache: `load()` used to read + parse the whole XML on EVERY
    // call, and the shop calls it several times per frame. A save whose
    // `<Enchantments>` list had exploded to ~1M rows (51 MB) cost ~200 ms per
    // parse -> 4 fps, i.e. his "0 fps" run. The cache is keyed on the file
    // path + size + mtime, so any external write (or `save()`) re-parses.
    // `load()` still returns a COPY (call sites mutate it), but the copy is
    // cheap once the parse is cached and the enchantment list is capped.
    struct LoadCache {
        std::string path;
        std::uintmax_t size = 0;
        std::int64_t mtime = 0;
        bool valid = false;
        std::shared_ptr<WarriorSave> value;
    };
    mutable LoadCache cache_;
};

} // namespace sf2::app
