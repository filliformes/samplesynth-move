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
| D2 | Patch defaults | **Preset's own settings** (from the `.adg`), with a Settings toggle for Neutral |
| D3 | Pages | **Patch (root) + Sound + Arp + Settings**. Sound has 8 knobs: **A, D, S, R, Mode, Cutoff, Reso, Volume**. **No Drive.** |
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

Plain Python 3 with only the standard library (`gzip`, `xml`, `wave`, `struct`, `json`), so it runs on Windows/macOS with no installs.

### 3.1 Input
- `--src` the Synths From Mars root (or any folder of synths that ship Ableton `.adg` Sampler presets)
- `--config import.json`: per-synth tier and short name, for example:
  ```json
  { "OB From Mars": {"name": "OB", "tier": "full"},
    "SH5 From Mars": {"name": "SH5", "tier": "lite"} }
  ```
  A synth missing from the config is imported as `full` with an auto short name.

### 3.2 Per preset
1. gunzip and parse the `.adg` XML. Take the first `MultiSampler` device.
2. For each `MultiSamplePart`: key range, velocity range, root key, detune, volume, pan, sample start/end, sustain loop (start, end, mode, crossfade), release-loop mode, WAV file name.
3. Patch defaults: amp envelope A/D/S/R, filter on/type/frequency/resonance, global volume, glide, pitch-bend range. Values are read from `<Manual Value>` after the automation block.
4. **Resolve WAVs**: exact file name in the synth's tree first. Otherwise fuzzy match in the same patch folder by MIDI number prefix, note name (`C#3`, `A#-1`) and `_000N` velocity suffix. SH5 (654 zones) and Voyetra (254) need this path. Unresolved zones are logged and dropped.
5. **Skip**: whole-library meta presets (zone count > 400 or name equal to the synth name), and presets with fewer than 12 zones (loops, drum kits, one-shots). They go under an optional `One Shots` patch per synth in a later version.
6. **Convert**: 24-bit → 16-bit with TPDF dither. Mono stays mono, stereo stays stereo. Trim trailing silence (−72 dBFS) **only after** the loop end, keeping a 20 ms fade.
7. **Lite tier**: keep every 3rd root note (the nearest sampled note covers ±1 semitone) and at most 2 velocity layers (lowest and highest). Rewrite key ranges to fill the gaps.
8. Write `library/<Synth>/<Category> - <Patch>/`:
   - `patch.sfz`: `<control> default_path=`, `<global>` with the defaults as SFZ opcodes (`ampeg_*`, `fil_type`, `cutoff`, `resonance`, `volume`), then one `<region>` per zone (`sample lokey hikey lovel hivel pitch_keycenter tune volume pan offset end loop_mode loop_start loop_end`). This subset is all SampleSynth parses, and the file also loads in Multisampler.
   - `NNN_V.wav`: root note (3 digits) and velocity layer.

### 3.3 Index
`index.json` lists synths in config order, each with patches: `{dir, name, category, zones, layers, frames, bytes, tier}`. The plugin reads only this at startup and on synth change.

### 3.4 Deploy
`scripts/push_library.sh <out_dir>` rsyncs to `ableton@move.local:/data/UserData/schwung/samplesynth/`. It checks `df` first and refuses if free space would drop under 2 GB.

## 4. Engine (`src/dsp/samplesynth.c`)

### 4.1 Patch loading
- On Synth/Patch/Fav change, `set_param` posts a request. A **worker thread** parses `patch.sfz`, reads the WAVs into one contiguous `int16` arena and builds a **zone map**: `zone_idx[128 notes][N vel layers]`. `render_block` swaps it in with a `trylock` (Mello pattern). Never malloc, free or do file I/O on the audio thread. The old patch is freed on the worker after the swap.
- During the swap, voices of the old patch get a fast 5 ms release.
- **LRU cache**: loaded patches stay resident up to **512 MB** (Settings: 0/256/512/1024). Favourites and recent patches reload instantly.
- Per-patch **auto level match**: RMS measured at import time (stored in index), and a gain trim makes patches comparable.

### 4.2 Voices
- Polyphony **16** (Settings: 4–32), oldest-voice steal with a 3 ms fade. Mono mode with legato Glide (Settings).
- Playback: per-voice fractional read position, **cubic Hermite** interpolation, rate = `2^((note − root + tune + bend)/12)`.
- **Loops**: forward loop with crossfade, using the `.adg` points. When a zone has no loop, play to the end with a 256-sample edge fade (Multisampler's EOF-click fix).
- Velocity layers chosen per note-on. Velocity → amp (Settings amount).
- Pitch bend (±2 default, Settings 0–12), mod wheel → filter cutoff, aftertouch → cutoff (Settings).

### 4.3 Amp envelope
Linear-attack, exponential decay/release ADSR per voice. Attack, Decay, Release and Glide are **time enums**: 128 log steps from 0 ms, then 1 ms to 30 s. The knob is exponential and shows readable values (`12.5 ms`, `1.20 s`); host floats only map linearly. Sustain 0–100 %.

### 4.4 Multimode filter (per voice)
Shared cutoff and resonance, keytrack (Settings, default 50 %), velocity → cutoff (Settings). Cutoff 20 Hz–20 kHz exponential, smoothed per sample (~10 ms).

| Mode | Implementation |
|---|---|
| LP6 | one-pole |
| LP12 | TPT SVF low-pass |
| LP24 | two cascaded SVFs |
| Ladder | 4-pole Moog-style ZDF ladder (Schwoog reference in `charlesvestal/schwung-filter`) |
| MS-20 | Korg-35 style (reuse from Aphex) |
| HP6 / HP12 / HP24 | one-pole / SVF / cascaded |
| BP12 / BP24 | SVF band-pass, Q-normalised (multiply by 1/Q) |
| Notch | SVF notch |
| Peak | SVF peak |
| Comb+ / Comb− | short feedback comb tuned by cutoff, resonance = feedback |
| Formant | 3 parallel band-passes morphing A-E-I-O-U along the cutoff knob |
| Off | bypass |

**16 modes.** Changing mode crossfades over 10 ms (old and new filter both run for that window) to avoid pops. A transparent soft-clip sits on the output only (no Drive control, per D3).

### 4.5 Arpeggiator (built in, before the voice allocator)
- **Sync**: `host->get_beat_position()` when transport runs (phase-locked to Move), otherwise free-run at `host->get_bpm()`, fallback 120. Guard every host pointer.
- **Arp**: Off / On / Latch. Latch holds the chord until a new chord is played after all keys are released.
- **Modes (14)**: Up, Down, UpDown, DownUp, Up&Down (ends repeated), Converge, Diverge, Con/Div, Pinky Up, Thumb Up, As Played, Random, Random Walk, Chord.
- **Rate**: the 18-division table (1/1 to 1/32, with triplets and dotted).
- **Octaves**: 1–4, plus an Oct mode (menu): Up, Down, Up/Down.
- **Gate**: 5–150 % (above 100 % = legato overlap).
- **Swing**: 50–75 %.
- **Pattern** (Keystep-style rhythm): 16 built-in step masks (Straight, Offbeat, Euclid 3/8, 5/8, 7/8, 5/16, 7/16, 9/16, Clave, Tresillo, Gallop, Push, Stutter, Skip-1, Skip-2, Random 50 %).
- **Mutate** (MiniFreak-style, 0–100 %): per-step probability of octave jump, repeat previous, skip, swap with next, or ±fifth. Seeded RNG, so a given setting replays the same mutation until changed.
- Menu: **Ratchet** (1–4) and **Ratchet Chance** (0–100 %), **Velocity** (As Played / Fixed 100 / Accent pattern).

## 5. UI (Shadow UI `ui_hierarchy`, served by `get_param("ui_hierarchy")` too)

| Level | Knobs 1–8 | Menu-only |
|---|---|---|
| **root = Patch** | Synth, Patch, Fav, Add Fav, Octave, Cutoff, Release, Volume | Patch Info (zones · MB · tier), Load Status |
| **Sound** | Attack, Decay, Sustain, Release, **Mode**, Cutoff, Reso, Volume | Keytrack, Vel→Cutoff |
| **Arp** | Arp, Mode, Rate, Octaves, Gate, Swing, Pattern, Mutate | Oct Mode, Ratchet, Ratchet Chance, Velocity |
| **Settings** | MIDI Ch, Voices, Glide, Bend Range, Vel→Amp, Defaults, Cache, Fav Edit | Fav Move Up, Fav Move Down, Fav Remove, Rescan Library |

- **Synth**: enum of synth short names from `index.json`. Changing it selects that synth's first patch but **does not load** until Patch is touched, unless "Load on Synth change" is on (Settings, default **on**).
- **Patch**: enum rebuilt per synth. The DSP serves a dynamic `chain_params` from `get_param("chain_params")` (Mello pattern). Labels are `Cat · Name`, truncated for the screen.
- **Fav**: enum of the 32 favourite slots (`01 OB Mellow Mallet` …, empty = `--`). Turning it loads that favourite.
- **Add Fav**: momentary trigger (`"access":"write"`). Adds the current patch to the first empty slot, or replaces the selected slot if Fav Edit = Replace.
- **Defaults**: `Preset` (D2, default) / `Neutral`.
- **MIDI Ch**: All, 1–16 (UI 1–16, internal 0–15).

## 6. Persistence
- **Per Move Set** (`get_param/set_param("state")`, whitespace-tolerant JSON): synth, patch dir, every knob, arp settings, MIDI channel. Opening a Set reloads its patch: this is how a different synth per song comes back without browsing.
- **Global**: `favourites.json` (32 slots of `{synth, patch_dir}`) in the data folder, written on change via write-temp-then-rename.
- If a saved patch is missing (library changed), fall back to the first patch of the same synth, then the first patch overall, and show `Missing: <name>` in Patch Info.

## 7. Budgets
- **CPU**: 16 voices × (Hermite + SVF/ladder + ADSR) at 44.1 kHz / 128 frames. Comfortably under the A72 budget; Comb/Formant are the heavy modes, so measure them.
- **RAM**: one patch median ~30 MB, max ~240 MB (Full). The cache defaults to 512 MB of Move's 4 GB.
- **Disk**: Full ~22 GB for all 17 synths; Lite ~7–8 GB. Per-synth sizes are in the analysis doc.

## 8. Out of scope for v0.1
Filter envelope, LFO, effects (use Move/Schwung FX slots), round robin, release samples, editing loop points on device, importing Kontakt/EXS directly.

## 9. Open items to verify while coding
- Ableton `SustainLoop` mode values (0 = off, 1 = forward, 2 = ping-pong?, 3 = ?): confirm against a looped preset and how it sounds in Live.
- `.adg` envelope/filter units (ms vs normalised; Hz for filter frequency) to map into SampleSynth's ranges.
- Move free space: run `df -h /data` before choosing the tier per synth.
- Whether dynamic `chain_params` enums with ~60 options (Patch) display well in the Shadow UI. Mello's bank list proves 150+ works.
