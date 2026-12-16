#!/usr/bin/env python3
"""
tools/regen_recomp.py — One-command regeneration of all lifted C code from YOUR copy of the game.

The git repository ships no game code. Everything under recomp/{exe,physx,apex,ntjobcode}/,
recomp/exe/wwise_fast/, recomp/exe/hot_fast/, recomp/ntjobcode/fast/ and
recomp/recomp_{dispatch.c,decls.h,sources.cmake} is generated
from the retail PC binaries by this script, which replays the exact layout of the tested
build (recomp/recomp_layout.txt.gz: function addresses and sizes only) and then checks the
result byte-for-byte against recomp/recomp_generated.sha256.

Usage (from the repository root):
    python tools/regen_recomp.py --game-dir "D:/Games/DmC Devil May Cry"
    python tools/regen_recomp.py                     # if Binaries/ already sits in the repo root

Steps:
  1. Link <game-dir>/Binaries into the repository (directory junction / symlink, read-only use)
  2. tools/rebase_modules.py      verify SHA-256 of the EXE + 13 middleware DLLs, rebase DLLs
  3. replay lift                  recomp/recomp_layout.txt.gz -> 530 lifted C translation units
  4. dispatch / decls / CMake     tools/lift_multi.py writer
  5. tools/fix_nop_fallthroughs.py, tools/instrument_cxx_try.py
  6. tools/devirt_wwise_tus.py, tools/optimize_wwise_tus.py   (Wwise fast path)
  7. recomp/patches/*.patch       hand-written fixes (added lines only, zero context)
  8. tools/devirt_all_tus.py      constant guest calls -> direct C calls (all TUs)
     tools/optimize_hot_tus.py    NTJobCode + top 18 hot UE3 fast-path TUs
  9. verify every generated file against recomp/recomp_generated.sha256

Requires Python 3.10+ with pefile and capstone, and the tools/pcrecomp submodule with
shims/third_party/patches/pcrecomp-lift32_cpu.patch applied. Takes roughly 10-30 minutes.
Nothing inside the game folder is ever written.
"""

import argparse
import concurrent.futures
import glob
import gzip
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
TOOLS = os.path.join(REPO_ROOT, "tools")
RECOMP = os.path.join(REPO_ROOT, "recomp")
LAYOUT_PATH = os.path.join(RECOMP, "recomp_layout.txt.gz")
HASHES_PATH = os.path.join(RECOMP, "recomp_generated.sha256")
GROUPS = ("exe", "physx", "apex", "ntjobcode")
EXE_REL = os.path.join("Binaries", "Win32", "DMC-DevilMayCry.exe")


def step(n, msg):
    print(f"\n=== [{n}/9] {msg} ===", flush=True)


def die(msg):
    print(f"\n[regen] ERROR: {msg}", file=sys.stderr, flush=True)
    raise SystemExit(1)


def run_tool(script, *args):
    cmd = [sys.executable, os.path.join(TOOLS, script), *args]
    t0 = time.time()
    rc = subprocess.call(cmd, cwd=REPO_ROOT)
    if rc != 0:
        die(f"{script} failed (exit {rc})")
    print(f"[regen] {script} done in {time.time() - t0:.1f}s", flush=True)


def link_game(game_dir):
    """Make <repo>/Binaries point at the user's game Binaries folder (never copies, never writes)."""
    target = os.path.join(REPO_ROOT, "Binaries")
    if os.path.isfile(os.path.join(REPO_ROOT, EXE_REL)):
        print(f"[regen] Using game binaries at {target}")
        return
    if not game_dir:
        die("Binaries/ not found in the repository root. Pass --game-dir <folder containing Binaries/, DevilGame/, Engine/>.")
    src = os.path.abspath(os.path.join(game_dir, "Binaries"))
    if not os.path.isfile(os.path.join(game_dir, EXE_REL)):
        die(f"{os.path.join(game_dir, EXE_REL)} not found. --game-dir must be the folder that contains Binaries/.")
    if os.path.lexists(target):
        die(f"{target} exists but does not contain the game EXE; move it away first.")
    if os.name == "nt":
        rc = subprocess.call(["cmd", "/c", "mklink", "/J", target, src], stdout=subprocess.DEVNULL)
        if rc != 0:
            die("could not create a directory junction for Binaries/")
    else:
        os.symlink(src, target, target_is_directory=True)
    print(f"[regen] Linked {target} -> {src}")


def check_prereqs():
    try:
        import capstone  # noqa: F401
        import pefile  # noqa: F401
    except ImportError as exc:
        die(f"missing Python module ({exc.name}); run: python -m pip install pefile capstone")
    lifter = os.path.join(TOOLS, "pcrecomp", "tools", "lift", "lift32_cpu.py")
    if not os.path.isfile(lifter):
        die("tools/pcrecomp is empty; run: git submodule update --init --recursive")
    patch = os.path.join(REPO_ROOT, "shims", "third_party", "patches", "pcrecomp-lift32_cpu.patch")
    probe = subprocess.call(["git", "-C", os.path.join(TOOLS, "pcrecomp"), "apply", "--reverse", "--check", patch],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if probe != 0:
        die("tools/pcrecomp does not have the project patch applied; run:\n"
            "  git -C tools/pcrecomp apply ../../shims/third_party/patches/pcrecomp-lift32_cpu.patch")
    for p in (LAYOUT_PATH, HASHES_PATH):
        if not os.path.isfile(p):
            die(f"{os.path.relpath(p, REPO_ROOT)} is missing")


def load_layout():
    tus = []
    with gzip.open(LAYOUT_PATH, "rt", encoding="utf-8") as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            if line.startswith("@ "):
                _, path, mid = line.split()
                tus.append((path, mid, []))
            else:
                va, sz = line.split()
                tus[-1][2].append((int(va, 16), int(sz)))
    return tus


def clean_generated():
    for grp in GROUPS:
        d = os.path.join(RECOMP, grp)
        for p in glob.glob(os.path.join(d, "*.c")):
            os.remove(p)
    shutil.rmtree(os.path.join(RECOMP, "exe", "wwise_fast"), ignore_errors=True)
    shutil.rmtree(os.path.join(RECOMP, "exe", "hot_fast"), ignore_errors=True)
    shutil.rmtree(os.path.join(RECOMP, "ntjobcode", "fast"), ignore_errors=True)


def replay_lift(workers):
    sys.path.insert(0, TOOLS)
    import lift_multi  # noqa: E402

    meta = json.load(open(os.path.join(RECOMP, "modules_meta.json")))
    mods = {m["id"]: m for m in meta["modules"]}
    pe_cache = {}
    tasks = []
    for path, mid, funcs in load_layout():
        m = mods[mid]
        pe_path = os.path.join(REPO_ROOT, m["analysis_path"])
        load_base = int(m["load_base"], 16)
        if mid not in pe_cache:
            pe_cache[mid] = lift_multi.parse_reloc_vas(pe_path, load_base)
        relocs, img_size = pe_cache[mid]
        tasks.append((pe_path, load_base, img_size, int(m["code_start"], 16), int(m["code_end"], 16),
                      relocs, funcs, os.path.join(REPO_ROOT, path), mid))

    clean_generated()
    t0 = time.time()
    all_vas = []
    done = 0
    with concurrent.futures.ProcessPoolExecutor(max_workers=workers) as pool:
        futs = [pool.submit(lift_multi._worker_lift_chunk, t) for t in tasks]
        for fut in concurrent.futures.as_completed(futs):
            mid, rel_c, vas, errs, _todos, _s = fut.result()
            if errs:
                die(f"lift errors in {rel_c}: {errs[:5]}")
            all_vas.extend(vas)
            done += 1
            if done % 25 == 0 or done == len(tasks):
                print(f"  {done}/{len(tasks)} TUs ({len(all_vas):,} functions) [{time.time() - t0:.0f}s]", flush=True)
    if len(set(all_vas)) != len(all_vas):
        die("duplicate function VAs in layout")
    return lift_multi, sorted(all_vas)


def write_tables(lift_multi, all_vas):
    pruned = json.load(open(os.path.join(RECOMP, "pruned_editor_funcs.json")))["pruned"]
    pruned_vas = sorted(int(x, 16) for x in pruned)
    group_sources = {}
    for grp in GROUPS:
        group_sources[grp] = [os.path.relpath(p, REPO_ROOT).replace("\\", "/")
                              for p in sorted(glob.glob(os.path.join(RECOMP, grp, "*.c")))]
    hdr = os.path.join(RECOMP, "recomp_dispatch.h")
    old = open(hdr, "rb").read()
    st = os.stat(hdr)
    lift_multi.write_dispatch_and_cmake(all_vas, pruned_vas, group_sources)
    if open(hdr, "rb").read() == old:
        os.utime(hdr, (st.st_atime, st.st_mtime))  # keep the hand-maintained header untouched


def run_instrument():
    out = subprocess.run([sys.executable, os.path.join(TOOLS, "instrument_cxx_try.py"), "--dry-run"],
                         cwd=REPO_ROOT, capture_output=True, text=True)
    sys.stdout.write(out.stdout)
    if out.returncode != 0 or "missing EXE entrypoints to lift=0" not in out.stdout:
        die("instrument_cxx_try.py reports EH entrypoints missing from the layout; the game build does not match.")
    run_tool("instrument_cxx_try.py")


def apply_hand_patches():
    """Apply recomp/patches/*.patch: zero-context unified diffs that only ADD hand-written lines
    (ARM64 memory-ordering fences, locks) to generated TUs. Pure Python, no git/patch needed."""
    import re
    hunk_re = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
    patches = sorted(glob.glob(os.path.join(RECOMP, "patches", "*.patch")))
    for pp in patches:
        target, hunks, cur = None, [], None
        for line in open(pp, encoding="utf-8").read().splitlines():
            if line.startswith("+++ "):
                target = line[4:].strip()
                target = target[2:] if target.startswith("b/") else target
            elif line.startswith("--- ") or line.startswith("\\"):
                continue
            elif line.startswith("@@"):
                m = hunk_re.match(line)
                if not m or (m.group(2) or "1") != "0":
                    die(f"{os.path.basename(pp)}: only zero-context, additions-only hunks are supported")
                cur = (int(m.group(1)), [])
                hunks.append(cur)
            elif line.startswith("+") and cur is not None:
                cur[1].append(line[1:])
            elif line.startswith("-") and cur is not None:
                die(f"{os.path.basename(pp)}: patch removes lines; not supported")
        path = os.path.join(REPO_ROOT, target)
        lines = open(path, encoding="utf-8", newline="").read().split("\n")
        eol = "\r" if lines and lines[0].endswith("\r") else ""  # keep the TU's own line endings
        for after, added in sorted(hunks, key=lambda h: h[0], reverse=True):
            lines[after:after] = [a + eol for a in added]
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write("\n".join(lines))
        print(f"[regen] {os.path.basename(pp)}: +{sum(len(h[1]) for h in hunks)} lines -> {target}", flush=True)
    if not patches:
        print("[regen] no hand-written patches", flush=True)


def file_hash(path):
    """SHA-256 with CRLF normalised to LF (Windows Python writes CRLF, Linux/macOS LF)."""
    return hashlib.sha256(open(path, "rb").read().replace(b"\r\n", b"\n")).hexdigest()


def verify():
    bad, ok = [], 0
    with open(HASHES_PATH, encoding="utf-8") as f:
        for line in f:
            h, rel = line.rstrip("\n").split("  ", 1)
            p = os.path.join(REPO_ROOT, rel)
            if not os.path.isfile(p):
                bad.append(f"missing  {rel}")
            elif file_hash(p) != h:
                bad.append(f"differs  {rel}")
            else:
                ok += 1
    return ok, bad


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--game-dir", help="folder that contains Binaries/, DevilGame/ and Engine/")
    ap.add_argument("--workers", type=int, default=max(1, min(12, os.cpu_count() or 4)))
    ap.add_argument("--verify-only", action="store_true", help="only check existing generated files")
    args = ap.parse_args()
    t0 = time.time()

    if args.verify_only:
        ok, bad = verify()
        print(f"[regen] {ok} generated files match" + (f", {len(bad)} do not:" if bad else ""))
        for b in bad[:40]:
            print("  " + b)
        return 1 if bad else 0

    check_prereqs()
    step(1, "Game binaries")
    link_game(args.game_dir)
    step(2, "Verify and rebase game modules")
    run_tool("rebase_modules.py")
    step(3, f"Lift x86 code to C ({args.workers} workers)")
    lift_multi, all_vas = replay_lift(args.workers)
    step(4, f"Dispatch table, declarations and CMake list ({len(all_vas):,} functions)")
    write_tables(lift_multi, all_vas)
    step(5, "Post-lift fixes")
    run_tool("fix_nop_fallthroughs.py")
    run_instrument()
    step(6, "Wwise fast path")
    run_tool("devirt_wwise_tus.py")
    run_tool("optimize_wwise_tus.py")
    step(7, "Hand-written fixes")
    apply_hand_patches()
    step(8, "Direct calls and hot fast-path TUs")
    run_tool("devirt_all_tus.py")
    run_tool("optimize_hot_tus.py")
    step(9, "Verify against the tested build")
    ok, bad = verify()
    mins = (time.time() - t0) / 60
    if bad:
        for b in bad[:40]:
            print("  " + b)
        die(f"{len(bad)} generated files differ from recomp/recomp_generated.sha256 ({ok} match). "
            "Check that your game files are the expected Steam build.")
    print(f"\n[regen] OK: {ok} generated files are byte-identical to the tested build ({mins:.1f} min).")
    print("[regen] You can now build the APK: gradle -p android assembleDebug")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
