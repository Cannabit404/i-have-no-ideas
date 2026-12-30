#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "Pattern.h"
#include "Scale.h"

#include <memory>

class IHaveNoIdeasProcessor;

namespace ihni
{
/**
 * The step/pitch grid: a mini piano roll.
 *
 *  - left click / drag: paint notes (a stroke adds or removes based on the
 *    first cell it touches)
 *  - right click: clear the whole pitch row
 *  - hover: the cell under the mouse is highlighted, so you always see
 *    exactly where a click lands
 *
 * Hit-testing and painting share one float-based cell mapping, so clicks
 * always land in the cell that is drawn there — including at the very edges.
 */
class PatternGridComponent : public juce::Component, public juce::Timer
{
public:
    explicit PatternGridComponent (IHaveNoIdeasProcessor& processorIn);

    void paint (juce::Graphics&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void timerCallback() override;

private:
    static constexpr int minPitch = 24; // C1
    static constexpr int maxPitch = 60; // C4

    static constexpr int leftGutter = 34;
    static constexpr int topMargin = 18;
    static constexpr int rightMargin = 6;
    static constexpr int bottomMargin = 6;

    juce::Rectangle<int> getGridBounds() const;
    void refreshPatternCache();
    bool pointToCell (juce::Point<float> p, int& stepIndex, int& pitch) const;
    void applyStrokeCell (int stepIndex, int pitch);
    void updateHover (juce::Point<int> p);

    IHaveNoIdeasProcessor& processor;

    // The pattern is only re-copied from the processor when it changes.
    ihni::Pattern cachedPattern;
    int cachedVersion = -1;

    // Paint stroke state.
    bool strokeActive = false;
    bool strokeEraseMode = false; // true = remove notes, false = add notes
    int lastStrokeStep = -1;
    int lastStrokePitch = -1;

    // Hover highlight.
    int hoverStep = -1;
    int hoverPitch = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PatternGridComponent)
};

/**
 * The plugin editor window: toolbar with buttons and dropdowns on top,
 * piano roll in the middle, FX row, status strip at the bottom. Resizable
 * between 760x420 and 1920x1200 (corner resizer + host resizing).
 */
class PluginEditor : public juce::AudioProcessorEditor, public juce::Timer
{
public:
    explicit PluginEditor (IHaveNoIdeasProcessor& audioProcessor);

    void paint (juce::Graphics&) override;
    void resized() override;
    void timerCallback() override;
    bool keyPressed (const juce::KeyPress&) override;

private:
    void refreshPresetCombo();
    void openSavePanel();
    void closeSavePanel();
    void savePresetFromPanel();
    void layoutSavePanel();
    juce::Rectangle<int> getSavePanelBounds() const;

    IHaveNoIdeasProcessor& ownerProcessor;
    PatternGridComponent grid;

    // Toolbar row 1: actions.
    juce::TextButton randomizeButton { "Randomize" };
    juce::TextButton evolveButton { "Evolve" };
    juce::TextButton undoButton { "Undo" };
    juce::TextButton clearButton { "Clear" };
    juce::ToggleButton previewToggle { "Preview" };

    // Preset management (row 1, between the actions and the preview toggle).
    juce::ComboBox presetCombo;
    juce::TextButton savePresetButton { "Save" };
    juce::TextButton deletePresetButton { "Del" };

    // Inline save panel (overlay while open).
    class PanelBackground : public juce::Component
    {
    public:
        std::function<void()> onBackgroundClick;
        void mouseDown (const juce::MouseEvent&) override { if (onBackgroundClick) onBackgroundClick(); }
    };

    PanelBackground savePanelBg;
    juce::Component savePanelBox; // swallows clicks inside the panel
    juce::Label savePanelTitle;
    juce::TextEditor presetNameEditor;
    juce::TextButton savePanelOkButton { "Save" };
    juce::TextButton savePanelCancelButton { "Cancel" };
    bool savePanelOpen = false;

    // Toolbar row 2: generation options.
    juce::Label styleLabel;
    juce::ComboBox styleCombo;
    juce::Label rootLabel;
    juce::ComboBox rootCombo;
    juce::Label scaleLabel;
    juce::ComboBox scaleCombo;
    juce::Label intensityLabel;
    juce::ComboBox intensityCombo;
    juce::Label stepsLabel;
    juce::ComboBox stepsCombo;

    // FX row: musical effects applied at trigger time.
    juce::Label swingLabel, gateLabel, velLabel, humanLabel, probLabel, octaveLabel;
    juce::Slider swingSlider, gateSlider, velSlider, humanSlider, probSlider, octaveSlider;
    juce::Label rangeLowLabel, rangeHighLabel;
    juce::ComboBox rangeLowCombo, rangeHighCombo;

    // Parameter bindings — declared after the controls so they are destroyed
    // first and never touch a dead widget.
    std::unique_ptr<juce::ComboBoxParameterAttachment> styleAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> rootAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> scaleAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> intensityAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> stepsAttachment;
    std::unique_ptr<juce::ButtonParameterAttachment> previewAttachment;
    std::unique_ptr<juce::SliderParameterAttachment> swingAttachment, gateAttachment, velAttachment;
    std::unique_ptr<juce::SliderParameterAttachment> humanAttachment, probAttachment, octaveAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> rangeLowAttachment, rangeHighAttachment;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginEditor)
};
} // namespace ihni