// Magic/effect containers — see magic_effects.hpp for the JS refs.

#include "scene/magic_effects.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace sf2::scene {

namespace {

// Builds a `ni` frame run from the `fight/fx` atlas naming convention:
// `<prefix>/<prefix>_<i>` for i in [1, count] (e.g. "hit_blade/hit_blade_7").
std::vector<std::string> fx_frames(const char* prefix, int count) {
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(count));
    for (int i = 1; i <= count; ++i) {
        out.push_back(std::string(prefix) + "/" + prefix + "_" + std::to_string(i));
    }
    return out;
}

}  // namespace

// The loaded magic atlas registry (one entry per `res/magic/mgc_*.json`):
// the Sequence stem -> frame names in atlas order. Set once by the app asset
// load (app.cpp); read by `build_magic_descs`.
static std::map<std::string, std::vector<std::string>>& magic_atlas_registry() {
    static std::map<std::string, std::vector<std::string>> s;
    return s;
}

void set_magic_atlas_frames(std::map<std::string, std::vector<std::string>> frames) {
    magic_atlas_registry() = std::move(frames);
}

const std::map<std::string, std::vector<std::string>>& magic_atlas_frames() {
    return magic_atlas_registry();
}

namespace {

// JS `Xy("x;y")` (the `<Attach OffsetVector>`): the two components as a
// shift; anything unparsable stays (0, 0).
void parse_offset_vector(const std::string& s, float& x, float& y) {
    const std::size_t sep = s.find(';');
    if (sep == std::string::npos) return;
    try {
        x = std::stof(s.substr(0, sep));
        y = std::stof(s.substr(sep + 1));
    } catch (const std::exception&) {
        x = 0.0f;
        y = 0.0f;
    }
}

}  // namespace

std::vector<MagicEffectDesc> build_magic_descs(
    const std::map<std::string, std::vector<std::string>>& atlas_frames,
    const std::map<std::string, MoveDef>& moves,
    const std::vector<GlobalTrigger>* global_triggers,
    std::map<const MoveAction*, std::size_t>* action_map) {
    std::vector<MagicEffectDesc> descs;
    std::size_t rows = 0, resolved = 0, shared_names = 0, split_names = 0,
                unresolved = 0;
    std::map<std::string, std::size_t> name_rows;  // Name -> resolved row count
    std::map<std::string, std::string> name_first_seq;  // Name -> first Sequence
    std::string split_example;  // first (Name: seqA != seqB) evidence

    const auto add_row = [&](const MoveAction& a) {
        if (a.kind != "Effect") return;
        ++rows;
        if (a.name.empty() || a.sequence.empty()) return;
        const auto fit = atlas_frames.find(a.sequence);
        if (fit == atlas_frames.end() || fit->second.empty()) {
            ++unresolved;
            return;
        }
        ++resolved;
        // JS-STRICT: ONE descriptor per authored `<Effect>` row (`Yl` is a
        // per-row instance, L728-730). The JS `cv.lwb` (L838) reads the
        // row's own `fileName`/`scale`/`NL`/`wcb`/`lYa`/`Gfb`/`Vla`, so two
        // rows sharing a `Name` but carrying different attributes must each
        // keep their own descriptor. Track how many resolved rows share a
        // name (the JS-visible collision count) instead of dropping them.
        if (name_rows[a.name]++ > 0) ++shared_names;
        const auto fs = name_first_seq.emplace(a.name, a.sequence);
        if (!fs.second && fs.first->second != a.sequence) {
            ++split_names;
            if (split_example.empty()) {
                split_example = a.name + ": " + fs.first->second + " != " +
                                a.sequence;
            }
        }
        MagicEffectDesc d;
        d.name = a.name;
        d.frames = fit->second;  // atlas order (`pi.VJa` -> `ve(...)`, L839)
        d.loop = a.effect_looped;              // `wcb`
        d.reverse = a.effect_backwards;        // `lYa`
        d.on_background = a.effect_on_background;  // `Gfb`
        d.ticks_per_frame = a.time_scale;      // `NL` (mP = NL/60 s)
        d.scale = 1.0f;
        d.scale_x = a.effect_scale_x;          // `scale.x`
        d.scale_y = a.effect_scale_y;          // `scale.y`
        d.start_rotation = a.start_rotation;   // `Vla`
        d.size = 1.0f;
        d.draw_source_size = true;             // sourceSize * scale (L839)
        d.pos_player = a.effect_pos_player;
        if (a.has_attach) {
            // `Vu` (L781-783): the RootPoint bone is the anchor and the
            // OffsetVector is the shift. The AttachPoint/`C7a` solver is a
            // bare `debugger` in the JS, so it is not reproduced.
            d.pos_object = "";
            d.pos_part = a.attach_root_point;
            parse_offset_vector(a.attach_offset, d.shift_x, d.shift_y);
        } else {
            d.pos_object = a.effect_pos_object;
            d.pos_part = a.effect_pos_part;
            d.shift_x = a.effect_shift_x;
            d.shift_y = a.effect_shift_y;
        }
        if (action_map != nullptr) {
            (*action_map)[&a] = descs.size();
        }
        descs.push_back(std::move(d));
    };

    for (const auto& kv : moves) {
        for (const MoveAction& a : kv.second.actions) add_row(a);
    }
    if (global_triggers != nullptr) {
        for (const GlobalTrigger& t : *global_triggers) {
            for (const MoveAction& a : t.actions) add_row(a);
        }
    }
    std::fprintf(stdout,
                 "[fx] magic descriptors: %zu loaded (rows=%zu resolved=%zu "
                 "unresolved=%zu shared-names=%zu split-names=%zu atlas-sets=%zu",
                 descs.size(), rows, resolved, unresolved, shared_names,
                 split_names, atlas_frames.size());
    if (!split_example.empty()) {
        std::fprintf(stdout, "; first split=%s", split_example.c_str());
    }
    std::fprintf(stdout, ")\n");
    std::fflush(stdout);
    return descs;
}

std::size_t MagicEffects::load_descriptors(
    const std::map<std::string, std::vector<std::string>>& atlas_frames,
    const std::map<std::string, MoveDef>& moves,
    const std::vector<GlobalTrigger>* global_triggers) {
    std::map<const MoveAction*, std::size_t> action_map;
    std::vector<MagicEffectDesc> descs =
        build_magic_descs(atlas_frames, moves, global_triggers, &action_map);
    const std::size_t n = descs.size();
    if (n > 0) {
        load(descs);
        action_desc_ = std::move(action_map);
    }
    return n;
}

bool MagicEffects::load(const std::vector<MagicEffectDesc>& descs) {
    if (descs.empty()) return false;
    descs_ = descs;
    // Live instances hold desc INDICES — a reload invalidates them (same as
    // JS re-entering a fight: `fB()` drains every effect first). The
    // per-action map indices are invalidated with them.
    action_desc_.clear();
    background_.clear();
    foreground_.clear();
    return true;
}

void MagicEffects::add_default_descs() {
    // Real `fight/fx` atlas frame runs (asset 1306, manifest L2490) replace
    // the previous placeholder names; every one is an `ni`-playable run.
    MagicEffectDesc flash;
    flash.name = "hit_flash";
    flash.frames = fx_frames("hit_blade", 29);  // fx atlas: hit_blade_1..29
    flash.loop = false;                         // JS `wcb` false -> iterations 1
    flash.on_background = false;                // JS `Gfb` false -> air layer
    flash.ticks_per_frame = 1.0f;               // JS `NL` default = 1 (L729)
    flash.size = 40.0f;                         // fx frame ~34..84 px

    MagicEffectDesc trail;
    trail.name = "magic_trail";
    trail.frames = fx_frames("effect_shield_hex_hit", 16);
    trail.loop = true;                          // JS `wcb` true -> iterations -1
    trail.on_background = false;
    trail.ticks_per_frame = 1.0f;
    trail.size = 18.0f;
    // NO tint and NO drift: the JS descriptor (`Yl` L729-730) has no colour
    // and `cv.lwb`/`bv.update` never move an effect (see `alpha_for`). The
    // earlier `color=0x66CCFF` / `vy=-0.4` were port-only inventions.

    descs_.push_back(flash);
    descs_.push_back(trail);
}

const MagicEffectDesc* MagicEffects::find(const std::string& name) const {
    for (const MagicEffectDesc& d : descs_) {
        if (d.name == name) return &d;
    }
    return nullptr;
}

bool MagicEffects::spawn(const std::string& name, float x, float y, int facing,
                         int owner, bool follow, float anchor_dx,
                         float anchor_dy, int model_slot, int anchor_slot) {
    const MagicEffectDesc* d = find(name);
    if (d == nullptr) return false;
    const std::size_t idx = static_cast<std::size_t>(d - descs_.data());
    return spawn_index(idx, x, y, facing, owner, follow, anchor_dx, anchor_dy,
                       model_slot, anchor_slot);
}

bool MagicEffects::spawn_action(const MoveAction* act, float x, float y,
                                int facing, int owner, bool follow,
                                float anchor_dx, float anchor_dy,
                                int model_slot, int anchor_slot) {
    if (act == nullptr) return false;
    const auto it = action_desc_.find(act);
    if (it == action_desc_.end()) {
        // Not part of the loaded build (e.g. the `--fx-probe` default set) —
        // fall back to the name lookup so legacy callers keep working.
        return spawn(act->name, x, y, facing, owner, follow, anchor_dx,
                     anchor_dy, model_slot, anchor_slot);
    }
    return spawn_index(it->second, x, y, facing, owner, follow, anchor_dx,
                       anchor_dy, model_slot, anchor_slot);
}

bool MagicEffects::spawn_index(std::size_t idx, float x, float y, int facing,
                               int owner, bool follow, float anchor_dx,
                               float anchor_dy, int model_slot,
                               int anchor_slot) {
    if (idx >= descs_.size()) return false;
    const MagicEffectDesc* d = &descs_[idx];
    MagicInstance in;
    in.desc = idx;
    in.x = x;
    in.y = y;
    in.vx = d->vx;
    in.vy = d->vy;
    in.facing = facing >= 0 ? 1 : -1;
    const int n = static_cast<int>(d->frames.size());
    // JS `cv.lwb` (L839): `a.lYa ? f.wrb() : f.RLa()` — backward starts at the
    // last frame (`Qu`), forward at the first (`mv` = 0).
    in.frame = (d->reverse && n > 0) ? n - 1 : 0;
    // JS `RLa`/`wrb` (L586-587 @586350): the reset sets the cursor to `mv`
    // (forward) / `Qu` (reverse) and calls `MT(...)`, so the SAME frame is the
    // initial displayed texture (as `ni.yXa` created the sprite on frames[0]).
    in.show = in.frame;
    in.frame_step = d->reverse ? -1 : 1;
    in.iterations_left = d->loop ? -1 : 1;  // JS `wcb ? -1 : 1`
    in.playing = true;
    in.accum = 0.0f;
    in.age = 0.0f;
    in.owner = owner;    // JS `bv.model` (the fight side for a fighter)
    in.model_slot = model_slot;  // the emitting <CreatePlayer> child slot
    in.anchor_slot = anchor_slot >= 0
                         ? anchor_slot
                         : (model_slot >= 0 ? 2 + model_slot : owner);
    in.follow = follow;  // JS `bv.effect.P1`
    // JS `cv.lwb` (L838): the spawn position IS `a.position.nt(model.Fc)`
    // (the named Part anchor + shift), so `(x,y)` already carries it; keep
    // the offset from the owner CoM for the follow update.
    in.anchor_dx = anchor_dx;
    in.anchor_dy = anchor_dy;
    // JS `tl.Nt(a)` (L842): `a.Gfb ? this.Gq.Nt(a) : this.Hq.Nt(a)` — the
    // `Yl` (Effect trigger action, L728: `Uh(a){a.gwb(this)}` -> fighter `Nt`
    // bus -> `tl.ZP` listener) routes by the descriptor's `OnBackground`
    // (`Gfb`, L729). OPEN: this snapshot ships no `magic/*.json` descriptor
    // registry, so an unknown `Name` is a no-op (the `Yl` caller itself is in
    // the moves.xml <Triggers>, which the native sim does not load).
    if (d->on_background) {
        background_.push_back(in);
    } else {
        foreground_.push_back(in);
    }
    return true;
}

std::vector<MagicInstance> MagicEffects::live() const {
    std::vector<MagicInstance> all;
    all.reserve(background_.size() + foreground_.size());
    all.insert(all.end(), background_.begin(), background_.end());
    all.insert(all.end(), foreground_.begin(), foreground_.end());
    return all;
}

const std::string& MagicEffects::name_for(const MagicInstance& in) const {
    static const std::string kEmpty;
    if (in.desc < 0 || static_cast<std::size_t>(in.desc) >= descs_.size()) {
        return kEmpty;
    }
    return descs_[static_cast<std::size_t>(in.desc)].name;
}

void MagicEffects::stop(const std::string& name, int owner) {
    // JS `tl.Ot` (L843) calls `Gq.Ot(a)` then `Hq.Ot(a)`; each `cv.Dwb` ->
    // `LNa` (L838) removes the FIRST entry matching `(model, NAME)` and
    // `break`s. The match key is the descriptor NAME, not the desc index —
    // with one descriptor per authored row, rows sharing a `Name` must all
    // be findable by it. `owner < 0` keeps the legacy remove-all-by-name.
    const auto purge = [this, &name, owner](std::vector<MagicInstance>& v) {
        if (owner < 0) {
            v.erase(std::remove_if(v.begin(), v.end(),
                                   [this, &name](const MagicInstance& in) {
                                       return name.empty() ||
                                              descs_[in.desc].name == name;
                                   }),
                    v.end());
            return;
        }
        for (std::size_t i = 0; i < v.size(); ++i) {
            // JS `cv.LNa` (L838): `b==f.model && (a==f.effect.name || a=="")`
            // — an empty `<Name>` (`StopEffect Player=...` with no Name, e.g.
            // the shipped GATEKEEPER_SHILED) stops the FIRST effect on the
            // model, whatever its name.
            if ((name.empty() || descs_[v[i].desc].name == name) &&
                v[i].owner == owner) {
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
                return;  // JS `break` — first match only
            }
        }
    };
    purge(background_);
    purge(foreground_);
}

void MagicEffects::stop_follow(const std::string& name, int owner) {
    // JS `cv.Hwb` -> `Gwb` (L838): latch `Yla` on the first `(model, NAME)`
    // match, `break`ing. `tl.Pt` (L843) runs it for both `Gq` and `Hq`.
    const auto latch = [this, &name, owner](std::vector<MagicInstance>& v) {
        for (MagicInstance& in : v) {
            if ((name.empty() || descs_[in.desc].name == name) &&
                in.owner == owner) {
                in.detached = true;  // JS `e.Yla = !0`
                return;
            }
        }
    };
    latch(background_);
    latch(foreground_);
}

void MagicEffects::stop_all() {
    background_.clear();
    foreground_.clear();
}

void MagicEffects::purge_model_slot(int slot) {
    // JS `wd.iKa` (owner death) -> `cv.WL`'s `P1 && model == null` branch: every
    // effect the dead model emitted is dropped. Without this a `Looped=1
    // Follow=1` weapon trail (`RifleShotMiddle`, `TonfaShot*Middle`,
    // `BlasterBullet`) outlived its `<CreatePlayer>` child forever and hung on
    // screen until the round reset — the player's "эффект висит и не пропадает".
    const auto drop = [slot](std::vector<MagicInstance>& live) {
        std::size_t w = 0;
        for (std::size_t i = 0; i < live.size(); ++i) {
            if (live[i].model_slot == slot) continue;
            live[w++] = live[i];
        }
        live.resize(w);
    };
    drop(background_);
    drop(foreground_);
}

void MagicEffects::update(float timescale, const EffectAnchor* owners,
                          int owner_count) {
    const float ts = timescale > 0.0f ? timescale : 1.0f;
    // JS `cv.WL` (L839): `animate.ia(L.K.sk.Bm * a)` with `a = 1/v.on()`.
    const float dt = (1.0f / 60.0f) / ts;
    // The same stepping runs for both containers (JS `Gq.WL()` + `Hq.WL()`,
    // `tl.WL` L837 calls each `Xm.WL`).
    const auto step = [this, ts, dt, owners, owner_count](
                          std::vector<MagicInstance>& live) {
        std::size_t w = 0;
        for (std::size_t i = 0; i < live.size(); ++i) {
            MagicInstance& in = live[i];
            const MagicEffectDesc& d = descs_[in.desc];
            // JS `cv.WL` (@426779): the per-effect removal test runs at the
            // TOP of the tick — `!d.animate.LJ ? this.LNa(...) : (...
            // animate.ia(...))`. `ni.JXa` clears `LJ` ON the wrap tick and the
            // frame `MT`'d on that same `JXa` is still drawn, so the instance
            // must survive one more tick before `LNa` removes it.
            if (!in.playing) continue;  // JS `LNa` — removed NEXT tick
            // JS `bv.update` (L834, reached from `cv.WL` L839 only while
            // `effect.P1 && !Yla`): reposition a live follow/attach effect
            // onto its model before the frame advance. StopFollowEffect
            // latches `Yla` (`detached`) and suppresses this.
            if (in.follow && !in.detached && owners != nullptr &&
                in.anchor_slot >= 0 && in.anchor_slot < owner_count) {
                // `a=this.effect.position.nt(b)` with `b=model.Fc` and writes
                // `b.translate.x=a.x; b.translate.y=a.y` — the named Part's
                // LIVE posed world position + facing-scaled ShiftX/Y (`ee.nt`,
                // L784-786), recomputed EVERY tick. Re-resolve the part on the
                // owner's current pose instead of holding the spawn offset
                // (which is only the fallback when no part resolves).
                // [FIX effect anchor] A child-emitted effect re-anchors to ITS
                // OWN child model (JS `bv.model = ih`), not to the fight side:
                // the anchors are [player, enemy, child0..N] and the slot is
                // 2 + `model_slot`. `Position Player="Parent"`/`"Enemy"` sets
                // `anchor_slot` to that parent/opponent model instead.
                const MagicEffectDesc& fd = descs_[in.desc];
                const EffectAnchor& an = owners[in.anchor_slot];
                // JS `bv.update` L26558: the sprite facing (`scale.x`) and the
                // `ee.nt` ShiftX sign are the EMITTER's live clip mirror
                // (`this.model.hd()` = the owning fighter side or child slot),
                // never the anchor target's (an Enemy-anchored player effect
                // still mirrors with the player).
                const int emis_i =
                    in.model_slot >= 0 ? 2 + in.model_slot : in.owner;
                const int emis_facing =
                    (owners != nullptr && emis_i >= 0 && emis_i < owner_count)
                        ? owners[emis_i].facing
                        : in.facing;
                const int fsign = emis_facing >= 0 ? 1 : -1;
                float px = 0.0f, py = 0.0f;
                bool resolved = false;
                if (!fd.pos_part.empty() && an.part_world != nullptr) {
                    resolved = an.part_world(an.ctx, fd.pos_part.c_str(), px, py);
                }
                if (resolved) {
                    // `ee.nt` L786: `c.x += this.ix*a.Wl; c.y -= this.jx`.
                    in.x = px + fd.shift_x * static_cast<float>(fsign);
                    in.y = py - fd.shift_y;
                } else {
                    in.x = an.x + in.anchor_dx;
                    in.y = an.y + in.anchor_dy;
                }
                in.facing = fsign;
                // [probe, authorised] `SF2_TRACE_FX_FOLLOW=1`: a follow effect's
                // live anchor vs its model slot - proves it rides the emitting
                // `<CreatePlayer>` child's own part instead of the container
                // origin (the pre-fix `(0,0)+shift` spawns).
                if (std::getenv("SF2_TRACE_FX_FOLLOW") != nullptr) {
                    std::fprintf(stdout,
                                 "[fxf] %s slot=%d anchor_i=%d part=%s resolved=%d "
                                 "fx=(%.1f,%.1f) model=(%.1f,%.1f)\n",
                                 fd.name.c_str(), in.model_slot, in.anchor_slot,
                                 fd.pos_part.empty() ? "<none>" : fd.pos_part.c_str(),
                                 resolved ? 1 : 0, static_cast<double>(in.x),
                                 static_cast<double>(in.y), static_cast<double>(an.x),
                                 static_cast<double>(an.y));
                    std::fflush(stdout);
                }
            }
            in.age += 1.0f;
            // JS `bv.update` (L834) NEVER drifts an effect: a non-follow
            // (`P1` false) instance is only created once (`cv.lwb`) and stays
            // at its spawn anchor; a follow one is re-anchored every tick
            // from `effect.position.nt(model.Fc)`. There is no `vx`/`vy`
            // integration anywhere, so none is done here.
            if (d.frames.empty()) {
                // No `ni` frames: `animate.ia` is a no-op and `LJ` stays true,
                // so the instance lives until an explicit `stop` (JS `LNa`
                // only removes on `!LJ` / a null follow model).
            } else {
                const int n = static_cast<int>(d.frames.size());
                const float tpf = d.ticks_per_frame > 0.0f ? d.ticks_per_frame : 1.0f;
                const float mp = tpf / 60.0f;  // JS `ni.mP = NL/60` (s/frame)
                // JS `ni.ia`: for(Qe += a; Qe >= mP;) { JXa(); Qe -= mP }.
                in.accum += dt;
                while (in.playing && in.accum >= mp) {
                    in.accum -= mp;
                    // JS `ni.JXa` (@585454+401): `this.MT(this.hc)` FIRST
                    // (display the cursor), THEN `this.hc += this.K9`. So the
                    // displayed texture is the PRE-step cursor.
                    in.show = in.frame;
                    in.frame += in.frame_step;
                    if (in.frame >= n || in.frame < 0) {
                        in.frame = 0;  // JS `JXa`: `this.hc = this.mv`
                        if (in.iterations_left > 0) {
                            --in.iterations_left;
                            if (in.iterations_left <= 0) in.playing = false;
                        }
                    }
                }
            }
            live[w++] = in;
        }
        live.resize(w);
    };
    step(background_);  // JS `Gq`
    step(foreground_);  // JS `Hq`
}

float MagicEffects::life_for(const MagicInstance& in) const {
    const MagicEffectDesc& d = descs_[in.desc];
    if (d.loop || d.frames.empty()) return -1.0f;
    const float tpf = d.ticks_per_frame > 0.0f ? d.ticks_per_frame : 1.0f;
    return static_cast<float>(d.frames.size()) * tpf;
}

float MagicEffects::size_for(const MagicInstance& in) const {
    const MagicEffectDesc& d = descs_[in.desc];
    return d.size * d.scale;
}

std::uint32_t MagicEffects::color_for(const MagicInstance& in) const {
    return descs_[in.desc].color;
}

float MagicEffects::scale_x_for(const MagicInstance& in) const {
    // JS `cv.lwb` (L838): `e.scale.x = c.Wl * a.scale.x` — the facing sign is
    // applied by the caller (kept unsigned here so `size_for` stays valid).
    return descs_[in.desc].scale_x;
}

float MagicEffects::scale_y_for(const MagicInstance& in) const {
    return descs_[in.desc].scale_y;  // JS `e.scale.y = a.scale.y`
}

float MagicEffects::rotation_for(const MagicInstance& in) const {
    // JS `bv.rotate()` (@424997): `b = this.effect.Vla * this.model.hd()` —
    // the start rotation is scaled by the owner's FACING sign, then written
    // into the container matrix. The caller passes this straight to the
    // sprite's `rotation` (degrees), so the sign belongs here.
    const float vla = descs_[in.desc].start_rotation;  // JS `Vla` (`a.rotate()`)
    return in.facing < 0 ? -vla : vla;
}

bool MagicEffects::source_size_for(const MagicInstance& in) const {
    return descs_[in.desc].draw_source_size;
}

bool MagicEffects::background_for(const MagicInstance& in) const {
    // JS `tl.Nt` (L842): `a.Gfb ? Gq : Hq`.
    return descs_[in.desc].on_background;
}

float MagicEffects::alpha_for(const MagicInstance& in) const {
    // JS has NO effect fade. The magic sprite is a plain `dd` container whose
    // node alpha is never written: `cv.lwb` (@426779) sets only the container
    // transform (`translate`/`scale`/`rotate`) and `cv.WL` removes a finished
    // one-shot by `!animate.LJ` — it never ramps alpha. (`uub`, cited by an
    // earlier note, is `uub(a){this.L_().NL=a}` @830536: it sets the run
    // TIME-SCALE, not a fade.) The sprite therefore holds alpha 1 for its
    // whole life; only the Transparency modifier (`EO`) writes `wa()`, and
    // that is a location-layer feature, not this container.
    (void)in;
    return 1.0f;
}

std::string MagicEffects::frame_for(const MagicInstance& in) const {
    const MagicEffectDesc& d = descs_[in.desc];
    if (d.frames.empty()) return "";
    // `show` is the last `ni.MT` texture (`JXa` sets it from the pre-step
    // cursor); `frame` is the cursor `hc`. See magic_effects.hpp.
    int f = in.show;
    if (f < 0) f = 0;
    if (f >= static_cast<int>(d.frames.size())) {
        f = static_cast<int>(d.frames.size()) - 1;
    }
    return d.frames[static_cast<std::size_t>(f)];
}

}  // namespace sf2::scene
