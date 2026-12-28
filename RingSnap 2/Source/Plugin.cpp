#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

namespace
{
enum Source { sine, sidechain, bandNoise, lowNoise, self };
constexpr int scopeSize = 4096;
constexpr float noiseQ = 4.0f;

int nearestNote (float hz) { return juce::roundToInt (69.0f + 12.0f * std::log2 (hz / 440.0f)); }

float noteToHz (int note) { return 440.0f * std::pow (2.0f, (note - 69) / 12.0f); }

juce::AudioProcessorValueTreeState::ParameterLayout createLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout layout;
    auto number = [&] (const char* id, const char* name, NormalisableRange<float> range, float def, const char* unit)
    {
        layout.add (std::make_unique<AudioParameterFloat> (ParameterID { id, 1 }, name, range, def,
            AudioParameterFloatAttributes().withLabel (unit).withStringFromValueFunction (
                [unit] (float v, int) { return String (v, std::abs (v) < 100.0f ? 2 : 0) + " " + unit; })));
    };
    auto choice = [&] (const char* id, const char* name, StringArray items, int def)
    {
        layout.add (std::make_unique<AudioParameterChoice> (ParameterID { id, 1 }, name, items, def));
    };
    auto log = [] (float lo, float hi, float centre)
    {
        NormalisableRange<float> r (lo, hi);
        r.setSkewForCentre (centre);
        return r;
    };

    choice ("source", "Modulator", { "Internal sine", "Sidechain", "Band-pass noise", "Low-pass noise", "Self" }, 0);
    number ("freq", "Frequency", log (1.0f, 16000.0f, 440.0f), 220.0f, "Hz");
    choice ("ftype", "SC filter type", { "Low pass", "Band pass", "High pass" }, 1);
    number ("fcut", "SC filter frequency", log (20.0f, 20000.0f, 640.0f), 640.0f, "Hz");
    number ("fwidth", "SC filter width", { 0.2f, 8.0f }, 4.0f, "oct");
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { "fon", 1 }, "SC filter on", true));
    number ("bias", "Bias", { -1.0f, 1.0f }, 0.0f, "");
    number ("rect", "Rectify", { 0.0f, 1.0f }, 0.0f, "");
    number ("in", "Input", { -24.0f, 24.0f }, 0.0f, "dB");
    number ("mix", "Mix", { 0.0f, 100.0f }, 100.0f, "%");
    number ("out", "Output", { -24.0f, 24.0f }, 0.0f, "dB");
    return layout;
}
}

class RingSnap : public juce::AudioProcessor
{
public:
    RingSnap()
        : AudioProcessor (BusesProperties()
              .withInput ("Input", juce::AudioChannelSet::stereo(), true)
              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
              .withInput ("Sidechain", juce::AudioChannelSet::stereo(), false)),
          state (*this, nullptr, "state", createLayout()) {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto main = l.getMainOutputChannelSet();
        const auto sc = l.getChannelSet (true, 1);
        return main == l.getMainInputChannelSet()
            && (main == juce::AudioChannelSet::mono() || main == juce::AudioChannelSet::stereo())
            && (sc.isDisabled() || sc.size() <= 2);
    }

    void prepareToPlay (double sampleRate, int block) override
    {
        sr = sampleRate;
        const juce::dsp::ProcessSpec spec { sr, (juce::uint32) block, 2 };
        for (auto* f : { &scHigh, &scLow, &noiseFilter, &dcBlock }) { f->prepare (spec); f->reset(); }
        scHigh.setType (juce::dsp::StateVariableTPTFilterType::highpass);
        scLow.setType (juce::dsp::StateVariableTPTFilterType::lowpass);
        dcBlock.setType (juce::dsp::StateVariableTPTFilterType::highpass);
        dcBlock.setCutoffFrequency (10.0f);
        for (auto* s : { &freq, &bias, &rect, &inGain, &mix, &outGain }) s->reset (sr, 0.02);
        setTargets();
        for (auto* s : { &freq, &bias, &rect, &inGain, &mix, &outGain }) s->setCurrentAndTargetValue (s->getTargetValue());
        phase = 0.0;
    }
    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        setTargets();
        const int source = (int) value ("source");
        auto main = getBusBuffer (buffer, true, 0);
        auto sc = getBusBuffer (buffer, true, 1);
        const float maxHz = (float) sr * 0.45f;
        const int type = (int) value ("ftype");
        const bool filterOn = value ("fon") > 0.5f;
        const auto edges = filterEdges();
        scHigh.setCutoffFrequency (juce::jlimit (10.0f, maxHz, edges.first));
        scLow.setCutoffFrequency (juce::jlimit (10.0f, maxHz, edges.second));
        noiseFilter.setType (source == bandNoise ? juce::dsp::StateVariableTPTFilterType::bandpass
                                                 : juce::dsp::StateVariableTPTFilterType::lowpass);
        noiseFilter.setResonance (source == bandNoise ? noiseQ : 0.707f);

        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            const float hz = juce::jmin (freq.getNextValue(), maxHz);
            const float b = bias.getNextValue(), r = rect.getNextValue();
            const float gIn = inGain.getNextValue(), wetAmount = mix.getNextValue(), gOut = outGain.getNextValue();

            float shared = 0.0f;
            if (source == sine)
            {
                shared = (float) std::sin (phase * juce::MathConstants<double>::twoPi);
                phase += hz / sr;
                phase -= std::floor (phase);
            }
            else if (source == bandNoise || source == lowNoise)
            {
                const float cut = juce::jmax (20.0f, hz);
                noiseFilter.setCutoffFrequency (cut);
                const float bandwidth = source == bandNoise ? juce::MathConstants<float>::pi * noiseQ * cut
                                                            : 2.22f * cut;
                const float makeUp = 1.22f * std::sqrt ((float) sr / bandwidth); // keeps level even across the range
                shared = juce::jlimit (-1.5f, 1.5f, makeUp * noiseFilter.processSample (0, random.nextFloat() * 2.0f - 1.0f));
            }

            for (int ch = 0; ch < main.getNumChannels(); ++ch)
            {
                const float dry = main.getSample (ch, i) * gIn;
                float m = shared;
                if (source == self) m = dry;
                if (source == sidechain)
                {
                    m = sc.getNumChannels() > 0 ? sc.getSample (juce::jmin (ch, sc.getNumChannels() - 1), i) : 0.0f;
                    const float high = scHigh.processSample (ch, m);
                    if (filterOn && type != 0) m = high;
                    const float low = scLow.processSample (ch, m);
                    if (filterOn && type != 2) m = low;
                }
                m += r * (std::abs (m) - m);   // 0 = off, 0.5 = half-wave, 1 = full-wave
                m += b;                        // bias lets dry signal through
                const float wet = dcBlock.processSample (ch, dry * m);
                const float out = (dry + wetAmount * 0.01f * (wet - dry)) * gOut;
                main.setSample (ch, i, out);

                if (ch == 0)
                {
                    const int w = writePos.load (std::memory_order_relaxed);
                    scope[0][w] = dry; scope[1][w] = m; scope[2][w] = out;
                    writePos.store ((w + 1) % scopeSize, std::memory_order_release);
                }
            }
        }
    }

    float value (const char* id) const { return state.getRawParameterValue (id)->load(); }

    // { high-pass cutoff, low-pass cutoff } for the sidechain filter
    std::pair<float, float> filterEdges() const
    {
        const float f = value ("fcut");
        if ((int) value ("ftype") != 1) return { f, f };
        const float half = std::pow (2.0f, value ("fwidth") * 0.5f);
        return { f / half, f * half };
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Ring Snap"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& data) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size)) state.replaceState (juce::ValueTree::fromXml (*xml));
    }

    juce::AudioProcessorValueTreeState state;
    std::atomic<float> scope[3][scopeSize] {};
    std::atomic<int> writePos { 0 };

private:
    void setTargets()
    {
        freq.setTargetValue (value ("freq"));
        bias.setTargetValue (value ("bias"));
        rect.setTargetValue (value ("rect"));
        inGain.setTargetValue (juce::Decibels::decibelsToGain (value ("in")));
        mix.setTargetValue (value ("mix"));
        outGain.setTargetValue (juce::Decibels::decibelsToGain (value ("out")));
    }

    double sr = 44100.0, phase = 0.0;
    juce::Random random;
    juce::dsp::StateVariableTPTFilter<float> scHigh, scLow, noiseFilter, dcBlock;
    juce::SmoothedValue<float> freq, bias, rect, inGain, mix, outGain;
};

//==============================================================================
namespace colours
{
const juce::Colour top (0xff333336), bottom (0xff222224), bar (0xff222224), screen (0xff0a0b0d), field (0xff1b1c1f),
                   tab (0xff55565a), teal (0xff7fdcc4), blue (0xff7a93e8), text (0xffd9d9da), dim (0xffb4b4b7);
}
juce::Font font (float size, bool bold = false) { return juce::Font (juce::FontOptions (size, bold ? juce::Font::bold : juce::Font::plain)); }

struct Look : juce::LookAndFeel_V4
{
    Look()
    {
        setColour (juce::ComboBox::backgroundColourId, colours::field);
        setColour (juce::ComboBox::outlineColourId, juce::Colour (0xff0d0d0f));
        setColour (juce::ComboBox::textColourId, colours::text);
        setColour (juce::TextButton::buttonColourId, colours::tab);
        setColour (juce::TextButton::buttonOnColourId, colours::blue);
        setColour (juce::TextButton::textColourOffId, colours::text);
        setColour (juce::TextButton::textColourOnId, colours::screen);
        setColour (juce::PopupMenu::backgroundColourId, colours::field);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, colours::blue);
    }
    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                           float start, float end, juce::Slider& s) override
    {
        const auto area = juce::Rectangle<int> (x, y, w, h).toFloat().reduced (3.0f);
        const float radius = juce::jmin (area.getWidth(), area.getHeight()) * 0.5f, body = radius * 0.76f;
        const auto c = area.getCentre();
        const float angle = start + pos * (end - start), alpha = s.isEnabled() ? 1.0f : 0.3f;
        const juce::PathStrokeType stroke (4.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
        juce::Path track, arc;
        track.addCentredArc (c.x, c.y, radius, radius, 0.0f, start, end, true);
        arc.addCentredArc (c.x, c.y, radius, radius, 0.0f, start, angle, true);
        g.setColour (juce::Colour (0xff4a4a4e)); g.strokePath (track, stroke);
        g.setColour (colours::teal.withAlpha (alpha)); if (pos > 0.001f) g.strokePath (arc, stroke);
        auto disc = [&] (float r, juce::Colour col, float dy = 0.0f) { g.setColour (col); g.fillEllipse (c.x - r, c.y - r + dy, r * 2, r * 2); };
        disc (body, juce::Colours::black.withAlpha (0.35f), 4.0f);
        disc (body, juce::Colour (0xff101011));
        disc (body - 2, juce::Colour (0xff2c2c2e));
        disc (body * 0.74f, juce::Colour (0xff414143));
        g.setColour (colours::teal.withAlpha (alpha));
        g.drawLine ({ c.getPointOnCircumference (body * 0.35f, angle), c.getPointOnCircumference (body * 0.95f, angle) }, 4.0f);
    }
};

struct Scope : juce::Component
{
    explicit Scope (RingSnap& p) : proc (p) {}
    void paint (juce::Graphics& g) override
    {
        g.fillAll (colours::screen);
        g.setColour (juce::Colour (0xff4a4a4e));
        g.drawHorizontalLine (getHeight() / 2, 0.0f, (float) getWidth());
        constexpr int shown = 1024;
        const int newest = proc.writePos.load (std::memory_order_acquire);
        auto at = [&] (int trace, int i) { return proc.scope[trace][(i + scopeSize * 2) % scopeSize].load(); };
        int start = newest - shown;            // trigger on a rising input crossing so the wave holds still
        for (int i = 0; i < 2048; ++i)
            if (at (0, start - i - 1) <= 0.0f && at (0, start - i) > 0.0f) { start -= i; break; }

        const juce::Colour traceColours[] = { juce::Colour (0xff8d939d), colours::blue, colours::teal };
        for (int t = 0; t < 3; ++t)
        {
            if (view != 3 && view != t) continue;
            juce::Path path;
            for (int i = 0; i < shown; ++i)
            {
                const float x = getWidth() * i / (float) (shown - 1);
                const float y = getHeight() * (0.5f - 0.45f * juce::jlimit (-1.1f, 1.1f, at (t, start + i)));
                if (i == 0) path.startNewSubPath (x, y); else path.lineTo (x, y);
            }
            g.setColour (traceColours[t]);
            g.strokePath (path, juce::PathStrokeType (1.5f));
        }
    }
    RingSnap& proc;
    int view = 3;   // 0 input, 1 modulator, 2 output, 3 all
};

// Curve of the sidechain filter. Drag sideways for frequency, up/down for band width.
struct FilterGraph : juce::Component
{
    explicit FilterGraph (RingSnap& p) : proc (p) {}
    juce::Rectangle<float> power() const { return { (float) getWidth() - 28.0f, 4.0f, 22.0f, 22.0f }; }
    juce::RangedAudioParameter& param (const char* id) { return *proc.state.getParameter (id); }
    static float xToHz (float x) { return 20.0f * std::pow (1000.0f, juce::jlimit (0.0f, 1.0f, x)); }

    void paint (juce::Graphics& g) override
    {
        g.setColour (colours::field);
        g.fillRoundedRectangle (getLocalBounds().toFloat(), 6.0f);
        const bool on = proc.value ("fon") > 0.5f;
        const int type = (int) proc.value ("ftype");
        const auto edges = proc.filterEdges();
        const float w = (float) getWidth(), top = 28.0f, h = getHeight() - top;
        juce::Path curve;
        for (int x = 0; x <= getWidth(); x += 2)
        {
            const float f = xToHz (x / w);
            float mag = 1.0f;
            if (on && type != 0) { const float r = std::pow (f / edges.first, 2.0f); mag *= r / std::sqrt (1.0f + r * r); }
            if (on && type != 2) { const float r = std::pow (f / edges.second, 2.0f); mag /= std::sqrt (1.0f + r * r); }
            const float db = juce::jmax (-30.0f, juce::Decibels::gainToDecibels (mag));
            const float y = top + h * (6.0f - db) / 36.0f;
            if (x == 0) curve.startNewSubPath (0.0f, y); else curve.lineTo ((float) x, y);
        }
        auto fill = curve;
        fill.lineTo (w, (float) getHeight()); fill.lineTo (0.0f, (float) getHeight()); fill.closeSubPath();
        g.setColour (colours::teal.withAlpha (0.08f)); g.fillPath (fill);
        const float dotX = w * std::log (proc.value ("fcut") / 20.0f) / std::log (1000.0f), dotY = top + h * 0.5f;
        g.setColour (juce::Colour (0xff55575c));
        g.fillRect (dotX - 1, top, 2.0f, h); g.fillRect (0.0f, dotY - 1, w, 2.0f);
        g.setColour (colours::teal.withAlpha (on ? 1.0f : 0.4f));
        g.strokePath (curve, juce::PathStrokeType (3.0f));
        g.fillEllipse (dotX - 9, dotY - 9, 18, 18);
        g.setColour (colours::text); g.setFont (font (13.0f, true));
        g.drawText ("FILTER", 0, 4, getWidth(), 20, juce::Justification::centred);
        const auto b = power().reduced (4.0f);
        juce::Path icon;
        icon.addCentredArc (b.getCentreX(), b.getCentreY(), 6.5f, 6.5f, 0.0f, 0.7f, 5.6f, true);
        icon.startNewSubPath (b.getCentreX(), b.getY() - 1); icon.lineTo (b.getCentreX(), b.getCentreY());
        g.setColour (on ? colours::teal : colours::tab);
        g.strokePath (icon, juce::PathStrokeType (2.0f));
    }
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (power().contains (e.position))
        {
            auto& p = param ("fon");
            p.beginChangeGesture(); p.setValueNotifyingHost (p.getValue() > 0.5f ? 0.0f : 1.0f); p.endChangeGesture();
            return;
        }
        dragging = true;
        startWidth = proc.value ("fwidth");
        param ("fcut").beginChangeGesture(); param ("fwidth").beginChangeGesture();
        mouseDrag (e);
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (! dragging) return;
        auto set = [this] (const char* id, float v) { auto& p = param (id); p.setValueNotifyingHost (p.convertTo0to1 (v)); };
        set ("fcut", xToHz (e.position.x / getWidth()));
        set ("fwidth", juce::jlimit (0.2f, 8.0f, startWidth - e.getDistanceFromDragStartY() * 0.06f));
    }
    void mouseUp (const juce::MouseEvent&) override
    {
        if (! dragging) return;
        dragging = false;
        param ("fcut").endChangeGesture(); param ("fwidth").endChangeGesture();
    }
    RingSnap& proc;
    bool dragging = false;
    float startWidth = 4.0f;
};

// Holding Shift while dragging snaps to the nearest note
struct NoteSlider : juce::Slider
{
    using juce::Slider::Slider;
    bool canSnap = false;
    double snapValue (double v, DragMode) override
    {
        if (canSnap && juce::ModifierKeys::getCurrentModifiers().isShiftDown())
            return juce::jlimit (getMinimum(), getMaximum(), (double) noteToHz (nearestNote ((float) v)));
        return v;
    }
};

struct Knob
{
    NoteSlider slider { juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::NoTextBox };
    juce::String name;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> link;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor (RingSnap& p) : AudioProcessorEditor (p), proc (p), scope (p), graph (p)
    {
        setLookAndFeel (&look);
        addAndMakeVisible (scope);
        addAndMakeVisible (graph);
        const char* ids[]   = { "freq", "bias", "rect", "mix", "out" };
        const char* names[] = { "FREQ.", "BIAS", "RECTIFY", "MIX", "OUTPUT" };
        for (int i = 0; i < 5; ++i)
        {
            auto& k = knobs[i];
            k.name = names[i];
            k.link = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (proc.state, ids[i], k.slider);
            addAndMakeVisible (k.slider);
        }
        knobs[0].slider.canSnap = true;

        source.addItemList (proc.state.getParameter ("source")->getAllValueStrings(), 1);
        sourceLink = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment> (proc.state, "source", source);
        addAndMakeVisible (source);

        const char* typeNames[] = { "Low pass", "Band pass", "High pass" };
        const char* viewNames[] = { "INPUT", "MODULATOR", "OUTPUT", "VIEW ALL" };
        for (int i = 0; i < 3; ++i)
            setUp (types[i], typeNames[i], [this, i]
            {
                auto& param = *proc.state.getParameter ("ftype");
                param.beginChangeGesture(); param.setValueNotifyingHost (i / 2.0f); param.endChangeGesture();
            });
        scope.view = proc.state.state.getProperty ("view", 3);
        for (int i = 0; i < 4; ++i)
            setUp (views[i], viewNames[i], [this, i] { scope.view = i; proc.state.state.setProperty ("view", i, nullptr); });

        setUp (prev, juce::String::fromUTF8 ("\xe2\x97\x80"), [this] { step (-1); });
        setUp (next, juce::String::fromUTF8 ("\xe2\x96\xb6"), [this] { step (1); });
        setUp (save, "SAVE", [this] { savePreset(); });
        for (auto* b : { &prev, &next, &save }) b->setColour (juce::TextButton::buttonColourId, colours::field);
        presets.setJustificationType (juce::Justification::centred);
        presets.onChange = [this] { loadPreset (presets.getText()); };
        addAndMakeVisible (presets);
        refreshPresets();

        setSize (920, 440);
        timerCallback();
        startTimerHz (30);
    }
    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.setGradientFill ({ colours::top, 0.0f, 60.0f, colours::bottom, 0.0f, 440.0f, false });
        g.fillAll();
        g.setColour (colours::bar); g.fillRect (0, 0, 920, 60);
        g.setColour (colours::screen); g.fillRect (264, 60, 392, 380);
        g.setFont (font (28.0f, true));
        g.setColour (juce::Colour (0xfff0f0f1)); g.drawText ("RING", 18, 12, 70, 36, juce::Justification::left);
        g.setColour (juce::Colour (0xffa5a5a8)); g.drawText ("SNAP", 90, 12, 90, 36, juce::Justification::left);
        for (auto& k : knobs)
        {
            const auto b = k.slider.getBounds();
            const float v = (float) k.slider.getValue();
            juce::String text;
            if (&k == &knobs[0])
                text = juce::MidiMessage::getMidiNoteName (nearestNote (v), true, true, 4) + "   " + juce::String (v, v < 100.0f ? 1 : 0) + " Hz";
            else if (&k == &knobs[1]) text = juce::String (v, 2);
            else if (&k == &knobs[2]) text = v < 0.005f ? juce::String ("Off") : juce::String (v, 2);
            else if (&k == &knobs[3]) text = juce::String (juce::roundToInt (v)) + "%";
            else text = juce::String (v, 1) + " dB";
            g.setColour (colours::text); g.setFont (font (13.0f, true));
            g.drawText (k.name, b.getX() - 20, b.getY() - 18, b.getWidth() + 40, 16, juce::Justification::centred);
            g.setColour (colours::dim); g.setFont (font (12.0f));
            g.drawText (text, b.getX() - 20, b.getBottom(), b.getWidth() + 40, 16, juce::Justification::centred);
        }
        g.setColour (colours::dim); g.setFont (font (22.0f));
        g.drawText ("Modulator", 20, 356, 200, 30, juce::Justification::left);
    }

    void resized() override
    {
        presets.setBounds (200, 14, 520, 32);
        prev.setBounds (732, 14, 42, 32);
        next.setBounds (775, 14, 42, 32);
        save.setBounds (828, 14, 60, 32);
        for (int i = 0; i < 4; ++i) views[i].setBounds (272 + i * 94, 68, 93, 26);
        scope.setBounds (272, 102, 376, 322);
        for (int i = 0; i < 3; ++i) types[i].setBounds (664 + i * 81, 72, 78, 28);
        graph.setBounds (664, 104, 240, 128);
        knobs[0].slider.setBounds (72, 84, 128, 128);
        knobs[1].slider.setBounds (36, 256, 80, 80);
        knobs[2].slider.setBounds (156, 256, 80, 80);
        knobs[3].slider.setBounds (684, 266, 80, 80);
        knobs[4].slider.setBounds (804, 266, 80, 80);
        source.setBounds (20, 388, 236, 36);
    }

private:
    void setUp (juce::TextButton& b, const juce::String& text, std::function<void()> action)
    {
        b.setButtonText (text);
        b.onClick = std::move (action);
        addAndMakeVisible (b);
    }
    static juce::File presetFolder()
    {
        auto f = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory);
       #if JUCE_MAC
        f = f.getChildFile ("Application Support");
       #endif
        f = f.getChildFile ("Ring Snap").getChildFile ("Presets");
        f.createDirectory();
        return f;
    }
    void refreshPresets()
    {
        juce::StringArray names;
        for (auto& f : presetFolder().findChildFiles (juce::File::findFiles, false, "*.ringsnap"))
            names.add (f.getFileNameWithoutExtension());
        names.sortNatural();
        names.insert (0, "Init");
        presets.clear (juce::dontSendNotification);
        presets.addItemList (names, 1);
        presets.setSelectedItemIndex (juce::jmax (0, names.indexOf (proc.state.state.getProperty ("preset", "Init").toString())),
                                      juce::dontSendNotification);
    }
    void loadPreset (const juce::String& name)
    {
        std::unique_ptr<juce::XmlElement> xml;
        if (name != "Init")
        {
            xml = juce::parseXML (presetFolder().getChildFile (name + ".ringsnap"));
            if (xml == nullptr) return;
        }
        for (auto* base : proc.getParameters())
            if (auto* param = dynamic_cast<juce::RangedAudioParameter*> (base))
            {
                float v = param->getDefaultValue();
                if (xml != nullptr)
                    for (auto* child : xml->getChildIterator())
                        if (child->getStringAttribute ("id") == param->getParameterID())
                            v = param->convertTo0to1 ((float) child->getDoubleAttribute ("value"));
                param->setValueNotifyingHost (v);
            }
        proc.state.state.setProperty ("preset", name, nullptr);
    }
    void step (int delta)
    {
        const int n = presets.getNumItems();
        presets.setSelectedItemIndex ((presets.getSelectedItemIndex() + delta + n) % n);
    }
    void savePreset()
    {
        chooser = std::make_unique<juce::FileChooser> ("Save preset", presetFolder().getChildFile ("My preset.ringsnap"), "*.ringsnap");
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                  | juce::FileBrowserComponent::warnAboutOverwriting,
            [this] (const juce::FileChooser& fc)
            {
                auto file = fc.getResult();
                if (file == juce::File()) return;
                // always keep presets in the preset folder so the menu can find them
                const auto name = file.getFileNameWithoutExtension();
                if (auto xml = proc.state.copyState().createXml())
                    if (xml->writeTo (presetFolder().getChildFile (name + ".ringsnap")))
                        proc.state.state.setProperty ("preset", name, nullptr);
                refreshPresets();
            });
    }
    void timerCallback() override
    {
        const int s = (int) proc.value ("source");
        knobs[0].slider.setEnabled (s == sine || s == bandNoise || s == lowNoise);
        for (int i = 0; i < 3; ++i) types[i].setToggleState ((int) proc.value ("ftype") == i, juce::dontSendNotification);
        for (int i = 0; i < 4; ++i) views[i].setToggleState (scope.view == i, juce::dontSendNotification);
        graph.setAlpha (s == sidechain ? 1.0f : 0.6f);
        graph.repaint();
        scope.repaint();
        repaint();
    }

    RingSnap& proc;
    Look look;
    Scope scope;
    FilterGraph graph;
    Knob knobs[5];
    juce::ComboBox source, presets;
    juce::TextButton prev, next, save, types[3], views[4];
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> sourceLink;
    std::unique_ptr<juce::FileChooser> chooser;
};

juce::AudioProcessorEditor* RingSnap::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new RingSnap(); }
