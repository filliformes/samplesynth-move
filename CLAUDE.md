# SampleSynth (samplesynth-move)

Simplex multisample synth for Ableton Move, a Schwung **sound_generator**. You pick a synth, then a patch, and play it through an ADSR, 35 filter models and a built-in arpeggiator. It loads curated multisample libraries (Samples From Mars first) from one folder on the Move.

- **Spec (source of truth):** [design-spec.md](design-spec.md). Library facts and prior art: [docs/library-analysis.md](docs/library-analysis.md)
- **Module id:** `samplesynth` · **Repo:** `filliformes/samplesynth-move` (default branch `master`)
- **Author / attribution:** `Filliformes` everywhere (module.json, LICENSE, file headers), never a personal name
- **License:** MIT

## Pipeline status
- [x] Stage 1: Design (2026-12-02): decisions D1–D4 in the spec
- [x] Stage 3: Scaffold (2026-12-02): full param surface, placeholder sine voice, builds for ARM64, self-test passes
- [x] Stage 4: Code. **Importer done** (2026-12-02): `tools/sfm_import.py` + `tools/verify_library.py` + `scripts/push_library.sh`, verified on OB/SH5 Full and SK1/DX100 Lite. **Sample engine done** (2026-12-02): `library.c` (index.json), `patch.c` (sfz subset + WAV arena), worker thread + LRU cache, Hermite voices with crossfaded/sustain loops, ADSR, velocity layers, bend, voice steal; self-test passes under ASan/UBSan/TSan. **Filter done** (2026-12-02): `filter.h`, 31 analog-modelled modes gathered from Fizzik, Aphex, Res, JX, Krautdrums, Forge, Sher and Fouille, 10 ms mode crossfade, CPU measured on device. **Device test passed** (2026-12-02): Junos + Polaris, 73 patches. **Pages simplified** (2026-12-03): Patch / Sound / Arp / Play / Settings, Envelope presets, Drive. **Filter rebuilt** (2026-12-03): 36 circuit models on six engines checked against the real hardware ([docs/filter-research.md](docs/filter-research.md)), Drive inside each circuit, 2× half-band for nonlinear engines, Buchla LPG with vactrol voice; device-measured, with a CPU voice cap (1300 µs share, per-mode cost in `FMODES[].cost`). **Play features done** (2026-12-03): `arp.c` (14 modes, sample-accurate, synced to Move's transport, swing, gate, ratchet, mutate, latch), favourites.json, polyphonic glide, mod wheel and aftertouch to cutoff, missing-patch fallback. Stage 4 complete.
- [x] Stage 5: DSP review (2026-12-03): oversampler denormal guard, Sustain 0 ends the held voice, state key lookup skips values; device: 73 patches load, worst block 1.23 ms.
- [x] Stage 6: Build + deploy (2026-12-03).
- [~] Stage 7: on-device play test. Round 1 (2026-12-03): arp edits now apply while it plays; added the HP filter + filter envelope (Filters / Envelopes pages, Sound page removed) and the Mod page (pad pressure and mod wheel destinations).
- [x] Audit (2026-12-27): 8 faults repaired, one commit each (`git log --grep "Audit item"`): swung arp steps lost while Move plays, zippers on Volume and Drive, HP bypass click, resonance pitch of Steiner, MS-20, MS-20 OTA, 303, OB and SEM. The VCS3 pitch repair was rejected: 16 voices would become about 10.
- [x] Stage 9: Release v0.1.0 (2026-12-30), the first public one. A `vX.Y.Z` tag triggers the Release workflow, which also updates `release.json`.
- [ ] Stage 10: Schwung catalog

## Layout (target)
```
src/dsp/samplesynth.c     plugin_api_v2 entry, params, state, ui_hierarchy, chain_params
src/dsp/library.c         index.json reader (skips synths whose folder is missing)
src/dsp/patch.c           patch.sfz subset parser + 16-bit WAV arena + per-note zone lists
src/dsp/filter.h          36-mode circuit-modelled filter + Drive (header-only so the per-sample path inlines);
                          the main filter and the HP filter (HP modes only) both run on it; voices own the BBD lines
                          (worker thread, LRU cache and voices live in samplesynth.c)
src/dsp/arp.c             arpeggiator (modes, octaves, swing, gate, ratchet, mutate, latch; sample-accurate events)
src/module.json           ui_hierarchy + chain_params (static parts)
tools/sfm_import.py       desktop importer: .adg → patch.sfz + 16-bit WAVs + index.json
scripts/push_library.sh   rsync library to the Move (checks free space)
```

## Data on the Move
```
/data/UserData/schwung/samplesynth/
  index.json  favourites.json
  library/<Synth>/<Category> - <Patch>/patch.sfz + NNN_V.wav
```
Source library on the desktop: `D:\0. SAMPLES && BANQUES DE SONS\SAMPLES FROM MARS\SYNTHS FROM MARS` (17 synths, 607 `.adg` presets, 44.1 kHz / 24-bit, mostly mono, chromatic).

## Hard rules
- `api_version: 2`, `component_type: "sound_generator"` at the module.json root **and** inside `capabilities`.
- Serve `get_param("ui_hierarchy")` and a **dynamic** `get_param("chain_params")`: the Synth/Patch/Fav enums change at runtime. Keep the static module.json in sync for the fixed params.
- The host caches enum options and re-reads chain_params only on the `is_loading` 1 → 0 edge (polled ~every 190 ms). `is_loading` is "1" while a patch loads and for `UI_HOLD` (~0.5 s) after any Synth / Fav-label / library change; without it the Patch knob keeps sending the previous synth's list and the patch never changes.
- Root level `knobs` mirror the Patch page. Sub-level `params` are string arrays, and each sub-level has a `name`.
- `get_param` returns **-1** for unknown keys. Enums return option strings, and `set_param` accepts the string or a numeric index. Direct keys return raw values (no units).
- Trigger params (Add Fav, Fav Up/Down/Remove, Rescan) are `"access":"write"` momentary triggers (Schwung ≥1.0), handled in `fire_trigger()`.
- Envelope and glide times are **continuous floats in seconds** (unit `sec`, step 0.01, like Mello): the user chose smooth knobs over stepped time enums (2026-12-03). Every page has exactly 8 knobs and no menu-only params.
- Enum `set_param` accepts the option name or a pure integer index (`parse_index`), never `atoi` of an unknown name.
- **CPU voice cap:** a new or changed filter mode needs its `cost` measured with `dist/device_test` on the Move (CPU_BUDGET_US in samplesynth.c). The cap counts main + HP filter per channel and `CPU_FENV_US` per voice while Env Amount is on.
- **Keep the voice loop small:** the Move's I-cache is tight. A second inlined `flt_tick` call site cost ~7 µs per voice on everything; per-sample helpers that switch over filter engines (`hp_run`) and per-block setup (`voice_coefs`) are `noinline`. A/B any render-loop change against the previous `.so` with `device_test` (load on the Move varies, so run old/new/old/new).
- **Audio thread:** no malloc, free, file I/O, logging or blocking locks. Patch loading posts to a worker, and `render_block` swaps with `trylock`.
- Every user param goes through `get_param("state")` / `set_param("state")`, with a whitespace-tolerant JSON parser.
- Guard every host callback (`get_bpm`, `get_beat_position`, `get_clock_status`) for NULL. Never declare host_api fields beyond what the Schwung header has.
- Build with the docker create + cp pattern. Check the container exit code explicitly (Git Bash `set -e` does not propagate it). Verify new strings with `strings dsp.so`.
- module.json changes need a full Move power cycle to take effect.

## Params live in one table
`PARAMS[]` in `src/dsp/samplesynth.c` is the single source of truth: chain_params, get/set, and state are all generated from it. `scripts/test.sh` runs the host-side self-test (`tests/harness.c`) and rewrites `chain_params` + `ui_hierarchy` in `src/module.json` from the DSP. **Never hand-edit those two blocks in module.json**; edit `PARAMS[]` / `UI_HIERARCHY` and rerun `scripts/test.sh`.

## Build, test, deploy
```bash
bash scripts/test.sh      # self-test + sync module.json (Docker, native gcc)
bash scripts/build.sh     # ARM64 cross-compile → dist/samplesynth/dsp.so + tarball
bash scripts/install.sh   # deploy module to move.local (md5-verified)
```

## Library facts that drive the code (verified 2026-12-02)
- SFM presets are racks with ONE Simpler; the Simpler is neutral in all 607 (filter off, A 0.1 ms D 600 ms S 100 % R 50 ms). Character = rack FX, not imported.
- 38 500 zones have real sustain loops; release mode 3 → `loop_sustain`, else `loop_continuous`. Crossfade is in samples.
- `._*` AppleDouble files everywhere (28 k): always skip. File names resolve case-insensitively; SH5 dupes resolve by relative path.
- `index.json` can list synths that were not pushed: the DSP must skip synths whose folder is missing.
- Ableton SustainLoop End is **inclusive** (measured: seam smoothest at End). The importer writes SFZ `loop_end` inclusive = End.
- ~36 loops (4 OB patches) are not periodic: the engine should apply a short default crossfade (~5 ms) when `loop_crossfade` is absent.
- Importer bumps `IMPORTER_VERSION` on any output change, so incremental runs re-convert stale patches.
- Full library: 588 patches, ~21.9 GB Full / ~7.2 GB Lite (`--dry-run` gives per-synth numbers).

## Reuse
- `mello-move/src/dsp/wav_bank.{c,h}`: 16-bit WAV loader and async bank loader (`bank_loader_thread`, `check_and_swap_pending`)
- `aphex-move`: Korg-35 filter for the MS-20 mode
- `charlesvestal/schwung-filter`: Schwoog ladder reference
- `charlesvestal/schwung-mrsample`: smpl-chunk loop parsing, AHDSR shape
