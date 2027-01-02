#include "Generator.h"
#include "Pattern.h"
#include "Scale.h"
#include "StylePresets.h"

#include <juce_core/juce_core.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

// Headless test for the pattern model and the generators. Every run is seeded
// (pass another seed as the first argument), so a failure can be repeated:
// each FAIL line names the invariant and the case that broke it.

namespace
{
using ihni::GenerateOptions;
using ihni::Pattern;

//==============================================================================
// Reporting: one FAIL line for the first violation of each invariant, the
// following ones are only counted (a broken generator breaks them thousands
// of times).
struct BrokenInvariant
{
    const char* name;
    long long count;
};

std::vector<BrokenInvariant> brokenInvariants;
long long checksDone = 0;

/** The case a check belongs to: enough to run it again. */
struct Case
{
    const char* what = "";
    const GenerateOptions* opts = nullptr;
    int steps = 0;
    juce::int64 seed = 0;
};

void fail (const char* invariant, const Case& c)
{
    for (auto& known : brokenInvariants)
        if (std::strcmp (known.name, invariant) == 0)
        {
            ++known.count;
            return;
        }

    brokenInvariants.push_back ({ invariant, 1 });

    std::printf ("FAIL: %s [%s", invariant, c.what);
    if (c.opts != nullptr)
        std::printf (", style=%s root=%d scale=%d intensity=%d generation=%d",
                     c.opts->style != nullptr ? c.opts->style->name : "Off",
                     c.opts->root, c.opts->scaleIndex, c.opts->intensity, c.opts->generation);
    if (c.steps > 0)
        std::printf (", steps=%d", c.steps);
    std::printf (", seed=%lld]\n", static_cast<long long> (c.seed));
}

bool expect (bool ok, const char* invariant, const Case& c)
{
    ++checksDone;
    if (! ok)
        fail (invariant, c);
    return ok;
}

//==============================================================================
bool sameNote (const ihni::StepNote& a, const ihni::StepNote& b)
{
    // Bit-exact on purpose: a saved pattern has to come back unchanged.
    return a.pitch == b.pitch
           && std::memcmp (&a.velocity, &b.velocity, sizeof (float)) == 0
           && std::memcmp (&a.gate, &b.gate, sizeof (float)) == 0;
}

bool sameStep (const Pattern& a, const Pattern& b, int step)
{
    const auto& x = a.getNotesForStep (step);
    const auto& y = b.getNotesForStep (step);

    if (x.size() != y.size())
        return false;

    for (size_t i = 0; i < x.size(); ++i)
        if (! sameNote (x[i], y[i]))
            return false;

    return true;
}

bool samePattern (const Pattern& a, const Pattern& b)
{
    if (a.getNumSteps() != b.getNumSteps())
        return false;

    for (int step = 0; step < a.getNumSteps(); ++step)
        if (! sameStep (a, b, step))
            return false;

    return true;
}

size_t countNotesFrom (const Pattern& p, int firstStep)
{
    size_t total = 0;
    for (int step = firstStep; step < p.getNumSteps(); ++step)
        total += p.getNotesForStep (step).size();
    return total;
}

//==============================================================================
/** What every pattern has to satisfy, whoever made it. */
void checkStructure (const Pattern& p, const Case& c)
{
    expect (p.getNumSteps() >= 1 && p.getNumSteps() <= Pattern::maxSteps, "step count within 1..maxSteps", c);

    for (int step = 0; step < p.getNumSteps(); ++step)
    {
        const auto& notes = p.getNotesForStep (step);

        if (! expect (notes.size() <= static_cast<size_t> (Pattern::maxNotesPerStep),
                      "at most maxNotesPerStep notes on a step", c))
            continue; // do not crawl through a pile of thousands

        for (size_t i = 0; i < notes.size(); ++i)
        {
            const auto& n = notes[i];
            expect (n.pitch >= 0 && n.pitch <= 127, "pitch within 0..127", c);
            expect (std::isfinite (n.velocity) && n.velocity >= 0.0f && n.velocity <= 1.0f,
                    "velocity finite and within 0..1", c);
            expect (std::isfinite (n.gate) && n.gate >= 0.05f && n.gate <= 1.0f,
                    "gate finite and within 0.05..1", c);

            for (size_t k = 0; k < i; ++k)
                expect (notes[k].pitch != n.pitch, "one note per step and pitch", c);
        }
    }
}

/** What the generators promise for material they made themselves: inside the
 *  style range, audible, and in the scale. The one exception to the scale are
 *  the chromatic neighbours of the root in styles with approach notes. */
void checkGenerated (const Pattern& p, const Case& c)
{
    checkStructure (p, c);

    int rangeMin = 0, rangeMax = 0;
    ihni::getGeneratorRange (*c.opts, rangeMin, rangeMax);

    const bool approachNotes = c.opts->style != nullptr && c.opts->style->approachChance > 0.0f;

    for (int step = 0; step < p.getNumSteps(); ++step)
        for (const auto& n : p.getNotesForStep (step))
        {
            expect (n.pitch >= rangeMin && n.pitch <= rangeMax, "generated pitch inside the style range", c);
            expect (n.velocity >= 0.2f && n.gate >= 0.2f, "generated note audible (velocity and gate not near zero)", c);

            if (! ihni::isPitchInScale (n.pitch, c.opts->root, c.opts->scaleIndex))
            {
                const int interval = ((n.pitch - c.opts->root) % 12 + 12) % 12;
                expect (approachNotes && (interval == 1 || interval == 11),
                        "generated pitch in the scale (approach-note styles: or next to the root)", c);
            }
        }
}

/** Evolve keeps the amount of notes in bounds. A pattern within
 *  getEvolveNoteLimit() stays between four notes (or what there was, if that
 *  was fewer) and that limit. A pattern that holds more was drawn that dense
 *  and keeps its number of notes: Evolve must not thin it out either. */
bool checkEvolveBudget (size_t before, const Pattern& p, const Case& c)
{
    const size_t after = p.countNotes();
    const size_t limit = static_cast<size_t> (ihni::getEvolveNoteLimit (*c.opts, p.getNumSteps()));

    if (before == 0)
        return true; // an empty pattern is filled by Randomize, which has no such limit

    if (before > limit)
        return expect (after == before, "evolve keeps the number of notes of a pattern over the note limit", c);

    const bool floorOk = expect (after >= juce::jmin (before, static_cast<size_t> (4)),
                                 "evolve keeps at least four notes", c);
    const bool limitOk = expect (after <= limit,
                                 "evolve does not pile up notes (stays within getEvolveNoteLimit)", c);
    return floorOk && limitOk;
}

/** Random+ / Progress: one more beat, the old part untouched, the new part not silent. */
void checkExtension (const Pattern& before, const Pattern& after, const Case& c)
{
    const int oldSteps = before.getNumSteps();

    if (oldSteps >= Pattern::maxSteps)
    {
        expect (samePattern (before, after), "extending a full-length pattern changes nothing", c);
        return;
    }

    expect (after.getNumSteps() == juce::jmin (Pattern::maxSteps, oldSteps + Pattern::stepsPerBeat),
            "extension adds one beat (up to maxSteps)", c);

    bool oldPartSame = after.getNumSteps() >= oldSteps;
    for (int step = 0; oldPartSame && step < oldSteps; ++step)
        oldPartSame = sameStep (before, after, step);

    expect (oldPartSame, "extension leaves the existing steps untouched", c);
    expect (countNotesFrom (after, oldSteps) > 0, "extension puts notes into the new beat", c);
}

void checkRoundTrip (const Pattern& p, const Case& c)
{
    const auto json = p.toJson();

    Pattern restored;
    restored.prepare (3);
    restored.addNote (1, 99);

    if (expect (restored.fromJson (json), "fromJson accepts what toJson wrote", c))
    {
        expect (samePattern (p, restored), "json round trip is exact (steps, pitch, velocity, gate)", c);
        expect (restored.toJson() == json, "json round trip is a fixed point", c);
    }
}

//==============================================================================
void testPatternEditing()
{
    Case c;
    c.what = "pattern editing";

    Pattern p;
    expect (p.addNote (3, 40, 0.5f, 0.5f) && p.countNotes() == 1, "addNote adds a note", c);
    expect (p.addNote (3, 40, 0.9f, 0.25f) && p.countNotes() == 1,
            "addNote on an existing step and pitch does not add a second note", c);
    expect (p.getNotesForStep (3).size() == 1
            && p.getNotesForStep (3)[0].velocity > 0.89f && p.getNotesForStep (3)[0].gate < 0.26f,
            "addNote on an existing step and pitch replaces velocity and gate", c);

    expect (! p.addNote (-1, 40) && ! p.addNote (p.getNumSteps(), 40) && p.countNotes() == 1,
            "addNote rejects an invalid step", c);

    // Polyphony limit.
    for (int i = 0; i < Pattern::maxNotesPerStep; ++i)
        expect (p.addNote (5, 30 + i), "a step takes maxNotesPerStep notes", c);
    expect (! p.addNote (5, 100), "addNote returns false when the step is full", c);
    expect (p.addNote (5, 31, 0.1f, 0.1f), "a full step still lets an existing note be updated", c);
    expect (p.getNotesForStep (5).size() == static_cast<size_t> (Pattern::maxNotesPerStep),
            "a step never holds more than maxNotesPerStep notes", c);
    expect (! p.toggleNote (5, 100) && ! p.hasNoteAt (5, 100), "toggleNote on a full step reports no note", c);
    p.clearStep (5);
    expect (p.getNotesForStep (5).empty() && p.countNotes() == 1, "clearStep empties one step only", c);

    // Out-of-range and non-finite values.
    p.addNote (6, 500, 7.0f, 9.0f);
    p.addNote (6, -500, -7.0f, -9.0f);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    p.addNote (7, 50, nan, nan);
    p.addNote (7, 51, infinity, -infinity);
    expect (p.getNotesForStep (7).size() == 2, "addNote takes a note with unusable velocity or gate", c);
    expect (p.hasNoteAt (6, 127) && p.hasNoteAt (6, 0), "addNote limits the pitch to 0..127", c);
    checkStructure (p, c);

    // toggle / remove / has agree with each other.
    Pattern q;
    expect (q.toggleNote (0, 60) && q.hasNoteAt (0, 60), "toggleNote adds an absent note", c);
    expect (! q.toggleNote (0, 60) && ! q.hasNoteAt (0, 60) && q.countNotes() == 0, "toggleNote removes a present note", c);
    expect (q.toggleNote (0, 200) && ! q.toggleNote (0, 200) && q.countNotes() == 0,
            "toggleNote finds the note again for an out-of-range pitch", c);
    q.addNote (2, 60);
    expect (q.removeNote (2, 60) && ! q.hasNoteAt (2, 60) && ! q.removeNote (2, 60), "removeNote removes the note once", c);
    expect (! q.toggleNote (99, 60) && ! q.removeNote (-1, 60) && ! q.hasNoteAt (99, 60)
            && q.getNotesForStep (-1).empty() && q.getNotesForStep (99).empty(),
            "invalid steps are rejected by the editing calls", c);

    // changeNotePitch.
    q.addNote (4, 60, 0.3f, 0.4f);
    q.addNote (4, 67);
    expect (q.changeNotePitch (4, 60, 72) && q.hasNoteAt (4, 72) && ! q.hasNoteAt (4, 60),
            "changeNotePitch moves the note", c);
    expect (! q.changeNotePitch (4, 72, 67) && q.hasNoteAt (4, 72) && q.getNotesForStep (4).size() == 2,
            "changeNotePitch refuses a pitch the step already holds", c);
    expect (! q.changeNotePitch (4, 72, 128) && ! q.changeNotePitch (4, 72, -1) && ! q.changeNotePitch (4, 11, 12)
            && ! q.changeNotePitch (99, 72, 73),
            "changeNotePitch refuses invalid pitches, steps and missing notes", c);
    checkStructure (q, c);

    // Asking for a step that does not exist must not leak between patterns.
    Pattern x, y;
    x.getStepNotesMutable (99).push_back ({ 60, 1.0f, 1.0f });
    expect (y.getStepNotesMutable (-1).empty() && x.getStepNotesMutable (99).empty()
            && x.countNotes() == 0 && y.countNotes() == 0,
            "getStepNotesMutable for an invalid step shares nothing", c);

    // Resize with wrapping + extend.
    Pattern t;
    t.prepare (8);
    t.addNote (0, 36);
    t.addNote (7, 43);

    t.resizeAndWrap (16);
    expect (t.getNumSteps() == 16 && t.countNotes() == 4
            && t.hasNoteAt (0, 36) && t.hasNoteAt (8, 36) && t.hasNoteAt (7, 43) && t.hasNoteAt (15, 43),
            "resizeAndWrap 8->16 tiles the pattern", c);

    t.resizeAndWrap (8);
    expect (t.getNumSteps() == 8 && t.countNotes() == 2, "resizeAndWrap 16->8 keeps the first part", c);

    t.extend (12);
    expect (t.getNumSteps() == 12 && t.countNotes() == 2 && t.getNotesForStep (11).empty(),
            "extend leaves the new steps empty", c);

    t.extend (4);
    expect (t.getNumSteps() == 12, "extend never shrinks", c);

    for (const int length : { -1000000, -1, 0, 1, 64, 65, 1000000 })
    {
        t.prepare (length);
        expect (t.getNumSteps() == juce::jlimit (1, Pattern::maxSteps, length) && t.countNotes() == 0,
                "prepare limits the length to 1..maxSteps and clears", c);
    }
}

//==============================================================================
void testStyleData()
{
    Case c;
    c.what = "style and scale tables";

    expect (ihni::getScaleCount() == 7 && ihni::getNoteNames().size() == 12, "seven scales, twelve note names", c);

    for (int scale = 0; scale < ihni::getScaleCount(); ++scale)
    {
        // The generators rely on both: the root ends every search for a scale
        // note, and the drone / fifth notes are only in the scale if 7 is.
        expect (ihni::isPitchInScale (0, 0, scale) && ihni::isPitchInScale (7, 0, scale),
                "every scale contains root and fifth", c);

        for (int root = -24; root <= 24; ++root)
            for (int pitch = -40; pitch <= 140; ++pitch)
                expect (ihni::isPitchInScale (pitch, root, scale) == ihni::isPitchInScale (pitch + 12, root + 24, scale),
                        "isPitchInScale only depends on the pitch class", c);
    }

    expect (ihni::clampScaleIndex (-5) == 0 && ihni::clampScaleIndex (99) == ihni::getScaleCount() - 1,
            "clampScaleIndex", c);
    expect (ihni::getNoteName (24) == "C1" && ihni::getNoteName (36) == "C2" && ihni::getNoteName (43) == "G2"
            && ihni::getNoteName (60) == "C4" && ihni::getNoteName (127) == "G9",
            "getNoteName", c);

    const auto& styles = ihni::getStyleList();
    expect (ihni::getStyleCount() == 9 && ihni::findStyleByIndex (0) == nullptr && ihni::findStyleByIndex (-3) == nullptr
            && ihni::findStyleByIndex (1) == &styles[1] && ihni::findStyleByIndex (99) == &styles.back(),
            "findStyleByIndex: nullptr for Off, clamped otherwise", c);

    for (const auto& style : styles)
    {
        c.what = style.name;

        bool weightsOk = true;
        for (const auto weight : style.stepWeights)
            weightsOk = weightsOk && weight > 0.0f && weight < 4.0f;

        expect (weightsOk, "style: sixteen positive step weights", c);
        expect (style.root >= 0 && style.root < 12 && style.scaleIndex >= 0 && style.scaleIndex < ihni::getScaleCount()
                && style.intensity >= 0 && style.intensity <= 2,
                "style: root, scale and strength are valid choices", c);
        expect (style.steps >= 8 && style.steps <= Pattern::maxSteps && style.steps % Pattern::stepsPerBeat == 0,
                "style: length is a number of beats within 8..64", c);
        expect (style.gateShortMin <= style.gateShortMax && style.gateLongMin <= style.gateLongMax
                && style.gateShortMin >= 0.25f && style.gateLongMax <= 1.0f,
                "style: gate ranges are ordered and audible", c);

        // Octave folding needs a full octave of room inside the grid.
        expect (juce::jmin (60, style.maxPitch) - juce::jmax (24, style.minPitch) >= 12,
                "style: pitch range spans at least an octave of the grid", c);
    }

    c.what = "evolve note limit";
    for (int styleIndex = 0; styleIndex < ihni::getStyleCount(); ++styleIndex)
        for (int intensity = 0; intensity <= 2; ++intensity)
            for (int steps = 1; steps <= Pattern::maxSteps; ++steps)
            {
                const GenerateOptions opts { 0, 0, intensity, 0, ihni::findStyleByIndex (styleIndex) };
                const int limit = ihni::getEvolveNoteLimit (opts, steps);

                // Bounded, but with room: not below the four-note minimum and
                // not above three notes for every two steps.
                expect (limit >= 4 && limit <= juce::jmax (4, steps + steps / 2 + 1),
                        "getEvolveNoteLimit is a sensible bound for every style and length", c);
            }

    c.what = "octave folding";
    expect (ihni::foldPitchIntoRange (45, 24, 40) == 33 && ihni::foldPitchIntoRange (52, 24, 40) == 40
            && ihni::foldPitchIntoRange (23, 24, 43) == 35 && ihni::foldPitchIntoRange (30, 24, 40) == 30
            && ihni::foldPitchIntoRange (100, 24, 40) == 40 && ihni::foldPitchIntoRange (-20, 24, 40) == 28,
            "foldPitchIntoRange moves by octaves", c);
    expect (ihni::foldPitchIntoRange (0, 30, 31) == 31 && ihni::foldPitchIntoRange (90, 30, 31) == 30,
            "foldPitchIntoRange stays inside a range narrower than an octave", c);
}

//==============================================================================
void testJson (juce::int64 seed)
{
    Case c;
    c.what = "json";
    c.seed = seed;

    // What v0.7.0 wrote for the demo pattern.
    const char* demoJson = R"({"steps": 16, "notes": [[[36, 1.0, 1.0]], [], [[36, 0.600000023841858, 1.0]], )"
                           R"([[39, 0.800000011920929, 1.0]], [[36, 0.899999976158142, 1.0]], [], )"
                           R"([[34, 0.699999988079071, 1.0]], [], [[36, 1.0, 1.0]], [], [[36, 0.600000023841858, 1.0]], )"
                           R"([[43, 0.75, 1.0]], [[34, 0.800000011920929, 1.0]], [], [[31, 0.899999976158142, 1.0]], []]})";

    const Pattern demo = ihni::makeDemoPattern();
    {
        Pattern p;
        expect (p.fromJson (demoJson) && samePattern (p, demo), "a v0.7.0 pattern still loads", c);
        checkRoundTrip (demo, c);
    }

    // v0.7.0 could save stacked copies of a note: they collapse, the last one counts.
    {
        Pattern p;
        const bool ok = p.fromJson (R"({"steps": 8, "notes": [[[36, 1.0, 1.0], [36, 0.5, 0.5], [43, 0.75, 1.0], [36, 0.25, 0.5]], [[40, 0.5, 1.0]]]})");
        expect (ok && p.getNumSteps() == 8 && p.countNotes() == 3 && p.getNotesForStep (0).size() == 2
                && p.getNotesForStep (0)[0].pitch == 36 && p.getNotesForStep (0)[0].velocity < 0.3f,
                "duplicate notes of an old file collapse into one", c);
        checkStructure (p, c);
    }

    // Round trip of arbitrary valid patterns.
    juce::Random rng (seed);
    for (int trial = 0; trial < 300; ++trial)
    {
        Pattern p;
        p.prepare (1 + rng.nextInt (Pattern::maxSteps));
        c.steps = p.getNumSteps();

        for (int i = rng.nextInt (120); --i >= 0;)
        {
            // One draw per statement: the order of evaluation inside a call
            // differs between compilers, and a seed should mean one pattern.
            const int step = rng.nextInt (p.getNumSteps());
            const int pitch = rng.nextInt (128);
            const float velocity = rng.nextFloat();
            p.addNote (step, pitch, velocity, rng.nextFloat());
        }

        checkStructure (p, c);
        checkRoundTrip (p, c);
    }

    c.steps = 0;

    // Files are not trusted. { text, accepted, steps, notes } - a refused text
    // must leave the pattern exactly as it was.
    struct Hostile
    {
        const char* json;
        bool accepted;
        int steps;
        int notes;
    };

    const Hostile hostile[] = {
        { "", false, 0, 0 },
        { "garbage", false, 0, 0 },
        { "[]", false, 0, 0 },
        { "42", false, 0, 0 },
        { "null", false, 0, 0 },
        { "{}", false, 0, 0 },
        { R"({"steps":16})", false, 0, 0 },
        { R"({"notes":[]})", false, 0, 0 },
        { R"({"steps":"abc","notes":[]})", false, 0, 0 },
        { R"({"steps":"32","notes":[]})", false, 0, 0 },
        { R"({"steps":"nan","notes":[]})", false, 0, 0 },
        { R"({"steps":null,"notes":[]})", false, 0, 0 },
        { R"({"steps":true,"notes":[]})", false, 0, 0 },
        { R"({"steps":[16],"notes":[]})", false, 0, 0 },
        { R"({"steps":{"a":1},"notes":[]})", false, 0, 0 },
        { R"({"steps":16,"notes":5})", false, 0, 0 },
        { R"({"steps":16,"notes":"x"})", false, 0, 0 },
        { R"({"steps":16,"notes":{"0":[[36]]}})", false, 0, 0 },
        { R"({"steps":16,"notes":[[[36,NaN,1]]]})", false, 0, 0 },
        { R"({"steps":16,"notes":[[[36,0.8,1]]])", false, 0, 0 },

        { R"({"steps":0,"notes":[]})", true, 1, 0 },
        { R"({"steps":-5,"notes":[[[36,0.8,1]]]})", true, 1, 1 },
        { R"({"steps":1000000000,"notes":[]})", true, 64, 0 },
        { R"({"steps":99999999999999,"notes":[]})", true, 64, 0 },
        { R"({"steps":1e300,"notes":[]})", true, 64, 0 },
        { R"({"steps":-1e300,"notes":[]})", true, 1, 0 },
        { R"({"steps":1e999,"notes":[]})", true, 64, 0 },
        { R"({"steps":16.9,"notes":[]})", true, 16, 0 },
        { R"({"steps":16,"notes":[]})", true, 16, 0 },
        { R"({"steps":16,"notes":[5,"x",null,{"a":1},[36,0.5,1]]})", true, 16, 0 },
        { R"({"steps":16,"notes":[[[36]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[]]]})", true, 16, 0 },
        { R"({"steps":16,"notes":[[[[36,0.5,1]]]]})", true, 16, 0 },
        { R"({"steps":16,"notes":[[["x","y","z"]]]})", true, 16, 0 },
        { R"({"steps":16,"notes":[[["36",0.5,1]]]})", true, 16, 0 },
        { R"({"steps":16,"notes":[[[200,7,100],[-3,-1,-1],[36,0,0]]]})", true, 16, 3 },
        { R"({"steps":16,"notes":[[[1e99,0.5,1],[-1e99,0.5,1],[1e999,0.5,1]]]})", true, 16, 2 },
        { R"({"steps":16,"notes":[[[36,"nan",1]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[36,0.8,"nan"]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[36,"inf","-inf"]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[36,1e999,-1e999]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[36,null,[1]]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[36,1e300,-1e300]]]})", true, 16, 1 },
        { R"({"steps":2,"notes":[[[36]],[[37]],[[38]],[[39]]]})", true, 2, 2 },
        { R"({"steps":16,"notes":[[[36,0.8,1],[36,0.8,1],[36,0.8,1]]]})", true, 16, 1 },
        { R"({"steps":16,"notes":[[[1],[2],[3],[4],[5],[6],[7],[8],[9],[10],[11],[12],[13],[14],[15],[16],[17],[18],[19],[20]]]})", true, 16, 16 },
    };

    for (const auto& h : hostile)
    {
        c.what = h.json;

        Pattern p = demo;
        const bool ok = p.fromJson (h.json);

        expect (ok == h.accepted, "fromJson accepts patterns and refuses everything else", c);
        checkStructure (p, c);

        if (! ok)
            expect (samePattern (p, demo), "a refused json text leaves the pattern unchanged", c);
        else if (h.accepted)
            expect (p.getNumSteps() == h.steps && p.countNotes() == static_cast<size_t> (h.notes),
                    "fromJson keeps what is usable of a damaged file, limited to the valid ranges", c);
    }

    // A note list that goes on forever: accepted (old files look like this), but bounded.
    {
        c.what = "100000 notes on one step";

        const auto makeJson = [] (int differentPitches)
        {
            juce::MemoryOutputStream text;
            text << R"({"steps":16,"notes":[[)";
            for (int i = 0; i < 100000; ++i)
                text << (i > 0 ? "," : "") << "[" << (i % differentPitches) << ",0.8,1]";
            text << "]]}";
            return text.toString();
        };

        Pattern p;
        expect (p.fromJson (makeJson (5)) && p.countNotes() == 5,
                "an endless note list collapses to one note per pitch", c);
        expect (p.fromJson (makeJson (128)) && p.countNotes() == static_cast<size_t> (Pattern::maxNotesPerStep),
                "an endless note list is cut at maxNotesPerStep", c);
        checkStructure (p, c);
    }
}

//==============================================================================
/** Randomize, Evolve, Random+ and Progress for every style, root, scale and
 *  strength, on the lengths of the dropdown and on two others per combination
 *  (the host can set any length, a state file even less than 8). */
void testGenerators (juce::int64 seed)
{
    int combination = 0;

    for (int styleIndex = 0; styleIndex < ihni::getStyleCount(); ++styleIndex)
        for (int root = 0; root < 12; ++root)
            for (int scale = 0; scale < ihni::getScaleCount(); ++scale)
                for (int intensity = 0; intensity <= 2; ++intensity)
                {
                    ++combination;

                    for (const int steps : { 8, 16, 32, 64, 1 + combination % 64, 1 + (combination * 7 + 3) % 64 })
                    {
                        GenerateOptions opts { root, scale, intensity, 0, ihni::findStyleByIndex (styleIndex) };

                        Case c;
                        c.opts = &opts;
                        c.steps = steps;
                        c.seed = seed + combination * 131 + steps;

                        juce::Random rng (c.seed);

                        Pattern p;
                        p.prepare (steps);

                        c.what = "randomize";
                        ihni::randomizePattern (p, rng, opts);
                        checkGenerated (p, c);
                        expect (p.getNumSteps() == steps, "randomize keeps the length", c);
                        expect (p.countNotes() >= 4, "randomize makes at least four notes", c);
                        expect (! p.getNotesForStep (0).empty()
                                && ((p.getNotesForStep (0)[0].pitch - root) % 12 + 12) % 12 == 0,
                                "randomize starts the pattern on the root", c);

                        c.what = "evolve";
                        for (int generation = 0; generation < 12; ++generation)
                        {
                            opts.generation = generation;
                            const size_t before = p.countNotes();
                            ihni::evolvePattern (p, rng, opts);
                            checkGenerated (p, c);
                            expect (p.getNumSteps() == steps, "evolve keeps the length", c);

                            if (! checkEvolveBudget (before, p, c))
                                break;
                        }

                        opts.generation = 0;
                        checkRoundTrip (p, c);

                        c.what = "random+";
                        Pattern before = p;
                        ihni::randomizePatternExtend (p, rng, opts);
                        checkExtension (before, p, c);
                        checkGenerated (p, c);

                        c.what = "progress";
                        before = p;
                        ihni::progressPattern (p, rng, opts);
                        checkExtension (before, p, c);
                        checkGenerated (p, c);
                    }
                }
}

//==============================================================================
/** The Evolve button pressed a thousand times: the pattern must stay a
 *  pattern (bounded, no stacked notes, in range and scale). */
void testEvolveLongRun (juce::int64 seed)
{
    for (int styleIndex = 0; styleIndex < ihni::getStyleCount(); ++styleIndex)
        for (int intensity = 0; intensity <= 2; ++intensity)
            for (const int steps : { 2, 8, 13, 16, 32, 64 })
                for (int trial = 0; trial < 2; ++trial)
                {
                    const auto& preset = ihni::getStyleList()[static_cast<size_t> (styleIndex)];
                    GenerateOptions opts { (preset.root + 5 * trial) % 12, preset.scaleIndex, intensity, 0,
                                           ihni::findStyleByIndex (styleIndex) };

                    Case c;
                    c.what = "1000 x evolve";
                    c.opts = &opts;
                    c.steps = steps;
                    c.seed = seed + 7919 * (styleIndex * 100 + intensity * 10 + trial) + steps;

                    juce::Random rng (c.seed);

                    Pattern p;
                    p.prepare (steps);
                    ihni::randomizePattern (p, rng, opts);

                    const size_t limit = juce::jmax (p.countNotes(),
                                                     static_cast<size_t> (ihni::getEvolveNoteLimit (opts, steps)));

                    for (int generation = 0; generation < 1000; ++generation)
                    {
                        opts.generation = generation; // counted like the plugin does
                        const size_t before = p.countNotes();
                        ihni::evolvePattern (p, rng, opts);
                        checkGenerated (p, c);

                        if (! checkEvolveBudget (before, p, c))
                            break;
                    }

                    expect (p.countNotes() <= limit, "1000 evolutions stay within the note budget", c);
                    expect (p.getNumSteps() == steps, "evolve keeps the length", c);
                }

    // The pattern the plugin starts with, and a dense one drawn by hand.
    for (int trial = 0; trial < 20; ++trial)
    {
        GenerateOptions opts { 0, 0, trial % 3, 0, ihni::findStyleByIndex (trial % 2 == 0 ? 0 : 1) };

        Case c;
        c.what = "1000 x evolve from the demo pattern";
        c.opts = &opts;
        c.seed = seed + 31 * trial;

        juce::Random rng (c.seed);
        Pattern p = ihni::makeDemoPattern();

        for (int generation = 0; generation < 1000; ++generation)
        {
            opts.generation = generation;
            const size_t before = p.countNotes();
            ihni::evolvePattern (p, rng, opts);
            checkStructure (p, c);

            if (! checkEvolveBudget (before, p, c))
                break;
        }

        c.what = "300 x evolve from a dense hand-drawn pattern";
        p.prepare (16);
        for (int step = 0; step < 16; ++step)
            for (const int pitch : { 48, 51, 55, 58 })
                p.addNote (step, pitch);

        for (int generation = 0; generation < 300; ++generation)
        {
            opts.generation = generation;
            const size_t before = p.countNotes();
            ihni::evolvePattern (p, rng, opts);
            checkStructure (p, c);

            if (! checkEvolveBudget (before, p, c))
                break;
        }
    }
}

//==============================================================================
/** Randomize against what the style table says: a step holds a note with the
 *  probability "density times the weight of its position", ramped across the
 *  pattern for the building styles and limited to 0.95; the first step always
 *  holds one; an inner beat sometimes gets a fifth on top. Counted over many
 *  patterns, so that a style that came out busier or emptier than its numbers
 *  say is noticed. 64 steps: long enough that the four-note minimum never
 *  has to add anything. */
void testRandomizeDensity (juce::int64 seed)
{
    constexpr int steps = 64;
    constexpr int patterns = 600;

    for (int styleIndex = 0; styleIndex < ihni::getStyleCount(); ++styleIndex)
    {
        const auto& row = ihni::getStyleList()[static_cast<size_t> (styleIndex)];

        // "Off" takes its density from Strength; a style brings its own.
        for (int intensity = (styleIndex == 0 ? 0 : row.intensity); intensity <= (styleIndex == 0 ? 2 : row.intensity); ++intensity)
        {
            GenerateOptions opts { row.root, row.scaleIndex, intensity, 0, ihni::findStyleByIndex (styleIndex) };

            Case c;
            c.what = "randomize density";
            c.opts = &opts;
            c.steps = steps;
            c.seed = seed + 104729 * (styleIndex * 10 + intensity);

            const float density = styleIndex == 0 ? ihni::getDensityForIntensity (intensity) : row.density;
            double expectedFilled = 0.0, expectedFifths = 0.0;

            for (int step = 0; step < steps; ++step)
            {
                float probability = density * row.stepWeights[static_cast<size_t> (step % 16)];

                if (row.buildRamp > 0.0f)
                    probability *= 1.0f + row.buildRamp * (2.0f * static_cast<float> (step) / static_cast<float> (steps) - 1.0f);

                probability = step == 0 ? 1.0f : juce::jlimit (0.0f, 0.95f, probability);
                expectedFilled += static_cast<double> (probability);

                if (step > 0 && step % Pattern::stepsPerBeat == 0)
                    expectedFifths += static_cast<double> (probability * row.fifthChance);
            }

            juce::Random rng (c.seed);
            double filled = 0.0, notes = 0.0;

            for (int i = 0; i < patterns; ++i)
            {
                Pattern p;
                p.prepare (steps);
                ihni::randomizePattern (p, rng, opts);

                for (int step = 0; step < steps; ++step)
                {
                    const auto count = p.getNotesForStep (step).size();
                    filled += count > 0 ? 1.0 : 0.0;
                    notes += static_cast<double> (count);
                }
            }

            filled /= patterns;
            notes /= patterns;

            // 600 patterns put the mean within about 1 % of the expectation.
            expect (filled >= expectedFilled * 0.95 && filled <= expectedFilled * 1.05,
                    "randomize fills as many steps as the density and weights of the style say", c);

            // The extra notes are the fifths; not every fifth is in the scale,
            // so there can be fewer than the chance says, but not more.
            expect (notes >= filled && notes - filled <= expectedFifths * 1.15 + 0.01,
                    "randomize adds no more notes on top than the fifth chance of the style allows", c);
        }
    }
}

//==============================================================================
/** Where the amount of notes goes when Evolve is pressed again and again, in
 *  both directions: it must not grow without end, and it must not thin out
 *  what is there. (Every single press is checked by checkEvolveBudget; this
 *  looks at the averages over many runs.) */
void testEvolveDensity (juce::int64 seed)
{
    // Patterns drawn denser than the note limit of "Off": a line of sixteenth
    // notes, a chord on every step, and the same line over 64 steps. The
    // number of notes has to stay exactly, the notes themselves must not:
    // most presses have to change something.
    struct Drawn
    {
        const char* what;
        int steps;
        bool chords;
    };

    const Drawn drawn[] = { { "evolve on a drawn 16th line", 16, false },
                            { "evolve on drawn chords", 16, true },
                            { "evolve on a drawn 64-step line", 64, false } };

    int caseIndex = 0;

    for (const auto& d : drawn)
        for (int intensity = 0; intensity <= 1; ++intensity)
        {
            GenerateOptions opts { 0, 0, intensity, 0, nullptr };

            Case c;
            c.what = d.what;
            c.opts = &opts;
            c.steps = d.steps;

            int presses = 0, pressesWithChange = 0;

            for (int trial = 0; trial < 40; ++trial)
            {
                c.seed = seed + 15485863 + 613 * (++caseIndex);
                juce::Random rng (c.seed);

                Pattern p;
                p.prepare (d.steps);

                for (int step = 0; step < d.steps; ++step)
                {
                    if (d.chords)
                        for (const int pitch : { 36, 39, 43 })
                            p.addNote (step, pitch);
                    else
                        p.addNote (step, 36 + ((step * 7) % 5) * 2, 0.8f);
                }

                const size_t startCount = p.countNotes();

                if (! expect (startCount > static_cast<size_t> (ihni::getEvolveNoteLimit (opts, d.steps)),
                              "the drawn test pattern is over the note limit", c))
                    continue;

                for (int generation = 0; generation < 300; ++generation)
                {
                    opts.generation = generation;
                    const Pattern before = p;
                    ihni::evolvePattern (p, rng, opts);
                    checkStructure (p, c);

                    if (! checkEvolveBudget (before.countNotes(), p, c))
                        break;

                    ++presses;
                    pressesWithChange += samePattern (before, p) ? 0 : 1;
                }

                expect (p.countNotes() == startCount, "300 evolutions neither thin out nor fill up a drawn pattern", c);
            }

            opts.generation = 0;
            expect (pressesWithChange * 2 > presses, "evolve keeps changing a pattern that is over the note limit", c);
        }

    // Patterns within the limit: from Randomize in every style, from the demo
    // pattern and from two lonely notes. They gain notes up to the limit and
    // lose some again, but on average they stay in the upper part of the
    // range and do not fall back to what Randomize alone would give (about
    // half the limit).
    constexpr int trials = 150;

    for (int styleIndex = 0; styleIndex < ihni::getStyleCount(); ++styleIndex)
    {
        const auto& row = ihni::getStyleList()[static_cast<size_t> (styleIndex)];

        for (int intensity = (styleIndex == 0 ? 0 : row.intensity); intensity <= (styleIndex == 0 ? 2 : row.intensity); ++intensity)
            for (int startKind = 0; startKind < (styleIndex == 0 ? 3 : 1); ++startKind)
            {
                GenerateOptions opts { row.root, row.scaleIndex, intensity, 0, ihni::findStyleByIndex (styleIndex) };

                Case c;
                c.what = startKind == 0 ? "evolve after randomize, on average"
                                        : startKind == 1 ? "evolve on the demo pattern, on average"
                                                         : "evolve on two notes, on average";
                c.opts = &opts;
                c.steps = startKind == 0 ? row.steps : 16;
                c.seed = seed + 32452843 + 7919 * (styleIndex * 100 + intensity * 10 + startKind);

                const double limit = static_cast<double> (ihni::getEvolveNoteLimit (opts, c.steps));
                juce::Random rng (c.seed);
                double after100 = 0.0, after300 = 0.0;
                bool inBounds = true, lostNotes = false;

                for (int trial = 0; trial < trials && inBounds; ++trial)
                {
                    Pattern p;
                    p.prepare (c.steps);

                    if (startKind == 0)
                    {
                        ihni::randomizePattern (p, rng, opts);
                    }
                    else if (startKind == 1)
                    {
                        p = ihni::makeDemoPattern();
                    }
                    else
                    {
                        p.addNote (0, 36);
                        p.addNote (8, 43);
                    }

                    // Randomize can now and then give more than the limit;
                    // such a pattern keeps its amount and says nothing here.
                    if (static_cast<double> (p.countNotes()) > limit)
                    {
                        after100 += limit;
                        after300 += limit;
                        continue;
                    }

                    for (int generation = 0; generation < 300 && inBounds; ++generation)
                    {
                        opts.generation = generation;
                        const size_t before = p.countNotes();
                        ihni::evolvePattern (p, rng, opts);
                        inBounds = checkEvolveBudget (before, p, c);
                        lostNotes = lostNotes || p.countNotes() < before;

                        if (generation == 99)
                            after100 += static_cast<double> (p.countNotes());
                    }

                    after300 += static_cast<double> (p.countNotes());
                }

                opts.generation = 0;

                if (! inBounds)
                    continue;

                expect (after100 / trials <= limit && after300 / trials <= limit,
                        "evolve does not fill a pattern beyond the note limit, on average", c);
                expect (after100 / trials >= 0.75 * limit && after300 / trials >= 0.75 * limit,
                        "evolve does not thin a pattern out, on average (stays in the upper part of the note budget)", c);
                expect (lostNotes, "evolve also takes notes away while the pattern is within the note limit", c);
            }
    }
}

//==============================================================================
/** Notes the user drew outside the generator's range: a mutation may move
 *  them by an octave or a scale step, but never drags them to the border of
 *  the range. */
void testUserNotes (juce::int64 seed)
{
    const int userPitches[4] = { 67, 72, 79, 63 }; // G4 C5 G5 D#4: C minor, above every style range

    for (const int styleIndex : { 0, 1, 6, 8 })
        for (int trial = 0; trial < 400; ++trial)
        {
            GenerateOptions opts { 0, 0, 1, 1, ihni::findStyleByIndex (styleIndex) };

            Case c;
            c.opts = &opts;
            c.steps = 16;
            c.seed = seed + 1000 * styleIndex + trial;

            juce::Random rng (c.seed);

            Pattern p;
            p.prepare (16);
            for (int i = 0; i < 4; ++i)
                p.addNote (12 + i, userPitches[i]);

            c.what = "progress on user notes";
            Pattern progressed = p;
            ihni::progressPattern (progressed, rng, opts);
            checkStructure (progressed, c);

            for (int i = 0; i < 4; ++i)
            {
                const auto& copied = progressed.getNotesForStep (16 + i);
                if (! expect (copied.size() == 1, "progress continues the last beat", c))
                    continue;

                const int moved = copied[0].pitch - userPitches[i];
                expect (moved == 0 || std::abs (moved) == 12
                            || (std::abs (moved) <= 3 && ihni::isPitchInScale (copied[0].pitch, opts.root, opts.scaleIndex)),
                        "progress moves a note by an octave or a scale step, nothing else", c);
            }

            // One Evolve press: whatever happened, C minor notes stay C minor
            // notes (the border of the Darkpsy range, E2, is not one).
            c.what = "evolve on user notes";
            ihni::evolvePattern (p, rng, opts);
            checkStructure (p, c);

            bool inScale = true;
            for (int step = 0; step < p.getNumSteps(); ++step)
                for (const auto& n : p.getNotesForStep (step))
                    inScale = inScale && ihni::isPitchInScale (n.pitch, opts.root, opts.scaleIndex);

            expect (inScale, "evolve keeps in-scale user notes in the scale", c);
        }
}

//==============================================================================
/** Inputs nobody selects in the editor: they must not hang, crash or break
 *  the pattern rules. */
void testDegenerateInputs (juce::int64 seed)
{
    ihni::StylePreset onePitch;      // too narrow for four different notes on one step
    onePitch.name = "one pitch";
    onePitch.minPitch = 30;
    onePitch.maxPitch = 30;

    ihni::StylePreset inverted;
    inverted.name = "inverted range";
    inverted.minPitch = 50;
    inverted.maxPitch = 40;

    ihni::StylePreset offGrid;
    offGrid.name = "range above the grid";
    offGrid.minPitch = 100;
    offGrid.maxPitch = 120;

    ihni::StylePreset busy;          // every chance at its maximum
    busy.name = "everything at once";
    busy.density = 5.0f;
    busy.fifthChance = 1.0f;
    busy.octaveLeapChance = 1.0f;
    busy.approachChance = 0.5f;
    busy.octaveBounceChance = 1.0f;
    busy.droneChance = 0.5f;
    busy.buildRamp = 3.0f;

    const ihni::StylePreset* const styles[] = { nullptr, &onePitch, &inverted, &offGrid, &busy,
                                                ihni::findStyleByIndex (6) };
    int caseIndex = 0;

    for (const auto* style : styles)
        for (const int root : { -7, 0, 11, 23 })
            for (const int scale : { -1, 0, 5, 99 })
                for (const int intensity : { -5, 1, 9 })
                    for (const int steps : { 1, 2, 3, 5, 8, 61, 62, 63, 64 })
                    {
                        GenerateOptions opts { root, scale, intensity, 0, style };

                        Case c;
                        c.opts = &opts;
                        c.steps = steps;
                        c.seed = seed + (++caseIndex);

                        juce::Random rng (c.seed);

                        int rangeMin = 0, rangeMax = 0;
                        ihni::getGeneratorRange (opts, rangeMin, rangeMax);
                        const auto pool = ihni::getGeneratorPool (root, scale, rangeMin, rangeMax);

                        c.what = "generator range and pool";
                        expect (rangeMin <= rangeMax && rangeMin >= 24 && rangeMax <= 60, "generator range is valid", c);
                        if (! expect (! pool.empty(), "generator pool is never empty", c))
                            continue;

                        // Also when the scale has no note in the range and the
                        // pool falls back to every pitch of it.
                        expect (pool.front() >= rangeMin && pool.back() <= rangeMax,
                                "generator pool stays inside the generator range", c);

                        // What fits: one note per pitch and step.
                        const size_t room = static_cast<size_t> (steps)
                                            * juce::jmin (pool.size(), static_cast<size_t> (Pattern::maxNotesPerStep));

                        Pattern p;
                        p.prepare (steps);

                        c.what = "randomize (unusual input)";
                        ihni::randomizePattern (p, rng, opts);
                        checkStructure (p, c);
                        expect (p.countNotes() >= juce::jmin (room, static_cast<size_t> (4)),
                                "randomize makes four notes, or as many as fit", c);

                        c.what = "evolve (unusual input)";
                        for (const int generation : { -3, 0, 3, 6, 2147483646 })
                        {
                            opts.generation = generation;
                            const size_t before = p.countNotes();
                            ihni::evolvePattern (p, rng, opts);
                            checkStructure (p, c);
                            checkEvolveBudget (before, p, c);
                        }

                        c.what = "random+ (unusual input)";
                        Pattern before = p;
                        ihni::randomizePatternExtend (p, rng, opts);
                        checkExtension (before, p, c);
                        checkStructure (p, c);

                        c.what = "progress (unusual input)";
                        before = p;
                        ihni::progressPattern (p, rng, opts);
                        checkExtension (before, p, c);
                        checkStructure (p, c);

                        // An empty last beat: Progress has to seed the new one.
                        c.what = "progress after an empty beat";
                        p.prepare (steps);
                        p.addNote (0, 36);
                        if (steps > Pattern::stepsPerBeat)
                        {
                            before = p;
                            ihni::progressPattern (p, rng, opts);
                            checkExtension (before, p, c);
                            checkStructure (p, c);
                        }

                        // Evolve fills an empty pattern.
                        c.what = "evolve on an empty pattern";
                        p.prepare (steps);
                        ihni::evolvePattern (p, rng, opts);
                        checkStructure (p, c);
                        expect (p.countNotes() >= juce::jmin (room, static_cast<size_t> (4)),
                                "evolve fills an empty pattern", c);
                    }
}
} // namespace

//==============================================================================
int main (int argc, char** argv)
{
    const juce::int64 seed = argc > 1 ? std::strtoll (argv[1], nullptr, 10) : 20260131;

    testPatternEditing();
    testStyleData();
    testJson (seed);
    testGenerators (seed);
    testRandomizeDensity (seed);
    testEvolveLongRun (seed);
    testEvolveDensity (seed);
    testUserNotes (seed);
    testDegenerateInputs (seed);

    long long violations = 0;
    for (const auto& b : brokenInvariants)
    {
        std::printf ("  %lld x  %s\n", b.count, b.name);
        violations += b.count;
    }

    if (brokenInvariants.empty())
        std::printf ("GEN TEST OK (%lld checks, seed %lld)\n", checksDone, static_cast<long long> (seed));
    else
        std::printf ("GEN TEST FAILED: %d invariants broken, %lld violations in %lld checks (seed %lld)\n",
                     static_cast<int> (brokenInvariants.size()), violations, checksDone,
                     static_cast<long long> (seed));

    return brokenInvariants.empty() ? 0 : 1;
}
