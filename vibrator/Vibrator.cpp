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
#include <iterator>
#include <thread>

#include "aac_vibra_function.h"

#define RICHTAP_LIGHT_STRENGTH 82
#define RICHTAP_MEDIUM_STRENGTH 91
#define RICHTAP_STRONG_STRENGTH 100

enum vibrationMode {
    MODE_NONE,
    MODE_TIMEOUT,
    MODE_PREBAKED,
    MODE_STREAM,
    MODE_COMPOSE,
};

static vibrationMode sLastMode = MODE_NONE;

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

static constexpr int32_t kComposeDelayMaxMs = 1000;
static constexpr int32_t kComposeSizeMax = 256;
static constexpr std::chrono::milliseconds kInterruptProtectTime(30);
static constexpr float kComposeMinAmplitude = 38.0f;
static constexpr float kComposeMaxAmplitude = 255.0f;
static constexpr uint32_t kEnvelopeLen = 12;

struct Primitive {
    CompositePrimitive id;
    int32_t durationMs;
    uint32_t effectId;
    int32_t strength;
    int32_t envelope[kEnvelopeLen];
};

static constexpr Primitive kPrimitives[] = {
    {CompositePrimitive::NOOP, 0, 0, 0, {}},
    {CompositePrimitive::CLICK, 18, 0x3007, 100, {}},
    {CompositePrimitive::THUD, 23, 0x3001, 100, {}},
    {CompositePrimitive::SPIN, 150, 0, 0, {0, 0, 0, 50, 40, 0, 110, 100, 0, 150, 0, 0}},
    {CompositePrimitive::QUICK_RISE, 150, 0, 0, {0, 0, 0, 80, 30, 0, 135, 100, 0, 150, 0, 0}},
    {CompositePrimitive::SLOW_RISE, 500, 0, 0, {0, 0, 0, 300, 30, 0, 480, 100, 0, 500, 0, 0}},
    {CompositePrimitive::QUICK_FALL, 100, 0, 0, {0, 0, 0, 15, 100, 0, 55, 30, 0, 100, 0, 0}},
    {CompositePrimitive::LIGHT_TICK, 11, 0x1000, 100, {}},
    {CompositePrimitive::LOW_TICK, 22, 0x3001, 60, {}},
};

static const Primitive* findPrimitive(CompositePrimitive id) {
    auto it = std::find_if(std::begin(kPrimitives), std::end(kPrimitives),
                           [id](const Primitive& p) { return p.id == id; });
    return it == std::end(kPrimitives) ? nullptr : it;
}

static void playPrimitive(const Primitive& primitive, float scale) {
    aac_vibra_setAmplitude(static_cast<uint8_t>(
            kComposeMinAmplitude + scale * (kComposeMaxAmplitude - kComposeMinAmplitude)));

    int32_t ret = primitive.effectId
                          ? aac_vibra_looper_prebaked_effect(primitive.effectId, primitive.strength)
                          : aac_vibra_looper_envelope(primitive.envelope, kEnvelopeLen, false);
    if (ret <= 0)
        ALOGE("AAC primitive %d failed: %d\n", static_cast<int>(primitive.id), ret);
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
    cancelComposition();

    bool ret = aac_vibra_looper_stopPerformHe();
    mLastStopTime = std::chrono::steady_clock::now();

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
    cancelComposition();

    if (sLastMode == MODE_COMPOSE)
        aac_vibra_setAmplitude(0xFF);

    int32_t ret = aac_vibra_looper_on(timeoutMs);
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

#ifdef USE_RICHTAP_EFFECT_REMAP
std::optional<uint32_t> mapEffectToPrebakedId(Effect effect) {
    switch (effect) {
        case Effect::CLICK:
        case Effect::DOUBLE_CLICK:
        case Effect::TICK:
            return static_cast<uint32_t>(effect) + 0x1000;

        case Effect::THUD:
        case Effect::POP:
        case Effect::HEAVY_CLICK:
            return static_cast<uint32_t>(effect) + 0x3002;

        default:
            return std::nullopt;
    }
}
#endif

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength es,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    int32_t strength;

    if (effect == Effect::TICK || effect == Effect::CLICK)
         effect = Effect::THUD;

    if (effect < Effect::CLICK || effect > Effect::HEAVY_CLICK)
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));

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

    cancelComposition();

    if (sLastMode == MODE_STREAM || sLastMode == MODE_COMPOSE)
        aac_vibra_setAmplitude(0xFF);

#ifdef USE_RICHTAP_EFFECT_REMAP
    auto mappedEffect = mapEffectToPrebakedId(effect);
    if (!mappedEffect.has_value()) {
        ALOGE("Unsupported effect: %d", static_cast<int>(effect));
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    ALOGD("Performing effect_id=0x%x (mapped from %d), strength=%d",
          mappedEffect.value(), static_cast<int>(effect), strength);

    int32_t ret = aac_vibra_looper_prebaked_effect(mappedEffect.value(), strength);
#else
    int32_t ret = aac_vibra_looper_prebaked_effect(static_cast<uint32_t>(effect), strength);
#endif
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
                     Effect::THUD,  Effect::POP,          Effect::HEAVY_CLICK};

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
    *maxDelayMs = kComposeDelayMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = kComposeSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* supported) {
    supported->clear();
    for (const auto& primitive : kPrimitives)
        supported->push_back(primitive.id);

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive id, int32_t* durationMs) {
    const Primitive* primitive = findPrimitive(id);
    if (primitive == nullptr)
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));

    *durationMs = primitive->durationMs;
    return ndk::ScopedAStatus::ok();
}

uint32_t Vibrator::cancelComposition() {
    std::lock_guard<std::mutex> lock(mComposeMutex);
    mComposeCv.notify_all();
    return ++mComposeId;
}

void Vibrator::playComposition(uint32_t id, std::chrono::steady_clock::time_point deadline,
                               const std::vector<CompositeEffect>& composite) {
    std::unique_lock<std::mutex> lock(mComposeMutex);
    auto cancelled = [this, id] { return mComposeId != id; };

    for (const auto& effect : composite) {
        const Primitive& primitive = *findPrimitive(effect.primitive);

        deadline += std::chrono::milliseconds(effect.delayMs);
        if (mComposeCv.wait_until(lock, deadline, cancelled))
            return;

        if (primitive.id != CompositePrimitive::NOOP)
            playPrimitive(primitive, effect.scale);

        deadline += std::chrono::milliseconds(primitive.durationMs);
    }

    mComposeCv.wait_until(lock, deadline, cancelled);
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.size() > kComposeSizeMax)
        return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));

    for (const auto& effect : composite) {
        if (effect.delayMs > kComposeDelayMaxMs || effect.scale < 0.0f || effect.scale > 1.0f)
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_ILLEGAL_ARGUMENT));

        if (findPrimitive(effect.primitive) == nullptr)
            return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
    }

    uint32_t id = cancelComposition();
    auto start = std::max(std::chrono::steady_clock::now(), mLastStopTime + kInterruptProtectTime);
    sLastMode = MODE_COMPOSE;

    std::thread([this, id, start, composite, callback] {
        playComposition(id, start, composite);
        if (callback != nullptr)
            callback->onComplete();
    }).detach();

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return __unused) {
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
                                         const std::shared_ptr<IVibratorCallback>& callback __unused) {
    return ndk::ScopedAStatus(AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION));
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
