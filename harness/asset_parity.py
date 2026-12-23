#!/usr/bin/env python3
"""Independent asset-decoder parity gate (WebP / PNG / DDS).

Runs `build/app/texture_probe/Release/texture_probe.exe`, which decodes real
shipped assets through the native `core/data` decoders and saves the results
as PNGs. This script compares those native RGBA buffers pixel-for-pixel with
Pillow's independent decoders (libwebp for WebP, zlib/PNG and its DDS BC3
decoder for the 922 shipped BC3 item icons). Exact equality (max diff 0) is
required for every sample.

Caught a real bug on 2026-12-23: `decode_bc3_block`/`decode_bc2_block` wrote
their alpha bytes and then called `decode_bc1_block`, which unconditionally
overwrote every alpha byte with 255; all item icons decoded opaque black
instead of transparent.

Output (one machine-readable line):
  [asset-parity] RESULT PASS|FAIL fails=N (detail...)

Usage: python harness/asset_parity.py
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

from PIL import Image
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "build" / "app" / "texture_probe" / "Release" / "texture_probe.exe"


def fail_line(fails: list[str], detail: str) -> int:
    status = "PASS" if not fails else "FAIL"
    for f in fails:
        print("[asset-parity] FAIL", f)
    print(f"[asset-parity] RESULT {status} fails={len(fails)} ({detail})")
    return 0 if not fails else 1


def compare(orig: Path, decoded: Path, name: str, fails: list[str],
            details: list[str]) -> None:
    if not orig.is_file():
        fails.append(f"{name}: missing {orig.relative_to(ROOT)}")
        return
    if not decoded.is_file():
        fails.append(f"{name}: missing decoded {decoded.relative_to(ROOT)}")
        return
    a = np.asarray(Image.open(orig).convert("RGBA"), dtype=np.int16)
    b = np.asarray(Image.open(decoded).convert("RGBA"), dtype=np.int16)
    if a.shape != b.shape:
        fails.append(f"{name}: shape {a.shape} != {b.shape}")
        return
    d = np.abs(a - b)
    mx = int(d.max())
    diff_px = int((d.max(axis=2) > 0).sum())
    if mx != 0:
        fails.append(f"{name}: maxdiff={mx} diffpx={diff_px}")
    else:
        details.append(f"{name}=exact({a.shape[1]}x{a.shape[0]})")


def main() -> int:
    fails: list[str] = []
    details: list[str] = []
    if not TOOL.is_file():
        return fail_line(["missing texture_probe.exe"], "build first")
    try:
        p = subprocess.run([str(TOOL)], cwd=str(ROOT), capture_output=True,
                           text=True, encoding="utf-8", errors="replace",
                           timeout=150)
    except subprocess.TimeoutExpired:
        return fail_line(["texture_probe timeout"], "timeout")
    out = p.stdout + p.stderr
    if p.returncode != 0:
        fails.append(f"texture_probe rc={p.returncode}")
    if "SANITY FAIL" in out:
        fails.append("texture_probe SANITY FAIL")
    sanity = sum(1 for ln in out.splitlines() if "sanity:" in ln)
    if sanity < 6:
        fails.append(f"texture_probe sanity checks={sanity} (<6)")

    tex = ROOT / "reference" / "extracted" / "textures"
    res = ROOT / "reference" / "www" / "res"
    compare(res / "locations" / "arena" / "arena.7995a5ab.webp",
            tex / "arena_atlas.png", "arena_webp", fails, details)
    compare(res / "locations" / "dojo" / "dojo.b920e18e.webp",
            tex / "dojo_atlas.png", "dojo_webp", fails, details)
    compare(res / "fight" / "ui.62bee150.png",
            tex / "decoded_fight_ui.png", "fight_png", fails, details)
    dds_files = [
        "items/images-1x/img_bag_coins_platinum.0d1beef1.dds",
        "items/images-1x/img_bag_jewels_zone7.6d045ab3.dds",
        "items/images-1x/img_bag_coins_zone7.0d0f0f29.dds",
    ]
    for i, rel in enumerate(dds_files, 1):
        compare(res / rel, tex / f"decoded_dds_item_{i}.png",
                f"dds{i}", fails, details)

    return fail_line(fails, ", ".join(details))


if __name__ == "__main__":
    raise SystemExit(main())
