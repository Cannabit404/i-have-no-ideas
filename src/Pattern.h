#pragma once

#include <juce_core/juce_core.h>

#include <algorithm>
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
 * The sequencer's pattern: a fixed number of steps, each holding any number
 * of polyphonic notes. This is the single source of truth that the piano-roll
 * editor edits and the playback engine reads from.
 */
class Pattern
{
public:
    static constexpr int maxSteps = 64;
    static constexpr int defaultNumSteps = 16;
    static constexpr int stepsPerBeat = 4; // 16th-note grid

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

    bool addNote (int stepIndex, int pitch, float velocity = 0.8f, float gate = 1.0f)
    {
        if (! isValidStep (stepIndex))
            return false;

        StepNote n;
        n.pitch = juce::jlimit (0, 127, pitch);
        n.velocity = juce::jlimit (0.0f, 1.0f, velocity);
        n.gate = juce::jlimit (0.05f, 1.0f, gate);
        steps[static_cast<size_t> (stepIndex)].push_back (n);
        return true;
    }

    /** Add the note if absent, remove it if present. Returns true if a note now exists. */
    bool toggleNote (int stepIndex, int pitch)
    {
        if (! isValidStep (stepIndex))
            return false;

        auto& stepNotes = steps[static_cast<size_t> (stepIndex)];
        for (auto it = stepNotes.begin(); it != stepNotes.end(); ++it)
        {
            if (it->pitch == pitch)
            {
                stepNotes.erase (it);
                return false;
            }
        }

        addNote (stepIndex, pitch, 0.85f);
        return true;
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

    /** Mutable access to one step's notes — message thread only (generators). */
    std::vector<StepNote>& getStepNotesMutable (int stepIndex) noexcept
    {
        static std::vector<StepNote> empty;
        return isValidStep (stepIndex) ? steps[static_cast<size_t> (stepIndex)] : empty;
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

    /** Remove the first note at this pitch in this step. True if one was removed. */
    bool removeNote (int stepIndex, int pitch)
    {
        if (! isValidStep (stepIndex))
            return false;

        auto& notes = steps[static_cast<size_t> (stepIndex)];
        for (auto it = notes.begin(); it != notes.end(); ++it)
            if (it->pitch == pitch)
            {
                notes.erase (it);
                return true;
            }

        return false;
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

    bool fromJson (const juce::String& json)
    {
        const auto parsed = juce::JSON::parse (json);
        if (! parsed.isObject())
            return false;

        const auto* obj = parsed.getDynamicObject();
        if (obj == nullptr || ! obj->hasProperty ("steps") || ! obj->hasProperty ("notes"))
            return false;

        prepare ((int) obj->getProperty ("steps"));

        clear();

        const auto noteLists = obj->getProperty ("notes").getArrayElements ();
        for (int i = 0; i < noteLists.size() && i < numSteps; ++i)
        {
            const auto notesAtStep = noteLists[i].getArrayElements ();
            for (const auto& v : notesAtStep)
            {
                const auto n = v.getArrayElements ();
                if (n.size() >= 1)
                    addNote (i, (int) n[0], n.size() >= 2 ? (float) n[1] : 0.8f,
                             n.size() >= 3 ? (float) n[2] : 1.0f);
            }
        }
        return true;
    }

private:
    int numSteps = defaultNumSteps;
    std::vector<std::vector<StepNote>> steps;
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