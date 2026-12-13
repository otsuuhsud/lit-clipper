#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;

// Forme du clipper, x deja normalise par le plafond (ceiling).
static float shapeFn (int t, float x)
{
    switch (t)
    {
        case 0:  return std::tanh (x);                                       // Soft (tanh)
        case 1:  x = jlimit (-1.f, 1.f, x); return 1.5f * (x - x*x*x/3.f);   // Cubic
        case 2:  return jlimit (-1.f, 1.f, x);                               // Hard
        case 3:  return std::sin (x * 1.5707963f);                           // Fold (repli)
        default: return 0.63661977f * std::atan (x * 1.5707963f);            // Atan
    }
}

// Etage de distorsion "grit" place AVANT le clipper (le clipper le rattrape ensuite).
static float gritFn (int t, float x)
{
    switch (t)
    {
        case 0:  return std::tanh (x + 0.3f) - 0.29131f;     // Tube: asymetrique, harmoniques paires
        case 1:  return 0.8f * std::tanh (4.f * x);          // Fuzz: tres sature, sale
        default: return std::round (x * 6.f) / 6.f;          // Crush: quantification lo-fi
    }
}

static AudioProcessorValueTreeState::ParameterLayout makeLayout()
{
    using F = AudioParameterFloat; using R = NormalisableRange<float>;
    AudioProcessorValueTreeState::ParameterLayout l;
    l.add (std::make_unique<AudioParameterChoice> (ParameterID {"type",1}, "Clip Type",
           StringArray {"Soft (tanh)", "Cubic", "Hard", "Fold", "Atan"}, 0));
    l.add (std::make_unique<AudioParameterChoice> (ParameterID {"gritType",1}, "Grit Type",
           StringArray {"Tube", "Fuzz", "Crush"}, 0));
    l.add (std::make_unique<AudioParameterBool> (ParameterID {"bypass",1}, "Bypass", false));
    l.add (std::make_unique<AudioParameterBool> (ParameterID {"auto",1}, "Auto Gain", false));
    l.add (std::make_unique<F> (ParameterID {"drive",1},   "Drive",    R (0.f, 36.f, 0.1f), 6.f));
    l.add (std::make_unique<F> (ParameterID {"grit",1},    "Grit",     R (0.f, 1.f, 0.01f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"ceiling",1}, "Ceiling",  R (-24.f, 0.f, 0.1f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"hard",1},    "Hardness", R (0.f, 1.f, 0.01f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"asym",1},    "Asymmetry", R (-1.f, 1.f, 0.01f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"lowcut",1},  "Low Cut",  R (20.f, 500.f, 1.f, 0.4f), 20.f));
    l.add (std::make_unique<F> (ParameterID {"tone",1},    "Tone",     R (-12.f, 12.f, 0.1f), 0.f));
    l.add (std::make_unique<F> (ParameterID {"highcut",1}, "High Cut", R (1000.f, 20000.f, 1.f, 0.3f), 20000.f));
    l.add (std::make_unique<F> (ParameterID {"mix",1},     "Mix",      R (0.f, 1.f, 0.01f), 1.f));
    l.add (std::make_unique<F> (ParameterID {"out",1},     "Output",   R (-24.f, 12.f, 0.1f), 0.f));
    return l;
}

//==================================================================== DSP
class LitClipper : public AudioProcessor
{
public:
    LitClipper() : AudioProcessor (BusesProperties().withInput ("In", AudioChannelSet::stereo())
                                                    .withOutput ("Out", AudioChannelSet::stereo())) {}

    void prepareToPlay (double sr, int blockSize) override
    {
        sampleRate = sr;
        dsp::ProcessSpec spec { sr, (uint32) blockSize, 2 };
        os.initProcessing ((size_t) blockSize);
        os.reset();
        const int lat = roundToInt (os.getLatencyInSamples());
        setLatencySamples (lat);
        delay.prepare (spec);
        delay.setMaximumDelayInSamples (lat + 8);
        delay.reset();
        delay.setDelay ((float) lat);          // dry compense la latence de l'oversampling
        dry.setSize (2, blockSize);
        for (auto* f : { &hp, &dc, &lowS, &highS, &lp }) for (auto& x : *f) x.reset();
        prevDrive = prevOut = prevMix = -1.f;  // -1 = pas de rampe au 1er bloc
    }
    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        return l.getMainInputChannelSet() == AudioChannelSet::stereo()
            && l.getMainOutputChannelSet() == AudioChannelSet::stereo();
    }

    void processBlock (AudioBuffer<float>& b, MidiBuffer&) override
    {
        ScopedNoDenormals nd;
        const int n = b.getNumSamples();
        auto P = [this] (const char* id) { return apvts.getRawParameterValue (id)->load(); };
        const float driveDb = P ("drive"), ceilDb = P ("ceiling");
        const float drive = Decibels::decibelsToGain (driveDb), ceil = Decibels::decibelsToGain (ceilDb),
                    mix = P ("bypass") > 0.5f ? 0.f : P ("mix"), hard = P ("hard"), grit = P ("grit"),
                    bias = P ("asym") * 0.7f, tone = P ("tone");
        // shortcut: auto gain approximatif (-0.5 dB par dB de drive, + rattrape le plafond), pas une vraie mesure de loudness
        const float out = Decibels::decibelsToGain (P ("out") + (P ("auto") > 0.5f ? -0.5f * driveDb - ceilDb : 0.f));
        const int type = (int) P ("type"), gType = (int) P ("gritType");
        if (prevDrive < 0) { prevDrive = drive; prevOut = out; prevMix = mix; }

        // copie dry retardee de la latence
        dry.setSize (2, n, false, false, true);
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < n; ++i)
            {
                delay.pushSample (c, b.getSample (c, i));
                dry.setSample (c, i, delay.popSample (c));
            }

        // shortcut: les coefficients sont recalcules a chaque bloc (alloc sur le thread audio), a optimiser si CPU
        const double sr = sampleRate;
        auto cHp  = dsp::IIR::Coefficients<float>::makeHighPass (sr, P ("lowcut"));
        auto cDc  = dsp::IIR::Coefficients<float>::makeHighPass (sr, 8.f);
        auto cLs  = dsp::IIR::Coefficients<float>::makeLowShelf  (sr, 250.f,  0.707f, Decibels::decibelsToGain (-tone * 0.5f));
        auto cHs  = dsp::IIR::Coefficients<float>::makeHighShelf (sr, 2500.f, 0.707f, Decibels::decibelsToGain ( tone * 0.5f));
        auto cLp  = dsp::IIR::Coefficients<float>::makeLowPass  (sr, jmin ((double) P ("highcut"), sr * 0.45));
        for (size_t c = 0; c < 2; ++c) { hp[c].coefficients = cHp; dc[c].coefficients = cDc; lowS[c].coefficients = cLs;
                                         highS[c].coefficients = cHs; lp[c].coefficients = cLp; }

        dsp::AudioBlock<float> blk (b);
        auto run = [&] (std::array<dsp::IIR::Filter<float>, 2>& f)
        { for (size_t c = 0; c < 2; ++c) { auto cb = blk.getSingleChannelBlock (c);
                                           f[c].process (dsp::ProcessContextReplacing<float> (cb)); } };

        run (hp);
        b.applyGainRamp (0, n, prevDrive, drive);

        // grit + clipper sur-echantillonnes x4
        const float s0 = shapeFn (type, bias), h0 = jlimit (-1.f, 1.f, bias);
        auto up = os.processSamplesUp (blk);
        for (size_t c = 0; c < 2; ++c)
        {
            auto* d = up.getChannelPointer (c);
            for (size_t i = 0; i < up.getNumSamples(); ++i)
            {
                float x = d[i];
                x += grit * (gritFn (gType, x) - x);
                const float xb = x / ceil + bias;
                const float s = shapeFn (type, xb) - s0, h = jlimit (-1.f, 1.f, xb) - h0;
                d[i] = ceil * (s + hard * (h - s));
            }
        }
        os.processSamplesDown (blk);

        run (dc); run (lowS); run (highS); run (lp);

        for (int c = 0; c < 2; ++c)
        {
            auto* w = b.getWritePointer (c); auto* d = dry.getReadPointer (c);
            for (int i = 0; i < n; ++i)
            {
                const float m = prevMix + (mix - prevMix) * (float) i / (float) n;
                w[i] = d[i] * (1.f - m) + w[i] * m;
            }
        }
        b.applyGainRamp (0, n, prevOut, out);
        prevDrive = drive; prevOut = out; prevMix = mix;
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Lit Clipper"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (MemoryBlock& m) override
    { if (auto xml = apvts.copyState().createXml()) copyXmlToBinary (*xml, m); }
    void setStateInformation (const void* d, int s) override
    { if (auto xml = getXmlFromBinary (d, s)) if (xml->hasTagName (apvts.state.getType())) apvts.replaceState (ValueTree::fromXml (*xml)); }

    AudioProcessorValueTreeState apvts { *this, nullptr, "state", makeLayout() };

private:
    dsp::Oversampling<float> os { 2, 2, dsp::Oversampling<float>::filterHalfBandFIREquiripple, true, true };
    dsp::DelayLine<float> delay;
    AudioBuffer<float> dry;
    std::array<dsp::IIR::Filter<float>, 2> hp, dc, lowS, highS, lp;
    double sampleRate = 44100;
    float prevDrive = -1.f, prevOut = -1.f, prevMix = -1.f;
};

//==================================================================== GUI
static const Colour kYellow (0xffffd23f), kPink (0xffff4fa0), kInk (0xff111111), kCream (0xfffff6d6);

// Style "cartoon": gros contours noirs, ombres franches (sans flou), couleurs vives.
struct HardwareLook : LookAndFeel_V4
{
    HardwareLook()
    {
        setColour (Label::textColourId, kInk);
        setColour (ComboBox::backgroundColourId, Colours::white);
        setColour (ComboBox::textColourId, kInk);
        setColour (ComboBox::outlineColourId, kInk);
        setColour (ComboBox::arrowColourId, kInk);
        setColour (PopupMenu::backgroundColourId, Colours::white);
        setColour (PopupMenu::textColourId, kInk);
        setColour (PopupMenu::highlightedBackgroundColourId, kPink);
        setColour (PopupMenu::highlightedTextColourId, kInk);
    }

    void drawComboBox (Graphics& g, int w, int h, bool, int, int, int, int, ComboBox&) override
    {
        auto r = Rectangle<float> (0.f, 0.f, (float) w - 3.f, (float) h - 3.f);
        g.setColour (kInk); g.fillRoundedRectangle (r.translated (3.f, 3.f), 8.f);
        g.setColour (Colours::white); g.fillRoundedRectangle (r, 8.f);
        g.setColour (kInk); g.drawRoundedRectangle (r, 8.f, 2.5f);
        Path t; t.addTriangle (r.getRight() - 22.f, r.getCentreY() - 4.f, r.getRight() - 8.f, r.getCentreY() - 4.f, r.getRight() - 15.f, r.getCentreY() + 5.f);
        g.fillPath (t);
    }
    Font getComboBoxFont (ComboBox&) override { return Font (FontOptions (15.f, Font::bold)); }

    void drawRotarySlider (Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider&) override
    {
        auto r = Rectangle<float> ((float) x, (float) y, (float) w, (float) h).reduced (6.f);
        const float rad = jmin (r.getWidth(), r.getHeight()) / 2.f, ang = a0 + pos * (a1 - a0);
        const auto c = r.getCentre();
        Path track, val;
        track.addCentredArc (c.x, c.y, rad - 2.f, rad - 2.f, 0.f, a0, a1, true);
        val.addCentredArc (c.x, c.y, rad - 2.f, rad - 2.f, 0.f, a0, ang, true);
        g.setColour (kInk); g.strokePath (track, PathStrokeType (9.f, PathStrokeType::curved, PathStrokeType::rounded));
        g.setColour (kPink); g.strokePath (val, PathStrokeType (5.f, PathStrokeType::curved, PathStrokeType::rounded));
        const float kr = rad - 13.f;
        g.setColour (kInk);    g.fillEllipse (c.x - kr + 3.f, c.y - kr + 4.f, 2 * kr, 2 * kr);   // ombre franche
        g.setColour (Colours::white); g.fillEllipse (c.x - kr, c.y - kr, 2 * kr, 2 * kr);
        g.setColour (kYellow); g.fillEllipse (c.x - kr * 0.62f, c.y - kr * 0.62f, kr * 1.24f, kr * 1.24f);
        g.setColour (kInk);    g.drawEllipse (c.x - kr, c.y - kr, 2 * kr, 2 * kr, 3.f);
        Path p; p.addRoundedRectangle (-3.f, -kr + 3.f, 6.f, kr * 0.55f, 3.f);
        g.setColour (kInk); g.fillPath (p, AffineTransform::rotation (ang).translated (c));
    }

    void drawToggleButton (Graphics& g, ToggleButton& b, bool, bool) override
    {
        auto r = b.getLocalBounds().toFloat().withTrimmedRight (4.f).withTrimmedBottom (4.f);
        const bool on = b.getToggleState();
        g.setColour (kInk); g.fillRoundedRectangle (r.translated (3.f, 3.f), 10.f);
        g.setColour (on ? kPink : Colours::white); g.fillRoundedRectangle (r, 10.f);
        g.setColour (kInk); g.drawRoundedRectangle (r, 10.f, 2.5f);
        auto led = Rectangle<float> (16.f, 16.f).withCentre ({ r.getX() + 20.f, r.getCentreY() });
        g.setColour (on ? kYellow : kCream); g.fillEllipse (led);
        g.setColour (kInk); g.drawEllipse (led, 2.5f);
        g.setFont (Font (FontOptions (14.f, Font::bold)));
        g.drawText (b.getButtonText(), r.withTrimmedLeft (36.f), Justification::centredLeft);
    }
};

class LitEditor : public AudioProcessorEditor
{
public:
    LitEditor (LitClipper& p) : AudioProcessorEditor (p), st (p.apvts)
    {
        setLookAndFeel (&look);
        for (auto [id, name] : { std::pair<const char*, const char*> {"drive","DRIVE dB"}, {"grit","GRIT"}, {"ceiling","CEILING dB"},
                                 {"hard","HARDNESS"}, {"asym","ASYMMETRY"}, {"lowcut","LOW CUT Hz"}, {"tone","TONE dB"},
                                 {"highcut","HIGH CUT Hz"}, {"mix","MIX"}, {"out","OUTPUT dB"} })
            knobs.add (new Knob (st, id, name, *this));
        for (auto [id, x, w] : { std::tuple<const char*, int, int> {"type",300,150}, {"gritType",460,150} })
            combos.add (new Choice (st, id, *this, x, w));
        for (auto [id, text, x] : { std::tuple<const char*, const char*, int> {"bypass","BYPASS",622}, {"auto","AUTO GAIN",738} })
        {
            auto* t = toggles.add (new Toggle());
            t->b.setButtonText (text); t->b.setBounds (x, 40, 112, 34); addAndMakeVisible (t->b);
            t->a = std::make_unique<AudioProcessorValueTreeState::ButtonAttachment> (st, id, t->b);
        }
        setSize (860, 450);   // en dernier: declenche resized() quand les potards existent
    }
    ~LitEditor() override { setLookAndFeel (nullptr); }

    void paint (Graphics& g) override
    {
        g.fillAll (kYellow);
        for (int i = 0; i < getWidth(); i += 20)            // motif de points demi-teinte
            for (int j = 0; j < 90; j += 20)
            { g.setColour (Colour (0xffffc400)); g.fillEllipse ((float) i + ((j / 20) % 2) * 10, (float) j, 6.f, 6.f); }
        g.setFont (Font (FontOptions (44.f, Font::bold)));
        g.setColour (kInk);  g.drawText ("LIT CLIPPER", 27, 11, 300, 50, Justification::centredLeft);   // ombre franche
        g.setColour (kPink); g.drawText ("LIT CLIPPER", 24, 8, 300, 50, Justification::centredLeft);
        g.setColour (kInk);  g.setFont (Font (FontOptions (12.f, Font::bold)));
        g.drawText ("GRIT  /  CLIP  /  TONE", 26, 60, 290, 16, Justification::centredLeft);
        g.drawText ("CLIP TYPE", 300, 20, 150, 16, Justification::centred);
        g.drawText ("GRIT TYPE", 460, 20, 150, 16, Justification::centred);
        for (auto [y, title] : { std::pair<int, const char*> {100, "DISTORTION"}, {276, "TONE & OUTPUT"} })
        {
            auto card = Rectangle<float> (16.f, (float) y, (float) getWidth() - 36.f, 166.f);
            g.setColour (kInk);   g.fillRoundedRectangle (card.translated (4.f, 4.f), 16.f);
            g.setColour (kCream); g.fillRoundedRectangle (card, 16.f);
            g.setColour (kInk);   g.drawRoundedRectangle (card, 16.f, 3.f);
            auto pill = Rectangle<float> (30.f, (float) y - 10.f, 24.f + 9.f * (float) String (title).length(), 20.f);
            g.fillRoundedRectangle (pill, 10.f);
            g.setColour (kYellow); g.setFont (Font (FontOptions (12.f, Font::bold)));
            g.drawText (title, pill, Justification::centred);
        }
    }

    void resized() override
    {
        const int cw = getWidth() / 5;
        for (int i = 0; i < knobs.size(); ++i)
        {
            const int x = (i % 5) * cw, y = i < 5 ? 114 : 290, h = 150;
            knobs[i]->l.setBounds (x, y, cw, 16);
            knobs[i]->s.setBounds (x + 12, y + 16, cw - 24, h - 16);
        }
    }

private:
    struct Knob
    {
        Slider s { Slider::RotaryVerticalDrag, Slider::TextBoxBelow };
        Label l;
        AudioProcessorValueTreeState::SliderAttachment a;
        Knob (AudioProcessorValueTreeState& st, const char* id, const char* name, Component& parent) : a (st, id, s)
        {
            l.setText (name, dontSendNotification);
            l.setJustificationType (Justification::centred);
            l.setFont (Font (FontOptions (13.f, Font::bold)));
            s.setTextBoxStyle (Slider::TextBoxBelow, false, 80, 18);
            s.setColour (Slider::textBoxTextColourId, kInk);
            s.setColour (Slider::textBoxBackgroundColourId, Colours::white);
            s.setColour (Slider::textBoxOutlineColourId, kInk);
            s.setRotaryParameters (MathConstants<float>::pi * 1.2f, MathConstants<float>::pi * 2.8f, true);
            auto* prm = st.getParameter (id);
            s.setDoubleClickReturnValue (true, prm->convertFrom0to1 (prm->getDefaultValue()));   // double-clic = valeur par defaut
            parent.addAndMakeVisible (s); parent.addAndMakeVisible (l);
        }
    };
    struct Choice
    {
        ComboBox c;
        std::unique_ptr<AudioProcessorValueTreeState::ComboBoxAttachment> a;
        Choice (AudioProcessorValueTreeState& st, const char* id, Component& parent, int x, int w)
        {
            c.addItemList (dynamic_cast<AudioParameterChoice*> (st.getParameter (id))->choices, 1);
            a = std::make_unique<AudioProcessorValueTreeState::ComboBoxAttachment> (st, id, c);
            c.setBounds (x, 40, w, 30); parent.addAndMakeVisible (c);
        }
    };
    struct Toggle { ToggleButton b; std::unique_ptr<AudioProcessorValueTreeState::ButtonAttachment> a; };

    HardwareLook look;                       // declare avant les composants: detruit en dernier
    AudioProcessorValueTreeState& st;
    OwnedArray<Knob> knobs;
    OwnedArray<Choice> combos;
    OwnedArray<Toggle> toggles;
};

AudioProcessorEditor* LitClipper::createEditor() { return new LitEditor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new LitClipper(); }
