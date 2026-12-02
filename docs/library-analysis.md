# SampleSynth: Synths From Mars library analysis + prior art

_2026-12-02 · Stage 1 (Design) input for /move_

## 1. What is in the library

`D:\0. SAMPLES && BANQUES DE SONS\SAMPLES FROM MARS\SYNTHS FROM MARS`: **17 synths, 607 Ableton presets, ~47 000 WAVs, ~37 GB** at the source format.

| Fact | Finding |
|---|---|
| Audio format | 44.1 kHz / **24-bit**, almost all **mono** (VP330 and some Sid/2600 are stereo) |
| Mapping | Mostly **chromatic**: one sample per semitone, C-1 to C7 (49 to 109 notes per patch) |
| Velocity layers | Rare: 64 of 607 presets have more than 1 layer (usually 3, up to 15 in one VP330 patch). `_0001` / `_0002` suffixes are velocity layers. |
| Round robin | Effectively none (6 presets use the selector) |
| Loops | ~75 % of presets have sustain loops defined in the preset |
| Sample length | Median 2 to 7 s per note, max ~28 s (excluding loop folders) |
| Size per patch (16-bit) | **Median ~30 MB**, a handful at 200 to 240 MB (Sid pads, SH5 Mr. Edgar, 2600 Shimmer Pad) |
| Whole library at 16-bit | **~22 GB** after skipping the 2 "whole library" meta presets |

### Five different file-naming conventions (a trap)

| Synth(s) | Example |
|---|---|
| DX100, Sid, VP330, SK1 | `100_SolidBass_DX100_E6.wav` (MIDI number prefix + note name) |
| OB | `100 Mellow Mallet OB E6_0001.wav` (spaces, velocity suffix) |
| Mini | `Mini_EasyWave_A#-1.wav` (note name only) |
| Micro | `SFM-MicroMoog2-12.wav` (MIDI number only) |
| 101, 2600, Soviet | an extra folder level per patch, sometimes with the synth model in the name (`Ataka Bass - FORMANTA POLIVOKS`) |

Parsing filenames on the Move would be fragile. **We don't have to.**

### Every synth ships its own zone map

Each synth ships the same patches in 3 to 5 formats: **Ableton `.adg` (all 17)**, Kontakt, Logic EXS, sometimes Reason NN-XT and SFZ (OB, Soviet only). The `.adg` files are gzipped XML and all 607 are a **single plain Sampler** (no racks, no layering). Each zone gives:

- key range, velocity range, **root key**, detune, volume, pan
- sample start/end, **sustain loop** start/end/mode, release-loop mode
- the patch's own amp envelope (ADSR) and filter settings, so every patch can open with the sound designer's settings

So the logic is: **parse the `.adg` on the desktop once, and ship a clean, normalized library to the Move.** Filename parsing is only a fallback: SH5 (654 zones) and Voyetra (254 zones) reference WAV names that don't match on disk exactly, so the importer needs a fuzzy match by note.

## 2. Has this been done in Schwung?

| Module | What it does | What's missing for this goal |
|---|---|---|
| **Multisampler** (`charlesvestal/schwung-sfz`, v0.6.7) | Full SFZ v2 + DecentSampler player (xsynth fork, Rust, LGPL-3.0), disk streaming for multi-GB libraries. `instruments/<Library>/*.sfz`, jog browses presets, Shift+L/R jumps library. Knobs: Octave, Gain, Voices, and macros 3 to 8 from the library. | No ADSR/filter performance page (the sound is whatever the SFZ says), no arpeggiator, no favourites. It does not read `.adg`, and only 2 of the 17 SFM synths ship SFZ. |
| **MrSample** (`charlesvestal/schwung-mrsample`) | **One** WAV played chromatically, AHDSR, LP/BP/HP SVF, filter LFO, loop + crossfade | Single sample only. No multisample zones, no library browsing. |
| **Mello** (your `mello-move`) | In-house WAV sampler: folder = bank, filename = pitch, 2 banks layered, **async bank loader** (worker thread + trylock swap), 16-bit PCM loader, Mellotron FX | Mellotron-specific. But its `wav_bank.c` and async loader are the right base to reuse. |
| superarp (midi_fx), tinyk (built-in arp), minijv (rompler) | References for the arp and the ROM-style browsing | n/a |

**Verdict: not done before.** The closest is Multisampler, which is a generic SFZ engine. SampleSynth's niche is a dedicated **synth → patch browser** for curated multisample synth libraries, with a fixed simple synth voice, an arp and favourites. Building it on Mello's in-house loader (MIT, plain C) keeps it small. No Rust/xsynth, no LGPL.

Bonus: if the importer also writes a small `.sfz` next to each patch, the same library loads in Multisampler too.

## 3. Proposed architecture

### 3.1 Desktop importer, `tools/sfm_import.py` (runs once per library)

```
For each synth folder:
  for each .adg preset:
    parse zones (key/vel range, root, loop, volume) + patch ADSR/filter defaults
    resolve each WAV (exact name, then fuzzy by MIDI note / note name)
    convert 24-bit to 16-bit, keep mono as mono, trim trailing silence
    optional thinning (keep every Nth semitone, at most 2 velocity layers)
    write   <Synth>/<Patch>/patch.sfz  +  <Synth>/<Patch>/<root>_<vel>.wav
  skip: whole-library meta presets, loop/drum/one-hit presets (fewer than 12 zones), or file them under "One Shots"
write library/index.json  (synth list, patch list, category, MB, zone count)
```

Not limited to SFM: any library with Ableton Sampler `.adg` presets (or SFZ) goes through the same importer.

### 3.2 Layout on the Move

```
/data/UserData/schwung/samplesynth/
  index.json                 ← built by the importer; the plugin never scans 40 000 files
  favourites.json
  library/
    OB/
      Keys - Mellow Mallet/
        patch.sfz            ← tiny SFZ subset (also loads in Multisampler)
        024_1.wav 024_2.wav 025_1.wav …
    DX100/ …
    SID/ …
```

Two browse levels: **Synth → Patch**. The category (Bass / Keys / Leads / Pads / FX) is kept as a prefix so patches group naturally.

### 3.3 Fast switching between songs

- **Synth switch = instant**: it only reads `index.json`, already in memory.
- **Patch load**: a worker thread reads ~30 MB (median) of 16-bit PCM into RAM and the audio thread swaps it in without blocking (Mello's pattern). Expect well under a second for most patches; the 200 MB patches will take a few seconds.
- **Per-set memory**: `get_param("state")` saves `synth/patch` plus all knob values, so opening a Move Set brings back the right synth automatically. That covers "a different synth per song" with no browsing at all.
- **Warm cache**: keep recently used patches and favourites resident in RAM (Move has 4 GB). Example: a 512 MB LRU makes jumping between favourites instant.

### 3.4 Pages (first sketch, superseded by [design-spec.md](../design-spec.md) §5: Drive dropped, Sound = A D S R Mode Cutoff Reso Volume)

| Page | Knobs (8) | Menu-only |
|---|---|---|
| **Patch** (root) | Synth, Patch, Fav slot, Add Fav, Octave, Volume, Cutoff, Release | patch info (zones, MB) |
| **Sound** | Attack, Decay, Sustain, Release, Cutoff, Resonance, Drive, Volume | **Filter Mode** (LP6/12/24, Ladder, HP12/24, BP, Notch, Peak, Comb+/−, Formant…) |
| **Arp** | On/Latch, Mode, Rate, Octaves, Gate, Swing, Ratchet, Mutate | Pattern/rhythm, Sync |
| **Settings** | MIDI channel, Voices, Glide, Bend range, Vel→Amp, Vel→Cutoff… | Favourites list (reorder / remove), Load ADG defaults on/off |

The brief lists 9 controls for the first page on 8 knobs, so **Filter Mode becomes a menu (jog) item**. The browser also needs a home, which is why a **Patch** page sits at root, ahead of Sound / Arp / Settings.

## 4. Decisions needed before the design spec

1. **Storage tier on the Move**: Full (~22 GB, every semitone, all layers) or Lite (~7 to 8 GB, every 3rd semitone, at most 2 layers, pitch-shifted ±1 semitone). Recommendation: the importer supports both, and you pick per synth.
2. **Patch defaults**: load each patch with its `.adg` ADSR/filter (designer's sound), or always neutral (filter open, organ envelope)? Recommendation: `.adg` defaults, with a Settings toggle.
3. **Engine**: in-house C sampler based on Mello's loader (recommended), or emit SFZ and depend on Multisampler (no Sound/Arp pages possible).

Move storage could not be checked: `move.local` did not resolve (device offline). Run `df -h /data` on the Move to confirm room for the Full tier.
