// Screen manager implementation (native `mc`/`$d` port, JS L119-127).

#include "app/screen_manager.hpp"

#include <algorithm>

#include <cstdio>

#include "app/app.hpp"
#include "app/quest_engine.hpp"
#include "app/screens.hpp"

namespace sf2::app {

// [probe, authorised] True while `ScreenManager::render` walks the stack (set
// by `render` below, defined in app.cpp) — lets a sound dispatched from a
// RENDER path be identified.
extern bool g_render_phase;

namespace {

// JS scene names for the quest journal (`xn.iOa`, JS_MAP L432): Results has
// no JS screen (shown inside Fight) so it maps to Fight; unknown ids map to
// "" and skip firing (no misfire on empty comparisons).
std::string quest_scene_name(ScreenId id) {
    switch (id) {
        case kScreenDojo: return "Dojo";
        case kScreenShop: return "Shop";
        case kScreenMap: return "Map";
        case kScreenFight: return "Fight";
        case kScreenProfile: return "Profile";
        case kScreenGeneralMenu: return "GeneralMenu";
        case kScreenResults: return "Fight";
        default: return "";
    }
}

// JS loader screen (`ad`/`Xg`): the oracle trace reports id -1 because the
// loader wrapper has no `DQ`/`dJ` id. Native transition loader entry mirrors
// that stack entry while the destination scene "loads".
class TransitionLoaderScreen : public Screen {
public:
    explicit TransitionLoaderScreen(ScreenManager& mgr) : Screen(mgr, "") {}
    ScreenId id() const override { return static_cast<ScreenId>(-1); }
    // JS loader `ad` extends `Xg` extends `$d` (not `ma`): ot()/GQ() = 0.
    float transition_ot() const override { return 0.0f; }
    float transition_gq() const override { return 0.0f; }
};

// `wa.V8a` (L478476): the DESTINATION screen's tab index for the ChangeTab
// journal. Shop(4) = the pushed payload's `Gj.T5` (the `vj.E0` tab index,
// default 1); Map(5) = 16 (`StoryMapStage`); Profile(7) = 10 (`Perks`);
// else 0 (`Default`).
int wa_v8a(ScreenId id, int shop_tab_index) {
    switch (id) {
        case kScreenShop: return shop_tab_index;
        case kScreenMap: return 16;
        case kScreenProfile: return 10;
        default: return 0;
    }
}

// Fires ChangeTab + SceneLoaded for a navigation edge (JS `wa.mp` L933 +
// `v.qwa` L621757 + `wa.ghb` L934). Never throws, never navigates.
void quest_nav(App& app, const std::string& from, ScreenId to_id) {
    const std::string to = quest_scene_name(to_id);
    if (to.empty()) return;
    try {
        QuestJournal j;
        j.scene_from = from;
        j.scene_to = to;
        // `wa.mp` L933: `var e=ha.F().ta; e.lLa=e.Xo; e.nLa=xn.iOa(a);
        // e=vj.E0(e.DI); let f=wa.V8a(a,b); ... v.qwa(e,f)`. `v.qwa`
        // (L621757) writes `XNa=uh.getName(from)`, `YNa=uh.getName(to)` — tab
        // NAMES normalized through the index tables, never the scene names.
        // `DI` is the CURRENT screen's tracked tab (`Bj.DI`, ctor L1005); ""
        // normalizes to "Default". `V8a`'s shop payload is the pending
        // `OpenShop` tab (the `Gj.T5` the push carried).
        j.tab_from = QuestEngine::tab_name_for_index(
            QuestEngine::tab_index_for_name(app.quest_engine().tab_owner()));
        int shop_idx = 1;  // `b!=null ? b.T5 : 1`
        if (to_id == kScreenShop && app.has_pending_shop()) {
            shop_idx = QuestEngine::tab_index_for_name(app.pending_shop_tab());
            if (shop_idx == 0) shop_idx = 1;
        }
        j.tab_to = QuestEngine::tab_name_for_index(wa_v8a(to_id, shop_idx));
        try {
            j.player_level = app.save().load().level;
        } catch (const std::exception&) {
        }
        const std::vector<std::string> fired =
            app.quest_engine().fire(app, "ChangeTab", j);
        // `wa.mp` (L933): `if(d && v.qwa(e,f)) return !1;`. `v.qwa` (L621757)
        // is `return ha.F().Sf("QUEST_EVENT_CHANGE_TAB")`, and `Sf` (L522497)
        // is `return this.RA(a)?(this.qT(),!0):!1` — TRUE when at least one
        // quest MATCHED. `wa.mp` then ABORTS the navigation: it never runs
        // `this.Td.Tf=a` / `this.fLa()`, so `wa.ghb` (L934) never fires
        // `QUEST_EVENT_SCENE_LOADED` for this edge. The matched quest owns the
        // transition (e.g. `StoryTutorialBuyItem`'s `OpenShop` -> `go.Thb` ->
        // `mp(4,...)`, or `FixShopOpen`'s `ChangeScene Shop`), and on THAT
        // later edge `StoryTutorialRetryGoToMap`'s `step==MAP` condition is not
        // yet satisfiable (the buy lesson holds the chain). Without the abort
        // the port fired SceneLoaded on the same edge and `RetryGoToMap` re-
        // queued the same `tutorial_buy_knives` dialog (the double-dialog bug).
        if (!fired.empty()) {
            // The outer nav is aborted, but the matched quest's own
            // `ChangeScene`/`OpenShop` mounts the SAME target (the port already
            // pushed it, so `do_navigate` sees it current) and its `wa.ghb`
            // SceneLoaded clears the scene-scoped guidance. Mirror that reset
            // here so a nav highlight aimed at the target scene is consumed.
            app.quest_engine().set_current_scene(to);
            app.quest_engine().enter_scene_guidance(to);
            std::fprintf(stdout,
                         "[quest] ChangeTab matched -> wa.mp abort (no SceneLoaded) "
                         "scene=%s->%s\n",
                         from.c_str(), to.c_str());
            std::fflush(stdout);
            return;
        }
        // `wa.ghb` L934: `ha.F().ta.Xo = xn.iOa(this.Td.Tf)` immediately before
        // `Sf("QUEST_EVENT_SCENE_LOADED")`. Set AFTER the ChangeTab fire (which
        // still sees the OLD `Xo`, as `wa.mp` L933 captured `lLa` first) and
        // before SceneLoaded so `_$CurrentScene` (`Bj` L961) reads the new scene.
        app.quest_engine().set_current_scene(to);
        app.quest_engine().fire(app, "SceneLoaded", j);
        // The destination ctor's own `DI` write (JS): the Map sets
        // `StoryMapStage` (L1094741/L1096479); Shop/Profile leave it.
        if (to_id == kScreenMap) app.quest_engine().set_tab_owner("StoryMapStage");
    } catch (const std::exception&) {
    }
}

} // namespace

Screen::Screen(ScreenManager& mgr, std::string name) : mgr_(mgr), name_(std::move(name)) {}

App& Screen::app() const { return mgr_.app(); }

void Screen::update(float dt) {
    if (!active_) {
        return;
    }
    time_ += dt;
    // JS `ma.Bd` (L77123-77157): ONE control per press - the TOPMOST hit. The
    // per-screen `za` column is appended LAST to the screen content by `ma.D1`
    // (L76928-76934 `this.kA = this.Qo(za)`), so its rail / five `Le` rows beat
    // every body control they overlap. Dispatch the chrome HERE, before the
    // body, and drop the press edge: the body screens ran their own hit tests
    // AND left the press for `za_update`, so one press fired both layers (the
    // guided tutorial Map press at (193,228) also landed on the Shop's
    // TRY/EQUIP plate and unequipped the just-bought knives).
    if (app().pointer().pressed && za_nav_claims_press(app(), id())) {
        za_nav_take_press(app(), *this, id());
        app().clear_pointer_press();  // the chrome consumed the press edge
    }
    update_impl(dt);
}

void Screen::render(App& app) { render_impl(app); }

void Screen::push(ScreenId id) { mgr_.push(make_screen(mgr_, id)); }

void ScreenManager::push(std::unique_ptr<Screen> screen) {
    if (screen == nullptr) {
        return;
    }
    const std::string nav_from =
        stack_.empty() ? std::string() : quest_scene_name(stack_.back()->id());
    push_impl(std::move(screen), nav_from);
}

void ScreenManager::push(std::unique_ptr<Screen> screen, const std::string& nav_from) {
    if (screen == nullptr) {
        return;
    }
    push_impl(std::move(screen), nav_from);
}

void ScreenManager::push_immediate(std::unique_ptr<Screen> screen) {
    if (screen == nullptr) return;
    const std::string nav_from =
        stack_.empty() ? std::string() : quest_scene_name(stack_.back()->id());
    push_impl_immediate(std::move(screen), nav_from);
}

void ScreenManager::push_immediate(std::unique_ptr<Screen> screen,
                                   const std::string& nav_from) {
    if (screen == nullptr) return;
    push_impl_immediate(std::move(screen), nav_from);
}

bool ScreenManager::prepare_scene_loader(ScreenId pushed_id) {
    // JS `mc.Taa` mounts the loader wrapper when the target scene's `Pea()` is
    // non-empty. The native synchronous asset load models that cache:
    //   - Dojo: preloaded at boot (`Rg.load`), clean on first mount; every
    //     later mount reloads (`G.Qr(1355)`).
    //   - Shop/Map/Profile: load only on first mount.
    //   - Fight: the oracle trace mounts the loader before the Fight screen
    //     (`[5 state5, -1 state3] -> [6 state0]`), so it loads too.
    bool loader = false;
    switch (pushed_id) {
        case kScreenDojo:
            loader = scene_data_cached_.count(kScreenDojo) == 0;
            scene_data_cached_.erase(kScreenDojo);
            break;
        case kScreenShop:
        case kScreenMap:
        case kScreenProfile:
            if (scene_data_cached_.count(pushed_id) == 0) {
                scene_data_cached_.insert(pushed_id);
                loader = true;
            }
            break;
        case kScreenFight:
            loader = true;
            break;
        default:
            break;
    }
    if (loader) app_.begin_scene_loader();
    return loader;
}

void ScreenManager::push_impl_immediate(std::unique_ptr<Screen> screen,
                                        const std::string& nav_from) {
    const ScreenId pushed_id = screen->id();
    const bool overlay = pushed_id == kScreenResults || pushed_id == kScreenSettings;
    if (overlay) {
        if (!stack_.empty()) stack_.back()->set_state(kStateCovered);
    } else {
        if (pushed_id != kScreenFight) prepare_scene_loader(pushed_id);
        while (!stack_.empty()) {
            stack_.back()->set_state(kStateCovered);
            history_.push_back(std::move(stack_.back()));
            stack_.pop_back();
        }
    }
    screen->set_state(kStateActive);
    std::fprintf(stdout, "[screen] push %s (id=%d) — stack now %zu\n", screen->name().c_str(),
                 static_cast<int>(screen->id()), stack_.size() + 1);
    std::fflush(stdout);
    stack_.push_back(std::move(screen));
    if (pushed_id != kScreenResults) {
        quest_nav(app_, nav_from, pushed_id);
    }
}

void ScreenManager::push_impl(std::unique_ptr<Screen> screen, const std::string& nav_from) {
    const ScreenId pushed_id = screen->id();
    const bool overlay = pushed_id == kScreenResults || pushed_id == kScreenSettings;
    if (transition_ != TransitionKind::None) finish_transition_now();
    std::fprintf(stdout, "[screen] push %s (id=%d) — stack now %zu\n", screen->name().c_str(),
                 static_cast<int>(screen->id()), stack_.size() + 1);
    std::fflush(stdout);
    if (overlay) {
        if (!stack_.empty()) stack_.back()->set_state(kStateCovered);
        screen->set_state(kStateActive);
        stack_.push_back(std::move(screen));
        if (pushed_id != kScreenResults) quest_nav(app_, nav_from, pushed_id);
        dump_ui_state();
        return;
    }
    const bool use_loader = prepare_scene_loader(pushed_id);
    if (stack_.empty()) {
        // JS `ae.spb` (kind 0): empty stack -> the screen enters alone
        // (state2 active -> state3 active).
        screen->set_state(kStateEntering);
        stack_.push_back(std::move(screen));
        transition_ = TransitionKind::EnterSingle;
        transition_phase_ = 2;  // JS kind 0: state2 fade-in phase
        transition_time_ = 0.0;
        if (stack_.back()->transition_ot() <= 0.0f) {
            stack_.back()->set_state(kStateActive);
            transition_ = TransitionKind::None;
        }
        if (pushed_id != kScreenResults) quest_nav(app_, nav_from, pushed_id);
        return;
    }
    std::unique_ptr<Screen> old = std::move(stack_.back());
    stack_.pop_back();
    while (!stack_.empty()) {
        stack_.back()->set_state(kStateCovered);
        history_.push_back(std::move(stack_.back()));
        stack_.pop_back();
    }
    if (use_loader) {
        // JS Taa loader branch: stack [old state5 active, loader(-1) state3
        // active]; loader owns the pending destination; when the loader image
        // completes (`kpb` -> `ipb` -> `TKa`) the old screen is shifted out and
        // the destination enters via the kind-3 phases.
        transition_old_gq_ = old->transition_gq();
        old->set_state(kStateLeaving);
        auto loader = std::make_unique<TransitionLoaderScreen>(*this);
        loader->set_state(kStateActive);
        stack_.push_back(std::move(old));
        stack_.push_back(std::move(loader));
        pending_screen_ = std::move(screen);
        transition_ = TransitionKind::PushLoader;
        transition_phase_ = 0;
        transition_time_ = 0.0;
        loader_updates_ = 0;
    } else {
        // JS kind 3 (`ae.TKa`): [old5, new0] -> [old6, new1] ->
        // [old6, new2] -> [new3], with timed QQ/ot phases.
        transition_old_gq_ = old->transition_gq();
        old->set_state(kStateLeaving);
        screen->set_state(kStateHidden);
        stack_.push_back(std::move(old));
        stack_.push_back(std::move(screen));
        transition_ = TransitionKind::PushNoLoader;
        transition_phase_ = 1;  // constructor update(0) state0 -> state1
        transition_time_ = 0.0;
    }
    if (pushed_id != kScreenResults) quest_nav(app_, nav_from, pushed_id);
}

int ScreenManager::loader_hold_ticks(ScreenId target) const {
    // JS `ad.kp()` = `super.kp() ? aHa > 30 : false`: the bar shows the
    // Loading % until the asset batch reports complete, then counts 31 render
    // frames. The oracle boot-nav trace measured the resulting loader holds:
    // Map 52 ticks (53 active updates incl. the first frame), Fight 64 ticks
    // (65 updates). Native preloads assets synchronously, so the async part is
    // represented by the measured per-target hold; other targets use the
    // JS aHa>30 minimum (32 active updates).
    switch (target) {
        case kScreenMap: return 53;
        case kScreenFight: return 65;
        default: return 32;
    }
}

void ScreenManager::advance_transition() {
    if (transition_ == TransitionKind::None) return;
    // JS `mc.aa(a)` passes the fixed 60 Hz step (double 1/60) into the `ae`
    // transition; `ae.update` accumulates `time` and tests `ed(duration)`.
    const double step = 1.0 / 60.0;
    bool add_step = true;
    for (int guard = 0; guard < 8 && transition_ != TransitionKind::None; ++guard) {
        if (add_step) transition_time_ += step;
        add_step = false;
        bool chain_zero = false;
        switch (transition_) {
            case TransitionKind::EnterSingle: {
                Screen* scr = stack_.empty() ? nullptr : stack_.back().get();
                if (scr == nullptr) { transition_ = TransitionKind::None; break; }
                const double dur = static_cast<double>(scr->transition_ot());
                const double a = dur <= 0.0 ? 1.0 : std::min(1.0, transition_time_ / dur);
                if (a < 1.0) break;
                scr->set_state(kStateActive);
                transition_ = TransitionKind::None;
                transition_phase_ = 0;
                break;
            }
            case TransitionKind::PushNoLoader:
            case TransitionKind::PushLoader: {
                // Loader hold phase (kind-1 pu==1): old+loader stay visible
                // until the loader timer completes, then JS ipb/TKa shifts old
                // out and the kind-3 phases drive the destination.
                if (transition_ == TransitionKind::PushLoader && transition_phase_ == 0) {
                    ++loader_updates_;
                    const ScreenId target = pending_screen_ != nullptr
                                                ? pending_screen_->id()
                                                : (stack_.empty() ? kScreenMap
                                                                  : stack_.back()->id());
                    if (loader_updates_ < static_cast<unsigned>(loader_hold_ticks(target))) {
                        break;
                    }
                    for (auto& sc : stack_) {
                        if (sc == nullptr) continue;
                        if (sc->id() == static_cast<ScreenId>(-1)) {
                            sc->set_state(kStateDestroyed);
                        } else {
                            sc->set_state(kStateCovered);
                            history_.push_back(std::move(sc));
                        }
                    }
                    stack_.clear();
                    if (pending_screen_ != nullptr) {
                        pending_screen_->set_state(kStateHidden);
                        stack_.push_back(std::move(pending_screen_));
                    }
                    transition_phase_ = 1;
                    transition_time_ = 0.0;
                    add_step = false;
                    break;
                }
                Screen* old_scr = nullptr;
                Screen* new_scr = stack_.empty() ? nullptr : stack_.back().get();
                if (transition_ == TransitionKind::PushNoLoader && stack_.size() >= 2) {
                    old_scr = stack_[stack_.size() - 2].get();
                }
                if (new_scr == nullptr) { transition_ = TransitionKind::None; break; }
                if (transition_phase_ == 1) {
                    // TKa state1: old fade-out step (one tick, no state change).
                    const double dur = static_cast<double>(transition_old_gq_) / 2.0;
                    const double a = dur <= 0.0 ? 1.0 : std::min(1.0, transition_time_ / dur);
                    transition_phase_ = 2;
                    transition_time_ = 0.0;
                    if (a >= 1.0) chain_zero = true;
                    break;
                }
                if (transition_phase_ == 2) {
                    // TKa state2: old covered6, new pending1 (hidden), then
                    // update(0) evaluates the QQ wait.
                    if (old_scr != nullptr) old_scr->set_state(kStateCovered);
                    new_scr->set_state(kStatePending);
                    transition_phase_ = 3;
                    transition_time_ = 0.0;
                    chain_zero = true;
                    break;
                }
                if (transition_phase_ == 3) {
                    // TKa state3: wait new.QQ(old) (Dojo from Preloader: 1 s).
                    const float qq = new_scr->transition_qq(old_scr);
                    if (transition_time_ < static_cast<double>(qq)) break;
                    new_scr->set_state(kStateEntering);
                    transition_phase_ = 4;
                    transition_time_ = 0.0;
                    if (new_scr->transition_ot() <= 0.0f) chain_zero = true;
                    break;
                }
                // TKa state4: fade-in over ot()/2; on completion old leaves the
                // visible stack into history and the new screen becomes active.
                const double dur = static_cast<double>(new_scr->transition_ot()) / 2.0;
                const double a = dur <= 0.0 ? 1.0 : std::min(1.0, transition_time_ / dur);
                if (a < 1.0) break;
                if (transition_ == TransitionKind::PushNoLoader && stack_.size() >= 2) {
                    std::unique_ptr<Screen> old = std::move(stack_.front());
                    old->set_state(kStateCovered);
                    stack_.erase(stack_.begin());
                    history_.push_back(std::move(old));
                }
                new_scr->set_state(kStateActive);
                transition_ = TransitionKind::None;
                transition_phase_ = 0;
                break;
            }
            default:
                transition_ = TransitionKind::None;
                break;
        }
        if (chain_zero) {
            transition_time_ = 0.0;
            add_step = false;
            continue;
        }
        break;
    }
}

void ScreenManager::finish_transition_now() {
    if (transition_ == TransitionKind::None) return;
    if (transition_ == TransitionKind::EnterSingle) {
        if (!stack_.empty()) stack_.back()->set_state(kStateActive);
        transition_ = TransitionKind::None;
        transition_phase_ = 0;
        transition_time_ = 0.0;
        return;
    }
    if (transition_ == TransitionKind::PushNoLoader) {
        if (stack_.size() >= 2) {
            std::unique_ptr<Screen> old = std::move(stack_.front());
            old->set_state(kStateCovered);
            stack_.erase(stack_.begin());
            history_.push_back(std::move(old));
        }
        if (!stack_.empty()) stack_.back()->set_state(kStateActive);
        transition_ = TransitionKind::None;
        transition_phase_ = 0;
        transition_time_ = 0.0;
        return;
    }
    if (transition_ == TransitionKind::PushLoader) {
        if (pending_screen_ != nullptr) {
            while (!stack_.empty()) {
                std::unique_ptr<Screen> old = std::move(stack_.back());
                stack_.pop_back();
                if (old != nullptr && old->id() != static_cast<ScreenId>(-1)) {
                    old->set_state(kStateCovered);
                    history_.push_back(std::move(old));
                }
            }
            pending_screen_->set_state(kStateActive);
            stack_.push_back(std::move(pending_screen_));
        } else if (!stack_.empty()) {
            stack_.back()->set_state(kStateActive);
        }
        transition_ = TransitionKind::None;
        transition_phase_ = 0;
        transition_time_ = 0.0;
        loader_updates_ = 0;
    }
}

void ScreenManager::reset_for_boot_sequence() {
    clear();
    scene_data_cached_.clear();
    scene_data_cached_.insert(kScreenDojo);
    ui_last_sig_ = "\x01";
    ui_tick_ = 1;
    transition_time_ = 0.0;
    transition_old_gq_ = 0.25f;
    loader_updates_ = 0;
}

void ScreenManager::pop() {
    if (transition_ != TransitionKind::None) finish_transition_now();
    if (stack_.empty()) {
        return;
    }
    Screen* popped = stack_.back().get();
    std::fprintf(stdout, "[screen] pop %s (id=%d) — stack now %zu\n", popped->name().c_str(),
                 static_cast<int>(popped->id()), stack_.size() - 1);
    std::fflush(stdout);
    popped->set_state(kStateDestroyed);
    const ScreenId popped_id = popped->id();
    const std::string nav_from = quest_scene_name(popped_id);
    stack_.pop_back();
    // The screen beneath is either a native overlay's scene (Results over
    // Fight) or the covered scene restored from the push-shift history.
    if (!stack_.empty()) {
        stack_.back()->set_state(kStateActive);
    } else if (!history_.empty()) {
        std::unique_ptr<Screen> prev = std::move(history_.back());
        history_.pop_back();
        // [FIX stale Dojo on return — JS `wa.fLa` L933] The JS does NOT keep a
        // covered scene alive: every `wa.mp` runs `fLa` -> `Zd.load(Tf)` which
        // DESTROYS the old scene and CONSTRUCTS the destination fresh. The Dojo
        // is a real `FightNone` scene (`Tf.init` L1015725 also `G.Qr(1355)`s an
        // asset so the next mount reloads), so a Fight->Dojo return rebuilds
        // the whole hub — no stale hub fighter/pose/quest state. Rebuild it
        // here (mirroring `push_impl`'s Dojo loader arm).
        if (prev != nullptr && prev->id() == kScreenDojo) {
            // The JS `za.instance` is a singleton: `wa.mp` -> `A6()` rebuilds
            // the column content without collapsing it, so carry the nav state
            // across the scene rebuild (the tours navigate the hub nav right
            // after a return).
            za_nav_capture(kScreenDojo);
            prev->set_state(kStateDestroyed);
            prev.reset();
            auto fresh = make_screen(*this, kScreenDojo);
            za_nav_restore(kScreenDojo);
            if (scene_data_cached_.count(kScreenDojo) == 0) app_.begin_scene_loader();
            scene_data_cached_.erase(kScreenDojo);  // `G.Qr(1355)` on every init
            std::fprintf(stdout, "[screen] Dojo scene REBUILT fresh on re-entry (nav preserved)\n");
            std::fflush(stdout);
            if (fresh != nullptr) {
                fresh->set_state(kStateActive);
                stack_.push_back(std::move(fresh));
            }
        } else if (prev != nullptr) {
            prev->set_state(kStateActive);
            stack_.push_back(std::move(prev));
        }
    }
    // Popping Results is not a JS scene change (see `push_impl`): skip the
    // spurious "Fight"->"Fight" ChangeTab/SceneLoaded. The real edge
    // (Fight->Map) still fires when the Fight itself is popped next.
    if (popped_id != kScreenResults && !stack_.empty()) {
        quest_nav(app_, nav_from, stack_.back()->id());
    }
}

void ScreenManager::clear() {
    pending_screen_.reset();
    transition_ = TransitionKind::None;
    transition_phase_ = 0;
    transition_time_ = 0.0;
    loader_updates_ = 0;
    while (!stack_.empty()) {
        stack_.back()->set_state(kStateDestroyed);
        stack_.pop_back();
    }
    history_.clear();
}

void ScreenManager::update(float dt) {
    ++ui_tick_;
    advance_transition();
    // The JS mc.aa iterates the stack; active screens get their update pass
    // (`$d.active` gates `d.aa(a)` in the JS L125).
    for (std::size_t i = 0; i < stack_.size(); ++i) {
        if (stack_[i] != nullptr && stack_[i]->active()) {
            stack_[i]->update(dt);
        }
    }
    dump_ui_state();
}

// `--dump-ui`: one `{"t":"ui"}` line per stack-signature change (the JS
// `emitUi` in trace.js). Ids/state/active mirror the JS `mc.stack` entries
// (`$d.DQ`/`dJ`, `$d.state`, `$d.active`); `t` is the screen's own time.
static const char* ui_screen_name(int id) {
    switch (id) {
        case 0: return "Preloader";
        case 2: return "Loader";
        case 3: return "Dojo";
        case 4: return "Shop";
        case 5: return "Map";
        case 6: return "Fight";
        case 7: return "Profile";
        case 8: return "GeneralMenu";
        case 9: return "Pvp";
        case 10: return "Results";
        case 11: return "Settings";
        default: return "";
    }
}

void ScreenManager::dump_ui_state() {
    if (ui_dump_path_.empty()) return;
    std::string sig;
    for (const std::unique_ptr<Screen>& s : stack_) {
        if (s == nullptr) continue;
        sig += std::to_string(static_cast<int>(s->id()));
        sig += ':';
        sig += std::to_string(s->state());
        sig += ':';
        sig += (s->active() ? '1' : '0');
        sig += ';';
    }
    if (sig == ui_last_sig_) return;
    ui_last_sig_ = sig;
    if (ui_dump_file_ == nullptr) {
        if (fopen_s(&ui_dump_file_, ui_dump_path_.c_str(), "wb") != 0 ||
            ui_dump_file_ == nullptr) {
            return;
        }
    }
    std::fprintf(ui_dump_file_, "{\"t\":\"ui\",\"tick\":%llu,\"stack\":[",
                 static_cast<unsigned long long>(ui_tick_));
    bool first = true;
    for (const std::unique_ptr<Screen>& s : stack_) {
        if (s == nullptr) continue;
        std::fprintf(ui_dump_file_,
                     "%s{\"id\":%d,\"name\":\"%s\",\"state\":%d,\"active\":%d,"
                     "\"t\":%.3f}",
                     first ? "" : ",", static_cast<int>(s->id()),
                     ui_screen_name(static_cast<int>(s->id())), s->state(),
                     s->active() ? 1 : 0, static_cast<double>(s->time()));
        first = false;
    }
    std::fprintf(ui_dump_file_, "]}\n");
    std::fflush(ui_dump_file_);
}

void ScreenManager::render(App& app) {
    g_render_phase = true;
    // Skip the screens BELOW the topmost `covers_below()` screen: the fight's
    // location layers are opaque, so the Dojo hub underneath must not be drawn
    // (it cost ~9 ms/frame — the "fps dropped to 20" report).
    std::size_t first = 0;
    for (std::size_t i = stack_.size(); i > 0; --i) {
        if (stack_[i - 1] != nullptr && stack_[i - 1]->covers_below()) {
            first = i - 1;
            break;
        }
    }
    for (std::size_t i = first; i < stack_.size(); ++i) {
        if (stack_[i] != nullptr) {
            stack_[i]->render(app);
        }
    }
    g_render_phase = false;
}

} // namespace sf2::app
