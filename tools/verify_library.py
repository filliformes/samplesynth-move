#!/usr/bin/env python3
"""Check a SampleSynth library folder (output of sfm_import.py) the way the DSP will read it.

For every patch.sfz: each sample exists and is 16-bit PCM, loop points sit inside the file,
loop seams are smooth, every key between the lowest and highest mapped key is covered for
every velocity, and index.json agrees with the folders. Exit code 1 on any error.

    python tools/verify_library.py <out_dir>
"""
import json, os, re, struct, sys
import numpy as np

def read16(path):
    d = open(path, "rb").read()
    tag, ch, sr, _, _, bits = struct.unpack("<HHIIHH", d[20:36])
    assert d[36:40] == b"data" and tag == 1 and bits == 16, "not plain 16-bit PCM"
    return np.frombuffer(d[44:], "<i2").reshape(-1, ch), sr

def parse_sfz(path):
    regions = []
    for line in open(path, encoding="utf-8"):
        if line.startswith("<region>"):
            regions.append(dict(re.findall(r"(\w+)=(\S+)", line)))
    return regions

def main(out):
    errors, warns, n_patches, n_regions = [], [], 0, 0
    idx = json.load(open(os.path.join(out, "index.json"), encoding="utf-8"))
    for s in idx["synths"]:
        for p in s["patches"]:
            pdir = os.path.join(out, "library", s["dir"], p["dir"])
            tag = f"{s['name']}/{p['dir']}"
            if not os.path.isfile(os.path.join(pdir, "patch.sfz")):
                errors.append(f"{tag}: missing patch.sfz"); continue
            regs = parse_sfz(os.path.join(pdir, "patch.sfz"))
            n_patches += 1; n_regions += len(regs)
            if len(regs) != p["zones"]:
                errors.append(f"{tag}: index says {p['zones']} zones, sfz has {len(regs)}")
            cache = {}
            for r in regs:
                f = r["sample"]
                if f not in cache:
                    try: cache[f] = read16(os.path.join(pdir, f))
                    except Exception as e: errors.append(f"{tag}/{f}: {e}"); cache[f] = None
                if cache[f] is None: continue
                x, sr = cache[f]
                if r["loop_mode"] != "no_loop":
                    ls, le = int(r["loop_start"]), int(r["loop_end"])
                    if not (0 <= ls < le < len(x)):
                        errors.append(f"{tag}/{f}: loop {ls}-{le} outside {len(x)} frames")
                    else:
                        # Seam = playing x[le] then x[ls]. Compare that step with the
                        # waveform's own typical step size around the loop end.
                        xi = x.astype(np.int32)
                        seam = np.abs(xi[ls] - xi[le]).max()
                        a = max(1, le - 64)
                        typical = np.abs(np.diff(xi[a:le + 1], axis=0)).max() if le > a else 1
                        if seam > 3 * max(typical, 200) and "loop_crossfade" not in r:
                            warns.append(f"{tag}/{f}: loop seam step {seam} vs typical {typical}")
            # key x velocity coverage
            lo = min(int(r["lokey"]) for r in regs); hi = max(int(r["hikey"]) for r in regs)
            for k in range(lo, hi + 1):
                for v in (1, 32, 64, 100, 127):
                    if not any(int(r["lokey"]) <= k <= int(r["hikey"]) and int(r["lovel"]) <= v <= int(r["hivel"]) for r in regs):
                        errors.append(f"{tag}: no zone for key {k} vel {v}"); break
    print(f"{n_patches} patches, {n_regions} regions checked: {len(errors)} errors, {len(warns)} warnings")
    for e in errors[:40]: print("ERROR", e)
    for w in warns[:20]: print("WARN ", w)
    return 1 if errors else 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
