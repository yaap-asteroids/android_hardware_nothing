/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Vibrator.h"

#include <cutils/properties.h>
#include <inttypes.h>
#include <log/log.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

#include <android-base/properties.h>

#include "aac_vibra_function.h"
#include "ics_haptic_function.h"

#define RICHTAP_JND_EFFECT_CLICK 12296
#define RICHTAP_JND_EFFECT_TICK 12297
#define RICHTAP_STRENGTH_MAX 100

#define DOUBLE_CLICK_GAP_MS 70
#define DOUBLE_CLICK_DURATION_MS 88

#define SFDC_F0_MIN 50.0f
#define SFDC_F0_MAX 500.0f

#define HE_V1_VERSION 1
#define HE_V1_TYPE_TRANSIENT 0x1001
#define HE_V1_INTENSITY 100
#define HE_V1_FREQUENCY 65

#define COMPOSE_DELAY_MAX_MS 1000
#define COMPOSE_SIZE_MAX 16
// Perceptual gain curve and minimum gain floor to overcome LRA stiction.
#define GAIN_MIN 0x38
#define GAIN_MAX 0xff
#define GAIN_GAMMA 1.15f

#define PRIMITIVE_CLICK_MS 18
#define PRIMITIVE_TICK_MS 12

// Continuous on() windows shorter than this are played as a plain transient.
#define ON_TRANSIENT_MAX_MS 40
// Ring-length windows (>= 700ms) get a rhythmic tap-pulse-hold pattern.
#define ON_RHYTHMIC_MIN_MS 700
// The framework sets the amplitude right after on(); wait this long for it.
#define ON_AMPLITUDE_WAIT_MS 5

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

static std::atomic<uint32_t> gComposeGen{0};
static std::atomic<uint32_t> gPerformGen{0};

// on() only arms a pending window; the following setAmplitude() plays it at
// the amplitude the framework scaled for the user's intensity setting.
static std::mutex gOnLock;
static uint32_t gOnGen = 0;
static int32_t gOnPendingMs = 0;
static float gAmplitude = 1.0f;
static bool gSfdcReady = false;

static void sfdcF0Callback(float f0) {
    ALOGD("sfdc f0 update: %.1f", f0);
}

static bool primitiveToEffect(CompositePrimitive p, uint32_t* id, int32_t* durationMs) {
    switch (p) {
        case CompositePrimitive::CLICK:
        case CompositePrimitive::THUD:
            *id = RICHTAP_JND_EFFECT_CLICK;
            *durationMs = PRIMITIVE_CLICK_MS;
            return true;
        case CompositePrimitive::LIGHT_TICK:
        case CompositePrimitive::LOW_TICK:
            *id = RICHTAP_JND_EFFECT_TICK;
            *durationMs = PRIMITIVE_TICK_MS;
            return true;
        default:
            return false;
    }
}

// Map a 0..1 level to RichTap prebaked strength tiers:
// libaacvibrator quantizes strength into 0 (<70), 1 (70..89), and 2 (>=90).
static int32_t levelToStrength(float level) {
    level = std::clamp(level, 0.0f, 1.0f);
    if (level <= 0.0f) return 0;
    if (level <= 0.38f) return 45;
    if (level <= 0.72f) return 78;
    return RICHTAP_STRENGTH_MAX;
}

// All discrete EffectStrength levels use full RichTap tier 2; LIGHT keeps
// full pre-curve drive while MEDIUM uses continuous gain scaling below.
static int32_t effectStrengthToStrength(EffectStrength es __unused) {
    return RICHTAP_STRENGTH_MAX;
}

// Continuous perceptual gain scaling factor for EffectStrength.
static float effectStrengthToScale(EffectStrength es) {
    switch (es) {
        case EffectStrength::MEDIUM: return 0.78f;
        case EffectStrength::LIGHT:
        case EffectStrength::STRONG:
        default:                     return 1.0f;
    }
}

// Map a 0..1 level onto [GAIN_MIN..GAIN_MAX] with a mild perceptual curve so
// low settings stay crisp above LRA stiction while keeping step separation clear.
static uint8_t levelToGain(float level) {
    level = std::clamp(level, 0.0f, 1.0f);
    if (level <= 0.0f) {
        return 0;
    }
    float scaled = GAIN_MIN + (GAIN_MAX - GAIN_MIN) * powf(level, GAIN_GAMMA);
    return static_cast<uint8_t>(std::clamp<long>(std::lround(scaled), 1, GAIN_MAX));
}

static int32_t setGain(uint8_t gain) {
    aac_vibra_dynamic_scale(gain);
    return aac_vibra_setAmplitude(gain);
}

// Play a prebaked transient with an explicit RichTap tier strength and scaled
// hardware gain so both waveform envelope and LRA drive track the target feel.
static int32_t playTransient(uint32_t id, int32_t strength, float gainLevel) {
    setGain(levelToGain(gainLevel));
    return aac_vibra_looper_prebaked_effect(id, strength);
}

static void updateF0() {
    if (!gSfdcReady) {
        return;
    }

    static const int32_t he[5] = {HE_V1_VERSION, HE_V1_TYPE_TRANSIENT, 0, HE_V1_INTENSITY,
                                  HE_V1_FREQUENCY};
    float f0;

    if (sfdc_calibrate(he, 5) >= 0) {
        f0 = sfdc_get_transient_fc();
    } else {
        f0 = sfdc_get_continuous_f0();
    }

    if (f0 >= SFDC_F0_MIN && f0 <= SFDC_F0_MAX) {
        aac_vibra_setting_f0(0, f0);
    }
}

// Continuous line mode has no transient calibration of its own; driving it at
// the transient-tuned frequency puts the LRA off resonance and makes its
// output weak. Re-seed the plain continuous f0 before every continuous play.
static void updateContinuousF0() {
    if (!gSfdcReady) {
        return;
    }

    float f0 = sfdc_get_continuous_f0();

    if (f0 < SFDC_F0_MIN || f0 > SFDC_F0_MAX) {
        f0 = sfdc_get_manufactory_f0();
    }

    if (f0 >= SFDC_F0_MIN && f0 <= SFDC_F0_MAX) {
        aac_vibra_setting_f0(0, f0);
    }
}

static void playContinuousWindow(int32_t durationMs, float amplitude) {
    updateContinuousF0();
    setGain(levelToGain(amplitude));
    int32_t ret = aac_vibra_looper_on(durationMs);
    if (ret < 0) {
        ALOGE("AAC on hold failed: %d\n", ret);
    }
}

static bool readAmplitudeIfActive(uint32_t gen, float* amplitude = nullptr) {
    std::lock_guard<std::mutex> lock(gOnLock);
    if (gOnGen != gen) return false;
    if (amplitude != nullptr) *amplitude = gAmplitude;
    return true;
}

static bool sleepOrCanceled(int32_t ms, uint32_t gen) {
    // Poll in 10ms slices so off() or a new on() aborts promptly without waiting out the gap.
    for (int32_t elapsed = 0; elapsed < ms; elapsed += 10) {
        usleep(std::min(10, ms - elapsed) * 1000);
        if (!readAmplitudeIfActive(gen)) return false;
    }
    return true;
}

// Short windows play as a crisp transient click; medium windows hold cleanly;
// ring-length windows (>= 700ms) play a rhythmic tap-pulse-hold on a worker
// thread with clean gaps so RichTap never drops queued looper_on calls.
static void playOnWindow(int32_t timeoutMs, float amplitude, uint32_t gen) {
    if (timeoutMs <= ON_TRANSIENT_MAX_MS) {
        playTransient(RICHTAP_JND_EFFECT_CLICK, levelToStrength(amplitude), amplitude);
        return;
    }

    if (timeoutMs < ON_RHYTHMIC_MIN_MS) {
        playContinuousWindow(static_cast<int32_t>(timeoutMs * 1.10f), amplitude);
        return;
    }

    std::thread([timeoutMs, gen] {
        // 80ms tap + 70ms gap + 200ms pulse + 70ms gap = 420ms, then hold the rest.
        static constexpr int32_t kSteps[][2] = {{80, 150}, {200, 270}};
        int32_t usedMs = 0;
        float amp;
        for (const auto& step : kSteps) {
            if (!readAmplitudeIfActive(gen, &amp)) return;
            playContinuousWindow(step[0], amp);
            if (!sleepOrCanceled(step[1], gen)) return;
            usedMs += step[1];
        }

        if (!readAmplitudeIfActive(gen, &amp)) return;
        playContinuousWindow(static_cast<int32_t>((timeoutMs - usedMs) * 1.10f), amp);
    }).detach();
}

Vibrator::Vibrator() {
    uint32_t deviceType = 0;

    std::string devicePath = ::android::base::GetProperty("vendor.vibrator.device", "");
    if (!devicePath.empty()) {
        setenv("RICHTAP_DEVICE_PATH", devicePath.c_str(), 1);
    } else {
        ALOGE("No vibrator device set!");
    }

    int32_t ret = aac_vibra_init(&deviceType);
    if (ret) {
        ALOGE("AAC init failed: %d\n", ret);
        return;
    }

    aac_vibra_looper_start();

    if (sfdc_initialize(sfdcF0Callback) < 0) {
        ALOGW("sfdc init failed, running without f0 tracking\n");
    } else {
        gSfdcReady = true;
        float f0 = sfdc_get_manufactory_f0();
        if (f0 >= SFDC_F0_MIN && f0 <= SFDC_F0_MAX) {
            aac_vibra_setting_f0(0, f0);
            ALOGI("seeded manufactory f0: %.1f\n", f0);
        }
    }

    ALOGI("AAC init success: %u\n", deviceType);
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                    IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_COMPOSE_EFFECTS |
                    IVibrator::CAP_GET_RESONANT_FREQUENCY;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    ++gPerformGen;
    ++gComposeGen;
    {
        std::lock_guard<std::mutex> lock(gOnLock);
        ++gOnGen;
        gOnPendingMs = 0;
    }
    if (!aac_vibra_looper_stopPerformHe()) {
        ALOGE("AAC stop failed\n");
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (timeoutMs <= 0) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
    }

    uint32_t gen;
    {
        std::lock_guard<std::mutex> lock(gOnLock);
        gen = ++gOnGen;
        gOnPendingMs = timeoutMs;
    }

    // Fallback for callers that never follow up with setAmplitude().
    std::thread([=] {
        usleep(ON_AMPLITUDE_WAIT_MS * 1000);
        float amplitude;
        {
            std::lock_guard<std::mutex> lock(gOnLock);
            if (gOnGen != gen || gOnPendingMs == 0) return;
            gOnPendingMs = 0;
            amplitude = gAmplitude;
        }
        playOnWindow(timeoutMs, amplitude, gen);
    }).detach();

    if (callback != nullptr) {
        std::thread([=] {
            usleep(timeoutMs * 1000);
            callback->onComplete();
        }).detach();
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength es,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    uint32_t id;
    float weight;

    // Keep the effects distinct like Pixel tuning: ticks are the lighter
    // tick waveform, clicks use full drive so the light, medium and hard settings
    // have the most room between them.
    switch (effect) {
        case Effect::TICK:
            id = RICHTAP_JND_EFFECT_TICK;
            weight = 0.68f;
            break;
        case Effect::TEXTURE_TICK:
            id = RICHTAP_JND_EFFECT_TICK;
            weight = 0.52f;
            break;
        case Effect::CLICK:
        case Effect::DOUBLE_CLICK:
            id = RICHTAP_JND_EFFECT_CLICK;
            weight = 1.0f;
            break;
        case Effect::POP:
            id = RICHTAP_JND_EFFECT_CLICK;
            weight = 0.76f;
            break;
        case Effect::THUD:
            id = RICHTAP_JND_EFFECT_CLICK;
            weight = 0.95f;
            break;
        case Effect::HEAVY_CLICK:
            id = RICHTAP_JND_EFFECT_CLICK;
            weight = 1.0f;
            break;
        default:
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    const int32_t tierStrength = effectStrengthToStrength(es);
    const float strengthScale = effectStrengthToScale(es);
    const float gainLevel = weight * strengthScale;
    const uint32_t gen = ++gPerformGen;

    updateF0();

    int32_t ret = playTransient(id, tierStrength, gainLevel);
    if (ret < 0) {
        ALOGE("AAC perform failed: %d\n", ret);
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    if (effect == Effect::DOUBLE_CLICK) {
        std::thread([=] {
            usleep(DOUBLE_CLICK_GAP_MS * 1000);
            if (gPerformGen.load() != gen) return;
            playTransient(id, tierStrength, strengthScale);
        }).detach();
        ret = DOUBLE_CLICK_DURATION_MS;
    }

    if (callback != nullptr) {
        std::thread([=] {
            usleep(ret * 1000);
            callback->onComplete();
        }).detach();
    }

    *_aidl_return = ret;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::CLICK, Effect::DOUBLE_CLICK, Effect::TICK,        Effect::THUD,
                     Effect::POP,   Effect::HEAVY_CLICK,  Effect::TEXTURE_TICK};

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (amplitude <= 0.0f || amplitude > 1.0f) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
    }

    int32_t pendingMs;
    uint32_t gen;
    {
        std::lock_guard<std::mutex> lock(gOnLock);
        gAmplitude = amplitude;
        pendingMs = gOnPendingMs;
        gen = gOnGen;
        gOnPendingMs = 0;
    }

    if (pendingMs > 0) {
        playOnWindow(pendingMs, amplitude, gen);
        return ndk::ScopedAStatus::ok();
    }

    int32_t ret = setGain(levelToGain(amplitude));
    if (ret) {
        ALOGE("AAC set amplitude failed: %d\n", ret);
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool enabled __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* maxDelayMs) {
    *maxDelayMs = COMPOSE_DELAY_MAX_MS;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = COMPOSE_SIZE_MAX;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* supported) {
    *supported = {CompositePrimitive::NOOP, CompositePrimitive::CLICK, CompositePrimitive::THUD,
                  CompositePrimitive::LIGHT_TICK, CompositePrimitive::LOW_TICK};

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* durationMs) {
    uint32_t id;

    if (primitive == CompositePrimitive::NOOP) {
        *durationMs = 0;
        return ndk::ScopedAStatus::ok();
    }

    if (!primitiveToEffect(primitive, &id, durationMs)) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.empty() || composite.size() > COMPOSE_SIZE_MAX) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
    }

    for (const auto& e : composite) {
        uint32_t id;
        int32_t ms;

        if (e.delayMs < 0 || e.delayMs > COMPOSE_DELAY_MAX_MS || e.scale < 0.0f ||
            e.scale > 1.0f) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
        }
        if (e.primitive != CompositePrimitive::NOOP && !primitiveToEffect(e.primitive, &id, &ms)) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
        }
    }

    uint32_t gen = ++gComposeGen;
    std::thread([=] {
        updateF0();
        for (const auto& e : composite) {
            uint32_t id;
            int32_t ms;

            if (gComposeGen.load() != gen) return;
            if (e.delayMs > 0) {
                usleep(e.delayMs * 1000);
                if (gComposeGen.load() != gen) return;
            }
            if (!primitiveToEffect(e.primitive, &id, &ms)) continue;
            playTransient(id, levelToStrength(e.scale), e.scale);
            usleep(ms * 1000);
        }
        if (callback != nullptr && gComposeGen.load() == gen) {
            callback->onComplete();
        }
    }).detach();

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(
        std::vector<Effect>* _aidl_return __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t id __unused, Effect effect __unused,
                                            EffectStrength strength __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t id __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* resonantFreqHz) {
    if (!gSfdcReady) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_STATE));
    }

    float f0 = sfdc_get_continuous_f0();
    if (f0 < SFDC_F0_MIN || f0 > SFDC_F0_MAX) {
        f0 = sfdc_get_manufactory_f0();
    }
    if (f0 < SFDC_F0_MIN || f0 > SFDC_F0_MAX) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_STATE));
    }

    *resonantFreqHz = f0;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getQFactor(float* qFactor __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* freqResolutionHz __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* freqMinimumHz __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* _aidl_return __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* durationMs __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* maxSize __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* supported __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& composite __unused,
                                         const std::shared_ptr<IVibratorCallback>& callback
                                                 __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
