#pragma once

#include "Scale.h"

#include <juce_core/juce_core.h>

#include <vector>

namespace ihni
{
/**
 * A style preset: settings applied when the style is selected, plus the
 * musical character the generators use (density, gates, accents, range).
 */
struct StylePreset
{
    const char* name = "Off";

    // Applied to the parameters when the style is selected:
    int root = 0;            // pitch class 0..11
    int scaleIndex = 0;      // index into getScaleList()
    int steps = 16;          // 8 / 16 / 32 / 64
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
};

/** Style list. Index 0 is always "Off" (neutral, intensity-based behaviour). */
inline const std::vector<StylePreset>& getStyleList()
{
    static const std::vector<StylePreset> styles = {
        // Off
        { "Off" },

        // Acid — staccato 303-ish lines, tight low range, strong accents.
        { "Acid", 0, 0, 16, 2, 132,
          0.55f, 0.55f, 0.35f, 0.60f, 0.85f, 1.00f, 0.80f, 24, 43, 0.00f, 0.25f },

        // Bounce Techno — busy, driving, medium gates.
        { "Bounce Techno", 0, 0, 16, 1, 140,
          0.60f, 0.35f, 0.45f, 0.65f, 0.80f, 1.00f, 0.70f, 24, 48, 0.08f, 0.15f },

        // Techno —Phrygian colour, medium density.
        { "Techno", 2, 3, 16, 1, 135,
          0.45f, 0.30f, 0.40f, 0.60f, 0.80f, 1.00f, 0.60f, 24, 48, 0.05f, 0.15f },

        // Forest Psy — rolling 16ths, harmonic minor bite, dense.
        { "Forest Psy", 2, 1, 16, 2, 145,
          0.65f, 0.45f, 0.40f, 0.60f, 0.80f, 1.00f, 0.50f, 24, 43, 0.00f, 0.15f },

        // Progressive Psy — longer 32-step journey, melodic, airy.
        { "Progressive Psy", 5, 2, 32, 1, 142,
          0.50f, 0.25f, 0.45f, 0.70f, 0.80f, 1.00f, 0.45f, 24, 48, 0.12f, 0.20f },

        // Darkpsy — dark low range, phrygian, relentless.
        { "Darkpsy", 9, 3, 32, 2, 150,
          0.62f, 0.35f, 0.40f, 0.60f, 0.80f, 1.00f, 0.65f, 24, 40, 0.00f, 0.30f },

        // Psytech — techy off-beats, medium drive.
        { "Psytech", 7, 0, 16, 1, 138,
          0.55f, 0.40f, 0.40f, 0.60f, 0.80f, 1.00f, 0.60f, 24, 45, 0.06f, 0.15f },

        // Zenonesque — downtempo, sparse, long breathing gates.
        { "Zenonesque", 4, 0, 16, 0, 85,
          0.32f, 0.10f, 0.50f, 0.75f, 0.85f, 1.00f, 0.30f, 24, 43, 0.15f, 0.10f },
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