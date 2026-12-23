#!/usr/bin/env python3
"""Baseline-0 pixel parity gates for extra profile/shop/map UI states.

Two modes (selected by `UI_STATE_MODE` env var, set by harness/gates.py):

* `map-survival`: builds the oracle `?battle=Survival` save from the runner's
  original SEED XML (`<Battles>` rewritten to `ZONE_1|Survival|`,
  `CurrentZone="ZONE_1" MapFocus="ZONE_1|Survival|1"`), runs the native
  `--act-probe map` with `SF2_MAP_SHOT`, and compares the right info-panel
  body + node label against the OracleShell capture
  `reference/traces/ui/oracle_map_surv.png` (same Survival state).
  Checks the 2026-12-23 fixes: node labels (`Qr` `ua(60)` + `ea.a1/menu_eF`
  + `Ia(128)` centred, was 0.75x left-aligned off-centre); survival labels
  (`nk` `Ia(128)` centre both + colour `Na.cd(5517339)` = (84,48,27), was
  wrong brown + fit-clamped); badge rows (`ci.ba`/`Ig.ba` `(a-g)*.16`,
  tight ink width, per-item icons/digits).

* `profile-achiev`: copies `reference/saves/save.xml` to a temp save, runs
  the native `--achiev-probe` with `SF2_DRAG_SHOT`, and compares the settled
  row-0 Achievements panel against `reference/traces/ui/oracle_prof_tab2.png`
  (same "Ни царапины" state). Checks the 2026-12-23 profile fixes: Yr content
  insets + `Tm` title, `as` description scale/leading/centre, `sq` rich
  reward line with exact inline-image size/pen, `is` counter scale/fit, and
  exact ink-centred multiline placement.

All temp files stay under `.harness/tmp/ui_state_parity/`; the real save is
never modified (a copy path is passed as the positional save argument).

Output (one machine-readable line):
  [ui-state] RESULT PASS|FAIL fails=N (mode=... detail...)
"""
from __future__ import annotations

import base64
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from PIL import Image, ImageFilter
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / "build" / "app" / "game" / "Release" / "game.exe"
RES = ROOT / "reference" / "www" / "res"
SAVE = ROOT / "reference" / "saves" / "save.xml"
TRACES = ROOT / "reference" / "traces" / "ui"
TMP = ROOT / ".harness" / "tmp" / "ui_state_parity"
RUNNER_IDX = ROOT / "reference" / "runner" / "index.html"


def ink_compare(pa: Path, pb: Path, rect: tuple[int, int, int, int],
                rgb: tuple[int, int, int], tol: int = 35,
                dil: int = 2) -> tuple[int, float, tuple | None, tuple | None]:
    a = np.asarray(Image.open(pa).convert("RGB"), dtype=np.int16)
    b = np.asarray(Image.open(pb).convert("RGB"), dtype=np.int16)
    x0, y0, x1, y1 = rect
    target = np.array(rgb, dtype=np.int16)
    ma = np.abs(a[y0:y1, x0:x1] - target).max(axis=2) <= tol
    mb = np.abs(b[y0:y1, x0:x1] - target).max(axis=2) <= tol
    ya, xa = np.where(ma)
    yb, xb = np.where(mb)
    if len(xa) == 0 or len(xb) == 0:
        return 999, 0.0, None, None
    bba = (int(xa.min()) + x0, int(ya.min()) + y0,
           int(xa.max()) + x0, int(ya.max()) + y0)
    bbb = (int(xb.min()) + x0, int(yb.min()) + y0,
           int(xb.max()) + x0, int(yb.max()) + y0)
    delta = max(abs(bba[i] - bbb[i]) for i in range(4))
    k = 2 * dil + 1
    da = np.asarray(Image.fromarray((ma * 255).astype("uint8")).filter(
        ImageFilter.MaxFilter(k))) > 0
    db = np.asarray(Image.fromarray((mb * 255).astype("uint8")).filter(
        ImageFilter.MaxFilter(k))) > 0
    u = int((da | db).sum())
    iou = float((da & db).sum()) / float(u) if u else 1.0
    return delta, iou, bba, bbb


def run_game(args: list[str], extra_env: dict[str, str], timeout: int = 90) -> int:
    env = dict(os.environ)
    env.update({"SF2_NO_AUDIO": "1"})
    env.update(extra_env)
    r = subprocess.run([str(GAME)] + args, cwd=str(ROOT), env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, encoding="utf-8", errors="replace",
                       timeout=timeout)
    return r.returncode


def mode_map_survival() -> tuple[int, str]:
    oracle = TRACES / "oracle_map_surv.png"
    if not oracle.is_file():
        return 1, "missing oracle_map_surv.png"
    TMP.mkdir(parents=True, exist_ok=True)
    idx = RUNNER_IDX.read_text(encoding="utf-8")
    m = re.search(r'var SEED = "([^"]+)"', idx)
    if not m:
        return 1, "runner SEED missing"
    raw = base64.b64decode(m.group(1))
    n = int.from_bytes(raw[:4], "little")
    xml = raw[4:4 + n].decode("utf-8")
    xml2 = re.sub(r"<Battles>[\s\S]*?</Battles>",
                  '<Battles>\n\t\t\t\t<Battle Locked="0" Name="ZONE_1|Survival|" />\n\t\t\t</Battles>',
                  xml, count=1)
    xml2 = re.sub(r'CurrentZone="[^"]*"',
                  'CurrentZone="ZONE_1" MapFocus="ZONE_1|Survival|1"',
                  xml2, count=1)
    seed = TMP / "map_survival_seed.xml"
    seed.write_text(xml2, encoding="utf-8", newline="")
    shot = TMP / "map_survival.png"
    if shot.exists():
        shot.unlink()
    rc = run_game([str(RES), str(seed), "--act-probe", "map", "--watchdog", "60",
                   "--keep-save"], {"SF2_MAP_SHOT": str(shot)}, timeout=90)
    if rc != 0 or not shot.is_file():
        return 1 + int(rc != 0), f"native launch failed rc={rc}"
    checks = [
        ("node", (240, 530, 540, 600), (0, 0, 0), 40, 3, 0.80),
        ("title", (1020, 80, 1260, 125), (47, 37, 27), 35, 2, 0.85),
        ("min_lbl", (1040, 305, 1190, 345), (84, 48, 27), 35, 3, 0.85),
        ("max_lbl", (1040, 392, 1190, 432), (84, 48, 27), 35, 3, 0.85),
        ("min_digits", (1080, 340, 1200, 380), (47, 37, 27), 35, 3, 0.80),
        ("max_digits", (1060, 430, 1220, 465), (47, 37, 27), 35, 3, 0.80),
    ]
    fails = 0
    parts = []
    for name, rect, rgb, tol, dmax, imin in checks:
        d, iou, _, _ = ink_compare(shot, oracle, rect, rgb, tol=tol)
        ok = d <= dmax and iou >= imin
        if not ok:
            fails += 1
        parts.append(f"{name}(d={d},iou={iou:.3f})")
    return fails, " ".join(parts)


def mode_profile_achiev() -> tuple[int, str]:
    oracle = TRACES / "oracle_prof_tab2.png"
    if not oracle.is_file():
        return 1, "missing oracle_prof_tab2.png"
    TMP.mkdir(parents=True, exist_ok=True)
    save_copy = TMP / "profile_achiev_save.xml"
    shutil.copyfile(SAVE, save_copy)
    shot = TMP / "profile_achiev.png"
    if shot.exists():
        shot.unlink()
    rc = run_game([str(RES), str(save_copy), "--achiev-probe", "--watchdog", "60",
                   "--keep-save"], {"SF2_DRAG_SHOT": str(shot)}, timeout=90)
    if rc != 0 or not shot.is_file():
        return 1 + int(rc != 0), f"native launch failed rc={rc}"
    checks = [
        ("title", (810, 190, 1060, 255), (47, 37, 27), 35, 3, 0.85),
        ("desc", (810, 260, 1060, 375), (47, 37, 27), 35, 3, 0.80),
        ("reward_l", (820, 380, 975, 420), (47, 37, 27), 35, 3, 0.70),
        ("reward_n", (1010, 380, 1040, 420), (47, 37, 27), 35, 3, 0.55),
        ("counter1", (650, 336, 730, 375), (47, 37, 27), 35, 3, 0.80),
        ("counter2", (640, 440, 730, 475), (47, 37, 27), 35, 3, 0.80),
    ]
    fails = 0
    parts = []
    for name, rect, rgb, tol, dmax, imin in checks:
        d, iou, _, _ = ink_compare(shot, oracle, rect, rgb, tol=tol)
        ok = d <= dmax and iou >= imin
        if not ok:
            fails += 1
        parts.append(f"{name}(d={d},iou={iou:.3f})")
    return fails, " ".join(parts)


def main() -> int:
    mode = os.environ.get("UI_STATE_MODE", "")
    if mode == "map-survival":
        fails, detail = mode_map_survival()
    elif mode == "profile-achiev":
        fails, detail = mode_profile_achiev()
    else:
        fails, detail = 1, f"unknown UI_STATE_MODE='{mode}'"
    verdict = "PASS" if fails == 0 else "FAIL"
    print(f"[ui-state] {mode} {detail} -> {verdict}")
    print(f"[ui-state] RESULT {verdict} fails={fails} (mode={mode} {detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
