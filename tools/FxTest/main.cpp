#include "PluginProcessor.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include <cmath>
#include <cstdio>
#include <vector>

namespace
{
constexpr double kSampleRate = 44100.0;
constexpr double kBpm = 120.0;
constexpr int kBlockSize = 4096;
const double kSamplesPerStep = kSampleRate * 60.0 / kBpm / 4.0; // 5512.5
const double kCycleSamples = 16.0 * kSamplesPerStep;            // 88200

int failures = 0;

void check (bool ok, const char* what)
{
    if (! ok)
    {
        std::printf ("FAIL: %s\n", what);
        ++failures;
    }
}

//==============================================================================
/** Minimal playhead: fixed tempo, always "playing", ppq advancing per block. */
class TestPlayHead : public juce::AudioPlayHead
{
public:
    juce::Optional<juce::AudioPlayHead::PositionInfo> getPosition() const override
    {
        juce::AudioPlayHead::PositionInfo info;
        info.setIsPlaying (playing);
        info.setBpm (bpm);
        info.setPpqPosition (ppq);
        return info;
    }

    bool playing = true;
    double bpm = kBpm;
    double ppq = 0.0;
};

//==============================================================================
struct Event
{
    int pos = 0;
    bool isOn = false;
    int pitch = 0;
    int velocity = 0;
};

void setParam (IHaveNoIdeasProcessor& proc, const char* id, float value)
{
    if (auto* p = dynamic_cast<juce::RangedAudioParameter*> (proc.getAPVTS().getParameter (id)))
        p->setValueNotifyingHost (p->convertTo0to1 (value));
}

void resetFx (IHaveNoIdeasProcessor& proc)
{
    setParam (proc, IHaveNoIdeasProcessor::paramFxSwing, 0.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxGate, 100.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxVelAmount, 100.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxHumanize, 0.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxProbability, 100.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxOctave, 0.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxRangeLow, 0.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxRangeHigh, 0.0f);
}

/** Run the processor for the given number of blocks and collect MIDI events
 *  with absolute sample positions. */
std::vector<Event> runBlocks (IHaveNoIdeasProcessor& proc, TestPlayHead& ph, int blocks)
{
    std::vector<Event> events;

    for (int b = 0; b < blocks; ++b)
    {
        juce::AudioBuffer<float> buffer (2, kBlockSize);
        juce::MidiBuffer midi;
        proc.processBlock (buffer, midi);

        for (const auto meta : midi)
        {
            const auto message = meta.getMessage();
            if (! message.isNoteOn() && ! message.isNoteOff())
                continue;

            events.push_back ({ b * kBlockSize + meta.samplePosition,
                                message.isNoteOn(),
                                message.getNoteNumber(),
                                message.getVelocity() });
        }

        ph.ppq += kBlockSize * ph.bpm / 60.0 / kSampleRate;
    }

    return events;
}

/** Stop the transport for one block so the engine resets its phase. */
void stopAndReset (IHaveNoIdeasProcessor& proc, TestPlayHead& ph)
{
    ph.playing = false;
    juce::AudioBuffer<float> buffer (2, kBlockSize);
    juce::MidiBuffer midi;
    proc.processBlock (buffer, midi);
    ph.playing = true;
}

/** The demo pattern: step -> pitch (all gate 1.0). */
const std::vector<std::pair<int, int>>& demoSteps()
{
    static const std::vector<std::pair<int, int>> demo = {
        { 0, 36 }, { 2, 36 }, { 3, 39 }, { 4, 36 }, { 6, 34 },
        { 8, 36 }, { 10, 36 }, { 11, 43 }, { 12, 34 }, { 14, 31 }
    };
    return demo;
}

std::vector<Event> noteOnsInFirstCycle (const std::vector<Event>& events)
{
    std::vector<Event> ons;
    for (const auto& e : events)
        if (e.isOn && e.pos < kCycleSamples)
            ons.push_back (e);
    return ons;
}
} // namespace

int main ()
{
    IHaveNoIdeasProcessor proc;
    TestPlayHead ph;
    proc.setPlayHead (&ph);
    proc.setRateAndBufferSizeDetails (kSampleRate, kBlockSize); // hosts do this; without it getSampleRate() stays 0
    proc.prepareToPlay (kSampleRate, kBlockSize);

    // 1) Baseline: all ten demo notes fire on their steps.
    resetFx (proc);
    stopAndReset (proc, ph);
    auto events = runBlocks (proc, ph, 25);
    auto ons = noteOnsInFirstCycle (events);

    check (ons.size() == demoSteps().size(), "baseline: note count");
    for (size_t i = 0; i < ons.size() && i < demoSteps().size(); ++i)
    {
        const auto expectedPos = demoSteps()[i].first * kSamplesPerStep;
        check (std::abs (ons[i].pos - expectedPos) <= 3.0, "baseline: note position");
        check (ons[i].pitch == demoSteps()[i].second, "baseline: pitch");
    }

    // Baseline note-offs (gate 100%) all defer across block boundaries and
    // fire at offset 0 of the next block.
    {
        bool allDeferred = true;
        int offCount = 0;
        for (const auto& e : events)
            if (! e.isOn && e.pos < kCycleSamples + kBlockSize)
            {
                ++offCount;
                if (e.pos % kBlockSize != 0)
                    allDeferred = false;
            }
        check (offCount >= 10, "baseline: note-off count");
        check (allDeferred, "baseline: note-offs deferred to block start");
    }

    // 2) Octave +1 shifts every note up an octave.
    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxOctave, 1.0f);
    stopAndReset (proc, ph);
    ons = noteOnsInFirstCycle (runBlocks (proc, ph, 25));
    check (ons.size() == demoSteps().size(), "octave: note count");
    for (size_t i = 0; i < ons.size() && i < demoSteps().size(); ++i)
        check (ons[i].pitch == demoSteps()[i].second + 12, "octave: pitch shifted");

    // 3) Probability: 0% plays nothing, 100% plays everything.
    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxProbability, 0.0f);
    stopAndReset (proc, ph);
    check (noteOnsInFirstCycle (runBlocks (proc, ph, 25)).empty(), "probability 0%: silence");

    resetFx (proc);
    stopAndReset (proc, ph);
    check (noteOnsInFirstCycle (runBlocks (proc, ph, 25)).size() == demoSteps().size(),
           "probability 100%: all notes");

    // 4) Range filter: high = C2 keeps only pitches <= 36; low = E2 keeps only >= 40.
    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxRangeHigh, 1.0f); // C2
    stopAndReset (proc, ph);
    {
        auto filtered = noteOnsInFirstCycle (runBlocks (proc, ph, 25));
        check (filtered.size() == 8, "range high C2: note count");
        for (const auto& e : filtered)
            check (e.pitch <= 36, "range high C2: pitch");
    }

    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxRangeLow, 5.0f); // E2
    stopAndReset (proc, ph);
    {
        auto filtered = noteOnsInFirstCycle (runBlocks (proc, ph, 25));
        check (filtered.size() == 1 && filtered[0].pitch == 43, "range low E2: only G2 remains");
    }

    // 5) Gate 10%: note-offs land shortly after the note-on inside the same
    //    block (relative offset > 100), unlike the baseline (offset 0).
    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxGate, 10.0f);
    stopAndReset (proc, ph);
    {
        auto evs = runBlocks (proc, ph, 25);
        int earlyOffs = 0;
        for (const auto& e : evs)
            if (! e.isOn && e.pos < kCycleSamples && (e.pos % kBlockSize) > 100)
                ++earlyOffs;
        check (earlyOffs >= 8, "gate 10%: offs inside the block");
    }

    // 6) Velocity: 0% silences dynamics (everything at minimum), 150% +
    //    humanize spreads velocities apart.
    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxVelAmount, 0.0f);
    stopAndReset (proc, ph);
    {
        auto filtered = noteOnsInFirstCycle (runBlocks (proc, ph, 25));
        bool allMinimum = true;
        for (const auto& e : filtered)
            if (e.velocity > 2)
                allMinimum = false;
        check (allMinimum, "velocity 0%: all notes minimal");
    }

    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxVelAmount, 150.0f);
    setParam (proc, IHaveNoIdeasProcessor::paramFxHumanize, 100.0f);
    stopAndReset (proc, ph);
    {
        auto filtered = noteOnsInFirstCycle (runBlocks (proc, ph, 25));
        int minVel = 127, maxVel = 0;
        for (const auto& e : filtered)
        {
            minVel = std::min (minVel, e.velocity);
            maxVel = std::max (maxVel, e.velocity);
            check (e.velocity >= 1 && e.velocity <= 127, "velocity: in range");
        }
        check (maxVel - minVel >= 8, "velocity+humanize: spread");
    }

    // 7) Swing 60%: odd steps fire 0.3 * samplesPerStep late (1653.75),
    //    even steps stay on the grid. Step 11's delayed position crosses a
    //    block boundary and must be deferred without timing loss.
    resetFx (proc);
    setParam (proc, IHaveNoIdeasProcessor::paramFxSwing, 60.0f);
    stopAndReset (proc, ph);
    {
        auto evs = runBlocks (proc, ph, 25);
        const double delay = 0.3 * kSamplesPerStep;

        for (const auto& e : noteOnsInFirstCycle (evs))
        {
            // Pitch 36 occurs on several steps — accept any of their positions.
            bool matches = false;
            for (const auto& [step, pitch] : demoSteps())
                if (pitch == e.pitch)
                {
                    const double ideal = step * kSamplesPerStep + ((step % 2) ? delay : 0.0);
                    if (std::abs (e.pos - ideal) <= 3.0)
                        matches = true;
                }
            check (matches, "swing 60%: note position");
        }

        // The two odd-step notes (39 on step 3, 43 on step 11) must be late.
        bool foundLate39 = false, foundLate43 = false;
        for (const auto& e : noteOnsInFirstCycle (evs))
        {
            if (e.pitch == 39 && std::abs (e.pos - (3 * kSamplesPerStep + delay)) <= 3.0)
                foundLate39 = true;
            if (e.pitch == 43 && std::abs (e.pos - (11 * kSamplesPerStep + delay)) <= 3.0)
                foundLate43 = true;
        }
        check (foundLate39, "swing: step 3 delayed");
        check (foundLate43, "swing: step 11 delayed across block boundary");
    }

    // 8) User preset round trip: save, destroy, load back, delete.
    {
        const auto presetName = juce::String ("FxTest Round Trip");

        resetFx (proc);
        proc.saveUserPreset (presetName);
        bool found = false;
        for (const auto& n : proc.getUserPresetNames())
            if (n == presetName)
                found = true;
        check (found, "preset: saved file listed");

        setParam (proc, IHaveNoIdeasProcessor::paramFxSwing, 33.0f);
        proc.clearPattern();
        check (proc.snapshotPattern().countNotes() == 0, "preset: pattern cleared");

        check (proc.loadUserPreset (presetName), "preset: load succeeds");
        check (proc.snapshotPattern().countNotes() >= 10, "preset: pattern restored");

        if (const auto* v = proc.getAPVTS().getRawParameterValue (IHaveNoIdeasProcessor::paramFxSwing))
            check (std::abs (v->load (std::memory_order_relaxed)) < 0.001f, "preset: fx param restored");

        proc.deleteUserPreset (presetName);
        found = false;
        for (const auto& n : proc.getUserPresetNames())
            if (n == presetName)
                found = true;
        check (! found, "preset: deleted");
    }

    // 9) Steps resize: the music is tiled into the new length, not wiped.
    resetFx (proc);
    stopAndReset (proc, ph);
    setParam (proc, IHaveNoIdeasProcessor::paramPatternSteps, 16.0f);
    check (proc.getPatternNumSteps() == 16, "steps: set to 16");
    check (proc.snapshotPattern().countNotes() == 10, "steps: demo pattern intact at 16");

    setParam (proc, IHaveNoIdeasProcessor::paramPatternSteps, 32.0f);
    check (proc.getPatternNumSteps() == 32, "steps: resized to 32");
    check (proc.snapshotPattern().countNotes() == 20, "steps: 16->32 tiles the pattern");

    setParam (proc, IHaveNoIdeasProcessor::paramPatternSteps, 8.0f);
    check (proc.getPatternNumSteps() == 8, "steps: resized to 8");
    check (proc.snapshotPattern().countNotes() == 5, "steps: 32->8 keeps the first part");

    // 10) Random+ / Progress grow the pattern by one bar, undoable.
    setParam (proc, IHaveNoIdeasProcessor::paramPatternSteps, 16.0f);
    const size_t notesBefore = proc.snapshotPattern().countNotes();

    proc.randomizePatternExtend();
    check (proc.getPatternNumSteps() == 20, "Random+: grew to 20 steps");
    check (proc.snapshotPattern().countNotes() >= notesBefore, "Random+: drawn notes kept");
    proc.undoPattern();
    check (proc.getPatternNumSteps() == 16, "Random+: undo restores the length");

    proc.progressPatternExtend();
    check (proc.getPatternNumSteps() == 20, "Progress: grew to 20 steps");
    {
        bool newBarHasNotes = false;
        for (int s = 16; s < 20; ++s)
            if (! proc.snapshotPattern().getNotesForStep (s).empty())
                newBarHasNotes = true;
        check (newBarHasNotes, "Progress: new bar developed from the last bar");
    }
    proc.undoPattern();
    check (proc.getPatternNumSteps() == 16, "Progress: undo restores the length");

    // 11) Applying a style keeps a consistent length and syncs the parameter.
    proc.applyStylePreset (1); // Acid: 16 steps
    check (proc.getPatternNumSteps() == 16, "style: length applied");
    if (const auto* v = proc.getAPVTS().getRawParameterValue (IHaveNoIdeasProcessor::paramPatternSteps))
        check (std::abs (v->load (std::memory_order_relaxed) - 16.0f) < 0.001f,
               "style: steps parameter synced");

    if (failures == 0)
        std::printf ("FX TEST OK\n");
    else
        std::printf ("FX TEST FAILED: %d\n", failures);

    return failures == 0 ? 0 : 1;
}