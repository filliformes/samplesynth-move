---
id: samplesynth
name: SampleSynth
component_type: sound_generator
api_version: 2
repo: filliformes/samplesynth-move
author: Filliformes
license: MIT
status: design (Stage 1)
date: 2026-12-02
---

# SampleSynth: design spec

**One line:** a simplex multisample synth for Move. Pick a synth, pick a patch, play it through an ADSR, a multimode filter and a creative arpeggiator. Built for big curated multisample libraries (Samples From Mars first), loaded from one folder.

Background, library facts and prior art: [docs/library-analysis.md](docs/library-analysis.md).

## 1. Decisions taken (2026-12-02)

| # | Decision | Choice |
|---|---|---|
| D1 | Storage tier | **Per synth**: the importer writes Full or Lite for each synth |
| D2 | Patch defaults | **Preset's own settings** (from the `.adg`): vel→amp and bend range on every live patch change, the envelope while Envelope = Patch. The Neutral toggle was dropped (2026-12-03): on Samples From Mars it made no audible difference. |
| D3 | Pages | Revised 2026-12-03 for simplicity: **Patch (root) + Sound + Arp + Play + Settings**, 8 knobs each, **no menu-only params**. Drive is back (pre-filter). Envelope preset knob as in Mello. Times are continuous seconds. Removed: Octave, Defaults, Fav Edit, Load on Synth, Arp Pattern, Ratchet count/chance pair. |
| D4 | Engine | In-house C sampler, reusing Mello's WAV loader and async-load pattern. No sfizz/xsynth, no LGPL. |

## 2. System overview

```
DESKTOP (once per library)                       MOVE
┌─────────────────────────────┐   rsync/scp   ┌──────────────────────────────────────────┐
│ tools/sfm_import.py         │ ───────────▶ │ /data/UserData/schwung/samplesynth/      │
│  .adg → zones + defaults    │               │   index.json   favourites.json           │
│  24-bit → 16-bit WAV        │               │   library/<Synth>/<Patch>/patch.sfz,*.wav │
│  Full / Lite per synth      │               └──────────────┬───────────────────────────┘
│  writes index.json          │                              │ worker thread loads patch to RAM
└─────────────────────────────┘                              ▼
                                         samplesynth.so: voices → filter → amp → arp-driven notes
```

## 3. Library pipeline: `tools/sfm_import.py`

Python 3 + **numpy** (needed for fast 24 → 16-bit conversion of ~40 000 files). Parallel (`--jobs`, default 8), incremental (a patch already converted with the same tier is skipped unless `--force`), and `--dry-run` prints the size of every synth in both tiers without writing anything.

```
python tools/sfm_import.py --src "<SFM root>" --out <out> [--synth OB ...] [--tier full|lite] [--dry-run] [--force]
python tools/sfm_import.py --out <out> --reindex
```

### 3.1 What the `.adg` presets really contain (verified on all 607, 2026-12-02)
- Each preset is an **Instrument Rack** holding **one `OriginalSimpler`** in classic multisample mode (573 presets), plus rack audio effects: Reverb (363), Saturator (255), delays (~650 across 4 types), Overdrive, Phaser, Chorus, EQ, compressor.
- **The Simpler settings are identical in every preset**: filter off, A 0.1 ms / D 600 ms / S 100 % / R 50 ms, volume −12 dB, glide off. The sound designer's character lives in the **rack effects and macros**, which SampleSynth does not reproduce (use Move/Schwung FX slots).
  → **D2 in practice**: "Preset defaults" = a neutral envelope with an open filter. (The `Defaults` toggle that once switched this off was removed for that reason.)
- **Real sustain loops**: 38 500 zones have hand-set loop points (`SustainLoop` mode 1), 20 000 have none. Release mode 3 = "play to the end after note-off" (SFZ `loop_sustain`), 0 = keep looping through the release (`loop_continuous`).
- 34 presets hold several Simplers (drum kits, TB-303 loop sets, 3 layered Micro combos, 2 whole-library dumps): **skipped in v0.1**.
- File names: every zone resolves with a **case-insensitive** name match. SH5 has 109 names that exist in two folders; the preset's relative path breaks the tie. 28 364 macOS `._*` AppleDouble files (including fake `.adg`/`.wav`) are ignored.

### 3.2 Per preset
1. gunzip + parse the `.adg`; exactly one sampler device or skip (reason logged).
2. Per `MultiSamplePart`: key range, velocity range, root key, detune (cents), gain (linear), pan, sample start/end, sustain loop (mode, start, end, crossfade), release-loop mode, file.
3. Envelope, velocity→amp, voices, bend range, glide from the Simpler (`<Manual Value>`).
4. Skip presets with fewer than 12 zones (one-shots, loops) or more than 400 (meta presets).
5. **Convert** each distinct sample: crop to sample start/end; for `loop_continuous` zones crop at the loop end (nothing after it is ever heard); otherwise trim trailing silence below −72 dBFS (never before the loop end) with a 20 ms fade. 24 → 16-bit with TPDF dither (seeded, reproducible). Mono stays mono, stereo stays stereo.
6. **Lite tier**: keep every 3rd sampled root (plus the top one) and at most 2 velocity layers (softest, loudest); key and velocity ranges are stretched to cover the gaps.
6b. **Gap fill (both tiers)**: every velocity layer is stretched to cover the patch's full key span with no holes (some source presets leave a key unmapped in one layer).
7. Write `library/<Synth>/<Category> - <Patch>/`:
   - `patch.sfz`: `<control> default_path=./`, `<global>` (`ampeg_*`, `amp_veltrack`, `bend_up/down`), `<group>`, then one `<region>` per zone with `sample lokey hikey lovel hivel pitch_keycenter [tune] [volume] [pan] loop_mode [loop_start loop_end loop_crossfade]`. Loop points are relative to the cropped file. This is the whole subset the DSP parses, and the file also loads in Multisampler.
   - `patch.json`: name, category, source preset, tier, zone/layer/file counts, frames, bytes, `rms_db`, `gain_db` (level-match trim towards −18 dBFS RMS, clamped ±12 dB), mono flag.
   - `NNN_V.wav`: root note (3 digits) and velocity layer number.

### 3.3 Index
`index.json` is rebuilt from every `patch.json` under `library/` after each run (synths in `tools/import.json` order): `{synths:[{name, dir, bytes, patches:[{dir, name, category, zones, layers, bytes, tier, gain_db, mono}]}]}`. The plugin reads only this at startup and on Rescan. **The DSP must skip synths whose folder is missing on the Move**, because a partial push (only some synths) still sends the full index.

### 3.4 Deploy
`scripts/push_library.sh <out> [Synth ...]` sends only new or changed patch folders (compared by `patch.json` md5) as a tar stream over ssh (no rsync on Windows), after checking `df` and refusing to leave under 2 GB free. `index.json` is written last via a temp file + rename.

## 4. Engine (`src/dsp/samplesynth.c`)

### 4.1 Patch loading
- On Synth/Patch/Fav change, `set_param` posts a lock-free request (atomic generation + `sem_post`). A **worker thread** (pinned to cores 0–2) parses `patch.sfz`, reads the WAVs into one contiguous `int16` arena and builds per-note zone lists. `render_block` swaps it in with a `trylock` (Mello pattern). Never malloc, free or do file I/O on the audio thread. A newer request supersedes a load in flight (it stays cached, unpublished).
- During the swap, voices of the old patch get a fast 5 ms release. The old patch stays referenced until its last voice is gone; a further swap waits for that (≤ 5 ms).
- **LRU cache**: the worker owns every loaded patch and is the only thread that frees one. Patches stay resident up to **256 MB** (Settings: Off/128/256/384 MB), counting the playing one; the playing, outgoing and pending patches are never evicted. Recent patches reload instantly.
- **Rescan** reloads `index.json` on the worker; the audio thread adopts it, remaps the current synth/patch by folder name, and the old index is freed 2 s later (get_param on other threads may still read it).
- **Patch defaults** apply the patch's `<global>` vel→amp and bend range on a live patch change, plus its envelope when Envelope = Patch. Never on state restore.
- Per-patch **auto level match**: RMS measured at import time (stored in index), and a gain trim makes patches comparable.

### 4.2 Voices
- Polyphony **16** (Settings: 4–32), oldest-voice steal with a 3 ms fade. Mono mode with legato Glide (Settings).
- Playback: per-voice fractional read position, **cubic Hermite** interpolation, rate = `2^((note − root + tune + bend)/12)`.
- **Loops**: forward loop with crossfade, using the `.adg` points. When a zone has no loop, play to the end with a 256-sample edge fade (Multisampler's EOF-click fix).
- Velocity layers chosen per note-on. Velocity → amp (Settings amount).
- Pitch bend (±2 default, Settings 0–12), mod wheel → filter cutoff, aftertouch → cutoff (Settings).

### 4.3 Amp envelope
Linear-attack, exponential decay/release ADSR per voice. Attack (0–5 s), Decay (0–5 s), Release (0–10 s) and Glide (0–2 s) are **continuous floats in seconds** (unit `sec`, step 0.01, as in Mello); the host maps them linearly. Sustain 0–100 %.

**Envelope** preset (enum, Mello style): Patch, Keys, Pluck, Pluck Bass, Stab, Staccato, Gate, Organ, Strings, Pad, Slow Pad, Swell, Reverse Swell, Soft Lead, Brass, Pizzicato, Drone, Custom. Turning it sets A/D/S/R; changing any of the four by hand shows Custom. Patch = the patch's own `<global>` ampeg values (re-applied on each patch change). State restore keeps both the preset name and the four values as saved.

**Drive** (Sound page): tanh saturation per voice in front of the filter, input gain up to +24 dB with makeup that keeps a half-scale signal at its level (full drive on a held note ≈ +6 dB peak). Smoothed per block, bypassed at 0.

### 4.4 Multimode filter (per voice), `src/dsp/filter.h`
Shared cutoff and resonance, keytrack (Settings, default 50 %), velocity → cutoff (Settings, up to −4 octaves at low velocity). Cutoff 20 Hz–20 kHz exponential, smoothed per voice in octaves (~10 ms). The filter sits before the amp envelope; stereo zones get one filter per channel.

**31 modes in one Mode list**, every one an analog model taken from another Filliformes instrument (all MIT, clean-room from public VA math):

| Mode | Model | From |
|---|---|---|
| Off | bypass | |
| LP6 / HP6 | TPT one-pole | |
| LP12 / HP12 / BP12 / Notch / Peak | Cytomic trapezoidal SVF (BP unity-peak) | Fizzik |
| LP24 | two cascaded SVFs, resonance on stage 2 | |
| SEM | soft-resonance SVF voicing | Fizzik |
| Steiner | driven SVF voicing | Fizzik |
| MS-20 / MS-20 HP | Korg-35 LP and HP, Pirkle AN-5 / AN-7 (Rev 1) | Aphex |
| MS-20 OTA | late MS-20 OTA LP, symmetric feedback clip (Rev 2) | Aphex |
| Moog / Moog 2P | ZDF transistor ladder, tanh feedback, passband restore | Fizzik |
| Moog NL | Huovilainen "New Moog", every stage saturates, 2× oversampled | Res |
| Prophet / Oberheim / TB-303 / Vintage | ladder voicings (feedback ceiling + input drive) | Fizzik |
| HP24 / BP24 | ladder binomial taps | Fizzik / Forge |
| Jupiter | IR3109 OTA ladder, diff-pair feedback, no passband compensation | JX |
| VCS3 | EMS transistor-diode ladder, clipped loop | Krautdrums |
| Acid | LXR-style Chamberlin SVF pushed to Q ~30, tanh-limited, 2× | Forge |
| Sherman | SVF with saturating band integrator + Van der Pol self-oscillation | Sher |
| LPG | vactrol low-pass gate: cutoff follows the voice envelope (6 ms on, 150 ms off) | Fouille |
| Comb+ / Comb− | feedback comb tuned by cutoff, resonance = feedback | Forge |
| Formant | 3 parallel band-passes morphing A-E-I-O-U along the cutoff | |

Changing mode crossfades over 10 ms (old and new filter both run for that window). A transparent soft-clip sits on the output; Drive (§4.3) sits before the filter. Every mode is bounded at full resonance under a fast full-range sweep with loud noise (peak < 4× input) and sits within 1 dB of Off in its passband (tests/harness.c `test_filter`).

**Measured cost on the Move (A72), ns per sample per channel:** SVF family 17–37, Korg-35 70–80, ladders 84–99, Moog NL 151, Comb 45–65, Formant 41. Worst realistic case, 16 mono voices on Moog NL ≈ 0.3 ms of the 2.9 ms block; 32 stereo voices on Moog NL during a mode crossfade would not fit, so keep that combination in mind when testing.

### 4.5 Arpeggiator (built in, before the voice allocator)
- **Sync**: `host->get_beat_position()` when transport runs (phase-locked to Move), otherwise free-run at `host->get_bpm()`, fallback 120. Guard every host pointer.
- **Arp**: Off / On / Latch. Latch holds the chord until a new chord is played after all keys are released.
- **Modes (14)**: Up, Down, UpDown, DownUp, Up&Down (ends repeated), Converge, Diverge, Con/Div, Pinky Up, Thumb Up, As Played, Random, Random Walk, Chord.
- **Rate**: the 18-division table (1/1 to 1/32, with triplets and dotted).
- **Octaves**: 1–4, plus Arp Oct Mode (Play page): Up, Down, Up/Down.
- **Gate**: 5–150 % (above 100 % = legato overlap).
- **Swing**: 50–75 %.
- **Mutate** (MiniFreak-style, 0–100 %): per-step probability of octave jump, repeat previous, skip, swap with next, or ±fifth. Seeded RNG, so a given setting replays the same mutation until changed.
- **Ratchet** (one knob, 0–100 %): the chance a step repeats. Up to 50 % a ratcheted step plays twice; above that it plays 2, 3 or 4 times, denser as the knob rises.
- **Arp Velocity** (Play page): As Played / Fixed 100 / Accent pattern.

## 5. UI (Shadow UI `ui_hierarchy`, served by `get_param("ui_hierarchy")` too)

Every level has exactly 8 knobs and its menu lists the same 8 (no menu-only params).

| Level | Knobs 1–8 |
|---|---|
| **root = Patch** | Synth, Patch, Cutoff, Resonance, Envelope, Attack, Release, Volume |
| **Sound** | Cutoff, Resonance, Drive, Filter Mode, Attack, Decay, Sustain, Release |
| **Arp** | Arp, Mode, Rate, Octaves, Gate, Swing, Ratchet, Mutate |
| **Play** | Glide, Bend Range, Vel→Amp, Vel→Cutoff, Keytrack, Voices, Arp Oct Mode, Arp Velocity |
| **Settings** | MIDI Ch, Fav, Add Fav, Remove Fav, Fav Up, Fav Down, Rescan, Cache |

- **Synth**: enum of synth short names from `index.json`. Changing it loads that synth's remembered patch (its first one the first time).
- **Patch**: enum rebuilt per synth. The DSP serves a dynamic `chain_params` from `get_param("chain_params")` (Mello pattern). Labels are `Cat · Name`, truncated for the screen.
- **Fav**: enum of the 32 favourite slots (`01 OB Mellow Mallet` …, empty = `--`). Turning it loads that favourite.
- **Add Fav**: momentary trigger (`"access":"write"`). Adds the current patch to the first empty slot.
- **Remove Fav / Fav Up / Fav Down**: triggers acting on the selected slot.
- **MIDI Ch**: All, 1–16 (UI 1–16, internal 0–15).

## 6. Persistence
- **Per Move Set** (`get_param/set_param("state")`, whitespace-tolerant JSON): synth, patch dir, every knob, arp settings, MIDI channel. Opening a Set reloads its patch: this is how a different synth per song comes back without browsing.
- **Global**: `favourites.json` (32 slots of `{synth, patch_dir}`) in the data folder, written on change via write-temp-then-rename.
- If a saved patch is missing (library changed), fall back to the first patch of the same synth, then the first patch overall, and show `Missing: <name>` in Patch Info.

## 7. Budgets
- **CPU**: 16 voices × (Hermite + SVF/ladder + ADSR) at 44.1 kHz / 128 frames. Comfortably under the A72 budget; Comb/Formant are the heavy modes, so measure them.
- **RAM**: Move has **1.85 GB** total, ~1.1 GB available with Move running (measured 2026-12-02). One patch median ~30 MB, max ~240 MB (Full). Cache default 256 MB, max 384 MB; worst case in flight is playing + outgoing + loading patch.
- **Disk**: Full ~22 GB for all 17 synths; Lite ~7–8 GB. Per-synth sizes are in the analysis doc.

## 8. Out of scope for v0.1
Filter envelope, LFO, effects (use Move/Schwung FX slots), round robin, release samples, editing loop points on device, importing Kontakt/EXS directly.

## 9. Open items to verify while coding
- Ableton `SustainLoop` mode values (0 = off, 1 = forward, 2 = ping-pong?, 3 = ?): confirm against a looped preset and how it sounds in Live.
- `.adg` envelope/filter units (ms vs normalised; Hz for filter frequency) to map into SampleSynth's ranges.
- Move free space: run `df -h /data` before choosing the tier per synth.
- Whether dynamic `chain_params` enums with ~60 options (Patch) display well in the Shadow UI. Mello's bank list proves 150+ works.
