#!/usr/bin/env python3
"""
tools/build_phase4_host.py — Fast parallel MinGW64 builder for tools/test_phase4_host.exe.

Compiles:
  - All 513 lifted C TUs (recomp/{exe,physx,apex,ntjobcode}/*.c) at -O0 into tools/obj_p4/lifted/
    (mtime-cached so iterating on shims/*.c only takes ~2 seconds!)
  - recomp/recomp_dispatch.c at -O1 into tools/obj_p4/runtime/
  - recomp/{sha256,pe_loader32,guest_alloc,eh32}.c + shims/*.c + tools/test_phase4_host.c
    at -O2 -Wall -Wextra -Werror into tools/obj_p4/runtime/
  - Links tools/test_phase4_host.exe via @link.rsp with 32 MB host stack (-Wl,--stack,33554432).
"""

import concurrent.futures
import glob
import os
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
MINGW_BIN = r"D:\AndroidTools\mingw64\bin"
GCC = os.path.join(MINGW_BIN, "gcc.exe")
GXX = os.path.join(MINGW_BIN, "g++.exe")

OBJ_ROOT = os.path.join(ROOT, "tools", "obj_p4")
OBJ_LIFTED = os.path.join(OBJ_ROOT, "lifted")
OBJ_RUNTIME = os.path.join(OBJ_ROOT, "runtime")
OUT_EXE = os.path.join(ROOT, "tools", "test_phase4_host.exe")

ENV = os.environ.copy()
ENV["PATH"] = MINGW_BIN + os.pathsep + ENV.get("PATH", "")


def newest_mtime(paths):
    m = 0.0
    for p in paths:
        if os.path.exists(p):
            t = os.path.getmtime(p)
            if t > m:
                m = t
    return m


def needs_rebuild(src, obj, dep_mtime):
    if not os.path.exists(obj):
        return True
    ot = os.path.getmtime(obj)
    return os.path.getmtime(src) > ot or dep_mtime > ot


def compile_one(task):
    src, obj, flags = task
    compiler = GXX if src.endswith(".cpp") else GCC
    cmd = [compiler] + flags + ["-c", src, "-o", obj]
    p = subprocess.run(cmd, env=ENV, capture_output=True, text=True)
    if p.returncode != 0:
        return (False, src, p.stdout + p.stderr)
    return (True, src, "")


def main():
    os.makedirs(OBJ_LIFTED, exist_ok=True)
    os.makedirs(OBJ_RUNTIME, exist_ok=True)

    recomp_hdrs = glob.glob(os.path.join(ROOT, "recomp", "*.h"))
    shim_hdrs = glob.glob(os.path.join(ROOT, "shims", "*.h"))
    lifted_dep_mtime = newest_mtime([os.path.join(ROOT, "recomp", "cpu32.h")])
    runtime_dep_mtime = newest_mtime(recomp_hdrs + shim_hdrs)

    lifted_srcs = []
    for sub in ("exe", "physx", "apex", "ntjobcode"):
        lifted_srcs.extend(sorted(glob.glob(os.path.join(ROOT, "recomp", sub, "*.c"))))

    runtime_srcs = [
        os.path.join(ROOT, "recomp", "sha256.c"),
        os.path.join(ROOT, "recomp", "pe_loader32.c"),
        os.path.join(ROOT, "recomp", "guest_alloc.c"),
        os.path.join(ROOT, "recomp", "eh32.c"),
        os.path.join(ROOT, "recomp", "engine_host.c"),
    ] + sorted(glob.glob(os.path.join(ROOT, "shims", "*.c"))) + sorted(
        glob.glob(os.path.join(ROOT, "shims", "*.cpp"))
    ) + [
        os.path.join(ROOT, "tools", "test_phase4_host.c"),
    ]
    dispatch_src = os.path.join(ROOT, "recomp", "recomp_dispatch.c")

    inc_recomp = os.path.join(ROOT, "recomp")
    inc_shims = os.path.join(ROOT, "shims")
    inc_ffmpeg = os.path.join(ROOT, "tools", "ffmpeg_win64", "include")
    lib_ffmpeg = os.path.join(ROOT, "tools", "ffmpeg_win64", "lib")

    lifted_flags = ["-std=c11", "-O0", "-g0", "-w", f"-I{inc_recomp}"]
    lifted_tailcall_flags = ["-std=c11", "-O1", "-foptimize-sibling-calls", "-g0", "-w", f"-I{inc_recomp}"]
    dispatch_flags = ["-std=c11", "-O2", "-g0", "-w", f"-I{inc_recomp}"]
    runtime_c_flags = [
        "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        f"-I{inc_recomp}", f"-I{inc_shims}", f"-I{inc_ffmpeg}",
    ]
    runtime_cpp_flags = [
        "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
        f"-I{inc_recomp}", f"-I{inc_shims}", f"-I{inc_ffmpeg}",
    ]

    tasks = []
    all_objs = []

    for src in lifted_srcs:
        base = os.path.splitext(os.path.basename(src))[0]
        obj = os.path.join(OBJ_LIFTED, base + ".o")
        all_objs.append(obj)
        if needs_rebuild(src, obj, lifted_dep_mtime):
            flags = lifted_tailcall_flags if base == "recomp_exe_0005" else lifted_flags
            tasks.append((src, obj, flags))

    disp_obj = os.path.join(OBJ_RUNTIME, "recomp_dispatch.o")
    all_objs.append(disp_obj)
    if needs_rebuild(dispatch_src, disp_obj, runtime_dep_mtime):
        tasks.append((dispatch_src, disp_obj, dispatch_flags))

    for src in runtime_srcs:
        base = os.path.splitext(os.path.basename(src))[0]
        obj = os.path.join(OBJ_RUNTIME, base + ".o")
        all_objs.append(obj)
        if needs_rebuild(src, obj, runtime_dep_mtime):
            flags = runtime_cpp_flags if src.endswith(".cpp") else runtime_c_flags
            tasks.append((src, obj, flags))

    t0 = time.time()
    workers = max(1, os.cpu_count() or 8)
    print(f"[build_phase4_host] Total objects: {len(all_objs)}, to compile: {len(tasks)} (workers={workers})")

    if tasks:
        done = 0
        failed = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            for ok, src, err in ex.map(compile_one, tasks):
                done += 1
                if not ok:
                    failed.append((src, err))
                    print(f"  [FAIL] {os.path.basename(src)}:\n{err}", flush=True)
                elif done % 50 == 0 or done == len(tasks):
                    print(f"  compiled {done}/{len(tasks)} ({time.time() - t0:.1f}s)", flush=True)
        if failed:
            print(f"[build_phase4_host] {len(failed)} compilation error(s)!", file=sys.stderr)
            return 1

    # Write response file with forward slashes for GCC linker
    rsp_path = os.path.join(OBJ_ROOT, "link.rsp")
    with open(rsp_path, "w", encoding="utf-8") as f:
        for obj in all_objs:
            f.write('"' + obj.replace("\\", "/") + '"\n')

    t_link = time.time()
    print(f"[build_phase4_host] Linking {OUT_EXE} ({len(all_objs)} objects)...", flush=True)
    link_cmd = [
        GXX, "-O2", "-Wl,--stack,33554432",
        f"@{rsp_path}",
        os.path.join(lib_ffmpeg, "libavformat.a"),
        os.path.join(lib_ffmpeg, "libavcodec.a"),
        os.path.join(lib_ffmpeg, "libavutil.a"),
        "-o", OUT_EXE,
        "-lm", "-lwinmm", "-luser32", "-lgdi32", "-lbcrypt",
    ]
    p = subprocess.run(link_cmd, env=ENV, capture_output=True, text=True)
    if p.returncode != 0:
        print(f"[build_phase4_host] LINK FAILED:\n{p.stdout}\n{p.stderr}", file=sys.stderr)
        return 1

    sz_mb = os.path.getsize(OUT_EXE) / (1024 * 1024)
    print(f"[build_phase4_host] OK: {OUT_EXE} ({sz_mb:.2f} MB, link {time.time() - t_link:.1f}s, total {time.time() - t0:.1f}s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
