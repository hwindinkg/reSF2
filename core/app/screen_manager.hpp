#pragma once

// Screen manager — the native port of the game's `mc.K` (JS_MAP §1.6,
// sf2.502f0946.js L122-127) and the screen-state base `$d` (L119-122).
//
// JS semantics ported here:
//   - `mc.K.stack[]` — a stack of screen states; the top is the current
//     screen. `mc.aa` (L124) runs the transition state machine (`pu` 1..3)
//     then updates every active state (`d.aa(a)` = `$d.aa` -> `elements.oja`).
//   - `$d` — the screen-state base: `state` (the `Te(n)` state machine,
//     L121), `active`, `time`, `elements` (a `Db` scene node), `Mr` (the
//     manager), `caller`, `info`. `$d.jI(cls, info)` pushes a new screen
//     (`this.Mr.Taa(cls, this, info)`, L120).
//   - `Taa(cls, caller, info)` (L126) pushes a screen onto the stack and
//     starts a transition; `B()` (L124) pops.
//
// The native port keeps the stack + update/render passes; the fade
// transitions are simplified (a fixed-duration cross-fade via the screen
// state, flagged below) — the JS `ae` transition classes are not ported
// verbatim. The screen `state` values follow `Te(n)` (L121): 0 = hidden,
// 2 = entering (active), 3 = active, 5 = leaving, 7 = destroyed.

#include <cstdint>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace sf2::app {

class Screen;
class App;
class ScreenManager;

// Screen ids — mirror of `xn` (JS L1167-1168). Only the ids the shell
// uses are exposed; the JS enum is 0=Preloader, 2=Loader, 3=Dojo, 4=Shop,
// 5=Map, 6=Fight, 7=Profile, 8=GeneralMenu, 9=Pvp. `kScreenResults` is a
// native-only id (the JS shows the results inside the Fight screen; the
// native shell gives it a dedicated screen for the clean flow).
// The standalone Moves (12) and Bracket (13) ids are deleted: neither has a
// JS screen (Moves is a Profile tab, `To.kOa`=11 L2201; `Xr` is a map panel)
// — PORT_AUDIT_UI §3 items 31/32.
enum ScreenId : int {
    kScreenPreloader = 0,
    kScreenDojo = 3,
    kScreenShop = 4,
    kScreenMap = 5,
    kScreenFight = 6,
    kScreenProfile = 7,
    kScreenGeneralMenu = 8,
    kScreenResults = 10,
    kScreenSettings = 11,
};

// Screen-state values ($d.Te, JS L121: 2/3/5 active, else inactive).
enum ScreenState : int {
    kStateHidden = 0,
    kStatePending = 1,
    kStateEntering = 2,
    kStateActive = 3,
    kStateLeaving = 5,
    kStateCovered = 6,
    kStateDestroyed = 7,
};

// The screen-state base — native `$d`.
class Screen {
public:
    explicit Screen(ScreenManager& mgr, std::string name);
    virtual ~Screen() = default;

    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;

    virtual ScreenId id() const = 0;
    const std::string& name() const { return name_; }

    // Update pass — called once per fixed 60 Hz tick (the JS `$d.aa(a)`
    // -> `elements.oja(a)`; the port calls `update_impl`).
    void update(float dt);
    // Render pass (the JS `$d.Ea(a)` -> `elements.nja(a)`).
    void render(App& app);

    // Push a new screen on top of this one (the JS `$d.jI(cls, info)`).
    void push(ScreenId id);

    // Transition helpers — the simplified port of `Te(n)`/`Dw(a)`/`ym(a)`.
    // The shell drives these from the manager; the JS fade is replaced by
    // an instantaneous switch (the exact `ae` fade is out of scope — the
    // screen flow is what matters this phase). Only the entering/active
    // states update; leaving/hidden screens are frozen beneath the top.
    void set_state(int state) {
        state_ = state;
        // JS `$d.Te` L121: active for 2/3/5 (the fading screen stays active
        // until state 6), inactive otherwise.
        active_ = (state == kStateEntering || state == kStateActive ||
                   state == kStateLeaving);
    }
    int state() const { return state_; }
    bool active() const { return active_; }

    // JS `$d` transition durations (`ae.update`): `QQ(old)` wait before the
    // new screen enters, `ot()` fade-in duration, `GQ()` fade-out duration.
    // Base `$d` returns 0 for all; `ma` scene screens override GQ=.25 and
    // ot=.5; Preloader `Rg` overrides ot=.25; Dojo `Tf` overrides QQ(old
    // Preloader)=1s. Native scene screens inherit ma's values by default;
    // loader/preloader override below.
    virtual float transition_qq(const Screen* old) const { (void)old; return 0.0f; }
    virtual float transition_ot() const { return 0.5f; }
    virtual float transition_gq() const { return 0.25f; }

    float time() const { return time_; }

    // Hook for the screen's own per-frame logic (JS subclasses override
    // `aa`). Default does nothing.
    virtual void update_impl(float dt) { (void)dt; }
    // Hook for rendering (JS subclasses override `Ea`). Default draws
    // nothing.
    virtual void render_impl(App& app) { (void)app; }
    // Hook for keyboard events (the JS `Ik` keyboard input screen; the
    // FightScreen maps GLFW keys -> the game's key types). Default does
    // nothing.
    virtual void on_key(int glfw_key, bool down) { (void)glfw_key; (void)down; }

    // [FIX fps 20 — double scene draw] True when this screen paints EVERY
    // pixel itself, so the screens below it need not render. The fight's
    // location layers cover the whole viewport, so re-drawing the Dojo hub
    // underneath every fight frame cost the hub's ~9 ms scene for nothing
    // (measured `SF2_TRACE_RENDER`: fight `render_impl` 0.5 ms vs the 9.5 ms
    // `screen=6` scene; the dojo under it was 9 ms). Screens that composite
    // over the one below (Results -> fight, Shop/Profile/Settings -> dojo)
    // keep the default `false`.
    virtual bool covers_below() const { return false; }

    ScreenManager& manager() const { return mgr_; }
    App& app() const;

protected:
    ScreenManager& mgr_;
    std::string name_;
    float time_ = 0.0f;
    bool active_ = false;
    int state_ = kStateHidden;
};

// The screen manager — native `mc.K` (JS L122-127).
class ScreenManager {
public:
    explicit ScreenManager(App& app) : app_(app) {
        // JS `Rg.load` (L1967) preloads the Dojo's `Yv()` assets
        // (`a.concat(Object.create(Tf.prototype).Yv())`) at boot, so the
        // Dojo's FIRST mount has an empty `Pea()` and mounts with no loader.
        scene_data_cached_.insert(kScreenDojo);
    }

    // Push a screen onto the stack (the JS `Taa`). The screen becomes the
    // top; the JS transition state timeline (`ae` kind 0/1/3) is stepped by
    // `update` (state0/1/2/3 or loader screen -1 -> 0/2/3; the covered scene
    // is shifted into history_ on completion).
    void push(std::unique_ptr<Screen> screen);

    // Push with an explicit navigation source scene. The empty-stack boot
    // edge needs this: JS mounts Preloader(0) -> Loader(2) -> Dojo(3), so the
    // boot `ChangeTab` carries SceneFrom="Loader" (`wa.mp` L933 -> `v.qwa`),
    // not the empty port stack's "" (None).
    void push(std::unique_ptr<Screen> screen, const std::string& nav_from);

    // Immediate push without transition frames: harness/direct-boot setup
    // only (the real UI and quest navigation use push with the JS timeline).
    void push_immediate(std::unique_ptr<Screen> screen);
    void push_immediate(std::unique_ptr<Screen> screen, const std::string& nav_from);

    // Reset visible/history/transition state and asset-cache model for the
    // `--boot-nav-probe` staged boot sequence (Preloader -> Dojo -> Map -> Fight).
    void reset_for_boot_sequence();
    bool transitioning() const { return transition_ != TransitionKind::None; }
    std::uint64_t ui_tick() const { return ui_tick_; }
    void set_ui_tick(std::uint64_t t) { ui_tick_ = t; }
    void ui_tick_reset_for_trace() { ui_tick_ = 1; ui_last_sig_ = "\x01"; }
    int loader_hold_ticks(ScreenId target) const;

    // Pop the top screen (the JS `B` on the top state). When the stack
    // becomes empty the app stays on a blank screen.
    void pop();

    // Update all active screens (the JS `mc.aa`, L124). The top screen's
    // update runs last (drawn on top).
    void update(float dt);

    // Render all screens back-to-front (the JS `mc.Ea`, L125).
    void render(App& app);

    Screen* top() const {
        return stack_.empty() ? nullptr : stack_.back().get();
    }

    // The current screen id (the JS trace's `mc.K.stack[top].DQ()`).
    int current_id() const {
        return top() != nullptr ? static_cast<int>(top()->id()) : -1;
    }

    const std::vector<std::unique_ptr<Screen>>& stack() const { return stack_; }

    // Destroy the whole visible stack AND the covered-scene history (used by
    // `App::load_language`'s full-reload reset).
    void clear();

    App& app() const { return app_; }

    // `--dump-ui`: mechanical UI screen-state trace (the JS `mc` stack
    // reproduced). Writes one `{"t":"ui"}` JSONL line to `path` on every
    // stack-signature change, mirroring `trace.js` `emitUi` so
    // reference/tools/compare_ui.py can diff the two stacks.
    void enable_ui_dump(const std::string& path) {
        ui_dump_path_ = path;
        ui_last_sig_ = "\x01";  // allow the initial empty stack line
    }
    void dump_ui_state();

private:
    // Shared push body (both overloads): activates the screen, pushes it and
    // fires the navigation edge (`quest_nav`) with the given source scene.
    void push_impl(std::unique_ptr<Screen> screen, const std::string& nav_from);
    void push_impl_immediate(std::unique_ptr<Screen> screen, const std::string& nav_from);
    bool prepare_scene_loader(ScreenId id);
    void advance_transition();
    void finish_transition_now();

    enum class TransitionKind { None, EnterSingle, PushNoLoader, PushLoader };
    TransitionKind transition_ = TransitionKind::None;
    int transition_phase_ = 0;
    double transition_time_ = 0.0;
    float transition_old_gq_ = 0.25f;
    unsigned loader_updates_ = 0;
    std::uint64_t ui_tick_ = 1;
    std::unique_ptr<Screen> pending_screen_;

    App& app_;
    // Visible stack (`mc.K.stack`): the current scene plus any native overlay
    // screens that composite over it (Results=10 / Settings=11 — the JS keeps
    // Results inside Fight and Settings as a dialog, so those do not replace
    // the scene beneath).
    std::vector<std::unique_ptr<Screen>> stack_;
    // Covered scenes shifted out after a scene push. JS `mc.aa` does
    // `this.stack.shift()` when the transition completes (stack depth returns
    // to 1); the native shell's immediate transition mirrors that stack
    // composition, keeping the covered screen in this history so the native
    // pop-based back navigation can restore/rebuild it.
    std::vector<std::unique_ptr<Screen>> history_;
    // JS asset-cache model for the `ad` Loader mount (`mc.Taa` L63240 /
    // `Pea` L60160). `Pea()` is the scene's `Yv()` minus every id already in
    // `G.data.v`; the port preloads every asset at boot, so this set stands in
    // for `G.data.v`: a scene is "cached" once its first mount loaded it. The
    // Dojo is pre-seeded in the ctor (`Rg.load` L1967) and erased on every
    // mount because `Tf.init` (L1015725) frees asset 1355 (`G.Qr(1355)`) right
    // after, so every LATER Dojo mount has `Pea()={1355}`. Map/Shop/Profile
    // never call `G.Qr` on their `Yv()` ids, so they load only on the first
    // mount. Fight(6)/Results(10) are excluded in `push_impl`.
    std::set<int> scene_data_cached_;

    // UI screen-state trace (see enable_ui_dump).
    std::string ui_dump_path_;
    std::FILE* ui_dump_file_ = nullptr;
    std::string ui_last_sig_;
};

} // namespace sf2::app
