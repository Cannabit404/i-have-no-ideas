#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include "Generator.h"
#include "Pattern.h"
#include "Scale.h"
#include "StylePresets.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>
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
                              public juce::AudioProcessorValueTreeState::Listener,
                              private juce::Timer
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

    // Keep the double-precision overloads of the base class visible.
    using juce::AudioProcessor::processBlock;
    using juce::AudioProcessor::processBlockBypassed;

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

    /** Follows the Pattern Length and Style parameters. The host may call this
     *  from the audio thread (automation while playing): the work is then
     *  handed to the message thread. A new Style is never applied in here, on
     *  any thread: it is noted and applied by applyPendingParameterChanges(). */
    void parameterChanged (const juce::String& parameterID, float newValue) override;

    /** Message thread. Does at once what the processor's timer does a moment
     *  later anyway: applies a Style (or Pattern Length) change that was only
     *  noted when it arrived, and finishes a state load made by a host thread.
     *  Every edit below calls it first, so edits and parameter changes take
     *  effect in the order they were made. For callers that set the Style
     *  parameter and need its settings (root, scale, strength, length) in
     *  place before the timer has run. Until then the Style is only noted: a
     *  root, scale, strength or length the host sets in that time is replaced
     *  when the style is applied, and a state saved in that time holds the
     *  new Style with the settings from before (saving does not call this,
     *  and loading such a state does not apply the style). */
    void applyPendingParameterChanges();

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
    void randomizePatternExtend(); // Random+: one more beat, freshly randomized
    void progressPatternExtend();  // Progress: one more beat, developed further
    int getPatternNumSteps() const;

    /** Tiles the music into the new length and updates the Pattern Length
     *  parameter. Length changes that follow each other with no other edit in
     *  between count as one undoable edit and always tile the pattern as it
     *  was before the first of them (16 -> 8 -> 16 gives the original back). */
    void setPatternLength (int steps);

    int getStoryGeneration() const noexcept { return storyGeneration.load (std::memory_order_relaxed); }
    int getSelectedRoot() const;
    int getSelectedScaleIndex() const;
    const ihni::StylePreset* getCurrentStylePreset() const;

    // User presets (message thread): full state snapshots on disk.
    static juce::String sanitizePresetName (const juce::String& name);
    static void setPresetsDirectoryOverride (const juce::File& dir); // tests only; a default File restores the normal location
    static juce::File getPresetsDirectory();
    juce::StringArray getUserPresetNames();
    bool userPresetExists (const juce::String& name) const; // saving under this name would overwrite a file
    juce::String suggestUserPresetName() const;             // first unused "Pattern N"
    bool saveUserPreset (const juce::String& name);
    bool loadUserPreset (const juce::String& name);
    bool deleteUserPreset (const juce::String& name);

    juce::AudioProcessorValueTreeState& getAPVTS() noexcept { return apvts; }

    int getCurrentStep() const noexcept { return currentStep.load (std::memory_order_relaxed); }
    bool getIsTransportPlaying() const noexcept { return isTransportPlaying.load (std::memory_order_relaxed); }
    int getPatternVersion() const noexcept { return patternVersion.load (std::memory_order_relaxed); }

private:
    /** One undo step: the pattern, plus the parameters when the edit changed those too. */
    struct UndoSnapshot
    {
        juce::String patternJson;
        int generation = 0;
        std::vector<std::pair<juce::String, float>> parameters;
    };

    /** A state blob that has been read and checked but not applied yet. */
    struct LoadedState
    {
        ihni::Pattern pattern;
        bool hasGeneration = false;
        int generation = 0;
        bool hasParameters = false;
        juce::ValueTree parameters;
    };

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    void timerCallback() override; // message thread: applies what parameterChanged() and state loads left to do

    // Audio thread:
    void resetSequencePhase();
    void playSequence (const juce::AudioPlayHead::PositionInfo* position, int samplesInBlock,
                       juce::MidiBuffer& out) noexcept;
    void triggerStep (std::int64_t stepNumber, int offsetInSamples, double samplesPerStep,
                      double swingFraction, bool playNotes, juce::MidiBuffer& out) noexcept;
    void endSoundingNotes (int latestSample, juce::MidiBuffer& out) noexcept;
    void sendDueNoteOffs (int samplesInBlock, juce::MidiBuffer& out) noexcept;
    void silenceEverything (juce::MidiBuffer& out) noexcept;
    void renderPreview (juce::AudioBuffer<float>& buffer, const juce::MidiBuffer& midi, int samplesInBlock) noexcept;
    void updatePreviewParameters() noexcept;
    void updateFxParameters() noexcept;
    std::uint64_t nextRand64() noexcept;   // audio thread only
    float nextRand01() noexcept;     // audio thread only

    // Message side (editLock held unless noted):
    bool isMessageThread() const noexcept;
    void publishPattern();                 // hands the edited pattern to the audio thread
    void notifyHostOfEdit();               // no lock needed
    UndoSnapshot makeUndoSnapshot() const;
    void pushUndoSnapshot (UndoSnapshot snapshot);
    void addParameterToSnapshot (UndoSnapshot& snapshot, const juce::String& id) const;
    void setParameterFromCode (const juce::String& id, float value);
    ihni::GenerateOptions currentGenerateOptions() const;
    void syncStepsParameter(); // pushes the pattern length into the Steps parameter
    void resizePatternTo (int steps);
    void applyStepsParameter();
    void applyStyleParameter();
    void applyStyle (int styleIndex, int previousStyleIndex);
    juce::String createStateJson();        // takes its own locks
    bool parseState (const void* data, int sizeInBytes, LoadedState& result) const; // no lock needed
    void applyLoadedState (LoadedState& loaded, bool clearUndoHistory);            // takes its own locks
    static juce::File getPresetFile (const juce::String& name);

    // The pattern exists twice. `pattern` is the one all editing works on; it
    // is guarded by editLock, which the audio thread never takes. The audio
    // thread reads its own copy, `audioPattern`, under patternLock, and that
    // lock is only ever held for a swap or for copying one step's notes.
    ihni::Pattern pattern;
    std::unique_ptr<ihni::Pattern> audioPattern;
    juce::CriticalSection editLock;
    juce::SpinLock patternLock;
    std::atomic<int> patternVersion { 0 };
    std::atomic<int> patternNumSteps { ihni::Pattern::defaultNumSteps };

    juce::AudioProcessorValueTreeState apvts;

    // Undo history (message thread only).
    std::vector<UndoSnapshot> undoStack;
    static constexpr size_t maxUndoHistory = 48;

    // A run of Pattern Length changes is one edit (guarded by editLock).
    ihni::Pattern lengthEditBase;
    bool lengthEditActive = false;
    int lengthEditVersion = 0;

    // Stands in for the message thread in tools that run without a message loop.
    const juce::Thread::ThreadID constructionThread = juce::Thread::getCurrentThreadId();

    int lastStyleIndex = 0;     // message thread only: the style the settings were last applied for
    int listenerMuteDepth = 0;  // message thread only: > 0 while we set parameters ourselves

    // Work that was noted where it could not be done: on another thread, or
    // inside the host's call that changed the Style parameter.
    std::atomic<bool> stepsParameterChanged { false };
    std::atomic<bool> styleParameterChanged { false };
    std::atomic<bool> stateLoadedOffMessageThread { false };
    juce::CriticalSection offThreadLoadLock;
    std::atomic<juce::Thread::ThreadID> offThreadLoader { nullptr };

    juce::Random rng; // message thread only (generators)
    std::atomic<int> storyGeneration { 0 };

    // Built-in preview synth
    /** juce::Synthesiser picks the voice to steal with a scratch array that it
     *  frees and regrows on every steal; this one chooses without allocating. */
    class PreviewSynth : public juce::Synthesiser
    {
    protected:
        juce::SynthesiserVoice* findVoiceToSteal (juce::SynthesiserSound* soundToPlay,
                                                  int midiChannel, int midiNoteNumber) const override;
    };

    PreviewSynth previewSynth;
    std::atomic<bool>  previewEnabled { true };
    std::atomic<float> previewLevel { 0.7f };
    std::atomic<float> previewCutoff { 3000.0f };

    std::atomic<int> currentStep { 0 };
    std::atomic<bool> isTransportPlaying { false };

    // Audio-thread-only playback state:
    double currentSampleRate = 0.0;
    bool wasPlaying = false;
    double expectedStepPos = 0.0;      // where the song position will be at the next block if nothing jumps (in steps)
    double lastHostStepPos = 0.0;      // the position the host gave for the previous playing block (in steps)
    double lastBlockLoopLength = 0.0;  // length of the host's loop if the previous block reached its end, otherwise 0 (in steps)
    std::int64_t nextStepNumber = 0;   // next step to fire, counted in 16ths from song position 0
    bool previewWasEnabled = true;

    // Sounding notes: samples from the start of the current block until the
    // note-off of each pitch, or noNoteSounding. One note per pitch, so the
    // table can never grow. A note also ends where the next step begins, if
    // that comes first; a full-length note is ended that way.
    static constexpr int noNoteSounding = -1;
    std::array<int, 128> noteOffCountdown;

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

    static constexpr int midiChannel = 1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (IHaveNoIdeasProcessor)
};
