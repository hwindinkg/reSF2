# Shadow Fight 2 — native port

<!-- STATUS:START -->

![gates](https://img.shields.io/badge/gates-296%20%C2%B7%20296%20%C2%B70-brightgreen) ![platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey) ![lang](https://img.shields.io/badge/C%2B%2B-20-00599C) ![api](https://img.shields.io/badge/OpenGL-3.3-5586A4)

### Verification status: conservative file-LOC classification (gaps open)

![progress](https://hwindinkg.github.io/reSF2/progress.svg)

Measured gates/coverage (auto-generated from `harness/gates.baseline.json`; see `docs/status.json`):

| Measure | Value | Interpretation |
|---|---|---|
| Gates with baseline | **296** | 296 at baseline 0, 0 known non-zero |
| Strict parity gates | **296/296** | baseline 0 vs the JS original on gated windows |
| Location pixel gates | **39/45** | 6 locations coverage-blocked ([coverage limits](docs/coverage-limits.md)) |
| Extended pose window (`challenge-long`) | state diff **0**, pose **0/1913** over tol, posevel **0/1913** over tol | exact 2026-12-16: 0 over-tol, 0 camera after LXa Fub macro + round-plate reset + camera CoM-init fixes |
| Known non-zero baselines | **0** | all 296 baselines at 0; the 14 direct-boot UI-stack gates anchor on the shared post-boot top screen/state and compare the full visible stack depth + every post-anchor transition (oracle boot-navigation prefix reported, not counted; native stack-shift history model gated by `screen-stack-probe`; full boot/loader state timeline gated by `ui-boot-nav` (15/15 transitions); navigation covered by `ui-tour` 15/15 and `fidelity-tour` 41/41; dojo viewer mapping in [coverage limits](docs/coverage-limits.md)) |
| Missing shipped artifacts | 29 move stems without clips (3 base + 26 CDN/_UNUSED_), 12 CDN quest files, raid tree, 3 location dirs (offline) | external data blockers; skip parity measured, content absent; unblock path: [docs/data-blockers.md](docs/data-blockers.md) |

File-LOC classification (conservative): **53% verified** of 160306 measured lines, 42% ported but unverified, 5% missing (7375 lines). Checklist: 106 of 113 items; every gap below is documented in BUGS.md. The treemap tiles are per-file (area = lines of code, colour = verified / ported / missing). This LOC percentage is file bookkeeping, not the fraction of whole-game logic proven 1:1.

Reference: the shipped `sf2.readable.js`.

| System | | Verified | Ported | Missing | Gaps |
|---|---|---:|---:|---:|---|
| **Assets & archives** | 🟨 | 71% | 15% | 14% | 29 moves.xml clip stems have no clip in EITHER shipped animation archive (3 base: `ranged_potion_throw_weapon`, `magic_empty`, `simple_idle_anim`; pl… (details: BUGS.md) |
| **Rendering** | 🟥 | 0% | 73% | 27% | 6 of 45 stage locations have NO OracleShell pixel gate (39 gated): `dojo` is covered only by state/pose/UI gates; the 5 Duel/Stranger locations (`sak… (details: BUGS.md) |
| **Animation & physics** | 🟩 | 97% | 3% | 0% | Gc-pump RNG draw multiplicity is directly measured only on the standard window; `challenge-long` is covered by state diff 0 but has no standalone dra… (details: BUGS.md) |
| **Combat** | 🟨 | 92% | 8% | 0% | - |
| **AI** | 🟥 | 67% | 33% | 0% | - |
| **UI & screens** | 🟥 | 0% | 100% | 0% | UI navigation is gated (`ui-tour`, `fidelity-tour` 41/41); targeted mask/ink/layout gates pass for pause title/icons (`ui-pause-overlay`), results ro… (details: BUGS.md) |
| **Quests & progress** | 🟥 | 53% | 12% | 34% | 12 CDN-fetched quest files are absent in the shipped snapshot (`dynamic_discounts`, `promotions`, `offers_quests`, `premium_packs`, `china_quests`, `…; raid chain (`raid_quests`, `update_1_2_0_0`) is absent from the shipped snapshot; `RaidsSupport=0` JS/native source parity and skip behavior are veri… (details: BUGS.md) |
| **Audio** | 🟥 | 0% | 100% | 0% | - |
| **Save & input** | 🟥 | 38% | 62% | 0% | - |
| **Localization** | 🟥 | 52% | 0% | 48% | `core/app/lang_table.hpp` verified by `lang-tables-probe`: 10/10 tables parse with JS Map.set last-wins duplicates (`dlgCNY24_Story_Sensei2` last val… (details: BUGS.md) |
| **Harness & verification** | 🟨 | 72% | 28% | 0% | - |
| **Player reports (2026-11-29)** | 🟩 | 100% (checklist) | - | - | - |
| **overall** | 🟥 | **53%** | 42% | 5% | - |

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
| `core/app` | 57939 | 18 |
| `core/scene` | 49985 | 35 |
| `app/game` | 23467 | 1 |
| `core/data` | 2204 | 20 |
| `core/audio` | 1363 | 4 |
| `app/ai_golden` | 1099 | 1 |
| `core/render` | 773 | 7 |
| `app/fight_controller_demo` | 709 | 1 |
| `app/fight_demo` | 703 | 1 |
| `app/move_demo` | 590 | 1 |
| `app/texture_probe` | 582 | 1 |
| `app/scene_probe` | 516 | 1 |
| `app/fighter_probe` | 498 | 1 |
| `app/anim_model_probe` | 381 | 1 |
| `app/move_probe` | 296 | 1 |
| `app/asset_explorer` | 263 | 1 |
| `app/ai_demo` | 241 | 1 |
| **total** | **141609** | |
<!-- STATUS:END -->
