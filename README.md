# Shadow Fight 2 — native port

<!-- STATUS:START -->

![gates](https://img.shields.io/badge/gates-244%20%C2%B7%20244%20%C2%B70-brightgreen) ![platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey) ![lang](https://img.shields.io/badge/C%2B%2B-20-00599C) ![api](https://img.shields.io/badge/OpenGL-3.3-5586A4)

### Verification status: gated-window parity (extended window open)

![progress](https://hwindinkg.github.io/reSF2/progress.svg)

Measured gates/coverage (auto-generated from `harness/gates.baseline.json`; see `docs/status.json`):

| Measure | Value | Interpretation |
|---|---|---|
| Gates with baseline | **244** | 244 at baseline 0, 0 known non-zero |
| Strict parity gates | **244/244** | baseline 0 vs the JS original on gated windows |
| Location pixel gates | **38/45** | 7 locations coverage-blocked ([coverage limits](docs/coverage-limits.md)) |
| Extended pose window (`challenge-long`) | state diff **0**, pose **0/1913** over tol, posevel **0/1913** over tol | exact 2026-12-16: 0 over-tol, 0 camera after LXa Fub macro + round-plate reset + camera CoM-init fixes |
| Known non-zero baselines | **0** | all 244 baselines at 0; the 14 direct-boot UI-stack gates anchor on the shared post-boot top screen/state and compare the full visible stack depth + every post-anchor transition (oracle boot-navigation prefix reported, not counted; native stack-shift history model gated by `screen-stack-probe`; full boot/loader state timeline gated by `ui-boot-nav` (15/15 transitions); navigation covered by `ui-tour` 15/15 and `fidelity-tour` 41/41; dojo viewer mapping in [coverage limits](docs/coverage-limits.md)) |
| Missing shipped artifacts | 3 clip stems, 12 CDN quest files (offline), raid tree | external data blockers, unblock path: [docs/data-blockers.md](docs/data-blockers.md) |

File-LOC classification (conservative): **46% verified** of 149566 measured lines, 49% ported but unverified, 5% missing (7604 lines). Checklist: 103 of 112 items; every gap below is documented in BUGS.md. The treemap tiles are per-file (area = lines of code, colour = verified / ported / missing). This LOC percentage is file bookkeeping, not the fraction of whole-game logic proven 1:1.

Reference: the shipped `sf2.readable.js`.

| System | | Verified | Ported | Missing | Gaps |
|---|---|---:|---:|---:|---|
| **Assets & archives** | 🟥 | 41% | 45% | 15% | 3 child clip stems are absent from BOTH shipped archives (`ranged_potion_throw_weapon`, `magic_empty`, `simple_idle_anim`: RootPotion/Blackness hands… (details: BUGS.md) |
| **Rendering** | 🟥 | 0% | 70% | 30% | 7 of 45 stage locations have no pixel gate (38 gated: 34 base + flying_rocks_small/stone_forest_thorny/spaceship_thorny/neural_network via fight-spec… (details: BUGS.md) |
| **Animation & physics** | 🟩 | 97% | 3% | 0% | pose/posevel are now ZERO on every scenario (measured 2026-12-14: pose and posevel gates report 0 over-tolerance frames for ai-attack, boss-lynx/wasp…; post-6s divergence FOUND (window experiment): every campaign gate only covers the first ~6 s of a fight (native `--headless 700` = 368 state frames w…; Gc-pump RNG multiplicity: MEASURED AT PARITY on the standard window. (details: BUGS.md) |
| **Combat** | 🟨 | 92% | 8% | 0% | - |
| **AI** | 🟥 | 67% | 33% | 0% | - |
| **UI & screens** | 🟥 | 0% | 100% | 0% | tour gates assert NAVIGATION only - no gated pixel diff for most screens (cache diffs: shop tabs 9-17%, dojo/map ~17% CLOSE, pause/results pairings i… (details: BUGS.md) |
| **Quests & progress** | 🟥 | 0% | 65% | 35% | 12 CDN-fetched quest files are absent offline (`dynamic_discounts`, `promotions`, `offers_quests`, `premium_packs`, `china_quests`, `switch_quests`,…; Zone 2-7 story chains (~306 quests), the sensei arc, offers/packs and eclipse chains have NO gate or probe - only the tutorial chain is gated (BUGS.m…; the assets-only raid chain (32 quests) and `update_1_2_0_0` (149 quests) are not in the port's extracted tree at all (BUGS.md screens sweep) (details: BUGS.md) |
| **Audio** | 🟥 | 0% | 100% | 0% | - |
| **Save & input** | 🟥 | 37% | 63% | 0% | - |
| **Localization** | 🟥 | 0% | 50% | 50% | - |
| **Harness & verification** | 🟥 | 69% | 31% | 0% | - |
| **Player reports (2026-11-29)** | 🟩 | 100% (checklist) | - | - | - |
| **overall** | 🟥 | **46%** | 49% | 5% | - |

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
| `core/app` | 55673 | 18 |
| `core/scene` | 49556 | 35 |
| `app/game` | 18048 | 1 |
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
| **total** | **133424** | |
<!-- STATUS:END -->
