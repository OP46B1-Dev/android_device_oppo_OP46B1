// SPDX-License-Identifier: Apache-2.0
#include "FusionLight.h"

#include "../fusionlight/PanelProfile.h"

#include <aidl/vendor/oplus/hardware/fusionlight/IFusionLight.h>
#include <android/binder_manager.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <string>

namespace op46b1 {
namespace {

using aidl::vendor::oplus::hardware::fusionlight::IFusionLight;
using namespace std::chrono_literals;

constexpr char kBacklight[] =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/als_backlight";
constexpr auto kPeriod = 100ms;
constexpr int64_t kMaxAgeNs = 300'000'000;

int64_t bootTimeNs() {
    timespec ts{};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
}

int backlight() {
    int fd = TEMP_FAILURE_RETRY(open(kBacklight, O_RDONLY | O_CLOEXEC));
    if (fd < 0) return 0;
    char text[16];
    ssize_t n = TEMP_FAILURE_RETRY(read(fd, text, sizeof(text)));
    close(fd);
    int dbv = 0;
    if (n <= 0 || std::from_chars(text, text + n, dbv).ec != std::errc{}) return 0;
    return dbv >= -1 && dbv <= 1023 ? dbv : 0;
}

}  // namespace

FusionLight::FusionLight() : mThread(&FusionLight::run, this) {}

FusionLight::~FusionLight() {
    {
        std::lock_guard lock(mMutex);
        mStopping = true;
        mChanged.notify_one();
    }
    mThread.join();
}

void FusionLight::setEnabled(bool enabled) {
    std::lock_guard lock(mMutex);
    if (mEnabled == enabled) return;
    mEnabled = enabled;
    ++mGeneration;
    mHistory.fill({});
    mLastLux.reset();
    mChanged.notify_one();
}

void FusionLight::run() {
    const std::string name = std::string(IFusionLight::descriptor) + "/default";
    std::shared_ptr<IFusionLight> sampler;
    std::unique_lock lock(mMutex);
    while (!mStopping) {
        mChanged.wait(lock, [&] { return mEnabled || mStopping; });
        if (mStopping) break;

        const auto generation = mGeneration;
        lock.unlock();
        const auto start = std::chrono::steady_clock::now();
        const int dbv = backlight();
        Sample sample;
        sample.fingerprint = dbv == -1;
        if (dbv > 0) {
            if (!sampler) {
                sampler = IFusionLight::fromBinder(
                        ndk::SpAIBinder(AServiceManager_checkService(name.c_str())));
            }
            float level = -1;
            if (sampler && !sampler->getScreenLevel(&level).isOk()) {
                sampler.reset();
            } else if (level >= 0 && level <= 1) {
                // Brightness can ramp or switch to fingerprint HBM during capture.
                const int current = backlight();
                sample.fingerprint = current == -1;
                if (current > 0) sample.leakage = level * whiteLeakage(current);
            }
        }
        sample.timestamp = bootTimeNs();
        lock.lock();
        // An old capture cannot seed the next screen-on or HAL session.
        if (generation != mGeneration) continue;
        mHistory[mNext] = sample;
        mNext = (mNext + 1) % mHistory.size();
        auto delay = dbv > 0 && !sampler ? 1s : kPeriod;
        mChanged.wait_until(lock, start + delay,
                            [&] { return mStopping || generation != mGeneration; });
    }
}

float FusionLight::correct(int64_t timestamp, float lux) {
    std::lock_guard lock(mMutex);
    if (!mEnabled || !std::isfinite(lux) || lux < 0) return lux;

    // STK2x2x reports lux, not the raw RGB channels of newer Oplus sensors.
    // Match by BOOTTIME so queued events never use a newer display frame.
    const Sample* match = nullptr;
    for (const auto& sample : mHistory) {
        if (sample.timestamp > 0 && sample.timestamp <= timestamp &&
            (!match || sample.timestamp > match->timestamp))
            match = &sample;
    }
    if (match && timestamp - match->timestamp <= kMaxAgeNs) {
        // The fingerprint mask is inserted by SDE after composition.
        if (match->fingerprint) return mLastLux.value_or(lux);
        lux = std::max(0.0f, lux - match->leakage);
    }
    mLastLux = lux;
    return lux;
}

}  // namespace op46b1
