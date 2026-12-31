#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

namespace
{
//==============================================================================
/** "Plays everything" sound for the preview synth. */
class PreviewSound : public juce::SynthesiserSound
{
public:
    bool appliesToNote (int) override { return true; }
    bool appliesToChannel (int) override { return true; }
};

//==============================================================================
/** Simple preview voice: saw -> one-pole lowpass -> envelope.
 *
 *  Level and cutoff are read from atomics shared with the processor.
 *  The synth schedules note events sample-accurately within each block.
 */
class PreviewVoice : public juce::SynthesiserVoice
{
public:
    PreviewVoice (const std::atomic<float>* levelIn, const std::atomic<float>* cutoffIn)
        : level (levelIn), cutoff (cutoffIn)
    {
    }

    bool canPlaySound (juce::SynthesiserSound*) override { return true; }

    void startNote (int midiNoteNumber, float velocity, juce::SynthesiserSound*, int) override
    {
        frequency = juce::MidiMessage::getMidiNoteInHertz (midiNoteNumber);
        phase = 0.0;
        filterState = 0.0f;
        envelope = 0.0f;
        noteVelocity = velocity;
        releasing = false;

        attackCoefficient = 1.0f - std::exp (-1.0f / (kAttackSeconds * static_cast<float> (getSampleRate())));
        updateFilterCoefficient();
    }

    void stopNote (float, bool allowTailOff) override
    {
        if (! allowTailOff)
        {
            envelope = 0.0f;
            clearCurrentNote();
            return;
        }

        releasing = true;
        releaseCoefficient = 1.0f - std::exp (-1.0f / (kReleaseSeconds * static_cast<float> (getSampleRate())));
    }

    void pitchWheelMoved (int) override {}
    void controllerMoved (int, int) override {}

    using juce::SynthesiserVoice::renderNextBlock; // keep the double-precision overload visible

    void renderNextBlock (juce::AudioBuffer<float>& outputBuffer, int startSample, int numSamples) override
    {
        if (getCurrentlyPlayingNote() < 0)
            return;

        updateFilterCoefficient();

        const float levelValue = level != nullptr ? level->load (std::memory_order_relaxed) : 1.0f;
        const float phaseIncrement = static_cast<float> (frequency / static_cast<float> (getSampleRate()));
        const int numChannels = outputBuffer.getNumChannels();

        for (int i = 0; i < numSamples; ++i)
        {
            // Envelope: exponential attack into the sustain level, exponential release.
            const float target = releasing ? 0.0f : 1.0f;
            envelope += (target - envelope) * (releasing ? releaseCoefficient : attackCoefficient);

            if (! releasing && envelope > kSustainLevel)
                envelope = kSustainLevel;

            // Sawtooth oscillator.
            phase += phaseIncrement;
            if (phase >= 1.0)
                phase -= 1.0;

            const float saw = static_cast<float> (2.0f * phase - 1.0f);

            // One-pole lowpass.
            filterState += filterCoefficient * (saw - filterState);

            const float sample = filterState * envelope * noteVelocity * levelValue * 0.5f;

            for (int ch = 0; ch < numChannels; ++ch)
                outputBuffer.addSample (ch, startSample + i, sample);

            if (releasing && envelope < 0.0008f)
            {
                clearCurrentNote();
                break;
            }
        }
    }

private:
    void updateFilterCoefficient()
    {
        const float cutoffValue = juce::jlimit (60.0f, 12000.0f,
                                                cutoff != nullptr ? cutoff->load (std::memory_order_relaxed)
                                                                  : 3000.0f);

        if (juce::exactlyEqual (cutoffValue, lastCutoff) && juce::exactlyEqual (getSampleRate(), lastFilterSampleRate))
            return;

        lastCutoff = cutoffValue;
        lastFilterSampleRate = getSampleRate();

        const float omega = 2.0f * juce::MathConstants<float>::pi * cutoffValue
                          / static_cast<float> (getSampleRate());
        filterCoefficient = 1.0f - std::exp (-omega);
    }

    static constexpr float kAttackSeconds  = 0.003f;
    static constexpr float kReleaseSeconds = 0.12f;
    static constexpr float kSustainLevel   = 0.7f;

    const std::atomic<float>* level = nullptr;
    const std::atomic<float>* cutoff = nullptr;

    double frequency = 220.0;
    double phase = 0.0;
    float filterState = 0.0f;
    float envelope = 0.0f;
    float noteVelocity = 1.0f;
    float attackCoefficient = 0.0f;
    float releaseCoefficient = 0.0f;
    float filterCoefficient = 0.0f;
    float lastCutoff = -1.0f;
    double lastFilterSampleRate = -1.0;
    bool releasing = false;
};

//==============================================================================
/** Several voices at full level add up to more than full scale. Linear up to
 *  the knee (single notes are untouched), then bending towards 1.0. */
float limitPreviewSample (float sample) noexcept
{
    constexpr float knee = 0.7f;
    const float magnitude = std::abs (sample);

    if (! (magnitude > knee))
        return sample;

    const float limited = knee + (1.0f - knee) * std::tanh ((magnitude - knee) / (1.0f - knee));
    return sample < 0.0f ? -limited : limited;
}

//==============================================================================
// The Pattern Length parameter runs from 8 to 64, so no pattern may be shorter.
constexpr int minPatternSteps = 8;

// What one step can hold. The engine reads a step into a fixed buffer of this size.
constexpr int maxNotesPerStep = ihni::Pattern::maxNotesPerStep;

// Tempo and step length the engine accepts. The upper tempo bounds the work per block.
constexpr double minTempoBpm = 1.0;
constexpr double maxTempoBpm = 1000.0;
constexpr double maxSamplesPerStep = 1.0e8;

// Positions beyond this are not a song position any more (and would not fit the step counter).
constexpr double maxSongPositionInSteps = 1.0e12;

// The host position may differ this much (in steps) from where the previous
// block left off and still count as running on. More than that is a jump.
constexpr double maxPositionSlip = 0.5;

constexpr int maxLoopWrapsPerBlock = 16;

// A state larger than this was not written by this plug-in.
constexpr int maxStateBytes = 16 * 1024 * 1024;

constexpr int stateFormatVersion = 1;

// Type of the parameter tree, as it is written into states and presets. A
// constant, so that reading a state never has to look at the live tree, which
// another thread may be replacing at that moment.
constexpr const char* parameterTreeType = "PARAMETERS";

// A preset name becomes a file name. File systems allow 255 bytes (or UTF-16
// units) for one; this many characters and bytes of UTF-8 leave room for the
// extension and for the temporary name used while the file is written.
constexpr int maxPresetNameLength = 60;
constexpr size_t maxPresetNameBytes = 200;

/** Step index inside the pattern for a step counted from song position 0.
 *  Floored, so positions before 0 (count-in) continue the pattern backwards. */
int wrapStepIndex (std::int64_t stepNumber, int numSteps) noexcept
{
    const auto length = static_cast<std::int64_t> (juce::jmax (1, numSteps));
    return static_cast<int> (((stepNumber % length) + length) % length);
}

/** When a step fires, in steps: on its 16th, odd 16ths late by the swing fraction. */
double getStepTriggerTime (std::int64_t stepNumber, double swingFraction) noexcept
{
    return static_cast<double> (stepNumber) + ((stepNumber % 2) != 0 ? swingFraction : 0.0);
}

/** The first step that still has to fire when playback is at stepPos. */
std::int64_t findFirstStepDueAt (double stepPos, double tolerance, double swingFraction) noexcept
{
    auto stepNumber = static_cast<std::int64_t> (std::floor (stepPos));

    if (getStepTriggerTime (stepNumber, swingFraction) < stepPos - tolerance)
        ++stepNumber;

    return stepNumber;
}

/** Brings a pattern into the form the engine and the Pattern Length parameter
 *  rely on, whatever a state file or a generator left in it: long enough,
 *  one note per pitch, a bounded number of notes per step, finite values. */
void makePatternSafe (ihni::Pattern& p)
{
    if (p.getNumSteps() < minPatternSteps)
        p.resizeAndWrap (minPatternSteps);

    for (int step = 0; step < p.getNumSteps(); ++step)
    {
        auto& notes = p.getStepNotesMutable (step);
        size_t kept = 0;

        for (size_t i = 0; i < notes.size(); ++i)
        {
            auto note = notes[i];
            note.pitch = juce::jlimit (0, 127, note.pitch);
            note.velocity = std::isfinite (note.velocity) ? juce::jlimit (0.0f, 1.0f, note.velocity) : 0.8f;
            note.gate = std::isfinite (note.gate) ? juce::jlimit (0.05f, 1.0f, note.gate) : 1.0f;

            size_t existing = 0;
            while (existing < kept && notes[existing].pitch != note.pitch)
                ++existing;

            if (existing < kept)
                notes[existing] = note; // same pitch again: the later one counts
            else if (kept < static_cast<size_t> (maxNotesPerStep))
                notes[kept++] = note;
        }

        if (kept != notes.size())
            notes.resize (kept);
    }
}

/** Current index of a choice parameter (0 if it cannot be read). */
int readChoiceIndex (const juce::AudioProcessorValueTreeState& state, const char* id)
{
    if (const auto* v = state.getRawParameterValue (id))
    {
        const float value = v->load (std::memory_order_relaxed);

        if (std::isfinite (value))
            return juce::jlimit (0, 1000, static_cast<int> (std::lround (value)));
    }

    return 0;
}

/** For tests: where user presets live instead of the normal location. */
juce::File& getPresetsDirectoryOverride()
{
    static juce::File dir;
    return dir;
}

/** The preset files in the presets folder. The search does not tell upper
 *  from lower case, on any system: "A.JSON" is found as well. */
juce::Array<juce::File> findPresetFiles()
{
    return IHaveNoIdeasProcessor::getPresetsDirectory().findChildFiles (juce::File::findFiles, false, "*.json");
}
} // namespace

//==============================================================================
juce::SynthesiserVoice* IHaveNoIdeasProcessor::PreviewSynth::findVoiceToSteal (juce::SynthesiserSound* soundToPlay,
                                                                               int, int midiNoteNumber) const
{
    // Preference as in the base class: a voice already on this pitch, then
    // the oldest voice that has been released, then the oldest of all.
    juce::SynthesiserVoice* samePitch = nullptr;
    juce::SynthesiserVoice* released = nullptr;
    juce::SynthesiserVoice* oldest = nullptr;

    const auto isOlder = [] (const juce::SynthesiserVoice* candidate, const juce::SynthesiserVoice* best)
    {
        return best == nullptr || candidate->wasStartedBefore (*best);
    };

    for (auto* voice : voices)
    {
        if (! voice->canPlaySound (soundToPlay))
            continue;

        if (voice->getCurrentlyPlayingNote() == midiNoteNumber && isOlder (voice, samePitch))
            samePitch = voice;

        if (voice->isPlayingButReleased() && isOlder (voice, released))
            released = voice;

        if (isOlder (voice, oldest))
            oldest = voice;
    }

    if (samePitch != nullptr)
        return samePitch;

    return released != nullptr ? released : oldest;
}

//==============================================================================
IHaveNoIdeasProcessor::IHaveNoIdeasProcessor()
    : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, parameterTreeType, createParameterLayout())
{
    noteOffCountdown.fill (noNoteSounding);

    pattern = ihni::makeDemoPattern();
    audioPattern = std::make_unique<ihni::Pattern> (pattern);
    patternNumSteps.store (pattern.getNumSteps(), std::memory_order_relaxed);

    // Pattern Length rebuilds the pattern and Style applies its settings;
    // everything else is read on demand.
    apvts.addParameterListener (paramPatternSteps, this);
    apvts.addParameterListener (paramGenStyle, this);

    previewSynth.setNoteStealingEnabled (true);
    previewSynth.addSound (new PreviewSound());

    for (int i = 0; i < 8; ++i)
        previewSynth.addVoice (new PreviewVoice (&previewLevel, &previewCutoff));

    // A parameter change that cannot be answered where it arrives (on the
    // audio thread, or a new Style inside the host's call) only leaves a flag;
    // this timer does the work on the message thread.
    startTimerHz (30);
}

IHaveNoIdeasProcessor::~IHaveNoIdeasProcessor()
{
    stopTimer();
    apvts.removeParameterListener (paramPatternSteps, this);
    apvts.removeParameterListener (paramGenStyle, this);
}

void IHaveNoIdeasProcessor::prepareToPlay (double sampleRate, int)
{
    currentSampleRate = sampleRate;
    resetSequencePhase();
    fxCoinRngState = 0x2545F4914F6CDD1Dull;

    // A note that was open when processing stopped ends with the first block
    // (its remaining length was counted at a rate that may be gone).
    for (auto& countdown : noteOffCountdown)
        if (countdown != noNoteSounding)
            countdown = 0;

    previewSynth.setCurrentPlaybackSampleRate (sampleRate);
    previewSynth.allNotesOff (0, false);
}

void IHaveNoIdeasProcessor::releaseResources()
{
    resetSequencePhase();

    for (auto& countdown : noteOffCountdown)
        if (countdown != noNoteSounding)
            countdown = 0;

    previewSynth.allNotesOff (0, false);
}

bool IHaveNoIdeasProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    // Instrument: an audio output (stereo or mono) is required, no audio input.
    const auto& mainOutput = layouts.getMainOutputChannelSet();
    return mainOutput == juce::AudioChannelSet::stereo() || mainOutput == juce::AudioChannelSet::mono();
}

void IHaveNoIdeasProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    const int samplesInBlock = buffer.getNumSamples();

    // A block without samples has no time in it: an event placed there would
    // reach neither the preview synth nor (reliably) the host. Leave the
    // engine as it is; the next real block carries on.
    if (samplesInBlock <= 0)
        return;

    updateFxParameters();

    auto* hostPlayHead = getPlayHead();
    const auto position = hostPlayHead != nullptr ? hostPlayHead->getPosition() : std::nullopt;
    bool isPlaying = position.hasValue() && position->getIsPlaying();

    // The Standalone app has no transport at all (its play head only reports
    // time): run freely at the default tempo there, so the pattern can be heard.
    if (! isPlaying && wrapperType == wrapperType_Standalone)
    {
        const bool hostHasTransport = position.hasValue()
                                      && (position->getBpm().hasValue() || position->getPpqPosition().hasValue());
        isPlaying = ! hostHasTransport;
    }

    if (! isPlaying)
    {
        silenceEverything (midiMessages);
        resetSequencePhase();
    }
    else
    {
        playSequence (position.hasValue() ? &(*position) : nullptr, samplesInBlock, midiMessages);
    }

    isTransportPlaying.store (isPlaying, std::memory_order_relaxed);

    sendDueNoteOffs (samplesInBlock, midiMessages);

    // Audio output: the built-in preview synth (silence when disabled).
    renderPreview (buffer, midiMessages, samplesInBlock);
}

void IHaveNoIdeasProcessor::processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    // Bypass = silence from the built-in synth; MIDI events pass through untouched.
    buffer.clear();

    if (buffer.getNumSamples() <= 0)
        return;

    // Nothing of ours may keep sounding while bypassed: end the open notes on
    // the MIDI output and in the preview synth, and start afresh afterwards.
    silenceEverything (midiMessages);
    previewSynth.allNotesOff (0, false);
    resetSequencePhase();
    isTransportPlaying.store (false, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::resetSequencePhase()
{
    wasPlaying = false; // the next playing block takes its place in the pattern from the host position
    currentStep.store (-1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::playSequence (const juce::AudioPlayHead::PositionInfo* position, int samplesInBlock,
                                          juce::MidiBuffer& out) noexcept
{
    // Tempo: hosts may leave it out, or report nonsense for a block.
    double bpm = 120.0;

    if (position != nullptr)
        if (const auto hostBpm = position->getBpm(); hostBpm.hasValue() && std::isfinite (*hostBpm) && *hostBpm > 0.0)
            bpm = *hostBpm;

    bpm = juce::jlimit (minTempoBpm, maxTempoBpm, bpm);

    const double samplesPerStep = currentSampleRate * 60.0 / bpm / ihni::Pattern::stepsPerBeat;

    // Without a usable step length (no sample rate yet) there is nothing
    // sensible to play. Sit the block out and find our place again afterwards.
    if (! (samplesPerStep >= 1.0 && samplesPerStep <= maxSamplesPerStep))
    {
        wasPlaying = false;
        return;
    }

    // Song position at the first sample of this block, in steps. The host's
    // position decides, so step 0 sits on song position 0 and nothing drifts.
    // Only a host that gives no position gets a counter of our own.
    double stepPos = wasPlaying ? expectedStepPos : 0.0;
    bool hostGivesPosition = false;

    if (position != nullptr)
        if (const auto ppq = position->getPpqPosition();
            ppq.hasValue() && std::abs (*ppq * ihni::Pattern::stepsPerBeat) < maxSongPositionInSteps)
        {
            stepPos = *ppq * ihni::Pattern::stepsPerBeat;
            hostGivesPosition = true;
        }

    // A host that says it is playing while its position stands still has no
    // position to give: count on from where the previous block ended, until
    // the position moves again. The same position twice is right only where
    // the host's loop has just brought it back there (a loop as long as the
    // block): then it is where we expect it, or one loop length away.
    if (hostGivesPosition)
    {
        const double slip = std::abs (stepPos - expectedStepPos);
        const double oneSample = 1.0 / samplesPerStep; // in steps
        const bool loopBroughtItBack = lastBlockLoopLength > 0.0
                                       && (slip <= oneSample || std::abs (slip - lastBlockLoopLength) <= oneSample);
        const bool standsStill = wasPlaying && ! loopBroughtItBack && juce::exactlyEqual (stepPos, lastHostStepPos);

        lastHostStepPos = stepPos;

        if (standsStill)
        {
            stepPos = expectedStepPos;
            hostGivesPosition = false;
        }
    }

    const double swingFraction = fxSwingFraction.load (std::memory_order_relaxed);
    const float probValue = fxProbValue.load (std::memory_order_relaxed);
    const double halfSample = 0.5 / samplesPerStep; // in steps

    // Running on from the previous block, the next step to fire is already
    // known, and stays so: whatever the rounding of the host position at a
    // block boundary, each step fires exactly once. After a start, a seek or
    // a loop jump the step is found from the position.
    if (! wasPlaying || std::abs (stepPos - expectedStepPos) > maxPositionSlip)
    {
        nextStepNumber = findFirstStepDueAt (stepPos, halfSample, swingFraction);
        currentStep.store (wrapStepIndex (static_cast<std::int64_t> (std::floor (stepPos)),
                                          patternNumSteps.load (std::memory_order_relaxed)),
                           std::memory_order_relaxed);
    }

    // Host loop: when the block runs across the loop end, the part after it
    // already belongs to the loop start.
    bool hasLoop = false;
    double loopStart = 0.0, loopEnd = 0.0;

    if (hostGivesPosition && position->getIsLooping())
        if (const auto loop = position->getLoopPoints(); loop.hasValue())
        {
            loopStart = loop->ppqStart * ihni::Pattern::stepsPerBeat;
            loopEnd = loop->ppqEnd * ihni::Pattern::stepsPerBeat;
            hasLoop = std::abs (loopStart) < maxSongPositionInSteps
                      && std::abs (loopEnd) < maxSongPositionInSteps
                      && (loopEnd - loopStart) * samplesPerStep >= 1.0;
        }

    const double blockEnd = static_cast<double> (samplesInBlock);
    double stretchStart = 0.0;   // sample at which the current stretch of the block begins
    double stretchPos = stepPos; // song position there

    lastBlockLoopLength = 0.0;

    for (int wraps = 0;; ++wraps)
    {
        const bool loopAhead = hasLoop && stretchPos < loopEnd;
        const double stretchEnd = loopAhead ? stretchStart + (loopEnd - stretchPos) * samplesPerStep
                                            : blockEnd;

        if (loopAhead && stretchEnd < blockEnd + 0.5)
            lastBlockLoopLength = loopEnd - loopStart;

        for (;;)
        {
            const double triggerTime = getStepTriggerTime (nextStepNumber, swingFraction);

            // A step on the loop end is the loop start's step of the next pass.
            if (loopAhead && triggerTime >= loopEnd - halfSample)
                break;

            // The nearest sample is the step's place. If that is the first
            // sample of the next block, the step waits for it.
            const double idealOffset = stretchStart + (triggerTime - stretchPos) * samplesPerStep;

            if (idealOffset >= blockEnd - 0.5)
                break;

            const int offset = idealOffset > 0.0 ? static_cast<int> (idealOffset + 0.5) : 0;

            // Probability: sometimes skip the whole step.
            const bool playNotes = ! (probValue < 1.0f && nextRand01() >= probValue);

            triggerStep (nextStepNumber, offset, samplesPerStep, swingFraction, playNotes, out);
            ++nextStepNumber;
        }

        if (! loopAhead || stretchEnd >= blockEnd || wraps >= maxLoopWrapsPerBlock)
            break;

        stretchStart = stretchEnd;
        stretchPos = loopStart;
        nextStepNumber = findFirstStepDueAt (loopStart, halfSample, swingFraction);
    }

    expectedStepPos = stretchPos + (blockEnd - stretchStart) / samplesPerStep;
    wasPlaying = true;
}

void IHaveNoIdeasProcessor::triggerStep (std::int64_t stepNumber, int offsetInSamples, double samplesPerStep,
                                         double swingFraction, bool playNotes, juce::MidiBuffer& out) noexcept
{
    // No note reaches into the next step: whatever still sounds ends here, at
    // its own time if that has come and on this sample otherwise. This comes
    // first, so that on one sample the note-offs are ahead of the note-ons
    // below (a monophonic synth would take the other order for a slur), and
    // it holds for a step that plays nothing as well.
    endSoundingNotes (offsetInSamples, out);

    // The step's notes are copied out, so the lock is held for a handful of
    // assignments and never while events are written.
    std::array<ihni::StepNote, maxNotesPerStep> notes;
    int numNotes = 0;
    int stepIndex = 0;

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        // Length and notes are read together: they belong to the same pattern.
        stepIndex = wrapStepIndex (stepNumber, audioPattern->getNumSteps());

        if (playNotes)
        {
            for (const auto& note : audioPattern->getNotesForStep (stepIndex))
            {
                if (numNotes >= maxNotesPerStep)
                    break;

                notes[static_cast<size_t> (numNotes++)] = note;
            }
        }
    }

    currentStep.store (stepIndex, std::memory_order_relaxed);

    // Musical effects, read once per step.
    const int octave = fxOctaveValue.load (std::memory_order_relaxed);
    const float gateMult = fxGateValue.load (std::memory_order_relaxed);
    const float velMult = fxVelValue.load (std::memory_order_relaxed);
    const float humanDepth = fxHumanValue.load (std::memory_order_relaxed);

    // Pitch range filter (choice indices; index 0 = off on either side).
    static constexpr int rangeLowPitches[6]  { -1, 24, 28, 31, 36, 40 };
    static constexpr int rangeHighPitches[8] { 128, 36, 40, 43, 48, 52, 55, 60 };

    const int rangeLow = rangeLowPitches[juce::jlimit (0, 5, fxRangeLowValue.load (std::memory_order_relaxed))];
    const int rangeHigh = rangeHighPitches[juce::jlimit (0, 7, fxRangeHighValue.load (std::memory_order_relaxed))];
    const bool rangeActive = rangeLow <= rangeHigh;

    // From this step to the next one, in samples. Swing moves the odd 16ths,
    // so that an even step is longer and an odd one shorter.
    const double samplesToNextStep = (getStepTriggerTime (stepNumber + 1, swingFraction)
                                      - getStepTriggerTime (stepNumber, swingFraction)) * samplesPerStep;

    for (int i = 0; i < numNotes; ++i)
    {
        const auto& note = notes[static_cast<size_t> (i)];

        // Octave shift, then range filter.
        const int pitch = note.pitch + octave * 12;
        if (pitch < 0 || pitch > 127)
            continue;
        if (rangeActive && (pitch < rangeLow || pitch > rangeHigh))
            continue;

        // A pitch sounds once per step, whatever the pattern holds.
        bool alreadyPlayed = false;
        for (int earlier = 0; earlier < i; ++earlier)
            alreadyPlayed = alreadyPlayed || notes[static_cast<size_t> (earlier)].pitch == note.pitch;

        if (alreadyPlayed)
            continue;

        // Velocity: scale, then humanize.
        float velocity = (std::isfinite (note.velocity) ? note.velocity : 0.8f) * velMult;
        if (humanDepth > 0.0f)
            velocity += (nextRand01() * 2.0f - 1.0f) * humanDepth;

        // Keep velocity above 0 - a MIDI note-on with velocity 0 means note-off.
        velocity = juce::jlimit (0.01f, 1.0f, velocity);

        // Gate macro.
        const float gate = juce::jlimit (0.05f, 1.0f, (std::isfinite (note.gate) ? note.gate : 1.0f) * gateMult);

        // Nothing sounds on this pitch any more: the earlier notes have ended
        // above, and a pitch plays once per step.
        auto& countdown = noteOffCountdown[static_cast<size_t> (pitch)];
        jassert (countdown == noNoteSounding);

        out.addEvent (juce::MidiMessage::noteOn (midiChannel, pitch, velocity), offsetInSamples);

        // The note lasts gate x step, counted in samples from here on, however
        // many blocks that takes. A full-length note lasts until the next step
        // begins, wherever the rounding (and the swing) put that: the step
        // ends it, on its own sample. Its count runs one sample past the place
        // where that step is due, and so only decides if the step does not
        // come there (the tempo or the position has changed).
        const double length = gate >= 1.0f ? samplesToNextStep + 1.0
                                           : static_cast<double> (gate) * samplesPerStep;

        countdown = offsetInSamples + juce::jmax (1, juce::roundToInt (length));
    }
}

void IHaveNoIdeasProcessor::endSoundingNotes (int latestSample, juce::MidiBuffer& out) noexcept
{
    for (int pitch = 0; pitch < static_cast<int> (noteOffCountdown.size()); ++pitch)
    {
        auto& countdown = noteOffCountdown[static_cast<size_t> (pitch)];

        if (countdown != noNoteSounding)
        {
            out.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), juce::jmin (countdown, latestSample));
            countdown = noNoteSounding;
        }
    }
}

void IHaveNoIdeasProcessor::sendDueNoteOffs (int samplesInBlock, juce::MidiBuffer& out) noexcept
{
    for (int pitch = 0; pitch < static_cast<int> (noteOffCountdown.size()); ++pitch)
    {
        auto& countdown = noteOffCountdown[static_cast<size_t> (pitch)];

        if (countdown == noNoteSounding)
            continue;

        if (countdown < samplesInBlock)
        {
            out.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), countdown);
            countdown = noNoteSounding;
        }
        else
        {
            countdown -= samplesInBlock;
        }
    }
}

void IHaveNoIdeasProcessor::silenceEverything (juce::MidiBuffer& out) noexcept
{
    endSoundingNotes (0, out);
}

void IHaveNoIdeasProcessor::renderPreview (juce::AudioBuffer<float>& buffer, const juce::MidiBuffer& midi,
                                           int samplesInBlock) noexcept
{
    buffer.clear();
    updatePreviewParameters();

    const bool enabled = previewEnabled.load (std::memory_order_relaxed);

    // Switched off: stop every voice now. While off, the synth hears no MIDI
    // at all, so a voice left holding a note would never get its note-off
    // and would sound on when Preview comes back.
    if (! enabled && previewWasEnabled)
        previewSynth.allNotesOff (0, false);

    previewWasEnabled = enabled;

    if (! enabled)
        return;

    // renderNextBlock parses the MIDI buffer itself and schedules note events
    // sample-accurately within the block.
    previewSynth.renderNextBlock (buffer, midi, 0, samplesInBlock);

    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        auto* samples = buffer.getWritePointer (channel);

        for (int i = 0; i < samplesInBlock; ++i)
            samples[i] = limitPreviewSample (samples[i]);
    }
}

void IHaveNoIdeasProcessor::updatePreviewParameters() noexcept
{
    // A value that is not a number must not reach the voices: it would turn
    // the whole output into NaN.
    if (const auto* v = apvts.getRawParameterValue (paramPreviewEnabled))
        previewEnabled.store (v->load (std::memory_order_relaxed) > 0.5f, std::memory_order_relaxed);

    if (const auto* v = apvts.getRawParameterValue (paramPreviewLevel))
    {
        const float level = v->load (std::memory_order_relaxed);
        previewLevel.store (std::isfinite (level) ? juce::jlimit (0.0f, 1.0f, level) : 0.0f, std::memory_order_relaxed);
    }

    if (const auto* v = apvts.getRawParameterValue (paramPreviewCutoff))
    {
        const float cutoff = v->load (std::memory_order_relaxed);
        previewCutoff.store (std::isfinite (cutoff) ? cutoff : 3000.0f, std::memory_order_relaxed);
    }
}

void IHaveNoIdeasProcessor::updateFxParameters() noexcept
{
    const auto read = [this] (const char* id, float fallback) -> float
    {
        if (const auto* v = apvts.getRawParameterValue (id))
        {
            const float value = v->load (std::memory_order_relaxed);

            if (std::isfinite (value))
                return value;
        }

        return fallback;
    };

    fxSwingFraction.store (juce::jlimit (0.0f, 0.5f, read (paramFxSwing, 0.0f) / 100.0f * 0.5f),
                           std::memory_order_relaxed);
    fxGateValue.store (juce::jlimit (0.05f, 2.0f, read (paramFxGate, 100.0f) / 100.0f),
                       std::memory_order_relaxed);
    fxVelValue.store (juce::jlimit (0.0f, 2.0f, read (paramFxVelAmount, 100.0f) / 100.0f),
                      std::memory_order_relaxed);
    fxHumanValue.store (juce::jlimit (0.0f, 0.5f, read (paramFxHumanize, 0.0f) / 100.0f * 0.25f),
                        std::memory_order_relaxed);
    fxProbValue.store (juce::jlimit (0.0f, 1.0f, read (paramFxProbability, 100.0f) / 100.0f),
                       std::memory_order_relaxed);

    fxOctaveValue.store (juce::jlimit (-4, 4, static_cast<int> (std::lround (read (paramFxOctave, 0.0f)))),
                         std::memory_order_relaxed);
    fxRangeLowValue.store (juce::jlimit (0, 5, static_cast<int> (std::lround (read (paramFxRangeLow, 0.0f)))),
                           std::memory_order_relaxed);
    fxRangeHighValue.store (juce::jlimit (0, 7, static_cast<int> (std::lround (read (paramFxRangeHigh, 0.0f)))),
                            std::memory_order_relaxed);
}

std::uint64_t IHaveNoIdeasProcessor::nextRand64() noexcept
{
    // xorshift64* — audio thread only: no locking, no library RNG state.
    fxCoinRngState ^= fxCoinRngState << 13;
    fxCoinRngState ^= fxCoinRngState >> 7;
    fxCoinRngState ^= fxCoinRngState << 17;
    return fxCoinRngState;
}

float IHaveNoIdeasProcessor::nextRand01() noexcept
{
    return static_cast<float> ((nextRand64() >> 11) * (1.0 / 9007199254740992.0));
}

// ----------------------------------------------------------------------
// Plugin boilerplate
// ----------------------------------------------------------------------
juce::AudioProcessorEditor* IHaveNoIdeasProcessor::createEditor()
{
    return new ihni::PluginEditor (*this);
}

bool IHaveNoIdeasProcessor::hasEditor() const
{
    return true;
}

const juce::String IHaveNoIdeasProcessor::getName() const
{
    return "I Have No Ideas";
}

bool IHaveNoIdeasProcessor::acceptsMidi() const
{
    return true;
}

bool IHaveNoIdeasProcessor::producesMidi() const
{
    return true;
}

bool IHaveNoIdeasProcessor::isMidiEffect() const
{
    return false; // A VST3 instrument - Ableton Live does not accept third-party MIDI effects.
}

double IHaveNoIdeasProcessor::getTailLengthSeconds() const
{
    return 1.0; // the preview voice's release rings for about 0.8 s after a note-off
}

int IHaveNoIdeasProcessor::getNumPrograms()
{
    return 1;
}

int IHaveNoIdeasProcessor::getCurrentProgram()
{
    return 0;
}

void IHaveNoIdeasProcessor::setCurrentProgram (int)
{
}

const juce::String IHaveNoIdeasProcessor::getProgramName (int)
{
    return {};
}

void IHaveNoIdeasProcessor::changeProgramName (int, const juce::String&)
{
}

// ----------------------------------------------------------------------
// Parameters
// ----------------------------------------------------------------------
juce::AudioProcessorValueTreeState::ParameterLayout IHaveNoIdeasProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    params.push_back (std::make_unique<juce::AudioParameterBool> (paramPreviewEnabled, "Preview Synth", true));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramPreviewLevel, "Preview Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.7f));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramPreviewCutoff, "Preview Cutoff",
        juce::NormalisableRange<float> (80.0f, 8000.0f, 1.0f, 0.3f), 3000.0f));

    // Generation options (used by Randomize / Evolve and the grid's scale tint).
    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramGenRoot, "Root Note", ihni::getNoteNames(), 0));

    juce::StringArray scaleNames;
    for (const auto& scale : ihni::getScaleList())
        scaleNames.add (scale.name);

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramGenScale, "Scale", scaleNames, 0));

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramGenIntensity, "Strength", juce::StringArray { "Low", "Medium", "High" }, 1));

    params.push_back (std::make_unique<juce::AudioParameterInt> (
        paramPatternSteps, "Pattern Length", 8, 64, 16));

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramGenStyle, "Style", ihni::getStyleNames(), 0));

    // Musical effects strip (applied at trigger time, non-destructive).
    const auto percentLabel = [] { return juce::AudioParameterFloatAttributes().withLabel ("%"); };

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramFxSwing, "Swing",
        juce::NormalisableRange<float> (0.0f, 60.0f, 1.0f), 0.0f, percentLabel()));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramFxGate, "Gate",
        juce::NormalisableRange<float> (10.0f, 150.0f, 1.0f), 100.0f, percentLabel()));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramFxVelAmount, "Velocity",
        juce::NormalisableRange<float> (0.0f, 150.0f, 1.0f), 100.0f, percentLabel()));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramFxHumanize, "Humanize",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 0.0f, percentLabel()));

    params.push_back (std::make_unique<juce::AudioParameterFloat> (
        paramFxProbability, "Probability",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 100.0f, percentLabel()));

    params.push_back (std::make_unique<juce::AudioParameterInt> (
        paramFxOctave, "Octave", -2, 2, 0));

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramFxRangeLow, "Range Low",
        juce::StringArray { "Off", "C1", "E1", "G1", "C2", "E2" }, 0));

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramFxRangeHigh, "Range High",
        juce::StringArray { "Off", "C2", "E2", "G2", "C3", "E3", "G3", "C4" }, 0));

    return { params.begin(), params.end() };
}

// ----------------------------------------------------------------------
// State
// ----------------------------------------------------------------------
void IHaveNoIdeasProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    juce::MemoryOutputStream stream (destData, true);
    stream.writeString (createStateJson());
}

juce::String IHaveNoIdeasProcessor::createStateJson()
{
    // Only the copy of the pattern needs a lock; everything is serialised
    // from private copies. copyState() also picks up parameter changes the
    // value tree has not been told about yet.
    const auto patternCopy = snapshotPattern();

    juce::DynamicObject::Ptr root (new juce::DynamicObject());
    root->setProperty ("version", stateFormatVersion);
    root->setProperty ("pattern", patternCopy.toJson());

    if (const auto xml = apvts.copyState().createXml())
        root->setProperty ("params", xml->toString());

    root->setProperty ("generation", storyGeneration.load (std::memory_order_relaxed));

    return juce::JSON::toString (juce::var (root.get()), true);
}

bool IHaveNoIdeasProcessor::parseState (const void* data, int sizeInBytes, LoadedState& result) const
{
    if (data == nullptr || sizeInBytes <= 0 || sizeInBytes > maxStateBytes)
        return false;

    // The text ends at the first NUL (states and older preset files carry a
    // terminator) or with the data (preset files are plain JSON text).
    const auto* text = static_cast<const char*> (data);
    const auto* terminator = static_cast<const char*> (std::memchr (text, 0, static_cast<size_t> (sizeInBytes)));
    const int length = terminator != nullptr ? static_cast<int> (terminator - text) : sizeInBytes;

    if (length <= 0 || ! juce::CharPointer_UTF8::isValidString (text, length))
        return false;

    const auto json = juce::String::fromUTF8 (text, length);

    juce::var parsed;
    if (juce::JSON::parse (json, parsed).failed())
        return false;

    const auto* obj = parsed.getDynamicObject();
    if (obj == nullptr)
        return false;

    // A state written by a later version with a layout we do not know.
    if (obj->hasProperty ("version") && static_cast<double> (obj->getProperty ("version")) > stateFormatVersion)
        return false;

    if (obj->hasProperty ("pattern"))
    {
        const auto& patternJson = obj->getProperty ("pattern");

        if (! patternJson.isString() || ! result.pattern.fromJson (patternJson.toString()))
            return false;
    }
    else if (! result.pattern.fromJson (json)) // M0 legacy state: plain pattern JSON
    {
        return false;
    }

    makePatternSafe (result.pattern);

    if (obj->hasProperty ("generation"))
    {
        const auto generation = static_cast<double> (obj->getProperty ("generation"));

        result.hasGeneration = true;
        result.generation = std::isfinite (generation) ? juce::roundToInt (juce::jlimit (0.0, 1000000.0, generation)) : 0;
    }

    if (obj->hasProperty ("params"))
    {
        const auto& paramsXml = obj->getProperty ("params");
        if (! paramsXml.isString())
            return false;

        const auto xml = juce::XmlDocument::parse (paramsXml.toString());
        if (xml == nullptr || ! xml->hasTagName (parameterTreeType))
            return false;

        // Rebuild the tree from what we know: our parameters only, each once,
        // with a number inside its range. Nothing else gets into the state.
        juce::ValueTree parameters { juce::Identifier (parameterTreeType) };

        for (const auto* element : xml->getChildWithTagNameIterator ("PARAM"))
        {
            const auto id = element->getStringAttribute ("id");
            const auto* parameter = apvts.getParameter (id);

            if (parameter == nullptr || ! element->hasAttribute ("value")
                || parameters.getChildWithProperty ("id", id).isValid())
                continue;

            const auto& range = parameter->getNormalisableRange();
            const double stored = element->getDoubleAttribute ("value");
            const float value = std::isnan (stored) ? parameter->convertFrom0to1 (parameter->getDefaultValue())
                                                    : static_cast<float> (juce::jlimit (static_cast<double> (range.start),
                                                                                        static_cast<double> (range.end),
                                                                                        stored));

            juce::ValueTree node ("PARAM");
            node.setProperty ("id", id, nullptr);
            node.setProperty ("value", value, nullptr);
            parameters.appendChild (node, nullptr);
        }

        result.hasParameters = true;
        result.parameters = parameters;
    }

    return true;
}

void IHaveNoIdeasProcessor::applyLoadedState (LoadedState& loaded, bool clearUndoHistory)
{
    if (isMessageThread())
    {
        const juce::ScopedLock lock (editLock);

        // While loading, the parameter listener must neither rebuild the
        // pattern nor apply a style out from under the state being restored.
        const juce::ScopedValueSetter<int> mute (listenerMuteDepth, listenerMuteDepth + 1);

        pattern = std::move (loaded.pattern);

        if (loaded.hasGeneration)
            storyGeneration.store (loaded.generation, std::memory_order_relaxed);

        publishPattern();
        lengthEditActive = false;

        if (loaded.hasParameters)
            apvts.replaceState (loaded.parameters);

        // Migrate/repair: the Steps parameter must match the loaded pattern
        // (older state versions stored a dropdown index instead of a length).
        syncStepsParameter();
        lastStyleIndex = ihni::clampStyleIndex (readChoiceIndex (apvts, paramGenStyle));

        if (clearUndoHistory)
            undoStack.clear();

        return;
    }

    // Some hosts restore state from a thread of their own. The pattern and
    // the parameters are set right here; what belongs to the message thread
    // (undo history, gestures) is left for it to finish. editLock is not held
    // while parameters are set: their listeners run under locks of their own.
    const juce::ScopedLock loadLock (offThreadLoadLock);

    {
        const juce::ScopedLock lock (editLock);

        pattern = std::move (loaded.pattern);

        if (loaded.hasGeneration)
            storyGeneration.store (loaded.generation, std::memory_order_relaxed);

        publishPattern();
        lengthEditActive = false;
    }

    offThreadLoader.store (juce::Thread::getCurrentThreadId());

    if (loaded.hasParameters)
        apvts.replaceState (loaded.parameters);

    if (auto* v = apvts.getParameter (paramPatternSteps))
        v->setValueNotifyingHost (v->convertTo0to1 (static_cast<float> (patternNumSteps.load (std::memory_order_relaxed))));

    offThreadLoader.store (nullptr);
    stateLoadedOffMessageThread.store (true);
}

void IHaveNoIdeasProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    // Read and check everything first. A blob that is not ours, or damaged,
    // changes nothing: pattern, parameters and undo history stay as they are.
    LoadedState loaded;

    if (! parseState (data, sizeInBytes, loaded))
        return;

    // The undo history belongs to the state that is being replaced.
    applyLoadedState (loaded, true);
}

// ----------------------------------------------------------------------
// Engine access for the editor
// ----------------------------------------------------------------------
bool IHaveNoIdeasProcessor::isMessageThread() const noexcept
{
    if (const auto* messageManager = juce::MessageManager::getInstanceWithoutCreating())
        return messageManager->isThisTheMessageThread();

    // Tools that run without a message loop: the thread that made the
    // processor takes the message thread's part, and only that one.
    return juce::Thread::getCurrentThreadId() == constructionThread;
}

void IHaveNoIdeasProcessor::publishPattern()
{
    makePatternSafe (pattern);

    // The copy for the audio thread is made out here; all that thread can
    // ever wait for is the exchange of two pointers. The pattern it had
    // before is freed after the lock is released.
    auto forAudio = std::make_unique<ihni::Pattern> (pattern);

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        std::swap (audioPattern, forAudio);
    }

    patternNumSteps.store (pattern.getNumSteps(), std::memory_order_relaxed);
    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::notifyHostOfEdit()
{
    // The pattern is state the host cannot see as a parameter: say that the
    // project has something new to save.
    if (isMessageThread())
        updateHostDisplay (ChangeDetails().withNonParameterStateChanged (true));
}

ihni::Pattern IHaveNoIdeasProcessor::snapshotPattern() const
{
    const juce::ScopedLock lock (editLock);
    return pattern;
}

void IHaveNoIdeasProcessor::toggleNoteAt (int stepIndex, int pitch)
{
    applyPendingParameterChanges();

    {
        const juce::ScopedLock lock (editLock);

        // A full step takes no further note.
        if (! pattern.hasNoteAt (stepIndex, pitch)
            && pattern.getNotesForStep (stepIndex).size() >= static_cast<size_t> (maxNotesPerStep))
            return;

        pattern.toggleNote (stepIndex, pitch);
        publishPattern();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::clearPitchEverywhere (int pitch)
{
    applyPendingParameterChanges();

    {
        const juce::ScopedLock lock (editLock);
        pattern.clearPitch (pitch);
        publishPattern();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::addNoteAt (int stepIndex, int pitch)
{
    applyPendingParameterChanges();

    {
        const juce::ScopedLock lock (editLock);

        if (pattern.hasNoteAt (stepIndex, pitch)
            || pattern.getNotesForStep (stepIndex).size() >= static_cast<size_t> (maxNotesPerStep)
            || ! pattern.addNote (stepIndex, pitch, 0.85f))
            return;

        publishPattern();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::removeNoteAt (int stepIndex, int pitch)
{
    applyPendingParameterChanges();

    {
        const juce::ScopedLock lock (editLock);

        if (! pattern.removeNote (stepIndex, pitch))
            return;

        publishPattern();
    }

    notifyHostOfEdit();
}

// ----------------------------------------------------------------------
// Generation + undo (message thread)
// ----------------------------------------------------------------------
IHaveNoIdeasProcessor::UndoSnapshot IHaveNoIdeasProcessor::makeUndoSnapshot() const
{
    UndoSnapshot snapshot;
    snapshot.patternJson = pattern.toJson();
    snapshot.generation = storyGeneration.load (std::memory_order_relaxed);
    return snapshot;
}

void IHaveNoIdeasProcessor::addParameterToSnapshot (UndoSnapshot& snapshot, const juce::String& id) const
{
    if (const auto* parameter = apvts.getParameter (id))
        snapshot.parameters.push_back ({ id, parameter->convertFrom0to1 (parameter->getValue()) });
}

void IHaveNoIdeasProcessor::pushUndoSnapshot (UndoSnapshot snapshot)
{
    // Nothing changed since the newest entry: a second copy would only make
    // one press of Undo do nothing.
    if (! undoStack.empty())
    {
        const auto& newest = undoStack.back();

        if (newest.parameters.empty() && snapshot.parameters.empty()
            && newest.generation == snapshot.generation && newest.patternJson == snapshot.patternJson)
            return;
    }

    undoStack.push_back (std::move (snapshot));

    if (undoStack.size() > maxUndoHistory)
        undoStack.erase (undoStack.begin());
}

void IHaveNoIdeasProcessor::pushUndo()
{
    applyPendingParameterChanges();

    const juce::ScopedLock lock (editLock);
    pushUndoSnapshot (makeUndoSnapshot());
}

void IHaveNoIdeasProcessor::undoPattern()
{
    // What is still pending comes first: a Style change is an edit that can
    // be undone, and a state restored by a host thread takes the history
    // with it.
    applyPendingParameterChanges();

    {
        const juce::ScopedLock lock (editLock);

        // Entries that would change nothing are dropped: one press undoes something.
        const auto currentJson = pattern.toJson();

        while (! undoStack.empty() && undoStack.back().parameters.empty()
               && undoStack.back().patternJson == currentJson)
            undoStack.pop_back();

        // Undo ends a run of length changes, whether or not there is anything
        // to undo: the entry the run began with may just have been dropped,
        // and the next length change needs one of its own.
        lengthEditActive = false;

        if (undoStack.empty())
            return;

        const auto snapshot = std::move (undoStack.back());
        undoStack.pop_back();

        ihni::Pattern restored;
        if (! restored.fromJson (snapshot.patternJson))
            restored = ihni::makeDemoPattern();

        pattern = std::move (restored);
        storyGeneration.store (snapshot.generation, std::memory_order_relaxed);
        publishPattern();
        lengthEditActive = false;

        // Our own parameter changes: the listener must not answer them.
        const juce::ScopedValueSetter<int> mute (listenerMuteDepth, listenerMuteDepth + 1);

        for (const auto& [id, value] : snapshot.parameters)
            setParameterFromCode (id, value);

        // Keep the Steps dropdown in sync with the restored pattern length.
        syncStepsParameter();
        lastStyleIndex = ihni::clampStyleIndex (readChoiceIndex (apvts, paramGenStyle));
    }

    notifyHostOfEdit();
}

ihni::GenerateOptions IHaveNoIdeasProcessor::currentGenerateOptions() const
{
    ihni::GenerateOptions opts;
    opts.root = juce::jlimit (0, 11, readChoiceIndex (apvts, paramGenRoot));
    opts.scaleIndex = ihni::clampScaleIndex (readChoiceIndex (apvts, paramGenScale));
    opts.intensity = juce::jlimit (0, 2, readChoiceIndex (apvts, paramGenIntensity));
    opts.generation = storyGeneration.load (std::memory_order_relaxed);
    opts.style = ihni::findStyleByIndex (readChoiceIndex (apvts, paramGenStyle));
    return opts;
}

const ihni::StylePreset* IHaveNoIdeasProcessor::getCurrentStylePreset() const
{
    return ihni::findStyleByIndex (readChoiceIndex (apvts, paramGenStyle));
}

void IHaveNoIdeasProcessor::setParameterFromCode (const juce::String& id, float value)
{
    auto* parameter = apvts.getParameter (id);
    if (parameter == nullptr)
        return;

    const float normalised = parameter->convertTo0to1 (value);
    if (juce::approximatelyEqual (parameter->getValue(), normalised))
        return;

    // A change the plug-in makes itself is bracketed like a user's gesture,
    // which is how hosts expect to be told about it.
    parameter->beginChangeGesture();
    parameter->setValueNotifyingHost (normalised);
    parameter->endChangeGesture();
}

void IHaveNoIdeasProcessor::syncStepsParameter()
{
    // Our own change: the listener must not answer it with a resize.
    const juce::ScopedValueSetter<int> mute (listenerMuteDepth, listenerMuteDepth + 1);
    setParameterFromCode (paramPatternSteps, static_cast<float> (patternNumSteps.load (std::memory_order_relaxed)));
}

void IHaveNoIdeasProcessor::applyStylePreset (int styleIndex)
{
    applyPendingParameterChanges();

    applyStyle (styleIndex, ihni::clampStyleIndex (readChoiceIndex (apvts, paramGenStyle)));
}

void IHaveNoIdeasProcessor::applyStyle (int styleIndex, int previousStyleIndex)
{
    const auto& styles = ihni::getStyleList();
    const int index = ihni::clampStyleIndex (styleIndex);

    if (index <= 0 || index >= static_cast<int> (styles.size()))
        return; // "Off": nothing to apply, settings stay as they are

    const auto& preset = styles[static_cast<size_t> (index)];

    {
        const juce::ScopedLock lock (editLock);

        // One undo step for the whole style change: the pattern and the
        // settings the style replaces.
        auto snapshot = makeUndoSnapshot();
        addParameterToSnapshot (snapshot, paramGenRoot);
        addParameterToSnapshot (snapshot, paramGenScale);
        addParameterToSnapshot (snapshot, paramGenIntensity);
        snapshot.parameters.push_back ({ paramGenStyle, static_cast<float> (previousStyleIndex) });
        pushUndoSnapshot (std::move (snapshot));

        // Keep the music: tile it into the style's length.
        const int steps = juce::jlimit (minPatternSteps, ihni::Pattern::maxSteps, preset.steps);

        if (pattern.getNumSteps() != steps)
            pattern.resizeAndWrap (steps);

        publishPattern();
        lengthEditActive = false;

        // Push the preset's settings into the parameters; the editor dropdowns
        // follow automatically through their attachments. These are our own
        // changes, so the listener stays quiet.
        const juce::ScopedValueSetter<int> mute (listenerMuteDepth, listenerMuteDepth + 1);

        setParameterFromCode (paramGenRoot, static_cast<float> (preset.root));
        setParameterFromCode (paramGenScale, static_cast<float> (preset.scaleIndex));
        setParameterFromCode (paramGenIntensity, static_cast<float> (preset.intensity));
        syncStepsParameter();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::randomizePattern()
{
    applyPendingParameterChanges();

    const auto opts = currentGenerateOptions();

    {
        const juce::ScopedLock lock (editLock);
        pushUndoSnapshot (makeUndoSnapshot());
        ihni::randomizePattern (pattern, rng, opts);
        publishPattern();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::evolvePattern()
{
    applyPendingParameterChanges();

    const auto opts = currentGenerateOptions();

    {
        const juce::ScopedLock lock (editLock);
        pushUndoSnapshot (makeUndoSnapshot());
        ihni::evolvePattern (pattern, rng, opts);
        storyGeneration.fetch_add (1, std::memory_order_relaxed);
        publishPattern();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::clearPattern()
{
    applyPendingParameterChanges();

    {
        const juce::ScopedLock lock (editLock);
        pushUndoSnapshot (makeUndoSnapshot());
        pattern.clear();
        publishPattern();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::randomizePatternExtend()
{
    applyPendingParameterChanges();

    const auto opts = currentGenerateOptions();

    {
        const juce::ScopedLock lock (editLock);

        if (pattern.getNumSteps() >= ihni::Pattern::maxSteps)
            return;

        pushUndoSnapshot (makeUndoSnapshot());
        ihni::randomizePatternExtend (pattern, rng, opts);
        publishPattern();
        syncStepsParameter();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::progressPatternExtend()
{
    applyPendingParameterChanges();

    const auto opts = currentGenerateOptions();

    {
        const juce::ScopedLock lock (editLock);

        if (pattern.getNumSteps() >= ihni::Pattern::maxSteps)
            return;

        pushUndoSnapshot (makeUndoSnapshot());
        ihni::progressPattern (pattern, rng, opts);
        publishPattern();
        syncStepsParameter();
    }

    notifyHostOfEdit();
}

int IHaveNoIdeasProcessor::getPatternNumSteps() const
{
    return patternNumSteps.load (std::memory_order_relaxed);
}

int IHaveNoIdeasProcessor::getSelectedRoot() const
{
    return juce::jlimit (0, 11, readChoiceIndex (apvts, paramGenRoot));
}

int IHaveNoIdeasProcessor::getSelectedScaleIndex() const
{
    return ihni::clampScaleIndex (readChoiceIndex (apvts, paramGenScale));
}

void IHaveNoIdeasProcessor::resizePatternTo (int steps)
{
    // A run of length changes with no other edit in between is one edit: one
    // undo step, and every length is tiled from the pattern as it was before
    // the first change. Shrinking and growing again therefore loses nothing,
    // and a sweep of the host's slider cannot fill the undo history.
    const bool continuing = lengthEditActive
                            && lengthEditVersion == patternVersion.load (std::memory_order_relaxed);

    if (! continuing)
    {
        pushUndoSnapshot (makeUndoSnapshot());
        lengthEditBase = pattern;
    }

    pattern = lengthEditBase;
    pattern.resizeAndWrap (steps); // keep the music: tile into the new length
    publishPattern();

    lengthEditActive = true;
    lengthEditVersion = patternVersion.load (std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::setPatternLength (int steps)
{
    applyPendingParameterChanges();

    const int length = juce::jlimit (minPatternSteps, ihni::Pattern::maxSteps, steps);

    {
        const juce::ScopedLock lock (editLock);

        if (pattern.getNumSteps() == length)
            return;

        resizePatternTo (length);
        syncStepsParameter();
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::applyStepsParameter()
{
    const auto* v = apvts.getRawParameterValue (paramPatternSteps);
    if (v == nullptr)
        return;

    const float requested = v->load (std::memory_order_relaxed);
    if (! std::isfinite (requested))
        return;

    const int steps = juce::jlimit (minPatternSteps, ihni::Pattern::maxSteps, juce::roundToInt (requested));

    {
        const juce::ScopedLock lock (editLock);

        if (pattern.getNumSteps() == steps)
            return;

        resizePatternTo (steps);
    }

    notifyHostOfEdit();
}

void IHaveNoIdeasProcessor::applyStyleParameter()
{
    const int index = ihni::clampStyleIndex (readChoiceIndex (apvts, paramGenStyle));
    const int previous = std::exchange (lastStyleIndex, index);

    if (index != previous)
        applyStyle (index, previous);
}

void IHaveNoIdeasProcessor::applyPendingParameterChanges()
{
    if (! isMessageThread())
        return;

    if (stateLoadedOffMessageThread.exchange (false))
    {
        // A host thread restored a state: finish what belongs to this thread.
        const juce::ScopedLock lock (editLock);
        undoStack.clear();
        lengthEditActive = false;
        lastStyleIndex = ihni::clampStyleIndex (readChoiceIndex (apvts, paramGenStyle));
        syncStepsParameter();
    }

    if (stepsParameterChanged.exchange (false))
        applyStepsParameter();

    if (styleParameterChanged.exchange (false))
        applyStyleParameter();
}

void IHaveNoIdeasProcessor::timerCallback()
{
    applyPendingParameterChanges();
}

void IHaveNoIdeasProcessor::parameterChanged (const juce::String& parameterID, float)
{
    const bool isSteps = parameterID == paramPatternSteps;

    if (! isSteps && parameterID != paramGenStyle)
        return;

    if (! isMessageThread())
    {
        // Host automation is delivered inside the audio callback, and other
        // host threads may call too. Nothing may be allocated, locked or
        // undone here: leave a note for the message thread. A thread that is
        // restoring a state sets parameters itself and wants no answer.
        if (offThreadLoader.load() == juce::Thread::getCurrentThreadId())
            return;

        (isSteps ? stepsParameterChanged : styleParameterChanged).store (true);
        return;
    }

    if (listenerMuteDepth > 0)
        return;

    // A new length changes the pattern and no other parameter, so it can be
    // answered right here.
    if (isSteps)
    {
        applyStepsParameter();
        return;
    }

    // A style sets other parameters (root, scale, strength, length), and a
    // host that is in the middle of telling us about this one does not listen
    // to what we change in answer: the VST3 wrapper drops parameter changes
    // made inside its own call. So the style is only noted here, on this
    // thread as well, and applied once the call has returned.
    styleParameterChanged.store (true);
}

// ----------------------------------------------------------------------
// User presets (message thread)
// ----------------------------------------------------------------------
void IHaveNoIdeasProcessor::setPresetsDirectoryOverride (const juce::File& dir)
{
    getPresetsDirectoryOverride() = dir;
}

juce::File IHaveNoIdeasProcessor::getPresetsDirectory()
{
    if (getPresetsDirectoryOverride() != juce::File())
        return getPresetsDirectoryOverride();

    // Not created here: looking at the (possibly empty) list must not leave
    // folders behind. Saving creates it.
    return juce::File::getSpecialLocation (juce::File::SpecialLocationType::userApplicationDataDirectory)
               .getChildFile ("Cannabit")
               .getChildFile ("I Have No Ideas")
               .getChildFile ("Presets");
}

juce::String IHaveNoIdeasProcessor::sanitizePresetName (const juce::String& raw)
{
    juce::String out;

    for (const auto c : raw.trim())
    {
        const bool isBad = c < static_cast<juce::juce_wchar> (0x20) || c == static_cast<juce::juce_wchar> (0x7f)
                        || c == '<' || c == '>' || c == ':' || c == '"' || c == '/'
                        || c == '\\' || c == '|' || c == '?' || c == '*' || c == '.';

        // Appended as a character, explicitly: a char/juce_wchar mix picks the
        // integer overload where juce_wchar is wchar_t and writes the code.
        out += juce::String::charToString (isBad ? static_cast<juce::juce_wchar> ('_') : c);
    }

    out = out.trim();

    // Not too long for a file name: whole characters are taken off the end
    // until both limits hold (a character can take up to four bytes).
    if (out.length() > maxPresetNameLength)
        out = out.substring (0, maxPresetNameLength);

    while (out.getNumBytesAsUTF8() > maxPresetNameBytes)
        out = out.dropLastCharacters (1);

    out = out.trim();

    // A leading tilde would be read as a home directory.
    if (out.startsWithChar ('~'))
        out = "_" + out.substring (1);

    // Windows refuses its device names, whatever the extension.
    const auto isDeviceName = [] (const juce::String& name)
    {
        for (const auto* device : { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" })
            if (name.equalsIgnoreCase (device))
                return true;

        if (name.length() == 4 && (name.startsWithIgnoreCase ("COM") || name.startsWithIgnoreCase ("LPT")))
        {
            // 0..9, or one of the superscript digits Windows treats the same way
            const auto last = name[3];
            const auto isCode = [last] (int code) { return last == static_cast<juce::juce_wchar> (code); };

            return (last >= static_cast<juce::juce_wchar> ('0') && last <= static_cast<juce::juce_wchar> ('9'))
                   || isCode (0xb9) || isCode (0xb2) || isCode (0xb3);
        }

        return false;
    };

    if (isDeviceName (out))
        out += "_";

    return out.isEmpty() ? juce::String ("Preset") : out;
}

juce::File IHaveNoIdeasProcessor::getPresetFile (const juce::String& name)
{
    const auto dir = getPresetsDirectory();

    // A file that is there is addressed by its real name: the list shows
    // those, and files from older versions or from other people may carry
    // names we would not give. Only a plain file name, so that it cannot
    // point anywhere else.
    if (name.isNotEmpty() && ! name.containsAnyOf ("/\\:") && ! name.startsWithChar ('~'))
    {
        const auto existing = dir.getChildFile (name + ".json");

        if (existing.existsAsFile() && existing.getParentDirectory() == dir)
            return existing;

        // The list also shows a file whose extension is spelled differently
        // (".JSON"), which a file system that tells the cases apart does not
        // find under the name above.
        for (const auto& listed : findPresetFiles())
            if (listed.getFileNameWithoutExtension() == name)
                return listed;
    }

    return dir.getChildFile (sanitizePresetName (name) + ".json");
}

juce::StringArray IHaveNoIdeasProcessor::getUserPresetNames()
{
    juce::StringArray names;

    for (const auto& file : findPresetFiles())
        names.add (file.getFileNameWithoutExtension());

    // Two files that differ only in the spelling of the extension show as one
    // name; loading it opens the one that ends in ".json".
    names.removeDuplicates (false);
    names.sort (false);
    return names;
}

bool IHaveNoIdeasProcessor::userPresetExists (const juce::String& name) const
{
    return getPresetsDirectory().getChildFile (sanitizePresetName (name) + ".json").existsAsFile();
}

juce::String IHaveNoIdeasProcessor::suggestUserPresetName() const
{
    for (int number = 1; number < 100000; ++number)
    {
        const auto name = "Pattern " + juce::String (number);

        if (! userPresetExists (name))
            return name;
    }

    return "Pattern";
}

bool IHaveNoIdeasProcessor::saveUserPreset (const juce::String& name)
{
    applyPendingParameterChanges();

    const auto dir = getPresetsDirectory();

    if (dir.createDirectory().failed())
        return false;

    // Plain UTF-8 JSON without a terminator, so other tools can read the file.
    const auto json = createStateJson();

    return dir.getChildFile (sanitizePresetName (name) + ".json")
              .replaceWithData (json.toRawUTF8(), json.getNumBytesAsUTF8());
}

bool IHaveNoIdeasProcessor::loadUserPreset (const juce::String& name)
{
    applyPendingParameterChanges();

    const auto file = getPresetFile (name);
    if (! file.existsAsFile() || file.getSize() > maxStateBytes)
        return false;

    juce::MemoryBlock data;
    if (! file.loadFileAsData (data))
        return false;

    // Read and check the whole file first: a preset that cannot be used must
    // not cost an undo step, let alone change anything.
    LoadedState loaded;
    if (! parseState (data.getData(), static_cast<int> (data.getSize()), loaded))
        return false;

    {
        const juce::ScopedLock lock (editLock);

        // One undo step brings back everything the preset replaces.
        auto snapshot = makeUndoSnapshot();

        for (const auto* parameter : getParameters())
            if (const auto* withID = dynamic_cast<const juce::AudioProcessorParameterWithID*> (parameter))
                addParameterToSnapshot (snapshot, withID->paramID);

        pushUndoSnapshot (std::move (snapshot));
        applyLoadedState (loaded, false);
    }

    notifyHostOfEdit();
    return true;
}

bool IHaveNoIdeasProcessor::deleteUserPreset (const juce::String& name)
{
    const auto file = getPresetFile (name);
    return file.existsAsFile() && file.deleteFile();
}

// ----------------------------------------------------------------------
// Plugin instantiation
// ----------------------------------------------------------------------
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new IHaveNoIdeasProcessor();
}