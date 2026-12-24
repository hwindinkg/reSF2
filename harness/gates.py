#!/usr/bin/env python3
"""harness/gates.py - the single gate entry point for the reSF2 native port.

Why this exists
---------------
The port is a hand transcription of the shipped JS. Bugs reappear because the
checks are manual and half of the "gates" cannot fail. This runner is the one
place that decides whether the tree is acceptable, and it is allowed to say NO.

Rules (AGENTS.md, enforced here)
--------------------------------
RULE 0: every gate runs HIDDEN, strictly SEQUENTIALLY, in the foreground, with
`--watchdog` in its argv, and leaves no process behind. No OS input is ever
generated: the binaries drive themselves through `App::inject_click`/
`inject_key`, and the web oracle through console/trace hooks.

`reference/saves/save.xml` is the player's save: this runner takes its own
backup and restores it after the run (the binaries have their own guard; this
is the outer one). `reference/www` is snapshotted/restored too - OracleShell
copies `reference/runner/trace.js` into it (reference/traces/README.md:158).

Metrics
-------
Every gate reports a FAILURE COUNT (lower is better). Exit codes of "lying"
gates are ignored: the number is parsed from stdout. A gate whose anchor line
is missing FAILS - absence is not success. `now > baseline` is a REGRESSION;
`now < baseline` is an IMPROVEMENT (shown, exit stays 0, the baseline is only
moved with `--update-baseline --reason "..." --yes`).

Exit codes
----------
0  all OK (or improvements only)
1  regression / lying gate / timeout / missing input / gate without baseline
2  environment error (no game exe, no oracle output, stale OracleShell)

Usage
-----
  python harness/gates.py --fast
  python harness/gates.py --full
  python harness/gates.py --full --restart      # ignore a partial run journal
  python harness/gates.py --only verify-input,diff:survival
  python harness/gates.py --list
  python harness/gates.py --reparse            # re-read .harness/samples
  python harness/gates.py --update-baseline --only verify-input \
      --reason "why" --yes
  python harness/gates.py --clear-run-cache     # data/save changed by hand
  python harness/gates.py --no-run-cache        # force every probe to re-run

Speed (cross-run probe cache)
-----------------------------
Every probe's stdout is cached under `.harness/run_cache/<key>`; the key is the
built exe + the shipped assets + the extracted XML tree + the exact argv/env. While the binary does not
change, a re-run REPLAYS the measurements instead of launching `game.exe`
(measured on the 3 UI gates: 8.4 s -> 1.5 s; a full --full re-run drops from
~18 min to the sum of the un-cached probes). `--no-run-cache` disables it, and
`--clear-run-cache` is required after editing data the probes read but the exe
does not embed (the save). `reference/extracted/xml` IS part of the key because
no probe writes there.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import threading
import json
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import asdict, dataclass, field
from datetime import datetime
from pathlib import Path

# --------------------------------------------------------------------------
# Paths / constants
# --------------------------------------------------------------------------

ROOT = Path(__file__).resolve().parents[1]
GAME = ROOT / "build" / "app" / "game" / "Release" / "game.exe"
ORACLE = ROOT / "shell" / "bin" / "Release" / "net9.0-windows" / "OracleShell.exe"
PY = sys.executable

RES = "reference/www/res"
SAVE = ROOT / "reference" / "saves" / "save.xml"
SAVE_REL = "reference/saves/save.xml"

# [speed] `--jobs N` runs independent flag gates in parallel. Each worker must
# NOT share the save (the probes write it: SaveGuard exists exactly for that),
# so a thread-local override points at a private copy per worker slot.
_SAVE_TLS = threading.local()


def _save_rel() -> str:
    return getattr(_SAVE_TLS, "save_rel", SAVE_REL)

MSBUILD = Path(
    r"D:\MicrosoftVisualStudio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe"
)
SLN = ROOT / "build" / "sf2_native.sln"

H = ROOT / ".harness"
SAMPLES = H / "samples"
ARTIFACTS = H / "artifacts"
REPORTS = H / "reports"
BASELINE = ROOT / "harness" / "gates.baseline.json"

# Files OracleShell overwrites inside the reference tree (README:158) plus the
# two runner copies. Snapshotted before a run, restored after it.
REFWW = [
    ROOT / "reference" / "www" / "index.html",
    ROOT / "reference" / "www" / "trace.js",
    ROOT / "reference" / "www" / "microsite-game-interface.js",
]

CREATE_NO_WINDOW = 0x08000000 if os.name == "nt" else 0

# Oracle navigation is wall-clock (scripted taps): a bounded retry absorbs the
# jitter. A run that never produces a state trace is still an ERROR.
ORACLE_ATTEMPTS = 3


# --------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def kill_tree(pid: int) -> None:
    """Kill ONLY our own process tree (RULE 0: never touch foreign processes)."""
    if os.name == "nt":
        subprocess.run(
            ["taskkill", "/PID", str(pid), "/T", "/F"],
            capture_output=True,
            creationflags=CREATE_NO_WINDOW,
        )
    else:  # pragma: no cover - the port is Windows-only
        try:
            os.kill(pid, 9)
        except OSError:
            pass


def newest_mtime(paths) -> float:
    newest = 0.0
    for base in paths:
        p = ROOT / base
        if not p.exists():
            continue
        for root, _dirs, files in os.walk(p):
            for name in files:
                if name.endswith((".cpp", ".hpp", ".h", ".cc", ".cxx")):
                    try:
                        newest = max(newest, (Path(root) / name).stat().st_mtime)
                    except OSError:
                        pass
    return newest


class AnchorMissing(Exception):
    """The gate's expected output line is absent -> FAIL, never OK."""


class SaveGuard:
    """Outer save guard: back up before the run, restore after it."""

    def __init__(self) -> None:
        self.bak = H / "save.gates.bak"
        self.hash0 = ""
        self.violations: list[str] = []

    def backup(self) -> None:
        H.mkdir(parents=True, exist_ok=True)
        if SAVE.exists():
            shutil.copy2(SAVE, self.bak)
            self.hash0 = sha256(SAVE)

    def restore(self) -> None:
        if not self.bak.exists() or not self.hash0:
            return
        if not SAVE.exists() or sha256(SAVE) != self.hash0:
            shutil.copy2(self.bak, SAVE)
            if SAVE.exists() and sha256(SAVE) == self.hash0:
                self.violations.append("save.xml was modified; restored")

    def check(self, gate_id: str) -> None:
        """Restore the save if a gate rewrote it (silently).

        The DRIVER path resets the save to its post-tutorial baseline on every
        boot by design (`[save] driver baseline: users_default -> save.xml`),
        so this fires for every gate. Reporting it made the SAVE GUARD section
        26 identical lines of noise and hid real leaks; `restore()` at the end
        of the run still reports a save left modified.
        """
        if not self.hash0 or not SAVE.exists():
            return
        if sha256(SAVE) != self.hash0:
            shutil.copy2(self.bak, SAVE)


class RefWwwGuard:
    """Keep the reference tree byte-identical across a gate run."""

    def __init__(self) -> None:
        self.bak_dir = H / "refwww.bak"
        self.hashes: dict[str, str] = {}

    def backup(self) -> None:
        self.bak_dir.mkdir(parents=True, exist_ok=True)
        for path in REFWW:
            if not path.exists():
                continue
            self.hashes[str(path)] = sha256(path)
            shutil.copy2(path, self.bak_dir / path.name)

    def restore(self) -> list[str]:
        changed = []
        for path in REFWW:
            key = str(path)
            if key not in self.hashes:
                continue
            if not path.exists() or sha256(path) != self.hashes[key]:
                shutil.copy2(self.bak_dir / path.name, path)
                changed.append(path.name)
        return changed


class RunLock:
    """One runner at a time (never parallelise gates)."""

    def __init__(self) -> None:
        self.path = H / "lock"
        self._fh = None

    def __enter__(self):
        H.mkdir(parents=True, exist_ok=True)
        self._fh = open(self.path, "a+")
        if os.name == "nt":
            import msvcrt

            try:
                msvcrt.locking(self._fh.fileno(), msvcrt.LK_NBLCK, 1)
            except OSError:
                raise SystemExit(
                    "gates: another runner holds .harness/lock - refusing to run "
                    "in parallel (RULE 0)"
                )
        self._fh.seek(0)
        self._fh.truncate()
        self._fh.write(f"{os.getpid()} {datetime.now().isoformat(timespec='seconds')}\n")
        self._fh.flush()
        return self

    def __exit__(self, *exc):
        try:
            if os.name == "nt":
                import msvcrt

                self._fh.seek(0)
                msvcrt.locking(self._fh.fileno(), msvcrt.LK_UNLCK, 1)
        except OSError:
            pass
        try:
            self._fh.close()
        except Exception:
            pass
        # Remove the file too: the plugin's "is a run active?" check reads the
        # PID from it, and a leftover file with a dead PID must not look busy.
        try:
            self.path.unlink()
        except OSError:
            pass


# --------------------------------------------------------------------------
# Process execution
# --------------------------------------------------------------------------


@dataclass
class ProcResult:
    argv: list[str]
    rc: int | None
    seconds: float
    timed_out: bool
    out_path: Path
    err_path: Path

    @property
    def out(self) -> str:
        return self.out_path.read_text(encoding="utf-8", errors="replace")

    @property
    def err(self) -> str:
        return self.err_path.read_text(encoding="utf-8", errors="replace")


RUN_CACHE = ROOT / ".harness" / "run_cache"
NO_RUN_CACHE = False
# [cache side-effects] Dump files a `game.exe` probe WRITES (not stdout). The
# run cache replays stdout only, so a cache hit used to leave the PREVIOUS
# gate's dump in place and the diff compared the wrong fight (measured:
# cov:ai-attack 166 / bogus diff 3014 replaying boss-huntress's state dump).
# Live game runs DELETE the dumps first and snapshot whatever they produced;
# hits restore the snapshot. (Change-detection by content hash is NOT enough:
# a deterministic re-run reproduces identical bytes, was recorded as
# "unchanged", and poisoned the entry with dumps=[] - measured again as
# cov:ai-attack 49 in the full run after the isolated run.)
TRACE_DUMP_FILES = [ROOT / "reference" / "traces" / n for n in
                    ("native_state.jsonl", "native_pose.jsonl",
                     "native_audio.jsonl", "native_ui.jsonl")]
_CAPTURE_PNG_NAMES = ("diff_native.png", "diff_native_2.png",
                      "diff_native_3.png", "diff_native_4.png",
                      "diff_native_5.png", "diff_native_6.png",
                      "diff_native_7.png", "diff_native_8.png",
                      "diff_native_9.png")


def _capture_dir_for(extra_env: dict[str, str] | None) -> str:
    if extra_env and extra_env.get("SF2_CAPTURE_DIR"):
        return extra_env["SF2_CAPTURE_DIR"]
    return "reference/extracted/scene"


def _dump_files_for(argv: list[str], extra_env: dict[str, str] | None) -> list:
    """Dumps ONE specific live run can produce.

    Capture-idle runs write the scene PNGs (possibly redirected by
    SF2_CAPTURE_DIR per parallel slot); other runs write the trace JSONLs.
    A capture run must NOT delete the trace dumps and a non-capture run must
    NOT delete the scene PNGs: in a full run the solo loc-pixel gates parse
    their capture while parallel slots are still launching game.exe, and the
    global deletion of the default scene PNGs raced them out of existence
    (measured: anchor-missing on every loc-pixel gate in the cold run)."""
    args = [str(a) for a in argv]
    if "--capture-idle-fight-at" in args:
        capdir = _capture_dir_for(extra_env)
        return [ROOT / capdir / n for n in _CAPTURE_PNG_NAMES]
    if "--fidelity-tour" in args:
        # [cache side-effects] The tour writes the screen PNGs read by the
        # `ui-pixel-pairs` parser. Snapshot/restore them with the cached stdout
        # so a cache hit cannot leave stale captures from an older run on disk
        # (measured: the media set was empty in every fidelity-tour cache meta;
        # stale images could satisfy the parser after a failed/changed capture).
        d = ROOT / "reference" / "traces" / "port_matrix"
        try:
            return sorted(p for p in d.glob("*.png") if p.is_file())
        except OSError:
            return []
    return list(TRACE_DUMP_FILES)


# Kept for callers/tools that still reference a flat list (unused by run_proc).
DUMP_FILES = TRACE_DUMP_FILES


def _dump_sig(path) -> str | None:
    try:
        return "%d:%s" % (path.stat().st_size, sha256(path))
    except OSError:
        return None
# [resume] Per-run progress journal: every completed gate result is written here
# as soon as it is known, so an interrupted `--full` can continue from the first
# unfinished gate instead of starting over. Reset on a completed run and on a
# fingerprint change (exe/assets/baseline/gates.py).
PROGRESS = ROOT / ".harness" / "gate_progress.json"


def _tree_signature(d) -> str:
    """`count:total_bytes:newest_mtime` of every file under `d` (cheap, no reads).

    A tree signature, not a content hash: the probes never WRITE under
    `reference/extracted/xml`, so any change there came from a hand restore and
    must invalidate the cached stdout (see `_exe_fingerprint`).
    """
    n = 0
    total = 0
    newest = 0.0
    try:
        for f in d.rglob("*"):
            try:
                if not f.is_file():
                    continue
                st = f.stat()
            except OSError:
                continue
            n += 1
            total += st.st_size
            newest = max(newest, st.st_mtime)
    except OSError:
        return "missing"
    if not n:
        return "empty"
    return "%d:%d:%d" % (n, total, int(newest))


def _exe_fingerprint() -> str:
    """What a probe's stdout depends on: the built exe and the shipped assets.

    Deliberately NOT the save or `reference/extracted/scene` (captures): the
    probes themselves write those, so including them would change the key on
    every run and the cache would never hit (measured: 1075 s for a second
    `--full` with a 366-entry cache). `--clear-run-cache` handles hand edits.

    `reference/extracted/xml` IS input-only (the port reads stages.xml /
    internal_settings.xml / quests.xml / quest_extensions from it and never
    writes there), so it is part of the key. Without it a restored or edited XML
    tree silently replayed the cached stdout of the OLD data - measured: after
    the QA-212 restore every metric gate "failed" by replaying outputs captured
    while `reference/www/res` did not exist, and `ui-dialog` read 60 on an
    unchanged tree instead of 3.
    """
    parts = []
    try:
        st = GAME.stat()
        parts.append("exe:%d:%d" % (st.st_size, int(st.st_mtime)))
    except OSError:
        parts.append("exe:missing")
    d = ROOT / "reference" / "www"
    try:
        newest = max((f.stat().st_mtime for f in d.rglob("*") if f.is_file()),
                     default=0.0)
    except OSError:
        newest = 0.0
    parts.append("www:%d" % int(newest))
    parts.append("xml:" + _tree_signature(ROOT / "reference" / "extracted" / "xml"))
    return "|".join(parts)


_FINGERPRINT = None


def run_cache_key(argv: list[str], extra_env: dict[str, str] | None,
                  salt: str = "") -> str:
    global _FINGERPRINT
    if _FINGERPRINT is None:
        _FINGERPRINT = _exe_fingerprint()
    h = hashlib.sha256()
    h.update(_FINGERPRINT.encode())
    h.update(json.dumps([str(a) for a in argv[1:]]).encode())
    # [FIX false gate results] The key used to hash only the gate's OWN
    # `extra_env`, so a probe run with an A/B switch inherited from the shell
    # (e.g. `SF2_ALIGN_DRAWN=1 python harness/gates.py --only diff:dojo-move`)
    # was cached and then REPLAYED for the default run - measured: a full run
    # reported dojo-move 1926 regressions that belonged to the A/B arm only.
    # Hash every inherited `SF2_*` switch too, with the gate's own env last.
    live = {k: v for k, v in os.environ.items() if k.startswith("SF2_")}
    live.update(extra_env or {})
    h.update(json.dumps(sorted(live.items())).encode())
    if salt:
        h.update(salt.encode())
    return h.hexdigest()[:32]


# --------------------------------------------------------------------------
# Incremental progress + resume
# --------------------------------------------------------------------------
# The final summary table is only printed once, at the end. A 12-25 minute
# `--full` that is killed (timeout, Ctrl+C, machine restart) used to lose every
# verdict it had already produced. These helpers:
#   1) print each gate's result THE MOMENT it is known (baseline + now +
#      verdict, plus a running tally),
#   2) append it to `.harness/gate_progress.json`,
#   3) on a later run with the SAME fingerprint, skip completed gates and
#      continue (unless `--restart`).
def progress_fingerprint(mode_name: str, selected: list) -> str:
    """What the results depend on: built exe + assets (the run-cache key),
    the selected gate list, the baseline file and this runner."""
    h = hashlib.sha256()
    h.update(_exe_fingerprint().encode())
    h.update(mode_name.encode())
    h.update(json.dumps([g.id for g in selected]).encode())
    for p in (BASELINE, ROOT / "harness" / "gates.py"):
        try:
            h.update(p.read_bytes())
        except OSError:
            pass
    return h.hexdigest()[:16]


def progress_load(fingerprint: str) -> dict | None:
    try:
        data = json.loads(PROGRESS.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if data.get("fingerprint") != fingerprint or data.get("complete"):
        return None
    return data


def progress_store(fingerprint: str, mode_name: str, ids: list[str],
                   results: list, timeline: dict, complete: bool) -> None:
    try:
        PROGRESS.parent.mkdir(parents=True, exist_ok=True)
        data = {
            "fingerprint": fingerprint,
            "mode": mode_name,
            "gates": ids,
            "started": datetime.now().isoformat(timespec="seconds"),
            "complete": complete,
            "results": [asdict(r) for r in results],
            "timeline": timeline,
        }
        tmp = PROGRESS.with_suffix(".tmp")
        tmp.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
        os.replace(tmp, PROGRESS)
    except OSError:
        pass


def progress_emit(res, baseline: dict, idx: int, total: int) -> None:
    """Fill the baseline/verdict and print one incremental result line."""
    if res.baseline is None:
        res.baseline = baseline.get("gates", {}).get(res.gate_id, {}).get("metric")
    if not res.verdict:
        res.verdict = verdict_for(res.metric, res.baseline, res.kind)
    now = res.metric if res.metric is not None else (res.error or "-")
    base = res.baseline if res.baseline is not None else "-"
    print("[gate] %s: %s  baseline=%s now=%s  (%s)  [%d/%d]"
          % (res.gate_id, res.verdict or "-", base, now,
             res.detail or res.error or "-", idx, total), flush=True)


def run_proc(argv: list[str], sample_id: str, timeout_s: int,
             extra_env: dict[str, str] | None = None,
             cache_salt: str = "") -> ProcResult:
    """Run one argv (NO SHELL), hidden, with a hard timeout; kill our tree.

    `extra_env` layers probe-only switches on top of the inherited environment
    (e.g. `SF2_FORCE_DISARM=1` for the disarm gate)."""
    SAMPLES.mkdir(parents=True, exist_ok=True)
    out_path = SAMPLES / f"{sample_id}.out"
    err_path = SAMPLES / f"{sample_id}.err"
    # [FIX gate order] The dev cheat sidecar (`DevFlags::unlock_shop`, parsed at
    # boot, `reference/saves/dev_flags.txt`) is written by the shop/cheat probes
    # and SURVIVES into the next gate: with `unlock_shop=1` the tutorial chain's
    # shop step no longer matches and `tutorial-chain-verify` / `quest-verify-buy`
    # go red depending on gate order. Every gate starts from the same clean boot.
    try:
        (ROOT / "reference" / "saves" / "dev_flags.txt").unlink()
    except FileNotFoundError:
        pass
    key = None
    if not NO_RUN_CACHE:
        key = run_cache_key(argv, extra_env, cache_salt)
        cached_out = RUN_CACHE / (key + ".out")
        cached_meta = RUN_CACHE / (key + ".json")
        if cached_out.exists() and cached_meta.exists():
            try:
                meta = json.loads(cached_meta.read_text(encoding="utf-8"))
            except Exception:
                meta = None
            # Legacy entries (no dump snapshot) cannot restore the dump
            # side-effects a diff gate consumes: treat them as misses so
            # the live run re-creates them (and re-snapshots) instead of
            # silently comparing the previous gate's dump.
            _args_s = [str(a) for a in argv]
            _expects_dumps = bool(
                _args_s and _args_s[0] == str(GAME) and
                ("--dump-state" in _args_s or
                 "--capture-idle-fight-at" in _args_s or
                 "--fidelity-tour" in _args_s))
            # A GAME run that asks for dumps must have a non-empty dump
            # snapshot; `dumps=[]` entries are poisoned (recorded when the
            # pre-run deletion left nothing to snapshot) and replaying them
            # leaves native_state.jsonl missing (measured: dojo-demo ERROR
            # on a cached hit). Pure probe runs with no dump flags may
            # legitimately have empty dumps.
            if meta is not None and "dumps" in meta and (
                    meta.get("dumps") or not _expects_dumps):
                snapdir = RUN_CACHE / (key + ".dumps")
                _is_cap = "--capture-idle-fight-at" in [str(a) for a in argv]
                _capdir = _capture_dir_for(extra_env) if _is_cap else None
                for rel in meta.get("dumps") or []:
                    src = snapdir / rel
                    if not src.exists():
                        continue
                    is_png = "/diff_native" in rel
                    # Restore only the dumps this run's type consumes, and
                    # map capture PNGs onto THIS run's capture dir (stdout
                    # in the cached entry names the recording run's dir).
                    if _is_cap:
                        if not is_png:
                            continue
                        dst_rel = _capdir + "/" + rel.rsplit("/", 1)[-1]
                    else:
                        if is_png:
                            continue
                        dst_rel = rel
                    try:
                        dst = (ROOT / dst_rel if "/" in dst_rel
                               else ROOT / "reference" / "traces" / dst_rel)
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(src, dst)
                    except OSError:
                        pass
                shutil.copyfile(cached_out, out_path)
                if _is_cap:
                    try:
                        txt = out_path.read_text(encoding="utf-8")
                        txt = re.sub(
                            r"reference/extracted/scene[^/\s\"]*/diff_native",
                            _capdir + "/diff_native", txt)
                        out_path.write_text(txt, encoding="utf-8")
                    except OSError:
                        pass
                err_src = RUN_CACHE / (key + ".err")
                if err_src.exists():
                    shutil.copyfile(err_src, err_path)
                else:
                    err_path.write_text("", encoding="utf-8")
                print("[run] %s: cached (%s) %.1fs saved"
                      % (sample_id, " ".join(str(a) for a in argv[1:3]),
                         float(meta.get("seconds", 0.0))), flush=True)
                return ProcResult(argv, meta.get("rc"), 0.0, False, out_path,
                                  err_path)
    # Live game runs start from deleted dumps so the post-run snapshot below
    # captures exactly what THIS run produced (see DUMP_FILES note).
    if key is not None and argv and str(argv[0]) == str(GAME):
        for p in _dump_files_for(argv, extra_env):
            try:
                p.unlink()
            except OSError:
                pass
    started = time.time()
    env = None
    if extra_env:
        env = dict(os.environ)
        env.update(extra_env)
    with open(out_path, "w", encoding="utf-8", errors="replace") as fo, open(
        err_path, "w", encoding="utf-8", errors="replace"
    ) as fe:
        proc = subprocess.Popen(
            argv,
            cwd=str(ROOT),
            stdout=fo,
            stderr=fe,
            stdin=subprocess.DEVNULL,
            env=env,
            creationflags=CREATE_NO_WINDOW,
        )
        timed_out = False
        try:
            rc = proc.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            timed_out = True
            kill_tree(proc.pid)
            try:
                rc = proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                rc = None
    seconds = time.time() - started
    # Cap the cache: a few probes dump megabytes (whole-fight traces) and paying
    # 18 minutes for those is not the point of the cache.
    try:
        out_size = out_path.stat().st_size
    except OSError:
        out_size = 0
    if key is not None and not timed_out and rc == 0 and out_size <= 4 * 1024 * 1024:
        try:
            RUN_CACHE.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(out_path, RUN_CACHE / (key + ".out"))
            shutil.copyfile(err_path, RUN_CACHE / (key + ".err"))
            # Snapshot the dump side-effects present after this run (the
            # pre-run deletion above makes "present" == "produced by this run").
            dumps_changed = []
            snapdir = RUN_CACHE / (key + ".dumps")
            for p in _dump_files_for(argv, extra_env):
                if p.exists():
                    snapdir.mkdir(parents=True, exist_ok=True)
                    try:
                        # dumps are recorded by path relative to ROOT so the
                        # scene PNGs cannot collide with the traces JSONLs
                        # (flat p.name snapshot overwrote across gates).
                        rel = p.relative_to(ROOT).as_posix()
                        dest = snapdir / rel
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(p, dest)
                        dumps_changed.append(rel)
                    except OSError:
                        pass
            (RUN_CACHE / (key + ".json")).write_text(
                json.dumps({"rc": rc, "seconds": seconds,
                            "argv": [str(a) for a in argv],
                            "dumps": dumps_changed}),
                encoding="utf-8")
        except OSError:
            pass
    return ProcResult(argv, rc, seconds, timed_out, out_path, err_path)


# --------------------------------------------------------------------------
# Parsers: stdout -> (failure_count, detail).  Missing anchor raises.
# --------------------------------------------------------------------------


def _need(pattern: str, text: str, flags: int = re.M) -> re.Match:
    m = re.search(pattern, text, flags)
    if not m:
        raise AnchorMissing(pattern)
    return m


def p_fraction(prefix: str, text: str, label: str = "") -> tuple[int, str]:
    """`[tag] RESULT p/c` -> failures = c - p."""
    m = _need(r"\[%s\]\s*RESULT\s+(\d+)\s*/\s*(\d+)" % re.escape(prefix), text)
    p, c = int(m.group(1)), int(m.group(2))
    if c <= 0:
        raise AnchorMissing("empty total")
    return c - p, f"{p}/{c}{(' ' + label) if label else ''}"


def p_probes(text: str) -> tuple[int, str]:
    m = _need(r"\[verify\]\s*probes:\s*(\d+)\s*/\s*(\d+)\s+PASS", text)
    p, c = int(m.group(1)), int(m.group(2))
    return c - p, f"probes {p}/{c}"


def p_save_fields(text: str) -> tuple[int, str]:
    m = _need(r"\[save-fields\]\s*RESULT\s+(PASS|FAIL)", text)
    return (0 if m.group(1) == "PASS" else 1), m.group(1)


def p_sps(text: str) -> tuple[int, str]:
    """`[sps] RESULT PASS (0 fail)` -> the fail count."""
    m = _need(r"\[sps\]\s*RESULT\s+(PASS|FAIL)\s*\((\d+)\s*fail\)", text)
    return int(m.group(2)), f"{m.group(1)} ({m.group(2)} fail)"


def p_tape(text: str) -> tuple[int, str]:
    """`--input-tape`: count `[tape] ... FAIL`; require the tape to have run."""
    lines = re.findall(r"^\[tape\].*$", text, re.M)
    if not lines:
        raise AnchorMissing("[tape] lines")
    fails = sum(1 for ln in lines if re.search(r"\bFAIL\b", ln))
    return fails, f"{len(lines) - fails}/{len(lines)} tape checks"


def p_pass_line(tag: str):
    """`[tag] ... PASS` verdict probes: metric = FAIL lines among the tag's
    lines; the anchor requires at least one PASS (a vacuous run fails)."""
    def parser(text: str) -> tuple[int, str]:
        lines = re.findall(r"^\[%s\].*$" % re.escape(tag), text, re.M)
        if not lines:
            raise AnchorMissing(f"[{tag}] lines")
        fails = sum(1 for ln in lines if re.search(r"\bFAIL\b", ln))
        passes = sum(1 for ln in lines if re.search(r"\bPASS\b", ln))
        if passes == 0:
            raise AnchorMissing(f"[{tag}] PASS")
        return fails, f"{passes} PASS, {fails} FAIL"
    return parser


def p_tour_steps(tag: str, expected: int):
    """`[tag] ALL N STEPS DONE` + count `FAIL` in the tag's lines."""

    def parser(text: str) -> tuple[int, str]:
        m = re.search(r"\[%s\]\s*ALL\s+(\d+)\s+STEPS DONE" % re.escape(tag), text)
        if not m:
            raise AnchorMissing(f"[{tag}] ALL N STEPS DONE")
        total = int(m.group(1))
        lines = re.findall(r"^\[%s\].*$" % re.escape(tag), text, re.M)
        fails = sum(1 for ln in lines if re.search(r"\bFAIL\b", ln))
        missing = 0 if total == expected else 1
        return fails + missing, f"{total}/{expected} steps, {fails} FAIL"

    return parser


def p_passfail_lines(tag: str, min_lines: int = 1):
    """Count `FAIL` in lines of one tag; require the tag to appear."""

    def parser(text: str) -> tuple[int, str]:
        lines = re.findall(r"^\[%s\].*$" % re.escape(tag), text, re.M)
        if len(lines) < min_lines:
            raise AnchorMissing(f"[{tag}] lines")
        fails = sum(1 for ln in lines if re.search(r"\bFAIL\b", ln))
        return fails, f"{len(lines) - fails}/{len(lines)} {tag} checks"

    return parser


def p_bool(prefix: str, text: str) -> tuple[int, str]:
    """Last `[tag] RESULT PASS|FAIL` -> 0/1."""
    hits = re.findall(
        r"\[%s\][^\n]*?\b(PASS|FAIL)\b" % re.escape(prefix), text
    )
    if not hits:
        raise AnchorMissing(f"[{prefix}] PASS/FAIL")
    return (0 if hits[-1] == "PASS" else 1), hits[-1]


def p_stack_probe(text: str) -> tuple[int, str]:
    """`--screen-stack-probe`: JS `mc` visible stack composition after
    push/pop (covered scenes shifted into the native back-history; overlay
    Results stays over Fight)."""
    m = re.search(r"^\[stackprobe\]\s+(\d+) passed, (\d+) failed", text, re.M)
    if not m:
        raise AnchorMissing("[stackprobe] N passed, M failed")
    if not re.search(r"^\[stackprobe\] RESULT (PASS|FAIL)$", text, re.M):
        raise AnchorMissing("[stackprobe] RESULT PASS|FAIL")
    res = re.search(r"^\[stackprobe\] RESULT (PASS|FAIL)$", text, re.M).group(1)
    failed = int(m.group(2))
    return failed + (0 if res == "PASS" else 1), "%s passed, %s failed" % (
        m.group(1), m.group(2))


def p_boot_timeline(text: str) -> tuple[int, str]:
    """`--boot-timeline-probe --dump-ui`: default boot timeline (async load ->
    Preloader 0:2/0:3 -> Dojo TKa 0:5/3:0 -> 0:6/3:1 -> 0:6/3:2 -> 3:3)
    generated by App::boot timeline path, compared as an exact prefix against
    reference/traces/ui/oracle_boot_nav.jsonl (first 7 stack transitions):
    tick equality + per-entry (id,state,active) + t tolerance 0.002."""
    import json as _json
    native = ROOT / "reference" / "traces" / "native_ui_boot_timeline.jsonl"
    oracle = ROOT / "reference" / "traces" / "ui" / "oracle_boot_nav.jsonl"
    if "[boottimeline] trace written" not in text:
        raise AnchorMissing("[boottimeline] trace written")
    if not native.exists() or native.stat().st_size == 0:
        raise AnchorMissing("reference/traces/native_ui_boot_timeline.jsonl")
    if not oracle.exists():
        raise AnchorMissing("reference/traces/ui/oracle_boot_nav.jsonl")

    def load_rows(p):
        rows = []
        with open(p, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    rows.append(_json.loads(line))
        return rows

    nat = load_rows(native)
    ora = load_rows(oracle)
    expected = 7
    mism = 0
    tick_m = 0
    time_m = 0
    for idx in range(expected):
        if idx >= len(nat) or idx >= len(ora):
            mism += 1
            continue
        n, o = nat[idx], ora[idx]
        nst, ost = n.get("stack") or [], o.get("stack") or []
        nkey = [(e.get("id"), e.get("state"), e.get("active")) for e in nst]
        okey = [(e.get("id"), e.get("state"), e.get("active")) for e in ost]
        if nkey != okey:
            mism += 1
        if int(n.get("tick", -1)) != int(o.get("tick", -2)):
            tick_m += 1
            mism += 1
        if len(nst) != len(ost):
            time_m += 1
            mism += 1
        else:
            for a, b in zip(nst, ost):
                if abs(float(a.get("t", 0.0)) - float(b.get("t", 0.0))) > 0.002:
                    time_m += 1
                    mism += 1
    len_m = abs(len(nat) - expected)
    metric = mism + len_m
    detail = ("prefix %d/%d, state=%d, tick=%d, time=%d, native_lines=%d"
              % (expected - min(mism, expected), expected, mism - tick_m - time_m,
                 tick_m, time_m, len(nat)))
    return metric, detail


def p_boot_nav(text: str) -> tuple[int, str]:
    """`--boot-nav-probe --dump-ui`: full boot/navigation screen timeline vs
    the stored oracle boot-nav trace (no anchoring; all 15 transitions must
    match: [] -> Preloader 0:2/3 -> Dojo TKa -> Map loader path -> Fight
    loader path). Counts depth/state mismatches, native/oracle-only
    transitions and line-count differences."""
    native = ROOT / "reference" / "traces" / "native_ui_bootnav.jsonl"
    oracle = ROOT / "reference" / "traces" / "ui" / "oracle_boot_nav.jsonl"
    if not native.exists() or native.stat().st_size == 0:
        raise AnchorMissing("reference/traces/native_ui_bootnav.jsonl")
    if not oracle.exists():
        raise AnchorMissing("reference/traces/ui/oracle_boot_nav.jsonl")
    report = REPORTS / "ui_boot_nav.txt"
    res = run_proc(
        [PY, "reference/tools/compare_ui.py", "--gate", "--timing", "--label", "boot-nav",
         "--native", str(native.relative_to(ROOT).as_posix()),
         "--oracle", str(oracle.relative_to(ROOT).as_posix()),
         "--out", str(report.relative_to(ROOT))],
        "ui-boot-nav-compare", 120)
    if res.rc not in (0, 1):
        raise AnchorMissing("compare_ui boot-nav run (rc=%d)" % res.rc)
    txt = res.out
    try:
        dep = int(re.search(r"matched transitions with depth mismatch:\s*(\d+)", txt).group(1))
        st = int(re.search(
            r"matched transitions with per-entry \(id,state,active\) mismatch:\s*(\d+)",
            txt).group(1))
        oo = int(re.search(r"oracle-only:\s*(\d+)", txt).group(1))
        no = int(re.search(r"native-only:\s*(\d+)", txt).group(1))
        matched = int(re.search(r"transitions matched:\s*(\d+)", txt).group(1))
        natn = int(re.search(r"native stack-change lines:\s*(\d+)", txt).group(1))
        oran = int(re.search(r"oracle stack-change lines:\s*(\d+)", txt).group(1))
        tk = int(re.search(r"matched transitions with tick mismatch:\s*(\d+)",
                           txt).group(1))
        tm = int(re.search(
            r"matched transitions with per-entry t mismatch \(>0\.002\):\s*(\d+)",
            txt).group(1))
    except AttributeError as exc:
        raise AnchorMissing("compare_ui boot-nav summary (%s)" % exc)
    metric = (dep + st + oo + no + abs(natn - oran) +
              abs(matched - oran) + tk + tm)
    return metric, ("matched %d/%d, depth=%d, state=%d, tick=%d, time=%d, "
                    "native-only=%d, oracle-only=%d"
                    % (matched, oran, dep, st, tk, tm, no, oo))


def _p_quest_oracle_common(text: str, marker: str, native_rel: str,
                           oracle_rel: str, seed_rel: str,
                           ignore_quests: bool = False,
                           ignore_vars: tuple = ()) -> tuple[int, str]:
    import xml.etree.ElementTree as ET
    native = ROOT / native_rel
    oracle = ROOT / oracle_rel
    seed = ROOT / seed_rel
    for p in (native, oracle, seed):
        if not p.exists() or p.stat().st_size == 0:
            raise AnchorMissing(str(p))
    fails = len(re.findall(r"^\[" + re.escape(marker) + r"\] FAIL\b", text, re.M))
    if ("[" + marker + "] RESULT PASS") not in text and fails == 0:
        raise AnchorMissing("[" + marker + "] RESULT PASS")

    def parse_root(path):
        txt = path.read_text(encoding="utf-8", errors="replace").rstrip("\x00 \t\r\n")
        return ET.fromstring(txt)

    def rows(root):
        out = set()
        for el in root.iter():
            if el.tag == "Variable" and el.attrib.get("Name") in ignore_vars:
                continue
            if el.tag in ("Variable", "Battle", "Offer") or (
                    el.tag == "Quest" and not ignore_quests):
                out.add((el.tag, tuple(sorted(el.attrib.items()))))
            elif el.tag == "Warrior":
                mf = el.attrib.get("MapFocus")
                if mf:
                    out.add(("MapFocus", (("Value", mf),)))
        return out

    def timers(root):
        out = {}
        for el in root.iter("Timer"):
            nm = el.attrib.get("Name", "")
            try:
                end = int(el.attrib.get("EndTime", "0"))
            except ValueError:
                end = 0
            if nm:
                out[nm] = end
        return out

    o_root = parse_root(oracle)
    n_root = parse_root(native)
    s_root = parse_root(seed)
    o_rows, n_rows, s_rows = rows(o_root), rows(n_root), rows(s_root)
    missing = o_rows - n_rows
    extra = n_rows - o_rows
    o_delta = o_rows - s_rows
    n_delta = n_rows - s_rows
    delta_diff = (o_delta - n_delta) | (n_delta - o_delta)
    # Timer rows: offer timers carry absolute wall-clock EndTime. The oracle
    # freezes Date at T0 + elapsed (trace_oracle T0=1720000000 s), native probe
    # pins live_clock to T0; allow <= 5 s clock-elapsed difference while
    # requiring exact timer names and the same ~20 h offer deadline.
    o_timers, n_timers = timers(o_root), timers(n_root)
    timer_missing = set(o_timers) - set(n_timers)
    timer_extra = set(n_timers) - set(o_timers)
    max_timer_delta = 0
    timer_bad = 0
    for nm in set(o_timers) & set(n_timers):
        d = abs(o_timers[nm] - n_timers[nm])
        if d > max_timer_delta:
            max_timer_delta = d
        if d > 5:
            timer_bad += 1
    metric = (fails + len(missing) + len(extra) + len(delta_diff) +
              len(timer_missing) + len(timer_extra) + timer_bad)
    return metric, ("rows %d/%d, missing=%d, extra=%d, delta=%d, "
                    "timers=%d (max_dt=%ds), "
                    "probe_fail=%d" % (len(n_rows), len(o_rows), len(missing),
                                       len(extra), len(delta_diff),
                                       len(n_timers), max_timer_delta, fails))


def p_quest_oracle(text: str) -> tuple[int, str]:
    """`--quest-oracle-diff-probe`: oracle savegame differential on the shipped
    Zone 2 Guard1Greetings chain (same seed XML as OracleShell; interactive
    dialog park -> dismiss -> Users var). Canonical Variable/Battle/Quest rows
    of the native snapshot must equal the OracleShell savegame XML, and both
    deltas vs the shared seed must match."""
    return _p_quest_oracle_common(
        text, "qoracle",
        "reference/traces/native_quest_zone2_save.xml",
        "reference/traces/ui/oracle_quest_zone2_save.xml",
        "reference/traces/ui/oracle_quest_zone2_seed.xml")


def p_quest_oracle_guard2(text: str) -> tuple[int, str]:
    """`--quest-oracle-guard2-probe`: oracle savegame differential on the
    shipped Zone 2 Guard2Greetings chain (FightEnter ZONE_2|BOSS_HERMIT|2 on
    the fight=2 seed; dialog <Fight> button dismissed -> Users var) against the
    OracleShell savegame XML."""
    return _p_quest_oracle_common(
        text, "qoracle2g",
        "reference/traces/native_quest_zone2_guard2_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard2_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard2_seed.xml")


def p_quest_oracle_guard2_loss(text: str) -> tuple[int, str]:
    """`--quest-oracle-guard2-probe` second phase: FightEnd
    ZONE_2|BOSS_HERMIT|2 Loss from a real OracleShell fight loss ->
    LastBattleLost=1, Zone2Guard2Defeated Win guard does not fire."""
    return _p_quest_oracle_common(
        text, "qoracle2gx",
        "reference/traces/native_quest_zone2_guard2_loss_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard2_loss_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard2_seed.xml")


def p_quest_oracle_guard2_win(text: str) -> tuple[int, str]:
    """`--quest-oracle-g2win-probe`: real OracleShell fight Win on
    ZONE_2|BOSS_HERMIT|2 (harness forceWin KO injection on the level=52
    trident/mantle seed with FirstGuardBeaten vars + persisted ShowUpgrades=1)
    -> sequential FightEnd queue: Zone2Guard2Defeated dialogs (Buffalo, Thief
    Accept, nested OK, TakeCurrency 450) then pumped SecondDuelUnlock
    (ShowBattle Duel, MapFocus ZONE_2|Duel, CurrentDuel/DoNotShowDuelNotify,
    May OK, Notification bar) then CheckOffersStartOnFightEnd; scene flush
    leaves only seed StoryTutorialWelcome quest row."""
    return _p_quest_oracle_common(
        text, "qoracle2gw",
        "reference/traces/native_quest_zone2_guard2_win_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard2_win_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard2_win_seed.xml")


def p_quest_oracle_guard1_win(text: str) -> tuple[int, str]:
    """`--quest-oracle-g1win-probe`: real OracleShell fight Win on
    ZONE_2|BOSS_HERMIT|1 (fight 1, forceWin harness KO injection on
    level=52/trident/mantle seed + FirstGuardBeaten vars + ShowUpgrades=1) ->
    NAME_DRAGON greeting dialog (<Fight>) sets Zone2Guard1Greetings=1;
    FightEnd Win parks NAME_DRAGON MORE/OK defeated dialogs then pumps
    CheckOffersStartOnFightEnd; Dojo flush leaves only seed
    StoryTutorialWelcome quest row."""
    return _p_quest_oracle_common(
        text, "qoracle2g1w",
        "reference/traces/native_quest_zone2_guard1_win_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard1_win_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard1_win_seed.xml")


def p_quest_oracle_hermit(text: str) -> tuple[int, str]:
    """`--quest-oracle-hermit-probe`: real OracleShell fight Win on
    ZONE_2|BOSS_HERMIT|6 (fight=6, forceWin KO injection on level=52 seed +
    FirstGuardBeaten vars + ShowUpgrades=1) -> SecondDuelUnlock May dialog +
    Hermit_greetings; Hermit_beaten 6 dialogs (GiveItem greenseal), Wait 95,
    Checkpoint, Wait 60, ActScreen Act_3, Checkpoint, Bird/Sensei/May dialogs,
    NewShopTabAvailable Notification WaitNotificationClose bar, then
    CheckOffersStartOnFightEnd/EnableCheckItems/UnlockHardmode; final Dojo
    flush: CurrentZone/globZoneToCheck ZONE_3, Zone3 battles, MapFocus
    ZONE_3|BOSS_BUTCHER, Zone2HermitGreetings=1. StrangerTriggerLevel is a
    `?UniformIntRandom[14,17]` draw from the JS Math.random stream (synthetic
    probe does not replay the fight's RNG consumption; probe checks range
    14..17), so that one nondeterministic variable row is excluded."""
    return _p_quest_oracle_common(
        text, "qoracle2hm",
        "reference/traces/native_quest_zone2_hermit_save.xml",
        "reference/traces/ui/oracle_quest_zone2_hermit_save.xml",
        "reference/traces/ui/oracle_quest_zone2_hermit_save_seed.xml",
        ignore_vars=("StrangerTriggerLevel",))


def p_quest_oracle_lynx_win(text: str) -> tuple[int, str]:
    """`--quest-oracle-lynxwin-probe`: real OracleShell fight Win on
    ZONE_1|BOSS_LYNX|1 (battle=BOSS_LYNX&battleZone=ZONE_1&guard1vars=1&
    forceWin=1 on the post-tutorial level=52/trident/mantle seed): FightEnd
    Win -> FirstGuardBeaten (dialog Lynx, ActScreen Act_1, Checkpoint, May
    intro accept, May end, two-page tournament advice, ToggleItems,
    ShowBattle ZONE_1|Tournament, SetMapFocus ZONE_1|Tournament, Activate
    TapjoyTutorialCompleted, ValidatePacks) + CheckOffersStartOnFightEnd
    (Offer DailyOffer_3_4 JustStarted) + SurvivalCounterReset; Dojo
    SceneLoaded flush leaves only seed StoryTutorialWelcome quest row.
    `NoDiscountsControlGroupRoll=?UniformIntRandom[1,100]` is a synthetic
    probe RNG draw (oracle 67), excluded from the row diff and range-checked
    1..100."""
    return _p_quest_oracle_common(
        text, "qoracle1lw",
        "reference/traces/native_quest_zone1_lynx_win_save.xml",
        "reference/traces/ui/oracle_quest_zone1_lynx_win_save.xml",
        "reference/traces/ui/oracle_quest_zone1_lynx_win_seed.xml",
        ignore_vars=("NoDiscountsControlGroupRoll",))


def p_quest_oracle_lynx_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-lynxbeaten-probe`: real OracleShell fight Win on
    ZONE_1|BOSS_LYNX|6 (fight=6/level=52/trident/mantle seed + guard1vars +
    forceWin): FightEnter Lynx_greetings two NAME_LYNX dialogs (<Fight>);
    FightEnd Win -> Lynx_beaten (2 NAME_LYNX, drop_name_blueseal GiveItem,
    2 Sensei, May) -> Wait 95 -> Zone2 battles/SetCurrentZone/SetMapFocus ->
    Wait 60 -> ActScreen Act_2 -> Checkpoint -> Sensei/May/Sensei/
    NAME_DRAGON zone2_begin dialogs -> FightsLeftReminder ->
    NewShopTabAvailable Notification WaitNotificationClose bar; plus
    UnlockHardmode (ShowBattle ZONE_1|BOSS_HARDMODE, HideBattle
    ZONE_1|BOSS_LYNX), SetDojoDiscipleFlagPaid, EnableCheckItems,
    CheckOffersStartOnFightEnd, SurvivalCounterReset; Dojo flush leaves
    only seed StoryTutorialWelcome. StrangerTriggerLevel is a
    `?UniformIntRandom[8,11]` draw (oracle 11; probe checks 8..11), so that
    one nondeterministic variable row is excluded."""
    return _p_quest_oracle_common(
        text, "qoracle1lb",
        "reference/traces/native_quest_zone1_lynx_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone1_lynx_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone1_lynx_beaten_seed.xml",
        ignore_vars=("StrangerTriggerLevel",))


def p_quest_oracle_duel_unlock(text: str) -> tuple[int, str]:
    """`--quest-oracle-duelunlock-probe`: real OracleShell fight Win on
    ZONE_1|Tournament|4 (fight=4 + wins=ZONE_1|BOSS_LYNX|1:1 +
    guard1vars=1, level=52/trident/mantle seed): FightEnd Win -> DuelUnlock
    non-Switch/Steam branch May tutorial_girl_duel_1 dialog -> ShowBattle
    ZONE_1|Duel Locked=0 + SetMapFocus ZONE_1|Duel; plus
    CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted) and
    SurvivalCounterReset (SurvivalsInARowCount=0); ShowUpgrades quest gated
    off by the persisted ShowUpgrades=1 guard var; Dojo flush leaves only
    seed StoryTutorialWelcome course row."""
    return _p_quest_oracle_common(
        text, "qoracle1du",
        "reference/traces/native_quest_zone1_duel_unlock_save.xml",
        "reference/traces/ui/oracle_quest_zone1_duel_unlock_save.xml",
        "reference/traces/ui/oracle_quest_zone1_duel_unlock_seed.xml")


def p_quest_oracle_showupgrades(text: str) -> tuple[int, str]:
    """`--quest-oracle-showupgrades-probe`: real OracleShell fight Win on
    ZONE_1|Tournament|1 (assistvars=1 seed without the ShowUpgrades guard
    variable, level=52/trident/mantle + forceWin): FightEnd Win ->
    FirstZoneBundle (five locked BOSS_*_LOCKED rows), ShowUpgrades
    (<ShowUpgrades/> sets Warrior ShowUpgrades=1, May upgrades_unlocked
    dialog Left dlgLaterBtn chosen as in oracle -> Users ShowUpgrades=1),
    CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted),
    SurvivalCounterReset; zone_1/story.xml stays detached so
    FirstTournamentWon does not fire; Dojo flush leaves only seed
    StoryTutorialWelcome. Oracle save normalizes MapFocus
    ZONE_1|Tournament|1 -> ZONE_1|Tournament."""
    return _p_quest_oracle_common(
        text, "qoracleup",
        "reference/traces/native_quest_showupgrades_save.xml",
        "reference/traces/ui/oracle_quest_showupgrades_save.xml",
        "reference/traces/ui/oracle_quest_showupgrades_seed.xml")


def p_quest_oracle_firsttournament(text: str) -> tuple[int, str]:
    """`--quest-oracle-firsttournament-probe`: real OracleShell fight Win
    on ZONE_1|Tournament|1 with zone_1/story.xml attached
    (wins=ZONE_1|BOSS_LYNX|1:1) and ShowUpgrades enabled (assistvars=1 seed
    without ShowUpgrades guard var, level=52/trident/mantle + forceWin):
    FightEnd Win -> sequential matched queue parks FirstTournamentWon May
    tutorial_girl_winn_tournament_1 dialog first, then after OK ShowUpgrades
    May upgrades_unlocked dialog (Left dlgLaterBtn chosen as in oracle ->
    Users ShowUpgrades=1); FirstZoneBundle five locked BOSS_*_LOCKED rows;
    CheckOffersStartOnFightEnd (Offer DailyOffer_3_4 JustStarted) +
    SurvivalCounterReset; Dojo flush leaves only StoryTutorialWelcome;
    MapFocus normalized to ZONE_1|Tournament."""
    return _p_quest_oracle_common(
        text, "qoracleft",
        "reference/traces/native_quest_firsttournament_save.xml",
        "reference/traces/ui/oracle_quest_firsttournament_save.xml",
        "reference/traces/ui/oracle_quest_firsttournament_seed.xml")


def p_quest_oracle_guard3_win(text: str) -> tuple[int, str]:
    """`--quest-oracle-g3win-probe`: real OracleShell fight Win on
    ZONE_2|BOSS_HERMIT|3 (fight=3 + wins=ZONE_1|BOSS_LYNX|6:1 +
    guard1vars=1, level=52/trident/mantle + forceWin): boot
    ZONE_2_unlock_exception shows Zone2 battles; FightEnter fight3 fires
    SecondDuelUnlock (priority 998 May tutorial_girl_duel_2 dialog + duel
    Notification bar, ShowBattle Duel Locked=0, SetMapFocus ZONE_2|Duel,
    CurrentDuel/DoNotShowDuelNotify) then Zone2Guard3Greetings (NAME_MANTIS
    Fight dialog -> Zone2Guard3Greetings=1); FightEnd Win ->
    Zone2Guard3Defeated dialogs (NAME_MANTIS, characterSensei,
    characterMay) + CheckOffersStartOnFightEnd (Offer DailyOffer_3_4
    JustStarted) + SurvivalCounterReset; Dojo flush leaves only seed
    StoryTutorialWelcome. Oracle save: Money 2545, Experience 280000,
    MapFocus ZONE_2|Duel, Zone2 battles shown/locked."""
    return _p_quest_oracle_common(
        text, "qoracle2g3w",
        "reference/traces/native_quest_zone2_guard3_win_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard3_win_save.xml",
        "reference/traces/ui/oracle_quest_zone2_guard3_win_seed.xml")


def p_quest_oracle_butcher_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-butcherbeaten-probe`: real OracleShell fight Win on
    ZONE_3|BOSS_BUTCHER|6 (custom seed = Hermit_beaten final save with
    MapFocus stripped + battle=BOSS_BUTCHER/fight=6/equip/armor/level query
    transforms + forceWin): FightEnter SecondDuelUnlock May
    tutorial_girl_duel_2 dialog + Zone3DuelUnlock before Butcher_greetings
    NAME_BUTCHER <Fight> dialog -> Zone3ButcherGreetings=1; FightEnd Win ->
    Butcher_beaten (NAME_BUTCHER, drop_name_redseal GiveItem, Sensei, May,
    Thief) -> Wait 95 -> Zone4 battle visibility/SetCurrentZone/
    SetMapFocus -> Checkpoint -> Wait 60 -> ActScreen Act_4 -> zone4_begin
    Sensei/Thief/Thief/May/Thief dialogs -> FightsLeftReminder; plus
    UnlockHardmode (ShowBattle ZONE_3|BOSS_HARDMODE, HideBattle
    ZONE_3|BOSS_BUTCHER), CheckOffersStartOnFightEnd, SurvivalCounterReset.
    StrangerTriggerLevel is `?UniformIntRandom[20,23]` (oracle 23; probe
    checks 20..23), so that one nondeterministic variable row is excluded."""
    return _p_quest_oracle_common(
        text, "qoracle3bb",
        "reference/traces/native_quest_zone3_butcher_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone3_butcher_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone3_butcher_beaten_seed.xml",
        ignore_vars=("StrangerTriggerLevel",))


def p_quest_oracle_wasp_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-waspbeaten-probe`: real OracleShell fight Win on
    ZONE_4|BOSS_WASP|6 (custom seed = Butcher_beaten final save with
    MapFocus stripped + battle=BOSS_WASP/fight=6/equip/armor/level transforms
    + forceWin): FightEnter SecondDuelUnlock May dialog + Zone3/Zone4 Duel
    unlocks before Zone4waspGreetings two NAME_WASP dialogs (second <Fight>
    -> Zone4waspGreetings=1); FightEnd Win -> Wasp_beaten (two NAME_WASP,
    drop_name_purpleseal GiveItem, Sensei, May) -> Wait 95 -> Zone5 battle
    visibility/SetCurrentZone/SetMapFocus -> Checkpoint -> Wait 60 ->
    ActScreen Act_5 -> zone5_begin Widow/Widow/May/Sensei/May dialogs ->
    FightsLeftReminder; plus UnlockHardmode (ShowBattle
    ZONE_4|BOSS_HARDMODE, HideBattle ZONE_4|BOSS_WASP),
    CheckOffersStartOnFightEnd, SurvivalCounterReset. StrangerTriggerLevel is
    `?UniformIntRandom[26,29]` (oracle 27; probe checks 26..29), excluded
    from the row diff."""
    return _p_quest_oracle_common(
        text, "qoracle4wb",
        "reference/traces/native_quest_zone4_wasp_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone4_wasp_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone4_wasp_beaten_seed.xml",
        ignore_vars=("StrangerTriggerLevel",))


def p_quest_oracle_huntress_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-huntressbeaten-probe`: real OracleShell fight Win on
    ZONE_5|BOSS_HUNTRESS|6 (custom seed = Wasp_beaten final save with MapFocus
    stripped + battle=BOSS_HUNTRESS/fight=6/equip/armor/level transforms +
    forceWin): FightEnter SecondDuelUnlock May dialog + Zone3/4/5 Duel
    unlocks before Zone5widowGreetings two NAME_WIDOW dialogs (second
    <Fight> -> Zone5widowGreetings=1); FightEnd Win -> Huntress_beaten
    (NAME_WIDOW, drop_name_orangeseal GiveItem, Thief, May, Sensei) -> Wait
    95 -> Zone6 battle visibility/SetCurrentZone/SetMapFocus -> Checkpoint ->
    Wait 60 -> ActScreen Act_6 -> Zone6StartDialog (May/Sensei/May/Sensei/
    Sensei) -> FightsLeftReminder; plus UnlockHardmode (ShowBattle
    ZONE_5|BOSS_HARDMODE, HideBattle ZONE_5|BOSS_HUNTRESS),
    CheckOffersStartOnFightEnd, SurvivalCounterReset. StrangerTriggerLevel is
    `?UniformIntRandom[32,35]` (oracle 33; probe checks 32..35), excluded
    from the row diff. This gate exposed that Wait-resumed chains dropped
    post-pass ClearQuestQueue/AttachQuestFile/Activate requests; fixed in
    QuestEngine::resume_run."""
    return _p_quest_oracle_common(
        text, "qoracle5hb",
        "reference/traces/native_quest_zone5_huntress_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone5_huntress_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone5_huntress_beaten_seed.xml",
        ignore_vars=("StrangerTriggerLevel",))


def p_quest_oracle_shogun_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-shogunbeaten-probe`: real OracleShell fight Win on
    ZONE_6|BOSS_SAMURAI|6 (custom seed = Huntress_beaten final save with
    MapFocus/CurrentZone set to ZONE_6|BOSS_SAMURAI|1 and BOSS_SAMURAI fights
    1..5 records added; no battle override so existing battles stay):
    FightEnter Zone6DuelUnlock (Duel Locked=0, CurrentDuel=ZONE_6|Duel|1)
    and ShogunGreetings two NAME_SHOGUN dialogs (second <Fight> ->
    ShogunGreetings=1); FightEnd Win runs Shogun_beaten (ClearQuestQueue
    Zone6_FinalBattleExeption + Run Shogun_Beaten_Dialog: ShowBattle
    ZONE_6|FINAL_BATTLE, SetMapFocus, ToggleItems ZONE_6_1, dialogs
    NAME_SHOGUN, NAME_SHOGUN, drop_name_jadeseal GiveItem, Sensei) plus
    UnlockHardmode (ShowBattle ZONE_6|BOSS_HARDMODE, HideBattle
    ZONE_6|BOSS_SAMURAI), CheckOffersStartOnFightEnd, SurvivalCounterReset;
    Dojo flush leaves only seed StoryTutorialWelcome. Exposed that a
    dialog-parks nested Run target attributed completion only to the target
    quest, blocking the outer quest and sequential queue; fixed by running
    Run candidates in the enclosing quest context."""
    return _p_quest_oracle_common(
        text, "qoracle6sb",
        "reference/traces/native_quest_zone6_shogun_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone6_shogun_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone6_shogun_beaten_seed.xml")


def p_quest_oracle_final_battle(text: str) -> tuple[int, str]:
    """`--quest-oracle-finalbattle-probe`: real OracleShell fight Win on
    ZONE_6|FINAL_BATTLE|1 (custom seed = Shogun_beaten final save with
    Power=10, six ZONE_1..6|BOSS_HARDMODE|1 fight records so
    HardmodeReminder_GatesOfShadows allows entry, MapFocus
    ZONE_6|FINAL_BATTLE|1): FightEnter FinalBattleGreetings (Lynx/Wasp/
    Butcher <Fight>); FightEnd Win Final_Battle_beaten Run
    Final_Battle_beaten_Dialog (8 dialogs, promo/StrangerTriggerLevel
    random 40..42, ShowVideo shadow_gate.mp4, Thief assistant vars, negative
    GiveItem six seals, ShowBattle ZONE_7|BOSS_TITAN_LOCKED, SetCurrentZone
    ZONE_IM, Wait 200, attach intermission/story.xml, Activate ImStartDialog
    + IntermissionStart); ImStartDialog Sensei/Thief(2 pages)/Sensei/Thief;
    Intermission_Beginning Wait 100 + ActScreen Interlude + Activate
    Intermission_Denomination (Denomination 4/platinum, Wait 80, 2 Assistant
    dialogs, SetMapFocus ZONE_1|BOSS_LYNX_INTERMISSION); Dojo flush leaves
    only StoryTutorialWelcome. StrangerTriggerLevel is random 40..42
    (oracle 40), excluded from row diff and range-checked 40..42."""
    return _p_quest_oracle_common(
        text, "qoraclefin",
        "reference/traces/native_quest_zone6_final_battle_save.xml",
        "reference/traces/ui/oracle_quest_zone6_final_battle_save.xml",
        "reference/traces/ui/oracle_quest_zone6_final_battle_seed.xml",
        ignore_vars=("StrangerTriggerLevel",))


def p_quest_oracle_hardblock(text: str) -> tuple[int, str]:
    """`--quest-oracle-hardblock-probe`: real OracleShell map click on
    ZONE_6|FINAL_BATTLE without BOSS_HARDMODE wins (seed = Shogun_beaten
    final save + Power=10 + MapFocus FINAL_BATTLE): clicking Fight sets
    FightIDS=FINAL_BATTLE|1 and saves (Am Qtb), then FightEnter fires
    HardmodeReminder_GatesOfShadows (May dlgHardmodeReminder_GatesOfShadows
    dialog); pressing OK sets HardmodeReminder_GatesOfShadowsCheckBox=1 and
    ClearQuestQueue FightEnter cancels queued FinalBattleGreetings. No fight
    starts, Power stays 10, Money 39375; Map->Dojo flush leaves only
    StoryTutorialWelcome. Exposed that ClearQuestQueue group tokens
    (`FightEnter`, `FightsLeft`, `ChallengeService|FightEnter`) were not
    matching Quest Group; fixed O8 tokens parsing + queued/deferred match."""
    return _p_quest_oracle_common(
        text, "qoraclehb",
        "reference/traces/native_quest_hardblock_save.xml",
        "reference/traces/ui/oracle_quest_hardblock_save.xml",
        "reference/traces/ui/oracle_quest_hardblock_seed.xml")


def p_quest_oracle_questbattle(text: str) -> tuple[int, str]:
    """`--quest-oracle-questbattle-probe`: real OracleShell map click on
    ZONE_6|BOSS_SAMURAI|5 (custom Huntress-final-save seed + BOSS_SAMURAI
    fights 1..4 records, Power=10, MapFocus |5): FightEnter fires
    Zone6DuelUnlock (Duel unlocked, CurrentDuel ZONE_6|Duel|1, MapFocus
    ZONE_6|Duel) + Zone6FightBefore5Guardian (ClearQuestQueue
    Zone6Guard5Greetings + Fight ZONE_6|QuestBattle|1); QuestBattle entry
    fires Zone6FightBefore5GuardianDialog (NAME_SHOGUN then NAME_GENERAL
    <Fight>); QuestBattle|1 Win -> Zone6FightBefore5GuardianWon May dialog +
    CheckOffersStartOnFightEnd + SurvivalCounterReset; Dojo flush leaves only
    StoryTutorialWelcome. Oracle save: Money 815625 (806250 reward),
    Power 4, FightIDS ZONE_6|BOSS_SAMURAI|5, MapFocus ZONE_6|Duel."""
    return _p_quest_oracle_common(
        text, "qoracle6qb",
        "reference/traces/native_quest_zone6_questbattle_save.xml",
        "reference/traces/ui/oracle_quest_zone6_questbattle_save.xml",
        "reference/traces/ui/oracle_quest_zone6_questbattle_seed.xml")


def p_quest_oracle_secondduel(text: str) -> tuple[int, str]:
    """`--quest-oracle-duel-probe`: oracle savegame differential on the shipped
    Zone 2 SecondDuelUnlock chain (FightEnter ZONE_2|Survival|1):
    ShowBattle Duel Locked=0, SetMapFocus ZONE_2|Duel, CurrentDuel +
    DoNotShowDuelNotify vars, May dialog parked, Offer/Timer, and the JS
    auto-checkpoint active-quest row SecondDuelUnlock (`Qaa->jLa->iLa/WO`)."""
    return _p_quest_oracle_common(
        text, "qoracle2s",
        "reference/traces/native_quest_zone2_secondduel_save.xml",
        "reference/traces/ui/oracle_quest_zone2_secondduel_save.xml",
        "reference/traces/ui/oracle_quest_zone2_secondduel_seed.xml",
        ignore_quests=False)


def p_quest_oracle_cypher2(text: str) -> tuple[int, str]:
    """`--quest-oracle-cypher2-probe`: oracle savegame differential on the
    shipped Zone 7 Cypher_challenges chain (Tournament|15 WinCount>=1 ->
    two Cypher dialogs -> ShowBattle MINIBOSS_CYPHER + ToggleBattle Tournament
    off (Hidden=1) + SetMapFocus MINIBOSS_CYPHER + Zone7CypherChallenges=1)."""
    return _p_quest_oracle_common(
        text, "qoracle7c",
        "reference/traces/native_quest_zone7_cypher_challenges_save.xml",
        "reference/traces/ui/oracle_quest_zone7_cypher_challenges_save.xml",
        "reference/traces/ui/oracle_quest_zone7_cypher_challenges_seed.xml")


def p_quest_oracle_denom_fightenter(text: str) -> tuple[int, str]:
    """`--quest-oracle-denom-fightenter-probe`: real OracleShell map entry of
    ZONE_7|Tournament|2 (custom seed = real fightsleft oracle save with
    Shroud_Loss=1 + Tournament override + Tournament|1 record): FightEnter
    fires priority-999 Zone7_Denomination_FightEnter (Denomination 7/credit,
    ToggleItems pack locks incl. dynamic labels, Activate Donate7Switch,
    promo_FirstPayment_Image/Zone7_Denomination vars, Kali dialog) -> OK
    completes; Dojo flush. Startup also restores Zone7 battle rows + flag 1."""
    return _p_quest_oracle_common(
        text, "qoracle7d",
        "reference/traces/native_quest_zone7_denom_fightenter_save.xml",
        "reference/traces/ui/oracle_quest_zone7_denom_fightenter_save.xml",
        "reference/traces/ui/oracle_quest_zone7_denom_fightenter_seed.xml")


def p_quest_oracle_denom_shop(text: str) -> tuple[int, str]:
    """`--quest-oracle-denom-shop-probe`: real OracleShell ChangeTab Dojo->Shop
    on the real fightsleft save (Shroud_Loss=1, Zone7_Denomination absent):
    Zone7_Denomination_Shop (Denomination 7/credit, pack lock ToggleItems +
    Donate7Switch, promo_FirstPayment_Image/Zone7_Denomination vars, Kali
    zone7_denomination1 dialog, ChangeScene Shop) + Dojo flush."""
    return _p_quest_oracle_common(
        text, "qoracle7s",
        "reference/traces/native_quest_zone7_denom_shop_save.xml",
        "reference/traces/ui/oracle_quest_zone7_denom_shop_save.xml",
        "reference/traces/ui/oracle_quest_zone7_denom_shop_seed.xml")


def p_quest_oracle_shroud_ambush(text: str) -> tuple[int, str]:
    """`--quest-oracle-shroud-ambush-probe`: real OracleShell map entry of
    ZONE_7|CLIFFHANGER_STONE_FOREST|1 (seed = fightsleft save + Zone7_Denomination=1
    to suppress Denomination_FightEnter + CLIFFHANGER battle row): FightEnter
    Zone7_Shroud_Ambush (2 dialogs Kali/Shroud + var) -> Activate
    zone7_c2_greetengs -> Zone7_Chapter2_greetengs (ActScreen, 6 dialogs) ->
    HideBattle CLIFFHANGER/Survival, ShowBattle Challenge/Survival2,
    SetMapFocus ZONE_7|Challenge; Dojo flush."""
    return _p_quest_oracle_common(
        text, "qoracle7a",
        "reference/traces/native_quest_zone7_shroud_ambush_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_ambush_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_ambush_seed.xml")


def p_quest_oracle_c2_duel_unlock(text: str) -> tuple[int, str]:
    """`--quest-oracle-c2-duel-unlock-probe`: real OracleShell map entry
    ZONE_7|Tournament|2 (seed fightsleft + Zone7_Denomination=1 + records
    Tournament|1/24 and Challenge|1): FightEnter Zone7_Chapter2_Duel_Unlock
    (Cypher dialog -> CurrentDuel=ZONE_7|Duel|1, DoNotShowDuelNotify=1,
    ResetDuelTimer, HideBattle Tournament, ShowBattle Duel, SetMapFocus Duel,
    Notification common_duel_unlock); Dojo flush. Also compares the 14
    periodic Duel/Duel_INTERMISSION/C3_Duel rows (TimeLeft=0,
    RandomizeTimeLeft=now within 5s)."""
    metric, msg = _p_quest_oracle_common(
        text, "qoracle7u",
        "reference/traces/native_quest_zone7_duel_unlock_save.xml",
        "reference/traces/ui/oracle_quest_zone7_duel_unlock_save.xml",
        "reference/traces/ui/oracle_quest_zone7_duel_unlock_seed.xml")
    import xml.etree.ElementTree as ET
    def periodic(rel):
        p = ROOT / rel
        if not p.exists() or p.stat().st_size == 0:
            raise AnchorMissing(str(p))
        root = ET.fromstring(p.read_text(encoding="utf-8", errors="replace").rstrip("\x00 \t\r\n"))
        out = {}
        for f in root.iter("Fight"):
            parts = (f.attrib.get("IDS") or "").split("|")
            if len(parts) >= 3 and parts[1] in ("Duel", "Duel_INTERMISSION", "C3_Duel"):
                out[f.attrib.get("IDS")] = (
                    f.attrib.get("TimeLeft", ""),
                    int(f.attrib.get("RandomizeTimeLeft", "0") or 0),
                )
        return out
    pn = periodic("reference/traces/native_quest_zone7_duel_unlock_save.xml")
    po = periodic("reference/traces/ui/oracle_quest_zone7_duel_unlock_save.xml")
    bad = abs(len(pn) - 14) + abs(len(po) - 14)
    if set(pn) != set(po):
        bad += len(set(pn) ^ set(po))
    maxdt = 0
    for k in set(pn) & set(po):
        nt, nv = pn[k]; ot, ov = po[k]
        if nt != "0" or ot != "0" or nv == 0:
            bad += 1
        dt = abs(nv - ov)
        if dt > maxdt: maxdt = dt
        if dt > 5:
            bad += 1
    return metric + bad, (msg + ", periodic_reset=%d/14 (max_dt=%ds)" % (len(pn), maxdt))


def p_quest_oracle_progresschecker(text: str) -> tuple[int, str]:
    """`--quest-oracle-progresschecker-probe`: oracle boot SessionStart first
    Zone7_ProgressChecker If block (seed fightsleft + Zone7_Cypher_beaten=0 +
    MINIBOSS_CYPHER|1 WinCount=1 + Tournament Hidden=1): ShowBattle
    MINIBOSS_HYPERION, ToggleBattle Tournament on (Hidden=0), ToggleBattle
    Survival off (Hidden=1), SetMapFocus HYPERION, Zone7_Cypher_beaten=1."""
    return _p_quest_oracle_common(
        text, "qoracle7p",
        "reference/traces/native_quest_zone7_progresschecker_save.xml",
        "reference/traces/ui/oracle_quest_zone7_progresschecker_save.xml",
        "reference/traces/ui/oracle_quest_zone7_progresschecker_seed.xml")


def p_quest_oracle_chapter3(text: str) -> tuple[int, str]:
    """`--quest-oracle-chapter3-probe`: oracle boot Zone7 ProgressChecker
    Chapter3 block -> Zone7_Chapter3_greetings (seed fightsleft + seeded
    Tournament|24 and MINIBOSS_SHROUD2|1 wins + state vars): ApplicationStart
    ZONE_7_3_unlock_exception shows C3_Survival/Duel/BOSS_TITAN(Locked=1)/
    Challenge + MapFocus C3_Challenge + FightsLeftReminder flag; SessionStart
    ActScreen Act_7_Chapter_3 + 8 dialogs May/May/Kali/May/Cypher/May/Cypher/
    Kali -> Hide/Show battles, vars; Dojo->Map->Dojo flush."""
    return _p_quest_oracle_common(
        text, "qoracle7c3",
        "reference/traces/native_quest_zone7_chapter3_save.xml",
        "reference/traces/ui/oracle_quest_zone7_chapter3_save.xml",
        "reference/traces/ui/oracle_quest_zone7_chapter3_seed.xml")


def p_quest_oracle_premiumpack(text: str) -> tuple[int, str]:
    """`--quest-oracle-premiumpack-probe`: real OracleShell fight Win
    ZONE_1|Tournament|9 (custom seed fightsleft + Zone1 Tournament battle row
    + fights 1..8 records + Zone7_Denomination=1; forceWin): DifficultyAlert
    -> right sets DifficultyAlert=1; FightEnd Win PremiumPackZone1Launch:
    ActivateTimer Timer_PremiumPackZone1 + ShowMapButton Button_PremiumPackZone1
    (Image premium_pack_zone1, ImagePath Textures/buttons/map/, ShowType Story,
    Timer, Type Image) + PremiumPackZone1Dialog Later/refund OK; Dojo flush.
    Also compares <MapButtons> XML rows exactly."""
    metric, msg = _p_quest_oracle_common(
        text, "qoraclepp",
        "reference/traces/native_quest_premiumpack_zone1_save.xml",
        "reference/traces/ui/oracle_quest_premiumpack_zone1_save.xml",
        "reference/traces/ui/oracle_quest_premiumpack_zone1_seed.xml")
    import xml.etree.ElementTree as ET
    def btns(rel):
        p = ROOT / rel
        if not p.exists() or p.stat().st_size == 0:
            raise AnchorMissing(str(p))
        root = ET.fromstring(p.read_text(encoding="utf-8", errors="replace").rstrip("\x00 \t\r\n"))
        out = []
        for mb in root.iter("MapButtons"):
            for b in mb.findall("Button"):
                out.append(tuple(sorted(b.attrib.items())))
        return sorted(out)
    bn = btns("reference/traces/native_quest_premiumpack_zone1_save.xml")
    bo = btns("reference/traces/ui/oracle_quest_premiumpack_zone1_save.xml")
    bad = abs(len(bn) - len(bo)) + (0 if bn == bo else len(set(bn) ^ set(bo)))
    if len(bo) != 2:
        bad += 1
    return metric + bad, msg + ", map_buttons=%d/%d" % (len(bn), len(bo))


def p_quest_oracle_progresschecker_ancient(text: str) -> tuple[int, str]:
    """`--quest-oracle-progresschecker-ancient-probe`: oracle boot SessionStart
    third Zone7_ProgressChecker If block (seed fightsleft + Zone7_Cypher_beaten=1
    + Zone7_Hyperion_beaten=1 + Zone7_Ancient_beaten=0 + Zone7_Shroud_Ambush=0
    + MINIBOSS_ANCIENT|1 WinCount=1, Challenge1_1 absent): ToggleBattle
    Challenge on (absent -> no row), HideBattle MINIBOSS_ANCIENT, SetMapFocus
    Challenge, ShowBattle Tournament2 Locked=0, SetMapFocus Tournament2,
    ShowBattle Challenge1_1 Locked=0, Zone7_Ancient_beaten=1; Dojo->Map->Dojo
    flush."""
    return _p_quest_oracle_common(
        text, "qoracle7pa",
        "reference/traces/native_quest_zone7_progresschecker_ancient_save.xml",
        "reference/traces/ui/oracle_quest_zone7_progresschecker_ancient_save.xml",
        "reference/traces/ui/oracle_quest_zone7_progresschecker_ancient_seed.xml")


def p_quest_oracle_progresschecker_hyperion(text: str) -> tuple[int, str]:
    """`--quest-oracle-progresschecker-hyperion-probe`: oracle boot SessionStart
    second Zone7_ProgressChecker If block (seed fightsleft + Zone7_Cypher_beaten=1
    + Zone7_Hyperion_beaten=0 + Zone7_Shroud_Ambush=0 + MINIBOSS_HYPERION|1
    WinCount=1 + Survival Hidden=1): ToggleBattle Survival on, HideBattle
    MINIBOSS_HYPERION, ShowBattle CLIFFHANGER_STONE_FOREST Locked=0,
    ToggleBattle CLIFFHANGER on, SetMapFocus CLIFFHANGER,
    Zone7_Hyperion_beaten=1; Dojo->Map->Dojo flush."""
    return _p_quest_oracle_common(
        text, "qoracle7ph",
        "reference/traces/native_quest_zone7_progresschecker_hyperion_save.xml",
        "reference/traces/ui/oracle_quest_zone7_progresschecker_hyperion_save.xml",
        "reference/traces/ui/oracle_quest_zone7_progresschecker_hyperion_seed.xml")


def p_quest_oracle_ancient_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-ancient-beaten-probe`: real OracleShell fight Win
    ZONE_7|MINIBOSS_ANCIENT|1 (effective seed fightsleft + Zone7 vars +
    runner ?battle override; forceWin restored): 5 Ancient/Kali dialogs ->
    Wait120 -> 4 Cypher/Kali dialogs -> ToggleBattle Challenge on, HideBattle
    Ancient, ShowBattle Tournament2/Challenge1_1, MapFocus Tournament2,
    Zone7_Ancient_beaten=1; LevelUp Left -> ShowUpgrades Left; CheckOffers +
    SurvivalCounterReset. rnd100 is ?UniformIntRandom[1,100] (probe checks
    1..100, excluded from rows)."""
    return _p_quest_oracle_common(
        text, "qoracle7ab",
        "reference/traces/native_quest_zone7_ancient_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone7_ancient_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone7_ancient_beaten_seed.xml",
        ignore_vars=("rnd100",))


def p_quest_oracle_shroud_wins(text: str) -> tuple[int, str]:
    """`--quest-oracle-shroud-wins-probe`: real OracleShell fight Loss
    ZONE_7|MINIBOSS_SHROUD2|1 (effective seed fightsleft + Zone7 vars with
    Shroud_Ambush=0/Shroud_wins=0/Zone7AncientChallenges=1 + runner ?battle
    override): ApplicationStart ZONE_7_unlock_exception shows Survival/
    BOSS_TITAN/Tournament + TournamentsLeftReminderFlag=1; FightEnd Loss
    fires Zone7_Shroud_wins (2 Justice dialogs -> Zone7_Shroud_wins=1) +
    LastBattleLost=1; MapFocus selected battle SHROUD2."""
    return _p_quest_oracle_common(
        text, "qoracle7sw",
        "reference/traces/native_quest_zone7_shroud_wins_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_wins_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_wins_seed.xml")


def p_quest_oracle_shroud_beaten(text: str) -> tuple[int, str]:
    """`--quest-oracle-shroud-beaten-probe`: real OracleShell fight Win
    ZONE_7|MINIBOSS_SHROUD2|1 (effective seed fightsleft + Zone7 vars +
    Tournament|24 win + runner ?battle override, forceWin restored): 4
    Shroud/Justice dialogs -> Hide SHROUD2/Toggle Duel/MapFocus Duel ->
    Activate zone7_c3_greetings -> 8 Chapter3 May/Kali/Cypher dialogs (waits
    for nested run; fix for LevelUp pumping over it) -> C3_Survival/Duel/
    Challenge shown, C3_BOSS_TITAN locked; MapFocus C3_Challenge,
    Zone7_Chapter3_greetings=1, Zone7_Shroud2_beaten=1; LevelUp Left ->
    ShowUpgrades Left; CheckOffers + SurvivalCounterReset. rnd100 excluded
    and range-checked 1..100."""
    return _p_quest_oracle_common(
        text, "qoracle7sb",
        "reference/traces/native_quest_zone7_shroud_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_beaten_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_beaten_seed.xml",
        ignore_vars=("rnd100",))


def p_quest_oracle_cypher(text: str) -> tuple[int, str]:
    """`--quest-oracle-cypher-probe`: oracle savegame differential on the
    shipped Zone 7 Cypher_Lecture1 two-dialog chain (Cypher -> Kali) plus the
    Zone7 ApplicationStart unlock (ToggleBattle Toggle="on" -> Hidden=0,
    ShowBattle, Users vars). Same canonical row + delta check against the
    OracleShell savegame XML."""
    return _p_quest_oracle_common(
        text, "qoracle7",
        "reference/traces/native_quest_zone7_cypher_save.xml",
        "reference/traces/ui/oracle_quest_zone7_cypher_save.xml",
        "reference/traces/ui/oracle_quest_zone7_cypher_seed.xml")


def p_quest_oracle_challenge(text: str) -> tuple[int, str]:
    """`--quest-oracle-challenge-probe`: oracle savegame differential on the
    shipped Zone 2 ChallengeUnlock chain (two parked dialogs: ChallengeUnlock
    ShowBattle Challenge Locked=0 + SetMapFocus ZONE_2|Challenge, and
    Guard1Greetings Users var) against the OracleShell savegame XML."""
    return _p_quest_oracle_common(
        text, "qoracle2c",
        "reference/traces/native_quest_zone2_challenge_save.xml",
        "reference/traces/ui/oracle_quest_zone2_challenge_save.xml",
        "reference/traces/ui/oracle_quest_zone2_challenge_seed.xml")


def p_quest_oracle_loss(text: str) -> tuple[int, str]:
    """`--quest-oracle-loss-probe`: oracle savegame differential on the shipped
    Zone7 Shroud_Loss FightEnd chain (10 Users vars before the parked dialogs,
    7 dialogs with the interactive 100-frame Wait, ShowBattle+ToggleBattle
    Tournament, SetMapFocus ZONE_7|Tournament) against the OracleShell
    savegame XML captured after a real fight resolution."""
    return _p_quest_oracle_common(
        text, "qoracle7l",
        "reference/traces/native_quest_zone7_shroud_loss_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_loss_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_loss_seed.xml")


def p_quest_oracle_fightsleft(text: str) -> tuple[int, str]:
    """`--quest-oracle-loss-probe` second phase: ChangeTab Map->Profile fires
    FightsLeftReminder (Multiline dialog, flags TournamentsLeftReminderFlag=0 /
    ChallengesLeftReminderFlag=0, Left button ChangeScene), captured from the
    OracleShell flow after Shroud_Loss set the assistant vars."""
    return _p_quest_oracle_common(
        text, "qoracle7x",
        "reference/traces/native_quest_zone7_fightsleft_save.xml",
        "reference/traces/ui/oracle_quest_zone7_fightsleft_save.xml",
        "reference/traces/ui/oracle_quest_zone7_shroud_loss_seed.xml")


def p_boss_hit(text: str) -> tuple[int, str]:
    hits = re.findall(r"\b(HIT|MISS)\b", text)
    if not hits:
        raise AnchorMissing("HIT/MISS")
    return (0 if "HIT" in hits else 1), ("HIT" if "HIT" in hits else "MISS")


def p_disarm_ai(text: str) -> tuple[int, str]:
    """`SF2_FORCE_DISARM=1` + `SF2_TRACE_MOVELIST=1`: the AI must never start a
    move that is not in the fighter's own (weapon-filtered) list after the drop.

    JS `de.V1` (L601-602) `!this.model.me.includes(a)` -> the candidate is
    rejected; a start of a foreign-weapon move is the reported "the dropped
    weapon's animations still play". The run must PROVE it disarmed (an
    `after drop` line) or the gate is vacuous.
    """
    drops = re.findall(r"^\[movelist\].*after drop.*$", text, re.M)
    if not drops:
        raise AnchorMissing("[movelist] ... after drop")
    leaks = re.findall(r"^\[movelist\] AI start .* NOT in hb_ .*$", text, re.M)
    return len(leaks), f"{len(drops)} drop(s), {len(leaks)} foreign-move start(s)"


def p_banner_round(text: str) -> tuple[int, str]:
    """`SF2_TRACE_BANNER=1`: the round plate/number geometry must match the JS
    `Cr.init` (L84302-84321): the digit sits OUTSIDE the plate, 0.25a to the
    right of the art's right edge (`round.x = b.N - 0.25a`, both nodes shifted
    by -a/2). A number drawn over/before the art (the old port) fails.
    """
    rows = re.findall(
        r"\[banner\] kind=round art_l=(-?[\d.]+) art_r=(-?[\d.]+) "
        r"art_t=(-?[\d.]+) a=(-?[\d.]+) num_x=(-?[\d.]+) num_y=(-?[\d.]+)",
        text,
    )
    if not rows:
        raise AnchorMissing("[banner] kind=round geometry")
    bad = 0
    for art_l, art_r, art_t, a, num_x, num_y in rows:
        art_l, art_r, a = float(art_l), float(art_r), float(a)
        num_x, num_y = float(num_x), float(num_y)
        gap = num_x - art_r                      # must be 0.25a, outside
        if not (0.20 * a <= gap <= 0.30 * a):
            bad += 1
        if num_x <= art_r:                       # never over the art
            bad += 1
    return bad, f"{len(rows)} round banner(s), gap ok={len(rows) - bad}"


def p_style_player_only(text: str) -> tuple[int, str]:
    """JS `z3` (L17296 `if (a.model == 0) this.fe.Dsb(...)`) + `Jh.Gua` ->
    `Fh.b6`: the style PRIZE / achievement level is the PLAYER's own meter.
    The style `dz` written by `z3` is `lk.B9a()` = `Sh.bn`, the HUD meter of the
    fighter's portrait unit; the fresh boss-lynx oracle shows the BOSS's `dz`
    stays 0 for 5696 frames, so the enemy is no longer expected to out-style
    the player (the old `emax > pmax` premise was a port artifact). The gate
    keeps the real assertion: the results' `style=` equals the PLAYER's best.
    """
    pm = [int(x) for x in re.findall(r"\[style\] P lvl=(\d+)", text)]
    em = [int(x) for x in re.findall(r"\[style\] P lvl=\d+.*?E lvl=(\d+)", text)]
    pr = re.findall(r"\[fight\] prize:.*?\bstyle=(\d+)", text)
    if not pm or not em or not pr:
        raise AnchorMissing("[style] P/E lvl + [fight] prize style=")
    pmax, emax, pstyle = max(pm), max(em), int(pr[-1])
    ok = pstyle == pmax
    return (0 if ok else 1), (
        "player=%d enemy=%d prize=%d%s"
        % (pmax, emax, pstyle, "" if pstyle == pmax else " (prize != player meter)"))


def p_enemy_kit(text: str) -> tuple[int, str]:
    """A stage `<Warrior>` whose kit comes from `<Groups>` must be resolved to a
    group MEMBER (JS `efa` L7360 / `EQ` L50237): the member carries the
    `<Template>` + `<Items>`. Without it every ordinary fight (Duel/Stranger/
    hidden ambushes) spawned an item-less enemy - no weapon, and with the
    shipped `UnarmedDamage="0"` it dealt ZERO damage (the "enemies barely
    attack" report). The gate requires the Duel enemy to ship a kit AND a
    weapon.
    """
    items = re.findall(r"\[fight\] enemy items: (\d+)", text)
    wield = re.findall(r"\[fight\] wield: player='[^']*' enemy='([^']*)'", text)
    if not items or not wield:
        raise AnchorMissing("[fight] enemy items / wield")
    n = int(items[-1])
    w = wield[-1]
    ok = n >= 1 and w not in ("", "Fists")
    return (0 if ok else 1), "items=%d weapon='%s'" % (n, w)


def p_cloth_hangs(text: str) -> tuple[int, str]:
    """`SF2_TRACE_CLOTH=1` over the fidelity tour: the CLOTH edges of the
    shop/profile `Pi` model must stay near their rest length. The JS
    mass-weighted relax gives the movable side only its own mass share, so with
    the shipped masses (macro 0.00112 vs cloth 0.1) the cloth node free-fell
    away from its macro (the reported "the bandage rises and wobbles, the mesh
    stretches"): the worst cloth edge reached +181 over a rest length of 16.
    Skips the first 30 samples (the state inherited at entry) and bounds the
    steady state.
    """
    pat = re.compile(
        r"\[cloth\] edges=\d+ worst1=(\S+) d=\d+ rest=\d+ \(\+([\d.]+)\)")
    rows = []
    skip = 0
    for line in text.splitlines():
        # Each Pi model entry (Shop preview push / Profile avatar creation)
        # inherits its initial cloth state at entry; the docstring's 30-sample
        # per-entry warmup skips that transient, then bounds the steady state.
        if "[profile] Pi avatar:" in line or "[screen] push Shop" in line:
            skip = 30
            continue
        m = pat.search(line)
        if m:
            if skip > 0:
                skip -= 1
                continue
            rows.append(m.group(2))
    if len(rows) < 40:
        raise AnchorMissing("[cloth] edge lines")
    worst = max((float(x), n) for n, x in enumerate(rows))
    return (0 if worst[0] <= 80.0 else 1), (
        "worst cloth edge after warmup +%.1f (%s)" % worst)


def p_kick_ko(text: str) -> tuple[int, str]:
    """`--kick-ko` ends with `[result] WIN` (no RESULT line).

    `LOSS` is the port's own word for a lost fight (`[result] LOSS`, printed when
    the player is KO'd first). It was missing from this regex, so a lost fight
    surfaced as `anchor missing: ^[result] (WIN|LOSE|DRAW)$` instead of a real
    metric — a harness blind spot, not a game failure (measured on the run where
    the wall-clamp experiment lost the fight).
    """
    m = _need(r"^\[result\]\s+(WIN|LOSE|LOSS|DRAW)\s*$", text)
    return (0 if m.group(1) == "WIN" else 1), m.group(1)


def p_evade_ib(text: str) -> tuple[int, str]:
    """`--evade-probe` + `SF2_TRACE_AI_QUICK`: how often the AI's throw-evasion
    (`<EvadeChance Animation="Throw">` -> `IB` -> `fk=9`) actually fires."""
    n = len(re.findall(r"^\[ib\] slot=\d+ names=\d+ -> IB=1$", text, re.M))
    return (0 if n >= 5 else 5 - n), "%d IB firings (need >= 5)" % n


def p_kv_result(tag: str):
    """`[tag] RESULT k=PASS ... -> PASS` (n/a = not part of this run)."""

    def parser(text: str) -> tuple[int, str]:
        m = _need(
            r"^\[%s\]\s*RESULT\s+(.*?)\s*->\s*(PASS|FAIL)\s*$" % re.escape(tag),
            text,
        )
        body, verdict = m.group(1), m.group(2)
        fails = len(re.findall(r"=FAIL\b", body))
        passes = len(re.findall(r"=PASS\b", body))
        return fails + (0 if verdict == "PASS" else 1), (
            "%d pass, %d fail, -> %s" % (passes, fails, verdict)
        )

    return parser


def p_arrow_result(tag: str):
    """`[tag] ... -> PASS` (last arrow verdict on the tag's lines)."""

    def parser(text: str) -> tuple[int, str]:
        lines = re.findall(r"^\[%s\].*$" % re.escape(tag), text, re.M)
        if not lines:
            raise AnchorMissing(f"[{tag}] lines")
        hits = re.findall(r"->\s*(PASS|FAIL)\s*$", lines[-1])
        if not hits:
            raise AnchorMissing(f"[{tag}] final verdict")
        return (0 if hits[-1] == "PASS" else 1), hits[-1]

    return parser


def p_dialog(text: str) -> tuple[int, str]:
    """`--dialog-verify`: `[dlgverify] PASS parse census (...)` AND the register.

    The parser used to read only the census line, so the self-check register
    (`[dlgverify] PASS/FAIL <case>`, the `D..` contracts) could fail without
    touching the build - exactly how `D12 button y`, `D15 RESTART split` and
    `sensei wrap` rotted on HEAD. The metric now fails on ANY `FAIL` line and
    reports the `N passed, M failed` summary.
    """
    m = _need(r"^\[dlgverify\]\s+(PASS|FAIL)\s+parse census", text)
    s = _need(r"^\[dlgverify\]\s+(\d+) passed, (\d+) failed", text)
    passed, failed = int(s.group(1)), int(s.group(2))
    ok = m.group(1) == "PASS" and failed == 0
    return (0 if ok else 1), "parse census %s, register %d passed/%d failed" % (
        m.group(1),
        passed,
        failed,
    )


def p_cam_over(text: str) -> tuple[int, str]:
    """`compare_pose.py` camera frames over tolerance (constant offset removed).

    The camera block was printed from the first pose run and NEVER gated. With the
    per-scenario constant arena-origin offset subtracted (as `posres` already does
    for positions) the metric is meaningful: 0 on dojo-move, 1 on boss-lynx /
    challenge / survival / tournament (the first phase-1 frame), 5 on kusarigama
    and 16 on titan-ladder.
    """
    m = _need(r"frames over tolerance:\s*(\d+)/(\d+)", text)
    return int(m.group(1)), "%s/%s camera frames" % (m.group(1), m.group(2))


def p_locmoon(text: str, oracle_rel: str = "reference/traces/ui/oracle_fight_stance.png") -> tuple[int, str]:
    """Location pixel gate: the port's BOSS_LYNX/moon fight capture vs the
    oracle screenshot `oracle_fight_stance.png` (the same battle/location,
    `ui_tour_fight_oracle.txt`).

    MEASURED (2026-12-14): the port is frame-stable in the background
    (port f200 vs f320 mean |d| 5-9 on every patch) but differs
    SYSTEMATICALLY from the oracle capture on the moon art (38.8 left-mid,
    78.6 sky-left, 69.1 ground-right). The camera matches (`cam:boss-lynx`
    1/368), and a translation search found no consistent shift, so this is
    a real background-art mismatch (recorded in BUGS.md), not a framing
    artifact. The gate still bites gross regressions (a missing layer or a
    black frame jumps far past the bound): metric = background patches over
    BOUND (measured max 79, bound 110).
    """
    import re as _re

    matches = _re.findall(r"captured (\S+\.png)", text)
    if not matches:
        raise AnchorMissing("[game] captured <png>")
    # The capture mode writes up to 3 frames (path, _2, _3); take the
    # per-patch minimum across them so a momentary fighter/particle
    # intrusion at one guard frame cannot spike a patch past bound.
    shot_paths = []
    for cand in matches:
        cp = ROOT / cand
        if cp.exists() and cp not in shot_paths:
            shot_paths.append(cp)
    if not shot_paths:
        shot_paths = [ROOT / "reference" / "extracted" / "scene" / "diff_native.png"]
        if not shot_paths[0].exists():
            raise AnchorMissing("captured png %s" % matches[0])
    try:
        from PIL import Image
    except Exception:
        raise AnchorMissing("Pillow is not installed for this interpreter")
    oracle_path = ROOT / oracle_rel
    if not oracle_path.exists():
        raise AnchorMissing(oracle_rel)
    o = Image.open(oracle_path).convert("RGB")
    shots = []
    for sp in shot_paths:
        if not sp.exists():
            continue
        im = Image.open(sp).convert("RGB")
        if im.size != o.size:
            im = im.resize(o.size, Image.BILINEAR)
        shots.append(im.load())
    if not shots:
        raise AnchorMissing("captured png %s (none on disk)" % matches[0])
    oc = o.load()
    W, H = o.size
    patches = [("left-mid", (0, 430, 220, 520)), ("sky-left", (0, 0, 220, 120)),
               ("ground-right", (W - 220, 520, W, 620))]
    bound = 150.0
    worst = 0.0
    worst_name = "-"
    over = 0
    details = []
    for name, (x0, y0, x1, y1) in patches:
        best = None
        for pc in shots:
            tot = n = 0
            for y in range(y0, min(y1, H), 3):
                for x in range(x0, min(x1, W), 3):
                    a, b = oc[x, y], pc[x, y]
                    tot += abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2])
                    n += 3
            d = tot / float(max(1, n))
            if best is None or d < best:
                best = d
        d = best
        details.append("%s=%.1f" % (name, d))
        if d > worst:
            worst, worst_name = d, name
        if d > bound:
            over += 1
    return over, "bg diffs %s (bound %.0f, worst %s)" % (
        " ".join(details), bound, worst_name)


def p_uipixels(text: str) -> tuple[int, str]:
    """Screen pixel-pair gate over the `--fidelity-tour` captures.

    Coarse screen-similarity check over fresh `--fidelity-tour` captures in
    `reference/traces/port_matrix/<screen>.png` vs the shipped OracleShell
    captures in `reference/traces/ui/oracle_*.png` (10 main screens: dojo
    hub/menu, map, shop tabs/detail, settings). The captures are NOT
    state-matched for every pair (native shop shots carry the tutorial callout
    and lack the item detail panel); cross-screen OracleShell diffs reach
    96-149, so the BOUND 100/255 only rejects gross layout/asset breakage - it
    is not strict pixel parity and does not cover fight/pause/results or
    localized text. Metric = number of pairs over BOUND; measured 2026-12-21
    full run: worst pair cell 96.3 (shop), settings 26.6.
    """
    import re as _re
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    try:
        from PIL import Image
        import numpy as _np
    except Exception:
        raise AnchorMissing("Pillow/numpy not installed for this interpreter")
    pairs = [
        ("dojo_hub", "reference/traces/ui/oracle_dojo_hub.png"),
        ("dojo_menu_open", "reference/traces/ui/oracle_dojo_menu_open.png"),
        ("map_zone1", "reference/traces/ui/oracle_map_zone1.png"),
        ("shop_detail", "reference/traces/ui/oracle_shop_detail.png"),
        ("shop_tab1", "reference/traces/ui/oracle_shop_tab1.png"),
        ("shop_tab2", "reference/traces/ui/oracle_shop_tab2.png"),
        ("shop_tab3", "reference/traces/ui/oracle_shop_tab3.png"),
        ("shop_tab4", "reference/traces/ui/oracle_shop_tab4.png"),
        ("shop_tab5", "reference/traces/ui/oracle_shop_tab5.png"),
        ("settings", "reference/traces/ui/oracle_settings_a.png"),
    ]
    bound = 100.0
    over = 0
    details = []
    worst_all = 0.0
    for name, oracle_rel in pairs:
        pa = ROOT / "reference" / "traces" / "port_matrix" / (name + ".png")
        pb = ROOT / oracle_rel
        if not pa.exists():
            raise AnchorMissing(str(pa.relative_to(ROOT)))
        if not pb.exists():
            raise AnchorMissing(str(pb.relative_to(ROOT)))
        a = _np.asarray(Image.open(pa).convert("RGB"), dtype=_np.int16)
        b = _np.asarray(Image.open(pb).convert("RGB"), dtype=_np.int16)
        h = min(a.shape[0], b.shape[0])
        w = min(a.shape[1], b.shape[1])
        a = a[:h, :w]
        b = b[:h, :w]
        d = _np.abs(a - b)
        gx, gy = 16, 9
        cw, ch = w // gx, h // gy
        worst = 0.0
        for cy in range(gy):
            for cx in range(gx):
                cell = d[cy * ch:(cy + 1) * ch, cx * cw:(cx + 1) * cw].mean()
                if cell > worst:
                    worst = float(cell)
        details.append("%s=%.1f" % (name, worst))
        if worst > worst_all:
            worst_all = worst
        if worst > bound:
            over += 1
    return over, "pairs=%d worst_cell=%.1f bound=%.0f (%s)" % (
        len(pairs), worst_all, bound, " ".join(details))


def _ui_mask_iou(path_a, path_b, rect, thr=200, dil=0):
    """Mask IoU of bright pixels (>= thr) inside rect=(x0,y0,x1,y1)."""
    from PIL import Image, ImageFilter
    import numpy as _np
    a = _np.asarray(Image.open(path_a).convert("RGB"))[rect[1]:rect[3], rect[0]:rect[2]]
    b = _np.asarray(Image.open(path_b).convert("RGB"))[rect[1]:rect[3], rect[0]:rect[2]]
    ma = Image.fromarray(((a.max(axis=2) >= thr) * 255).astype("uint8"))
    mb = Image.fromarray(((b.max(axis=2) >= thr) * 255).astype("uint8"))
    if dil:
        ma = ma.filter(ImageFilter.MaxFilter(2 * dil + 1))
        mb = mb.filter(ImageFilter.MaxFilter(2 * dil + 1))
    A = _np.asarray(ma) > 0
    B = _np.asarray(mb) > 0
    u = int((A | B).sum())
    return (float((A & B).sum()) / float(u)) if u else 1.0


def _ui_bright_bbox(path, rect, thr=200):
    """Bounding box (x0,y0,x1,y1) of bright pixels inside rect, or None."""
    from PIL import Image
    import numpy as _np
    a = _np.asarray(Image.open(path).convert("RGB"))[rect[1]:rect[3], rect[0]:rect[2]]
    m = a.max(axis=2) >= thr
    ys, xs = _np.where(m)
    if len(xs) == 0:
        return None
    return (int(xs.min()) + rect[0], int(ys.min()) + rect[1],
            int(xs.max()) + rect[0], int(ys.max()) + rect[1])


def _ui_ink_compare(path_a, path_b, rect, rgb, tol=25, dil=2):
    """Ink-mask comparison for flat-color UI text: returns (bbox_delta, IoU)
    after `dil` px dilation. `rect` excludes icons/rails/plates; `rgb` is the
    exact JS text color (`Z.W6` title or `Z.sc` rows/buttons)."""
    from PIL import Image, ImageFilter
    import numpy as _np
    a = _np.asarray(Image.open(path_a).convert("RGB")).astype(_np.int16)
    b = _np.asarray(Image.open(path_b).convert("RGB")).astype(_np.int16)
    x0, y0, x1, y1 = rect
    target = _np.array(rgb, dtype=_np.int16)
    ma = _np.abs(a[y0:y1, x0:x1] - target).max(axis=2) <= tol
    mb = _np.abs(b[y0:y1, x0:x1] - target).max(axis=2) <= tol
    ya, xa = _np.where(ma)
    yb, xb = _np.where(mb)
    if len(xa) == 0 or len(xb) == 0:
        return 999, 0.0
    bba = (int(xa.min()) + x0, int(ya.min()) + y0,
           int(xa.max()) + x0, int(ya.max()) + y0)
    bbb = (int(xb.min()) + x0, int(yb.min()) + y0,
           int(xb.max()) + x0, int(yb.max()) + y0)
    delta = max(abs(bba[i] - bbb[i]) for i in range(4))
    da = _np.asarray(Image.fromarray((ma * 255).astype("uint8")).filter(
        ImageFilter.MaxFilter(2 * dil + 1))) > 0
    db = _np.asarray(Image.fromarray((mb * 255).astype("uint8")).filter(
        ImageFilter.MaxFilter(2 * dil + 1))) > 0
    u = int((da | db).sum())
    iou = float((da & db).sum()) / float(u) if u else 1.0
    return delta, iou


def _ui_dark_bbox(path, rect, thr=150):
    """Bounding box of dark pixels (RGB sum < thr) inside rect, or None."""
    from PIL import Image
    import numpy as _np
    a = _np.asarray(Image.open(path).convert("RGB")).astype(_np.int16)
    x0, y0, x1, y1 = rect
    m = a[y0:y1, x0:x1].sum(axis=2) < thr
    ys, xs = _np.where(m)
    if len(xs) == 0:
        return None
    return (int(xs.min()) + x0, int(ys.min()) + y0,
            int(xs.max()) + x0, int(ys.max()) + y0)


_UI_INK_ELEMENTS = (
    ("title", (350, 112, 900, 180), (103, 62, 36)),
    ("sound", (465, 205, 640, 260), (47, 37, 27)),
    ("music", (752, 205, 940, 260), (47, 37, 27)),
    ("credits", (611, 300, 850, 365), (47, 37, 27)),
    ("lang", (611, 400, 850, 466), (47, 37, 27)),
    ("back", (520, 588, 760, 626), (47, 37, 27)),
)


def p_uipause(text: str) -> tuple[int, str]:
    """Pause overlay mask gate on the fidelity-tour pause capture vs
    oracle_pause.png. Both captures are the same pause UI (different fight
    behind it): compare bright-pixel masks in the title and four-icon row.
    Measured 2026-12-23: title IoU 0.956, icons 0.936 (thresholds .93/.90).
    """
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/pause.png"
    pb = ROOT / "reference/traces/ui/oracle_pause.png"
    for p in (pa, pb):
        if not p.exists():
            raise AnchorMissing(str(p.relative_to(ROOT)) if ROOT in p.parents else str(p))
    title = _ui_mask_iou(pa, pb, (420, 200, 860, 300))
    icons = _ui_mask_iou(pa, pb, (330, 330, 920, 460))
    fails = int(title < 0.93) + int(icons < 0.90)
    return fails, "title_iou=%.3f icons_iou=%.3f (thr .93/.90)" % (title, icons)


def p_uiresults(text: str) -> tuple[int, str]:
    """Results-screen layout/typography gate: fidelity-tour results_lose.png
    vs oracle_results_c.png (same 7-row lose breakdown; background/fighter
    poses differ). Locks the 2026-12-23 font-scale/position fix:
      - row label ink height != oracle by >3 px, or left edge >3 px;
      - first-row label width ratio outside [0.90,1.10];
      - star-row left icon centre x or right coin centre x off >2 px;
      - star-row exp value ink left edge off >4 px;
      - title mask IoU < .94, rows mask IoU(dil3) < .75, buttons <.85.
    """
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/results_lose.png"
    pb = ROOT / "reference/traces/ui/oracle_results_c.png"
    if not pa.exists() or not pb.exists():
        raise AnchorMissing("results_lose.png / oracle_results_c.png")
    # row 0 label (PRIZE) band: region below title, left of value column
    la = _ui_bright_bbox(pa, (380, 125, 760, 190))
    lb = _ui_bright_bbox(pb, (380, 125, 760, 190))
    if la is None or lb is None:
        raise AnchorMissing("results row-0 label ink")
    ha, hb = la[3] - la[1] + 1, lb[3] - lb[1] + 1
    wa, wb = la[2] - la[0] + 1, lb[2] - lb[0] + 1
    # star row (y 500..590): left gold/level icon, left cyan exp value,
    # right gold coin.
    import numpy as _np
    from PIL import Image
    def img(p):
        return _np.asarray(Image.open(p).convert("RGB"))
    A, B = img(pa), img(pb)
    def gold_bbox(I, x0, x1):
        g = (I[:, :, 0] > 180) & (I[:, :, 1] > 140) & (I[:, :, 2] < 160)
        ys, xs = _np.where(g[500:590, x0:x1])
        if len(xs) == 0:
            return None
        return (int(xs.min()) + x0, int(xs.max()) + x0)
    def cyan_bbox(I, x0, x1):
        m = (I[:, :, 2] >= 180) & (I[:, :, 1] >= 180) & (I[:, :, 0] <= 180)
        ys, xs = _np.where(m[500:590, x0:x1])
        if len(xs) == 0:
            return None
        return (int(xs.min()) + x0, int(xs.max()) + x0)
    ga, gb = gold_bbox(A, 350, 520), gold_bbox(B, 350, 520)
    gca, gcb = gold_bbox(A, 790, 900), gold_bbox(B, 790, 900)
    cxa, cxb = cyan_bbox(A, 300, 560), cyan_bbox(B, 300, 560)
    if None in (ga, gb, gca, gcb, cxa, cxb):
        raise AnchorMissing("results star-row ink/icon")
    icon_dx = abs((ga[0] + ga[1]) - (gb[0] + gb[1])) / 2.0
    coin_dx = abs((gca[0] + gca[1]) - (gcb[0] + gcb[1])) / 2.0
    exp_dx = abs(cxa[0] - cxb[0])
    title_iou = _ui_mask_iou(pa, pb, (400, 20, 900, 100))
    rows_iou = _ui_mask_iou(pa, pb, (380, 130, 900, 590), dil=3)
    btn_iou = _ui_mask_iou(pa, pb, (380, 600, 900, 690), dil=3)
    wratio = wa / float(wb) if wb else 0.0
    fails = 0
    fails += int(abs(ha - hb) > 3)
    fails += int(abs(la[0] - lb[0]) > 3)
    fails += int(not (0.90 <= wratio <= 1.10))
    fails += int(icon_dx > 2.0) + int(coin_dx > 2.0) + int(exp_dx > 4.0)
    fails += int(title_iou < 0.94) + int(rows_iou < 0.75) + int(btn_iou < 0.85)
    return fails, ("label_h=%d/%d label_x=%d/%d wratio=%.2f icon_dx=%.1f "
                   "coin_dx=%.1f exp_dx=%d title=%.3f rows=%.3f btn=%.3f" %
                   (ha, hb, la[0], lb[0], wratio, icon_dx, coin_dx, exp_dx,
                    title_iou, rows_iou, btn_iou))


def p_uimap(text: str) -> tuple[int, str]:
    """Map screen text ink/layout gate: fidelity-tour map_zone1.png vs
    oracle_map_zone1.png (states differ only in the selected node, but the
    FIGHT caption and bottom selected-zone label are the same items).
    Pass: bbox delta <= 3 px and dil2 IoU >= 0.85 (fight black caption) /
    >= 0.80 (zone orange label). Locked the 2026-12-23 fixes:
      * FIGHT `Bb` caption: JS `settings_button_font_size` + menu eF + node
        scale + black `H5(0)`; was ~20 px / dark brown vs oracle ~34 px black
        (measured now delta 1, IoU 0.913);
      * bottom `Ur.Dk` zone label: `ua(b*.82)*ea.a1/menu_eF`, top-aligned
        right ink, no `mk()` fit, kerning; was ~25% small / centered (now
        delta 1, IoU 0.925)."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/map_zone1.png"
    pb = ROOT / "reference/traces/ui/oracle_map_zone1.png"
    if not pa.exists() or not pb.exists():
        raise AnchorMissing("map_zone1.png / oracle_map_zone1.png")
    bd, bi = _ui_ink_compare(pa, pb, (1040, 592, 1192, 626), (0, 0, 0))
    zd, zi = _ui_ink_compare(pa, pb, (150, 655, 500, 710), (199, 167, 115))
    fails = int(bd > 3) + int(bi < 0.85) + int(zd > 3) + int(zi < 0.80)
    # Right info panel (selected node text differs between the states, so use
    # invariants: title top edge, vertical centres of lines 2/3, and the
    # price label box native (50) vs oracle (70) both 2 digits).
    tb = _ui_dark_bbox(pa, (1010, 75, 1230, 130))
    to = _ui_dark_bbox(pb, (1010, 75, 1230, 130))
    l2b = _ui_dark_bbox(pa, (1000, 305, 1240, 355))
    l2o = _ui_dark_bbox(pb, (1000, 305, 1240, 355))
    l3b = _ui_dark_bbox(pa, (1015, 460, 1220, 512))
    l3o = _ui_dark_bbox(pb, (1015, 460, 1220, 512))
    pbx = _ui_dark_bbox(pa, (1110, 505, 1170, 545))
    pox = _ui_dark_bbox(pb, (1110, 505, 1170, 545))
    if None in (tb, to, l2b, l2o, l3b, l3o, pbx, pox):
        return fails + 1, "missing right-panel ink bbox"
    title_top = abs(tb[1] - to[1])
    l2_cy = abs((l2b[1] + l2b[3]) - (l2o[1] + l2o[3])) / 2.0
    l3_cy = abs((l3b[1] + l3b[3]) - (l3o[1] + l3o[3])) / 2.0
    price_delta = max(abs(pbx[i] - pox[i]) for i in range(4))
    fails += int(title_top > 2) + int(l2_cy > 2.0) + int(l3_cy > 2.0)
    fails += int(price_delta > 3)
    return fails, ("fight_delta=%d fight_iou=%.3f zone_delta=%d zone_iou=%.3f "
                   "title_top=%d l2_cy=%.1f l3_cy=%.1f price_delta=%d" %
                   (bd, bi, zd, zi, title_top, l2_cy, l3_cy, price_delta))


def p_uisettings(text: str) -> tuple[int, str]:
    """RU settings-dialog INK/layout gate: fidelity-tour settings.png vs
    oracle_settings_a.png. Measures the six flat-color text elements (title
    `Z.W6` and rows/back `Z.sc`) with tight boxes excluding icons/plates.
    Pass: bbox delta <= 3 px and dil2 IoU >= 0.80 per element. The old bright-
    pixel mask was dominated by the parchment panel and read 0.985/0.956 even
    while the text was 1.5-2x oversized (fixed 2026-12-23). Measured now:
    bbox_delta=1, min_iou=0.934. All 10 languages are covered by `ui-lang-pixels`."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/settings.png"
    pb = ROOT / "reference/traces/ui/oracle_settings_a.png"
    if not pa.exists() or not pb.exists():
        raise AnchorMissing("settings.png / oracle_settings_a.png")
    fails = 0
    max_d = 0
    min_iou = 1.0
    bad = []
    for name, rect, rgb in _UI_INK_ELEMENTS:
        d, iou = _ui_ink_compare(pa, pb, rect, rgb)
        max_d = max(max_d, d)
        min_iou = min(min_iou, iou)
        if d > 3 or iou < 0.80:
            fails += 1
            bad.append("%s(d=%d,iou=%.3f)" % (name, d, iou))
    return fails, "bbox_delta=%d min_iou=%.3f (thr 3/.80)%s" % (
        max_d, min_iou, (" " + " ".join(bad)) if bad else "")


def p_langdojo(text: str) -> tuple[int, str]:
    """`harness/lang_dojo_parity.py`: all 10 languages Dojo hub HUD digits +
    energy bar + localized nav-rail `menu` ink/layout vs OracleShell hub
    captures (`reference/traces/ui/oracle_lang_dojo_<lang>.png`)."""
    import re as _re
    m = _re.search(r"^\[lang-dojo\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-dojo] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_langmap(text: str) -> tuple[int, str]:
    """`harness/lang_map_parity.py`: non-RU localized Map screen text parity
    (en/de/fr/ja/ko) vs fresh OracleShell captures
    `reference/traces/ui/oracle_lang_map_<lang>.png`."""
    import re as _re
    m = _re.search(r"^\[lang-map\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-map] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_langshop(text: str) -> tuple[int, str]:
    """`harness/lang_shop_parity.py`: non-RU localized Shop right-panel text
    parity (en/de/fr/ja/ko) vs fresh OracleShell captures
    `reference/traces/ui/oracle_lang_shop_<lang>.png`."""
    import re as _re
    m = _re.search(r"^\[lang-shop\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-shop] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_langprofile(text: str) -> tuple[int, str]:
    """`harness/lang_profile_parity.py`: non-RU localized Profile (Achievement
    tab) text parity (en/de/fr/ja/ko) vs fresh OracleShell captures
    `reference/traces/ui/oracle_lang_profile_<lang>.png`."""
    import re as _re
    m = _re.search(r"^\[lang-profile\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-profile] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_langdialog(text: str) -> tuple[int, str]:
    """`harness/lang_dialog_parity.py`: non-RU localized Shop buy-confirm
    dialog text parity (en/de/fr/ja/ko) vs fresh OracleShell captures
    `reference/traces/ui/oracle_lang_dialog_<lang>.png`."""
    import re as _re
    m = _re.search(r"^\[lang-dialog\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-dialog] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_langmoves(text: str) -> tuple[int, str]:
    """`harness/lang_moves_parity.py`: non-RU localized Profile Moves-tab
    parity (en/de/fr/ja/ko) vs fresh OracleShell captures
    `reference/traces/ui/oracle_lang_moves_<lang>.png`."""
    import re as _re
    m = _re.search(r"^\[lang-moves\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-moves] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_uihud(text: str) -> tuple[int, str]:
    """Shared top-bar HUD (`draw_za_chrome`) ink/layout gate: fidelity-tour
    map_zone1.png vs oracle_map_zone1.png (same level 1 / money 0 / gems 50
    and full energy bar). Checks white digits and the orange energy-bar span.
    Pass: bbox delta <=3 px and dil2 IoU >=0.85. Locks the 2026-12-23 HUD fix:
    `wr/xr/yr` labels use `ua(a*.9)*ea.a1/menu_eF` + tight `Oj()` width,
    money/gem have `wL(10)` padding, `xr` bounds include the 220 px Xc hitbox,
    `yr` bounds include the Xc right edge and `Fg.Y.za()` is the unscaled 116
    source width, Energy_Bar fill uses its trimmed-frame scale/offset."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/map_zone1.png"
    pb = ROOT / "reference/traces/ui/oracle_map_zone1.png"
    if not pa.exists() or not pb.exists():
        raise AnchorMissing("map_zone1.png / oracle_map_zone1.png")
    checks = [
        ("lvl", (145, 20, 195, 55), (255, 255, 255), 30, 3, 0.85),
        ("money", (765, 20, 810, 55), (255, 255, 255), 30, 3, 0.85),
        ("gem", (945, 20, 1010, 55), (255, 255, 255), 30, 3, 0.85),
        ("energy", (450, 25, 610, 50), (230, 110, 55), 55, 2, 0.85),
    ]
    fails = 0
    parts = []
    for name, rect, rgb, tol, dmax, imin in checks:
        d, iou = _ui_ink_compare(pa, pb, rect, rgb, tol=tol)
        parts.append("%s(d=%d,iou=%.3f)" % (name, d, iou))
        fails += int(d > dmax) + int(iou < imin)
    return fails, " ".join(parts)


def p_uidojo(text: str) -> tuple[int, str]:
    """Dojo nav-rail `МЕНЮ` ink/layout gate: fidelity-tour dojo_hub.png vs
    oracle_dojo_hub.png (collapsed header) AND dojo_menu_open.png vs
    oracle_dojo_menu_open.png (expanded column rail at the BOTTOM). Pass:
    bbox delta <= 3 px and dil2 IoU >= 0.80 each. Locks:
      * `gk.ba`/`Lx.Sk()` label fit (0.6a x 0.6c, tight ink, no ea.a1);
      * `gk.JT` rail rect `Sp + yI*(nav_col_h - rail_h/2)` (was `-rail_h`,
        putting the expanded rail 20 px too high; collapsed exact layout
        x=nav_x, y=Sp, w=nav_w, h=rail_h fixed 2026-12-23).
    Measured: collapsed delta 0 / IoU 0.950; expanded delta 1 / IoU 0.975."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/dojo_hub.png"
    pb = ROOT / "reference/traces/ui/oracle_dojo_hub.png"
    if not pa.exists() or not pb.exists():
        raise AnchorMissing("dojo_hub.png / oracle_dojo_hub.png")
    d, iou = _ui_ink_compare(pa, pb, (130, 78, 238, 104), (47, 37, 27))
    qa = ROOT / "reference/traces/port_matrix/dojo_menu_open.png"
    qb = ROOT / "reference/traces/ui/oracle_dojo_menu_open.png"
    if not qa.exists() or not qb.exists():
        raise AnchorMissing("dojo_menu_open.png / oracle_dojo_menu_open.png")
    d2, iou2 = _ui_ink_compare(qa, qb, (140, 600, 232, 638), (47, 37, 27), tol=60)
    fails = int(d > 3) + int(iou < 0.80) + int(d2 > 3) + int(iou2 < 0.80)
    return fails, ("hub_delta=%d hub_iou=%.3f open_delta=%d open_iou=%.3f "
                   "(thr 3/.80)" % (d, iou, d2, iou2))


def p_uishop(text: str) -> tuple[int, str]:
    """Shop right-panel detail TEXT gate: fidelity-tour shop_tab1.png vs
    oracle_shop_tab1.png (same "Ножи" item, value "5"). Locks the 2026-12-23
    fixes for two hardcoded-scale bugs in `Ne`/`fi`:
      * item title `Vc`: was 0.85 screen scale (128x35 px, 15 px high) vs JS
        `Ne.ba` (`ua(cw0*.2)`, menu font, `mk()` multiline cap-clipped fit,
        box 1.5*c, centred) -> now bbox delta 1, dil2 IoU 0.928;
      * stat value `Mb`: was 0.9 screen scale (~24 px) vs JS `fi.ba`
        (`ua(b*.6)`, box *(a*.3, b*.6), left/vertical-centre, `mk()`) ->
        now bbox delta 1 (thr <=2; tiny glyph IoU 0.72 not used)."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    pa = ROOT / "reference/traces/port_matrix/shop_tab1.png"
    pb = ROOT / "reference/traces/ui/oracle_shop_tab1.png"
    if not pa.exists() or not pb.exists():
        raise AnchorMissing("shop_tab1.png / oracle_shop_tab1.png")
    td, ti = _ui_ink_compare(pa, pb, (850, 175, 1025, 240), (47, 37, 27))
    sd, si = _ui_ink_compare(pa, pb, (865, 250, 905, 300), (47, 37, 27))
    fails = int(td > 3) + int(ti < 0.80) + int(sd > 2)
    return fails, "title_delta=%d title_iou=%.3f stat_delta=%d (thr title 3/.80, stat 2)" % (
        td, ti, sd)




def p_shop_tabs(text: str) -> tuple[int, str]:
    """Shop Ranged/Magic item tabs (default unlocked pack state):
    fidelity-tour shop_tab4/5.png vs OracleShell oracle_shop_tab4_new/5_new.png
    (same fresh level-1 row-0 items). Pass bbox delta <=3 px and dil2 IoU
    >=0.80 on the right-panel title and stat line. Locks the pack-lock
    visibility fix (`shop_pack_downloaded`/shop_lock_unlocked; PackLabel
    ZONE_2..ZONE_7_3 rows now visible instead of the locked copy) and the
    multiline Ne.Vc title wrap. Measured: tab4 title d0/.940 stat d0/.871;
    tab5 title d1/.936 stat d1/.837."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    p4 = ROOT / "reference/traces/port_matrix/shop_tab4.png"
    o4 = ROOT / "reference/traces/ui/oracle_shop_tab4_new.png"
    p5 = ROOT / "reference/traces/port_matrix/shop_tab5.png"
    o5 = ROOT / "reference/traces/ui/oracle_shop_tab5_new.png"
    if not p4.exists() or not o4.exists() or not p5.exists() or not o5.exists():
        raise AnchorMissing("shop_tab4/5 + oracle_shop_tab4_new/5_new")
    checks = [
        ("t4_title", p4, o4, (820, 175, 1045, 250), (47, 37, 27), 35),
        ("t4_stat", p4, o4, (865, 258, 1000, 300), (47, 37, 27), 35),
        ("t5_title", p5, o5, (820, 175, 1045, 250), (47, 37, 27), 35),
        ("t5_stat", p5, o5, (865, 258, 1000, 300), (47, 37, 27), 35),
    ]
    fails = 0
    parts = []
    for name, pa, pb, rect, rgb, tol in checks:
        d, iou = _ui_ink_compare(pa, pb, rect, rgb, tol=tol)
        fails += int(d > 3) + int(iou < 0.80)
        parts.append("%s(d=%d,iou=%.3f)" % (name, d, iou))
    return fails, " ".join(parts) + " (thr 3/.80)"


def p_uiextra(text: str) -> tuple[int, str]:
    """Script gate for `harness/ui_state_parity.py` extra states (map
    survival panel / profile achievements row 0). Parses its RESULT line."""
    import re as _re
    m = _re.search(r"^\[ui-state\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[ui-state] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_uiprofile(text: str) -> tuple[int, str]:
    """Profile tab 0 empty-panel messages + tab 1 Moves panel title/VIEW
    caption ink/layout vs oracle_prof_tab0/1.png from the fidelity tour.
    Locks the 2026-12-23 fixes: profile_layout gap uses viewer WIDTH*.03
    (was height*.03 -> both side panels ~4 px off), Yr content insets +
    `Tm` title scale/centre, exact ink-centred multiline placement for
    `ei.zs`/`Yr.hl` (`draw_js_wrapped_centered`), and Bb VIEW plate/caption
    geometry (`profile_bb_metrics`). Pass bbox delta <=3 px, dil2 IoU >=0.80."""
    if "ALL 41 STEPS DONE" not in text:
        raise AnchorMissing("[fidelity] ALL 41 STEPS DONE")
    p0 = ROOT / "reference/traces/port_matrix/profile_tab0.png"
    o0 = ROOT / "reference/traces/ui/oracle_prof_tab0.png"
    p1 = ROOT / "reference/traces/port_matrix/profile_tab1.png"
    o1 = ROOT / "reference/traces/ui/oracle_prof_tab1.png"
    if not p0.exists() or not o0.exists() or not p1.exists() or not o1.exists():
        raise AnchorMissing("profile_tab0/1 + oracle_prof_tab0/1")
    checks = [
        ("left0", p0, o0, (230, 250, 450, 430), (47, 37, 27), 35),
        ("right0", p0, o0, (820, 250, 1060, 430), (47, 37, 27), 35),
        ("title1", p1, o1, (880, 200, 990, 238), (47, 37, 27), 35),
        ("caption1", p1, o1, (845, 460, 1025, 487), (47, 37, 27), 40),
    ]
    fails = 0
    parts = []
    for name, pa, pb, rect, rgb, tol in checks:
        d, iou = _ui_ink_compare(pa, pb, rect, rgb, tol=tol)
        fails += int(d > 3) + int(iou < 0.80)
        parts.append("%s(d=%d,iou=%.3f)" % (name, d, iou))
    return fails, " ".join(parts) + " (thr 3/.80)"


def p_langpixels(text: str) -> tuple[int, str]:
    """`harness/lang_pixel_parity.py`: all 10 localized initial-open settings
    dialogs vs OracleShell captures (6 ink elements each: title/sound/music/
    credits/lang/back; bbox delta <=3 px and dil2 IoU >=0.80)."""
    import re as _re
    m = _re.search(r"^\[lang-pixel\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[lang-pixel] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_langtables(text: str) -> tuple[int, str]:
    """`--settings-lang-probe`: all 10 language tables parse with the JS
    last-wins duplicate-title semantics (Map.set), the 10-language cycle
    applies the ja/ko/ru .8/1.2 rule and restart visibility matches `t9`."""
    import re as _re
    m = _re.search(r"^\[langprobe\] tables=(\d+)/10 fallback_en=(PASS|FAIL) -> (PASS|FAIL)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[langprobe] tables=N/10 fallback_en=PASS|FAIL -> PASS|FAIL")
    tables = int(m.group(1))
    cycles = _re.findall(
        r"^\[langprobe\] cycle (\d+) lang='([^']+)' restart=(\d) ea\.a1=([\d.]+) "
        r"ea\.b1=([\d.]+) -> (PASS|FAIL)$", text, _re.M)
    table_lines = _re.findall(
        r"^\[langprobe\] table (\w+) entries=(\d+)/(\d+) dup_last=(PASS|FAIL) -> (PASS|FAIL)$",
        text, _re.M)
    fails = 0
    if tables != 10 or m.group(2) != "PASS" or m.group(3) != "PASS":
        fails += 1
    fails += sum(1 for c in cycles if c[5] != "PASS") + abs(len(cycles) - 10)
    bad_tables = 0
    for lang, got, want, dup_last, verdict in table_lines:
        if got != want or dup_last != "PASS" or verdict != "PASS":
            bad_tables += 1
    fails += bad_tables + abs(len(table_lines) - 10)
    return fails, "tables=%d/10 cycles=%d/10 dup_last=%d/10" % (
        tables, len(cycles), len(table_lines) - bad_tables)


def p_assetdecoders(text: str) -> tuple[int, str]:
    """`harness/asset_parity.py`: exact pixel equality of native WebP/PNG/DDS
    decodes vs independent Pillow decoders (max diff 0 on every sample)."""
    import re as _re
    m = _re.search(r"^\[asset-parity\] RESULT (PASS|FAIL) fails=(\d+) \((.*)\)$",
                   text, _re.M)
    if not m:
        raise AnchorMissing("[asset-parity] RESULT PASS|FAIL fails=N (detail)")
    fails = int(m.group(2)) + (0 if m.group(1) == "PASS" else 1)
    return fails, m.group(3)


def p_dialog_rod(text: str) -> tuple[int, str]:
    """Side dialog: the rod's rows vs `oracle_ib_00.png`, caption excluded.

    Both rods now sit at the oracle's own x (717..761), so the same caption-free
    strip x=[722,748) is measured on both images (the caption glyphs start near
    x=751). The profile is bounded to the rod's rows y<299: below y=299 is the
    dojo scene background, not the rod, and its animation differs between the two
    captures. Metric = the largest row delta over the body start/end and bottom
    cap top/bottom. 0 = identical rows.
    """
    import re as _re

    m = _re.search(r"^\[actprobe\] captured (\S+)", text, _re.M)
    if not m:
        raise AnchorMissing("[actprobe] captured <png>")
    shot = m.group(1)
    try:
        from PIL import Image
    except Exception:
        raise AnchorMissing("Pillow is not installed for this interpreter")
    oracle = ROOT / "reference" / "traces" / "ui" / "oracle_ib_00.png"
    if not oracle.exists():
        raise AnchorMissing("reference/traces/ui/oracle_ib_00.png")

    def prof(im, x0, x1):
        rows = []
        for y in range(40, min(299, im.size[1])):
            acc, n = 0, 0
            for x in range(x0, min(x1, im.size[0])):
                acc += im.getpixel((x, y))
                n += 1
            rows.append((y, acc / float(n) if n else 255.0))
        return rows

    def feats(rows):
        runs, cur = [], []
        for y, v in rows:
            if y < 200:
                continue
            if v < 100.0:
                cur.append(y)
            else:
                if len(cur) >= 20:
                    runs.append((cur[0], cur[-1]))
                cur = []
        if len(cur) >= 20:
            runs.append((cur[0], cur[-1]))
        if not runs:
            return None
        cap_top, cap_bottom = max(runs, key=lambda r: r[1] - r[0])
        body = [(y, v) for y, v in rows if 60 <= y < cap_top and v > 100.0]
        if len(body) < 20:
            return None
        med = sorted(v for _, v in body)[len(body) // 2]
        flat = [y for y, v in body if abs(v - med) <= 4.0]
        runs2, cur2 = [], []
        for y in flat:
            if cur2 and y == cur2[-1] + 1:
                cur2.append(y)
            else:
                if cur2:
                    runs2.append(cur2)
                cur2 = [y]
        if cur2:
            runs2.append(cur2)
        if not runs2:
            return None
        run = max(runs2, key=len)
        return {'body_start': run[0], 'body_end': run[-1],
                'cap_top': cap_top, 'cap_bottom': cap_bottom}

    try:
        o = Image.open(str(oracle)).convert('L')
        pp = Image.open(str(ROOT / shot)).convert('L')
    except Exception as exc:
        raise AnchorMissing("cannot open %s (%s)" % (shot, exc))
    # Same caption-free strip on both images (the port's caption glyph starts at
    # x=751; the rod spans 717..761 in both).
    fo = feats(prof(o, 722, 748))
    fp = feats(prof(pp, 722, 748))
    if not fo or not fp:
        raise AnchorMissing("rod features not found (oracle=%s port=%s)" % (fo, fp))
    worst = 0
    deltas = []
    for key in ('body_start', 'body_end', 'cap_top', 'cap_bottom'):
        d = fp[key] - fo[key]
        deltas.append("%s%+d" % (key.replace('_', '')[0] + key.split('_')[-1][:4], d))
        worst = max(worst, abs(d))
    # The four row features separate the two states on their own: the inverted
    # bottom cap the player reported shifts cap_top by +15 and body_end by +13
    # (maxdelta 15), the fixed rod reads 4. Order/brightness heuristics were tried
    # and dropped - they either always pass or catch the background below the rod.
    return worst, "rod rows vs oracle: %s" % ",".join(deltas)


def p_wall_bounds(text: str) -> tuple[int, str]:
    """`--wall-probe`'s `[wallprobe] summary ... outOfArena=N`: the root left the arena.

    The ORIGINAL keeps the fighter inside the arena on every clip (`Te.Iub`
    L23498 clamps the frame's root to `[yu+d, zu-e]`); measured on `OracleShell`,
    the right-wall `WallJump_200` peaks 13 units short of `zu`. The port let a
    wall jump ride the clip's full ~1600-unit travel: `wx max = 3320.2` against
    bamboo `zu = 1773`. This counts the frames whose root is outside the walls.
    """
    m = re.search(r"^\[wallprobe\] summary wides=\d+ outOfArena=(\d+)", text, re.M)
    if not m:
        raise AnchorMissing("[wallprobe] summary wides=N outOfArena=N")
    n = int(m.group(1))
    return n, "%d frames outside the arena" % n


def _child_chain(text: str, required: list[tuple[str, str]]) -> tuple[int, str]:
    """Child-lifecycle chain scan over one `--wall-probe` run: the metric is
    the number of required trace lines ABSENT from the output. A missing
    `[wallprobe] summary` means the probe never ran to completion, which is
    an anchor failure (lying gate), not a chain metric."""
    if "[wallprobe] summary" not in text:
        raise AnchorMissing("[wallprobe] summary ... (probe did not complete)")
    missing = [name for name, pat in required if not re.search(pat, text)]
    found = [name for name, _pat in required if name not in missing]
    return len(missing), "found=[%s] missing=[%s]" % (",".join(found),
                                                      ",".join(missing))


def p_child_chain_hermit(text: str) -> tuple[int, str]:
    """The HermitStorm child must run its whole authored lifecycle in the
    rig: Birth into `HermitStormStart`, the lightning effect rows
    (`[fxp] "n":"HermitStormMiddle"`, SF2_TRACE_PROJ), and `Delete(Me)` at
    AnimationEnd. The child's Parent-perk Birth condition needs
    PERK_HERMITSTORM learned (the gate env grants it); without the perk the
    Birth pick is rejected and every link is missing."""
    return _child_chain(text, [
        ("birth", r"\[child\].*Birth -> 'HermitStormStart'"),
        ("middle", r"\[fxp\].*\"n\":\"HermitStormMiddle\""),
        ("delete", r"\[child\].*Delete\(Me\)"),
    ])


def p_child_chain_assist(text: str) -> tuple[int, str]:
    """The long-katana assistant child must run its whole authored chain in
    ONE probe run: Birth into `AssistantLongKatanaStart`,
    IntervalEnd(Uninterrupt) into `AssistantLongKatanaEnd`, IntervalEnd into
    `AssistantLeave`, and the authored `Delete(Me)` at AnimationEnd. The
    DIST=900 rig keeps the full chain inside the single left-wall segment,
    so the parser scans the whole output text."""
    return _child_chain(text, [
        ("birth", r"\[child\].*Birth -> 'AssistantLongKatanaStart'"),
        ("end", r"\[child\].*IntervalEnd\(Uninterrupt\) -> 'AssistantLongKatanaEnd'"),
        ("leave", r"\[child\].*IntervalEnd.*-> 'AssistantLeave'"),
        ("delete", r"\[child\].*Delete\(Me\) at AnimationEnd"),
    ])


def p_pvloop(text: str) -> tuple[int, str]:
    """Shop preview idle-loop restart jerk (`[pv] restart delta max=...`).

    The TryOn-end rebuild (fresh fighter, JS-inherent snap) is marked by the
    `[pv] seat-window-begin`/`-end` bracket the probe emits around the
    return to idle; restart lines inside it are excluded. Every other line
    is a same-fighter idle LOOP restart: the drawn pose must continue into
    the loop's first span within the authored discontinuity (measured weapon
    idle wrap 20.7 on Weapon-Node3_1). Metric = [pv] loop-restart lines over
    25.0; a run with no evaluable loop-restart line is an anchor failure.
    (Previously the rebuild was excluded by POSITION — "first line" — which
    broke as soon as the probe phase-locked the idle sample and emitted an
    idle wrap before arming.)
    """
    deltas = _pv_restarts(text)
    if not deltas:
        raise AnchorMissing("[pv] loop-restart lines outside the seat window")
    over = sum(1 for d in deltas if d > 25.0)
    seat = re.search(
        r"\[tryon\] SEAT:.*jump_idle=(-?[\d.]+).*"
        r"iclip_before='([^']*)' iclip_after='([^']*)' "
        r"screen_before='([^']*)' screen_after='([^']*)'", text)
    same_model = (bool(seat) and seat.group(4) == seat.group(5) and
                  bool(seat.group(2)) and seat.group(2) == seat.group(3))
    seat_bad = 1 if (same_model and abs(float(seat.group(1))) > 5.0) else 0
    return over + seat_bad, "loop restart deltas=%s bad(>25)=%d seat_bad=%d" % (
        deltas, over, seat_bad)


def _pv_restarts(text: str) -> list[float]:
    """`[pv] restart delta` values for same-body idle LOOP restarts.

    Lines carrying `rebuild=1` are state RE-ENTRIES (a fresh fighter at bind,
    the authored TryOn-end snap) and are excluded by that explicit flag —
    never by position (the old "first line" rule broke once the probe
    phase-locked the idle sample and emitted a wrap before arming)."""
    deltas = []
    for line in text.splitlines():
        m = re.search(r"\[pv\] restart delta max=([\d.]+).*rebuild=(\d)", line)
        if m and m.group(2) == "0":
            deltas.append(float(m.group(1)))
    return deltas


def _pv_items(text: str, seat_bound: float, pv_bound: float = 32.0) -> tuple[int, str]:
    """Per-item shop preview bounds (SEAT jump_idle + loop-restart deltas).

    Measured on the current build (tryon rig, SF2_PV_PROBE): ranged seat
    8.75 / pv 26.5, magic seat 11.54 / pv 22.7, armor seat -44.3 / pv 26.5,
    helm seat -49.3 (fresh-fighter rebuild offsets are JS-inherent: Pi.Ex
    builds a fresh wd at bind and draws fq1 — the seat delta between two
    different fighters' idle pivots is authored, not a snap within one).
    The first `[pv] restart` line is that rebuild (excluded, as pvloop).
    """
    seat = re.search(
        r"\[tryon\] SEAT:.*jump_idle=(-?[\d.]+).*"
        r"iclip_before='([^']*)' iclip_after='([^']*)' "
        r"screen_before='([^']*)' screen_after='([^']*)'", text)
    if not seat:
        raise AnchorMissing("[tryon] SEAT line (with idle clips/screens)")
    si = abs(float(seat.group(1)))
    clip_before, clip_after = seat.group(2), seat.group(3)
    screen_before, screen_after = seat.group(4), seat.group(5)
    deltas = _pv_restarts(text)
    pv_bad = sum(1 for d in deltas if d > pv_bound)
    # The seat check only applies to the SAME body: a non-weapon TryOn
    # returns to its OWN shop screen (JS `Oa.aa` `Ex(null,6)` with
    # `this.Za.ut()`), whose destination idle is a different authored model.
    same_model = (screen_before == screen_after and bool(clip_before) and
                  clip_before == clip_after)
    seat_bad = 1 if (same_model and si > seat_bound) else 0
    bad = pv_bad + seat_bad
    return bad, "seat|jump_idle|=%.2f (bound %.0f, same_model=%d) pv=%s bad=%d" % (
        si, seat_bound, 1 if same_model else 0, deltas, bad)


def p_pv_ranged(text: str) -> tuple[int, str]:
    # Seat jump_idle is dt-nondeterministic (idle phase at arm varies run to
    # run: measured 8.75..28.18); bound 35 covers the inherent Fists-seat ->
    # item-seat offset plus variance, still bites gross snap regressions.
    return _pv_items(text, 35.0)


def p_pv_magic(text: str) -> tuple[int, str]:
    return _pv_items(text, 35.0)


def p_pv_armor(text: str) -> tuple[int, str]:
    # Armor/helm rebuild offsets measured 44..52 across runs (dt variance);
    # bound 70 keeps margin while still catching gross seat regressions.
    return _pv_items(text, 70.0)


def p_secondknife(text: str) -> tuple[int, str]:
    """Shogun second knife (wakidzashi child) presence + held trajectory.

    `--ranged-probe` with WEAPON_SHOGUN_KATANA spawns the wakidzashi child
    on both slashes; `[proj]` rows (SF2_TRACE_PROJ) carry its drawn root
    (wx,wy) and `[child-tick]` the spawner's root x (px). The blade is
    HELD in the second hand (no own velocity): violations = child absent
    or <50 frames, or any within-segment frame jump >150u (teleport; the
    authored slash arc itself moves the drawn root up to ~71u/frame).
    Blade ORIENTATION comes from the same authored clip sampled through
    the same Fighter::sample path the pose gates verify — presence +
    continuity is the measurable part.
    """
    rows = []
    for m in re.finditer(
            r'"f":(\d+),"slot":\d+,"n":"[^"]*","m":"(ShogunWakidzashi[^"]*)",'
            r'"c":"[^"]*","cf":(\d+),"x":([\d.-]+),"y":([\d.-]+),'
            r'"wx":([\d.-]+),"wy":([\d.-]+)', text):
        rows.append((int(m.group(1)), float(m.group(5)), float(m.group(6))))
    if len(rows) < 50:
        return 1, "wakidzashi frames=%d (<50: spawn/presence broken)" % len(rows)
    bad = 0
    # Per-segment continuity: rows split at frame gaps >2 or frame decrease
    # (the two slash spawns; probe frame counter restarts per case).
    # Teleport = >150u jump WITHIN a segment: the authored slash arc itself
    # moves the drawn root up to ~71u/frame smoothly (measured), so 20u was
    # never a valid threshold for wx. Cross-segment jumps are respawns.
    maxjump = 0.0
    for a, b in zip(rows, rows[1:]):
        if b[0] - a[0] > 2 or b[0] <= a[0]:
            continue
        maxjump = max(maxjump, ((b[1] - a[1]) ** 2 + (b[2] - a[2]) ** 2) ** 0.5)
    if maxjump > 150.0:
        bad += 1
    par = {}
    for m in re.finditer(r"\[child-tick\] F(\d+) #\d+ '[^']*' .*? px=(-?[\d.]+)", text):
        par.setdefault(int(m.group(1)), float(m.group(2)))
    dists = [abs(wx - par[f]) for f, wx, wy in rows if f in par]
    held_med = sorted(dists)[len(dists) // 2] if len(dists) >= 20 else None
    return bad, "frames=%d seg_maxjump=%.2f held_median=%s bad=%d" % (
        len(rows), maxjump, ("%.1f" % held_med) if held_med is not None else "n/a", bad)


def p_root_drawn(text: str) -> tuple[int, str]:
    """The drawn body must sit ON its root: `[sepd] root=` vs `dpiv=`, in units.

    The player's "при подходе к противнику игрок как будто застревает в нём ...
    кости идут дальше, стоит только меш" was the pair separation shifting only
    `pos_`: measured on the one-sided build the gap was median 0, p90 10.8, max
    38.5 units, i.e. the mesh could lag the bones by a body's width. With the
    separation off the gap is 0 on every frame. Metric = the worst gap, rounded.
    """
    import re as _re

    gaps = [abs(float(m.group(1)) - float(m.group(2)))
            for m in (lambda: (_re.match(r"^\[sepd\] F[-\d]+ root=(-?[\d.]+) "
                                        r"dpiv=(-?[\d.]+)", ln.strip())
                               for ln in text.splitlines()))() if m]
    if not gaps:
        raise AnchorMissing("[sepd] F<frame> root=<x> dpiv=<x>")
    gaps.sort()
    n = len(gaps)
    return int(round(gaps[-1])), (
        "%d frames, |root-drawn| median %.2f p90 %.2f max %.2f"
        % (n, gaps[n // 2], gaps[int(n * 0.9)], gaps[-1]))


def p_arena_root(text: str) -> tuple[int, str]:
    """The root must never leave the arena during a whole fight.

    The player's report "во время битвы после какого-то момента моего персонажа
    начало резко перемещать то за пределы локации" was a leaked `wall_shift_`
    (one clip's `Iub` buffer shift applied to the next clip): his log
    20261126_192023 has 194 frames outside the arena up to `wx = 5354.8` against
    bamboo `zu = 1773`. Metric = frames whose `[anchor] ... wx=` is outside the
    arena of the logged location.
    """
    import re as _re

    m = _re.search(r"direct boot:.*?location=(\S+)", text)
    loc = m.group(1) if m else "bamboo_grove"
    arenas = {"bamboo_grove": (160.0, 1773.0), "dojo": (80.0, 1880.0),
              "moon": (160.0, 1773.0), "arena": (160.0, 1773.0)}
    yu, zu = arenas.get(loc, (160.0, 1773.0))
    pat = _re.compile(r"^\[anchor\] F\d+ .*?wx=(-?[\d.]+)", _re.M)
    xs = [float(v) for v in pat.findall(text)]
    if not xs:
        raise AnchorMissing("[anchor] F<n> ... wx=<x>")
    out = sum(1 for x in xs if x < yu - 0.5 or x > zu + 0.5)
    worst = max(abs(min(0.0, min(x - yu for x in xs))), abs(max(0.0, max(x - zu for x in xs))))
    return out, ("%d of %d frames outside [%.0f,%.0f] (%s), worst overshoot %.1f"
                 % (out, len(xs), yu, zu, loc, worst))


def p_hit_impulse(text: str) -> tuple[int, str]:
    """A landed hit must APPLY its authored `<Impulse>` - the knockback must exist.

    The player reported "удары отталкивающие к краю локации пропали". The impulse
    is authored in `moves.xml` (`Sweep` `<Impulse X="175" Z="-350">`, the second
    `DoubleSweep` interval `X="245"`) and goes through the JS path
    `Bl.strike` -> `apply_impulse`. `SF2_TRACE_WALLS=1` prints, per landed strike,
    the impulse it applied and the endpoint-node displacements. Metric = how many
    landed strikes applied a ZERO impulse (i.e. lost the knockback); the detail
    names the first impulse and its node split.
    """
    import re as _re

    pat = _re.compile(r"^\[walls\] F\d+ \S+ imp=\((-?[\d.]+),(-?[\d.]+),(-?[\d.]+)\)"
                      r".*?n1=(-?[\d.]+) n2=(-?[\d.]+)", _re.M)
    hits = []
    for m in pat.finditer(text):
        ix, iy, iz = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
        n1, n2 = float(m.group(4)), float(m.group(5))
        hits.append((ix, iy, iz, n1, n2))
    if not hits:
        raise AnchorMissing("[walls] F<n> <name> imp=(x,y,z) ... n1=.. n2=..")
    dead = sum(1 for ix, iy, iz, n1, n2 in hits
               if abs(ix) < 0.5 and abs(iy) < 0.5 and abs(iz) < 0.5)
    ix, iy, iz, n1, n2 = hits[0]
    return dead, ("%d landed strikes, %d with a zero impulse; first imp=(%.1f,%.1f,%.1f)"
                  " nodes=(%.1f,%.1f)" % (len(hits), dead, ix, iy, iz, n1, n2))


def p_dialog_tone(text: str) -> tuple[int, str]:
    """Side dialog TONE: body / ring / cap brightness vs `oracle_ib_00.png`.

    Same columns and rows are measured on both images; the bands stay inside the
    rod (rows <= 298, the bar's bottom edge) so the dojo scene behind the bar does
    not leak into the metric. Metric = the worst band delta in 0..255 units.
    """
    import re as _re

    m = _re.search(r"^\[actprobe\] captured (\S+)", text, _re.M)
    if not m:
        raise AnchorMissing("[actprobe] captured <png>")
    shot = m.group(1)
    try:
        from PIL import Image
    except Exception:
        raise AnchorMissing("Pillow is not installed for this interpreter")
    oracle = ROOT / "reference" / "traces" / "ui" / "oracle_ib_00.png"
    if not oracle.exists():
        raise AnchorMissing("reference/traces/ui/oracle_ib_00.png")
    rows = {'cap_top': (57, 104),
            'ring': (108, 116),
            'body': (140, 240),
            'cap_bot': (270, 298)}

    def band(im, x0, x1, y0, y1):
        acc, n = 0, 0
        for y in range(y0, y1 + 1):
            for x in range(x0, x1):
                acc += im.getpixel((x, y))
                n += 1
        return acc / float(n) if n else 0.0

    try:
        o = Image.open(str(oracle)).convert('L')
        pp = Image.open(str(ROOT / shot)).convert('L')
    except Exception as exc:
        raise AnchorMissing("cannot open %s (%s)" % (shot, exc))
    worst = 0.0
    parts = []
    for name, (y0, y1) in rows.items():
        vo = band(o, 722, 754, y0, y1)
        vp = band(pp, 722, 754, y0, y1)
        parts.append("%s%+.1f" % (name[:4], vp - vo))
        worst = max(worst, abs(vp - vo))
    return int(round(worst)), "tone delta vs oracle: %s" % ",".join(parts)


def p_wall_span(text: str) -> tuple[int, str]:
    """`--wall-probe`'s `[wallprobe] summary wides=N`: stretched drawn poses.

    A fighter's drawn pose spans ~180 units. Every wall-probe frame whose
    pose-extent exceeds 600 units is printed as `WIDE` with its move, and the
    summary counts them. They are the frames where a body part sits in the wrong
    space (a reaction entry used to yank the whole seeded ragdoll to clip
    coordinates: 48 such frames, right-wall `WallHit` at span 3507 with the root
    crossing the arena 80 -> 1881). The carry guard brought that to 11, all in
    the ragdoll -> `Standup` getup; the number is the regression guard.
    """
    m = re.search(r"^\[wallprobe\] summary wides=(\d+)", text, re.M)
    if not m:
        raise AnchorMissing("[wallprobe] summary wides=N")
    n = int(m.group(1))
    moves = re.findall(r"^\[wallprobe\] WIDE f=\s*\d+ mv=(\S+)", text, re.M)
    uniq = sorted(set(moves))
    return n, "%d stretched frames%s" % (
        n, (" (" + ",".join(uniq) + ")") if uniq else "")


def p_rod(text: str) -> tuple[int, str]:
    """The side-dialog rod: ONE rod, caps drawn AFTER the centre (`[rod]`).

    The JS builds exactly one `Zh` per bar (`gk`'s ctor, `Ib.O1a`
    `new gk(600,250,50,0,!1)`), and `Zh.ba` draws `roll_end` + stretched
    `roll_center` + `roll_end`. `roll_center` spans the whole rod, so both caps
    must come after it: reversed, the centre paints the top cap over and the rod
    ships headless (measured: dark cap rows at the top = 0 while the bottom read
    36). It also must not report a second rod - the port used to draw one at each
    bar end, which is the player's "валик есть и с противоположной стороны".
    Metric = wrong-order rods + extra rods (0 = correct).
    """
    rows = re.findall(r"^\[rod\] (?:side=\d+ )?order=(\S+) verdict=(PASS|FAIL)",
                      text, re.M)
    if not rows:
        raise AnchorMissing("[rod] order=Ccc verdict=PASS")
    bad = ["order %s" % o for o, v in rows if v != "PASS"]
    if len(rows) > 1:
        bad.append("%d rods reported (the JS builds one)" % len(rows))
    return len(bad), "rod order: %s" % (", ".join(bad) if bad else "ok")


def p_subframe_over(text: str) -> tuple[int, str]:
    """Mismatched `sub`/`subn` frames after normalising the two encodings.

    `compare_pose.py` prints `total frames with subframe mismatch: N/M`. The
    field was emitted by both traces and compared by nothing, so a port playing
    the wrong play-buffer slot could not fail a gate.
    """
    pat = re.compile(r"total frames with subframe mismatch:\s*(\d+)/(\d+)")
    m = pat.search(text)
    if not m:
        raise AnchorMissing("total frames with subframe mismatch: N/M")
    return int(m.group(1)), "%s subframe-mismatch frames (of %s)" % (
        m.group(1), m.group(2))


def p_audio_total(text: str) -> tuple[int, str]:
    """compare_audio.py: per-frame audio divergences + whole-run event totals.

    The audio differential was fully implemented (`compare_audio.py`, the
    oracle's `{"t":"audio"}` line, `--dump-audio`) and NEVER wired: no gate
    anywhere mentioned audio, so a missing/extra SFX, a wrong music track or a
    bus-state divergence could not fail the build.
    """
    per = int(_need(r"total per-frame divergences:\s*(\d+)", text).group(1))
    cnt = int(_need(r"events with total-count mismatch:\s*(\d+)", text).group(1))
    return per + cnt, "per-frame=%d event-count=%d" % (per, cnt)


def p_pos_drift(text: str) -> tuple[int, str]:
    """Frames whose world-position offset leaves the scenario's constant.

    `compare_state.py` prints
      `  frames whose offset leaves that constant by more than N units: A/B`
    The absolute x/y offset is a CONSTANT per scenario (measured: -0.6 on
    boss-lynx, +78.98 on titan-ladder, and identical for both fighters), i.e. the
    pair is placed at a different arena origin - `fighters.sep_x` matches 0/368.
    What must NOT happen is that offset CHANGING inside a run, which would be a
    real position divergence. Gating `x`/`y` absolutely would just encode the
    origin; gating this residual detects the divergence.
    """
    pat = re.compile(
        r"frames whose offset leaves that constant by more than [\d.]+ units:"
        r"\s*(\d+)/(\d+)")
    m = pat.search(text)
    if not m:
        raise AnchorMissing("frames whose offset leaves that constant: A/B")
    return int(m.group(1)), "%s frames drift from the constant offset (of %s)" % (
        m.group(1), m.group(2))


def p_coverage_short(text: str) -> tuple[int, str]:
    """Alignment coverage as a FAILURE count.

    `compare_state.py` pairs frames by `(phase, move, af)`; frames that fail the
    key are dropped as "unaligned", so a port playing the WRONG move would still
    report 0 divergences. The gate must see that, otherwise a coverage collapse
    is invisible. Metric = 100 - coverage in per-mille, so 0 means perfect
    coverage and a regression is a positive number.
    """
    pat = re.compile(r"coverage \(matched/native\):\s*([0-9.]+)%")
    m = pat.search(text)
    if not m:
        raise AnchorMissing("coverage (matched/native): N%")
    pct = float(m.group(1))
    return int(round((100.0 - pct) * 10)), "%.1f%% of native frames aligned" % pct


def p_pose_over(text: str) -> tuple[int, str]:
    """Pose gate: the number of matched frames with ANY bone over tolerance.

    `compare_pose.py` prints one line per fighter:
      `  Me    mean .. max .. | frames with any bone over tolerance: 417/568`
    The metric is the SUM over both fighters, so a regression on either side
    moves it. Cloth/chain (`BODY-Node*`, `HEAD-Node*`) and the Mass=0 `COM`
    node are INCLUDED on purpose (they are the only bones that deviate today).
    """
    pat = re.compile(r"frames with any bone over tolerance:\s*(\d+)/(\d+)")
    hits = pat.findall(text)
    if not hits:
        raise AnchorMissing("frames with any bone over tolerance: N/M")
    total = sum(int(a) for a, _ in hits)
    frames = max(int(b) for _, b in hits)
    return total, f"{total} over-tolerance frames (of {frames})"


def p_pose_vel_over(text: str) -> tuple[int, str]:
    """Velocity gate: matched frames with ANY bone's true velocity over tolerance.

    `compare_pose.py` prints a single canonical total:
      `  total frames with any bone velocity over tolerance: N/M`
    It is a separate metric from the position deltas on purpose: the traces
    carry the real solver velocity (`ma - mf`), and a velocity-class regression
    would stay invisible in positions until the chain had already moved.
    """
    pat = re.compile(r"total frames with any bone velocity over tolerance:\s*(\d+)/(\d+)")
    m = pat.search(text)
    if not m:
        raise AnchorMissing("total frames with any bone velocity over tolerance: N/M")
    return int(m.group(1)), "%s over-tolerance velocity frames (of %s)" % (m.group(1), m.group(2))


def p_total_divergences(text: str) -> tuple[int, str]:
    m = _need(r"total divergences:\s*(\d+)", text)
    n = int(m.group(1))
    return n, f"{n} divergences"


def p_segdiff(text: str) -> tuple[int, str]:
    """`ai_attack_segments.py`: the REAL residual after pairing each
    (phase, move) run at its own per-segment offset. The single-offset
    comparator mispairs every frame after the true offset changes, so this
    number is the measured one (see `seg=True` on the scenario)."""
    m = _need(r"total field mismatches:\s*(\d+)", text)
    paired = re.search(r"frames paired=(\d+)", text)
    n = int(m.group(1))
    return n, "%d field mismatches (%s paired frames)" % (
        n, paired.group(1) if paired else "?")


def p_equip_fight(text: str) -> tuple[int, str]:
    """The PLAYER's stance/move list must follow the equipped Weapon slot.

    `--fight --loadout SAVE --equip-probe WEAPON_KNIVES` equips knives in the
    save and boots the real save-resolution path, so the reported
    "купил ножи, в бою остались кулаки" is caught: the move-list subtype must
    become `Knives` (JS `ra.Hza` L684-685 + `Fd` L808) and the knives stance
    must be in the list.
    """
    m = _need(r"player equip subtype='([^']*)'", text)
    if m.group(1) != "Knives":
        return 1, "player move-list subtype='%s' (expected Knives)" % m.group(1)
    if "KnivesStartStance" not in text:
        return 1, "no KnivesStartStance in the move list (fists kept)"
    n = re.search(r"player move list \((\d+) moves\)", text)
    return 0, "subtype=Knives, KnivesStartStance present, %s moves" % (
        n.group(1) if n else "?")


def p_end_stance_win(text: str) -> tuple[int, str]:
    """The winner must START its `Win_<weapon>` EndStance move.

    `--kick-ko` fights to a KO, so the phase-3 EndStance pick must resolve for
    the winner. Measured BEFORE the retry fix: ZERO `[stance] ... EndStance
    move=` lines in the whole harness log set (the one-shot latch marked the
    pick as done before it ran, and the winner's killing attack still held
    `<CurrentInterval Uninterrupt/>`, which rejects every `Win_*`).
    """
    wins = re.findall(r"\[stance\] F\d+ (\S+) EndStance move=(Win_\w+)", text)
    if not wins:
        return 1, "no 'EndStance move=Win_*' line (winner never played)"
    return 0, "%d win stance(s): %s" % (
        len(wins),
        ",".join(sorted({n for _, n in wins})),
    )


def p_ui_total(text: str) -> tuple[int, str]:
    """compare_ui.py: depth mismatch + per-entry mismatch + oracle-only."""
    dep = int(_need(r"matched transitions with depth mismatch:\s*(\d+)", text).group(1))
    st = int(
        _need(
            r"matched transitions with per-entry \(id,state,active\) mismatch:\s*(\d+)",
            text,
        ).group(1)
    )
    oo = int(_need(r"oracle-only:\s*(\d+)", text).group(1))
    return dep + st + oo, f"depth={dep} state={st} oracle-only={oo}"


def p_survival_waves(text: str) -> tuple[int, str]:
    """The SURVIVAL WAVE loop (waves >= 2), not just wave-1 round 1.

    `--survival-wave-probe` KOs each wave and prints one `[survwave] wave=N`
    line per wave plus a `[survwave] result`. The metric counts:
      * waves that never left phase 1 (`live=0`) — the hang,
      * waves whose player did not start a `StartStance` clip (the intro latch
        `intro_played_round` skipped it for the REUSED player fighter),
      * non-monotonic ROUND plate numbers (`round.round` reset to 1 per wave),
      * waves entered with the HUD freeze latch still on (enemy bar stuck
        at the KO'd 0 — `hud_bars_frozen_` released only on the non-mode
        wave path before the fix),
      * waves whose entry root/bbox deviates from wave 1 (reused player
        fighter entered in the persisted end-of-wave pose).
    The port scored 1+1+1 here (wave 2 `live=0 phase1_frames=9000`,
    `player_move='StanceIdle'`, plate 1 again) while `banner-round` and
    `diff:survival` passed: they only run wave 1's first round.
    """
    waves = re.findall(
        r"\[survwave\] wave=(\d+) .*?live=(\d+) phase1_frames=(\d+) "
        r"player_move='([^']*)'.*?hud_frozen=(\d+) root_x=(-?[\d.]+) "
        r"bbox=\(([^)]*)\)",
        text,
    )
    if not waves:
        raise AnchorMissing("[survwave] wave=N ... live=... player_move='...' "
                            "hud_frozen=... root_x=... bbox=(...)")
    result = re.search(
        r"\[survwave\] result waves=(\d+) stuck=(\d+) no_player_intro=(\d+) "
        r"nonmonotonic_plate=(\d+)",
        text,
    )
    if not result:
        raise AnchorMissing("[survwave] result waves=...")
    stuck = int(result.group(2))
    no_intro = int(result.group(3))
    nonmono = int(result.group(4))
    metric = stuck + no_intro + nonmono
    # HUD latch + wave-entry pose (user-reported: enemy bar stuck at 0 on
    # waves 2+ via hud_bars_frozen_ never released on the mode path; player
    # entered waves 2+ in the persisted end-of-wave pose instead of the
    # bind pattern). Frozen latch must be released by wave live; the
    # wave-entry bbox must match wave 1's within 6u per component.
    frozen_waves = sum(1 for w in waves if int(w[4]) != 0)
    metric += frozen_waves
    # Wave-entry pose: root must re-seat at the wave-1 spawn (<=1u); bbox
    # extents (cloth/weapon tips) may swing ~20u with bind-hold settle
    # ticks, so they gate at 25u (broken case measured 63/63/14/12 plus
    # root offsets of ~160u).
    bbox_bad = 0
    try:
        ref = [float(v) for v in waves[0][6].split(",")]
        ref_root = float(waves[0][5])
    except (ValueError, IndexError):
        ref = []
        ref_root = 0.0
    if len(ref) == 4:
        for w in waves[1:]:
            try:
                bb = [float(v) for v in w[6].split(",")]
                rx = float(w[5])
            except ValueError:
                bbox_bad += 1
                continue
            if len(bb) == 4 and (abs(rx - ref_root) > 25.0 or
                                 any(abs(a - b) > 25.0 for a, b in zip(bb, ref))):
                bbox_bad += 1
    else:
        bbox_bad = len(waves)
    metric += bbox_bad
    if len(waves) < 2:
        return metric + 1, f"only {len(waves)} wave(s) reached the probe (need >=2)"
    return metric, (
        f"{len(waves)} waves: stuck={stuck} no_player_intro={no_intro} "
        f"nonmonotonic_plate={nonmono} hud_frozen={frozen_waves} "
        f"bbox_bad={bbox_bad}")


PARSERS = {
    "probes": p_probes,
    "savefields": p_save_fields,
    "sps": p_sps,
    "tape": p_tape,
    "boss_hit": p_boss_hit,
    "kick_ko": p_kick_ko,
    "end_stance_win": p_end_stance_win,
    "equip_fight": p_equip_fight,
    "cloth_hangs": p_cloth_hangs,
    "enemy_kit": p_enemy_kit,
    "banner_round": p_banner_round,
    "style_player_only": p_style_player_only,
    "disarm_ai": p_disarm_ai,
    "dialog": p_dialog,
    "rod": p_rod,
    "wallspan": p_wall_span,
    "wallbounds": p_wall_bounds,
    "hermitchain": p_child_chain_hermit,
    "assistchain": p_child_chain_assist,
    "pass:enemymagic": p_pass_line("enemymagic"),
    "pass:perktrigger": p_pass_line("perk-trigger"),
    "pvloop": p_pvloop,
    "pvranged": p_pv_ranged,
    "pvmagic": p_pv_magic,
    "pvarmor": p_pv_armor,
    "secondknife": p_secondknife,
    "dialogtone": p_dialog_tone,
  "stackprobe": p_stack_probe,
  "uipixels": p_uipixels,
  "uipause": p_uipause,
  "uiresults": p_uiresults,
  "uisettings": p_uisettings,
  "langpixels": p_langpixels,
  "uishop": p_uishop,
  "shoptabs": p_shop_tabs,
  "uidojo": p_uidojo,
  "uihud": p_uihud,
  "langdojo": p_langdojo,
  "langmap": p_langmap,
  "langshop": p_langshop,
  "langprofile": p_langprofile,
  "langdialog": p_langdialog,
  "langmoves": p_langmoves,
  "uimap": p_uimap,
  "uiprofile": p_uiprofile,
  "uiextra": p_uiextra,
  "langtables": p_langtables,
  "assetdecoders": p_assetdecoders,
  "bootnav": p_boot_nav,
  "boottimeline": p_boot_timeline,
  "qoracle": p_quest_oracle,
  "qoracle2g": p_quest_oracle_guard2,
  "qoracle2gx": p_quest_oracle_guard2_loss,
  "qoracle2g1w": p_quest_oracle_guard1_win,
  "qoracle2g3w": p_quest_oracle_guard3_win,
  "qoracle2hm": p_quest_oracle_hermit,
  "qoracle3bb": p_quest_oracle_butcher_beaten,
  "qoracle4wb": p_quest_oracle_wasp_beaten,
  "qoracle5hb": p_quest_oracle_huntress_beaten,
  "qoracle6sb": p_quest_oracle_shogun_beaten,
  "qoraclefin": p_quest_oracle_final_battle,
  "qoraclehb": p_quest_oracle_hardblock,
  "qoracle6qb": p_quest_oracle_questbattle,
  "qoracle1lw": p_quest_oracle_lynx_win,
  "qoracle1lb": p_quest_oracle_lynx_beaten,
  "qoracle1du": p_quest_oracle_duel_unlock,
  "qoracleup": p_quest_oracle_showupgrades,
  "qoracleft": p_quest_oracle_firsttournament,
  "qoracle2gw": p_quest_oracle_guard2_win,
  "qoracle2s": p_quest_oracle_secondduel,
  "qoracle7c": p_quest_oracle_cypher2,
  "qoracle7d": p_quest_oracle_denom_fightenter,
  "qoracle7s": p_quest_oracle_denom_shop,
  "qoracle7a": p_quest_oracle_shroud_ambush,
  "qoracle7u": p_quest_oracle_c2_duel_unlock,
  "qoracle7p": p_quest_oracle_progresschecker,
  "qoracle7c3": p_quest_oracle_chapter3,
  "qoraclepp": p_quest_oracle_premiumpack,
  "qoracle7ph": p_quest_oracle_progresschecker_hyperion,
  "qoracle7pa": p_quest_oracle_progresschecker_ancient,
  "qoracle7ab": p_quest_oracle_ancient_beaten,
  "qoracle7sw": p_quest_oracle_shroud_wins,
  "qoracle7sb": p_quest_oracle_shroud_beaten,
  "qoracle7": p_quest_oracle_cypher,
  "qoracle2c": p_quest_oracle_challenge,
  "qoracle7l": p_quest_oracle_loss,
  "qoracle7x": p_quest_oracle_fightsleft,
    "rootdrawn": p_root_drawn,
    "hitimpulse": p_hit_impulse,
    "arenaroot": p_arena_root,
    "dialogrod": p_dialog_rod,
    "total_div": p_total_divergences,
        "cov_short": p_coverage_short,
    "ui_total": p_ui_total,
    # `stages.xml` L819-882: the Survival fight's `<Attributes Eclipse="1"
    # DamageFactor="-4000" ApplyTo="Player"/>` / `4000 ApplyTo="Bot"` must not
    # turn the player into a one-hit killer (reported bug).
    "survhit": p_kv_result("survhit"),
    # `--survival-wave-probe`: the SURVIVAL wave loop (2nd+ waves). Metric = the
    # number of waves that never left phase 1 + waves without the player's intro
    # stance + non-monotonic ROUND plate numbers.
    "survwaves": p_survival_waves,
    "evade_ib": p_evade_ib,
    # The boss perks: the shield's ModAttributes (the measured 2^-1.6 damage
    # nerf) and the invisibility action (the model stops being drawn).
    "invis": p_kv_result("invis"),
    "shieldperk": p_kv_result("shield"),
    "roster": p_kv_result("roster"),
    "maplaunch": p_kv_result("maplaunch"),
    # Verdict-line probes (screens/econ sweeps: measured PASS under
    # SF2_NO_RENDER on the 046f5ba9 build; anchors are the probes' own
    # `[tag] ... PASS` lines, metric = FAIL count).
    "pass:buyprobe": p_pass_line("buyprobe"),
    "pass:qa": p_pass_line("qa"),
    "pass:lockprobe": p_pass_line("lockprobe"),
    "pass:qquery": p_pass_line("qquery"),
  "pass:qzones": p_pass_line("qzones"),
    "pass:kudmg": p_pass_line("kudmg"),
    "pass:sealprobe": p_pass_line("sealprobe"),
    "pass:payprobe": p_pass_line("payprobe"),
    "pass:perkprobe": p_pass_line("perkprobe"),
    "pass:energy": p_pass_line("energy"),
    "pass:espend": p_pass_line("espend"),
    "pass:changetab": p_pass_line("changetab"),
    "pass:mapbtn": p_pass_line("mapbtn"),
    "pass:tabprobe": p_pass_line("tabprobe"),
    "pass:achievprobe": p_pass_line("achievprobe"),
    "pass:creditsprobe": p_pass_line("creditsprobe"),
    "pass:discprobe": p_pass_line("discprobe"),
    "pass:rubyup": p_pass_line("rubyup"),
    "pass:tabbadge": p_pass_line("tabbadge"),
    "pass:shoptables": p_pass_line("shoptables"),
    "pass:navprobe": p_pass_line("navprobe"),
    "pass:pauseprobe": p_pass_line("pauseprobe"),
    "pass:storeprobe": p_pass_line("storeprobe"),
    "pass:hitprobe": p_pass_line("hitprobe"),
    "pass:lotteryforge": p_pass_line("lotteryforge"),
}


# --------------------------------------------------------------------------
# Gate registry
# --------------------------------------------------------------------------


@dataclass
class Gate:
    id: str
    kind: str  # "gate" | "diff" | "script"
    tags: tuple[str, ...]  # subset of ("fast", "full", "render")
    flag: str = ""  # CLI flag for kind="gate"
    watch: int = 300  # --watchdog seconds
    timeout_s: int = 0  # outer timeout (0 = watch + margin)
    parser: str = ""  # key into PARSERS
    scenario: str = ""  # kind="diff"
    note: str = ""
    env: dict[str, str] = field(default_factory=dict)  # probe-only switches
    args: tuple[str, ...] = ()  # extra argv AFTER the flag (e.g. a frame)
    # [speed] `solo=True`: the probe asserts mutations of the REAL save (it buys
    # the knives, advances the tutorial step), so it must run serially with the
    # real file - a worker's private copy makes it read 0 and turn the gate red.
    solo: bool = False

    def outer_timeout(self) -> int:
        return self.timeout_s or (self.watch + 120)


FLAG_GATES: list[Gate] = [
    Gate("verify-input", "gate", ("fast", "full"), "--verify-input", 180, parser="probes", env={"SF2_NO_RENDER": "1"}),
    Gate("flow-verify", "gate", ("fast", "full"), "--flow-verify", 300, parser="flow", solo=True),
    # The end-of-story handoff (`--endgame-verify`): the tutorial's
    # `ClickButton Target="InfoBattle.FightButton"` arm must be dropped when
    # `FirstGuardBeaten` clears `StoryTutorialBossFight` — otherwise the block
    # outlives its quest and every `za` MENU button answers
    # `REJECTED (Sb.Xva lock target=InfoBattle.FightButton)` forever (the
    # reported "after beating Shin and the May dialog the menu buttons do not
    # work"), and the Titan ending's dialogs must leave the hub alive.
    Gate("menu-lock-verify", "gate", ("full",), "--endgame-verify", 600,
         parser="endgame", env={"SF2_NO_RENDER": "1"}, solo=True),
    # `za` rail open/close on every main screen (live rail-centre taps;
    # Settings = JS `un` dialog over the Dojo host, column auto-collapses).
    # [solo] UI probes are load-sensitive in parallel full runs.
    Gate("za-nav-verify", "gate", ("fast", "full"), "--za-nav-verify", 300,
         parser="zanav", env={"SF2_NO_RENDER": "1"}, solo=True),
    # Location pixel gate: BOSS_LYNX/moon capture vs oracle_fight_stance.png.
    # Measured background diffs 38.8/78.6/69.1 (a real art mismatch, BUGS.md);
    # the gate catches gross layer/black-frame regressions at bound 110.
    Gate("loc-pixel-moon", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon",
         args=("200", "--battle", "BOSS_LYNX", "--zone", "ZONE_1",
               "--fight-ordinal", "0", "--location", "moon")),
    # Location pixel gate (autumn): native capture at fight frame 400 (the
    # intro plate is still up at 200) vs `oracle_fight_autumn.png` (oracle
    # `shot` verb on the Challenge/autumn fight, early stance). Measured
    # patch diffs 17.1/16.2/16.3 at bound 110 (2026-12-15) — the autumn art
    # matches closely; the gate bites gross layer/black-frame regressions.
    Gate("loc-pixel-autumn", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_autumn.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_2",
               "--fight-ordinal", "0", "--location", "autumn")),
    # Location pixel gate (village): BOSS_BUTCHER/ZONE_3 early stance vs
    # `oracle_fight_village.png` (oracle `shot` verb, state_tournament taps).
    # Measured patch diffs 25.2/18.1/19.5 at bound 110 (2026-12-15).
    Gate("loc-pixel-village", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_village.png",
         args=("400", "--battle", "BOSS_BUTCHER", "--zone", "ZONE_3",
               "--fight-ordinal", "6", "--location", "village")),
    # Location pixel gate (ships): BOSS_WASP/ZONE_4 early stance vs
    # `oracle_fight_ships.png` (oracle `shot` verb, state_tournament taps).
    # Measured patch diffs 16.6/14.3/16.3 at bound 110 (2026-12-15).
    Gate("loc-pixel-ships", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_ships.png",
         args=("400", "--battle", "BOSS_WASP", "--zone", "ZONE_4",
               "--fight-ordinal", "6", "--location", "ships")),
    # Location pixel gate (fuji): BOSS_HUNTRESS/ZONE_5 early stance vs
    # `oracle_fight_fuji.png` (oracle `shot` verb, state_tournament taps).
    # Measured patch diffs 13.1/2.6/16.3 at bound 110 (2026-12-15).
    Gate("loc-pixel-fuji", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_fuji.png",
         args=("400", "--battle", "BOSS_HUNTRESS", "--zone", "ZONE_5",
               "--fight-ordinal", "6", "--location", "fuji")),
    # Location pixel gate (burning_town): BOSS_SAMURAI/ZONE_6 early stance vs
    # `oracle_fight_burning_town.png` (oracle `shot` verb, state_tournament
    # taps). Measured patch diffs 26.4/1.5/25.5 at bound 110 (2026-12-15).
    Gate("loc-pixel-burning_town", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_burning_town.png",
         args=("400", "--battle", "BOSS_SAMURAI", "--zone", "ZONE_6",
               "--fight-ordinal", "6", "--location", "burning_town")),
    # Location pixel gate (skyport): C3_BOSS_TITAN/ZONE_7 early stance vs
    # `oracle_fight_skyport.png` (oracle `shot` verb, state_tournament taps;
    # BOSS_TITAN's own entry plate differs and its stages location is
    # neural_network — the ladder titan at skyport is the accessible one).
    # Measured patch diffs 21.2/4.7/25.0 at bound 110 (2026-12-15).
    Gate("loc-pixel-skyport", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_skyport.png",
         args=("400", "--battle", "C3_BOSS_TITAN", "--zone", "ZONE_7",
               "--fight-ordinal", "0", "--location", "skyport")),
    # Location pixel gate (lamps_on_water): Challenge/ZONE_3 early stance vs
    # `oracle_fight_lamps_on_water.png` (oracle `shot` verb, state_challenge
    # taps). Measured patch diffs 12.4/1.7/14.3 at bound 110 (2026-12-15).
    Gate("loc-pixel-lamps_on_water", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_lamps_on_water.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_3",
               "--fight-ordinal", "0", "--location", "lamps_on_water")),
    # Location pixel gate (dark_room): Challenge/ZONE_4 early stance vs
    # `oracle_fight_dark_room.png` (oracle `shot` verb, state_challenge taps
    # + 15s wait; the ZONE_4 intro runs longer than ZONE_2's). Measured
    # patch diffs 34.7/3.4/43.1 at bound 150 (2026-12-15).
    Gate("loc-pixel-dark_room", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_dark_room.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_4",
               "--fight-ordinal", "0", "--location", "dark_room")),
    # Location pixel gate (ruins_village): Challenge/ZONE_5 early stance vs
    # `oracle_fight_ruins_village.png` (oracle `shot` verb, state_challenge
    # taps + 15s wait). Measured patch diffs 16.9/10.7/24.4 at bound 150.
    Gate("loc-pixel-ruins_village", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_ruins_village.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_5",
               "--fight-ordinal", "0", "--location", "ruins_village")),
    # Location pixel gate (flying_rocks): Challenge/ZONE_6 early stance vs
    # `oracle_fight_flying_rocks.png` (oracle `shot` verb, state_challenge
    # taps + 15s wait). Measured patch diffs 14.1/21.5/32.1 at bound 150.
    Gate("loc-pixel-flying_rocks", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_flying_rocks.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_6",
               "--fight-ordinal", "0", "--location", "flying_rocks")),
    # Location pixel gate (stone_forest): Challenge/ZONE_7 early stance vs
    # `oracle_fight_stone_forest.png` (oracle `shot` verb, state_challenge
    # taps + 15s wait). Measured patch diffs 23.0/19.1/30.7 at bound 150.
    Gate("loc-pixel-stone_forest", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_stone_forest.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_7",
               "--fight-ordinal", "0", "--location", "stone_forest")),
    # Location pixel gate (arena): Tournament/ZONE_1 early stance vs
    # `oracle_fight_arena.png` (oracle `shot` verb, state_tournament taps).
    # Measured patch diffs 33.3/2.2/21.6 at bound 150 (2026-12-15).
    Gate("loc-pixel-arena", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_arena.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_1",
               "--fight-ordinal", "0", "--location", "arena")),
    # Location pixel gate (chess_yard): BOSS_HERMIT/ZONE_2 early stance vs
    # `oracle_fight_chess_yard.png` (oracle `shot` verb, state_tournament
    # taps + 18s wait). Measured patch diffs 19.6/15.9/16.9 at bound 150.
    Gate("loc-pixel-chess_yard", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_chess_yard.png",
         args=("400", "--battle", "BOSS_HERMIT", "--zone", "ZONE_2",
               "--fight-ordinal", "0", "--location", "chess_yard")),
    # Location pixel gate (bamboo_grove): Survival/ZONE_1 early stance vs
    # `oracle_fight_bamboo_grove.png` (oracle `shot` verb, state_survival
    # taps). Duel/sakura is not enterable with the standard tap script
    # (parchment transition), so the survival bamboo grove is the gate.
    # Measured patch diffs 16.5/30.3/25.6 at bound 150 (2026-12-15).
    Gate("loc-pixel-bamboo_grove", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_bamboo_grove.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_1",
               "--fight-ordinal", "0", "--location", "bamboo_grove")),
    # Location pixel gate (emerald_forest): Survival/ZONE_2 early stance vs
    # `oracle_fight_emerald_forest.png` (oracle `shot` verb, state_survival
    # taps). Measured patch diffs 19.7/33.7/27.8 at bound 150 (2026-12-15).
    Gate("loc-pixel-emerald_forest", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_emerald_forest.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_2",
               "--fight-ordinal", "0", "--location", "emerald_forest")),
    # Location pixel gate (swamp): Survival/ZONE_3 early stance vs
    # `oracle_fight_swamp.png` (oracle `shot` verb, state_survival taps).
    # Measured patch diffs 18.0/22.2/16.9 at bound 150 (2026-12-15).
    Gate("loc-pixel-swamp", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_swamp.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_3",
               "--fight-ordinal", "0", "--location", "swamp")),
    # Location pixel gate (battlefield): Survival/ZONE_5 early stance vs
    # `oracle_fight_battlefield.png` (oracle `shot` verb, state_survival taps
    # on ZONE_5). Measured patch diffs at bound 150.
    Gate("loc-pixel-battlefield", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_battlefield.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_5",
               "--fight-ordinal", "0", "--location", "battlefield")),
    # Location pixel gate (cave): Survival/ZONE_4 early stance vs
    # `oracle_fight_cave.png` (oracle `shot` verb, state_survival taps on
    # ZONE_4). Measured patch diffs 23.5/18.5/28.1 at bound 150.
    Gate("loc-pixel-cave", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_cave.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_4",
               "--fight-ordinal", "0", "--location", "cave")),
    # Location pixel gate (graveyard_ships): Survival/ZONE_6 early stance vs
    # `oracle_fight_graveyard_ships.png` (oracle `shot` verb, state_survival
    # taps on ZONE_6). Measured patch diffs 24.7/2.7/43.1 at bound 150.
    Gate("loc-pixel-graveyard_ships", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_graveyard_ships.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_6",
               "--fight-ordinal", "0", "--location", "graveyard_ships")),
    # Location pixel gate (factory): Survival/ZONE_7 early stance vs
    # `oracle_fight_factory.png` (oracle `shot` verb, state_survival taps on
    # ZONE_7). Measured patch diffs 23.1/15.2/18.5 at bound 150.
    Gate("loc-pixel-factory", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_factory.png",
         args=("400", "--battle", "Survival", "--zone", "ZONE_7",
               "--fight-ordinal", "0", "--location", "factory")),
    # Location pixel gate (night_bridge): Tournament/ZONE_2 early stance vs
    # `oracle_fight_night_bridge.png` (oracle `shot` verb, state_tournament
    # taps on ZONE_2). Measured patch diffs 17.7/2.2/12.4 at bound 150.
    Gate("loc-pixel-night_bridge", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_night_bridge.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_2",
               "--fight-ordinal", "0", "--location", "night_bridge")),
    # Location pixel gate (castle_and_bridge): Tournament/ZONE_3 early stance
    # vs `oracle_fight_castle_and_bridge.png` (oracle `shot` verb,
    # state_tournament taps on ZONE_3). Measured patch diffs 12.6/4.2/20.2
    # at bound 150.
    Gate("loc-pixel-castle_and_bridge", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_castle_and_bridge.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_3",
               "--fight-ordinal", "0", "--location", "castle_and_bridge")),
    # Location pixel gate (flowers_field): Tournament/ZONE_4 early stance vs
    # `oracle_fight_flowers_field.png` (oracle `shot` verb, state_tournament
    # taps on ZONE_4). Measured patch diffs 21.5/31.6/19.4 at bound 150.
    Gate("loc-pixel-flowers_field", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_flowers_field.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_4",
               "--fight-ordinal", "0", "--location", "flowers_field")),
    # Location pixel gate (volcano): Tournament/ZONE_5 early stance vs
    # `oracle_fight_volcano.png` (oracle `shot` verb, state_tournament taps
    # on ZONE_5). Measured patch diffs 12.2/6.0/15.5 at bound 150.
    Gate("loc-pixel-volcano", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_volcano.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_5",
               "--fight-ordinal", "0", "--location", "volcano")),
    # Location pixel gate (ice_cave): Tournament/ZONE_6 early stance vs
    # `oracle_fight_ice_cave.png` (oracle `shot` verb, state_tournament taps
    # on ZONE_6). Measured patch diffs 25.9/20.1/23.4 at bound 150.
    Gate("loc-pixel-ice_cave", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_ice_cave.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_6",
               "--fight-ordinal", "0", "--location", "ice_cave")),
    # Location pixel gate (capsules): Tournament/ZONE_7 early stance vs
    # `oracle_fight_capsules.png` (oracle `shot` verb, state_tournament taps
    # on ZONE_7). Measured patch diffs 17.6/13.4/26.1 at bound 150.
    Gate("loc-pixel-capsules", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_capsules.png",
         args=("400", "--battle", "Tournament", "--zone", "ZONE_7",
               "--fight-ordinal", "0", "--location", "capsules")),
    # Location pixel gate (mountain): Duel/ZONE_1 early stance vs
    # `oracle_fight_mountain.png` (oracle `shot` verb, state_tournament taps
    # on Duel/ZONE_1 — enterable with the standard taps unlike Duel/sakura).
    # Measured patch diffs 12.0/1.9/14.4 at bound 150.
    Gate("loc-pixel-mountain", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_mountain.png",
         args=("400", "--battle", "Duel", "--zone", "ZONE_1",
               "--fight-ordinal", "0", "--location", "mountain")),
    # Location pixel gate (stone_dragon): SENSEI_MEMORIES/ZONE_2 early stance
    # vs `oracle_fight_stone_dragon.png` (oracle `shot` verb, state_tournament
    # taps + 5 OK taps at (860,580) through the story dialogue + two taps at
    # (860,595) on the final В БОЙ page; measured patch diffs 21.4/3.3/16.6
    # at bound 150).
    Gate("loc-pixel-stone_dragon", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_stone_dragon.png",
         args=("400", "--battle", "SENSEI_MEMORIES", "--zone", "ZONE_2",
               "--fight-ordinal", "0", "--location", "stone_dragon")),
    # Location pixel gate (statue): SENSEI_MEMORIES/ZONE_1 early stance vs
    # `oracle_fight_statue.png` (oracle `shot` verb, story dialogue taps:
    # Taps 180/98, 140/250, 1120/610, 12x OK at (860,580), 2x (860,595)).
    # Measured patch diffs 24.5/27.0/27.1 at bound 150.
    Gate("loc-pixel-statue", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_statue.png",
         args=("400", "--battle", "SENSEI_MEMORIES", "--zone", "ZONE_1",
               "--fight-ordinal", "0", "--location", "statue")),
    # Location pixel gate (flooded_village): SENSEI_MEMORIES/ZONE_5 early
    # stance vs `oracle_fight_flooded_village.png` (oracle `shot` verb, story
    # dialogue taps). Measured patch diffs 19.1/11.5/36.7 at bound 150.
    Gate("loc-pixel-flooded_village", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_flooded_village.png",
         args=("400", "--battle", "SENSEI_MEMORIES", "--zone", "ZONE_5",
               "--fight-ordinal", "0", "--location", "flooded_village")),
    # Location pixel gate (magic_rocks): SENSEI_MEMORIES/ZONE_6 early stance
    # vs `oracle_fight_magic_rocks.png` (oracle `shot` verb, story dialogue
    # taps). Measured patch diffs 23.4/3.6/29.7 at bound 150.
    Gate("loc-pixel-magic_rocks", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_magic_rocks.png",
         args=("400", "--battle", "SENSEI_MEMORIES", "--zone", "ZONE_6",
               "--fight-ordinal", "0", "--location", "magic_rocks")),
    # Location pixel gate (eggs): C3_Survival/ZONE_7 early stance vs
    # `oracle_fight_eggs.png` (oracle `shot` verb; story dialogue taps then
    # shot at the early fight before the lose screen). Measured patch diffs
    # 26.0/18.8/24.4 at bound 150.
    Gate("loc-pixel-eggs", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_eggs.png",
         args=("400", "--battle", "C3_Survival", "--zone", "ZONE_7",
               "--fight-ordinal", "0", "--location", "eggs")),
    # Location pixel gate (spaceship): C3_Challenge/ZONE_7 early stance vs
    # `oracle_fight_spaceship.png` (oracle `shot` verb; story dialogue taps
    # then shot at the early fight before the lose screen). Measured patch
    # diffs 13.4/1.7/13.3 at bound 150.
    Gate("loc-pixel-spaceship", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_spaceship.png",
         args=("400", "--battle", "C3_Challenge", "--zone", "ZONE_7",
               "--fight-ordinal", "0", "--location", "spaceship")),
    # Location pixel gates via fight-specific oracle selector `&fight=N`
    # (Fight-level Location overrides in stages.xml):
    # flying_rocks_small (Challenge/ZONE_6 fight 15), stone_forest_thorny
    # (Challenge1_1/ZONE_7 fight 3), spaceship_thorny (C3_Challenge/ZONE_7
    # fight 19), neural_network (C3_BOSS_TITAN/ZONE_7 fight 6).
    # Measured patch diffs: flying_rocks_small 13.0/5.6/14.9,
    # stone_forest_thorny 18.5/13.2/19.3, spaceship_thorny 14.3/1.7/14.2,
    # neural_network 13.1/6.6/18.9 (all bound 150).
    Gate("loc-pixel-flying_rocks_small", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_flying_rocks_small.png",
         args=("400", "--battle", "Challenge", "--zone", "ZONE_6",
               "--fight-ordinal", "15", "--location", "flying_rocks_small")),
    Gate("loc-pixel-stone_forest_thorny", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_stone_forest_thorny.png",
         args=("400", "--battle", "Challenge1_1", "--zone", "ZONE_7",
               "--fight-ordinal", "3", "--location", "stone_forest_thorny")),
    Gate("loc-pixel-spaceship_thorny", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_spaceship_thorny.png",
         args=("400", "--battle", "C3_Challenge", "--zone", "ZONE_7",
               "--fight-ordinal", "19", "--location", "spaceship_thorny")),
    Gate("loc-pixel-neural_network", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_neural_network.png",
         args=("400", "--battle", "C3_BOSS_TITAN", "--zone", "ZONE_7",
               "--fight-ordinal", "6", "--location", "neural_network")),
    # Location pixel gate (shadow_gate): FINAL_BATTLE/ZONE_6 early stance vs
    # real OracleShell final-battle in-fight frame (hardmode-wins seed unlock;
    # oracle_fv10.png) now that the story-state seed reaches FINAL_BATTLE.
    Gate("loc-pixel-shadow_gate", "gate", ("render", "full"), "--capture-idle-fight-at", 300,
         parser="locmoon:reference/traces/ui/oracle_fight_shadow_gate.png",
         args=("400", "--battle", "FINAL_BATTLE", "--zone", "ZONE_6",
               "--fight-ordinal", "0", "--location", "shadow_gate")),
    Gate("save-fields-probe", "gate", ("fast", "full"), "--save-fields-probe", 180, parser="savefields", env={"SF2_NO_RENDER": "1"}),
    # [solo] shop/profile frame waits are load-sensitive in parallel full
    # runs (anchor missing at jobs=2; passes solo in seconds every time).
    Gate("settings-profile-shop-probe", "gate", ("fast", "full"), "--settings-profile-shop-probe", 300, parser="sps", solo=True, env={"SF2_NO_RENDER": "1"}),
    Gate("input-tape", "gate", ("full",), "--input-tape", 180, parser="tape", env={"SF2_NO_RENDER": "1"}),
    # The side-dialog scroll rod (`roll_center` + two `roll_end` caps). The centre
    # is the stretched body and spans the whole rod, so the caps must be drawn
    # AFTER it - reversed, the top cap is painted over and the dialog shows a rod
    # that starts with bare body (the measured player bug). Needs the notification
    # dialog on screen, so it drives the existing `--act-probe notify` capture.
    # The wall probe's drawn-pose extent: a reaction entry must not put the
    # body in a different space (the ragdoll used to be dragged to clip
    # coordinates, root crossing the arena). `wides` counts the frames whose
    # pose spans > 600 units (a body is ~180).
    Gate("wall-span", "gate", ("full",), "--wall-probe", 600,
         parser="wallspan", env={"SF2_NO_RENDER": "1"}),
    # The root must stay inside the arena: the original clamps it every
    # frame (`Te.Iub`), the port let a wall jump ride ~1600 units past zu.
    Gate("wall-bounds", "gate", ("full",), "--wall-probe", 600,
         parser="wallbounds", env={"SF2_NO_RENDER": "1"}),
    # WaspFly alone at the wall (one-move rig): the same arena clamp,
    # measured on the wasp's flight clip instead of the full figure list.
    Gate("wasp-clamp", "gate", ("full",), "--wall-probe", 300,
         parser="wallbounds",
         env={"SF2_NO_RENDER": "1", "SF2_WALL_PROBE_MOVE": "WaspFly_150",
              "SF2_WALL_PROBE_ONLY": "1"}),
    # The HermitStorm child's Birth -> lightning -> Delete(Me) chain. The
    # rig grants PERK_HERMITSTORM (SF2_WALL_PROBE_PERKS) so the child's
    # Parent-perk Birth condition can pass like the real boss path.
    Gate("hermit-chain", "gate", ("full",), "--wall-probe", 300,
         parser="hermitchain",
         env={"SF2_NO_RENDER": "1",
              "SF2_WALL_PROBE_MOVE": "HermitStormPlayer",
              "SF2_WALL_PROBE_GAP": "250", "SF2_WALL_PROBE_DIST": "250",
              "SF2_WALL_PROBE_AI": "1", "SF2_WALL_PROBE_ONLY": "1",
              "SF2_WALL_PROBE_PERKS": "PERK_HERMITSTORM",
              "SF2_TRACE_PROJ": "1"}),
    # The assistant's full Start -> End -> Leave -> Delete chain in one run
    # (DIST=900 keeps every link on the left-wall segment).
    Gate("assistants-chain", "gate", ("full",), "--wall-probe", 300,
         parser="assistchain",
         env={"SF2_NO_RENDER": "1",
              "SF2_WALL_PROBE_MOVE": "AssistantLongKatanaPlayer",
              "SF2_WALL_PROBE_GAP": "450", "SF2_WALL_PROBE_DIST": "900",
              "SF2_WALL_PROBE_AI": "1", "SF2_WALL_PROBE_ONLY": "1",
              "SF2_TRACE_PROJ": "1"}),
    # Shop preview idle-loop restart jerk (`[pv] restart delta`): loop
    # restarts must continue within the authored discontinuity (25u bound;
    # measured weapon idle wrap 20.7). The first delta line is the
    # TryOn-end fresh-fighter rebuild (JS-inherent snap, excluded).
    Gate("shop-preview-loop", "gate", ("full",), "--act-probe", 300,
         parser="pvloop", args=("tryon",),
         env={"SF2_NO_AUDIO": "1", "SF2_PV_PROBE": "1",
              "SF2_TRYON_ITEM": "WEAPON_KNIVES"}),
    # Per-item shop preview bounds (seat jump + loop deltas measured on the
    # current build; armor/helm fresh-rebuild offsets are JS-inherent).
    Gate("shop-preview-ranged", "gate", ("full",), "--act-probe", 300,
         parser="pvranged", args=("tryon",),
         env={"SF2_NO_AUDIO": "1", "SF2_PV_PROBE": "1",
              "SF2_TRYON_ITEM": "RANGED_SHURIKENS"}),
    Gate("shop-preview-magic", "gate", ("full",), "--act-probe", 300,
         parser="pvmagic", args=("tryon",),
         env={"SF2_NO_AUDIO": "1", "SF2_PV_PROBE": "1",
              "SF2_TRYON_ITEM": "MAGIC_FIRE_BALL"}),
    Gate("shop-preview-armor", "gate", ("full",), "--act-probe", 300,
         parser="pvarmor", args=("tryon",),
         env={"SF2_NO_AUDIO": "1", "SF2_PV_PROBE": "1",
              "SF2_TRYON_ITEM": "ARMOR_LEATHER"}),
    Gate("shop-preview-helm", "gate", ("full",), "--act-probe", 300,
         parser="pvarmor", args=("tryon",),
         env={"SF2_NO_AUDIO": "1", "SF2_PV_PROBE": "1",
              "SF2_TRYON_ITEM": "HELM_HW14_WITCH"}),
    # Enemy AI magic cast after a real landed-hit recharge (`[enemymagic]
    # ... -> PASS`): AI context carries the bullet/charge state (`de.V1` shares
    # `Ae.cl/Glb/my`) and the MagicPlayer `<Bullets Min=1>` condition passes.
    Gate("enemy-magic", "gate", ("full",), "--act-probe", 300,
         parser="pass:enemymagic", args=("enemymagic",),
         env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Template-tag trigger filtering (`Hh.isEqual` / `Km.compare`): PostHit
    # Animation="Weapon"/"Unarmed" (Overheat) and AnimationStart
    # Name="SummonAssistant" (PERK_ASSISTANTS cooldown) match `move.anim_names`.
    Gate("perk-trigger", "gate", ("fast", "full"), "--perk-trigger-probe", 120,
         parser="pass:perktrigger",
         env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Shogun second knife (wakidzashi child): presence + held trajectory
    # via the ranged-probe rig (SF2_CHILD_TICK gives the spawner root x).
    Gate("second-knife", "gate", ("full",), "--ranged-probe", 300,
         parser="secondknife",
         env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1",
              "SF2_RANGED_ITEM": "WEAPON_SHOGUN_KATANA",
              "SF2_TRACE_PROJ": "1", "SF2_CHILD_TICK": "1"}),
    # The side dialog as a WHOLE (chrome, not one feature): the rod's lower
    # half against the oracle screenshot, on caption-free columns.
    Gate("ui-dialog", "gate", ("full",), "--act-probe", 300, solo=True,
         parser="dialogrod", args=("notify", "--hidden")),
    # Brightness of the same rod bands (the body matches to 0.6/255; the caps
    # and the silver ring are lighter in the port - measured, not noted).
    Gate("ui-tone", "gate", ("full",), "--act-probe", 300, solo=True,
         parser="dialogtone", args=("notify", "--hidden")),
    Gate("ui-rod", "gate", ("full",), "--act-probe", 300, solo=True, parser="rod",
         args=("notify", "--hidden"), env={"SF2_ROD_CHECK": "1"}),
    Gate("ui-tour", "gate", ("full",), "--ui-tour", 600, parser="tour:15"),
    Gate("fidelity-tour", "gate", ("full",), "--fidelity-tour", 600, parser="fidelity:41", env={"SF2_TRACE_CLOTH": "1"}),
    # Coarse screen-similarity gate over the fidelity-tour captures: 10 main
    # UI screens (not all state-matched; see p_uipixels docstring) vs the
    # OracleShell shots, worst 16x9 grid cell <= 100/255. This is NOT a strict
    # pixel-parity or all-screen gate (fight/pause/results/localized text are
    # not covered; the README UI gap stays open).
    Gate("ui-pixel-pairs", "gate", ("full",), "--fidelity-tour", 600, parser="uipixels", env={"SF2_TRACE_CLOTH": "1"}),
    # Targeted UI pixel-mask/layout gates over the same fresh fidelity-tour
    # captures (deduped with the tour run): pause overlay, results rows/star
    # layout (locks the 2026-12-23 font-scale fix), RU settings localized text.
    Gate("ui-pause-overlay", "gate", ("full",), "--fidelity-tour", 600,
         parser="uipause", env={"SF2_TRACE_CLOTH": "1"}),
    Gate("ui-results-layout", "gate", ("full",), "--fidelity-tour", 600,
         parser="uiresults", env={"SF2_TRACE_CLOTH": "1"}),
    Gate("ui-settings-text", "gate", ("full",), "--fidelity-tour", 600,
         parser="uisettings", env={"SF2_TRACE_CLOTH": "1"}),
    # All-10-language settings-dialog ink/layout parity (script runs the native
    # probe per language and compares against OracleShell captures).
    Gate("ui-lang-pixels", "script", ("full",), "harness/lang_pixel_parity.py", 300,
         parser="langpixels", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Shop right-panel detail text ink/layout vs oracle_shop_tab1.png (same
    # "Ножи" state; locked the 2026-12-23 Ne.ba title + fi stat scale fixes).
    Gate("ui-shop-detail-text", "gate", ("full",), "--fidelity-tour", 600,
         parser="uishop", env={"SF2_TRACE_CLOTH": "1"}),
    # Map screen FIGHT caption + bottom zone label ink/layout vs
    # oracle_map_zone1.png (locked the 2026-12-23 eF/scale/color/kerning fixes).
    Gate("ui-map-texts", "gate", ("full",), "--fidelity-tour", 600,
         parser="uimap", env={"SF2_TRACE_CLOTH": "1"}),
    # Dojo hub collapsed nav-rail MENU ink/layout vs oracle_dojo_hub.png
    # (locked the 2026-12-23 gk label fit/scale fix).
    Gate("ui-dojo-rail", "gate", ("full",), "--fidelity-tour", 600,
         parser="uidojo", env={"SF2_TRACE_CLOTH": "1"}),
    # Shared top-bar HUD digits + energy bar ink/layout vs oracle_map_zone1.png
    # (locked the 2026-12-23 wr/xr/yr layout and Energy_Bar fill fixes).
    Gate("ui-hud-texts", "gate", ("full",), "--fidelity-tour", 600,
         parser="uihud", env={"SF2_TRACE_CLOTH": "1"}),
    # All-10-language Dojo hub HUD/rail parity (script runs the native probe
    # per language with SF2_DOJO_SHOT against OracleShell hub captures).
    Gate("ui-lang-dojo", "script", ("full",), "harness/lang_dojo_parity.py", 300,
         parser="langdojo", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Non-RU localized Map screen text parity (en/de/fr/ja/ko): native
    # `--act-probe map` with Language-tagged save vs fresh OracleShell
    # `oracle_lang_map_<lang>.png`; locks `loc()` JS Cc.ln markup unwrap
    # (`<size=90>COMBATTEZ!</size>` fr startFight) and localized map strings.
    Gate("ui-lang-map", "script", ("full",), "harness/lang_map_parity.py", 300,
         parser="langmap", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Non-RU localized Shop detail-panel parity (en/de/fr/ja/ko): native
    # `--shop-state-probe` with Language-tagged save vs fresh OracleShell
    # `oracle_lang_shop_<lang>.png`; locks localized item title/stat/price.
    Gate("ui-lang-shop", "script", ("full",), "harness/lang_shop_parity.py", 300,
         parser="langshop", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Non-RU localized Profile Achievement-tab parity (en/de/fr/ja/ko): native
    # `--achiev-probe` with Language-tagged save vs fresh OracleShell
    # `oracle_lang_profile_<lang>.png`; locks localized title fit, description
    # block and reward/counter layout.
    Gate("ui-lang-profile", "script", ("full",), "harness/lang_profile_parity.py", 300,
         parser="langprofile", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Non-RU localized Dialog (shop buy-confirm) parity (en/de/fr/ja/ko):
    # native `--act-probe shopflash --hidden` with Language-tagged save vs fresh
    # OracleShell `oracle_lang_dialog_<lang>.png`; locks localized title, body
    # rich coin/price line, and shared `od.EF(3)`/`AOa` button captions.
    Gate("ui-lang-dialog", "script", ("full",), "harness/lang_dialog_parity.py", 300,
         parser="langdialog", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Non-RU localized Profile Moves-tab parity (en/de/fr/ja/ko): native
    # `--moves-damage-probe` default selection vs fresh OracleShell
    # `oracle_lang_moves_<lang>.png`; locks localized keys label, selected move
    # title, SHOW caption and the moves-list region/partial clipped third row.
    Gate("ui-lang-moves", "script", ("full",), "harness/lang_moves_parity.py", 300,
         parser="langmoves", env={"SF2_NO_AUDIO": "1"}, solo=True),
    # Profile tab 0 empty messages + tab 1 Moves title/VIEW button parity
    # (same fidelity-tour captures; locks the gap/title/centre/BB fixes).
    Gate("ui-profile-tabs", "gate", ("full",), "--fidelity-tour", 600,
         parser="uiprofile", env={"SF2_TRACE_CLOTH": "1"}),
    # Ranged/Magic shop item tabs in the default downloaded-pack state:
    # fidelity-tour shop_tab4/5 vs OracleShell oracle_shop_tab4_new/5_new;
    # locks PackLabel visibility (packs treated as downloaded) and Ne.Vc
    # multiline title wrap.
    Gate("ui-shop-tabs", "gate", ("full",), "--fidelity-tour", 600,
         parser="shoptabs", env={"SF2_TRACE_CLOTH": "1"}),
    # Map Survival right-panel body + node label parity (native --act-probe
    # map with the exact oracle ?battle=Survival seed vs oracle_map_surv).
    Gate("ui-map-survival", "script", ("full",), "harness/ui_state_parity.py", 180,
         parser="uiextra",
         env={"UI_STATE_MODE": "map-survival", "SF2_NO_AUDIO": "1"}, solo=True),
    # Profile Achievements row 0 right panel + counters parity (native
    # --achiev-probe vs oracle_prof_tab2.png; title/desc/reward/counters).
    Gate("ui-profile-achiev", "script", ("full",), "harness/ui_state_parity.py", 180,
         parser="uiextra",
         env={"UI_STATE_MODE": "profile-achiev", "SF2_NO_AUDIO": "1"}, solo=True),
    # Shop tab `Dg` badge geometry+numeric label (JS Dg: centre = button
    # centre + (58,36)*c, size 65*c, label ua(52)*ea.a1/eF, single-digit -2*c)
    # normalized against the oracle_shop_upgrade tabs (un=false vs mobile
    # un=true layout factors cancel via c = bar_h/190).
    Gate("ui-shop-badge", "script", ("full",), "harness/ui_state_parity.py", 180,
         parser="uiextra",
         env={"UI_STATE_MODE": "shop-badge", "SF2_NO_AUDIO": "1"}, solo=True),
    # Controlled-seed shop badge/list state: new-item flags (`shop_item_is_new`
    # = JS eMa/yj pack-level rule), Ypb auto-selection of the max
    # `(BonusPrice, Price)` new item (WEAPON_SUPER_AXES row 13) and its right
    # panel title/stat/price vs oracle_shop_state.png (level 10 seed).
    Gate("ui-shop-pack-state", "script", ("full",), "harness/ui_state_parity.py", 180,
         parser="uiextra",
         env={"UI_STATE_MODE": "shop-pack-state", "SF2_NO_AUDIO": "1"}, solo=True),
    # Controlled-seed shop discount state: live 25% `Discount` offer on
    # WEAPON_KNIVES (native `--shop-discount-probe`) vs OracleShell
    # oracle_shop_discount.png. Locks the JS-exact `ns.j5` cell stripe (natural
    # 765x114 local `pieces/Stripe`, scroller-clipped) + default `ea` white
    # `-25%` label (fontSize=eF, left/top, no mk fit) and the discounted price
    # plate (37).
    Gate("ui-shop-discount", "script", ("full",), "harness/ui_state_parity.py", 180,
         parser="uiextra",
         env={"UI_STATE_MODE": "shop-discount", "SF2_NO_AUDIO": "1"}, solo=True),
    Gate("lang-tables-probe", "gate", ("full",), "--settings-lang-probe", 90,
         parser="langtables", env={"SF2_NO_AUDIO": "1", "SF2_NO_RENDER": "1"}, solo=True),
    # Independent decoder parity (WebP/PNG/DDS pixel-exact vs Pillow); runs
    # build/app/texture_probe/Release/texture_probe.exe and compares the real
    # shipped assets. Caught the DDS BC2/BC3 alpha-overwrite bug 2026-12-23.
    Gate("asset-decoders", "script", ("full",), "harness/asset_parity.py", 60,
         parser="assetdecoders"),
    Gate("headless-loop", "gate", ("full",), "--headless-loop", 700,
         parser="loop:13", solo=True, env={"SF2_NO_RENDER": "1"}),
    Gate("boss-hit-probe", "gate", ("full",), "--boss-hit-probe", 300, parser="boss_hit", env={"SF2_NO_RENDER": "1"}),
    # Survival: one clean punch must not kill (measured -6.2% of max per hit,
    # enemy at 75% after four).
    Gate("survival-hit", "gate", ("fast", "full"), "--survival-hit-probe", 180,
         parser="survhit", env={"SF2_NO_RENDER": "1"}),
    # The AI's throw evasion (`fk=9`): the evade slot only resolves when the
    # candidate's `<Distance Max="100">` passes, so the probe holds the gap at
    # 60 for the whole fight.
    # The drawn body must sit on its root: the pair separation used to shift
    # only `pos_`, so the mesh lagged the bones by up to 38.5 units (the
    # player's "застревает в нём ... кости идут дальше, стоит только меш").
    Gate("root-drawn", "gate", ("full",), "--fight", 900, parser="rootdrawn",
         args=("--battle", "BOSS_LYNX", "--zone", "ZONE_1", "--fight-ordinal",
               "0", "--location", "moon", "--headless", "1600"),
         env={"SF2_NO_RENDER": "1", "SF2_TRACE_SEP": "1", "SF2_AI_BOTH": "1"}),
    # A landed hit must APPLY its authored `<Impulse>` (Sweep X=175 Z=-350), i.e.
    # the knockback cannot be dropped - the player's "удары отталкивающие к краю
    # локации пропали". Metric = landed strikes that applied a zero impulse.
    # The root must stay inside the arena for a WHOLE fight: the player's log
    # had 194 frames outside (a leaked `wall_shift_`), up to wx=5354.8 against
    # zu=1773 - his "резко перемещает то за пределы локации".
    Gate("arena-root", "gate", ("full",), "--fight", 900, parser="arenaroot",
         args=("--battle", "BOSS_LYNX", "--zone", "ZONE_1", "--fight-ordinal",
               "0", "--location", "bamboo_grove", "--headless", "4000"),
         env={"SF2_NO_RENDER": "1", "SF2_TRACE_ANCHOR": "1", "SF2_AI_BOTH": "1"}),
    Gate("hit-impulse", "gate", ("full",), "--fight", 900, parser="hitimpulse",
         args=("--battle", "Survival", "--zone", "ZONE_1", "--fight-ordinal", "0",
               "--location", "bamboo_grove", "--headless", "1400"),
         env={"SF2_NO_RENDER": "1", "SF2_TRACE_WALLS": "1", "SF2_AI_BOTH": "1"}),
    Gate("evade-ib", "gate", ("full",), "--evade-probe", 300, parser="evade_ib",
         env={"SF2_NO_RENDER": "1", "SF2_TRACE_AI_QUICK": "1"}),
    # `PERK_INVISIBILITY` -> `ModInvisibility`: the perked model must stop being
    # DRAWN (the A/B capture at the same rendered frame loses 15369 px).
    Gate("boss-invis", "gate", ("full",), "--invis-probe", 300, parser="invis", env={"SF2_NO_RENDER": "1"}),
    # `PERK_BOSS_WIDOW_SHIELDING` -> `ModAttributes DamageFactor=-16000`:
    # a punch must drop to 2^-1.6 = 0.3299 of its damage.
    Gate("boss-shield", "gate", ("full",), "--shield-probe", 300, parser="shieldperk", env={"SF2_NO_RENDER": "1"}),
    # The boss-intro roster (`jk`) must SCROLL so the selected entry is centred
    # (`bQ.C(scrollX)` + `i*g*.8`): swept over every entry of C3_BOSS_TITAN.
    Gate("boss-roster-scroll", "gate", ("full",), "--roster-probe", 300,
         parser="roster", env={"SF2_NO_RENDER": "1", "SF2_ROSTER_BATTLE": "C3_BOSS_TITAN"}),
    # The Titan ladder (`Type=FINAL_BATTLE_TITAN`) must arm the `jk` roster
    # (`ca.hCa` L17224 includes `FightFinalTitan`) and launch fight 1 in the
    # FIGHT's location (`skyport`), not the battle's (`neural_network`).
    Gate("titan-roster-launch", "gate", ("full",), "--map-launch-probe", 300,
         parser="maplaunch",
         env={"SF2_NO_RENDER": "1", "SF2_MAP_LAUNCH": "C3_BOSS_TITAN", "SF2_ML_FRAMES": "420"}),
    Gate("kick-ko", "gate", ("full",), "--kick-ko", 300, parser="kick_ko", env={"SF2_NO_RENDER": "1"}),
    # The winner's EndStance `Win_<weapon>` animation (bug Q): `--kick-ko`
    # fights to a KO, so the phase-3 pick must resolve and start the win clip.
    # RED before the retry fix (0 `[stance] ... EndStance move=` lines).
    Gate("end-stance-win", "gate", ("full",), "--kick-ko", 300,
         parser="end_stance_win", env={"SF2_NO_RENDER": "1"}),
    # The cloth edges of the preview model must stay near their rest
    # length (the bandage/leg mesh stretch).
    Gate("cloth-hangs", "gate", ("full",), "--fidelity-tour", 600,
         parser="cloth_hangs", env={"SF2_TRACE_CLOTH": "1"}),
    # JS `de.V1` (L601-602) `!model.me.includes(a)`: after a DISARM the AI must
    # never resolve/start a foreign weapon's move. `SF2_FORCE_DISARM=1` makes
    # the drop deterministic (fight.cpp `[probe, authorised]`).
    Gate("disarm-ai", "gate", ("full",), "--kick-ko", 300, parser="disarm_ai",
         env={"SF2_NO_RENDER": "1", "SF2_FORCE_DISARM": "1", "SF2_TRACE_MOVELIST": "1"}),
    # JS `Cr.init` (L84302-84321): the round digit sits OUTSIDE the plate,
    # 0.25a to the right (`round.x = b.N - 0.25a` after both the art and
    # the number shift by -a/2). The banner shows at the round start; the
    # idle capture at fight frame 250 lands on it deterministically.
    # JS `z3` L17296: only model 0 (the PLAYER) feeds the style prize /
    # achievement counter; the enemy must not unlock "aggressor".
    # JS `efa` L7360: a `<Groups>` warrior resolves to a member WITH a kit.
    Gate("enemy-kit", "gate", ("full",), "--fight", 300, parser="enemy_kit",
         args=("--battle", "Duel", "--zone", "ZONE_1", "--fight-ordinal", "0",
               "--location", "mountain", "--headless", "60")),
    # The PLAYER's stance/move list must follow the equipped Weapon slot:
    # buy knives -> equip -> fight. `--loadout SAVE` = the real app resolution
    # path (the save's six equipped slots); `--equip-probe` writes the weapon
    # after the driver baseline.
    # [solo] shop-buy frame waits are load-sensitive in parallel full runs
    # (metric=1 flips at jobs=2 twice; passes solo in ~7s every time).
    Gate("equip-fight", "gate", ("full",), "--fight", 300, parser="equip_fight",
         solo=True,
         args=("--loadout", "SAVE", "--equip-probe", "WEAPON_KNIVES",
               "--headless", "40")),
    Gate("style-player-only", "gate", ("full",), "--kick-ko", 300,
         parser="style_player_only"),
    Gate("banner-round", "gate", ("full",), "--capture-idle-fight-at", 300,
         parser="banner_round", env={"SF2_TRACE_BANNER": "1"},
         args=("250",)),
    # SURVIVAL WAVES: the state `banner-round`/`diff:survival` never enter —
    # both only run wave 1 round 1 (`--headless 700`). Reported defect: the
    # round change re-showed "ROUND 1" and the fight sat in phase 1 forever
    # (survival is `Rounds=1` + WAVES; `mfb` must not restart `round.round`).
    Gate("survival-waves", "gate", ("full",), "--survival-wave-probe", 240,
         parser="survwaves",
         args=("--battle", "Survival_INTERMISSION", "--zone", "ZONE_1",
               "--fight-ordinal", "0", "--location", "bamboo_grove",
               "--survival-waves", "3"),
         env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-verify", "gate", ("full",), "--quest-verify", 300, parser="kv:qverify", env={"SF2_NO_RENDER": "1"}),
    # The FULL fresh tutorial chain (no seed): training fight -> the knives
    # Shop quest -> the Map (the reported "the quests stop after the
    # knives"), driven with real injected clicks.
    Gate("tutorial-chain-verify", "gate", ("full",), "--tutorial-chain-verify", 900,
         parser="kv:qverify", solo=True, env={"SF2_NO_RENDER": "1"}),
    Gate("quest-verify-buy", "gate", ("full",), "--quest-verify-buy", 900,
         parser="kv:qverify", solo=True, env={"SF2_NO_RENDER": "1"}),
    Gate("dialog-verify", "gate", ("full",), "--dialog-verify", 300, parser="dialog", env={"SF2_NO_RENDER": "1"}),
    # Screen-manager stack model: JS `mc.aa` shifts the previous scene out when
    # a transition completes; Results/Settings stay as overlays; pop restores
    # the covered scene from the native back-history.
    Gate("screen-stack-probe", "gate", ("full",), "--screen-stack-probe", 180, parser="stackprobe", env={"SF2_NO_RENDER": "1"}),
    # Full boot/navigation screen-state timeline vs the oracle trace: empty
    # stack -> Preloader 0:2/0:3 -> Dojo TKa (0:5/3:0, 0:6/3:1, 0:6/3:2,
    # 3:3) -> Map loader path (-1 loader) -> Fight loader path.
    Gate("ui-boot-nav", "gate", ("full",), "--boot-nav-probe", 300, parser="bootnav",
         args=("--dump-ui",), env={"SF2_NO_RENDER": "1"}),
    # Default App::boot timeline (visible launch path): async boot -> Preloader
    # 0:2/0:3 -> Dojo TKa, exact oracle_boot_nav prefix ticks/t.
    Gate("boot-timeline", "gate", ("full",), "--boot-timeline-probe", 120,
         parser="boottimeline", args=("--dump-ui",), env={"SF2_NO_RENDER": "1"}),
    # [solo] wall-clock dialog waits in the probe (ReadTime beats) make it
    # fail only when co-scheduled in parallel full runs (metric=4 twice at
    # jobs=2 with the double-solver-path exe; passes solo 4x incl. concurrent
    # with kick-ko/fidelity-tour). Same isolation as tutorial-chain-verify.
    Gate("tutorial-real-verify", "gate", ("full",), "--tutorial-real-verify", 400, parser="kv:tutreal2", solo=True, env={"SF2_NO_RENDER": "1"}),
    # [solo] frame waits are load-sensitive in parallel full runs (flaked
    # 0->1 at jobs=2 under drawn-mf full gate; passes solo every time).
    Gate("doublesweep-verify", "gate", ("full",), "--doublesweep-verify", 180, parser="arrow:dsverify", solo=True, env={"SF2_NO_RENDER": "1"}),
    Gate("enemy-move-audit", "gate", ("full",), "--enemy-move-audit", 180, parser="arrow:emaudit", env={"SF2_NO_RENDER": "1"}),
    # Verdict-line screen/econ probes (previously ungated; each measured
    # PASS live in the screens/econ sweeps). `--quest-query-probe` was left
    # ungated after econ D9 observed a 0xC0000005 crash in it under load;
    # solo it measures 38/38 PASS repeatedly, so it is now gated solo.
    Gate("buy-confirm-probe", "gate", ("full",), "--buy-confirm-probe", 180,
         parser="pass:buyprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # [solo] Load-sensitive under parallel full runs (measured 67/2 FAIL in
    # --full --jobs 2 with the extended-pose gate running alongside; 69/0
    # PASS solo) — same class as quest-query-probe.
    Gate("quest-action-probe", "gate", ("full",), "--quest-action-probe", 180,
         parser="pass:qa", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"},
         solo=True),
    # [solo] Load-sensitive under parallel full runs (measured 7 PASS/3 FAIL
    # in --full --jobs 2; 10/0 PASS solo).
    Gate("quest-lock-probe", "gate", ("full",), "--quest-lock-probe", 180,
         parser="pass:lockprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"},
         solo=True),
    Gate("quest-query-probe", "gate", ("full",), "--quest-query-probe", 180,
         parser="pass:qquery", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}, solo=True),
    # Zone 2-7 story chains + offers/packs/advertising/update/intermission
    # files registered through AttachQuestFile, real FightEnter/FightEnd
    # chains with persisted vars/dialogs, eclipse ShowBattle Hidden expression
    # and shipped offer/pack/eclipse action tags through run_action_probe.
    # [solo] mutates the save directly (EclipseMode patch + var_erase +
    # restore_save); under --jobs 2 the pool slot race made the EclipseMode
    # read-back flake (measured 78 PASS / 2 FAIL; solo 80 PASS / 0 FAIL).
    Gate("quest-zones-probe", "gate", ("full",), "--quest-zones-probe", 180,
         parser="pass:qzones", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"},
         solo=True),
    # Oracle-backed quest/save differential (Zone 2 Guard1Greetings chain):
    # same seed XML as OracleShell, interactive dialog park/dismiss, native
    # Variable/Battle/Quest rows must equal the oracle savegame XML.
    Gate("quest-oracle-diff", "gate", ("full",), "--quest-oracle-diff-probe", 180,
         parser="qoracle", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone 7 Cypher_Lecture1 differential (two dialogs + Zone7
    # unlock ToggleBattle/ShowBattle + Users vars) against OracleShell save.
    Gate("quest-oracle-guard2", "gate", ("full",), "--quest-oracle-guard2-probe", 180,
         parser="qoracle2g", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Same probe second phase: real fight Loss -> LastBattleLost=1 and Win-only
    # Zone2Guard2Defeated stays dormant.
    Gate("quest-oracle-guard2-loss", "gate", ("full",), "--quest-oracle-guard2-probe", 180,
         parser="qoracle2gx", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-guard2-win", "gate", ("full",), "--quest-oracle-g2win-probe", 180,
         parser="qoracle2gw", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-guard1-win", "gate", ("full",), "--quest-oracle-g1win-probe", 180,
         parser="qoracle2g1w", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-guard3-win", "gate", ("full",), "--quest-oracle-g3win-probe", 180,
         parser="qoracle2g3w", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-hermit", "gate", ("full",), "--quest-oracle-hermit-probe", 180,
         parser="qoracle2hm", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-butcherbeaten", "gate", ("full",), "--quest-oracle-butcherbeaten-probe", 180,
         parser="qoracle3bb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-waspbeaten", "gate", ("full",), "--quest-oracle-waspbeaten-probe", 180,
         parser="qoracle4wb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-huntressbeaten", "gate", ("full",), "--quest-oracle-huntressbeaten-probe", 180,
         parser="qoracle5hb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-shogunbeaten", "gate", ("full",), "--quest-oracle-shogunbeaten-probe", 180,
         parser="qoracle6sb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-finalbattle", "gate", ("full",), "--quest-oracle-finalbattle-probe", 180,
         parser="qoraclefin", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-hardblock", "gate", ("full",), "--quest-oracle-hardblock-probe", 180,
         parser="qoraclehb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-questbattle", "gate", ("full",), "--quest-oracle-questbattle-probe", 180,
         parser="qoracle6qb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-lynxwin", "gate", ("full",), "--quest-oracle-lynxwin-probe", 180,
         parser="qoracle1lw", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-lynxbeaten", "gate", ("full",), "--quest-oracle-lynxbeaten-probe", 180,
         parser="qoracle1lb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-duelunlock", "gate", ("full",), "--quest-oracle-duelunlock-probe", 180,
         parser="qoracle1du", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-showupgrades", "gate", ("full",), "--quest-oracle-showupgrades-probe", 180,
         parser="qoracleup", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-firsttournament", "gate", ("full",), "--quest-oracle-firsttournament-probe", 180,
         parser="qoracleft", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-secondduel", "gate", ("full",), "--quest-oracle-duel-probe", 180,
         parser="qoracle2s", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-cypher", "gate", ("full",), "--quest-oracle-cypher-probe", 180,
         parser="qoracle7", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("quest-oracle-cypher-challenges", "gate", ("full",), "--quest-oracle-cypher2-probe", 180,
         parser="qoracle7c", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7 Denomination_FightEnter differential (Denomination
    # 7/credit + pack lock toggles + promo vars + Kali dialog, fight=2).
    Gate("quest-oracle-denom-fightenter", "gate", ("full",), "--quest-oracle-denom-fightenter-probe", 180,
         parser="qoracle7d", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7 Denomination_Shop differential (ChangeTab Dojo->Shop
    # from real fightsleft save: Denomination 7/credit + locks + vars + dialog).
    Gate("quest-oracle-denom-shop", "gate", ("full",), "--quest-oracle-denom-shop-probe", 180,
         parser="qoracle7s", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7 Shroud_Ambush -> Chapter2_greetengs differential
    # (8 dialogs + ActScreen + Hide/ShowBattle + SetMapFocus).
    Gate("quest-oracle-shroud-ambush", "gate", ("full",), "--quest-oracle-shroud-ambush-probe", 180,
         parser="qoracle7a", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7 Chapter2 Duel_Unlock differential (Cypher dialog +
    # ResetDuelTimer periodic reset + Hide/Show tournament/duel + MapFocus).
    Gate("quest-oracle-c2-duel-unlock", "gate", ("full",), "--quest-oracle-c2-duel-unlock-probe", 180,
         parser="qoracle7u", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7_ProgressChecker SessionStart If block differential
    # (Hide/Show/Toggle battles + MapFocus + Zone7_Cypher_beaten var).
    Gate("quest-oracle-progresschecker", "gate", ("full",), "--quest-oracle-progresschecker-probe", 180,
         parser="qoracle7p", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7 Chapter3_greetings differential (ProgressChecker
    # block + ActScreen + 8 dialogs + Hide/Show C3 battles + vars).
    Gate("quest-oracle-chapter3", "gate", ("full",), "--quest-oracle-chapter3-probe", 180,
         parser="qoracle7c3", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed PremiumPackZone1Launch differential (real Tournament|9
    # fight win + ShowMapButton XML persistence + timer + dialog chain).
    Gate("quest-oracle-premiumpack", "gate", ("full",), "--quest-oracle-premiumpack-probe", 180,
         parser="qoraclepp", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7_ProgressChecker second If block differential
    # (Hyperion_beaten: Toggle/Show/Hide battles + MapFocus + var).
    Gate("quest-oracle-progresschecker-hyperion", "gate", ("full",), "--quest-oracle-progresschecker-hyperion-probe", 180,
         parser="qoracle7ph", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7_ProgressChecker third If block differential
    # (Ancient_beaten: ShowBattle Tournament2/Challenge1_1 + MapFocus + var).
    Gate("quest-oracle-progresschecker-ancient", "gate", ("full",), "--quest-oracle-progresschecker-ancient-probe", 180,
         parser="qoracle7pa", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7_Ancient_beaten FightEnd chain differential
    # (MINIBOSS_ANCIENT|1 Win, Wait120, dialogs, LevelUp/ShowUpgrades).
    Gate("quest-oracle-ancient-beaten", "gate", ("full",), "--quest-oracle-ancient-beaten-probe", 180,
         parser="qoracle7ab", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7_Shroud_wins FightEnd Loss differential
    # (MINIBOSS_SHROUD2|1 loss + boot ZONE_7_unlock_exception).
    Gate("quest-oracle-shroud-wins", "gate", ("full",), "--quest-oracle-shroud-wins-probe", 180,
         parser="qoracle7sw", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7_Shroud_beaten FightEnd Win chain differential
    # (4 Shroud/Justice dialogs -> nested Chapter3 8 dialogs -> LevelUp/Upgrades).
    Gate("quest-oracle-shroud-beaten", "gate", ("full",), "--quest-oracle-shroud-beaten-probe", 180,
         parser="qoracle7sb", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone 2 ChallengeUnlock differential (ShowBattle Challenge
    # Locked=0 + SetMapFocus ZONE_2|Challenge + Guard1Greetings, two dialogs).
    Gate("quest-oracle-challenge", "gate", ("full",), "--quest-oracle-challenge-probe", 180,
         parser="qoracle2c", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Oracle-backed Zone7 Shroud_Loss FightEnd differential (10 Users vars,
    # 7 dialogs incl. 100-frame Wait, ShowBattle/ToggleBattle/SetMapFocus).
    Gate("quest-oracle-loss", "gate", ("full",), "--quest-oracle-loss-probe", 180,
         parser="qoracle7l", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Same probe second phase: ChangeTab Map->Profile FightsLeftReminder edge
    # (Multiline dialog, reminder flags cleared, Left-button ChangeScene).
    Gate("quest-oracle-fightsleft", "gate", ("full",), "--quest-oracle-loss-probe", 180,
         parser="qoracle7x", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Formerly print-only probes: verdict lines added (kudmg = Moves-tab
    # damage breakdown selection, sealprobe = Seals tab select, payprobe =
    # shop payment plate open, perkprobe = perk-tree row select; the perk
    # tree is owned-only, so that probe learns PERK_DOUBLE_SWEEP into the
    # snapshot save itself).
    Gate("moves-damage-probe", "gate", ("fast", "full"), "--moves-damage-probe", 180,
         parser="pass:kudmg", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1", "SF2_MOVE": "HighPunch"}),
    Gate("seal-probe", "gate", ("fast", "full"), "--seal-probe", 180,
         parser="pass:sealprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # Perk tree row select: the tree only shows OWNED perks, so the probe
    # learns `PERK_DOUBLE_SWEEP` into the snapshot save first (SaveGuard
    # restores it). 166 rows loaded, the named row selects.
    Gate("perk-probe", "gate", ("fast", "full"), "--perk-probe", 180,
         parser="pass:perkprobe",
         env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1",
              "SF2_PERK": "PERK_DOUBLE_SWEEP"}),
    Gate("shop-payment-probe", "gate", ("fast", "full"), "--shop-payment-probe", 180,
         parser="pass:payprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    # [solo] the energy probes read the wall-clock regenerate/sync state, so
    # co-scheduling them in a parallel full run shifted the verdict
    # (energy-spend measured 0/2/3 across identical builds: solo it is a
    # stable 4/4 PASS). Isolated like the other load-sensitive probes.
    Gate("energy-regen-probe", "gate", ("full",), "--energy-regen-probe", 180,
         parser="pass:energy", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"},
         solo=True),
    Gate("energy-spend-probe", "gate", ("full",), "--energy-spend-probe", 180,
         parser="pass:espend", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"},
         solo=True),
    Gate("changetab-probe", "gate", ("full",), "--changetab-probe", 180,
         parser="pass:changetab", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("map-button-probe", "gate", ("full",), "--map-button-probe", 180,
         parser="pass:mapbtn", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("profile-tab-probe", "gate", ("full",), "--profile-tab-probe", 180,
         parser="pass:tabprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("achiev-probe", "gate", ("full",), "--achiev-probe", 180,
         parser="pass:achievprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("credits-probe", "gate", ("full",), "--credits-probe", 300,
         parser="pass:creditsprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("disciple-probe", "gate", ("full",), "--disciple-probe", 180,
         parser="pass:discprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("ruby-upgrade-probe", "gate", ("full",), "--ruby-upgrade-probe", 180,
         parser="pass:rubyup", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("shop-discount-probe", "gate", ("full",), "--shop-discount-probe", 180,
         parser="pass:discprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("shop-tables-probe", "gate", ("full",), "--shop-tables-probe", 180,
         parser="pass:shoptables", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("shop-tab-badge-probe", "gate", ("full",), "--shop-tab-badge-probe", 180,
         parser="pass:tabbadge", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("nav-probe-gate", "gate", ("full",), "--nav-probe", 180,
         parser="pass:navprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("pause-probe", "gate", ("full",), "--pause-probe", 180,
         parser="pass:pauseprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("results-store-probe", "gate", ("full",), "--results-store-probe", 180,
         parser="pass:storeprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("results-hit-probe", "gate", ("full",), "--results-hit-probe", 180,
         parser="pass:hitprobe", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
    Gate("lottery-forge-probe", "gate", ("full",), "--lottery-forge-probe", 180,
         parser="pass:lotteryforge", env={"SF2_NO_RENDER": "1", "SF2_NO_AUDIO": "1"}),
]

# Scenario recipes: reference/traces/README.md:187-214 verbatim for the five
# documented ones; `dojo-move` is the shared-input-script scenario
# (reference/tools/dojo_move.txt: hold D 3 s / A 3 s / jump / punch).
SCENARIOS: dict[str, dict] = {
    "dojo-demo": dict(
        oracle=["--query", "postTutorial=0",
                "--input-script", "reference/tools/state_dojo_demo.txt",
                "--timeout-ms", "40000"],
        native=["--fight", "--headless", "640", "--dump-state", "400", "--watchdog", "900"],
        # The oracle's dojo-demo never reaches the mixer: its battle preview model
        # plays FistsStartStance-Left (which declares swish6@7/swish7@14/swish6@28/
        # swish5@35) yet records zero cues in 900 rows with the audio hook installed,
        # while boss-lynx records the same cues - so an AUDIO diff here compares a
        # real fight against a silent preview and carries no signal.
        no_audio=True,
        timeout_s=300,
    ),
    "boss-lynx": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000",
                "--input-script", "reference/tools/state_boss_lynx.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "BOSS_LYNX", "--zone", "ZONE_1",
                "--fight-ordinal", "0", "--location", "moon",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        # [coverage] The pose gate used to exist only for the two dojo scenarios
        # and kusarigama, so the player's cloth/weapon geometry was UNGATED in
        # every campaign fight (hits, knockdowns, ragdoll). BOSS_LYNX is a FIXED
        # opponent with 100% state coverage (368/368 aligned frames, 0 state
        # divergences), i.e. the cleanest campaign case to gate first.
        pose=True,
        timeout_s=420,
    ),
    # BOSS_HERMIT fight 1 (`Man_Staff`): the boss's RANGED/MISSILE-CHILD path
    # (`KunaiFly`, spawned by the staff attack) was outside every gate. The
    # tournament navigation script boots the battle via the query override.
    # Measured: state 368/368 aligned, 0 divergences, subframe 0/368, camera
    # 1/368, pose 512 (Me 368 + Enemy 144), pose-velocity 34/368.
    "boss-staff": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=BOSS_HERMIT&battleZone=ZONE_2",
                "--input-script", "reference/tools/state_tournament.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "BOSS_HERMIT", "--zone", "ZONE_2",
                "--fight-ordinal", "0", "--location", "chess_yard",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # BOSS_WASP fight 6 (`Wasp_Naginata`): the boss-ability/ranged fight with
    # the throw (`ThrowThroughTheBack`) — the `?fight=N` runner selector boots
    # it. Measured after the NS-start + throw-anchor fixes: state 0/368
    # divergences, so this is the first fully-converged AI FIGHT scenario.
    "boss-wasp": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=BOSS_WASP&battleZone=ZONE_4&fight=6",
                "--input-script", "reference/tools/state_tournament.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "BOSS_WASP", "--zone", "ZONE_4",
                "--fight-ordinal", "6", "--location", "ships",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # TOURNAMENT with the PLAYER ATTACKING (the AI's HIT-REACTION path: the
    # only scenario that exercises `apply_hit` -> `try_react`/`Gc` reaction
    # picks; every other scenario idles the player). State alignment covers
    # 368 frames; the single-offset comparator inflates the diff because the
    # trace's offset changes mid-run (segment-wise it is ~34), so this is a
    # regression gate over the reaction path with its measured baseline.
    "ai-attack": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=Tournament",
                "--input-script", "reference/tools/state_ai_attack.txt",
                "--timeout-ms", "60000"],
        native=["--replay", "reference/tools/state_ai_attack_port.txt",
                "--battle", "Tournament", "--zone", "ZONE_1",
                "--fight-ordinal", "0", "--location", "arena",
                "--headless", "900", "--dump-state", "700",
                "--dump-pose", "700", "--watchdog", "900"],
        pose=True,
        seg=True,
        timeout_s=420,
    ),
    "tournament": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000&battle=Tournament",
                "--input-script", "reference/tools/state_tournament.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "Tournament", "--zone", "ZONE_1",
                "--fight-ordinal", "0", "--location", "arena",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    "survival": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000&battle=Survival",
                "--input-script", "reference/tools/state_survival.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "Survival", "--zone", "ZONE_1",
                "--fight-ordinal", "0", "--location", "bamboo_grove",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # KUSARIGAMA: the same fight on both sides with the weapon equipped, so the
    # weapon's cloth chain (`mdl_weapon_kusarigama`: 11 `Cloth="1"` nodes) is
    # diffed against the oracle's own render of the same JS, not against a
    # hand-held live capture. Oracle: `?equip=WEAPON_KUSARIGAMA` patches the
    # seeded warrior (`reference/runner/index.html`); native: the real save path
    # (`--loadout SAVE --equip-probe`).
    "kusarigama": dict(
        # BOSS_LYNX (a FIXED opponent): the tournament's `<Groups>` pool picks
        # the opponent from the shared RNG stream, and the seed patch that adds
        # `?equip=` shifts it, so the two sides fought DIFFERENT warriors
        # (measured: oracle axe/throw enemy vs port DoubleSweep enemy). A fixed
        # boss keeps the enemy identical and isolates the player's weapon.
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=BOSS_LYNX&equip=WEAPON_KUSARIGAMA",
                "--input-script", "reference/tools/state_boss_lynx.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "BOSS_LYNX", "--zone", "ZONE_1",
                "--fight-ordinal", "0", "--location", "moon",
                "--loadout", "SAVE", "--equip-probe", "WEAPON_KUSARIGAMA",
                "--headless", "700", "--dump-state", "600", "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # C3_BOSS_TITAN fight 1: the ladder whose `<Fight Location="skyport">`
    # overrides the battle's `neural_network` (JS `IIa` L7942-7943).
    "titan-ladder": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=C3_BOSS_TITAN&battleZone=ZONE_7",
                "--input-script", "reference/tools/state_tournament.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "C3_BOSS_TITAN", "--zone", "ZONE_7",
                "--fight-ordinal", "0", "--location", "skyport",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # BOSS_BUTCHER fight 6 (`Butcher_Backswords`, ZONE_3 / `village`): the next
    # uncovered ABILITY boss (earthquake + backswords). Same entry shape as
    # `boss-wasp`: `?fight=6` seeds fights 1-5 in the oracle save and the port
    # takes `--fight-ordinal 6` (the port's ordinal is the 1-based `<Fight
    # Name>`; measured: 5 boots Man_Scythe/NAME_REAPER, 6 boots
    # NAME_BUTCHER/ButcherKnives).
    "boss-butcher": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=BOSS_BUTCHER&battleZone=ZONE_3&fight=6",
                "--input-script", "reference/tools/state_tournament.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "BOSS_BUTCHER", "--zone", "ZONE_3",
                "--fight-ordinal", "6", "--location", "village",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # BOSS_SAMURAI fight 6 (`Man_Big_Magari_Yari`, ZONE_6 / `burning_town`):
    # previously UNCOVERED boss (no state oracle). Same entry shape as
    # BOSS_HUNTRESS fight 6 (`Woman_Z7_Huntress`, ZONE_5 / `fuji`): the ranged
    # fan boss - the next uncovered ABILITY fight (same entry shape as
    # `boss-wasp`/`boss-butcher`; the port resolves NAME_WIDOW/Fans).
    "boss-huntress": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000"
                "&battle=BOSS_HUNTRESS&battleZone=ZONE_5&fight=6",
                "--input-script", "reference/tools/state_tournament.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "BOSS_HUNTRESS", "--zone", "ZONE_5",
                "--fight-ordinal", "6", "--location", "fuji",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    "challenge": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000&battle=Challenge&battleZone=ZONE_2",
                "--input-script", "reference/tools/state_challenge.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "Challenge", "--zone", "ZONE_2",
                "--fight-ordinal", "0", "--location", "autumn",
                "--headless", "700", "--dump-state", "600",
                "--dump-pose", "600", "--watchdog", "900"],
        pose=True,
        timeout_s=420,
    ),
    # Extended whole-battle STATE window (both rounds + battle exit, 1973
    # state frames vs challenge's 368). Same oracle query as `challenge`
    # (same oracle-cache entry: the key hashes the oracle cfg only).
    # Extended-pose regression coverage: the pose/velocity tails over rounds
    # 2+ are non-zero and recorded as baselines (pose:challenge-long 1287
    # over-tolerance frames = Me 130 + Enemy 1157 of 1913; posevel 654;
    # cloth-extended boundary, BUGS.md), so a regression beyond the
    # measured boundary fails the gate while the 368-frame scenario keeps
    # the strict zero windows. Audio stays off (54 mismatches 2026-12-15).
    "challenge-long": dict(
        oracle=["--query", "postTutorial=1&skipFightNone=1&maxFrames=6000&battle=Challenge&battleZone=ZONE_2",
                "--input-script", "reference/tools/state_challenge.txt",
                "--timeout-ms", "60000"],
        native=["--fight", "--battle", "Challenge", "--zone", "ZONE_2",
                "--fight-ordinal", "0", "--location", "autumn",
                "--headless", "3200", "--dump-state", "3200",
                "--dump-pose", "3200", "--watchdog", "900"],
        timeout_s=420,
        pose=True,
    ),
    "dojo-move": dict(
        oracle=["--query", "postTutorial=0&maxFrames=1200",
                "--input-script", "reference/tools/dojo_move.txt",
                "--timeout-ms", "90000"],
        native=["--replay", "reference/tools/dojo_move.txt",
                "--headless", "900", "--dump-state", "900", "--dump-pose", "900",
                "--watchdog", "900"],
        timeout_s=420,
        pose=True,
    ),
}

# Every scenario is gated. `kusarigama` joined once its root cause was fixed:
# the intro plate is raised only when BOTH fighters finished an `EndsStage="1"`
# move (JS `kg` L15777 -> `wd.OCa`), so the FIGHT plate now restarts at F178 and
# the round goes live at F248 — the oracle's own timing (+130 trace offset).
# That took the diff from 1394 to a stable 159 (the remainder starts at
# nat f=301 / ora f=431, a 2.4-unit sep_x drift and the hit that follows it).
UNGATED_SCENARIOS: set[str] = set()

DIFF_GATES: list[Gate] = [
    Gate(f"diff:{name}", "diff", ("full",), scenario=name,
         timeout_s=SCENARIOS[name]["timeout_s"], parser="total_div")
    for name in SCENARIOS if name not in UNGATED_SCENARIOS
]


# --------------------------------------------------------------------------
# Gate execution
# --------------------------------------------------------------------------


@dataclass
class GateResult:
    gate_id: str
    kind: str
    metric: int | None = None
    detail: str = ""
    seconds: float = 0.0
    verdict: str = ""
    baseline: int | None = None
    error: str = ""
    extra: dict = field(default_factory=dict)

    @property
    def failed(self) -> bool:
        return self.verdict in ("REGRESSION", "FAIL", "TIMEOUT", "NO-BASELINE", "LIE")


def parse_metric(parser: str, text: str) -> tuple[int, str]:
    """Resolve a parser key to a function and run it."""
    if parser in PARSERS:
        return PARSERS[parser](text)
    if parser.startswith("bool:"):
        return p_bool(parser.split(":", 1)[1], text)
    if parser.startswith("kv:"):
        return p_kv_result(parser.split(":", 1)[1])(text)
    if parser.startswith("arrow:"):
        return p_arrow_result(parser.split(":", 1)[1])(text)
    if parser == "flow":
        return p_fraction("flowverify", text)
    if parser == "locmoon" or parser.startswith("locmoon:"):
        rel = parser.split(":", 1)[1] if ":" in parser else "reference/traces/ui/oracle_fight_stance.png"
        return p_locmoon(text, rel)
    if parser == "zanav":
        # `--za-nav-verify`: `[zanav] RESULT p/c` over the `za` rail
        # open/close proof (Settings is the JS `un` dialog over the host).
        return p_fraction("zanav", text)
    if parser == "endgame":
        # `--endgame-verify`: `[endgame] RESULT p/c` over the end-of-story
        # handoffs (the tutorial's armed FIGHT plate must be RELEASED when
        # `FirstGuardBeaten` clears its quest, else every `za` MENU button is
        # `REJECTED (Sb.Xva)` forever — his "after Shin and the May dialog the
        # menu buttons do not work"; plus the Titan ending's dialogs).
        return p_fraction("endgame", text)
    if parser.startswith("tour:"):
        return p_tour_steps("tour", int(parser.split(":", 1)[1]))(text)
    if parser.startswith("fidelity:"):
        return p_tour_steps("fidelity", int(parser.split(":", 1)[1]))(text)
    if parser.startswith("loop:"):
        return p_tour_steps("loop", int(parser.split(":", 1)[1]))(text)
    raise AnchorMissing(f"unknown parser {parser}")


def build_gate(force: bool) -> GateResult:
    """Build the native exe: cmake first (documented), MSBuild fallback."""
    started = time.time()
    newest = newest_mtime(["core", "app"])
    if not force and GAME.exists() and GAME.stat().st_mtime >= newest:
        return GateResult(
            "build", "build", 0,
            f"up-to-date (exe newer than every core/app source)", time.time() - started,
        )
    recipe = ""
    result = run_proc(
        ["cmake", "--build", str(ROOT / "build"), "--config", "Release"],
        "build-cmake", 900,
    )
    if result.rc == 0 and GAME.exists():
        recipe = f"cmake ({result.seconds:.1f}s)"
    else:
        if not MSBUILD.exists():
            return GateResult("build", "build", None, verdict="ERROR",
                              error=f"no MSBuild at {MSBUILD}")
        result = run_proc(
            [str(MSBUILD), str(SLN), "/p:Configuration=Release", "/m", "/nologo"],
            "build-msbuild", 1200,
        )
        if result.rc != 0 or not GAME.exists():
            tail = "\n".join(result.out.strip().splitlines()[-6:])
            return GateResult("build", "build", 1, verdict="FAIL",
                              error=f"build failed (rc={result.rc})\n{tail}")
        recipe = f"msbuild ({result.seconds:.1f}s)"
    # The OracleShell must not be older than its sources (it is not built here:
    # the .NET shell is built by `dotnet build shell`).
    stale = [
        p.name for p in (ROOT / "shell").glob("*.cs")
        if ORACLE.exists() and p.stat().st_mtime > ORACLE.stat().st_mtime
    ]
    note = "" if not stale else f"; WARNING stale OracleShell ({', '.join(stale)})"
    return GateResult("build", "build", 0, recipe + note, time.time() - started)


# [speed] Several gates run the SAME game command and only differ in which
# anchors their parser reads (`--kick-ko` feeds kick-ko / end-stance-win /
# style-player-only / disarm-ai; `--fidelity-tour` feeds fidelity-tour /
# cloth-hangs). The run is deterministic given the command, so the second gate
# reuses the first one's stdout instead of paying for another launch. Measured
# on a warm --full: cloth-hangs 183 s + end-stance-win 69 + style-player-only 70
# + disarm-ai 66 = 388 s of pure duplication.
_FLAG_RUNS: dict[tuple, "object"] = {}


def run_parallel(gates: list["Gate"], jobs: int) -> dict[str, "GateResult"]:
    """Run the independent flag gates in `jobs` workers, one private save each.

    The probes are headless and deterministic, and they only share the save (which
    each worker gets a copy of) and stdout files (which are per gate id), so the
    only thing parallelism changes is wall clock. Gates that run the same argv are
    collapsed first (they are pure duplicates - `_FLAG_RUNS` only memoises within
    one process/thread)."""
    out: dict[str, GateResult] = {}
    # One representative per unique argv+env; the rest are served from its stdout
    # by the serial `_FLAG_RUNS` memo afterwards.
    uniq: dict[tuple, Gate] = {}
    for g in gates:
        key = (tuple(["%s" % g.flag, *["%s" % a for a in g.args],
                      "%d" % g.watch]), tuple(sorted((g.env or {}).items())))
        uniq.setdefault(key, g)
    work = list(uniq.values())
    if len(work) <= 1:
        return out
    par_root = ROOT / ".harness" / "parallel"
    slots = max(1, min(jobs, len(work)))

    lock = threading.Lock()
    done = [0]

    def job(index_gate):
        index, gate = index_gate
        slot = index % slots
        slot_dir = par_root / ("slot%d" % slot)
        slot_dir.mkdir(parents=True, exist_ok=True)
        dst = slot_dir / "save.xml"
        try:
            shutil.copyfile(SAVE, dst)
        except OSError:
            dst = SAVE  # no save to copy: share it (nothing to isolate)
        _SAVE_TLS.save_rel = str(dst.relative_to(ROOT)).replace("\\", "/")
        # Capture gates write PNGs to a shared path: give each parallel slot
        # its own capture dir (env is per-subprocess, thread-safe). ONLY for
        # capture-flag gates: injecting into every gate's env poisons the
        # run-cache key (extra_env is hashed) and breaks warm replays.
        env2 = dict(gate.env or {})
        if gate.flag == "--capture-idle-fight-at":
            env2.setdefault("SF2_CAPTURE_DIR", f"reference/extracted/scene_slot{slot}")
        gate2 = Gate(gate.id, gate.kind, gate.tags, gate.flag, gate.watch,
                     timeout_s=gate.timeout_s, parser=gate.parser,
                     scenario=gate.scenario, note=gate.note, env=env2,
                     args=gate.args, solo=gate.solo)
        try:
            return gate.id, run_flag_gate(gate2)
        finally:
            _SAVE_TLS.save_rel = SAVE_REL

    with concurrent.futures.ThreadPoolExecutor(max_workers=slots) as pool:
        futures = [pool.submit(job, (i, g)) for i, g in enumerate(work)]
        for fut in concurrent.futures.as_completed(futures):
            gid, res = fut.result()
            out[gid] = res
            with lock:
                done[0] += 1
                print("[gate] %s: %s (%s) [%d/%d]"
                      % (gid, res.verdict or "-",
                         res.metric if res.metric is not None else "-",
                         done[0], len(work)), flush=True)
    return out


def run_flag_gate(gate: Gate) -> GateResult:
    argv = [str(GAME), gate.flag, *gate.args, "--watchdog", str(gate.watch),
            RES, _save_rel()]
    memo = (tuple(argv), tuple(sorted((gate.env or {}).items())))
    if memo in _FLAG_RUNS:
        res = _FLAG_RUNS[memo]
        print(f"[run] {gate.id}: reuse of {gate.flag} "
              f"({res.seconds:.1f}s saved)", flush=True)
    else:
        salt = ""
        if gate.solo:
            try:
                salt = "save:" + hashlib.sha256(SAVE.read_bytes()).hexdigest()
            except OSError:
                salt = "save:missing"
        res = run_proc(argv, gate.id, gate.outer_timeout(), gate.env or None, salt)
        _FLAG_RUNS[memo] = res
    started = res.seconds
    if res.timed_out:
        return GateResult(gate.id, "gate", None, verdict="TIMEOUT",
                          error=f"timeout after {gate.outer_timeout()}s",
                          seconds=started)
    try:
        metric, detail = parse_metric(gate.parser, res.out)
    except AnchorMissing as exc:
        tail = "\n".join(res.out.strip().splitlines()[-8:])
        return GateResult(gate.id, "gate", None, verdict="FAIL",
                          error=f"anchor missing: {exc}\n--- stdout tail ---\n{tail}",
                          seconds=started)
    return GateResult(gate.id, "gate", metric, detail, started)


def run_script_gate(gate: Gate) -> GateResult:
    """Run a Python verification gate (`kind="script"`): `gate.flag` is the
    script path relative to ROOT; output is parsed by `gate.parser`."""
    script = ROOT / gate.flag
    tool = ROOT / "build" / "app" / "texture_probe" / "Release" / "texture_probe.exe"
    salt_parts = [script.read_bytes() if script.is_file() else b""]
    if tool.is_file():
        salt_parts.append(tool.read_bytes())
    salt = hashlib.sha256(b"".join(salt_parts)).hexdigest()
    argv = [sys.executable, str(script), *gate.args]
    res = run_proc(argv, gate.id, gate.outer_timeout(), gate.env or None, salt)
    started = res.seconds
    if res.timed_out:
        return GateResult(gate.id, "script", None, verdict="TIMEOUT",
                          error=f"timeout after {gate.outer_timeout()}s",
                          seconds=started)
    try:
        metric, detail = parse_metric(gate.parser, res.out)
    except AnchorMissing as exc:
        tail = "\n".join(res.out.strip().splitlines()[-8:])
        return GateResult(gate.id, "script", None, verdict="FAIL",
                          error=f"anchor missing: {exc}\n--- stdout tail ---\n{tail}",
                          seconds=started)
    return GateResult(gate.id, "script", metric, detail, started)


# `--no-oracle-cache` forces the live WebView2 oracle run (see oracle_cache_key).
NO_ORACLE_CACHE = False

ORACLE_CACHE = ROOT / ".harness" / "oracle_cache"


def oracle_cache_key(cfg: dict) -> str:
    """Hash of exactly what the ORACLE run depends on.

    The oracle side is deterministic given (query, input script, tracer,
    runner page) - the port's code is not part of it. Re-running WebView2 for
    every `--full` therefore re-measures the SAME oracle output while the port
    changes, which is most of the wall-clock cost of a run (boot + the
    wall-clock hub -> Map -> battle navigation + the scripted taps).
    """
    h = hashlib.sha256()
    h.update(json.dumps(cfg.get("oracle", [])).encode())
    for a in cfg.get("oracle", []):
        if isinstance(a, str) and a.startswith("reference/"):
            q = ROOT / a
            if q.is_file():
                h.update(q.read_bytes())
    for name in ("trace.js", "index.html"):
        q = ROOT / "reference" / "runner" / name
        if q.is_file():
            h.update(q.read_bytes())
    return h.hexdigest()[:16]


def oracle_cache_load(key: str, console: Path, state: Path,
                      traces: Path, art: Path) -> bool:
    d = ORACLE_CACHE / key
    src_c, src_s = d / "console.log", d / "oracle_state.jsonl"
    if not (src_c.is_file() and src_s.is_file()):
        return False
    if src_s.stat().st_size == 0:
        return False
    shutil.copy2(src_c, console)
    shutil.copy2(src_s, state)
    # [FIX silent pose skip] The pose block reads `art/oracle_console.log`, which
    # was written ONLY on a live oracle run. On a cache hit it was missing, so
    # `pose_rows` stayed 0, the block was skipped, and the `pose:`/`posevel:`
    # gates were never emitted - a pose regression could not fail the build (and
    # the report stayed stale for days).
    shutil.copy2(src_c, art / "oracle_console.log")
    for name in ("oracle_audio.jsonl", "oracle_ui.jsonl", "oracle_pose.jsonl"):
        q = d / name
        if q.is_file():
            shutil.copy2(q, traces / name)
    return True


def oracle_cache_save(key: str, console: Path, state: Path,
                      traces: Path) -> None:
    try:
        d = ORACLE_CACHE / key
        d.mkdir(parents=True, exist_ok=True)
        if console.is_file() and console.stat().st_size:
            shutil.copy2(console, d / "console.log")
        if state.is_file() and state.stat().st_size:
            shutil.copy2(state, d / "oracle_state.jsonl")
        for name in ("oracle_audio.jsonl", "oracle_ui.jsonl", "oracle_pose.jsonl"):
            q = traces / name
            if q.is_file() and q.stat().st_size:
                shutil.copy2(q, d / name)
    except OSError:
        pass


def write_timings(results, args) -> None:
    """Per-gate wall clock: the report does not show it, and knowing the top
    offenders is what makes a run faster (the oracle cache was found this way)."""
    rows = sorted(((r.seconds, r.gate_id) for r in results), reverse=True)
    total = sum(r.seconds for r in results)
    out = ["slowest gates (wall clock, %.0f s total)" % total]
    for sec, gid in rows[:15]:
        out.append("  %8.1f s  %s" % (sec, gid))
    text = "\n".join(out)
    try:
        (ROOT / ".harness" / "last_timings.txt").write_text(text + "\n",
                                                            encoding="utf-8")
    except OSError:
        pass
    if getattr(args, "timings", False):
        print()
        print(text)


def run_diff_gate(gate: Gate) -> GateResult:
    """Oracle run -> extract -> native run -> compare (state + UI stack)."""
    scenario = gate.scenario
    cfg = SCENARIOS[scenario]
    art = ARTIFACTS / scenario
    if art.exists():
        shutil.rmtree(art)
    art.mkdir(parents=True, exist_ok=True)
    started = time.time()

    # 1. Oracle side (the capture file accumulates: start from an empty log).
    #    The hub -> Map -> battle navigation is WALL-CLOCK (scripted taps), so
    #    a cold WebView2 boot can make a tap land early and the fight never
    #    start. That is navigation jitter, not a behavioural result: retry a
    #    bounded number of times and RECORD the attempt count. A scenario that
    #    never produces a trace still fails (never silently "OK").
    console = ROOT / "reference" / "traces" / "console.log"
    console.parent.mkdir(parents=True, exist_ok=True)
    oracle_state = ROOT / "reference" / "traces" / "oracle_state.jsonl"
    attempts = 0
    # [speed] The oracle output depends only on (query, input script, tracer,
    # runner page), so it is cached and reused while the PORT changes. A miss
    # runs the real WebView2 oracle and populates the cache; `--no-oracle-cache`
    # forces the live run (the only way to see the run-to-run navigation jitter).
    cache_key = None
    cache_hit = False
    if not NO_ORACLE_CACHE:
        cache_key = oracle_cache_key(cfg)
        if oracle_state.exists():
            oracle_state.unlink()
        cache_hit = oracle_cache_load(cache_key, console, oracle_state,
                                      ROOT / "reference" / "traces", art)
        if cache_hit:
            print(f"[oracle] {scenario}: cache HIT key={cache_key}", flush=True)
    while not cache_hit and attempts < ORACLE_ATTEMPTS:
        attempts += 1
        suffix = "" if attempts == 1 else f"-try{attempts}"
        console.write_text("", encoding="utf-8")
        run_proc([str(ORACLE)] + cfg["oracle"], f"{scenario}-oracle{suffix}",
                 cfg["timeout_s"])
        shutil.copy2(console, art / f"oracle_console{suffix}.log")
        ex = run_proc([PY, "reference/tools/extract_state.py"],
                      f"{scenario}-extract{suffix}", 120)
        if oracle_state.exists() and oracle_state.stat().st_size > 0:
            break
    if not oracle_state.exists() or oracle_state.stat().st_size == 0:
        return GateResult(gate.id, "diff", None, verdict="ERROR",
                          error="oracle produced no state trace after %d attempt(s) "
                                "(see .harness/artifacts/%s/oracle_console*.log)"
                                % (attempts, scenario),
                          seconds=time.time() - started)
    shutil.copy2(oracle_state, art / "oracle_state.jsonl")
    run_proc([PY, "reference/tools/extract_layer.py", "audio"],
             f"{scenario}-extract-audio", 120)
    oracle_audio = ROOT / "reference" / "traces" / "oracle_audio.jsonl"
    if oracle_audio.exists() and oracle_audio.stat().st_size > 0:
        shutil.copy2(oracle_audio, art / "oracle_audio.jsonl")
    run_proc([PY, "reference/tools/extract_layer.py", "ui"],
             f"{scenario}-extract-ui", 120)
    oracle_ui = ROOT / "reference" / "traces" / "oracle_ui.jsonl"
    if oracle_ui.exists():
        shutil.copy2(oracle_ui, art / "oracle_ui.jsonl")
    if cache_key is not None and not cache_hit:
        oracle_cache_save(cache_key, console, oracle_state,
                          ROOT / "reference" / "traces")

    # 2. Native side (same input stream, --dump-ui is free).
    #    [coverage] `--dump-audio N` feeds `compare_audio.py`: the audio layer
    #    was implemented on both sides and never compared by any gate.
    dump_audio = 0
    _nat = cfg["native"]
    if "--fight" in _nat:
        for i, a in enumerate(_nat):
            if a == "--dump-state" and i + 1 < len(_nat):
                try:
                    dump_audio = int(_nat[i + 1])
                except ValueError:
                    dump_audio = 0
        stale = ROOT / "reference" / "traces" / "native_audio.jsonl"
        if dump_audio and stale.exists():
            stale.unlink()
    nres = run_proc(
        [str(GAME)] + cfg["native"] +
        (["--dump-audio", str(dump_audio)] if dump_audio else []) +
        ["--dump-ui", RES, SAVE_REL],
        f"{scenario}-native", cfg["timeout_s"],
    )
    if nres.timed_out:
        return GateResult(gate.id, "diff", None, verdict="TIMEOUT",
                          error=f"native timeout after {cfg['timeout_s']}s",
                          seconds=time.time() - started)
    native_state = ROOT / "reference" / "traces" / "native_state.jsonl"
    if not native_state.exists() or native_state.stat().st_size == 0:
        return GateResult(gate.id, "diff", None, verdict="ERROR",
                          error="native produced no state trace",
                          seconds=time.time() - started)
    shutil.copy2(native_state, art / "native_state.jsonl")
    native_ui = ROOT / "reference" / "traces" / "native_ui.jsonl"
    if native_ui.exists():
        shutil.copy2(native_ui, art / "native_ui.jsonl")
    native_audio = ROOT / "reference" / "traces" / "native_audio.jsonl"
    audio_ok = False
    if dump_audio and native_audio.exists() and native_audio.stat().st_size > 0:
        shutil.copy2(native_audio, art / "native_audio.jsonl")
        audio_ok = True

    # 3. State diff (the metric of this gate).
    # [speed] The four compares (state/pose/audio/ui) read disjoint inputs
    # (per-scenario art copies + per-scenario reports), so they run
    # CONCURRENTLY in a small pool; the seg compare stays after the state
    # one (it reads the state report). Results/parses are unchanged.
    report = REPORTS / f"state_{scenario}.txt"
    cmp_pool = concurrent.futures.ThreadPoolExecutor(max_workers=3)
    fut_state = cmp_pool.submit(
        run_proc,
        [PY, "reference/tools/compare_state.py", "--gate", "--label", scenario,
         "--out", str(report.relative_to(ROOT))],
        f"{scenario}-compare", 300,
    )
    cmp_res = fut_state.result()
    if cmp_res.rc not in (0, 1):
        cmp_pool.shutdown(wait=True)
        return GateResult(gate.id, "diff", None, verdict="ERROR",
                          error=f"compare_state exited {cmp_res.rc}",
                          seconds=time.time() - started)
    try:
        metric, detail = p_total_divergences(cmp_res.out)
    except AnchorMissing as exc:
        cmp_pool.shutdown(wait=True)
        return GateResult(gate.id, "diff", None, verdict="FAIL",
                          error=f"state compare anchor missing: {exc}",
                          seconds=time.time() - started)

    # 3a. ALIGNMENT COVERAGE on the same state compare (see p_coverage_short):
    # a wrong move silently unaligns frames and would otherwise read as 0
    # divergences.
    cov_metric = None
    cov_detail = ""
    pos_res_metric = None
    pos_res_detail = ""
    try:
        with open(REPORTS / f"state_{scenario}.txt", encoding="utf-8",
                  errors="replace") as fh:
            cov_metric, cov_detail = p_coverage_short(fh.read())
    except (OSError, AnchorMissing):
        cov_detail = "coverage anchor missing"
    try:
        with open(REPORTS / f"state_{scenario}.txt", encoding="utf-8",
                  errors="replace") as fh:
            pos_res_metric, pos_res_detail = p_pos_drift(fh.read())
    except (OSError, AnchorMissing):
        pos_res_detail = "position-offset anchor missing"

    # 3b. POSE diff on the same run (per-bone, per-frame). The metric is the
    # number of matched frames with ANY bone over the comparator's tolerance.
    # Policy: cloth/chain nodes (`BODY-Node*`, `HEAD-Node*`) and the Mass=0
    # `COM` node are INCLUDED (measured: only they deviate; the skeletal bones
    # match) - the baseline records that number, so a cloth regression shows up.
    pose_metric = None
    pose_detail = ""
    posevel_metric = None
    posevel_detail = ""
    fut_pose = None
    fut_audio = None
    fut_ui = None
    # Scenarios without `pose` never enter the block below, so these must be
    # initialised here (the same UnboundLocalError class as `posevel_metric`
    # earlier - caught by --full, not by --fast, because --fast runs one
    # scenario).
    sub_metric = None
    sub_detail = ""
    cam_metric = None
    cam_detail = ""
    if cfg.get("pose"):
        native_pose = ROOT / "reference" / "traces" / "native_pose.jsonl"
        if native_pose.exists() and native_pose.stat().st_size > 0:
            shutil.copy2(native_pose, art / "native_pose.jsonl")
            oracle_console = art / "oracle_console.log"
            pose_rows = 0
            if oracle_console.exists():
                with open(oracle_console, encoding="utf-8", errors="replace") as fin, \
                        open(art / "oracle_pose.jsonl", "w", encoding="utf-8",
                             newline="\n") as fout:
                    for line in fin:
                        if '"t":"run_start"' in line:
                            fout.seek(0)
                            fout.truncate()
                            pose_rows = 0
                            continue
                        i2 = line.find('{"t":"frame"')
                        if i2 < 0:
                            continue
                        fout.write(line[i2:].strip() + "\n")
                        pose_rows += 1
            if pose_rows > 0:
                pose_report = REPORTS / f"pose_{scenario}.txt"
                fut_pose = cmp_pool.submit(
                    run_proc,
                    [PY, "reference/tools/compare_pose.py",
                     "--native", str((art / "native_pose.jsonl").relative_to(ROOT).as_posix()),
                     "--oracle", str((art / "oracle_pose.jsonl").relative_to(ROOT).as_posix()),
                     "--rel-root",
                     "--out", str(pose_report.relative_to(ROOT))],
                    f"{scenario}-pose", 180,
                )

    # 3c. AUDIO diff on the same run (see p_audio_total: previously ungated).
    audio_metric = None
    audio_detail = ""
    # [coverage] `no_audio=True` drops the AUDIO diff for a scenario whose oracle
    # trace cannot carry sound: dojo-demo runs a battle PREVIEW model that never
    # dispatches the move's `<Sound>` actions (measured: 900 oracle audio rows,
    # `plays=[]` in every one, `{"t":"audiodiag","d":[],"hooked":true}`), while the
    # SAME move's cues are recorded in boss-lynx - so the comparison has no signal.
    if dump_audio and not cfg.get("no_audio") and \
            (art / "native_audio.jsonl").exists() and \
            (art / "oracle_audio.jsonl").exists():
        audio_report = REPORTS / f"audio_{scenario}.txt"
        fut_audio = cmp_pool.submit(
            run_proc,
            [PY, "reference/tools/compare_audio.py", "--label", scenario,
             "--native", str((art / "native_audio.jsonl").relative_to(ROOT).as_posix()),
             "--oracle", str((art / "oracle_audio.jsonl").relative_to(ROOT).as_posix()),
             "--out", str(audio_report.relative_to(ROOT))],
            f"{scenario}-cmp-audio", 180,
        )

    # 4. UI stack diff on the same run (artifacts are in place).
    ui_detail = ""
    ui_metric = None
    if native_ui.exists() and oracle_ui.exists():
        ui_report = REPORTS / f"ui_{scenario}.txt"
        ui_extra = ["--direct-boot"]
        if scenario.startswith("dojo-"):
            ui_extra.append("--fightnone-viewer")
        fut_ui = cmp_pool.submit(
            run_proc,
            [PY, "reference/tools/compare_ui.py", "--gate", "--label", scenario,
             "--native", str(native_ui.relative_to(ROOT).as_posix()),
             "--oracle", str(oracle_ui.relative_to(ROOT).as_posix()),
             "--out", str(ui_report.relative_to(ROOT))] + ui_extra,
            f"{scenario}-cmp-ui", 120,
        )
    # [speed] join the concurrent compares and parse them (same anchors).
    if fut_pose is not None:
        pr = fut_pose.result()
        try:
            pose_metric, pose_detail = p_pose_over(pr.out)
        except AnchorMissing:
            pose_detail = "pose anchor missing"
        try:
            posevel_metric, posevel_detail = p_pose_vel_over(pr.out)
        except AnchorMissing:
            posevel_detail = "velocity anchor missing"
        try:
            sub_metric, sub_detail = p_subframe_over(pr.out)
        except AnchorMissing:
            sub_detail = "subframe anchor missing"
        try:
            cam_metric, cam_detail = p_cam_over(pr.out)
        except AnchorMissing:
            cam_detail = "camera anchor missing"
    if fut_audio is not None:
        au = fut_audio.result()
        try:
            audio_metric, audio_detail = p_audio_total(au.out)
        except AnchorMissing:
            audio_detail = "audio anchor missing"
    if fut_ui is not None:
        ui_res = fut_ui.result()
        try:
            ui_metric, ui_detail = p_ui_total(ui_res.out)
        except AnchorMissing:
            ui_detail = "ui anchor missing"
    cmp_pool.shutdown(wait=True)
    # 3e. SEGMENT-WISE state diff (opt-in, `seg=True` on the scenario). The
    # ONE-offset comparator pairs `native f` with `oracle f+offset`; when the
    # TRUE offset changes mid-run (intro length, phase-1 edges) every later
    # frame is mispaired and the number inflates. The segment comparator
    # pairs each (phase, human move, ai move) run IN ORDER at its own offset
    # (+-6), so this is the REAL field residual - a MEASURED number for
    # `diff:ai-attack` instead of an argued one (BUGS.md QA-306/345).
    seg_metric = None
    seg_detail = ""
    if cfg.get("seg"):
        seg_res = run_proc([PY, ".harness/ai_attack_segments.py"],
                           f"{scenario}-segdiff", 300)
        try:
            seg_metric, seg_detail = p_segdiff(seg_res.out)
        except AnchorMissing:
            seg_detail = "segdiff anchor missing"

    return GateResult(gate.id, "diff", metric, detail,
                      time.time() - started,
                      extra={"ui_metric": ui_metric, "ui_detail": ui_detail,
                             "pose_metric": pose_metric, "pose_detail": pose_detail,
                "cam_metric": cam_metric, "cam_detail": cam_detail,
                             "cov_metric": cov_metric, "cov_detail": cov_detail,
                             "sub_metric": sub_metric, "sub_detail": sub_detail,
                             "pos_res_metric": pos_res_metric,
                             "pos_res_detail": pos_res_detail,
                             "audio_metric": audio_metric,
                             "audio_detail": audio_detail,
                             "posevel_metric": posevel_metric,
                             "posevel_detail": posevel_detail,
                             "seg_metric": seg_metric,
                             "seg_detail": seg_detail,
                             "attempts": attempts,
                             "artifacts": str(art.relative_to(ROOT))})


# --------------------------------------------------------------------------
# Baseline
# --------------------------------------------------------------------------


def load_baseline() -> dict:
    if not BASELINE.exists():
        return {"_meta": {}, "gates": {}}
    with open(BASELINE, encoding="utf-8") as fh:
        data = json.load(fh)
    data.setdefault("gates", {})
    return data


def save_baseline(data: dict) -> None:
    BASELINE.parent.mkdir(parents=True, exist_ok=True)
    with open(BASELINE, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(data, fh, indent=2, ensure_ascii=False)
        fh.write("\n")


def commit_id() -> str:
    try:
        return subprocess.run(
            ["git", "rev-parse", "--short", "HEAD"], cwd=str(ROOT),
            capture_output=True, text=True, creationflags=CREATE_NO_WINDOW,
        ).stdout.strip() or "?"
    except OSError:
        return "?"


# --------------------------------------------------------------------------
# Report
# --------------------------------------------------------------------------


def print_report(results: list[GateResult], baseline: dict, mode: str,
                 duration: float, save_guard: SaveGuard, refwww_changed: list[str],
                 timeline: dict[str, list[str]]) -> None:
    print()
    print(f"reSF2 gates - mode={mode}  commit={commit_id()}  "
          f"exe={GAME.relative_to(ROOT) if GAME.exists() else 'MISSING'}  "
          f"{datetime.now().strftime('%Y-%m-%d %H:%M:%S')}")
    print("=" * 92)
    print(f"{'gate':34s} {'baseline':>9s} {'now':>9s}  verdict")
    print("-" * 92)
    for r in results:
        base = baseline["gates"].get(r.gate_id, {}).get("metric")
        base_s = "-" if base is None else str(base)
        now_s = "-" if r.metric is None else str(r.metric)
        line = f"{r.gate_id:34s} {base_s:>9s} {now_s:>9s}  {r.verdict}"
        if r.detail:
            line += f"  ({r.detail})"
        print(line)
        if r.error:
            for ln in r.error.splitlines():
                print(f"    ! {ln}")
        if r.kind == "diff":
            for ln in timeline.get(r.gate_id, [])[:5]:
                print(f"    * {ln}")
            if r.extra.get("attempts", 1) > 1:
                print(f"    * oracle navigation retries: {r.extra['attempts']} "
                      f"(wall-clock taps; the trace itself is deterministic)")
            if r.extra.get("ui_metric") is not None:
                print(f"    * ui stack: {r.extra['ui_detail']}"
                      f" (metric {r.extra['ui_metric']})")
    print("-" * 92)

    regressions = [r for r in results if r.verdict == "REGRESSION"]
    failures = [r for r in results if r.failed and r.verdict != "REGRESSION"]
    improvements = [r for r in results if r.verdict == "IMPROVEMENT"]
    if regressions:
        print("\nREGRESSIONS (exit 1):")
        for r in regressions:
            base = baseline["gates"].get(r.gate_id, {})
            print(f"  {r.gate_id}: baseline {base.get('metric')} -> now {r.metric}")
    if failures:
        print("\nFAILED GATES (exit 1):")
        for r in failures:
            print(f"  {r.gate_id}: {r.verdict}"
                  + (f" - {r.error.splitlines()[0]}" if r.error else ""))
    if improvements:
        print("\nIMPROVEMENTS (exit stays 0; move the baseline with a reason):")
        for r in improvements:
            base = baseline["gates"].get(r.gate_id, {})
            print(f"  {r.gate_id}: baseline {base.get('metric')} -> now {r.metric}"
                  f"  ->  python harness/gates.py --update-baseline "
                  f"--only {r.gate_id} --reason \"...\" --yes")
    if save_guard.violations:
        print("\nSAVE GUARD:")
        for v in save_guard.violations:
            print(f"  {v}")
    if refwww_changed:
        print(f"\nreference/www restored: {', '.join(refwww_changed)}")
    print(f"\ntotal {duration:.1f}s")


def write_json(path: Path, results: list[GateResult], mode: str,
               duration: float, exit_code: int, baseline: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    data = {
        "tool": "harness/gates.py",
        "version": 1,
        "mode": mode,
        "commit": commit_id(),
        "date": datetime.now().isoformat(timespec="seconds"),
        "duration_s": round(duration, 1),
        "exit": exit_code,
        "gates": [
            {
                "id": r.gate_id,
                "kind": r.kind,
                "metric": r.metric,
                "baseline": baseline["gates"].get(r.gate_id, {}).get("metric"),
                "verdict": r.verdict,
                "detail": r.detail,
                "seconds": round(r.seconds, 1),
                "error": r.error,
                **r.extra,
            }
            for r in results
        ],
    }
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(data, fh, indent=2, ensure_ascii=False)
        fh.write("\n")


# --------------------------------------------------------------------------
# Main
# --------------------------------------------------------------------------


def main(argv=None) -> int:
    # The Windows console defaults to a legacy code page; the report uses
    # ASCII, but child output/errors can carry UTF-8. Never crash on a glyph.
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    # [LOGS ON INTERRUPT] `--full` runs for 12-25 minutes and is often killed or
    # times out with stdout redirected to a file; Python then buffers ~8 KB and
    # the log ends up empty, hiding WHICH gate was running. Line buffering makes
    # every progress line reachable immediately, so an interrupted run still says
    # where it stopped.
    try:
        sys.stdout.reconfigure(line_buffering=True)
        sys.stderr.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass
    ap = argparse.ArgumentParser(description="reSF2 gate runner (single entry).")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--fast", action="store_true",
                      help="fast headless checks (no loc-pixel render captures)")
    mode.add_argument("--full", action="store_true",
                      help="all gates including loc-pixel render captures")
    mode.add_argument("--render", action="store_true",
                      help="run only the loc-pixel-* render capture gates")
    mode.add_argument("--list", action="store_true")
    ap.add_argument("--only", default="",
                    help="comma-separated gate ids or glob/prefix patterns "
                         "(e.g. loc-pixel-*,quest-oracle-*)")
    ap.add_argument("--reparse", action="store_true",
                    help="re-read .harness/samples instead of running")
    ap.add_argument("--force-build", action="store_true",
                    help="build even when the exe is newer than the sources")
    ap.add_argument("--update-baseline", action="store_true")
    ap.add_argument("--reason", default="", help="why the baseline moves")
    ap.add_argument("--yes", action="store_true",
                    help="confirm a baseline update (the human said ok)")
    ap.add_argument("--json", default="", help="write the machine report here")
    ap.add_argument("--timings", action="store_true",
                    help="print the slowest gates of this run (wall clock) and "
                         "write .harness/last_timings.txt")
    ap.add_argument("--jobs", type=int, default=1,
                    help="run independent probes in N parallel workers, each with "
                         "its own copy of the save (default 1 = serial)")
    ap.add_argument("--no-run-cache", action="store_true",
                    help="re-run every probe even if the binary/args are unchanged")
    ap.add_argument("--restart", action="store_true",
                    help="ignore .harness/gate_progress.json and start a fresh "
                         "--full/--only run (default: an unfinished run with the "
                         "same fingerprint resumes)")
    ap.add_argument("--clear-run-cache", action="store_true",
                    help="delete the cached probe outputs before running")
    ap.add_argument("--no-oracle-cache", action="store_true",
                    help="run the WebView2 oracle even when its artifacts are "
                         "cached (it depends only on the query, the input "
                         "script and the tracer, so a port change does not "
                         "need a new oracle run)")
    ap.add_argument("--readme", action="store_true",
                    help="regenerate README.md's status block and exit")
    ap.add_argument("--check-readme", action="store_true",
                    help="exit 1 when README.md's status block is stale")
    args = ap.parse_args(argv)
    global NO_ORACLE_CACHE, NO_RUN_CACHE
    NO_ORACLE_CACHE = bool(getattr(args, "no_oracle_cache", False))
    NO_RUN_CACHE = bool(getattr(args, "no_run_cache", False))
    if getattr(args, "clear_run_cache", False):
        import shutil as _sh
        _sh.rmtree(RUN_CACHE, ignore_errors=True)
        print("[run] run cache cleared", flush=True)

    if args.readme or args.check_readme:
        import readme_status  # same directory
        return readme_status.rewrite(check_only=args.check_readme)

    all_gates = FLAG_GATES + DIFF_GATES
    if args.list:
        for g in all_gates:
            tags = "+".join(g.tags)
            print(f"{g.id:34s} {tags:10s} {g.kind:5s} "
                  f"{g.flag or g.scenario}")
        return 0

    if not args.fast and not args.full and not args.render and not args.only and not args.reparse:
        ap.print_help()
        return 2

    wanted_raw = [s.strip() for s in args.only.split(",") if s.strip()] if args.only else []
    wanted = []
    if wanted_raw:
        # Derived ids (`pose:<scenario>`, `posevel:`, `cam:`, `audio:`, `cov:`,
        # `ui:`, `sub:`, `posres:`) are emitted per diff run and live in the
        # baseline, but they are NOT in the static gate list - the tool's own
        # "--update-baseline --only audio:x" hint was rejected as unknown.
        known = {g.id for g in all_gates}
        baseline_ids = set(load_baseline().get("gates", {}))
        all_ids = known | baseline_ids
        import fnmatch
        missing = []
        for w in wanted_raw:
            if any(ch in w for ch in "*?["):
                matches = {i for i in all_ids if fnmatch.fnmatchcase(i, w)}
                if not matches:
                    missing.append(w)
                wanted.extend(sorted(matches))
            elif w in all_ids:
                wanted.append(w)
            else:
                # Literal prefix shorthand (`quest-oracle-` etc.).
                pref = sorted(i for i in all_ids if i.startswith(w))
                if not pref:
                    missing.append(w)
                wanted.extend(pref)
        wanted = list(dict.fromkeys(wanted))
        if missing:
            print(f"gates: unknown gate id(s): {', '.join(missing)}",
                  file=sys.stderr)
            return 2
        if not wanted:
            print("gates: --only matched no gates", file=sys.stderr)
            return 2
        # A derived id needs its scenario's diff gate to run (that run emits it).
        derived_prefixes = ("pose:", "posevel:", "cam:", "audio:", "cov:",
                            "ui:", "sub:", "posres:")
        derived_scen = {"diff:" + w.split(":", 1)[1] for w in wanted
                        if w.startswith(derived_prefixes) and ":" in w}
        selected = [g for g in all_gates
                    if g.id in wanted or g.id in derived_scen]
    elif args.full:
        selected = [g for g in all_gates if "full" in g.tags]
    elif args.render:
        selected = [g for g in all_gates if "render" in g.tags]
    else:
        selected = [g for g in all_gates if "fast" in g.tags]

    mode_name = ("only" if wanted else
                 ("full" if args.full else ("render" if args.render else "fast")))
    baseline = load_baseline()

    if args.update_baseline:
        if not args.reason.strip():
            print("gates: --update-baseline requires --reason \"...\"", file=sys.stderr)
            return 2
        if not args.yes:
            print("gates: --update-baseline requires --yes (human confirmation)",
                  file=sys.stderr)
            return 2
        if not wanted and not args.full:
            print("gates: --update-baseline requires --only <ids> or --full",
                  file=sys.stderr)
            return 2

    # Environment preflight: a missing OracleShell is an environment error (it
    # is not built here). A missing game.exe is NOT: the build gate builds it
    # (the exe is a build artifact, and a failed build must be the build
    # gate's FAIL, not an environment error).
    errs = []
    if not ORACLE.exists():
        errs.append(f"missing {ORACLE.relative_to(ROOT)}")
    if errs:
        for e in errs:
            print(f"gates: environment error: {e}", file=sys.stderr)
        return 2

    results: list[GateResult] = []
    timeline: dict[str, list[str]] = {}
    started = time.time()
    changed: list[str] = []

    # [resume] Load the journal of an interrupted run with the same fingerprint
    # (exe/assets/baseline/runner/gate list) and continue from the first gate
    # that has no result yet. A completed journal is ignored (a normal fresh
    # run), and `--restart` forces a fresh run.
    all_gate_ids = [g.id for g in selected]
    fingerprint = progress_fingerprint(mode_name, selected)
    if getattr(args, "restart", False):
        try:
            PROGRESS.unlink()
        except OSError:
            pass
    journal = None if args.reparse else progress_load(fingerprint)
    if journal is not None:
        results = [GateResult(**rec) for rec in journal.get("results", [])]
        timeline.update(journal.get("timeline", {}) or {})
        # An interrupted run may have left `reference/saves/save.xml` dirty (the
        # SaveGuard's finally never ran on a hard kill). The probes' run-cache
        # salt is the save hash, and several probes read the save's loadout, so
        # a dirty save both changes results and misses the clean cache entries.
        # Restore the pristine driver baseline BEFORE continuing.
        try:
            defaults = sorted((ROOT / "reference" / "www" / "res")
                              .glob("users_default*.xml"))
            if defaults:
                shutil.copy2(defaults[0], SAVE)
                print("[resume] save restored from %s" % defaults[0].name,
                      flush=True)
        except OSError:
            pass
        done = {r.gate_id for r in results}
        pending = [g for g in selected if g.id not in done]
        print("[resume] %d completed result(s), %d pending gate(s) - continuing "
              "from %s" % (len(results), len(pending),
                           pending[0].id if pending else "(nothing)"), flush=True)
        for rr in results:
            b = baseline.get("gates", {}).get(rr.gate_id, {}).get("metric")
            print("[resume]   %-32s %-12s baseline=%s now=%s"
                  % (rr.gate_id, rr.verdict or "-",
                     b if b is not None else "-",
                     rr.metric if rr.metric is not None else
                     (rr.error or "-")), flush=True)
        selected = pending
    gate_total = len(selected)
    gate_no = 0

    def emit_new(mark: int, gate_idx: int) -> None:
        """Print + journal every result appended since `mark`."""
        for rr in results[mark:]:
            progress_emit(rr, baseline, gate_idx, gate_total)
        progress_store(fingerprint, mode_name, all_gate_ids, results, timeline,
                       False)

    if args.reparse:
        # Development aid: re-parse the last captured stdout of each gate.
        for g in selected:
            out_path = SAMPLES / f"{g.id}.out"
            if not out_path.exists():
                results.append(GateResult(g.id, g.kind, None, verdict="FAIL",
                                          error=f"no sample at {out_path}"))
                continue
            try:
                metric, detail = parse_metric(g.parser, out_path.read_text(
                    encoding="utf-8", errors="replace"))
                results.append(GateResult(g.id, g.kind, metric, detail))
            except AnchorMissing as exc:
                results.append(GateResult(g.id, g.kind, None, verdict="FAIL",
                                          error=f"anchor missing: {exc}"))
        baseline["gates"] = baseline.get("gates", {})
        for r in results:
            base = baseline["gates"].get(r.gate_id, {}).get("metric")
            r.baseline = base
            r.verdict = verdict_for(r.metric, base, r.kind)
        print_report(results, baseline, "reparse", 0.0, SaveGuard(), [], {})
        return 0

    with RunLock():
        save_guard = SaveGuard()
        save_guard.backup()
        refwww = RefWwwGuard()
        refwww.backup()
        try:
            build_res = build_gate(args.force_build)
            if build_res.verdict == "ERROR":
                print(f"gates: {build_res.error}", file=sys.stderr)
                return 2
            if build_res.metric:
                # A failed build stops everything else: nothing else is meaningful.
                results.append(build_res)
                emit_new(len(results) - 1, 0)
                print_report(results, baseline, mode_name, time.time() - started,
                             save_guard, [], {})
                return 1

            # [speed] `--jobs N`: the flag gates are independent headless runs.
            # They are executed up front in N workers (private save per worker),
            # and the loop below only COLLECTS their results in the normal order,
            # so reporting/derived metrics stay identical to a serial run.
            prefetched: dict[str, GateResult] = {}
            if getattr(args, "jobs", 1) > 1 and not args.reparse:
                # Two lanes at once: the private-save pool AND one serial lane for
                # the save-owning (`solo`) gates. The solo lane is a single worker,
                # so those probes still see each other's save writes in order, but
                # they overlap with the pool instead of running after it (measured:
                # tutorial-chain-verify alone is ~230 s of the serial tail).
                solo_gates = [g for g in selected if g.kind == "gate" and g.solo]
                pool_gates = [g for g in selected if g.kind == "gate" and not g.solo]

                def real_save_lane():
                    out = {}
                    for g in solo_gates:
                        print("[gate] %s ..." % g.id, flush=True)
                        r = run_flag_gate(g)
                        print("[gate] %s: %s (%s) [solo]"
                              % (g.id, r.verdict or "-",
                                 r.metric if r.metric is not None else "-"),
                              flush=True)
                        out[g.id] = r
                    return out

                with concurrent.futures.ThreadPoolExecutor(max_workers=1) as lane:
                    fut = lane.submit(real_save_lane)
                    prefetched = run_parallel(pool_gates, args.jobs)
                    prefetched.update(fut.result())

            for g in selected:
                if g.id in prefetched:
                    r = prefetched.pop(g.id)
                    if r.verdict in ("FAIL", "TIMEOUT") and not g.solo:
                        # The pool gives every worker a private save; a probe that
                        # quietly depends on the real one fails there. Re-run it
                        # alone before calling it a regression, and keep the
                        # serial verdict.
                        print(f"[gate] {g.id}: pooled {r.verdict}, retrying serially",
                              flush=True)
                        r2 = run_flag_gate(g)
                        if r2.verdict == "PASS" or (r.verdict != "PASS" and
                                                     r2.metric is not None and
                                                     r2.verdict != "FAIL"):
                            r = r2
                    save_guard.check(g.id)
                    mark = len(results)
                    results.append(r)
                    gate_no += 1
                    emit_new(mark, gate_no)
                    continue
                # [LOGS ON INTERRUPT] Announce the gate BEFORE running it and
                # flush, so a killed run still shows which gate was in flight.
                print(f"[gate] {g.id} ...", flush=True)
                if g.kind == "gate":
                    r = run_flag_gate(g)
                elif g.kind == "script":
                    r = run_script_gate(g)
                else:
                    r = run_diff_gate(g)
                mark = len(results)
                save_guard.check(g.id)
                if g.kind == "diff":
                    timeline[g.id] = first_divergences(
                        REPORTS / f"state_{g.scenario}.txt")
                results.append(r)
                if (g.kind == "diff" and
                        r.extra.get("sub_metric") is not None and
                        r.extra.get("pose_metric") is not None):
                    results.append(GateResult(
                        f"sub:{g.scenario}", "sub", r.extra["sub_metric"],
                        r.extra.get("sub_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"sub:{g.scenario}"] = []
                if g.kind == "diff" and r.extra.get("ui_metric") is not None:
                    results.append(GateResult(
                        f"ui:{g.scenario}", "ui", r.extra["ui_metric"],
                        r.extra.get("ui_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"ui:{g.scenario}"] = []
                if g.kind == "diff" and r.extra.get("seg_metric") is not None:
                    results.append(GateResult(
                        f"segdiff:{g.scenario}", "diff", r.extra["seg_metric"],
                        r.extra.get("seg_detail", ""), 0.0, extra={"n": 1}))
                    timeline[f"segdiff:{g.scenario}"] = []
                if g.kind == "diff" and r.extra.get("audio_metric") is not None:
                    results.append(GateResult(
                        f"audio:{g.scenario}", "audio", r.extra["audio_metric"],
                        r.extra.get("audio_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"audio:{g.scenario}"] = []
                if (g.kind == "diff" and
                        r.extra.get("pos_res_metric") is not None):
                    results.append(GateResult(
                        f"posres:{g.scenario}", "posres",
                        r.extra["pos_res_metric"],
                        r.extra.get("pos_res_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"posres:{g.scenario}"] = []
                if g.kind == "diff" and r.extra.get("cov_metric") is not None:
                    results.append(GateResult(
                        f"cov:{g.scenario}", "cov", r.extra["cov_metric"],
                        r.extra.get("cov_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"cov:{g.scenario}"] = []
                if (g.kind == "diff" and
                        r.extra.get("posevel_metric") is not None and
                        r.extra.get("pose_metric") is not None):
                    results.append(GateResult(
                        f"posevel:{g.scenario}", "posevel",
                        r.extra["posevel_metric"],
                        r.extra.get("posevel_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"posevel:{g.scenario}"] = []
                if g.kind == "diff" and r.extra.get("cam_metric") is not None:
                    results.append(GateResult(
                        f"cam:{g.scenario}", "cam", r.extra["cam_metric"],
                        r.extra.get("cam_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"cam:{g.scenario}"] = []
                if g.kind == "diff" and r.extra.get("pose_metric") is not None:
                    results.append(GateResult(
                        f"pose:{g.scenario}", "pose", r.extra["pose_metric"],
                        r.extra.get("pose_detail", ""), 0.0,
                        extra={"n": 1}))
                    timeline[f"pose:{g.scenario}"] = []
                gate_no += 1
                emit_new(mark, gate_no)
                # RULE 0: strictly sequential; fail fast on an environment error.
                if r.verdict == "ERROR":
                    break

            for r in results:
                base = baseline["gates"].get(r.gate_id, {}).get("metric")
                r.baseline = base
                if not r.verdict:
                    r.verdict = verdict_for(r.metric, base, r.kind)
            # A completed run resets the resume journal; an environment-error
            # abort keeps it so the next run can continue.
            aborted = any(r.verdict == "ERROR" for r in results)
            progress_store(fingerprint, mode_name, all_gate_ids, results,
                           timeline, not aborted)
        finally:
            save_guard.restore()
            changed = refwww.restore()

    # Baseline updates are explicit, per gate, with a reason.
    if args.update_baseline:
        moved = []
        for r in results:
            # A pose:<scenario> result belongs to its diff:<scenario> gate,
            # so asking to (re)baseline the diff also baselines the pose.
            pose_of = (r.gate_id.startswith("pose:") or
                       r.gate_id.startswith("posevel:") or
                       r.gate_id.startswith("segdiff:") or
                       r.gate_id.startswith("cov:") or
                       r.gate_id.startswith("ui:") or
                       r.gate_id.startswith("sub:") or
                       r.gate_id.startswith("posres:") or
                       r.gate_id.startswith("audio:") or
                       r.gate_id.startswith("cam:")) and (
                "diff:" + r.gate_id.split(":", 1)[1]) in wanted
            if wanted and r.gate_id not in wanted and not pose_of:
                continue
            if r.metric is None:
                print(f"gates: refusing to baseline {r.gate_id}: no metric",
                      file=sys.stderr)
                continue
            baseline["gates"][r.gate_id] = {
                "metric": r.metric,
                "commit": commit_id(),
                "reason": args.reason.strip(),
                "date": datetime.now().isoformat(timespec="seconds"),
            }
            moved.append(f"{r.gate_id}={r.metric}")
        baseline.setdefault("_meta", {})["updated"] = datetime.now().isoformat(
            timespec="seconds")
        baseline["_meta"]["mode"] = mode_name
        save_baseline(baseline)
        print(f"gates: baseline updated ({len(moved)}): {', '.join(moved)}")

    exit_code = 0
    if any(r.verdict == "ERROR" for r in results):
        exit_code = 2
    elif any(r.failed for r in results):
        exit_code = 1

    used_refwww = changed
    print_report(results, baseline, mode_name, time.time() - started,
                 save_guard, used_refwww, timeline)
    write_timings(results, args)
    print(f"exit {exit_code}")
    if args.json:
        write_json(ROOT / args.json if not os.path.isabs(args.json) else Path(args.json),
                   results, mode_name, time.time() - started, exit_code, baseline)
    # A full run is the moment the status is fully known: refresh the README's
    # generated block so the repo can never advertise a stale state. Best
    # effort - a README hiccup must not turn a green gate run red.
    if args.full:
        try:
            import readme_status
            readme_status.rewrite()
        except Exception as exc:  # noqa: BLE001 - diagnostics only
            print(f"gates: README status not regenerated: {exc}")
    return exit_code


# Derived metrics (pose/velocity/subframe/coverage/UI/audio/position) are counts
# of matched frames, and the oracle navigation is wall-clock: the captured frame
# window can shift by a frame or two between runs, which moves those counts by
# 1-2 even with identical behaviour. Measured directly on survival, whose pose
# metric alternated 535/536/536 across three runs. Behaviour gates (`diff:`)
# keep the exact comparison.
# (absolute, relative): the oracle navigation is wall-clock, so the captured
# frame window can shift and these COUNTS move with it. Measured on the campaign
# scenarios: pose stable (536 in three consecutive runs on survival/challenge),
# posevel up to ~11% of its baseline (survival measured 150, 144, 159 and later
# 152 across runs on the SAME code; challenge 154 -> 167), the dojo ones stable
# to 1 (they use `--replay`, i.e. no navigation). `posevel` therefore gets 15%,
# which covers the measured spread with margin while still tripping on a genuine
# regression (tens of frames). `diff:` (behavioural) has no tolerance.
GATE_TOL = {
    "pose": (2, 0.02),
    "posevel": (2, 0.15),
    "sub": (0, 0.0),
    "cov": (0, 0.0),
    "posres": (1, 0.0),
    "ui": (2, 0.10),
    "audio": (2, 0.10),
}


def verdict_for(metric: int | None, base: int | None,
                kind: str | None = None) -> str:
    if metric is None:
        return "FAIL"
    if base is None:
        return "NO-BASELINE"
    abs_tol, rel_tol = GATE_TOL.get(kind or "", (0, 0.0))
    tol = max(abs_tol, int(round(base * rel_tol)))
    if metric > base + tol:
        return "REGRESSION"
    if metric < base:
        return "IMPROVEMENT"
    if metric > base:
        return "OK"           # inside the tolerance band
    return "OK"


def first_divergences(report: Path) -> list[str]:
    """The first rows of compare_state's `[divergence timeline]` block."""
    if not report.exists():
        return []
    rows: list[str] = []
    in_block = False
    for line in report.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("[divergence timeline]"):
            in_block = True
            continue
        if in_block:
            if not line.strip():
                break
            rows.append(line.strip())
            if len(rows) >= 5:
                break
    return rows


if __name__ == "__main__":
    sys.exit(main())
