/*
 * Copyright (C) 2019 The Android Open Source Project
 *               2024-2025 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "Sensor.h"

#include "TouchInput.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <utils/Log.h>

#include <cerrno>
#include <utility>

namespace android::hardware::sensors::V2_1::subhal::implementation {

using ::android::base::unique_fd;
using ::android::hardware::sensors::V1_0::SensorFlagBits;

namespace {
constexpr char kDoubleTap[] = "/proc/touchpanel/double_tap_enable";
constexpr char kFingerprintWake[] = "/proc/touchpanel/fp_wake_enable";
constexpr int kRetryMs = 1000;
}  // namespace

bool Sensor::setGestureEnabled(bool enable) const {
    // The fingerprint HAL owns fp_enable for the entire capture. Disarming
    // this one-shot sensor must not cut off Goodix during the doze pulse.
    const char* path = mGesture == Gesture::FingerprintDown ? kFingerprintWake : kDoubleTap;
    unique_fd fd(TEMP_FAILURE_RETRY(open(path, O_WRONLY | O_CLOEXEC)));
    return fd.get() >= 0 && TEMP_FAILURE_RETRY(write(fd.get(), enable ? "1" : "0", 1)) == 1;
}

Sensor::Sensor(int32_t handle, Gesture gesture, ISensorsEventCallback* callback)
    : mGesture(gesture), mCallback(callback), mWakeFd(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    LOG_ALWAYS_FATAL_IF(mWakeFd.get() < 0, "Failed to create sensor eventfd: %m");
    const bool udfps = gesture == Gesture::FingerprintDown;
    mSensorInfo.sensorHandle = handle;
    mSensorInfo.vendor = "The LineageOS Project";
    mSensorInfo.version = 1;
    mSensorInfo.minDelay = -1;
    mSensorInfo.maxRange = 2048.0f;
    mSensorInfo.resolution = 1.0f;
    mSensorInfo.flags = SensorFlagBits::ONE_SHOT_MODE | SensorFlagBits::WAKE_UP;
    mSensorInfo.name = udfps ? "UDFPS Sensor" : "Double Tap Sensor";
    mSensorInfo.type = static_cast<SensorType>(
            static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + (udfps ? 1 : 2));
    mSensorInfo.typeAsString = udfps ? "org.lineageos.sensor.udfps"
                                    : "org.lineageos.sensor.double_tap";
    mThread = std::thread(&Sensor::run, this);
}

Sensor::~Sensor() {
    // Ensure that lock is unlocked before calling mThread.join() or a
    // deadlock will occur.
    {
        std::lock_guard lock(mMutex);
        mStopping = true;
        mEnabled = false;
        updateInputLocked();
        wakeLocked();
    }
    mThread.join();
}

void Sensor::wakeLocked() {
    eventfd_t value = 1;
    TEMP_FAILURE_RETRY(write(mWakeFd.get(), &value, sizeof(value)));
}

bool Sensor::updateInputLocked() {
    const bool active = mEnabled && mMode == OperationMode::NORMAL;
    if (!active) {
        mInput.reset();
    } else if (!mInput) {
        // Preserve the first event and discard any queued before this activation.
        auto fd = op46b1::openInput();
        if (fd.get() < 0) return false;
        mInput = std::make_shared<unique_fd>(std::move(fd));
    }

    // The first write also clears a stale request after a service restart.
    if (mArmed != active) {
        if (!setGestureEnabled(active)) {
            mArmed.reset();
            mInput.reset();
            return false;
        }
        mArmed = active;
    }
    return true;
}

void Sensor::activate(bool enable) {
    std::lock_guard lock(mMutex);
    if (mEnabled == enable) return;
    mEnabled = enable;
    updateInputLocked();
    wakeLocked();
}

void Sensor::setOperationMode(OperationMode mode) {
    std::lock_guard lock(mMutex);
    if (mMode == mode) return;
    mMode = mode;
    updateInputLocked();
    wakeLocked();
}

Result Sensor::injectEvent(const Event& event) const {
    return event.sensorType == SensorType::ADDITIONAL_INFO ? Result::OK : Result::INVALID_OPERATION;
}

void Sensor::run() {
    std::unique_lock lock(mMutex);
    while (!mStopping) {
        const bool ready = updateInputLocked();
        auto input = mInput;
        pollfd fds[] = {{mWakeFd.get(), POLLIN, 0}, {input ? input->get() : -1, POLLIN, 0}};
        lock.unlock();
        int rc = TEMP_FAILURE_RETRY(poll(fds, 2, ready ? -1 : kRetryMs));
        lock.lock();
        if (rc < 0) {
            ALOGE("Wake sensor poll failed: %m");
            return;
        }
        if (fds[0].revents) {
            eventfd_t value;
            TEMP_FAILURE_RETRY(read(mWakeFd.get(), &value, sizeof(value)));
        }
        if (!input || input != mInput || !fds[1].revents) continue;
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            mInput.reset();
            continue;
        }

        input_event events[32];
        ssize_t bytes = TEMP_FAILURE_RETRY(read(input->get(), events, sizeof(events)));
        if (bytes < 0 && errno == EAGAIN) continue;
        if (bytes <= 0 || bytes % sizeof(input_event) != 0) {
            mInput.reset();
            continue;
        }
        for (size_t i = 0; i < static_cast<size_t>(bytes) / sizeof(input_event); ++i) {
            const auto& ev = events[i];
            if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                mInput.reset();
                break;
            }
            if (ev.type != EV_MSC || ev.code != MSC_GESTURE ||
                ev.value != static_cast<int>(mGesture)) continue;

            Event event{};
            event.timestamp = op46b1::timestampNs(ev);
            event.sensorHandle = mSensorInfo.sensorHandle;
            event.sensorType = mSensorInfo.type;
            if (mGesture == Gesture::FingerprintDown) {
                // Screen-off firmware reports a gesture, not touch coordinates.
                // Use the center from config_udfps_sensor_props.
                event.u.data[0] = 540;
                event.u.data[1] = 2034;
            }
            mEnabled = false;
            updateInputLocked();
            lock.unlock();
            mCallback->postEvents({event}, true);
            lock.lock();
            break;
        }
    }
}

}  // namespace android::hardware::sensors::V2_1::subhal::implementation
