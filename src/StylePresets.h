#pragma once

#include "Scale.h"

#include <juce_core/juce_core.h>

#include <array>
#include <vector>

namespace ihni
{
inline std::array<float, 16> flatWeights()
{
    std::array<float, 16> weights {};
    weights.fill (1.0f);
    return weights;
}

/**
 * A style preset: settings applied when the style is selected, plus the
 * musical character the generators use.
 *
 * Genre character lives in:
 *  - stepWeights: per-position (step % 16) rhythm emphasis multiplying density
 *  - gate/accent behaviour: how short and how punchy the notes are
 *  - pitch behaviour flags:
 *      approachChance   chromatic neighbour notes (the Acid 303 slide feel)
 *      octaveBounceChance  octave jumps on the off-beat (Bounce Techno)
 *      droneChance      root/fifth/octave only (Darkpsy, Zenonesque)
 *      buildRamp        density ramp across the pattern (Progressive builds)
 */
struct StylePreset
{
    const char* name = "Off";

    // Applied to the parameters when the style is selected:
    int root = 0;            // pitch class 0..11
    int scaleIndex = 0;      // index into getScaleList()
    int steps = 16;          // 8 / 16 / 32 / 64 (multiples of 4)
    int intensity = 1;       // 0 low, 1 medium, 2 high
    int suggestedBpm = 0;    // 0 = no tempo suggestion

    // Character used by Randomize / Evolve:
    float density = 0.42f;         // base probability of a note per step
    float gateShortChance = 0.25f; // probability of a staccato gate
    float gateShortMin = 0.40f;
    float gateShortMax = 0.65f;
    float gateLongMin = 0.80f;
    float gateLongMax = 1.00f;
    float accentStrength = 0.5f;   // 0 = flat, 1 = heavy beat accents
    int minPitch = 24;             // preferred range (grid is 24..60)
    int maxPitch = 60;
    float fifthChance = 0.10f;     // polyphonic fifth on inner beats
    float octaveLeapChance = 0.15f;
    std::array<float, 16> stepWeights = flatWeights();
    float approachChance = 0.0f;
    float octaveBounceChance = 0.0f;
    float droneChance = 0.0f;
    float buildRamp = 0.0f;
};

/** Style list. Index 0 is always "Off" (neutral, intensity-based behaviour). */
inline const std::vector<StylePreset>& getStyleList()
{
    static const std::vector<StylePreset> styles = {
        // Off — neutral: beat-emphasis weights, everything else flat. This row
        // only holds index 0 for the dropdown: findStyleByIndex() returns
        // nullptr for it and the generators use their own neutral values, which
        // the numbers here mirror (density follows Strength, 0.42 is Medium;
        // the short gates fall on off-beats only).
        { "Off", 0, 0, 16, 1, 0,
          0.42f, 0.35f, 0.40f, 0.65f, 0.85f, 1.00f, 0.50f, 24, 60, 0.15f, 0.15f,
          { 1.59f, 0.8f, 0.8f, 0.8f, 1.59f, 0.8f, 0.8f, 0.8f,
            1.59f, 0.8f, 0.8f, 0.8f, 1.59f, 0.8f, 0.8f, 0.8f },
          0.0f, 0.0f, 0.0f, 0.0f },

        // Acid — continuous 16th runs, staccato, hard accents, chromatic
        // approach notes and octave jumps: the 303 line.
        { "Acid", 0, 0, 16, 2, 132,
          0.58f, 0.55f, 0.30f, 0.55f, 0.85f, 1.00f, 0.80f, 24, 43, 0.00f, 0.25f,
          { 1.15f, 0.85f, 1.05f, 0.95f, 1.15f, 0.85f, 1.05f, 1.00f,
            1.15f, 0.85f, 1.05f, 0.95f, 1.15f, 0.90f, 1.10f, 1.00f },
          0.35f, 0.00f, 0.00f, 0.00f },

        // Bounce Techno — octave bounce on the off-beat, syncopated stabs.
        { "Bounce Techno", 0, 0, 16, 1, 140,
          0.52f, 0.35f, 0.45f, 0.65f, 0.80f, 1.00f, 0.70f, 24, 48, 0.05f, 0.15f,
          { 1.00f, 1.25f, 0.90f, 1.15f, 1.00f, 1.25f, 0.90f, 1.15f,
            1.00f, 1.25f, 0.90f, 1.15f, 1.00f, 1.20f, 1.05f, 1.10f },
          0.05f, 0.50f, 0.00f, 0.00f },

        // Techno — hypnotic minimal motif, Phrygian colour, straight drive
        // with breathing gaps.
        { "Techno", 2, 3, 16, 1, 135,
          0.45f, 0.30f, 0.40f, 0.60f, 0.80f, 1.00f, 0.60f, 24, 48, 0.03f, 0.15f,
          { 1.10f, 0.75f, 0.95f, 0.85f, 1.10f, 0.75f, 1.00f, 1.15f,
            1.10f, 0.75f, 0.95f, 0.85f, 1.10f, 0.80f, 1.00f, 0.90f },
          0.10f, 0.00f, 0.15f, 0.00f },

        // Forest Psy — rolling continuous 16ths, harmonic minor bite,
        // galloping accents.
        { "Forest Psy", 2, 1, 16, 2, 145,
          0.68f, 0.40f, 0.40f, 0.60f, 0.80f, 1.00f, 0.55f, 24, 43, 0.00f, 0.15f,
          { 1.25f, 0.95f, 1.15f, 1.00f, 1.25f, 0.95f, 1.15f, 1.05f,
            1.25f, 0.95f, 1.15f, 1.00f, 1.25f, 1.00f, 1.20f, 1.05f },
          0.05f, 0.00f, 0.10f, 0.00f },

        // Progressive Psy — 32-step journey, density builds across the
        // pattern, melodic intervals, airy.
        { "Progressive Psy", 5, 2, 32, 1, 142,
          0.50f, 0.20f, 0.45f, 0.70f, 0.80f, 1.00f, 0.45f, 24, 48, 0.12f, 0.20f,
          { 1.05f, 0.90f, 1.00f, 0.95f, 1.05f, 0.90f, 1.00f, 1.00f,
            1.05f, 0.90f, 1.00f, 0.95f, 1.05f, 0.95f, 1.05f, 1.00f },
          0.10f, 0.00f, 0.05f, 0.50f },

        // Darkpsy — relentless dense 16ths, very low and dark, mostly
        // root/fifth/octave.
        { "Darkpsy", 9, 3, 32, 2, 150,
          0.66f, 0.30f, 0.40f, 0.60f, 0.80f, 1.00f, 0.65f, 24, 40, 0.00f, 0.30f,
          { 1.30f, 1.00f, 1.20f, 1.05f, 1.30f, 1.00f, 1.20f, 1.05f,
            1.30f, 1.00f, 1.20f, 1.05f, 1.30f, 1.05f, 1.25f, 1.10f },
          0.00f, 0.00f, 0.70f, 0.15f },

        // Psytech — techy off-beat stabs mixed with rolling passages.
        { "Psytech", 7, 0, 16, 1, 138,
          0.55f, 0.40f, 0.40f, 0.60f, 0.80f, 1.00f, 0.60f, 24, 45, 0.06f, 0.15f,
          { 1.00f, 1.20f, 0.85f, 1.10f, 1.00f, 1.20f, 0.85f, 1.10f,
            1.00f, 1.20f, 0.85f, 1.10f, 1.00f, 1.15f, 1.00f, 1.15f },
          0.15f, 0.10f, 0.10f, 0.00f },

        // Zenonesque — downtempo, sparse, long breathing gates, dub-style
        // ghost notes and chord-like fifths.
        { "Zenonesque", 4, 0, 16, 0, 85,
          0.34f, 0.08f, 0.50f, 0.75f, 0.85f, 1.00f, 0.30f, 24, 43, 0.18f, 0.08f,
          { 1.10f, 0.55f, 0.85f, 0.50f, 0.95f, 0.55f, 1.00f, 0.65f,
            1.10f, 0.55f, 0.80f, 0.50f, 0.95f, 0.60f, 0.90f, 0.70f },
          0.00f, 0.00f, 0.15f, 0.00f },
    };

    return styles;
}

inline int getStyleCount()
{
    return static_cast<int> (getStyleList().size());
}

inline int clampStyleIndex (int styleIndex)
{
    return juce::jlimit (0, getStyleCount() - 1, styleIndex);
}

/** Display names for the Style dropdown (index 0 = "Off"). */
inline juce::StringArray getStyleNames()
{
    juce::StringArray names;
    for (const auto& style : getStyleList())
        names.add (style.name);
    return names;
}

/** nullptr for index 0 ("Off") — generators then use intensity-based defaults. */
inline const StylePreset* findStyleByIndex (int styleIndex)
{
    const int index = clampStyleIndex (styleIndex);
    if (index <= 0)
        return nullptr;

    return &getStyleList()[static_cast<size_t> (index)];
}
} // namespace ihni