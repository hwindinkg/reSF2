#pragma once

// The shell screens — Dojo, Map, Fight, Results, Shop, Profile (tabbed),
// Settings (minimal overlay).
//
// JS study (the per-screen wire-spec is reference/PORT_AUDIT_UI.md):
//   - Dojo (screen 3, `Tf` L1969-1972): the HOME base — the screen the
//     ORIGINAL boots into (Preloader -> Loader -> Dojo). It runs the
//     `FightNone` ModelViewer (the idle stance figure at the location's
//     ModelsViewer spawn) over the dojo location layer stack, with the
//     shared `za` top chrome. There is NO FIGHT button / punchbag / gear on
//     the JS hub (those were native inventions — PORT_AUDIT_UI §2.2).
//   - Top chrome (`za` L1972-1984): the persistent shell chrome mounted on
//     every shell screen via `ma.D1()` (L1831): a full-width `topPanel`
//     (misc id 260) at min(H*0.13,100), three widgets `wr`/`xr`/`yr`
//     (level/energy/money) centred in a row, and a VERTICAL column of five
//     `Le` nav buttons (menu id 262): Dojo/Map/Shop/Profile/Settings.
//     There is NO JS GeneralMenu screen — screen 8 does not exist in this
//     build (`dJ()` returns 0/3/4/5/6/7 only); the shell home is the Dojo.
//   - Map (screen 5, Ya L2124-2132): the battle-node screen. The backdrop is
//     `map<N>` where N = parseInt(FileName.split(".")[1]) - 1 (JS `qe.W0a`
//     L2143; res/map/partN json, the mapN frame is 2046x854). The battle
//     nodes come from stages.xml <Zone>/<Battle> with X/Y positions
//     (qe.X0a L2144: x = battle.x*uM + bg.w/2, y = -battle.y*uM + bg.h/2,
//     then -50; uM = 1.5003663003663004, JS L2488). Clicking a node starts a
//     fight.
//   - The battle-node button art is per node (JS `Qr` L2092-2095):
//     BattleBtn{Base|Active|Lock|LockActive|Pressed}/<prefix><Icon>, prefix
//     base_/active_/locked_/locked_active_/pressed_ (`Lc.*` L2482), Icon the
//     Battle Icon attr (default "training", L205).
//     There is NO zone tab strip and no BRACKET button in the JS map
//     (PORT_AUDIT_UI §2.3/§2.4): zone nav is the `Ur`/`Vr` zone strip + the
//     `Rr` info panel / `Xr` status pip list — all PORTED (`draw_map_info_panel`
//     draws the `Xr` pips + the `Rr` body; `MapScreen::update_impl` hit-tests
//     the `Ur` dots). The only remaining `Vr` part is the animated strip
//     SCROLL (the `dA.x` slide); the port snaps the selection.
//
// The misc/menu/controller/fight-ui atlases are KTX ASTC — the data layer
// CPU-decodes them (core/data/ktx.cpp) and App::init registers their frames,
// so the `za` chrome art resolves. A flat fallback still covers a real
// per-frame miss (never a silent blank).

#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "app/fight_assets.hpp"
#include "scene/modes.hpp"
#include "scene/magic_effects.hpp"
#include "app/act_player.hpp"
#include "app/item_catalog.hpp"
#include "app/save_system.hpp"
#include "app/screen_manager.hpp"

namespace sf2::data {
struct anim_clip;
} // namespace sf2::data
namespace sf2::scene {
class FightController;
class Fighter;
class LocationScene;
} // namespace sf2::scene

namespace sf2::app {

// Defined in app/quest_engine.hpp; only the pointer is stored in this header.
struct EngineDialog;

// The on-screen gamepad's per-screen interaction state (JS `ze` joystick +
// `fu` attack buttons). ONE instance per screen that shows the pad; the
// shared `update_pad_input` in screens.cpp turns pointer events into
// `FightController::player_input` edges for both the fight and the dojo.
struct PadInputState {
    bool joy_grabbed = false;   // a pointer owns the joystick
    float joy_knob_x = 0.0f;    // knob offset from center (view px)
    float joy_knob_y = 0.0f;
    int joy_sector = 0;         // the active movement key 1-8 (0 = neutral)
    bool btn_punch_down = false;
    bool btn_kick_down = false;
    bool btn_ranged_down = false;  // JS `fu.di` (slot 11)
    bool btn_magic_down = false;   // JS `fu.Eg` (slot 12)
};

// The keyboard's directional state (JS `gu` keyboard + `Za.bbb` bindings).
// `phys` holds the four logical movement directions, each with TWO physical
// slots (primary WASD / desktop arrow alias): 0=up(W/Up), 1=forward(D/Right),
// 2=down(S/Down), 3=back(A/Left). The JS binds DIAGONAL key-pairs BEFORE the
// cardinals (`bbb()` `De(2,0,key(1),key(3))` ... before `De(1,0,key(1))`), so
// W+D selects up_forward(2), not up(1)+forward(3). ONE instance per screen
// that owns a fight controller (the fight and the Dojo `FightNone` viewer).
struct KeyInputState {
    bool phys[8] = {};  // [dir*2 + alias] held
    int sector = 0;     // last movement control emitted (1-8, 0 = neutral)
};

// Routes a raw gamepad button edge (JS `rf`/`hu`) to the screen that owns a
// `Za` pad — the fight and the dojo hub. No-op on every other screen (the JS
// `Za.F()` is only live in those). Defined in screens.cpp.
void route_gamepad_input(Screen& top, int index, bool down);

// Routes a JS `fb` debug/cheat key edge (the `Gz` code + Ctrl) to the screen
// that decodes it (the fight). No-op elsewhere. Defined in screens.cpp.
// --- [dev panel] key `5`: the tester's cheat panel -------------------------
// Toggled by the digit key 5 (any screen). While open it consumes the pointer
// and draws over everything: save edits (money/rubies/level/energy), battle
// unlock/lock, forced shock per side, a granted enchantment and the
// tutorial/quest reset. Declared here because the drawing uses the shell's
// label/plate primitives.
bool dev_panel_is_open();
// [probe] Run one panel row by index (the --dev-run harness needs to measure
// the cheat actions without a mouse). Returns false when the index is out of
// range.
bool dev_panel_run_row(App& app, int index);
int dev_panel_row_count();void dev_panel_toggle();
bool dev_panel_consume(App& app);
void dev_panel_draw(App& app, sf2::render::Renderer& ren);

void route_debug_key(Screen& top, int js_code, bool ctrl, bool down);

// The dojo — the home screen (native Dojo screen 3, JS `Tf`). The screen
// the game boots into: the dojo location layer stack + the `FightNone`
// ModelViewer (player idle + Punchbag enemy) + the shared `za` top chrome
// (nav column). The FIGHT button, the hand-drawn bag and the gear were
// native inventions (PORT_AUDIT_UI §2.2, §4); the Punchbag dummy is instead
// the viewer's real enemy model (`merged_bag`, DOJO_BG_STATIC §1/§6).
class DojoScreen : public Screen {
public:
    explicit DojoScreen(ScreenManager& mgr);

    ScreenId id() const override { return kScreenDojo; }
    // JS `Tf.QQ(a)` L63640: `return a instanceof Rg ? 1 : 0` - the one-second
    // Dojo enter delay when leaving the boot Preloader.
    float transition_qq(const Screen* old) const override {
        return (old != nullptr && old->id() == kScreenPreloader) ? 1.0f : 0.0f;
    }

    void update_impl(float dt) override;
    void render_impl(App& app) override;

    // Keyboard -> the hub's own controller. The dojo is a real `FightNone`
    // fight (JS `Tf` L1971 `this.Ig=v.m1a(a)`), so a key edge must reach it
    // through the SAME `player_input` path the drawn pad uses. Without this
    // override the base `Screen::on_key` swallowed every key and only the
    // on-screen pad worked.
    void on_key(int glfw_key, bool down) override;

    // The real gamepad source (JS `Za.gamepad` -> `hu`) routed by
    // `App::poll_input`. Same control path as the keyboard (`player_input`).
    void on_gamepad_input(int index, bool down);

    // The desktop key-alias gate (arrows/Space) - the SAME flag every other
    // screen uses (`Af.oUa` L2472 binds only the ten JS keys; the arrows/Space
    // are a deliberate desktop affordance, ON by default).
    void set_desktop_key_aliases(bool on) { desktop_key_aliases_ = on; }
    bool desktop_key_aliases() const { return desktop_key_aliases_; }

    // --- test/replay hooks (`--input-tape` dojo pad evidence) --------------
    // The hub's `FightNone` controller state. Null-safe: false/""/0 until the
    // controller exists.
    bool dojo_fight_ready() const;
    std::string dojo_player_move() const;
    float dojo_player_x() const;
    float dojo_player_y() const;
    int dojo_fight_frame() const;
    // The hub player's clip frame (JS `Te.M0()`). The pad-punch probe uses it
    // to prove the punch lands OUTSIDE the running move's `Uninterrupt`
    // interval (FrontFlip 4..23, moves.xml) before it asserts the punch move.
    int dojo_player_move_frame() const;
    // The last control the hub's keyboard produced (0 = unbound/swallowed);
    // the dojo keyboard-parity evidence (JS `Za.bbb` diagonal pairs).
    int dojo_last_key_type() const;

private:
    bool money_logged_ = false;

    // --- Dojo aliveness (JS `Tf` L1969-1972: the hub runs the `FightNone`
    // battle through a REAL `ca` — `this.Ig=v.m1a(a)`, `aa(): this.YL(Ig,a)`
    // steps it every frame) -------------------------------------------------
    // The hub's fight is built like any battle (`ca.ggb` L383): the player
    // from the save's gear, the enemy = the zone's first `FightNone` warrior
    // — the Punchbag training bag (`NotAI=1 NotAnimation=1`, stages.xml
    // L12-16 -> `merged_bag` bind pose). It is put straight into phase 2
    // (`xF(2)`, JS `kg` L387) with NO round flow (no ROUND/FIGHT plate, no
    // timer, no KO). The drawn gamepad feeds it through the SAME
    // `player_input` path the fight uses. Built lazily; null-safe when assets
    // are missing (headless).
    std::unique_ptr<sf2::scene::FightController> dojo_fight_;
    bool dojo_fight_tried_ = false;
    bool dojo_fight_ok_ = false;
    PadInputState dojo_pad_;  // the shared on-screen gamepad interaction state
    // The real gamepad source (JS `hu`) for the hub, same bindings as the fight.
    std::set<int> dojo_pad_held_;
    int dojo_pad_sector_ = 0;
    bool dojo_pad_btn_down_[16] = {};
    void evaluate_dojo_gamepad();
    KeyInputState dojo_keys_;  // the hub's keyboard directional state (JS `gu`)
    // The desktop key-alias gate (arrows/Space), the SAME flag every other
    // screen uses (ON by default; see `set_desktop_key_aliases` above). The
    // hub previously passed `aliases=true` unconditionally and ignored it.
    bool desktop_key_aliases_ = true;
    int dojo_last_key_type_ = 0;
    // Builds `dojo_fight_` at the current dojo location (JS `Tf.init` L1971).
    void build_dojo_fight(App& app);
    // Tutorial quest banner state (quest_panel.hpp; derived read-only from
    // the save's Tutorial field + the last Training result).
    std::string tutorial_ = "MOVE";
    std::string story_step_;  // _$StoryTutorialStep (landed save API, L105)
    std::string map_focus_;   // save MapFocus/ys (landed; feeds boss_focus)
    std::vector<std::string> battles_;  // save Battles/iF (landed; WDa/wins)
    int level_ = 1;
    int quest_logged_ = -1;
    bool training_won_ = false;
    std::int64_t seen_money_ = -1;  // last logged money (snapshot change detection)

    // --- Fresh-profile tutorial (JS `StoryTutorialWelcome` chain) ----------
    // The approved `fresh/tutorial-from-0` boot. The beats are NOT hand-coded:
    // the app-layer QuestEngine loads the shipped
    // `quest_extensions/tutorial_quests.xml` and queues the `He` dialogs
    // (`Notification` move/punchbag + the `Regular` characterSensei
    // training-fight modal); the shared modal layer (screens.cpp
    // `quest_modal_consume`) displays them, and the modal's FIGHT button runs
    // the dialog's deferred `Fight Name="Punchbag|Bosses|1"` action here.
    // `launch_quest_fight` resolves the triple through stages.xml (the same
    // `load_zone_map`/`battle_rewards` path the Map uses) and pushes the real
    // tutorial battle (bamboo_grove, 2 x 99 s rounds).
    void launch_quest_fight(const std::string& triple);
};

// JS-exact battle reward (`dl.$L` L730889 -> `tt.bm` L116924): the LAST
// `<Reward>` of the zone-scoped Nth `<Fight>`, resolved at `level` (`p.o.bb()`).
// `bonus` = the merged `Uo` (Bonus) and `prize_base` = the merged `ph`
// (PrizeBase; JS default -1) of the same row. External bridge over the
// internal `battle_rewards` (see screens.cpp).
// `row_from_end` selects the JS `D0(c)` grant row: 0 = the LAST `<Reward>`
// (the WIN row, `c = PU+1`), 1 = the SECOND-TO-LAST (the LOSS participation
// row, `c = PU`; `PU = wi.length-2`).
void battle_rewards_probe(const std::string& battle_name, const std::string& zone_name,
                          int fight_index, int level, std::int64_t& out_money,
                          std::int64_t& out_exp, std::int64_t& out_bonus,
                          std::int64_t& out_prize_base, int row_from_end = 0);

// One boss-intro roster entry (JS `jk.init` L2062 iterates the `lD` boss
// battle list: `g.Hf` = the warrior portrait, `g.$s` = its name).
struct BossRosterEntry {
    std::string name;
    std::string image;
};

// Fidelity-tour hook (main.cpp): while on, MapScreen draws the boss-intro
// roster (`jk`, JS L2061-2065) full-screen and freezes input, so
// `--fidelity-tour` can capture `act_boss` headlessly (the JS shows `jk` at
// the start of a multi-fight boss battle; `act_boss` is the oracle matrix's
// name for that roster capture). `state` selects the frozen pose: 3/4 = the
// resting selection (`act_boss`), 1 = mid horizontal scroll-in.
bool force_boss_roster();
void set_force_boss_roster(bool on);
// [probe] the frozen roster's selected-entry offset from the canvas centre.
float boss_roster_sel_delta();
// [probe] the last armed roster's entry count (`--roster-probe` sweep).
int boss_roster_entry_count();
// The frozen `jk` pose the forced roster holds (3/4 = `act_boss`, 1 = mid
// scroll-in for the extra capture step).
void set_force_boss_state(int state);
int force_boss_state();

// JS `jk` (L2061-2065) — the boss-intro OPPONENT SCROLL. `ai.aa` case 0
// (L2007) runs `lca(this.TF.lD, this.TF.uP, this.TF.Y1)` when the boss battle
// has more than one `<Fight>`: `this.Ws = this.Qo(jk); this.Ws.init(a,b,c,…)`
// (L2009), and the scroll's `qd` signal (state 4) -> `ngb()` -> `tx()` (the
// `ik` VS intro). Five states, all driven by the `ed(t)` ease:
//   0 `scrollX=Pp; bQ.node.wa(ed(.1))`                     fade-in  (0.1 s)
//   1 `scrollX = Pp + (512 - Jq[index].node.ya - Pp)*ed(e)` scroll-in
//     (`e` = 1 s when `index` is the LAST entry, else 2 s)
//   2 `time>.5`                                            hold     (0.5 s)
//   3 `ed(.5)`: the selected `la(from -> to)` (1->1.4, or 1.4->2 at the LAST
//     index) and every other entry's `Hf.node.wa(1 -> .5)`  (0.5 s)
//   4 `ed(1.5)==1` -> `this.qd.Z()` (start the fight)       (1.5 s)
// per-frame `bQ.C(this.scrollX); bQ.D(512)`; `this.yY = 4.6` (L2063) is the
// sum of the five stages (0.1+2+0.5+0.5+1.5).
struct BossRosterScroll {
    // Screen-space (1280x720) adaptation of the JS 1024-design geometry:
    // `g = h.Hf.size` = the entry art at scale 1 = 353 (the pinned 1280-space
    // canvas), so the row pitch `g*.8` = 282.4 and the selected `la(1.4)` =
    // 353*1.4 = 494 (`kSelD` 504). The JS `512` centre is the screen centre
    // 640 = `kViewW*0.5f`.
    static constexpr float kBaseD = 353.0f;
    static constexpr float kStep = 282.4f;   // `d += g*.8` pitch (L2062)
    static constexpr float kCentre = 640.0f; // the JS (512,512) canvas centre
    static constexpr float kTotal = 4.6f;    // `this.yY=4.6` (L2063)

    std::vector<BossRosterEntry> entries;
    int index = 0;
    // JS `jk.init(a,b,c,d)` L2062: `b` = `uP` = `a.index` (the battle record's
    // UNCLAMPED fight pointer). `b>e && h.completed()` marks every opponent
    // BEFORE `b` as beaten. `index` is clamped for the scroll/selection; the
    // completion marks must use the unclamped `b` (else a fully-cleared ladder
    // never strikes through its last opponent).
    int completed_count = 0;
    int state = 0;
    float time = 0.0f;
    float scroll_x = 0.0f;
    float row_alpha = 0.0f;
    float Pp = 0.0f;
    bool started = false;
    bool done = false;

    bool active() const { return started && !done; }

    // `jk.init(a,b,c,d)` L2062-2063. `idx` = `this.index = b`; `done_count` is
    // the UNCLAMPED `b` for the `b>e && h.completed()` strike-through.
    void start(std::vector<BossRosterEntry> e, int idx, int done_count = -1) {
        entries = std::move(e);
        const int n = static_cast<int>(entries.size());
        index = n == 0 ? 0 : (idx < 0 ? 0 : (idx >= n ? n - 1 : idx));
        completed_count = done_count >= 0 ? done_count : index;
        state = 0;
        time = 0.0f;
        row_alpha = 0.0f;
        done = false;
        started = true;
        // L2063: `Pp = -(Jq[last].node.ya - Jq[0].node.ya)` then
        // `-= Jq[0].Hf.size/2` and `-= Jq[last].Hf.size/2` — with the LAST
        // row's `+0.2g` shift already applied to its `node.ya` (L2068-2070).
        const float span = entry_x(n > 0 ? n - 1 : 0) - entry_x(0);
        Pp = -span - kBaseD;
        scroll_x = Pp;  // case 0: `this.scrollX = this.Pp`
    }

    // `Jq[i].node.ya` — the entry's row x (L2062 `h.node.C(d); d += g*.8`),
    // PLUS the last row's `h.C(h.ya + (g*1.4 - g)/2)` = `+0.2g` when the boss
    // flag `c` (`TF.Y1`, true for every boss battle) is set (L2067-2070).
    float entry_x(int i) const {
        const bool last = !entries.empty() &&
                          i == static_cast<int>(entries.size()) - 1;
        return static_cast<float>(i) * kStep + (last ? 0.2f * kBaseD : 0.0f);
    }

    // The drawn scale of entry `i`: the SELECTED one ramps 1->1.4 (or
    // 1.4->2.0 at the last index) in state 3 (`jk.aa` L85940-85941); every
    // OTHER entry keeps the scale `jk.init` left on it — 1.4 for the last row
    // (L2068 `h.node.la(1.4)`), 1 otherwise.
    float entry_scale(int i) const {
        if (i == index) return selected_scale();
        const bool last = !entries.empty() &&
                          i == static_cast<int>(entries.size()) - 1;
        return last ? 1.4f : 1.0f;
    }

    // `ed(t)` (L2064): the shared 0->1 ease over `t` seconds.
    static float ed(float t, float elapsed) {
        if (t <= 0.0f) return 1.0f;
        float x = elapsed / t;
        if (x < 0.0f) x = 0.0f;
        if (x > 1.0f) x = 1.0f;
        return 1.0f - (1.0f - x) * (1.0f - x);
    }
    bool is_last() const { return index >= static_cast<int>(entries.size()) - 1; }
    float stage_a() const {
        if (state < 3) return 0.0f;
        if (state > 3) return 1.0f;
        return ed(0.5f, time);
    }
    float selected_scale() const {
        const float from = is_last() ? 1.4f : 1.0f;
        const float to = is_last() ? 2.0f : 1.4f;
        return from + (to - from) * stage_a();
    }
    float other_alpha() const { return 1.0f - 0.5f * stage_a(); }

    // Advances one fixed step. Returns true on the single frame the state-4
    // ease completes (`this.qd.Z()` L2064 — start the fight).
    bool tick(float dt) {
        if (!active()) return false;
        if (dt < 0.0f) dt = 0.0f;
        time += dt;
        switch (state) {
            case 0:
                scroll_x = Pp;
                row_alpha = ed(0.1f, time);
                if (ed(0.1f, time) >= 1.0f) {
                    time = 0.0f;
                    ++state;
                }
                break;
            case 1: {
                const float e = ed(is_last() ? 1.0f : 2.0f, time);
                scroll_x = Pp + (kCentre - entry_x(index) - Pp) * e;
                if (e >= 1.0f) {
                    time = 0.0f;
                    ++state;
                }
                break;
            }
            case 2:
                if (time > 0.5f) {
                    time = 0.0f;
                    ++state;
                }
                break;
            case 3:
                if (ed(0.5f, time) >= 1.0f) {
                    time = 0.0f;
                    ++state;
                }
                break;
            case 4:
                if (ed(1.5f, time) >= 1.0f) {
                    row_alpha = 1.0f;
                    done = true;
                    return true;
                }
                break;
            default:
                break;
        }
        return false;
    }
};

// The map — native Map (screen 5).
// The `Ur` red-bulb / selected-slot blink state (`Dw`/`Mb.Gm` ZoneSwitch +
// `Ur.m4a`/`sZa`/`rZa`, JS L2112-2117). Per-instance, like the JS ctor's
// seeds (`nq=255, mq=0, aN=Mb.Gm.c_, aW=false, $V=true, O7=true`).
struct UrBlink {
    int nq = 255;    // base-dot alpha of the red zones (`sZa`)
    int mq = 0;      // `red_bulb` marker alpha (`rZa`)
    int aN = 30;     // delay counter (`aN`, seeded `c_` DelayBeforeFade)
    bool aW = false; // `nq` direction
    bool V = true;   // `$V`, `mq` direction
    bool O7 = true;  // red-fade phase (`O7`)
    bool N7 = false; // selected-pulse phase (`N7`)
};

// JS `pk` (L1112022) map challenge/fight-node plate fade cycle. `sy` = [md
// (the fight `GD()` challenge text), Lm.node (the `Wc` difficulty bar)]; `rG`
// selects the item shown at full opacity; the `Mb.challenge` hold (`yza`) +
// cross-fade (`transitionDuration`, ease-out `(1-p)^2` / ease-in `p^2`,
// `dc.Ln`/`dc.KK`) alternate it. `Fya` (`DifficultyIsFirstFrame`) seeds `rG`.
struct PkFade {
    std::string key;      // node identity the state belongs to
    int be = 1;           // `pk.Be`: 1 = hold, 2 = cross-fade
    float time = 0.0f;    // `pk.time`
    int rG = 0;           // `pk.rG` (0 = md, 1 = Lm)
    float out_op = 1.0f;  // `Aa.wa` (current item)
    float in_op = 0.0f;   // `msa.wa` (next item)
};

class MapScreen : public Screen {
public:
    explicit MapScreen(ScreenManager& mgr);
    ScreenId id() const override { return kScreenMap; }

    void update_impl(float dt) override;
    void render_impl(App& app) override;

    // The `Rr` info-panel FIGHT button centre (`tj`, JS L2099/L2102) — the
    // ONLY fight trigger on the map (a node tap only re-targets the panel).
    // The headless-loop/tour's battle-start step clicks this.
    void fight_button_center(float& x, float& y) const;

    // TEST-DRIVER QUERY (no gameplay effect): the screen-space centre of the
    // first node named `name` in the selected zone, if any. Used by the
    // `--tour-walk` harness to click a REAL map node; the node is only
    // pickable when its save record makes it visible (`recompute_node_states`
    // / JS `WDa` L256 + `Qr.lla` L2094). Pure read of the layout state.
    bool node_center(const std::string& name, float& cx, float& cy) const;

    // TEST-DRIVER HOOK (no gameplay change): run the REAL `Rr` FIGHT entry
    // (`start_battle`, JS `v.Am`) for the first node named `name` in the
    // selected zone. Used by `--energy-spend-probe` to exercise the entry-energy
    // deduction on the exact player path. Returns false when no such node.
    bool probe_start_battle(const std::string& name);

    // `Ur` zone-dot strip geometry (JS L2112-2116, `qk.layout` L2137): the
    // centre of the dot drawn for zone `zi`, or false when that zone renders
    // none (`Vr.HXa` L2123-2124). The draw AND the click hit-test both read
    // this, so the rect a player taps is exactly the rect that was painted.
    bool zone_dot_center(std::size_t zi, float& cx, float& cy) const;
    // True when the zone can be SHOWN/SWIPED TO: it carries a map backdrop
    // (`part >= 0`), is not `locked`, and renders at least one ACTIVE battle
    // (JS `Vr.HXa` L2123-2124). The dot strip, the drag-release switch and the
    // neighbour draw all use this one predicate, so the zone a player can
    // swipe to is exactly a zone that shows a dot.
    bool zone_pickable(std::size_t zi) const;
    // The zone whose painted dot covers a screen point, or -1 when the point
    // misses every dot. The dot tap reads this (so the rect tapped is the rect
    // painted) and the `SF2_MAPDOTS` probe calls it to measure the mapping.
    int zone_dot_at(float x, float y) const;
    // [probe, authorised] `SF2_TRACE_MAPDOTS=1`: log the dot strip (slot ->
    // zone name/part/locked/active battles) so item 14's "all locations at the
    // bottom" can be measured on a progressed save.
    void trace_zone_dots() const;
    // The zone the map is showing (`Vr` selection; seeded from the save's
    // CurrentZone and written back on a dot tap).
    int zone_selected() const { return zone_sel_; }

    // JS `Ya.bKa` (L2129) — the LIVE map rebuild: `this.ue.clear();
    // this.ue.sY()` re-reads every battle button from the save. The quest
    // battle-write actions call it on the live map (`Aj.S` L1109:
    // `d=Ya.get(); d!=null&&((!c&&a||c&&!a)&&d.bKa())`) so a ShowBattle/
    // SetBattleVisibility lands WITHOUT a map re-entry. Recomputes every
    // node's `active`/`visible`/`locked`/`pip_beaten`/`variant` from the
    // save, then re-targets the `Rr` panel.
    void refresh_nodes();

    struct Node {
        std::string name;
        std::string alias;     // stages.xml Alias — the JS `Qr.Bka(a.Cg)`
                               // label key (L2144; `Lc.Cg` = Alias, L1403).
        std::string type;
        std::string icon;      // Battle Icon (JS `Lc.icon`; default "training",
                               // L205) — the per-node `BattleBtn*` art suffix
        std::string title;     // stages.xml Title lang key (JS `Lc.k6` — the
                               // `Rr` info-panel title, L2103)
        std::string preview;   // stages.xml Preview, stem after the last '.'
        // JS `Rr.ZL` L87490-87491: `a = Ye.qI(a.olb)` — the Preview attr with
        // its FIRST '.' turned into '/' ("preview_bosses.lynx" ->
        // "preview_bosses/lynx"), i.e. the ATLAS FRAME (`Wu.Cb(a)`). The port
        // drew a standalone `map/images/<stem>` texture instead, a different
        // crop (the oracle's frame is 400x200 from `preview_bosses`).
        std::string preview_frame;
                               // (JS `Lc.olb` -> `Me.CT` `res/map/images/
                               // <stem>.img`, L2105/L2111)
        std::string zone;      // the stages.xml Zone Name (JS `st`)
        std::string location;  // the Battle Location (JS fight backdrop)
        // stages.xml `<Battle Description>` (JS `Lc.Sb`, the player-roster
        // parse `e=b.attributes.get("Description"); a.jla(e!=null?e:"")`,
        // offset ~99092). The `Rr` info panel's LOCKED/Fake branch renders
        // `mk(a.description)` (JS L2103) — a localization KEY (`Y.na`), e.g.
        // `battleLockedBoss2` = "Defeat Lynx to unlock this Act".
        std::string description;
        int fight_count = 0;   // <Fight> count (JS `Lc.Kz().length`, L2134):
                               // the `Xr` status pip count is this - 1 for
                               // boss types (`Xr` ctor L2134)
        int reward_money = 0;  // first <Reward Money> (the `ci`/`bi` gold icon
                               // value shown under the difficulty bar, L2133)
        // JS `il.fE` (L11410) via `il.ZA` (L11393): the CURRENT `<Fight>` is
        // replayable once `now - TimeLeft >= <Fight ReplayInterval>`. False
        // while the PERIODIC cooldown runs (the `Sr` body hides FIGHT then).
        bool fight_ready = true;
        // `Sr.aa` L89476-89489: `b = Nn - (now - TimeLeft)` = the remaining
        // replay cooldown, formatted `HH:MM:SS` (hours > 0) or `MM:SS`.
        int cooldown_left = 0;
        std::vector<std::string> warriors;  // Fight Warriors FirstNames (Xs)
        // The `<Fight Name>` per ladder slot (JS `dl.name`), in order. The
        // `Xr` pip row (L2133-2136) draws one pip per rendered fight (boss
        // types drop the last) and lights it (`indicatorOn`, `Ox.wMa(0)`)
        // when that fight's `dl.status==1` (`YL` L111266: the `il` record's
        // `CompletedCount >= <Fight Replays>`). `pip_beaten[k]` is that bit.
        std::vector<std::string> fight_names;
        // Per-`<Fight>` `Locked` attribute (JS `dl.locked`, the `il` parse
        // `a.locked=u.ka(b.attributes.get("Locked"),!1)`; `Xr` L2134
        // `c[k].locked?l.wMa(2)`), parallel to `fight_names`.
        std::vector<bool> fight_locked;
        // Per-`<Fight>` `Replays` (JS `dl.repeat`, `IIa` L195
        // `a.repeat=u.I(b.attributes.get("Replays"))`; `u.I` L... default 0) —
        // the `YL` status-1 threshold (`c.no >= a.repeat`, L220). Parallel to
        // `fight_names`.
        std::vector<int> fight_replays;
        // JS `hl.zH` (`Battle` record `ReplayCount`) rendered by `pk.wy`
        // (`pk.Rma` L1112022: `Y.na("^replays^: "+a.ffa())`, only for
        // `FightReplayable`/`FightBossesReplayable`). `ffa()` (L1414) returns
        // the battle record's `ob.zH`; 0 when no record.
        int replay_count = 0;
        std::vector<bool> pip_beaten;
        float x = 0.0f;  // screen pos (center; JS `qe.X0a` L2144)
        float y = 0.0f;
        bool active = true;
        // JS `Lc.tt()` (L1406) / `hl.tt` (L278): the `<Battle>` record's
        // `Locked` attribute. `Qr` (L2092) picks the `BattleBtnLock/locked_`
        // frame from THIS, not from `active` (`Qr.lla` L2094 hides the
        // record-less node instead).
        bool locked = false;
        // JS `Qr.lla` (L2094): the button draws only while
        // `hs.isActive && !a.li()` (a save `<Battles>` record exists and is
        // not Hidden/expired). `alt_state` marks the `*_INTERMISSION` /
        // boss hard-mode twins — hidden until they have a record, which is
        // what keeps their labels off the base node's.
        bool visible = true;
        bool alt_state = false;
        // JS `Lc.eJ()` (L1405): `DAa(1)==ag ? 1 : DAa(3)==ag ? 3 : 2` — the
        // node's fight-variant index, where `ag` is the `<Fight>` count
        // (`D0a` L1408) and `DAa(s)` counts the node's fight entries with
        // `dl.status==s` (`YL` L220). `dl.status==3` never occurs: `uga`
        // (L1431) compares a STRING rule type to numeric `2` (always true)
        // and stages.xml has no `<Conditions`, so `Jbb()` is always true.
        // Hence 1 = every `<Fight>` beaten (`status==1`: `repeat>0 &&
        // CompletedCount>=repeat`), 2 = otherwise. The `VEa` red-dot gate
        // requires exactly 2 (L2132).
        int variant = 1;
    };

    // One zone tab (JS `st`, parsed by `p.Dkb` L188): the zone strip the map
    // renders (`Ya.HXa` L2123). `locked` is the shell stub rule (see the
    // MapScreen ctor) until the save carries Battles/iF for `WDa`.
    struct ZoneTab {
        std::string name;   // "Punchbag" / "ZONE_1" .. "ZONE_7"
        std::string file;   // FileName ("Map0.1" ..) — the zone backdrop id
        bool is_start = false;  // the `Start="1"` zone (JS `st.yR`)
        bool locked = false;
        int part = -1;  // res/map backdrop index (ZONE_1→part0 …; -1 = none)
        std::vector<Node> nodes;
    };

private:
    // JS `Vr.aa` (L88008-88128) zone-strip PAN state: `ca` (the strip offset),
    // the drag anchor `rLa`, the press x `WP`, the release velocity `ub` and
    // the `state == 1` drag latch. `pan_ca_ == 0` when settled, so a settled
    // capture draws the old rects exactly.
    float pan_ca_ = 0.0f;
    float pan_anchor_ = 0.0f;
    float pan_start_x_ = 0.0f;
    float pan_last_x_ = 0.0f;  // the last HELD pointer x (the release dx)
    float pan_vel_ = 0.0f;
    bool pan_dragging_ = false;
    bool pan_moved_ = false;
    // JS `Vr.qF(.., 1)` (L87990-87992): the zone-switch SNAP — `Sw` target +
    // `sLa = 0.1/(dur/.6)` exponential slide of `ca` (see `screens.cpp`).
    bool pan_snap_ = false;
    // `qF`'s `sLa` for THIS switch: `dur = min(50, |YC - a|*20)/60`, so a
    // one-dot hop settles in ~20 frames and a long jump in ~50 (JS-exact);
    // the old fixed 0.06 was `dur == 1`.
    float pan_sla_ = 0.06f;
    std::vector<ZoneTab> zones_;
    int zone_sel_ = 0;
    int hover_ = -1;      // JS `qe.kE` — the SELECTED node (a real press only)
    int hover_node_ = -1; // pointer hover (the pressed-look; never selects)
    int tab_hover_ = -1;
    // `Ur` red-bulb / selected-slot blink (`sZa`/`rZa` L2116-2117), ticked in
    // `update_impl` and read by the dot draw.
    UrBlink ur_blink_;
    // The `pk` (L1112022) challenge/difficulty cross-fade, ticked in
    // `update_impl` and read by the `Rr` info-panel draw.
    PkFade pk_fade_;
    // Tournament-series progress (save Fights/yc win counts, cached at
    // construction; the Map remounts every visit so it stays fresh).
    std::vector<WarriorSave::FightWins> fight_wins_;
    // Boss-intro act (JS `ai` L2007 `lca(TF.lD, TF.uP, TF.Y1)` -> `jk`): the
    // roster scroll runs on the FIGHT press for a multi-`<Fight>` boss battle,
    // then launches the battle when state 4 fires `qd` (L2064/L2009).
    BossRosterScroll roster_;
    Node act_node_;
    // The `<Fight>` ordinal the roster was armed for. JS launches the fight
    // object the map resolved (`v.Am`), so the completion must launch THAT
    // entry - not a recomputed "first unbeaten" (which differs when a probe
    // presses a later entry, and would differ for a replayed earlier fight).
    int act_fight_index_ = -1;
    // True while the fidelity-tour `force_boss_roster` hook owns the machine;
    // when it turns off the frozen roster is dropped so the REAL flow (or the
    // live map) re-arms cleanly instead of ticking the stale frozen pose.
    bool roster_forced_ = false;
    // [probe] SF2_MAP_LAUNCH one-shot latch + found flag.
    bool map_launch_done_ = false;
    bool map_launch_done_found_ = false;
    // The `qo` focus-refresh marker (JS `Ya.Uw` L2129): the last
    // `SetMapFocus Battle=` the quest engine applied. A focus landing AFTER
    // this screen was constructed (the StoryTutorialBossFight SceneLoaded
    // fire, tutorial_quests.xml L155) re-targets `Rr` on the live map.
    std::string applied_focus_;
    // Re-targets `Rr` to the node named in a MapFocus string (the `Ya.Uw` +
    // `ue.tea` focus rule, incl. the BOSSES/first-visible fallbacks).
    void apply_map_focus(const std::string& battle);
    // The per-node state recompute (`WDa` L256 / `Qr.lla` L2094 / `Xr`
    // L2133-2136 / `Lc.eJ` L1405) shared by the ctor and `refresh_nodes`.
    void recompute_node_states(const WarriorSave& w);
    // The plate rect for live map-button registry index `i` (JS `Wr.qFa`
    // L2179). Shared by the draw and the hit test so the rect a player taps is
    // exactly the rect that was painted.
    void map_button_rect(std::size_t i, float& cx, float& cy, float& w,
                         float& h) const;
    // Shared battle-start body (JS `Ya` mp(6)): fills pending_battle and
    // pushes the fight. Used by node clicks and act completion alike.
    // `forced_index` is the `<Fight>` ordinal resolved by a quest `<Fight>`
    // action (`Sn`, JS L34326-34341) - the triple names the exact fight, so the
    // save-derived index must not override it. -1 = derive from the save.
    void launch_battle(const Node& n, int forced_index = -1);
    // The shared `jk` gate for EVERY battle start (JS `ai.aa` case 0, L2007):
    // a boss battle with more than one `<Fight>` (`this.TF.lD.length>1 &&
    // this.TF.eE`) arms the opponent scroll and only launches when its state 4
    // fires `qd` (`ngb()` -> `tx()`, L2009); every other battle launches
    // directly. Both real entries run through here — the `Rr` FIGHT button and
    // the quest modal's deferred `Fight` action — so the real Map->FIGHT entry
    // cannot skip the scroll.
    void start_battle(const Node& n);
    // `start_battle` with an explicit `<Fight>` ordinal and a redirect depth
    // (JS `v.Am` re-entry: a quest `<Fight>` starts its battle synchronously).
    void start_battle_at(const Node& n, int fight_index, int depth);
};

// The fight — native Fight screen (screen 6, JS `ai`/`ma` L2004-2010).
// Drives a real FightController (rounds/phases/timer/win-lose) with the
// player's keyboard input (Punch/Block/Forward/Back per the key_type enum)
// and the enemy AI. When the battle ends it pushes the Results screen with
// the winner + the reward.
// [debug overlay] One flattened snapshot of the live fight, consumed by
// `debug_overlay.hpp`. Fields mirror the oracle tracer's per-frame record, so
// the same numbers can be shown (and diffed) on both sides.
struct FightDebugSnapshot {
    bool valid = false;
    // 1: AI
    std::string tactic;
    int tactic_type = -1;
    std::string branch;
    std::string stage;
    int fk = -1;
    int aqa = 0;
    int wb = 0;
    bool gate = false;
    std::string chosen;
    float dist = 0.0f;
    float enemy_x = 0.0f;
    float enemy_y = 0.0f;
    // Screen-space anchor for the AI panel ("above the opponent"): the enemy's
    // FEET projected with the same camera the fight render used. Invalid until
    // a live fight fills it (the panel then falls back to the left column).
    bool enemy_screen_valid = false;
    float enemy_screen_x = 0.0f;
    float enemy_screen_y = 0.0f;
    // 2/3: state + collision
    std::string iv_player;
    std::string iv_enemy;
    int block_p = 0;
    int block_e = 0;
    // 4: physics
    bool rag = false;
    int ragf = 0;
    float cloth_worst = 0.0f;
    std::string cloth_edge;
    // 5: damage
    float hp_p = 0.0f;
    float mhp_p = 0.0f;
    float hp_e = 0.0f;
    float mhp_e = 0.0f;
    // 3: collision geometry (panel 3), already projected to SCREEN pixels so
    // the overlay needs no camera. One segment per body capsule of both
    // fighters; `active_attack` marks the capsules of the currently-open
    // <Attack> interval, `hit_now` marks an overlapping attacker/target pair.
    struct DbgSeg {
        float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
        float r_px = 1.0f;
        int side = 0;  // 0 = player, 1 = enemy
        bool collidable = false;
        bool active_attack = false;
    };
    std::vector<DbgSeg> cap_segs;
    bool cap_hit = false;
    float cap_hit_x = 0.0f, cap_hit_y = 0.0f;
    std::string cap_hit_pair;
    int caps_p = 0, caps_e = 0;
    // Counts matching the oracle's `caps` dump: open-attack capsules and
    // target-collidable capsules per side, plus whether a hit landed on THIS
    // frame (the hit log's last entry).
    int atk_n_p = 0, atk_n_e = 0;
    int body_n_p = 0, body_n_e = 0;
    bool hit_now = false;

    // 5b: the last landed hits (panel 5), newest last.
    std::vector<std::string> hit_lines;
    // 6: timing
    int frame = 0;
    int phase = 0;
    int round = 0;
    int timer = 0;
    int taps = 0;
};

// The save's energy cap (`internal_settings.xml` `<Power Max>`, JS `v.$Ca()`
// = 5). Used by the quest engine when an `Energy` consumable is received.
int energy_max_value();

class FightScreen : public Screen {
public:
    // `battle_name`/`location` = the stages.xml battle; `reward_money`/
    // `reward_exp` = the fight's reward (from the pending battle). `owned`
    // = the player's items (Type / SubType / Name) for the Locks move list;
    // EMPTY means "resolve from the save" (`owned_items`) so the direct boot
    // and the Map/Dojo launch build the identical list.
    FightScreen(ScreenManager& mgr, const std::string& battle_name,
                const std::string& location, std::int64_t reward_money,
                std::int64_t reward_exp,
                const std::vector<sf2::scene::OwnedItem>& owned);

    // [trace] `SF2_DUMP_POSE=N`: armed from the environment. The controller
    // does not exist yet in the ctor, so the request is applied on the first
    // update where `fight_` is live.
    int pending_pose_dump_ = 0;
    // The fight's location layers are opaque — do not draw the Dojo under it.
    // NOTE: the fight's location IS opaque, but skipping the Dojo hub below it
    // changes the AUDIO stream (udio:challenge 0 -> 5): the hub's stance
    // swishes are dispatched from the hub's RENDER path, and the oracle plays
    // them. Enabling this saved 9 ms/frame (measured) but must wait until that
    // dispatch moves out of render.
    // DEFAULT ON: the fight location layers are opaque, so the Dojo hub below
    // must not be drawn (measured 9.5 ms -> 0.54 ms per fight frame). The
    // earlier audio-gate flips were NOT the render skip: the JS `pxb` cue
    // throttle (`Date.now`) and the real-time `ma_sound_is_playing` voice-pool
    // check both misbehave in an UNCAPPED headless loop and now run on the game
    // clock (BUGS QA-112.21). With that fixed all three audio gates are green
    // WITH the skip on. `SF2_NO_COVERS_BELOW=1` restores the old behaviour.
    bool covers_below() const override {
        return std::getenv("SF2_NO_COVERS_BELOW") == nullptr;
    }

    // JS `Dr.B()` (L2067) `L.K.$f.uF(1)`: the pause `Dr` dialog lives for the
    // screen's lifetime, so destroying the screen restores the MUSIC bus (the
    // port's `paused_` mirrors the dialog's existence — see `set_paused`).
    ~FightScreen() override;

    ScreenId id() const override { return kScreenFight; }

    // [debug overlay] See `FightDebugSnapshot`.
    FightDebugSnapshot debug_snapshot() const;

    void update_impl(float dt) override;
    void render_impl(App& app) override;

    // Keyboard -> game key types (JS `Ik` key events -> the fight input).
    void on_key(int glfw_key, bool down);

    // Probe-only: the live controller (null before the fight starts). Used by
    // `--magic-cast-probe` to poll the charge and inject the magic edge.
    sf2::scene::FightController* fight_controller() { return fight_.get(); }

    // The GLFW -> game key_type id map (0 = unbound), from the JS `sc.OD`
    // table (`Af.oUa` L2472) — EXACTLY the ten keys the JS binds. Exposed so
    // the key-map verification can assert the binding without running a fight.
    static int key_type_for_glfw(int glfw_key);

    // The desktop-only aliases (Left/Right/Up/Down movement, Space=Punch) —
    // NOT part of `Af.oUa`. The browser JS binds only the ten `Af.oUa` keys
    // (W/A/S/D + K/L/O/P/J/Q, L2472); a desktop player reaches for the arrow
    // keys and Space first, and `App::poll_input` (app.cpp) already POLLS
    // GLFW_KEY_LEFT/RIGHT/UP/DOWN/SPACE/ESCAPE/ENTER and routes them here.
    // Dropping them silently made the player's own keys dead in the windowed
    // build ("controls barely respond"), so the desktop map is ON by default.
    static int desktop_alias_for_glfw(int glfw_key);

    // The full JS `Gz` keyboard map (@10792): a GLFW key -> the `KeyboardEvent`
    // numeric code the JS `Os.v` table (`ey.hi(a.code)`, @1245632) produces
    // (letters/digits keep ASCII, F1..F12 -> 121..132, arrows -> 133..136,
    // numpad -> 137..154, the rest spelled out). 0 = the key is not in `Gz`.
    static int js_code_for_glfw(int glfw_key);

    // The JS `fb` debug/cheat key dispatch (`fb.IE` @222987): the `Gz` code ->
    // the `fb.Lf` action id (0 = none), Ctrl-gated (`c&1`). Data only — the
    // action BODIES call fight-controller internals (`ca.Ka()`) the port does
    // not expose 1:1; see `on_debug_key`.
    static int debug_action_for_code(int js_code);

    // A raw GAMEPAD button edge (JS `rf`/`hu`): `index` is a `Gamepad.buttons`
    // index 0..15, or 100..103 for the `rf.Y3` axis pseudo-buttons (100/101 =
    // axis0 low/high, 102/103 = axis1 low/high). The multi-button bindings
    // (`Za.$ab`, control <- button set) are evaluated over the held set.
    void on_gamepad_input(int index, bool down);

    // The JS `fb` key edge (Ctrl held): dispatch the decoded debug action.
    void on_debug_key(int js_code, bool ctrl, bool down);

    // The desktop key map toggle. DEFAULT ON: the windowed desktop port
    // accepts the JS ten keys PLUS the arrows/Space/Esc. Turn it OFF to get
    // the byte-exact `Af.oUa` table only (the `--input-tape js` fidelity run,
    // the `--verify-input` key-map assertion).
    void set_desktop_key_aliases(bool on) { desktop_key_aliases_ = on; }
    bool desktop_key_aliases() const { return desktop_key_aliases_; }

    // The key_type id the LAST accepted key produced (0 = the key was not
    // bound / was swallowed). The input-tape harness reads it to report which
    // physical keys actually reach the fight.
    int last_input_key_type() const { return last_input_key_type_; }

    // The player's current move name ("" when idle-less). The input-tape
    // harness logs it per frame to show the move -> idle flip.
    std::string player_current_move() const;

    // The ENEMY's current move name and each fighter's reported facing
    // (`Fighter::facing()`, the pose dump's `fx`). The `--verify-place` victim
    // probe reads them to log what the throw's victim actually does.
    std::string enemy_current_move() const;
    // [probe, authorised] The enemy's current move frame (JS `Te.Xh`).
    int enemy_move_frame() const;
    float player_facing() const;
    float enemy_facing() const;

    // [probe, authorised] The ENEMY's live hit-reaction state for the
    // `--boss-hit-probe` (no OS input): the ragdoll latch (JS `Al.nk`, set by
    // `ragdoll_start` on a landed hit and cleared by `Al.stop` at the next
    // move start), its frame count / reaction name, and the enemy's
    // started-move counter (an AI replacement would bump it). Read-only.
    bool enemy_ragdoll_active() const;
    int enemy_ragdoll_frame() const;
    std::string enemy_ragdoll_name() const;
    int enemy_moves_started() const;
    // [probe, authorised] The bag PIVOT test (`--boss-hit-probe --zone
    // Punchbag`): the enemy's live world (x,y) of a named bone (the drawn
    // `pos_` pose). Used to prove the TOP bone (Node12) stays fixed while the
    // BOTTOM (NBottom) swings about it.
    bool enemy_bone_xy(const std::string& name, float& x, float& y) const;

    // Test/replay hook: inject a game key edge by key_type id (1..14) into
    // the same `player_input` path the keyboard uses, bypassing the GLFW key
    // map. The `atframe <n> press <control>` replay stream uses these ids.
    void inject_game_key(int key_type_index, bool down);

    // Test hooks (`--verify-place`): move both fighters to explicit world x so
    // a probe can force either facing (`Ae.Wl`), and read the resulting
    // positions / clip frame back. No behaviour change.
    void place_fighters(float me_x, float enemy_x);
    float player_world_x() const;
    float enemy_world_x() const;
    // [probe] Throw diagnostics (`--verify-place`): prints both fighters'
    // align/Fk/root state for the throw-victim decomposition.
    void debug_throw_probe(const char* tag) const;
    // [probe] `--invis-probe`: drive the invisibility perk's action on a side.
    void debug_invis(int side, const std::string& name, int frames);
    // [probe] `--shield-probe`: install the boss shield (DamageFactor) mod.
    void debug_shield(int owner_side);
    // [probe] The enemy model's draw flag (`wd.isVisible`).
    bool enemy_visible() const;
    int player_move_frame() const;
    // [probe] Round-transition frame log hooks (JS `XF` L370): the whole 3-D
    // view's visibility (`camera_.visible`, the M2 round-transition hide) and
    // the current camera centre x. Read-only — no behaviour change.
    bool scene_visible() const;
    float camera_center_x() const;
    // Clears the player's current move (`Fighter::clear_move`) so a probe
    // starts from a neutral state.
    void reset_player_move();

    // The player's move-list size (the equipment-change evidence: the
    // headless-loop driver logs it before/after equipping a weapon).
    // Defined in screens.cpp (needs the full FightController type).
    std::size_t move_list_size() const;

    // [probe, authorised] `--mode-enemy-probe`: the mode (tournament/
    // survival) enemy's resolved state — its move-list size (proves the
    // `<Skeleton>`-lock moves survived the mode loadout), its model bone
    // count (proves the gear merge), its current intro/idle clip name (proves
    // the stance plays), the per-fighter round-win counters and the player's
    // round-over latch `kh` (proves a mode series advance stays hittable).
    // Read-only; no behaviour change.
    std::size_t enemy_move_list_size() const;
    std::size_t enemy_model_bone_count() const;
    int enemy_rounds_won() const;
    int player_rounds_won() const;
    bool player_round_latch() const;
    // [probe, authorised] MULTI-WAVE evidence (`--wave-probe`): the live `Rk`
    // (current wave index), `pf.length` (the launched `<Fight>`'s warrior
    // count), the current wave's raw `WarriorPower` and resolved FirstName.
    // Read-only; no behaviour change.
    int enemy_wave_index() const;
    int enemy_wave_count() const;
    int enemy_warrior_power() const;
    std::string enemy_wave_name() const;
    // [probe] Force both fighters' live HP so the probe can KO a round.
    void probe_set_hp(float player_hp, float enemy_hp);
    // [probe] The enemy's magic bullet count (`wd.bh`), used by the
    // `--enemy-magic-probe` to wait for a landed-hit recharge.
    int probe_enemy_bullets() const;
    // [probe] The fighters' live HP (`FightFighter::hp`, JS `parameters.gd`):
    // the `--doublesweep-verify` damage check reads the enemy's before/after.
    float player_hp() const;
    float enemy_hp() const;
    // [probe] HUD bar freeze latch (survival-waves gate: released per wave).
    bool probe_hud_frozen() const;
    // [probe] Player drawn-pose bbox (survival-waves gate: wave-entry pose
    // must match the wave-1 bind pattern, not the persisted end pose).
    void probe_player_bbox(float& x0, float& y0, float& x1, float& y1) const;
    // [probe] The live fight phase id (1=start_stance, 2=fight; -1 = none).
    int probe_phase() const;
    // [probe, authorised] `--wave-probe`: the fight's battle-over flag (JS
    // `ca.xJ`, set when the result plate expires). Read-only.
    bool battle_over() const;

    // Test hooks for the input replay/verification harness (no behavior
    // change): the player's last decision and started-move count.
    std::string player_last_decision() const;
    int player_moves_started() const;

    // [probe, authorised] `--tactic <Name>`: force the ENEMY's tactic by
    // name (the tactic_settings.xml `<Tactic Name=..>`) on the live fight,
    // overriding the battle's shipped tactic. Used by `--enemy-move-probe`
    // to audit EVERY shipped enemy tactic's locomotion. Returns false when
    // the name is unknown or the fight is not live. No behaviour change
    // unless the flag is passed.
    bool force_enemy_tactic(const std::string& name);

    // The player's last move decision (JS `Gc.DK` `c == false`, L673-674),
    // rendered as `cands=<name>@<prio>,... f=<name>,... draw=<v>|- idx=<i>
    // <picked> ukb=<name>`. "" when no decision has run. The
    // `--verify-input` probes assert this whole record.
    std::string player_decision() const;

    // The owned rows this screen actually used (see `player_owned_`), and the
    // ordered player move-list names joined with "," (the boot-vs-Map
    // comparison). Both are test/replay hooks — no behavior change.
    const std::vector<sf2::scene::OwnedItem>& resolved_owned() const {
        return player_owned_;
    }
    std::string move_list_digest() const;
    // [probe, authorised] `--enemy-move-audit`: the ENEMY's ordered move-list
    // names in the same ","-joined digest form (`move_list_digest`). The
    // passive-AI report's "which moves does the enemy actually own" evidence;
    // the caller classifies each name by its moves.xml `Type`. Read-only.
    std::string enemy_move_list_digest() const;

    // [fidelity] The fight controller's frame counter (JS `ca.frame`). The
    // fidelity tour uses it to capture a fight state at a deterministic frame
    // (the oracle fight captures are pinned to `fight.frame`). -1 before the
    // controller exists.
    int fight_frame() const;

    // [probe, authorised] `--survival-wave-probe`: the ROUND number the fight
    // plate carries (`Cr.tca(round.round)`). The survival wave loop used to
    // reset it to 1 on every wave and then hang in phase 1; the probe prints
    // it per wave so both halves are measured. Read-only.
    int probe_banner_round() const;

    // [fidelity] The `ik` VS-intro overlay state (JS `ik`, L2069-2071): the
    // overlay covers the scene for `ik.yY` = kVsTotal seconds while the native
    // sim runs underneath (JS creates the fight only AFTER `ik.kg`, L2071).
    // A fight capture must therefore wait for the overlay before framing, and
    // the `fight_intro` capture must land INSIDE the composed hold. `vs_time`
    // is the overlay clock in seconds (JS `ik.time`, reset per `kd` stage).
    bool vs_active() const;
    float vs_time() const;

    // [FIX Phase 4a verification] Prints the sampled bone positions of the
    // player/enemy (a clip-frame bone-sample check) + their triangle bbox
    // (the stretched/on-screen check). Defined in screens.cpp.
    void verify_fight() const;

    // The between-rounds gate (there is NO Next button — the JS round
    // auto-advances): true from a round's end until the break plate
    // (`Cr.tca` L2023) expires into `FNa`. The on-screen gamepad is hidden
    // while it is true (JS `Ta.XF(!1)`), and the headless drivers' tap
    // target (`next_button_center`) is the inert (0,0).
    bool round_wait() const;
    void next_button_center(float& cx, float& cy) const;

    // [--flow-verify] The fight pause `Dr` dialog is open (`paused_`). The
    // row geometry is fixed by the screens.cpp `kPauseDlg*` constants (HUD
    // pause icon 640,117 68px; row y=396; Music x=561.25, Sound x=718.75,
    // tile 135) — the driver clicks those constants directly, exactly as the
    // headless-loop shop step clicks `shop_price_rect`'s centre.
    bool pause_dialog_open() const { return paused_; }


    // [trace, Phase 0] Arms the FightController's per-frame pose dump
    // (the first `frames` fight frames -> `path` JSONL). Defined in
    // screens.cpp (needs the full FightController type).
    void enable_pose_dump(const std::string& path, int frames);

    // [trace, state harness] Arms the FightController's per-frame STATE dump
    // (reference/traces/native_state.jsonl). Defined in screens.cpp.
    void enable_state_dump(const std::string& path, int frames);

    // [trace, audio harness] Arms the FightController's per-frame AUDIO dump
    // (reference/traces/native_audio.jsonl). Defined in screens.cpp.
    void enable_audio_dump(const std::string& path, int frames);

private:
    // JS `Dr` (the pause dialog, L2065-2067): its ctor `L.K.$f.uF(0)` ducks the
    // MUSIC bus and `B()`/`resume()` `uF(1)` restore it. `Ar.Aia`/`Ar.tZ`
    // (L2018) create/destroy the dialog, which is exactly the port's `paused_`
    // flag, so every pause toggle goes through here.
    void set_paused(bool p);

    std::string battle_name_;
    std::string location_;
    std::int64_t reward_money_ = 0;
    std::int64_t reward_exp_ = 0;
    // The owned items this screen actually built the player's move list from
    // (the ctor param, or `owned_items(app())` when it was empty). The
    // boot-vs-Map comparison reads it back.
    std::vector<sf2::scene::OwnedItem> player_owned_;
    std::unique_ptr<sf2::scene::FightController> fight_;
    // MULTI-WAVE (JS `Da.pf`): the per-wave enemy gear models resolved from
    // the launched `<Fight>`'s `<Warrior>`s (`xc.cM` per wave). Served to the
    // controller via `set_enemy_model_provider`; stable for the screen's life.
    std::vector<sf2::scene::Model> enemy_wave_models_;
    bool results_pushed_ = false;
    // --- mode series state (JS `Da.sR` / `Onb` / `mfb`) ------------------
    // The zone-scoped mode battle + the parsed pools, the live cursor
    // (`Rk`=fight_index / wave), and the granted reward. `mode_active_` gates
    // every mode-only branch (only FightTournament/FightSurvival set it).
    bool mode_active_ = false;
    sf2::scene::StageBattle mode_battle_;
    std::map<std::string, sf2::scene::TemplateDef> mode_templates_;
    std::map<std::string, sf2::scene::GroupDef> mode_groups_;
    sf2::scene::ModeSeries mode_series_;
    std::int64_t mode_reward_money_ = 0;
    std::int64_t mode_reward_exp_ = 0;
    // Resolve the live series cursor into a `ModeSetup` (JS `v.EQ`/
    // `p.F().efa` warrior generation + `reward_for`). False when the row does
    // not resolve. Defined in screens.cpp (needs `resolve_enemy_loadout`).
    bool resolve_mode_setup(int fight_index, int wave, sf2::scene::ModeSetup& out);
    // [FIX mode enemy model] The merged gear model of the resolved mode
    // enemy (JS `xc.cM` L809-810). Owned here so the pointer handed to
    // `FightController::set_pending_enemy_model` stays valid through the
    // enemy rebuild.
    sf2::scene::Model mode_enemy_model_storage_;
    bool key_state_[16] = {};
    // The keyboard directional state (JS `gu` + the `Za.bbb` key-pair table).
    KeyInputState keys_;
    int last_log_frame_ = 0;
    bool auto_attack_wired_ = false;
    // Pause dialog (JS `Jn` -> `Ar.Qg(0)` -> `Aia()` `Dr`, L2018/L425 —
    // UI-layer only): the HUD pause icon freezes the sim (update skipped) and
    // shows the `Dr` dialog (`res/fight/pause.*`: Pause title,
    // PauseMusic/PauseSound toggles, play=resume, home=quit). The Esc key
    // toggle is a desktop-only alias (NOT in `Af.oUa`), live whenever the
    // desktop key map is on (the default).
    bool paused_ = false;
    // JS `Dr.home` -> `xhb` -> `Xc.Zhb` L16765-16767 ->
    // `Wb.openDialog(40, lv("dlgExitFightTitle", "dlgExitFightMessage", false, cb))`:
    // the QUIT plate opens a confirm dialog (`sn extends od`); only its primary
    // plate (`O3a` L79850-79863) runs the callback and leaves.
    bool exit_confirm_ = false;
public:
    // [probe] the exit-confirm dialog's plate centres (`quest_dialog_row`), so
    // `--pause-probe` can press them without guessing the od layout.
    bool exit_confirm_plates(App& app, float& ok_x, float& ok_y, float& cancel_x,
                             float& cancel_y) const;
    // [probe] `--pause-probe`: the pause flag and the held keyboard sector
    // (`Za.bbb` `gu` state) so a key released WHILE PAUSED can be proven to
    // clear (JS `n3` L12949-12957 has no pause guard).
    bool paused_for_probe() const { return paused_; }
    int key_sector_for_probe() const { return keys_.sector; }
private:
    // `EngineDialog` is only forward-declared here (line ~1969); a shared_ptr
    // keeps the header light and the ctor in screens.cpp sees the full type.
    std::shared_ptr<EngineDialog> exit_dlg_;
    bool music_off_ = false;  // `Dr.PauseMusic_on/off` toggle state
    // The desktop key aliases (arrows/Space/Esc). DEFAULT ON: the default
    // desktop key map is the JS `Af.oUa` ten keys PLUS the arrows/Space/Esc
    // the windowed player will press (see `desktop_alias_for_glfw`).
    bool desktop_key_aliases_ = true;
    // The last accepted key's key_type id (0 = unbound/swallowed); the
    // input-tape harness's per-key evidence.
    int last_input_key_type_ = 0;

    // --- in-fight achievement unlocks (JS `yt.Nk` L15354 -> `ca.EE` L17279) --
    // The toast is shown WHILE THE FIGHT RUNS: `Nk` bumps the achievement's
    // session value on each event, `EE` tests the threshold window against the
    // SAVED counter (`v.X4a` L50046) and queues the `ur` toast. The counter
    // write stays at the fight end (`yt.ika`). Ticked from `update_impl` only
    // when `fight_->achievement_version()` moves.
    void tick_infight_achievements();
    int infight_ach_version_ = -1;
    bool infight_ach_loaded_ = false;
    std::map<std::string, int> infight_ach_base_;   // saved `<Counter>` values
    std::set<std::string> infight_ach_known_;       // unlocked (save + this fight)

    // --- on-screen gamepad (JS `Za` virtual controls, JS_GAMEPLAY §2) ----
    // The original's touch gamepad: the joystick `ze` (base + knob, the
    // pointer drags the knob -> a movement sector 1-8) bottom-left and the
    // attack buttons `fu` (punch/kick circles) bottom-right. The native
    // renders them from the ui/controller atlas (JoystickContainer_norm/
    // action, Joystick_norm/action, btn_punch_normal/action, btn_kick_
    // normal/action) and feeds the same fight_->player_input() path the
    // keyboard uses. Hidden while round_wait() (the Next button shows).
    bool pad_visible() const;          // false while round_wait()
    void update_gamepad_input();       // pointer -> joystick/button events
    void draw_gamepad(App& app) const; // the atlas-frame render
    // The joystick/button interaction state (JS `ze.nia/Qgb/oia`, `fu.nia/oia`),
    // read by the shared `update_pad_input` and by `draw_gamepad`.
    PadInputState pad_;

    // --- the real gamepad source (JS `rf` + `hu`, the `Za.gamepad` slot) ----
    // `pad_held_` is the held raw button-index set (0..15 + 100..103); the
    // movement controls 1..8 select `pad_sector_` exactly like `hu.Oba`, and
    // the ability controls 9..14 follow `pad_btn_down_`. Fed by
    // `App::poll_input` (real GLFW pad) and by `App::inject_gamepad_button`.
    std::set<int> pad_held_;
    int pad_sector_ = 0;
    bool pad_btn_down_[16] = {};
    // Evaluates the `Za.$ab` bindings over `pad_held_` (JS `hu.Oba`).
    void evaluate_gamepad_bindings();

    // --- VS intro (JS `ik`, g="419", L2069-2074) --------------------------
    // The pre-fight VS screen the oracle `fight_intro` shows: the full-screen
    // `vs/bg` backdrop, the two warrior portraits (`oe(a.Hf)`/`oe(b.Hf)`)
    // sliding in from the sides, the `vs/sprites` "left"/"right" strokes and
    // the "vs" glyph, and the two localized names (`Yeb/Xeb`, gold). JS
    // creates it in `ai.tx()` (L2008) and only starts the fight after `ik.kg`
    // fires; the port keeps the sim ticking underneath and covers it fully.
    // Presentation-only: render + one timer, no sim hooks.
    //
    // NOTE (capture alignment): `ik.yY` = kVsTotal = 3.4 s (JS L2071) and the
    // composition completes at the `kd7` name stage (~1.7 s), so the composed
    // hold runs ~1.7..2.9 s (`kVsNameT`..`kVsFadeT`). The fidelity driver gates
    // `fight_intro` on this clock and every other fight capture on `!vs_active`
    // (the JS fight `ca.frame` starts only after the overlay) — see
    // `kVsTotal`/`kVsFadeT`/`kVsNameT` in screens.cpp.
    float vs_t_ = 0.0f;              // seconds since the fight screen opened
    bool vs_active_ = true;
    // [loc emitter phase] Ambient particle batches must land on the JS
    // `Qi.ia` phase (anchored at fight mount): the port's FightScreen ticks
    // the location 4 frames before the JS mount point (measured: particle
    // batch at nat1757 port vs nat1761 oracle, shifting the nat1763
    // hit-sound variant draw by one batch). Skip the first 4 updates.
    int loc_delay_left_ = 0;
    std::string vs_player_name_;
    std::string vs_enemy_name_;
    std::string vs_player_image_;    // users/images stem (JS `Hf`)
    std::string vs_enemy_image_;
    // The enemy WAVE the HUD/VS identity above was built for (JS `ca.mfb`
    // L205855 rebuilds `Zb = pf[Rk]` and `ca.tx` L12400 re-inits the HUD with
    // it). `-1` = not yet stamped (the init path fills the identity).
    int vs_enemy_wave_shown_ = -1;
    // The in-fight opponent roster (`jk`) replayed between opponents
    // (JS `ca.mfb` -> `ca.tx` -> `Cr.wca` -> `Cr.lca` -> `jk`): armed on a wave
    // advance, then the VS plate follows when it completes (`qd` -> `ngb`).
    BossRosterScroll vs_roster_;
    // The battle's mapped `<Battle Type>` (JS `Da.type`): the between-wave
    // roster is disabled for the three `FightBosses*`/`FightFinalTitan` types
    // (`ca.tx` L12409 sets `a.eE=false`), whose roster is the `<Fight>` ladder
    // shown once on entry, not the enemy wave list.
    std::string battle_type_;

    // --- Combo callout (JS `Gr` g="40E" + `Hx` g="40D" + `Ix` g="410") -----
    // The HUD consumer of the `iu` combo signal. The prior run ported the
    // signal (`combo_announced`/`combos_announced` on FightFighter) but not
    // its renderer. JS chain: `wd.Vx.Jt` (`iu`, g="C5") -> `wd.sHa` forwards
    // to `wd.Jt` -> the fight owner's `Ihb(a)` handler -> `mb.Ax(qb, a.aw(),
    // a.sP)` -> `Sf.Ax` -> the fighter's `lk.Jh` (`Gr`). `Gr.Ax(hq, sP)`
    // finds the first type-3 element or makes one (`f1a`), sets its `count`
    // = `Qq(3, sP)` = `pCa()+sP` (Combo.Time + the move's `Ul.sP`), sets the
    // label to the count `hq`, and fires UI event 0/1. `Gr.ia` ticks the
    // element `count` and slides it (`Ix.move`) 400 local units toward the
    // centre over 0.5 s. This is the "COMBO" banner + the hit count.
    struct ComboElement {
        int count = 0;      // `Ix.count` remaining life frames
        double time = 0.0;      // `Ix.time` slide clock (seconds, JS double)
        bool fp = false;    // `Ix.fp` fade latch
        int value = 0;      // `Hx` label text (shown for types 3/4 only)
        // `Hx.wZ` sprite index (`Hx.i8a`, L2048): 0 first_strike, 1 head_hit,
        // 2 critical, 3 combo, 4 hot_ground, 5 shock. All six share the same
        // `Gr.addElement`/`Gr.azb` machinery; only the sprite frame, the
        // label colour (combo/hot_ground) and the label life (`Gr.Qq`)
        // differ.
        int type = 3;
        // `Gr.addElement` STORES the slide endpoints at spawn (L2051):
        //   `c = a.node.Xn(new H(pe==0?0:N.width,0,0,1)).x`  -> `Ix.Pp`
        //   `d = b + this.Gu.length*100` (b = `jUa.y` = 200) -> the node Y
        //   `b.y_ = pe==0?400:-400`                        -> `Ix.y_`
        // `Ix.move` then slides x = `Pp + (y_ - Pp)*b`; the Y never moves.
        // Every callout type (0/1/2/3/4/5) goes through `addElement`, so all
        // six carry their OWN edge spawn + stack slot + target. `spawn_x` is
        // screen-space (port HUD 0 / kViewW); `target_x` and `stack_y` are
        // the JS-local values (local x * hud_c + panel origin in render).
        float spawn_x = 0.0f;  // `Ix.Pp`
        float target_x = 0.0f; // `Ix.y_` (JS-local ±400)
        float stack_y = 200.0f;// `d` at spawn (JS-local 200 + Gu.length*100)
        // Sim frame at spawn: the `[callout-life]` log prints the OBSERVED
        // `Gr.azb` span (`J.remove` frame - spawn frame) — for `u9a`=60 it is
        // 118 fixed steps (the 30-step slide, whose landing tick takes the
        // first `--count`, then `life-1`, then the 29 steps to the retract's
        // landing tick, which IS the removal).
        int born_f = 0;
        // Visual-only slide clock used while a critical/shock hit-stop holds
        // the logical clock (`tick_callouts`): a plate born during the freeze
        // still slides to its HUD slot instead of sitting at the screen edge
        // for the whole 30/60-frame pause. Logical `time`/`count` remain JS
        // exact (state dump / lifetime unchanged).
        float visual_time = 0.0f;
    };
    struct ComboTracker {
        int last_signal = 0;                  // `combos_announced` high-water
        std::vector<ComboElement> elements;   // `Gr.Gu`
    };
    ComboTracker combo_callout_[2];           // [0]=player, [1]=enemy
    int callout_sim_frame_ = 0;               // the fixed-step frame counter
    // JS `Gr.Omb` L85468 (via `lk.WK` L84608 <- `Sf.WK` L84959 <- `ca.WK`
    // L16244): the round advance clears EVERY `Gr.Gu` element. The screen
    // tracks the round number to detect it.
    int callout_round_ = -1;
    // Appends one `Gr.Gu` element for a drained `CalloutSignal` (JS
    // `Gr.addElement` + `Hx.init`). Defined in screens.cpp.
    void push_callout_element(int side, int type, int value);
    // JS `Gr.azb` + `Ix.move` — advances every `Gr.Gu` element one SIM frame
    // (`count--`, `fp`, `J.remove`). Called once per fixed step from
    // `update_impl`; the render only replays the stored clock (`Ix.move`'s
    // 0.5 s slide + `Qq` life + the 0.5 s retract must not depend on the
    // uncapped present rate). Defined in screens.cpp.
    void tick_callouts();
};

// JS `ur` (g="3E1", L968929) + `Cf` (g="3E2", L970063): the achievement-unlock
// toast. `Cf.Oub(a)` appends the `ur` node to `mc.K.cf` / `L.K.root` — the
// GLOBAL root layer, NOT the fight screen — so the toast persists across a
// screen change (it is visible on the fight, the results plate and the map).
// The counter flush (`yt.ika`/`v.Cpb`) fills `PendingBattle::achievement_toasts`;
// `tick` drains them, runs the `ur.aa` 0.5/1.5/1.0 s state machine and `draw`
// renders the panel + icon + localized name. Ticked once per fixed step from
// `App::update_fixed`, drawn from `App::render_frame` (both defined in
// screens.cpp).
void tick_global_achievement_toasts(App& app);
void draw_global_achievement_toast(App& app);

// The battle results — native results flow (JS `v.kD` L622187 -> the
// `Fh` results screen + `qxa` L1213 back to the map). Shows win/lose,
// applies the money/XP reward (JS `Pa.Fwa`/`Pa.Iab` -> `p.o.Fr`/`Jab`),
// updates + saves the Warrior, and returns to the map on click.
class ResultsScreen : public Screen {
public:
    ResultsScreen(ScreenManager& mgr, bool player_won, std::int64_t money_reward,
                  std::int64_t exp_reward);

    ScreenId id() const override { return kScreenResults; }

    void update_impl(float dt) override;
    void render_impl(App& app) override;
    // JS `OLa`/`Oz` (L253-254): exp needed to go level -> level+1
    // (`v.FR` = character_progress.xml `<Threshold>`; 100 fallback).
    static int exp_for_level(int level);

private:
    bool player_won_ = false;
    // JS `Lr` ctor L86368-86377: `ne = this.Hi.hj.jt(true)` = the GRANTED
    // items. When non-empty the first page is `gvb()` — only the first item's
    // icon + the OK plate; pressing OK (`AHa` L86468-86472) shows the stat
    // table (`ZMa`).
    std::vector<std::string> reward_items_;
    bool item_page_ = false;
    std::int64_t money_reward_ = 0;
    std::int64_t exp_reward_ = 0;
    bool applied_ = false;
    // Prize breakdown snapshot (copied from PendingBattle in update — the
    // `v.kD`/`bzb` factor lines; render reads these, never the sim).
    std::int64_t prize_base_ = 0;
    std::int64_t prize_bonus_ = 0;
    int prize_combo_ = 0;
    int prize_shocks_ = 0;
    bool prize_perfect_ = false;
    // `Fh.d6`/`c6`: the results rows' `{0}` (the round counts).
    int prize_perfect_count_ = 0;
    int prize_first_count_ = 0;
    bool prize_first_ = false;
    // Per-category bonus COINS (`Fh.lXa` `oc.P3/ep/Ui/DZ/Ub`): the Results
    // rows show these; `prize_combo_`/`prize_shocks_` are the counts (`jU`/
    // `e6`) that label them (`PERFECT ×{0}`).
    std::int64_t prize_perfect_coins_ = 0;
    std::int64_t prize_first_coins_ = 0;
    std::int64_t prize_combo_coins_ = 0;
    std::int64_t prize_style_coins_ = 0;
    int prize_style_level_ = 0;  // `b6`: EAa style index -> the row key
    std::int64_t prize_shock_coins_ = 0;
    // `oc.OY` ruby (`Fh.lXa` arg `c`, L2054-2055; `oc.mOa = oc.OY`). The
    // goldPrize row's `Or.x_` (`Lr.ZMa` L2078) renders it as the `Qw` sub-row.
    std::int64_t prize_ruby_ = 0;
    // JS `Lr`/`Or` reveal clock (L2057-2081): the `kk` results container
    // holds the list for 500 ms (`kk.rxa` `wh.delay(...,500)`), then row `i`
    // slides in (`Or.aa` case 0, `ed(.5)` = 500 ms) and counts up (case 1,
    // 500 ms), each row starting when the previous slide lands; the star row
    // (`Pr`) never slides and counts over `ed(1)` = 1 s. The list therefore
    // settles at 4.5 s and the OK plate appears only then (`Lr.XMa`/`bza`).
    float reveal_t_ = 0.0f;
    bool reveal_done_ = false;
};

// The shop — native Shop screen (screen 4, JS `Oa` g="468").
// The responsive `Oa.layout` `gb` split (L2293-2295) yields three JS rects:
//   viewer `c = b.fn(.75)`  -> the `Oe` card viewer (`Za.Pn(c)`, L2295),
//   right slot `d` (bc)     -> the item detail side panel,
//   left slot  `b` (b2)     -> the `MJ`/`op` side panels (params/enchant).
// Items are laid out by the `Oe`/`Gg` cell list (L2261-2262, L1883-1893): a
// single column of `ns` cells (L2303-2308) with per-category anchor `uw` and
// spacing `LT` (Oa.f5 L2286-2288: 50/20/100/50/50), drawing the real item
// image (JS `ns.j5` L2307 `Rf(Ye.qI(fileName))`). A grid click selects the
// item (`Oa.xA` L2296); the detail panel's action button is the `Fhb` L2300
// equip/buy path (`re.rga` L2285): owned+equipped -> UNEQUIP (`xa.Qxb`),
// owned -> EQUIP (`xa.$o`), else TRY (buy gate `Pa.iwa` L1228).
// The `Eg` bottom tab strip (`ss` L2283-2284) is kept.
class ShopScreen : public Screen {
public:
    explicit ShopScreen(ScreenManager& mgr);

    // [FIX player report "after that the FPS dropped a lot"] The shop paints a
    // full-bleed `Pi.Qa` backdrop (`locations/dojo_shop/bg`, `draw_destination_
    // backdrop`) before anything else, so the screens below it are invisible.
    // The port never popped them (his log: `[screen] push Shop ... stack now
    // 13`) and `ScreenManager::render` walked the whole stack every frame:
    // measured in his own log, the shop cost `render=8.38ms` at stack 4 and
    // `render=27.64ms` at stack 13, with the drawn quad count 527 -> 1105.
    // Guarded on the backdrop actually decoding, so a missing asset keeps the
    // old (composited) behaviour. `SF2_NO_COVERS_BELOW=1` restores it too.
    bool covers_below() const override;

    ScreenId id() const override { return kScreenShop; }

    void update_impl(float dt) override;
    void render_impl(App& app) override;

    // `Oa.uLa(a,b)` (JS L1181866) = `f5(tab)` + `Za.SA(item)`: switch to the
    // tab named by the `vj.E0` category (Weapon/Armor/Helm/Ranged/Magic/…) and
    // select the item by list.xml Name (`` = first row). Returns false for an
    // unknown tab (the caller logs; no screen change).
    bool open_at(const std::string& tab, const std::string& item);

    // `Oa.Imb()` (L1181282) minus the pane/`refresh` plumbing the port folds
    // into `render_impl`: `jAa()` refills the item lists and `f5(tab)`
    // re-selects the current tab. Re-reads the catalog + the save snapshot.
    void refresh_items();

    // The live `Oa.Hg` shop tab index (probe/verify read).
    int tab() const { return tab_; }

    // [probe] The `Sb` status line the last render drew (`Ne.Qqb` L93659-93682:
    // MAKING / ORDER / `shopUpgrade{star}{N}`), so `--shop-upgrade-probe` can
    // assert the upgrade label without duplicating the logic.
    const std::string& status_text() const { return last_status_; }
    // [probe] The delivery countdown string the last render drew (`Ne.Ksb`
    // L93581-93589 -> `Xe.qfa`).
    const std::string& countdown_text() const { return last_countdown_; }

    // [probe] `--settings-profile-shop-probe` (vi): drive the REAL `M8` price
    // plate (`Ne.ZYa` L2251 -> `Pa.iwa` L1228) for `it`, so the JS level/
    // availability gate (`shop_detail_buy_available`) is observable end-to-end
    // (not just as a predicate).
    bool probe_purchase_price(App& app, const CatalogItem& it) {
        return purchase_price_plate(app, it);
    }

    // [probe] the shop `Pi` preview (`Oa.Fhb` L2300 -> `Ex(a,7)`): arm it for
    // `it` (the SAME `arm_preview` the TRY press runs) and report the merged
    // body bones + the live `Te.M0()` clip frame. Used to prove the preview
    // advances at the `Te.ia` subframe rate, not one frame per tick.
    bool probe_arm_preview(App& app, const CatalogItem& it) {
        arm_preview(app, it);
        return preview_active_;
    }
    // [probe, authorised] the live preview model's world x (the `Pi` node rider).
    // `--act-probe tryon` logs it at arm / last clip frame / after the return to
    // idle to measure the reported "after the weapon animation the character
    // moves backward" (items 6/12).
    float preview_world_x() const {
        return preview_fighter_ ? preview_fighter_->world_x() : 0.0f;
    }
    // [probe, authorised] Drawn-pose x bounds of whichever model is on screen
    // (TryOn preview, else the idle destination model). `world_x_` is 0 for a
    // display-only preview, so this is the only honest seat metric.
    bool preview_pose_bounds(float& lo, float& hi, float* pivot_x = nullptr) const {
        if (preview_fighter_ &&
            preview_fighter_->debug_pose_x_bounds(lo, hi, pivot_x)) {
            return true;
        }
        if (backdrop_fighter_ &&
            backdrop_fighter_->debug_pose_x_bounds(lo, hi, pivot_x)) {
            return true;
        }
        return false;
    }
    int preview_bones() const { return static_cast<int>(preview_model_.bones.size()); }
    int preview_frame() const { return preview_frame_; }
    // [probe] the preview fighter's current clip name (JS `jc.Ua.name`);
    // used by the SHOPPOSE-compatible equipment-preview differential.
    std::string preview_clip_name() const {
        if (preview_fighter_ != nullptr &&
            preview_fighter_->current_move() != nullptr) {
            return preview_fighter_->current_move()->name;
        }
        return std::string();
    }
    int preview_sub() const { return preview_fighter_ ? preview_fighter_->sub() : 0; }
    bool preview_active() const { return preview_active_; }
    // [FIX TryOn root drift - measured] The preview clip's ROOT MOTION moved
    // the drawn body away from its seat (`[pvpv] pivot` 5 -> 183 on
    // `ShopKnivesSuperSlash`; the frame-38 screenshot put the legs behind the
    // centre scroll) and the TryOn end snapped it back. The JS `Pi` body is
    // seated (`oL(J9)`, a fresh `wd` per state) and does not walk. Pin the
    // drawn body to the pivot captured at the clip start.
    float preview_pin_x_ = 0.0f;
    bool preview_pin_valid_ = false;
    // [probe] advance the ARMED preview `steps` fixed ticks WITHOUT re-arming
    // (the `<Effect>`/`<CreatePlayer>` dispatch runs), then the caller can read
    // the spawned child list. Added for the reported "ranged/magic weapon and
    // effect models are missing/wrong in the shop try-on".
    void probe_tick_preview(App& app, int steps);
    int preview_child_count() const {
        return static_cast<int>(preview_children_.size());
    }
    std::string preview_child_info(int i) const;
    // [probe] posed (drawn-space) position of a bone of the TRY-ON body, so a
    // spawned `<CreatePlayer>` child's seat can be compared with the hand it is
    // supposed to be attached to.
    bool preview_bone_pos(const std::string& name, float& x, float& y) const;
    // [probe] the IDLE backdrop fighter's bone position (see the TryOn
    // hand-back measurement).
    bool probe_idle_bone_pos(const std::string& name, float& x, float& y) const;
    bool probe_idle_ready() const { return backdrop_fighter_ != nullptr; }
    // [probe] the idle backdrop fighter's playhead (`Te.Xh`). The TryOn seat
    // probe samples the idle pose at a FIXED clip phase: `jump_idle` used to
    // compare two arbitrary loop phases, which made the metric load-flaky
    // (measured -7.8..+13.7 against a 5.0 bound) - the idle bob itself moved
    // the pivot between the samples.
    int probe_idle_playhead() const {
        return backdrop_fighter_ != nullptr ? backdrop_fighter_->playhead() : -1;
    }
    // [probe] the idle backdrop's current clip name. The TryOn seat metric
    // only means "same body, same clip": a Magic/Ranged try-on swaps the
    // idle destination to a weapon-less model, so the pivot delta between
    // the two samples is an authored tab-model change, not a snap.
    std::string probe_idle_clip() const {
        if (backdrop_fighter_ == nullptr) return std::string();
        const sf2::scene::MoveDef* mv = backdrop_fighter_->current_move();
        return mv != nullptr ? mv->name : std::string();
    }
    // [probe] the shop screen whose destination idle the backdrop draws
    // (`backdrop_screen_`). A non-weapon TryOn returns to ITS OWN screen
    // (JS `Oa.aa` `Ex(null,6)` with `this.Za.ut()`), so a screen change
    // means the idle model was legally swapped - the seat delta is authored.
    std::string probe_backdrop_screen() const { return backdrop_screen_; }
    // [probe] the one-shot shop-body hide (JS `Oa.sab` L2301 -> `fU`) + the
    // `f5` tab-switch cancel (`this.Ad.LX==7 && this.yS()`).
    bool probe_body_hidden() const { return body_hidden_; }
    void probe_set_body_hidden(bool v) { body_hidden_ = v; }
    // JS `Oa.f5` L2287 `this.Ad.LX==7 && this.yS()`: end a live TryOn preview
    // (`Ad.$Ma(); this.fU(); Oya=!0`) — also clears the one-shot `body_hidden_`
    // (a tab switch must NOT leave the shop body hidden).
    void cancel_preview();
    // [probe] arm the preview for `it` and advance it `steps` fixed ticks
    // (plus the arm's own `Pi.Ex` tick); returns the `Te.M0()` clip frame.
    int probe_preview_frame_after(App& app, const CatalogItem& it, int steps);
    // [shop TryOn effects] JS `Pi.ia` -> `wd.ia` -> `Te.ia` dispatches the TryOn
    // clip's `<Effect>`/`<CreatePlayer>` rows. These tick/spawn/draw the preview
    // effects and the spawned child models (the magic bursts live on the child's
    // clips). Called from `update_impl` and `render_impl`.
    void preview_fx_tick(App& app);
    void model_fx_tick(App& app, sf2::scene::Fighter& fighter,
                       const std::vector<sf2::scene::OwnedItem>& owned,
                       const sf2::scene::Model& fallback_model, int frame);
    void backdrop_fx_tick(App& app);
    void preview_fx_draw(App& app, sf2::render::Renderer& ren, bool background);
    void preview_children_draw(App& app, sf2::render::Renderer& ren);
    // [probe] scroll the list so `row` is centred and run the `Gg.aa` (L1886)
    // centre-band auto-selection (two passes: arm + apply, the JS `Oha`
    // deferral); returns the resulting `sel_`.
    int probe_scroll_select(App& app, int tab, int row);

    // [probe] the player body the shop/dojo `Pi` backdrop draws — JS `p.o.Ca`
    // after `setItem` -> `Ca.hk` + `Ca.cM` (L134620). `probe_sync_model`
    // re-merges it from the save (the same path a buy/equip runs).
    void probe_sync_model(App& app);
    int player_model_bones(App& app) const;
    int player_model_tris(App& app) const;

    // [probe, authorised] shopflow: the item rows of `tab` exactly as
    // `shop_tab_rows(items_, tab)` gives them (the visible list the grid
    // draws), so a report can assert which items the player can see/select.
    int probe_row_count(int tab) const;
    // [probe] the current row selection (`sel_`), for the wheel step check.
    int probe_sel() const { return sel_; }
    std::string probe_row_name(int tab, int row) const;
    // [probe, authorised] the fighter the last render would draw (the TryOn
    // preview while it is live, else the idle backdrop); null when nothing is
    // drawn — the "the character model just disappeared" measurement.
    const sf2::scene::Fighter* probe_drawn_fighter() const;
    // [probe, authorised] true when the idle backdrop is built and will be
    // painted (`draw_destination_model`'s `ok`); false = "the character model
    // disappeared" without needing to read the framebuffer.
    bool probe_backdrop_drawn() const { return backdrop_fig_ok_; }
    // [probe, authorised] the shop preview's frame / active state (TryOn).
    bool probe_preview_live() const { return preview_active_; }
    // [probe, authorised] run the TRY/EQUIP/UNEQUIP plate for the SELECTED
    // row — the same block the press handler runs (`Oa.Fhb` L2300), so the
    // equip path can be driven without OS input.
    bool probe_press_try(App& app);
    // Probe: the ruby "ImmediatelyDelivery" plate press for the SELECTED row
    // (JS `aZa` L72434 -> `Pa.gwa`/`hwa`/`Oda`).
    bool probe_instant_deliver(App& app);

private:
    // `Oa.Fhb` (L2300) body: owned -> `xa.$o` equip / `xa.Qxb` unequip, else
    // `this.Ex(a,7)` TryOn preview + `sab()` body hide. `sel` is the row index
    // the preview arms the buy plate on (`buy_armed_`).
    void press_try_plate(App& app, const CatalogItem& it, WarriorSave& w, int sel);
    std::vector<CatalogItem> items_;
    int hover_ = -1;      // grid cell hover (row index within the tab)
    int sel_ = 0;         // selected grid row (JS `Oa.xA`/`Za.Ac` L2296)
    // `Gg.aa` (L1886) AUTO-selection: every frame the scroller picks the cell
    // within 30 px of the list centre (`Math.abs(c.Qk)<30 && this.Ac!=c`) and
    // sets `this.Oha=!0`; the NEXT frame fires `vK.Z(Ac)` -> `Oe.Cp` ->
    // `this.xA.Z(item)` -> `Oa.xA` (L2296) which refreshes the detail panel
    // (`Jyb`/`Qma`/`z6`/`DU`). So scrolling updates the name/price WITHOUT a
    // click. `auto_sel_row_` = JS `Ac`; `auto_sel_pending_` = JS `Oha`.
    int auto_sel_row_ = -1;
    bool auto_sel_pending_ = false;
    int side_hover_ = 0;  // 0 = none, 1 = detail action button (JS `Up`)
    std::int64_t money_logged_ = 0;
    // --- `Gg` list scroll (JS L1883-1893): drag + momentum + snap --------
    // The `Oe` viewer's cell list is the JS `Gg` scroller: `scroll_y_` =
    // `ei.node.ra` (list-container y relative to the viewer top, shifted by
    // the drag), `scroll_vel_` = `ub`, `scroll_target_` = `targetY`,
    // `scroll_state_` = `state` (0 idle / 1 drag / 2 target lerp). The
    // top/bottom clamps mirror states 4/5 (`gj=uz` first-centred /
    // `gj=-last.ra+(size.y-last.h)/2` last-centred). Init re-runs when the
    // tab or row count changes (`Gg.VK` L1891).
    float scroll_y_ = 0.0f;
    float scroll_vel_ = 0.0f;
    float scroll_target_ = 0.0f;
    int scroll_state_ = 0;
    int scroll_tab_ = -1;
    int scroll_count_ = -1;
    float drag_start_ = 0.0f;  // `Fq` (pointer y at grab)
    float drag_base_ = 0.0f;   // `gj` (list y at grab)
    float drag_delta_ = 0.0f;  // `p_` (drag displacement, L1888)
    float drag_prev_ = 0.0f;   // previous local y (velocity source)
    float drag_vel_ = 0.0f;    // `ub = jM[0].y*.01` (L1888) -> fling
    // [FIX player report "ползунок не двигается"] The `fk` slider thumb on the
    // right rail: the DRAWN `slider` sprite rect (`fk.Un`), derived from
    // `scroll_y_`/`lo`/`hi` every update so it follows the list (`fk.JT(cu)`),
    // and hit-tested so it can be dragged (`scroll_state_ == 7`).
    float thumb_x_ = 0.0f;      // centre x
    float thumb_y_ = 0.0f;      // top edge
    float thumb_w_ = 0.0f;
    float thumb_h_ = 0.0f;
    float thumb_rail_y_ = 0.0f;  // track top (`scroll.content` top)
    float thumb_rail_h_ = 0.0f;  // track height (`fk.size.y` = `Xy`)
    float thumb_cu_ = 0.0f;      // `fk.value` / `Gg.cu` (0..1 list ratio)
    float thumb_grab_ = 0.0f;    // `fk.Fq` (pointer offset inside the thumb)
    bool thumb_valid_ = false;
    // Shop tabs (JS `vj.E0` category ids 1..5 → `vj.ifa` tab lists, Oa L1168).
    // tab_ indexes kShopTabs (0 = Weapon); tab_hover_ is the tab hover.
    // seen_ is the last save snapshot (owned/equipped markers, refreshed in
    // update — render never touches disk).
    int tab_ = 0;
    int tab_hover_ = -1;
    WarriorSave seen_;
    // Buy confirmation (display-only): last bought item + the screen time
    // until which the confirmation line shows.
    // (The old green `confirm_`/`confirm_until_` post-purchase toast was an
    // invention: JS `Pa.iwa` L1228 renders no caption on success. Removed.)
    // --- `Pi` purchase panel (`Oa.Fhb` L2300 unowned branch) --------------
    // `Oa.Fhb` L2300: unowned -> `this.Ad.qr.addListener(this.yS);
    // this.Ex(a,7); this.Ad.aa(L.K.sk.Bm); this.sab()`, with `this.Ad=new Pi`
    // (L2291). The panel's CONFIRM control is the `M8` GoldButton (`Ne.Wub`
    // L2254 `kL(this.M8, Aa.jp(), …)` = `EButtonGreen` + the `p.o.Vf` gold
    // icon): the quest buy (`Ao` L1119-1120) wires exactly `M8.pa` ->
    // `Ao.Qg` -> `Pa.iwa(b)` + `xa.$o` + `rb.U3()` (snd_buy). `Oa.yS` L2300
    // (fired from `Pi.qr`/`Jc.qr`) is the close: `Ad.$Ma(); fU(); Oya=!0`.
    // `buy_armed_` = the row index whose panel is open, -1 = plain detail.
    int buy_armed_ = -1;
    // JS `p.o.qC` (world ctor L247: `u.ka(a.attributes.get("ShowUpgrades"),false)`
    // on the WARRIOR node — a SAVE attribute; `users_default.xml` ships
    // `ShowUpgrades="0"`). The second half of the upgrade-button gate
    // (`this.k9 && p.o.qC`, `Ne.Wub` L2255). The port's `WarriorSave` does not
    // carry it, so it is read from the save file once per `refresh_items`
    // (the JS reads it once at world construction — this is no more dynamic).
    bool show_upgrades_ = false;
    // --- Backdrop = the persistent dojo scene ----------------------------
    // JS `Oa extends ma` (L2285) is an overlay on the running dojo location,
    // so the oracle `shop_tab1..5`/`shop_detail` captures show the dojo
    // interior + the `FightNone` idle figure behind the shop UI
    // (PORT_AUDIT_UI §2.4; the old `_0015_bg` sky sprite was the wrong art).
    // Rendered with the same `assets.dojo` layer stack + `ma.Sya` framing as
    // the DojoScreen hub (`Tf.init`/`Tf.Ea` L1971-1972).
    std::unique_ptr<sf2::scene::Fighter> backdrop_fighter_;
    bool backdrop_fig_tried_ = false;
    bool backdrop_fig_ok_ = false;
    // [FIX shop TryOn per item type] The SINGLE `<Screen>` id the `Pi` body is
    // in (`Pi.hfa(item type)` -> `Ca.ul`), which gates the peaceful stance
    // moves: ShopWeapon for the equipped weapon, ShopArmor/ShopHelm/
    // ShopMissile/ShopMagic for that item — exactly one per entry, like the JS.
    // The old resolver passed all eight screens at once, so the equipped
    // weapon's `*StartStance-Left` (Priority 10-21) always beat
    // `ShopArmor`/`ShopHelm`/`ShopRanged*`/`ShopMagic*` (Priority 1).
    std::string backdrop_screen_ = "ShopWeapon";
    // The screen of the item currently being tried on (`Oa.Fhb` -> `Ex(a,7)`),
    // re-used by the end-of-try-on restore (`Oa.aa` -> `Ex(null,6)`).
    std::string preview_screen_ = "ShopWeapon";
    const sf2::data::anim_clip* backdrop_idle_ = nullptr;  // owned by FightAssets
    const sf2::scene::MoveDef* backdrop_move_ = nullptr;   // owned by FightAssets
    // The `StartIdleStance` idle LOOP the `PeacefulStart` draw transitions to
    // on its `AnimationEnd` (JS `FistsStartStance-Left` carries NO
    // `<AnimationEnd>`; the selector then picks the highest-priority move with
    // `<Events><AnimationEnd/></Events>` + matching `CurrentAnimation` =
    // `FistsStartStanceIdle-Left`/`KnivesStartStanceIdle`, which re-selects
    // ITSELF on its own end). Restarting the DRAW every loop was the reported
    // "shop replays the intro and drifts off-screen".
    const sf2::data::anim_clip* backdrop_idle_loop_ = nullptr;  // owned by FightAssets
    const sf2::scene::MoveDef* backdrop_move_loop_ = nullptr;   // owned by FightAssets
    // --- `Pi` try-on preview (`Oa.Fhb` L2300 unowned -> `Ex(a,7)` L2301) ----
    // The unowned press wears the item on the `Pi` model and plays its `TryOn`
    // clip (JS `iz.XBa("TryOn")=7` L444) BEFORE any purchase; the buy is the
    // `M8` plate (`Pa.iwa` L1228 / `ZYa` L2251) wired from the panel below.
    // The body is merged into `preview_model_` (this screen's storage), so the
    // shared FightAssets::merged — the dojo/fight body — is never rebuilt.
    std::unique_ptr<sf2::scene::Fighter> preview_fighter_;
    sf2::scene::Model preview_model_;
    const sf2::data::anim_clip* preview_clip_ = nullptr;  // owned by FightAssets
    int preview_frame_ = 0;
    bool preview_active_ = false;
    // JS `Pi` runs the FULL `Te.ia` (`Pi.ia` -> `wd.ia`), so a TryOn clip's
    // `<Effect>` and `<CreatePlayer>` actions fire exactly like the fight.
    // The magic bursts are on the SPAWNED child's clips
    // (`ShopMagicTryOnMassBombStart/Middle/End`), so the preview needs both a
    // screen-owned effect container and the child fighters.
    struct PreviewChild {
        sf2::scene::Fighter fighter;
        const sf2::scene::MoveDef* move = nullptr;
        const sf2::data::anim_clip* clip = nullptr;
        int frame = 0;
        bool active = false;
        std::string name;  // `<CreatePlayer Name>` (`aK`, used by child conditions)
        // The child's own resolved item set (`wd.h7a(items)`): `<CreatePlayer>`
        // copies the spawner's magic/ranged item into it. Action `<Conditions>`
        // (`<Item Type="Weapon" SubType="EnergyBall"/>` ...) are evaluated
        // against THIS set, exactly like the fight's `dispatch_move_actions`.
        std::vector<sf2::scene::OwnedItem> items;
    };
    std::vector<PreviewChild> preview_children_;
    // The preview body's OWN item set (`Pi.Ex` swaps the tried item INTO its
    // slot), used to resolve a `<CreatePlayer CopyParentType=..>` child's
    // weapon exactly like the spawner's kit.
    std::vector<sf2::scene::OwnedItem> preview_owned_;
    sf2::scene::MagicEffects preview_fx_;
    bool preview_fx_loaded_ = false;
    // Equipped-preview backdrop (`$o EQUIP` -> `Ex(null,6)`): its
    // ShopPeacefulStart move can spawn `<CreatePlayer>`/`<Effect>` rows
    // (ShopRangedKunaiPlayer -> thrown weapon child, ShopMagicFireAuraPlayer
    // -> mgc_effect_fire_aura). It shares the TryOn containers while
    // `!preview_active_` and caches the worn item set (invalidated on equip).
    std::vector<sf2::scene::OwnedItem> backdrop_owned_;
    bool backdrop_owned_dirty_ = true;
    const sf2::scene::Fighter* backdrop_fx_owner_ = nullptr;
    // JS `Oa.sab` L2301 -> `Bcb()` L2301 (`switch(this.Hg){case 1:case 2:return
    // !1; default:return !0}`): a TryOn press on a NON-armor/helm tab HIDES the
    // shop body (`this.bB.node.Rc(!1)`) and shows only the `Pi` model; `fU()`
    // L2301 (`bB.node.Rc(!0)`) restores it on the clip end (`Oa.yS`). This is a
    // ONE-SHOT state set at the press, NOT a per-frame `tab_` test — the old
    // `preview_active_ && tab_ != 1 && tab_ != 2` render condition re-evaluated
    // the CURRENT tab, so switching to the weapon tab after an armor/helm try-on
    // hid the UI (the reported bug).
    bool body_hidden_ = false;

    // `Oa.Fhb` L2300 unowned -> `this.Ex(a,7)` (L2301): build the preview body
    // wearing `it` and load the item's `TryOn` move clip. Preview-owned
    // storage; no shared asset is touched.
    void arm_preview(App& app, const CatalogItem& it);

public:
    // `Ne.ZYa` L2251 (`Pa.iwa(this.Ch) && p.o.xa.$o(this.Ch,!0)`) = the shop's
    // BUY + EQUIP at the `M8` price plate, gated by `Pa.iwa` L1228
    // (`p.o.Tb >= a.jp()`, else `v.Bv(a,2)`). Returns true when accepted.
    bool purchase_price_plate(App& app, const CatalogItem& bit);
    // `Ne.Ehb` case 2 L2254 -> `bka(0, Aa.nn())` -> `Pa.EYa` L1228: the `pVa`
    // RubyButton buys with the Ruby/crystal balance (`p.o.fd`).
    bool purchase_gem_price_plate(App& app, const CatalogItem& bit);
public:
    // JS `Xc.$hb` L39348-39356: the price-plate press does NOT charge — it
    // opens `Wb.openDialog(350, new kv(action, currency, price, cb, delivery))`
    // (`ph extends od`, L81749-81872: title `dlgBuyTitle`, body `dlgBuyMessage`
    // + `dlgCurrencyQuestion{icon}{price}?`, plates `shopBuy` / `CANCEL`); only
    // the dialog callback (`ZYa` -> `Pa.iwa`) deducts money, saves and fires
    // `QUEST_EVENT_PURCHASE`.
    bool open_buy_confirm(App& app, const CatalogItem& bit, bool ruby = false,
                          bool upgrade = false, int upgrade_tier = 0);
    // [FIX "не хватает денег" dialog — player screenshot 4] `Pa.iwa` failure
    // (`Bv(a,2)`) shows Мэй's notice: `characterMay` title, the
    // `dlgNotEnoughGoldMessage` body with her portrait, a Dark CANCEL and a
    // GREEN BUY plate. The port only logged the failure before.
    bool open_not_enough_dialog(App& app, const CatalogItem& bit, bool ruby = false);
    bool not_enough_dialog() const { return not_enough_; }
    bool buy_confirm_open() const { return buy_confirm_; }
    // The confirm plate (probe/verify) — runs the deferred purchase.
    bool buy_confirm_accept(App& app);
    void buy_confirm_cancel() {
        buy_confirm_ = false;
        buy_ruby_ = false;
        buy_upgrade_ = false;
    }
    // [probe] the dialog's plate centres, so the driver presses what it drew.
    bool buy_confirm_plates(App& app, float& ok_x, float& ok_y, float& cancel_x,
                            float& cancel_y);

private:
    bool buy_confirm_ = false;
    std::string last_status_;  // [probe] the `Sb` line of the last render
    std::string last_countdown_;  // [probe] the `Tl` countdown of the last render
    // JS `Ne.EUa = v.lAa()` (L72282, L39631): the GOLD `RealMoneyItem` rows
    // from the full catalogue, sorted by `aJ()`. `Ne` is constructed once in
    // the shop init, so the order is a shop-entry snapshot. `v.UAa` ranks the
    // selected item among the BONUS rows (sorted by `C0()`) and indexes this
    // list, so the order and the membership both matter.
    std::vector<std::string> eua_gold_;
    CatalogItem buy_item_;
    // [FIX D1 ruby confirm] the currency the open confirm dialog charges
    // (`Pa.EYa` ruby vs `Pa.iwa` gold) — without it the accept path always
    // charged gold (econ_sweep D1: crystal-only rows granted free).
    bool buy_ruby_ = false;
    // [FIX D2 upgrade confirm] the open dialog is an UPGRADE transaction
    // (`Ehb` cases 8/9 -> `transaction` -> `$hb`): accept routes to
    // `Pa.DYa`/`Pa.FYa` at this tier instead of the buy plates.
    bool buy_upgrade_ = false;
    int buy_upgrade_tier_ = 0;
    std::shared_ptr<EngineDialog> buy_dlg_;
    // the visible dialog is the "not enough money" notice, not the buy confirm
    bool not_enough_ = false;
};

// The Profile — native `vb` (JS L2189-2201, `dJ()==7`): a tabbed screen with
// the `cs` bottom tab strip (L2188: 4 `Le` on the profile atlas id 258,
// `Tw=[0,1,2,3]`). The active sub-view docks into the real `vb.layout`
// `a = b.fn(.75)` viewer rect (L2195). Tab routing mirrors `vb.hla`
// (L2190-2193): 0 -> `Rl=ds` (POWERLEVELING_SLIDER L2227) + the `XB=ei`
// header (`ivb()`); 1 -> `qv=es` (SKILLS_SLIDER L2239, `To.kOa`=11 L2201);
// 2 -> `Zr=fs` (ACHIEVEMENT_SLIDER L2213); 3 -> `lv=gs` (SEALS_SLIDER L2231).
// Tab 1 folds the Moves/skills list. Tab 3 (SEALS) is ported from the
// derivable `gs.uZ` filter (`p.o.xa.hJ(I.Vr)`, L2231): the save's owned
// `Type="Seal"` catalog rows, drawn with the `js` cell (`js.ba` L2232
// `oe(a.fileName)`). Tab 0 (PERK TREE) is ported: `ds.uZ` L2227 reads
// `id.ht().tH` tiers built by `bya`/`dPa`/`cPa` (L1353-1357) from the
// `character_progress.xml` `<PerkTree>` (asset 1315, `td.Vib` L1160
// `id.ht().parse(f)`) joined with `perks.xml` (`v.Rg`, asset 310) and the
// save's `<PerkHistory>` (`p.o.co.KS.Oa`); each tier is the `tk` compare
// cell (`Rx` arrows + two `uk` level badges, L2217-2222). Tab 2
// (ACHIEVEMENTS) is ported: `fs.uZ` L2214 lists `v.uv.tI` groups (`Iv`
// L1175, from `achievements.xml` asset 1356 via `td.Adb`/`Fib` L1160)
// joined with the save `<Counters>`/`<Achievements>` (`p.o.yi` = `yt.parse`
// L294, read at `this.yi.parse(a)` L250) through `cab` (L2216), rendered by
// the `hs`/`is` cell (L2209-2213). The `tk`/`is` atlas art (profile 258/270)
// is ASTC; a genuine frame miss falls back to the flat row (the same
// never-silent rule as the rest of the shell). The invented equipment slot
// list + owned grid were removed (PORT_AUDIT_UI §3 #19, §4 #6): JS moves
// equip into the shop detail panel (`$o`) — now implemented in ShopScreen.
class EquipmentScreen : public Screen {
public:
    explicit EquipmentScreen(ScreenManager& mgr);

    ScreenId id() const override { return kScreenProfile; }

    // [FIX "the FPS dropped a lot"] The profile paints the same full-bleed
    // `Pi.Qa` backdrop as the shop (`draw_destination_backdrop`), so the
    // screens below it are invisible; see `ShopScreen::covers_below`.
    bool covers_below() const override;

    // [probe] the active sub-tab (`vb.hla`), so `--profile-tab-probe` can assert
    // the reopen-on-last-tab behaviour (`vb.init` L91016).
    int tab_index() const { return tab_; }
    // [probe] the `$r` panel move the last frame showed (`shown_move`), so a
    // programmatic `rF` focus can be asserted.
    std::string probe_shown_move() const { return shown_move(); }

    // [probe] force the Seals-tab selected cell (`--seal-probe` measures the
    // `gs.Cp` alpha split by switching it); -1 = the derived `Gg.aa` cell.
    void set_seal_sel_for_test(int i) { seal_sel_ = i; }
    // [probe] the Seals-tab cell's screen centre (same `Gg` geometry the
    // update uses), so `--act-probe profile` can inject the tap.
    bool seal_row_center(int i, float& x, float& y) const;

    // [probe] force the Achievements-tab selected cell and report the first
    // claimable row (`--achiev-probe` measures the `as.nv` plate position).
    void set_achiev_sel_for_test(int i) { achiev_sel_ = i; }

    // [probe] select a Moves-tab row by NAME (`--moves-damage-probe` shows the
    // `$r.Ku` breakdown of a damaging move). Returns false when absent.
    // [probe] select a perk-tree cell by NAME (`--perk-probe`).
    bool select_perk_by_name(const std::string& name) {
        for (std::size_t i = 0; i < perk_rows_.size(); ++i) {
            if (perk_rows_[i].name == name) {
                perk_sel_ = static_cast<int>(i);
                return true;
            }
        }
        return false;
    }

    // [probe] selects a Moves row by NAME and centres it (the panel follows
    // the centred cell, JS `Gg.aa`/`es.Cp`).
    bool select_move_by_name(const std::string& name);
    // JS `Gg.aa` L61487: the Moves selection is the cell at the list centre
    // (30 px rule), not the last pressed row.
    int current_move_sel() const;
    void center_move_row(int i, bool instant = true);
    void center_seal_row(int i, bool instant = true);
    // JS `vb.hla`'s per-sub-view `zha()` (L70433): clear the Moves/Seals
    // "new" flags (and focus the first new trick) on tab entry. Shared by the
    // user press and the programmatic `rF` path (`select_tab`).
    void profile_enter_zha();
    bool move_row_center(int i, float& x, float& y) const;
    int first_claimable_achiev() const {
        for (int i = 0; i < static_cast<int>(achiev_rows_.size()); ++i) {
            if (achiev_claimable(i)) return i;
        }
        return -1;
    }
    // [probe] `Ed.aa`/`Ed.JE`: the tapped achievement cell selection and its
    // row-rect centre, so `--achiev-probe` can press a row through the REAL
    // pointer path and assert the panel selection changed.
    int achiev_sel() const { return achiev_sel_; }
    bool achiev_row_center(int i, float& x, float& y) const;

    void update_impl(float dt) override;
    void render_impl(App& app) override;

    // `vb.rF(a,b)` (L1131579): `this.hla(a)` (select profile slot `a`) then
    // `this.jq.Dr(b)` (focus item `b`). `slot` is `To.hOa(vj index)`; returns
    // false when the slot has no shell tab (the shell renders 4: 0..3).
    bool select_tab(int slot, const std::string& focus);
    // The live profile tab index (probe/verify read).
    int tab() const { return tab_; }
    // --- [probe] `--tutorial-learnperk-probe` ----------------------------
    // The `uk` selected perk cell (`vb.uj`, L2198) and the armed improve
    // press (`vb.Jzb` case 1 -> `perk_buy`). Read/press from the probe.
    int perk_sel_for_test() const { return perk_sel_; }
    void perk_press_for_test() { if (perk_sel_ >= 0) perk_buy(perk_sel_); }
    // [probe] Select a perk ROW BY NAME and run the same write the armed
    // improve press performs (`perk_buy`). Used by `--tutorial-real-verify` to
    // prove the LEARN_PERK lesson persists `<Perks><Perk ...>` into the save
    // (bug 10: `DoubleSweep` is locked by `<Perk Name="PERK_DOUBLE_SWEEP"/>`).
    bool perk_press_named_for_test(const std::string& name,
                                   std::size_t* rows_out = nullptr) {
        if (rows_out != nullptr) *rows_out = perk_rows_.size();
        for (std::size_t i = 0; i < perk_rows_.size(); ++i) {
            if (perk_rows_[i].name != name) continue;
            perk_sel_ = static_cast<int>(i);
            perk_buy(perk_sel_);
            return true;
        }
        return false;
    }

    // --- [probe] `--settings-profile-shop-probe` (ii) --------------------
    // The folded Moves tab selection (`vb.uj` L2198 -> `umb`/`$r.refresh`
    // L2183/L2234). `select_move` performs the SAME `move_sel_ = index`
    // assignment `update_impl`'s captured-hit test performs (the `vb.hqb`
    // L2198 click); `shown_move` returns exactly the name the `$r` right
    // panel draws (the SELECTED row, not `move_rows_.front()`).
    void select_move(int index);
    std::string shown_move() const;
    int move_row_count() const { return static_cast<int>(move_rows_.size()); }
    int achiev_row_count() const { return static_cast<int>(achiev_rows_.size()); }

    // --- [probe] `--tutorial-showblock-probe` --------------------------------
    // Did the ShowBlock avatar move-preview actually RUN and publish its
    // animation end (the JS `Ad.kg` path), rather than the `aDa()==null`
    // immediate-resume fallback? Latch, cleared when the beat is not parked.
    bool block_preview_completed() const { return block_preview_completed_; }
    // Did the lesson ARM the `$r.Op` VIEW plate and is it still waiting for the
    // press (the JS `a.tk`/`a.Vg(!0)` state)? Proves the preview does NOT
    // start on its own.
    bool show_armed() const { return show_armed_; }
    // The `$r.Op` VIEW plate's FACE rect (`$r.ba` L92736-92742) — the SAME
    // rect the renderer draws, the hit test presses and the quest highlight
    // outlines (the shop's `highlightButton` rect-tracking pattern).
    static void show_plate_rect(float* cx, float* cy, float* w, float* h);

    // --- [probe] `--profile-avatar-probe` ---------------------------------
    // The persistent `Pi` avatar (`vb.Ad` = `new Pi`, L2196): the player's
    // worn hero (`Pi.Lb`) playing its idle clip. `avatar_bones` /
    // `avatar_clip_frames` identify the model + clip; `avatar_frame` advances
    // every update (the JS `Pi.ia` -> `Jc.ia()` pose), proving the avatar is
    // ANIMATED rather than a static frame-0 backdrop.
    int avatar_bones() const { return static_cast<int>(avatar_model_.bones.size()); }
    int avatar_clip_frames() const {
        return avatar_clip_ != nullptr ? static_cast<int>(avatar_clip_->frames.size()) : 0;
    }
    int avatar_frame() const { return avatar_frame_; }
    std::string avatar_clip_name() const { return avatar_clip_name_; }
    bool avatar_ready() const { return avatar_ok_; }
    // [probe] The avatar render anchor's world x/y (`Fighter::world_x/y`,
    // i.e. JS `Dl.Fe().ma` = the `<PivotNode>` anchor the model is drawn on).
    // The `--profile-avatar-probe` idle-loop block samples these across a loop
    // to prove the anchor stays put (`Gka` in-place loop, NO `oL` re-seat).
    float avatar_world_x() const;
    float avatar_world_y() const;
    // The `$r.Op.pa` -> `Ad.kg` two-stage chain (`$r.mhb` L1150052 -> `vb.Zkb`
    // L1131024 -> `vb.DK` L1131507 -> `Pi.kg` -> `vb.lS` L1131503).
    // `trigger_show` performs the SAME `start_show` the VIEW click runs.
    bool trigger_show(App& app);
    bool show_chain_completed() const { return show_completed_; }
    bool show_running() const { return show_vp_ != 0 || show_playing_; }
    int show_move_frames() const { return show_move_frames_; }

    // The folded Moves tab row (JS Profile sub-view `qv`; same rule as the
    // deleted standalone MovesScreen — build_move_list_locks over the save's
    // owned items, display only).
    struct MoveRow {
        std::string name;
        std::string type;
        int priority = 0;
        // JS `Ru` (L1253) fields added by `Fa.Ueb` L712 from the move's
        // `<Profile>` child: `image` = `Ye.qI(Icon)` (the `skills` atlas
        // frame, drawn by `ls`/`Ed.ZL` L2203), `keys` = `KeysDescription`
        // (`ls.ymb` L2238 label), `rank` = `v4` (the `es.uZ` L2239 order).
        std::string image;
        std::string keys;
        // JS `ls.nca` (L92872-92887): the move's `<Keys>` entries as
        // (key type id 1..14, press 1=Tap/2=Hold/3=Release) — the `Ck` icon
        // list the row draws (`Vf.Ij`/`Vf.X8a`, `ls.ba` L92826-92835).
        std::vector<std::pair<int, int>> key_spec;
        // JS `ls.jea()` (L92846-92860): the move's ATTACK interval damages
        // (`Tp.Yq.va.xb` entries with `type == 4`), in document order. The `$r`
        // panel prints them as `<image>ComboButtons/base_damage</image>NN`
        // runs (`$r.l6a` L92753-92775).
        std::vector<float> damage_list;
        int rank = 0;
        // `ra.Ul` (L712) document order - the STABLE tie-break of the
        // `es.uZ` (L2239) `pb(a.v4,b.v4)` sort when `Rank` values are equal.
        int order = 0;
    };

    // One `gs` seal row (JS `gs.TA` entries, L2231; cell `js` L2232). The
    // cell (`js.j5` L2233) draws ONLY the `oe(a.fileName)` image — there is
    // no name/count text in the JS. `a.fileName` is the list.xml `Image`
    // attribute (`pL` L322 `this.fileName = a.attributes.get("Image")`).
    struct SealRow {
        std::string name;   // list.xml Item Name (the `gs.TA` identity)
        std::string image;  // list.xml `Image` == the JS `a.fileName`
        // list.xml `Description` = the JS def `text` the `bs` panel prints
        // (`bs.refresh` L92570-92573: `le.V(Y.na(this.ib.text))`).
        std::string description;
    };

    // One `ds` perk-tier row item (JS `id.ht().tH` tiers of `Ih`, L1353/2227;
    // the `tk` cell L2217-2222 shows up to two per tier). `tier` = the
    // PerkTree `<Level Value>`; `kind` = the XML tag ("Perk"/"Upgrade",
    // `id.k7a` L1355); `learned_level` = the save `<PerkHistory>` level
    // (`p.o.co.KS.Oa`); `available` = `Mw.K1()` (L1358).
    struct PerkRow {
        int tier = 0;             // PerkTree <Level Value>
        std::string name;         // perk Name (perks.xml / character_progress.xml)
        std::string kind;         // "Perk" (type 1) or "Upgrade" (type 2)
        std::string image;        // perks.xml Image ("Icons01.IconAvenger")
        std::string description;  // perks.xml Description key
        // `Ih.move` (`Be.parse` L55461-55462): the perk's `<Perk Move="..">`
        // attribute (character_progress.xml). `Zr.aBa()` (L92299-92307) resolves
        // it against the move list and `Zr.nca` (L92172-92187) draws THAT
        // move's `<Keys>` as the panel's key icons.
        std::string move;
        int learned_level = 0;    // save progression level (0 = not learned)
        bool available = false;   // Mw.K1
        int upgrade_max = 0;      // `Lc.Tc` (`Be.Tc`): the def's max
                                  // UpgradeLevel value (character_progress.xml
                                  // `<UpgradeLevel Value>`; written as `Ji.Ce`)
        // `Ih.type` (`id.f8a` L1357): 1 = Perk, 2 = Upgrade (0 = neither).
        int type = 0;
        // `Ih.Be` (L1371) — the `uk` cell state machine (L2222/L2224). Built
        // by `id.bya`/`Txb`/`dzb` (L1353-1356): 0 = learn target, 1 = sibling
        // at a learned tier, 2 = the learned cell, 3 = owned/placeholder.
        int state = 3;
        // `Ih.PQ()` = `Lc.Tc` (L1371): the matched `UpgradeLevel` def
        // (`j0a` L1190). `e8a`/`lnb` (L1353-1357) leave `history_count+1`
        // while defs remain, else 0 (the base def `Tc=0`, L1328-1329).
        int pq = 0;
        // `p.o.co.KS.Oa` records for this name (`id.cPa` L1353).
        int history_count = 0;
    };

    // One `fs` achievement row (JS `fs.El` of `Ba(def, value)`, L2214-2216;
    // cell `is` L2212). Definition from achievements.xml, value from the
    // save `<Counters>`/`<Achievements>` join.
    struct AchievRow {
        std::string name;         // Achievement Name (lang key)
        std::string description;  // Description (lang key, `{n}` placeholders)
        std::string icon;         // Icon ("Achievements01.ach_x" -> '/' path)
        int target = 0;           // CounterValue (`xw.counter`)
        int value = 0;            // displayed progress (`is.QZ`)
        bool completed = false;   // `xw.completed` (`yt.Yua` L297) / value>=target
        int money_prize = 0;      // MoneyPrize (`xw.AE`)
        int bonus_prize = 0;      // BonusPrize (`xw.dP`)
        bool reward_available = false;  // `xw.yj` (`Ir` L1248)
    };

    // The `Xd` slider's `Gg` vertical scroll state (JS `Xd` ctor L2184:
    // `this.scroll = new Fg(500,800,0,30)` + `this.Pa = new Gg`; the scroller
    // is `Gg.aa` L1886-1890, the cell list `Gg.ba` L1884-1885). Each sub-view
    // (`ds`/`es`/`fs`/`gs`) owns its own `Fg`+`Gg`, so the port keeps one
    // instance per tab. `y` = `ei.node.ra` (offset from the `Gg` list top);
    // at rest `y == uz` (`Gg.ba` L1885) centres the first cell. The drag
    // fields mirror `Gg.aa` case 1 (`Fq`/`gj`/`p_`/`ub`).
    struct ListScroll {
        float y = 0.0f;           // `ei.node.ra`
        float vel = 0.0f;         // `ub` (momentum, px/step)
        float target = 0.0f;      // `targetY` (state 2)
        int state = 0;            // `state` (0 idle / 1 drag / 2 snap)
        float drag_start = 0.0f;  // `Fq`
        float drag_base = 0.0f;   // `gj`
        float drag_delta = 0.0f;  // `p_`
        float drag_prev = 0.0f;
        float drag_vel = 0.0f;
        int count = -1;           // cell count the current `y` was built for
    };
    ListScroll list_scroll_[4];
    // The `Gg` list geometry (native px) for one tab: `left/right/top/list_h`
    // bound the drag capture + the `Gg` rect, `uz`/`[lo,hi]` are the
    // `Gg.ba` (L1885) centre offset and the `Gg.aa` clamps (L1887-1890),
    // `pitch`/`cell_h` the row step/height, `nrows` the cell count.
    struct ListGeom {
        float left = 0.0f, right = 0.0f, top = 0.0f, list_h = 0.0f;
        float uz = 0.0f, lo = 0.0f, hi = 0.0f;
        float pitch = 0.0f, cell_h = 0.0f;
        int nrows = 0;
    };
    // Advances the active tab's `Gg` scroller from `app().pointer()` (`Gg.aa`
    // L1886-1890 drag/momentum/snap), then `Gg.ba`'s clamp.
    void advance_list_scroll(int tab, const ListGeom& g);
    // --- [probe] `--settings-profile-shop-probe` (vii) ---------------------
    // The live list offset (`ei.node.ra`) for a tab, and a synthetic drag fed
    // through the SAME `Gg.aa` path `update_impl` runs (down -> move ->
    // release), for the headless scroll assertion.
    float list_scroll_y(int tab) const {
        return list_scroll_[tab >= 0 && tab < 4 ? tab : 0].y;
    }
    void probe_list_scroll(int tab, double y0, double y1);

    // JS `Hya` L70589-92: the SEALS tab (`gs`) is enabled only when the
    // player owns at least one seal (`lv.TA.length > 0`); otherwise the tap is
    // swallowed and the button is drawn at 0.5 opacity.
    std::size_t seal_count() const { return seal_rows_.size(); }

private:
    int tab_ = 0;        // `cs` tab index (0 = `ds` leveling .. 3)
    int tab_hover_ = -1;
    int seal_sel_ = -1;   // [probe] forced Seals-tab selection (-1 = derived)
    int achiev_sel_ = -1;  // [probe] forced Achievements selection (-1 = derived)
    int hover_ = -1;
    // Folded Moves tab data (JS Profile sub-view `qv`, To.kOa=11 L2201).
    std::string weapon_ = "Fists";
    std::vector<MoveRow> move_rows_;
    int move_total_ = 0;
    // Moves-tab selection (JS `vb.uj`/`hqb` L2198 -> `$r.refresh` L2234): the
    // selected `ks`/`ls` cell index drives the `$r` right panel. The old port
    // pinned the panel to `move_rows_.front()`; `es.Upb` (L2239) defaults the
    // selection to row 0 / the last-used move, so 0 matches the initial state.
    int move_sel_ = 0;
    int move_hover_ = -1;
    // Cell hit rects captured during render (the `perk_cell_hits_` pattern) so
    // update_impl hit-tests the SAME layout the renderer produced.
    struct MoveCellHit {
        float cx = 0.0f;
        float cy = 0.0f;
        float half_w = 0.0f;
        float half_h = 0.0f;
        int index = -1;
    };
    std::vector<MoveCellHit> move_cell_hits_;
    // `cs` tab badges (JS `Eg.GU` L1853 -> `Le.badge.lk(getCounterValue)`).
    // Index = the `cs.Tw` tab id; `cs.getCounterValue` (L2189) defines each
    // one (0 `co.uCa` L305, 1 `sCa` L256, 2 `yi.rCa` L294, 3 `vCa` L256).
    // `Dg.lk` (L1850) hides a zero badge (`node.R(a > 0)`), so all-zero rows
    // render nothing - which is exactly the shipped fresh-save state.
    int tab_badges_[4] = {0, 0, 0, 0};
    // Ported `gs` SEALS tab data (owned `I.Vr` rows, L2231).
    std::vector<SealRow> seal_rows_;
    // Ported `ds` PERK TREE (tab 0) rows, L2227.
    std::vector<PerkRow> perk_rows_;
    // Ported `fs` ACHIEVEMENTS (tab 2) rows, L2213-2216.
    std::vector<AchievRow> achiev_rows_;

    // --- Backdrop = the persistent dojo scene (JS `vb extends ma`) ---------
    // Like `Oa` (L2285), `vb` (L2189) is an overlay on the running dojo
    // location: the oracle `profile_tab*`/`moves` captures show the dojo
    // interior + the `FightNone` idle figure behind the parchment UI
    // (PORT_AUDIT_UI §2.5). Same `assets.dojo` layer stack + `ma.Sya` hub
    // framing as the DojoScreen hub / ShopScreen (the old `dojo_sprite` +
    // flat dim was the wrong backdrop).
    std::unique_ptr<sf2::scene::Fighter> backdrop_fighter_;
    bool backdrop_fig_tried_ = false;
    bool backdrop_fig_ok_ = false;
    const sf2::data::anim_clip* backdrop_idle_ = nullptr;  // owned by FightAssets
    const sf2::scene::MoveDef* backdrop_move_ = nullptr;   // owned by FightAssets
    // The `StartIdleStance` idle LOOP the `PeacefulStart` draw transitions to
    // on its `AnimationEnd` (JS `FistsStartStance-Left` carries NO
    // `<AnimationEnd>`; the selector then picks the highest-priority move with
    // `<Events><AnimationEnd/></Events>` + matching `CurrentAnimation` =
    // `FistsStartStanceIdle-Left`/`KnivesStartStanceIdle`, which re-selects
    // ITSELF on its own end). Restarting the DRAW every loop was the reported
    // "shop replays the intro and drifts off-screen".
    const sf2::data::anim_clip* backdrop_idle_loop_ = nullptr;  // owned by FightAssets
    const sf2::scene::MoveDef* backdrop_move_loop_ = nullptr;   // owned by FightAssets

    // --- [tutorial beat 4] the profile avatar's move-preview animation --------
    // JS `Fo` = `StoryTutorialShowBlock` (sf2.502f0946.js L1126): the profile
    // avatar MODEL (`vb.Ad` = a `Pi`, L2196) plays the SELECTED move on the
    // Moves tab (`$r.Op.Vg(!0)`, L2234) and the parked lesson resumes on the
    // model's animation END (`Ad.kg` -> `oHa` -> `Cxa` -> `sa()`). The port has
    // no `Pi` avatar preview (only the static 2D portrait/idle backdrop), so
    // this bounded slice plays the selected move's clip ONCE through the SAME
    // `Pi` viewer machinery the Shop uses (`draw_pi_fighter`) and then publishes
    // the animation end to the quest engine (`on_lesson_anim(..., end=true)`),
    // so beat 4 resumes on the avatar condition instead of the 15 s
    // `TutorialStepTimeout`. When no model/clip resolves the JS `aDa()==null`
    // branch resumes immediately (`Cxa()`).
    std::unique_ptr<sf2::scene::Fighter> block_preview_fighter_;
    sf2::scene::Model block_preview_model_;
    const sf2::scene::MoveDef* block_preview_move_ = nullptr;   // owned by FightAssets
    const sf2::data::anim_clip* block_preview_clip_ = nullptr;  // owned by FightAssets
    int block_preview_frame_ = 0;
    bool block_preview_active_ = false;
    bool block_preview_armed_ = false;  // armed once per parked beat
    bool block_preview_completed_ = false;  // the clip-end publisher fired
    bool arm_block_preview(App& app);   // build the body + the selected move clip
    // [FIX "the move plays by itself, there is no VIEW button"] JS `Fo.S`
    // (sf2.502f0946.js L1126) NEVER starts the playback: it selects the Moves
    // tab (`vb.rF(1,..)`), grabs the `$r` panel's VIEW plate (`zr.aDa()` ->
    // `$r.Op`, L90640) and ARMS it — `a.Vg(!0)` (show the `highlightButton`
    // flash child, `$r.Op.Wm(null, y.qB)` L2234) + `a.tk = !0` (the `db.aa`
    // L1852 gate makes it the ONLY live control) + `a.pa.addListener(lIa)`:
    // the lesson WAITS for the player's press. `lIa` then hides the plate
    // (`Vg(!1)`, `tk=!1`), attaches `Ad.kg` and the Show chain
    // (`$r.mhb` -> `vb.Zkb`) plays the move; `Ad.kg` END -> `oHa` -> `Cxa`
    // (`Sb.kk(!1)` + `sa()`) resumes the chain.
    //   `show_armed_` = the lesson armed the plate and the press has not
    //     happened yet (drives the flash + the `db.aa` press gate).
    //   `show_lesson_pending_` = the press landed while beat 4 was parked, so
    //     the Show chain's `Ad.kg` end must resume the lesson instead of only
    //     fading the UI back (`lS` -> `kvb`).
    bool show_armed_ = false;
    bool show_lesson_pending_ = false;

    // --- the persistent `Pi` avatar (`vb.Ad` = `new Pi`, L2196) ------------
    // JS `Pi.Lb` (Pi ctor L439, reached at L1130810 `this.Ad=new Pi`) = the
    // player's worn hero: the `xc.cM` part list (`fighter_model_names` over the
    // save's Skeleton/Weapon/Armor/Helm) merged, tinted the player colour
    // (`p.o_.XCa()`, L1130810) and playing the `Pi` idle clip. `draw_pi_fighter`
    // applies the `Pi` transform (scale 1.8, translate (offset, 412), local
    // y -93).
    std::unique_ptr<sf2::scene::Fighter> avatar_fighter_;
    sf2::scene::Model avatar_model_;
    const sf2::scene::MoveDef* avatar_move_ = nullptr;   // owned by FightAssets
    const sf2::data::anim_clip* avatar_clip_ = nullptr;  // owned by FightAssets
    std::string avatar_clip_name_;
    // [FIX profile draw loop] JS `Gc` AnimationEnd: `KnivesStartStanceIdle`
    // (`<Events><AnimationEnd/></Events>` + `<Conditions><CurrentAnimation
    // Name="StanceLeft"/>`, moves.xml L3895) is selected once the
    // `PeacefulStart` draw (`KnivesStartStance-Left`) ends. `avatar_clip_` is
    // the draw; these hold the `StartIdleStance` loop the avatar transitions to.
    const sf2::scene::MoveDef* avatar_idle_move_ = nullptr;   // owned by FightAssets
    const sf2::data::anim_clip* avatar_idle_clip_ = nullptr;  // owned by FightAssets
    int avatar_frame_ = 0;
    bool avatar_tried_ = false;
    bool avatar_ok_ = false;
    bool ensure_avatar(App& app);   // build the player's hero once (lazy)

    // The two-stage Show chain `$r.Op.pa` -> `Ad.kg` (`vb.Zkb`/`DK`/`lS`).
    // `show_vp_` = JS `Vp` (0 idle / 2 fade-out-then-play / 1 fade-in);
    // `show_stored_` = `q6` (the move stored by `Zkb`); `show_playing_` = `wga`
    // (the move is on `Ad`); `show_lesson_` = the playback was armed by the
    // parked lesson, so its end also resumes the lesson (`Fo.oHa`). The UI
    // fade-back (`vb.lS`, `show_vp_=1`) runs on EVERY `Ad.kg` end, lesson or
    // not - the two listeners are independent in the JS.
    // `show_completed_` latches the chain end for the probe.
    bool start_show(App& app);   // `$r.mhb` -> `vb.Zkb` (store move, Vp=2)
    int show_vp_ = 0;
    float show_t_ = 0.0f;        // `UL`
    std::string show_stored_;
    bool show_playing_ = false;
    bool show_lesson_ = false;
    bool show_completed_ = false;
    int show_move_frames_ = 0;

    // `uk` cell hit rects captured during render (so update_impl hit-tests
    // the SAME wrapping layout the renderer produced). `index` = perk_rows_.
    struct PerkCellHit {
        float cx = 0.0f;
        float cy = 0.0f;
        float half = 0.0f;
        int index = -1;
    };
    std::vector<PerkCellHit> perk_cell_hits_;
    int perk_sel_ = -1;    // `vb.uj` (`hqb` L2198): the selected `uk` cell
    int perk_hover_ = -1;
    // JS `Ed.kN`/`Ed.GX` (L2203/L2206): the shared `uk`/`is` opacity-pulse
    // clock. `Ed.aa` (L2206) bumps `kN` every rendered frame and flips `GX`
    // once `kN > zc.qva` (AnimationSpeed); `Ed.qja` (L2203) ramps the icon
    // alpha between `zc.RE.min/max` (PerkOpacity/255) and `Ed.animate`
    // (L2203) the select highlight between `zc.yka.min/max`
    // (SelectOpacity/255).
    int profile_anim_frame_ = 0;      // `kN`
    bool profile_anim_phase_ = true;  // `GX`
    int player_level_ = 1;  // `p.o.bb()` (the `uk.zo` level gate, L2223)
    int achiev_hover_ = -1;
    // `Bt.L1a`/`Qua` (L306-307): is the selected row buyable (JS `Be==0`
    // learnable + `!zo` level gate + `uwa()`)? Then `perk_buy` performs the
    // save write (`<Perks>` + `<PerkHistory>`).
    bool perk_buyable(int index) const;
    void perk_buy(int index);
    // `vb.exb` L2199 / `yt.sca` L296: is the row's reward claimable?
    bool achiev_claimable(int index) const;
    void achiev_claim(int index);
};

// The settings — the real JS `un extends od` dialog (L1916-1930), reached
// from the `za` nav button #5 (`za.Vfb` L1979 -> `Xc.Shb()` = `Wb.openDialog
// (310,null)` -> `new un`). 9-slice `od` base (`AV=fc(2340,1530)`, `Md=750`
// L1894/L1930) + title + Sound/Music/Credits/Language rows (gated by
// `Ca.hasFeature`) + BACK (`EButtonDark`) / RESTART (`EButtonBeige`). Music
// toggles via play/stop_music; BACK returns to the caller; Sound is state
// display (no runtime SFX mute API). PORTED: the per-language BMF settings
// atlas (`un.C8`; `ui/settings_font.dat` asset 253 zstd container + asset 252
// page, JS L1917 offset 993155) is loaded by `App::load_settings_fonts_` and
// selected per displayed language; the RESTART action commits `G.Ska($u)` and
// runs the `L.K.reload()` analogue (`App::reload_language`). STILL OPEN: the
// exact per-row offsets (the `E.get(250)` frame sizes, L1917) stay
// approximated in `settings_layout`.
class SettingsScreen : public Screen {
public:
    explicit SettingsScreen(ScreenManager& mgr);

    ScreenId id() const override { return kScreenSettings; }

    void update_impl(float dt) override;
    void render_impl(App& app) override;

    // JS `od.aa` (L1895: `this.V7||this.oEa||this.Aqa||!L.K.Tj().Db(156)`)
    // applied to `un extends od` (L1916): the dialog closes on the Escape
    // key-down edge. JS menus are pointer-only — NO arrow-key navigation is
    // added here (that would be invention).
    void on_key(int glfw_key, bool down) override;

private:
    int age_ = 0;  // frames since push (press debounce)
};

// --- D13/D15 the Settings `un` dialog (JS L1916-1930) -----------------------
// `Xc.Shb()` (L931) = `Wb.openDialog(310,null)`; `Wb.Xob` case 310 (L926)
// builds `new un`, a `Wb` dialog appended to the ACTIVE screen (L927). The `za`
// nav button #5 (`Vfb` L1981) opens it OVER the current screen — it does NOT
// navigate (`ma.Jg().jI(11)` was the port's invention). `SettingsScreen`
// (the native `make_screen(kScreenSettings)` path) hosts the same dialog.
// [probe] the persisted profile sub-tab (`vb.hla` L90913-90915 -> `b.DI`).
int profile_tab_persist();
void set_profile_tab_for_test(int t);

// [probe] the Credits overlay state (`xh`; `--credits-probe`).
bool credits_view_open();
void credits_view_show(App& app);
float credits_view_scroll();

// [--flow-verify] The shop PRICE PLATE centre (`Ne.ba` L93295-93304 stack),
// so the driver clicks the plate the renderer actually drew instead of a
// hard-coded pixel that drifts whenever the stack moves.
bool shop_price_center(App& app, int slot, float& cx, float& cy);

// The level cap (the highest XP threshold); `wr.myb` L82714 compares
// `o.bb() >= v.$0()` to swap the XP bar for the `max` badge.
int max_player_level();
// The energy cap (five segments), exported for the probes.
int za_energy_max();

bool settings_dialog_open();
void open_settings_dialog(App& app);
void close_settings_dialog();
// `un.rHa` case 4 (L1931): advance `$u` through `iv` (L2477
// `"en de it fr pt ru es tr ja ko"`); RESTART is revealed iff `$u != G.Rq()`.
void settings_dialog_cycle_language(App& app);
// D15: `Nm`/`Km` visibility (`R(t9)`/`X(t9)`) — hidden until a language change.
bool settings_dialog_restart_visible();
// [probe] the BACK plate's `Kb.C(x)` in DESIGN units (JS `EF(3)` = -332 on the
// first open, -360 with RESTART shown, 0 after the language returns to the
// saved value). False when the dialog is closed.
bool settings_back_offset_design(float& dx);
// The PENDING language $u the dialog shows (before RESTART applies it).
const std::string& settings_dialog_language();

// [--flow-verify] The Settings `un` dialog Music/Sound row centre + hit size
// (`un` icon rect, screens.cpp `settings_layout()`). `music=false` selects the
// Sound row. Read-only geometry; only meaningful while the dialog is open.
bool settings_bus_row_center(bool music, float& cx, float& cy, float& w, float& h);
// [--flow-verify] The largest `DeliveryTime` (`Ec`) across the shop-visible
// catalog. 0 when no shipped row is a timed-delivery order, i.e. the
// `Pa.iwa` `Ec>0` (`Pa.y2a` -> `snd_upgrade`) branch is unreachable from the
// price plate and only the immediate `Pa.gI` -> `snd_buy` branch can be
// driven. Read-only catalog scan.
int catalog_max_delivery_sec(App& app);
// JS `lb.WT(a){ta.WT(a);p.TJ.save()}` / `lb.VT(a){ta.VT(a);p.TJ.save()}`
// (L1276): EVERY bus-mute toggle writes the save immediately. The Settings
// `un` rows and the fight pause `Dr` rows (`tp`/`Sla`, L2066-2067) both call
// this; the pause rows previously set the bus only and lost it on reload.
void persist_bus_mutes(App& app);

// The shared item catalog (the shop list + the equipment item lookup).
// Loaded once from list.xml and cached.
std::vector<CatalogItem> load_catalog(App& app);
// Loaded once from list.xml and cached.
std::vector<CatalogItem> load_catalog(App& app);

// The FULL item catalog (all items incl. the ShopHide/Hidden base items
// Body/Head/Fists/NoRanged/NoMagic). The EquipmentScreen needs the type/
// subtype of every owned item, not just the shop-visible ones. Loaded once
// and cached.
std::vector<CatalogItem> load_full_catalog(App& app);
const std::vector<UpgradeTemplate>& load_upgrade_templates(App& app);
// JS `On.S`/`it.hz`: rescale the process-global item catalog and its
// `<UpgradeList>` templates from `old_digits` to `new_digits` when a
// Denomination action runs (`p.items.hz(old)`).
void apply_world_denomination_scale(App& app, int old_digits, int new_digits);

// Child-model resolution for the `--ranged-probe` driver (thin wrapper over
// the file-local child_model_for in screens.cpp).
const sf2::scene::Model* child_model_for_probe(
    FightAssets& assets, const std::vector<CatalogItem>& catalog,
    const sf2::scene::MoveAction& act, bool is_player,
    const std::vector<std::string>& spawner_items);

// Factory: creates a screen by id (used by Screen::push).
std::unique_ptr<Screen> make_screen(ScreenManager& mgr, ScreenId id);

// Screen-independent UI overlays (the level/XP hint bubble), drawn
// after the screen stack so nothing covers them.
void draw_ui_overlays(App& app);

// The shared `za` nav column state is per-screen and `make_screen` resets it
// (JS `gk` ctor `collapse(0)`). A scene REBUILD (ScreenManager::pop returning
// to the Dojo) must carry it across: the JS `za.instance` is a SINGLETON whose
// `A6()` (`wa.mp` L933) rebuilds the content WITHOUT collapsing the column.
// Capture before the rebuild, restore after.
void za_nav_capture(ScreenId id);
void za_nav_restore(ScreenId id);

// --- quest live-action helpers (quest_engine.cpp) --------------------------
// `Xn`/`Pa` catalog type lookup for `OpenShop Tab="?Purchase[X].Type"`
// (tutorial_quests.xml L107): the item's list.xml Type, or "" when unknown.
std::string catalog_item_type(App& app, const std::string& item_name);

// `eo.N3a` (L1117 `za.instance.sxa()` -> `scroll.collapse(0)`, L2001): drives
// the shared `za` nav scroll flag (the collapsed header then carries the
// `MenuBtnFlashing` pulse until the player expands it).
void set_za_nav_open(bool open);
// Test hook: attempt a `za` nav tap by index (0 Dojo/1 Map/2 Shop/3 Profile/
// 4 Settings) through the real dispatcher, returning true when the `db.aa`
// (L1839) gate ACCEPTED it (the guided `tk` target or an unlocked overlay) and
// false when the quest's `Sb.Xva` block rejected it. `--tutorial-real-verify`.
bool za_nav_try_tap(App& app, int hit);
// The `za` column's expanded state for a shell screen (`gk.uJ`) - asserted by
// the `--flow-verify` probe for the Map/Shop header tap.
bool za_nav_expanded(ScreenId id);

// --- `ma.Bd` single-control press dispatch (JS L77123-77157) ---------------
// The JS router fires exactly ONE control per press - the TOPMOST hit
// (`d[d.length-1] == a`). The per-screen `za` column is appended LAST by
// `ma.D1` (L76928-76934 `this.kA = this.Qo(za)`), so its rail / five `Le`
// rows beat any body control they overlap. `Screen::update` therefore asks
// these before the body runs: `za_nav_claims_press` reports that the press
// belongs to the chrome, `za_nav_take_press` performs the chrome's own
// handling (header toggle / row activation) and the caller drops the press
// edge so the body hit tests never see it.
bool za_nav_claims_press(App& app, ScreenId active);
void za_nav_take_press(App& app, Screen& self, ScreenId active);

// [probe] The `za.zq` disciple/punching-bag toggle's on-screen rect
// (`za.layout` L82213-82218). Read-only geometry; only meaningful on the Dojo
// with `ShowDojoDisciple`.
bool za_disciple_center(App& app, float& cx, float& cy, float& w, float& h);
// The LIVE centre of the `gk.Af` header/rail the toggle button rides (`gk.JT`
// L2001: `this.Af.node.D(a*this.height-a*this.Af.height/2)`): the collapsed
// header at the top (`yI=0`) or the full-width column-bottom rail (`yI=1`).
// A probe/driver taps THIS point (not a fixed top position) to toggle the
// column, because the button MOVES with the rail.
void za_nav_rail_center(App& app, ScreenId id, float& cx, float& cy);
// JS `lca(TF.lD, TF.uP, TF.Y1)` (L2009): the `<Fight>` the boss ladder is on —
// the wins recorded for the battle, clamped to its `<Fight>` count, so the
// quest journal's `_$Fight` is `zone|name|(index+1)`.
int map_fight_index(App& app, const std::string& name, int fight_count);
// JS .wD L50302 + YL L9023: the FIRST fight with status==2 (not beaten,
// not locked) — the node-based ladder cursor.
int map_fight_index_for(App& app, const MapScreen::Node& n);
// `Wc.NAa(v.Gz(fight))` (JS L2163): the `Wc` difficulty LEVEL index (0..4) for
// a fight, resolved from the SAME rating the Map's `Wc` bar uses
// (`map_battle_rating_cached` -> `map_difficulty_level`). `fight_triple` is the
// `hb` triple `zone|battle|fight`; the battle's `<Fight>` index is the triple's
// 1-based fight ordinal minus 1 (the `map_fight_index` convention). Returns -1
// when the triple is malformed (the JS `p.Wv` miss -> `a=-1`).
int map_fight_difficulty_level(App& app, const std::string& fight_triple);
// `--map-difficulty-probe`: walk EVERY shipped `<Fight>`, print its per-fight
// rating ratio, the resolved `diff` tier, and the DamageFactor side deltas the
// `2^((q-r)*l)` term was built from. Pure read + arithmetic, no OS input and
// no simulation; returns true when at least one fight was observed.
bool map_difficulty_probe(App& app);
// The live Map screen's `Ur` strip, for probes/drivers — null-safe (returns
// false / -1 when the Map is not the top screen).
bool map_zone_dot_center(App& app, std::size_t zi, float& cx, float& cy);
int map_zone_selected(App& app);

// `go.Thb` (L1092) + `Oa.uLa` (L1181866): open the Shop at the `vj.E0` tab
// name and select the item by name. Pushes the Shop when it is not current;
// otherwise re-points the live screen. Returns false for an unknown tab.
bool shop_open_at(App& app, const std::string& tab, const std::string& item);

// `Po` `UpdateShopItems` (L570290) -> `Oa.get().Imb()`: refresh the LIVE shop
// (refill lists + re-select the tab). No-op (returns false) when the shop is
// not the current screen, matching `a!=null && a.Imb()`.
bool shop_refresh_items(App& app);

// --- energy regeneration (`p.o` / `Zma` L134483) -----------------------------
// `v.$Ca()` = `<Power Max>` (cap) and `v.YE` = `<Power TimeMax>` (regen
// interval s) are read in screens.cpp (`energy_max`/`energy_time_max`).
// The clock listener `xx()` (L100049 `this.Zma(p.Dc)`): fires ~once per real
// second, applies the regen to the save and persists on change.
void tick_energy(App& app);
// `--energy-regen-probe`: walk `Zma`/`aPa` over a simulated clock and print
// the power/timer trajectory. Returns true when the model reaches the cap.
bool energy_regen_probe();
// `v.$Ca()` = `<Power Max>` — the energy cap (`energy_max` in screens.cpp),
// needed by the harness's per-gate full-energy seed.
int energy_max_cap();
// `--energy-spend-probe`: drive the REAL map entry (`Rr` FIGHT -> `start_battle`
// -> `v.Am`) and prove the entry-energy deduction (`p.o.yN || v.qZa(-a.d4)`)
// drops the save `Power`, that an unaffordable cost blocks the launch, and that
// the Unlimited_Energy flag (`p.o.yN`) bypasses the deduction.
bool energy_spend_probe(App& app);

// --- quest dialog (He) display/dispatch contracts (screens.cpp) -------------
// The action-plate frame for a `<Button Color>` (`He.lea` L1063 ->
// `nz.hi` L1840): Red->"btnDark", Green->"btnGreen", White/Beige->"btnWhite",
// Gold->"btnGold". `primary` (the Right slot) defaults an empty/unknown colour
// to White; the secondary slots (Left/Middle/Close) default to Dark — the
// `od.jR` L1899 primary `EButtonWhite` / secondary `EButtonDark` convention.
const char* quest_button_frame(const std::string& color, bool primary);

// --- `He.jkb` L1056-1057 row buttons (`this.ima`, id from `this.eOa=5`) -----
// A row carrying `Item`/`Enchantment` becomes a `tv` pushed to `this.ima` with
// `id=this.eOa++`; `He.dhb` L1061 `a<this.eOa` finds it by id and runs its
// nested `Yb`. One clickable box per such row; `slot` is the `dhb` id (5+row).
struct EngineDialog;
struct QuestDialogRowButton {
    int slot = 0;  // `tv.id` = `this.eOa++` (the first row button is 5)
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;  // the row's body box (screen px)
};

// The modal's row-button boxes for `d` (empty when no row carries an
// Item/Enchantment). `Multiline`/`MultilineBig` stack every row (`uj.sqb`
// L1953); the paged `Od` shows the current page row alone (`Od.Xma` L1948).
std::vector<QuestDialogRowButton> quest_dialog_row_buttons(App& app,
                                                           const EngineDialog& d);

// The ACTION-PLATE centre for dialog `d` (`od_layout`'s `btn_cx`/`btn_cy`, which
// follow the dialog's own content height: the plate sits at
// `sy(a + 222*0.5)` where `a = clamp(md*0.5, 300, 1000)`). A driver that taps
// the plate MUST use this: the historic constant `(860, 549)` only matches the
// SHORT dialogs (`a` clamped to its 300 minimum, e.g. the sensei one). For a
// taller dialog (`characterLynx`, two rows) the plate drops to ~620 and the
// constant tap misses, so the chain parks at the modal forever (the
// `quest-verify-buy` watchdog timeout).
void dialog_action_plate_center(App& app, const EngineDialog& d, float& x,
                                float& y);

// The `He.dhb` L1061 row id (`>=5`) of the row box under (x, y), or -1.
// `Od.Jsb`/`Od.xx` L1948-1949 dispatch `this.Ge(row id)` on the delivery
// countdown's expiry; the port has no countdown model, so the row's own box
// is the tap target.
int quest_dialog_row_hit_index(App& app, const EngineDialog& d, double x, double y);

// Test hook: resolve one dialog row text through the JS `ba.Fz` + `Y.na`
// chain (the `--tutorial-block-shop-probe` prints the level-up line).
std::string dialog_line_text_for_test(App& app, const std::string& raw);

// `--dialog-verify` headless self-check (no OS input, no pixels): queues the
// crafted `He` dialogs and asserts the D1/D2/D7 display + dispatch contracts,
// printing `[dlgverify] PASS/FAIL <case>` per case. Returns true only when
// every case passes.
bool run_quest_dialog_selfcheck(App& app);

// `--settings-profile-shop-probe`: the three shell behaviours added in
// `e567dcb8` asserted against the real code paths (no OS input, hidden window
// + RULE 0 watchdog from the driver) — (i) the Settings Credits row opens the
// credits view; (ii) selecting a Moves cell changes the `$r` right panel's
// shown move; (iii) the shop cell draws the sale badge on the RUBY tab.
// Prints one `[sps]` line per assertion and returns the FAIL count.
int run_shell_probe(App& app);

// `za.Mma`/`za.bM` (L82543-82550): the five nav-row badge counts (the SHOP row
// = `p.items.tCa()`, the PROFILE row = the four "new" counters).
void za_nav_badge_counts(App& app, int* out);

// [probe] ss.getCounterValue (L94764): the new-item count a shop tab badge shows.
int shop_tab_new_count(App& app, const WarriorSave& w, int tab);

// [probe] Force the WARRIOR `ShowUpgrades` attr in the save file (the port's
// `WarriorSave` models it, but the shipped template ships "0" and the driver
// baseline rewrites the save).
bool patch_save_show_upgrades(const std::string& path);

} // namespace sf2::app
