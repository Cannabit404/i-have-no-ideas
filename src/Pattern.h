#pragma once

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace ihni
{
/** One note event sitting on a step of the pattern. */
struct StepNote
{
    int pitch = 36;         // MIDI note number
    float velocity = 0.8f;  // 0..1
    float gate = 1.0f;      // fraction of the step length the note lasts
};

/**
 * The sequencer's pattern: a fixed number of steps, each holding up to
 * maxNotesPerStep polyphonic notes, at most one per pitch. This is the single
 * source of truth that the piano-roll editor edits and the playback engine
 * reads from.
 */
class Pattern
{
public:
    static constexpr int maxSteps = 64;
    static constexpr int defaultNumSteps = 16;
    static constexpr int stepsPerBeat = 4; // 16th-note grid
    static constexpr int maxNotesPerStep = 16; // polyphony of one step

    Pattern() { prepare (defaultNumSteps); }

    void prepare (int newNumSteps)
    {
        numSteps = juce::jlimit (1, maxSteps, newNumSteps);
        steps.assign (static_cast<size_t> (numSteps), {});
    }

    /** Grow the pattern, leaving the new steps empty. */
    void extend (int newNumSteps)
    {
        newNumSteps = juce::jlimit (1, maxSteps, newNumSteps);
        if (newNumSteps <= numSteps)
            return;

        steps.resize (static_cast<size_t> (newNumSteps));
        numSteps = newNumSteps;
    }

    /** Resize while preserving the music: the old pattern is tiled into the
     *  new length (growing repeats it, shrinking keeps the first part). */
    void resizeAndWrap (int newNumSteps)
    {
        const int oldNumSteps = numSteps;
        std::vector<std::vector<StepNote>> oldSteps = steps;

        prepare (newNumSteps);

        for (int i = 0; i < numSteps; ++i)
            steps[static_cast<size_t> (i)] = oldSteps[static_cast<size_t> (i % oldNumSteps)];
    }

    void clear()
    {
        for (auto& stepNotes : steps)
            stepNotes.clear();
    }

    /** Add a note. A step holds one note per pitch: if the pitch is already
     *  there, that note takes the new velocity and gate instead of a second
     *  copy piling up on it. Returns false for an invalid step and when the
     *  step is full (maxNotesPerStep). */
    bool addNote (int stepIndex, int pitch, float velocity = 0.8f, float gate = 1.0f)
    {
        if (! isValidStep (stepIndex))
            return false;

        StepNote n;
        n.pitch = juce::jlimit (0, 127, pitch);
        n.velocity = limitOrDefault (velocity, 0.0f, 1.0f, 0.8f);
        n.gate = limitOrDefault (gate, 0.05f, 1.0f, 1.0f);

        auto& stepNotes = steps[static_cast<size_t> (stepIndex)];

        for (auto& existing : stepNotes)
        {
            if (existing.pitch == n.pitch)
            {
                existing = n;
                return true;
            }
        }

        if (stepNotes.size() >= static_cast<size_t> (maxNotesPerStep))
            return false;

        stepNotes.push_back (n);
        return true;
    }

    /** Add the note if absent, remove it if present. Returns true if a note now exists. */
    bool toggleNote (int stepIndex, int pitch)
    {
        if (! isValidStep (stepIndex))
            return false;

        pitch = juce::jlimit (0, 127, pitch); // look for the pitch addNote would store

        if (removeNote (stepIndex, pitch))
            return false;

        return addNote (stepIndex, pitch, 0.85f);
    }

    /** Move a note to another pitch within its step, keeping velocity and gate.
     *  False (and nothing changes) if there is no such note or the step already
     *  holds the new pitch. */
    bool changeNotePitch (int stepIndex, int pitch, int newPitch)
    {
        if (! isValidStep (stepIndex) || newPitch < 0 || newPitch > 127
            || hasNoteAt (stepIndex, newPitch))
            return false;

        for (auto& n : steps[static_cast<size_t> (stepIndex)])
        {
            if (n.pitch == pitch)
            {
                n.pitch = newPitch;
                return true;
            }
        }

        return false;
    }

    /** Remove every note of one step. */
    void clearStep (int stepIndex)
    {
        if (isValidStep (stepIndex))
            steps[static_cast<size_t> (stepIndex)].clear();
    }

    /** Remove every note at the given pitch (used by right-click on the grid). */
    void clearPitch (int pitch)
    {
        for (auto& stepNotes : steps)
        {
            for (auto it = stepNotes.begin(); it != stepNotes.end();)
                it = (it->pitch == pitch) ? stepNotes.erase (it) : std::next (it);
        }
    }

    const std::vector<StepNote>& getNotesForStep (int stepIndex) const noexcept
    {
        static const std::vector<StepNote> empty;
        return isValidStep (stepIndex) ? steps[static_cast<size_t> (stepIndex)] : empty;
    }

    /** Mutable access to one step's notes — message thread only. Whoever
     *  writes through this has to keep the step's rules (one note per pitch,
     *  maxNotesPerStep, values in range); prefer addNote / removeNote /
     *  changeNotePitch, which do. */
    std::vector<StepNote>& getStepNotesMutable (int stepIndex) noexcept
    {
        if (isValidStep (stepIndex))
            return steps[static_cast<size_t> (stepIndex)];

        // Not a step of this pattern: hand out a scratch list of our own. One
        // static list would be shared by every pattern of every plugin instance.
        invalidStepNotes.clear();
        return invalidStepNotes;
    }

    /** True if a note at this pitch exists in this step. */
    bool hasNoteAt (int stepIndex, int pitch) const noexcept
    {
        if (! isValidStep (stepIndex))
            return false;

        const auto& notes = steps[static_cast<size_t> (stepIndex)];
        return std::any_of (notes.begin(), notes.end(),
                            [pitch] (const StepNote& n) { return n.pitch == pitch; });
    }

    /** Remove the note at this pitch in this step. True if one was removed. */
    bool removeNote (int stepIndex, int pitch)
    {
        if (! isValidStep (stepIndex))
            return false;

        auto& notes = steps[static_cast<size_t> (stepIndex)];
        const auto newEnd = std::remove_if (notes.begin(), notes.end(),
                                            [pitch] (const StepNote& n) { return n.pitch == pitch; });
        const bool removed = newEnd != notes.end();
        notes.erase (newEnd, notes.end());
        return removed;
    }

    size_t countNotes() const noexcept
    {
        size_t total = 0;
        for (const auto& stepNotes : steps)
            total += stepNotes.size();
        return total;
    }

    int getNumSteps() const noexcept { return numSteps; }

    bool isValidStep (int stepIndex) const noexcept
    {
        return stepIndex >= 0 && stepIndex < numSteps;
    }

    juce::String toJson() const
    {
        juce::Array<juce::var> noteLists;
        for (int i = 0; i < numSteps; ++i)
        {
            juce::Array<juce::var> notesAtStep;
            for (const auto& n : steps[static_cast<size_t> (i)])
            {
                notesAtStep.add (juce::var (juce::Array<juce::var> {
                    juce::var (n.pitch), juce::var ((double) n.velocity), juce::var ((double) n.gate) }));
            }
            noteLists.add (juce::var (notesAtStep));
        }

        juce::DynamicObject::Ptr root (new juce::DynamicObject());
        root->setProperty ("steps", numSteps);
        root->setProperty ("notes", juce::var (noteLists));
        return juce::JSON::toString (juce::var (root.get()), true);
    }

    /** Replace the pattern with the one described by the JSON text. Returns
     *  false, leaving the pattern as it was, if the text is not a pattern.
     *  Files are not trusted: values are limited to their ranges, a note
     *  without a usable pitch is skipped, and addNote's rules apply (so the
     *  stacked duplicates older versions could save collapse into one note). */
    bool fromJson (const juce::String& json)
    {
        const auto parsed = juce::JSON::parse (json);
        if (! parsed.isObject())
            return false;

        const auto* obj = parsed.getDynamicObject();
        if (obj == nullptr || ! obj->hasProperty ("steps") || ! obj->hasProperty ("notes"))
            return false;

        const auto& noteListsVar = obj->getProperty ("notes");
        double stepCount = 0.0;

        if (! readNumber (obj->getProperty ("steps"), 1.0, static_cast<double> (maxSteps), stepCount)
            || ! noteListsVar.isArray())
            return false;

        // Build the result on the side, so a rejected file changes nothing.
        Pattern loaded;
        loaded.prepare (static_cast<int> (stepCount));

        const auto noteLists = noteListsVar.getArrayElements();
        const auto numLists = juce::jmin (noteLists.size(), static_cast<size_t> (loaded.numSteps));

        for (size_t i = 0; i < numLists; ++i)
        {
            for (const auto& v : noteLists[i].getArrayElements())
            {
                const auto n = v.getArrayElements();
                double pitch = 0.0, velocity = 0.8, gate = 1.0;

                if (n.empty() || ! readNumber (n[0], 0.0, 127.0, pitch))
                    continue;

                // Missing or unusable velocity / gate: the defaults stay.
                if (n.size() >= 2)
                    readNumber (n[1], 0.0, 1.0, velocity);
                if (n.size() >= 3)
                    readNumber (n[2], 0.0, 1.0, gate);

                loaded.addNote (static_cast<int> (i), static_cast<int> (pitch),
                                static_cast<float> (velocity), static_cast<float> (gate));
            }
        }

        numSteps = loaded.numSteps;
        steps = std::move (loaded.steps);
        return true;
    }

private:
    /** jlimit hands NaN straight through, and a NaN velocity or gate would
     *  reach the MIDI output: such a value becomes the fallback instead. */
    static float limitOrDefault (float value, float lowest, float highest, float fallback) noexcept
    {
        return std::isnan (value) ? fallback : juce::jlimit (lowest, highest, value);
    }

    /** Reads a JSON number, limited to [lowest, highest] while still a double
     *  so that the caller's cast is always defined. Anything that is not a
     *  number (text such as "nan", null, a list) is refused and leaves
     *  `result` alone. */
    static bool readNumber (const juce::var& v, double lowest, double highest, double& result)
    {
        if (! (v.isInt() || v.isInt64() || v.isDouble()))
            return false;

        const auto value = static_cast<double> (v);
        if (std::isnan (value))
            return false;

        result = juce::jlimit (lowest, highest, value);
        return true;
    }

    int numSteps = defaultNumSteps;
    std::vector<std::vector<StepNote>> steps;
    std::vector<StepNote> invalidStepNotes; // see getStepNotesMutable
};

/** A little C-minor bassline so the plugin makes sound on first load. */
inline Pattern makeDemoPattern()
{
    Pattern p;

    const auto put = [&p] (int step, int pitch, float vel)
    {
        p.addNote (step, pitch, vel);
    };

    put (0,  36, 1.00f);  // C2
    put (2,  36, 0.60f);
    put (3,  39, 0.80f);  // Eb2
    put (4,  36, 0.90f);
    put (6,  34, 0.70f);  // Bb1
    put (8,  36, 1.00f);
    put (10, 36, 0.60f);
    put (11, 43, 0.75f);  // G2
    put (12, 34, 0.80f);
    put (14, 31, 0.90f);  // G1

    return p;
}
} // namespace ihni