/*
  ------------------------------------------------------------------------------
    NetSupport.cpp

    See NetSupport.h.

    Author: Olivier Doaré, github.com/odoare
    Dual-licensed, mirroring the JUCE framework it depends on: under the GNU
    AGPL Version 3.0, or under commercial terms available from the author.
    SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-FXME-Commercial
  ------------------------------------------------------------------------------
*/

#include "NetSupport.h"

#include "PluginProcessor.h"
#include "ParamIDs.h"
#include "Effects/EffectFactory.h"

namespace camshaft
{

namespace
{
    // Events, mirror to source. The first byte is the kind.
    //   panic          nothing
    //   learnStart     u8 length, the parameter ID (UTF-8)
    //   learnCancel    nothing
    enum EventKind : std::uint8_t { panicEvent = 1, learnStartEvent = 2, learnCancelEvent = 3 };

    constexpr int pollHz = 20;                   // the mirror's timer
    constexpr juce::uint32 stateQuietMs = 300;   // an edit is reported once this much time passes without another

    //==========================================================================
    // The engine's Display, as one block of floats. The walk is the layout:
    // the source reads in this order, the mirror stores in this order, and
    // both are this build's, so it needs no version of its own (a mirror and
    // a source of different builds do not agree on the block's size, and the
    // frame is ignored).
    template <typename Visit>
    void walkDisplay (cam::CamEngine::Display& d, Visit&& visit)
    {
        for (auto& a : d.active)        visit (a);
        visit (d.newestVoice);
        for (auto& a : d.modUsed)       visit (a);
        for (auto& row : d.camValue)
            for (auto& a : row)         visit (a);
        for (auto& a : d.source)        visit (a);
        for (auto& row : d.curvePos)
            for (auto& a : row)         visit (a);
        visit (d.voicesActive);
        visit (d.polyphony);
        visit (d.steals);
        visit (d.noteOns);
        visit (d.sustainDown);
        for (auto& a : d.modPhase)      visit (a);
        for (auto& a : d.modStage)      visit (a);
        for (auto& voice : d.ranges)
            for (auto& r : voice)
            {
                visit (r.start);
                visit (r.cycle);
                visit (r.overlap);
                visit (r.phase);
            }
    }

    template <typename T>
    void store (std::atomic<T>& a, float v) noexcept
    {
        if constexpr (std::is_same_v<T, float>)
            a.store (v, std::memory_order_relaxed);
        else if constexpr (std::is_same_v<T, bool>)
            a.store (v > 0.5f, std::memory_order_relaxed);
        else
            a.store ((T) std::lround (v), std::memory_order_relaxed);
    }
}

//==============================================================================
NetSupport::NetSupport (CamshaftAudioProcessor& owner) : processor (owner)
{
    auto& telemetry = net.telemetry();

    // The master section. Names are the protocol between a source and a mirror
    // of the same build: do not rename them.
    telemetry.addMeter ("outL", processor.outputMeters[0]);
    telemetry.addMeter ("outR", processor.outputMeters[1]);
    telemetry.addValue ("outPeakDb", processor.outputPeakDb);
    for (int a = 0; a < cam::numAux; ++a)
        telemetry.addValue ("auxPeak" + std::to_string (a), processor.auxPeak[(size_t) a]);

    telemetry.addScalar ("limiterGr", [this] { return processor.limiter.getGainReductionDb(); });
    telemetry.addScalar ("load", [this] { return (float) processor.loadMeasurer.getLoadAsProportion(); });
    telemetry.addScalar ("playing", [this] { return processor.hostPlaying.load (std::memory_order_relaxed) ? 1.0f : 0.0f; });

    telemetry.addTap ("spectrum", processor.spectrumTap);
    telemetry.addTap ("out", processor.outputTap);

    // The engine's Display, and the cams' scopes.
    auto& display = processor.getEngine().getDisplay();
    int displayFloats = 0;
    walkDisplay (display, [&displayFloats] (auto&) { ++displayFloats; });
    telemetry.addBlock ("display", displayFloats,
                        [&display] (float* out)
                        {
                            walkDisplay (display, [&out] (auto& a) { *out++ = (float) a.load (std::memory_order_relaxed); });
                        },
                        [&display] (const float* in)
                        {
                            walkDisplay (display, [&in] (auto& a) { store (a, *in++); });
                        });
    for (int c = 0; c < cam::numCams; ++c)
        telemetry.addTap ("scope" + std::to_string (c), display.scopes[(size_t) c]);

    registerEffects();

    // MIDI learn. The next CC arrives at the audio, which is the server's: the
    // mirror tells it when to listen (events), and the server tells what it
    // learned (these values, which the mirror's timer turns into an assignment).
    telemetry.addValue ("learnCount", learnCount);
    telemetry.addValue ("learnCc", learnCc);
    telemetry.addValue ("learnParam", learnParam);
    telemetry.addValue ("alive", alive);

    auto& learn = processor.getMidiLearn();
    learn.onStartLearning = [this] (const juce::String& paramID) { postLearnStart (paramID); };
    learn.onCancelLearning = [this] { postLearnCancel(); };
    learn.onLearned = [this] (int cc, int paramIndex)
    {
        learnCc.store ((float) cc);
        learnParam.store ((float) paramIndex);
        learnCount.store (learnCount.load() + 1.0f);
    };

    net.onEvent = [this] (const std::uint8_t* data, std::size_t size) { handleEvent (data, size); };
}

NetSupport::~NetSupport()
{
    auto& learn = processor.getMidiLearn();
    learn.onStartLearning = nullptr;
    learn.onCancelLearning = nullptr;
    learn.onLearned = nullptr;

    if (mirrorActive)
    {
        stopTimer();
        processor.getStructure().removeChangeListener (this);
        processor.getSources().removeChangeListener (this);
        learn.removeChangeListener (this);
    }
}

void NetSupport::registerEffects()
{
    // Each effect shows its own readings (a compressor's gain reduction, an
    // equaliser's analyser...); every slot holds every effect, so all of them
    // are registered, each under its slot's prefix. A tap of an effect that is
    // not the slot's active one is never pushed to, and costs nothing.
    const auto& types = EffectFactory::types();
    for (int chain = 0; chain <= cam::numAux; ++chain)
    {
        const bool isMaster = chain == cam::numAux;
        auto& effectChain = isMaster ? processor.getMasterChain() : processor.getAuxChain (chain);
        const juce::String chainPrefix = isMaster ? juce::String (ids::masterPrefix) : juce::String (ids::auxPrefix (chain));

        for (int slot = 0; slot < EffectChain::numSlots; ++slot)
            for (size_t t = 0; t < types.size(); ++t)
                if (types[t].registerTelemetry)
                    types[t].registerTelemetry (effectChain.getSlot (slot).getEffect ((int) t), net.telemetry(),
                                                EffectSlot::perTypePrefix (EffectChain::slotPrefix (chainPrefix, slot), types[t].name));
    }
}

//==============================================================================
void NetSupport::prepareToPlay()
{
    // The role is set before prepareToPlay, and the plugin is prepared again
    // when it changes (FxmeNet's local fallback turns a mirror into a local copy).
    alive.store (net.isSource() ? 1.0f : 0.0f);

    if (net.isMirror())
    {
        if (! mirrorActive)
        {
            mirrorActive = true;
            learnBaselined = false;
            processor.getStructure().addChangeListener (this);
            processor.getSources().addChangeListener (this);
            processor.getMidiLearn().addChangeListener (this);
            startTimerHz (pollHz);
        }
        lastSignature = stateSignature();
    }
    else if (mirrorActive)
    {
        mirrorActive = false;
        changePending = false;
        stopTimer();
        processor.getStructure().removeChangeListener (this);
        processor.getSources().removeChangeListener (this);
        processor.getMidiLearn().removeChangeListener (this);
    }
}

void NetSupport::stateReplaced()
{
    // The state a mirror receives (the server's, when its editor opens) is not
    // an edit of the user's: do not send it back.
    if (mirrorActive)
    {
        lastSignature = stateSignature();
        changePending = false;
    }
}

void NetSupport::stateMayHaveChanged()
{
    if (! mirrorActive)
        return;
    changePending = true;
    changeDueAt = juce::Time::getMillisecondCounter() + stateQuietMs;
}

void NetSupport::changeListenerCallback (juce::ChangeBroadcaster*)
{
    stateMayHaveChanged();
}

void NetSupport::timerCallback()
{
    // What the server learned. The first frame only sets the reference: the
    // server may have learned before this editor opened, and that is in the
    // state this mirror was given.
    if (alive.load() > 0.5f)
    {
        const float count = learnCount.load();
        if (! learnBaselined)
        {
            learnBaselined = true;
            seenLearnCount = count;
        }
        else if (count > seenLearnCount)
        {
            seenLearnCount = count;
            processor.getMidiLearn().applyLearned ((int) learnCc.load(), (int) learnParam.load());
            lastSignature = stateSignature();   // the server has the map already
        }
    }

    if (changePending && (juce::int32) (juce::Time::getMillisecondCounter() - changeDueAt) >= 0)
    {
        changePending = false;
        const auto signature = stateSignature();
        if (signature != lastSignature)
        {
            lastSignature = signature;
            net.notifyStateChanged();
        }
    }
}

//==============================================================================
// What the editor edits that is not a parameter. The structure (routes, belt,
// curves, CC sources, the MIDI learn map, the locks), the audio the cams read
// with its options, the effects' own IRs (the embedded audio), the MPE switch.
// Read without creating anything, and in a form that does not change when the
// state is only read: the embedded audio by a hash of its data.
juce::uint64 NetSupport::stateSignature() const
{
    juce::uint64 hash = 1469598103934665603ULL;   // FNV-1a

    auto mix = [&hash] (const void* data, size_t size)
    {
        auto bytes = static_cast<const std::uint8_t*> (data);
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= bytes[i];
            hash *= 1099511628211ULL;
        }
    };
    auto mixString = [&mix] (const juce::String& s) { mix (s.toRawUTF8(), s.getNumBytesAsUTF8()); };

    const auto state = processor.getAPVTS().state;
    mixString (state.getChildWithName (StructureState::structureType).toXmlString());
    mixString (state.getChildWithName ("SourceOptions").toXmlString());

    for (const auto& entry : state.getChildWithName (fxme::EmbeddedAudio::containerType))
    {
        mixString (entry.getProperty (fxme::EmbeddedAudio::slotProperty).toString());
        mixString (entry.getProperty (fxme::EmbeddedAudio::nameProperty).toString());
        const auto dataHash = entry.getProperty (fxme::EmbeddedAudio::dataProperty).toString().hashCode64();
        mix (&dataHash, sizeof (dataHash));
    }

    const bool mpe = processor.getMpe();
    mix (&mpe, sizeof (mpe));
    return hash;
}

//==============================================================================
bool NetSupport::post (const std::vector<std::uint8_t>& event)
{
    return net.postEvent (event.data(), event.size());
}

bool NetSupport::postPanic()
{
    return net.isMirror() && post ({ panicEvent });
}

bool NetSupport::postLearnStart (const juce::String& paramID)
{
    if (! net.isMirror())
        return false;

    std::vector<std::uint8_t> event;
    fxme::net::ByteWriter writer (event);
    const auto length = (std::uint8_t) juce::jmin (255, (int) paramID.getNumBytesAsUTF8());
    writer.u8 (learnStartEvent);
    writer.u8 (length);
    writer.bytes (paramID.toRawUTF8(), length);
    return post (event);
}

bool NetSupport::postLearnCancel()
{
    return net.isMirror() && post ({ learnCancelEvent });
}

// On the source, from a thread of the host (not the audio thread).
void NetSupport::handleEvent (const std::uint8_t* data, std::size_t size)
{
    fxme::net::ByteReader reader (data, size);
    switch (reader.u8())
    {
        case panicEvent:
            processor.requestPanic();
            break;

        case learnStartEvent:
        {
            const auto length = reader.u8();
            if (const auto* text = reader.take (length))
                processor.getMidiLearn().startLearning (juce::String::fromUTF8 ((const char*) text, length));
            break;
        }

        case learnCancelEvent:
            processor.getMidiLearn().cancelLearning();
            break;

        default:
            break;
    }
}

} // namespace camshaft
