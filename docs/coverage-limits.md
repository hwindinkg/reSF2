# Coverage limits (measured, 2026-12-16)

Location pixel gates cover **38 of 45** stage locations (`loc-pixel-*` gates in
`harness/gates.baseline.json`). Seven locations remain ungated:

| Location | Blocker | Evidence | Unblock |
|---|---|---|---|
| `dojo` | Training/dojo is covered by state/pose/UI/audio gates (`challenge`, `dojo-demo`, `dojo-move`), not by the `loc-pixel-*` capture harness (`--capture-idle-fight-at` is a fight-boot path). | `tutorial-real-verify` 6/0, `pose:dojo-move` 0/702, `diff:dojo-move` 0. | Add a dedicated dojo capture verb if pixel-level dojo art regression coverage is required. |
| `sakura`, `pink_lake`, `heaven`, `snowy_peak`, `waterfall` | Duel/Stranger ZONE_2..6 are not enterable offline: the Duel `В БОЙ!` button opens a frozen parchment loading screen (Duel/ZONE_2..6 shots are identical 605-621 KB parchment frames); `Stranger_INTERMISSION` crashes the JS map on a missing hidden-battle texture (`TypeError: Cannot read properties of undefined (reading 'width')`). Only Duel/ZONE_1 (`mountain`) enters. | `.harness/tmp/shot_duel_*.txt`, `.harness/tmp/oracle_sakura_test.out`, BUGS.md "Duel async zones". | Server/network-backed Duel entry, or an oracle seed/direct-fight hook for Duel zones 2..6 / hidden intermission fights. |
| `shadow_gate` | `FINAL_BATTLE/ZONE_6` (`stages.xml`) stalls on the frozen parchment loading screen across 8 OK taps. | `oracle_finalstep_0..7` all 607968 bytes; BUGS.md. | A story-state/seed path that unlocks FINAL_BATTLE beyond `postTutorial=1`. |

The four Fight-level overrides (`flying_rocks_small`, `stone_forest_thorny`,
`spaceship_thorny`, `neural_network`) were closed on 2026-12-16 using the
fight-specific oracle selector `&fight=N` and native `--fight-ordinal`:
`Challenge/ZONE_6` fight 15, `Challenge1_1/ZONE_7` fight 3,
`C3_Challenge/ZONE_7` fight 19, `C3_BOSS_TITAN/ZONE_7` fight 6.

## UI stack comparison for direct-boot scenarios

All 234 baseline gates are at 0 (`docs/status.json`). The 14
`ui:<scenario>` gates use `compare_ui.py --direct-boot`:

- The native `ScreenManager` now ports the JS `mc.aa` stack-shift rule: a
  genuine scene push shifts the covered scene out of the visible stack (depth
  1) into a native back-history, while native-only `Results(10)`/`Settings(11)`
  overlays keep the scene beneath; `pop()` restores the covered scene and
  rebuilds Dojo fresh. `screen-stack-probe` gates this model (13 checks).
- Direct-boot native scenarios start on the fight screen, while the oracle trace
  boots through Preloader -> Dojo -> Map -> Fight. The comparator anchors on the
  first shared top screen/state (campaign: `Fight 6:3` depth 1, 14 oracle boot
  transitions reported; dojo viewer: native `FightScreen(6)` maps to JS
  `Dojo(3)` because JS hosts the `FightNone` preview inside the Dojo screen,
  6 boot transitions reported).
- The anchor and every transition after it are compared in full: visible stack
  depth + per-entry id/state/active; native-only `Results(10)`/`Settings(11)`
  remain allowed by design. Measured across all 14 scenarios: `oracle-only 0`,
  `depth mismatch 0`, `per-entry mismatch 0`. Negative self-tests confirm the
  gate fails on a post-anchor extra oracle transition (rc=1) and on a missing
  anchor (rc=1).
- Navigation itself is separately gated by `ui-tour` (15/15 steps) and
  `fidelity-tour` (41/41 steps), both at 0.
- Remaining limit: the native shell still uses immediate screen switches (the
  JS transition fade/loader frame timeline — states 0/1/2/5/6 and the loader
  screen — is not replayed frame by frame), and the oracle boot-navigation
  prefix is reported rather than replayed by direct-boot scenarios.

Dialog-rod residuals were closed on 2026-12-16: the port now builds the rod with
the exact JS `Zh` composite (full 101x114 `roll_end` caps, `roll_center`
stretched to 161.4 design px, bottom cap horizontally flipped along the rod
axis, no 1.5 px offset). `ui-dialog` 3->0 (rows `bstar+0,bend+0,ctop+0,cbott+0`),
`ui-tone` 5->0 (band deltas <=0.2/255); the dialog parsers now measure the same
caption-free strip and rod rows (<=298) on both captures.
