#include "PluginEditor.h"
#include "PluginProcessor.h"

#include <cmath>

namespace ihni
{
//==============================================================================
// PatternGridComponent
//==============================================================================
PatternGridComponent::PatternGridComponent (IHaveNoIdeasProcessor& processorIn)
    : processor (processorIn)
{
    setMouseCursor (juce::MouseCursor::CrosshairCursor);
    startTimerHz (30);
}

juce::Rectangle<int> PatternGridComponent::getGridBounds() const
{
    return { leftGutter, topMargin,
             getWidth() - leftGutter - rightMargin,
             getHeight() - topMargin - bottomMargin };
}

void PatternGridComponent::refreshPatternCache()
{
    const int version = processor.getPatternVersion();

    if (version != cachedVersion)
    {
        cachedPattern = processor.snapshotPattern();
        cachedVersion = version;
    }
}

bool PatternGridComponent::pointToCell (juce::Point<float> p, int& stepIndex, int& pitch) const
{
    const auto bounds = getGridBounds();
    const int numSteps = juce::jmax (1, cachedPattern.getNumSteps());

    // Float cell mapping — painting uses the exact same mapping, so the cell
    // under the cursor is always the cell that gets edited, edge pixels included.
    const float cellW = getCellWidth();
    const float cellH = bounds.getHeight() / static_cast<float> (windowRows());

    const int col = static_cast<int> (std::floor ((p.getX() - static_cast<float> (bounds.getX())) / cellW)) + hScrollStep;
    const int rowFromTop = static_cast<int> (std::floor ((p.getY() - static_cast<float> (bounds.getY())) / cellH));

    if (col < 0 || col >= numSteps || rowFromTop < 0 || rowFromTop >= windowRows())
        return false;

    stepIndex = col;
    pitch = windowTopPitch() - rowFromTop;
    return true;
}

float PatternGridComponent::getCellWidth() const
{
    const auto bounds = getGridBounds();
    const int numSteps = juce::jmax (1, cachedPattern.getNumSteps());

    // Steps fill the view when they fit; otherwise they keep a readable
    // minimum width and the view scrolls horizontally.
    return juce::jmax (static_cast<float> (minCellWidth),
                       bounds.getWidth() / static_cast<float> (numSteps));
}

int PatternGridComponent::getVisibleStepCount() const
{
    const auto bounds = getGridBounds();
    return juce::jmax (1, static_cast<int> (std::floor (bounds.getWidth() / getCellWidth() + 0.5f)));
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
    repaint();
}

void PatternGridComponent::resized()
{
    clampScroll();
}

void PatternGridComponent::applyStrokeCell (int stepIndex, int pitch)
{
    if (strokeEraseMode)
        processor.removeNoteAt (stepIndex, pitch);
    else
        processor.addNoteAt (stepIndex, pitch);
}

void PatternGridComponent::updateHover (juce::Point<int> p)
{
    int stepIndex = 0, pitch = 0;
    const bool inside = pointToCell (p.toFloat(), stepIndex, pitch);

    const int newStep = inside ? stepIndex : -1;
    const int newPitch = inside ? pitch : -1;

    if (newStep != hoverStep || newPitch != hoverPitch)
    {
        hoverStep = newStep;
        hoverPitch = newPitch;
        repaint();
    }
}

void PatternGridComponent::mouseDown (const juce::MouseEvent& e)
{
    refreshPatternCache();

    int stepIndex = 0, pitch = 0;
    if (! pointToCell (e.getPosition().toFloat(), stepIndex, pitch))
        return;

    if (e.mods.isRightButtonDown())
    {
        processor.pushUndo();
        processor.clearPitchEverywhere (pitch);
        strokeActive = false;
        return;
    }

    if (! e.mods.isLeftButtonDown())
        return;

    // A stroke adds or removes, decided by the first cell it touches.
    strokeEraseMode = cachedPattern.hasNoteAt (stepIndex, pitch);
    strokeActive = true;
    lastStrokeStep = stepIndex;
    lastStrokePitch = pitch;

    processor.pushUndo();
    applyStrokeCell (stepIndex, pitch);
    updateHover (e.getPosition());
}

void PatternGridComponent::mouseDrag (const juce::MouseEvent& e)
{
    updateHover (e.getPosition());

    if (! strokeActive)
        return;

    int stepIndex = 0, pitch = 0;
    if (! pointToCell (e.getPosition().toFloat(), stepIndex, pitch))
        return;

    if (stepIndex == lastStrokeStep && pitch == lastStrokePitch)
        return;

    lastStrokeStep = stepIndex;
    lastStrokePitch = pitch;
    applyStrokeCell (stepIndex, pitch);
}

void PatternGridComponent::mouseUp (const juce::MouseEvent&)
{
    strokeActive = false;
}

void PatternGridComponent::mouseMove (const juce::MouseEvent& e)
{
    updateHover (e.getPosition());
}

void PatternGridComponent::mouseExit (const juce::MouseEvent&)
{
    hoverStep = -1;
    hoverPitch = -1;
    repaint();
}

void PatternGridComponent::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    // deltaY is about ±1 per notch; smooth wheels deliver fractions, which
    // we accumulate so nothing gets lost.
    wheelRemainder += wheel.deltaY;
    const int notches = static_cast<int> (wheelRemainder);
    if (notches == 0)
        return;
    wheelRemainder -= static_cast<float> (notches);

    // Wheel away from the user (positive delta) moves the view down / right.
    const int direction = notches > 0 ? -1 : 1;

    if (e.mods.isShiftDown())
        hScrollStep -= direction * 4;
    else
        windowBottomPitch += direction * 4;

    clampScroll();
    repaint();
}

void PatternGridComponent::timerCallback()
{
    refreshPatternCache();

    // Keep the playhead in view when the pattern is wider than the view.
    if (hScrollStep > 0)
    {
        const int numSteps = cachedPattern.getNumSteps();
        const int visible = getVisibleStepCount();
        const int currentStep = processor.getCurrentStep();

        if (currentStep >= 0 && currentStep < numSteps
            && (currentStep < hScrollStep || currentStep >= hScrollStep + visible))
        {
            hScrollStep = juce::jlimit (0, juce::jmax (0, numSteps - visible), currentStep - visible / 2);
        }
    }

    repaint();
}

void PatternGridComponent::paint (juce::Graphics& g)
{
    refreshPatternCache();
    clampScroll();

    const auto& pattern = cachedPattern;
    const auto bounds = getGridBounds();
    const int numSteps = juce::jmax (1, pattern.getNumSteps());
    const int rows = windowRows();
    const int bottomPitch = windowBottomPitch;
    const int topPitch = windowTopPitch();
    const float cellW = getCellWidth();
    const float cellH = bounds.getHeight() / static_cast<float> (rows);
    const int visibleSteps = juce::jmin (numSteps - hScrollStep, getVisibleStepCount());
    const int currentStep = processor.getCurrentStep();

    auto cellRect = [&bounds, this, cellW, cellH, topPitch] (int step, int pitch)
    {
        return juce::Rectangle<float> (static_cast<float> (bounds.getX()) + (step - hScrollStep) * cellW,
                                       static_cast<float> (bounds.getBottom()) - (topPitch - pitch + 1) * cellH,
                                       cellW, cellH);
    };

    auto rowRect = [&bounds, this, cellH, topPitch] (int pitch)
    {
        return juce::Rectangle<float> (static_cast<float> (bounds.getX()),
                                       static_cast<float> (bounds.getBottom()) - (topPitch - pitch + 1) * cellH,
                                       static_cast<float> (bounds.getWidth()), cellH);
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
        g.fillRect (bounds.getX() + i * cellW, static_cast<float> (bounds.getY()),
                    1.0f, static_cast<float> (bounds.getHeight()));
    }

    // Current step highlight + playhead (only when visible).
    if (currentStep >= hScrollStep && currentStep < hScrollStep + visibleSteps)
    {
        const float x = bounds.getX() + (currentStep - hScrollStep) * cellW;
        g.setColour (juce::Colour (0x2aff9d00));
        g.fillRect (x, static_cast<float> (bounds.getY()), cellW, static_cast<float> (bounds.getHeight()));
        g.setColour (juce::Colour (0xffff9d00));
        g.fillRect (x, static_cast<float> (bounds.getY()), 2.0f, static_cast<float> (bounds.getHeight()));
    }

    // Notes (visible steps and pitches only).
    for (int step = hScrollStep; step < hScrollStep + visibleSteps; ++step)
    {
        for (const auto& note : pattern.getNotesForStep (step))
        {
            if (note.pitch < bottomPitch || note.pitch > topPitch)
                continue;

            const auto rect = cellRect (step, note.pitch);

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
        const auto rect = cellRect (hoverStep, hoverPitch);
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
                    static_cast<int> (bounds.getX() + i * cellW), 2,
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

    // Save panel: added last so it sits on top of everything.
    savePanelBg.setVisible (false);
    savePanelBg.onBackgroundClick = [this] { closeSavePanel(); };
    savePanelBg.addAndMakeVisible (savePanelBox);
    savePanelBg.addAndMakeVisible (savePanelTitle);
    savePanelBg.addAndMakeVisible (presetNameEditor);
    savePanelBg.addAndMakeVisible (savePanelOkButton);
    savePanelBg.addAndMakeVisible (savePanelCancelButton);
    addAndMakeVisible (savePanelBg);

    savePanelTitle.setText ("Save preset as:", juce::dontSendNotification);
    savePanelTitle.setColour (juce::Label::textColourId, juce::Colour (0xffcccccc));
    savePanelTitle.setFont (juce::Font (juce::FontOptions (12.0f).withStyle ("Bold")));

    presetNameEditor.setFont (juce::Font (juce::FontOptions (13.0f)));
    presetNameEditor.setJustification (juce::Justification::centredLeft);
    presetNameEditor.onReturnKey = [this] { savePresetFromPanel(); };

    randomizeButton.setTooltip ("Generate a new random sequence from Root/Scale/Strength");
    randomPlusButton.setTooltip ("Grow the pattern by one bar and randomize the NEW bar — the drawn part stays");
    evolveButton.setTooltip ("Mutate the pattern a little — every third evolution replays the first bar");
    progressButton.setTooltip ("Grow the pattern by one bar and develop the music further");
    undoButton.setTooltip ("Undo the last change (Ctrl+Z)");
    clearButton.setTooltip ("Remove all notes");
    previewToggle.setTooltip ("Built-in preview synth");
    presetCombo.setTooltip ("Load a user preset");
    savePresetButton.setTooltip ("Save pattern + all settings as a user preset");
    deletePresetButton.setTooltip ("Delete the selected user preset");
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

    presetCombo.onChange = [this] { ownerProcessor.loadUserPreset (presetCombo.getText()); };
    savePresetButton.onClick = [this] { openSavePanel(); };
    savePanelOkButton.onClick = [this] { savePresetFromPanel(); };
    savePanelCancelButton.onClick = [this] { closeSavePanel(); };
    deletePresetButton.onClick = [this]
    {
        const auto name = presetCombo.getText();
        if (name.isNotEmpty() && ! name.startsWith ("("))
            ownerProcessor.deleteUserPreset (name);

        refreshPresetCombo();
    };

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

    styleCombo.addItemList (getStyleNames(), 1);
    rootCombo.addItemList (getNoteNames(), 1);

    juce::StringArray scaleNames;
    for (const auto& scale : getScaleList())
        scaleNames.add (scale.name);
    scaleCombo.addItemList (scaleNames, 1);

    intensityCombo.addItemList (juce::StringArray { "Low", "Medium", "High" }, 1);

    // Pattern length: every bar count from 8 to 64 steps. The attachment maps
    // items linearly onto the parameter range (8..64), so evenly spaced items
    // in steps of 4 line up exactly.
    for (int n = 8; n <= 64; n += 4)
        stepsCombo.addItem (juce::String (n), n);

    // Visible piano-roll range (view setting, not a plugin parameter).
    for (int n = 1; n <= 4; ++n)
        octavesCombo.addItem (juce::String (n), n);
    octavesCombo.setSelectedId (3);
    octavesCombo.onChange = [this] { grid.setOctaveSpan (octavesCombo.getSelectedId()); };
    octavesCombo.setTooltip ("Visible piano-roll range in octaves — the mouse wheel scrolls it");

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
    attachChoice (stepsCombo, IHaveNoIdeasProcessor::paramPatternSteps, stepsAttachment);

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
    rangeLowCombo.addItemList (juce::StringArray { "Off", "C1", "E1", "G1", "C2", "E2" }, 1);
    rangeHighCombo.addItemList (juce::StringArray { "Off", "C2", "E2", "G2", "C3", "E3", "G3", "C4" }, 1);
    attachChoice (rangeLowCombo, IHaveNoIdeasProcessor::paramFxRangeLow, rangeLowAttachment);
    attachChoice (rangeHighCombo, IHaveNoIdeasProcessor::paramFxRangeHigh, rangeHighAttachment);

    startTimerHz (10);
}

void PluginEditor::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff191919));

    // Title bar.
    g.setColour (juce::Colour (0xfff0f0f0));
    g.setFont (juce::Font (juce::FontOptions (14.0f).withStyle ("Bold")));
    g.drawText ("I HAVE NO IDEAS", 12, 4, 200, 18, juce::Justification::left, false);

    g.setColour (juce::Colour (0xff777777));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));
    g.drawText ("Cannabit · generative sequencer", 148, 7, 240, 12,
                juce::Justification::left, false);

    const int generation = ownerProcessor.getStoryGeneration();
    if (generation > 0)
    {
        g.setColour (juce::Colour (0xff8a8a8a));
        g.drawText ("evolutions: " + juce::String (generation),
                    getWidth() - 180, 7, 168, 12, juce::Justification::right, false);
    }

    // Separator below the toolbar.
    g.setColour (juce::Colour (0xff2e2e2e));
    g.fillRect (8, 89, getWidth() - 16, 1);
    g.fillRect (8, 153, getWidth() - 16, 1);

    // Status strip.
    const bool playing = ownerProcessor.getIsTransportPlaying();
    const int step = ownerProcessor.getCurrentStep();

    g.setColour (playing ? juce::Colour (0xff7ad46e) : juce::Colour (0xff8a8a8a));
    g.setFont (juce::Font (juce::FontOptions (11.0f).withStyle ("Bold")));
    g.drawText (playing ? "▶ PLAYING" : "■ STOPPED", 12, getHeight() - 18, 110, 14,
                juce::Justification::left, false);

    if (playing && step >= 0)
    {
        g.setColour (juce::Colour (0xff9a9a9a));
        g.setFont (juce::Font (juce::FontOptions (11.0f)));
        g.drawText ("step " + juce::String (step + 1) + "/"
                        + juce::String (ownerProcessor.snapshotPattern().getNumSteps()),
                    112, getHeight() - 18, 130, 14, juce::Justification::left, false);
    }

    g.setColour (juce::Colour (0xff666666));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));

    juce::String statusRight = "drag: paint notes   ·   right-click: clear row";
    if (const auto* style = ownerProcessor.getCurrentStylePreset())
    {
        statusRight = juce::String (style->name)
                    + (style->suggestedBpm > 0 ? " · suggest " + juce::String (style->suggestedBpm) + " BPM" : "")
                    + "   ·   " + statusRight;
    }

    g.drawText (statusRight, 250, getHeight() - 18, juce::jmax (0, getWidth() - 262), 14,
                juce::Justification::right, false);

    // Save panel overlay.
    if (savePanelOpen)
    {
        g.setColour (juce::Colour (0x99000000));
        g.fillRect (getLocalBounds());

        const auto panel = getSavePanelBounds().toFloat();
        g.setColour (juce::Colour (0xff2a2a2a));
        g.fillRoundedRectangle (panel, 6.0f);
        g.setColour (juce::Colour (0xff5a5a5a));
        g.drawRoundedRectangle (panel.reduced (0.5f), 6.0f, 1.0f);
    }
}

void PluginEditor::resized()
{
    auto area = getLocalBounds();

    area.removeFromTop (26);                 // title bar
    auto toolRow1 = area.removeFromTop (34); // action buttons
    auto toolRow2 = area.removeFromTop (30); // option dropdowns
    auto fxRow = area.removeFromTop (64);    // musical effects

    area = area.reduced (8, 0);
    grid.setBounds (area.withTrimmedBottom (22).reduced (0, 3));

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

    // Row 2: label + dropdown pairs.
    auto r2 = toolRow2.reduced (10, 4);
    auto placeOption = [&r2] (juce::Label& label, juce::ComboBox& combo,
                              int labelWidth, int comboWidth)
    {
        label.setBounds (r2.removeFromLeft (labelWidth));
        r2.removeFromLeft (4);
        combo.setBounds (r2.removeFromLeft (comboWidth));
        r2.removeFromLeft (14);
    };

    placeOption (styleLabel, styleCombo, 34, 128);
    placeOption (rootLabel, rootCombo, 32, 54);
    placeOption (scaleLabel, scaleCombo, 36, 110);
    placeOption (intensityLabel, intensityCombo, 50, 74);
    placeOption (stepsLabel, stepsCombo, 38, 56);
    placeOption (octavesLabel, octavesCombo, 26, 42);

    // FX row: label above, knob below.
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
        c.setBounds (cell.reduced (0, 2));
    };

    placeFxDropdown (rangeLowCombo, rangeLowLabel, 62);
    placeFxDropdown (rangeHighCombo, rangeHighLabel, 62);

    // Save panel overlay.
    savePanelBg.setVisible (savePanelOpen);
    if (savePanelOpen)
    {
        savePanelBg.setBounds (getLocalBounds());
        layoutSavePanel();
    }
}

void PluginEditor::timerCallback()
{
    undoButton.setEnabled (ownerProcessor.canUndo());

    const bool canGrow = ownerProcessor.getPatternNumSteps() < ihni::Pattern::maxSteps;
    randomPlusButton.setEnabled (canGrow);
    progressButton.setEnabled (canGrow);

    repaint();
}

//==============================================================================
// Preset management UI
//==============================================================================
void PluginEditor::refreshPresetCombo()
{
    const auto names = ownerProcessor.getUserPresetNames();

    presetCombo.clear (juce::dontSendNotification);
    presetCombo.addItemList (names, 1);

    const bool hasPresets = names.size() > 0;
    presetCombo.setEnabled (hasPresets);
    deletePresetButton.setEnabled (hasPresets);

    if (hasPresets)
        presetCombo.setSelectedItemIndex (0, juce::dontSendNotification);
    else
        presetCombo.setText ("(no presets)", juce::dontSendNotification);
}

void PluginEditor::openSavePanel()
{
    const auto names = ownerProcessor.getUserPresetNames();
    presetNameEditor.setText ("Pattern " + juce::String (names.size() + 1), false);

    savePanelOpen = true;
    savePanelBg.setVisible (true);
    savePanelBg.toFront (false);
    layoutSavePanel();

    presetNameEditor.grabKeyboardFocus();
    repaint();
}

void PluginEditor::closeSavePanel()
{
    savePanelOpen = false;
    savePanelBg.setVisible (false);
    repaint();
}

void PluginEditor::savePresetFromPanel()
{
    const auto name = presetNameEditor.getText().trim();

    if (name.isNotEmpty())
    {
        ownerProcessor.saveUserPreset (name);
        closeSavePanel();
        refreshPresetCombo();

        // Select the preset we just saved.
        for (int i = 0; i < presetCombo.getNumItems(); ++i)
            if (presetCombo.getItemText (i).equalsIgnoreCase (name))
            {
                presetCombo.setSelectedItemIndex (i, juce::dontSendNotification);
                break;
            }
    }
    else
        closeSavePanel();
}

juce::Rectangle<int> PluginEditor::getSavePanelBounds() const
{
    return { getWidth() / 2 - 170, 120, 340, 100 };
}

void PluginEditor::layoutSavePanel()
{
    const auto panel = getSavePanelBounds();

    savePanelBox.setBounds (panel);
    savePanelTitle.setBounds (panel.reduced (14, 10).removeFromTop (16));
    presetNameEditor.setBounds (panel.getX() + 14, panel.getY() + 32,
                                panel.getWidth() - 28, 26);

    auto buttons = panel.reduced (14, 64);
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

    if (key.getModifiers().isCtrlDown())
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