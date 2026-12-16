# Coverage limits (measured, 2026-12-16)

Location pixel gates cover **38 of 45** stage locations (`loc-pixel-*` gates in
`harness/gates.baseline.json`). Seven locations remain ungated:

| Location | Blocker | Evidence | Unblock |
|---|---|---|---|
| `dojo` | Training/dojo is covered by state/pose/UI/audio gates (`challenge`, `dojo-demo`, `dojo-move`), not by the `loc-pixel-*` capture harness (`--capture-idle-fight-at` is a fight-boot path). | `tutorial-real-verify` 6/0, `pose:dojo-move` 0/702, `diff:dojo-move` 0. | Add a dedicated dojo capture verb if pixel-level dojo art regression coverage is required. |
| `sakura`, `pink_lake`, `heaven`, `snowy_peak`, `waterfall` | Duel/Stranger ZONE_2..6 are not enterable offline: the map `В БОЙ!` tap opens a frozen parchment loading screen (Duel/ZONE_2..6 shots are identical 605-621 KB parchment frames); `Stranger/ZONE_2` returns a blank 12.5 KB screen. Only Duel/ZONE_1 (`mountain`) enters. | `.harness/tmp/shot_duel_*.txt` / probe records; BUGS.md "Duel async zones". | Server/network-backed Duel entry, or an oracle seed/unlock hook for Duel zones 2..6. |
| `shadow_gate` | `FINAL_BATTLE/ZONE_6` (`stages.xml`) stalls on the frozen parchment loading screen across 8 OK taps. | `oracle_finalstep_0..7` all 607968 bytes; BUGS.md. | A story-state/seed path that unlocks FINAL_BATTLE beyond `postTutorial=1`. |

The four Fight-level overrides (`flying_rocks_small`, `stone_forest_thorny`,
`spaceship_thorny`, `neural_network`) were closed on 2026-12-16 using the
fight-specific oracle selector `&fight=N` and native `--fight-ordinal`:
`Challenge/ZONE_6` fight 15, `Challenge1_1/ZONE_7` fight 3,
`C3_Challenge/ZONE_7` fight 19, `C3_BOSS_TITAN/ZONE_7` fight 6.

Known non-zero baseline gates (14) are categorized in `docs/status.json`:

- **14 `ui:<scenario>` stack gates**: direct-boot `--fight` starts directly at
  the Fight screen, while the oracle trace boots through the menu→Dojo→Map→Fight
  navigation transitions; those boot transitions are therefore reported as
  `oracle-only` (15 for campaign scenarios, 7 for dojo-demo). Shared Fight state
  matches (`matched transitions depth/state mismatch: 0`); hub/map navigation is
  separately gated by `ui-tour` (15/15 steps) and `fidelity-tour` (41/41 steps).

Dialog-rod residuals were closed on 2026-12-16: the port now builds the rod with
the exact JS `Zh` composite (full 101×114 `roll_end` caps, `roll_center`
stretched to 161.4 design px, bottom cap horizontally flipped along the rod
axis, no 1.5 px offset). `ui-dialog` 3→0 (rows `bstar+0,bend+0,ctop+0,cbott+0`),
`ui-tone` 5→0 (band deltas ≤0.2/255); the dialog parsers now measure the same
caption-free strip and rod rows (≤298) on both captures.
