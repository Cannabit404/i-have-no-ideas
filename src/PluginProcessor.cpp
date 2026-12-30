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
        midiMessages.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), 0);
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

        const double bpm = juce::jmin (position->getBpm().orFallback (120.0), 600.0);
        const double ppq = position->getPpqPosition().orFallback (0.0);
        const double samplesPerBeat = getSampleRate() * 60.0 / bpm;
        const double samplesPerStep = samplesPerBeat / ihni::Pattern::stepsPerBeat;

        // Transport started, looped backwards or seeked: restart the sequence from step 0.
        if (! wasPlaying || ppq < lastPpqPosition - 1.0e-4 || std::abs (ppq - lastPpqPosition) > 4.0)
        {
            resetSequencePhase();
            wasPlaying = true;
        }
        lastPpqPosition = ppq;

        // A trigger is due when the accumulated time crosses a multiple of samplesPerStep.
        double triggerOffset = (stepTimer <= 1.0e-9) ? 0.0 : (samplesPerStep - stepTimer);

        while (triggerOffset < static_cast<double> (samplesInBlock))
        {
            const int numSteps = pattern.getNumSteps();
            const int nextStep = (currentStep.load (std::memory_order_relaxed) + 1) % numSteps;
            triggerStep (nextStep, static_cast<int> (triggerOffset), samplesInBlock, samplesPerStep, midiMessages);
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
}

void IHaveNoIdeasProcessor::triggerStep (int stepIndex, int offsetInSamples, int samplesInBlock,
                                         double samplesPerStep, juce::MidiBuffer& out) noexcept
{
    currentStep.store (stepIndex, std::memory_order_relaxed);

    const juce::SpinLock::ScopedLockType lock (patternLock);

    for (const auto& note : pattern.getNotesForStep (stepIndex))
    {
        // Keep velocity above 0 - a MIDI note-on with velocity 0 means note-off.
        const float velocity = juce::jlimit (0.01f, 1.0f, note.velocity);

        // Monophonic retrigger: cut the previous note on the same pitch first.
        if (auto it = std::find (activeNotes.begin(), activeNotes.end(), note.pitch);
            it != activeNotes.end())
        {
            out.addEvent (juce::MidiMessage::noteOff (midiChannel, note.pitch), offsetInSamples);
            activeNotes.erase (it);
        }

        out.addEvent (juce::MidiMessage::noteOn (midiChannel, note.pitch, velocity), offsetInSamples);
        activeNotes.push_back (note.pitch);

        const int offAt = offsetInSamples + static_cast<int> (std::lround (note.gate * samplesPerStep));
        if (offAt < samplesInBlock)
            out.addEvent (juce::MidiMessage::noteOff (midiChannel, note.pitch), offAt);
        else
            pendingNoteOffs.push_back (note.pitch);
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

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramPatternSteps, "Pattern Length", juce::StringArray { "8", "16", "32", "64" }, 1));

    params.push_back (std::make_unique<juce::AudioParameterChoice> (
        paramGenStyle, "Style", ihni::getStyleNames(), 0));

    return { params.begin(), params.end() };
}

// ----------------------------------------------------------------------
// State
// ----------------------------------------------------------------------
void IHaveNoIdeasProcessor::getStateInformation (juce::MemoryBlock& destData)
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

    {
        const juce::SpinLock::ScopedLockType lock (patternLock);

        if (! pattern.fromJson (json))
            pattern = ihni::makeDemoPattern();
    }

    // Keep the Steps dropdown in sync with the restored pattern length.
    if (auto* v = dynamic_cast<juce::AudioParameterChoice*> (apvts.getParameter (paramPatternSteps)))
    {
        const int index = stepsToChoiceIndex (pattern.getNumSteps());

        if (index >= 0 && index != v->getIndex())
            v->setValueNotifyingHost (v->convertTo0to1 ((float) index));
    }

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

int IHaveNoIdeasProcessor::stepsToChoiceIndex (int steps)
{
    return steps == 8 ? 0 : steps == 16 ? 1 : steps == 32 ? 2 : steps == 64 ? 3 : -1;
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

    const int stepsChoice = stepsToChoiceIndex (preset.steps);
    if (stepsChoice >= 0)
        setChoice (paramPatternSteps, stepsChoice); // no-op rebuild: pattern already prepared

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
        pattern.prepare (steps);
    }

    patternVersion.fetch_add (1, std::memory_order_relaxed);
}

// ----------------------------------------------------------------------
// Plugin instantiation
// ----------------------------------------------------------------------
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new IHaveNoIdeasProcessor();
}