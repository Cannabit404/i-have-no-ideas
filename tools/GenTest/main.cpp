#include "Generator.h"
#include "Pattern.h"
#include "Scale.h"

#include <juce_core/juce_core.h>

#include <cstdio>

namespace
{
int failures = 0;

void fail (const char* what, int root, int scale, int intensity, int steps)
{
    std::printf ("FAIL: %s (root=%d scale=%d intensity=%d steps=%d)\n",
                 what, root, scale, intensity, steps);
    ++failures;
}

void checkPattern (const ihni::Pattern& p, const ihni::GenerateOptions& opts, const char* where)
{
    const size_t count = p.countNotes();

    if (count < 4)
        fail (where, opts.root, opts.scaleIndex, opts.intensity, p.getNumSteps());

    for (int step = 0; step < p.getNumSteps(); ++step)
        for (const auto& note : p.getNotesForStep (step))
        {
            if (note.pitch < 24 || note.pitch > 60)
                fail (where, opts.root, opts.scaleIndex, opts.intensity, p.getNumSteps());
            if (note.velocity < 0.0f || note.velocity > 1.0f)
                fail (where, opts.root, opts.scaleIndex, opts.intensity, p.getNumSteps());
            if (note.gate <= 0.0f || note.gate > 1.0f)
                fail (where, opts.root, opts.scaleIndex, opts.intensity, p.getNumSteps());
        }
}
} // namespace

int main ()
{
    juce::Random rng;

    for (int root = 0; root < 12; ++root)
        for (int scale = 0; scale < ihni::getScaleCount(); ++scale)
            for (int intensity = 0; intensity <= 2; ++intensity)
                for (const int steps : { 8, 16, 32, 64 })
                {
                    ihni::GenerateOptions opts { root, scale, intensity, 0 };

                    ihni::Pattern p;
                    p.prepare (steps);

                    ihni::randomizePattern (p, rng, opts);
                    checkPattern (p, opts, "randomize");

                    for (int gen = 0; gen < 12; ++gen)
                    {
                        opts.generation = gen;
                        ihni::evolvePattern (p, rng, opts);
                        checkPattern (p, opts, "evolve");
                    }

                    // JSON round trip must preserve everything.
                    const auto json = p.toJson();
                    ihni::Pattern restored;
                    if (! restored.fromJson (json)
                        || restored.getNumSteps() != p.getNumSteps()
                        || restored.countNotes() != p.countNotes())
                        fail ("json round trip", root, scale, intensity, steps);
                }

    if (failures == 0)
        std::printf ("GEN TEST OK\n");
    else
        std::printf ("GEN TEST FAILED: %d\n", failures);

    return failures == 0 ? 0 : 1;
}