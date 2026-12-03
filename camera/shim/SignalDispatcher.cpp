/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "OPlusCameraShim"

#include "SignalDispatcher.h"

#include <android/log.h>
#include <vendor/oplus/hardware/camera/signal/1.0/ICameraSignal.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace oplus::camera::shim {

using ::android::hardware::Return;
using ::android::sp;
using ::vendor::oplus::hardware::camera::signal::V1_0::CameraState;
using ::vendor::oplus::hardware::camera::signal::V1_0::ICameraSignal;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

class SignalDispatcher::Impl {
public:
    std::mutex lock;
    std::condition_variable condition;
    struct Entry {
        CameraSnapshot snapshot{};
        Clock::time_point due = Clock::time_point::max();
    };
    std::map<int32_t, Entry> cameras;
};

SignalDispatcher& SignalDispatcher::getInstance() {
    // camera.qcom is process-lifetime code. Keeping the dispatcher alive avoids
    // joining a worker from an unpredictable ELF destructor order at shutdown.
    static SignalDispatcher* const instance = new SignalDispatcher;
    return *instance;
}

SignalDispatcher::SignalDispatcher() : mImpl(new Impl) {
    std::thread([this] { run(); }).detach();
}

void SignalDispatcher::submit(const CameraSnapshot& snapshot) {
    {
        std::lock_guard<std::mutex> guard(mImpl->lock);
        auto& entry = mImpl->cameras[snapshot.cameraId];
        if (snapshot.sessionId < entry.snapshot.sessionId ||
            (snapshot.sessionId == entry.snapshot.sessionId &&
             snapshot.sequence <= entry.snapshot.sequence)) {
            return;
        }
        entry.snapshot = snapshot;
        entry.due = std::min(entry.due, Clock::now());
    }
    mImpl->condition.notify_one();
}

void SignalDispatcher::run() {
    sp<ICameraSignal> service;
    std::unique_lock<std::mutex> lock(mImpl->lock);
    for (;;) {
        auto next = std::min_element(mImpl->cameras.begin(), mImpl->cameras.end(),
                                     [](const auto& a, const auto& b) {
                                         return a.second.due < b.second.due;
                                     });
        if (next == mImpl->cameras.end() || next->second.due == Clock::time_point::max()) {
            mImpl->condition.wait(lock);
            continue;
        }
        const auto due = next->second.due;
        const auto now = Clock::now();
        if (now < due) {
            mImpl->condition.wait_until(lock, due);
            continue;
        }

        auto& entry = next->second;
        const CameraSnapshot snapshot = entry.snapshot;
        // Only active demands need heartbeats for the broker's 15s watchdog.
        // Each camera has its own deadline so activity on another ID cannot starve it.
        entry.due = snapshot.state == CameraState::IDLE ? Clock::time_point::max() : now + 5s;
        lock.unlock();
        if (service == nullptr) {
            service = ICameraSignal::tryGetService();
        }
        if (service != nullptr) {
            const Return<void> status = service->notifyCameraState(
                    snapshot.cameraId, snapshot.state, snapshot.sessionId, snapshot.sequence,
                    snapshot.configurationId);
            if (!status.isOk()) {
                __android_log_print(ANDROID_LOG_WARN, LOG_TAG, "camera signal transaction failed: %s",
                                    status.description().c_str());
                service.clear();
            }
        }
        if (service == nullptr) {
            std::this_thread::sleep_for(250ms);
        }
        lock.lock();
        if (service == nullptr) {
            // Retry the latest state, including a final IDLE, after an outage.
            entry.due = std::min(entry.due, Clock::now());
        }
    }
}

}  // namespace oplus::camera::shim
