// Fight physics: hit detection (Bz), impulse (Bl.strike), bounds (Al.fha).
// Ported term-for-term from sf2.502f0946.js — line refs in README.md.

#include "scene/physics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sf2::scene {

namespace {

constexpr float kEps = 1e-10f;  // JS `ic.f2`/`$z` epsilon

// JS `ic.f2(a)`: |a| < 1e-10.
bool f2(float a) { return std::fabs(a) < kEps; }
// JS `ic.$z(a,b)`: |a-b| < 1e-10.
bool nearly(float a, float b) { return std::fabs(a - b) < kEps; }
// JS `ic.wJ(a,b,c)`: b <= a <= c.
bool in_range(float a, float b, float c) { return a >= b && a <= c; }
// JS `ic.c4(a)`: a*a.
float sq(float a) { return a * a; }

// JS `Uy(a,b,c,d)`: d = a + (b-a)*c (lerp a point along a segment).
Vec3 lerp(const Vec3& a, const Vec3& b, float c) {
    return {a.x + (b.x - a.x) * c, a.y + (b.y - a.y) * c,
            a.z + (b.z - a.z) * c};
}

// JS `Vy(a,b,c)`: the 2D line equation for segment a-b, on the X/Y plane
// (the JS uses `a.y` — the fighter's height axis — as the second axis of
// the hit test; z is the depth and is ignored by `Bz`).
struct Line2 {
    float a = 0.0f;
    float b = 0.0f;
    float c = 0.0f;
};

Line2 line_of(const Vec3& a, const Vec3& b) {
    Line2 l;
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float d = std::sqrt(dx * dx + dy * dy);
    l.a = (a.y - b.y) / d;
    l.b = (b.x - a.x) / d;
    l.c = -(l.a * a.x + l.b * a.y);
    return l;
}

// JS `Uy(a,b,c,d)` (L11): lerp point d = a+(b-a)*c.
Vec3 lerp_pt(const Vec3& a, const Vec3& b, float t) { return a + (b - a) * t; }

// JS `Cz`: segment-segment crossing (2D). Collinear overlap writes the
// SECOND segment's start (`e=a` with Cz(a,b)=target pair at the Bz call
// site — REVIEW A LOW fix; verified against L14-15, not the review text).
bool seg_seg_hit(const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& d,
                 Vec3& out) {
    if ((nearly(a.x, b.x) && nearly(a.y, b.y)) ||
        (nearly(c.x, d.x) && nearly(c.y, d.y))) {
        return false;
    }
    const float f = b.x - a.x;
    const float g = b.y - a.y;
    const float h = d.x - c.x;
    const float k = d.y - c.y;
    const float l = a.x - c.x;
    const float n = a.y - c.y;
    const float q = k * f - h * g;
    const float hh = h * n - k * l;
    const float ff = f * n - g * l;
    if (f2(q)) {
        if (f2(hh) || f2(ff)) {
            float q2 = 0, g2 = 0, l2 = 0, n2 = 0;
            if (a.x < b.x) { q2 = a.x; g2 = b.x; } else { q2 = b.x; g2 = a.x; }
            if (c.x < d.x) { l2 = c.x; n2 = d.x; } else { l2 = d.x; n2 = c.x; }
            if (q2 > n2 || l2 > g2) return false;
            if (a.y < b.y) { q2 = a.y; g2 = b.y; } else { q2 = b.y; g2 = a.y; }
            if (c.y < d.y) { l2 = c.y; n2 = d.y; } else { l2 = d.y; n2 = c.y; }
            if (q2 > n2 || l2 > g2) return false;
            out = c;  // collinear overlap: e = second-segment start
            return true;
        }
        return false;
    }
    const float hq = hh / q;
    if (!in_range(hq, 0.0f, 1.0f) || !in_range(ff / q, 0.0f, 1.0f)) return false;
    out.x = a.x + hq * (b.x - a.x);
    out.y = a.y + hq * (b.y - a.y);
    return true;
}

// JS `Ls(a,b,c,d,e,f,g)`: |a|<=b → project (e = d - a*line), in-range vs
// (f,g) or near an endpoint. Writes e whenever |a|<=b, even on range
// failure (X8 dirt — harmless: X8/o$ is only read on success, and every
// success path below writes it, so per-call zeroing == per-W1a zeroing).
// [probe] the collider call currently being evaluated (`[capgeom]`/`[incap]`
// lines carry it, so one call's four checks can be paired with its verdict).
static int g_capcall = 0;

bool in_capsule(float a, float b, const Line2& l, const Vec3& d, Vec3& e,
                const Vec3& f, const Vec3& g) {
    // [probe] `SF2_TRACE_CAPGEOM=1`: the internals of the endpoint-vs-capsule
    // test, so a check that returns false while |a| <= b is visible with the
    // projection and both endpoint distances.
    static const bool trace_capgeom = std::getenv("SF2_TRACE_CAPGEOM") != nullptr;
    if (trace_capgeom) {
        const bool within = std::fabs(a) <= b;
        const float px = d.x - a * l.a;
        const float py = d.y - a * l.b;
        const bool rx = in_range(px, f.x, g.x) || in_range(px, g.x, f.x);
        const bool ry = in_range(py, f.y, g.y) || in_range(py, g.y, f.y);
        std::fprintf(stderr,
                     "[incap] seq=%d a=%+.4f b=%.4f within=%d proj=(%.3f,%.3f) "
                     "rx=%d ry=%d dF2=%.4f dG2=%.4f b2=%.4f\n",
                     g_capcall, static_cast<double>(a), static_cast<double>(b),
                     within ? 1 : 0, static_cast<double>(px),
                     static_cast<double>(py), rx ? 1 : 0, ry ? 1 : 0,
                     static_cast<double>(sq(d.x - f.x) + sq(d.y - f.y)),
                     static_cast<double>(sq(d.x - g.x) + sq(d.y - g.y)),
                     static_cast<double>(b * b));
    }
    if (std::fabs(a) <= b) {
        e.x = d.x - a * l.a;
        e.y = d.y - a * l.b;
        e.z = 0.0f;
        // [FIX collider] The y test repeated the FIRST disjunct instead of
        // trying the reversed order: `in_range(e.y, f.y, g.y) ||
        // in_range(e.y, f.y, g.y)`. `in_range(a,b,c)` is `a>=b && a<=c`, so when
        // the attacker's raw span goes DOWNWARD in y (`f.y > g.y`, i.e. the
        // usual overhead swing) the test is false for every value and the
        // projection-inside-segment case never returns true - the port then
        // falls through to the endpoint distance and reports NO-OVERLAP for a
        // pair whose boxes plainly overlap. Measured: `KnivesDoubleSlash` vs
        // `EHead` at radii sum 14 with the projection inside the segment yielded
        // false, delaying the hit by one frame.
        if ((in_range(e.x, f.x, g.x) || in_range(e.x, g.x, f.x)) &&
            (in_range(e.y, f.y, g.y) || in_range(e.y, g.y, f.y))) {
            return true;
        }
        return sq(d.x - f.x) + sq(d.y - f.y) <= b * b ||
               sq(d.x - g.x) + sq(d.y - g.y) <= b * b;
    }
    return false;
}

}  // namespace

// JS `Bz(a,b,c,d,e,f,g,h,k,l)` verbatim roles (L12):
// (a,b)=target insets (Ula/Pda), c=target gb, (d,e)=attacker insets,
// f=attacker gb, g=W8 (n$), h=X8 (o$), k=attacker Eda, l=target Eda.
// `c+=f` is the RADII SUM (margins are build-time insets, never radius).
// Lines come from the RAW spans (`Vy(dw,Zs.ma,Eda)`); the test points
// come from the insets.
bool capsule_capsule_overlap(const HitCapsule& atk, const HitCapsule& tgt,
                             CapsuleHit& out) {
    Vec3 a = tgt.p1, b = tgt.p2;
    Vec3 d = atk.p1, e = atk.p2;
    float c = tgt.radius + atk.radius;
    ++g_capcall;  // [probe] pairs the `[capgeom]`/`[incap]` lines of this call
    Vec3 w8{}, x8{};  // W8/X8 zeroed per call (W1a-equivalent, see above)
    out.hit = false;
    out.kd_null = false;
    if (f2(c)) {
        if (seg_seg_hit(d, e, a, b, w8)) {
            x8 = w8;
            out.n = w8;
            out.o = x8;
            out.point = w8;
            out.hit = true;
            return true;
        }
        return false;
    }
    Line2 l = line_of(atk.r1, atk.r2);  // attacker Eda (raw span)
    Line2 k = line_of(tgt.r1, tgt.r2);  // target Eda (raw span)
    const float n = l.a * a.x + l.b * a.y + l.c;
    const float f2v = l.a * b.x + l.b * b.y + l.c;
    // Both target endpoints on the same side beyond the radii -> no hit.
    if (n * f2v >= 0 && c < std::fabs(n) && c < std::fabs(f2v)) return false;

    const float q = k.a * d.x + k.b * d.y + k.c;
    const float r = k.a * e.x + k.b * e.y + k.c;
    if (q * r >= 0 && c < std::fabs(q) && c < std::fabs(r)) return false;

    if (q * r < 0 && n * f2v < 0) {
        // Segments cross: contact on the attacker segment.
        const float t = q / (q - r);
        w8 = d + (e - d) * t;
        x8 = w8;
        out.n = w8;
        out.o = x8;
        out.point = w8;
        out.hit = true;
        return true;
    }

    // Endpoint-vs-capsule checks (JS `Bz` L13): the JS roles are
    // (a,b)=ATTACKER insets, (d,e)=DEFENDER insets, so JS case1 tests the
    // attacker p1 against the DEFENDER segment (`Ls(n)` with n = atk.p1's
    // signed distance to the defender line = this function's `q`), case2
    // the attacker p2 (`r`), case3 the defender p1 against the attacker
    // segment (`n`), case4 the defender p2 (`f2v`). `o$` (the impulse
    // anchor): cases 1-2 keep the Ls PROJECTION; cases 3-4 overwrite it with
    // the tested point itself (`h.x=d.x` / `h.x=e.x`). The port previously
    // checked its c1 (=JS case3) first with the projection as o$, inverting
    // both priority and anchor (measured at ai-attack nat273: JS split
    // b=0.220 from the case1 projection, port b=0.415 from its case1
    // projection - toe impulse -626 vs -470).
    Vec3 o1 = x8, o2 = x8, o3 = x8, o4 = x8;
    const bool c1 = in_capsule(q, c, k, d, o1, a, b);       // JS case1: atk p1 vs defender seg
    const bool c2 = in_capsule(r, c, k, e, o2, a, b);       // JS case2: atk p2 vs defender seg
    const bool c3 = in_capsule(n, c, l, a, o3, d, e);       // JS case3: tgt p1 vs attacker seg
    const bool c4 = in_capsule(f2v, c, l, b, o4, d, e);     // JS case4: tgt p2 vs attacker seg
    // [probe] `SF2_TRACE_CAPGEOM=1`: the four endpoint-vs-capsule outcomes with
    // their operands. A pair whose segment distance is inside the radii sum but
    // whose four checks all fail is a false negative in the predicate.
    if (std::getenv("SF2_TRACE_CAPGEOM") != nullptr) {
        // Re-evaluate the second check in isolation: if this returns true while
        // `c2` above is false, the two calls disagree on identical arguments.
        Vec3 seq = x8;
        const bool again = in_capsule(f2v, c, l, b, seq, d, e);
        std::fprintf(stderr,
                     "[capgeom] seq=%d atk=%s tgt=%s c=%.4f n=%+.4f f2=%+.4f q=%+.4f "
                     "r=%+.4f c1=%d c2=%d c3=%d c4=%d again=%d\n",
                     g_capcall, atk.name.c_str(), tgt.name.c_str(),
                     static_cast<double>(c), static_cast<double>(n),
                     static_cast<double>(f2v), static_cast<double>(q),
                     static_cast<double>(r), c1 ? 1 : 0, c2 ? 1 : 0, c3 ? 1 : 0,
                     c4 ? 1 : 0, again ? 1 : 0);
    }
    if (c1) {
        out.n = d; out.o = o1; out.point = d; out.hit = true; return true;
    }
    if (c2) {
        out.n = e; out.o = o2; out.point = e; out.hit = true; return true;
    }
    if (c3) {
        out.n = a; out.o = a; out.point = a; out.hit = true; return true;
    }
    if (c4) {
        out.n = b; out.o = b; out.point = b; out.hit = true; return true;
    }
    return false;
}

void BodyState::build(const Model& model, const std::vector<float>& pose_xy,
                       float wall, float width_minus_wall,
                       const Model* foe_model,
                       const std::vector<float>* foe_pose_xy) {
    capsules.clear();
    // Node masses from the XML Mass attr (JS `Vc.weight` = Mass).
    node_mass.assign(model.bones.size(), 1.0f);
    for (std::size_t i = 0; i < model.bones.size(); ++i) {
        node_mass[i] = model.bones[i].mass;
    }
    for (const EdgeDef& edge : model.edges) {
        // Endpoint resolution per-label via `wBa` (WEA_STATIC §3): own
        // model first, foe model fallback (enemy-bone feed). A foe-side
        // endpoint samples the FOE pose; masses come from the foe model.
        const int i1 = model.bone_by_name(edge.end1);
        const int i2 = model.bone_by_name(edge.end2);
        const bool foe1 = i1 < 0 && foe_model != nullptr;
        const bool foe2 = i2 < 0 && foe_model != nullptr;
        const int r1 = foe1 ? foe_model->bone_by_name(edge.end1) : i1;
        const int r2 = foe2 ? foe_model->bone_by_name(edge.end2) : i2;
        if (r1 < 0 || r2 < 0) continue;
        const std::vector<float>& pose1 = (foe1 && foe_pose_xy != nullptr) ? *foe_pose_xy : pose_xy;
        const std::vector<float>& pose2 = (foe2 && foe_pose_xy != nullptr) ? *foe_pose_xy : pose_xy;
        const std::size_t u1 = static_cast<std::size_t>(r1);
        const std::size_t u2 = static_cast<std::size_t>(r2);
        if (pose1.size() < u1 * 2 + 2 || pose2.size() < u2 * 2 + 2) continue;
        HitCapsule cap;
        cap.name = edge.name;
        cap.end1 = edge.end1;
        cap.end2 = edge.end2;
        cap.rest_length = edge.length;
        cap.r1 = {pose1[u1 * 2], pose1[u1 * 2 + 1], 0.0f};
        cap.r2 = {pose2[u2 * 2], pose2[u2 * 2 + 1], 0.0f};
        // Inset endpoints (Lnb L791-793): Ula=lerp($Fa), Pda=lerp(1-aGa).
        // Radius is gb ONLY (margins never add — REVIEW A).
        cap.p1 = cap.r1 + (cap.r2 - cap.r1) * edge.margin1;
        cap.p2 = cap.r1 + (cap.r2 - cap.r1) * (1.0f - edge.margin2);
        cap.radius = edge.radius;
        // Margins scan telemetry (REVIEW A: shipped margins expected 0 —
        // nonzero would change hit shapes vs the old inflated radii).
        static bool margins_logged = false;
        if (!margins_logged &&
            (edge.margin1 != 0.0f || edge.margin2 != 0.0f)) {
            margins_logged = true;
            std::fprintf(stderr, "[phys] nonzero capsule margins: %s (%g,%g)\n",
                         edge.name.c_str(), (double)edge.margin1,
                         (double)edge.margin2);
        }
        cap.margin1 = edge.margin1;
        cap.margin2 = edge.margin2;
        cap.collidable = edge.collisible;  // JS `yu.vZ`
        cap.body_part = edge.body_part;
        cap.defense = edge.defense;
        cap.weight1 = (foe1 ? foe_model->bones[u1].mass : node_mass[u1]);
        cap.weight2 = (foe2 ? foe_model->bones[u2].mass : node_mass[u2]);
        // JS `Bl.strike` endpoint gates: MG = Fixed (`Vc.MG`; cleared for
        // `Weak="1"` nodes by `V_a()` -> `kla(false)`), NG = MG || !nh
        // (`nh` false for MacroNodes, `Fl` ctor `QMa(1)`).
        const Bone& b1 = foe1 ? foe_model->bones[u1] : model.bones[u1];
        const Bone& b2 = foe2 ? foe_model->bones[u2] : model.bones[u2];
        cap.mg1 = b1.fixed;
        cap.mg2 = b2.fixed;
        cap.ng1 = b1.fixed || b1.is_macro;
        cap.ng2 = b2.fixed || b2.is_macro;
        capsules.push_back(std::move(cap));
    }
    wall_min = wall;
    wall_max = width_minus_wall;
}

float BodyState::clamp_to_bounds() {
    float max_dx = 0.0f;
    for (HitCapsule& cap : capsules) {
        for (Vec3* p : {&cap.p1, &cap.p2}) {
            if (p->x < wall_min) {
                const float d = wall_min - p->x;
                p->x = wall_min;
                max_dx = std::max(max_dx, d);
            } else if (p->x > wall_max) {
                const float d = p->x - wall_max;
                p->x = wall_max;
                max_dx = std::max(max_dx, d);
            }
            if (p->y < 0.0f) p->y = 0.0f;  // floor (JS `fha`: y >= 0)
        }
    }
    return max_dx;
}

const HitCapsule* BodyState::by_name(const std::string& name) const {
    for (const HitCapsule& c : capsules) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

float fha_body(float& x, float& y, float& z, float px, float pz,
               bool collisible, float wall_min, float wall_max, float friction,
               float floor_y) {
    const float x_before = x;
    // JS `Al.fha` L582: `b=a.ma; b.y>=0 && this.P6a(a)` — the response runs
    // only for a body at/below the floor plane.
    if (y >= floor_y) {
        // JS `Al.P6a` L582: revert to the previous position, snap y to the
        // floor, then re-advance along the frame's horizontal delta minus the
        // friction distance `a.y*bQa` (the depth below the floor). A body that
        // is only touching the floor keeps its horizontal motion (`f ~ 0`); a
        // deeply penetrating one is stopped. This is what keeps a body at the
        // wall/floor instead of letting the plain clamp teleport it.
        if (collisible && wall_min != wall_max) {
            const float dx = x - px;
            const float dz = z - pz;
            const float e = dx * dx + dz * dz;         // `c*c+d*d`
            float f = (y - floor_y) * friction;        // `a.y*this.bQa`
            x = px;                                    // `a.x=b.x`
            y = floor_y;                               // `a.y=0`
            z = pz;                                    // `a.z=b.z`
            if (f * f < e) {
                f = 1.0f - f / std::sqrt(e);
                x += dx * f;                           // `a.x+=c*f`
                z += dz * f;                           // `a.z+=d*f`
            }
        }
    }
    // JS `Al.fha` L582 tail: `this.NO!=this.MO && (b.x<this.NO ? b.x=this.NO
    // : this.MO<b.x && (b.x=this.MO))`.
    if (wall_min != wall_max) {
        if (x < wall_min) x = wall_min;
        else if (x > wall_max) x = wall_max;
    }
    return x - x_before;
}

float apply_impulse(const HitCapsule& hit_cap, const CapsuleHit& hit,
                    Vec3 impulse, float fighter_x, float wall,
                    float width_minus_wall, ImpulseResult& out) {
    out.impulse = impulse;
    out.node1_vec = Vec3{};
    out.node2_vec = Vec3{};
    out.node1_disp = 0.0f;
    out.node2_disp = 0.0f;
    out.clamped_dx = 0.0f;

    // JS `Bl.strike` (L582): `h=a.iU; k=a.pQ; l=|pQ-iU|` — `yu.iU`/`yu.pQ`
    // ALIAS the endpoint nodes' live `ma` objects (`yu` ctor L33527/L33529:
    // `this.iU=a.ma`, `this.pQ=b.ma`; never re-assigned), so `l` is the
    // CURRENT span `|Zs.ma - sx.ma|`, NOT the static rest `yu.length`.
    // Then `b = l < dist ? 1 : dist / l` with `dist = |nJa - sx.ma|` (`k=d.ma`
    // = the RAW first endpoint; `nJa` is `o$`, NOT `n$` — REVIEW A MED fix).
    const Vec3 span_v = hit_cap.r2 - hit_cap.r1;
    const float span = std::sqrt(span_v.dot(span_v));
    const Vec3 to_hit = hit.o - hit_cap.r1;
    const float dist = std::sqrt(to_hit.dot(to_hit));
    float b = (span < 1e-6f || dist >= span) ? 1.0f : dist / span;

    // Node displacement, full vector: d * (1-b)/w1 on node1, d * b/w2 on
    // node2 (`a.sx.XA(l)` / `a.Zs.XA(c)` — x, y AND z move).
    // JS `Bl.strike` (L588) gate: `if(!d.MG||!e.MG){ ... }` — at least one
    // endpoint must be non-fixed for the impulse block to run at all, and
    // each endpoint is displaced only when its own `NG` is false. A released
    // `Weak="1"` node has MG=false (V_a) and NG=false, so it now receives the
    // impulse; normal dynamic endpoints were already MG=false/NG=false.
    const float w1 = hit_cap.weight1 > 0.0f ? hit_cap.weight1 : 1.0f;
    const float w2 = hit_cap.weight2 > 0.0f ? hit_cap.weight2 : 1.0f;
    if (!hit_cap.mg1 || !hit_cap.mg2) {
        if (!hit_cap.ng1) out.node1_vec = impulse * ((1.0f - b) / w1);
        if (!hit_cap.ng2) out.node2_vec = impulse * (b / w2);
    }
    out.node1_disp = out.node1_vec.x;
    out.node2_disp = out.node2_vec.x;
    out.split_b = b;
    out.weight1 = w1;
    out.weight2 = w2;

    // JS `Dl.v6` @293501: `Eu = (1/VR) * Σ(node.ma * node.weight)` over ALL
    // bodies (`VR` = Σ weight). The strike moves only the two endpoint nodes,
    // so their strike-induced contribution to the COM delta is the
    // MASS-WEIGHTED mean of their displacements: (w1*d1 + w2*d2)/(w1+w2).
    // The old plain average `(d1+d2)/2` was unweighted and ignored the NG
    // gate (a skipped endpoint's d is zero) — it is what the demo moved.
    const float wsum = w1 + w2;
    const Vec3 com_delta =
        wsum > 0.0f
            ? (out.node1_vec * w1 + out.node2_vec * w2) * (1.0f / wsum)
            : Vec3{};
    float new_x = fighter_x + com_delta.x;

    // Bounds clamp (JS `Al.fha` L582): x in [wall, width-wall].
    if (new_x < wall) {
        out.clamped_dx = wall - new_x;
        new_x = wall;
    } else if (new_x > width_minus_wall) {
        out.clamped_dx = new_x - width_minus_wall;
        new_x = width_minus_wall;
    }
    return new_x;
}

}  // namespace sf2::scene
