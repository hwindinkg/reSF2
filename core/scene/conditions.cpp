// Condition evaluator — exact JS semantics (sf2.502f0946.js classes Ha..ym).
//
// JS study per type (class id, method):
//   - Keys        `vm`  g="131": matches buffered keys; Tap/Hold/Release.
//   - Distance    `qm`  g="12C": Axis X/Y/3D distance between From/To refs.
//   - Weapon      `Hm`  g="13D": my items have Type+SubType+Name.
//   - Player      `Hm`  (Player is `sa.oe[6]` -> same class Hm as Weapon).
//   - Health      `rm`  g="12D": ratio current/max in [Min,Max].
//   - Operator    `wm`  g="132": And (all) / Or (any), `Not` flips.
//   - CurrentInterval `tm` g="12F": active interval by Name and/or Type.
//   - CurrentAnimation `lg` g="12A": animation name in the fighter's lists;
//       `$Move` = the candidate move, `$NoAnimation$` = no anim playing,
//       `Physics` attr matches the physics-flag.
//   - PhysicsFrameNumber `Cm` g="138": frame in [Min,Max] (unset=-1).
//   - RoundResult `Fm` g="13B": Victory/Defeat + Timeout/Ringout.
//   - Item       `um`  g="130": my items have Type+SubType+Name.
//   - Bullets    `lp`  g="2C1": bullet count in [Min,Max] for MagicBullet/
//       RaidChargeBullet.
//   - Perk       `Bm`  g="137": perk by Name in my/enemy perk lists.
//   - MagicCharge `sp` g="2C2": magic charge in [Min,Max].
//   - ModExists  `tp`  g="2C3": mod name in the fighter's mod set (or a
//       Namespace-prefixed check).
//   - Pain       `vp`  g="2BE": pain value in [Min,Max].
//   - Round      `yp`  g="2C0": round number equals `Number`.
//   - InTheArea  `qp`  g="2C4": fighter is in the arena (b.rR).
//   - Random     `xp`  g="2B6": (Chance/100) < random().
//   - PerkStart  `wp`  g="2C5": always true.
//   - Name       `Am`  g="136": fighter's model name == Value.
//   - Screen     `Gm`  g="13C": screen enum == Name.
//   - ModelMirrored `zm` g="135": fighter is mirrored.
//   - BattleType `lm`  g="126": battle type == Value.
//   - BossAbilityState `nm` g="128": `Value` parsed but unread -> always false
//     (unless `Not`; see eval_boss_ability_state).
//   - Hit        `sm`  g="12E": last-hit type/animation match.
//   - ModelExists `ym` g="134": model by name exists on the field.
//   - Combo      `mp`  g="2B9": combo counter in [Min,Max].
//   - Style      `Ap`  g="2B8": style enum (Turtle..Crazy) in [Min,Max].
//   - Direction  `pm`  g="12B": facing sign matches From/To direction.
//   - Birth      `mm`  g="127": fighter's aK (birth name) == Name.
//
// Not every type appears in moves.xml (verified: the file uses Keys,
// CurrentAnimation, CurrentInterval, RoundStage, ModExists, Distance,
// Operator, Item, Player, Health, Bullets, BattleType, RoundResult,
// PhysicsFrameNumber, Birth, Direction, Hit, Combo, Style, Perk,
// BossAbilityState, InTheArea, Pain, Random, Round, MagicCharge — the
// remaining JS types are implemented for completeness).

#include "scene/conditions.hpp"

#include "scene/ai.hpp"  // DaPrng (the shared `Da.pg` stream; see eval_random)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace sf2::scene {

// ---------------------------------------------------------------------------
// FightContext helpers
// ---------------------------------------------------------------------------

bool FightContext::interval_active(const std::string& name, int type,
                                   int player) const {
    // JS `tm.he`: a CurrentInterval condition matches an active interval if
    //   (this.uc==0 || this.uc==d.type) && (this.Ba=="" || d.name==this.Ba)
    // where this.uc = the condition's Type (fe.G0) and this.Ba = its Name.
    // `Player` (Nd.ol L705): Me=1 (default) reads `Ae.xb` (this fighter);
    // Enemy=2 reads the opponent's list (the `Throw` Throwable gate).
    const std::vector<interval_state>& list =
        (player == 2) ? intervals_enemy : intervals;
    for (const interval_state& iv : list) {
        if (!iv.active) continue;
        const bool type_ok = type == 0 || iv.type == type;
        const bool name_ok = name.empty() || iv.name == name;
        if (type_ok && name_ok) return true;
    }
    return false;
}

bool FightContext::key_pressed(key_type k, press_type p) const {
    for (const key_input& ki : keys) {
        if (ki.key == k && ki.press == p) return true;
    }
    return false;
}

bool FightContext::has_mod(const std::string& name) const {
    return mods.find(name) != mods.end();
}

bool FightContext::has_item(const std::string& type, const std::string& subtype,
                            const std::string& name, bool enemy) const {
    const std::vector<item_info>& list = enemy ? items_enemy : items;
    for (const item_info& it : list) {
        if (!type.empty() && it.type != type) continue;
        if (!subtype.empty() && it.subtype != subtype) continue;
        if (!name.empty() && it.name != name) continue;
        return true;
    }
    return false;
}

bool FightContext::has_perk(const std::string& action_name,
                            const std::string& perk_name, bool enemy) const {
    const std::vector<perk_info>& list = enemy ? perks_enemy : perks_me;
    for (const perk_info& p : list) {
        if (!action_name.empty() && p.action_name != action_name) continue;
        if (!perk_name.empty() && p.perk_name != perk_name) continue;
        return true;
    }
    return false;
}

bool FightContext::has_animation(const std::string& anim, int slot) const {
    const std::vector<std::string>* list = nullptr;
    switch (slot) {
        case 1: list = &anims_me; break;
        case 2: list = &anims_enemy; break;
        case 3: list = &anims_other; break;
        case 4: list = &anims_fourth; break;
        case 6: list = &anims_sixth; break;
        default: list = &anims_me; break;
    }
    for (const std::string& a : *list) {
        if (a == anim) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Per-type evaluation (JS `he` on each class)
// ---------------------------------------------------------------------------

namespace {

// `lg` CurrentAnimation: player slot selection (lg.vQ).
// slot 1=Me, 2=Enemy, 3=Parent...  JS maps player 1->XH, 2->z_, 3->G3,
// 4->oZ, 6->A_ (vQ switch).
const std::vector<std::string>& anim_list_for(const FightContext& ctx, int player) {
    switch (player) {
        case 2: return ctx.anims_enemy;
        case 3: return ctx.anims_other;
        case 4: return ctx.anims_fourth;
        case 6: return ctx.anims_sixth;
        default: return ctx.anims_me;
    }
}

// JS `lg.he`:
//   name == "$Move"     -> the candidate move's animation is in xK
//                          (lg.xEa(c[0], a.xK))
//   name == "$NoAnimation$" -> no animation playing (c.length==0)
//   name == ""          -> match the physics flag (d7a: Oga/BEa/CEa per player)
//   otherwise           -> the animation name is in the player's animation list
bool eval_current_animation(const Cond& c, const FightContext& ctx) {
    const std::string& name = c.name;
    bool result = false;
    if (name.empty()) {
        // JS `lg.he` else-branch: `b = this.d7a(a); b = b == this.PG` —
        // compare the condition's `Physics` against the player-selected
        // physics flag (`d7a`: case 1 -> a.Oga, case 2 -> a.BEa, case 3 ->
        // a.CEA, default -> a.Oga). Not exercised by shipped moves.xml
        // (no `<CurrentAnimation>` lacks a Name), but JS-exact.
        bool flag = ctx.physics_me;
        if (c.player == 2) flag = ctx.physics_enemy;
        else if (c.player == 3) flag = ctx.physics_other;
        result = (flag == c.physics);
    } else if (name == "$Move") {
        // JS `lg.he` (L378489): `"$Move"==this.Ba ? 0<c.length && (b=lg.xEa(
        // c[0], a.xK))` where `c = tb.vQ(a.rb, this.Ob)` is the CURRENT
        // animation name list (`ctx.anims_me` for the default Me slot) and
        // `a.xK = Ek[d].xK = f.xl` is the CANDIDATE move's `anim_names`
        // (`ctx.candidate_moves`). The old port test returned true whenever
        // the candidate carried ANY animation name — ALWAYS true — so the
        // stance-idle Or-condition `{StanceLeft, StanceRight, Win, $Move}`
        // (moves.xml L166920/L167871/L173987 ...) admitted `FistsStartStanceIdle-*`
        // / `BatonsStartStanceIdle` after EVERY clip: after the dynamic
        // `StanceIdle` (the reported "goes to the default idle"), after a held
        // `StepForward` (the priority-10 one-shot beat the step — the reported
        // "idle interrupts the walk"), and after any attack. JS-exact, `$Move`
        // is `anims_me[0] ∈ candidate.anim_names`, i.e. the current clip's
        // move IS the candidate (a self-loop guard). The same wrong value also
        // poisoned the ubiquitous `<CurrentAnimation Name="$Move" Not="1"/>`
        // guards.
        const std::vector<std::string>& cur = anim_list_for(ctx, c.player);
        if (!cur.empty() && !cur[0].empty()) {
            for (const std::string& m : ctx.candidate_moves) {
                if (m == cur[0]) { result = true; break; }
            }
        }
    } else if (name == "$NoAnimation$") {
        result = anim_list_for(ctx, c.player).empty();
    } else {
        result = false;
        for (const std::string& a : anim_list_for(ctx, c.player)) {
            if (a == name) { result = true; break; }
        }
    }
    return result;
}

// JS `vm.he`: Keys condition.
//   `he(a){a=a.gm?(a.keys.S1||a.Wl>0?this.xn:this.TDa).$ga(a.keys):!0;
//      return this.cb?!a:a}`
//   - `Ae.gm` is the fighter's "input-gated" flag. During MOVE TESTING the
//     game clears it (`wd.y0`/`V1`: `f.gm=!1`), so `he` returns `true`
//     trivially — the actual key gating happens via the `KeyPressed` EVENT
//     of the candidate move, not the Keys condition. The Keys condition is
//     only evaluated in the "strike" continuation path (`Ykb` sets
//     `a.S1=!0` on the input buffer, `Okb`), where `gm` stays true.
//   - When `gm` is true: if `keys.S1` (super/move-executing) or `Wl>0`
//     (scaled), match against the condition's parsed Tap/Hold/Release lists
//     (`xn`); otherwise use the reversed direction-priority order (`TDa`).
//   The native context mirrors this: `keys_gm` = `Ae.gm`, and `keys` holds
//   the buffered Tap/Hold/Release inputs.
bool eval_keys(const Cond& c, const FightContext& ctx) {
    // When the fighter is not input-gated (move testing), JS returns true.
    if (!ctx.keys_gm) return true;

    // Parse the "<Type>:<PressType>,..." list stored in c.keys.
    // The JS `vm.parse` reads each <Key Type PressType/> child and builds
    // three lists (Fh=hold, sh=tap, released).
    if (c.keys.empty()) return true;  // no keys -> always true
    std::vector<std::string> wanted;
    std::string cur;
    for (const char ch : c.keys) {
        if (ch == ',') { wanted.push_back(cur); cur.clear(); }
        else cur += ch;
    }
    if (!cur.empty()) wanted.push_back(cur);

    // key type name -> key_type enum (JS sa.$h).
    auto key_id = [](const std::string& s) -> int {
        if (s == "Punch") return static_cast<int>(key_type::punch);
        if (s == "Kick") return static_cast<int>(key_type::kick);
        if (s == "Ranged") return static_cast<int>(key_type::ranged);
        if (s == "Magic") return static_cast<int>(key_type::magic);
        if (s == "RaidCharge") return static_cast<int>(key_type::raid_charge);
        if (s == "Super") return static_cast<int>(key_type::super);
        if (s == "Up") return static_cast<int>(key_type::up);
        if (s == "Up-Forward") return static_cast<int>(key_type::up_forward);
        if (s == "Forward") return static_cast<int>(key_type::forward);
        if (s == "Down-Forward") return static_cast<int>(key_type::down_forward);
        if (s == "Down") return static_cast<int>(key_type::down);
        if (s == "Down-Back") return static_cast<int>(key_type::down_back);
        if (s == "Back") return static_cast<int>(key_type::back);
        if (s == "Up-Back") return static_cast<int>(key_type::up_back);
        return 0;
    };
    auto press_id = [](const std::string& s) -> press_type {
        if (s == "Tap") return press_type::tap;
        if (s == "Hold") return press_type::hold;
        if (s == "Release") return press_type::release;
        return press_type::tap;
    };

    // JS `vm.he` (L749): `a.gm ? (a.keys.S1||a.Wl>0 ? this.xn : this.TDa)
    //                     .$ga(a.keys) : true`.
    // `xn` = the parsed required list; `TDa = xn.Ib(); TDa.reverse(-1)` mirrors
    // it (`zd.Fha` L688/689 flips 2<->8, 3<->7, 4<->6).
    //
    // RESOLVED (this was a blanket `normal = true` with a FALSE justification
    // that "the buffer is already facing-mapped") — evidence, JS-strict:
    //
    //  * The JS mirror is REAL, not a no-op. `Kl.Sgb` (L798) is called from
    //    `wd.yJa` (L501) with the control id, `getKey(a)` matches `d.code==a`
    //    and pushes `d.index`, and `Ff` is built as `b.code=b.index=a++ +1`
    //    (L798) — so the buffer holds the RAW `sa.$h` control id. The mirror
    //    `LBa` (L399: 1<->5, 2<->6, 3<->7, 4<->8) sits in `N0a`/`O0a` (L426)
    //    BEFORE `yJa`, and it is the identity unless `Iga` is set — `Iga` is
    //    false by default (L380), cleared at every round start (L409) and set
    //    ONLY by the `ERuleInvertJoystick` field rule (`F1` L897). So in a
    //    normal fight the buffer is un-mirrored, and the JS reverses the
    //    REQUIREMENT (`TDa`), not the buffer.
    //  * The port is in the same convention on both sides, so the un-reversed
    //    `xn` is what matches: the buffer holds raw `sa.$h` ids
    //    (`FightScreen::key_type_for_glfw(65)==7`, `(68)==3` reproduces
    //    `Af.oUa` L2472 `v[7]=65`/`v[3]=68`; `inject_game_key` feeds `sa.$h`
    //    ids straight into `Fighter::input`; `FightController::player_input`
    //    applies only the `LBa` map, identical to the JS) and the parsed
    //    requirement holds the SAME ids (`key_id("Forward")==3` == the buffered
    //    `forward`). `$ga` therefore compares like with like.
    //  * JS-exact mirroring (`zd.reverse` L688 / `vm.he` L749): the requirement
    //    list is the normal `xn` when the fighter's move-executing flag `S1`
    //    is set OR its `Wl` (`ctx.direction`) is forward (>0); otherwise the
    //    direction-reversed `TDa` (`zd.Fha`, 2<->8 / 3<->7 / 4<->6). The BUFFER
    //    is NOT mirrored (`zl.Lea` L798 ignores the sign arg), so only the
    //    requirement reverses. `ctx.direction` is `Ae.Wl` filled by
    //    `fill_ctx_geometry` (fight.cpp:3615 -> 2916) and is +1 while the
    //    player faces an opponent on the right, so the un-mirrored tape is
    //    unchanged; a mirrored player reverses the directional requirement.
    const bool normal = ctx.keys_s1 || ctx.direction > 0.0f;
    auto fha = [](int k) -> int {
        switch (k) {
            case 2: return 8;
            case 8: return 2;
            case 3: return 7;
            case 7: return 3;
            case 4: return 6;
            case 6: return 4;
            default: return k;
        }
    };
    // JS `$ga` (L688): multiset containment —
    //   `eca(sh, req.sh) && eca(Fh, req.Fh) ? eca(released, req.released) : false`
    // where `eca(x,y)` (`Eab`) requires every element of `x` to match a
    // DISTINCT element of `y`. Equivalently: for every (key, press) pair the
    // buffered count must be >= the required count. An unknown key type maps
    // to code 0 (JS `sa.HQ` returns 0 for unregistered names) and the
    // buffered codes are 1..14, so it can never match.
    std::vector<std::pair<int, press_type>> required;
    required.reserve(wanted.size());
    for (const std::string& w : wanted) {
        const std::size_t colon = w.find(':');
        const std::string type_s = colon == std::string::npos ? w : w.substr(0, colon);
        const std::string press_s = colon == std::string::npos ? "Tap" : w.substr(colon + 1);
        int k = key_id(type_s);
        if (k == 0) return false;
        if (!normal) k = fha(k);
        required.emplace_back(k, press_id(press_s));
    }
    for (const std::pair<int, press_type>& rp : required) {
        int need = 0;
        for (const std::pair<int, press_type>& rp2 : required) {
            if (rp2 == rp) ++need;
        }
        int have = 0;
        for (const key_input& ki : ctx.keys) {
            if (static_cast<int>(ki.key) == rp.first && ki.press == rp.second) ++have;
        }
        if (have < need) return false;
    }
    return true;
}

// JS `qm.he` (L744-745): Distance.
//   Axis X: `b = this.GK.OQ(a) - this.FK.OQ(a); b *= a.Wl;` (L744) — the
//     signed X delta `To - From` scaled by the move's `<SetDirection>` sign.
//   Axis Y: `b = this.GK.bfa(a) - this.FK.bfa(a)` (negated Y).
//   Axis 2: `b = sqrt((fx-tx)^2 + (fy-ty)^2)`.
//   then `Min <= b <= Max`.
//
// `From`/`To` are `ee` refs; `ee.OQ(a)` = `ee.nt(a).x` (L786) resolves them:
//   - `Object="Nodes"|"Pivot"` -> the owner's posed node X. The native context
//     carries the two fighter roots (the same root-X stand-in used everywhere
//     else in the evaluator; `dist_x` = `Enemy - Me`).
//   - `Object="Wall"` -> `ee.nt` case 3 -> `ee.q9a` (L788):
//       `q9a(a,b){let c=0; switch(this.pe){case 0:case 1:c=a.Wl; break;
//          case 2:c=a.Mla; break; case 3:c=a.Nla}
//          return c>0==this.qga ? b.yu : b.zu}`
//     `this.qga = (Part=="Back")` (L785); `b.yu`/`b.zu` are the scene's two
//     wall X bounds (`FightController::set_bounds` -> `wall_min_`/`wall_max_`,
//     the JS `yu`/`zu`). The wall moves (`WallJump_100`, `WallJump_200`,
//     `WallDashForward_50`, `WallJump_50_PVP`) gate on the distance from the
//     wall BEHIND the fighter to its own heel; without this branch the port
//     fed the Me->Enemy gap into those gates.
float wall_ref_x(const FightContext& ctx, int player, const std::string& part) {
    // `c` = that player's facing (`a.Wl` for Me, `a.Mla` for Enemy).
    const float facing = (player == 2) ? ctx.enemy_direction : ctx.direction;
    const bool back = (part == "Back");  // `this.qga`
    return ((facing > 0.0f) == back) ? ctx.wall_min : ctx.wall_max;
}

// `ee.nt(a)` (L786) — ONE end of a Distance ref. `Object="Pivot"` (case 2)
// reads `ee.j8a` (L33329): `this.CBa(ctx).Yd` = the CANDIDATE move's
// `<Align><Pivot Part>` node (`jc.vF`/`ee.iB` L29378/L33309), falling back to
// `ctx.cJa` = the CURRENT move's `da.Fe()` (`Te.Mqb` L23543) when the
// candidate has no align node. `Wall` (case 3) keeps its own `ee.q9a` path.
// Returns false when nothing resolved (the caller's root fallback applies).
bool ref_xy(const Cond& c, bool to_end, const FightContext& ctx, float& x,
            float& y) {
    const std::string& obj = to_end ? c.to_obj : c.from_obj;
    const std::string& part = to_end ? c.to_part : c.from_part;
    const int player = to_end ? (c.to_player_set ? c.to_player : 1)
                              : (c.from_player_set ? c.from_player : 1);
    const bool prev = to_end ? c.to_prev : c.from_prev;
    if (obj.empty()) { x = 0.0f; y = 0.0f; return true; }
    if (obj == "Wall") {
        x = wall_ref_x(ctx, player, part);
        y = 0.0f;
        return true;
    }
    if (obj == "Pivot" && ctx.candidate_pivot_pos &&
        ctx.candidate_pivot_pos(player, prev, x, y)) {
        return true;
    }
    if (ctx.ref_pos) return ctx.ref_pos(obj, part, player, prev, x, y);
    return false;
}

// `ee.nt(a).x` for one end of a Distance ref (`to_end` selects To vs From).
float ref_x(const Cond& c, bool to_end, const FightContext& ctx) {
    float x = 0.0f, y = 0.0f;
    if (ref_xy(c, to_end, ctx, x, y)) return x;
    // Unknown/MapCenter -> the owning fighter's root X.
    const int player = to_end ? c.to_player : c.from_player;
    return player == 2 ? ctx.enemy_x : ctx.me_x;
}

bool eval_distance(const Cond& c, const FightContext& ctx) {
    float b = 0.0f;
    // JS `ee.nt` (L786) resolves each end; `qm.he` (L744) then computes the
    // per-axis delta. The port previously collapsed every non-`Wall` ref to
    // the Me->Enemy root gap (`dist_x`) and left `dist_y` at 0, so the getup
    // chain (`From Object="COM" Frame="Previous" To Object="COM"`) always saw
    // 0 and fired on ragdoll frame ~17 instead of the JS settle/`Min="180"`.
    float fx = 0.0f, fy = 0.0f, tx = 0.0f, ty = 0.0f;
    bool have_refs = false;
    // JS `ee.nt` resolves EVERY object ref (`ee.cfa`/`MQ`/`j8a`/`q9a`): COM=6,
    // Floor=4, Nodes=1, Pivot=2, Wall=3. The port's `ref_pos` implements all
    // of them; the old gate only admitted COM/Floor, so a `Nodes` ref (the
    // `Standup`/`StandupBack` orientation gate `<Distance Min=0 Axis="Y">
    // <From Nodes NPivot/><To Nodes NNeck/></Distance>`) fell through to the
    // degenerate `dist_y==0` path and passed for BOTH getup directions — the
    // port then played `StandupBack` on a face-UP body (the reported abrupt
    // getup). Resolve Nodes/Pivot/Wall through `ref_pos` too. JS `ee.Ij`: an
    // ABSENT `Player` -> "Null" (0) == `Me`, so a Player-less `To` must read
    // the OWNER, not the enemy.
    // JS `qm.he` (L744) resolves BOTH ends through `ee.nt(a)` regardless of
    // the `Object` code: Nodes=1 -> the posed node, Pivot=2 -> the fighter
    // pivot, COM=6 -> the centroid, Floor=4 -> the world origin, Wall=3 ->
    // `ee.q9a`. The port only routed COM/Floor (and the Nodes-vs-Nodes getup
    // orientation gate) through `ref_pos`; every OTHER ref — a single-end
    // `Nodes`, ANY `Pivot` — collapsed to the Me->Enemy root gap
    // (`ctx.dist_x`), so e.g. a `<From Object="Pivot"/><To Object="Pivot"
    // Player="2"/>` attack range read |enemy_x-me_x| instead of the posed
    // bone positions. Route every COM/Floor/Nodes/Pivot ref through `ref_pos`
    // (Wall keeps the existing `ref_x` path for its Axis-X semantics).
    auto is_pos_obj = [](const std::string& o) {
        return o == "COM" || o == "Floor" || o == "Nodes" || o == "Pivot";
    };
    const bool ref_objects = is_pos_obj(c.from_obj) && is_pos_obj(c.to_obj);
    if (ctx.ref_pos && ref_objects) {
        have_refs =
            ref_xy(c, /*to_end=*/false, ctx, fx, fy) &&
            ref_xy(c, /*to_end=*/true, ctx, tx, ty);
    }
    if (have_refs) {
        switch (c.axis) {
            case 0:  // `b=this.GK.OQ(a)-this.FK.OQ(a); b*=a.Wl`
                b = (tx - fx) * ctx.direction;
                break;
            case 1:  // `b=this.GK.bfa(a)-this.FK.bfa(a)`; `bfa = -y`
                b = fy - ty;
                break;
            default: {  // `b=this.GK.nt(a); c=this.FK.nt(a); ... sqrt`
                const float dx = fx - tx;
                const float dy = fy - ty;
                b = std::sqrt(dx * dx + dy * dy);
                break;
            }
        }
    } else {
        switch (c.axis) {
            case 0:
                if (c.from_obj == "Wall" || c.to_obj == "Wall") {
                    b = (ref_x(c, /*to_end=*/true, ctx) -
                         ref_x(c, /*to_end=*/false, ctx)) * ctx.direction;
                } else {
                    b = ctx.dist_x * ctx.direction;
                }
                break;
            case 1: b = ctx.dist_y; break;
            default: b = ctx.dist_3d; break;
        }
    }
    const bool result = (!c.has_min || c.min <= b) && (!c.has_max || b <= c.max);
    // [DIAGNOSTIC] `SF2_TRACE_COND=1`: dump the ref-resolved operands of a
    // FAILING Distance leaf. The condition's `b` is NOT the printed root gap
    // (`ctx.dist_x`): it is `(tx - fx) * ctx.direction` from the resolved
    // From/To refs (Pivot -> the current move's align node, Nodes -> the posed
    // node), so a FALSE at a plausible root gap is explained by `fx`/`tx`.
    if (!result) {
        static const bool trace_dist = std::getenv("SF2_TRACE_COND") != nullptr;
        if (trace_dist) {
            std::fprintf(stdout,
                         "[dist] axis=%d from=%s/%s to=%s/%s refs=%d fx=%.1f "
                         "fy=%.1f tx=%.1f ty=%.1f dir=%.2f b=%.1f min=%s "
                         "max=%s\n",
                         c.axis, c.from_obj.c_str(), c.from_part.c_str(),
                         c.to_obj.c_str(), c.to_part.c_str(), have_refs ? 1 : 0,
                         static_cast<double>(fx), static_cast<double>(fy),
                         static_cast<double>(tx), static_cast<double>(ty),
                         static_cast<double>(ctx.direction), static_cast<double>(b),
                         c.has_min ? std::to_string(c.min).c_str() : "-",
                         c.has_max ? std::to_string(c.max).c_str() : "-");
            std::fflush(stdout);
        }
    }
    return result;
}

// JS `Hm.he` (Weapon/Player) and `um.he` (Item): match my items by
// Type/SubType/Name. `Hm` also handles Enemy via Player attr.
bool eval_item_like(const Cond& c, const FightContext& ctx) {
    // Player attr: default Me (1). Enemy (2) -> enemy item list.
    const bool enemy = c.player == 2;
    // JS `Hm`/`um`: `uc` (Type) and `Zta`/`ZEa` (SubType) are SEPARATE fields;
    // the port now carries them as `type_attr` / `subtype` (move_def.cpp).
    bool ok = ctx.has_item(c.type_attr /* JS Hm: uc=Type */,
                           c.subtype /* JS Hm: Zta=SubType */,
                           c.name, enemy);
    return ok;
}

// JS `rm.he`: Health ratio in [Min,Max].
bool eval_health(const Cond& c, const FightContext& ctx) {
    const float ratio = ctx.health_ratio;
    bool ok = (!c.has_min || c.min <= ratio) && (!c.has_max || ratio <= c.max);
    return ok;
}

// JS `tm.he`: CurrentInterval — active interval Name and/or Type.
bool eval_current_interval(const Cond& c, const FightContext& ctx) {
    // `Player` (Nd.ol L705): Me=1 (default) reads `Ae.xb`; Enemy=2 reads the
    // opponent's interval list — the `Throw` template's Throwable gate.
    bool ok = ctx.interval_active(c.name, c.value_int, c.player);
    return ok;
}

// JS `Em.he`: RoundStage.
bool eval_round_stage(const Cond& c, const FightContext& ctx) {
    bool ok = false;
    const int want = c.value_int;
    const int cur = static_cast<int>(ctx.stage);
    // JS: Je==1 && "StartStance" || Je==2 && "Fight" || Je==3 && "EndStance" ||
    //      Je==7 && "TryOn".
    ok = (cur == 1 && want == 1) || (cur == 2 && want == 2) ||
         (cur == 3 && want == 3) || (cur == 7 && want == 7);
    return ok;
}

// JS `Cm.he`: PhysicsFrameNumber in [Min,Max] (unset = -1).
bool eval_physics_frame(const Cond& c, const FightContext& ctx) {
    const int f = ctx.physics_frame;
    bool ok = (c.min == -1 || f >= static_cast<int>(c.min)) &&
              (c.max == -1 || f <= static_cast<int>(c.max));
    return ok;
}

// JS `Fm.he` (L~385566): RoundResult — Victory/Defeat + Timeout/Ringout.
//   ctor: `this.uc = Name=="Victory"?1 : Name=="Defeat"?2 : 0`;
//         `this.uO = Type=="Timeout"?1 : Type=="Ringout"?2 : 0`;
//   he:   `b=!1; !a.kh || (uc!=0 && !zd(a.zd)) || (uO!=0 && !n_a(a.Iq))
//          || (b=!0); return this.cb ? !b : b`;
//   zd(a):`a && uc==1 ? !0 : a ? !1 : uc==2`  (a.zd = this fighter WON);
//   n_a(a):`a==3&&uO==1||a==4&&uO==1||a==2&&uO==1 ? !0 : a==5 ? uO==1 : !1`.
// The `Not` attribute (`this.cb`) is applied by `eval_conditions`, so this
// returns the RAW `b`. `a.kh` (round-result latch) gates the WHOLE test: while
// the fight is live no RoundResult term passes, and at round end only the
// winner (or a timeout) satisfies `<RoundResult Name="Defeat" Not="1"/>` /
// `<RoundResult Type="Timeout"/>` — the KO'd loser must NOT Standup.
bool eval_round_result(const Cond& c, const FightContext& ctx) {
    const int uc = c.value_int;  // Name: 1=Victory, 2=Defeat, 0=none
    const int uO = c.subtype == "Timeout" ? 1
                 : c.subtype == "Ringout" ? 2 : 0;  // Type
    bool b = false;
    if (ctx.round_result_set) {  // `a.kh`
        bool zd_ok = true;
        if (uc != 0) zd_ok = (ctx.round_victory == (uc == 1));  // `zd(a.zd)`
        bool iq_ok = true;
        if (uO != 0) iq_ok = (uO == 1) && ctx.round_end_timeout;  // `n_a(a.Iq)`
        if (zd_ok && iq_ok) b = true;
    }
    return b;
}

// JS `om.he` (Bullets, super(14) — NOT `lp`, which is a perk-action class):
//   ctor: `jV = Type=="MagicBullet" ? 0 : Type=="RaidChargeBullet" ? 1 : undefined`;
//         `Wra/VUa = Zf(a, 0, 2147483647)` (Min/Max defaults).
//   he:   `b=0; switch(jV){case 0: b=a.cl; break; case 1: b=a.Glb;}` then
//         `a = Wra <= b && b <= VUa`. `om` reads `a.cl`/`a.Glb` (MY magic /
//         raid bullets) and IGNORES the Player attr. An UNKNOWN `Type` leaves
//         `jV` undefined -> `b=0` -> the RANGE is tested against 0 (the old
//         port returned false outright).
bool eval_bullets(const Cond& c, const FightContext& ctx) {
    int count = 0;
    if (c.subtype == "MagicBullet") {
        count = ctx.bullets_me;      // `a.cl`
    } else if (c.subtype == "RaidChargeBullet") {
        count = ctx.raid_me;         // `a.Glb`
    }
    // unknown Type: `jV` undefined -> `b` stays 0, range still applied.
    bool ok = (!c.has_min || c.min <= count) && (!c.has_max || count <= c.max);
    return ok;
}

// JS `xm.he` (ModExists, super(20)): selects the mod list by `dl` (Player):
//   case 1 -> a.Sia (my mods)   case 2 -> a.S3 (enemy mods)
//   case 5 -> both concatenated
// then matches `this.name` against each live mod's action name. The
// `Namespace`-prefixed form (`bc.YZa`, JS `tp.isEqual`) is handled by the
// port's `value` + `name` pair.
bool eval_mod_exists(const Cond& c, const FightContext& ctx) {
    auto in = [&c](const std::set<std::string>& s) {
        if (!c.value.empty()) return s.count(c.value + "." + c.name) != 0 ||
                                    s.count(c.name) != 0;
        return s.count(c.name) != 0;
    };
    bool ok = false;
    switch (c.player) {
        case 2: ok = in(ctx.mods_enemy); break;        // `a.S3`
        case 5: ok = in(ctx.mods) || in(ctx.mods_enemy); break;  // both
        default: ok = in(ctx.mods); break;             // `a.Sia` (Me)
    }
    return ok;
}

// JS `Bm.he` (Perk, super(15)): switch on `dl` (Player):
//   1 -> a.EA (my perks)    2 -> a.lz (enemy perks)
//   3 -> a.rr.lb.parameters.Oa (PARENT)   4 -> a.rr.hBa().parameters.Oa (CHILD)
//   5 -> b(a.EA) && b(a.lz) (BOTH)        6 -> a.rr.jb.hBa().parameters.Oa
//   7 -> a.rr.Kf().parameters.Oa (SUPERPARENT)
// `b(d)` matches `this.name` against each element's `.name` (the perk name).
// The port builds a ctx only for top-level fighters, so cases 3/4/6/7 read
// the (empty) parent/child lists -> false, matching the JS `lb==null` path.
bool eval_perk(const Cond& c, const FightContext& ctx) {
    auto has = [&c](const std::vector<FightContext::perk_info>& list) {
        for (const FightContext::perk_info& p : list) {
            if (c.name == p.perk_name) return true;
        }
        return false;
    };
    switch (c.player) {
        case 2: return has(ctx.perks_enemy);
        case 3: return has(ctx.perks_parent);
        case 4: return has(ctx.perks_child);
        case 5: return has(ctx.perks_me) && has(ctx.perks_enemy);
        case 6: return has(ctx.perks_enemy_child);
        case 7: return has(ctx.perks_super_parent);
        default: return has(ctx.perks_me);  // case 1 (Me)
    }
}

// JS `sp.isEqual` (L673800): `b = this.Lh(a)` (Ob 1=Me / 2=Enemy via
// `Jf.parse`/`Lh` L667647/L668014), then `return this.xE(b.my)` — the
// selected fighter's magic charge `my` in [Min,Max] (`Oc.xE` L669732).
bool eval_magic_charge(const Cond& c, const FightContext& ctx) {
    const double v = (c.player == 2) ? ctx.charge_enemy : ctx.charge_me;
    bool ok = (!c.has_min || c.min <= v) && (!c.has_max || v <= c.max);
    return ok;
}

// JS `vp.he`: Pain in [Min,Max].
bool eval_pain(const Cond& c, const FightContext& ctx) {
    (void)c; (void)ctx;
    // Native port has no pain meter yet; treat as unconstrained.
    bool ok = true;
    return ok;
}

// JS `yp.he`: Round — round number equals `Number`.
bool eval_round(const Cond& c, const FightContext& ctx) {
    (void)c; (void)ctx;
    // The context has no round counter yet; round conditions are rare and
    // not present in moves.xml. Treat as unconstrained.
    bool ok = true;
    return ok;
}

// JS `qp.he`: InTheArea — fighter is in the arena.
bool eval_in_the_area(const Cond& c, const FightContext& ctx) {
    (void)c; (void)ctx;
    bool ok = true;  // the native arena always contains the fighter
    return ok;
}

// JS `xp.he` via `Pl.compare` → `Da.cT(percent)` (L2352, default b=100):
// `a>b ? true : s4(b)<a` — `s4(100) < percent`, one shared draw. Threaded
// through `FightContext::roll01` (the shared fight stream `Da.pg`); unset
// contexts (probes/demos) fall back to the SAME `Xx`+`Rk` DaPrng stream
// (was a private mt19937 — the documented RNG divergence).
bool eval_random(const Cond& c, const FightContext& ctx) {
    const float percent =
        c.value_int > 0 ? static_cast<float>(c.value_int) : 0.0f;
    if (percent >= 100.0f) return true;  // the `a>b` no-draw shortcut
    if (ctx.roll01) {
        return ctx.roll01() * 100.0f < percent;
    }
    static DaPrng rng(boot_seed());  // the boot `Da.pg = new Rk(L.seed)` (L2701)
    return static_cast<float>(rng.s4(1.0)) * 100.0f < percent;
}

// JS `wp.he`: PerkStart — always true.
bool eval_perk_start(const Cond& c, const FightContext& ctx) {
    (void)ctx; (void)c;
    return true;
}

// JS `Am.he`: Name — fighter model name == Value.
bool eval_name(const Cond& c, const FightContext& ctx) {
    bool ok = ctx.fighter_name == c.name;
    return ok;
}

// JS `Gm.he`: Screen — screen enum == Name.
bool eval_screen(const Cond& c, const FightContext& ctx) {
    int want = 0;
    if (c.name == "Fight") want = 10;
    else if (c.name == "Profile") want = 9;
    else if (c.name == "ShopArmor") want = 1;
    else if (c.name == "ShopWeapon") want = 2;
    else if (c.name == "ShopHelm") want = 3;
    else if (c.name == "ShopMissile") want = 4;
    else if (c.name == "ShopMagic") want = 5;
    else if (c.name == "ShopRuby") want = 6;
    else if (c.name == "ShopFree") want = 7;
    else if (c.name == "ShopRaidItemPack") want = 8;
    bool ok = ctx.screen == want;
    return ok;
}

// JS `zm.he`: ModelMirrored.
bool eval_model_mirrored(const Cond& c, const FightContext& ctx) {
    (void)c;
    bool ok = ctx.model_mirrored;
    return ok;
}

// JS `lm.he`: BattleType — Value attr == ctx.To.
bool eval_battle_type(const Cond& c, const FightContext& ctx) {
    bool ok = ctx.battle_type == c.value;
    return ok;
}

// JS `nm.he` (L31260) VERBATIM:
//   he(){ if(this.cb){ return true; } return false; }
// The result is the `Not` flag (`this.cb`, set in `Ha.parse` L31194) ALONE:
// `Value` is parsed into `this.state` (L31258) but NEVER read, and no live
// state is consulted. The port folds `Not` into `cond.not_` (applied by the
// caller, `eval_conditions` L826), so the RAW leaf value must be the JS
// `he()` with `cb=false`, i.e. ALWAYS false. This matters: a shipped
// `<BossAbilityState Value="0"/>` (moves.xml WaspFlyHintsOn_PvP /
// WaspFlyHintsOff_PvP) is FALSE in the JS — the old
// `state == (value!=0)` compare made it TRUE and let those PVP hint moves
// fire (their `<EnableBossAbility>` action is itself a no-op, `wd.$vb` ->
// the `dS` signal whose sole listener `Pi.dS` L16211 is `{debugger}`).
bool eval_boss_ability_state(const Cond& /*c*/, const FightContext& /*ctx*/) {
    return false;
}

// JS `sm.he` (L380440) VERBATIM:
//   he(a){
//     if(a.IL==null||a.IL.model==null)return!1;
//     var b=!1; let c=this.naa;
//     if(c==null||c==""||this.naa=="Critical"&&a.IL.se||this.naa=="Shock"&&a.IL.Ub)
//       a=a.IL.model.Vb.UC,
//       b=this.Ba, b=b==null||b==""||a==null||a==""||this.Ba==a;
//     return this.cb?!b:b }
// `this.naa` = the condition Type, `this.Ba` = the condition Name,
// `a.IL.se`/`a.IL.Ub` = the trigger's SEPARATE critical/shock flags, and
// `a.IL.model.Vb.UC` = the attacker's hit name (`Ul.B8a`). `cb` is applied by
// the caller (`conditions.cpp` dispatch `not_`), so it is not repeated here.
bool eval_hit(const Cond& c, const FightContext& ctx) {
    if (!ctx.has_last_hit) return false;
    bool b = false;
    const std::string& t = c.subtype;  // `this.naa`
    if (t.empty() || (t == "Critical" && ctx.last_hit_critical) ||
        (t == "Shock" && ctx.last_hit_shock)) {
        const std::string& n = c.name;             // `this.Ba`
        const std::string& uc = ctx.last_hit_animation;  // `Vb.UC`
        b = n.empty() || uc.empty() || n == uc;
    }
    return b;
}

// JS `ym.he`: ModelExists — a model with the given name exists on the field.
bool eval_model_exists(const Cond& c, const FightContext& ctx) {
    // The native port does not track models on the field; the context's
    // fighter_names acts as the set of known model names.
    bool ok = false;
    for (const std::string& n : ctx.fighter_names) {
        if (n == c.name) { ok = true; break; }
    }
    return ok;
}

// JS `mp.he`: Combo — combo counter in [Min,Max].
bool eval_combo(const Cond& c, const FightContext& ctx) {
    (void)c; (void)ctx;
    bool ok = true;  // no combo counter yet; not present in moves.xml
    return ok;
}

// JS `Ap.he`: Style — style enum in [Min,Max].
bool eval_style(const Cond& c, const FightContext& ctx) {
    (void)c; (void)ctx;
    bool ok = true;  // no style state yet; not present in moves.xml
    return ok;
}

// JS `pm.he` (L743) VERBATIM:
//   he(a){
//     let b=this.direction.SBa(a), c=1;
//     switch(this.dl){
//       case 1: c=a.sign; break;
//       case 2: c=a.Mla; break;
//       case 3: c=a.Nla;
//     }
//     a=b==c; return this.cb?!a:a }
// `Vi.SBa(a)` (L704):
//   `(this.fg!=0 ? (fg==1?a.kw:a.kw*-1) : (this.to.OQ(a)-this.from.OQ(a)))>=0 ? 1 : -1`
// `this.dl` = `Nd.ol(Player)` (`Ha.parse` L739, `Nd.ol` L1235): Me=1, Enemy=2,
// Parent=3, Both=5, ... default 0. `a.sign` = the owner's clip mirror
// (`b.hd()`), `a.Mla` = the other fighter's (`d.hd()`), `a.Nla` =
// `b.ef(3).hd()` (`Fa.yma` L679). The port carries them as `ctx.owner_hd` /
// `ctx.enemy_direction` (the ACTUAL clip mirrors, filled by the context
// builders - geometry signs diverge after posed-sign standups); `ef(3)` is
// not tracked, so a `Parent` selector keeps the JS default `c=1`.
// `this.cb` (Not) is applied by `eval_conditions` (JS `Ha.Nba`), not here.
bool eval_direction(const Cond& c, const FightContext& ctx) {
    // `SBa` with `fg==0` (no shipped `<Direction>` carries an `Impulse`, so
    // `Vi.orb` -> 0): `sign(to.OQ(a) - from.OQ(a))` = `sign(to_x - from_x)`.
    const float from_x = ref_x(c, /*to_end=*/false, ctx);
    const float to_x = ref_x(c, /*to_end=*/true, ctx);
    const int b = (to_x - from_x) >= 0.0f ? 1 : -1;
    int cc = 1;  // `c = 1` default
    switch (c.player) {  // `this.dl`
        case 1: cc = ctx.owner_hd >= 0.0f ? 1 : -1; break;        // `a.sign` (owner hd)
        case 2: cc = ctx.enemy_direction >= 0.0f ? 1 : -1; break;  // `a.Mla` (opponent hd)
        case 3: cc = 1; break;  // `a.Nla` (ef(3)) — untracked -> JS default
    }
    bool a = (b == cc);  // `a = b==c`
    return a;
}

// JS `mm.he` (L31241) VERBATIM:
//   `a = name==null || name=="" || this.name==a.aK; return this.cb?!a:a`
// An EMPTY `Name` is TRUE (no birth constraint), NOT `fighter_name==""`. 108
// of the 114 shipped `<Birth/>` carry no `Name` (moves.xml), so the old
// `fighter_name == c.name` read FALSE for all of them — inverting every
// `<Birth/>` gate (and its `Not="1"` twin).
bool eval_birth(const Cond& c, const FightContext& ctx) {
    bool ok = c.name.empty() || ctx.fighter_name == c.name;
    return ok;
}

// JS `Dm.he` (Player condition — `sa.oe.set("Player",6)` L705, class L755):
//   ctor: `this.LUa = u.I(a.attributes.get("Number"),1)==1`
//   he:   `a = this.LUa == a.qb; return this.cb?!a:a`
// `qb` is true for the CONTROLLED fighter (L1207 `a.wu=!0;a.Fj=!1;a.qb=!0`)
// and false for the AI (L806 `this.qb=!1;this.Fj=!0`); the event context
// copies it (`a.qb=b.parameters.qb` L680). So `Number=1` == the player,
// any other value == the enemy. `Number` is parsed into `c.value_int`
// (default 1; move_def.cpp `Player` branch).
bool eval_player(const Cond& c, const FightContext& ctx) {
    bool ok = ((c.value_int == 1) == ctx.qb);
    return ok;
}

// Dispatch one leaf condition (JS `Ha.he`).
bool eval_leaf(const Cond& c, const FightContext& ctx) {
    if (c.type == "Keys") return eval_keys(c, ctx);
    if (c.type == "Distance") return eval_distance(c, ctx);
    if (c.type == "Weapon") return eval_item_like(c, ctx);
    if (c.type == "Player") return eval_player(c, ctx);
    if (c.type == "Health") return eval_health(c, ctx);
    if (c.type == "CurrentInterval") return eval_current_interval(c, ctx);
    if (c.type == "CurrentAnimation") return eval_current_animation(c, ctx);
    // JS `Em.he` (`sa.oe.set("RoundStage",7)` L704, class L755): StartStance/
    // Fight/EndStance/TryOn. `eval_round_stage` existed but was never
    // dispatched, so every `<RoundStage>` gate fell through to the unknown
    // `return true` — during `Fight` the EndStance-only loss/win moves
    // (`TimeoutLoss`, `Win_Fists`, ...) satisfied their other conditions and
    // became selectable. Exposed by the `IntervalEnd` re-selection.
    if (c.type == "RoundStage") return eval_round_stage(c, ctx);
    if (c.type == "PhysicsFrameNumber") return eval_physics_frame(c, ctx);
    if (c.type == "RoundResult") return eval_round_result(c, ctx);
    if (c.type == "Item") return eval_item_like(c, ctx);
    if (c.type == "Bullets") return eval_bullets(c, ctx);
    if (c.type == "Perk") return eval_perk(c, ctx);
    if (c.type == "MagicCharge") return eval_magic_charge(c, ctx);
    if (c.type == "ModExists") return eval_mod_exists(c, ctx);
    if (c.type == "Pain") return eval_pain(c, ctx);
    if (c.type == "Round") return eval_round(c, ctx);
    if (c.type == "InTheArea") return eval_in_the_area(c, ctx);
    if (c.type == "Random") return eval_random(c, ctx);
    if (c.type == "PerkStart") return eval_perk_start(c, ctx);
    if (c.type == "Name") return eval_name(c, ctx);
    if (c.type == "Screen") return eval_screen(c, ctx);
    if (c.type == "ModelMirrored") return eval_model_mirrored(c, ctx);
    if (c.type == "BattleType") return eval_battle_type(c, ctx);
    if (c.type == "BossAbilityState") return eval_boss_ability_state(c, ctx);
    if (c.type == "Hit") return eval_hit(c, ctx);
    if (c.type == "ModelExists") return eval_model_exists(c, ctx);
    if (c.type == "Combo") return eval_combo(c, ctx);
    if (c.type == "Style") return eval_style(c, ctx);
    if (c.type == "Direction") return eval_direction(c, ctx);
    if (c.type == "Birth") return eval_birth(c, ctx);
    // Unknown condition type: pass (the game throws 30 for unknown types;
    // we keep the move evaluable and note it).
    return true;
}

} // namespace

bool eval_conditions(const Cond& cond, const FightContext& ctx,
                     std::string* trace, int depth) {
    bool result = false;
    if (cond.op == cond_op::leaf) {
        result = eval_leaf(cond, ctx);
    } else if (cond.op == cond_op::and_) {
        // JS `wm.gEa`: And — all children must pass; short-circuit false.
        result = true;
        for (const Cond& child : cond.children) {
            if (!eval_conditions(child, ctx, trace, depth + 1)) {
                result = false;
                break;
            }
        }
    } else if (cond.op == cond_op::or_) {
        // JS `wm.gEa`: Or — any child passes; short-circuit true.
        result = false;
        for (const Cond& child : cond.children) {
            if (eval_conditions(child, ctx, trace, depth + 1)) {
                result = true;
                break;
            }
        }
    } else {  // not_ (single child)
        if (!cond.children.empty()) {
            result = !eval_conditions(cond.children[0], ctx, trace, depth + 1);
        }
    }
    // Not attribute (JS `Ha.Nba`).
    result = cond.not_ ? !result : result;

    if (trace != nullptr) {
        std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
        *trace += indent + cond_desc(cond) + " -> " + (result ? "TRUE" : "FALSE") + "\n";
    }
    return result;
}

bool eval_move_conditions(const std::vector<Cond>& conds,
                          const FightContext& ctx, std::string* trace) {
    for (const Cond& c : conds) {
        if (!eval_conditions(c, ctx, trace, 0)) {
            return false;
        }
    }
    return true;
}

std::string cond_desc(const Cond& c) {
    std::ostringstream os;
    if (c.op != cond_op::leaf) {
        const char* opname = c.op == cond_op::and_ ? "AND" : (c.op == cond_op::or_ ? "OR" : "NOT");
        os << "[" << opname << (c.not_ ? "|Not" : "") << "]";
        return os.str();
    }
    os << c.type;
    if (!c.name.empty()) os << " '" << c.name << "'";
    if (!c.subtype.empty()) os << " type=" << c.subtype;
    if (c.type == "Keys") os << " {" << c.keys << "}";
    if (c.has_min || c.has_max) os << " [" << c.min << ".." << c.max << "]";
    if (c.not_) os << " [!]";
    return os.str();
}

} // namespace sf2::scene
