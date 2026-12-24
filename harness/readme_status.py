#!/usr/bin/env python3
"""Regenerate the README status block from LIVE measurements.

The README carries a generated block between

    <!-- STATUS:START -->
    ...
    <!-- STATUS:END -->

Everything inside is produced by this script: the readiness table (squares +
bars + percent), the oracle-divergence chart, the gate summary and the code
size. The only hand-written input is `SYSTEMS` below - the per-system check
list, whose FALSE entries are the real known gaps (each one is documented in
BUGS.md). That way the README can never claim more than the gates prove.

Sources:
  harness/gates.baseline.json  - every gate's expected metric (0 = pass)
  core/ app/                   - measured lines of code
  git                          - commit / tracked-file counts

Usage:
  python harness/readme_status.py           # rewrite README.md
  python harness/readme_status.py --check   # exit 1 if the block is stale
"""

from __future__ import annotations

import io
import json
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
README = ROOT / "README.md"
BASELINE = ROOT / "harness" / "gates.baseline.json"
START = "<!-- STATUS:START -->"
END = "<!-- STATUS:END -->"

SCENARIOS = ["challenge", "boss-lynx", "tournament", "survival", "dojo-demo",
             "dojo-move"]
TOTAL_LOCATIONS = 45            # stage locations in the shipped JS location table
EXTENDED_POSE_SCENARIO = "challenge-long"
EXTENDED_POSE_FRAMES = 1913     # aligned frames in the extended challenge window

# ---------------------------------------------------------------------------
# The hand-written part: per-system readiness checklist.
# (label, ok) - every `False` is a known, documented gap (see BUGS.md).
# ---------------------------------------------------------------------------
SYSTEMS: list[tuple[str, list[tuple[str, bool]]]] = [
    ("Assets & archives", [
        ("zstd containers and `*.b22c72ff.dat` archives", True),
        ("decoders/parsers verified by `asset-decoders` (baseline 0): WebP "
         "(arena+dojo) / indexed PNG (fight/ui) / DDS BC3 (3 item icons) "
         "exact vs Pillow (maxdiff 0; fixed DDS alpha bug 2026-12-23); KTX "
         "ASTC 5/5 samples vs texture2ddecoder max|d|<=1 on 5x4/8x6/8x8/12x12; "
         "BMFont 22/22 all-field hashes exact; atlas JSON 145/145 all-field "
         "hashes exact; synthetic DDS BC1/BC2/BC3 3/3 exact vs Pillow and "
         "KTX ETC1/ETC2/ETC2A8/ETC2A1 4/4 exact on visible RGB+alpha vs "
         "texture2ddecoder (ETC2A1 transparent RGB ignored per spec)", True),
        ("530 unique animation clips (566 archive entries = 530 unique + "
         "36 identical duplicates; dojo 36 entries overlap the 530 names)",
         True),
        ("29 moves.xml clip stems have no clip in EITHER shipped animation "
         "archive (3 base: `ranged_potion_throw_weapon`, `magic_empty`, "
         "`simple_idle_anim`; plus 26 CDN-pack/`_UNUSED_` stems) - JS and "
         "native both resolve no clip; external data blocker, not a port "
         "defect (docs/data-blockers.md; `anim_model_probe` 566 entries / "
         "530 unique)", False),
        ("moves.xml: 1048 `<Move>` parsed; 1030 active after JS `PackName` "
         "filter drops the 18 `_UNUSED_` moves", True),
        ("731 items / 108 battles / 14 tactics", True),
        ("UI + location atlases, sounds, music", True),
    ]),
    ("Rendering", [
        ("atlas pages, sprites, Sequention", True),
        ("skinned models (205 bones / 247 tris)", True),
        ("location layers (moon / bamboo / arena / autumn / dojo)", True),
        ("6 of 45 stage locations have NO OracleShell pixel gate (39 gated): "
         "`dojo` is covered only by state/pose/UI gates; the 5 Duel/Stranger "
         "locations (`sakura`, `pink_lake`, `heaven`, `snowy_peak`, "
         "`waterfall`) are only data-load audited by `scene_probe` (45/45 "
         "loaded), not visually verified; 3 referenced res dirs are absent "
         "on both sides (docs/coverage-limits.md)", False),
        ("moon disc matches the oracle (best shift 0,0; the disc differs "
         "by 1-7 luminance, 0 strong diffs in rows 140-290)", True),
    ]),
    ("Animation & physics", [
        ("clip sub-frames (`MidFrames`) and timing", True),
        ("ragdoll, cloth, walls, ring-out", True),
        ("hit reactions and the `GetUp` chain", True),
        ("dojo dummy: `diff:dojo-move`/`diff:dojo-demo` 0 (measured pre-ragdoll "
         "chain exact; f=1 -107.281 both)", True),
        ("pose/posevel/cam/sub gates: 0 over-tolerance frames on every scenario "
         "(measured 2026-12-14; tolerance policy in compare_pose.py)", True),
        ("cloth/chain divergence: FIXED the measured defect and bounded the rest.", True),
        ("pose/posevel baselines are 0 on every scenario (measured 2026-12-14; "
         "cloth/chain nodes within tolerance)", True),
        ("extended challenge window (`diff:challenge-long`): 0 divergences; "
         "history moved to BUGS.md (2026-12-20)", True),
        ("extended challenge window (`challenge-long`): diff/pose/posevel/cam/"
         "sub/ui/audio/posres gates all baseline 0 on 1913 frames (full run "
         "2026-12-21 OK)", True),
        ("Gc-pump RNG draw multiplicity is directly measured only on the "
         "standard window; `challenge-long` is covered by state diff 0 but "
         "has no standalone draw-multiplicity check (BUGS.md)", False),
        ("`sep_x` gated on ragdoll frames too (`sep_x_rag`: 0/700 over 0.05u "
         "tolerance on dojo-move)", True),
        ("pose/posevel coverage extended to every campaign scenario; all gates "
         "report 0 over-tolerance frames (measured 2026-12-14)", True),
        ("determinism pin: oracle `trace.js` reseeds `mulberry32(0xC0FFEE)` at "
         "the first live frame like the port (`shared_rng.hpp`)", True),
        ("audio gate: `audio:<scenario>` diffs one audio row per fight frame "
         "(0 on survival/titan-ladder/challenge; history in BUGS.md)", True),
        ("position gate: `posres:<scenario>` gates deviation from the constant "
         "per-scenario arena-origin offset (0/1 frames over 1.0u)", True),
        ("pose gate on BOSS_LYNX and campaign scenarios (0 over-tolerance "
         "frames measured 2026-12-14)", True),
        ("`sub`/`subn` play-buffer slots gated as `sub:<scenario>` after "
         "normalizing the 0-based vs 1-based slot encoding", True),
        ("`cov:<scenario>` gates state alignment (0 across all 8 scenarios); "
         "kusarigama pose compares relative to root", True),
        ("Titan bodyguards/ladder: fights 1-5 load `skyport`, fight 6 "
         "`neural_network`; roster scroll gated (`boss-roster-scroll`, "
         "`titan-roster-launch`; BUGS.md QA-347)", True),
        ("ranged children flight (shuriken/kunai/second knife) verified via "
         "ranged-probe rigs (wsolver clip-space placement)", True),
        ("boss ability child chains (HermitStorm, Shogun assistants, WaspFly) "
         "complete per authored events via wall-probe rigs", True),
        ("shop preview loop continuity gated (`shop-preview-loop`): loop "
         "restart matches authored discontinuity; TryOn-end snap is JS-inherent", True),
        ("state coverage: positions (`fighters.*.y`, `sep_x`) are compared on "
         "EVERY frame now, ragdoll frames included - the old skip (excused by a "
         "\"different quantities\" caveat) is gone and all 8 diff scenarios stay "
         "0, so the position parity holds through the ragdoll phases too", True),
        ("camera focus (`ql.dZa`) extrapolation fixed and `cam.*` gated 0 on "
         "all diff scenarios", True),
        ("camera start: the fight camera is initialized at the FIRST live frame "
         "(JS `ql` init) instead of during setup - its f=0 focus is now exactly "
         "the spawn midpoint (831.5,-101.5, delta 0.000) instead of 122.8 units "
         "low, and f=1 matches to 0.016", True),
        ("kusarigama: `diff:kusarigama` 0 after intro-plate `EndsStage=1` and "
         "collider y-range fixes", True),
        ("dojo dummy seat/pivot matches oracle (`diff:dojo-move`/`dojo-demo` 0)", True),
        ("dojo dummy cloth seeded from bind pose with measured -0.4 transient "
         "offset; settled chain matches (`diff:dojo-move` 0)", True),
        ("kusarigama: the rope IS a cloth chain and the port simulates it "
         "(11 Cloth nodes, mass 0.001; span settles 303 -> 140 px) and the "
         "blade mesh binds to the hand macros (`Weapon-Node1_1..4_1`) - "
         "measured via `--dump-model` + `SF2_TRACE_CHAIN` (QA-29.10 #4)", True),
        ("boss perks: shield scales damage 2^-1.6=0.3299 (`boss-shield`), "
         "invisibility stops draw (`boss-invis`), ability children measured", True),
        ("gravity points DOWN: the KO fall drops from y -250.8 to -7.5 "
         "(measured, `--kick-ko --dump-pose`); same sign as the JS", True),
    ]),
    ("Combat", [
        ("intervals, hit capsules, damage, block, shock", True),
        ("`end-stance-win` - the winner plays `Win_*`", True),
        ("`kick-ko`, `boss-hit-probe`, `disarm-ai`, `doublesweep`", True),
        ("`enemy-kit` / `equip-fight` - enemy and player weapons", True),
        ("player throw resolves (`--verify-place`: ThrowThroughTheBack, "
         "`Throwable` gate PASS) AND the victim is drawn on the thrower "
         "(x 812..946 vs the thrower 793..963)", True),
        ("mid-fight disarm drops the weapon and rebuilds the move list (gate `disarm-ai`: 1 drop, 0 foreign starts)", True),
    ]),
    ("AI", [
        ("`enemy-move-audit` - the enemy must attack", True),
        ("Random tactic: `diff:challenge` / `boss-lynx` / `tournament` = 0", True),
        ("Gc pump driven by fired events (`Gc.Tu` -> `Su.dea` -> `DK`)", True),
        ("Tabular/Survival: 0 divergences against the oracle (the 863 were "
         "the throw victim's absolute-align placement; diff:survival 0 now)", True),
        ("`fk=9` (throw evasion) and `fk=10` (block) DO fire: 16 IB firings "
         "with the gap held at 60 (`--evade-probe`, gate `evade-ib`) and 83 "
         "block decisions when the player attacks", True),
        ("Survival: one clean punch takes 6.2% of the enemy's HP (4 hits -> "
         "75% left) - no one-hit kill; gate `survival-hit`", True),
        ("ranged/magic: the `.dat` candidate pool is the SAME data both sides "
         "read (210 animations, 0 `*Player` entries; measured "
         "`SF2_TRACE_TACTIC`), so neither side can pick a cast - JS-exact "
         "(QA-29.10 #6)", True),
        ("boss ranged/magic/abilities: oracle trace picks 0 cast rows; child "
         "flight/chains measured via rigs (see Animation & physics)", True),
    ]),
    ("UI & screens", [
        ("fight HUD: bars, portraits, names, style meter", True),
        ("`ui-tour` 15/15, `fidelity-tour` 41/41", True),
        ("UI navigation is gated (`ui-tour`, `fidelity-tour` 41/41); targeted "
         "mask/ink/layout gates pass for pause title/icons (`ui-pause-overlay`), "
         "results rows/star layout (`ui-results-layout`), settings-dialog text "
         "in all 10 languages (`ui-settings-text` + `ui-lang-pixels`), shop "
         "detail title/stat (`ui-shop-detail-text`), map FIGHT/zone/right-panel "
         "texts (`ui-map-texts`), dojo nav rail collapsed+expanded "
         "(`ui-dojo-rail`), shared top-bar HUD digits/energy bar "
         "(`ui-hud-texts`), all-10-language Dojo hub HUD + localized nav "
         "rail (`ui-lang-dojo`), profile tab0/tab1 text+VIEW (`ui-profile-tabs`), "
         "profile Achievements row0 (`ui-profile-achiev`), shop Ranged/Magic "
         "item tabs (`ui-shop-tabs`), shop tab badge geometry (`ui-shop-badge`), "
         "controlled shop pack/new-item state (`ui-shop-pack-state`), shop "
         "discount stripe/label+price (`ui-shop-discount`), map Survival "
         "panel (`ui-map-survival`), and non-RU localized Map/Shop/Profile/"
         "Dialog/Moves screens (`ui-lang-map`, `ui-lang-shop`, `ui-lang-profile`, "
         "`ui-lang-dialog`, `ui-lang-moves`, en/de/fr/ja/ko); fixed a family of "
         "hardcoded px/100 text-scaling/layout bugs + added BMF kerning "
         "2026-12-23; still NO strict pixel parity for fight/full pause/results "
         "backgrounds, `ui-pixel-pairs` is only a coarse 10-screen 16x9 bound "
         "(worst 96.3, shop states differ; wrong-screen diffs 96-149) "
         "(docs/coverage-limits.md)", False),
        ("za rail open/close proven on every main screen incl. the JS "
         "`un` settings dialog over the host (`za-nav-verify` gate 5/5; the "
         "earlier 0/5 was fixed probe coordinates missing the expanded rail "
         "plus an invented Settings screen)", True),
        ("map, shop, profile, settings, dojo hub", True),
        ("results: OK + STORE plates match the oracle (RETRY is unreachable: "
         "`ca.Qvb` is never populated, so `Cob` L85802 is always false)", True),
        ("battle-over HP bars latch at the KO (`Br.IFa` L83648; the `NA` heal "
         "is not animated)", True),
        ("shop: TRY plate only on tabs 0-4/6 (`h\$a` L95320)", True),
        ("shop: TRY plate face matches the oracle's 48 px height "
         "(`shop_tab1`: 175..223, was 187..211)", True),
        ("shop: ruby purchase auto-upgrade (`Pa.gI` L51178-51199, probe "
         "`--ruby-upgrade-probe`)", True),
        ("shop: tab badges (`ss.getCounterValue` L94764 + `Eg.GU` + `Dg.lk`, "
         "probe `--shop-tab-badge-probe`)", True),
        ("shop: discount stripe (`ns.j5` L95673-95682, probe "
         "`--shop-discount-probe`)", True),
        ("shop: payment plate for RealMoneyItem rows (`Ne.Op` "
         "L93467-93488, probe `--shop-payment-probe`)", True),
        ("shop: price ink matches the oracle (35x23 vs 35x23 on `shop_tab1`)",
         True),
        ("results: `<Reward><Item>` drops are granted (probe: the save owns "
         "`drop_name_blueseal`)", True),
        ("map: FIGHT stays offered on a completed battle — JS-exact "
         "(`eJ()==1` -> `Sr`, `Cyb` shows `tj` unconditionally)", True),
        ("shop preview: the wide stance renders (figure 237 px vs the "
         "oracle's 223, feet 609 vs 610)", True),
        ("dialog captions render the inline `<image>` icons (rich text)", True),
        ("HUD energy tap fires `EnergyBarPress`; the green plus opens the "
        "shop RUBY tab", True),
        ("first-quest crystal grant: no such grant exists in the shipped "
         "quest data (`GiveCurrency Type=Bonus` only in facebook.xml 1/5 + a "
         "test quest)", True),
        ("dojo nav badges (`Mma`/`bM` L82543-82550, probe "
         "`--nav-badge-probe`: shop=1, profile=20)", True),
        ("dojo `max` / `unlimited_energy` widgets (L82709/L82605, probe "
         "`--za-widget-probe`)", True),
        ("Titan bodyguards: `jk` roster includes `FINAL_BATTLE_TITAN`, fight "
         "launches in `skyport`; gates `titan-roster-launch`, `boss-roster-scroll`", True),
        ("dojo bar fill clips the full-width sprite (`Uf.kB` L83275, probe "
         "`--za-energy-probe`: segment pitch preserved at Power=2)", True),
        ("profile Moves tab shows the `$r.Ku` per-hit damage breakdown of the "
         "selected row (gate `moves-damage-probe`)", True),
        ("profile Seals tab select (`gs.Cp` alpha split; gate `seal-probe`)",
         True),
        ("profile perk tree: a learned perk's row selects and shows its panel "
         "(gate `perk-probe`; the tree is save-driven, the probe learns "
         "`PERK_DOUBLE_SWEEP` into the snapshot save)", True),
        ("shop TryOn seat: returning from a weapon try-on lands on the SAME "
         "idle pose (phase-locked, `jump_idle=0.00` 6/6; gate "
         "`shop-preview-loop`); non-weapon try-ons return to their own shop "
         "screen (JS `Oa.aa` `Ex(null,6)`/`Za.ut()`), so the cross-screen "
         "seat is authored and not checked", True),
    ]),
    ("Quests & progress", [
        ("`quest-verify`, `quest-verify-buy`", True),
        ("`tutorial-chain-verify` (training -> shop -> map)", True),
        ("`tutorial-real-verify`, `dialog-verify`", True),
        ("37 `quest-oracle-*` gates cover Zone2-7 chains, bosses, final battle, "
         "hardmode, Denomination, Shroud, Cypher, Challenge, PremiumPack and loss "
         "paths against real OracleShell saves/dialogs", True),
        ("12 CDN-fetched quest files are absent in the shipped snapshot "
         "(`dynamic_discounts`, `promotions`, `offers_quests`, `premium_packs`, "
         "`china_quests`, `switch_quests`, `f2p_quests`, `cashback_quests`, "
         "`eclipse_quests`, `zone_3/4/5` core): native skip parity is verified "
         "(`quest-zones-probe` 14 absent files leave the loaded set unchanged, "
         "matching JS `L3` try/catch load); content remains unavailable "
         "offline (docs/data-blockers.md)", False),
        ("raid chain (`raid_quests`, `update_1_2_0_0`) is absent from the "
         "shipped snapshot; `RaidsSupport=0` JS/native source parity and skip "
         "behavior are verified; the raid content itself is unavailable offline "
         "(docs/data-blockers.md)", False),
    ]),
    ("Audio", [
        ("bus, voice pool (2 loops + 16 one-shots), de-dup", True),
        ("music/fades, settings clicks", True),
        ("no SFX while the scene is hidden on a round change (0 plays in "
         "the 129-frame hidden window F1939..F2067; 144 plays elsewhere)", True),
    ]),
    ("Save & input", [
        ("`save-fields-probe`, save round-trip", True),
        ("`input-tape` 172/172, 15-frame tap buffer", True),
        ("keyboard / gamepad / touch, rebinding", True),
    ]),
    ("Localization", [
        ("RU/EN, fighter names and the VS intro", True),
        ("`core/app/lang_table.hpp` verified by `lang-tables-probe`: 10/10 "
         "tables parse with JS Map.set last-wins duplicates (`dlgCNY24_Story_"
         "Sensei2` last value, 4870-4893 unique entries/table), cycle .8/1.2 + "
         "restart t9, EN fallback; settings-dialog initial-open ink/layout "
         "parity is gated for all 10 languages (`ui-lang-pixels`: title/4 "
         "rows/back bbox delta <=1 px, dil2 IoU min 0.861; `ui-settings-text` "
         "RU) and BMFont kerning is parsed/hashed (22/22 exact); the Dojo hub "
         "HUD + localized nav rail are gated in all 10 languages "
         "(`ui-lang-dojo`); en/de/fr/ja/ko Map, Shop, Profile (Achievements/"
         "Moves) and shop buy-confirm Dialog are ink/layout gated (`ui-lang-map`, "
         "`ui-lang-shop`, `ui-lang-profile`, `ui-lang-dialog`, "
         "`ui-lang-moves`); other "
         "localized screens/states remain pixel-ungated", False),
    ]),
    ("Harness & verification", [
        # `--full` is GREEN as of 2026-11-17: the one red gate was
        # `quest-verify-buy`, and its three roots are fixed (live plate centre in
        # the driver, `dialog_has_button()` now requires actions like JS `hab()`,
        # and the driver presses the map's FIGHT plate the Lynx beat locks input
        # to). Measured: 9 pass / 0 fail -> PASS, then `--full` exit 0 (844.4 s,
        # 758.6 s, 772.6 s on three consecutive trees). BUGS.md QA-112.40.
        ("`--full` exit 0 over all baselined gates (`harness/gates.baseline.json`)", True),
        ("oracle runner + `compare_state` / `compare_audio` / `ui_diff`", True),
        ("`--replay` drives one script on both sides", True),
        ("debug overlay 1-4 (AI/world/session + a perf panel with the FPS "
        "graph, CPU and the GPU pass time) and the `[perf]` log", True),
    ]),
    # The 2026-11-29 player run. Two items are MEASURED and closed; the rest are
    # open gaps the README must not hide (each has its BUGS.md QA-215 entry). A
    # `False` here is a known defect, not a "probably fine".
    ("Player reports (2026-11-29)", [
        ("clip-start root hold arms on the `off == 0` case: 19 / 19 of his "
         "`[clipjump]` frames arm (was 0 / 19). `diff:boss-lynx` / "
         "`diff:titan-ladder` / `diff:dojo-move` at baseline", True),
        ("silent, low-memory test runs: `SF2_NO_AUDIO=1` skips the device and "
         "the decoded voices; the event counters are untouched", True),
        ("survival waves: `round` no longer resets to 1 and the intro re-arms "
         "per wave - measured 217-frame phase 1 + `FIGHT!` + plate 1/2/3 "
         "(was: wave 2 stuck in phase 1 for the whole budget). Gate "
         "`survival-waves` 0 OK", True),
        ("shop preview: idle clip picked by JS lock selector (a Machete has no "
         "stance and is drawn again); TryOn X pin gone and leg step fixed", True),
        ("screen stack: Shop/Equipment declare `covers_below()` (the JS pops "
         "them; the port repainted 13-16 screens) - 78.3 / 91.1 ms -> 9.15 / "
         "9.20 ms per frame at 8 extra screens, depth-1 baseline 4.3-4.5 ms",
         True),
        ("save load cached and enchantment list repaired (51 MB file -> 7 KB; "
         "`--save-load-probe`: cold 1021.7 ms then 0.034 ms)", True),
        ("boss reward weapon: `Pa.bDa` equips granted item when level "
         "requirement is met; reward path writes the slot", True),
        ("stale throw / wall-jump latch fixed: both flags re-decided per move "
         "start (`walljump_abs_`; diff gates at baseline)", True),
        ("thrown weapon flight measured: rifle bbox moves 30u/frame for 1590u; "
         "BlasterBullet is anchored effect (BUGS.md QA-230)", True),
        ("map: bottom label quads are font glyphs; reward icon fixed to "
         "0.75*body_w (196.2 px); eclipse node and black pips match shipped art", True),
    ]),
]


# ---------------------------------------------------------------------------
# Per-FILE three-way classification (treemap + percentages, LOC-weighted).
#   verified - dedicated gate(s) measure this file's logic vs the oracle /
#              authored data at baseline 0 (logic matches the original
#              per the recorded evidence)
#   ported   - implemented and JS-audited, but no dedicated numeric gate
#              (or known bounded residuals - see the SYSTEMS gaps above)
#   missing  - known incomplete/absent vs the original (BUGS.md entry)
# Entries: (path, label, status, weight); weight 0 = measured LOC of path,
# path "" = pseudo-tile with the given weight (absent data, sized by the
# documented sibling/file measure in the comment).
# ---------------------------------------------------------------------------
def _quest_median_loc() -> float:
    import statistics
    files = list((ROOT / "reference/extracted/xml/res/quest_extensions")
                 .rglob("*.xml"))
    locs = []
    for p in files:
        try:
            locs.append(sum(1 for _ in io.open(p, encoding="utf-8",
                                               errors="replace")))
        except OSError:
            continue
    return float(statistics.median(locs)) if locs else 389.0


FILES: list[tuple[str, list[tuple[str, str, str, float]]]] = [
    ("Assets & archives", [
        ("core/data/anim_archive.cpp", "", "verified", 0),
        ("core/data/anim_archive.hpp", "", "verified", 0),
        ("core/data/atlas.cpp", "", "verified", 0),
        ("core/data/atlas.hpp", "", "ported", 0),
        ("core/data/codec.hpp", "", "ported", 0),
        ("core/data/dds.cpp", "", "verified", 0),
        ("core/data/font.cpp", "", "verified", 0),
        ("core/data/font.hpp", "", "ported", 0),
        ("core/data/ktx.cpp", "", "verified", 0),
        ("core/data/png.cpp", "", "verified", 0),
        ("core/data/sf2_envelope.hpp", "", "ported", 0),
        ("core/data/texture.cpp", "", "verified", 0),
        ("core/data/texture.hpp", "", "ported", 0),
        ("core/data/webp.cpp", "", "verified", 0),
        ("core/data/xml_archive.cpp", "", "verified", 0),
        ("core/data/xml_archive.hpp", "", "verified", 0),
        ("core/data/xml_doc.cpp", "", "verified", 0),
        ("core/data/xml_doc.hpp", "", "verified", 0),
        ("core/data/zstd_stream.cpp", "", "verified", 0),
        ("core/data/zstd_stream.hpp", "", "verified", 0),
        ("core/app/item_catalog.cpp", "", "verified", 0),
        ("core/app/item_catalog.hpp", "", "verified", 0),
        ("core/app/fight_assets.hpp", "", "ported", 0),
        # 3 clip stems absent from both shipped archives (BUGS: RootPotion/
        # Blackness data gap); sized as one average loader file.
        ("", "3 clip stems absent from archives", "missing", 600),
    ]),
    ("Rendering", [
        ("core/render/gl.cpp", "", "ported", 0),
        ("core/render/gl.hpp", "", "ported", 0),
        ("core/render/gl_types.hpp", "", "ported", 0),
        ("core/render/sprite_batch.cpp", "", "ported", 0),
        ("core/render/sprite_batch.hpp", "", "ported", 0),
        ("core/render/texture_gpu.cpp", "", "ported", 0),
        ("core/render/texture_gpu.hpp", "", "ported", 0),
        ("core/scene/renderer.cpp", "", "ported", 0),
        ("core/scene/renderer.hpp", "", "ported", 0),
        ("core/scene/sprite.cpp", "", "ported", 0),
        ("core/scene/sprite.hpp", "", "ported", 0),
        ("core/scene/location_scene.cpp", "", "ported", 0),
        ("core/scene/location_scene.hpp", "", "ported", 0),
        # 6 of 45 locations pixel-unverified (39 gated); sized as location_scene.cpp.
        ("", "6/45 locations pixel-unverified; 3 res dirs missing",
         "missing", 1375),
    ]),
    ("Animation & physics", [
        ("core/scene/fighter.cpp", "", "verified", 0),
        ("core/scene/fighter.hpp", "", "verified", 0),
        ("core/scene/physics.cpp", "", "verified", 0),
        ("core/scene/physics.hpp", "", "verified", 0),
        ("core/scene/move_def.cpp", "", "verified", 0),
        ("core/scene/move_def.hpp", "", "verified", 0),
        ("core/scene/conditions.cpp", "", "verified", 0),
        ("core/scene/conditions.hpp", "", "verified", 0),
        ("core/scene/model.cpp", "", "ported", 0),
        ("core/scene/model.hpp", "", "ported", 0),
        ("core/scene/node.hpp", "", "ported", 0),
        ("core/scene/shared_rng.hpp", "", "verified", 0),
        ("core/scene/achievement_session.hpp", "", "verified", 0),
    ]),
    ("Combat", [
        ("core/scene/fight.cpp", "", "verified", 0),
        ("core/scene/fight.hpp", "", "verified", 0),
        ("core/scene/damage.cpp", "", "verified", 0),
        ("core/scene/damage.hpp", "", "verified", 0),
        ("core/scene/effects.cpp", "", "verified", 0),
        ("core/scene/effects.hpp", "", "verified", 0),
        ("core/scene/magic_effects.cpp", "", "verified", 0),
        ("core/scene/magic_effects.hpp", "", "verified", 0),
        ("core/scene/trigger.hpp", "", "ported", 0),
        ("core/scene/perks.hpp", "", "ported", 0),
        ("core/scene/modes.hpp", "", "verified", 0),
        ("core/scene/fight_camera_sya.hpp", "", "verified", 0),
        ("core/scene/combat_decide.hpp", "", "ported", 0),
    ]),
    ("AI", [
        ("core/scene/ai.cpp", "", "ported", 0),
        ("core/scene/ai.hpp", "", "ported", 0),
        ("core/scene/ai_controller.cpp", "", "verified", 0),
    ]),
    ("UI & screens", [
        ("core/app/screens.cpp", "", "ported", 0),
        ("core/app/screens.hpp", "", "ported", 0),
        ("core/app/screen_manager.cpp", "", "ported", 0),
        ("core/app/screen_manager.hpp", "", "ported", 0),
        ("core/app/act_player.hpp", "", "ported", 0),
        ("core/app/quest_panel.hpp", "", "ported", 0),
        ("core/app/debug_overlay.hpp", "", "ported", 0),
    ]),
    ("Quests & progress", [
        ("core/app/quest_engine.cpp", "", "verified", 0),
        ("core/app/quest_engine.hpp", "", "ported", 0),
        # 12 CDN-fetched quest files absent offline; sized at the median
        # present quest_extension file (measured at generation).
        ("", "12 CDN quest files absent (offline)", "missing",
         12 * _quest_median_loc()),
        ("assets/quest_extensions/raid_quests.xml", "raid tree not loaded",
         "missing", 0),
    ]),
    ("Audio", [
        ("core/audio/audio.cpp", "", "ported", 0),
        ("core/audio/audio.hpp", "", "ported", 0),
        ("core/audio/sfx_table.hpp", "", "ported", 0),
        ("core/audio/special_regen.hpp", "", "ported", 0),
    ]),
    ("Save & input", [
        ("core/app/save_system.cpp", "", "verified", 0),
        ("core/app/save_system.hpp", "", "verified", 0),
        ("core/app/app.cpp", "", "ported", 0),
        ("core/app/app.hpp", "", "ported", 0),
        ("core/app/dev_flags.hpp", "", "ported", 0),
    ]),
    ("Localization", [
        ("core/app/lang_table.hpp", "", "verified", 0),
        ("", "non-settings localized text pixel diffs ungated", "missing", 121),
    ]),
    ("Harness & verification", [
        ("app/game/main.cpp", "", "verified", 0),
        ("harness/gates.py", "", "verified", 0),
        ("harness/verify_code.py", "", "ported", 0),
        ("harness/asset_parity.py", "", "ported", 0),
        ("harness/lang_pixel_parity.py", "", "ported", 0),
        ("harness/lang_dojo_parity.py", "", "ported", 0),
        ("app/ai_demo/main.cpp", "", "ported", 0),
        ("app/ai_golden/main.cpp", "", "ported", 0),
        ("app/anim_model_probe/main.cpp", "", "ported", 0),
        ("app/asset_explorer/main.cpp", "", "ported", 0),
        ("app/fight_controller_demo/main.cpp", "", "ported", 0),
        ("app/fight_demo/main.cpp", "", "ported", 0),
        ("app/fighter_probe/main.cpp", "", "ported", 0),
        ("app/move_demo/main.cpp", "", "ported", 0),
        ("app/move_probe/main.cpp", "", "ported", 0),
        ("app/scene_probe/main.cpp", "", "ported", 0),
        ("app/texture_probe/main.cpp", "", "ported", 0),
        ("harness/readme_status.py", "", "ported", 0),
        ("harness/readme_charts.py", "", "ported", 0),
        ("harness/restore_data.py", "", "ported", 0),
        ("harness/push.py", "", "ported", 0),
        ("harness/ai_diff.py", "", "ported", 0),
        ("harness/bar_elements.py", "", "ported", 0),
        ("harness/bar_size.py", "", "ported", 0),
        ("harness/clip_jump.py", "", "ported", 0),
        ("harness/dojo_root_diff.py", "", "ported", 0),
        ("harness/ib_collapse_report.py", "", "ported", 0),
        ("harness/log_segments.py", "", "ported", 0),
        ("harness/measure_player_log.py", "", "ported", 0),
        ("harness/mr_diff.py", "", "ported", 0),
        ("harness/proj_oracle.py", "", "ported", 0),
        ("harness/proj_tests.py", "", "ported", 0),
        ("harness/rod_dialog.py", "", "ported", 0),
        ("harness/root_continuity.py", "", "ported", 0),
        ("harness/throw_gap.py", "", "ported", 0),
        ("harness/ui_bar_report.py", "", "ported", 0),
    ]),
]


def file_loc(path: str) -> int:
    if not path:
        return 0
    p = ROOT / path
    try:
        return sum(1 for _ in io.open(p, encoding="utf-8", errors="replace"))
    except OSError:
        return 0



# --- function-level treemap subdivision -------------------------------------
# Big files are split into their top-level functions/classes so the treemap
# shows sub-file tiles instead of one slab per file. A unit's status is the
# file's FILES status, with FUNCTION_OVERRIDES for pockets whose gate
# evidence differs from the file's (documented per entry). LOC sums are
# preserved exactly: units + the "(file scope)" remainder = the file LOC.
FUNCTION_OVERRIDES: dict[tuple[str, str], str] = {
    # Preview/TryOn display paths in fighter.cpp are exercised only by shop
    # probes, not by the fight diff/pose gates that verify the rest.
    ("core/scene/fighter.cpp", "preview"): "ported",
}


def _clean_cpp_lines(lines: list[str]) -> list[str]:
    """Blank out comments, string and char literals (line count preserved)."""
    out: list[str] = []
    state = "code"          # code | block_comment | string | char | raw
    raw_delim = ""
    for line in lines:
        buf: list[str] = []
        i = 0
        n = len(line)
        while i < n:
            c = line[i]
            nxt = line[i + 1] if i + 1 < n else ""
            if state == "code":
                if c == "/" and nxt == "/":
                    break
                if c == "/" and nxt == "*":
                    state = "block_comment"
                    i += 2
                    continue
                if c == "R" and nxt == '"':
                    j = line.find("(", i + 2)
                    if j >= 0:
                        raw_delim = line[i + 2:j]
                        state = "raw"
                        i = j + 1
                        continue
                if c == '"':
                    state = "string"
                    i += 1
                    continue
                if c == "'":
                    state = "char"
                    i += 1
                    continue
                buf.append(c)
                i += 1
            elif state == "block_comment":
                if c == "*" and nxt == "/":
                    state = "code"
                    i += 2
                else:
                    i += 1
            elif state == "string":
                if c == "\\":
                    i += 2
                elif c == '"':
                    state = "code"
                    i += 1
                else:
                    i += 1
            elif state == "char":
                if c == "\\":
                    i += 2
                elif c == "'":
                    state = "code"
                    i += 1
                else:
                    i += 1
            else:  # raw string
                end = ")" + raw_delim + '"'
                if line.startswith(end, i):
                    state = "code"
                    i += len(end)
                else:
                    i += 1
        out.append("".join(buf))
    return out


_FUNC_RE = re.compile(r"([A-Za-z_][\w]*(?:::[A-Za-z_~][\w]*)*)\s*\(")
_TYPE_RE = re.compile(r"\b(?:class|struct|enum(?:\s+class)?)\s+([A-Za-z_]\w*)")


def _function_blocks(path: str) -> list[tuple[str, int]]:
    """[(short_name, loc)] for top-level functions/classes in a C++ file.

    Namespace wrappers are descended into; tiny units (<8 lines) fold into
    the "(file scope)" remainder so tile counts stay readable. Returns []
    when fewer than 3 real units exist (caller keeps the single file tile).
    """
    try:
        lines = io.open(path, encoding="utf-8", errors="replace").read().splitlines()
    except OSError:
        return []
    clean = _clean_cpp_lines(lines)
    total = len(lines)
    covered = [False] * total
    units: list[tuple[str, int, int]] = []   # (name, start, end_excl)

    def scan(lo: int, hi: int, depth0: int) -> None:
        depth = depth0
        sig_start: int | None = None
        i = lo
        while i < hi:
            line = clean[i]
            stripped = line.strip()
            if depth == depth0 and sig_start is None and stripped:
                sig_start = i
            opens = line.count("{")
            closes = line.count("}")
            if depth == depth0 and opens == closes and closes > 0:
                # one-line block (`void f() { g(); }`): complete, not a unit
                sig_start = None
                i += 1
                continue
            if depth == depth0 and opens > closes and "{" in line:
                header = " ".join(clean[sig_start:i + 1]) if sig_start is not None else line
                head = header[:header.index("{")]
                if "}" in head:   # signature restarted after a stray block
                    head = head[head.rfind("}") + 1:]
                # find the matching close line
                d = depth
                j = i
                end = hi
                while j < hi:
                    d += clean[j].count("{") - clean[j].count("}")
                    if j > i and d <= depth0:
                        end = j + 1
                        break
                    j += 1
                else:
                    end = hi
                if re.search(r"\bnamespace\b", head):
                    scan(i + 1, max(i + 1, end - 1), depth0 + 1)
                else:
                    m = _TYPE_RE.search(head)
                    fname = None
                    if m and not _FUNC_RE.search(head.split(m.group(1))[0]):
                        fname = m.group(1)
                    else:
                        hits = _FUNC_RE.findall(head)
                        if hits:
                            fname = hits[-1].split("::")[-1]
                    if fname:
                        units.append((fname, sig_start if sig_start is not None else i, end))
                        for k in range(sig_start if sig_start is not None else i, end):
                            covered[k] = True
                sig_start = None
                i = end
                depth = depth0
                continue
            depth += opens - closes
            if depth <= depth0 and stripped.endswith(";"):
                sig_start = None
            i += 1

    scan(0, total, 0)
    big = [(nm, e - s) for nm, s, e in units if e - s >= 8]
    if len(big) < 3:
        return []
    used = sum(loc for _, loc in big)
    rest = total - used
    out = [(nm, float(loc)) for nm, loc in big]
    if rest > 0:
        out.append(("(file scope)", float(rest)))
    return out

def file_stats() -> list[tuple[str, float, float, float, float,
                                list[tuple[str, float, str]]]]:
    """(system, verified, ported, missing, total, [(label, loc, status)])."""
    out = []
    for name, files in FILES:
        rows = []
        v = p_ = m = 0.0
        for path, label, status, weight in files:
            loc = float(weight if weight > 0 else file_loc(path))
            lab = label or Path(path).name
            blocks = (_function_blocks(path)
                      if weight == 0 and loc >= 600 else [])
            if blocks:
                for short, bloc in blocks:
                    st = status
                    for (op, sub), ost in FUNCTION_OVERRIDES.items():
                        if op == path and sub in short.lower():
                            st = ost
                    rows.append((f"{lab}:{short}", bloc, st))
            else:
                rows.append((lab, loc, status))
            if status == "verified":
                v += loc
            elif status == "missing":
                m += loc
            else:
                p_ += loc
        out.append((name, v, p_, m, v + p_ + m, rows))
    return out


def run(cmd: list[str]) -> str:
    try:
        return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                              encoding="utf-8", errors="replace").stdout.strip()
    except Exception:
        return ""


def loc_by_module() -> list[tuple[str, int, int]]:
    """(module, lines, files) for the first two path components."""
    mods: dict[str, list[int]] = {}
    for base in ("core", "app"):
        for p in (ROOT / base).rglob("*"):
            if p.suffix not in (".cpp", ".hpp", ".h"):
                continue
            rel = p.relative_to(ROOT).parts
            if "build" in rel or "third_party" in rel:
                continue
            key = "/".join(rel[:2]) if len(rel) > 2 else "/".join(rel[:1])
            try:
                n = sum(1 for _ in io.open(p, encoding="utf-8", errors="replace"))
            except OSError:
                continue
            mods.setdefault(key, [0, 0])
            mods[key][0] += n
            mods[key][1] += 1
    return sorted(((k, v[0], v[1]) for k, v in mods.items()), key=lambda x: -x[1])


def load_gates() -> dict:
    try:
        return json.load(io.open(BASELINE, encoding="utf-8")).get("gates", {})
    except Exception:
        return {}


def coverage_summary() -> dict:
    """Measured verification/coverage facts shared by README and docs/status.json."""
    gates = load_gates()
    total = len(gates)
    zero = sum(1 for g in gates.values() if g.get("metric") == 0)
    known_nonzero = sorted(
        k for k, v in gates.items()
        if v.get("metric") is not None and v.get("metric") != 0)
    loc_count = sum(1 for k in gates if k.startswith("loc-pixel-"))
    ext = gates.get(f"pose:{EXTENDED_POSE_SCENARIO}", {})
    ext_vel = gates.get(f"posevel:{EXTENDED_POSE_SCENARIO}", {})
    ext_diff = gates.get(f"diff:{EXTENDED_POSE_SCENARIO}", {})
    fstats = file_stats()
    ftot = sum(row[4] for row in fstats) or 1.0
    fv = sum(v for _, v, _, _, _, _ in fstats)
    fp = sum(p for _, _, p, _, _, _ in fstats)
    fm = sum(m for _, _, _, m, _, _ in fstats)
    return {
        "gates_total": total,
        "gates_at_zero": zero,
        "gates_known_nonzero": total - zero,
        "known_nonzero_gates": known_nonzero,
        "location_pixel_gates": loc_count,
        "locations_total": TOTAL_LOCATIONS,
        "locations_missing_gate": max(0, TOTAL_LOCATIONS - loc_count),
        "extended_pose": {
            "scenario": EXTENDED_POSE_SCENARIO,
            "frames": EXTENDED_POSE_FRAMES,
            "state_divergences": ext_diff.get("metric"),
            "pose_over_tolerance": ext.get("metric"),
            "velocity_over_tolerance": ext_vel.get("metric"),
            "status": "exact 2026-12-16: 0/1913 over-tol, 0/1913 camera after LXa Fub macro + round-plate reset + camera CoM-init fixes",
        },
        "file_loc": {
            "measured_lines": int(ftot),
            "verified_lines": int(fv),
            "ported_lines": int(fp),
            "missing_lines": int(fm),
            "verified_pct": round(100 * fv / ftot),
            "ported_pct": round(100 * fp / ftot),
            "missing_pct": round(100 * fm / ftot),
        },
        "known_nonzero_groups": {
            "ui_stack_direct_boot": sorted(
                k for k in known_nonzero if k.startswith("ui:")),
            "dialog_rod_pixels": sorted(
                k for k in known_nonzero if k in ("ui-dialog", "ui-tone")),
            "other": sorted(
                k for k in known_nonzero
                if not k.startswith("ui:") and k not in ("ui-dialog", "ui-tone")),
        },
        "ui_direct_boot_anchor": {
            "scenarios": 14,
            "mode": "reference/tools/compare_ui.py --direct-boot",
            "campaign_anchor": "Fight 6:3 depth 1 (oracle boot prefix of 14 transitions reported, not counted)",
            "dojo_viewer_mapping": "native FightScreen(6) maps to JS Dojo(3) for FightNone preview (oracle boot prefix 6 ignored)",
            "post_anchor": "anchor and every transition after it compared in full: depth + per-entry (id,state,active); native-only Results(10)/Settings(11) allowed by design",
            "negative_self_tests": [
                "post-anchor oracle-only transition -> gate rc=1",
                "missing anchor -> gate rc=1",
            ],
            "navigation_gates": "ui-tour 15/15 steps, fidelity-tour 41/41 steps (both 0)",
        },
        "screen_stack_model": {
            "gate": "screen-stack-probe",
            "checks": 13,
            "rule": "JS mc.aa stack.shift on transition completion: visible stack depth 1 after a scene push; Results(10)/Settings(11) overlays keep the scene beneath; native back-history restores the covered scene on pop (Dojo rebuilt fresh)",
            "transition_timeline": "ScreenManager kinds EnterSingle/PushNoLoader/PushLoader step the JS state sequence (0:2->0:3; [old5,new0]->[old6,new1]->[old6,new2]->new3; loader path [old5,-1:3]->dest0->dest2->dest3) on manager update",
            "boot_nav_gate": "ui-boot-nav (--boot-nav-probe --dump-ui --timing): full 15-transition boot/navigation trace vs reference/traces/ui/oracle_boot_nav.jsonl, matched 15/15 depth=0 state=0 tick=0 time=0 native-only=0 oracle-only=0; ScreenManager ports JS ae EnterSingle/PushNoLoader/PushLoader QQ/ot/GQ timers (double 1/60 accumulation), Phase tick gaps 15; 1/60/16; 52/2/16; 64/2/16",
            "boot_timeline_gate": "boot-timeline (--boot-timeline-probe --dump-ui): default App::boot timeline path (visible launch; hidden driver probes opt into fast boot) generates async [] -> Preloader 0:2 tick22 -> 0:3 tick37 -> Dojo TKa old5/new0 tick143, old6/new1 tick144, new2 tick204, Dojo3 tick220; matches oracle_boot_nav.jsonl first 7 transitions prefix 7/7 state=0 tick=0 time=0",
            "remaining_limit": "loader holds 53/65 active updates (gaps 52/64) are calibrated to the measured oracle async asset-load holds because native assets preload synchronously; hidden driver probes still use a documented fast Dojo boot for deterministic direct-boot scenarios (the real default/visible App::boot uses the timeline and is gated by boot-timeline)",
        },
        "quest_oracle_diff": {
            "gate": "quest-oracle-diff",
            "chain": "Zone2 Guard1Greetings (FightEnter ZONE_2|BOSS_HERMIT|1 + dialog dismiss; Dojo SceneLoaded offer start)",
            "seed": "reference/traces/ui/oracle_quest_zone2_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (19 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add the same 5 Users vars, 5 Zone2 Battle records, MapFocus=ZONE_2|BOSS_HERMIT and Offer DailyOffer_3_4 State=JustStarted StartCount=1; OfferTimer_DailyOffer_3_4 EndTime delta 2s (frozen oracle T0 vs native pinned T0)",
        },
        "quest_oracle_guard2": {
            "gate": "quest-oracle-guard2",
            "chain": "Zone2 Guard2Greetings (FightEnter ZONE_2|BOSS_HERMIT|2 on fight=2 seed; dialog <Fight> button then SetVariable; Dojo SceneLoaded offer start)",
            "seed": "reference/traces/ui/oracle_quest_zone2_guard2_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_guard2_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (19 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add 5 Users vars incl Zone2Guard2Greetings=1, 5 Zone2 Battle records, MapFocus=ZONE_2|BOSS_HERMIT and Offer DailyOffer_3_4; OfferTimer delta 1s",
        },
        "quest_oracle_cypher": {
            "gate": "quest-oracle-cypher",
            "chain": "Zone7 Cypher_Lecture1 (FightEnter ZONE_7|MINIBOSS_SHROUD|1 -> Cypher dialog -> Kali dialog -> Users var) on the Zone7 unlock seed; Dojo/Map SceneLoaded offer start",
            "seed": "reference/traces/ui/oracle_quest_zone7_cypher_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_cypher_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (18 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; Offer DailyOffer_3_4 + OfferTimer match (timer delta 1s); fixed ToggleBattle semantics (Toggle=on -> Hidden=0 setter, not flip), SetMapFocus normalization and pack availability (CDN PlatformID=3 set)",
        },
        "quest_oracle_guard2_loss": {
            "gate": "quest-oracle-guard2-loss",
            "chain": "Zone2 Guard2 defeat Loss (FightEnter ZONE_2|BOSS_HERMIT|2 -> Guard2Greetings dialog -> real fight Loss -> FightEnd Loss fires LastBattleLost=1; Zone2Guard2Defeated Win guard stays dormant; nav flush clears active Quests)",
            "seed": "reference/traces/ui/oracle_quest_zone2_guard2_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_guard2_loss_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (20 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add 5 Zone2 Battle records, Offer/Timer, MapFocus=ZONE_2|BOSS_HERMIT and Users vars Zone2Guard2Greetings=1 + LastBattleLost=1; no Guard2Defeated dialog",
        },
        "quest_oracle_guard2_win": {
            "gate": "quest-oracle-guard2-win",
            "chain": "Zone2 Guard2Defeated WIN branch: real OracleShell fight Win on ZONE_2|BOSS_HERMIT|2 (harness forceWin KO injection on level=52 trident/mantle fight=2 seed + FirstGuardBeaten Users vars + persisted ShowUpgrades=1) -> sequential FightEnd queue: Buffalo -> Thief Accept -> nested OK (TakeCurrency 450, Money 2020->1570) -> pumped SecondDuelUnlock (ShowBattle Duel Locked=0, MapFocus ZONE_2|Duel, CurrentDuel/DoNotShowDuelNotify, May OK, Notification bar) -> CheckOffersStartOnFightEnd -> Dojo SceneLoaded flush",
            "seed": "reference/traces/ui/oracle_quest_zone2_guard2_win_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_guard2_win_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (31 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add 5 Zone2 Battle records, MapFocus=ZONE_2|Duel, Offer/Timer, vars CurrentDuel=ZONE_2|Duel|1 + DoNotShowDuelNotify=1 + Zone2Guard2Greetings=1 + boot vars; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OracleTimer delta 1s. Drove JS sequential matched-quest queue (one quest runs at a time; SC=0 matches wait behind a parked dialog) and bar Notification exclusion from active-quest checks",
        },
        "quest_oracle_guard3_win": {
            "gate": "quest-oracle-guard3-win",
            "chain": "Zone2 Guard3 WIN branch (FightEnd ZONE_2|BOSS_HERMIT|3 Win, fight=3 seed + wins ZONE_1|BOSS_LYNX|6:1 + guard1vars): boot ZONE_2_unlock_exception Zone2 battles; FightEnter SecondDuelUnlock May tutorial_girl_duel_2 dialog + Notification bar + ShowBattle Duel Locked=0 + SetMapFocus ZONE_2|Duel; pumped Zone2Guard3Greetings NAME_MANTIS <Fight> dialog -> Zone2Guard3Greetings=1; FightEnd Win Zone2Guard3Defeated dialogs (NAME_MANTIS, Sensei, May) + CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted) + SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone2_guard3_win_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_guard3_win_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (31 rows) + offer Timer (<=5s clock tolerance) + profile Money 2545/Experience 280000/Tutorial END/CurrentZone ZONE_2/Fight record checks",
            "result": "native rows == oracle rows; both deltas add Zone2 battles (BOSS_HERMIT materialized Hidden/Locked/Replay attrs, Duel unlocked, Survival/Tournament unlocked, Challenge locked), MapFocus ZONE_2|Duel, Offer DailyOffer_3_4 JustStarted, vars CurrentDuel=ZONE_2|Duel|1, DoNotShowDuelNotify=1, Zone2Guard3Greetings=1, TournamentsLeftReminderFlag=1, promo_FirstPayment_Flag=0, SurvivalsInARowCount/AZoneCount=0; all completed quest checkpoint rows cleared; OfferTimer delta 1s",
        },
        "quest_oracle_guard1_win": {
            "gate": "quest-oracle-guard1-win",
            "chain": "Zone2 Guard1Defeated WIN branch: real OracleShell fight Win on ZONE_2|BOSS_HERMIT|1 fight 1 (harness forceWin KO injection on level=52 trident/mantle seed + FirstGuardBeaten Users vars + persisted ShowUpgrades=1) -> FightEnter NAME_DRAGON greeting (<Fight>) sets Zone2Guard1Greetings=1; FightEnd Win NAME_DRAGON MORE/OK dialogs -> CheckOffersStartOnFightEnd -> Dojo SceneLoaded flush",
            "seed": "reference/traces/ui/oracle_quest_zone2_guard1_win_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_guard1_win_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (29 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add 5 Zone2 Battle records, MapFocus=ZONE_2|BOSS_HERMIT, Offer/Timer, vars Zone2Guard1Greetings=1 + boot vars; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OfferTimer delta 1s",
        },
        "quest_oracle_lynx_win": {
            "gate": "quest-oracle-lynxwin",
            "chain": "Zone1 BOSS_LYNX fight 1 WIN branch (FirstGuardBeaten): real OracleShell fight Win on ZONE_1|BOSS_LYNX|1 (guard1vars=1 + forceWin harness injection on level=52/trident/mantle post-tutorial seed) -> FightEnd Win NAME_LYNX defeated dialog, ActScreen Act_1, Checkpoint, May intro (Right accept), May end, two-page tournament advice (page 1 -> page 2), ToggleItems ZONE_1_DONATE/COMMON_RUBY_DONATE/COMMON_RUBY_DONATE_CASKET, ShowBattle ZONE_1|Tournament, SetMapFocus ZONE_1|Tournament, Activate TapjoyTutorialCompleted, ValidatePacks; CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted) + SurvivalCounterReset; Dojo SceneLoaded flush",
            "seed": "reference/traces/ui/oracle_quest_zone1_lynx_win_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone1_lynx_win_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (29 rows; NoDiscountsControlGroupRoll random draw excluded, probe checks range 1..100) + offer Timer (<=5s clock tolerance) + profile Money 60/Experience 280000/Tutorial LEARN_PERK/Fight record checks",
            "result": "native rows == oracle rows; both deltas add Battle ZONE_1|Tournament| (Hidden=0 Locked=0 ReplayCount=0), MapFocus ZONE_1|Tournament, Offer DailyOffer_3_4 JustStarted, vars CurrentZone/globZoneToCheck ZONE_1, StrangerTriggerLevel=5, ChallengeUnlockCount=0, DuelUnlockCount=0, SurvivalsInARowCount=0, promo_FirstPayment_Image/Payment2.img_pile_coins, promo_Multiplier=1.3, NoDiscountsControlGroupRoll (range checked), assistant avatar vars; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OfferTimer delta 1s",
        },
        "quest_oracle_lynx_beaten": {
            "gate": "quest-oracle-lynxbeaten",
            "chain": "Zone1 finale Lynx_beaten (FightEnd ZONE_1|BOSS_LYNX|6 Win, fight=6 seed): FightEnter Lynx_greetings 2 NAME_LYNX dialogs (<Fight>); FightEnd Win Lynx_beaten (2 NAME_LYNX, drop_name_blueseal GiveItem, 2 Sensei, May) -> Wait 95 -> Zone2 battle visibility/SetCurrentZone/SetMapFocus -> Wait 60 -> ActScreen Act_2 -> Checkpoint -> Sensei/May/Sensei/NAME_DRAGON zone2_begin dialogs -> FightsLeftReminder (TournamentsLeftReminderWrapper) -> NewShopTabAvailable Notification WaitNotificationClose bar; UnlockHardmode (ShowBattle ZONE_1|BOSS_HARDMODE, HideBattle ZONE_1|BOSS_LYNX), SetDojoDiscipleFlagPaid, EnableCheckItemsFromPurchasedOffers, CheckOffersStartOnFightEnd, SurvivalCounterReset; Dojo SceneLoaded flush",
            "seed": "reference/traces/ui/oracle_quest_zone1_lynx_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone1_lynx_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (34 rows; StrangerTriggerLevel random draw excluded, probe checks range 8..11) + offer Timer (<=5s clock tolerance) + profile Money 15/Experience 280000/Tutorial END/CurrentZone ZONE_2/Fight record checks",
            "result": "native rows == oracle rows; both deltas add Zone2 battles (BOSS_HERMIT/Tournament/Survival unlocked, Duel/Challenge locked), ZONE_1|BOSS_HARDMODE shown and ZONE_1|BOSS_LYNX removed by UnlockHardmode, MapFocus ZONE_2|BOSS_HERMIT, Offer DailyOffer_3_4 JustStarted, vars CurrentZone/globZoneToCheck ZONE_2, ShopDownloadOffer=0, TournamentsLeftReminderFlag=1, DiscipleFlag=1, Zone1LynxGreetings=1, StrangerTriggerLevel (range checked), promo_FirstPayment_Flag=0, SurvivalsInARowCount/AZoneCount=0; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OfferTimer delta 1s",
        },
        "quest_oracle_duel_unlock": {
            "gate": "quest-oracle-duelunlock",
            "chain": "Zone1 DuelUnlock (FightEnd ZONE_1|Tournament|4 Win, fight=4 + wins ZONE_1|BOSS_LYNX|1 seed + guard1vars): non-Switch/Steam If branch May tutorial_girl_duel_1 dialog, ShowBattle ZONE_1|Duel Locked=0, SetMapFocus ZONE_1|Duel; CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted), SurvivalCounterReset; ShowUpgrades quest suppressed by ShowUpgrades=1 guard var; Dojo SceneLoaded flush",
            "seed": "reference/traces/ui/oracle_quest_zone1_duel_unlock_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone1_duel_unlock_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (22 rows) + offer Timer (<=5s clock tolerance) + profile Money 280/Experience 280000/Tutorial END/CurrentZone ZONE_1/Fight record checks",
            "result": "native rows == oracle rows; both deltas add Battle ZONE_1|Duel| (Hidden=0 Locked=0 ReplayCount=0), MapFocus ZONE_1|Duel, Offer DailyOffer_3_4 JustStarted, var SurvivalsInARowCount=0; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OfferTimer delta 1s",
        },
        "quest_oracle_showupgrades": {
            "gate": "quest-oracle-showupgrades",
            "chain": "Zone1 Tournament fight 1 Win ShowUpgrades + FirstZoneBundle (assistvars seed without ShowUpgrades guard var, level=52/trident/mantle): FightEnd Win -> FirstZoneBundle ShowBattle five BOSS_*_LOCKED rows (ZONE_2..6), ShowUpgrades (<ShowUpgrades/> sets Warrior ShowUpgrades=1, May upgrades_unlocked dialog Left dlgLaterBtn/Right dlgStoryBtnStore, oracle Left -> Users ShowUpgrades=1), CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted), SurvivalCounterReset; zone_1/story.xml detached; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_showupgrades_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_showupgrades_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (26 rows) + offer Timer (<=5s clock tolerance) + profile Money 80/Experience 280000/Warrior ShowUpgrades=1/Tutorial END/Fight record checks",
            "result": "native rows == oracle rows; both deltas add five locked ZONE_2..6|BOSS_*_LOCKED Battle rows, MapFocus ZONE_1|Tournament (seed ZONE_1|Tournament|1 normalized by save load), Offer DailyOffer_3_4 JustStarted, vars ShowUpgrades=1 + SurvivalsInARowCount=0; all completed quest checkpoint rows cleared; OfferTimer delta 1s; fixed native MapFocus load normalization (drop fight index like JS m5/hb.jCa)",
        },
        "quest_oracle_first_tournament": {
            "gate": "quest-oracle-firsttournament",
            "chain": "Zone1 Tournament fight 1 Win sequential FirstTournamentWon + ShowUpgrades (wins=ZONE_1|BOSS_LYNX|1:1 so zone_1/story.xml attached; assistvars seed w/o ShowUpgrades guard var, level=52/trident/mantle): FightEnd Win -> priority 0 FirstTournamentWon May tutorial_girl_winn_tournament_1 dialog, then priority -10 ShowUpgrades May upgrades_unlocked dialog Left dlgLaterBtn (oracle Left) -> Users ShowUpgrades=1; FirstZoneBundle five locked BOSS_*_LOCKED rows; CheckOffersStartOnFightEnd (Offer DailyOffer_3_4), SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_firsttournament_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_firsttournament_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (26 rows) + offer Timer (<=5s clock tolerance) + profile Money 80/Experience 280000/Warrior ShowUpgrades=1/Tutorial END/Fight record checks",
            "result": "native rows == oracle rows; both deltas add five locked ZONE_2..6|BOSS_*_LOCKED Battle rows, MapFocus ZONE_1|Tournament, Offer DailyOffer_3_4 JustStarted, vars ShowUpgrades=1 + SurvivalsInARowCount=0; all completed quest checkpoint rows cleared; OfferTimer delta 2s; verifies sequential matched-quest dialog ordering FirstTournamentWon before ShowUpgrades",
        },
        "quest_oracle_butcher_beaten": {
            "gate": "quest-oracle-butcherbeaten",
            "chain": "Zone3 finale Butcher_beaten (FightEnd ZONE_3|BOSS_BUTCHER|6 Win, custom seed = Hermit final save w/ MapFocus stripped + battle=BOSS_BUTCHER/fight=6 transforms): FightEnter SecondDuelUnlock May tutorial_girl_duel_2 dialog + Zone3DuelUnlock before Butcher_greetings NAME_BUTCHER <Fight> dialog -> Zone3ButcherGreetings=1; FightEnd Win Butcher_beaten (NAME_BUTCHER, drop_name_redseal GiveItem, Sensei, May, Thief) -> Wait 95 -> Zone4 battle visibility/SetCurrentZone/SetMapFocus -> Checkpoint -> Wait 60 -> ActScreen Act_4 -> zone4_begin Sensei/Thief/Thief/May/Thief dialogs -> FightsLeftReminder; UnlockHardmode (ShowBattle ZONE_3|BOSS_HARDMODE, HideBattle ZONE_3|BOSS_BUTCHER), CheckOffersStartOnFightEnd, SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone3_butcher_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone3_butcher_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (45 rows; StrangerTriggerLevel random draw excluded, probe checks range 20..23) + offer Timer (<=5s clock tolerance) + profile Money 375/Experience 280000/Tutorial END/CurrentZone ZONE_4/Fight record checks",
            "result": "native rows == oracle rows; deltas add Zone2/Zone3/Zone4 battle rows (Zone4 WASP/Tournament/Survival unlocked, Duel/Challenge locked; Zone3 HARDMODE shown + BOSS_BUTCHER removed, Duel unlocked, Challenge locked; Zone2 restored), MapFocus ZONE_4|BOSS_WASP, vars CurrentZone/globZoneToCheck ZONE_4, CurrentDuel ZONE_3|Duel|1, Zone3ButcherGreetings=1, StrangerTriggerLevel (range checked), Offer DailyOffer_3_4 JustStarted; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OfferTimer delta 0s",
        },
        "quest_oracle_wasp_beaten": {
            "gate": "quest-oracle-waspbeaten",
            "chain": "Zone4 finale Wasp_beaten (FightEnd ZONE_4|BOSS_WASP|6 Win, custom seed = Butcher final save w/ MapFocus stripped + battle=BOSS_WASP/fight=6 transforms): FightEnter SecondDuelUnlock May dialog + Zone3/Zone4 Duel unlocks before Zone4waspGreetings two NAME_WASP dialogs (<Fight>); FightEnd Win Wasp_beaten (2 NAME_WASP, drop_name_purpleseal GiveItem, Sensei, May) -> Wait 95 -> Zone5 battle visibility/SetCurrentZone/SetMapFocus -> Checkpoint -> Wait 60 -> ActScreen Act_5 -> zone5_begin Widow/Widow/May/Sensei/May dialogs -> FightsLeftReminder; UnlockHardmode (ShowBattle ZONE_4|BOSS_HARDMODE, HideBattle ZONE_4|BOSS_WASP), CheckOffersStartOnFightEnd, SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone4_wasp_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone4_wasp_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (51 rows; StrangerTriggerLevel random draw excluded, probe checks range 26..29) + offer Timer (<=5s clock tolerance) + profile Money 1875/Experience 280000/Tutorial END/CurrentZone ZONE_5/Fight record checks",
            "result": "native rows == oracle rows; deltas add Zone2/3/4/5 battle rows (Zone5 BOSS_HUNTRESS/Tournament/Survival unlocked, Duel/Challenge locked; Zone4 HARDMODE/Duel/Tournament/Survival unlocked, BOSS_WASP removed, Challenge locked; Zone3 BOSS_BUTCHER restored + Challenge locked; Zone2 restored), MapFocus ZONE_5|BOSS_HUNTRESS, vars CurrentZone/globZoneToCheck ZONE_5, CurrentDuel ZONE_4|Duel|1, Zone4waspGreetings=1, StrangerTriggerLevel (range checked), Offer DailyOffer_3_4 JustStarted; all completed quest checkpoint rows cleared (only seed StoryTutorialWelcome remains); OfferTimer delta 0s",
        },
        "quest_oracle_huntress_beaten": {
            "gate": "quest-oracle-huntressbeaten",
            "chain": "Zone5 finale Huntress_beaten (FightEnd ZONE_5|BOSS_HUNTRESS|6 Win, custom seed = Wasp final save w/ MapFocus stripped + battle=BOSS_HUNTRESS/fight=6 transforms): FightEnter SecondDuelUnlock May dialog + Zone3/4/5 Duel unlocks before Zone5widowGreetings 2 NAME_WIDOW dialogs (<Fight>) -> Zone5widowGreetings=1; FightEnd Win Huntress_beaten (NAME_WIDOW, drop_name_orangeseal GiveItem, Thief, May, Sensei) -> Wait 95 -> Zone6 battles/SetCurrentZone/SetMapFocus -> Checkpoint -> Wait 60 -> ActScreen Act_6 -> Zone6StartDialog May/Sensei/May/Sensei/Sensei -> FightsLeftReminder; UnlockHardmode (ShowBattle ZONE_5|BOSS_HARDMODE, HideBattle ZONE_5|BOSS_HUNTRESS), CheckOffersStartOnFightEnd, SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone5_huntress_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone5_huntress_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (58 rows; StrangerTriggerLevel random draw excluded, probe checks range 32..35) + offer Timer (<=5s clock tolerance) + profile Money 9375/Experience 280000/Tutorial END/CurrentZone ZONE_6/Fight record checks",
            "result": "native rows == oracle rows; deltas add Zone2/3/4/5/6 battle rows (Zone6 BOSS_SAMURAI/Tournament/Survival unlocked, Duel/Challenge locked; Zone5 HARDMODE/Duel/Tournament/Survival unlocked, BOSS_HUNTRESS removed, Challenge locked; earlier zones restored), MapFocus ZONE_6|BOSS_SAMURAI, vars CurrentZone/globZoneToCheck ZONE_6, CurrentDuel ZONE_5|Duel|1, Zone5widowGreetings=1, Zone6StartDialog=1, StrangerTriggerLevel (range checked), Offer DailyOffer_3_4 JustStarted; all completed quest checkpoint rows cleared; OfferTimer delta 0s; fixed Wait-resumed chains dropping post-pass ClearQuestQueue/AttachQuestFile/Activate requests (Zone6StartDialog after Wait 60)",
        },
        "quest_oracle_shogun_beaten": {
            "gate": "quest-oracle-shogunbeaten",
            "chain": "Zone6 boss Shogun_beaten (FightEnd ZONE_6|BOSS_SAMURAI|6 Win, custom seed = Huntress final save + BOSS_SAMURAI 1..5 fight records, MapFocus ZONE_6|BOSS_SAMURAI|1): FightEnter Zone6DuelUnlock (Duel Locked=0, CurrentDuel=ZONE_6|Duel|1) + ShogunGreetings 2 NAME_SHOGUN dialogs (<Fight> -> ShogunGreetings=1); FightEnd Win Shogun_beaten ClearQuestQueue + Run Shogun_Beaten_Dialog (ShowBattle ZONE_6|FINAL_BATTLE, SetMapFocus, ToggleItems ZONE_6_1, NAME_SHOGUN/NAME_SHOGUN/drop_name_jadeseal GiveItem/Sensei dialogs); UnlockHardmode (ShowBattle ZONE_6|BOSS_HARDMODE, HideBattle ZONE_6|BOSS_SAMURAI), CheckOffersStartOnFightEnd, SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone6_shogun_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone6_shogun_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (61 rows) + offer Timer (<=5s clock tolerance) + profile Money 39375/Experience 280000/Tutorial END/CurrentZone ZONE_6/Fight record checks",
            "result": "native rows == oracle rows; deltas add ZONE_6|FINAL_BATTLE + ZONE_6|BOSS_HARDMODE, remove ZONE_6|BOSS_SAMURAI, unlock ZONE_6|Duel, MapFocus ZONE_6|FINAL_BATTLE, vars ShogunGreetings=1, CurrentDuel ZONE_6|Duel|1, Offer DailyOffer_3_4 JustStarted; all completed quest checkpoint rows cleared; OfferTimer delta 0s; fixed Run action to execute target in the enclosing quest context so nested dialog completion completes outer Shogun_beaten and pumps queued matched quests (UnlockHardmode/offers/SurvivalCounterReset)",
        },
        "quest_oracle_final_battle": {
            "gate": "quest-oracle-finalbattle",
            "chain": "Final Battle + Intermission (FightEnd ZONE_6|FINAL_BATTLE|1 Win, custom Shogun-final-save seed + hardmode wins + Power=10): FightEnter FinalBattleGreetings Lynx/Wasp/Butcher <Fight>; FightEnd Win Final_Battle_beaten ClearQuestQueue + Run Final_Battle_beaten_Dialog (8 dialogs Shogun/Hermit/Widow/Sensei/Sensei/Thief/May/May, promo/StrangerTriggerLevel random 40..42, ShowVideo shadow_gate.mp4, thief assistant vars, negative GiveItem six seals, ShowBattle ZONE_7|BOSS_TITAN_LOCKED, SetCurrentZone ZONE_IM, Wait 200, attach intermission/story.xml, Activate ImStartDialog + IntermissionStart); ImStartDialog Sensei/Thief(2 pages)/Sensei/Thief; Intermission_Beginning Wait 100 + ActScreen Interlude + Activate Intermission_Denomination (Wait 80, Denomination 4/platinum, ToggleItems, promo image, 2 Assistant dialogs, SetMapFocus ZONE_1|BOSS_LYNX_INTERMISSION); Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone6_final_battle_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone6_final_battle_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (56 rows; StrangerTriggerLevel random draw excluded, probe checks range 40..42) + offer Timer (<=5s clock tolerance) + profile Bonus/Experience/Tutorial/CurrentZone/Denomination + battle table + Fight record checks",
            "result": "native rows == oracle rows; deltas replace regular Zone1..6 battle rows with ZONE_1 BOSS_LYNX_INTERMISSION/Duel_INTERMISSION/Survival_INTERMISSION, ZONE_2..6 BOSS_*_LOCKED placeholders and ZONE_7|BOSS_TITAN_LOCKED, keep Tournaments/Challenges (Challenge locked), MapFocus ZONE_1|BOSS_LYNX_INTERMISSION, CurrentZone ZONE_IM, CurrentDuel ZONE_1|Duel_INTERMISSION|1, thief assistant/avatar vars, promo_FirstPayment_Image pile_coins_platinum, StrangerTriggerLevel (range checked); all completed quest checkpoint rows cleared; OfferTimer delta 0s. Denomination persistence matches JS: internal display money 822 (ceil rescale) with raw XML Money=8214375 preserved via override + reload rescale; probe checks raw XML too. FightIDS persistence ported (parse/write + fight launch Qtb equivalent); Denomination item price propagation ported (p.items.hz boot + On.S: item Price, inline/global upgrade prices, RealMoneyItem RecieveGold and live offer Aw/KA ceil-scaled; real OracleShell boot with DenominationDigits=4 logged Pile_Coins_Platinum 350, WEAPON_KUSARIGAMA 13/70, magic inline 8, Weapon_Bonus 1400 row 2 matching probe, plus offers 37->1 and 3500000->350); remaining outside canonical rows: synthetic probe keeps Power=10 vs oracle 4.",
        },
        "quest_oracle_hardblock": {
            "gate": "quest-oracle-hardblock",
            "chain": "Final Battle entry block HardmodeReminder_GatesOfShadows (map click ZONE_6|FINAL_BATTLE with missing BOSS_HARDMODE wins, seed = Shogun_beaten final save + Power=10 + MapFocus FINAL_BATTLE): Am Qtb sets FightIDS FINAL_BATTLE|1; FightEnter matches HardmodeReminder_GatesOfShadows May block dialog; OK sets HardmodeReminder_GatesOfShadowsCheckBox=1 + ClearQuestQueue FightEnter cancels queued FinalBattleGreetings; no fight starts, Power stays 10; Map->Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_hardblock_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_hardblock_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (62 rows) + offer Timer (<=5s clock tolerance) + profile Money/Power/CurrentZone/FightIDS checks",
            "result": "native rows == oracle rows; both deltas add Variable HardmodeReminder_GatesOfShadowsCheckBox=1 + MapFocus ZONE_6|FINAL_BATTLE (seed |1 normalized); FightIDS ZONE_6|FINAL_BATTLE|1 saved on blocked entry; FinalBattleGreetings canceled; all completed quest checkpoints cleared; OfferTimer delta 0s. Fixed ClearQuestQueue matching Quest Group tokens (O8 = Name + Group.split('|')) for pending/queued/deferred matches + control lock owner (HardmodeReminder_GatesOfShadows targets FightEnter group).",
        },
        "quest_oracle_questbattle": {
            "gate": "quest-oracle-questbattle",
            "chain": "Zone6 FightBefore5Guardian redirect (map click ZONE_6|BOSS_SAMURAI|5, custom seed = Huntress final save + BOSS_SAMURAI fights 1..4 + Power=10): FightEnter Zone6DuelUnlock (Duel unlocked, CurrentDuel ZONE_6|Duel|1, MapFocus ZONE_6|Duel) + Zone6FightBefore5Guardian (ClearQuestQueue Zone6Guard5Greetings + Fight ZONE_6|QuestBattle|1); QuestBattle FightEnter Zone6FightBefore5GuardianDialog (NAME_SHOGUN/NAME_GENERAL <Fight>); QuestBattle|1 Win -> Zone6FightBefore5GuardianWon May zone_6_quest_fight_won dialog + CheckOffersStartOnFightEnd + SurvivalCounterReset; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone6_questbattle_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone6_questbattle_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (59 rows) + offer Timer (<=5s clock tolerance) + profile Money 815625/Power 4/CurrentZone ZONE_6/FightIDS checks",
            "result": "native rows == oracle rows; both deltas replace Zone_6 Duel Locked=1 row with unlocked Duel, set MapFocus ZONE_6|Duel, Variable CurrentDuel ZONE_6|Duel|1; FightIDS ZONE_6|BOSS_SAMURAI|5, QuestBattle|1 fight record win, Money 815625, Power 4; all completed quest checkpoint rows cleared; OfferTimer delta 0s",
        },
        "quest_oracle_denom_fightenter": {
            "gate": "quest-oracle-denom-fightenter",
            "chain": "Zone7 Denomination_FightEnter (map entry ZONE_7|Tournament|2, custom seed = real fightsleft oracle save with Shroud_Loss=1 + Tournament override + Tournament|1 fight record): ApplicationStart AttachScripts_Zone7 restores zone7 story/battles + FightsLeftReminder flag; FightEnter priority-999 Zone7_Denomination_FightEnter -> Denomination 7/credit, ToggleItems pack locks (incl. dynamic ?Item[_preSale_Item].PackLabel), Activate Donate7Switch -> ZONE_7_DONATE_CASKET lock, promo_FirstPayment_Image/Zone7_Denomination vars, Kali zone7_denomination1 dialog -> OK completes; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_denom_fightenter_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_denom_fightenter_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (29 rows) + offer Timer (<=5s clock tolerance) + profile Denomination 7/credit/FightIDS/locks checks",
            "result": "native rows == oracle rows; deltas add Zone7 BOSS_TITAN/Survival/Tournament battle rows, normalize MapFocus ZONE_7|Tournament, set TournamentsLeftReminderFlag=1, promo_FirstPayment_Image=pile_coins_platinum, Zone7_Denomination=1, DenominationDigits=7 CoinIcon=credit, locks ZONE_7_DONATE/ZONE_7_DONATE_CASKET, FightIDS ZONE_7|Tournament|2 + CompletedCount=0 fight record; all completed quest checkpoint rows cleared; OfferTimer delta 0s",
        },
        "quest_oracle_denom_shop": {
            "gate": "quest-oracle-denom-shop",
            "chain": "Zone7 Denomination_Shop (ChangeTab Dojo->Shop on real fightsleft save, Shroud_Loss=1, Zone7_Denomination absent): Denomination 7/credit, ToggleItems pack locks (IM_DONATE_6/COMMON_RUBY_DONATE* off, ZONE_7_DONATE on, Activate Donate7Switch -> ZONE_7_DONATE_CASKET on), promo_FirstPayment_Image=pile_coins_platinum + Zone7_Denomination=1 vars, Kali zone7_denomination1 dialog, ChangeScene Shop; menu->Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_denom_shop_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_denom_shop_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (30 rows) + offer Timer (<=5s clock tolerance) + profile Denomination 7/credit/locks/MapFocus checks",
            "result": "native rows == oracle rows; deltas add promo_FirstPayment_Image=pile_coins_platinum + Zone7_Denomination=1, DenominationDigits=7 CoinIcon=credit, locks ZONE_7_DONATE/ZONE_7_DONATE_CASKET, Offer DailyOffer_3_4 JustStarted preserved, MapFocus ZONE_7|Tournament; all completed quest checkpoint rows cleared; OfferTimer delta 0s",
        },
        "quest_oracle_shroud_ambush": {
            "gate": "quest-oracle-shroud-ambush",
            "chain": "Zone7 Shroud_Ambush -> Chapter2_greetengs (map entry ZONE_7|CLIFFHANGER_STONE_FOREST|1, custom seed = fightsleft oracle save + Zone7_Denomination=1 + CLIFFHANGER battle row): FightEnter Zone7_Shroud_Ambush (SetVariable Zone7_Shroud_Ambush=1, Kali ambush1 + Shroud ambush2 dialogs) -> Activate zone7_c2_greetengs -> Zone7_Chapter2_greetengs (ActScreen Act_7_Chapter_2 + 6 dialogs Ancient/Kali/Ancient/Ancient/Kali/Ancient, HideBattle CLIFFHANGER_STONE_FOREST + Survival, ShowBattle Challenge + Survival2, SetMapFocus ZONE_7|Challenge); Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_shroud_ambush_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_shroud_ambush_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (31 rows) + offer Timer (<=5s clock tolerance) + battle/vars/MapFocus checks",
            "result": "native rows == oracle rows; deltas add Zone7_Shroud_Ambush=1, Battle ZONE_7|Challenge + ZONE_7|Survival2 unlocked/visible, MapFocus ZONE_7|Challenge, remove CLIFFHANGER_STONE_FOREST + Survival battle rows; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_c2_duel_unlock": {
            "gate": "quest-oracle-c2-duel-unlock",
            "chain": "Zone7 Chapter2_Duel_Unlock (map entry ZONE_7|Tournament|2, custom seed = fightsleft save + Zone7_Denomination=1 + records Tournament|1/24 and Challenge|1): FightEnter -> Cypher dialog -> CurrentDuel=ZONE_7|Duel|1, DoNotShowDuelNotify=1, ResetDuelTimer, HideBattle Tournament, ShowBattle Duel Locked=0, SetMapFocus ZONE_7|Duel, Notification common_duel_unlock; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_duel_unlock_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_duel_unlock_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (31 rows) + offer Timer (<=5s) + 14 periodic Duel fight rows TimeLeft/RandomizeTimeLeft (<=5s) + profile FightIDS/notification checks",
            "result": "native rows == oracle rows; deltas add Battle Duel unlocked, MapFocus ZONE_7|Duel, CurrentDuel=ZONE_7|Duel|1, DoNotShowDuelNotify=1, remove Tournament battle + seed MapFocus; ResetDuelTimer now updates all 14 periodic Duel/Duel_INTERMISSION/C3_Duel fight rows TimeLeft=0 RandomizeTimeLeft=now (oracle 1720000002 vs native 1720000000, max_dt=2s); all completed quest checkpoints cleared; OfferTimer delta 0s; common_duel_unlock notification posted",
        },
        "quest_oracle_progresschecker": {
            "gate": "quest-oracle-progresschecker",
            "chain": "Zone7_ProgressChecker SessionStart first If block (custom seed = fightsleft oracle save + Zone7_Cypher_beaten=0 + Tournament Hidden=1 + MINIBOSS_CYPHER|1 WinCount=1): ShowBattle MINIBOSS_HYPERION Locked=0, ToggleBattle Tournament on (Hidden=0), HideBattle MINIBOSS_CYPHER, ToggleBattle Survival off (Hidden=1), SetMapFocus ZONE_7|MINIBOSS_HYPERION, Zone7_Cypher_beaten=1; Dojo->Map->Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_progresschecker_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_progresschecker_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (31 rows) + offer Timer (<=5s) + battle/var checks",
            "result": "native rows == oracle rows; deltas add Zone7_Cypher_beaten=1, ShowBattle MINIBOSS_HYPERION unlocked/visible, Tournament Hidden 1->0, Survival Hidden 0->1, MapFocus ZONE_7|MINIBOSS_HYPERION; HideBattle Cypher absent; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_chapter3": {
            "gate": "quest-oracle-chapter3",
            "chain": "Zone7 ProgressChecker Chapter3 block -> Chapter3_greetings (real boot seed fightsleft + seeded Tournament|24 and MINIBOSS_SHROUD2|1 wins + state vars): ApplicationStart ZONE_7_3_unlock_exception shows C3_Survival/Duel/BOSS_TITAN(Locked=1)/Challenge + MapFocus C3_Challenge + FightsLeftReminder flag; SessionStart ProgressChecker activates zone7_c3_greetings -> ActScreen Act_7_Chapter_3 + 8 dialogs May/May/Kali/May/Cypher/May/Cypher/Kali -> HideBattle Duel/BOSS_TITAN/Survival2/Tournament + ShowBattle C3_* + SetMapFocus C3_Challenge + Zone7_Chapter3_greetings=1/Zone7_Shroud_beaten=1; Dojo->Map->Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_chapter3_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_chapter3_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (38 rows) + offer Timer (<=5s) + battle/vars/8-dialog checks",
            "result": "native rows == oracle rows; deltas add C3_Survival/C3_Duel/C3_Challenge unlocked, C3_BOSS_TITAN Locked=1 visible, MapFocus C3_Challenge, TournamentsLeftReminderFlag=1, Zone7_Chapter3_greetings=1, Zone7_Shroud_beaten=1; remove BOSS_TITAN + Tournament battle rows + seed MapFocus; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_premiumpack": {
            "gate": "quest-oracle-premiumpack",
            "chain": "PremiumPackZone1Launch (real fight Win ZONE_1|Tournament|9, custom seed fightsleft + Zone1 Tournament battle row + fights 1..8 records + Zone7_Denomination=1): DifficultyAlert right sets DifficultyAlert=1; FightEnd Win PremiumPackZone1Launch -> ActivateTimer Timer_PremiumPackZone1=86400 + ShowMapButton Button_PremiumPackZone1 (Image premium_pack_zone1, ImagePath Textures/buttons/map/, ShowType Story, Timer Timer_PremiumPackZone1, Type Image) + PremiumPackZone1Dialog Later/nested OK; Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_premiumpack_zone1_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_premiumpack_zone1_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (31 rows) + offer timer Timer_PremiumPackZone1 (<=5s clock tolerance; oracle 1720086403 vs native 1720086400 = 3s) + exact <MapButtons> XML rows (2/2: DailyOffer_3_4 + Button_PremiumPackZone1 attrs) + profile FightIDS ZONE_1|Tournament|9/Money 435/Experience 50 checks",
            "result": "native rows == oracle rows; deltas add DifficultyAlert=1 + MapFocus normalized ZONE_1|Tournament; ShowMapButton appends Button_PremiumPackZone1 with exact JS Ipb attrs (Name/Image/Type/ImagePath/Timer/ShowType); ActivateTimer persists Timer_PremiumPackZone1 EndTime=now+86400; all completed quest checkpoint rows cleared; OfferTimer delta 0s, premium timer delta 3s; MapButtons 2/2 exact",
        },
        "quest_oracle_progresschecker_hyperion": {
            "gate": "quest-oracle-progresschecker-hyperion",
            "chain": "Zone7_ProgressChecker second If block (Hyperion_beaten, boot seed fightsleft + Zone7_Cypher_beaten=1 + Zone7_Hyperion_beaten=0 + Zone7_Shroud_Ambush=0 + MINIBOSS_HYPERION|1 WinCount=1 + Survival Hidden=1): ToggleBattle Survival on (Hidden 0), HideBattle MINIBOSS_HYPERION, ShowBattle CLIFFHANGER_STONE_FOREST Locked=0, ToggleBattle CLIFFHANGER on, SetMapFocus CLIFFHANGER, Zone7_Hyperion_beaten=1; Dojo->Map->Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_progresschecker_hyperion_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_progresschecker_hyperion_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (33 rows) + offer Timer (<=5s) + battle/vars/MapFocus checks",
            "result": "native rows == oracle rows; deltas add Battle CLIFFHANGER_STONE_FOREST unlocked + visible, Survival Hidden 1->0, MapFocus ZONE_7|CLIFFHANGER_STONE_FOREST, Zone7_Hyperion_beaten=1; MINIBOSS_HYPERION absent; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_progresschecker_ancient": {
            "gate": "quest-oracle-progresschecker-ancient",
            "chain": "Zone7_ProgressChecker third If block (Ancient_beaten; boot seed fightsleft + Zone7_Cypher_beaten=1 + Zone7_Hyperion_beaten=1 + Zone7_Ancient_beaten=0 + Zone7_Shroud_Ambush=0 + MINIBOSS_ANCIENT|1 WinCount=1, Challenge1_1 absent): ToggleBattle Challenge on (absent -> no row), HideBattle MINIBOSS_ANCIENT, SetMapFocus Challenge then Tournament2, ShowBattle Tournament2/Challenge1_1 Locked=0, Zone7_Ancient_beaten=1; Dojo->Map->Dojo flush",
            "seed": "reference/traces/ui/oracle_quest_zone7_progresschecker_ancient_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_progresschecker_ancient_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (35 rows) + offer Timer (<=5s) + battle/vars/MapFocus checks",
            "result": "native rows == oracle rows; deltas add Battle Tournament2 + Challenge1_1 unlocked/visible, MapFocus ZONE_7|Tournament2, Zone7_Ancient_beaten=1; Challenge toggle on absent creates no row; MINIBOSS_ANCIENT absent; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_ancient_beaten": {
            "gate": "quest-oracle-ancient-beaten",
            "chain": "Zone7_Ancient_beaten FightEnd Win on ZONE_7|MINIBOSS_ANCIENT|1 (real OracleShell fight Win, effective seed fightsleft + Zone7 vars + ?battle override): 5 Ancient/Kali dialogs -> Wait120 -> 4 Cypher/Kali dialogs -> ToggleBattle Challenge on, HideBattle Ancient, ShowBattle Tournament2/Challenge1_1, MapFocus Tournament2, Zone7_Ancient_beaten=1; LevelUp Left (LevelUpProfileFlag=0, rnd100 1..100) -> ShowUpgrades Left (ShowUpgrades=1); CheckOffersStartOnFightEnd + SurvivalCounterReset",
            "seed": "reference/traces/ui/oracle_quest_zone7_ancient_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_ancient_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs effective seed (39 rows, rnd100 excluded and range-checked 1..100) + offer Timer (<=5s) + battles/vars/dialog/profile checks",
            "result": "native rows == oracle rows; deltas show Battle Challenge/Survival2/Tournament2/Challenge1_1 visible/unlocked, MapFocus ZONE_7|Tournament2, Zone7_Ancient_beaten=1, ShowUpgrades=1, LevelUp flags=0, TournamentsLeftReminderFlag=1; MINIBOSS_ANCIENT hidden; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_shroud_wins": {
            "gate": "quest-oracle-shroud-wins",
            "chain": "Zone7_Shroud_wins FightEnd Loss on ZONE_7|MINIBOSS_SHROUD2|1 (real OracleShell fight Loss, effective seed fightsleft + Zone7 vars + ?battle override): ApplicationStart ZONE_7_unlock_exception shows Survival/BOSS_TITAN/Tournament + TournamentsLeftReminderFlag=1; FightEnd Loss fires Zone7_Shroud_wins (two Justice dialogs -> Zone7_Shroud_wins=1) + LastBattleLost=1",
            "seed": "reference/traces/ui/oracle_quest_zone7_shroud_wins_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_shroud_wins_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs effective seed (36 rows) + offer Timer (<=5s) + battle/vars/dialog/profile checks",
            "result": "native rows == oracle rows; deltas add Battle Survival/BOSS_TITAN/Tournament visible, MapFocus ZONE_7|MINIBOSS_SHROUD2, Zone7_Shroud_wins=1, LastBattleLost=1, TournamentsLeftReminderFlag=1; SHROUD2 fight LossCount=1 Level=1; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_shroud_beaten": {
            "gate": "quest-oracle-shroud-beaten",
            "chain": "Zone7_Shroud_beaten FightEnd Win on ZONE_7|MINIBOSS_SHROUD2|1 (real OracleShell fight Win, effective seed fightsleft + Zone7 vars + Tournament|24 win + ?battle override): 4 Shroud/Justice dialogs -> Hide SHROUD2, Toggle Duel, MapFocus Duel, Activate zone7_c3_greetings -> 8 Chapter3 May/Kali/Cypher dialogs -> C3_Survival/Duel/Challenge shown, C3_BOSS_TITAN locked; MapFocus C3_Challenge, Zone7_Chapter3_greetings=1, Zone7_Shroud2_beaten=1; LevelUp Left -> ShowUpgrades Left; CheckOffers + SurvivalCounterReset",
            "seed": "reference/traces/ui/oracle_quest_zone7_shroud_beaten_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_shroud_beaten_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs effective seed (45 rows, rnd100 excluded and range-checked 1..100) + offer Timer (<=5s) + dialog-order/battles/vars/profile checks",
            "result": "native rows == oracle rows; fixed pump_queued_matches to wait for nested live Chapter3 dialogs before pumping LevelUp (was LevelUp modal over Chapter3 May dialog 1); final battles C3_Survival/C3_Duel/C3_BOSS_TITAN(locked)/C3_Challenge + Survival/Tournament, SHROUD2/BOSS_TITAN/Duel hidden; MapFocus C3_Challenge; all completed quest checkpoints cleared; OfferTimer delta 0s",
        },
        "quest_oracle_hermit": {
            "gate": "quest-oracle-hermit",
            "chain": "Zone2 Hermit_beaten WIN branch (FightEnd ZONE_2|BOSS_HERMIT|6 Win, fight=6 seed): FightEnter SecondDuelUnlock May dialog + Hermit_greetings NAME_HERMIT dialog; FightEnd Hermit_beaten 6 dialogs (3 Hermit, greenseal GiveItem, Sensei, May) -> Wait 95 -> Checkpoint -> Wait 60 -> ActScreen Act_3 -> Checkpoint -> Bird/Sensei/May dialogs -> NewShopTabAvailable Notification WaitNotificationClose bar -> CheckOffersStartOnFightEnd + EnableCheckItems + UnlockHardmode -> Dojo SceneLoaded flush",
            "seed": "reference/traces/ui/oracle_quest_zone2_hermit_save_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_hermit_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (39 rows; StrangerTriggerLevel random draw excluded, probe checks range 14..17) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add 10 Zone2/Zone3 Battle rows (incl BOSS_HARDMODE/BOSS_BUTCHER + Zone3 variants), MapFocus ZONE_3|BOSS_BUTCHER, Offer/Timer, vars CurrentDuel/DoNotShowDuelNotify, CurrentZone/globZoneToCheck ZONE_3, ShopDownloadOffer=0, Zone2HermitGreetings=1 + boot vars; all completed quest checkpoint rows cleared; fixed sequential-pass ClearQuestQueue cancellation (TournamentsLeftReminderWrapper cancels Challenges wrapper) and single-bar Notification replacement (WaitNotificationClose)",
        },
        "quest_oracle_secondduel": {
            "gate": "quest-oracle-secondduel",
            "chain": "Zone2 SecondDuelUnlock (FightEnter with Fight[ZONE_2|BOSS_HERMIT|2].WinCount>=1 + Duel Locked/Available -> ShowBattle Duel Locked=0, SetMapFocus ZONE_2|Duel, CurrentDuel/DoNotShowDuelNotify vars, May dialog parked)",
            "seed": "reference/traces/ui/oracle_quest_zone2_secondduel_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_secondduel_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (21 rows incl active-quest row SecondDuelUnlock) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add 5 Zone2 Battle records, MapFocus=ZONE_2|Duel, Offer/Timer, vars CurrentDuel=ZONE_2|Duel|1 + DoNotShowDuelNotify=1 and active-quest checkpoint row <Quest FileName=quest_extensions/zone_2/story.xml Name=SecondDuelUnlock>; fixed JS auto-checkpoint semantics (Qaa/jLa/iLa/WO create, clearParameters on completion, xnb drop on save)",
        },
        "quest_oracle_cypher_challenges": {
            "gate": "quest-oracle-cypher-challenges",
            "chain": "Zone7 Cypher_challenges (FightEnter with Tournament|15 WinCount>=1 -> 2 Cypher dialogs -> ShowBattle MINIBOSS_CYPHER + ToggleBattle Tournament off Hidden=1 + SetMapFocus + Zone7CypherChallenges=1; Dojo SceneLoaded offer start)",
            "seed": "reference/traces/ui/oracle_quest_zone7_cypher_challenges_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_cypher_challenges_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (19 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; ToggleBattle off writes Hidden=1 on ZONE_7|Tournament, MINIBOSS_CYPHER visible/unlocked, MapFocus=ZONE_7|MINIBOSS_CYPHER, Zone7CypherChallenges=1, Offer/Timer delta 1s",
        },
        "quest_oracle_challenge": {
            "gate": "quest-oracle-challenge",
            "chain": "Zone2 ChallengeUnlock + Guard1Greetings (FightEnter ZONE_2|BOSS_HERMIT|1, two parked Regular dialogs then Right-button dismiss; Dojo SceneLoaded offer start)",
            "seed": "reference/traces/ui/oracle_quest_zone2_challenge_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone2_challenge_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (19 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows incl Offer DailyOffer_3_4 just-started + OfferTimer (delta 1s); both deltas add 5 Users vars, 5 Zone2 Battle records and MapFocus=ZONE_2|Challenge (Challenge Locked=0)",
        },
        "quest_oracle_loss": {
            "gate": "quest-oracle-loss",
            "chain": "Zone7 Shroud_Loss on FightEnd ZONE_7|MINIBOSS_SHROUD|1 (real oracle fight; 10 Users vars, 2 pre-Wait dialogs, 100-frame Wait, 5 post-Wait dialogs, ShowBattle/ToggleBattle Tournament, SetMapFocus ZONE_7|Tournament; Dojo SceneLoaded offer start)",
            "seed": "reference/traces/ui/oracle_quest_zone7_shroud_loss_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_shroud_loss_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (27 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows incl Offer/Timer (delta 1s); interactive Wait suspension/resume and all 7 dialog dismisses verified; both deltas add 10 Shroud_Loss Users vars, 3 Zone7 Battle records, MapFocus=ZONE_7|Tournament",
        },
        "quest_oracle_fightsleft": {
            "gate": "quest-oracle-fightsleft",
            "chain": "ChangeTab Map->Profile FightsLeftReminder after Zone7 Shroud_Loss (assistant vars set; Multiline dialog, TournamentsLeftReminderFlag/ChallengesLeftReminderFlag -> 0, Left button ChangeScene)",
            "seed": "reference/traces/ui/oracle_quest_zone7_shroud_loss_seed.xml",
            "oracle_save": "reference/traces/ui/oracle_quest_zone7_fightsleft_save.xml",
            "compares": "canonical Variable/Battle/Quest/Offer/MapFocus rows + deltas vs shared seed (28 rows) + offer Timer (<=5s clock tolerance)",
            "result": "native rows == oracle rows; both deltas add Shroud_Loss 10 Users vars + reminder flags 0 + 3 Zone7 Battle records + Offer/Timer + MapFocus=ZONE_7|Tournament",
        },
        "quest_surface_gate": {
            "gate": "quest-zones-probe",
            "checks": 78,
            "covers": [
                "attach/register counts for zone_2 core+story, zone_3..7 story, offers, packs, advertising, update_quests(_start), promotions_from_first_session, sensei_arc, intermission/story",
                "Zone 2-6 Guard1Greetings FightEnter + persisted Users var + Not=1 guard + Guard1Defeated FightEnd Win + Loss edge does not fire",
                "Zone 2 ChallengeUnlock WinCount>=1 + Locked=1 + Available=1 positive (unlocks battle, MapFocus, dialog) and Locked=0 negative; SaveSystem writes Locked/Hidden 0 when a prior 1 attribute is cleared",
                "Zone2Guard2Defeated Win branch: Fan/Reject and Thief Accept paths (Buffalo -> Thief Accept/Reject -> nested dialog -> complete), accepting TakeCurrency 450; sequential matched-quest queue verified by quest-oracle-guard2-win",
                "Zone 7 Tournament FightEnter/var/dialog + Not=1 guard + Shroud loss FightEnd + Cypher_Lecture1 WinCount edge + Cypher_challenges positive (MINIBOSS_CYPHER unlocked, MapFocus, dialog)",
                "offers CheckOffersStartOnFightEnd and packs DownloadPacksStart event chains fire",
                "0 unanswerable queries added by Zone 2-7 story fires",
                "eclipse ShowBattle Hidden=1 - _$InEclipseMode (Off -> hidden, On -> visible)",
                "CheckOffersStart, ChangeOfferState, CheckItemsFromPurchasedOffers, BuyOffer, RestoreOfferItemsPerks, DownloadPack, UpdatePacksData, ShowAd, ShowCredits, ChangePlayerAvatar, Denomination, BlockTouches, UnblockTouches, RaidIndicateRaidBtn",
            ],
            "remaining_limit": "CDN-only quest files dynamic_discounts/promotions/offers_quests/premium_packs/china_quests/switch_quests/f2p_quests/cashback_quests/eclipse_quests and zone_3..5/core.xml are absent from shipped archives; raid chain/update_1_2_0_0 absent (docs/data-blockers.md)",
        },
        "missing_artifacts": {
            "clip_stems_absent": [
                "ranged_potion_throw_weapon", "magic_empty",
                "simple_idle_anim"],
            "cdn_quest_files_absent": [
                "dynamic_discounts", "promotions", "offers_quests",
                "premium_packs", "china_quests", "switch_quests",
                "f2p_quests", "cashback_quests", "eclipse_quests",
                "zone_3/core", "zone_4/core", "zone_5/core"],
            "raid_tree_loaded": False,
            "unblock_path": "docs/data-blockers.md",
        },
        "ungated_locations": [
            "dojo", "heaven", "pink_lake", "sakura",
            "snowy_peak", "waterfall"],
        "coverage_limits_doc": "docs/coverage-limits.md",
    }


def status_json_text() -> str:
    data = coverage_summary()
    data["generated_by"] = "harness/readme_status.py (called by harness/gates.py --full)"
    data["reference"] = "reference/www/sf2.readable.js"
    return json.dumps(data, ensure_ascii=False, indent=2, sort_keys=True) + "\n"


def write_status_json() -> None:
    docs = ROOT / "docs"
    docs.mkdir(exist_ok=True)
    (docs / "status.json").write_text(
        status_json_text(), encoding="utf-8", newline="\n")


def bar(pct: int, width: int = 10) -> str:
    filled = max(0, min(width, round(pct * width / 100.0)))
    return "#" * filled + "-" * (width - filled)


def square(pct: int) -> str:
    if pct >= 95:
        return "🟩"
    if pct >= 70:
        return "🟨"
    return "🟥"


def block() -> str:
    gates = load_gates()
    out: list[str] = []

    total = len(gates)
    zero = sum(1 for g in gates.values() if g.get("metric") == 0)
    known = total - zero
    cov = coverage_summary()
    extp = cov["extended_pose"]
    overall_items = [ok for _, items in SYSTEMS for _, ok in items]
    # Headline readiness = LOC-weighted VERIFIED share over FILES (the
    # 100%-proven slice); ported-but-unverified and missing are reported
    # separately, never folded into the headline.
    fstats = file_stats()
    ftot = sum(row[4] for row in fstats) or 1.0
    fv = sum(v for _, v, _, _, _, _ in fstats)
    fp = sum(p for _, _, p, _, _, _ in fstats)
    fm = sum(m for _, _, _, m, _, _ in fstats)
    overall = round(100 * fv / ftot)
    overall_ported = round(100 * fp / ftot)
    overall_missing = round(100 * fm / ftot)
    # the charts (docs/*.svg) are regenerated from the same checklist
    try:
        import readme_charts
        readme_charts.main()
    except Exception as exc:  # noqa: BLE001 - charts must not break the README
        print(f"readme_status: charts not regenerated: {exc}")

    # Deliberately NO commit hash / commit count / timestamp: every one of them
    # changes when this block itself is committed, which would make
    # `--check-readme` fail right after a clean commit. The block depends only
    # on the tree state, so it is stable across commits.

    gate_colour = "brightgreen" if zero == total else "green"
    out.append("")
    out.append("![gates](https://img.shields.io/badge/gates-"
               f"{total}%20%C2%B7%20{zero}%20%C2%B70-{gate_colour}) "
               "![platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey) "
               "![lang](https://img.shields.io/badge/C%2B%2B-20-00599C) "
               "![api](https://img.shields.io/badge/OpenGL-3.3-5586A4)")
    out.append("")
    out.append("### Verification status: conservative file-LOC classification (gaps open)")
    out.append("")
    out.append("![progress](https://hwindinkg.github.io/reSF2/progress.svg)")
    out.append("")
    out.append(f"Measured gates/coverage (auto-generated from "
               f"`harness/gates.baseline.json`; see `docs/status.json`):")
    out.append("")
    out.append("| Measure | Value | Interpretation |")
    out.append("|---|---|---|")
    out.append(f"| Gates with baseline | **{total}** | {zero} at baseline 0, "
               f"{known} known non-zero |")
    out.append(f"| Strict parity gates | **{zero}/{total}** | baseline 0 vs the "
               "JS original on gated windows |")
    out.append(f"| Location pixel gates | **{cov['location_pixel_gates']}/"
               f"{cov['locations_total']}** | "
               f"{cov['locations_missing_gate']} locations coverage-blocked "
               "([coverage limits](docs/coverage-limits.md)) |")
    out.append(f"| Extended pose window (`{extp['scenario']}`) | state diff "
               f"**{extp['state_divergences']}**, pose **"
               f"{extp['pose_over_tolerance']}/{extp['frames']}** over tol, "
               f"posevel **{extp['velocity_over_tolerance']}/{extp['frames']}** "
               "over tol | exact 2026-12-16: 0 over-tol, 0 camera after LXa Fub macro + "
               "round-plate reset + camera CoM-init fixes |")
    kn_groups = cov["known_nonzero_groups"]
    if known == 0:
        kn_note = (f"all {total} baselines at 0; the 14 direct-boot UI-stack gates "
                   "anchor on the shared post-boot top screen/state and compare "
                   "the full visible stack depth + every post-anchor transition "
                   "(oracle boot-navigation prefix reported, not counted; native "
                   "stack-shift history model gated by `screen-stack-probe`; "
                   "full boot/loader state timeline gated by `ui-boot-nav` "
                   "(15/15 transitions); navigation covered by `ui-tour` 15/15 "
                   "and `fidelity-tour` 41/41; dojo viewer mapping in "
                   "[coverage limits](docs/coverage-limits.md))")
    else:
        kn_note = (f"{len(kn_groups['ui_stack_direct_boot'])} direct-boot UI-stack "
                   "navigation residuals (oracle boot transitions not traversed by "
                   "`--fight`; shared Fight state matched; navigation covered by "
                   "`ui-tour`/`fidelity-tour` = 0)")
        if kn_groups["dialog_rod_pixels"]:
            kn_note += (f" + {len(kn_groups['dialog_rod_pixels'])} dialog-rod "
                        "pixel-tone residuals")
        if kn_groups["other"]:
            kn_note += f" + {len(kn_groups['other'])} other"
    out.append(f"| Known non-zero baselines | **{known}** | {kn_note} |")
    out.append("| Missing shipped artifacts | 29 move stems without clips (3 "
               "base + 26 CDN/_UNUSED_), 12 CDN quest files, raid tree, 3 "
               "location dirs (offline) | external data blockers; skip parity "
               "measured, content absent; unblock path: "
               "[docs/data-blockers.md](docs/data-blockers.md) |")
    out.append("")
    out.append(f"File-LOC classification (conservative): **{overall}% verified** "
               f"of {int(ftot)} measured lines, {overall_ported}% ported but "
               f"unverified, {overall_missing}% missing ({int(fm)} lines). "
               f"Checklist: {sum(overall_items)} of {len(overall_items)} items; "
               "every gap below is documented in BUGS.md. The treemap tiles are "
               "per-file (area = lines of code, colour = verified / ported / "
               "missing). This LOC percentage is file bookkeeping, not the "
               "fraction of whole-game logic proven 1:1.")
    out.append("")
    out.append("Reference: the shipped `sf2.readable.js`.")
    out.append("")
    out.append("| System | | Verified | Ported | Missing | Gaps |")
    out.append("|---|---|---:|---:|---:|---|")
    gaps_by_system = {name: [label for label, v in items if not v]
                      for name, items in SYSTEMS}

    # The checklist prose is long (each gap records a measurement), and pasted
    # whole it turned the dashboard into a wall of text: keep the first
    # sentence of each open item here and point at BUGS.md for the rest. The
    # authoritative wording stays in SYSTEMS below / BUGS.md.
    def _short(t: str, limit: int = 150) -> str:
        t = t.strip().replace("|", "/")
        cut = t.find(". ")
        if 0 < cut < limit:
            t = t[:cut + 1]
        return t if len(t) <= limit else t[:limit - 1].rstrip() + "…"

    for name, fv_, fp_, fm_, ftot_, _rows in fstats:
        denom = ftot_ or 1.0
        vpct = round(100 * fv_ / denom)
        ppct = round(100 * fp_ / denom)
        mpct = round(100 * fm_ / denom)
        gaps = gaps_by_system.get(name, [])
        gap_txt = "; ".join(_short(g) for g in gaps) if gaps else "-"
        if gaps:
            gap_txt += " (details: BUGS.md)"
        out.append(f"| **{name}** | {square(vpct)} | {vpct}% | {ppct}% | "
                   f"{mpct}% | {gap_txt} |")
    # Checklist-only systems (no FILES tiles) keep their own row.
    for name, items in SYSTEMS:
        if name in {n for n, *_ in fstats}:
            continue
        ok = sum(1 for _, v in items if v)
        pct = round(100 * ok / len(items))
        gaps = [label for label, v in items if not v]
        gap_txt = "; ".join(_short(g) for g in gaps) if gaps else "-"
        if gaps:
            gap_txt += " (details: BUGS.md)"
        out.append(f"| **{name}** | {square(pct)} | {pct}% (checklist) | "
                   f"- | - | {gap_txt} |")
    out.append(f"| **overall** | {square(overall)} | **{overall}%** | "
               f"{overall_ported}% | {overall_missing}% | - |")
    out.append("")
    out.append("Percentages are LOC-weighted over the per-file "
               "classification (FILES in `harness/readme_status.py`): "
               "`verified` = gate-proven baseline 0 vs the original, "
               "`ported` = implemented and JS-audited without a dedicated "
               "numeric gate, `missing` = known gap (BUGS.md). The overall "
               "row is the whole tree at once, not an average of rows.")
    out.append("")
    out.append("### Oracle divergences by scenario")
    out.append("")
    out.append("| Scenario | Divergences | Status |")
    out.append("|---|---:|---|")
    for sc in SCENARIOS:
        m = gates.get(f"diff:{sc}", {}).get("metric")
        if m is None:
            out.append(f"| `{sc}` | ? | no baseline |")
            continue
        mark = "🟩 exact" if m == 0 else ("🟨 known" if m <= 10 else "🟥 open")
        out.append(f"| `{sc}` | {m} | {mark} |")
    out.append("")
    out.append("`0` = the whole fight state matches the original JS game frame by "
               "frame.")
    out.append("")
    out.append("![history](https://hwindinkg.github.io/reSF2/history.svg)")
    out.append("")
    out.append("### Code")
    out.append("")
    out.append("| Module | Lines | Files |")
    out.append("|---|---:|---:|")
    total_lines = 0
    for name, n, nf in loc_by_module():
        total_lines += n
        out.append(f"| `{name}` | {n} | {nf} |")
    out.append(f"| **total** | **{total_lines}** | |")
    out.append("")
    return "\n".join(out)


def rewrite(check_only: bool = False) -> int:
    if not README.exists():
        print("readme_status: README.md not found", file=sys.stderr)
        return 2
    if not check_only:
        write_status_json()
    text = README.read_text(encoding="utf-8")
    if START not in text or END not in text:
        print("readme_status: markers missing in README.md", file=sys.stderr)
        return 2
    head, rest = text.split(START, 1)
    _, tail = rest.split(END, 1)
    new = head + START + "\n" + block() + END + tail
    sj = ROOT / "docs" / "status.json"
    sj_text = status_json_text()
    sj_ok = sj.exists() and sj.read_text(encoding="utf-8") == sj_text
    if new == text and sj_ok:
        print("readme_status: up to date")
        return 0
    if check_only:
        if new != text:
            print("readme_status: README STALE - run python harness/readme_status.py")
        if not sj_ok:
            print("readme_status: docs/status.json STALE - run python harness/readme_status.py")
        return 1
    write_status_json()
    README.write_text(new, encoding="utf-8", newline="\n")
    print("readme_status: README.md + docs/status.json regenerated")
    return 0


if __name__ == "__main__":
    sys.exit(rewrite("--check" in sys.argv[1:]))
