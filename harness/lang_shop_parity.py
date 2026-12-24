#!/usr/bin/env python3
"""Non-RU localized Shop detail-panel parity gate.

For en/de/fr/ja/ko this copies `reference/saves/save.xml`, sets
`<CurrentUser Language="xx">`, runs native `--shop-state-probe` with
`SF2_DRAG_SHOT=<png>` (fresh level-1 Weapon tab, selected `WEAPON_KNIVES`)
and compares the localized right panel against fresh OracleShell captures
`reference/traces/ui/oracle_lang_shop_<lang>.png` (same post-tutorial seed,
Shop opened from the Dojo nav rail).

Checks the localized item title (`Knives`/`Messer`/`Couteaux`/`ナイフ`/`나이프`),
stat value and discounted-capable price plate ink: bbox delta <=3 px and
dil2 IoU >=0.80. Measured 2026-12-24: langs=5/5, worst title d1/.932 (ko),
stat d1/.835 (ko), price d0/.855 (ja).

Temp saves/shots live under `.harness/tmp/lang_shop_parity/`; the real save is
never modified (a copy path is passed as the positional save argument).

Output:
  [lang-shop] RESULT PASS|FAIL fails=N (langs=5/5 max_d=... min_iou=...)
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
OUTDIR = ROOT / ".harness" / "tmp" / "lang_shop_parity"

LANGS = ["en", "de", "fr", "ja", "ko"]
CHECKS = [
    ("title", (835, 175, 1040, 255), (47, 37, 27), 35, 3, 0.80),
    ("stat", (870, 255, 1050, 300), (47, 37, 27), 35, 3, 0.80),
    ("price", (900, 455, 1020, 515), (47, 37, 27), 35, 3, 0.80),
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
        print("[lang-shop] RESULT FAIL fails=1 (missing game.exe or save.xml)")
        return 1
    OUTDIR.mkdir(parents=True, exist_ok=True)
    base = SAVE.read_text(encoding="utf-8")
    m = re.search(r"<CurrentUser\b[^>]*>", base)
    if not m:
        print("[lang-shop] RESULT FAIL fails=1 (no <CurrentUser> in save.xml)")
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
        if shot.exists():
            shot.unlink()
        env = dict(os.environ)
        env["SF2_DRAG_SHOT"] = str(shot.resolve())
        env["SF2_NO_AUDIO"] = "1"
        rc = -999
        for _attempt in range(2):
            if shot.exists():
                shot.unlink()
            try:
                r = subprocess.run(
                    [str(GAME), str(RES), str(sp), "--shop-state-probe",
                     "--watchdog", "60", "--keep-save"],
                    cwd=str(ROOT), env=env, capture_output=True, text=True,
                    encoding="utf-8", errors="replace", timeout=90)
                rc = r.returncode
            except subprocess.TimeoutExpired:
                rc = -999
            if rc == 0 and shot.is_file() and shot.stat().st_size >= 10000:
                break
            time.sleep(1.0)
        oracle = TRACES / f"oracle_lang_shop_{lang}.png"
        if rc != 0 or not shot.is_file() or not oracle.is_file() or shot.stat().st_size < 10000:
            fails += 1
            why = []
            if rc != 0:
                why.append(f"rc={rc}")
            if not shot.is_file():
                why.append("no-shot")
            if not oracle.is_file():
                why.append("missing-oracle")
            notes.append(f"{lang}:{'/'.join(why) or 'bad-shot'}")
            print(f"[lang-shop] {lang} SKIP/FAIL ({'/'.join(why)})")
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
        worst_d = max(worst_d, lang_d)
        worst_iou = min(worst_iou, lang_i)
        if bad:
            fails += len(bad)
            notes.append(f"{lang}:{'+'.join(bad)}")
        else:
            ok_langs += 1
        print(f"[lang-shop] {lang} {' '.join(vals)} -> {'PASS' if not bad else 'FAIL'}")
    verdict = "PASS" if fails == 0 and ok_langs == len(LANGS) else "FAIL"
    detail = (f"langs={ok_langs}/{len(LANGS)} max_d={worst_d} "
              f"min_iou={worst_iou:.3f}")
    if notes:
        detail += " " + " ".join(notes)
    print(f"[lang-shop] RESULT {verdict} fails={fails} ({detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
