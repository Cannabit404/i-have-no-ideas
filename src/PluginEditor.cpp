#include "PluginEditor.h"
#include "PluginProcessor.h"

#include <cmath>

namespace ihni
{
namespace
{
// Window background. The grid fills its own margins with it, which lets both
// the editor and the grid be opaque (no parent repaint behind them).
constexpr juce::uint32 backgroundArgb = 0xff191919;

// The characters outside ASCII that the texts below use are written as their
// UTF-8 bytes ("\xe2\x80\x94" is an em dash, "\xc2\xb7" a middle dot) and
// read with String::fromUTF8, so they do not depend on the encoding the
// compiler takes the source file to be in.
} // namespace

//==============================================================================
// PatternGridComponent
//==============================================================================
PatternGridComponent::PatternGridComponent (IHaveNoIdeasProcessor& processorIn)
    : processor (processorIn)
{
    setOpaque (true);
    setTitle ("Piano roll");
    setMouseCursor (juce::MouseCursor::CrosshairCursor);
    refreshPatternCache();
    startTimerHz (30);
}

juce::Rectangle<int> PatternGridComponent::getGridBounds() const
{
    return { leftGutter, topMargin,
             juce::jmax (0, getWidth() - leftGutter - rightMargin),
             juce::jmax (0, getHeight() - topMargin - bottomMargin) };
}

void PatternGridComponent::refreshPatternCache()
{
    const int version = processor.getPatternVersion();

    if (version == cachedVersion)
        return;

    cachedPattern = processor.snapshotPattern();
    cachedVersion = version;

    // The length may have changed with it.
    clampScroll();
    refreshHover();
    repaint();
}

juce::Rectangle<float> PatternGridComponent::getCellBounds (int stepIndex, int pitch) const
{
    // The one cell mapping: painting, labels, hover and hit-testing all go
    // through this (pointToCell is its inverse). High pitches are at the top.
    const auto bounds = getGridBounds();
    const float cellW = getCellWidth();
    const float cellH = getCellHeight();

    return { static_cast<float> (bounds.getX()) + static_cast<float> (stepIndex - hScrollStep) * cellW,
             static_cast<float> (bounds.getY()) + static_cast<float> (windowTopPitch() - pitch) * cellH,
             cellW, cellH };
}

bool PatternGridComponent::pointToCell (juce::Point<float> p, int& stepIndex, int& pitch) const
{
    // Only the grid itself is a target: not the label gutter, not the
    // margins, and never a step that is scrolled out of view.
    const auto bounds = getGridBounds().toFloat();

    if (bounds.isEmpty() || ! bounds.contains (p))
        return false;

    const int column = juce::jmin (getVisibleStepCount() - 1,
                                   static_cast<int> ((p.getX() - bounds.getX()) / getCellWidth()));
    const int rowFromTop = juce::jmin (windowRows() - 1,
                                       static_cast<int> ((p.getY() - bounds.getY()) / getCellHeight()));
    const int step = hScrollStep + column;

    if (step < 0 || step >= cachedPattern.getNumSteps())
        return false;

    stepIndex = step;
    pitch = windowTopPitch() - rowFromTop;
    return true;
}

int PatternGridComponent::getVisibleStepCount() const
{
    // All steps when they fit at the minimum width; otherwise as many whole
    // steps as fit, and the view scrolls horizontally.
    const int numSteps = juce::jmax (1, cachedPattern.getNumSteps());
    return juce::jlimit (1, numSteps, getGridBounds().getWidth() / minCellWidth);
}

float PatternGridComponent::getCellWidth() const
{
    // The visible steps share the full width, so no column is cut off and no
    // dead strip is left at the right edge.
    return static_cast<float> (getGridBounds().getWidth()) / static_cast<float> (getVisibleStepCount());
}

float PatternGridComponent::getCellHeight() const
{
    return static_cast<float> (getGridBounds().getHeight()) / static_cast<float> (windowRows());
}

void PatternGridComponent::clampScroll()
{
    const int numSteps = juce::jmax (1, cachedPattern.getNumSteps());
    hScrollStep = juce::jlimit (0, juce::jmax (0, numSteps - getVisibleStepCount()), hScrollStep);

    const int maxBottom = fullMaxPitch - windowRows() + 1;
    windowBottomPitch = juce::jlimit (fullMinPitch, juce::jmax (fullMinPitch, maxBottom), windowBottomPitch);
}

void PatternGridComponent::setOctaveSpan (int octaves)
{
    octaveSpan = juce::jlimit (1, 4, octaves);
    clampScroll();
    refreshHover();
    repaint();
}

void PatternGridComponent::resized()
{
    clampScroll();
    refreshHover();
}

void PatternGridComponent::repaintCell (int stepIndex, int pitch)
{
    if (stepIndex >= 0 && pitch >= 0)
        repaint (getCellBounds (stepIndex, pitch).getSmallestIntegerContainer().expanded (1));
}

void PatternGridComponent::repaintStepColumn (int stepIndex)
{
    if (stepIndex < hScrollStep || stepIndex >= hScrollStep + getVisibleStepCount())
        return;

    const auto bounds = getGridBounds();
    const auto cell = getCellBounds (stepIndex, windowTopPitch());

    repaint (juce::Rectangle<float> (cell.getX(), static_cast<float> (bounds.getY()),
                                     cell.getWidth(), static_cast<float> (bounds.getHeight()))
                 .getSmallestIntegerContainer().expanded (2, 0));
}

void PatternGridComponent::applyStrokeCell (int stepIndex, int pitch)
{
    if (strokeEraseMode)
        processor.removeNoteAt (stepIndex, pitch);
    else
        processor.addNoteAt (stepIndex, pitch);
}

void PatternGridComponent::applyStrokeLineTo (int stepIndex, int pitch)
{
    // A fast drag skips cells between two mouse events. Walk the straight
    // line from the previous cell so the stroke has no gaps.
    const int fromStep = lastStrokeStep;
    const int fromPitch = lastStrokePitch;
    const int stepDistance = stepIndex - fromStep;
    const int pitchDistance = pitch - fromPitch;
    const int count = juce::jmax (std::abs (stepDistance), std::abs (pitchDistance));

    for (int i = 1; i <= count; ++i)
    {
        const double t = static_cast<double> (i) / static_cast<double> (count);
        applyStrokeCell (fromStep + juce::roundToInt (t * static_cast<double> (stepDistance)),
                         fromPitch + juce::roundToInt (t * static_cast<double> (pitchDistance)));
    }
}

void PatternGridComponent::updateHover (juce::Point<float> p)
{
    lastMousePosition = p;
    mouseIsOver = true;
    refreshHover();
}

void PatternGridComponent::refreshHover()
{
    int stepIndex = 0, pitch = 0;
    const bool inside = mouseIsOver && pointToCell (lastMousePosition, stepIndex, pitch);

    const int newStep = inside ? stepIndex : -1;
    const int newPitch = inside ? pitch : -1;

    if (newStep != hoverStep || newPitch != hoverPitch)
    {
        repaintCell (hoverStep, hoverPitch);
        hoverStep = newStep;
        hoverPitch = newPitch;
        repaintCell (hoverStep, hoverPitch);
    }
}

void PatternGridComponent::mouseDown (const juce::MouseEvent& e)
{
    refreshPatternCache(); // the click is judged against the current pattern
    updateHover (e.position);

    int stepIndex = 0, pitch = 0;
    if (! pointToCell (e.position, stepIndex, pitch))
        return;

    followHoldTicks = followHoldTicksAfterInput;

    if (e.mods.isRightButtonDown())
    {
        strokeActive = false;

        // An empty row has nothing to clear: no undo step for a no-op.
        bool rowHasNotes = false;
        for (int step = 0; step < cachedPattern.getNumSteps() && ! rowHasNotes; ++step)
            rowHasNotes = cachedPattern.hasNoteAt (step, pitch);

        if (rowHasNotes)
        {
            processor.pushUndo();
            processor.clearPitchEverywhere (pitch);
            refreshPatternCache();
        }

        return;
    }

    if (! e.mods.isLeftButtonDown())
        return;

    // A stroke adds or removes, decided by the first cell it touches.
    strokeEraseMode = cachedPattern.hasNoteAt (stepIndex, pitch);
    strokeActive = true;
    lastStrokeStep = stepIndex;
    lastStrokePitch = pitch;

    processor.pushUndo(); // one undo step for the whole stroke
    applyStrokeCell (stepIndex, pitch);
    refreshPatternCache();
}

void PatternGridComponent::mouseDrag (const juce::MouseEvent& e)
{
    updateHover (e.position);

    if (! strokeActive)
        return;

    followHoldTicks = followHoldTicksAfterInput;

    int stepIndex = 0, pitch = 0;
    if (! pointToCell (e.position, stepIndex, pitch))
    {
        // Outside the grid nothing is edited, and coming back in starts a
        // new run instead of drawing a line across the detour.
        lastStrokeStep = -1;
        lastStrokePitch = -1;
        return;
    }

    if (stepIndex == lastStrokeStep && pitch == lastStrokePitch)
        return;

    if (lastStrokeStep >= 0)
        applyStrokeLineTo (stepIndex, pitch);
    else
        applyStrokeCell (stepIndex, pitch);

    lastStrokeStep = stepIndex;
    lastStrokePitch = pitch;
    refreshPatternCache();
}

void PatternGridComponent::mouseUp (const juce::MouseEvent&)
{
    strokeActive = false;
}

void PatternGridComponent::mouseMove (const juce::MouseEvent& e)
{
    updateHover (e.position);
}

void PatternGridComponent::mouseExit (const juce::MouseEvent&)
{
    mouseIsOver = false;
    refreshHover();
}

int PatternGridComponent::takeWholeCells (float& remainder, float delta)
{
    if (juce::approximatelyEqual (delta, 0.0f))
        return 0;

    // A change of direction starts from zero, so the first notch the other
    // way is not swallowed by what was left over.
    if ((delta > 0.0f) != (remainder > 0.0f))
        remainder = 0.0f;

    remainder += delta * wheelCellsPerUnit;

    // Truncate towards zero; the small bias keeps "exactly 4" from becoming 3.
    const int whole = static_cast<int> (remainder + (remainder < 0.0f ? -0.001f : 0.001f));
    remainder -= static_cast<float> (whole);
    return whole;
}

void PatternGridComponent::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    float deltaX = wheel.deltaX;
    float deltaY = wheel.deltaY;

    // Shift turns a plain wheel into a sideways scroll (macOS already
    // reports it as deltaX).
    if (e.mods.isShiftDown() && juce::approximatelyEqual (deltaX, 0.0f))
    {
        deltaX = deltaY;
        deltaY = 0.0f;
    }

    // JUCE deltas are a fraction per notch, and smooth wheels deliver even
    // smaller ones: accumulate, and move by the whole cells that add up.
    const int rows = takeWholeCells (wheelRemainderY, deltaY);
    const int steps = takeWholeCells (wheelRemainderX, deltaX);

    const int oldBottomPitch = windowBottomPitch;
    const int oldScrollStep = hScrollStep;

    // Wheel away from the user shows what is above (higher pitches) or, when
    // scrolling sideways, what is to the left - the usual convention.
    windowBottomPitch += rows;
    hScrollStep -= steps;
    clampScroll();

    // At a limit the rest of the movement is dropped, not saved up.
    if (windowBottomPitch != oldBottomPitch + rows)
        wheelRemainderY = 0.0f;

    if (hScrollStep != oldScrollStep - steps)
        wheelRemainderX = 0.0f;

    if (windowBottomPitch == oldBottomPitch && hScrollStep == oldScrollStep)
        return;

    if (hScrollStep != oldScrollStep)
        followHoldTicks = followHoldTicksAfterInput; // the user chose where to look

    // The view moved under an ongoing stroke: do not join the two positions.
    lastStrokeStep = -1;
    lastStrokePitch = -1;

    updateHover (e.position); // the cell under the mouse is a different one now
    repaint();
}

void PatternGridComponent::timerCallback()
{
    if (followHoldTicks > 0)
        --followHoldTicks;

    // Repaint only when something that is drawn has changed.
    refreshPatternCache();

    const int root = processor.getSelectedRoot();
    const int scaleIndex = processor.getSelectedScaleIndex();

    if (root != shownRoot || scaleIndex != shownScaleIndex)
    {
        shownRoot = root;
        shownScaleIndex = scaleIndex;
        repaint(); // the scale tint of the rows
    }

    const int currentStep = processor.getCurrentStep();

    // Keep the playhead in view when the pattern is wider than the view -
    // but not while the user paints or has just scrolled or clicked.
    if (processor.getIsTransportPlaying() && ! strokeActive && followHoldTicks == 0)
    {
        const int numSteps = cachedPattern.getNumSteps();
        const int visible = getVisibleStepCount();

        if (numSteps > visible && currentStep >= 0 && currentStep < numSteps
            && (currentStep < hScrollStep || currentStep >= hScrollStep + visible))
        {
            hScrollStep = juce::jlimit (0, numSteps - visible, currentStep - visible / 2);
            refreshHover();
            repaint();
        }
    }

    if (currentStep != shownStep)
    {
        repaintStepColumn (shownStep);
        shownStep = currentStep;
        repaintStepColumn (shownStep);
    }
}

void PatternGridComponent::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (backgroundArgb));

    const auto bounds = getGridBounds();

    if (bounds.isEmpty())
        return;

    const auto& pattern = cachedPattern;
    const int numSteps = juce::jmax (1, pattern.getNumSteps());
    const int bottomPitch = windowBottomPitch;
    const int topPitch = windowTopPitch();
    const float cellW = getCellWidth();
    const float cellH = getCellHeight();
    const int visibleSteps = juce::jmin (numSteps - hScrollStep, getVisibleStepCount());
    const int currentStep = shownStep;
    const float gridX = static_cast<float> (bounds.getX());
    const float gridY = static_cast<float> (bounds.getY());
    const float gridW = static_cast<float> (bounds.getWidth());
    const float gridH = static_cast<float> (bounds.getHeight());

    auto rowRect = [this, gridX, gridW] (int pitch)
    {
        return getCellBounds (hScrollStep, pitch).withX (gridX).withWidth (gridW);
    };

    // Grid background.
    g.setColour (juce::Colour (0xff232323));
    g.fillRoundedRectangle (bounds.toFloat(), 4.0f);

    // Row shading: black keys darker; rows outside the selected scale get a
    // subtle warm tint so the scale is visible at a glance.
    const int root = processor.getSelectedRoot();
    const int scaleIndex = processor.getSelectedScaleIndex();

    for (int pitch = bottomPitch; pitch <= topPitch; ++pitch)
    {
        const bool isBlackKey = [] (int p)
        {
            switch (p % 12)
            {
                case 1: case 3: case 6: case 8: case 10: return true;
                default: return false;
            }
        } (pitch);

        const bool inScale = isPitchInScale (pitch, root, scaleIndex);

        g.setColour (inScale ? (isBlackKey ? juce::Colour (0xff1d1d1d) : juce::Colour (0xff2a2a2a))
                             : (isBlackKey ? juce::Colour (0xff1a1517) : juce::Colour (0xff251f21)));
        g.fillRect (rowRect (pitch));
    }

    // Step and beat grid lines for the visible range (bars brightest).
    for (int i = 0; i <= visibleSteps; ++i)
    {
        const int step = hScrollStep + i;
        const bool isBar = numSteps >= 16 && (step % 16) == 0;
        const bool isBeat = (step % Pattern::stepsPerBeat) == 0;

        g.setColour (isBar ? juce::Colour (0xff5c5c5c)
                           : isBeat ? juce::Colour (0xff4a4a4a)
                                    : juce::Colour (0xff303030));
        g.fillRect (gridX + static_cast<float> (i) * cellW, gridY, 1.0f, gridH);
    }

    // Current step highlight + playhead (only when visible).
    if (currentStep >= hScrollStep && currentStep < hScrollStep + visibleSteps)
    {
        const float x = getCellBounds (currentStep, topPitch).getX();
        g.setColour (juce::Colour (0x2aff9d00));
        g.fillRect (x, gridY, cellW, gridH);
        g.setColour (juce::Colour (0xffff9d00));
        g.fillRect (x, gridY, 2.0f, gridH);
    }

    // Notes (visible steps and pitches only).
    for (int step = hScrollStep; step < hScrollStep + visibleSteps; ++step)
    {
        for (const auto& note : pattern.getNotesForStep (step))
        {
            if (note.pitch < bottomPitch || note.pitch > topPitch)
                continue;

            const auto rect = getCellBounds (step, note.pitch);

            // Velocity shifts the colour from teal (soft) to orange (accent).
            const float t = juce::jlimit (0.0f, 1.0f, note.velocity);
            const auto colour = juce::Colour::fromRGB (
                static_cast<juce::uint8> (juce::jlimit (0.0f, 1.0f, 0.18f + 0.82f * t) * 255.0f),
                static_cast<juce::uint8> (juce::jlimit (0.0f, 1.0f, 0.78f - 0.30f * t) * 255.0f),
                static_cast<juce::uint8> (juce::jlimit (0.0f, 1.0f, 0.62f - 0.50f * t) * 255.0f));

            g.setColour (colour);
            g.fillRoundedRectangle (rect.getX() + 1.0f, rect.getY() + 1.0f,
                                    juce::jmax (3.0f, (rect.getWidth() - 2.0f) * note.gate),
                                    rect.getHeight() - 2.0f, 2.0f);
        }
    }

    // Hover highlight — shows exactly which cell the next click will hit.
    if (hoverStep >= hScrollStep && hoverStep < hScrollStep + visibleSteps
        && hoverPitch >= bottomPitch && hoverPitch <= topPitch)
    {
        const auto rect = getCellBounds (hoverStep, hoverPitch);
        g.setColour (juce::Colour (0x1ffffffe));
        g.fillRect (rect);
        g.setColour (juce::Colour (0x77ffffff));
        g.drawRect (rect.getX() + 0.5f, rect.getY() + 0.5f, rect.getWidth() - 1.0f, rect.getHeight() - 1.0f, 1.0f);
    }

    // Pitch labels (C notes) inside the visible window.
    g.setColour (juce::Colour (0xff8a8a8a));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));
    for (int pitch = bottomPitch; pitch <= topPitch; ++pitch)
    {
        if (pitch % 12 != 0)
            continue;

        const int octave = pitch / 12 - 1;
        g.drawText ("C" + juce::String (octave),
                    0, static_cast<int> (rowRect (pitch).getY()),
                    leftGutter - 6, static_cast<int> (cellH) + 1,
                    juce::Justification::centredRight, false);
    }

    // Step numbers for the visible range (skip off-beats when cells get narrow).
    for (int i = 0; i < visibleSteps; ++i)
    {
        const int step = hScrollStep + i;
        const bool isBeat = (step % Pattern::stepsPerBeat) == 0;
        if (cellW < 13.0f && ! isBeat)
            continue;

        g.setColour (isBeat ? juce::Colour (0xffb0b0b0) : juce::Colour (0xff606060));
        g.setFont (juce::Font (juce::FontOptions (9.0f).withStyle (isBeat ? "Bold" : "Regular")));
        g.drawText (juce::String (step + 1),
                    static_cast<int> (gridX + static_cast<float> (i) * cellW), 2,
                    static_cast<int> (cellW) + 1, topMargin - 4,
                    juce::Justification::centred, false);
    }
}

//==============================================================================
// PluginEditor
//==============================================================================
PluginEditor::PluginEditor (IHaveNoIdeasProcessor& audioProcessor)
    : AudioProcessorEditor (&audioProcessor),
      ownerProcessor (audioProcessor),
      grid (audioProcessor)
{
    setOpaque (true); // paint() fills the whole window
    setResizable (true, true); // host may resize + bottom-right corner resizer
    setResizeLimits (880, 440, 1920, 1200);
    setSize (1000, 560);
    setWantsKeyboardFocus (true); // for Ctrl+Z / Escape handling

    addAndMakeVisible (grid);
    addAndMakeVisible (randomizeButton);
    addAndMakeVisible (randomPlusButton);
    addAndMakeVisible (evolveButton);
    addAndMakeVisible (progressButton);
    addAndMakeVisible (undoButton);
    addAndMakeVisible (clearButton);
    addAndMakeVisible (previewToggle);
    addAndMakeVisible (rootLabel);
    addAndMakeVisible (rootCombo);
    addAndMakeVisible (scaleLabel);
    addAndMakeVisible (scaleCombo);
    addAndMakeVisible (intensityLabel);
    addAndMakeVisible (intensityCombo);
    addAndMakeVisible (stepsLabel);
    addAndMakeVisible (stepsCombo);
    addAndMakeVisible (octavesLabel);
    addAndMakeVisible (octavesCombo);
    addAndMakeVisible (styleLabel);
    addAndMakeVisible (styleCombo);
    addAndMakeVisible (swingLabel);
    addAndMakeVisible (swingSlider);
    addAndMakeVisible (gateLabel);
    addAndMakeVisible (gateSlider);
    addAndMakeVisible (velLabel);
    addAndMakeVisible (velSlider);
    addAndMakeVisible (humanLabel);
    addAndMakeVisible (humanSlider);
    addAndMakeVisible (probLabel);
    addAndMakeVisible (probSlider);
    addAndMakeVisible (octaveLabel);
    addAndMakeVisible (octaveSlider);
    addAndMakeVisible (rangeLowLabel);
    addAndMakeVisible (rangeLowCombo);
    addAndMakeVisible (rangeHighLabel);
    addAndMakeVisible (rangeHighCombo);
    addAndMakeVisible (presetCombo);
    addAndMakeVisible (savePresetButton);
    addAndMakeVisible (deletePresetButton);

    // Preset panel: added last so it sits on top of everything, and hidden
    // until it is opened (a visible full-size overlay would eat every click).
    savePanelBg.onBackgroundClick = [this] { closeSavePanel(); };
    savePanelBg.addAndMakeVisible (savePanelTitle);
    savePanelBg.addAndMakeVisible (presetNameEditor);
    savePanelBg.addChildComponent (savePanelNameLabel);
    savePanelBg.addAndMakeVisible (savePanelMessage);
    savePanelBg.addAndMakeVisible (savePanelOkButton);
    savePanelBg.addAndMakeVisible (savePanelCancelButton);
    savePanelBg.setFocusContainerType (juce::Component::FocusContainerType::keyboardFocusContainer); // Tab stays inside
    addChildComponent (savePanelBg);

    savePanelTitle.setColour (juce::Label::textColourId, juce::Colour (0xffcccccc));
    savePanelTitle.setFont (juce::Font (juce::FontOptions (12.0f).withStyle ("Bold")));

    presetNameEditor.setFont (juce::Font (juce::FontOptions (13.0f)));
    presetNameEditor.setJustification (juce::Justification::centredLeft);
    // As many characters as the processor keeps of a name (maxPresetNameLength
    // in PluginProcessor.cpp), so the field does not take text that would be
    // cut off when saving.
    presetNameEditor.setInputRestrictions (maxPresetNameCharacters);
    presetNameEditor.setTitle ("Preset name");
    presetNameEditor.onReturnKey = [this] { confirmPanel(); };
    // The text field swallows Escape itself, so the editor's keyPressed never sees it.
    presetNameEditor.onEscapeKey = [this] { closeSavePanel(); };

    savePanelNameLabel.setColour (juce::Label::textColourId, juce::Colour (0xfff0f0f0));
    savePanelNameLabel.setFont (juce::Font (juce::FontOptions (13.0f)));
    savePanelMessage.setFont (juce::Font (juce::FontOptions (11.0f)));

    randomizeButton.setTooltip ("Generate a new random sequence from Root/Scale/Strength");
    randomPlusButton.setTooltip (juce::String::fromUTF8 ("Grow the pattern by one beat and randomize the NEW beat \xe2\x80\x94 the drawn part stays"));
    evolveButton.setTooltip (juce::String::fromUTF8 ("Mutate the pattern a little \xe2\x80\x94 every third evolution replays the first beat"));
    progressButton.setTooltip ("Grow the pattern by one beat and develop the music further");
    undoButton.setTooltip ("Undo the last change (Ctrl+Z)");
    clearButton.setTooltip ("Remove all notes");
    previewToggle.setTooltip ("Built-in preview synth");
    presetCombo.setTooltip ("Load a user preset");
    savePresetButton.setTooltip ("Save pattern + all settings as a user preset");
    deletePresetButton.setTooltip ("Delete the user preset shown in the box (asks first)");
    swingSlider.setTooltip ("Swing: odd 16th notes fire late (shuffle)");
    gateSlider.setTooltip ("Gate length of every note");
    velSlider.setTooltip ("Velocity scale");
    humanSlider.setTooltip ("Random velocity variation per note");
    probSlider.setTooltip ("Per-step play probability");
    octaveSlider.setTooltip ("Global octave shift");
    rangeLowCombo.setTooltip ("Lowest pitch that plays");
    rangeHighCombo.setTooltip ("Highest pitch that plays");

    randomizeButton.onClick = [this] { ownerProcessor.randomizePattern(); };
    randomPlusButton.onClick = [this] { ownerProcessor.randomizePatternExtend(); };
    evolveButton.onClick = [this] { ownerProcessor.evolvePattern(); };
    progressButton.onClick = [this] { ownerProcessor.progressPatternExtend(); };
    undoButton.onClick = [this] { ownerProcessor.undoPattern(); };
    clearButton.onClick = [this] { ownerProcessor.clearPattern(); };
    undoButton.setEnabled (ownerProcessor.canUndo());

    presetCombo.setTitle ("Preset");
    presetCombo.onChange = [this] { loadPresetFromCombo(); };
    savePresetButton.onClick = [this] { openSavePanel(); };
    savePanelOkButton.onClick = [this] { confirmPanel(); };
    savePanelCancelButton.onClick = [this] { cancelPanel(); };
    deletePresetButton.onClick = [this] { openDeletePanel(); };

    refreshPresetCombo();

    previewToggle.setClickingTogglesState (true);

    auto setupLabel = [] (juce::Label& label, const juce::String& text)
    {
        label.setText (text, juce::dontSendNotification);
        label.setColour (juce::Label::textColourId, juce::Colour (0xff9a9a9a));
        label.setFont (juce::Font (juce::FontOptions (11.0f)));
        label.setJustificationType (juce::Justification::centredRight);
    };

    setupLabel (styleLabel, "Style");
    setupLabel (rootLabel, "Root");
    setupLabel (scaleLabel, "Scale");
    setupLabel (intensityLabel, "Strength");
    setupLabel (stepsLabel, "Steps");
    setupLabel (octavesLabel, "Oct");

    // The labels are separate components; a title names each control for
    // screen readers.
    styleCombo.setTitle ("Style");
    rootCombo.setTitle ("Root");
    scaleCombo.setTitle ("Scale");
    intensityCombo.setTitle ("Strength");
    stepsCombo.setTitle ("Steps");
    octavesCombo.setTitle ("Visible octaves");

    styleCombo.addItemList (getStyleNames(), 1);
    rootCombo.addItemList (getNoteNames(), 1);

    juce::StringArray scaleNames;
    for (const auto& scale : getScaleList())
        scaleNames.add (scale.name);
    scaleCombo.addItemList (scaleNames, 1);

    intensityCombo.addItemList (juce::StringArray { "Low", "Medium", "High" }, 1);

    // Pattern length: 8 to 64 steps in steps of 4, item id = step count. The
    // parameter can hold any length in between (set by the host, or grown by
    // Random+/Progress); showPatternLength() displays those as plain text.
    for (int n = 8; n <= 64; n += 4)
        stepsCombo.addItem (juce::String (n), n);

    stepsCombo.onChange = [this]
    {
        // One undoable edit that keeps the music (tiled into the new length).
        if (const int steps = stepsCombo.getSelectedId(); steps > 0)
            ownerProcessor.setPatternLength (steps);

        showPatternLength (ownerProcessor.getPatternNumSteps());
    };

    // Visible piano-roll range (view setting, not a plugin parameter).
    for (int n = 1; n <= 4; ++n)
        octavesCombo.addItem (juce::String (n), n);
    octavesCombo.setSelectedId (3);
    octavesCombo.onChange = [this] { grid.setOctaveSpan (octavesCombo.getSelectedId()); };
    octavesCombo.setTooltip (juce::String::fromUTF8 ("Visible piano-roll range in octaves \xe2\x80\x94 the mouse wheel scrolls it"));

    // Bind the dropdowns and the preview toggle to their parameters, so the
    // plugin UI, host automation and saved state all stay in sync.
    auto& apvts = ownerProcessor.getAPVTS();

    auto attachChoice = [&apvts] (juce::ComboBox& combo, const juce::String& paramID,
                                  std::unique_ptr<juce::ComboBoxParameterAttachment>& slot)
    {
        if (auto* param = dynamic_cast<juce::AudioParameterChoice*> (apvts.getParameter (paramID)))
        {
            slot = std::make_unique<juce::ComboBoxParameterAttachment> (*param, combo);
            slot->sendInitialUpdate();
        }
    };

    attachChoice (styleCombo, IHaveNoIdeasProcessor::paramGenStyle, styleAttachment);
    attachChoice (rootCombo, IHaveNoIdeasProcessor::paramGenRoot, rootAttachment);
    attachChoice (scaleCombo, IHaveNoIdeasProcessor::paramGenScale, scaleAttachment);
    attachChoice (intensityCombo, IHaveNoIdeasProcessor::paramGenIntensity, intensityAttachment);

    // Steps is an int parameter, so the choice attachment does not apply:
    // this one only makes the box follow the parameter. Changes made in the
    // box go through setPatternLength() above.
    if (auto* param = apvts.getParameter (IHaveNoIdeasProcessor::paramPatternSteps))
    {
        stepsAttachment = std::make_unique<juce::ParameterAttachment> (
            *param, [this] (float steps) { showPatternLength (juce::roundToInt (steps)); });
        stepsAttachment->sendInitialUpdate();
    }

    if (auto* param = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (IHaveNoIdeasProcessor::paramPreviewEnabled)))
    {
        previewAttachment = std::make_unique<juce::ButtonParameterAttachment> (*param, previewToggle);
        previewAttachment->sendInitialUpdate();
    }

    // FX row: rotary sliders with their value underneath, bound to parameters.
    auto setupFxSlider = [&] (juce::Slider& s, juce::Label& l, const juce::String& text,
                              double lo, double hi, double interval,
                              const juce::String& paramID,
                              std::unique_ptr<juce::SliderParameterAttachment>& slot)
    {
        setupLabel (l, text);
        l.setJustificationType (juce::Justification::centred);

        s.setTitle (text);
        s.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
        s.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 56, 13);
        s.setColour (juce::Slider::textBoxTextColourId, juce::Colour (0xffcccccc));
        s.setRange (lo, hi, interval);

        if (auto* param = dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (paramID)))
            slot = std::make_unique<juce::SliderParameterAttachment> (*param, s);
    };

    setupFxSlider (swingSlider, swingLabel, "Swing", 0, 60, 1,
                   IHaveNoIdeasProcessor::paramFxSwing, swingAttachment);
    setupFxSlider (gateSlider, gateLabel, "Gate", 10, 150, 1,
                   IHaveNoIdeasProcessor::paramFxGate, gateAttachment);
    setupFxSlider (velSlider, velLabel, "Vel", 0, 150, 1,
                   IHaveNoIdeasProcessor::paramFxVelAmount, velAttachment);
    setupFxSlider (humanSlider, humanLabel, "Rndm", 0, 100, 1,
                   IHaveNoIdeasProcessor::paramFxHumanize, humanAttachment);
    setupFxSlider (probSlider, probLabel, "Prob", 0, 100, 1,
                   IHaveNoIdeasProcessor::paramFxProbability, probAttachment);
    setupFxSlider (octaveSlider, octaveLabel, "Oct", -2, 2, 1,
                   IHaveNoIdeasProcessor::paramFxOctave, octaveAttachment);

    setupLabel (rangeLowLabel, "Lo");
    setupLabel (rangeHighLabel, "Hi");
    rangeLowCombo.setTitle ("Range low");
    rangeHighCombo.setTitle ("Range high");

    // The entries are the parameter's own choices, so the two lists cannot
    // drift apart.
    auto addParameterChoices = [&apvts] (juce::ComboBox& combo, const juce::String& paramID)
    {
        if (auto* param = dynamic_cast<juce::AudioParameterChoice*> (apvts.getParameter (paramID)))
            combo.addItemList (param->choices, 1);
    };

    addParameterChoices (rangeLowCombo, IHaveNoIdeasProcessor::paramFxRangeLow);
    addParameterChoices (rangeHighCombo, IHaveNoIdeasProcessor::paramFxRangeHigh);
    attachChoice (rangeLowCombo, IHaveNoIdeasProcessor::paramFxRangeLow, rangeLowAttachment);
    attachChoice (rangeHighCombo, IHaveNoIdeasProcessor::paramFxRangeHigh, rangeHighAttachment);

    updateStatus();
    startTimerHz (10);
}

void PluginEditor::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (backgroundArgb));

    // Title bar.
    g.setColour (juce::Colour (0xfff0f0f0));
    g.setFont (juce::Font (juce::FontOptions (14.0f).withStyle ("Bold")));
    g.drawText ("I HAVE NO IDEAS", 12, 4, 200, 18, juce::Justification::left, false);

    g.setColour (juce::Colour (0xff777777));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));
    g.drawText (juce::String::fromUTF8 ("Cannabit \xc2\xb7 generative sequencer"), 148, 7, 240, 12,
                juce::Justification::left, false);

    if (shownGeneration > 0)
    {
        g.setColour (juce::Colour (0xff8a8a8a));
        g.drawText ("evolutions: " + juce::String (shownGeneration),
                    getWidth() - 180, 7, 168, 12, juce::Justification::right, false);
    }

    // Separators below the toolbar and below the FX row.
    const int toolbarBottom = titleBarHeight + toolRow1Height + toolRow2Height;
    g.setColour (juce::Colour (0xff2e2e2e));
    g.fillRect (8, toolbarBottom - 1, getWidth() - 16, 1);
    g.fillRect (8, toolbarBottom + fxRowHeight - 1, getWidth() - 16, 1);

    // Status strip. Only values the timer has picked up are drawn here, so
    // painting never has to copy the pattern or take a lock.
    const bool playing = shownPlaying;
    const int stripY = getHeight() - 18;

    g.setColour (playing ? juce::Colour (0xff7ad46e) : juce::Colour (0xff8a8a8a));

    // The play / stop symbol is drawn as a shape: it does not depend on the
    // font having those glyphs.
    if (playing)
    {
        juce::Path triangle;
        triangle.addTriangle (12.0f, static_cast<float> (stripY) + 2.5f,
                              12.0f, static_cast<float> (stripY) + 11.5f,
                              20.0f, static_cast<float> (stripY) + 7.0f);
        g.fillPath (triangle);
    }
    else
    {
        g.fillRect (12, stripY + 3, 8, 8);
    }

    g.setFont (juce::Font (juce::FontOptions (11.0f).withStyle ("Bold")));
    g.drawText (playing ? "PLAYING" : "STOPPED", 25, stripY, 85, 14,
                juce::Justification::left, false);

    if (playing && shownStatusStep >= 0)
    {
        g.setColour (juce::Colour (0xff9a9a9a));
        g.setFont (juce::Font (juce::FontOptions (11.0f)));
        g.drawText ("step " + juce::String (shownStatusStep + 1) + "/" + juce::String (shownNumSteps),
                    112, stripY, 130, 14, juce::Justification::left, false);
    }

    // The right end stays clear of the corner resizer.
    const int statusRightWidth = juce::jmax (0, getWidth() - 250 - 22);

    if (statusMessage.isNotEmpty())
    {
        g.setColour (juce::Colour (0xffe8a33d));
        g.setFont (juce::Font (juce::FontOptions (11.0f)));
        g.drawText (statusMessage, 250, stripY, statusRightWidth, 14, juce::Justification::right, true);
        return;
    }

    g.setColour (juce::Colour (0xff666666));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));

    const auto separator = juce::String::fromUTF8 ("   \xc2\xb7   ");
    juce::String statusRight = "drag: paint notes" + separator + "right-click: clear row";

    if (shownStyle != nullptr)
    {
        juce::String styleText (shownStyle->name);

        if (shownStyle->suggestedBpm > 0)
            styleText += juce::String::fromUTF8 (" \xc2\xb7 suggest ") + juce::String (shownStyle->suggestedBpm) + " BPM";

        statusRight = styleText + separator + statusRight;
    }

    g.drawText (statusRight, 250, stripY, statusRightWidth, 14, juce::Justification::right, false);
}

void PluginEditor::resized()
{
    auto area = getLocalBounds();

    area.removeFromTop (titleBarHeight);
    auto toolRow1 = area.removeFromTop (toolRow1Height);
    auto toolRow2 = area.removeFromTop (toolRow2Height);
    auto fxRow = area.removeFromTop (fxRowHeight);

    area = area.reduced (8, 0);
    grid.setBounds (area.withTrimmedBottom (statusStripHeight).reduced (0, 3));

    // Row 1: actions on the left, presets + preview toggle on the right.
    auto r = toolRow1.reduced (10, 5);
    randomizeButton.setBounds (r.removeFromLeft (92));
    r.removeFromLeft (6);
    randomPlusButton.setBounds (r.removeFromLeft (72));
    r.removeFromLeft (6);
    evolveButton.setBounds (r.removeFromLeft (76));
    r.removeFromLeft (6);
    progressButton.setBounds (r.removeFromLeft (82));
    r.removeFromLeft (6);
    undoButton.setBounds (r.removeFromLeft (68));
    r.removeFromLeft (6);
    clearButton.setBounds (r.removeFromLeft (68));
    r.removeFromLeft (16);
    previewToggle.setBounds (r.removeFromRight (84));
    r.removeFromRight (10);
    deletePresetButton.setBounds (r.removeFromRight (44));
    r.removeFromRight (6);
    savePresetButton.setBounds (r.removeFromRight (56));
    r.removeFromRight (6);
    presetCombo.setBounds (r.removeFromRight (150));

    // Row 2: label + dropdown pairs. A dropdown needs its text plus about
    // 40 px (arrow and borders). The widths below add up to 860 px, which is
    // the row at the minimum window size; a wider window gets wider gaps and
    // a little more room for the two long name lists.
    auto r2 = toolRow2.reduced (10, 4);
    const int spare = juce::jmax (0, r2.getWidth() - 860);
    const int pairGap = 12 + juce::jmin (2, spare / 5);
    const int extraWidth = juce::jmin (16, juce::jmax (0, spare - 10) / 2);

    auto placeOption = [&r2, pairGap] (juce::Label& label, juce::ComboBox& combo,
                                       int labelWidth, int comboWidth)
    {
        label.setBounds (r2.removeFromLeft (labelWidth));
        r2.removeFromLeft (2);
        combo.setBounds (r2.removeFromLeft (comboWidth));
        r2.removeFromLeft (pairGap);
    };

    placeOption (styleLabel, styleCombo, 34, 148 + extraWidth);
    placeOption (rootLabel, rootCombo, 32, 64);
    placeOption (scaleLabel, scaleCombo, 36, 156 + extraWidth);
    placeOption (intensityLabel, intensityCombo, 50, 96);
    placeOption (stepsLabel, stepsCombo, 38, 58);
    placeOption (octavesLabel, octavesCombo, 26, 50);

    // FX row: label above, knob below. The row is tall enough for the knob
    // to show its value arc above the number box.
    auto r3 = fxRow.reduced (10, 4);
    auto placeFxSlider = [&r3] (juce::Slider& s, juce::Label& l, int width)
    {
        auto cell = r3.removeFromLeft (width);
        r3.removeFromLeft (10);
        l.setBounds (cell.removeFromTop (14));
        s.setBounds (cell.reduced (2, 0));
    };

    placeFxSlider (swingSlider, swingLabel, 62);
    placeFxSlider (gateSlider, gateLabel, 62);
    placeFxSlider (velSlider, velLabel, 62);
    placeFxSlider (humanSlider, humanLabel, 62);
    placeFxSlider (probSlider, probLabel, 62);
    placeFxSlider (octaveSlider, octaveLabel, 62);

    auto placeFxDropdown = [&r3] (juce::ComboBox& c, juce::Label& l, int width)
    {
        auto cell = r3.removeFromLeft (width);
        r3.removeFromLeft (10);
        l.setBounds (cell.removeFromTop (14));

        // Normal dropdown height, level with the knobs next to it.
        c.setBounds (cell.withTrimmedBottom (13).withSizeKeepingCentre (cell.getWidth(), 24));
    };

    placeFxDropdown (rangeLowCombo, rangeLowLabel, 72);
    placeFxDropdown (rangeHighCombo, rangeHighLabel, 72);

    // Preset panel overlay (hidden unless open, see showPanel()).
    savePanelBg.setBounds (getLocalBounds());
    layoutSavePanel();
}

juce::Rectangle<int> PluginEditor::getStatusStripBounds() const
{
    return getLocalBounds().removeFromBottom (statusStripHeight);
}

void PluginEditor::showStatusMessage (const juce::String& message)
{
    statusMessage = message;
    statusMessageTicks = 60; // about 6 s at the 10 Hz timer
    repaint (getStatusStripBounds());
}

void PluginEditor::showPatternLength (int steps)
{
    // Lengths that are in the list are selected; any other length (13 from
    // the host, 20 after Random+) is shown as it is.
    if (stepsCombo.indexOfItemId (steps) >= 0)
        stepsCombo.setSelectedId (steps, juce::dontSendNotification);
    else
        stepsCombo.setText (juce::String (steps), juce::dontSendNotification);
}

void PluginEditor::updateStatus()
{
    const int numSteps = ownerProcessor.getPatternNumSteps();
    const bool playing = ownerProcessor.getIsTransportPlaying();
    const int step = playing ? ownerProcessor.getCurrentStep() : -1;
    const auto* style = ownerProcessor.getCurrentStylePreset();
    const int generation = ownerProcessor.getStoryGeneration();

    bool statusChanged = playing != shownPlaying || step != shownStatusStep
                         || numSteps != shownNumSteps || style != shownStyle;

    if (statusMessageTicks > 0 && --statusMessageTicks == 0)
    {
        statusMessage.clear();
        statusChanged = true;
    }

    // Repaint only the part whose content changed.
    if (statusChanged)
    {
        shownPlaying = playing;
        shownStatusStep = step;
        shownNumSteps = numSteps;
        shownStyle = style;
        repaint (getStatusStripBounds());
    }

    if (generation != shownGeneration)
    {
        shownGeneration = generation;
        repaint (0, 0, getWidth(), titleBarHeight);
    }
}

void PluginEditor::timerCallback()
{
    undoButton.setEnabled (ownerProcessor.canUndo());

    const bool canGrow = ownerProcessor.getPatternNumSteps() < ihni::Pattern::maxSteps;
    randomPlusButton.setEnabled (canGrow);
    progressButton.setEnabled (canGrow);

    // The preset menu was closed without a pick: show the current preset again.
    if (currentPresetName.isNotEmpty() && presetCombo.getSelectedId() == 0 && ! presetCombo.isPopupActive())
        showCurrentPreset();

    updateStatus();
}

//==============================================================================
// Preset management UI
//==============================================================================
void PluginEditor::PresetComboBox::showPopup()
{
    // First of all, before the base class decides whether a menu opens at all
    // (it opens none while the box is disabled).
    setSelectedId (0, juce::dontSendNotification);
    juce::ComboBox::showPopup();
}

void PluginEditor::PanelBackground::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0x99000000));

    const auto panel = box.toFloat();
    g.setColour (juce::Colour (0xff2a2a2a));
    g.fillRoundedRectangle (panel, 6.0f);
    g.setColour (juce::Colour (0xff5a5a5a));
    g.drawRoundedRectangle (panel.reduced (0.5f), 6.0f, 1.0f);
}

void PluginEditor::PanelBackground::mouseDown (const juce::MouseEvent& e)
{
    // Clicks inside the box do nothing; a click anywhere else closes the panel.
    if (! box.contains (e.getPosition()) && onBackgroundClick)
        onBackgroundClick();
}

void PluginEditor::refreshPresetCombo()
{
    // Only rebuilds the list: nothing is loaded and nothing gets selected
    // that the user did not load or save in this window.
    const auto names = ownerProcessor.getUserPresetNames();

    presetCombo.clear (juce::dontSendNotification);
    presetCombo.addItemList (names, 1);
    presetCombo.setEnabled (names.size() > 0);

    if (! names.contains (currentPresetName))
        currentPresetName.clear();

    showCurrentPreset();
}

void PluginEditor::showCurrentPreset()
{
    int currentId = 0;

    for (int i = 0; i < presetCombo.getNumItems(); ++i)
        if (currentPresetName.isNotEmpty() && presetCombo.getItemText (i) == currentPresetName)
            currentId = presetCombo.getItemId (i);

    // Shown when nothing is selected - which is also the case while the menu is open.
    presetCombo.setTextWhenNothingSelected (currentId != 0 ? currentPresetName
                                                : presetCombo.getNumItems() > 0 ? juce::String ("Presets")
                                                                                : juce::String ("(no presets)"));
    presetCombo.setSelectedId (currentId, juce::dontSendNotification);

    // Del only ever acts on a preset the user picked or saved.
    deletePresetButton.setEnabled (currentId != 0);
}

void PluginEditor::loadPresetFromCombo()
{
    if (presetCombo.getSelectedId() == 0)
        return;

    const auto name = presetCombo.getText();

    if (ownerProcessor.loadUserPreset (name))
        currentPresetName = name;
    else
        showStatusMessage ("Could not load preset \"" + name + "\"");

    refreshPresetCombo(); // also drops entries whose file has gone
}

void PluginEditor::openSavePanel()
{
    presetNameEditor.setText (ownerProcessor.suggestUserPresetName(), false);
    showPanel (PanelMode::enterName);
    presetNameEditor.selectAll(); // typing replaces the proposal
}

void PluginEditor::openDeletePanel()
{
    if (currentPresetName.isNotEmpty())
        showPanel (PanelMode::confirmDelete);
}

void PluginEditor::showPanel (PanelMode mode, const juce::String& message)
{
    panelMode = mode;
    const bool enteringName = mode == PanelMode::enterName;

    juce::String title ("Save preset as:"), ok ("Save"), cancel ("Cancel"), info (message);

    if (mode == PanelMode::confirmOverwrite)
    {
        title = "Replace this preset?";
        ok = "Replace";
        cancel = "Back";
        info = "A preset with this name already exists.";
        savePanelNameLabel.setText (IHaveNoIdeasProcessor::sanitizePresetName (presetNameEditor.getText().trim()),
                                    juce::dontSendNotification);
    }
    else if (mode == PanelMode::confirmDelete)
    {
        title = "Delete this preset?";
        ok = "Delete";
        info = "This cannot be undone.";
        savePanelNameLabel.setText (currentPresetName, juce::dontSendNotification);
    }

    savePanelTitle.setText (title, juce::dontSendNotification);
    savePanelOkButton.setButtonText (ok);
    savePanelCancelButton.setButtonText (cancel);
    savePanelMessage.setText (info, juce::dontSendNotification);
    savePanelMessage.setColour (juce::Label::textColourId,
                                enteringName ? juce::Colour (0xffe8a33d)    // only used for errors here
                                             : juce::Colour (0xffb0b0b0));
    presetNameEditor.setVisible (enteringName);
    savePanelNameLabel.setVisible (! enteringName);

    // Bounds, layout and visibility are set together, so the panel is
    // complete and on top the moment it opens.
    savePanelOpen = true;
    savePanelBg.setBounds (getLocalBounds());
    layoutSavePanel();
    savePanelBg.setVisible (true);
    savePanelBg.toFront (false);
    savePanelBg.repaint();

    // The confirmation steps start on the harmless button, so a Return that
    // was meant for something else never replaces or deletes a preset.
    auto& focusTarget = enteringName ? static_cast<juce::Component&> (presetNameEditor)
                                     : static_cast<juce::Component&> (savePanelCancelButton);
    if (focusTarget.isShowing())
        focusTarget.grabKeyboardFocus();
}

void PluginEditor::closeSavePanel()
{
    savePanelOpen = false;
    savePanelBg.setVisible (false);
}

void PluginEditor::confirmPanel()
{
    if (! savePanelOpen)
        return;

    if (panelMode == PanelMode::confirmDelete)
        deletePresetFromPanel();
    else
        savePresetFromPanel();
}

void PluginEditor::cancelPanel()
{
    // "Back" from the replace question returns to the name, which can then be changed.
    if (panelMode == PanelMode::confirmOverwrite)
        showPanel (PanelMode::enterName);
    else
        closeSavePanel();
}

void PluginEditor::savePresetFromPanel()
{
    const auto name = presetNameEditor.getText().trim();

    if (name.isEmpty())
    {
        closeSavePanel();
        return;
    }

    // Never replace an existing preset without asking.
    if (panelMode == PanelMode::enterName && ownerProcessor.userPresetExists (name))
    {
        showPanel (PanelMode::confirmOverwrite);
        return;
    }

    if (! ownerProcessor.saveUserPreset (name))
    {
        // Stay open: the name is still there to be changed or tried again.
        showPanel (PanelMode::enterName, "Could not save the preset.");
        return;
    }

    closeSavePanel();

    // Show the preset we just saved. The list holds the sanitised file name,
    // which can differ from what was typed.
    currentPresetName.clear();
    const auto savedName = IHaveNoIdeasProcessor::sanitizePresetName (name);

    for (const auto& listed : ownerProcessor.getUserPresetNames())
        if (listed == savedName || (currentPresetName.isEmpty() && listed.equalsIgnoreCase (savedName)))
            currentPresetName = listed;

    refreshPresetCombo();
}

void PluginEditor::deletePresetFromPanel()
{
    const auto name = currentPresetName;
    closeSavePanel();

    if (name.isEmpty())
        return;

    if (! ownerProcessor.deleteUserPreset (name))
        showStatusMessage ("Could not delete preset \"" + name + "\"");

    refreshPresetCombo(); // forgets the current preset once its file is gone
}

juce::Rectangle<int> PluginEditor::getSavePanelBounds() const
{
    return { getWidth() / 2 - 170, 120, 340, 116 };
}

void PluginEditor::layoutSavePanel()
{
    const auto panel = getSavePanelBounds();
    savePanelBg.box = panel;

    // Top to bottom: title, name (field or label), message line, buttons.
    auto content = panel.reduced (14, 10);
    savePanelTitle.setBounds (content.removeFromTop (16));
    content.removeFromTop (6);

    const auto nameRow = content.removeFromTop (26);
    presetNameEditor.setBounds (nameRow);
    savePanelNameLabel.setBounds (nameRow);
    content.removeFromTop (4);

    savePanelMessage.setBounds (content.removeFromTop (14));
    content.removeFromTop (6);

    auto buttons = content.removeFromTop (24);
    savePanelCancelButton.setBounds (buttons.removeFromLeft (84));
    buttons.removeFromLeft (8);
    savePanelOkButton.setBounds (buttons.removeFromLeft (84));
}

bool PluginEditor::keyPressed (const juce::KeyPress& key)
{
    if (savePanelOpen)
    {
        if (key.getKeyCode() == juce::KeyPress::escapeKey)
        {
            closeSavePanel();
            return true;
        }
        return false;
    }

    // Plain Ctrl+Z only, and only while there is something to undo. Every
    // other key - Ctrl+Shift+Z (redo in most hosts) included - is left for
    // the host.
    const auto mods = key.getModifiers();

    if (mods.isCtrlDown() && ! mods.isShiftDown() && ! mods.isAltDown() && ownerProcessor.canUndo())
    {
        const auto character = key.getTextCharacter();
        if (character == 'z' || character == 'Z'
            || key.getKeyCode() == 'z' || key.getKeyCode() == 'Z')
        {
            ownerProcessor.undoPattern();
            return true;
        }
    }

    return false;
}
} // namespace ihni
