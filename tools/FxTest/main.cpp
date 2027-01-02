#include "PluginEditor.h"
#include "PluginProcessor.h"

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <thread>
#include <utility>
#include <vector>

// Headless regression test for the sequencer engine, the processor's state,
// undo and preset handling, and the editor.
//
// The engine is driven through processBlock with a fake playhead and its MIDI
// output is compared with the host's 16th grid. The editor is created without
// a window: its components are driven directly and painted off-screen. User
// presets go to a temporary folder that is removed at the end.
//
// Every check that does not hold prints a FAIL line; the last line is
// "N / N checks passed" and the exit code is 0 only when all of them passed.

//==============================================================================
// The program's operator new, replaced so that a test can count the calls a
// thread makes while it asks for that (Host::countNewCalls does, around
// processBlock). Memory taken with malloc directly does not come through
// here: juce::Array, juce::MidiBuffer and juce::AudioBuffer grow that way,
// and what they take is not seen.
namespace
{
thread_local bool countingNewCalls = false;
thread_local int newCallsCounted = 0;
} // namespace

void* operator new (std::size_t size)
{
    if (countingNewCalls)
        ++newCallsCounted;

    if (auto* memory = std::malloc (size > 0 ? size : 1))
        return memory;

    throw std::bad_alloc();
}

void* operator new[] (std::size_t size)  { return operator new (size); }

// (GCC, once it has inlined these, takes free() on memory that came from the
// operator new above for a mismatch.)
JUCE_BEGIN_IGNORE_WARNINGS_GCC_LIKE ("-Wmismatched-new-delete")
void operator delete (void* memory) noexcept                 { std::free (memory); }
void operator delete[] (void* memory) noexcept               { std::free (memory); }
void operator delete (void* memory, std::size_t) noexcept    { std::free (memory); }
void operator delete[] (void* memory, std::size_t) noexcept  { std::free (memory); }
JUCE_END_IGNORE_WARNINGS_GCC_LIKE

//==============================================================================
namespace
{
using Processor = IHaveNoIdeasProcessor;

constexpr double kSampleRate = 44100.0;
constexpr double kBpm = 120.0;
constexpr int kBlockSize = 4096;
const double kSamplesPerStep = kSampleRate * 60.0 / kBpm / 4.0; // 5512.5
const double kCycleSamples = 16.0 * kSamplesPerStep;            // 88200

int checksRun = 0;
int failures = 0;

void check (bool ok, const juce::String& what)
{
    ++checksRun;

    if (! ok)
    {
        std::printf ("FAIL: %s\n", what.toRawUTF8());
        std::fflush (stdout); // so that the line is there even if a later check brings the program down
        ++failures;
    }
}

//==============================================================================
/** The host's transport as the plug-in sees it. */
class TestPlayHead : public juce::AudioPlayHead
{
public:
    juce::Optional<juce::AudioPlayHead::PositionInfo> getPosition() const override
    {
        juce::AudioPlayHead::PositionInfo info;

        if (timeOnly) // all the Standalone app's playhead reports
        {
            info.setTimeInSamples (0);
            info.setTimeInSeconds (0.0);
            return info;
        }

        info.setIsPlaying (playing);

        if (hasBpm)
            info.setBpm (bpm);

        if (hasPpq)
            info.setPpqPosition (ppq);

        if (looping)
        {
            info.setIsLooping (true);
            info.setLoopPoints (juce::AudioPlayHead::LoopPoints { loopStart, loopEnd });
        }

        return info;
    }

    bool playing = true;
    bool hasBpm = true;
    bool hasPpq = true;
    bool looping = false;
    bool timeOnly = false;
    double bpm = kBpm;
    double ppq = 0.0;
    double loopStart = 0.0;
    double loopEnd = 4.0;
};

//==============================================================================
struct Event
{
    std::int64_t pos = 0; // in samples since the host started
    bool isOn = false;
    int pitch = 0;
    int velocity = 0;
    int channel = 0;
    double ppq = 0.0;     // the host's song position at the event
    double bpm = 0.0;
};

void setParam (Processor& proc, const char* id, float value)
{
    if (auto* p = proc.getAPVTS().getParameter (id))
        p->setValueNotifyingHost (p->convertTo0to1 (value));
}

float getParam (Processor& proc, const char* id)
{
    if (const auto* v = proc.getAPVTS().getRawParameterValue (id))
        return v->load (std::memory_order_relaxed);

    return -999.0f;
}

int getIntParam (Processor& proc, const char* id)
{
    return juce::roundToInt (getParam (proc, id));
}

void resetFx (Processor& proc)
{
    setParam (proc, Processor::paramFxSwing, 0.0f);
    setParam (proc, Processor::paramFxGate, 100.0f);
    setParam (proc, Processor::paramFxVelAmount, 100.0f);
    setParam (proc, Processor::paramFxHumanize, 0.0f);
    setParam (proc, Processor::paramFxProbability, 100.0f);
    setParam (proc, Processor::paramFxOctave, 0.0f);
    setParam (proc, Processor::paramFxRangeLow, 0.0f);
    setParam (proc, Processor::paramFxRangeHigh, 0.0f);
}

//==============================================================================
/** A host: calls processBlock, moves the song position on and collects the
 *  note events with their sample position and song position. */
class Host
{
public:
    Host (Processor& p, double rate, int maxBlockSize = 8192)
        : processor (p), sampleRate (rate)
    {
        processor.setPlayHead (&playHead);
        processor.setRateAndBufferSizeDetails (rate, maxBlockSize); // hosts do this; without it getSampleRate() stays 0
        processor.prepareToPlay (rate, maxBlockSize);
        buffer.setSize (2, maxBlockSize);
        midi.ensureSize (1 << 14);
    }

    ~Host()
    {
        processor.setPlayHead (nullptr);
    }

    double samplesPerBeat() const
    {
        return sampleRate * 60.0 / playHead.bpm;
    }

    /** Moves the song position (a start position, or a seek). */
    void setPpq (double ppq)
    {
        playHead.ppq = ppq;
        ppqAtStart = ppq;
        samplesSinceStart = 0;
    }

    void block (int numSamples)
    {
        if (playHead.looping && loopEndsBlock && playHead.playing)
        {
            // This kind of host ends its block at the loop end and starts
            // the next one at the loop start.
            const auto untilLoopEnd = static_cast<int> (std::llround ((playHead.loopEnd - playHead.ppq) * samplesPerBeat()));

            if (untilLoopEnd <= 0)
                playHead.ppq = playHead.loopStart;
            else if (untilLoopEnd < numSamples)
                numSamples = untilLoopEnd;
        }

        buffer.setSize (2, numSamples, false, false, true);

        // What the host left in the buffer: the plug-in has to overwrite it.
        if (captureAudio && numSamples > 0)
            for (int channel = 0; channel < 2; ++channel)
                juce::FloatVectorOperations::fill (buffer.getWritePointer (channel), 0.123f, numSamples);

        midi.clear();

        newCallsCounted = 0;
        countingNewCalls = countNewCalls;

        if (bypassed)
            processor.processBlockBypassed (buffer, midi);
        else
            processor.processBlock (buffer, midi);

        countingNewCalls = false;
        newCalls += newCallsCounted;
        ++blocks;

        for (const auto meta : midi)
        {
            if (meta.samplePosition < 0 || meta.samplePosition >= juce::jmax (1, numSamples))
                ++eventsOutsideBlock;

            const auto message = meta.getMessage();
            if (! message.isNoteOn() && ! message.isNoteOff())
                continue;

            Event e;
            e.pos = position + meta.samplePosition;
            e.isOn = message.isNoteOn();
            e.pitch = message.getNoteNumber();
            e.velocity = message.getVelocity();
            e.channel = message.getChannel();
            e.bpm = playHead.bpm;
            e.ppq = playHead.ppq + meta.samplePosition / samplesPerBeat();

            // In a loop, the loop end is the loop start.
            if (playHead.looping && e.ppq >= playHead.loopEnd - 0.5 / samplesPerBeat())
                e.ppq -= playHead.loopEnd - playHead.loopStart;

            if (onEvent != nullptr)
                onEvent (e);

            if (keepEvents)
                events.push_back (e);
        }

        if (captureAudio)
            for (int i = 0; i < numSamples; ++i)
                audio.push_back (buffer.getSample (0, i));

        position += numSamples;

        if (! playHead.playing || positionStands)
            return;

        samplesSinceStart += numSamples;

        // Hosts either add up the position block by block, or derive it
        // from the sample count; the two round differently.
        if (exactPpq)
            playHead.ppq = ppqAtStart + static_cast<double> (samplesSinceStart) / samplesPerBeat();
        else
            playHead.ppq += numSamples / samplesPerBeat();

        if (playHead.looping)
        {
            if (loopEndsBlock)
            {
                if (playHead.ppq >= playHead.loopEnd - 1.0e-9)
                    playHead.ppq = playHead.loopStart;
            }
            else
            {
                while (playHead.ppq >= playHead.loopEnd)
                    playHead.ppq -= playHead.loopEnd - playHead.loopStart;
            }
        }
    }

    void run (std::int64_t numSamples, int blockSize)
    {
        const auto end = position + numSamples;

        while (position < end)
            block (static_cast<int> (juce::jmin (static_cast<std::int64_t> (blockSize), end - position)));
    }

    /** Block sizes 1..maxBlockSize in a fixed pseudo-random order. */
    void runIrregular (std::int64_t numSamples, juce::Random& random, int maxBlockSize)
    {
        const auto end = position + numSamples;

        while (position < end)
            block (static_cast<int> (juce::jmin (static_cast<std::int64_t> (1 + random.nextInt (maxBlockSize)), end - position)));
    }

    /** Stops the transport and gives the plug-in two blocks to end its notes. */
    void stop (int blockSize = 256)
    {
        playHead.playing = false;
        block (blockSize);
        block (blockSize);
    }

    /** Loudest sample of the last half second of `seconds` more of processing. */
    float levelAtEndOf (double seconds)
    {
        captureAudio = true;
        audio.clear();
        run (static_cast<std::int64_t> (sampleRate * seconds), 512);
        captureAudio = false;

        float level = 0.0f;
        const auto from = audio.size() - juce::jmin (audio.size(), static_cast<size_t> (sampleRate * 0.5));

        for (size_t i = from; i < audio.size(); ++i)
            level = juce::jmax (level, std::isfinite (audio[i]) ? std::abs (audio[i]) : 1000.0f);

        return level;
    }

    Processor& processor;
    TestPlayHead playHead;
    const double sampleRate;

    std::int64_t position = 0;
    std::vector<Event> events;
    std::function<void (const Event&)> onEvent;
    bool keepEvents = true;
    int eventsOutsideBlock = 0; // events not inside [0, block length)

    bool bypassed = false;
    bool loopEndsBlock = false;
    bool exactPpq = false;
    bool positionStands = false; // the host says it plays, but its song position does not move

    bool countNewCalls = false;  // count the calls of operator new made inside the plug-in's block
    int newCalls = 0;
    int blocks = 0;

    bool captureAudio = false;
    std::vector<float> audio;

private:
    double ppqAtStart = 0.0;
    std::int64_t samplesSinceStart = 0;
    juce::AudioBuffer<float> buffer;
    juce::MidiBuffer midi;
};

//==============================================================================
juce::MemoryBlock stateBlob (const juce::String& text, bool withTerminator = true)
{
    juce::MemoryBlock data;
    data.append (text.toRawUTF8(), text.getNumBytesAsUTF8());

    if (withTerminator)
    {
        const char terminator = 0;
        data.append (&terminator, 1);
    }

    return data;
}

void loadStateText (Processor& proc, const juce::String& text)
{
    const auto data = stateBlob (text);
    proc.setStateInformation (data.getData(), static_cast<int> (data.getSize()));
}

/** A state that holds a pattern and nothing else (parameters stay as they are). */
juce::String wrapPattern (const juce::String& patternJson, const juce::String& extra = {})
{
    return "{\"pattern\": " + juce::JSON::toString (juce::var (patternJson), true) + extra + "}";
}

juce::String paramsField (const juce::String& paramElements)
{
    return ", \"params\": " + juce::JSON::toString (juce::var ("<PARAMETERS>" + paramElements + "</PARAMETERS>"), true);
}

void loadPattern (Processor& proc, const ihni::Pattern& pattern)
{
    loadStateText (proc, wrapPattern (pattern.toJson()));
}

/** Step s holds the single pitch base + s, so a pitch names its step. */
ihni::Pattern stepNamedPattern (int steps, int base = 40)
{
    ihni::Pattern p;
    p.prepare (steps);

    for (int s = 0; s < steps; ++s)
        p.addNote (s, base + s, 0.8f, 1.0f);

    return p;
}

/** Up to three notes per step with different gates, some pitches on consecutive steps. */
ihni::Pattern chordPattern()
{
    ihni::Pattern p;
    p.prepare (16);

    for (int s = 0; s < 16; ++s)
    {
        p.addNote (s, 36 + (s % 3), 0.8f, 1.0f);
        p.addNote (s, 48 + (s % 5), 0.7f, 0.6f);

        if (s % 4 == 0)
            p.addNote (s, 60, 0.9f, 1.0f);
    }

    return p;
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
        if (e.isOn && static_cast<double> (e.pos) < kCycleSamples)
            ons.push_back (e);
    return ons;
}

//==============================================================================
struct Balance
{
    int ons = 0;
    int offs = 0;
    int stuck = 0;       // note-ons that never got their note-off
    int orphanOffs = 0;  // note-offs for a pitch that was not sounding
    int overlapOns = 0;  // note-ons for a pitch that was still sounding

    bool isClean() const { return stuck == 0 && orphanOffs == 0 && overlapOns == 0 && ons == offs; }
};

Balance countBalance (const std::vector<Event>& events)
{
    Balance b;
    std::map<int, int> sounding;

    for (const auto& e : events)
    {
        auto& count = sounding[e.pitch];

        if (e.isOn)
        {
            ++b.ons;
            if (count > 0)
                ++b.overlapOns;
            ++count;
        }
        else
        {
            ++b.offs;
            if (count > 0)
                --count;
            else
                ++b.orphanOffs;
        }
    }

    for (const auto& entry : sounding)
        b.stuck += entry.second;

    return b;
}

juce::String describe (const Balance& b)
{
    return juce::String (b.ons) + " on / " + juce::String (b.offs) + " off, " + juce::String (b.stuck) + " stuck, "
           + juce::String (b.orphanOffs) + " note-offs without a note, " + juce::String (b.overlapOns) + " note-ons over a sounding note";
}

/** Length of every finished note in samples, in the order the notes ended. */
std::vector<std::int64_t> noteLengths (const std::vector<Event>& events)
{
    std::vector<std::int64_t> lengths;
    std::map<int, std::int64_t> startOf;

    for (const auto& e : events)
    {
        if (e.isOn)
        {
            startOf[e.pitch] = e.pos;
        }
        else if (const auto it = startOf.find (e.pitch); it != startOf.end())
        {
            lengths.push_back (e.pos - it->second);
            startOf.erase (it);
        }
    }

    return lengths;
}

/** How the notes of a run follow each other, in the order in which the
 *  plug-in wrote the events (on one sample, that order is what a synth hears). */
struct NoteOrder
{
    int noteOns = 0;
    int overSoundingNote = 0; // note-ons that arrive while a note of an earlier step still sounds
    int notHandedOver = 0;    // note-offs with a later note-on that is not on their own sample
};

NoteOrder examineNoteOrder (const std::vector<Event>& events)
{
    NoteOrder result;
    std::map<int, std::int64_t> sounding; // pitch -> where its note began

    for (size_t i = 0; i < events.size(); ++i)
    {
        const auto& e = events[i];

        if (e.isOn)
        {
            ++result.noteOns;

            bool earlierNoteSounds = false;
            for (const auto& held : sounding)
                earlierNoteSounds = earlierNoteSounds || held.second != e.pos;

            if (earlierNoteSounds)
                ++result.overSoundingNote;

            sounding[e.pitch] = e.pos;
            continue;
        }

        sounding.erase (e.pitch);

        for (size_t next = i + 1; next < events.size(); ++next)
            if (events[next].isOn)
            {
                if (events[next].pos != e.pos)
                    ++result.notHandedOver;

                break;
            }
    }

    return result;
}

/** Counts the notes of a one-note-per-step line that do not last
 *  `nominalLength` samples, or up to the next note-on where that comes first.
 *  A note may be one sample short, never long. The last note is left out. */
int countWrongLengths (const std::vector<Event>& events, std::int64_t nominalLength, int& notes)
{
    int wrong = 0;

    for (size_t i = 0; i < events.size(); ++i)
    {
        if (! events[i].isOn)
            continue;

        std::int64_t nextOn = -1, off = -1;

        for (size_t later = i + 1; later < events.size() && (nextOn < 0 || off < 0); ++later)
        {
            if (events[later].isOn && nextOn < 0)
                nextOn = events[later].pos;

            if (! events[later].isOn && events[later].pitch == events[i].pitch && off < 0)
                off = events[later].pos;
        }

        if (nextOn < 0)
            break;

        const auto expected = juce::jmin (nominalLength, nextOn - events[i].pos);
        const auto length = off - events[i].pos;
        ++notes;

        if (off < 0 || length > expected || length < expected - 1)
            ++wrong;
    }

    return wrong;
}

int wrapStep (std::int64_t stepNumber, int patternLength)
{
    const auto length = static_cast<std::int64_t> (patternLength);
    return static_cast<int> (((stepNumber % length) + length) % length);
}

/** How the note-ons of a stepNamedPattern sit on the host's 16th grid. */
struct GridResult
{
    int noteOns = 0;
    int onHostStep = 0;   // note-ons that carry the pitch of the step the host is on
    int offGrid = 0;      // note-ons more than one sample away from their step's place
    std::map<std::int64_t, int> playsPerStep;

    bool isLocked() const { return noteOns > 0 && onHostStep == noteOns && offGrid == 0; }
};

GridResult compareWithGrid (const std::vector<Event>& events, double sampleRate, int patternLength,
                            double swingInSteps = 0.0, size_t firstEvent = 0, int basePitch = 40)
{
    GridResult result;

    for (size_t i = firstEvent; i < events.size(); ++i)
    {
        const auto& e = events[i];
        if (! e.isOn)
            continue;

        const double samplesPerStep = sampleRate * 60.0 / e.bpm / 4.0;
        const double stepPos = e.ppq * 4.0;
        const auto nearest = static_cast<std::int64_t> (std::floor (stepPos + 0.5));

        // The step whose place (odd 16ths late by the swing) is nearest.
        std::int64_t step = nearest;
        double distance = 1.0e9;

        for (const auto candidate : { nearest - 1, nearest, nearest + 1 })
        {
            const double place = static_cast<double> (candidate) + ((candidate % 2) != 0 ? swingInSteps : 0.0);

            if (std::abs (stepPos - place) < distance)
            {
                distance = std::abs (stepPos - place);
                step = candidate;
            }
        }

        ++result.noteOns;
        ++result.playsPerStep[step];

        if (distance * samplesPerStep > 1.0)
            ++result.offGrid;

        if (e.pitch == basePitch + wrapStep (step, patternLength))
            ++result.onHostStep;
    }

    return result;
}

juce::String describe (const GridResult& g)
{
    return juce::String (g.noteOns) + " note-ons, " + juce::String (g.onHostStep) + " on the host's step, "
           + juce::String (g.offGrid) + " more than a sample off";
}

//==============================================================================
juce::String patternJson (Processor& proc)
{
    return proc.snapshotPattern().toJson();
}

/** All parameter values (normalised), for comparing two moments or two instances. */
juce::String parameterValues (Processor& proc)
{
    juce::String values;

    for (auto* parameter : proc.getParameters())
        values << juce::String (parameter->getValue(), 5) << ",";

    return values;
}

/** Presses Undo until nothing is left and says how often that was. */
int undoDepth (Processor& proc)
{
    int depth = 0;

    while (proc.canUndo() && depth < 1000)
    {
        proc.undoPattern();
        ++depth;
    }

    return depth;
}

juce::MemoryBlock saveState (Processor& proc)
{
    juce::MemoryBlock data;
    proc.getStateInformation (data);
    return data;
}

juce::String stateText (Processor& proc)
{
    const auto data = saveState (proc);
    const auto* text = static_cast<const char*> (data.getData());
    size_t length = 0;

    while (length < data.getSize() && text[length] != 0)
        ++length;

    return juce::String::fromUTF8 (text, static_cast<int> (length));
}

int mostNotesInAStep (const ihni::Pattern& pattern)
{
    int most = 0;

    for (int step = 0; step < pattern.getNumSteps(); ++step)
        most = juce::jmax (most, static_cast<int> (pattern.getNotesForStep (step).size()));

    return most;
}

int countRepeatedPitches (const ihni::Pattern& pattern)
{
    int repeated = 0;

    for (int step = 0; step < pattern.getNumSteps(); ++step)
    {
        const auto& notes = pattern.getNotesForStep (step);

        for (size_t i = 0; i < notes.size(); ++i)
            for (size_t j = i + 1; j < notes.size(); ++j)
                if (notes[i].pitch == notes[j].pitch)
                    ++repeated;
    }

    return repeated;
}

/** Every note and every parameter holds a finite value inside its range. */
bool allValuesInRange (Processor& proc)
{
    const auto pattern = proc.snapshotPattern();

    for (int step = 0; step < pattern.getNumSteps(); ++step)
        for (const auto& note : pattern.getNotesForStep (step))
            if (! std::isfinite (note.velocity) || ! std::isfinite (note.gate) || note.pitch < 0 || note.pitch > 127
                || note.velocity < 0.0f || note.velocity > 1.0f || note.gate <= 0.0f || note.gate > 1.0f)
                return false;

    for (auto* parameter : proc.getParameters())
        if (! std::isfinite (parameter->getValue()) || parameter->getValue() < 0.0f || parameter->getValue() > 1.0f)
            return false;

    return true;
}

/** Three edits in the undo history and a few settings away from their defaults. */
void prime (Processor& proc)
{
    proc.pushUndo();
    proc.toggleNoteAt (3, 50);
    proc.pushUndo();
    proc.toggleNoteAt (4, 51);
    proc.pushUndo();
    proc.toggleNoteAt (5, 52);

    setParam (proc, Processor::paramFxSwing, 33.0f);
    setParam (proc, Processor::paramFxOctave, 1.0f);
    setParam (proc, Processor::paramGenRoot, 5.0f);
}

/** A host state exactly as v0.7.0 wrote it (24 steps, a note on step 5 at
 *  pitch 61, Swing 41, Root G). v0.7.0 preset files hold the same text. Both
 *  end with a NUL, which is added where the text is used. */
const char* const v070StateText =
    R"v070({"pattern": "{\"steps\": 24, \"notes\": [[[36, 1.0, 1.0]], [], [[36, 0.600000023841858, 1.0]], [[39,)v070"
    R"v070( 0.800000011920929, 1.0]], [[36, 0.899999976158142, 1.0]], [[61, 0.850000023841858, 1.0]], [[34, 0.6)v070"
    R"v070(99999988079071, 1.0]], [], [[36, 1.0, 1.0]], [], [[36, 0.600000023841858, 1.0]], [[43, 0.75, 1.0]], )v070"
    R"v070([[34, 0.800000011920929, 1.0]], [], [[31, 0.899999976158142, 1.0]], [], [[36, 1.0, 1.0]], [], [[36, )v070"
    R"v070(0.600000023841858, 1.0]], [[39, 0.800000011920929, 1.0]], [[36, 0.899999976158142, 1.0]], [], [[34, )v070"
    R"v070(0.699999988079071, 1.0]], []]}", "params": "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n\r\n<PARAM)v070"
    R"v070(ETERS>\r\n  <PARAM id=\"fxGate\" value=\"100.0\"/>\r\n  <PARAM id=\"fxHumanize\" value=\"0.0\"/>\r\n)v070"
    R"v070(  <PARAM id=\"fxOctave\" value=\"0.0\"/>\r\n  <PARAM id=\"fxProbability\" value=\"100.0\"/>\r\n  <PA)v070"
    R"v070(RAM id=\"fxRangeHigh\" value=\"0.0\"/>\r\n  <PARAM id=\"fxRangeLow\" value=\"0.0\"/>\r\n  <PARAM id=)v070"
    R"v070(\"fxSwing\" value=\"41.0\"/>\r\n  <PARAM id=\"fxVelAmount\" value=\"100.0\"/>\r\n  <PARAM id=\"genIn)v070"
    R"v070(tensity\" value=\"1.0\"/>\r\n  <PARAM id=\"genRoot\" value=\"7.0\"/>\r\n  <PARAM id=\"genScale\" val)v070"
    R"v070(ue=\"0.0\"/>\r\n  <PARAM id=\"genStyle\" value=\"0.0\"/>\r\n  <PARAM id=\"patternSteps\" value=\"24.)v070"
    R"v070(0\"/>\r\n  <PARAM id=\"previewCutoff\" value=\"2999.999755859375\"/>\r\n  <PARAM id=\"previewEnabled)v070"
    R"v070(\" value=\"1.0\"/>\r\n  <PARAM id=\"previewLevel\" value=\"0.7000000476837158\"/>\r\n</PARAMETERS>\r)v070"
    R"v070(\n", "generation": 0})v070";

//==============================================================================
// 1. Demo pattern and the musical effects (44.1 kHz, 120 bpm, blocks of 4096)
//==============================================================================
void testDemoPatternAndEffects()
{
    Processor proc;
    Host host (proc, kSampleRate, kBlockSize);

    // One pass of the pattern from song position 0, after a stopped block.
    const auto play = [&]
    {
        host.stop (kBlockSize);
        host.events.clear();
        host.position = 0;
        host.setPpq (0.0);
        host.playHead.playing = true;
        host.run (25 * kBlockSize, kBlockSize);
        return host.events;
    };

    // Baseline: all ten demo notes fire on their steps.
    resetFx (proc);
    auto events = play();
    auto ons = noteOnsInFirstCycle (events);

    check (ons.size() == demoSteps().size(), "baseline: note count");
    for (size_t i = 0; i < demoSteps().size(); ++i)
    {
        const bool played = i < ons.size();
        const auto expectedPos = demoSteps()[i].first * kSamplesPerStep;
        check (played && std::abs (static_cast<double> (ons[i].pos) - expectedPos) <= 1.0, "baseline: note position");
        check (played && ons[i].pitch == demoSteps()[i].second, "baseline: pitch");
    }

    // Baseline note-offs (gate 100%): every note lasts one step, wherever
    // the block boundaries are.
    {
        const auto lengths = noteLengths (events);
        int wrong = 0;

        for (size_t i = 0; i + 1 < lengths.size(); ++i) // the last note is cut by the end of the run
            if (std::abs (static_cast<double> (lengths[i]) - kSamplesPerStep) > 1.0)
                ++wrong;

        check (lengths.size() >= 10, "baseline: note-off count");
        check (wrong == 0, "baseline: every note lasts one step (" + juce::String (wrong) + " do not)");
    }

    // Octave +1 shifts every note up an octave.
    resetFx (proc);
    setParam (proc, Processor::paramFxOctave, 1.0f);
    ons = noteOnsInFirstCycle (play());
    check (ons.size() == demoSteps().size(), "octave: note count");
    for (size_t i = 0; i < demoSteps().size(); ++i)
        check (i < ons.size() && ons[i].pitch == demoSteps()[i].second + 12, "octave: pitch shifted");

    // Probability: 0% plays nothing, 100% plays everything.
    resetFx (proc);
    setParam (proc, Processor::paramFxProbability, 0.0f);
    check (noteOnsInFirstCycle (play()).empty(), "probability 0%: silence");

    resetFx (proc);
    check (noteOnsInFirstCycle (play()).size() == demoSteps().size(), "probability 100%: all notes");

    // Range filter: high = C2 keeps only pitches <= 36; low = E2 keeps only >= 40.
    resetFx (proc);
    setParam (proc, Processor::paramFxRangeHigh, 1.0f); // C2
    {
        const auto filtered = noteOnsInFirstCycle (play());
        bool allInRange = true;
        for (const auto& e : filtered)
            allInRange = allInRange && e.pitch <= 36;

        check (filtered.size() == 8, "range high C2: note count");
        check (allInRange, "range high C2: pitch");
    }

    resetFx (proc);
    setParam (proc, Processor::paramFxRangeLow, 5.0f); // E2
    {
        const auto filtered = noteOnsInFirstCycle (play());
        check (filtered.size() == 1 && filtered[0].pitch == 43, "range low E2: only G2 remains");
    }

    // Gate 10%: every note lasts a tenth of a step.
    resetFx (proc);
    setParam (proc, Processor::paramFxGate, 10.0f);
    {
        const auto lengths = noteLengths (play());
        int wrong = 0;

        for (const auto length : lengths)
            if (std::abs (static_cast<double> (length) - 0.1 * kSamplesPerStep) > 1.0)
                ++wrong;

        check (lengths.size() >= 10 && wrong == 0, "gate 10%: notes last a tenth of a step (" + juce::String (wrong) + " do not)");
    }

    // Velocity: 0% silences dynamics (everything at minimum), 150% +
    // humanize spreads velocities apart.
    resetFx (proc);
    setParam (proc, Processor::paramFxVelAmount, 0.0f);
    {
        const auto filtered = noteOnsInFirstCycle (play());
        bool allMinimum = ! filtered.empty();
        for (const auto& e : filtered)
            if (e.velocity > 2)
                allMinimum = false;
        check (allMinimum, "velocity 0%: all notes minimal");
    }

    resetFx (proc);
    setParam (proc, Processor::paramFxVelAmount, 150.0f);
    setParam (proc, Processor::paramFxHumanize, 100.0f);
    {
        const auto filtered = noteOnsInFirstCycle (play());
        int minVel = 127, maxVel = 0;
        bool inRange = true;
        for (const auto& e : filtered)
        {
            minVel = juce::jmin (minVel, e.velocity);
            maxVel = juce::jmax (maxVel, e.velocity);
            inRange = inRange && e.velocity >= 1 && e.velocity <= 127;
        }
        check (inRange, "velocity: in range");
        check (maxVel - minVel >= 8, "velocity+humanize: spread");
    }

    // Swing 60%: odd steps fire 0.3 * samplesPerStep late (1653.75), even
    // steps stay on the grid. Step 11's delayed position lies in the block
    // after the one its grid position is in.
    resetFx (proc);
    setParam (proc, Processor::paramFxSwing, 60.0f);
    {
        const auto swung = noteOnsInFirstCycle (play());
        const double delay = 0.3 * kSamplesPerStep;
        int misplaced = 0;

        for (const auto& e : swung)
        {
            // Pitch 36 occurs on several steps - accept any of their positions.
            bool matches = false;
            for (const auto& [step, pitch] : demoSteps())
                if (pitch == e.pitch)
                {
                    const double ideal = step * kSamplesPerStep + ((step % 2) != 0 ? delay : 0.0);
                    if (std::abs (static_cast<double> (e.pos) - ideal) <= 1.0)
                        matches = true;
                }

            if (! matches)
                ++misplaced;
        }

        check (swung.size() == demoSteps().size() && misplaced == 0, "swing 60%: note positions (" + juce::String (misplaced) + " misplaced)");

        // The two odd-step notes (39 on step 3, 43 on step 11) must be late.
        bool foundLate39 = false, foundLate43 = false;
        for (const auto& e : swung)
        {
            if (e.pitch == 39 && std::abs (static_cast<double> (e.pos) - (3 * kSamplesPerStep + delay)) <= 1.0)
                foundLate39 = true;
            if (e.pitch == 43 && std::abs (static_cast<double> (e.pos) - (11 * kSamplesPerStep + delay)) <= 1.0)
                foundLate43 = true;
        }
        check (foundLate39, "swing: step 3 delayed");
        check (foundLate43, "swing: step 11 delayed across block boundary");
    }
}

//==============================================================================
// 2. Note length is gate x step, whatever the block size
//==============================================================================
void testNoteLength()
{
    for (const double rate : { 44100.0, 48000.0, 96000.0 })
        for (const float gatePercent : { 100.0f, 50.0f, 10.0f, 150.0f })
        {
            const double samplesPerStep = rate * 60.0 / 120.0 / 4.0;
            const double expected = std::round (juce::jmin (1.0, gatePercent / 100.0) * samplesPerStep);
            int notes = 0, wrong = 0;
            std::int64_t shortest = std::numeric_limits<std::int64_t>::max(), longest = 0;

            for (const int blockSize : { 1, 16, 64, 441, 512, 4096, 0 }) // 0: irregular sizes
            {
                Processor proc;
                setParam (proc, Processor::paramPreviewEnabled, 0.0f); // only the MIDI output matters here
                Host host (proc, rate);
                loadPattern (proc, stepNamedPattern (16));
                resetFx (proc);
                setParam (proc, Processor::paramFxGate, gatePercent);

                const auto total = static_cast<std::int64_t> (rate * (blockSize == 1 ? 1.0 : 4.0));
                juce::Random random (7);

                if (blockSize > 0)
                    host.run (total, blockSize);
                else
                    host.runIrregular (total, random, 2048);

                host.stop();

                auto lengths = noteLengths (host.events);
                if (! lengths.empty())
                    lengths.pop_back(); // the last note is cut by the stop

                for (const auto length : lengths)
                {
                    ++notes;
                    shortest = juce::jmin (shortest, length);
                    longest = juce::jmax (longest, length);

                    if (std::abs (static_cast<double> (length) - expected) > 1.0)
                        ++wrong;
                }
            }

            check (notes >= 150 && wrong == 0,
                   "note length: " + juce::String (rate, 0) + " Hz, gate " + juce::String (gatePercent, 0) + "%, 7 block sizes: "
                       + juce::String (wrong) + " of " + juce::String (notes) + " notes are not " + juce::String (expected, 0)
                       + " samples long (" + juce::String (shortest) + ".." + juce::String (longest) + ")");
        }
}

//==============================================================================
// 3. A note has ended when the next step's notes begin
//==============================================================================
void testNoteOrder()
{
    struct Setup
    {
        double rate, bpm;
        int blockSize; // 0: irregular sizes
    };

    const Setup setups[] = { { 44100.0, 120.0, 512 }, { 48000.0, 120.0, 64 }, { 48000.0, 120.0, 8192 },
                             { 48000.0, 145.0, 512 }, { 96000.0, 174.0, 512 }, { 44100.0, 128.0, 441 },
                             { 44100.0, 138.0, 512 }, { 48000.0, 133.7, 2048 }, { 48000.0, 120.0, 0 } };

    // 300 steps of a pattern, then the transport stops.
    const auto play = [] (const Setup& setup, const ihni::Pattern& pattern, float gatePercent, float swingPercent, float probabilityPercent = 100.0f)
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, setup.rate);
        loadPattern (proc, pattern);
        resetFx (proc);
        setParam (proc, Processor::paramFxGate, gatePercent);
        setParam (proc, Processor::paramFxSwing, swingPercent);
        setParam (proc, Processor::paramFxProbability, probabilityPercent);
        host.playHead.bpm = setup.bpm;
        host.setPpq (0.0);

        const auto total = static_cast<std::int64_t> (300.0 * setup.rate * 60.0 / setup.bpm / 4.0);
        juce::Random random (21);

        if (setup.blockSize > 0)
            host.run (total, setup.blockSize);
        else
            host.runIrregular (total, random, 3000);

        host.stop();
        return host.events;
    };

    // Gate at 100 % and above: a note lasts until the next step begins, to
    // the sample, and its note-off is written before that step's note-ons. A
    // synth never sees two of our notes at once (a monophonic one would take
    // that for a slur), with a line and with chords, swung or not.
    for (const float gatePercent : { 100.0f, 150.0f })
        for (const float swingPercent : { 0.0f, 60.0f })
        {
            int noteOns = 0, overSoundingNote = 0, notHandedOver = 0, notOnGrid = 0, unbalancedRuns = 0;

            for (const auto& setup : setups)
            {
                const auto line = play (setup, stepNamedPattern (16), gatePercent, swingPercent);
                const auto order = examineNoteOrder (line);
                const auto grid = compareWithGrid (line, setup.rate, 16, swingPercent / 100.0 * 0.5);

                noteOns += order.noteOns;
                overSoundingNote += order.overSoundingNote;
                notHandedOver += order.notHandedOver;
                notOnGrid += (grid.noteOns - grid.onHostStep) + grid.offGrid;

                const auto chords = play (setup, chordPattern(), gatePercent, swingPercent);
                overSoundingNote += examineNoteOrder (chords).overSoundingNote;

                if (! countBalance (line).isClean() || ! countBalance (chords).isClean())
                    ++unbalancedRuns;
            }

            check (noteOns >= 2500 && overSoundingNote == 0 && notHandedOver == 0 && notOnGrid == 0 && unbalancedRuns == 0,
                   "note order: gate " + juce::String (gatePercent, 0) + "%, swing " + juce::String (swingPercent, 0)
                       + "%, 9 rates, tempos and block sizes: " + juce::String (overSoundingNote) + " note-ons while a note of an earlier step sounds, "
                       + juce::String (notHandedOver) + " of " + juce::String (noteOns) + " notes of the line do not end on the sample the next begins, "
                       + juce::String (notOnGrid) + " note-ons off the grid, " + juce::String (unbalancedRuns) + " runs with unbalanced notes");
        }

    // Below 100 % a note lasts gate x step, and no sample longer; where the
    // next step comes sooner than that (the short steps of a swung line), the
    // note ends there.
    for (const float gatePercent : { 50.0f, 90.0f, 99.0f })
        for (const float swingPercent : { 0.0f, 60.0f })
        {
            int notes = 0, wrongLength = 0, overSoundingNote = 0;

            for (const auto& setup : setups)
            {
                const double samplesPerStep = setup.rate * 60.0 / setup.bpm / 4.0;
                const auto line = play (setup, stepNamedPattern (16), gatePercent, swingPercent);

                wrongLength += countWrongLengths (line, std::llround (static_cast<double> (gatePercent / 100.0f) * samplesPerStep), notes);
                overSoundingNote += examineNoteOrder (line).overSoundingNote;
            }

            check (notes >= 2500 && wrongLength == 0 && overSoundingNote == 0,
                   "note order: gate " + juce::String (gatePercent, 0) + "%, swing " + juce::String (swingPercent, 0) + "%: "
                       + juce::String (wrongLength) + " of " + juce::String (notes) + " notes do not last gate x step (or up to the next step), "
                       + juce::String (overSoundingNote) + " note-ons while an earlier note sounds");
        }

    // The lengths in samples at 48 kHz and 120 bpm, where a step is 6000
    // samples and 60 % swing puts the odd 16ths 1800 samples late. The demo
    // pattern has rests: a note also ends where a step begins that plays
    // nothing. Its notes on odd 16ths are the pitches 39 and 43.
    {
        struct Case
        {
            float gatePercent, swingPercent;
            std::int64_t evenStep, oddStep;
        };

        for (const auto c : { Case { 100.0f, 0.0f, 6000, 6000 }, Case { 100.0f, 60.0f, 7800, 4200 }, Case { 150.0f, 60.0f, 7800, 4200 },
                              Case { 90.0f, 60.0f, 5400, 4200 }, Case { 50.0f, 60.0f, 3000, 3000 } })
        {
            int notes = 0, wrong = 0;
            juce::String seen;

            for (const int blockSize : { 64, 512, 0 })
            {
                auto events = play ({ 48000.0, 120.0, blockSize }, ihni::makeDemoPattern(), c.gatePercent, c.swingPercent);
                std::map<int, std::int64_t> startOf;

                while (! events.empty() && ! events.back().isOn) // the last note is cut by the stop
                    events.pop_back();

                for (const auto& e : events)
                {
                    if (e.isOn)
                    {
                        startOf[e.pitch] = e.pos;
                        continue;
                    }

                    const auto length = e.pos - startOf[e.pitch];
                    const bool oddStep = e.pitch == 39 || e.pitch == 43;
                    ++notes;

                    if (length != (oddStep ? c.oddStep : c.evenStep))
                    {
                        if (++wrong <= 3)
                            seen << length << " ";
                    }
                }
            }

            check (notes >= 400 && wrong == 0,
                   "note order: demo pattern at 48 kHz, gate " + juce::String (c.gatePercent, 0) + "%, swing " + juce::String (c.swingPercent, 0)
                       + "%: notes on even 16ths last " + juce::String (c.evenStep) + " samples, on odd 16ths " + juce::String (c.oddStep)
                       + " (" + juce::String (wrong) + " of " + juce::String (notes) + " do not" + (seen.isEmpty() ? juce::String() : ", e.g. " + seen.trim()) + ")");
        }
    }

    // A step that Probability leaves out still ends the notes before it.
    {
        const auto events = play ({ 48000.0, 120.0, 512 }, stepNamedPattern (16), 100.0f, 0.0f, 50.0f);
        auto lengths = noteLengths (events);
        int wrong = 0;

        if (! lengths.empty())
            lengths.pop_back(); // the last note is cut by the stop

        for (const auto length : lengths)
            if (length != 6000)
                ++wrong;

        check (lengths.size() >= 90 && lengths.size() <= 210 && wrong == 0 && countBalance (events).isClean(),
               "note order: Probability 50%: " + juce::String (static_cast<int> (lengths.size())) + " of 300 steps play, "
                   + juce::String (wrong) + " notes do not end where the next step begins, played or not");
    }
}

//==============================================================================
// 4. Every 16th fires exactly once, on the host's grid, at every tempo
//==============================================================================
void testTempoScan()
{
    const double seconds = 20.0;

    for (const double rate : { 44100.0, 48000.0, 96000.0 })
        for (const int blockSize : { 64, 512, 1024, 0 }) // 0: irregular sizes
            for (const bool exactPpq : { false, true })
            {
                std::int64_t noteOns = 0, expectedNoteOns = 0, doubled = 0, missing = 0, wrongStep = 0, offGrid = 0;
                int outsideBlock = 0, unbalanced = 0;

                for (int bpm = 60; bpm <= 200; ++bpm)
                {
                    Processor proc;
                    setParam (proc, Processor::paramPreviewEnabled, 0.0f);
                    Host host (proc, rate);
                    loadPattern (proc, stepNamedPattern (16));
                    resetFx (proc);
                    host.exactPpq = exactPpq;
                    host.keepEvents = false;
                    host.playHead.bpm = bpm;
                    host.setPpq (0.0);

                    const double samplesPerStep = rate * 60.0 / bpm / 4.0;
                    const auto total = static_cast<std::int64_t> (seconds * rate);
                    const auto numSteps = static_cast<std::int64_t> (std::ceil (static_cast<double> (total) / samplesPerStep)) + 2;
                    std::vector<int> fired (static_cast<size_t> (numSteps), 0);
                    int sounding = 0;

                    host.onEvent = [&] (const Event& e)
                    {
                        if (! e.isOn)
                        {
                            --sounding;
                            return;
                        }

                        ++sounding;
                        ++noteOns;

                        const double stepPos = e.ppq * 4.0;
                        const auto step = static_cast<std::int64_t> (std::floor (stepPos + 0.5));

                        if (std::abs (stepPos - static_cast<double> (step)) * samplesPerStep > 1.0)
                            ++offGrid;

                        if (step < 0 || step >= numSteps)
                        {
                            ++wrongStep;
                            return;
                        }

                        if (fired[static_cast<size_t> (step)]++ > 0)
                            ++doubled;

                        if (e.pitch != 40 + static_cast<int> (step % 16))
                            ++wrongStep;
                    };

                    juce::Random random (1234 + bpm);

                    if (blockSize > 0)
                        host.run (total, blockSize);
                    else
                        host.runIrregular (total, random, 2048);

                    // Every step whose place lies inside what was played must have fired.
                    for (std::int64_t step = 0; step < numSteps; ++step)
                        if (static_cast<double> (step) * samplesPerStep < static_cast<double> (total) - 1.5)
                        {
                            ++expectedNoteOns;

                            if (fired[static_cast<size_t> (step)] == 0)
                                ++missing;
                        }

                    host.stop();
                    unbalanced += std::abs (sounding);
                    outsideBlock += host.eventsOutsideBlock;
                }

                check (noteOns == expectedNoteOns && doubled == 0 && missing == 0 && wrongStep == 0 && offGrid == 0
                           && outsideBlock == 0 && unbalanced == 0,
                       "tempo scan 60..200 bpm: " + juce::String (rate, 0) + " Hz, "
                           + (blockSize > 0 ? "blocks of " + juce::String (blockSize) : juce::String ("irregular blocks"))
                           + (exactPpq ? ", position from the sample count: " : ", position added up per block: ")
                           + juce::String (noteOns) + " note-ons for " + juce::String (expectedNoteOns) + " steps, "
                           + juce::String (doubled) + " doubled, " + juce::String (missing) + " missing, "
                           + juce::String (wrongStep) + " on the wrong step, " + juce::String (offGrid) + " more than a sample off, "
                           + juce::String (outsideBlock) + " outside their block, " + juce::String (unbalanced) + " left sounding");
            }
}

//==============================================================================
// 5. The pattern follows the host's song position
//==============================================================================
void testPositionLock()
{
    // The transport starts somewhere: step 0 sits on song position 0.
    for (const int length : { 16, 12 })
        for (const double startPpq : { 0.0, 1.0, 2.5, 1.37, -2.0, -0.6, 16.0, 1000.25 })
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, stepNamedPattern (length));
            resetFx (proc);
            host.setPpq (startPpq);
            host.run (48000 * 4, 512);

            int firstStep = -1;
            for (const auto& e : host.events)
                if (e.isOn)
                {
                    firstStep = e.pitch - 40;
                    break;
                }

            const int hostStep = wrapStep (static_cast<std::int64_t> (std::ceil (startPpq * 4.0 - 1.0e-9)), length);
            const auto grid = compareWithGrid (host.events, 48000.0, length);

            check (firstStep == hostStep && grid.noteOns >= 30 && grid.isLocked(),
                   "position: " + juce::String (length) + " steps, started at beat " + juce::String (startPpq, 2) + ": first step played "
                       + juce::String (firstStep) + " (host is on " + juce::String (hostStep) + "), " + describe (grid));
        }

    // Seeks while playing.
    for (const double jump : { 0.37, 3.9, 4.1, -2.0, -5.25, 0.05 })
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        loadPattern (proc, stepNamedPattern (16));
        resetFx (proc);
        host.setPpq (0.0);
        host.run (48000 * 3 + 100, 512);

        host.setPpq (host.playHead.ppq + jump);
        const auto firstAfterSeek = host.events.size();
        host.run (48000 * 4, 512);
        host.stop();

        const auto grid = compareWithGrid (host.events, 48000.0, 16, 0.0, firstAfterSeek);
        const auto balance = countBalance (host.events);

        check (grid.noteOns >= 30 && grid.isLocked() && balance.stuck == 0 && balance.orphanOffs == 0,
               "position: seek by " + juce::String (jump, 2) + " beats: " + describe (grid) + "; " + describe (balance));
    }

    // Host loop with loop points. Either the host ends its block at the loop
    // end, or the jump back falls inside a block.
    struct Loop { double start, end; };

    for (const auto loop : { Loop { 0.0, 2.0 }, Loop { 1.0, 3.0 }, Loop { 0.5, 2.25 }, Loop { 3.0, 4.0 } })
        for (const bool loopEndsBlock : { false, true })
        {
            int unevenRuns = 0, outsideLoop = 0, notLocked = 0, stepsMissing = 0;

            for (const int blockSize : { 64, 512, 4096 })
                for (const float swing : { 0.0f, 60.0f })
                {
                    Processor proc;
                    setParam (proc, Processor::paramPreviewEnabled, 0.0f);
                    Host host (proc, 48000.0);
                    loadPattern (proc, stepNamedPattern (16));
                    resetFx (proc);
                    setParam (proc, Processor::paramFxSwing, swing);
                    host.loopEndsBlock = loopEndsBlock;
                    host.playHead.looping = true;
                    host.playHead.loopStart = loop.start;
                    host.playHead.loopEnd = loop.end;
                    host.setPpq (loop.start);
                    host.run (48000 * 20, blockSize);

                    const auto grid = compareWithGrid (host.events, 48000.0, 16, swing / 100.0 * 0.5);
                    int fewest = std::numeric_limits<int>::max(), most = 0, stepsHeard = 0;

                    for (const auto& [step, plays] : grid.playsPerStep)
                    {
                        if (static_cast<double> (step) < loop.start * 4.0 - 1.0e-6 || static_cast<double> (step) >= loop.end * 4.0 - 1.0e-6)
                        {
                            outsideLoop += plays;
                            continue;
                        }

                        ++stepsHeard;
                        fewest = juce::jmin (fewest, plays);
                        most = juce::jmax (most, plays);
                    }

                    const int stepsInLoop = static_cast<int> (std::ceil (loop.end * 4.0 - 1.0e-9) - std::ceil (loop.start * 4.0 - 1.0e-9));

                    if (stepsHeard != stepsInLoop)
                        ++stepsMissing;

                    if (most - fewest > 1)
                        ++unevenRuns;

                    if (! grid.isLocked())
                        ++notLocked;
                }

            check (unevenRuns == 0 && outsideLoop == 0 && notLocked == 0 && stepsMissing == 0,
                   "position: host loop " + juce::String (loop.start, 2) + ".." + juce::String (loop.end, 2)
                       + (loopEndsBlock ? " (block ends at the loop end)" : " (jump inside a block)") + ", 6 runs: "
                       + juce::String (stepsMissing) + " with a loop step never played, " + juce::String (unevenRuns)
                       + " with steps played unequally often, " + juce::String (notLocked) + " off the host's grid, "
                       + juce::String (outsideLoop) + " note-ons outside the loop");
        }

    // Tempo changes: the grid stays the host's.
    for (int mode = 0; mode < 3; ++mode)
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        loadPattern (proc, stepNamedPattern (16));
        resetFx (proc);
        host.setPpq (0.0);

        const int blocks = 48000 * 20 / 512;

        for (int b = 0; b < blocks; ++b)
        {
            const double t = static_cast<double> (b) / blocks;

            if (mode == 0) host.playHead.bpm = t < 0.5 ? 120.0 : 140.0;                             // one jump
            if (mode == 1) host.playHead.bpm = 120.0 + 40.0 * (t < 0.5 ? t * 2.0 : 2.0 - t * 2.0);  // ramp up and down
            if (mode == 2) host.playHead.bpm = (b / 40) % 2 != 0 ? 174.0 : 87.0;                    // jumps back and forth

            host.block (512);
        }

        const auto grid = compareWithGrid (host.events, 48000.0, 16);

        check (grid.noteOns >= 150 && grid.isLocked() && host.eventsOutsideBlock == 0,
               juce::String ("position: tempo ") + (mode == 0 ? "jump 120 -> 140" : mode == 1 ? "ramp 120 -> 160 -> 120" : "87 <-> 174 every 40 blocks")
                   + ": " + describe (grid) + ", " + juce::String (host.eventsOutsideBlock) + " events outside their block");
    }

    // A host that gives no song position gets a steady grid of our own.
    {
        int noteOns = 0, inOrder = 0, offGrid = 0;

        for (const int blockSize : { 64, 512, 4096 })
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, stepNamedPattern (16));
            resetFx (proc);
            host.playHead.hasPpq = false;
            host.run (48000 * 10, blockSize);

            for (const auto& e : host.events)
                if (e.isOn)
                {
                    const auto step = static_cast<std::int64_t> (std::llround (static_cast<double> (e.pos) / 6000.0));
                    ++noteOns;

                    if (e.pitch == 40 + static_cast<int> (step % 16))
                        ++inOrder;

                    if (std::abs (static_cast<double> (e.pos) - static_cast<double> (step) * 6000.0) > 1.0)
                        ++offGrid;
                }
        }

        check (noteOns == 240 && inOrder == 240 && offGrid == 0,
               "position: no song position from the host: " + juce::String (noteOns) + " note-ons in 3 x 10 s (240 expected), "
                   + juce::String (inOrder) + " in pattern order, " + juce::String (offGrid) + " off the grid");
    }

    // The Standalone app has no transport: the pattern runs at 120 bpm.
    {
        juce::AudioProcessor::setTypeOfNextNewPlugin (juce::AudioProcessor::wrapperType_Standalone);
        Processor proc;
        juce::AudioProcessor::setTypeOfNextNewPlugin (juce::AudioProcessor::wrapperType_Undefined);

        Host host (proc, 48000.0);
        loadPattern (proc, stepNamedPattern (16));
        resetFx (proc);
        host.playHead.timeOnly = true;
        host.run (48000 * 4, 512);

        int noteOns = 0;
        for (const auto& e : host.events)
            noteOns += e.isOn ? 1 : 0;

        check (noteOns == 32, "position: Standalone (playhead reports time only) plays at 120 bpm: " + juce::String (noteOns) + " note-ons in 4 s (32 expected)");
    }

    // What the editor reads: the step and the playing flag.
    {
        Processor proc;
        const bool playingBefore = proc.getIsTransportPlaying();
        Host host (proc, 48000.0);
        host.setPpq (0.0);
        host.run (6000 * 5 + 3000, 512);
        const int stepWhilePlaying = proc.getCurrentStep();
        const bool playingFlag = proc.getIsTransportPlaying();
        host.stop();

        check (! playingBefore && stepWhilePlaying == 5 && playingFlag && ! proc.getIsTransportPlaying(),
               "position: getCurrentStep is 5 after 5.5 steps (" + juce::String (stepWhilePlaying) + "), playing flag follows the transport");
    }
}

//==============================================================================
// 6. A host that plays while its song position stands still
//==============================================================================
void testStandingPosition()
{
    // There is no position to follow: the pattern runs at the host's tempo,
    // from the step the host stands on. 48 kHz, 120 bpm: 6000 samples a step.
    for (const double standsAt : { 0.0, 2.0, 0.3 })
    {
        int wrongCount = 0, unevenGaps = 0, outOfOrder = 0, uncleanRuns = 0;
        juce::String counts;

        for (const int blockSize : { 64, 512, 4096, 8192 })
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, stepNamedPattern (16));
            resetFx (proc);
            host.positionStands = true;
            host.setPpq (standsAt);
            host.run (48000 * 8, blockSize);
            host.stop();

            std::vector<Event> ons;
            for (const auto& e : host.events)
                if (e.isOn)
                    ons.push_back (e);

            counts << static_cast<int> (ons.size()) << " ";

            if (ons.size() < 62 || ons.size() > 65) // 64 steps in 8 s
                ++wrongCount;

            const int firstStep = wrapStep (static_cast<std::int64_t> (std::ceil (standsAt * 4.0 - 1.0e-9)), 16);

            if (ons.empty() || ons.front().pitch != 40 + firstStep)
                ++outOfOrder;

            for (size_t i = 1; i < ons.size(); ++i)
            {
                if (std::abs (ons[i].pos - ons[i - 1].pos - 6000) > 1)
                    ++unevenGaps;

                if (ons[i].pitch != 40 + (ons[i - 1].pitch - 40 + 1) % 16)
                    ++outOfOrder;
            }

            if (! countBalance (host.events).isClean() || examineNoteOrder (host.events).overSoundingNote > 0 || host.eventsOutsideBlock > 0)
                ++uncleanRuns;
        }

        check (wrongCount == 0 && unevenGaps == 0 && outOfOrder == 0 && uncleanRuns == 0,
               "standing position: host plays but stays at beat " + juce::String (standsAt, 1) + ", blocks of 64, 512, 4096, 8192: "
                   + counts + "note-ons in 8 s (64 steps), " + juce::String (unevenGaps) + " not one step after the one before, "
                   + juce::String (outOfOrder) + " out of pattern order, " + juce::String (uncleanRuns) + " runs with unbalanced notes");
    }

    // When the position moves again, the pattern is back on the host's grid.
    {
        int notLocked = 0, uncleanRuns = 0, fewest = std::numeric_limits<int>::max();

        for (const int blockSize : { 64, 512, 4096 })
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, stepNamedPattern (16));
            resetFx (proc);
            host.positionStands = true;
            host.setPpq (1.0);
            host.run (48000 * 2 + 777, blockSize);

            host.positionStands = false;
            host.block (blockSize); // the last block that reports the old position
            const auto firstMoving = host.events.size();
            host.run (48000 * 4, blockSize);
            host.stop();

            const auto grid = compareWithGrid (host.events, 48000.0, 16, 0.0, firstMoving);
            fewest = juce::jmin (fewest, grid.noteOns);

            if (! grid.isLocked())
                ++notLocked;

            if (! countBalance (host.events).isClean() || examineNoteOrder (host.events).overSoundingNote > 0)
                ++uncleanRuns;
        }

        check (notLocked == 0 && fewest >= 30 && uncleanRuns == 0,
               "standing position: the position moves again after 2 s, 3 block sizes: " + juce::String (notLocked)
                   + " runs are not back on the host's grid, " + juce::String (uncleanRuns) + " with unbalanced notes (at least "
                   + juce::String (fewest) + " note-ons in the 4 s that follow)");
    }

    // A host loop as long as the block (or half of it) brings the same
    // position with every block. That is the loop, not a position that
    // stands: the loop's steps repeat.
    for (const int stepsInLoop : { 2, 1 })
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0, 12000);
        loadPattern (proc, stepNamedPattern (16));
        resetFx (proc);
        host.playHead.looping = true;
        host.playHead.loopStart = 1.0;
        host.playHead.loopEnd = 1.0 + stepsInLoop * 0.25;
        host.setPpq (1.0);
        host.run (12000 * 40, 12000);

        const auto grid = compareWithGrid (host.events, 48000.0, 16);
        int outsideLoop = 0;

        for (const auto& [step, plays] : grid.playsPerStep)
            if (step < 4 || step >= 4 + stepsInLoop)
                outsideLoop += plays;

        check (grid.noteOns == 80 && grid.isLocked() && outsideLoop == 0 && examineNoteOrder (host.events).overSoundingNote == 0,
               "standing position: a host loop of " + juce::String (stepsInLoop) + " steps in blocks of 2 steps keeps repeating: "
                   + describe (grid) + " (80 expected), " + juce::String (outsideLoop) + " outside the loop");
    }
}

//==============================================================================
// 7. processBlock does not call operator new
//==============================================================================
void testNoAllocation()
{
    int blocks = 0, newCalls = 0;

    const auto prepare = [] (Processor& proc, Host& host, int notesPerStep)
    {
        ihni::Pattern pattern;
        pattern.prepare (16);

        for (int s = 0; s < 16; ++s)
            for (int n = 0; n < notesPerStep; ++n)
                pattern.addNote (s, 30 + n * 5 + (s % 3), 0.8f, n % 2 == 0 ? 1.0f : 0.5f);

        loadPattern (proc, pattern);
        resetFx (proc);
        host.countNewCalls = true;
        host.keepEvents = false;
        host.setPpq (0.0);
    };

    const auto add = [&] (const Host& host)
    {
        blocks += host.blocks;
        newCalls += host.newCalls;
    };

    // Plain playback with the preview synth, from the very first block.
    for (const int blockSize : { 64, 1, 4096 })
    {
        Processor proc;
        Host host (proc, 48000.0);
        prepare (proc, host, 3);
        host.run (blockSize == 1 ? 24000 : 48000 * 2, blockSize);
        add (host);
    }

    // As many notes in a step as a step holds: the preview synth has eight
    // voices and takes them from sounding notes. Swing, humanize, chance and
    // long gates on top, in blocks of any size, empty ones among them.
    {
        Processor proc;
        Host host (proc, 48000.0);
        prepare (proc, host, ihni::Pattern::maxNotesPerStep);
        setParam (proc, Processor::paramFxSwing, 60.0f);
        setParam (proc, Processor::paramFxHumanize, 100.0f);
        setParam (proc, Processor::paramFxProbability, 70.0f);
        setParam (proc, Processor::paramFxGate, 150.0f);
        juce::Random random (17);

        for (int i = 0; i < 3000; ++i)
            host.block (i % 9 == 0 ? 0 : 1 + random.nextInt (700));

        add (host);
    }

    // Stop, start, seek, a host loop and bypass.
    {
        Processor proc;
        Host host (proc, 48000.0);
        prepare (proc, host, ihni::Pattern::maxNotesPerStep);
        juce::Random random (23);

        for (int i = 0; i < 400; ++i)
        {
            host.playHead.playing = i % 7 != 3;
            host.bypassed = i % 31 == 5;
            host.playHead.looping = (i / 100) % 2 == 1;
            host.playHead.loopStart = 1.0;
            host.playHead.loopEnd = 2.25;

            if (i % 53 == 0)
                host.setPpq (random.nextDouble() * 8.0 - 1.0);

            host.run (2000 + random.nextInt (3000), 256);
        }

        add (host);
    }

    // The message thread edits, changes parameters and loads between the blocks.
    {
        Processor proc;
        Host host (proc, 48000.0);
        prepare (proc, host, 4);
        const auto state = saveState (proc);
        juce::Random random (29);

        for (int i = 0; i < 3000; ++i)
        {
            if (i % 3 == 0)    setParam (proc, Processor::paramFxOctave, static_cast<float> (random.nextInt (5) - 2));
            if (i % 5 == 0)    setParam (proc, Processor::paramFxGate, static_cast<float> (10 + random.nextInt (141)));
            if (i % 7 == 0)    setParam (proc, Processor::paramPreviewCutoff, static_cast<float> (80 + random.nextInt (7000)));
            if (i % 11 == 0)   proc.toggleNoteAt (random.nextInt (16), 36 + random.nextInt (30));
            if (i % 97 == 0)   setParam (proc, Processor::paramPatternSteps, static_cast<float> (8 + random.nextInt (57)));
            if (i % 211 == 0)  setParam (proc, Processor::paramGenStyle, static_cast<float> (random.nextInt (9)));
            if (i % 301 == 0)  proc.randomizePattern();
            if (i % 433 == 0)  proc.undoPattern();
            if (i % 997 == 0)  proc.setStateInformation (state.getData(), static_cast<int> (state.getSize()));

            host.block (1 + random.nextInt (500));
        }

        add (host);
    }

    check (blocks >= 30000 && newCalls == 0,
           "allocation: processBlock called operator new " + juce::String (newCalls) + " times in " + juce::String (blocks)
               + " blocks (0 expected): plain playback, full steps with stolen preview voices, transport and bypass changes, edits between the blocks");
}

//==============================================================================
// 8. Every note-on gets its note-off: stop, bypass, preview, edits
//==============================================================================
void testNoteBalance()
{
    // Transport stopped at many moments, with swing-delayed notes around.
    {
        int stuck = 0, orphans = 0, outsideBlock = 0;

        for (int phase = 0; phase < 40; ++phase)
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, chordPattern());
            resetFx (proc);
            setParam (proc, Processor::paramFxSwing, 60.0f);
            host.setPpq (0.0);
            host.run (24000 + phase * 131, 128);
            host.stop (128);

            const auto balance = countBalance (host.events);
            stuck += balance.stuck;
            orphans += balance.orphanOffs;
            outsideBlock += host.eventsOutsideBlock;
        }

        check (stuck == 0 && orphans == 0 && outsideBlock == 0,
               "balance: transport stopped at 40 moments with swing 60%: " + juce::String (stuck) + " notes left sounding, "
                   + juce::String (orphans) + " note-offs without a note, " + juce::String (outsideBlock) + " events outside their block");
    }

    // Bypass ends the open notes at once, and nothing sounds while bypassed.
    {
        int stillOpen = 0, stuckAfterwards = 0, eventsWhileBypassed = 0;
        float loudest = 0.0f;

        for (int phase = 0; phase < 40; ++phase)
        {
            Processor proc;
            Host host (proc, 48000.0);
            loadPattern (proc, chordPattern());
            resetFx (proc);
            host.setPpq (0.0);
            host.run (24000 + phase * 3, 128);

            host.bypassed = true;
            host.block (128);

            if (countBalance (host.events).stuck > 0)
                ++stillOpen;

            const auto eventsBefore = host.events.size();
            loudest = juce::jmax (loudest, host.levelAtEndOf (0.5));
            eventsWhileBypassed += static_cast<int> (host.events.size() - eventsBefore);

            host.bypassed = false;
            host.stop (128);
            stuckAfterwards += countBalance (host.events).stuck;
        }

        check (stillOpen == 0, "balance: bypass ends every open note with its first block (" + juce::String (stillOpen) + " of 40 cases left one sounding)");
        check (loudest <= 0.0f && eventsWhileBypassed == 0,
               "balance: silent while bypassed (output peak " + juce::String (loudest, 5) + ", " + juce::String (eventsWhileBypassed) + " note events)");
        check (stuckAfterwards == 0, "balance: nothing left sounding after bypass and stop (" + juce::String (stuckAfterwards) + ")");
    }

    // After each of the following, the transport stops; then every note has
    // ended and the preview synth is silent.
    const auto finish = [] (Host& host, const juce::String& what)
    {
        host.stop();
        setParam (host.processor, Processor::paramPreviewEnabled, 1.0f);
        const float level = host.levelAtEndOf (2.0);
        const auto balance = countBalance (host.events);

        check (balance.ons >= 50 && balance.isClean() && host.eventsOutsideBlock == 0 && level <= 1.0e-6f,
               "balance: " + what + ": " + describe (balance) + ", " + juce::String (host.eventsOutsideBlock)
                   + " events outside their block, preview level 1.5 s after the stop " + juce::String (level, 5));
    };

    {
        Processor proc;
        Host host (proc, 48000.0);
        loadPattern (proc, chordPattern());
        resetFx (proc);
        host.setPpq (0.0);

        for (int i = 0; i < 1500; ++i)
        {
            if (i % 37 == 0)
                setParam (proc, Processor::paramPreviewEnabled, (i / 37) % 2 != 0 ? 1.0f : 0.0f);

            host.block (100 + (i % 7) * 50);
        }

        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        host.block (256);
        finish (host, "Preview switched off and on while playing");
    }

    // A preview voice starts, Preview goes off before its note ends, the
    // transport stops, Preview comes back on: the voice must not sound on.
    {
        int stillSounding = 0;
        float loudest = 0.0f;

        for (int phase = 0; phase < 40; ++phase)
        {
            Processor proc;
            Host host (proc, 48000.0);
            loadPattern (proc, chordPattern());
            resetFx (proc);
            host.setPpq (0.0);
            host.run (1 + phase * 157, 512); // somewhere in the first step's notes

            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            host.block (512);
            host.stop();
            setParam (proc, Processor::paramPreviewEnabled, 1.0f);

            const float level = host.levelAtEndOf (2.0);
            loudest = juce::jmax (loudest, level);

            if (level > 1.0e-6f)
                ++stillSounding;
        }

        check (stillSounding == 0, "balance: Preview switched off under a sounding note, transport stopped, Preview on again: "
                                       + juce::String (stillSounding) + " of 40 cases still sound 1.5 s later (peak " + juce::String (loudest, 3) + ")");
    }

    {
        Processor proc;
        Host host (proc, 48000.0);
        loadPattern (proc, chordPattern());
        resetFx (proc);
        host.setPpq (0.0);

        for (int i = 0; i < 6000; ++i)
            host.block (i % 3 == 0 ? 0 : 128 + (i % 5));

        finish (host, "zero-length blocks in between");
    }

    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        loadPattern (proc, chordPattern());
        resetFx (proc);
        host.setPpq (0.0);
        juce::Random random (5);

        for (int i = 0; i < 4000; ++i)
        {
            if (i % 11 == 0)  proc.toggleNoteAt (random.nextInt (16), 36 + random.nextInt (30));
            if (i % 97 == 0)  setParam (proc, Processor::paramPatternSteps, static_cast<float> (8 + random.nextInt (57)));
            if (i % 301 == 0) proc.randomizePattern();
            if (i % 733 == 0) proc.undoPattern();

            host.block (1 + random.nextInt (700));
        }

        finish (host, "pattern edits, length changes, Randomize and Undo while playing");
    }

    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        loadPattern (proc, chordPattern());
        resetFx (proc);
        host.setPpq (0.0);
        juce::Random random (9);

        for (int i = 0; i < 6000; ++i)
        {
            if (i % 7 == 0)  setParam (proc, Processor::paramFxOctave, static_cast<float> (random.nextInt (5) - 2));
            if (i % 13 == 0) setParam (proc, Processor::paramFxRangeLow, static_cast<float> (random.nextInt (6)));
            if (i % 17 == 0) setParam (proc, Processor::paramFxRangeHigh, static_cast<float> (random.nextInt (8)));
            if (i % 29 == 0) setParam (proc, Processor::paramFxGate, static_cast<float> (10 + random.nextInt (141)));

            host.block (1 + random.nextInt (300));
        }

        finish (host, "octave, range and gate changed while notes sound");
    }

    {
        Processor proc;
        Host host (proc, 48000.0);
        loadPattern (proc, chordPattern());
        resetFx (proc);
        host.setPpq (0.0);
        juce::Random random (11);

        for (int i = 0; i < 100; ++i)
        {
            host.run (2000 + random.nextInt (9000), 256);
            proc.releaseResources();
            proc.prepareToPlay (48000.0, 512);
        }

        finish (host, "releaseResources / prepareToPlay 100 times in the middle of notes");
    }

    // The notes that were open end with the first block that follows, on its
    // first sample, and the preview synth is quiet at once: whether the host
    // released and prepared again, only prepared again, or only released.
    {
        int cases = 0, withOpenNotes = 0, notEndedAtOnce = 0, noteOns = 0;
        float loudest = 0.0f;

        for (int phase = 0; phase < 30; ++phase)
        {
            Processor proc;
            Host host (proc, 48000.0);
            loadPattern (proc, chordPattern());
            resetFx (proc);
            host.setPpq (0.0);
            host.run (6000 * (2 + phase % 7) + 300 + phase * 71, 256); // some way into a step: its notes sound

            std::set<int> open;
            for (const auto& e : host.events)
            {
                if (e.isOn)
                    open.insert (e.pitch);
                else
                    open.erase (e.pitch);
            }

            if (phase % 3 != 1)
                proc.releaseResources();

            if (phase % 3 != 2)
                proc.prepareToPlay (48000.0, 512);

            ++cases;
            withOpenNotes += open.empty() ? 0 : 1;

            // The block ends before the next step, so nothing new starts in it.
            const auto firstEvent = host.events.size();
            const auto blockStart = host.position;
            host.captureAudio = true;
            host.audio.clear();
            host.block (256);
            host.captureAudio = false;

            for (size_t i = firstEvent; i < host.events.size(); ++i)
            {
                const auto& e = host.events[i];

                if (e.isOn)
                    ++noteOns;
                else if (e.pos == blockStart)
                    open.erase (e.pitch);
            }

            notEndedAtOnce += static_cast<int> (open.size());

            for (const float sample : host.audio)
                loudest = juce::jmax (loudest, std::isfinite (sample) ? std::abs (sample) : 1000.0f);
        }

        check (cases == 30 && withOpenNotes == 30 && notEndedAtOnce == 0 && noteOns == 0 && loudest <= 0.0f,
               "balance: releaseResources and/or prepareToPlay under sounding notes, 30 cases: " + juce::String (notEndedAtOnce)
                   + " notes do not end on the first sample of the next block, " + juce::String (noteOns)
                   + " note-ons in that block, preview peak " + juce::String (loudest, 5));
    }

    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        host.setPpq (0.0);

        Processor other;
        other.toggleNoteAt (9, 52);
        other.toggleNoteAt (13, 47);
        const auto good = saveState (other);
        const auto unusable = stateBlob ("{\"pattern\": 5}");

        for (int i = 0; i < 40; ++i)
        {
            host.run (3000 + i * 517, 256);
            const auto& state = i % 2 != 0 ? good : unusable;
            proc.setStateInformation (state.getData(), static_cast<int> (state.getSize()));
        }

        finish (host, "states (good and unusable) loaded 40 times while playing");
    }

    // The same pitch on consecutive steps at gate 100%: the earlier note
    // ends before the next one starts, also when both fall on one sample.
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);

        ihni::Pattern pattern;
        pattern.prepare (16);
        for (int s = 0; s < 16; ++s)
            pattern.addNote (s, 60, 0.8f, 1.0f);

        loadPattern (proc, pattern);
        resetFx (proc);
        host.setPpq (0.0);
        host.run (48000 * 4, 512);

        int pairs = 0, offFirst = 0;
        for (size_t i = 1; i < host.events.size(); ++i)
        {
            const auto& a = host.events[i - 1];
            const auto& b = host.events[i];

            if (a.pos == b.pos && a.pitch == b.pitch && a.isOn != b.isOn)
            {
                ++pairs;
                if (! a.isOn)
                    ++offFirst;
            }
        }

        host.stop();
        const auto balance = countBalance (host.events);

        check (pairs >= 30 && offFirst == pairs && balance.isClean(),
               "balance: same pitch on consecutive steps: " + juce::String (offFirst) + " of " + juce::String (pairs)
                   + " note-off/note-on pairs on one sample have the note-off first; " + describe (balance));
    }

    // A state that holds a pitch twice in one step plays it once.
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);

        juce::String steps;
        for (int s = 0; s < 16; ++s)
            steps << (s > 0 ? "," : "") << "[[60,0.8,1.0],[60,0.5,0.3],[64,0.8,1.0]]";

        loadStateText (proc, wrapPattern ("{\"steps\":16,\"notes\":[" + steps + "]}"));
        resetFx (proc);
        host.setPpq (0.0);
        host.run (48000 * 4, 512);
        host.stop();

        const auto balance = countBalance (host.events);
        check (balance.ons == 64 && balance.isClean() && countRepeatedPitches (proc.snapshotPattern()) == 0,
               "balance: a pitch stored twice in a step plays once: " + describe (balance) + " (64 note-ons expected)");
    }

    // Events go out on MIDI channel 1, and incoming MIDI passes through.
    {
        Processor proc;
        Host host (proc, 48000.0);
        host.setPpq (0.0);
        host.run (48000, 512);
        host.stop();

        int otherChannel = 0;
        for (const auto& e : host.events)
            if (e.channel != 1)
                ++otherChannel;

        check (! host.events.empty() && otherChannel == 0,
               "midi: all events on channel 1 (" + juce::String (otherChannel) + " of " + juce::String (static_cast<int> (host.events.size())) + " are not)");
    }

    {
        Processor proc;
        TestPlayHead playHead;
        proc.setPlayHead (&playHead);
        proc.setRateAndBufferSizeDetails (48000.0, 512);
        proc.prepareToPlay (48000.0, 512);
        int found = 0;

        for (int i = 0; i < 200; ++i)
        {
            juce::AudioBuffer<float> buffer (2, 512);
            juce::MidiBuffer midi;
            midi.addEvent (juce::MidiMessage::noteOn (3, 100, static_cast<juce::uint8> (99)), 17);
            midi.addEvent (juce::MidiMessage::controllerEvent (2, 74, 33), 200);
            midi.addEvent (juce::MidiMessage::noteOff (3, 100), 400);
            proc.processBlock (buffer, midi);

            for (const auto meta : midi)
            {
                const auto m = meta.getMessage();

                if ((m.isNoteOn() && m.getChannel() == 3 && m.getNoteNumber() == 100 && m.getVelocity() == 99 && meta.samplePosition == 17)
                    || (m.isController() && m.getChannel() == 2 && meta.samplePosition == 200)
                    || (m.isNoteOff() && m.getChannel() == 3 && m.getNoteNumber() == 100 && meta.samplePosition == 400))
                    ++found;
            }

            playHead.ppq += 512.0 / 24000.0;
        }

        proc.setPlayHead (nullptr);
        check (found == 600, "midi: incoming events pass through unchanged (" + juce::String (found) + " of 600)");
    }
}

//==============================================================================
// 9. Swing on the host's grid at every block size
//==============================================================================
void testSwing()
{
    for (const int length : { 16, 9 })
    {
        int noteOns = 0, onHostStep = 0, offGrid = 0, unbalancedRuns = 0;

        for (const int blockSize : { 16, 64, 512, 4096, 0 }) // 0: irregular sizes
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, stepNamedPattern (length));
            resetFx (proc);
            setParam (proc, Processor::paramFxSwing, 60.0f);
            host.playHead.bpm = 133.0;
            host.setPpq (0.0);
            juce::Random random (3);

            if (blockSize > 0)
                host.run (48000 * 10, blockSize);
            else
                host.runIrregular (48000 * 10, random, 3000);

            host.stop();

            const auto grid = compareWithGrid (host.events, 48000.0, length, 0.3);
            noteOns += grid.noteOns;
            onHostStep += grid.onHostStep;
            offGrid += grid.offGrid;

            if (! countBalance (host.events).isClean())
                ++unbalancedRuns;
        }

        check (noteOns >= 400 && onHostStep == noteOns && offGrid == 0 && unbalancedRuns == 0,
               "swing 60%: " + juce::String (length) + " steps at 133 bpm, 5 block sizes: " + juce::String (noteOns) + " note-ons, "
                   + juce::String (onHostStep) + " on the host's step, " + juce::String (offGrid)
                   + " not on the grid (odd 16ths 0.3 step late), " + juce::String (unbalancedRuns) + " runs with unbalanced notes");
    }
}

//==============================================================================
// 10. The range filter plays what its entries say
//==============================================================================
void testRangeFilter()
{
    // 64 steps with the pitches 20..83, one per step.
    ihni::Pattern pattern;
    pattern.prepare (64);
    for (int s = 0; s < 64; ++s)
        pattern.addNote (s, 20 + s, 0.8f, 0.5f);

    const auto pitchRange = [&pattern] (const char* parameter, int choice)
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        loadPattern (proc, pattern);
        resetFx (proc);
        setParam (proc, parameter, static_cast<float> (choice));
        host.run (48000 * 9, 512);

        int lowest = 999, highest = -1;
        for (const auto& e : host.events)
            if (e.isOn)
            {
                lowest = juce::jmin (lowest, e.pitch);
                highest = juce::jmax (highest, e.pitch);
            }

        return std::make_pair (lowest, highest);
    };

    // Off, C1, E1, G1, C2, E2
    const int expectedLowest[] = { 20, 24, 28, 31, 36, 40 };
    juce::String lowest;
    bool lowOk = true;

    for (int choice = 0; choice < 6; ++choice)
    {
        const int pitch = pitchRange (Processor::paramFxRangeLow, choice).first;
        lowOk = lowOk && pitch == expectedLowest[choice];
        lowest << pitch << " ";
    }

    check (lowOk, "range low: lowest pitch played for Off, C1, E1, G1, C2, E2 is " + lowest + "(20 24 28 31 36 40 expected)");

    // Off, C2, E2, G2, C3, E3, G3, C4
    const int expectedHighest[] = { 83, 36, 40, 43, 48, 52, 55, 60 };
    juce::String highest;
    bool highOk = true;

    for (int choice = 0; choice < 8; ++choice)
    {
        const int pitch = pitchRange (Processor::paramFxRangeHigh, choice).second;
        highOk = highOk && pitch == expectedHighest[choice];
        highest << pitch << " ";
    }

    check (highOk, "range high: highest pitch played for Off, C2, E2, G2, C3, E3, G3, C4 is " + highest + "(83 36 40 43 48 52 55 60 expected)");
}

//==============================================================================
// 11. Preview synth output, and input a host should never send
//==============================================================================
void testPreviewAndOddInput()
{
    const auto previewPeak = [] (int notesPerStep, int blockSize, bool& allFinite)
    {
        Processor proc;
        Host host (proc, 48000.0);

        ihni::Pattern pattern;
        pattern.prepare (16);
        for (int s = 0; s < 16; ++s)
            for (int n = 0; n < notesPerStep; ++n)
                pattern.addNote (s, 36 + n * 7, 1.0f, 1.0f);

        loadPattern (proc, pattern);
        resetFx (proc);
        setParam (proc, Processor::paramPreviewLevel, 1.0f);
        host.setPpq (0.0);
        host.captureAudio = true;
        host.run (48000 * 2, blockSize);

        float peak = 0.0f;
        for (const float sample : host.audio)
        {
            allFinite = allFinite && std::isfinite (sample);
            peak = juce::jmax (peak, std::abs (sample));
        }

        return peak;
    };

    bool allFinite = true;
    const float smallBlocks = previewPeak (1, 16, allFinite);
    const float largeBlocks = previewPeak (1, 4096, allFinite);
    check (smallBlocks > 0.3f && std::abs (smallBlocks - largeBlocks) < 0.02f,
           "preview: a note sounds the same at every block size (peak " + juce::String (smallBlocks, 3) + " with blocks of 16, "
               + juce::String (largeBlocks, 3) + " with blocks of 4096)");

    const float chordPeak = previewPeak (8, 512, allFinite);
    check (allFinite && chordPeak > 0.5f && chordPeak <= 1.0f,
           "preview: eight notes at full level stay within full scale (peak " + juce::String (chordPeak, 3) + ")");

    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);
        host.setPpq (0.0);
        host.captureAudio = true; // the buffer arrives filled with 0.123
        host.run (48000, 512);

        float peak = 0.0f;
        for (const float sample : host.audio)
            peak = juce::jmax (peak, std::abs (sample));

        check (peak <= 0.0f && ! host.events.empty(), "preview: off means a cleared buffer, the MIDI output goes on (peak " + juce::String (peak, 5) + ")");
    }

    {
        Processor proc;
        proc.setPlayConfigDetails (0, 1, 48000.0, 512);
        TestPlayHead playHead;
        proc.setPlayHead (&playHead);
        proc.prepareToPlay (48000.0, 512);
        juce::AudioBuffer<float> buffer (1, 512);
        float peak = 0.0f;

        for (int i = 0; i < 100; ++i)
        {
            juce::MidiBuffer midi;
            proc.processBlock (buffer, midi);
            peak = juce::jmax (peak, buffer.getMagnitude (0, 512));
            playHead.ppq += 512.0 / 24000.0;
        }

        proc.setPlayHead (nullptr);
        check (peak > 0.1f && peak <= 1.0f, "preview: a mono output buffer works (peak " + juce::String (peak, 3) + ")");
    }

    {
        Processor proc;
        check (proc.getTailLengthSeconds() >= 0.8, "preview: the reported tail covers the release of a voice ("
                                                       + juce::String (proc.getTailLengthSeconds(), 2) + " s)");
    }

    // Tempo that is not a tempo: the pattern plays at 120 bpm.
    {
        juce::String counts;
        bool ok = true;

        for (const double bpm : { std::numeric_limits<double>::quiet_NaN(), 0.0, -5.0, std::numeric_limits<double>::infinity() })
        {
            Processor proc;
            setParam (proc, Processor::paramPreviewEnabled, 0.0f);
            Host host (proc, 48000.0);
            loadPattern (proc, stepNamedPattern (16));
            resetFx (proc);
            host.playHead.hasPpq = false;
            host.playHead.bpm = bpm;
            host.run (512 * 187, 512);

            int noteOns = 0;
            for (const auto& e : host.events)
                noteOns += e.isOn ? 1 : 0;

            ok = ok && noteOns == 16 && host.eventsOutsideBlock == 0;
            counts << noteOns << " ";
        }

        check (ok, "odd input: tempo NaN, 0, -5, infinite: " + counts + "note-ons in 2 s (16 each expected, as at 120 bpm)");
    }

    // No usable sample rate: nothing is sequenced.
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        TestPlayHead playHead;
        playHead.hasPpq = false;
        proc.setPlayHead (&playHead);
        proc.prepareToPlay (0.0, 512);
        int noteOns = 0, outsideBlock = 0;

        for (int i = 0; i < 187; ++i)
        {
            juce::AudioBuffer<float> buffer (2, 512);
            juce::MidiBuffer midi;
            proc.processBlock (buffer, midi);

            for (const auto meta : midi)
            {
                noteOns += meta.getMessage().isNoteOn() ? 1 : 0;
                outsideBlock += (meta.samplePosition < 0 || meta.samplePosition >= 512) ? 1 : 0;
            }
        }

        proc.setPlayHead (nullptr);
        check (noteOns == 0 && outsideBlock == 0, "odd input: sample rate 0 plays nothing (" + juce::String (noteOns) + " note-ons)");
    }
}

//==============================================================================
// 12. Pattern Length: tiling, one undo step, changes from other threads
//==============================================================================
void testPatternLength()
{
    // Steps resize: the music is tiled into the new length, not wiped.
    {
        Processor proc;
        setParam (proc, Processor::paramPatternSteps, 16.0f);
        check (proc.getPatternNumSteps() == 16, "steps: set to 16");
        check (proc.snapshotPattern().countNotes() == 10, "steps: demo pattern intact at 16");

        setParam (proc, Processor::paramPatternSteps, 32.0f);
        check (proc.getPatternNumSteps() == 32, "steps: resized to 32");
        check (proc.snapshotPattern().countNotes() == 20, "steps: 16->32 tiles the pattern");

        setParam (proc, Processor::paramPatternSteps, 8.0f);
        check (proc.getPatternNumSteps() == 8, "steps: resized to 8");
        check (proc.snapshotPattern().countNotes() == 5, "steps: 32->8 keeps the first part");

        // Random+ / Progress grow the pattern by one beat, undoable.
        setParam (proc, Processor::paramPatternSteps, 16.0f);
        const size_t notesBefore = proc.snapshotPattern().countNotes();

        proc.randomizePatternExtend();
        check (proc.getPatternNumSteps() == 20, "Random+: grew to 20 steps");
        check (getIntParam (proc, Processor::paramPatternSteps) == 20, "Random+: steps parameter follows");
        check (proc.snapshotPattern().countNotes() >= notesBefore, "Random+: drawn notes kept");
        proc.undoPattern();
        check (proc.getPatternNumSteps() == 16, "Random+: undo restores the length");

        proc.progressPatternExtend();
        check (proc.getPatternNumSteps() == 20, "Progress: grew to 20 steps");
        {
            bool newBeatHasNotes = false;
            for (int s = 16; s < 20; ++s)
                if (! proc.snapshotPattern().getNotesForStep (s).empty())
                    newBeatHasNotes = true;
            check (newBeatHasNotes, "Progress: new beat developed from the last beat");
        }
        proc.undoPattern();
        check (proc.getPatternNumSteps() == 16, "Progress: undo restores the length");
    }

    // A sweep of the host's slider is one edit and loses nothing.
    {
        Processor proc;
        proc.toggleNoteAt (12, 70);
        const auto before = patternJson (proc);

        for (int steps = 15; steps >= 8; --steps)
            setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));

        const bool shrunk = proc.getPatternNumSteps() == 8;

        for (int steps = 9; steps <= 16; ++steps)
            setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));

        const bool same = patternJson (proc) == before;
        const int depth = undoDepth (proc);

        check (shrunk && same && depth == 1,
               juce::String ("steps: swept 16 -> 8 -> 16: the pattern ") + (same ? "comes back" : "is not what it was")
                   + ", " + juce::String (depth) + " undo steps (1 expected)");
    }

    {
        Processor proc;
        const auto before = proc.snapshotPattern();

        for (int steps = 17; steps <= 32; ++steps)
            setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));

        const auto doubled = proc.snapshotPattern();
        bool tiled = doubled.getNumSteps() == 32;

        for (int s = 0; s < 16 && tiled; ++s)
            for (const auto& note : before.getNotesForStep (s))
                tiled = tiled && doubled.hasNoteAt (s, note.pitch) && doubled.hasNoteAt (s + 16, note.pitch);

        for (int steps = 33; steps <= 64; ++steps)
            setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));

        for (int steps = 63; steps >= 8; --steps)
            setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));

        const int depth = undoDepth (proc);

        check (tiled && depth == 1 && patternJson (proc) == before.toJson(),
               juce::String ("steps: 16 -> 32 repeats the pattern") + (tiled ? "" : " (it does not)")
                   + "; a sweep over 104 values is one undo step that brings the original back (" + juce::String (depth) + " steps)");
    }

    {
        Processor proc;

        for (int i = 0; i < 5; ++i)
        {
            proc.pushUndo();
            proc.toggleNoteAt (i, 70 + i);
        }

        for (int repeat = 0; repeat < 3; ++repeat)
        {
            for (int steps = 17; steps <= 64; ++steps)
                setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));

            for (int steps = 63; steps >= 8; --steps)
                setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));
        }

        const int depth = undoDepth (proc);
        check (depth == 6 && patternJson (proc) == ihni::makeDemoPattern().toJson(),
               "steps: five earlier edits survive a sweep over 300 values (" + juce::String (depth) + " undo steps, 6 expected)");
    }

    // The same through the call the editor uses.
    {
        Processor proc;
        proc.setPatternLength (24);
        const bool follows = proc.getPatternNumSteps() == 24 && getIntParam (proc, Processor::paramPatternSteps) == 24;
        proc.setPatternLength (3);
        const bool lowerLimit = proc.getPatternNumSteps() == 8 && getIntParam (proc, Processor::paramPatternSteps) == 8;
        proc.setPatternLength (500);
        const bool upperLimit = proc.getPatternNumSteps() == 64 && getIntParam (proc, Processor::paramPatternSteps) == 64;
        const int depth = undoDepth (proc);

        check (follows && lowerLimit && upperLimit && depth == 1 && proc.getPatternNumSteps() == 16,
               "steps: setPatternLength sets pattern and parameter, keeps to 8..64, is one undo step (" + juce::String (depth) + ")");
    }

    {
        Processor proc;
        proc.setPatternLength (24);
        proc.toggleNoteAt (0, 80);
        proc.setPatternLength (12);
        const int depth = undoDepth (proc);
        check (depth == 2, "steps: an edit between two length changes starts a new undo step (" + juce::String (depth) + " steps, 2 expected)");
    }

    // Undo ends a run of length changes, also when it finds nothing to undo:
    // the next length change is an undo step of its own.
    for (const bool throughParameter : { false, true })
    {
        Processor proc;
        const auto original = patternJson (proc);

        const auto setLength = [&] (int steps)
        {
            if (throughParameter)
                setParam (proc, Processor::paramPatternSteps, static_cast<float> (steps));
            else
                proc.setPatternLength (steps);
        };

        setLength (8);
        setLength (16);     // the original again: undoing this would change nothing
        proc.undoPattern(); // ... so the entry is dropped and nothing is undone
        const bool nothingUndone = patternJson (proc) == original && ! proc.canUndo();

        setLength (32);
        const bool canUndoTheNext = proc.getPatternNumSteps() == 32 && proc.canUndo();
        proc.undoPattern();
        const bool restored = patternJson (proc) == original && getIntParam (proc, Processor::paramPatternSteps) == 16 && ! proc.canUndo();

        for (int steps = 20; steps <= 60; steps += 4)
            setLength (steps);

        const int depthOfSweep = undoDepth (proc);

        check (nothingUndone && canUndoTheNext && restored && depthOfSweep == 1 && patternJson (proc) == original,
               juce::String ("undo: 16 -> 8 -> 16, Undo, then 32 ") + (throughParameter ? "(the host sets the parameter)" : "(setPatternLength)")
                   + ": the change to 32 " + (canUndoTheNext ? "can" : "cannot") + " be undone, Undo "
                   + (restored ? "brings back" : "does not bring back") + " the 16 steps, a sweep after that is "
                   + juce::String (depthOfSweep) + " undo steps (1 expected)");
    }

    {
        auto pattern = ihni::makeDemoPattern();
        pattern.resizeAndWrap (32);
        pattern.addNote (20, 70, 0.8f, 1.0f); // something only the second half has
        pattern.addNote (31, 71, 0.8f, 1.0f);

        Processor proc;
        loadPattern (proc, pattern); // 32 steps and an empty undo history
        const auto full = patternJson (proc);

        proc.setPatternLength (16);
        proc.setPatternLength (32);
        proc.undoPattern(); // nothing to undo
        const bool unchanged = patternJson (proc) == full && ! proc.canUndo();

        proc.setPatternLength (16);
        proc.pushUndo();
        proc.toggleNoteAt (3, 60);
        proc.undoPattern();
        const bool noteUndone = proc.getPatternNumSteps() == 16 && ! proc.snapshotPattern().hasNoteAt (3, 60) && proc.canUndo();
        proc.undoPattern();

        check (unchanged && noteUndone && patternJson (proc) == full && ! proc.canUndo(),
               "undo: 32 -> 16 -> 32, Undo, 16, a note drawn, Undo, Undo: the second Undo brings back the half that was cut off ("
                   + juce::String (proc.getPatternNumSteps()) + " steps, " + juce::String (static_cast<int> (proc.snapshotPattern().countNotes()))
                   + " notes; 32 and " + juce::String (static_cast<int> (pattern.countNotes())) + " expected)");
    }

    // Undo takes the generation count back together with the pattern.
    {
        Processor proc;
        const auto before = patternJson (proc);
        int presses = 0;

        while (patternJson (proc) == before && presses < 50) // one press nearly always changes something
        {
            proc.evolvePattern();
            ++presses;
        }

        const int generationAfter = proc.getStoryGeneration();
        proc.undoPattern();

        check (presses >= 1 && generationAfter == presses && patternJson (proc) == before && proc.getStoryGeneration() == presses - 1,
               "undo: Evolve counts the generation up to " + juce::String (generationAfter) + ", Undo takes it back to "
                   + juce::String (proc.getStoryGeneration()) + " (" + juce::String (presses - 1) + " expected) with the pattern");
    }

    {
        Processor proc;
        setParam (proc, Processor::paramPatternSteps, 13.0f);
        check (proc.getPatternNumSteps() == 13 && proc.snapshotPattern().countNotes() == 9,
               "steps: a length the dropdown does not list (13) works like any other");
    }

    {
        Processor proc;
        const int v0 = proc.getPatternVersion();
        proc.toggleNoteAt (1, 60);
        const int v1 = proc.getPatternVersion();
        proc.setPatternLength (20);
        const int v2 = proc.getPatternVersion();
        proc.undoPattern();
        const int v3 = proc.getPatternVersion();
        check (v1 > v0 && v2 > v1 && v3 > v2, "steps: the pattern version counts every change");
    }

    // The undo history is bounded, and a repeated pushUndo costs nothing.
    {
        Processor proc;

        for (int i = 0; i < 60; ++i)
        {
            proc.pushUndo();
            proc.toggleNoteAt (i % 16, 40 + i);
        }

        const int depth = undoDepth (proc);
        check (depth >= 40 && depth <= 48, "undo: history stays bounded (" + juce::String (depth) + " steps after 60 edits)");
    }

    {
        Processor proc;

        for (int i = 0; i < 5; ++i)
            proc.pushUndo();

        proc.toggleNoteAt (0, 80);
        proc.pushUndo();
        proc.pushUndo();
        proc.undoPattern();

        check (! proc.snapshotPattern().hasNoteAt (0, 80) && ! proc.canUndo(),
               "undo: one press undoes the edit, however often pushUndo was called without a change");
    }

    // Host automation arrives on the audio thread: that thread must not
    // rebuild the pattern or touch the undo history. The message thread
    // does it shortly after.
    {
        Processor proc;
        const auto& style = ihni::getStyleList()[3];

        std::thread other ([&proc]
        {
            setParam (proc, Processor::paramPatternSteps, 40.0f);
            setParam (proc, Processor::paramGenStyle, 3.0f);
        });
        other.join();

        const int stepsRightAfter = proc.getPatternNumSteps();
        const bool undoRightAfter = proc.canUndo();

        for (int i = 0; i < 300 && getIntParam (proc, Processor::paramGenRoot) != style.root; ++i)
        {
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
            juce::Timer::callPendingTimersSynchronously();
        }

        check (stepsRightAfter == 16 && ! undoRightAfter,
               "threads: Pattern Length and Style set from another thread are not applied on that thread ("
                   + juce::String (stepsRightAfter) + " steps right after, 16 expected)");
        check (proc.getPatternNumSteps() == style.steps && getIntParam (proc, Processor::paramPatternSteps) == style.steps
                   && getIntParam (proc, Processor::paramGenRoot) == style.root && proc.canUndo(),
               "threads: the message thread applies them shortly after (" + juce::String (proc.getPatternNumSteps())
                   + " steps, root " + juce::String (getIntParam (proc, Processor::paramGenRoot)) + ")");
    }
}

//==============================================================================
// 13. Style: applied from the parameter, notes kept, one undo step
//==============================================================================
/** What a host hears from the plug-in. */
struct HostListener : public juce::AudioProcessorListener
{
    void audioProcessorParameterChanged (juce::AudioProcessor*, int index, float) override
    {
        ++changes;
        changed.push_back (index);

        if (openGestures[index] <= 0)
            ++changesOutsideGesture;
    }

    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails& details) override
    {
        if (details.nonParameterStateChanged)
            ++stateChangedNotices;
    }

    void audioProcessorParameterChangeGestureBegin (juce::AudioProcessor*, int index) override
    {
        ++begins;
        ++openGestures[index];
    }

    void audioProcessorParameterChangeGestureEnd (juce::AudioProcessor*, int index) override
    {
        ++ends;
        --openGestures[index];
    }

    int begins = 0, ends = 0, changes = 0, changesOutsideGesture = 0, stateChangedNotices = 0;
    std::vector<int> changed; // the parameters that changed, in the order of the notices
    std::map<int, int> openGestures;
};

void testStyle()
{
    const auto& styles = ihni::getStyleList();
    const int numStyles = static_cast<int> (styles.size()) - 1;
    int applied = 0, kept = 0, restored = 0, oneUndoStep = 0;

    for (int index = 1; index <= numStyles; ++index)
    {
        Processor proc;
        setParam (proc, Processor::paramGenRoot, 11.0f);
        setParam (proc, Processor::paramGenScale, 4.0f);
        const auto patternBefore = patternJson (proc);
        const auto parametersBefore = parameterValues (proc);

        // The style is only noted inside the host's call; the processor's
        // timer applies it a moment later. The test does not wait for that.
        setParam (proc, Processor::paramGenStyle, static_cast<float> (index));
        proc.applyPendingParameterChanges();

        const auto& style = styles[static_cast<size_t> (index)];
        const auto pattern = proc.snapshotPattern();

        if (getIntParam (proc, Processor::paramGenRoot) == style.root
            && getIntParam (proc, Processor::paramGenScale) == style.scaleIndex
            && getIntParam (proc, Processor::paramGenIntensity) == style.intensity
            && proc.getPatternNumSteps() == juce::jlimit (8, 64, style.steps)
            && getIntParam (proc, Processor::paramPatternSteps) == proc.getPatternNumSteps())
            ++applied;

        if (pattern.countNotes() >= 10 && pattern.hasNoteAt (0, 36) && pattern.hasNoteAt (14, 31))
            ++kept;

        proc.undoPattern();

        if (patternJson (proc) == patternBefore && parameterValues (proc) == parametersBefore)
            ++restored;

        if (! proc.canUndo())
            ++oneUndoStep;
    }

    check (numStyles == 8 && applied == numStyles,
           "style: choosing a style applies its root, scale, strength and length (" + juce::String (applied) + " of " + juce::String (numStyles) + " styles)");
    check (kept == numStyles, "style: the notes are kept (" + juce::String (kept) + " of " + juce::String (numStyles) + ")");
    check (restored == numStyles && oneUndoStep == numStyles,
           "style: one Undo brings back the pattern and the settings (" + juce::String (restored) + " restored, "
               + juce::String (oneUndoStep) + " with exactly one undo step)");

    {
        Processor proc;
        setParam (proc, Processor::paramGenRoot, 9.0f);
        setParam (proc, Processor::paramGenStyle, 0.0f);
        proc.applyPendingParameterChanges();
        check (getIntParam (proc, Processor::paramGenRoot) == 9 && ! proc.canUndo(), "style: Off changes nothing");
    }

    // The host sets Style. While it is telling the plug-in about one
    // parameter, a host does not listen to what the plug-in changes in
    // answer, so nothing else may change inside that call. The style's
    // settings follow once the call has returned, and the host is told about
    // each of them. (Darkpsy differs from the defaults in all four.)
    {
        Processor proc;
        const int index = 6;
        const auto& style = styles[static_cast<size_t> (index)];
        const auto indexOf = [&proc] (const char* id) { return proc.getAPVTS().getParameter (id)->getParameterIndex(); };

        const auto patternBefore = patternJson (proc);
        const auto settingsBefore = std::vector<int> { getIntParam (proc, Processor::paramGenRoot), getIntParam (proc, Processor::paramGenScale),
                                                       getIntParam (proc, Processor::paramGenIntensity), getIntParam (proc, Processor::paramPatternSteps) };
        const auto settings = [&proc]
        {
            return std::vector<int> { getIntParam (proc, Processor::paramGenRoot), getIntParam (proc, Processor::paramGenScale),
                                      getIntParam (proc, Processor::paramGenIntensity), getIntParam (proc, Processor::paramPatternSteps) };
        };

        HostListener listener;
        proc.addListener (&listener);

        setParam (proc, Processor::paramGenStyle, static_cast<float> (index));

        const auto insideTheCall = listener.changed;
        const bool nothingElseChanged = settings() == settingsBefore && patternJson (proc) == patternBefore && ! proc.canUndo();

        proc.applyPendingParameterChanges();
        proc.removeListener (&listener);

        const std::set<int> afterwards (listener.changed.begin() + static_cast<std::ptrdiff_t> (insideTheCall.size()), listener.changed.end());
        const std::set<int> expected { indexOf (Processor::paramGenRoot), indexOf (Processor::paramGenScale),
                                       indexOf (Processor::paramGenIntensity), indexOf (Processor::paramPatternSteps) };

        check (insideTheCall == std::vector<int> { indexOf (Processor::paramGenStyle) } && nothingElseChanged,
               "style: while the host sets Style, no other parameter changes and nothing is applied ("
                   + juce::String (static_cast<int> (insideTheCall.size())) + " parameter notices inside the call, 1 expected)");
        check (afterwards == expected && listener.begins == 4 && listener.ends == 4 && listener.changesOutsideGesture == 1
                   && settings() == std::vector<int> { style.root, style.scaleIndex, style.intensity, style.steps }
                   && proc.getPatternNumSteps() == style.steps && proc.canUndo(),
               "style: once the call has returned, Root, Scale, Strength and Pattern Length are set and the host is told about each, as a gesture ("
                   + juce::String (static_cast<int> (afterwards.size())) + " parameters announced, " + juce::String (listener.begins) + " gestures; 4 and 4 expected)");
    }

    // Nobody has to ask for that: the processor's timer does it.
    {
        Processor proc;
        const auto& style = styles[3];
        setParam (proc, Processor::paramGenStyle, 3.0f);

        for (int i = 0; i < 300 && ! proc.canUndo(); ++i)
        {
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
            juce::Timer::callPendingTimersSynchronously();
        }

        check (getIntParam (proc, Processor::paramGenRoot) == style.root && getIntParam (proc, Processor::paramGenScale) == style.scaleIndex && proc.canUndo(),
               "style: a style set by the host is applied by the processor's timer shortly after (root "
                   + juce::String (getIntParam (proc, Processor::paramGenRoot)) + ", " + juce::String (style.root) + " expected)");
    }

    // Applying a style directly keeps a consistent length and syncs the parameter.
    {
        Processor proc;
        proc.applyStylePreset (1); // Acid: 16 steps
        check (proc.getPatternNumSteps() == 16, "style: length applied");
        check (getIntParam (proc, Processor::paramPatternSteps) == 16, "style: steps parameter synced");

        proc.applyStylePreset (5); // Progressive Psy: 32 steps
        check (proc.getPatternNumSteps() == 32 && getIntParam (proc, Processor::paramPatternSteps) == 32
                   && proc.snapshotPattern().countNotes() == 20,
               "style: a longer style repeats the notes into its length");
    }

    // A saved project has its own root and length next to its style:
    // loading it must not apply the style again.
    {
        Processor proc;
        auto pattern = ihni::makeDemoPattern();
        pattern.resizeAndWrap (24);

        loadStateText (proc, wrapPattern (pattern.toJson(),
                                          paramsField ("<PARAM id=\"genStyle\" value=\"3\"/><PARAM id=\"genRoot\" value=\"5\"/>"
                                                       "<PARAM id=\"genScale\" value=\"1\"/><PARAM id=\"patternSteps\" value=\"40\"/>")));

        check (getIntParam (proc, Processor::paramGenStyle) == 3 && getIntParam (proc, Processor::paramGenRoot) == 5
                   && getIntParam (proc, Processor::paramGenScale) == 1 && ! proc.canUndo(),
               "style: loading a state does not apply its style again (root " + juce::String (getIntParam (proc, Processor::paramGenRoot)) + ", 5 expected)");
        check (proc.getPatternNumSteps() == 24 && getIntParam (proc, Processor::paramPatternSteps) == 24,
               "state: the pattern's length wins over a Steps value that disagrees (" + juce::String (proc.getPatternNumSteps())
                   + " steps, parameter " + juce::String (getIntParam (proc, Processor::paramPatternSteps)) + ")");
    }
}

//==============================================================================
// 14. State: round trip, older states, states that are damaged or hostile
//==============================================================================
void testState()
{
    // Every parameter and the pattern come back from a saved state.
    {
        Processor a;
        setParam (a, Processor::paramGenStyle, 5.0f);
        a.applyPendingParameterChanges(); // the style's own settings are in place now; they are changed again below

        int index = 0;
        for (auto* parameter : a.getParameters())
        {
            const auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (parameter);

            if (ranged == nullptr || ranged->paramID == Processor::paramGenStyle || ranged->paramID == Processor::paramPatternSteps)
                continue;

            // Some value the parameter can hold (switches and lists have
            // few) that is not its default.
            const auto snapped = [ranged] (float v) { return ranged->convertTo0to1 (ranged->convertFrom0to1 (v)); };
            const float defaultValue = parameter->getDefaultValue();

            float value = snapped (0.15f + 0.7f * static_cast<float> ((index * 37) % 100) / 100.0f);
            if (std::abs (value - defaultValue) < 0.2f)
                value = snapped (defaultValue < 0.5f ? 0.9f : 0.1f);

            parameter->setValueNotifyingHost (value);
            ++index;
        }

        a.setPatternLength (28);
        a.toggleNoteAt (5, 61);
        a.toggleNoteAt (27, 99);
        a.evolvePattern();

        int atDefault = 0;
        for (auto* parameter : a.getParameters())
            if (std::abs (parameter->getValue() - parameter->getDefaultValue()) < 1.0e-6f)
                ++atDefault;

        const auto saved = saveState (a);

        Processor b;
        prime (b);
        b.setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));

        int different = 0;
        for (int i = 0; i < a.getParameters().size(); ++i)
            if (std::abs (a.getParameters()[i]->getValue() - b.getParameters()[i]->getValue()) > 1.0e-5f)
                ++different;

        check (index == 14 && atDefault == 0 && different == 0,
               "state: all 16 parameters come back (" + juce::String (different) + " differ; " + juce::String (atDefault) + " were left at their default)");
        check (patternJson (b) == patternJson (a) && b.getPatternNumSteps() == 28 && b.getStoryGeneration() == a.getStoryGeneration(),
               "state: the pattern and the generation count come back");
        check (! b.canUndo(), "state: loading a host state empties the undo history");
        check (saveState (b) == saved, "state: save -> load -> save gives the same bytes");

        const auto parsed = juce::JSON::parse (stateText (a));
        check (parsed.isObject() && parsed.hasProperty ("pattern") && parsed.hasProperty ("params") && parsed.hasProperty ("generation"),
               "state: still a JSON object with the pattern, params and generation fields");
    }

    // A parameter changed just before saving is in the state.
    {
        Processor a;
        setParam (a, Processor::paramFxSwing, 33.0f);
        setParam (a, Processor::paramFxOctave, 2.0f);
        const auto saved = saveState (a);

        Processor b;
        b.setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        check (getIntParam (b, Processor::paramFxSwing) == 33 && getIntParam (b, Processor::paramFxOctave) == 2,
               "state: a parameter changed just before saving is saved (swing " + juce::String (getParam (b, Processor::paramFxSwing))
                   + ", octave " + juce::String (getParam (b, Processor::paramFxOctave)) + ")");
    }

    // States written by v0.7.0.
    {
        const auto old = stateBlob (v070StateText);

        Processor proc;
        prime (proc);
        proc.setStateInformation (old.getData(), static_cast<int> (old.getSize()));

        check (proc.getPatternNumSteps() == 24 && proc.snapshotPattern().hasNoteAt (5, 61) && proc.snapshotPattern().countNotes() == 16
                   && getIntParam (proc, Processor::paramFxSwing) == 41 && getIntParam (proc, Processor::paramGenRoot) == 7
                   && getIntParam (proc, Processor::paramPatternSteps) == 24,
               "state: a state written by v0.7.0 loads (" + juce::String (proc.getPatternNumSteps()) + " steps, swing "
                   + juce::String (getParam (proc, Processor::paramFxSwing)) + ", root " + juce::String (getParam (proc, Processor::paramGenRoot)) + ")");

        Processor withoutTerminator;
        withoutTerminator.setStateInformation (old.getData(), static_cast<int> (old.getSize()) - 1);
        check (patternJson (withoutTerminator) == patternJson (proc) && parameterValues (withoutTerminator) == parameterValues (proc),
               "state: the same state without its terminating NUL loads the same");
    }

    {
        Processor proc;
        auto pattern = ihni::makeDemoPattern();
        pattern.toggleNote (7, 70);
        loadStateText (proc, pattern.toJson());
        check (patternJson (proc) == pattern.toJson(), "state: the oldest format (the pattern JSON alone) loads");
    }

    {
        Processor proc;
        setParam (proc, Processor::paramFxSwing, 20.0f);
        auto pattern = ihni::makeDemoPattern();
        pattern.toggleNote (1, 71);
        loadStateText (proc, wrapPattern (pattern.toJson()));
        check (patternJson (proc) == pattern.toJson() && getIntParam (proc, Processor::paramFxSwing) == 20,
               "state: a state with a pattern only leaves the parameters alone");
    }

    {
        Processor proc;
        setParam (proc, Processor::paramFxOctave, 2.0f);
        setParam (proc, Processor::paramGenRoot, 4.0f);
        loadStateText (proc, wrapPattern (ihni::makeDemoPattern().toJson(), paramsField ("<PARAM id=\"fxSwing\" value=\"20\"/>")));
        check (getIntParam (proc, Processor::paramFxSwing) == 20 && getIntParam (proc, Processor::paramFxOctave) == 0
                   && getIntParam (proc, Processor::paramGenRoot) == 0,
               "state: parameters missing from the state go back to their defaults");
    }

    // Data that is not a usable state changes nothing: not the pattern,
    // not the parameters, not the undo history.
    {
        juce::String good;
        {
            Processor proc;
            prime (proc);
            good = stateText (proc);
        }

        struct Blob
        {
            juce::String name;
            juce::MemoryBlock data;
        };

        std::vector<Blob> blobs;
        const auto add = [&blobs] (const char* name, const juce::String& text) { blobs.push_back ({ name, stateBlob (text) }); };
        const auto demo = ihni::makeDemoPattern().toJson();

        blobs.push_back ({ "no data", {} });
        add ("not JSON", "hello world");
        add ("a JSON array", "[1,2,3]");
        add ("a JSON number", "42");
        add ("an empty object", "{}");
        add ("pattern is a number", "{\"pattern\": 5}");
        add ("pattern is not JSON", "{\"pattern\": \"nope\"}");
        add ("pattern without notes", wrapPattern ("{\"steps\":16}"));
        add ("pattern without steps", wrapPattern ("{\"notes\":[]}"));
        add ("params is a number", wrapPattern (demo, ", \"params\": 7"));
        add ("params is not XML", wrapPattern (demo, ", \"params\": \"<<<\""));
        add ("params of another plug-in", wrapPattern (demo, ", \"params\": \"<OTHERPLUGIN><PARAM id=\\\"fxSwing\\\" value=\\\"77\\\"/></OTHERPLUGIN>\""));
        add ("a later format version", "{\"version\": 99, " + wrapPattern (demo).substring (1));

        for (const int cut : { 1, 10, 50, 120, good.length() / 2, good.length() - 30, good.length() - 2 })
            blobs.push_back ({ "a state cut off after " + juce::String (cut) + " characters", stateBlob (good.substring (0, cut), cut % 2 == 0) });

        {
            const unsigned char invalid[] = { '{', 0xff, 0xfe, 0xc3, 0x28, '}', 0 };
            blobs.push_back ({ "invalid UTF-8", juce::MemoryBlock (invalid, sizeof (invalid)) });
        }

        {
            juce::MemoryBlock noise;
            juce::Random random (1);

            for (int i = 0; i < 4096; ++i)
            {
                const auto byte = static_cast<char> (1 + random.nextInt (255));
                noise.append (&byte, 1);
            }

            blobs.push_back ({ "random bytes", noise });
        }

        {
            juce::MemoryBlock spaces (17 * 1024 * 1024, false);
            std::memset (spaces.getData(), ' ', spaces.getSize());
            blobs.push_back ({ "17 MiB of spaces", spaces });
        }

        int untouched = 0;
        juce::String touched;

        for (const auto& blob : blobs)
        {
            Processor proc;
            prime (proc);
            const auto patternBefore = patternJson (proc);
            const auto parametersBefore = parameterValues (proc);

            proc.setStateInformation (blob.data.getData(), static_cast<int> (blob.data.getSize()));

            const bool same = patternJson (proc) == patternBefore && parameterValues (proc) == parametersBefore;
            const int depth = undoDepth (proc);

            if (same && depth == 3)
                ++untouched;
            else
                touched << blob.name << (same ? " (undo history lost); " : " (pattern or parameters changed); ");
        }

        check (untouched == static_cast<int> (blobs.size()),
               "state: " + juce::String (untouched) + " of " + juce::String (static_cast<int> (blobs.size()))
                   + " unusable states change nothing" + (touched.isEmpty() ? juce::String() : ": " + touched));
    }

    // Values in a readable state are checked before they are used.
    {
        Processor proc;
        loadStateText (proc, wrapPattern ("{\"steps\":4,\"notes\":[[[40,0.8,1]],[],[[43,0.8,1]],[]]}"));
        check (proc.getPatternNumSteps() == 8 && getIntParam (proc, Processor::paramPatternSteps) == 8
                   && proc.snapshotPattern().hasNoteAt (4, 40) && proc.snapshotPattern().hasNoteAt (6, 43),
               "state: a 4-step pattern is repeated to the shortest length, 8 (pattern " + juce::String (proc.getPatternNumSteps())
                   + ", parameter " + juce::String (getIntParam (proc, Processor::paramPatternSteps)) + ")");
    }

    {
        Processor proc;
        loadStateText (proc, wrapPattern ("{\"steps\":500,\"notes\":[[[40,0.8,1]]]}"));
        check (proc.getPatternNumSteps() <= 64 && getIntParam (proc, Processor::paramPatternSteps) == proc.getPatternNumSteps(),
               "state: a 500-step pattern is cut to what the plug-in holds (" + juce::String (proc.getPatternNumSteps()) + " steps)");
    }

    {
        Processor proc;
        juce::String many;
        for (int i = 0; i < 300; ++i)
            many << (i > 0 ? "," : "") << "[" << (i % 128) << ",0.8,1]";

        loadStateText (proc, wrapPattern ("{\"steps\":16,\"notes\":[[" + many + "],[[60,7,-3],[60,0.5,0.5],[300,0.5,0.5],[-9,1e30,1e30],[61,\"x\",null]]]}"));

        const auto pattern = proc.snapshotPattern();
        check (mostNotesInAStep (pattern) <= ihni::Pattern::maxNotesPerStep && countRepeatedPitches (pattern) == 0 && allValuesInRange (proc),
               "state: 300 notes in a step, repeated pitches and out-of-range numbers are brought into range (most notes in a step "
                   + juce::String (mostNotesInAStep (pattern)) + ", repeated pitches " + juce::String (countRepeatedPitches (pattern)) + ")");
    }

    {
        Processor proc;
        loadStateText (proc, wrapPattern (ihni::makeDemoPattern().toJson(),
                                          paramsField ("<PARAM id=\"fxSwing\" value=\"NaN\"/><PARAM id=\"fxGate\" value=\"inf\"/>"
                                                       "<PARAM id=\"fxVelAmount\" value=\"-inf\"/><PARAM id=\"fxOctave\" value=\"1e9\"/>"
                                                       "<PARAM id=\"previewLevel\" value=\"-5\"/><PARAM id=\"previewCutoff\" value=\"NaN\"/>"
                                                       "<PARAM id=\"genRoot\" value=\"99\"/><PARAM id=\"patternSteps\" value=\"1000\"/>"
                                                       "<PARAM id=\"nothing\" value=\"3\"/><PARAM id=\"fxHumanize\" value=\"12\"/>"
                                                       "<PARAM id=\"fxHumanize\" value=\"80\"/><JUNK x=\"1\"/>")));

        const auto text = stateText (proc);
        check (allValuesInRange (proc) && proc.getPatternNumSteps() == 16 && getIntParam (proc, Processor::paramPatternSteps) == 16
                   && ! text.contains ("JUNK") && ! text.contains ("nothing"),
               "state: NaN, infinite, out-of-range and unknown parameter entries leave every parameter a valid value");

        Host host (proc, 48000.0);
        host.setPpq (0.0);
        const float level = host.levelAtEndOf (1.0);
        check (level <= 1.0f && host.eventsOutsideBlock == 0, "state: ... and the plug-in plays normally afterwards");
    }

    // A preset load is one undo step; a host state load takes the history with it.
    {
        Processor proc;
        prime (proc);
        const auto saved = saveState (proc);
        proc.setStateInformation (saved.getData(), static_cast<int> (saved.getSize()));
        check (! proc.canUndo(), "state: the undo history does not survive a host state load");
    }

    // Some hosts restore the state from a thread of their own. Pattern and
    // parameters are in place when the call returns; the undo history is the
    // message thread's and goes before the next edit or Undo, or with the
    // processor's timer.
    {
        Processor source;
        source.toggleNoteAt (9, 52);
        setParam (source, Processor::paramFxSwing, 27.0f);
        const auto saved = saveState (source);

        const auto loadOnAnotherThread = [&saved] (Processor& proc)
        {
            std::thread hostThread ([&] { proc.setStateInformation (saved.getData(), static_cast<int> (saved.getSize())); });
            hostThread.join();
        };

        Processor proc;
        prime (proc);
        loadOnAnotherThread (proc);
        const bool loaded = patternJson (proc) == patternJson (source) && getIntParam (proc, Processor::paramFxSwing) == 27;

        proc.undoPattern(); // must not bring back what was there before the load

        check (loaded && patternJson (proc) == patternJson (source) && ! proc.canUndo(),
               juce::String ("state: loaded from another thread: pattern and parameters ") + (loaded ? "are" : "are not")
                   + " there when the call returns, and Undo " + (patternJson (proc) == patternJson (source) ? "leaves them alone" : "brings back the old pattern"));

        Processor other;
        prime (other);
        loadOnAnotherThread (other);

        for (int i = 0; i < 300 && other.canUndo(); ++i)
        {
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
            juce::Timer::callPendingTimersSynchronously();
        }

        check (! other.canUndo() && patternJson (other) == patternJson (source),
               "state: loaded from another thread: the processor's timer empties the undo history shortly after");
    }

    // The host hears about what it cannot see as a parameter, and the
    // plug-in's own parameter changes come as gestures.
    {
        Processor proc;
        HostListener listener;
        proc.addListener (&listener);

        setParam (proc, Processor::paramGenStyle, 5.0f); // one change of the test's own, outside a gesture
        proc.undoPattern();
        proc.setPatternLength (40);
        proc.randomizePatternExtend();
        proc.toggleNoteAt (2, 62);

        proc.removeListener (&listener);

        check (listener.stateChangedNotices >= 5,
               "host: told that the state changed after every edit (" + juce::String (listener.stateChangedNotices) + " notices for 5 edits)");
        check (listener.begins > 0 && listener.begins == listener.ends && listener.changesOutsideGesture <= 1,
               "host: the plug-in's own parameter changes are bracketed as gestures (" + juce::String (listener.begins) + " begun, "
                   + juce::String (listener.ends) + " ended, " + juce::String (listener.changesOutsideGesture) + " changes outside one)");
    }
}

/** Kept apart and run last: a host that passes no data must not bring the plug-in down. */
void testStateWithoutData()
{
    Processor proc;
    prime (proc);
    const auto before = patternJson (proc);

    proc.setStateInformation (nullptr, 0);
    proc.setStateInformation (nullptr, 100);
    proc.setStateInformation ("x", -5);

    check (patternJson (proc) == before && proc.canUndo(), "state: a null pointer or a negative size is ignored");
}

//==============================================================================
// 15. User presets
//==============================================================================
void testPresets (const juce::File& scratch)
{
    struct Name
    {
        const char* typed;
        const char* stored;
    };

    juce::String wrong;
    int names = 0;

    for (const auto name : { Name { "My Preset", "My Preset" }, Name { "  spaced  ", "spaced" }, Name { "a/b", "a_b" },
                             Name { "a\\b:c*d?e\"f<g>h|i", "a_b_c_d_e_f_g_h_i" }, Name { "a.b", "a_b" }, Name { "name.", "name_" },
                             Name { "..", "__" }, Name { "../../etc/passwd", "______etc_passwd" }, Name { "CON", "CON_" },
                             Name { "con", "con_" }, Name { "NUL", "NUL_" }, Name { "COM1", "COM1_" }, Name { "lpt9", "lpt9_" },
                             Name { "COM", "COM" }, Name { "COM10", "COM10" }, Name { "", "Preset" }, Name { "   ", "Preset" },
                             Name { "~home", "_home" }, Name { "tab\there", "tab_here" }, Name { "line\nbreak", "line_break" },
                             Name { "Bass 01 (final)", "Bass 01 (final)" } })
    {
        ++names;
        const auto stored = Processor::sanitizePresetName (juce::String::fromUTF8 (name.typed));

        if (stored != juce::String::fromUTF8 (name.stored) || Processor::sanitizePresetName (stored) != stored)
            wrong << "'" << name.typed << "' -> '" << stored << "'; ";
    }

    check (wrong.isEmpty(), "presets: " + juce::String (names) + " names give the expected file names, and those stay as they are"
                                + (wrong.isEmpty() ? juce::String() : " - not: " + wrong));

    {
        // "Gruesse" with u-umlaut and sharp s, a note sign, two Japanese characters, and a keyboard emoji.
        const auto unicode = juce::String::fromUTF8 ("Gr\xc3\xbc\xc3\x9f" "e \xe2\x99\xab \xe6\x97\xa5\xe6\x9c\xac \xf0\x9f\x8e\xb9");
        check (Processor::sanitizePresetName (unicode) == unicode, "presets: letters outside ASCII are kept as they are");
        check (Processor::sanitizePresetName (juce::String::repeatedString ("abcdefghij", 30)).length() <= 64,
               "presets: a 300-character name is shortened");
    }

    // The normal location is only looked at here, never written.
    {
        const auto redirected = Processor::getPresetsDirectory();
        Processor::setPresetsDirectoryOverride ({});
        const auto normal = Processor::getPresetsDirectory();
        Processor::setPresetsDirectoryOverride (redirected);

        check (normal != redirected && Processor::getPresetsDirectory() == redirected && normal.getFileName() == "Presets",
               "presets: the override moves the location, a default File restores the normal one");
    }

    const auto dir = scratch.getChildFile ("presets");
    Processor::setPresetsDirectoryOverride (dir);

    {
        Processor proc;
        const auto listed = proc.getUserPresetNames();
        check (listed.isEmpty() && ! dir.exists(), "presets: looking at the list does not create the folder");
        check (proc.suggestUserPresetName() == "Pattern 1" && ! proc.userPresetExists ("Pattern 1"),
               "presets: first suggested name is 'Pattern 1' ('" + proc.suggestUserPresetName() + "')");
    }

    Processor saved;
    prime (saved);

    // User preset round trip: save, load back, delete.
    {
        const auto presetName = juce::String ("FxTest Round Trip");
        const auto file = dir.getChildFile (presetName + ".json");

        check (saved.saveUserPreset (presetName), "preset: save reports success");
        check (saved.getUserPresetNames().contains (presetName) && file.existsAsFile(), "preset: saved file listed");
        check (saved.userPresetExists (presetName) && ! saved.userPresetExists ("Something Else"), "preset: an existing name is recognised");

        juce::MemoryBlock raw;
        file.loadFileAsData (raw);
        const auto parsed = juce::JSON::parse (file.loadFileAsString());
        check (raw.getSize() > 10 && std::memchr (raw.getData(), 0, raw.getSize()) == nullptr && parsed.isObject() && parsed.hasProperty ("pattern"),
               "preset: the file is plain JSON text");

        Processor proc;
        setParam (proc, Processor::paramFxSwing, 12.0f);
        proc.clearPattern();
        check (proc.snapshotPattern().countNotes() == 0, "preset: pattern cleared");
        const auto patternBefore = patternJson (proc);
        const auto parametersBefore = parameterValues (proc);

        check (proc.loadUserPreset (presetName), "preset: load succeeds");
        check (patternJson (proc) == patternJson (saved), "preset: pattern restored");
        check (parameterValues (proc) == parameterValues (saved), "preset: parameters restored");

        proc.undoPattern();
        check (patternJson (proc) == patternBefore && parameterValues (proc) == parametersBefore,
               "preset: one Undo brings back the pattern and the settings from before the load");

        check (saved.deleteUserPreset (presetName), "preset: delete reports success");
        check (! saved.getUserPresetNames().contains (presetName) && ! file.exists(), "preset: deleted");
        check (! saved.deleteUserPreset (presetName), "preset: deleting what is not there reports failure");
    }

    // Suggested names: the first one that is free.
    {
        saved.saveUserPreset ("Pattern 1");
        saved.saveUserPreset ("Pattern 2");
        saved.saveUserPreset ("Pattern 3");
        saved.deleteUserPreset ("Pattern 2");
        check (saved.suggestUserPresetName() == "Pattern 2", "presets: the suggestion is the first unused name ('" + saved.suggestUserPresetName() + "')");
        check (saved.userPresetExists ("Pattern 3") && saved.userPresetExists ("  Pattern 3 ") && ! saved.userPresetExists ("Pattern 2"),
               "presets: saving over an existing preset can be seen beforehand");
    }

    // What is listed: the .json files of the folder itself.
    const auto reference = dir.getChildFile ("Pattern 1.json");
    dir.getChildFile ("Broken.json").replaceWithText ("{\"pattern\": \"{\\\"steps\\\":16");
    dir.getChildFile ("Cut.json").replaceWithText (reference.loadFileAsString().substring (0, 200));
    dir.getChildFile ("Empty.json").create();
    dir.getChildFile ("notes.txt").replaceWithText ("not a preset");
    dir.getChildFile ("backup.json.bak").replaceWithText ("x");
    dir.getChildFile ("sub").createDirectory();
    dir.getChildFile ("sub").getChildFile ("Inner.json").replaceWithText ("{}");
    dir.getChildFile ("folder.json").createDirectory();
    reference.copyFileTo (dir.getChildFile ("My.Preset v2.json"));
    scratch.getChildFile ("outside.json").replaceWithText (reference.loadFileAsString());

    {
        const auto old = stateBlob (v070StateText);
        dir.getChildFile ("Old One.json").replaceWithData (old.getData(), old.getSize());
        dir.getChildFile ("11848554832100117109112.json").replaceWithData (old.getData(), old.getSize()); // the name v0.7.0 gave "v070 dump" on Linux
    }

    {
        const auto listed = saved.getUserPresetNames();
        check (listed.size() == 8 && listed.contains ("Pattern 1") && listed.contains ("Pattern 3") && listed.contains ("My.Preset v2")
                   && listed.contains ("Old One") && listed.contains ("11848554832100117109112")
                   && ! listed.contains ("Inner") && ! listed.contains ("notes") && ! listed.contains ("folder") && ! listed.contains ("backup.json"),
               "presets: the list holds the .json files of the folder and nothing else (" + listed.joinIntoString (", ") + ")");
    }

    // A preset that cannot be loaded says so and changes nothing.
    {
        int untouched = 0;
        juce::String loaded;

        for (const auto* name : { "Broken", "Cut", "Empty", "Does Not Exist", "sub/Inner", "../outside", "folder" })
        {
            Processor proc;
            proc.toggleNoteAt (1, 77);
            const auto patternBefore = patternJson (proc);
            const auto parametersBefore = parameterValues (proc);

            if (! proc.loadUserPreset (name) && patternJson (proc) == patternBefore && parameterValues (proc) == parametersBefore && ! proc.canUndo())
                ++untouched;
            else
                loaded << name << "; ";
        }

        check (untouched == 7, "presets: a preset that cannot be loaded returns false and leaves pattern, parameters and undo alone ("
                                   + juce::String (untouched) + " of 7" + (loaded.isEmpty() ? juce::String() : " - not: " + loaded) + ")");
    }

    // Preset files written by v0.7.0 (they end with a NUL).
    {
        Processor proc;
        check (proc.loadUserPreset ("Old One") && proc.getPatternNumSteps() == 24 && getIntParam (proc, Processor::paramFxSwing) == 41
                   && proc.snapshotPattern().hasNoteAt (5, 61),
               "presets: a preset file written by v0.7.0 loads");

        Processor other;
        check (other.loadUserPreset ("11848554832100117109112") && other.getPatternNumSteps() == 24,
               "presets: ... also under the digits-only file name v0.7.0 gave it on Linux and macOS");
    }

    {
        Processor proc;
        const bool loaded = proc.loadUserPreset ("My.Preset v2");
        const bool deleted = proc.deleteUserPreset ("My.Preset v2");
        check (loaded && deleted && ! dir.getChildFile ("My.Preset v2.json").exists(),
               "presets: a file with a name we would not give loads and deletes under its listed name");
    }

    // Awkward names end up as safe file names inside the folder.
    {
        const auto longName = juce::String::repeatedString ("abcdefghij", 30);
        const bool a = saved.saveUserPreset ("CON");
        const bool b = saved.saveUserPreset ("../../escape");
        const bool c = saved.saveUserPreset (longName);
        const bool d = saved.saveUserPreset ("a/b\\c");

        check (a && b && c && d && dir.getChildFile ("CON_.json").existsAsFile() && dir.getChildFile ("______escape.json").existsAsFile()
                   && dir.getChildFile ("a_b_c.json").existsAsFile() && dir.getChildFile (Processor::sanitizePresetName (longName) + ".json").existsAsFile()
                   && ! scratch.getParentDirectory().getChildFile ("escape.json").exists() && ! scratch.getChildFile ("escape.json").exists(),
               "presets: awkward names are saved under safe file names inside the folder");
        check (! saved.deleteUserPreset ("../outside") && scratch.getChildFile ("outside.json").existsAsFile(),
               "presets: delete stays inside the folder");
    }

    // A file that cannot be written: where it would go there is a folder with
    // something in it. Save says so and leaves nothing behind.
    {
        const auto taken = dir.getChildFile ("Taken.json");
        taken.createDirectory();
        taken.getChildFile ("inside.txt").replaceWithText ("x");
        const int filesBefore = dir.getNumberOfChildFiles (juce::File::findFiles);

        const bool reportedSuccess = saved.saveUserPreset ("Taken");

        check (! reportedSuccess && taken.isDirectory() && taken.getChildFile ("inside.txt").existsAsFile()
                   && dir.getNumberOfChildFiles (juce::File::findFiles) == filesBefore && ! saved.getUserPresetNames().contains ("Taken"),
               juce::String ("presets: a preset file that cannot be written makes save report ") + (reportedSuccess ? "success" : "failure")
                   + " (failure expected) and leaves no file behind");

        taken.deleteRecursively();
    }

    // Characters that take four bytes each in a file name (60 keyboard
    // emoji): the name is shortened to whole characters and to what every
    // file system takes, and the preset saves, lists, loads and deletes.
    {
        const auto keyboard = juce::String::fromUTF8 ("\xf0\x9f\x8e\xb9");
        const auto typed = juce::String::repeatedString (keyboard, 60);
        const auto stored = Processor::sanitizePresetName (typed);
        const auto threeBytes = juce::String::repeatedString (juce::String::fromUTF8 ("\xe6\x97\xa5"), 60);

        check (stored.length() >= 40 && stored.length() <= 60 && stored.getNumBytesAsUTF8() <= 200
                   && stored == juce::String::repeatedString (keyboard, stored.length()) && Processor::sanitizePresetName (stored) == stored
                   && Processor::sanitizePresetName (threeBytes) == threeBytes,
               "presets: 60 four-byte characters are shortened to whole characters and at most 200 bytes (" + juce::String (stored.length())
                   + " characters, " + juce::String (static_cast<int> (stored.getNumBytesAsUTF8())) + " bytes); 60 three-byte characters stay");

        Processor proc;
        proc.toggleNoteAt (2, 66);
        const bool wasSaved = proc.saveUserPreset (typed);
        const bool listed = proc.getUserPresetNames().contains (stored);

        Processor other;
        const bool loaded = other.loadUserPreset (stored) && patternJson (other) == patternJson (proc);
        const bool deleted = other.deleteUserPreset (stored) && ! other.getUserPresetNames().contains (stored);

        check (wasSaved && listed && loaded && deleted,
               juce::String ("presets: a name of 60 four-byte characters: saved ") + (wasSaved ? "yes" : "no") + ", listed " + (listed ? "yes" : "no")
                   + ", loaded " + (loaded ? "yes" : "no") + ", deleted " + (deleted ? "yes" : "no"));
    }

    // A file whose extension is spelled in capitals is listed, so it loads
    // and deletes under the listed name, also where file names are case-sensitive.
    {
        reference.copyFileTo (dir.getChildFile ("UPPER.JSON"));

        Processor proc;
        proc.clearPattern();
        const bool listed = proc.getUserPresetNames().contains ("UPPER");
        const bool loaded = proc.loadUserPreset ("UPPER") && proc.snapshotPattern().countNotes() > 0;
        const bool deleted = proc.deleteUserPreset ("UPPER") && ! proc.getUserPresetNames().contains ("UPPER");

        check (listed && loaded && deleted,
               juce::String ("presets: a file named UPPER.JSON: listed ") + (listed ? "yes" : "no") + ", loaded " + (loaded ? "yes" : "no")
                   + ", deleted " + (deleted ? "yes" : "no"));
    }

    // A location that cannot be created.
    {
        const auto blocker = scratch.getChildFile ("a-file");
        blocker.replaceWithText ("a file where the folder should be");
        Processor::setPresetsDirectoryOverride (blocker.getChildFile ("Presets"));

        Processor proc;
        check (! proc.saveUserPreset ("X") && proc.getUserPresetNames().isEmpty() && ! proc.loadUserPreset ("X") && ! proc.deleteUserPreset ("X"),
               "presets: a location that cannot be created makes save, load and delete report failure");

        Processor::setPresetsDirectoryOverride (dir);
    }
}

//==============================================================================
// 16. Evolve does not pile notes up
//==============================================================================
void testEvolveStaysBounded()
{
    int mostNotes = 0, mostInAStep = 0, repeatedPitches = 0, uncleanRuns = 0;
    size_t largestState = 0;

    for (int trial = 0; trial < 3; ++trial)
    {
        Processor proc;
        setParam (proc, Processor::paramPreviewEnabled, 0.0f);
        Host host (proc, 48000.0);

        for (int press = 1; press <= 300; ++press)
        {
            proc.evolvePattern();

            if (press % 25 == 0)
            {
                const auto pattern = proc.snapshotPattern();
                mostNotes = juce::jmax (mostNotes, static_cast<int> (pattern.countNotes()));
                mostInAStep = juce::jmax (mostInAStep, mostNotesInAStep (pattern));
                repeatedPitches += countRepeatedPitches (pattern);
                largestState = juce::jmax (largestState, saveState (proc).getSize());
            }
        }

        // One pass of what Evolve left: as many note-ons as notes.
        host.setPpq (0.0);
        host.run (96000 - 100, 512);
        host.stop();

        const auto balance = countBalance (host.events);
        if (! balance.isClean() || balance.ons != static_cast<int> (proc.snapshotPattern().countNotes()))
            ++uncleanRuns;
    }

    check (mostInAStep <= ihni::Pattern::maxNotesPerStep && repeatedPitches == 0,
           "evolve: 3 x 300 presses leave no step with a pitch twice (" + juce::String (repeatedPitches) + ") or more than "
               + juce::String (ihni::Pattern::maxNotesPerStep) + " notes (" + juce::String (mostInAStep) + ")");
    check (mostNotes <= 32, "evolve: the 16-step pattern stays a pattern (" + juce::String (mostNotes) + " notes at most, 10 at the start)");
    check (largestState < 8000, "evolve: the saved state stays small (" + juce::String (static_cast<int> (largestState)) + " bytes at most)");
    check (uncleanRuns == 0, "evolve: the result plays one note-on and one note-off per note (" + juce::String (uncleanRuns) + " of 3 runs do not)");
}

//==============================================================================
// Editor helpers. Controls are found through the component tree (type, text,
// tooltip), nothing is put on the desktop, and menus are never opened.
//==============================================================================
template <typename Type>
void collect (juce::Component& root, std::vector<Type*>& out)
{
    for (auto* child : root.getChildren())
    {
        if (auto* typed = dynamic_cast<Type*> (child))
            out.push_back (typed);

        collect (*child, out);
    }
}

template <typename Type>
Type* findFirst (juce::Component& root)
{
    std::vector<Type*> all;
    collect (root, all);
    return all.empty() ? nullptr : all.front();
}

/** A direct child button of `parent` with this text (the toolbar and the
 *  preset panel both have a "Save" button, so the parent matters). */
juce::Button* buttonIn (juce::Component* parent, const juce::String& text)
{
    if (parent != nullptr)
        for (auto* child : parent->getChildren())
            if (auto* button = dynamic_cast<juce::Button*> (child))
                if (button->getButtonText() == text)
                    return button;

    return nullptr;
}

/** The dropdown to the right of the toolbar label with this text
 *  ("Style", "Root", "Scale", "Strength", "Steps", "Oct"). */
juce::ComboBox* comboFor (juce::Component& editor, const juce::String& labelText)
{
    juce::Label* label = nullptr;

    for (auto* child : editor.getChildren())
        if (auto* l = dynamic_cast<juce::Label*> (child))
            if (l->getText() == labelText && l->getJustificationType() == juce::Justification::centredRight)
                label = l;

    juce::ComboBox* best = nullptr;

    if (label != nullptr)
        for (auto* child : editor.getChildren())
            if (auto* combo = dynamic_cast<juce::ComboBox*> (child))
                if (std::abs (combo->getBounds().getCentreY() - label->getBounds().getCentreY()) < 10
                    && combo->getX() >= label->getRight() - 2
                    && (best == nullptr || combo->getX() < best->getX()))
                    best = combo;

    return best;
}

juce::ComboBox* presetComboOf (juce::Component& editor)
{
    std::vector<juce::ComboBox*> all;
    collect (editor, all);

    for (auto* combo : all)
        if (combo->getTooltip() == "Load a user preset")
            return combo;

    return nullptr;
}

/** The name field is the only text editor in the window. */
juce::TextEditor* nameFieldOf (juce::Component& editor)
{
    return findFirst<juce::TextEditor> (editor);
}

/** The preset panel is the component that holds the name field. */
juce::Component* presetPanelOf (juce::Component& editor)
{
    if (auto* field = nameFieldOf (editor))
        return field->getParentComponent();

    return nullptr;
}

juce::String labelTexts (juce::Component* parent)
{
    juce::String all;

    if (parent != nullptr)
        for (auto* child : parent->getChildren())
            if (auto* label = dynamic_cast<juce::Label*> (child))
                if (label->isVisible())
                    all << label->getText() << " | ";

    return all;
}

/** What a click does: the button's handler, if the button can be clicked. */
void press (juce::Button* button)
{
    if (button != nullptr && button->isEnabled() && button->isVisible() && button->onClick != nullptr)
        button->onClick();
}

/** What picking a menu entry does. */
void choose (juce::ComboBox* combo, int itemId)
{
    if (combo != nullptr)
        combo->setSelectedId (itemId, juce::sendNotificationSync);
}

int menusOpened = 0; // menus that pickPreset() could not keep from opening

/** What picking a preset from the menu does: the box is asked for its menu,
 *  then the entry is chosen. A menu needs a window, so none may open here.
 *  The box is therefore disabled while it is asked: what the box itself does
 *  in showPopup still runs, and juce::ComboBox::showPopup returns at its
 *  first line for a disabled box, before it builds a menu. (A plain ComboBox
 *  keeps the shown entry selected and reports nothing when that entry is
 *  picked again.) */
void pickPreset (juce::ComboBox& box, const juce::String& name)
{
    const bool wasEnabled = box.isEnabled();
    box.setEnabled (false);
    box.showPopup();

    if (box.isPopupActive())
    {
        ++menusOpened;
        box.hidePopup();
    }

    box.setEnabled (wasEnabled);

    for (int i = 0; i < box.getNumItems(); ++i)
        if (box.getItemText (i) == name)
            box.setSelectedId (box.getItemId (i), juce::sendNotificationSync);
}

juce::MouseEvent mouseEvent (juce::Component& c, juce::Point<float> position, juce::ModifierKeys mods)
{
    return juce::MouseEvent (juce::Desktop::getInstance().getMainMouseSource(), position, mods,
                             juce::MouseInputSource::defaultPressure, juce::MouseInputSource::defaultOrientation,
                             juce::MouseInputSource::defaultRotation, juce::MouseInputSource::defaultTiltX,
                             juce::MouseInputSource::defaultTiltY, &c, &c, juce::Time::getCurrentTime(), position,
                             juce::Time::getCurrentTime(), 1, false);
}

const juce::ModifierKeys leftButton (juce::ModifierKeys::leftButtonModifier);
const juce::ModifierKeys rightButton (juce::ModifierKeys::rightButtonModifier);
const juce::ModifierKeys noButton;

void clickAt (juce::Component& c, juce::Point<float> position, juce::ModifierKeys mods = leftButton)
{
    c.mouseDown (mouseEvent (c, position, mods));
    c.mouseUp (mouseEvent (c, position, noButton));
}

const float wheelNotch = 120.0f * 0.5f / 256.0f; // one click of a mouse wheel as JUCE reports it on Windows

void wheel (juce::Component& c, juce::Point<float> position, float deltaX, float deltaY, juce::ModifierKeys mods = noButton)
{
    juce::MouseWheelDetails details;
    details.deltaX = deltaX;
    details.deltaY = deltaY;
    details.isReversed = false;
    details.isSmooth = false;
    details.isInertial = false;
    c.mouseWheelMove (mouseEvent (c, position, mods), details);
}

juce::Image snapshot (juce::Component& c)
{
    return c.createComponentSnapshot (c.getLocalBounds(), true, 1.0f);
}

/** Bounding box of the pixels that differ between two images of equal size. */
juce::Rectangle<int> diffBounds (const juce::Image& a, const juce::Image& b)
{
    if (a.getBounds() != b.getBounds())
        return a.getBounds();

    const juce::Image::BitmapData dataA (a, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData dataB (b, juce::Image::BitmapData::readOnly);
    const auto pixelBytes = static_cast<size_t> (dataA.pixelStride);
    const auto lineBytes = static_cast<size_t> (dataA.width) * pixelBytes;
    int left = dataA.width, top = dataA.height, right = -1, bottom = -1;

    for (int y = 0; y < dataA.height; ++y)
    {
        if (std::memcmp (dataA.getLinePointer (y), dataB.getLinePointer (y), lineBytes) == 0)
            continue;

        for (int x = 0; x < dataA.width; ++x)
            if (std::memcmp (dataA.getPixelPointer (x, y), dataB.getPixelPointer (x, y), pixelBytes) != 0)
            {
                left = juce::jmin (left, x);
                right = juce::jmax (right, x);
                top = juce::jmin (top, y);
                bottom = juce::jmax (bottom, y);
            }
    }

    return right < 0 ? juce::Rectangle<int>() : juce::Rectangle<int>::leftTopRightBottom (left, top, right + 1, bottom + 1);
}

int countPixels (const juce::Image& image, juce::Rectangle<int> area, juce::Colour colour, int tolerance)
{
    int count = 0;
    area = area.getIntersection (image.getBounds());

    for (int y = area.getY(); y < area.getBottom(); ++y)
        for (int x = area.getX(); x < area.getRight(); ++x)
        {
            const auto pixel = image.getPixelAt (x, y);

            if (pixel.getAlpha() > 200
                && std::abs (pixel.getRed() - colour.getRed()) <= tolerance
                && std::abs (pixel.getGreen() - colour.getGreen()) <= tolerance
                && std::abs (pixel.getBlue() - colour.getBlue()) <= tolerance)
                ++count;
        }

    return count;
}

using NoteSet = std::set<std::pair<int, int>>; // (step, pitch)

NoteSet notesOf (Processor& proc)
{
    NoteSet result;
    const auto pattern = proc.snapshotPattern();

    for (int step = 0; step < pattern.getNumSteps(); ++step)
        for (const auto& note : pattern.getNotesForStep (step))
            result.insert ({ step, note.pitch });

    return result;
}

/** A processor with its editor. The editor has a size and is painted
 *  off-screen, but it never gets a window. */
struct EditorFixture
{
    explicit EditorFixture (int width = 1000, int height = 560)
    {
        processor.setRateAndBufferSizeDetails (48000.0, 64);
        processor.prepareToPlay (48000.0, 64);
        editor.reset (processor.createEditor());
        editor->setVisible (true);
        editor->setSize (width, height);
        grid = findFirst<ihni::PatternGridComponent> (*editor);
    }

    /** The mouse leaves the grid (no hover highlight) and the grid's timer runs once. */
    void settle()
    {
        grid->mouseExit (mouseEvent (*grid, { -10.0f, -10.0f }, noButton));
        grid->timerCallback();
    }

    void setLength (int steps)
    {
        setParam (processor, Processor::paramPatternSteps, static_cast<float> (steps));
        grid->timerCallback();
    }

    void setOctaves (int octaves)
    {
        choose (comboFor (*editor, "Oct"), octaves);
    }

    juce::Rectangle<float> gridArea() const { return grid->getGridBounds().toFloat(); }

    Processor processor;
    std::unique_ptr<juce::AudioProcessorEditor> editor;
    ihni::PatternGridComponent* grid = nullptr;
};

/** Runs blocks until the processor reports `step` as the current step. */
bool playUntilStep (Processor& proc, TestPlayHead& playHead, int step)
{
    juce::AudioBuffer<float> buffer (2, 64);
    juce::MidiBuffer midi;

    for (int i = 0; i < 400000; ++i)
    {
        if (proc.getIsTransportPlaying() && proc.getCurrentStep() == step)
            return true;

        midi.clear();
        proc.processBlock (buffer, midi);
        playHead.ppq += 64.0 / 24000.0; // 48 kHz, 120 bpm
    }

    return false;
}

//==============================================================================
// 17. Piano roll: a click lands in the cell that is drawn under it
//==============================================================================
void testEditorGrid()
{
    const std::pair<int, int> sizes[] = { { 880, 440 }, { 1000, 560 }, { 1920, 1200 } };

    for (const auto& size : sizes)
    {
        EditorFixture f (size.first, size.second);
        auto& grid = *f.grid;
        int clicks = 0, wrongNote = 0, outsideItsCell = 0, drawnElsewhere = 0, notErased = 0;

        for (const int length : { 16, 13, 64 })
        {
            f.setLength (length);

            for (const int octaves : { 3, 1, 4 })
            {
                f.setOctaves (octaves);

                for (const bool scrolled : { false, true })
                {
                    if (scrolled)
                    {
                        const auto centre = f.gridArea().getCentre();

                        for (int i = 0; i < 3; ++i)
                            wheel (grid, centre, 0.0f, wheelNotch);                                                         // up
                        for (int i = 0; i < 2; ++i)
                            wheel (grid, centre, 0.0f, -wheelNotch, juce::ModifierKeys (juce::ModifierKeys::shiftModifier)); // to the right
                    }

                    f.processor.clearPattern();
                    const auto area = f.gridArea();

                    for (const float fy : { 0.004f, 0.31f, 0.5f, 0.77f, 0.996f })
                        for (const float fx : { 0.003f, 0.43f, 0.997f })
                        {
                            const juce::Point<float> p (area.getX() + fx * area.getWidth(), area.getY() + fy * area.getHeight());

                            f.settle();
                            const auto pictureBefore = snapshot (grid);

                            int step = -1, pitch = -1;
                            const bool isCell = grid.pointToCell (p, step, pitch);
                            const auto cell = grid.getCellBounds (step, pitch);

                            clickAt (grid, p);
                            f.settle();
                            ++clicks;

                            // Exactly the note of the cell under the pointer.
                            if (! isCell || notesOf (f.processor) != NoteSet { { step, pitch } })
                                ++wrongNote;

                            if (! cell.contains (p))
                                ++outsideItsCell;

                            // Where the note is drawn: the pixels that changed.
                            const auto drawn = diffBounds (pictureBefore, snapshot (grid)).toFloat();

                            if (drawn.isEmpty() || ! drawn.expanded (1.5f).contains (p) || ! cell.expanded (1.0f).contains (drawn))
                                ++drawnElsewhere;

                            // A second click on the same spot takes the note away again.
                            clickAt (grid, p);

                            if (! notesOf (f.processor).empty())
                            {
                                ++notErased;
                                f.processor.clearPattern();
                            }
                        }
                }
            }
        }

        check (clicks == 270 && wrongNote == 0 && outsideItsCell == 0 && drawnElsewhere == 0 && notErased == 0,
               "grid " + juce::String (size.first) + "x" + juce::String (size.second) + ": " + juce::String (clicks)
                   + " clicks at 3 lengths, 3 octave spans, scrolled and not: " + juce::String (wrongNote) + " did not add the note under the pointer, "
                   + juce::String (outsideItsCell) + " lie outside that note's cell, " + juce::String (drawnElsewhere)
                   + " notes are drawn somewhere else, " + juce::String (notErased) + " are not erased by a second click");
    }

    // High pitches are at the top.
    {
        EditorFixture f;
        auto& grid = *f.grid;
        f.processor.clearPattern();
        f.settle();

        const auto pictureBefore = snapshot (grid);
        const int highest = grid.getHighestVisiblePitch();
        f.processor.addNoteAt (2, highest);
        f.settle();
        const auto drawn = diffBounds (pictureBefore, snapshot (grid));
        const auto area = grid.getGridBounds();

        check (highest > grid.getLowestVisiblePitch() && ! drawn.isEmpty() && drawn.getCentreY() < area.getY() + area.getHeight() / 10
                   && grid.getCellBounds (2, highest).getY() < grid.getCellBounds (2, highest - 12).getY(),
               "grid: the highest visible pitch is drawn in the top row");
    }
}

//==============================================================================
// 18. Piano roll: only the visible grid reacts; the view follows the playhead
//==============================================================================
void testEditorGridLimits()
{
    EditorFixture f (880, 440);
    auto& grid = *f.grid;
    f.setLength (64);
    f.processor.clearPattern();
    f.settle();

    // One notch of the wheel is four rows: away from the user shows higher
    // pitches, towards the user lower ones.
    {
        const auto centre = f.gridArea().getCentre();
        const int lowest = grid.getLowestVisiblePitch();

        wheel (grid, centre, 0.0f, wheelNotch);
        const int afterUp = grid.getLowestVisiblePitch();
        wheel (grid, centre, 0.0f, -wheelNotch);
        const int afterDown = grid.getLowestVisiblePitch();
        wheel (grid, centre, 0.0f, -wheelNotch);
        const int afterSecondDown = grid.getLowestVisiblePitch();
        wheel (grid, centre, 0.0f, wheelNotch);

        // A smooth wheel sends small movements, which add up to the same.
        for (int i = 0; i < 8; ++i)
            wheel (grid, centre, 0.0f, wheelNotch / 8.0f);

        const int afterSmooth = grid.getLowestVisiblePitch();
        wheel (grid, centre, 0.0f, -wheelNotch);

        check (afterUp == lowest + 4 && afterDown == lowest && afterSecondDown == lowest - 4 && afterSmooth == lowest + 4
                   && grid.getLowestVisiblePitch() == lowest && grid.getFirstVisibleStep() == 0,
               "wheel: one notch up, down, down from pitch " + juce::String (lowest) + " shows the pitches from " + juce::String (afterUp) + ", "
                   + juce::String (afterDown) + ", " + juce::String (afterSecondDown) + " (4 rows up, back, 4 rows down expected); eight eighths of a notch: "
                   + juce::String (afterSmooth));
    }

    // With Shift, or from a sideways wheel, one notch is four steps: towards
    // the user (or to the right) shows later steps. At the first step it stops.
    {
        const auto centre = f.gridArea().getCentre();
        const juce::ModifierKeys shift (juce::ModifierKeys::shiftModifier);
        const int lowest = grid.getLowestVisiblePitch();

        wheel (grid, centre, 0.0f, -wheelNotch, shift);
        const int afterRight = grid.getFirstVisibleStep();
        wheel (grid, centre, 0.0f, wheelNotch, shift);
        const int afterLeft = grid.getFirstVisibleStep();
        wheel (grid, centre, 0.0f, wheelNotch, shift);
        const int atTheStart = grid.getFirstVisibleStep();
        wheel (grid, centre, -wheelNotch, 0.0f);
        const int afterSideways = grid.getFirstVisibleStep();
        wheel (grid, centre, wheelNotch, 0.0f);

        check (afterRight == 4 && afterLeft == 0 && atTheStart == 0 && afterSideways == 4 && grid.getFirstVisibleStep() == 0
                   && grid.getLowestVisiblePitch() == lowest,
               "wheel: Shift and one notch towards the user, away, away shows the steps from " + juce::String (afterRight + 1) + ", "
                   + juce::String (afterLeft + 1) + ", " + juce::String (atTheStart + 1) + " (5, 1, 1 expected); a sideways wheel: "
                   + juce::String (afterSideways + 1) + " (5 expected); the pitches stay");
    }

    for (int i = 0; i < 2; ++i) // two notches to the right
        wheel (grid, f.gridArea().getCentre(), 0.0f, -wheelNotch, juce::ModifierKeys (juce::ModifierKeys::shiftModifier));

    const int first = grid.getFirstVisibleStep();
    const int visible = grid.getVisibleStepCount();
    const auto area = f.gridArea();
    const float midY = area.getCentreY();

    check (first > 0 && visible < 64 && visible >= 8,
           "grid: 64 steps at 880x440 scroll sideways (" + juce::String (visible) + " steps visible from step " + juce::String (first + 1) + ")");

    // Outside the grid nothing is edited.
    {
        const std::pair<const char*, juce::Point<float>> outside[] = {
            { "the label gutter", { 5.0f, midY } },
            { "the label gutter next to the grid", { area.getX() - 3.0f, midY } },
            { "the right margin", { area.getRight() + 3.0f, midY } },
            { "beyond the right edge", { static_cast<float> (grid.getWidth()) + 200.0f, midY } },
            { "the step numbers", { area.getCentreX(), 5.0f } },
            { "below the grid", { area.getCentreX(), area.getBottom() + 3.0f } },
        };

        juce::String edited;

        for (const auto& spot : outside)
        {
            const int versionBefore = f.processor.getPatternVersion();
            clickAt (grid, spot.second);

            if (! notesOf (f.processor).empty() || f.processor.getPatternVersion() != versionBefore)
                edited << spot.first << "; ";

            f.processor.clearPattern();
        }

        check (edited.isEmpty(), "grid: a click outside the grid edits nothing" + (edited.isEmpty() ? juce::String() : " - but did in: " + edited));
    }

    // Clicks anywhere, and a stroke dragged out past the edge: never a step that is scrolled out of view.
    {
        f.processor.clearPattern();
        juce::Random random (1234);
        int made = 0, hidden = 0;

        for (int i = 0; i < 400; ++i)
        {
            clickAt (grid, { random.nextFloat() * static_cast<float> (grid.getWidth()), random.nextFloat() * static_cast<float> (grid.getHeight()) });

            for (const auto& note : notesOf (f.processor))
            {
                ++made;
                if (note.first < first || note.first >= first + visible)
                    ++hidden;
            }

            f.processor.clearPattern();
        }

        grid.mouseDown (mouseEvent (grid, { area.getRight() - 5.0f, midY }, leftButton));
        grid.mouseDrag (mouseEvent (grid, { static_cast<float> (grid.getWidth()) + 200.0f, midY }, leftButton));
        grid.mouseUp (mouseEvent (grid, { static_cast<float> (grid.getWidth()) + 200.0f, midY }, noButton));

        for (const auto& note : notesOf (f.processor))
            if (note.first < first || note.first >= first + visible)
                ++hidden;

        check (made > 200 && hidden == 0, "grid: 400 clicks all over and a stroke dragged past the edge: " + juce::String (made) + " notes, "
                                              + juce::String (hidden) + " on steps that are scrolled out of view");
    }

    // The last visible step ends at the grid's edge at every window width.
    {
        int widths = 0, cutOff = 0;

        for (int width = 880; width <= 1920; width += 7)
        {
            f.editor->setSize (width, 440);
            const auto last = grid.getCellBounds (grid.getFirstVisibleStep() + grid.getVisibleStepCount() - 1, grid.getHighestVisiblePitch());
            ++widths;

            if (std::abs (last.getRight() - f.gridArea().getRight()) > 0.01f)
                ++cutOff;
        }

        check (cutOff == 0, "grid: the last visible step ends at the edge of the grid (" + juce::String (cutOff) + " of " + juce::String (widths) + " widths differ)");
    }
}

void testEditorFollowsPlayhead()
{
    EditorFixture f (880, 440);
    auto& grid = *f.grid;
    f.setLength (64);

    TestPlayHead playHead;
    f.processor.setPlayHead (&playHead);

    const auto playheadInView = [&] (int step)
    {
        const bool reached = playUntilStep (f.processor, playHead, step);
        grid.timerCallback();
        const int first = grid.getFirstVisibleStep();
        return reached && step >= first && step < first + grid.getVisibleStepCount();
    };

    const bool unscrolled = grid.getFirstVisibleStep() == 0;
    const bool step41 = playheadInView (40);
    const bool step64 = playheadInView (63);
    const bool nextPass = playheadInView (0);
    const bool step46 = playheadInView (45);

    check (unscrolled && step41 && step64 && nextPass && step46,
           juce::String ("follow: the view starts at step 1 and keeps the playhead in view (step 41: ") + (step41 ? "yes" : "no")
               + ", step 64: " + (step64 ? "yes" : "no") + ", step 1 of the next pass: " + (nextPass ? "yes" : "no")
               + ", step 46: " + (step46 ? "yes" : "no") + ")");

    // The user scrolls away while it plays: the view stays there for a while.
    const int before = grid.getFirstVisibleStep();
    wheel (grid, f.gridArea().getCentre(), 0.0f, wheelNotch, juce::ModifierKeys (juce::ModifierKeys::shiftModifier));
    wheel (grid, f.gridArea().getCentre(), 0.0f, wheelNotch, juce::ModifierKeys (juce::ModifierKeys::shiftModifier));
    const int chosen = grid.getFirstVisibleStep();

    playUntilStep (f.processor, playHead, 62);
    for (int i = 0; i < 60; ++i) // two seconds of the grid's timer
        grid.timerCallback();

    const bool stayed = grid.getFirstVisibleStep() == chosen;

    for (int i = 0; i < 200; ++i)
        grid.timerCallback();

    const int first = grid.getFirstVisibleStep();

    check (chosen != before && stayed && 62 >= first && 62 < first + grid.getVisibleStepCount(),
           "follow: after scrolling sideways the view stays put for a moment, then follows again");

    f.processor.setPlayHead (nullptr);
}

//==============================================================================
// 19. Steps and Style dropdowns
//==============================================================================
void testEditorStepsAndStyle()
{
    {
        EditorFixture f;
        auto* steps = comboFor (*f.editor, "Steps");
        check (steps != nullptr, "steps box: found");

        if (steps != nullptr)
        {
            check (steps->getText() == "16", "steps box: shows the length when the editor opens ('" + steps->getText() + "')");

            setParam (f.processor, Processor::paramPatternSteps, 13.0f);
            check (f.processor.getPatternNumSteps() == 13 && steps->getText() == "13", "steps box: the host sets 13, it shows '" + steps->getText() + "'");

            f.processor.randomizePatternExtend();
            check (f.processor.getPatternNumSteps() == 17 && steps->getText() == "17", "steps box: Random+ grows to 17, it shows '" + steps->getText() + "'");

            setParam (f.processor, Processor::paramPatternSteps, 24.0f);
            check (steps->getText() == "24" && steps->getSelectedId() != 0, "steps box: a length from the list is selected in the list ('" + steps->getText() + "')");
        }
    }

    {
        EditorFixture f;
        auto* steps = comboFor (*f.editor, "Steps");
        const auto notesBefore = notesOf (f.processor);

        if (steps != nullptr)
        {
            int id32 = 0, id8 = 0;
            for (int i = 0; i < steps->getNumItems(); ++i)
            {
                if (steps->getItemText (i) == "32") id32 = steps->getItemId (i);
                if (steps->getItemText (i) == "8")  id8 = steps->getItemId (i);
            }

            choose (steps, id32);
            check (id32 != 0 && f.processor.getPatternNumSteps() == 32 && getIntParam (f.processor, Processor::paramPatternSteps) == 32,
                   "steps box: choosing 32 makes the pattern and the parameter 32 steps long (" + juce::String (f.processor.getPatternNumSteps()) + ")");
            check (notesOf (f.processor).size() == 2 * notesBefore.size(), "steps box: the notes are repeated into the new length");

            f.processor.undoPattern();
            check (f.processor.getPatternNumSteps() == 16 && notesOf (f.processor) == notesBefore && ! f.processor.canUndo() && steps->getText() == "16",
                   "steps box: one Undo brings back the 16 steps and the box follows ('" + steps->getText() + "')");

            choose (steps, id8);
            check (id8 != 0 && f.processor.getPatternNumSteps() == 8 && steps->getText() == "8", "steps box: choosing 8 shortens to 8");
        }
    }

    {
        EditorFixture f;
        auto* style = comboFor (*f.editor, "Style");
        auto* root = comboFor (*f.editor, "Root");
        auto* scale = comboFor (*f.editor, "Scale");
        auto* strength = comboFor (*f.editor, "Strength");
        auto* steps = comboFor (*f.editor, "Steps");
        check (style != nullptr && root != nullptr && scale != nullptr && strength != nullptr && steps != nullptr, "style box: found with its neighbours");

        if (style != nullptr && root != nullptr && scale != nullptr && strength != nullptr && steps != nullptr)
        {
            const int index = 6; // Darkpsy
            const auto& preset = ihni::getStyleList()[static_cast<size_t> (index)];
            const auto notesBefore = notesOf (f.processor);

            choose (style, index + 1);
            f.processor.applyPendingParameterChanges(); // what the processor's timer does a moment after the pick

            check (getIntParam (f.processor, Processor::paramGenStyle) == index, "style box: choosing a style sets the Style parameter");
            check (root->getSelectedItemIndex() == preset.root && scale->getSelectedItemIndex() == preset.scaleIndex
                       && strength->getSelectedItemIndex() == preset.intensity && steps->getText() == juce::String (preset.steps),
                   juce::String ("style box: Root, Scale, Strength and Steps show the settings of ") + preset.name);

            bool kept = true;
            for (const auto& note : notesBefore)
                kept = kept && notesOf (f.processor).count (note) == 1;

            check (kept && notesOf (f.processor).size() >= notesBefore.size(), "style box: the notes are kept");

            f.processor.undoPattern();
            check (notesOf (f.processor) == notesBefore && style->getSelectedItemIndex() == 0 && ! f.processor.canUndo(),
                   "style box: it was one edit - one Undo brings back the notes and the box shows Off again");

            setParam (f.processor, Processor::paramGenStyle, 2.0f);
            check (style->getSelectedItemIndex() == 2, "style box: follows a change made by the host");
        }
    }
}

//==============================================================================
// 20. Preset panel and preset handling in the editor
//==============================================================================
void testEditorPresetPanel (const juce::File& scratch)
{
    const auto dir = scratch.getChildFile ("panel-presets");
    Processor::setPresetsDirectoryOverride (dir);

    EditorFixture f;
    auto& editor = *f.editor;
    auto* panel = presetPanelOf (editor);
    auto* field = nameFieldOf (editor);
    auto* save = buttonIn (&editor, "Save");
    auto* randomize = buttonIn (&editor, "Randomize");

    check (panel != nullptr && field != nullptr && save != nullptr && randomize != nullptr, "panel: found the panel, its name field and the Save button");

    if (panel == nullptr || field == nullptr || save == nullptr || randomize == nullptr)
        return;

    check (! panel->isVisible() && editor.getComponentAt (randomize->getBounds().getCentre()) == randomize,
           "panel: hidden until it is opened, the controls are reachable");
    check (! dir.exists(), "panel: opening the editor does not create the presets folder");

    press (save);

    auto* ok = buttonIn (panel, "Save");
    auto* cancel = buttonIn (panel, "Cancel");

    check (panel->isVisible() && panel->getBounds() == editor.getLocalBounds(),
           "panel: open means visible and covering the editor (bounds " + panel->getBounds().toString() + ")");
    check (ok != nullptr && cancel != nullptr && ok != save && ok->isVisible() && cancel->isVisible()
               && ok->getHeight() >= 20 && ok->getWidth() >= 60 && cancel->getHeight() >= 20 && cancel->getWidth() >= 60
               && panel->getLocalBounds().contains (ok->getBounds()) && panel->getLocalBounds().contains (cancel->getBounds())
               && ! ok->getBounds().intersects (cancel->getBounds()),
           "panel: Save and Cancel have a size and a place (" + (ok != nullptr ? ok->getBounds().toString() : juce::String ("none")) + ")");
    check (field->isVisible() && field->getHeight() >= 20 && field->getWidth() >= 100 && field->getText() == f.processor.suggestUserPresetName(),
           "panel: the name field is there and proposes '" + field->getText() + "'");
    check (labelTexts (panel).contains ("Save preset as"), "panel: the title is shown (" + labelTexts (panel) + ")");

    {
        const auto fieldCentre = editor.getLocalPoint (field, field->getLocalBounds().getCentre());
        auto* atField = editor.getComponentAt (fieldCentre);
        check (atField != nullptr && (atField == field || field->isParentOf (atField)), "panel: the name field is on top at its position");
        check (editor.getComponentAt (randomize->getBounds().getCentre()) == panel, "panel: the controls underneath are covered");
    }

    // The dimming is painted above everything else.
    {
        const juce::Point<int> spot (randomize->getX() + 4, randomize->getBounds().getCentreY());
        const auto dimmed = snapshot (editor).getPixelAt (spot.x, spot.y);
        press (cancel);
        const auto plain = snapshot (editor).getPixelAt (spot.x, spot.y);

        check (! panel->isVisible(), "panel: Cancel closes it");
        check (dimmed.getBrightness() < plain.getBrightness() * 0.7f, "panel: the toolbar is dimmed while it is open");
    }

    press (save);
    const bool fieldHasEscape = field->onEscapeKey != nullptr;
    if (fieldHasEscape)
        field->onEscapeKey();
    check (fieldHasEscape && ! panel->isVisible(), "panel: Escape in the name field closes it");

    press (save);
    check (editor.keyPressed (juce::KeyPress (juce::KeyPress::escapeKey)) && ! panel->isVisible(), "panel: Escape closes it from the editor too");

    press (save);
    clickAt (*panel, { 20.0f, 300.0f });
    check (! panel->isVisible(), "panel: a click outside the box closes it");

    press (save);
    clickAt (*panel, panel->getLocalPoint (field, juce::Point<int> (4, -8)).toFloat());
    check (panel->isVisible(), "panel: a click inside the box keeps it open");
    check (dir.getNumberOfChildFiles (juce::File::findFiles) == 0, "panel: nothing was saved by any of this");

    // The field takes as many characters as a preset name may have, so what
    // is typed is what is stored.
    {
        const auto tooLong = juce::String::repeatedString ("x", 80);
        field->setText ({}, false);
        field->insertTextAtCaret (tooLong);
        const auto typed = field->getText();

        check (typed.isNotEmpty() && typed.length() < 80 && typed == Processor::sanitizePresetName (tooLong),
               "panel: 80 characters typed leave " + juce::String (typed.length()) + " in the name field, the preset name would have "
                   + juce::String (Processor::sanitizePresetName (tooLong).length()));
    }

    // Return saves, the Save button saves, a blank name saves nothing.
    field->setText ("Return saved", false);
    if (field->onReturnKey != nullptr)
        field->onReturnKey();
    check (! panel->isVisible() && dir.getChildFile ("Return saved.json").existsAsFile(), "panel: Return in the name field saves and closes");

    press (save);
    field->setText ("Button saved", false);
    press (buttonIn (panel, "Save"));
    check (! panel->isVisible() && dir.getChildFile ("Button saved.json").existsAsFile(), "panel: the Save button saves and closes");

    press (save);
    field->setText ("   ", false);
    press (buttonIn (panel, "Save"));
    check (! panel->isVisible() && dir.getNumberOfChildFiles (juce::File::findFiles) == 2, "panel: a blank name saves nothing");

    // Resizing while open keeps it laid out.
    press (save);
    editor.setSize (1200, 700);
    ok = buttonIn (panel, "Save");
    check (panel->isVisible() && panel->getBounds() == editor.getLocalBounds() && ok != nullptr && ok->getHeight() >= 20
               && panel->getLocalBounds().contains (field->getBounds()),
           "panel: resizing the window while it is open keeps it laid out");
    press (buttonIn (panel, "Cancel"));
}

void testEditorPresets (const juce::File& scratch)
{
    const auto dir = scratch.getChildFile ("editor-presets");
    Processor::setPresetsDirectoryOverride (dir);
    const auto fileOf = [&dir] (const juce::String& name) { return dir.getChildFile (name + ".json"); };
    const auto contentOf = [&fileOf] (const juce::String& name) { return fileOf (name).loadFileAsString(); };

    EditorFixture f;
    auto& editor = *f.editor;
    auto& processor = f.processor;
    auto* panel = presetPanelOf (editor);
    auto* field = nameFieldOf (editor);
    auto* box = presetComboOf (editor);
    auto* save = buttonIn (&editor, "Save");
    auto* del = buttonIn (&editor, "Del");

    check (panel != nullptr && field != nullptr && box != nullptr && save != nullptr && del != nullptr, "presets box: found the preset controls");

    if (panel == nullptr || field == nullptr || box == nullptr || save == nullptr || del == nullptr)
        return;

    const auto saveAs = [&] (const juce::String& name)
    {
        press (save);
        if (name.isNotEmpty())
            field->setText (name, false);
        press (buttonIn (panel, "Save"));
    };

    check (! box->isEnabled() && ! del->isEnabled(), "presets box: without presets the box and Del are disabled");

    // Three presets with different content, saved under the proposed names.
    for (int i = 1; i <= 3; ++i)
    {
        processor.clearPattern();
        processor.addNoteAt (0, 40 + i);
        saveAs ({});
    }

    check (processor.getUserPresetNames() == juce::StringArray ({ "Pattern 1", "Pattern 2", "Pattern 3" }),
           "presets box: the proposed names are Pattern 1, 2, 3 (" + processor.getUserPresetNames().joinIntoString (", ") + ")");
    check (box->getText() == "Pattern 3" && del->isEnabled(), "presets box: after saving, the saved preset is the one shown ('" + box->getText() + "')");

    // Loading by picking.
    pickPreset (*box, "Pattern 2");
    check (notesOf (processor) == NoteSet { { 0, 42 } } && box->getText() == "Pattern 2", "presets box: picking Pattern 2 loads it");

    // Del asks first and names the preset.
    press (del);
    check (panel->isVisible() && fileOf ("Pattern 2").existsAsFile(), "presets box: Del asks first, nothing is deleted yet");
    check (labelTexts (panel).contains ("Pattern 2") && buttonIn (panel, "Delete") != nullptr && buttonIn (panel, "Cancel") != nullptr,
           "presets box: the question names the preset and offers Delete and Cancel (" + labelTexts (panel) + ")");

    press (buttonIn (panel, "Cancel"));
    check (! panel->isVisible() && processor.getUserPresetNames().size() == 3, "presets box: Cancel deletes nothing");

    press (del);
    press (buttonIn (panel, "Delete"));
    check (! fileOf ("Pattern 2").existsAsFile() && fileOf ("Pattern 1").existsAsFile() && fileOf ("Pattern 3").existsAsFile(),
           "presets box: Delete removes exactly Pattern 2");
    check (! del->isEnabled() && box->getSelectedId() == 0, "presets box: afterwards no preset is selected and Del is disabled");

    press (del);
    press (del);
    check (processor.getUserPresetNames().size() == 2, "presets box: further clicks on Del delete nothing");

    if (panel->isVisible())
        press (buttonIn (panel, "Cancel"));

    // The proposal is the first unused name, not "count + 1".
    press (save);
    check (field->getText() == "Pattern 2", "presets box: after the delete the panel proposes '" + field->getText() + "' (Pattern 2 is free)");

    // An existing name: asks before replacing.
    const auto contentBefore = contentOf ("Pattern 3");
    processor.clearPattern();
    processor.addNoteAt (0, 99);
    field->setText ("Pattern 3", false);
    press (buttonIn (panel, "Save"));
    check (panel->isVisible() && contentOf ("Pattern 3") == contentBefore, "presets box: saving under an existing name does not overwrite at once");
    check (labelTexts (panel).contains ("Pattern 3") && buttonIn (panel, "Replace") != nullptr,
           "presets box: it asks whether to replace 'Pattern 3' (" + labelTexts (panel) + ")");

    press (buttonIn (panel, "Back"));
    check (panel->isVisible() && field->isVisible() && field->getText() == "Pattern 3" && contentOf ("Pattern 3") == contentBefore,
           "presets box: Back returns to the name, still nothing overwritten");

    press (buttonIn (panel, "Save"));
    press (buttonIn (panel, "Replace"));
    check (! panel->isVisible() && contentOf ("Pattern 3") != contentBefore && processor.getUserPresetNames().size() == 2,
           "presets box: Replace overwrites it");
    check (box->getText() == "Pattern 3", "presets box: ... and it is the one shown");

    if (panel->isVisible())
        press (buttonIn (panel, "Cancel"));

    // The preset that is shown can be loaded again.
    processor.clearPattern();
    pickPreset (*box, "Pattern 3");
    check (notesOf (processor) == NoteSet { { 0, 99 } }, "presets box: the preset that is already shown can be loaded again");

    // A fresh editor with a single preset in the list.
    fileOf ("Pattern 1").deleteFile();
    {
        std::unique_ptr<juce::AudioProcessorEditor> second (processor.createEditor());
        second->setVisible (true);
        processor.clearPattern();
        const int versionBefore = processor.getPatternVersion();

        if (auto* timer = dynamic_cast<juce::Timer*> (second.get()))
            for (int i = 0; i < 5; ++i)
                timer->timerCallback();

        auto* box2 = presetComboOf (*second);
        auto* del2 = buttonIn (second.get(), "Del");

        check (processor.getPatternVersion() == versionBefore && notesOf (processor).empty() && fileOf ("Pattern 3").existsAsFile(),
               "presets box: opening an editor loads and deletes nothing");
        check (box2 != nullptr && del2 != nullptr && box2->getNumItems() == 1 && box2->getSelectedId() == 0 && ! del2->isEnabled(),
               "presets box: a fresh editor shows no preset as chosen, and Del is disabled");

        if (box2 != nullptr)
        {
            pickPreset (*box2, "Pattern 3");
            check (notesOf (processor) == NoteSet { { 0, 99 } }, "presets box: the only preset in the list can be loaded");
        }
    }

    // Names that get sanitised are shown as they are stored.
    saveAs ("a/b: v1.2");
    {
        const auto stored = Processor::sanitizePresetName ("a/b: v1.2");
        check (fileOf (stored).existsAsFile() && box->getText() == stored, "presets box: 'a/b: v1.2' is stored and shown as '" + box->getText() + "'");
    }

    // A failed load is shown, and changes nothing.
    {
        const juce::Colour warning (0xffe8a33d);
        const auto strip = editor.getLocalBounds().removeFromBottom (22);
        const int warningBefore = countPixels (snapshot (editor), strip, warning, 40);

        saveAs ("Gone");
        fileOf ("Gone").deleteFile();
        const auto notesBefore = notesOf (processor);
        const int itemsBefore = box->getNumItems();
        pickPreset (*box, "Gone");

        check (notesOf (processor) == notesBefore && box->getNumItems() == itemsBefore - 1,
               "presets box: a preset whose file has gone loads nothing and leaves the list");
        check (warningBefore <= 20 && countPixels (snapshot (editor), strip, warning, 40) > 20,
               "presets box: a failed load shows a warning in the status strip");
    }

    // A failed save keeps the panel open and says so.
    {
        const auto blocker = scratch.getChildFile ("editor-blocker");
        blocker.replaceWithText ("a file where the folder should be");
        Processor::setPresetsDirectoryOverride (blocker.getChildFile ("Presets"));

        press (save);
        field->setText ("Three", false);
        press (buttonIn (panel, "Save"));

        check (panel->isVisible() && field->isVisible() && field->getText() == "Three" && labelTexts (panel).containsIgnoreCase ("could not save"),
               "presets box: a failed save keeps the panel open with the name and says so (" + labelTexts (panel) + ")");

        press (buttonIn (panel, "Cancel"));
        Processor::setPresetsDirectoryOverride (dir);
    }

    check (menusOpened == 0 && ! box->isPopupActive() && juce::Desktop::getInstance().getNumComponents() == 0,
           "presets box: the picks above opened no menu and no window (" + juce::String (menusOpened) + " menus, "
               + juce::String (juce::Desktop::getInstance().getNumComponents()) + " windows)");
}

//==============================================================================
// 21. Text, repaints, keys, strokes, lifetime
//==============================================================================
struct RepaintCounter : public juce::CachedComponentImage
{
    void paint (juce::Graphics&) override {}
    bool invalidateAll() override                           { ++requests; return false; }
    bool invalidate (const juce::Rectangle<int>&) override  { ++requests; return false; }
    void releaseResources() override {}

    int requests = 0;
};

void testEditorDetails()
{
    // Tooltips are proper Unicode, and there is a window to show them.
    {
        EditorFixture f;
        std::vector<juce::Component*> all;
        collect (*f.editor, all);
        int withTooltip = 0, misdecoded = 0, withDash = 0;

        for (auto* c : all)
            if (auto* client = dynamic_cast<juce::SettableTooltipClient*> (c))
            {
                const auto tip = client->getTooltip();
                if (tip.isEmpty())
                    continue;

                ++withTooltip;

                // UTF-8 read as Latin-1 shows up as these lead bytes.
                if (tip.containsChar (0x00e2) || tip.containsChar (0x00c2) || tip.containsChar (0x00c3))
                    ++misdecoded;

                if (tip.containsChar (0x2014))
                    ++withDash;
            }

        check (withTooltip >= 15 && misdecoded == 0 && withDash >= 3,
               "text: " + juce::String (withTooltip) + " tooltips, " + juce::String (misdecoded) + " with mis-decoded characters, "
                   + juce::String (withDash) + " with a real dash");
        check (findFirst<juce::TooltipWindow> (*f.editor) != nullptr, "text: the editor has a tooltip window, so tooltips can appear");
    }

    // Nothing is repainted while nothing changes.
    {
        EditorFixture f;
        auto* timer = dynamic_cast<juce::Timer*> (f.editor.get());

        for (int i = 0; i < 5; ++i)
        {
            f.grid->timerCallback();
            if (timer != nullptr)
                timer->timerCallback();
        }

        auto* counter = new RepaintCounter();
        f.editor->setCachedComponentImage (counter); // sees every repaint request of the editor and its children
        counter->requests = 0;                       // installing it asks for one

        // One second of both timers, stopped and idle.
        for (int i = 0; i < 30; ++i)
            f.grid->timerCallback();

        for (int i = 0; i < 10 && timer != nullptr; ++i)
            timer->timerCallback();

        const int idle = counter->requests;

        f.processor.toggleNoteAt (3, 40);
        f.grid->timerCallback();
        const int afterEdit = counter->requests - idle;

        f.editor->setCachedComponentImage (nullptr);

        check (timer != nullptr && idle == 0, "repaint: one idle second asks for " + juce::String (idle) + " repaints (0 expected)");
        check (afterEdit >= 1 && afterEdit <= 4, "repaint: a pattern change is repainted (" + juce::String (afterEdit) + " requests)");
    }

    // Painting works from what the timer has picked up and does not fetch
    // the pattern from the processor. A pattern with a note on every step,
    // all of them out of view, is drawn like an empty one and must cost the
    // same: a copy of it would take an allocation for every step. (Painted
    // into a plain memory image; the first paint fills the font caches.)
    {
        EditorFixture f (880, 440);
        auto& grid = *f.grid;
        f.setLength (64);
        f.processor.clearPattern();

        juce::Image gridImage (juce::Image::ARGB, grid.getWidth(), grid.getHeight(), true, juce::SoftwareImageType());
        juce::Image editorImage (juce::Image::ARGB, f.editor->getWidth(), f.editor->getHeight(), true, juce::SoftwareImageType());

        const auto newCallsOfOnePaint = [&]
        {
            f.settle();

            if (auto* timer = dynamic_cast<juce::Timer*> (f.editor.get()))
                timer->timerCallback();

            juce::Graphics gridGraphics (gridImage), editorGraphics (editorImage);
            grid.paint (gridGraphics);
            f.editor->paint (editorGraphics);

            newCallsCounted = 0;
            countingNewCalls = true;
            grid.paint (gridGraphics);
            f.editor->paint (editorGraphics);
            countingNewCalls = false;
            return newCallsCounted;
        };

        const int emptyPattern = newCallsOfOnePaint();
        const auto emptyPicture = gridImage.createCopy();

        for (int step = 0; step < 64; ++step)
            f.processor.addNoteAt (step, grid.getHighestVisiblePitch() + 30);

        const int hiddenNotes = newCallsOfOnePaint();

        check (notesOf (f.processor).size() == 64 && diffBounds (emptyPicture, gridImage).isEmpty() && std::abs (hiddenNotes - emptyPattern) < 16,
               "repaint: painting the grid and the editor calls operator new " + juce::String (emptyPattern) + " times with an empty pattern and "
                   + juce::String (hiddenNotes) + " times with 64 notes that are out of view (the same expected: painting does not copy the pattern)");
    }

    // Keys: only plain Ctrl+Z with something to undo is taken from the host.
    {
        EditorFixture f;
        auto& editor = *f.editor;
        const juce::KeyPress ctrlZ ('z', juce::ModifierKeys (juce::ModifierKeys::ctrlModifier), 0);
        const juce::KeyPress ctrlShiftZ ('z', juce::ModifierKeys (juce::ModifierKeys::ctrlModifier | juce::ModifierKeys::shiftModifier), 0);

        const bool takenWithoutHistory = editor.keyPressed (ctrlZ);
        const auto original = notesOf (f.processor);
        f.processor.clearPattern();
        const bool redoTaken = editor.keyPressed (ctrlShiftZ);
        const bool stillCleared = notesOf (f.processor).empty();
        const bool undoTaken = editor.keyPressed (ctrlZ);

        check (! takenWithoutHistory && ! redoTaken && stillCleared && undoTaken && notesOf (f.processor) == original
                   && ! editor.keyPressed (juce::KeyPress (juce::KeyPress::spaceKey)) && ! editor.keyPressed (juce::KeyPress (juce::KeyPress::escapeKey)),
               "keys: Ctrl+Z undoes when there is something to undo; Ctrl+Shift+Z, Space and Escape are left to the host");
    }

    // A stroke is one undo step and has no gaps; a right-click on an empty row is no edit.
    {
        EditorFixture f;
        auto& grid = *f.grid;
        f.processor.clearPattern();
        f.processor.undoPattern(); // the demo pattern again, and an empty history
        const auto demo = notesOf (f.processor);
        const int versionBefore = f.processor.getPatternVersion();

        const int emptyPitch = grid.getHighestVisiblePitch();
        clickAt (grid, grid.getCellBounds (2, emptyPitch).getCentre(), rightButton);
        check (! f.processor.canUndo() && f.processor.getPatternVersion() == versionBefore && notesOf (f.processor) == demo,
               "strokes: a right-click on an empty row changes nothing and costs no undo step");

        clickAt (grid, grid.getCellBounds (2, 36).getCentre(), rightButton);
        bool rowCleared = true;
        for (const auto& note : notesOf (f.processor))
            rowCleared = rowCleared && note.second != 36;

        f.processor.undoPattern();
        check (rowCleared && notesOf (f.processor) == demo && ! f.processor.canUndo(),
               "strokes: a right-click on a row with notes clears that row, one Undo brings it back");

        const int strokePitch = emptyPitch - 3;
        grid.mouseDown (mouseEvent (grid, grid.getCellBounds (1, strokePitch).getCentre(), leftButton));
        grid.mouseDrag (mouseEvent (grid, grid.getCellBounds (12, strokePitch).getCentre(), leftButton));
        grid.mouseUp (mouseEvent (grid, grid.getCellBounds (12, strokePitch).getCentre(), noButton));

        int painted = 0;
        for (int step = 1; step <= 12; ++step)
            painted += f.processor.snapshotPattern().hasNoteAt (step, strokePitch) ? 1 : 0;

        f.processor.undoPattern();
        check (painted == 12 && notesOf (f.processor) == demo && ! f.processor.canUndo(),
               "strokes: a fast drag over 12 steps paints all of them (" + juce::String (painted) + ") and is one undo step");
    }

    // Controls stay inside the window and off each other at the smallest size.
    {
        EditorFixture f (880, 440);
        std::vector<juce::Component*> controls;

        for (auto* child : f.editor->getChildren())
            if (child->isVisible() && ! child->getBounds().isEmpty()
                && (dynamic_cast<juce::Button*> (child) != nullptr || dynamic_cast<juce::ComboBox*> (child) != nullptr
                    || dynamic_cast<juce::Slider*> (child) != nullptr || dynamic_cast<ihni::PatternGridComponent*> (child) != nullptr))
                controls.push_back (child);

        int outside = 0, overlapping = 0, flatKnobs = 0;

        for (size_t i = 0; i < controls.size(); ++i)
        {
            if (! f.editor->getLocalBounds().contains (controls[i]->getBounds()))
                ++outside;

            for (size_t j = i + 1; j < controls.size(); ++j)
                if (controls[i]->getBounds().intersects (controls[j]->getBounds()))
                    ++overlapping;

            // The look-and-feel draws a knob 10 px inside the area above its text box.
            if (auto* slider = dynamic_cast<juce::Slider*> (controls[i]))
                if (juce::jmin (slider->getWidth(), slider->getHeight() - slider->getTextBoxHeight()) - 20 < 24)
                    ++flatKnobs;
        }

        check (controls.size() >= 25 && outside == 0 && overlapping == 0 && flatKnobs == 0,
               "layout at 880x440: " + juce::String (static_cast<int> (controls.size())) + " controls, " + juce::String (outside)
                   + " outside the window, " + juce::String (overlapping) + " overlapping pairs, " + juce::String (flatKnobs) + " knobs without room for their arc");
    }

    // Editors come and go while the processor lives on.
    {
        Processor proc;
        proc.setRateAndBufferSizeDetails (48000.0, 64);
        proc.prepareToPlay (48000.0, 64);

        for (int i = 0; i < 20; ++i)
        {
            std::unique_ptr<juce::AudioProcessorEditor> editor (proc.createEditor());
            editor->setVisible (true);
            press (buttonIn (editor.get(), "Save"));
            choose (comboFor (*editor, "Steps"), i % 2 == 0 ? 32 : 16);
            setParam (proc, Processor::paramPatternSteps, static_cast<float> (8 + i));
            setParam (proc, Processor::paramGenStyle, static_cast<float> (i % 8));
            editor.reset();
            juce::Timer::callPendingTimersSynchronously();
        }

        setParam (proc, Processor::paramGenStyle, 0.0f);
        setParam (proc, Processor::paramPatternSteps, 16.0f);
        check (proc.getPatternNumSteps() == 16 && proc.getActiveEditor() == nullptr, "lifetime: 20 editors opened, used and closed");
    }
}
} // namespace

//==============================================================================
int main()
{
    // The editor needs JUCE's message thread. No window is ever opened.
    const juce::ScopedJuceInitialiser_GUI gui;

    // Every processor has timers, and JUCE stops its timer thread with the
    // last timer and starts it again with the next one. The tests make
    // thousands of processors one after another; one timer that stays keeps
    // that from being most of the run time.
    struct IdleTimer : public juce::Timer
    {
        void timerCallback() override {}
    };

    IdleTimer idleTimer;
    idleTimer.startTimer (1000);

    // User presets go to a folder of our own, never to the user's.
    const auto scratch = juce::File::getSpecialLocation (juce::File::tempDirectory)
                             .getChildFile ("IHaveNoIdeas-FxTest-" + juce::String::toHexString (juce::Random::getSystemRandom().nextInt64()));
    scratch.createDirectory();
    Processor::setPresetsDirectoryOverride (scratch.getChildFile ("unused"));

    testDemoPatternAndEffects();
    testNoteLength();
    testNoteOrder();
    testTempoScan();
    testPositionLock();
    testStandingPosition();
    testNoAllocation();
    testNoteBalance();
    testSwing();
    testRangeFilter();
    testPreviewAndOddInput();
    testPatternLength();
    testStyle();
    testState();
    testPresets (scratch);
    testEvolveStaysBounded();

    testEditorGrid();
    testEditorGridLimits();
    testEditorFollowsPlayhead();
    testEditorStepsAndStyle();
    testEditorPresetPanel (scratch);
    testEditorPresets (scratch);
    testEditorDetails();

    testStateWithoutData();

    Processor::setPresetsDirectoryOverride (juce::File());
    scratch.deleteRecursively();

    std::printf ("%d / %d checks passed\n", checksRun - failures, checksRun);
    return failures == 0 ? 0 : 1;
}
