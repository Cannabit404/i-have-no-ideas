# I Have No Ideas

**A generative MIDI sequencer plugin for Ableton Live by Cannabit.**

The plugin has no ideas — so it grows them for you. Draw patterns in its piano roll,
roll the dice for fresh sequences, or let it *evolve* the current pattern slightly
with every pass so the music tells a story.

- **Format:** VST3 **instrument** with a MIDI output bus + built-in preview synth
- **Host:** Ableton Live 12 / 13 (beta), Windows (AU for macOS later)
- **Stack:** C++20, JUCE 9.0.7 (`third_party/JUCE`, shallow clone), CMake

> **Why an instrument and not a MIDI effect?** Ableton Live does not accept
> third-party VST3 MIDI effects on MIDI tracks (the pre-instrument slot is
> reserved for native and Max for Live devices). Instruments, however, load
> fine — and their MIDI output bus can be routed to other tracks.

## Using it in Ableton Live

**Option A — built-in preview synth (zero setup):**
Drop "I Have No Ideas" on a MIDI track. It plays its pattern through its own
preview synth. Use the `Preview Synth`, `Preview Level` and `Preview Cutoff`
parameters in the device panel.

**Option B — drive your own synths (two-track routing, the Live way):**
1. Track 1 (MIDI): load "I Have No Ideas". Set **Monitor: In**.
2. Track 2 (MIDI): load your synth (Operator, Wavetable, a 303 VST…).
3. On Track 2, expand the I/O section and set **MIDI From → "I Have No Ideas"**
   (the plugin's MIDI output, not the track itself).
4. Press play — Track 2's synth now plays the plugin's pattern.
   Live merges all channels to channel 1 when routing internally.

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