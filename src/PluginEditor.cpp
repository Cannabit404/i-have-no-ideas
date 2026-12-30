#include "PluginEditor.h"
#include "PluginProcessor.h"

namespace ihni
{
//==============================================================================
PatternGridComponent::PatternGridComponent (IHaveNoIdeasProcessor& processorIn)
    : processor (processorIn)
{
    startTimerHz (30);
}

juce::Rectangle<int> PatternGridComponent::getGridBounds() const
{
    return { leftGutter, topMargin,
             getWidth() - leftGutter - rightMargin,
             getHeight() - topMargin - bottomMargin };
}

int PatternGridComponent::getStepWidth (int numSteps) const
{
    const auto bounds = getGridBounds();
    return juce::jmax (1, bounds.getWidth() / juce::jmax (1, numSteps));
}

int PatternGridComponent::getRowHeight() const
{
    const auto bounds = getGridBounds();
    return juce::jmax (1, bounds.getHeight() / (maxPitch - minPitch + 1));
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

bool PatternGridComponent::pointToCell (juce::Point<int> p, int& stepIndex, int& pitch) const
{
    const auto bounds = getGridBounds();
    if (! bounds.contains (p))
        return false;

    const int numSteps = cachedPattern.getNumSteps();
    const int stepWidth = getStepWidth (numSteps);
    const int rowHeight = getRowHeight();

    stepIndex = (p.getX() - bounds.getX()) / stepWidth;
    pitch = maxPitch - (p.getY() - bounds.getY()) / rowHeight;

    return stepIndex >= 0 && stepIndex < numSteps && pitch >= minPitch && pitch <= maxPitch;
}

void PatternGridComponent::mouseDown (const juce::MouseEvent& e)
{
    refreshPatternCache();

    int stepIndex = 0, pitch = 0;
    if (! pointToCell (e.getPosition(), stepIndex, pitch))
        return;

    if (e.mods.isRightButtonDown())
        processor.clearPitchEverywhere (pitch);
    else
        processor.toggleNoteAt (stepIndex, pitch);
}

void PatternGridComponent::timerCallback()
{
    repaint();
}

void PatternGridComponent::paint (juce::Graphics& g)
{
    refreshPatternCache();

    const auto& pattern = cachedPattern;
    const auto bounds = getGridBounds();
    const int numSteps = pattern.getNumSteps();
    const int stepWidth = getStepWidth (numSteps);
    const int rowHeight = getRowHeight();
    const int currentStep = processor.getCurrentStep();

    // Grid background.
    g.setColour (juce::Colour (0xff232323));
    g.fillRoundedRectangle (bounds.toFloat(), 4.0f);

    // Piano-style row shading (darker for black keys).
    for (int pitch = minPitch; pitch <= maxPitch; ++pitch)
    {
        const bool isBlackKey = [] (int p)
        {
            switch (p % 12)
            {
                case 1: case 3: case 6: case 8: case 10: return true;
                default: return false;
            }
        } (pitch);

        const int y = bounds.getBottom() - (pitch - minPitch + 1) * rowHeight;
        g.setColour (isBlackKey ? juce::Colour (0xff1d1d1d) : juce::Colour (0xff2a2a2a));
        g.fillRect (bounds.getX(), y, bounds.getWidth(), rowHeight);
    }

    // Step and beat grid lines.
    for (int step = 0; step <= numSteps; ++step)
    {
        const int x = bounds.getX() + step * stepWidth;
        const bool isBeat = (step % ihni::Pattern::stepsPerBeat) == 0;
        g.setColour (isBeat ? juce::Colour (0xff4a4a4a) : juce::Colour (0xff303030));
        g.fillRect (x, bounds.getY(), 1, bounds.getHeight());
    }

    // Current step highlight + playhead.
    if (currentStep >= 0 && currentStep < numSteps)
    {
        const int x = bounds.getX() + currentStep * stepWidth;
        g.setColour (juce::Colour (0x2aff9d00));
        g.fillRect (x, bounds.getY(), stepWidth, bounds.getHeight());
        g.setColour (juce::Colour (0xffff9d00));
        g.fillRect (x, bounds.getY(), 2, bounds.getHeight());
    }

    // Notes.
    for (int step = 0; step < numSteps; ++step)
    {
        for (const auto& note : pattern.getNotesForStep (step))
        {
            if (note.pitch < minPitch || note.pitch > maxPitch)
                continue;

            const int x = bounds.getX() + step * stepWidth + 1;
            const int y = bounds.getBottom() - (note.pitch - minPitch + 1) * rowHeight + 1;
            const int w = juce::jmax (4, static_cast<int> ((stepWidth - 2) * note.gate));

            // Velocity shifts the colour from teal (soft) to orange (accent).
            const float t = juce::jlimit (0.0f, 1.0f, note.velocity);
            const auto colour = juce::Colour::fromRGB (
                static_cast<juce::uint8> (juce::jlimit (0.0f, 1.0f, 0.18f + 0.82f * t) * 255.0f),
                static_cast<juce::uint8> (juce::jlimit (0.0f, 1.0f, 0.78f - 0.30f * t) * 255.0f),
                static_cast<juce::uint8> (juce::jlimit (0.0f, 1.0f, 0.62f - 0.50f * t) * 255.0f));

            g.setColour (colour);
            g.fillRoundedRectangle (static_cast<float> (x), static_cast<float> (y),
                                    static_cast<float> (w), static_cast<float> (rowHeight - 2), 2.0f);
        }
    }

    // Pitch labels (C notes).
    g.setColour (juce::Colour (0xff8a8a8a));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));
    for (int pitch = minPitch; pitch <= maxPitch; ++pitch)
    {
        if (pitch % 12 != 0)
            continue;

        const int y = bounds.getBottom() - (pitch - minPitch + 1) * rowHeight;
        const int octave = pitch / 12 - 1;
        g.drawText ("C" + juce::String (octave),
                    0, y, leftGutter - 6, rowHeight, juce::Justification::centredRight, false);
    }

    // Step numbers.
    for (int step = 0; step < numSteps; ++step)
    {
        const int x = bounds.getX() + step * stepWidth;
        const bool isBeat = (step % ihni::Pattern::stepsPerBeat) == 0;
        g.setColour (isBeat ? juce::Colour (0xffb0b0b0) : juce::Colour (0xff606060));
        g.setFont (juce::Font (juce::FontOptions (10.0f).withStyle (isBeat ? "Bold" : "Regular")));
        g.drawText (juce::String (step + 1), x, 4, stepWidth, topMargin - 8,
                    juce::Justification::centred, false);
    }
}

//==============================================================================
PluginEditor::PluginEditor (IHaveNoIdeasProcessor& audioProcessor)
    : AudioProcessorEditor (&audioProcessor),
      ownerProcessor (audioProcessor),
      grid (audioProcessor)
{
    addAndMakeVisible (grid);
    setSize (620, 420);
}

void PluginEditor::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff191919));

    g.setColour (juce::Colour (0xfff0f0f0));
    g.setFont (juce::Font (juce::FontOptions (15.0f).withStyle ("Bold")));
    g.drawText ("I HAVE NO IDEAS", 12, 6, getWidth() - 24, 16,
                juce::Justification::left, false);

    g.setColour (juce::Colour (0xff777777));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));
    g.drawText ("Cannabit · generative sequencer",
                12, 22, getWidth() - 24, 12, juce::Justification::left, false);

    // Footer: transport state + hints.
    const bool playing = ownerProcessor.getIsTransportPlaying();
    g.setColour (playing ? juce::Colour (0xff7ad46e) : juce::Colour (0xff8a8a8a));
    g.setFont (juce::Font (juce::FontOptions (11.0f).withStyle ("Bold")));
    g.drawText (playing ? "▶ PLAYING" : "■ STOPPED",
                12, getHeight() - 20, 120, 14, juce::Justification::left, false);

    g.setColour (juce::Colour (0xff666666));
    g.setFont (juce::Font (juce::FontOptions (10.0f)));
    g.drawText ("click: toggle · right-click: clear row · synth track: MIDI From → here",
                140, getHeight() - 20, getWidth() - 152, 14,
                juce::Justification::right, false);
}

void PluginEditor::resized()
{
    grid.setBounds (getLocalBounds());
}
} // namespace ihni