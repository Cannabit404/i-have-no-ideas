#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include "Generator.h"
#include "Pattern.h"
#include "Scale.h"
#include "StylePresets.h"

#include <atomic>
#include <cstdint>
#include <vector>

/**
 * I Have No Ideas - a generative MIDI sequencer by Cannabit.
 *
 * Built as a VST3 *instrument* (not a MIDI effect): Ableton Live only accepts
 * instruments on MIDI tracks and routes an instrument's MIDI output bus to
 * other tracks. The sequenced pattern is emitted on the MIDI output bus
 * (route your synth track's "MIDI From" to this track), and a small built-in
 * preview synth makes patterns audible without any routing.
 */
class IHaveNoIdeasProcessor : public juce::AudioProcessor,
                              public juce::AudioProcessorValueTreeState::Listener
{
public:
    // Parameter IDs
    static constexpr auto paramPreviewEnabled = "previewEnabled";
    static constexpr auto paramPreviewLevel   = "previewLevel";
    static constexpr auto paramPreviewCutoff  = "previewCutoff";
    static constexpr auto paramGenRoot        = "genRoot";
    static constexpr auto paramGenScale       = "genScale";
    static constexpr auto paramGenIntensity   = "genIntensity";
    static constexpr auto paramPatternSteps   = "patternSteps";
    static constexpr auto paramGenStyle       = "genStyle";

    // Musical effects (applied at trigger time, non-destructive).
    static constexpr auto paramFxSwing        = "fxSwing";        // 0..60 %
    static constexpr auto paramFxGate         = "fxGate";         // 10..150 %
    static constexpr auto paramFxVelAmount    = "fxVelAmount";    // 0..150 %
    static constexpr auto paramFxHumanize     = "fxHumanize";     // 0..100 %
    static constexpr auto paramFxProbability  = "fxProbability";  // 0..100 %
    static constexpr auto paramFxOctave       = "fxOctave";       // -2..+2
    static constexpr auto paramFxRangeLow     = "fxRangeLow";     // choice index
    static constexpr auto paramFxRangeHigh    = "fxRangeHigh";    // choice index

    IHaveNoIdeasProcessor();
    ~IHaveNoIdeasProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;
    void processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;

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

    /** Rebuilds the pattern when the host changes the Steps dropdown. */
    void parameterChanged (const juce::String& parameterID, float newValue) override;

    // ------------------------------------------------------------------
    // Engine access for the editor (message thread)
    // ------------------------------------------------------------------
    ihni::Pattern snapshotPattern() const;

    void toggleNoteAt (int stepIndex, int pitch);
    void clearPitchEverywhere (int pitch);
    void addNoteAt (int stepIndex, int pitch);
    void removeNoteAt (int stepIndex, int pitch);

    // Generation + editing (message thread)
    void pushUndo();
    bool canUndo() const noexcept { return ! undoStack.empty(); }
    void undoPattern();
    void randomizePattern();
    void evolvePattern();
    void clearPattern();
    void applyStylePreset (int styleIndex);
    void randomizePatternExtend(); // Random+: one more bar, freshly randomized
    void progressPatternExtend();  // Progress: one more bar, developed further
    int getPatternNumSteps() const;

    int getStoryGeneration() const noexcept { return storyGeneration.load (std::memory_order_relaxed); }
    int getSelectedRoot() const;
    int getSelectedScaleIndex() const;
    const ihni::StylePreset* getCurrentStylePreset() const;

    // User presets (message thread): full state snapshots on disk.
    static juce::File getPresetsDirectory();
    juce::StringArray getUserPresetNames();
    void saveUserPreset (const juce::String& name);
    bool loadUserPreset (const juce::String& name);
    void deleteUserPreset (const juce::String& name);

    juce::AudioProcessorValueTreeState& getAPVTS() noexcept { return apvts; }

    int getCurrentStep() const noexcept { return currentStep.load (std::memory_order_relaxed); }
    bool getIsTransportPlaying() const noexcept { return isTransportPlaying.load (std::memory_order_relaxed); }
    int getPatternVersion() const noexcept { return patternVersion.load (std::memory_order_relaxed); }

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    void resetSequencePhase();
    void triggerStep (int stepIndex, int offsetInSamples, int samplesInBlock,
                      double samplesPerStep, juce::MidiBuffer& out) noexcept;
    void silenceEverything (juce::MidiBuffer& out) noexcept;
    void updatePreviewParameters() noexcept;
    void updateFxParameters() noexcept;
    std::uint64_t nextRand64() noexcept;   // audio thread only
    float nextRand01() noexcept;     // audio thread only

    void pushUndoStateLocked(); // patternLock must be held
    ihni::GenerateOptions currentGenerateOptions() const;
    void syncStepsParameter(); // pushes the pattern length into the Steps parameter
    void writeStateTo (juce::MemoryBlock& destData);
    static juce::String sanitizePresetName (const juce::String& name);

    ihni::Pattern pattern;
    mutable juce::SpinLock patternLock;
    std::atomic<int> patternVersion { 0 };

    juce::AudioProcessorValueTreeState apvts;

    // Undo history (message thread only): pattern JSON snapshots.
    std::vector<juce::String> undoStack;
    static constexpr size_t maxUndoHistory = 48;

    juce::Random rng; // message thread only (generators)
    std::atomic<int> storyGeneration { 0 };
    std::atomic<bool> isLoadingState { false };

    // Built-in preview synth
    juce::Synthesiser previewSynth;
    std::atomic<bool>  previewEnabled { true };
    std::atomic<float> previewLevel { 0.7f };
    std::atomic<float> previewCutoff { 3000.0f };

    std::atomic<int> currentStep { 0 };
    std::atomic<bool> isTransportPlaying { false };

    // Audio-thread-only playback state:
    double stepTimer = 0.0;        // samples elapsed since the last step trigger
    double lastPpqPosition = -1.0; // host position at the previous block, for loop/seek detection
    bool wasPlaying = false;
    std::vector<int> activeNotes;      // pitches currently sounding
    std::vector<int> pendingNoteOffs;  // note-offs deferred across a block boundary
    std::vector<std::pair<int, double>> pendingSwingTriggers; // swung notes deferred across a block boundary

    // Musical effects state (atomics updated on the audio thread):
    std::atomic<float> fxSwingFraction { 0.0f }; // odd-step delay as a fraction of a step
    std::atomic<float> fxGateValue { 1.0f };     // gate multiplier
    std::atomic<float> fxVelValue { 1.0f };      // velocity multiplier
    std::atomic<float> fxHumanValue { 0.0f };    // max random velocity deviation
    std::atomic<float> fxProbValue { 1.0f };     // per-step play probability
    std::atomic<int>   fxOctaveValue { 0 };      // octave shift
    std::atomic<int>   fxRangeLowValue { 0 };    // choice index into rangeLowPitches
    std::atomic<int>   fxRangeHighValue { 0 };   // choice index into rangeHighPitches
    std::uint64_t fxCoinRngState = 0x2545F4914F6CDD1Dull; // xorshift state, audio thread only

    static constexpr int midiChannel = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (IHaveNoIdeasProcessor)
};