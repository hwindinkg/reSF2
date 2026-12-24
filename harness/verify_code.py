#!/usr/bin/env python3
"""Supplemental verification probes for the reSF2 native port.

Scope of this script (it does NOT replace `harness/gates.py --full`):
  * compiles every harness Python script;
  * checks auxiliary C++ tool/demo binaries exist and are not older than
    their own translation unit, then runs their self-checks and data probes;
  * compares `ai_golden` against the Node golden for every vector set it
    publishes (prng, gb, dqb, jl, qja, gfa_aea, ju);
  * cross-checks the shipped counts quoted in README/status
    (moves/items/battles/tactics/clips/locations/language tables/gates);
  * runs native probes for localization tables (entry counts + last-wins
    duplicate keys), absent CDN/raid quest files, and restore integrity;
  * exercises harness helper parsers on synthetic fixtures (smoke checks,
    not oracle-parity gates).

The behavioural oracle gates (278 baseline metrics) are run by
`python harness/gates.py --full --jobs 2`; this script only checks gate
baselines are all zero, it does not execute the gates.

Usage: python harness/verify_code.py
Exit: 0 only when every check passed.
"""
from __future__ import annotations

import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / "build" / "app" / "game" / "Release" / "game.exe"
SAVE = ROOT / "reference" / "saves" / "save.xml"
TMP = ROOT / ".harness" / "tmp" / "verify_code"

FAILS: list[str] = []
PASSES: list[str] = []


def check(name: str, ok: bool, detail: str = "") -> None:
    if ok:
        PASSES.append(name)
        print(f"[verify] PASS {name}" + (f" ({detail})" if detail else ""))
    else:
        FAILS.append(name + (f": {detail}" if detail else ""))
        print(f"[verify] FAIL {name}" + (f" ({detail})" if detail else ""))


def run(cmd, *, timeout=180, env=None):
    e = dict(os.environ)
    for k in ("SF2_NO_AUDIO", "SF2_NO_RENDER", "SF2_TRYON_ITEM", "SF2_DOJO_MOVE"):
        e.pop(k, None)
    if env:
        e.update(env)
    t0 = time.time()
    try:
        p = subprocess.run([str(x) for x in cmd], cwd=str(ROOT), env=e,
                           capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=timeout)
        return p.returncode, p.stdout + p.stderr, time.time() - t0
    except subprocess.TimeoutExpired as exc:
        out = (exc.stdout or "") + (exc.stderr or "")
        if isinstance(out, bytes):
            out = out.decode("utf-8", "replace")
        return -999, out + "\nTIMEOUT", time.time() - t0


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


TOOLS = ("asset_explorer", "anim_model_probe", "move_probe", "texture_probe",
         "scene_probe", "fighter_probe", "ai_golden", "move_demo",
         "fight_demo", "ai_demo", "fight_controller_demo")


def check_tools() -> None:
    # 1. harness Python syntax + py_compile
    py_files = sorted((ROOT / "harness").glob("*.py"))
    bad = []
    import py_compile
    for f in py_files:
        try:
            py_compile.compile(str(f), doraise=True)
        except Exception as exc:
            bad.append(f"{f.name}: {exc}")
    check("harness python scripts compile", not bad,
          f"{len(py_files)} files, {len(bad)} failed")

    # 2. auxiliary C++ tools: binary exists and is not older than its main.cpp
    exe = lambda n: ROOT / "build" / "app" / n / "Release" / f"{n}.exe"
    fresh_bad = []
    for n in TOOLS:
        p = exe(n)
        src = ROOT / "app" / n / "main.cpp"
        if not p.is_file():
            fresh_bad.append(f"{n}: missing exe")
        elif src.is_file() and p.stat().st_mtime + 1 < src.stat().st_mtime:
            fresh_bad.append(f"{n}: exe older than main.cpp")
    check("auxiliary tool binaries fresh", not fresh_bad,
          f"{len(TOOLS)} binaries" if not fresh_bad else "; ".join(fresh_bad))
    if fresh_bad:
        return

    extract = TMP / "asset_explorer_extract"
    shutil.rmtree(extract, ignore_errors=True)
    rc, out, _ = run([exe("asset_explorer"),
                      "reference/www/res/xml.9e0b4b10.dat",
                      "reference/www/res/locations/dojo/dojo_params.b78df4b4.xml",
                      str(extract)])
    check("asset_explorer parses xml.dat", rc == 0 and "file count: 41" in out
          and "extracted 41 files" in out and "move count: 1048" in out,
          "41 files / 1048 moves")

    rc, out, _ = run([exe("anim_model_probe")])
    missing_line = next((ln for ln in out.splitlines()
                         if ln.startswith("move stems without a clip")), "")
    expected_missing = {
        "boss_fear_ability", "boss_hunger_ability", "boss_war_ability",
        "earth_strike_end", "earth_strike_start", "giant_sword_double_slash",
        "giant_sword_heavy_slash", "giant_sword_idle", "giant_sword_low_slash",
        "giant_sword_slash", "giant_sword_spinning_slash", "giant_sword_stance",
        "giant_sword_step_back", "giant_sword_step_forward",
        "giant_sword_super_slash", "giant_sword_upper_slash", "hoaxen_ability",
        "hoaxen_ability_hit", "hunter_double_slash", "hunter_heavy_slash",
        "hunter_slash", "hunter_spinning_slash", "hunter_super_slash",
        "hunter_upper_slash", "magic_dragon_start", "magic_empty",
        "musket_super_slash", "ranged_potion_throw_weapon", "simple_idle_anim",
    }
    got_missing = set(missing_line.split(":", 1)[1].split()) if ":" in missing_line else set()
    check("anim_model_probe archives/clips",
          rc == 0 and "animations: 566  unique names: 530  duplicate entries: 36 (identical bytes: 36)" in out
          and "dojo entries: 36  overlap with animations: 36  unique merged clips: 530" in out
          and "animations matching a moves.xml FileName: 566 / 566" in out
          and got_missing == expected_missing,
          f"566 entries / 530 unique / 36 identical dups / dojo 36 overlap / missing stems={len(got_missing)}")

    rc, out, _ = run([exe("move_probe")])
    check("move_probe parses all moves.xml moves",
          rc == 0 and "parsed moves: 1048 (expected 1048)" in out
          and "FAIL" not in out, "1048 moves, 0 FAIL (unfiltered parse)")

    rc, out, _ = run([exe("texture_probe")], timeout=180)
    sanity_lines = [ln for ln in out.splitlines() if "sanity:" in ln]
    check("texture_probe decode sanity",
          rc == 0 and "SANITY FAIL" not in out and len(sanity_lines) >= 5
          and "dumped 36 frame PNGs" in out,
          f"rc={rc}, sanity checks={len(sanity_lines)}")

    rc, out, _ = run([exe("scene_probe")], timeout=180)
    ok_locs = [ln for ln in out.splitlines()
               if re.match(r"^\[locaudit\] \S+ pages=\d+ layers=\d+ arena=[\d.]+x[\d.]+ ok=1$", ln)]
    check("scene_probe location data-load audit",
          rc == 0 and "[locaudit] RESULT 45/45 locations loaded" in out
          and "[locaudit] missing-dir parity (absent in shipped JS): 3/3" in out
          and len(ok_locs) == 45 and "EXCEPTION" not in out,
          f"45/45 source dirs load (39 pixel-gated; 6 not visually gated)")

    rc, out, _ = run([exe("fighter_probe")])
    check("fighter_probe merges fighter model",
          rc == 0 and "merged fighter model: bones=205 tris=247" in out,
          "205 bones / 247 tris")

    # ai_golden vs Node golden: every published vector set, full fields.
    rc, out, _ = run([exe("ai_golden")])
    cpp = None
    try:
        cpp = json.loads(out[out.index("{"):])
    except Exception:
        pass
    node_ok = shutil.which("node") is not None
    node = None
    rc2 = -999
    nout = ""
    if node_ok:
        rc2, nout, _ = run(["node", "reference/tools/ai_golden.js"])
        try:
            node = json.loads(nout)
        except Exception:
            pass
    vector_keys = ("prng", "gb", "dqb", "jl", "qja", "gfa_aea", "ju")
    ok = rc == 0 and rc2 == 0 and cpp is not None and node is not None
    detail = f"rc={rc}/{rc2}"
    if ok:
        problems = []
        for key in vector_keys:
            if key not in cpp:
                problems.append(f"cpp missing {key}")
            if key not in node:
                problems.append(f"node missing {key}")
        if not problems:
            if cpp["prng"] != node["prng"]:
                problems.append("prng mismatch")
            cg = cpp["gb"]
            ng = node["gb"]
            if [g["name"] for g in cg] != [g["name"] for g in ng]:
                problems.append("gb names/order mismatch")
            else:
                max_diff = 0.0
                for a, b in zip(cg, ng):
                    d = abs(float(a["v"]) - float(b["v"]))
                    max_diff = max(max_diff, d)
                    if d > 1e-4:
                        problems.append(f"gb {a['name']} diff {d}")
                detail = f"prng=4 exact, gb=8 max|d|={max_diff:.2e}"
            if cpp["dqb"] != node["dqb"]:
                problems.append("dqb mismatch")
            if cpp["jl"] != node["jl"]:
                problems.append("jl mismatch")
            if cpp["gfa_aea"] != node["gfa_aea"]:
                problems.append("gfa_aea mismatch")
            if cpp["ju"] != node["ju"]:
                problems.append("ju mismatch")
            cq = cpp["qja"]
            nq = node["qja"]
            if len(cq) != len(nq):
                problems.append("qja length mismatch")
            else:
                for a, b in zip(cq, nq):
                    if a.get("seed") != b.get("seed") or a.get("lN") != b.get("lN") \
                            or a.get("x") != b.get("x"):
                        problems.append("qja int/seed mismatch")
                    for fld in ("tua", "dua", "Bpa", "rqa", "oqa", "Mu"):
                        if abs(float(a.get(fld, 1e9)) - float(b.get(fld, -1e9))) > 1e-9:
                            problems.append(f"qja {fld} mismatch")
        ok = not problems
        if problems:
            detail = "; ".join(problems[:6])
    check("ai_golden vs Node golden (7 vector sets)", ok, detail)

    # self-checking demos (smoke tests of the demo harnesses, not oracle diffs)
    for name, expected in (("move_demo", 7), ("fight_controller_demo", 3),
                           ("fight_demo", 6), ("ai_demo", 4)):
        rc, out, _ = run([exe(name)], timeout=120)
        lines = [ln for ln in out.splitlines() if "VERIFY" in ln or "error:" in ln]
        fails = [ln for ln in lines if "FAIL" in ln or "error:" in ln]
        check(f"demo {name} self-checks",
              rc == 0 and not fails and len(lines) == expected,
              f"rc={rc}, VERIFY lines={len(lines)}/{expected}, fails={len(fails)}")


def check_data_parity() -> None:
    # RaidsSupport parity: JS query returns "0"; native mirrors it.
    js = (ROOT / "reference/www/sf2.readable.js").read_text(
        encoding="utf-8", errors="replace")
    qe = (ROOT / "core/app/quest_engine.cpp").read_text(
        encoding="utf-8", errors="replace")
    js_ok = re.search(r'case "RaidsSupport":\s*b\.result = "0"', js) is not None
    cpp_ok = '"RaidsSupport", "0"' in qe
    check("RaidsSupport=0 JS/native source parity", js_ok and cpp_ok,
          "offline raids hidden both sides")

    # JS absent-quest-file behavior: `Cc.L3` dedups via Ixb then loads inside
    # try/catch, so a missing file throws inside the try and is silently skipped.
    js_skip = re.search(
        r"L3\(a, b\)\s*\{.{0,400}?Ixb\(a\).{0,400}?try\s*\{.{0,200}?Ja\.ki\(G\.qf\(a\)\)",
        js, re.S) is not None
    check("JS L3 missing-file skip shape (Ixb dedup + try/catch load)", js_skip,
          "absent quest file returns without registering")

    # restore_data structural verifier (www bundle hash, XML inventory, oracle
    # shots, dialog census fingerprint)
    rc, out, _ = run([sys.executable, "harness/restore_data.py", "--verify"])
    check("restore_data --verify", rc == 0 and "census fingerprint matches" in out,
          f"rc={rc}")

    # Every registered gate has a zero baseline.
    try:
        base = json.loads((ROOT / "harness" / "gates.baseline.json").read_text(
            encoding="utf-8")).get("gates", {})
        nz = [k for k, v in base.items()
              if v.get("metric") is not None and v.get("metric") != 0]
        required = {"ui-pause-overlay", "ui-results-layout", "ui-settings-text",
                    "ui-lang-pixels", "ui-lang-map", "ui-lang-shop", "ui-lang-profile", "ui-lang-dialog", "ui-lang-moves", "ui-shop-detail-text", "ui-map-texts",
                    "ui-dojo-rail", "ui-hud-texts", "ui-lang-dojo",
                    "ui-profile-tabs", "ui-shop-tabs", "ui-map-survival",
                    "ui-profile-achiev", "ui-shop-badge", "ui-shop-pack-state",
                    "ui-shop-discount",
                    "lang-tables-probe", "asset-decoders"}
        check("gate baselines all zero (+ new UI/lang gates)",
              len(base) == 301 and not nz and required <= set(base),
              f"{len(base)} gates, {len(nz)} non-zero")
    except Exception as exc:
        check("gate baselines all zero", False, str(exc))


def check_claims_and_data() -> None:
    """Cross-check the shipped-data counts quoted in README/SYSTEMS."""
    # moves.xml: 1048 <Move> elements; 18 have PackName=_UNUSED_ (absent from
    # config_cdn PlatformID=3 packs and packs.xml) -> 1030 active in the port,
    # mirroring JS Fa.zcb -> Mc.F().T1.
    moves_txt = (ROOT / "reference/extracted/xml/res/moves.xml").read_text(
        encoding="utf-8", errors="replace")
    move_tags = re.findall(r"<Move\b[^>]*>", moves_txt)
    move_names = [re.search(r'\bName="([^"]+)"', m).group(1) for m in move_tags]
    pack_tags = []
    for m in move_tags:
        pm = re.search(r'\bPackName="([^"]*)"', m)
        pack_tags.append(pm.group(1) if pm else None)
    import xml.etree.ElementTree as ET
    cdn_root = ET.fromstring((ROOT / "reference/extracted/xml/res/config_cdn.xml")
                             .read_text(encoding="utf-8", errors="replace"))
    cdn_packs = {it.get("Name") for it in cdn_root.findall(".//packs/item")
                 if it.get("PlatformID") == "3" and it.get("Name")}
    dropped = [(n, p) for n, p in zip(move_names, pack_tags)
               if p is not None and p not in cdn_packs]
    moves_ok = (len(move_tags) == 1048 and len(set(move_names)) == 1048
                and len(dropped) == 18
                and all(p == "_UNUSED_" for _, p in dropped)
                and 1048 - len(dropped) == 1030)

    list_txt = (ROOT / "reference/extracted/xml/res/list.xml").read_text(
        encoding="utf-8", errors="replace")
    stages_txt = (ROOT / "reference/extracted/xml/res/stages.xml").read_text(
        encoding="utf-8", errors="replace")
    tactics_txt = (ROOT / "reference/extracted/xml/res/tactic_settings.xml").read_text(
        encoding="utf-8", errors="replace")
    items_n = len(re.findall(r"<Item\b", list_txt))
    battles_n = len(re.findall(r"<Battle\b", stages_txt))
    tactics_n = len(re.findall(r"<Tactic\b", tactics_txt))
    counts_ok = (items_n == 731 and battles_n == 108 and tactics_n == 14)

    # 45 shipped stage location dirs, 39 loc-pixel gates (ungated: dojo + the 5
    # Duel/Stranger locations = 6).
    loc_root = ROOT / "reference" / "www" / "res" / "locations"
    stage_dirs = set()
    for d in loc_root.iterdir():
        if d.is_dir() and d.name != "dojo_shop":
            if any(p.name.endswith(".xml") and "_params." in p.name
                   for p in d.iterdir() if p.is_file()):
                stage_dirs.add(d.name)
    base = json.loads((ROOT / "harness" / "gates.baseline.json").read_text(
        encoding="utf-8")).get("gates", {})
    loc_gates = {k[len("loc-pixel-"):] for k in base if k.startswith("loc-pixel-")}
    ungated = stage_dirs - loc_gates
    expected_ungated = {"dojo", "heaven", "pink_lake", "sakura", "snowy_peak", "waterfall"}
    loc_ok = (len(stage_dirs) == 45 and len(loc_gates) == 39
              and loc_gates <= stage_dirs and ungated == expected_ungated)
    qo_gates = sum(1 for k in base if k.startswith("quest-oracle-"))
    lang_files = sorted((ROOT / "reference/www/res/lang").glob("*.xml"))
    check("shipped data counts match README claims",
          moves_ok and counts_ok and loc_ok and qo_gates == 37 and len(lang_files) == 10,
          f"moves 1048/1030 (18 _UNUSED_), items 731, battles 108, tactics 14, "
          f"locations 45 (39 gated, 6 ungated), quest-oracle 37, lang {len(lang_files)}")


def _lang_xml_expected(path: Path):
    import xml.etree.ElementTree as ET
    root = ET.fromstring(path.read_text(encoding="utf-8", errors="replace"))
    words = {}
    diffs = {}
    for w in root.iter("Word"):
        title = w.get("Title")
        if not title:
            continue
        val = w.text or ""
        if title in words and words[title] != val:
            diffs.setdefault(title, []).append(val)
        words[title] = val  # JS Map.set: last wins
    return words, diffs


def check_localization_probe() -> None:
    backup = SAVE.read_bytes() if SAVE.exists() else None
    try:
        if backup is not None:
            SAVE.write_bytes(backup)
        rc, out, _ = run([GAME, "--settings-lang-probe", "--watchdog", "60",
                          "reference/www/res", "reference/saves/save.xml"],
                         env={"SF2_NO_AUDIO": "1", "SF2_NO_RENDER": "1"}, timeout=120)
        fails = [ln for ln in out.splitlines() if "[langprobe]" in ln and "FAIL" in ln]
        cycles = re.findall(
            r"^\[langprobe\] cycle (\d+) lang='([^']+)' restart=(\d) ea\.a1=([\d.]+) "
            r"ea\.b1=([\d.]+) -> (PASS|FAIL)$", out, re.M)
        tables = re.findall(
            r"^\[langprobe\] table (\w+) entries=(\d+)/(\d+) dup_last=(PASS|FAIL) -> (PASS|FAIL)$",
            out, re.M)
        # independent XML reference: unique titles count + duplicate key last
        # value (dlgCNY24_Story_Sensei2 differs in all 10 shipped files)
        exp = {}
        dup_text_last = {}
        for p in sorted((ROOT / "reference/www/res/lang").glob("*.xml")):
            words, diffs = _lang_xml_expected(p)
            lang = p.name.split(".", 1)[0]
            exp[lang] = len(words)
            dup_text_last[lang] = (words.get("dlgCNY24_Story_Sensei2", ""),
                                   "dlgCNY24_Story_Sensei2" in diffs)
        table_ok = len(tables) == 10
        for lang, got, want, dup_last, verdict in tables:
            if int(got) != int(want) or int(got) != exp.get(lang, -1):
                table_ok = False
            if dup_last != "PASS" or verdict != "PASS":
                table_ok = False
        dup_measurable = all(v[1] for v in dup_text_last.values())
        cycle_ok = (len(cycles) == 10
                    and all(c[5] == "PASS" for c in cycles)
                    and len({c[1] for c in cycles}) == 10
                    and cycles[-1][2] == "0"
                    and sum(1 for c in cycles if c[2] == "0") == 1)
        check("settings-lang-probe 10 tables + last-wins duplicates",
              rc == 0 and not fails and table_ok and cycle_ok and dup_measurable
              and "tables=10/10 fallback_en=PASS -> PASS" in out,
              f"cycles={len(cycles)}, tables={len(tables)}, "
              f"entries={[t[1] for t in tables]}, dup_last=10/10")
    finally:
        if backup is not None:
            SAVE.write_bytes(backup)


def check_quest_probe() -> None:
    backup = SAVE.read_bytes() if SAVE.exists() else None
    try:
        if backup is not None:
            SAVE.write_bytes(backup)
        rc, out, _ = run([GAME, "--quest-zones-probe", "--watchdog", "90",
                          "reference/www/res", "reference/saves/save.xml"],
                         env={"SF2_NO_AUDIO": "1", "SF2_NO_RENDER": "1"}, timeout=180)
        ok_line = "PASS 14 absent CDN/raid quest files skip cleanly" in out
        check("quest-zones-probe absent-file skip + zones",
              rc == 0 and ok_line and "[qzones] RESULT PASS" in out
              and "0 failed" in out,
              "14 absent CDN/raid files skip via JS L3 try/catch semantics")
    finally:
        if backup is not None:
            SAVE.write_bytes(backup)


def check_harness_helpers() -> None:
    TMP.mkdir(parents=True, exist_ok=True)
    # synthetic fixtures for the log parsers
    anchor_log = TMP / "anchor.log"
    anchor_log.write_text(
        "[anchor] F0 move=A mf=0 px=100.00 off=0.00 j8=0.00 wx=100.00 off_valid=1 align_u=0 anchor_u=0 solver=0 com=100.0 id=1 uid=1 side=1 ofs=normal\n"
        "[anchor] F1 move=A mf=1 px=100.00 off=0.00 j8=0.00 wx=101.00 off_valid=1 align_u=0 anchor_u=0 solver=0 com=100.0 id=1 uid=1 side=1 ofs=normal\n"
        "[anchor] F2 move=B mf=0 px=100.00 off=0.00 j8=0.00 wx=130.00 off_valid=1 align_u=0 anchor_u=0 solver=0 com=100.0 id=1 uid=1 side=1 ofs=normal\n",
        encoding="utf-8")
    pos_log = TMP / "pos.log"
    pos_log.write_text(
        "[pos] F0 phase=2 round=1 Me=100.0 Enemy=200.0 offMe=0.0 offEnemy=0.0 spawnMe=100.0 spawnEnemy=200.0\n"
        "[pos] F1 phase=2 round=1 Me=101.0 Enemy=199.0 offMe=0.0 offEnemy=0.0 spawnMe=100.0 spawnEnemy=200.0\n",
        encoding="utf-8")
    ui_log = TMP / "ui.log"
    ui_log.write_text(
        "[ib.layout] x=600 y=100 w=600 h=200 scale=1\n"
        "[uiq] f=1 i=0 tag=ib.paper tex=3 x=600.0 y=100.0 w=200.0 h=100.0 u=0.0..1.0 v=0.0..1.0\n",
        encoding="utf-8")
    throw_log = TMP / "throw.log"
    throw_log.write_text("\n".join(
        f"[throwprobe] f={i} move=X x={100.0+i:.1f}/{172.0-i:.1f}" for i in range(0,200,20)) + "\n",
        encoding="utf-8")

    # Smoke/parser checks of harness diagnostics (these do NOT prove game
    # parity; they verify the scripts execute and parse their inputs).
    cases = [
        ("bar_elements.py", [], "ORACLE paper rows", True),
        ("bar_size.py", [], "size oracle", True),
        ("clip_jump.py", [str(anchor_log)], "clip changes=1  worst=29.0", True),
        ("ib_collapse_report.py", [str(ROOT / ".harness" / "artifacts")], "verdict", True),
        ("log_segments.py", [str(pos_log)], "segments: 1 sizes: [2]", True),
        ("measure_player_log.py", [str(anchor_log)], "1. BUILD", True),
        ("rod_dialog.py", [], "cap_top", True),
        ("root_continuity.py", [str(anchor_log)], "worst=29.0", True),
        ("throw_gap.py", [str(throw_log)], "gap curve", True),
        ("ui_bar_report.py", [str(ui_log)], "LAYOUT LINES (1,", True),
    ]
    for fn, args, needle, verify_output in cases:
        rc, out, _ = run([sys.executable, f"harness/{fn}", *args], timeout=90)
        ok = rc == 0 and (needle in out)
        label = f"harness {fn}" + ("" if verify_output else " (diagnostic parse)")
        check(label, ok, f"rc={rc}" if ok else
              (out.strip().splitlines()[-1][:160] if out.strip() else f"rc={rc}"))

    # projectile/shot mechanics tests (native, 12 items / 19 cases)
    backup = SAVE.read_bytes() if SAVE.exists() else None
    try:
        if backup is not None:
            SAVE.write_bytes(backup)
        rc, out, _ = run([sys.executable, "harness/proj_tests.py"], timeout=180)
        check("harness proj_tests.py", rc == 0 and "proj_tests: PASS" in out,
              out.strip().splitlines()[-1][:120] if out.strip() else f"rc={rc}")
    finally:
        if backup is not None:
            SAVE.write_bytes(backup)

    # parser logic of the log consumers with synthetic lines
    try:
        mr = load_module("mr_diff", ROOT / "harness" / "mr_diff.py")
        lines = ["[mr-reseed] x", "[frame] f=10", "[mr] n=1", "[frame] f=11", "[mr] n=2"]
        pc = mr.port_counts(lines)
        check("harness mr_diff parser", pc.get(10) == 1 and pc.get(11) == 1, str(pc))
    except Exception as exc:
        check("harness mr_diff parser", False, str(exc))
    try:
        po = load_module("proj_oracle", ROOT / "harness" / "proj_oracle.py")
        nat = TMP / "proj_native.log"
        nat.write_text("\n".join(f'[proj] {{"m":"KunaiFly","x":{100+i*10}}}' for i in range(4)) + "\n",
                       encoding="utf-8")
        ora = TMP / "proj_oracle.jsonl"
        ora.write_text("\n".join(json.dumps({"t": "state", "f": i, "projectiles": [{"n": "KunaiFly", "x": 100 + i * 10}]})
                                for i in range(4)) + "\n", encoding="utf-8")
        nt = po.best(po.load_native_tracks(str(nat)))
        ot = po.best(po.load_oracle_tracks(str(ora)))
        check("harness proj_oracle loader", nt is not None and ot is not None,
              f"native={nt is not None}, oracle={ot is not None}")
    except Exception as exc:
        check("harness proj_oracle loader", False, str(exc))


def main() -> int:
    if not GAME.is_file():
        sys.stderr.write("verify_code: game.exe missing; build first\n")
        return 1
    check_tools()
    check_data_parity()
    check_claims_and_data()
    check_localization_probe()
    check_quest_probe()
    check_harness_helpers()
    print(f"\n[verify] RESULT {'PASS' if not FAILS else 'FAIL'} "
          f"({len(PASSES)} passed, {len(FAILS)} failed)")
    for f in FAILS:
        print("  FAIL:", f)
    return 0 if not FAILS else 1


if __name__ == "__main__":
    raise SystemExit(main())
