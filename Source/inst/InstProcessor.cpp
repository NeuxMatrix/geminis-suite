#include "InstProcessor.h"
#include "InstEditor.h"

using namespace geminis::inst;

namespace
{
    bool isFxParam (const juce::String& id) { return id.startsWith ("fx_"); }
    bool isPadParam (const juce::String& id) { return id.length() > 4 && id[0] == 'p' && juce::CharacterFunctions::isDigit (id[1]) && id[3] == '_'; }

    // Programa del DAW = sinte, después kits, después instrumentos
    int numSynthPrograms() { return (int) synthPresets().size(); }
    int numKitPrograms() { return (int) drumKits().size(); }
}

GeminisInstrumentProcessor::GeminisInstrumentProcessor()
    : AudioProcessor (BusesProperties().withOutput ("Salida", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "GeminisInstrument", createLayout()),
      synth (apvts), drums (apvts), sampler (apvts), fx (apvts)
{
    masterVol = apvts.getRawParameterValue ("vol");
    drums.loadSamples();
    synth.updateTables();
    startTimerHz (15);
}

GeminisInstrumentProcessor::~GeminisInstrumentProcessor()
{
    stopTimer();
}

bool GeminisInstrumentProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    return out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo();
}

void GeminisInstrumentProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    const int block = juce::jmax (32, samplesPerBlock);
    work.setSize (2, block);
    synth.prepare (sampleRate, block);
    drums.prepare (sampleRate, block);
    sampler.prepare (sampleRate, block);
    fx.prepare (sampleRate, block);
    masterGain.reset (sampleRate, 0.03);
    masterGain.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (masterVol->load(), -60.0f));
    keyboardState.reset();
}

void GeminisInstrumentProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numOut = getTotalNumOutputChannels();
    buffer.clear();
    if (n == 0) return;

    keyboardState.processNextMidiBuffer (midi, 0, n, true);

    if (work.getNumSamples() < n)
        work.setSize (2, n, false, false, true);
    float* L = work.getWritePointer (0);
    float* R = work.getWritePointer (1);
    juce::FloatVectorOperations::clear (L, n);
    juce::FloatVectorOperations::clear (R, n);

    const int m = mode.load();
    if (m != lastAudioMode)
    {
        // Al cambiar de modo se cortan las voces del anterior y las colas de los efectos
        synth.reset();
        drums.reset();
        sampler.reset();
        fx.reset();
        lastAudioMode = m;
    }

    // Sin tempo del DAW (programa independiente) se usa el tempo propio
    double bpm = apvts.getRawParameterValue ("seq_bpm")->load();
    if (auto* head = getPlayHead())
        if (auto pos = head->getPosition())
            if (auto b = pos->getBpm())
                bpm = *b;

    switch ((Mode) m)
    {
        case Mode::synth:       synth.render (L, R, n, midi, bpm); break;
        case Mode::drums:       drums.render (L, R, n, midi, getPlayHead()); break;
        case Mode::instruments: sampler.render (L, R, n, midi); break;
        case Mode::none:        break;
    }

    if ((Mode) m != Mode::none)
        fx.process (L, R, n, bpm);

    masterGain.setTargetValue (juce::Decibels::decibelsToGain (masterVol->load(), -60.0f));
    float peak = 0.0f;
    for (int i = 0; i < n; ++i)
    {
        const float g = masterGain.getNextValue();
        float l = L[i] * g, r = R[i] * g;
        if (! std::isfinite (l)) l = 0.0f;
        if (! std::isfinite (r)) r = 0.0f;
        // Limitador suave por encima de -0.5 dBFS para no saturar nunca el DAW
        if (std::abs (l) > 0.94f) l = std::copysign (0.94f + 0.06f * std::tanh ((std::abs (l) - 0.94f) * 16.0f), l);
        if (std::abs (r) > 0.94f) r = std::copysign (0.94f + 0.06f * std::tanh ((std::abs (r) - 0.94f) * 16.0f), r);
        L[i] = l; R[i] = r;
        peak = juce::jmax (peak, std::abs (l), std::abs (r));
    }
    outputPeak.store (juce::jmax (outputPeak.load(), peak));

    int w = scopeWrite.load();
    for (int i = 0; i < n; ++i)
    {
        scope[(size_t) w] = 0.5f * (L[i] + R[i]);
        w = (w + 1) % scopeSize;
    }
    scopeWrite.store (w);

    if (numOut >= 2)
    {
        buffer.copyFrom (0, 0, L, n);
        buffer.copyFrom (1, 0, R, n);
    }
    else if (numOut == 1)
    {
        auto* out = buffer.getWritePointer (0);
        for (int i = 0; i < n; ++i) out[i] = 0.5f * (L[i] + R[i]);
    }
}

void GeminisInstrumentProcessor::timerCallback()
{
    // Vigilancia tras cargar un kit o un preset (el temporizador va a 15 Hz: unos 3 segundos)
    if (! paramGuards.empty())
    {
        ++guardTicks;
        if (guardTicks == 2 || guardTicks == 6 || guardTicks == 15 || guardTicks == 45)
            restoreBouncedParams();
        if (guardTicks >= 45) paramGuards.clear();
    }

    synth.updateTables();
    sampler.updateInstrument();
}

//==============================================================================
void GeminisInstrumentProcessor::setParam (const juce::String& id, float realValue)
{
    if (auto* p = apvts.getParameter (id))
        p->setValueNotifyingHost (p->convertTo0to1 (realValue));
}

float GeminisInstrumentProcessor::getParam (const juce::String& id) const
{
    if (auto* v = apvts.getRawParameterValue (id)) return v->load();
    return 0.0f;
}

GeminisInstrumentProcessor::ParamValues GeminisInstrumentProcessor::defaultValues (const std::function<bool (const juce::String&)>& which)
{
    ParamValues v;
    for (const auto& d : allParamDefs())
        if (which (d.id))
            v.emplace_back (d.id, d.def);
    return v;
}

void GeminisInstrumentProcessor::setParams (const ParamValues& values)
{
    // Último valor de cada parámetro, en el orden en que aparece por primera vez
    std::vector<std::pair<juce::RangedAudioParameter*, float>> targets;
    std::map<juce::RangedAudioParameter*, size_t> where;
    for (const auto& [id, real] : values)
        if (auto* p = apvts.getParameter (id))
        {
            const float norm = p->convertTo0to1 (real);
            if (auto it = where.find (p); it != where.end()) targets[it->second].second = norm;
            else { where[p] = targets.size(); targets.emplace_back (p, norm); }
        }

    const bool onMessageThread = juce::MessageManager::existsAndIsCurrentThread();
    if (onMessageThread) { paramGuards.clear(); guardTicks = 0; }

    for (const auto& [p, norm] : targets)
    {
        const float before = p->getValue();
        if (onMessageThread) paramGuards.push_back ({ p, before, norm });   // también los que no cambian
        if (std::abs (before - norm) < 1.0e-6f) continue;
        p->beginChangeGesture();
        p->setValueNotifyingHost (norm);
        p->endChangeGesture();
    }
}

int GeminisInstrumentProcessor::restoreBouncedParams()
{
    int restored = 0;
    for (const auto& g : paramGuards)
    {
        const float now = g.param->getValue();
        const bool bounced = std::abs (now - g.before) < 1.0e-5f || std::abs (now - g.param->getDefaultValue()) < 1.0e-5f;
        if (std::abs (now - g.target) > 1.0e-5f && bounced)
        {
            g.param->beginChangeGesture();
            g.param->setValueNotifyingHost (g.target);
            g.param->endChangeGesture();
            ++restored;
        }
    }
    return restored;
}

void GeminisInstrumentProcessor::notifyChanged()
{
    if (onPresetChanged) onPresetChanged();
}

void GeminisInstrumentProcessor::storeFxSnapshot (Mode m)
{
    if (m == Mode::none) return;
    auto& snap = fxSnapshots[(size_t) m];
    snap.clear();
    for (const auto& d : allParamDefs())
        if (isFxParam (d.id))
            snap.emplace_back (d.id, getParam (d.id));
}

bool GeminisInstrumentProcessor::restoreFxSnapshot (Mode m)
{
    const auto& snap = fxSnapshots[(size_t) m];
    if (snap.empty()) return false;
    setParams (snap);
    return true;
}

void GeminisInstrumentProcessor::setMode (Mode m)
{
    const auto previous = getMode();
    if (m == previous) return;
    storeFxSnapshot (previous);
    mode.store ((int) m);

    const bool restored = restoreFxSnapshot (m);
    if (m == Mode::synth && synthPreset < 0)
    {
        // Primera vez: un sonido que enseña lo que hace la curva
        int start = 0;
        for (int i = 0; i < (int) synthPresets().size(); ++i)
            if (synthPresets()[(size_t) i].name == juce::String::fromUTF8 ("Pad curvo que respira")) start = i;
        applySynthPreset (start);
    }
    else if (m == Mode::drums && kit < 0)
        applyKit (0);
    else if (m == Mode::instruments && ! restored)
    {
        auto v = defaultValues (isFxParam);
        v.emplace_back ("fx_rev_mix", 14.0f);
        setParams (v);
    }
    notifyChanged();
}

void GeminisInstrumentProcessor::applySynthPreset (int index)
{
    const auto& list = synthPresets();
    if (! juce::isPositiveAndBelow (index, (int) list.size())) return;
    const auto& p = list[(size_t) index];

    auto values = defaultValues (isSynthParam);
    for (const auto& [id, v] : p.values) values.emplace_back (id, v);
    setParams (values);
    synth.setDrawnWave (0, DrawnWave::preset (p.drawn1 >= 0 ? p.drawn1 : 1));
    synth.setDrawnWave (1, DrawnWave::preset (p.drawn2 >= 0 ? p.drawn2 : 2));
    synth.updateTables();

    synthPreset = index;
    synthPresetName = p.name;
    currentProgram = index;
    if (getMode() != Mode::synth) mode.store ((int) Mode::synth);
    notifyChanged();
}

void GeminisInstrumentProcessor::applyKit (int index)
{
    const auto& kits = drumKits();
    if (! juce::isPositiveAndBelow (index, (int) kits.size())) return;
    const auto& k = kits[(size_t) index];

    // Todo de una vez: si se pusieran primero los valores de fábrica y luego los del kit,
    // Maschine se quedaba con los de fábrica y los 16 pads acababan en «Bombo seco».
    auto values = defaultValues ([] (const juce::String& id) { return isFxParam (id) || isPadParam (id); });
    for (auto& v : kitPadValues (index)) values.push_back (std::move (v));
    values.emplace_back ("seq_bpm", (float) k.bpm);
    values.emplace_back ("seq_swing", k.swing);
    values.emplace_back ("seq_pattern", 0.0f);
    for (const auto& [id, v] : k.extra) values.emplace_back (id, v);
    setParams (values);
    for (int i = 0; i < numPatterns; ++i)
        drums.setPattern (i, k.patterns[(size_t) i]);

    kit = index;
    kitName = k.name;
    currentProgram = numSynthPrograms() + index;
    if (getMode() != Mode::drums) mode.store ((int) Mode::drums);
    notifyChanged();
}

GeminisInstrumentProcessor::ParamValues GeminisInstrumentProcessor::kitPadValues (int index) const
{
    const auto& k = drumKits()[(size_t) index];
    ParamValues v;
    for (int pad = 0; pad < numPads; ++pad)
    {
        const auto& pp = k.pads[(size_t) pad];
        const int snd = drumSoundIndex (pp.sound);
        jassert (snd >= 0);   // un nombre de sonido que no existe dejaría el pad en «Bombo seco»
        v.emplace_back (padParamId (pad, "snd"), (float) juce::jmax (0, snd));
        v.emplace_back (padParamId (pad, "tune"), pp.tune);
        v.emplace_back (padParamId (pad, "decay"), pp.decay);
        v.emplace_back (padParamId (pad, "tone"), pp.tone);
        v.emplace_back (padParamId (pad, "snap"), pp.snap);
        v.emplace_back (padParamId (pad, "drive"), pp.drive);
        v.emplace_back (padParamId (pad, "level"), pp.level);
        v.emplace_back (padParamId (pad, "pan"), pp.pan);
        v.emplace_back (padParamId (pad, "choke"), (float) pp.choke);
    }
    return v;
}

void GeminisInstrumentProcessor::applyInstrument (int index)
{
    if (! juce::isPositiveAndBelow (index, (int) instrumentList().size())) return;
    setParam ("ins_type", (float) index);
    currentProgram = numSynthPrograms() + numKitPrograms() + index;
    if (getMode() != Mode::instruments) setMode (Mode::instruments);
    notifyChanged();
}

//==============================================================================
int GeminisInstrumentProcessor::getNumPrograms()
{
    return numSynthPrograms() + numKitPrograms() + (int) instrumentList().size();
}

const juce::String GeminisInstrumentProcessor::getProgramName (int index)
{
    if (index < 0) return {};
    if (index < numSynthPrograms()) return "Sinte - " + synthPresets()[(size_t) index].name;
    index -= numSynthPrograms();
    if (index < numKitPrograms()) return juce::String::fromUTF8 ("Batería - ") + drumKits()[(size_t) index].name;
    index -= numKitPrograms();
    if (index < (int) instrumentList().size()) return "Instrumento - " + instrumentList()[(size_t) index].name;
    return {};
}

void GeminisInstrumentProcessor::setCurrentProgram (int index)
{
    auto apply = [this, index]
    {
        int i = index;
        if (i < 0) return;
        if (i < numSynthPrograms()) { applySynthPreset (i); return; }
        i -= numSynthPrograms();
        if (i < numKitPrograms()) { applyKit (i); return; }
        i -= numKitPrograms();
        applyInstrument (i);
    };
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr
        && juce::MessageManager::getInstance()->isThisTheMessageThread())
        apply();
    else
        juce::MessageManager::callAsync ([safe = juce::WeakReference<GeminisInstrumentProcessor> (this), index]
                                         { if (auto* p = safe.get()) p->setCurrentProgram (index); });
}

//==============================================================================
juce::File GeminisInstrumentProcessor::maschineKitFolder()
{
    return juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("Geminis")
               .getChildFile (juce::String::fromUTF8 ("Kits para Maschine"));
}

juce::File GeminisInstrumentProcessor::exportKitForMaschine (const juce::MemoryBlock& state, int kitIndex, const juce::File& parentFolder)
{
    constexpr double rate = 48000.0;
    constexpr int block = 256;
    GeminisInstrumentProcessor p;
    if (state.getSize() > 0) p.setStateInformation (state.getData(), (int) state.getSize());
    if (kitIndex >= 0) p.applyKit (kitIndex);
    if (p.getMode() != Mode::drums) p.setMode (Mode::drums);
    p.setParams ({ { "seq_mode", 0.0f }, { "midi_map", 0.0f }, { "vol", 0.0f } });
    p.drums.midiRoot.store (36);
    p.setPlayConfigDetails (0, 2, rate, block);
    p.prepareToPlay (rate, block);

    const auto kitLabel = p.kitName.isNotEmpty() ? p.kitName : juce::String::fromUTF8 ("Kit Géminis");
    auto dir = parentFolder.getChildFile (juce::File::createLegalFileName (kitLabel));
    dir.deleteRecursively();
    if (! dir.createDirectory()) return {};

    juce::WavAudioFormat wav;
    juce::AudioBuffer<float> buffer (2, block);
    for (int pad = 0; pad < numPads; ++pad)
    {
        // Silencio entre pads: se cortan voces y colas del anterior
        p.drums.reset();
        p.fx.reset();

        juce::AudioBuffer<float> out (2, (int) (rate * 6.0));
        int written = 0, quietSamples = 0;
        const int note = padToNote (pad, 0);
        while (written + block <= out.getNumSamples())
        {
            juce::MidiBuffer midi;
            if (written == 0) midi.addEvent (juce::MidiMessage::noteOn (10, note, (juce::uint8) 110), 0);
            if (written <= (int) (rate * 0.1) && written + block > (int) (rate * 0.1))
                midi.addEvent (juce::MidiMessage::noteOff (10, note), (int) (rate * 0.1) - written);
            p.processBlock (buffer, midi);
            for (int ch = 0; ch < 2; ++ch) out.copyFrom (ch, written, buffer, ch, 0, block);
            written += block;
            const float peak = buffer.getMagnitude (0, block);
            quietSamples = peak < 0.0005f ? quietSamples + block : 0;   // -66 dB
            if (written > (int) (rate * 0.3) && quietSamples > (int) (rate * 0.25)) break;
        }

        // Quita el silencio final y cierra con un fundido corto
        int length = written;
        while (length > 0 && out.getMagnitude (0, length - 1, 1) < 0.0005f && out.getMagnitude (1, length - 1, 1) < 0.0005f) --length;
        length = juce::jmax (length, (int) (rate * 0.05));
        const int fade = juce::jmin (length, (int) (rate * 0.005));
        for (int ch = 0; ch < 2; ++ch) out.applyGainRamp (ch, length - fade, fade, 1.0f, 0.0f);

        const auto soundName = drumSoundNames()[juce::roundToInt (p.getParam (padParamId (pad, "snd")))];
        auto file = dir.getChildFile (juce::String (pad + 1).paddedLeft ('0', 2) + " " + juce::File::createLegalFileName (soundName) + ".wav");
        std::unique_ptr<juce::OutputStream> os (file.createOutputStream().release());
        if (os == nullptr) return {};
        std::unique_ptr<juce::AudioFormatWriter> writer (wav.createWriterFor (os.get(), rate, 2, 24, {}, 0));
        if (writer == nullptr) return {};
        os.release();
        writer->writeFromAudioSampleBuffer (out, 0, length);
    }
    return dir;
}

juce::File GeminisInstrumentProcessor::userSoundFolder()
{
    auto dir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("Geminis").getChildFile ("Sonidos");
    dir.createDirectory();
    return dir;
}

bool GeminisInstrumentProcessor::saveUserSound (const juce::File& file)
{
    juce::XmlElement xml ("GeminisSound");
    xml.setAttribute ("version", 1);
    for (const auto& d : allParamDefs())
        if (isSynthParam (d.id))
        {
            auto* e = xml.createNewChildElement ("p");
            e->setAttribute ("id", d.id);
            e->setAttribute ("v", (double) getParam (d.id));
        }
    xml.setAttribute ("drawn1", synth.getDrawnWave (0).toString());
    xml.setAttribute ("drawn2", synth.getDrawnWave (1).toString());
    if (! xml.writeTo (file)) return false;
    synthPreset = -2;
    synthPresetName = file.getFileNameWithoutExtension();
    notifyChanged();
    return true;
}

bool GeminisInstrumentProcessor::loadUserSound (const juce::File& file)
{
    auto xml = juce::XmlDocument::parse (file);
    if (xml == nullptr || ! xml->hasTagName ("GeminisSound")) return false;
    auto values = defaultValues (isSynthParam);
    for (auto* e : xml->getChildWithTagNameIterator ("p"))
    {
        const auto id = e->getStringAttribute ("id");
        if (isSynthParam (id)) values.emplace_back (id, (float) e->getDoubleAttribute ("v"));
    }
    setParams (values);
    synth.setDrawnWave (0, DrawnWave::fromString (xml->getStringAttribute ("drawn1")));
    synth.setDrawnWave (1, DrawnWave::fromString (xml->getStringAttribute ("drawn2")));
    synth.updateTables();
    synthPreset = -2;
    synthPresetName = file.getFileNameWithoutExtension();
    if (getMode() != Mode::synth) mode.store ((int) Mode::synth);
    notifyChanged();
    return true;
}

//==============================================================================
void GeminisInstrumentProcessor::getStateInformation (juce::MemoryBlock& dest)
{
    auto state = apvts.copyState();
    state.setProperty ("mode", mode.load(), nullptr);
    state.setProperty ("synthPreset", synthPreset, nullptr);
    state.setProperty ("synthPresetName", synthPresetName, nullptr);
    state.setProperty ("kit", kit, nullptr);
    state.setProperty ("kitName", kitName, nullptr);
    state.setProperty ("padLayout", padLayoutVersion, nullptr);
    state.setProperty ("seqDefaultOff", true, nullptr);
    state.setProperty ("midiRoot", drums.midiRoot.load(), nullptr);
    state.setProperty ("program", currentProgram, nullptr);
    state.setProperty ("drawn1", synth.getDrawnWave (0).toString(), nullptr);
    state.setProperty ("drawn2", synth.getDrawnWave (1).toString(), nullptr);
    for (int i = 0; i < numPatterns; ++i)
        state.setProperty ("pattern" + juce::String (i), drums.getPattern (i).toString(), nullptr);

    // Efectos guardados de los otros modos (el actual ya va en los parámetros)
    juce::ValueTree snaps ("FxSnapshots");
    for (int m = 1; m < 4; ++m)
    {
        juce::ValueTree s ("Mode" + juce::String (m));
        if (m != mode.load())
            for (const auto& [id, v] : fxSnapshots[(size_t) m]) s.setProperty (id, v, nullptr);
        snaps.appendChild (s, nullptr);
    }
    state.appendChild (snaps, nullptr);

    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, dest);
}

void GeminisInstrumentProcessor::setStateInformation (const void* data, int size)
{
    auto xml = getXmlFromBinary (data, size);
    if (xml == nullptr) return;
    auto state = juce::ValueTree::fromXml (*xml);
    if (! state.isValid() || ! state.hasType (apvts.state.getType())) return;
    if (juce::MessageManager::existsAndIsCurrentThread()) paramGuards.clear();   // manda el estado del DAW

    mode.store (juce::jlimit (0, 3, (int) state.getProperty ("mode", 0)));
    synthPreset = (int) state.getProperty ("synthPreset", -1);
    synthPresetName = state.getProperty ("synthPresetName", "").toString();
    kit = (int) state.getProperty ("kit", -1);
    kitName = state.getProperty ("kitName", "").toString();
    currentProgram = (int) state.getProperty ("program", 0);
    if (state.hasProperty ("drawn1")) synth.setDrawnWave (0, DrawnWave::fromString (state.getProperty ("drawn1").toString()));
    if (state.hasProperty ("drawn2")) synth.setDrawnWave (1, DrawnWave::fromString (state.getProperty ("drawn2").toString()));
    for (int i = 0; i < numPatterns; ++i)
        if (state.hasProperty ("pattern" + juce::String (i)))
            drums.setPattern (i, Pattern::fromString (state.getProperty ("pattern" + juce::String (i)).toString()));

    auto snaps = state.getChildWithName ("FxSnapshots");
    for (int m = 1; m < 4; ++m)
    {
        fxSnapshots[(size_t) m].clear();
        auto s = snaps.getChildWithName ("Mode" + juce::String (m));
        for (int k = 0; k < s.getNumProperties(); ++k)
        {
            const auto id = s.getPropertyName (k).toString();
            fxSnapshots[(size_t) m].emplace_back (id, (float) s.getProperty (id));
        }
    }
    if (snaps.isValid()) state.removeChild (snaps, nullptr);
    const bool oldPadLayout = (int) state.getProperty ("padLayout", 0) < padLayoutVersion;
    state.removeProperty ("padLayout", nullptr);
    // Antes el secuenciador venía «Con el DAW» de fábrica y se quedaba guardado así en cada
    // proyecto: el patrón sonaba al dar play encima del MIDI grabado. Esos estados lo apagan.
    const bool oldSeqDefault = ! (bool) state.getProperty ("seqDefaultOff", false);
    state.removeProperty ("seqDefaultOff", nullptr);
    drums.midiRoot.store (juce::jlimit (0, 112, (int) state.getProperty ("midiRoot", 36)));
    state.removeProperty ("midiRoot", nullptr);
    apvts.replaceState (state);
    if (oldSeqDefault && juce::roundToInt (getParam ("seq_mode")) == 1)
        setParams ({ { "seq_mode", 0.0f } });

    // Guardado con una distribución de pads anterior: pads y patrones de fábrica del mismo kit
    // (se busca por nombre), con la distribución de Maschine. El resto del estado se respeta.
    if (oldPadLayout && kit >= 0)
    {
        const auto& kits = drumKits();
        for (int i = 0; i < (int) kits.size(); ++i)
            if (kits[(size_t) i].name == kitName) kit = i;
        if (juce::isPositiveAndBelow (kit, (int) kits.size()))
        {
            kitName = kits[(size_t) kit].name;
            setParams (kitPadValues (kit));
            for (int i = 0; i < numPatterns; ++i)
                drums.setPattern (i, kits[(size_t) kit].patterns[(size_t) i]);
        }
    }

    juce::MessageManager::callAsync ([safe = juce::WeakReference<GeminisInstrumentProcessor> (this)]
    {
        if (auto* p = safe.get())
        {
            p->synth.updateTables();
            p->sampler.updateInstrument();
            p->notifyChanged();
        }
    });
}

juce::AudioProcessorEditor* GeminisInstrumentProcessor::createEditor() { return new GeminisInstrumentEditor (*this); }

#if ! GEMINIS_PROGRAMA  // el programa Géminis crea los dos procesadores por su cuenta
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new GeminisInstrumentProcessor(); }
#endif
