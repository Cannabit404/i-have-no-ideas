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

/** Note-per-step density used when no style is selected. */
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

/** Scale notes in the requested range, with a chromatic fallback so the
 *  generators never run empty. */
inline std::vector<int> getGeneratorPool (int root, int scaleIndex, int minPitch, int maxPitch)
{
    auto pool = buildPitchPool (root, scaleIndex, minPitch, maxPitch);
    if (pool.empty())
        pool = buildPitchPool (0, 6, 24, 60);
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

/** Everything the random step generator needs: pitch pool, motif, anchor. */
struct RandomSetup
{
    std::vector<int> pool;
    std::vector<int> motif;
    int anchor = 24;
};

inline RandomSetup makeRandomSetup (const GenerateOptions& opts, juce::Random& rng)
{
    constexpr int gridMin = 24, gridMax = 60;

    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    RandomSetup setup;
    setup.pool = getGeneratorPool (opts.root, opts.scaleIndex, rangeMin, rangeMax);

    // Bass-oriented sub-pool for the anchor.
    std::vector<int> bassPool;
    for (const auto pitch : setup.pool)
        if (pitch <= 43)
            bassPool.push_back (pitch);
    if (bassPool.empty())
        bassPool = setup.pool;

    // Anchor: the bass-range pitch whose pitch class is the root.
    setup.anchor = bassPool.front();
    for (const auto pitch : bassPool)
        if (pitch % 12 == ((opts.root % 12) + 12) % 12)
        {
            setup.anchor = pitch;
            break;
        }

    // Motif: the anchor, then a random walk through the pool.
    const int motifSize = 3 + rng.nextInt (3);
    setup.motif.reserve (static_cast<size_t> (motifSize));
    setup.motif.push_back (setup.anchor);

    int poolIndex = 0;
    for (const auto pitch : setup.pool)
        if (pitch == setup.anchor)
            break;
        else
            ++poolIndex;

    const float leapChance = opts.style != nullptr ? opts.style->octaveLeapChance : 0.15f;

    for (int i = 1; i < motifSize; ++i)
    {
        int delta = 1 + rng.nextInt (3);
        if (rng.nextBool())
            delta = -delta;

        poolIndex = juce::jlimit (0, static_cast<int> (setup.pool.size()) - 1, poolIndex + delta);

        if (rng.nextFloat() < leapChance) // occasional interval leap
            poolIndex = juce::jlimit (0, static_cast<int> (setup.pool.size()) - 1,
                                      poolIndex + (rng.nextBool() ? 7 : -7));

        setup.motif.push_back (setup.pool[static_cast<size_t> (poolIndex)]);
    }

    return setup;
}

/** Generate notes for the steps in [fromStep, toStep] (inclusive).
 *  `fromStep == 0` means a full pattern: only step 0 is the forced bar start;
 *  for extensions the first step of the range acts as the bar start. */
inline void generateSteps (Pattern& p, juce::Random& rng, const GenerateOptions& opts,
                           const RandomSetup& setup, int fromStep, int toStep)
{
    const auto* style = opts.style;

    constexpr int gridMin = 24, gridMax = 60;
    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    const int numSteps = juce::jmax (1, p.getNumSteps());
    const int motifSize = juce::jmax (1, static_cast<int> (setup.motif.size()));
    const float density = style != nullptr ? style->density : getDensityForIntensity (opts.intensity);
    const float accent = style != nullptr ? style->accentStrength : 0.5f;
    const float fifthChance = style != nullptr ? style->fifthChance : 0.15f;

    for (int step = fromStep; step <= toStep && step < p.getNumSteps(); ++step)
    {
        const bool isBeat = (step % Pattern::stepsPerBeat) == 0;
        const bool isBarStart = isBeat && (step == fromStep || step == 0);

        // Rhythm weight for this position — styles shape the groove; the
        // neutral "Off" style keeps a simple beat emphasis.
        const float weight = style != nullptr
                                 ? style->stepWeights[static_cast<size_t> (step % 16)]
                                 : (isBeat ? 1.59f : 0.80f);

        float probability = density * weight;

        // Progressive build: density ramps up across the pattern.
        if (style != nullptr && style->buildRamp > 0.0f)
            probability *= 1.0f + style->buildRamp * (2.0f * step / numSteps - 1.0f);

        probability = juce::jlimit (0.0f, 0.95f, probability);
        if (isBarStart)
            probability = 1.0f;

        if (rng.nextFloat() >= probability)
            continue;

        // Pitch: motif contour, style behaviour, sometimes deviating or leaping.
        int pitch;
        const float pick = rng.nextFloat();
        if (isBarStart)
            pitch = setup.motif.front();
        else if (style != nullptr && (step % 4) == 2 && rng.nextFloat() < style->octaveBounceChance)
            pitch = setup.motif.front() + 12;                            // bounce off-beat
        else if (style != nullptr && rng.nextFloat() < style->approachChance)
            pitch = setup.motif.front() + (rng.nextBool() ? 1 : -1);     // chromatic neighbour
        else if (style != nullptr && rng.nextFloat() < style->droneChance)
        {
            static constexpr int droneOffsets[3] { 0, 7, 12 };
            pitch = setup.anchor + droneOffsets[static_cast<size_t> (rng.nextInt (3))];
        }
        else if (pick < 0.60f)
            pitch = setup.motif[static_cast<size_t> ((step * motifSize / numSteps) % motifSize)];
        else if (pick < 0.85f)
            pitch = setup.pool[static_cast<size_t> (rng.nextInt (static_cast<int> (setup.pool.size())))];
        else
            pitch = setup.motif.front() + 12;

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
        const bool shortGate = style != nullptr
                                   ? rng.nextFloat() < style->gateShortChance
                                   : (! isBeat && rng.nextFloat() < 0.35f);

        if (shortGate)
            gate = style != nullptr
                       ? style->gateShortMin + rng.nextFloat() * (style->gateShortMax - style->gateShortMin)
                       : 0.40f + rng.nextFloat() * 0.25f;
        else
            gate = style != nullptr
                       ? style->gateLongMin + rng.nextFloat() * (style->gateLongMax - style->gateLongMin)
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
}
} // namespace detail

//==============================================================================
/** Build a fresh sequence: motif-driven rhythm + scale-constrained pitches. */
inline void randomizePattern (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    p.clear();

    const auto setup = detail::makeRandomSetup (opts, rng);
    detail::generateSteps (p, rng, opts, setup, 0, p.getNumSteps() - 1);

    // Guarantee a minimum amount of content.
    while (p.countNotes() < 4)
        p.addNote (rng.nextInt (p.getNumSteps()),
                   setup.pool[static_cast<size_t> (rng.nextInt (static_cast<int> (setup.pool.size())))],
                   0.70f, 0.90f);
}

//==============================================================================
/** Random+: grow the pattern by one bar and fill the NEW bar with fresh
 *  random material — everything already drawn stays untouched. */
inline void randomizePatternExtend (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    const int oldSteps = p.getNumSteps();
    if (oldSteps >= Pattern::maxSteps)
        return;

    p.extend (oldSteps + Pattern::stepsPerBeat);

    const auto setup = detail::makeRandomSetup (opts, rng);
    detail::generateSteps (p, rng, opts, setup, oldSteps, p.getNumSteps() - 1);
}

//==============================================================================
/** Progress: grow the pattern by one bar and develop the music further —
 *  the last bar is continued into the new one and mutated, so pressing the
 *  button repeatedly grows an evolving, longer sequence. */
inline void progressPattern (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    const int oldSteps = p.getNumSteps();
    if (oldSteps >= Pattern::maxSteps)
        return;

    const int newSteps = oldSteps + Pattern::stepsPerBeat;
    p.extend (newSteps);

    constexpr int gridMin = 24, gridMax = 60;
    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    // Continue the last bar into the new one...
    const int sourceStart = juce::jmax (0, oldSteps - Pattern::stepsPerBeat);
    bool newBarHasNotes = false;

    for (int i = 0; i < Pattern::stepsPerBeat && sourceStart + i < oldSteps; ++i)
        for (const auto& note : p.getNotesForStep (sourceStart + i))
        {
            p.addNote (oldSteps + i, note.pitch, note.velocity, note.gate);
            newBarHasNotes = true;
        }

    // ...then develop it: small mutations so the new bar varies the material.
    for (int step = oldSteps; step < newSteps; ++step)
    {
        auto& notes = p.getStepNotesMutable (step);

        for (auto& note : notes)
        {
            const float r = rng.nextFloat();
            if (r < 0.30f)
                note.velocity = juce::jlimit (0.20f, 1.0f,
                                              note.velocity + (rng.nextFloat() * 0.30f - 0.15f));
            else if (r < 0.50f)
                note.gate = juce::jlimit (0.30f, 1.0f,
                                          note.gate + (rng.nextFloat() * 0.30f - 0.15f));
            else if (r < 0.65f)
                note.pitch = juce::jlimit (rangeMin, rangeMax, note.pitch + (rng.nextBool() ? 12 : -12));
            else if (r < 0.75f)
                note.pitch = juce::jlimit (rangeMin, rangeMax, note.pitch + (rng.nextBool() ? 1 : -1));
        }
    }

    // If the last bar was empty, seed the new bar with fresh random material.
    if (! newBarHasNotes)
    {
        const auto setup = detail::makeRandomSetup (opts, rng);
        detail::generateSteps (p, rng, opts, setup, oldSteps, newSteps - 1);
    }
}

//==============================================================================
/** Evolver — "the music tells a story".
 *
 *  Each press applies a few weighted mutations (step shifts, octave jumps,
 *  add/remove, velocity tweaks, pitch swaps). Every third generation adds a
 *  "callback": the first bar re-appears in another bar slot.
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