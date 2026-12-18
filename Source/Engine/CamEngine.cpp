/*
  ------------------------------------------------------------------------------
    CamEngine.cpp

    See CamEngine.h.

    Author: Olivier Doaré, github.com/odoare
    Licenced under the GNU LGPL Version 3.0
    SPDX-License-Identifier: LGPL-3.0-or-later
  ------------------------------------------------------------------------------
*/

#include "CamEngine.h"
#include <FxmeTools/dsp/Lfo.h>
#include <FxmeTools/synth/ModGraph.h>
#include <FxmeTools/util/Math.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace cam
{

CamEngine::CamEngine()
{
    // Fixed capacity, made once: the editor may be reading them at any time.
    for (auto& s : display.scopes)
        s.prepare (8192);

    for (int i = 0; i < numCcSources; ++i)
        ccNumbers[(size_t) i].store (20 + i);   // CC 20 .. 23 by default

    mpeTimbres.fill (0.5f);                     // CC 74 at rest (64), as MPE starts it

    for (auto& m : display.curvePos)
        for (auto& v : m)
            v.store (-1.0f);

    fxme::WavetableReader::warmUp();
}

CamEngine::~CamEngine() = default;

void CamEngine::prepare (double sampleRate, int maxBlock)
{
    state.sampleRate = sampleRate > 0.0 ? sampleRate : 44100.0;
    maxBlockSize = std::max (1, maxBlock);

    vocoderEngine.prepare (state.sampleRate);
    state.vocoderEngine = &vocoderEngine;

    for (int v = 0; v < maxVoices; ++v)
        voices[(size_t) v].prepare (state, v);
    allocator.reset();

    for (auto& lfo : globalLfos)
        lfo.setSampleRate (state.sampleRate);

    for (auto& s : scopeScratch)
        s.assign ((size_t) maxBlockSize, 0.0f);
    silence.assign ((size_t) maxBlockSize, 0.0f);

    samplesToControl = 0;
    numPlayingVoices = 0;
}

void CamEngine::setSource (std::shared_ptr<const EngineSource> source)
{
    const std::lock_guard<std::mutex> lock (sourceLock);
    ownedSources.push_back (source);
    published.store (source.get(), std::memory_order_seq_cst);
    freeRetiredSources();
}

void CamEngine::freeRetiredSources()
{
    // Called with sourceLock held. Keep the published source and the one the
    // audio thread holds; the rest can go (see beginBlock for the handshake).
    const auto* pub = published.load (std::memory_order_seq_cst);
    const auto* held = inUse.load (std::memory_order_seq_cst);
    ownedSources.erase (std::remove_if (ownedSources.begin(), ownedSources.end(),
                                        [&] (const auto& s) { return s.get() != pub && s.get() != held; }),
                        ownedSources.end());
}

std::shared_ptr<const fxme::WavetableSource> CamEngine::getSource() const
{
    const std::lock_guard<std::mutex> lock (sourceLock);
    const auto* pub = published.load();
    for (const auto& s : ownedSources)
        if (s.get() == pub)
            return s->raw;
    return {};
}

void CamEngine::setRoute (int i, int source, int destination, int via) noexcept
{
    if (i < 0 || i >= maxRoutes)
        return;
    if (destination < 0 || source <= 0)
        routes.clear (i);
    else
        routes.set (i, source, destination, via);
}

void CamEngine::setNumGlobalDests (int n)
{
    numGlobalDests = std::max (0, n);
    globalOffsets.assign ((size_t) numGlobalDests, 0.0f);
    globalTouched.assign ((size_t) numGlobalDests, 0);
    touchedGlobals.clear();
    touchedGlobals.reserve ((size_t) maxRoutes);
}

//==============================================================================
void CamEngine::beginBlock (const BlockSettings& s)
{
    // MPE switched: the held notes belong to the other scheme (their keys
    // carry a channel or not), so they are released, and the channels'
    // expression starts over.
    if (s.mpe != mpe)
    {
        allNotesOff();
        mpe = s.mpe;
        mpeIn.clear();
        mpePressures.fill (0.0f);
        mpeTimbres.fill (0.5f);
    }

    // Each MPE note has its own pitch: one voice per note, no glide between
    // them (a glide arrives as the channel's bend).
    allocator.setMode (mpe ? fxme::VoiceAllocator::Mode::poly
                           : (fxme::VoiceAllocator::Mode) fxme::jlimit (0, 2, s.voiceMode));
    allocator.setPolyphony (fxme::jlimit (1, maxVoices, s.polyphony));

    state.bpm = s.bpm > 1.0 ? s.bpm : 120.0;
    state.ppq = s.ppq;
    state.playing = s.playing;
    // The host position at the next control update, which comes
    // samplesToControl samples into this block (control blocks do not line
    // up with the host's blocks).
    ppqNow = s.ppq + (double) samplesToControl * beatsPerSample();
    state.glideSeconds = mpe ? 0.0f : s.glideSeconds;
    state.glideLegatoOnly = s.glideLegatoOnly;
    state.pitchBendRange = s.pitchBendRange;
    state.interpolation = (fxme::WavetableReader::Interpolation) fxme::jlimit (0, 2, s.interpolation);
    for (int a = 0; a < numAux; ++a)
        state.auxDryMute[a] = s.auxDryMute[a];

    for (int c = 0; c < numCams; ++c)
    {
        if (s.camValues[c] == nullptr)
            continue;
        for (int f = 0; f < numCamFields; ++f)
        {
            state.camValue[c][f] = s.camValues[c][f];
            state.camNorm[c][f] = camSpecs[f].toNorm (s.camValues[c][f]);
        }
        state.camAudible[c] = state.camValue[c][cfAudible] > 0.5f;
    }

    for (int m = 0; m < numModulators; ++m)
    {
        if (s.modValues[m] == nullptr)
            continue;
        for (int f = 0; f < numModFields; ++f)
        {
            state.modValue[m][f] = s.modValues[m][f];
            state.modNorm[m][f] = modSpecs[f].toNorm (s.modValues[m][f]);
        }
        const int type = (int) state.modValue[m][mfType];
        const bool wasGlobal = state.modIsGlobal[m];
        state.modIsGlobal[m] = (type == mtLfo && state.modValue[m][mfMode] > 0.5f)
                            || (type == mtCurve && state.modValue[m][mfDawSync] > 0.5f);
        if (state.modIsGlobal[m] && ! wasGlobal)
            globalLfos[(size_t) m].noteOn();
    }

    for (int m = 0; m < numModulators; ++m)
        sharedCurves[(size_t) m].readIfChanged (state.curves[(size_t) m], curveSeen[(size_t) m]);

    if (s.routeDepths != nullptr)
        updateRoutes (s.routeDepths);
    updateUsage();
    updateGraph();

    // The source for this block. Hazard pointer: announce it, then check it
    // is still the published one; the owner frees only sources that are
    // neither published nor announced, so the one used here stays alive.
    const EngineSource* src = published.load (std::memory_order_seq_cst);
    bool stable = false;
    for (int attempt = 0; attempt < 16 && ! stable; ++attempt)
    {
        inUse.store (src, std::memory_order_seq_cst);
        const auto* again = published.load (std::memory_order_seq_cst);
        stable = again == src;
        src = again;
    }
    // Never stable (sources published faster than blocks run): skip a block
    // rather than read one that may be gone.
    state.source = stable ? src : nullptr;
}

void CamEngine::updateRoutes (const float* depths)
{
    state.camRoutes.clear();
    state.globalRoutes.clear();
    for (auto& r : state.modRoutes)
        r.clear();
    std::memset (state.camFieldModulated, 0, sizeof (state.camFieldModulated));

    for (int i = 0; i < maxRoutes; ++i)
    {
        const auto r = routes.get (i);
        const float depth = depths[i];
        if (r.source <= 0 || r.source >= numSources || r.destination < 0 || isZero (depth))
            continue;

        ActiveRoute a;
        a.source = r.source;
        a.via = (r.via > 0 && r.via < numSources) ? r.via : 0;
        a.depth = depth;
        a.destination = r.destination;

        if (r.destination < numCamDests)
        {
            const int c = r.destination / numCamFields, f = r.destination % numCamFields;
            if (! camSpecs[f].modulatable)
                continue;
            state.camRoutes.add (a);
            state.camFieldModulated[c][f] = true;
        }
        else if (r.destination < globalDestBase)
        {
            const int m = (r.destination - modDestBase) / numModFields;
            const int f = (r.destination - modDestBase) % numModFields;
            if (! modSpecs[f].modulatable)
                continue;
            state.modRoutes[(size_t) m].add (a);
        }
        else if (r.destination - globalDestBase < numGlobalDests)
        {
            state.globalRoutes.add (a);
        }
    }
}

void CamEngine::updateUsage()
{
    // Which modulators feed something: the sources (and vias) of the routes
    // to cams and global destinations, then, until nothing changes, the
    // modulators feeding a used one. An "Off" modulator feeds nothing.
    bool used[numModulators] {};
    auto isOff = [this] (int m) { return (int) state.modValue[m][mfType] == mtOff; };
    auto mark = [&] (int s)
    {
        const int m = s - srcModFirst;
        if (m >= 0 && m < numModulators && ! used[m] && ! isOff (m))
        {
            used[m] = true;
            return true;
        }
        return false;
    };

    for (const auto* list : { &state.camRoutes, &state.globalRoutes })
        for (int i = 0; i < list->size; ++i)
        {
            mark (list->items[(size_t) i].source);
            mark (list->items[(size_t) i].via);
        }

    for (bool grew = true; grew;)
    {
        grew = false;
        for (int m = 0; m < numModulators; ++m)
        {
            if (! used[m])
                continue;
            const auto& list = state.modRoutes[(size_t) m];
            for (int i = 0; i < list.size; ++i)
            {
                grew = mark (list.items[(size_t) i].source) || grew;
                grew = mark (list.items[(size_t) i].via) || grew;
            }
        }
    }

    for (int m = 0; m < numModulators; ++m)
        state.modUsed[m] = used[m];
}

void CamEngine::updateGraph()
{
    fxme::ModGraph graph (numCams);
    for (int s = 0; s < numCams; ++s)
        for (int d = 0; d < numCams; ++d)
        {
            int t = xmod[(size_t) (s * numCams + d)].load (std::memory_order_relaxed);
            if (s == d && t != 1)
                t = 0;               // only FM can feed back on itself
            state.xmodType[s][d] = t;
            if (t != 0)
                graph.connect (s, d);
        }

    if (! graph.topologicalOrder (state.camOrder))
    {
        // A cycle slipped through (the editor refuses them): drop every
        // connection rather than read samples in the wrong order.
        for (int s = 0; s < numCams; ++s)
            for (int d = 0; d < numCams; ++d)
                if (s != d)
                    state.xmodType[s][d] = 0;
        for (int c = 0; c < numCams; ++c)
            state.camOrder[c] = c;
    }

    // A cam is computed when it is heard or feeds (directly or not) one that is.
    for (int c = 0; c < numCams; ++c)
        state.camNeeded[c] = state.camAudible[c];
    for (int pass = 0; pass < numCams; ++pass)
        for (int s = 0; s < numCams; ++s)
            for (int d = 0; d < numCams; ++d)
                if (s != d && state.xmodType[s][d] != 0 && state.camNeeded[d])
                    state.camNeeded[s] = true;

    for (int s = 0; s < numCams; ++s)
    {
        state.camFeeds[s] = false;
        for (int d = 0; d < numCams; ++d)
            if (s != d && state.xmodType[s][d] != 0 && state.camNeeded[d])
                state.camFeeds[s] = true;
    }
}

//==============================================================================
namespace
{
    // The allocator matches notes by number only: with MPE the channel goes
    // in the number, so the same key on two channels is two notes.
    constexpr int noteKey (int note, int channel) noexcept { return (note & 127) + 128 * channel; }
    constexpr int keyNote (int key) noexcept               { return key & 127; }
    constexpr int keyChannel (int key) noexcept            { return (key >> 7) & 15; }
}

void CamEngine::applyAction (const fxme::VoiceAllocator::Action& a)
{
    using T = fxme::VoiceAllocator::Action::Type;
    if (a.voice < 0 || a.voice >= maxVoices)
        return;
    auto& v = voices[(size_t) a.voice];
    const int note = keyNote (a.note);

    const bool glideAllowed = state.glideSeconds > 0.0f && lastNote >= 0
                              && (! state.glideLegatoOnly || a.legato);
    const float glideFrom = glideAllowed ? (float) lastNote : -1.0f;

    // A member channel's note starts with that channel's expression, as it
    // stands now (a source sends the bend just before the note-on).
    NoteExpression e;
    e.channel = keyChannel (a.note);
    if (e.channel != 0)
    {
        e.bend = mpeIn.own (e.channel);
        e.pressure = mpePressures[(size_t) e.channel];
        e.timbre = mpeTimbres[(size_t) e.channel];
    }

    switch (a.type)
    {
        case T::start:     v.start (note, a.velocity, glideFrom, e); lastNote = note; break;
        case T::steal:     v.steal (note, a.velocity, glideFrom, e); lastNote = note;
                           display.steals.fetch_add (1, std::memory_order_relaxed); break;
        case T::retrigger: v.retrigger (note, a.velocity, glideAllowed); lastNote = note; break;
        case T::glide:     v.moveTo (note); lastNote = note; break;
        case T::release:   v.release (a.velocity); break;
    }
}

void CamEngine::noteOn (int note, float velocity, int channel)
{
    if (velocity <= 0.0f)
    {
        noteOff (note, 0.0f, channel);
        return;
    }
    display.noteOns.fetch_add (1, std::memory_order_relaxed);
    fxme::VoiceAllocator::Action actions[fxme::VoiceAllocator::maxActions];
    const int n = allocator.noteOn (noteKey (note, mpe ? channel & 15 : 0), velocity, actions);
    for (int i = 0; i < n; ++i)
        applyAction (actions[i]);
}

void CamEngine::noteOff (int note, float releaseVelocity, int channel)
{
    fxme::VoiceAllocator::Action actions[fxme::VoiceAllocator::maxActions];
    const int n = allocator.noteOff (noteKey (note, mpe ? channel & 15 : 0), releaseVelocity, actions);
    for (int i = 0; i < n; ++i)
        applyAction (actions[i]);
}

void CamEngine::mpePitchBend (int channel, int value) noexcept
{
    if (! mpe || channel <= 0 || channel > 15)
        return;
    mpeIn.readPitchBend (channel, value);
    const float semitones = mpeIn.own (channel);
    for (auto& v : voices)
        v.channelBend (channel, semitones);
}

void CamEngine::mpePressure (int channel, float value01) noexcept
{
    if (! mpe || channel <= 0 || channel > 15)
        return;
    mpePressures[(size_t) channel] = value01;
    for (auto& v : voices)
        v.channelPressure (channel, value01);
}

void CamEngine::mpeTimbre (int channel, float value01) noexcept
{
    if (! mpe || channel <= 0 || channel > 15)
        return;
    mpeTimbres[(size_t) channel] = value01;
    for (auto& v : voices)
        v.channelTimbre (channel, value01);
}

void CamEngine::polyPressure (int note, float value) noexcept
{
    for (auto& v : voices)
        if (v.isActive() && v.getNote() == note)
            v.setPolyPressure (value);
}

void CamEngine::controller (int cc, float value01)
{
    if (cc == 1)
        modWheel = value01;

    if (cc == 64)
    {
        fxme::VoiceAllocator::Action actions[fxme::VoiceAllocator::maxActions];
        const int n = allocator.sustainPedal (value01 >= 0.5f, actions);
        for (int i = 0; i < n; ++i)
            applyAction (actions[i]);
    }

    if (cc == 120 || cc == 123)
        allNotesOff();

    for (int i = 0; i < numCcSources; ++i)
        if (ccNumbers[(size_t) i].load (std::memory_order_relaxed) == cc)
            ccValues[(size_t) i] = value01;
}

void CamEngine::panic()
{
    for (auto& v : voices)
        v.stop();
    allocator.reset();
    lastNote = -1;
}

void CamEngine::allNotesOff()
{
    fxme::VoiceAllocator::Action actions[fxme::VoiceAllocator::maxActions];
    const int n = allocator.allNotesOff (actions);
    for (int i = 0; i < n; ++i)
        applyAction (actions[i]);
}

//==============================================================================
void CamEngine::updateGlobalModulators()
{
    // Per-voice sources feeding a global modulator come from the newest voice.
    const int newest = allocator.newestVoice();
    const float* sources = (newest >= 0 && voices[(size_t) newest].isActive())
                               ? voices[(size_t) newest].getSourceValues() : state.globalSources;

    const double sr = state.sampleRate;
    for (int m = 0; m < numModulators; ++m)
    {
        if (! state.modIsGlobal[m])
            continue;
        if (! state.modUsed[m])
        {
            state.globalSources[srcModFirst + m] = 0.0f;
            continue;
        }

        const float* mv = state.modValue[m];
        float off[numModFields] {};
        const auto& rl = state.modRoutes[(size_t) m];
        for (int i = 0; i < rl.size; ++i)
        {
            const auto& r = rl.items[(size_t) i];
            float v = sources[r.source] * r.depth;
            if (r.via > 0)
                v *= sources[r.via];
            off[r.destination - modDest (m, 0)] += v;
        }
        auto value = [&] (int f)
        {
            return isZero (off[f]) ? mv[f] : modSpecs[f].fromNorm (state.modNorm[m][f] + off[f]);
        };

        float out = 0.0f;
        if ((int) mv[mfType] == mtLfo)
        {
            fxme::ModulationLfo::Parameters p;
            p.shape = (int) mv[mfShape];
            p.rateHz = value (mfRate);
            p.synced = mv[mfSync] > 0.5f;
            p.syncBeats = fxme::Lfo::syncDivisionBeats ((int) mv[mfDivision]);
            p.startPhase = value (mfPhase);
            p.bipolar = mv[mfBipolar] > 0.5f;
            auto& lfo = globalLfos[(size_t) m];
            lfo.setBpm (state.bpm);
            lfo.setParameters (p);
            if (state.playing)
            {
                // At the end of the control span, where the per-voice values
                // land too (destinations ramp towards them over the span).
                lfo.syncToPpq (ppqNow + (double) controlBlock * beatsPerSample());
                out = lfo.output();
            }
            else
                out = lfo.advance (controlBlock);
        }
        else
        {
            const double beats = mv[mfDurationMode] > 0.5f ? (double) mv[mfBeats]
                                                           : (double) mv[mfDuration] * state.bpm / 60.0;
            const double speed = (double) value (mfSpeed);
            // Time on the host's timeline (from the song's start while it
            // plays, free-running otherwise), in curve lengths; the player
            // turns it into a position as if a note had been held that long:
            // the start once, then the sustain region (looped, back and
            // forth, or held), or the whole curve repeated without one.
            double& elapsed = globalCurveElapsed[(size_t) m];
            if (state.playing)
                elapsed = (ppqNow + (double) controlBlock * beatsPerSample()) / std::max (0.01, beats) * speed;
            else
                elapsed += (double) controlBlock / sr * state.bpm / 60.0 / std::max (0.01, beats) * speed;
            out = globalCurves[(size_t) m].setElapsed (state.curves[(size_t) m], elapsed);
            if (mv[mfBipolar] > 0.5f)
                out = 2.0f * out - 1.0f;
        }

        state.globalSources[srcModFirst + m] = out * value (mfLevel);
    }
}

void CamEngine::controlUpdate()
{
    pitchBendSmoothed += (pitchBendTarget - pitchBendSmoothed) * 0.35f;

    auto& g = state.globalSources;
    g[srcPitchBend] = pitchBendSmoothed;
    g[srcModWheel] = modWheel;
    g[srcAftertouch] = aftertouch;
    g[srcMpeTimbre] = 0.5f;                     // per voice; at rest outside a note
    for (int i = 0; i < numCcSources; ++i)
        g[srcCcFirst + i] = ccValues[(size_t) i];

    updateGlobalModulators();

    for (auto& v : voices)
        if (v.isActive())
            v.control();

    ppqNow += (double) controlBlock * beatsPerSample();
}

//==============================================================================
void CamEngine::render (const Buses& buses, int offset, int n)
{
    int newest = -1;

    while (n > 0)
    {
        if (samplesToControl <= 0)
        {
            controlUpdate();
            samplesToControl = controlBlock;
        }

        const int k = std::min (n, samplesToControl);

        newest = allocator.newestVoice();
        if (newest >= 0 && ! voices[(size_t) newest].isActive())
            newest = -1;

        const bool canDisplay = offset + k <= maxBlockSize;
        float* disp[numCams];
        for (int c = 0; c < numCams; ++c)
            disp[c] = scopeScratch[c].data();

        CamVoice::Buses vb;
        vb.dry[0] = buses.dry[0];
        vb.dry[1] = buses.dry[1];
        for (int a = 0; a < numAux; ++a)
        {
            vb.aux[a][0] = buses.aux[a][0];
            vb.aux[a][1] = buses.aux[a][1];
        }

        for (int v = 0; v < maxVoices; ++v)
            if (voices[(size_t) v].isActive())
                voices[(size_t) v].render (vb, offset, k, (v == newest && canDisplay) ? disp : nullptr);

        if (canDisplay)
            for (int c = 0; c < numCams; ++c)
            {
                const float* x = newest >= 0 ? scopeScratch[c].data() + offset : silence.data();
                display.scopes[(size_t) c].push (x, x, k);
            }

        // Free the voices that have fallen silent.
        for (int v = 0; v < maxVoices; ++v)
        {
            auto& voice = voices[(size_t) v];
            if (voice.isActive() && voice.hasFinished())
            {
                voice.stop();
                allocator.voiceStopped (v);
            }
        }

        offset += k;
        n -= k;
        samplesToControl -= k;
    }

    if (newest < 0)
    {
        newest = allocator.newestVoice();
        if (newest >= 0 && ! voices[(size_t) newest].isActive())
            newest = -1;
    }
    computeGlobalOffsets (newest);
    publishDisplay (newest);
}

void CamEngine::computeGlobalOffsets (int newest)
{
    for (int g : touchedGlobals)
    {
        globalOffsets[(size_t) g] = 0.0f;
        globalTouched[(size_t) g] = 0;
    }
    touchedGlobals.clear();

    if (state.globalRoutes.size == 0)
        return;

    const float* sources = newest >= 0 ? voices[(size_t) newest].getSourceValues() : state.globalSources;
    for (int i = 0; i < state.globalRoutes.size; ++i)
    {
        const auto& r = state.globalRoutes.items[(size_t) i];
        const int g = r.destination - globalDestBase;
        float v = sources[r.source] * r.depth;
        if (r.via > 0)
            v *= sources[r.via];
        globalOffsets[(size_t) g] += v;
        if (! globalTouched[(size_t) g])
        {
            globalTouched[(size_t) g] = 1;
            touchedGlobals.push_back (g);   // capacity reserved for maxRoutes
        }
    }
}

void CamEngine::publishDisplay (int newest)
{
    int count = 0;
    for (const auto& v : voices)
        count += v.isActive() ? 1 : 0;
    display.voicesActive.store (count, std::memory_order_relaxed);
    display.polyphony.store (allocator.getPolyphony(), std::memory_order_relaxed);
    display.sustainDown.store (allocator.isSustainDown(), std::memory_order_relaxed);

    display.newestVoice.store (newest, std::memory_order_relaxed);
    for (int m = 0; m < numModulators; ++m)
    {
        display.modUsed[(size_t) m].store (state.modUsed[m], std::memory_order_relaxed);
        float phase = -1.0f;
        int stage = 0;
        if (state.modUsed[m])
        {
            if (state.modIsGlobal[m] && (int) state.modValue[m][mfType] == mtLfo)
                phase = (float) globalLfos[(size_t) m].getPhase();
            else if (! state.modIsGlobal[m] && newest >= 0)
                voices[(size_t) newest].getModulatorProgress (m, phase, stage);
        }
        display.modPhase[(size_t) m].store (phase, std::memory_order_relaxed);
        display.modStage[(size_t) m].store (stage, std::memory_order_relaxed);
    }

    for (int vi = 0; vi < maxVoices; ++vi)
    {
        const auto& v = voices[(size_t) vi];
        for (int c = 0; c < numCams; ++c)
        {
            auto& out = display.ranges[(size_t) vi][(size_t) c];
            double start, cycle, overlap, phase;
            if (v.isActive() && state.camNeeded[c] && v.getCamRange (c, start, cycle, overlap, phase))
            {
                out.start.store ((float) start, std::memory_order_relaxed);
                out.cycle.store ((float) cycle, std::memory_order_relaxed);
                out.overlap.store ((float) overlap, std::memory_order_relaxed);
                out.phase.store ((float) phase, std::memory_order_relaxed);
            }
            else
                out.phase.store (-1.0f, std::memory_order_relaxed);
        }
    }

    if (newest >= 0)
    {
        const auto& v = voices[(size_t) newest];
        for (int c = 0; c < numCams; ++c)
        {
            display.active[(size_t) c].store (state.camNeeded[c], std::memory_order_relaxed);
            for (int f = 0; f < numCamFields; ++f)
                display.camValue[(size_t) c][(size_t) f].store (camSpecs[f].toNorm (v.getCamValue (c, f)),
                                                                std::memory_order_relaxed);
        }
        const float* s = v.getSourceValues();
        for (int i = 0; i < numSources; ++i)
            display.source[(size_t) i].store (s[i], std::memory_order_relaxed);
    }
    else
    {
        for (int c = 0; c < numCams; ++c)
        {
            display.active[(size_t) c].store (false, std::memory_order_relaxed);
            for (int f = 0; f < numCamFields; ++f)
                display.camValue[(size_t) c][(size_t) f].store (state.camNorm[c][f], std::memory_order_relaxed);
        }
        for (int i = 0; i < numSources; ++i)
            display.source[(size_t) i].store (state.globalSources[i], std::memory_order_relaxed);
    }

    for (int m = 0; m < numModulators; ++m)
    {
        auto& row = display.curvePos[(size_t) m];
        if (state.modIsGlobal[m] && state.modUsed[m] && (int) state.modValue[m][mfType] == mtCurve)
        {
            row[0].store ((float) globalCurves[(size_t) m].getPosition(), std::memory_order_relaxed);
            for (int v = 1; v < maxVoices; ++v)
                row[(size_t) v].store (-1.0f, std::memory_order_relaxed);
        }
        else
            for (int v = 0; v < maxVoices; ++v)
                row[(size_t) v].store (voices[(size_t) v].getCurvePosition (m), std::memory_order_relaxed);
    }
}

} // namespace cam
