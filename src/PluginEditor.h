#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "Pattern.h"

class IHaveNoIdeasProcessor;

namespace ihni
{
/**
 * The step/pitch grid: a mini piano roll.
 * Left-click toggles a note, right-click clears the whole pitch row.
 */
class PatternGridComponent : public juce::Component, public juce::Timer
{
public:
    explicit PatternGridComponent (IHaveNoIdeasProcessor& processorIn);

    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void timerCallback() override;

private:
    static constexpr int minPitch = 24; // C1
    static constexpr int maxPitch = 60; // C4
    static constexpr int topMargin = 26;
    static constexpr int leftGutter = 38;
    static constexpr int rightMargin = 10;
    static constexpr int bottomMargin = 28;

    juce::Rectangle<int> getGridBounds() const;
    int getStepWidth (int numSteps) const;
    int getRowHeight() const;

    void refreshPatternCache();
    bool pointToCell (juce::Point<int> p, int& stepIndex, int& pitch) const;

    IHaveNoIdeasProcessor& processor;

    // The pattern is only re-copied from the processor when it changes.
    ihni::Pattern cachedPattern;
    int cachedVersion = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PatternGridComponent)
};

/** The plugin editor window. */
class PluginEditor : public juce::AudioProcessorEditor
{
public:
    explicit PluginEditor (IHaveNoIdeasProcessor& audioProcessor);

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    IHaveNoIdeasProcessor& ownerProcessor;
    PatternGridComponent grid;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginEditor)
};
} // namespace ihni