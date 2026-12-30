#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include "Pattern.h"

#include <atomic>
#include <vector>

/**
 * I Have No Ideas - a generative MIDI sequencer by Cannabit.
 *
 * M0 build: the processor runs a pattern in sync with the host transport and
 * emits it as MIDI. Randomize / evolve / style presets come in later milestones.
 */
class IHaveNoIdeasProcessor : public juce::AudioProcessor
{
public:
    IHaveNoIdeasProcessor();
    ~IHaveNoIdeasProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    const juce::String getName() const override;

    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram (int index) override;
    const juce::String getProgramName (int index) override;
    void changeProgramName (int index, const juce::String& newName) override;

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    // ------------------------------------------------------------------
    // Engine access for the editor (message thread)
    // ------------------------------------------------------------------
    ihni::Pattern snapshotPattern() const;
    void toggleNoteAt (int stepIndex, int pitch);
    void clearPitchEverywhere (int pitch);

    int getCurrentStep() const noexcept { return currentStep.load (std::memory_order_relaxed); }
    bool getIsTransportPlaying() const noexcept { return isTransportPlaying.load (std::memory_order_relaxed); }

private:
    void resetSequencePhase();
    void triggerStep (int stepIndex, int offsetInSamples, int samplesInBlock,
                      double samplesPerStep, juce::MidiBuffer& out) noexcept;
    void silenceEverything (juce::MidiBuffer& out) noexcept;

    ihni::Pattern pattern;
    mutable juce::SpinLock patternLock;

    std::atomic<int> currentStep { 0 };
    std::atomic<bool> isTransportPlaying { false };

    // Audio-thread-only playback state:
    double stepTimer = 0.0;        // samples elapsed since the last step trigger
    double lastPpqPosition = -1.0; // host position at the previous block, for loop/seek detection
    bool wasPlaying = false;
    std::vector<int> activeNotes;      // pitches currently sounding
    std::vector<int> pendingNoteOffs;  // note-offs deferred across a block boundary

    static constexpr int midiChannel = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (IHaveNoIdeasProcessor)
};