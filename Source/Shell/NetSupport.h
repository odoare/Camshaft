/*
  ------------------------------------------------------------------------------
    NetSupport.h

    Camshaft under FxmeNet (FxmeTools doc/fxmenet-howto.md). FxmeNet runs the
    plugin twice: a "source" on a server, which plays, and a "mirror" in the
    DAW, which shows the editor and is never given audio. The parameters
    travel by themselves; this class carries the rest.

    Source to mirror, as telemetry: everything the editor reads from the
    processor that is not a parameter.
      - the master section: the output meters and peak, the limiter's
        reduction, the Turbos' levels, the DSP load, the transport light,
        the spectrum, the vectorscope's tap;
      - the engine's Display (every voice's ranges, the modulated values of
        the knobs, the modulators' phases, the voice counts...), as one block;
      - the four cams' oscilloscopes;
      - each effect's own displays, in each slot (the compressor's gain
        reduction, the equaliser's analyser, the delay's read-outs, the LFO
        phases), registered by EffectFactory;
      - what MIDI learn learned: the audio, where the CC arrives, is on the
        server.

    Mirror to source, as events: the hazard button, and arming and cancelling
    MIDI learn (the next CC is the server's, not the mirror's).

    Mirror to source, as state: what the editor edits outside the parameters
    (the structure: routes, belt, curves, CC sources, MIDI learn map, locks;
    the audio the cams read and its options; an effect's own IR; the MPE
    switch). Several of these are edited by dragging, and a state carries the
    embedded audio, which can weigh megabytes: the mirror looks at what
    changed, waits for 300 ms of quiet, and tells FxmeNet only if the state
    differs from the one it last reported or received.

    In a normal run (not a mirror) none of this does anything: no listener, no
    timer, events and notifications are dropped.

    Author: Olivier Doaré, github.com/odoare
    Dual-licensed, mirroring the JUCE framework it depends on: under the GNU
    AGPL Version 3.0, or under commercial terms available from the author.
    SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-FXME-Commercial
  ------------------------------------------------------------------------------
*/

#pragma once

#include <JuceHeader.h>
#include <FxmeTools/net/NetBridge.h>

class CamshaftAudioProcessor;

namespace camshaft
{

class NetSupport : private juce::ChangeListener,
                   private juce::Timer
{
public:
    explicit NetSupport (CamshaftAudioProcessor& owner);
    ~NetSupport() override;

    /** What AudioProcessor::getVST3ClientExtensions() returns: how FxmeNet finds the bridge. */
    juce::VST3ClientExtensions* getVST3ClientExtensions() noexcept   { return &net; }

    /** True in the DAW's copy under FxmeNet. */
    bool isMirror() const noexcept                                   { return net.isMirror(); }

    /** In a mirror: what the server last sent under `name` (an addScalar channel). */
    float scalar (const char* name) const noexcept                   { return net.telemetry().scalar (name); }

    /** At the end of prepareToPlay(): FxmeNet has set the role. */
    void prepareToPlay();

    /** A state was just applied (setStateInformation): it is not an edit to report. */
    void stateReplaced();

    /** Something outside the parameters may have changed. In a mirror, reports it
        once 300 ms have passed without another call, if the state differs from the one
        last reported or received. Message thread. */
    void stateMayHaveChanged();

    // Events, mirror to source. Each returns false (and does nothing) when this is not a mirror.
    bool postPanic();
    bool postLearnStart (const juce::String& paramID);
    bool postLearnCancel();

private:
    void changeListenerCallback (juce::ChangeBroadcaster*) override;
    void timerCallback() override;

    void handleEvent (const std::uint8_t* data, std::size_t size);
    bool post (const std::vector<std::uint8_t>& event);
    juce::uint64 stateSignature() const;
    void registerEffects();

    CamshaftAudioProcessor& processor;

    // What MIDI learn learned, on the server: a counter, and the last pair.
    // Never moves in a mirror by itself: its values arrive as telemetry.
    std::atomic<float> learnCount { 0.0f }, learnCc { 0.0f }, learnParam { 0.0f };
    std::atomic<float> alive { 0.0f };       // 1 on the server: a mirror sees its first frame by it
    float seenLearnCount = 0.0f;
    bool learnBaselined = false;

    bool mirrorActive = false;               // the listeners and the timer are installed
    bool changePending = false;
    juce::uint32 changeDueAt = 0;
    juce::uint64 lastSignature = 0;          // of the state last reported or received

    fxme::net::NetBridge net;                // after what it registers
};

} // namespace camshaft
