#!/usr/bin/env python3
"""Comprehensive code-verification probe for the reSF2 native port.

This is the machine-checkable evidence behind the README file-LOC status:
  * every harness Python tool compiles, and its parser/report logic is exercised;
  * every auxiliary C++ tool/app builds and passes its self-checks;
  * the authored/shipped data sets are checked for parity (missing external
    pack files, 45 stage location directories, 10 localization tables);
  * the core behavioural gates are checked separately by
    `python harness/gates.py --full --jobs 2` (README status) - this script
    checks the assets, tools and side probes that the full gate set does not
    run directly.

Usage: python harness/verify_code.py
Exit: 0 only when every check passed.
"""
from __future__ import annotations

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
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
    check("harness python tools compile", not bad, f"{len(py_files)} files, {len(bad)} failed")

    # 2. auxiliary C++ tools
    exe = lambda n: ROOT / "build" / "app" / n / "Release" / f"{n}.exe"
    for n in ("asset_explorer", "anim_model_probe", "move_probe", "texture_probe",
              "scene_probe", "fighter_probe", "ai_golden", "move_demo",
              "fight_demo", "ai_demo", "fight_controller_demo"):
        if not exe(n).is_file():
            check(f"tool binary {n}", False, "missing exe")
        else:
            PASSES.append(f"tool binary {n}")
    if not all(exe(n).is_file() for n in ("asset_explorer", "anim_model_probe",
                                          "move_probe", "texture_probe",
                                          "scene_probe", "fighter_probe",
                                          "ai_golden", "move_demo", "fight_demo",
                                          "ai_demo", "fight_controller_demo")):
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
    check("anim_model_probe archives/clips", rc == 0 and "animations: 566" in out
          and "animations matching a moves.xml FileName: 566 / 566" in out
          and got_missing == expected_missing,
          f"missing stems={len(got_missing)}")

    rc, out, _ = run([exe("move_probe")])
    check("move_probe moves/conditions", rc == 0 and "parsed moves: 1048" in out
          and "FAIL" not in out, "1048 moves, 0 FAIL")

    rc, out, _ = run([exe("texture_probe")], timeout=180)
    check("texture_probe decoders/atlases", rc == 0
          and "SANITY FAIL" not in out and "error" not in out.lower(),
          f"rc={rc}")

    rc, out, _ = run([exe("scene_probe")], timeout=180)
    check("scene_probe locations", rc == 0 and "[locaudit] RESULT 45/45 locations loaded" in out
          and "[locaudit] missing-dir parity (absent in shipped JS): 3/3" in out
          and "error" not in out.lower(),
          "locaudit 45/45 + missing-dir parity 3/3")

    rc, out, _ = run([exe("fighter_probe")])
    check("fighter_probe merged model", rc == 0 and "merged fighter model: bones=205 tris=247" in out,
          "205 bones / 247 tris")

    # ai_golden vs Node reference
    rc, out, _ = run([exe("ai_golden")])
    cpp = None
    try:
        cpp = json.loads(out)
    except Exception:
        pass
    node_ok = shutil.which("node") is not None
    if node_ok:
        rc2, nout, _ = run(["node", "reference/tools/ai_golden.js"])
        node = None
        try:
            node = json.loads(nout)
        except Exception:
            pass
        ok = rc == 0 and rc2 == 0 and cpp is not None and node is not None
        if ok:
            ok = cpp.get("prng") == node.get("prng")
        if ok:
            ng = {g["name"]: g["v"] for g in node.get("gb", [])}
            for g in cpp.get("gb", []):
                if g["name"] in ng and abs(g["v"] - ng[g["name"]]) > 1e-4:
                    ok = False
        check("ai_golden vs Node vectors", ok, "prng exact + gb within 1e-4")
    else:
        check("ai_golden executes", rc == 0 and cpp is not None, "node not on PATH")

    # self-checking demos
    for name, tag in (("move_demo", "move_demo"), ("fight_controller_demo", "fight_controller_demo"),
                      ("fight_demo", "fight_demo"), ("ai_demo", "ai_demo")):
        rc, out, _ = run([exe(name)], timeout=120)
        lines = [ln for ln in out.splitlines() if "VERIFY" in ln or "error:" in ln]
        fails = [ln for ln in lines if "FAIL" in ln or "error:" in ln]
        check(f"demo {name} self-checks", rc == 0 and not fails and lines,
              f"rc={rc}, lines={len(lines)}, fails={len(fails)}")


def check_data_parity() -> None:
    # RaidsSupport parity: JS query returns "0"; native mirrors it.
    js = (ROOT / "reference/www/sf2.readable.js").read_text(encoding="utf-8", errors="replace")
    qe = (ROOT / "core/app/quest_engine.cpp").read_text(encoding="utf-8", errors="replace")
    import re as _re
    js_ok = _re.search(r'case "RaidsSupport":\s*b\.result = "0"', js) is not None
    cpp_ok = '"RaidsSupport", "0"' in qe
    check("RaidsSupport=0 JS/native parity", js_ok and cpp_ok, "offline raids hidden both sides")

    # 10 shipped localization tables parse via the native parser + XML reference.
    langdir = ROOT / "reference/www/res/lang"
    langs = sorted(langdir.glob("*.xml"))
    check("localization tables present", len(langs) == 10, f"{len(langs)} XML files")

    # restore_data structural verifier (www bundle hash, XML inventory, oracle
    # shots, dialog census fingerprint)
    rc, out, _ = run([sys.executable, "harness/restore_data.py", "--verify"])
    check("restore_data --verify", rc == 0 and "census fingerprint matches" in out,
          f"rc={rc}")

    # Every registered gate has a zero baseline (strict parity at the gate).
    try:
        base = json.loads((ROOT / "harness" / "gates.baseline.json").read_text(
            encoding="utf-8")).get("gates", {})
        nz = [k for k, v in base.items() if v.get("metric") is not None and v.get("metric") != 0]
        check("all gate baselines zero", len(base) >= 277 and not nz,
              f"{len(base)} gates, {len(nz)} non-zero")
    except Exception as exc:
        check("all gate baselines zero", False, str(exc))


def check_localization_probe() -> None:
    backup = SAVE.read_bytes() if SAVE.exists() else None
    try:
        if backup is not None:
            SAVE.write_bytes(backup)
        rc, out, _ = run([GAME, "--settings-lang-probe", "--watchdog", "60",
                          "reference/www/res", "reference/saves/save.xml"],
                         env={"SF2_NO_AUDIO": "1", "SF2_NO_RENDER": "1"}, timeout=120)
        fails = [ln for ln in out.splitlines() if "[langprobe]" in ln and "FAIL" in ln]
        cycles = [ln for ln in out.splitlines() if "[langprobe] cycle" in ln and "PASS" in ln]
        tables = [ln for ln in out.splitlines() if ln.startswith("[langprobe] table ") and "PASS" in ln]
        check("settings-lang-probe all languages", rc == 0 and not fails
              and len(cycles) == 10 and len(tables) == 10
              and "tables=10/10 fallback_en=PASS -> PASS" in out,
              f"cycles={len(cycles)}, tables={len(tables)}")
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
        check("quest-zones-probe missing-data parity", rc == 0 and ok_line
              and "[qzones] RESULT PASS" in out,
              "14 absent CDN/raid files skip (JS Ixb gate)")
    finally:
        # the probe restores its own save; enforce the outer backup too
        if backup is not None:
            SAVE.write_bytes(backup)


def check_harness_helpers() -> None:
    TMP.mkdir(parents=True, exist_ok=True)
    # synthetic anchor/pos/ui fixtures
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
        f"[throwprobe] f={i} move=X x={100.0+i:.1f}/{172.0-i:.1f}" for i in range(0, 200, 20)) + "\n",
        encoding="utf-8")

    cases = [
        ("bar_elements.py", [], None),
        ("bar_size.py", [], None),
        ("clip_jump.py", [str(anchor_log)], None),
        ("ib_collapse_report.py", [str(ROOT / ".harness" / "artifacts")], None),
        ("log_segments.py", [str(pos_log)], "segments:"),
        ("measure_player_log.py", [str(anchor_log)], "1. BUILD"),
        ("rod_dialog.py", [], None),
        ("root_continuity.py", [str(anchor_log)], "uid="),
        ("throw_gap.py", [str(throw_log)], "gap curve"),
        ("ui_bar_report.py", [str(ui_log)], "LAYOUT LINES"),
        ("dojo_root_diff.py", [], "oracle"),
    ]
    for fn, args, needle in cases:
        rc, out, _ = run([sys.executable, f"harness/{fn}", *args], timeout=90)
        ok = rc == 0 and (needle is None or needle in out)
        check(f"harness {fn}", ok, f"rc={rc}" if ok else out.strip().splitlines()[-1][:160] if out.strip() else f"rc={rc}")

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
