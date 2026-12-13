# Shadow Fight 2 — native port

<!-- STATUS:START -->

![gates](https://img.shields.io/badge/gates-180%20%C2%B7%20150%20%C2%B70-green) ![platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey) ![lang](https://img.shields.io/badge/C%2B%2B-20-00599C) ![api](https://img.shields.io/badge/OpenGL-3.3-5586A4)

### Readiness: 35% verified

![progress](https://hwindinkg.github.io/reSF2/progress.svg)

Of 145871 measured lines: **35% verified** (gate-proven vs the original), 60% ported but unverified, 5% missing (7604 lines). Checklist: 98 of 108 items; every gap below is documented in BUGS.md. The treemap tiles are per-file (area = lines of code, colour = verified / ported / missing).

Gates with a baseline: **180** (150 at 0 divergences, 30 known non-zero) · reference: the shipped `sf2.readable.js`

| System | | Verified | Ported | Missing | Gaps |
|---|---|---:|---:|---:|---|
| **Assets & archives** | 🟥 | 41% | 45% | 15% | 3 child clip stems are absent from BOTH shipped archives (`ranged_potion_throw_weapon`, `magic_empty`, `simple_idle_anim`: RootPotion/Blackness hands… (details: BUGS.md) |
| **Rendering** | 🟥 | 0% | 70% | 30% | pixel gates for 31+ of 45 stage locations are ABSENT (pose-only diffs); `new_year_dojo`/`ruins_village_small`/`waterfall_small` are referenced by sta… (details: BUGS.md) |
| **Animation & physics** | 🟥 | 27% | 73% | 0% | pose baselines are NONZERO on every scenario (cloth/chain bones over tolerance: pose 444-736, posevel 97-368) - divergence bounded and gated, but NOT…; post-6s divergence FOUND (window experiment): every campaign gate only covers the first ~6 s of a fight (native `--headless 700` = 368 state frames w…; RNG cadence (root cause found, not a local fix): the port does not run the AI through the `Gc` bus at all - SF2_TRACE_GC on boss-lynx shows matched=0… (details: BUGS.md) |
| **Combat** | 🟨 | 92% | 8% | 0% | - |
| **AI** | 🟥 | 0% | 100% | 0% | - |
| **UI & screens** | 🟥 | 0% | 100% | 0% | tour gates assert NAVIGATION only - no gated pixel diff for most screens (cache diffs: shop tabs 9-17%, dojo/map ~17% CLOSE, pause/results pairings i…; za-nav Settings-open case unresolved: `--za-nav-verify` fails 0/5 under fixed-coordinate taps (Settings never opens; other rows are probe-coordinate… (details: BUGS.md) |
| **Quests & progress** | 🟥 | 0% | 65% | 35% | 12 CDN-fetched quest files are absent offline (`dynamic_discounts`, `promotions`, `offers_quests`, `premium_packs`, `china_quests`, `switch_quests`,…; Zone 2-7 story chains (~306 quests), the sensei arc, offers/packs and eclipse chains have NO gate or probe - only the tutorial chain is gated (BUGS.m…; the assets-only raid chain (32 quests) and `update_1_2_0_0` (149 quests) are not in the port's extracted tree at all (BUGS.md screens sweep) (details: BUGS.md) |
| **Audio** | 🟥 | 0% | 100% | 0% | - |
| **Save & input** | 🟥 | 36% | 64% | 0% | - |
| **Localization** | 🟥 | 0% | 50% | 50% | - |
| **Harness & verification** | 🟥 | 68% | 32% | 0% | - |
| **Player reports (2026-11-29)** | 🟩 | 100% (checklist) | - | - | - |
| **overall** | 🟥 | **35%** | 60% | 5% | - |

Percentages are LOC-weighted over the per-file classification (FILES in `harness/readme_status.py`): `verified` = gate-proven baseline 0 vs the original, `ported` = implemented and JS-audited without a dedicated numeric gate, `missing` = known gap (BUGS.md). The overall row is the whole tree at once, not an average of rows.

### Oracle divergences by scenario

| Scenario | Divergences | Status |
|---|---:|---|
| `challenge` | 0 | 🟩 exact |
| `boss-lynx` | 0 | 🟩 exact |
| `tournament` | 0 | 🟩 exact |
| `survival` | 0 | 🟩 exact |
| `dojo-demo` | 0 | 🟩 exact |
| `dojo-move` | 0 | 🟩 exact |

`0` = the whole fight state matches the original JS game frame by frame.

![history](https://hwindinkg.github.io/reSF2/history.svg)

### Code

| Module | Lines | Files |
|---|---:|---:|
| `core/app` | 55315 | 18 |
| `core/scene` | 49003 | 35 |
| `app/game` | 16691 | 1 |
| `core/data` | 2168 | 20 |
| `core/audio` | 1363 | 4 |
| `app/ai_golden` | 961 | 1 |
| `core/render` | 773 | 7 |
| `app/fight_controller_demo` | 706 | 1 |
| `app/ai_demo` | 689 | 1 |
| `app/fight_demo` | 679 | 1 |
| `app/move_demo` | 583 | 1 |
| `app/fighter_probe` | 498 | 1 |
| `app/scene_probe` | 435 | 1 |
| `app/texture_probe` | 398 | 1 |
| `app/anim_model_probe` | 335 | 1 |
| `app/move_probe` | 296 | 1 |
| `app/asset_explorer` | 263 | 1 |
| **total** | **131156** | |
<!-- STATUS:END -->
