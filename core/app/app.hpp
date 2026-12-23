#pragma once

// App — the native app shell (main loop + platform window).
//
// Ports the game's frame driver (JS_MAP §1): `Pg.xeb` (L56) runs the
// fixed 60 Hz update decoupled from the render rate via the `Us`
// accumulator (L135: `Gy`/`Bm` = 1/60), and renders once per present with
// `Pg.Ea` (L57) -> `root.nja`. The native shell:
//
//   per present:
//     poll input (keyboard/pointer)          (JS input screens' `Y3()`)
//     accumulate dt, run fixed steps of 1/60:
//       screen_manager.update(1/60)          (JS `Pg.aa` -> mc.aa -> $d.aa)
//     screen_manager.render()                (JS `Pg.Ea` -> mc.Ea)
//     swap buffers
//
// The window is 1280x720 (the JS virtual resolution `N.rect` is 960x540
// at scale 1; the port uses 1280x720 so a windowed desktop app is usable —
// the layouts are placed in this view space).
//
// This class also owns the shared render resources the screens draw with:
// the GL renderer, the dojo background sprite, the menu font, and the
// user save. `core/app` is the shell layer; the GLFW/GL calls live in
// core/render (gl.hpp / renderer.hpp) — the shell stays platform-free
// except through those.

#include <cstdint>
#include <map>
#include <cstdlib>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "atlas.hpp"
#include "font.hpp"            // `sf2::data::font` (settings_fonts_ map value)
#include "scene/move_def.hpp"  // `scene::OwnedItem` (the PendingBattle.owned row)
#include "scene/achievement_session.hpp"  // the `fe` session snapshot

struct GLFWwindow;

namespace sf2::render {
class Renderer;
struct Camera;
} // namespace sf2::render
namespace sf2::data {
struct Texture;
struct font;
} // namespace sf2::data
namespace sf2::scene {
struct Sprite;
} // namespace sf2::scene

namespace sf2::app {

class ScreenManager;
class SaveSystem;
struct WarriorSave;
struct FightAssets;
struct CatalogItem;
class QuestEngine;

// The pending battle the Map -> Fight -> Results flow carries (JS `Da` +
// the `v.kD` results data: the battle, the reward, the winner).
struct PendingBattle {
    std::string battle_name = "Training";
    // The JS `hb` triple string (`Me|Re|Lq`, `hb.toString` L1416) the fight
    // was launched from — the quest journal's `_$Fight` value (`Bj.Nb`).
    // Empty when the battle was started without a triple (the direct
    // `--fight` boot), in which case `battle_name` is used.
    std::string fight_triple;
    std::string location = "dojo";
    // The stages.xml Zone Name the battle was selected in (JS map `st`).
    // Required to resolve the battle's `<Rules>` correctly: the same battle
    // name repeats across zones (Duel/Tournament/Challenge/...), so the
    // feeder must look among the CURRENT zone's direct `<Battle>` children
    // (`hp` semantics) — the old all-zones scan bound another zone's ruleset.
    std::string zone;
    // The enemy's display name. The Dojo's training fight names its
    // "Punchbag" dummy (JS stages.xml Fight 1 Warrior FirstName="Punchbag");
    // the map flow keeps the default "Enemy".
    std::string enemy_name = "Enemy";
    // JS `dl.$L` (L730889) -> `Yg.Tb`/`Uo`/`exp`/`ph` of the LAST `<Reward>`
    // (or the selected `D0` row for the grant). JS numbers are float64 and the
    // shipped `<Reward Money>` reaches 7.46e12, so int64 (exact < 2^53).
    std::int64_t reward_money = 0;
    std::int64_t reward_exp = 0;
    std::int64_t reward_bonus = 0;      // `Uo` (Bonus)
    std::int64_t reward_prize_base = 0;  // `ph` (PrizeBase; JS default -1)
    // Prize snapshot (JS `v.kD`/`bzb`, FLOW_STATIC §4): filled by the
    // FightScreen at battle end from FightController::prize() BEFORE the
    // bonus is folded into reward_money, so Results can show the breakdown
    // (base + Perfect/FirstStrike/Combo/Shock lines). `prize_gems` carries
    // `hj.Uo`/`oc.mOa` (= `oc.OY`) = the reward row's `Bonus`, granted via
    // `Ewa(Uo,3)` and shown as the goldPrize row's ruby sub-value.
    std::int64_t prize_base_coins = 0;
    std::int64_t prize_bonus = 0;
    std::int64_t prize_gems = 0;
    int prize_combo = 0;
    int prize_shocks = 0;
    bool prize_perfect = false;
    bool prize_first = false;
    // The COUNTS (`Fh.d6`/`c6`) the results rows print as `×{0}`.
    int prize_perfect_count = 0;
    int prize_first_count = 0;
    // JS `hj.jt(true)`: the `<Reward><Item Name=...>` drops this fight granted
    // (`Lr.ne`); the results screen shows their icon page first.
    std::vector<std::string> reward_items;
    // Per-category bonus COINS (`Fh.lXa` `oc.P3/ep/Ui/DZ/Ub`, L2054-2056): the
    // Results rows show these values; `prize_combo`/`prize_shocks` above are
    // the counts (`jU`/`e6`) that label them (`PERFECT ×{0}`).
    std::int64_t prize_perfect_coins = 0;
    std::int64_t prize_first_coins = 0;
    std::int64_t prize_combo_coins = 0;
    std::int64_t prize_style_coins = 0;
    int prize_style_level = 0;  // `b6`: EAa style index 0..5 (`Fh.HNa`)
    std::int64_t prize_shock_coins = 0;
    // The fight outcome (set by the FightScreen at battle end).
    bool has_result = false;
    bool player_won = false;
    // JS `ca.m$` (L397): the player was shocked by an enemy hit during the
    // final round. `JZa` (L420) reads it on a win for the `ShockWin` counter
    // (`vsb` -> `Bq("ShockWin")`, internal_settings `<Counter Name="ShockWin"
    // Type="ShockWin" EclipseMode="0">` -> `Achievement_Name_Win_After_Shock`).
    bool player_shocked = false;
    // JS `fe` = Vt (L15084) session snapshot, copied from the FightController
    // at battle end for `apply_fight_reward`'s counter flush: the per-round hit
    // + outcome records (`wqb`/`Cqb`/`JZa`), the `Brb` combo triggers, the
    // `lW` "no round lost" latch, `Da.type` and `Fsb`'s survival wave.
    std::vector<sf2::scene::AchievementRoundRecord> achievement_rounds;
    std::vector<int> achievement_brb;
    bool achievement_lost_round = false;
    std::string achievement_fight_type;
    int achievement_survival_wave = 0;
    // The `KZa` fight-end ladder (L17219): the win was the mode's LAST fight
    // (`Da.index == Da.lg.Kz().length-1`).
    bool achievement_ladder_final = false;
    int achievement_rounds_to_win = 0;  // `round.eL` (the `complete` normaliser)
    // JS `v.kD` (L622187) -> `v.F().dmb(f)` -> `emb` (L93552): the reward
    // (money/exp + battle record + level-up) is committed AT THE FIGHT END,
    // before the results dialog, so dismissing/skipping the dialog never
    // forfeits it. Set once by `apply_fight_reward`; that function is
    // idempotent on this flag.
    bool reward_applied = false;
    // The owned items the player's move list was built from. Carries the
    // item NAME too (JS `Hm.he` L758 compares Type / SubType / Name): the
    // direct-boot and the Map/Dojo launch must build the SAME list from the
    // same save, so this is the one shape both paths pass through.
    std::vector<sf2::scene::OwnedItem> owned;
    // In-fight achievement-unlock TOAST queue. JS `yt.Nk` (L191682) ->
    // `this.EE.Z(a)` (the fight's `EE(a)` L214933) -> `this.xH.push(a)` +
    // `this.Wga=!0` -> `UMa()` (L215614) -> `Cf.F().Oub(a)` (L970063) which
    // builds the `ur` toast (L968929). The fight-end counter flush
    // (`yt.ika`/`v.Cpb`) unlocks the achievements; `apply_fight_reward`
    // records them here so the live FightScreen (still up under the result
    // plate) drains them into its toast queue. Each row is the
    // `<Achievement>` `Name`/`Icon`/`Priority` (achievements.xml).
    struct AchievementToastRow {
        std::string name;
        std::string icon;
        int priority = 0;
    };
    std::vector<AchievementToastRow> achievement_toasts;
    // Achievements unlocked WHILE the fight is still running (JS `ca.EE`
    // L17279 + `v.X4a` L50046: `Nk` -> `value++` -> the threshold window test
    // -> `xH.push` -> the `ur` toast). The `yt.ika` counter/save flush still
    // happens at the fight end, so the names are collected here and merged
    // into `<Achievements>` by `apply_fight_reward`.
    std::vector<std::string> achievement_infight_unlocks;
};

// A text glyph run: screen-space position + the glyph quads. The shell
// renders text by cutting glyph rects from the font page texture (the
// game's `ea`/`Zb` text object, JS L1711).
struct TextLayout {
    float x = 0.0f;  // top-left
    float y = 0.0f;
    float scale = 1.0f;
    unsigned int font_tex = 0;
};

class App {
public:
    App();
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // JS `ad` Loader on a scene change (`Zd.load` -> `ad.load`): arms the
    // 30-frame "Loading 100%" hold (`ad.kp` @1014756). No-op during boot.
    // Public: ScreenManager::push_impl arms it on every scene push.
    void begin_scene_loader();

    // [test speed] `SF2_NO_RENDER=1`: `run_one_frame()` skips `render_frame()`.
    // The logic probes (quest chain, tours, hit probes) assert on state, not on
    // pixels, and every frame was paying a full scene render - on this machine
    // ~100 ms/frame, i.e. minutes of the `--full` run. Unset = unchanged.
    static bool no_render_env() {
        static const bool v = std::getenv("SF2_NO_RENDER") != nullptr;
        return v;
    }

    // Creates the window + GL context, loads the shared assets, boots to
    // the main menu. Returns false on failure. `lang` selects the UI
    // language; empty (the default) resolves through the platform locale —
    // the native analog of the browser `navigator.language` the JS bridge
    // returns (`Ca.c6a()` -> `p.get().locale || navigator.language`,
    // microsite-game-interface L61141; `L.web` L33041). The result is coerced
    // by `G.Ska` (L2392): lowercase + the supported set `G.v9`, else "en".
    // `hidden` (RULE 0): create the GLFW window invisible (GLFW_VISIBLE =
    // GLFW_FALSE) and never foreground it. EVERY driver/tour/probe mode passes
    // true so a headless run can never block on a human-visible window; only
    // the plain interactive launch leaves it false.
    bool init(const std::string& res_root, const std::string& save_path,
              const std::string& lang = std::string(), bool hidden = false,
              bool boot_timeline = true);

    // The main loop — runs until the window closes. `headless_frames`
    // > 0 runs that many frames then closes (used by the log-only verify
    // path). `auto_click` > 0 auto-clicks a screen coordinate once after
    // that many frames (the verify path clicks the Fight button).
    void run(int headless_frames = 0, bool auto_click = false);

    // Runs exactly one present frame (poll input + fixed-step updates +
    // render). Used by the headless-loop driver in app/game/main.cpp.
    void run_one_frame();

    // [probe] Render one frame WITHOUT stepping the simulation, so a probe can
    // capture the SAME frame twice (e.g. `--invis-probe`'s visible/hidden A/B).
    void render_frame_probe() { render_frame(); }

    void shutdown();

    // --- shared resources (screens draw through these) --------------------
    sf2::render::Renderer& renderer() { return *renderer_; }
    ScreenManager& screens() { return *screens_; }
    SaveSystem& save() { return *save_; }
    // The save file this process owns (`App::init`'s `save_path`). Used by the
    // `za` badge cache to detect a write without re-parsing the XML.
    const std::string& save_path() const { return save_path_; }

    // The shared fight assets (models/moves/clips/tactics/location) —
    // loaded once at init, used by Fight/Shop/Equipment.
    FightAssets& fight_assets() { return *fight_assets_; }
    // Null-safe probe (asset load may fail while the shell still boots —
    // the Dojo idle figure uses this to skip display-only setup).
    bool has_fight_assets() const { return fight_assets_ != nullptr; }

    // The pending battle flow data (the Map -> Fight -> Results hand-off).
    PendingBattle& pending_battle() { return pending_battle_; }

    // The tutorial quest engine (FLOW_STATIC §1 machine; screens fire
    // ChangeTab/SceneLoaded/FightEnd/SessionStart into it). Lazy-init;
    // passive unless quest events fire (headless-safe).
    QuestEngine& quest_engine();

    // Quest `OpenShop` (`go` L1092) request, consumed by ShopScreen on mount /
    // first update: the `vj.E0` tab name + the item Name to select
    // (`Oa.uLa(tab,item)` L1181866). Cleared once applied.
    void set_pending_shop(std::string tab, std::string item) {
        pending_shop_tab_ = std::move(tab);
        pending_shop_item_ = std::move(item);
        has_pending_shop_ = true;
    }
    bool has_pending_shop() const { return has_pending_shop_; }
    const std::string& pending_shop_tab() const { return pending_shop_tab_; }
    const std::string& pending_shop_item() const { return pending_shop_item_; }
    void clear_pending_shop() { has_pending_shop_ = false; }

    // The dojo background sprite (the main menu / map backdrop). Loaded at
    // init from the dojo location webp + atlas. Null when the asset is
    // unavailable.
    sf2::scene::Sprite* dojo_sprite() const { return dojo_sprite_.get(); }

    // The menu font (ui/font{lang}.fnt + png — JS asset ids 264/265).
    // Null when unavailable.
    const sf2::data::font* menu_font() const { return menu_font_.get(); }
    unsigned int font_texture() const { return font_tex_; }

    // The per-language SETTINGS-dialog font (`un.C8`, JS L1917 at offset
    // 993155): `ui/settings_font.dat` (asset 253, L1281033 `G.rq[253]`) is a
    // zstd container holding one BMFont per `iv` entry ("en de it fr pt ru es
    // tr ja ko", L1274223); `ui/settings_font.png` (asset 252) is their shared
    // page. `lang` outside the container -> nullptr. Null/0 until loaded.
    const sf2::data::font* settings_font(const std::string& lang) const {
        const auto it = settings_fonts_.find(lang);
        return it != settings_fonts_.end() ? &it->second : nullptr;
    }
    unsigned int settings_font_texture() const { return settings_font_tex_; }
    bool settings_fonts_loaded() const { return settings_fonts_loaded_; }
    // Build the settings-font map on first use (JS `un.B()` loads 252/253 when
    // the dialog opens). Idempotent.
    void load_settings_fonts() {
        if (!settings_fonts_loaded_) load_settings_fonts_();
    }

    // JS `L.K.reload()` (offset 27162: `window.location.reload(!0)`) has no
    // exact desktop analogue (there is no browser page to reload). The
    // closest JS-exact state reset: `G.Ska(lang)` (L1230347) + reload every
    // language-dependent UI asset + reset the shell to the boot hub. Returns
    // false only when no settings font could be built. `reload_count()` is
    // the probe observable.
    bool reload_language(const std::string& lang);
    int reload_count() const { return reload_count_; }
    // The resolved UI language (JS `G.lang`, default "en").
    const std::string& language() const { return lang_; }
    // The boot language (JS off 0x7d0b: `b=Aa.load().st().attributes.get(
    // "Language"); b=b!=null?b:""; b!=""&&Cc.OEa(b)&&G.Ska(b)` — the persisted
    // `<CurrentUser Language>` wins over the platform locale). An explicit CLI
    // `cli_lang` overrides; else the persisted token (validated against `iv`,
    // off 0x137170); else `platform_lang`. Reads the save at `save_path`.
    static std::string resolve_boot_language(const std::string& platform_lang,
                                             const std::string& cli_lang,
                                             const std::string& save_path);
    // Per-language UI text scale (JS `ea.a1`): the boot bootstrap switches on
    // `G.Rq()` and sets `ea.a1=.8, ea.b1=1.2` for ja/ko/ru, leaving the L2484
    // globals at 1 for every other locale (L65; the settings picker repeats
    // the same switch at L1931). `ea.ua(a)` multiplies by `ea.a1` (L1711), so
    // every `ua()` size is scaled by this. `ea.b1` (1.2 ja/ko/ru, else 1)
    // scales `ea.Kc()` -> `Qh.nha`, the line-height multiplier in the wrap
    // advance `d` (L1623/L1627) and the measured height `ew()` (L1635);
    // applied by `wrap_ui_text` (screens.cpp).
    // JS `un.rHa` case 4 (L80610-80620) sets the GLOBAL `ea.a1`/`ea.b1` the
    // moment the language row is tapped (ja/ko/ru -> 0.8/1.2, else 1/1), BEFORE
    // the RESTART applies the language. The port read the SAVED `lang_`, so
    // nothing changed until RESTART. `0` = no override.
    void set_ui_text_scale_override(float a1, float b1) {
        ui_a1_override_ = a1;
        ui_b1_override_ = b1;
    }
    // Drop a PENDING-language override and fall back to the saved locale. The
    // live app keeps the override until RESTART (it is exactly what the JS does
    // — `un.rHa` case 4 writes the GLOBAL `ea.a1`/`ea.b1`), but a sequential
    // harness that probes the settings picker must not re-scale every later
    // screen: `--dialog-verify`'s D15 case changed ru->en, and the sensei body
    // then wrapped at `ea.a1=1` (7 lines) instead of the boot locale's 5.
    void clear_ui_text_scale_override() {
        ui_a1_override_ = 0.0f;
        ui_b1_override_ = 0.0f;
    }
    float ui_text_scale() const {
        if (ui_a1_override_ > 0.0f) return ui_a1_override_;
        return (lang_ == "ja" || lang_ == "ko" || lang_ == "ru") ? 0.8f : 1.0f;
    }
    float ui_text_spacing_scale() const {
        if (ui_b1_override_ > 0.0f) return ui_b1_override_;
        return (lang_ == "ja" || lang_ == "ko" || lang_ == "ru") ? 1.2f : 1.0f;
    }
    // Splash/loader art (JS `Rg` L1967 / `ad` L1969, asset ids 274-279):
    // `splash/loading{lang}` BMF + `splash/logo.png` + `splash/bg.jpg`.
    // Null/0 when unavailable (the boot overlay then draws nothing).
    const sf2::data::font* splash_loading_font() const { return splash_loading_font_.get(); }
    unsigned int splash_loading_texture() const { return splash_loading_tex_; }
    unsigned int splash_logo_texture() const { return splash_logo_tex_; }
    unsigned int splash_bg_texture() const { return splash_bg_tex_; }
    const sf2::data::font* digits_font() const { return digits_font_.get(); }
    unsigned int digits_texture() const { return digits_tex_; }
    const sf2::data::font* round_font() const { return round_font_.get(); }
    unsigned int round_texture() const { return round_tex_; }

    // View size (window pixels).
    int view_w() const { return view_w_; }
    int view_h() const { return view_h_; }

    // Captures the current frame to a PNG (uses core/render's capture).
    bool capture_png(const std::string& path);

    // --- input (polled once per present) -----------------------------------
    struct PointerState {
        double x = 0.0;
        double y = 0.0;
        bool down = false;       // button held this frame
        bool pressed = false;    // pressed this frame (edge)
        // JS `L.K.Lfa().ufa()` (L78159/L78236): the wheel delta accumulated
        // since the previous fixed step (`deltaY` summed, integer-truncated like
        // `+= a.deltaY | 0`). Consumed once per fixed update and then cleared.
        float wheel = 0.0f;
    };
    const PointerState& pointer() const { return pointer_; }
    // JS `ma.Bd` single-control dispatch (L77123-77157): the press edge belongs
    // to exactly ONE control. The `za` chrome claims it in `Screen::update`
    // (`za_nav_claims_press`/`za_nav_take_press`) and then clears the edge here
    // so no body control can act on the same press.
    void clear_pointer_press() { pointer_.pressed = false; }
    bool key_pressed(int glfw_key) const { return keys_pressed_.count(glfw_key) != 0; }

    // Test hook: inject a click at view coordinates (the JS `ma.Bd`/pointer
    // tap path). The click edge stays armed for `steps` fixed-update steps
    // so a fixed-step update reliably sees it (headless runs uncapped).
    void inject_click(double x, double y, int steps = 3) {
        injected_x_ = x;
        injected_y_ = y;
        injected_click_pending_ = true;
        injected_click_steps_ = steps;
    }

    // Test hook: inject a wheel delta (the JS canvas `wheel` event). Positive =
    // scroll down (`deltaY > 0`), like GLFW's `yoffset`.
    void inject_wheel(float delta);
    // Test hook: pin the pointer position without a button (the hidden probe
    // windows have no real cursor, but `Gg.aa` gates the wheel on the pointer
    // being over the list).
    void inject_pointer(double x, double y) {
        injected_pointer_x_ = x;
        injected_pointer_y_ = y;
        injected_pointer_ = true;
    }

    // Test hook: inject a key press/release (GLFW key code). Routes to the
    // top screen's `on_key` (the FightScreen's input path). Defined in
    // app.cpp (needs the full ScreenManager type).
    void inject_key(int glfw_key, bool down);
    // One GLFW key edge exactly as the WINDOWED poll loop delivers it: the
    // global dispatcher (`inject_key`: quest modal/dialog first, then the top
    // screen). Extracted so a probe can drive the same path the real window
    // uses — the old loop called `screens_->top()->on_key` directly, which
    // skipped the global Escape/dialog handler.
    void dispatch_polled_key(int glfw_key, bool down);

    // Test hook: inject a raw gamepad button edge (JS `rf`/`hu`). `index` is a
    // `Gamepad.buttons` index 0..15 or an `rf.Y3` axis pseudo-button 100..103.
    // The injected state PERSISTS (like the click steps) and is merged with
    // the real GLFW pad in `poll_input`; edges route through
    // `route_gamepad_input`. Set `down=false` to release. No OS input.
    void inject_gamepad_button(int index, bool down) {
        gamepad_injected_[index] = down;
    }

    // The player's fight auto-attack (drives the FightController; the
    // FightScreen wires it at battle start when set).
    void set_auto_attack(bool on) { auto_attack_ = on; }
    bool auto_attack() const { return auto_attack_; }

    // Forces the headless stepping (one fixed step per frame) even with
    // headless_frames_ == 0 — the headless-loop driver runs uncapped.
    void set_headless_frames(int n) { headless_frames_ = n; }
    // [probe determinism] Force exactly one fixed 1/60 s step per presented
    // frame even in interactive mode (`headless_frames_ == 0`) so a probe's
    // frame-boundary polling cannot miss a transient screen when CPU load
    // makes the wall-clock accumulator run several fixed steps in one frame.
    // Does NOT change quest dialog behavior (unlike headless()).
    void set_single_fixed_step(bool on) { single_fixed_step_ = on; }
    // Headless probe (existing pattern: app.cpp checks headless_frames_ > 0;
    // the loop driver sets it via set_headless_frames(1)). Quest modals use
    // this to auto-advance instead of modal-blocking.
    bool headless() const { return headless_frames_ > 0; }
    // The fixed 60 Hz step counter (`fixed_steps_`). The `db.aa`/`he.aa`
    // flashing UI (`bt += 600*a` / the 30-frame arrow bob) advances once per
    // JS frame, NOT per rendered frame; the port's present loop is uncapped
    // (`glfwSwapInterval(0)`), so the draw-side flash reads this to tick at the
    // fixed rate (see ui_flash_alpha / draw_nav_hint_arrow in screens.cpp).
    int fixed_steps() const { return fixed_steps_; }

    // Fresh-profile tutorial mode (JS `StoryTutorialWelcome`; the approved
    // `fresh/tutorial-from-0` boot). When armed (only by `--fidelity-tour`),
    // the Dojo plays the blocking Sensei beats before the hub is clean. The
    // seeded post-tutorial path used by `--ui-tour`/`--headless-loop` leaves
    // this OFF, so those flows keep working unchanged. Arming replays the
    // Loader->Dojo `ChangeTab` so the shipped tutorial chain
    // (`StoryTutorialWelcome`, step `NotStarted`) takes off — the harness
    // arms this AFTER boot, when no nav edge is left to fire it. Defined in
    // app.cpp (needs the QuestEngine type).
    void set_fresh_tutorial(bool on);
    bool fresh_tutorial() const { return fresh_tutorial_; }

    // Dialog-observation harness flag (`--observe-dialogs`). The headless
    // probe above makes `quest_modal_top` silently DRAIN the queue (see
    // screens.cpp), which hides the queue ORDER from the harness. With this
    // on, headless runs keep the queue observable (the bar + the `Wb` top are
    // displayed/advanced exactly as in the windowed build). It changes NOTHING
    // about how dialogs are queued or ordered — it only stops the silent
    // drain, so the mode cannot alter the behaviour it exists to measure.
    void set_dialog_observe(bool on) { dialog_observe_ = on; }
    bool dialog_observe() const { return dialog_observe_; }

    // Tutorial handoff (harness): lands the post-tutorial seed the oracle
    // harness installs (`Tutorial="END"`) so the remaining fidelity-tour
    // states run the clean seeded profile. The tutorial chain steps beyond
    // the training fight (STEP_BUY_ITEM -> ... -> END) need the player's
    // shop/map/boss navigation and are recorded only (engine records, never
    // navigates); the port hands off here. Logs the handoff.
    void finish_tutorial_handoff();

    // Dev chrome (SETUP/DISCIPLE toggles — not in the oracle; Dojo wave):
    // hidden unless `--debug-ui` was passed.
    void set_debug_ui(bool on) { debug_ui_ = on; }
    bool debug_ui() const { return debug_ui_; }

    // --- text ---------------------------------------------------------------
    // Draws `text` at (x,y) top-left using the menu font. Returns false
    // when no font is loaded.
    bool draw_text(float x, float y, const std::string& text, float scale,
                   float r, float g, float b);
    // [debug overlay] Pixel width of `text` at `scale` with the menu font
    // (falls back to a fixed advance when the font is not loaded yet).
    float measure_text_px(const std::string& text, float scale);
    // Atlas rect (x,y = top-left, w,h = size).
    bool draw_atlas_rect(const std::string& name, float x, float y, float w, float h,
                         float alpha = 1.0f);
    float measure_text(const sf2::data::font& font, const std::string& text,
                       float scale) const;
    bool draw_text_with_font(const sf2::data::font& font, unsigned int tex, float x,
                             float y, const std::string& text, float scale, float r,
                             float g, float b, float a = 1.0f, bool kerned = false);
    bool draw_text_centered(const sf2::data::font& font, unsigned int tex, float cx,
                            float y, const std::string& text, float scale, float r,
                            float g, float b, float a = 1.0f);

    // The users_default template path (res_root/users_default.xml) — used
    // by the SaveSystem.
    const std::string& res_root() const { return res_root_; }

    // Atlas frame cache for UI (menu/map/shop etc.) — populated at init.
    void register_atlas_frame(const sf2::data::atlas_frame& fr, int tex_w, int tex_h, unsigned int gl_tex);
    bool get_atlas_frame(const std::string& name, sf2::data::atlas_frame* out, int* tex_w, int* tex_h, unsigned int* gl_tex) const;
    // Draws an atlas frame centered at (cx,cy) with optional scale. Returns false if frame missing.
    bool draw_atlas_frame(const std::string& name, float cx, float cy, float scale, float alpha = 1.0f);
    // JS `ef` (L2301193) — the VIEW BASE CLASS shared by the loader (`ad`) and
    // the ACT/TITLE screen (`Rd extends ef`): an opaque black fill plus TWO
    // copies of `E.get(817)` = `loader/bg.jpg` (the second mirrored) tiled
    // across the screen — plus, for the loader only, `E.get(816)` =
    // `loader/logo.png` and the "Loading" line. The ACT overlay must draw the
    // SAME backdrop (`Rd` inherits `ef`'s ctor), otherwise the title sits on a
    // bare black screen (the reported "the act text appears on a black
    // background, no background texture"). Returns false when the loader art
    // is not loaded (headless captures of the boot states).
    bool draw_ef_backdrop(float alpha, bool with_logo, bool cover = false);

private:
    void poll_input();
    void update_fixed(float dt);
    void render_frame();
    // Draws the Preloader/Loader boot overlay (JS `Rg` L1967 / `ad` L1969).
    // `force_loader` draws the `ad` Loader branch (logo + "Loading 100%")
    // instead of the boot Preloader ramp — used for a menu/fight scene change.
    void draw_boot_splash(bool force_loader = false);

    // Loads `menu_font_`/`font_tex_` for the resolved `lang_` (JS asset ids
    // 264/265, `ui/font{lang}`). Factored out of `init` so `reload_language`
    // can re-run it. Never throws.
    void load_menu_font_();
    // Builds the per-language settings-dialog font map (`un.C8`, JS L1917)
    // from `ui/settings_font.dat` (zstd) + `ui/settings_font.png`. Never
    // throws; sets `settings_fonts_loaded_`.
    void load_settings_fonts_();

    // The JS boot progress value (`Rg.gMa` @1014188 + `Ev.x$a` @596102):
    // 0->95 asset ramp, then the `Ev` module ramp 95,96,97,98,99,100.
    int boot_progress_pct() const;

    // Called by ScreenManager boot; builds the initial MainMenu screen.
    void boot();

    int view_w_ = 1280;
    int view_h_ = 720;

    std::string res_root_;
    std::string save_path_;
    // The resolved UI language (JS `G.lang`; default "en", `G.Ska` L2392).
    // `ea.a1`/`ea.b1` overrides set by the settings language tap (JS
    // `un.rHa` case 4 L80610-80620); 0 = no override.
    float ui_a1_override_ = 0.0f;
    float ui_b1_override_ = 0.0f;
    std::string lang_ = "en";
    // Per-language settings-dialog fonts (`un.C8`, JS L1917) + their shared
    // page texture (asset 252/253).
    std::map<std::string, sf2::data::font> settings_fonts_;
    unsigned int settings_font_tex_ = 0;
    bool settings_fonts_loaded_ = false;
    int reload_count_ = 0;

    std::unique_ptr<sf2::render::Renderer> renderer_;
    std::unique_ptr<ScreenManager> screens_;
    std::unique_ptr<SaveSystem> save_;
    std::unique_ptr<FightAssets> fight_assets_;
    std::unique_ptr<QuestEngine> quest_engine_;
    PendingBattle pending_battle_;

    // Shared assets.
    std::unique_ptr<sf2::scene::Sprite> dojo_sprite_;
    std::unique_ptr<sf2::data::font> menu_font_;
    unsigned int font_tex_ = 0;
    // Splash/loader art (JS `Rg` L1967 / `ad` L1969; asset ids 274-279).
    std::unique_ptr<sf2::data::font> splash_loading_font_;
    unsigned int splash_loading_tex_ = 0;
    unsigned int splash_logo_tex_ = 0;
    unsigned int splash_bg_tex_ = 0;
    int splash_logo_w_ = 0;
    int splash_logo_h_ = 0;
    int splash_bg_w_ = 0;
    int splash_bg_h_ = 0;
    // `Tk` (L87): `mG = E.get(278)` cast art + `qe = E.get(274)` scroll art
    // (splash/cast.* + splash/scroll.*, standalone webp/avif).
    unsigned int splash_cast_tex_ = 0;
    unsigned int splash_scroll_tex_ = 0;
    int splash_cast_w_ = 0;
    int splash_cast_h_ = 0;
    int splash_scroll_w_ = 0;
    int splash_scroll_h_ = 0;
    // Loader-screen art (JS `ad` view `tr`, L1867-1868; asset ids 816/817):
    // `loader/logo.png` (`tr.pE`) + `loader/bg.jpg` (`ef.Qa`, tiled mirrored).
    // Distinct from the Preloader's `Tk` splash art (ids 274-279).
    unsigned int loader_logo_tex_ = 0;
    unsigned int loader_bg_tex_ = 0;
    int loader_logo_w_ = 0;
    int loader_logo_h_ = 0;
    int loader_bg_w_ = 0;
    int loader_bg_h_ = 0;

public:
    // `res/ui/loader/bg.jpg` (JS `E.get(817)`), the `ef.Qa` band art.
    unsigned int loader_bg_texture() const { return loader_bg_tex_; }
    int loader_bg_width() const { return loader_bg_w_; }
    int loader_bg_height() const { return loader_bg_h_; }

private:
    // Boot overlay countdown in fixed steps (0 = off; drawn when not headless).
    int boot_splash_frames_ = 0;
    int boot_splash_total_ = 0;
    // Real JS boot timeline (default visible launch): stack stays empty while
    // the async boot loads, Preloader mounts at frame 21, Dojo at frame 142
    // (matching oracle_boot_nav.jsonl ticks/t). Hidden driver probes keep the
    // fast Dojo push unless `--boot-timeline-probe` forces this path.
    bool boot_timeline_ = false;
    int boot_timeline_frame_ = 0;
    int boot_timeline_stage_ = 0;
    // Scene-transition Loader hold (JS `ad.kp` `aHa>30`), fixed steps.
    int scene_loader_frames_ = 0;
    std::unique_ptr<sf2::data::font> digits_font_;
    unsigned int digits_tex_ = 0;
    std::unique_ptr<sf2::data::font> round_font_;
    unsigned int round_tex_ = 0;
    // UI atlas cache: frame name -> frame rect + tex size + GL tex.
    struct AtlasEntry {
        sf2::data::atlas_frame frame;
        int tex_w = 0;
        int tex_h = 0;
        unsigned int gl_tex = 0;
    };
    std::unordered_map<std::string, AtlasEntry> atlas_cache_;

    // Fixed-timestep accumulator (the JS `Us`, L135).
    double acc_ = 0.0;
    double last_time_ = 0.0;
    static constexpr double kFixedDt = 1.0 / 60.0;
    int fixed_steps_ = 0;

    PointerState pointer_;
    std::set<int> keys_pressed_;
    // The physical GLFW keys currently held (per-key edge state). Keyed by
    // the GLFW key code, NOT by the game action: two physical keys bound to
    // one action (A+Left, Space+J, ...) must each keep their own edge, else
    // polling them separately toggled a shared flag every frame and emitted
    // a phantom release of the partner key (holding D fired on_key(D,true) +
    // on_key(RIGHT,false) every tick — cancelled Holds and re-fired taps).
    std::set<int> fight_keys_down_;
    // The raw gamepad button state (JS `rf.Ep`): the held index set last poll
    // plus the harness-injected overrides. `gamepad_prev_` is the previous
    // poll's set, so a change emits one `route_gamepad_input` edge.
    std::set<int> gamepad_held_;
    std::set<int> gamepad_prev_;
    std::unordered_map<int, bool> gamepad_injected_;
    // The `fb` debug-key held edges (the `kDebugKeys` table order; 35 = the
    // `fb.IE` case set incl. GLFW_KEY_RIGHT -> `Gz` 135).
    int debug_keys_down_[35] = {};
    bool injected_click_pending_ = false;
    int injected_click_steps_ = 0;  // remaining fixed steps the click stays pressed
    double injected_x_ = 0.0;
    double injected_y_ = 0.0;
    bool injected_pointer_ = false;  // [probe] pin the pointer position
    double injected_pointer_x_ = 0.0;
    double injected_pointer_y_ = 0.0;

    // Headless/auto-click verify hooks.
    int headless_frames_ = 0;
    bool single_fixed_step_ = false;
    bool auto_click_ = false;
    bool auto_attack_ = false;
    bool debug_ui_ = false;
    // Fresh-profile tutorial (see set_fresh_tutorial).
    bool fresh_tutorial_ = false;
    // Dialog-observation harness flag (see set_dialog_observe).
    bool dialog_observe_ = false;
    // Quest `OpenShop` request (see set_pending_shop).
    bool has_pending_shop_ = false;
    std::string pending_shop_tab_;
    std::string pending_shop_item_;
    int frame_count_ = 0;
    int auto_click_stage_ = 0;
    // [FIX headless determinism] The `Ss.pxb` SFX-throttle clock: a SEPARATE
    // fixed-step accumulator. `live_clock` now tracks the raw presented dt
    // (JS `Pg.xeb`), which makes the throttle compose with boot/stall jumps and
    // shifted 2 extra audio events in the oracle diff; the throttle's own
    // determinism was a deliberate choice, so it keeps the fixed-step deltas.
    double audio_clock_ = 0.0;
};

// JS `Mc.F().T1(name)` (L39736): is pack `name` in the installed pack registry?
// The port models the fully-downloaded state (config_cdn PlatformID="3"
// first-per-name set), the same set that filters moves (`move_pack_availability`).
bool game_pack_available(const std::string& name);

} // namespace sf2::app
