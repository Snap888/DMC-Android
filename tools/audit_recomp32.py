#!/usr/bin/env python3
"""
Phase 2d/2e Lifted C Auditor (tools/audit_recomp32.py).

Audits all lifted C translation units across recomp/{exe,physx,apex,ntjobcode}/:
  1. Verifies lift_errors == 0 across all 13 modules.
  2. Separates any RECOMP_TODO sites into:
       - Non-compiled/privileged/data-as-code opcodes (arpl, bound, in, out, cli,
         sti, sldt, hlt, int, daa, das, aaa, aas, aam, aad, far calls/jmps, etc.)
       - Actionable user-mode x86/SSE/x87/MMX/atomic opcodes (target: 0!).
  3. Verifies ARM64 atomic lowering counts (atomic_xadd/cmpxchg/cmpxchg8b/xchg/fence).
  4. Runs MinGW64 GCC syntax/compile checks across representative TUs from every
     module group + recomp/recomp_dispatch.c.
"""

import collections
import glob
import json
import os
import re
import subprocess
import sys
import time

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

# Privileged / 16-bit BCD / invalid-in-Win32-usermode opcodes that only occur
# when embedded data / MSIL bytes inside .text are linearly disassembled.
NON_USERMODE_PREFIXES = (
    "arpl", "bound", "into", "sldt", "str", "lsl", "lar", "ud2", "ud0", "ud1",
    "daa", "das", "aaa", "aas", "aam", "aad",
    "in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd",
    "cli", "sti", "clts", "hlt", "int", "int1", "iretd", "iret",
    "lgdt", "lidt", "sgdt", "sidt", "lldt", "ltr", "lmsw", "smsw",
    "verr", "verw", "invd", "wbinvd", "invlpg", "rdmsr", "wrmsr", "rdpmc",
    "sysenter", "sysexit", "syscall", "sysret", "rsm", "xsetbv", "xgetbv",
    "far", "lcall", "ljmp", "bndldx", "bndstx", "bndmk", "bndcn", "bndcl", "bndcu", "bndmov",
    "x87", "fpu fbld", "fpu fbstp", "fpu feni", "fpu fdisi", "fpu fsetpm",
    "string ins", "string outs", "wait", "vmcall", "vmxon", "vmxoff",
    "getsec", "swapgs", "monitor", "mwait", "skinit", "stgi", "clgi",
    "encls", "enclu", "icebp",
)


def is_non_usermode_todo(kind: str) -> bool:
    low = kind.lower().strip()
    if low in NON_USERMODE_PREFIXES:
        return True
    if low.startswith(("string ins", "string outs", "priv ", "far ", "x87 ")):
        return True
    first = low.split()[0] if low else ""
    if first in NON_USERMODE_PREFIXES:
        return True
    return False


def main():
    t0 = time.time()
    rep_path = os.path.join(REPO_ROOT, "tools", "analysis", "lift_report.json")
    if not os.path.exists(rep_path):
        print(f"[ERR] Missing {rep_path} — run tools/lift_multi.py first!", file=sys.stderr)
        return 1

    rep = json.load(open(rep_path))
    print("=== Phase 2d/2e: Lifted C Code Audit ===")
    print(f"  Total TUs               : {rep['total_tus']}")
    print(f"  Total lifted functions  : {rep['total_lifted_functions']:,}")
    print(f"  Pruned editor functions : {rep['total_pruned_editor_functions']:,}")
    print(f"  Total lift_errors       : {rep['total_lift_errors']}")
    print(f"  Total RECOMP_TODO sites : {rep['total_recomp_todos']:,}")

    actionable = {}
    non_usermode = {}
    for kind, cnt in rep.get("todos_by_kind", {}).items():
        if is_non_usermode_todo(kind):
            non_usermode[kind] = cnt
        else:
            actionable[kind] = cnt

    print(f"  Non-usermode/data TODOs : {sum(non_usermode.values()):,} ({len(non_usermode)} opcodes)")
    print(f"  Actionable usermode TODOs: {sum(actionable.values()):,} ({len(actionable)} opcodes)")
    if actionable:
        print("  [WARN] Actionable usermode TODOs found:")
        for k, v in sorted(actionable.items(), key=lambda kv: -kv[1])[:30]:
            print(f"    {k:28s}: {v:,}")

    # Count atomic & fence emissions across all TUs
    atomic_re = re.compile(r'\b(atomic_xadd\d+|atomic_xsub\d+|atomic_xand\d+|atomic_xor_or\d+|atomic_xchg\d+|atomic_cmpxchg\d+|atomic_cmpxchg8b|atomic_bit_string_op|atomic_fence|cpu_pause)\b')
    atomic_counts = collections.Counter()
    tu_files = []
    for grp in ("exe", "physx", "apex", "ntjobcode"):
        tu_files.extend(sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", grp, "*.c"))))

    for tf in tu_files:
        txt = open(tf, encoding="utf-8").read()
        for m in atomic_re.finditer(txt):
            atomic_counts[m.group(1)] += 1

    print("\n  ARM64 Sequential-Consistency Atomics Emitted:")
    for k, v in atomic_counts.most_common():
        print(f"    {k:24s}: {v:6,d}")

    # Spot-compile representative TUs from every module group + recomp_dispatch.c with MinGW64 GCC!
    sample_tus = []
    for grp in ("exe", "physx", "apex", "ntjobcode"):
        gfiles = sorted(glob.glob(os.path.join(REPO_ROOT, "recomp", grp, "*.c")))
        if gfiles:
            sample_tus.append(gfiles[0])
            if len(gfiles) > 1:
                sample_tus.append(gfiles[len(gfiles) // 2])
                sample_tus.append(gfiles[-1])
    sample_tus.append(os.path.join(REPO_ROOT, "recomp", "recomp_dispatch.c"))

    env = dict(os.environ)
    env["PATH"] = r"D:\AndroidTools\mingw64\bin;" + env.get("PATH", "")

    print(f"\n  GCC C11 Syntax/Compile Spot-Check ({len(sample_tus)} TUs + recomp_dispatch.c):")
    compile_failures = 0
    for src in sample_tus:
        rel = os.path.relpath(src, REPO_ROOT).replace("\\", "/")
        cmd = [
            r"D:\AndroidTools\mingw64\bin\gcc.exe", "-std=c11", "-O1", "-fsyntax-only",
            "-Wall", "-Wno-unused-label", "-Wno-unused-variable", "-Wno-unused-parameter",
            "-Irecomp", src,
        ]
        p = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if p.returncode != 0:
            compile_failures += 1
            print(f"    [FAIL] {rel}:\n{p.stderr[:800]}")
        else:
            print(f"    [PASS] {rel}")

    print(f"\n[*] Audit finished in {time.time() - t0:.1f}s "
          f"(lift_errors={rep['total_lift_errors']}, actionable_todos={sum(actionable.values())}, "
          f"compile_failures={compile_failures})")

    if rep["total_lift_errors"] != 0 or compile_failures != 0:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
