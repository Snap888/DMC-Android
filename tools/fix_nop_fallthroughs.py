"""
tools/fix_nop_fallthroughs.py
Fixes mid-function fall-through dispatches in recomp/*/*.c that landed on
MSVC loop-alignment NOP/padding bytes (0x90 / multi-byte NOP / 0xCC) directly
preceding the next lifted function start.
"""
import bisect
import glob
import json
import os
import re
import pefile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FN_RE = re.compile(r"^void L_([0-9A-Fa-f]{8})\(CPU \*c\)$", re.M)
FT_RE = re.compile(
    r"(/\* extent ends mid-function: fall through \*/\s*dispatch\(c, 0x)([0-9A-Fa-f]{8})(u\);)",
    re.M,
)

def main():
    meta = json.load(open(os.path.join(ROOT, "recomp", "modules_meta.json")))
    mods = []
    for m in meta["modules"]:
        pe = pefile.PE(os.path.join(ROOT, m["analysis_path"]), fast_load=True)
        mods.append((
            int(m["code_start"], 16),
            int(m["code_end"], 16),
            int(m["load_base"], 16),
            pe.get_memory_mapped_image(),
        ))
        pe.close()

    def get_bytes(va, end_va):
        for c0, c1, base, img in mods:
            if c0 <= va < c1 and end_va <= c1:
                return img[va - base : end_va - base]
        return None

    tu_files = sorted(glob.glob(os.path.join(ROOT, "recomp", "*", "*.c")))
    all_fns = []
    for p in tu_files:
        txt = open(p, encoding="utf-8").read()
        all_fns.extend(int(h, 16) for h in FN_RE.findall(txt))
    all_fns = sorted(set(all_fns))
    all_set = set(all_fns)

    fixed_total = 0
    touched_files = 0
    for p in tu_files:
        txt = open(p, encoding="utf-8").read()
        if "extent ends mid-function: fall through" not in txt:
            continue
        file_fixes = 0

        def repl(m):
            nonlocal file_fixes
            va = int(m.group(2), 16)
            if va in all_set:
                return m.group(0)
            idx = bisect.bisect_right(all_fns, va)
            if idx >= len(all_fns):
                return m.group(0)
            nxt = all_fns[idx]
            gap = nxt - va
            if 0 < gap <= 32:
                bs = get_bytes(va, nxt)
                if bs is not None and all(b in (0x90, 0xCC) for b in bs):
                    file_fixes += 1
                    return f"{m.group(1)}{nxt:08X}{m.group(3)}"
            return m.group(0)

        new_txt = FT_RE.sub(repl, txt)
        if file_fixes > 0:
            with open(p, "w", encoding="utf-8", newline="\n") as f:
                f.write(new_txt)
            fixed_total += file_fixes
            touched_files += 1

    print(f"Fixed {fixed_total} NOP-padding mid-function fall-throughs across {touched_files} TUs!")

if __name__ == "__main__":
    main()
