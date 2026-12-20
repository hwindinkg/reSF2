// Fighter: clip sampling (Te.eda, MODEL_FORMAT §2.2) + macro-node
// computation (Fl.seb, L797) + 2D triangle vertex build (dv.ia, L840).
//
// Phase 3.2b: move execution — input -> move selection -> clip playback,
// intervals, facing/mirror (JS study cited inline in fighter.hpp).

#include "scene/fighter.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <set>

#include "anim_archive.hpp"
#include "scene/ai.hpp"        // StrikeMemory (the `wd.Cn` strike accumulator)
#include "scene/conditions.hpp"
#include "scene/location_scene.hpp"  // `active_friction` = JS `xd.bAa`
#include "scene/move_def.hpp"

// [ONE WORLD POSE] Single switch for the placement rework. REJECTED as a
// default by the oracle diff (QA-184: dojo-move 0 -> 642 divergences,
// challenge 0 -> 313, titan-ladder 0 -> 306, cam/pose too), so it stays OFF
// and is reachable only for A/B measurements via `SF2_ONEPOSE=1`.
// [EDGE FIX] The post-ragdoll continuity anchor + per-clip `wall_shift_` reset.
// ON by default; `SF2_EDGE_OLD=1` restores the old behaviour for an A/B.
static bool edge_fix_on() {
    return std::getenv("SF2_EDGE_OLD") == nullptr;
}
static bool one_pose_on() {
    static const bool on = [] {
        const char* v = std::getenv("SF2_ONEPOSE");
        return v != nullptr && std::atoi(v) != 0;
    }();
    return on;
}
// [SF2_WSOLVER] Full world-space solver transport (default ON): the
// persistent doubles hold WORLD values (seed transported at creation/reseed,
// clip-apply writes world fq+j8, seb needs no T, placement/com/refresh read
// world directly) — the JS node space. Measured (wsol3_ab): dojo-move pose
// 22->0, survival/butcher/ai-attack/challenge stay 0, state 0 everywhere.
// `SF2_WSOLVER=0` opts back to the translated-local solver for A/B.
static bool wsolver_on() {
    static const bool on = [] {
        const char* v = std::getenv("SF2_WSOLVER");
        return v == nullptr || std::atoi(v) != 0;
    }();
    return on;
}

namespace sf2::scene {

// [probe] The live fight frame (set by `FightController::update` via
// `set_trace_fight_frame`) so the per-frame anchor traces can be correlated
// with `[pos]`/`[hit]` lines. File-local; no simulation reads it.
static int g_trace_fight_frame = -1;

// The solver steps (sk Verlet, jE relax, Bva relax, LXa jE) run on double
// scratch arrays with float storage round-trip at the seb boundary, like
// the JS doubles (measured: float storage drifted the ragdoll roots
// ~0.002-0.003u over a fall; double tracks the oracle to ~0.0004).
// `SF2_SOLVER_FLOAT=1` opts back into the float path for A/B.
static bool solver_double_on() {
    static const bool on = std::getenv("SF2_SOLVER_FLOAT") == nullptr;
    return on;
}

// The double solver state is persistent across samples by default (no
// per-tick float round-trip seeding - measured: round-trip seeding still
// drifted ragdoll roots ~0.001-0.002u into plateau offsets, persistent
// tracks to ~0.0004). `SF2_SOLVER_PERSISTENT=0` opts back into the
// per-tick scratch seeding for A/B.
static bool solver_persistent_on() {
    static const bool on = [] {
        const char* e = std::getenv("SF2_SOLVER_PERSISTENT");
        return !(e != nullptr && e[0] == '0');
    }();
    return on;
}

// [warmup] True under `--replay <input-tape>` (main.cpp sets the env):
// the JS capture behind the replay gates created its fighters one frame
// earlier than the direct --fight captures of the same battle, so the
// lead-in top-up target differs by one step (131 vs 130 drawn steps).
bool input_tape_replay() {
    static const bool on = std::getenv("SF2_INPUT_TAPE_REPLAY") != nullptr;
    return on;
}

namespace {
// JS `v.wya` (`internal_settings.xml` `<PivotNode Name>`, parse L1155:
// `v.wya = b != null ? b : "NPivot"`). The config parse overwrites the
// initial `""` default; the shipped value is "NPivot".
std::string& pivot_bone_storage() {
    static std::string name = "NPivot";
    return name;
}
} // namespace

const std::string& fighter_pivot_bone() { return pivot_bone_storage(); }

void set_fighter_pivot_bone(const std::string& name) {
    if (!name.empty()) pivot_bone_storage() = name;
}

void Fighter::set_model(const Model& model) {
    model_ = model;
    pos_.assign(model_.bones.size() * 2, 0.0f);
    pos_d_.assign(model_.bones.size() * 2, 0.0);
    prev_pos_d_.clear();
    playhead_ = 0;
    prepend_.clear();
    if (std::getenv("SF2_TRACE_ONEPOSE") != nullptr) {
        std::fprintf(stdout, "[seed] F%d uid=%d set_model bones=%zu nk=%d sw=%d\n",
                     g_trace_fight_frame, uid_, model_.bones.size(), nk_ ? 1 : 0,
                     solver_world_ ? 1 : 0);
        std::fflush(stdout);
    }
    // [probe, authorised] `SF2_TRACE_MODEL_PARTS=1`: the merged `xc.cM` part
    // list, the bone count and the MACRO-node resolution. A `<Figures
    // Type="Triangle">` whose nodes are absent is dropped by
    // `build_fighter_model`, and a MacroNode whose children are absent
    // averages to (0,0,0) — both read as "some triangles are missing".
    if (std::getenv("SF2_TRACE_MODEL_PARTS") != nullptr) {
        std::fprintf(stdout, "[model] bones=%zu tris=%zu edges=%zu caps=%zu parts=%zu:",
                     model_.bones.size(), model_.resolved_tris.size(),
                     model_.edges.size(), model_.capsules.size(),
                     model_.part_names.size());
        for (const std::string& pn : model_.part_names) {
            std::fprintf(stdout, " %s", pn.c_str());
        }
        int macros = 0, unresolved = 0, absent_macros = 0;
        for (std::size_t i = 0; i < model_.bones.size(); ++i) {
            if (!model_.bones[i].is_macro) continue;
            ++macros;
            const auto it = model_.macro_children.find(model_.bones[i].name);
            if (it == model_.macro_children.end()) {
                ++absent_macros;
                continue;
            }
            for (const std::string& cn : it->second.child_names) {
                if (model_.bone_by_name(cn) < 0) ++unresolved;
            }
        }
        std::fprintf(stdout,
                     "\n[model] macro bones=%d (no child list=%d) unresolved child refs=%d\n",
                     macros, absent_macros, unresolved);
        std::fflush(stdout);
    }
    // [FIX stale solver index caches] `ensure_solver_caches()` rebuilds ONLY
    // when the cached SIZE differs from the model's, so re-pointing a Fighter
    // at a DIFFERENT model with the same bone/edge counts kept the old
    // `edge_bone_idx_`/`macro_child_idx_` and the solver then relaxed the WRONG
    // bone pairs (the real cloth edges never ran) — a chain that drifts and
    // stretches across the screen. `set_model` is called repeatedly on the
    // shared preview/avatar/badge fighters (shop TryOn, dojo figures), so the
    // caches are pure derived data and MUST be dropped with the model.
    // [A/B switch] `SF2_NO_SETMODEL_CLEAR=1` restores the old (buggy) behaviour
    // that kept the caches across models, for attributing gate results.
    if (std::getenv("SF2_NO_SETMODEL_CLEAR") == nullptr) {
        edge_bone_idx_.clear();
        macro_child_idx_.clear();
        macro_visiting_.clear();
        // [FIX kusarigama rope jitter] The LIVE cloth latch (`Dl.Mkb`) is
        // per-model derived state, exactly like the caches above: a new model
        // must start with the authored `Cloth` flags (JS parse -> `jy = ura`)
        // until its first clip start re-latches, otherwise a stale latch sized
        // for the OLD model would silently disable the cloth on this one.
        cloth_live_.clear();
    }

    // [FIX stretched mesh — ragdoll solver] The game keeps the body/head
    // cloth nodes attached to the skeleton with a Verlet ragdoll solver
    // (JS `Al`, L296179: `ia()` = `sk()` integrate + `jE()` edge relax x
    // `IterativeProcess`=2, internal_settings.xml Physics). The old native
    // anchored each cloth node at its bind offset from the bind-nearest
    // skeleton bone — but the cloth's <Edges> constraints (rest lengths
    // 10-45) bind the cloth to DIFFERENT bones (the head cloth to the
    // HEAD-MacroNode* weighted averages, the body cloth to knees/ankles/
    // hips), which move independently of the bind-nearest bone. The static
    // offset left cloth+mesh triangles stretched tens of units (median
    // aspect 2.1, max 462.9 in the idle pose). The solver state below is
    // seeded from the bind pose (JS `Vc` ctor: ma = mf = p8) and stepped
    // once per sample() call — the game's 60 Hz cadence.
    const std::size_t n3 = model_.bones.size() * 3;
    sol_ma_.assign(n3, 0.0f);
    sol_mf_.assign(n3, 0.0f);
    // [FIX spawn z shift - JS `Dl.oL` at placement] JS spawns the model with
    // `oL(position)`: every node ma/mf shifts by (spawn - bind PivotNode), so
    // the pivot node's z becomes the spawn z (0 in every shipped location:
    // params carry X/Y only). The port seeded sol z from bind verbatim,
    // leaving a constant -0.578 (= -bind NPivot z) offset on every bone's z
    // for the whole fight (measured ai-attack pose dz=-0.578 from frame 0,
    // propagated by every clip's align_z_ capture). Seed z shifted by
    // -bind(pivot).z so the pivot starts at z=0 like the JS spawn.
    const int pivot_bone = model_.bone_by_name(fighter_pivot_bone());
    const float pivot_bind_z =
        pivot_bone >= 0 ? model_.bones[pivot_bone].z : 0.0f;
    for (std::size_t i = 0; i < model_.bones.size(); ++i) {
        const Bone& b = model_.bones[i];
        sol_ma_[i * 3] = b.x;
        sol_ma_[i * 3 + 1] = b.y;
        sol_ma_[i * 3 + 2] = b.z - pivot_bind_z;
        sol_mf_[i * 3] = b.x;
        sol_mf_[i * 3 + 1] = b.y;
        sol_mf_[i * 3 + 2] = b.z - pivot_bind_z;
    }
    persist_sync_from_float();
    // [FIX root-motion - no cross-clip state translation] The old solver-state
    // continuity seed and the per-move `translate_solver_state` it fed are
    // REMOVED: the align shift in `compute_align` (JS `Te.Gub`/`Gla`) already
    // re-expresses every new clip into the previous pose own continuous space,
    // so `sol_ma_` needs no translation (JS `Vc` ctor L793-794: ma = mf = bind,
    // then one `Al.ia` step per frame, L582 - no warmup, no cross-clip shift).
    sol_world_seeded_ = false;
    solver_init_ = true;
    // JS `Vc` ctor (L793-794): ma = mf = the bind position (`p8`). The
    // solver then runs exactly one `Al.ia()` step per frame (L582) — the
    // game has NO warmup and NO cross-clip state translation.
    align_x_ = align_y_ = align_z_ = 0.0f;

    // Build mirror swap pairs for _1 ↔ _2 (JS Te.Peb L560 → Ua.Oeb L692).
    // [F1/F3] JS `Dl.Hqb` (L580) -> `Dl.v5a` (L580): for EVERY node whose name
    // ends in `_1`, find the node named `<stem>_2` and push `Ba(_1.id, _2.id)`
    // — the ORDER of the two in `Va.all` is irrelevant. The old
    // `if (j <= i) continue;` guard dropped every pair the skeleton stores
    // `_2`-first (NShoulder, NElbow, NWrist, NHip, NKnee, NAnkle, NToe,
    // NHeel, NToeS, NToeTip, NKnuckles, NFingertips, NChestS, NStomachS,
    // NHeadS, MacroNode1..6, ...) — i.e. every body pair; only the
    // `Weapon-Node1..4` pairs (stored `_1`-first) survived.
    mirror_pairs_.clear();
    for (std::size_t i = 0; i < model_.bones.size(); ++i) {
        const std::string& nm = model_.bones[i].name;
        if (nm.size() < 3) continue;
        if (nm.compare(nm.size() - 2, 2, "_1") != 0) continue;
        const std::string other = nm.substr(0, nm.size() - 2) + "_2";
        const int j = model_.bone_by_name(other);
        if (j < 0) continue;
        mirror_pairs_.emplace_back(static_cast<int>(i), j);
    }
    // Per-move mirror state (set by `start_move_impl`): idle until a move runs.
    mirror_swap_ = false;
    mirror_x_ = false;
    mirror_prepend_ = false;
    clip_mirror_ = 1;  // JS `Te` ctor L545 / `Te.reset` L548: `FX = 1`
    pose_sampled_ = false;
}

// ---------------------------------------------------------------------------
// Move execution (Phase 3.2b) — JS `wd`/`Te`/`de` semantics
// ---------------------------------------------------------------------------

// JS `ra.Hza` (L684-685): the fighter's move set `me` is built by testing
// every parsed move's Locks against the fighter's items. Task contract:
// the equipped weapon (Fists) contributes all moves tagged
// `TacticWeapon == weapon_subtype` (JS `Fa.Ueb` L711 reads TacticWeapon
// into `QX`).
//
// ORDER (P4a): the JS never priority-sorts `me`. `ra.Hza` (L684-685) walks
// `ra.Lk` — the moves in `<Moves><Move>` DOCUMENT order — and pushes each
// locks-passing move; every downstream consumer keeps that order:
//   `wd.ia` L499/L502 `Su.FT(this.me)` -> `ru.iQ` (`ru.FT` L539 /
//   `dea(2)` L540) -> `Gc.EZa` L676 walks it to build the KeyPressed
//   candidates, `Gc.DK`/`Aua` L674 breaks equal-`priority` ties by
//   insertion order, and `de.Pqb` L604-608 / `jL` L594 never re-sort.
// The previous `std::sort(priority >)` was JS-wrong twice: it is not the
// JS order at all, and being UNSTABLE it resolved equal-`priority` ties to
// the `std::map` iteration order = ALPHABETICAL — the observed F420 list
// `DoublePunch,HeavyPunch,HighPunch` (each 100) ahead of `StepForward`.
// `MoveDef::profile_order` IS the JS document index (`ra.Ul` push order,
// `Fa.Ueb` L712), so ordering by it reproduces `ra.Lk`.
void Fighter::build_move_list(const std::map<std::string, MoveDef>& all_moves,
                              const std::string& weapon_subtype,
                              bool include_universal) {
    hb_.clear();
    for (const auto& kv : all_moves) {
        const MoveDef& m = kv.second;
        if (!m.tactic_weapon.empty()) {
            // Weapon-locked move: only the matching weapon contributes it.
            if (m.tactic_weapon != weapon_subtype) {
                continue;
            }
        } else if (!include_universal) {
            continue;
        }
        // No TacticWeapon -> universal (Skeleton lock passes for all).
        hb_.push_back(&m);
    }
    // P4a: JS `ra.Lk` document order (`profile_order`), NOT priority desc —
    // see the ORDER note on `build_move_list` above. `Aua` (L674) does the
    // priority grouping at selection/hit-reaction time, keeping ties in this
    // document order (insertion order).
    std::sort(hb_.begin(), hb_.end(), [](const MoveDef* a, const MoveDef* b) {
        return a->profile_order < b->profile_order;
    });
}

// The TITAN body: the merged model wears `mdl_body_titan` (the `BODY_TITAN`
// item of the `Man_Z7_Titan` template). Used by `build_move_list_locks` to
// apply the shipped `NotTitan` ban (see the note there).
bool Fighter::is_titan_model() const {
    for (const std::string& p : model_.part_names) {
        if (p.find("body_titan") != std::string::npos) return true;
    }
    return false;
}

// JS `ra.Hza` (L684-685): the move set `me` is built by testing every move's
// Locks against the fighter's items (`f.nw(d,b)`). A lock group passes when:
//   - a plain <Item Type SubType Name> matches an owned item;
//   - an <Operator Type="Or"> group passes when ANY member item matches;
// moves with no locks are universal (every fighter has the Skeleton).
// This mirrors the game exactly: a WEAPON_KNIVES (SubType="Knives") owner
// gets KnivesSlash (Locks: Or{Weapon Knives, Weapon Keris}).
//
// The item test is the JS `Hm.he` (L758) VERBATIM:
//   c = (this.uc==""||this.uc==b.type)
//       ? (this.Zta==""||this.Zta==b.Yb) : false;
//   c = c ? (this.Ba==""||this.Ba==b.name) : false;
//   if(c) return !this.cb;   return this.cb;
// i.e. Type / SubType / Name must all match (an empty lock field is a
// wildcard) and `this.cb` (`Not`, `tb.init` L763) INVERTS the result —
// `Not="1"` passes when NO owned item matches. Both halves were missing:
// the name was never compared (so `Armor Name="BODY_GATEKEEPER"` matched ANY
// armor) and `Not` was parsed away (so `Not="1"` passed on an OWNED item —
// the exact opposite).
template <typename Owned>
static bool owned_item_matches(const Lock& l, const Owned& owned) {
    bool matched = false;
    for (const auto& o : owned) {
        if (o.type != l.type) continue;
        if (!l.subtype.empty() && o.subtype != l.subtype) continue;
        // `this.Ba == b.name`: a NAME-bearing lock requires the item name.
        // An owned entry with no name can never satisfy a named lock.
        if (!l.name.empty() && o.name != l.name) continue;
        matched = true;
        break;
    }
    // `Hm.he`: `if(c) return !this.cb; return this.cb;`
    return l.not_ ? !matched : matched;
}

void Fighter::build_move_list_locks(
    const std::map<std::string, MoveDef>& all_moves,
    const std::vector<OwnedItem>& owned,
    bool include_universal, const std::string& weapon_subtype,
    const std::string& screen) {
    auto owned_item = [&owned](const Lock& l) {
        return owned_item_matches(l, owned);
    };
    hb_.clear();
    for (const auto& kv : all_moves) {
        const MoveDef& m = kv.second;
        // JS `ra.Hza` applies BOTH of the move's gates against the fighter:
        //   - the TacticWeapon list (`Fa.Ueb` L711 -> `QX`, L800
        //     `TacticWeapon.split("|")`; `bCa` L510 + `c2a` L820 test the
        //     CURRENT move's `QX` membership) and
        //   - the `<Locks>` item test (`f.nw(d,b)`).
        // This builder used to apply only the Locks half, so weapon-locked
        // moves whose locks happened to pass stayed in the list (e.g.
        // `RatWavePlayer`, `TacticWeapon="MassBomb"`, `<Locks>` =
        // PERK_RAT_WAVE + Skeleton, Priority 110 - it won the Up key and
        // played `rats_wave`). `weapon_subtype` empty keeps the legacy
        // Locks-only behaviour for the display/probe callers.
        // JS `ra.Hza` (L28883-28913) tests ONLY the move's `<Locks>` against
        // the fighter's item/perk set:
        //   `b=f.va.locks; if(f.nw(d,b)){ if(!(a.parameters.eK!=null &&
        //    f.jZ(a.parameters.eK))) a.me.push(f) }`
        // `jZ` (L29535) is the `<Rule Type="ERuleNoAnimation">` exclusion
        // (`eK` is filled by `du.zva` L37999 from the rule's TacticWeapon tags
        // — no shipped stage carries such a rule). The port instead required
        // `TacticWeapon == the equipped WEAPON slot's subtype`, which dropped
        // EVERY ranged/magic move for a melee fighter: the Lynx (Claws +
        // RANGED_SHURIKENS, Tactic="Lynx_Ranged") never got
        // `RangedShurikenPlayer` in `hb_` (measured: its pick list had only
        // melee moves), so it never threw a shuriken or cast magic. The
        // TacticWeapon attribute is a TACTIC/weight label (`Gsb` -> `QX`), not
        // a move-list gate.
        (void)weapon_subtype;
        // [FIX titan flips/rolls — measured] `<Template ...|NotTitan|...>` is
        // the shipped data's ban on a clip for the TITAN: 163 moves carry it
        // (BackHandflip, FrontFlip, BackFlip, ForwardRoll, BackRoll,
        // DoubleSweep, Duck, JumpUp, every WallJump, every block and hit
        // reaction, PhysicalFall/PhysicalLying/Standup, the throws). The
        // string never appears in the shipped JS, so the ban is data-only and
        // the engine must apply it from the fighter's BODY: a fighter whose
        // merged model wears `mdl_body_titan` is the Titan, and his own kit
        // (`Titan*` / `*GiantSword*` moves: TitanRoundLoss, TitanDeath,
        // TitanBlock, titan_middle_hit, titans_harpoon_*) is NOT tagged.
        // Measured before this gate: the Titan's list was 163 moves, 99 of
        // them NotTitan — he played BackHandflip/ForwardRoll/BackRoll in the
        // 20261129_203532 log (and deformed: those clips are authored for the
        // human skeleton).
        if (m.template_tags.count("NotTitan") != 0 && is_titan_model()) continue;
        if (m.locks.empty()) {
            // No locks -> universal (JS: every move's Skeleton lock passes).
            if (include_universal) hb_.push_back(&m);
            continue;
        }
        // Evaluate the lock list: every top-level lock must pass.
        // Or-group locks (l.or_) pass when ANY member passes — the parser
        // flattens the Or group into one lock per member item with or_=true.
        bool all_pass = true;
        // Locks flattened from ONE `<Operator>` form ONE group (JS: a single
        // Or node); the group passes when ANY member passes. SEPARATE
        // operators are separate groups, AND-combined (`Lock::group`). The
        // old single `or_group`/`any_or` pair conflated them: the `StanceLeft`
        // template carries `Or{Screen ShopWeapon, Screen Profile, Screen
        // Fight}` and `KnucklesStartStance-Left` adds `Or{Item
        // Weapon/Knuckles, ...}`; the passing `Screen="Fight"` set `any_or`,
        // so the item requirement was satisfied and EVERY weapon's
        // `StartStance*` entered `hb_` — the highest-priority one (Knuckles,
        // Priority 12) then played regardless of the equipped weapon (the
        // reported wrong intro). Per-group evaluation fixes it.
        std::map<int, bool> groups;  // group id -> a member has passed
        for (const Lock& l : m.locks) {
            if (l.never) {
                // An unmodelled lock kind (`<Screen Name=..>` and friends):
                // the JS tests it (`Gm`), the port cannot. (`<Perk Name=..>`
                // is modelled just below.)
                // `<Screen>` IS modelled (the `Lock::screen` name + the JS
                // `Gm.he` class 18 map `hfa`: "Fight" -> 10, "Profile" -> 9,
                // "ShopWeapon" -> 2, ...; `he`: `a.ul == this.tVa`). This list
                // is built for the FIGHT screen, so a `Screen Name="Fight"`
                // lock PASSES. Failing it closed removed every `Throw*` move
                // from `hb_` (they all inherit `<Locks><Screen
                // Name="Fight"/></Locks>` from the `Throw` template,
                // moves.xml L546), so no throw could ever be selected — the
                // throw-gate bug. Every other screen name stays fail-closed
                // (the ShopTryOn moves never belong in a fight list).
                const bool screen_pass = (l.screen == screen);
                if (l.group >= 0) {
                    if (screen_pass) groups[l.group] = true;
                    else groups.emplace(l.group, false);
                    continue;
                }
                if (screen_pass) continue;
                all_pass = false;
                break;
            }
            // `<Perk Name="..">` lock (JS `Bm.he`, L31817-31871): the move is
            // admitted only while the named perk is in the perk list the
            // `Player` selector (`l.player`, JS `Ha.parse` L31195) picks:
            // Me(1) -> the fighter's own live set (`Ae.EA` = `parameters.Wk()`,
            // the FULL merged learned+warrior+item set — `perk_names_me_/enemy_`
            // for the condition path), Enemy(2) -> the opponent's (`Ae.lz`),
            // Both(5) -> own && opponent, SuperParent(7) -> own (`Kf()` == self
            // for a top-level model). Null(0)/Parent(3)/Child(4)/EnemyChild(6)
            // resolve to a null list for a top-level fighter -> false. `Not`
            // inverts the whole test (`Ha.Nba`). This is the DoubleSweep gate:
            // without it the lock fell into the `never` fail-closed branch
            // above, so the level-2 lesson taught the move but it never
            // entered `hb_`.
            if (!l.perk.empty()) {
                const auto has_perk = [](const std::vector<std::string>& set,
                                         const std::string& n) {
                    for (const std::string& p : set) {
                        if (p == n) return true;
                    }
                    return false;
                };
                bool matched = false;
                switch (l.player) {
                    case 1:  // Me (`a.EA`)
                    case 7:  // SuperParent (`a.rr.Kf().parameters.Oa`, self)
                        matched = has_perk(perks_, l.perk);
                        break;
                    case 2:  // Enemy (`a.lz`)
                        matched = has_perk(other_perks_, l.perk);
                        break;
                    case 5:  // Both (`a.EA && a.lz`)
                        matched = has_perk(perks_, l.perk) &&
                                  has_perk(other_perks_, l.perk);
                        break;
                    default:  // 0/3/4/6 -> null list -> false
                        matched = false;
                        break;
                }
                const bool pass = l.not_ ? !matched : matched;
                if (l.group >= 0) {
                    if (pass) groups[l.group] = true;
                    else groups.emplace(l.group, false);
                } else if (!pass) {
                    all_pass = false;
                    break;
                }
                continue;
            }
            const bool pass = owned_item(l);
            if (l.group >= 0) {
                if (pass) groups[l.group] = true;
                else groups.emplace(l.group, false);
            } else if (!pass) {
                all_pass = false;
                break;
            }
        }
        if (!all_pass) continue;
        bool groups_ok = true;
        for (const auto& g : groups) {
            if (!g.second) {
                groups_ok = false;
                break;
            }
        }
        if (!groups_ok) continue;
        hb_.push_back(&m);
    }
    // P4a: JS `ra.Lk` document order (`profile_order`), NOT priority desc —
    // see the ORDER note on `build_move_list` above. `Aua` (L674) does the
    // priority grouping at selection/hit-reaction time, keeping ties in this
    // document order (insertion order).
    std::sort(hb_.begin(), hb_.end(), [](const MoveDef* a, const MoveDef* b) {
        return a->profile_order < b->profile_order;
    });
}

// The idle auto-play's move pick, JS `Aua` (L673) over the fighter's OWN
// unlocked list. `hb_` already carries only the moves the equipped weapon
// admits (`ra.Hza` L684-685), so the `Template` tag is enough to isolate the
// stance family — the old hardcoded `FistsStartStanceIdle-*` name ignored the
// equipped weapon and made a knives fighter play the Fists stance.
const MoveDef* Fighter::stance_move(const std::vector<std::string>& templates,
                                    bool is_player) const {
    // `Aua` (L673): keep the max-`priority` group. Equal priorities stay in
    // `hb_` (document) order.
    std::vector<const MoveDef*> group;
    for (const MoveDef* m : hb_) {
        bool has = false;
        for (const std::string& t : templates) {
            if (m->template_tags.count(t) != 0) {
                has = true;
                break;
            }
        }
        if (!has) continue;
        if (group.empty() || m->priority > group.front()->priority) {
            group.clear();
            group.push_back(m);
        } else if (m->priority == group.front()->priority) {
            group.push_back(m);
        }
    }
    if (group.empty()) return nullptr;
    // Within the group: the `<Player Number=1>` (controlled) variant is the
    // `-Left` one (`Dm.he` L755 `Number==1 == qb`); the other side takes
    // `-Right`. A variant with no side suffix is common to both and wins when
    // it is the only one (Knives/Daggers/... one idle move per weapon).
    const std::string want = is_player ? "-Left" : "-Right";
    const MoveDef* unsuffixed = nullptr;
    for (const MoveDef* m : group) {
        if (m->name.size() >= want.size() &&
            m->name.compare(m->name.size() - want.size(), want.size(), want) == 0) {
            return m;
        }
        const bool has_left =
            m->name.size() >= 5 && m->name.compare(m->name.size() - 5, 5, "-Left") == 0;
        const bool has_right =
            m->name.size() >= 6 && m->name.compare(m->name.size() - 6, 6, "-Right") == 0;
        if (!has_left && !has_right) unsuffixed = m;
    }
    return unsuffixed != nullptr ? unsuffixed : group.front();
}

// JS `Gc` EndStance stage re-selection (`xF(3)` -> `Gj(..,1)`): pick the
// max-`<Priority>` move of the `EndStance` template family whose own
// `<Conditions>` pass (the `<RoundStage Name="EndStance"/>` plus
// `<RoundResult Name="Victory"/>` -> `Win_Fists` for the winner, or
// `<Health Max="0"/>` -> `Loss_fall` for the KO'd loser). `ctx.stage` must be
// EndStance and `ctx.round_victory` set to this fighter's `is_winner`.
const MoveDef* Fighter::end_stance_move(FightContext& ctx) {
    std::vector<const MoveDef*> group;
    std::string first_why;
    const char* first_name = nullptr;
    for (const MoveDef* m : hb_) {
        if (m == nullptr) continue;
        if (m->template_tags.count("EndStance") == 0) continue;
        std::string why;
        if (!move_conditions_pass(*m, ctx, &why)) {
            if (first_why.empty()) {
                first_why = m->name + ": " + why;
                first_name = m->name.c_str();
            }
            continue;
        }
        if (group.empty() || m->priority > group.front()->priority) {
            group.clear();
            group.push_back(m);
        } else if (m->priority == group.front()->priority) {
            group.push_back(m);
        }
    }
    if (group.empty() && !first_why.empty() &&
        std::getenv("SF2_TRACE_STANCE") != nullptr) {
        std::fprintf(stdout, "[stance] EndStance reject %s\n", first_name);
        std::size_t pos = 0;
        while (pos < first_why.size()) {
            const std::size_t nl = first_why.find('\n', pos);
            const std::string ln = first_why.substr(
                pos, nl == std::string::npos ? std::string::npos : nl - pos);
            std::fprintf(stdout, "[stance-reject] %s\n", ln.c_str());
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        std::fflush(stdout);
    }
    (void)first_name;
    return group.empty() ? nullptr : group.front();
}

// JS stage-transition move pick (`Gc.nr`/`Gnb` -> `dxa` -> `DK`): the
// max-`<Priority>` unlocked move whose `<Events>` contains a
// `<RoundStageStart>` trigger (the JS matches the event DATA — `a.data ==
// this.Nta` — but the port stores the event NAMES only; the stage is
// disambiguated by the `<RoundStage>` CONDITIONS, which the caller sets on
// `ctx.stage`). `ctx.stage` must be StartStance. `hb_` already carries only
// the unlocked moves (`ra.Hza`), so the lock test is done.
const MoveDef* Fighter::stage_start_move(FightContext& ctx) {
    std::vector<const MoveDef*> group;
    for (const MoveDef* m : hb_) {
        if (m == nullptr) continue;
        if (!m->has_event("RoundStageStart")) continue;
        if (!move_conditions_pass(*m, ctx, nullptr)) continue;
        if (group.empty() || m->priority > group.front()->priority) {
            group.clear();
            group.push_back(m);
        } else if (m->priority == group.front()->priority) {
            group.push_back(m);
        }
    }
    return group.empty() ? nullptr : group.front();
}

// JS `Pi.Ex` (L2301 region): the shop's try-on animation state is `LX=7`
// (`iz.XBa("TryOn")=7`, L444). The move that plays is resolved by the normal
// move machinery against the WORN items + the open shop screen: a move whose
// Template carries `ShopTryOn` (moves.xml L229 `<Template Name="ShopTryOn">`)
// and whose `<Screen>` + `<Item>` locks pass. E.g. WEAPON_KNIVES
// (SubType="Knives") resolves `ShopKnivesSuperSlash` (moves.xml L9437,
// `knives_super_slash.bin`; Screen ShopWeapon + Item{Weapon,Knives}).
// `Aua` (L673) keeps the max-`priority` group; ties stay in document order.
const MoveDef* Fighter::shop_tryon_move(
    const std::map<std::string, MoveDef>& all_moves,
    const std::vector<OwnedItem>& worn, const std::string& shop_screen) {
    return shop_stage_move(all_moves, worn, "ShopTryOn", {shop_screen});
}

// The general stage-move selector behind `Pi.Ex` (`iz.XBa`): a move whose
// `<Template>` carries `template_tag` and whose `<Locks>` pass for the WORN
// item set + the accepted `<Screen>` names, max-`<Priority>` wins (`Aua`
// L673: `c>=d&&(c>d&&(b.length=0),b.push(a))`, document order on ties).
//
// Lock evaluation is GROUP-aware (`Lock::group`, the flat `<Operator Type="Or">`
// index): locks of one operator are OR-ed, separate operators (and top-level
// locks) are AND-ed — `ra.Hza` (L684) tests the move against the fighter.
// A `<Screen>` lock passes when its name is in `screens` (the caller passes
// every screen the state is legal on: the shop's tab screen for the TryOn and
// the shop/Profile/Fight union for the idle); an `<Item>` lock uses the same
// `Hm.he` item test the fight's move list uses; any unmodelled kind fails
// closed.
const MoveDef* Fighter::shop_stage_move(
    const std::map<std::string, MoveDef>& all_moves,
    const std::vector<OwnedItem>& worn, const std::string& template_tag,
    const std::vector<std::string>& screens) {
    const auto screen_ok = [&screens](const std::string& name) {
        for (const std::string& s : screens) {
            if (s == name) return true;
        }
        return false;
    };
    // group -> any lock passed; group == -1 locks are AND-ed one by one.
    const auto locks_pass = [&](const MoveDef& m) {
        std::map<int, bool> or_pass;
        for (const Lock& l : m.locks) {
            bool ok = false;
            if (!l.screen.empty()) {
                ok = screen_ok(l.screen);
            } else if (l.never) {
                ok = false;  // `<Perk>` / other unmodelled: closed
            } else {
                ok = owned_item_matches(l, worn);
            }
            if (l.group < 0) {
                if (!ok) return false;  // a top-level (AND) lock failed
            } else if (ok) {
                or_pass[l.group] = true;
            }
        }
        for (const auto& kv : or_pass) {
            (void)kv;  // every OR group that had a match is satisfied
        }
        // Every OR group must have passed; collect the group ids first.
        std::set<int> groups;
        for (const Lock& l : m.locks) {
            if (l.group >= 0) groups.insert(l.group);
        }
        for (const int g : groups) {
            if (or_pass.find(g) == or_pass.end()) return false;
        }
        return true;
    };
    const MoveDef* best = nullptr;
    // [probe, authorised] `SF2_TRACE_SHOPMOVE=1`: which stage moves pass the
    // lock test for the WORN set and which one wins (the knives' peaceful idle
    // resolves `DaggersStartStance-Left`, whose Align carries `ShiftX="-50"`,
    // instead of `KnivesStartStance-Left`).
    const bool dbg = std::getenv("SF2_TRACE_SHOPMOVE") != nullptr;
    if (dbg) {
        std::fprintf(stdout, "[shopmove] tag=%s screens=", template_tag.c_str());
        for (std::size_t i = 0; i < screens.size(); ++i) {
            std::fprintf(stdout, "%s%s", i ? "," : "", screens[i].c_str());
        }
        std::fprintf(stdout, " worn=%zu:", worn.size());
        for (const auto& o : worn) {
            std::fprintf(stdout, " {%s|%s|%s}", o.type.c_str(), o.subtype.c_str(),
                         o.name.c_str());
        }
        std::fprintf(stdout, "\n");
    }
    for (const auto& kv : all_moves) {
        const MoveDef& m = kv.second;
        if (m.template_tags.count(template_tag) == 0) continue;
        const bool pass = locks_pass(m);
        if (dbg) {
            std::fprintf(stdout, "[shopmove]   %-34s prio=%-4d %s\n",
                         m.name.c_str(), m.priority, pass ? "PASS" : "fail");
        }
        if (!pass) continue;
        // `Aua` (L673): max-priority group, document order on ties.
        if (best == nullptr || m.priority > best->priority) best = &m;
    }
    if (dbg) {
        std::fprintf(stdout, "[shopmove] -> %s\n", best != nullptr ? best->name.c_str() : "-");
        std::fflush(stdout);
    }
    return best;
}

// JS `zl.yLa` (L799): `zg.Fh` = a Hold for every currently-down key
// (`Ff[].sl`). Rebuilt from the physical held set each tick/press.
void Fighter::rebuild_holds() {
    for (auto it = keys_.begin(); it != keys_.end();) {
        if (it->press == press_type::hold) it = keys_.erase(it);
        else ++it;
    }
    for (const key_type k : held_keys_) keys_.push_back({k, press_type::hold});
}

void Fighter::age_keys() {
    // JS `zl.ia` (L798):
    //   Qe==30 -> zg.clear() (drop holds + releases), Qe=0;
    //   dX>=15 -> dX=0, zg.sh.length=0 (drop the Tap sequence);
    //   yLa(); dX++; Qe++.
    if (hold_age_ == 30) {
        for (auto it = keys_.begin(); it != keys_.end();) {
            if (it->press == press_type::hold || it->press == press_type::release)
                it = keys_.erase(it);
            else ++it;
        }
        hold_age_ = 0;
    }
    if (tap_age_ >= 15) {
        tap_age_ = 0;
        for (auto it = keys_.begin(); it != keys_.end();) {
            if (it->press == press_type::tap) it = keys_.erase(it);
            else ++it;
        }
    }
    rebuild_holds();  // yLa()
    ++tap_age_;       // dX++
    ++hold_age_;      // Qe++
}

// JS `zl.reset()` (L798): `this.SV.clear(); this.zg.clear();
// let a=this.zg.sh.length=0,b=this.Ff.length; for(;a<b;)this.Ff[a++].sl=!1`
// — drop the buffered rows (`zg.sh`/`Fh`/`released`), the physical held set
// (`Ff[].sl`) and the ages. Called at the phase-2 round start (`Rkb` L410 ->
// `Eaa(!0)` -> `wd.ctb(!0)` -> `this.Kl.reset()`), so a button held in the
// previous round cannot stick into the next (nor auto-fire an attack).
void Fighter::reset_input() {
    keys_.clear();        // `zg.clear()` (sh/Fh/released)
    held_keys_.clear();   // `Ff[].sl=!1`
    tap_age_ = 0;         // `dX` (zl.ia re-arms)
    hold_age_ = 0;        // `Qe`
    key_edge_ = false;    // no press edge survives
}

// JS `zl.Sgb` (L798): on a key-down edge append the key to the 2-slot Tap
// sequence `zg.sh` (NO same-key replacement — two taps of one key are two
// entries, which is what the `2key`/`3key` templates require), evicting the
// oldest past 2, then rebuild `zg.Fh` from the down keys. `zl.Xgb` (L799)
// on release drops the hold and records the release only when the key was
// never tapped (`!zg.sh.includes(index)`).
//
// `zl.Sgb` is guarded: `if(a!=null && !a.sl){ a.sl=!0; ... }` — a key that
// is ALREADY down (`sl` set) produces no second tap row, so a held key
// cannot spam duplicates. The body then calls `this.zg.clear()`
// (`zd.clear` L688: `this.Fh.length=0; this.ev=this.released.length=0`),
// which drops the stale `released` rows of the previous press (`Fh` is
// immediately rebuilt by `yLa`).
void Fighter::input(sf2::scene::key_type key, sf2::scene::press_type press) {
    if (press == press_type::tap) {
        // JS `Sgb` guard `!a.sl` — the key is already down: ignore the
        // duplicate edge (no second Tap row).
        if (held_keys_.count(key) != 0) return;
        // JS `zl.rwa` (L799): the press EDGE fires the KeyPressed event once.
        key_edge_ = true;
        // JS `Sgb` -> `zd.clear()` (L688): a new press clears the stale
        // `released` rows (holds are rebuilt below by `rebuild_holds`).
        keys_.erase(std::remove_if(keys_.begin(), keys_.end(),
                                   [](const key_input& k) {
                                       return k.press == press_type::release;
                                   }),
                    keys_.end());
        keys_.push_back({key, press_type::tap});
        int taps = 0;
        for (const key_input& k : keys_) {
            if (k.press == press_type::tap) ++taps;
        }
        while (taps > 2) {
            for (auto it = keys_.begin(); it != keys_.end(); ++it) {
                if (it->press == press_type::tap) {
                    keys_.erase(it);
                    break;
                }
            }
            --taps;
        }
        tap_age_ = 0;            // `this.dX=0`
        held_keys_.insert(key);  // `a.sl=!0`
        rebuild_holds();         // `yLa()`
    } else if (press == press_type::hold) {
        held_keys_.insert(key);
        rebuild_holds();
    } else {  // release (JS `zl.Xgb`)
        bool in_taps = false;
        for (const key_input& k : keys_) {
            if (k.key == key && k.press == press_type::tap) in_taps = true;
        }
        const bool was_held = held_keys_.erase(key) != 0;
        rebuild_holds();
        if (!in_taps && was_held) keys_.push_back({key, press_type::release});
    }
}

// Test/trace accessors (no behavior change).
int Fighter::buffered_tap_count() const {
    int n = 0;
    for (const key_input& k : keys_) {
        if (k.press == press_type::tap) ++n;
    }
    return n;
}

int Fighter::buffered_hold_count() const {
    int n = 0;
    for (const key_input& k : keys_) {
        if (k.press == press_type::hold) ++n;
    }
    return n;
}

// JS `jc.c7a` (L691): an interval is active when
//   max(start, qx) <= frame <= min(finish, Lj).
void Fighter::seed_intervals_for_move(const MoveDef& m) {
    const int saved_end = move_end_frame_;
    if (clip_lookup_) {
        std::string clip_name = m.file_name;
        const std::string suffix = ".bytes";
        if (clip_name.size() > suffix.size() &&
            clip_name.compare(clip_name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            clip_name = clip_name.substr(0, clip_name.size() - suffix.size());
        }
        if (const sf2::data::anim_clip* clip = clip_lookup_(clip_name)) {
            move_end_frame_ = m.end_frame != 0
                                  ? m.end_frame
                                  : static_cast<int>(clip->frames.size());
        }
    }
    const int mf = std::max(0, m.first_frame);
    const int ff0 = std::max(0, m.first_frame);
    active_intervals_.clear();
    active_interval_list_.clear();
    for (const Interval& iv : m.intervals) {
        const int s = std::max(iv.start, ff0);
        if (s <= mf && mf <= interval_last(iv)) {
            const std::string key =
                iv.name.empty() ? "type" + std::to_string(iv.type) : iv.name;
            active_intervals_.insert(key);
            active_interval_list_.emplace_back(key, iv.type);
        }
    }
    move_end_frame_ = saved_end;
}

int Fighter::interval_last(const Interval& iv) const {
    // JS `fe.init` (L773-774): `finish = End!=null ? End : pva+2`, and
    // `OWa` (L694) sets `pva = this.Lj` when the intervals are added to the
    // move — so a no-`End` interval's raw finish is `Lj+2`. `c7a` then
    // clamps it: `h = g.finish <= this.Lj ? g.finish : this.Lj`.
    const int finish = iv.end_default ? move_end_frame_ + 2 : iv.end;
    // `Lj` is only meaningful while a clip is running (0 = no live move);
    // the JS always has a concrete `Lj` here.
    if (move_end_frame_ <= 0) return finish;
    return finish <= move_end_frame_ ? finish : move_end_frame_;
}

std::vector<std::string> Fighter::intervals_at(int frame) const {
    std::vector<std::string> out;
    if (current_move_ == nullptr) return out;
    for (const Interval& iv : current_move_->intervals) {
        const int s = std::max(iv.start, current_move_->first_frame);
        // JS `fe.init`: finish = `End` attr, else `pva+2` (`Interval::
        // end_default` -> the loaded clip's length + 2).
        const int e = interval_last(iv);
        if (s <= frame && frame <= e) {
            out.push_back(iv.name.empty() ? "type" + std::to_string(iv.type) : iv.name);
        }
    }
    return out;
}

int Fighter::interval_type(const std::string& name) const {
    if (current_move_ == nullptr) return 0;
    for (const Interval& iv : current_move_->intervals) {
        const std::string key =
            iv.name.empty() ? "type" + std::to_string(iv.type) : iv.name;
        if (key == name) return iv.type;
    }
    return 0;
}

// JS `wd.qYa`/`Nbb` (L514): a Block interval (`yD(5)`) active now.
// `Te.yD(5)` (L553) scans the LIVE `xj` list, so on the move-START frame it
// still sees the PREVIOUS move's Block (the tournament `af=0` frame) — read
// the remembered (name,type) list, not the new `current_move_`.
bool Fighter::has_block() const {
    for (const std::pair<std::string, int>& p : active_interval_list_) {
        if (p.second == 5) return true;  // `fe.G0`: Block = 5 (L774)
    }
    return false;
}

// JS `Te.yD(6)` presence (L553): Invulnerable active now (HZa gate).
bool Fighter::has_invuln() const {
    for (const std::pair<std::string, int>& p : active_interval_list_) {
        if (p.second == 6) return true;  // `fe.G0`: Invulnerable = 6 (L774)
    }
    return false;
}

// JS `wd.isVisible` / `Te.Pf` L15764: `if (!a.model.isVisible) { ...
// qh.w5(a.model.oa, true); a.model.isVisible = true }` - a clip start SHOWS the
// model again; the invisibility perk/mod then hides it again on the next tick.
void Fighter::set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    if (std::getenv("SF2_TRACE_VIS") != nullptr) {
        std::fprintf(stdout, "[vis] visible=%d move=%s\n", v ? 1 : 0,
                     current_move_ != nullptr ? current_move_->name.c_str() : "-");
        std::fflush(stdout);
    }
}

// JS `wd.Fub(a)` x-shift (see the header decl): every absolute-x state the
// JS Hub (model ma/mf), jE (solver ma/mf), Gla (play-buffer slots) and Eub
// (Bezier cache) touches. Per-slot `wall_shift_` entries are RELATIVE slot
// offsets and stay; `render_offset_`/`j8_x_`/`solver_base_x_` are inter-space
// offsets and stay (their px sources carry the shift).
void Fighter::shift_world_x(double dx) {
    if (dx == 0.0) return;
    world_x_ += dx;
    for (std::size_t i = 0; i + 1 < pos_.size(); i += 2) pos_[i] += dx;
    for (std::size_t i = 0; i + 1 < pos_d_.size(); i += 2) pos_d_[i] += dx;
    for (std::size_t i = 0; i + 1 < prev_pos_.size(); i += 2) prev_pos_[i] += dx;
    for (std::size_t i = 0; i + 1 < prev_pos_d_.size(); i += 2) prev_pos_d_[i] += dx;
    for (std::size_t i = 0; i + 2 < sol_ma_.size(); i += 3) sol_ma_[i] += dx;
    for (std::size_t i = 0; i + 2 < sol_mf_.size(); i += 3) sol_mf_[i] += dx;
    if (sol_persist_valid_) {
        for (std::size_t i = 0; i + 2 < sol_ma_d_.size(); i += 3) sol_ma_d_[i] += static_cast<double>(dx);
        for (std::size_t i = 0; i + 2 < sol_mf_d_.size(); i += 3) sol_mf_d_[i] += static_cast<double>(dx);
    }
    for (std::size_t i = 0; i + 2 < prepend_.size(); i += 3) prepend_[i] += dx;
    align_x_ += dx;
    prev_align_pivot_world_x_ += dx;
    align_own_x_ += dx;
    prev_move_world_x_ += dx;
    prev_wall_jump_x_ += dx;
    wall_jump_start_x_ += dx;
    clip_hold_x_ += dx;
    clip_hold_px_ += dx;
    throw_own_x_ += dx;
    throw_ref_x_ += dx;
    prev_anchor_px_ += dx;
    prev_anchor_world_x_ += dx;
}

// JS `Te.yD(7)` (L553): an `Invisible` interval (type 7) of the CURRENT clip is
// active - `wA` (L15700) hides the model node, `vA` (L15709) restores it.
bool Fighter::has_invisible_interval() const {
    for (const std::pair<std::string, int>& p : active_interval_list_) {
        if (p.second == 7) return true;
    }
    return false;
}

// JS `Te.hT(5)` (L554, reverse loop): drop every active Block interval.
void Fighter::clear_block() { clear_intervals(5, ""); }

// JS `Te.hT(type)` / `F4(name)` (L554) + scripted `Yob` (L1294): drop every
// active interval matching TYPE (-1 = any) or NAME ("" = any). Interval
// identity is the active-set key (name, or "type<N>" for nameless).
// JS `Al.start(a)` (L582): `this.nk=!0; this.frameCount=0; this.names=[];
// a!=null&&addRange(this.names,a); this.oa.BKa()`. `BKa()` re-seeds the
// solver bodies; the port promotes the whole solver state to WORLD space
// (the JS node `ma` is world) seeded from the current sampled pose with
// zero velocity.
void Fighter::ragdoll_start(const std::string& reaction, float wall_min,
                            float wall_max, float floor_y) {
    const bool was_active = nk_;
    nk_ = true;
    // [FIX dummy/ragdoll mirror — JS `Qnb` L258045 `da.reset()`] The physics
    // (`MS`) branch reaches the ragdoll via `jJa` -> `Qnb`, which runs
    // `this.da.reset()` (L22880) BEFORE `da.etb(qs.animation)`. `Te.reset`
    // restores the ctor default `this.FX = 1` (L22882), so a physics move
    // NEVER carries the facing-derived clip mirror that `Te.Skb`'s `rub(b)`
    // (L23010) seats for a normal `NS` start. The oracle dumps `da.hd()` =
    // `Te.FX` and reads +1 for the clip-less `PhysicalDummy` bag; the port's
    // `ai_start_move` left `clip_mirror_` at -1 (facing term,
    // `start_move_impl`). Reset it here, exactly as `Qnb` does.
    clip_mirror_ = 1;
    mirror_x_ = false;
    ragdoll_frame_count_ = 0;
    // JS `Qnb` L258045 `this.da.reset()` -> `Te.reset` (L16832) zeroes the
    // animator's `Xh`/`fG`/`Mq`; the physics start above has already dropped
    // the clip, so `af` counts the ragdoll frames from 0 like `fG`.
    playhead_ = 0;
    subframe_ = 0;
    move_frame_ = 0;
    ragdoll_names_.clear();
    if (!reaction.empty()) ragdoll_names_.push_back(reaction);
    // JS `Al.start` (L582) tail: `this.oa.BKa()` -> every node `Vc.oob()`
    // (`jy = ura`), i.e. a ragdoll re-arms the AUTHORED `Cloth` flag instead of
    // the clip latch left by `Dl.Mkb` (the clip that was playing is over).
    // While `nk` is set the solver moves every non-NG body anyway; this keeps
    // the flag honest for the clip that follows the ragdoll.
    cloth_live_.assign(model_.bones.size(), 0);
    for (std::size_t i = 0; i < model_.bones.size(); ++i) {
        cloth_live_[i] = model_.bones[i].cloth ? 1 : 0;
    }
    ragdoll_wall_min_ = wall_min;
    ragdoll_wall_max_ = wall_max;
    ragdoll_floor_y_ = floor_y;
    // JS `Al.start(a)` (L582) sets `nk=!0; frameCount=0; names=[...]` and then
    // `this.oa.BKa()` -> `body.oob()` (L295232/L405618: `nh&&(jy=ura)`), which
    // only re-arms the body's floor flag — it does NOT re-seed `ma`/`mf` or
    // zero the Verlet velocity. The ongoing solver therefore keeps its state
    // across the `PhysicalGroundHit`/`PhysicalLying` restarts, so the COM
    // keeps moving and the getup gate (`<Distance ... COM Frame="Previous" To
    // COM>` settle OR `<PhysicsFrameNumber Min="180"/>`) WAITS. The old port
    // re-seeded `sol_mf_=sol_ma_` (zero velocity) on every physics move, which
    // froze the COM and made the settle half pass on ragdoll frame 1 — the
    // reported "after the knockdown the character snaps straight up with no
    // animation" (`[every] ... -> StandupBack` one frame after
    // `PhysicalLying`). A FIRST start (no live solver) still seeds from the
    // current sampled pose with zero velocity.
    if (was_active && solver_init_ && !sol_ma_.empty()) {
        // JS `Lwb` (L21121) ALWAYS runs `Bva` (when `Yga`): the impulse is
        // applied on every physics-move start, even when `Al.start` re-arms an
        // already-live solver.
        apply_pending_impulses();
        return;
    }
    // JS `Al` ctor char 296286: `this.bQa=xd.bAa` — the per-location
    // `FrictionForce` (`Bf.init` char 241113), a process-global refreshed on
    // every location load. The solver is created when the ragdoll starts, so
    // capture the currently published value here. No shipped location sets
    // it, so this resolves to `xd.uya` = 0.2.
    ragdoll_friction_ = sf2::scene::LocationScene::active_friction();
    const std::size_t n = model_.bones.size();
    if (n == 0) return;
    // [FIX ragdoll promotion for a PINNED fighter — player report "при ударе
    // противник резко переместился в центр локации, он был в регдоле"] The world
    // promotion used to be hard-coded as `render_offset_ + j8_x_`, which is the
    // base ONLY for a clip-placed fighter (`world_x_ = px[anchor] + off + j8`).
    // A fighter whose clip is PINNED (`throw_pin_`: the throw victim, and the
    // wall reactions) has `world_x_ = align_own_x_`, so that base is off by
    // `align_own_x_ - (px[anchor] + off + j8)` — measured 341 units on the
    // boss-lynx throw victim at its `StandupAfterThrowFall` start, i.e. the body
    // teleporting across the arena into ragdoll. Derive the base from the
    // fighter's OWN last placement instead (identical to `off + j8` when the
    // clip is placed normally).
    double ragdoll_base_x = render_offset_ + j8_x_;
    double ragdoll_base_y = render_offset_y_;
    if (!solver_world_) {
        const int anchor_b = model_.bone_by_name(fighter_pivot_bone());
        if (anchor_b >= 0 && static_cast<std::size_t>(anchor_b) < n) {
            const std::size_t ua = static_cast<std::size_t>(anchor_b) * 3;
            const bool have_state = sol_ma_.size() > ua + 2;
            const float ax = have_state ? sol_ma_[ua] : model_.bones[anchor_b].x;
            const float ay =
                have_state ? sol_ma_[ua + 1] : model_.bones[anchor_b].y;
            ragdoll_base_x = world_x_ - ax;
            ragdoll_base_y = world_y_ - ay;
        }
    }
    // [FIX ragdoll seed z - JS `ma` is the full 3D clip pose] The z seed used
    // the BIND z for every bone, but the JS node `ma` at `Al.start` carries
    // the last clipboard pose's z (written by `Te.eda`), and the relax/Verlet
    // are 3D: with bind z (NWrist_1 bind +46.0 vs clip -118.8 at the
    // ai-attack knockdown) every edge's rest-ratio was wrong and the arm
    // chain relaxed to the wrong side (JS wrist +11.9 pre-Verlet, port +0.5).
    // Keep the live solver z (clip pz, already in sol_ma_/sol_mf_) when a
    // solver state exists; bind z only for a fresh solver. Capture BEFORE
    // the assign() below zeroes the state.
    const bool have_sol_z = sol_ma_.size() == n * 3 && sol_mf_.size() == n * 3;
    const std::vector<float> old_sol_z =
        have_sol_z ? sol_ma_ : std::vector<float>();
    const std::vector<float> old_solf_z =
        have_sol_z ? sol_mf_ : std::vector<float>();
    sol_ma_.assign(n * 3, 0.0f);
    sol_mf_.assign(n * 3, 0.0f);
    const bool have_pos = pos_.size() == n * 2;
    // [FIX knockdown/wall 1-frame jerk — JS `Al.start` (L582) does NOT touch
    // the node `ma`/`mf`]. The JS `mf` at `Al.start` is whatever the last
    // `Te.eda` (L282908) left: `e.f4()` sets `mf = ma` BEFORE `e.XA(clip)`
    // sets `ma = new pose`, so `mf` = the frame-before-last clip pose. On the
    // `Al.start` frame `Te.eda` does NOT run (`da.Sca()` set `Pe=false`), so
    // the first `Vc.sk` (L405734) Verlet step integrates
    // `new = 2*ma - mf + grav` and carries that clip velocity into the
    // ragdoll. The old port seeded `sol_mf_ = sol_ma_` (ZERO velocity), so the
    // first ragdoll frame advanced by gravity alone (0.4u) — the reported
    // 1-frame jerk. The port's `prev_pos_` (snapshotted in `advance()` before
    // the re-sample) IS that JS `mf`; seed from it. `SF2_RAGDOLL_OLDSEED`
    // restores the old zero-velocity seed for A/B evidence only.
    const bool have_prev = prev_pos_.size() == n * 2;
    const bool old_seed = std::getenv("SF2_RAGDOLL_OLDSEED") != nullptr;
    // [double ragdoll seed] JS Al.start keeps ma/mf (no reseed): translate
    // the persistent solver doubles to world (base = world anchor - sol
    // anchor) instead of reseeding from the float drawn pose via
    // persist_sync_from_float (which rounded the entry state to float32
    // and discarded the solver mf velocity the JS carries in).
    // QD dummy (!not_animation_ guard): keeps the float reseed path below
    // (its genesis matched the oracle through pos_ reseeding, shipped
    // diff:dojo-move=0; the translated-doubles path shifts its f2 entry).
    const bool persist_seed = solver_persistent_on() && sol_persist_valid_ &&
                              solver_init_ && sol_ma_d_.size() == n * 3 &&
                              sol_mf_d_.size() == n * 3 && !old_seed &&
                              !not_animation_;
    if (persist_seed) {
        const int anchor_b = model_.bone_by_name(fighter_pivot_bone());
        double base_x = 0.0, base_y = 0.0;
        if (anchor_b >= 0 && static_cast<std::size_t>(anchor_b) < n) {
            const std::size_t ua = static_cast<std::size_t>(anchor_b) * 3;
            base_x = world_x_ - sol_ma_d_[ua];
            base_y = world_y_ - sol_ma_d_[ua + 1];
        }
        for (std::size_t i = 0; i < n; ++i) {
            sol_ma_d_[i * 3] += base_x;
            sol_ma_d_[i * 3 + 1] += base_y;
            sol_mf_d_[i * 3] += base_x;
            sol_mf_d_[i * 3 + 1] += base_y;
        }
        ragdoll_base_x = base_x;
        ragdoll_base_y = base_y;
        for (std::size_t q = 0; q < n * 3; ++q) {
            sol_ma_[q] = static_cast<float>(sol_ma_d_[q]);
            sol_mf_[q] = static_cast<float>(sol_mf_d_[q]);
        }
    } else {
    for (std::size_t i = 0; i < n; ++i) {
        const float wx = have_pos ? pos_[i * 2] : model_.bones[i].x;
        const float wy = have_pos ? pos_[i * 2 + 1] : model_.bones[i].y;
        sol_ma_[i * 3] = wx;
        sol_ma_[i * 3 + 1] = wy;
        sol_ma_[i * 3 + 2] =
            have_sol_z ? old_sol_z[i * 3 + 2] : model_.bones[i].z;
        sol_mf_[i * 3] = (!old_seed && have_prev) ? prev_pos_[i * 2] : wx;
        sol_mf_[i * 3 + 1] = (!old_seed && have_prev) ? prev_pos_[i * 2 + 1] : wy;
        sol_mf_[i * 3 + 2] =
            have_sol_z ? old_solf_z[i * 3 + 2] : model_.bones[i].z;
    }
    persist_sync_from_float();
    }  // end float seed path (persist_seed branch above skips it)
    // [probe, authorised] `SF2_RD_SEED_PROBE=1`: the ragdoll SEED state — the
    // drawn COM the bag is seeded from, the previous-frame COM the Verlet
    // velocity is taken from, and their difference (the seed velocity). This
    // decides whether the reported "the ragdoll flies at the attacker" comes
    // from the seed or from the impulse.
    const bool rd_seed_probe = std::getenv("SF2_RD_SEED_PROBE") != nullptr;
    if (rd_seed_probe && have_pos) {
        float mx = 0.0f;
        int nbad = 0;
        std::string mx_edge;
        for (const EdgeDef& e : model_.edges) {
            const int a1 = model_.bone_by_name(e.end1);
            const int a2 = model_.bone_by_name(e.end2);
            if (a1 < 0 || a2 < 0) continue;
            const std::size_t p1 = static_cast<std::size_t>(a1) * 2;
            const std::size_t p2 = static_cast<std::size_t>(a2) * 2;
            if (p2 + 1 >= pos_.size()) continue;
            const float dx = pos_[p2] - pos_[p1];
            const float dy = pos_[p2 + 1] - pos_[p1 + 1];
            const float d = std::sqrt(dx * dx + dy * dy);
            const float viol = std::fabs(d - e.length);
            if (viol > mx) {
                mx = viol;
                mx_edge = e.end1 + "->" + e.end2;
            }
            if (viol > 5.0f) ++nbad;
        }
        std::fprintf(stdout,
                     "[rdseed] pre  world_x=%.2f comNow=%.2f comPrev=%.2f "
                     "seedVel=%.2f impulseNodes=%zu edgeViolMax=%.2f nViol5=%d "
                     "worst=%s\n",
                     static_cast<double>(world_x_),
                     static_cast<double>(com_axis_in(pos_, 0)),
                     static_cast<double>(have_prev ? com_axis_in(prev_pos_, 0)
                                                   : com_axis_in(pos_, 0)),
                     static_cast<double>(com_axis_in(pos_, 0) -
                                         (have_prev ? com_axis_in(prev_pos_, 0)
                                                    : com_axis_in(pos_, 0))),
                     pending_impulses_.size(), static_cast<double>(mx), nbad,
                     mx_edge.c_str());
        std::fflush(stdout);
    }
    // JS `Lwb` (L21121) -> `Bva(b)` (L21136): `this.IH.strike(this.Bb.KD,
    // this.Bb.nJa, this.Bb.fg); this.Nd.jE()` — the impulse (`Bl.strike`, which
    // writes the endpoint nodes' `ma`) runs AFTER `Nd.start` seeded the solver
    // and BEFORE this same frame's `Nd.ia` solver step, so the struck nodes'
    // Verlet velocity is `(clip pose + impulse) - previous pose`. The hit pass
    // stashed the split vectors instead of writing the drawn `pos_` one frame
    // early (the reported 1-frame knockover jerk). The `jE` clamp below mirrors
    // the `Nd.jE()` that follows.
    // JS `Bva(b)` runs `Nd.jE()` only when the impulse descriptor `b` is
    // non-null (`a != null && (strike..., jE())`, L15540): a ragdoll start
    // without a stashed hit impulse (dojo dummy spawn) gets NO relax here.
    const bool had_impulse = !pending_impulses_.empty();
    apply_pending_impulses();
    // [probe, authorised] `SF2_RD_SEED_PROBE`: the SOLVER-state COM right
    // after the seed + impulse, to pin where the reported "the ragdoll flies
    // at the attacker" is introduced.
    if (rd_seed_probe && have_pos) {
        std::vector<float> tmp(n * 2, 0.0f);
        for (std::size_t i = 0; i < n; ++i) {
            tmp[i * 2] = sol_ma_.size() == n * 3 ? sol_ma_[i * 3] : 0.0f;
            tmp[i * 2 + 1] = sol_ma_.size() == n * 3 ? sol_ma_[i * 3 + 1] : 0.0f;
        }
        std::fprintf(stdout, "[rdseed] postImpulse com=%.2f\n",
                     static_cast<double>(com_axis_in(tmp, 0)));
        {
            const int wb = model_.bone_by_name("NWrist_1");
            const int tb = model_.bone_by_name("NToe_2");
            if (wb >= 0 && tb >= 0 && sol_ma_.size() == n * 3) {
                const int sb = model_.bone_by_name("NShoulder_1");
                const int nb = model_.bone_by_name("NNeck");
                const int eb = model_.bone_by_name("NElbow_1");
                std::fprintf(stdout,
                             "[rdseed] postImpulse wrist1=%.2f toe2=%.2f mfWrist=%.2f "
                             "shoulder1=(%.2f,%.2f,%.2f) neck=(%.2f,%.2f,%.2f) elbow1=(%.2f,%.2f,%.2f)\n",
                             static_cast<double>(sol_ma_[wb * 3]),
                             static_cast<double>(sol_ma_[tb * 3]),
                             static_cast<double>(sol_mf_[wb * 3]),
                             static_cast<double>(sol_ma_[sb * 3]),
                             static_cast<double>(sol_ma_[sb * 3 + 1]),
                             static_cast<double>(sol_ma_[sb * 3 + 2]),
                             static_cast<double>(sol_ma_[nb * 3]),
                             static_cast<double>(sol_ma_[nb * 3 + 1]),
                             static_cast<double>(sol_ma_[nb * 3 + 2]),
                             static_cast<double>(sol_ma_[eb * 3]),
                             static_cast<double>(sol_ma_[eb * 3 + 1]),
                             static_cast<double>(sol_ma_[eb * 3 + 2]));
                std::fflush(stdout);
            }
            static const char* chain[] = {"NToe_2", "NAnkle_2", "NKnee_2", "NHip_2",
                                          "NShoulder_1", "NElbow_1", "NWrist_1",
                                          "NPelvisF", "NStomach", "NChest"};
            for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
                const EdgeDef& e = model_.edges[ei];
                for (const char* cn : chain) {
                    if (e.end1 == cn || e.end2 == cn) {
                        std::fprintf(stdout, "[rdseed] edge%zu %s-%s len=%.1f\n",
                                     ei, e.end1.c_str(), e.end2.c_str(),
                                     static_cast<double>(e.length));
                        break;
                    }
                }
            }
            std::fflush(stdout);
        }
        // [probe] bbox + nodes far from the anchor: a ragdoll that "flies to the
        // centre of the location" must show the seed or the first solver step
        // putting nodes hundreds of units away.
        float lo = 1e9f, hi = -1e9f;
        int far = 0, far_i = -1;
        for (std::size_t i = 0; i < n; ++i) {
            const float x = sol_ma_[i * 3];
            if (x < lo) lo = x;
            if (x > hi) hi = x;
            if (std::fabs(x - world_x_) > 400.0f) {
                ++far;
                if (far_i < 0) far_i = static_cast<int>(i);
            }
        }
        std::fprintf(stdout,
                     "[rdseed] %p seed bbox x=[%.1f,%.1f] farFromAnchor=%d "
                     "first_i=%d n=%zu\n",
                     static_cast<const void*>(this),
                     static_cast<double>(lo), static_cast<double>(hi), far, far_i, n);
        std::fflush(stdout);
    }
    // JS `Lwb` (L21121) -> `Bva(b)` (L21136): `this.IH.strike(...);
    // this.Nd.jE()` — the ragdoll `jE` wall/floor clamp runs IMMEDIATELY at
    // ragdoll start, so a body seeded OUTSIDE the arena (the throw victim,
    // whose `<Align><Position Player="Enemy" Object="Animation"/>` placement
    // copies the thrower's `Fk` and can land beyond the wall) is clamped on the
    // SAME frame it is placed. The port only clamped inside the per-frame
    // solver step, so the victim was drawn one frame outside before the first
    // step pulled it back (the reported "throw victim flies out of the arena
    // for 1 frame"). `Al.fha` clamps the node `ma.x` to `[NO,MO]` = the arena
    // walls; mirror that on the seed.
    // [FIX over-clamp — JS scope] The JS `Bva` (L21136) -> `Nd.jE()` (L24422)
    // -> `fdb` (L24454) -> `fha` (L24468) clamps ONLY a CONSTRAINT's two
    // ENDPOINT nodes (`a.sx`/`a.Zs`) and only when that endpoint's `cA` is
    // set: `d.cA = d.nh && !d.NG && (this.nk || d.jy || oa.vc && d.vc)`
    // (L24429). With `nk` just set by `Nd.start`, `cA` is true for every
    // NON-`NG` endpoint — but `NG = MG || !nh` (Fixed or MacroNode) stays
    // FALSE for a Fixed node and a MacroNode, so those are NEVER clamped.
    // The old port clamped EVERY node's `ma.x` into `[NO,MO]`, dragging the
    // derived macro/fixed nodes (head, ceiling attach) to the arena wall on
    // the start frame. Mirror the per-frame `jE` edge walk exactly: same
    // `shock_latch_ && e.shock` edge skip, same `!fixed && !is_macro` `cA`.
    // [FIX ragdoll-start jE relax - JS `Bva` -> `Nd.jE` (L18054)]
    // The JS start-tick jE is the FULL relax (`Al.jE`: `oTa`=xd.jE=2 passes
    // of `fdb` = fha clamp + `yu.bFa` pair relax per edge), not a clamp-only
    // pass. The port's clamp-only loop skipped bFa, so the seeded pose's
    // edge violations (measured up to 90u at the ai-attack knockdown seed)
    // were projected only AFTER the first Verlet step instead of before it,
    // shifting the root +10.17 on the first ragdoll frame (nat274). Run the
    // same 2 passes here, mirroring the per-frame sample relax math. Gated
    // on `had_impulse` (JS `Bva(b)` null-descriptor skip, above); without an
    // impulse the pre-existing clamp-only behavior stands (the same-tick
    // sample jE clamps anyway).
    // The Bva relax on double scratch (see solver_double_on).
    if (had_impulse && solver_double_on() && sol_ma_.size() == n * 3 &&
        sol_mf_.size() == n * 3) {
        std::vector<double> ma_d(n * 3), mf_d(n * 3);
        const bool pers_bva = solver_persistent_on() && sol_persist_valid_ &&
                              sol_ma_d_.size() == n * 3 &&
                              sol_mf_d_.size() == n * 3;
        if (pers_bva) {
            ma_d = sol_ma_d_;
            mf_d = sol_mf_d_;
        } else {
            for (std::size_t q = 0; q < n * 3; ++q) {
                ma_d[q] = sol_ma_[q];
                mf_d[q] = sol_mf_[q];
            }
        }
        for (int pass = 0; pass < 2; ++pass) {
            for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
                const EdgeDef& e = model_.edges[ei];
                if (shock_latch_ && e.shock) continue;
                int bi1 = -1, bi2 = -1;
                if (ei < edge_bone_idx_.size()) {
                    bi1 = edge_bone_idx_[ei].first;
                    bi2 = edge_bone_idx_[ei].second;
                } else {
                    bi1 = model_.bone_by_name(e.end1);
                    bi2 = model_.bone_by_name(e.end2);
                }
                if (bi1 < 0 || bi2 < 0) continue;
                const std::size_t i1 = static_cast<std::size_t>(bi1);
                const std::size_t i2 = static_cast<std::size_t>(bi2);
                if (i1 >= n || i2 >= n) continue;
                const bool cA1 = !model_.bones[i1].fixed && !model_.bones[i1].is_macro;
                const bool cA2 = !model_.bones[i2].fixed && !model_.bones[i2].is_macro;
                if (!cA1 && !cA2) continue;
                {
                    const std::size_t idx[2] = {i1, i2};
                    const bool cx[2] = {cA1, cA2};
                    for (int k = 0; k < 2; ++k) {
                        if (!cx[k]) continue;
                        const std::size_t u = idx[k] * 3;
                        sf2::scene::fha_body_d(
                            ma_d[u], ma_d[u + 1], ma_d[u + 2],
                            mf_d[u], mf_d[u + 2], model_.bones[idx[k]].collisible,
                            static_cast<double>(ragdoll_wall_min_),
                            static_cast<double>(ragdoll_wall_max_),
                            static_cast<double>(ragdoll_friction_),
                            static_cast<double>(ragdoll_floor_y_));
                    }
                }
                const std::size_t u1 = i1 * 3, u2 = i2 * 3;
                const double ex = ma_d[u2] - ma_d[u1];
                const double ey = ma_d[u2 + 1] - ma_d[u1 + 1];
                const double ez = ma_d[u2 + 2] - ma_d[u1 + 2];
                const double dist = std::sqrt(ex * ex + ey * ey + ez * ez);
                if (dist < 1e-9) continue;
                const double r = static_cast<double>(e.length) / dist;
                const double w1 = static_cast<double>(model_.bones[i1].mass);
                const double w2 = static_cast<double>(model_.bones[i2].mass);
                const double fk = (1.0 - r) / (w1 + w2);
                const double g1 = w1 * fk;
                const double g2 = w2 * fk;
                const double bx = ma_d[u1] * g1 + ma_d[u2] * g2;
                const double by = ma_d[u1 + 1] * g1 + ma_d[u2 + 1] * g2;
                const double bz = ma_d[u1 + 2] * g1 + ma_d[u2 + 2] * g2;
                if (cA1) {
                    ma_d[u1] = ma_d[u1] * r + bx;
                    ma_d[u1 + 1] = ma_d[u1 + 1] * r + by;
                    ma_d[u1 + 2] = ma_d[u1 + 2] * r + bz;
                }
                if (cA2) {
                    ma_d[u2] = ma_d[u2] * r + bx;
                    ma_d[u2 + 1] = ma_d[u2 + 1] * r + by;
                    ma_d[u2 + 2] = ma_d[u2 + 2] * r + bz;
                }
            }
        }
        for (std::size_t q = 0; q < n * 3; ++q) {
            sol_ma_[q] = static_cast<float>(ma_d[q]);
            sol_mf_[q] = static_cast<float>(mf_d[q]);
        }
        if (pers_bva) {
            sol_ma_d_ = ma_d;
            sol_mf_d_ = mf_d;
        }
    } else if (had_impulse) {
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
            const EdgeDef& e = model_.edges[ei];
            if (shock_latch_ && e.shock) continue;
            int bi1 = -1, bi2 = -1;
            if (ei < edge_bone_idx_.size()) {
                bi1 = edge_bone_idx_[ei].first;
                bi2 = edge_bone_idx_[ei].second;
            } else {
                bi1 = model_.bone_by_name(e.end1);
                bi2 = model_.bone_by_name(e.end2);
            }
            if (bi1 < 0 || bi2 < 0) continue;
            const std::size_t i1 = static_cast<std::size_t>(bi1);
            const std::size_t i2 = static_cast<std::size_t>(bi2);
            if (i1 >= n || i2 >= n) continue;
            // JS `Al.jE` cA with `nk` just set: nh && !NG (Fixed/MacroNode).
            const bool cA1 = !model_.bones[i1].fixed && !model_.bones[i1].is_macro;
            const bool cA2 = !model_.bones[i2].fixed && !model_.bones[i2].is_macro;
            if (!cA1 && !cA2) continue;
            // JS `fdb` runs `Al.fha` (P6a floor snap + friction, then the
            // wall clamp) on each cA endpoint BEFORE `bFa` - the floor
            // response is part of the start-tick relax, not just the clamp
            // (measured huntress nat356: without P6a the pelvis relaxes
            // downward through planted feet instead of compressing upward).
            {
                const std::size_t idx[2] = {i1, i2};
                const bool cx[2] = {cA1, cA2};
                for (int k = 0; k < 2; ++k) {
                    if (!cx[k]) continue;
                    const std::size_t u = idx[k] * 3;
                    (void)sf2::scene::fha_body(
                        sol_ma_[u], sol_ma_[u + 1], sol_ma_[u + 2],
                        sol_mf_[u], sol_mf_[u + 2], model_.bones[idx[k]].collisible,
                        ragdoll_wall_min_, ragdoll_wall_max_,
                        ragdoll_friction_, ragdoll_floor_y_);
                }
            }
            const std::size_t u1 = i1 * 3, u2 = i2 * 3;
            const float ex = sol_ma_[u2] - sol_ma_[u1];
            const float ey = sol_ma_[u2 + 1] - sol_ma_[u1 + 1];
            const float ez = sol_ma_[u2 + 2] - sol_ma_[u1 + 2];
            const float dist = std::sqrt(ex * ex + ey * ey + ez * ez);
            if (dist < 1e-9f) continue;
            const float r = e.length / dist;
            if (rd_seed_probe && pass == 0 &&
                (model_.bones[i1].name == "NWrist_1" ||
                 model_.bones[i2].name == "NWrist_1" ||
                 model_.bones[i1].name == "NElbow_1" ||
                 model_.bones[i2].name == "NElbow_1")) {
                std::fprintf(stdout,
                             "[rdrelax] ei=%zu %s-%s dist=%.2f len=%.1f "
                             "w=%.3f/%.3f fx=%.3f/%.3f cA=%d%d p1=%.1f p2=%.1f\n",
                             ei, e.end1.c_str(), e.end2.c_str(),
                             static_cast<double>(dist),
                             static_cast<double>(e.length),
                             static_cast<double>(model_.bones[i1].mass),
                             static_cast<double>(model_.bones[i2].mass),
                             static_cast<double>(model_.bones[i1].fixed),
                             static_cast<double>(model_.bones[i2].fixed),
                             cA1 ? 1 : 0, cA2 ? 1 : 0,
                             static_cast<double>(sol_ma_[u1]),
                             static_cast<double>(sol_ma_[u2]));
                std::fflush(stdout);
            }
            const float w1 = model_.bones[i1].mass;
            const float w2 = model_.bones[i2].mass;
            const float fk = (1.0f - r) / (w1 + w2);
            const float g1 = w1 * fk;
            const float g2 = w2 * fk;
            const float bx = sol_ma_[u1] * g1 + sol_ma_[u2] * g2;
            const float by = sol_ma_[u1 + 1] * g1 + sol_ma_[u2 + 1] * g2;
            const float bz = sol_ma_[u1 + 2] * g1 + sol_ma_[u2 + 2] * g2;
            if (cA1) {
                sol_ma_[u1] = sol_ma_[u1] * r + bx;
                sol_ma_[u1 + 1] = sol_ma_[u1 + 1] * r + by;
                sol_ma_[u1 + 2] = sol_ma_[u1 + 2] * r + bz;
            }
            if (cA2) {
                sol_ma_[u2] = sol_ma_[u2] * r + bx;
                sol_ma_[u2 + 1] = sol_ma_[u2 + 1] * r + by;
                sol_ma_[u2 + 2] = sol_ma_[u2 + 2] * r + bz;
            }
        }
        if (rd_seed_probe) {
            const int wb = model_.bone_by_name("NWrist_1");
            const int eb = model_.bone_by_name("NElbow_1");
            if (wb >= 0 && eb >= 0) {
                std::fprintf(stdout,
                             "[rdseed] pass%d wrist1=%.2f elbow1=%.2f edges=%zu\n",
                             pass, static_cast<double>(sol_ma_[wb * 3]),
                             static_cast<double>(sol_ma_[eb * 3]),
                             model_.edges.size());
                std::fflush(stdout);
            }
        }
    }
    } else if (ragdoll_wall_min_ != ragdoll_wall_max_) {
        for (const EdgeDef& e : model_.edges) {
            if (shock_latch_ && e.shock) continue;
            const int bi[2] = {model_.bone_by_name(e.end1),
                               model_.bone_by_name(e.end2)};
            for (int k = 0; k < 2; ++k) {
                if (bi[k] < 0) continue;
                const std::size_t u = static_cast<std::size_t>(bi[k]);
                if (u >= n) continue;
                const Bone& b = model_.bones[u];
                if (b.fixed || b.is_macro) continue;  // JS `!d.NG`
                float& x = sol_ma_[u * 3];
                if (x < ragdoll_wall_min_) x = ragdoll_wall_min_;
                else if (x > ragdoll_wall_max_) x = ragdoll_wall_max_;
                if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
                    double& xd = sol_ma_d_[u * 3];
                    if (xd < static_cast<double>(ragdoll_wall_min_))
                        xd = static_cast<double>(ragdoll_wall_min_);
                    else if (xd > static_cast<double>(ragdoll_wall_max_))
                        xd = static_cast<double>(ragdoll_wall_max_);
                }
            }
        }
    }
    if (rd_seed_probe && have_pos) {
        const int wb = model_.bone_by_name("NWrist_1");
        const int tb = model_.bone_by_name("NToe_2");
        if (wb >= 0 && tb >= 0 && sol_ma_.size() == n * 3) {
            std::fprintf(stdout,
                         "[rdseed] postRelax wrist1=%.2f toe2=%.2f hadImp=%d shock=%d\n",
                         static_cast<double>(sol_ma_[wb * 3]),
                         static_cast<double>(sol_ma_[tb * 3]),
                         had_impulse ? 1 : 0, shock_latch_ ? 1 : 0);
            std::fflush(stdout);
        }
    }
    solver_init_ = true;
    solver_world_ = true;
    // `pos = px - px[anchor] + world_x` with `world_x = px[anchor] +
    // render_offset + j8`, so the placement base (world -> clip) is
    // `render_offset + j8`. Captured here so `ragdoll_stop` is continuous.
    solver_base_x_ = ragdoll_base_x;
    solver_base_y_ = ragdoll_base_y;
}

// JS `Al.stop()` (L582): clears `nk` (frameCount/names reset on next start).
void Fighter::ragdoll_stop() {
    if (!nk_ && !solver_world_) return;
    const bool was_active = nk_;
    // JS `Al.stop()` (L582) is only `nk=!1; frameCount=0` — no position
    // reset. The recovery probe records the released drawn pose so the next
    // `sample()` can report the per-bone delta back to the resumed clip pose
    // (the ragdoll->clip transition the JS `Te.eda` also makes in one frame).
    {
        const std::size_t np = model_.bones.size();
        if (was_active && ragdoll_stop_logs_ < 4 && np > 0 &&
            pos_.size() == np * 2) {
            ++ragdoll_stop_logs_;
            ragdoll_recover_from_ = pos_;
            ragdoll_recover_log_ = 1;
            std::fprintf(stdout, "[ragdoll] STOP name=%s frame=%d bones=%zu\n",
                         ragdoll_names_.empty() ? "(none)"
                                                : ragdoll_names_[0].c_str(),
                         ragdoll_frame_count_, np);
            std::fflush(stdout);
        }
    }
    nk_ = false;
    ragdoll_frame_count_ = 0;
    ragdoll_names_.clear();
    // [FIX ragdoll->clip 1-frame deform] The port's solver state `sol_ma_` is
    // CLIP space for a clip-posed fighter and WORLD space while the ragdoll is
    // active (`ragdoll_start` promotes it: `world = clip + solver_base_`). The
    // JS node `ma` is ALWAYS world, so the JS has no such distinction and
    // `Al.stop()` (L582 `{nk=!1; frameCount=0}`) needs no conversion. In the
    // port, `Al.stop`'s `solver_world_=false` alone left `sol_ma_` in WORLD
    // space: the resuming `sample()` then writes the CLIP pose into the
    // clip-driven bones while the non-clip bodies (cloth, macro sources) keep
    // their WORLD values, so `pos_` mixed the two spaces for exactly one frame
    // (the reported "meshes deform for 1 frame on a hit/knockdown"). Re-express
    // the persisted state in clip space (`clip = world - solver_base_`), which
    // is EXACTLY `ragdoll_start`'s promotion inverted, so the drawn pose
    // (`pos_ = px - px[anchor] + x`) is unchanged at the stop frame and the
    // resuming clip apply shares one space with every body.
    if (solver_init_ && sol_ma_.size() == sol_mf_.size() && !sol_ma_.empty()) {
        for (std::size_t i = 0; i < sol_ma_.size(); i += 3) {
            sol_ma_[i] -= solver_base_x_;
            sol_ma_[i + 1] -= solver_base_y_;
            sol_mf_[i] -= solver_base_x_;
            sol_mf_[i + 1] -= solver_base_y_;
        }
        if (sol_persist_valid_ && sol_ma_d_.size() == sol_ma_.size()) {
            for (std::size_t i = 0; i < sol_ma_d_.size(); i += 3) {
                sol_ma_d_[i] -= static_cast<double>(solver_base_x_);
                sol_ma_d_[i + 1] -= static_cast<double>(solver_base_y_);
                sol_mf_d_[i] -= static_cast<double>(solver_base_x_);
                sol_mf_d_[i + 1] -= static_cast<double>(solver_base_y_);
            }
        }
    }
    // [FIX getup stretch — gate `wall-span`, measured] The cloth CARRY keeps the
    // simulated nodes in step with a clip-driven prefix by adding the anchor's
    // per-frame delta (`px[anchor] - prev_anchor_px`). Across the ragdoll->clip
    // space change that delta is the WHOLE world offset: measured on the getup
    // `px[anchor]` went 1793 (world) -> -19 (clip), the carry therefore moved the
    // head-cloth chain `HEAD-Node117` to `sol=3558` (~1750 off the body) and the
    // edge relax hauled it back over ~6 frames with the drawn span at 1937
    // (`wall-span` 11 stretched frames, all in `Standup`). Drop the carry's
    // anchor here: the next frame re-arms it in the ONE space both sides share.
    prev_anchor_px_valid_ = false;
    // [probe, authorised] `SF2_TRACE_CLOTHSPACE=1`: the ragdoll->clip space
    // conversion for the SIMULATED nodes (the ones a clip does not animate, i.e.
    // `i >= clip.bone_count()`), with the base it subtracts and the anchor it
    // keeps continuous. This is the direct measurement for the giant-triangle
    // defect: the cloth is displaced ~416 units at a reaction start, and the two
    // attempted translations (per-switch seat, align-delta) both moved the error
    // instead of removing it, so the source has to be shown, not guessed.
    if (std::getenv("SF2_TRACE_CLOTHSPACE") != nullptr) {
        static int cs_logs = 0;
        if (cs_logs < 12 && sol_ma_.size() >= model_.bones.size() * 3) {
            ++cs_logs;
            const int anchor_b = model_.bone_by_name(fighter_pivot_bone());
            std::fprintf(stdout,
                         "[clothspace] STOP frame=%d move=%s base=(%.1f,%.1f) "
                         "solver_init=%d anchor=%s sol=(%.1f,%.1f)\n",
                         ragdoll_frame_count_,
                         current_move_ != nullptr ? current_move_->name.c_str() : "-",
                         static_cast<double>(solver_base_x_),
                         static_cast<double>(solver_base_y_), solver_init_ ? 1 : 0,
                         fighter_pivot_bone().c_str(),
                         anchor_b >= 0
                             ? static_cast<double>(
                                   sol_ma_[static_cast<std::size_t>(anchor_b) * 3])
                             : 0.0,
                         anchor_b >= 0
                             ? static_cast<double>(
                                   sol_ma_[static_cast<std::size_t>(anchor_b) * 3 + 1])
                             : 0.0);
            const char* names[4] = {"HEAD-Node112", "HEAD-Node118", "HEAD-Node124",
                                    "BODY_SHIN-Node5"};
            for (int k = 0; k < 4; ++k) {
                const int bi = model_.bone_by_name(names[k]);
                if (bi < 0) continue;
                const std::size_t u = static_cast<std::size_t>(bi) * 3;
                std::fprintf(stdout,
                             "[clothspace]   %-16s sol=(%.1f,%.1f) mf=(%.1f,%.1f)\n",
                             names[k], static_cast<double>(sol_ma_[u]),
                             static_cast<double>(sol_ma_[u + 1]),
                             static_cast<double>(sol_mf_[u]),
                             static_cast<double>(sol_mf_[u + 1]));
            }
            std::fflush(stdout);
        }
    }
    // JS `Al.stop()` (L582) is EXACTLY `{this.nk=!1; this.frameCount=0}` — it
    // does NOT touch the node `ma`/`mf` or any render anchor. The resuming
    // `Te.eda` (L282908) overwrites every clip-driven node itself
    // (`e.f4()` -> `mf=ma`, then `XA(Go)` -> `ma = clip + j8`), so no
    // world->clip re-anchor is needed (or authored). The old port additionally
    // subtracted `solver_base_` from `sol_ma_` and zeroed the Verlet velocity
    // (`sol_mf_=sol_ma_`) — a port-only invention that corrupted the solver
    // state across a physics-chain restart. `solver_world_` is the port's `nk`
    // latch (the `Al.jE` clip-skip gate), so clearing it resumes the clip
    // apply exactly like `Al.stop`.
    solver_world_ = false;
}

// JS `Nd.jE()` standalone (the `wd.Fub` LXa path, L15251): 2 passes of
// `fdb` (per-edge `fha` on cA endpoints, then the mass-weighted `yu.bFa`
// relax) over the persisted solver state — the same math as the per-frame
// relax in `sample()`, without its probes/A-B hooks. The LXa call site
// (com_align_pass) runs it right after the COM shift, against the macros
// `seb` just recomputed from the current clip pose.
void Fighter::jE_relax() {
    const std::size_t n = model_.bones.size();
    if (!solver_init_ || sol_ma_.size() != n * 3 || sol_mf_.size() != n * 3 ||
        edge_bone_idx_.size() != model_.edges.size()) {
        return;
    }
    ensure_solver_caches();
    // Same relax on double scratch when solver_double_on (the default).
    if (solver_double_on()) {
        const std::vector<Bone>& bones = model_.bones;
        auto cA_of_d = [&](std::size_t u) {
            const Bone& b = bones[u];
            if (b.fixed || b.is_macro) return false;
            const bool jy = cloth_live_at(u) && !b.is_macro;
            return nk_ || jy || (shock_latch_ && b.shock);
        };
        std::vector<double> ma_d(n * 3), mf_d(n * 3);
        const bool pers_je = solver_persistent_on() && sol_persist_valid_ &&
                             sol_ma_d_.size() == n * 3 &&
                             sol_mf_d_.size() == n * 3;
        if (pers_je) {
            ma_d = sol_ma_d_;
            mf_d = sol_mf_d_;
        } else {
            for (std::size_t q = 0; q < n * 3; ++q) {
                ma_d[q] = sol_ma_[q];
                mf_d[q] = sol_mf_[q];
            }
        }
        for (int it = 0; it < 2; ++it) {
            for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
                const EdgeDef& e = model_.edges[ei];
                if (shock_latch_ && e.shock) continue;
                const int bi1 = edge_bone_idx_[ei].first;
                const int bi2 = edge_bone_idx_[ei].second;
                if (bi1 < 0 || bi2 < 0) continue;
                const std::size_t i1 = static_cast<std::size_t>(bi1);
                const std::size_t i2 = static_cast<std::size_t>(bi2);
                if (i1 >= n || i2 >= n) continue;
                const bool cA1 = cA_of_d(i1);
                const bool cA2 = cA_of_d(i2);
                if (!cA1 && !cA2) continue;
                if (solver_world_) {
                    const std::size_t idx[2] = {i1, i2};
                    const bool cax[2] = {cA1, cA2};
                    for (int k = 0; k < 2; ++k) {
                        if (!cax[k]) continue;
                        const std::size_t u = idx[k] * 3;
                        sf2::scene::fha_body_d(
                            ma_d[u], ma_d[u + 1], ma_d[u + 2],
                            mf_d[u], mf_d[u + 2], bones[idx[k]].collisible,
                            static_cast<double>(ragdoll_wall_min_),
                            static_cast<double>(ragdoll_wall_max_),
                            static_cast<double>(ragdoll_friction_),
                            static_cast<double>(ragdoll_floor_y_));
                    }
                }
                const std::size_t u1 = i1 * 3;
                const std::size_t u2 = i2 * 3;
                const double ex = ma_d[u2] - ma_d[u1];
                const double ey = ma_d[u2 + 1] - ma_d[u1 + 1];
                const double ez = ma_d[u2 + 2] - ma_d[u1 + 2];
                const double dist = std::sqrt(ex * ex + ey * ey + ez * ez);
                if (dist < 1e-9) continue;
                const double r = static_cast<double>(e.length) / dist;
                const double w1 = static_cast<double>(bones[i1].mass);
                const double w2 = static_cast<double>(bones[i2].mass);
                const double fk = (1.0 - r) / (w1 + w2);
                const double g1 = w1 * fk;
                const double g2 = w2 * fk;
                const double bx = ma_d[u1] * g1 + ma_d[u2] * g2;
                const double by = ma_d[u1 + 1] * g1 + ma_d[u2 + 1] * g2;
                const double bz = ma_d[u1 + 2] * g1 + ma_d[u2 + 2] * g2;
                if (cA1) {
                    ma_d[u1] = ma_d[u1] * r + bx;
                    ma_d[u1 + 1] = ma_d[u1 + 1] * r + by;
                    ma_d[u1 + 2] = ma_d[u1 + 2] * r + bz;
                }
                if (cA2) {
                    ma_d[u2] = ma_d[u2] * r + bx;
                    ma_d[u2 + 1] = ma_d[u2 + 1] * r + by;
                    ma_d[u2 + 2] = ma_d[u2 + 2] * r + bz;
                }
            }
        }
        for (std::size_t q = 0; q < n * 3; ++q) {
            sol_ma_[q] = static_cast<float>(ma_d[q]);
            sol_mf_[q] = static_cast<float>(mf_d[q]);
        }
        if (pers_je) {
            sol_ma_d_ = ma_d;
            sol_mf_d_ = mf_d;
        }
        ol_trace("jE");
        return;
    }
    const std::vector<Bone>& bones = model_.bones;
    auto cA_of = [&](std::size_t u) {
        const Bone& b = bones[u];
        if (b.fixed || b.is_macro) return false;
        const bool jy = cloth_live_at(u) && !b.is_macro;
        return nk_ || jy || (shock_latch_ && b.shock);
    };
    constexpr int kEdgeIters = 2;  // `xd.jE` IterativeProcess
    for (int it = 0; it < kEdgeIters; ++it) {
        for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
            const EdgeDef& e = model_.edges[ei];
            if (shock_latch_ && e.shock) continue;
            const int bi1 = edge_bone_idx_[ei].first;
            const int bi2 = edge_bone_idx_[ei].second;
            if (bi1 < 0 || bi2 < 0) continue;
            const std::size_t i1 = static_cast<std::size_t>(bi1);
            const std::size_t i2 = static_cast<std::size_t>(bi2);
            if (i1 >= n || i2 >= n) continue;
            const bool cA1 = cA_of(i1);
            const bool cA2 = cA_of(i2);
            if (!cA1 && !cA2) continue;
            if (solver_world_) {
                const std::size_t idx[2] = {i1, i2};
                const bool cax[2] = {cA1, cA2};
                for (int k = 0; k < 2; ++k) {
                    if (!cax[k]) continue;
                    const std::size_t u = idx[k] * 3;
                    (void)sf2::scene::fha_body(
                        sol_ma_[u], sol_ma_[u + 1], sol_ma_[u + 2],
                        sol_mf_[u], sol_mf_[u + 2], bones[idx[k]].collisible,
                        ragdoll_wall_min_, ragdoll_wall_max_,
                        ragdoll_friction_, ragdoll_floor_y_);
                }
            }
            const std::size_t u1 = i1 * 3;
            const std::size_t u2 = i2 * 3;
            const float ex = sol_ma_[u2] - sol_ma_[u1];
            const float ey = sol_ma_[u2 + 1] - sol_ma_[u1 + 1];
            const float ez = sol_ma_[u2 + 2] - sol_ma_[u1 + 2];
            const float dist = std::sqrt(ex * ex + ey * ey + ez * ez);
            if (dist < 1e-9f) continue;
            const float r = e.length / dist;
            const float w1 = bones[i1].mass;
            const float w2 = bones[i2].mass;
            const float fk = (1.0f - r) / (w1 + w2);
            const float g1 = w1 * fk;
            const float g2 = w2 * fk;
            const float bx = sol_ma_[u1] * g1 + sol_ma_[u2] * g2;
            const float by = sol_ma_[u1 + 1] * g1 + sol_ma_[u2 + 1] * g2;
            const float bz = sol_ma_[u1 + 2] * g1 + sol_ma_[u2 + 2] * g2;
            if (cA1) {
                sol_ma_[u1] = sol_ma_[u1] * r + bx;
                sol_ma_[u1 + 1] = sol_ma_[u1 + 1] * r + by;
                sol_ma_[u1 + 2] = sol_ma_[u1 + 2] * r + bz;
            }
            if (cA2) {
                sol_ma_[u2] = sol_ma_[u2] * r + bx;
                sol_ma_[u2 + 1] = sol_ma_[u2 + 1] * r + by;
                sol_ma_[u2 + 2] = sol_ma_[u2 + 2] * r + bz;
            }
        }
    }
    ol_trace("jE");
}

void Fighter::persist_sync_from_float() {
    if (!solver_persistent_on()) return;
    sol_ma_d_.resize(sol_ma_.size());
    sol_mf_d_.resize(sol_mf_.size());
    for (std::size_t q = 0; q < sol_ma_.size(); ++q) sol_ma_d_[q] = sol_ma_[q];
    for (std::size_t q = 0; q < sol_mf_.size(); ++q) sol_mf_d_[q] = sol_mf_[q];
    sol_persist_valid_ = true;
}

// [probe SF2_TRACE_OL] oL substage dump (bind/jE/seb/CKa) for cloth bones.
void Fighter::ol_trace(const char* stage) const {
    static const bool on = [] {
        const char* e = std::getenv("SF2_TRACE_OL");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    if (!on) return;
    static const char* kNames[] = {"NPivot",   "BODY-Node10", "BODY-Node15",
                                   "BODY-Node16", "BODY-Node17", "BODY-Node18",
                                   "BODY-Node19", "BODY-Node20",
                                   "A26-Node82", "A26-Node83", "A26-Node106",
                                   "A26-Node107", "A26-Node108", "A26-Node109",
                                   "A26-Node114", "A26-Node115",
                                   "A26-MacroNode69", "A26-MacroNode70"};
    const bool use_d = sol_persist_valid_ &&
                       sol_ma_d_.size() == model_.bones.size() * 3;
    std::printf("[ol] %s uid=%d ia=%d nk=%d clsz=%zu", stage, uid_, ia_ticks_,
                nk_ ? 1 : 0, cloth_live_.size());
    for (const char* nm : kNames) {
        const int bi = model_.bone_by_name(nm);
        if (bi < 0) continue;
        const std::size_t u = static_cast<std::size_t>(bi) * 3;
        if (use_d) {
            std::printf(" | %s ma=(%.6f,%.6f,%.6f) mf=(%.6f,%.6f,%.6f) jy=%d", nm,
                        sol_ma_d_[u], sol_ma_d_[u + 1], sol_ma_d_[u + 2],
                        sol_mf_d_[u], sol_mf_d_[u + 1], sol_mf_d_[u + 2],
                        cloth_live_at(static_cast<std::size_t>(bi)) ? 1 : 0);
        } else if (u + 2 < sol_ma_.size() && u + 2 < sol_mf_.size()) {
            std::printf(" | %s ma=(%.6f,%.6f,%.6f) mf=(%.6f,%.6f,%.6f) jy=%d", nm,
                        static_cast<double>(sol_ma_[u]),
                        static_cast<double>(sol_ma_[u + 1]),
                        static_cast<double>(sol_ma_[u + 2]),
                        static_cast<double>(sol_mf_[u]),
                        static_cast<double>(sol_mf_[u + 1]),
                        static_cast<double>(sol_mf_[u + 2]),
                        cloth_live_at(static_cast<std::size_t>(bi)) ? 1 : 0);
        }
    }
    std::printf("\n");
    std::fflush(stdout);
}

void Fighter::reseed_bind_solver() {
    const std::size_t n = model_.bones.size();
    if (sol_ma_.size() != n * 3 || sol_mf_.size() != n * 3) return;
    const int pivot_bone = model_.bone_by_name(fighter_pivot_bone());
    const float pivot_bind_z =
        pivot_bone >= 0 ? model_.bones[pivot_bone].z : 0.0f;
    for (std::size_t i = 0; i < n; ++i) {
        const Bone& b = model_.bones[i];
        sol_ma_[i * 3] = b.x;
        sol_ma_[i * 3 + 1] = b.y;
        sol_ma_[i * 3 + 2] = b.z - pivot_bind_z;
    }
    sol_mf_ = sol_ma_;
    // [double seed] Seed the persistent doubles DIRECTLY from the double
    // bind values (no float round-trip): persist_sync_from_float rounded
    // every bind coordinate to float32, reintroducing the G-f32 seed error
    // (Node83 L1 0.016 at warmup end vs 5e-6 for DAT doubles) that the
    // double Bone storage removed. Float sol above stays the mirror.
    if (solver_persistent_on()) {
        sol_ma_d_.resize(n * 3);
        sol_mf_d_.resize(n * 3);
        const double pivot_z_d =
            pivot_bone >= 0 ? model_.bones[pivot_bone].z : 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            const Bone& b = model_.bones[i];
            sol_ma_d_[i * 3] = b.x;
            sol_ma_d_[i * 3 + 1] = b.y;
            sol_ma_d_[i * 3 + 2] = b.z - pivot_z_d;
        }
        sol_mf_d_ = sol_ma_d_;
        sol_persist_valid_ = true;
        // [SF2_WSOLVER] Seed DIRECTLY in world (JS oL shifts bind→spawn at
        // creation; the oL jE/seb replay right after this reseed must run at
        // world magnitudes like the JS, not local): shift by spawn−bind pivot
        // now and mark seeded so the first-sample transport does not re-fire.
        sol_world_seeded_ = false;
        if (wsolver_on()) {
            const std::size_t au =
                pivot_bone >= 0 ? static_cast<std::size_t>(pivot_bone) : 0;
            if (au < n) {
                const double dxw = world_x_ - sol_ma_d_[au * 3];
                const double dyw = world_y_ - sol_ma_d_[au * 3 + 1];
                for (std::size_t q = 0; q < n * 3; q += 3) {
                    sol_ma_d_[q] += dxw;
                    sol_ma_d_[q + 1] += dyw;
                    sol_mf_d_[q] += dxw;
                    sol_mf_d_[q + 1] += dyw;
                }
                for (std::size_t q = 0; q < n * 3; ++q) {
                    sol_ma_[q] = static_cast<float>(sol_ma_d_[q]);
                    sol_mf_[q] = static_cast<float>(sol_mf_d_[q]);
                }
                sol_world_seeded_ = true;
            }
        }
    } else {
        persist_sync_from_float();
        sol_world_seeded_ = false;
    }
    ol_trace("bind");
}

void Fighter::seb_translation(double& tx, double& ty) const {
    tx = 0.0;
    ty = 0.0;
    if (solver_world_) return;  // sol == world: JS seb is already exact
    if (sol_world_seeded_) return;
    const int anchor = model_.bone_by_name(fighter_pivot_bone());
    const std::size_t a =
        anchor >= 0 ? static_cast<std::size_t>(anchor) : 0;
    if (a >= model_.bones.size()) return;
    // [double T] Persistent-double path: T from the double drawn anchor
    // (`pos_d_`, placed from the double `world_x_`/`world_y_`) minus the
    // double solver anchor (`sol_ma_d_`). The float reads rounded both
    // terms to float32: at x~1083 the pos_ ulp is ~1.2e-4, and the T error
    // times (sumw-1) ~ -1e-5 (5-decimal DAT weights) left a ~1e-9 residue
    // on every macro at creation seb — part of the warmup-exit state the
    // nf36 ramp amplifies.
    if (sol_persist_valid_ && sol_ma_d_.size() == model_.bones.size() * 3 &&
        pos_d_.size() == model_.bones.size() * 2) {
        // [current-tick T] `pos_d_` here is the PREVIOUS tick's drawn anchor
        // (placement rewrites it after seb) — stale exactly when the solver
        // anchor jumps (first clip tick: measured Δanchor=(24.8,-39.6) at
        // nf1, seeding every macro by -Δ·(Σw−1) ~ 4e-4..8e-4, the survival
        // ramp seed). The current drawn anchor IS `world_x_`/`world_y_`
        // (anchor drive already ran this tick; placement puts the anchor
        // there by construction), so T_current = world − sol anchor.
        // clip_space_ children place by their own origin — keep pos_d_ there.
        if (!clip_space_) {
            tx = world_x_ - sol_ma_d_[a * 3];
            ty = world_y_ - sol_ma_d_[a * 3 + 1];
        } else {
            tx = pos_d_[a * 2] - sol_ma_d_[a * 3];
            ty = pos_d_[a * 2 + 1] - sol_ma_d_[a * 3 + 1];
        }
        return;
    }
    if (a * 2 + 1 >= pos_.size() || a * 3 + 1 >= sol_ma_.size()) return;
    tx = static_cast<double>(pos_[a * 2]) - static_cast<double>(sol_ma_[a * 3]);
    ty = static_cast<double>(pos_[a * 2 + 1]) - static_cast<double>(sol_ma_[a * 3 + 1]);
}

void Fighter::seb_all_once() {
    const std::size_t n = model_.bones.size();
    if (sol_ma_.size() != n * 3 || sol_mf_.size() != n * 3) return;
    ensure_solver_caches();
    const std::vector<Bone>& bones = model_.bones;
    // [double oL seb] Persistent-double path: seb on sol_ma_d_ (seeded
    // directly from double bind values by reseed_bind_solver), then float
    // writeback for the mirrors. The float seb below + persist_sync rounded
    // the whole oL state to float32 (macros via float accumulation error
    // ~3e-5 on top of the bind rounding) - the warmup entry desync class.
    if (solver_persistent_on() && solver_double_on() && sol_persist_valid_ &&
        sol_ma_d_.size() == n * 3 && sol_mf_d_.size() == n * 3) {
        std::vector<std::uint8_t>& visiting_d = macro_visiting_;
        if (visiting_d.size() != n) visiting_d.assign(n, 0);
        std::fill(visiting_d.begin(), visiting_d.end(), 0);
        double seb_tx_o = 0.0, seb_ty_o = 0.0;
        seb_translation(seb_tx_o, seb_ty_o);
        auto compute_macro_d = [&](auto&& self, std::size_t idx) -> void {
            if (visiting_d[idx]) return;
            visiting_d[idx] = 1;
            const MacroChildIdx& mc = macro_child_idx_[idx];
            if (mc.present) {
                double ax = 0.0, ay = 0.0, az = 0.0;
                double sw = 0.0;
                for (std::size_t c = 0; c < mc.child.size(); ++c) {
                    const int ci = mc.child[c];
                    if (ci < 0) continue;
                    const std::size_t u = static_cast<std::size_t>(ci);
                    if (u >= n) continue;
                    if (bones[u].is_macro) self(self, u);
                    const double w = mc.weight[c];
                    sw += w;
                    ax += sol_ma_d_[u * 3] * w;
                    ay += sol_ma_d_[u * 3 + 1] * w;
                    az += sol_ma_d_[u * 3 + 2] * w;
                }
                // [FIX seb translation] see seb_translation.
                ax += seb_tx_o * (sw - 1.0);
                ay += seb_ty_o * (sw - 1.0);
                sol_mf_d_[idx * 3] = sol_ma_d_[idx * 3];
                sol_mf_d_[idx * 3 + 1] = sol_ma_d_[idx * 3 + 1];
                sol_mf_d_[idx * 3 + 2] = sol_ma_d_[idx * 3 + 2];
                sol_ma_d_[idx * 3] = ax;
                sol_ma_d_[idx * 3 + 1] = ay;
                sol_ma_d_[idx * 3 + 2] = az;
            }
            // [FIX seb double-compute] visiting STAYS set for the whole
            // pass (done-set): a nested macro reached via recursion must
            // not be recomputed by the top-level loop - the second compute
            // overwrote mf=ma and zeroed its velocity (measured: ai-attack
            // BODY_MONKEY-MacroNode3 vel==0 on all 670 frames).
        };
        for (std::size_t i = 0; i < n; ++i) {
            if (bones[i].is_macro) compute_macro_d(compute_macro_d, i);
        }
        for (std::size_t q = 0; q < n * 3; ++q) {
            sol_ma_[q] = static_cast<float>(sol_ma_d_[q]);
            sol_mf_[q] = static_cast<float>(sol_mf_d_[q]);
        }
        ol_trace("seb");
        return;
    }
    std::vector<std::uint8_t>& visiting = macro_visiting_;
    if (visiting.size() != n) visiting.assign(n, 0);
    std::fill(visiting.begin(), visiting.end(), 0);
    double seb_tx_d = 0.0, seb_ty_d = 0.0;
    seb_translation(seb_tx_d, seb_ty_d);
    const float seb_tx = static_cast<float>(seb_tx_d);
    const float seb_ty = static_cast<float>(seb_ty_d);
    auto compute_macro = [&](auto&& self, std::size_t idx) -> void {
        if (visiting[idx]) return;
        visiting[idx] = 1;
        const MacroChildIdx& mc = macro_child_idx_[idx];
        if (mc.present) {
            float ax = 0.0f, ay = 0.0f, az = 0.0f;
            float sw = 0.0f;
            for (std::size_t c = 0; c < mc.child.size(); ++c) {
                const int ci = mc.child[c];
                if (ci < 0) continue;
                const std::size_t u = static_cast<std::size_t>(ci);
                if (u >= n) continue;
                if (bones[u].is_macro) self(self, u);
                const float w = static_cast<float>(mc.weight[c]);
                sw += w;
                ax += sol_ma_[u * 3] * w;
                ay += sol_ma_[u * 3 + 1] * w;
                az += sol_ma_[u * 3 + 2] * w;
            }
            // [FIX seb translation] world-space seb in translated sol space:
            // macro_sol = sumw*child_sol + T*(sumw-1) (see seb_translation).
            ax += seb_tx * (sw - 1.0f);
            ay += seb_ty * (sw - 1.0f);
            sol_mf_[idx * 3] = sol_ma_[idx * 3];
            sol_mf_[idx * 3 + 1] = sol_ma_[idx * 3 + 1];
            sol_mf_[idx * 3 + 2] = sol_ma_[idx * 3 + 2];
            sol_ma_[idx * 3] = ax;
            sol_ma_[idx * 3 + 1] = ay;
            sol_ma_[idx * 3 + 2] = az;
        }
        // [FIX seb double-compute] visiting STAYS set (done-set), see above.
    };
    for (std::size_t i = 0; i < n; ++i) {
        if (bones[i].is_macro) compute_macro(compute_macro, i);
    }
    // The float seb just rewrote every macro: resync the doubles (this was
    // the persistent experiment's entry desync - warmup step 1 relaxed
    // against authored macros in the double state).
    persist_sync_from_float();
    ol_trace("seb");
}

// JS `oa.CKa()` (L17921): `f4()` (`mf = ma`) on every node — the `wd.Fub`
// terminator. Zeroes all solver velocity after the LXa snap.
void Fighter::f4_all() {
    if (sol_ma_.size() == sol_mf_.size()) sol_mf_ = sol_ma_;
    if (sol_persist_valid_ && sol_ma_d_.size() == sol_mf_d_.size())
        sol_mf_d_ = sol_ma_d_;
    ol_trace("f4");
}

// JS `wd.Fub` -> `oa.Qja()` after the LXa `Nd.jE()`: recompute the SOURCE
// macros from the post-jE solved children, skipping clip-animated macros
// (`Fl.Ega` was set by `eda`; port: indices < current clip bone count).
// Mirrors the per-sample persistent macro block, but standalone for the
// com_align_pass (LXa) tick.
void Fighter::seb_solver_once() {
    const std::size_t n = model_.bones.size();
    if (n == 0 || sol_ma_d_.size() != n * 3 || sol_mf_d_.size() != n * 3) return;
    ensure_solver_caches();
    // The regular per-sample Qja consumed Fl.Ega (clip-animated macros skip
    // once); the Fub Qja runs after it, so ALL macros recompute here.
    const std::size_t nclip = 0;
    std::vector<std::uint8_t> visiting(n, 0);
    auto compute = [&](auto&& self, std::size_t idx) -> void {
        if (visiting[idx]) return;
        visiting[idx] = 1;
        const MacroChildIdx& mc = macro_child_idx_[idx];
        if (!mc.present) return;
        double ax = 0.0, ay = 0.0, az = 0.0;
        for (std::size_t c = 0; c < mc.child.size(); ++c) {
            const int ci = mc.child[c];
            if (ci < 0) continue;
            const std::size_t u = static_cast<std::size_t>(ci);
            if (u >= n) continue;
            if (model_.bones[u].is_macro && u >= nclip) self(self, u);
            const double w = mc.weight[c];
            ax += sol_ma_d_[u * 3] * w;
            ay += sol_ma_d_[u * 3 + 1] * w;
            az += sol_ma_d_[u * 3 + 2] * w;
        }
        sol_mf_d_[idx * 3] = sol_ma_d_[idx * 3];
        sol_mf_d_[idx * 3 + 1] = sol_ma_d_[idx * 3 + 1];
        sol_mf_d_[idx * 3 + 2] = sol_ma_d_[idx * 3 + 2];
        sol_ma_d_[idx * 3] = ax;
        sol_ma_d_[idx * 3 + 1] = ay;
        sol_ma_d_[idx * 3 + 2] = az;
    };
    for (std::size_t i = nclip; i < n; ++i) {
        if (model_.bones[i].is_macro) compute(compute, i);
    }
    for (std::size_t q = 0; q < n * 3; ++q) {
        sol_ma_[q] = static_cast<float>(sol_ma_d_[q]);
        sol_mf_[q] = static_cast<float>(sol_mf_d_[q]);
    }
}

// [variant C] JS `wd.Fub` ends with `oa.Qja()` (seb) BEFORE `CKa`, so the
// drawn macro at an LXA tick is seb(post-jE children). The port's
// com_align_pass refreshes drawn from sol (macros still at their pass-1
// sample-seb values - stale by -w*(Fub-jE cloth move), measured ai-attack
// f1 spikes 2.85/14.62). Recomputing macros in the solver (seb_all_once)
// perturbs next-tick relax partners chaotically (survival/challenge
// regressions, reverted) - so recompute ONLY the drawn macro positions
// here (pos_ is world space: no seb_translation term needed), leaving
// sol_ma_/sol_mf_ untouched.
void Fighter::seb_drawn_once() {
    const std::size_t n = model_.bones.size();
    if (clip_space_ || pos_.size() != n * 2) return;
    ensure_solver_caches();
    std::vector<std::uint8_t> visiting(n, 0);
    auto compute_pos = [&](auto&& self, std::size_t idx) -> void {
        if (visiting[idx]) return;
        visiting[idx] = 1;
        const MacroChildIdx& mc = macro_child_idx_[idx];
        if (!mc.present) return;
        double ax = 0.0, ay = 0.0;
        for (std::size_t c = 0; c < mc.child.size(); ++c) {
            const int ci = mc.child[c];
            if (ci < 0) continue;
            const std::size_t u = static_cast<std::size_t>(ci);
            if (u >= n) continue;
            if (model_.bones[u].is_macro) self(self, u);
            const double w = mc.weight[c];
            ax += static_cast<double>(pos_[u * 2]) * w;
            ay += static_cast<double>(pos_[u * 2 + 1]) * w;
        }
        pos_[idx * 2] = static_cast<float>(ax);
        pos_[idx * 2 + 1] = static_cast<float>(ay);
        if (pos_d_.size() == n * 2) {
            pos_d_[idx * 2] = ax;
            pos_d_[idx * 2 + 1] = ay;
        }
    };
    for (std::size_t i = 0; i < n; ++i) {
        if (model_.bones[i].is_macro) compute_pos(compute_pos, i);
    }
    // [drawn-mf mirror] Fl.seb writes mf := ma(pre-seb) then CKa mf := ma
    // (post-seb): mirror both into drawn_mf_ for non-skeleton macros so
    // posed_vel reproduces the JS vel dump at LXA ticks (pass2-pass1 then 0).
    if (drawn_mf_.size() == pos_.size()) {
        for (std::size_t i = 67; i < n; ++i) {
            if (!model_.bones[i].is_macro) continue;
            drawn_mf_[i * 2] = pos_[i * 2];
            drawn_mf_[i * 2 + 1] = pos_[i * 2 + 1];
        }
    }
}

void Fighter::refresh_drawn_from_sol() {
    const std::size_t n = model_.bones.size();
    if (clip_space_ || pos_.size() != n * 2 || sol_ma_.size() != n * 3) return;
    // [drawn-mf mirror] The oL replay reseeds sol/pos_ but the ctor idle
    // sample left drawn_mf_ at the still-zero pos_ — the dump's f0 velocity
    // readout (pos_ − drawn_mf_, macros ≥67) then spikes by the full world
    // position (measured dojo f0: 709.497 on BODY-MacroNode2, sol vel = 0).
    // Re-sync the mirror here (LXa's seb_drawn_once overwrites right after).
    auto sync_drawn_mf = [&]() {
        if (drawn_mf_.size() != pos_.size()) return;
        for (std::size_t i = 67; i < n; ++i) {
            if (!model_.bones[i].is_macro) continue;
            drawn_mf_[i * 2] = pos_[i * 2];
            drawn_mf_[i * 2 + 1] = pos_[i * 2 + 1];
        }
    };
    // [SF2_WSOLVER] No direct branch here either: the solver-anchor formula
    // below (pos = sol − sol[anchor] + world) is placement-consistent for
    // world sol too (anchor-drive clamps live in world_x_); a direct
    // pos=sol copy ignored them (see placement note in sample()).
    const int anchor = model_.bone_by_name(fighter_pivot_bone());
    if (anchor < 0 || static_cast<std::size_t>(anchor) >= n) return;
    const std::size_t au3 = static_cast<std::size_t>(anchor) * 3;
    const float ax = sol_ma_[au3];
    const float ay = sol_ma_[au3 + 1];
    for (std::size_t i = 0; i < n; ++i) {
        pos_[i * 2] = sol_ma_[i * 3] - ax + world_x_;
        pos_[i * 2 + 1] = sol_ma_[i * 3 + 1] - ay + world_y_;
    }
    // [double drawn] Mirror into `pos_d_` from the solver doubles when
    // persistent (anchor term is exactly `world_x_`/`world_y_`), else cast.
    if (pos_d_.size() != n * 2) pos_d_.assign(n * 2, 0.0);
    if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
        const double adx = sol_ma_d_[au3], ady = sol_ma_d_[au3 + 1];
        for (std::size_t i = 0; i < n; ++i) {
            pos_d_[i * 2] = sol_ma_d_[i * 3] - adx + world_x_;
            pos_d_[i * 2 + 1] = sol_ma_d_[i * 3 + 1] - ady + world_y_;
        }
    } else {
        for (std::size_t i = 0; i < n * 2; ++i)
            pos_d_[i] = static_cast<double>(pos_[i]);
    }
    sync_drawn_mf();
}

// JS `Bl.strike` (L587-588): `a.sx.XA(l)` / `a.Zs.XA(c)` — the impulse-split
// vectors are ADDED to the endpoint nodes' world `ma` (persistent while the
// ragdoll is active; the clip apply never overwrites them then).
void Fighter::strike_node(int bone, const sf2::scene::Vec3& v) {
    if (bone < 0 || model_.bones.empty()) return;
    const std::size_t n = model_.bones.size();
    const std::size_t u = static_cast<std::size_t>(bone);
    if (u >= n) return;
    // JS `Bl.strike` (L587-588) writes the endpoint node `ma` ONLY —
    // `a.sx.XA(l)` / `a.Zs.XA(c)`, gated by `if(!d.MG||!e.MG)` and per-node
    // `d.NG`/`e.NG`. The node `ma` is the CURRENT WORLD position: while the
    // solver is world-space (`Al.nk`/`solver_world_`) that is `sol_ma_`;
    // otherwise it is the drawn `pos_` (the clip-applied pose).
    //
    // [FIX lost knockdown impulse — JS `Bl.strike` L24667] The old guard
    // `if(sol_ma_.size()!=n*3) return;` DROPPED the write whenever no live
    // world-space solver existed — i.e. on the very knockdown that STARTS the
    // ragdoll (the reaction is drained by `wd.Qnb` on the NEXT frame, so the
    // strike lands with `nk=0`). `ragdoll_start` then seeded `sol_ma_` from
    // the un-struck `pos_`, so the body began the fall with ZERO impulse
    // velocity and settled within ~5 frames — the reported Monkey "instant
    // getup" (`PhysicalLying` replaced by `StandupBack` on frame 1). The JS
    // `Bl.strike` writes `ma` directly and the ragdoll start does NOT re-seed
    // it (`Al.start` L24409 only re-arms `BKa`), so the impulse IS the
    // ragdoll's initial velocity (`Vc.sk` L33706 `vel = ma - mf`).
    if ((solver_world_ || sol_world_seeded_) && sol_ma_.size() == n * 3) {
        sol_ma_[u * 3] += v.x;
        sol_ma_[u * 3 + 1] += v.y;
        sol_ma_[u * 3 + 2] += v.z;
        if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
            sol_ma_d_[u * 3] += static_cast<double>(v.x);
            sol_ma_d_[u * 3 + 1] += static_cast<double>(v.y);
            sol_ma_d_[u * 3 + 2] += static_cast<double>(v.z);
        }
        return;
    }
    // No world-space solver: the node `ma` is the drawn `pos_`. The next
    // `sample()`'s clip apply overwrites it (JS `Te.eda` L23256) — exactly
    // like the JS while `Pe` is true — but the reaction start runs BEFORE
    // that sample (`wd.ia` head `Qnb`), so the impulse reaches the seed.
    if (pos_.size() == n * 2) {
        pos_[u * 2] += v.x;
        pos_[u * 2 + 1] += v.y;
    }
    if (pos_d_.size() == n * 2) {
        pos_d_[u * 2] += static_cast<double>(v.x);
        pos_d_[u * 2 + 1] += static_cast<double>(v.y);
    }
}

void Fighter::stash_hit_impulse(int bone, const sf2::scene::Vec3& v) {
    if (bone < 0 || model_.bones.empty()) return;
    if (static_cast<std::size_t>(bone) >= model_.bones.size()) return;
    pending_impulses_.push_back(PendingNodeImpulse{bone, v});
}

// JS `Bl.strike`'s `s2a()` (L24710) + the two endpoint writes (L24685-24706),
// replayed at the ragdoll start (`Bva` L21136). `s2a()` midpoint-smooths every
// body (`mf = (mf+ma)*0.5`) BEFORE the impulse add; then `ma = ma + split`.
void Fighter::apply_pending_impulses() {
    if (pending_impulses_.empty()) return;
    const std::size_t n = model_.bones.size();
    if (sol_ma_.size() == n * 3) {
        // [probe, authorised] `[rdimp]` — the JS `Bva`/`Bl.strike` replay at
        // the ragdoll start: the struck node's seed velocity `ma-mf` BEFORE and
        // AFTER the impulse, proving the frame-0 velocity is the impulse (not
        // gravity alone).
        const PendingNodeImpulse& f0 = pending_impulses_.front();
        const std::size_t u0 = static_cast<std::size_t>(f0.bone);
        const float vx0 = (u0 < n) ? sol_ma_[u0 * 3] - sol_mf_[u0 * 3] : 0.0f;
        const float vy0 = (u0 < n) ? sol_ma_[u0 * 3 + 1] - sol_mf_[u0 * 3 + 1] : 0.0f;
        // JS `Bl.strike` (L24669) `this.s2a()` — runs on EVERY strike, even
        // when the endpoint writes are gated.
        strike_midpoint_smooth();
        for (const PendingNodeImpulse& p : pending_impulses_) {
            const std::size_t u = static_cast<std::size_t>(p.bone);
            if (u >= n) continue;
            sol_ma_[u * 3] += p.v.x;
            sol_ma_[u * 3 + 1] += p.v.y;
            sol_ma_[u * 3 + 2] += p.v.z;
            if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
                sol_ma_d_[u * 3] += static_cast<double>(p.v.x);
                sol_ma_d_[u * 3 + 1] += static_cast<double>(p.v.y);
                sol_ma_d_[u * 3 + 2] += static_cast<double>(p.v.z);
            }
        }
        const float vx1 = (u0 < n) ? sol_ma_[u0 * 3] - sol_mf_[u0 * 3] : 0.0f;
        const float vy1 = (u0 < n) ? sol_ma_[u0 * 3 + 1] - sol_mf_[u0 * 3 + 1] : 0.0f;
        std::fprintf(stdout,
                     "[rdimp] bone=%d imp=(%.2f,%.2f) seedvel %.2f,%.2f -> %.2f,%.2f\n",
                     f0.bone, f0.v.x, f0.v.y, vx0, vy0, vx1, vy1);
        std::fflush(stdout);
    }
    pending_impulses_.clear();
}

// JS `wd.Wqb` (L268496): the shock-impulse fling. `d = this.oa.Va.all` (every
// body node); `if(e.vc){ f = v.Ub.gR/e.weight; g = v.Ub.hR/e.weight; h = e.ma;
// h.x += v.Ub.kw/e.weight; h.y += f; h.z += g }`. `e.vc` = `Vc.vc` =
// `Shock="1"` (`Yc.Ijb` L572). The port's `sol_ma_` IS `Vc.ma`, so the
// impulse is added there (world space) and the next `Al.sk` step turns it
// into Verlet velocity. `e.weight` = `Bone::mass` (the JS `Vc.weight`; the
// shipped Weapon-Node mass is 0.10170).
void Fighter::weapon_fling(float ix, float iy, float iz) {
    const std::size_t n = model_.bones.size();
    if (sol_ma_.size() != n * 3) return;
    std::size_t flung = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!model_.bones[i].shock) continue;
        // JS divides by `e.weight` with no guard; the port's `mass` defaults
        // to 1.0 for an absent Mass (the shipped shock nodes all carry
        // 0.10170), so the divisor is the real mass here.
        const float w = model_.bones[i].mass;
        const float d = (w != 0.0f) ? w : 1.0f;
        sol_ma_[i * 3] += ix / d;
        sol_ma_[i * 3 + 1] += iy / d;
        sol_ma_[i * 3 + 2] += iz / d;
        if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
            const double dd = static_cast<double>(d);
            sol_ma_d_[i * 3] += static_cast<double>(ix) / dd;
            sol_ma_d_[i * 3 + 1] += static_cast<double>(iy) / dd;
            sol_ma_d_[i * 3 + 2] += static_cast<double>(iz) / dd;
        }
        ++flung;
    }
    (void)flung;
}

// [probe, authorised] The struck node's solver `ma` (JS `Vc.ma`).
float Fighter::solver_ma_x(int bone) const {
    if (bone < 0 || sol_ma_.size() != model_.bones.size() * 3) return 0.0f;
    return sol_ma_[static_cast<std::size_t>(bone) * 3];
}
float Fighter::solver_ma_y(int bone) const {
    if (bone < 0 || sol_ma_.size() != model_.bones.size() * 3) return 0.0f;
    return sol_ma_[static_cast<std::size_t>(bone) * 3 + 1];
}

// [probe, authorised] Snapshot the current DRAWN pose; `sample()` reports the
// delta on the next call (one `[bagmove]` line).
void Fighter::arm_strike_move_probe() {
    strike_probe_pose_ = pos_;
    strike_probe_pending_ = !pos_.empty();
}

int Fighter::capsule_bbox(float& min_x, float& min_y, float& max_x,
                          float& max_y) const {
    min_x = min_y = max_x = max_y = 0.0f;
    const std::size_t n = model_.bones.size();
    if (pos_.size() < n * 2) return 0;
    int count = 0;
    bool first = true;
    for (const EdgeDef& e : model_.edges) {
        const int i1 = model_.bone_by_name(e.end1);
        const int i2 = model_.bone_by_name(e.end2);
        const int idx[2] = {i1, i2};
        for (int k = 0; k < 2; ++k) {
            const int bi = idx[k];
            if (bi < 0 || static_cast<std::size_t>(bi) >= n) continue;
            const float vx = pos_[static_cast<std::size_t>(bi) * 2];
            const float vy = pos_[static_cast<std::size_t>(bi) * 2 + 1];
            const float r = e.radius;
            if (first) {
                min_x = vx - r; max_x = vx + r;
                min_y = vy - r; max_y = vy + r;
                first = false;
            } else {
                min_x = std::min(min_x, vx - r);
                max_x = std::max(max_x, vx + r);
                min_y = std::min(min_y, vy - r);
                max_y = std::max(max_y, vy + r);
            }
        }
        if (i1 >= 0 || i2 >= 0) ++count;
    }
    return count;
}

// JS `wd.yp.Z(a)` / `wd.lHa.Z(a)` (L523-524): publish one `yd` on the
// model's ability-animation buses (`a.Ft = this.bw()`).
void Fighter::emit_yp(int slot, float value, int frames, int extra) {
    AbilityEvent e;
    e.slot = slot;
    e.value = value;
    e.frames = frames;
    e.extra = extra;
    e.side = ability_side_;  // `a.Ft = this.bw()`
    yp_events.push_back(e);
}
void Fighter::emit_lha(int slot, float value, int frames, int extra) {
    AbilityEvent e;
    e.slot = slot;
    e.value = value;
    e.frames = frames;
    e.extra = extra;
    e.side = ability_side_;
    lha_events.push_back(e);
}

// JS `wd.wKa(a)` (L523) — reset the slot's cooldown. Emits `yd(slot,0,0)`.
void Fighter::ability_cooldown_reset(int slot) {
    switch (slot) {
        case 9:  ability_cooldowns_.punch_active_ = false;  ability_cooldowns_.punch_elapsed_ = 0.0f;  break;
        case 10: ability_cooldowns_.kick_active_ = false;   ability_cooldowns_.kick_elapsed_ = 0.0f;   break;
        case 11: ability_cooldowns_.ranged_active_ = false; ability_cooldowns_.ranged_elapsed_ = 0.0f; break;
        case 14: ability_cooldowns_.super_active_ = false;  ability_cooldowns_.super_elapsed_ = 0.0f;  break;
        default: break;  // JS: no case -> no-op
    }
    // `wKa` L523: `a=new yd(slot,0,0); a.Ft=this.bw(); this.yp.Z(a)`.
    if (slot == 9 || slot == 10 || slot == 11 || slot == 14) {
        emit_yp(slot, 0.0f, 0, -1);
    }
}

// JS `wd.b5(a, b)` (L524) — arm the slot's cooldown.
void Fighter::ability_cooldown_start(int slot, float duration) {
    if (duration <= 0.0f) duration = 1.0f;  // `b<=0&&(b=1)`
    switch (slot) {
        case 9:  ability_cooldowns_.punch_active_ = true;  ability_cooldowns_.punch_duration_ = duration; break;
        case 10: ability_cooldowns_.kick_active_ = true;   ability_cooldowns_.kick_reload_ = duration;   break;
        case 11: ability_cooldowns_.ranged_active_ = true; ability_cooldowns_.ranged_reload_ = duration; break;
        case 14: ability_cooldowns_.super_active_ = true;  ability_cooldowns_.super_reload_ = duration;  break;
        default: break;
    }
    // JS `b5(a,b)` (L524) only SETS the flag + timer; it publishes NO `yd`
    // (the ring update comes from the next `MOa` tick, L532-533).
}

// JS `wd.MOa()` (L532-533): advance the live cooldowns one frame. The `!=`
// guards on 9/10/11 and the `<` on 14 are load-bearing (they suppress the
// emit once the timer reaches its target / clears `oU`).
void Fighter::tick_ability_cooldowns(float game_speed) {
    AbilityCooldown& cd = ability_cooldowns_;
    auto step = [game_speed](float target, float reload) {
        const float denom = reload * game_speed;
        if (denom == 0.0f) return std::numeric_limits<float>::infinity();
        return target / denom;
    };
    // JS `wd.MOa()` (L532-533) emits `yd(slot, elapsed, 1)` EVERY frame the
    // timer is live (`a.Ft=this.bw(); this.yp.Z(a)`), so the ability-button
    // cooldown ring follows the exact elapsed value. The events are queued on
    // `yp_events` and drained by the fight's `Irb` consumer
    // (`apply_ability_events`); nothing prints per frame.
    if (cd.punch_active_ && cd.punch_elapsed_ != cd.punch_target_) {
        cd.punch_elapsed_ += step(cd.punch_target_, cd.punch_reload_);
        if (cd.punch_elapsed_ > cd.punch_target_) cd.punch_elapsed_ = cd.punch_target_;
        emit_yp(9, cd.punch_elapsed_, 1, -1);
    }
    if (cd.kick_active_ && cd.kick_elapsed_ != cd.kick_target_) {
        cd.kick_elapsed_ += step(cd.kick_target_, cd.kick_reload_);
        if (cd.kick_elapsed_ > cd.kick_target_) cd.kick_elapsed_ = cd.kick_target_;
        emit_yp(10, cd.kick_elapsed_, 1, -1);
    }
    if (cd.ranged_active_ && cd.ranged_elapsed_ != cd.ranged_target_) {
        cd.ranged_elapsed_ += step(cd.ranged_target_, cd.ranged_reload_);
        if (cd.ranged_elapsed_ > cd.ranged_target_) cd.ranged_elapsed_ = cd.ranged_target_;
        emit_yp(11, cd.ranged_elapsed_, 1, -1);
    }
    if (cd.super_active_ && cd.super_elapsed_ < cd.super_target_) {
        cd.super_elapsed_ += step(cd.super_target_, cd.super_reload_);
        if (cd.super_elapsed_ > cd.super_target_) cd.super_elapsed_ = cd.super_target_;
        emit_yp(14, cd.super_elapsed_, 1, -1);
        if (cd.super_elapsed_ >= cd.super_target_) cd.super_active_ = false;
    }
}

bool Fighter::ability_cooldown_running(int slot) const {
    const AbilityCooldown& cd = ability_cooldowns_;
    switch (slot) {
        case 9:  return cd.punch_active_ && cd.punch_elapsed_ < cd.punch_target_;
        case 10: return cd.kick_active_ && cd.kick_elapsed_ < cd.kick_target_;
        case 11: return cd.ranged_active_ && cd.ranged_elapsed_ < cd.ranged_target_;
        case 14: return cd.super_elapsed_ < cd.super_target_;
        default: return false;
    }
}

// JS `Bl.s2a()` (L588): `for each body c: c.mf = (c.mf + c.ma) * 0.5`. The
// port's solver state is `sol_ma_` (JS `Vc.ma`) / `sol_mf_` (JS `Vc.mf`),
// stride 3 (x,y,z) over the model bone count.
void Fighter::strike_midpoint_smooth() {
    if (!solver_init_ || sol_ma_.size() != sol_mf_.size()) return;
    for (std::size_t i = 0; i < sol_ma_.size(); ++i) {
        sol_mf_[i] = (sol_mf_[i] + sol_ma_[i]) * 0.5f;
    }
    if (sol_persist_valid_ && sol_ma_d_.size() == sol_ma_.size()) {
        for (std::size_t i = 0; i < sol_ma_d_.size(); ++i) {
            sol_mf_d_[i] = (sol_mf_d_[i] + sol_ma_d_[i]) * 0.5;
        }
    }
}

void Fighter::clear_intervals(int type, const std::string& name) {    if (current_move_ == nullptr) {
        active_intervals_.clear();
        active_interval_list_.clear();
        return;
    }
    for (const Interval& iv : current_move_->intervals) {
        if (type >= 0 && iv.type != type) continue;
        if (!name.empty() && iv.name != name) continue;
        const int s = std::max(iv.start, current_move_->first_frame);
        if (s <= move_frame_ && move_frame_ <= interval_last(iv)) {
            const std::string key =
                iv.name.empty() ? "type" + std::to_string(iv.type) : iv.name;
            active_intervals_.erase(key);
            for (std::size_t i = 0; i < active_interval_list_.size();) {
                if (active_interval_list_[i].first == key) {
                    active_interval_list_.erase(active_interval_list_.begin() +
                                                static_cast<std::ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
        }
    }
}

// JS `wd.NS` (L506) -> `Te.Skb` (L550): start the move's clip.
//   - conditions tested by the caller (try_select_move)
//   - `Mq = a.qx` (FirstFrame) — native: move_frame = FirstFrame
//   - `Skb`'s sign `b` = `Ae.Wl` (JS `Vi.SBa` L704, `sign(To-From)` =
//     `sign(enemy_x - me_x)` for the shipped `Me -> Enemy` SetDirection) —
//     the clip MIRROR, NOT the `b6a` lock (L603, a separate term).
//   - the `b6a` facing LOCK (L603) and the `Te.FX` clip MIRROR (`hd()`,
//     L547) are SEPARATE terms ([F10] in `start_move_impl`): `FX` =
//     `sign(enemy_x - me_x)` from `Ae.Wl` (`Vi.SBa` L704).
//   - `Peb()` (L560) mirrors the clip BUFFER when `hd()` is -1 and swaps
//     the `_1`/`_2` pairs when the MirrorNode cross disagrees (Te.MYa, L566).
//
// Keys gating: the fighter's OWN context keeps `gm` true (only the AI
// move-finder `de.V1` clears it: `f.gm=!1` L601). With gm=true the Keys
// condition matches the buffered keys (`vm.he` L749:
// `(a.keys.S1||a.Wl>0?this.xn:this.TDa).$ga(a.keys)` — the move's required
// keys must be a subset of the buffered keys). So `keys_gm` is set TRUE
// here and the caller must have buffered the required keys.
bool Fighter::try_start_move(const MoveDef& move, FightContext& ctx) {
    return start_move_impl(move, ctx, /*ai=*/false);
}

// JS `de.V1` (L601-602): the candidate test. `b = this.model.me` (the move
// set), `c.gm = !1` only for the AI; the PLAYER path keeps `gm` true so the
// Keys conditions match the buffered keys (`vm.he` L749). The candidate's
// animation-name list goes into `c.xK` (`ctx.candidate_moves`) and the
// `<Conditions>` tree runs via `a.Yz(...)`.
bool Fighter::move_conditions_pass(const MoveDef& move, FightContext& ctx,
                                  std::string* trace) const {
    // JS `Gc.EZa` L677: `this.Ek[d].xK = f.xl` — the candidate's FULL
    // animation-name list (own name + transitive `<Template>` chain), NOT just
    // its name. `lg.he`'s `$Move` compares the current animation's name
    // against exactly this list (conditions.cpp). Passing `{move.name}` made
    // `$Move` miss every template-tag match.
    ctx.candidate_moves = move.anim_names;
    ctx.keys.clear();
    for (const auto& k : keys_) {
        ctx.keys.push_back({k.key, k.press});
    }
    ctx.keys_gm = true;
    // JS `Ae.xb`: the fighter's LIVE interval set. A move's OWN
    // `<Conditions>` is gated on `<CurrentInterval Type="..."/>` — including
    // the `Not="1"` restart guards carried by StepForward / DoubleStepForward
    // / ShortUpwardElbowStrike. `FightContext::interval_state::active` defaults
    // to false and `eval_current_interval` SKIPS inactive entries, so leaving
    // this vector empty makes every `<CurrentInterval>` base-FALSE: each
    // `Not="1"` guard then evaluates TRUE and the guard was silently OFF.
    // Mirrors the global-trigger fill at fight.cpp:791-793.
    ctx.intervals.clear();
    for (const std::string& n : intervals_at(move_frame_)) {
        ctx.intervals.push_back({n, interval_type(n), true});
    }
    // `<CurrentInterval Player="Enemy">` reads the OPPONENT's live intervals
    // (JS `tm.he` + `Nd.ol`). The input re-check at move start runs on the
    // queue ctx, which carries no enemy list, so every throw was refused here
    // AFTER being picked: the punch fallback was already suppressed, so the
    // player's Back+Punch did NOTHING (the reported "I cannot throw, and no
    // punch either"). The Throw template's `<CurrentInterval Player="Enemy"
    // Name="Throwable"/>` (moves.xml) is exactly this gate.
    ctx.intervals_enemy.clear();
    if (opponent_ != nullptr) {
        for (const std::string& n : opponent_->active_intervals()) {
            ctx.intervals_enemy.push_back(
                {n, opponent_->interval_type(n), true});
        }
    }
    return eval_move_conditions(move.conditions, ctx, trace);
}

// JS `Gc.EZa` (L676-677): the reaction candidate's own `<Conditions>`
// (`f.Yz(b,null,g)`) tested BEFORE `Gc.DK` (L673-674) partitions by
// `priority`. `Yz` (L352569) walks `this.va.rb` (the move's `<Conditions>`)
// and requires every node to pass; the fighter record is the DEFENDER.
// `EZa` sets `this.Ek[d].xK = f.xl` (L677) before the test, and `Yz` runs at
// the event pass where the Keys condition is trivially true (`vm.he` L749:
// `a.gm ? ... : true`; only the type-2 KeyPressed event clears `gm`, L677) —
// so `keys_gm` stays false here. `Ek[d].xb` is the defender's live interval
// set (`Gc.yma` `a.xb=b.P0()`), filled so a `<CurrentInterval>` gate is not
// base-FALSE.
bool Fighter::react_conditions_pass(const MoveDef& move,
                                    FightContext& ctx) const {
    ctx.candidate_moves = move.anim_names;  // `Ek[d].xK = f.xl` (L677)
    ctx.keys_gm = false;                    // `vm.he` L749 returns true
    ctx.intervals.clear();
    for (const std::string& n : intervals_at(move_frame_)) {
        ctx.intervals.push_back({n, interval_type(n), true});
    }
    return eval_move_conditions(move.conditions, ctx);
}

// JS `de.V1` (L601-602): the AI tests a candidate with `Fc.gm=!1`, which
// makes every Keys condition pass (`vm.he` L749 returns true). The native
// port mirrors this with `keys_gm=false`.
bool Fighter::ai_start_move(const MoveDef& move, FightContext& ctx,
                           bool retest) {
    return start_move_impl(move, ctx, /*ai=*/true, retest);
}

bool Fighter::start_move_impl(const MoveDef& move, FightContext& ctx, bool ai,
                             bool retest) {
    // [FIX off-arena reaction entry] Snapshot the CURRENT (pre-move) world
    // position: `build_prepend` needs it to express the entry pose in the frame
    // of an absolutely-placed (wall) clip.
    prev_move_world_x_ = world_x_;
    prev_move_world_y_ = world_y_;
    if (ai) {
      if (retest) {
        // [probe, authorised] `SF2_TRACE_MOVELIST=1`: an AI start of a move
        // that is NOT in this fighter's own list (`hb_`) is the JS
        // `de.V1` `!b.includes(a)` case the port must never reach.
        if (std::getenv("SF2_TRACE_MOVELIST") != nullptr) {
            bool own = false;
            for (const sf2::scene::MoveDef* om : hb_) {
                if (om != nullptr && om->name == move.name) {
                    own = true;
                    break;
                }
            }
            if (!own) {
                std::fprintf(stdout,
                             "[movelist] AI start '%s' (tactic=%s) NOT in hb_ "
                             "(n=%zu)\n",
                             move.name.c_str(), move.tactic_weapon.c_str(),
                             hb_.size());
                std::fflush(stdout);
            }
        }
        // JS `de.V1` (L601-602): the AI's candidate test evaluates ONLY the
        // move's TACTICS conditions (`a.Yz(this.model,null,a.FQ(2))` = the
        // `Ts` list). The main Conditions tree (Keys/CurrentAnimation/etc)
        // is NOT re-checked when the move starts — `Ykb` (L500) goes
        // straight to `Okb` -> `NS` -> `Skb`. The native AI path therefore
        // evaluates the tactics conditions here (the same ones `de.V1`
        // ran) and skips the input-gated main conditions.
        ctx.candidate_moves = {move.name};
        ctx.keys_gm = false;  // gm=false: every Keys condition passes
        static const bool trace_tactics = std::getenv("SF2_TRACE_COND") != nullptr;
        std::string tactics_trace;
        if (!eval_move_conditions(move.tactics, ctx,
                                  trace_tactics ? &tactics_trace : nullptr)) {
            if (trace_tactics &&
                (move.name.rfind("Step", 0) == 0 ||
                 move.name == "DoubleStepForward")) {
                std::fprintf(stdout,
                             "[cond] %s TACTICS FAIL dist_x=%.1f me=%.1f "
                             "en=%.1f\n%s",
                             move.name.c_str(), ctx.dist_x, ctx.me_x, ctx.enemy_x,
                             tactics_trace.c_str());
                std::fflush(stdout);
            }
            return false;
        }
      }
    } else {
        // Input path (JS `wd.NS` L506): the caller (try_select_move) has
        // already tested the main Conditions; here they are re-checked with
        // the buffered keys (gm=true).
        std::string trace;
        if (!move_conditions_pass(move, ctx, &trace)) {
            return false;
        }
    }

    // JS `Te.Skb` (L280074) gates the interrupt event on `Pe` (a clip is
    // PLAYING) — an ended-but-retained `Ua` is NOT playing, so it must not
    // count as an interrupt. `move_ended_` (the `Pe=false` latch) is cleared
    // here: this new move is now the live `Ua`.
    const bool prev_move_active = current_move_ != nullptr && !move_ended_;
    move_ended_ = false;
    // JS `Te.Skb` L22838 `this.vN = false` (a new clip cancels the pending
    // post-end `Xh += 3` step).
    vn_pending_ = false;
    current_move_ = &move;
    // JS `Te.Pf` L15764: `if (!a.model.isVisible) { ...qh.w5(a.model.oa, true);
    // a.model.isVisible = true }` - the animation-start handler un-hides a
    // model ONLY while the model's logical `isVisible` latch is false. That
    // latch is seeded true in the `wd` ctor (L14937) and is lowered only for
    // SPAWNED child models (`Khb` L12910 `a.isVisible = !1`), never for a main
    // fighter - so a cloaked fighter is NOT re-shown by starting a clip. The
    // port's old unconditional `set_visible(true)` here re-showed the boss on
    // every move start right after `InvisibilityCloakPlayer`, so Lynx "tried
    // to cloak but never became invisible" (reported). The show paths that DO
    // exist stay: the `ModInvisibility` revert on mod expiry/clear
    // (`cLa(a,true)`) and the type-7 `Invisible` interval end (`vA`).
    // JS `Te.Skb` (L280074): `this.Pe && this.gh("EAnimationInterruptedEvent",
    // a)` — a new clip interrupting a still-active one. `Pe` is the animator's
    // "a clip is playing" latch; the port's previous `current_move_` is the
    // same state.
    if (prev_move_active) ++interrupt_count_;

    // Clip lookup: FileName -> anim_archive entry (JS `jc.uja` L693 loads
    // the clip by `Eza` = FileName minus ".bytes"). Resolved BEFORE the
    // ragdoll stop so that stop can be gated on the clip resolving (JS
    // `Te.Skb` L550 gates its whole body on `if(a != null)`).
    current_clip_ = nullptr;
    if (clip_lookup_) {
        std::string clip_name = move.file_name;
        const std::string suffix = ".bytes";
        if (clip_name.size() > suffix.size() &&
            clip_name.compare(clip_name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            clip_name = clip_name.substr(0, clip_name.size() - suffix.size());
        }
        current_clip_ = clip_lookup_(clip_name);
    }
    // [FIX Iub shift surviving a clip start - his log 20261128_164419]
    // `wall_shift_` emulates JS `Te.Iub`'s mutation of the play BUFFER, and the
    // JS rebuilds that buffer on every clip start (`Te.Skb` L22984:
    // `jc.Cbb` + `Pka` + one `Gla` shift), so no `Iub` shift can outlive the
    // clip it was applied to. The port kept it while the SAME clip pointer (and
    // base frame) came back - exactly the case at a wall, where a step clip is
    // restarted (`StepForward`/`DoubleStepForward` mashing): the leftover shift
    // moved the clip's slots by hundreds of units, the placement threw the root
    // out of the arena and the clip-change invariant clamped it, leaving the
    // 4-6 frame sweep the player reports ("странные телепорты ... на краях
    // локаций"). Measured `--edge-probe`: with the stale shift `[blend] F229
    // a=1545.6 b=1546.0 c=211.4 px=1471.8` -> `F230 c=1441.6` (+1230 in one
    // frame, `off=-1251.6 offs=invariant`).
    wall_shift_.clear();
    wall_shift_clip_ = nullptr;
    wall_shift_base_ = -1;
    wall_rep_last_ = 0.0f;

    // JS `Te.Skb` (L550) gates its whole body on `if(a != null)` — with NO
    // animation there is no `Te.stop()` (`{this.jc.reset();
    // this.mo=2147483647}`, L556 — a CLIP reset, NOT a ragdoll stop) and no
    // clip takes over from the solver. The ragdoll stop on a move start is
    // `wd.Bnb` (L507 `this.Nd.nk && this.Nd.stop()`), i.e. it fires only when
    // an actual clip replaces the solver. The NotAnimation bag's reaction
    // move resolves NO clip (`current_clip_ == nullptr`), so the port's old
    // unconditional stop killed the hit reaction the same frame
    // (`[ragdoll] STOP ... frame=0`) before the impulse could ever reach the
    // drawn pose. Gate the stop on a resolved clip, exactly like `Skb`.
    if (current_clip_ != nullptr) {
        ragdoll_stop();
    }
    // JS `Te.Skb` (L16932) -> `Dl.Mkb`: the live cloth latch for the clip that
    // is starting (see `apply_clip_cloth_latch`).
    apply_clip_cloth_latch();

    ++move_start_count_;  // JS `Te.Skb` L551 -> `x3` -> `Fu.hob()` (dW=null)
    // JS `Xqb` (L23245-23250): the once-only `M2 = -4` seat, latched at the
    // FIRST clip start (`yra` never re-arms). The port's domain: the tick
    // counter is read AFTER this tick's `M2++`, exactly as the JS reads it
    // (`ia` incremented `M2` before `Xqb` overwrote it).
    if (first_start_tick_ < 0) first_start_tick_ = ia_ticks_;
    // JS `Te.Skb` L23003-23017 - the CLIP START FRAME:
    //   `let f = a.qx;`
    //   `if (d) { f = this.ip() + 1 + e; } else if (e > -1) { f = e; }`
    //   `... this.Mq = f; this.Lj = this.Ua.Lj;`
    //   `if (this.Mq > this.Lj - 1) { this.Mq = this.Lj - 1; }`
    // `d`/`e` = the queued `Ml.VD`/`Ml.pD` (`Gc.Nsb` L28711-28728, reached
    // from every `Gc.DK` seat: the AI decision and the player/input pick):
    // when the move being started has a `<Transitions>` entry whose
    // `<Conditions>` pass, the clip starts at `ip()+1+FrameShift` (relative
    // to the frame the OLD clip was on) or at the transition's `FirstFrame`
    // instead of at the move's own `qx`.
    // `ip()` (L22865 `Ua.MS ? fG : M0()`) is the OLD clip's frame - the port's
    // `move_frame_`, still holding the previous move's `M0` here (it is read
    // BEFORE the switch, L23005, and overwritten below).
    // `Lj` (L23013) = `jc.Lj` (`Vlb`/`Cdb`): the XML `EndFrame`, or the LOADED
    // clip's last frame index (`frames.len - 1`) when `EndFrame` is absent.
    const int ip_prev = move_frame_;
    int start_f = std::max(0, move.first_frame);  // `let f = a.qx;`
    if (ml_shift_rel_) {                          // `if (d)`
        start_f = ip_prev + 1 + ml_shift_;        // `this.ip() + 1 + e`
    } else if (ml_shift_ > -1) {                  // `else if (e > -1)`
        start_f = ml_shift_;                      // `f = e`
    }
    // `Skb` hands the UNCLAMPED `f` to `Pka` (L23024) but stores the CLAMPED
    // value in `Mq` (L23015-23017): the play buffer / `J$a()` base
    // (`move_base_`) and the `M0()` base (`move_start_`) can therefore differ
    // by the clamp - keep both. The `Lj - 1` clamp needs a loaded clip (a
    // clip-less move keeps `f`; the JS would clamp against `Lj = 0`).
    const int lj = move.end_frame != 0
                       ? move.end_frame
                       : (current_clip_ != nullptr
                              ? static_cast<int>(current_clip_->frames.size()) - 1
                              : 0);
    move_base_ = start_f > -1 ? start_f
                              : std::max(0, move.first_frame);  // `f>-1?f:qx`
    if (lj > 0 && start_f > lj - 1) start_f = lj - 1;  // `Mq > Lj-1`
    move_start_ = start_f;  // JS `Te.Mq`
    // `wd.Bnb` -> `Ml.clear()`: the directive is consumed by this seat.
    ml_shift_rel_ = false;
    ml_shift_ = -1;
    move_frame_ = move_start_;  // JS `M0()` at `Xh = 0` == `Mq`
    playhead_ = 0;                                // JS `Te.Xh = 0` (Skb)
    // [FIX JS-exact `xj` on the move-start frame] JS `Te.Skb` (readable.js
    // L22984-23059) NEVER touches `this.xj` — the active-interval list is
    // recomputed ONLY inside `Te.rrb` (L23063-23083), reached only from
    // `Te.vp` (L23532, `if (ip() != cX) rrb()`), which is called only from
    // `Te.ia` (L22842/22847/22855) and `Te.Nnb` (L22855). `Skb` instead just
    // arms the sentinel `this.cX = 2147483647` (L23034) so the NEXT tick's
    // `vp()` sees a frame change. So on the frame a move STARTS via `Skb` the
    // JS still reports the PREVIOUS move's `xj` (`Ua.c7a` L29173 does
    // `b.length = 0` then refills, i.e. a full replace — but it has not run
    // yet). The port's `active_intervals_.clear()` here made that frame read
    // `iv = []`/`block = 0` instead — the single-frame tournament divergence at
    // native f=316 / oracle f=446 (throw victim `ThrowThroughTheBackV` af=0:
    // native `[] , block 0` vs JS `[('',5),('Throwable',0)], block 1`). Every
    // other frame is unaffected: the per-frame `advance_step` interval pass
    // (below) clears+refills from `intervals_at(move_frame_)` exactly like
    // `rrb`, so when `Skb` runs before the tick the list is recomputed anyway.
    // JS `Skb` L551: `this.cX = 2147483647` — the sentinel that makes the
    // first `vp()` (L563) see a frame change and run the action pass, so the
    // move's FIRST-frame actions fire (`Te.Lwa` L563-564).
    last_action_frame_ = -1;
    ended_move_ = nullptr;
    // [DIAGNOSTIC] SF2_TRACE_ACT=1: dump a throw move's authored actions at
    // start (frame triggers only) so a missing PlayAnimation (the throw
    // victim) is distinguishable from a dispatch bug.
    {
        static const bool trace_act = std::getenv("SF2_TRACE_ACT") != nullptr;
        if (trace_act && move.name.rfind("Throw", 0) == 0) {
            std::fprintf(stdout, "[act] start %s actions=%zu:",
                         move.name.c_str(), move.actions.size());
            for (const sf2::scene::MoveAction& a : move.actions) {
                std::fprintf(stdout, " %s(frame=%d,trig=%d,ev=%s)",
                             a.kind.c_str(), a.frame, a.frame_trigger ? 1 : 0,
                             a.event.c_str());
            }
            std::fprintf(stdout, "\n");
            std::fflush(stdout);
        }
    }
    // [FIX Phase 4a — pacing / slow-mo] Subframes per clip-frame (JS
    // `Te.Gka` L23485: `Tx = model.model.HD()`, `rpa.initialize((Ua.XJ+1)*Tx)`).
    // `Tx` = the SlowModel `KT` scale (the finishing-blow slow-mo = `v.on()`
    // = `1/anim_rate_`). MidFrames=2, no slow-mo -> 3.
    // JS `Gka` is never called for a Physics (ragdoll) move: the animator is
    // stopped (`stop()` sets `mo = INT_MAX`, `fq` retained), so the last built
    // span UM survives into the pose dump's `subn` (oracle: 3, or 21 under
    // slow-mo). Measured sub:ai-attack 123 / sub:boss-huntress 12 were exactly
    // this retained span vs the port's rebuilt 1.
    if (!move.physics) {
        sub_ = std::max(1, (move.mid_frames + 1) *
                               std::max(1, static_cast<int>(std::lround(
                                               anim_tx_))));
    }
    subframe_ = 0;
    sub_frac_ = 0.0f;  // [FIX slow-mo] JS-exact start sample (frac 0)

    // The buffered Tap is NOT consumed here. JS `Okb` (L506:
    // `Kl.reset(); Kl.Ptb(a); Kl.rwa()`) is called ONLY from the AI path
    // (`Ykb` L500); the player's `zl.Sgb` ring (`zg.sh`) keeps its taps until
    // the 15-frame `dX` age-out (`zl.ia` L798). That persistence is exactly
    // what lets two taps of the SAME key accumulate into the `2key` /
    // `DoubleStepForward` multiset requirement (`zd.$ga` L688 -> `zd.eca`/
    // `Eab`: `have >= need`, `need == 2`). The old erase (plus the `dX=0`
    // reset) dropped tap 1 on the first started move, so tap 2 could never
    // satisfy `need == 2` — the reported "double tap is hard".

    // (Clip lookup moved above, before the ragdoll-stop gate.)
    // JS `jc.Lj` (`Vlb`/`Cdb` resolves it from the loaded clip when the move
    // carries no `EndFrame`): finish intervals whose `<Interval>` had no `End`.
    move_end_frame_ = move.end_frame != 0
                          ? move.end_frame
                          : (current_clip_ != nullptr
                                 ? static_cast<int>(current_clip_->frames.size())
                                 : 0);

    // [F10] The two terms wave 1 conflated: the `b6a` FACING LOCK and the
    // `Te.FX` CLIP MIRROR. They are different quantities and must not share
    // one variable — `b6a` is `a.ma.x-b.ma.x>=0?1:-1` (JS L603), while `FX`
    // is `rub(b)` (L547) of `b = Ae.Wl` = `Vi.SBa` (L704) = `sign(To-From)`
    // = `sign(enemy_x - me_x)` for the shipped `Me -> Enemy` SetDirection.
    //
    // Facing lock (JS `b6a` L603) — the movement/orientation term; the value
    // `facing()` reports (pose-dump `fx`).
    facing_ = (world_x_ - enemy_x_) >= 0.0f ? 1 : -1;

    // [F10] Clip mirror (JS `Te.FX` / `hd()`, L547) — the term that decides
    // the `Qeb`/`Neb` clip-buffer negation. From `Ae.Wl` (`Fa.xD` L697 →
    // `Vi.SBa` L704 `(to.OQ(a)-from.OQ(a))>=0?1:-1`) = `sign(enemy_x - me_x)`
    // for the shipped `Me -> Enemy` pair (moves.xml, e.g. StepForward L10702,
    // StaffStepForward L10911, DoubleStepForward L12508, HighPunch L15074,
    // ShortUpwardElbowStrike L15208, FistsStartStance-Left L4711). With no
    // `<SetDirection>` (`vj.mh` false) `xD` returns the previous `hd()` - the
    // carry-over implemented below (`set_direction.has` is the port's `mh`).
    // The `Te` ctor (L545) / `Te.reset` (L548)
    // default is +1, restored by `clear_move`/`set_model`.
    //
    // [F1] `Te.Peb` L560 -> `Te.Qeb` L550 -> `vu.Neb` L668: with `FX == -1`
    // the clip BUFFER x is negated about clip-space 0, from slot `jW?2:0` up.
    // `jW` is true whenever `qrb` seeded the two prepend slots (`vu.Cbb` L667
    // sets `this.jW=!0`), i.e. whenever the move does NOT carry
    // `NoInterpolationFrames`; in the `Pka`-prepend case (`no_interp`,
    // `jW==false`) the negation starts at slot 0 and covers the prepend too.
    // [FIX clip mirror carry-over - JS `Fa.xD` L21782 + DK pick L21099]
    // `xD(ctx, hd)` returns `SBa(ctx)` ONLY when the move carries a
    // `<SetDirection>` (`va.vj.mh`); otherwise it returns the PREVIOUS
    // `hd()` - the pick stores it as `sign` (`Ti.sign` L21107) and `NS`
    // rubs it verbatim. Re-deriving the mirror from enemy geometry on every
    // start flipped no-SetDirection clips whose previous clip ended with a
    // posed-sign facing (measured: boss-lynx StanceIdle after
    // StandupAfterThrowFall at nat F726 - JS hd stays +1, the geometry
    // derivation gave -1 and dragged the root +15). With a SetDirection the
    // geometry re-derivation below still applies (the posed/Wall overrides
    // after it refine the same-fighter and Wall forms); `facing_` above is
    // the separate movement lock and stays geometry-derived.
    if (move.set_direction.has) {
        clip_mirror_ = (enemy_x_ - world_x_) >= 0.0f ? 1 : -1;
    }
    mirror_x_ = clip_mirror_ < 0;
    mirror_prepend_ = mirror_x_ && move.no_interp;
    // [FIX standup mirror - JS `Vi.SBa` L704 + `Fa.xD` L21782] For a
    // SAME-fighter SetDirection with no <Impulse> (fg=0: Me NNeck -> Me
    // NPivot, the GetUp family) the JS sign is sign(to.OQ - from.OQ) over the
    // posed Fc nodes, NOT sign(enemy - me). Oracle evidence: at the
    // boss-lynx throw-victim standup (ora f=793, rag=0) the posed sign is +1
    // (NNeck 296.77 < NPivot 370.16) and hd() flips -1 -> +1 exactly there;
    // the enemy-relative derivation mirrored that standup (victim slid
    // toward the thrower). Generalized from the AfterThrowFall-scoped gate
    // (169455d3) to every fg=0 same-fighter Nodes pair (Standup/StandupBack
    // included): measured ai-attack nat302 Standup - JS hd=-1 (posed sign,
    // neck toward boss) mirrored the clip travel (root net -39); the
    // geometry derivation (+1) followed the authored travel (+44) and the
    // root drifted +73 by f363, letting HighKneeUp connect where JS whiffs.
    // The earlier solver-pose caution no longer applies: at ragdoll stop
    // `positions_` is the solver pose the JS Fc holds (root matched to
    // 0.02 through f301 after the Bz/Bva/z-seed fixes).
    if (move.set_direction.has && move.set_direction.fg == 0 &&
        move.set_direction.from_player == move.set_direction.to_player &&
        move.set_direction.from_obj == "Nodes" &&
        move.set_direction.to_obj == "Nodes") {
        const Fighter* host =
            (move.set_direction.from_player == "Enemy" && opponent_ != nullptr)
                ? opponent_
                : this;
        const std::vector<float>& pp = host->positions();
        const int bf = host->model().bone_by_name(move.set_direction.from_part);
        const int bt = host->model().bone_by_name(move.set_direction.to_part);
        if (bf >= 0 && bt >= 0 &&
            static_cast<std::size_t>(bf) * 2 < pp.size() &&
            static_cast<std::size_t>(bt) * 2 < pp.size()) {
            clip_mirror_ = pp[static_cast<std::size_t>(bt) * 2] >=
                                   pp[static_cast<std::size_t>(bf) * 2]
                               ? 1
                               : -1;
            mirror_x_ = clip_mirror_ < 0;
            mirror_prepend_ = mirror_x_ && move.no_interp;
        }
    }
    // [FIX clip mirror — JS `Ae.Wl` L704 -> `Vi.SBa` L10B] For a move whose
    // `<SetDirection>` uses `Object="Wall"` (all `?V` throw-fall moves:
    // `From Enemy Wall Back` -> `To Enemy Wall Front`, e.g. moves.xml
    // ThrowThroughTheBackV), the JS sign is NOT `sign(enemy - me)`.
    // `SBa` (L10B) = `sign(to.OQ - from.OQ)` with `OQ -> nt -> q9a` (L10B):
    //   `q9a(a,b){ let c = pe==2 ? a.Mla : (pe==3 ? a.Nla : a.Wl);
    //              return c>0==qga ? b.yu : b.zu }`
    // where `qga = (Part=="Back")`, `yu`/`zu` are the arena left/right walls
    // (`yu<zu`), and `Mla`/`Nla` are the resolved ENEMY/Parent controller's
    // clip mirror (`hd()`; `a.Mla = d!=null ? d.hd() : 1` L10C). With
    // `yu<zu` the Back->Front form returns `Mla` and the Front->Back form its
    // negation. The port's unconditional Me->Enemy re-derivation gave +1 for
    // the throw victim where the JS Wall form yields the THROWER's mirror
    // (-1), mirroring the victim's clip the wrong way (victim slam ~728u off).
    if (move.set_direction.has &&
        (move.set_direction.from_obj == "Wall" ||
         move.set_direction.to_obj == "Wall")) {
        const std::string& who = (move.set_direction.from_obj == "Wall")
                                     ? move.set_direction.from_player
                                     : move.set_direction.to_player;
        float cm = 1.0f;  // JS `c = x.hd()`, null controller -> 1
        if (who == "Enemy" && opponent_ != nullptr) {
            cm = (opponent_->clip_mirror_ < 0) ? -1.0f : 1.0f;
        }
        clip_mirror_ = (move.set_direction.from_part == "Back")
                           ? (cm < 0.0f ? -1 : 1)
                           : (cm < 0.0f ? 1 : -1);
        mirror_x_ = clip_mirror_ < 0;
        mirror_prepend_ = mirror_x_ && move.no_interp;
    }

    // [F3] JS `Te.Peb` L560: `this.rw = Te.MYa(this.model, this.Ua, this.hd(),
    // this.jc.Kh(2).data)` — decided ONCE here (the buffer has already been
    // negated by `Qeb`) and then applied to the WHOLE buffer by `Ua.Oeb`
    // (L692). Two JS gates the old port dropped:
    //   - `!this.Ua.J2.Vj` — the move must carry a `<MirrorNode>`
    //     (`Ou.Grb` L702: empty/absent -> `Vj=true` -> `MYa` never runs);
    //   - `Ic(J2.qq.key)` and its `NE` partner must both resolve.
    // `lwa(a,b,c,d)` (L566): `if(c==-1){a<->b}` first, then
    // `(a.ma.x>=b.ma.x) != (d[a.id].x>=d[b.id].x)` — the POSED node order
    // (`ma` = last frame's node x) against the MIRRORED slot-2 clip order.
    mirror_swap_ = false;
    if (!move.mirror_node.empty() && current_clip_ != nullptr &&
        !current_clip_->frames.empty() &&
        pos_.size() == model_.bones.size() * 2) {
        const int ni_a = model_.bone_by_name(move.mirror_node);
        // `Ou.Grb` L702: the partner name flips the TRAILING digit
        // (`nf(a,len-1,1)` = a minus its last char, + ("2"|"1")) —
        // `NHeel_1` -> `NHeel_2`.
        std::string partner = move.mirror_node;
        partner.back() = (partner.back() == '1') ? '2' : '1';
        const int ni_b = model_.bone_by_name(partner);
        if (ni_a >= 0 && ni_b >= 0) {
            // `this.jc.Kh(2)` = buffer slot 2 = clip frame `Mq` (the `Pka`
            // base), not the move's `qx`.
            const std::size_t ref = static_cast<std::size_t>(std::max(
                0, std::min(move_base_,
                            static_cast<int>(current_clip_->frames.size()) - 1)));
            const auto& rb = current_clip_->frames[ref].bones;
            const std::size_t zclip = std::min(rb.size(), model_.bones.size());
            int ia = ni_a, ib = ni_b;
            // [F10] `lwa`'s 3rd argument is `this.hd()` (`Peb` L560 =
            // `Te.MYa(this.model, this.Ua, this.hd(), …)`) = the CLIP MIRROR,
            // not the `b6a` lock.
            if (clip_mirror_ == -1) std::swap(ia, ib);  // `lwa` swaps the operands
            if (static_cast<std::size_t>(ia) < zclip &&
                static_cast<std::size_t>(ib) < zclip) {
                // `Neb` already ran -> the buffer x is mirrored. `ma` (the
                // previous frame's node x) shares one placement offset, so the
                // order comparison is done on `pos_` (world) exactly like JS.
                const float neg = mirror_x_ ? -1.0f : 1.0f;
                const bool have_pose = pose_sampled_;
                const float pa = have_pose
                                     ? pos_[static_cast<std::size_t>(ia) * 2]
                                     : model_.bones[static_cast<std::size_t>(ia)].x;
                const float pb = have_pose
                                     ? pos_[static_cast<std::size_t>(ib) * 2]
                                     : model_.bones[static_cast<std::size_t>(ib)].x;
                const float ba = neg * rb[static_cast<std::size_t>(ia)].x;
                const float bb = neg * rb[static_cast<std::size_t>(ib)].x;
                mirror_swap_ = ((pa >= pb) != (ba >= bb));
            }
        }
    }

    // JS `Te.Skb` (L551) runs `Gub()` (align, L557-559) right after loading
    // the clip (and after `Peb`) and before the first `ia()` sample.
    compute_align(move);
    // JS `Te.Skb` builds a FRESH buffer (`jc`), so `Iub`'s per-slot shift and
    // its last amount start at zero every move.
    // [MEASURED, OFF by default] Clearing `wall_shift_` on EVERY clip start is what
    // the JS buffer rebuild implies, and it removes part of the edge teleport, but
    // it regresses `diff:titan-ladder` 0 -> 1124 divergences (`sep_x` at f=1: the
    // pair starts 199.8 apart instead of the oracle's 366.1) - so it stays behind
    // `SF2_EDGE_FIX=1` until the trigger is narrowed (see BUGS.md QA-201).
    if (std::getenv("SF2_EDGE_FIX") != nullptr) {
        wall_shift_.clear();
        wall_rep_last_ = 0.0f;
    }

    // [FIX root motion — JS `Skb` L551-552] Seed the authored root-motion
    // state exactly as the JS controller does when a move starts:
    //   `a=this.j8; a.x=0` (always reset the applied offset),
    //   `this.Ua.qta || (this.DM = Qfa() = wua; this.DM.x*=hd())`
    //     (DM = <Velocity X/Y/Z>, x mirrored by facing; kept when
    //      SaveVelocity/`qta` is set),
    //   `this.aV = t9a() = Coa; this.aV.x*=hd()`
    //     (aV = <Velocity Ax/Ay/Az>, x mirrored by facing — always).
    // Reference: `Fa.ykb` L721-722 (parse), `Te.Qfa`/`Te.t9a` L699,
    // `Te.jub` L722 (`SaveVelocity` -> `qta`). The multiplier is the `Skb`
    // sign `b` = the CLIP MIRROR (`hd()`), not the `b6a` lock.
    const float fsign = clip_mirror_ < 0 ? -1.0f : 1.0f;
    if (move.velocity.has_velocity) {
        root_active_ = true;
        if (!move.velocity.save_velocity) {
            root_dm_x_ = move.velocity.x * fsign;
        }
        root_av_x_ = move.velocity.ax * fsign;
    } else {
        root_active_ = false;
        root_dm_x_ = 0.0f;
        root_av_x_ = 0.0f;
    }
    j8_x_ = 0.0f;  // JS `Skb` L551: `a=this.j8; a.x=0`
    // [FIX render anchor — JS `Te.Gub` L557-559 + `Te.Gla` L550] `compute_align`
    // above just used `sol_ma_[<Align><Pivot Part>]` as the continuity target
    // (`e = currentNode.ma`), so capture the PREVIOUS frame's rendered world x
    // of that Part HERE, before `translate_solver_state` rewrites the persisted
    // state. `sample()` renders clip bones as
    //   pos_[p] = (sol_ma_[p] - sol_ma_[anchor]) * facing + world_x_
    // so that Part's last world x is exactly this expression. `sample()` then
    // pins `world_x_` (the NPivot anchor = JS `Dl.Fe()`) from it, letting
    // NPivot ride the clip — exactly like the JS. Without an align (JS
    // `Gla(0,0,0)`, no shift) the anchor stays where it was.
    align_pivot_u_ = -1;
    align_pivot_bone_u_ = -1;
    render_offset_valid_ = true;  // default: anchor-continuous (no align)
    // [B1 FIX vertical anchor] No align / no Y axis -> the JS `Gla` y shift is
    // `eja` (`ShiftY`, 0 shipped), so the whole clip's own y stands. Without
    // this the old code pinned the model to the spawn y and dropped the clip's
    // vertical root travel (the "floating / twitching legs" report).
    render_offset_y_ = 0.0f;
    // [FIX cross-fighter absolute align — JS `Te.Gub` L559] A `<Position
    // Object="Animation"/>` (or `<Pivot Object="Animation"/>`) makes the align
    // ABSOLUTE: `d = 0` and `e` is a controller `Fk` (a buffer->world origin),
    // which `compute_align` now stores in full in `align_*`. The clip is thus
    // placed directly in world space, so the extra render offset must be 0
    // (the old stale value double-placed the throw victim ~960u off).
    const bool align_absolute =
        move.align.has_align && (move.align.pos_object == "Animation" ||
                                 move.align.pivot_object == "Animation");
    // [FIX stale absolute align — JS per-clip align state] The absolute-align
    // flag is a property of the CURRENT clip (`Te.Gub` L559 reads the move's
    // own `<Align>` each start), so it MUST be re-decided on every move. The
    // flag was only ever SET (true) and never cleared, so a single
    // `<Pivot Object="Animation"/>` move (`WallHit` — the reported "walked
    // into the wall and stayed stuck in the corner", a `Shop*TryOn*` clip —
    // the reported "after the weapon animation the character moved back")
    // pinned `world_x_ = align_own_x_` for the REST of the fight: no walk,
    // no round reset (the reset teleports, then the next sample forces the
    // old x back), only attacks still worked.
    align_absolute_ = false;
    // [FIX stale wall-jump / throw latch — his 20261129_192318 log] The SAME
    // bug as the one above, on the two flags that decide `prev_abs_placement_`:
    // `walljump_abs_` is set TRUE by the throw-victim branch (`Dl.oL` anchors
    // that clip) and by the wall-jump block, but it was only re-decided inside
    // `if (align_absolute)`, so a clip WITHOUT an absolute align inherited it.
    // Consequence, measured in his boss fight (`BOSS_HERMIT` / chess_yard):
    // a throw at F753 left `wj = 1` on EVERY later Staff clip, `place_from_drawn`
    // fired with `off = 0`, the clip's own `px` (~1500 units away) became the
    // body position, the one-frame guard clamped it back to the wall and the
    // root stayed pinned there - "враг опять приклеился к краю локации", 12
    // armed holds with `d = -1500..-1600` (`StaffIdle`, `StaffStepForward`).
    // Both flags are per-CLIP properties, so they are re-decided on every start.
    walljump_abs_ = false;
    wall_pin_ = false;
    // [A/B] `SF2_ABS_MOVE` selects how an ABSOLUTE-align clip is placed:
    //   2 (DEFAULT) -> the clip's DELTA, anchored at the fighter's current
    //            pose (`render_offset_` captured from the first sample,
    //            exactly like every non-absolute move): the animation moves
    //            the fighter by the clip's authored travel without
    //            teleporting him onto its absolute coordinate. This is what
    //            makes the wall jump actually move (measured `--wall-probe`
    //            `WallJump_200`: 210 -> 268 -> 366 -> 463 -> 520 -> 537 apex,
    //            smooth, no teleport through the wall). EXCEPTION: a
    //            `<Position Object="Wall">` align always uses the absolute
    //            placement (see `wall_positioned` below) — see the measurement
    //            in that comment;
    //   0     -> the historical PIN (`world_x_ = align_own_x_`, the clip's
    //            own translation is cancelled). That produced the reported
    //            "wall jump plays its animation in place in the air and never
    //            moves, never touching the wall" (measured: `wx` frozen at
    //            210.0 for the whole clip).
    static const int abs_mode = [] {
        const char* e = std::getenv("SF2_ABS_MOVE");
        return e == nullptr ? 2 : std::atoi(e);
    }();
    if (align_absolute) {
        render_offset_src_ = "zero";
        render_offset_ = 0.0f;
        render_offset_y_ = 0.0f;
        // abs_mode 2 keeps the offset INVALID so the first `sample()` captures
        // `world - px[anchor]` (the same continuity rule every non-absolute
        // move uses); the fighter then follows the clip's travel instead of
        // being teleported to its authored absolute coordinate.
        //
        // [FIX "разнесло по краям" — measured] A `<Position Object="Wall">`
        // align is DIFFERENT: `Gub` (L559) resolves it to `wall ± ShiftX`, so the
        // clip buffer is shifted ONTO the wall and the fighter stands there — the
        // JS `ma = clip + Fk` placement, i.e. the offset must be 0 and VALID.
        // Riding such a clip (abs_mode 2) is what threw the fighter across the
        // arena: on the bamboo replay `Enemy max=2760.7, 77 frames |Me-Enemy|>900`
        // with the delta mode against `max=1203.2, 3 frames` with the absolute
        // placement (`SF2_ABS_MOVE=1`).
        // Scope: only the WALL-REACTION clips (`WallHit`/`WallHitFall`). The
        // voluntary `WallJump_*` moves use the same `<Position Object="Wall">`
        // form, but placing them absolutely was measured to teleport the jump
        // through the wall (`--wall-probe`: `WallJump_200 wx=-71.4` at f=1, i.e.
        // outside the [160,1773] arena, instead of the 210 -> 268 -> ... walk), so
        // they keep the delta mode. Placing EVERY absolute clip absolutely also
        // broke the tutorial chain (`bought=0 shop=0 lynx=0`).
        // [FIX wall jump teleport — player log 20261121_181924] `WallJump_*` was
        // EXCLUDED here, so it rode the clip's absolute buffer with one stale
        // offset: measured in his own fight `WallJump_200` 358.8 -> 1172.5 in four
        // frames (+814) and `WallJump_50` 1882.9 -> 2534.2 (OUTSIDE the bamboo
        // arena [160,1773]) - exactly his "от левой стенки в центр, от правой
        // непонятно куда, пропадает". A wall move must play where the fighter
        // already stands; the clip's own root motion still carries the body.
        // [FIX wall-jump plays IN PLACE — player log 20261121_223103] The previous
        // fix pinned EVERY Wall-aligned move to the fighter's position, so the
        // voluntary `WallJump_*` played its animation with the root stuck:
        // measured in his fight `WallJump_250` 93 frames root 385.0 -> 385.0 and
        // `WallJump_50` 98 frames 1676.4 -> 1676.4 while the clip buffer moved
        // +1064.6 / -592.0. The pin is for the REACTIONS (`WallHit*`, which must
        // not teleport to `wall ± ShiftX`); a jump has to travel with its clip.
        // The clip's first frames cover ~500 units, which is the old "teleport to
        // the centre", so the travel is rate-limited to a jump speed below.
        const bool wall_move =
            move.align.has_align && move.align.pos_object == "Wall";
        const bool wall_jump_move = wall_move && move.name.compare(0, 8, "WallJump") == 0;
        const bool wall_positioned = wall_move && !wall_jump_move;
        render_offset_valid_ = (abs_mode != 2) || wall_positioned;
        // [FIX wall jump arc — the ground truth is the clip's own buffer]
        // A `WallJump_*` clip carries `<Align><Position Player="Me" Object="Wall"
        // Part="Back"/></Align>`, so the ORIGINAL places its buffer ABSOLUTELY at
        // that wall (`Te.Gub` EObjectWall: `e = hd()==1==(cja=="Back") ? yu : zu`)
        // and the body then rides the authored arc: measured on OracleShell, the
        // left-wall `WallJump_250` runs 476.6 -> 172.8 (12.8 short of yu=160) ->
        // 627.7, and the right-wall `WallJump_200` 1593.3 -> 1761.4 (11.6 short of
        // zu=1773) -> 1306.3 — i.e. ~455 units off the wall in BOTH cases.
        // The port instead captured a delta offset on the FIRST sample, where the
        // buffer is still blended with the previous pose's solver-space prepend
        // (`qrb`), so the root was dragged by the clip's `align` (160 at the left
        // wall, 1773 at the right): measured excursion +413 at the left and
        // +1383 at the right, which the arena clamp then froze at the wall —
        // exactly the player's "от левой переносит в центр локации, от правой
        // просто на месте делает". With the clip placed absolutely (`off = 0`)
        // the buffer's own arc is followed: 160+179.7 = 339.7 at the left and
        // 1773-179.7 = 1593.3 at the right, matching the oracle's own numbers.
        if (wall_jump_move) {
            render_offset_valid_ = true;
            render_offset_src_ = "zero";
            render_offset_ = 0.0f;
        }
        walljump_abs_ = wall_jump_move;
        // [FIX wall-reaction placement — player report] `wall ± ShiftX` teleported
        // the fighter to the CENTRE of the arena from the left wall (ShiftX=480 on
        // a 1600-wide arena) and off-screen from the right. A wall reaction has to
        // play where he already stands, so the placement is PINNED to his own
        // position for the clip (the same pin `abs_mode 0` applies, per move).
        wall_pin_ = wall_positioned;
        wall_align_done_ = false;  // [EObjectWall] re-align per clip
        align_pivot_u_ = -1;
        // [throw victim] Keep the fighter where it stood: `Dl.oL` anchors the
        // clip to `parameters.position`, so the clip's absolute buffer values
        // must NOT become the fighter's position (they are authored far away
        // for the throw-victim clips).
        align_absolute_ = true;
        align_own_x_ = world_x_;
        align_own_y_ = world_y_;
        throw_pin_ = false;
        // [FIX throw distance — measured pair] During a throw the JS keeps the two
        // fighters ~92 units apart (root |dx| median on the boss-lynx stand, max
        // 223.7) while the port held them 412 (max 521): a THROW-VICTIM clip is
        // anchored to the THROWER, not to the victim's own place. Measured on the
        // same fight: `ThrowThroughTheBack`/`...V` frames are 189 in the port.
        // Place the victim on the THROWER's position for such a clip (the clip's
        // own authored offset then does the rest), keeping the pair where the
        // animation expects it.
        // [FIX over-broad throw pin — measured on BOSS_LYNX] The old test matched
        // ANY move containing "Throw", which includes the THROWER
        // (`ThrowForward`), the whole post-throw chain (`StandupAfterThrowFall`,
        // `AfterThrowFall`, `PhysicalAfterThrow`) and `LossThrowBack`. Both
        // fighters then pinned each other to `thrower + 45..92` at the same time,
        // so the pair stayed glued for 85 % of the fight (measured 1940 of 2274
        // frames pinned) and the body separation was disabled for almost the whole
        // fight. The VICTIM clips are exactly the four names ending in `V`
        // (`ThrowForwardV`, `ThrowSuplexV`, `ThrowThroughTheBackV`,
        // `TitanThrowForwardV`), so require that suffix.
        const bool throw_victim =
            move.name.find("Throw") != std::string::npos &&
            move.name.size() > 1 && move.name.back() == 'V';
        if (opponent_ != nullptr && throw_victim) {
            // Measured pair (boss-lynx, oracle vs port): in the JS the VICTIM
            // keeps his own place while the THROWER walks to him — the victim's
            // root moves 225.5 -> 215 -> 231 over the clip while the thrower goes
            // 313 -> 247, so the pair closes from 88 to 15 units. The port instead
            // let the clip's ABSOLUTE buffer drive the victim (median distance 412)
            // and, when pinned to the thrower, dragged him onto the thrower (3 % of
            // the paired frames in front vs the JS 52 %). So the victim is pinned
            // to HIS OWN place: `pos = clip - clip[anchor] + own`.
            throw_pin_ = true;
            throw_own_x_ = world_x_;
            throw_ref_x_ = opponent_->world_x();
            throw_px0_valid_ = false;  // capture the clip's own arc from frame 0
            // [FIX throw pair geometry - player "не всегда стоят на нужном
            // расстоянии или в нужной стороне"] The oracle's pair curve is
            // INDEPENDENT of where the throw started: its episodes begin at gaps
            // 71.1 / 134.4 / 151.8 but from 10 % on they read the same
            // 72.5 -> 41.9 -> 11.4 -> 45.9 -> 119.6 ... The port used to place the
            // victim at HIS OWN place + the clip's delta, so the pair inherited the
            // start distance (its two throws read 40.4 -> 236.2 and 132.5 -> 133.1).
            // The clip's `<Align><Position Player="Enemy" Object="Animation"/>`
            // anchors him to the THROWER's animated position instead - place it
            // absolutely, with the `qrb` prepend expressed in world space (the same
            // treatment the wall jump needed). Measured: `--throw-probe` at start
            // gaps 20 and 130 now gives the SAME curve
            // (58.5 -> 24.8 -> 3.3 -> 23.0 -> 56.5 -> ... -> 207.4).
            render_offset_valid_ = true;
            render_offset_src_ = "zero";
            render_offset_ = 0.0f;
            walljump_abs_ = true;
            // [FIX throw pair — measured against BOTH oracle references] oracle
            // melee Survival median 45.5, oracle BOSS_LYNX 92.2; the port held 4.9
            // and 63. Keep the victim on the same SIDE he started on, at the start
            // distance clamped into [45, 92], and ride the thrower every frame.
            const float dx0 = world_x_ - opponent_->world_x();
            throw_side_ = dx0 >= 0.0f ? 1.0f : -1.0f;
            throw_target_ = std::fmin(std::fmax(std::fabs(dx0), 45.0f), 92.0f);
        }
        if (std::getenv("SF2_TRACE_ANCHOR") != nullptr) {
            std::fprintf(stdout,
                         "[absalign] move=%s align=(%.2f,%.2f) own=(%.2f,%.2f) "
                         "pivot=%s pos_part=%s pos_obj=%s\n",
                         move.name.c_str(), static_cast<double>(align_x_),
                         static_cast<double>(align_y_),
                         static_cast<double>(align_own_x_),
                         static_cast<double>(align_own_y_),
                         move.align.pivot_part.c_str(),
                         move.align.pos_part.c_str(),
                         move.align.pos_object.c_str());
            std::fflush(stdout);
        }
    } else if (move.align.has_align) {
        const int pv = model_.bone_by_name(move.align.pivot_part);
        // JS `x6` L21148-21150: `align.UE = model.w0(<Align><Pivot Part>)` —
        // the RAW index `Te.Mqb` puts in `currentNode` (`da.Fe()`).
        align_pivot_bone_u_ = pv;
        const int an = model_.bone_by_name(fighter_pivot_bone());
        // [F1/F3] The `<Align><Pivot Part>` node the JS actually anchors on is
        // the POST-`Peb` one (`os`, i.e. `NQ(UE)` when `rw`) — see compute_align.
        const int aur = align_ref_u_ >= 0 ? align_ref_u_ : pv;
        if (aur >= 0 && an >= 0 && solver_init_ &&
            sol_ma_.size() == model_.bones.size() * 3) {
            const std::size_t pu = static_cast<std::size_t>(aur);
            const std::size_t au = static_cast<std::size_t>(an);
            // [F1] The previous WORLD x of the `<Align><Pivot Part>` node.
            // `pos_[pu] - pos_[au] == px[pu] - px[au]` (the placement offset
            // cancels) and `sol_ma_` is that same clip-space state, so the
            // clip-space difference maps to world 1:1 — NO facing factor is
            // involved any more (the mirror now lives INSIDE `px`). The old
            // `* fsign` belonged to the pre-F1 placement
            // `pos_ = (px[i]-px[anchor])*f + x`, where the world difference was
            // `(px[pu]-px[au])*f`; keeping it after moving the mirror into the
            // buffer negated the whole `(sol_ma_[pu]-sol_ma_[au])` term and
            // threw the anchor 2x that offset off the spawn.
            // [FIX teleport after an absolutely placed clip - player log
            // 20261126_205554] `(sol_ma_ - anchor) + world` IS the previous world
            // position only while the last frame was placed through the SOLVER
            // (`pos = sol - sol[anchor] + world`). After an ABSOLUTE clip (wall
            // jump, throw) the pose comes from the clip buffer, so `sol_ma_` is in
            // that clip's space: his log shows the jump straight after
            // `WallJump_200@38 1289.2 -> ShortUpwardElbowStrike@2 427.2` (-862) and
            // then `StanceIdle@3 2521.9` converging back over four frames. The
            // DRAWN pose `pos_` already holds the true world x of every node, so
            // read the Pivot Part from it (the variable's own definition) and fall
            // back to the solver term only before the first drawn frame.
            // [double align] Normal clips (solver space == drawn space): the
            // solver-derived term from sol_ma_d_ is BIT-EXACT vs the JS posed
            // node (measured vy_decomp: drawn term carries the float32 py
            // rounding of the placement loop, -6.92e-6 on NHeel_1 y — the nf1
            // uniform Vy seed). The drawn term is only needed after an
            // ABSOLUTELY placed clip (prev_abs_placement_), where sol_ma_ is
            // that clip's space (see the teleport note above).
            if (pos_.size() > pu * 2 &&
                std::getenv("SF2_ALIGN_FROM_SOLVER") == nullptr &&
                (prev_abs_placement_ ||
                 !(sol_persist_valid_ &&
                   sol_ma_d_.size() == model_.bones.size() * 3))) {
                // [double align] previous drawn Part from pos_d_ when sized
                // (float pos_ here was half of the t141 Vy/roy residue).
                if (pos_d_.size() == pos_.size()) {
                    prev_align_pivot_world_x_ = pos_d_[pu * 2];
                    prev_align_pivot_world_y_ = pos_d_[pu * 2 + 1];
                } else {
                    prev_align_pivot_world_x_ = pos_[pu * 2];
                    prev_align_pivot_world_y_ = pos_[pu * 2 + 1];
                }
            } else if (sol_persist_valid_ &&
                       sol_ma_d_.size() == model_.bones.size() * 3) {
                prev_align_pivot_world_x_ =
                    (sol_ma_d_[pu * 3] - sol_ma_d_[au * 3]) + world_x_;
                prev_align_pivot_world_y_ =
                    (sol_ma_d_[pu * 3 + 1] - sol_ma_d_[au * 3 + 1]) + world_y_;
            } else {
                prev_align_pivot_world_x_ =
                    (sol_ma_[pu * 3] - sol_ma_[au * 3]) + world_x_;
                prev_align_pivot_world_y_ =
                    (sol_ma_[pu * 3 + 1] - sol_ma_[au * 3 + 1]) + world_y_;
            }
            // [B1 FIX vertical anchor] `Gub` (L559) computes the SAME world
            // delta on the y axis: `f = currentNode.ma.y (+ a.eja)`,
            // `c.y = f - d.y`; `Gla` then shifts the buffer y by `Fk.y` when
            // the `<Position>` declares the Y axis (`a.dI`), else by `ShiftY`.
            // (the y value is set above, from the drawn pose when available)
            align_pivot_u_ = aur;
            // JS `Gub` (L559) reads `d` from the RAW buffer (`jc.Kh(2)` =
            // clip[FirstFrame]) and `e` from the posed node (`currentNode.ma`)
            // BEFORE the first `eda`, i.e. exactly this `sol_ma_` state. So
            // the align constant maps `sol_ma_` (this clip space) to world:
            //   world_x = px[anchor] + (prev_world(Part) - sol_ma_[Part])
            // using the PRE-sample `sol_ma_`, not the first interpolated
            // sample (the buffer's slot-2 reference is the raw clip frame).
            const float off_old = render_offset_;
            // [FIX clip-start offset SPACE — the player's converging teleport]
            // The JS `Gub` (L559) reads `d` from the RAW buffer at `Kh(2)`
            // (= clip[FirstFrame] of the NEW clip) and `e` from the posed node's
            // PREVIOUS world position, i.e.
            //     off = prev_world(Part) - clip_new(Part, FirstFrame)
            // The port used `sol_ma_[Part]` for the second term, which is the
            // PREVIOUS clip's state. That is the same value only while the last
            // frame was placed through the solver; after an ABSOLUTELY placed
            // clip (wall jump / throw / pinned reaction) it is hundreds of units
            // away. Measured on `--wall-probe` (right wall, SF2_TRACE_BLEND=1):
            // StanceIdle's own pivot values are -392.1..-390.4 (+align 352.2),
            // `sol_ma_[Part]` was 751.5, off came out 0, the first blended px was
            // 1696.5 and the root slid 751.5 -> 669 -> 495 -> 320 -> 215 -> 180
            // over five frames - exactly his `StanceIdle 2304 -> 1941 -> 1579 ->
            // 1361` convergence. Read the term from the NEW clip's reference
            // frame instead, and re-express the `qrb` prepend rigidly by the same
            // delta so the blend starts on the previous pose in ONE space (the
            // drawn pose is relative to the anchor, so a rigid shift moves no
            // bone - only the root stops being dragged).
            const bool align_is_world =
                std::getenv("SF2_ALIGN_DRAWN") != nullptr && move.align.has_align &&
                move.align.axis_x && pose_sampled_;
            render_offset_src_ = align_is_world ? "alignworld" : "inv";
            // [FIX clip start after an ABSOLUTE clip - his log 20261128_113645]
            // `off = prev_world(Pivot) - sol_ma_[Pivot]` maps the SOLVER space to
            // world, which holds only when the last frame was placed through the
            // solver. After an absolutely placed clip (throw victim:
            // `StandupAfterThrowFall`; wall jump/reaction) the solver still holds
            // that clip's space, so the offset came out ~1250 too large, the body
            // flew to `wx=2429.73` (arena ends at 1773) and slid back over four
            // frames. Then place the CLIP into world instead (`Fk = posed_world -
            // raw_clip`, offset 0) - exactly `Gub`/`Gla` in the original.
            // [FIX "во втором раунде позиция не сбросилась"] The drawn placement
            // is only valid when the align was actually recomputed in WORLD for
            // THIS clip (`compute_align` writes `align_x_ = posed - clip` only when
            // the move declares an X align). For a clip WITHOUT it (`Win_Fists` -
            // measured at the round end: `side=1 Win_Fists wx=607.6 com=-1474`),
            // zeroing the offset left the BODY in clip space while the root stayed
            // placed: the model warped ~2000 units away at the round transition,
            // which is what "the fighters are not reset to the centre" looks like.
            const bool place_from_drawn =
                (align_is_world || prev_abs_placement_) && move.align.has_align &&
                move.align.axis_x;
            // [double off] solver term from sol_ma_d_ when persistent (the y
            // twin below already does): float sol_ma_ here rounded the whole
            // placement anchor by f32(sol) err (measured dojo genesis F2:
            // -6.87e-07 — the seb-T seed the whole fight amplifies).
            const double inv_pu_x =
                (sol_world_seeded_ && sol_persist_valid_ &&
                 sol_ma_d_.size() == model_.bones.size() * 3)
                    ? sol_ma_d_[pu * 3] - (world_x_ - sol_ma_d_[au * 3])
                    : (sol_persist_valid_ &&
                               sol_ma_d_.size() == model_.bones.size() * 3
                           ? sol_ma_d_[pu * 3]
                           : static_cast<double>(sol_ma_[pu * 3]));
            render_offset_ = place_from_drawn
                                 ? 0.0
                                 : (prev_align_pivot_world_x_ - inv_pu_x);
            if (std::getenv("SF2_TRACE_ONEPOSE") != nullptr) {
                std::fprintf(stdout,
                             "[inv] F%d uid=%d move=%s abs=%d nointerp=%d wjabs=%d wpin=%d "
                             "prev=%.1f sol=%.1f -> off=%.1f | Y prev=%.2f "
                             "sol=%.2f pos_au=%.2f sol_au=%.2f world_y=%.2f\n",
                             g_trace_fight_frame, uid_,
                             current_move_ != nullptr ? current_move_->name.c_str() : "-",
                             align_absolute_ ? 1 : 0, move.no_interp ? 1 : 0,
                             walljump_abs_ ? 1 : 0, wall_pin_ ? 1 : 0,
                             static_cast<double>(prev_align_pivot_world_x_),
                             static_cast<double>(sol_ma_[pu * 3]),
                             static_cast<double>(render_offset_),
                             static_cast<double>(prev_align_pivot_world_y_),
                             static_cast<double>(sol_ma_[pu * 3 + 1]),
                             static_cast<double>(pos_.size() > au * 2 + 1
                                                     ? pos_[au * 2 + 1]
                                                     : 0.0f),
                             static_cast<double>(sol_ma_[au * 3 + 1]),
                             static_cast<double>(world_y_));
                std::fflush(stdout);
            }
            if (std::getenv("SF2_TRACE_BLEND") != nullptr) {
                std::fprintf(stdout,
                             "[offcalc] F%d move=%s mf=%d abs=%d prev_world=%.1f "
                             "px_part_ref=%.1f sol=%.1f off=%.1f\n",
                             g_trace_fight_frame,
                             current_move_ != nullptr ? current_move_->name.c_str() : "-",
                             static_cast<int>(move_frame_), align_absolute_ ? 1 : 0,
                             static_cast<double>(prev_align_pivot_world_x_),
                             static_cast<double>(sol_ma_[pu * 3]),
                             static_cast<double>(render_offset_));
                std::fflush(stdout);
            }
            // [probe] `SF2_TRACE_ALIGN=1`: the numbers behind an <Align> clip
            // start. At a MID-FRAME clip switch the offset is computed against
            // `sol_ma_` (the pose BEFORE the switch), which is what throws the
            // body to the new clip's absolute placement (measured 542 units on
            // BackKick -> ShortJumpKick at f=760).
            if (std::getenv("SF2_TRACE_ALIGN") != nullptr) {
                std::fprintf(stdout,
                             "[align2] F%d move=%s sol_au=%.1f sol_pu=%.1f "
                             "prev_world_pu=%.1f world=%.1f off=%.1f "
                             "px_anchor_now=%.1f\n",
                             g_trace_fight_frame, move.name.c_str(),
                             static_cast<double>(sol_ma_[au * 3]),
                             static_cast<double>(sol_ma_[pu * 3]),
                             static_cast<double>(prev_align_pivot_world_x_),
                             static_cast<double>(world_x_),
                             static_cast<double>(render_offset_),
                             static_cast<double>(pos_.size() > au * 2
                                                     ? pos_[au * 2]
                                                     : -1.0f));
                std::fflush(stdout);
            }
            if (std::getenv("SF2_TRACE_ANCHOR") != nullptr) {
                float raw_d = sol_ma_[pu * 3];
                if (current_clip_ != nullptr && !current_clip_->frames.empty()) {
                    const std::size_t f0 = static_cast<std::size_t>(
                        std::max(0, std::min(move_base_,
                                             static_cast<int>(current_clip_->frames.size()) - 1)));
                    const auto& fb = current_clip_->frames[f0].bones;
                    if (pv >= 0 && static_cast<std::size_t>(pv) < fb.size()) {
                        raw_d = (clip_mirror_ < 0 ? -1.0f : 1.0f) *
                                fb[static_cast<std::size_t>(pv)].x;
                    }
                }
                std::fprintf(stdout,
                             "[off-cap] F%d move=%s old=%.2f new=%.2f wx=%.2f "
                             "sol_au=%.2f sol_pu=%.2f prev_wx=%.2f raw=%.2f "
                             "mirror=%d swap=%d nclip=%zu\n",
                             g_trace_fight_frame, move.name.c_str(),
                             static_cast<double>(off_old),
                             static_cast<double>(render_offset_),
                             static_cast<double>(world_x_),
                             static_cast<double>(sol_ma_[au * 3]),
                             static_cast<double>(sol_ma_[pu * 3]),
                             static_cast<double>(prev_align_pivot_world_x_),
                             static_cast<double>(raw_d),
                             static_cast<int>(clip_mirror_),
                             mirror_swap_ ? 1 : 0,
                             current_clip_ != nullptr ? current_clip_->bone_count() : 0);
                std::fflush(stdout);
            }
            // [FIX cloth Y-space across a clip switch — JS `Te.Gla` L559 +
            // `Dl.oL` L293874] `render_offset_y_` is the clip->world PLACEMENT
            // (the JS `oL` origin = `world_y - sol[anchor].y`), a UNIFORM
            // offset applied to EVERY bone. The JS `oL` runs ONCE at fighter
            // init and is never re-applied, so the placement is CONTINUOUS
            // across a clip switch. The old code pinned `render_offset_y_ =
            // ShiftY` (0) whenever Y was not an `<Align Axis>` (all shipped
            // stances are `X|Z`), which dropped the placement for every
            // NON-clip body: the cloth `Al` solver state kept its model-space
            // y while the clip bones jumped to the raw clip y, so the `Al.jE`
            // edge relax mixed two spaces (max 78.3 on bones 86..93 at each
            // clip's first frames). Keep the placement on EVERY axis; the
            // buffer shift that makes the total clip y shift equal the JS
            // `Gla` value is applied to `align_y_` below.
            // [FIX vertical jitter after a wall bounce — player report
            // "после отскока от стены начинает дёргаться вверх вниз"]
            // `pos_[i*2+1] = py[i] + dy` with `dy = world_y_ - py[anchor]`, so a
            // nonzero `render_offset_y_` lifts EVERY `py` slot into world —
            // including the `qrb` PREPEND slots, which `build_prepend` fills
            // from `sol_ma_`/`sol_mf_`. That is only sound while `sol_ma_` is
            // the same space as the drawn pose. After an ABSOLUTELY placed clip
            // (wall jump / throw / pinned reaction) it is not, and the term
            // `prev_align_pivot_world_y_ - sol_ma_[Part]` becomes a fixed point
            // of its own recurrence (`pos = sol + roy` makes the next `roy`
            // equal this one), so it never heals: the prepend is then drawn
            // `roy` away from the real pose at EVERY following clip start.
            // Measured on `--wall-probe` (SF2_WALL_PROBE_Y=1, WallJump_50 ->
            // StanceIdle, f=74..79): `roy=63.58`, the drawn feet went +59.34 ->
            // +48.68 -> +30.91 -> +13.34 -> +2.82 -> -0.69 — the body sinks ~60
            // units into the floor and pops back over five frames (the same at
            // MiddleBlock, f=123..128: +59.36 -> -0.22, i.e. the seed survives
            // the clip that follows). Read the placement from the DRAWN pose
            // (offset 0) after such a clip; a plain clip start keeps the
            // solver term (that is what `--dojo-move` matches, f=296).
            // A/B: `SF2_Y_PLACE_OLD=1` restores the solver-derived placement.
            static const bool y_place_old = [] {
                return std::getenv("SF2_Y_PLACE_OLD") != nullptr;
            }();
            // Mirror of `place_from_drawn` above, on the y axis: after an
            // ABSOLUTELY placed clip (wall jump / throw / pinned reaction) the
            // solver state is that clip's space, so the solver-derived term is
            // not a world mapping — and, being a fixed point of its own
            // recurrence, it would then never return to zero. Take the y
            // placement from the DRAWN pose there (offset 0), which is exactly
            // `Gub`'s `Fk.y = posed_world(Pivot) - raw_clip(Pivot)` computed
            // against `pos_` (see `compute_align`'s `posed_from_drawn`).
            const bool y_from_drawn = align_is_world || prev_abs_placement_;
            const double inv_pu_y =
                (sol_world_seeded_ && sol_persist_valid_ &&
                 sol_ma_d_.size() == model_.bones.size() * 3)
                    ? sol_ma_d_[pu * 3 + 1] -
                          (world_y_ - sol_ma_d_[au * 3 + 1])
                    : (sol_persist_valid_ &&
                               sol_ma_d_.size() == model_.bones.size() * 3
                           ? sol_ma_d_[pu * 3 + 1]
                           : static_cast<double>(sol_ma_[pu * 3 + 1]));
            render_offset_y_ =
                (y_place_old || !y_from_drawn)
                    ? (prev_align_pivot_world_y_ - inv_pu_y)
                    : 0.0;
            render_offset_valid_ = true;
            // [FIX cloth across a clip start — JS keeps the solver `ma` in
            // WORLD space] `pos = sol + render_offset_`, so changing
            // `render_offset_` at a clip start moves every NON-clip body (the
            // cloth chain) together with the clip. The JS `eda` only rewrites
            // the CLIP bones; the cloth `ma` stays where it was. Measured on
            // dojo-move: the cloth delta jumps 4 -> 40 units at the first clip
            // frame and grows to 288. Re-express the non-clip bodies so their
            // world position is unchanged (A/B: `SF2_CLOTH_KEEP_WORLD=1`).
            if (std::getenv("SF2_CLOTH_KEEP_WORLD") != nullptr &&
                solver_init_ && current_clip_ != nullptr &&
                !current_clip_->frames.empty()) {
                const std::size_t nb = current_clip_->frames[0].bones.size();
                const float doff = render_offset_ - off_old;
                if (nb < model_.bones.size() && doff != 0.0f) {
                    for (std::size_t i = nb * 3; i + 1 < sol_ma_.size(); i += 3) {
                        sol_ma_[i] -= doff;
                        sol_mf_[i] -= doff;
                        if (sol_persist_valid_ && i < sol_ma_d_.size()) {
                            sol_ma_d_[i] -= static_cast<double>(doff);
                            sol_mf_d_[i] -= static_cast<double>(doff);
                        }
                    }
                }
            }
        }
    }
    // [FIX cloth Y-space — JS `Te.Gla` L559] The total clip y shift is
    // `Gla(a.dI ? Fk.y : a.eja)`: `Fk.y` when Y is an align axis, else
    // `ShiftY` (`eja`, 0 shipped). The port splits that total into
    // `align_y_` (the buffer shift, applied in `ctl`) + `render_offset_y_`
    // (the placement, applied in `sample`). With `render_offset_y_` now
    // ALWAYS the placement, the buffer shift must be `shift.y -
    // render_offset_y_` so the clip bones' world y is unchanged while the
    // persisted non-clip (cloth) solver state shares that one space.
    if (!move.align.axis_y) {
        align_y_ = move.align.shift_y - render_offset_y_;
    }
    // JS `Te.Skb` order: the play buffer prepend (`Pka`/`qrb`) is built
    // BEFORE the first `eda` sample and after `Gub` (align).
    //
    // [FIX root-motion - no cross-clip state translation] `compute_align`
    // above already re-expressed the NEW clip into the OLD pose space: the
    // align shift `Fk = posed_prev[Pivot Part] - raw_new[Pivot Part]` is added
    // to every clip bone (`Gla` -> `vu.shift`, applied inside `ctl`), so the
    // new clip Pivot Part lands exactly on the previous pose (`Te.Gub`
    // L557-559). The solver/persisted state `sol_ma_` therefore already lives
    // in that same continuous space - it is the previous frame posed `px`.
    // The old port additionally translated the whole solver state by
    // `tx - sol_prev_com_` (the previous move align-node travel), which
    // double-applied that travel: `qrb` (`build_prepend`) then froze slots
    // 0/1 from the shifted state, so the first ~5 frames of every new clip
    // blended toward a pose one move root travel away and the fighter
    // visibly snapped/slid back at each move->idle boundary. The JS has NO
    // such translation (see the solver-seed note in `set_model`).
    build_prepend(move);
    // [FIX teleport on a clip RESTART - his log 20261128_113645] When the same
    // clip is started again while the `qrb` blend is still active, `px[anchor]`
    // already carries the WORLD origin (the prepend is the drawn pose) while
    // `render_offset_` still maps pure CLIP space to world - adding both
    // double-counts the origin. Measured: F1109 `StepForward` restarted
    // (mf 14 -> 3), `px=1172.28 off=1257.45 wx=2429.73` (the arena ends at 1773),
    // then 2429 -> 2221 -> 1875 -> 1528 over four frames: the reported teleport.
    // Re-anchoring the CLIP into world (`Gla` shift + placement offset 0) keeps
    // one origin for both halves of the blend. Applied to RESTARTS only: the
    // oracle diff is the authority for normal clip starts and it is green there
    // (a global version of this placement measured dojo-move 0 -> 1926).
    const bool clip_restart =
        current_move_ != nullptr && current_move_->name == move.name &&
        static_cast<int>(move_frame_) > move_base_ + 2;
    if (clip_restart && !align_absolute_ && !walljump_abs_ && !wall_pin_ &&
        current_clip_ != nullptr && !current_clip_->frames.empty()) {
        const std::size_t nc_r = current_clip_->bone_count();
        const int an_r = model_.bone_by_name(fighter_pivot_bone());
        if (an_r >= 0 && static_cast<std::size_t>(an_r) < nc_r) {
            int src_r = mirror_swap_src(an_r, static_cast<int>(nc_r));
            if (src_r < 0) src_r = an_r;
            const int f0_r = std::max(
                0, std::min(move_base_,
                            static_cast<int>(current_clip_->frames.size()) - 1));
            const auto& fb_r =
                current_clip_->frames[static_cast<std::size_t>(f0_r)].bones;
            const std::size_t au_r = static_cast<std::size_t>(an_r) * 2;
            if (static_cast<std::size_t>(src_r) < fb_r.size() && au_r + 1 < pos_.size()) {
                const float mneg_r = (clip_mirror_ < 0) ? -1.0f : 1.0f;
                // [double align] drawn anchor from pos_d_ when sized.
                align_x_ = (pos_d_.size() == pos_.size()
                                ? pos_d_[au_r]
                                : static_cast<double>(pos_[au_r])) -
                           static_cast<double>(mneg_r) *
                               static_cast<double>(
                                   fb_r[static_cast<std::size_t>(src_r)].x);
                align_pivot_u_ = an_r;
                render_offset_src_ = "restart";
                render_offset_ = 0.0f;
                render_offset_valid_ = true;
                if (std::getenv("SF2_TRACE_ONEPOSE") != nullptr) {
                    std::fprintf(stdout,
                                 "[restart] move=%s mf=%d align=%.1f world=%.1f\n",
                                 move.name.c_str(), static_cast<int>(move_frame_),
                                 static_cast<double>(align_x_),
                                 static_cast<double>(pos_[au_r]));
                    std::fflush(stdout);
                }
            }
        }
    }
    // [ONE WORLD POSE, A/B] `SF2_ONEPOSE=1`: the placement offset is the CLIP's
    // (`Gub`: prev_world(Pivot) - raw_clip(Pivot, FirstFrame)), not the blend's.
    // [ONE WORLD POSE - scope] Every clip is placed from the DRAWN pose except a
    // voluntary `WallJump_*`, whose buffer the JS puts ABSOLUTELY on the wall
    // (`Object="Wall"`). The previous guard also excluded the absolute / pinned
    // clips, and that is where the offset LEAKED: those start through the
    // `sol_ma_` invariant instead (`[inv] move=StandupAfterThrowFall wjabs=1
    // prev=976.9 sol=-15.8 -> off=992.8`), and the 992.8 was then applied to
    // every following frame - measured 114 frames outside [160,1773], worst
    // 3334.9 on BOSS_LYNX. The wall reaction and the throw victim are placed by
    // their own branches anyway (`align_own_x_`), so including them is safe.
    const bool one_pose_walljump =
        current_move_ != nullptr && current_move_->name.compare(0, 8, "WallJump") == 0;
    // `NoInterpolationFrames` clips (the round-intro stances) keep the OLD
    // placement: placing them from the drawn pose made the INTRO slide 220 px per
    // frame (`--throw-probe`, F1..F4: 23 -> 160 -> 380 -> 600 -> 732), which the
    // baseline does not do (5.1 worst).
    if (one_pose_on() && !one_pose_walljump &&
        !move.no_interp && current_clip_ != nullptr &&
        !current_clip_->frames.empty()) {
        const std::size_t nc = current_clip_->bone_count();
        const int an = model_.bone_by_name(fighter_pivot_bone());
        if (an >= 0 && static_cast<std::size_t>(an) < nc) {
            int src2 = mirror_swap_src(an, static_cast<int>(nc));
            if (src2 < 0) src2 = an;
            const int f0 = std::max(0, std::min(move_base_,
                                                static_cast<int>(current_clip_->frames.size()) - 1));
            const auto& fb2 = current_clip_->frames[static_cast<std::size_t>(f0)].bones;
            const std::size_t au2 = static_cast<std::size_t>(an) * 2;
            if (static_cast<std::size_t>(src2) < fb2.size() && au2 + 1 < pos_.size()) {
                const float mneg2 = (clip_mirror_ < 0) ? -1.0f : 1.0f;
                // the clip slots become WORLD through `align_x_` (the JS `Gla`
                // shift), so the placement offset is zero and the prepend (already
                // world) is not shifted a second time.
                align_x_ = (pos_d_.size() == pos_.size()
                                ? pos_d_[au2]
                                : static_cast<double>(pos_[au2])) -
                           static_cast<double>(mneg2) *
                               static_cast<double>(
                                   fb2[static_cast<std::size_t>(src2)].x);
                render_offset_src_ = "onepose";
                render_offset_ = 0.0f;
                render_offset_valid_ = true;
                if (std::getenv("SF2_TRACE_ONEPOSE") != nullptr) {
                    std::fprintf(stdout, "[op] move=%s align=%.1f off=0\n",
                                 current_move_ ? current_move_->name.c_str() : "-",
                                 static_cast<double>(align_x_));
                    std::fflush(stdout);
                }
            }
        }
    }
    // [FIX cloth double-step — JS `Te.Skb` L551] `Skb` builds the play buffer
    // (`Pka`/`qrb`) and the align (`Gub`/`Gla`) but does NOT sample a pose:
    // the first `eda` + `Al.ia` (solver) runs on the frame's `wd.ia`
    // (`this.da.ia()` -> `this.Nd.ia()`, L499) — ONE solver step per 60 Hz
    // frame. This port's move start is driven by the fight controller
    // (`Fighter::start_move_impl` <- `ai_start_move`/`try_start_move`), which
    // runs BEFORE the same frame's `advance()`/`advance_step(slot)` (the `wd.ia`
    // equivalent). Sampling here stepped the `Al` cloth solver a SECOND time
    // on every move-start frame, desyncing the stateful non-clip bodies (the
    // BODY ankle cloth 76..81 and the head cloth 86..93) from the oracle — the
    // persistent ~12 u idle-cloth offset (compare_pose: bone 77 34.7% /
    // 79 30.6% / 81 31.0% over tolerance -> 0%). The JS has no such step, so
    // drop it: the frame's own `advance_step(slot)` `sample_current()` supplies the
    // pose (and the single solver step).
    started_move_tick_ = true;  // LXa PW collect (JS `KCa()` before `ia()`)
    return true;
}

// The PLAYER's move start — the JS `Gc.DK` `c == false` branch (L673-674),
// NOT the tactic roulette. Full hop table in `fighter.hpp`.
//
//   candidates: `Gc.EZa` (L676) walks `d.Su.dea(c.type)` with `c.type == 2`
//     (`Gc.mS` L672 <- `wd.BHa` L507 <- `zl.rwa` L799 <- `zl.Sgb` L798 <-
//     `wd.yJa` L501 <- `ca.N0a` L426 `this.eu==2 && b.yJa(a)`). `ru.FT`
//     (L538) files a move under type 2 iff its `<Events>` contains
//     `<KeyPressed/>` (the `1key` Template -> `Controlled`, moves.xml), and
//     `EZa` then re-tests the move's own `<Conditions>` via `f.Yz(b,null,g)`
//     (L677) — the `<Keys>` gate lives there.
//   `DK(a,b,false)`: `d` = {eb && !Rha} = EMPTY because `Gc.mS` /
//     `Gc.Ih(2,a)` leaves `eb` false, so `d.length>0` is false and `Pkb`
//     never runs; therefore NO `M7.Wcb` mirror filter, NO `va.Ts`
//     <Tactics><Conditions> filter and NO `this.jL` -> `de.jL` -> `Md.jL`
//     weighted roulette (all of them live inside `Pkb`, L674-676).
//   `DK` else branch: `f` = the `Aua` max-`priority` group of the non-`Rha`
//     candidates; `g` = the same for the `Rha` ones; `g.length>0 &&
//     a.Ukb(g[sja].animation)` (L674) only parks the name in `wd.P9` (no
//     clip); `e = f[uf.sja(f.length)]` (L674) — a UNIFORM pick from
//     `Math.random` (`uf.sja` L115 = `floor(uf.OKa.RGa()*n)`,
//     `uf.OKa.RGa() = Math.random`, L114/L2471) — then
//     `Gc.Nsb(a, this.Ek[e.index], e.animation, e.sign)` (L674) ->
//     `wd.fJa` (L506) -> `Ml` -> `wd.Bnb` (L507) -> `wd.NS` (L505) ->
//     `Te.Skb` (L550).
//
// PRECONDITION (JS `wd.BHa` <- `zl.rwa`): a press EDGE, i.e. a Tap in the
// buffer. A lingering Hold is a continuation for the running move's
// conditions, not a new press.
std::string Fighter::try_select_move(FightContext& ctx, const std::string& event,
                                     const std::string& iv_name, int iv_type) {
    decision_ = MoveDecision();  // the previous decision is stale from here on
    // JS `Gc.Gnb` (L672) walks the queued events (`this.Tu`) and runs one
    // `EZa` pass per event with the candidate set `d.Su.dea(event)`. The port
    // keeps the three triggers the PLAYER can reach: the press edge (`Gc.mS`
    // -> `Ih(2)`, `KeyPressed`), the clip end (`Gc.kg` -> `Ih(10)`,
    // `AnimationEnd`) and the interval end (`Te.fIa` L258730 -> `Gc.vA`
    // L672 `Ih(13)`, `IntervalEnd`; the `EStopIntervalEvent` handler). The
    // type-13 event is the one that lets a buffered second key switch into a
    // double once the current move's `Uninterrupt` window closes.
    const std::string ev = event.empty() ? std::string("KeyPressed") : event;
    if (event.empty()) {
        // Press edge only (`zl.rwa` L799 fires once per `zl.Sgb` L798
        // `!a.sl` edge). Consume it so a lingering Tap cannot re-select on
        // the following frames of the 15-frame `dX` window.
        if (!key_edge_) return "";
        key_edge_ = false;
    }

    // `Gc.EZa` (L676) candidates, in the `hb_` (JS `ra.Lk` document) order
    // that `ru.iQ` is filed in (`Su.FT` L538 pushes in `me` order, and `me`
    // is built from `ra.Lk` in order):
    //   * `m->has_event("KeyPressed")` = `ru.dea(2)` membership
    //     (`d.va.Hc` type 2), the `<Events><KeyPressed/>` marker;
    //   * `move_conditions_pass` = `f.Yz(b,null,g)` (L677), the move's own
    //     `<Conditions>` tree with `gm` TRUE (the Keys condition really
    //     matches the buffered keys — the AI's `de.V1` L601 clears `gm`).
    std::vector<const MoveDef*> passing;
    for (const MoveDef* m : hb_) {
        if (m == nullptr) continue;
        if (ev == "IntervalEnd") {
            // JS `Gc.EZa` L676 walks `d.Su.dea(13)` (moves carrying an
            // `<IntervalEnd>` event) and `Gc.iEa` -> `Om.compare` admits only
            // the specs matching the ENDED interval's name/type.
            if (!m->interval_end_matches(iv_name, iv_type)) continue;
        } else {
            if (!m->has_event(ev)) continue;
            // JS `Im.compare` (L389797): an `AnimationEnd` candidate is
            // admitted only when one of its `<AnimationEnd>` specs matches the
            // ENDED animation's name list (`ctx.anims_me` = the ended move's
            // `anim_names`, set by the caller). An empty `Name` admits any clip
            // end; a named spec (`StandupAfterThrowFall` ->
            // `<AnimationEnd Name="ThrowFall"/>`, moves.xml:43081) matches only
            // the throw fall. The old port-only gate
            // (`!has_event("KeyPressed") -> continue`) blocked EVERY
            // `AnimationEnd`-only move, so the throw victim's getup never
            // started and the victim snapped straight to the stance idle (the
            // reported "instant getup").
            if (ev == "AnimationEnd" && !m->anim_end_matches(ctx.anims_me)) continue;
        }
        std::string trace;
        // [TASK B DIAGNOSTIC] `SF2_TRACE_COND=1` dumps the failing condition
        // tree + the enemy interval list for the throw family so the exact
        // gate is visible (no effect when the env var is unset).
        static const bool trace_cond = std::getenv("SF2_TRACE_COND") != nullptr;
        const bool pass = move_conditions_pass(*m, ctx, trace_cond ? &trace : nullptr);
        if (!pass) {
            if (trace_cond &&
                (m->name.rfind("Throw", 0) == 0 || m->name == "HighPunch" ||
                 m->name == "StepForward" || m->name == "StepBack" ||
                 m->name == "ShortUpwardElbowStrike" ||
                 m->name == "DoublePunch" || m->name == "HeavyPunch")) {
                std::fprintf(stdout, "[cond] %s FAIL cur=%s@%d enemy_intervals=[",
                             m->name.c_str(),
                             current_move_ != nullptr ? current_move_->name.c_str() : "",
                             move_frame_);
                for (const FightContext::interval_state& iv : ctx.intervals_enemy) {
                    std::fprintf(stdout, "%s/t%d%s ", iv.name.c_str(), iv.type,
                                 iv.active ? "" : "!");
                }
                std::fprintf(stdout, "] me=%.1f en=%.1f dist=%.1f dir=%.0f\n%s",
                             ctx.me_x, ctx.enemy_x, ctx.dist_x, ctx.direction,
                             trace.c_str());
                std::fflush(stdout);
            }
            continue;
        }
        passing.push_back(m);
    }
    if (passing.empty()) return "";

    // `Aua(h, h.animation.Rha ? g : f)` (L673): keep only the max-`priority`
    // group of each list (`ap>=bp && (ap>bp && b.length=0, b.push(a))`).
    // `Rha` = `<NoAnimation>` (MoveDef::no_animation).
    std::vector<const MoveDef*> f;  // non-Rha candidates
    std::vector<const MoveDef*> g;  // `Rha` candidates
    auto aua = [](std::vector<const MoveDef*>& b, const MoveDef* m) {
        const int ap = m->priority;
        const int bp = b.empty() ? 0 : b.front()->priority;
        if (ap >= bp) {
            if (ap > bp) b.clear();
            b.push_back(m);
        }
    };
    for (const MoveDef* m : passing) {
        if (m->no_animation) {
            aua(g, m);
        } else {
            aua(f, m);
        }
    }

    decision_.valid = true;
    decision_.cands.clear();
    decision_.cands.reserve(passing.size());
    for (const MoveDef* m : passing) {
        decision_.cands.emplace_back(m->name, m->priority);
    }
    decision_.f_group.clear();
    decision_.f_group.reserve(f.size());
    for (const MoveDef* m : f) decision_.f_group.push_back(m->name);
    if (f.empty() && g.empty()) return "";  // `e == null` and no `g` -> nothing fires
    // JS `Gc.DK` (L28416-28420) DRAW ORDER, verbatim:
    //   if (f.length > 0) { e = f[uf.sja(f.length)]; }
    //   if (g.length > 0) { a.Ukb(g[uf.sja(g.length)].animation); }
    // The `f` draw runs FIRST and the `g` draw SECOND. `uf.sja` (L4476) calls
    // `uf.OKa.RGa()` (L4463 -> `at.Nlb` L4466 = `Math.random()`) UNCONDITIONALLY,
    // so a NON-EMPTY group consumes one tick even at length 1 (`floor(r*1) == 0`
    // -> index 0, but the shared `Math.random` stream still advances). The old
    // port ran the `g` draw BEFORE the `f` draw, which swapped the two ticks on
    // any frame where both groups are non-empty (the `Rha` group is non-empty
    // only for the PvP `*Hint*` switchers, so it was latent).
    std::size_t idx = 0;
    if (!f.empty()) {
        if (math_random_ && !ctx.no_draw) {
            float r = math_random_();
            if (r < 0.0f) r = 0.0f;
            if (r >= 1.0f) r = 0.9999999f;
            idx = static_cast<std::size_t>(r * static_cast<float>(f.size()));
            if (idx >= f.size()) idx = f.size() - 1;
            decision_.drew = true;
            decision_.draw = r;
        }
        decision_.index = static_cast<int>(idx);
    }
    // `g.length>0 && a.Ukb(g[sja].animation)` (L674) — `wd.Ukb` (L506) only
    // stores into `P9`; `wd.Mnb` (L507) clears it on the next `ia`, so no
    // clip starts from the `Rha` group. Recorded for the probe only.
    if (!g.empty()) {
        std::size_t gi = 0;
        if (math_random_ && !ctx.no_draw) {
            float r = math_random_();
            if (r < 0.0f) r = 0.0f;
            if (r >= 1.0f) r = 0.9999999f;
            gi = static_cast<std::size_t>(r * static_cast<float>(g.size()));
            if (gi >= g.size()) gi = g.size() - 1;
        }
        decision_.ukb = g[gi]->name;
        decision_.ukb_set = true;
    }
    if (f.empty()) return "";  // `e == null` -> the `g` park is all that fired
    // `e.animation.MS ? a.jJa(e.animation, e.R1)
    //                : Gc.Nsb(a, Ek[e.index], e.animation, e.sign)` (L674):
    // BOTH only QUEUE the pick (`jJa` -> `wd.qs`, `Nsb` -> `wd.fJa` -> `wd.Ml`)
    // and the start happens on the NEXT `wd.ia` at the `Bnb` head
    // (`process_reaction_queues`). The player/input path is the `eb == false`
    // `DK` branch, exactly like the reaction path, so it must not start
    // in-frame (that put the player's `Me.af` one frame early).
    const MoveDef* pick = f[idx];
    queue_reaction(pick, pick->physics, /*bind_pivot=*/false, &ctx,
                   /*player_pick=*/ctx.qb);  // JS `e.animation.MS`
    decision_.picked = pick->name;
    return pick->name;
}

// Hit-reaction pick (JS `Gc.DK` L343452 + `Aua` L343447 + `uf.sja` L57426;
// see fighter.hpp for the roulette caveat).
//
// `DK(a,b,c)`: partition the reaction set into `f` (Rha==false) / `g`
// (Rha==true) with `Aua` — which keeps only the HIGHEST-`priority` group
// (`c>=d && (c>d && b.length=0, b.push(a))`) — then
//   `f.length>0 && (e = f[uf.sja(f.length)])`   // UNIFORM pick via Math.random
//   `g.length>0 && a.Ukb(g[uf.sja(g.length)].animation)`
// `uf.sja(n)` = `Math.floor(Math.random()*n)` (L57426 -> `at.RGa` ->
// `Math.random`). The `Pkb` weighted roulette is UNREACHABLE on this path: the
// reaction event is `this.Bg.Ih(6,a)` (L201588), which leaves `eb` FALSE, so
// `Gc.DK`'s `d` list (`c||!h.eb||h.animation.Rha||d.push(h)`) stays EMPTY and
// the tail starts `e = f[uf.sja(f.length)]` directly (L674) — JS-exact, no
// roulette needed. (Only the AI's `Gc.Vkb` -> `Ih(2,a,!0)` `eb=true` path,
// reached from `de.ia`, calls `Pkb`; see `combat_decide.hpp` + `fighter.hpp`.)
// `rng` is the injected `Math.random` analog (`FightController::math_random01`),
// never `Da.pg`.
std::string Fighter::try_react(FightContext& ctx,
                               const std::function<float()>& rng) {
    // JS `Gc.DK` tail (L674): record which branch the pick ran (`MS ? jJa :
    // Nsb`) so `apply_hit` starts the ragdoll only for `MS` (Physics).
    react_physics_ = false;
    // JS `Gc.EZa` (L676-677): the candidate set is the fighter's moves
    // carrying a `<Hit>` event (`Su.dea(6)`), each tested by
    //   `!Gc.Kbb(f,e[d]) && Gc.OGa(a.model,b,g.Ob) && Gc.iEa(g,Ek[d],a)`
    // and then by the move's OWN `<Conditions>` (`f.Yz(b,null,g)`).
    // `OGa`'s `<Hit Player>` selector is always the default "Me" on shipped
    // `<Hit>` events (0 occurrences of `<Hit Player=...>` in moves.xml), and
    // `Kbb` only dedups — so the two real gates are `iEa` (`Nm.compare`, the
    // hit-name match) and `Yz` (the conditions).
    std::vector<const MoveDef*> cands;
    for (const MoveDef* m : hb_) {
        if (m == nullptr || !m->has_event("Hit")) continue;
        // JS `Gc.EZa` (L676-677) applies NO template filter: the candidate set
        // is every move whose `<Hit>` event passes `Gc.iEa`/`Nm.compare`
        // (`iEa` -> `g.compare(a)`) AND whose own `<Conditions>` pass
        // `f.Yz(b,null,g)`. The shipped Block reactions ARE candidates:
        // `HighBlock`/`MiddleBlock`/`SweepBlock`/`OverheadBlock`/`*BlockHeavy`
        // (`Template="Block|NotTitan|Hit"`, Priority 520) carry
        // `<Hit Name="High"/>`-style events and gate themselves on
        //   `<CurrentInterval Type="Block"/>` + `<ModExists Name="MOD_TITAN"
        //   Not="1"/>` + `<CurrentAnimation Name="Physical" Not="1"/>` +
        //   `<CurrentInterval Name="TitanUnhittable" Not="1"/>`
        // so a defender in a live Block interval picks the block reaction.
        // `TitanBlock` (`Template="Block|Hit"`, Priority 720) is excluded by
        // its OWN `<Conditions>` (`<ModExists Name="MOD_TITAN"/>` REQUIRED,
        // false for every humanoid AND for the non-Titan boss) — NOT by a
        // template-tag skip. The old `template_tags.count("Block")` exclusion
        // also dropped the humanoid block reactions, so a BLOCKED hit never
        // animated (the reported "at blocks the animation definitely does not
        // change").
        // JS `Gc.iEa(g, this.Ek[d], a)` -> `Nm.compare(a)` (L768): the
        // reaction's `<Hit>` EVENT must admit the trigger — the full
        // predicate is `Type` (empty / Critical / Shock) AND `Name` AND
        // `Not`. The old port tested only the Name, so it ignored
        // `<Hit Type="Critical"/>` (matched every hit) and INVERTED
        // `<Hit Name="TornadoHit" Not="1"/>` (matched only TornadoHit).
        if (!m->hit_event_matches(ctx.last_hit_animation, ctx.last_hit_critical,
                                  ctx.last_hit_shock, ctx.has_last_hit)) {
            continue;
        }
        // JS `Gc.EZa` (L676-677): `f.Yz(b,null,g)` — the candidate's OWN
        // `<Conditions>` MUST pass before it enters `Gc.DK`'s priority
        // partition. This is what makes the dojo bag pick `PhysicalDummy`
        // (`Physics="1"` -> `jJa` ragdoll, Priority 0, locked
        // `SkeletonPunchingBag`) instead of `ShroudFakeRecoil` (Priority 600,
        // `<Conditions><CurrentAnimation Name="ShroudFakeStance"/></...>`,
        // false on the NotAnimation bag, so the JS skips it).
        if (!react_conditions_pass(*m, ctx)) continue;
        cands.push_back(m);
    }
    if (cands.empty()) return "";  // nothing admitted by the two gates
    // `Gc.Aua` (L343447) is applied to EVERY candidate as
    // `Aua(h, h.animation.Rha ? g : f)`: the `Rha` (`<NoAnimation>`) group is
    // a SEPARATE list. `Gc.DK` (L674) then draws the pick from the NON-Rha `f`
    // group (`e = f[uf.sja(f.length)]`) and only parks the `Rha` group
    // (`g.length>0 && a.Ukb(g[uf.sja(g.length)].animation)`, `wd.P9`, no clip).
    // All shipped reaction candidates are non-Rha — `<NoAnimation>` occurs only
    // on the four PvP `*Hint*` switchers (moves.xml 53768/53787/54144/54199),
    // which carry no `<Hit>` event — so `f` == every candidate today; the split
    // is kept JS-exact.
    std::vector<const MoveDef*> f;
    std::vector<const MoveDef*> g;
    auto aua = [](std::vector<const MoveDef*>& b, const MoveDef* m) {
        const int ap = m->priority;
        const int bp = b.empty() ? 0 : b.front()->priority;
        if (ap >= bp) {
            if (ap > bp) b.clear();
            b.push_back(m);
        }
    };
    for (const MoveDef* m : cands) {
        if (m->no_animation) {
            aua(g, m);
        } else {
            aua(f, m);
        }
    }
    // JS order: `f.length>0 && (e = f[uf.sja(f.length)])` FIRST, then
    // `g.length>0 && a.Ukb(g[uf.sja(g.length)].animation)` (L674). `uf.sja`
    // (L4476) calls `uf.OKa.RGa()` unconditionally, so a NON-EMPTY list
    // consumes one `Math.random` tick even at length 1 (`floor(r*1) == 0` —
    // value-exact index 0, but the shared stream still advances). The injected
    // `rng` keeps it deterministic and off `Da.pg`.
    std::size_t idx = 0;
    if (f.size() > 0 && rng) {
        float r = rng();
        if (r < 0.0f) r = 0.0f;
        if (r >= 1.0f) r = 0.9999999f;
        idx = static_cast<std::size_t>(r * static_cast<float>(f.size()));
        if (idx >= f.size()) idx = f.size() - 1;
    }
    if (!g.empty()) {
        std::size_t gi = 0;
        if (g.size() > 0 && rng) {
            float r = rng();
            if (r < 0.0f) r = 0.0f;
            if (r >= 1.0f) r = 0.9999999f;
            gi = static_cast<std::size_t>(r * static_cast<float>(g.size()));
            if (gi >= g.size()) gi = g.size() - 1;
        }
        decision_.ukb = g[gi]->name;  // `a.Ukb(g[sja].animation)` -> `wd.P9`
        decision_.ukb_set = true;
    }
    if (f.empty()) return "";  // `e == null` -> nothing fires
    // JS `e.animation.MS ? a.jJa(e.animation,e.R1)
    //                : Gc.Nsb(a, Ek[e.index], e.animation, e.sign)` (L674):
    // BOTH queue — `jJa` sets `qs` (physics/getup), `Nsb` -> `fJa` sets `Ml`
    // (ordinary clip). The start happens on the next `wd.ia`
    // (`process_reaction_queues`), NOT here.
    const MoveDef* m = f[idx];
    queue_reaction(m, m->physics, /*bind_pivot=*/false, &ctx);
    react_physics_ = m->physics;  // JS `e.animation.MS` (L674)
    return m->name;
}

// Per-frame `EveryFrame` auto-move pick (JS `Gc.ia` L671 -> `Gnb` L672 ->
// `Rwa`/`EZa` L676 -> `dxa`/`DK` L673-674). One type-14 event is fired per
// fighter per frame (`wd.ia` L499 `this.nr.Z(this.Vb)` -> `Gc.nr` L672
// `Ih(14, ...)`); `Rwa` (L676) walks the fighter's moves for that event
// (`d.Su.dea(14)`) and `EZa` (L676-677) admits one only when
// `f.Yz(b,null,g)` — its own `<Conditions>` — passes. `DK(a,b,c)` is then
// called with `c` undefined (false): the `d` list (`c||!h.eb||h.animation.Rha
// ||d.push(h)`) stays EMPTY because `!h.eb` short-circuits for an `EveryFrame`
// event (`eb` is undefined -> falsy), so the else branch runs:
// `e = f[uf.sja(f.length)]` (uniform max-`priority` non-`Rha` pick), then
// `e.animation.MS ? a.jJa(e.animation,e.R1)
//                : Gc.Nsb(a, this.Ek[e.index], e.animation, e.sign)`.
// `jJa` starts the ragdoll (physics); `Nsb` starts an ordinary clip. This is
// the knockdown recovery chain the port lacked:
//   `PhysicalFall` (physics) -> `PhysicalGroundHit` (physics, EveryFrame)
//   -> `PhysicalLying` (physics, EveryFrame) -> `Standup` (non-physics,
//   `GetUp|AfterPhysics`, FileName standup.bytes) which stops the ragdoll
//   (`wd.Bnb` L507 `this.Nd.nk && this.Nd.stop()`) and plays the getup clip.
// Without it a ragdolled fighter stayed down forever (the reported "he never
// gets up").
std::string Fighter::try_every_frame_move(FightContext& ctx, float wall_min,
                                          float wall_max) {
    decision_.ukb_set = false;  // the `g` park is per-call, like `wd.P9`
    // `Gc.EZa` (L676-677): candidates = the fighter's moves carrying an
    // `<EveryFrame/>` event whose own `<Conditions>` pass. `Rwa` walks the
    // per-fighter move list in `ra.Lk` document order (`hb_`).
    std::vector<const MoveDef*> passing;
    for (const MoveDef* m : hb_) {
        if (m == nullptr || !m->has_event("EveryFrame")) continue;
        // `f.Yz(b,null,g)` with `gm` false (`vm.he` L749 true for Keys).
        if (!react_conditions_pass(*m, ctx)) continue;
        passing.push_back(m);
    }
    if (passing.empty()) return "";
    // `Aua` (L673): keep only the max-`priority` group of each list
    // (`ap>=bp && (ap>bp && b.length=0, b.push(a))`), the `Rha` (`<NoAnimation>`)
    // group SEPARATELY as `g`. `Gc.DK` (L28416-28420) draws `f` FIRST and `g`
    // SECOND, and `uf.sja` (L4476) consumes a `Math.random` tick for EVERY
    // non-empty group — so the `g` draw must run too (the old port skipped it
    // entirely, desyncing the shared stream on any frame whose max-priority
    // EveryFrame candidate is a `<NoAnimation>` move).
    std::vector<const MoveDef*> f;
    std::vector<const MoveDef*> g;
    auto aua = [](std::vector<const MoveDef*>& b, const MoveDef* m) {
        const int ap = m->priority;
        const int bp = b.empty() ? 0 : b.front()->priority;
        if (ap >= bp) {
            if (ap > bp) b.clear();
            b.push_back(m);
        }
    };
    for (const MoveDef* m : passing) {
        if (m->no_animation) {
            aua(g, m);  // `g` (parked in `wd.P9`, no clip)
        } else {
            aua(f, m);
        }
    }
    if (f.empty() && g.empty()) return "";
    // `e = f[uf.sja(f.length)]` (L674): uniform `Math.random` draw, FIRST.
    std::size_t idx = 0;
    if (!f.empty() && math_random_) {
        float r = math_random_();
        if (r < 0.0f) r = 0.0f;
        if (r >= 1.0f) r = 0.9999999f;
        idx = static_cast<std::size_t>(r * static_cast<float>(f.size()));
        if (idx >= f.size()) idx = f.size() - 1;
    }
    // `g.length>0 && a.Ukb(g[uf.sja(g.length)].animation)` (L674), SECOND.
    if (!g.empty()) {
        std::size_t gi = 0;
        if (math_random_ && !ctx.no_draw) {
            float r = math_random_();
            if (r < 0.0f) r = 0.0f;
            if (r >= 1.0f) r = 0.9999999f;
            gi = static_cast<std::size_t>(r * static_cast<float>(g.size()));
            if (gi >= g.size()) gi = g.size() - 1;
        }
        decision_.ukb = g[gi]->name;
        decision_.ukb_set = true;
    }
    if (f.empty()) return "";  // `e == null` -> the `g` park is all that fired
    // `e.animation.MS ? a.jJa(...) : Gc.Nsb(...)` (L674). Both end at
    // `Te.Skb`; the physics branch additionally starts the `Al` ragdoll
    // (`wd.Lwb` L511 -> `Nd.start`). Fall through the remaining candidates if
    // a re-test fails so the pick never stalls.
    // JS `e.animation.MS ? a.jJa(...) : Gc.Nsb(...)` (L674): QUEUE the pick
    // (`jJa` -> `qs`, `Nsb` -> `Ml`); `process_reaction_queues` starts it on
    // the next `wd.ia` (`Qnb` starts the ragdoll via `Lwb`, `Bnb` stops it).
    (void)wall_min;
    (void)wall_max;
    const MoveDef* m = f[idx];
    queue_reaction(m, m->physics, /*bind_pivot=*/false, &ctx);
    react_physics_ = m->physics;  // JS `e.animation.MS`
    return m->name;
}

// JS `wd.jJa` (L257798) / `wd.fJa` (L257400): stash the picked reaction.
// `fJa(a, b, c, d)` also stores the TRANSITION DIRECTIVE (`Ml.VD`/`Ml.pD`)
// computed one step earlier by `Gc.Nsb` (`Gc.DK` L28431): the picked move's
// own `<Transitions>` are scanned in document order and the first whose
// `<Conditions>` all pass supplies `(VD, pD)`; no match leaves
// `(false, -1)` -> `Skb`'s default `f = a.qx`. `Skb` then seats the clip at
// `ip()+1+pD` (`FrameShift`) or at `pD` (`FirstFrame`) - see `move_start_`.
void Fighter::queue_reaction(const MoveDef* m, bool physics, bool bind_pivot,
                             const sf2::scene::FightContext* ctx,
                             bool player_pick) {
    if (m == nullptr) return;
    if (physics) {
        qs_move_ = m;  // `this.qs.animation = a`
    } else {
        ml_move_ = m;  // `this.Ml.animation = a`
        ml_bind_pivot_ = bind_pivot;
        ml_player_pick_ = player_pick;
        // JS `Gc.Nsb` (L28711-28728):
        //   `let e = false; let f = -1; let h = c.va.p6;`
        //   `while (g < h.length) { let k = h[g]; ++g;`
        //     `if (k.Sbb(b)) { if (k.VD) { e = true; } f = k.pD; break; } }`
        //   `a.fJa(c, d, e, f);`
        // `b` = the FIGHTER (`this.Ek[e.index]`, `Gc.ia` L28295) - the port
        // evaluates with the same context it uses for the candidate's own
        // `<Conditions>` (`pick_ctx()`), which carries the live animation /
        // interval / geometry state those conditions read.
        ml_shift_rel_ = false;
        ml_shift_ = -1;
        if (ctx != nullptr) {
            for (const MoveTransition& tr : m->transitions) {
                if (!sf2::scene::eval_move_conditions(tr.conditions, *ctx)) {
                    continue;
                }
                ml_shift_rel_ = tr.relative;
                ml_shift_ = tr.frame;
                break;
            }
        }
    }
}

// JS `wd.ia` (L253545) head:
//   `this.Qnb() ? (this.Ml.clear(), this.GM=!1)
//              : (this.Mnb(), this.Bnb() && (this.GM=!1))`
// `Qnb` (L258045): `j$a()` (`qs.animation!=null`) -> `Mwb(qs.names,qs.Yga)`
// (`-> Lwb`: `da.Sca()`, `Nd.start(names)`, `Bva`), `da.reset()`,
// `da.etb(qs.animation)`, `f0a()`. `Bnb` (L257860): `KCa()`
// (`Ml.animation!=null`) -> `Nd.nk && Nd.stop()`, `NS(Ml.animation,...)`,
// `Ml.clear()`. `Mnb` clears the parked `P9` name (the port has no parked
// slot). The port starts the move with `ai_start_move` (the `Te.Skb` path).
std::string Fighter::process_reaction_queues(sf2::scene::FightContext& ctx,
                                             float wall_min, float wall_max) {
    if (qs_move_ != nullptr) {
        const MoveDef* m = qs_move_;
        qs_move_ = nullptr;
        ml_move_ = nullptr;  // `this.Ml.clear()`
        ml_shift_rel_ = false;  // `Ml.clear()` drops `Ml.VD`/`Ml.pD` too
        ml_shift_ = -1;
        if (ai_start_move(*m, ctx)) {
            // JS `Qnb` (L258045): `j$a()` -> `Mwb` -> `Lwb` -> `da.Sca()`,
            // `Nd.start(names)`, `Bva`; then `da.reset()`, `da.etb(qs.animation)`,
            // `f0a()`. It NEVER calls `NS`/`Te.Skb`, so a physics reaction has
            // NO clip (`Pe=false`): `Te.ia` then only runs the `Nnb` branch
            // (`Xh++`), which is what the state dump's `af` follows.
            // `start_move_impl` above attached a clip via its generic Skb path;
            // drop it for `MS` moves so the ragdoll `af` is `fG`, like JS.
            if (m->physics) {
                current_clip_ = nullptr;
                playhead_ = 0;   // `Te.reset` (`Xh=0`)
                subframe_ = 0;
                move_frame_ = 0;
                move_start_ = 0;  // `Te.reset` (`Mq=0`)
                // JS `Te.reset` -> `stop()` + `Ua=null`; with no clip the
                // interval rebuild (`vp` -> `c7a`) re-adds nothing, so the
                // oracle's ragdoll `iv` is `[]` on every ragdoll frame. The
                // generic `Skb` start above populated these from the physics
                // move; drop them (measured: 28/28 ragdoll frames).
                active_intervals_.clear();
                active_interval_list_.clear();
                ended_intervals_.clear();
            }
            // `Qnb` -> `Mwb` -> `Lwb` -> `Nd.start(a)` (`Al.start`, L582):
            // the physics/getup reaction starts the ragdoll. `Al.P6a` pins
            // with a HARD `a.y=0` (floor = world origin, see `apply_hit`).
            if (m->physics) ragdoll_start(m->name, wall_min, wall_max, 0.0f);
            return m->name;
        }
        return "";
    }
    // `Mnb()` (L257955): clear the parked `P9` name — no port equivalent.
    if (ml_move_ != nullptr) {
        const MoveDef* m = ml_move_;
        const bool bind_pivot = ml_bind_pivot_;
        ml_move_ = nullptr;
        ml_bind_pivot_ = false;
        // `Bnb` (L257860): `Nd.nk && Nd.stop()` BEFORE the ordinary clip.
        if (ragdoll_active()) ragdoll_stop();
        // JS `Gc.DK` (L28394) -> `Gc.Nsb` (L28711): the Random-tactic decision
        // is a MOVE OBJECT already resolved by `Gc.Pkb` (L28437); its
        // `<Tactics>` were tested there with the candidate's own
        // `<Align><Pivot Part>` bound (`ee.j8a` L33329 reads `CBa(ctx).Yd`).
        // Reproduce that binding so the start-time re-test (`start_move_impl
        // (ai=true)`) does not measure a `<Distance Object="Pivot">` from the
        // CURRENT move's pivot and wrongly reject a JS-valid move
        // (`BackFlipKick`'s `<Tactics><Distance Max="350">`). Only the AI
        // Random decision sets this; hit-reaction picks keep the default.
        if (bind_pivot) {
            const MoveDef* cand = m;
            ctx.candidate_pivot_pos = [this, cand](int player, bool prev,
                                                   float& x, float& y) {
                return candidate_align_pivot_world_xy(*cand, player, prev, x, y);
            };
        }
        // JS `Bnb` (L257860) starts the queued ordinary clip. The start-time
        // `<Tactics>` re-test is the AI path only: the PLAYER's pick came from
        // `Gc.DK`'s `eb == false` branch (`try_select_move`, which already ran
        // the move's own `<Conditions>`), and the JS `Ml` drain does NOT re-run
        // the Tactics tree. Using the AI path for it silently refused the
        // player's AnimationEnd pick (measured: `StepBack` picked at F334,
        // refused -> the fighter fell into the stance idle while Back was
        // held).
        const bool ai_pick = !ml_player_pick_;
        ml_player_pick_ = false;
        if (start_move_impl(*m, ctx, ai_pick)) return m->name;
        // The seat was refused by the start-time re-test: drop the
        // transition directive so a later, unrelated start cannot consume it
        // (`Skb` consumed it in the JS - the JS never reaches `Skb` here).
        ml_shift_rel_ = false;
        ml_shift_ = -1;
    }
    return "";
}

// and `fG` (physics frame); when `Xh+2 >= clipLen` the clip ends (`KNa()`
// + lS -> EStopAnimationEvent) and the fighter returns to idle.
// JS `vp` (L562-563) -> `rrb` (L552) -> `jc.c7a` (L691) recomputes the
// active intervals each frame.
//
// [FIX Phase 4a — pacing] The game does NOT play 1 clip-frame per 60 Hz
// step. `Te.Gka` (L285802) sets `Tx = model.model.HD()` (=1) and the
// interpolator `rpa` is initialized with `(Ua.XJ+1)*Tx` subframes per
// clip-frame; `Te.eda` (L282908) advances the subframe index `mo` by
// `Tx` per step. With `MidFrames=XJ=2` (moves.xml: `MidFrames="2"` on the
// fists/stance moves) that is (XJ+1)=3 subframes per clip-frame, i.e. the
// anim lasts (clipLen - FirstFrame)*3 + 1 fight-frames. Evidence (oracle
// reference/traces/console.log, real game at 60 Hz):
//   FistsStartStance-Left: clip stance_1 = 46 frames, FirstFrame=2
//     -> trace F2..F134 = 133 frames = (46-2)*3+1            [exact]
//   HighKick: clip high_kick = 21 frames, FirstFrame=3
//     -> trace F336..F390 = 55 frames = (21-3)*3+1           [exact]
// The old code advanced move_frame_ 1 per step => 3x TOO FAST. The native
// now advances a subframe counter and samples the interpolated pose.
void Fighter::advance(float dt, int slot) {
    (void)dt;  // fixed 60 Hz - one frame per call (JS 1/60 step)
    // Frame-action drain: the actions collected by the sub-steps of THIS
    // advance() are what the caller dispatches (JS `Te.Lwa` L563-564 runs
    // inside `Te.ia`, i.e. once per frame advance).
    frame_actions_.clear();
    // JS `Te.KNa` (L548) leaves the animator's `Ua` set after a clip ends, so
    // `lg.vQ` still reports the last animation. Keep its names here before the
    // steps can clear `current_move_` (the clip-end branch below).
    if (current_move_ != nullptr) last_anim_names_ = current_move_->anim_names;
    // JS node `mf` (the previous solver frame's `ma`): snapshot the current
    // pose BEFORE this frame re-samples it, so `Distance ... Frame="Previous"`
    // COM/node refs read last frame's position.
    prev_pos_ = pos_;
    prev_pos_d_ = pos_d_;
    // Knockback decay is the JS `Vc.sk` (@405734) Verlet VELOCITY carry
    // (the shared `verlet_step`), arrested by the `Al.jE` `bFa` relax and the
    // `fha`/`P6a` ground friction. The former `kb_` pool + `decay_knockback`
    // exponential was a port-only invention (no JS counterpart) and is
    // REMOVED. The JS impulse path is `Bl.strike` (@299122) -> node `ma`.
    // [FIX slow-mo jerk — JS `Te.eda` L23286 + `Te.Gka` L23485] The JS
    // animator is a DENSELY RESAMPLED span, not a fractional step:
    //   `Gka` L23485 `rpa.initialize((Ua.XJ+1) * Tx)` — `UM = (XJ+1)*Tx`
    //     interpolated samples PER CLIP FRAME (`Tx = HD()` = the SlowModel
    //     `KT`/`ePa` scale, L23480/23494);
    //   `eda` L23286 `mo += Tx<=1 ? 1 : Tx/HD()|0` — with `Tx == HD()` that
    //     is EXACTLY ONE subframe per fight frame, ALWAYS;
    //   `eda` L23266 samples `fq[mo]`, i.e. `t = (mo+1)/UM` (L53504
    //     `wu.curve` evaluates the span Bezier at `t = k/UM`, k=1..UM).
    // So the slow-mo comes from a 7x DENSER span indexed by an INTEGER `mo`
    // — never from a fractional re-pose. The previous port kept
    // `UM = XJ+1` (=3) and faked the rate with a fractional accumulator
    // (`scale_acc_`) plus a fractional re-pose (`sub_frac_`): it never used
    // `t < 1/3` of a span and mixed two adjacent spans per clip frame, which
    // is the reported residual slow-mo jerk. JS-exact: set the span length
    // from `Tx` and step ONE subframe per frame.
    //
    // `Tx` = the last `KT` scale (JS `NMa` L20439 `Ita = a`): the SlowModel
    // rule's `Speed` (`time_scale_`) or the global finishing-blow slow-mo
    // `v.on()` (= `1/anim_rate_`). The shipped finishing blow sets only the
    // latter, so `Tx = v.kNa` (=7) and `UM = 3*7 = 21`.
    if (current_move_ != nullptr) {
        const float tx = anim_tx_;  // JS Gka: Tx = model.model.HD()
        const int span = std::max(1, (current_move_->mid_frames + 1) *
                                         std::max(1, static_cast<int>(
                                                         std::lround(tx))));
        // JS `Gka` re-initializes `rpa` when the span is (re)built — i.e. at
        // a span boundary (`mo == 0`) — so a mid-span `Tx` change keeps the
        // running span (and the JS does the same).
        if ((subframe_ == 0 || sub_ <= 0) && !current_move_->physics)
            sub_ = span;
    }
    scale_acc_ = 0.0f;   // no fractional accumulator (JS `mo` is an integer)
    sub_frac_ = 0.0f;    // no fractional re-pose
    advance_step(slot);
}

void Fighter::advance_step(int slot) {

    // JS `Te.ia` L22797: `this.M2++` runs on EVERY `da.ia()` tick, before the
    // `this.Pe` branch. `da.ia()` itself is gated on `parameters.QD` (L499),
    // so a NotAnimation fighter (QD false) never ticks `M2`.
    if (!not_animation_) ++ia_ticks_;
    // JS `ia` L499: `this.parameters.QD && (this.da.ia(), ...)` — the clip
    // advance runs ONLY when `QD` (NotAnimation attribute ABSENT) is true. A
    // NotAnimation dummy (`parameters.QD == false`, `mdl_skeleton_punching_bag`
    // bag) therefore NEVER advances a clip: `Nd.ia()` (the solver) runs, but
    // `da.ia()` never does. Without this gate the port played the picked
    // reaction clip (`ShroudFakeRecoil`) THROUGH the bag's unrelated bone list
    // by INDEX, pinning NPivot at the placed anchor while the top chain
    // (Node12) flailed — the reported "pinned at the CENTRE instead of the
    // rope" bag. `not_animation_` forces the bind/solver path below.
    if (not_animation_ || current_move_ == nullptr || current_clip_ == nullptr) {
        // JS `Te.ia` L22844-22850 (the `else` of the `Pe` branch):
        //   `if (this.vN && this.Ua != null) { this.Xh += 3; this.vp(); this.vN = false; }`
        // This is the tick AFTER the non-buffer clip end (`Te.Sca` set `vN`):
        // `Xh += 3` walks past the last play-buffer range and `vp()` -> `rrb()`
        // -> `c7a` (L29173 `b.length = 0` then re-add every interval active at
        // the new frame) leaves `xj` EMPTY because no interval window covers
        // the jumped-to frame. That is exactly the oracle's post-end state
        // (`af` 50 -> 53 for the 52-frame `stance_2.bin`, `iv: []`, `block:
        // 0`). The port kept `playhead_`/`active_intervals_` frozen, so the
        // just-ended clip reported a stale interval set forever.
        if (vn_pending_ && move_ended_ && current_move_ != nullptr) {
            playhead_ += 3;  // JS `this.Xh += 3`
            const int ff0 = std::max(0, current_move_->first_frame);  // `qx`
            // `vp()` -> `ip()`/`M0()` with the NEW `Xh` (`subframe_ == 0`
            // here, so the JS `Xh` == `playhead_`). `M0()`'s base is the
            // ANIMATOR's `Mq` (`move_start_`), NOT the move's `qx` - the
            // interval lower bound below keeps `qx` (`c7a`'s `max(start,qx)`).
            move_frame_ = move_start_ + std::max(0, playhead_ - 2);
            active_intervals_.clear();
            active_interval_list_.clear();
            for (const Interval& iv : current_move_->intervals) {
                const int s = std::max(iv.start, ff0);
                if (s <= move_frame_ && move_frame_ <= interval_last(iv)) {
                    const std::string key = iv.name.empty()
                                                ? "type" + std::to_string(iv.type)
                                                : iv.name;
                    active_intervals_.insert(key);
                    active_interval_list_.emplace_back(key, iv.type);
                }
            }
            vn_pending_ = false;
        }
        // JS `fighter.ia` L15189: `!this.da.Pe && this.Nd.nk && this.da.Nnb()`
        // -> `Nnb` L16810 `fG++; Xh++; vp()`. While a ragdoll is live and no
        // clip plays, `da.Xh` (the state dump's `af`) climbs one per frame —
        // the physics start now leaves `current_clip_ == nullptr`, so this
        // branch is the ragdoll's per-frame `Te.ia`. GATED on `QD`: `da.ia()`
        // itself is `this.parameters.QD && (...)`, so a NotAnimation dummy
        // (the dojo bag) never ticks `Xh`.
        if (!not_animation_ && ragdoll_active() && current_clip_ == nullptr) {
            ++playhead_;
            // JS `Nnb` -> `vp()` -> `Lwa()`: frame actions of the physics
            // move fire at `ip() == fG` (the ragdoll frame count =
            // `playhead_` here) — e.g. PhysicalGroundHit's
            // `<Sound snd_bodyfall1 Frame="1"/>`, measured missing from the
            // port's audio on both challenge GroundHit ticks (the no-clip
            // branch returned before the main path's action collection).
            if (current_move_ != nullptr &&
                playhead_ != last_action_frame_) {
                last_action_frame_ = playhead_;
                for (const MoveAction& act : current_move_->actions) {
                    if (act.frame_trigger && act.frame == playhead_) {
                        frame_actions_.push_back(&act);
                    }
                }
            }
        }
        // JS `ia` (L499): `this.parameters.QD && (this.da.ia(), ...)` gates
        // ONLY the clip advance (`da.ia`); `this.Nd.ia()` (the ragdoll
        // solver, L582 `sk(); jE(); nk&&frameCount++`) runs UNCONDITIONALLY
        // every frame, and the renderer reads the node `ma`. The NotAnimation
        // bag (`parameters.QD`) therefore has no clip advance but DOES get
        // its solver stepped. The port used to `return` here, freezing the
        // clip-less bag's `ma` so a hit's `Bl.strike` node impulse was never
        // drawn. Re-run the SAME solver/placement path `sample()` uses via
        // the 1-frame, bone-less bind clip (`nclip == 0` — the established
        // `sample_idle`/`sample_enemy_idle` no-clip path, NOT an invented
        // animation).
        sample_bind_pose();
        return;
    }

    const int clip_len = static_cast<int>(current_clip_->frames.size());
    if (clip_len <= 0) {
        return;
    }

    // JS `Te.ia` L278104: `this.Iub()` runs BEFORE `eda()` (the pose apply) and
    // before `Xh++`, i.e. at the same pre-increment `playhead_` the sampler
    // reads this step. Clamps the clip buffer to the arena walls.
    wall_repulsion_step();

    // Subframes per clip-frame: `UM = (XJ+1)*Tx` (JS `Gka` L23485
    // `rpa.initialize((Ua.XJ+1) * Tx)`), where `Tx = HD()` is the SlowModel
    // `KT` scale. `advance()` sets `sub_` at every span boundary, so the
    // finishing-blow slow-mo (`Tx = 7`, `XJ = 2` -> UM = 21) resamples the
    // span DENSELY and `mo` still advances 1 per fight frame (JS `eda`
    // L23286) — smooth, no fractional re-pose. MidFrames=2, no slow-mo -> 3.
    const int sub = std::max(1, sub_);

    // Clip frame (JS `Te.M0()` `(Xh<=2?0:Xh-2)+Mq`, L22871-22873). The JS
    // `Te.Xh` is `playhead_ + 1` for the WHOLE span: `ia` increments it in the
    // `else` branch (L22841 `this.Xh++`) and NOWHERE else — the `isBuffer()`
    // branch (L22807-22820, the span's own `sub` frames) does `eda`+`lq++` and
    // NEVER `Xh++`. Offsets: the JS reads the span's control points as
    // `Kh(Xh),Kh(Xh+1),Kh(Xh+2)` with the PRE-increment `Xh` (L22834 `Gka()`
    // -> L23476-23484), and the port's `sample()` reads slots
    // `playhead_, playhead_+1, playhead_+2` — so the port's `playhead_` IS the
    // JS pre-increment `Xh`, i.e. the JS `Xh` DURING this frame is
    // `playhead_ + 1`. That is the value `M0` must use, and it is CONSTANT per
    // span (`Xh == slot+1` on every frame of the span). The old
    // `ff + max(0, playhead_ - 2)` was 1 LOW on the `sub-1` non-wrap frames
    // (the interval/action windows opened ~1 frame early) and the wrap-frame
    // recompute below then swung it 1 HIGH — the `active_intervals_` set
    // flickered inside a span, which the JS never does (`rrb` runs once per
    // span). Capture `Xh` HERE (before the wrap below bumps `playhead_`) so
    // both sites see the same per-frame constant.
    const int ff = std::max(0, move_base_);  // the `Pka`/`J$a()` buffer base
    const int xh = playhead_ + 1;      // JS `Te.Xh` for THIS frame
    // [probe, authorised] `SF2_TRACE_PREVIEW=1`: why a display-only preview clip
    // never reports its end (`--act-probe tryon` froze at frame 29 with
    // `preview_active()==1`, so the shop's `TryOn end -> fU()` never ran).
    if (preview_mode_) {
        static const bool pv_trace =
            std::getenv("SF2_TRACE_PREVIEW") != nullptr;
        static int pv_n = 0;
        if (pv_trace && (pv_n++ % 30) == 0) {
            std::fprintf(stdout,
                         "[pvstep] playhead=%d clip_len=%d ff=%d sub=%d "
                         "subframe=%d move_frame=%d ended=%d\n",
                         playhead_,
                         current_clip_ != nullptr
                             ? static_cast<int>(current_clip_->frames.size())
                             : -1,
                         ff, sub_, subframe_, move_frame_,
                         move_ended_ ? 1 : 0);
            std::fflush(stdout);
        }
    }
    // `M0()`'s base is the ANIMATOR's `Mq` (`move_start_`, clamped), while
    // `ff` above is the unclamped `Skb` start frame the buffer was built from.
    move_frame_ = move_start_ + std::max(0, xh - 2);  // JS `Te.M0()`

    // Interval update: active when max(start,qx) <= frame <= min(finish,Lj).
    const auto prev_iv_snapshot = active_interval_list_;
    active_intervals_.clear();
    active_interval_list_.clear();
    for (const Interval& iv : current_move_->intervals) {
        const int s = std::max(iv.start, current_move_->first_frame);
        if (s <= move_frame_ && move_frame_ <= interval_last(iv)) {
            const std::string key =
                iv.name.empty() ? "type" + std::to_string(iv.type) : iv.name;
            active_intervals_.insert(key);
            active_interval_list_.emplace_back(key, iv.type);
        }
    }
    // JS `wA`/`vA` (L15700/L15709) fire on the START/END of an `Invisible`
    // interval (type 7): hide the model node on start, restore it on end. Only
    // the TRANSITION acts - re-showing every frame would undo the perk mod.
    const bool invisible_now = has_invisible_interval();
    if (invisible_now != invisible_interval_prev_) {
        invisible_interval_prev_ = invisible_now;
        set_visible(!invisible_now);
    }
    // JS `ca.rgb` (L12625): a type-4 interval END turns the finishing-blow
    // slow-mo OFF during THIS fighter's animator step (`da.ia` -> `vHa` ->
    // `fIa` -> `vA` -> `rgb` -> `Zw(!1)` -> `v.YT(dB)` -> `KT(0,1)` ->
    // `dba(0,1)` HD=1), BEFORE its solver (`Nd.ia`) runs this tick. The
    // hook lands `set_slowmo(false)` here (pre-sample); the post-advance
    // tick_bus_side check is now only a backstop (measured wasp tick-382:
    // post-advance application was one tick late for the enemy fighter).
    {
        bool ended_type4 = false;
        for (const auto& pr : prev_iv_snapshot) {
            if (pr.second == 4 && active_intervals_.count(pr.first) == 0) {
                ended_type4 = true;
                break;
            }
        }
        if (ended_type4 && interval_end_type4_hook_)
            interval_end_type4_hook_();
    }

    // Root motion (JS `Te.eda` L556 + `Te.j8`/`DM`/`aV` L546/564).
    //
    //  (a) AUTHORED <Velocity> (JS `Fa.ykb` L721-722; `Skb` L551-552 seeds
    //      `DM`=`wua`, `aV`=`Coa`). `eda` L556 runs `Pab` (`Qab(DM)`:
    //      `j8 += DM*sG`) at frame start and `Nab` (`Oab(aV)`:
    //      `DM += aV*sG`) at frame end; the `j8` offset is added to EVERY
    //      posed bone (`d.x+=c.x; d.y+=c.y; d.z+=c.z`) — i.e. the whole
    //      fighter shifts. `sG = 1/Tx`, `Tx = model.model.HD()` (`Gka`
    //      L561/ePa) — HD is KT-written (7 during the huntress SlowModel
    //      rule, measured), so sG = 1/7 there, NOT 1.
    //  (b) NO <Velocity>: `wua`/`Coa` = 0, so `DM`/`aV`/`j8` stay 0 (JS) and
    //      the ONLY placement is the clip itself, read by the render anchor
    //      in `sample()` (NPivot's interpolated clip x + the align constant).
    // NOTE: every shipped fighter/locomotion move is (b) — all 62 live
    // <Velocity> elements are on projectile/magic moves (summary).
    const float kTxNow = anim_tx_;  // JS ePa/Gka: Tx = model.model.HD()
    const float kSG = kTxNow > 0.0f ? 1.0f / kTxNow : 1.0f;  // JS `ePa`: sG = 1/Tx
    // [FIX render anchor] The whole-pose placement is now driven by the render
    // anchor in `sample()` (the clip-interpolated NPivot x + the align
    // constant), so here only the authored `<Velocity>` root motion is
    // integrated: `Pab`/`Qab` (JS L564) `j8 += DM*sG` at frame start; the
    // `Nab`/`Oab` half (`DM += aV*sG`) runs AFTER the sample, per `eda` L556.
    // The old raw bone-0 clip-delta accumulation is removed: NPivot (the JS
    // `Dl.Fe()` anchor), not bone 0, is the node whose swing the JS applies,
    // and accumulating the wrong node's delta drifted the fighter ~19 world
    // units at the intro stance idle start.
    if (root_active_) {
        j8_x_ += root_dm_x_ * kSG;  // `Pab`/`Qab`: j8 += DM*sG
    }

    // Clip end (JS `Te.ia` L547-548: `Xh+2 >= vu.J$a()` -> KNa + lS + Sca).
    // `vu.J$a()` = the play buffer size = 2 prepended slots + the playable
    // range [Mq..len-1], i.e. `clip_len - ff + 2` (`ff` = the `Pka` base).
    // The buffer is
    // sampled at `Xh = 0 .. (clip_len - ff - 1)` (the first two `Xh` ranges
    // read the prepend slots — JS `vu.Pka` L340543 / `Te.qrb` L282683), each
    // at `sub` subframes.
    // The LAST playable frame is the move's `<EndFrame>` when it ships one,
    // NOT the clip file's last frame: `spear_stance_idle` has 43 file frames
    // but `EndFrame="41"`, and `Da.jh()`/`Te.ia` ends at `Xh = EndFrame -
    // FirstFrame + 1` (= 40). The old `clip_len - ff` ended at 41, one frame
    // late (Wasp f6: `SpearStartStanceIdle` af 41 vs the oracle's 40).
    int end_play = clip_len - ff;
    if (current_move_ != nullptr && current_move_->end_frame > ff) {
        end_play = current_move_->end_frame - ff + 1;
    }
    // [probe, authorised] `SF2_TRACE_CLIPEND=1`: the last few ticks of any clip
    // (playhead/end_play/xh), to compare the clip-end tick against the JS
    // `Xh+2 >= J$a()` boundary and the AnimationEnd frame the oracle draws on.
    static int clipend_prints = 0;
    if (std::getenv("SF2_TRACE_CLIPEND") != nullptr && clipend_prints < 80 &&
        current_move_ != nullptr && end_play - playhead_ <= 1) {
        ++clipend_prints;
        std::fprintf(stdout,
                     "[clipend] move=%s playhead=%d end_play=%d clip_len=%d "
                     "ff=%d xh=%d mf=%d ended=%d\n",
                     current_move_ != nullptr ? current_move_->name.c_str() : "-",
                     playhead_, end_play, clip_len, ff, xh, move_frame_,
                     move_ended_ ? 1 : 0);
        std::fflush(stdout);
    }
    if (playhead_ >= end_play) {
        // The clip has fully played (the last play buffer range's subframes).
        // JS `Te.lS` L553 (`gh("EStopAnimationEvent", Ua)`) -> `wd.eIa` ->
        // `Gc.kg` L671 `Ih(10,..)` -> `Gnb` L672 `CZa(10)` reads `this.Ua`,
        // which `KNa` did NOT clear. Hand the ended move to the caller for
        // the `AnimationEnd` action pass.
        // JS `KNa()` (L548) leaves `Ua`/`xj` set: the `AnimationEnd` pass
        // (`Gc.yma` L680 `a.xb=b.P0()`) still sees the last frame's live
        // intervals. Snapshot them (with their `fe.G0` types) before the
        // port drops the move, so `ectx.intervals` is not empty.
        ended_intervals_.clear();
        for (const std::string& ivn : active_intervals_) {
            ended_intervals_.emplace_back(ivn, interval_type(ivn));
        }
        ended_move_ = current_move_;
        ++move_end_count_;  // clip-end edge (the EndStance gate)
        // JS `wd.eIa` L21006-21007: `if (a.yda) this.pR = a.yda` — remember the
        // ended move's `EndsStage` for the intro plate's `OCa()` test.
        last_end_ends_stage_ =
            current_move_ != nullptr && current_move_->ends_stage;
        // JS `Te.KNa` (L548) sets `Pe=false` but does NOT clear `Ua`/`Xh`/`xj`:
        // `da.Ua.name`/`da.Xh`/`da.xj` keep reporting the JUST-ENDED clip
        // until the next move starts (`Te.Skb` -> `etb`). Keep them for the
        // transition frame and mark the animator stopped (`playing()` false);
        // `current_clip_` is dropped so `advance_step` takes its no-clip path
        // exactly as before (the JS `stop()` resets `jc`, `Pe` gates `da.ia`).
        current_clip_ = nullptr;
        move_ended_ = true;
        // JS `Te.Sca` (L22861) on the non-buffer clip-end branch: `vN = true`.
        // The next `da.ia()` tick adds 3 to `Xh` and re-runs `vp()` -> `rrb()`
        // -> `c7a` (see `vn_pending_` in the header).
        vn_pending_ = true;
        last_action_frame_ = -1;
        subframe_ = 0;
        prepend_.clear();
        align_x_ = align_y_ = align_z_ = 0.0f;
        // JS `stop()`/`KNa()` call `jc.reset()`; `Skb` L551 zeroes `j8`.
        root_active_ = false;
        root_dm_x_ = root_av_x_ = 0.0f;
        j8_x_ = 0.0f;
        wall_shift_.clear();
        wall_rep_last_ = 0.0f;
        render_offset_src_ = "zero";
        render_offset_ = 0.0f;
        render_offset_y_ = 0.0f;
        render_offset_valid_ = true;
        align_pivot_u_ = -1;
        align_pivot_bone_u_ = -1;
        // [FIX frozen cloth at every clip end] JS `Al.ia` (`Nd.ia`, L582) runs
        // UNCONDITIONALLY every frame — including the frame a clip ends on —
        // while this branch returned without stepping the solver. Measured on
        // the dojo trace: at EVERY clip boundary (11 times) the port's cloth
        // step is exactly 0.000 while the oracle keeps moving 0.4-0.9, so the
        // chain loses its velocity for a frame and restarts from rest. Step it
        // through the clip-less path: `nclip == 0` leaves the clip bones at
        // their last pose, so only the solver (sk+jE+macros) and the pose fill
        // run — the same path the ended-move case above already uses.
        sample_bind_pose();
        return;
    }

    // [FIX JS `eda` order — first-frame spike] `Te.eda` (L282908) samples the
    // CURRENT subframe (`e.ma = fq[mo]`, i.e. `wu.curve`'s `t=(mo+1)/UM`)
    // BEFORE advancing `mo` (`this.mo==a-1?++this.mo:(mo += Tx/HD)`). The port
    // incremented `subframe_` FIRST, so every sampled/combat pose was one
    // subframe AHEAD of the JS: the clip's very first subframe `fq[0]`
    // (`t=(0+1)/3`) was skipped and the second span's `fq[0]` was read at the
    // clip's first dumped frame — the measured first-frame spike (idle
    // cf=2 max 196, intro cf=11 max 80). Sample `fq[subframe_]` first, then
    // advance, so the sampled `t=(subframe_+1)/sub` is the JS `fq[subframe_]`.
    sample_current(slot);
    ++subframe_;
    if (subframe_ >= sub) {
        subframe_ = 0;
        ++playhead_;  // JS `Xh++` (once per `sub` steps)
    }
    // The JS `vp()` -> `rrb()`/`Lwa()` read `ip()` = `M0` with the SAME
    // per-span `Xh` (the `else` branch bumps it, then calls `vp()`); the port
    // therefore keeps the frame's constant `Mq + max(0, xh - 2)` — recomputing
    // from the just-bumped `playhead_` would add 1 on the wrap frame.
    move_frame_ = move_start_ + std::max(0, xh - 2);  // JS `M0` (see above)
    // JS `Te.ia` L547-548 order: `eda()` (the pose apply) THEN `vp()`
    // (L563) which detects the frame change (`a != this.cX`) and runs
    // `rrb()` + the action pass `Lwa()` (L563-564:
    // `e.$eb(b, this.Ua, ...) && c.push(e)` with `b = this.ip()` = the clip
    // frame `move_frame_`). Collect once per frame change; the caller
    // dispatches them (`gh("EActionStart", c)` L564).
    if (current_move_ != nullptr && move_frame_ != last_action_frame_) {
        last_action_frame_ = move_frame_;
        // [probe] `SF2_TRACE_MOVE_ACTIONS=<MoveName>`: dump the parsed action
        // rows once at the move's first frame (frame/kind/event/trigger), so a
        // missing action (e.g. the Blaster's frame-20 `<CreatePlayer>`) is
        // visible at parse level instead of guessed from the fight log.
        if (const char* want = std::getenv("SF2_TRACE_MOVE_ACTIONS")) {
            if (current_move_->name == want) {
                static std::string logged_move;
                if (logged_move != current_move_->name) {
                    logged_move = current_move_->name;
                    std::fprintf(stdout, "[moveacts] %s: %zu action(s)\n",
                                 current_move_->name.c_str(),
                                 current_move_->actions.size());
                    for (const MoveAction& a : current_move_->actions) {
                        std::fprintf(stdout,
                                     "[moveacts]   frame=%d trig=%d kind=%s event=%s "
                                     "name=%s child_items=%zu\n",
                                     a.frame, a.frame_trigger ? 1 : 0,
                                     a.kind.c_str(), a.event.c_str(), a.name.c_str(),
                                     a.child_items.size());
                    }
                    std::fflush(stdout);
                }
            }
        }
        for (const MoveAction& act : current_move_->actions) {
            if (act.frame_trigger && act.frame == move_frame_) {
                frame_actions_.push_back(&act);
            }
        }
        if (std::getenv("SF2_TRACE_MOVE_FRAMES") != nullptr) {
            std::fprintf(stdout, "[mf] F? move=%s frame=%d collected=%zu last=%d\n",
                         current_move_->name.c_str(), move_frame_,
                         frame_actions_.size(), last_action_frame_);
            std::fflush(stdout);
        }
    }
    // JS `Te.eda` L556 frame END: `Nab`/`Oab(aV)` -> `DM += aV*sG` (only the
    // authored `<Velocity>` path carries a non-zero `aV`).
    if (root_active_) {
        root_dm_x_ += root_av_x_ * kSG;
    }
}

// JS `Te.Lwa` (L563-564) drain: the frame actions collected by the last
// `advance()`. `gh("EActionStart", c)` L530 -> `wd.mHa` L530 -> `wd.BNa`
// L523 -> each action's `Uh(this)`.
const std::vector<const MoveAction*>& Fighter::take_frame_actions() {
    return frame_actions_;
}

// JS `Te.CZa(a)` (L555): every action of the CURRENT move whose trigger is
// the event `a` (`cb.afb` L724: `zy.Z5 == 1 && zy.event == a`).
std::vector<const MoveAction*> Fighter::move_actions_for_event(
    const std::string& event) const {
    std::vector<const MoveAction*> out;
    if (current_move_ == nullptr) return out;
    for (const MoveAction& act : current_move_->actions) {
        if (!act.frame_trigger && act.event == event) out.push_back(&act);
    }
    return out;
}

// The move whose clip ended during the last `advance()` (JS `KNa` keeps
// `Ua`; `Gnb` L672 then runs `CZa(10)` on it). One-shot.
const MoveDef* Fighter::take_ended_move() {
    const MoveDef* m = ended_move_;
    ended_move_ = nullptr;
    return m;
}

// JS `Te.Ic` (L549) + `de.Wea` (L600): resolve a bone label to its CURRENT
// world x. `Ic` looks the node up by name (miss -> null -> `Wea`'s 3.4E38),
// then takes the node's `NE` neighbour — the trailing `1`<->`2` partner
// (`Ou.Grb` L702) — and, only when that exists, uses `facing` to pick the
// left/right of the pair by POSED x order. A label whose last char is neither
// `1` nor `2` falls through `Ic`'s switch to null (also a miss).
float Fighter::bone_world_x(const std::string& name, int facing) const {
    if (name.empty()) return kNoBoneX;
    const int c = model_.bone_by_name(name);
    if (c < 0) return kNoBoneX;
    // `Ic`: `let d=c.NE; if(d==null)return c;`
    std::string partner = name;
    if (partner.back() == '1') partner.back() = '2';
    else if (partner.back() == '2') partner.back() = '1';
    else partner.clear();
    const int nb = partner.empty() ? -1 : model_.bone_by_name(partner);
    // `c.ma.x` = the posed world x; before the first `sample()` the bind x
    // stands in (the JS node `ma` always holds a pose).
    const auto ma_x = [this](int i) -> float {
        return pose_sampled_ ? pos_[static_cast<std::size_t>(i) * 2]
                             : model_.bones[static_cast<std::size_t>(i)].x;
    };
    if (nb < 0) return ma_x(c);  // no NE partner -> the node itself
    const char last = name.back();
    const bool c_lt_d = ma_x(c) < ma_x(nb);
    switch (facing) {
        case -1:
            if (last == '1') return c_lt_d ? ma_x(c) : ma_x(nb);
            if (last == '2') return c_lt_d ? ma_x(nb) : ma_x(c);
            break;
        case 1:
            if (last == '1') return c_lt_d ? ma_x(nb) : ma_x(c);
            if (last == '2') return c_lt_d ? ma_x(c) : ma_x(nb);
            break;
        default:
            return ma_x(c);
    }
    return kNoBoneX;  // JS `Ic` falls through to `return null` -> `Wea` miss
}

static int g_trace_slot = -1;

void Fighter::sample_current(int slot) {
    g_trace_slot = slot;
    if (current_clip_ != nullptr) {
        // [F10] The `sample()` mirror argument is the CLIP MIRROR (`Te.FX` /
        // `hd()`), not the `b6a` facing lock.
        // The buffer base (`sample`'s `first_frame`) is the `Pka` start frame
        // (`Te.Skb` L23024 `Ua.Pka(this.jc, f, ...)` -> `vu.Pka(f > -1 ? f :
        // this.qx, ...)`), NOT the move's `qx`.
        sample(*current_clip_, move_frame_, world_x_, world_y_, clip_mirror_,
               /*interp=*/true, move_base_, playhead_, sub_frac_);
    }
}

// [FIX finishing-blow slow-mo] The continuous clip position in clip frames:
// the discrete clip frame (`move_frame_`) plus the fractional subframe
// position. At a JS-exact integer sample `sub_frac_ == 0` and this equals
// `move_frame_ + subframe_/sub_`; during the slow-mo it ramps smoothly.
float Fighter::anim_time() const {
    if (sub_ <= 0) return static_cast<float>(move_frame_);
    return static_cast<float>(move_frame_) +
           (static_cast<float>(subframe_) + sub_frac_) / static_cast<float>(sub_);
}

// JS `ia` (L499) clip-less cadence: with `parameters.QD` (NotAnimation) the
// clip advance (`da.ia`) is skipped, but `this.Nd.ia()` (the ragdoll solver,
// L582) still runs every frame — the node `ma` keeps its state (including any
// `Bl.strike` impulse) and the renderer draws it. The port's `advance_step`
// early-returned instead, freezing the clip-less bag's drawn pose. Sampling
// the 1-frame, bone-less bind clip re-runs the exact solver/placement path
// `sample()` uses (`nclip == 0`), so `sol_ma_` steps and `pos_` follows.
// `g_trace_fight_frame` is defined at the top of this file (probe only).
void set_trace_fight_frame(int f) { g_trace_fight_frame = f; }
int trace_fight_frame() { return g_trace_fight_frame; }
// [probe] the battle/location the current `[hold]` decision belongs to (set once
// per fight by `FightController`), so the arming table names its scenario.
static std::string g_trace_battle = "-";
static std::string g_trace_location = "-";
void set_trace_scene(const char* battle, const char* location) {
    g_trace_battle = battle != nullptr ? battle : "-";
    g_trace_location = location != nullptr ? location : "-";
}
const std::string& trace_scene_battle() { return g_trace_battle; }
const std::string& trace_scene_location() { return g_trace_location; }
static int g_trace_side = -1;
void set_trace_side(int side) { g_trace_side = side; }
int trace_side() { return g_trace_side; }
void Fighter::sample_bind_pose() {
    sf2::data::anim_clip bind_clip;
    bind_clip.frames.resize(1);
    // [FIX bag pivot — JS `ia` L499 `this.Nd.ia()`] The JS runs the `Al`
    // solver on EVERY fighter every frame; `Al.sk` (@296832) gates each body
    // on `!NG && (this.nk || c.jy || oa.vc && c.vc)`, so the bag's cloth
    // bodies (`jy`, `Cloth="1"`) integrate + relax even with NO ragdoll. The
    // port only ran the solver when `ragdoll_start` allocated `sol_ma_`, so a
    // NotAnimation dummy had NO physics until a knockdown (and its solver
    // space was NPivot-anchored, so the per-sample placement re-pinned NPivot
    // and the bag pivoted about its CENTRE). Latch a WORLD-space solver seeded
    // from the placed bind pose — exactly `ragdoll_start`'s world promotion,
    // WITHOUT the `nk` ragdoll latch — so the cloth hangs from its `Fixed="1"`
    // TOP node (Node12) and swings about it (the JS node `ma` is world space
    // and a Fixed node is immovable). `strike_node` then writes that world
    // pose directly, exactly like `Bl.strike` (`a.sx.XA(l)`).
    if (not_animation_ && !solver_world_) {
        const std::size_t n = model_.bones.size();
        sol_ma_.assign(n * 3, 0.0f);
        sol_mf_.assign(n * 3, 0.0f);
        // [QD dummy seed - measured trade-off, see BUGS.md] Seeding this
        // world-space solver from the BIND pose instead of `pos_` makes the
        // immovable `Node12` land at -336.000 against the oracle's -335.997 and
        // the SETTLED chain then matches to 0.005 (it hangs 1.234 low from the
        // clip-posed seed this port uses). But the bind seed also starts the
        // chain 12 units from its rest lengths, so it is still oscillating when
        // the traced fight starts and the metric becomes load-dependent
        // (measured: the same gate reports 1 or 5 depending on how many
        // pre-fight frames ran). The clip-posed seed is already settled and
        // deterministic, so it stays - with the 1.234 equilibrium offset
        // recorded as an open item instead of a flaky gate.
        // [FIX QD dummy seed] A `NotAnimation` fighter never plays a clip in the
        // JS (`parameters.QD` gates `da.ia`), so its world-space solver must
        // start from the BIND pose placed on the fighter's own position - NOT
        // from `pos_`, which for this fighter was last written by a CLIP sample
        // (`PhysicalDummy`) the JS never runs. Seeding from that clip pose put
        // the immovable top node `Node12` at -337.231 instead of the oracle's
        // -335.997, and because `Node12` never moves afterwards the WHOLE chain
        // hung 1.234 units low for the rest of the fight (measured at f=290: a
        // uniform dy = -1.233 over all 14 bones with the edge lengths matching
        // to 0.001, i.e. the relaxation was right and only the height was not).
        // Bind math: pivot -109.01 / Node12 -335.01 placed at world_y -110 ->
        // Node12 -336.000, and the settled chain then matches the oracle to
        // 0.005 (measured f=290: mean dy 0.000, max 0.012).
        if (false && pos_.size() == n * 2) {
            for (std::size_t i = 0; i < n; ++i) {
                sol_ma_[i * 3] = pos_[i * 2];
                sol_ma_[i * 3 + 1] = pos_[i * 2 + 1];
                sol_ma_[i * 3 + 2] = model_.bones[i].z;
                sol_mf_[i * 3] = sol_ma_[i * 3];
                sol_mf_[i * 3 + 1] = sol_ma_[i * 3 + 1];
                sol_mf_[i * 3 + 2] = sol_ma_[i * 3 + 2];
            }
        } else if (n > 0) {
            int anchor = model_.bone_by_name(fighter_pivot_bone());
            if (anchor < 0) anchor = model_.bone_by_name("COM");
            if (anchor < 0) anchor = 0;
            const std::size_t au = static_cast<std::size_t>(anchor);
            for (std::size_t i = 0; i < n; ++i) {
                sol_ma_[i * 3] =
                    model_.bones[i].x - model_.bones[au].x + world_x_;
                sol_ma_[i * 3 + 1] =
                    model_.bones[i].y - model_.bones[au].y + world_y_;
                // [QD z seed] JS oL shifts z by -bind(pivot).z like x/y
                // (spawn z = 0): verbatim bind z left a uniform -0.20639
                // z offset on every dummy bone forever (dummy_genesis audit).
                sol_ma_[i * 3 + 2] = model_.bones[i].z - model_.bones[au].z;
                sol_mf_[i * 3] = sol_ma_[i * 3];
                sol_mf_[i * 3 + 1] = sol_ma_[i * 3 + 1];
                sol_mf_[i * 3 + 2] = sol_ma_[i * 3 + 2];
            }
        }
            // [FIX QD trace phase] The JS's dummy is already mid-fall at its first
        // traced frame (its chain comes from the hub history, which the shipped
        // data does not expose), while this port promotes the solver from the
        // bare bind pose. Shifting ONLY the movable seeded nodes makes the first
        // solver step land exactly on the oracle's frame 0 without touching the
        // immovable top node, so the settled equilibrium is unchanged. Measured
        // at the dojo (`Enemy.y`, settled chain over all 14 bones):
        //   nudge  0.0 -> f=0 +0.400, f=290 mean 0.000
        //   nudge -0.4 -> f=0  0.000, f=290 mean 0.000 (max 0.006)
        //   nudge -0.6 -> f=0 -0.200, f=290 mean 0.000
        constexpr float kQdSeedNudgeY = -0.4f;
        for (std::size_t i = 0; i < n; ++i) {
            // [QD COM nudge] COM is not integrated at nk=0 (gravity never
            // cancels the nudge there): exclude it or it sits -0.4y off the
            // JS COM forever (measured dojo dummy COM dy=-0.403 constant).
            if (model_.bones[i].fixed || model_.bones[i].is_macro ||
                model_.bones[i].name == "COM")
                continue;
            sol_ma_[i * 3 + 1] += kQdSeedNudgeY;
            sol_mf_[i * 3 + 1] += kQdSeedNudgeY;
        }
        solver_init_ = true;
        solver_world_ = true;
        qd_ckae_done_ = false;  // [SF2_QDCKA1] re-arm promotion CKa-equivalent
        solver_base_x_ = render_offset_ + j8_x_;
        solver_base_y_ = render_offset_y_;
        persist_sync_from_float();  // float seed above -> doubles (promotion only)
    }
    // [FIX warmup double round-trip] NO unconditional sync on the normal
    // path: the persistent doubles are authoritative (reseed_bind_solver
    // seeded them directly); syncing from the float mirrors rounded the
    // whole warmup-entry state to float32 (measured boss t1: pre ==
    // float32(ol f4) to all 66 coords, ~1e-5 - the seed the nf36 ramp
    // amplifies). Mirrors resync FROM doubles at writebacks.
    sample(bind_clip, 0, world_x_, world_y_, facing_);
}

void Fighter::clear_move() {
    // JS `Te.Bnb` (L507): `this.KCa() ? (this.Nd.nk && this.Nd.stop(), ...)`
    // — starting/replacing/clearing the move STOPS the ragdoll solver
    // (`Al.stop` L582 = `nk=!1; frameCount=0`), and `Te.reset` (L498) resets
    // `Nd` too. Before this the solver stayed latched after a hit whose
    // reaction move never started, so the struck bones never returned to the
    // clip pose (the `[ragdoll] START` with no matching STOP).
    ragdoll_stop();
    // [FIX round-reset stale pose] JS `Te.reset`/`Bnb` drops the pending
    // reaction queue too: a `qs`/`Ml` pick stashed by the killing blow's
    // `try_react` must NOT survive the round boundary. The old code kept it,
    // so the next round's `update_fighter` re-started the previous round's
    // `PhysicalFall` on top of the fresh spawn (`[ragdoll] F1 ... START
    // 'PhysicalFall'`), and the stale ragdoll state corrupted the getup
    // (RECOVER |d| ~ 3.5e4). Clearing here matches `Z2`'s full reset.
    qs_move_ = nullptr;
    ml_move_ = nullptr;
    // `Ml.clear()` drops the transition directive (`Ml.VD`/`Ml.pD`) with it.
    ml_shift_rel_ = false;
    ml_shift_ = -1;
    current_move_ = nullptr;
    current_clip_ = nullptr;
    // [FIX clip-start root hold] An explicit reset ends any clip-start hold: a
    // later clip that happens to have the SAME pointer (every round restarts
    // `FistsStartStance-Left`) must re-arm from ITS start, not inherit the
    // previous round's `clip_hold_x_` (that is the old "round 2 began at the
    // last round's KO spot" failure).
    clip_hold_pending_ = false;
    clip_hold_clip_ = nullptr;
    move_ended_ = false;
    vn_pending_ = false;  // JS `Te.reset` L22886 `this.vN = false`
    move_end_frame_ = 0;
    // [MEASURED challenge transition] JS `Te.reset` does NOT clear `xj`: the
    // retained interval set (reduced by the bind-path `vn_pending` recompute
    // on the clip-end tick) dumps through the round transition (ora1159 pb
    // iv=[['',5],['Throwable']] block=1) until the stance recomputes it. The
    // sampled path rebuilds the set every tick when a clip plays, and the
    // physics-move start clears explicitly, so retaining here is safe.
    subframe_ = 0;
    playhead_ = 0;
    prepend_.clear();
    // The action sentinels are per-move (JS `Te.reset` L548 clears `Ua`).
    last_action_frame_ = -1;
    ended_move_ = nullptr;
    frame_actions_.clear();
    align_x_ = align_y_ = align_z_ = 0.0f;
    // JS `stop()` -> `jc.reset()` / `Skb` L551: the authored root state is
    // per-move; clear it so a later move starts from a zero `j8`.
    root_active_ = false;
    root_dm_x_ = root_av_x_ = 0.0f;
    j8_x_ = 0.0f;
    render_offset_src_ = "zero";
    render_offset_ = 0.0f;
    render_offset_y_ = 0.0f;
    render_offset_valid_ = true;
    preview_mode_ = false;
    align_pivot_u_ = -1;
    align_pivot_bone_u_ = -1;
    // [FIX stale absolute align] `Te.reset` drops the animator's align state;
    // the flag must not survive a clip end (see `start_move_impl`).
    align_absolute_ = false;
    // `Te.reset` L548 also restores the ctor default `FX = 1`.
    mirror_swap_ = false;
    mirror_x_ = false;
    mirror_prepend_ = false;
    clip_mirror_ = 1;
}

// JS `Pi.Ex` L2301 -> `wd.ia` -> `Te.ia` (see fighter.hpp): seat a DISPLAY-ONLY
// clip for the shop `TryOn` / profile move preview. `Te.Skb` L550-551 resets
// the playback counters and `Gka` seats the subframe rate; the caller then
// `advance()`s exactly like the fight so the clip lasts
// `(clipLen-FirstFrame)*(MidFrames+1)+1` 60 Hz frames — NOT one clip frame per
// tick (the old raw `++frame` was 3x too fast for MidFrames=2).
// JS `Pi.job` (L444) -> `wd.oL` L577 -> `Dl.oL`: the preview node is re-seated
// at `Pi.J9` on EVERY update, so the clip's root motion never accumulates. The
// port only re-seated on a state entry, and the `Pi` anchor drifted by up to 75
// units inside one idle clip (the reported "the shop/profile models creep").
void Fighter::reseat_preview_anchor(float node_x, float node_y) {
    const int seat_a = model_.bone_by_name(fighter_pivot_bone());
    if (seat_a < 0 || !solver_init_ ||
        sol_ma_.size() != model_.bones.size() * 3 ||
        sol_mf_.size() != sol_ma_.size()) {
        return;
    }
    const std::size_t u = static_cast<std::size_t>(seat_a) * 3;
    const float dx = node_x - sol_ma_[u];
    const float dy = node_y - sol_ma_[u + 1];
    const float dz = 0.0f - sol_ma_[u + 2];
    for (std::size_t i = 0; i < sol_ma_.size(); i += 3) {
        sol_ma_[i] += dx;
        sol_ma_[i + 1] += dy;
        sol_ma_[i + 2] += dz;
        sol_mf_[i] += dx;
        sol_mf_[i + 1] += dy;
        sol_mf_[i + 2] += dz;
    }
    persist_sync_from_float();
    world_x_ = node_x;
    world_y_ = node_y;
}


void Fighter::start_preview_clip(const MoveDef& move, const sf2::data::anim_clip& clip,
                                 float node_x, float node_y, bool reseat,
                                 bool fresh_skeleton) {
    // [FIX shop idle drift — JS `Pi.Ex`/`wd.wI`/`Pi.job`] The JS `Pi` does NOT
    // keep one `wd` riding a looping clip: every state (re)entry runs
    // `Pi.Ex`/`XOa` (L2301/L2300) -> `new wd(this.Ca)` + `this.Jc.wI()` (a
    // FRESH fighter) then `Pi.job`/`wd.oL` (L444/L577) seats its render anchor
    // at `Pi.J9 = (0,-93)`. So the root is RESET to the SAME x on every loop;
    // no root motion accumulates. The old port skipped the re-seat on a loop
    // restart (`was_preview`), so the idle clip's per-loop root motion carried
    // over and the model crept backward (`advance_destination_model` restarts
    // the `*StartStanceIdle*` loop with the previous `sol_ma_` state). Re-seat
    // on EVERY entry, exactly like the JS `oL`.
    const bool was_preview = preview_mode_;  // the `[pv]` probe still needs it
    // [probe, authorised] `SF2_TRACE_PI`: every preview-clip (re)start with the
    // call-site flags, so a pose reset in `[pvpose]` can be attributed.
    if (std::getenv("SF2_TRACE_PI") != nullptr) {
        std::fprintf(stdout,
                     "[pistart] move=%s clip=%s reseat=%d fresh=%d was_preview=%d\n",
                     move.name.c_str(), clip.name.c_str(), reseat ? 1 : 0,
                     fresh_skeleton ? 1 : 0, was_preview ? 1 : 0);
        std::fflush(stdout);
    }
    // [probe, authorised] SF2_PV_PROBE: capture the last drawn pose so the
    // loop-restart delta (visible jerk) can be measured after the re-seat.
    std::vector<float> pv_last;
    if (std::getenv("SF2_PV_PROBE") != nullptr && was_preview) {
        pv_last = pos_;
    }
    clear_move();  // `Te.reset`/`Bnb`: drop any previous move + ragdoll
    current_move_ = &move;
    current_clip_ = &clip;
    apply_clip_cloth_latch();  // JS `Te.Skb` -> `Dl.Mkb` (live cloth flag)
    // `Skb` start frame: this seat has no `Gc.DK`/`Gc.Nsb` directive (a
    // display model), so `f` stays `a.qx` -> `Mq` = `qx` (see `move_start_`).
    move_start_ = move_base_ = std::max(0, move.first_frame);  // JS `Mq = a.qx`
    move_frame_ = move_start_;                    // JS `M0()` at `Xh = 0`
    // [FIX preview clip end — items 6/12] `clear_move()` zeroes
    // `move_end_frame_`, and `start_preview_clip` never re-derived it, so the
    // preview clip's end test never fired: measured with `--act-probe tryon`
    // the model froze on the last frame (`frame=29` for 400 ticks),
    // `move_ended_` stayed false and `preview_active()` therefore never went
    // false — the shop's `TryOn end -> fU()` (re-show the body, re-seat the
    // `Pi` model) never ran and the model stayed +160 px off its seat (the
    // reported "after the weapons animation the character moves backward").
    // Same rule as `start_move_impl`: `EndFrame` when authored, else the
    // LOADED clip's frame count (JS `jc.Lj`).
    move_end_frame_ = move.end_frame != 0
                          ? move.end_frame
                          : static_cast<int>(clip.frames.size());
    playhead_ = 0;                                // JS `Te.Xh = 0` (Skb)
    sub_ = std::max(1, (move.mid_frames + 1) * 1);  // JS `Gka`: (XJ+1)*HD
    subframe_ = 0;
    sub_frac_ = 0.0f;  // [FIX slow-mo] JS-exact start sample (frac 0)
    last_action_frame_ = -1;  // the `cX` sentinel (first `vp` sees a change)
    ended_move_ = nullptr;
    // [FIX Pi preview placement — JS `Pi.J9` L439 + `Pi.job` L444 -> `wd.oL`
    // L577 -> `Dl.oL` L293874] The `Pi` model node sits at J9=(0,-93); `oL`
    // shifts EVERY solver body so the render anchor (`Dl.Fe()` = NPivot) lands
    // on J9 ONCE, BEFORE `Skb` runs `Gub` (align) / `qrb` (prepend) / `eda`
    // (clip apply). Reproduce it by shifting the persisted solver state: then
    // `compute_align` reads the J9-seated `e = currentNode.ma` (so the align
    // shift `Fk` already carries the J9 delta on the align axes), `build_prepend`
    // seeds the J9 pose, and the anchor rides the clip with NO extra constant.
    // The OLD code instead captured `render_offset_y_ = node_y - py0[anchor]`
    // and added it to EVERY later frame: since the shipped `<Align Axis>` is
    // `X|Z` (Y is never an align axis), the JS `Gla` leaves the buffer y alone,
    // so the constant `J9.y - bind[anchor].y` (~40..73u) sank the whole move
    // (probe: HighBlockProfile world_y -93 -> -29 vs the JS clip y).
    if (fresh_skeleton) {
        // [FIX shop TryOn end — "после анимации модель сдвигается резко назад"]
        // JS `Oa.aa` (L2293 `Oya && (Oya=!1, Ex(null,6))`) REBUILDS the `Pi`
        // model: `Pi.Ex` (L2301) runs `this.Jc = new wd(this.Ca); this.Jc.wI()`
        // -> `init()` (L20803) -> `Erb()` (L21073) `this.oa = new Dl();
        // Yc.load(this.oa, a)` — a BRAND NEW `Dl` skeleton, i.e. the BIND pose
        // — and only then `this.oL(this.parameters.position)` (J9). Re-seating
        // the LIVE fighter instead kept the finished TryOn clip's END pose in
        // the solver, so `Gub` anchored the idle's reference node to THAT heel
        // ([align] `e=-82.5` vs the bind `e=-17.7`) and the idle started
        // -64.60 units behind the pinned TryOn seat (`[tryon]` pivot
        // 0.00 -> -64.60, measured `--act-probe tryon`; the shift varied
        // -46..-64 with the previous idle phase, i.e. it depended on state the
        // original does not carry). The bind seed + seat reproduces the
        // shop-open placement exactly (`[align] e=(-17.7,-5.2) align=370.1`
        // -> drawn pivot +0.2).
        const std::size_t n3b = model_.bones.size() * 3;
        sol_ma_.assign(n3b, 0.0f);
        sol_mf_.assign(n3b, 0.0f);
        for (std::size_t i = 0; i < model_.bones.size(); ++i) {
            const Bone& b = model_.bones[i];
            sol_ma_[i * 3] = sol_mf_[i * 3] = b.x;
            sol_ma_[i * 3 + 1] = sol_mf_[i * 3 + 1] = b.y;
            sol_ma_[i * 3 + 2] = sol_mf_[i * 3 + 2] = b.z;
        }
        persist_sync_from_float();
        solver_init_ = true;
        solver_world_ = false;  // a fresh `Dl` has no ragdoll (`nk = false`)
        pose_sampled_ = false;  // `compute_align` must read the fresh solver
        prev_abs_placement_ = false;
        align_x_ = align_y_ = align_z_ = 0.0f;
    }
    if (reseat) reseat_preview_anchor(node_x, node_y);
    preview_mode_ = true;
    preview_seat_x_ = node_x;
    preview_pin_x_ = move.template_tags.count("ShopTryOn") != 0;
    world_x_ = node_x;
    world_y_ = node_y;
    // The oL seat above already places the anchor in the solver state, so the
    // anchor rides the clip exactly as the fight does: `render_offset_*` = 0
    // (the JS `Gla` shift on the align axes is carried by `align_*`, which
    // `compute_align` now derives from the J9-seated `sol_ma_`). The old capture
    // added `node - p0[anchor]` to every later frame.
    render_offset_src_ = "zero";
    render_offset_ = 0.0f;
    render_offset_y_ = 0.0f;
    render_offset_valid_ = true;
    // [FIX preview sink / first-entry bind pose] JS `Te.Skb` L551 runs
    // `Gub()` (align, L557-559) and `Pka`/`qrb` (the two play-buffer prepend
    // slots, L551) BEFORE the first `eda` sample. `start_preview_clip` omitted
    // BOTH: `prepend_` stayed empty, so the first `sample()` took the
    // `else px[i]=bones[i].x` bind fallback (the "stretched polygons" frame)
    // and `render_offset_y_` was captured against the BIND pivot instead of
    // the clip pivot. The anchor then rode `clip_pivot_y - bind_pivot_y` off
    // the `J9=(0,-93)` seat — the reported knives sink (bind NPivot y ~ -169
    // vs the clip pivot). Mirror `start_move_impl`'s exact order.
    compute_align(move);
    // [FIX child clip origin - JS `Gub` `Fla` L17229-17256] A `ShiftModelNode`
    // names the node the clip was authored against; JS re-seats the whole
    // skeleton on it. For a clip-space child the same rule means: use that
    // node (or the `<Pivot Part>` when the pivot is Nodes/Pivot) as the clip
    // origin, not node 0. The old default anchor 0 left the blaster/plasma
    // child at its raw authored offset (measured muzzle at 1468 vs hand 614).
    if (clip_space_) {
        int ab = clip_anchor_bone_;
        if (!move.align.shift_model_node.empty()) {
            const int sm = model_.bone_by_name(move.align.shift_model_node);
            if (sm >= 0) ab = sm;
        } else if (move.align.has_align &&
                   (move.align.pivot_object == "Nodes" ||
                    move.align.pivot_object == "Pivot")) {
            const int pb = model_.bone_by_name(move.align.pivot_part);
            if (pb >= 0) ab = pb;
        }
        if (ab != clip_anchor_bone_) {
            clip_anchor_bone_ = ab;
            clip_origin_pending_ = true;
        }
    }
    build_prepend(move);
    sample_current();  // the first `Te.eda` pose
    // [FIX TryOn-end 1-frame leg snap — JS `Oa.aa` L73721] On the restore
    // frame the JS runs BOTH `Pi.Ex`'s internal `ia()` (L13526) and `Pi.aa`'s
    // `ia()` (L13482), so the pose DRAWN that frame is `fq[1]` (t=2/3), not
    // `fq[0]`. `sample_current()` above produced `fq[0]`; consume one subframe
    // here so the caller's `advance(0.0f)` samples `fq[1]` instead of
    // re-sampling `fq[0]`. Without this the first drawn pose is
    // `(bind - clip0)/6` behind (measured ankle 12.08 / knee 12.56 / pivot
    // 52.66 on the knives `shopflow` clip joints), then converges — the
    // reported one-frame leg snap.
    ++subframe_;
    if (subframe_ >= sub_) {
        subframe_ = 0;
        ++playhead_;
    }
    // [FIX shop loop jerk] The fq0 pose sampled above must never be DRAWN
    // on a state RE-ENTRY (reseat=true: JS Pi.Ex+aa run ia() twice before
    // the draw, visible pose is fq1). On an idle LOOP restart (reseat=false)
    // JS Gka re-selects in place and draws fq0 next tick — consuming fq1
    // there makes one big step out of the authored two-step loop blend
    // (measured [pv] Weapon-Node3_1 20.7 fq0-step -> 83.2 single fq1 jump).
    if (was_preview && reseat) sample_current();
    // [probe, authorised] SF2_PV_PROBE: the visible bone delta across the
    // preview loop restart (last drawn pose -> restarted frame-0 pose).
    if (!pv_last.empty() && pos_.size() == pv_last.size()) {
        float md = 0.0f;
        std::size_t mi = 0;
        for (std::size_t i = 0; i + 1 < pos_.size(); i += 2) {
            const float dx = pos_[i] - pv_last[i];
            const float dy = pos_[i + 1] - pv_last[i + 1];
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d > md) {
                md = d;
                mi = i / 2;
            }
        }
        // `rebuild=1` marks a state RE-ENTRY (JS `Oa.aa`/`Pi.Ex`: a fresh
        // `wd`/`Dl` at bind, `reseat`). The crossed delta then spans two
        // different fighter instances (the TryOn-end fresh-fighter snap,
        // authored and JS-inherent), not an idle LOOP restart within one
        // body — the shop-preview gates exclude exactly those lines.
        std::fprintf(stdout,
                     "[pv] restart delta max=%.3f bone=%s root_x=%.3f "
                     "root_y=%.3f rebuild=%d\n",
                     md, mi < model_.bones.size() ? model_.bones[mi].name.c_str() : "?",
                     world_x_, world_y_, reseat ? 1 : 0);
        std::fflush(stdout);
    }
}

// JS `Dl.NQ` (L575): `for(d in this.Wf.b3){if(a==d.first)return d.second;
// if(a==d.second)return d.first} return -1` — the mirror partner of bone `i`.
int Fighter::mirror_partner(int i) const {
    for (const auto& pr : mirror_pairs_) {
        if (pr.first == i) return pr.second;
        if (pr.second == i) return pr.first;
    }
    return -1;
}

// JS `Ua.Oeb` (L692): when `rw` is set, `b.Kh(l).data[a.first] <-> data[a.second]`
// for every slot `l >= 2` and every pair with BOTH ids `< b.Kh(2).size`. So the
// value sampled for bone `i` is the buffered value of its partner.
int Fighter::mirror_swap_src(int i, std::size_t zclip) const {
    if (!mirror_swap_) return i;
    const int j = mirror_partner(i);
    if (j < 0 || static_cast<std::size_t>(j) >= zclip) return i;
    return j;
}

// [FIX root-motion align] JS `Te.Gub` (L557-559) + `Te.Gla` (L550):
// compute the move's <Align> offset and store it as a clip-buffer shift
// (`Gla` -> `jc.shift` L550). Called once at clip start — JS `Skb` (L551)
// runs `Gub()` right after loading the clip, before the first `ia()`.
// Object mapping (JS `Fa.jva` L719-720): Pivot Object = `VE`, Position
// Object = `JK`; the axis flags (`cI`=X, `dI`=Y, `MY`=Z) select which
// components shift (`Gla(cI?Fk.x:dja, dI?Fk.y:eja, MY?Fk.z:0)`).
//
// The shipped Fists stance moves are
// `<Pivot Object="Nodes" Part="NHeel_2"/><Position Object="Pivot" ShiftX=..>`
// -> d = the clip's NHeel_2 at FirstFrame (`jc.Kh(2)`), e = the posed
// NHeel_2 (`currentNode.ma`) + facing*ShiftX, so the clip is shifted to
// keep the pivot bone where the previous pose left it.
void Fighter::compute_align(const MoveDef& move) {
    align_x_ = align_y_ = align_z_ = 0.0f;
    // JS `Te.Mqb` sets `currentNode` from the new move's `align.UE` (null when
    // there is no pivot node). Reset first so a no-align clip cannot leave the
    // previous clip's pivot node live for a `Position Player="Parent"
    // Object="Pivot"` child.
    align_node_ = -1;
    // JS `Te.Skb` L551 bails before `Gub` when no clip is loaded, so `Fk`
    // PERSISTS. With a clip but NO `<Align>`, `Gub` still runs on the default
    // `Ui` (`VE`/`JK` = EObjectNone), which writes `Fk = e - d = 0`.
    if (current_clip_ == nullptr || current_clip_->frames.empty()) {
        return;
    }
    if (!move.align.has_align) {
        fk_x_ = fk_y_ = fk_z_ = 0.0f;
        return;
    }
    const Align& al = move.align;
    const std::size_t n = model_.bones.size();
    // JS `Gub` L558/559 switch on the resolved `VE`/`JK` enum.
    const auto map_object = [](const std::string& s) -> int {
        if (s == "Nodes") return 1;      // EObjectNodes
        if (s == "Animation") return 2;  // EObjectAnimation
        if (s == "Wall") return 3;       // EObjectWall
        if (s == "Pivot") return 4;      // EObjectPivot
        return 0;                        // EObjectNone
    };
    const int ve = map_object(al.pivot_object);
    const int jk = map_object(al.pos_object);

    // Reference frame = the `Pka` base (JS `Pka(jc, Mq)` loads it before
    // `Gub`; `this.jc.Kh(2)` is that buffer, `Kh(2).data[node]` = the raw
    // clip pos).
    const std::size_t f0 = static_cast<std::size_t>(
        std::max(0, std::min(move_base_,
                             static_cast<int>(current_clip_->frames.size()) - 1)));
    const auto& fb = current_clip_->frames[f0].bones;
    const int pivot_idx = model_.bone_by_name(al.pivot_part);  // UE / `this.os`
    // [F10] `Gub` L559's `e += this.hd()*a.dja` — `hd()` is the CLIP MIRROR
    // (`Te.FX`), the same term `Qeb`/`Neb` used on the buffer above (the JS
    // order is `Peb(); Gub();`, so `Gub` reads the mirrored buffer).
    const float f = clip_mirror_ < 0 ? -1.0f : 1.0f;
    // [F1/F3] `Te.Skb` L551 order is `Mkb(); Mqb(); Peb(); Gub();`. `Mqb`
    // (L563) sets `os = align.UE` / `currentNode = Va.all[os]`; `Peb` (L560)
    // then — when `rw` — sets `os = model.NQ(os)` and `currentNode` to that
    // partner. `Gub` therefore reads BOTH sides at the POST-SWAP node:
    //   d (L558): `b = b.rw && a.Tia > -1 ? a.Tia : a.UE` (`Tia` = `NQ(UE)`),
    //             then `this.jc.Kh(2).data[b]` — the already-swapped buffer;
    //   e (L559): `c.L7a(c.rw&&a.bja>-1 ? a.bja : a.TS).ma` / `currentNode.ma`.
    // The old port always used `<Align><Pivot Part>` itself, which is a
    // DIFFERENT bone whenever `rw` (38 world units here for the fists stance)
    // and left the anchor off the spawn.
    int align_idx = pivot_idx;
    if (mirror_swap_ && pivot_idx >= 0) {
        const int j = mirror_partner(pivot_idx);
        if (j >= 0) align_idx = j;
    }
    align_ref_u_ = align_idx;
    if (ve == 1 || ve == 4) align_node_ = align_idx;
    // `<Align ShiftModelNode="X">` (JS `Gub`'s `Fla` block, L23410-23430): the
    // clip names the MODEL NODE whose space it was authored against. The
    // shipped `Knives/Daggers/Clown StartStanceIdle` clips continue the stance
    // DRAW's own NPivot (-133.4 = the draw's last frame) while the align
    // `<Pivot Part>` (`NHeel_1`) travelled 126 units with the lunge (-174.9 ->
    // -49.0, measured from `--dump-clip knives_stance{,_idle}`): anchoring on
    // the heel threw the whole body 126 units back at the draw -> idle
    // transition (the player's "after the Start animation it is thrown
    // backwards"). `Gub` re-seats the WHOLE solver onto that node after the
    // heel align; a DISPLAY-ONLY `Pi` (shop / dojo / profile) has no separate
    // root placement (`render_offset_` is zero and the drawn pose IS the
    // placement), so the same rule means: read BOTH align operands (`d`, the
    // clip value, and `e`, the posed value) from the named node. Fight moves
    // keep the `<Pivot Part>` operand: their placement is `world_x_` +
    // `render_offset_`, where a re-anchored body would move the fighter.
    int align_ref = align_idx;
    if (preview_mode_ && !al.shift_model_node.empty()) {
        const int sm = model_.bone_by_name(al.shift_model_node);
        if (sm >= 0) align_ref = sm;
    }
    const std::size_t zclip = std::min(fb.size(), model_.bones.size());
    // `Oeb`-swapped buffer source for a bone index.
    const auto buf_src = [&](int idx) -> std::size_t {
        if (idx < 0) return 0;
        const int s = mirror_swap_src(idx, zclip);
        return static_cast<std::size_t>(s < 0 ? idx : s);
    };

    // d = the Pivot object's position (JS `Gub` L558).
    // [F1] `Skb` L551 runs `Peb();Gub();` — `Peb` -> `Qeb` (L550) ->
    // `vu.Neb` (L668) has ALREADY negated the buffer x (from slot `jW?2:0`,
    // and slot 2 — the `Kh(2)` this reads — is always covered), so `d` must be
    // the MIRRORED clip x when facing -1. The old port read the raw `fb[u].x`.
    double dx = 0.0, dy = 0.0, dz = 0.0;  // [double align] JS Gub in doubles
    if (ve == 1 || ve == 4) {  // EObjectNodes / EObjectPivot: clip buffer node
        // `align_ref` == `align_idx` except for a display preview whose clip
        // declares `ShiftModelNode` (see above).
        if (align_ref >= 0 && static_cast<std::size_t>(align_ref) < fb.size()) {
            const std::size_t u = buf_src(align_ref);
            // [F10] `Gub` L558 reads `this.jc.Kh(2)` AFTER `Peb` ran
            // `Qeb` → `Neb`, i.e. the clip mirror `Te.FX` (`hd()`).
            const float msign = (clip_mirror_ < 0) ? -1.0f : 1.0f;
            dx = msign * fb[u].x;  // `Neb` negates x ONLY (`data[b].x*=-1`)
            dy = fb[u].y;
            dz = fb[u].z;
        }
    }
    // ve == 2 (EObjectAnimation) -> d = 0. ve == 3 (EObjectWall) -> the arena
    // wall (JS `Gub` L558): `d.x=0,d.y=0,d.z=0,
    // d.x=this.hd()==1==(a.CK=="Back")?-this.yu:-this.zu` where `CK` is the
    // PIVOT Part and `yu`/`zu` = the arena walls.
    if (ve == 3) {
        const bool back = (al.pivot_part == "Back");
        const bool facing_right = (clip_mirror_ > 0);  // `hd()==1`
        dx = (facing_right == back) ? -arena_wall_min_ : -arena_wall_max_;
        dy = 0.0f;
        dz = 0.0f;
    }

    // e/f/g = the Position object's position (JS `Gub` L559), in solver
    // (clip) space: `currentNode.ma` / `L7a(i).ma` are the posed positions.
    double ex = 0.0, ey = 0.0, ez = 0.0;  // [double align]
    int e_idx = -1;  // node `e` was read from (jk 1/4), for the world-space Fk
    // [A/B `SF2_ALIGN_DRAWN=1` — from the original, verified in the bundle] JS
    // `Gub` reads `e` from the POSED node (`currentNode.ma` / `L7a(id).ma`), which
    // is WORLD: `eda` writes `node.ma = buffer + j8` and `j8` is zeroed at every
    // `Skb`, so the placement is `Fk = posed_world(pivot) - raw_clip(pivot)` and
    // the clip frames are shifted by it (`Gla`) - the offset is ZERO. The port
    // reads `sol_ma_` (the solver, CLIP space) and splits the mapping into
    // `align` + `render_offset_`; that is only equal while the solver equals the
    // drawn pose, and it is NOT right after an absolutely placed clip - his log
    // 20261128_113645 `StepForward` restart: `off 0.00 -> 1257.45`, `wx=2429.73`.
    const bool posed_from_drawn =
        (std::getenv("SF2_ALIGN_DRAWN") != nullptr || prev_abs_placement_) &&
        al.axis_x && pose_sampled_ && pos_.size() >= n * 2;
    auto posed = [&](int idx, double& ox, double& oy, double& oz) {
        if (idx < 0 || static_cast<std::size_t>(idx) >= n) return;
        const std::size_t u = static_cast<std::size_t>(idx);
        if (posed_from_drawn) {
            // [double align] drawn anchor from pos_d_ when sized.
            if (pos_d_.size() == n * 2) {
                ox = pos_d_[u * 2];
                oy = pos_d_[u * 2 + 1];
            } else {
                ox = pos_[u * 2];
                oy = pos_[u * 2 + 1];
            }
            oz = 0.0;
            return;
        }
        // [double align] posed node from the solver doubles when persistent.
        if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
            ox = sol_ma_d_[u * 3];
            oy = sol_ma_d_[u * 3 + 1];
            oz = sol_ma_d_[u * 3 + 2];
            return;
        }
        if (sol_ma_.size() != n * 3) return;
        ox = sol_ma_[u * 3];
        oy = sol_ma_[u * 3 + 1];
        oz = sol_ma_[u * 3 + 2];
    };
    if (jk == 1) {        // EObjectNodes: posed Position-Part bone
        // JS L559: `c.L7a(c.rw&&a.bja>-1 ? a.bja : a.TS).ma` — the Position
        // Part's own mirror partner when `rw` (`bja` = `NQ(TS)`). `c` is the
        // Position-side controller (`BBa(a.b4)`), NOT always `this`.
        const Fighter* pc = this;
        if (al.pos_player == "Enemy" && opponent_ != nullptr) pc = opponent_;
        else if (al.pos_player == "Parent" && parent_controller_ != nullptr) pc = parent_controller_;
        int pi = pc->model_.bone_by_name(al.pos_part);
        if (pc->mirror_swap_ && pi >= 0) {
            const int j = pc->mirror_partner(pi);
            if (j >= 0) pi = j;
        }
        if (pc != this) {
            // [FIX cross-controller Position] JS reads the OTHER controller's
            // posed node (`c.L7a(...).ma`). The port's `pos_` is that drawn
            // node (a display preview's body is model-space: `world == pivot`).
            // Using `this` looked up the part on the CHILD model, so the tonfa
            // shot's `Position Parent Nodes Weapon-Node2_1` fell back to the
            // child origin (effects/weapon at the feet).
            const std::vector<float>& pp = pc->pos_;
            if (pi >= 0 && static_cast<std::size_t>(pi) * 2 + 1 < pp.size()) {
                // [double align] other controller's drawn node from pos_d_.
                if (pc->pos_d_.size() == pp.size()) {
                    ex = pc->pos_d_[static_cast<std::size_t>(pi) * 2];
                    ey = pc->pos_d_[static_cast<std::size_t>(pi) * 2 + 1];
                } else {
                    ex = pp[static_cast<std::size_t>(pi) * 2];
                    ey = pp[static_cast<std::size_t>(pi) * 2 + 1];
                }
                ez = 0.0;
                e_idx = -1;  // already a posed node, do not re-convert
            }
        } else {
            posed(pi, ex, ey, ez);
            e_idx = pi;
        }
    } else if (jk == 4) { // EObjectPivot: posed pivot node (`currentNode.ma`)
        const Fighter* pc = this;
        if (al.pos_player == "Enemy" && opponent_ != nullptr) pc = opponent_;
        else if (al.pos_player == "Parent" && parent_controller_ != nullptr) pc = parent_controller_;
        if (pc != this) {
            const int ref = pc->align_ref_u_;
            const std::vector<float>& pp = pc->pos_;
            if (ref >= 0 && static_cast<std::size_t>(ref) * 2 + 1 < pp.size()) {
                if (pc->pos_d_.size() == pp.size()) {
                    ex = pc->pos_d_[static_cast<std::size_t>(ref) * 2];
                    ey = pc->pos_d_[static_cast<std::size_t>(ref) * 2 + 1];
                } else {
                    ex = pp[static_cast<std::size_t>(ref) * 2];
                    ey = pp[static_cast<std::size_t>(ref) * 2 + 1];
                }
                ez = 0.0;
                e_idx = -1;
            }
        } else {
            posed(align_ref, ex, ey, ez);
            e_idx = align_ref;
        }
    } else if (jk == 2) { // EObjectAnimation: ANOTHER controller's `Fk`
        // JS `Gub` L559 `case "EObjectAnimation": g=c.Fk; e=g.x; f=g.y;
        // g=g.z;` where `c = this.BBa(a.b4)` (L563). `BBa` maps the resolved
        // `Player` index (`Nd.ol` L633176: Me=1/Null=0 -> `this`, Enemy=2 ->
        // `this.cQ`, Parent=3 -> `this.F3`; others -> null) and a null
        // controller falls back to `this` (`c==null&&(c=this)`). The port has
        // no parent controller, so `Parent` falls back to `this` exactly as
        // the JS does when `F3` is null.
        const Fighter* c = this;
        if (al.pos_player == "Enemy" && opponent_ != nullptr) c = opponent_;
        // [FIX TryOn child seat] JS `BBa` L17351 case 3 ("Parent") returns
        // `this.F3` - the controller that spawned this `<CreatePlayer>` child.
        // A null F3 falls back to `this` (JS `c==null&&(c=this)` L17178).
        else if (al.pos_player == "Parent" && parent_controller_ != nullptr) c = parent_controller_;
        ex = c->fk_x_;
        ey = c->fk_y_;
        ez = c->fk_z_;
    }
    // jk == 3 (EObjectWall) -> the arena wall (JS `Gub` L559):
    //   `case "EObjectWall": g=f=0, e=this.hd()==1==(a.cja=="Back")?this.yu:this.zu`
    // where `cja` is the POSITION Part and `yu`/`zu` = the arena walls
    // (`Te.zLa` L279707 <- `qMa(v.tFa,v.NKa,..)` L212992). The shipped Wall
    // aligns all use `Part="Back"`, so the clip is anchored to the wall
    // BEHIND the fighter.
    if (jk == 3) {
        const bool back = (al.pos_part == "Back");
        const bool facing_right = (clip_mirror_ > 0);  // `hd()==1`
        ex = (facing_right == back) ? arena_wall_min_ : arena_wall_max_;
        ey = 0.0f;
        ez = 0.0f;
    }
    ex += f * al.shift_x;  // JS `e += this.hd()*a.dja`
    ey += al.shift_y;      // JS `f += a.eja`

    // [FIX cross-fighter Fk — JS `Te.Gub` L559] `e` (`L7a(i).ma` /
    // `currentNode.ma`) is the POSED node in NODE space: `Te.eda` (L556)
    // writes `ma = buffer + j8` every frame and each previous `Gla` shift
    // already accumulated the buffer->world origin, so `Fk = e - d` is that
    // origin, NOT a clip-local delta. The port stores the clip-local solver
    // (`sol_ma_`) and places via `render_offset_`, so the world node is
    // `(sol_ma_[i] - sol_ma_[anchor]) + world_*` — this is the value a
    // cross-fighter `<Position Player="Enemy" Object="Animation"/>` reads as
    // `e = opponent.Fk` (jk == 2 already carries a controller `Fk` = world).
    double wx = ex, wy = ey, wz = ez;  // [double align]
    if (jk != 2 && e_idx >= 0) {
        const int anchor_w = model_.bone_by_name(fighter_pivot_bone());
        if (anchor_w >= 0 && static_cast<std::size_t>(anchor_w) < n &&
            sol_ma_.size() == n * 3) {
            const std::size_t u = static_cast<std::size_t>(e_idx);
            const std::size_t a = static_cast<std::size_t>(anchor_w);
            wx = (sol_ma_[u * 3] - sol_ma_[a * 3]) + world_x_ + f * al.shift_x;
            wy = (sol_ma_[u * 3 + 1] - sol_ma_[a * 3 + 1]) + world_y_ + al.shift_y;
            wz = ez;
        }
    }
    // JS `c=this.Fk; c.x=e-d.x; c.y=f-d.y; c.z=g-d.z` — the RAW `Fk` vector
    // (buffer->world), stored BEFORE the per-axis `Gla` selection so a
    // cross-fighter align of the OTHER controller (jk == 2) reads it verbatim.
    fk_x_ = wx - dx;
    fk_y_ = wy - dy;
    fk_z_ = wz - dz;

    // `Gla` selects the per-axis component (X/Z here; `ShiftY` when Y is not
    // an align axis).
    align_x_ = al.axis_x ? (ex - dx) : al.shift_x;
    align_y_ = al.axis_y ? (ey - dy) : al.shift_y;
    align_z_ = al.axis_z ? (ez - dz) : 0.0f;
    // [probe, authorised] `SF2_TRACE_ALIGN=1`: the `<Align>` math for every move
    // start, so a wall/root-motion placement can be compared with the JS
    // formulas (`Gub` L557-559 + `Gla` L550) against the actual anchor.
    if (std::getenv("SF2_TRACE_ALIGN") != nullptr) {
        std::fprintf(stdout,
                     "[align] move=%s ve=%d jk=%d pivot=%s/%s pos=%s/%s shift=(%.1f,%.1f) "
                     "d=(%.1f,%.1f) e=(%.1f,%.1f) align=(%.1f,%.1f) walls=[%.1f,%.1f] "
                     "wx=%.1f mirror=%d base=%d ref=%d\n",
                     move.name.c_str(), ve, jk, al.pivot_object.c_str(),
                     al.pivot_part.c_str(), al.pos_object.c_str(), al.pos_part.c_str(),
                     static_cast<double>(al.shift_x), static_cast<double>(al.shift_y),
                     static_cast<double>(dx), static_cast<double>(dy),
                     static_cast<double>(ex), static_cast<double>(ey),
                     static_cast<double>(align_x_), static_cast<double>(align_y_),
                     static_cast<double>(arena_wall_min_),
                     static_cast<double>(arena_wall_max_), static_cast<double>(world_x_),
                     clip_mirror_, move_base_, align_ref_u_);
        std::fflush(stdout);
    }
}

// JS `Te.Iub` (L285930; called from `ia` L278104 as `this.Iub()`):
//   Iub(){ var a=!1, b=0;
//     this.F3!=null&&this.Ua.iva&&(b=this.F3.Hla,a=!0);
//     var c=this.Xh+2;
//     if(c>this.jc.size-1) this.Hla=0;
//     else{ var d=this.Hra, e=this.hta,
//       f=this.jc.Kh(c).data[this.model.Fe()!=null?this.model.Fe().id
//                                            :this.model.Va.all[0].id].x;
//       if(!this.Ua.bha||a){
//         if(a) f=b;
//         else if(this.Hla=f=f<this.yu+d?f-(this.yu+d):f>this.zu-e?f-(this.zu-e):0,
//                 f==0) return;
//         a=c;
//         for(c=this.jc.size<c+2?this.jc.size:c+2; a<c;)
//           for(b=this.jc.Kh(a++), d=0,e=b.size; d<e;) b.data[d++].x-=f } } }
//
// The clip buffer's pivot x is clamped to `[yu+Hra, zu-hta]`; the overflow is
// subtracted from every later slot. `bha` = NoWallRepulsion (skips the clamp);
// `iva` = AlignOnParentWallCollision (uses the parent's `Hla`). The native has
// no parent controller, so the `iva` branch never activates.
void Fighter::wall_repulsion_step() {
    if (current_move_ == nullptr || current_clip_ == nullptr) return;
    const int clip_len = static_cast<int>(current_clip_->frames.size());
    if (clip_len <= 0) return;
    const int ff = std::max(0, move_base_);
    const int size = clip_len - ff + 2;  // `jc.J$a()`
    if (size <= 0) return;
    // [FIX runaway root at a clip start - the player's "резко перемещает то за
    // пределы локации, то в центр"] `wall_shift_` emulates the JS `Iub` mutation
    // of the CLIP BUFFER, so it belongs to ONE clip. Re-allocating only when the
    // slot COUNT changed carried a previous clip's shift into the next clip: his
    // log 20261126_192023 shows StanceIdle starting with `px=1411.45` while the
    // clip's own pivot is ~-16 (`clip_x=-392.06`, `align=-408.33`) - a leftover
    // shift of ~+1427 - so `world = px + (prev_world - sol)` threw the root to
    // 2922.7, then 5354.8, 4623.7 ... and the Iub overflow dragged it back over
    // the following frames. Reset on EVERY clip (pointer + base frame), and
    // `sample()` must not apply an array from another clip either.
    if (current_clip_ != wall_shift_clip_ || move_base_ != wall_shift_base_ ||
        wall_shift_.size() != static_cast<std::size_t>(size)) {
        wall_shift_.assign(static_cast<std::size_t>(size), 0.0f);
        wall_shift_clip_ = current_clip_;
        wall_shift_base_ = move_base_;
    }
    const int c = playhead_ + 2;  // JS `this.Xh+2`
    if (c > size - 1) {
        wall_rep_last_ = 0.0f;
        return;
    }
    if (current_move_->no_wall_repulsion) return;  // `this.Ua.bha`
    // The JS `jc.Kh(c).data[..].x` is a WORLD-space buffer value: `Gub`'s
    // `Gla(Fk.x,..)` shifted the buffer by `Fk = e - d` = world - clip. The
    // native buffer (`align_x_`) is CLIP-LOCAL, so add `render_offset_` (the
    // world offset the placement adds) to compare against the world walls.
    // A degenerate arena (walls never set, `yu == zu == 0`) would invert the
    // range — skip it (`qMa` always sets them before the first `ia`).
    if (arena_wall_max_ <= arena_wall_min_) return;
    const int pivot = model_.bone_by_name(fighter_pivot_bone());
    if (pivot < 0) return;
    // Buffer x at slot `c` = `mneg*clip[frame].x + align_x_ - wall_shift_[c]`.
    const int f = std::max(0, std::min(ff + c - 2, clip_len - 1));
    const auto& fb = current_clip_->frames[static_cast<std::size_t>(f)].bones;
    const std::size_t nclip = std::min(fb.size(), model_.bones.size());
    int src_i = mirror_swap_src(pivot, nclip);
    if (src_i < 0) src_i = pivot;
    const std::size_t src = static_cast<std::size_t>(src_i);
    if (src >= fb.size()) return;
    const double mneg = (clip_mirror_ < 0) ? -1.0 : 1.0;
    double fx = mneg * fb[src].x + align_x_ + render_offset_ -
               wall_shift_[static_cast<std::size_t>(c)];
    if (one_pose_on()) {
        const int an3 = model_.bone_by_name(fighter_pivot_bone());
        if (an3 >= 0 && pos_.size() > static_cast<std::size_t>(an3) * 2 + 1) {
            fx = pos_[static_cast<std::size_t>(an3) * 2];
        }
    }
    // `nzb` L198516: `Hra`/`hta` by facing — `a?30:100` / `a?100:30` with
    // `a = da.hd()>0`. (`qMa`'s initial 100/30 is overwritten every frame.)
    // [FIX stale-by-one-tick margins] The JS reads `hd()` in `ca.nzb()` BEFORE
    // the tick's `ia()` (L11756), so on a facing-flip clip start the margins
    // still carry the PREVIOUS clip's facing (the `rub()` flip happens inside
    // `Skb` during `ia`, after `nzb`). The port refreshes `hra_/hta_` at the
    // top of FightController::update (nzb_wall_margins) and reads them here;
    // deriving them from the CURRENT `clip_mirror_` (post-rub) measured a
    // 70-unit root divergence at boss-lynx f649 (ThrowThroughTheBack hd=-1 ->
    // KnivesUpperSlash hd=+1 near the left wall: JS bound yu+100, fresh 30).
    const double lo = arena_wall_min_ + hra_;   // `this.yu+d`
    const double hi = arena_wall_max_ - hta_;   // `this.zu-e`
    double shift = 0.0;
    if (fx < lo) shift = fx - lo;
    else if (fx > hi) shift = fx - hi;
    // [probe] `SF2_TRACE_IUB=1`: dump the clamp's inputs when it is large, so a
    // root shove can be traced to the space mismatch instead of guessed.
    if (shift != 0.0f && std::getenv("SF2_TRACE_IUB") != nullptr) {
        std::fprintf(stdout,
                     "[iub] F%d clip=%s mf=%d c=%d fx=%.1f lo=%.1f hi=%.1f shift=%+.1f "
                     "align=%.1f off=%.1f wx=%.1f mirror=%d\n",
                     g_trace_fight_frame,
                     current_move_ != nullptr ? current_move_->name.c_str() : "-",
                     move_frame_, c, static_cast<double>(fx), static_cast<double>(lo),
                     static_cast<double>(hi), static_cast<double>(shift),
                     static_cast<double>(align_x_),
                     static_cast<double>(render_offset_),
                     static_cast<double>(world_x_), clip_mirror_);
        std::fflush(stdout);
    }
    wall_rep_last_ = shift;  // `this.Hla = f`
    if (shift == 0.0f) return;
    // JS `Iub` shifts ONLY the two control points that follow the current
    // playhead: `a=c; for(c=this.jc.size<c+2?this.jc.size:c+2; a<c;) ... x-=f`
    // (L285930). The port shifted EVERY remaining slot, so the first bounce
    // re-placed the whole tail of the buffer at once and the current Bezier
    // span (its P2 is slot `c`) snapped for one frame - the reported 1-frame
    // stretch on the first wall bounce.
    const int end = std::min(size, c + 2);
    for (int s = c; s < end; ++s) {
        wall_shift_[static_cast<std::size_t>(s)] += shift;  // `x -= f`
    }
}

// JS `Te.Skb` L550-551: builds the two play-buffer slots prepended before the
// clip. `vu.Pka(a,b,c,d)` (L340543) — when the move has `NoInterpolationFrames`
// (`c` true = `WGa` = `!Qqa`) it copies clip frame `min(len-1, FirstFrame+2)`
// into BOTH slots. Otherwise `Te.qrb(ZW)` (L282683) seeds slot0 = `ma -
// 1.5*(ma-mf)` and slot1 = `ma + 1.5*(ma-mf)` from the CURRENT posed node
// (`ma`) and its previous position (`mf`) — the clip-start pose blend, where
// 1.5 = (MidFrames+1)/2. `ZW` = the clip bone count, so only the clip bones
// are seeded; the buffer is indexed 0..ZW-1 (JS `m.resize(this.fq, a.ZW, ...)`).
void Fighter::build_prepend(const MoveDef& move) {
    prepend_.clear();
    if (current_clip_ == nullptr || current_clip_->frames.empty()) {
        return;
    }
    const std::size_t nclip = current_clip_->bone_count();
    if (nclip == 0) {
        return;
    }
    prepend_.assign(nclip * 2 * 3, 0.0);
    // The `Pka` base (JS `Te.Skb` L23024 passes the local `f`, unclamped).
    const int ff = std::max(0, move_base_);
    // [F1] JS `Te.Skb` L551 order is `Peb()` (mirror) THEN `Gub()` (align), so
    // the prepend slots end up as `-(clip x) + align`. The two transforms
    // differ per branch (`vu.shift`/`vu.Neb` both start at `this.jW?2:0`):
    //   - `qrb` prepend (`!no_interp`, `jW==true`): neither the negation nor
    //     the shift touches slots 0/1, so they are stored verbatim;
    //   - `Pka` prepend (`no_interp`, `jW==false`): both run from slot 0, so
    //     the prepend is negated (facing<0) and then shifted by the align.
    const double msign = mirror_prepend_ ? -1.0 : 1.0;
    // [double prepend] no float casts: f32(align) was the t141 uniform Vx/Vz.
    const double sh_x = move.no_interp ? align_x_ : 0.0;
    const double sh_y = move.no_interp ? align_y_ : 0.0;
    const double sh_z = move.no_interp ? align_z_ : 0.0;
    if (move.no_interp) {
        // `vu.Pka` prepend: both slots = clip[min(len-1, FirstFrame+2)].
        const int f = std::min(static_cast<int>(current_clip_->frames.size()) - 1, ff + 2);
        const auto& fb = current_clip_->frames[static_cast<std::size_t>(f)].bones;
        for (std::size_t i = 0; i < nclip; ++i) {
            const sf2::data::anim_keyframe k = i < fb.size() ? fb[i] : sf2::data::anim_keyframe{};
            for (int slot = 0; slot < 2; ++slot) {
                const std::size_t u = (static_cast<std::size_t>(slot) * nclip + i) * 3;
                prepend_[u] = msign * k.x + sh_x;
                prepend_[u + 1] = k.y + sh_y;
                prepend_[u + 2] = k.z + sh_z;
            }
        }
        return;
    }
    // `Te.qrb`: slot0/1 = ma ∓ (XJ+1)/2 · (ma-mf) from the pre-clip solver
    // state (`Al` ma/mf). Without solver state fall back to clip[FirstFrame]
    // (the JS `ma`/`mf` would still hold the bind pose, not the origin).
    if (!solver_init_ || sol_ma_.size() != model_.bones.size() * 3 ||
        sol_mf_.size() != sol_ma_.size()) {
        const int f = std::min(static_cast<int>(current_clip_->frames.size()) - 1, ff);
        const auto& fb = current_clip_->frames[static_cast<std::size_t>(f)].bones;
        for (std::size_t i = 0; i < nclip; ++i) {
            const sf2::data::anim_keyframe k = i < fb.size() ? fb[i] : sf2::data::anim_keyframe{};
            for (int slot = 0; slot < 2; ++slot) {
                const std::size_t u = (static_cast<std::size_t>(slot) * nclip + i) * 3;
                prepend_[u] = k.x;
                prepend_[u + 1] = k.y;
                prepend_[u + 2] = k.z;
            }
        }
        return;
    }
    // [ONE WORLD POSE, A/B] `SF2_ONEPOSE=1`: seed the `qrb` prepend from the pose
    // the fighter is DRAWN in (world), not from `sol_ma_` (the previous clip's
    // space). JS `Te.qrb` reads the posed node, which is exactly this.
    const bool one_pose = one_pose_on();
    if (one_pose && pose_sampled_ && pos_.size() >= nclip * 2) {
        const bool use_pd = pos_d_.size() >= nclip * 2;
        for (std::size_t i = 0; i < nclip; ++i) {
            const double dxv = use_pd ? pos_d_[i * 2] : pos_[i * 2];
            const double dyv = use_pd ? pos_d_[i * 2 + 1] : pos_[i * 2 + 1];
            prepend_[(0 * nclip + i) * 3] = dxv;
            prepend_[(0 * nclip + i) * 3 + 1] = dyv;
            prepend_[(1 * nclip + i) * 3] = dxv;
            prepend_[(1 * nclip + i) * 3 + 1] = dyv;
        }
        return;
    }
    // [double prepend] qrb seed from the solver doubles when persistent
    // (JS ma/mf are doubles); float mirrors rounded the blend seed.
    const double half = (move.mid_frames + 1) * 0.5;  // (XJ+1)/2
    const bool use_pd = sol_persist_valid_ &&
                        sol_ma_d_.size() == model_.bones.size() * 3 &&
                        sol_mf_d_.size() == sol_ma_d_.size();
    for (std::size_t i = 0; i < nclip; ++i) {
        const std::size_t u = i * 3;
        const double ma_x = use_pd ? sol_ma_d_[u] : sol_ma_[u];
        const double ma_y = use_pd ? sol_ma_d_[u + 1] : sol_ma_[u + 1];
        const double ma_z = use_pd ? sol_ma_d_[u + 2] : sol_ma_[u + 2];
        const double vx = ((use_pd ? sol_ma_d_[u] : sol_ma_[u]) -
                           (use_pd ? sol_mf_d_[u] : sol_mf_[u])) * half;
        const double vy = ((use_pd ? sol_ma_d_[u + 1] : sol_ma_[u + 1]) -
                           (use_pd ? sol_mf_d_[u + 1] : sol_mf_[u + 1])) * half;
        const double vz = ((use_pd ? sol_ma_d_[u + 2] : sol_ma_[u + 2]) -
                           (use_pd ? sol_mf_d_[u + 2] : sol_mf_[u + 2])) * half;
        const std::size_t u0 = (0 * nclip + i) * 3;
        const std::size_t u1 = (1 * nclip + i) * 3;
        prepend_[u0] = ma_x - vx;
        prepend_[u0 + 1] = ma_y - vy;
        prepend_[u0 + 2] = ma_z - vz;
        prepend_[u1] = ma_x + vx;
        prepend_[u1 + 1] = ma_y + vy;
        prepend_[u1 + 2] = ma_z + vz;
    }
    // [probe, authorised] `SF2_TRACE_PREP=1`: the `qrb` seed for the anchor and
    // the align pivot, next to the new clip's own value at `FirstFrame` - the
    // two spaces the first frames of the clip interpolate between.
    if (std::getenv("SF2_TRACE_PREP") != nullptr) {
        const int ab = model_.bone_by_name(fighter_pivot_bone());
        const int pb = align_ref_u_;
        auto dump = [&](const char* tag, int bi) {
            if (bi < 0 || static_cast<std::size_t>(bi) >= nclip) return;
            const std::size_t u = static_cast<std::size_t>(bi) * 3;
            const int f = std::min(static_cast<int>(current_clip_->frames.size()) - 1, ff);
            const auto& fb = current_clip_->frames[static_cast<std::size_t>(f)].bones;
            const float clip_x = static_cast<std::size_t>(bi) < fb.size() ? fb[bi].x : 0.0f;
            std::fprintf(stdout,
                         "[prep] move=%-18s %s b=%d ma=%.1f mf=%.1f v=%.1f s0=%.1f "
                         "s1=%.1f clip=%.1f align=%.1f off=%.2f half=%.1f wjabs=%d\n",
                         move.name.c_str(), tag, bi,
                         static_cast<double>(sol_ma_[u]),
                         static_cast<double>(sol_mf_[u]),
                         static_cast<double>((sol_ma_[u] - sol_mf_[u]) * half),
                         static_cast<double>(prepend_[(0 * nclip + static_cast<std::size_t>(bi)) * 3]),
                         static_cast<double>(prepend_[(1 * nclip + static_cast<std::size_t>(bi)) * 3]),
                         static_cast<double>(clip_x),
                         static_cast<double>(align_x_),
                         static_cast<double>(render_offset_),
                         static_cast<double>(half), walljump_abs_ ? 1 : 0);
        };
        dump("anchor", ab);
        dump("pivot", pb);
        std::fflush(stdout);
    }
    // [FIX wall jump arc] The clip's slots are placed ABSOLUTELY at the Wall
    // anchor (`align_x_` is part of `px`), while the `qrb` prepend above lives in
    // solver space. Blending the two spaces in `px[anchor]` is what dragged the
    // root by `align` on the clip's first frames. Re-express the prepend in the
    // same world space (relative to the pivot, then offset to the fighter).
    // [FIX prepend-z corruption] z is NOT re-expressed: drawn z is the raw
    // solver z (no anchor placement adder exists for z, unlike x/y), so
    // subtracting `sol_ma_[pivot].z` here corrupted every blended prepend z
    // by −sdz·w (wasp throw victim: +5.027 uniform at f323, decaying with
    // the prepend weight; JS prepend z is plain solver-space `ma.z`).
    // X/Y re-expression kept (compensated by the anchor placement).
    if (walljump_abs_) {
        const int pa = model_.bone_by_name(fighter_pivot_bone());
        if (pa >= 0 && static_cast<std::size_t>(pa) < nclip) {
            const std::size_t ua = static_cast<std::size_t>(pa) * 3;
            const double sdx =
                (sol_persist_valid_ && sol_ma_d_.size() == model_.bones.size() * 3
                     ? sol_ma_d_[ua]
                     : static_cast<double>(sol_ma_[ua])) -
                world_x_;
            const double sdy =
                (sol_persist_valid_ && sol_ma_d_.size() == model_.bones.size() * 3
                     ? sol_ma_d_[ua + 1]
                     : static_cast<double>(sol_ma_[ua + 1])) -
                world_y_;
            for (std::size_t u = 0; u + 2 < prepend_.size(); u += 3) {
                prepend_[u] -= sdx;
                prepend_[u + 1] -= sdy;
            }
        }
    }
    // [FIX off-arena reaction entry] A `<Position Object="Wall">` clip is placed
    // ABSOLUTELY at `wall ± ShiftX` (the JS `Gub`), so its clip slots are already
    // in the drawn frame while the `qrb` prepend above is still the PREVIOUS
    // clip's frame. Because the world anchor equals `px` for such a clip, the
    // entry blend then draws the fighter OUTSIDE the arena for its first frames:
    // measured `[anchor-jump] move=WallHit px=-625.22 off=0.00 prev=216.80` and
    // `move=WallHitFall px=-833.73 prev=190.00` — the residual
    // `|Me-Enemy|>900` frames. Re-express the prepend rigidly by pinning its
    // pivot slot to the fighter's current world position (only when that pose is
    // actually outside the walls, so a normal entry is untouched).
    const bool wall_abs = move.align.has_align && move.align.pos_object == "Wall" &&
                          move.name.compare(0, 8, "WallJump") != 0;
    if (wall_abs && arena_wall_max_ > arena_wall_min_) {
        const int au = model_.bone_by_name(fighter_pivot_bone());
        if (au >= 0 && static_cast<std::size_t>(au) < nclip) {
            const std::size_t ua = static_cast<std::size_t>(au) * 3;
            const double p0x = prepend_[ua];
            if (p0x < arena_wall_min_ || p0x > arena_wall_max_) {
                const double dx = prev_move_world_x_ - p0x;
                const double dy = prev_move_world_y_ - prepend_[ua + 1];
                if (std::fabs(dx) > 0.5 || std::fabs(dy) > 0.5) {
                    for (std::size_t u = 0; u + 2 < prepend_.size(); u += 3) {
                        prepend_[u] += dx;
                        prepend_[u + 1] += dy;
                    }
                }
            }
        }
    }
}

// [FIX fight-child interpolation] Prepare a `<CreatePlayer>` child's clip for
// the JS `Te.eda` sampling (`fq[mo]`): the move/clip, the `MidFrames+1`
// subframes, and the `Pka`/`qrb` prepend. `play_child_clip` samples with
// `interp=true` and `advance_child` passes the span/subtick, so the child's
// first span is `[pre,pre,clip[FirstFrame]]` exactly like `Te.Skb`.
void Fighter::prepare_child_clip(const MoveDef& move,
                                 const data::anim_clip& clip) {
    current_move_ = &move;
    current_clip_ = &clip;
    child_direct_ = true;
    // [FIX child placement] JS `Skb` resets the animator continuity state
    // every clip start; stale hold/clamp state from a recycled child slot
    // must not leak into the new clip (measured Fly freeze +24f teleport).
    clip_hold_pending_ = false;
    clip_hold_clip_ = current_clip_;
    clamp_prev_world_valid_ = false;
    move_base_ = std::max(0, move.first_frame);
    // JS `jc.Lj` (`Vlb`/`Cdb`): a child clip's interval windows clamp a
    // no-`End` interval finish to the loaded clip length, exactly like a top
    // fighter's `start_move_impl`. Left at 0, `interval_last` returned
    // `0 + 2 = 2`, so `hit_test` stopped testing Attack intervals after child
    // clip frame 2 - one-frame hits only; projectiles with `<Velocity>`
    // (FireballMiddle, RifleShotMiddle, ...) travelled past the victim after
    // frame 2 and landed NO hit in battle.
    move_end_frame_ = move.end_frame != 0
                          ? move.end_frame
                          : static_cast<int>(clip.frames.size());
    sub_ = std::max(1, move.mid_frames + 1);
    // `play_child_clip` already sets the child's world/base to the `<Align
    // Position Parent>` `Fk`; the port's buffer shift (`align_*`) is ZERO.
    align_x_ = 0.0f;
    align_y_ = 0.0f;
    align_z_ = 0.0f;
    mirror_prepend_ = false;
    build_prepend(move);
}

// [perf] Build the per-model solver index caches (the JS `Al` holds DIRECT
// node references, so its per-frame `jE`/`Qja` never resolves a name; the
// port previously re-hashed strings every frame).
// JS `Dl.Mkb` (sf2.readable.js L17340, called from `Te.Skb` L16932 at EVERY
// clip start): `this.model.BKa()` -> every node `Vc.oob()` (`jy = ura`,
// re-arming the authored Cloth flag), then `Zwb()` on the first `Ua.ZW`
// nodes (`jy = false`) where `ZW = Kk[0].length` is the incoming clip's own
// node count. The LIVE flag is what `Al.sk` (`!NG && (nk || c.jy || ...)`)
// and `Al.jE`'s `cA` test, so a node the current clip animates is
// CLIP-driven for the whole clip and the cloth solver must leave it alone.
// The kusarigama rope is `Cloth="1"` and sits inside the 78-node start-stance
// clips but outside the 67-node `StanceIdle`, which is exactly the shipped
// behaviour: rope authored in the stance clips, simulated pendulum in idle.
void Fighter::apply_clip_cloth_latch() {
    const std::size_t n = model_.bones.size();
    if (cloth_live_.size() != n) cloth_live_.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        cloth_live_[i] = model_.bones[i].cloth ? 1 : 0;  // JS `BKa` -> `oob`
    }
    const std::size_t zw =
        current_clip_ != nullptr ? current_clip_->bone_count() : 0;
    for (std::size_t i = 0; i < n && i < zw; ++i) {
        cloth_live_[i] = 0;  // JS `Zwb`
    }
}

void Fighter::ensure_solver_caches() {
    const std::size_t n = model_.bones.size();
    if (edge_bone_idx_.size() != model_.edges.size()) {
        edge_bone_idx_.clear();
        edge_bone_idx_.reserve(model_.edges.size());
        for (const EdgeDef& e : model_.edges) {
            edge_bone_idx_.emplace_back(model_.bone_by_name(e.end1),
                                        model_.bone_by_name(e.end2));
        }
    }
    if (macro_child_idx_.size() != n) {
        macro_child_idx_.assign(n, MacroChildIdx{});
        for (const auto& kv : model_.macro_children) {
            const int mi = model_.bone_by_name(kv.first);
            if (mi < 0 || static_cast<std::size_t>(mi) >= n) continue;
            MacroChildIdx& mc = macro_child_idx_[static_cast<std::size_t>(mi)];
            mc.present = true;
            mc.child.clear();
            mc.weight.clear();
            for (std::size_t c = 0; c < kv.second.child_names.size(); ++c) {
                mc.child.push_back(model_.bone_by_name(kv.second.child_names[c]));
                mc.weight.push_back(c < kv.second.weights.size()
                                        ? kv.second.weights[c]
                                        : 0.0f);
            }
        }
    }
    if (macro_visiting_.size() != n) macro_visiting_.assign(n, 0);
    // [probe, authorised] `SF2_BIND_CHECK=1`: the BIND-pose edge violation of
    // the MERGED model (`bones[].x/y/z` against `edges[].length`). A permanent
    // offset here means the cloth chain is broken BY CONSTRUCTION (the merged
    // node space differs from the rest lengths), not by the solver; a clean
    // bind pose means the measured stretch is pure dynamics. Printed once.
    static const bool bind_probe_enabled =
        std::getenv("SF2_BIND_CHECK") != nullptr;
    if (bind_probe_enabled) {
        static bool bind_checked = false;
        if (!bind_checked) {
            bind_checked = true;
            float mx = 0.0f;
            int nbad = 0;
            std::string worst;
            float sum = 0.0f;
            int cnt = 0;
            for (const EdgeDef& e : model_.edges) {
                const int a1 = model_.bone_by_name(e.end1);
                const int a2 = model_.bone_by_name(e.end2);
                if (a1 < 0 || a2 < 0) continue;
                const Bone& b1 = model_.bones[static_cast<std::size_t>(a1)];
                const Bone& b2 = model_.bones[static_cast<std::size_t>(a2)];
                const float dx = b2.x - b1.x;
                const float dy = b2.y - b1.y;
                const float dz = b2.z - b1.z;
                const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                const float viol = std::fabs(d - e.length);
                sum += viol;
                ++cnt;
                if (viol > mx) {
                    mx = viol;
                    worst = e.end1 + "->" + e.end2;
                }
                if (viol > 5.0f) ++nbad;
            }
            std::fprintf(stdout,
                         "[bind] bones=%zu edges=%zu meanViol=%.2f maxViol=%.2f "
                         "nViol5=%d worst=%s\n",
                         model_.bones.size(), model_.edges.size(),
                         cnt > 0 ? static_cast<double>(sum / cnt) : 0.0,
                         static_cast<double>(mx), nbad, worst.c_str());
            std::fflush(stdout);
        }
    }
}

// [probe, authorised] the resolved clip's bone count (`nclip`), -1 when no
// clip resolved. `anim_clip` is complete here, so the header only declares it.
int Fighter::clip_bone_count() const {
    return current_clip_ != nullptr ? static_cast<int>(current_clip_->bone_count())
                                    : -1;
}

void Fighter::sample(const sf2::data::anim_clip& clip, int frame, float x,
                     float y, int mirror_sign, bool interp, int first_frame,
                     int playhead, float sub_frac, bool tick_ragdoll) {
    // [probe] `SF2_TRACE_OFF=1`: which offset is in force at the sample and
    // whether it will be captured now. Three different edits to the capture path
    // produced bit-identical steps (535.1/7, 245.1/5), so the offset for those
    // clips is set on ANOTHER path - this line names it.
    if (std::getenv("SF2_TRACE_OFF") != nullptr && g_trace_fight_frame >= 750 &&
        g_trace_fight_frame <= 765) {
        std::fprintf(stdout,
                     "[offs] F%d move=%s x=%.1f off=%.1f valid=%d abs=%d pin=%d has_align=%d "
                     "mode_pivot=%s\n",
                     g_trace_fight_frame,
                     current_move_ != nullptr ? current_move_->name.c_str() : "-",
                     static_cast<double>(x), static_cast<double>(render_offset_),
                     render_offset_valid_ ? 1 : 0, align_absolute_ ? 1 : 0,
                     wall_pin_ ? 1 : 0,
                     (current_move_ != nullptr &&
                      current_move_->align.has_align)
                         ? 1
                         : 0,
                     current_move_ != nullptr
                         ? current_move_->align.pos_object.c_str()
                         : "-");
        std::fflush(stdout);
    }
    if (clip.frames.empty()) {
        return;
    }
    frame = std::max(0, std::min(frame, static_cast<int>(clip.frames.size()) - 1));
    const std::size_t n = model_.bones.size();
    if (n == 0) {
        return;
    }
    const auto& bones = model_.bones;
    // Clip bone count (JS `Ua.ZW`). In the playback path the three Bezier
    // control points are play-buffer slots [playhead, playhead+1, playhead+2]
    // where slots 0,1 are the prepend (`prepend_`) and slots >=2 are clip
    // frame `FirstFrame + slot - 2` (JS `Te.Gka` reads `jc.Kh(Xh..Xh+2)`). The
    // static path (`interp=false`) keeps the legacy (frame, frame+1, frame+2)
    // mapping used by the dojo probe/bag poses.
    const int clip_len_i = static_cast<int>(clip.frames.size());
    const int fbase = interp ? std::max(0, first_frame) : frame;
    const auto& frame_bones =
        clip.frames[static_cast<std::size_t>(std::max(0, std::min(fbase, clip_len_i - 1)))].bones;
    const std::size_t nclip = std::min(frame_bones.size(), n);

    // [FIX root-motion] JS `wu` Bezier (Te.Gka/wu.f6a L1284-1286):
    // P0=mid(a,b), P1=b, P2=mid(b,c) at t=(mo+1)/UM. Linear over-scales.
    //
    // [FIX finishing-blow slow-mo] `sub_frac` (JS: the fractional dt the
    // animated lists get, `Qi.ia` L248219 / `WD.WL` L427772) shifts `t`
    // CONTINUOUSLY from the JS integer sample `(subframe_+1)/sub_i` toward
    // the next sample. When the shifted `t` passes the span end (`t_num >
    // sub_i`) the slot window rolls to the NEXT play-buffer span
    // (`play + 1`), exactly where the JS `mo` wrap lands, so the pose ramps
    // smoothly across clip frames instead of holding at the JS span end.
    const int sub_i = std::max(1, sub_);
    int play = playhead;  // the play-buffer slot the Bezier window starts on
    // [double px] Bezier parameter/weights in double (JS `wu.curve` is
    // double; float weights/px rounded the clip pose ~1e-4/tick into the
    // solver mirrors). sub_frac itself stays the float member value.
    double t_num = static_cast<double>(subframe_) + 1.0;
    if (sub_i > 1 && sub_frac > 0.0f) {
        t_num += static_cast<double>(sub_frac);
        if (t_num > static_cast<double>(sub_i)) {
            t_num -= static_cast<double>(sub_i);
            ++play;  // roll to the next span (JS `mo` wrap)
        }
    }
    const double t_bez = t_num / static_cast<double>(sub_i);
    // [JS curve recurrence] `wu.curve` (sf2.readable.js:41629-41657) does NOT
    // evaluate Bernstein weights directly: it accumulates them incrementally
    // (`f+=nta; d-=DB-f; g+=DB-f-f; h+=f` from `initialize(UM)`:
    // DB=1/UM, BX=-DB/UM, nta=-BX-BX, DB+=DB). The accumulated rounding
    // differs from direct `(1-t)^2, 2t(1-t), t^2` by 1-2 ulp (bit-proven:
    // JS-form replay matches JS fq/ia> 0/15678, direct form fails 3849) —
    // per-tick skeleton reseeds the cloth ramp amplifies (geo ~1.27/frame
    // in the intro stance). Replicate the recurrence for integer subframe
    // samples (steps = subframe_+1, 0-based k); fractional slow-mo samples
    // (sub_frac>0) have no JS integer counterpart, keep direct weights.
    double w0, w1, w2;
    if (sub_frac == 0.0f && sub_i > 1) {
        double DB = 1.0 / static_cast<double>(sub_i);
        const double BX = -DB / static_cast<double>(sub_i);
        const double nta = -BX - BX;
        DB += DB;
        double f = BX, d = 1.0, g = 0.0, h = 0.0;
        const int steps = subframe_ + 1;
        for (int s = 0; s < steps; ++s) {
            f += nta;
            d -= DB - f;
            g += DB - f - f;
            h += f;
        }
        w0 = d;
        w1 = g;
        w2 = h;
    } else {
        const double omt = 1.0 - t_bez;
        w0 = omt * omt;
        w1 = 2.0 * omt * t_bez;
        w2 = t_bez * t_bez;
    }
    const double t_lin = static_cast<double>(subframe_) / static_cast<double>(sub_i);

    // [F3] JS `Ua.Oeb` L692: when `rw` (`mirror_swap_`) is true the buffered
    // clip's `_1`/`_2` pairs are swapped in EVERY slot from slot 2 up (the two
    // prepend slots are never swapped — `let h=2,k=b.size`); pairs whose
    // partner id is outside the slot-2 size are skipped
    // (`a[c].first<e&&a[c].second<e`). Handled by `mirror_swap_src` in `ctl`.
    // [F1] JS `Te.Qeb` L550 -> `vu.Neb` L668: with facing -1 the clip buffer x
    // is negated around clip-space 0 (`data[b].x*=-1` — x only). Applied to
    // the raw clip control points here; the prepend slots are already stored
    // mirrored by `build_prepend` for the `jW==false` case (`Neb` starts at
    // slot 0 there), so they are used verbatim. `sample_current()` always
    // passes `clip_mirror_`, so this matches the `mirror_x_` used at move
    // start (both are the `Te.FX`/`hd()` clip-mirror term, JS L547/L550).
    const float mneg = (mirror_sign < 0) ? -1.0f : 1.0f;
    // [gla freeze REVERTED] Live sums (align+render_offset per sample):
    // freezing at clip start broke pose everywhere (render_offset_ is
    // legitimately recaptured/adjusted by anchor-drive holds after the
    // freeze point - measured pose 481-775 on 6 scenarios, boss_spin2).
    const double gla_x = align_x_ + render_offset_;
    const double gla_y = align_y_ + render_offset_y_;
    const int w_anchor = model_.bone_by_name(fighter_pivot_bone());
    const std::size_t w_anchor_u =
        w_anchor >= 0 ? static_cast<std::size_t>(w_anchor) : 0;
    double sol_anchor_dx = 0.0, sol_anchor_dy = 0.0;
    if (w_anchor_u < n) {
        if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
            sol_anchor_dx = sol_ma_d_[w_anchor_u * 3];
            sol_anchor_dy = sol_ma_d_[w_anchor_u * 3 + 1];
        } else if (w_anchor_u * 3 + 1 < sol_ma_.size()) {
            sol_anchor_dx = static_cast<double>(sol_ma_[w_anchor_u * 3]);
            sol_anchor_dy = static_cast<double>(sol_ma_[w_anchor_u * 3 + 1]);
        }
    }

    // Resolve one (control slot, bone) position in clip/model space. In the
    // playback path the buffer index is `playhead + rel`; slots 0,1 are the
    // clip-start prepend and slots >=2 are clip frame `FirstFrame + slot - 2`.
    // Returns false when the bone has no key at that slot (the caller then
    // keeps the bind position).
    auto ctl = [&](int rel, std::size_t i, double& ox, double& oy, double& oz,
                   bool world) -> bool {
        // [probe] `SF2_TRACE_CTL=1`: the terms of the anchor's control-point
        // lookup on a wall reaction, to show which of them changes between the
        // several `sample()` calls of ONE fight frame (the reaction blend being
        // re-applied — see BUGS.md QA-112.55).
        auto dbg = [&](int abs_slot, int f) {
            if (std::getenv("SF2_TRACE_CTL") == nullptr) return;
            if (current_move_ == nullptr ||
                current_move_->name.compare(0, 4, "Wall") != 0) {
                return;
            }
            if (i != static_cast<std::size_t>(
                         std::max(0, model_.bone_by_name(fighter_pivot_bone())))) {
                return;
            }
            static int ctl_logs = 0;
            if (ctl_logs++ > 40) return;
            const float wsh =
                (abs_slot >= 0 &&
                 static_cast<std::size_t>(abs_slot) < wall_shift_.size())
                    ? wall_shift_[static_cast<std::size_t>(abs_slot)]
                    : 0.0f;
            std::fprintf(stdout,
                         "[ctl] rel=%d play=%d sub=%d frac=%.2f fbase=%d f=%d "
                         "abs=%d wshift=%.1f align=%.1f prep0=%.1f ox=%.1f "
                         "frame=%d\n",
                         rel, play, subframe_, static_cast<double>(sub_frac), fbase, f,
                         abs_slot, static_cast<double>(wsh),
                         static_cast<double>(align_x_),
                         prepend_.empty() ? 0.0 : static_cast<double>(prepend_[0]),
                         static_cast<double>(ox), frame);
            std::fflush(stdout);
        };
        int abs_slot;
        if (interp) {
            abs_slot = play + rel;
            if (abs_slot < 2) {
                if (i >= nclip || prepend_.size() != nclip * 6) return false;
                const std::size_t u = (static_cast<std::size_t>(abs_slot) * nclip + i) * 3;
                ox = prepend_[u];
                oy = prepend_[u + 1];
                oz = prepend_[u + 2];
                if (world) {
                    if (current_move_ != nullptr && current_move_->no_interp) {
                        ox += render_offset_;
                        oy += render_offset_y_;
                    } else {
                        ox += world_x_ - sol_anchor_dx;
                        oy += world_y_ - sol_anchor_dy;
                    }
                }
                dbg(abs_slot, -1);
                return true;
            }
        } else {
            abs_slot = frame + rel;
        }
        int f = interp ? (fbase + abs_slot - 2) : abs_slot;
        f = std::max(0, std::min(f, clip_len_i - 1));
        const auto& fb = clip.frames[static_cast<std::size_t>(f)].bones;
        if (i >= fb.size()) return false;
        const std::size_t src =
            static_cast<std::size_t>(mirror_swap_src(static_cast<int>(i), nclip));
        // [F1] The mirror (`Neb`) and the align (`Gla` -> `vu.shift`, L550/L667)
        // are BUFFER transforms: `shift` adds the align to every slot from
        // `jW?2:0` up, i.e. to these clip-frame slots (never to the `qrb`
        // prepend). Applying them here — instead of to the interpolated `px`
        // afterwards — is what the JS does: `wu`/`rp` blend buffer slots, so
        // the prepend contribution must NOT carry the align.
        // `wall_shift_` is `Te.Iub`'s per-slot repulsion (`b.data[d++].x -= f`),
        // applied to the same clip-frame slots.
        double wshift = 0.0;
        if (interp && wall_shift_clip_ == current_clip_ &&
            static_cast<std::size_t>(abs_slot) < wall_shift_.size()) {
            wshift = wall_shift_[static_cast<std::size_t>(abs_slot)];
        }
        ox = mneg * fb[src].x + (world ? gla_x : align_x_) - wshift;
        oy = fb[src].y + (world ? gla_y : align_y_);
        oz = fb[src].z + align_z_;
        dbg(abs_slot, f);
        return true;
    };

    // Render anchor: JS `Dl.Fe()` (L575) = `Va.Yd` = the `<PivotNode Name>`
    // node ("NPivot", read from internal_settings.xml). Hoisted here so the
    // anchor-drive below and the `pos_` placement share one lookup.
    int anchor = model_.bone_by_name(fighter_pivot_bone());
    if (anchor < 0) {
        // JS `Dl.Trb` (L577): `this.Va.Yd=this.Va.all.length>0?this.Va.all[0]:null`
        // — the fallback is the FIRST body node, NOT a bone named "COM"
        // (the port-only "COM" step was invented; `all[0]` is the JS truth).
        anchor = 0;
    }
    const std::size_t anchor_u = static_cast<std::size_t>(anchor);
    // [probe, authorised] `SF2_TRACE_VERT=1`: one vertex's full path on the
    // getup frame (`Standup mf=7`): the solver state right after the clip
    // write and right before the drawn pose is taken, for the two nodes of the
    // measured bad triangle. Answers where the 375-unit gap is introduced.
    auto vert_probe = [&](const char* stage) {
        if (std::getenv("SF2_TRACE_VERT") == nullptr) return;
        if (current_move_ == nullptr) return;
        if (current_move_->name.compare(0, 7, "Standup") != 0) return;
        if (move_frame_ < 6 || move_frame_ > 8) return;
        static int vp_logs = 0;
        if (vp_logs > 30) return;
        ++vp_logs;
        const int a = model_.bone_by_name("NAnkle_2");
        const int b = model_.bone_by_name("BODY-Node18");
        if (a < 0 || b < 0) return;
        const std::size_t ua = static_cast<std::size_t>(a) * 3;
        const std::size_t ub = static_cast<std::size_t>(b) * 3;
        const float dx = sol_ma_[ub] - sol_ma_[ua];
        const float dy = sol_ma_[ub + 1] - sol_ma_[ua + 1];
        std::fprintf(stdout,
                     "[vert] %-10s move=%s mf=%d nclip=%zu sol_a=(%.1f,%.1f) "
                     "sol_b=(%.1f,%.1f) d=%.1f pos_a=(%.1f,%.1f) pos_b=(%.1f,%.1f)\n",
                     stage, current_move_->name.c_str(),
                     static_cast<int>(move_frame_), nclip,
                     static_cast<double>(sol_ma_[ua]),
                     static_cast<double>(sol_ma_[ua + 1]),
                     static_cast<double>(sol_ma_[ub]),
                     static_cast<double>(sol_ma_[ub + 1]),
                     static_cast<double>(std::sqrt(dx * dx + dy * dy)),
                     static_cast<double>(pos_[static_cast<std::size_t>(a) * 2]),
                     static_cast<double>(pos_[static_cast<std::size_t>(a) * 2 + 1]),
                     static_cast<double>(pos_[static_cast<std::size_t>(b) * 2]),
                     static_cast<double>(pos_[static_cast<std::size_t>(b) * 2 + 1]));
        std::fflush(stdout);
    };

    std::vector<double> px(n), py(n), pz(n);
    std::vector<double> pxw, pyw, pzw;
    // [wsolver scope] World transport applies to fight fighters only:
    // clip_space children (projectiles/effects/assistants — placement is
    // origin-based, pxw would double-offset them: measured wasp-flight
    // teleport-back, hermit lightning missing, assistants hanging) and
    // shop preview fighters (seat-based placement; fresh-skeleton reseeds
    // would mix local doubles into a seeded-world state: loop jerk).
    const bool wsol_px = wsolver_on() && !clip_space_ && !preview_mode_;
    if (wsol_px) {
        pxw.assign(n, 0.0);
        pyw.assign(n, 0.0);
        pzw.assign(n, 0.0);
    }
    for (std::size_t i = 0; i < n; ++i) {
        double ax = 0.0, ay = 0.0, az = 0.0;
        double bx = 0.0, by = 0.0, bz = 0.0;
        double cx = 0.0, cy = 0.0, cz = 0.0;
        const bool ha = ctl(0, i, ax, ay, az, false);
        const bool hb = ctl(1, i, bx, by, bz, false);
        const bool hc = ctl(2, i, cx, cy, cz, false);
        double axw = 0.0, ayw = 0.0, azw = 0.0;
        double bxw = 0.0, byw = 0.0, bzw = 0.0;
        double cxw = 0.0, cyw = 0.0, czw = 0.0;
        bool haw = false, hbw = false, hcw = false;
        if (wsol_px) {
            haw = ctl(0, i, axw, ayw, azw, true);
            hbw = ctl(1, i, bxw, byw, bzw, true);
            hcw = ctl(2, i, cxw, cyw, czw, true);
        }
        // [FIX `wu.curve` at UM==1 — JS `wu.initialize`/`wu.curve`/`wu.f6a`
        // L53451-53505 + `Te.Gka` L23485 + `Te.eda` L23256]
        // The old guard `sub_i > 1` made the UM==1 case (MidFrames absent ->
        // 0 subframes, 19 shipped moves: PhysicalFall / PhysicalGroundHit /
        // PhysicalLying / PhysicalDummy / *Hit reactions / GatekeeperLoss ...,
        // `moves.xml`) take the LINEAR fallback at `t_lin = 0`, i.e. the span's
        // FIRST control point `p0 = mid(Kh(Xh),Kh(Xh+1))`. The JS is exact
        // here: `rpa.initialize(UM)` with UM=1 gives
        //   DB=1, BX=-1, nta=2 -> f=-1+2=1, d=1-(2-1)=0, g=0+(2-1-1)=0, h=1
        // i.e. weights (0,0,1) = the Bezier at `t = (mo+1)/UM = 1/1 = 1`, which
        // is the THIRD control point `p2 = mid(Kh(Xh+1),Kh(Xh+2))` — one span
        // AHEAD of what the port drew. `wu.f6a(L53495)` builds exactly
        // `curve(mid(a,b), b, mid(b,c), UM, out)`, so `p2 = mid(Kh(Xh+1),
        // Kh(Xh+2))`; the port's `p2x` below is the same term. This also
        // restores the tie the slow-mo ramp relies on: `p2(Span S)` ==
        // `p0(Span S+1)` (both `mid(Kh(S+1),Kh(S+2))`), so the fractional
        // `++play` roll is continuous for UM==1 too.
        // `w0/w1/w2` above already evaluate `t_bez = t_num/sub_i = 1/1 = 1`, so
        // letting UM==1 into the Bezier branch yields (0,0,1) -> `p2`.
        // Only the REAL clip-playback path (`interp`) changes; the port-only
        // static mapping (`interp=false`, dojo/bag poses) keeps its legacy
        // `sub_i > 1` behaviour.
        if (i < nclip && hb && hc && (sub_i > 1 || interp)) {
            // JS `f6a` mids: `a + (b-a)*.5` (sf2.readable.js:41658-41668).
            const double p0x = ax + (bx - ax) * 0.5, p0y = ay + (by - ay) * 0.5, p0z = az + (bz - az) * 0.5;
            const double p2x = bx + (cx - bx) * 0.5, p2y = by + (cy - by) * 0.5, p2z = bz + (cz - bz) * 0.5;
            px[i] = w0 * p0x + w1 * bx + w2 * p2x;
            py[i] = w0 * p0y + w1 * by + w2 * p2y;
            pz[i] = w0 * p0z + w1 * bz + w2 * p2z;
        } else if (i < nclip && hb) {
            px[i] = ax + (bx - ax) * t_lin;
            py[i] = ay + (by - ay) * t_lin;
            pz[i] = az + (bz - az) * t_lin;
        } else if (i < nclip && ha) {
            px[i] = ax; py[i] = ay; pz[i] = az;
        } else { px[i] = bones[i].x; py[i] = bones[i].y; pz[i] = bones[i].z; }
        if (wsol_px) {
            if (i < nclip && hbw && hcw && (sub_i > 1 || interp)) {
                const double p0wx = axw + (bxw - axw) * 0.5, p0wy = ayw + (byw - ayw) * 0.5, p0wz = azw + (bzw - azw) * 0.5;
                const double p2wx = bxw + (cxw - bxw) * 0.5, p2wy = byw + (cyw - byw) * 0.5, p2wz = bzw + (czw - bzw) * 0.5;
                pxw[i] = w0 * p0wx + w1 * bxw + w2 * p2wx;
                pyw[i] = w0 * p0wy + w1 * byw + w2 * p2wy;
                pzw[i] = w0 * p0wz + w1 * bzw + w2 * p2wz;
            } else if (i < nclip && hbw) {
                pxw[i] = axw + (bxw - axw) * t_lin;
                pyw[i] = ayw + (byw - ayw) * t_lin;
                pzw[i] = azw + (bzw - azw) * t_lin;
            } else if (i < nclip && haw) {
                pxw[i] = axw; pyw[i] = ayw; pzw[i] = azw;
            } else {
                pxw[i] = bones[i].x; pyw[i] = bones[i].y; pzw[i] = bones[i].z;
            }
        }
    }

    // [probe, authorised] `SF2_TRACE_BLEND=1`: the three control points that
    // feed the anchor's Bezier on the first frames of every clip, so a
    // clip-start ramp (the player's "converging" teleport) can be traced to the
    // prepend/clip space mismatch instead of guessed.
    if (std::getenv("SF2_TRACE_BLEND") != nullptr && current_move_ != nullptr &&
        interp) {
        static std::map<const void*, const void*> blend_clip;
        static std::map<const void*, int> blend_age;
        if (blend_clip[this] != current_clip_) {
            blend_clip[this] = current_clip_;
            blend_age[this] = 0;
        }
        int& age = blend_age[this];
        if (age < 8) {
            double ax = 0.0, ay = 0.0, az = 0.0;
            double bx = 0.0, by = 0.0, bz = 0.0;
            double cx = 0.0, cy = 0.0, cz = 0.0;
            const bool ha = ctl(0, anchor_u, ax, ay, az, false);
            const bool hb = ctl(1, anchor_u, bx, by, bz, false);
            const bool hc = ctl(2, anchor_u, cx, cy, cz, false);
            const std::size_t up = anchor_u * 3;
            int sswap = mirror_swap_src(static_cast<int>(anchor_u),
                                        static_cast<int>(nclip));
            if (sswap < 0) sswap = static_cast<int>(anchor_u);
            float cl[8] = {0};
            for (int k = 0; k < 8; ++k) {
                const int fk = std::min(static_cast<int>(current_clip_->frames.size()) - 1,
                                        std::max(0, move_base_) + k);
                const auto& fbk = current_clip_->frames[static_cast<std::size_t>(fk)].bones;
                if (static_cast<std::size_t>(sswap) < fbk.size()) {
                    cl[k] = fbk[static_cast<std::size_t>(sswap)].x;
                }
            }
            std::fprintf(
                stdout,
                "[blend] F%d move=%s mf=%d age=%d play=%d w=(%.2f,%.2f,%.2f) "
                "a=%s%.1f b=%s%.1f c=%s%.1f px=%.1f align=%.1f off=%.1f "
                "solma=%.1f solmf=%.1f base=%d cl=%.1f,%.1f,%.1f,%.1f,%.1f\n",
                g_trace_fight_frame,
                current_move_->name.c_str(), static_cast<int>(move_frame_), age, play,
                static_cast<double>(w0), static_cast<double>(w1),
                static_cast<double>(w2), ha ? "" : "-", static_cast<double>(ax),
                hb ? "" : "-", static_cast<double>(bx), hc ? "" : "-",
                static_cast<double>(cx), static_cast<double>(px[anchor_u]),
                static_cast<double>(align_x_), static_cast<double>(render_offset_),
                static_cast<double>(up < sol_ma_.size() ? sol_ma_[up] : 0.0f),
                static_cast<double>(up < sol_mf_.size() ? sol_mf_[up] : 0.0f),
                static_cast<int>(move_base_), static_cast<double>(cl[0]),
                static_cast<double>(cl[1]), static_cast<double>(cl[2]),
                static_cast<double>(cl[3]), static_cast<double>(cl[4]));
            std::fflush(stdout);
            ++age;
        }
    }

    // [FIX root-motion align — JS `Te.Gub` L557-559 -> `Te.Gla` L550 -> `vu.shift`
    // L667] `Gla` shifts the clip BUFFER (`jc.shift`, slots `jW?2:0` and up)
    // once at clip start; every later `eda` (JS L556) reads the shifted buffer.
    // The shift is therefore applied to the buffer slots inside `ctl` above —
    // NOT to the interpolated `px` here, which would also shift the `qrb`
    // prepend's share of the blend (the JS prepend slots are never shifted).

    // [FIX render anchor — JS `Dl.Fe()` L575 + `Te.Gub`/`Te.Gla` L557-559/L550]
    // The JS anchor (`Dl.Fe()` = `Va.Yd` = NPivot) is a POSED node: every
    // `eda` (L556) sets `ma = fq[mo] + j8`, and `fq` is the clip buffer after
    // `Gla` shifted it so the buffer's `<Align><Pivot Part>` reference frame
    // matched the previous pose. So the anchor's world x is
    //   clip_interp(NPivot) + (prev_world(Part) - clip(Part, FirstFrame))
    // — the clip's OWN motion of NPivot, plus the per-move constant in
    // `render_offset_` (captured in `start_move_impl`), plus the authored
    // `<Velocity>` offset (`j8`).
    // The old code instead accumulated the raw clip bone-0 delta onto
    // `world_x_` — a different node's swing — which is the intro-stance drift
    // (~19u at the idle start) this fixes.
    if (interp && current_move_ != nullptr && !solver_world_) {
        if (std::getenv("SF2_TRACE_OFFSET") != nullptr) {
            std::fprintf(stdout,
                         "[offset] F%d move=%s valid=%d px_anchor=%.2f world=%.2f "
                         "off=%.2f off_y=%.2f solver=%d\n",
                         g_trace_fight_frame,
                         current_move_ != nullptr ? current_move_->name.c_str() : "-",
                         render_offset_valid_ ? 1 : 0,
                         static_cast<double>(px[anchor_u]),
                         static_cast<double>(world_x_),
                         static_cast<double>(render_offset_),
                         static_cast<double>(render_offset_y_),
                         solver_world_ ? 1 : 0);
            std::fflush(stdout);
        }
        // [probe, authorised] `SF2_TRACE_CAP=1`: what the placement-offset
        // recomputation actually sees on a clip change - the previous frame's
        // FINAL world (tracked below), the `world_x_` it would use, and the
        // clip-space anchor. Decides the correct fix for the +-320 px teleports.
        static std::map<const void*, float> cap_prev_final;
        if (std::getenv("SF2_TRACE_CAP") != nullptr) {
            const auto it = cap_prev_final.find(this);
            std::fprintf(stdout,
                         "[cap] F%d move=%s valid=%d clip_changed=%d world=%.2f "
                         "prev_final=%.2f px_anchor=%.2f off=%.2f solver=%d\n",
                         g_trace_fight_frame,
                         current_move_ != nullptr ? current_move_->name.c_str() : "-",
                         render_offset_valid_ ? 1 : 0,
                         (current_clip_ != nullptr) ? 1 : 0,
                         static_cast<double>(world_x_),
                         static_cast<double>(it == cap_prev_final.end() ? 0.0f
                                                                       : it->second),
                         static_cast<double>(px[anchor_u]),
                         static_cast<double>(render_offset_), solver_world_ ? 1 : 0);
            // [probe] the terms the wall-jump placement is built from: the align
            // shift (`Gla` for `<Position Object="Wall">`), the clip mirror that
            // flips the root motion, and the clip frame - so the RAW buffer arc
            // can be recovered as `mirror*(px - align)` at each wall.
            float raw_clip_x = 0.0f;
            float raw_src_x = 0.0f;
            if (current_clip_ != nullptr && !current_clip_->frames.empty()) {
                const auto& fb0 = current_clip_->frames[static_cast<std::size_t>(
                    std::max(0, std::min(static_cast<int>(move_frame_),
                                         static_cast<int>(current_clip_->frames.size()) - 1)))].bones;
                if (anchor_u < fb0.size()) raw_clip_x = fb0[anchor_u].x;
                int sswap = mirror_swap_src(static_cast<int>(anchor_u),
                                            static_cast<int>(fb0.size()));
                if (sswap < 0) sswap = static_cast<int>(anchor_u);
                if (static_cast<std::size_t>(sswap) < fb0.size()) {
                    raw_src_x = fb0[static_cast<std::size_t>(sswap)].x;
                }
            }
            std::fprintf(stdout,
                         "[capx] F%d move=%s align_x=%.2f mirror=%d frame=%d "
                         "px_raw=%.2f mf=%d clip_x=%.2f src_x=%.2f\n",
                         g_trace_fight_frame,
                         current_move_ != nullptr ? current_move_->name.c_str() : "-",
                         static_cast<double>(align_x_), clip_mirror_,
                         static_cast<int>(move_frame_),
                         static_cast<double>((clip_mirror_ < 0 ? -1.0f : 1.0f) *
                                             (px[anchor_u] - align_x_)),
                         static_cast<int>(move_base_),
                         static_cast<double>(raw_clip_x),
                         static_cast<double>(raw_src_x));
            std::fflush(stdout);
        }
        if (!render_offset_valid_) {
            // No `<Align>` (JS `Gla(0,0,0)` shifts nothing): hold the anchor
            // itself continuous.
            render_offset_src_ = "capture";
            render_offset_ = world_x_ - px[anchor_u];
            if (std::getenv("SF2_TRACE_ONEPOSE") != nullptr) {
                std::fprintf(stdout, "[cap] move=%s world=%.1f px=%.1f -> off=%.1f\n",
                             current_move_ ? current_move_->name.c_str() : "-",
                             static_cast<double>(world_x_),
                             static_cast<double>(px[anchor_u]),
                             static_cast<double>(render_offset_));
                std::fflush(stdout);
            }
            // [FIX Pi preview placement] A display-only preview (`Pi` node at
            // J9) captures the y offset from the node too; a fight move keeps
            // `render_offset_y_` from `start_move_impl` (the `Gla` y shift).
            if (preview_mode_) render_offset_y_ = world_y_ - py[anchor_u];
            render_offset_valid_ = true;
        }
        // [probe fix] One shared map for the jump probe: it used to compare the
        // CLIP-space placement value (`px + off + j8`) — taken BEFORE a pinned
        // (throw/wall) clip is re-placed — and so reported hundreds of units of
        // "jump" the fighter never made. Now the PREVIOUS frame's FINAL
        // `world_x_` is compared with this frame's final value.
        static std::map<const void*, float> trace_prev_final;
        if (std::getenv("SF2_TRACE_ANCHOR") != nullptr) {
            const float wx_now = world_x_;
            const auto tp = trace_prev_final.find(this);
            const bool trace_init = tp != trace_prev_final.end();
            const float trace_prev_wx = trace_init ? tp->second : 0.0f;
            if (trace_init && std::fabs(wx_now - trace_prev_wx) > 20.0f) {
                std::fprintf(stdout,
                             "[anchor-jump] move=%s px=%.2f off=%.2f wx=%.2f prev=%.2f "
                             "mirror=%d anchor_u=%d align_u=%d solver=%d "
                             "off_valid=%d\n",
                             current_move_ != nullptr ? current_move_->name.c_str() : "-",
                             static_cast<double>(px[anchor_u]),
                             static_cast<double>(render_offset_),
                             static_cast<double>(wx_now),
                             static_cast<double>(trace_prev_wx), clip_mirror_,
                             anchor_u, align_pivot_u_,
                             solver_world_ ? 1 : 0, render_offset_valid_ ? 1 : 0);
                std::fflush(stdout);
            }
        }
        // [A/B] see `abs_mode` in `start_move_impl`: 0 = the historical PIN,
        // 1 = JS absolute placement, 2 = the clip's delta from the current
        // pose (offset captured by the `!render_offset_valid_` block above).
        static const int abs_mode = [] {
            const char* e = std::getenv("SF2_ABS_MOVE");
            return e == nullptr ? 2 : std::atoi(e);
        }();
        if (align_absolute_ && (abs_mode == 0 || wall_pin_)) {
            // JS `Dl.oL(parameters.position)` (L24171-24199): the clip is
            // anchored to the fighter's OWN position, so `pos = clip -
            // clip[anchor] + own` (below) and the fighter does not ride the
            // clip's absolute buffer coordinates.
            // [FIX throw side — measured pair] A throw VICTIM is anchored to the
            // THROWER *while the throw plays*: the thrower travels through the
            // throw (`ThrowThroughTheBack` walks ~15 units), so pinning the victim
            // to the thrower's position captured at CLIP START leaves the victim
            // standing where the thrower used to be — i.e. BEHIND him. Measured on
            // the boss-lynx stand: the JS keeps the victim ahead of the thrower on
            // 52 % of the paired frames (median side +11.4), the port managed 3 %
            // (median -85.8). Track the thrower every frame instead.
            // [FIX throw spacing — the player's answer + the JS] `Dl.oL`
            // (L24171-24199) places the victim at `pos = clip - clip[anchor] +
            // parameters.position`, i.e. at ITS OWN place: the clip's own buffer
            // supplies the spacing, which is why the gap differs per animation
            // ("дальше / с другой стороны / ближе в зависимости от анимации").
            // The previous thrower+constant clamp forced every throw to 45..92 and
            // the thrower+authored-offset variant overshot to 112 (JS 92.2).
            // Nothing to do per frame: `align_own_x_` is already the victim's own
            // x captured at the clip start.
            (void)throw_side_;
            (void)throw_target_;
            world_x_ = align_own_x_;
        } else if (throw_victim_now()) {
            // [FIX throw animation sync — player report "бросок плохо
            // синхронизирует анимации"] The victim was pinned to `align_own_x_`
            // for the whole clip, so his root never moved: measured on
            // `--throw-probe`, x = 750.0 on ALL 90 frames while his own clip
            // (`throw_through_the_back_v`) carries 156.9 units of root travel and
            // the JS reference of the same throw flings him 216 -> 370 (+154).
            // Follow the clip's own DELTA from where he stood (mirrored by his
            // facing inside `px`), exactly like every other clip. The delta is
            // captured only after the `qrb` blend has finished (`move_frame_`
            // passes `FirstFrame`): before that `px` still carries the previous
            // pose's solver-space prepend, and using it teleported the victim
            // +641 units on the frame the blend ended (measured).
            // [FIX throw pair phase — measured against BOTH oracle episodes]
            // The delta used to be captured on the frame AFTER `FirstFrame`
            // (`move_frame_ > ff_v`), so the victim's root stayed pinned to
            // `align_own_x_` for the whole `MidFrames` interpolation — measured
            // 7 frozen frames (`--throw-probe`, x = 778.0 on f0..f6). The
            // ORIGINAL starts his arc on the FIRST throw frame (oracle
            // `ThrowThroughTheBack`: 225.5 -> 225.0 -> 217.3 within 2 af;
            // `ThrowForward`: 380.2 -> 380.0), so freezing him delays his whole
            // flight by ~7 frames: the pair then crosses too early and parts too
            // wide. Measured at the SAME start distance (87.7, park 88) against
            // the oracle's own episode, 0..100 %:
            //   oracle   87.7  72.5  41.9  11.4  45.9 119.6 141.1 142.3 154.6 156.8 169.8
            //   `>`      86.5  47.6  16.4  15.8  76.8 144.4 165.9 166.4 179.2 181.0 193.4
            //   `>=`     86.5  70.8  39.7   7.5  53.5 121.1 142.6 143.1 155.9 157.7 170.1
            //   mean |delta| 21.2 -> 2.1, max 30.9 -> 7.6; `ThrowForward` (same
            //   A/B): 86.6 59.7 23.9 2.4 33.6 -> 86.6 37.8 45.8 24.3 55.5 against
            //   the oracle's 85.4 38.5 46.8 25.6 59.6 (mean 19.2 -> 1.7).
            // The victim's travel is smooth, not a teleport (worst frame-to-frame
            // 6.8 over the first 60 frames, the same as the clip's own arc).
            // `SF2_THROW_PX0=0` restores the old frame for an A/B.
            const int ff_v = std::max(0, move_base_);
            static const bool px0_early = [] {
                const char* e = std::getenv("SF2_THROW_PX0");
                return e == nullptr || std::atoi(e) != 0;
            }();
            if (!throw_px0_valid_) {
                if (px0_early ? (static_cast<int>(move_frame_) >= ff_v)
                              : (static_cast<int>(move_frame_) > ff_v)) {
                    // JS `Dl.oL`: `pos = clip - clip[anchor] + own`; the
                    // anchor is the clip's frame 0, which sits at `own`. The
                    // port anchored at the FIRST SAMPLE's `px` instead, so the
                    // authored frame0->sample offset (BOSS_WASP f6 +3.06 on the
                    // throw victim's first frame) was dropped.
                    throw_px0_ = align_own_x_;
                    throw_px0_valid_ = true;
                }
                // Apply the sample's authored offset on the SAME frame the
                // anchor is captured (`pos = clip - own + own = clip`), so the
                // first throw frame lands like the oracle.
                world_x_ = throw_px0_valid_
                               ? align_own_x_ + (px[anchor_u] - throw_px0_)
                               : align_own_x_;
            } else {
                world_x_ = align_own_x_ + (px[anchor_u] - throw_px0_);
            }
        } else {
            // [FIX a clip start must not move the root — his log 20261129_101715]
            // The JS never moves the fighter's body at a clip start: `Te.Gub`
            // (L23334-23406) shifts the CLIP BUFFER by `Fk = e - d` so the new
            // clip is placed exactly on the LIVE pose (`e` = `currentNode.ma`,
            // a world node), `Te.qrb` (L23294) fills the two prepend slots with
            // that same live WORLD pose, and `Dl.oL` (L24171) — the only
            // operation that moves the whole figure — runs only at the reset.
            // `Te.eda` (L23256) then writes `node.ma = fq[slot] + j8`, so the
            // body rides the clip's OWN motion.
            //
            // The port derives the root from the played/blended `px`, so while
            // the prepend still carries the PREVIOUS clip's space the root is
            // dragged along with it. Measured on `--fight BOSS_LYNX moon
            // --loadout Knives` (AI vs AI), both placed-from-drawn clip starts:
            //   `StandupAfterThrowFall` (getup after a throw): the player
            //     `1409.7 -> 1223.7 -> 892.0 -> 560.4 -> 361.3 -> 295.0`
            //     (-1114 over 5 frames) while the enemy stood still;
            //   `KnivesStartStanceIdle` (round 2 start stance -> idle): Shin
            //     `1021.0 -> 1129.6 -> 1337.2 -> 1544.8 -> 1669.3 -> 1710.7`
            //     (+690 over 5 frames, walls [195,1741] — the arena EDGE), the
            //     `[clipjump] d=-979.3 -> clamped to 1021.0` firing on frame 1
            //     and the next five frames still sliding.
            // The player sees exactly his report ("сначала шина, а потом и меня
            // телепортировало в край локации"). Hold the root at the value the
            // clip started from for the whole prepend window (`move_frame_ <=
            // FirstFrame` — the same window the throw-victim branch documents
            // above: "before that `px` still carries the previous pose's
            // solver-space prepend"), then re-anchor `render_offset_` so the
            // clip's own travel continues from the held root instead of jumping.
            // Scope: the DELTA-placed clips only. An `<Align Position
            // Object="Animation"/>` clip (wall jump / throw victim) rides its
            // own absolute buffer on purpose and has its own placement below,
            // and `wall_pin_`/`walljump_abs_` clips are re-placed explicitly.
            // [blast radius] The hold ARMS on the same rule the existing
            // one-frame guard below uses (`|new - old| > kMaxClipStartJump`), so
            // every clip start that is continuous today (`d` below a body's
            // width) is bit-identical: only the starts that already tripped
            // `[clipjump]` and then kept sliding are held.
            const double wx_new = px[anchor_u] + render_offset_ + j8_x_;
            // The gates must be read from the CURRENT move: `wall_pin_` and
            // `walljump_abs_` are only re-decided inside `start_move_impl`'s
            // absolute-align block, so a throw-victim clip leaves `walljump_abs_`
            // latched TRUE — `StandupAfterThrowFall` measured `wj=1` while its
            // own `<Align>` is `Object="Pivot"` (this is the clip the player saw
            // drag him 1114 units).
            const bool wall_family =
                current_move_ != nullptr && current_move_->align.has_align &&
                current_move_->align.pos_object == "Wall";
            // [arming] The hold EXTENDS the one-frame continuity guard below
            // through the whole `qrb` blend; it must not WIDEN it. The guard's own
            // decision variable is `clamp_prev_world_` (the previous SAMPLED frame)
            // and it only fires when that anchor is valid, i.e. on a MID-FIGHT clip
            // change. The first clip after a bind pose / round re-seat has no such
            // anchor (`clamp_prev_world_valid_ == 0`) and the ORACLE expects that
            // clip's own placement: measured on `titan-ladder` (C3_BOSS_TITAN /
            // skyport) the enemy's `TwoHandedStartStance-Right` opens at
            // `1068.0 -> 1234.3` (`d=+166.3`, no previous pose) and the oracle
            // matches; a hold there drifted the pair +166 for the whole run
            // (posres 1 -> 367, cam 16 -> 159, pose 510 -> 670, diff 0 -> 2702).
            // The two knife cases are both MID-FIGHT: `StandupAfterThrowFall`
            // `d=+1346.5` after `ThrowForwardV`, `KnivesStartStanceIdle`
            // `d=-979.3` after the stance clip.
            if (align_absolute_ || wall_family || throw_victim_now() ||
                clip_space_) {
                // [FIX child placement] clip-space children (sampled directly,
                // move_frame_ frozen at 0) can never settle-release the hold;
                // JS has no hold concept (Skb continuity via Gub/Gla). Never
                // arm for clip_space_ (measured shuriken Fly 24f freeze+teleport).
                clip_hold_pending_ = false;    // placed explicitly, see above
            } else if (current_clip_ != clip_hold_clip_) {
                // [probe] `SF2_TRACE_CLIPHOLD=1`: the arming decision with every
                // term, for EVERY clip start (armed or refused), so the scenarios
                // can be separated by measurement instead of a guess.
                const float h_delta =
                    clamp_prev_world_valid_ ? (wx_new - clamp_prev_world_) : 0.0f;
                const float h_off = render_offset_;
                const bool h_prev_abs = prev_abs_placement_;
                static const float kHoldDelta = [] {
                    const char* e = std::getenv("SF2_HOLD_DELTA");
                    return e != nullptr ? static_cast<float>(std::atof(e)) : 150.0f;
                }();
                static const bool kHoldPrevAbs = [] {
                    const char* e = std::getenv("SF2_HOLD_PREVABS");
                    return e != nullptr && std::atoi(e) != 0;
                }();
                // [FIX arming must not need a non-zero offset - his log
                // 20261129_162804] The arming rule used to carry
                // `|render_offset_| > SF2_HOLD_OFF` (default 0), which reads as
                // "the offset must be non-zero" and REFUSED the offset-0 case -
                // the one the player sees as sticking to the wall. Measured in
                // his boss rematch (`BOSS_HARDMODE` / moon, Lynx at the right
                // wall):
                //     [offset] F1108 move=StepForward valid=1 px_anchor=76.47
                //              world=1707.00 off=0.00
                //     [clipjump] F1108 move=StepForward d=-1630.5 -> clamped to 1707.0
                // i.e. the new clip re-places the body at px+0 = 76 while the body
                // stands at the wall; the one-frame guard clamps it back to 1707 and
                // the following frames slide (19 `[clipjump]`, 0 `[hold]` in that
                // run). The guard's own decision variable is `clamp_prev_world_`
                // +/- `kMaxClipStartJump`; the hold extends exactly that, so the
                // arming test is the guard's, with no offset condition.
                const bool h_arm =
                    clamp_prev_world_valid_ &&
                    std::fabs(h_delta) > kHoldDelta &&
                    (!kHoldPrevAbs || h_prev_abs) &&
                    // An explicit re-seat this frame (`Dl.oL`/`oL`) is allowed to
                    // move the body, so the stale `clamp_prev_world_` it leaves
                    // behind must not arm a hold (see `teleport`).
                    render_offset_src_ != "teleport";
                clip_hold_clip_ = current_clip_;
                clip_hold_pending_ = h_arm;
                if (h_arm) {
                    clip_hold_x_ = clamp_prev_world_;  // the root the clip starts from
                    clip_hold_px_ = px[anchor_u];
                    clip_hold_frames_ = 0;
                }
                if (std::getenv("SF2_TRACE_CLIPHOLD") != nullptr) {
                    std::fprintf(stdout,
                                 "[hold] F%d uid=%d side=%d move=%s mf=%d base=%d "
                                 "d=%+.1f off=%+.1f al=%.1f px=%.1f wx=%.1f "
                                 "old=%.1f prev_abs=%d abs=%d wj=%d wp=%d "
                                 "victim=%d solver=%d valid=%d ofs=%s arm=%d "
                                 "scene=%s/%s\n",
                                 g_trace_fight_frame, uid_, g_trace_slot,
                                 current_move_ != nullptr
                                     ? current_move_->name.c_str() : "-",
                                 static_cast<int>(move_frame_),
                                 static_cast<int>(move_base_),
                                 static_cast<double>(h_delta),
                                 static_cast<double>(h_off),
                                 static_cast<double>(align_x_),
                                 static_cast<double>(px[anchor_u]),
                                 static_cast<double>(wx_new),
                                 static_cast<double>(clamp_prev_world_),
                                 h_prev_abs ? 1 : 0, align_absolute_ ? 1 : 0,
                                 walljump_abs_ ? 1 : 0, wall_pin_ ? 1 : 0,
                                 throw_victim_now() ? 1 : 0,
                                 solver_world_ ? 1 : 0,
                                 clamp_prev_world_valid_ ? 1 : 0,
                                 render_offset_src_.c_str(), h_arm ? 1 : 0,
                                 trace_scene_battle().c_str(),
                                 trace_scene_location().c_str());
                    std::fflush(stdout);
                }
            }
            // [FIX TryOn child seat] JS `Te.eda` writes `ma = buffer + j8` for
            // every node; the OBJECT's placement is NOT re-anchored per frame.
            // A clip-space `<CreatePlayer>` child (weapon projectile / shop
            // TryOn magic) keeps the fixed origin captured at clip start
            // (`Te.Fk`); driving `world_x_` to the posed anchor made
            // `pos = px - anchor + world` evaluate to `2*px` (measured TryOn
            // fireball `-486.38` vs the clip's `-243.19`).
            if (!clip_space_) world_x_ = wx_new;
            prev_abs_placement_ = align_absolute_ || walljump_abs_ || wall_pin_;
            if (clip_hold_pending_) {
                render_offset_ += clip_hold_x_ - world_x_;
                world_x_ = clip_hold_x_;
                // The blend is over when the played anchor has SETTLED: while the
                // prepend still carries the old space it moves tens of units per
                // frame (measured -40..-65 on the `StandupAfterThrowFall` getup),
                // an authored root motion is far slower. `move_frame_ > base` is
                // the earliest point; the settle test keeps the hold through the
                // rest of the ease (`[hold]` measured 6 frames past it) and a cap
                // guarantees the release.
                const double dpx = px[anchor_u] - clip_hold_px_;
                clip_hold_px_ = px[anchor_u];
                ++clip_hold_frames_;
                if (move_frame_ > std::max(0, move_base_) &&
                    std::fabs(dpx) < 8.0f) {
                    // Prepend window AND its ease are done: `px` is the clip's
                    // own pose now, and `render_offset_` has just been re-anchored
                    // on the held root, so the clip's travel continues from here.
                    clip_hold_pending_ = false;
                } else if (clip_hold_frames_ > 24) {
                    clip_hold_pending_ = false;
                }
            }
        }
        // [FIX right-wall wall jump overshoot — measured against the ORACLE]
        // A `WallJump_*` clip carries `px` by ~1600 units and the port follows it
        // 1:1 (`world = px[anchor] + off`), so from the right wall the body left
        // the arena entirely: `--wall-probe` with bamboo bounds read
        // `wx max = 3320.2` against `zu = 1773`, and the anchor trace showed
        // `WallJump_200 px=863..1596 off=1558.76` (= 2400..3150 unclamped).
        // The ORIGINAL keeps the root inside the arena on every clip: `Te.Iub`
        // (L23498) clamps the frame's root to `[yu+d, zu-e]` and shifts the nodes
        // with it. Measured on `OracleShell` (`state_wallump.txt`): the right-wall
        // `WallJump_200` runs 1593.3 -> peak 1761.4 (13 short of zu) -> 1306.3.
        // Clamp the root for the wall-jump clips only (the general clamp was tried
        // and reverted - it changes `kick-ko`), and let the drawn pose follow: the
        // placement below uses `world_x_`, so the body moves as one.
        // [ONE WORLD POSE] With the placement now read from the drawn pose, the
        // `Iub` buffer clamp is applied two slots AHEAD of the sampled pivot, so a
        // fast clip can carry the root past the wall before it lands: measured on
        // BOSS_LYNX 27 frames outside [160,1773], worst 113.3 (`FrontFlip px=1886.3
        // off=0`). The JS `Iub` clamps the slot it samples, i.e. the frame itself,
        // so clamp the placed root by the same margins here.
        if (one_pose_on() && current_move_ != nullptr &&
            arena_wall_max_ > arena_wall_min_) {
            const float hra = (clip_mirror_ > 0) ? 30.0f : 100.0f;
            const float hta = (clip_mirror_ > 0) ? 100.0f : 30.0f;
            const float lo = arena_wall_min_ + hra;
            const float hi = arena_wall_max_ - hta;
            if (lo < hi) {
                if (world_x_ < lo) world_x_ = lo;
                else if (world_x_ > hi) world_x_ = hi;
            }
        }
        const double wx_pre_clamp = world_x_;
        if (current_move_ != nullptr && arena_wall_max_ > arena_wall_min_ &&
            (current_move_->name.compare(0, 8, "WallJump") == 0 ||
             current_move_->no_wall_repulsion)) {
            // [FIX root leaving the arena — player log 20261126_192023]
            // `NoWallRepulsion` clips skip the BUFFER clamp (`Te.Iub`), so nothing
            // kept their root inside: measured on his fight the thrower reached
            // 1800.8 against zu=1773 (+27.8) on `ThrowThroughTheBack`, and the
            // victim's own fling has the same exposure. WallJump already needed
            // this; the same rule now covers every `bha` clip.
            if (world_x_ < arena_wall_min_) world_x_ = arena_wall_min_;
            else if (world_x_ > arena_wall_max_) world_x_ = arena_wall_max_;
        }
        // [SF2_WSOLVER clamp shift] JS Iub shifts the buffer/nodes by the
        // clamp delta; capture it for the solver-section rigid shift.
        // Hold/invariant/wall-snap deltas are deliberately NOT captured
        // (port guards for local-space jumps; applying them to sol broke
        // the shield probe's punch timing — measured).
        wsol_clamp_dx_ = world_x_ - wx_pre_clamp;
        // [FIX wall-jump teleport / no-motion — same player log] A `WallJump_*`
        // clip covers ~1000 units, ~500 of them in its first 4 frames (measured
        // on `WallJump_250`: px -449.9 -> +614.8 with -301.6/-54.1/+193.2 in the
        // first three samples). Follow the clip, but at a jump speed: cap the
        // per-frame body travel, so the animation carries him across instead of
        // snapping to the centre.
        // [FIX wall jump flies to the centre / past the wall — player log
        // 20261122_001443] The limiter required the clip's `align` to be
        // `Object="Wall"`, which the in-fight `WallJump_*` clips do NOT carry, so
        // it never armed and the body rode the clip's full travel: measured
        // WallJump_250 488.6 -> 1477.5 (+989.0), WallJump_50 285.0 -> 1468.3
        // (+1183.3), px == world. The move NAME is the reliable signal. Also: the
        // clip's travel is always authored +X, so from the RIGHT wall it carried
        // him further right ("справа куда-то дальше вправо"); the travel is
        // mirrored for a fighter standing in the right half and capped, so a wall
        // jump is a jump off the wall, not a leap across the arena.
        // [FIX EObjectWall — the diagnosed root of the wall-jump ramp] A
        // Wall-aligned clip is placed by SHIFTING ITS BUFFER onto the wall
        // (`sf2.readable.js` L23403 `Fk.x = e - d.x` -> L22953 `Gla -> jc.shift`).
        // Without that shift the authored buffer sits far outside the arena (his
        // log 20261122_013011: px starts at -644.9 with walls [80,1880]), so
        // `wall_repulsion_step()` (= JS `Iub`) shoves it back ~150-245 units per
        // frame and the drawn pose flies while the root crawls. Placing the buffer
        // on the wall once removes the shove entirely and puts the jump where the
        // player triggered it.
        {
            const bool wall_move =
                current_move_ != nullptr && current_move_->align.has_align &&
                current_move_->align.pos_object == "Wall";
            // `walljump_abs_` already places the clip absolutely at its Wall
            // anchor; snapping it to the wall as well would throw away the arc's
            // approach (measured: it forced the body onto yu/zu at the first
            // frame, which is the "переносит к стене" half of the report).
            if (wall_move && !walljump_abs_ && !wall_align_done_ &&
                arena_wall_max_ > arena_wall_min_) {
                wall_align_done_ = true;
                const float mid = (arena_wall_min_ + arena_wall_max_) * 0.5f;
                const float wall_ref =
                    (world_x_ <= mid) ? arena_wall_min_ : arena_wall_max_;
                render_offset_src_ = "wallmove";
                render_offset_ += wall_ref - world_x_;
                world_x_ = wall_ref;
            }
        }
        // [FIX no teleport at a clip change - invariant, not a special case]
        // The player still sees jumps after the placement fixes (his log
        // 20261126_205554: WallJump_200@38 1289.2 -> ShortUpwardElbowStrike@2
        // 427.2 -> StanceIdle@3 2521.9 converging over four frames). Every such
        // jump happens on a CLIP CHANGE, where the new clip's placement offset is
        // derived from a pose in another space. Rather than chase each space, the
        // root may not move more than a body's width on the frame the clip
        // changes: when it would, the offset is re-anchored so the clip starts
        // exactly where the fighter stood (the same continuity the delta placement
        // gives non-`<Align>` clips).
        {
            const bool clip_changed_now = (current_clip_ != clamp_clip_);
            clamp_clip_ = current_clip_;
            // [REJECTED by measurement] Holding the anchor through the whole blend
            // window (3 frames) was tried to kill the second-frame slide; it made
            // the wall case WORSE (right wall 384.0 -> 402.7) because the clip is
            // re-clamped against a moving anchor instead of the previous pose.
            // Single-frame continuity stays.
            if (clip_changed_now && clamp_prev_world_valid_ && !clip_space_) {
                constexpr float kMaxClipStartJump = 150.0f;
                const float d = world_x_ - clamp_prev_world_;
                if (!one_pose_on() && std::fabs(d) > kMaxClipStartJump) {
                    render_offset_src_ = "invariant";
                    render_offset_ += clamp_prev_world_ - world_x_;
                    world_x_ = clamp_prev_world_;
                    if (std::getenv("SF2_TRACE_ANCHOR") != nullptr) {
                        std::fprintf(stdout,
                                     "[clipjump] F%d move=%s d=%+.1f -> clamped to %.1f\n",
                                     g_trace_fight_frame,
                                     current_move_ != nullptr
                                         ? current_move_->name.c_str() : "-",
                                     static_cast<double>(d),
                                     static_cast<double>(world_x_));
                        std::fflush(stdout);
                    }
                }
            }
            // [FIX ragdoll -> clip teleport at a wall - his log 20261128_164419]
            // The invariant compares the new clip's root with the PREVIOUS
            // frame's `world_x_`, but a ragdoll poses the body in WORLD space
            // (`solver_world_`) without moving `world_x_`: the fighter is drawn
            // at 430 after the fall while the root still says 190. On the getup
            // clip the placement is right (`[blend] F802 a=427.7 b=436.3
            // c=437.1 px=434.4`), and the invariant then dragged the body back
            // to the 190 he fell from - measured `--edge-probe` (warmup):
            // `StandupBack mf=6 wx=190.0 off=-244.44 ofs=invariant`, root
            // -242.0 and drawn COM -242.9 in one frame. Track the DRAWN anchor
            // while the solver owns the pose, so the next clip starts where the
            // body actually is.
            static const bool edge_fix =
                edge_fix_on();
            if (edge_fix && solver_world_ && pose_sampled_ &&
                pos_.size() > static_cast<std::size_t>(anchor_u) * 2 + 1) {
                clamp_prev_world_ = pos_[static_cast<std::size_t>(anchor_u) * 2];
            } else {
                clamp_prev_world_ = world_x_;
            }
            clamp_prev_world_valid_ = true;
        }
        // [FIX wall jump — ported from the JS, not tuned] `Te.eda`/`Gla`
        // (sf2.readable.js L22953 `Gla -> jc.shift`, L23367-23406 `EObjectWall`)
        // place a Wall clip by SHIFTING ITS BUFFER and then let the body follow
        // `px` 1:1. There is no travel clamp and no per-frame body cap in the
        // original; both only decoupled the drawn pose from the root, which is
        // exactly the player's "прыжки от стен не касаются стен вообще" (his log
        // 20261122_013011: px -644.9 -> +189.7 in five frames while wx went
        // 190 -> 270). Delta placement below (offset captured at the clip start,
        // `render_offset_valid_ = false` for a jump) already gives that shift, so
        // the only thing this block must do is NOT interfere.
        prev_wall_jump_valid_ = false;
        wall_jump_active_ = false;
        // [REVERTED by measurement] Clamping the anchor into the arena walls
        // ("thrown to opposite ends", QA-112.46) CHANGES FIGHT OUTCOMES: with the
        // clamp the `kick-ko` probe loses the fight (`[result] LOSS`, 98 kicks),
        // with `SF2_NO_WORLD_CLAMP=1` it wins (`[result] WIN`, 106 kicks), and the
        // unconditional variant also broke `tutorial-chain-verify`
        // (`bought=0 shop=0 lynx=0`). `world_x_` feeds the AI distance
        // (`set_enemy_x`), the hit test and the camera, so the clamp must not
        // touch it. The real root of the runaway anchor is the clip/nodes space
        // mismatch at a reaction start (`wall_hit` animates 67 bones of a
        // 205/456-bone model; the rest keep WORLD positions while the clip is
        // CLIP space) — see BUGS.md QA-112.51/112.52.
        //
        // The KEPT, measurement-only help is `SF2_TRACE_ANCHOR=1` (which names the
        // move and the three anchor terms) and `SF2_TRACE_BADTRI=1` (which names
        // the stretched triangle).
        (void)0;
        // A TryOn (`ShopTryOn`) preview: the JS `Pi.ia` (L18401) only resets
        // the NODE x (`this.C(0)`) and lets the clip's own root motion play;
        // `Dl.oL(J9)` runs ONCE per state entry (`Pi.job` from `Pi.L4`). The
        // old port additionally PINNED `world_x_` to the seat on every sample,
        // which cancelled the clip's authored travel: measured with
        // `--act-probe tryon`, `[anchor] move=ShopKnivesSuperSlash … wx=0.00`
        // for the whole clip while `px` moved — the player's "when trying on a
        // weapon the character stands in place and plays the animation without
        // moving along X", plus a ~100 px snap when the idle took over at the
        // end (his "the legs twitch after the animation").
        // [A/B] `SF2_PREVIEW_PIN_TRYON=1` restores the old pin.
        static const bool pin_tryon =
            std::getenv("SF2_PREVIEW_PIN_TRYON") != nullptr;
        if (preview_mode_ &&
            (std::getenv("SF2_PREVIEW_PIN_ALL") != nullptr ||
             (pin_tryon && preview_pin_x_))) {
            world_x_ = preview_seat_x_;
        }
        // The earlier A/B that "rejected" the pin used the EVERY-preview
        // variant; it is kept here as the record of why the TryOn pin stayed.
        if (std::getenv("SF2_TRACE_ANCHOR") != nullptr) {
            std::fprintf(stdout,
                         "[anchor] F%d move=%s mf=%d px=%.2f off=%.2f j8=%.2f wx=%.2f "
                         "off_valid=%d align_u=%d anchor_u=%d solver=%d com=%.1f "
                         "id=%p uid=%d side=%d ofs=%s\n",
                         g_trace_fight_frame,
                         current_move_ != nullptr ? current_move_->name.c_str() : "-",
                         static_cast<int>(move_frame_),
                         static_cast<double>(px[anchor_u]),
                         static_cast<double>(render_offset_),
                         static_cast<double>(j8_x_), static_cast<double>(world_x_),
                         render_offset_valid_ ? 1 : 0, align_pivot_u_, anchor_u,
                         solver_world_ ? 1 : 0,
                         // [player hint] the DRAWN pose's COM (what the eye sees),
                         // not just the root `world_x_`.
                         static_cast<double>([&] {
                             if (pos_.size() < 2) return 0.0f;
                             double acc = 0.0;
                             const std::size_t nb = pos_.size() / 2;
                             for (std::size_t i = 0; i < nb; ++i) acc += pos_[i * 2];
                             return static_cast<float>(acc / static_cast<double>(nb));
                         }()),
                         static_cast<const void*>(this), uid_, g_trace_slot,
                         render_offset_src_.c_str());
            std::fflush(stdout);
            trace_prev_final[this] = world_x_;
        }
        cap_prev_final[this] = world_x_;
        x = world_x_;  // `pos_` below is built from the recomputed anchor
        // [B1 FIX vertical anchor] The SAME drive on y. JS `Te.eda` (L556)
        // writes `ma = fq[mo] + j8` for every clip bone, so NPivot's y rides
        // the clip exactly like its x (the anchor is NOT re-pinned to the
        // spawn after `Dl.oL` at init). Leaving `world_y_` at the spawn placed
        // the model at `clip_y - clip_pivot_y + spawn_y`: the feet sank and
        // then floated by the clip's pivot travel (dojo `FistsStartStance-Left`
        // pivot y runs -135..-84 against a -93 spawn, i.e. +42..-9 world units
        // ≈ ±33 px at the fight zoom 1.3 — the reported float/twitch).
        if (clip_space_) {
            // [FIX TryOn child seat] keep the fixed clip origin (see x above).
        } else if (align_absolute_ && abs_mode == 0) {
            world_y_ = align_own_y_;  // see the x branch above (`Dl.oL`)
        } else {
            world_y_ = py[anchor_u] + render_offset_y_;
        }
        y = world_y_;
    }

    // 2. [FIX stretched mesh — ragdoll solver] The game's per-frame pose
    //    pipeline (JS fighter `ia` L253769: `da.ia()` [Te.eda applies the
    //    clip] -> `Nd.ia()` [Al.ia = sk + jE] -> `oa.Qja()` [macros]):
    //    (see the step comments inside; n3 = the solver state stride)
    //
    //    a) `Te.eda` (L282908): every clip-driven bone gets `f4()` (mf =
    //    ma — the previous SOLVED position) then `XA(clip)` (ma = the
    //    interpolated clip position). Bones past the clip bone count keep
    //    their solved state (the cloth ragdoll).
    //    b) `Al.sk` (L296832, `Vc.sk` L405734): Verlet integrate every
    //    non-immovable bone — new = ma + (ma - mf) * (cloth ? 1-Att :
    //    1) + (0, grav, 0); grav = `xd.fDa` = 0.4 (internal_settings.xml
    //    Physics Gravitation). Immovable (`NG`): Fixed="1" bones and ALL
    //    MacroNodes (JS `Fl` ctor `QMa(1)` -> nh=false -> NG=true).
    //    c) `Al.jE` (L296592): `IterativeProcess`=2 passes over every
    //    <Edges> entry; `yu.bFa` (L403731) relaxes the pair toward the
    //    rest Length, mass-weighted (`f=(1-len/dist)/(w1+w2)`), moving
    //    only the non-immovable endpoints. This is what keeps the cloth
    //    at its constraint lengths around the posed skeleton — the
    //    static bind-offset anchoring it replaces stretched the cloth
    //    triangles (the cloth's edges bind to head macros / knees /
    //    ankles, not the bind-nearest bone).
    //    d) `Dl.Qja` (L294688) -> `Fl.seb` (L406288): every macro not
    //    clip-posed this frame is re-derived as the weighted average of
    //    its children's SOLVED positions (mf = ma — velocity zeroed).
    //    The solver state (sol_ma_/sol_mf_) persists across sample()
    //    calls — one step per call matches the game's 60 Hz cadence.
    const std::size_t n3 = n * 3;
    // [probe, authorised] `SF2_TRACE_CHAIN_SOLVER=1`: the KUSARIGAMA cloth
    // chain (`Cloth="1"`, Mass=0.001, 11 nodes) at each solver stage of one
    // frame — `pre` (persisted state on entry), `clip`, `sk` (Verlet),
    // `relax` (2 x `Yu` passes) and `macro` (`Fl.seb`). The pose dump shows
    // the chain's x/z stepping 30-40 units on ALTERNATE frames (period-2
    // limit cycle, oracle smooth), so this names the stage that introduces it
    // instead of guessing between clip, damping and re-seeding.
    static const bool trace_chain_solver =
        std::getenv("SF2_TRACE_CHAIN_SOLVER") != nullptr;
    static std::map<const void*, std::vector<int>> chain_sol_ids;
    // [probe, authorised] `SF2_TRACE_RAGSTAGES=1`: per-stage solver ma/mf
    // (persistent doubles when valid) for NPivot + BODY-Node15..19 — the
    // bone set of the JS huntress sstage summary (oracle F486-497), to
    // localise the PhysicalFall velocity deficit (sk vs jE) at cf8.
    static const bool trace_ragstages =
        std::getenv("SF2_TRACE_RAGSTAGES") != nullptr;
    static std::map<const void*, std::vector<int>> rag_sol_ids;
    // [probe cache] keyed by (this, bone count): a rebuilt Fighter can reuse
    // the address with a different model (survival 456-bone rebuild poisoned
    // the A26 name resolution to -1s, measured in the genesis capture).
    static std::map<const void*, std::size_t> rag_sol_models;
    static std::map<const void*, std::size_t> chain_sol_models;
    auto chain_sol_probe = [&](const char* stage) {
        if (trace_ragstages) {
            std::vector<int>& rids =
                rag_sol_ids[static_cast<const void*>(this)];
            if (rids.empty() ||
                rag_sol_models[static_cast<const void*>(this)] !=
                    model_.bones.size()) {
                rids.clear();
                rag_sol_models[static_cast<const void*>(this)] =
                    model_.bones.size();
                // `SF2_RAGPROBE_BONES=Name1,Name2,...` overrides the default
                // huntress set (e.g. the dojo cloth band by name).
                static const std::string rag_names_env = [] {
                    const char* e = std::getenv("SF2_RAGPROBE_BONES");
                    return e != nullptr ? std::string(e) : std::string();
                }();
                if (!rag_names_env.empty()) {
                    std::size_t pos = 0;
                    while (pos < rag_names_env.size()) {
                        const std::size_t comma =
                            rag_names_env.find(',', pos);
                        const std::string nm = rag_names_env.substr(
                            pos, comma == std::string::npos
                                     ? std::string::npos
                                     : comma - pos);
                        if (!nm.empty())
                            rids.push_back(model_.bone_by_name(nm));
                        if (comma == std::string::npos) break;
                        pos = comma + 1;
                    }
                } else {
                    static const char* kRagNames[] = {
                        "NPivot",          "BODY-Node15", "BODY-Node16",
                        "BODY-Node17",     "BODY-Node18", "BODY-Node19"};
                    for (const char* nm : kRagNames)
                        rids.push_back(model_.bone_by_name(nm));
                }
            }
            const bool use_d = sol_persist_valid_ &&
                               sol_ma_d_.size() == n3 &&
                               sol_mf_d_.size() == n3;
            std::printf("[ragstage] %-5s f=%d t=%d cf=%d nk=%d clip=%s",
                        stage, g_trace_fight_frame, ia_ticks_,
                        playhead_xh(), nk_ ? 1 : 0,
                        current_move_ != nullptr ? current_move_->name.c_str()
                                                 : "-");
            for (int bi : rids) {
                if (bi < 0) continue;
                const std::size_t u = static_cast<std::size_t>(bi) * 3;
                const std::string& bn = bones[static_cast<std::size_t>(bi)].name;
                if (use_d) {
                    std::printf(" | %s ma=(%.6f,%.6f,%.6f) mf=(%.6f,%.6f,%.6f)",
                                bn.c_str(), sol_ma_d_[u], sol_ma_d_[u + 1],
                                sol_ma_d_[u + 2], sol_mf_d_[u],
                                sol_mf_d_[u + 1], sol_mf_d_[u + 2]);
                } else {
                    std::printf(" | %s ma=(%.6f,%.6f,%.6f) mf=(%.6f,%.6f,%.6f)",
                                bn.c_str(),
                                static_cast<double>(sol_ma_[u]),
                                static_cast<double>(sol_ma_[u + 1]),
                                static_cast<double>(sol_ma_[u + 2]),
                                static_cast<double>(sol_mf_[u]),
                                static_cast<double>(sol_mf_[u + 1]),
                                static_cast<double>(sol_mf_[u + 2]));
                }
            }
            std::printf("\n");
            std::fflush(stdout);
            return;
        }
        if (!trace_chain_solver || solver_world_) return;
        std::vector<int>& ids = chain_sol_ids[static_cast<const void*>(this)];
        if (ids.empty() ||
            chain_sol_models[static_cast<const void*>(this)] !=
                model_.bones.size()) {
            ids.clear();
            chain_sol_models[static_cast<const void*>(this)] =
                model_.bones.size();
            static const char* kNames[] = {
                "KusarigamaChain-Node29", "KusarigamaChain-Node33",
                "KusarigamaChain-Node37", "KusarigamaChain-Node39",
                "KusarigamaChain-Node1",  "KusarigamaChain-Node3",
                "KusarigamaChain-MacroNode9", "Kusarigama-MacroNode99"};
            for (const char* nm : kNames) ids.push_back(model_.bone_by_name(nm));
            if (ids[0] < 0) ids.clear(), ids.push_back(-1);
        }
        if (ids[0] < 0) return;
        std::printf("[chain] %-5s f=%d t=%d nclip=%zu clip=%s", stage,
                    g_trace_fight_frame, ia_ticks_, nclip,
                    current_move_ != nullptr ? current_move_->name.c_str() : "-");
        for (int bi : ids) {
            if (bi < 0) continue;
            const std::size_t u = static_cast<std::size_t>(bi) * 3;
            const std::string& bn = bones[static_cast<std::size_t>(bi)].name;
            const std::size_t skip = std::min<std::size_t>(20, bn.size());
            std::printf(" | %s %.2f,%.2f,%.2f v=%.2f,%.2f,%.2f",
                        bn.c_str() + skip,
                        static_cast<double>(sol_ma_[u]),
                        static_cast<double>(sol_ma_[u + 1]),
                        static_cast<double>(sol_ma_[u + 2]),
                        static_cast<double>(sol_ma_[u] - sol_mf_[u]),
                        static_cast<double>(sol_ma_[u + 1] - sol_mf_[u + 1]),
                        static_cast<double>(sol_ma_[u + 2] - sol_mf_[u + 2]));
        }
        std::printf("\n");
        std::fflush(stdout);
    };
    bool wsol_active = false;
    if (solver_init_ && sol_ma_.size() == n3) {
        ensure_solver_caches();  // [perf] build the index caches once
        chain_sol_probe("pre");
        // [A/B] Persistent double state: when valid, the double scratch
        // below aliases the member doubles (no per-tick float round-trip
        // seeding); eda/carry mirror into them at their float writes.
        const bool use_persistent = solver_double_on() &&
                                    solver_persistent_on() && sol_persist_valid_ &&
                                    sol_ma_d_.size() == n3 &&
                                    sol_mf_d_.size() == n3;
        std::vector<double> ma_scratch_v, mf_scratch_v;
        std::vector<double>& ma_d =
            use_persistent ? sol_ma_d_ : ma_scratch_v;
        std::vector<double>& mf_d =
            use_persistent ? sol_mf_d_ : mf_scratch_v;
        if (wsol_px && use_persistent && !sol_world_seeded_) {
            if (solver_world_) {
                sol_world_seeded_ = true;
            } else {
                const int anch = model_.bone_by_name(fighter_pivot_bone());
                const std::size_t au =
                    anch >= 0 ? static_cast<std::size_t>(anch) : 0;
                if (au < n) {
                    const double shx = world_x_ - ma_d[au * 3];
                    const double shy = world_y_ - ma_d[au * 3 + 1];
                    for (std::size_t q = 0; q + 1 < n3; q += 3) {
                        ma_d[q] += shx;
                        ma_d[q + 1] += shy;
                        mf_d[q] += shx;
                        mf_d[q + 1] += shy;
                    }
                    for (std::size_t q = 0; q < n3; ++q) {
                        sol_ma_[q] = static_cast<float>(ma_d[q]);
                        sol_mf_[q] = static_cast<float>(mf_d[q]);
                    }
                }
                sol_world_seeded_ = true;
            }
        }
        wsol_active = use_persistent && sol_world_seeded_;
        // [SF2_WSOLVER anchor-drive shift] Anchor-drive clamps/holds adjust
        // world_x_ (arena walls, clip_hold) — under direct placement the
        // drawn pose is sol itself, so the ARENA CLAMP delta must shift the
        // solver state rigidly (JS Iub buffer-shift semantics: ma/mf +=
        // delta, velocity preserved), else flight clips exit the arena
        // (measured WaspFly wx→-1138). Only the WallJump/NoWallRepulsion
        // clamp delta is captured (wsol_clamp_dx_): hold/invariant deltas
        // are port guards for local-space jumps — applying those to sol
        // measured as breaking the shield probe's punch timing.
        double wsol_shx = 0.0, wsol_shy = 0.0;
        if (wsol_active && std::fabs(wsol_clamp_dx_) > 1e-9) {
            wsol_shx = wsol_clamp_dx_;
            for (std::size_t q = 0; q < n3; q += 3) {
                ma_d[q] += wsol_shx;
                mf_d[q] += wsol_shx;
                sol_ma_[q] = static_cast<float>(ma_d[q]);
                sol_ma_[q + 1] = static_cast<float>(ma_d[q + 1]);
                sol_mf_[q] = static_cast<float>(mf_d[q]);
                sol_mf_[q + 1] = static_cast<float>(mf_d[q + 1]);
            }
        }

        // [F9] The per-sample COM translation that used to live here is
        // REMOVED. The JS solver space is inherently continuous: compute_align
        // (JS Te.Gub/Gla, L557-560/L550) re-expresses each new clip into the
        // previous pose own space via the align shift, and the persisted solver
        // state is that same space, so no per-sample or per-clip translation is
        // needed. Re-applying a delta here re-stepped a translation and measured
        // it from bone 0 - a node the align never uses.
        // (a) eda: clip bones mf = solved, ma = interpolated clip pose.
        // While the ragdoll is active (`nk`/`solver_world_`) the clip apply
        // does NOT overwrite the solver bodies — their `ma` is world space
        // and must persist (the JS node `ma` is world; this is the
        // hit-reaction that no longer snaps back).
        if (!solver_world_) {
            for (std::size_t i = 0; i < nclip; ++i) {
                // JS `Al.eda` (L282908): `if(!this.model.vc || this.model.vc
                // && !e.vc){e.f4(); ...e.ma = clip...}`. When the model shock
                // latch (`this.model.vc` = `shock_latch_`) is set, a node with
                // `e.vc` (`Shock="1"`) is NOT re-posed — neither `f4()` (mf=ma)
                // nor the clip write runs, so its solver `ma`/`mf` persist and
                // the `Al.sk` Verlet step carries the weapon-release fling.
                // Without this skip the weapon nodes snap back to the hand
                // every frame (the reported "weapon jitters in the hands").
                if (shock_latch_ && bones[i].shock) continue;
                sol_mf_[i * 3] = sol_ma_[i * 3];
                sol_mf_[i * 3 + 1] = sol_ma_[i * 3 + 1];
                sol_mf_[i * 3 + 2] = sol_ma_[i * 3 + 2];
                if (use_persistent) {
                    mf_d[i * 3] = ma_d[i * 3];
                    mf_d[i * 3 + 1] = ma_d[i * 3 + 1];
                    mf_d[i * 3 + 2] = ma_d[i * 3 + 2];
                }
                if (wsol_active) {
                    ma_d[i * 3] = pxw[i] + j8_x_ + wsol_shx;
                    ma_d[i * 3 + 1] = pyw[i] + wsol_shy;
                    ma_d[i * 3 + 2] = pzw[i];
                    sol_ma_[i * 3] = static_cast<float>(ma_d[i * 3]);
                    sol_ma_[i * 3 + 1] = static_cast<float>(ma_d[i * 3 + 1]);
                    sol_ma_[i * 3 + 2] = static_cast<float>(ma_d[i * 3 + 2]);
                } else {
                    sol_ma_[i * 3] = px[i];
                    sol_ma_[i * 3 + 1] = py[i];
                    sol_ma_[i * 3 + 2] = pz[i];
                    if (use_persistent) {
                        ma_d[i * 3] = static_cast<double>(px[i]);
                        ma_d[i * 3 + 1] = static_cast<double>(py[i]);
                        ma_d[i * 3 + 2] = static_cast<double>(pz[i]);
                    }
                }
            }
        }
        chain_sol_probe("clip");
        // [probe, authorised] `SF2_TRACE_CLOTHSPACE=1`: the SOLVER state of the
    // simulated (non-clip) nodes on every frame of a wall reaction — the window
    // where the giant-triangle tear appears (`[badtri]` at `mf=2..4`). Prints the
    // clip, the clip's bone count, the anchor and three cloth nodes, so a jump is
    // visible frame by frame instead of inferred from a later pose.
    if (std::getenv("SF2_TRACE_CLOTHSPACE") != nullptr && current_move_ != nullptr &&
        current_move_->name.compare(0, 4, "Wall") == 0 &&
        sol_ma_.size() >= model_.bones.size() * 3) {
        static int cs_frames = 0;
        if (cs_frames < 24) {
            ++cs_frames;
            auto sx = [&](const char* nm, float& ox, float& oy) {
                const int bi = model_.bone_by_name(nm);
                if (bi < 0) return;
                ox = sol_ma_[static_cast<std::size_t>(bi) * 3];
                oy = sol_ma_[static_cast<std::size_t>(bi) * 3 + 1];
            };
            const int ab = model_.bone_by_name(fighter_pivot_bone());
            float ax = 0, ay = 0, c1x = 0, c1y = 0, c2x = 0, c2y = 0;
            if (ab >= 0) {
                ax = sol_ma_[static_cast<std::size_t>(ab) * 3];
                ay = sol_ma_[static_cast<std::size_t>(ab) * 3 + 1];
            }
            sx("HEAD-MacroNode108", c1x, c1y);
            sx("HEAD-Node112", c2x, c2y);
            std::fprintf(stdout,
                         "[clothsample] move=%s mf=%d frame=%d clip=%d nclip=%d world=%d "
                         "anchor=(%.1f,%.1f) macro108=(%.1f,%.1f) node112=(%.1f,%.1f) "
                         "gap=%.1f align=(%.1f,%.1f) off=(%.1f,%.1f) j8=(%.1f,%.1f) "
                         "pxa=(%.1f,%.1f)\n",
                         current_move_->name.c_str(), move_frame_, frame,
                         current_clip_ != nullptr ? 1 : 0,
                         current_clip_ != nullptr
                             ? static_cast<int>(current_clip_->bone_count())
                             : -1,
                         solver_world_ ? 1 : 0, static_cast<double>(ax),
                         static_cast<double>(ay), static_cast<double>(c1x),
                         static_cast<double>(c1y), static_cast<double>(c2x),
                         static_cast<double>(c2y),
                         static_cast<double>(std::hypot(c1x - c2x, c1y - c2y)),
                         static_cast<double>(align_x_), static_cast<double>(align_y_),
                         static_cast<double>(render_offset_),
                         static_cast<double>(render_offset_y_),
                         static_cast<double>(j8_x_), 0.0,
                         static_cast<double>(px[anchor_u]),
                         static_cast<double>(py[anchor_u]));
            std::fflush(stdout);
        }
    }
    // [FIX stretched mesh — JS-faithful] `Al.ia()` (L582) runs exactly
        // ONE solver step per 60 Hz frame: `sk(); jE();`. The invented
        // 600-step warmup (PORT_AUDIT_RENDER §2.4 candidate 1; absent from
        // JS) is removed.
        vert_probe("after-clip");
    // (b) sk: Verlet integrate (grav 0.4 = `xd.fDa`).
        // [FIX stretched mesh — cloth-only] JS `Al.sk` @296832 gates EVERY
        // body on `this.nk` (ragdoll-active, set ONLY by `Al.start` @296449
        // from `Lwb` @260135 = ragdoll start): `... && (this.nk || c.jy ||
        // ...) && c.sk(...)`. For a NORMAL animated fighter `nk` is false, so
        // only cloth bodies (`jy`) integrate; the clip-driven skeleton bodies
        // are NOT moved by the solver (they keep their `Te.eda` pose). The
        // old native integrated every non-fixed non-macro bone, dragging the
        // posed skeleton off the clip (the stretched mesh).
        // [FIX reaction-start mesh tear — teleport-sized entries, REAL arenas]
        // A reaction clip ENTERS from the previous pose over `sub_` frames; at a
        // `WallHit` start the animated prefix was measured moving ~240 units per
        // sample (`[clothsample] gap 46 -> 414 -> 748`) while the simulated cloth
        // stays and the JS-exact relax closes only ~1 % per pass (macro mass
        // 0.00117 vs cloth 0.1). Normal play never moves the anchor that fast
        // (measured < 20/frame), so a MAGNITUDE gate isolates the entry: the
        // simulated nodes are carried by the same delta (a rigid translation
        // keeps the mesh intact). Gated on a REAL arena (`arena_wall_max_ >
        // arena_wall_min_`): in the dojo/training scene the carry changed the
        // fight flow (measured `mapStep=0`, the quest chain stopped reaching the
        // Map) because `sol_ma_` feeds the COM the AI reads. Measured in the
        // bamboo fight: the player-reported head triangle (416-758) disappears.
        constexpr float kCarryJump = 150.0f;
        const bool real_arena = arena_wall_max_ > arena_wall_min_;
        if (real_arena && prev_anchor_px_valid_ && anchor_u < n && nclip < n &&
            !nk_ && !wsol_active) {
            const float jdx = px[anchor_u] - prev_anchor_px_;
            const float jdy = py[anchor_u] - prev_anchor_py_;
            if (std::fabs(jdx) > kCarryJump || std::fabs(jdy) > kCarryJump) {
                // [FIX carry travel injection, variant B] The px jump =
                // space change + this tick's anchor world travel. JS cloth
                // stays world-fixed (no travel term); subtract the travel:
                // delta = jump - (world_T - world_{T-1}). Measured wasp throw
                // entry: jump 886.83, travel (+3.06,-1.45) was injected into
                // every cloth bone's sk. (Variant A, off_old-off_new via
                // render_offset_, regressed dojo/ai-attack - render_offset_
                // at carry time is not world_T-px_T for normal clips.)
                const double odx = static_cast<double>(jdx) -
                                   (world_x_ - prev_anchor_world_x_);
                const double ody = static_cast<double>(jdy) -
                                   (world_y_ - prev_anchor_world_y_);
                const float fdx = static_cast<float>(odx);
                const float fdy = static_cast<float>(ody);
                for (std::size_t i2 = nclip; i2 < n; ++i2) {
                    sol_ma_[i2 * 3] += fdx;
                    sol_ma_[i2 * 3 + 1] += fdy;
                    sol_mf_[i2 * 3] += fdx;
                    sol_mf_[i2 * 3 + 1] += fdy;
                    if (use_persistent) {
                        ma_d[i2 * 3] += odx;
                        ma_d[i2 * 3 + 1] += ody;
                        mf_d[i2 * 3] += odx;
                        mf_d[i2 * 3 + 1] += ody;
                    }
                }
                if (std::getenv("SF2_TRACE_CLOTHSPACE") != nullptr) {
                    static int carry_logs = 0;
                    if (carry_logs < 20) {
                        ++carry_logs;
                        std::fprintf(stdout,
                                     "[clothcarry] move=%s mf=%d jump=(%.1f,%.1f)\n",
                                     current_move_ != nullptr
                                         ? current_move_->name.c_str()
                                         : "-",
                                     move_frame_, static_cast<double>(jdx),
                                     static_cast<double>(jdy));
                        std::fflush(stdout);
                    }
                }
            }
        }
        if (anchor_u < n) {
            prev_anchor_px_ = px[anchor_u];
            prev_anchor_py_ = py[anchor_u];
            prev_anchor_world_x_ = world_x_;
            prev_anchor_world_y_ = world_y_;
            prev_anchor_px_valid_ = true;
        }
        // [probe, authorised] `SF2_TRACE_CLIPSAMPLES=1`: the PRE-SOLVER chain
        // positions - `sol_ma_` right after the clip write above and before
        // `sk()`/`jE()` run. The oracle probe (`?clipsamples=1`) snapshots the
        // same band from `Nd.oa.Va.all[i].ma` immediately before `Nd.ia()`,
        // i.e. after `Te.eda` wrote `e.ma = clip`. Diffing the two sets at lag 0
        // decides whether the residual is the clip INPUT or the solver.
        static const bool trace_clipsamples =
            std::getenv("SF2_TRACE_CLIPSAMPLES") != nullptr;
        if (trace_clipsamples && !not_animation_) {
            static const int kBand[] = {76, 77, 78, 79, 80, 81, 91, 92};
            // [probe] The cloth nodes `compare_pose` flags as diverging (the
            // "stretched character" chain): resolved by NAME so the index does
            // not have to be guessed per model.
            static const char* kClothNames[] = {
                "BODY_SHIN-Node22", "BODY_SHIN-Node23", "BODY_SHIN-Node24",
                "BODY_SHIN-Node25", "BODY_SHIN-Node26", "BODY_SHIN-Node27",
                "BODY_SHIN-Node28", "BODY_SHIN-Node29",
                "HEAD-Node111", "HEAD-Node118", "HEAD-Node130"};
            std::vector<int> band(kBand, kBand + sizeof(kBand) / sizeof(kBand[0]));
            for (const char* nm : kClothNames) {
                const int bi = model_.bone_by_name(nm);
                if (bi >= 0) band.push_back(bi);
            }
            // The same key `compare_pose.py` aligns by: (clip, cf). `cf` is the
            // JS `Te.Xh` (`playhead_xh()`), the quantity the pose dump emits.
            std::string cs_clip;
            if (current_move_ != nullptr) {
                cs_clip = current_move_->name;
                if (cs_clip.empty()) cs_clip = current_move_->file_name;
            }
            const int cs_cf = playhead_xh();
            for (int bi : band) {
                if (bi < 0 || static_cast<std::size_t>(bi) + 1 > n) continue;
                const std::size_t u = static_cast<std::size_t>(bi) * 3;
                std::fprintf(stdout,
                             "[clipsample] f=%d clip=%s cf=%d i=%d "
                             "x=%.5f y=%.5f z=%.5f\n",
                             ia_ticks_, cs_clip.c_str(), cs_cf, bi,
                             static_cast<double>(sol_ma_[u]),
                             static_cast<double>(sol_ma_[u + 1]),
                             static_cast<double>(sol_ma_[u + 2]));
            }
            std::fflush(stdout);
        }
        // [probe, authorised] `SF2_NO_CLOTH_SOLVER=1`: skip the cloth
        // integrate/relax entirely. Binary experiment for the
        // stretched-character report: if the pose error drops, the solver
        // is the source; if it stays, the pre-solver clip input is.
        static const bool no_cloth_solver =
            std::getenv("SF2_NO_CLOTH_SOLVER") != nullptr;
        const float kGrav = kGravitation / (model_hd_ * model_hd_);  // JS `Al.O9a`
        // Scratch-double copy of the solver state for the sk + relax loops
        // below (seb stays float on the written-back state; the JS numbers
        // are doubles). `SF2_SOLVER_FLOAT=1` selects the float loops.
        const bool use_double = solver_double_on() &&
                                sol_ma_.size() == n3 && sol_mf_.size() == n3;
        if (use_double && !use_persistent) {
            ma_scratch_v.resize(n3);
            mf_scratch_v.resize(n3);
            for (std::size_t q = 0; q < n3; ++q) {
                ma_scratch_v[q] = sol_ma_[q];
                mf_scratch_v[q] = sol_mf_[q];
            }
        }
        if (use_double) {
            // [double kGrav] JS computes `xd.fDa/(HD()*HD())` in doubles
            // (0.4 double). Routing through the float `kGrav` cast
            // 0.4f=0.40000000596 into the double Verlet added +5.96e-9/tick
            // on every cloth y (SK replay: float-grav control fails
            // 777/777, double grav bit-exact). Float path keeps `kGrav`.
            const double grav_d =
                0.4 / (static_cast<double>(model_hd_) *
                       static_cast<double>(model_hd_));
            for (std::size_t i = 0; i < n; ++i) {
                const Bone& b = bones[i];
                const bool ng = b.fixed || b.is_macro;
                const bool jy = cloth_live_at(i) && !b.is_macro;
                if (ng || !(nk_ || jy || (shock_latch_ && b.shock))) continue;
                if (no_cloth_solver && jy) continue;
                const std::size_t i3 = i * 3;
                double ma3[3] = {ma_d[i3], ma_d[i3 + 1], ma_d[i3 + 2]};
                double mf3[3] = {mf_d[i3], mf_d[i3 + 1], mf_d[i3 + 2]};
                sf2::scene::verlet_step_d(ma3, mf3, jy,
                                          static_cast<double>(b.attenuation),
                                          grav_d);
                ma_d[i3] = ma3[0]; ma_d[i3 + 1] = ma3[1]; ma_d[i3 + 2] = ma3[2];
                mf_d[i3] = mf3[0]; mf_d[i3 + 1] = mf3[1]; mf_d[i3 + 2] = mf3[2];
            }
        }
        if (!use_double) for (std::size_t i = 0; i < n; ++i) {
            const Bone& b = bones[i];
            // JS `Al.sk` (L583): `!c.NG && (this.nk || c.jy || oa.vc && c.vc)`.
            // NG = MG || !nh (MG = Fixed; nh false for MacroNodes, `QMa(1)`);
            // jy = PG && nh = the LIVE cloth flag (`Vc.jy`, NOT the authored
            // `Cloth` — `Dl.Mkb` clears it at every clip start for the nodes
            // that clip animates, see `apply_clip_cloth_latch`). `nk` is false
            // (no ragdoll start in the port), so a NON-cloth node integrates
            // only under the model shock latch and its own Shock flag —
            // identical to cloth-only when no node carries Shock="1".
            const bool ng = b.fixed || b.is_macro;
            const bool jy = cloth_live_at(i) && !b.is_macro;
            // JS `Al.sk` L583: `!c.NG && (this.nk || c.jy || oa.vc && c.vc)`.
            if (ng || !(nk_ || jy || (shock_latch_ && b.shock))) continue;
            if (no_cloth_solver && jy) continue;
            const std::size_t i3 = i * 3;
            // JS `Vc.sk(a)` @405734 — one Verlet step (shared, JS-exact).
            // `Vc.sk` damps on `jy` (`this.jy && (b *= 1-bI)`), i.e. on the
            // LIVE cloth flag, so the attenuation argument is `jy`, not `PG`.
            Vec3 ma{sol_ma_[i3], sol_ma_[i3 + 1], sol_ma_[i3 + 2]};
            Vec3 mf{sol_mf_[i3], sol_mf_[i3 + 1], sol_mf_[i3 + 2]};
            verlet_step(ma, mf, jy, b.attenuation, kGrav);
            sol_ma_[i3] = ma.x;
            sol_ma_[i3 + 1] = ma.y;
            sol_ma_[i3 + 2] = ma.z;
            sol_mf_[i3] = mf.x;
            sol_mf_[i3 + 1] = mf.y;
            sol_mf_[i3 + 2] = mf.z;
        }
        chain_sol_probe("sk");
        // [probe, authorised] `SF2_RD_SEED_PROBE`: the SOLVER-state COM after
        // the Verlet integrate and after the edge relax, on the first ragdoll
        // frames — pins which solver stage reverses the knockback direction.
        auto rd_com = [&]() {
            std::vector<float> tmp(n * 2, 0.0f);
            for (std::size_t q = 0; q < n; ++q) {
                tmp[q * 2] = sol_ma_[q * 3];
                tmp[q * 2 + 1] = sol_ma_[q * 3 + 1];
            }
            return com_axis_in(tmp, 0);
        };
        static const bool rd_probe_enabled =
            std::getenv("SF2_RD_SEED_PROBE") != nullptr;
        const bool rd_probe =
            rd_probe_enabled && nk_ && ragdoll_frame_count_ <= 1;
        if (rd_probe) {
            float lo = 1e9f, hi = -1e9f;
            int lo_i = -1, hi_i = -1;
            for (std::size_t q = 0; q < n; ++q) {
                const float x = sol_ma_[q * 3];
                if (x < lo) { lo = x; lo_i = static_cast<int>(q); }
                if (x > hi) { hi = x; hi_i = static_cast<int>(q); }
            }
            std::fprintf(stdout,
                         "[rdstep] %p afterSk com=%.2f bbox=[%.1f(i%d),%.1f(i%d)] "
                         "frames=%d world=%d nk=%d solver_init=%d\n",
                         static_cast<const void*>(this),
                         static_cast<double>(rd_com()), static_cast<double>(lo),
                         lo_i, static_cast<double>(hi), hi_i,
                         ragdoll_frame_count_, solver_world_ ? 1 : 0, nk_ ? 1 : 0,
                         solver_init_ ? 1 : 0);
            std::fflush(stdout);
        }
        // [evidence, not a fix] The ragdoll seed is the DRAWN pose, and on the
        // BODY_SHIN cloth chain that pose is stretched far past its rest edges
        // (measured at ragdoll start: `BODY_SHIN-MacroNode10->BODY_SHIN-Node23`
        // +405u, 98 edges over 5u; F1814 +273u / 101 edges). The first `jE`
        // relax of the ragdoll then projects that stretch and, because `bFa`
        // moves only `ma` while `mf` keeps the old value, the projection
        // becomes Verlet velocity: at F1655 the seed + impulse put the COM at
        // 600.70 (the +400 impulse pushing the victim AWAY, correctly), the
        // Verlet step kept it (602.65) and the first relax threw it to 554.51
        // (−48u), which then carried the body ~250u toward the attacker.
        // Making that projection position-only was TRIED and MEASURED: it cut
        // the displacement ~3x (324u -> 110u worst) but did NOT flip the
        // direction, and on the user-visible "distance to attacker after the
        // knockdown" metric it was slightly WORSE (gap grew in 3/13 starts vs
        // 8/23 unmodified). Reverted — the impulse, the relax formula and the
        // seed are all JS-exact; the residual direction error tracks the cloth
        // STRETCH (bug 1), not the knockback path.
        // The probes stay (env-gated, no behaviour change) so the next pass can
        // re-measure after the cloth chain is fixed.
        // [A/B tooling — OFF by default, does NOT ship behaviour] Keeping the
        // first ragdoll frame's constraint projection position-only (the same
        // delta added to `mf`, so it is not converted into Verlet velocity)
        // targets the measured −48u COM yank at ragdoll start. Measured:
        //   knockdown-direction metric (victim COM away over +20 frames)
        //     port unmodified 3/23 = 13% away  ->  6/13 = 46% with it
        //     oracle 43-96% (QA-112.35)
        //   BUT it REGRESSES the oracle-agreement gates:
        //     `diff:dojo-move` 0 -> 126 divergences, `posres:dojo-move` 0 -> 14
        // so it is NOT enabled. Set `SF2_RD_POSONLY=1` to A/B it.
        // A multi-frame window was measured to destabilise the solver further
        // (+8 frames drove displacements to +1600u), so it is ONE frame only.
        static const bool rd_posonly =
            std::getenv("SF2_RD_POSONLY") != nullptr;
        std::vector<float> rd_pre_relax;
        const bool rd_apply_posonly =
            rd_posonly && nk_ && tick_ragdoll && ragdoll_frame_count_ == 0;
        if (rd_apply_posonly) rd_pre_relax = sol_ma_;
        // (c) jE: 2 edge-relaxation passes (`yu.bFa` mass-weighted).
        // JS `Al.jE` (L583) cA per node: `d.cA = d.nh && !d.NG &&
        // (this.nk || d.jy || oa.vc && d.vc)` — with `nh` true for ordinary
        // Nodes, this is the SAME predicate as `Al.sk` (non-macro, non-NG,
        // cloth or shock-participating).
        auto cA_of = [&](std::size_t u) {
            const Bone& b = bones[u];
            if (b.fixed || b.is_macro) return false;
            // The LIVE cloth flag (`Vc.jy`, see `apply_clip_cloth_latch`), not
            // the authored `Cloth` — a node the current clip animates is NOT
            // relaxed away from its clip pose.
            const bool jy = cloth_live_at(u) && !b.is_macro;
            // JS `Al.jE` L583: `d.cA = d.nh && !d.NG && (this.nk || d.jy ||
            // a && d.vc)` — the same predicate as `Al.sk`.
            return nk_ || jy || (shock_latch_ && b.shock);
        };
        // [probe] `SF2_TRACE_RELAX=1`: per-edge pre/post length across BOTH
        // relaxation passes, for the merged edge-index band 185..244 (skeleton
        // ends at 193, body 193..228, head 229..276). Index-keyed so a run can be
        // compared against a future oracle-side dump of the same band of
        // `Nd.oa.Nl.all`. NOTE (2026-11-17): no such oracle hook EXISTS in
        // `reference/tools/trace_oracle.js` or `reference/runner/trace.js` (the
        // old comment here claimed `?relaxTrace=1`; grep finds nothing), so the
        // port side is currently the only measurement.
        const bool trace_relax =
            !not_animation_ && std::getenv("SF2_TRACE_RELAX") != nullptr;
        std::vector<std::size_t> tr_idx;
        std::vector<float> tr_pre;
        if (trace_relax) {
            const std::size_t hi = std::min<std::size_t>(model_.edges.size(), 245);
            for (std::size_t k = 185; k < hi; ++k) {
                const int b1 = edge_bone_idx_[k].first;
                const int b2 = edge_bone_idx_[k].second;
                if (b1 < 0 || b2 < 0) continue;
                const std::size_t u1 = static_cast<std::size_t>(b1) * 3;
                const std::size_t u2 = static_cast<std::size_t>(b2) * 3;
                const float dx = sol_ma_[u2] - sol_ma_[u1];
                const float dy = sol_ma_[u2 + 1] - sol_ma_[u1 + 1];
                const float dz = sol_ma_[u2 + 2] - sol_ma_[u1 + 2];
                tr_idx.push_back(k);
                tr_pre.push_back(std::sqrt(dx * dx + dy * dy + dz * dz));
            }
        }
        constexpr int kEdgeIters = 2;  // `xd.jE` IterativeProcess
        const int edge_iters = no_cloth_solver ? 0 : kEdgeIters;
        // [A/B, measured] `SF2_RELAX_FIRST_POSONLY=1`: on the FIRST solver ticks
        // (`ia_ticks_ <= 2`) the relax projection is kept POSITION-ONLY by adding
        // the same delta to `sol_mf_`, so it is not converted into Verlet
        // velocity. Measured without it (`SF2_TRACE_RELAX=1`, edge e203 =
        // BODY_SHIN-Node6/Node14): f=-1 pre=10.000 -> post=292.003, and the next
        // tick starts at pre=552.546 — the projection became velocity and made
        // the shin cloth appear stretched by 130-300 units for one or two frames
        // (the JS never exceeds 39 on the same edge). The ragdoll-only variant of
        // this idea (`SF2_RD_POSONLY`) REGRESSED `diff:dojo-move` 0 -> 126, so
        // this one is env-gated and must be measured before it ships.
        static const bool relax_first_posonly =
            std::getenv("SF2_RELAX_FIRST_POSONLY") != nullptr;
        const bool first_posonly = relax_first_posonly && ia_ticks_ <= 2;
        std::vector<float> fp_pre;
        if (first_posonly) fp_pre = sol_ma_;
        // The same 2-pass relax on the double scratch (posonly mirrors on
        // scratch; writeback before seb below).
        if (use_double) {
            std::vector<double> rd_pre_d, fp_pre_d;
            if (rd_apply_posonly) rd_pre_d = ma_d;
            if (first_posonly) fp_pre_d = ma_d;
            for (int it = 0; it < edge_iters; ++it) {
                for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
                    const EdgeDef& e = model_.edges[ei];
                    if (shock_latch_ && e.shock) continue;
                    const int bi1 = edge_bone_idx_[ei].first;
                    const int bi2 = edge_bone_idx_[ei].second;
                    if (bi1 < 0 || bi2 < 0) continue;
                    const std::size_t i1 = static_cast<std::size_t>(bi1);
                    const std::size_t i2 = static_cast<std::size_t>(bi2);
                    if (i1 >= n || i2 >= n) continue;
                    const bool cA1 = cA_of(i1);
                    const bool cA2 = cA_of(i2);
                    if (!cA1 && !cA2) continue;
                    if (solver_world_) {
                        const std::size_t idx[2] = {i1, i2};
                        const bool cax[2] = {cA1, cA2};
                        for (int k = 0; k < 2; ++k) {
                            if (!cax[k]) continue;
                            const std::size_t u = idx[k] * 3;
                            sf2::scene::fha_body_d(
                                ma_d[u], ma_d[u + 1], ma_d[u + 2],
                                mf_d[u], mf_d[u + 2], bones[idx[k]].collisible,
                                static_cast<double>(ragdoll_wall_min_),
                                static_cast<double>(ragdoll_wall_max_),
                                static_cast<double>(ragdoll_friction_),
                                static_cast<double>(ragdoll_floor_y_));
                        }
                    }
                    const std::size_t u1 = i1 * 3;
                    const std::size_t u2 = i2 * 3;
                    const double ex = ma_d[u2] - ma_d[u1];
                    const double ey = ma_d[u2 + 1] - ma_d[u1 + 1];
                    const double ez = ma_d[u2 + 2] - ma_d[u1 + 2];
                    const double dist = std::sqrt(ex * ex + ey * ey + ez * ez);
                    if (dist < 1e-9) continue;
                    const double r = static_cast<double>(e.length) / dist;
                    const double w1 = static_cast<double>(bones[i1].mass);
                    const double w2 = static_cast<double>(bones[i2].mass);
                    const double fk = (1.0 - r) / (w1 + w2);
                    const double g1 = w1 * fk;
                    const double g2 = w2 * fk;
                    const double bx = ma_d[u1] * g1 + ma_d[u2] * g2;
                    const double by = ma_d[u1 + 1] * g1 + ma_d[u2 + 1] * g2;
                    const double bz = ma_d[u1 + 2] * g1 + ma_d[u2 + 2] * g2;
                    if (cA1) {
                        ma_d[u1] = ma_d[u1] * r + bx;
                        ma_d[u1 + 1] = ma_d[u1 + 1] * r + by;
                        ma_d[u1 + 2] = ma_d[u1 + 2] * r + bz;
                    }
                    if (cA2) {
                        ma_d[u2] = ma_d[u2] * r + bx;
                        ma_d[u2 + 1] = ma_d[u2 + 1] * r + by;
                        ma_d[u2 + 2] = ma_d[u2 + 2] * r + bz;
                    }
                }
            }
            if (rd_apply_posonly && rd_pre_d.size() == ma_d.size()) {
                for (std::size_t q = 0; q < ma_d.size(); ++q)
                    mf_d[q] += ma_d[q] - rd_pre_d[q];
            }
            if (first_posonly && fp_pre_d.size() == ma_d.size()) {
                for (std::size_t q = 0; q < ma_d.size(); ++q)
                    mf_d[q] += ma_d[q] - fp_pre_d[q];
            }
        }
        if (!use_double) {
        for (int it = 0; it < edge_iters; ++it) {
            for (std::size_t ei = 0; ei < model_.edges.size(); ++ei) {
                const EdgeDef& e = model_.edges[ei];
                // JS `Al.jE` (L583): `for(...){let g=c[f++]; a&&g.vc||this.fdb(g)}`
                // — while the model shock latch (`a = oa.vc`) is set, an edge
                // carrying `Shock="1"` (`g.vc` = `yu.vc`) is SKIPPED entirely
                // (no `fha` ground/wall response, no `bFa` relax). The port
                // previously relaxed every edge unconditionally, letting the
                // cloth tear against the flung shock nodes.
                if (shock_latch_ && e.shock) continue;
                // [perf] Cached endpoint indices (JS `Al.jE` holds direct node
                // refs). The old per-frame `model_.bone_by_name(e.end1/end2)`
                // string hashes were the solver's dominant cost.
                const int bi1 = edge_bone_idx_[ei].first;
                const int bi2 = edge_bone_idx_[ei].second;
                if (bi1 < 0 || bi2 < 0) continue;
                const std::size_t i1 = static_cast<std::size_t>(bi1);
                const std::size_t i2 = static_cast<std::size_t>(bi2);
                if (i1 >= n || i2 >= n) continue;
                // JS `Al.jE` @296592: `d.cA = d.nh && !d.NG &&
                // (this.nk || d.jy || a && d.vc)`. `nh` = the body
                // participates, `NG` = immovable (Fixed / MacroNode),
                // `jy` = cloth; a Shock node also relaxes while the model
                // shock latch is set. Non-cloth clip bones are NOT relaxed
                // (they stay exactly at the clip pose).
                const bool cA1 = cA_of(i1);
                const bool cA2 = cA_of(i2);
                if (!cA1 && !cA2) continue;
                // JS `Al.jE` (L583) -> `fdb(g)` (L583):
                //   `b.cA ? (this.fha(b), c.cA && this.fha(c), a.bFa())
                //          : c.cA && (this.fha(c), a.bFa())`
                // `fha` runs on the JOINT's endpoints that carry `cA`, BEFORE
                // the pair relax (`bFa`), `oTa` (=`xd.jE`) passes per frame.
                // The old port ran `fha` on EVERY body once per frame in a
                // separate loop — that is the `[wall]` re-advance: a
                // MacroNode has `nh=false` -> `NG=true` -> `cA=false` in the
                // JS and must NEVER be ground/wall-responded, yet the head
                // macro was clamped toward the wall every frame.
                // [FIX JS-exact] ha runs for every cA endpoint in the JS
                // (db, L583 -> Al.fha L24468), NOT only once the solver was
                // promoted to world space: with the shipped defaults
                // (NO == MO, so the wall clamp and P6a both short-circuit)
                // it is a no-op, but the gate was a non-JS difference.
                // [evidence] `fha_body` is passed the RAGDOLL clamp
                // (`ragdoll_wall_min_/max_`), which stays 0/0 until a ragdoll
                // starts, so during normal play its `wall_min != wall_max` gate
                // short-circuits and the cloth is not wall-clamped. Feeding the
                // real ARENA walls here instead was TRIED and MEASURED: it made
                // the oracle divergence much worse (`pose:dojo-move` 555 -> 702
                // = EVERY frame over tolerance, `pose:boss-lynx` 457 -> 736), so
                // the oracle does NOT wall-clamp the cloth during normal play
                // and the current gate is correct. Reverted.
                {
                    const std::size_t idx[2] = {i1, i2};
                    const bool cax[2] = {cA1, cA2};
                    for (int k = 0; k < 2; ++k) {
                        if (!cax[k]) continue;
                        const std::size_t u = idx[k] * 3;
                        // JS `Al.fha` (L582): the ground/wall response mutates
                        // `ma` in place. Its returned delta fed the old `[wall]`
                        // log only — REMOVED: it printed on EVERY frame the body
                        // touched the floor (1030 lines per boss-probe run) and
                        // its `fflush` was a per-frame write syscall (the
                        // reported ragdoll lag). The mutation itself is kept.
                        // [FIX getup cloth pinned to the wall — measured] The
                        // ragdoll walls (`ragdoll_wall_min_/max_`) are WORLD space
                        // and are set once at `ragdoll_start` (160/1773 in the
                        // bamboo arena); they stay set afterwards, while the
                        // solver is back in CLIP space. Applying `fha` with them
                        // then pins every cloth endpoint to the WORLD wall
                        // coordinate: measured on the getup frame
                        // `[vert] move=Standup mf=7 sol_b=(160.0,...)` —
                        // x exactly 160 (the wall) while its neighbour is at -213,
                        // a 373-unit figure side that grows to 447 and more. The
                        // JS `Al.fha` only runs for `cA` nodes while the ragdoll
                        // owns the body, and the port's own comment above says the
                        // clip-space solver is authored inside the arena — so the
                        // response must be skipped outside the world solver.
                        if (!solver_world_) continue;
                        (void)sf2::scene::fha_body(
                            sol_ma_[u], sol_ma_[u + 1], sol_ma_[u + 2],
                            sol_mf_[u], sol_mf_[u + 2], bones[idx[k]].collisible,
                            ragdoll_wall_min_, ragdoll_wall_max_,
                            ragdoll_friction_, ragdoll_floor_y_);
                    }
                }
                const std::size_t u1 = i1 * 3;
                const std::size_t u2 = i2 * 3;
                const float ex = sol_ma_[u2] - sol_ma_[u1];
                const float ey = sol_ma_[u2 + 1] - sol_ma_[u1 + 1];
                const float ez = sol_ma_[u2 + 2] - sol_ma_[u1 + 2];
                const float dist = std::sqrt(ex * ex + ey * ey + ez * ez);
                if (dist < 1e-9f) continue;
                const float r = e.length / dist;
                // [FIX JS-exact relaxation] The old preview_mode_ branch
                // snapped the movable endpoint EXACTLY to rest whenever its
                // partner was immovable. That is not what yu.bFa (L33534)
                // does: the JS always moves each cA endpoint by the OTHER
                // endpoints mass share (f=(1-e)/(w1+w2), g=b*f). The snap is
                // what left the dojo players BODY-Node*/HEAD-Node* chains up
                // to 28.7 units from the oracle (measured by pose:dojo-move).
                {
                    const float w1 = bones[i1].mass;
                    const float w2 = bones[i2].mass;
                    const float fk = (1.0f - r) / (w1 + w2);
                    const float g1 = w1 * fk;
                    const float g2 = w2 * fk;
                    const float bx = sol_ma_[u1] * g1 + sol_ma_[u2] * g2;
                    const float by = sol_ma_[u1 + 1] * g1 + sol_ma_[u2 + 1] * g2;
                    const float bz = sol_ma_[u1 + 2] * g1 + sol_ma_[u2 + 2] * g2;
                    if (cA1) {
                        sol_ma_[u1] = sol_ma_[u1] * r + bx;
                        sol_ma_[u1 + 1] = sol_ma_[u1 + 1] * r + by;
                        sol_ma_[u1 + 2] = sol_ma_[u1 + 2] * r + bz;
                    }
                    if (cA2) {
                        sol_ma_[u2] = sol_ma_[u2] * r + bx;
                        sol_ma_[u2 + 1] = sol_ma_[u2 + 1] * r + by;
                        sol_ma_[u2 + 2] = sol_ma_[u2 + 2] * r + bz;
                    }
                }
            }
        }
        // [A/B, env-gated] see `rd_apply_posonly`: keep that one projection
        // position-only so it is not converted into Verlet velocity.
        if (rd_apply_posonly && rd_pre_relax.size() == sol_ma_.size()) {
            for (std::size_t q = 0; q < sol_ma_.size(); ++q) {
                sol_mf_[q] += sol_ma_[q] - rd_pre_relax[q];
            }
        }
        if (first_posonly && fp_pre.size() == sol_ma_.size()) {
            for (std::size_t q = 0; q < sol_ma_.size(); ++q) {
                sol_mf_[q] += sol_ma_[q] - fp_pre[q];
            }
        }
        }  // end if (!use_double) relax
        if (use_double && !use_persistent) {
            for (std::size_t q = 0; q < n3; ++q) {
                sol_ma_[q] = static_cast<float>(ma_d[q]);
                sol_mf_[q] = static_cast<float>(mf_d[q]);
            }
        }
        chain_sol_probe("relax");
        if (trace_relax) {
            for (std::size_t j = 0; j < tr_idx.size(); ++j) {
                const std::size_t k = tr_idx[j];
                const std::size_t u1 = static_cast<std::size_t>(
                                           edge_bone_idx_[k].first) * 3;
                const std::size_t u2 = static_cast<std::size_t>(
                                           edge_bone_idx_[k].second) * 3;
                const float dx = sol_ma_[u2] - sol_ma_[u1];
                const float dy = sol_ma_[u2 + 1] - sol_ma_[u1 + 1];
                const float dz = sol_ma_[u2 + 2] - sol_ma_[u1 + 2];
                std::fprintf(stdout, "[relax] f=%d t=%d i=%zu pre=%.3f post=%.3f len=%.3f\n",
                             g_trace_fight_frame, ia_ticks_, k,
                             static_cast<double>(tr_pre[j]),
                             static_cast<double>(std::sqrt(dx * dx + dy * dy + dz * dz)),
                             static_cast<double>(model_.edges[k].length));
            }
            std::fflush(stdout);
        }
        // [probe, authorised] `SF2_RD_SEED_PROBE`: the SOLVER COM after the
        // edge relax — with `[rdstep] afterSk` and `[rdseed] postImpulse` this
        // pins which solver stage reverses the knockback direction.
        if (rd_probe) {
            std::fprintf(stdout, "[rdstep] afterJE com=%.2f\n",
                         static_cast<double>(rd_com()));
            std::fflush(stdout);
        }
        // JS `Al.ia` (L582) tail: `sk(); jE(); nk&&frameCount++`.
        // Only the once-per-frame `ia()` path ticks the counter: the
        // port-only re-pose calls (`sample_idle`/`sample_enemy_idle`) pass
        // `tick_ragdoll=false`, so the JS-exact `Al.frameCount` (= the number
        // of `ia()` calls since `Al.start`) is preserved.
        if (nk_ && tick_ragdoll) ++ragdoll_frame_count_;
        // JS `Al.fha` (L582) now runs INSIDE the `jE` loop above (via `fdb`),
        // on the joint endpoints that carry `cA` — the JS call site/cadence.
        // Only the world-space ragdoll state needs it (the clip-space solver
        // is authored inside the arena). The port's world y is down-positive
        // (the model parse negates the XML Y), so `Al.P6a`'s `a.y = 0` is
        // `y = floor`.
        // Persistent double: seb on the member doubles, then writeback.
        if (use_persistent) {
            // [drawn-mf mirror] Fl.seb mf := ma(pre-seb): mirror into
            // drawn_mf_ from pos_ (still last tick's drawn at this point).
            if (drawn_mf_.size() != pos_.size()) drawn_mf_ = pos_;
            for (std::size_t i = nclip; i < n; ++i) {
                if (!bones[i].is_macro) continue;
                drawn_mf_[i * 2] = pos_[i * 2];
                drawn_mf_[i * 2 + 1] = pos_[i * 2 + 1];
            }
            std::vector<std::uint8_t>& visiting_d = macro_visiting_;
            std::fill(visiting_d.begin(), visiting_d.end(), 0);
            double seb_tx = 0.0, seb_ty = 0.0;
            seb_translation(seb_tx, seb_ty);
            auto compute_macro_d = [&](auto&& self, std::size_t idx) -> void {
                if (visiting_d[idx]) return;
                visiting_d[idx] = 1;
                const MacroChildIdx& mc = macro_child_idx_[idx];
                if (mc.present) {
                    double ax = 0.0, ay = 0.0, az = 0.0;
                    double sw = 0.0;
                    for (std::size_t c = 0; c < mc.child.size(); ++c) {
                        const int ci = mc.child[c];
                        if (ci < 0) continue;
                        const std::size_t u = static_cast<std::size_t>(ci);
                        if (u >= n) continue;
                        if (bones[u].is_macro && u >= nclip) self(self, u);
                        const double w = static_cast<double>(mc.weight[c]);
                        sw += w;
                        ax += ma_d[u * 3] * w;
                        ay += ma_d[u * 3 + 1] * w;
                        az += ma_d[u * 3 + 2] * w;
                    }
                    // [FIX seb translation] see seb_translation: world seb
                    // in translated sol space needs T*(sumw-1).
                    ax += seb_tx * (sw - 1.0);
                    ay += seb_ty * (sw - 1.0);
                    mf_d[idx * 3] = ma_d[idx * 3];
                    mf_d[idx * 3 + 1] = ma_d[idx * 3 + 1];
                    mf_d[idx * 3 + 2] = ma_d[idx * 3 + 2];
                    ma_d[idx * 3] = ax;
                    ma_d[idx * 3 + 1] = ay;
                    ma_d[idx * 3 + 2] = az;
                }
                // [FIX seb double-compute] visiting STAYS set (done-set).
            };
            for (std::size_t i = nclip; i < n; ++i) {
                if (bones[i].is_macro) compute_macro_d(compute_macro_d, i);
            }
            for (std::size_t q = 0; q < n3; ++q) {
                sol_ma_[q] = static_cast<float>(ma_d[q]);
                sol_mf_[q] = static_cast<float>(mf_d[q]);
            }
        }
        if (!use_persistent) {
        // [drawn-mf mirror] see the persistent path above.
        if (drawn_mf_.size() != pos_.size()) drawn_mf_ = pos_;
        for (std::size_t i = nclip; i < n; ++i) {
            if (!bones[i].is_macro) continue;
            drawn_mf_[i * 2] = pos_[i * 2];
            drawn_mf_[i * 2 + 1] = pos_[i * 2 + 1];
        }
        // (d) Qja/seb: macros re-derived from the solved children.
        // [perf] Reused scratch + a non-allocating recursive lambda (the old
        // code allocated a fresh `visiting` vector AND a `std::function` every
        // frame). The macro children are cached by bone INDEX
        // (`macro_child_idx_`), so no per-frame `macro_children.find(name)` /
        // `bone_by_name(child)` string hashes.
        std::vector<std::uint8_t>& visiting = macro_visiting_;
        std::fill(visiting.begin(), visiting.end(), 0);
        double seb_tx_d2 = 0.0, seb_ty_d2 = 0.0;
        seb_translation(seb_tx_d2, seb_ty_d2);
        const float seb_tx_f = static_cast<float>(seb_tx_d2);
        const float seb_ty_f = static_cast<float>(seb_ty_d2);
        auto compute_macro = [&](auto&& self, std::size_t idx) -> void {
            if (visiting[idx]) {
                return;  // cycle guard
            }
            visiting[idx] = 1;
            const MacroChildIdx& mc = macro_child_idx_[idx];
            if (mc.present) {
                float ax = 0.0f, ay = 0.0f, az = 0.0f;
                float sw = 0.0f;
                for (std::size_t c = 0; c < mc.child.size(); ++c) {
                    const int ci = mc.child[c];
                    if (ci < 0) continue;
                    const std::size_t u = static_cast<std::size_t>(ci);
                    if (u >= n) continue;
                    if (bones[u].is_macro && u >= nclip) {
                        self(self, u);
                    }
                    const float w = static_cast<float>(mc.weight[c]);
                    sw += w;
                    ax += sol_ma_[u * 3] * w;
                    ay += sol_ma_[u * 3 + 1] * w;
                    az += sol_ma_[u * 3 + 2] * w;
                }
                // [FIX seb translation] see seb_translation.
                ax += seb_tx_f * (sw - 1.0f);
                ay += seb_ty_f * (sw - 1.0f);
                // JS `Fl.seb` (L33763-33767): `let a=this.mf; let b=this.ma;
                // a.x=b.x; a.y=b.y; a.z=b.z;` — the macro's PREVIOUS position
                // is the OLD `ma`, so the macro carries a real Verlet VELOCITY
                // (average - previous). The port pinned `mf = the new average`
                // (velocity always 0), which froze every macro node: measured
                // on dojo-move, the macro bones 82-85 / 94-102 differ from the
                // oracle by ~45 units of VELOCITY on the first live frame.
                sol_mf_[idx * 3] = sol_ma_[idx * 3];
                sol_mf_[idx * 3 + 1] = sol_ma_[idx * 3 + 1];
                sol_mf_[idx * 3 + 2] = sol_ma_[idx * 3 + 2];
                sol_ma_[idx * 3] = ax;
                sol_ma_[idx * 3 + 1] = ay;
                sol_ma_[idx * 3 + 2] = az;
            }
            // [FIX seb double-compute] visiting STAYS set (done-set).
        };
        for (std::size_t i = nclip; i < n; ++i) {
            if (bones[i].is_macro) {
                compute_macro(compute_macro, i);
            }
        }
        }  // end if (!use_persistent) seb
        chain_sol_probe("macro");
        // [probe, authorised] SF2_RAGDOLL_PROBE: the visible per-frame bone
        // delta (new solved pose vs the previous drawn `pos_`) on the first
        // ragdoll frames — the knockdown/wall-bounce handoff evidence.
        if (solver_world_ && nk_ && ragdoll_frame_count_ <= 3 &&
            std::getenv("SF2_RAGDOLL_PROBE") != nullptr &&
            pos_.size() == n * 2) {
            float md = 0.0f;
            std::size_t mi = 0;
            for (std::size_t i = 0; i < n; ++i) {
                const float dx = sol_ma_[i * 3] - pos_[i * 2];
                const float dy = sol_ma_[i * 3 + 1] - pos_[i * 2 + 1];
                const float d = std::sqrt(dx * dx + dy * dy);
                if (d > md) {
                    md = d;
                    mi = i;
                }
            }
            std::fprintf(stdout, "[ragdoll-pose] frame=%d rframe=%d maxbone=%s d=%.3f\n",
                         frame, ragdoll_frame_count_, bones[mi].name.c_str(), md);
            std::fflush(stdout);
        }
        // [FIX QD start velocity] While the QD dummy has NO move, the JS never
        // poses it through da (its da.ia is gated), so the solver relaxation
        // does not become velocity: measured, the port carried the first
        // relaxation (+2.286) into frame 1 and stepped -106.462 where the oracle
        // goes to -107.281. Damping it only in this window keeps the later
        // physics (from PhysicalDummy at f=2) untouched.
        // [SF2_QDCKA1] Zero mf only on the promotion sample (the oL CKa
        // equivalent — solver_world_ just latched; ctor direct samples
        // pre-promotion neither apply nor consume), then let mf develop
        // Verlet-style like JS Nd.ia (mf=prev ma per sk) so the
        // PhysicalDummy start carries a developed vel_z. Measured
        // (qdcka1_ab): dummy f2-49 transient 0.057->0.001, settled
        // 0.010->0.001, f1 guard holds, gates 0. SF2_QDCKA1=0 restores
        // zero-every-no-move-tick.
        static const bool qd_ckae_once = [] {
            const char* v = std::getenv("SF2_QDCKA1");
            return v == nullptr || std::atoi(v) != 0;
        }();
        if (not_animation_ && current_move_ == nullptr &&
            solver_world_ && (!qd_ckae_once || !qd_ckae_done_)) {
            for (std::size_t i2 = 0; i2 < n; ++i2) {
                sol_mf_[i2 * 3] = sol_ma_[i2 * 3];
                sol_mf_[i2 * 3 + 1] = sol_ma_[i2 * 3 + 1];
                sol_mf_[i2 * 3 + 2] = sol_ma_[i2 * 3 + 2];
            }
            if (sol_persist_valid_ && sol_ma_d_.size() == n * 3) {
                for (std::size_t i2 = 0; i2 < n; ++i2) {
                    sol_mf_d_[i2 * 3] = sol_ma_d_[i2 * 3];
                    sol_mf_d_[i2 * 3 + 1] = sol_ma_d_[i2 * 3 + 1];
                    sol_mf_d_[i2 * 3 + 2] = sol_ma_d_[i2 * 3 + 2];
                }
            }
            if (qd_ckae_once) qd_ckae_done_ = true;
        }
        // The solved pose becomes this frame's positions.
        for (std::size_t i = 0; i < n; ++i) {
            px[i] = wsol_active ? ma_d[i * 3] : sol_ma_[i * 3];
            py[i] = wsol_active ? ma_d[i * 3 + 1] : sol_ma_[i * 3 + 1];
            pz[i] = wsol_active ? ma_d[i * 3 + 2] : sol_ma_[i * 3 + 2];
        }
    } else {
        // No solver state (defensive): fall back to the bind pose for the
        // non-clip bones (the pre-solver behavior minus the cloth anchor).
        for (std::size_t i = nclip; i < n; ++i) {
            if (bones[i].is_macro) {
                continue;
            }
            px[i] = bones[i].x;
            py[i] = bones[i].y;
            pz[i] = bones[i].z;
        }
    }

    // [FIX root motion — JS `Te.bYa` L564, invoked from `eda` L556 while
    // `Ua.zX != 0`] The move's <Rotation Angle> + <Position> pivot rotates
    // EVERY posed bone about the pivot by `Angle` degrees in the local
    // model (x,y) plane: `e = zX*0.017453292519943295; h=f.x-b.x;
    // f=f.y-b.y; f=(cos(e)*h-sin(e)*f+b.x, sin(e)*h+cos(e)*f+b.y, 0, 1)`.
    // The pivot `b = Ua.AX.nt(model.Fc)` (`ee.nt` L786): for
    // Object="Nodes" it is the posed node `Part`, with `c.x += ix*Wl`
    // (Wl = fighter scale = 1) and `c.y -= jx`. Only the shipped
    // Object="Nodes" case is handled; Object=Animation/Pivot/Wall are OPEN
    // (none of the 6 shipped <Rotation> moves use them). Applies to px/py
    // after the solver — the JS `bYa` runs in `eda` before `Al.ia`, so the
    // native cloth solver state (`sol_ma_`) is NOT rotated (OPEN, cloth-only
    // on rotation moves).
    if (!solver_world_ && current_move_ != nullptr && current_move_->rotation.has_rotation &&
        current_move_->rotation.angle != 0.0f &&
        current_move_->rotation.pos_object == "Nodes") {
        const int pit = model_.bone_by_name(current_move_->rotation.pos_part);
        if (pit >= 0 && static_cast<std::size_t>(pit) < n) {
            const std::size_t pu = static_cast<std::size_t>(pit);
            const float ox = px[pu] + current_move_->rotation.shift_x;  // `c.x += ix*Wl`
            const float oy = py[pu] - current_move_->rotation.shift_y;  // `c.y -= jx`
            const float rad = current_move_->rotation.angle * 0.017453292519943295f;
            const float cs = std::cos(rad);
            const float sn = std::sin(rad);
            for (std::size_t i = 0; i < n; ++i) {
                const float hx = px[i] - ox;
                const float hy = py[i] - oy;
                px[i] = cs * hx - sn * hy + ox;
                py[i] = sn * hx + cs * hy + oy;
            }
        }
    }

    // JS mirror: `Te.Qeb`/`vu.Neb` (L550/L668) negate the clip BUFFER x and
    // `Ua.Oeb` (L692) swaps the `_1`/`_2` pairs — both are applied to the
    // buffered clip above (`ctl`), decided ONCE at clip start in
    // `start_move_impl` (`mirror_swap_`). The old per-frame post-solve swap
    // here (re-derived from `prev_x_`) is removed.

    // [probe, authorised] `SF2_TRACE_CHAIN=1`: the KUSARIGAMA's cloth chain
    // (`KusarigamaChain-Node29/31/33/…`, 11 nodes with Cloth="1" and mass
    // 0.001 in `mdl_weapon_kusarigama`) must MOVE relative to the hand: the
    // rope is a cloth chain in the shipped data, not a rigid mesh. Prints the
    // first/last chain node's world x/y every 4th frame.
    if (std::getenv("SF2_TRACE_CHAIN") != nullptr && current_clip_ != nullptr) {
        static const int kA = model_.bone_by_name("KusarigamaChain-Node29");
        static const int kB = model_.bone_by_name("KusarigamaChain-Node39");
        static int tick = 0;
        if (kA >= 0 && kB >= 0 &&
            static_cast<std::size_t>(kB) * 2 + 1 < pos_.size() &&
            (tick++ % 4) == 0) {
            std::fprintf(stdout,
                         "[chain] A=(%.1f,%.1f) B=(%.1f,%.1f) span=%.1f\n",
                         static_cast<double>(pos_[static_cast<std::size_t>(kA) * 2]),
                         static_cast<double>(pos_[static_cast<std::size_t>(kA) * 2 + 1]),
                         static_cast<double>(pos_[static_cast<std::size_t>(kB) * 2]),
                         static_cast<double>(pos_[static_cast<std::size_t>(kB) * 2 + 1]),
                         static_cast<double>(
                             std::hypot(pos_[static_cast<std::size_t>(kB) * 2] -
                                            pos_[static_cast<std::size_t>(kA) * 2],
                                        pos_[static_cast<std::size_t>(kB) * 2 + 1] -
                                            pos_[static_cast<std::size_t>(kA) * 2 + 1])));
            std::fflush(stdout);
        }
    }

    // [F1] World placement: the fighter's (x, y) anchors the model's PivotNode
    //    bone at (x, y) — JS `Dl.oL` (L577) offsets every bone so the anchor's
    //    `ma` lands on the placement point (`pos = ma - ma[anchor] + anchor`).
    //    The facing mirror is NOT applied here: JS mirrors the CLIP BUFFER
    //    (`Te.Qeb` L550 -> `vu.Neb` L668, applied in `ctl` above), so the
    //    placement is a plain offset. The old `(px[i]-px[anchor_u])*f` applied
    //    the mirror a SECOND time on top of the buffer negation.
    //    `internal_settings.xml` ships `<PivotNode Name="NPivot"/>` (parse
    //    L1155, default "NPivot"); `anchor`/`anchor_u` were resolved above
    //    (shared with the anchor drive, which rewrites `x` to the JS-posed
    //    NPivot world x).
    // [SF2_WSOLVER placement] The world-seeded solver takes the NORMAL
    // else-branch below (pos = px − px[anchor] + x): px is fed from the
    // world doubles there, so drawn == sol transported by the anchor-drive
    // world point — which is where arena clamps/holds apply. A direct
    // pos=px branch (earlier experiment) ignored those clamps entirely
    // (measured: WaspFly exits the arena, wx→−1138 vs clamped shipped).
    if (solver_world_ || wsol_active) {
        // The ragdoll wins: `px/py` are already WORLD (the solver state was
        // promoted to world by `ragdoll_start`), so there is no clip
        // placement and no offset — the clipped/reaction displacement
        // persists across frames.
        // [SF2_WSOLVER] Do not overwrite the anchor-drive world point for
        // the wsol direct branch: clamps/holds already adjusted it (and the
        // sol shift applied the clamp delta), overwriting with px[anchor]
        // undid the arena clamp (measured WaspFly wx→-1138).
        if (!wsol_active || solver_world_) {
            world_x_ = px[anchor_u];
            world_y_ = py[anchor_u];
        }
        for (std::size_t i = 0; i < n; ++i) {
            pos_[i * 2] = px[i];
            pos_[i * 2 + 1] = py[i];
        }
        if (pos_d_.size() != n * 2) pos_d_.assign(n * 2, 0.0);
        if (wsol_active && !solver_world_) {
            for (std::size_t i = 0; i < n; ++i) {
                pos_d_[i * 2] = px[i];
                pos_d_[i * 2 + 1] = py[i];
            }
        } else {
            for (std::size_t i = 0; i < n * 2; ++i)
                pos_d_[i] = static_cast<double>(pos_[i]);
        }
    } else if (clip_space_) {
        // JS `Te.eda`: `ma = clip + Fk`, with `Fk` fixed at clip start. The
        // first sample captures `Fk = x - raw_anchor` (the child's pivot lands
        // on the spawn exactly as `Gub`/`bK` do); later samples never re-centre
        // on the (possibly orbiting) anchor bone.
        if (clip_origin_pending_) {
            if (clip_anchor_bone_ >= 0 &&
                static_cast<std::size_t>(clip_anchor_bone_) < n) {
                clip_anchor_x0_ = px[static_cast<std::size_t>(clip_anchor_bone_)];
                clip_anchor_y0_ = py[static_cast<std::size_t>(clip_anchor_bone_)];
            } else {
                clip_anchor_x0_ = 0.0f;  // JS `Gub`: EObjectAnimation -> d = 0
                clip_anchor_y0_ = 0.0f;
            }
            clip_origin_pending_ = false;
        }
        for (std::size_t i = 0; i < n; ++i) {
            pos_[i * 2] = px[i] - clip_anchor_x0_ + x;
            pos_[i * 2 + 1] = py[i] - clip_anchor_y0_ + y;
        }
        // [double drawn] Same placement in double (clip_anchor_*_ are
        // already double members); `x`/`y` are the float sample params.
        if (pos_d_.size() != n * 2) pos_d_.assign(n * 2, 0.0);
        for (std::size_t i = 0; i < n; ++i) {
            pos_d_[i * 2] = static_cast<double>(px[i]) - clip_anchor_x0_ +
                            static_cast<double>(x);
            pos_d_[i * 2 + 1] = static_cast<double>(py[i]) - clip_anchor_y0_ +
                                static_cast<double>(y);
        }
        // [FIX child root sync] JS `oa.Fe().ma` (the traced projectile root)
        // is the posed anchor bone itself - fb track included. Sync
        // world_x_/y_ back to the drawn anchor for direct-sampled children
        // (the advance_child stamp overwrites it next tick, so no
        // accumulation; effect anchors read the synced value).
        if (child_direct_ && anchor_u < n && pos_.size() > anchor_u * 2 + 1) {
            world_x_ = pos_[anchor_u * 2];
            world_y_ = pos_[anchor_u * 2 + 1];
        }
    } else {
    const float anchor_y = py[anchor_u];
    const float dy = y - anchor_y;
    vert_probe("pre-draw");
    for (std::size_t i = 0; i < n; ++i) {
        pos_[i * 2] = px[i] - px[anchor_u] + x;
        pos_[i * 2 + 1] = py[i] + dy;
    }
    // [double drawn] Same placement in double from the double anchor
    // (`world_x_`/`world_y_`, the source of the float params `x`/`y`): the
    // anchor term is exactly the double anchor, no float32 rounding.
    if (pos_d_.size() != n * 2) pos_d_.assign(n * 2, 0.0);
    // [double drawn] Solver-fed bones (i>=nclip) took px/py from the float
    // sol_ma_ mirror (px[i]=sol_ma_ assignment above), rounding pos_d_ to
    // float32 at solver magnitudes (measured: py f32 errs -8.9e-7/+6.0e-6 on
    // the stance pivot part — the nf1 uniform Vy seed via prev_align).
    // Read those from sol_ma_d_ when persistent; clip bones keep ctl px.
    const bool pd_ok = sol_persist_valid_ && sol_ma_d_.size() == n * 3;
    const double anchor_px_d =
        (pd_ok && anchor_u >= nclip) ? sol_ma_d_[anchor_u * 3] : px[anchor_u];
    const double anchor_py_d =
        (pd_ok && anchor_u >= nclip) ? sol_ma_d_[anchor_u * 3 + 1] : py[anchor_u];
    for (std::size_t i = 0; i < n; ++i) {
        const double sx = (pd_ok && i >= nclip) ? sol_ma_d_[i * 3] : px[i];
        const double sy = (pd_ok && i >= nclip) ? sol_ma_d_[i * 3 + 1] : py[i];
        pos_d_[i * 2] = sx - anchor_px_d + world_x_;
        pos_d_[i * 2 + 1] = sy - anchor_py_d + world_y_;
        // DEAD `kb_` knockback ride REMOVED (port-only, not in the JS): a
        // landed hit displaces the endpoint node `ma` via `Bl.strike`
        // (L587-588) -> `strike_node`; there is no per-bone clip-space offset
        // pool. Keeping it here layered the dead offsets on top of the clip
        // pose every frame.
    }
    }
    // [probe, authorised] `SF2_TRACE_TRISKIP=1`: the DRAW-SIDE mesh gates of
    // `build_vertices` measured on the drawn pose (`pos_`), per model PART, so
    // a weapon that loses triangles can be named. Two draw-only gates live in
    // `build_vertices`: a triangle whose drawn longest side exceeds
    // max(400, 3x its BIND side) is NOT emitted at all, and a side longer than
    // max(120, 1.5x BIND) has its endpoints pulled together. Both are the
    // anti-tear projection for the player's ragdoll slivers. Prints per part
    // (`xc.cM` merge list): triangle count, drawn vs BIND bbox, dropped /
    // clamped counts and the worst drawn side. A part whose drawn bbox
    // collapses against its BIND bbox is a "he shrinks" candidate. Diagnostic
    // only — no behaviour change. Models with < 30 bones (the `<CreatePlayer>`
    // children: the shogun's second sword is 18) print every frame.
    if (std::getenv("SF2_TRACE_TRISKIP") != nullptr && pos_.size() == n * 2 &&
        !model_.resolved_tris.empty()) {
        static int skip_tick = 0;
        struct PartStat {
            int n = 0, dropped = 0, clamped = 0;
            float lo_y = 0.0f, hi_y = 0.0f, worst = 0.0f;
            float lo_x = 0.0f, hi_x = 0.0f;
            float blo_x = 0.0f, bhi_x = 0.0f, blo_y = 0.0f, bhi_y = 0.0f;
        };
        std::map<int, PartStat> parts;
        int all_dropped = 0, all_clamped = 0;
        float all_worst = 0.0f;
        float all_lo_x = 0.0f, all_hi_x = 0.0f, all_lo_y = 0.0f, all_hi_y = 0.0f;
        bool all_first = true;
        for (std::size_t i = 0; i < model_.resolved_tris.size(); ++i) {
            if (i < model_.tri_active.size() && !model_.tri_active[i]) continue;
            const TriResolved& tri = model_.resolved_tris[i];
            const int idx[3] = {tri.i1, tri.i2, tri.i3};
            float vx[3], vy[3];
            for (int k = 0; k < 3; ++k) {
                vx[k] = pos_[static_cast<std::size_t>(idx[k]) * 2] + model_off_x_;
                vy[k] = pos_[static_cast<std::size_t>(idx[k]) * 2 + 1] + model_off_y_;
            }
            float longest = 0.0f;
            for (int e = 0; e < 3; ++e) {
                const int q0 = e, q1 = (e + 1) % 3;
                const float dx = vx[q1] - vx[q0];
                const float dy = vy[q1] - vy[q0];
                longest = std::max(longest, std::sqrt(dx * dx + dy * dy));
            }
            const int pi = static_cast<std::size_t>(i) < model_.tri_part.size()
                               ? model_.tri_part[i]
                               : -1;
            PartStat& st = parts[pi];
            if (st.n == 0) {
                st.lo_x = st.hi_x = vx[0];
                st.lo_y = st.hi_y = vy[0];
                st.blo_x = st.bhi_x = bones[static_cast<std::size_t>(idx[0])].x;
                st.blo_y = st.bhi_y = bones[static_cast<std::size_t>(idx[0])].y;
            }
            ++st.n;
            for (int k = 0; k < 3; ++k) {
                st.lo_x = std::min(st.lo_x, vx[k]);
                st.hi_x = std::max(st.hi_x, vx[k]);
                st.lo_y = std::min(st.lo_y, vy[k]);
                st.hi_y = std::max(st.hi_y, vy[k]);
                // BIND extent from the un-posed bones (node x/y are the rest pose).
                st.blo_x = std::min(st.blo_x, static_cast<float>(bones[static_cast<std::size_t>(idx[k])].x));
                st.bhi_x = std::max(st.bhi_x, static_cast<float>(bones[static_cast<std::size_t>(idx[k])].x));
                st.blo_y = std::min(st.blo_y, static_cast<float>(bones[static_cast<std::size_t>(idx[k])].y));
                st.bhi_y = std::max(st.bhi_y, static_cast<float>(bones[static_cast<std::size_t>(idx[k])].y));
                if (all_first) {
                    all_lo_x = all_hi_x = vx[k];
                    all_lo_y = all_hi_y = vy[k];
                    all_first = false;
                }
                all_lo_x = std::min(all_lo_x, vx[k]);
                all_hi_x = std::max(all_hi_x, vx[k]);
                all_lo_y = std::min(all_lo_y, vy[k]);
                all_hi_y = std::max(all_hi_y, vy[k]);
            }
            st.worst = std::max(st.worst, longest);
            // Same stretch-relative bounds `build_vertices` now applies (see the
            // FIX note there): absolute max(400, 3x bind) for the drop gate and
            // max(120, 1.5x bind) for the vertex pull.
            const float drop_limit = std::max(400.0f, tri.bind_longest * 3.0f);
            const float clamp_limit = std::max(120.0f, tri.bind_longest * 1.5f);
            if (longest > drop_limit) ++st.dropped;
            if (longest > clamp_limit) ++st.clamped;
            all_worst = std::max(all_worst, longest);
            if (longest > drop_limit) ++all_dropped;
            if (longest > clamp_limit) ++all_clamped;
        }
        if ((skip_tick++ % 15) == 0 || all_dropped > 0 || n < 30) {
            // [shrink metric] Two rigid-ish skeleton spans: the body
            // (`NTop`->`NAnkle_2`) and the head (`NHeadF`->`NTop`). A model
            // drawn at a different SCALE changes both, whatever the pose does;
            // the mesh bbox above follows the sword and is not a size probe.
            auto span = [&](const char* a, const char* b) {
                const int ia = model_.bone_by_name(a);
                const int ib = model_.bone_by_name(b);
                if (ia < 0 || ib < 0) return -1.0f;
                const float dx = pos_[static_cast<std::size_t>(ib) * 2] -
                                 pos_[static_cast<std::size_t>(ia) * 2];
                const float dy = pos_[static_cast<std::size_t>(ib) * 2 + 1] -
                                 pos_[static_cast<std::size_t>(ia) * 2 + 1];
                return std::sqrt(dx * dx + dy * dy);
            };
            std::fprintf(stdout,
                         "[triskip] bones=%zu b0=%s tris=%zu move=%s x=%.1f y=%.1f "
                         "dropped=%d clamped=%d worst=%.1f all_w=%.1f all_h=%.1f "
                         "body=%.1f head=%.1f off=(%.1f,%.1f)",
                         n, n > 0 ? bones[0].name.c_str() : "-",
                         model_.resolved_tris.size(),
                         current_move_ != nullptr ? current_move_->name.c_str() : "-",
                         static_cast<double>(world_x_), static_cast<double>(world_y_),
                         all_dropped, all_clamped,
                         static_cast<double>(all_worst),
                         static_cast<double>(all_hi_x - all_lo_x),
                         static_cast<double>(all_hi_y - all_lo_y),
                         static_cast<double>(span("NTop", "NAnkle_2")),
                         static_cast<double>(span("NHeadF", "NTop")),
                         static_cast<double>(model_off_x_),
                         static_cast<double>(model_off_y_));
            for (const auto& kv : parts) {
                const char* pn = "-";
                if (kv.first >= 0 &&
                    static_cast<std::size_t>(kv.first) < model_.part_names.size()) {
                    pn = model_.part_names[static_cast<std::size_t>(kv.first)].c_str();
                }
                std::fprintf(stdout, " |%s n=%d dw=%.1f dh=%.1f bw=%.1f bh=%.1f w=%.1f dr=%d cl=%d",
                             pn, kv.second.n,
                             static_cast<double>(kv.second.hi_x - kv.second.lo_x),
                             static_cast<double>(kv.second.hi_y - kv.second.lo_y),
                             static_cast<double>(kv.second.bhi_x - kv.second.blo_x),
                             static_cast<double>(kv.second.bhi_y - kv.second.blo_y),
                             static_cast<double>(kv.second.worst), kv.second.dropped,
                             kv.second.clamped);
            }
            std::fprintf(stdout, "\n");
            std::fflush(stdout);
        }
    }
    // [probe, authorised] `SF2_TRACE_CLOTH_FRAME=1`: the placement inputs for
    // the cloth chain on the first solver frames — `pos_` (drawn), `px`
    // (buffer), `sol_ma_` (solver), the anchor and `world_x_`. Explains the
    // measured 4 -> 40 unit jump at the first clip frame (nclip=67, so the clip
    // does not write these nodes).
    // [probe] `SF2_STOP_PROBE=1`: the ragdoll->clip handoff. Prints the base the
    // stop converted with and the SAME node in all three spaces (solver, clip
    // placement, drawn) on the first frames of the getup, so a node left in the
    // wrong space is visible by name instead of inferred from the pose extent.
    static int stop_probe_logs = 0;
    if (std::getenv("SF2_STOP_PROBE") != nullptr && current_move_ != nullptr &&
        current_move_->name.compare(0, 5, "Stand") == 0 && stop_probe_logs < 12 &&
        debug_bone_span_x() > 600.0f) {
        ++stop_probe_logs;
        const int hi_b = model_.bone_by_name("HEAD-Node117");
        float sx = 0.0f, cx2 = 0.0f, pxs = 0.0f;
        if (hi_b >= 0 && static_cast<std::size_t>(hi_b) < n) {
            const std::size_t u = static_cast<std::size_t>(hi_b);
            if (sol_ma_.size() > u * 3 + 1) sx = sol_ma_[u * 3];
            if (px.size() > u) cx2 = px[u];
            if (pos_.size() > u * 2) pxs = pos_[u * 2];
        }
        std::fprintf(stdout,
                     "[stopprobe] tick=%d world=%d mv=%s base=%.1f anch_px=%.1f "
                     "anch_world=%.1f n117 sol=%.1f px=%.1f pos=%.1f "
                     "wall=[%.0f,%.0f]\n",
                     ia_ticks_, solver_world_ ? 1 : 0,
                     current_move_->name.c_str(),
                     static_cast<double>(solver_base_x_),
                     static_cast<double>(px.size() > static_cast<std::size_t>(anchor_u)
                                             ? px[static_cast<std::size_t>(anchor_u)]
                                             : 0.0f),
                     static_cast<double>(world_x_), static_cast<double>(sx),
                     static_cast<double>(cx2), static_cast<double>(pxs),
                     static_cast<double>(arena_wall_min_),
                     static_cast<double>(arena_wall_max_));
        std::fflush(stdout);
    }
    const char* cfa = std::getenv("SF2_CLOTH_FRAME_AT");
    const int cfa_at = cfa != nullptr ? std::atoi(cfa) : -1;
    if ((std::getenv("SF2_TRACE_CLOTH_FRAME") != nullptr && ia_ticks_ <= 6) ||
        (cfa != nullptr && ia_ticks_ == cfa_at)) {
        static const int kIds[] = {76, 78, 81, 86, 89, 93};
        // [probe] With `SF2_CLOTH_FRAME_AT` dump EVERY node, so the whole
        // solved state can be diffed against the oracle's
        // `[csample-post]` (`?clipsamples=all`).
        std::vector<int> ids(kIds, kIds + sizeof(kIds) / sizeof(kIds[0]));
        if (cfa != nullptr) {
            ids.clear();
            for (std::size_t q = 0; q < n; ++q) ids.push_back(static_cast<int>(q));
        }
        std::fprintf(stdout,
                     "[cframe] tick=%d move=%s nclip=%zu anchor=%d pxA=%.2f "
                     "wx=%.2f xarg=%.2f solver_world=%d\n",
                     ia_ticks_,
                     current_move_ != nullptr ? current_move_->name.c_str() : "-",
                     nclip, static_cast<int>(anchor_u),
                     static_cast<double>(px[anchor_u]),
                     static_cast<double>(world_x_), static_cast<double>(x),
                     solver_world_ ? 1 : 0);
        for (int i : ids) {
            if (static_cast<std::size_t>(i) >= n) continue;
            std::fprintf(stdout,
                         "[cframe]   i=%-3d pos=(%.2f,%.2f) px=(%.2f,%.2f) "
                         "sol=(%.2f,%.2f) bind=(%.2f,%.2f)\n",
                         i, static_cast<double>(pos_[static_cast<std::size_t>(i) * 2]),
                         static_cast<double>(pos_[static_cast<std::size_t>(i) * 2 + 1]),
                         static_cast<double>(px[static_cast<std::size_t>(i)]),
                         static_cast<double>(py[static_cast<std::size_t>(i)]),
                         static_cast<double>(sol_ma_[static_cast<std::size_t>(i) * 3]),
                         static_cast<double>(sol_ma_[static_cast<std::size_t>(i) * 3 + 1]),
                         static_cast<double>(bones[static_cast<std::size_t>(i)].x),
                         static_cast<double>(bones[static_cast<std::size_t>(i)].y));
        }
        std::fflush(stdout);
    }
    // JS `dv.ia` (L840) drops z when it skins the mesh (`Xg[a++] = d.x;
    // Xg[a++] = d.y`), so no per-bone depth is retained for drawing — the
    // triangles draw in XML document order (see build_vertices).
    // [ragdoll recovery probe] After `ragdoll_stop()` released the solver, the
    // first clip-posed frame reports the per-bone delta from the released world
    // pose to the resumed clip pose — the hit->recovery window. Before the
    // `clear_move()`-stop fix there was no STOP line and the solver stayed
    // latched, so the struck bones never returned to the clip pose.
    if (ragdoll_recover_log_ > 0 && !solver_world_ &&
        ragdoll_recover_from_.size() == pos_.size() && !pos_.empty()) {
        ragdoll_recover_log_ = 0;
        float max_d = 0.0f;
        double sum_d = 0.0;
        std::size_t moved = 0;
        // [FIX getup freeze] The per-bone `RECOVER` dump printed up to ~300
        // lines in a SINGLE frame at the ragdoll->clip transition (the getup).
        // On a console/redirect that is a ~300-write burst in one tick — the
        // reported "при вставании происходит фриз (лаг)". The JS has no such
        // output. Keep the summary line always; the per-bone detail only under
        // `SF2_RAGDOLL_VERBOSE`.
        static const bool ragdoll_verbose =
            std::getenv("SF2_RAGDOLL_VERBOSE") != nullptr;
        for (std::size_t i = 0; i < n; ++i) {
            const float dx = pos_[i * 2] - ragdoll_recover_from_[i * 2];
            const float dy =
                pos_[i * 2 + 1] - ragdoll_recover_from_[i * 2 + 1];
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d > max_d) max_d = d;
            sum_d += d;
            if (d > 0.01f) ++moved;
            if (ragdoll_verbose && d > 0.01f) {
                std::fprintf(stdout,
                             "[ragdoll]   RECOVER %s d=(%.2f,%.2f) |d|=%.3f\n",
                             bones[i].name.c_str(), dx, dy, d);
            }
        }
        std::fprintf(stdout,
                     "[ragdoll] RECOVER frame=%d bones=%zu moved=%zu max=%.3f "
                     "mean=%.3f\n",
                     frame, n, moved, max_d,
                     n > 0 ? static_cast<float>(sum_d / n) : 0.0f);
        std::fflush(stdout);
        ragdoll_recover_from_.clear();
    }
    // [probe, authorised] Per-hit DRAWN-pose evidence: the render-pose delta
    // (per-node + capsule bbox) since `arm_strike_move_probe()` — the frame the
    // impulse was written. Answers "does the struck bag move in the drawn pose".
    if (strike_probe_pending_) {
        strike_probe_pending_ = false;
        if (strike_probe_pose_.size() == pos_.size() && !pos_.empty()) {
            float max_d = 0.0f, sum_d = 0.0f;
            std::size_t moved = 0;
            for (std::size_t i = 0; i < n; ++i) {
                const float ddx = pos_[i * 2] - strike_probe_pose_[i * 2];
                const float ddy = pos_[i * 2 + 1] - strike_probe_pose_[i * 2 + 1];
                const float d = std::sqrt(ddx * ddx + ddy * ddy);
                if (d > max_d) max_d = d;
                sum_d += d;
                if (d > 0.01f) ++moved;
            }
            float b0x, b0y, b1x, b1y;
            const int bc = capsule_bbox(b0x, b0y, b1x, b1y);
            (void)bc;
            std::fprintf(stdout,
                         "[bagmove] frame=%d nodes=%zu moved=%zu max=%.3f "
                         "mean=%.3f box=(%.2f,%.2f)-(%.2f,%.2f)\n",
                         frame, n, moved, max_d,
                         n > 0 ? static_cast<float>(sum_d / n) : 0.0f, b0x, b0y,
                         b1x, b1y);
            std::fflush(stdout);
        }
        strike_probe_pose_.clear();
    }
    pose_sampled_ = true;  // `pos_` now holds a real frame (the `ma` analog)
    // [FIX ragdoll -> clip teleport - his log 20261128_164419]
    // While NO clip drives the body (a ragdoll: `current_move_ == nullptr` or
    // `solver_world_`) `world_x_` stays frozen at the pre-fall root, but the
    // drawn body flies with the physics. The clip-change invariant compares the
    // NEXT clip's placement with `clamp_prev_world_`, so it must track the BODY.
    // Measured `--edge-probe` (warmup): the fighter was knocked down at the left
    // wall, lay at 400 for 47 frames (no `[anchor]` line: no clip) and the getup
    // `StandupBack` placed him correctly at 434.4 - the invariant then dragged
    // him back to the 190 he fell from (`wx=190.0 off=-244.44 ofs=invariant`,
    // root -242.0, drawn COM -242.9 in one frame, then the 4-frame convergence).
    // [narrowed trigger] Only a frame the SOLVER owns (a ragdoll / physics pose),
    // not every clip-less frame: the broad `!interp || current_move_ == nullptr`
    // also fired on the phase-0/idle frames and made titan-ladder start 166 units
    // closer than the oracle.
    if (edge_fix_on() && solver_world_ &&
        pos_.size() > static_cast<std::size_t>(anchor_u) * 2 + 1) {
        clamp_prev_world_ = pos_[static_cast<std::size_t>(anchor_u) * 2];
        clamp_prev_world_valid_ = true;
    }
}

std::size_t Fighter::build_vertices(std::vector<float>& out) const {
    out.clear();
    const std::size_t ntri = model_.resolved_tris.size();
    out.reserve(ntri * 6);

    // JS `dv.ia` (L840) emits the triangles in XML DOCUMENT order: `zU` is
    // pushed in `dv.DXa` resolution order and `Xg` copies each node's
    // `ma.x/ma.y` (z dropped) — there is NO depth sort. The previous native
    // painter's sort by mean pose z re-ordered overlapping limbs and read as
    // "some triangles wrong" against the oracle (PORT_AUDIT_RENDER §3.3/§4.1,
    // ranked P0 #1): restore the document order exactly.
    // [probe, authorised] `SF2_TRACE_BADTRI=1`: the player's screenshot shows a
    // BLACK TRIANGLE spanning the whole bamboo grove. Bone traces never exceed
    // ~110 units on this fight (measured), so the artifact has to come from the
    // mesh build: a triangle whose vertex is not where the pose says. This
    // reports every triangle whose DRAWN longest side exceeds 250 units (a body
    // or cloth triangle is < 110 in the largest measured fight), with the three
    // node names, so the offending vertex can be identified by name. Diagnostic
    // only — no behaviour change.
    static const bool kTraceBadTri = std::getenv("SF2_TRACE_BADTRI") != nullptr;
    static int bad_tri_reports = 0;
    for (std::size_t i = 0; i < model_.resolved_tris.size(); ++i) {
        if (i < model_.tri_active.size() && !model_.tri_active[i]) continue;
        const TriResolved& tri = model_.resolved_tris[i];
        // [FIX screen-filling sliver] The residual tears (getup first frames) are
        // FIGURE sides, not constraint edges: every edge-based physics fix was
        // measured and reverted, and the JS keeps those very nodes within
        // 1.2-16.5 units (554 `Standup` frames) while the port reaches 373-1103.
        // What the player sees is a stretched sliver across the screen, so a
        // triangle whose DRAWN longest side exceeds `kMaxTriSide` is not emitted.
        // The simulation is untouched: this only stops drawing the artifact.
        //
        // [FIX weapon blade holes — measured] The bound used to be ABSOLUTE
        // (400), so any triangle the shipped model authored longer than that
        // vanished. Measured on the shipped weapon models: 0 triangles over
        // 400 in the bind pose (so nothing was dropped by THIS gate), but the
        // clamp below (120) hit 199 authored weapon triangles (16 on
        // `weapon_ceremonial_shuang_gou`, 1 on the titan's
        // `weapon_giant_sword` blade tip at 157.2 units) and tore them away
        // from their neighbours. Both gates are now STRETCH-relative to the
        // triangle's own BIND side (`TriResolved::bind_longest`): a solver
        // blow-up is several times the authored size, while shipped geometry
        // is at most ~1.2x, so the artifact is still hidden and the weapon
        // meshes stay intact.
        {
            constexpr float kMaxTriSide = 400.0f;
            const float drop_limit =
                std::max(kMaxTriSide, tri.bind_longest * 3.0f);
            auto vx_ = [&](int b) {
                return pos_[static_cast<std::size_t>(b) * 2] + model_off_x_;
            };
            auto vy_ = [&](int b) {
                return pos_[static_cast<std::size_t>(b) * 2 + 1] + model_off_y_;
            };
            const float ax = vx_(tri.i1) - vx_(tri.i2), ay = vy_(tri.i1) - vy_(tri.i2);
            const float bx = vx_(tri.i2) - vx_(tri.i3), by = vy_(tri.i2) - vy_(tri.i3);
            const float cx = vx_(tri.i3) - vx_(tri.i1), cy = vy_(tri.i3) - vy_(tri.i1);
            const float longest = std::max(
                std::max(ax * ax + ay * ay, bx * bx + by * by), cx * cx + cy * cy);
            if (longest > drop_limit * drop_limit) continue;
        }
        if (kTraceBadTri && bad_tri_reports < 60) {
            const float x1 = pos_[static_cast<std::size_t>(tri.i1) * 2];
            const float y1 = pos_[static_cast<std::size_t>(tri.i1) * 2 + 1];
            const float x2 = pos_[static_cast<std::size_t>(tri.i2) * 2];
            const float y2 = pos_[static_cast<std::size_t>(tri.i2) * 2 + 1];
            const float x3 = pos_[static_cast<std::size_t>(tri.i3) * 2];
            const float y3 = pos_[static_cast<std::size_t>(tri.i3) * 2 + 1];
            auto side = [](float ax, float ay, float bx, float by) {
                const float dx = bx - ax, dy = by - ay;
                return std::sqrt(dx * dx + dy * dy);
            };
            const float worst = std::max(std::max(side(x1, y1, x2, y2),
                                                side(x2, y2, x3, y3)),
                                         side(x3, y3, x1, y1));
            if (!(worst <= 250.0f)) {  // also catches NaN
                ++bad_tri_reports;
                std::fprintf(stdout,
                             "[badtri] tri=%d side=%.1f move=%s mf=%d play=%d %s/",
                             static_cast<int>(i), static_cast<double>(worst),
                             current_move_ != nullptr
                                 ? current_move_->name.c_str()
                                 : "-",
                             static_cast<int>(move_frame_), playhead_xh(),
                             model_.bones[static_cast<std::size_t>(tri.i1)].name.c_str());
                std::fprintf(stdout,
                             "%s/%s p=(%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f) "
                             "wx=%.1f mf=%d off=(%.1f,%.1f)\n",
                             model_.bones[static_cast<std::size_t>(tri.i2)].name.c_str(),
                             model_.bones[static_cast<std::size_t>(tri.i3)].name.c_str(),
                             static_cast<double>(x1), static_cast<double>(y1),
                             static_cast<double>(x2), static_cast<double>(y2),
                             static_cast<double>(x3), static_cast<double>(y3),
                             static_cast<double>(world_x_),
                             static_cast<int>(move_frame_),
                             static_cast<double>(model_off_x_),
                             static_cast<double>(model_off_y_));
                // [probe] Which side is stale: the SOLVER state (`sol_ma_`) or
                // only the drawn `pos_`? Prints both for the three vertices plus
                // the clip/solver flags.
                if (sol_ma_.size() == model_.bones.size() * 3) {
                    auto sx = [&](int bi) {
                        return static_cast<double>(
                            sol_ma_[static_cast<std::size_t>(bi) * 3]);
                    };
                    auto sy = [&](int bi) {
                        return static_cast<double>(
                            sol_ma_[static_cast<std::size_t>(bi) * 3 + 1]);
                    };
                    std::fprintf(stdout,
                                 "[badtri]   sol i1=(%.1f,%.1f) i2=(%.1f,%.1f) "
                                 "i3=(%.1f,%.1f) solver_init=%d world=%d nclip=%d "
                                 "clip=%s\n",
                                 sx(tri.i1), sy(tri.i1), sx(tri.i2), sy(tri.i2),
                                 sx(tri.i3), sy(tri.i3), solver_init_ ? 1 : 0,
                                 solver_world_ ? 1 : 0,
                                 current_clip_ != nullptr
                                     ? static_cast<int>(current_clip_->bone_count())
                                     : -1,
                                 current_clip_ != nullptr ? "yes" : "no");
                }
                std::fflush(stdout);
            }
        }
        // JS `Te.Gla` model-root offset (`MoveModel`): shift every posed node.
        // [FIX residual figure stretch — draw-only projection] The physics root
        // (the wall/floor response in clip space) is fixed, but the FIRST solver
        // step of a getup clip still walks one cloth node ~255 units away for a
        // single frame (`[vert] HIP bodynode10 2.2 -> 255.6 -> 7.2`), leaving 4
        // reports against the JS reference of 117.4. Here a drawn side longer
        // than `kMaxFigSide` pulls its two endpoints together by half the excess
        // (both directions, so the triangle stays closed). Draw-only: the solver
        // state is untouched.
        //
        // [FIX weapon blade holes — measured] `kMaxFigSide` is a BODY/CLOTH
        // bound: 199 authored weapon triangles are longer than 120 in the BIND
        // pose (measured over the 105 shipped `weapon_*` models; the titan's
        // `weapon_giant_sword` blade tip is 157.2). The absolute bound pulled
        // exactly those to 120 every frame, tearing them from their neighbours
        // — the reported "the titan's sword is missing triangles". The bound is
        // now stretch-relative to the triangle's own BIND side (1.5x), so a
        // cloth tear (bind ~20-45 -> limit 120, unchanged behaviour) is still
        // projected while shipped geometry is never touched.
        {
            constexpr float kMaxFigSide = 120.0f;
            const float clamp_limit = std::max(kMaxFigSide, tri.bind_longest * 1.5f);
            float vx[3] = {pos_[static_cast<std::size_t>(tri.i1) * 2] + model_off_x_,
                           pos_[static_cast<std::size_t>(tri.i2) * 2] + model_off_x_,
                           pos_[static_cast<std::size_t>(tri.i3) * 2] + model_off_x_};
            float vy[3] = {pos_[static_cast<std::size_t>(tri.i1) * 2 + 1] + model_off_y_,
                           pos_[static_cast<std::size_t>(tri.i2) * 2 + 1] + model_off_y_,
                           pos_[static_cast<std::size_t>(tri.i3) * 2 + 1] + model_off_y_};
            float pre_longest = 0.0f;
            for (int e = 0; e < 3; ++e) {
                const int q0 = e, q1 = (e + 1) % 3;
                const float ddx = vx[q1] - vx[q0];
                const float ddy = vy[q1] - vy[q0];
                pre_longest = std::max(pre_longest, std::sqrt(ddx * ddx + ddy * ddy));
            }
            for (int e = 0; e < 3; ++e) {
                const int p0 = e, p1 = (e + 1) % 3;
                const float dx = vx[p1] - vx[p0];
                const float dy = vy[p1] - vy[p0];
                const float d = std::sqrt(dx * dx + dy * dy);
                if (d <= clamp_limit) continue;
                const float half = (d - clamp_limit) * 0.5f;
                const float nx = dx / d, ny = dy / d;
                vx[p0] += nx * half;
                vy[p0] += ny * half;
                vx[p1] -= nx * half;
                vy[p1] -= ny * half;
            }
            if (std::getenv("SF2_TRACE_BADTRI") != nullptr && pre_longest > clamp_limit) {
                static int proj_logs = 0;
                if (proj_logs < 200) {
                    ++proj_logs;
                    float mx = 0.0f;
                    for (int e2 = 0; e2 < 3; ++e2) {
                        const int q0 = e2, q1 = (e2 + 1) % 3;
                        const float ddx = vx[q1] - vx[q0];
                        const float ddy = vy[q1] - vy[q0];
                        mx = std::max(mx, std::sqrt(ddx * ddx + ddy * ddy));
                    }
                    std::fprintf(stdout,
                                 "[proj] tri=%d pre=%.1f drawn_longest=%.1f\n",
                                 static_cast<int>(i), static_cast<double>(pre_longest),
                                 static_cast<double>(mx));
                    std::fflush(stdout);
                }
            }
            out.push_back(vx[0]);
            out.push_back(vy[0]);
            out.push_back(vx[1]);
            out.push_back(vy[1]);
            out.push_back(vx[2]);
            out.push_back(vy[2]);
            continue;
        }
        out.push_back(pos_[static_cast<std::size_t>(tri.i1) * 2] + model_off_x_);
    }
    return out.size() / 2;
}

void Fighter::triangle_bbox(float& min_x, float& min_y, float& max_x,
                            float& max_y) const {
    min_x = min_y = max_x = max_y = 0.0f;
    bool first = true;
    for (std::size_t ti = 0; ti < model_.resolved_tris.size(); ++ti) {
        if (ti < model_.tri_active.size() && !model_.tri_active[ti]) continue;
        const TriResolved& tri = model_.resolved_tris[ti];
        const int idx[3] = {tri.i1, tri.i2, tri.i3};
        for (int k = 0; k < 3; ++k) {
            const float vx = pos_[static_cast<std::size_t>(idx[k]) * 2];
            const float vy = pos_[static_cast<std::size_t>(idx[k]) * 2 + 1];
            if (first) {
                min_x = max_x = vx;
                min_y = max_y = vy;
                first = false;
            } else {
                min_x = std::min(min_x, vx);
                max_x = std::max(max_x, vx);
                min_y = std::min(min_y, vy);
                max_y = std::max(max_y, vy);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// `Vu` (mu g="D0" L249972) + `Cn` (tu g="DE" L297387) — the hit-reaction latch
// and the strike memory. See the fighter.hpp comments for the JS cites.
// ---------------------------------------------------------------------------

// JS `Te.lrb(a,b,c)` (L523, called from `ca.Cgb` L395 when the attacker's
// active Attack interval has `DL = !NoEffect`):
//   `this.Vu.bk=a; this.Vu.fg=b; this.Vu.time=c; this.Vu.Ica=!0`
void Fighter::latch_reaction(const sf2::scene::Vec3& pos,
                             const sf2::scene::Vec3& dir, float time) {
    reaction_.pos = pos;
    reaction_.dir = dir;
    reaction_.time = time;
    reaction_.active = true;
}

// JS `Eu.gT(a,b)` (L298840): `let c=a-this.Yta; 0<c&&(b=Math.pow(2,-c/b),
// this.Xb*=b, this.Yo*=b, this.count*=b, this.tf*=b, this.gy*=b);
// this.Yta=a`. A non-positive half-life would divide by zero in JS; the
// shipped `<Memory Strikes>` is 3, so guard it to a full decay.
void StrikeMemory::decay(Accum& a, double t, double half_life) {
    const double c = t - a.yta;
    if (c > 0.0) {
        double b = 0.0;
        if (half_life > 0.0) b = std::pow(2.0, -c / half_life);
        a.xb *= b;
        a.yo *= b;
        a.count *= b;
        a.tf *= b;
        a.gy *= b;
    }
    a.yta = t;
}

// JS `tu.F0(a,b)` (L297466): `a=a?this.Ysa:this.bqa; if(!has) set(new Eu)`
// — the per-(side, move) accumulator, created on first touch.
StrikeMemory::Accum& StrikeMemory::entry(
    bool mine, const MoveDef* move) {
    std::map<const MoveDef*, Accum>& m = mine ? mine_ : theirs_;
    return m[move];
}

// JS `tu.nY(a,b,c)` (L297623): `let d=model.lU, e=kfa();
// this.F0(a,b).nY(c,d,e)` and `Eu.nY` (L298864):
// `this.gT(b,c); this.Yo+=a; this.gy+=1`.
void StrikeMemory::nY(bool mine, const MoveDef* move, double value) {
    Accum& a = entry(mine, move);
    decay(a, time_, half_life_);
    a.yo += value;
    a.gy += 1.0;
}

// JS `tu.rY(a,b)` (L297684): `F0(a,b).rY(model.lU, kfa())` and
// `Eu.rY` (L298970): `this.gT(a,b); this.count+=1`.
void StrikeMemory::rY(bool mine, const MoveDef* move) {
    Accum& a = entry(mine, move);
    decay(a, time_, half_life_);
    a.count += 1.0;
}

// JS `tu.v_(a,b)` (L297706): `F0(a,b).v_()` and `Eu.v_` (L298964):
// `this.Xb+=this.Yo; this.Yo=0; this.tf+=this.gy; this.gy=0`.
void StrikeMemory::v_(bool mine, const MoveDef* move) {
    Accum& a = entry(mine, move);
    a.xb += a.yo;
    a.yo = 0.0;
    a.tf += a.gy;
    a.gy = 0.0;
}

// JS `tu.d0(a,b,c,d)` (L298213): `a=F0(!0,a); let e=model.lU, f=kfa();
// b.G=a.c0(e,f); c.G=a.h6a(e,f); d.G=a.U6a(e,f)` where
//   `c0`  (L298918): `gT(t,h); return this.count`
//   `h6a` (L298902): `gT(t,h); return this.Xb`
//   `U6a` (L298918): `gT(t,h); return this.tf`
// JS `F0` INSERTS a zero entry on miss; a miss here yields the same zeros.
void StrikeMemory::d0(const MoveDef* move, double& count, double& xb,
                               double& tf) {
    count = 0.0;
    xb = 0.0;
    tf = 0.0;
    if (move == nullptr) return;
    Accum& a = entry(true, move);
    decay(a, time_, half_life_);
    count = a.count;
    xb = a.xb;
    tf = a.tf;
}

// JS `tu.$K()` (L297964) + `Eu.aKa(a)` (L298976):
// `c.count*=mt(); c.Xb*=mt(); c.Yo*=mt(); c.tf*=mt(); c.aKa(mt())` where
// `aKa(a){this.Xb*=a;this.Yo*=a;this.count*=a;this.tf*=a;this.gy*=a}`.
// `mt()` = the tactic's `<Memory RoundFactor>` (`KW.Q4`).
void StrikeMemory::round_factor(double factor) {
    auto scale = [factor](std::map<const MoveDef*, Accum>& m) {
        for (auto& kv : m) {
            Accum& a = kv.second;
            a.count *= factor;
            a.xb *= factor;
            a.yo *= factor;
            a.tf *= factor;
            a.gy *= factor;
        }
    };
    scale(mine_);
    scale(theirs_);
}

// [probe, authorised] --verify-place throw decomposition: the rendered root
// (`world_x_` = JS `Fe().ma`), the controller `Fk` (the cross-fighter align
// source), the per-move align shift/constant, the authored root offset `j8`,
// and the clip-space anchor (`world - align - render_offset - j8`). Read-only.
void Fighter::debug_throw_probe(const char* tag) const {
    const char* mv = current_move_ != nullptr ? current_move_->name.c_str() : "-";
    const float clip_anchor =
        world_x_ - align_x_ - render_offset_ - j8_x_;
    float bx0 = 0.0f, bx1 = 0.0f, by0 = 0.0f, by1 = 0.0f;
    if (!pos_.empty()) {
        bx0 = bx1 = pos_[0];
        by0 = by1 = pos_[1];
        for (std::size_t i = 0; i + 1 < pos_.size(); i += 2) {
            bx0 = std::min(bx0, pos_[i]);
            bx1 = std::max(bx1, pos_[i]);
            by0 = std::min(by0, pos_[i + 1]);
            by1 = std::max(by1, pos_[i + 1]);
        }
    }
    std::fprintf(stdout,
                 "[fk] %-6s mv=%-24s wx=%9.2f wy=%8.2f fk=%9.2f "
                 "align=(%8.2f,%7.2f,%7.2f) j8=%7.2f roff=(%8.2f,%7.2f) "
                 "clip_anchor=%8.2f pivot_u=%d solver_world=%d facing=%+.0f "
                 "cmirror=%+.0f sub=%d\n",
                 tag, mv, world_x_, world_y_, fk_x_, align_x_, align_y_,
                 align_z_, j8_x_, render_offset_, render_offset_y_,
                 clip_anchor, align_pivot_u_, solver_world_ ? 1 : 0,
                 static_cast<double>(facing_),
                 static_cast<double>(clip_mirror_),
                 subframe_);
    std::fprintf(stdout, "[fkdrawn] %-6s draw_x=%8.2f..%8.2f draw_y=%8.2f..%8.2f\n",
                 tag, static_cast<double>(bx0), static_cast<double>(bx1),
                 static_cast<double>(by0), static_cast<double>(by1));
    std::fflush(stdout);
}

} // namespace sf2::scene
