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
1. Track 1 (MIDI): load "I Have No Ideas". Set **Monitor: In** and turn the
   plugin's **Preview toggle OFF** (so only your synth is heard).
2. Track 2 (MIDI): load your synth (Serum, Operator, Wavetable, a 303 VST…).
3. On Track 2, expand the I/O section and set **MIDI From → "I Have No Ideas"**
   (the plugin's MIDI output, not the track itself).
4. Press play — Track 2's synth now plays the plugin's pattern.
   Live merges all channels to channel 1 when routing internally, so Serum's
   default MIDI setting just works. Keyboard notes played on Track 1 pass
   through to your synth as well.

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
- [x] **M1 (partial)** — Step-count control (8/16/32/64 dropdown); per-note
      velocity/gate editing still open
- [x] **M2 (partial)** — Drag painting (stroke adds/removes), hover highlight,
      undo (48 steps); velocity/gate lanes still open
- [x] **M3** — 🎲 Randomize + 🧬 Evolve buttons, Root/Scale/Strength dropdowns,
      story arc (bar callbacks every third evolution), undo for everything
- [x] **M4** — Style presets: Acid, Bounce Techno, Techno, Forest Psy, Progressive Psy,
      Darkpsy, Psytech, Zenonesque (Style dropdown applies root/scale/length/strength
      + tempo suggestion; generators use per-style density, gates, accents, range)
- [x] **M5** — Effects strip: swing, gate macro, velocity amount, humanize,
      probability, octave shift, pitch range filter (all real-time, non-destructive,
      automatable parameters + FX row in the editor)
- [x] **M6** — User presets: save/load/delete full state (pattern + settings + FX)
      as JSON files in `%APPDATA%/Cannabit/I Have No Ideas/Presets`, inline save
      panel, Ctrl+Z undo, tooltips, polish

## Editor

Resizable window (880×440 … 1920×1200, corner resizer or host resize):

- **Toolbar row 1:** Randomize · Random+ · Evolve · Progress · Undo · Clear ·
  preset combo + Save/Del · Preview toggle
- **Toolbar row 2:** Style · Root · Scale · Strength (mutation intensity) ·
  Steps (8–64, every bar) · Oct (visible piano-roll octaves)
- **FX row:** Swing · Gate · Vel · Rndm (humanize) · Prob · Oct knobs + Lo/Hi
  pitch-range dropdowns — all applied at trigger time, none destructive,
  all visible as parameters in Live (automatable)
- **Piano roll:** left-click/drag paints notes (a stroke adds or removes depending
  on the first cell), right-click clears the whole pitch row, the hovered cell is
  highlighted, rows outside the selected scale are tinted.
  **Mouse wheel** scrolls the pitch window through the full range (C-1…G9),
  **Shift+wheel** scrolls horizontally when the pattern is wider than the view
  (steps keep a minimum width; the view follows the playhead)
- **Status strip:** transport state, current step, active style + suggested tempo, hints

### Growing the pattern

- **Randomize / Evolve** change the current pattern in place.
- **Random+** grows the pattern by one bar (4 steps) and fills the *new* bar
  with fresh random material — what you drew stays untouched.
- **Progress** grows the pattern by one bar and *develops* the music: the last
  bar continues into the new one with mutations, so pressing it repeatedly grows
  an evolving, longer sequence (up to 64 steps).
- Changing **Steps** keeps the music: the old pattern is tiled into the new
  length (16→32 repeats it, 32→16 keeps the first half). Everything is undoable.

### Effects in detail

| Control | Range | What it does |
|---|---|---|
| Swing | 0–60 % | odd 16th steps fire late (shuffle feel); notes crossing a block boundary are deferred, never smeared |
| Gate | 10–150 % | multiplies every note's gate length (clamped at full step) |
| Vel | 0–150 % | velocity scale |
| Rndm | 0–100 % | random velocity deviation per note (humanize) |
| Prob | 0–100 % | per-step play probability (probabilistic sequencing) |
| Oct | -2…+2 | global octave shift |
| Lo / Hi | Off…E2 / Off…C4 | pitch range filter — notes outside are skipped |

## Style presets

Selecting a style applies its root/scale/length/strength (undoable) and gives
Randomize/Evolve/Random+/Progress their genre character:

| Style | Character |
|---|---|
| Acid | continuous 16th runs, staccato, hard accents, **chromatic approach notes** (303 slide feel), octave jumps (suggest 132 BPM) |
| Bounce Techno | **octave bounce on the off-beat**, syncopated stabs (140) |
| Techno | hypnotic minimal motif, Phrygian colour, straight drive with gaps (135) |
| Forest Psy | **rolling continuous 16ths**, harmonic minor, galloping accents (145) |
| Progressive Psy | 32-step **density build** across the pattern, melodic, airy (142) |
| Darkpsy | relentless dense 16ths, very low & dark, root/fifth/octave only (150) |
| Psytech | techy off-beat stabs mixed with rolling passages (138) |
| Zenonesque | sparse downtempo, long breathing gates, dub-style ghost notes, chord-like fifths (85) |

## Layout

```
CMakeLists.txt        build config (juce_add_plugin)
src/Pattern.h         pattern model + JSON serialization
src/Scale.h           scale definitions (root/scale model for generation)
src/Generator.h       randomize + evolve algorithms (header-only)
src/PluginProcessor.h/.cpp   sequencer engine (transport sync, note scheduling,
                             generation, undo history)
src/PluginEditor.h/.cpp      piano-roll grid UI + toolbar
tools/Vst3LoadTest/   diagnostic VST3 host (load test)
tools/GenTest/        headless generator sanity test
tools/FxTest/         headless engine test (fake playhead, asserts FX math)
third_party/JUCE/     JUCE 9.0.7 (not committed; re-clone with the command below)
```

Re-create JUCE if missing:

```powershell
git clone --depth 1 --branch 9.0.7 --single-branch https://github.com/juce-framework/JUCE.git third_party/JUCE
```

Run the tests:

```powershell
cmake -S tools\GenTest -B build\gentest -A x64
cmake --build build\gentest --config Release
build\gentest\Release\GenTest.exe        # generator sanity check

cmake -S tools\FxTest -B build\fxtest -A x64
cmake --build build\fxtest --config Release
build\fxtest\Release\FxTest.exe          # engine + effects test

build\tooltest\Release\Vst3LoadTest.exe "build\IHaveNoIdeas_artefacts\Release\VST3\I Have No Ideas.vst3"
```

## License

"I Have No Ideas" — Copyright (c) 2026 Cannabit

This plug-in is free software: you can redistribute it and/or modify it under
the terms of the GNU Affero General Public License version 3 as published by
the Free Software Foundation. See the LICENSE file for the full text.

Built with JUCE. JUCE is dual-licensed (AGPLv3 or a commercial licence) — see
https://juce.com/legal/juce-9-licence/. Any use of this plug-in source with
JUCE requires complying with one of those terms; this project uses the AGPLv3
option.