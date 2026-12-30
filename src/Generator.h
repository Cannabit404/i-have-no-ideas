#pragma once

#include "Pattern.h"
#include "Scale.h"
#include "StylePresets.h"

#include <juce_core/juce_core.h>

#include <algorithm>
#include <vector>

namespace ihni
{
/** Everything the generators need to know about the current musical context. */
struct GenerateOptions
{
    int root = 0;         // 0..11, root note pitch class
    int scaleIndex = 0;   // index into getScaleList()
    int intensity = 1;    // 0 = low, 1 = medium, 2 = high
    int generation = 0;   // evolutions so far — drives the story arc
    const StylePreset* style = nullptr; // nullptr = neutral, intensity-based
};

/** Note-per-step density used by the randomizer. */
inline float getDensityForIntensity (int intensity)
{
    switch (intensity)
    {
        case 0:  return 0.30f;
        case 2:  return 0.55f;
        default: return 0.42f;
    }
}

/** All pitches within [minPitch, maxPitch] that belong to the scale. */
inline std::vector<int> buildPitchPool (int root, int scaleIndex, int minPitch, int maxPitch)
{
    std::vector<int> pool;

    for (int pitch = minPitch; pitch <= maxPitch; ++pitch)
        if (isPitchInScale (pitch, root, scaleIndex))
            pool.push_back (pitch);

    return pool;
}

/** Pitch pool used by both generators: scale notes in the requested range,
 *  with a chromatic fallback so the generators never run empty. */
inline std::vector<int> getGeneratorPool (int root, int scaleIndex, int minPitch, int maxPitch)
{
    auto pool = buildPitchPool (root, scaleIndex, minPitch, maxPitch);
    if (pool.empty())
        pool = buildPitchPool (0, 6, 24, 60); // chromatic fallback
    return pool;
}

/** Preferred pitch range for generation: the style's range, clipped to the grid. */
inline void getGeneratorRange (const GenerateOptions& opts, int& minPitch, int& maxPitch)
{
    minPitch = 24;
    maxPitch = 60;

    if (opts.style != nullptr)
    {
        minPitch = juce::jmax (minPitch, opts.style->minPitch);
        maxPitch = juce::jmin (maxPitch, opts.style->maxPitch);
    }
}

namespace detail
{
/** Reference to one note inside the pattern: step + index within the step. */
struct NoteRef
{
    int step = 0;
    size_t index = 0;
};

inline std::vector<NoteRef> collectNoteRefs (const Pattern& p)
{
    std::vector<NoteRef> refs;

    for (int step = 0; step < p.getNumSteps(); ++step)
    {
        const auto& notes = p.getNotesForStep (step);
        for (size_t i = 0; i < notes.size(); ++i)
            refs.push_back ({ step, i });
    }

    return refs;
}
} // namespace detail

//==============================================================================
/** Build a fresh sequence: motif-driven rhythm + scale-constrained pitches.
 *
 *  A short melodic motif (3-5 pitches) walks through the pattern so the result
 *  has contour instead of noise; beats get accents, off-beats get staccato
 *  gates, and bar starts always carry the root anchor note.
 */
inline void randomizePattern (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    constexpr int gridMin = 24, gridMax = 60;

    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    const auto pool = getGeneratorPool (opts.root, opts.scaleIndex, rangeMin, rangeMax);

    // Bass-oriented sub-pool for anchor notes.
    std::vector<int> bassPool;
    for (const auto pitch : pool)
        if (pitch <= 43)
            bassPool.push_back (pitch);
    if (bassPool.empty())
        bassPool = pool;

    // Anchor: the bass-range pitch whose pitch class is the root.
    int anchor = bassPool.front();
    for (const auto pitch : bassPool)
        if (pitch % 12 == ((opts.root % 12) + 12) % 12)
        {
            anchor = pitch;
            break;
        }

    // Motif: the anchor, then a random walk through the pool.
    const int motifSize = 3 + rng.nextInt (3);
    std::vector<int> motif;
    motif.reserve (static_cast<size_t> (motifSize));
    motif.push_back (anchor);

    int poolIndex = 0;
    for (const auto pitch : pool)
        if (pitch == anchor)
            break;
        else
            ++poolIndex;

    const float leapChance = opts.style != nullptr ? opts.style->octaveLeapChance : 0.15f;

    for (int i = 1; i < motifSize; ++i)
    {
        int delta = 1 + rng.nextInt (3);
        if (rng.nextBool())
            delta = -delta;

        poolIndex = juce::jlimit (0, static_cast<int> (pool.size()) - 1, poolIndex + delta);

        if (rng.nextFloat() < leapChance) // occasional octave leap
            poolIndex = juce::jlimit (0, static_cast<int> (pool.size()) - 1, poolIndex + (rng.nextBool() ? 7 : -7));

        motif.push_back (pool[static_cast<size_t> (poolIndex)]);
    }

    p.clear();

    const int numSteps = p.getNumSteps();
    const float density = opts.style != nullptr ? opts.style->density
                                                : getDensityForIntensity (opts.intensity);
    const float accent = opts.style != nullptr ? opts.style->accentStrength : 0.5f;
    const float fifthChance = opts.style != nullptr ? opts.style->fifthChance : 0.15f;

    for (int step = 0; step < numSteps; ++step)
    {
        const bool isBeat = (step % Pattern::stepsPerBeat) == 0;
        const bool isBarStart = step == 0;

        float probability = density * 0.8f;
        if (isBeat)
            probability = 0.5f + density * 0.4f;
        if (isBarStart)
            probability = 1.0f;

        if (rng.nextFloat() >= probability)
            continue;

        // Pitch: motif contour, sometimes deviating or leaping.
        int pitch;
        const float pick = rng.nextFloat();
        if (isBarStart)
            pitch = motif.front();
        else if (pick < 0.60f)
            pitch = motif[static_cast<size_t> ((step * motifSize / juce::jmax (1, numSteps)) % motifSize)];
        else if (pick < 0.85f)
            pitch = pool[static_cast<size_t> (rng.nextInt (static_cast<int> (pool.size())))];
        else
            pitch = motif.front() + 12;

        pitch = juce::jlimit (rangeMin, rangeMax, pitch);

        // Velocity: accents on beats, humanized elsewhere. The style's accent
        // strength controls how pronounced the beats are.
        float velocity;
        if (isBarStart)
            velocity = 1.0f;
        else if (isBeat)
            velocity = (0.72f + 0.20f * accent) + rng.nextFloat() * 0.12f;
        else
            velocity = (0.62f - 0.18f * accent) + rng.nextFloat() * 0.16f;
        velocity = juce::jlimit (0.30f, 1.0f, velocity);

        // Gate: style-driven — staccato or long, with human jitter.
        float gate;
        const bool shortGate = opts.style != nullptr
                                   ? rng.nextFloat() < opts.style->gateShortChance
                                   : (! isBeat && rng.nextFloat() < 0.35f);

        if (shortGate)
            gate = opts.style != nullptr
                       ? opts.style->gateShortMin
                             + rng.nextFloat() * (opts.style->gateShortMax - opts.style->gateShortMin)
                       : 0.40f + rng.nextFloat() * 0.25f;
        else
            gate = opts.style != nullptr
                       ? opts.style->gateLongMin
                             + rng.nextFloat() * (opts.style->gateLongMax - opts.style->gateLongMin)
                       : 0.85f + rng.nextFloat() * 0.15f;

        p.addNote (step, pitch, velocity, gate);

        // Occasional fifth above on inner beats — light polyphony.
        if (isBeat && ! isBarStart && rng.nextFloat() < fifthChance)
        {
            const int fifth = juce::jlimit (rangeMin, rangeMax, pitch + 7);
            if (fifth != pitch)
                p.addNote (step, fifth, velocity * 0.65f, gate * 0.8f);
        }
    }

    // Guarantee a minimum amount of content.
    while (p.countNotes() < 4)
        p.addNote (rng.nextInt (numSteps),
                   pool[static_cast<size_t> (rng.nextInt (static_cast<int> (pool.size())))],
                   0.70f, 0.90f);
}

//==============================================================================
/** Mutate the existing pattern slightly — "the music tells a story".
 *
 *  Each press applies a few weighted mutations (step shifts, octave jumps,
 *  add/remove, velocity tweaks, pitch swaps). Every third generation adds a
 *  "callback": the first bar re-appears in another bar slot, which gives the
 *  sequence a sense of structure instead of drifting into noise.
 */
inline void evolvePattern (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    if (p.countNotes() == 0)
    {
        randomizePattern (p, rng, opts);
        return;
    }

    constexpr int gridMin = 24, gridMax = 60;

    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    const auto pool = getGeneratorPool (opts.root, opts.scaleIndex, rangeMin, rangeMax);
    const int numSteps = juce::jmax (1, p.getNumSteps());

    const int opCount = 1 + juce::jlimit (0, 2, opts.intensity) + (rng.nextBool() ? 1 : 0);

    for (int op = 0; op < opCount; ++op)
    {
        const auto refs = detail::collectNoteRefs (p);
        if (refs.empty())
            break;

        const auto& ref = refs[static_cast<size_t> (rng.nextInt (static_cast<int> (refs.size())))];

        auto& stepNotes = p.getStepNotesMutable (ref.step);
        if (ref.index >= stepNotes.size())
            continue;

        auto& note = stepNotes[ref.index];

        switch (rng.nextInt (6))
        {
            case 0: // Shift the note a few steps away.
            {
                int delta = 1 + rng.nextInt (3);
                if (rng.nextBool())
                    delta = -delta;

                const int target = (ref.step + delta + numSteps) % numSteps;
                if (target == ref.step)
                    break;

                const StepNote moved = note;
                stepNotes.erase (stepNotes.begin() + static_cast<long> (ref.index));
                p.addNote (target, moved.pitch, moved.velocity, moved.gate);
                break;
            }
            case 1: // Octave jump.
            {
                const int target = juce::jlimit (rangeMin, rangeMax,
                                                 note.pitch + (rng.nextBool() ? 12 : -12));
                if (target != note.pitch)
                    note.pitch = target;
                break;
            }
            case 2: // Remove a note (but keep at least four).
                if (p.countNotes() > 4)
                    stepNotes.erase (stepNotes.begin() + static_cast<long> (ref.index));
                break;
            case 3: // Add a note near an existing one, snapped to the scale.
            {
                int nearest = pool.front();
                for (const auto candidate : pool)
                    if (std::abs (candidate - note.pitch) < std::abs (nearest - note.pitch))
                        nearest = candidate;

                int target = juce::jlimit (rangeMin, rangeMax, nearest + (rng.nextInt (5) - 2));
                int snapped = pool.front();
                for (const auto candidate : pool)
                    if (std::abs (candidate - target) < std::abs (snapped - target))
                        snapped = candidate;

                p.addNote (rng.nextInt (numSteps), snapped,
                           0.50f + rng.nextFloat() * 0.40f,
                           rng.nextFloat() < 0.30f ? 0.50f : 0.90f);
                break;
            }
            case 4: // Velocity tweak.
                note.velocity = juce::jlimit (0.20f, 1.0f,
                                              note.velocity + (rng.nextFloat() * 0.50f - 0.25f));
                break;
            default: // Swap the pitches of two notes in different steps.
            {
                if (refs.size() < 2)
                    break;

                const auto& other = refs[static_cast<size_t> (rng.nextInt (static_cast<int> (refs.size())))];
                if (other.step == ref.step)
                    break;

                auto& otherNotes = p.getStepNotesMutable (other.step);
                if (other.index >= otherNotes.size())
                    break;

                std::swap (note.pitch, otherNotes[other.index].pitch);
                break;
            }
        }
    }

    // Story arc: every third generation, replay the first bar in another slot.
    if (opts.generation > 0 && opts.generation % 3 == 0 && numSteps >= 8)
    {
        const int bars = numSteps / Pattern::stepsPerBeat;
        if (bars >= 2)
        {
            const int targetBar = 1 + rng.nextInt (bars - 1);
            const int offset = targetBar * Pattern::stepsPerBeat;

            for (int i = 0; i < Pattern::stepsPerBeat; ++i)
            {
                const auto& source = p.getNotesForStep (i);
                if (source.empty() || rng.nextFloat() < 0.40f)
                    continue;

                for (const auto& note : source)
                    p.addNote (offset + i, note.pitch, note.velocity, note.gate);
            }
        }
    }
}
} // namespace ihni