# SampleSynth

Simplex multisample synth for [Ableton Move](https://www.ableton.com/move/), built for the
[Schwung](https://github.com/charlesvestal/schwung) framework. Part of the open-source
lutherie banner **Filliformes**.

Pick a **synth**, pick a **patch**, play. Shape it with an ADSR, a 16-mode filter and a
built-in arpeggiator. Keep your go-to patches in 32 favourites. Every Move Set remembers its
synth and patch, so changing songs brings back the right sound.

> **Status: in development (v0.1.0 scaffold).** The parameter pages work; the sample engine,
> filter, arp and library importer are being built. See [design-spec.md](design-spec.md).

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
| Patch | Synth, Patch, Fav, Add Fav, Octave, Cutoff, Release, Volume |
| Sound | Attack, Decay, Sustain, Release, Mode, Cutoff, Reso, Volume |
| Arp | Arp, Mode, Rate, Octaves, Gate, Swing, Pattern, Mutate |
| Settings | MIDI Ch, Voices, Glide, Bend Range, Vel>Amp, Defaults, Cache, Fav Edit |

## Building

```bash
bash scripts/test.sh      # host-side self-test (Docker)
bash scripts/build.sh     # ARM64 cross-compile (Docker)
bash scripts/install.sh   # deploy to move.local
```

## License

MIT, see [LICENSE](LICENSE).
