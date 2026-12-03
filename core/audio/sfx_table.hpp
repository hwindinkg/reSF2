#pragma once

// Table-driven SFX mapping — the native equivalent of the JS `ta.WBa()`
// name -> asset-id table (sf2.502f0946.js L1264-1274).
//
// JS cites:
//   - `ta.ak(name, looped)` (L1264): `a = ta.WBa(name); if (a != null)
//     L.K.$f.play(a, looped)` — the single "play sound by id" point. A name
//     ABSENT from `ta.WBa` plays NOTHING. The third argument callers pass
//     (`wd.dwb` L519 `ta.ak(a.name, a.ceb, a.volume)`) is ignored — `ak`
//     takes only (name, looped), so `<Sound Volume=..>` never reaches the
//     mixer (`fm.volume` L735 is parsed and unused).
//   - `ta.WBa()` (L1265-1274) builds ONE table: 154 `snd_*` names -> the
//     bundled asset ids (`snd_armor`=65558 ... `snd_win`=65703). The native
//     port plays wav stems, so each row also resolves to a file: the stem is
//     the name minus the `snd_` prefix (`snd_hit1` -> `hit1.wav`), which is
//     exactly how `assets/sounds/` was extracted.
//   - Combat triggers: `wd.dwb` (L519 Sound -> `ta.ak(a.name, a.ceb, ...)`),
//     `wd.fwb` (L519 RandomSound -> `ta.ak(a.ab())`), `wd.ewb` (L519
//     StopSound -> `ta.Jwb(a.name)`).
//   - UI ids L1277 (`rb`): `um()`/`iJa()`/`PS()`/`U3()`/`QS()`/`Xkb()`/
//     `Wkb()` -> `snd_click_1`/`snd_click_2`/`snd_focus_1`/`snd_buy`/
//     `snd_upgrade`/`snd_learn`/`snd_gong`.
//
// PRUNED (were invented rows with no JS id AND no JS trigger):
//   `hit`, `jump`, `step` (played by the removed fabricated triggers in
//   `fight.cpp`) and `voice_hit` (no caller at all). Their stems
//   `f_pl_hit1..3` / `m_pl_hit1,3,4` / `m_pl_death` / `coin_hit1..3` are
//   APK-only wavs with NO `ta.WBa` id — `snd_f_pl_hit*` and `snd_m_pl_hit1/3/4`
//   are absent from the JS table, and searches of moves.xml for those names
//   return 0 hits. They stay on disk (unreferenced) but resolve to nothing.
//   The real ids in that family — `snd_m_pl_hit2` (65657), `snd_f_pl_death`
//   (65587), `snd_f_cough` (65580), `snd_m_cough` (65656) — are all rows of
//   the table below, so any authored `<Sound>` naming them now plays.
//
// NAMES IN moves.xml THAT RESOLVE TO NOTHING (JS-identical silence — the
// shipped data references names `ta.WBa` does not carry, so the real game
// plays nothing either; reported, never faked):
//   - the PACK voices/impacts `<Sound PackName="CLANS|ZONE_*">`:
//     `snd_low_pl_attack1..6`, `snd_low_pl_jump1..3`, `snd_low_pl_hit2`,
//     `snd_low_cough`, `snd_midsphere_*`, `snd_bigsphere_end`,
//     `snd_magic_ice_cloud`, `snd_gust_whoosh_*`,
//     `snd_arcane_attack`, `snd_rats_*`, `snd_hoaxen_cast`,
//     `snd_hoaxen_tentacle_hit1..3`, `snd_perk_hunger_claws`,
//     `snd_magic_dragon`, `snd_blade_fury`, `snd_rayshot*`,
//     `snd_electric_hit`, `snd_magic_nrtyu_scythe_1`, `snd_bone_boss_soul`,
//     `snd_energy_burst`, `snd_saturn_blaster_shot`, `snd_knife_reveal`,
//     `snd_knife_stroke`, `snd_electric_release`, `snd_shadow_grasp`,
//     `snd_time_shift`, `snd_ability_root_start`, `snd_cleric_bottle`.
//     `fm.parse` (L735) reads `PackName` into `ES` and `ta.ak` NEVER consults
//     it, so pack sounds are silent through this path.
//   - the case typo `snd_Roots_start` / `snd_Roots_end`: `ta.WBa` registers
//     `snd_roots_start`/`snd_roots_end` (65559/65658 are `blizzard_*`/... —
//     the ids ARE lowercase) while moves.xml spells them with a capital R,
//     so `WBa("snd_Roots_start")` returns null. The stems on disk kept the
//     capital (`Roots_start.wav`) — reproduced 1:1 below.
//
// `volume`/`voices` are GONE: the JS `ta.ak` carries neither and `Ss.play`
// starts one output per call at the sample's own gain (see `SfxGroup`).

#include <cstddef>

namespace sf2::audio {

// Tiny `strcmp`-free string equality (keeps this header dependency-free).
constexpr bool eq(const char* a, const char* b) {
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

// One JS sound id (`ta.WBa` L1265-1274).
// [1:1] The JS carries NO per-cue gain and NO stacked copies: `ta.ak(a,b)`
// (L41125-31) has only the name + loop flag and `Ss.play` (L77417-21) starts
// ONE output per call at the sample's own gain. The old `volume`/`voices`
// columns were native mixing inventions and are gone.
struct SfxGroup {
    const char* event;  // the JS `snd_*` id name (`ta.WBa` key) — play(name)
};

// The full `ta.WBa` id table (154 rows, L1265-1274), in the JS source order.
inline const SfxGroup* sfx_groups(std::size_t& count) {
    static constexpr SfxGroup kGroups[] = {
        {"snd_armor"}, {"snd_bodyfall1"}, {"snd_bodyfall3"}, {"snd_buy"},
        {"snd_click_1"}, {"snd_click_2"}, {"snd_coin_hit4"}, {"snd_disk"},
        {"snd_f_pl_attack1"}, {"snd_f_pl_attack2"}, {"snd_f_pl_attack3"}, {"snd_f_pl_attack4"},
        {"snd_f_pl_attack5"}, {"snd_f_pl_attack6"}, {"snd_f_pl_death"}, {"snd_f_pl_jump1"},
        {"snd_f_pl_jump2"}, {"snd_f_pl_jump3"}, {"snd_focus_1"}, {"snd_gong"},
        {"snd_hit1"}, {"snd_hit2"}, {"snd_hit3"}, {"snd_hit4"},
        {"snd_hit5"}, {"snd_hit6"}, {"snd_knife"}, {"snd_learn"},
        {"snd_m_pl_attack1"}, {"snd_m_pl_attack2"}, {"snd_m_pl_attack3"}, {"snd_m_pl_attack4"},
        {"snd_m_pl_attack5"}, {"snd_m_pl_attack6"}, {"snd_m_pl_jump1"}, {"snd_m_pl_jump2"},
        {"snd_m_pl_jump3"}, {"snd_shopshuriken"}, {"snd_shopshurikencatch"}, {"snd_shuriken_fly"},
        {"snd_smoke_bomb"}, {"snd_super_hit1"}, {"snd_swish_sword1"}, {"snd_swish_sword2"},
        {"snd_swish_sword3"}, {"snd_swish1"}, {"snd_swish2"}, {"snd_swish3"},
        {"snd_swish4"}, {"snd_swish5"}, {"snd_swish6"}, {"snd_swish7"},
        {"snd_throwing"}, {"snd_upgrade"}, {"snd_wall3"}, {"snd_win"},
        {"snd_blizzard_hit"}, {"snd_magic_bomb_end"}, {"snd_magic_acid_cloud"}, {"snd_magic_asteroid_end"},
        {"snd_magic_asteroid_start"}, {"snd_magic_asteroid"}, {"snd_magic_bomb_middle"}, {"snd_magic_bomb_start"},
        {"snd_magic_deathray"}, {"snd_magic_energyball_end"}, {"snd_magic_energyball_middle"}, {"snd_magic_energyball_start"},
        {"snd_magic_fire_splash_end"}, {"snd_magic_fire_splash_middle1"}, {"snd_magic_fire_splash_middle2"}, {"snd_magic_fire_splash_middle3"},
        {"snd_magic_fire_splash_start"}, {"snd_magic_fireball_end"}, {"snd_magic_fireball_middle"}, {"snd_magic_fireball_start"},
        {"snd_magic_firepillar_end"}, {"snd_magic_firepillar_start"}, {"snd_magic_ice_ball_end"}, {"snd_magic_ice_ball_start"},
        {"snd_magic_ice_pins_end"}, {"snd_magic_ice_pins_middle"}, {"snd_magic_ice_pins_start"}, {"snd_magic_lightningarrow_end"},
        {"snd_magic_lightningarrow_middle"}, {"snd_magic_lightningarrow_start"}, {"snd_magic_massbomb_end"}, {"snd_magic_massbomb_middle"},
        {"snd_magic_massbomb_middle2"}, {"snd_magic_massbomb_start"}, {"snd_magic_mind_throw_hit"}, {"snd_magic_mind_throw_start"},
        {"snd_magic_saw_long"}, {"snd_magic_water_ball_end"}, {"snd_magic_water_ball_start"}, {"snd_magic_wave_end"},
        {"snd_magic_wave_start"}, {"snd_blizzard_1"}, {"snd_blizzard_2"}, {"snd_blizzard_3"},
        {"snd_bow_fast"}, {"snd_bow_long"}, {"snd_bucher_jump_new"}, {"snd_bucher_touchdown"},
        {"snd_composite_sword_heavy_slash1"}, {"snd_composite_sword_heavy_slash2"}, {"snd_composite_sword_heavy_slash3"}, {"snd_composite_sword_stance"},
        {"snd_composite_sword_whip"}, {"snd_earthquake"}, {"snd_f_cough"}, {"snd_harpoon_shoot"},
        {"snd_hermit_lightning"}, {"snd_hermit_lightning2"}, {"snd_hermit_storm_idle"}, {"snd_hermit_storm_start"},
        {"snd_m_cough"}, {"snd_m_pl_hit2"}, {"snd_musket_shot_1"}, {"snd_musket_shot_2"},
        {"snd_roots_end"}, {"snd_roots_start"}, {"snd_sawblade_1"}, {"snd_sawblade_2"},
        {"snd_sawblade_3"}, {"snd_sawblade_long"}, {"snd_shoker2"}, {"snd_smallsphere_middle"},
        {"snd_smallsphere_start"}, {"snd_spin1"}, {"snd_spin2"}, {"snd_super_hit2"},
        {"snd_sword_pierce"}, {"snd_titan_attack1"}, {"snd_titan_attack2"}, {"snd_titan_attack3"},
        {"snd_titan_attack4"}, {"snd_titan_death"}, {"snd_titan_hit1"}, {"snd_titan_hit2"},
        {"snd_titan_hit3"}, {"snd_titan_hit4"}, {"snd_titan_laugh"}, {"snd_titan_loose"},
        {"snd_titan_swish1"}, {"snd_titan_swish2"}, {"snd_titan_swish3"}, {"snd_titan_swish4"},
        {"snd_titan_throw_hit"}, {"snd_wasp_fly_end"}, {"snd_wasp_fly_mid"}, {"snd_wasp_fly_start"},
        {"snd_widow_teleport_end"}, {"snd_widow_teleport_start"},
    };
    count = sizeof(kGroups) / sizeof(kGroups[0]);
    return kGroups;
}

// Is `js_name` one of the 154 `ta.WBa` ids?
inline bool sfx_is_js_id(const char* js_name) {
    if (js_name == nullptr || *js_name == '\0') return false;
    std::size_t n = 0;
    const SfxGroup* g = sfx_groups(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (eq(js_name, g[i].event)) return true;
    }
    return false;
}

// The `ta.WBa()` + "which wav" resolution: a JS `snd_*` name -> the wav stem
// under the sfx dir, or nullptr when NOTHING may play. nullptr covers
// "not a `ta.WBa` id" (the JS `WBa` miss — the 15 pack `snd_low_*` voices and
// the `snd_Roots_*` case typo). EVERY `ta.WBa` id has a real bank sub-sound:
// the web bank `sounds_{a,b}.*.ogg` each carry a trailing pack blob that names
// every sub-sound and its [min,max] window in ms. `oy.vza` (L1229287) reads a
// 7-byte trailer (`d = b[c-7]|b[c-6]<<8|b[c-5]<<16`, `e = a.slice(c-(d+7),
// c-7)`), `Nk.e3` (L1241237) parses each entry as
// `ie()=nameLen, chars, ie()=id, z4()=min, z4()=max`, `Ss.kWa` (L1236904)
// does `c.id += 65535` on every entry, and `Tc.split` (L1234609) slices the
// decoded 44100 buffer at `[d/1E3*min|0, d/1E3*max|0]`. The 23-entry `sounds_a`
// blob yields ids 65535..65557 and the 146-entry `sounds_b` blob yields
// 65558..65703 — together exactly the 154 `ta.WBa` ids (verified: no WBa id is
// absent from the bank and every id matches). Every `assets/sounds/*.wav` is
// such a slice (22050 mono). The rows whose stem differs from `name - "snd_"`:
//   snd_click_1            = sounds_a [0,282]        -> click_1.wav
//   snd_click_2            = sounds_b [14284,14879]  -> click_2.wav
//   snd_focus_1            = sounds_b [25359,26110]  -> focus_1.wav
//   snd_smallsphere_middle = sounds_b [131514,132780]-> smallsphere_middle.wav
//   snd_smallsphere_start  = sounds_b [133029,134124]-> smallsphere_start.wav
inline const char* sfx_stem_for_js(const char* js_name) {
    if (!sfx_is_js_id(js_name)) return nullptr;
    // Three DISTINCT bank sub-sounds (`ta.WBa` pins snd_click_1=65535,
    // snd_click_2=65570, snd_focus_1=65579); the port once collapsed all
    // three onto click_1.wav.
    if (eq(js_name, "snd_click_1")) return "click_1";
    if (eq(js_name, "snd_click_2")) return "click_2";
    if (eq(js_name, "snd_focus_1")) return "focus_1";
    // Two stems were extracted with a capital R (`Roots_start.wav` /
    // `Roots_end.wav`) while the id table spells them lowercase.
    if (eq(js_name, "snd_roots_start")) return "Roots_start";
    if (eq(js_name, "snd_roots_end")) return "Roots_end";
    return js_name + 4;  // skip the "snd_" prefix
}

}  // namespace sf2::audio
