#!/usr/bin/env python3
"""All-10-language Dojo hub HUD + nav-rail parity gate.

For each shipped language this script copies `reference/saves/save.xml`, sets
`<CurrentUser Language="xx">`, runs the native `--settings-lang-probe` with
`SF2_DOJO_SHOT=<png>` (captures the settled Dojo hub BEFORE the settings dialog
opens; exits) and compares against the OracleShell hub capture
`reference/traces/ui/oracle_lang_dojo_<lang>.png`.

Compared elements (same boxes for every language):
  * nav-rail `menu` label (`Y.na("menu")` localized) — rect (130,80,235,103),
    dark ink color (47,37,27) tol 70, dil 2; pass delta<=4, IoU>=0.70;
  * HUD level / money / gem white digits — rects (110,15,260,55),
    (700,15,880,55), (900,15,1120,55), white (255,255,255) tol 30, dil 2;
    pass delta<=2, IoU>=0.80;
  * HUD Energy_Bar orange span — rect (450,25,610,50), (230,110,55) tol 55;
    pass delta<=2, IoU>=0.85.

Measured 2026-12-23: all 10 languages pass; rail worst d3/IoU .787 (ko thin
AA strokes), HUD digits d<=1/IoU .862-.947, energy d0/IoU .950-.955.

Output:
  [lang-dojo] RESULT PASS|FAIL fails=N (langs=10/10 max_rail_d=... ...)

Usage: python harness/lang_dojo_parity.py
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
OUTDIR = ROOT / ".harness" / "tmp" / "lang_dojo_parity"

LANGS = ["en", "de", "it", "fr", "pt", "ru", "es", "tr", "ja", "ko"]
CHECKS = [
    # name, rect, rgb, tol, max delta, min IoU
    ("rail", (130, 80, 235, 103), (47, 37, 27), 70, 4, 0.70),
    ("lvl", (110, 15, 260, 55), (255, 255, 255), 30, 2, 0.80),
    ("money", (700, 15, 880, 55), (255, 255, 255), 30, 2, 0.80),
    ("gem", (900, 15, 1120, 55), (255, 255, 255), 30, 2, 0.80),
    ("energy", (450, 25, 610, 50), (230, 110, 55), 55, 2, 0.85),
]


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


def main() -> int:
    fails = 0
    notes: list[str] = []
    if not GAME.is_file() or not SAVE.is_file():
        print("[lang-dojo] RESULT FAIL fails=1 (missing game.exe or save.xml)")
        return 1
    OUTDIR.mkdir(parents=True, exist_ok=True)
    base = SAVE.read_text(encoding="utf-8")
    m = re.search(r"<CurrentUser\b[^>]*>", base)
    if not m:
        print("[lang-dojo] RESULT FAIL fails=1 (no <CurrentUser> in save.xml)")
        return 1
    tag = m.group(0)
    ok_langs = 0
    worst = {c[0]: (0, 1.0) for c in CHECKS}
    for lang in LANGS:
        if 'Language="' in tag:
            newtag = re.sub(r'Language="[^"]*"', 'Language="%s"' % lang, tag, count=1)
        else:
            newtag = tag[:-1] + ' Language="%s">' % lang
        xml = base.replace(tag, newtag, 1)
        sp = OUTDIR / f"save_{lang}.xml"
        sp.write_text(xml, encoding="utf-8", newline="")
        shot = OUTDIR / f"native_{lang}.png"
        if shot.exists():
            shot.unlink()
        env = dict(os.environ)
        env["SF2_DOJO_SHOT"] = str(shot.resolve())
        env["SF2_NO_AUDIO"] = "1"
        rc = -999
        out = ""
        for _attempt in range(2):
            if shot.exists():
                shot.unlink()
            try:
                r = subprocess.run(
                    [str(GAME), str(RES), str(sp), "--settings-lang-probe",
                     "--watchdog", "60", "--keep-save"],
                    cwd=str(ROOT), env=env, capture_output=True, text=True,
                    encoding="utf-8", errors="replace", timeout=90)
                out = r.stdout or ""
                rc = r.returncode
            except subprocess.TimeoutExpired:
                out = ""
                rc = -999
            if rc == 0 and shot.is_file() and shot.stat().st_size >= 10000:
                break
            time.sleep(1.0)
        bm = re.search(r"\[dojoshot\] lang='([^']+)'", out)
        booted = bm.group(1) if bm else ""
        oracle = TRACES / f"oracle_lang_dojo_{lang}.png"
        if (rc != 0 or booted != lang or not shot.is_file()
                or not oracle.is_file() or shot.stat().st_size < 10000):
            fails += 1
            why = []
            if rc != 0:
                why.append(f"rc={rc}")
            if booted != lang:
                why.append(f"booted={booted or '?'}")
            if not shot.is_file():
                why.append("no-shot")
            if not oracle.is_file():
                why.append("missing-oracle")
            notes.append(f"{lang}:{'/'.join(why) or 'bad-shot'}")
            print(f"[lang-dojo] {lang} SKIP/FAIL ({'/'.join(why)})")
            continue
        bad = []
        lang_vals = []
        for name, rect, rgb, tol, dmax, imin in CHECKS:
            d, iou = ink_compare(shot, oracle, rect, rgb, tol)
            lang_vals.append(f"{name}=d{d},i{iou:.3f}")
            wd, wi = worst[name]
            worst[name] = (max(wd, d), min(wi, iou))
            if d > dmax or iou < imin:
                bad.append(f"{name}(d={d},iou={iou:.3f})")
        if bad:
            fails += len(bad)
            notes.append(f"{lang}:{'+'.join(bad)}")
        else:
            ok_langs += 1
        print(f"[lang-dojo] {lang} {' '.join(lang_vals)} -> "
              f"{'PASS' if not bad else 'FAIL'}")
    verdict = "PASS" if fails == 0 and ok_langs == len(LANGS) else "FAIL"
    detail = (f"langs={ok_langs}/{len(LANGS)} "
              f"max_rail_d={worst['rail'][0]} min_rail_iou={worst['rail'][1]:.3f} "
              f"max_hud_d={max(worst[k][0] for k in ('lvl', 'money', 'gem'))} "
              f"min_hud_iou={min(worst[k][1] for k in ('lvl', 'money', 'gem')):.3f} "
              f"energy_d={worst['energy'][0]} energy_iou={worst['energy'][1]:.3f}")
    if notes:
        detail += " " + " ".join(notes)
    print(f"[lang-dojo] RESULT {verdict} fails={fails} ({detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
