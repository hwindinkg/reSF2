# Coverage limits (measured 2026-12-16; re-audited 2026-12-23)

Location pixel gates cover **39 of 45** stage locations (`loc-pixel-*` gates in
`harness/gates.baseline.json`). Six locations remain ungated:

| Location | Blocker | Evidence | Unblock |
|---|---|---|---|
| `dojo` | Training/dojo is covered by state/pose/UI/audio gates (`challenge`, `dojo-demo`, `dojo-move`), not by the `loc-pixel-*` capture harness (`--capture-idle-fight-at` is a fight-boot path). | `tutorial-real-verify` 6/0, `pose:dojo-move` 0/702, `diff:dojo-move` 0. | Add a dedicated dojo capture verb if pixel-level dojo art regression coverage is required. |
| `sakura`, `pink_lake`, `heaven`, `snowy_peak`, `waterfall` | Duel/Stranger ZONE_2..6 are not enterable offline: the Duel `В БОЙ!` button opens a frozen parchment loading screen (Duel/ZONE_2..6 shots are identical 605-621 KB parchment frames); `Stranger_INTERMISSION` crashes the JS map on a missing hidden-battle texture (`TypeError: Cannot read properties of undefined (reading 'width')`). Only Duel/ZONE_1 (`mountain`) enters. | `.harness/tmp/shot_duel_*.txt`, `.harness/tmp/oracle_sakura_test.out`, BUGS.md "Duel async zones". | Server/network-backed Duel entry, or an oracle seed/direct-fight hook for Duel zones 2..6 / hidden intermission fights. |

Status 2026-12-23: `scene_probe` now loads all 45 shipped stage directories
through the native `LocationScene` (`[locaudit] RESULT 45/45 locations loaded`)
and confirms the 3 missing res dirs are absent on disk
(`[locaudit] missing-dir parity: 3/3`). That is a data-load audit ONLY
(layers > 0, arena width > 0): the 5 Duel/Stranger locations (`sakura`,
`pink_lake`, `heaven`, `snowy_peak`, `waterfall`) remain **not visually
verified** against OracleShell (the offline JS loader throws
`TypeError: Cannot read properties of null (reading 'length')` and has no valid
frame to diff), and `dojo` is covered by state/pose/UI/audio gates rather than a
location pixel diff.

UI pixel status (2026-12-23): `ui-pixel-pairs` is a coarse 10-screen similarity
gate (16x9 grid cell mean-absolute-difference <= 100/255; measured worst 96.3
for the shop pair, settings 26.6). It is **not** strict pixel parity: the
native shop captures carry the tutorial callout and lack the oracle item-detail
panel (different states), unrelated OracleShell screens score 96-149 so the
bound only rejects gross layout/asset breakage.

Targeted pixel gates added 2026-12-23 (over the same fresh fidelity-tour
captures, vs the shipped OracleShell shots):
- `ui-pause-overlay`: bright-mask IoU of the Pause title and 4-icon row
  (same pause UI over a different fight): title 0.956, icons 0.936.
- `ui-results-layout`: row label height/x/width, star-row icon/exp/coin
  centres, title/rows/buttons masks vs `oracle_results_c.png`. This locked a
  real typography/layout bug fixed 2026-12-23: result row labels used a fixed
  `0.5` glyph scale (assumed en menu BMF eF=100) instead of
  `ui_ua_scale(app,50)=(50/eF)*ea_a1` (ru eF=75), and row/star x positions used
  unscaled screen constants. Measured before: row label ink 20 px (oracle 28),
  PRIZE width 75 (oracle 103), star-left icon centre 446 (oracle 413.5), exp
  value left 482 (oracle 456), star-right coin centre 822 (oracle 825).
  After: label 27/28 px, x 417/417, PRIZE 100/103, star icon centre 413.5/
  413.5, exp 454/456, coin 825/825, title IoU .970, rows(dil3) .810.
- `ui-settings-text`: RU settings-dialog INK/layout gate vs
  `oracle_settings_a.png` (fidelity-tour `settings.png`): six flat-color text
  elements (title `Z.W6`, rows Sound/Music/Credits/Language, Back `Z.sc`)
  inside tight boxes excluding icons/rails/plates; pass = bbox delta <=3 px
  and dil2 IoU >=0.80. Measured 2026-12-23: bbox_delta=2, min_iou=0.871.
  The earlier bright-pixel mask (IoU 0.985/0.956) was dominated by the
  parchment panel and missed a real bug: native drew the settings title/rows/
  back at 1.5-2x the original size and misaligned vertically (fixed
  2026-12-23 in `draw_js_text_node`: JS `Qh` scale `fontSize/eF`, dialog
  `node.la(c)` and Bb `Pb(150)` parent scale, tight-ink `xv/uY` alignment,
  `CF(true)` cap-glyph clamp, initial-open vs `Oyb()` fonts/sizes).
- `ui-lang-pixels` (script gate, baseline 0): all 10 languages' initial-open
  settings dialog vs OracleShell captures (`reference/traces/ui/oracle_lang_
  <lang>_a.png`, ru uses `oracle_settings_a.png`): title/4 rows/back ink
  bbox delta and dil2 IoU. Measured 2026-12-23: langs=10/10, max_bbox=2,
  min_iou=0.861 (ko lang), 0 fails. Native glyph AA is visibly sharper than
  the JS WebGL glyph filter (native ink core has more exact-color pixels), so
  the gate measures ink bbox + dilated mask IoU rather than exact per-pixel
  equality; title/rows/back bboxes match the oracle within 1-2 px in every
  language. `lang-tables-probe` separately verifies 10/10 language tables
  (last-wins duplicate, cycle/t9, fallback).

Additional targeted ink/layout gates added 2026-12-23 (same fidelity-tour
captures):
- `ui-shop-detail-text`: `shop_tab1.png` vs `oracle_shop_tab1.png` right
  detail panel title (`Ножи`) and stat value (`5`). Fixed two hardcoded
  screen-scale bugs in JS `Ne.ba`/`fi.ba`: item title used 0.85 (drew
  128x35 px 15 px high vs oracle 90x25) and stat value used 0.9 (24 px vs
  oracle 15); now JS-exact `ua(cw*.2)/eF`, `mk()` multiline cap-clipped fit,
  `ua(cw*.16)/eF`, `Fa(cw*.3, stat_h*.6)`, tight-ink alignment. Measured:
  title delta 1 / IoU 0.928, stat delta 1.
- `ui-map-texts`: `map_zone1.png` vs `oracle_map_zone1.png` FIGHT caption,
  bottom zone label and right info panel. Fixed FIGHT caption scale (used
  `lab_box_h/100` instead of `ua(106.4)/eF * btn_node_scale`) and color
  (`H5(0)` = black, was dark brown); bottom `Ur.Dk` zone label scale/fit/top
  alignment; map panel title, pips label, difficulty label and reward badges
  (`Ne`/`Xr`/`Wc`/`Ig`) all used `px/100` instead of `px/eF`, and `pk.ba`
  reward cursor omitted `ea.a1` in the `Wc` label height (reward row 8 px too
  low). Measured: fight delta 1 / IoU 0.913, zone delta 1 / IoU 0.925, title
  top 0, line2/3 centre 0.5, price box delta 1.
- `ui-dojo-rail`: BOTH `dojo_hub.png` vs `oracle_dojo_hub.png` (collapsed
  nav-rail `МЕНЮ`) and `dojo_menu_open.png` vs `oracle_dojo_menu_open.png`
  (expanded column rail at the bottom). Fixed `gk.ba` case 1 `Lx.Sk()`
  tight-ink fit into 0.6a x 0.6c (no `ea.a1`; was 93x21 px vs 85x19), AND
  `gk.JT` rail rect `Sp + yI*(nav_col_h - rail_h/2)` (was `- rail_h`,
  putting the expanded rail 20 px too high); collapsed uses exact layout
  `x=nav_x, y=Sp, w=nav_w, h=rail_h`. Measured: collapsed delta 0 / IoU
  0.950; expanded delta 1 / IoU 0.975 (old expanded ~20 px off).
- `ui-hud-texts`: shared top-bar HUD on `map_zone1.png` vs `oracle_map_zone1.png`
  (same level 1 / money 0 / gems 50 / full energy): level/money/gem white
  digits and orange energy-bar span. Fixed `wr/xr/yr` (`za.odb`/`wr.layout`/
  `xr.layout`/`yr.layout`): digits use `ua(a*.9)*ea.a1/menu_eF` (old `/100`
  assumed eF=100; ru digits were 0.75x, 17 px vs 23), `Oj()` tight ink
  widths, `wL(10)` pad for the money/gem labels, `xr` node width includes its
  220 px `Xc` hitbox, `yr` width includes the Xc right edge, AddMoney centre
  uses the unscaled `Fg.Y.za()/2` source width 116, and the `Energy_Bar` fill
  sprite is drawn with its trimmed-frame scale/offset (was stretched across
  the 246-wide base). Measured: level d1/.901, money d0/.927, gem d1/.923,
  energy d0/.954; whole top bar visually matches oracle.
- `ui-lang-dojo` (script gate, baseline 0): all 10 languages' settled Dojo hub
  (`SF2_DOJO_SHOT` in `--settings-lang-probe`) vs OracleShell captures
  (`reference/traces/ui/oracle_lang_dojo_<lang>.png`): white HUD level/money/
  gem digits, orange Energy_Bar span, and the localized nav-rail `menu`
  label. Measured: langs=10/10, max rail delta 3 (ko thin AA strokes) min
  rail IoU 0.862, max HUD delta 1 min HUD IoU 0.862, energy delta 0 / IoU
  0.950. This verifies the HUD scaling/kerning layout across all language
  fonts, not just RU.
- `ui-profile-tabs`: `profile_tab0.png`/`profile_tab1.png` vs
  `oracle_prof_tab0/1.png`: tab0 `ProfileNoPerks`/`profileNoSkills` empty
  blocks and tab1 `Блок` Yr title + VIEW `Bb` caption. Fixed
  `profile_layout` gap using viewer WIDTH*.03 (was height*.03, shifting both
  side panels 4 px), `info_panel_h` (non-gg) side panels, Yr content insets,
  `Tm`/`as`/`bs`/`is`/`$r` text scales (`ua(w*.2)` etc. via `ea.a1/menu_eF`,
  old `/100`), exact ink-centred multiline helper, `$r.Ku` rich block, and
  `Bb` VIEW plate/caption geometry (`profile_bb_metrics`). Measured:
  left0 d1/.960, right0 d1/.947, title1 d1/.940, caption1 d1/.950.
- `ui-shop-tabs`: `shop_tab4.png`/`shop_tab5.png` vs OracleShell
  `oracle_shop_tab4_new.png`/`oracle_shop_tab5_new.png` (default fresh
  level-1 Ranged/Magic rows). Fixed `shop_visible_items` PackLabel visibility:
  the 20 packs shipped offline are treated as downloaded (`GOa`/`UOa` adds
  their labels to `R$`), so pack-gated rows render instead of the locked
  copy; fixed `Ne.Vc` multiline title wrap. Measured tab4 title d0/.940
  stat d0/.871, tab5 title d1/.936 stat d1/.837.
- `ui-shop-badge` (script gate): native `--shop-tab-badge-probe` vs
  `oracle_shop_upgrade.png` badges, normalized by button node scale
  `c=bar_h/190` (OracleShell pointer-fine `un=false` 1.2 vs native mobile
  `un=true` 1.5 layout factors cancel). Fixed `Dg` placement from top-right
  to bottom-right `(58,36)*c`, elliptical >=10 frame aspect, icon 65*c, and
  label `ua(52)*ea.a1/eF` with `-2*c` single-digit shift (old `/100`).
  Measured normalized dx 57.53/56.75, dy 35.14/34.28, w 58.99/59.28,
  h 58.99/58.56 (threshold 2.5).
- `ui-shop-pack-state` (script gate): controlled level-10 seed
  (`Level=10`, `ShowUpgrades=1`, owned `ARMOR_ROBE` tier 200) vs
  `oracle_shop_state.png`. Fixed `shop_tab_new_count` to JS `eMa`/`yj`
  semantics (active/visible, non-empty downloaded pack label, level match,
  `SilentRecieve==0`; no ownership requirement), added `Ypb` initial/new-item
  selection (max `BonusPrice`, then `Price`; `WEAPON_SUPER_AXES` row 13) with
  `Gg.jj` scroll focus, and fixed shop title multiline wrap, price plate
  `Bb` node scale/label (`cw0/600`, art `cw0 x 166.5`), and stat bar geometry
  (`bxx=cx0+stat_h`, `bww=cw0-stat_h`). Measured badges 2,2,1,1,0 = oracle,
  title d1/.958, stat d1/.880, price d0/.891, badge tabs [0,1,2,3] both.
- `ui-shop-discount` (script gate): native `--shop-discount-probe` with a
  live 25% `Discount` offer on `WEAPON_KNIVES` (same fresh seed as
  `oracle_shop_l1.png`) vs OracleShell `oracle_shop_discount.png`. Fixed
  `ns.j5` cell stripe to its natural `765x114` local `pieces/Stripe` image
  scaled by `cell_scale` and clipped by the `Gg` scroller mask (old code
  scaled it to the 40-unit strip and drew a dark-brown centred fitted
  label), and drew `hqa = new ea(...)` `-25%` as default `Qh` white text at
  `fontSize = charset.eF` (no `ea.a1`, left/top `Ia(1)`, no `mk()` fit).
  Also fixed remaining hardcoded font-scale fallbacks to JS formulas:
  HUD `num_scale` -> `ui_ua_scale(widget_h*.9)`, VS intro names
  `80*ea.a1/eF`, perk stack count `ic.scale*hud_c` (JS `sC` keeps default
  `eF`; `PerkIcons.FontScale` is unused), shop stat/price fallbacks ->
  `ui_ua_scale` with `ea.a1` conversion. Measured: title d1/.942, stat
  d1/.841, price d0/.946 (discounted `37`), discount label d1/.865,
  stripe d4/.952 (4 px right-clip width difference from the shop viewer).
- `ui-lang-map` (script gate): non-RU localized Map screen parity for
  en/de/fr/ja/ko: native `--act-probe map` with a `CurrentUser Language`
  save vs fresh OracleShell `oracle_lang_map_<lang>.png` captures. Checks
  localized `menu`, right-panel title/bodyguards/difficulty, `startFight`
  (`FIGHT!`/`KÄMPFT!`/`COMBATTEZ!`/`戦闘開始！`/`결투!`) and bottom zone
  label. Caught/fixed `loc()` plain-key path bypassing JS `Cc.ln` markup
  handling: a plain translation carrying `<size=90>COMBATTEZ!</size>` (fr
  `startFight`) rendered raw markup on the button. Measured langs=5/5,
  max_d=3, min_iou=0.862 (ko rail; ja bodyguards 0.871; all map text boxes
  delta <=1 except ko rail 3).
- `ui-lang-shop` (script gate): non-RU localized Shop right-panel parity
  for en/de/fr/ja/ko: native `--shop-state-probe` with a `CurrentUser
  Language` save vs fresh OracleShell `oracle_lang_shop_<lang>.png`. Checks
  localized item title (`Knives`/`Messer`/`Couteaux`/`ナイフ`/`나이프`), stat
  value and price plate ink. Measured langs=5/5, max_d=1, min_iou=0.835
  (ko stat).
- `ui-map-survival` (script gate): native `--act-probe map` with the exact
  oracle `?battle=Survival` seed vs `oracle_map_surv.png`: node label
  (`Qr` `ua(60)` + `ea.a1/menu_eF` + `Ia(128)` centred), survival labels
  (`nk` `ua(a*.16*.8)`, `Ia(128)` centre both, colour 84/48/27), badge row
  (`ci.ba`/`Ig.ba` `(body_w-g)*.16`, tight ink width, per-item icons).
  Measured: node d1/.912, title d0/.947, min/max labels d0/.974 d1/.951,
  digits d1/.966 d1/.957.
- `ui-profile-achiev` (script gate): native `--achiev-probe` vs
  `oracle_prof_tab2.png` row0: Yr title, `as` description centre/leading,
  `sq` rich reward line exact inline image size/advance, `is` counters.
  Measured: title d0/.937, desc d1/.856, reward d2/.783, reward number
  d2/.673, counters d1/.911 d1/.932 (thresholds d<=3, IoU>=.55 small digit).
- `ui-shop-badge` (script gate): native `--shop-tab-badge-probe` vs
  `oracle_shop_upgrade.png` badges, normalized by button node scale
  `c=bar_h/190` (OracleShell pointer-fine `un=false` 1.2 vs native mobile
  `un=true` 1.5 layout factors cancel). Fixed `Dg` placement from top-right
  to bottom-right `(58,36)*c`, elliptical >=10 frame aspect, icon 65*c, and
  label `ua(52)*ea.a1/eF` with `-2*c` single-digit shift (old `/100`).
  Measured normalized dx 57.53/56.75, dy 35.14/34.28, w 58.99/59.28,
  h 58.99/58.56 (threshold 2.5). Note: `shop_tab_new_count` still uses the
  port's owned-item approximation instead of JS transient `yj` flags, and
  PackLabel visibility differs from the oracle pack-seeded default state.
- BMFont kerning blocks (ru/ja/ko menu + ru settings fonts) are now parsed
  into `font::kernings` and applied by the JS-exact text helper
  (`Qh.print` pair advance); `asset-decoders` hashes them too
  (`fonts=22/22 exact`). Ru title/zone word width now matches within 1 px
  (was 4 px wide on `Перерождение`). `font.hpp` remains `ported` (header
  declaration only); `font.cpp` stays `verified`.

Still NOT pixel-gated: fight HUD/attack/hit/block frames (behaviour and pose
state are gated by `diff:*`/`pose:*` gates), results/fight background states,
and localized text on non-settings screens across the 10 languages.

`shadow_gate` is now gated (`loc-pixel-shadow_gate`) using a real OracleShell
FINAL_BATTLE in-fight frame (`oracle_fight_shadow_gate.png` from
`oracle_fv10.png`) captured with the story-state seed that reaches
`FINAL_BATTLE` (Shogun final save + six `BOSS_HARDMODE` wins + `Power=10`).
Native `--capture-idle-fight-at` `FINAL_BATTLE`/`ZONE_6`/`shadow_gate` matches
the oracle background patches (left-mid 13.5, sky-left 1.5, ground-right
13.9, bound 150).

The four Fight-level overrides (`flying_rocks_small`, `stone_forest_thorny`,
`spaceship_thorny`, `neural_network`) were closed on 2026-12-16 using the
fight-specific oracle selector `&fight=N` and native `--fight-ordinal`:
`Challenge/ZONE_6` fight 15, `Challenge1_1/ZONE_7` fight 3,
`C3_Challenge/ZONE_7` fight 19, `C3_BOSS_TITAN/ZONE_7` fight 6.

## Asset decoder parity (2026-12-23)

`asset-decoders` (script gate, baseline 0) runs `texture_probe` and compares
native decoded/parsed output against independent references:
- WebP: `arena.7995a5ab.webp` -> arena_atlas.png, `dojo.b920e18e.webp` ->
  dojo_atlas.png: exact RGBA vs Pillow/libwebp, maxdiff 0.
- PNG: `fight/ui.62bee150.png` (indexed/palette) -> decoded_fight_ui.png:
  exact RGBA vs Pillow, maxdiff 0.
- DDS BC3: 3 shipped item icons (`items/images-1x/img_bag_*`) -> decoded PNG:
  exact RGBA vs Pillow, maxdiff 0 (found and fixed the DDS BC2/BC3 alpha
  overwrite bug: all 922 item icons decoded with alpha=255 opaque black).
- KTX/ASTC: 5 shipped samples covering 5x4, 8x6, 8x8, 12x12 blocks vs
  `texture2ddecoder.decode_astc` (independent ASTC decoder; BGRA swap +
  vertical flip normalized): 5/5, max per-channel diff <=1 LSB (ASTC decoder
  rounding), 0 pixels differing by >1.
- BMFont: all 22 shipped `.fnt` files parsed independently in Python and
  compared by FNV-1a over every field (line_height/base/scale/size/page +
  every char id/x/y/w/h/xoffset/yoffset/xadvance): 22/22 exact.
- Atlas JSON: all 145 shipped atlas JSONs parsed independently in Python and
  compared by FNV-1a over meta + every frame (name/x/y/w/h/rotated/trimmed/
  sourceSize/spriteSourceSize): 145/145 exact.
- Synthetic DDS DXT1/DXT3/DXT5 (`--decode-file` vs Pillow): 3/3 exact; covers
  BC1 4/3-color, BC2/BC3 forced 4-color with c0<=c1, and alpha interpolation.
  This found and fixed a real DDS bug: `decode_bc1_block` used the 3-color
  (black index 3) branch for BC2/BC3 blocks with c0<=c1, although BC2/BC3
  must always use 4-color interpolation.
- Synthetic KTX ETC1 / ETC2 RGB / ETC2 RGBA (EAC) / ETC2 punchthrough alpha1
  blocks vs `texture2ddecoder`: 4/4 exact on visible RGB+alpha (ETC2A1
  transparent pixels have unspecified RGB per spec and are ignored). This
  found and fixed three real ETC bugs in `core/data/ktx.cpp`: wrong modifier
  table order (all ETC colors wrong), ETC block write offsets used block
  index instead of `bx*4/by*4` (blocks overlapped), and ETC2 RGBA alpha was
  overwritten by the color fetch (opaque instead of EAC alpha).

`core/data/webp.cpp`, `png.cpp`, `dds.cpp`, `texture.cpp`, `ktx.cpp`,
`font.cpp`, `atlas.cpp` are now `verified` because of this dedicated
baseline-0 gate. Shipped assets contain only ASTC KTX and BC3 DDS, so the
synthetic samples are the coverage for ETC1/ETC2 and BC1/BC2 branches;
font/atlas headers remain `ported` declarations.

## UI stack comparison for direct-boot scenarios

All 283 baseline gates are at 0 (full run 2026-12-23) (`docs/status.json`). The 14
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
- The JS transition frame timeline is ported in `ScreenManager::advance_transition`:
  `EnterSingle` (0:2 -> 0:3), `PushNoLoader` (`[old5,new0] -> [old6,new1] ->
  [old6,new2] -> [new3]`), and `PushLoader` (`[old5,loader(-1):3] -> [new0] ->
  [new2] -> [new3]`), with the loader screen entry id -1 as in the oracle trace.
  `ui-boot-nav` (`--boot-nav-probe --dump-ui`) compares the full 15-transition
  boot/navigation trace (`[]` -> Preloader 0:2/0:3 -> Dojo TKa -> Map loader ->
  Fight loader) against `reference/traces/ui/oracle_boot_nav.jsonl`: matched
  15/15, depth=0, state=0, native-only=0, oracle-only=0.
- `ui-boot-nav` also gates the per-state tick durations and screen `t`
  values: the native trace matches the oracle 15/15 with `tick=0` and
  `time=0` mismatches (`--timing`: every transition tick equal, screen `t`
  within 0.002). The JS `ae` transition state machine (kind 0/1/3, `QQ`/
  `ot`/`GQ` durations, double fixed-step accumulation) is ported in
  `ScreenManager::advance_transition`. The default/visible `App::boot` now runs
  the real boot timeline (`--boot-timeline-probe --dump-ui` generates async
  empty stack -> Preloader at frame 21 -> `0:2` tick 22, `0:3` tick 37 ->
  Dojo TKa at frame 142 -> `0:5/3:0` tick 143, `0:6/3:1` tick 144,
  `0:6/3:2` tick 204, Dojo3 tick 220); gate `boot-timeline` compares this
  exact 7-transition prefix against `oracle_boot_nav.jsonl` (state=0, tick=0,
  time=0). Hidden driver probes retain the documented fast Dojo boot for
  deterministic direct-boot scenarios. The loader holds in the staged
  boot-nav trace (Map 53 / Fight 65 active updates incl. the first frame, gaps
  52/64) are calibrated to the measured oracle async load holds because native
  assets preload synchronously.

## Oracle-backed quest differential

`quest-oracle-diff` (`--quest-oracle-diff-probe`) starts from the exact seed XML
the OracleShell run used (`reference/traces/ui/oracle_quest_zone2_seed.xml`,
post-tutorial + `ZONE_2|BOSS_HERMIT|` override + `ZONE_1|BOSS_LYNX|6:1`), fires
`ApplicationStart`/`SessionStart` and `FightEnter ZONE_2|BOSS_HERMIT|1` in
interactive mode so the `Regular` dialog parks the serialized chain exactly like
JS: the `Zone2Guard1Greetings` Users variable is absent before dialog dismiss
and becomes `1` after pressing the button. The resulting save snapshot
(`reference/traces/native_quest_zone2_save.xml`) is diffed against the real
OracleShell savegame XML (`?probe=save` with scripted navigation + dialog OK;
`reference/traces/ui/oracle_quest_zone2_save.xml`): canonical
`Variable`/`Battle`/`Quest`/`Offer` rows plus `MapFocus` (19) match exactly,
including the 5 added Users variables, 5 Zone2 Battle records, normalized
`MapFocus="ZONE_2|BOSS_HERMIT"` and the `DailyOffer_3_4` offer row; the Offer
Timer row matches by name with 1–2 s frozen-clock tolerance. The earlier
save-writer Battle
`Locked`/`Hidden`/`ReplayCount` materialization mismatch was fixed with
presence flags (`has_locked`/`has_hidden`/`has_replay`).

`quest-oracle-cypher` (`--quest-oracle-cypher-probe`) covers a second shipped
chain on a Zone7 seed: `ApplicationStart` runs `ZONE_7_unlock_exception`
(ShowBattle Survival/BOSS_TITAN/Tournament, ToggleBattle Tournament on,
AttachQuestFile zone_7/story, promo/survival vars), `FightEnter
ZONE_7|MINIBOSS_SHROUD|1` starts the two-dialog `Zone7_Cypher_Lecture1` chain
(Cypher -> Kali), and the Users var stays absent across both dialogs and
becomes `1` after the second OK. Its native snapshot
(`reference/traces/native_quest_zone7_cypher_save.xml`) matches the
OracleShell savegame (`oracle_quest_zone7_cypher_save.xml`, scripted
tap-through then menu/map save flush): 18/18 canonical rows (incl. MapFocus
and Offer), delta 0, and both deltas add the same 5 Users vars + 3 Zone7
Battle records + Offer/Timer.
This differential
caught the `ToggleBattle` semantics bug: JS `Ho` sets `Hidden = !Toggle("on")`
idempotently on an existing record (not a flip); fixed so `ZONE_7|Tournament`
ends `Hidden="0"` like the oracle.

`quest-oracle-challenge` (`--quest-oracle-challenge-probe`) adds a third
oracle case on the `ZONE_2|BOSS_HERMIT|1` seed with wins
`ZONE_1|BOSS_LYNX|6` and `ZONE_2|Tournament|6`: `FightEnter` parks two Regular
dialogs (`Zone2ChallengeUnlock` and `Zone2Guard1Greetings`), neither effect is
applied while parked (`Challenge` stays locked, Guard1 Users var absent), and
two Right-button dismisses unlock `ZONE_2|Challenge`, set
`MapFocus="ZONE_2|Challenge"` and write `Zone2Guard1Greetings=1`. Its native
save (`reference/traces/native_quest_zone2_challenge_save.xml`) equals the
OracleShell savegame (`oracle_quest_zone2_challenge_save.xml`) on 18/18
canonical rows incl. MapFocus and Offer, delta 0 (Timer 1 s tolerance). This caught the `MapFocus` write
divergence: JS `m5` persists `hb.jCa()` = `zone|battle` (no fight index), so
`SetMapFocus` and map-node selection now normalize to `zone|battle`.

`quest-oracle-loss` (`--quest-oracle-loss-probe`) covers the Zone7
`Shroud_Loss` chain on a real OracleShell fight resolution: seed `ZONE_1`
override + `ZONE_6|BOSS_SAMURAI_INTERMISSION|1:1`, boot Shroud dialog, fight
`ZONE_7|MINIBOSS_SHROUD|1` (the oracle AI wins in ~35 s; the quest condition
matches `?Fight[_$Fight].Name` without a result guard), seven dialogs
(Cypher/Kali before and after the 100-frame Wait), `ShowBattle`+
`ToggleBattle` Tournament and `SetMapFocus="ZONE_7|Tournament"`. The probe
runs the chain interactively: 10 Users vars written before the first parked
dialog, the Wait suspends/resumes after 120 ticks, and all 7 dialogs dismiss;
native save equals the OracleShell save on 27/27 canonical rows (incl.
MapFocus and Offer), delta 0 (Timer 1 s tolerance). (Oracle probe capture needed a temporary local
`probeTicks` timer raise; `reference/runner/trace.js` and `www/trace.js`
were restored to the original hash `32BF23A6…`.)

Offer/SceneLoaded coverage (all four oracle cases): the probes now fire the
first Dojo `SceneLoaded` after `ApplicationStart`/`SessionStart`. The oracle
save's `CheckOffersStartOnSessionStart` starts `DailyOffer_3_4`
(`<Offer Name="DailyOffer_3_4" StartCount="1" State="JustStarted" />`) and
writes `OfferTimer_DailyOffer_3_4` (`T0=1720000000` + 72000 s). The native port
now persists `<Offers>` rows (`WarriorSave::offers` parse/writer + quest
engine `load_persisted_save_state`/`persist_offers`) and resolves
`?Pack[<name>].IsAvailable` through the same config_cdn PlatformID="3"
first-per-name set used for moves (`game_pack_available`), so `Pack[CLANS]`
= `1` and the offer actually starts. Gates compare `Offer` rows exactly and
`Timer` names exactly with EndTime tolerance ≤ 5 s for the frozen-oracle-clock
elapsed difference (measured 1–2 s). The cypher oracle capture was refreshed
with an extra Map→Dojo navigation so its deferred profile save includes the
offer (`oracle_quest_zone7_cypher_save.xml`); all four gates now compare
19/18/19/27 canonical rows respectively with delta 0.

Probe determinism fix: `tutorial-real-verify` was flaking under `--full --jobs 2`
(`dojo=FAIL` while the parallel pool loaded the CPU: the wall-clock accumulator
ran several fixed steps per presented frame, so frame-boundary polling missed
the transient Dojo screen). `App::set_single_fixed_step(true)` forces one
1/60 s fixed step per frame in interactive mode without enabling headless
dialog draining; the tutorial probe enables it, and the full `--jobs 2` run now
passes `tutorial-real-verify` live (6 pass, 0 fail).

`quest-oracle-guard2` (`--quest-oracle-guard2-probe`) adds the follow-up Zone2
story chain on the `fight=2` seed (`battle=BOSS_HERMIT&battleZone=ZONE_2&
fight=2&wins=ZONE_1|BOSS_LYNX|6:1`): `FightEnter ZONE_2|BOSS_HERMIT|2` opens
the `NAME_BUFFALO` dialog (`Zone2Guard2Greetings`), the variable stays absent
while parked and becomes `1` after the dialog's `<Fight>` button is dismissed;
the oracle save also carries `Offer`/`OfferTimer` from Dojo `SceneLoaded`.
Native equals oracle on 19/19 canonical rows (incl. Offer/MapFocus), delta 0,
Timer delta 1 s.

`quest-oracle-fightsleft` (second phase of `--quest-oracle-loss-probe`) captures
the previously missing ChangeTab `Map→Profile` `FightsLeftReminder` branch.
The oracle run replays Zone7 Shroud_Loss (which sets `Title_Assistant` /
`Avatar_Assistant_*`, so the Multiline dialog 290 renders correctly — with
empty assistant vars it crashes its own layout and is unclickable), then opens
the menu on the Map and taps Profile: `FightsLeftReminder` sets
`TournamentsLeftReminderFlag=0` / `ChallengesLeftReminderFlag=0`, shows the
Kali reminder (`dlgFightsLeftReminder`), the Left button (`ПОЗЖЕ`) runs
`ChangeScene` to the Profile, and a Profile→Dojo navigation flushes the
profile save. The native probe fires `ChangeTab Map->Profile` after the
Shroud_Loss chain, checks the Multiline dialog and flag writes, presses the
Left button and writes `native_quest_zone7_fightsleft_save.xml`; it equals the
OracleShell save on 28/28 canonical rows (Variable/Battle/Quest/Offer/MapFocus),
delta 0, Timer delta 1 s.

`quest-oracle-cypher-challenges` (`--quest-oracle-cypher2-probe`) covers the
Zone7 `Cypher_challenges` FightEnter chain on the seed with
`ZONE_7|Tournament|15:1`: tapping the Shroud boot dialog fires FightEnter,
the two Cypher dialogs park/resume, then `ShowBattle ZONE_7|MINIBOSS_CYPHER`
writes a visible/unlocked row, `ToggleBattle ZONE_7|Tournament off` writes
`Hidden="1"`, `SetMapFocus` writes `ZONE_7|MINIBOSS_CYPHER`, and
`Zone7CypherChallenges=1`; the oracle save also carries the boot Offer/Timer.
Native rows equal oracle 19/19 (incl. Offer/MapFocus), delta 0, Timer 1 s.

`quest-oracle-guard2-loss` (second phase of `--quest-oracle-guard2-probe`)
covers a real FightEnd **Loss** branch: the oracle fight on `ZONE_2|BOSS_HERMIT|2`
loses (`You lose!`, results OK → Shop → Dojo flush), writing
`LastBattleLost=1` and leaving `Zone2Guard2Defeated` dormant (Win guard), with
`Zone2Guard2Greetings=1` preserved and active Quests cleared after nav. Native
`FightEnd Loss` checks both the positive `LastBattleLost` and the negative
`Zone2Guard2Defeated` guard; the save equals the OracleShell save on 20/20
canonical rows (incl. Offer/MapFocus), delta 0, Timer 1 s.

`quest-oracle-guard2-win` (`--quest-oracle-g2win-probe`) covers the
`Zone2Guard2Defeated` **Win** branch on a real OracleShell fight Win:
`ZONE_2|BOSS_HERMIT|2` won with the harness `forceWin` KO injection (sets the
live enemy `parameters.gd=0/br=true` and keeps the player alive on every frame
after 120), on a seed with `level=52`, `equip=WEAPON_VAL20_TRIDENT`,
`armor=ARMOR_VAL20_MANTLE`, `wins=ZONE_1|BOSS_LYNX|6:1`, plus the
`FirstGuardBeaten` Users vars (`Avatar_Notification`, `Avatar_Assistant_1..6`,
`Title_Assistant`, `Title_Assistant_2`) and `ShowUpgrades=1` already persisted
(FirstGuardBeaten normally sets them in real progression; without them the
later Assistant/Notification dialogs throw on missing vars, and with
`ShowUpgrades=0` the one-time upgrade dialog is queued). Both harness-side
patches were temporary and restored to the original `trace.js`/`index.html`
SHA256 hashes. Sequence: real fight Win -> results OK -> `Zone2Guard2Defeated`
dialogs (`Buffalo` MORE -> Thief Accept/Reject -> Accept -> nested Thief OK,
`TakeCurrency` 450) -> SecondDuelUnlock (May OK, Notification bar) ->
`CheckOffersStartOnFightEnd` -> Dojo `SceneLoaded` flush. Native probe verifies
the JS sequential matched-quest queue (Zone2Guard2Defeated priority 999 parks
Buffalo while SecondDuelUnlock/CheckOffers wait SC=0; completion pumps them),
the Buffalo -> Thief -> nested -> May order, `Money 2020 -> 1570`,
`ShowBattle Duel Locked=0`, `MapFocus="ZONE_2|Duel"`, `CurrentDuel`/
`DoNotShowDuelNotify`, and cleared quest checkpoint rows. Native equals the
OracleShell save on all 31 canonical rows (Variable/Battle/Quest/Offer/MapFocus),
delta 0, OfferTimer 1 s. The `Quest` row `Zone2Guard2Defeated` is created on
match, survives through its dialogs, and is removed on completion + `xnb` save.

`quest-oracle-guard1-win` (`--quest-oracle-g1win-probe`) covers the
`Zone2Guard1Defeated` **Win** branch on a real OracleShell fight Win of
`ZONE_2|BOSS_HERMIT|1` (fight 1, same `forceWin` harness injection and
level=52/trident/mantle + FirstGuardBeaten vars + `ShowUpgrades=1` seed):
`FightEnter` parks the `NAME_DRAGON` greeting dialog whose Right button
(`dlgStoryBtnFight`) writes `Zone2Guard1Greetings=1`; `FightEnd Win` parks the
two `NAME_DRAGON` defeated dialogs (MORE then OK), then pumps
`CheckOffersStartOnFightEnd`, and Dojo `SceneLoaded` flushes. Native probe
verifies the greeting var, the dialog order/titles, no `Zone2Guard2Defeated`
match on fight 1, Money 1240 unchanged, normalized `MapFocus`, and cleared
checkpoint rows. Native equals the OracleShell save on all 29 canonical rows,
delta 0, OfferTimer 1 s.

`quest-oracle-hermit` (`--quest-oracle-hermit-probe`) covers the Zone 2 finale
`Hermit_beaten` chain on a real OracleShell fight Win of `ZONE_2|BOSS_HERMIT|6`
(fight=6 seed, same `forceWin` harness injection + level=52/trident/mantle +
FirstGuardBeaten vars + `ShowUpgrades=1`): `FightEnter` fires
`SecondDuelUnlock` (May dialog + Notification bar) then pumps
`Hermit_greetings` (`NAME_HERMIT` Fight dialog); `FightEnd Win` runs
`Hermit_beaten`: six dialogs (3 `NAME_HERMIT`, `drop_name_greenseal`
with `<GiveItem>`, Sensei, May), then ToggleItems/Activate/Attach zone_3/story/
Show+HideBattle/SetCurrentZone/SetMapFocus, `Wait 95`, Checkpoint,
`Wait 60`, `ActScreen Act_3`, Checkpoint, Bird/Sensei/May dialogs,
`NewShopTabAvailable` Notification with `WaitNotificationClose=1`, then
`CheckOffersStartOnFightEnd`/`EnableCheckItemsFromPurchasedOffers`/
`UnlockHardmode`; Dojo `SceneLoaded` flush. Native probe verifies 27 checks
(all dialogs/waits/notification/save state) and equals the OracleShell save on
all 39 canonical rows (Variable/Battle/Quest/Offer/MapFocus), delta 0,
OfferTimer 1 s. `StrangerTriggerLevel=?UniformIntRandom[14,17]` is excluded as
a single nondeterministic RNG draw (oracle 15 vs native 16; probe checks
14..17) because the synthetic probe does not replay the full fight RNG stream.
This capture exposed and fixed two port divergences: ClearQuestQueue from a
quest earlier in the same fire pass now cancels not-yet-run matched quests
(`TournamentsLeftReminderWrapper` clears `ChallengesLeftReminderWrapper`), and
posting a new Notification replaces/drops the previous single bar (no stale
fire-and-forget bars).

`quest-oracle-lynxwin` (`--quest-oracle-lynxwin-probe`) covers the Zone 1
opening boss WIN branch `FirstGuardBeaten` on a real OracleShell fight Win of
`ZONE_1|BOSS_LYNX|1` (post-tutorial level=52/trident/mantle seed with
`guard1vars=1` + `forceWin` harness injection): `FightEnd Win` runs
`FirstGuardBeaten` (`SetStoryTutorialStep LEARN_PERK`, promo/assistant Users
vars, `NAME_LYNX` defeated dialog, `ActScreen Act_1`, `Checkpoint`, May intro
dialog taking the Right accept path, May end dialog, two-page tournament
advice dialog advanced page 1 -> page 2, `ToggleItems` for the three donate
labels, `ShowBattle ZONE_1|Tournament`, `SetMapFocus ZONE_1|Tournament`,
`Activate TapjoyTutorialCompleted`, `ValidatePacks`), plus
`CheckOffersStartOnFightEnd` (Offer `DailyOffer_3_4` JustStarted) and
`SurvivalCounterReset`; the Dojo `SceneLoaded` flush leaves only the seed
`StoryTutorialWelcome` quest row. Native probe verifies 20 checks (fight
reward side effects Money 60 / Experience 280000, Tutorial `LEARN_PERK`,
dialog paging, battle row, MapFocus, offer, cleared checkpoints) and equals
the OracleShell save on all 29 canonical rows (Variable/Battle/Quest/Offer/
MapFocus), delta 0, OfferTimer 1 s. `NoDiscountsControlGroupRoll=
?UniformIntRandom[1,100]` is excluded as a single nondeterministic RNG draw
(oracle 67; probe checks 1..100) because the synthetic probe does not replay
the fight's RNG consumption.

`quest-oracle-lynxbeaten` (`--quest-oracle-lynxbeaten-probe`) covers the Zone 1
finale `Lynx_beaten` chain on a real OracleShell fight Win of
`ZONE_1|BOSS_LYNX|6` (fight=6/level=52/trident/mantle seed with `guard1vars` +
`forceWin`): `FightEnter` runs `Lynx_greetings` (two `NAME_LYNX` dialogs, the
second with `<Fight>`); `FightEnd Win` runs `Lynx_beaten` (two `NAME_LYNX`
dialogs, `drop_name_blueseal` + `<GiveItem>`, two Sensei dialogs, May), then
Zone 2 attach/ToggleItems/battle visibility/`SetCurrentZone`/`SetMapFocus`,
`Wait 95`, Zone 2 Tournament/Duel/Survival/Challenge `ShowBattle`, `Wait 60`,
`ActScreen Act_2`, `Checkpoint`, Sensei/May/Sensei/`NAME_DRAGON`
`zone2_begin` dialogs, `FightsLeftReminder`
(`TournamentsLeftReminderWrapper` sets `TournamentsLeftReminderFlag=1`) and the
two-line `NewShopTabAvailable` Notification bar with
`WaitNotificationClose=1`; same-pass `UnlockHardmode`
(`ShowBattle ZONE_1|BOSS_HARDMODE`, `HideBattle ZONE_1|BOSS_LYNX`),
`SetDojoDiscipleFlagPaid` (`DiscipleFlag=1`),
`EnableCheckItemsFromPurchasedOffers`, `CheckOffersStartOnFightEnd`
(Offer `DailyOffer_3_4` JustStarted), `SurvivalCounterReset`; the Dojo
`SceneLoaded` flush leaves only the seed `StoryTutorialWelcome` quest row.
Native probe verifies 36 checks (greeting `<Fight>` launch, wait frames,
dialog titles/paging, notification park/resume, saving state) and equals the
OracleShell save on all 34 canonical rows (Variable/Battle/Quest/Offer/
MapFocus), delta 0, OfferTimer 1 s. `StrangerTriggerLevel=
?UniformIntRandom[8,11]` is excluded as a single nondeterministic RNG draw
(oracle 11; probe checks 8..11) because the synthetic probe does not replay
the fight's RNG consumption.

`quest-oracle-duelunlock` (`--quest-oracle-duelunlock-probe`) covers the Zone 1
`DuelUnlock` chain on a real OracleShell fight Win of `ZONE_1|Tournament|4`
(fight=4 + `wins=ZONE_1|BOSS_LYNX|1:1` + `guard1vars=1` +
level=52/trident/mantle seed + `forceWin`): `FightEnd Win` runs `DuelUnlock`
(non-Switch/Steam `If` branch queues the May `tutorial_girl_duel_1` dialog;
after OK, `ShowBattle ZONE_1|Duel Locked=0` and `SetMapFocus ZONE_1|Duel`),
plus `CheckOffersStartOnFightEnd` (Offer `DailyOffer_3_4` JustStarted) and
`SurvivalCounterReset`; the `ShowUpgrades` FightEnd quest is suppressed by the
persisted `ShowUpgrades=1` guard variable. The Dojo `SceneLoaded` flush leaves
only the seed `StoryTutorialWelcome` quest row. Native probe verifies 16 checks
(Money 280, Experience 280000, Tutorial END, CurrentZone ZONE_1, fight record,
battle row, MapFocus, offer, dialog, cleared checkpoints) and equals the
OracleShell save on all 22 canonical rows (Variable/Battle/Quest/Offer/
MapFocus), delta 0, OfferTimer 1 s.

`quest-oracle-showupgrades` (`--quest-oracle-showupgrades-probe`) covers the
Zone 1 `ShowUpgrades` + `FirstZoneBundle` FightEnd branch on a real
OracleShell fight Win of `ZONE_1|Tournament|1` (`assistvars=1` seed without the
ShowUpgrades guard variable, level=52/trident/mantle + `forceWin`):
`FirstZoneBundle` (priority 9999) shows the five locked `ZONE_2..6|
BOSS_*_LOCKED` battle rows; `ShowUpgrades` runs `<ShowUpgrades/>` (sets
Warrior `ShowUpgrades=1`), parks the May `upgrades_unlocked` dialog
(`Left=dlgLaterBtn` / `Right=dlgStoryBtnStore`; the oracle and probe take
Left), then sets the Users variable `ShowUpgrades=1`; plus
`CheckOffersStartOnFightEnd` (Offer `DailyOffer_3_4` JustStarted) and
`SurvivalCounterReset`. `zone_1/story.xml` stays detached so
`FirstTournamentWon` does not fire. The Dojo `SceneLoaded` flush leaves only
the seed `StoryTutorialWelcome` quest row. Native probe verifies 18 checks
(Money 80, Experience 280000, Warrior `ShowUpgrades=1`, Tutorial END,
CurrentZone ZONE_1, five locked bosses, MapFocus, offer, dialog, cleared
checkpoints) and equals the OracleShell save on all 26 canonical rows
(Variable/Battle/Quest/Offer/MapFocus), delta 0, OfferTimer 1 s. This gate
exposed and fixed a port divergence: `SaveSystem` now normalizes the loaded
`MapFocus` attr by dropping the fight index (`ZONE_1|Tournament|1` ->
`ZONE_1|Tournament`), matching JS `m5`/`hb.jCa` save semantics.

`quest-oracle-firsttournament` (`--quest-oracle-firsttournament-probe`) covers
the Zone 1 Tournament fight 1 Win branch with `zone_1/story.xml` attached
(`wins=ZONE_1|BOSS_LYNX|1:1`) and `ShowUpgrades` enabled (`assistvars=1` seed
without the ShowUpgrades guard variable, level=52/trident/mantle +
`forceWin`): `FightEnd Win` matches both `FirstTournamentWon` (default
priority 0) and `ShowUpgrades` (priority -10), and the sequential matched-quest
queue parks the May `tutorial_girl_winn_tournament_1` dialog first; after OK
it pumps the May `upgrades_unlocked` dialog (Left `dlgLaterBtn` chosen as in
the oracle -> Users `ShowUpgrades=1`, Warrior `ShowUpgrades=1`), while
`FirstZoneBundle` shows the five locked `ZONE_2..6|BOSS_*_LOCKED` battle rows
and `CheckOffersStartOnFightEnd`/`SurvivalCounterReset` run. The Dojo
`SceneLoaded` flush leaves only the seed `StoryTutorialWelcome` quest row and
normalizes `MapFocus` to `ZONE_1|Tournament`. Native probe verifies 19 checks
(order of dialogs, Money 80, Experience 280000, Warrior `ShowUpgrades=1`,
Tutorial END, CurrentZone ZONE_1, locked bosses, offer, cleared checkpoints)
and equals the OracleShell save on all 26 canonical rows (Variable/Battle/
Quest/Offer/MapFocus), delta 0, OfferTimer 2 s.

`quest-oracle-guard3-win` (`--quest-oracle-g3win-probe`) covers the Zone 2
Guard3 WIN branch on a real OracleShell fight Win of `ZONE_2|BOSS_HERMIT|3`
(fight=3 + `wins=ZONE_1|BOSS_LYNX|6:1` + `guard1vars=1`,
level=52/trident/mantle + `forceWin`): boot `ZONE_2_unlock_exception` shows
the Zone 2 battle rows; `FightEnter` fires `SecondDuelUnlock` (priority 998:
May `tutorial_girl_duel_2` dialog then duel Notification bar, `ShowBattle`
Duel `Locked=0`, `SetMapFocus ZONE_2|Duel`, `CurrentDuel`/
`DoNotShowDuelNotify`) and then pumps `Zone2Guard3Greetings`
(`NAME_MANTIS` `<Fight>` dialog -> `Zone2Guard3Greetings=1`);
`FightEnd Win` runs `Zone2Guard3Defeated` (three dialogs: `NAME_MANTIS`,
Sensei, May; `SecondDuelUnlock` does not re-fire), plus
`CheckOffersStartOnFightEnd` (Offer `DailyOffer_3_4` JustStarted) and
`SurvivalCounterReset`. The Dojo `SceneLoaded` flush leaves only the seed
`StoryTutorialWelcome` quest row. Native probe verifies 23 checks (dialog
order, `<Fight>` launch, money 2545, experience 280000, Tutorial END,
CurrentZone ZONE_2, battles, vars, offer, cleared checkpoints) and equals the
OracleShell save on all 31 canonical rows (Variable/Battle/Quest/Offer/
MapFocus), delta 0, OfferTimer 1 s.

`quest-oracle-butcherbeaten` (`--quest-oracle-butcherbeaten-probe`) covers the
Zone 3 finale `Butcher_beaten` chain on a real OracleShell fight Win of
`ZONE_3|BOSS_BUTCHER|6` (custom seed = `Hermit_beaten` final save with its
`MapFocus` attr stripped, then the normal `battle=BOSS_BUTCHER`/`fight=6`/
`equip`/`armor`/`level` query transforms + `forceWin`): `FightEnter` fires
`SecondDuelUnlock` (May `tutorial_girl_duel_2` dialog + notification) and
`Zone3DuelUnlock` before `Butcher_greetings` (`NAME_BUTCHER` `<Fight>` dialog
-> `Zone3ButcherGreetings=1`); `FightEnd Win` runs `Butcher_beaten` (five
dialogs: `NAME_BUTCHER`, `drop_name_redseal` `<GiveItem>`, Sensei, May,
Thief), then Zone 4 attach/ToggleItems/battle visibility/`SetCurrentZone`/
`SetMapFocus`, `Wait 95`, Zone 4 Tournament/Duel/Survival/Challenge
`ShowBattle`, `Checkpoint`, `Wait 60`, `ActScreen Act_4`, Sensei/Thief/Thief/
May/Thief `zone4_begin` dialogs and `FightsLeftReminder`; same-pass
`UnlockHardmode` (`ShowBattle ZONE_3|BOSS_HARDMODE`, `HideBattle
ZONE_3|BOSS_BUTCHER`), `CheckOffersStartOnFightEnd` (Offer
`DailyOffer_3_4` JustStarted) and `SurvivalCounterReset`. The Dojo
`SceneLoaded` flush leaves only the seed `StoryTutorialWelcome` quest row.
Native probe verifies 33 checks (dialog order, `<Fight>` launch, wait frames,
Money 375, Experience 280000, Tutorial END, CurrentZone ZONE_4, battles,
vars, offer, cleared checkpoints) and equals the OracleShell save on all 45
canonical rows (Variable/Battle/Quest/Offer/MapFocus), delta 0, OfferTimer
0 s. `StrangerTriggerLevel=?UniformIntRandom[20,23]` is excluded as a single
nondeterministic RNG draw (oracle 23; probe checks 20..23).

`quest-oracle-waspbeaten` (`--quest-oracle-waspbeaten-probe`) covers the Zone 4
finale `Wasp_beaten` chain on a real OracleShell fight Win of
`ZONE_4|BOSS_WASP|6` (custom seed = `Butcher_beaten` final save with its
`MapFocus` attr stripped, then the normal `battle=BOSS_WASP`/`fight=6`/
`equip`/`armor`/`level` query transforms + `forceWin`): `FightEnter` fires
`SecondDuelUnlock` (May dialog) plus the Zone 3/Zone 4 Duel unlock
notifications before `Zone4waspGreetings` (two `NAME_WASP` dialogs, the
second with `<Fight>` -> `Zone4waspGreetings=1`); `FightEnd Win` runs
`Wasp_beaten` (two `NAME_WASP` dialogs, `drop_name_purpleseal`
`<GiveItem>`, Sensei, May), then Zone 5 attach/ToggleItems/battle
visibility/`SetCurrentZone`/`SetMapFocus`, `Wait 95`, Zone 5
Tournament/Duel/Survival/Challenge `ShowBattle`, `Checkpoint`, `Wait 60`,
`ActScreen Act_5`, Widow/Widow/May/Sensei/May `zone5_begin` dialogs and
`FightsLeftReminder`; same-pass `UnlockHardmode` (`ShowBattle
ZONE_4|BOSS_HARDMODE`, `HideBattle ZONE_4|BOSS_WASP`),
`CheckOffersStartOnFightEnd` (Offer `DailyOffer_3_4` JustStarted) and
`SurvivalCounterReset`. The Dojo `SceneLoaded` flush leaves only the seed
`StoryTutorialWelcome` quest row. Native probe verifies 34 checks (dialog
order, `<Fight>` launch, wait frames, Money 1875, Experience 280000, Tutorial
END, CurrentZone ZONE_5, battles, vars, offer, cleared checkpoints) and
equals the OracleShell save on all 51 canonical rows (Variable/Battle/Quest/
Offer/MapFocus), delta 0, OfferTimer 0 s. `StrangerTriggerLevel=
?UniformIntRandom[26,29]` is excluded as a single nondeterministic RNG draw
(oracle 27; probe checks 26..29).

`quest-oracle-huntressbeaten` (`--quest-oracle-huntressbeaten-probe`) covers the
Zone 5 finale `Huntress_beaten` chain on a real OracleShell fight Win of
`ZONE_5|BOSS_HUNTRESS|6` (custom seed = `Wasp_beaten` final save with its
`MapFocus` attr stripped, then the normal `battle=BOSS_HUNTRESS`/`fight=6`/
`equip`/`armor`/`level` query transforms + `forceWin`): `FightEnter` fires
`SecondDuelUnlock` (May dialog) plus the Zone 3/4/5 Duel unlock notifications
before `Zone5widowGreetings` (two `NAME_WIDOW` dialogs, the second with
`<Fight>` -> `Zone5widowGreetings=1`); `FightEnd Win` runs `Huntress_beaten`
(`NAME_WIDOW`, `drop_name_orangeseal` `<GiveItem>`, Thief, May, Sensei), then
Zone 6 attach/ToggleItems/battle visibility/`SetCurrentZone`/`SetMapFocus`,
`Wait 95`, Zone 6 Tournament/Duel/Survival/Challenge `ShowBattle`,
`Checkpoint`, `Wait 60`, `ActScreen Act_6`, `Activate Zone6StartDialog`
(five dialogs May/Sensei/May/Sensei/Sensei -> Users `Zone6StartDialog=1`) and
`FightsLeftReminder`; same-pass `UnlockHardmode` (`ShowBattle
ZONE_5|BOSS_HARDMODE`, `HideBattle ZONE_5|BOSS_HUNTRESS`),
`CheckOffersStartOnFightEnd` (Offer `DailyOffer_3_4` JustStarted) and
`SurvivalCounterReset`. The Dojo `SceneLoaded` flush leaves only the seed
`StoryTutorialWelcome` quest row. Native probe verifies 35 checks (dialog
order, `<Fight>` launch, wait frames, Zone6StartDialog chain, Money 9375,
Experience 280000, Tutorial END, CurrentZone ZONE_6, battles, vars, offer,
cleared checkpoints) and equals the OracleShell save on all 58 canonical rows
(Variable/Battle/Quest/Offer/MapFocus), delta 0, OfferTimer 0 s.
`StrangerTriggerLevel=?UniformIntRandom[32,35]` is excluded as a single
nondeterministic RNG draw (oracle 33; probe checks 32..35). This capture
exposed and fixed a port divergence: `QuestEngine::resume_run` (a chain
resuming after `Wait`) ran `apply_effects`/`enqueue_effects` but dropped the
post-passes `clear_quest_queue`, `attach_files` loading and chained
`activate_requests`, so `Huntress_beaten`'s post-`Wait 60`
`<Activate ActionID="Zone6StartDialog"/>` and
`<Activate ActionID="FightsLeftReminder"/>` never fired. `resume_run` now runs
the same post-passes as `run_chain_effects`.

`quest-oracle-shogunbeaten` (`--quest-oracle-shogunbeaten-probe`) covers the
Zone 6 boss `Shogun_beaten` chain on a real OracleShell fight Win of
`ZONE_6|BOSS_SAMURAI|6` (custom seed = `Huntress_beaten` final save with
`MapFocus`/`CurrentZone` set to `ZONE_6|BOSS_SAMURAI|1` and recorded
`BOSS_SAMURAI` fights 1..5; existing battles stay): `FightEnter` fires
`Zone6DuelUnlock` (`ShowBattle Duel Locked=0`, `CurrentDuel=ZONE_6|Duel|1`,
duel Notification) and `ShogunGreetings` (two `NAME_SHOGUN` dialogs, second
with `<Fight>` -> `ShogunGreetings=1`); `FightEnd Win` runs `Shogun_beaten`
(`ClearQuestQueue Zone6_FinalBattleExeption` + `<Run
Name="Shogun_Beaten_Dialog"/>`: `ShowBattle ZONE_6|FINAL_BATTLE`,
`SetMapFocus`, `ToggleItems ZONE_6_1`, dialogs `NAME_SHOGUN`, `NAME_SHOGUN`,
`drop_name_jadeseal` `<GiveItem>`, Sensei; PvP unlock `If` skipped) plus
`UnlockHardmode` (`ShowBattle ZONE_6|BOSS_HARDMODE`, `HideBattle
ZONE_6|BOSS_SAMURAI`), `CheckOffersStartOnFightEnd` (Offer
`DailyOffer_3_4` JustStarted) and `SurvivalCounterReset`. The Dojo
`SceneLoaded` flush leaves only the seed `StoryTutorialWelcome` quest row.
Native probe verifies 24 checks (dialog order, `<Fight>` launch, Run target
dialogs, Money 39375, Experience 280000, Tutorial END, CurrentZone ZONE_6,
battles, vars, offer, cleared checkpoints) and equals the OracleShell save on
all 61 canonical rows (Variable/Battle/Quest/Offer/MapFocus), delta 0,
OfferTimer 0 s. This capture exposed and fixed a port divergence: a `<Run>`
target that parks on a dialog attributed the parked dialogs to the target
quest name, so pressing the final dialog completed only the target quest and
left the outer `Shogun_beaten` active in the sequential queue (subsequent
matched FightEnd quests `UnlockHardmode` / `CheckOffersStartOnFightEnd` /
`EnableCheckItemsFromPurchasedOffers` / `SurvivalCounterReset` never ran, and
their checkpoint rows persisted). `Run` now executes the target actions in
the enclosing quest context; all shipped `<Run>` targets have no events and
no `Checkpoint`, so the observable quest rows and dialog ownership match JS.

`quest-oracle-finalbattle` (`--quest-oracle-finalbattle-probe`) covers the
Final Battle and full Intermission entry on a real OracleShell fight Win of
`ZONE_6|FINAL_BATTLE|1` (custom seed = `Shogun_beaten` final save with
`Power=10`, six `ZONE_1..6|BOSS_HARDMODE|1` win records so
`HardmodeReminder_GatesOfShadows` allows entry, and `MapFocus
ZONE_6|FINAL_BATTLE|1`): `FightEnter` runs `FinalBattleGreetings`
(Lynx/Wasp/Butcher, third `<Fight>`); `FightEnd Win` runs
`Final_Battle_beaten` (`ClearQuestQueue Zone6_IntermissionStartExeption` +
`<Run Name="Final_Battle_beaten_Dialog"/>`: eight dialogs
`NAME_SHOGUN`/`NAME_HERMIT`/`NAME_WIDOW`/Sensei/Sensei/Thief/May/May, promo
variable, `StrangerTriggerLevel=?UniformIntRandom[40,42]`, Thief assistant
vars, `ShowVideo shadow_gate.mp4`, negative-Quantity `GiveItem` for six
seals, `ShowBattle ZONE_7|BOSS_TITAN_LOCKED`, `SetCurrentZone ZONE_IM`,
`SetMapFocus`, `Wait 200`, `AttachQuestFile intermission/story.xml`,
`Activate ImStartDialog` + `Activate IntermissionStart`). `ImStartDialog`
runs Sensei/Thief (2 pages)/Sensei/Thief; `Intermission_Beginning` runs
`Wait 100`, `ActScreen Interlude` and `Activate
Intermission_Denomination` (`Denomination` 4/platinum, `Wait 80`, two
Assistant dialogs, `SetMapFocus ZONE_1|BOSS_LYNX_INTERMISSION`). The Dojo
`SceneLoaded` flush leaves only the seed `StoryTutorialWelcome` quest row.
Native probe verifies 41 checks and equals the OracleShell save on all 56
canonical rows (Variable/Battle/Quest/Offer/MapFocus), including the exact
20-row battle table, delta 0, OfferTimer 0 s. `StrangerTriggerLevel=
?UniformIntRandom[40,42]` is excluded as a single nondeterministic RNG draw
(oracle 40; probe checks 40..42). Denomination persistence now matches JS:
`Bya` rescales the in-memory `Tb` to 822 platinum units (ceil) while the raw
XML `<Warrior Money>` attribute stays `8214375` until a later `Fr`; the port
tracks a raw-attribute override for that state and rescales on reload from
`Money=8214375, DenominationDigits=4` back to internal `822` (probe checks raw
XML too). `FightIDS` persistence is now ported too (`WarriorSave::fight_ids`,
`<Warrior FightIDS>` parse/write, `MapScreen`/quest fight launch records the
`hb` triple before entering the Fight screen like JS `Qtb`). Denomination item
price propagation (`p.items.hz(old)` on `On.S`, plus the boot `Edb` `hz()`
over the saved `DenominationDigits`) is now ported: item `Price` (`mi`),
inline `<Upgrades>` and global `<UpgradeList>` row `Price` (`Sg`) and
RealMoneyItem `RecieveGold` (`Mn`) rescale by `ceil(v / 10^(new-old))`, and
live offers rescale `Aw` (`NewAmount`) / `KA` (`Price`) per `Wca` (`D2a`/
`E2a`). A real OracleShell boot with the oracle post-Intermission save
(`DenominationDigits=4`) logged `[DENOMHZ] a=0 kq=4 coins=350,0
kusa=13,70 magic2720=8 wb1400=2`, matching the native probe (`Pile_Coins_
Platinum` RecieveGold 350, `WEAPON_KUSARIGAMA` Price 13 with BonusPrice 70
untouched, inline magic upgrade 78000->8, `Weapon_Bonus` row 12790->2); the
probe also checks live offers after 0->4 (`WEAPON_KNIVES` KA 37->1,
`Pile_Coins_Platinum` Aw 3500000->350). Remaining outside canonical rows: the
synthetic probe does not deduct fight energy (`Power` stays 10 vs oracle 4).

`quest-oracle-hardblock` (`--quest-oracle-hardblock-probe`) covers the Final
Battle entry block `HardmodeReminder_GatesOfShadows` on a real OracleShell map
click on `ZONE_6|FINAL_BATTLE` without `BOSS_HARDMODE` wins (seed =
`Shogun_beaten` final save + `Power=10` + `MapFocus ZONE_6|FINAL_BATTLE`):
the click still records `FightIDS=ZONE_6|FINAL_BATTLE|1` and saves (JS `Am`
`Qtb`), then `FightEnter` parks the May
`dlgHardmodeReminder_GatesOfShadows` dialog; OK sets
`HardmodeReminder_GatesOfShadowsCheckBox=1` and
`ClearQuestQueue Name="FightEnter"` cancels the queued
`FinalBattleGreetings`. No fight starts, `Power` stays 10, Money 39375; the
Map→Dojo flush leaves only `StoryTutorialWelcome`. Native probe verifies 14
checks and equals the OracleShell save on all 62 canonical rows, delta 0,
OfferTimer 0 s. This capture exposed and fixed a port bug: `ClearQuestQueue`
only matched exact quest names, ignoring `<Quest Group>` tokens (`O8 = Name +
Group.split("|")` in JS `lcb`). The shipped group targets include
`FightEnter`, `FightsLeft`, `ChallengeService|FightEnter`,
`DuelService|FightEnter`; the port now parses groups and matches them for
pending/queued/deferred matches and control-lock ownership.

`quest-oracle-questbattle` (`--quest-oracle-questbattle-probe`) covers the
Zone 6 `Zone6FightBefore5Guardian` quest-fight redirect on a real OracleShell
map click on `ZONE_6|BOSS_SAMURAI|5` (custom seed = `Huntress_beaten` final
save with `BOSS_SAMURAI` fights 1..4 records, `Power=10`, `MapFocus
ZONE_6|BOSS_SAMURAI|5`): `FightEnter BOSS_SAMURAI|5` fires
`Zone6DuelUnlock` (`ShowBattle Duel Locked=0`, `CurrentDuel=ZONE_6|Duel|1`,
`MapFocus ZONE_6|Duel`) and `Zone6FightBefore5Guardian`
(`ClearQuestQueue Zone6Guard5Greetings` + `<Fight ZONE_6|QuestBattle|1/>`);
the QuestBattle entry fires `Zone6FightBefore5GuardianDialog` (`NAME_SHOGUN`
then `NAME_GENERAL` `<Fight>`); `QuestBattle|1` Win runs
`Zone6FightBefore5GuardianWon` (May `zone_6_quest_fight_won` dialog),
`CheckOffersStartOnFightEnd` and `SurvivalCounterReset`. The Dojo
`SceneLoaded` flush leaves only the seed `StoryTutorialWelcome` quest row.
Native probe verifies 22 checks and equals the OracleShell save on all 59
canonical rows, delta 0, OfferTimer 0 s; `Money=815625` (806250 reward),
`Power=4`, `FightIDS=ZONE_6|BOSS_SAMURAI|5` also match.

`quest-oracle-denom-fightenter` (`--quest-oracle-denom-fightenter-probe`)
covers the Zone 7 `Zone7_Denomination_FightEnter` chain on a real OracleShell
map entry of `ZONE_7|Tournament|2` (custom seed = real `fightsleft` Oracle
save with `Shroud_Loss=1`, Tournament battle override and `Tournament|1`
record so the map resumes at fight 2 and `Zone7_Tournament_Enter` does not
match): `ApplicationStart` `AttachScripts_Zone7` restores the zone 7 story
and battles + `FightsLeftReminder` flag; `FightEnter` fires the priority-999
`Zone7_Denomination_FightEnter` (`Denomination` 7/credit, `ToggleItems`
`IM_DONATE_6`/`COMMON_RUBY_DONATE*` off, dynamic
`?Item[_preSale_Item].PackLabel`/`?Item[_sale_Item].PackLabel`, `ZONE_7_DONATE`
on, `Activate Donate7Switch` -> `ZONE_7_DONATE_CASKET` lock on,
`SetVariable promo_FirstPayment_Image=pile_coins_platinum`,
`Zone7_Denomination=1`, Kali `zone7_denomination1` dialog); OK completes and
the Dojo flush saves. Native probe verifies 15 checks and equals the
OracleShell save on all 29 canonical rows, delta 0, OfferTimer 0 s; save
details also match (`DenominationDigits=7 CoinIcon=credit`, `FightIDS
ZONE_7|Tournament|2`, `TournamentsLeftReminderFlag=1`, all completed quest
checkpoint rows cleared).

`quest-oracle-denom-shop` (`--quest-oracle-denom-shop-probe`) covers the
`Zone7_Denomination_Shop` ChangeTab branch on a real OracleShell Dojo->Shop
navigation from the real `fightsleft` Oracle save (`Shroud_Loss=1`,
`Zone7_Denomination` absent): `ChangeTab` fires `Zone7_Denomination_Shop`
(`Denomination` 7/credit, `ToggleItems` `IM_DONATE_6`/`COMMON_RUBY_DONATE*`
off, `ZONE_7_DONATE` on, `Activate Donate7Switch` -> `ZONE_7_DONATE_CASKET`
lock on, `promo_FirstPayment_Image=pile_coins_platinum`,
`Zone7_Denomination=1`, `ChangeScene Destination="Shop"`, Kali
`zone7_denomination1` dialog); OK completes and the menu->Dojo flush saves.
Native probe verifies 11 checks and equals the OracleShell save on all 30
canonical rows, delta 0, OfferTimer 0 s; `DenominationDigits=7
CoinIcon=credit`, locks and `MapFocus=ZONE_7|Tournament` also match. (The real
Shop screenshot `oracle_ds2.png` shows 50 for `WEAPON_KNIVES` because the
ShopScreen snapshots its list before the ChangeTab action mutates the catalog,
matching the port's constructor-before-quest_nav order.)

`quest-oracle-shroud-ambush` (`--quest-oracle-shroud-ambush-probe`) covers
`Zone7_Shroud_Ambush` -> `Zone7_Chapter2_greetengs` on a real OracleShell map
entry of `ZONE_7|CLIFFHANGER_STONE_FOREST|1` (custom seed = real `fightsleft`
Oracle save + `Zone7_Denomination=1` so `Denomination_FightEnter` is
suppressed, `CLIFFHANGER` battle row added while `Survival` remains
available so `ZONE_7_unlock_exception` does not reset the map): `FightEnter`
runs `Zone7_Shroud_Ambush` (`Zone7_Shroud_Ambush=1`, Kali/Shroud dialogs),
`Activate zone7_c2_greetengs` runs `Zone7_Chapter2_greetengs` (`ActScreen
Act_7_Chapter_2`, six Ancient/Kali dialogs), then `HideBattle
CLIFFHANGER_STONE_FOREST` + `HideBattle Survival`, `ShowBattle Challenge` +
`ShowBattle Survival2` (unlocked/visible), `SetMapFocus ZONE_7|Challenge`;
the Dojo flush leaves only `StoryTutorialWelcome`. Native probe verifies 18
checks and equals the OracleShell save on all 31 canonical rows, delta 0,
OfferTimer 0 s.

`quest-oracle-c2-duel-unlock` (`--quest-oracle-c2-duel-unlock-probe`) covers
`Zone7_Chapter2_Duel_Unlock` on a real OracleShell map entry of
`ZONE_7|Tournament|2` (custom seed = real `fightsleft` save with
`Zone7_Denomination=1` and seeded `Tournament|1`/`Tournament|24`/`Challenge|1`
records): `FightEnter` runs the Cypher dialog, writes `CurrentDuel
ZONE_7|Duel|1` + `DoNotShowDuelNotify=1`, runs `ResetDuelTimer`, `HideBattle
Tournament`, `ShowBattle Duel Locked=0`, `SetMapFocus ZONE_7|Duel` and posts
the `common_duel_unlock` Notification; the Dojo flush leaves only
`StoryTutorialWelcome`. The oracle save diff exposed that `ResetDuelTimer`
(`Gb.reset(false)`) was previously port-only; the port now writes
`TimeLeft=0` and `RandomizeTimeLeft=now` on all 14 existing `PERIODIC` battle
records (`Duel`, `Duel_INTERMISSION`, `C3_Duel`); oracle value `1720000002`
vs native pinned clock `1720000000` (max delta 2 s, tolerance 5 s). Native
probe verifies 14 checks and equals all 31 canonical rows, delta 0,
OfferTimer 0 s.

`quest-oracle-progresschecker` (`--quest-oracle-progresschecker-probe`) covers
the first `Zone7_ProgressChecker` `SessionStart` `If` block on a real
OracleShell boot with custom seed = real `fightsleft` save +
`Zone7_Cypher_beaten=0` + `Tournament Hidden=1` + `MINIBOSS_CYPHER|1 WinCount=1`:
`ToggleBattle Tournament on` (`Hidden=1 -> 0`), `HideBattle MINIBOSS_CYPHER`,
`ShowBattle MINIBOSS_HYPERION Locked=0`, `ToggleBattle Survival off`
(`Hidden=0 -> 1`), `SetMapFocus ZONE_7|MINIBOSS_HYPERION`,
`Zone7_Cypher_beaten=1`; Dojo->Map->Dojo flush clears checkpoints. Native
probe verifies 7 checks and equals the OracleShell save on all 31 canonical
rows, delta 0, OfferTimer 0 s.

`quest-oracle-chapter3` (`--quest-oracle-chapter3-probe`) covers the Zone 7
`Zone7_ProgressChecker` Chapter 3 block -> `Zone7_Chapter3_greetings` on a
real OracleShell boot (custom seed = real `fightsleft` save + seeded
`Tournament|24` and `MINIBOSS_SHROUD2|1` wins + state vars):
`ZONE_7_3_unlock_exception` shows `C3_Survival`/`C3_Duel`/
`C3_BOSS_TITAN` (Locked=1)/`C3_Challenge`, sets `MapFocus C3_Challenge` and
`FightsLeftReminder` flag; `SessionStart` `Zone7_ProgressChecker` activates
`zone7_c3_greetings`, running `ActScreen Act_7_Chapter_3` + 8 dialogs
(May/May/Kali/May/Cypher/May/Cypher/Kali), then hides
`Duel`/`BOSS_TITAN`/`Survival2`/`Tournament`, shows `C3_*`, sets
`MapFocus ZONE_7|C3_Challenge`, `Zone7_Chapter3_greetings=1`,
`Zone7_Shroud_beaten=1`; Dojo->Map->Dojo flush leaves only
`StoryTutorialWelcome`. Native probe verifies 16 checks and equals the
OracleShell save on all 38 canonical rows, delta 0, OfferTimer 0 s.

`quest-oracle-premiumpack` (`--quest-oracle-premiumpack-probe`) covers
`PremiumPackZone1Launch` on a real OracleShell fight Win of
`ZONE_1|Tournament|9` (custom seed = real `fightsleft` save + Zone1
Tournament battle row + fights 1..8 win records +
`Zone7_Denomination=1`; temporary `forceWin` harness patch restored): the
map entry `DifficultyAlert` right button sets `DifficultyAlert=1`; `FightEnd
Win` runs `PremiumPackZone1Launch` -> `ActivateTimer
Timer_PremiumPackZone1=86400`, `ShowMapButton Button_PremiumPackZone1`
(`Image=premium_pack_zone1`, `ImagePath=Textures/buttons/map/`,
`ShowType=Story`, `Timer=Timer_PremiumPackZone1`, `Type=Image`),
`Activate PremiumPackZone1Dialog` (Later + nested OK); Dojo flush leaves
only `StoryTutorialWelcome`. The port now models `<MapButtons>` in
`WarriorSave`/`SaveSystem` (`Vb.Ipb`/`enb`): existing rows round-trip and
`ShowMapButton`/`HideMapButton` append/remove the exact `<Button>` attrs and
persist with the save. Native probe verifies 15 checks and equals the
OracleShell save on all 31 canonical rows, delta 0, timers max 3 s, and
`MapButtons` 2/2 exact (DailyOffer + Button_PremiumPackZone1).

`quest-oracle-progresschecker-hyperion`
(`--quest-oracle-progresschecker-hyperion-probe`) covers the second
`Zone7_ProgressChecker` `SessionStart` `If` block on a real OracleShell boot
(custom seed = real `fightsleft` save + `Zone7_Cypher_beaten=1` +
`Zone7_Hyperion_beaten=0` + `Zone7_Shroud_Ambush=0` +
`MINIBOSS_HYPERION|1 WinCount=1` + `Survival Hidden=1`): `ToggleBattle
Survival on` (`Hidden 0`), `HideBattle MINIBOSS_HYPERION`, `ShowBattle
CLIFFHANGER_STONE_FOREST Locked=0`, `ToggleBattle CLIFFHANGER_STONE_FOREST
on`, `SetMapFocus ZONE_7|CLIFFHANGER_STONE_FOREST`,
`Zone7_Hyperion_beaten=1`; Dojo->Map->Dojo flush leaves only
`StoryTutorialWelcome`. Native probe verifies 9 checks and equals the
OracleShell save on all 33 canonical rows, delta 0, OfferTimer 0 s.

`quest-oracle-progresschecker-ancient`
(`--quest-oracle-progresschecker-ancient-probe`) covers the third
`Zone7_ProgressChecker` `SessionStart` `If` block on a real OracleShell boot
(custom seed = real `fightsleft` save + `Zone7_Cypher_beaten=1` +
`Zone7_Hyperion_beaten=1` + `Zone7_Ancient_beaten=0` +
`Zone7_Shroud_Ambush=0` + `MINIBOSS_ANCIENT|1 WinCount=1`; `Challenge1_1`
absent): `ToggleBattle Challenge on` (absent battle creates no row),
`HideBattle MINIBOSS_ANCIENT`, `SetMapFocus` Challenge then
`ZONE_7|Tournament2`, `ShowBattle Tournament2`/`Challenge1_1` `Locked=0`,
`Zone7_Ancient_beaten=1`; Dojo->Map->Dojo flush leaves only
`StoryTutorialWelcome`. Native probe verifies 10 checks and equals the
OracleShell save on all 35 canonical rows, delta 0, OfferTimer 0 s.

`quest-oracle-ancient-beaten` (`--quest-oracle-ancient-beaten-probe`)
covers `Zone7_Ancient_beaten` on a real OracleShell fight Win of
`ZONE_7|MINIBOSS_ANCIENT|1` (effective seed = `fightsleft` save + `Zone7` vars
+ runner `?battle=MINIBOSS_ANCIENT&battleZone=ZONE_7` override, `forceWin`
harness patch restored): five Ancient/Kali dialogs -> `Wait 120` -> four
Cypher/Kali dialogs -> `ToggleBattle Challenge on`, `HideBattle Ancient`,
`ShowBattle Tournament2`/`Challenge1_1`, `SetMapFocus Tournament2`,
`Zone7_Ancient_beaten=1`; `LevelUp` Left (`LevelUpProfileFlag=0`, `rnd100`
1..100) -> `ShowUpgrades` Left (`ShowUpgrades=1`);
`CheckOffersStartOnFightEnd` + `SurvivalCounterReset`; Map->Dojo flush leaves
only `StoryTutorialWelcome`. Native probe verifies 29 checks and equals the
OracleShell save on all 39 canonical rows (delta 0, `rnd100` excluded and
range-checked), OfferTimer 0 s.

`quest-oracle-shroud-wins` (`--quest-oracle-shroud-wins-probe`) covers
`Zone7_Shroud_wins` on a real OracleShell fight Loss of
`ZONE_7|MINIBOSS_SHROUD2|1` (effective seed = `fightsleft` save + Zone7 vars
with `Shroud_Ambush=0`, `Shroud_wins=0`, `Zone7AncientChallenges=1` + runner
`?battle=MINIBOSS_SHROUD2&battleZone=ZONE_7` override): `ApplicationStart`
`ZONE_7_unlock_exception` shows Survival/BOSS_TITAN/Tournament and sets
`TournamentsLeftReminderFlag=1`; `FightEnd Loss` fires `Zone7_Shroud_wins`
(two Justice dialogs -> `Zone7_Shroud_wins=1`) and `LastBattleLost=1`; Dojo
flush leaves only `StoryTutorialWelcome`. Native probe verifies 15 checks and
equals the OracleShell save on all 36 canonical rows, delta 0, OfferTimer 0 s.

`quest-oracle-shroud-beaten` (`--quest-oracle-shroud-beaten-probe`)
covers `Zone7_Shroud_beaten` on a real OracleShell fight Win of
`ZONE_7|MINIBOSS_SHROUD2|1` (effective seed = `fightsleft` save + Zone7 vars +
`Tournament|24` win record + runner `?battle=MINIBOSS_SHROUD2&battleZone=ZONE_7`
override, `forceWin` restored): four Shroud/Justice dialogs ->
`HideBattle SHROUD2`/`ToggleBattle Duel on`/`SetMapFocus Duel` ->
`Activate zone7_c3_greetings` -> eight Chapter3 May/Kali/Cypher dialogs ->
`C3_Survival`/`C3_Duel`/`C3_Challenge` shown and `C3_BOSS_TITAN` locked,
`MapFocus ZONE_7|C3_Challenge`, `Zone7_Chapter3_greetings=1`,
`Zone7_Shroud2_beaten=1`; `LevelUp` Left (`LevelUpProfileFlag=0`, `rnd100`
1..100) -> `ShowUpgrades` Left (`ShowUpgrades=1`),
`CheckOffersStartOnFightEnd` + `SurvivalCounterReset`; Dojo flush leaves only
`StoryTutorialWelcome`. This capture exposed and fixed a queue-order bug:
`pump_queued_matches` started the queued `LevelUp` quest while the nested
`Zone7_Chapter3_greetings` dialog was still live, making LevelUp `modal_top`
instead of the first Chapter3 May dialog; it now waits until no live
dialog/Wait/tutorial gate remains and pumps the original blocker's remainder
when the nested run completes. Native probe verifies 23 checks and equals the
OracleShell save on all 45 canonical rows (delta 0, `rnd100` excluded and
range-checked), OfferTimer 0 s.

## Transition tick timing (measured and equated)

`ui-boot-nav` gates the 15-transition state/active/depth sequence **and** the
per-state tick durations against `reference/traces/ui/oracle_boot_nav.jsonl`
(15/15 matched, depth=0, state=0, tick=0, time=0). The measured oracle gaps:

| transition | oracle tick gap |
|---|---:|
| `[]` -> Preloader `0:2` (boot load, scripted) | 21 |
| Preloader `0:2` -> `0:3` | 15 |
| Preloader `0:3` -> `0:5` + Dojo `3:0` (boot load, scripted) | 106 |
| Dojo push `0:5/3:0` -> `0:6/3:1` -> `0:6/3:2` -> `3:3` | 1 / 60 / 16 |
| Dojo `3:3` idle -> Map loader `3:5/-1:3` (scripted) | 144 |
| Map loader -> Map `5:0` -> `5:2` -> `5:3` | 52 / 2 / 16 |
| Map `5:3` idle -> Fight loader `5:5/-1:3` (scripted) | 83 |
| Fight loader -> Fight `6:0` -> `6:2` -> `6:3` | 64 / 2 / 16 |

Native `ScreenManager` now ports the JS `ae` transition state machine:
`EnterSingle` (kind 0, Preloader `ot=0.25` -> 15 ticks), `PushNoLoader`
(kind 3: one-tick old fade, `QQ=1s` Dojo-from-Preloader wait -> 60 ticks,
`ot()/2=0.25` fade -> 16 ticks), and `PushLoader` (loader hold, then kind 3
old-shifted phases: 2 ticks to `new state2`, 16 ticks fade to active). The
timer accumulates the JS double fixed step `1/60` (15*1/60 is <0.25 in double,
giving the oracle's 16th-update fade completion). `--boot-nav-probe --dump-ui`
replays the oracle's scripted idle waits and the transition engine; its trace
equals the oracle on every line's `tick` and `t` (rounded 3 decimals). The
loader holds 53/65 active updates (gaps 52/64) are calibrated to the oracle's
measured async asset-load hold because native assets preload synchronously.
The default/visible `App::boot` drives the real Preloader timeline and is gated
by `boot-timeline` (exact oracle prefix: async stack empty -> Preloader 0:2
tick 22 -> 0:3 tick 37 -> Dojo TKa old5/new0 tick 143 -> old6/new1 tick 144 ->
new2 tick 204 -> Dojo3 tick 220; hidden driver probes keep the fast Dojo boot
unless `--boot-timeline-probe` forces the timeline).

`quest-oracle-secondduel` (`--quest-oracle-duel-probe`) covers the Zone2
`SecondDuelUnlock` chain on the seed with `ZONE_2|BOSS_HERMIT|2:1`: entering
`ZONE_2|Survival|1` fires `SecondDuelUnlock`, which runs `ShowBattle Duel
Locked=0`, `SetMapFocus="ZONE_2|Duel"`, `CurrentDuel="ZONE_2|Duel|1"`,
`DoNotShowDuelNotify=1`, then parks the May dialog. Native vs oracle matches
on all 21 canonical rows (Variables/Battle/Quest/Offer/MapFocus, delta 0,
OfferTimer 1 s tolerance), **including the active-quest checkpoint row**
`<Quest FileName="quest_extensions/zone_2/story.xml" Name="SecondDuelUnlock">`.
This drove the implementation of JS auto-checkpoint save semantics in
`QuestEngine`: every fired quest with actions upserts its `<Quest>` row
(`Qaa -> jLa -> Ln.iLa/WO`, `ScreenIndex` from `QuestDef::place`,
`ChekPointIndex=0`, `QuestParameters` present); completing the chain
(direct finish, final dialog dismissal, or `Wait` resume) clears the row;
`SaveSystem` now drops parameterless quest rows on save like JS `xf.xnb`.
Boot probes tick the one-frame `CheckOffersLastChance` Wait and discard boot
dialogs with checkpoint cleanup so completed quarantine rows do not linger.

## Quest surfaces

`quest-zones-probe` (78 checks; gate reports 79 PASS/0 FAIL including the
RESULT line) attaches every shipped Zone 2-7 story
core/story file plus offers, packs, advertising, update_quests(_start),
promotions_from_first_session, sensei_arc and intermission/story through
`AttachQuestFile` (exact registration counts; already-included files report
`already=1` with delta 0). It fires real Zone 2-6 `Guard1Greetings`/`Defeated`
and Zone 7 `Tournament_Enter`/`Shroud_Loss` chains (fired names, queued dialogs,
persisted Users vars, `Not=1` guards, zero new unanswerable queries), checks
`ShowBattle Hidden="1 - _$InEclipseMode"` for EclipseMode Off/On (via the
externally seeded `<Warrior EclipseMode>` attribute), and exercises the shipped
offer/pack/ad trigger tags (`CheckOffersStart`, `ChangeOfferState`,
`CheckItemsFromPurchasedOffers`, `BuyOffer`, `RestoreOfferItemsPerks`,
`DownloadPack`, `UpdatePacksData`, `ShowAd`, `ShowCredits`,
`ChangePlayerAvatar`, `Denomination`, `BlockTouches`, `UnblockTouches`,
`RaidIndicateRaidBtn`) through `run_action_probe`. Loss/edge branches: Zone 2
`FightEnd Loss` does not fire `Zone2Guard1Defeated`; `Zone2ChallengeUnlock`
requires `WinCount>=1 + Locked=1 + Available=1` (positive unlocks battle +
MapFocus + dialog, `Locked=0` negative); Zone 7 `Cypher_Lecture1` WinCount
0/1 edge, `Cypher_challenges` positive; `CheckOffersStartOnFightEnd` and
`DownloadPacksStart` event chains fire. The gate also caught and fixed the save
writer leaving a stale `Locked="1"`/`Hidden="1"` attribute when the flag was
cleared (`CMa`/`gx` write `"0"`). Remaining CDN-only quest
files (offers_quests, dynamic_discounts, promotions, premium_packs,
china_quests, switch_quests, f2p_quests, cashback_quests, eclipse_quests,
zone_3..5/core.xml) and the raid chain are absent from the shipped archives
(see `docs/data-blockers.md`).

Dialog-rod residuals were closed on 2026-12-16: the port now builds the rod with
the exact JS `Zh` composite (full 101x114 `roll_end` caps, `roll_center`
stretched to 161.4 design px, bottom cap horizontally flipped along the rod
axis, no 1.5 px offset). `ui-dialog` 3->0 (rows `bstar+0,bend+0,ctop+0,cbott+0`),
`ui-tone` 5->0 (band deltas <=0.2/255); the dialog parsers now measure the same
caption-free strip and rod rows (<=298) on both captures.
### Non-RU localized Profile + Dialog gates (2026-12-24)

- **Oracle captures**: fresh OracleShell `oracle_lang_profile_<lang>.png` (Profile opened from Dojo rail, Achievements tab) and `oracle_lang_dialog_<lang>.png` (Shop opened, price plate tapped for the `ph` buy confirm) for en/de/fr/ja/ko using temporary runner `SEED` `Language="xx"` (and `Money="100000"` for the buy dialog). Runner index/trace hashes restored after each capture.
- **Profile fixes** (`core/app/screens.cpp`): `Yr.Pn` `Tm` title now fits via `js_fit_single_line_font_size` at authored 1024, floors the fit and clamps to `1024*ea.a1` (`draw_yr_title`); reward rich line uses JS `x5(10)` rounding of the horizontal centre shift. The Achievements list now wraps its rows in `ren.push_clip` (seal-list pattern) so the partially visible third row is no longer skipped by the old `yy+cell_h > v.W` break, and the progress bar uses the 380x38 frame aspect (`pbh = pbw*38/380`) with JS cell-local `c - qa` top (`cy - cell_h*38/130`, measured exact bar rows 314..326 vs oracle). `ui-lang-profile` checks title/desc/reward/two counters plus the list-region MAD/strong-diff fraction: `langs=5/5 max_d=1 min_iou=0.827`, list MAD 3.50-3.62, frac>40 0.014-0.016.
- **Dialog fixes** (`core/app/screens.cpp`, `core/app/screens.cpp` shop body builder): localized title `Vc` uses `152*ea.a1` via `draw_js_text_node`; confirm body is centre-x with tight-ink line centring, full measured box height (fr 4th line was clipped), `Z.sc` body colour `(47,37,27)` and inline rich image alignment (`jd`/`mM` vertical, no double side-bearing, no stray separator space after the gold coin); `od.EF(3)` two-plate shared `AOa(min)` reproduces the JS `label.ua(min)` which applies `ea.a1` again (ja/ko 0.8x second shrink; de right KAUFEN adopts left ABBRECHEN's 99.52 fit); button label box width derives from plate design width (`600` -> 416, lone primary `650` -> 456). Measured OracleShell `ph.layout` `Cd.node.qa()=247.767857` (`222*125/112`), so the D12 self-check now expects that value instead of the stale 222.
- **Dialog gate** (`ui-lang-dialog`): title/body/left/right button ink bbox d<=3 and dil2 IoU thresholds + gold coin bbox delta <=2. Result `langs=5/5 max_d=2 min_iou=0.876` (worst btnL ko 0.876, btnR ko 0.890, body en 0.918; coin d0 except ko d1). Remaining non-RU screens/states beyond settings/Dojo/Map/Shop/Profile/Dialog are still not individually pixel-gated.
- **Moves tab**: fresh OracleShell `oracle_lang_moves_<lang>.png` (Profile/Moves tab) and baseline-0 gate `ui-lang-moves` check localized keys label/title/SHOW caption ink plus list-region MAD; fixed the moves list `ry + cell_h > v.W` skip that omitted the partially clipped third row (same scroller clip semantics; now `ry >= list_bottom` break). Measured `langs=5/5 max_d=2 min_iou=0.699` (label de .699, title ko .932, show ko .905), list MAD 3.68-4.18, frac>40 0.015-0.024.
- **Totals**: 301 baseline-0 gates; `verify_code.py` expects 301 baselines and requires `ui-lang-profile`/`ui-lang-dialog`/`ui-lang-moves`.
