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

The pattern is locked to Live's song position: steps are counted from the
start of the song, so the same step plays at the same place wherever playback
starts, loops or jumps to.

## Build

Requires: CMake ≥ 3.22, Visual Studio Build Tools 2022 (MSVC), Git.

JUCE is not part of the repository — fetch it once (CMake stops with this
command if it is missing):

```powershell
git clone --depth 1 --branch 9.0.7 --single-branch https://github.com/juce-framework/JUCE.git third_party/JUCE
```

Then build:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

The VST3 lands in `build/IHaveNoIdeas_artefacts/Release/VST3/I Have No Ideas.vst3`.
Copy it to `C:\Program Files\Common Files\VST3` (needs admin) and rescan plugins in
Live: *Preferences → Plug-ins → Rescan*. The MSVC runtime is linked statically,
so the target machine needs no Visual C++ redistributable.

A Standalone executable is built alongside for quick UI/logic testing. It has
no transport of its own, so there the pattern simply loops at 120 BPM.

## Milestones

- [x] **M0** — Scaffold: JUCE project, VST3 build, transport-synced pattern engine,
      step-grid editor, JSON state save/load
- [x] **M1 (partial)** — Step-count control (dropdown, 8–64 in steps of 4); per-note
      velocity/gate editing still open
- [x] **M2 (partial)** — Drag painting (stroke adds/removes), hover highlight,
      undo (48 steps); velocity/gate lanes still open
- [x] **M3** — 🎲 Randomize + 🧬 Evolve buttons, Root/Scale/Strength dropdowns,
      story arc (every third evolution the first beat comes back in another
      place), undo for everything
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
- **Toolbar row 2:** Style · Root · Scale · Strength (mutation intensity; with
  Style "Off" also the note density) · Steps (8–64 in steps of 4; any other
  length the host sets is shown as it is) · Oct (visible piano-roll octaves)
- **FX row:** Swing · Gate · Vel · Rndm (humanize) · Prob · Oct knobs + Lo/Hi
  pitch-range dropdowns — all applied at trigger time, none destructive,
  all visible as parameters in Live (automatable)
- **Piano roll:** left-click/drag paints notes (a stroke adds or removes depending
  on the first cell), right-click clears the whole pitch row, the hovered cell is
  highlighted, rows outside the selected scale are tinted.
  **Mouse wheel** scrolls the pitch window through the full range (C-1…G9),
  **Shift+wheel** scrolls horizontally when the pattern is wider than the view
  (steps keep a minimum width; while playing the view follows the playhead,
  except while you paint and for about 5 s after you scroll sideways or click
  in the grid)
- **Status strip:** transport state, current step, active style + suggested tempo, hints
- **Presets:** Save proposes the next free "Pattern N" and asks before it
  replaces a preset, Del asks before it deletes the preset shown in the box.
  Loading a preset replaces pattern + all settings and is one undo step; a
  file that cannot be read changes nothing.

### Growing the pattern

- **Randomize / Evolve** change the current pattern in place. Evolve does not
  fill the pattern up, however often you press it: it adds notes only up to
  about twice what Randomize would put there, and the first beat only comes
  back while there is room for it. A pattern you drew denser than that keeps
  its number of notes: Evolve then moves, exchanges and varies notes, but
  neither thins the pattern out nor adds to it.
- **Random+** grows the pattern by one beat (4 steps) and fills the *new* beat
  with fresh random material — what you drew stays untouched.
- **Progress** grows the pattern by one beat and *develops* the music: the last
  beat continues into the new one with mutations, so pressing it repeatedly grows
  an evolving, longer sequence (up to 64 steps).
- Changing **Steps** keeps the music: the old pattern is tiled into the new
  length (16→32 repeats it, 32→16 keeps the first half). Length changes in a
  row count as one edit, so 16→8→16 gives the original back. Everything is
  undoable.

### Effects in detail

| Control | Range | What it does |
|---|---|---|
| Swing | 0–60 % | odd 16th steps fire late (shuffle feel) — 60 % delays them by 0.3 of a step; sample-accurate at any buffer size |
| Gate | 10–150 % | multiplies every note's gate length (clamped at full length); a note lasts gate × step, also across buffer boundaries, but never past the start of the next step: a full-length note ends exactly there, its note-off just before the next note-on. With swing the next step is more or less than one step away (at 60 %: 1.3 steps before a delayed 16th, 0.7 steps after it) |
| Vel | 0–150 % | velocity scale (0 % is the softest velocity, not a mute) |
| Rndm | 0–100 % | random velocity deviation per note (humanize), up to ±25 % of the full range |
| Prob | 0–100 % | per-step play probability (probabilistic sequencing) |
| Oct | -2…+2 | global octave shift |
| Lo / Hi | Off…E2 / Off…C4 | pitch range filter — notes outside are skipped (off while Lo is above Hi) |

## Style presets

Selecting a style — in the editor or from the host — applies its
root/scale/length/strength as one undoable edit (your notes stay, tiled into
the style's length) and gives Randomize/Evolve/Random+/Progress their genre
character:

| Style | Character |
|---|---|
| Acid | busy 16th lines, staccato, hard accents, **chromatic notes next to the root** (303 slide feel), octave jumps (suggest 132 BPM) |
| Bounce Techno | **octave bounce on the off-beat**, syncopated stabs (140) |
| Techno | hypnotic minimal motif, Phrygian colour, straight drive with gaps (135) |
| Forest Psy | **rolling, dense 16ths**, harmonic minor, galloping accents (145) |
| Progressive Psy | 32-step **density build** across the pattern, melodic, airy (142) |
| Darkpsy | relentless dense 16ths, very low & dark, mostly root and fifth (150) |
| Psytech | techy off-beat stabs mixed with rolling passages (138) |
| Zenonesque | sparse downtempo, long breathing gates, gentle accents, now and then a fifth on top (85) |

## Layout

```
CMakeLists.txt        build config (juce_add_plugin) + tests (CTest)
src/Pattern.h         pattern model + JSON serialization
src/Scale.h           scale definitions (root/scale model for generation)
src/StylePresets.h    style table (settings + generator character per style)
src/Generator.h       randomize + evolve algorithms (header-only)
src/PluginProcessor.h/.cpp   sequencer engine (transport sync, note scheduling,
                             generation, undo history, user presets)
src/PluginEditor.h/.cpp      piano-roll grid UI + toolbar
tools/GenTest/        headless generator test (invariants over many seeded runs)
tools/FxTest/         headless engine + state + preset + editor test (fake
                      playhead, asserts the MIDI output; no window is opened)
tools/Vst3LoadTest/   diagnostic VST3 host (load test)
.github/workflows/    CI: Windows build + tests
LICENSE               GNU AGPL v3
third_party/JUCE/     JUCE 9.0.7 (not committed; clone it with the command under Build)
```

Run the tests — they are built together with the plugin (switch them off with
`-DIHNI_BUILD_TESTS=OFF`):

```powershell
ctest --test-dir build -C Release --output-on-failure
```

That runs GenTest, FxTest and Vst3LoadTest (which loads the VST3 that was just
built). FxTest keeps its presets in a temporary folder; your own presets are
not touched. Each tool is also a project of its own, e.g. to load an installed
plugin:

```powershell
cmake -S tools\Vst3LoadTest -B build\tooltest -A x64
cmake --build build\tooltest --config Release
build\tooltest\Release\Vst3LoadTest.exe "C:\Program Files\Common Files\VST3\I Have No Ideas.vst3"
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