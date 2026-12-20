#pragma once

// Fight controller: rounds, phases, timer, round-end and the fight HUD.
// Ported from the game's `ca` class (sf2.502f0946.js L379-433) — see
// core/scene/README.md "Fight controller (Phase 3.5)" for the full JS
// study with line refs. The controller turns the pieces (fighter/moves/
// physics/AI) into a complete fight:
//
//   - round flow:  round init (tx L407: timer = round length, Vt=false)
//                  -> phase 1 StartStance (FNa L409 -> xF(1))
//                  -> phase 2 Fight  (Rkb L410 -> xF(2) + HUD play())
//                  -> phase 3 EndStance (E3a L412 -> i4a L409 -> xF(3))
//   - phase machine: `eu` 0=idle 1=StartStance 2=Fight 3=EndStance; each
//     fighter's `Je` stance is synced by xF (L388) so the move conditions'
//     RoundStage gate matches the fight phase.
//   - round end (Onb L411): KO / timeout (TimeoutWin rule only).
//     KO -> the HIGHER-HP fighter wins the round (vfa L413);
//     `Ar.PEa` (L2020): `NF<=0` — the ENEMY wins (E3a c==3, L412-413).
//     The winner's `ng` (rounds won) increments.
//   - the timer: integer `xU` ticks (JS `Sf.iPa` L2036: `--xU`,
//     `NF = xU/60|0`, init `xU = gma*60+1` on reset, text `max(0,NF)`).
//     The fight decrements xU once per phase-2 tick while `Vt` (running);
//     the HUD and the timeout gate read NF.
//   - battle end: when the winner's `ng >= round.eL` (Rounds), or after a
//     KO in the final round, the battle ends (`bea` L413); `winner()` is
//     exposed for the results screen.
//   - HP recovery: `NA` (L414) heals BOTH fighters by `Da.qDa`
//     (HealthRecovery, stages.xml default 1) between rounds — NOT a full
//     reset (the round-2 fighters keep their damaged HP + the recovery).
//   - the timer: integer `xU` ticks (JS `Sf.iPa` L2036: `--xU`,
//     `NF = xU/60|0`, init `xU = gma*60+1` on reset, text `max(0,NF)`).
//     The fight decrements xU once per phase-2 tick while `Vt` (running);
//     the HUD and the timeout gate (`Ar.PEa`: `NF<=0`) read NF.
//   - the HUD: `Ar`/`Sf` (L2016-2040) — HealthBar_Full/Empty/Hit bars,
//     the digits.fnt timer, Round_Done/Undone indicators, the FIGHT!/
//     Round labels (fight/ui atlas).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <deque>
#include <vector>
#include "anim_archive.hpp"
#include "atlas.hpp"
#include "render/gl_types.hpp"
#include "scene/achievement_session.hpp"
#include "scene/ai.hpp"
#include "scene/damage.hpp"
#include "scene/effects.hpp"
#include "scene/magic_effects.hpp"
#include "scene/fighter.hpp"
#include "scene/move_def.hpp"
#include "scene/perks.hpp"
#include "scene/physics.hpp"
#include "scene/trigger.hpp"
#include "scene/modes.hpp"
#include "scene/sprite.hpp"
#include "texture.hpp"

namespace sf2::scene {

// `[hitaudit]` process-wide hit-row probe switch (probes only; off by
// default). A free toggle so the CLI probe can arm it without any app-layer
// plumbing; `FightController`'s `hit_test` consults it per call.
void set_hit_audit_global(bool enabled);
bool hit_audit_global();

// ---------------------------------------------------------------------------
// Stage <Rules> engine (JS `bb.OE`/`M3`/`xe` L887-894 + manager `du` L894-910).
//
// The JS parses every child of a Fight's <Rules> into a typed rule object
// (`bb.M3` dispatch L888-891 for the item/UI tags, `bb.xe` L891-894 for the
// `ERule*` combat tags) and keeps them in `du.Ae`; the active subset is the
// one that passes the per-round `kI` (Round attr, `Lb.kI` L846) and `Ti`
// (power range, `Lb.Ti`/`c_a` L846) gates (`du.osb` L898). `du.f_a`
// (L896-897) runs the per-round rule effects; `du.F1` (L897) calls each
// rule's `Zk`; `du.Ih(1,3,ze)` (L896, dispatched from `ca.ia` L389
// `PC(1,3)`) + `nj.hh` (L885-886) is the per-frame Ringout detection.
// `du.Oob` (L901) applies a fired rule and `ca.BT` (L392-393) records the
// round `ey`.
//
// The native keeps the FULL dispatch (every tag maps to a kind so a new rule
// plugs in without touching the parser) and now evaluates the rules the JS
// fight sim actually runs: the per-frame pass (`du.Ih(1,3,ze)` L896) for the
// field-exit detector (Ringout, with the node-zone exit) and the HotGround
// timer (with the `en.ZZa` `<Node>` zone test and `en` `Voa` animation gate);
// the per-round Zk apply pass (`du.F1(a)` L897) for Attributes /
// RemoveInterval / RechargeMagicEachRound / Tactic / Resistance /
// Invulnerability and the InvertJoystick `Iga` flag (`ca.LBa` L399 consumes
// it in the input path); and the landed-hit pass (`ca.Cgb` -> `PC(5/6/11)`
// L396/L423) for Regeneration / LifeSteal / Points / WinCombo / WinShock.
// The ApplyTo/Round/Eclipse/Death gating and the `<Level>` power range are
// live. The animation-scoped LoseFall (`jn`, arm + `Rba` zone, cp==4 anim
// match and the cp==7 reaction-start pulse), the Combo/Crazy `ws` mutuality
// (`$m`/`an` via `du.kZ`) and Invulnerability's `Zk` (`gn.ws=true`) are now
// implemented. WinStyle (`tj`) is now fired on the `z3` style-level edge
// (`apply_hit`: slot 3 publish + `PC(8, side)` -> `tj.hh(xP=dz>=BVa)`).
// Still parsed + gated but inert (OPEN, cited below):
// RatingEvaluation (UI), DamageFactor (no per-interval `Cea` setter; A5),
// Darkness / RandomArea / LightInTheDarkness (render-side), and
// the perk/UI/item rules. `<ComplexRule>`/`<RandomRule>` child rules are
// now expanded by the shared parser (modes.hpp `append_rule_element`,
// `hp` direct-children semantics): `<ComplexRule>` flattens its children
// (JS `nh.parse` L853) and `<RandomRule>` flattens its direct children as
// pick-one choices (JS `pn.parse` L879); the choice is drawn at round start
// via `Da.pg.jf()` (`rules_begin_round`, the `Da.pg` analog `roll01_`).
// Shipped pattern is `RandomRule > ComplexRule` (407 wrappers across
// Duel / Duel_INTERMISSION / FINAL_BATTLE / C3_Challenge / C3_Duel).
// JS-EXACT STREAM: `du.qob` (L38074, called by `du.rob` L38088 at every round
// start) reseeds the shared stream from the WALL CLOCK — `Da.rL()` (L97723) =
// `Da.pg.sL(ed.getDate().getTime())`, NOT a draw — then `du.DKa(1)` picks the
// `Zsa==1` (`Refresh!=EachRound`) groups at round 1 and `du.DKa(2)` the
// `Zsa==2` (`Refresh="EachRound"`) groups every round; each `pn.M4` (L37907)
// draws `eligible.length*Da.pg.jf()|0`. The port does the same on the OWNED
// `DaPrng` (`Da.pg` analog): the frozen-clock reseed (`kRoundClockSeed`) then
// one draw per eligible group, matching the JS draw ORDER/VALUES. The
// `cl.pmb`/`cl.qmb` draw-based reseeds (`cl.$Ja`, L58953) apply ONLY to a
// replay record (`ob != null`) and are therefore not modeled for the shipped
// single fights. Still OPEN: `NoDoubles` across battles (one pick per group
// per fight).
// ---------------------------------------------------------------------------
enum class FightRuleKind : int {
    none = 0,
    // --- `bb.M3` (L888-891): item/UI/wrapper tags (JS `Lb` base) ---------
    require_item, equip_item, random_acquired_item, no_button, no_animation,
    random_rule, complex_rule, rules_with_conditions, description,
    change_fight, currency_cost, raid_currency_cost, avatar, name,
    // --- `bb.xe` (L891-894): `ERule*` combat tags (JS `Ga` base) ---------
    attributes, combo, crazy, damage_factor, darkness, hot_ground,
    invert_joystick, invulnerability, life_steal, light_in_the_darkness,
    lose_fall, no_bullets_replenishment, no_health_bar, no_perks, perk,
    points, pvp, random_area, recharge_magic_each_round, regeneration,
    remove_interval, resistance, ringout, tactic, timeout_win, win_combo,
    win_shock, win_style, rating_evaluation,
};

// `bb.M3` (L888-891) + `bb.xe` (L891-894) tag dispatch. The `ERule*` names
// are the canonical `bb.xe` arguments (e.g. XML `TimeOutWin` ->
// `ERuleTimeoutWin`); the item/UI names are the raw `bb.M3` cases.
inline FightRuleKind fight_rule_kind(const std::string& tag) {
    if (tag == "RequireItem") return FightRuleKind::require_item;
    if (tag == "EquipItem") return FightRuleKind::equip_item;
    if (tag == "RandomAquiredItem") return FightRuleKind::random_acquired_item;
    if (tag == "NoButton") return FightRuleKind::no_button;
    if (tag == "NoAnimation") return FightRuleKind::no_animation;
    if (tag == "RandomRule") return FightRuleKind::random_rule;
    if (tag == "ComplexRule") return FightRuleKind::complex_rule;
    if (tag == "RulesWithConditions") return FightRuleKind::rules_with_conditions;
    if (tag == "Description") return FightRuleKind::description;
    if (tag == "ChangeFight") return FightRuleKind::change_fight;
    if (tag == "CurrencyCost") return FightRuleKind::currency_cost;
    if (tag == "RaidCurrencyCost") return FightRuleKind::raid_currency_cost;
    if (tag == "Avatar" || tag == "ERuleAvatar") return FightRuleKind::avatar;
    if (tag == "Name") return FightRuleKind::name;
    if (tag == "Attributes") return FightRuleKind::attributes;
    if (tag == "Combo") return FightRuleKind::combo;
    if (tag == "Crazy") return FightRuleKind::crazy;
    if (tag == "DamageFactor") return FightRuleKind::damage_factor;
    if (tag == "Darkness") return FightRuleKind::darkness;
    if (tag == "HotGround") return FightRuleKind::hot_ground;
    if (tag == "InvertJoystick") return FightRuleKind::invert_joystick;
    if (tag == "Invulnerability") return FightRuleKind::invulnerability;
    if (tag == "Lifesteal" || tag == "ERuleLifeSteal")
        return FightRuleKind::life_steal;
    if (tag == "LightInTheDarkness")
        return FightRuleKind::light_in_the_darkness;
    if (tag == "LoseFall") return FightRuleKind::lose_fall;
    if (tag == "NoBulletsReplenishment")
        return FightRuleKind::no_bullets_replenishment;
    if (tag == "NoHealthBar") return FightRuleKind::no_health_bar;
    if (tag == "NoPerks") return FightRuleKind::no_perks;
    if (tag == "Perk") return FightRuleKind::perk;
    if (tag == "Points") return FightRuleKind::points;
    if (tag == "Pvp") return FightRuleKind::pvp;
    if (tag == "RandomArea") return FightRuleKind::random_area;
    if (tag == "RechargeMagicEachRound")
        return FightRuleKind::recharge_magic_each_round;
    if (tag == "Regeneration") return FightRuleKind::regeneration;
    if (tag == "RemoveInterval") return FightRuleKind::remove_interval;
    if (tag == "Resistance") return FightRuleKind::resistance;
    if (tag == "Ringout") return FightRuleKind::ringout;
    if (tag == "SetTactic" || tag == "ERuleTactic")
        return FightRuleKind::tactic;
    if (tag == "TimeOutWin") return FightRuleKind::timeout_win;
    if (tag == "WinCombo") return FightRuleKind::win_combo;
    if (tag == "WinShock") return FightRuleKind::win_shock;
    if (tag == "WinStyle") return FightRuleKind::win_style;
    if (tag == "RatingEvaluation") return FightRuleKind::rating_evaluation;
    return FightRuleKind::none;
}

// One parsed rule (JS `Ga`/`Lb`, L846-848). Fields follow the JS names.
struct FightRule {
    FightRuleKind kind = FightRuleKind::none;
    std::string tag;                 // raw XML tag (debug/log)
    int apply_to = 3;                // `Li` = mc(): 1 Player / 2 Bot / 3 All / 0
    bool active = true;              // `Ga.active`
    bool death = false;              // `gra` (Death attr; Ringout kills on fire)
    // `Round="1|2"` (Lb.TIa L847): `Noa=false`, `lta` holds the numbers.
    bool has_rounds = false;
    std::vector<int> rounds;
    // `Eclipse` (Lb.MIa L847): mode 2 = unset, 1 = false, 0 = true.
    bool eclipse_set = false;
    int eclipse_mode = 2;
    // `Zf(a,0,MAX)` / `<Level Min Max>` power range (`xFa`/`wFa`, L846-847).
    // Filled by modes.hpp flattening the `<Level>` wrapper (`bb.Ajb` L894);
    // absent -> [0, INT_MAX] -> `Ti()` always true. `c_a` compares against
    // `p.o.bb()` = the save's current warrior level (`xf.bb` L129409 =
    // `Ca.level`); the native source is `FighterParams.level` (make_fighter).
    long power_min = 0;
    long power_max = 2147483647L;
    // JS `pn` (`ERuleRandom`, L879): group id + the wrapper's direct-child
    // index this rule came from when nested under a `<RandomRule>` (`pn.Ae`
    // order; `-1` = not random-wrapped). `pn.M4` picks ONE choice per group
    // via `Da.pg.jf()`; only that choice's rules activate. `random_each_round`
    // = `Refresh=="EachRound"` (`pn.Zsa==2`), else the pick is per fight.
    int random_group = -1;
    int random_choice = -1;
    bool random_no_doubles = false;  // `pn.aVa` (`u.ka` NoDoubles)
    bool random_each_round = false;
    // --- Ringout / field-exit detector (JS `nj` L885-886) -----------------
    std::string node;                // `ON` (Node attr; "NPivot")
    std::string axis;                // Axis attr ("X"/"Y"/"")
    float min_x = -1.0e5f;           // `ZG` (of(a,-1E5,1E5) first)
    float max_x = 1.0e5f;            // `BH` (second)
    float min_y = -1.0e5f;           // `dN`
    float max_y = 1.0e5f;            // `HO`
    int sequention_speed = 3;        // `tta` (SequentionSpeed default 3)
    // --- other parsed attrs (registered; effect OPEN) ---------------------
    int frames = 0;                  // HotGround Frames
    float value = 0.0f;              // WinCombo/Points Value
    // `<Description Alias="...">` text (JS `dn.Cg`, L27473-27474): the
    // trial's display key. JS `dl.o7a` (L46742) shows the FIRST active rule's
    // text in the pause dialog and the fight panel (`GD` L46424), so the port
    // keeps it on the rule and exposes the active one from the controller.
    std::string text;
    // `en.Va` (L859) + `fv` (L861-862): HotGround's `<Node>` zones. `Axis=X`
    // fills min_x/max_x (`J`/`N`); `Axis=Y` fills min_y/max_y (`P`/`W`); the
    // other pair keeps the +/-3.4e38 defaults (never outside).
    struct HotZone {
        std::string name;  // `fv.name` (Node Name)
        std::string axis;  // `fv` Axis attr
        float min_x = -3.4028234663852886e38f;  // `J` (Axis X first)
        float max_x = 3.4028234663852886e38f;   // `N` (Axis X second)
        float min_y = -3.4028234663852886e38f;  // `P` (Axis Y first)
        float max_y = 3.4028234663852886e38f;   // `W` (Axis Y second)
    };
    std::vector<HotZone> hot_zones;  // `en.Va` (parsed by `Mia`, L860)
    // --- per-rule effect data (JS per-class parse bodies, L846-913) -------
    // `Zi` (`ERuleAttributes`, L849-850): attr name -> int delta (`wB`).
    // Every attr except Round/ApplyTo/Eclipse/WarriorPower lands here; the
    // `WarriorPower` attr fans out over the `v.wv` align names (L850).
    // Applied per round by `Zi.Zk`.
    std::map<std::string, int> attr_adds;
    // `lj` (`ERuleRemoveInterval`, L883): the interval TYPE code (`a9`):
    // Attack 4 / Block 5 / Invulnerable 6 / None 0 / SelfUninterrupt 3 /
    // Uninterrupt 2 / Unstable 1 (`fe.G0` + `fe` ctor remap, L773-774).
    int remove_interval_type = 0;
    // `pj` (`ERuleTactic`, L911): the tactic name (`CVa`).
    std::string tactic_name;
    // `mj` (`ERuleResistance`, L884): `eta` (Name) + `vX` (Value).
    std::string resist_name;
    float resist_value = 0.0f;
    bool resist_set = false;
    // `kj` (`ERuleRegeneration`, L882): `DUa` (FramesAfterHit), `kVa`
    // (Rate), `MUa` (WeaponStrike).
    int regen_frames_after_hit = 0;
    float regen_rate = 0.0f;
    bool regen_weapon_strike = false;
    // `bj` (`ERuleLifeSteal`, L865): `nUa` (DamagePart).
    float lifesteal_part = 0.0f;
    // `gj` (`ERulePoints`, L871-873): `ZN` (Type 0 Contest / 1 Score),
    // `IW` (Max), the Block/Critical/Shock filters (`eUa/ZTa/fUa/lUa/
    // hUa/vVa`) and `JH` (Defense: 0 HeadDefense / 1 BodyDefense / 2 any).
    int points_type = 0;
    float points_max = 0.0f;
    bool points_has_block = false;
    bool points_block = false;
    bool points_has_crit = false;
    bool points_crit = false;
    bool points_has_shock = false;
    bool points_shock = false;
    int points_defense = 2;
    // `rj` (`ERuleWinCombo`, L912): `pV` (Value).
    float win_combo_value = 0.0f;
    // `tj` (`ERuleWinStyle`, L913): `BVa` (`VIa(Type)`). `hh(a)`
    // (L466765) = `a.xP >= this.BVa`. `a.xP` = the model style score `dz`
    // snapshotted per context (`ca.Ema` L213533 `ze.rl/kl.xP=yb/pb.dz`),
    // and `dz` IS the style level (`B9a` L1044602 = `Sh.bn`). Fired on the
    // `z3` style-change edge (`apply_hit`): slot 3 publish + `PC(8, side)`.
    int win_style_type = 0;
    // `fj` (`ERulePerk`, L868): `perk_name` = the `Name` attr, `perk_set` = the
    // `<Set>` override attrs (JS `.clone(a.A("Set"), a.A("RatingEvaluation"))`).
    // `Alb` (L38384) appends the resolved model to the side's live
    // `parameters.Oa` each round (JS `ca.ZOa` L398-399), so its triggers fire.
    // `ej` (`ERuleNoPerks`, L869) reuses `perk_name` for its `Ba` (the Name
    // that disables matching perks by name OR template via `Mja`/`Gcb`).
    std::string perk_name;
    std::map<std::string, std::string> perk_set;
    // `qn` (`ERuleRatingEvaluation`, L881): `eVa`/`yUa`/`jVa`. The Magic/
    // Ranged variants (`PlayerRatingMagic`/`EnemyRatingMagic`/
    // `PlayerRatingRanged`/`EnemyRatingRanged`) are READ by `qn` but
    // DISCARDED (no assignment), so they are not stored here.
    float player_rating = 0.0f;      // `eVa` (PlayerRating; `u.H(...,0)`)
    float enemy_rating = 0.0f;       // `yUa` (EnemyRating; `u.H(...,0)`)
    float rating_correction = 0.0f;  // `jVa` (RatingCorrection; `u.H(...,0)`)
    // `ln` (`ERuleNoAnimation`, L36786-36791): `VTa` = the `<Name>` attr, the
    // move/animation name the rule BANS. `bb.zva` (L37999-38008) collects the
    // `VTa` of every ACTIVE `VW` entry into `parameters.eK`, and `ra.Hza`
    // (L28904-28913) then drops every move whose `xl` intersects `eK`
    // (`f.jZ` L29535) from `this.model.me`.
    std::string no_animation_name;   // `ln.VTa`
    // `Ce.EM` (L848): the rule's `<Animation Name="..."/>` child names
    // (JS `bn.parse` also folds a top-level `Animation` attr — DamageFactor
    // only, and its effect is OPEN). The animation-scoped rules match the
    // current animation (`Lba`, L848); `Mwa("Physical")` (L866) tests this
    // list for the "Physical" group.
    std::vector<std::string> animations;
    // `bn` (`ERuleDamageFactor`, L436): `damage_animation` = the `Animation`
    // GROUP name (the attr, expanded by `ra.yz` to the group's animations),
    // `damage_factor_value` = `zUa` (`Factor`, default 1),
    // `damage_repeat_factor` = `lVa` (`RepeatFactor`, default 1). Applied by
    // `bn.Zk` (L436) per round to each matching animation's `type == 4`
    // intervals' `Vm(side).bp`.
    std::string damage_animation;
    float damage_factor_value = 1.0f;
    float damage_repeat_factor = 1.0f;
    bool physical = false;   // `Mwa("Physical")` (L866) — gates `Zf(7)`.
    // `jn.tN` (L866): LoseFall armed flag. Armed by the current animation
    // (cp==4 `tN=this.Lba(a.AI)`, L867) or, for a Physical rule, by the
    // fall reaction (cp==7 `tN=!0`, L867).
    bool armed = false;
    // `$m.pV` (L852): Combo `Value`; `an.Upa` (L854): Crazy `VIa(Type)`.
    float combo_value = 0.0f;
    int crazy_style = 0;
    // `De.ws` (L852): the rule's own `ws` flag; `kZ` (L902) ANDs `!e.ws`
    // over the active `wV` (bit 10 = Invulnerability `gn`/Combo `$m`/
    // Crazy `an`) then drives the opposite fighter's `ola`. Set by each
    // rule's `Zk` (Invulnerability true, L863; Combo/Crazy `hh`, L852/L854).
    bool ws = false;
    // --- runtime per-round state (reset by the rule's `Zk`/`reset`) -------
    int hot_time = 0;          // `en.Qe` HotGround countdown (seconds)
    float hot_frac = 0.0f;     // `en.jc` sub-second accumulator
    bool hot_changed = false;  // `en.cK` (timer changed -> spawn effect)
    bool hot_haa = false;      // `en.haa` (L859): reset-pulse latch
    std::string hot_anim;      // last animation (native cp==4 edge: haa=false)
    int regen_counter = 0;     // `kj.jc` frames since the last landed hit
    int points_self = 0;       // `gj.qH` (Li=1) / `gj.gN` (Li=2)
    // `ij` (`ERuleRandomArea`, L876-877): `zaa` (Width) + the `Ei` fade timer.
    // `Ei.pause`/`Qy`/`Bt`/`NJ` = FramesOff / +FadeIn / +FramesOn / +FadeOut;
    // `C7`/`C9` are derived (255 / the two fade spans). `hh` ticks `hc` and
    // yields `yk` (alpha 0..255) + `QB` (gate `g9`); at the cycle wrap `jyb`
    // draws the new center `Vpa` from the rule's own `pX` Rk. `Nma` then
    // publishes the world bounds `c$`/`d$`.
    float area_width = 0.0f;   // `zaa` (Width)
    int area_frames_off = 0;   // `Ei.pause` (FramesOff)
    int area_fade_in = 0;      // `Ei.Qy - pause` (FadeIn)
    int area_frames_on = 0;    // `Ei.Bt - Qy` (FramesOn)
    int area_fade_out = 0;     // `Ei.NJ - Bt` (FadeOut)
    int area_hc = 0;           // `hc` (frame counter)
    float area_pos = 0.0f;     // `Vpa` (center; 0 until the first `jyb`)
    float area_alpha = 0.0f;   // `yk` (0..255)
    bool area_on = false;      // `QB` (gate `g9`)
    float area_center_min = 0.0f;  // `cpa` (`ij.Zk`)
    float area_center_max = 0.0f;  // `bpa` (`ij.Zk`)
    // `$i` (`ERuleDarkness`, L856): the `Gi` fade timer + `yk`/`hc`/`$r`.
    int dark_last_light = 0;   // `Gi.pause` (LightLasting)
    int dark_on = 0;           // `Gi.Qy - pause` (DarkOn)
    int dark_last = 0;         // `Gi.Bt - Qy` (DarkLasting)
    int dark_light_on = 0;     // `Gi.NJ - Bt` (LightOn)
    int dark_hc = 0;           // `hc`
    float dark_alpha = 0.0f;   // `yk` (0..255)
};

// True for the rules that extend JS `Ga` (the `bb.xe` combat rules that
// carry `ApplyTo`/`mc()` and are split by `du.o4` L909 when ApplyTo=All).
// The `bb.M3` item/UI wrappers (`Lb`/`nh`/`pn`/`qn`) return false.
inline bool fight_rule_is_combat(FightRuleKind k) {
    switch (k) {
        case FightRuleKind::attributes:
        case FightRuleKind::combo:
        case FightRuleKind::crazy:
        case FightRuleKind::damage_factor:
        case FightRuleKind::darkness:
        case FightRuleKind::hot_ground:
        case FightRuleKind::invert_joystick:
        case FightRuleKind::invulnerability:
        case FightRuleKind::life_steal:
        case FightRuleKind::light_in_the_darkness:
        case FightRuleKind::lose_fall:
        case FightRuleKind::no_bullets_replenishment:
        case FightRuleKind::no_health_bar:
        case FightRuleKind::no_perks:
        case FightRuleKind::perk:
        case FightRuleKind::points:
        case FightRuleKind::pvp:
        case FightRuleKind::random_area:
        case FightRuleKind::recharge_magic_each_round:
        case FightRuleKind::regeneration:
        case FightRuleKind::remove_interval:
        case FightRuleKind::resistance:
        case FightRuleKind::ringout:
        case FightRuleKind::tactic:
        case FightRuleKind::timeout_win:
        case FightRuleKind::win_combo:
        case FightRuleKind::win_shock:
        case FightRuleKind::win_style:
            return true;
        default:
            return false;
    }
}

// `bb.xe` ApplyTo code (L891): Player=1, Bot=2, All=3, anything else=0.
inline int fight_rule_apply_to(const std::map<std::string, std::string>& a) {
    const auto it = a.find("ApplyTo");
    const std::string v = it != a.end() ? it->second : std::string("All");
    if (v == "Player") return 1;
    if (v == "Bot") return 2;
    if (v == "All") return 3;
    return 0;
}

inline bool fight_rule_bool(const std::map<std::string, std::string>& a,
                            const char* key, bool def) {
    const auto it = a.find(key);
    if (it == a.end()) return def;
    const std::string& v = it->second;
    return v == "1" || v == "true" || v == "True";
}

inline float fight_rule_float(const std::map<std::string, std::string>& a,
                              const char* key, float def) {
    const auto it = a.find(key);
    if (it == a.end()) return def;
    try {
        return std::stof(it->second);
    } catch (...) {
        return def;
    }
}

inline int fight_rule_int(const std::map<std::string, std::string>& a,
                          const char* key, int def) {
    const auto it = a.find(key);
    if (it == a.end()) return def;
    try {
        return std::stoi(it->second);
    } catch (...) {
        return def;
    }
}

// `bb.VIa` (L891): the style `Type` attr -> code (Turtle 0, Hard 1, Brutal 2,
// Aggressive 3, Crazy 4, Fantastic 5; unknown/default -> 0). Shared by the
// WinStyle `BVa` (L913) and the Crazy `Upa` (L854).
inline int fight_rule_style_type(const std::map<std::string, std::string>& a) {
    const auto it = a.find("Type");
    const std::string t = it != a.end() ? it->second : std::string();
    return t == "Turtle" ? 0 : t == "Hard" ? 1 : t == "Brutal" ? 2
         : t == "Aggressive" ? 3 : t == "Crazy" ? 4
         : t == "Fantastic" ? 5 : 0;
}

// `bb.M3`/`bb.xe` -> `Ga`/`Lb` constructor (L885-894): parse one StageRule.
inline FightRule parse_fight_rule(const StageRule& sr) {
    FightRule r;
    r.kind = fight_rule_kind(sr.tag);
    r.tag = sr.tag;
    // `ln` (L36786-36791): `VTa` = the `<Name>` attr — the banned move name.
    // Read BEFORE the `kind == none` early return (the tag is not in
    // `fight_rule_kind`), so `rules_` carries it for `bb.zva`.
    if (sr.tag == "NoAnimation" || sr.tag == "ERuleNoAnimation") {
        const auto nit = sr.attrs.find("Name");
        if (nit != sr.attrs.end()) r.no_animation_name = nit->second;
    }
    if (r.kind == FightRuleKind::none) return r;
    // `dn.parse` (L27472-27474): `<Description Alias="...">` -> `Cg`.
    if (r.kind == FightRuleKind::description) {
        const auto ait = sr.attrs.find("Alias");
        if (ait != sr.attrs.end()) r.text = ait->second;
    }
    // `Ce.c4a`/`Mwa` (L848/L866): the rule's animation list + the
    // `Physical` group test (gates LoseFall's `Zf(7)` registration).
    r.animations = sr.animations;
    for (const std::string& n : r.animations) {
        if (n == "Physical") { r.physical = true; break; }
    }
    r.apply_to = fight_rule_apply_to(sr.attrs);
    r.death = fight_rule_bool(sr.attrs, "Death", false);
    r.eclipse_set = sr.attrs.find("Eclipse") != sr.attrs.end();
    if (r.eclipse_set) {
        r.eclipse_mode = fight_rule_bool(sr.attrs, "Eclipse", false) ? 0 : 1;
    }
    // `Round="1|2"` (Lb.TIa L847): non-empty -> lta list.
    const auto rit = sr.attrs.find("Round");
    if (rit != sr.attrs.end() && !rit->second.empty()) {
        r.has_rounds = true;
        std::string s = rit->second;
        std::size_t p = 0;
        while (p <= s.size()) {
            const std::size_t q = s.find('|', p);
            const std::string tok = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
            try {
                r.rounds.push_back(std::stoi(tok));
            } catch (...) {
            }
            if (q == std::string::npos) break;
            p = q + 1;
        }
    }
    // `nj.parse` (L886)/`jn.parse` (L868): Node + Axis + Min/Max.
    const auto nit = sr.attrs.find("Node");
    if (nit != sr.attrs.end()) r.node = nit->second;
    const auto ait = sr.attrs.find("Axis");
    if (ait != sr.attrs.end()) r.axis = ait->second;
    // `jn` ctor (L866) seeds the four bounds `BH=-1E5; ZG=1E5; HO=-1E5;
    // dN=1E5` (the reversed "always outside once armed" zone); `nj` ctor
    // (L885) keeps the normal `-1E5..1E5`. `of(a,1E5,-1E5)` (L867) -> Min
    // default +1E5, Max default -1E5 for LoseFall; `of(a,-1E5,1E5)` (L886)
    // for Ringout.
    const bool lose_fall = (r.kind == FightRuleKind::lose_fall);
    if (lose_fall) {
        r.min_x = 1.0e5f;
        r.max_x = -1.0e5f;
        r.min_y = 1.0e5f;
        r.max_y = -1.0e5f;
    }
    const float mn = fight_rule_float(sr.attrs, "Min", lose_fall ? 1.0e5f : -1.0e5f);
    const float mx = fight_rule_float(sr.attrs, "Max", lose_fall ? -1.0e5f : 1.0e5f);
    if (r.axis == "X") {  // JS: only Axis=X fills ZG/BH (L886/L867)
        r.min_x = mn;
        r.max_x = mx;
    } else if (r.axis == "Y") {  // JS: Axis=Y fills dN/HO
        r.min_y = mn;
        r.max_y = mx;
    }
    r.sequention_speed = fight_rule_int(sr.attrs, "SequentionSpeed", 3);
    r.frames = fight_rule_int(sr.attrs, "Frames", 0);
    r.value = fight_rule_float(sr.attrs, "Value", 0.0f);
    // `en.Mia` (L860) + `fv` (L861-862): the HotGround `<Node>` zones. Only
    // the `Axis`-named pair is filled; the other keeps +/-3.4e38 (JS leaves
    // J/N or P/W untouched). `of` (L16) gave Min -> first, Max -> second.
    if (r.kind == FightRuleKind::hot_ground) {
        for (const StageRule::Zone& z : sr.zones) {
            FightRule::HotZone hz;
            hz.name = z.name;
            hz.axis = z.axis;
            if (z.axis == "X" || z.axis == "x") {
                hz.min_x = z.min;   // `J`
                hz.max_x = z.max;   // `N`
            }
            if (z.axis == "Y" || z.axis == "y") {
                hz.min_y = z.min;   // `P`
                hz.max_y = z.max;   // `W`
            }
            r.hot_zones.push_back(std::move(hz));
        }
    }
    // `<Level Min Max>` wrapper range (`bb.Ajb` L894 via `Zf(a,0,MAX)`, a
    // Min/Max ATTR read; modes.hpp flattens the wrapper into this rule).
    r.power_min = sr.power_min;
    r.power_max = sr.power_max;
    // `pn` RandomRule group/choice (modes.hpp flattens the wrapper; the
    // activation pick is `FightController::rules_begin_round`).
    r.random_group = sr.random_group;
    r.random_choice = sr.random_choice;
    r.random_no_doubles = sr.random_no_doubles;
    r.random_each_round = sr.random_each_round;
    // --- per-rule parse (JS per-class constructors/parse) -----------------
    if (r.kind == FightRuleKind::attributes) {
        // `Zi.parse` (L850): `wB` starts with the `v.wv` align names at 0;
        // every attr except Round/ApplyTo/Eclipse/WarriorPower adds its int.
        static const char* kWvNames[] = {
            "WeaponDamage", "UnarmedDamage", "BodyDefense", "HeadDefense",
            "RangedDamage", "MagicDamage", "EnchantmentResistance"};
        for (const char* n : kWvNames) r.attr_adds[n] = 0;
        for (const auto& kv : sr.attrs) {
            if (kv.first == "Round" || kv.first == "ApplyTo" ||
                kv.first == "Eclipse" || kv.first == "WarriorPower")
                continue;
            int v = 0;
            try { v = static_cast<int>(std::stof(kv.second)); } catch (...) {}
            r.attr_adds[kv.first] += v;
        }
        const auto wp = sr.attrs.find("WarriorPower");
        if (wp != sr.attrs.end()) {
            int v = 0;
            try { v = static_cast<int>(std::stof(wp->second)); } catch (...) {}
            for (const char* n : kWvNames) r.attr_adds[n] += v;
        }
    } else if (r.kind == FightRuleKind::remove_interval) {
        // `lj.parse` (L883): the Type attr -> `a9`.
        const auto it = sr.attrs.find("Type");
        const std::string t = it != sr.attrs.end() ? it->second : std::string();
        r.remove_interval_type = t == "Attack" ? 4 : t == "Block" ? 5
                              : t == "Invulnerable" ? 6 : t == "SelfUninterrupt" ? 3
                              : t == "Uninterrupt" ? 2 : t == "Unstable" ? 1 : 0;
    } else if (r.kind == FightRuleKind::tactic) {
        // `pj.parse` (L911): the Name attr -> `CVa`.
        const auto it = sr.attrs.find("Name");
        if (it != sr.attrs.end()) r.tactic_name = it->second;
    } else if (r.kind == FightRuleKind::resistance) {
        // `mj.parse` (L884): Name -> `eta`, Value -> `vX` (clamped >= 0).
        const auto it = sr.attrs.find("Name");
        if (it != sr.attrs.end()) r.resist_name = it->second;
        r.resist_value = fight_rule_float(sr.attrs, "Value", 0.0f);
        if (r.resist_value < 0.0f) r.resist_value = 0.0f;
        r.resist_set = true;
    } else if (r.kind == FightRuleKind::regeneration) {
        // `kj.parse` (L882): FramesAfterHit/Rate/WeaponStrike.
        r.regen_frames_after_hit =
            fight_rule_int(sr.attrs, "FramesAfterHit", 0);
        r.regen_rate = fight_rule_float(sr.attrs, "Rate", 0.0f);
        r.regen_weapon_strike =
            fight_rule_bool(sr.attrs, "WeaponStrike", false);
    } else if (r.kind == FightRuleKind::life_steal) {
        // `bj.parse` (L865): DamagePart -> `nUa`.
        r.lifesteal_part = fight_rule_float(sr.attrs, "DamagePart", 0.0f);
    } else if (r.kind == FightRuleKind::points) {
        // `gj.parse` (L872-873): Type Contest/Score, Max, the filters.
        const auto tt = sr.attrs.find("Type");
        const std::string t = tt != sr.attrs.end() ? tt->second
                                                   : std::string("Contest");
        r.points_type = t == "Score" ? 1 : 0;
        r.points_max = fight_rule_float(sr.attrs, "Max", 0.0f);
        r.points_has_block = sr.attrs.find("Block") != sr.attrs.end();
        r.points_block = fight_rule_bool(sr.attrs, "Block", false);
        r.points_has_crit = sr.attrs.find("Critical") != sr.attrs.end();
        r.points_crit = fight_rule_bool(sr.attrs, "Critical", false);
        r.points_has_shock = sr.attrs.find("Shock") != sr.attrs.end();
        r.points_shock = fight_rule_bool(sr.attrs, "Shock", false);
        const auto di = sr.attrs.find("Defense");
        const std::string df = di != sr.attrs.end() ? di->second : std::string();
        r.points_defense = df == "BodyDefense" ? 1 : df == "HeadDefense" ? 0 : 2;
    } else if (r.kind == FightRuleKind::combo) {
        // `$m.parse` (L852): `Value` -> `pV`. `De.Zk`/`hh` (L852) derive the
        // per-side `ws` from `NZ < pV` (the `kZ` mutuality, L902).
        r.combo_value = fight_rule_float(sr.attrs, "Value", 0.0f);
    } else if (r.kind == FightRuleKind::crazy) {
        // `an.parse` (L854): `bb.VIa(Type)` -> `Upa`. `hh` (L854) derives
        // `ws` from `xP < Upa`.
        r.crazy_style = fight_rule_style_type(sr.attrs);
    } else if (r.kind == FightRuleKind::win_combo) {
        // `rj.parse` (L912): Value -> `pV`.
        r.win_combo_value = fight_rule_float(sr.attrs, "Value", 0.0f);
    } else if (r.kind == FightRuleKind::win_style) {
        // `tj.parse` (L913) via `bb.VIa` (L891): Type -> `BVa`.
        r.win_style_type = fight_rule_style_type(sr.attrs);
    } else if (r.kind == FightRuleKind::damage_factor) {
        // `bn.parse` (L436508): `ra.yz(attributes.get("Animation") ?? "", EM)`
        // expands the `Animation` GROUP name into the animation list `EM`
        // (union with any `<Animation Name>` child expansions, `ra.yz` L848),
        // `this.zUa = u.H(attributes.get("Factor"), 1)`,
        // `this.lVa = u.H(attributes.get("RepeatFactor"), 1)`.
        // `bn.Zk` (L436) then walks each animation's intervals and, for
        // `type == 4`, sets `Cea(Li).bp = zUa` (+ `JU/KU`, `Rja = lVa`).
        // Shipped `stages.xml` (9 `THROWS_ONLY` blocks, 54 rules): `Throw`
        // Factor=1, `Punch`/`Kick`/`Weapon`/`Missile`/`Magic` Factor=0, all
        // ApplyTo=Player; no `RepeatFactor` anywhere (so `Vm.XL`'s
        // `bp *= Rja` is a no-op on shipped data).
        const auto an = sr.attrs.find("Animation");
        if (an != sr.attrs.end()) r.damage_animation = an->second;
        r.damage_factor_value = fight_rule_float(sr.attrs, "Factor", 1.0f);
        r.damage_repeat_factor = fight_rule_float(sr.attrs, "RepeatFactor", 1.0f);
    } else if (r.kind == FightRuleKind::rating_evaluation) {
        // `qn` ctor (L881): eVa/yUa/jVa via `u.H` (parseFloat, default 0).
        r.player_rating = fight_rule_float(sr.attrs, "PlayerRating", 0.0f);
        r.enemy_rating = fight_rule_float(sr.attrs, "EnemyRating", 0.0f);
        r.rating_correction = fight_rule_float(sr.attrs, "RatingCorrection", 0.0f);
    } else if (r.kind == FightRuleKind::perk) {
        // `fj.parse` (L868): `Name` -> the resolved perk model, `<Set>`/
        // `<RatingEvaluation>` cloned onto it. `Alb`/`rmb` (L38384) append it
        // to the side's live `parameters.Oa` each round.
        const auto it = sr.attrs.find("Name");
        if (it != sr.attrs.end()) r.perk_name = it->second;
        r.perk_set = sr.perk_set;
    } else if (r.kind == FightRuleKind::no_perks) {
        // `ej` ctor (L869): `Ba` = the `Name` attr; `zlb`/`BY` (L38366) put it
        // in the side's `ZR` disable list (matched by name OR template).
        const auto it = sr.attrs.find("Name");
        if (it != sr.attrs.end()) r.perk_name = it->second;
    } else if (r.kind == FightRuleKind::random_area) {
        // `ij.parse` (L876-877): `zaa=u.H(Width)`; `Ei.pause=FramesOff`,
        // `Ei.Qy=pause+FadeIn`, `Ei.Bt=Qy+FramesOn`, `Ei.NJ=Bt+FadeOut`.
        r.area_width = fight_rule_float(sr.attrs, "Width", 0.0f);
        r.area_frames_off = fight_rule_int(sr.attrs, "FramesOff", 0);
        r.area_fade_in = fight_rule_int(sr.attrs, "FadeIn", 0);
        r.area_frames_on = fight_rule_int(sr.attrs, "FramesOn", 0);
        r.area_fade_out = fight_rule_int(sr.attrs, "FadeOut", 0);
    } else if (r.kind == FightRuleKind::darkness) {
        // `$i.parse` (L856): `Gi.pause=LightLasting`,
        // `Gi.Qy=pause+DarkOn`, `Gi.Bt=Qy+DarkLasting`,
        // `Gi.NJ=Bt+LightOn`.
        r.dark_last_light = fight_rule_int(sr.attrs, "LightLasting", 0);
        r.dark_on = fight_rule_int(sr.attrs, "DarkOn", 0);
        r.dark_last = fight_rule_int(sr.attrs, "DarkLasting", 0);
        r.dark_light_on = fight_rule_int(sr.attrs, "LightOn", 0);
    }
    // ApplyTo overrides from the `bb.xe` dispatch (L891-893): Points is
    // always All (`new gj(b,3)`) -> split; Darkness always Player
    // (`new $i(b,1)`); Tactic defaults Bot (`new pj(b)`).
    if (r.kind == FightRuleKind::points) r.apply_to = 3;
    else if (r.kind == FightRuleKind::darkness) r.apply_to = 1;
    // `ij` ctor (L876): `super("ERuleRandomArea",1,a)` hardcodes Li=1, and
    // `du.OK` (`o4(a,!0)`) never splits it, so pin it to Player to keep the
    // generic ApplyTo=All split (`fight_rules_split`) from duplicating it.
    else if (r.kind == FightRuleKind::random_area) r.apply_to = 1;
    else if (r.kind == FightRuleKind::tactic) r.apply_to = 2;
    // `qj` ctor (L912): TimeOutWin forces `Li=1` (player wins on timeout;
    // `Yu=false` -> `wfa()` = 1 -> E3a `a=true`).
    if (r.kind == FightRuleKind::timeout_win) r.apply_to = 1;
    // `gn.Fbb` (L863): Invulnerability swaps its side at construction
    // (`Li==1 -> 2`, `Li==2 -> 1`) — the `kZ` pass reads `mc()` on one side
    // and calls `ola` on the OTHER (`Rea(a==1?2:1)`), so the swap makes
    // `ApplyTo=Player` grant the PLAYER the `ws` (shock-immunity) flag.
    // Shipped rules are Player/Bot only (54/54); ApplyTo=All (none shipped)
    // is split by `du.o4` into base `De` copies in JS — not replicated here.
    if (r.kind == FightRuleKind::invulnerability) {
        if (r.apply_to == 1) r.apply_to = 2;
        else if (r.apply_to == 2) r.apply_to = 1;
    }
    return r;
}

// `du.o4` (L909): an ApplyTo=All combat rule is split into two copies with
// `Li=1`/`Li=2` (`b.BLa(1); c.BLa(2)`) so each tracks one fighter.
inline std::vector<FightRule> fight_rules_split(const FightRule& r) {
    std::vector<FightRule> out;
    if (fight_rule_is_combat(r.kind) && r.apply_to == 3) {
        FightRule a = r; a.apply_to = 1;
        FightRule b = r; b.apply_to = 2;
        out.push_back(a);
        out.push_back(b);
    } else {
        out.push_back(r);
    }
    return out;
}

// `du.osb` (L898): `active = kI(cz) && Ti()`. `kI` = the Round attr
// membership (`Lb.kI` L846); `Ti` = the power range `[xFa,wFa]` (`Lb.c_a`
// L846). `power` is `p.o.bb()` = the save's current warrior level
// (`xf.bb` L129409 = `Ca.level`); the native callers pass the player's
// `FighterParams.level` (the port's warrior-level analog).
inline bool fight_rule_gate(const FightRule& r, int round, long power) {
    if (r.has_rounds) {
        bool found = false;
        for (int rr : r.rounds) {
            if (rr == round) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    if (power < r.power_min || power > r.power_max) return false;
    return true;
}

// JS `p.Wab` (L181-183) builds the `Df` table and `b0(a)` (L180) looks a KIND
// up in it, defaulting to "FightNone". `Lc.pkb` (L1407) is the single consumer
// that stamps it: `this.type = p.F().b0(a)` where `a` is the `<Battle Type>`
// attribute - so the stages.xml KIND token (`DUMMY` / `BOSSES` / `SURVIVAL`)
// maps to the canonical fight type every `Da.type` consumer switches on
// (`ca.kg` L387, `e$a` L383, the `lm` ERuleBattleType rule L740, `cl` L1416,
// the `jk` roster L2107, `bi` L2134). Unknown / absent -> "FightNone".
inline std::string battle_type_for_kind(const std::string& kind) {
    struct KindType { const char* kind; const char* type; };
    static const KindType kWab[] = {
        {"DUMMY", "FightNone"},
        {"TUTORIAL", "FightTutorial"},
        {"CHALLENGE", "FightChallenge"},
        {"BOSSES", "FightBosses"},
        {"TOURNAMENT", "FightTournament"},
        {"STORY", "FightStory"},
        {"SURVIVAL", "FightSurvival"},
        {"TACTICS", "FightFriendly"},
        {"AUTO", "FightAuto"},
        {"AI", "FightAi"},
        {"HIDDEN", "FightUnregister"},
        {"FAKE", "FightFake"},
        {"PVP", "FightPVP"},
        {"PERIODIC", "FightPeriodic"},
        {"FINAL_BATTLE", "FightFinal"},
        {"FINAL_BATTLE_REPLAYABLE", "FightFinalReplayable"},
        {"BOSSES_INTERMISSION", "FightBossesIntermission"},
        {"REPLAYABLE", "FightReplayable"},
        {"BOSSES_REPLAYABLE", "FightBossesReplayable"},
        {"FINAL_BATTLE_TITAN", "FightFinalTitan"},
        {"RAID", "FightRaid"},
    };
    for (const KindType& kt : kWab) {
        if (kind == kt.kind) return kt.type;
    }
    return "FightNone";  // `b0` L180: no match -> "FightNone"
}

// True under `--replay <input-tape>` (main.cpp sets SF2_INPUT_TAPE_REPLAY):
// the JS capture behind the replay gates created its fighters one frame
// earlier than the direct --fight captures of the same battle (lead-in
// 131 vs 130 steps) - the warmup top-up target keys on this.
bool input_tape_replay();

// The battle parameters (JS `Da`, L1418-1424): the fight's config read from
// the stages.xml <Fight> element.
struct BattleParams {
    std::string name;         // "Training" / "BOSS_LYNX"
    std::string type;         // "FightNone" / "FightTutorial" / "FightBosses"...
    std::string location;     // "dojo" / "moon" / ...
    int rounds = 2;           // `pT`  <Fight Rounds="2"> — the ROUNDS-TO-WIN
                              // (the fight ends when a fighter wins this many)
    int round_time = 99;      // `R4`  <Fight RoundTime="99"> (seconds) — the
                              // HUD countdown (JS `$t.gma` / `Sf.iPa`)
    float health_recovery = 1.0f;  // `qDa` <Battle HealthRecovery=".."> (default 1)
    bool timeout_rule = false;     // `ERuleTimeoutWin` — when set, a round ends
                              // when the HUD timer reaches 0 (JS `BT` sets
                              // `ey=2` for the TimeoutWin rule). The shipped
                              // stages use NO timeout rule — rounds end on KO.
    // `ERuleRingout` — the stage fight's `<Ringout Node=".." Axis="X"
    // Min=".." Max=".." ApplyTo=".."/>` rule (stages.xml, e.g. L2238
    // `Min="-600" Max="600"`). JS `nj` (L885-886): `ZG`/`BH` = the Axis=X
    // Min/Max (`of(a,-1E5,1E5)`, `of` def: first=Min, second=Max), `tta` =
    // `SequentionSpeed` (default 3). Absent element => no rule => no marker.
    // Filled by `apply_stage_ringout_rule` from StageFight.rules and fed to
    // set_ringout_rule each round (presentation only).
    bool ringout_rule = false;
    float ringout_min_x = -1.0e5f;  // JS `ZG` (`of` Min default -1E5, L886)
    float ringout_max_x = 1.0e5f;   // JS `BH` (`of` Max default 1E5, L886)
    float ringout_speed = 3.0f;     // JS `tta` (SequentionSpeed default 3, L886)
    // The FULL parsed stage <Rules> set (JS `du.Ae`): every tag dispatched
    // via `bb.M3`/`bb.xe`, ApplyTo=All split into two (`du.o4`), with the
    // Round/Eclipse/Death gating attrs. Filled by `apply_stage_ringout_rule`
    // from StageFight.rules; the controller runs the sim-relevant subset
    // (Ringout/TimeOutWin) with JS-exact result mapping.
    std::vector<FightRule> rules;
    // The SAME `<Rules>` set WITHOUT the ApplyTo=All split: one entry per
    // dispatched `bb.OE` child (`bb.M3`/`bb.xe`), which is exactly what the
    // battle config's own list holds (JS `dl.OK` L59472 -> `dl.Ae`/`dl.CV`;
    // `dl.jh()` L59361 = `p.o.Yh ? CV : Ae`). A `<RandomRule>` wrapper counts
    // as ONE entry (JS `du.OK` L38451 pushes the `pn` wrapper into `dl.Ae`,
    // never its children). The split lives only in the runtime dispatcher
    // (`du.o4` L38526 -> `du.Ae`), NOT in `Da.jh()`. `dump_state_frame`
    // reports THIS list so the diff matches the oracle's `fight.Da.jh()`.
    std::vector<FightRule> rule_children;
    // Fight-level spawn positions. JS `Bf.zjb` L476 stores the ModelsViewer
    // `PlayerPositionX/Y` into `location.Yia` and `EnemyPositionX/Y` into
    // `location.B_`; JS L381 then spawns the player (`kc`) at `Yia` and the
    // enemy (`Zb`) at `B_`. So the fight roles FOLLOW the ModelsViewer
    // labels: dojo player (690,-93) / enemy (973,-105). (The oracle dump's
    // `id` labels are swapped — its 15-bone Punchbag sits at x=973 = the
    // enemy — which is what the deleted comment got wrong.) The caller
    // sources these from LocationScene (screens.cpp); the defaults are the
    // dojo values.
    float player_spawn_x = 690.0f, player_spawn_y = -93.0f;
    float enemy_spawn_x = 973.0f, enemy_spawn_y = -110.0f;
    int max_hp = 100;         // demo HP cap (the game stores HP in the save)
    // JS `ur` L194-195: `Fj = NotAI==null`, `QD = NotAnimation==null`. A
    // stage Warrior with NotAI="1" gets NO AiController (the dummy never
    // selects a move); NotAnimation="1" keeps it at the BIND pose (no
    // stance-idle clip). Resolved from the battle's first <Warrior>
    // (`battle_warrior`, screens.cpp).
    bool enemy_not_ai = false;
    bool enemy_not_animation = false;
    // The enemy Warrior's OWN equipment, resolved from the stage
    // `<Warrior Template="X"/>` -> `<Template Name="X">` <Items> chain
    // (screens.cpp `battle_warrior` -> `bw.items`). JS `ra.Hza` L684-685
    // builds the move list from the fighter's items (`d.items =
    // a.parameters.jt()`), so the boss must be built from HIS kit (e.g.
    // Man_Kunai -> WEAPON_KUNAI/BODY_SHIN/HELM_GREEN_MASK) and not the
    // hardcoded implicit Fists loadout. Empty (demo callers) keeps the
    // implicit shipped default.
    std::vector<sf2::scene::OwnedItem> enemy_owned;
    // The enemy's move-LIST weapon subtype: the equipped Weapon slot item's
    // `SubType` (JS `Fd` L808 `Hd` slot). Empty -> "Fists".
    std::string enemy_weapon_subtype;
    // The player's resolved `UnarmedDamage` (JS `wd.Fm` L811: item bonus
    // `m7a` + group `g8a` + StartingAttributes + level × LevelAttributeGain)
    // — the bCa balance input, not a tuning knob. Dojo default = 15.
    float player_unarmed_damage = 0.0f;
    // The player's FULL resolved attribute map (JS `wd.Fm` L811: the same
    // `m7a`+`g8a`+StartingAttributes+level×LevelAttributeGain sum, computed
    // for EVERY name in `v.eo.attributes`). The bCa inputs `BodyDefense`,
    // `HeadDefense` and `BlockDamageFactor` live here — without them a landed
    // hit is computed against 0 defense and a 1× block factor (JS-exact
    // values from character_progress.xml: BodyDefense 5+10·lvl, HeadDefense
    // 0+10·lvl, BlockDamageFactor −23219 ⇒ 2^(−2.3219)=0.2× on block). The
    // app layer fills this (character_progress.xml + the save's level/items).
    std::map<std::string, float> player_attrs;
    // The ENEMY's resolved attribute map (JS `ur`+`Fm`): the stage
    // `<Warrior>`/`<Template>` chain attrs with the `WarriorPower` fold for
    // every AlignTargetAttribute (`v.UDa`). The fight path previously seeded
    // the enemy's attrs at 0 (`make_fighter`), so the enemy's `DamageFactor`,
    // `WeaponDamage`, `BodyDefense`, `HeadDefense` and `BlockDamageFactor`
    // were all 0 in `bCa` — the enemy dealt ~0 damage while taking full
    // damage. The app layer fills this (same fold the RATING path uses).
    std::map<std::string, float> enemy_attrs;
    // The fighter's `IY` align-armor rows (JS `xc.IY` -> `damage.hpp`
    // `AlignDelta`), resolved from stages.xml `<AttributesAlign>` (own rows
    // appended after the inherited `Default` template's — see
    // `modes.hpp::stage_warrior_align`). `pAa` reads
    // `(attacker.qb ? defender : attacker).IY`, so in a player-vs-enemy fight
    // the ENEMY's rows always govern the blend; the player set is `Default`'s.
    std::vector<sf2::scene::AlignDelta> player_align;
    std::vector<sf2::scene::AlignDelta> enemy_align;
    // The fighters' `xc.voice` (JS `ur` L186 reads the Warrior's `Voice`
    // attr into `xc.voice`; `Vo` ctor default "" L807). The move actions'
    // `<Sound Voice="Male|Female|MaleLow">` gate compares against it
    // (`fm.fka` L735: `t7 ? true : voice == J8`). The app fills the player's
    // from the save Warrior (`users_default.xml` `<Warrior Voice="Male">`)
    // and the enemy's from the stage Warrior's merged `<Template Voice=..>`
    // (stages.xml). Empty = no voice -> every Voice-gated action silent.
    std::string player_voice;
    std::string enemy_voice;
    // -----------------------------------------------------------------------
    // MULTI-WAVE enemy pipeline (JS `Da.Xs` -> `Da.pf`).
    //
    // `vJa` (L619534) builds the fight's enemy array from EVERY `<Warrior>`
    // of the launched `<Fight>`: `e = v.EQ(a.Xs)` (default branch) and the
    // `ca` ctor stores it as `pf` (`this.pf=c`, L193117). The enemy fought is
    // `pf[Rk]`; `bob` (battle start) sets `Rk=0` / `Zb=pf[0]`, and on a won
    // round `mfb` (L205855) runs `Rk++; Zb=pf[Rk]; Zb.position=location.B_;
    // Zb.ng=b` — the NEXT warrior spawns at the enemy spawn and CARRIES the
    // rounds-won counter. `sR()` (L729205 `Xs.length>1 ? pT>1 : !1`) gates
    // the multi-wave branch (`c`), and `Onb` (L208997) decides the spawn:
    //   a = wo.nB.ng >= round.eL   (a fighter reached Rounds)
    //   b = wo.nB.qb && Rk < pf.length-1  (the PLAYER won and waves remain)
    //   c = Da.sR()
    //   (!a&&c)||(a&&b) -> mfb(!c || c&&kc==wo.nB); c ? ha.lna() : kc.ng=0
    //   a              -> bea(wo.nB)          (battle end)
    //   else           -> XF(!1); ZK(); NA(); Z2()   (next round, same enemy)
    // So a PLAYER round-win advances the wave (when `!c` it ALWAYS spawns and
    // resets `kc.ng=0`); an ENEMY round-win in a multi-wave fight keeps the
    // SAME enemy for the next round.
    //
    // One row per `<Warrior>`, in document order. The scalar enemy fields
    // above stay the CURRENT wave (index 0 at init) so the non-wave callers
    // (dojo/mode) are untouched.
    struct EnemyWave {
        std::vector<sf2::scene::OwnedItem> owned;  // per-wave items (move list)
        // The warrior's RAW `<Items>` names (XML order, incl. the template
        // chain) — `fighter_model_names` merges the gear model from these
        // (`xc.cM`), exactly as the init path uses `bw.items`.
        std::vector<std::string> item_names;
        std::string weapon_subtype;   // equipped Weapon slot `SubType` ("" -> Fists)
        bool not_ai = false;          // `ur` L194 (`Fj = NotAI==null`)
        bool not_animation = false;   // `ur` L195 (`QD = NotAnimation==null`)
        std::string voice;            // `xc.voice` (template chain)
        std::vector<sf2::scene::AlignDelta> align;  // `xc.IY` (template chain)
        std::string first_name;       // resolved `FirstName` (display/report)
        std::string avatar;           // resolved `Avatar` (display)
        int warrior_power = 0;        // `OU` (raw `WarriorPower`; report only)
        std::string tactic;           // `ur` L194 stage warrior `Tactic`
        // `Wk` (L811) enemy refs: the warrior's own `<Perks>` (with `<Set>`)
        // FIRST, then each equipped item's catalog `Oa` — the exact order
        // `equipped_perks` (screens.cpp) builds. Combined, one list.
        std::vector<sf2::scene::ItemPerkRef> perk_refs;
    };
    std::vector<EnemyWave> enemy_waves;  // `pf` (the launched `<Fight>`'s warriors)
    int enemy_wave = 0;                  // `Rk` (current wave index)
    // `Da.sR()` (L729205): `Xs.length>1 && pT>1`. The multi-wave round branch.
    bool multi_wave = false;
};

// JS `bb.OE` (L887-888) + `bb.M3`/`bb.xe` (L888-894): parse the stage
// fight's `<Rules>` children into `b.rules` (with the ApplyTo split) and
// mirror the FIRST `<Ringout>` into `b.ringout_*` for the marker config.
// `rules` are the parsed `<Rules>` children (StageRule; `parse_stages`
// modes.hpp stores any child tag + attrs). Axis="X" sets `ZG`/`BH` from
// Min/Max (`of(a,-1E5,1E5)` L886; `of` first=Min, second=Max);
// `SequentionSpeed` defaults 3. JS `f_a` (L896-897) uses the FIRST active
// Ringout rule (`a||(a=g, ...)`), so the first match wins. `TimeOutWin`
// (JS `qj` L912) flips `b.timeout_rule` so the timer end is live.
//
// `<Level Min Max>` wrappers (JS `bb.Ajb` L894, `Zf(a,0,MAX)`): modes.hpp
// flattens the wrapper into its child rules and stamps `power_min`/`power_max`
// on each StageRule, so `parse_fight_rule` copies them onto the FightRule and
// `fight_rule_gate` enforces the range against the player's level.
inline void apply_stage_ringout_rule(BattleParams& b,
                                     const std::vector<StageRule>& rules) {
    // Full dispatch (`bb.OE` L887-888): every child -> kind, ApplyTo=All
    // split into the two `BLa(1)`/`BLa(2)` copies (`du.o4` L909).
    b.rules.clear();
    b.rule_children.clear();
    std::map<int, int> group_seen;  // random_group -> index in rule_children
    for (const StageRule& sr : rules) {
        const FightRule r = parse_fight_rule(sr);
        if (r.kind == FightRuleKind::none) continue;
        // The unsplit mirror of `Da.jh()`: non-random rules are one entry
        // each; a `<RandomRule>` wrapper is ONE entry (the group's first
        // child), so its flattened children do not inflate the count.
        if (r.random_group < 0) {
            b.rule_children.push_back(r);
        } else if (group_seen.find(r.random_group) == group_seen.end()) {
            group_seen[r.random_group] = static_cast<int>(b.rule_children.size());
            b.rule_children.push_back(r);
        }
        for (const FightRule& copy : fight_rules_split(r)) {
            b.rules.push_back(copy);
        }
        if (r.kind == FightRuleKind::timeout_win) b.timeout_rule = true;
    }
    // `f_a` (L896-897): the FIRST Ringout rule feeds `H1a(ZG,BH,tta)`. The
    // ApplyTo split means the first copy is the Player-tracking one.
    for (const FightRule& r : b.rules) {
        if (r.kind != FightRuleKind::ringout) continue;
        b.ringout_rule = true;
        b.ringout_min_x = r.min_x;
        b.ringout_max_x = r.max_x;
        b.ringout_speed = static_cast<float>(r.sequention_speed);
        break;
    }
}

// The live round state (JS `$t` L1239).
struct RoundState {
    int number = 0;       // `round` — the current round number (0 before the
                          // first Z2; increments to 1..Rounds)
    // The integer round timer (JS `Sf.iPa` L2036: `--xU`, `NF = xU/60|0`;
    // init `xU = gma*60+1` on reset; the text shows `max(0,NF)`). The HUD
    // and the timeout gate both read NF — the port's old float elapsed
    // timer had NO JS counterpart (`$t.time` is set once in `tx()` and
    // never incremented anywhere in the file).
    int time_xu = 0;      // `xU` — countdown ticks (60/sec)
    int time_nf = 0;      // `NF` — countdown seconds shown + gated
    int length = 0;       // `eL` — Da.pT = Rounds: the ROUNDS-TO-WIN
                          // threshold (JS `Onb` L411: `nB.ng >= round.eL`
                          // ends the battle)
    int gma = 60;         // `gma` — the HUD countdown seconds (Da.R4)
    bool running = false; // `Vt` — the fight timer is running (phase 2)
};

// The fight phases (JS `ca.eu` 0-3).
enum class fight_phase : int {
    idle = 0,          // `eu` 0 — no fight (bob's xF(0) before tx)
    start_stance = 1,  // `eu` 1 — StartStance (fighters at spawn, no input)
    fight = 2,         // `eu` 2 — the round is live
    end_stance = 3,    // `eu` 3 — EndStance (results)
};

// The big center-screen banner (the game's FIGHT!/ROUND N/K.O. overlays —
// JS `Sf`'s round.png labels + the KO slow-mo). A pure PRESENTATION state:
// the banner machine never touches the fight simulation (the pose dump is
// byte-identical with or without it).
// The center-screen banner (JS class `Cr` L2022-2027 — the HUD banner
// state machine with its `type` field):
//   - `round` = JS type 2 (`Cr.tca` L2023, `fu(1.666)` + a 500 ms arm
//     delay): the between-rounds ROUND N plate. Its expiry -> `FNa` (L409)
//     through `ca.vhb` (L410) case 2.
//   - `fight` = the FIGHT! plate. The traced JS takes the
//     `Da.type == "FightNone"` branch of `kg` (L387: `this.xF(2)` straight
//     from the stance end — `oracle_pose.jsonl` shows `phase` 1 -> 2 at
//     f=134), so this plate is display-only for the port's fight; its hold
//     is the JS standard `fu(1.166)` (`Cr.Zy` L2024).
//   - `ko` = the finish plate (JS `Cr.GZ` L2024 type 6/7, `fu(1.166)`).
//   - `victory`/`defeat` = the battle end, no timer (the results screen
//     takes over).
// The JS `Cr` plate SET is callout ATLAS ART only: `y.BQa="round"`,
// `y.uQa="fight"`, `y.zQa="perfect"`, `y.wQa="great"`, `y.DQa="timesup"`,
// `y.AQa="ringout"`, `y.Kna="label_lose"`, `y.Lna="label_win"` (L2021-2024).
// There is NO "ROUND"/"FIGHT!"/"VICTORY"/"DEFEAT" TEXT anywhere in
// sf2.502f0946.js (0 occurrences) — the port draws the plate frames, never
// invented strings.
enum class banner_kind : int {
    none = 0,   // no plate
    round,      // `Cr.tca` round plate (atlas frame `round` + the round number)
    fight,      // `Cr.Zy` fight plate (atlas frame `fight`)
    ko,         // `Cr.GZ` round-end plate (atlas frame `perfect`/`great`)
    timesup,    // `Cr.uca` round-end plate `y.DQa` (js `Iq==3`)
    ringout,    // `Cr.rca` round-end plate `y.AQa` (js `Iq==4`)
    label_win,  // `Cr.yca` round-end plate `y.Lna` (js `Iq==2`, player won)
    label_lose, // `Cr.xca` round-end plate `y.Kna` (js `Iq==2`, enemy won)
    victory,    // the battle-end win plate
    defeat,     // the battle-end lose plate
};

// The banner's pending action — the JS `ca.vhb` (L410) dispatch on the
// banner type, plus the port's stand-in for the JS end-stance animation
// gate (`h4a` -> `Ewb` -> `h9`, L387/L404).
enum class banner_action : int {
    none = 0,     // display only (`vhb` has no case for the type; the first
                  // round's plate, the FightNone `xF(2)` plate, victory/defeat)
    begin_round,  // JS type 2 -> `vhb` case 2 -> `FNa` (L409): phase 1
    begin_fight,  // JS type 5 (`Cr.Zy` FIGHT plate) -> `vhb` case 5 -> `Rkb`
                  // (L410): phase 2. The plate holds phase 1 for `fu(1.166)`.
    next_round,   // the round-end hold -> `NA()` + `Z2()` (L411/L414/L408)
    end_battle,   // the result-plate hold -> `battle_over_` (the Results)
};

// How a round ended (JS `ey`/`Iq` 0-6; the demo fight uses KO=0 and the
// plain timeout=3). The VALUES are the JS `ey` codes set by `BT` (L392: the
// fired rule's ey) and `Onb` (L412: the HUD-timer ey=3, or ey=6 for PVP).
enum class round_result : int {
    ko = 0,          // `ey` 0 — a fighter was KO'd (hp <= 0)
    points = 1,      // `ey` 1 — points rule (unused here)
    rule_win = 2,    // `ey` 2 — a RULE ending (`BT`: Ringout is 4, so this is
                     //   Crazy/HotGround/LoseFall/Points/TimeoutWin/WinCombo/
                     //   WinShock/WinStyle). `Pf` case 2 -> `yca`/`xca`
                     //   (`label_win`/`label_lose`).
    timeout = 3,     // `ey` 3 — the PLAIN timeout (`Onb` L412, HUD timer 0).
                     //   `Pf` case 3 -> `uca` (`timesup`).
    ringout = 4,     // `ey` 4 — ringout rule (`Pf` case 4 -> `rca`)
    survival = 5,    // `ey` 5 — LifeSteal/Regeneration rule (Pf default -> GZ)
    pvp = 6,         // `ey` 6 — PVP HP comparison (Pf default -> GZ)
};

// HUD style meter (JS `Gr`/`Fr` L2090-2092, `lw`/`v.hu` parse L1159).
// Values verified from internal_settings `<StyleLevels>` 2026-09-04:
// TNa=0.5, tya=0.08, ZIa=2, SNa=1 x6 levels (Start/Hard/Brutal/
// Aggressive/Crazy/Fantastic). Presentation (bars/announce) stays in HUD;
// this is the score state that feeds `Gua` (b6) for the prize DZ term.
// `Y8a(a)`: null->0; per-anim use counts `VS` (first call b=0);
// credit = TNa*SNa[level]*ZIa^(-uses)*RNa. `Vma`: `KDa(bar+credit)`.
// `KDa`: level += trunc, frac carry, clamp to levels-1. Decay `ia()`:
// bar = max(0, bar - tya/60/on()) — bar-only, levels never drop
// (timescale on()=1.0 in the port — no slow-mo).
struct StyleTable {
    double tna = 0.5;
    double tya = 0.08;
    double zia = 2.0;
    std::vector<double> sna{1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
};
struct StyleMeter {
    int level = 0;   // `bn`
    double frac = 0.0;  // bar value `Qp.Gb(bn)`
    std::map<std::string, int> vs_counts;  // `VS` per-anim uses
    int best = 0;    // max level seen (`Gua` b6 feed)
};
// `Y8a` credit for one landed hit with the attack move's RNa.
inline double style_credit(const StyleTable& t, StyleMeter& st,
                           const std::string& anim, double rna) {
    int b = 0;
    auto it = st.vs_counts.find(anim);
    if (it != st.vs_counts.end()) {
        b = it->second + 1;
        it->second = b;
    } else {
        st.vs_counts[anim] = 0;
    }
    const double sna =
        !t.sna.empty() ? t.sna[std::min<std::size_t>(
                              static_cast<std::size_t>(std::max(0, st.level)),
                              t.sna.size() - 1)]
                       : 1.0;
    double pow = 1.0;
    for (int i = 0; i < b; ++i) pow /= t.zia;
    return t.tna * sna * pow * rna;
}
// `Vma`/`KDa`: add credit to the bar, carry level-ups (clamped).
inline void style_vma(StyleMeter& st, double credit, int levels) {
    const double total = st.frac + credit;
    int b = st.level + static_cast<int>(total);
    double frac = total - std::floor(total);
    if (b >= levels) {
        b = levels - 1;
        frac = 1.0;
    }
    if (b < 0) {
        b = 0;
        frac = 0.0;
    }
    st.level = b;
    st.frac = frac;
    if (st.level > st.best) st.best = st.level;
}
// Decay `ia()`: bar-only drain, levels never drop.
inline void style_decay(StyleMeter& st, double tya) {
    st.frac = std::max(0.0, st.frac - tya / 60.0);
}
// Build the live `StyleTable` from the internal_settings.xml `<StyleLevels>`
// rows (JS `v.hu` L1197-1198). The shipped values (0.5 / 0.08 / 2.0, six
// StyleMultiplier="1" levels) resolve identically to the old compile-time
// defaults; this just stops hardcoding them. `FightParams::defaults()` is
// populated at boot before any fight, so a function-local static is safe.
inline StyleTable style_table_from_params() {
    StyleTable t;
    const FightParams& p = FightParams::defaults();
    t.tna = p.style_per_hit;
    t.tya = p.style_decrease_speed;
    t.zia = p.style_penalty;
    if (!p.style_levels.empty()) {
        t.sna.clear();
        for (const FightParams::StyleLevelRow& r : p.style_levels) {
            t.sna.push_back(r.multiplier);
        }
    }
    return t;
}

// The per-fighter live state the fight controller owns (JS: the `wd`
// fighter + its `parameters` + the AiController).
struct FightFighter {
    std::string name;         // fighter display name ("Player"/"Enemy")
    std::uint64_t hit_serial = 0;  // child instance id for the `dW` latch (0 = fighter)
    bool is_player = false;   // `parameters.qb`
    sf2::scene::Fighter fighter;
    sf2::scene::BodyState body;
    sf2::scene::FighterParams params;
    std::unique_ptr<sf2::scene::AiController> ai;  // null for a manual fighter
    // [Gc pump] pump-only controller for a MANUAL fighter (the player):
    // JS runs `Gc.ia`/`Gnb` for EVERY model (`xF(2)` sets Je=2 on all), so
    // the player's DK bucket evaluates and spends its `uf.sja` draws even
    // though a human/script owns its decisions. This instance only ever
    // runs `gc_frame` (draw accounting); its stored pick is never started
    // (the decision path stays `ai`-only, null for the manual player).
    std::unique_ptr<sf2::scene::AiController> ai_pump;
    float hp = 0.0f;          // `parameters.gd`
    float max_hp = 0.0f;      // `parameters.Zn`
    int rounds_won = 0;       // `parameters.ng` — rounds won
    bool is_winner = false;   // `zd` — the round/battle winner flag
    // `kh` — the round-over latch (JS `E3a` L413 `a.kh=!0;b.kh=!0`). The
    // per-frame attack pass is gated on the PLAYER's flag
    // (JS `ca.Hnb` L389 `if(!this.kc.kh){...}`) and cleared at the
    // between-round recovery (`NA` L414 `c.parameters.kh=!1`) + the round
    // advance (`Z2` L409).
    bool kh = false;
    sf2::scene::ShockState shock;  // pain/shock/disarm (`sr/vc/sn/Wx/ws`, L490)
    StyleMeter style;  // HUD style meter (`Gr`, feeds prize b6 via best)
    sf2::scene::Vec3 jg{1.0f, 1.0f, 1.0f};  // impulse scale (`wd.JG`;
                                            // `YLa` sets, `gob` resets)
    float qz = 1.0f;  // hit-effect scale (`wd.Qz`; `fob` resets)
    int bullets = 0;  // magic bullets (`wd.bh`; `hZ` adds, cap 1 via `LA`)
    double charge = 0.0;  // magic charge (`wd.my` [0,1]; `Hwa`/`yL`)
    int raid_bullets = 0;  // raid charge bullets (`wd.dO`; `vZa` adds)
    bool collidable = true;  // target hit list (`Nl.oI[].vZ` — `hq.S`)
    // Native cp==7 edge (JS `ca.Lgb` L387 -> `PC(7,side)`): set by
    // `apply_hit` when a Fall reaction starts, consumed by `rules_frame`
    // the same frame (cleared at the top of `update`).
    bool reaction_fall = false;
    // [FIX intro double-play] The round number whose phase-1 StartStance
    // clip has already been auto-played (JS kg L387 leaves the stance on
    // the clip OCa() and never re-plays it). -1 = none; compared against
    // round_.number so each round plays the intro exactly once.
    int intro_played_round = -1;
    // [FIX intro gate — JS `kg` L15772] The phase-1 -> 2 gate is the INTRO
    // STANCE clip's end event (`a.model.OCa()`), fired once per fighter, NOT a
    // frame count. `intro_move` latches the move the fighter started phase 1
    // with; `intro_end_count` is `Fighter::move_end_count()` at that moment, so
    // the first increment is the intro stance's clip end. `intro_ended` makes
    // the end one-shot per round. See `FightController::intro_stance_end_tick`.
    const sf2::scene::MoveDef* intro_move = nullptr;
    int intro_end_count = -1;
    bool intro_ended = false;
    // [FIX end-stance KO] The EndStance re-selection latch: `xF(3)` re-picks the
    // fighter's move once (the `Loss_fall`/`Win_Fists` EndStance family). Set
    // when the pick has been attempted, so a completed EndStance clip is not
    // re-started forever. Reset in `enter_end_stance`.
    bool end_stance_selected = false;
  // [MEASURED challenge round end] JS applies the EndStance pick through the
  // Tu queue: Uninterrupt drops at ora1006, Win_Fists first dumps at ora1008
  // (af=1, started before that frame's ia). The port picked and started in
  // the same frame as the drop (nat876 vs oracle-equivalent 878). Stage the
  // picked move and start it two frames later, before the fighter's advance.
  const sf2::scene::MoveDef* end_move_pending = nullptr;
  sf2::scene::FightContext end_move_ctx;
  int end_move_due_frame = -1;
  // [battle-final clip-end latch] `move_end_count()` captured when the
  // EndStance pick is made; the picked move's own clip end increments it.
  // The battle-final gate (JS `JJ` latched at the AnimationEnd event, before
  // the reseat) keys on this so the already-reseated winner still counts as
  // ended for `end_battle` timing.
  int end_move_end_count_at_pick = -1;
    std::set<std::string> prev_intervals;  // last tick's intervals (12/13 edge)
    // JS `Gc.GB` -> next-frame `Tu` (L672): the type-13 `EStopIntervalEvent`
    // queue. `tick_bus_side` records each interval that just ended here; the
    // player's move-selection pass drains it on the NEXT frame, mirroring the
    // JS one-frame `GB`->`Tu` hand-off. Each entry is the ended interval's
    // (name, type) — the `data` of the `Om.compare` event.
    std::vector<std::pair<std::string, int>> pending_interval_ends;
    std::vector<sf2::scene::PerkAction> perks;  // equipped perk actions
                                                // (empty until perk-equip
                                                // mapping lands)
    std::vector<sf2::scene::ActiveMod> dots;  // ticking DoTs/HoTs
    std::string weapon = "Fists";  // wielded weapon (disarm identity)
    // The fighter's item list (`OwnedItem` triples) as `ra.Hza` (L684-685)
    // tests it. Kept so the `wd.Wqb`/`$o` disarm can REBUILD the move list
    // (`jmb` L268... -> `ra.Hza(this,!0)`) after the Weapon slot is swapped to
    // the config Fists item — without it the dropped weapon's TacticWeapon
    // moves (and its stance idle) stayed live.
    std::vector<sf2::scene::OwnedItem> owned_items;
    // [weapon drop] The wielded weapon's models.dat entry (the `Hd` slot's
    // `<Item Model>`, e.g. `mdl_weapon_kunai`). The `wd.Wqb` (L268496) drop
    // RELEASES the weapon's `Shock="1"` body nodes and flings them
    // (`Fighter::weapon_fling`); the weapon mesh follows the freed nodes off
    // the hand. Empty when unarmed (Fists has no Model).
    std::string weapon_model;
    // [weapon drop, probe] `weapon_drop_probe_` counts down after a `Wqb`;
    // `weapon_drop_nodes_` are the flung `Shock="1"` bone indices and
    // `weapon_drop_prev_` their pre-fling render (x,y) — `update_fighter`
    // logs the per-frame translation for a few frames so the fling is
    // observable in the `[fight]` trace.
    int weapon_drop_probe_ = 0;
    std::vector<std::size_t> weapon_drop_nodes_;
    std::vector<float> weapon_drop_prev_;
    // JS `wd.K0` (L505): `parameters.ig != null && parameters.ig.Yb ==
    // "NoRanged" ? 1 : -1`. `ig` is the equipped "NoRanged" item (type
    // `I.Vh`, `vzb` L108540); `ranged_available` is its negation. Fed by
    // the equipment setup; defaults true (no NoRanged item -> K0 = -1).
    bool ranged_available = true;
    // JS `kc.d$a()` (L820): `this.Mg != null && this.Mg.name != v.wea("Magic")`.
    // `Mg` is the equipped Magic slot (type `I.Cf`); `wea("Magic")` resolves
    // the DefaultItems Magic NAME "NoMagic" (internal_settings.xml L100,
    // `v.fjb` L? over `<DefaultItems>`). So the Magic button (`Eg`) is
    // VISIBLE only when a real (non-NoMagic) magic item is equipped — the
    // exact twin of `ranged_available` (`kc.f$a()`: `ig.name != "NoRanged"`).
    // JS `Za.refresh(a,b)` (L458) feeds `DMa(a)`/`FMa(b)` -> `Eg.X`/`di.X`
    // (node visibility); `DEa` (L459) then blocks controls 12/11. Fed by the
    // same equipment setup as `ranged_available`.
    bool magic_available = true;
    int hits_landed = 0;
    int hits_taken = 0;
    // JS `xc.cE` (L411256 default true; cleared by the hit resolver
    // `this.parameters.cE=!1` L259143; re-armed at each round start
    // L203734/L210860): the per-ROUND "not hit yet" latch. The battle-end
    // `Pf` handler (L196253) reads the WINNER's `cE` in the EndStance
    // (`eu==3`) and, when it is still true, runs `GZ(true)` -> `nvb` ->
    // `gXa` -> `Fh.d6++` (L1056510). `d6` is the Perfect multiplier in
    // `Fh.lXa` (`P3 += ceil(prize*$Ia)*d6`, L1058250) and the Results
    // `goldPerfect` row's count. The port previously used whole-battle
    // `hits_taken==0` and never set `d6`, so a no-hit LOSS read as PERFECT
    // and the Perfect bonus was always 0.
    bool round_unhit = true;
    int combo_run = 0;        // consecutive landed hits (resets when taken)
    int max_combo = 0;        // battle-best run (prize ComboCount factor)
    // JS `wd.Vx` (`iu`, g="C5") per-fighter combo tracker. `combo_run` is the
    // landed-hit ladder (`iu.tf`, armed by `wgb` via `dca`); `combo_frames`
    // is the per-frame window counter (`iu.OV`) and `combo_active` the latch
    // (`iu.v1`). `iu.wyb` (the per-frame `wd.Ax`) ticks `OV` while `v1` and
    // runs `reset()` once `OV > Combo.Time` (`pCa()` = `v.Lpa`,
    // internal_settings `<Combo Time="90"/>`). This is the time decay the
    // port previously lacked — it only reset the run on a taken hit.
    int combo_frames = 0;        // `iu.OV`
    bool combo_active = false;   // `iu.v1`
    // Frame of the last `wgb` arm. In the JS the hit registration (`wgb`,
    // OV=0) lands AFTER that frame's `Ax` tick (the Gc strike pass runs after
    // `wd.ia`), so the window's first increment is the NEXT frame and the
    // reset fires at hit+91 for Time=90. The port's hit pass precedes its
    // combo tick, so the tick skips the arming frame (measured: boss-lynx
    // long window combo expiry was one frame early, nat 699 vs ora 831/131).
    int combo_arm_frame = -1;
    // `iu.Ui` (the announced combo count fired to `Jt`) and `iu.j2` (the
    // count saved at the window expiry so the end signal can fire). The
    // signal `Jt.Z(v)` fires with `v=tf` on `wgb` (`tf>=v.aw()`, MinHits) and
    // with `v=0` on the `wyb` reset when the saved `j2>=MinHits`.
    int combo_announced = 0;     // `iu.Ui`
    int combo_j2 = 0;            // `iu.j2`
    int combos_announced = 0;    // [probe] signal-fire count
    int shocks_dealt = 0;     // shock hits landed (prize Shock factor)
    // JS `wd.Era` (init 0 L490; `++` only at L510 `e.JCa()||this.Era++`):
    // the hits-TAKEN counter, incremented on an unblocked hit when the
    // attacker was NOT already mid-combo (`e.JCa()` = the attacker's `Vx.v1`
    // latch, read BEFORE this hit's `e.dca()` arms it). The victim's own
    // combo ladder (`combo_run` = `Vx.tf`) is NEVER reset by being hit —
    // only the `Vx.wyb` window decay (L5131) resets it.
    int era = 0;              // JS `Era` (`Bb.r0a`)
    int moves_started = 0;
    std::string last_move;    // current move name (for the log/HUD)
    std::string last_decision;  // the AI's last decision (log)
    int last_ai_stage = -1;
    // The fighter's move list is built from the shared move map + weapon.
    std::vector<const sf2::scene::MoveDef*> hb;
    // [fx] The strike capsule's endpoint positions at the END of the previous
    // tick, keyed by capsule (edge) name: `HitCapsule.r1/r2` are the JS
    // `sx.ma`/`Zs.ma` (current world endpoints); this map holds the previous
    // frame's `sx.mf`/`Zs.mf`. JS `Hyb`'s hit direction is
    // `(sx.ma-sx.mf)+(Zs.ma-Zs.mf)` (L395). Snapshotted once per tick
    // (after the hit pass) so `apply_hit` reads the true previous frame.
    std::map<std::string, std::pair<sf2::scene::Vec3, sf2::scene::Vec3>>
        prev_cap_ends;
};

// One finished round's result (for the demo log + the next-round flow).
struct RoundOutcome {
    round_result result = round_result::ko;
    int round_number = 0;     // the round that just ended
    const FightFighter* winner = nullptr;   // the round winner
    const FightFighter* loser = nullptr;    // the round loser (or KO'd)
    std::string reason;       // "KO" / "TIMEOUT" / "RINGOUT"
    float player_hp = 0.0f;   // end-of-round HP (pre-recovery)
    float enemy_hp = 0.0f;
    bool battle_over = false; // true when the battle ended with this round
};

// The one-line-per-second fight log entry (the demo prints these).
struct FightLogLine {
    int frame = 0;
    int phase = 0;
    int round = 0;
    int timer = 0;            // the HUD countdown seconds (NF)
    std::string p_move, e_move;
    float p_hp = 0.0f, e_hp = 0.0f;
};

// The fight camera controller — an exact port of the JS camera chain
// `ql` (L362-371) + `Ut.Al` (L826-827) + `ma.Sya` (L1833-1835):
//
//   - focus: `tyb` (L363) sets the target to the midpoint of the two
//     fighters' Center-Of-Mass nodes (`wd.mea` -> `Dl.mea(a.Eu,b.Eu)`,
//     the native equivalent is the fighter world_x/world_y anchor);
//     `dZa` (L363-365) smooths the focus with the exact JS deltas:
//       $X = target - prevTarget (prediction),
//       bY = prevFocus + $X, aY = bY - focus, IO = (target - focus)*0.15,
//       LO = aY + IO; |LO| > 200 -> clamped to 200 (velocity clamp);
//       focus += LO; |focus - prevFocus| > 50 -> clamped to 50
//       (per-frame delta clamp).
//   - the camera starts at the fight spawn midpoint (`Lb.z9a` L475) and
//     chases the target — the intro ramp the oracle shows
//     (cy -101.5 -> -222 over the first ~60 frames). The VERTICAL target
//     is the arena-floor anchor (the oracle's CoM-mid for its dummy fight
//     settles on the dojo floor line; the native keeps the floor line at
//     0.78 of the view height — the value the pixel-diff verified).
//   - the panorama (`Ut.Al`): Io = arenaWidth/2 - focus is clamped to
//     +/-((arenaWidth - MaxWidthDelta)*Bj*0.5 - nC*0.5), applied to the
//     camera x (the native Io = arena_center_x - center_x).
//   - the zoom (`ma.Sya`): f = viewH / (arenaH*Bj), aspect clamp 0.45..1,
//     the narrow-screen extra clamp, the width-fit min(viewW/(span*f+100),1)
//     (NO +300 — xCa's +300 is the LAYER zoom), the min-zoom
//     0.6..1.3 `0.6+((clamp(c,0.5,1)-0.5)/0.5)*0.7` (BJ=1 at 16:9: -> 1.3),
//     and the portrait vertical shift round((viewH - e*f)/2)/f*0.5.
//
// `framing()` rebuilds center/zoom each fight frame. State lives in the
// struct so the smoothing runs continuously across frames (JS ql state).
struct FightCamera {
    // The smoothed focus (JS `Go.ma`) and the Sya zoom (JS `f`).
    float center_x = 0.0f;
    float center_y = 0.0f;
    float zoom = 1.0f;         // the RENDER zoom (JS `ma.Sya` f — the
                               // camera's tMa): 1.3 at 16:9 with a tight
                               // fighter span
    float zoom_layer = 1.0f;   // the LAYER zoom Bj (JS `Ut.Bj` = `xCa()`:
                               // min(nC/(span+300),1) — 1.0 at the fight
                               // start). This is what the oracle trace
                               // records as "zoom" (the trace hooks
                               // `Ut.Al`, which receives this.Bj), and what
                               // the panorama clamp (Ut.Al `d`) uses.

    // JS `this.ia.visible(a)` (`XF` L370): the scene/camera visibility.
    // `false` hides the whole 3-D view (the fighters + the location layers)
    // between `Onb`'s `XF(!1)` (L411) and `FNa`'s `XF(!0)` (L409); the HUD
    // (`Ar`/`Sf`) stays up, so the round reset repositions the fighters with
    // nothing drawn — no visible teleport.
    bool visible = true;

    // Arena geometry (from the location params).
    float arena_w = 1960.0f;    // the RAW location width (JS `Lb.width`)
    float arena_h = 560.0f;     // JS `Lb.height`
    float wall = 80.0f;
    float floor = 80.0f;        // the visible arena floor line (world y)
                                // (set_bounds feeds the dojo floor anchor)

    // --- JS `ql` dZa/tyb smoothing state (L362-365) ----------------------
    // Du/By = the current target (fighter midpoint), DO = the previous
    // target; Go/Jl = the smoothed focus, iq = the previous focus.
    bool initialized_ = false;
    float go_x_ = 0.0f, go_y_ = 0.0f;            // Go.ma (current focus)
    // [FIX Go Verlet] the focus node two frames back (the mf the JS Go.sk(0)
    // extrapolates from); go_prev_ is the previous frame (Go.mf).
    float go_prev2_x_ = 0.0f, go_prev2_y_ = 0.0f;
    float go_prev_x_ = 0.0f, go_prev_y_ = 0.0f;  // iq/Go.mf (previous focus)
    float du_x_ = 0.0f, du_y_ = 0.0f;            // By/Du.ma (current target)
    float du_prev_x_ = 0.0f, du_prev_y_ = 0.0f;  // DO/Du.mf (previous target)
    float start_x_ = 0.0f, start_y_ = 0.0f;      // Lb.z9a (spawn midpoint)

    // --- the hit-effects judder + hit-stop (JS `d3a`/`Fnb`/`DL`, L362-371) --
    // The camera latch `DL(a)` (L370): `this.hw=a, this.U1=!0, this.N3=a.YIa,
    // this.wR=!0, this.N5=this.cU=a.jz, this.gh(0,null)` where `a` is the
    // `<HitEffect>` row `ZAa` (L422) selected by hit type. `Fnb` (L364):
    //   `U1 && (N3<=0 && (U1=!1, Bob()), N3--)`   — the pause (hit-stop)
    //   `wR && (cU<=0 && (wR=!1, Cwb()), cU--)`   — the judder
    // `d3a` (L363): while `wR`, the camera offset is
    //   `x = mva*b*sin($za*a*h)*(g-h)/g`, `y = nva*b*sin(aAa*a*h)*(g-h)/g`
    // with `g=N5`, `h=N5-cU` and `a`/`b` the `ce.Bub` trajectory scale —
    // the shipped config (`Bub:{lva:{x:.75,y:.3},Zza:{x:1,y:.75},
    // j_:{x:10,y:30}}`) resolves BOTH interpolations to constants
    // (`50>=e` : `b=lva.y=0.3`, `50>=a` : `a=Zza.y=0.75`) — verified, so no
    // per-effect trajectory data is missing.
    bool hit_effect_valid_ = false;   // `hw != null`
    sf2::scene::HitEffect hw_;        // `hw` — the latched effect row
    bool pause_active_ = false;       // `U1`
    int pause_frames_ = 0;            // `N3`
    int effect_frames_ = 0;           // `cU`
    int effect_total_ = 0;            // `N5`
    bool shake_active_ = false;       // `wR`
    float shake_x_ = 0.0f;            // the `Byb(x,y)` camera-node offset
    float shake_y_ = 0.0f;
    // The peak |offset| reached during the live judder (report only).
    float shake_peak_x_ = 0.0f;
    float shake_peak_y_ = 0.0f;
    // The live camera-node judder offset in SCREEN px (JS `Byb(x,y)`). The
    // renderer subtracts it from the view origin: the port computed it but
    // never applied it, so crits / head hits / shock had no screen shake.
    float shake_x() const { return shake_active_ ? shake_x_ : 0.0f; }
    float shake_y() const { return shake_active_ ? shake_y_ : 0.0f; }
    // JS `ql.DL(a)` (L370): latch the hit effect + arm the pause/judder.
    void apply_hit_effect(const sf2::scene::HitEffect& e);
    // JS `ql.Fnb()` (L364) + `ql.d3a()` (L363), once per camera update.
    void tick_hit_effect();
    // The latched effect's type (log/report); "" when none.
    const std::string& hit_effect_type() const { return hw_.type; }
    int hit_stop_frames() const { return pause_frames_; }
    bool hit_stop_active() const { return pause_active_; }

    // --- JS `ql` intro-lens (class `Wu` L1223; `ql.Dvb` L370 / `ql.f3a` L367)
    // The `km` ZoomEffect (L737) carries a `Wu` (`Bf`) whose `jz` = EffectTime
    // and `nM` = ZoomScale. `wd.Yvb` (L520) -> `Pi.AS` (L424 `Ta.Dvb(a.Bf)`)
    // -> `ql.Dvb` (L370). `f3a` (L367) eases `currentScale` down to `nM` over
    // the first half of `jz` then back up to `DS`; `c3a` (L365) feeds the live
    // `currentScale` into `Ut.Al` in place of the layer zoom `Bj`.
    bool zoom_effect_active_ = false;   // `IJ`
    float zoom_effect_time_ = 0.0f;     // `Bf.jz`
    float zoom_effect_scale_ = 0.0f;    // `Bf.nM` (clamped >= 1 at latch)
    float zoom_effect_base_ = 0.0f;     // `Bf.DS` (`ia.xCa()` at latch)
    float zoom_effect_current_ = 0.0f;  // `Bf.currentScale`
    int zoom_effect_frame_ = 0;         // `Bf.currentFrame`
    // JS `ql.Dvb(a)` (L370): latch the lens.
    void apply_zoom_effect(int effect_time, float scale);
    // JS `ql.f3a()` (L367): advance the eased `currentScale` one frame.
    void tick_zoom_effect();

    // Recomputes center/zoom from the two fighters' world COM positions
    // (JS `Eu.ma` — the native fighter world_x/world_y anchors) and the
    // view size. An exact port of the JS camera chain (see the struct
    // comment); `ay`/`by` are the CoM y's, and `ql.tyb` (L363) makes the
    // vertical target their midpoint (`Du.ma = wd.mea(Rw, pF)`). The render
    // camera y is always 0 (`N.Ta.K4` L85 + `Sya`), so it stays chase state.
    // `pnx` is the PLAYER's binding node (`BindingNode`, shipped "NPivot")
    // world x fed to the `kJa` pan branch (`c3a` L185830 -> `Al`); the focus
    // midpoint stays the COM.
    void framing(float ax, float ay, float bx, float by, float view_w, float view_h,
                 float pnx);
};

// The fight HUD (JS `Ar` L2016-2019 + `Sf` L2032-2040): HP bars, the round
// timer, the round indicators and the FIGHT!/Round labels. The port renders
// a FUNCTIONAL HUD — HP bars (HealthBar_Full/Empty/Hit), the timer digits
// and the round dots at the JS layout positions — with the fight/ui atlas.
// The exact per-pixel layout of the JS `layout()` (L2036-2037) is
// approximated: the player bar at the left, the enemy bar at the right,
// the timer centered, the round dots between the bars.
class FightHud {
public:
    // Builds the HUD. `atlas_frames` maps an atlas frame NAME to its rect
    // in texture pixels (from the fight/ui.json "filename" fields, e.g.
    // "HealthBar_Full"); `tex_w`/`tex_h` are the atlas texture size;
    // `digits_frames` maps a digit character ('0'..'9') to its frame rect
    // (from digits.fnt); `digits_tex` the digits atlas texture.
    void init(const std::map<std::string, sf2::data::Texture>& /*unused*/,
              const std::map<std::string, sf2::data::atlas_frame>& atlas_frames,
              float tex_w, float tex_h,
              const std::map<char, sf2::data::atlas_frame>& digits_frames,
              float digits_tex_w, float digits_tex_h,
              std::function<GLuint(const std::string&)> texture_lookup);

    // Per-frame HUD update: the timer countdown + the bar damage tween.
    // `running` is the round timer running flag (round.Vt); the countdown
    // decrements 1/sec (JS Sf.iPa L2035).
    void update(float dt, bool running);

    // Recomputes the layout from the view size (JS Sf.layout L2036-2037).
    void layout(float view_w, float view_h);

    // Renders the HUD through the renderer (screen-space).
    void render(sf2::render::Renderer& r);

    // The per-fighter HP + the fight state the HUD reads each frame.
    void set_hp(float player_hp, float player_max, float enemy_hp, float enemy_max);
    void set_round(int round_number, int rounds_total);
    void set_timer(int seconds);          // the displayed countdown
    void set_labels(const std::string& player_name, const std::string& enemy_name);
    void set_phase(fight_phase phase);    // shows FIGHT! / Round N labels

private:
    // One HP bar: the empty (bg), full (current) and hit (trailing) bars.
    struct HpBar {
        bool is_player = true;
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        float ratio = 1.0f;        // current HP / max
        float hit_ratio = 1.0f;    // trailing (damage) bar
        sf2::scene::Sprite empty, full, hit;
    };
    HpBar player_bar_, enemy_bar_;

    // Round indicators (Round_Done/Round_Undone dots).
    std::vector<sf2::scene::Sprite> round_dots_;

    // Timer digits + the FIGHT!/Round label.
    sf2::scene::Sprite timer_sprite_;      // the timer text (rendered to a
                                           // glyph strip by the demo)
    std::vector<sf2::scene::Sprite> timer_glyphs_;
    sf2::scene::Sprite label_sprite_;

    bool ready_ = false;
    std::function<GLuint(const std::string&)> texture_lookup_;
    std::map<std::string, sf2::data::atlas_frame> frames_;
    std::map<char, sf2::data::atlas_frame> digit_frames_;
    float tex_w_ = 0.0f, tex_h_ = 0.0f;
    float digits_tex_w_ = 0.0f, digits_tex_h_ = 0.0f;
    int timer_seconds_ = 0;
    int round_number_ = 0, rounds_total_ = 2;
    std::string player_name_ = "PLAYER", enemy_name_ = "ENEMY";
    fight_phase phase_ = fight_phase::idle;
    float view_w_ = 1280.0f, view_h_ = 720.0f;
};

// Exact `Fh.lXa` accumulator (JS L2054-2056 + `Kx` L2056, `Fh` ctor):
// `Rva+=prize; PY+=Vk(b); OY+=gems; P3+=Vk(trunc(ceil(a*d)*d6+.5));
// ep+=Vk(trunc(ceil(a*e)*c6+.5)); Ui+=Vk(trunc(ceil(a*f)+.5)*jU);
// DZ+=Vk(trunc(ceil(a*h[b6])+.5)); Ub+=Vk(trunc(ceil(a*g)*e6+.5));
// m6=PY+P3+ep+Ui+DZ+Ub; mOa=OY` with `Vk(a,b=0)=ceil(a/10^(kq-b))`
// (kq = DenominationDigits, absent in seed -> 0).
// Fh counters init 0; `d6`++ only via victory `gXa` (post-lXa, so 0 at
// reward time with fresh-per-battle Fh); `c6`/`e6` via strike flags
// (`cvb`/`yvb`: first-hit/crit-shock of the round); `jU` = the PLAYER's
// highest announced combo run (`ca.Ihb` -> the combo widget `Ax` L85464
// `Ee.jU = max(Ee.jU, hq)` with `hq = a.aw()`); `b6` max style reached (the
// `Gr.Gua` high-water mark -> the `Fh.HNa` row key + the `pk[b6]` DZ term).
// `pk` = EAa order (Turtle 0, Hard 3, Brutal 6, Aggressive 9, Crazy 12,
// Fantastic 15).
struct PrizeFh {
    int d6 = 0, c6 = 0, jU = 0, e6 = 0, b6 = 0;
};
// `Fh.EAa` (L2055): the style high-water mark `b6` (0..5) -> the Results
// row's localization key. The JS spelling "goldAgressiveStyle" (one 'g')
// is deliberate (the loc XML uses it verbatim). `KDa` (L2091) clamps `b6`
// to `pk.length-1`, so anything >=5 is Fantastic.
inline const char* style_prize_key(int level) {
    switch (level) {
        case 0: return "goldTurtleStyle";
        case 1: return "goldHardStyle";
        case 2: return "goldBrutalStyle";
        case 3: return "goldAgressiveStyle";
        case 4: return "goldCrazyStyle";
        default: return "goldFantasticStyle";
    }
}
struct PrizeKx {
    double rva = 0, py = 0, oy = 0, p3 = 0, ep = 0, ui = 0, dz = 0, ub = 0;
    double m6 = 0, mOa = 0;
};
inline double prize_vk(double a, int kq = 0) {
    double div = 1.0;
    for (int i = 0; i < kq; ++i) div *= 10.0;
    return std::ceil(a / div);
}
inline void fh_lxa(PrizeKx& oc, const PrizeFh& fh, double prize, double coins,
                   double gems, double Ia, double epF, double UiF, double UbF,
                   const double* pk, int kq = 0) {
    oc.rva += prize;
    oc.py += prize_vk(coins, kq);
    oc.oy += gems;
    oc.p3 += prize_vk(std::trunc(std::ceil(prize * Ia) * fh.d6 + .5), kq);
    oc.ep += prize_vk(std::trunc(std::ceil(prize * epF) * fh.c6 + .5), kq);
    oc.ui += prize_vk(std::trunc(std::ceil(prize * UiF) + .5) * fh.jU, kq);
    oc.dz += prize_vk(std::trunc(std::ceil(prize * pk[fh.b6]) + .5), kq);
    oc.ub += prize_vk(std::trunc(std::ceil(prize * UbF) * fh.e6 + .5), kq);
    oc.m6 = oc.py + oc.p3 + oc.ep + oc.ui + oc.dz + oc.ub;
    oc.mOa = oc.oy;
}

struct PerkSetup {
    const std::map<std::string, sf2::scene::PerkDef>* catalog = nullptr;
    std::vector<sf2::scene::ItemPerkRef> player_refs;
    std::vector<sf2::scene::ItemPerkRef> enemy_refs;
    std::vector<std::string> player_items;  // equipped names (Item conds)
    std::vector<std::string> enemy_items;
    // The save's LEARNED perk names (JS `Bt.KS.Oa` / `Ht`, merged into the
    // live set by `Wk`). `Bm.he` (L753-754) scans this set for a move's
    // `<Perk Name=..>` lock; the player's move list is built from it.
    std::vector<std::string> learned;
    // The save `<Perks>` rows as resolved refs (JS `xc.AK`, `Wk` L811-812),
    // each carrying the row's `<Set>` override (`Ji.vva`/`Gt.$jb`). Same
    // names as `learned`; the trigger bus (`Wk`) uses these with the Set.
    std::vector<sf2::scene::ItemPerkRef> learned_refs;
    const std::map<std::string, sf2::scene::TacticDef>* tactics = nullptr;
    // Item name -> the perk names that item contributes (its catalog
    // `<Perks>`/`<Enchantments>` rows). JS `ud.Oa` (the equipped item's perk
    // list, filled at `$o`/`hk` L417600); read by `bc.FE` (L700207) to disable
    // exactly the DROPPED weapon's triggers on the disarm (`Wqb` L268496).
    std::map<std::string, std::vector<std::string>> item_perk_names;
};

// The fight controller (JS `ca` L379-433).
// One child model (JS `ih extends wd`, L589): a full model instance spawned
// by a `<CreatePlayer>` action (`mh` L727 -> `wd.bwb` L518 -> `wd.fya`
// L535-536), parented to its spawner, holding its own clip + move list.
// JS fields that drive it: `aK` (name), `cacheName` (the `su` recycle key),
// `lb` (the spawner, set by `wI` L514), `vd` (the spawner's child list,
// `zWa` L520), `me` (the move list — built by `ra.Hza` from the COPIED
// items, so the port reuses the spawner's `hb`), `Fc`/`da` (the animation
// state: `NS` L505 starts a clip, `da.ia` L547 advances it). `ih.mJ()`
// returns true and `ih.NS` seeds the spawner once (`this.lb.sxb()`).
struct ChildModel {
    std::string name;        // JS `aK` (<CreatePlayer Name>)
    std::string cache_key;   // JS `cacheName` (`K.T(++mh.dUa)`)
    std::uint64_t serial = 0;  // per-spawn unique id (hit_test `dW` latch)
    bool is_player = false;  // the spawner's side (`parameters.qb`)
    bool active = true;      // false once deleted (the slot is recyclable)
    sf2::scene::Fighter fighter;                  // its own `wd`/`da` state
    std::vector<const sf2::scene::MoveDef*> hb;   // JS `me` (copied items)
    // The child's own `<CreatePlayer>` item set (JS `a.h7a(items)`): the
    // copied parent subtype item (e.g. Magic FireBall as Type=Weapon) plus
    // its named parts. Action `<Item>` conditions on child clips
    // (`FireballEnd` Strike effect: `<Item Type="Weapon" SubType="FireBall"/>`)
    // evaluate against THIS list, not the spawner's six-slot kit.
    std::vector<sf2::scene::OwnedItem> owned_items;
    const sf2::data::anim_clip* clip = nullptr;   // the playing clip (`Ua`)
    std::string clip_name;   // current animation name
    // The move whose clip is playing (`Gc.Nsb` resolved it): its `<Velocity>`
    // is applied every frame and its `<Events>` drive the clip-end pick
    // (`Gc.Gnb` -> `Rwa`/`EZa`), which is how a missile chains
    // `...ArrowStart` -> `...ArrowMiddle` (the flight clip).
    const sf2::scene::MoveDef* move = nullptr;
    int clip_frame = 0;      // frame cursor (60 Hz)
  // [FIX child clip timing] JS `Te.Skb` starts at `Mq = <Move FirstFrame>`
  // (L16919-27) and `Te.Gka`/`M0` show each clip frame for `MidFrames+1`
  // ticks (L17285-303). The port started at 0 and advanced one clip frame per
  // tick, so the blaster bolt skipped its 22 static frames and flew 3x fast,
  // and the shuriken spun 3x fast.
  int sub_tick = 0;        // ticks spent in the current clip frame
  int mid_frames = 0;      // `<Move MidFrames>` (JS `XJ`)
  // Last clip frame whose `<Actions Frame=..>` were dispatched (JS `Te.vp`
  // fires frame actions when `ip()` changes, not every sub-tick).
  int last_action_frame = -1;
  // [FIX child velocity] JS `Te.DM`/`aV` (`Fa.ykb` L22583-96, `Qab`/`Oab`
  // L17385-413): `DM` is seeded from `<Velocity X/Y/Z>` (x * clip mirror), the
  // pose advances `j8 += DM` every tick and then `DM += aV`. The old port
  // integrated the raw X and NEGATED Y; Y is authored in the clip's own
  // down-positive space and JS never negates it.
  float vx = 0.0f, vy = 0.0f;  // JS `DM.x`/`DM.y` (per-tick displacement)
  // [FIX child align] the current clip's `<Position Player="Parent">` already
  // placed the model on the spawner's origin/hand (`Gub`), so the port-only
  // parent-delta ride must not add the parent's motion a second time.
  bool parent_anchored = false;
    float x = 0.0f;          // world anchor (`prb`/`TT` inherit the spawner)
    float y = 0.0f;
    int facing = 1;          // spawner's `facing()` (the model mirror sign)
    int mirror = 1;          // spawner's `da.hd()` (the CLIP mirror; flight dir)
    // The child's collision body (JS `ih.Nl`): the missile's own capsule set,
    // built from its posed model so `Cl.ia` (hit_test) can test its
    // `<AttackingParts>` edges against the target.
    sf2::scene::BodyState body;
    // The spawner's world position as of the LAST `advance_child` step, so a
    // child WITHOUT its own `<Velocity>` rides the parent's motion instead of
    // hanging at its birth point (measured: the shogun's second blade
    // `ShogunWakidzashiDoubleSlash` was stamped at x=891 and stayed there for
    // 55 frames while the parent walked 891 -> 1006, i.e. "the second sword
    // hangs in the air"). The JS `ih` is a child of the spawner's container,
    // so it only follows the parent's SCALE (`prb(a.JG)` / `Kwb`
    // `d.x *= this.JG.x`); the POSITION comes from the child's own `<Align>`
    // (`Position Player="Parent" Object="Animation"`), which the port has no
    // per-frame solver for — the parent delta is the exact first-order
    // approximation of that align and keeps the blade in the hand.
    float last_parent_x = 0.0f;
    float last_parent_y = 0.0f;
};

// One HUD callout signal (`Gr`/`Hx`, g="40E"/"40D", L2048-2052). JS producers:
//   `Sf.strike` (L2038) -> `Gr.h1a`(2 critical)/`P1a`(5 shock)/`p1a`(0
//     first_strike)/`r1a`(1 head_hit), all on the DEFENDER's `Gr`;
//   `du.o_a` `ERuleHotGround` (L902) -> `Gr.Gma(time)` -> `t1a` (4 hot_ground).
// `type` is the `Hx` sprite index (`i8a`: 0 first_strike, 1 head_hit,
// 2 critical, 3 combo, 4 hot_ground, 5 shock); `value` is the label text
// (`Hx.w6`), shown only for types 3/4 (the others never call `w6`).
struct CalloutSignal {
    int side = 0;   // HUD owner: 0 = player (`Sf.Id`), 1 = enemy (`Sf.je`)
    int type = 0;   // `Hx.wZ` (the sprite index)
    int value = 0;  // `Hx` label text (3 = combo count, 4 = hot-ground time)
};

class FightController {
public:
    ~FightController();  // closes the pose dump file if the dump is cut short

    // Loads the fight: builds the two fighters, their move lists, the AI
    // controllers, and sets the spawn positions (JS `o1a` L403 + `ggb`
    // L383).
    void init(const BattleParams& battle,
              const sf2::scene::Model& model,
              const std::map<std::string, sf2::scene::MoveDef>& moves,
              const std::map<std::string, sf2::data::anim_clip>& clips,
              const std::vector<sf2::scene::TacticsFile>& tactics,
              const sf2::scene::TacticDef* tactic,
              const std::string& player_name,
              const std::string& enemy_name,
              float player_x, float player_y,
              float enemy_x, float enemy_y,
              int player_max_hp, int enemy_max_hp,
              std::function<float()> roll01,
              const PerkSetup& perks = PerkSetup());

    // Variant that builds the PLAYER's move list from its OWNED items via
    // the Locks test (JS `ra.Hza` L684-685 — `f.nw(d,b)` against the
    // fighter's items) instead of the TacticWeapon string. `owned` is the
    // player's item list as `OwnedItem` (Type / SubType / Name — the three
    // fields `Hm.he` L758 compares). The enemy stays TacticWeapon-based
    // ("Fists"). Used by the shop/equipment flow: equipping a weapon adds the
    // weapon's Locks-matching moves to the player's move list.
    void init_locks(const BattleParams& battle,
                    const sf2::scene::Model& model,
                    const std::map<std::string, sf2::scene::MoveDef>& moves,
                    const std::map<std::string, sf2::data::anim_clip>& clips,
                    const std::vector<sf2::scene::TacticsFile>& tactics,
                    const sf2::scene::TacticDef* tactic,
                    const std::string& player_name,
                    const std::string& enemy_name,
                    float player_x, float player_y,
                    float enemy_x, float enemy_y,
                    int player_max_hp, int enemy_max_hp,
                    std::function<float()> roll01,
                    const std::vector<sf2::scene::OwnedItem>& player_owned,
                    const PerkSetup& perks = PerkSetup(),
                    // JS `Da.IT` reseed hook for the shared fight stream
                    // (`Da.pg` analog). See `rules_begin_round` (`cl.pmb`).
                    // nullptr = leave the stream untouched.
                    std::function<void(int)> reseed01 = nullptr,
                    // Each fighter's OWN merged model (JS `xc.cM` rebuilds
                    // every warrior from its OWN equipment -> `Yc.load`).
                    // nullptr = the shared `model` for that side. The dojo
                    // Punchbag passes `assets.merged_bag` as `enemy_model`
                    // (its <Items> = PunchingBag + SkeletonPunchingBag,
                    // stages.xml L14-15).
                    const sf2::scene::Model* player_model = nullptr,
                    const sf2::scene::Model* enemy_model = nullptr,
                    // P4b: the PLAYER's roulette tactic. JS `IKa` (L672):
                    //   `this.pb.NT(this.tC);                       // enemy
                    //    this.yb.parameters.Fj && (this.kc.Gc != null ?
                    //        this.yb.NT(this.kc.Gc) : this.yb.s5("Standard"));`
                    // i.e. the ENEMY gets the battle warrior's tactic
                    // (`tC = Zb.Gc`) and the PLAYER gets its OWN save
                    // warrior's `<Tactic>` when it resolves, else "Standard".
                    // `tactic` is the enemy's; nullptr here = fall back to it
                    // (keeps the ai_demo AI-player path unchanged).
                    const sf2::scene::TacticDef* player_tactic = nullptr);

    // Seeds the OWNED fight stream (JS `Da.pg=new Rk(L.seed)`, L2701; the
    // frozen clock seed, see `kBootSeed`). Every fight draw - rules
    // (`du.qob`/`pn.M4`), combat (`Lcb`/`R8a`), the AI (`de.ia`) and
    // conditions (`Random`) - uses this ONE stream unless a `roll01` override
    // was injected (the demo/probe path).
    void set_seed(std::uint32_t seed) { prng_.seed(seed); }
    // The shared fight draw exposed to the app's mode resolver: the JS mode
    // battle generation (`p.F().efa` group Random picks) draws on the SAME
    // global `Da.pg` stream (`Rk.jf`). Called once at fight setup, AFTER
    // `set_seed`, so survival waves pick from the live stream.
    float fight_draw01() { return draw01(); }

    // Public `Da.rL()`/`Da.IT` analog: reseed the shared stream in place. The
    // survival VS-intro/`cl` warrior resolutions run off the wall-clock seed
    // (`Da.pg.sL(ed.getDate().getTime())`), NOT the boot seed, so the app
    // layer has to set that state before resolving (see `rules_begin_round`,
    // which reseeds to the same value at the round start).
    void mode_reseed_stream(int seed) { reseed_stream(seed); }

    // JS `v.on()` (the global timescale `v.rO`): 1 at rest, `v.kNa` during
    // the finishing-blow slow-mo. Location layers step with it (`Qi.ia`:
    // `update(1/60 * (1/v.on()))`).
    float game_speed() const { return game_speed_; }

    // JS `v.EQ(a.Xs)` (the VS-intro roster resolution, L50341) runs AFTER the
    // round start's `du.qob` reseed: its draws are 0..40 of the round stream.
    void set_after_round_seed(std::function<void(int)> fn) {
        after_round_seed_ = std::move(fn);
    }

// Perk setup for fight init (`ZOa`/`Pma` analog, §5.4/§5.7): the parsed
// perk catalog (res/perks.xml) + per-side equipped item→perk bindings
// (list.xml `<Perks>`/`<Enchantments>`). Empty refs = no live triggers
// (same as now). Tactic defs by name enable SetTactic (`qpb`/`yZa`).

    // The arena bounds (wall / width-wall / floor) — set by the caller
    // (JS `ca.ggb` L383: v.tFa = location.NU, v.NKa = location.width - NU).
    void set_bounds(float wall, float wall_max, float floor_y);

    // JS `nj` (L885, ERuleRingout): configure the off-screen marker arrows
    // (`sXa` L827-828). The native sim has no ERuleRingout engine (the
    // stages.xml `<Ringout .../>` combat rule is not simulated), so the
    // controller feeds this from the parsed stage rule each round
    // (BattleParams.ringout_*; see apply_stage_ringout_rule): `min_x`/
    // `max_x` are `ZG`/`BH` and `speed` is `tta` (SequentionSpeed default
    // 3). The arrows show while a round is live (JS `f_a` L897) and hide at
    // the round-end cleanup (JS `$_a` L427 -> `onb`/`pnb` L828).
    // Presentation only - never touches the simulation (no RNG).
    void set_ringout_rule(bool enabled, float min_x, float max_x, float speed);

    // Modes setup path (tournament/survival `ModeFight`): rounds/time/
    // recovery, per-side DamageFactor rules, NoBullets flag, enemy
    // rebuild (items/tactic/attrs/perks). Called post-init by the
    // battle flow when a stages.xml battle lands.
    void apply_mode_setup(const ModeSetup& setup);
    // JS `mfb` (L205744): the next series row's enemy swap (`Rk++`,
    // `Zb=pf[Rk]`) inside the SAME battle object. Resets the per-fight round
    // state and re-applies the next `ModeSetup` (enemy rebuild + reward).
    void begin_next_mode_fight(const ModeSetup& setup);
    // The mode row's reward consumed by `apply_mode_setup` (JS `D0(i)`
    // L728049 via `PU`/`bea`); the terminal win's results grant reads it.
    const StageReward& mode_reward() const { return mode_reward_; }

    // Per-frame fight update (JS `ca.Ea` L385 -> `ia` L388). `dt` is the
    // fixed 60 Hz step (1/60). Runs the phase machine, the per-fighter
    // update (AI or input + move execution + physics), hit detection +
    // damage, the round-end checks and the round/battle transitions.
    void update(float dt);

    // The player's input (buffered into the player fighter; JS HUD buttons
    // -> `ca.cka`/`ca.U4`). The demo auto-attacks, so this is optional.
    void player_input(sf2::scene::key_type key, sf2::scene::press_type press);

    // Simple auto-attack driver (the game's `FightAuto` / the demo's
    // "simple auto-attack"): in phase 2, when no move is playing, the
    // player steps toward the enemy when far and punches when in reach.
    // Uses the same move-start path as the AI (bypasses the key buffer).
    void set_auto_attack(bool on) { auto_attack_ = on; }
    // Fight-rule marker (`ERuleNoBulletsReplenishment`, `cj` L869). JS-EXACT:
    // the rule is INERT in the shipped build (its `Ib()` is a bare `debugger`
    // no-op, its ctor never calls `Zf` so it belongs to no group, and nothing
    // reads its `Li`). `wd.LA` (L505) therefore converts my->bullet
    // UNCONDITIONALLY. This setter is retained for API compatibility only; it
    // no longer alters `la_normalize` (the previous skip was a port-only
    // invention).
    void set_no_bullets_replenish(bool on) { no_bullets_replenish_ = on; }

    // Suppresses the fight-entry gong (`rb.Wkb` -> `snd_gong`). The JS fires
    // it from the battle-registration success branch (`sf2.502f0946.js`
    // L1216 `d && rb.Wkb()`), NOT from the `m1a` fight factory the Dojo hub
    // uses (`Tf.init` L1971). Must be set BEFORE `init_locks`. Default off.
    void set_silent_entry(bool on) { silent_entry_ = on; }

    // JS `ca.o1a` L403 (`type=="FightNone" ? a() : ...`) + `ca.kg` L387
    // (`this.Da.type!="FightNone" ? this.Am() : this.xF(2)`): the hub's
    // `FightNone` viewer enters phase 2 DIRECTLY — no StartStance wait, no
    // FIGHT!/ROUND plate, no round timer, no KO/timeout. `xF(2)` (L387-388)
    // also arms the virtual pad (`Za.F().nla(!0)` -> `Za.F().isVisible=true`).
    // Pins the controller in the fight phase: the round-end checks
    // (`Onb` -> `E3a`) never run while this is set.
    void enter_fight_none();
    // JS `FNa` (L409): phase 1 - the fighters' start-stance move starts here
    // via the `RoundStageStart` dispatch. Public because the hub's FightNone
    // viewer (`m1a` factory) runs the normal fight INIT and only then `xF(2)`;
    // going straight to `enter_fight_none()` left the viewer's model with NO
    // move at all (the "dojo character without animation" bug).
    void enter_start_stance();
    // Start the intro's plate clock (called by the fight screen once the `ik`
    // VS overlay is gone). Idempotent.
    void release_intro();

    // [trace, Phase 0] Arms the per-frame pose dump: for the first `frames`
    // fight frames, update() appends one JSONL line to `path` (reference/
    // traces/native_pose.jsonl). Pure trace — the simulation is untouched.
    void set_pose_dump(const std::string& path, int frames);

    // [trace, state harness] Arms the per-frame STATE dump: for the first
    // `frames` fight frames, update() appends one JSONL line to `path`
    // (reference/traces/native_state.jsonl). Mirrors the web oracle's
    // `{"t":"state"}` line field-for-field (see reference/runner/trace.js
    // `stateJson`) so reference/tools/compare_state.py can diff the two
    // mechanically. Pure trace — the simulation is untouched.
    void set_state_dump(const std::string& path, int frames);

    // [trace, audio harness] Arms the per-frame AUDIO dump: for the first
    // `frames` fight frames, update() appends one JSONL line to `path`
    // (reference/traces/native_audio.jsonl) listing the SFX the AudioEngine
    // started that frame, mirroring the web oracle's `{"t":"audio"}` line
    // (trace.js `emitAudio`) so compare_audio.py can diff mechanically.
    void set_audio_dump(const std::string& path, int frames);

    // [FIX Phase 4b — fighter color from the location] Sets the fill color
    // BOTH fighters' meshes are drawn with. The game's fighters are
    // silhouettes filled with the LOCATION's Root Color (dojo_params
    // `<Root Color="0x000000">`, JS `Na.cd`) — not a per-fighter team
    // color. The fight screen calls this with the loaded location's
    // root_color() after init_locks; the default is black.
    void set_fighter_color(std::uint32_t rgb) {
        fighter_color_ = rgb;
        player_.fighter.set_color(rgb);
        enemy_.fighter.set_color(rgb);
        // JS `Na.cd(Lb.N2)` (L824/L833): the SAME location Root Color fills
        // every effect sprite, so the hit sparks inherit it at the source
        // (`av` ctor / `ryb` spawn) — not just at the draw site.
        fx_.set_color(rgb);
    }

    // [debug overlay] The last landed hits: frame, attacker, move, damage,
    // HP after, flags. Panel 5 (damage) renders these; the ring is capped so
    // it stays a debug aid, not a sim state.
    struct HitLogEntry {
        int frame = 0;
        bool by_player = false;
        std::string move;
        float damage = 0.0f;
        float hp_after = 0.0f;
        bool blocked = false;
        bool critical = false;
        bool head = false;
    };
    const std::deque<HitLogEntry>& hit_log() const { return hit_log_; }

    // --- fight state accessors -------------------------------------------
    const FightFighter& player() const { return player_; }
    const FightFighter& enemy() const { return enemy_; }
    // --- Fight-HUD perk icons (JS `Ir`/`Hr`/`Jr`, sf2.502f0946.js L2041-2048)
    // `lk.U0a` (L2031) appends `Hr(type)`; `lk.Pub(action)` -> `Hr.fWa` ->
    // `Ir.init` adds one icon per fired `ModIcon` (type 1) action; `nab`
    // removes it, `Maa` updates the stack. `Ir.l4` pulses (`la(g*.5)`,
    // PulseAmp/Accel/Frames), `Kab`/`t2a` fade (FadeFrames), `TI` is the
    // expiry-overlay opacity, `StackShiftX/Y` shifts a stacked icon.
    struct PerkIconView {
        std::string image;        // action `Image` (dot->slash at draw time)
        // `Jr.stack` (L1053011): `a.stack` — JS `Up.parse`/`Up` ctor NEVER set
        // it (`jp.stack` stays ""), so `Hr.T0a` (`c=a.stack; if(c!="")…`) never
        // finds an existing group and each `ModIcon` action gets its OWN `Jr`
        // (per-icon grouping). The port therefore gives every icon a unique
        // grouping token; the render advances the cursor per icon.
        std::string stack;
        // The owning `ModIcon` action identity. JS `Hr.Nmb`/`Hr.Maa` match
        // `d.action == a` (the action OBJECT, L1054338/L1053963), not the
        // name; the port's bus carries the action `<Name>` in `ModState`, so
        // this is the closest stable identity. `perk_icon_remove` and the
        // `ApplyModEffect` handler key on it.
        std::string action_name;
        bool show_expiration = false;  // action `ShowExpiration` (`jp.kx`)
        // The owning mod's live `Uf` total/remaining, copied each frame by
        // `advance_perk_icons` (JS `Ir.Pfa()`=`action.Uf`, `Ir.wCa()`=
        // `action.Iv`). After the mod expires the JS action object persists by
        // reference, so the port keeps the last copy (the overlay freezes
        // through the fade-out, as the JS does).
        int timer_uf = 0;        // remaining (`uf`)
        int timer_uf_total = 0;  // `Uf`
        int stack_count = 0;      // `Ir.V5`
        float alpha = 0.0f;       // `Pk` (0..1)
        int pulse_left = 0;       // `ZS`
        int pulse_frame = 0;      // `IA`
        bool pulse_phase = false; // `$S`
        bool fading_in = true;    // `yta` (true = fade-in phase, `MMa(!0)`)
        bool removing = false;    // `Ir.ia` L2043: `MMa(!1)` started `t2a`
        float scale = 0.5f;       // last `g*.5`
    };
    // JS `Hr.Nmb` (L1054236 `nab`) -> `Ir.MMa(!1)` (L1051): start the icon's
    // fade-out (`t2a`, `Ir.ia` L2043); it removes itself at `Pk==0`. Fired when
    // the owning `ModIcon` action leaves the active list (JS `bLa(a,!0)`,
    // L665575 -> `cka(...,true)` -> `nab`). The JS `Ir` has NO lifetime timer -
    // the old port `Frames/180` ttl was an invention.
    void perk_icon_remove(int side, const std::string& name) {
        for (PerkIconView& ic : perk_icons_[side & 1]) {
            if (ic.action_name == name) {   // `Nmb`: first `action == a` match
                ic.removing = true;
                ic.fading_in = false;
                break;
            }
        }
    }
    const std::vector<PerkIconView>& perk_icons(int side) const {
        return perk_icons_[side & 1];
    }
    // Advance every live icon's fade (`Kab`/`t2a`, `Ir` L2042-2043) and pulse
    // (`l4`, L2043) by one 60 Hz frame. Called from `update` (never the
    // uncapped render loop).
    void advance_perk_icons() {
        const FightParams::PerkIconParams& p = FightParams::defaults().perk_icons;
        for (int side = 0; side < 2; ++side) {
            std::vector<PerkIconView>& list = perk_icons_[side];
            for (std::size_t i = 0; i < list.size();) {
                PerkIconView& ic = list[i];
                // `Ir.wCa`/`Ir.Pfa` (L84992/L84998): the expiry overlay reads
                // the owning mod's live elapsed/total off the action object.
                // Copy them here (this runs in the fixed 60 Hz `update`) so the
                // render is a pure replay; a missing mod = expired -> keep the
                // last copy (the JS action reference outlives removal).
                {
                    const sf2::scene::BusSide& bs = bus_.side(side);
                    const auto mit = bs.mods.find(ic.action_name);
                    if (mit != bs.mods.end()) {
                        ic.timer_uf = mit->second.uf;
                        ic.timer_uf_total = mit->second.uf_total;
                    }
                }
                // JS `Ir.ia` (L2043): `iI && (yta ? Kab() : t2a(), ..., Pk==0 &&
                // B())`. Fade in (`Kab`, `yta`) until `Pk>=1` (then idle), or
                // fade out (`t2a`) once `MMa(!1)` set `removing`; remove at 0.
                if (ic.removing) {
                    ic.alpha -= p.fade_out > 0.0f ? 1.0f / p.fade_out : 1.0f;
                    if (ic.alpha <= 0.0f) {
                        ic.alpha = 0.0f;
                        list[i] = list.back();
                        list.pop_back();
                        continue;
                    }
                } else if (ic.fading_in && ic.alpha < 1.0f) {
                    ic.alpha += p.fade_in > 0.0f ? 1.0f / p.fade_in : 1.0f;
                    if (ic.alpha >= 1.0f) {
                        ic.alpha = 1.0f;
                        ic.fading_in = false;
                    }
                }
                // pulse (`Ir.l4`, L2043)
                if (ic.pulse_left > 0) {
                    const int f = ic.pulse_phase
                                      ? static_cast<int>(p.pulse_frames_in)
                                      : static_cast<int>(p.pulse_frames_out);
                    float g = ic.pulse_phase ? 1.0f : p.pulse_amp;
                    if (ic.pulse_frame > f) {
                        ic.pulse_phase = !ic.pulse_phase;
                        ic.pulse_frame = 0;
                    }
                    if (ic.pulse_frame <= f) {
                        const float ia = static_cast<float>(ic.pulse_frame);
                        if (ic.pulse_phase) {
                            g = 1.0f + (p.pulse_amp - 1.0f) / p.pulse_frames_in *
                                           (p.pulse_accel_in * ia * ia /
                                                p.pulse_frames_in +
                                            (1.0f - p.pulse_accel_in) * ia);
                        } else {
                            g = p.pulse_amp -
                                (p.pulse_amp - 1.0f) / p.pulse_frames_out *
                                    (p.pulse_accel_out * ia * ia /
                                         p.pulse_frames_out +
                                     (1.0f - p.pulse_accel_out) * ia);
                            if (g <= 1.0f) --ic.pulse_left;
                        }
                    }
                    ic.scale = g * 0.5f;
                    ++ic.pulse_frame;
                }
                ++i;   // removal happens in the `removing` branch above
            }
        }
    }
    std::vector<PerkIconView> perk_icons_[2];
    // Drains the pending HUD callout signals recorded by the `Gr` producers
    // (`apply_hit`'s `Sf.strike` flags + the hot-ground rule tick). The
    // fight screen appends one `Gr.Gu` element per signal (JS `addElement`).
    std::vector<CalloutSignal> take_callouts() {
        std::vector<CalloutSignal> out;
        out.swap(callouts_);
        return out;
    }
    // Non-draining read of the pending HUD callout signals (state harness).
    const std::vector<CalloutSignal>& pending_callouts() const { return callouts_; }
    // The live per-side `Gr.Gu` DISPLAY list length (JS `Sf.Id.Jh.Gu.length` /
    // `Sf.je.Jh.Gu.length`). The screen owns the sliding element lists
    // (`FightScreen::combo_callout_`); it publishes their lengths here once
    // per fixed step, AFTER the drain + `tick_callouts()`, and then calls
    // `emit_state_dump()` so the state trace reads the SAME end-of-frame
    // `Gu.length` the oracle reads (JS `Gr.ia`/`azb` runs inside `ca.ia`).
    void set_callout_display_counts(int me, int en) {
        callout_display_[0] = me;
        callout_display_[1] = en;
    }
    // [trace] Emit one state-dump line (a no-op unless `--dump-state` armed
    // it). Called by the fight screen at the END of its fixed step, after the
    // callout drain + tick, so the `callouts` field matches the oracle's
    // end-of-frame `Gr.Gu`.
    void emit_state_dump();
    // [probe, authorised] `--tactic <Name>`: force the ENEMY's tactic by
    // name (the tactic_settings.xml `<Tactic Name=..>`) on the live fight,
    // overriding the battle's shipped tactic. Returns false when the name
    // is unknown or the fight has no tactic table. No behaviour change
    // unless the flag is passed.
    bool force_enemy_tactic(const std::string& name) {
        if (tactic_defs_ == nullptr || enemy_.ai == nullptr) return false;
        const auto it = tactic_defs_->find(name);
        if (it == tactic_defs_->end()) return false;
        tactic_ = &it->second;
        enemy_.ai->set_tactic(tactic_);
        return true;
    }
    // [FIX mode enemy model — bug #3] The app layer resolves the mode
    // (tournament/survival) enemy's OWN gear model (JS `xc.cM` L809-810
    // Skeleton+Weapon+Armor+Helm merge) and hands the pointer here BEFORE
    // `apply_mode_setup`/`begin_next_mode_fight`. Without it the enemy rebuild
    // fell back to the shared base `model_` and every mode enemy rendered
    // WITHOUT its armor/weapon skin (the reported "броня и оружие" loss). The
    // caller owns the storage; the pointer is consumed (and cleared) by the
    // next `apply_mode_setup`.
    void set_pending_enemy_model(const sf2::scene::Model* m) {
        pending_enemy_model_ = m;
    }
    // MULTI-WAVE: the per-wave enemy gear model (JS `xc.cM` per wave; `mfb`
    // L205855 -> `Gf` rebuilds the NEW warrior's model from its OWN items).
    // The app resolves each wave's merged Skeleton+Weapon+Armor+Helm model
    // and returns a pointer to STABLE storage; nullptr -> the shared base
    // `model_`. Unset -> every wave keeps the base (legacy behaviour).
    void set_enemy_model_provider(
        std::function<const sf2::scene::Model*(int)> p) {
        enemy_model_provider_ = std::move(p);
    }
    // JS `mfb` (L205855) `a &&` block: advance `Rk` and respawn the enemy from
    // `pf[Rk]`, CARRYING the rounds-won counter (`this.Zb.ng=b`). The new
    // enemy is a FRESH `wd` (`Gf`): full HP, cleared shock/kh, positioned at
    // the enemy spawn (`this.Zb.position=this.location.B_`).
    void spawn_next_enemy_wave();
    // `Rk` (the current wave index) / `pf.length` / the current warrior's raw
    // `WarriorPower` / the current warrior's resolved `FirstName` — read-only
    // probe accessors (the multi-wave evidence).
    int enemy_wave_index() const { return battle_.enemy_wave; }
    int enemy_wave_count() const {
        return static_cast<int>(battle_.enemy_waves.size());
    }
    int enemy_warrior_power() const {
        const int rk = battle_.enemy_wave;
        if (rk < 0 || rk >= static_cast<int>(battle_.enemy_waves.size())) return 0;
        return battle_.enemy_waves[static_cast<std::size_t>(rk)].warrior_power;
    }
    std::string enemy_wave_name() const { return enemy_wave_name_at(battle_.enemy_wave); }
    // JS `dl.GD` (L46424) = `g8 ?? Sb`: the CURRENT round's trial text, i.e.
    // the first ACTIVE `<Description>` rule's alias (`dl.o7a` L46742). Empty
    // when this round has no description rule.
    std::string current_round_description() const;
    // The current wave's resolved `Avatar` (the HUD portrait, JS `Hf`).
    std::string enemy_wave_avatar() const { return enemy_wave_avatar_at(battle_.enemy_wave); }
    // Indexed variants: the in-fight opponent roster (`jk`) lists EVERY wave.
    std::string enemy_wave_name_at(int rk) const {
        if (rk < 0 || rk >= static_cast<int>(battle_.enemy_waves.size())) {
            return enemy_.name;
        }
        return battle_.enemy_waves[static_cast<std::size_t>(rk)].first_name;
    }
    std::string enemy_wave_avatar_at(int rk) const {
        if (rk < 0 || rk >= static_cast<int>(battle_.enemy_waves.size())) {
            return std::string();
        }
        return battle_.enemy_waves[static_cast<std::size_t>(rk)].avatar;
    }
    bool multi_wave() const { return battle_.multi_wave; }
    // [dojo lesson] The PLAYER fighter's animation START since the last drain
    // (JS `Te.x3` L508 -> `Gc.Pf` L671: the model's `Pf` event the lesson
    // handlers `Bo`/`Do`/`Eo` listen on, sf2 L1121/L1123/L1125). `name` is the
    // started move's `Name` (the JS `a.data.name`); `type` is the JS `zY`
    // ("EAnimationMove"/"EAnimationAttack" from the move's XML `Type`).
    struct AnimStart {
        bool valid = false;
        std::string name;
        std::string type;
    };
    AnimStart take_player_anim_start() {
        AnimStart a = player_anim_start_;
        player_anim_start_ = AnimStart{};
        return a;
    }
    // Wielded weapons (disarm identity; JS `$b(Au)` vs `ownHd`, L394).
    // Defaults are Fists; the host sets the player's from the save and the
    // ENEMY's from its resolved stage-Warrior kit (`Zb.Hd.name`, the list.xml
    // weapon item). `*_weapon_model` are the matching models.dat entries
    // (`fighter_model_names` slot 1) so the drop (`wd.Wqb` -> `P2a`) can hide
    // the weapon mesh.
    void set_fighter_weapons(const std::string& player_weapon,
                             const std::string& enemy_weapon,
                             const std::string& player_weapon_model = {},
                             const std::string& enemy_weapon_model = {}) {
        player_.weapon = player_weapon;
        enemy_.weapon = enemy_weapon;
        player_.weapon_model = player_weapon_model;
        enemy_.weapon_model = enemy_weapon_model;
    }
    // Test hook (`--verify-place`): move both anchors so a probe can force
    // either facing. `Ae.Wl` (`Vi.SBa` L704) = sign(enemy_x - me_x); placing
    // the enemy LEFT makes `Wl < 0`, the mirrored-requirement branch of
    // `vm.he` L749 (`a.keys.S1||a.Wl>0 ? this.xn : this.TDa`).
    // [probe] Fire the `ModInvisibility` perk action through the SAME
    // `exec_action` path the perk bus uses (`PERK_INVISIBILITY` ->
    // `ModInvisibility` -> `cLa`/`hpb`/`w5`), so the install -> hide -> tick ->
    // `JNa` revert chain runs on a LIVE fight.
    void debug_mod_invisibility(int owner_side, const std::string& name, int frames);

    // [probe] Fire `PERK_BOSS_WIDOW_SHIELDING`'s slave action (`ModAttributes
    // Name="Shielding" DamageFactor="-16000" Frames="600" Player="Enemy"`) via
    // the real dispatcher, so the boss shield can be measured on a live fight.
    void debug_shield(int owner_side);

    void debug_place_fighters(float me_x, float enemy_x) {
        player_.fighter.teleport(me_x, player_.fighter.world_y());
        enemy_.fighter.teleport(enemy_x, enemy_.fighter.world_y());
    }
    // [probe, authorised] `--mode-enemy-probe`: overwrite both fighters' live
    // HP (JS `parameters.gd`) so a probe can force a round KO and exercise the
    // mode-series advance (`mfb`/`begin_next_mode_fight`) and its round
    // counting/hittability. No behaviour change unless the probe calls it.
    void debug_set_hp(float player_hp, float enemy_hp) {
        player_.hp = player_hp;
        enemy_.hp = enemy_hp;
    }
    // Test hook (`--verify-place`): drop the player's current move so a probe
    // starts from a neutral state.
    void debug_reset_player_move() { player_.fighter.clear_move(); }
    // [probe, authorised] `--d3-probe`: force the named move on the PLAYER
    // (bypassing the Keys conditions via `ai_start_move`) and return whether
    // it started. Used to drive a specific shipped move (e.g. FansSuperSlash)
    // deterministically for the D3 union proof.
    bool debug_force_player_move(const std::string& name,
                                 bool via_input = false);
    // [probe, authorised] Feed one buffered key edge to the PLAYER through the
    // real `Fighter::input` path. `move_conditions_pass` re-checks a move's
    // `<Keys>` condition against the fighter's buffered `keys_` (with
    // `keys_gm=true`), so a probe that wants to start a key-gated move (e.g.
    // `WallJump_100`'s `<Key Type="Up-Back" PressType="Tap"/>`) must inject the
    // key this way — `ai_start_move` alone can never satisfy it.
    void debug_player_key(sf2::scene::key_type key, sf2::scene::press_type press) {
        player_.fighter.input(key, press);
    }
    // [probe, authorised] `--d3-probe`: at the player's current move frame,
    // print the attacker's part set the OLD way (the `yD(4)` interval's
    // AttackingParts only) and the NEW way (the `xqb` union over every active
    // type-4 interval), then run `hit_test` and print its result. Returns the
    // hit_test outcome.
    bool debug_d3_probe(int frame);
    // Battle prize breakdown (JS `v.kD`/`bzb`/`Fh.lXa`, FLOW_STATIC 4.3).
    // Factors from internal_settings `<RewardsPrize>` (verified values):
    // Perfect $Ia=5, FirstStrike ep=2, ComboCount Ui=1, Shock Ub=3,
    // Styles pk (Turtle 0 .. Fantastic 15; `b6` = the live high-water mark).
    // Totals come from exact `fh_lxa` below (`m6`/`mOa`); `coins_bonus`
    // is the performance part (total minus base) for the results display.
    // `gems_bonus` (`hj.Uo` = `oc.mOa` = `oc.OY`) is the reward row's `Bonus`
    // (`Uo`) handed to `Fh.lXa` as its `c` arg (JS `Sua` L635983
    // `bzb(..., c=e.Tb, a!=null?e.Uo:0, ...)`) and granted via `Ewa(Uo,3)`.
    // The shipped `<Reward Money>` reaches 7.46e12, so the coin fields are
    // int64 (JS numbers are float64).
    struct BattlePrize {
        bool perfect = false;      // player took no hits
        bool first_strike = false;  // player landed the battle's first hit
        int max_combo = 0;         // player's best consecutive run
        int shocks = 0;            // player's shock hits
        int style_value = 0;       // `b6`: EAa style index 0..5 (JS `Fh.HNa`)
        std::int64_t coins_bonus = 0;   // m6 minus base (display)
        std::int64_t coins_total = 0;   // m6: what the player receives
        // `oc.PY` (`Fh.lXa` L1058251 `this.oc.PY+=v.Vk(b)`): the reward row's
        // `Tb` (money) folded by `Vk` = `ceil(money / 10^p.o.kq)`. This is the
        // `goldPrize` row value (`Lr.ZMa` L1070009 `vI("goldPrize",a.oc.PY,..)`).
        // Equals the raw row money only when `DenominationDigits==0`.
        std::int64_t coins_base = 0;    // oc.PY
        std::int64_t gems_bonus = 0;    // mOa = OY: the reward row's `Bonus`
        // Per-category bonus COINS (`Fh.lXa` L2054-2056 `oc.P3/ep/Ui/DZ/Ub`).
        // The `goldPerfect`/`goldFirstStrike`/`goldCombo`/`goldShock`/style
        // RESULT rows show these values; the row's `{0}` suffix is the COUNT
        // (`d6`/`c6`/`jU`/`e6`), never the value (see screens.cpp ResultsScreen).
        // JS `Fh.d6` / `c6`: the PERFECT-ROUND and FIRST-STRIKE **counts**
        // (the `{0}` of the results rows, L86428-86429) — not just a flag.
        int perfect_count = 0;
        int first_count = 0;
        std::int64_t coins_perfect = 0;  // oc.P3
        std::int64_t coins_first = 0;    // oc.ep
        std::int64_t coins_combo = 0;    // oc.Ui
        std::int64_t coins_style = 0;    // oc.DZ
        std::int64_t coins_shock = 0;    // oc.Ub
    };
    // JS `hp.pwa`/`Sua` (L635627/L635964) -> `Fh.lXa` (L1058250). The three
    // reward-row inputs are `Sua`'s `prizeBase` (`ph>0 ? ph : dl.ph>=0 ?
    // dl.ph : bool ? ceil(money*xya) : 0`, `xya` = internal_settings
    // `<DefaultPrizeBaseFactor Value="0.003">`), the row's `Tb` (money) and
    // the row's `Uo` (bonus).
    // `kq` = the save `<Warrior DenominationDigits>` (JS `p.o.kq`), the digit
    // count `v.Vk` divides by (`ceil(a / 10^kq)`). Threaded from the caller so
    // `Fh.lXa` matches the JS exactly; default 0 = the shipped save.
    BattlePrize prize(std::int64_t prize_base, std::int64_t money,
                      std::int64_t bonus, int kq = 0) const;
    int phase() const { return static_cast<int>(phase_); }

    // JS `ql` event 0 -> `ca.Jfb` (L15556) -> `Ar.Ew(true)` -> `Gr.Ew(a)`
    // (L85443 `this.Hqa = a`): while the finishing-blow hit-stun / slow-mo is
    // running the callout plates are FROZEN (no slide, no count) — except the
    // type-4 hot-ground plate (`Gr.l_a` L85499 `if (a.HEa) return true`).
    // JS `Br.IFa` (L83648/L84549): the HP bars are latched at the battle end.
    bool hud_bars_frozen() const { return hud_bars_frozen_; }

    bool finish_blow_active() const {
        return finish_blow_pending_ || slowmo_on_ || finish_frozen_ != nullptr;
    }
    // JS `ql.DL` hit-stop (`U1/N3`): the same gh(0) that freezes the callouts
    // (`Gr.Ew(true)` -> `Hqa`). Measured challenge: shock callout span is
    // 151 oracle ticks vs the port's 120 - exactly the 30-tick PauseTime.
    bool hit_stop_active() const { return camera_.hit_stop_active(); }
    // [probe] the three latch flags, for the `SF2_TRACE_CALLOUT` line.
    void finish_blow_flags(bool& pending, bool& slowmo, bool& frozen) const {
        pending = finish_blow_pending_;
        slowmo = slowmo_on_;
        frozen = finish_frozen_ != nullptr;
    }
    const RoundState& round() const { return round_; }
    // [probe] the ROUND number the plate currently shows (`Cr.tca(round.round)`
    // / the port's `banner_round_`). The `--survival-wave-probe` prints it per
    // wave: a survival wave advance must NOT restart it at 1 (JS `mfb` keeps
    // `round.round` monotonic). Read-only.
    int banner_round() const { return banner_round_; }
    bool battle_over() const { return battle_over_; }
    // JS `ca.m$` (L379/397/409): set true when the PLAYER is shocked by an
    // enemy hit during the current round (the `Cgb` branch
    // `... : (this.fe.Cqb(b.block), b.Ub && (this.m$=!0))`, L397), reset at
    // every round start (`Z2` L409 `this.m$=!1`). The battle-end `JZa` (L420)
    // reads it for the `ShockWin` counter (`this.m$ && this.fe.vsb()` ->
    // `Bq("ShockWin")`, L372) — the `Achievement_Name_Win_After_Shock`
    // unlock. The port previously never set/read this flag (port-only gap).
    bool player_shocked() const { return player_shocked_; }
    // --- achievement-counter session (JS `fe` = Vt, L15084) ---------------
    // The per-round hit + outcome records `wqb`/`Cqb`/`JZa` feed; the app
    // layer maps them onto the internal_settings.xml counter defs.
    const std::vector<sf2::scene::AchievementRoundRecord>& achievement_rounds()
        const { return achievement_rounds_; }
    // JS `ca.lW` (L15513 init true; cleared L16519/L16865 when the ENEMY wins
    // a round): drives `BossNoLose` (`KZa` L17232 `if (c && this.lW)`).
    bool achievement_lost_round() const { return achievement_lost_round_; }
    // JS `fe.Brb(a.Vx.j2)` calls (L15174) — the combo-window signal payloads.
    const std::vector<int>& achievement_brb() const { return achievement_brb_; }
    // A monotone counter bumped on every `fe`-feeding event (a recorded hit, a
    // combo-window signal, a round outcome). The app's in-fight achievement
    // tick (JS `ca.EE` L17279) only re-evaluates when this changes, so the
    // per-frame cost of an idle fight is one integer compare.
    int achievement_version() const { return achievement_version_; }
    // JS `Fh.b6` (L2055): the style high-water mark (0..5) the `Dsb`
    // achievement hook reads (`fe.Dsb(Uwb)`, L17296).
    int style_value() const { return prize_fh_.b6; }
    // JS `round.eL` = the ROUNDS-TO-WIN; `complete(round.eL)` (L15310) uses it
    // to normalise a `CounterSpan="Fight"` session value to 0/1.
    int rounds_to_win() const { return round_.length; }
    // JS `Da.type` (the canonical fight type) + `Da.index`/`lg.Kz().length`
    // -- the `KZa` fight-end ladder + the `<Battle Type Not>` counter gate.
    const std::string& fight_type() const { return battle_.type; }
    // JS `Fsb(a ? this.Rk + 1 : this.Rk)` (L17250): the survival wave reached.
    int survival_wave() const { return battle_.enemy_wave; }
    // JS `bea`/`kD` (L413/L415): the result plate's `fu(1.166)` hold is the
    // fight-end sequence; `battle_over_` flips only on its expiry, so the
    // caller's Results push (and reward) happen AFTER the K.O./end stance.
    bool battle_end_pending() const { return battle_end_pending_; }
    // JS: the between-round gate — true from a round's end until the
    // round-break banner (`Cr.tca` L2023) expires into `FNa` (phase 1).
    // The round auto-advances (`Onb` L411 `ZK(); NA(); Z2()`); there is NO
    // host "Next" button in the JS (the old click rect was an invention).
    bool round_wait() const { return round_wait_; }
    // JS `XF` (L370): `(Za.F().isVisible=a) ? this.aha=a : this.ia.visible(a)`
    // — the scene/camera visibility (the whole 3-D view). The draw gate in
    // `FightScreen::render_impl` reads this; the HUD is never hidden.
    bool scene_visible() const { return camera_.visible; }
    void set_scene_visible(bool a) { camera_.visible = a; }

    // JS `ca.JLa(a){this.Ta.ia.Lka(a)}` (offset 199211) via `du`'s per-frame
    // `this.Oe.JLa(c.yk)` (offset 460081): the live Darkness alpha (`yk`,
    // 0..255). `ia.Lka(a){this.uo.wa(a/255)}` (offset 423228) writes it onto
    // the location renderer's black ambient quad. 0 when no Darkness rule is
    // active (JS `JLa(0)` on deactivate, offset 457997).
    float darkness_alpha() const { return darkness_; }
    // The battle winner (null until the battle ends).
    const FightFighter* winner() const { return winner_; }
    const std::vector<RoundOutcome>& round_history() const { return history_; }
    // The arena bounds.
    float wall_min() const { return wall_min_; }
    float wall_max() const { return wall_max_; }
    float floor_y() const { return floor_y_; }
    // The current camera framing (JS ma.Sya).
    const FightCamera& camera() const { return camera_; }
    // The fight HUD.
    FightHud& hud() { return hud_; }
    // The fight frame counter (JS `ca.frame`).
    int frame() const { return frame_; }
    // The last frame's per-second log line (frame % 60 == 0).
    const FightLogLine& last_log_line() const { return last_log_; }
    // The visual effects layer (hit sparks) — presentation only, never
    // touches the simulation (its RNG is a private LCG, not roll01).
    const EffectSystem& fx() const { return fx_; }
    // The magic/effect containers (JS `tl.Rf`, L842-844) fed by the `Yl`
    // "Effect" trigger action (`tl.Nt` L842; split `Gq`/`Hq`). Presentation.
    const MagicEffects& magic_fx() const { return magic_fx_; }
    // JS `bu` (L220406): the `SetDarkness` full-screen overlay (`ca.mV`).
    struct ScreenOverlay;  // fwd-declared; defined below in this class
    const ScreenOverlay& overlay() const { return overlay_; }
    // The current center-screen plate (JS `Cr.type`) — presentation only.
    banner_kind banner() const { return cur_banner_; }

private:
    BattleParams battle_;
    sf2::scene::Model model_;
    // [FIX mode enemy model] See `set_pending_enemy_model`: consumed (and
    // cleared) by `apply_mode_setup` when it rebuilds the mode enemy.
    const sf2::scene::Model* pending_enemy_model_ = nullptr;
    // MULTI-WAVE: the per-wave enemy gear model provider (see
    // `set_enemy_model_provider`) + the pending spawn flag (set by
    // `apply_round_result`'s series-advance branch, consumed by
    // `banner_expire`'s `next_round` -> `spawn_next_enemy_wave`).
    std::function<const sf2::scene::Model*(int)> enemy_model_provider_;
    bool wave_advance_pending_ = false;
    const std::map<std::string, sf2::scene::MoveDef>* moves_ = nullptr;
    // JS `Vm` per interval per side (`bp`/`Rja`/`JU`/`KU`, L396), driven by
    // the `ERuleDamageFactor` rules: `bn.clear` (L436, via `du.mxa` L457799)
    // resets it every round, `bn.Zk` (L436, via `du.F1` L897) sets
    // `bp = Factor` for the rule's side, and `Ul.XL(defender.qb?2:1)` (L395,
    // from the hit-landing path) does `bp *= Rja` while `JU && KU`. Keyed by
    // the `Interval` pointer (stable: the move catalog outlives the fight).
    // Index 0 = JS side 1 (`k$`, the PLAYER's attack side), 1 = side 2 (`FV`).
    struct DamageBp {
        float bp = 1.0f;
        float rja = 1.0f;
        bool ju = false;
        bool ku = false;
    };
    std::map<const sf2::scene::Interval*, std::array<DamageBp, 2>> damage_bp_;
    const std::map<std::string, sf2::data::anim_clip>* clips_ = nullptr;
    std::vector<sf2::scene::TacticsFile> tactics_;
    const sf2::scene::TacticDef* tactic_ = nullptr;
    // P4b: the tactic the PLAYER's roulette weighs with (JS `IKa` L672 —
    // the player's own resolved `<Tactic>`, else "Standard"). Kept separate
    // from `tactic_` (the battle warrior's = the ENEMY's) so the player is
    // never weighted by the enemy's tactic. nullptr = `tactic_`.
    const sf2::scene::TacticDef* player_tactic_ = nullptr;
    // External stream override (the demo/probe path). Empty -> the OWNED
    // `prng_` (JS `Da.pg`) is used for every fight draw.
    std::function<float()> roll01_;
    // JS `Da.IT(a)` (L97728: `Da.pg.sL(a)`): reseed the shared stream in
    // place. `rules_begin_round` calls it with the frozen clock value
    // (`du.qob`'s `Da.rL()`, L97723).
    std::function<void(int)> reseed01_;
    // The OWNED fight stream (JS `Da.pg`, L2701: `Da.pg=new Rk(L.seed)`;
    // `Xx`+`Rk` L98397/L97733). Shared by EVERY fight draw - rules, combat,
    // AI and conditions - like the game's single global `Da.pg`. Seeded with
    // the boot `L.seed` (L102533) = the frozen clock (see `kBootSeed`).
    DaPrng prng_{boot_seed()};
    // JS `Gc.ia` (L28299) runs BEFORE the fighters' `wd.ia` in the tick and
    // builds its buckets from `Gc.Tu` (the events raised during the PREVIOUS
    // frame). The port therefore hands the AI the previous frame's model
    // events, not the current one: an `AnimationEnd` raised at frame N is
    // dispatched at N+1, where the same pass also carries the watch's
    // synthetic `KeyPressed` (and `Pkb` wins over the type-10 bucket).
    std::vector<sf2::scene::TrigBus::FrameEvent> ai_events_prev_;
    // JS `Gc.Gnb` runs ONE `dxa`/`DK` walk per frame over the union of that
    // frame's events; the port splits it into the clip-end pass
    // (`try_select_move("AnimationEnd")`) and the player `Gc` pump. When the
    // clip-end pass already drew the model's `uf.sja`, the pump must not draw
    // the same type-10 bucket again (oracle bucket f=372/455 has ONE `Me`
    // DK call; the port doubled it at f=242/325).
    bool player_animend_drew_ = false;
    // The ended clip's animation-name list on this frame's player type-10
    // event (JS `Gc.EZa` -> `Im.compare`). The pump's type-10 bucket must run
    // the SAME `anim_end_matches` filter as the clip-end pass, else a named
    // `<AnimationEnd Name="ThrowFall"/>` spec is admitted on an unrelated end.
    std::vector<std::string> player_ended_anim_names_;
    std::function<void(int)> after_round_seed_;
    // The shared fight draw (JS `Da.pg.jf()`, L2352): the external override
    // when installed, else the owned `prng_` (`Rk.s4(1)` == `Rk.jf`).
    float draw01();
    // JS `uf.RJa()` (L115) = `Math.random()` — the UNSEEDED stream `wd.R8a`
    // (L531) pulls its two shock rolls from. Deliberately NOT `Da.pg`:
    // routing them through the shared fight stream desynced crit/AI.
    static float math_random01();
    // JS `Da.IT(a)` (L2353: `Da.pg.sL(a)`): reseed the shared stream in
    // place (the `cl.pmb` reseed).
    void reseed_stream(int seed);
    // JS `wd.$db(a,b,c)` (L523: `this.i_.add(a,b,c)`) — the per-hit
    // accumulator fed `(Zi, i6a(SZ), JP)` in `Cgb` (L395). Same call order
    // as the HP spend, so the entries line up with the logged hits.
    struct DamageLogEntry {
        float zi = 0.0f;         // the post-`ws` Zi
        std::string attr;        // `i6a(SZ)` — the max-Shift attack attr
        std::string defense;     // `JP`
    };
    std::vector<DamageLogEntry> i_;

    // Pending HUD callout signals (`Gr` producers); drained by the fight
    // screen each frame (`take_callouts`). JS pushes into `Gr.Gu` directly.
    std::vector<CalloutSignal> callouts_;

    // The PLAYER's setup-time kit (the save's six slots), kept pristine because
    // the disarm swaps the Weapon row to Fists in `player_.owned_items` and the
    // round reset must rebuild the original moveset.
    std::vector<sf2::scene::OwnedItem> player_kit_;
    FightFighter player_;          // JS `kc` (params) + `yb` (fighter)
    // [FIX body separation] the side used when the pair is EXACTLY coincident
    // (|dx| == 0, no sign to split on) - keeps the split from flickering.
    // [replay] `SF2_REPLAY_LOG=<tape>`: force each fighter's clip on its
    // `atframe`, so the player's own fight can be reproduced deterministically
    // (the tape is built by `reference/tools/log_to_tape.py`).
    struct ReplayEntry {
        int slot = 0;
        std::string clip;
        float clamp_dx = 0.0f;
    };
    std::map<int, std::vector<ReplayEntry>> replay_log_;
    bool replay_log_active_ = false;

    float last_sep_dir_ = 1.0f;
    bool sep_dir_valid_ = false;
    // [FIX jitter] the push actually applied last frame (eased toward the target)
    float sep_push_p_ = 0.0f;
    float sep_push_e_ = 0.0f;
    std::deque<HitLogEntry> hit_log_;  // last 8 hits (debug overlay)
    FightFighter enemy_;           // JS `Zb` (params) + `pb` (fighter)
    AnimStart player_anim_start_;  // [dojo lesson] see take_player_anim_start
    sf2::scene::TrigBus bus_;      // perk trigger bus (`tb`; ZOa registers)
    sf2::scene::PerkSetup perk_setup_;  // stashed for per-round Yka
    bool no_bullets_replenish_ = false;  // `ERuleNoBulletsReplenishment`
    // The mode row's reward (JS `D0(i)` L728049) consumed by
    // `apply_mode_setup`; the terminal win's results grant reads it back.
    StageReward mode_reward_;
    const std::map<std::string, sf2::scene::TacticDef>* tactic_defs_ = nullptr;
    std::vector<std::string> player_items_;  // equipped names (Item conds)
    std::vector<std::string> enemy_items_;
    // The LIVE perk set per side (JS `parameters.Oa` = `Wk()`'s merged
    // learned + warrior + equipped-item perks). This is what `Bm.he`
    // (`<Perk>`) scans; `FightFighter::fighter.perks()` only carries the
    // learned subset (and is empty for the enemy), so the merged set is
    // stashed here in `setup_bus` for the condition ctx fill.
    std::vector<std::string> perk_names_me_;
    std::vector<std::string> perk_names_enemy_;
    // Item name -> its perk names (`PerkSetup::item_perk_names`), for `bc.FE`
    // (the disarm drop disables the DROPPED weapon's triggers, JS L700207).
    std::map<std::string, std::vector<std::string>> item_perk_names_;
    PrizeFh prize_fh_;             // JS `Fh` (fresh per battle via kD)
    // The fighter mesh fill color (the location Root Color; default black).
    std::uint32_t fighter_color_ = 0x000000u;
    RoundState round_;             // JS `round` ($t L1239)
    fight_phase phase_ = fight_phase::idle;  // JS `eu`
    int frame_ = 0;                // JS `ca.frame`
    // [beyond-reference] last frame the cloak ability started (recharge gate).
    int last_cloak_frame_ = -1000000;
    bool battle_over_ = false;     // JS `xJ` (battle finished)
    // --- finishing-blow hit-stun + slow-mo (JS `ca.uhb`/`q_a`/`rgb`) -------
    // `game_speed_` is the global timescale `v.on()` (`v.YT` sets it, `v.dB`
    // = 1 is the rest value). `finish_blow_pending_` is `ca.pW` (armed by
    // `uhb`, consumed by `q_a`); `slowmo_on_` is `ca.yt`. `finish_frozen_` is
    // the `ca.xX` (`new cu(a)`) owner (the attacker whose `xd.y5(!1)` disable
    // holds), `finish_freeze_frames_` counts `cu.Sc` in 1/60 s ticks up to
    // `finish_freeze_total_` (`v.iNa`=2 s / `v.jNa`=4 s).
    float game_speed_ = 1.0f;              // `v.on()`
    bool finish_blow_pending_ = false;     // `ca.pW`
    bool slowmo_on_ = false;               // `ca.yt`
    FightFighter* finish_frozen_ = nullptr; // `ca.xX`
    int finish_freeze_frames_ = 0;         // `cu.Sc` (frames)
    int finish_freeze_total_ = 0;          // `v.iNa`/`v.jNa` * 60
    int finish_blows_ = 0;                 // [probe] `uhb` arm count
    // A LETHAL hit freezes the whole fight for 30 sim frames before the KO
    // fall. Measured against the oracle: every KO holds BOTH clip playheads
    // and the camera for exactly 31 state samples (the hit frame + 30), then
    // `PhysicalFall` starts - boss-butcher f=473/1232/1830, boss-wasp
    // f=524/1049/1640. The port used to queue the reaction on the hit frame,
    // so the ragdoll started 31 frames early (boss-butcher divergences from
    // native f=343). `ko_hold_frames_` is the frames still to skip.
    int ko_hold_frames_ = 0;
    // JS `bea`/`kD` (L413/L415): true while the result plate holds the
    // fight-end sequence. `battle_over_` is set only when the plate expires
    // (`banner_expire` case `end_battle`), so the Results appear after the
    // K.O./end-stance hold instead of on the winning frame.
    bool battle_end_pending_ = false;
    const FightFighter* winner_ = nullptr;
    bool auto_attack_ = false;     // the demo's simple auto-attack driver
    bool round_live_ = false;      // JS `h9` — a round is in progress
    // JS `bea` L16910-16917: the battle end runs `yrb()` FIRST — the HP bars
    // latch `Br.IFa` (`l5(a)` L84549) on BOTH sides — and only then the
    // between-round heal `NA()` (skipped for `FightRaid`). `Br.ia` L83648
    // (`if (!this.IFa) { this.Qyb(); }`) therefore stops re-targeting the live
    // HP, so the heal is never animated on the bars.
    bool hud_bars_frozen_ = false;
    // JS `lk.ia(a)` (L84573-84577): while the round is LIVE (`a` = `round.Vt`)
    // the style meter is ticked TWICE per frame, once otherwise. Set by the
    // phase-2 branch of `update()`.
    bool style_double_tick_ = false;
    bool dga_ = false;             // JS `Dga` — a hit landed this round
                                   // (`ep` = !Dga, L394; init false L380)
    // Wave log: the last AI decision string, so the `[ai]` diagnostic line
    // (K2/pZ/strike-memory) prints once per change instead of every frame.
    std::string last_ai_log_;
    // Battle prize stats (JS `v.kD`/`bzb` factors, FLOW_STATIC section 4.3):
    // first-strike side, set on the battle's first landed hit (else none).
    bool battle_first_hit_ = false;  // any hit landed yet this battle
    bool battle_first_by_player_ = false;
    // JS `ca.m$` (L379): the player was shocked by an enemy hit this round
    // (set in the `Cgb` hit path, cleared at each round start `Z2`). Read by
    // the battle-end `ShockWin` counter (`JZa` -> `vsb`).
    bool player_shocked_ = false;
    // --- achievement-counter session state (JS `fe`, L15084) --------------
    // One record per round (JS `fe.Ob.Hv` per-round latches + the `wqb` hits).
    std::vector<sf2::scene::AchievementRoundRecord> achievement_rounds_;
    // JS `ca.lW` (L15513/L16519): false once the ENEMY wins a round.
    bool achievement_lost_round_ = false;
    // JS `fe.Brb(a.Vx.j2)` (L15174) calls (the combo-window signal, per call).
    std::vector<int> achievement_brb_;
    // Bumped on every `fe`-feeding event; the app's in-fight achievement tick
    // re-evaluates the counter thresholds only when this changes.
    int achievement_version_ = 0;
    bool round_wait_ = false;      // JS: between a round's end and `FNa`
    bool plate_solver_reset_ = false;  // round >=2 bind reset already done at plate start
                                   // (the round-break banner holds it)
    // JS `ca.o1a` L403 / `kg` L387: the `FightNone` viewer (the Dojo hub)
    // pins phase 2 and skips the round flow (`Onb`/`E3a`) entirely.
    bool fight_none_ = false;
    // The fight-entry gong is a battle-registration artifact (see
    // `set_silent_entry`), not an `m1a` factory one.
    bool silent_entry_ = false;
    // The StartStance input buffer (JS `wd.WC` L426 + `llb` L429): ONE slot
    // - the FIRST press during phase 1 (StartStance) wins (JS `N0a` L426
    // `b.WC==-1&&(b.WC=a)`); it is replayed when the fight starts
    // (enter_fight) as if the player pressed now.
    sf2::scene::key_type start_buffer_key_ = sf2::scene::key_type::up;
    bool start_buffer_filled_ = false;
    // FightNone (dojo viewer) genesis alignment: the JS trace frame 0 is
    // the pre-tick post-oL pose; skip the viewer's first advance so the
    // port's dump frame 0 draws that state instead of post-tick-1 (see
    // the FightNone warmup comment in enter_start_stance).
    bool fightnone_first_tick_pending_ = false;
    // JS `Cl.ia` one-shot (`dW`, L566-567): last-SUCCESSFULLY-tested
    // (move, interval) per attacker name. `dW` latches ONLY on a successful
    // test (`return this.dW=c,!0`), so a frame whose geometry whiffs
    // re-tests on the next frame instead of killing the whole swing.
    // Cleared at every clip start (JS `wd.x3` -> `Fu.hob()`, dW=null),
    // keyed by the per-move-start serial so a repeat of the SAME move
    // (unchanged pointer) also re-tests.
    std::map<std::string, std::pair<const void*, const void*>> cl_last_;
    std::map<std::string, int> cl_move_;
    std::uint64_t next_child_serial_ = 1;
    // Per-move interrupt serial (`Fighter::interrupt_count()`), keyed like
    // `cl_move_`; a change publishes perk-bus slot 11 (AnimationInterrupted).
    std::map<std::string, int> cl_intr_;
    bool hit_audit_ = false;  // `[hitaudit]` per-frame hit row probe
    bool start_stance_done_ = false;  // phase 1 -> 2 gate
    // JS `xF(1)` (L15810) only QUEUES the `RoundStageStart` event
    // (`this.Bg.Ih(1, d.Vb)` L15827); the bus dispatches it on the NEXT
    // frame's `this.Bg.ia()` (L15886), so the stage-start move (the intro
    // stance clip) starts on the SECOND phase-1 frame. The port fired the
    // event synchronously, starting the clip one frame early (phase 1 one
    // frame short). Armed after the first phase-1 update so the auto-play
    // pick waits one frame, exactly like the deferred bus dispatch.
    bool intro_pick_armed_ = false;
    int end_stance_frames_ = 0;    // phase 3 hold (the FIGHT!/KO banner)
    // JS `Onb` (L411) `h9` / `Ewb` (L404): a plain next-round holds phase 3
    // (the scene VISIBLE) until the end-stance animation ends (`kg` L387 ->
    // `h4a` -> `Ewb` -> `h9`), so the loser plays its KO/knockdown animation
    // BEFORE the round hides the arena and advances. While true, phase 3
    // advances the fighters' clips and watches for the clip end.
    bool end_stance_pending_ = false;
    // [MEASURED challenge transition] JS `h4a` sets `JJ`/`h9` on the gate
    // frame and the transition runs on the NEXT frame's `Onb` (round++ at
    // ora1159 vs the port's same-frame nat1028). The gate below therefore
    // requires `stance_ended` on two consecutive frames.
    bool stance_ended_prev_ = false;
    // [FIX results-plate timing] JS `ca.Pf` (L15718) raises the KO/PERFECT/
    // GREAT/TIMESUP/RINGOUT plate on the FIRST EndStance `AnimationStart`
    // after `eu` becomes 3 (`i4a` L16719 -> `xF(3)` L15810), i.e. ONE frame
    // after the phase-3 start, when `Bg.ia()` (L15886) drains the
    // `Bg.Ih(1,d.Vb)` stage event (L15827) and the EndStance move starts
    // (`Te.Skb` L508 -> `x3` -> `Pf`). `enter_end_stance` only ARMS this; the
    // `end_stance` update raises the plate on that AnimationStart frame.
    bool end_stance_plate_armed_ = false;
    // The round result of the round that just ended (used to pick the K.O.
    // plate art when the deferred `end_stance_pending_` raises it).
    round_result last_round_result_ = round_result::ko;
    // JS `ca.Pf` (L196253, EndStance `eu==3`): the plate chosen for this round
    // end — perfect/great for a player win (`Cr.GZ`), timesup/ringout for the
    // rules, `none` when the JS `Pf` default branch shows nothing.
    banner_kind result_plate_ = banner_kind::none;
    // --- the banner machine (JS class `Cr` L2022-2027) --------------------
    // `Cr.Sc` is a SECONDS countdown and `Cr.wU` the arm flag:
    //   `fu(a){this.Sc=a;this.X(!0);this.wU=!0;...}` (L2026)
    //   `aa(a){...!this.pause&&this.wU&&(this.Sc-=a,this.Sc<=0&&this.ONa())}`
    //   `ONa(){this.X(!1);this.wU=!1;this.yA.Z(this.type)}` (L2026)
    // `Cr.tca` (L2023) additionally holds `wU` false for a 500 ms
    // `wh.delay` before the countdown starts.
    banner_kind cur_banner_ = banner_kind::none;   // JS `Cr.type`
    float banner_time_ = 0.0f;     // JS `Cr.Sc` — hold remaining, SECONDS
    bool banner_armed_ = false;    // JS `Cr.wU` — the countdown is running
    float banner_arm_delay_ = 0.f; // JS `wh.delay(...,500)` — the 500 ms arm
    // [MEASURED challenge transition] the JS `wh.delay` (setInterval 500ms)
    // fires relative to its registration point in the frame: plates raised
    // during the scene pass (intro Z2 via vhb) decrement on the arm-expiry
    // tick, plates raised during the fight pass (transition Z2 via Onb)
    // decrement from the NEXT tick. Set per raise (see round_start).
    bool banner_arm_no_fallthrough_ = false;
    banner_action banner_action_ = banner_action::none;  // the `vhb` dispatch
    int banner_start_ = 0;         // frame_ when the banner was raised
    int banner_round_ = 0;        // the ROUND N number shown on the banner
    // The `ik` VS overlay (`screens.cpp`) holds the intro's plate clock: while
    // set, `banner_tick` does not run, so the ROUND plate is not consumed
    // during the overlay. Cleared by `release_intro` once `!vs_active_`.
    bool intro_hold_ = true;
    // [FIX lead-in solver steps] Each fighter's `ia_ticks_` at `round_start`
    // (player slot 0, enemy slot 1): `enter_start_stance` tops the steps
    // since this mark up to the JS lead-in count (131) with bind-pose
    // advances, reproducing the solver stepping the JS runs under the VS
    // overlay + ROUND plate before phase 1.
    int round_start_ia_ticks_[2] = {0, 0};
    // The visual effects layer (hit sparks) — presentation only.
    EffectSystem fx_;
    // The magic/effect containers (JS `tl.Rf` = `Gq`/`Hq`, L842-844): the
    // `Yl` "Effect" trigger action (`Uh(a){a.gwb(this)}` L728 -> fighter `Nt`
    // bus -> `tl.Nt` L842) routes a started effect into `background()`
    // (`Gq`, OnBackground) or `foreground()` (`Hq`). Presentation only.
    MagicEffects magic_fx_;
    // JS `nj` (ERuleRingout) marker state (L885): `ZG`/`BH` axis bounds and
    // `tta` (SequentionSpeed). Set via set_ringout_rule; presentation only.
    bool ringout_rule_ = false;
    float ringout_min_ = -1.0e5f;  // JS `ZG` default (`of(a,-1E5,1E5)` L886)
    float ringout_max_ = 1.0e5f;   // JS `BH` default
    float ringout_speed_ = 3.0f;   // JS `tta` (SequentionSpeed default 3)
    // JS `ca.Iga` (init false L380; reset in `I0a` L409; set by `F1` L897
    // `ERuleInvertJoystick -> this.Oe.Iga=!0`): the input-inversion flag
    // consumed by `ca.LBa` (L399) in `N0a`/`O0a` (L426).
    bool invert_joystick_ = false;
    // --- stage <Rules> engine (JS `du` L894-910) --------------------------
    std::vector<FightRule> rules_;  // parsed rules (JS `du.Ae`)
    // The UNSPLIT mirror of `battle_.rule_children` after the eclipse filter
    // and the Round/Level gate — i.e. exactly the list the oracle reads as
    // `fight.Da.jh()` (`dl.jh` L59361). `dump_state_frame` reports this, so
    // the counted `rules.total/active` match JS (an ApplyTo=All rule is ONE
    // entry here, split into two only in `rules_` for the runtime effects).
    std::vector<FightRule> rule_report_;
    // JS `pn.CB` (L879): the chosen RandomRule child per group. The pick is
    // drawn once (`Zsa == 1`, `Refresh != EachRound`) or every round
    // (`Zsa == 2`, `Refresh="EachRound"`, `du.DKa` L38401); it is cached here
    // so the once-only groups keep the same choice across rounds.
    std::map<int, int> random_pick_;
    // JS `pn.CC`/`pn.a$` (L28165-28168): the NoDoubles REMAINING and USED lists
    // per random group. They live on the `pn` instance, i.e. across rounds
    // (and waves) of one fight - `M4` (L28171) picks from CC, removes the pick
    // when `aVa` (NoDoubles), and resets CC from `Ae` once it is exhausted.
    std::map<int, std::vector<int>> random_remaining_;
    std::map<int, std::vector<int>> random_used_;
    std::set<int> random_group_seeded_;
    // JS `bu` (L220406) — the full-screen overlay the `SetDarkness` perk
    // (type 25) installs via `ca.Nqb` (L199177 -> `this.mV = new bu(...)`).
    // `bu.Qh` (L220546) ramps its alpha once per frame.
    struct ScreenOverlay {
        bool active = false;
        float alpha = 0.0f;   // `uo.wa(a/255)` -> 0..1
        int frames = 0;       // `bu.frames` (FrameTimer)
        bool show = false;    // `bu.show`
        int aa = 0;           // `bu.aa` (cursor; <0 = finished)
    };
    ScreenOverlay overlay_;
    // JS `Ow` (L710...) — the `MoveModel` perk (type 31) tween: lerp the owner
    // model from `start` to `target` at `step` per frame, axis-locked.
    struct ModelTween {
        bool active = false;
        float dx = 0.0f, dy = 0.0f;   // target - start (owner-space delta)
        float progress = 0.0f;         // `Ow.JZ`
        float step = 0.05f;            // `Ow.s2`
        bool axis_x = false, axis_y = false;  // `cI`/`dI` (`Axis` X/Y)
    };
    ModelTween move_tween_[2];
    // JS `ca` area state (L406): `e$` (qca), `c$`/`d$` (Nma), `g9`, `P8`.
    float area_e_ = 0.0f;           // `e$` (the RandomArea full width)
    float area_cmin_ = 0.0f;        // `c$` (left bound, world)
    float area_cmax_ = 0.0f;        // `d$` (right bound, world)
    bool area_gate_ = false;        // `g9` (QB)
    bool area_enabled_ = false;     // `P8`
    bool in_area_[2] = {false, false};  // `rR` per fighter side
    std::uint32_t l_seed_ = 0;      // `L.seed` analog for `L.pfb()` (L32962)
    sf2::scene::DaPrng area_prng_;  // `ij.pX` (the rule's own Rk)
    float darkness_ = 0.0f;         // `JLa(yk)` — the live Darkness alpha
    std::uint32_t pfb() {           // `L.pfb` (L32962): `(seed+1)%2147483647`
        l_seed_ = (l_seed_ + 1u) % 2147483647u;
        return l_seed_;
    }
    int rule_round_ = 1;            // JS `cz` (`rob(round>0?round:1)`)
    bool rule_pending_ = false;     // JS `ca.Pu != null`
    round_result rule_result_ = round_result::ko;  // JS `ca.ey`
    bool rule_winner_player_ = false;  // JS `Pu.wfa()` winner resolution
    std::vector<RoundOutcome> history_;
    FightLogLine last_log_;
    float wall_min_ = 80.0f, wall_max_ = 1880.0f, floor_y_ = 0.0f;
    FightCamera camera_;
    // [FIX camera start - JS `ql` init] The JS camera is initialized at the
    // FIRST live fight frame: at its f=0 the focus is exactly the spawn midpoint
    // (measured 831.5,-101.5), while the port initialized the camera during
    // setup and then chased through the pre-fight frames, so its first traced
    // frame already read 830.800,-224.295 - 122 units low. Latch below re-arms
    // the first-call snap once, when the fight goes live.
    bool cam_live_started_ = false;
    FightHud hud_;
    float time_since_log_ = 0.0f;

    // --- pose dump (trace infrastructure, no behavior change) --------------
    std::string pose_dump_path_;
    bool pose_names_written_ = false;
    int pose_dump_frames_ = 0;      // frames left to dump (0 = off)
    int pose_dump_written_ = 0;     // lines written so far
    std::FILE* pose_dump_file_ = nullptr;

    // Appends one JSONL line for the current frame to the dump file
    // (lazily opened on the first dumped frame; closed after the last).
    void dump_pose_frame();

    // --- state dump (mechanical differential harness, no behavior change) ---
    std::string state_dump_path_;
    int state_dump_frames_ = 0;     // frames left to dump (0 = off)
    int state_dump_written_ = 0;    // lines written so far
    std::FILE* state_dump_file_ = nullptr;
    int callout_display_[2] = {0, 0};  // live `Gr.Gu` lengths (per side)
    void dump_state_frame();

    // [probe, authorised] `SF2_TRACE_PROJ=1`: one compact JSON line per live
    // `<CreatePlayer>` child (`[proj]`) and per live magic/effect instance
    // (`[fxp]`) per 60 Hz sim frame. This is the mechanical trace the ranged /
    // shooting-weapon tests and the oracle projectile diff consume.
    void dump_proj_frame();

    // --- audio dump (mechanical differential harness, no behavior change) --
    std::string audio_dump_path_;
    int audio_dump_frames_ = 0;     // frames left to dump (0 = off)
    int audio_dump_written_ = 0;
    // [FIX one audio row per fight frame] The oracle's tracer emits exactly one
    // `{"t":"audio"}` line per fight frame (`if (fight.frame ===
    // tr.lastFightFrame) return;`). The port called `dump_audio_frame()` from
    // every `emit_state_dump()`, and on some frames that runs twice, so the
    // trace carried 2500 rows for 2068 frames (432 duplicated frames with
    // identical content) - `compare_audio.py` then double-counted every `play`.
    int audio_dump_last_frame_ = -1;
    std::FILE* audio_dump_file_ = nullptr;
    void dump_audio_frame();

    // --- fight helpers (JS ca methods) ------------------------------------
    // JS `xF` (L388): set the fight phase + sync the fighters' stance.
    void set_phase(fight_phase p);
    // JS `tx` (L407): round init (timer = round length, Vt = false).
    void round_init();
    // JS `tx` (L407) / `Z2` (L408-409): the AUTOMATIC round advance. Raised
    // by the round-end epilogue (`Onb` L411 `NA(); Z2()`) and by the
    // round-plate chain `ca.tx` -> `Cr.wca` (L2023) -> `ONa` (L2026) ->
    // `vhb` (L410) case 1. Increments the round counter, applies the
    // round resets and raises the round-break banner (`Cr.tca` L2023).
    void round_start(bool arm_no_fallthrough = false);
    // --- the banner machine (JS class `Cr` L2022-2027) --------------------
    // JS `Cr.fu` (L2026): raise a banner and start its `Sc` countdown.
    void banner_show(banner_kind kind, float seconds, banner_action action,
                     bool arm_after_delay);
    void banner_tick(float dt);   // JS `Cr.aa` (L84366)
    // JS `kg` (L15772) <- `wd.eIa` (L21004) <- `Te.lS` (L23100): the phase-1
    // -> 2 gate — one call per fighter per phase-1 frame.
    void intro_stance_end_tick(FightFighter& f);
    void banner_expire();         // JS `Cr.ONa` (L2026) + the `ca.vhb` (L410)
                                  // dispatch carried by `banner_action_`
    // JS `FNa` (L409) / `Rkb` (L410) / `i4a` (L409): the phase transitions.
    void enter_fight();
    void enter_end_stance();
    // JS `Onb` (L411): the round-end check (KO / timeout).
    void check_round_end();
    // --- stage <Rules> engine (JS `du` L894-910) --------------------------
    // JS `ca.F1` L428 -> `du.rob` L900 (`cz`, `osb`, ...): per-round reset +
    // activation by the `kI`/`Ti` gates; then `du.f_a` L896-897 shows the
    // Ringout markers (`ca.H1a` L390 -> `sXa`).
    void rules_begin_round(int round);
    // Build `rule_report_` (the unsplit `Da.jh()` mirror) from
    // `battle_.rule_children`: the SAME eclipse filter + Round/Level gate the
    // runtime pass uses. Called at fight init (round 1, JS `ca.F1` in the
    // ctor) and from `rules_begin_round` (every round), so the reported list
    // is live from the first frame — exactly like the JS `Da.Ae`.
    void rebuild_rule_report(int round);
    // JS `ca.$_a` L427 -> `du.Iwb` L898 + `ca.onb` L390: round-end cleanup.
    void rules_end_round();
    // JS `ca.ia` L389 `PC(1,3)` -> `du.Ih(1,3,ze)` L896: the per-frame rule
    // detection pass (the Ringout `nj.hh` + the TimeOutWin timer end).
    void rules_frame();
    // JS `nj.hh` (L885-886): the tracked node leaves [ZG,BH]x[dN,HO] ->
    // `setActive(false)` + fire. Returns true when the rule fired.
    bool rules_ringout_detect(FightRule& r);
    // JS `en.ZZa` (L860-861): true iff EVERY HotGround `<Node>` zone has the
    // tracked fighter's node OUTSIDE it (all-outside = "safe"). Resolves each
    // zone's bone by name on `f`.
    bool rules_hot_zones_out(const FightRule& r, const FightFighter& f);
    // JS `jn.hh`/`Rba` (L866-867): LoseFall — arm `tN` from the tracked
    // fighter's current animation (cp==4 `Lba(a.AI)`, L848) or, for a
    // Physical rule, the fall reaction (cp==7), then the node-zone exit.
    // Returns true when the rule fired.
    bool rules_lose_fall(FightRule& r);
    // JS `du.Oob` (L901) + `ca.BT` (L392-393): apply a fired rule's effect
    // (Ringout -> `ey=4`; TimeOutWin -> `ey=2`) and record the winner.
    void rules_fire(FightRule& r);
    // JS `du.F1(a)` (L897) + `du.kZ` (L902) + `du.m_a` (L902-903): the
    // per-round rule apply pass — `Zk` on every active rule (Attributes
    // deltas, RemoveInterval, RechargeMagicEachRound, Tactic, the resets),
    // then the Invulnerability `ola` pass and the Resistance `dta` pass.
    void rules_apply_round_effects();
    // JS `du.kZ` (L902): the per-side `wV` (bit 10) AND over the active
    // Invulnerability / Combo / Crazy `!ws`, then the opposite fighter's
    // `ola(!b)` (`Rea(a==1?2:1)`). `side` 3 -> both.
    void rules_kz(int side);
    // JS `du.Oob` via the hit-scope `Ih(5/6/11,...)` calls (L896 + `ca.Cgb`
    // L396): the landed-hit rule effects — LifeSteal heal, Regeneration
    // counter reset, Points accumulation/fire, WinCombo/WinShock.
    void rules_on_hit(FightFighter& atk, FightFighter& def,
                      const sf2::scene::HitRecord& rec);
    // JS `f_a` L897 `ERuleRingout -> this.Oe.H1a(ZG,BH,tta)` (marker show).
    void rules_show_markers();
    // JS `E3a` L412-413 `wfa()` (L848): the winner for a fired `Pu` rule.
    // `true` = the player (kc) wins; `false` = the enemy (Zb).
    bool rule_winner_is_player(const FightRule& r) const;
    // JS `E3a` (L412): apply a round result (rounds-won, winner flags).
    // The current round's achievement record (created on demand; the
    // `round_.number` keys it so a fresh round gets a fresh record).
    sf2::scene::AchievementRoundRecord& achievement_cur_round();
    void apply_round_result(round_result result, const FightFighter& winner,
                            const FightFighter& loser);
    // JS `Onb` L411 `a`: ARM the battle end at the round result (the body runs
    // after the end-stance animation, `h9`).
    void arm_battle_end(const FightFighter& winner);
    // JS `bea` (L413): the battle end.
    void end_battle(const FightFighter& winner);
    // JS `NA` (L414): the between-round recovery (heal qDa, clear flags).
    void between_rounds_recover();
    // JS `vfa` (L413): the round winner by HP. `vfa(!0)` =
    // `this.kc.gd<=this.Zb.gd ? this.Zb : this.kc` — the tie (`<=`) goes to
    // the ENEMY (`Zb`), the player (`kc`) wins only on a strict `>`.
    const FightFighter& round_winner_by_hp() const;
    // JS `ca.Zw`/`v.YT` (L211...) — turn the finishing-blow slow-mo on/off:
    // `v.YT(a ? v.kNa : v.dB)` and (via `de.ia`) `1/v.on()` for both
    // fighters' clip advance.
    void set_slowmo(bool on);
    // JS `ca.q_a` + `ca.xX.Qh` (the per-frame finishing-blow tick): `q_a`
    // turns slow-mo on while `pW`; `cu.Qh` counts the freeze and resumes the
    // attacker (`y5(!0)`) once `Sc >= v.iNa`/`v.jNa`.
    void tick_finish_slowmo();
    // JS `ca.uhb`'s damage prediction `b = a.Pd.bCa(b,!1,!1,null,null)` — the
    // damage the ATTACKER's type-4 interval would deal to `def` with no
    // block, no crit and no hit capsule (the `LAa(...,null)` fallback
    // defense). Used to decide `a.Pd.parameters.gd <= b` (the finishing blow).
    float predict_interval_damage(const FightFighter& atk, const FightFighter& def,
                                  const sf2::scene::Interval& iv,
                                  const sf2::scene::MoveDef& mv) const;
    // The per-fighter update (AI / input + move execution + physics).
    void update_fighter(FightFighter& me, FightFighter& foe, float dt);
    // JS `ca.Hnb` tail (L11860): the LXa COM-align of the PW fighters (both
    // started an Ml move this tick whose `wpa` == the live phase `eu`).
    // Called right after the pair of update_fighter() in every phase branch.
    void com_align_pass();
    // [beyond-reference] Lynx's cloak: the reference's `EnableBossAbility ->
    // Pi.dS` is a `{debugger}` stub, so the shipped build never starts
    // `InvisibilityCloakPlayer`; the live game always lets Lynx cloak (user
    // confirmed). The move is fully data-driven: its own `<Conditions>` (Keys
    // waived for the AI) + `<Tactics>` distance gate are evaluated by
    // `ai_start_move`, and the perk chain then fires by itself
    // (`EveryFrame Step=3` + `CurrentAnimation InvisibilityCloakPlayer` at
    // frame 13 -> `ModInvisibility`).
    void try_boss_ability(FightFighter& me, FightFighter& foe);
    // Stamps the condition context's geometry: the two fighter roots, the
    // signed gap, the move facing sign `Ae.Wl` (`Vi.SBa` L704) and the scene
    // wall bounds the `Object="Wall"` Distance refs resolve against (`ee.q9a`
    // L788). `me`/`foe` are the two sides in `To - From` = `foe - me` order.
    void fill_ctx_geometry(FightContext& ctx, const FightFighter& me,
                           const FightFighter& foe) const;
    // Stamps the CONDITION STATE the item/perk/mod conditions read: the two
    // fighters' equipped items (JS `parameters.jt()` — the SAME list
    // `ra.Hza` tests, i.e. `FightFighter::owned_items`), their live perk sets
    // (`parameters.Oa`) and the live mod names per side (`Sia`/`S3`).
    // `me_side` = 0 for the player, 1 for the enemy (the `bus_` index).
    // Without this the `<Item>`/`<Weapon>`/`<Perk>`/`<ModExists>` conditions
    // evaluated against EMPTY sets and never matched.
    void fill_ctx_cond_state(FightContext& ctx, const FightFighter& me,
                             const FightFighter& foe, int me_side) const;
    // Builds one fighter (shared init helper). `weapon_subtype` selects the
    // TacticWeapon-based move list; `owned` (when non-empty) selects the
    // Locks-based list (JS `ra.Hza`). `not_ai` = JS `Fj==false` (NotAI, no
    // AiController); `not_animation` = JS `QD==false` (NotAnimation, no clip
    // attach — the dummy holds its bind pose); `model` = the fighter's own
    // model (nullptr = the shared fight `model`).
    FightFighter make_fighter(const std::string& nm, bool is_player, float x, float y,
                              int max_hp, const std::string& weapon_subtype,
                              const std::vector<sf2::scene::OwnedItem>& owned,
                              bool not_ai = false, bool not_animation = false,
                              const sf2::scene::Model* model = nullptr,
                              const std::vector<std::string>& perks = {},
                              const std::vector<std::string>& other_perks = {});
    // The hit test (JS `ca.Enb` -> `wd.tKa` -> `Fu.ia`).
    bool hit_test(FightFighter& atk, FightFighter& def, const sf2::scene::MoveDef& move,
                  int frame, sf2::scene::HitCapsule& hit_cap,
                  sf2::scene::CapsuleHit& ch,
                  const sf2::scene::Interval*& hit_interval,
                  const sf2::scene::HitCapsule*& atk_cap);
    // JS `wd.HZa` gate position (hzaGate L500-501): yD(4) pick + invuln
    // bypass check BEFORE geometry. Returns the interval to test, or null.
    const sf2::scene::Interval* hza_pick(const FightFighter& atk,
                                         const FightFighter& target,
                                         const sf2::scene::MoveDef& move, int frame);
    // `[hitaudit]` per-frame hit row probe (off by default): the attacker's
    // active Window (`c7a` L691), the active parts (`xqb` L553 incl. the
    // `rw` swap), the overlap result and the chosen `<Hit>` window name
    // (`Ul.B8a` L775). Toggled process-wide via `sf2::scene::set_hit_audit`.
    void set_hit_audit(bool v) { hit_audit_ = v; }
    // Applies a landed hit (damage + knockback; JS `ca.Cgb` L394-397).
    // `atk_cap` is the attacker's strike capsule (`b.Py`, L395) - the source
    // of the `Hyb` hit direction (`sx/Zs .ma-.mf`); null when the interval
    // has no AttackingParts.
    void apply_hit(FightFighter& atk, FightFighter& def,
                   const sf2::scene::MoveDef& move, const sf2::scene::Interval& iv,
                   const sf2::scene::HitCapsule& hit_cap, const sf2::scene::CapsuleHit& ch,
                   int frame, const sf2::scene::HitCapsule* atk_cap = nullptr,
                   int child_index = -1);
    // --- move `<Actions>` dispatch (JS `wd.BNa` L523) ----------------------
    // The ported action kinds: `Sound` (`wd.dwb` L519 -> `fm.fka` L735 gate +
    // `ta.ak(name, looped, volume)` L1264), `RandomSound` (`wd.fwb` L519 ->
    // `am.ab()` pick + `ta.ak`), `StopSound` (`wd.ewb` L519 -> `ta.Jwb`),
    // `SetEndStage` (`cm.Uh()` L738 — empty), `ShakeScreen` (`wd.Wvb` L519 ->
    // `Pi.uS` L424 -> `ql.DL` L370 = `FightCamera::apply_hit_effect`),
    // `CameraWeight` (`wd.ANa` L520 -> `Pi.fS` L424 `{debugger}` — a no-op),
    // `EnableBossAbility` (`wd.$vb` L520 -> `Pi.dS` L397 `{debugger}` — a
    // no-op) and `AddBullets` (`wd.Tvb` L519 -> `hZ`+`LA` L505 MagicBullet /
    // `vZa`+`Amb` L524 RaidChargeBullet).
    // `owner` supplies `xc.voice` for the `fka` gate and is MUTATED by
    // `AddBullets` (the JS `wd` IS the fighter — `hZ`/`vZa` write its
    // `bh`/`dO`); `why` tags the log line ("frame", "Strike", "Hit",
    // "AnimationEnd"). `conds` is the condition context used for each
    // action's own `<Conditions>` (JS `cb.Ti` L724, `Fd($c)` -> true when
    // empty).
    // `child_owner` (optional): the owning CHILD MODEL when `owner` is the
    // synthetic `ih` view `advance_child` builds (JS `wd.BNa` runs on the
    // child model itself, so its `<Effect>`/`StopEffect` anchor on the
    // child's OWN pose/bone and its side comes from `parameters.qb`). A
    // synthetic `owner` is not `&player_`/`&enemy_`, so the side/context
    // resolution needs the real child to answer for it.
    void dispatch_move_actions(
        const std::vector<const sf2::scene::MoveAction*>& acts,
        FightFighter& owner, const char* why,
        const sf2::scene::FightContext& conds,
        const sf2::scene::ChildModel* child_owner = nullptr);
    // JS `uf.sja(a)` (L115): `Math.floor(uf.OKa.RGa() * a)` with
    // `at.Nlb` (L115) = `Math.random()` — an UNSHARED global stream, NOT the
    // fight's `Da.pg`. Native: `math_random01()` (the pinned mulberry32 —
    // see `R8a`'s note), so the pick never perturbs `draw01()`.
    int random_sound_index(int n);
    // Rebuilds a fighter's physics body from its current pose.
    void rebuild_body(FightFighter& f, const FightFighter& foe);

public:
    // --- root `<Triggers>` (JS `Fa.Exb` L708 -> `ra.Dm`) --------------------
    // The GLOBAL trigger set (the parsed root `<Triggers>` block), handed in
    // by the app before `init`; `setup_bus` (inside init, and per round)
    // lock-filters + registers it per side. A setter rather than another
    // `init` parameter keeps the two `init` overloads and their call sites
    // untouched.
    void set_global_triggers(const std::vector<sf2::scene::GlobalTrigger>* triggers) {
        global_triggers_ = triggers;
    }
    // Number of global triggers whose `<Locks>` passed for `side` (0 =
    // player, 1 = enemy). Diagnostics only.
    std::size_t global_trigger_count(int side) const {
        return side == 0 ? global_me_.size() : global_enemy_.size();
    }
    // The parsed global set's action count, for the report.
    std::size_t global_action_kinds() const;
    // Whether the port dispatches this global action kind (`lz.create` name).
    static bool global_kind_dispatched(const std::string& kind);

    // The live child models (JS `wd.vd` / the spawner's child list, filled by
    // `<CreatePlayer>`). Presentation only — they never enter the hit test.
    const std::vector<sf2::scene::ChildModel>& children() const { return children_; }

    // JS `wd.fya` (L535-536): `e == null -> (b = a.h7a(a.items), e = new ih(b))`
    // — the child is built from ITS OWN resolved item set (`wd.ylb` L268939:
    // the named list.xml item, else the spawner's `CopyParentType` item), NOT
    // from the spawner's merged body. The models.dat cache lives in the app
    // layer, so the app supplies the resolved child model here (nullptr = keep
    // the spawner's shared `model_`, the previous behaviour).
    // `owner_items` = the SPAWNER's live owned items: JS `parameters.Fd(type,
    // subtype)` resolves a `<Item CopyParentType>` against the spawner's SLOT
    // map, which for a multi-wave boss is the CURRENT wave's kit (the app's
    // captured first-warrior list is stale from round 2 on).
    using ChildModelProvider = std::function<const sf2::scene::Model*(
        const sf2::scene::MoveAction&, bool /*is_player*/,
        const std::vector<sf2::scene::OwnedItem>& /*owner_items*/)>;
    void set_child_model_provider(ChildModelProvider f) {
        child_model_provider_ = std::move(f);
    }

    // JS `wd.ylb` (readable.js:16205-16213): a NAMED `<Item>` resolves to
    // its list.xml catalog row (`p.items.$b(name).clone()`, then `Geb`
    // applies the authored attrs) — the child's SubType comes from the
    // CATALOG, not the name. Unresolved names (MAGIC_PROJECTILE,
    // ABILITY_SPORE — absent from the shipped catalog in both the
    // extracted tree and the JS dat) add NO item, exactly like the JS.
    // The app owns the catalog; unset -> the legacy subtype=name mapping.
    using ChildItemProvider = std::function<bool(
        const std::string& /*name*/, sf2::scene::OwnedItem& /*out*/)>;
    void set_child_item_provider(ChildItemProvider f) {
        child_item_provider_ = std::move(f);
    }

    // Probe (env `SF2_CHILD_PROBE`): the shipped fights reach 0
    // `<CreatePlayer>` rows (the action-kind census), so this drives one
    // synthetic create -> play -> render -> delete cycle through the EXACT
    // dispatch path and writes the observed child counts to the out-params.
    void probe_child_cycle(bool for_player, int ticks, int* spawned,
                           int* live_after_spawn, int* live_after_delete);

    // --- ability-button cooldown rings (JS `Pi.Irb` L202013 -> `fu.Hrb`
    // L229772) -------------------------------------------------------------
    // The `yp` bus consumer: `Irb(a)` scales `a.value*100`, clamps slot 12 to
    // 97 when it sits in (97,100), gates on `a.Ft!=0 && Da.type!="FightPVP"`,
    // and dispatches `sg.Hrb(a.awa, b, a.frames)`, which calls the matching
    // button's `qL(b, frames)` (L951754: the widget's displayed fill `Yx`).
    // Slot -> button: 9 Punch, 10 Kick, 11 Ranged, 12 Magic, 14 Kick (Super).
    // The value is the fill percent (0..100). This is the DISPLAYED fill
    // (`ig.Yx`, L951754): `qL` starts a `yx` tween toward the target, and
    // `step_ability_pad` advances it. JS init (the `fu` ctor L229772):
    // Punch/Kick/Ranged 0, Magic 100 (`this.Eg.qL(100,1)`).
    struct AbilityPad {
        float punch = 0.0f;     // slot 9  (`Si`)
        float kick = 0.0f;      // slot 10 / 14 (`fh`)
        float ranged = 0.0f;    // slot 11 (`di`)
        float magic = 100.0f;   // slot 12 (`Eg`)
    };
    const AbilityPad& ability_pad() const { return ability_pad_; }

    // JS `ig.aa(a)` (L951754): advance every in-flight `yx` fill by `dt`
    // seconds. The fight calls this once per frame (like `fu.update` ->
    // `ig.aa(L.K.sk.Bm)`).
    void step_ability_pad(float dt);

private:
    // The live pad fill (JS `ig.Yx`; the `fu.Hrb` -> `qL` target + the `yx`
    // tween state). See `AbilityPad`.
    AbilityPad ability_pad_;
    // JS `ig.wh` (`yx` tween, L951754): per-button (0 punch, 1 kick, 2 ranged,
    // 3 magic) the in-flight fill animation `{time, duration, from, to}`.
    struct AbilityTween {
        bool active = false;
        float time = 0.0f, dur = 0.0f, from = 0.0f, to = 0.0f;
    };
    AbilityTween ability_tween_[4];
    // JS `ig.qL(a,b)` (L951754): set slot `idx`'s target `a` with `b` frames.
    void ability_qL(int idx, float target, int frames);
    // --- child models (JS `ih`, `wd.vd`, the `su` spawn cache) -----------
    // JS `wd.bwb` (L518) -> `wd.fya` (L535-536): `<CreatePlayer>`.
    void spawn_child(FightFighter& owner, const sf2::scene::MoveAction& act);
    // JS `wd.cwb` (L519) -> `Pi.Kja` (L405): `<Delete>`.
    void delete_child_target(FightFighter& owner, const sf2::scene::MoveAction& act);
    // JS `wd.awb` (L518): `<PlayAnimation>`.
    void play_child_animation(FightFighter& owner, const sf2::scene::MoveAction& act);
    // `Vv(a)` (L516): the child whose `ab()==name`, else the first child.
    sf2::scene::ChildModel* find_child(const std::string& name, bool is_player);
    // `m.find(c.me, d => d.name == anim)` + `c.NS(...)` (L505): start a clip
    // on `c` by animation name from its move list.
    void play_child_clip(sf2::scene::ChildModel& c, const std::string& anim,
                         FightFighter& owner);
    // `wd.pKa` (L517) / `Pi.Kja` (L405): retire the child and push it back
    // into the spawner's `su` cache keyed by `cacheName`.
    void remove_child(std::size_t i);
    // Per-frame child clip advance (`da.ia` L547) + the child's own
    // `AnimationEnd` actions (the shipped child clips self-delete).
    void update_children();
    void advance_child(std::size_t i);
    // [FIX F4 child pick geometry] fills a child successor-pick context
    // (Birth/IntervalEnd/AnimationEnd/EveryFrame) with the child's posed
    // geometry: Me = the child model, Enemy = the opposing fighter,
    // walls + a `ref_pos` over both posed skeletons (JS `ee.nt`).
    void fill_child_pick_ctx(sf2::scene::FightContext& ctx,
                             const ChildModel& c) const;
    // One child-clip `<Actions>` batch (JS `wd.BNa` L523 on the `ih`): the
    // child's own pose/side drive the actions, so the prepared
    // `dispatch_move_actions` call gets a synthetic `ih` view plus the real
    // child as `child_owner`.
    void dispatch_child_actions(
        std::size_t idx, const std::vector<const sf2::scene::MoveAction*>& acts,
        const char* why);
    std::vector<sf2::scene::ChildModel> children_;
    // JS `su` (L536-537): `pull(cacheName)` recycles, `push(cacheName, m)`.
    std::map<std::string, std::vector<std::size_t>> child_cache_;
    // The app-supplied per-`<CreatePlayer>` model resolver (see the public
    // `set_child_model_provider`). Unset -> the spawner's merged `model_`.
    ChildModelProvider child_model_provider_;
    // The app-supplied catalog resolver for NAMED child items (see
    // `set_child_item_provider`). Unset -> legacy subtype=name mapping.
    ChildItemProvider child_item_provider_;

private:
    // `ra.yz`/`Su.nw`: lock-filter `*global_triggers_` against `conds`.
    void register_global_triggers(const sf2::scene::FightContext& me_ctx,
                                  const sf2::scene::FightContext& enemy_ctx);
    // Evaluate the lock-passing global triggers of BOTH sides whose `<Events>`
    // contain `event` (the MOVE event name, `kz.create`) and whose
    // `<Conditions>` pass, dispatching their supported actions through
    // `dispatch_move_actions` (owner side's fighter + context).
    // `value` is the event payload for the subclasses whose `compare`
    // filters on it (`Sm` ModExpires L770: exact `Ki==data`; `Tm`
    // RoundStageStart L772: `iz.XBa(Ki)==data`; `Km` AnimationStart L766:
    // `Ki==""` or `Ki` in the owner's animation list). An event node with a
    // non-empty `Name` that does not equal `value` is skipped; `nullptr`
    // (Strike/Hit) keeps the name-agnostic behaviour the earlier waves had.
    // `side` = 0/1 restricts the scan to that side's registered set (the
    // per-model publishers: ModExpires/AnimationStart); -1 scans both.
    // `hit` (Hit/Strike only) is the landed-hit context: its `has_last_hit`/
    // `last_hit_type`/`last_hit_animation` (JS `sm.he` reads `a.IL`) are
    // copied into the per-side context so the global `<Hit>` trigger
    // conditions (CriticalEffect/BlockEffect/HitEffect) evaluate.
    void dispatch_global_triggers(const char* event_name, const char* why,
                                 const char* value = nullptr, int side = -1,
                                 const sf2::scene::FightContext* hit = nullptr,
                                 const std::vector<std::string>* anim_names = nullptr);
    // The `<Triggers>` EveryFrame publish is per-frame, so its
    // informational line is printed once per side+trigger (the dispatch
    // itself runs every frame — only the log is deduped).
    std::set<std::string> global_logged_;

    const std::vector<sf2::scene::GlobalTrigger>* global_triggers_ = nullptr;
    std::vector<const sf2::scene::GlobalTrigger*> global_me_;
    std::vector<const sf2::scene::GlobalTrigger*> global_enemy_;

    // --- perk trigger bus (`tb`) -----------------------------------------
    // `ZOa` (L398-399): build live trigger sets from the PerkSetup and
    // register both sides (`Gf`).
    void setup_bus(const PerkSetup& perks);
    // Condition context for one side (0 = player, 1 = enemy).
    // `hit_dmg` feeds `?Hit[].Damage` (the in-flight mg.Damage).
    sf2::scene::CondCtx cond_ctx(int side, double hit_dmg = 0.0,
                                 double hit_base_damage = 0.0);
    // The current hit record's values, kept as members: the JS `Bb` persists
    // (`this.Bb` L22647) and its `Zi` (`?Hit[].Damage`) / `ODa`-derived
    // `?Hit[].BaseDamage` stay readable by action-value expressions evaluated
    // OUTSIDE `run_bus_hit` (e.g. `exec_action`'s `eval_set_value`), which the
    // shipped `perks.xml` `<SetRangeVariable Value="... ?Hit[].BaseDamage">`
    // rows (L915/926) rely on. Updated at every hit-scope fire.
    double cur_hit_damage_ = 0.0;
    double cur_hit_base_damage_ = 0.0;
    // Fire a hit-scope slot (6/7) and execute: combat actions fold into
    // `rec`/fighters via `decide_hit_perks`, state actions apply now.
    // `out_has_damage/out_damage` report the last SetHit Damage (`ppb`
    // sets `Zi` directly — the caller bypasses the lethal clamp).
    void run_bus_hit(int slot, const sf2::scene::TrigVars& vars, int fired_side,
                     sf2::scene::HitRecord& rec, FightFighter& atk, FightFighter& def,
                     int depth = 0, bool* out_has_damage = nullptr,
                     float* out_damage = nullptr);
    // Execute one non-hit action (mod registry / vars / logs). `owner_side`
    // is the trigger owner's side; `foe_side` the other.
    void exec_action(const sf2::scene::PerkTrigger& t, const sf2::scene::PerkAction& a,
                     int owner_side, int depth = 0);
    // EveryFrame tick + mod `ia` tick + interval edge detect for one side.
    void tick_bus_side(int side);
    // Fire one perk-bus slot with `vars` and execute the drained actions
    // (the non-hit path: `Gj` -> `v_a` -> `lY` -> `Qh` -> `exec_action`).
    // Used by the animation-event publishers (slots 9/10/11) and the combo
    // signal (slot 4).
    void fire_bus_slot(int slot, const sf2::scene::TrigVars& vars, int side,
                       bool has_info = true);
    // `ia` mod tick for one side (Uf countdown, JNa, slot-14 publish).
    void tick_mods(int side);
    // Shared JNa state bindings for the mod tick.
    sf2::scene::ModTickCtx mod_tick_ctx();
    // Magic/bullet normalize (`LA` without the link branch) + slot-8 publish.
    void la_normalize(FightFighter& f);
    void fire_slot8(int side);
    // JS `Pi.Irb` (L202013) + `fu.Hrb` (L229772): drain both fighters'
    // `yp`/`lHa` queues and update `ability_pad_`.
    void apply_ability_events();
    // Magic per-fighter init + per-round reset (`Ka`/`yKa`).
    void init_magic();
    // One fighter's magic reset (JS `wd.yKa` L504: `zL(0)`, `yL(
    // InitialCharge)`, `LA`) — shared by `init_magic` and the
    // `ERuleRechargeMagicEachRound` per-side apply (`fmb` L397).
    void reset_magic_fighter(FightFighter& f);
    // Samples the fighter's idle pose (JS: the weapon stance idle).
    void sample_idle(FightFighter& f);
    // The enemy's initial/round pose: the stance idle, or — when the stage
    // Warrior is NotAnimation (JS `QD` L195) — its BIND pose (a 1-frame
    // empty clip, exactly as the dojo hub does at screens.cpp:3510-3512).
    void sample_enemy_idle();
    // The HUD countdown seconds (JS Sf.iPa: gma - round.time).
    int hud_timer() const;
};

} // namespace sf2::scene
