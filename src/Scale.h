#pragma once

#include <juce_core/juce_core.h>

#include <algorithm>
#include <array>
#include <vector>

namespace ihni
{
/** A musical scale: display name + interval pattern in semitones from the root. */
struct ScaleInfo
{
    const char* name;
    std::vector<int> intervals;
};

/** Available scales, in the order shown in the Scale dropdown. */
inline const std::vector<ScaleInfo>& getScaleList()
{
    static const std::vector<ScaleInfo> scales = {
        { "Natural Minor",    { 0, 2, 3, 5, 7, 8, 10 } },
        { "Harmonic Minor",   { 0, 2, 3, 5, 7, 8, 11 } },
        { "Dorian",           { 0, 2, 3, 5, 7, 9, 10 } },
        { "Phrygian",         { 0, 1, 3, 5, 7, 8, 10 } },
        { "Major",            { 0, 2, 4, 5, 7, 9, 11 } },
        { "Minor Pentatonic", { 0, 3, 5, 7, 10 } },
        { "Chromatic",        { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 } },
    };
    return scales;
}

inline int getScaleCount()
{
    return static_cast<int> (getScaleList().size());
}

inline int clampScaleIndex (int scaleIndex)
{
    const auto count = getScaleList().size();
    return juce::jlimit (0, static_cast<int> (count) - 1, scaleIndex);
}

inline juce::String getScaleName (int scaleIndex)
{
    return getScaleList()[static_cast<size_t> (clampScaleIndex (scaleIndex))].name;
}

/** True if the pitch belongs to the scale (root-relative pitch class check). */
inline bool isPitchInScale (int pitch, int root, int scaleIndex)
{
    const auto& info = getScaleList()[static_cast<size_t> (clampScaleIndex (scaleIndex))];
    const int pitchClass = ((pitch - root) % 12 + 12) % 12;

    return std::find (info.intervals.begin(), info.intervals.end(), pitchClass)
           != info.intervals.end();
}

/** Note names for the Root dropdown (index = MIDI pitch class 0..11). */
inline juce::StringArray getNoteNames()
{
    return { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
}

/** "C#2"-style name for a MIDI pitch, used in the status strip. */
inline juce::String getNoteName (int pitch)
{
    static const char* names[] = { "C", "C#", "D", "D#", "E", "F",
                                   "F#", "G", "G#", "A", "A#", "B" };
    const int pitchClass = ((pitch % 12) + 12) % 12;
    const int octave = pitch / 12 - 1;
    return juce::String (names[pitchClass]) + juce::String (octave);
}
} // namespace ihni