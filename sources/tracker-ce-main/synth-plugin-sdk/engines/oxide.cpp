/**
 * OXIDE — Open-Source Sample-Slot Reference Synth Plugin (.psyn)
 *
 * Focused on moody, unstable, tape-degraded dark electronic pads, gnarly basses,
 * and distorted noisy atmospheric textures. Designed as a clean C++20
 * CustomSynthVoice SDK reference demonstrating:
 *   1. SampleSlot registration (`--has-sample-slots 1`) with safe bounds checks
 *      and an internal dark-pad tape-oscillator fallback when no WAV is loaded.
 *   2. 4-point cubic Hermite fractional sample interpolation for zipper-free
 *      pitch modulation under dual-rate tape Wow & Flutter and Glide portamento.
 *   3. Pre-filter Sub-Octave / Ring-Modulator and Pre-Noise injection feeding a
 *      nonlinear Tape Bias slew-rate limiter and asymmetric preamp soft-clipper.
 *   4. Zero-Delay Feedback (TPT) Sallen-Key ("MS-20 / Polivoks") resonant filter
 *      with back-to-back diode clipping in the feedback loop, LP-to-BP morphing,
 *      Keyboard Tracking, and power-supply Rail Sag.
 *   5. Independent inverse-envelope Tape Dust and Bit / SR Crush stages, plus
 *      full Amp ADSR and Filter ADSR envelopes and Mono/Legato/Always Glide.
 *
 * Build:
 *   make -C synth-plugin-sdk
 *
 * SD Installation:
 *   - Copy synth-plugin-sdk/build/OXIDE.psyn to /Synths/OXIDE.psyn
 *     (or /System/Synths/OXIDE.psyn on Tracker CE).
 *   - Place your own .wav samples in /System/Synths/Samples/OXIDE/
 *     (or /Samples/OXIDE/ on Polyend Synth) and load them via the Tape Sample slot.
 */

#include "psyn/psyn_cpp_bridge.h"
#include "PolySynth/sdk/SynthVoiceSDK.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace polysynth
{

namespace
{

/// Parameter IDs organized cleanly into six Tracker Patch Editor pages (<= 6 knobs each).
enum class OxideParamId : int
{
    // Page 1: Tape Oscillator (Tape Sample slot + 6 knobs)
    kSampleTune = 0,
    kStartOffset,
    kWowDepth,
    kFlutterRate,
    kSubRing,
    kPreNoise,

    // Page 2: Shaper & Crush (6 knobs)
    kTapeBiasSlew,
    kPreampGain,
    kVelToDrive,
    kTapeDust,
    kBitSrCrush,
    kDriftLfo,

    // Page 3: Sallen-Key Filter (6 knobs)
    kFilterCutoff,
    kFilterResonance,
    kRailSag,
    kFilterEnvAmount,
    kLpBpMorph,
    kFilterKeyTrack,

    // Page 4: Amp Envelope (4 knobs)
    kAmpAttack,
    kAmpDecay,
    kAmpSustain,
    kAmpRelease,

    // Page 5: Filter Envelope (4 knobs)
    kFilterAttack,
    kFilterDecay,
    kFilterSustain,
    kFilterRelease,

    // Page 6: Voice (3 knobs + host-injected Voice Sleep)
    kPlayMode,
    kGlideTime,
    kVolume,
};

using sdk::fastPow2;
using sdk::fastSine;

/// Wrap phase into [0, 1).
inline float wrapPhase01(float x)
{
    if (x >= 1.0f)
    {
        x -= static_cast<float>(static_cast<int>(x));
    }
    else if (x < 0.0f)
    {
        x += 1.0f - static_cast<float>(static_cast<int>(x));
    }
    return x;
}

/// Fast rational tanh approximation accurate on [-3, 3], saturating smoothly to +/-1.
inline float fastTanh(float x)
{
    const float xc = std::clamp(x, -3.0f, 3.0f);
    const float x2 = xc * xc;
    return xc * (27.0f + x2) / (27.0f + 9.0f * x2);
}

/// Asymmetric preamp soft-clipper introducing warm even-order harmonics like an
/// overdriven discrete analog tape preamp. Follow with a DC blocker.
inline float asymmetricPreampClip(float x)
{
    const float bias = (x > 0.0f) ? (0.14f * x * x) : (-0.045f * x * x);
    return fastTanh(x + bias);
}

/// Back-to-back silicon/germanium diode feedback clipper for Sallen-Key resonance.
/// Linear near zero so self-oscillation starts cleanly, then clamps aggressively
/// with gritty odd/even overtones as feedback builds.
inline float diodeFeedbackClip(float x)
{
    constexpr float kKnee = 0.65f;
    const float ax = std::fabs(x);
    if (ax <= kKnee)
    {
        return x;
    }
    const float excess = ax - kKnee;
    const float asymScale = (x > 0.0f) ? 1.0f : 0.92f;
    const float compressed = kKnee + (excess / (1.0f + excess * 2.2f)) * 0.45f * asymScale;
    return (x > 0.0f) ? compressed : -compressed;
}

/// Fast tan(pi * x) approximation for TPT filter warping, valid for x in [0, 0.45].
inline float fastTanPi(float x)
{
    const float xc = std::clamp(x, 0.0002f, 0.44f);
    const float s = fastSine(xc * 0.5f);         // sin(pi * xc)
    const float c = fastSine(0.25f - xc * 0.5f); // cos(pi * xc)
    return s / std::max(0.05f, c);
}

/// Safely read a mono-summed normalized sample frame [-1, +1] with modular wraparound.
inline float readSampleFrameWrapped(const sample_store_t* data,
                                    uint32_t numFrames,
                                    int channels,
                                    int32_t frameIdx)
{
    const int32_t n = static_cast<int32_t>(numFrames);
    int32_t idx = frameIdx % n;
    if (idx < 0)
    {
        idx += n;
    }
    constexpr float kInvInt16 = 1.0f / 32768.0f;
    if (channels >= 2)
    {
        const uint32_t base = static_cast<uint32_t>(idx) * static_cast<uint32_t>(channels);
        return (static_cast<float>(data[base]) + static_cast<float>(data[base + 1])) *
               (0.5f * kInvInt16);
    }
    return static_cast<float>(data[static_cast<uint32_t>(idx)]) * kInvInt16;
}

/// 4-point cubic Hermite (Catmull-Rom) fractional interpolation.
/// Eliminates zipper noise during continuous Wow/Flutter/Drift/Glide pitch modulation.
/// Takes split integer frame index + fractional offset t in [0, 1) so Cortex-M7
/// stays 100% in hardware single-precision VFPv5-sp-d16 with full precision on
/// arbitrarily long samples. Uses a division-free fast path for interior frames.
inline float interpolateHermite4(const sample_store_t* data,
                                 uint32_t numFrames,
                                 int channels,
                                 uint32_t frameIdx,
                                 float t)
{
    constexpr float kInvInt16 = 1.0f / 32768.0f;
    float ym1, y0, y1, y2;

    if (frameIdx >= 1u && frameIdx + 2u < numFrames)
    {
        if (channels == 1)
        {
            const sample_store_t* p = data + frameIdx;
            ym1 = static_cast<float>(p[-1]) * kInvInt16;
            y0 = static_cast<float>(p[0]) * kInvInt16;
            y1 = static_cast<float>(p[1]) * kInvInt16;
            y2 = static_cast<float>(p[2]) * kInvInt16;
        }
        else
        {
            const uint32_t ch = static_cast<uint32_t>(channels);
            const sample_store_t* p = data + frameIdx * ch;
            constexpr float kHalfInvInt16 = 0.5f * kInvInt16;
            ym1 = (static_cast<float>(p[-static_cast<int32_t>(ch)]) +
                   static_cast<float>(p[-static_cast<int32_t>(ch) + 1])) *
                  kHalfInvInt16;
            y0 = (static_cast<float>(p[0]) + static_cast<float>(p[1])) * kHalfInvInt16;
            y1 = (static_cast<float>(p[ch]) + static_cast<float>(p[ch + 1])) * kHalfInvInt16;
            y2 = (static_cast<float>(p[2u * ch]) + static_cast<float>(p[2u * ch + 1])) *
                 kHalfInvInt16;
        }
    }
    else
    {
        const int32_t i0 = static_cast<int32_t>(frameIdx);
        ym1 = readSampleFrameWrapped(data, numFrames, channels, i0 - 1);
        y0 = readSampleFrameWrapped(data, numFrames, channels, i0);
        y1 = readSampleFrameWrapped(data, numFrames, channels, i0 + 1);
        y2 = readSampleFrameWrapped(data, numFrames, channels, i0 + 2);
    }

    const float c0 = y0;
    const float c1 = 0.5f * (y1 - ym1);
    const float c2 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
    const float c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);

    return ((c3 * t + c2) * t + c1) * t + c0;
}

/// Compute 1-pole exponential envelope coefficient from time in seconds (to ~99.3% target).
inline float timeToExpCoeff(float timeSec, float sampleRate)
{
    const float clamped = std::max(0.002f, timeSec);
    return 1.0f - fastPow2(-1.4426950f * 5.0f / (clamped * sampleRate));
}

} // namespace

class OxideSynthVoice : public sdk::CustomSynthVoice<OxideSynthVoice, OxideParamId>
{
  public:
    explicit OxideSynthVoice(int voiceIdx = 0)
      : voiceIndex(voiceIdx)
    {
        // Decorrelate per-voice tape transport & drift phases so polyphonic chords
        // bloom organically across the stereo field.
        const float seedOffset = static_cast<float>(voiceIdx & 7) * 0.137f;
        wowPhaseA = wrapPhase01(0.11f + seedOffset);
        wowPhaseB = wrapPhase01(0.47f + seedOffset * 1.618f);
        flutterPhase = wrapPhase01(0.29f + seedOffset * 2.31f);
        driftPhase = wrapPhase01(0.07f + seedOffset * 1.19f);
        noiseState = 0x51A7C3E1u ^ (static_cast<uint32_t>(voiceIdx + 1) * 0x9E3779B9u);
    }

    bool isActive() final { return ampEnvStage != AdsrStage::kIdle; }

    void tickIdle(const InstrumentVoiceContext& /*ctx*/) final
    {
        const float blockDt = static_cast<float>(kAudioBufferSize) / sdk::kSampleRate;
        wowPhaseA = wrapPhase01(wowPhaseA + 0.43f * blockDt);
        wowPhaseB = wrapPhase01(wowPhaseB + 0.71f * blockDt);
        flutterPhase = wrapPhase01(flutterPhase + flutterRateHz * blockDt);
        driftPhase = wrapPhase01(driftPhase + 0.17f * blockDt);
    }

    void reset() final
    {
        ampEnvStage = AdsrStage::kIdle;
        ampEnv = 0.0f;
        filterEnvStage = AdsrStage::kIdle;
        filterEnv = 0.0f;
        hasPlayedAnyNote = false;
        slewState = 0.0f;
        dcPrevIn = 0.0f;
        dcPrevOut = 0.0f;
        sagEnv = 0.0f;
        skS1 = 0.0f;
        skS2 = 0.0f;
        dustPopEnv = 0.0f;
        dustPopSign = 1.0f;
        crushHoldCounter = 0;
        crushHeldSample = 0.0f;
        std::fill(lastGraphSamples.begin(), lastGraphSamples.end(), 0.0f);
    }

    void onNoteOn(const InstrumentVoiceContext& /*ctx*/,
                  note_t note,
                  float velocity,
                  bool isLegatoStep) final
    {
        const float targetNote = static_cast<float>(note);
        const bool shouldGlide =
          hasPlayedAnyNote && glideTimeSec > 0.001f &&
          (playMode == PlayMode::kAlways ||
           (playMode == PlayMode::kOverlap && ampEnvStage != AdsrStage::kIdle) ||
           (playMode == PlayMode::kLegato && isLegatoStep));

        if (!shouldGlide)
        {
            currentGlideNote = targetNote;
        }
        targetGlideNote = targetNote;
        hasPlayedAnyNote = true;
        noteVelocity = std::clamp(velocity, 0.0f, 1.0f);

        if (!isLegatoStep || ampEnvStage == AdsrStage::kIdle ||
            ampEnvStage == AdsrStage::kRelease)
        {
            ampEnvStage = AdsrStage::kAttack;
            filterEnvStage = AdsrStage::kAttack;

            // Position sample playhead at Start Offset (with safe bounds clamping)
            const Sample* sample = getActiveSample();
            if (sample != nullptr)
            {
                const int ch = std::max(1, sample->format.channels);
                const uint32_t numFrames = static_cast<uint32_t>(sample->data.size()) /
                                           static_cast<uint32_t>(ch);
                const float startPos =
                  startOffset * static_cast<float>(std::max<uint32_t>(1u, numFrames));
                const uint32_t whole = static_cast<uint32_t>(startPos);
                sampleFrameIdx = (numFrames > 0u) ? (whole % numFrames) : 0u;
                sampleFrac = startPos - static_cast<float>(whole);
            }
            else
            {
                sampleFrameIdx = 0u;
                sampleFrac = 0.0f;
                fallbackPhaseA = wrapPhase01(startOffset * 0.5f);
                fallbackPhaseB = wrapPhase01(startOffset * 0.5f + 0.33f);
                fallbackSubPhase = 0.0f;
            }
        }
    }

    void onNoteOff(const InstrumentVoiceContext& /*ctx*/, note_t /*note*/) final
    {
        if (ampEnvStage != AdsrStage::kIdle)
        {
            ampEnvStage = AdsrStage::kRelease;
        }
        if (filterEnvStage != AdsrStage::kIdle)
        {
            filterEnvStage = AdsrStage::kRelease;
        }
    }

    void renderVoiceAudio(const InstrumentVoiceContext& ctx, AudioBufferStereoRef outputBuffer) final
    {
        auto outLeft = outputBuffer[0];
        auto outRight = outputBuffer[1];

        if (ampEnvStage == AdsrStage::kIdle)
        {
            tickIdle(ctx);
            std::fill(outLeft.begin(), outLeft.end(), 0.0f);
            std::fill(outRight.begin(), outRight.end(), 0.0f);
            std::fill(lastGraphSamples.begin(), lastGraphSamples.end(), 0.0f);
            return;
        }

        const float sr = sdk::kSampleRate;
        const float invSr = 1.0f / sr;

        // Inspect loaded SampleSlot 0 ("Tape Sample") safely once per audio block
        const Sample* sample = getActiveSample();
        const sample_store_t* sampleData = nullptr;
        uint32_t numFrames = 0;
        int sampleChannels = 1;
        float sampleStepPerHz = 0.0f;

        if (sample != nullptr)
        {
            sampleChannels = std::max(1, sample->format.channels);
            numFrames = static_cast<uint32_t>(sample->data.size()) /
                        static_cast<uint32_t>(sampleChannels);
            if (numFrames >= 2u)
            {
                sampleData = sample->data.data();
                if (sampleFrameIdx >= numFrames)
                {
                    sampleFrameIdx %= numFrames;
                }
                const float srcSr = (sample->format.sampleRate > 0)
                                      ? static_cast<float>(sample->format.sampleRate)
                                      : sr;
                const float baseNoteFreq =
                  8.1757989f * fastPow2(static_cast<float>(sample->basePitch) * (1.0f / 12.0f));
                sampleStepPerHz = (srcSr * invSr) / baseNoteFreq;
            }
        }

        // Hoist per-block ADSR coefficients
        const float ampAttackCoeff = timeToExpCoeff(ampAttackSec, sr);
        const float ampDecayCoeff = timeToExpCoeff(ampDecaySec, sr);
        const float ampReleaseCoeff = timeToExpCoeff(ampReleaseSec, sr);

        const float filtAttackCoeff = timeToExpCoeff(filterAttackSec, sr);
        const float filtDecayCoeff = timeToExpCoeff(filterDecaySec, sr);
        const float filtReleaseCoeff = timeToExpCoeff(filterReleaseSec, sr);

        // Glide coefficient (exponential pitch slide)
        const float glideCoeff =
          (glideTimeSec > 0.001f) ? timeToExpCoeff(glideTimeSec, sr) : 1.0f;

        // Dual-rate tape Wow & Flutter phase increments (updated every 8 samples = ~5.5 kHz)
        constexpr float kCtrlStep = 8.0f;
        const float ctrlDt = kCtrlStep * invSr;
        const float wowIncA = 0.43f * ctrlDt;
        const float wowIncB = 0.71f * ctrlDt;
        const float flutterInc = flutterRateHz * ctrlDt;
        const float driftInc = 0.17f * ctrlDt;

        const float wowDepthSemi = wowDepth * 0.80f;
        const float flutterDepthSemi = wowDepth * 0.24f;
        const float driftPitchSemi = driftLfo * 0.16f;

        // Sub-octave / Ring-Modulator parameters
        const bool subActive = (subRing < -0.005f);
        const bool ringActive = (subRing > 0.005f);
        const float subAmount = subActive ? (-subRing) : 0.0f;
        const float ringAmount = ringActive ? subRing : 0.0f;
        const bool preNoiseActive = (preNoise > 0.005f);
        const float preNoiseGain = preNoise * 0.65f;

        // Tape Bias (Slew-Rate Limiter): 0% = transparent (2.0), 100% = heavy smearing (0.014)
        const bool slewActive = (tapeBiasSlew > 0.005f);
        const float maxSlewPerSample =
          slewActive ? (2.0f * fastPow2(-7.15f * tapeBiasSlew)) : 4.0f;

        // Asymmetric Preamp Gain + Velocity -> Drive modulation (0..+24 dB base + up to +12 dB vel)
        const float totalDriveDb = preampGainDb + (velToDrive * noteVelocity * 12.0f);
        const float preampLinearGain = fastPow2(totalDriveDb * (1.0f / 6.0206f));
        const float preampMakeup = 1.0f / (1.0f + 0.18f * (preampLinearGain - 1.0f));

        // Sallen-Key filter parameters
        const float skK = filterResonance * 3.15f;
        const float morphBp = std::clamp(lpBpMorph, 0.0f, 1.0f);
        const float morphLp = 1.0f - morphBp;
        const float filterEnvOctaves = filterEnvAmount * 4.5f;
        const float railSagOctaves = railSag * 2.6f;

        // Power-supply Rail Sag envelope follower (fast droop ~5 ms, slower recovery ~85 ms)
        const float sagAttackCoeff = 1.0f - fastPow2(-1.4426950f / (0.005f * sr));
        const float sagReleaseCoeff = 1.0f - fastPow2(-1.4426950f / (0.085f * sr));

        // Independent Tape Dust and Bit / SR Crush flags
        const bool dustActive = (tapeDust > 0.005f);
        const bool crushActive = (bitSrCrush > 0.005f);

        // Subtle per-voice stereo pan base modulated by Drift LFO
        const float voicePanBase =
          ((voiceIndex & 1) == 0 ? -1.0f : 1.0f) *
          (0.12f + 0.06f * static_cast<float>(voiceIndex & 3));

        const float velAmp = (0.55f + 0.45f * noteVelocity) * volumeMult * 0.58f;

        // Cached sub-block control-rate values (refreshed every 8 samples = ~5.5 kHz)
        float driftSig = 0.0f;
        float noteFreq = 261.6256f;
        float sampleStep = 1.0f;
        float skG = 0.15f;
        float skOneMinusG = 0.85f;
        float skInvDenom = 1.0f;
        float gainL = 0.7071f;
        float gainR = 0.7071f;

        for (size_t i = 0; i < outLeft.size(); ++i)
        {
            // -----------------------------------------------------------------
            // 1. Full Amp ADSR Envelope
            // -----------------------------------------------------------------
            switch (ampEnvStage)
            {
                case AdsrStage::kAttack:
                    ampEnv += (1.02f - ampEnv) * ampAttackCoeff;
                    if (ampEnv >= 1.0f)
                    {
                        ampEnv = 1.0f;
                        ampEnvStage = AdsrStage::kDecay;
                    }
                    break;
                case AdsrStage::kDecay:
                    ampEnv += (ampSustainLevel - ampEnv) * ampDecayCoeff;
                    if (std::fabs(ampEnv - ampSustainLevel) <= 0.0005f)
                    {
                        ampEnv = ampSustainLevel;
                        ampEnvStage =
                          (ampSustainLevel <= 0.0003f) ? AdsrStage::kIdle : AdsrStage::kSustain;
                    }
                    break;
                case AdsrStage::kSustain:
                    ampEnv += (ampSustainLevel - ampEnv) * 0.02f;
                    break;
                case AdsrStage::kRelease:
                    ampEnv -= ampEnv * ampReleaseCoeff;
                    if (ampEnv <= 0.00025f)
                    {
                        ampEnv = 0.0f;
                        ampEnvStage = AdsrStage::kIdle;
                    }
                    break;
                case AdsrStage::kIdle:
                    outLeft[i] = 0.0f;
                    outRight[i] = 0.0f;
                    lastGraphSamples[i] = 0.0f;
                    continue;
            }

            // -----------------------------------------------------------------
            // 2. Full Filter ADSR Envelope
            // -----------------------------------------------------------------
            switch (filterEnvStage)
            {
                case AdsrStage::kAttack:
                    filterEnv += (1.02f - filterEnv) * filtAttackCoeff;
                    if (filterEnv >= 1.0f)
                    {
                        filterEnv = 1.0f;
                        filterEnvStage = AdsrStage::kDecay;
                    }
                    break;
                case AdsrStage::kDecay:
                    filterEnv += (filterSustainLevel - filterEnv) * filtDecayCoeff;
                    if (std::fabs(filterEnv - filterSustainLevel) <= 0.0005f)
                    {
                        filterEnv = filterSustainLevel;
                        filterEnvStage = AdsrStage::kSustain;
                    }
                    break;
                case AdsrStage::kSustain:
                    filterEnv += (filterSustainLevel - filterEnv) * 0.02f;
                    break;
                case AdsrStage::kRelease:
                    filterEnv -= filterEnv * filtReleaseCoeff;
                    if (filterEnv <= 0.0002f)
                    {
                        filterEnv = 0.0f;
                        filterEnvStage = AdsrStage::kIdle;
                    }
                    break;
                case AdsrStage::kIdle:
                    filterEnv = 0.0f;
                    break;
            }

            // -----------------------------------------------------------------
            // 3. Glide Portamento & Sub-Block Control-Rate LFO / Pitch / Filter
            //    Updates every 8 samples (~5.5 kHz) to eliminate ~87.5% of
            //    transcendental math while remaining completely zipper-free.
            // -----------------------------------------------------------------
            if (std::fabs(targetGlideNote - currentGlideNote) > 0.001f)
            {
                currentGlideNote += (targetGlideNote - currentGlideNote) * glideCoeff;
            }
            else
            {
                currentGlideNote = targetGlideNote;
            }

            if ((i & 7u) == 0u)
            {
                wowPhaseA += wowIncA;
                if (wowPhaseA >= 1.0f) wowPhaseA -= 1.0f;
                wowPhaseB += wowIncB;
                if (wowPhaseB >= 1.0f) wowPhaseB -= 1.0f;
                flutterPhase += flutterInc;
                if (flutterPhase >= 1.0f) flutterPhase -= 1.0f;
                driftPhase += driftInc;
                if (driftPhase >= 1.0f) driftPhase -= 1.0f;

                const float wowSig = 0.65f * fastSine(wowPhaseA) + 0.35f * fastSine(wowPhaseB);
                const float flutterSig = fastSine(flutterPhase);
                driftSig = fastSine(driftPhase);

                const float pitchModSemi =
                  (wowSig * wowDepthSemi) + (flutterSig * flutterDepthSemi) +
                  (driftSig * driftPitchSemi);
                const float totalNote =
                  currentGlideNote + sampleTuneSemitones + pitchBendSemitones + pitchModSemi;
                noteFreq =
                  std::clamp(8.1757989f * fastPow2(totalNote * (1.0f / 12.0f)), 16.0f, 14000.0f);
                sampleStep = noteFreq * sampleStepPerHz;

                const float keyTrackOct =
                  filterKeyTrack * ((currentGlideNote - 60.0f) * (1.0f / 12.0f));
                const float cutoffOctaveMod =
                  keyTrackOct + (filterEnv * filterEnvOctaves) + (driftSig * driftLfo * 0.85f) -
                  (sagEnv * railSagOctaves);
                const float effCutoff =
                  std::clamp(filterCutoffHz * fastPow2(cutoffOctaveMod), 30.0f, 16500.0f);

                const float g = fastTanPi(effCutoff * invSr);
                skG = g / (1.0f + g);
                skOneMinusG = 1.0f - skG;
                skInvDenom = 1.0f / std::max(0.15f, 1.0f - skK * skG * skOneMinusG);

                const float pan =
                  std::clamp(voicePanBase + driftSig * driftLfo * 0.35f, -0.65f, 0.65f);
                gainL = 0.7071f * (1.0f - pan * 0.5f);
                gainR = 0.7071f * (1.0f + pan * 0.5f);
            }

            // -----------------------------------------------------------------
            // 4. Sample Slot 4-Point Hermite Playback (with Internal Fallback)
            // -----------------------------------------------------------------
            float rawSig = 0.0f;
            if (sampleData != nullptr)
            {
                rawSig = interpolateHermite4(
                  sampleData, numFrames, sampleChannels, sampleFrameIdx, sampleFrac);
                sampleFrac += sampleStep;
                if (sampleFrac >= 1.0f)
                {
                    const uint32_t adv = static_cast<uint32_t>(sampleFrac);
                    sampleFrac -= static_cast<float>(adv);
                    sampleFrameIdx += adv;
                    if (sampleFrameIdx >= numFrames)
                    {
                        sampleFrameIdx %= numFrames;
                    }
                }
            }
            else
            {
                const float dtA = noteFreq * invSr;
                const float dtB = dtA * 1.0055f;
                const float dtSub = dtA * 0.5f;

                fallbackPhaseA += dtA;
                if (fallbackPhaseA >= 1.0f) fallbackPhaseA -= 1.0f;
                fallbackPhaseB += dtB;
                if (fallbackPhaseB >= 1.0f) fallbackPhaseB -= 1.0f;
                fallbackSubPhase += dtSub;
                if (fallbackSubPhase >= 1.0f) fallbackSubPhase -= 1.0f;

                const float sawA = 2.0f * fallbackPhaseA - 1.0f;
                const float sawB = 2.0f * fallbackPhaseB - 1.0f;
                const float triSub = (fallbackSubPhase < 0.5f) ? (fallbackSubPhase * 4.0f - 1.0f)
                                                               : (3.0f - fallbackSubPhase * 4.0f);
                rawSig = (0.34f * sawA + 0.34f * sawB + 0.32f * triSub) * 0.85f;
            }

            // -----------------------------------------------------------------
            // 5. Sub-Octave / Ring-Modulator & Pre-Filter Noise Injection
            // -----------------------------------------------------------------
            if (subActive || ringActive)
            {
                subOscPhase += (noteFreq * 0.5f) * invSr;
                if (subOscPhase >= 1.0f) subOscPhase -= 1.0f;

                // Soft-edged sub square (warm bass fundamental + odd grit)
                const float subSquare = (subOscPhase < 0.5f) ? 0.85f : -0.85f;
                if (subActive)
                {
                    rawSig = rawSig * (1.0f - 0.35f * subAmount) + subSquare * (0.75f * subAmount);
                }
                else
                {
                    const float ringMod = rawSig * subSquare * 1.45f;
                    rawSig = rawSig * (1.0f - ringAmount) + ringMod * ringAmount;
                }
            }

            if (preNoiseActive)
            {
                rawSig += nextNoiseFloat() * preNoiseGain;
            }

            // -----------------------------------------------------------------
            // 6. Tape Bias (Nonlinear Slew-Rate Limiter)
            // -----------------------------------------------------------------
            float biasedSig = rawSig;
            if (slewActive)
            {
                const float delta = rawSig - slewState;
                if (delta > maxSlewPerSample)
                {
                    slewState += maxSlewPerSample;
                }
                else if (delta < -maxSlewPerSample)
                {
                    slewState -= maxSlewPerSample;
                }
                else
                {
                    slewState = rawSig;
                }
                biasedSig = slewState;
            }
            else
            {
                slewState = rawSig;
            }

            // -----------------------------------------------------------------
            // 7. Asymmetric Preamp Soft-Clipper + 1-Pole DC Blocker
            // -----------------------------------------------------------------
            const float preClipped =
              asymmetricPreampClip(biasedSig * preampLinearGain) * preampMakeup;
            const float preampOut = preClipped - dcPrevIn + 0.9985f * dcPrevOut;
            dcPrevIn = preClipped;
            dcPrevOut = preampOut;

            // -----------------------------------------------------------------
            // 8. Power-Supply Rail Sag Envelope Follower
            // -----------------------------------------------------------------
            const float absSignal = std::fabs(preampOut);
            const float sagCoeff = (absSignal > sagEnv) ? sagAttackCoeff : sagReleaseCoeff;
            sagEnv += (absSignal - sagEnv) * sagCoeff;

            // -----------------------------------------------------------------
            // 9. Starved-Rail Sallen-Key ("MS-20 / Polivoks") Filter
            //    Dual TPT lowpass stages with back-to-back diode feedback clipping,
            //    keyboard tracking, Rail Sag droop, and smooth LP <-> BP morphing.
            // -----------------------------------------------------------------
            const float bpEstimate =
              (skOneMinusG * (skG * preampOut + skOneMinusG * skS1 - skS2)) * skInvDenom;

            const float feedback = skK * diodeFeedbackClip(bpEstimate);
            const float filterIn = preampOut + feedback;

            const float v1 = (filterIn - skS1) * skG;
            const float y1 = v1 + skS1;
            skS1 = std::clamp(y1 + v1, -4.0f, 4.0f);

            const float v2 = (y1 - skS2) * skG;
            const float y2 = v2 + skS2;
            skS2 = std::clamp(y2 + v2, -4.0f, 4.0f);

            const float lpOut = y2;
            const float bpOut = (y1 - y2) * 1.75f;
            float filtered = lpOut * morphLp + bpOut * morphBp;

            if (railSag > 0.01f)
            {
                filtered /= (1.0f + sagEnv * railSag * 0.45f);
            }

            // -----------------------------------------------------------------
            // 10. Separate Tape Dust & Bit / SR Crush Stages
            //     Both scale subtly with (1 - ampEnv) so decaying tails and
            //     low-sustain bass holds dissolve into dusty, crunchy grit.
            // -----------------------------------------------------------------
            const float tailFactor = 1.0f - ampEnv;
            float postStage = filtered;

            if (dustActive)
            {
                const float effDust = tapeDust * (0.25f + 0.75f * tailFactor);
                const uint32_t rnd = nextNoiseU32();
                const float hiss =
                  (static_cast<float>(static_cast<int32_t>(rnd)) * (1.0f / 2147483648.0f)) *
                  (0.032f * effDust);
                // Sparse analog vinyl/tape dust micro-pops
                if ((rnd & 0x1FFFu) < static_cast<uint32_t>(effDust * 14.0f))
                {
                    dustPopEnv = 0.09f + 0.14f * effDust;
                    dustPopSign = ((rnd & 0x2000u) != 0u) ? 1.0f : -1.0f;
                }
                const float pop = dustPopEnv * dustPopSign;
                dustPopEnv *= 0.72f;
                postStage += hiss + pop;
            }

            if (crushActive)
            {
                const float effCrush = bitSrCrush * (0.25f + 0.75f * tailFactor);
                const int decimateFactor = 1 + static_cast<int>(effCrush * effCrush * 20.0f);

                if (++crushHoldCounter >= decimateFactor)
                {
                    crushHoldCounter = 0;
                    const float bits = std::clamp(13.0f - effCrush * 9.8f, 3.0f, 13.0f);
                    const float quantSteps = fastPow2(bits - 1.0f);
                    crushHeldSample = std::round(postStage * quantSteps) / quantSteps;
                }
                postStage = crushHeldSample;
            }

            // -----------------------------------------------------------------
            // 11. Amp Envelope, Output Trim & Gentle Stereo Drift Spread
            // -----------------------------------------------------------------
            const float monoSample = std::clamp(postStage * ampEnv * velAmp, -1.0f, 1.0f);

            outLeft[i] = monoSample * gainL;
            outRight[i] = monoSample * gainR;
            lastGraphSamples[i] = monoSample;
        }
    }

    void renderVoiceAudio(const InstrumentVoiceContext& ctx,
                          [[maybe_unused]] std::optional<AudioBufferStereoRef> inputBuffer,
                          AudioBufferStereoRef outputBuffer,
                          std::span<AudioBufferRef> /*auxOutBuffer*/) final
    {
        renderVoiceAudio(ctx, outputBuffer);
    }

    void renderGraph(std::span<float> points) override
    {
        for (size_t i = 0; i < points.size(); ++i)
        {
            const size_t srcIdx =
              (i * lastGraphSamples.size()) / std::max<size_t>(1, points.size());
            points[i] = std::clamp(lastGraphSamples[srcIdx], -1.0f, 1.0f);
        }
    }

    static void randomizePatch(Patch& patch, uint32_t seed)
    {
        psyn::Rng rng(seed);
        auto set = [&](OxideParamId id, float val)
        { patch.setParamValue(*id, val, Patch::ParamChangeSource::kPatchAssign); };

        const bool bassMode = rng.chance(0.45f);

        // Page 1: Tape Oscillator
        set(OxideParamId::kSampleTune,
            static_cast<float>(bassMode ? rng.choice({ -12, -12, 0 })
                                        : rng.choice({ -12, 0, 0, 0, 12 })));
        set(OxideParamId::kStartOffset, rng.chance(0.5f) ? rng.range(0.0f, 0.45f) : 0.0f);
        set(OxideParamId::kWowDepth, bassMode ? rng.range(0.0f, 0.30f) : rng.range(0.12f, 0.72f));
        set(OxideParamId::kFlutterRate, rng.expRange(3.5f, 22.0f));
        set(OxideParamId::kSubRing,
            bassMode ? rng.range(-0.90f, 0.45f) : (rng.chance(0.4f) ? rng.range(-0.5f, 0.5f) : 0.0f));
        set(OxideParamId::kPreNoise, rng.chance(0.45f) ? rng.range(0.05f, 0.55f) : 0.0f);

        // Page 2: Shaper & Crush
        set(OxideParamId::kTapeBiasSlew, rng.range(0.08f, 0.78f));
        set(OxideParamId::kPreampGain, bassMode ? rng.range(8.0f, 22.0f) : rng.range(2.0f, 16.0f));
        set(OxideParamId::kVelToDrive, rng.range(0.20f, 0.85f));
        set(OxideParamId::kTapeDust, rng.chance(0.65f) ? rng.range(0.08f, 0.65f) : 0.0f);
        set(OxideParamId::kBitSrCrush, rng.chance(0.60f) ? rng.range(0.08f, 0.65f) : 0.0f);
        set(OxideParamId::kDriftLfo, bassMode ? rng.range(0.05f, 0.35f) : rng.range(0.18f, 0.75f));

        // Page 3: Sallen-Key Filter
        set(OxideParamId::kFilterCutoff,
            bassMode ? rng.expRange(140.0f, 2200.0f) : rng.expRange(260.0f, 7500.0f));
        set(OxideParamId::kFilterResonance, rng.range(0.18f, 0.84f));
        set(OxideParamId::kRailSag, bassMode ? rng.range(0.25f, 0.85f) : rng.range(0.10f, 0.65f));
        set(OxideParamId::kFilterEnvAmount,
            bassMode ? rng.range(0.25f, 0.95f) : rng.range(-0.50f, 0.85f));
        set(OxideParamId::kLpBpMorph,
            bassMode ? (rng.chance(0.75f) ? 0.0f : rng.range(0.0f, 0.45f))
                     : (rng.chance(0.55f) ? rng.range(0.0f, 0.35f) : rng.range(0.35f, 1.0f)));
        set(OxideParamId::kFilterKeyTrack, rng.range(0.0f, 0.75f));

        // Page 4: Amp Envelope
        set(OxideParamId::kAmpAttack,
            bassMode ? rng.expRange(0.002f, 0.03f) : rng.expRange(0.05f, 2.2f));
        set(OxideParamId::kAmpDecay,
            bassMode ? rng.expRange(0.12f, 0.90f) : rng.expRange(0.30f, 2.5f));
        set(OxideParamId::kAmpSustain,
            bassMode ? rng.range(0.18f, 0.75f) : rng.range(0.45f, 1.0f));
        set(OxideParamId::kAmpRelease,
            bassMode ? rng.expRange(0.05f, 0.45f) : rng.expRange(0.40f, 4.5f));

        // Page 5: Filter Envelope
        set(OxideParamId::kFilterAttack,
            bassMode ? rng.expRange(0.002f, 0.04f) : rng.expRange(0.03f, 2.0f));
        set(OxideParamId::kFilterDecay,
            bassMode ? rng.expRange(0.08f, 0.75f) : rng.expRange(0.25f, 3.2f));
        set(OxideParamId::kFilterSustain, rng.range(0.0f, 0.60f));
        set(OxideParamId::kFilterRelease,
            bassMode ? rng.expRange(0.05f, 0.50f) : rng.expRange(0.30f, 3.5f));

        // Page 6: Voice (keep kVolume untouched for consistent auditioning level)
        set(OxideParamId::kPlayMode, static_cast<float>(rng.rangeInt(0, 2)));
        set(OxideParamId::kGlideTime,
            bassMode && rng.chance(0.55f) ? rng.expRange(0.02f, 0.28f) : 0.0f);
    }

    static void createMetadata(const Patch& /*patch*/, Patch::Metadata& metadata)
    {
        using namespace polysynth::sdk;

        metadata.params.resize(enumutil::EnumMax<OxideParamId>::value + 1);
        metadata.params.shrink_to_fit();

        if (paramHandlers.empty())
        {
            paramHandlers.resize(enumutil::EnumMax<OxideParamId>::value + 1);
        }

        // Register 1 SampleSlot ("Tape Sample") — requires --has-sample-slots 1 in psyn_builder.py
        metadata.sampleSlots.push_back({
          .displayName = "Tape Sample",
          .type = Patch::Metadata::SampleSlot::Type::kSample,
          .section = 0,
          .subsection = 0,
          .defaultSamplePath = "",
        });

        ParamHelper<OxideSynthVoice> helper(metadata, paramHandlers);

        // =====================================================================
        // Page 1: Tape Oscillator (Tape Sample slot + 6 knobs)
        // =====================================================================
        helper.addParam(
          *OxideParamId::kSampleTune,
          {
            .displayName = "Sample Tune",
            .defaultValue = 0.0f,
            .minValue = -24.0f,
            .maxValue = 24.0f,
            .midiCC = *MidiCCs::kOscParam0,
            .valueFormatter = createSemitoneFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val)
          { voice.sampleTuneSemitones = std::round(*val); });

        helper.addParam(
          *OxideParamId::kStartOffset,
          {
            .displayName = "Start Offset",
            .defaultValue = 0.0f,
            .minValue = 0.0f,
            .maxValue = 0.95f,
            .midiCC = *MidiCCs::kOscParam0 + 1,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.startOffset = *val; });

        helper.addParam(
          *OxideParamId::kWowDepth,
          {
            .displayName = "Wow Depth",
            .defaultValue = 0.22f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 2,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.wowDepth = *val; });

        helper.addParam(
          *OxideParamId::kFlutterRate,
          {
            .displayName = "Flutter Rate",
            .defaultValue = 7.5f,
            .minValue = 2.0f,
            .maxValue = 28.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kOscParam0 + 3,
            .valueFormatter = createFrequencyFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.flutterRateHz = *val; });

        helper.addParam(
          *OxideParamId::kSubRing,
          {
            .displayName = "Sub / Ring",
            .defaultValue = 0.0f,
            .minValue = -1.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 4,
            .valueFormatter =
              [](const Patch& /*patch*/, Patch::paramvalue_t value)
            {
                if (value < -0.02f) return fmt::format("Sub {:.0f}%", -value * 100.0f);
                if (value > 0.02f) return fmt::format("Ring {:.0f}%", value * 100.0f);
                return std::string("Off");
            },
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.subRing = *val; });

        helper.addParam(
          *OxideParamId::kPreNoise,
          {
            .displayName = "Pre-Noise",
            .defaultValue = 0.0f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 5,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.preNoise = *val; });

        // =====================================================================
        // Page 2: Shaper & Crush (6 knobs)
        // =====================================================================
        helper.addParam(
          *OxideParamId::kTapeBiasSlew,
          {
            .displayName = "Tape Bias (Slew)",
            .defaultValue = 0.30f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 6,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.tapeBiasSlew = *val; });

        helper.addParam(
          *OxideParamId::kPreampGain,
          {
            .displayName = "Preamp Gain",
            .defaultValue = 6.0f,
            .minValue = 0.0f,
            .maxValue = 24.0f,
            .midiCC = *MidiCCs::kOscParam0 + 7,
            .valueFormatter =
              [](const Patch& /*patch*/, Patch::paramvalue_t value)
            { return fmt::format("+{:.1f} dB", value); },
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.preampGainDb = *val; });

        helper.addParam(
          *OxideParamId::kVelToDrive,
          {
            .displayName = "Vel -> Drive",
            .defaultValue = 0.45f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kVelocityVolume,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.velToDrive = *val; });

        helper.addParam(
          *OxideParamId::kTapeDust,
          {
            .displayName = "Tape Dust",
            .defaultValue = 0.20f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 8,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.tapeDust = *val; });

        helper.addParam(
          *OxideParamId::kBitSrCrush,
          {
            .displayName = "Bit / SR Crush",
            .defaultValue = 0.20f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 9,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.bitSrCrush = *val; });

        helper.addParam(
          *OxideParamId::kDriftLfo,
          {
            .displayName = "Drift LFO",
            .defaultValue = 0.30f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kLfo1Frequency,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.driftLfo = *val; });

        // =====================================================================
        // Page 3: Sallen-Key Filter (6 knobs)
        // =====================================================================
        helper.addParam(
          *OxideParamId::kFilterCutoff,
          {
            .displayName = "Cutoff",
            .defaultValue = 2400.0f,
            .minValue = 40.0f,
            .maxValue = 16000.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponentialSteep,
            .midiCC = *MidiCCs::kFilterCutoff,
            .valueFormatter = createFrequencyFormatter(16000.0f),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterCutoffHz = *val; });

        helper.addParam(
          *OxideParamId::kFilterResonance,
          {
            .displayName = "Resonance",
            .defaultValue = 0.35f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kFilterResonance,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterResonance = *val; });

        helper.addParam(
          *OxideParamId::kRailSag,
          {
            .displayName = "Rail Sag",
            .defaultValue = 0.25f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 10,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.railSag = *val; });

        helper.addParam(
          *OxideParamId::kFilterEnvAmount,
          {
            .displayName = "Filter Env Amt",
            .defaultValue = 0.40f,
            .minValue = -1.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kFilterEnvAmount,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterEnvAmount = *val; });

        helper.addParam(
          *OxideParamId::kLpBpMorph,
          {
            .displayName = "LP / BP Morph",
            .defaultValue = 0.0f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kFilterType,
            .valueFormatter =
              [](const Patch& /*patch*/, Patch::paramvalue_t value)
            {
                if (value <= 0.02f) return std::string("LP");
                if (value >= 0.98f) return std::string("BP");
                return fmt::format("{:.0f}% BP", value * 100.0f);
            },
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.lpBpMorph = *val; });

        helper.addParam(
          *OxideParamId::kFilterKeyTrack,
          {
            .displayName = "Key Track",
            .defaultValue = 0.25f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kOscParam0 + 11,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterKeyTrack = *val; });

        // =====================================================================
        // Page 4: Amp Envelope (Full ADSR)
        // =====================================================================
        helper.addParam(
          *OxideParamId::kAmpAttack,
          {
            .displayName = "Amp Attack",
            .defaultValue = 0.25f,
            .minValue = 0.002f,
            .maxValue = 6.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kAmpEnvAttack,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.ampAttackSec = *val; });

        helper.addParam(
          *OxideParamId::kAmpDecay,
          {
            .displayName = "Amp Decay",
            .defaultValue = 0.80f,
            .minValue = 0.005f,
            .maxValue = 6.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kAmpEnvDecay,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.ampDecaySec = *val; });

        helper.addParam(
          *OxideParamId::kAmpSustain,
          {
            .displayName = "Amp Sustain",
            .defaultValue = 0.75f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kAmpEnvSustain,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.ampSustainLevel = *val; });

        helper.addParam(
          *OxideParamId::kAmpRelease,
          {
            .displayName = "Amp Release",
            .defaultValue = 1.40f,
            .minValue = 0.01f,
            .maxValue = 8.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kAmpEnvRelease,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.ampReleaseSec = *val; });

        // =====================================================================
        // Page 5: Filter Envelope (Full ADSR)
        // =====================================================================
        helper.addParam(
          *OxideParamId::kFilterAttack,
          {
            .displayName = "Filter Attack",
            .defaultValue = 0.15f,
            .minValue = 0.002f,
            .maxValue = 5.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kFilterEnvAttack,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterAttackSec = *val; });

        helper.addParam(
          *OxideParamId::kFilterDecay,
          {
            .displayName = "Filter Decay",
            .defaultValue = 1.10f,
            .minValue = 0.005f,
            .maxValue = 6.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kFilterEnvDecay,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterDecaySec = *val; });

        helper.addParam(
          *OxideParamId::kFilterSustain,
          {
            .displayName = "Filter Sustain",
            .defaultValue = 0.25f,
            .minValue = 0.0f,
            .maxValue = 1.0f,
            .midiCC = *MidiCCs::kFilterEnvSustain,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterSustainLevel = *val; });

        helper.addParam(
          *OxideParamId::kFilterRelease,
          {
            .displayName = "Filter Release",
            .defaultValue = 1.20f,
            .minValue = 0.01f,
            .maxValue = 8.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .midiCC = *MidiCCs::kFilterEnvRelease,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.filterReleaseSec = *val; });

        // =====================================================================
        // Page 6: Voice (Glide Mode, Glide Time, Volume + host Voice Sleep)
        // =====================================================================
        helper.addParam(
          *OxideParamId::kPlayMode,
          {
            .displayName = "Glide Mode",
            .defaultValue = 0,
            .minValue = 0,
            .maxValue = 2,
            .isEnum = true,
            .valueFormatter =
              [](const Patch& /*patch*/, Patch::paramvalue_t value)
            {
                constexpr std::array kModes = { "Always", "Overlap", "Legato" };
                return std::string(kModes.at(std::clamp<int>(std::lround(value), 0, 2)));
            },
          },
          [](auto& voice, Patch::optional_paramvalue_t val)
          { voice.playMode = static_cast<PlayMode>(std::clamp<int>(std::lround(*val), 0, 2)); });

        helper.addParam(
          *OxideParamId::kGlideTime,
          {
            .displayName = "Glide Time",
            .defaultValue = 0.0f,
            .minValue = 0.0f,
            .maxValue = 2.0f,
            .editCurve = Patch::Metadata::Param::Curve::kExponential,
            .valueFormatter = createTimeFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.glideTimeSec = *val; });

        helper.addParam(
          *OxideParamId::kVolume,
          {
            .displayName = "Volume",
            .defaultValue = 1.0f,
            .minValue = 0.0f,
            .maxValue = 2.0f,
            .valueFormatter = createPercentFormatter(),
          },
          [](auto& voice, Patch::optional_paramvalue_t val) { voice.volumeMult = *val; });

        // =====================================================================
        // Editor Layouts (6 top-row Tracker tiles + Polyend Synth 3x3 grid)
        // =====================================================================
        metadata.layoutFlat = Patch::Metadata::EditorLayout{
            .sections = {
              {
                .name = "Tape Oscillator",
                .shortName = "Tape",
                .elements = {
                  { .type = EditorElement::Type::kSampleSlot, .id = 0 },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kSampleTune },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kStartOffset },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kWowDepth },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFlutterRate },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kSubRing },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kPreNoise },
                },
              },
              {
                .name = "Shaper & Crush",
                .shortName = "Shaper",
                .elements = {
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kTapeBiasSlew },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kPreampGain },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kVelToDrive },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kTapeDust },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kBitSrCrush },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kDriftLfo },
                },
              },
              {
                .name = "Sallen-Key Filter",
                .shortName = "Filter",
                .elements = {
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterCutoff },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterResonance },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kRailSag },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterEnvAmount },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kLpBpMorph },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterKeyTrack },
                },
              },
              {
                .name = "Amp Envelope",
                .shortName = "Amp Env",
                .elements = {
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpAttack },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpDecay },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpSustain },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpRelease },
                },
              },
              {
                .name = "Filter Envelope",
                .shortName = "Flt Env",
                .elements = {
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterAttack },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterDecay },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterSustain },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterRelease },
                },
              },
              {
                .name = "Voice",
                .shortName = "Voice",
                .elements = {
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kPlayMode },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kGlideTime },
                  { .type = EditorElement::Type::kParam, .id = *OxideParamId::kVolume },
                },
              },
            },
        };

        metadata.layout33 = Patch::Metadata::EditorLayout{
            .sections = {
              {
                .name = "Tape Oscillator",
                .shortName = "Tape",
                .subsections = {
                  {
                    .name = "Transport",
                    .elements = {
                      { .type = EditorElement::Type::kSampleSlot, .id = 0 },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kSampleTune },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kStartOffset },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kWowDepth },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFlutterRate },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kSubRing },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kPreNoise },
                    },
                  },
                  {
                    .name = "Voice",
                    .elements = {
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kPlayMode },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kGlideTime },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kVolume },
                    },
                  },
                },
              },
              {
                .name = "Shaper & Crush",
                .shortName = "Shaper",
                .subsections = {
                  {
                    .name = "Tape Dirt",
                    .elements = {
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kTapeBiasSlew },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kPreampGain },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kVelToDrive },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kTapeDust },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kBitSrCrush },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kDriftLfo },
                    },
                  },
                },
              },
              {
                .name = "Sallen-Key Filter",
                .shortName = "Filter",
                .subsections = {
                  {
                    .name = "Sallen-Key",
                    .elements = {
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterCutoff },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterResonance },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kRailSag },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterEnvAmount },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kLpBpMorph },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterKeyTrack },
                    },
                  },
                },
              },
              {
                .name = "Envelopes",
                .shortName = "Env",
                .subsections = {
                  {
                    .name = "Amp",
                    .elements = {
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpAttack },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpDecay },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpSustain },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kAmpRelease },
                    },
                  },
                  {
                    .name = "Filter",
                    .elements = {
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterAttack },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterDecay },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterSustain },
                      { .type = EditorElement::Type::kParam, .id = *OxideParamId::kFilterRelease },
                    },
                  },
                },
              },
            },
        };

        metadata.layout23 = metadata.layoutFlat;

        // =====================================================================
        // Default Performance Macros (6 user macros)
        // =====================================================================
        metadata.initDefaultMacros = [](auto& macros)
        {
            macros[0] = Patch::Metadata::Macro{
                .displayName = "Tape Decay",
                .modifiers = {
                  { *OxideParamId::kWowDepth, 0.55f },
                  { *OxideParamId::kTapeBiasSlew, 0.50f },
                  { *OxideParamId::kTapeDust, 0.55f },
                },
                .bipolar = false,
            };
            macros[1] = Patch::Metadata::Macro{
                .displayName = "Filter Howl",
                .modifiers = {
                  { *OxideParamId::kFilterCutoff, 0.75f },
                  { *OxideParamId::kFilterResonance, 0.45f },
                },
                .bipolar = true,
            };
            macros[2] = Patch::Metadata::Macro{
                .displayName = "Starve Rail",
                .modifiers = {
                  { *OxideParamId::kPreampGain, 0.65f },
                  { *OxideParamId::kRailSag, 0.70f },
                },
                .bipolar = false,
            };
            macros[3] = Patch::Metadata::Macro{
                .displayName = "Gnarl / Noise",
                .modifiers = {
                  { *OxideParamId::kPreNoise, 0.50f },
                  { *OxideParamId::kBitSrCrush, 0.55f },
                },
                .bipolar = false,
            };
            macros[4] = Patch::Metadata::Macro{
                .displayName = "LP -> BP Morph",
                .modifiers = {
                  { *OxideParamId::kLpBpMorph, 1.0f },
                },
                .bipolar = false,
            };
            macros[5] = Patch::Metadata::Macro{
                .displayName = "Env Snap / Bloom",
                .modifiers = {
                  { *OxideParamId::kAmpAttack, 0.60f },
                  { *OxideParamId::kAmpRelease, 0.60f },
                  { *OxideParamId::kFilterDecay, 0.50f },
                },
                .bipolar = true,
            };
        };

        metadata.outputChannels = Patch::Metadata::OutputChannels::kStereo;
    }

  private:
    enum class AdsrStage : uint8_t
    {
        kIdle = 0,
        kAttack,
        kDecay,
        kSustain,
        kRelease,
    };

    /// Safely fetch SampleSlot 0 if loaded and ready.
    const Sample* getActiveSample() const
    {
        const Patch* p = getPatch();
        if (p == nullptr)
        {
            return nullptr;
        }
        const Sample* s = p->getSample(0);
        if (s == nullptr || !s->ready || s->data.empty() || s->format.channels < 1)
        {
            return nullptr;
        }
        return s;
    }

    /// Fast xorshift32 PRNG for pre-filter noise and tape dust.
    uint32_t nextNoiseU32()
    {
        uint32_t x = noiseState;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        noiseState = x;
        return x;
    }

    /// Fast bipolar white noise in [-1.0f, +1.0f].
    float nextNoiseFloat()
    {
        return static_cast<float>(static_cast<int32_t>(nextNoiseU32())) * (1.0f / 2147483648.0f);
    }

    int voiceIndex = 0;

    // Page 1: Tape Oscillator parameters
    float sampleTuneSemitones = 0.0f;
    float startOffset = 0.0f;
    float wowDepth = 0.22f;
    float flutterRateHz = 7.5f;
    float subRing = 0.0f;
    float preNoise = 0.0f;

    // Page 2: Shaper & Crush parameters
    float tapeBiasSlew = 0.30f;
    float preampGainDb = 6.0f;
    float velToDrive = 0.45f;
    float tapeDust = 0.20f;
    float bitSrCrush = 0.20f;
    float driftLfo = 0.30f;

    // Page 3: Sallen-Key Filter parameters
    float filterCutoffHz = 2400.0f;
    float filterResonance = 0.35f;
    float railSag = 0.25f;
    float filterEnvAmount = 0.40f;
    float lpBpMorph = 0.0f;
    float filterKeyTrack = 0.25f;

    // Page 4: Amp ADSR parameters
    float ampAttackSec = 0.25f;
    float ampDecaySec = 0.80f;
    float ampSustainLevel = 0.75f;
    float ampReleaseSec = 1.40f;

    // Page 5: Filter ADSR parameters
    float filterAttackSec = 0.15f;
    float filterDecaySec = 1.10f;
    float filterSustainLevel = 0.25f;
    float filterReleaseSec = 1.20f;

    // Page 6: Voice parameters
    float glideTimeSec = 0.0f;
    float volumeMult = 1.0f;

    // Voice note, glide & ADSR state
    bool hasPlayedAnyNote = false;
    float currentGlideNote = 60.0f;
    float targetGlideNote = 60.0f;
    float noteVelocity = 1.0f;

    AdsrStage ampEnvStage = AdsrStage::kIdle;
    float ampEnv = 0.0f;
    AdsrStage filterEnvStage = AdsrStage::kIdle;
    float filterEnv = 0.0f;

    // Sample transport, sub-osc & fallback oscillator state (split int+float for VFPv5-sp-d16)
    uint32_t sampleFrameIdx = 0u;
    float sampleFrac = 0.0f;
    float subOscPhase = 0.0f;
    float fallbackPhaseA = 0.0f;
    float fallbackPhaseB = 0.0f;
    float fallbackSubPhase = 0.0f;

    // Tape Wow / Flutter / Drift LFO phases
    float wowPhaseA = 0.0f;
    float wowPhaseB = 0.0f;
    float flutterPhase = 0.0f;
    float driftPhase = 0.0f;

    // Nonlinear tape & filter states
    float slewState = 0.0f;
    float dcPrevIn = 0.0f;
    float dcPrevOut = 0.0f;
    float sagEnv = 0.0f;
    float skS1 = 0.0f;
    float skS2 = 0.0f;

    // Separate Tape Dust & Bit / SR Crush states
    float dustPopEnv = 0.0f;
    float dustPopSign = 1.0f;
    int crushHoldCounter = 0;
    float crushHeldSample = 0.0f;
    uint32_t noiseState = 0x51A7C3E1u;

    std::array<float, kAudioBufferSize> lastGraphSamples{};
};

} // namespace polysynth

PSYN_REGISTER_CPP_VOICE(polysynth::OxideSynthVoice)
