/*
  ------------------------------------------------------------------------------
    EngineTest.cpp

    The JUCE-free engine on its own (links FxmeCore only): a chord on the
    built-in source with an LFO on cam 1's opening and FM from cam 2, then a
    full-load run (24 voices, 4 cams, 4 cylinders, both filters). Checks the
    output is finite and not silent, that voices are freed after their
    release, and prints the CPU time per second of audio.

        cmake --build build --target CamshaftEngineTest
        ./build/CamshaftEngineTest

    Author: Olivier Doaré, github.com/odoare
    Licenced under the GNU LGPL Version 3.0
    SPDX-License-Identifier: LGPL-3.0-or-later
  ------------------------------------------------------------------------------
*/

#include "CamEngine.h"
#include "DemoSource.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

using namespace cam;

static int failures = 0;
static void check (bool ok, const char* what)
{
    std::printf ("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (! ok)
        ++failures;
}

namespace
{
    struct Rig
    {
        static constexpr int block = 512;
        CamEngine engine;
        float camVals[numCams][numCamFields];
        float modVals[numModulators][numModFields];
        float depths[maxRoutes] {};
        CamEngine::BlockSettings settings;
        std::vector<float> buf[6];
        CamEngine::Buses buses;

        Rig()
        {
            engine.setNumGlobalDests (4);
            engine.prepare (48000.0, block);
            engine.setSource (EngineSource::make (makeDemoSource()));
            for (int c = 0; c < numCams; ++c)
                for (int f = 0; f < numCamFields; ++f)
                    camVals[c][f] = camSpecs[f].def;
            for (int c = 1; c < numCams; ++c)
                camVals[c][cfAudible] = 0.0f;
            for (int m = 0; m < numModulators; ++m)
                for (int f = 0; f < numModFields; ++f)
                    modVals[m][f] = modSpecs[f].def;
            for (int c = 0; c < numCams; ++c) settings.camValues[c] = camVals[c];
            for (int m = 0; m < numModulators; ++m) settings.modValues[m] = modVals[m];
            settings.routeDepths = depths;
            for (auto& b : buf) b.assign (block, 0.0f);
            buses = { { buf[0].data(), buf[1].data() }, { { buf[2].data(), buf[3].data() }, { buf[4].data(), buf[5].data() } } };
        }

        /** One block; returns the peak of the dry left channel, false in
            `finite` on a NaN or an infinity. */
        float run (bool& finite)
        {
            for (auto& b : buf) std::fill (b.begin(), b.end(), 0.0f);
            engine.beginBlock (settings);
            engine.render (buses, 0, block);
            float peak = 0.0f;
            for (int i = 0; i < block; ++i)
            {
                if (! std::isfinite (buf[0][(size_t) i]) || ! std::isfinite (buf[1][(size_t) i])) finite = false;
                peak = std::max (peak, std::abs (buf[0][(size_t) i]));
            }
            return peak;
        }
    };
}

int main()
{
    std::printf ("Camshaft engine\n");
    {
        Rig rig;
        rig.camVals[1][cfAudible] = 1.0f;
        rig.camVals[1][cfOpening] = 0.8f;
        rig.camVals[1][cfCylinders] = 4.0f;
        rig.modVals[0][mfType] = (float) mtLfo;
        rig.depths[0] = 0.3f;
        rig.engine.setRoute (0, srcModFirst, camDest (0, cfOpening), 0);    // LFO 1 -> cam 1 opening
        rig.engine.setXmod (1, 0, 1);                                     // FM cam 2 -> cam 1

        bool finite = true;
        rig.run (finite);
        std::this_thread::sleep_for (std::chrono::milliseconds (100));    // the worker builds the tables

        rig.engine.noteOn (60, 0.8f);
        rig.engine.noteOn (64, 0.8f);
        rig.engine.noteOn (67, 0.8f);
        float peak = 0.0f;
        for (int b = 0; b < 200; ++b)
            peak = std::max (peak, rig.run (finite));
        check (finite, "output is finite");
        check (peak > 0.01f, "a chord sounds");
        check (rig.engine.getDisplay().voicesActive.load() == 3, "three voices playing");

        rig.engine.noteOff (60, 0.0f);
        rig.engine.noteOff (64, 0.0f);
        rig.engine.noteOff (67, 0.0f);
        for (int b = 0; b < 100; ++b)
            rig.run (finite);
        check (rig.engine.getDisplay().voicesActive.load() == 0, "voices freed after their release");
    }

    {
        Rig rig;
        for (int c = 0; c < numCams; ++c)
        {
            rig.camVals[c][cfAudible] = 1.0f;
            rig.camVals[c][cfCylinders] = (float) maxCylinders;
            rig.camVals[c][cfF1On] = 1.0f;
            rig.camVals[c][cfF2On] = 1.0f;
            rig.camVals[c][cfOpening] = 0.2f * (float) c + 0.1f;
        }
        rig.settings.polyphony = maxVoices;
        bool finite = true;
        rig.run (finite);
        std::this_thread::sleep_for (std::chrono::milliseconds (100));
        for (int n = 0; n < maxVoices; ++n)
            rig.engine.noteOn (36 + 2 * n, 0.8f);

        const int blocks = 400;
        const auto t0 = std::chrono::steady_clock::now();
        for (int b = 0; b < blocks; ++b)
            rig.run (finite);
        const double secs = std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count();
        const double audio = blocks * Rig::block / 48000.0;
        check (finite, "full load stays finite");
        check (rig.engine.getDisplay().voicesActive.load() == maxVoices, "every voice playing");
        std::printf ("  full load (%d voices x %d cams x %d cylinders, 2 filters): %.1f %% of one core\n",
                     maxVoices, numCams, maxCylinders, 100.0 * secs / audio);
    }

    {
        // An opening swept across the built-in morph (sine at 0, saws further
        // on): the sound must follow during the sweep, not jump at its end.
        // Positions are given as the range's middle (a 2048-sample range on
        // the 131072-sample built-in source opens half a cycle earlier).
        // Random phase off and brightness summed over 4 blocks: one block is
        // under 2 cycles of the note, its brightness depends on where in the
        // cycle it falls.
        constexpr float half = 1024.0f / 131072.0f;
        constexpr int window = 4;

        // Brightness of the rig's last block: energy of the first difference
        // and energy, accumulated.
        auto accumulate = [] (const Rig& r, double& e, double& d)
        {
            for (int i = 1; i < Rig::block; ++i)
            {
                const double x = r.buf[0][(size_t) i], dx = x - r.buf[0][(size_t) i - 1];
                e += x * x;
                d += dx * dx;
            }
        };

        Rig rig;
        rig.camVals[0][cfRandomPhase] = 0.0f;
        rig.camVals[0][cfOpening] = 0.02f - half;
        bool finite = true;
        rig.run (finite);
        rig.engine.noteOn (48, 0.8f);

        const int blocks = 200;                   // about 2 s, swept 0.02 -> 0.5
        std::vector<double> energy, diff;
        for (int b = 0; b < blocks; ++b)
        {
            rig.camVals[0][cfOpening] = 0.02f + 0.48f * (float) b / (float) blocks - half;
            rig.run (finite);
            double e = 0.0, d = 0.0;
            accumulate (rig, e, d);
            energy.push_back (e);
            diff.push_back (d);
        }
        // The sweep's brightness over the window ending at block `last`.
        auto swept = [&] (int last)
        {
            double e = 0.0, d = 0.0;
            for (int b = last - window + 1; b <= last; ++b)
            {
                e += energy[(size_t) b];
                d += diff[(size_t) b];
            }
            return e > 1.0e-12 ? d / e : 0.0;
        };
        // The same note held still at a given position, for reference.
        auto staticBrightness = [&] (float centre)
        {
            Rig still;
            still.camVals[0][cfRandomPhase] = 0.0f;
            still.camVals[0][cfOpening] = centre - half;
            bool ok = true;
            still.run (ok);
            still.engine.noteOn (48, 0.8f);
            double e = 0.0, d = 0.0;
            for (int b = 0; b < 40; ++b)
            {
                still.run (ok);
                if (b >= 40 - window)
                    accumulate (still, e, d);
            }
            return e > 1.0e-12 ? d / e : 0.0;
        };

        // The reference is where the sweep was in the middle of the window,
        // a little earlier still since the range follows its parameter a few
        // milliseconds late. The middle is checked in the saw region (0.25
        // to 0.375), away from the morph's boundaries where the timbre
        // changes abruptly.
        const int at = 122;                       // the sweep at about 0.31
        const double start = swept (12);
        const double middle = swept (at);
        const double refMiddle = staticBrightness (0.02f + 0.48f * ((float) at - 0.5f * window - 0.5f) / (float) blocks);
        const double refStart = staticBrightness (0.02f);
        check (finite, "sweep stays finite");
        check (middle > 3.0 * start, "the timbre changes during the sweep");
        // Not equal: a moving range is a scan, its speed adds to the read
        // speed (here about 0.6 of the 5.6 source samples read per output
        // sample, +11 % in frequency, +23 % in this brightness measure).
        check (std::abs (middle - refMiddle) < 0.35 * refMiddle,
               "mid-sweep, it sounds like a held note at that opening");
        std::printf ("  brightness: start %.4f (held %.4f), middle %.4f (held %.4f)\n", start, refStart, middle, refMiddle);
    }

    {
        // A global LFO locked to a playing host, with host blocks that do not
        // line up with the control blocks (441 samples): its value must match
        // the host position at the end of each control span, every block.
        Rig rig;
        rig.modVals[0][mfType] = (float) mtLfo;
        rig.depths[0] = 0.01f;
        rig.engine.setRoute (0, srcModFirst, camDest (0, cfFine), 0);     // in use, so computed
        rig.modVals[0][mfMode] = 1.0f;        // global
        rig.modVals[0][mfSync] = 1.0f;
        rig.modVals[0][mfDivision] = 5.0f;    // 1/4: one cycle per beat
        rig.settings.bpm = 120.0;
        rig.settings.playing = true;

        const int hostBlock = 441;
        const double beatsPerSample = 120.0 / 60.0 / 48000.0;
        double worst = 0.0;
        long long t = 0;
        bool finite = true;
        for (int b = 0; b < 300; ++b)
        {
            rig.settings.ppq = (double) t * beatsPerSample;
            for (auto& buf : rig.buf) std::fill (buf.begin(), buf.end(), 0.0f);
            rig.engine.beginBlock (rig.settings);
            rig.engine.render (rig.buses, 0, hostBlock);
            t += hostBlock;

            // The last control update in this block started at a multiple of
            // controlBlock; its value is the phase at the end of its span.
            const long long lastStart = ((t - 1) / controlBlock) * controlBlock;
            const double ppqEnd = (double) (lastStart + controlBlock) * beatsPerSample;
            const double expected = std::sin (6.283185307179586 * ppqEnd);
            const double got = rig.engine.getDisplay().source[(size_t) srcModFirst].load();
            worst = std::max (worst, std::abs (got - expected));
            finite = finite && std::isfinite (got);
        }
        check (finite, "host-locked LFO finite");
        check (worst < 1.0e-3, "host-locked LFO follows the host position across odd block sizes");
        std::printf ("  host-locked LFO, worst phase error as output: %.2e\n", worst);
    }

    {
        // The value published for the modulator meters: a 2 Hz per-voice sine
        // LFO under a held note must move continuously, block after block,
        // by no more than its slope allows.
        Rig rig;
        rig.modVals[0][mfType] = (float) mtLfo;
        rig.modVals[0][mfRate] = 2.0f;
        rig.depths[0] = 0.01f;
        rig.engine.setRoute (0, srcModFirst, camDest (0, cfFine), 0);
        bool finite = true;
        rig.run (finite);
        rig.engine.noteOn (60, 0.8f);
        double maxStep = 0.0, prev = 0.0;
        for (int b = 0; b < 200; ++b)
        {
            rig.run (finite);
            const double v = rig.engine.getDisplay().source[(size_t) srcModFirst].load();
            if (b > 0)
                maxStep = std::max (maxStep, std::abs (v - prev));
            prev = v;
        }
        // Slope of sin (2 pi 2 t) is at most 4 pi per second; one block is
        // 512 / 48000 s; allow one control block of slack.
        const double allowed = 4.0 * 3.14159265 * (512.0 + 32.0) / 48000.0;
        check (maxStep <= allowed, "per-voice LFO value moves continuously");
        std::printf ("  LFO meter value: largest step per block %.4f (allowed %.4f)\n", maxStep, allowed);
    }

    {
        // The range opens at its opening and runs for its duration, cut short
        // at the end of the recording; the display shows what is read.
        Rig rig;
        const double n = (double) makeDemoSource()->numSamples;
        rig.camVals[0][cfOpening] = 0.25f;
        rig.camVals[0][cfDuration] = 4096.0f;
        rig.camVals[0][cfOverlap] = 0.0f;
        bool finite = true;
        rig.run (finite);
        rig.engine.noteOn (60, 0.8f);
        rig.run (finite);
        const auto& d = rig.engine.getDisplay();
        const int v = d.newestVoice.load();
        const auto& r = d.ranges[(size_t) std::max (0, v)][0];
        check (v >= 0 && std::abs (r.start.load() - 0.25 * n) < 1.0 && std::abs (r.cycle.load() - 4096.0) < 1.0,
               "range opens at its opening and lasts its duration");
        check (r.phase.load() >= 0.0f && d.ranges[(size_t) std::max (0, v)][1].phase.load() < 0.0f,
               "live range shown for the cams that play only");

        rig.camVals[0][cfOpening] = 0.99f;
        for (int b = 0; b < 20; ++b)
            rig.run (finite);
        check (std::abs (r.start.load() - 0.99 * n) < 1.0 && std::abs (r.cycle.load() - 0.01 * n) < 1.0,
               "near the end, the duration is cut short (the opening stays)");

        double start = 0.0, length = 0.0;
        camRange (1.0f, 4096.0f, n, start, length);
        check (std::abs (start - (n - 16.0)) < 1.0e-9 && std::abs (length - 16.0) < 1.0e-9, "range never shorter than 16 samples");
    }

    {
        // Modulators that feed nothing are not computed (value 0); one that
        // feeds a used one is; an "Off" one never is.
        Rig rig;
        rig.modVals[0][mfType] = (float) mtLfo;
        rig.modVals[1][mfType] = (float) mtLfo;
        rig.modVals[2][mfType] = (float) mtOff;
        rig.modVals[0][mfPhase] = 0.25f;       // starts at its peak
        bool finite = true;
        rig.run (finite);
        rig.engine.noteOn (60, 0.8f);
        rig.run (finite);
        const auto& d = rig.engine.getDisplay();
        check (! d.modUsed[0].load() && isZero (d.source[(size_t) srcModFirst].load()), "an unconnected LFO is not computed");

        rig.depths[0] = 0.1f;
        rig.engine.setRoute (0, srcModFirst, camDest (0, cfFine), 0);              // LFO 1 -> cam 1 fine
        rig.depths[1] = 0.1f;
        rig.engine.setRoute (1, srcModFirst + 1, modDest (0, mfRate), 0);          // LFO 2 -> LFO 1 rate
        rig.depths[2] = 0.1f;
        rig.engine.setRoute (2, srcModFirst + 2, camDest (0, cfPan), 0);           // Off 3 -> cam 1 pan
        rig.run (finite);
        check (d.modUsed[0].load() && std::abs (d.source[(size_t) srcModFirst].load()) > 0.1f, "a connected LFO runs");
        check (d.modUsed[1].load(), "an LFO modulating a used one runs");
        check (! d.modUsed[2].load() && isZero (d.source[(size_t) srcModFirst + 2].load()), "an Off modulator never runs");
    }

    {
        // A curve stuck to the host's timeline plays its start once, then
        // keeps to its sustain loop (no note-off on a timeline), instead of
        // repeating the whole curve.
        Rig rig;
        fxme::CurveShape shape;
        shape.numPoints = 4;
        shape.x = { 0.0f, 0.25f, 0.5f, 1.0f };
        shape.y = { 0.0f, 1.0f, 0.5f, 0.0f };
        shape.sustainEnabled = true;
        shape.sustainStart = 1;
        shape.sustainEnd = 2;
        shape.sustainLoop = true;
        shape.sanitise();
        rig.engine.curve (0).write (shape);
        rig.modVals[0][mfType] = (float) mtCurve;
        rig.modVals[0][mfDawSync] = 1.0f;
        rig.modVals[0][mfDurationMode] = 1.0f;     // in beats
        rig.modVals[0][mfBeats] = 4.0f;
        rig.depths[0] = 0.01f;
        rig.engine.setRoute (0, srcModFirst, camDest (0, cfFine), 0);
        rig.settings.bpm = 120.0;
        rig.settings.playing = true;

        bool finite = true, inLoop = true, startPlayed = false;
        const double beatsPerBlock = 120.0 / 60.0 / 48000.0 * Rig::block;
        for (int b = 0; b < 400; ++b)            // about 17 beats
        {
            rig.settings.ppq = b * beatsPerBlock;
            rig.run (finite);
            const float pos = rig.engine.getDisplay().curvePos[0][0].load();
            if (rig.settings.ppq < 0.8)
                startPlayed = startPlayed || pos < 0.2f;
            if (rig.settings.ppq > 3.0)          // past the sustain end (2 beats)
                inLoop = inLoop && pos >= 0.25f - 1.0e-4f && pos <= 0.5f + 1.0e-4f;
        }
        check (startPlayed && inLoop, "a curve on the host's timeline plays its start, then loops its sustain region");
    }

    {
        // Silent cams are not rendered (their read position stops) unless they
        // modulate another cam or a send can still carry them.
        auto phaseMoves = [] (auto setup)
        {
            Rig rig;
            rig.camVals[1][cfAudible] = 1.0f;
            setup (rig);
            bool finite = true;
            rig.run (finite);
            rig.engine.noteOn (60, 0.8f);
            for (int b = 0; b < 4; ++b)
                rig.run (finite);
            const auto& d = rig.engine.getDisplay();
            const int v = std::max (0, d.newestVoice.load());
            const float before = d.ranges[(size_t) v][1].phase.load();
            rig.run (finite);
            return std::abs (d.ranges[(size_t) v][1].phase.load() - before) > 1.0e-6f;
        };
        check (phaseMoves ([] (Rig&) {}), "a cam that is heard is rendered");
        check (! phaseMoves ([] (Rig& r) { r.camVals[1][cfVolume] = -60.0f; }),
               "a cam with its volume off and no send is not rendered");
        check (phaseMoves ([] (Rig& r) { r.camVals[1][cfVolume] = -60.0f; r.engine.setXmod (1, 0, 1); }),
               "a silent cam that modulates another is rendered");
        check (phaseMoves ([] (Rig& r) { r.camVals[1][cfVolume] = -60.0f; r.camVals[1][cfSend1] = 0.5f; r.camVals[1][cfTap1] = 0.0f; }),
               "a silent cam sending before its volume is rendered");
        check (! phaseMoves ([] (Rig& r) { r.camVals[1][cfVolume] = -60.0f; r.camVals[1][cfSend1] = 0.5f; r.camVals[1][cfTap1] = 2.0f; }),
               "a silent cam sending after its volume is not rendered");

        // Cams release at their own pace: one whose envelope ended stops while
        // the voice goes on.
        Rig rig;
        rig.camVals[1][cfAudible] = 1.0f;
        rig.camVals[1][cfRelease] = 10.0f;       // ms
        rig.camVals[0][cfRelease] = 5000.0f;
        bool finite = true;
        rig.run (finite);
        rig.engine.noteOn (60, 0.8f);
        for (int b = 0; b < 4; ++b)
            rig.run (finite);
        rig.engine.noteOff (60, 0.0f);
        for (int b = 0; b < 10; ++b)
            rig.run (finite);
        const auto& d = rig.engine.getDisplay();
        const int v = std::max (0, d.newestVoice.load());
        const float c0 = d.ranges[(size_t) v][0].phase.load(), c1 = d.ranges[(size_t) v][1].phase.load();
        float peak = rig.run (finite);
        check (d.voicesActive.load() == 1 && std::abs (d.ranges[(size_t) v][1].phase.load() - c1) < 1.0e-6f
                   && std::abs (d.ranges[(size_t) v][0].phase.load() - c0) > 1.0e-6f && peak > 0.0f,
               "a cam whose envelope ended stops while the voice plays on");
    }

    {
        // The dashboard's sources: notes and steals counted, the pedal shown,
        // and the hazard button silencing everything at once.
        Rig rig;
        rig.settings.polyphony = 2;
        bool finite = true;
        rig.run (finite);
        rig.engine.noteOn (60, 0.8f);
        rig.engine.noteOn (64, 0.8f);
        rig.engine.noteOn (67, 0.8f);                  // steals one
        rig.engine.controller (64, 1.0f);              // sustain pedal down
        rig.run (finite);
        const auto& d = rig.engine.getDisplay();
        check (d.noteOns.load() == 3 && d.steals.load() == 1 && d.sustainDown.load() && d.polyphony.load() == 2,
               "dashboard counters: notes, steals, pedal, polyphony");
        rig.engine.panic();
        const float peak = rig.run (finite);
        check (d.voicesActive.load() == 0 && peak < 1.0e-6f && ! d.sustainDown.load(), "panic silences every voice at once");
    }

    {
        // The shape displays' dots: an LFO's phase, an envelope's stage.
        Rig rig;
        rig.modVals[0][mfType] = (float) mtLfo;
        rig.modVals[1][mfType] = (float) mtAdsr;
        rig.depths[0] = rig.depths[1] = 0.01f;
        rig.engine.setRoute (0, srcModFirst, camDest (0, cfFine), 0);
        rig.engine.setRoute (1, srcModFirst + 1, camDest (0, cfPan), 0);
        bool finite = true;
        rig.run (finite);
        const auto& d = rig.engine.getDisplay();
        const bool idleHidden = d.modPhase[0].load() < 0.0f && d.modPhase[1].load() < 0.0f;
        rig.engine.noteOn (60, 0.8f);
        rig.run (finite);
        check (idleHidden && d.modPhase[0].load() >= 0.0f && d.modPhase[1].load() >= 0.0f
                   && d.modStage[1].load() != (int) fxme::CurveAdsr::State::idle,
               "modulator progress published while a note plays");
    }

    {
        // Sync: cam 1, detuned by an interval no small ratio explains, synced
        // to cam 2 repeats at cam 2's period; unsynced it does not. Opening:
        // the belt changes the sound, and does nothing at zero lift.
        auto render = [] (int type, float lift, std::vector<float>& out)
        {
            Rig rig;
            rig.camVals[0][cfCoarse] = 5.0f;
            rig.camVals[0][cfFine] = 37.0f;
            rig.camVals[0][cfRandomPhase] = 0.0f;
            rig.camVals[0][cfOverlap] = 0.0f;
            rig.camVals[0][cfLift2] = lift;
            rig.camVals[1][cfAudible] = 0.0f;      // drives only
            rig.camVals[1][cfOpening] = 0.3f;
            if (type != 0)
                rig.engine.setXmod (1, 0, type);
            bool finite = true;
            rig.run (finite);
            rig.engine.noteOn (69, 0.8f);         // 440 Hz: a period of 109.09 samples
            out.clear();
            for (int b = 0; b < 30; ++b)
            {
                rig.run (finite);
                if (b >= 10)
                    out.insert (out.end(), rig.buf[0].begin(), rig.buf[0].end());
            }
            return finite;
        };
        auto correlation = [] (const std::vector<float>& x, double lag)
        {
            double xy = 0.0, xx = 0.0, yy = 0.0;
            const int whole = (int) lag;
            const double frac = lag - whole;
            for (size_t i = 0; i + (size_t) whole + 1 < x.size(); ++i)
            {
                const double a = x[i], b = x[i + (size_t) whole] * (1.0 - frac) + x[i + (size_t) whole + 1] * frac;
                xy += a * b; xx += a * a; yy += b * b;
            }
            return xy / std::sqrt (xx * yy + 1.0e-30);
        };
        const double period = 48000.0 / 440.0;
        std::vector<float> free, synced, opened, still;
        const bool ok = render (0, 0.4f, free) && render (xmSync, 0.4f, synced)
                     && render (xmOpening, 0.6f, opened) && render (xmOpening, 0.0f, still);
        const double cFree = correlation (free, period), cSync = correlation (synced, period);
        double diff = 0.0, diffStill = 0.0, energy = 0.0;
        for (size_t i = 0; i < free.size(); ++i)
        {
            diff += (opened[i] - free[i]) * (opened[i] - free[i]);
            diffStill += (still[i] - free[i]) * (still[i] - free[i]);
            energy += free[i] * free[i];
        }
        check (ok, "sync and opening stay finite");
        check (cSync > 0.95 && cFree < 0.8, "a synced cam repeats at its driver's period");
        check (diff > 0.01 * energy && diffStill < 1.0e-8 * energy, "opening modulation moves the sound, not at zero lift");
        std::printf ("  sync: correlation at the driver's period %.3f (unsynced %.3f)\n", cSync, cFree);
    }

    {
        // Vocoder: a bright cam (saws, at the end of the morph) driven by a
        // dark one (the sine at its start) loses its highs; at zero lift it
        // plays as without the belt, later by the vocoder's latency.
        auto render = [] (int type, float lift, float cylinders, std::vector<float>& out)
        {
            Rig rig;
            rig.camVals[0][cfOpening] = 0.9f;
            rig.camVals[0][cfRandomPhase] = 0.0f;
            rig.camVals[0][cfAttack] = 0.0f;
            rig.camVals[0][cfSustain] = 1.0f;
            rig.camVals[0][cfCylinders] = cylinders;
            rig.camVals[0][cfLift2] = lift;
            rig.camVals[0][cfVocFlatten] = 1.0f;
            rig.camVals[1][cfAudible] = 0.0f;
            rig.camVals[1][cfOpening] = 0.0f;
            rig.camVals[1][cfRandomPhase] = 0.0f;
            if (type != 0)
                rig.engine.setXmod (1, 0, type);
            bool finite = true;
            rig.run (finite);
            rig.engine.noteOn (57, 0.8f);
            out.clear();
            for (int b = 0; b < 40; ++b)
            {
                rig.run (finite);
                out.insert (out.end(), rig.buf[0].begin(), rig.buf[0].end());
            }
            rig.engine.noteOff (57, 0.0f);
            for (int b = 0; b < 60; ++b)
                rig.run (finite);
            return finite && rig.engine.getDisplay().voicesActive.load() == 0;
        };
        // Energy of the second difference over the energy, once settled.
        auto brightness = [] (const std::vector<float>& x)
        {
            double e = 0.0, d = 0.0;
            for (size_t i = x.size() / 2; i < x.size(); ++i)
            {
                const double dx = x[i] - 2.0f * x[i - 1] + x[i - 2];
                e += x[i] * x[i];
                d += dx * dx;
            }
            return d / (e + 1.0e-30);
        };
        std::vector<float> plain, vocoded, unison, still;
        const bool ok = render (0, 1.0f, 1.0f, plain) && render (xmVocoder, 1.0f, 1.0f, vocoded)
                     && render (xmVocoder, 1.0f, 4.0f, unison) && render (xmVocoder, 0.0f, 1.0f, still);
        check (ok, "vocoder stays finite, its voice freed after the release");
        check (brightness (vocoded) < 0.1 * brightness (plain) && brightness (unison) < 0.1 * brightness (plain),
               "a dark cam darkens a bright one through the vocoder, unison included");
        std::printf ("  vocoder: brightness %.2g, without %.2g\n", brightness (vocoded), brightness (plain));

        fxme::VocoderEngine reference;
        reference.prepare (48000.0);
        const size_t delay = (size_t) reference.getLatencySamples();
        double difference = 0.0, energy = 0.0;
        for (size_t i = still.size() / 2; i < still.size(); ++i)
        {
            difference += (still[i] - plain[i - delay]) * (still[i] - plain[i - delay]);
            energy += plain[i - delay] * plain[i - delay];
        }
        check (difference < 1.0e-6 * energy, "at zero lift the driven cam is only delayed");

        // Cost: 8 voices with one vocoder belt each, against the same
        // voices without it.
        auto cost = [] (int type)
        {
            Rig rig;
            rig.camVals[0][cfCylinders] = 2.0f;         // stereo carrier
            rig.camVals[1][cfAudible] = 1.0f;
            rig.settings.polyphony = maxVoices;
            if (type != 0)
                rig.engine.setXmod (1, 0, type);
            bool finite = true;
            rig.run (finite);
            for (int n = 0; n < 8; ++n)
                rig.engine.noteOn (48 + 3 * n, 0.8f);
            double best = 1.0e9;
            for (int pass = 0; pass < 5; ++pass)
            {
                const auto t0 = std::chrono::steady_clock::now();
                for (int b = 0; b < 100; ++b)
                    rig.run (finite);
                best = std::min (best, std::chrono::duration<double> (std::chrono::steady_clock::now() - t0).count());
            }
            return 100.0 * best / (100.0 * Rig::block / 48000.0);
        };
        const double without = cost (0), with = cost (xmVocoder);
        std::printf ("  8 voices, one vocoder belt (stereo carrier): %.1f %% of one core, %.1f %% without it\n", with, without);
    }

    {
        // MPE: each member channel's notes follow that channel's bend,
        // pressure and timbre; the master channel's bend moves everything.
        // Pitch is measured as in the sync test: a note an octave up repeats
        // at half the period.
        auto correlation = [] (const std::vector<float>& x, double lag)
        {
            double xy = 0.0, xx = 0.0, yy = 0.0;
            const int whole = (int) lag;
            const double frac = lag - whole;
            for (size_t i = 0; i + (size_t) whole + 1 < x.size(); ++i)
            {
                const double a = x[i], b = x[i + (size_t) whole] * (1.0 - frac) + x[i + (size_t) whole + 1] * frac;
                xy += a * b; xx += a * a; yy += b * b;
            }
            return xy / std::sqrt (xx * yy + 1.0e-30);
        };
        const double halfPeriod = 0.5 * 48000.0 / 220.0;     // note 57 an octave up
        constexpr int octaveUp = 2048;                         // +12 of the default +/-48

        auto makeRig = [] (Rig& rig)
        {
            rig.settings.mpe = true;
            rig.camVals[0][cfRandomPhase] = 0.0f;
            rig.camVals[0][cfOverlap] = 0.0f;
            rig.camVals[0][cfAttack] = 0.0f;
            for (int c = 0; c < numCams; ++c)
                rig.camVals[c][cfRelease] = 5.0f;              // ms: a voice ends with its last cam
            bool finite = true;
            rig.run (finite);
        };
        // Renders `blocks` blocks after `skip`, into `out`.
        auto record = [] (Rig& rig, int skip, int blocks, std::vector<float>& out)
        {
            bool finite = true;
            out.clear();
            for (int b = 0; b < skip + blocks; ++b)
            {
                rig.run (finite);
                if (b >= skip)
                    out.insert (out.end(), rig.buf[0].begin(), rig.buf[0].end());
            }
            return finite;
        };

        std::vector<float> plain, bent, early, master;
        {
            Rig rig;
            makeRig (rig);
            rig.engine.noteOn (57, 0.8f, 1);
            record (rig, 4, 8, plain);
        }
        {
            Rig rig;
            makeRig (rig);
            rig.engine.mpePitchBend (1, octaveUp);           // the bend comes first
            rig.engine.noteOn (57, 0.8f, 1);
            record (rig, 0, 1, early);                        // the note's first block
            record (rig, 4, 8, bent);
        }
        {
            Rig rig;
            makeRig (rig);
            rig.settings.pitchBendRange = 12.0f;
            rig.engine.pitchBend (1.0f);                      // channel 1: every note
            rig.engine.noteOn (57, 0.8f, 3);
            record (rig, 4, 8, master);
        }
        const double cPlain = correlation (plain, halfPeriod), cBent = correlation (bent, halfPeriod);
        const double cEarly = correlation (early, halfPeriod), cMaster = correlation (master, halfPeriod);
        check (cBent > 0.95 && cPlain < 0.8, "a member channel's bend of +12 plays an octave up");
        check (cEarly > 0.95, "a bend sent before the note-on: the note starts there, no slide");
        check (cMaster > 0.95, "the master channel's bend moves member channels' notes");
        std::printf ("  MPE: correlation at the octave's period %.3f bent, %.3f plain\n", cBent, cPlain);

        // Two notes on the same key, on two channels: two voices. Bend one,
        // release the other: what remains is the bent one, an octave up.
        // Then the reverse: the unbent one remains.
        auto twoNotes = [&] (int bendChannel, int releaseChannel, std::vector<float>& out, int& voices)
        {
            Rig rig;
            makeRig (rig);
            rig.engine.noteOn (57, 0.8f, 1);
            rig.engine.noteOn (57, 0.8f, 2);
            bool finite = true;
            rig.run (finite);
            voices = rig.engine.getDisplay().voicesActive.load();
            rig.engine.mpePitchBend (bendChannel, octaveUp);
            rig.engine.noteOff (57, 0.0f, releaseChannel);
            record (rig, 6, 8, out);
            return rig.engine.getDisplay().voicesActive.load();
        };
        std::vector<float> keptBent, keptPlain;
        int voicesA = 0, voicesB = 0;
        const int leftA = twoNotes (2, 1, keptBent, voicesA);
        const int leftB = twoNotes (1, 1, keptPlain, voicesB);
        check (voicesA == 2 && voicesB == 2 && leftA == 1 && leftB == 1,
               "the same key on two channels is two notes; a note-off ends only its own");
        check (correlation (keptBent, halfPeriod) > 0.95 && correlation (keptPlain, halfPeriod) < 0.8,
               "a channel's bend moves only that channel's notes");

        // Pressure and timbre reach their channel's voices only (the
        // newest voice's sources are on display).
        {
            Rig rig;
            makeRig (rig);
            rig.depths[0] = 0.1f;
            rig.engine.setRoute (0, srcMpeTimbre, camDest (0, cfPan), 0);
            rig.engine.noteOn (57, 0.8f, 1);
            rig.engine.noteOn (60, 0.8f, 2);                  // the newest
            rig.engine.mpePressure (1, 1.0f);
            rig.engine.mpeTimbre (1, 1.0f);
            bool finite = true;
            rig.run (finite);
            const auto& d = rig.engine.getDisplay();
            const bool othersUntouched = isZero (d.source[(size_t) srcPolyAftertouch].load())
                                      && std::abs (d.source[(size_t) srcMpeTimbre].load() - 0.5f) < 1.0e-6f;
            rig.engine.mpePressure (2, 0.7f);
            rig.engine.mpeTimbre (2, 0.25f);
            rig.run (finite);
            check (othersUntouched && std::abs (d.source[(size_t) srcPolyAftertouch].load() - 0.7f) < 1.0e-6f
                       && std::abs (d.source[(size_t) srcMpeTimbre].load() - 0.25f) < 1.0e-6f,
                   "pressure and timbre reach only their channel's voices");
        }

        // MPE off: the channel is ignored (a note-off on another channel
        // still ends the note), and member-channel expression does nothing.
        {
            Rig rig;
            bool finite = true;
            for (int c = 0; c < numCams; ++c)
                rig.camVals[c][cfRelease] = 5.0f;
            rig.run (finite);
            rig.engine.noteOn (60, 0.8f, 4);
            rig.engine.mpePitchBend (4, octaveUp);
            rig.run (finite);
            const int playing = rig.engine.getDisplay().voicesActive.load();
            rig.engine.noteOff (60, 0.0f, 0);
            for (int b = 0; b < 6; ++b)
                rig.run (finite);
            check (playing == 1 && rig.engine.getDisplay().voicesActive.load() == 0,
                   "MPE off: notes ignore their channel");

            // Switching MPE on releases what was held.
            rig.engine.noteOn (60, 0.8f);
            rig.run (finite);
            rig.settings.mpe = true;
            for (int b = 0; b < 6; ++b)
                rig.run (finite);
            check (rig.engine.getDisplay().voicesActive.load() == 0, "switching MPE releases the held notes");
        }
    }

    std::printf (failures == 0 ? "All engine tests passed\n" : "%d engine test(s) FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
