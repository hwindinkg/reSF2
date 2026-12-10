#pragma once

// Fight physics: hit detection (capsule-vs-capsule), impulse/knockback and
// arena bounds. Ported term-for-term from sf2.502f0946.js — see
// core/scene/README.md for the full JS study with line refs.
//
// JS study summary (details in README.md):
//   - Attack check: `ca.Enb` (L390) alternates fighters, `wd.tKa` (L499)
//     -> `wd.HZa` (L499) -> `Fu.ia` (Cl, L566). `Cl.ia` tests the
//     attacker's active Attack interval's AttackingParts capsules
//     (`Te.GY`, filled by `Te.xqb` L566 from the interval's edge names via
//     `model.RAa`) against the target's collidable capsules (`oa.Nl.oI`).
//   - The geometric test is `Bz` (L12): 2D swept-capsule vs capsule on the
//     XZ plane (y is the up axis, dropped for the hit test — SF2 fighters
//     fight on the ground plane). Two moving capsules (each defined by its
//     two endpoint nodes) with radii: the distance between the segment
//     mid-lines must drop below the sum of radii during the frame.
//   - Impulse: `wd.Kwb` (L509) builds the impulse vector from the interval
//     (Impulse X/Y/Z), scaled by facing and fighter scale (`JG`), then
//     `wd.strike` (L509) -> `Bva` -> `IH.strike` (Bl, L582) splits it onto
//     the two endpoint nodes of the hit capsule by the hit position
//     (`(1-b)/weight` and `b/weight`).
//   - Bounds: `Al.ia` (L582) -> `fha` clamps every body node to the arena
//     x-range [wall, width-wall] and y >= 0 (floor). The wall/floor come
//     from the location params (`Bf.init` L474: `NU=Wall`, `ct=Floor`).
//     Fight setup (`ca.ggb` L383) sets `v.tFa=location.NU` and
//     `v.NKa=location.width-NU`.

#include <cstdint>
#include <string>
#include <vector>

#include "scene/model.hpp"

namespace sf2::scene {

// A 3D point/vector in world units (x = lateral, y = up, z = depth).
struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    float dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
};

// One live collision capsule: an edge's two endpoint bones' CURRENT world
// positions + radius + defense/body-part tags (JS `yu` L803-807).
// `p1`/`p2` are the INSET endpoints (`Ula`/`Pda`: lerp by `$Fa`/`aGa`,
// L791-793); `r1`/`r2` are the raw bone positions (the `Eda` edge
// direction uses the raw span). Radius is `gb` ONLY — margins never add
// to it (REVIEW_PHYS_TRIG A: `$Fa`/`aGa` are lerp factors, L11/L792).
struct HitCapsule {
    std::string name;         // edge name (`yu.name`)
    std::string end1;         // endpoint-1 bone name (`yu.sx`, via `wBa`)
    std::string end2;         // endpoint-2 bone name (`yu.Zs`, via `wBa`)
    float rest_length = 0.0f;  // `yu.length` (`|pQ-iU|`, rest — NOT current)
    Vec3 p1;                  // inset endpoint 1 (`Ula`)
    Vec3 p2;                  // inset endpoint 2 (`Pda`)
    Vec3 r1;                  // raw endpoint 1 (`sx.ma`, for `Eda`)
    Vec3 r2;                  // raw endpoint 2 (`Zs.ma`, for `Eda`)
    float radius = 0.0f;      // `yu.gb`
    float margin1 = 0.0f;     // `yu.$Fa`
    float margin2 = 0.0f;     // `yu.aGa`
    bool collidable = false;  // `yu.vZ` — in the TARGET's hit list (`Nl.oI`)
    std::string body_part;    // `yu.HC` ("Head"/"Body"/"Legs")
    std::string defense;      // `yu.Xi` ("BodyDefense"/"HeadDefense")
    // Node masses default 1.0 when the Mass attr is absent (model.cpp).
    // DIVERGENCE NOTE (REVIEW A): JS u.H(absent) = 0, i.e. a missing Mass
    // gives weight 0 and an Infinite split displacement; ours guards
    // (weight>0?weight:1.0). Shipped models are binary (.dat) so presence
    // is unverified — the guard only fires on absent/zero Mass.
    float weight1 = 1.0f;     // endpoint-1 node mass (`Vc.weight`)
    float weight2 = 1.0f;     // endpoint-2 node mass
    // JS `Bl.strike` (L588) endpoint gates. `MG` = `Vc.MG` (the `Fixed="1"`
    // flag; `V_a()` clears it for `Weak="1"` nodes) — the impulse block only
    // runs when `!sx.MG || !Zs.MG`. `NG` = `Vc.NG` (`MG || !nh`; `nh` is false
    // for MacroNodes) — an endpoint with `NG` set is skipped (`d.NG || (...)`).
    bool mg1 = false;  // `sx.MG` (Fixed="1" -> immovable)
    bool mg2 = false;  // `Zs.MG`
    bool ng1 = false;  // `sx.NG` (MG || !nh)
    bool ng2 = false;  // `Zs.NG`
};

// The result of one capsule-vs-capsule hit test (JS `Cl.W1a` L566).
// `n` = `n$` (contact), `o` = `o$` (knockback reference, `Bb.nJa`).
// `kd_null` = the interval had no AttackingParts (`ia` early-true:
// n$=o$=0, KD=null → `Bl.strike` skipped, NO knockback).
struct CapsuleHit {
    bool hit = false;
    Vec3 point;  // == n (kept for sparks/callers)
    Vec3 n;      // `n$` (JS `W8`)
    Vec3 o;      // `o$` (JS `X8`; zeroed per test — W1a staleness)
    bool kd_null = false;
};

// --- geometric primitives (JS Bz/Cz/Ls/Uy/Vy, X/Y plane) ---------------
// Segment-segment closest-point/collision on the X/Y plane (the JS `Bz`
// uses x and y — height — as its two axes; z is depth, ignored).
// Two moving capsules (each defined by its two endpoint nodes) with radii:
// the distance between the segment mid-lines must drop below the sum of
// radii during the frame.
// `ic` helpers (L653): $z = |a-b|<1e-10, f2 = |a|<1e-10, wJ = a>=b&&a<=c,
// c4 = a*a.
bool capsule_capsule_overlap(const HitCapsule& a, const HitCapsule& b,
                             CapsuleHit& out);

// --- fighter body state (JS `Dl` + `Vc` nodes) -------------------------
// The physics body a fight needs: per-edge hit capsules resolved to the
// current pose, plus the body node masses for impulse weighting.
//
// NOTE: the JS keeps ALL edges in `Nl.all` (the attacker's AttackingParts
// resolve against it) and only the `Collisible="1"` edges in `Nl.oI`
// (the target's hit list). `build()` includes every edge; the hit test
// filters `collidable` on the TARGET side.
//
// Endpoint bones resolve per-label via `wBa` (WEA_STATIC §3): the OWN
// model's `Ic(name)` first, else the FOE model's `Ic(name)` (enemy-bone
// feed — grab/hold capsules address foe bones). `foe_model`/`foe_pose`
// may be null/empty to disable the fallback.
struct BodyState {
    // Edge name -> live capsule (only collidable edges; JS `Nl.oI`).
    std::vector<HitCapsule> capsules;
    // Bone index -> node mass (JS `Vc.weight`, from the XML Mass attr).
    std::vector<float> node_mass;

    // Builds the hit-capsule list + masses from a merged model and a pose
    // (bone world positions, x/y pairs — `Fighter::positions()`). Edges
    // reference bone names; unknown bones produce no capsule.
    // `wall`/`width_minus_wall` are the arena x-bounds (JS `v.tFa`/`v.NKa`).
    void build(const Model& model, const std::vector<float>& pose_xy,
               float wall, float width_minus_wall,
               const Model* foe_model = nullptr,
               const std::vector<float>* foe_pose_xy = nullptr);

    // Clamps every capsule endpoint to the arena bounds (JS `Al.fha` L582 +
    // `P6a` L582): x in [wall, width-wall], y >= 0 (floor). Returns the
    // max |dx| displacement applied (for the knockback log).
    float clamp_to_bounds();

    // Accessor for a single capsule by edge name (JS `Dl.RAa` L573).
    const HitCapsule* by_name(const std::string& name) const;

    // Arena bounds stored by build() (JS `v.tFa`/`v.NKa`).
    float wall_min = 0.0f;
    float wall_max = 0.0f;
};

// --- arena/ground response (JS `Al.fha` L582 + `Al.P6a` L582) ----------
// `this.bQa` = `xd.bAa`. JS `Bf.init` (char 241113) sets the per-LOCATION
// override: `xd.bAa=u.H(a.attributes.get("FrictionForce"),xd.uya)` — the
// fallback `xd.uya` is the internal_settings `<FrictionForce Value="0.2"/>`
// (char 648056; default .2 when absent). No shipped location carries the
// attr, so `xd.bAa` is always 0.2 — but the value is per-location, so it is
// passed to `fha_body` rather than read from this default constant.
inline constexpr float kFrictionForce = 0.2f;  // JS `xd.bAa` default (`xd.uya`)

// Applies `Al.fha` (L582) to ONE solver body (`Vc`), verbatim:
//   fha(a){ let b=a.ma; b.y>=0 && this.P6a(a);
//           this.NO!=this.MO && (b.x<this.NO ? b.x=this.NO : this.MO<b.x && (b.x=this.MO)) }
//   P6a(a){ if(a.$Da && this.NO!=this.MO){ var b=a.mf; a=a.ma;
//           var c=a.x-b.x, d=a.z-b.z, e=c*c+d*d, f=a.y*this.bQa;
//           a.x=b.x; a.y=0; a.z=b.z;
//           f*f<e && (f=1-f/Math.sqrt(e), a.x+=c*f, a.y+=0, a.z+=d*f) } }
// `x`/`y`/`z` = the node's current world position (`ma`), `px`/`pz` = the
// previous one (`mf`), `collisible` = the node's `Collisible` flag (`$Da`).
// `wall_min`/`wall_max` = `NO`/`MO` (set by `Al.pMa`), `floor_y` = the port's
// image of the JS floor `y = 0` (the JS world y is down-positive — the model
// parse negates the XML Y — so `y >= 0` means at/below the floor and the JS
// friction term `a.y*bQa` is the depth below the floor).
// Returns `x_after - x_before` (the horizontal effect of the response).
// `friction` = `this.bQa` = `xd.bAa` (per-location, JS `Bf.init` char 241113).
float fha_body(float& x, float& y, float& z, float px, float pz,
               bool collisible, float wall_min, float wall_max, float friction,
               float floor_y);

// --- impulse / knockback (JS `Bl.strike` L582 + `wd.Kwb` L509) ---------
// Applies the move interval's Impulse (X/Y/Z) to the target's hit capsule
// endpoint nodes, split by the hit position along the capsule, then clamps
// to the arena bounds. `facing` is the attacker's facing (±1), `scale` is
// the fighter scale (`JG`, default 1). Mirrors:
//   Kwb: d = (b.kw, b.gR, b.hR) * facing * JG
//   Bl.strike: node1 += d * (1-b)/w1; node2 += d * b/w2
// where b = min(1, |nJa - sx.ma| / |Zs.ma - sx.ma|) — the CURRENT endpoint
// span (`yu.iU`/`yu.pQ` alias the live node `ma` objects, L33527/L33529),
// NOT the static rest `yu.length`. `w` = node mass.
// MG/NG gate (JS L588): the whole impulse block runs only when
// `!sx.MG || !Zs.MG` (at least one endpoint is NOT fixed), and each endpoint
// is displaced only when its `NG` is false. `MG` = `Fixed="1"` (`Vc.MG`),
// cleared for `Weak="1"` nodes by `V_a()` (`kla(false)`), so a released Weak
// node starts receiving the strike impulse; `NG` = `MG || !nh` (MacroNodes
// are immovable). Normal dynamic endpoints are `MG=false, NG=false`, i.e.
// the gate always passes and both endpoints move — unchanged behavior.
// `s2a()` midpoint smoothing and `bFa` length refit are now ported JS-exact:
// see `Fighter::strike_midpoint_smooth` and the `Al.jE` relax loop in
// `fighter.cpp` (JS `bFa` @403731, `xd.jE` IterativeProcess=2). The per-bone
// vectors below describe the hit capsule endpoint displacement
// (WEA_STATIC §5); the JS `Bl.strike` (L587-588) writes the endpoint node
// `ma` — there is no per-bone clip-space knock pool (the old
// `Fighter::add_knockback` pool was a port invention and has been removed).
// The JS knockback "decay" is NOT an exponential: the impulse written to `ma`
// becomes Verlet VELOCITY on the next `Vc.sk` (@405734) and is arrested only
// by `bFa` edge relaxation (@403731) and the `fha`/`P6a` ground friction
// (@296991/@297085) — all ported JS-exact in `fighter.cpp`. The former
// `kKnockDecay` exponential (a port invention, no JS counterpart) is removed.
struct ImpulseResult {
    Vec3 impulse;       // the scaled impulse vector
    Vec3 node1_vec;     // full-vector displacement of endpoint 1
    Vec3 node2_vec;     // full-vector displacement of endpoint 2
    float node1_disp = 0.0f;  // .x of node1_vec (legacy world-x feed)
    float node2_disp = 0.0f;  // .x of node2_vec
    float clamped_dx = 0.0f;  // how much the bounds clamp ate
    // Probe-only mirrors of the `Bl.strike` split (`SF2_TRACE_WALLS`): `b`
    // (where the hit sits along the capsule) and the two endpoint node masses
    // the displacement is divided by. Printed, never used in the physics.
    float split_b = 0.0f;
    float weight1 = 1.0f;
    float weight2 = 1.0f;
};

// `fighter_x` is the target fighter's world x (for the clamp); returns the
// target's new world x after the impulse + clamp.
//
// --- Verlet step (JS `Vc.sk(a)` @405734) -------------------------------
// `a` = `Al.O9a()` @296359: `xd.fDa/(this.oa.model.HD()*HD())`. `xd.fDa`
// parses `internal_settings.xml` `<Gravitation Value="0.4"/>` (default 0.4)
// and HD() is the model scale (=1 for every shipped fighter), so `a` = 0.4.
inline constexpr float kGravitation = 0.4f;  // JS `xd.fDa` (Gravitation)
// `Al` constructor `this.oTa=xd.jE` -> `<IterativeProcess Value="2"/>`.
inline constexpr int kIterativeProcess = 2;  // JS `xd.jE`
// JS `Vc.sk(a)` verbatim (@405734):
//   b=Vc.yC; c=this.ma; b=c; b-=this.mf; this.jy&&(c=1-this.bI,b*=c);
//   b+=this.ma; Vc.yC.y+=a; this.mf=this.ma; this.ma=Vc.yC;
// i.e. vel = ma - mf; if (cloth) vel *= 1-attenuation; ma = ma + vel;
// ma.y += gravity; mf = old ma. `cloth` = `jy`, `attenuation` = `bI`.
inline void verlet_step(Vec3& ma, Vec3& mf, bool cloth, float attenuation,
                        float gravity) {
    Vec3 vel = ma - mf;                            // b = ma - mf
    if (cloth) vel = vel * (1.0f - attenuation);   // jy && b *= 1-bI
    const Vec3 old = ma;                           // mf = ma (pre-step)
    ma = ma + vel;                                 // b += ma
    ma.y += gravity;                               // Vc.yC.y += a
    mf = old;                                      // mf = old ma
}

// Double-precision twins for the env-gated `SF2_SOLVER_DOUBLE` scratch path
// (JS numbers are doubles; the float storage round-trips through these).
inline void verlet_step_d(double (&ma)[3], double (&mf)[3], bool cloth,
                          double attenuation, double gravity) {
    double vel[3] = {ma[0] - mf[0], ma[1] - mf[1], ma[2] - mf[2]};
    if (cloth) {
        const double c = 1.0 - attenuation;
        vel[0] *= c; vel[1] *= c; vel[2] *= c;
    }
    const double old[3] = {ma[0], ma[1], ma[2]};
    ma[0] += vel[0];
    ma[1] += vel[1];
    ma[2] += vel[2];
    ma[1] += gravity;
    mf[0] = old[0]; mf[1] = old[1]; mf[2] = old[2];
}

// Double twin of `fha_body` (physics.cpp), same `Al.fha`/`P6a` math.
inline void fha_body_d(double& x, double& y, double& z, double px, double pz,
                       bool collisible, double wall_min, double wall_max,
                       double friction, double floor_y) {
    if (y >= floor_y) {
        if (collisible && wall_min != wall_max) {
            const double dx = x - px;
            const double dz = z - pz;
            const double e = dx * dx + dz * dz;
            double f = (y - floor_y) * friction;
            x = px;
            y = floor_y;
            z = pz;
            if (f * f < e) {
                f = 1.0 - f / std::sqrt(e);
                x += dx * f;
                z += dz * f;
            }
        }
    }
    if (wall_min != wall_max) {
        if (x < wall_min) x = wall_min;
        else if (x > wall_max) x = wall_max;
    }
}
float apply_impulse(const HitCapsule& hit_cap, const CapsuleHit& hit,
                    Vec3 impulse, float fighter_x, float wall,
                    float width_minus_wall, ImpulseResult& out);

} // namespace sf2::scene
