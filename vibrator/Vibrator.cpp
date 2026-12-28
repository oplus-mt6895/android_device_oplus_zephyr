/*
 * SPDX-FileCopyrightText: 2025 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Vibrator.h"

#include <cutils/properties.h>
#include <inttypes.h>
#include <log/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unistd.h>

#include "aac_vibra_function.h"

#define RICHTAP_TICK_STRENGTH 69
#define RICHTAP_LIGHT_STRENGTH 80
#define RICHTAP_MEDIUM_STRENGTH 99
#define RICHTAP_STRONG_STRENGTH 100

#define RICHTAP_EFFECT_CLICK 4096
#define RICHTAP_EFFECT_DOUBLE_CLICK 4097
#define RICHTAP_EFFECT_HEAVY 4098

#define COMPOSE_DELAY_MAX_MS 1000
#define COMPOSE_SIZE_MAX 100

enum vibrationMode {
    MODE_NONE,
    MODE_TIMEOUT,
    MODE_PREBAKED,
    MODE_STREAM,
};

static vibrationMode sLastMode = MODE_NONE;
static std::mutex sComposeMutex;
static std::condition_variable sComposeCv;
static uint64_t sComposeSeq = 0;

static void cancelCompose() {
    {
        std::lock_guard<std::mutex> lock(sComposeMutex);
        ++sComposeSeq;
    }
    sComposeCv.notify_all();
}

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

static int32_t playPrebaked(uint32_t effectId, int32_t strength) {
    int32_t ret = aac_vibra_looper_prebaked_effect(effectId, strength);
    if (ret == 0) {
        aac_vibra_looper_stopPerformHe();
        ret = aac_vibra_looper_prebaked_effect(effectId, strength);
    }
    return ret;
}

static bool primitiveToEffectId(CompositePrimitive primitive, uint32_t* effectId) {
    switch (primitive) {
        case CompositePrimitive::CLICK:
        case CompositePrimitive::QUICK_RISE:
        case CompositePrimitive::QUICK_FALL:
        case CompositePrimitive::LIGHT_TICK:
        case CompositePrimitive::LOW_TICK:
            *effectId = RICHTAP_EFFECT_CLICK;
            return true;
        case CompositePrimitive::THUD:
        case CompositePrimitive::SLOW_RISE:
            *effectId = RICHTAP_EFFECT_HEAVY;
            return true;
        default:
            return false;
    }
}

Vibrator::Vibrator() {
    uint32_t deviceType = 0;

    int32_t ret = aac_vibra_init(&deviceType);
    if (ret) {
        ALOGE("AAC init failed: %d\n", ret);
        return;
    }

    aac_vibra_looper_start();

    ALOGI("AAC init success: %u\n", deviceType);
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                    IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_COMPOSE_EFFECTS;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    cancelCompose();

    bool ret = aac_vibra_looper_stopPerformHe();

    if (ret)
        ALOGW("No HE effects to stop!");

    ret = aac_vibra_off();
    if (ret) {
        ALOGE("AAC off failed: %d\n", ret);
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    cancelCompose();

    int32_t ret = aac_vibra_looper_on(timeoutMs);
    if (ret == 0 && timeoutMs > 0) {
        aac_vibra_looper_stopPerformHe();
        ret = aac_vibra_looper_on(timeoutMs);
    }
    if (ret < 0) {
        ALOGE("AAC on failed: %d\n", ret);
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    if (callback != nullptr) {
        std::thread([=] {
            usleep(ret * 1000);
            callback->onComplete();
        }).detach();
    }

    sLastMode = MODE_TIMEOUT;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength es,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    uint32_t effectId;
    int32_t strength;

    switch (es) {
        case EffectStrength::LIGHT:
            strength = RICHTAP_LIGHT_STRENGTH;
            break;
        case EffectStrength::MEDIUM:
            strength = RICHTAP_MEDIUM_STRENGTH;
            break;
        case EffectStrength::STRONG:
            strength = RICHTAP_STRONG_STRENGTH;
            break;
        default:
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    switch (effect) {
        case Effect::CLICK:
        case Effect::POP:
            effectId = RICHTAP_EFFECT_CLICK;
            break;
        case Effect::HEAVY_CLICK:
        case Effect::THUD:
            effectId = RICHTAP_EFFECT_HEAVY;
            break;
        case Effect::DOUBLE_CLICK:
            effectId = RICHTAP_EFFECT_DOUBLE_CLICK;
            break;
        case Effect::TICK:
        case Effect::TEXTURE_TICK:
            effectId = RICHTAP_EFFECT_CLICK;
            strength = std::min(strength, RICHTAP_TICK_STRENGTH);
            break;
        default:
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    cancelCompose();

    if (sLastMode == MODE_STREAM)
        aac_vibra_setAmplitude(0xFF);

    int32_t ret = playPrebaked(effectId, strength);
    if (ret < 0) {
        ALOGE("AAC perform failed: %d\n", ret);
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    if (callback != nullptr) {
        std::thread([=] {
            usleep(ret * 1000);
            callback->onComplete();
        }).detach();
    }

    *_aidl_return = ret;

    sLastMode = MODE_PREBAKED;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::CLICK, Effect::DOUBLE_CLICK, Effect::TICK,
                     Effect::THUD,  Effect::POP,          Effect::HEAVY_CLICK,
                     Effect::TEXTURE_TICK};

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    uint8_t tmp = (uint8_t)(amplitude * 0xff);

    int32_t ret = aac_vibra_setAmplitude(tmp);
    if (ret) {
        ALOGE("AAC set amplitude failed: %d\n", ret);
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_SERVICE_SPECIFIC));
    }

    sLastMode = MODE_STREAM;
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

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(
        std::vector<CompositePrimitive>* supported) {
    *supported = {CompositePrimitive::NOOP,       CompositePrimitive::CLICK,
                  CompositePrimitive::THUD,       CompositePrimitive::QUICK_RISE,
                  CompositePrimitive::SLOW_RISE,  CompositePrimitive::QUICK_FALL,
                  CompositePrimitive::LIGHT_TICK, CompositePrimitive::LOW_TICK};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* durationMs) {
    switch (primitive) {
        case CompositePrimitive::NOOP:
            *durationMs = 0;
            return ndk::ScopedAStatus::ok();
        case CompositePrimitive::THUD:
        case CompositePrimitive::SLOW_RISE:
            *durationMs = 28;
            return ndk::ScopedAStatus::ok();
        case CompositePrimitive::CLICK:
        case CompositePrimitive::QUICK_RISE:
        case CompositePrimitive::QUICK_FALL:
        case CompositePrimitive::LIGHT_TICK:
        case CompositePrimitive::LOW_TICK:
            *durationMs = 11;
            return ndk::ScopedAStatus::ok();
        default:
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.empty() || composite.size() > static_cast<size_t>(COMPOSE_SIZE_MAX)) {
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
    }

    for (const auto& entry : composite) {
        if (entry.delayMs < 0 || entry.delayMs > COMPOSE_DELAY_MAX_MS) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
        }
        if (!std::isfinite(entry.scale) || entry.scale < 0.0f || entry.scale > 1.0f) {
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));
        }
        if (entry.primitive != CompositePrimitive::NOOP) {
            uint32_t effectId = 0;
            if (!primitiveToEffectId(entry.primitive, &effectId)) {
                return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
            }
        }
    }

    uint64_t seq;
    {
        std::lock_guard<std::mutex> lock(sComposeMutex);
        seq = ++sComposeSeq;
    }
    sComposeCv.notify_all();

    if (sLastMode == MODE_STREAM)
        aac_vibra_setAmplitude(0xFF);

    sLastMode = MODE_PREBAKED;

    std::thread([composite, callback, seq] {
        for (const auto& entry : composite) {
            if (entry.delayMs > 0) {
                std::unique_lock<std::mutex> lock(sComposeMutex);
                if (sComposeCv.wait_for(lock, std::chrono::milliseconds(entry.delayMs),
                                        [seq] { return sComposeSeq != seq; })) {
                    break;
                }
            } else {
                std::lock_guard<std::mutex> lock(sComposeMutex);
                if (sComposeSeq != seq) {
                    break;
                }
            }

            if (entry.primitive == CompositePrimitive::NOOP) {
                continue;
            }

            uint32_t effectId = 0;
            if (!primitiveToEffectId(entry.primitive, &effectId)) {
                break;
            }

            int32_t strength = std::clamp(
                    static_cast<int32_t>(std::lround(entry.scale * 100.0f)), 1, 100);
            int32_t durationMs = playPrebaked(effectId, strength);
            if (durationMs < 0) {
                ALOGE("AAC compose effect %" PRIu32 " failed: %d\n", effectId, durationMs);
                break;
            }

            if (durationMs > 0) {
                std::unique_lock<std::mutex> lock(sComposeMutex);
                if (sComposeCv.wait_for(lock, std::chrono::milliseconds(durationMs),
                                        [seq] { return sComposeSeq != seq; })) {
                    break;
                }
            }
        }

        if (callback != nullptr) {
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

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* resonantFreqHz __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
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
