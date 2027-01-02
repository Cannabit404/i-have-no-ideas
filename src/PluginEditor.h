#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "Pattern.h"
#include "Scale.h"

#include <functional>
#include <memory>

class IHaveNoIdeasProcessor;

namespace ihni
{
struct StylePreset;

/**
 * The step/pitch grid: a mini piano roll, high pitches at the top.
 *
 *  - left click / drag: paint notes (a stroke adds or removes based on the
 *    first cell it touches)
 *  - right click: clear the whole pitch row
 *  - mouse wheel: scroll the visible pitch window through the full range
 *    (wheel up = higher pitches)
 *  - Shift + wheel or a horizontal wheel: scroll sideways when the pattern is
 *    wider than the view
 *  - hover: the cell under the mouse is highlighted, so you always see
 *    exactly where a click lands
 *
 * Hit-testing and painting share one cell mapping (getCellBounds /
 * pointToCell), so clicks always land in the cell that is drawn there.
 * Only the visible grid reacts: the label gutter and the margins never edit.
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
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    void resized() override;
    void timerCallback() override;

    void setOctaveSpan (int octaves); // visible rows = octaves * 12

    // The view as it is painted and hit-tested.
    juce::Rectangle<int> getGridBounds() const;
    juce::Rectangle<float> getCellBounds (int stepIndex, int pitch) const;
    bool pointToCell (juce::Point<float> p, int& stepIndex, int& pitch) const;
    int getVisibleStepCount() const;
    int getFirstVisibleStep() const noexcept { return hScrollStep; }
    int getLowestVisiblePitch() const noexcept { return windowBottomPitch; }
    int getHighestVisiblePitch() const noexcept { return windowTopPitch(); }

private:
    static constexpr int fullMinPitch = 0;          // scrollable range: C-1 .. G9
    static constexpr int fullMaxPitch = 127;
    static constexpr int defaultBottomPitch = 24;   // C1
    static constexpr int minCellWidth = 24;         // px per step before horizontal scrolling

    static constexpr int leftGutter = 34;
    static constexpr int topMargin = 18;
    static constexpr int rightMargin = 6;
    static constexpr int bottomMargin = 6;

    // One notch of a Windows mouse wheel arrives as deltaY = 120 * 0.5 / 256;
    // this factor turns it into 4 rows (or steps). Smooth wheels and
    // trackpads deliver smaller deltas, which add up.
    static constexpr float wheelCellsPerUnit = 256.0f / 15.0f;

    // Timer ticks (30 Hz) the view stays put after the user scrolled sideways
    // or clicked, before it follows the playhead again.
    static constexpr int followHoldTicksAfterInput = 150;

    void refreshPatternCache();
    void applyStrokeCell (int stepIndex, int pitch);
    void applyStrokeLineTo (int stepIndex, int pitch);
    void updateHover (juce::Point<float> p);
    void refreshHover();
    void clampScroll();
    void repaintCell (int stepIndex, int pitch);
    void repaintStepColumn (int stepIndex);
    static int takeWholeCells (float& remainder, float delta);

    int windowRows() const { return octaveSpan * 12; }
    int windowTopPitch() const { return windowBottomPitch + windowRows() - 1; }
    float getCellWidth() const;
    float getCellHeight() const;

    IHaveNoIdeasProcessor& processor;

    // The pattern is only re-copied from the processor when it changes.
    ihni::Pattern cachedPattern;
    int cachedVersion = -1;

    // What the last repaint request was based on; the timer only repaints
    // when one of these differs from the processor.
    int shownStep = -1;
    int shownRoot = -1;
    int shownScaleIndex = -1;

    // View scroll state.
    int windowBottomPitch = defaultBottomPitch; // lowest visible pitch
    int octaveSpan = 3;                         // visible octaves (1..4)
    int hScrollStep = 0;                        // first visible step
    float wheelRemainderX = 0.0f;               // smooth-wheel accumulation, in steps
    float wheelRemainderY = 0.0f;               // smooth-wheel accumulation, in rows
    int followHoldTicks = 0;                    // > 0: do not follow the playhead yet

    // Paint stroke state.
    bool strokeActive = false;
    bool strokeEraseMode = false; // true = remove notes, false = add notes
    int lastStrokeStep = -1;
    int lastStrokePitch = -1;

    // Hover highlight.
    int hoverStep = -1;
    int hoverPitch = -1;
    juce::Point<float> lastMousePosition;
    bool mouseIsOver = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PatternGridComponent)
};

/**
 * The plugin editor window: toolbar with buttons and dropdowns on top,
 * FX row, piano roll in the middle, status strip at the bottom. Resizable
 * between 880x440 and 1920x1200 (corner resizer + host resizing).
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
    static constexpr int titleBarHeight = 26;
    static constexpr int toolRow1Height = 34;    // action buttons
    static constexpr int toolRow2Height = 30;    // option dropdowns
    static constexpr int fxRowHeight = 84;       // musical effects
    static constexpr int statusStripHeight = 22;
    static constexpr int maxPresetNameCharacters = 60; // the name field takes no more

    // What the preset panel is currently asking.
    enum class PanelMode { enterName, confirmOverwrite, confirmDelete };

    void refreshPresetCombo();
    void showCurrentPreset();
    void loadPresetFromCombo();
    void openSavePanel();
    void openDeletePanel();
    void showPanel (PanelMode mode, const juce::String& message = {});
    void closeSavePanel();
    void confirmPanel();
    void cancelPanel();
    void savePresetFromPanel();
    void deletePresetFromPanel();
    void layoutSavePanel();
    juce::Rectangle<int> getSavePanelBounds() const;
    void showPatternLength (int steps);
    void showStatusMessage (const juce::String& message);
    void updateStatus();
    juce::Rectangle<int> getStatusStripBounds() const;

    IHaveNoIdeasProcessor& ownerProcessor;
    PatternGridComponent grid;

    // Toolbar row 1: actions.
    juce::TextButton randomizeButton { "Randomize" };
    juce::TextButton randomPlusButton { "Random+" };
    juce::TextButton evolveButton { "Evolve" };
    juce::TextButton progressButton { "Progress" };
    juce::TextButton undoButton { "Undo" };
    juce::TextButton clearButton { "Clear" };
    juce::ToggleButton previewToggle { "Preview" };

    // Preset management (row 1, between the actions and the preview toggle).
    // A ComboBox does not report a pick of the entry it already shows, but
    // loading the shown preset again must work: the menu therefore opens with
    // nothing selected, so every pick counts as a change.
    class PresetComboBox : public juce::ComboBox
    {
    public:
        void showPopup() override;
    };

    PresetComboBox presetCombo;
    juce::TextButton savePresetButton { "Save" };
    juce::TextButton deletePresetButton { "Del" };
    juce::String currentPresetName; // the preset last loaded or saved here; the only one Del acts on

    // Inline preset panel (overlay while open): asks for the name when saving
    // and for confirmation before a preset is replaced or deleted. It covers
    // the whole editor and paints the dimming and its box itself, so it
    // really is on top of everything else.
    class PanelBackground : public juce::Component
    {
    public:
        std::function<void()> onBackgroundClick;
        juce::Rectangle<int> box;

        void paint (juce::Graphics&) override;
        void mouseDown (const juce::MouseEvent&) override;
    };

    PanelBackground savePanelBg;
    juce::Label savePanelTitle;
    juce::TextEditor presetNameEditor;
    juce::Label savePanelNameLabel; // shows the name while asking for confirmation
    juce::Label savePanelMessage;
    juce::TextButton savePanelOkButton { "Save" };
    juce::TextButton savePanelCancelButton { "Cancel" };
    bool savePanelOpen = false;
    PanelMode panelMode = PanelMode::enterName;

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
    juce::Label octavesLabel;
    juce::ComboBox octavesCombo;

    // FX row: musical effects applied at trigger time.
    juce::Label swingLabel, gateLabel, velLabel, humanLabel, probLabel, octaveLabel;
    juce::Slider swingSlider, gateSlider, velSlider, humanSlider, probSlider, octaveSlider;
    juce::Label rangeLowLabel, rangeHighLabel;
    juce::ComboBox rangeLowCombo, rangeHighCombo;

    // Status strip: what was last painted, and a message that replaces the
    // hint text for a few seconds (timer ticks) when something went wrong.
    bool shownPlaying = false;
    int shownStatusStep = -1;
    int shownNumSteps = 0;
    int shownGeneration = 0;
    const StylePreset* shownStyle = nullptr;
    juce::String statusMessage;
    int statusMessageTicks = 0;

    // Without a TooltipWindow no tooltip is ever shown.
    juce::TooltipWindow tooltipWindow { this };

    // Parameter bindings — declared after the controls so they are destroyed
    // first and never touch a dead widget.
    std::unique_ptr<juce::ComboBoxParameterAttachment> styleAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> rootAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> scaleAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> intensityAttachment;
    std::unique_ptr<juce::ParameterAttachment> stepsAttachment; // Steps is an int parameter, see showPatternLength()
    std::unique_ptr<juce::ButtonParameterAttachment> previewAttachment;
    std::unique_ptr<juce::SliderParameterAttachment> swingAttachment, gateAttachment, velAttachment;
    std::unique_ptr<juce::SliderParameterAttachment> humanAttachment, probAttachment, octaveAttachment;
    std::unique_ptr<juce::ComboBoxParameterAttachment> rangeLowAttachment, rangeHighAttachment;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginEditor)
};
} // namespace ihni
