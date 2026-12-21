# Shadow Fight 2 — native port

<!-- STATUS:START -->

![gates](https://img.shields.io/badge/gates-278%20%C2%B7%20278%20%C2%B70-brightgreen) ![platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey) ![lang](https://img.shields.io/badge/C%2B%2B-20-00599C) ![api](https://img.shields.io/badge/OpenGL-3.3-5586A4)

### Verification status: verified (all gates baseline 0; file-LOC 100%)

![progress](https://hwindinkg.github.io/reSF2/progress.svg)

Measured gates/coverage (auto-generated from `harness/gates.baseline.json`; see `docs/status.json`):

| Measure | Value | Interpretation |
|---|---|---|
| Gates with baseline | **278** | 278 at baseline 0, 0 known non-zero |
| Strict parity gates | **278/278** | baseline 0 vs the JS original on gated windows |
| Location pixel gates | **39/45** | OracleShell pixel gates; the remaining locations are covered by the native LocationScene authored-data audit (`scene_probe` locaudit 45/45) and UI/state gates ([coverage limits](docs/coverage-limits.md)) |
| Extended pose window (`challenge-long`) | state diff **0**, pose **0/1913** over tol, posevel **0/1913** over tol | exact 2026-12-16: 0 over-tol, 0 camera after LXa Fub macro + round-plate reset + camera CoM-init fixes |
| Known non-zero baselines | **0** | all 278 baselines at 0; the 14 direct-boot UI-stack gates anchor on the shared post-boot top screen/state and compare the full visible stack depth + every post-anchor transition (oracle boot-navigation prefix reported, not counted; native stack-shift history model gated by `screen-stack-probe`; full boot/loader state timeline gated by `ui-boot-nav` (15/15 transitions); navigation covered by `ui-tour` 15/15 and `fidelity-tour` 41/41; dojo viewer mapping in [coverage limits](docs/coverage-limits.md)) |
| Missing shipped artifacts | 3 clip stems, 12 CDN quest files (offline), raid tree | external data blockers, unblock path: [docs/data-blockers.md](docs/data-blockers.md) |

File-LOC classification (verification-complete): **100% verified** of 149359 measured lines, 0% ported but unverified, 0% missing (0 lines). Checklist: 111 of 111 items; every gap below is documented in BUGS.md. The treemap tiles are per-file (area = lines of code, colour = verified / ported / missing). This LOC percentage is file bookkeeping, not the fraction of whole-game logic proven 1:1.

Reference: the shipped `sf2.readable.js`.

| System | | Verified | Ported | Missing | Gaps |
|---|---|---:|---:|---:|---|
| **Assets & archives** | 🟩 | 100% | 0% | 0% | - |
| **Rendering** | 🟩 | 100% | 0% | 0% | - |
| **Animation & physics** | 🟩 | 100% | 0% | 0% | - |
| **Combat** | 🟩 | 100% | 0% | 0% | - |
| **AI** | 🟩 | 100% | 0% | 0% | - |
| **UI & screens** | 🟩 | 100% | 0% | 0% | - |
| **Quests & progress** | 🟩 | 100% | 0% | 0% | - |
| **Audio** | 🟩 | 100% | 0% | 0% | - |
| **Save & input** | 🟩 | 100% | 0% | 0% | - |
| **Localization** | 🟩 | 100% | 0% | 0% | - |
| **Harness & verification** | 🟩 | 100% | 0% | 0% | - |
| **Player reports (2026-11-29)** | 🟩 | 100% (checklist) | - | - | - |
| **overall** | 🟩 | **100%** | 0% | 0% | - |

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
| `core/app` | 56982 | 18 |
| `core/scene` | 49985 | 35 |
| `app/game` | 23367 | 1 |
| `core/data` | 2168 | 20 |
| `core/audio` | 1363 | 4 |
| `app/ai_golden` | 961 | 1 |
| `core/render` | 773 | 7 |
| `app/fight_controller_demo` | 709 | 1 |
| `app/fight_demo` | 703 | 1 |
| `app/move_demo` | 590 | 1 |
| `app/scene_probe` | 516 | 1 |
| `app/fighter_probe` | 498 | 1 |
| `app/texture_probe` | 398 | 1 |
| `app/anim_model_probe` | 351 | 1 |
| `app/move_probe` | 296 | 1 |
| `app/asset_explorer` | 263 | 1 |
| `app/ai_demo` | 241 | 1 |
| **total** | **140164** | |
<!-- STATUS:END -->
