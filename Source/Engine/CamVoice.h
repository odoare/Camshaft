/*
  ------------------------------------------------------------------------------
    CamVoice.h

    A cam that cannot be heard in this voice (its amp envelope finished, or
    its volume off with no send that could carry it) and modulates no other
    cam is not rendered: its oscillator, filters and gains stop until it can
    be heard again.

    One note of Camshaft: the four cams (each a wavetable oscillator with up
    to four cylinders, two filters, its amp envelope, its gain, pan and
    sends), their cross-modulation, and the voice's own modulators.

    Per control block (cam::controlBlock samples) control() evaluates the
    voice's modulators and the matrix and turns the result into oscillator
    increments, filter settings and gain ramps; render() then runs the
    samples, ramping every gain linearly over the block. It renders one cam
    at a time over the whole span (in the timing belt's order, so a cam's
    output is complete before the cams it modulates read it), one cylinder
    at a time inside it: the inner loops stay short and keep their state in
    registers, and are compiled per interpolation and per mono / stereo
    source.

    The oscillator reads the cam's range straight from the source pyramid
    (fxme::RangeLoop over fxme::MipmappedBuffer): start, cycle length and
    overlap are smoothed and ramped per sample, so moving a range is a
    continuous scan, and the pyramid level follows the read speed (cycle
    length x frequency), blended between octaves, so reading stays
    band-limited at any width and pitch.

    Signal order per cam: oscillator (FM inside the read) -> ring / AM ->
    vocoder -> filters -> amp envelope -> volume -> pan. The send taps are pre-filter
    (oscillator x envelope), post-filter (x envelope) or post-gain; every tap
    is panned like the dry signal.

    JUCE-free. Realtime safe once prepared.

    Author: Olivier Doaré, github.com/odoare
    Licenced under the GNU LGPL Version 3.0
    SPDX-License-Identifier: LGPL-3.0-or-later
  ------------------------------------------------------------------------------
*/

#pragma once

#include "EngineState.h"
#include <FxmeTools/dsp/MultiModeFilter.h>
#include <FxmeTools/dsp/Vocoder.h>
#include <FxmeTools/synth/CurveAdsr.h>
#include <FxmeTools/synth/ModulationLfo.h>
#include <FxmeTools/util/Random.h>

namespace cam
{

/** What a note brings with it under MPE: its channel and that channel's
    expression when the note starts. The default is a note without MPE. */
struct NoteExpression
{
    int channel = 0;            // 0-based MIDI channel; 0 without MPE
    float bend = 0.0f;          // semitones: the channel's own bend
    float pressure = 0.0f;      // 0..1, the poly aftertouch source
    float timbre = 0.5f;        // 0..1, CC 74
};

class CamVoice
{
public:
    /** Output buses: dry L/R, aux 1 L/R, aux 2 L/R (accumulated into). */
    struct Buses
    {
        float* dry[2];
        float* aux[numAux][2];
    };

    void prepare (const EngineState& state, int voiceIndex);

    //==========================================================================
    // Note control (from the engine's allocator actions)

    /** Fresh start. `glideFrom` is the pitch to glide from (negative: none). */
    void start (int note, float velocity, float glideFrom, const NoteExpression& expression = {});

    /** Same voice, new note: envelopes and per-voice modulators restart from
        where they are (mono), or only the pitch moves (legato glide). */
    void retrigger (int note, float velocity, bool glide);
    void moveTo (int note);                       // legato: pitch only

    void release (float releaseVelocity);

    /** Fades out over a few milliseconds, then starts the pending note. */
    void steal (int note, float velocity, float glideFrom, const NoteExpression& expression = {});

    void setPolyPressure (float pressure) noexcept { polyPressure = pressure; }

    /** MPE: channel `channel`'s expression moved. The voice follows it if
        it plays on that channel, or starts with it if it is about to (a
        steal's pending note). The bend is smoothed per voice. */
    void channelBend (int channel, float semitones) noexcept;
    void channelPressure (int channel, float pressure) noexcept;
    void channelTimbre (int channel, float timbre) noexcept;

    bool isActive() const noexcept { return active; }
    int getNote() const noexcept { return note; }
    int getChannel() const noexcept { return channel; }
    float getPitch() const noexcept { return pitch; }

    /** True once silent: every amp envelope done, no curve release playing,
        no fade in progress. The engine then frees the voice. */
    bool hasFinished() const noexcept;

    /** Silences the voice at once (the engine frees it). */
    void stop() noexcept { active = false; }

    //==========================================================================
    /** Modulation and derived settings for the next control block. */
    void control();

    /** Renders `n` samples (at most controlBlock) into the buses at
        `offset`. `display`, when not null, receives this voice's per-cam
        signal for the scopes. */
    void render (const Buses& out, int offset, int n, float* const* display);

    //==========================================================================
    // For the displays (read by the engine for the newest voice).
    const float* getSourceValues() const noexcept { return src; }
    float getCamValue (int c, int field) const noexcept { return cams[c].cur[field]; }
    /** The range cam c reads now, in source samples, and its first
        cylinder's phase in the cycle; false when it reads none. */
    bool getCamRange (int c, double& start, double& cycle, double& overlap, double& phase) const noexcept;
    float getCurvePosition (int m) const noexcept;
    /** Modulator m's progress: an LFO's phase, or an envelope's stage
        (CurveAdsr::State as an int) and position in it; phase -1 when it
        is neither or not running. */
    void getModulatorProgress (int m, float& phase, int& stage) const noexcept;

private:
    struct Cam
    {
        fxme::CurveAdsr env;
        float cur[numCamFields] {};

        // The range read, in source samples: smoothed targets, and the
        // values ramped per sample towards them over each control block.
        double start = 0.0, cycle = 2048.0, overlap = 0.0;
        double startStep = 0.0, cycleStep = 0.0, overlapStep = 0.0;
        double smoothStart = 0.0, smoothCycle = 2048.0, smoothOverlap = 0.0;
        bool rangeValid = false, equalPower = true;
        const EngineSource* sourceSeen = nullptr;

        // Cylinders.
        int cylinders = 1;
        double phase[maxCylinders] {};
        double inc[maxCylinders] {}, incStep[maxCylinders] {};
        float level[maxCylinders] {}, levelStep[maxCylinders] {};   // pyramid level, fractional
        float dcX[2] {}, dcY[2] {};                                  // DC blocker state
        float cylGainL[maxCylinders] {}, cylGainR[maxCylinders] {};
        float unisonNorm = 1.0f;

        // The vocoder belts into this cam (one modulator per other cam).
        // Not vocoding: its state is stale, cleared when it starts again.
        fxme::Vocoder vocoder;
        bool vocoding = false;

        fxme::MultiModeFilter filters[2][2];       // [filter][channel]
        bool filterOn[2] {};
        bool parallel = false;
        float balanceA = 1.0f, balanceB = 0.0f;

        // Ramped gains: value, step per sample.
        float gain = 0.0f, gainStep = 0.0f;
        float panL = 1.0f, panLStep = 0.0f, panR = 1.0f, panRStep = 0.0f;
        float send[numAux] {}, sendStep[numAux] {};
        int tap[numAux] {};
        bool dryMuted = false;
        float lift[numCams] {}, liftStep[numCams] {};

        bool silent = false;                // nothing of it can be heard this span (volume off, no send): not rendered unless it feeds another cam
        float out0 = 0.0f;                  // first cylinder's last output, for self FM
        float outBuf[controlBlock] {};      // first cylinder's output over the span, for the cams it modulates
        // First cylinder's cycle starts over the span, for the cams it syncs:
        // at sample i, how long ago (in samples, 0 to 1) its cycle began, or
        // -1. A start between the span's last sample and the next span's
        // first is carried over.
        float syncBuf[controlBlock] {};
        float syncCarry = -1.0f;
        float velocityGain = 1.0f;
    };

    void startModulators (bool retrig);
    void updateModulators();
    void applyCamModulation();
    void updateCam (int c, bool snap);
    void updateRange (int c, bool snap);
    void renderSpan (const Buses& out, int offset, int n, float* const* display, const float* steal);
    void renderCam (int c, const Buses& out, int offset, int n, float* const* display, const float* steal);
    void applyVocoder (Cam& k, int c, float* left, float* right, int n, bool stereo);
    float soundingPitch (int c) const noexcept;
    void skipCam (Cam& k, int c, int offset, int n, float* const* display);
    template <int Interpolation, bool Stereo>
    void renderCylinders (Cam& k, int n, float* fm, const float* selfLift, const float* sync,
                          const float* openingOffset, float* left, float* right);

    const EngineState* state = nullptr;
    int index = 0;

    bool active = false, gated = false;
    int note = 60;
    float velocity = 0.0f, releaseVelocity = 0.0f, polyPressure = 0.0f, randomValue = 0.0f;

    // MPE: the note's channel, its own bend (smoothed towards the target
    // once per control block) and its timbre.
    int channel = 0;
    float mpeBend = 0.0f, mpeBendTarget = 0.0f, mpeBendCoeff = 1.0f, mpeTimbre = 0.5f;

    // Glide.
    float pitch = 60.0f, glideFrom = 60.0f, glideTo = 60.0f, glidePos = 1.0f;

    // Stealing.
    bool stealing = false;
    float stealLevel = 1.0f, stealStep = 0.0f;
    int pendingNote = 60;
    float pendingVelocity = 0.0f, pendingGlideFrom = -1.0f;
    NoteExpression pendingExpression;

    bool snapNext = true;            // first control block after a start: no ramps

    // Modulators.
    fxme::ModulationLfo lfos[numModulators];
    fxme::CurveAdsr adsrs[numModulators];
    fxme::CurvePlayer curves[numModulators];
    float src[numSources] {};

    Cam cams[numCams];
    fxme::Random random;
};

} // namespace cam
