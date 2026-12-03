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
| D3 | Pages | Revised 2026-12-03 for simplicity: **Patch (root) + Filters + Envelopes + Arp + Mod + Play + Settings** (Sound split into Filters and Envelopes, Mod added, same day), 8 knobs each, **no menu-only params**. Drive is back (into each filter circuit's nonlinearity). Envelope preset knob as in Mello. Times are continuous seconds. Removed: Octave, Defaults, Fav Edit, Load on Synth, Arp Pattern, Ratchet count/chance pair. |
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
- Polyphony **16** (Play page: 4–32), oldest-voice steal with a 5 ms fade, plus the CPU voice cap (§4.4).
- **Glide** (Play page, 0–2 s): polyphonic portamento. Each new note starts at the pitch of the last note played (live or arp) and slides to its own in constant time. No mono mode.
- Playback: per-voice fractional read position, **cubic Hermite** interpolation, rate = `2^((note − root + tune + bend)/12)`.
- **Loops**: forward loop with crossfade, using the `.adg` points. When a zone has no loop, play to the end with a 256-sample edge fade (Multisampler's EOF-click fix).
- Velocity layers chosen per note-on. Velocity → amp (Settings amount).
- Pitch bend (±2 default, Play page 0–12).
- **Mod page** (pressure and mod wheel). Pressure is per voice from Move's pad pressure (poly aftertouch) or for all voices from channel pressure, whichever is higher; arp notes follow the strongest held key. Destinations: **Press>Cutoff** (0–4 octaves, default 25 % = +1 octave), **Press>Reso**, **Press>Drive** (added to the knobs), **Press>Volume** (at 100 % a note is silent until pressed, ramped per block), **Press>Vibrato** (up to ±1 semitone). The mod wheel (CC 1): **Mod>Cutoff** (0–4 octaves, default 100 %) and **Mod>Vibrato**. **Vib Rate** 0.5–12 Hz (one sine LFO for all voices, pitch stepped per block).

### 4.3 Envelopes (Envelopes page: amp on knobs 1–4, filter on 5–8)
Linear-attack, exponential decay/release ADSR per voice. Attack (0–5 s), Decay (0–5 s), Release (0–10 s) and Glide (0–2 s) are **continuous floats in seconds** (unit `sec`, step 0.01, as in Mello); the host maps them linearly. Sustain 0–100 %.

**Envelope** preset (enum, Mello style): Patch, Keys, Pluck, Pluck Bass, Stab, Staccato, Gate, Organ, Strings, Pad, Slow Pad, Swell, Reverse Swell, Soft Lead, Brass, Pizzicato, Drone, Custom. Turning it sets A/D/S/R; changing any of the four by hand shows Custom. Patch = the patch's own `<global>` ampeg values (re-applied on each patch change). State restore keeps both the preset name and the four values as saved.

**Filter envelope**: the same ADSR shape (Flt Attack 0–5 s, Flt Decay 0–5 s, Flt Sustain, Flt Release 0–10 s; defaults 1 ms / 0.4 s / 0 / 0.3 s), retriggered with each voice. **Env Amount** (Filters page, bipolar, ±6 octaves) moves both cutoffs, main and HP, by the same amount, so the band between them sweeps together. With Env Amount at 0 nothing is recomputed; otherwise both filters' coefficients follow the envelope every 16 samples (~5 µs per voice on the Move, `CPU_FENV_US`). The Envelope presets only set the amp envelope.

**Drive** (Filters page): goes **into each filter circuit's own nonlinearity**, not into a generic clipper in front. Each mode declares where its circuit saturates (`knee`), and full Drive puts a half-scale input 3× past that knee. The output is made up by the same law, so Drive changes the circuit's behaviour (compression, harmonics, the resonance squashing) far more than its loudness: a 0.25 sine in the passband comes out about +6 dB at full Drive in every mode. OTA designs whose integrators only see the error signal (so their passband never saturates in the core) model their input stage instead: the mixer or input OTA in front of the chip (`pre`). In Off, Drive is a plain tanh. Smoothed per block.

### 4.4 Multimode filter (per voice), `src/dsp/filter.h`
**HP filter** (Filters page, knobs 5–8): a second filter in series after the main one, HP modes only: Off, HP 6, HP 12 (default), Ladder HP, MS-20 HP, the same circuit models as in the main list, without Drive. HP Cutoff 20 Hz–20 kHz (no keytrack), HP Resonance. It is bypassed (no CPU) while HP Cutoff is at 0 and Env Amount cannot lift it, and reset when it comes back; a mode change crossfades over 10 ms like the main filter. Its cost counts in the CPU voice cap. Filter state no longer embeds the BBD line: voices own it (`comb`), so the HP states stay small.

Shared cutoff and resonance, keytrack (Play page, default 50 %), velocity → cutoff (Play page, up to −4 octaves at low velocity). Cutoff 20 Hz–20 kHz exponential, smoothed per voice in octaves (~10 ms). The filter sits before the amp envelope; stereo zones get one filter per channel.

**36 modes, rebuilt 2026-12-03 against their real circuits** (research, per-circuit facts and citations: [docs/filter-research.md](docs/filter-research.md)). All clean-room from published circuit analyses; no GPL code. Six engines carry them:

- **Nonlinear state-variable**: OTA integrators solved with the secant ("fixed pivot") method, optional diode damping, saturating summer, rails.
- **Ladder**: 4 stages, every stage saturating (transistor stages see their absolute level, OTA stages their difference), fixed-pivot solve, optional passband compensation, pole taps.
- **IR3109**: Roland OTA cascade, nonlinear first stage, saturating resonance OTA, optional input-into-resonance compensation.
- **Diode ladder**: coupled rungs with per-rung diode secants and a Newton-solved input pair.
- **Sallen-Key**: solved as a 2×2 nodal system with capacitor states, nonlinear VCRs and amp limiter.
- **Korg-35 OTA**: two OTA one-poles with a diode-limited feedback.

Nonlinear engines run at **2×** through a polyphase IIR half-band (4+4 allpasses: flat to 20 kHz, ~70 dB image and alias rejection to 15 kHz).

| Mode | Circuit | Model notes |
|---|---|---|
| Off | bypass | Drive = tanh |
| LP 6 / HP 6 | OTA one-pole | secant-solved tanh integrator |
| LP 12 / HP 12 / BPF 12 / Notch / Peak | CEM/SSM-style OTA SVF | wide linear range, mixer stage in front; BPF unity peak |
| LP 24 | two OTA SVFs, Butterworth-staggered | resonance on stage 2 |
| Moog | Minimoog / Micromoog transistor ladder | every stage tanh, input pair saturates |
| Ladder 2P / Ladder HP / Ladder BPF | same ladder, Xpander-style pole mixes | input VCA clips before the taps |
| Prophet | Prophet-5 Rev 1/2, SSM2040 | OTA ladder |
| OB-Xa | OB-Xa / Prophet Rev 3, CEM3320 24 dB | asymmetric OTA (β 0.12), saturated feedback OTA, DC blocker |
| Polaris | Chroma Polaris, CEM3372 | passband kept as resonance rises (c = 1) |
| Voyetra | Voyetra-8, SSM2044 | transistor ladder, reverse-audio resonance taper, hotter input |
| ARP | ARP 4072 / 4075 | OTA ladder, 12 kHz ceiling |
| Juno / 100M | Roland IR3109 | Juno-60 / Jupiter-8 compensated (c = 1), System-100M not |
| SEM | Oberheim SEM | soft resonance, diode damping grows with level; does not self-oscillate |
| OB | Oberheim OB-SX / OB-8 12 dB, CEM3320 SVF | asymmetric, rails |
| Wasp | EDP Wasp | CMOS-inverter summer (asymmetric), input coupling HPF, 2× |
| Polivoks | Polivoks | slew-limited op-amp integrators, rails, 2× |
| TB-303 | Roland TB-303 diode ladder | half-size 4th cap, 150 Hz feedback HPF, 44.5 / 24.2 Hz input HPFs, does not self-oscillate, 2× |
| 303 DF | Devil Fish 303 | more resonance (self-oscillates), 90 Hz feedback HPF, Muffler soft clip |
| VCS3 | EMS VCS3 diode ladder | 3-diode termination, output after the feedback amp, 2× |
| Steiner | Steiner-Parker / Synthacon | Sallen-Key with diode VCRs and clipping amp, 2× |
| MS-20 | Korg-35 Rev 1 / MS-10 | Sallen-Key, C1 = 3 C2, diode limiter in the forward amp, 2× |
| MS-20 OTA / MS-20 HP | MS-20 Rev 2 (LM13600) | Korg-35 OTA one-poles, 3-diode feedback limiter, 2× |
| Sherman | Sherman Filterbank | tube-voiced preamp, two SVFs in series, summing-node clip, 2× |
| LPG | Buchla 292 low-pass gate | vactrol driven by the envelope sets tone and loudness (no VCA); Parker & D'Angelo coefficients; Resonance = the C3 / feedback "lowpass" mode |
| BBD Comb+ / BBD Comb− | bucket-brigade comb | Raffel polynomial distortion, 10 kHz reconstruction LPF inside the loop |
| Resonator | PS-3300-style resonator bank | three bands morph A-E-I-O-U along the cutoff, OTA inputs, Q rises with frequency |

**LPG voice**: the ADSR lights the vactrol (4 ms on, 60–560 ms level-dependent off), the cell coefficients are recomputed every 8 samples, and the voice stays alive after its envelope ends until the vactrol is dark (< 0.002).

Changing mode crossfades over 10 ms (old and new filter both run for that window). `tests/harness.c test_filter` measures every mode: passband within 1 dB of Off at Drive 0 (TB-303/VCS3 trimmed), stopband, bounded output (peak < 8) under a fast full-range sweep with loud noise at reso 0/1 and Drive 0/1, the self-oscillation list (every circuit that oscillates in hardware rings here; TB-303, SEM and Sherman don't), DC, and cost.

**Measured on the Move (2026-12-03, `dist/device_test`, Drive on, avg render_block in µs of the 2902 µs block):** 16 voices: Off 216, LPG 294, Resonator 295, BBD Comb 321, Juno 412, LP 12 448, MS-20 592, Polivoks 630, Steiner 634, MS-20 OTA 709, Moog 809, OB-Xa 978, Wasp 1024, VCS3 1137, TB-303 1280, Sherman 1485. 32 voices before the cap: Off 474, Moog 1596, Wasp 2073, OB-Xa 2161, VCS3 2411, TB-303 2487, Sherman 2973 (over budget); with the cap: Moog 1168, OB-Xa 1225, Wasp 1200, TB-303 1265, VCS3 1230, Sherman 1354. **CPU voice cap** (chosen 2026-12-03): every mode carries its measured cost (`cost` in filter.h, µs per channel per block); a voice costs 13.5 µs plus its channels × that cost. The allocator fades out the oldest voice whenever a new note would take the synth past **1300 µs** (its share of the block) or past Voices, and a switch to a heavier mode sheds voices the same way. So Off, LP 12, LPG and the cheap modes keep all 32 voices, while Sherman holds 14 mono voices, TB-303 16, OB-Xa 21 and Moog 25 (half that for stereo zones). The BBD comb clears its delay lazily (a fill counter, no memset on the audio thread); the diode ladder takes one warm-started Newton step per sample.

### 4.5 Arpeggiator (built in, before the voice allocator), `src/dsp/arp.c`
- Every setting applies while it plays: Mode / Octaves / Oct Mode rebuild the pattern in place (the position carries over), a new Rate restarts the grid at that rate's next step.
- **Sample-accurate**: each block, the arp returns the note events inside it with frame offsets; a voice starts (and an arp note releases) at that frame. Arp notes carry their own id, so a key release never cuts them and a gate past the next step (Gate > 100 %) overlaps cleanly.
- Keys always reach the arp, even while it is Off, so turning it on mid-chord starts it at once (the live voices hand over). Turning it Off ends its notes; keys then play directly again.
- **Sync**: `host->get_beat_position()` when transport runs (steps land on Move's grid, so the first step waits for the next grid point), otherwise free-run at `host->get_bpm()` (fallback 120) starting on the first key. A transport jump or a clock-source change resets the grid and ends pending notes. Guard every host pointer.
- **Arp**: Off / On / Latch. Latch holds the chord until a new chord is played after all keys are released.
- **Modes (14)**: Up, Down, UpDown, DownUp, Up&Down (ends repeated), Converge, Diverge, Con/Div, Pinky Up, Thumb Up, As Played, Random, Random Walk, Chord.
- **Rate**: the 18-division table (1/1 to 1/32, with triplets and dotted).
- **Octaves**: 1–4, plus Arp Oct Mode (Play page): Up, Down, Up/Down (the octave blocks of the pattern play in that order). Chord mode steps through the octaves with the whole chord.
- **Gate**: 5–150 % (above 100 % = legato overlap).
- **Swing**: 50–75 %.
- **Mutate** (MiniFreak-style, 0–100 %): per-step probability of octave jump, repeat previous, skip (a rest), swap with next, or ±fifth. Hashed from the step's position in the pattern and the amount, so a given setting replays the same variation every cycle until changed. Ratchet is hashed the same way.
- **Ratchet** (one knob, 0–100 %): the chance a step repeats. Up to 50 % a ratcheted step plays twice; above that it plays 2, 3 or 4 times, denser as the knob rises.
- **Arp Velocity** (Play page): Played / Fixed (100) / Accent (127, 80, 105, 80 over four steps).
- Random picks from the whole octave-expanded set each step; Rnd Walk moves one step up or down through it.

## 5. UI (Shadow UI `ui_hierarchy`, served by `get_param("ui_hierarchy")` too)

Every level has exactly 8 knobs and its menu lists the same 8 (no menu-only params).

| Level | Knobs 1–8 |
|---|---|
| **root = Patch** | Synth, Patch, Cutoff, Resonance, Envelope, Attack, Release, Volume |
| **Filters** | Cutoff, Resonance, Drive, Filter Mode, HP Cutoff, HP Resonance, Env Amount, HP Mode |
| **Envelopes** | Attack, Decay, Sustain, Release, Flt Attack, Flt Decay, Flt Sustain, Flt Release |
| **Arp** | Arp, Mode, Rate, Octaves, Gate, Swing, Ratchet, Mutate |
| **Mod** | Press>Cutoff, Press>Reso, Press>Drive, Press>Volume, Press>Vibrato, Mod>Cutoff, Mod>Vibrato, Vib Rate |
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
- **Global**: `favourites.json` (32 slots of `{slot, synth, patch}` folder names) in the data folder. Read at create; the triggers edit the list on the audio thread under a seqlock, and the worker writes the file (temp, then rename), with a final flush at destroy. Labels read `01 Junos Polar Pads` (slot, synth, patch name without its category), `NN --` when empty. Add Fav selects the patch's slot if it is already there; Remove Fav closes the gap; Fav Up/Down move the selected favourite and the selection follows it.
- If a saved patch is missing (library changed), fall back to the first patch of the same synth, then the first patch overall, and report `Missing: <name>` through `get_error` until the next live Synth/Patch/Fav choice.

## 7. Budgets
- **CPU**: 16 voices × (Hermite + SVF/ladder + ADSR) at 44.1 kHz / 128 frames. Comfortably under the A72 budget; the 2× diode ladders and Sherman are the heavy modes, so measure them on the device.
- **RAM**: Move has **1.85 GB** total, ~1.1 GB available with Move running (measured 2026-12-02). One patch median ~30 MB, max ~240 MB (Full). Cache default 256 MB, max 384 MB; worst case in flight is playing + outgoing + loading patch.
- **Disk**: Full ~22 GB for all 17 synths; Lite ~7–8 GB. Per-synth sizes are in the analysis doc.

## 8. Out of scope for v0.1
A free LFO (beyond vibrato), effects (use Move/Schwung FX slots), round robin, release samples, editing loop points on device, importing Kontakt/EXS directly.

## 9. Open items to verify while coding
- Ableton `SustainLoop` mode values (0 = off, 1 = forward, 2 = ping-pong?, 3 = ?): confirm against a looped preset and how it sounds in Live.
- `.adg` envelope/filter units (ms vs normalised; Hz for filter frequency) to map into SampleSynth's ranges.
- Move free space: run `df -h /data` before choosing the tier per synth.
- Whether dynamic `chain_params` enums with ~60 options (Patch) display well in the Shadow UI. Mello's bank list proves 150+ works.
