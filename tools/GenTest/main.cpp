#include "Generator.h"
#include "Pattern.h"
#include "Scale.h"
#include "StylePresets.h"

#include <juce_core/juce_core.h>

#include <cstdio>

namespace
{
int failures = 0;

void fail (const char* what, const ihni::GenerateOptions& opts, int steps)
{
    std::printf ("FAIL: %s (root=%d scale=%d intensity=%d style=%s steps=%d)\n",
                 what, opts.root, opts.scaleIndex, opts.intensity,
                 opts.style != nullptr ? opts.style->name : "Off", steps);
    ++failures;
}

void checkPattern (const ihni::Pattern& p, const ihni::GenerateOptions& opts,
                   int minPitch, int maxPitch, const char* where)
{
    if (p.countNotes() < 4)
        fail (where, opts, p.getNumSteps());

    for (int step = 0; step < p.getNumSteps(); ++step)
        for (const auto& note : p.getNotesForStep (step))
        {
            if (note.pitch < minPitch || note.pitch > maxPitch)
                fail (where, opts, p.getNumSteps());
            if (note.velocity < 0.0f || note.velocity > 1.0f)
                fail (where, opts, p.getNumSteps());
            if (note.gate <= 0.0f || note.gate > 1.0f)
                fail (where, opts, p.getNumSteps());
        }
}
} // namespace

int main ()
{
    juce::Random rng;

    // 1) Neutral generation (no style): all roots x scales x intensities x lengths.
    for (int root = 0; root < 12; ++root)
        for (int scale = 0; scale < ihni::getScaleCount(); ++scale)
            for (int intensity = 0; intensity <= 2; ++intensity)
                for (const int steps : { 8, 16, 32, 64 })
                {
                    ihni::GenerateOptions opts { root, scale, intensity, 0, nullptr };

                    ihni::Pattern p;
                    p.prepare (steps);

                    ihni::randomizePattern (p, rng, opts);
                    checkPattern (p, opts, 24, 60, "randomize");

                    for (int gen = 0; gen < 12; ++gen)
                    {
                        opts.generation = gen;
                        ihni::evolvePattern (p, rng, opts);
                        checkPattern (p, opts, 24, 60, "evolve");
                    }

                    const auto json = p.toJson();
                    ihni::Pattern restored;
                    if (! restored.fromJson (json)
                        || restored.getNumSteps() != p.getNumSteps()
                        || restored.countNotes() != p.countNotes())
                        fail ("json round trip", opts, steps);
                }

    // 2) Styled generation: every style preset, in its own range and length.
    const auto& styles = ihni::getStyleList();

    for (int styleIndex = 1; styleIndex < static_cast<int> (styles.size()); ++styleIndex)
    {
        const auto& preset = styles[static_cast<size_t> (styleIndex)];

        ihni::GenerateOptions opts { preset.root, preset.scaleIndex, preset.intensity, 0, &preset };

        ihni::Pattern p;
        p.prepare (preset.steps);

        ihni::randomizePattern (p, rng, opts);

        const int rangeMin = juce::jmax (24, preset.minPitch);
        const int rangeMax = juce::jmin (60, preset.maxPitch);

        checkPattern (p, opts, rangeMin, rangeMax, "styled randomize");

        for (int gen = 0; gen < 8; ++gen)
        {
            opts.generation = gen;
            ihni::evolvePattern (p, rng, opts);
            checkPattern (p, opts, rangeMin, rangeMax, "styled evolve");
        }

        const auto json = p.toJson();
        ihni::Pattern restored;
        if (! restored.fromJson (json)
            || restored.getNumSteps() != p.getNumSteps()
            || restored.countNotes() != p.countNotes())
            fail ("styled json round trip", opts, preset.steps);
    }

    // 3) Pattern resize with wrapping + extend.
    {
        ihni::Pattern t;
        t.prepare (8);
        t.addNote (0, 36);
        t.addNote (7, 43);

        t.resizeAndWrap (16);
        if (t.getNumSteps() != 16 || t.countNotes() != 4
            || t.getNotesForStep (0).empty() || t.getNotesForStep (8).empty()
            || t.getNotesForStep (7).empty() || t.getNotesForStep (15).empty())
        {
            std::printf ("FAIL: resizeAndWrap 8->16 tiling\n");
            ++failures;
        }

        t.resizeAndWrap (8);
        if (t.getNumSteps() != 8 || t.countNotes() != 2)
        {
            std::printf ("FAIL: resizeAndWrap 16->8 truncation\n");
            ++failures;
        }

        t.extend (12);
        if (t.getNumSteps() != 12 || t.countNotes() != 2
            || ! t.getNotesForStep (11).empty())
        {
            std::printf ("FAIL: extend leaves new steps empty\n");
            ++failures;
        }
    }

    if (failures == 0)
        std::printf ("GEN TEST OK\n");
    else
        std::printf ("GEN TEST FAILED: %d\n", failures);

    return failures == 0 ? 0 : 1;
}