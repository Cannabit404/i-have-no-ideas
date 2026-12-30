# I Have No Ideas

**A generative MIDI sequencer plugin for Ableton Live by Cannabit.**

The plugin has no ideas — so it grows them for you. Draw patterns in its piano roll,
roll the dice for fresh sequences, or let it *evolve* the current pattern slightly
with every pass so the music tells a story.

- **Format:** VST3 MIDI effect (place on a MIDI track, before your synth)
- **Host:** Ableton Live 12 / 13 (beta), Windows (AU for macOS later)
- **Stack:** C++20, JUCE 9.0.7 (`third_party/JUCE`, shallow clone), CMake

## Build

Requires: CMake ≥ 3.22, Visual Studio Build Tools 2022 (MSVC), Git.

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

The VST3 lands in `build/IHaveNoIdeas_artefacts/Release/VST3/I Have No Ideas.vst3`.
Copy it to `C:\Program Files\Common Files\VST3` (needs admin) and rescan plugins in
Live: *Preferences → Plug-ins → Rescan*.

A Standalone executable is built alongside for quick UI/logic testing.

## Milestones

- [x] **M0** — Scaffold: JUCE project, VST3 build, transport-synced pattern engine,
      step-grid editor, JSON state save/load
- [ ] **M1** — Pattern engine polish: step count control, per-note velocity/gate editing
- [ ] **M2** — Full piano-roll editor (drag painting, accent/gate lanes, undo)
- [ ] **M3** — 🎲 Randomize + 🧬 Evolve buttons, mutation intensity, story arc
- [ ] **M4** — Style presets: Acid, Bounce Techno, Techno, Forest Psy, Progressive Psy,
      Darkpsy, Psytech, Zenonesque (+ root/scale selection, tempo suggestions)
- [ ] **M5** — Effects strip: swing, gate, velocity accents, probability, octave, range filter
- [ ] **M6** — Preset save/load, custom presets, polish

## Layout

```
CMakeLists.txt        build config (juce_add_plugin)
src/Pattern.h         pattern model + JSON serialization
src/PluginProcessor.h/.cpp   sequencer engine (transport sync, note scheduling)
src/PluginEditor.h/.cpp      piano-roll grid UI
third_party/JUCE/     JUCE 9.0.7 (not committed; re-clone with the command below)
```

Re-create JUCE if missing:

```powershell
git clone --depth 1 --branch 9.0.7 --single-branch https://github.com/juce-framework/JUCE.git third_party/JUCE
```