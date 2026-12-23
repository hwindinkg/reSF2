#!/usr/bin/env python3
"""Independent asset-decoder/parser parity gate.

Runs `build/app/texture_probe/Release/texture_probe.exe`, which decodes real
shipped assets through the native `core/data` decoders/parsers and saves the
results. This script compares against independent references:

  * WebP (arena + dojo): exact RGBA pixel equality vs Pillow/libwebp;
  * PNG (fight/ui indexed palette): exact RGBA vs Pillow;
  * DDS BC3 (3 item icons): exact RGBA vs Pillow's DDS decoder;
  * synthetic DDS DXT1/DXT3/DXT5 (all BC1/BC2/BC3 modes incl. c0<=c1):
    decoded through `--decode-file` vs Pillow, exact;
  * KTX/ASTC (5 samples covering 5x4, 8x6, 8x8, 12x12 blocks): native RGBA vs
    texture2ddecoder.decode_astc (BGRA swapped, vertical flip normalized);
    ASTC implementations may round interpolants +/-1 LSB, so the metric counts
    pixels with any channel differing by >1 (must be 0);
  * synthetic KTX ETC1 / ETC2 RGB / ETC2 RGBA (EAC) / ETC2 punchthrough
    alpha1 blocks vs texture2ddecoder, exact on visible RGB+alpha (punchthrough
    transparent pixels have undefined RGB per spec and are ignored);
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

    kern = []
    if off < len(d):
        payload, size, off = block_header(off)
        if off > len(d):
            raise ValueError("truncated kerning")
        for k in range(size // 10):
            first, second, amount = struct.unpack_from("<IIh", d, payload + k * 10)
            kern.append((first, second, amount))

    return line_height, base, sw, sh, font_size, page, chars, kern


def font_fnv(fields) -> str:
    line_height, base, sw, sh, size, page, chars, kern = fields
    f = Fnv64()
    for v in (line_height, base, sw, sh, size):
        f.u64(v)
    f.string(page)
    f.u64(len(chars))
    for cid, x, y, w, h, xo, yo, xa in chars:
        f.u64(cid)
        for v in (x, y, w, h, xo, yo, xa):
            f.u64(v)
    f.u64(len(kern))
    for first, second, amount in kern:
        f.u64(first)
        f.u64(second)
        f.u64(amount)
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



# ---- synthetic decoder branch tests (DDS BC1/2/3, KTX ETC1/ETC2) ---------------

def dds_header(fourcc: bytes, w: int = 8, h: int = 8) -> bytes:
    hdr = bytearray(128)
    hdr[0:4] = b"DDS "
    struct.pack_into("<I", hdr, 4, 124)
    struct.pack_into("<I", hdr, 8, 0x00081007)
    struct.pack_into("<II", hdr, 12, h, w)
    struct.pack_into("<II", hdr, 20, 0, 0)
    struct.pack_into("<I", hdr, 28, 1)
    struct.pack_into("<I", hdr, 76, 32)
    struct.pack_into("<I", hdr, 80, 4)
    hdr[84:88] = fourcc
    struct.pack_into("<I", hdr, 108, 0x1000)
    return bytes(hdr)


def ktx_file(gl_internal: int, w: int, h: int, payload: bytes,
             base: int = 0x1907) -> bytes:
    hdr = bytearray(64)
    hdr[:12] = b"\xabKTX 11\xbb\r\n\x1a\n"
    struct.pack_into("<I", hdr, 12, 0x04030201)
    struct.pack_into("<I", hdr, 16, 0)
    struct.pack_into("<I", hdr, 20, 1)
    struct.pack_into("<I", hdr, 24, 0)
    struct.pack_into("<I", hdr, 28, gl_internal)
    struct.pack_into("<I", hdr, 32, base)
    struct.pack_into("<III", hdr, 36, w, h, 1)
    struct.pack_into("<III", hdr, 48, 0, 1, 1)
    struct.pack_into("<I", hdr, 60, 0)
    return bytes(hdr) + struct.pack("<I", len(payload)) + payload


def run_decode(in_path: Path, out_path: Path, fails: list[str], label: str):
    if out_path.exists():
        out_path.unlink()
    r = subprocess.run([str(TOOL), "--decode-file", str(in_path), str(out_path)],
                       cwd=str(ROOT), capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=60)
    if r.returncode != 0 or not out_path.is_file():
        fails.append(f"{label}: texture_probe --decode-file failed rc={r.returncode}")
        return None
    return np.asarray(Image.open(out_path).convert("RGBA"))


def synth_dds_tests(fails: list[str], details: list[str]) -> None:
    def bc1(c0, c1, idx):
        return struct.pack("<HHI", c0, c1, idx)

    bc1s = [
        bc1(0xF800, 0x07E0, 0xE4E4E4E4),   # 4-color
        bc1(0x001F, 0xF800, 0x1B1B1B1B),
        bc1(0x0000, 0xFFFF, 0xE4E4E4E4),   # c0 <= c1
        bc1(0x1234, 0xABCD, 0x00000000),
    ]
    bc2s = [
        bytes([0x0F, 0xF0, 0x5A, 0xA5, 0x12, 0x34, 0x77, 0x88]) + bc1s[0],
        bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88]) + bc1s[1],
        bytes([0xFF] * 8) + bc1s[2],
        bytes([0x00] * 8) + bc1s[3],
    ]
    def bc3(a0, a1, idxs, color):
        return bytes([a0, a1]) + idxs[:6].ljust(6, b"\x00") + color
    bc3s = [
        bc3(0xF0, 0x10, bytes([0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC]), bc1s[0]),
        bc3(0x10, 0xF0, bytes([0x0F, 0x1E, 0x2D, 0x3C, 0x4B, 0x5A]), bc1s[1]),
        bc3(0xFF, 0x00, bytes([0xFF] * 6), bc1s[2]),
        bc3(0x00, 0x80, bytes([0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55]), bc1s[3]),
    ]
    tmp = ROOT / ".harness" / "tmp" / "asset_synth"
    tmp.mkdir(parents=True, exist_ok=True)
    ok = 0
    for fcc, blocks in ((b"DXT1", bc1s), (b"DXT3", bc2s), (b"DXT5", bc3s)):
        name = "synth_" + fcc.decode()
        src = tmp / (name + ".dds")
        src.write_bytes(dds_header(fcc) + b"".join(blocks))
        out = tmp / (name + ".png")
        nat = run_decode(src, out, fails, name)
        if nat is None:
            continue
        try:
            ref = np.asarray(Image.open(src).convert("RGBA"))
        except Exception as exc:
            fails.append(f"{name}: Pillow decode failed: {exc}")
            continue
        d = np.abs(nat.astype(np.int16) - ref.astype(np.int16))
        if int(d.max()) != 0:
            fails.append(f"{name}: native vs Pillow maxdiff={int(d.max())}")
        else:
            ok += 1
    details.append(f"synth_dds={ok}/3 exact")


def synth_ktx_tests(fails: list[str], details: list[str]) -> None:
    try:
        import texture2ddecoder as t2d
    except Exception:
        fails.append("python texture2ddecoder missing (synthetic ETC reference)")
        return
    tmp = ROOT / ".harness" / "tmp" / "asset_synth"
    tmp.mkdir(parents=True, exist_ok=True)
    etc1_blocks = [
        bytes(8),
        bytes([0x40, 0x80, 0x20, 0x0C, 0x12, 0x34, 0x56, 0x78]),
        bytes([0x60, 0x80, 0xA0, 0x02, 0x12, 0x34, 0x56, 0x78]),
        bytes([0x20, 0x60, 0xA0, 0x00, 0xAA, 0xCC, 0xF0, 0x0F]),
    ]
    etc2_blocks = [
        bytes([0x60, 0x80, 0xA0, 0x02, 0x12, 0x34, 0x56, 0x78]),  # diff
        bytes([0x04, 0x80, 0xA0, 0x02, 0x12, 0x34, 0x56, 0x78]),  # T mode
        bytes([0x00, 0x04, 0xA0, 0x02, 0x12, 0x34, 0x56, 0x78]),  # H mode
        bytes([0x00, 0x00, 0x04, 0x02, 0x12, 0x34, 0x56, 0x78]),  # planar
    ]
    eac_blocks = [
        bytes([0x80, 0x0F, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC]) + etc2_blocks[0],
        bytes([0x20, 0x31, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]) + etc2_blocks[1],
        bytes([0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]) + etc2_blocks[2],
        bytes([0xF8, 0x0A, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x55]) + etc2_blocks[3],
    ]
    a1_blocks = [
        bytes([0x60, 0x80, 0xA0, 0x00, 0x12, 0x34, 0x56, 0x78]),
        bytes([0x60, 0x80, 0xA0, 0x02, 0x12, 0x34, 0x56, 0x78]),
        bytes([0x40, 0x80, 0x20, 0x0C, 0xE4, 0xE4, 0xE4, 0xE4]),
        bytes([0x60, 0x80, 0xA0, 0x00, 0xAA, 0xCC, 0xF0, 0x0F]),
    ]
    cases = [
        ("synth_etc1", 0x8D64, 0x1907, b"".join(etc1_blocks), t2d.decode_etc1, False),
        ("synth_etc2", 0x9274, 0x1907, b"".join(etc2_blocks), t2d.decode_etc2, False),
        ("synth_etc2a8", 0x9278, 0x1908, b"".join(eac_blocks), t2d.decode_etc2a8, False),
        ("synth_etc2a1", 0x9272, 0x1907, b"".join(a1_blocks), t2d.decode_etc2a1, True),
    ]
    ok = 0
    for name, gl, base, payload, ref_fn, punch in cases:
        src = tmp / (name + ".ktx")
        src.write_bytes(ktx_file(gl, 8, 8, payload, base))
        out = tmp / (name + ".png")
        nat = run_decode(src, out, fails, name)
        if nat is None:
            continue
        ref = np.frombuffer(ref_fn(payload, 8, 8), dtype=np.uint8).reshape(8, 8, 4)
        # KTX rows are bottom-first; texture2ddecoder returns BGRA and raw row
        # order, so swap channels + flip rows to compare with native RGBA.
        ref = ref[::-1][:, :, [2, 1, 0, 3]]
        if punch:
            # ETC2 punchthrough: transparent pixels have unspecified RGB per
            # spec; compare alpha everywhere and RGB only where alpha > 0.
            da = np.abs(nat[:, :, 3].astype(np.int16) - ref[:, :, 3].astype(np.int16))
            vis = (nat[:, :, 3] > 0) | (ref[:, :, 3] > 0)
            dc = np.abs(nat.astype(np.int16) - ref.astype(np.int16))[:, :, :3]
            bad_a = int((da > 0).sum())
            bad_c = int(((dc.max(axis=2) > 0) & vis).sum())
            if bad_a or bad_c:
                fails.append(f"{name}: alpha_diff={bad_a} visible_rgb_diff={bad_c}")
            else:
                ok += 1
        else:
            d = np.abs(nat.astype(np.int16) - ref.astype(np.int16))
            if int(d.max()) != 0:
                fails.append(f"{name}: native vs texture2ddecoder maxdiff={int(d.max())}")
            else:
                ok += 1
    details.append(f"synth_etc={ok}/4 exact")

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

    synth_dds_tests(fails, details)
    synth_ktx_tests(fails, details)

    return fail_line(fails, ", ".join(details))


if __name__ == "__main__":
    raise SystemExit(main())
