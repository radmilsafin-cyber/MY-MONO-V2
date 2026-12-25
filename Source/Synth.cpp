#include <juce_audio_utils/juce_audio_utils.h>
#include "BinaryData.h"
using namespace juce;
#define SYNTH_NAME "MY MONO V2"

static AudioProcessorValueTreeState::ParameterLayout layout()
{
    AudioProcessorValueTreeState::ParameterLayout l;
    auto knob = [&](const char* id, float lo, float hi, float def, float skew = 1.0f) {
        l.add(std::make_unique<AudioParameterFloat>(ParameterID{id, 1}, id,
              NormalisableRange<float>(lo, hi, 0.001f, skew), def));
    };
    auto sw = [&](const char* id, StringArray items, int def) {
        l.add(std::make_unique<AudioParameterChoice>(ParameterID{id, 1}, id, items, def));
    };
    StringArray waves {"TRI", "SAW", "SQR", "PULSE"};
    sw("oct1", {"32'", "16'", "8'", "4'"}, 1); sw("oct2", {"32'", "16'", "8'", "4'"}, 2);
    sw("arpMode", {"UP", "DOWN", "UP/DOWN", "PLAYED"}, 0); sw("arpRate", {"1/4", "1/8", "1/8T", "1/16", "1/16T", "1/32"}, 3);
    sw("arpRange", {"1 OCT", "2 OCT", "3 OCT"}, 0); knob("gate", 0.05f, 1, 0.6f);
    auto flag = [&](const String& id, bool def) { l.add(std::make_unique<AudioParameterBool>(ParameterID{id, 1}, id, def)); };
    flag("arpOn", false); flag("hold", false);
    for (int i = 1; i <= 16; ++i) flag("st" + String(i), i % 4 != 0);
    sw("wave1", waves, 1); sw("wave2", waves, 2);
    sw("lfoWave", {"TRI", "SQR", "S&H"}, 0);
    knob("semi", -12, 12, 0); knob("detune", -50, 50, 7);
    knob("mix1", 0, 1, 0.8f); knob("mix2", 0, 1, 0.6f); knob("sub", 0, 1, 0.3f); knob("noise", 0, 1, 0);
    knob("glide", 0, 1, 0.05f, 0.5f); knob("volume", 0, 1, 0.6f);
    knob("hpf", 20, 2000, 20, 0.3f); knob("cutoff", 30, 16000, 900, 0.3f);
    knob("reso", 0, 1, 0.35f); knob("drive", 1, 5, 1.5f);
    knob("envAmt", 0, 6, 3); knob("keyTrk", 0, 1, 0.5f);
    knob("fA", 0.001f, 5, 0.005f, 0.3f); knob("fD", 0.005f, 5, 0.35f, 0.3f);
    knob("fS", 0, 1, 0.2f); knob("fR", 0.005f, 5, 0.3f, 0.3f);
    knob("aA", 0.001f, 5, 0.005f, 0.3f); knob("aD", 0.005f, 5, 0.3f, 0.3f);
    knob("aS", 0, 1, 0.8f); knob("aR", 0.005f, 5, 0.2f, 0.3f);
    knob("rate", 0.05f, 30, 5, 0.4f); knob("lfoPitch", 0, 12, 0, 0.4f); knob("lfoCut", 0, 4, 0);
    l.add(std::make_unique<AudioParameterBool>(ParameterID{"legato", 1}, "legato", true));
    return l;
}

// сглаживание ступенек осцилляторов (PolyBLEP)
static float blep(float t, float dt)
{
    if (t < dt)     { t /= dt;             return t + t - t * t - 1.0f; }
    if (t > 1 - dt) { t = (t - 1.0f) / dt; return t * t + t + t + 1.0f; }
    return 0.0f;
}
static float osc(int wave, float p, float dt)
{
    if (wave == 0) return 4.0f * std::abs(p - 0.5f) - 1.0f;
    if (wave == 1) return 2.0f * p - 1.0f - blep(p, dt);
    float w = wave == 2 ? 0.5f : 0.25f;
    return (p < w ? 1.0f : -1.0f) + blep(p, dt) - blep(std::fmod(p + 1.0f - w, 1.0f), dt);
}

struct Synth : AudioProcessor
{
    AudioProcessorValueTreeState state { *this, nullptr, "STATE", layout() };
    MidiKeyboardState keys;
    Array<int> held;
    ADSR amp, filt;
    Random rnd;
    float sr = 44100, pitch = 48, target = 48;
    const char* stepIds[16] {"st1","st2","st3","st4","st5","st6","st7","st8","st9","st10","st11","st12","st13","st14","st15","st16"};
    float p1 = 0, p2 = 0, pSub = 0, pLfo = 0, sh = 0, hp = 0, z[4] {};
    bool pedal = false, arpWas = false;
    Array<int> phys;
    double arpPhase = 1.0;
    int arpCount = -1, stepNo = -1;
    std::atomic<int> shownStep { -1 };
    std::atomic<float> uiBend { 0 }, uiWheel { 0 };

    Synth() : AudioProcessor(BusesProperties().withOutput("Out", AudioChannelSet::stereo(), true)) {}

    float get(const char* id) const { return state.getRawParameterValue(id)->load(); }

    void release() { amp.noteOff(); filt.noteOff(); }

    void handle(const MidiMessage& m)
    {
        if (get("arpOn") > 0.5f && (m.isNoteOn() || m.isNoteOff()))
        {
            const int note = m.getNoteNumber();
            if (m.isNoteOn())
            {
                if (phys.isEmpty() && get("hold") > 0.5f) held.clear();
                phys.addIfNotAlreadyThere(note); held.addIfNotAlreadyThere(note);
            }
            else
            {
                phys.removeAllInstancesOf(note);
                if (get("hold") < 0.5f) held.removeAllInstancesOf(note);
            }
        }
        else if (m.isNoteOn())
        {
            bool retrig = held.isEmpty() || get("legato") < 0.5f;
            held.removeAllInstancesOf(m.getNoteNumber());
            held.add(m.getNoteNumber());
            target = (float) m.getNoteNumber();
            if (retrig) { amp.noteOn(); filt.noteOn(); }
        }
        else if (m.isNoteOff())
        {
            held.removeAllInstancesOf(m.getNoteNumber());
            if (! held.isEmpty()) target = (float) held.getLast();
            else if (! pedal) release();
        }
        else if (m.isPitchWheel()) uiBend = (m.getPitchWheelValue() - 8192) / 4096.0f;
        else if (m.isController() && m.getControllerNumber() == 1) uiWheel = m.getControllerValue() / 127.0f;
        else if (m.isController() && m.getControllerNumber() == 64)
        {
            pedal = m.getControllerValue() >= 64;
            if (! pedal && held.isEmpty()) release();
        }
        else if (m.isAllNotesOff() || m.isAllSoundOff()) { held.clear(); phys.clear(); pedal = false; release(); }
    }

    // один сэмпл арпеджиатора
    void arp(double inc)
    {
        if (get("hold") < 0.5f && phys.isEmpty()) held.clear();
        if (held.isEmpty())
        {
            if (stepNo >= 0) release();
            arpPhase = 1.0; arpCount = stepNo = -1; return;
        }
        arpPhase += inc;
        if (arpPhase >= 1.0)
        {
            arpPhase -= std::floor(arpPhase);
            stepNo = (stepNo + 1) % 16;
            if (get(stepIds[stepNo]) > 0.5f)
            {
                const int mode = (int) get("arpMode"), size = held.size();
                const int total = size * (1 + (int) get("arpRange"));
                const int cycle = mode == 2 ? jmax(1, 2 * total - 2) : total;
                arpCount = (arpCount + 1) % cycle;
                int i = mode == 1 ? total - 1 - arpCount : arpCount;
                if (mode == 2 && i >= total) i = 2 * total - 2 - i;
                int sorted[128]; const int num = jmin(size, 128);
                for (int k = 0; k < num; ++k) sorted[k] = held[k];
                if (mode != 3) std::sort(sorted, sorted + num);
                target = (float) (sorted[i % num] + 12 * (i / num));
                amp.noteOn(); filt.noteOn();
            }
        }
        else if (arpPhase >= get("gate")) release();
    }

    void prepareToPlay(double rate, int) override
    {
        sr = (float) rate;
        amp.setSampleRate(rate); filt.setSampleRate(rate);
        amp.reset(); filt.reset(); held.clear(); keys.reset();
        phys.clear(); arpPhase = 1.0; arpCount = stepNo = -1; hp = 0; for (auto& s : z) s = 0;
    }
    void releaseResources() override {}

    using AudioProcessor::processBlock;
    void processBlock(AudioBuffer<float>& buf, MidiBuffer& midi) override
    {
        ScopedNoDenormals nd;
        const int n = buf.getNumSamples();
        keys.processNextMidiBuffer(midi, 0, n, true);
        buf.clear();

        amp.setParameters({get("aA"), get("aD"), get("aS"), get("aR")});
        filt.setParameters({get("fA"), get("fD"), get("fS"), get("fR")});
        const bool arpOn = get("arpOn") > 0.5f;
        if (arpOn != arpWas) { arpWas = arpOn; held.clear(); phys.clear(); release(); stepNo = -1; arpPhase = 1.0; }
        double bpm = 120.0;
        if (auto* ph = getPlayHead()) if (auto pos = ph->getPosition()) if (auto b = pos->getBpm()) bpm = *b;
        const double perBeat[] { 1, 2, 3, 4, 6, 8 };
        const double inc = bpm / 60.0 * perBeat[(int) get("arpRate")] / sr;
        const int oct = 12 * ((int) get("oct1") - 1), oct2 = 12 * ((int) get("oct2") - (int) get("oct1")), w1 = (int) get("wave1"),
                  w2 = (int) get("wave2"), lw = (int) get("lfoWave");
        const float semi = oct2 + std::round(get("semi")) + get("detune") / 100.0f;
        const float m1 = get("mix1"), m2 = get("mix2"), ms = get("sub"), mn = get("noise");
        const float gl = get("glide"), glide = gl < 0.002f ? 1.0f : 1.0f - std::exp(-1.0f / (gl * 0.3f * sr));
        const float cut = get("cutoff"), k = get("reso") * 4.2f, drive = get("drive");
        const float envAmt = get("envAmt"), trk = get("keyTrk"), rate = get("rate");
        const float lp = get("lfoPitch"), lc = get("lfoCut"), vol = get("volume");
        const float hpA = 1.0f - std::exp(-MathConstants<float>::twoPi * get("hpf") / sr);

        auto it = midi.begin();
        for (int i = 0; i < n; ++i)
        {
            while (it != midi.end() && (*it).samplePosition <= i) { handle((*it).getMessage()); ++it; }
            if (arpOn) arp(inc);
            const float bend = uiBend.load() * 1.0f, wheel = uiWheel.load();

            pLfo += rate / sr;
            if (pLfo >= 1) { pLfo -= 1; sh = rnd.nextFloat() * 2 - 1; }
            float lfo = lw == 0 ? osc(0, pLfo, 0) : lw == 1 ? (pLfo < 0.5f ? 1.0f : -1.0f) : sh;

            pitch += (target - pitch) * glide;
            float note = pitch + oct + bend + lfo * (lp + wheel);
            float d1 = jmin(0.45f, 440.0f * std::pow(2.0f, (note - 69) / 12.0f) / sr);
            float d2 = jmin(0.45f, d1 * std::pow(2.0f, semi / 12.0f));
            p1 += d1; p1 -= std::floor(p1);
            p2 += d2; p2 -= std::floor(p2);
            pSub += d1 * 0.5f; pSub -= std::floor(pSub);

            float x = 0.5f * (m1 * osc(w1, p1, d1) + m2 * osc(w2, p2, d2)
                    + ms * osc(2, pSub, d1 * 0.5f) + mn * (rnd.nextFloat() * 2 - 1));

            // 4-полюсный лестничный фильтр с насыщением
            float fe = filt.getNextSample();
            float fc = cut * std::pow(2.0f, fe * envAmt + lfo * lc + trk * (pitch - 48) / 12.0f);
            float g = std::tan(MathConstants<float>::pi * jlimit(20.0f, sr * 0.45f, fc) / sr);
            float G = g / (1 + g);
            float S = (G*G*G*z[0] + G*G*z[1] + G*z[2] + z[3]) / (1 + g);
            float u = std::tanh((x * drive * (1 + 0.3f * k) - k * S) / (1 + k * G*G*G*G));
            for (auto& s : z) { float v = (u - s) * G; u = v + s; s = u + v; }

            hp += hpA * (u - hp);
            float out = (u - hp) * amp.getNextSample() * vol;
            for (int ch = 0; ch < buf.getNumChannels(); ++ch) buf.setSample(ch, i, out);
        }
        shownStep = arpOn ? stepNo : -1;
    }

    const String getName() const override { return SYNTH_NAME; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 5.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    bool hasEditor() const override { return true; }
    AudioProcessorEditor* createEditor() override;
    void getStateInformation(MemoryBlock& d) override
    {
        if (auto xml = state.copyState().createXml()) copyXmlToBinary(*xml, d);
    }
    void setStateInformation(const void* d, int size) override
    {
        if (auto xml = getXmlFromBinary(d, size)) state.replaceState(ValueTree::fromXml(*xml));
    }
};

// категория | имя | отличия от начального звука
static const char* factory[][3] = {
 {"LEAD","Classic Lead","cutoff=2500 glide=0.12 lfoPitch=0.15 aS=1"},
 {"LEAD","Screaming Saw","wave2=1 cutoff=1200 reso=0.75 drive=3 envAmt=3.5"},
 {"LEAD","Square Solo","wave1=2 oct2=3 cutoff=4000 mix2=0.4"},
 {"BASS","Round Sub","oct1=0 oct2=1 cutoff=300 sub=0.8 envAmt=2"},
 {"BASS","Acid Line","oct1=1 mix2=0 cutoff=250 reso=0.85 envAmt=4 fD=0.2 fS=0 arpOn=1"},
 {"BASS","Fat Stack","oct1=0 oct2=1 detune=14 wave2=1 cutoff=600 drive=2.5"},
 {"PAD","Warm Strings","detune=18 cutoff=1800 envAmt=1 aA=0.9 aR=1.8 fA=1.2 fS=0.7 lfoCut=0.3 rate=0.3"},
 {"PAD","Slow Sweep","wave2=1 cutoff=200 reso=0.6 envAmt=4 fA=3 fS=0.6 aA=0.6 aR=2.5"},
 {"KEYS","Soft Keys","wave1=0 wave2=3 cutoff=2000 aD=1.2 aS=0.2 fD=0.8"},
 {"KEYS","Arp Pluck","cutoff=500 envAmt=3.5 fD=0.15 fS=0 aD=0.2 aS=0 arpOn=1 arpRange=1"},
 {"FX","Space Drops","lfoWave=2 rate=12 lfoCut=2.5 reso=0.8 aR=1.5"},
 {"FX","Wind","mix1=0 mix2=0 sub=0 noise=1 reso=0.8 cutoff=700 lfoCut=1.5 rate=0.2 aA=1 aR=2"}};
static const StringArray cats {"LEAD","BASS","PAD","KEYS","FX","USER"};

static File userDir()
{
    auto d = File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile(SYNTH_NAME);
    d.createDirectory(); return d;
}

struct Look : LookAndFeel_V4
{
    Image knobImg = ImageCache::getFromMemory(BinaryData::knob_png, BinaryData::knob_pngSize);
    void drawRotarySlider(Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1, Slider&) override
    {
        Rectangle<float> r((float) x, (float) y, (float) w, (float) h);
        g.setImageResamplingQuality(Graphics::highResamplingQuality);
        g.drawImage(knobImg, r);
        const float a = a0 + (a1 - a0) * pos, R = w * 0.5f;
        g.setColour(Colour(0xfffff8e8));
        g.drawLine({r.getCentre().getPointOnCircumference(R * 0.3f, a), r.getCentre().getPointOnCircumference(R * 0.95f, a)}, 4.0f);
    }
};

struct Btn : ToggleButton
{
    bool current = false;
    void paintButton(Graphics& g, bool, bool down) override
    {
        auto r = getLocalBounds().toFloat().withTrimmedTop(18).withTrimmedBottom(4).withTrimmedRight(2);
        const bool on = getToggleState();
        g.setColour(current ? Colour(0xffff4030) : on ? Colour(0xffffb028) : Colour(0xff4a2a14));
        g.fillEllipse(getWidth() * 0.5f - 6, 2, 10, 10);
        g.setColour(Colours::black); g.fillRoundedRectangle(r.translated(2, 4), 5);
        if (down) r.translate(1, 2);
        Colour c(on ? 0xffebc882 : 0xffcdcdc6);
        g.setGradientFill({c.brighter(0.3f), 0, r.getY(), c.darker(0.25f), 0, r.getBottom(), false});
        g.fillRoundedRectangle(r, 5);
        g.setColour(Colour(0xff16161a)); g.setFont(FontOptions(15.0f, Font::bold));
        g.drawText(getButtonText(), r, Justification::centred);
    }
};

struct Keys : MidiKeyboardComponent
{
    using MidiKeyboardComponent::MidiKeyboardComponent;
    void drawWhiteNote(int, Graphics& g, Rectangle<float> a, bool down, bool, Colour, Colour) override
    {
        g.setGradientFill({Colour(down ? 0xffc9a86a : 0xffd6d5cc), 0, a.getY(), Colour(down ? 0xffe8c888 : 0xfffaf8ec), 0, a.getBottom(), false});
        g.fillRoundedRectangle(a.reduced(0.7f, 0), 4);
    }
    void drawBlackNote(int, Graphics& g, Rectangle<float> a, bool down, bool, Colour) override
    {
        g.setColour(Colour(0x70000000)); g.fillRoundedRectangle(a.translated(4, 6), 4);
        g.setGradientFill({Colour(down ? 0xff6a4a20 : 0xff0e0e10), 0, a.getY(), Colour(0xff38383c), 0, a.getBottom(), false});
        g.fillRoundedRectangle(a, 4);
    }
};

struct Wheel : Slider
{
    Wheel() : Slider(Slider::LinearVertical, Slider::NoTextBox) { setSliderSnapsToMousePosition(false); }
    void paint(Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour(Colour(0xff050505)); g.fillRoundedRectangle(r, 12);
        auto in = r.reduced(8, 10);
        g.setGradientFill({Colour(0xff111111), 0, in.getY(), Colour(0xff666668), 0, in.getCentreY(), false});
        g.fillRoundedRectangle(in, 8);
        g.setColour(Colour(0x80000000));
        for (float y = in.getY(); y < in.getBottom(); y += 11) g.fillRect(in.getX(), y, in.getWidth(), 4.0f);
        const float p = (float) valueToProportionOfLength(getValue());
        g.setColour(Colour(0xffd8d8d8));
        g.fillRect(in.getX(), in.getBottom() - 10 - p * (in.getHeight() - 20), in.getWidth(), 9.0f);
    }
};

struct Panel : Component
{
    Image bg = ImageCache::getFromMemory(BinaryData::bg_jpg, BinaryData::bg_jpgSize);
    String text;
    void paint(Graphics& g) override
    {
        g.drawImageAt(bg, 0, 0);
        g.setColour(Colour(0xff8dffb4)); g.setFont(FontOptions(26.0f, Font::bold));
        g.drawText(text, 724, 57, 370, 48, Justification::centredLeft);
    }
};

struct Editor : AudioProcessorEditor, Timer
{
    Synth& s;
    Look look;
    Panel panel;
    Keys kb;
    Wheel pitchW, modW;
    TextButton prev {"<"}, next {">"};
    TextEditor nameBox;
    OwnedArray<Slider> knobs;
    OwnedArray<AudioProcessorValueTreeState::SliderAttachment> knobLinks;
    OwnedArray<Btn> btns;
    OwnedArray<AudioProcessorValueTreeState::ButtonAttachment> btnLinks;
    Btn* catBtn[6]; Btn* stepBtn[16];

    Btn* button(const String& text, int x, int y, int w, int h, const String& id = {})
    {
        auto* b = btns.add(new Btn());
        b->setButtonText(text); b->setBounds(x, y - 18, w + 2, h + 22);
        panel.addAndMakeVisible(b);
        if (id.isNotEmpty()) btnLinks.add(new AudioProcessorValueTreeState::ButtonAttachment(s.state, id, *b));
        return b;
    }

    Editor(Synth& p) : AudioProcessorEditor(p), s(p), kb(p.keys, MidiKeyboardComponent::horizontalKeyboard)
    {
        setLookAndFeel(&look);
        addAndMakeVisible(panel);
        panel.setBounds(0, 0, 1800, 1120);
        struct K { const char* id; int x, y, r; };
        const K list[] = {
            {"oct1",148,296,32},{"wave1",260,296,32},{"oct2",382,296,32},{"wave2",492,296,32},{"semi",602,296,32},{"detune",712,296,32},
            {"mix1",830,296,32},{"mix2",938,296,32},{"sub",1046,296,32},{"noise",1154,296,32},
            {"lfoWave",1270,296,32},{"rate",1349,296,32},{"lfoPitch",1428,296,32},{"lfoCut",1507,296,32},{"glide",1586,296,32},{"volume",1665,296,32},
            {"hpf",155,515,32},{"cutoff",285,515,56},{"reso",415,515,32},{"drive",510,515,32},{"envAmt",605,515,32},{"keyTrk",700,515,32},
            {"fA",833,515,32},{"fD",926,515,32},{"fS",1019,515,32},{"fR",1112,515,32},
            {"aA",1211,515,32},{"aD",1304,515,32},{"aS",1397,515,32},{"aR",1490,515,32},
            {"arpMode",330,696,26},{"arpRate",422,696,26},{"gate",514,696,26},{"arpRange",606,696,26}};
        for (auto& k : list)
        {
            auto* sl = knobs.add(new Slider(Slider::RotaryHorizontalVerticalDrag, Slider::NoTextBox));
            sl->setBounds(k.x - k.r, k.y - k.r, 2 * k.r, 2 * k.r);
            sl->setPopupDisplayEnabled(true, false, &panel);
            panel.addAndMakeVisible(sl);
            knobLinks.add(new AudioProcessorValueTreeState::SliderAttachment(s.state, k.id, *sl));
        }
        button("LEGATO", 1580, 505, 94, 50, "legato");
        button("ON", 112, 697, 76, 44, "arpOn"); button("HOLD", 198, 697, 76, 44, "hold");
        for (int i = 0; i < 16; ++i) stepBtn[i] = button(String(i + 1), 702 + i * 62 + (i / 4) * 4, 698, 52, 44, s.stepIds[i]);
        for (int i = 0; i < 6; ++i)
        {
            catBtn[i] = button(cats[i], 700 + i * 81, 138, 73, 34);
            catBtn[i]->setClickingTogglesState(false);
            catBtn[i]->onClick = [this, i] { s.state.state.setProperty("cat", i, nullptr); load(0); };
        }
        button("SAVE", 1220, 66, 110, 40)->onClick = [this] {
            auto name = s.state.state.getProperty("preset").toString();
            if (category() == 5 && userDir().getChildFile(name + ".mmpreset").existsAsFile()) save(name); else askName(); };
        button("SAVE AS", 1345, 66, 130, 40)->onClick = [this] { askName(); };
        for (auto* b : btns) if (b->getButtonText().startsWith("SAVE")) b->setClickingTogglesState(false);
        for (auto* b : { &prev, &next }) panel.addAndMakeVisible(b);
        prev.setBounds(1096, 63, 36, 36); next.setBounds(1136, 63, 36, 36);
        prev.onClick = [this] { load((int) s.state.state.getProperty("index") - 1); };
        next.onClick = [this] { load((int) s.state.state.getProperty("index") + 1); };
        panel.addChildComponent(nameBox);
        nameBox.setBounds(708, 60, 380, 42);
        nameBox.setFont(FontOptions(24.0f));
        nameBox.onReturnKey = [this] { save(File::createLegalFileName(nameBox.getText().trim())); nameBox.setVisible(false); };
        nameBox.onEscapeKey = [this] { nameBox.setVisible(false); };

        pitchW.setRange(-2, 2); modW.setRange(0, 1);
        pitchW.setBounds(122, 822, 68, 220); modW.setBounds(224, 822, 68, 220);
        pitchW.onValueChange = [this] { s.uiBend = (float) pitchW.getValue(); };
        pitchW.onDragEnd = [this] { pitchW.setValue(0); };
        modW.onValueChange = [this] { s.uiWheel = (float) modW.getValue(); };
        panel.addAndMakeVisible(pitchW); panel.addAndMakeVisible(modW);

        kb.setAvailableRange(36, 96); kb.setKeyWidth(1378.0f / 36.0f);
        kb.setScrollButtonsVisible(false);
        kb.setBlackNoteLengthProportion(0.63f);
        kb.setBounds(336, 808, 1378, 278);
        panel.addAndMakeVisible(kb);

        setResizable(true, true);
        setResizeLimits(900, 560, 1800, 1120);
        getConstrainer()->setFixedAspectRatio(1800.0 / 1120.0);
        setSize(1080, 672);
        startTimerHz(30);
    }
    ~Editor() override { setLookAndFeel(nullptr); }
    void resized() override { panel.setTransform(AffineTransform::scale(getWidth() / 1800.0f)); }

    int category() { return (int) s.state.state.getProperty("cat", 1); }

    void load(int index)
    {
        const int cat = category();
        if (cat == 5)
        {
            auto files = userDir().findChildFiles(File::findFiles, false, "*.mmpreset");
            files.sort();
            if (files.isEmpty()) return;
            index = (index + files.size()) % files.size();
            if (auto xml = parseXML(files[index])) s.state.replaceState(ValueTree::fromXml(*xml));
            s.state.state.setProperty("preset", files[index].getFileNameWithoutExtension(), nullptr);
        }
        else
        {
            Array<int> ids;
            for (int i = 0; i < numElementsInArray(factory); ++i)
                if (cats[cat] == factory[i][0]) ids.add(i);
            index = (index + ids.size()) % ids.size();
            const int f = ids[index];
            for (auto* prm : s.getParameters()) prm->setValueNotifyingHost(prm->getDefaultValue());
            for (auto& pair : StringArray::fromTokens(factory[f][2], " ", ""))
                if (auto* prm = s.state.getParameter(pair.upToFirstOccurrenceOf("=", false, false)))
                    prm->setValueNotifyingHost(prm->convertTo0to1(pair.fromFirstOccurrenceOf("=", false, false).getFloatValue()));
            s.state.state.setProperty("preset", factory[f][1], nullptr);
        }
        s.state.state.setProperty("cat", cat, nullptr);
        s.state.state.setProperty("index", index, nullptr);
    }
    void askName()
    {
        nameBox.setText("My preset", false); nameBox.setVisible(true);
        nameBox.grabKeyboardFocus(); nameBox.selectAll();
    }
    void save(const String& name)
    {
        if (name.isEmpty()) return;
        s.state.state.setProperty("cat", 5, nullptr);
        s.state.state.setProperty("preset", name, nullptr);
        auto file = userDir().getChildFile(name + ".mmpreset");
        if (auto xml = s.state.copyState().createXml()) xml->writeTo(file);
        auto files = userDir().findChildFiles(File::findFiles, false, "*.mmpreset");
        files.sort();
        s.state.state.setProperty("index", files.indexOf(file), nullptr);
    }
    void timerCallback() override
    {
        const int cat = category();
        auto text = cats[cat] + " - " + s.state.state.getProperty("preset", "Init").toString();
        if (text != panel.text) { panel.text = text; panel.repaint(700, 50, 480, 64); }
        for (int i = 0; i < 6; ++i) catBtn[i]->setToggleState(i == cat, dontSendNotification);
        for (int i = 0; i < 16; ++i)
        {
            const bool cur = s.shownStep == i;
            if (stepBtn[i]->current != cur) { stepBtn[i]->current = cur; stepBtn[i]->repaint(); }
        }
        if (! pitchW.isMouseButtonDown()) pitchW.setValue(s.uiBend.load(), dontSendNotification);
        if (! modW.isMouseButtonDown()) modW.setValue(s.uiWheel.load(), dontSendNotification);
        pitchW.repaint(); modW.repaint();
    }
};

AudioProcessorEditor* Synth::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Synth(); }
