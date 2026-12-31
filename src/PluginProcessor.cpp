#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <algorithm>
#include <cmath>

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

    void renderNextBlock (juce::AudioBuffer<float>& outputBuffer, int startSample, int numSamples) override
    {
        if (getCurrentlyPlayingNote() < 0)
            return;

        updateFilterCoefficient();

        const float levelValue = level != nullptr ? level->load (std::memory_order_relaxed) : 1.0f;
        const float phaseIncrement = frequency / static_cast<float> (getSampleRate());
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

            const float saw = 2.0f * phase - 1.0f;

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

        if (cutoffValue == lastCutoff && getSampleRate() == lastFilterSampleRate)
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
} // namespace

//==============================================================================
IHaveNoIdeasProcessor::IHaveNoIdeasProcessor()
    : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMETERS", createParameterLayout())
{
    pattern = ihni::makeDemoPattern();

    // The Steps dropdown rebuilds the pattern; everything else is read on demand.
    apvts.addParameterListener (paramPatternSteps, this);

    previewSynth.setNoteStealingEnabled (true);
    previewSynth.addSound (new PreviewSound());

    for (int i = 0; i < 8; ++i)
        previewSynth.addVoice (new PreviewVoice (&previewLevel, &previewCutoff));
}

IHaveNoIdeasProcessor::~IHaveNoIdeasProcessor() = default;

void IHaveNoIdeasProcessor::prepareToPlay (double sampleRate, int)
{
    resetSequencePhase();
    fxCoinRngState = 0x2545F4914F6CDD1Dull;
    previewSynth.setCurrentPlaybackSampleRate (sampleRate);
}

void IHaveNoIdeasProcessor::releaseResources()
{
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

    // Note-offs deferred because they crossed a block boundary fire at offset 0.
    for (const auto pitch : pendingNoteOffs)
    {
        midiMessages.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), 0);

        // The note has ended — forget it so a later retrigger stays clean.
        if (auto it = std::find (activeNotes.begin(), activeNotes.end(), pitch);
            it != activeNotes.end())
            activeNotes.erase (it);
    }
    pendingNoteOffs.clear();

    auto* hostPlayHead = getPlayHead();
    const auto position = hostPlayHead != nullptr ? hostPlayHead->getPosition() : std::nullopt;
    const bool isPlaying = position.hasValue() && position->getIsPlaying();

    if (! isPlaying)
    {
        silenceEverything (midiMessages);
        wasPlaying = false;
        resetSequencePhase();
        isTransportPlaying.store (false, std::memory_order_relaxed);
    }
    else if (samplesInBlock > 0)
    {
        isTransportPlaying.store (true, std::memory_order_relaxed);

        const double bpm = juce::jlimit (1.0, 600.0, position->getBpm().orFallback (120.0));
        const double ppq = position->getPpqPosition().orFallback (0.0);
        const double samplesPerBeat = getSampleRate() * 60.0 / bpm;
        double samplesPerStep = samplesPerBeat / ihni::Pattern::stepsPerBeat;

        // Paranoia: a non-positive step length would spin the trigger loop
        // forever — never let that happen, whatever the host reports.
        if (! (samplesPerStep > 0.0))
            samplesPerStep = 1.0;

        // Transport started, looped backwards or seeked: restart the sequence from step 0.
        if (! wasPlaying || ppq < lastPpqPosition - 1.0e-4 || std::abs (ppq - lastPpqPosition) > 4.0)
        {
            resetSequencePhase();
            wasPlaying = true;
        }
        lastPpqPosition = ppq;

        // A trigger is due when the accumulated time crosses a multiple of samplesPerStep.
        updateFxParameters();

        // Fire swung notes deferred from the previous block (their ideal
        // position fell past this block's end).
        for (auto it = pendingSwingTriggers.begin(); it != pendingSwingTriggers.end();)
        {
            if (it->second >= static_cast<double> (samplesInBlock))
            {
                it->second -= samplesInBlock;
                ++it;
                continue;
            }

            triggerStep (it->first, static_cast<int> (it->second), samplesInBlock,
                         samplesPerStep, midiMessages);
            it = pendingSwingTriggers.erase (it);
        }

        double triggerOffset = (stepTimer <= 1.0e-9) ? 0.0 : (samplesPerStep - stepTimer);
        const float probValue = fxProbValue.load (std::memory_order_relaxed);
        const float swingFraction = fxSwingFraction.load (std::memory_order_relaxed);

        while (triggerOffset < static_cast<double> (samplesInBlock))
        {
            const int numSteps = pattern.getNumSteps();
            const int nextStep = (currentStep.load (std::memory_order_relaxed) + 1) % numSteps;
            currentStep.store (nextStep, std::memory_order_relaxed);

            // Probability: sometimes skip the whole step.
            if (probValue < 1.0f && nextRand01() >= probValue)
            {
                triggerOffset += samplesPerStep;
                continue;
            }

            // Swing: odd 16th steps fire late within their slot. When the
            // delayed position falls past the block end, defer the note to
            // the next block instead of smearing its timing.
            double offset = triggerOffset;
            if (swingFraction > 0.0 && (nextStep % 2) == 1)
                offset += swingFraction * samplesPerStep;

            if (offset >= static_cast<double> (samplesInBlock))
                pendingSwingTriggers.push_back ({ nextStep, offset - samplesInBlock });
            else
                triggerStep (nextStep, static_cast<int> (offset), samplesInBlock,
                             samplesPerStep, midiMessages);

            triggerOffset += samplesPerStep;
        }

        stepTimer = std::fmod (stepTimer + static_cast<double> (samplesInBlock), samplesPerStep);
    }

    // Audio output: the built-in preview synth (silence when disabled).
    // renderNextBlock parses the MIDI buffer itself and schedules note events
    // sample-accurately within the block.
    buffer.clear();

    if (samplesInBlock > 0)
    {
        updatePreviewParameters();

        if (previewEnabled.load (std::memory_order_relaxed))
            previewSynth.renderNextBlock (buffer, midiMessages, 0, samplesInBlock);
    }
}

void IHaveNoIdeasProcessor::processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    // Bypass = silence from the built-in synth; MIDI events pass through untouched.
    buffer.clear();
}

void IHaveNoIdeasProcessor::resetSequencePhase()
{
    stepTimer = 0.0;
    currentStep.store (-1, std::memory_order_relaxed); // first trigger advances to step 0
    lastPpqPosition = -1.0;
    pendingSwingTriggers.clear();
}

void IHaveNoIdeasProcessor::triggerStep (int stepIndex, int offsetInSamples, int samplesInBlock,
                                         double samplesPerStep, juce::MidiBuffer& out) noexcept
{
    currentStep.store (stepIndex, std::memory_order_relaxed);

    const juce::SpinLock::ScopedLockType lock (patternLock);

    // Musical effects, read once per step.
    const int octave = fxOctaveValue.load (std::memory_order_relaxed);
    const float gateMult = fxGateValue.load (std::memory_order_relaxed);
    const float velMult = fxVelValue.load (std::memory_order_relaxed);
    const float humanDepth = fxHumanValue.load (std::memory_order_relaxed);

    // Pitch range filter (choice indices; index 0 = off on either side).
    static constexpr int rangeLowPitches[6]  { -1, 24, 28, 32, 36, 40 };
    static constexpr int rangeHighPitches[8] { 128, 36, 40, 44, 48, 52, 56, 60 };

    const int rangeLow = rangeLowPitches[juce::jlimit (0, 5, fxRangeLowValue.load (std::memory_order_relaxed))];
    const int rangeHigh = rangeHighPitches[juce::jlimit (0, 7, fxRangeHighValue.load (std::memory_order_relaxed))];
    const bool rangeActive = rangeLow <= rangeHigh;

    for (const auto& note : pattern.getNotesForStep (stepIndex))
    {
        // Octave shift, then range filter.
        const int pitch = note.pitch + octave * 12;
        if (pitch < 0 || pitch > 127)
            continue;
        if (rangeActive && (pitch < rangeLow || pitch > rangeHigh))
            continue;

        // Velocity: scale, then humanize.
        float velocity = note.velocity * velMult;
        if (humanDepth > 0.0f)
            velocity += (nextRand01() * 2.0f - 1.0f) * humanDepth;

        // Keep velocity above 0 - a MIDI note-on with velocity 0 means note-off.
        velocity = juce::jlimit (0.01f, 1.0f, velocity);

        // Gate macro.
        const float gate = juce::jlimit (0.05f, 1.0f, note.gate * gateMult);

        // Monophonic retrigger: cut the previous note on the same pitch first.
        if (auto it = std::find (activeNotes.begin(), activeNotes.end(), pitch);
            it != activeNotes.end())
        {
            out.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), offsetInSamples);
            activeNotes.erase (it);
        }

        out.addEvent (juce::MidiMessage::noteOn (midiChannel, pitch, velocity), offsetInSamples);
        activeNotes.push_back (pitch);

        const int offAt = offsetInSamples + static_cast<int> (std::lround (gate * samplesPerStep));
        if (offAt < samplesInBlock)
        {
            out.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), offAt);

            // The note ends inside this block — it is not sounding anymore.
            if (auto it = std::find (activeNotes.begin(), activeNotes.end(), pitch);
                it != activeNotes.end())
                activeNotes.erase (it);
        }
        else
            pendingNoteOffs.push_back (pitch);
    }
}

void IHaveNoIdeasProcessor::silenceEverything (juce::MidiBuffer& out) noexcept
{
    for (const auto pitch : activeNotes)
        out.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), 0);

    activeNotes.clear();
}

void IHaveNoIdeasProcessor::updatePreviewParameters() noexcept
{
    if (const auto* v = apvts.getRawParameterValue (paramPreviewEnabled))
        previewEnabled.store (v->load (std::memory_order_relaxed) > 0.5f, std::memory_order_relaxed);

    if (const auto* v = apvts.getRawParameterValue (paramPreviewLevel))
        previewLevel.store (v->load (std::memory_order_relaxed), std::memory_order_relaxed);

    if (const auto* v = apvts.getRawParameterValue (paramPreviewCutoff))
        previewCutoff.store (v->load (std::memory_order_relaxed), std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::updateFxParameters() noexcept
{
    const auto read = [this] (const char* id) -> float
    {
        if (const auto* v = apvts.getRawParameterValue (id))
            return v->load (std::memory_order_relaxed);
        return 0.0f;
    };

    fxSwingFraction.store (juce::jlimit (0.0f, 0.5f, read (paramFxSwing) / 100.0f * 0.5f),
                           std::memory_order_relaxed);
    fxGateValue.store (juce::jlimit (0.05f, 2.0f, read (paramFxGate) / 100.0f),
                       std::memory_order_relaxed);
    fxVelValue.store (juce::jlimit (0.0f, 2.0f, read (paramFxVelAmount) / 100.0f),
                      std::memory_order_relaxed);
    fxHumanValue.store (juce::jlimit (0.0f, 0.5f, read (paramFxHumanize) / 100.0f * 0.25f),
                        std::memory_order_relaxed);
    fxProbValue.store (juce::jlimit (0.0f, 1.0f, read (paramFxProbability) / 100.0f),
                       std::memory_order_relaxed);

    if (const auto* v = apvts.getRawParameterValue (paramFxOctave))
        fxOctaveValue.store (juce::jlimit (-4, 4, static_cast<int> (std::lround (v->load (std::memory_order_relaxed)))),
                             std::memory_order_relaxed);

    if (const auto* v = apvts.getRawParameterValue (paramFxRangeLow))
        fxRangeLowValue.store (juce::jlimit (0, 5, static_cast<int> (std::lround (v->load (std::memory_order_relaxed)))),
                               std::memory_order_relaxed);

    if (const auto* v = apvts.getRawParameterValue (paramFxRangeHigh))
        fxRangeHighValue.store (juce::jlimit (0, 7, static_cast<int> (std::lround (v->load (std::memory_order_relaxed)))),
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
    return 0.0;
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
    writeStateTo (destData);
}

void IHaveNoIdeasProcessor::writeStateTo (juce::MemoryBlock& destData)
{
    const juce::SpinLock::ScopedLockType lock (patternLock);

    juce::DynamicObject::Ptr root (new juce::DynamicObject());
    root->setProperty ("pattern", pattern.toJson());
    root->setProperty ("params", apvts.state.createXml()->toString());
    root->setProperty ("generation", storyGeneration.load (std::memory_order_relaxed));

    juce::MemoryOutputStream stream (destData, true);
    stream.writeString (juce::JSON::toString (juce::var (root.get()), true));
}

void IHaveNoIdeasProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    // While loading, the Steps parameter listener must not rebuild the pattern
    // out from under the state we are about to restore.
    isLoadingState.store (true, std::memory_order_relaxed);

    juce::MemoryInputStream stream (data, static_cast<size_t> (sizeInBytes), false);
    const auto json = stream.readString();

    auto parsed = juce::JSON::parse (json);
    auto* obj = parsed.getDynamicObject();

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (obj != nullptr && obj->hasProperty ("pattern"))
        {
            if (! pattern.fromJson (obj->getProperty ("pattern").toString()))
                pattern = ihni::makeDemoPattern();
        }
        else if (! pattern.fromJson (json)) // M0 legacy state: plain pattern JSON
        {
            pattern = ihni::makeDemoPattern();
        }

        patternVersion.fetch_add (1, std::memory_order_relaxed);
    }

    if (obj != nullptr && obj->hasProperty ("generation"))
        storyGeneration.store (juce::jlimit (0, 1000000, (int) obj->getProperty ("generation")),
                               std::memory_order_relaxed);

    if (obj != nullptr && obj->hasProperty ("params"))
    {
        if (const auto xml = juce::XmlDocument::parse (obj->getProperty ("params").toString());
            xml != nullptr)
        {
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
        }
    }

    // Migrate/repair: the Steps parameter must match the loaded pattern
    // (older state versions stored a dropdown index instead of a length).
    syncStepsParameter();

    isLoadingState.store (false, std::memory_order_relaxed);
}

// ----------------------------------------------------------------------
// Engine access for the editor
// ----------------------------------------------------------------------
ihni::Pattern IHaveNoIdeasProcessor::snapshotPattern() const
{
    const juce::SpinLock::ScopedLockType lock (patternLock);
    return pattern;
}

void IHaveNoIdeasProcessor::toggleNoteAt (int stepIndex, int pitch)
{
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        pattern.toggleNote (stepIndex, pitch);
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::clearPitchEverywhere (int pitch)
{
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        pattern.clearPitch (pitch);
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::addNoteAt (int stepIndex, int pitch)
{
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (! pattern.hasNoteAt (stepIndex, pitch))
            pattern.addNote (stepIndex, pitch, 0.85f);
        else
            return;
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::removeNoteAt (int stepIndex, int pitch)
{
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (! pattern.removeNote (stepIndex, pitch))
            return;
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

// ----------------------------------------------------------------------
// Generation + undo (message thread)
// ----------------------------------------------------------------------
void IHaveNoIdeasProcessor::pushUndo()
{
    const juce::SpinLock::ScopedLockType lock (patternLock);
    pushUndoStateLocked();
}

void IHaveNoIdeasProcessor::pushUndoStateLocked()
{
    undoStack.push_back (pattern.toJson());

    if (undoStack.size() > maxUndoHistory)
        undoStack.erase (undoStack.begin());
}

void IHaveNoIdeasProcessor::undoPattern()
{
    if (undoStack.empty())
        return;

    const auto json = undoStack.back();
    undoStack.pop_back();

    int restoredSteps = 0;
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (! pattern.fromJson (json))
            pattern = ihni::makeDemoPattern();

        restoredSteps = pattern.getNumSteps();
    }

    // Keep the Steps dropdown in sync with the restored pattern length.
    if (auto* v = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (paramPatternSteps)))
        v->setValueNotifyingHost (v->convertTo0to1 (static_cast<float> (restoredSteps)));

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

ihni::GenerateOptions IHaveNoIdeasProcessor::currentGenerateOptions() const
{
    const auto readChoice = [this] (const char* id) -> int
    {
        if (const auto* v = apvts.getRawParameterValue (id))
            return juce::jlimit (0, 1000, static_cast<int> (std::lround (v->load (std::memory_order_relaxed))));
        return 0;
    };

    ihni::GenerateOptions opts;
    opts.root = juce::jlimit (0, 11, readChoice (paramGenRoot));
    opts.scaleIndex = ihni::clampScaleIndex (readChoice (paramGenScale));
    opts.intensity = juce::jlimit (0, 2, readChoice (paramGenIntensity));
    opts.generation = storyGeneration.load (std::memory_order_relaxed);
    opts.style = ihni::findStyleByIndex (readChoice (paramGenStyle));
    return opts;
}

const ihni::StylePreset* IHaveNoIdeasProcessor::getCurrentStylePreset() const
{
    if (const auto* v = apvts.getRawParameterValue (paramGenStyle))
        return ihni::findStyleByIndex (static_cast<int> (std::lround (v->load (std::memory_order_relaxed))));

    return nullptr;
}

void IHaveNoIdeasProcessor::syncStepsParameter()
{
    int steps = 0;
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        steps = pattern.getNumSteps();
    }

    if (auto* v = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (paramPatternSteps)))
        v->setValueNotifyingHost (v->convertTo0to1 (static_cast<float> (steps)));
}

void IHaveNoIdeasProcessor::applyStylePreset (int styleIndex)
{
    const auto& styles = ihni::getStyleList();
    const int index = ihni::clampStyleIndex (styleIndex);

    if (index <= 0 || index >= static_cast<int> (styles.size()))
        return; // "Off": nothing to apply, settings stay as they are

    const auto& preset = styles[static_cast<size_t> (index)];

    pushUndo();

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        pattern.prepare (preset.steps); // fresh empty canvas of the right length
    }

    // Push the preset's settings into the parameters; the editor dropdowns
    // follow automatically through their attachments.
    const auto setChoice = [this] (const char* id, int value)
    {
        if (auto* v = dynamic_cast<juce::AudioParameterChoice*> (apvts.getParameter (id)))
            v->setValueNotifyingHost (v->convertTo0to1 (static_cast<float> (value)));
    };

    setChoice (paramGenRoot, preset.root);
    setChoice (paramGenScale, preset.scaleIndex);
    setChoice (paramGenIntensity, preset.intensity);

    // Length parameter: the pattern is already prepared, so the listener
    // will see "no change" and stay quiet.
    if (auto* v = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (paramPatternSteps)))
        v->setValueNotifyingHost (v->convertTo0to1 (static_cast<float> (preset.steps)));

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::randomizePattern()
{
    const auto opts = currentGenerateOptions();

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        pushUndoStateLocked();
        ihni::randomizePattern (pattern, rng, opts);
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::evolvePattern()
{
    const auto opts = currentGenerateOptions();

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        pushUndoStateLocked();
        ihni::evolvePattern (pattern, rng, opts);
    }

    storyGeneration.fetch_add (1, std::memory_order_relaxed);
    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::clearPattern()
{
    {
        const juce::SpinLock::ScopedLockType lock (patternLock);
        pushUndoStateLocked();
        pattern.clear();
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::randomizePatternExtend()
{
    const auto opts = currentGenerateOptions();

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (pattern.getNumSteps() >= ihni::Pattern::maxSteps)
            return;

        pushUndoStateLocked();
        ihni::randomizePatternExtend (pattern, rng, opts);
    }

    syncStepsParameter();
    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

void IHaveNoIdeasProcessor::progressPatternExtend()
{
    const auto opts = currentGenerateOptions();

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (pattern.getNumSteps() >= ihni::Pattern::maxSteps)
            return;

        pushUndoStateLocked();
        ihni::progressPattern (pattern, rng, opts);
    }

    syncStepsParameter();
    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

int IHaveNoIdeasProcessor::getPatternNumSteps() const
{
    const juce::SpinLock::ScopedLockType lock (patternLock);
    return pattern.getNumSteps();
}

int IHaveNoIdeasProcessor::getSelectedRoot() const
{
    if (const auto* v = apvts.getRawParameterValue (paramGenRoot))
        return juce::jlimit (0, 11, static_cast<int> (std::lround (v->load (std::memory_order_relaxed))));
    return 0;
}

int IHaveNoIdeasProcessor::getSelectedScaleIndex() const
{
    if (const auto* v = apvts.getRawParameterValue (paramGenScale))
        return ihni::clampScaleIndex (static_cast<int> (std::lround (v->load (std::memory_order_relaxed))));
    return 0;
}

void IHaveNoIdeasProcessor::parameterChanged (const juce::String& parameterID, float newValue)
{
    if (isLoadingState.load (std::memory_order_relaxed))
        return;

    if (parameterID == paramGenStyle)
    {
        applyStylePreset (static_cast<int> (std::lround (newValue)));
        return;
    }

    if (parameterID != paramPatternSteps)
        return;

    const int steps = juce::jlimit (1, ihni::Pattern::maxSteps, static_cast<int> (std::lround (newValue)));

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (pattern.getNumSteps() == steps)
            return;

        pushUndoStateLocked();
        pattern.resizeAndWrap (steps); // keep the music: tile into the new length
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

// ----------------------------------------------------------------------
// User presets (message thread)
// ----------------------------------------------------------------------
juce::File IHaveNoIdeasProcessor::getPresetsDirectory()
{
    auto dir = juce::File::getSpecialLocation (juce::File::SpecialLocationType::userApplicationDataDirectory)
                   .getChildFile ("Cannabit")
                   .getChildFile ("I Have No Ideas")
                   .getChildFile ("Presets");

    dir.createDirectory();
    return dir;
}

juce::String IHaveNoIdeasProcessor::sanitizePresetName (const juce::String& raw)
{
    juce::String out;

    for (const auto c : raw)
    {
        const bool isBad = c == '<' || c == '>' || c == ':' || c == '"' || c == '/'
                        || c == '\\' || c == '|' || c == '?' || c == '*' || c == '.';
        out << (isBad ? '_' : c);
    }

    out = out.trim();
    return out.isEmpty() ? juce::String ("Preset") : out;
}

juce::StringArray IHaveNoIdeasProcessor::getUserPresetNames()
{
    juce::StringArray names;

    const auto files = getPresetsDirectory().findChildFiles (juce::File::findFiles, "*.json");

    for (const auto& file : files)
        names.add (file.getFileNameWithoutExtension());

    names.sort (false);
    return names;
}

void IHaveNoIdeasProcessor::saveUserPreset (const juce::String& name)
{
    const auto clean = sanitizePresetName (name);
    if (clean.isEmpty())
        return;

    juce::MemoryBlock state;
    writeStateTo (state);

    getPresetsDirectory().getChildFile (clean + ".json").replaceWithData (state.getData(), state.getSize());
}

bool IHaveNoIdeasProcessor::loadUserPreset (const juce::String& name)
{
    const auto file = getPresetsDirectory().getChildFile (sanitizePresetName (name) + ".json");
    if (! file.existsAsFile())
        return false;

    // Pattern-level undo before a preset replaces everything.
    pushUndo();

    juce::MemoryBlock data;
    if (! file.loadFileAsData (data))
        return false;

    setStateInformation (data.getData(), static_cast<int> (data.getSize()));
    return true;
}

void IHaveNoIdeasProcessor::deleteUserPreset (const juce::String& name)
{
    getPresetsDirectory().getChildFile (sanitizePresetName (name) + ".json").deleteFile();
}

// ----------------------------------------------------------------------
// Plugin instantiation
// ----------------------------------------------------------------------
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new IHaveNoIdeasProcessor();
}