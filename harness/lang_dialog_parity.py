#!/usr/bin/env python3
"""Non-RU localized Dialog (shop buy-confirm) parity gate.

For en/de/fr/ja/ko this copies `reference/saves/save.xml`, sets
`<CurrentUser Language="xx">` and opens the shop (`--act-probe shopflash
--hidden`, env `SF2_SHOP_CONFIRM_SHOT=<png>`) to capture the localized
`ph` confirm dialog, then compares it against fresh OracleShell captures
`reference/traces/ui/oracle_lang_dialog_<lang>.png` (same post-tutorial seed,
Shop opened from the Dojo nav rail, price plate tapped).

Checked localized elements:
  * dialog title `Vc` (`ua(152)` -> `152*ea.a1`, centre-x/y) dark-brown ink
    tol35, rect (500,145,790,215);
  * confirm body `ph.kb` (`Fa(950,550)`, `ua(125)` -> 100/125, `Kc(.9)`,
    centre-x, rich `<image>gold</image>` + price), rect (330,235,950,515);
  * left (Cancel, secondary Dark plate) and right (Buy, primary White plate)
    captions: `Bb.V` fitted via `mk()` then `od.EF(3)` shared `AOa(min)`
    (which multiplies `ea.a1` again), rects (385,540,580,582) and
    (690,540,900,582);
  * inline gold coin sprite bbox (must have no stray separator gap).

Pass: bbox delta <=3 px AND dil2 IoU >=0.84 body / >=0.80 buttons /
>=0.90 title; coin bbox delta <=2 px.
Measured after the localized title/body/AOa/space fixes (2026-12-24):
langs=5/5, worst title d1/.961 (ko), body d2/.918 (en), btnL d2/.876 (ko),
btnR d1/.890 (ko), coin d1 (ko).

Temp saves/shots live under `.harness/tmp/lang_dialog_parity/`; the real save
is never modified (a copy path is passed as the positional save argument).

Output:
  [lang-dialog] RESULT PASS|FAIL fails=N (langs=5/5 max_d=... min_iou=...)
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
OUTDIR = ROOT / ".harness" / "tmp" / "lang_dialog_parity"

LANGS = ["en", "de", "fr", "ja", "ko"]
CHECKS = [
    # name, rect, rgb, tol, max delta, min IoU
    ("title", (500, 145, 790, 215), (103, 62, 36), 35, 3, 0.90),
    ("body", (330, 235, 950, 515), (47, 37, 27), 30, 3, 0.84),
    ("btnL", (385, 540, 580, 582), (47, 37, 27), 20, 3, 0.80),
    ("btnR", (690, 540, 900, 582), (47, 37, 27), 20, 3, 0.80),
]


def ink_compare(path_a: Path, path_b: Path, rect, rgb, tol: int, minc: int = 1):
    a = np.asarray(Image.open(path_a).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(path_b).convert("RGB")).astype(np.int16)
    x0, y0, x1, y1 = rect
    ma = np.abs(a[y0:y1, x0:x1] - np.array(rgb, dtype=np.int16)).max(axis=2) <= tol
    mb = np.abs(b[y0:y1, x0:x1] - np.array(rgb, dtype=np.int16)).max(axis=2) <= tol

    def _bbox(m):
        if minc <= 1:
            ys, xs = np.where(m)
        else:
            xs = np.where(m.sum(axis=0) >= minc)[0]
            ys = np.where(m.sum(axis=1) >= minc)[0]
        if len(xs) == 0 or len(ys) == 0:
            return None
        return (int(xs.min()) + x0, int(ys.min()) + y0,
                int(xs.max()) + x0, int(ys.max()) + y0)

    bba = _bbox(ma)
    bbb = _bbox(mb)
    if bba is None or bbb is None:
        return 999, 0.0
    delta = max(abs(bba[i] - bbb[i]) for i in range(4))
    da = np.asarray(Image.fromarray((ma * 255).astype(np.uint8)).filter(
        ImageFilter.MaxFilter(5))) > 0
    db = np.asarray(Image.fromarray((mb * 255).astype(np.uint8)).filter(
        ImageFilter.MaxFilter(5))) > 0
    u = int((da | db).sum())
    iou = float((da & db).sum()) / float(u) if u else 1.0
    return delta, iou


def coin_bbox(path: Path):
    """Bounding box of the bright-gold inline coin sprite in the body area."""
    a = np.asarray(Image.open(path).convert("RGB")).astype(np.int16)
    reg = a[380:515, 520:700]
    r, g, bl = reg[:, :, 0], reg[:, :, 1], reg[:, :, 2]
    m = (r - bl > 95) & (r > 180) & (g > 130)
    ys, xs = np.where(m)
    if len(xs) == 0:
        return None
    return (int(xs.min()) + 520, int(ys.min()) + 380,
            int(xs.max()) + 520, int(ys.max()) + 380)


def main() -> int:
    fails = 0
    notes: list[str] = []
    if not GAME.is_file() or not SAVE.is_file():
        print("[lang-dialog] RESULT FAIL fails=1 (missing game.exe or save.xml)")
        return 1
    OUTDIR.mkdir(parents=True, exist_ok=True)
    base = SAVE.read_text(encoding="utf-8")
    m = re.search(r"<CurrentUser\b[^>]*>", base)
    if not m:
        print("[lang-dialog] RESULT FAIL fails=1 (no <CurrentUser> in save.xml)")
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
        env["SF2_SHOP_CONFIRM_SHOT"] = str(shot.resolve())
        env["SF2_NO_AUDIO"] = "1"
        rc = -999
        for _attempt in range(2):
            if shot.exists():
                shot.unlink()
            try:
                r = subprocess.run(
                    [str(GAME), str(RES), str(sp), "--act-probe", "shopflash",
                     "--hidden", "--watchdog", "60", "--keep-save"],
                    cwd=str(ROOT), env=env, capture_output=True, text=True,
                    encoding="utf-8", errors="replace", timeout=90)
                rc = r.returncode
            except subprocess.TimeoutExpired:
                rc = -999
            if rc == 0 and shot.is_file() and shot.stat().st_size >= 10000:
                break
            time.sleep(1.0)
        oracle = TRACES / f"oracle_lang_dialog_{lang}.png"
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
            print(f"[lang-dialog] {lang} SKIP/FAIL ({'/'.join(why)})")
            continue
        bad = []
        lang_d = 0
        lang_i = 1.0
        vals = []
        for name, rect, rgb, tol, dmax, imin in CHECKS:
            d, iou = ink_compare(shot, oracle, rect, rgb, tol,
                                  minc=3 if name == "body" else 1)
            lang_d = max(lang_d, d)
            lang_i = min(lang_i, iou)
            vals.append(f"{name}=d{d},i{iou:.3f}")
            if d > dmax or iou < imin:
                bad.append(f"{name}(d={d},iou={iou:.3f})")
        ca, cb = coin_bbox(shot), coin_bbox(oracle)
        if ca is None or cb is None:
            cd = 999
        else:
            cd = max(abs(ca[i] - cb[i]) for i in range(4))
        lang_d = max(lang_d, cd)
        vals.append(f"coin=d{cd}")
        if cd > 2:
            bad.append(f"coin(d={cd})")
        worst_d = max(worst_d, lang_d)
        worst_iou = min(worst_iou, lang_i)
        if bad:
            fails += len(bad)
            notes.append(f"{lang}:{'+'.join(bad)}")
        else:
            ok_langs += 1
        print(f"[lang-dialog] {lang} {' '.join(vals)} -> {'PASS' if not bad else 'FAIL'}")
    verdict = "PASS" if fails == 0 and ok_langs == len(LANGS) else "FAIL"
    detail = (f"langs={ok_langs}/{len(LANGS)} max_d={worst_d} "
              f"min_iou={worst_iou:.3f}")
    if notes:
        detail += " " + " ".join(notes)
    print(f"[lang-dialog] RESULT {verdict} fails={fails} ({detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
