# External data blockers (verified inventory, 2026-12-16)

These items are **absent from the shipped archives** (not missing port code).
The same data gap exists in the shipped JS data; the port mirrors the JS
behavior for the available data. Verification status (2026-12-21):
`anim_model_probe` reports the exact 29 moves.xml stems with no clip in either
shipped animation archive (the 3 base stems below + 26 CDN-pack/unused stems);
`quest-zones-probe` verifies all 14 absent CDN/raid quest files skip cleanly
through the JS `Ixb` file-exists gate (0 registered, no crash);
`scene_probe` verifies the 45 native location directories and the 3 missing
dirs' absence parity. The external files themselves remain unavailable offline.

## 1. Missing animation clip stems (3)

Referenced by decompressed `xml.9e0b4b10.dat` (moves data), absent from
decompressed `animations.b22c72ff.dat` and `animations_dojo.3314a7de.dat`
(566 animation entries total, 0 hits):

- `ranged_potion_throw_weapon`
- `magic_empty`
- `simple_idle_anim`

Affected moves resolve no clip on both sides equally today.

**Unblock path:** a build/archive that ships these animation stems (or an
official asset pack containing them); add the entries to the animation archive
loader, then gate the affected moves (`RootPotion`/`Blackness` hands) with the
existing move/pose probes.

## 2. Missing CDN quest files (12)

Referenced by the shipped XML/config, but not present in `reference/extracted/`
(only `quests.xml`, `quest_extensions/{item_restore_quests,offers,promotions_from_first_session,test_quests,tutorial_quests,update_quests,update_quests_start,sensei_arc,battles,energy,hardmode,packs,utils,advertising,facebook,login_notify}.xml`
and `zone_1`/`zone_2` core + `zone_1..7` story exist):

- `dynamic_discounts`
- `promotions`
- `offers_quests`
- `premium_packs`
- `china_quests`
- `switch_quests`
- `f2p_quests`
- `cashback_quests`
- `eclipse_quests`
- `zone_3/core`
- `zone_4/core`
- `zone_5/core`

`eclipse_quests` is not named in the shipped XML data; `switch_quests`,
`f2p_quests`, `cashback_quests` are referenced from `quests.xml`/`advertising.xml`
but the files are absent. The JS loader fetches these from CDN packs
(`config_cdn.xml` packs section; e.g. `ZONE_RAID` unity_pack URLs at
`assets.nekkimobile.ru`, `Active=0` in the shipped snapshot).

**Unblock path:** fetch/obtain the CDN packs referenced in
`config_cdn.xml` (or a build that bundles them), place them under the extracted
quest tree, then run the quest gates (`quest-action-probe`, `quest-lock-probe`,
`quest-query-probe`) and extend zone story probes beyond the tutorial.

## 3. Raid tree (`ZONE_RAID`)

`raid_stages_default.xml` is present locally, but the raid quest chain
(`raid_quests`, `update_1_2_0_0` referenced from `settings.xml`) is absent and
the `ZONE_RAID` pack is CDN-only (`Active=0` in the shipped snapshot).

**Unblock path:** same CDN pack acquisition as above; then add a raid-chain
oracle scenario (post-story save) and gate quest/battle progression. Raid
support also depends on `SysInfo.RaidsSupport`, which the port currently forces
to 0 offline to mirror the shipped JS behavior.
