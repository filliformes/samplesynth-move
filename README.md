# SampleSynth

Simplex multisample synth for [Ableton Move](https://www.ableton.com/move/), built for the
[Schwung](https://github.com/charlesvestal/schwung) framework. Part of the open-source
lutherie banner **Filliformes**.

Pick a **synth**, pick a **patch**, play. Shape it with an ADSR, 35 analog filter
models and a built-in arpeggiator. Keep your go-to patches in 32 favourites. Every Move Set remembers its
synth and patch, so changing songs brings back the right sound.

> **You need your own sample libraries.** No sounds are included. Without a library on the
> Move, SampleSynth is silent.

## Install

1. In the Schwung Manager's web page, install a custom module: paste
   `https://github.com/filliformes/samplesynth-move`, or upload `samplesynth-module.tar.gz`
   from the [latest release](https://github.com/filliformes/samplesynth-move/releases/latest).
2. Turn the Move off and on once.
3. Convert a library on your computer and copy it to the Move, as described below.

## How it works

SampleSynth plays multisampled instruments converted from Ableton Sampler presets (`.adg`).
A desktop tool, `tools/sfm_import.py`, reads each preset's zone map (key and velocity ranges,
root notes, loop points, envelope and filter settings), converts the WAVs to 16-bit, and
writes one folder that you copy to the Move:

```
/data/UserData/schwung/samplesynth/
  index.json  favourites.json
  library/<Synth>/<Category> - <Patch>/patch.sfz + WAVs
```

```bash
pip install numpy
python tools/sfm_import.py --src "<library root>" --out <out> --dry-run   # sizes per tier
python tools/sfm_import.py --src "<library root>" --out <out>             # convert (resumable)
bash scripts/push_library.sh <out> [Synth ...]                             # copy to the Move
```

Per-synth display names and tiers (`full` = every sampled note, `lite` = every 3rd note and at
most 2 velocity layers, about a third of the size) are set in [tools/import.json](tools/import.json).

It was designed around the Samples From Mars synth libraries, but works with any library
that ships Ableton Sampler presets. **No samples are included**: you supply your own
libraries, under their own licenses.

## Pages

| Page | Knobs |
|---|---|
| Patch | Synth, Patch, Cutoff, Resonance, Envelope, Attack, Release, Volume |
| Filters | Cutoff, Resonance, Drive, Filter Mode, HP Cutoff, HP Resonance, Env Amount, HP Mode |
| Envelopes | Attack, Decay, Sustain, Release, Flt Attack, Flt Decay, Flt Sustain, Flt Release |
| Arp | Arp, Mode, Rate, Octaves, Gate, Swing, Ratchet, Mutate |
| Mod | Press>Cutoff, Press>Reso, Press>Drive, Press>Volume, Press>Vibrato, Mod>Cutoff, Mod>Vibrato, Vib Rate |
| Play | Glide, Bend Range, Vel>Amp, Vel>Cutoff, Keytrack, Voices, Arp Oct Mode, Arp Velocity |
| Settings | MIDI Ch, Fav, Add Fav, Remove Fav, Fav Up, Fav Down, Rescan, Cache |

The filter models: clean LP, HP, BP, notch and peak; Moog, Prophet, OB-Xa, Polaris, Voyetra and
ARP ladders; Juno and 100M; SEM, OB, Wasp and Polivoks; TB-303, VCS3, Steiner, MS-20 (both
revisions) and Sherman; a low-pass gate, two bucket-brigade combs and a resonator. The sources are
in [docs/filter-research.md](docs/filter-research.md). Drive works inside each circuit.

SampleSynth limits its own processor use: with a heavy filter and many held notes, the oldest
notes stop first.

Pad pressure works out of the box (Press>Cutoff opens the filter by an octave); set Move's
pad pressure to poly aftertouch for per-pad control.

## Building

```bash
bash scripts/test.sh      # host-side self-test (Docker)
bash scripts/build.sh     # ARM64 cross-compile (Docker)
bash scripts/install.sh   # deploy to move.local
```

## License

MIT, see [LICENSE](LICENSE).
