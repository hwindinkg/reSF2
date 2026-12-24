#!/usr/bin/env python3
"""Non-RU localized Profile Moves-tab parity gate.

For en/de/fr/ja/ko this copies `reference/saves/save.xml`, sets
`<CurrentUser Language="xx">`, runs native `--moves-damage-probe` with
`SF2_DRAG_SHOT=<png>` (default selection, Fists moves list) and compares
against fresh OracleShell captures
`reference/traces/ui/oracle_lang_moves_<lang>.png` (same post-tutorial seed,
Profile opened from the Dojo nav rail, Moves tab selected).

The default probe exits 1 when `SF2_MOVE` is unset because its CLI contract
requires a selected move; the capture is still emitted and the script accepts
rc 0/1 only when stdout reports `[kudmg] shot` and the PNG is non-empty.

Checked localized elements:
  * move keys-description label row0 (`Automatically`/`Automatiquement`/
    `自動`/...) dark ink, rect (595,315,805,360);
  * selected move title in the right panel (`Block`/`Bloquer`/`ブロック`/...),
    rect (820,190,1050,265);
  * SHOW button caption (`SHOW`/`MONTRER`/`表示`/...), rect
    (850,458,1020,492);
  * moves-list region (490,290,790,555) MAD / strong-diff fraction, which
    also covers the partially clipped third row (the old
    `ry + cell_h > v.W` skip dropped it; fixed 2026-12-24 with the scroller
    clip and `ry >= list_bottom` break).

Pass: ink bbox delta <=3 px, dil2 IoU >=0.65 label / >=0.90 title /
>=0.85 show; list MAD <=7.0 and frac>40 <=0.05.
Measured 2026-12-24: langs=5/5, worst label d2/.699 (de), title d1/.932 (ko),
show d1/.905 (ko), list MAD 3.68-4.18, frac 0.015-0.024.

Temp saves/shots live under `.harness/tmp/lang_moves_parity/`; the real save
is never modified (a copy path is passed as the positional save argument).

Output:
  [lang-moves] RESULT PASS|FAIL fails=N (langs=5/5 max_d=... min_iou=...)
"""
from __future__ import annotations

import os
import re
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
OUTDIR = ROOT / ".harness" / "tmp" / "lang_moves_parity"

LANGS = ["en", "de", "fr", "ja", "ko"]
CHECKS = [
    # name, rect, rgb, tol, max delta, min IoU
    ("label", (595, 315, 805, 360), (47, 37, 27), 35, 3, 0.65),
    ("title", (820, 190, 1050, 265), (47, 37, 27), 35, 3, 0.90),
    ("show", (850, 458, 1020, 492), (47, 37, 27), 35, 3, 0.85),
]
LIST_RECT = (490, 290, 790, 555)
LIST_MAX_MAD = 7.0
LIST_MAX_FRAC = 0.05


def ink_compare(path_a: Path, path_b: Path, rect, rgb, tol: int):
    a = np.asarray(Image.open(path_a).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(path_b).convert("RGB")).astype(np.int16)
    x0, y0, x1, y1 = rect
    ma = np.abs(a[y0:y1, x0:x1] - np.array(rgb, dtype=np.int16)).max(axis=2) <= tol
    mb = np.abs(b[y0:y1, x0:x1] - np.array(rgb, dtype=np.int16)).max(axis=2) <= tol
    ya, xa = np.where(ma)
    yb, xb = np.where(mb)
    if len(xa) == 0 or len(xb) == 0:
        return 999, 0.0
    bba = (int(xa.min()) + x0, int(ya.min()) + y0,
           int(xa.max()) + x0, int(ya.max()) + y0)
    bbb = (int(xb.min()) + x0, int(yb.min()) + y0,
           int(xb.max()) + x0, int(yb.max()) + y0)
    delta = max(abs(bba[i] - bbb[i]) for i in range(4))
    da = np.asarray(Image.fromarray((ma * 255).astype(np.uint8)).filter(
        ImageFilter.MaxFilter(5))) > 0
    db = np.asarray(Image.fromarray((mb * 255).astype(np.uint8)).filter(
        ImageFilter.MaxFilter(5))) > 0
    u = int((da | db).sum())
    iou = float((da & db).sum()) / float(u) if u else 1.0
    return delta, iou


def region_diff(path_a: Path, path_b: Path, rect):
    a = np.asarray(Image.open(path_a).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(path_b).convert("RGB")).astype(np.int16)
    x0, y0, x1, y1 = rect
    d = np.abs(a[y0:y1, x0:x1] - b[y0:y1, x0:x1])
    return float(d.mean()), float((d.max(axis=2) > 40).mean())


def main() -> int:
    fails = 0
    notes: list[str] = []
    if not GAME.is_file() or not SAVE.is_file():
        print("[lang-moves] RESULT FAIL fails=1 (missing game.exe or save.xml)")
        return 1
    OUTDIR.mkdir(parents=True, exist_ok=True)
    base = SAVE.read_text(encoding="utf-8")
    m = re.search(r"<CurrentUser\b[^>]*>", base)
    if not m:
        print("[lang-moves] RESULT FAIL fails=1 (no <CurrentUser> in save.xml)")
        return 1
    tag = m.group(0)
    ok_langs = 0
    worst_d = 0
    worst_iou = 1.0
    for lang in LANGS:
        if 'Language="' in tag:
            newtag = re.sub(r'Language="[^"]*"', 'Language="%s"' % lang, tag, count=1)
        else:
            newtag = tag[:-1] + ' Language="%s">' % lang
        xml = base.replace(tag, newtag, 1)
        sp = OUTDIR / f"save_{lang}.xml"
        sp.write_text(xml, encoding="utf-8", newline="")
        shot = OUTDIR / f"native_{lang}.png"
        env = dict(os.environ)
        env["SF2_DRAG_SHOT"] = str(shot.resolve())
        env["SF2_NO_AUDIO"] = "1"
        env.pop("SF2_MOVE", None)
        rc = -999
        captured = False
        for _attempt in range(2):
            if shot.exists():
                shot.unlink()
            try:
                r = subprocess.run(
                    [str(GAME), str(RES), str(sp), "--moves-damage-probe",
                     "--watchdog", "60", "--keep-save"],
                    cwd=str(ROOT), env=env, capture_output=True, text=True,
                    encoding="utf-8", errors="replace", timeout=90)
                rc = r.returncode
                captured = "[kudmg] shot" in (r.stdout or "")
            except subprocess.TimeoutExpired:
                rc = -999
            if rc in (0, 1) and captured and shot.is_file() and shot.stat().st_size >= 10000:
                break
            time.sleep(1.0)
        oracle = TRACES / f"oracle_lang_moves_{lang}.png"
        if rc not in (0, 1) or not captured or not shot.is_file() or not oracle.is_file() or shot.stat().st_size < 10000:
            fails += 1
            why = []
            if rc not in (0, 1):
                why.append(f"rc={rc}")
            if not captured:
                why.append("no-shot-log")
            if not shot.is_file():
                why.append("no-shot")
            if not oracle.is_file():
                why.append("missing-oracle")
            notes.append(f"{lang}:{'/'.join(why) or 'bad-shot'}")
            print(f"[lang-moves] {lang} SKIP/FAIL ({'/'.join(why)})")
            continue
        bad = []
        lang_d = 0
        lang_i = 1.0
        vals = []
        for name, rect, rgb, tol, dmax, imin in CHECKS:
            d, iou = ink_compare(shot, oracle, rect, rgb, tol)
            lang_d = max(lang_d, d)
            lang_i = min(lang_i, iou)
            vals.append(f"{name}=d{d},i{iou:.3f}")
            if d > dmax or iou < imin:
                bad.append(f"{name}(d={d},iou={iou:.3f})")
        mad, frac = region_diff(shot, oracle, LIST_RECT)
        vals.append(f"list=mad{mad:.2f},frac{frac:.3f}")
        if mad > LIST_MAX_MAD or frac > LIST_MAX_FRAC:
            bad.append(f"list(mad={mad:.2f},frac={frac:.3f})")
        worst_d = max(worst_d, lang_d)
        worst_iou = min(worst_iou, lang_i)
        if bad:
            fails += len(bad)
            notes.append(f"{lang}:{'+'.join(bad)}")
        else:
            ok_langs += 1
        print(f"[lang-moves] {lang} {' '.join(vals)} -> {'PASS' if not bad else 'FAIL'}")
    verdict = "PASS" if fails == 0 and ok_langs == len(LANGS) else "FAIL"
    detail = (f"langs={ok_langs}/{len(LANGS)} max_d={worst_d} "
              f"min_iou={worst_iou:.3f}")
    if notes:
        detail += " " + " ".join(notes)
    print(f"[lang-moves] RESULT {verdict} fails={fails} ({detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
