#!/usr/bin/env python3
"""
SampleSynth library importer (Filliformes, MIT).

Converts multisample synth libraries that ship Ableton Simpler/Sampler presets
(.adg, e.g. Samples From Mars) into the SampleSynth library layout:

    <out>/index.json
    <out>/library/<Synth>/<Category> - <Patch>/patch.sfz
                                              /patch.json
                                              /NNN_V.wav   (16-bit, root note NNN, velocity layer V)

The zone map (key/velocity ranges, root keys, tuning, gain, pan, sample start/end,
sustain loops) is read from each .adg, so the WAV file names never have to be parsed.

Usage:
    python tools/sfm_import.py --src "D:/.../SYNTHS FROM MARS" --out D:/samplesynth-out
    python tools/sfm_import.py --src ... --out ... --dry-run          # sizes per tier, writes nothing
    python tools/sfm_import.py --src ... --out ... --synth OB --synth DX100
    python tools/sfm_import.py --out D:/samplesynth-out --reindex     # rebuild index.json only

Per-synth short name and tier (full | lite) come from tools/import.json (or --config).
Requires numpy.
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import gzip
import json
import math
import os
import re
import struct
import sys
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field, asdict

import numpy as np

IMPORTER_VERSION = 4
MIN_ZONES = 12          # fewer = loops / one-shots / kits, not a playable keyboard patch
MAX_ZONES = 2000        # sanity cap (SH5 "Mr. Edgar" is a real 568-zone, 8-layer patch; meta presets are multi-Simpler racks and skipped earlier)
SILENCE_DB = -72.0      # trailing-silence threshold for un-looped samples
TAIL_FADE_S = 0.020     # fade applied where a sample is cut
LITE_KEY_STEP = 3       # Lite tier keeps every Nth sampled root note
LITE_MAX_LAYERS = 2     # Lite tier keeps the softest and the loudest velocity layer
TARGET_RMS_DB = -18.0   # level-match reference stored in the index (DSP applies the trim)

SKIP_DIRS = {"__MACOSX"}
SAFE_CHARS = re.compile(r"[^A-Za-z0-9 _.,'()&+#!-]")


# ── Data ────────────────────────────────────────────────────────────────────


@dataclass
class Zone:
    file: str                 # resolved absolute source path
    lokey: int
    hikey: int
    lovel: int
    hivel: int
    root: int
    tune: float               # cents
    gain: float               # linear
    pan: float                # -1..1
    start: int
    end: int                  # exclusive
    loop_mode: int            # 0 none, 1 forward, 2 ping-pong (Ableton SustainLoop mode)
    loop_start: int
    loop_end: int             # exclusive
    loop_xfade: int           # samples
    release_mode: int         # Ableton ReleaseLoop mode (3 = play to the end after note-off)


@dataclass
class Preset:
    adg: str
    synth_src: str            # source synth folder name
    name: str
    category: str
    zones: list = field(default_factory=list)
    attack_ms: float = 0.1
    decay_ms: float = 600.0
    sustain: float = 1.0
    release_ms: float = 50.0
    voices: int = 0
    vel_amp: float = 0.35
    bend: int = 2
    glide_ms: float = 0.0
    skip: str = ""            # reason, when the preset is not imported


# ── Small helpers ───────────────────────────────────────────────────────────


def safe_name(s: str) -> str:
    s = SAFE_CHARS.sub("_", s).strip(" ._")
    return re.sub(r"\s+", " ", s) or "Untitled"


def walk_files(root: str):
    for dp, dn, fn in os.walk(root):
        dn[:] = [d for d in dn if d not in SKIP_DIRS]
        for f in fn:
            if f.startswith("._"):        # macOS AppleDouble junk
                continue
            yield dp, f


def manual(e, path, default=None):
    x = e.find(path)
    if x is None:
        return default
    m = x.find("Manual")
    return (m if m is not None else x).get("Value", default)


def fnum(v, default=0.0):
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def ival(e, path, default=0):
    x = e.find(path)
    return int(fnum(x.get("Value"), default)) if x is not None else default


# ── .adg parsing ────────────────────────────────────────────────────────────


def clean_preset_name(stem: str, synth_src: str) -> str:
    # "Mellow Mallet - OB From Mars" -> "Mellow Mallet"
    s = re.sub(r"\s*-\s*[^-]*from mars\s*$", "", stem, flags=re.I)
    return s.strip() or stem


def category_for(adg_path: str) -> str:
    parent = os.path.basename(os.path.dirname(adg_path))
    if re.search(r"from mars|presets|ableton", parent, re.I):
        return ""
    return re.sub(r"^\d+\.\s*", "", parent).strip()


def resolve(name: str, rel_dirs: list, wav_index: dict) -> str | None:
    cands = wav_index.get(name.lower())
    if not cands:
        return None
    if len(cands) == 1:
        return cands[0]
    # Several files share the name (SH5): prefer the one whose folders match the
    # tail of the preset's relative path.
    want = [d.lower() for d in rel_dirs if d]

    def score(path):
        parts = [p.lower() for p in os.path.normpath(path).split(os.sep)[:-1]]
        n = 0
        while n < len(want) and n < len(parts) and parts[-1 - n] == want[-1 - n]:
            n += 1
        return n

    return max(cands, key=score)


def parse_adg(adg: str, synth_src: str, wav_index: dict) -> Preset:
    stem = os.path.splitext(os.path.basename(adg))[0]
    p = Preset(adg=adg, synth_src=synth_src, name=clean_preset_name(stem, synth_src),
               category=category_for(adg))
    try:
        root = ET.fromstring(gzip.open(adg).read())
    except Exception as e:  # noqa: BLE001
        p.skip = f"unreadable ({e.__class__.__name__})"
        return p

    devs = root.findall(".//OriginalSimpler") + root.findall(".//MultiSampler")
    if len(devs) != 1:
        p.skip = f"{len(devs)} sampler devices (kit / layered rack)"
        return p
    d = devs[0]

    env = "VolumeAndPan/Envelope/"
    p.attack_ms = fnum(manual(d, env + "AttackTime"), 0.1)
    p.decay_ms = fnum(manual(d, env + "DecayTime"), 600)
    p.sustain = fnum(manual(d, env + "SustainLevel"), 1.0)
    p.release_ms = fnum(manual(d, env + "ReleaseTime"), 50)
    p.vel_amp = fnum(manual(d, "VolumeAndPan/VolumeVelScale"), 0.35)
    p.voices = int(fnum(manual(d, "Globals/NumVoices"), 0))
    p.bend = int(fnum(manual(d, "Globals/PitchBendRange"), 2))
    if manual(d, "Globals/PortamentoMode", "0") != "0":
        p.glide_ms = fnum(manual(d, "Globals/PortamentoTime"), 0)

    missing = 0
    for part in d.iter("MultiSamplePart"):
        if part.find("IsActive") is not None and part.find("IsActive").get("Value") == "false":
            continue
        fname = part.find("SampleRef/FileRef/Name")
        if fname is None:
            continue
        rel = [e.get("Dir") for e in part.findall("SampleRef/FileRef/RelativePath/RelativePathElement")]
        path = resolve(fname.get("Value"), rel, wav_index)
        if not path:
            missing += 1
            continue
        sl, rl = part.find("SustainLoop"), part.find("ReleaseLoop")
        p.zones.append(Zone(
            file=path,
            lokey=ival(part, "KeyRange/Min"), hikey=ival(part, "KeyRange/Max", 127),
            lovel=max(1, ival(part, "VelocityRange/Min", 1)), hivel=ival(part, "VelocityRange/Max", 127),
            root=ival(part, "RootKey", 60),
            tune=fnum(part.find("Detune").get("Value")) if part.find("Detune") is not None else 0.0,
            gain=fnum(part.find("Volume").get("Value"), 1.0) if part.find("Volume") is not None else 1.0,
            pan=fnum(part.find("Panorama").get("Value")) if part.find("Panorama") is not None else 0.0,
            start=ival(part, "SampleStart"), end=ival(part, "SampleEnd"),
            loop_mode=ival(sl, "Mode") if sl is not None else 0,
            loop_start=ival(sl, "Start") if sl is not None else 0,
            loop_end=ival(sl, "End") if sl is not None else 0,
            loop_xfade=ival(sl, "Crossfade") if sl is not None else 0,
            release_mode=ival(rl, "Mode") if rl is not None else 0,
        ))

    if missing:
        p.skip = f"{missing} sample(s) not found"
    elif len(p.zones) < MIN_ZONES:
        p.skip = f"only {len(p.zones)} zones (one-shot / loop preset)"
    elif len(p.zones) > MAX_ZONES:
        p.skip = f"{len(p.zones)} zones (over the sanity cap)"
    return p


# ── Lite tier ───────────────────────────────────────────────────────────────


def fill_gaps(zones: list) -> list:
    """Make every velocity layer cover the patch's whole key span, with no holes.
    Some source presets leave a key unmapped in one layer (DX100 Pristine Celeste:
    key 12 only exists in the loud layer); a pad hit there would be silent."""
    if not zones:
        return zones
    lo_all, hi_all = min(z.lokey for z in zones), max(z.hikey for z in zones)
    for lay in {(z.lovel, z.hivel) for z in zones}:
        lz = sorted((z for z in zones if (z.lovel, z.hivel) == lay), key=lambda z: (z.lokey, z.hikey))
        lz[0].lokey = min(lz[0].lokey, lo_all)
        lz[-1].hikey = max(lz[-1].hikey, hi_all)
        for a, b in zip(lz, lz[1:]):
            if b.lokey > a.hikey + 1:            # hole between a and b: split it
                mid = (a.hikey + b.lokey) // 2
                a.hikey, b.lokey = mid, mid + 1
    return zones


def thin_zones(zones: list) -> list:
    """Keep every LITE_KEY_STEP-th root and at most LITE_MAX_LAYERS velocity layers,
    then stretch the kept zones so the keyboard and velocity range stay covered."""
    layers = sorted({(z.lovel, z.hivel) for z in zones})
    if len(layers) > LITE_MAX_LAYERS:
        keep = [layers[0], layers[-1]]
        zones = [z for z in zones if (z.lovel, z.hivel) in keep]
        for z in zones:
            if (z.lovel, z.hivel) == keep[0]:
                z.hivel = keep[1][0] - 1
        layers = sorted({(z.lovel, z.hivel) for z in zones})
    out = []
    for lay in layers:
        lz = sorted((z for z in zones if (z.lovel, z.hivel) == lay), key=lambda z: z.root)
        if len(lz) < 6:
            out += lz
            continue
        lo_all, hi_all = min(z.lokey for z in lz), max(z.hikey for z in lz)
        kept = lz[::LITE_KEY_STEP]
        if kept[-1] is not lz[-1] and lz[-1].root - kept[-1].root > LITE_KEY_STEP // 2:
            kept.append(lz[-1])
        for i, z in enumerate(kept):
            z.lokey = lo_all if i == 0 else (kept[i - 1].root + z.root) // 2 + 1
            z.hikey = hi_all if i == len(kept) - 1 else (z.root + kept[i + 1].root) // 2
        out += kept
    return out


# ── WAV I/O ─────────────────────────────────────────────────────────────────


def read_wav(path: str):
    """Return (float32 array [frames, channels], sample_rate). PCM 8/16/24/32 and float."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("not a RIFF/WAVE file")
    pos, fmt, raw = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            tag, ch, sr, _, _, bits = struct.unpack("<HHIIHH", body[:16])
            if tag == 0xFFFE and len(body) >= 26:
                tag = struct.unpack("<H", body[24:26])[0]
            fmt = (tag, ch, sr, bits)
        elif cid == b"data":
            raw = body
        pos += 8 + size + (size & 1)
    if not fmt or raw is None:
        raise ValueError("missing fmt or data chunk")
    tag, ch, sr, bits = fmt
    bps = bits // 8
    n = len(raw) // (bps * ch)
    raw = raw[: n * bps * ch]
    if tag == 3 and bits == 32:
        x = np.frombuffer(raw, "<f4").astype(np.float32)
    elif tag == 3 and bits == 64:
        x = np.frombuffer(raw, "<f8").astype(np.float32)
    elif bits == 16:
        x = np.frombuffer(raw, "<i2").astype(np.float32) / 32768.0
    elif bits == 24:
        b = np.frombuffer(raw, np.uint8).reshape(-1, 3).astype(np.int32)
        v = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)
        v = np.where(v & 0x800000, v - 0x1000000, v)
        x = v.astype(np.float32) / 8388608.0
    elif bits == 32:
        x = np.frombuffer(raw, "<i4").astype(np.float32) / 2147483648.0
    elif bits == 8:
        x = (np.frombuffer(raw, np.uint8).astype(np.float32) - 128.0) / 128.0
    else:
        raise ValueError(f"unsupported WAV format tag={tag} bits={bits}")
    return x.reshape(-1, ch), sr


def write_wav16(path: str, x: np.ndarray, sr: int, seed: int):
    """TPDF-dithered 16-bit PCM."""
    rng = np.random.default_rng(seed)
    dither = (rng.random(x.shape, dtype=np.float32) - rng.random(x.shape, dtype=np.float32))
    y = np.clip(np.round(x * 32767.0 + dither), -32768, 32767).astype("<i2")
    ch = x.shape[1]
    data = y.tobytes()
    hdr = b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE"
    hdr += b"fmt " + struct.pack("<IHHIIHH", 16, 1, ch, sr, sr * ch * 2, ch * 2, 16)
    hdr += b"data" + struct.pack("<I", len(data))
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(hdr)
        f.write(data)
    os.replace(tmp, path)


def trailing_cut(x: np.ndarray, sr: int, floor_idx: int) -> int:
    """Index just after the last block above SILENCE_DB (never before floor_idx)."""
    thr = 10 ** (SILENCE_DB / 20)
    blk = 256
    mag = np.abs(x).max(axis=1)
    n = len(mag)
    nb = n // blk
    if nb == 0:
        return n
    peaks = mag[: nb * blk].reshape(nb, blk).max(axis=1)
    loud = np.nonzero(peaks > thr)[0]
    last = (loud[-1] + 1) * blk if len(loud) else 0
    last = min(n, last + int(TAIL_FADE_S * sr))
    return max(last, min(n, floor_idx))


def fade_out(x: np.ndarray, sr: int):
    n = min(len(x), int(TAIL_FADE_S * sr))
    if n > 1:
        x[-n:] *= np.linspace(1.0, 0.0, n, dtype=np.float32)[:, None]


# ── Patch conversion (runs in worker processes) ─────────────────────────────


def convert_preset(p: Preset, out_dir: str, tier: str) -> dict:
    zones = fill_gaps(thin_zones(list(p.zones)) if tier == "lite" else list(p.zones))
    os.makedirs(out_dir, exist_ok=True)

    # Velocity layer index per zone, numbered by velocity order.
    layers = sorted({(z.lovel, z.hivel) for z in zones})
    layer_no = {lay: i + 1 for i, lay in enumerate(layers)}

    regions, written, used = [], {}, set()
    total_bytes, total_frames, rms_acc, rms_n, sr_out = 0, 0, 0.0, 0, 44100
    peak = 0.0
    for zi, z in enumerate(zones):
        key = (z.file, z.start, z.end, z.loop_mode, z.loop_start, z.loop_end, z.release_mode)
        if key in written:
            fname, ls, le, frames, sr = written[key]
        else:
            x, sr = read_wav(z.file)
            sr_out = sr
            s0 = max(0, min(z.start, len(x)))
            s1 = len(x) if z.end <= s0 else min(z.end, len(x))
            x = x[s0:s1].copy()
            # Ableton's SustainLoop End is INCLUSIVE (measured on 2 719 OB loops: the
            # seam is smoothest when the sample at End is played before jumping back).
            # le is kept exclusive here: one past the last looped sample.
            ls, le = z.loop_start - s0, z.loop_end - s0 + 1
            looped = z.loop_mode != 0 and 0 <= ls < le <= len(x) and le - ls >= 64
            if looped and z.release_mode != 3:
                x = x[:le]                      # nothing after the loop is ever heard
            else:
                cut = trailing_cut(x, sr, le if looped else 0)
                if cut < len(x):
                    x = x[:cut]
                    fade_out(x, sr)
            if not looped:
                ls = le = -1
            base = f"{z.root:03d}_{layer_no[(z.lovel, z.hivel)]}"
            fname, k = base + ".wav", 0
            while fname in used:
                k += 1
                fname = f"{base}{chr(96 + k)}.wav"
            used.add(fname)
            write_wav16(os.path.join(out_dir, fname), x, sr, seed=zi)
            frames = len(x)
            written[key] = (fname, ls, le, frames, sr)
            if len(x):
                peak = max(peak, float(np.abs(x).max()) * z.gain)
            total_bytes += frames * x.shape[1] * 2 + 44
            total_frames += frames
            if 48 <= z.root <= 72 and (z.lovel, z.hivel) == layers[-1]:
                seg = x[: min(len(x), sr)]
                if len(seg):
                    rms_acc += float(np.mean(seg.astype(np.float64) ** 2)) * (z.gain ** 2)
                    rms_n += 1

        r = (f"<region> sample={fname} lokey={z.lokey} hikey={z.hikey} "
             f"lovel={z.lovel} hivel={z.hivel} pitch_keycenter={z.root}")
        if abs(z.tune) > 0.01:
            r += f" tune={z.tune:.0f}"
        if abs(z.gain - 1.0) > 1e-4:
            r += f" volume={20 * math.log10(max(z.gain, 1e-6)):.2f}"
        if abs(z.pan) > 1e-4:
            r += f" pan={z.pan * 100:.1f}"
        if ls >= 0:
            mode = "loop_sustain" if z.release_mode == 3 else "loop_continuous"
            r += f" loop_mode={mode} loop_start={ls} loop_end={le - 1}"
            if z.loop_xfade > 0:
                r += f" loop_crossfade={z.loop_xfade / sr:.4f}"
        else:
            r += " loop_mode=no_loop"
        regions.append(r)

    rms_db = 10 * math.log10(rms_acc / rms_n) if rms_n and rms_acc > 0 else None
    peak_db = 20 * math.log10(peak) if peak > 0 else -96.0
    gain_db = 0.0
    if rms_db is not None:
        # Level-match towards TARGET_RMS_DB, but never push the loudest sample past -1 dBFS.
        gain_db = max(-12.0, min(12.0, TARGET_RMS_DB - rms_db, -1.0 - peak_db))
    mono = p.voices == 1
    sfz = [
        f"// SampleSynth patch: {p.name} ({p.synth_src})",
        f"// source: {os.path.basename(p.adg)} · tier: {tier} · importer v{IMPORTER_VERSION}",
        "<control>",
        "default_path=./",
        "<global>",
        f"ampeg_attack={p.attack_ms / 1000:.4f} ampeg_decay={p.decay_ms / 1000:.4f} "
        f"ampeg_sustain={p.sustain * 100:.1f} ampeg_release={p.release_ms / 1000:.4f}",
        f"amp_veltrack={p.vel_amp * 100:.1f} bend_up={p.bend * 100} bend_down={-p.bend * 100}",
        "<group>",
    ] + regions
    with open(os.path.join(out_dir, "patch.sfz"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(sfz) + "\n")

    meta = {
        "name": p.name, "category": p.category, "source": os.path.basename(p.adg),
        "tier": tier, "importer": IMPORTER_VERSION,
        "zones": len(zones), "layers": len(layers), "files": len(written),
        "frames": total_frames, "bytes": total_bytes, "sample_rate": sr_out,
        "rms_db": round(rms_db, 2) if rms_db is not None else None,
        "peak_db": round(peak_db, 2), "gain_db": round(gain_db, 2),
        "voices": p.voices, "mono": mono, "glide_ms": p.glide_ms,
    }
    with open(os.path.join(out_dir, "patch.json"), "w", encoding="utf-8", newline="\n") as f:
        json.dump(meta, f, indent=1, ensure_ascii=False)
    return meta


def parse_worker(args):
    return parse_adg(*args)


def estimate_worker(p):
    if p.skip:
        return 0, 0
    return estimate_bytes(p, "full"), estimate_bytes(p, "lite")


def worker(args):
    p, out_dir, tier = args
    t = time.time()
    try:
        meta = convert_preset(p, out_dir, tier)
        return (p, out_dir, meta, None, time.time() - t)
    except Exception as e:  # noqa: BLE001
        return (p, out_dir, None, f"{e.__class__.__name__}: {e}", time.time() - t)


# ── Library scan / index ────────────────────────────────────────────────────


def default_short_name(folder: str) -> str:
    s = re.sub(r"[_ ]?from[_ ]mars$", "", folder, flags=re.I).replace("_", " ").strip()
    return s.upper() if len(s) <= 4 else s.title()


def scan_synth(src_root: str, folder: str):
    sp = os.path.join(src_root, folder)
    wav_index, adgs = {}, []
    for dp, f in walk_files(sp):
        fl = f.lower()
        if fl.endswith(".wav"):
            wav_index.setdefault(fl, []).append(os.path.join(dp, f))
        elif fl.endswith(".adg"):
            adgs.append(os.path.join(dp, f))
    return wav_index, sorted(adgs)


def estimate_bytes(p: Preset, tier: str) -> int:
    zones = thin_zones([Zone(**asdict(z)) for z in p.zones]) if tier == "lite" else p.zones
    seen, total = set(), 0
    for z in zones:
        if z.file in seen:
            continue
        seen.add(z.file)
        try:
            with open(z.file, "rb") as f:
                head = f.read(4096)
            i = head.find(b"fmt ")
            ch, bits = struct.unpack("<H", head[i + 10:i + 12])[0], struct.unpack("<H", head[i + 22:i + 24])[0]
            data_bytes = os.path.getsize(z.file) - 44
            frames = data_bytes // max(1, ch * bits // 8)
            if z.end > z.start:
                frames = min(frames, z.end - z.start)
            total += frames * ch * 2
        except OSError:
            pass
    return total


def build_index(out_root: str, config_order: list) -> dict:
    lib = os.path.join(out_root, "library")
    synths = []
    names = sorted(os.listdir(lib)) if os.path.isdir(lib) else []
    order = {n: i for i, n in enumerate(config_order)}
    names.sort(key=lambda n: (order.get(n, 999), n.lower()))
    for sname in names:
        sdir = os.path.join(lib, sname)
        if not os.path.isdir(sdir):
            continue
        patches = []
        for pdir in sorted(os.listdir(sdir), key=str.lower):
            mj = os.path.join(sdir, pdir, "patch.json")
            if not (os.path.isfile(mj) and os.path.isfile(os.path.join(sdir, pdir, "patch.sfz"))):
                continue
            with open(mj, encoding="utf-8") as f:
                m = json.load(f)
            patches.append({
                "dir": pdir, "name": m["name"], "category": m["category"], "zones": m["zones"],
                "layers": m["layers"], "bytes": m["bytes"], "tier": m["tier"],
                "gain_db": m["gain_db"], "mono": m["mono"],
            })
        if patches:
            synths.append({"name": sname, "dir": sname, "patches": patches,
                           "bytes": sum(p["bytes"] for p in patches)})
    index = {"format": "samplesynth-index", "version": 1,
             "generated": time.strftime("%Y-%m-%dT%H:%M:%S"),
             "synths": synths}
    tmp = os.path.join(out_root, "index.json.tmp")
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        json.dump(index, f, indent=1, ensure_ascii=False)
    os.replace(tmp, os.path.join(out_root, "index.json"))
    return index


# ── Main ────────────────────────────────────────────────────────────────────


def gb(b: float) -> str:
    return f"{b / 1e9:.2f} GB" if b >= 1e9 else f"{b / 1e6:.0f} MB"


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="Import Ableton-preset multisample libraries for SampleSynth.")
    ap.add_argument("--src", help="folder that contains one sub-folder per synth")
    ap.add_argument("--out", required=True, help="output folder (index.json + library/)")
    ap.add_argument("--config", default=os.path.join(here, "import.json"))
    ap.add_argument("--synth", action="append", help="only these synths (short name or folder); repeatable")
    ap.add_argument("--tier", choices=["full", "lite"], help="override the tier for every synth")
    ap.add_argument("--dry-run", action="store_true", help="list presets and estimated sizes; write nothing")
    ap.add_argument("--force", action="store_true", help="re-convert patches that already exist")
    ap.add_argument("--reindex", action="store_true", help="only rebuild index.json from the output folder")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    a = ap.parse_args()

    cfg = {}
    if os.path.isfile(a.config):
        with open(a.config, encoding="utf-8") as f:
            cfg = json.load(f).get("synths", {})
    order = [v.get("name", default_short_name(k)) for k, v in cfg.items()]

    if a.reindex:
        idx = build_index(a.out, order)
        print(f"index.json: {len(idx['synths'])} synths, {sum(len(s['patches']) for s in idx['synths'])} patches")
        return
    if not a.src:
        ap.error("--src is required (unless --reindex)")

    folders = sorted(d for d in os.listdir(a.src) if os.path.isdir(os.path.join(a.src, d)) and d not in SKIP_DIRS)
    want = {w.lower() for w in (a.synth or [])}
    jobs, report, est = [], [], {"full": 0, "lite": 0}
    for folder in folders:
        c = cfg.get(folder, {})
        short = c.get("name") or default_short_name(folder)
        if c.get("skip") or (want and short.lower() not in want and folder.lower() not in want):
            continue
        tier = a.tier or c.get("tier", "full")
        wav_index, adgs = scan_synth(a.src, folder)
        with cf.ProcessPoolExecutor(max_workers=a.jobs) as pool:
            presets = list(pool.map(parse_worker, [(x, folder, wav_index) for x in adgs], chunksize=4))
            sizes = list(pool.map(estimate_worker, presets)) if a.dry_run else None
        ok = [p for p in presets if not p.skip]
        sk = [p for p in presets if p.skip]
        for p in sk:
            report.append(f"SKIP  {short:9s} {os.path.basename(p.adg)}: {p.skip}")
        used_dirs = set()
        s_full = s_lite = 0
        if sizes:
            for p, (f_b, l_b) in zip(presets, sizes):
                if not p.skip:
                    s_full += f_b
                    s_lite += l_b
        for p in ok:
            pdir = safe_name(f"{p.category} - {p.name}" if p.category else p.name)
            base, k = pdir, 1
            while pdir.lower() in used_dirs:
                k += 1
                pdir = f"{base} {k}"
            used_dirs.add(pdir.lower())
            out_dir = os.path.join(a.out, "library", safe_name(short), pdir)
            if a.dry_run:
                continue
            if not a.force and os.path.isfile(os.path.join(out_dir, "patch.json")):
                with open(os.path.join(out_dir, "patch.json"), encoding="utf-8") as f:
                    old = json.load(f)
                if old.get("tier") == tier and old.get("importer") == IMPORTER_VERSION:
                    continue
            jobs.append((p, out_dir, tier))
        if a.dry_run:
            est["full"] += s_full
            est["lite"] += s_lite
            print(f"{short:9s} {len(ok):3d} patches ({len(sk):2d} skipped)   full {gb(s_full):>9s}   "
                  f"lite {gb(s_lite):>9s}   tier={tier}")
        else:
            print(f"{short:9s} {len(ok):3d} patches ({len(sk):2d} skipped), tier={tier}")

    if a.dry_run:
        print(f"\nTOTAL     full {gb(est['full'])}   lite {gb(est['lite'])}")
        print("\n".join(report))
        return

    t0, done, fails = time.time(), 0, []
    print(f"\nConverting {len(jobs)} patches with {a.jobs} workers...")
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for p, out_dir, meta, err, dt in ex.map(worker, jobs):
            done += 1
            rel = os.path.relpath(out_dir, os.path.join(a.out, "library"))
            if err:
                fails.append(f"FAIL  {rel}: {err}")
                print(f"[{done}/{len(jobs)}] FAIL {rel}: {err}")
            else:
                print(f"[{done}/{len(jobs)}] {rel}  {meta['zones']} zones  {gb(meta['bytes'])}  {dt:.1f}s")

    idx = build_index(a.out, order)
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, "import-report.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(report + fails) + "\n")
    total = sum(s["bytes"] for s in idx["synths"])
    print(f"\nDone in {time.time() - t0:.0f}s. Library: {len(idx['synths'])} synths, "
          f"{sum(len(s['patches']) for s in idx['synths'])} patches, {gb(total)}. "
          f"{len(report)} presets skipped, {len(fails)} failed (see import-report.txt).")
    if fails:
        sys.exit(1)


if __name__ == "__main__":
    main()
