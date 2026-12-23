#!/usr/bin/env python3
"""Independent asset-decoder/parser parity gate.

Runs `build/app/texture_probe/Release/texture_probe.exe`, which decodes real
shipped assets through the native `core/data` decoders/parsers and saves the
results. This script compares against independent references:

  * WebP (arena + dojo): exact RGBA pixel equality vs Pillow/libwebp;
  * PNG (fight/ui indexed palette): exact RGBA vs Pillow;
  * DDS BC3 (3 item icons): exact RGBA vs Pillow's DDS decoder;
  * KTX/ASTC (5 samples covering 5x4, 8x6, 8x8, 12x12 blocks): native RGBA vs
    texture2ddecoder.decode_astc (BGRA swapped, vertical flip normalized);
    ASTC implementations may round interpolants +/-1 LSB, so the metric counts
    pixels with any channel differing by >1 (must be 0);
  * BMFont parser: FNV-1a hash of every parsed field for all 22 shipped .fnt
    files vs an independent Python BMFont binary parser;
  * atlas JSON parser: FNV-1a hash of meta + every frame field for all 145
    shipped atlas JSONs vs an independent Python JSON parser.

Output (one machine-readable line):
  [asset-parity] RESULT PASS|FAIL fails=N (detail...)

Caught: DDS BC2/BC3 alpha overwrite (2026-12-23, fixed in core/data/dds.cpp).

Usage: python harness/asset_parity.py
"""
from __future__ import annotations

import json
import struct
import subprocess
import sys
from pathlib import Path

from PIL import Image
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "build" / "app" / "texture_probe" / "Release" / "texture_probe.exe"
RES = ROOT / "reference" / "www" / "res"
TEX = ROOT / "reference" / "extracted" / "textures"


class Fnv64:
    MASK = (1 << 64) - 1

    def __init__(self) -> None:
        self.h = 1469598103934665603

    def byte(self, b: int) -> None:
        self.h ^= b & 0xFF
        self.h = (self.h * 1099511628211) & self.MASK

    def u64(self, v: int) -> None:
        v &= self.MASK
        for i in range(8):
            self.byte((v >> (8 * i)) & 0xFF)

    def string(self, s: str) -> None:
        raw = s.encode("utf-8", errors="replace")
        self.u64(len(raw))
        for b in raw:
            self.byte(b)

    def hex(self) -> str:
        return f"{self.h:016x}"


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


# ---- independent BMFont parser (mirrors the binary v3 layout) -------------

def parse_bmfont(path: Path):
    d = path.read_bytes()
    if d[:4] != b"BMF\x03":
        raise ValueError("not BMF3")
    off = 4

    def block_header(o):
        size = struct.unpack_from("<I", d, o + 1)[0]
        payload = o + 5
        return payload, size, payload + size

    payload, size, off = block_header(off)
    font_size = struct.unpack_from("<h", d, payload)[0]
    font_size = abs(font_size)

    payload, size, off = block_header(off)
    line_raw, base, sw, sh = struct.unpack_from("<HHHH", d, payload)
    line_height = max(line_raw, font_size)

    payload, size, off = block_header(off)
    p = payload
    end = payload + size
    nul = d.index(b"\x00", p, end)
    page = d[p:nul].decode("utf-8", errors="replace")

    payload, size, off = block_header(off)
    count = size // 20
    chars = []
    for i in range(count):
        cid, x, y, w, h, xo, yo, xa, _pg, _ch = struct.unpack_from(
            "<IHHHHhhhBB", d, payload + i * 20)
        chars.append((cid, x, y, w, h, xo, yo, xa))

    if off < len(d):
        payload, size, off = block_header(off)
        if off > len(d):
            raise ValueError("truncated kerning")

    return line_height, base, sw, sh, font_size, page, chars


def font_fnv(fields) -> str:
    line_height, base, sw, sh, size, page, chars = fields
    f = Fnv64()
    for v in (line_height, base, sw, sh, size):
        f.u64(v)
    f.string(page)
    f.u64(len(chars))
    for cid, x, y, w, h, xo, yo, xa in chars:
        f.u64(cid)
        for v in (x, y, w, h, xo, yo, xa):
            f.u64(v)
    return f.hex()


# ---- independent atlas JSON parser ----------------------------------------

def atlas_fnv(path: Path) -> str:
    doc = json.loads(path.read_text(encoding="utf-8", errors="replace"))
    meta = doc.get("meta", {}) if isinstance(doc, dict) else {}
    sz = meta.get("size", {}) if isinstance(meta, dict) else {}
    w = int(sz.get("w", 0) or 0)
    h = int(sz.get("h", 0) or 0)
    frames = doc.get("frames", []) if isinstance(doc, dict) else []
    f = Fnv64()
    f.u64(w)
    f.u64(h)
    f.u64(len(frames))
    for fr in frames:
        name = str(fr.get("filename", "") or "")
        rotated = bool(fr.get("rotated", False))
        trimmed = bool(fr.get("trimmed", False))
        rect = fr.get("frame", {}) or {}
        ss = fr.get("sourceSize", {}) or {}
        sss = fr.get("spriteSourceSize", {}) or {}
        f.string(name)
        for v in (rect.get("x", 0), rect.get("y", 0), rect.get("w", 0), rect.get("h", 0)):
            f.u64(int(v or 0))
        f.byte(1 if rotated else 0)
        f.byte(1 if trimmed else 0)
        for v in (ss.get("w", 0), ss.get("h", 0), sss.get("x", 0), sss.get("y", 0)):
            f.u64(int(v or 0))
    return f.hex()


# ---- independent KTX/ASTC decode (texture2ddecoder) -----------------------

KTX_ASTC_BLOCKS = {
    0x93B0: (4, 4), 0x93B1: (5, 4), 0x93B2: (5, 5), 0x93B3: (6, 5),
    0x93B4: (6, 6), 0x93B5: (8, 5), 0x93B6: (8, 6), 0x93B7: (8, 8),
    0x93B8: (10, 5), 0x93B9: (10, 6), 0x93BA: (10, 10), 0x93BB: (12, 10),
    0x93BC: (12, 12), 0x93BD: (12, 12),
}


def decode_ktx_astc_ref(path: Path):
    import texture2ddecoder as t2d
    b = path.read_bytes()
    if b[:12] != b"\xabKTX 11\xbb\r\n\x1a\n":
        raise ValueError("not KTX1")
    endian = struct.unpack_from("<I", b, 12)[0]
    gl_internal = struct.unpack_from("<I", b, 28)[0]
    w, h, depth = struct.unpack_from("<III", b, 36)
    arr, faces, mips = struct.unpack_from("<III", b, 48)
    kv = struct.unpack_from("<I", b, 60)[0]
    if endian != 0x04030201 or arr != 0 or faces != 1 or mips < 1:
        raise ValueError("unsupported KTX header")
    if gl_internal not in KTX_ASTC_BLOCKS:
        raise ValueError(f"not ASTC: {gl_internal:#x}")
    bw, bh = KTX_ASTC_BLOCKS[gl_internal]
    off = 64 + kv
    img_size = struct.unpack_from("<I", b, off)[0]
    off += 4
    if off + img_size > len(b):
        raise ValueError("truncated KTX payload")
    raw = t2d.decode_astc(b[off:off + img_size], w, h, bw, bh)
    arr = np.frombuffer(raw, dtype=np.uint8).reshape(h, w, 4)
    # texture2ddecoder returns BGRA; KTX stores OpenGL bottom-first rows while
    # the native decoder normalizes to top-first RGBA.
    arr = arr[:, :, [2, 1, 0, 3]][::-1]
    return np.ascontiguousarray(arr), (bw, bh)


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
    lines = out.splitlines()
    if p.returncode != 0:
        fails.append(f"texture_probe rc={p.returncode}")
    if "SANITY FAIL" in out:
        fails.append("texture_probe SANITY FAIL")
    sanity = sum(1 for ln in lines if "sanity:" in ln)
    if sanity < 6:
        fails.append(f"texture_probe sanity checks={sanity} (<6)")

    # -- exact pixel decoders: WebP / PNG / DDS -----------------------------
    compare(RES / "locations" / "arena" / "arena.7995a5ab.webp",
            TEX / "arena_atlas.png", "arena_webp", fails, details)
    compare(RES / "locations" / "dojo" / "dojo.b920e18e.webp",
            TEX / "dojo_atlas.png", "dojo_webp", fails, details)
    compare(RES / "fight" / "ui.62bee150.png",
            TEX / "decoded_fight_ui.png", "fight_png", fails, details)
    dds_files = [
        "items/images-1x/img_bag_coins_platinum.0d1beef1.dds",
        "items/images-1x/img_bag_jewels_zone7.6d045ab3.dds",
        "items/images-1x/img_bag_coins_zone7.0d0f0f29.dds",
    ]
    for i, rel in enumerate(dds_files, 1):
        compare(RES / rel, TEX / f"decoded_dds_item_{i}.png",
                f"dds{i}", fails, details)

    # -- KTX/ASTC independent decode (texture2ddecoder) ---------------------
    ktx_samples = [
        ("decoded_ktx_item.png", "items/images-1x/img_bag_coins_platinum.72202ba6.ktx"),
        ("decoded_ktx_pause.png", "fight/pause.7903aa46.ktx"),
        ("decoded_ktx_shop.png", "ui/shop.636e0a49.ktx"),
        ("decoded_ktx_arena2.png", "locations/arena/arena-2.96073001.ktx"),
        ("decoded_ktx_callouts.png", "fight/callouts.138625b2.ktx"),
    ]
    try:
        import texture2ddecoder  # noqa: F401
        have_t2d = True
    except Exception:
        have_t2d = False
    if not have_t2d:
        fails.append("python texture2ddecoder is not installed (ASTC reference)")
    else:
        ktx_ok = 0
        for png_name, rel in ktx_samples:
            try:
                ref, (bw, bh) = decode_ktx_astc_ref(RES / rel)
            except Exception as exc:
                fails.append(f"ktx {rel}: reference decode failed: {exc}")
                continue
            npath = TEX / png_name
            if not npath.is_file():
                fails.append(f"ktx {rel}: missing native {png_name}")
                continue
            nat = np.asarray(Image.open(npath).convert("RGBA"), dtype=np.int16)
            if nat.shape != ref.shape:
                fails.append(f"ktx {rel}: shape {nat.shape} != {ref.shape}")
                continue
            d = np.abs(nat - ref.astype(np.int16))
            mx = int(d.max())
            over1 = int((d.max(axis=2) > 1).sum())
            if over1 != 0:
                fails.append(f"ktx {rel}: {over1} px differ by >1 (max={mx}, "
                             f"blocks {bw}x{bh})")
            else:
                ktx_ok += 1
        details.append(f"ktx_astc={ktx_ok}/{len(ktx_samples)} (max|d|<=1)")

    # -- BMFont all-fields hashes -------------------------------------------
    probe_fonts = {}
    for ln in lines:
        if ln.startswith("[font-hash] "):
            _, rel, hx = ln.split(" ", 2)
            probe_fonts[rel] = hx
    py_fonts = {}
    for pth in sorted(RES.rglob("*.fnt")):
        rel = pth.relative_to(RES).as_posix()
        try:
            py_fonts[rel] = font_fnv(parse_bmfont(pth))
        except Exception as exc:
            fails.append(f"font {rel}: python parse failed: {exc}")
    if probe_fonts != py_fonts:
        only_cpp = sorted(set(probe_fonts) - set(py_fonts))
        only_py = sorted(set(py_fonts) - set(probe_fonts))
        mism = sorted(k for k in set(probe_fonts) & set(py_fonts)
                      if probe_fonts[k] != py_fonts[k])
        fails.append(f"font hashes differ: missing_cpp={only_cpp[:3]} "
                     f"missing_py={only_py[:3]} mismatch={mism[:5]}")
    else:
        details.append(f"fonts={len(py_fonts)}/{len(py_fonts)} exact")

    # -- atlas JSON all-fields hashes ---------------------------------------
    probe_atlas = {}
    for ln in lines:
        if ln.startswith("[atlas-hash] "):
            _, rel, hx = ln.split(" ", 2)
            probe_atlas[rel] = hx
    py_atlas = {}
    for pth in sorted(RES.rglob("*.json")):
        rel = pth.relative_to(RES).as_posix()
        try:
            py_atlas[rel] = atlas_fnv(pth)
        except Exception as exc:
            fails.append(f"atlas {rel}: python parse failed: {exc}")
    if probe_atlas != py_atlas:
        only_cpp = sorted(set(probe_atlas) - set(py_atlas))
        only_py = sorted(set(py_atlas) - set(probe_atlas))
        mism = sorted(k for k in set(probe_atlas) & set(py_atlas)
                      if probe_atlas[k] != py_atlas[k])
        fails.append(f"atlas hashes differ: missing_cpp={only_cpp[:3]} "
                     f"missing_py={only_py[:3]} mismatch={mism[:5]}")
    else:
        details.append(f"atlas={len(py_atlas)}/{len(py_atlas)} exact")

    return fail_line(fails, ", ".join(details))


if __name__ == "__main__":
    raise SystemExit(main())
