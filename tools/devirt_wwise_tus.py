#!/usr/bin/env python3
"""
tools/devirt_wwise_tus.py — Direct-call devirtualizer for hot Wwise lifted TUs.

Replaces constant lifted calls `dispatch(c, 0xXXXXXXXXu);` and
`dispatch_jmp(c, 0xXXXXXXXXu);` with direct C calls `L_XXXXXXXX(c);` inside
specified lifted TUs whenever `0xXXXXXXXX` is in the active lifted table
(recomp/recomp_dispatch.c). Leaves all indirect/vtable calls, HLE sentinels,
and pruned editor VAs untouched. Idempotent via BEGIN/END DEVIRT_DECLS markers.
"""

import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

WWISE_TUS = (
    [f"recomp/exe/recomp_exe_{i:04d}.c" for i in range(148, 174)]
    + [
        "recomp/exe/recomp_exe_unpruned_0012.c",
        "recomp/exe/recomp_exe_split_0000.c",
    ]
)

CALL_RE = re.compile(r"\bdispatch(?:_jmp)?\(c,\s*0x([0-9A-Fa-f]{8})u\);")
DECL_BLOCK_RE = re.compile(
    r"/\* BEGIN DEVIRT_DECLS \*/.*?/\* END DEVIRT_DECLS \*/\n?", re.S
)
DIRECT_CALL_RE = re.compile(r"\bL_([0-9A-Fa-f]{8})\(c\);")


def load_lifted_set():
    disp_path = os.path.join(REPO_ROOT, "recomp", "recomp_dispatch.c")
    txt = open(disp_path, "r", encoding="utf-8").read()
    return {int(m, 16) for m in re.findall(r"\{ 0x([0-9A-Fa-f]{8})u, L_", txt)}


def process_tu(rel_path, lifted_set):
    full_path = os.path.join(REPO_ROOT, rel_path)
    txt = open(full_path, "r", encoding="utf-8").read()

    # Strip any prior decl block for idempotency
    txt_clean = DECL_BLOCK_RE.sub("", txt)

    replaced = 0

    def repl(m):
        nonlocal replaced
        va = int(m.group(1), 16)
        if va in lifted_set:
            replaced += 1
            return f"L_{va:08X}(c);"
        return m.group(0)

    new_body = CALL_RE.sub(repl, txt_clean)

    # Collect all direct L_XXXXXXXX(c); targets present in this TU
    targets = sorted({int(m, 16) for m in DIRECT_CALL_RE.findall(new_body)})
    if targets:
        decl_lines = ["/* BEGIN DEVIRT_DECLS */"]
        for va in targets:
            decl_lines.append(f"void L_{va:08X}(CPU *c);")
        decl_lines.append("/* END DEVIRT_DECLS */\n")
        decl_block = "\n".join(decl_lines)
        inc_marker = '#include "../cpu32.h"\n'
        idx = new_body.find(inc_marker)
        if idx == -1:
            raise RuntimeError(f"Missing {inc_marker.strip()} in {rel_path}")
        insert_pos = idx + len(inc_marker)
        new_txt = new_body[:insert_pos] + decl_block + new_body[insert_pos:]
    else:
        new_txt = new_body

    changed = new_txt != txt
    if changed:
        with open(full_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(new_txt)
    return replaced, len(targets), changed


def main():
    lifted = load_lifted_set()
    print(f"[devirt] Loaded {len(lifted):,} active lifted VAs")
    total_replaced = 0
    total_direct_targets = 0
    files_changed = 0
    for rel in WWISE_TUS:
        rep, ntgt, chg = process_tu(rel, lifted)
        total_replaced += rep
        total_direct_targets += ntgt
        if chg:
            files_changed += 1
    print(
        f"[devirt] Processed {len(WWISE_TUS)} Wwise TUs: "
        f"converted {total_replaced:,} direct dispatch() calls "
        f"(total unique decls={total_direct_targets:,}, modified={files_changed} files)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
