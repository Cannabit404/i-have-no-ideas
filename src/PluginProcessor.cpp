#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <algorithm>
#include <cmath>

IHaveNoIdeasProcessor::IHaveNoIdeasProcessor()
    : AudioProcessor (BusesProperties())
{
    pattern = ihni::makeDemoPattern();
}

IHaveNoIdeasProcessor::~IHaveNoIdeasProcessor() = default;

void IHaveNoIdeasProcessor::prepareToPlay (double, int)
{
    resetSequencePhase();
}

void IHaveNoIdeasProcessor::releaseResources()
{
}

bool IHaveNoIdeasProcessor::isBusesLayoutSupported (const BusesLayout&) const
{
    // We are a MIDI effect: only MIDI buses matter, any audio layout is fine.
    return true;
}

void IHaveNoIdeasProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    // M0: we are a pure generator - host MIDI input is ignored for now.
    // (midiMessages is both input and output in JUCE; whatever is left in it
    //  when we return is our MIDI output.)
    midiMessages.clear();

    const int samplesInBlock = buffer.getNumSamples();

    // Note-offs deferred because they crossed a block boundary fire at offset 0.
    for (const auto pitch : pendingNoteOffs)
        midiMessages.addEvent (juce::MidiMessage::noteOff (midiChannel, pitch), 0);
    pendingNoteOffs.clear();

    auto* playHead = getPlayHead();
    const auto position = playHead != nullptr ? playHead->getPosition() : std::nullopt;
    const bool isPlaying = position.hasValue() && position->getIsPlaying();

    if (! isPlaying)
    {
        silenceEverything (midiMessages);
        wasPlaying = false;
        resetSequencePhase();
        isTransportPlaying.store (false, std::memory_order_relaxed);
        return;
    }

    if (samplesInBlock <= 0)
        return;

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
    return true;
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
// State
// ----------------------------------------------------------------------
void IHaveNoIdeasProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    const juce::SpinLock::ScopedLockType lock (patternLock);
    const auto json = pattern.toJson();

    juce::MemoryOutputStream stream (destData, true);
    stream.writeString (json);
}

void IHaveNoIdeasProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    juce::MemoryInputStream stream (data, static_cast<size_t> (sizeInBytes), false);
    const auto json = stream.readString();

    const juce::SpinLock::ScopedLockType lock (patternLock);
    if (! pattern.fromJson (json))
        pattern = ihni::makeDemoPattern();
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
    const juce::SpinLock::ScopedLockType lock (patternLock);
    pattern.toggleNote (stepIndex, pitch);
}

void IHaveNoIdeasProcessor::clearPitchEverywhere (int pitch)
{
    const juce::SpinLock::ScopedLockType lock (patternLock);
    pattern.clearPitch (pitch);
}

// ----------------------------------------------------------------------
// Plugin instantiation
// ----------------------------------------------------------------------
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new IHaveNoIdeasProcessor();
}