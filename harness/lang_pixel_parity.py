#!/usr/bin/env python3
"""Localized settings-dialog ink/layout parity gate across all 10 languages.

For each shipped language (`iv` order: en de it fr pt ru es tr ja ko) this
script copies `reference/saves/save.xml`, sets `<CurrentUser Language="xx">`,
runs the native `--settings-lang-probe` with `SF2_SETTINGS_SHOT=<png>` and
compares the settled initial-open settings dialog against the OracleShell
capture of the same language (`reference/traces/ui/oracle_lang_<lang>_a.png`;
Russian uses the existing `oracle_settings_a.png`, byte-identical to
`oracle_lang_ru_a.png`).

The dialog's flat text colors are fixed in the original: title `Z.W6` =
(103,62,36), rows/buttons `Z.sc` = (47,37,27). For each of the six text
elements (title, Sound, Music, Credits, Language, Back) inside a tight box
that excludes icons/rails/plates the gate measures:
  * ink-mask bounding-box delta (max abs edge difference, px);
  * ink-mask IoU after 2 px dilation (tolerates only glyph AA/filter edges).
Pass: bbox delta <= 3 px AND IoU >= 0.80 on every element. Measured
2026-12-23: worst bbox delta 2 px, min IoU 0.861 (ko lang row).

This caught the real settings-dialog text bug fixed 2026-12-23: native drew
every text at 1.5-2x the original size/layout (title/rows/back all oversized
and misaligned). The old `ui-settings-text` gate used a BRIGHT-pixel mask
dominated by the parchment panel, so it read 0.985/0.956 even while the text
was completely wrong.

The temp saves live under `.harness/tmp/lang_pixel_parity/`; the real save is
never touched because the copy path is passed as the positional save arg.

Output (one machine-readable line):
  [lang-pixel] RESULT PASS|FAIL fails=N (langs=10/10 max_bbox=N min_iou=0.xxx)

Usage: python harness/lang_pixel_parity.py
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
OUTDIR = ROOT / ".harness" / "tmp" / "lang_pixel_parity"

LANGS = ["en", "de", "it", "fr", "pt", "ru", "es", "tr", "ja", "ko"]
TITLE_RGB = (103, 62, 36)
ROW_RGB = (47, 37, 27)
ELEMENTS = [
    ("title", (350, 112, 900, 180), TITLE_RGB),
    ("sound", (465, 205, 640, 260), ROW_RGB),
    ("music", (752, 205, 940, 260), ROW_RGB),
    ("credits", (611, 300, 850, 365), ROW_RGB),
    ("lang", (611, 400, 850, 466), ROW_RGB),
    ("back", (520, 588, 760, 626), ROW_RGB),
]


def _mask(img: np.ndarray, rect: tuple[int, int, int, int], rgb: tuple[int, int, int],
          tol: int = 25) -> np.ndarray:
    x0, y0, x1, y1 = rect
    region = img[y0:y1, x0:x1]
    return np.abs(region - np.array(rgb, dtype=np.int16)).max(axis=2) <= tol


def _dilate(mask: np.ndarray, radius: int) -> np.ndarray:
    im = Image.fromarray((mask * 255).astype(np.uint8))
    return np.asarray(im.filter(ImageFilter.MaxFilter(2 * radius + 1))) > 0


def ink_compare(path_a: Path, path_b: Path,
                rect: tuple[int, int, int, int],
                rgb: tuple[int, int, int]) -> tuple[int, float]:
    a = np.asarray(Image.open(path_a).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(path_b).convert("RGB")).astype(np.int16)
    ma = _mask(a, rect, rgb)
    mb = _mask(b, rect, rgb)
    ya, xa = np.where(ma)
    yb, xb = np.where(mb)
    if len(xa) == 0 or len(xb) == 0:
        return 999, 0.0
    x0, y0 = rect[0], rect[1]
    bba = (int(xa.min()) + x0, int(ya.min()) + y0,
           int(xa.max()) + x0, int(ya.max()) + y0)
    bbb = (int(xb.min()) + x0, int(yb.min()) + y0,
           int(xb.max()) + x0, int(yb.max()) + y0)
    delta = max(abs(bba[i] - bbb[i]) for i in range(4))
    da = _dilate(ma, 2)
    db = _dilate(mb, 2)
    u = int((da | db).sum())
    iou = float((da & db).sum()) / float(u) if u else 1.0
    return delta, iou


def main() -> int:
    fails = 0
    notes: list[str] = []
    if not GAME.is_file() or not SAVE.is_file():
        print("[lang-pixel] RESULT FAIL fails=1 (missing game.exe or save.xml)")
        return 1
    OUTDIR.mkdir(parents=True, exist_ok=True)
    base = SAVE.read_text(encoding="utf-8")
    m = re.search(r"<CurrentUser\b[^>]*>", base)
    if not m:
        print("[lang-pixel] RESULT FAIL fails=1 (no <CurrentUser> in save.xml)")
        return 1
    tag = m.group(0)
    ok_langs = 0
    worst_bbox = 0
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
        env["SF2_SETTINGS_SHOT"] = str(shot)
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
        bm = re.search(r"\[settingsshot\] lang='([^']+)'", out)
        booted = bm.group(1) if bm else ""
        oracle_name = ("oracle_settings_a.png" if lang == "ru"
                       else f"oracle_lang_{lang}_a.png")
        oracle = TRACES / oracle_name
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
                why.append(f"missing-{oracle_name}")
            notes.append(f"{lang}:{'/'.join(why) or 'bad-shot'}")
            print(f"[lang-pixel] {lang} SKIP/FAIL ({'/'.join(why)})")
            continue
        lang_bad: list[str] = []
        lang_bbox = 0
        lang_iou = 1.0
        for name, rect, rgb in ELEMENTS:
            delta, iou = ink_compare(shot, oracle, rect, rgb)
            lang_bbox = max(lang_bbox, delta)
            lang_iou = min(lang_iou, iou)
            if delta > 3 or iou < 0.80:
                lang_bad.append(f"{name}(d={delta},iou={iou:.3f})")
        worst_bbox = max(worst_bbox, lang_bbox)
        worst_iou = min(worst_iou, lang_iou)
        ok = not lang_bad
        if ok:
            ok_langs += 1
        else:
            fails += len(lang_bad)
            notes.append(f"{lang}:{'+'.join(lang_bad)}")
        print(f"[lang-pixel] {lang} bbox_delta={lang_bbox} min_iou={lang_iou:.4f} "
              f"-> {'PASS' if ok else 'FAIL'}")
    verdict = "PASS" if fails == 0 and ok_langs == len(LANGS) else "FAIL"
    detail = (f"langs={ok_langs}/{len(LANGS)} max_bbox={worst_bbox} "
              f"min_iou={worst_iou:.3f}")
    if notes:
        detail += " " + " ".join(notes)
    print(f"[lang-pixel] RESULT {verdict} fails={fails} ({detail})")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
