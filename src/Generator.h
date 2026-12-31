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

    for (int pitch = juce::jmax (0, minPitch); pitch <= juce::jmin (127, maxPitch); ++pitch)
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
        pool = buildPitchPool (0, 6, minPitch, maxPitch); // range too narrow for the scale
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

        if (minPitch > maxPitch) // a style range that misses the grid
        {
            minPitch = 24;
            maxPitch = 60;
        }
    }
}

/** Bring a pitch into [minPitch, maxPitch] by whole octaves, so that it keeps
 *  its pitch class: limiting it to the border would turn it into a different
 *  note, usually one outside the scale. (Only a range narrower than an octave
 *  can still force the border.) */
inline int foldPitchIntoRange (int pitch, int minPitch, int maxPitch)
{
    if (pitch > maxPitch)
        pitch -= 12 * ((pitch - maxPitch + 11) / 12);

    if (pitch < minPitch)
        pitch += 12 * ((minPitch - pitch + 11) / 12);

    return juce::jlimit (minPitch, juce::jmax (minPitch, maxPitch), pitch);
}

/** The most notes Evolve fills a pattern up to: twice what Randomize aims
 *  for with the same settings. A pattern that already holds more than this
 *  keeps the number of notes it has (see evolvePattern). */
inline int getEvolveNoteLimit (const GenerateOptions& opts, int numSteps)
{
    const float density = opts.style != nullptr ? opts.style->density : getDensityForIntensity (opts.intensity);
    const float perStep = density > 0.0f ? juce::jmin (2.0f * density, static_cast<float> (Pattern::maxNotesPerStep)) : 0.0f;

    return juce::jmax (4, juce::roundToInt (perStep * static_cast<float> (juce::jlimit (1, Pattern::maxSteps, numSteps))));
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

/** The next scale note above (direction > 0) or below the pitch. */
inline int stepInScale (int pitch, int direction, int root, int scaleIndex)
{
    const int delta = direction > 0 ? 1 : -1;
    int candidate = pitch + delta;

    // Every scale contains its root, so a scale note is at most an octave away.
    for (int i = 0; i < 12 && ! isPitchInScale (candidate, root, scaleIndex); ++i)
        candidate += delta;

    return candidate;
}

/** Where a pitch mutation may take a note: `first` if it fits, else `second`,
 *  else the note stays where it is. A note inside the generator range has to
 *  stay inside. A note outside of it was put there by the user: it may move
 *  anywhere on the keyboard and is never pulled to the range border. */
inline int pickMutatedPitch (int pitch, int first, int second, int rangeMin, int rangeMax)
{
    const bool inRange = pitch >= rangeMin && pitch <= rangeMax;
    const int lowest = inRange ? rangeMin : 0;
    const int highest = inRange ? rangeMax : 127;

    if (first >= lowest && first <= highest)
        return first;

    if (second >= lowest && second <= highest)
        return second;

    return pitch;
}

/** Guarantee a minimum amount of content: random scale notes first, then a
 *  plain sweep, so that this always ends, even for a pattern too small to
 *  take four different notes. */
inline void addMinimumContent (Pattern& p, juce::Random& rng, const std::vector<int>& pool)
{
    const int numSteps = p.getNumSteps();
    const int poolSize = static_cast<int> (pool.size());

    if (numSteps < 1 || poolSize < 1)
        return;

    const auto addIfFree = [&p] (int step, int pitch)
    {
        if (! p.hasNoteAt (step, pitch))
            p.addNote (step, pitch, 0.70f, 0.90f);
    };

    for (int attempt = 0; attempt < 64 && p.countNotes() < 4; ++attempt)
    {
        const int step = rng.nextInt (numSteps);
        addIfFree (step, pool[static_cast<size_t> (rng.nextInt (poolSize))]);
    }

    for (int step = 0; step < numSteps; ++step)
        for (const auto pitch : pool)
        {
            if (p.countNotes() >= 4)
                return;

            addIfFree (step, pitch);
        }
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
 *  for extensions the first beat of the range acts as the bar start. */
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

    // The step that always gets a note. A range that starts off the beat (the
    // host can set any length) is led by its first beat, or by its first step
    // if it holds no beat at all; otherwise it could stay silent.
    const int lastStep = juce::jmin (toStep, p.getNumSteps() - 1);
    int barStartStep = fromStep + (Pattern::stepsPerBeat - fromStep % Pattern::stepsPerBeat) % Pattern::stepsPerBeat;
    if (fromStep < 0 || barStartStep > lastStep)
        barStartStep = fromStep;

    for (int step = fromStep; step <= lastStep; ++step)
    {
        const bool isBeat = (step % Pattern::stepsPerBeat) == 0;
        const bool isBarStart = step == barStartStep;

        // Rhythm weight for this position — styles shape the groove; the
        // neutral "Off" style keeps a simple beat emphasis.
        const float weight = style != nullptr
                                 ? style->stepWeights[static_cast<size_t> (step % 16)]
                                 : (isBeat ? 1.59f : 0.80f);

        float probability = density * weight;

        // Progressive build: density ramps up across the pattern.
        if (style != nullptr && style->buildRamp > 0.0f)
            probability *= 1.0f + style->buildRamp * (2.0f * static_cast<float> (step) / static_cast<float> (numSteps) - 1.0f);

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
        {
            pitch = setup.motif.front() + (rng.nextBool() ? 1 : -1);     // chromatic neighbour
            if (pitch < rangeMin || pitch > rangeMax)
                pitch = setup.motif.front();   // no room for it at the edge of the range
        }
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

        // An octave or fifth that leaves the range comes back in by octaves,
        // so it is still the root or the fifth.
        pitch = foldPitchIntoRange (pitch, rangeMin, rangeMax);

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

        // Occasional fifth above on inner beats — light polyphony. Seven
        // semitones up is not a scale note from every degree, so it is checked.
        if (isBeat && ! isBarStart && rng.nextFloat() < fifthChance)
        {
            const int fifth = foldPitchIntoRange (pitch + 7, rangeMin, rangeMax);
            if (fifth != pitch && isPitchInScale (fifth, opts.root, opts.scaleIndex))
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

    detail::addMinimumContent (p, rng, setup.pool);
}

//==============================================================================
/** Random+: grow the pattern by one beat and fill the NEW beat with fresh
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
/** Progress: grow the pattern by one beat and develop the music further —
 *  the last beat is continued into the new one and mutated, so pressing the
 *  button repeatedly grows an evolving, longer sequence. */
inline void progressPattern (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    const int oldSteps = p.getNumSteps();
    if (oldSteps >= Pattern::maxSteps)
        return;

    p.extend (oldSteps + Pattern::stepsPerBeat);
    const int newSteps = p.getNumSteps(); // fewer than four new steps just below the maximum

    constexpr int gridMin = 24, gridMax = 60;
    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    // Continue the last beat into the new one...
    const int sourceStart = juce::jmax (0, oldSteps - Pattern::stepsPerBeat);
    bool newBeatHasNotes = false;

    for (int i = 0; sourceStart + i < oldSteps && oldSteps + i < newSteps; ++i)
        for (const auto& note : p.getNotesForStep (sourceStart + i))
            if (p.addNote (oldSteps + i, note.pitch, note.velocity, note.gate))
                newBeatHasNotes = true;

    // ...then develop it: small mutations so the new beat varies the material.
    for (int step = oldSteps; step < newSteps; ++step)
    {
        const auto notes = p.getNotesForStep (step); // a copy: the step changes underneath

        for (const auto& note : notes)
        {
            const float r = rng.nextFloat();
            if (r < 0.30f)
            {
                p.addNote (step, note.pitch,
                           juce::jlimit (0.20f, 1.0f, note.velocity + (rng.nextFloat() * 0.30f - 0.15f)),
                           note.gate);
            }
            else if (r < 0.50f)
            {
                p.addNote (step, note.pitch, note.velocity,
                           juce::jlimit (0.30f, 1.0f, note.gate + (rng.nextFloat() * 0.30f - 0.15f)));
            }
            else if (r < 0.65f)
            {
                // An octave up or down, whichever fits, never a part of one.
                const int jump = rng.nextBool() ? 12 : -12;
                p.changeNotePitch (step, note.pitch,
                                   detail::pickMutatedPitch (note.pitch, note.pitch + jump, note.pitch - jump,
                                                             rangeMin, rangeMax));
            }
            else if (r < 0.75f)
            {
                // One scale degree, not one semitone: every beat continues the
                // one before it, so notes off the scale would add up.
                const int direction = rng.nextBool() ? 1 : -1;
                p.changeNotePitch (step, note.pitch,
                                   detail::pickMutatedPitch (note.pitch,
                                                             detail::stepInScale (note.pitch, direction, opts.root, opts.scaleIndex),
                                                             detail::stepInScale (note.pitch, -direction, opts.root, opts.scaleIndex),
                                                             rangeMin, rangeMax));
            }
        }
    }

    // If the last beat was empty, seed the new beat with fresh random material.
    if (! newBeatHasNotes)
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
 *  "callback": the first beat re-appears in another beat slot, on top of what
 *  is there.
 *
 *  The amount of notes stays in bounds however often this is pressed:
 *   - A pattern within getEvolveNoteLimit() moves between four notes and that
 *     limit: mutations add and remove notes, the callback adds them.
 *   - A pattern that holds more than that was drawn that dense. It keeps its
 *     number of notes exactly: nothing is only removed and nothing only
 *     added, so Evolve neither thins it out nor piles notes onto it.
 */
inline void evolvePattern (Pattern& p, juce::Random& rng, const GenerateOptions& opts)
{
    const size_t notesBefore = p.countNotes();

    if (notesBefore == 0)
    {
        randomizePattern (p, rng, opts);
        return;
    }

    constexpr int gridMin = 24, gridMax = 60;

    int rangeMin = gridMin, rangeMax = gridMax;
    getGeneratorRange (opts, rangeMin, rangeMax);

    const auto pool = getGeneratorPool (opts.root, opts.scaleIndex, rangeMin, rangeMax);
    const int numSteps = juce::jmax (1, p.getNumSteps());

    // Note budget for this press: never more notes than the style's limit, or
    // than there were if that is more; never fewer than four, or than there
    // were if the pattern is over the style's limit.
    const size_t styleLimit = static_cast<size_t> (getEvolveNoteLimit (opts, numSteps));
    const size_t maxNotes = juce::jmax (styleLimit, notesBefore);
    const size_t minNotes = notesBefore > styleLimit ? notesBefore : static_cast<size_t> (4);

    const int opCount = 1 + juce::jlimit (0, 2, opts.intensity) + (rng.nextBool() ? 1 : 0);

    for (int op = 0; op < opCount; ++op)
    {
        const auto refs = detail::collectNoteRefs (p);
        if (refs.empty())
            break;

        const auto& ref = refs[static_cast<size_t> (rng.nextInt (static_cast<int> (refs.size())))];

        const auto& stepNotes = p.getNotesForStep (ref.step);
        if (ref.index >= stepNotes.size())
            continue;

        const StepNote note = stepNotes[ref.index]; // a copy: the edits below move things around

        switch (rng.nextInt (6))
        {
            case 0: // Shift the note a few steps away.
            {
                int delta = 1 + rng.nextInt (3);
                if (rng.nextBool())
                    delta = -delta;

                const int target = ((ref.step + delta) % numSteps + numSteps) % numSteps;
                if (target == ref.step)
                    break;

                // Only leave the old step once the new one has taken the note.
                if (! p.hasNoteAt (target, note.pitch)
                    && p.addNote (target, note.pitch, note.velocity, note.gate))
                    p.removeNote (ref.step, note.pitch);
                break;
            }
            case 1: // Octave jump: up or down, whichever fits, never a part of one.
            {
                const int jump = rng.nextBool() ? 12 : -12;
                p.changeNotePitch (ref.step, note.pitch,
                                   detail::pickMutatedPitch (note.pitch, note.pitch + jump, note.pitch - jump,
                                                             rangeMin, rangeMax));
                break;
            }
            case 2: // Remove a note (within the budget).
                if (p.countNotes() > minNotes)
                    p.removeNote (ref.step, note.pitch);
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

                int step = rng.nextInt (numSteps);
                const float velocity = 0.50f + rng.nextFloat() * 0.40f;
                const float gate = rng.nextFloat() < 0.30f ? 0.50f : 0.90f;

                // The step may hold this pitch already: go on to the next one
                // that does not, instead of overwriting the note or giving up.
                for (int tries = 0; tries < numSteps && p.hasNoteAt (step, snapped); ++tries)
                    step = (step + 1) % numSteps;

                if (p.hasNoteAt (step, snapped))
                    break;

                // A pattern at its limit takes the new note in exchange for
                // the one it was derived from, so the amount stays the same.
                const bool atLimit = p.countNotes() >= maxNotes;

                if (p.addNote (step, snapped, velocity, gate) && atLimit)
                    p.removeNote (ref.step, note.pitch);
                break;
            }
            case 4: // Velocity tweak.
                p.addNote (ref.step, note.pitch,
                           juce::jlimit (0.20f, 1.0f, note.velocity + (rng.nextFloat() * 0.50f - 0.25f)),
                           note.gate);
                break;
            default: // Swap the pitches of two notes in different steps.
            {
                if (refs.size() < 2)
                    break;

                const auto& other = refs[static_cast<size_t> (rng.nextInt (static_cast<int> (refs.size())))];
                if (other.step == ref.step)
                    break;

                const auto& otherNotes = p.getNotesForStep (other.step);
                if (other.index >= otherNotes.size())
                    break;

                const int otherPitch = otherNotes[other.index].pitch;

                // Not if one of the steps already holds the pitch it would get.
                if (p.hasNoteAt (ref.step, otherPitch) || p.hasNoteAt (other.step, note.pitch))
                    break;

                p.changeNotePitch (ref.step, note.pitch, otherPitch);
                p.changeNotePitch (other.step, otherPitch, note.pitch);
                break;
            }
        }
    }

    // Story arc: every third generation, replay the first beat in another slot.
    // The replayed notes go on top of what is there and nothing is removed. A
    // step that already holds the pitch takes the replayed velocity and gate;
    // a new note is only added while the pattern is below its limit, so the
    // callback cannot pile up notes press after press.
    if (opts.generation > 0 && opts.generation % 3 == 0 && numSteps >= 8)
    {
        const int beats = numSteps / Pattern::stepsPerBeat;
        if (beats >= 2)
        {
            const int targetBeat = 1 + rng.nextInt (beats - 1);
            const int offset = targetBeat * Pattern::stepsPerBeat;

            for (int i = 0; i < Pattern::stepsPerBeat; ++i)
            {
                const auto& source = p.getNotesForStep (i);
                if (source.empty() || rng.nextFloat() < 0.40f)
                    continue;

                for (const auto& note : source)
                    if (p.hasNoteAt (offset + i, note.pitch) || p.countNotes() < maxNotes)
                        p.addNote (offset + i, note.pitch, note.velocity, note.gate);
            }
        }
    }
}
} // namespace ihni
