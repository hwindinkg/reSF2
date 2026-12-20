#pragma once

// AI controller: port of the game's `de` class (sf2.502f0946.js L589-621,
// g="E2") — the per-frame enemy/player decision routine, plus the tactics
// file parser (`sb` L648-653, g="F0") and the tactics settings config
// (`P` g="E5" + `Md` g="EB").
//
// JS execution-path study (see core/scene/README.md "AI" section):
//   - fight tick:  ca.Ea (L385) -> nzb() (facing lock, L390) -> ia()
//     (L388) -> Hnb -> wd.ia (L498) -> Anb (L499: `(Fj||P.fP)&&Je==2`)
//     -> Ykb -> `this.nf.ia(a, this.Iqa)` = de.ia (L500).
//   - de.ia (L592-594) is the decision pass; it returns a move (`jc`) or
//     null; wd.Ykb then does `a.jJ()` (the anim name) -> `da.rva=b` ->
//     `Okb(a)` -> `NS` (L505) -> `da.Skb` = the native Fighter::try_start_move.
//   - the decision uses the tactics tables registered by weapon pair
//     (`Si.cxb/dxb` L653-655 -> P.$ua -> P.wO[version][(a,b)]) and the
//     tactic settings (`P.zmb` L623 reads tactic_settings.xml + the
//     tables-reduction params from computer_settings.xml asset 1314).
//
// This port implements the FULL decision structure faithfully:
//   - tactics_parse: the `.dat` container (u32 version, cstr weapon pair,
//     blob) -> sb blob (anim-id pools + per-anim condition rows + the
//     distance-window outcome tables).
//   - TacticDef: the tactic_settings.xml <Tactic> (AnimationWeights +
//     UseDefense/TableAttack/... chance curves + QuickAttack/Evade slots +
//     ExpectedWait).
//   - AiController::update (de.ia semantics): facing, interval wait,
//     move-length / uninterrupt gates, UseSafeAttack/TableAttack draws,
//     per-slot QuickAttack/Evade scoring, the weighted roulette pick
//     (`jL`), and the returned move.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "scene/conditions.hpp"
#include "scene/fighter.hpp"
#include "scene/move_def.hpp"

namespace sf2::scene {

// The differential harness' FROZEN wall clock: `reference/tools/trace_oracle.js`
// L48 `var T0 = 1720000000000;` replaces `window.Date` (L51-63), so the game's
// `ed.getDate()` (L2532 `return new Date`) is a CONSTANT. Every JS seed derived
// from the clock therefore resolves to this value:
//   - `L.seed` (L102533 `ed.getDate().getTime() % 2147483647`) -> kBootSeed,
//     the boot `Da.pg = new Rk(L.seed)` (L2701);
//   - `Da.rL()` (L97723 `Da.pg.sL(ed.getDate().getTime())`) -> kRoundClockSeed,
//     the `du.qob` round-begin reseed (L38074-38086).
// `Xx.sL` (L98405) stores the raw number and `Xx.Olb` (L98408) masks it to 32
// bits, so the port's `std::uint32_t` state holds `T0 & 0xFFFFFFFF`.
constexpr std::uint64_t kFrozenClockMs = 1720000000000ull;
constexpr std::uint32_t kBootSeed = static_cast<std::uint32_t>(
    kFrozenClockMs % 2147483647ull);                             // L.seed
constexpr std::uint32_t kRoundClockSeed =
    static_cast<std::uint32_t>(kFrozenClockMs & 0xFFFFFFFFull);  // Da.rL()

// The wall clock the JS reads (`ed.getDate().getTime()`, L2532) for its two
// seeds. In the differential harness it is FROZEN by trace.js (`dateFixed`),
// which is why `kFrozenClockMs` exists; in a live game the JS reads the real
// clock, so consecutive rounds get different `Da.pg` seeds and usually
// different `<RandomRule>` trials. The app sets the live clock only when it
// runs WITHOUT the headless harness (`set_wall_clock_live`), so every gate
// keeps the frozen value.
// Header-inline so EVERY target that links the scene lib gets it (the probe
// executables link sf2_scene.lib without fight.cpp).
inline bool& wall_clock_live_flag() {
    // [probe] `SF2_LIVE_CLOCK=1` forces the live clock in any run so the
    // wall-clock seed behaviour can be measured in a headless harness run.
    static bool live = std::getenv("SF2_LIVE_CLOCK") != nullptr;
    return live;
}
inline std::uint32_t& boot_seed_cache() {
    static std::uint32_t v = 0;
    return v;
}
inline bool& boot_seed_cached() {
    static bool h = false;
    return h;
}
inline void set_wall_clock_live(bool live) {
    wall_clock_live_flag() = live;
    boot_seed_cached() = false;  // recompute under the new clock source
}
inline std::uint64_t wall_clock_ms() {
    if (!wall_clock_live_flag()) return kFrozenClockMs;
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}
// `L.seed` (L102533) / `Da.rL()` (L97723) masks of the clock. The boot seed is
// read ONCE in the JS (`Da.pg = new Rk(L.seed)`, L2701) and shared by every
// consumer, so the port caches it; the round seed is re-read at every round
// start exactly like `Da.rL()`.
inline std::uint32_t boot_seed() {
    if (!boot_seed_cached()) {
        boot_seed_cache() =
            static_cast<std::uint32_t>(wall_clock_ms() % 2147483647ull);
        boot_seed_cached() = true;
    }
    return boot_seed_cache();
}
inline std::uint32_t round_clock_seed() {
    return static_cast<std::uint32_t>(wall_clock_ms() & 0xFFFFFFFFull);
}

// ---------------------------------------------------------------------------
// Exact port of the JS PRNG: `Da` + `Rk` (sf2.502f0946.js L2352) on top of
// the `Xx` LCG (L2366).
//
//   Xx.Olb(a) = (a*1103515245 + 12345) mod 2^32, result mod 2^31
//     (dz.Nr = u32 mul, dz.dlb = u32 add, then %2147483648; glibc rand(3)
//     constants — portable).
//   Rk.jf()  = B0()/2^31 + (B0()/2^31)/2^31  (TWO sequential draws,
//     double arithmetic, left-assoc: b1 + b2/2^31).
//   Rk.s4(a) = jf()*a;  Rk.dT(a,b) = a+s4(b-a)  (== Md.I0 core, L643);
//     Rk.cT(a,b=100) = s4(b)<a.
// NOTE the Da.cT shortcut lives at the CALLER (L2352:
// `a>b ? true : pg.cT(a,b)` — no stream draw when a>b); this class is the
// Rk level. All methods use double arithmetic to match the JS number
// semantics bit-for-bit (verified against Node in reference/tools/ai_golden).
class DaPrng {
public:
    explicit DaPrng(std::uint32_t seed = 0) : mf_(seed) {}
    void seed(std::uint32_t s) { mf_ = s; }
    // --- SF2_TRACE_PRNG per-draw diagnostic (index + value per `Rk.jf`) ---
    // `set_tag` labels the instance; `SF2_TRACE_PRNG=<tag>` prints every
    // `jf()` draw of the matching instance as `[prng] tag=.. n=.. v=..`.
    void set_tag(const char* t) { tag_ = t; }
    std::uint64_t draws() const { return draws_; }
    // The fight frame the current draw belongs to (diagnostic only): set by
    // the AI before its pass so `SF2_TRACE_PRNG` lines can be attributed.
    static int& trace_frame() {
        static int f = -1;
        return f;
    }
    // Xx.Olb (L2366): advance the LCG, return mf mod 2^31.
    std::uint32_t b0() {
        mf_ = mf_ * 1103515245u + 12345u;  // u32 wrap = mod 2^32
        return mf_ & 0x7FFFFFFFu;          // %2147483648
    }
    // Rk.jf (L2352).
    double jf() {
        const double b1 = static_cast<double>(b0()) / 2147483648.0;
        const double b2 = static_cast<double>(b0()) / 2147483648.0;
        const double v = b1 + b2 / 2147483648.0;
        ++draws_;
        const char* tt = trace_tag();
        if (tt != nullptr && tag_ != nullptr && std::strcmp(tt, tag_) == 0) {
            std::fprintf(stderr, "[prng] tag=%s n=%llu f=%d v=%.9f\n", tag_,
                         static_cast<unsigned long long>(draws_),
                         trace_frame(), v);
        }
        return v;
    }
    // Rk.s4 / Rk.dT / Rk.cT (L2352).
    double s4(double a) { return jf() * a; }
    double dT(double a, double b) { return a + s4(b - a); }
    bool cT(double a, double b = 100.0) { return s4(b) < a; }

private:
    std::uint32_t mf_;  // Xx.mf
    std::uint64_t draws_ = 0;   // per-instance `jf()` draw counter (diagnostic)
    const char* tag_ = nullptr; // instance label for SF2_TRACE_PRNG
    static const char* trace_tag() {
        static const char* t = std::getenv("SF2_TRACE_PRNG");
        return t;
    }
};

// ---------------------------------------------------------------------------
// Tactics file parsing (JS `sb` L648-653 + `Si` L653-655)
// ---------------------------------------------------------------------------

// One distance-window outcome: `{anim, float window-edges[], u32
// window-outcomes[]}` (JS pool0 elem). At decision time the AI compares
// the (adjusted) distance against `edges`, picks the window index
// (first edge > distance), and takes `window_outcomes[window-1]`; >0 ->
// the outcome animation id joins the candidate list (JS Q6a/XAa).
struct TacticOutcome {
    std::string anim;                // pool0 anim id (record/outcome animation)
    std::vector<float> window_edges; // distance-window boundaries (float pool)
    std::vector<std::uint32_t> window_outcomes;  // u32 pool (outcome ids)
    int hu_index = 0;  // which Hu frame of the Ju row this outcome came from
                       // (JS `Ju.frames[k]`; needed for the `$_` frame pick)
};

// One condition row inside a table record (JS vec28B + vec12 groups).
struct TacticRow {
    std::string label;     // vec28B cstr label (JS `Ju.label`, g="EF")
    int rda = 0;           // JS `Ju.Rda`: the row's base frame for `$_`
    int hu_frames = 0;     // JS `Ju.frames.length` (Hu frame count)
    // The outcome cases (JS `Ju.frames` -> Hu -> Gu outcome rows).
    std::vector<TacticOutcome> outcomes;
};

// JS `Ju.$_` frame pick (L648-649): `$_ (a){a-=Rda; return a<frames.length
// ? a : -1}` — the Hu frame active at enemy frame Fl, or -1. (Negative
// Fl-Rda would index undefined in JS — crash, so Fl>=Rda is assumed and
// the port guards k>=0 all the same.)
inline int ju_frame_index(int fl, int rda, int hu_frames) {
    const int k = fl - rda;
    if (k < 0 || k >= hu_frames) return -1;
    return k;
}

// One table record (JS Il = "TacticRecord"): the animation context +
// per-weapon-type branch + rows.
struct TacticRecord {
    std::string anim;                    // record animation id (pool A)
    std::string weapon;                  // pool B weapon-type branch
    std::vector<TacticRow> rows;         // condition rows (vec28B)
};
// The parsed tactics structure for ONE weapon pair / table index (JS `sb`).
// The record's table index (JS `Si.dxb` `h` / `Si.cxb` `b`, the value pushed
// into `P.wO[h]` by `P.$ua`) selects the slot:
//   `tables[0]` = attack table  (XAa / `Z0()[0]`, JS `de.XAa` L611),
//   `tables[1]` = safe table    (Q6a / `Z0()[1]`, JS `de.Q6a` L609),
//   `tables[2]` = throw table   (Gea / `Z0()[2]`, JS `de.Gea` L613).
// (The previous comment had 0/1 swapped; verified against the shipped blobs:
// `batons_fists.dat` carries index 0 and 1, the single `batons.dat` index 2.)
struct TacticsSet {
    bool empty() const {
        return tables[0].empty() && tables[1].empty() && tables[2].empty();
    }
    std::vector<TacticRecord> tables[3];
};

// Decompress + parse ONE tactics .dat file (JS `Si.cxb` L653 single-weapon
// or `Si.dxb` L654-655 weapon-pair). `data`/`size` = the RAW COMPRESSED file
// bytes. `pair` selects the record layout: pair files (`<a>_<b>.dat`) carry
// TWO cstrings (weapon A, weapon B) per record; single files (`<a>.dat` /
// `default.dat`) carry ONE (JS `Si.cxb` reads `d=sb.fJ(c)` once, `Si.dxb`
// reads `f=sb.fJ(c)` + `g=sb.fJ(c)`). Returns the parsed sets keyed by the
// pair + table index, or throws std::runtime_error on malformed input.
struct TacticsFile {
    std::string weapon_a;   // first weapon (may be "" = unarmed)
    std::string weapon_b;   // second weapon (== weapon_a for single files)
    int version = 0;        // JS table index (0/1/2; 7 = per-move `aU`)
    TacticsSet set;
    // v=7 only (JS `Si.cxb` L654): the per-MOVE sub-frame offset tables,
    // keyed by move name (`f=ra.Jea(cstr)` -> `f.aU`). Attached to the
    // global move map by the app (app.cpp) — `aU` lives on `MoveDef`.
    std::map<std::string, SubFrameTable> subframes;
};
std::vector<TacticsFile> tactics_parse_file(const std::uint8_t* data,
                                            std::size_t size,
                                            bool pair = true);

// ---------------------------------------------------------------------------
// Tactic settings (tactic_settings.xml) — JS `P` + `Md`
// ---------------------------------------------------------------------------

// One weight curve (JS `cc` g="EE"): the weighted-sum score + the
// Linear/Exponential normalization. Fields map to the XML attributes
// Base/CounterFactor/DamageFactor/.../Limit/AntiLimit/Shift/FactorType.
struct WeightCurve {
    float base = 0.0f;
    float counter_factor = 0.0f;
    float damage_factor = 0.0f;
    float health_factor = 0.0f;
    float enemy_health_factor = 0.0f;
    float anim_frames_factor = 0.0f;
    float child_frames_factor = 0.0f;
    float magic_bullet_factor = 0.0f;
    float missile_bullet_factor = 0.0f;
    float hit_factor = 0.0f;
    float distance_factor = 0.0f;
    float limit = 0.0f;      // Limit (upper bound)
    float anti_limit = 0.0f; // AntiLimit (lower bound)
    float shift = 0.0f;      // Shift
    float conditional_factor = 0.0f; // ConditionalDesigionFactor
    bool linear = true;      // FactorType: Linear=1 (default), Exponential=0

    // Per-animation-factor children: (anim name, weight) pairs.
    // JS `cc.BM` -> `AnimationFactors Animation=.. DamageFactor=..`.
    struct AnimFactor {
        std::string anim;
        float counter = 0.0f;
        float damage = 0.0f;
        float hit = 0.0f;
    };
    std::vector<AnimFactor> anim_factors;
};

// The fighter-state vector fed to the weight curves (JS `Ue` g="ED" +
// `mQ` L620): counters, HP ratios, animation frames, bullet counts, ...
// The native AI fills it from the fight state each frame.
struct AiFightState;  // fwd

struct AiFeatureState {
    float counter = 0.0f;      // `counter`
    float xb = 0.0f;           // `Xb` (damage counter)
    float tf = 0.0f;           // `tf` (hits counter)
    float o1 = 0.0f;           // `o1` — my ABSOLUTE hp (`parameters.gd`, not a ratio)
    float q1 = 0.0f;           // `q1` — enemy ABSOLUTE hp
    float xY = 0.0f;           // `xY` — enemy animation frame (`kJ()`; port: move frame)
    float cl = 0.0f;           // `cl` — my magic bullets
    float k2 = 0.0f;           // `K2` — ranged flag (±1)
    float pz = 0.0f;           // `pZ` — enemy's highest body-part frames
    float lya = 0.0f;          // `Lya` — distance between NPivot bones
    float shift = 0.0f;        // `Fk` — the curve's Shift term
    // My/enemy current animation names (for the per-anim weight lookups).
    std::string my_anim;
    std::string enemy_anim;
    // JS `de.iN.zZ` (L590, cleared at `Pqb` L604): the animation names the
    // safe/quick-attack slots appended (`Nwa` L603 `this.iN.zZ.push(c.name)`).
    // `cc.Gb` (L647) adds `ConditionalDesigionFactor` only when the evaluated
    // animation's OWN name is in this list — the name is passed per candidate
    // from `iCa` (L640 `e.second.Gb(b, a.name)`).
    std::vector<std::string> zz;
};

// Evaluates one weight curve against the feature state (JS `cc.Gb` L647 +
// `NYa`/`QYa` L648). `curve` is the parsed curve, `f` the feature state.
// `anim_name` is the evaluated animation's name (`iCa` L640 passes `a.name`);
// the scalar callers (`dqb` L600, `gfa`/`Aea` L597, the slot chance curves)
// pass none — the JS one-argument `Gb(b)` calls, where `a.zZ.includes(undefined)`
// is false, so no conditional term is added.
float weight_curve_eval(const WeightCurve& curve, const AiFeatureState& f,
                        const std::string* anim_name = nullptr);

// One QuickAttack / Evade slot (JS `Hl` g="E6" + the `$E`/`nD` lists):
// animation names + priority + conditions (all must pass) + the chance
// curve (JS `cc` — the slot fires when `roll < score`).
struct AiAnimSlot {
    std::vector<std::string> names;  // `names` ("|" separated)
    int priority = 0;                // `priority`
    WeightCurve chance;              // the slot's chance curve (`cc`)
    std::vector<Cond> conditions;    // `$c` (Conditions tree)
};

// One tactic definition (JS `Md` g="EB") parsed from a <Tactic> element.
struct TacticDef {
    std::string name;
    int type = 0;  // Md.getType: 0=Normal, 1=Random, 2=Tabular

    // AnimationWeights (JS `$oa`) — the roulette pick weights.
    std::vector<std::pair<std::string, WeightCurve>> anim_weights;

    // UseDefense (JS `Tpa/lqa/spa`): CounterAttack/Dodge/Block chance curves.
    WeightCurve counter_attack_chance;
    WeightCurve dodge_chance;
    WeightCurve block_chance;
    // UseSafeAttackChance / TableAttackChance (JS `sua`/`vO`).
    WeightCurve use_safe_attack_chance;
    WeightCurve table_attack_chance;
    // DodgeMissilesChance / DodgeMagicChance (JS `qqa`/`nqa`).
    WeightCurve dodge_missiles_chance;
    WeightCurve dodge_magic_chance;
    // CautiousMovementsChance (JS `Apa`).
    WeightCurve cautious_movements_chance;

    // QuickAttacks (JS `$E`) + Evades (JS `nD`) slots.
    std::vector<AiAnimSlot> quick_attacks;
    std::vector<AiAnimSlot> evades;

    // `<CautiousMovements>` / `<EvadeThrowDodges>` (JS `P.nCa`=`P.nG` /
    // `P.H9a`=`P.Bqa`, parsed by `P.yK` L622 + L628). `yK` resolves each
    // `<Animation Name="X"/>` to its animation GROUP (`ra.b9a` L622) whose
    // `.children` are the moves carrying that name in `ra.xC` (the JS
    // `anim_names` group). The port keeps the names and resolves the group
    // at decision time. GLOBAL lists, copied onto each tactic like the
    // NoDecision lists. Used by the cautious branch (`Pqb` L605/L607) and
    // the evade-throw branch (`Pqb` L607).
    std::vector<std::string> cautious_movements;
    std::vector<std::string> evade_throw_dodges;

    // `<IgnoredEnemyAnimations>` (JS `P.Xoa`=`P.S9a()`) and
    // `<RandomizingEnemyAnimation>` (JS `P.Vsa`=`P.y$a()`) — GLOBAL lists
    // copied onto every tactic like the NoDecision lists. Read by `mcb`
    // (`jwb` L596-597) and the per-frame `QJa` redraw (`ia` L593).
    std::vector<std::string> ignored_enemy_animations;
    std::vector<std::string> randomizing_enemy_animation;

    // `<ConditionalDecisions>` (JS `P.Xsa`=`P.z$a()` / `P.tpa`=`P.y9a()`,
    // L628-629): the per-`<PlayerAnimation Name>` `<Reactions>` slots
    // (`P.cjb`) and the `<BotAnimation>` slots (`Hl`). Read by `k_a`/`Nwa`
    // (L594, L603). GLOBAL, copied onto each tactic.
    std::vector<std::pair<std::string, std::vector<AiAnimSlot>>> conditional_player;
    std::vector<AiAnimSlot> conditional_bot;

    // ExpectedWait (JS `x8`) — the per-anim "wait after this move" curves.
    std::vector<std::pair<std::string, WeightCurve>> expected_wait;

    // DistanceError / FrameError / ResponseDelay / EnemyResponseDelay
    // (JS `Mu`/`lN`/`z$`/`v8`).
    WeightCurve distance_error_min, distance_error_max;
    WeightCurve frame_error_min, frame_error_max;
    WeightCurve response_delay_min, response_delay_max;
    WeightCurve enemy_response_delay_min, enemy_response_delay_max;

    // `<Memory Strikes="f6" RoundFactor="Q4"/>` (JS `Md.KW` = `Iu` L327938;
    // parsed L324810 `b=a.A("Memory"); this.KW.f6=Strikes; this.KW.Q4=
    // RoundFactor`). Defaults 10/10 (the `Iu` ctor).
    double memory_strikes = 10.0;      // `f6` — the decay half-life
    double memory_round_factor = 10.0; // `Q4` — the round-end multiplier

    // The `<TacticsSettings><NoDecision>` lists (JS `P.osa`/`P.psa`). They
    // are GLOBAL, but copied onto every tactic at parse so the AI needs no
    // extra wiring; `hcb` (L598-599) reads them.
    std::vector<std::string> no_decision_intervals;
    std::vector<std::string> no_decision_moves;
    // `<UnexpectedMoves>` (JS `P.mua` = `P.T$a()`, filled by `P.PE` L627
    // `b=a.A("UnexpectedMoves"); P.PE(b,P.mua,"Move")`). GLOBAL, copied onto
    // every tactic; read by `de.icb` (L598) from `de.iwb` (L596). Shipped:
    // {Physical, Hit, ThrowFall}.
    std::vector<std::string> unexpected_moves;
};

// The `<TacticsSettings>`-level AI lists (JS `P` statics, filled by
// `td.Qdb` L1153-1158): `<NoDecision><Intervals>/<Moves>` (P.osa / P.psa)
// read by `hcb` L598-599.
struct AiGlobalLists {
    std::vector<std::string> no_decision_intervals;
    std::vector<std::string> no_decision_moves;
    // `<UnexpectedMoves>` (JS `P.mua` = `P.T$a()`) — read by `de.icb` (L598).
    std::vector<std::string> unexpected_moves;
    // `<CautiousMovements>` / `<EvadeThrowDodges>` (JS `P.nG`/`P.Bqa`).
    std::vector<std::string> cautious_movements;
    std::vector<std::string> evade_throw_dodges;
    // `<ConditionalDecisions>` (JS `P.Xsa`/`P.tpa`).
    std::vector<std::pair<std::string, std::vector<AiAnimSlot>>> conditional_player;
    std::vector<AiAnimSlot> conditional_bot;
    // `<IgnoredEnemyAnimations>` (JS `P.Xoa` = `P.S9a()`, filled by `P.PE`
    // L622) — read by `mcb` (`jwb` L596-597).
    std::vector<std::string> ignored_enemy_animations;
    // `<RandomizingEnemyAnimation>` (JS `P.Vsa` = `P.y$a()`, filled by
    // `P.yK` L622) — read by the per-frame `QJa` redraw (`ia` L593).
    std::vector<std::string> randomizing_enemy_animation;
};

// Parses tactic_settings.xml into the named TacticDefs (JS `P.hkb` L629 +
// Md L636-643). Throws std::runtime_error on malformed XML. When `lists` is
// non-null it is filled with the `<NoDecision>` Intervals/Moves.
void parse_tactic_settings(const std::string& xml_text,
                           std::map<std::string, TacticDef>& out,
                           AiGlobalLists* lists = nullptr);

// ---------------------------------------------------------------------------
// The AI controller (JS `de` L589-621)
// ---------------------------------------------------------------------------

// One candidate move the AI is considering (JS `kd` g="E3"):
// `animation` + the wait frames before it starts.
struct AiCandidate {
    std::string animation;
    int wait = 0;
};

// The per-frame fight snapshot the AI reads (JS `Ue` + `mQ` L620).
struct AiFightState {
    // The model event TYPES (JS `Gc.Ih` -> `Tu`, `Su.dea(type)`) raised for MY
    // fighter during this frame. The `Gc` pump builds its candidate buckets
    // from exactly these (`Gc.Rwa`/`EZa`), so an event that did not fire
    // contributes no candidates - the old port used the static
    // `<KeyPressed/>` move set instead, which re-picked a move every frame.
    struct AiEvent {
        int slot = 0;
        std::string name;  // `data.name` (ended interval / animation)
    };
    std::vector<AiEvent> my_event_types;
    // JS `EZa`'s `f.Yz(b, null, g)`: the Gc pump evaluates the animation's
    // WHOLE `<Conditions>` tree (not just the tactics list `de.V1` reads), so
    // a start-stance / getup / loss animation is never a pump candidate
    // during the fight. Provided by the fight (it owns the context builder).
    // `trace` (optional) receives `eval_move_conditions`' explanation, so a
    // probe can name the exact `<Condition>` that rejects a pump candidate.
    std::function<bool(const MoveDef&, std::string*)> full_conditions;
    // [Gc pump] per-candidate `gm` override for the pump's Yz evals (JS
    // `EZa`: `Ek.gm` is cleared only for type-2 eb candidates). Set by
    // `gc_frame` via the controller's own bool; null = legacy bypass.
    bool* ykeys_bypass = nullptr;
    // My fighter (the one being controlled).
    const MoveDef* current_move = nullptr;   // `da.Ua`
    int move_frame = 0;                      // `Te.Xh` (playback frame)
    int move_len = 0;                        // `jc.Lj` (end frame)
    float my_hp = 0.0f, my_max_hp = 1.0f;    // `parameters.gd` / `Zn`
    float enemy_hp = 0.0f, enemy_max_hp = 1.0f;
    float my_x = 0.0f;                       // `oa.Fe().ma.x`
    float enemy_x = 0.0f;
    float my_y = 0.0f;
    int my_facing = 1;                       // `da.hd()` = MY clip mirror (`Te.FX`)
    // JS `Pqb` (L604) `b.hd()` = the OPPONENT's `Te.hd()` = `this.FX` (L547),
    // the CLIP MIRROR (`sign(me_x - opp_x)`), NOT the `b6a` facing (`sign(opp_x
    // - me_x)`). Feeding the `b6a` value made `b6a(b)*b.hd()` always `+1`, so
    // the facing-lock fired every frame and the AI returned 0 (never moved).
    int enemy_clip_mirror = 1;
    // JS `a.da.dw()` (`Te.dw` L547: `dw(){return this.Pe?this.Pta:0}`): the
    // OPPONENT's root world-x while its clip plays, else 0. `XAa`/`Q6a`/`Gea`
    // subtract it from the `Wea` bone world-x to form the window distance
    // (`n = hd*(Wea(label) - dw) + Mu`). The port's `world_x()` is the
    // fighter's root/pivot world-x (`oa.Fe().ma.x`), the same quantity
    // `Te.dw` accumulates in `yaa`/`Pta`; the fight supplies it gated by
    // `enemy_playing`. Probes that model no opponent leave it 0 (JS `Pe` off).
    float enemy_dw = 0.0f;
    // JS `this.Ji.dw()` (`Te.dw` L547) — MY OWN root world-x while MY clip
    // plays (`Pe`), else 0. Read by `Gea`'s `cs` branch (L613
    // `h=f.hd()*(this.Ji.dw()-h)+this.Mu`).
    float my_dw = 0.0f;
    // My / enemy current animation names (`da.Ua.name`).
    std::string my_anim;
    std::string enemy_anim;
    // The ENEMY's current move (JS `de.ia(a)` receives the opponent; the
    // AI reads `a.da.Ua` = the enemy's current animation).
    const MoveDef* enemy_move = nullptr;
    int enemy_move_frame = 0;
    // JS `kJ()` (`Te.lq`, the PER-SUB-STEP playback counter; 0 while not
    // playing). `Fl = kJ()+Q_+j0(Uu)` and `q7 = kJ()+Q_` are built from them
    // (`Q_` is the shipped-JS `(qx-qx)*(XJ+1)` == 0). `enemy_move_frame`
    // below is the LOGICAL `ip()`/`M0()` domain — a DIFFERENT quantity.
    int move_kj = 0;    // MY `Te.kJ()`
    int enemy_kj = 0;   // the ENEMY's `Te.kJ()`
    // The ENEMY's CLIP-START serial (`Te.Skb` L22984 -> `this.x3(this.Ua)`
    // L23058 -> `gh("EStartAnimationEvent")`). `Te.Skb` runs on EVERY clip
    // start, including a LOOP RESTART of the same move (the `wd.x3` handler
    // L20990 then calls `a.mwb(...)`/`a.Mka(0)` on the OPPONENT, which is
    // where `de.jwb`'s 6 `Da.jf()` + `gfa` draws and the `tG=0` arm live).
    // `Fighter::move_start_count()` is the port's `Skb` counter
    // (`start_move_impl`, fighter.cpp L1311).
    int enemy_clip_starts = 0;
    // MY OWN move list (JS `this.model.me`, the fighter's `hb`): `de.V1`
    // (L601-602) rejects any candidate not in it. Without this the slots
    // resolve weapon-mismatched moves (Spear/Staff/Tonfa for a Knives boss)
    // whose clips do not exist, so the fighter starts a dead move and the
    // clip gate (`Te.Skb` L550 `if(a!=null)`) freezes it instead of attacking.
    const std::vector<const MoveDef*>* my_moves = nullptr;
    // Active intervals on my fighter (name -> type) (`da.xj` / `P0()`).
    std::vector<std::pair<std::string, int>> my_intervals;
    // The OPPONENT's active intervals. JS `tm.he` (`CurrentInterval`) selects
    // the per-player interval list from the condition's `Player` attr
    // (`Nd.ol` L705): the shipped `Throw` template's gate is
    // `<CurrentInterval Player="Enemy" Name="Throwable"/>` (moves.xml), i.e.
    // a throw is legal only while the OPPONENT is in a Throwable interval.
    // `de.V1` shares the fight's `Ae` context (both fighters' interval lists),
    // so the AI must see the opponent's too; without this the throw gate read
    // an empty enemy list and the AI could never throw.
    std::vector<std::pair<std::string, int>> enemy_intervals;
    // Item/perk/mod condition state (JS `Ae.items`/`EA`/`lz`/`Sia`/`S3`).
    // `de.V1` (L601-602) shares the fight's `Ae` context, so the AI's tactics
    // conditions (`<Item>`/`<Weapon>`/`<Perk>`/`<ModExists>`) must see the
    // SAME equipped items / live perks / mods the fight ctx does. Without
    // this the AI's typed item/perk gates read EMPTY sets.
    std::vector<sf2::scene::OwnedItem> my_items;      // `parameters.jt()`
    std::vector<sf2::scene::OwnedItem> enemy_items;
    std::vector<std::string> my_perks;                // `parameters.Oa`
    std::vector<std::string> enemy_perks;
    std::set<std::string> my_mods;                    // `Sia`
    std::set<std::string> enemy_mods;                 // `S3`
    // The OPPONENT's own move list (JS `a.me` = `fighter.jb.hb()`, the same
    // `ra.Hza` set `my_moves` holds for me). JS `de.V1` (L601-602) runs on
    // the OPPONENT's controller (`e = a.nf`, L25504: `this.model = a` = the
    // opponent), so its `this.model.me` membership test reads the OPPONENT's
    // list. Filled by the fight for the `Pqb` `IB` loop.
    const std::vector<const MoveDef*>* enemy_moves = nullptr;
    // Enemy's highest body-part animation frame (`Tba` L595: max over
    // `vd` parts of `da.M2`).
    int enemy_max_part_frames = 0;
    // My fighter is PLAYING a clip (`Ji.Pe`): the `hcb` L598 gate requires
    // it (`if(this.Ji.Pe&&this.cs!=null){...}else return!1`).
    bool playing = false;
    // The ENEMY is PLAYING a clip (`a.Pe`). JS `de.Ycb`/`de.Lbb` (L620-621)
    // and the `Pqb` nG wait (L605 `d!=null&&a.da.Pe`) all require it: a hit
    // reaction leaves it FALSE while `enemy_move` can still be non-null, and
    // the JS then reports "interruptible" and draws no nG wait. Defaults
    // true so probe harnesses that only model the move pointer keep their
    // pre-existing semantics — the fight path sets it explicitly.
    bool enemy_playing = true;
    // My fighter is inside a hit reaction (`Al.nk` / `Nd.nk`). `wd.Qnb`
    // (L507) starts the reaction and leaves `Te.Pe` false (`da.reset()` +
    // `da.etb`), so `de.hcb` (L598) sees `!Ji.Pe` and the AI issues no
    // decision — the reaction can never be replaced next frame.
    bool my_reacting = false;
    // `de.cs` (L596 `iwb`, set from `wd.mwb` L527 `b.nf.iwb(a)` with `a` =
    // THIS fighter's started animation) = MY OWN current move. The sibling
    // `this.nf.jwb(b)` (L596) fills `de.ds` = the OPPONENT's move; `hcb`
    // (L598) tests `cs` against the NoDecision move list.
    // Ranged flag (`K0` L505): `ig!=null && ig.Yb=="NoRanged" ? 1 : -1`.
    // NOTE the port's earlier comment had the sign inverted — +1 is the
    // NoRanged (ranged UNAVAILABLE) case.
    int ranged = -1;
    // JS `Da.pg` — the single shared fight RNG. When set, EVERY AI draw
    // (`Da.jf`/`s4`/`dT`: QJa, dqb, jL, slots, XW) comes from it, exactly
    // as in the JS (one global stream for the AI + the fight's crit rolls).
    sf2::scene::DaPrng* da_pg = nullptr;
    // JS `wd.Cn` (`tu` L297387) — the model's strike memory; `mQ` L620
    // calls `Cn.d0(this.ds, c,d,e)` to fill `counter/Xb/tf`.
    sf2::scene::StrikeMemory* strike_memory = nullptr;
    // Magic bullets (`bh`), raid bullets (`dO`) and magic charge (`my`) of
    // BOTH sides: JS `mQ` (L19234) stamps `a.cl = this.model.bh` from MY
    // fighter, and `de.V1` (L601-602) evaluates the candidate's `<Bullets>`
    // / `<MagicCharge>` conditions against the shared `Ae` context filled
    // by `yma` (`a.cl`/`a.Glb`/`a.my`). Without these the AI read 0/0 for
    // every candidate and rejected every MagicPlayer move (`Min="1"`).
    int magic_bullets = 0;
    int enemy_magic_bullets = 0;
    int raid_bullets = 0;
    int enemy_raid_bullets = 0;
    double magic_charge = 0.0;
    double enemy_magic_charge = 0.0;
    // Frame counter (`ca.frame` — the fight's frame).
    int fight_frame = 0;
    // JS `wd.Anb` (L499) gates the AI DECISION dispatch on `Je==2` (phase 2,
    // Fight). The model-EVENT handlers are NOT gated: `wd.x3` (L20990) ->
    // `wd.mwb` (L21867) -> `de.jwb`/`de.iwb` fire in every phase (the round
    // intro included) and consume the shared `Da.pg` stream. The fight sets
    // this false during phase 1 so only the event blocks run there; probes
    // that model no phase keep the default (always deciding).
    bool phase_fight = true;
    // Random source for the chance draws (injected; the native demo
    // supplies a std::mt19937). `roll01()` returns a value in [0,1).
    std::function<float()> roll01;
    // JS `de.Wea` (L600) + `Te.Ic` (L549): resolve a bone label to MY
    // fighter's current posed world x, with `facing` selecting the `NE`
    // left/right partner. Injected by the fight from `me.fighter`; the
    // controller supplies `facing` from `t0` (L618). When unset (a probe that
    // models no pose) `wea` falls back to the pre-fix `enemy_x` proxy so the
    // ai_demo/golden paths stay byte-identical.
    std::function<float(const std::string&, int)> my_bone_world_x;
    // JS `ee.nt` (L786) Distance ref resolver for the AI condition context:
    // `de.V1` (L601-602) and `Gc.EZa`'s `f.Yz(b, null, g)` evaluate the
    // candidate's `<Conditions>` with the SHARED fight context `Ae`, whose
    // `<Distance>` refs resolve `Object="Nodes"`/`"Pivot"` to the POSED bone
    // positions (`qm.he` L744: `To.OQ(a) - From.OQ(a)`). Without it the port's
    // Random path (`wd.hJa` -> `Gc.Pkb`) collapsed every ref to the Me->Enemy
    // ROOT gap, so the candidate set was gated on a different distance than
    // the JS's. Injected by the fight (the same resolver `fill_ctx_geometry`
    // installs).
    std::function<bool(const std::string&, const std::string&, int, bool, float&,
                       float&)>
        ref_pos;
    // JS `ee.j8a` (L33329): the CANDIDATE move's `<Align><Pivot Part>` node
    // position (`model.Va.IF[align.UE]`, stamped by `jc.vF`/`ee.iB`), on the
    // fighter `player` selects (1=Me / 2=Enemy). Returns false when the
    // candidate has no align node (`align.UE < 0` / `Object="Animation"`), so
    // `Object="Pivot"` falls back to the current move's `da.Fe()` (`ref_pos`).
    std::function<bool(const MoveDef& cand, int player, bool frame_prev,
                       float& x, float& y)>
        candidate_pivot_pos;
    // JS `Te.yu`/`Te.zu` (set by `Te.zLa` L279707 via `qMa`): MY arena walls.
    // Read by `de.oxb` (L618 `b.da.zu` / `b.da.yu` with b = this.model = me).
    // Set by the fight from the fighter's arena bounds; 0/0 in pose-less
    // probes (where `oxb` short-circuits on the missing bone resolver).
    float my_wall_min = 0.0f;
    float my_wall_max = 0.0f;
    // The OPPONENT's arena walls (JS `a.da.yu/zu` of `a.nf.model`). JS
    // `de.V1` runs with `this.model` = the opponent, so its `de.oxb`
    // (`b.da.zu`/`b.da.yu`) reads the OPPONENT's walls.
    float enemy_wall_min = 0.0f;
    float enemy_wall_max = 0.0f;
    // The OPPONENT's own-view `Object="Pivot"`/`Object="Nodes"` resolvers
    // (`ee.nt` L786 / `ee.j8a` L33329): the SAME fight resolvers with
    // `me`/`foe` swapped, so `Player="Me"` (1) selects the OPPONENT's skeleton
    // and its direction sign — exactly what `de.V1`'s own `this.model` sees.
    std::function<bool(const std::string&, const std::string&, int, bool, float&,
                       float&)>
        foe_ref_pos;
    std::function<bool(const MoveDef& cand, int player, bool frame_prev,
                       float& x, float& y)>
        foe_candidate_pivot_pos;
    // Cautious-movements condition: whether the enemy is playing a
    // cautious animation (JS `fCa` - body-part anim in `P.nG`).
    bool enemy_cautious = false;
    // `Math.random` analog (JS `uf.OKa.RGa` L2471) for the `Gc.Pkb` tail's
    // uniform `Aua` pick. The `Md.jL` roulette uses the `Da.pg` stream
    // (`next01`); the final uniform pick uses `Math.random`, a DIFFERENT
    // stream. Injected by the fight (`FightController::math_random01`); when
    // unset the controller falls back to `next01` (documented divergence).
    std::function<float()> math_random;
};

// The AI controller (JS `de`).
class AiController {
public:
    // Builds the controller. `weapon` = my weapon subtype ("" = unarmed);
    // `tactics` = the parsed tactics sets for the fight (all versions +
    // weapon pairs); `tactic` = the chosen tactic settings (by name).
    // `moves` = the full move map (for the move lookup + condition eval).
    void init(const std::string& weapon,
              const std::vector<TacticsFile>& tactics,
              const TacticDef* tactic,
              const std::map<std::string, MoveDef>* moves);
    // Mid-fight tactic switch (JS `qpb`: `model.yZa(LL)` for SetTactic).
    void set_tactic(const TacticDef* tactic) {
        tactic_ = tactic;
        if (tactic_ != nullptr) {
            set_memory(tactic_->memory_strikes, tactic_->memory_round_factor);
            set_no_decision(tactic_->no_decision_intervals,
                            tactic_->no_decision_moves);
            if (!tactic_->unexpected_moves.empty()) {
                unexpected_moves_ = tactic_->unexpected_moves;
            }
        }
    }
    // The per-frame decision (JS `de.ia` L592-594). Returns the chosen
    // move name, or "" when no move should start this frame.
    std::string update(const AiFightState& st);

    // JS `Te.Skb` -> `x3`/`Bnb` (L22984/L20946): the synthetic
    // `<KeyPressed/>` that `hJa` injects is consumed by the pump at the START
    // of the NEXT fighter update (`Bnb` -> `NS` -> `Skb`), not on the frame
    // that injected it. This latch carries it across that one frame.
    bool key_press_pending_ = false;
    // [experiment] The `Gc` pump frame (JS `Bg.ia` -> `Bx` + `Gnb` -> `Rwa`/
    // `EZa` -> `dxa`/`DK`): rebuilds the KeyPressed bucket, picks the
    // max-`priority` group with one uniform `uf.sja` draw and STORES it
    // (`Ml.animation`); the caller starts it only when the fighter is idle
    // (`Bnb` gates on `!Pe`). Returns "" when nothing is stored/ready.
    std::string gc_frame(const AiFightState& st);
    bool ykeys_bypass_get() const { return ykeys_bypass_; }
    void set_ykeys_bypass(bool v) { ykeys_bypass_ = v; }
    bool* ykeys_bypass_ptr() { return &ykeys_bypass_; }
    const std::string& gc_stored() const { return gc_stored_; }
    void gc_clear() { gc_stored_.clear(); }
    // JS `wd.ctb(!0)` (L20376-20380, reached from `swb`->`Eaa(!0)` L16637):
    // `if (this.sN = a) { this.Kl.reset(); this.Mka(0); }` — arming the `hJa`
    // countdown (`tG`) at the ROUND boundary (`Z2` L21617 first sets `tG=-1`).
    // The port's `tG_` starts at -1 and is otherwise only armed by the
    // opponent-animation arm, so without this the enemy would never make its
    // first decision. Called by `FightController::enter_start_stance` (JS `swb`).
    void begin_round() { tG_ = 0; }
    // The tactic's `type` (JS `Md.getType` L642): 0=Normal, 1=Random,
    // 2=Tabular. `wd.Anb` (L499) dispatches on it: `type==1` -> `hJa`
    // (the Random path), `type==2` -> `Ykb` (the `de.ia` / Tabular path).
    int tactic_type() const { return tactic_ != nullptr ? tactic_->type : 0; }
    // Seeds the owned DaPrng (JS `Da.IT`/`L.web` L67-68: `pg=new Rk(seed)`).
    // Without an explicit roll01 override, ALL draws (QJa, dqb, jL, slots)
    // come from this stream in JS call order.
    void set_seed(std::uint32_t seed) { prng_.seed(seed); }
    // Points the controller at the fight's shared `Da.pg` (the JS single
    // global stream). When set, EVERY draw (`next01`/`next_range` —
    // QJa/gfa/aea/dqb/jL/slots/XW) is served from it, so the AI and the
    // fight's crit rolls advance ONE stream exactly like the JS.
    void set_da_pg(sf2::scene::DaPrng* pg) { da_pg_ = pg; }
    // The `NoDecision` lists (JS `P.osa`/`P.psa`, loaded from
    // tactic_settings.xml `<NoDecision><Intervals>/<Moves>`) — the `hcb`
    // gate (L598-599). Empty vectors fall back to the shipped values.
    void set_no_decision(std::vector<std::string> intervals,
                         std::vector<std::string> moves);
    // `<IgnoredEnemyAnimations>` (JS `P.Xoa`) / `<RandomizingEnemyAnimation>`
    // (JS `P.Vsa`) — the two global animation-name lists.
    void set_ignored_enemy_animations(std::vector<std::string> names) {
        ignored_enemy_anims_ = std::move(names);
    }
    void set_randomizing_enemy_animation(std::vector<std::string> names) {
        randomizing_enemy_anims_ = std::move(names);
    }
    // The tactic's `<Memory Strikes="f6" RoundFactor="Q4"/>` (`Md.KW`,
    // `Iu` L327938). Defaults are 10/10 (the `Iu` ctor).
    void set_memory(double half_life, double round_factor) {
        memory_half_life_ = half_life;
        memory_round_factor_ = round_factor;
    }
    double memory_half_life() const { return memory_half_life_; }
    double memory_round_factor() const { return memory_round_factor_; }

    // The candidate list from the last decision (for logging; JS `wb`).
    const std::vector<AiCandidate>& candidates() const { return wb_; }
    // The decision stage id from the last pass (JS `fk`): -1 none,
    // 0 TableAttack, 1 SafeAttack, 2 QuickAttack/Evade, 5 Cautious,
    // 6 AnimationWeights, 9 EvadeThrow, 10 TableAttack-Default, 11 = wait.
    int last_stage() const { return fk_; }
    // The facing decision (JS `b6a` L603 + `nzb` L390): the sign of
    // (enemyX - myX), or 0 when unknown.
    int facing(const AiFightState& st) const;

    // The fighter's feature state from the last decision (for logging).
    const AiFeatureState& features() const { return feat_; }

    // Probe snapshot of the last `de.Pqb` pass (`--ai-probe`). Reports which
    // branch fired (`branch`), the `fk`/`aqa` values and the JS gate operands
    // (`$x`, the enemy's `kJ`, `Ycb`/`Lbb`/`pcb`, `rua`/`caa`/`nG`).
    struct AiDebug {
        const char* branch = "none";  // which Pqb branch ran
        int fk = -1;                  // JS `fk`
        int aqa = 1;                  // JS `aqa` (dqb)
        int enemy_frame = 0;          // JS `b.kJ()` (the enemy's played frame)
        int x = 0;                    // JS `$x` (cached ResponseDelay)
        int enemy_uninterrupt_end = 0;  // JS `b.Ua.zD(!1)`
        int enemy_attack_end = 0;       // JS `b.Ua.p0(!1)`
        bool gate = false;         // `$x < kJ && !Ycb(b)`
        bool ycb = false;          // JS `de.Ycb(b)`
        bool lbb = false;          // JS `de.Lbb(b)`
        bool pcb = false;          // JS `ds.pcb(Fl)`
        bool rua = false, caa = false, nG = false;  // safe/table/cautious
        bool hcb = false;          // JS `hcb` gate
    // The three `<UseDefense>` chance curves (`dqb` operands) and the raw
    // `Da.jf()` roll that selects the `aqa` category - the AI's
    // counter/dodge/block decision, printed by the `[ai]` audit line.
    float cz = 0.0f, bda = 0.0f, tba = 0.0f;
    float dqb_roll = 0.0f;
    int hcb_reason = 0;        // 0 = passed, 1..5 = hcb refusal
    // The wait counter (`eh`) and whether this pass got past it. `eh > 1`
    // returns BEFORE the `hcb` gate, so a large `eh` is itself the reason a
    // frame shows no decision (the old `hcb=0` reading was misleading).
    int eh = 0;
    bool waited = false;
        int wb = 0;                // candidate count returned
    int ld = 0;                // `ld` size after `h2a` (`de.ld.length`)
    int vs0 = 0;               // first roulette wait (`de.vs[0]`)
    // The <QuickAttacks> slot rolls of this pass (`de.cO`: [t4, gZ, N_]).
    double slots_t4[2] = {0.0, 0.0};
    double slots_gz[2] = {0.0, 0.0};
    int slots_na[2] = {0, 0};
    bool pf = false;           // `st.phase_fight` of this pass
        // The last `Wea` (L600) target distance fed to `PBa`, with the row
        // label (`Ju.label`) and the `Mu_` term, for the before/after audit.
        float target = 0.0f;
        float mu = 0.0f;
        std::string label;
        // The raw `Wea` bone world-x, the opponent `dw()` (root world-x) and
        // the opponent `hd()` (clip mirror) that build `target`:
        //   target = hd*(wea - dw) + mu        (JS `XAa` L611-612)
        // so `my_facing*wea + mu` (the old port formula) is recoverable too.
        float wea = 0.0f;
        float dw = 0.0f;
        int hd = 1;
        // [table audit] whether `find_record` found the enemy-anim record and
        // how many of its rows passed the Hu-frame pick (`ju_frame_index>=0`).
        bool rec = false;
        int rows = 0;
        int jrows = 0;
        int fl = 0;
        int rda0 = 0;
        int huf0 = 0;
        // [AI audit] the base-slots surprise gate operands: the ExpectedWait
        // lookup result (`F6a`, L639) and the `XW` latch (`1-1/b < Da.jf()`).
        float expected_wait = 1.0f;
        bool xw = false;
        // The CautiousMovementsChance evaluated value (`Awa`) and the cached
        // QJa roll (`Bpa`), the two operands of `nG = Bpa < Awa`.
        float cm = 0.0f;
        double bpa = 0.0;
        // The QuickAttack slot fire counts (base `$E` fired / pushed moves).
        int qfired = 0;
        int qpushed = 0;
        std::string qinfo;
    };
    const AiDebug& last_debug() const { return dbg_; }

private:
    std::string weapon_;
    const TacticDef* tactic_ = nullptr;
    const std::map<std::string, MoveDef>* moves_ = nullptr;
    // Registered tactics (JS `P.wO[version][(a,b)]`).
    std::vector<TacticsFile> tactics_;
    // The `OO` tactics id for my weapon pair (JS `P.dBa` L629-630).
    std::string oo_;

    // Per-frame state (JS `de` fields).
    std::vector<AiCandidate> wb_;   // the working candidate list (`wb`)
    std::vector<AiCandidate> ld_;   // the final move list (`ld`)
    std::vector<int> vs_;           // per-candidate waits (`vs`)
    int fk_ = -1;                   // decision stage (`fk`)
    int eh_ = 1;                    // the wait counter (`eh`)
    int oC_ = 0;                    // the interval-wait state (`oC`)
    bool pH_ = false;               // `pH` — the "watching" state
    bool F8_ = false;               // `F8` — the interval-wait state
    bool mW_ = false;               // `mW` — the "re-evaluate after wait" flag
    bool XW_ = false;               // `XW` — the surprise/random flag
    bool IB_ = false;               // `IB` — the "enemy throws" flag
    bool Ao_ = false;               // `Ao` — the frame-step flag
    int Fl_ = 0;                    // `Fl` — my animation frame (physics)
    int q7_ = 0;                    // `q7` — enemy animation frame
    double Mu_ = 0.0;               // `Mu` — DistanceError draw (yea, L640-641, untruncated)
    int lN_ = 0;                    // `lN` — FrameError draw (j0|0, L640-641)
    // QJa roll cache (JS `QJa` L594-595, refreshed on enemy move change by
    // `jwb` L596-597): a discarded `Da.jf()` + five cached rolls, compared
    // against per-pass evaluated curves in `ia` L593-594 (`rua=tua<qPa` etc.).
    double tua_ = 0.0, dua_ = 0.0, bpa_ = 0.0, rqa_ = 0.0, oqa_ = 0.0;
    int x_ = 0;                     // `$x` — ResponseDelay cache (`gfa+1`, set in jwb)
    int aea_ = 0;                   // last EnemyResponseDelay draw (`Aea`, per XAa call)
    std::string last_enemy_anim_;   // enemy-move-change detector (anim-name proxy)
    const MoveDef* last_enemy_move_ = nullptr;  // JS `jwb` move-start detector
    bool qja_done_ = false;
    mutable DaPrng prng_;           // owned stream (JS `Da.pg`)
    int aqa_ = 1;                   // `aqa` — the distance category (dqb)    // The chance curves' evaluated scores (JS `CZ/bda/tba` from dqb).
    int CZ_ = 0, bda_ = 0, tba_ = 0;
    float CZ_f_ = 0.0f, bda_f_ = 0.0f, tba_f_ = 0.0f;
    // One `Gl` slot-roll state (JS `Gl` g="E4"): the rolled threshold `t4`,
    // the evaluated chance `gZ` and the fire latch `N_`. `cO` (the quick
    // `$E` list) and `hN` (the evade `nD` list) are the raw `Gl` lists
    // (`de.cO`/`de.hN`, L590; sized by `csb`/`Zqb` L618-619).
    struct SlotRoll {
        double t4 = 0.0;   // `Gl.t4` — one `Da.jf()` per slot per pass
        float gz = 0.0f;   // `Gl.gZ` — the slot's chance curve `Gb(feat)`
        bool na = false;   // `Gl.N_` — `t4 < gZ`
    };
    std::vector<SlotRoll> quick_rolls_;  // JS `de.cO`
    std::vector<SlotRoll> evade_rolls_;  // JS `de.hN`

    // The per-frame feature state (JS `Ue` + `mQ`).
    AiFeatureState feat_;
    // Probe snapshot (see `AiDebug`).
    mutable AiDebug dbg_;  // hcb (const) records its refusal reason

    // --- helpers (JS de methods) ---
    // The JS `Da` stream selection (L2352): `Da.jf()` = the shared `Da.pg`
    // when the fight installed it, else the owned DaPrng, else an injected
    // U[0,1) override (the ai_demo's mt19937 — the documented non-exact
    // path). `next01` = `Da.jf()`, `next_range(a,b)` = `Da.pg.dT(a,b)`.
    double next01() const {
        if (da_pg_ != nullptr) return da_pg_->jf();
        if (roll01_fn_) return roll01_fn_();
        return prng_.jf();
    }
    double next_range(double a, double b) const {
        if (da_pg_ != nullptr) return da_pg_->dT(a, b);
        if (roll01_fn_) return a + roll01_fn_() * (b - a);
        return prng_.dT(a, b);
    }
    // The `float` view of `next01` for the condition/roulette call sites.
    float roll01() const { return static_cast<float>(next01()); }
    std::function<float()> roll01_fn_;

    // The shared `Da.pg` pointer (null = owned/injected stream).
    sf2::scene::DaPrng* da_pg_ = nullptr;
    // The `NoDecision` lists (`P.osa`/`P.psa`); the shipped defaults.
    std::vector<std::string> no_decision_intervals_{"Uninterrupt",
                                                    "SemiUninterrupt"};
    std::vector<std::string> no_decision_moves_{"Physical"};
    // `<UnexpectedMoves>` (JS `P.mua` = `P.T$a()`); read by `de.icb` (L598)
    // from `de.iwb` (L596). Shipped defaults; overwritten by the parse.
    std::vector<std::string> unexpected_moves_{"Physical", "Hit", "ThrowFall"};
    // MY OWN move pointer from the previous frame — the animation-START event
    // proxy for `de.iwb` (L596, invoked from `wd.mwb` L527 `x3`), the mirror
    // of the enemy `last_enemy_move_` used for `jwb`.
    const MoveDef* last_my_move_ = nullptr;
    // `<IgnoredEnemyAnimations>` (JS `P.Xoa`) / `<RandomizingEnemyAnimation>`
    // (JS `P.Vsa`); empty in the shipped settings.
    std::vector<std::string> ignored_enemy_anims_;
    std::vector<std::string> randomizing_enemy_anims_;
    // `<Memory Strikes>` half-life + `<Memory RoundFactor>` (JS `Iu`).
    double memory_half_life_ = 10.0;
    double memory_round_factor_ = 10.0;

    // Builds `feat_` from the fight state (JS `mQ` L620).
    void mq(const AiFightState& st);
    // The distance category (JS `dqb` L600): 1 = far, 2 = CounterAttack
    // range, 3 = Dodge range, 4 = Block range.
    int dqb(const AiFightState& st);
    // Finds the tactics table record whose weapon matches mine AND whose
    // anim matches the enemy's current animation (JS: the Il record whose
    // `Tfa` == `OO` inside `ds.Z0()[table_index]`). `table_index` is the JS
    // table: 0 = attack (XAa), 1 = safe (Q6a), 2 = throw (Gea).
    const TacticRecord* find_record(const std::string& key_anim,
                                    int table_index) const;
    // The facing (JS `b6a` L603).
    int b6a(const AiFightState& st) const;
    // JS `t0` (L618): `a.oa.Fe().ma.x < b.oa.Fe().ma.x ? 1 : -1` minus the
    // null guard — the pivot-x order of the two fighters (MY x vs enemy x),
    // used as `Ic`'s facing sign.
    int t0(const AiFightState& st) const;
    // JS `Wea` (L600): `b.da.Ic(label, t0(me, foe)).ma.x` — MY fighter's
    // named-bone world x, or `Fighter::kNoBoneX` (`3.4028234663852886E38`).
    float wea(const AiFightState& st, const std::string& label) const;
    // JS `de.oxb` (L618): `d=a.zD(!0); d<0&&(d=0);
    //   a=b.oa.Ic("NPivot").ma.x + this.t0(b,c)*a.aU.xea(d,"NPivot");
    //   c=b.da.zu; return !(a<b.da.yu || c<a)` with b = `this.model` (ME).
    // The candidate move's NPivot sub-frame displacement (at its Uninterrupt
    // end) must keep MY NPivot inside MY arena walls. `c` = the opponent
    // (`a.Kf()`; the port passes the fight state's facing via `t0`).
    bool oxb(const MoveDef& cand, const AiFightState& st) const;
    // JS `de.bma` (L618): `this.oxb(a,b,c.Kf())` — the `XAa`/`Gea` candidate
    // filter (the move's displaced pivot must stay in the arena).
    bool bma(const MoveDef& cand, const AiFightState& st) const;
    // Whether the fighter is "watching" (JS `hcb` L598-599): no active
    // NoDecision intervals/moves and not in a NoDecision enemy anim.
    bool hcb(const AiFightState& st) const;
    // JS `de.mcb` (L596-597): true when any `<IgnoredEnemyAnimations>` name is
    // carried by the move (JS `jc.$k` = the move's own name or an inherited
    // template tag).
    bool mcb(const MoveDef& m) const;
    // JS `ia` L593: the move is a child of a `<RandomizingEnemyAnimation>`
    // group (`P.y$a()`), i.e. one of the group's moves.
    bool in_randomizing_group(const MoveDef& m) const;
    // The unconditional-move check (JS `Pqb` L604): returns >0 when a
    // move must start this frame.
    int pqb(const AiFightState& st);
    // Fills `wb_` from the safe-attack table (JS `YAa` L608 + `Q6a`
    // L609-610).
    int yaa(const AiFightState& st);
    // Fills `wb_` from the attack table (JS `XAa` L611-612).
    int xaa(const AiFightState& st);
    // Fills `wb_` from the throw table (JS `Gea` L613-616).
    int gea(const AiFightState& st, int variant);
    // The per-slot QuickAttack/Evade evaluate (JS `bqb` L642 + `Nwa` L603):
    // pick the highest-priority slot whose conditions pass, resolve its
    // animation names to moves and append them to `wb_` (dedup, wait 0).
    // NOTE (JS-STRICT): `Nwa` does NOT roll a chance — the chance gate lives
    // in `bsb`/`Yqb` (`t4 < gZ`) and is consumed by `Pqb` L606.
    int nwa(const std::vector<AiAnimSlot>& slots, const std::string& anim);
    // JS `bqb` (L642): the highest-priority slot whose conditions all pass,
    // or null (`b!=null&&b.priority>d.priority||(b=d)` — strict `>`, so on
    // equal priority the LAST slot wins).
    const AiAnimSlot* bqb(const std::vector<AiAnimSlot>& slots,
                          const std::string& anim) const;
    // JS `csb`/`Zqb` (L618-619): roll each base QuickAttack (`$E`) /
    // Evade (`nD`) slot's `t4` with `Da.jf()`.
    void roll_slots();
    // JS `bsb`/`Yqb` (L619): evaluate each slot's chance curve (`gZ`) and
    // set `N_ = t4 < gZ`.
    void eval_slots();
    // JS `Pqb` L606 (the `else` path): push EVERY V1-valid move of each
    // FIRING base QuickAttack slot, with wait `$I()` (the move's Strict
    // end); `fk=6` when anything was pushed.
    int quick_slots(const AiFightState& st);
    // JS `Pqb` L606: set `IB_` when a firing Evade (`nD`) slot resolves to a
    // move the opponent could start (`a.nf.V1`; the port uses its own V1 as
    // the documented proxy — both fighters share the move table).
    void evade_ib(const AiFightState& st);
    // JS `h2a` (L608): split `wb_` into `ld_` (animations) / `vs_` (waits).
    void h2a();
    // JS `k_a` (L603): find the `<PlayerAnimation>` conditional entry whose
    // name matches MY current move and run `Nwa` on its `<Reactions>` slots.
    int ka(const AiFightState& st);
    // [experiment] JS `Ykb` -> `Okb` -> `Gc` (L20643/L20887/L28330): after the
    // roulette picks a move, its `<Keys>` combo is "pressed" and the Gc pump
    // re-evaluates every own move bound to those keys (`Su.dea(2)`), keeps the
    // highest-priority group (`Aua`) and picks uniformly (`uf.sja`). That is
    // where the JS attacks come from - `de.ld` only carries the Steps.
    std::string gc_attack(const AiFightState& st, const std::string& picked);
    std::string gc_stored_;
    float dk_f_r_ = -1.0f;  // this frame's DK f-draw value (best-pick reuse)
    // [experiment] The `Gc` PUMP: JS `Ykb` -> `Okb` (L20643/L20887) fires when
    // `de.ia` starts a move; the next `Gc.ia` (L28299) rebuilds the KeyPressed
    // candidates and may start a different move (`Pkb`). Armed by `iwb_event`
    // when a move starts, consumed once per start.
    bool gc_pump_armed_ = false;
    // The dodge candidate list (JS `VAa` L617).
    void vaa(const AiFightState& st, int variant);
    // The weighted roulette pick (JS `Md.jL` L640).
    int pick(const std::vector<AiCandidate>& cands) const;
    // JS `Md.iCa` (L640): the `<AnimationWeights>` weight of one candidate
    // animation name — the first entry whose key the move's name / template
    // chain / animation names match (`jc.$k`), or 0 when none matches.
    float anim_weight(const std::string& anim) const;
    // Diagnostic (`SF2_TRACE_RANDOM=1`): the last `pick` draw — the raw
    // `Da.pg.s4(sum)` value and the weight sum, so the port's `Md.jL`
    // roulette (candidate list + weights + roll + pick) can be compared with
    // the JS `Gc.jL` trace. Written on every `pick`; read only by the trace.
    mutable float last_pick_roll_ = 0.0f;
    mutable float last_pick_sum_ = 0.0f;
    // Filter the candidate list by the V1 move test (JS `ABa` L600).
    void filter_by_v1(std::vector<AiCandidate>& cands,
                      const AiFightState& st) const;
    // Tests one candidate move (JS `V1` L601-602). `why` (diagnostic,
    // `SF2_TRACE_RANDOM=1`) receives the failing stage name. `mirror_filter`
    // selects the `$Q` sibling gate (L25314-25324): the Tabular path
    // (`ABa` -> `V1`) applies it, the Random path (`Gc.EZa` + `Gc.Pkb`'s
    // `M7.Wcb`) does NOT (see `update_random`).
    // `mode`: 0 = the whole `de.V1` (own move + `<Conditions>` + `$Q` +
    // `<Tactics>`), 1 = the `Gc.EZa` bucket test (own move + `<Conditions>`
    // ONLY - L28550 `f.Yz`), 2 = the `Gc.Pkb` tactics test (L28471
    // `f.animation.nw(.., va.Ts, ..)`).
    bool v1(const MoveDef& m, const AiFightState& st,
            std::string* why = nullptr, bool mirror_filter = true,
            int mode = 0) const;
    // The `fCa` body-part cautious check (JS `fCa` L599-600).
    bool fca(const AiFightState& st, int variant) const;
    // Rebuilds the QJa roll cache (JS `QJa` L594-595): five `Da.jf()`
    // draws + `Mu`/`lN` (yea/j0) + `$x` (gfa). Called on enemy move
    // change (JS `jwb` L596-597, routed by `mwb`; the port detects the
    // change by enemy anim name — documented proxy).
    void qja(const AiFightState& st);
    // JS `wd.mwb` (L21867) -> `de.jwb` (L25007): the OPPONENT's animation-start
    // MODEL EVENT. Rebuilds the QJa cache (6 `Da.jf()` + `Mu`/`lN`) and, unless
    // the move is in `<IgnoredEnemyAnimations>`, the `$x` ResponseDelay draw.
    // NOT phase-gated (`wd.Anb` L499 gates only the decision dispatch), so it
    // runs in every phase — including the round intro.
    void jwb_event(const AiFightState& st);
    // JS `wd.mwb` (L21867) -> `de.iwb` (L24994): the sibling MODEL EVENT on MY
    // side — MY move start (`this.da.Ua` passed by `wd.x3` L20996) sets `cs`
    // and resets the decision wait `eh=1` when the move is in
    // `<UnexpectedMoves>`. Draw-free; also not phase-gated.
    void iwb_event(const AiFightState& st);
    // JS `de.gfa` (L597: `Gc.gfa(a)+1`, `G` = `Md.I0(z$)` L640-643).
    int gfa_draw() const;
    // JS `de.Aea` (L597: `Gc.Aea(a)`, `Md.I0(v8)` L640-643, truncated).
    int aea_draw() const;
    // JS `de.j0` (L592 + L640-641: `Gc.j0(a)` = `Md.I0(lN.first.Gb(a),
    // lN.second.Gb(a))|0`) — the per-frame `<FrameError>` draw added to `Fl`,
    // evaluated on the `Uu` snapshot (`mq`, NOT the `QJa` `zk`). One `jf()`
    // (= two `B0()` words) on the shared `Da.pg`; no draw when the enemy is
    // not playing (`b.Pe == false` -> `Fl == -1`).
    int j0_draw() const;

    // JS `wd.hJa` (L500) - the Random-tactic decision (`Anb` L499
    // `a.type==1`). Sets `Vb.data=null` and calls `ca.Vgb` -> `Gc.Vkb`
    // (`Ih(2,a,!0)`), which makes the fighter's `Gc.EZa` candidates carry
    // `eb=true` so the per-frame `Gc.DK(c=false)` tail calls `Pkb` (the
    // tactic roulette) instead of the uniform key tail. Returns the chosen
    // move name, or "" for no decision. `hJa`'s `tG`/`wN` countdown is
    // modelled here (`tG_`/`wN_`), reset when the fighter starts a move or
    // goes idle (`wd.x3` -> `Mka(0)`).
    std::string update_random(const AiFightState& st,
                              bool from_key_press = false);
    std::string pkb_from(const AiFightState& st,
                         std::vector<const MoveDef*> cands,
                         bool from_key_press);
    // JS `dsb` (L600) -> `hJa(false)` -> `Vgb` -> `Gc.Ih(2, model, true)`:
    // the watch injects a synthetic `<KeyPressed/>` that the NEXT `Gc.DK`
    // pass sees as an `eb=true` bucket (the `Pkb` roulette).
    bool key_press_next_ = false;
    // JS `jc.jJ` (L697) + `vm.ccb` (L749): the first `<Keys>` condition's
    // key-combo signature (`vm.xn`) of a move's condition tree, used by
    // `Pkb`'s tail to group the mirror/direction variants of the roulette
    // pick before the final `Aua` max-priority pick.
    static std::string keys_signature(const MoveDef& m);
    // `tG`/`wN` (JS `wd.tG`/`wd.wN`, L491/L500) for the `hJa` countdown.
    // JS-exact arming (re-derived this wave), three independent arms:
    //   (a) OPPONENT-arm — `wd.x3` (L20990) is the `wd` handler of the MODEL's
    //       `EStartAnimationEvent` (`Te.x3` L23097 -> `gh("EStartAnimation…")`,
    //       fired from `Te.Skb` L23058): on MY animation start it does
    //       `a=this.jb; a.mwb(this.da.Ua); a.Mka(0)` (L20994-20997), i.e. it
    //       arms the OPPONENT's `tG` (`Mka(a){this.tG=a}` L21331). So MY `tG`
    //       is armed when the OPPONENT starts an animation.
    //   (b) SELF `fIa` arm — `wd.fIa` (L21016) is the `EStopIntervalEvent`
    //       handler: when MY stopped interval name is in the `<Random>
    //       <Intervals>` set (`v.u4.ncb(a.name)`, tactic_settings.xml L366-369 =
    //       {Uninterrupt, SelfUninterrupt}) it sets `this.tG = 0` (again). So MY
    //       `tG` is re-armed when MY `Uninterrupt`/`SelfUninterrupt` window ENDS.
    //   (c) Round-start arm — `ctb(true)` (L20376, via `swb`->`Eaa(!0)` L16637)
    //       does `Mka(0)`; `Z2` (L21617) resets it to -1 first.
    // The port previously armed on MY OWN move change (the reverse of (a)), so
    // the enemy re-decided the frame after each of its OWN move starts — the
    // reported ~95% DOUBLE attack (`started` step 2 per cycle). All three arms
    // above are now modelled; the prior "opponent-arm only" attempt was passive
    // because it omitted (b)/(c) (with the `--enemy-move-probe` statue player
    // never starting a move, (a) alone never fires again after the first pick).
    int tG_ = -1;
    bool wN_ = false;
    bool drew_this_frame_ = false;
    const MoveDef* last_random_opp_move_ = nullptr;
    std::string last_random_opp_anim_;
    // The `Te.Skb` clip-start serial seen last frame (the `wd.x3`/`mwb` arm).
    int last_random_opp_clip_ = 0;
    int last_enemy_clip_ = 0;  // `jwb_event`'s `Skb` serial
    // `fIa`-arm edge state: was an `Uninterrupt`/`SelfUninterrupt` interval
    // active on the previous frame (so its STOP is detected this frame).
    bool my_uninterrupt_prev_ = false;
    bool my_selfuninterrupt_prev_ = false;
    // `Math.random` analog for the `Pkb` tail's uniform pick (`uf.sja`).
    std::function<float()> math_random_fn_;
    float math_roll() const {
        if (math_random_fn_) return math_random_fn_();
        return roll01();
    }
    // [Gc pump] `Ek.gm` toggle target for the pump's Yz evals: `gc_frame`
    // sets it per candidate (false only for type-2-matched candidates,
    // JS `EZa` L21102/21115); the fight's `full_conditions` reads it
    // through the owning controller.
    bool ykeys_bypass_ = true;
};

} // namespace sf2::scene
