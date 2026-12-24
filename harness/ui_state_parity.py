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


def _shop_tab_centers(bar_h: float) -> tuple[list[float], float, float]:
    c = bar_h / 190.0
    btn_w = 200.0 * c
    step = btn_w * 1.2
    row = btn_w + 4.0 * step
    cx0 = (1280.0 - row) * 0.5 + btn_w * 0.5
    cy = 720.0 - bar_h * 0.5
    return [cx0 + i * step for i in range(5)], cy, c


def _red_badges(path: Path) -> list[tuple[float, float, float, float]]:
    a = np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)
    m = (a[:, :, 0] > 150) & (a[:, :, 1] < 90) & (a[:, :, 2] < 90)
    m[:620] = False
    cols = np.where(m.sum(axis=0) > 0)[0]
    runs = []
    st = prev = None
    for x in cols:
        if st is None:
            st = prev = int(x)
        elif x - prev <= 8:
            prev = int(x)
        else:
            runs.append((st, prev))
            st = prev = int(x)
    if st is not None:
        runs.append((st, prev))
    out = []
    for x0, x1 in runs:
        sub = m[:, x0:x1 + 1]
        ys, xs = np.where(sub)
        if len(xs) == 0:
            continue
        out.append(((x0 + x1) * 0.5, (float(ys.min()) + float(ys.max())) * 0.5 + 0.0,
                    float(x1 - x0 + 1), float(ys.max() - ys.min() + 1)))
    return out


def mode_shop_badge() -> tuple[int, str]:
    oracle = TRACES / "oracle_shop_upgrade.png"
    if not oracle.is_file():
        return 1, "missing oracle_shop_upgrade.png"
    TMP.mkdir(parents=True, exist_ok=True)
    save_copy = TMP / "shop_badge_save.xml"
    shutil.copyfile(SAVE, save_copy)
    shot = TMP / "shop_badge.png"
    if shot.exists():
        shot.unlink()
    rc = run_game([str(RES), str(save_copy), "--shop-tab-badge-probe", "--watchdog", "60",
                   "--keep-save"], {"SF2_DRAG_SHOT": str(shot)}, timeout=90)
    if rc != 0 or not shot.is_file():
        return 1 + int(rc != 0), f"native launch failed rc={rc}"
    sp = min(720.0 * 0.13, 100.0) * 0.78
    # Current OracleShell reports pointer:fine (un=false -> Eg.aa factor 1.2);
    # native uses the shipped mobile `un=true` factor 1.5. Normalize badge
    # geometry by the button node scale c so the two layouts are comparable:
    # JS Dg centre = button centre + (58,36)*c, image size = 65*c.
    tab_o, cy_o, c_o = _shop_tab_centers(sp * 1.2)
    exp = []
    for bx, by, bw, bh in _red_badges(oracle):
        k = min(range(5), key=lambda i: abs(tab_o[i] - bx))
        exp.append(((bx - tab_o[k]) / c_o, (by - cy_o) / c_o, bw / c_o, bh / c_o))
    if not exp:
        return 1, "no red badges in oracle_shop_upgrade.png"
    ex_dx = sum(e[0] for e in exp) / len(exp)
    ex_dy = sum(e[1] for e in exp) / len(exp)
    ex_sz = sum(e[2] for e in exp) / len(exp)
    ex_sh = sum(e[3] for e in exp) / len(exp)
    tab_n, cy_n, c_n = _shop_tab_centers(sp * 1.5)
    nat = _red_badges(shot)
    if not nat:
        return 1, "no native badge in --shop-tab-badge-probe shot"
    bx, by, bw, bh = nat[0]
    k = min(range(5), key=lambda i: abs(tab_n[i] - bx))
    dx = (bx - tab_n[k]) / c_n
    dy = (by - cy_n) / c_n
    sz = bw / c_n
    sh = bh / c_n
    checks = [("dx", dx, ex_dx, 2.5), ("dy", dy, ex_dy, 2.5),
              ("w", sz, ex_sz, 2.5), ("h", sh, ex_sh, 2.5)]
    fails = 0
    parts = []
    for name, got, want, thr in checks:
        diff = abs(got - want)
        if diff > thr:
            fails += 1
        parts.append(f"{name}={got:.2f}/{want:.2f}")
    return fails, " ".join(parts) + " (native/oracle normalized; thr 2.5)"


def _red_badge_tabs(path: Path, bar_h: float) -> list[int]:
    tabs, cy, c = _shop_tab_centers(bar_h)
    out = []
    for bx, by, bw, bh in _red_badges(path):
        k = min(range(5), key=lambda i: abs(tabs[i] - bx))
        out.append(k)
    return out


def mode_shop_pack_state() -> tuple[int, str]:
    oracle = TRACES / "oracle_shop_state.png"
    if not oracle.is_file():
        return 1, "missing oracle_shop_state.png"
    TMP.mkdir(parents=True, exist_ok=True)
    # Controlled seed identical to the OracleShell capture: original SEED XML
    # with Level=10, ShowUpgrades=1 and owned ARMOR_ROBE tier 200.
    idx = RUNNER_IDX.read_text(encoding="utf-8")
    m = re.search(r'var SEED = "([^"]+)"', idx)
    if not m:
        return 1, "runner SEED missing"
    raw = base64.b64decode(m.group(1))
    n = int.from_bytes(raw[:4], "little")
    xml = raw[4:4 + n].decode("utf-8")
    xml = xml.replace('ShowUpgrades="0"', 'ShowUpgrades="1"', 1)
    xml = xml.replace('Level="1"', 'Level="10"', 1)
    item = ('\t\t\t\t<Item AcquireType="Item" Count="1" DeliveryTime="0" '
            'DeliveryUpgradeLevel="0" Equipped="0" Name="ARMOR_ROBE" '
            'UpgradeLevel="200" />\n')
    xml = xml.replace('\t\t\t<Items>\n', '\t\t\t<Items>\n' + item, 1)
    seed = TMP / "shop_pack_state_seed.xml"
    seed.write_text(xml, encoding="utf-8", newline="")
    save_copy = TMP / "shop_pack_state_save.xml"
    shutil.copyfile(seed, save_copy)
    shot = TMP / "shop_pack_state.png"
    if shot.exists():
        shot.unlink()
    env = dict(os.environ)
    env.update({"SF2_NO_AUDIO": "1", "SF2_DRAG_SHOT": str(shot)})
    r = subprocess.run([str(GAME), str(RES), str(save_copy), "--shop-state-probe",
                        "--watchdog", "60", "--keep-save"], cwd=str(ROOT), env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       encoding="utf-8", errors="replace", timeout=90)
    if r.returncode != 0 or not shot.is_file():
        return 1 + int(r.returncode != 0), f"native launch failed rc={r.returncode}"
    mm = re.search(r"\[shopstate\] tab_badges=([0-9,]+)", r.stdout)
    got_badges = mm.group(1) if mm else "?"
    want_badges = "2,2,1,1,0"  # OracleShell oracle_shop_state.png badges
    fails = 0
    parts = [f"badges={got_badges}/{want_badges}"]
    if got_badges != want_badges:
        fails += 1
    checks = [
        ("title", (835, 175, 1040, 255), (47, 37, 27), 35, 3, 0.80),
        ("stat", (870, 255, 1050, 300), (47, 37, 27), 35, 3, 0.80),
        ("price", (900, 455, 1020, 515), (47, 37, 27), 35, 3, 0.80),
    ]
    for name, rect, rgb, tol, dmax, imin in checks:
        d, iou, _, _ = ink_compare(shot, oracle, rect, rgb, tol=tol)
        if d > dmax or iou < imin:
            fails += 1
        parts.append(f"{name}(d={d},iou={iou:.3f})")
    sp = min(720.0 * 0.13, 100.0) * 0.78
    nat_tabs = _red_badge_tabs(shot, sp * 1.5)
    or_tabs = _red_badge_tabs(oracle, sp * 1.2)
    parts.append("badge_tabs=%s/%s" % (nat_tabs, or_tabs))
    if nat_tabs != or_tabs or len(nat_tabs) != 4:
        fails += 1
    return fails, " ".join(parts)


def _mask_compare(pa: Path, pb: Path, rect: tuple[int, int, int, int],
                  kind: str, dil: int = 2) -> tuple[int, float, tuple | None, tuple | None]:
    a = np.asarray(Image.open(pa).convert("RGB"), dtype=np.int16)
    b = np.asarray(Image.open(pb).convert("RGB"), dtype=np.int16)
    x0, y0, x1, y1 = rect
    if kind == "white":
        ma = ((a[y0:y1, x0:x1, 0] > 235) & (a[y0:y1, x0:x1, 1] > 230) &
              (a[y0:y1, x0:x1, 2] > 215))
        mb = ((b[y0:y1, x0:x1, 0] > 235) & (b[y0:y1, x0:x1, 1] > 230) &
              (b[y0:y1, x0:x1, 2] > 215))
    else:  # red stripe texture
        def red(im: np.ndarray) -> np.ndarray:
            return ((im[:, :, 0] > 90) & (im[:, :, 1] < 95) & (im[:, :, 2] < 80) &
                    (im[:, :, 0] > im[:, :, 1] + 40))
        ma = red(a[y0:y1, x0:x1])
        mb = red(b[y0:y1, x0:x1])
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


def mode_shop_discount() -> tuple[int, str]:
    oracle = TRACES / "oracle_shop_discount.png"
    if not oracle.is_file():
        return 1, "missing oracle_shop_discount.png"
    TMP.mkdir(parents=True, exist_ok=True)
    # Controlled seed identical to the OracleShell capture: original SEED XML
    # with <Battles> emptied (the `oracle_shop_l1.png` / discount state).
    idx = RUNNER_IDX.read_text(encoding="utf-8")
    m = re.search(r'var SEED = "([^"]+)"', idx)
    if not m:
        return 1, "runner SEED missing"
    raw = base64.b64decode(m.group(1))
    n = int.from_bytes(raw[:4], "little")
    xml = raw[4:4 + n].decode("utf-8")
    xml = re.sub(r"<Battles>[\s\S]*?</Battles>",
                 "<Battles>\n\t\t\t</Battles>", xml, count=1)
    seed = TMP / "shop_discount_seed.xml"
    seed.write_text(xml, encoding="utf-8", newline="")
    save_copy = TMP / "shop_discount_save.xml"
    shutil.copyfile(seed, save_copy)
    shot = TMP / "shop_discount.png"
    if shot.exists():
        shot.unlink()
    env = dict(os.environ)
    env.update({"SF2_NO_AUDIO": "1", "SF2_DRAG_SHOT": str(shot)})
    r = subprocess.run([str(GAME), str(RES), str(save_copy), "--shop-discount-probe",
                        "--watchdog", "60", "--keep-save"], cwd=str(ROOT), env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       encoding="utf-8", errors="replace", timeout=90)
    if r.returncode != 0 or not shot.is_file():
        return 1 + int(r.returncode != 0), f"native launch failed rc={r.returncode}"
    fails = 0
    parts = []
    if "open=1 percent=25 -> PASS" not in r.stdout:
        fails += 1
        parts.append("discprobe=FAIL")
    else:
        parts.append("discprobe=PASS")
    checks = [
        ("title", (835, 175, 1040, 255), (47, 37, 27), 35, 3, 0.85),
        ("stat", (865, 258, 1000, 300), (47, 37, 27), 35, 3, 0.80),
        ("price", (900, 455, 1020, 515), (47, 37, 27), 35, 3, 0.85),
    ]
    for name, rect, rgb, tol, dmax, imin in checks:
        d, iou, _, _ = ink_compare(shot, oracle, rect, rgb, tol=tol)
        if d > dmax or iou < imin:
            fails += 1
        parts.append(f"{name}(d={d},iou={iou:.3f})")
    # White discount label `-25%` (Qh default natural eF, white, top-left) and
    # red `pieces/Stripe` image (natural 765x114 local, clipped by scroller).
    for name, kind, rect, dmax, imin in [
        ("disc_label", "white", (470, 390, 810, 530), 2, 0.80),
        ("disc_stripe", "red", (470, 390, 810, 530), 5, 0.90),
    ]:
        d, iou, _, _ = _mask_compare(shot, oracle, rect, kind)
        if d > dmax or iou < imin:
            fails += 1
        parts.append(f"{name}(d={d},iou={iou:.3f})")
    return fails, " ".join(parts)


def main() -> int:
    mode = os.environ.get("UI_STATE_MODE", "")
    if mode == "map-survival":
        fails, detail = mode_map_survival()
    elif mode == "profile-achiev":
        fails, detail = mode_profile_achiev()
    elif mode == "shop-badge":
        fails, detail = mode_shop_badge()
    elif mode == "shop-pack-state":
        fails, detail = mode_shop_pack_state()
    elif mode == "shop-discount":
        fails, detail = mode_shop_discount()
    else:
        fails, detail = 1, f"unknown UI_STATE_MODE='{mode}'"
    verdict = "PASS" if fails == 0 else "FAIL"
    print(f"[ui-state] {mode} {detail} -> {verdict}")
    print(f"[ui-state] RESULT {verdict} fails={fails} (mode={mode} {detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
