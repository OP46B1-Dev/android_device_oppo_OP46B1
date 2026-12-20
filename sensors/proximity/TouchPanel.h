// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <android-base/unique_fd.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace op46b1 {

enum class Power { Unknown, Off, Doze, On };

class TouchPanel {
  public:
    using ScreenCallback = std::function<void()>;
    using EventCallback = std::function<void(bool near, int64_t bootTimeNs)>;

    TouchPanel(ScreenCallback onScreen, EventCallback onEvent);
    ~TouchPanel();

    // Callbacks run on the worker. Both callbacks may call setEnabled().
    bool start();
    bool setEnabled(bool enabled);
    // Schedule a fresh screen callback on the worker.
    void refresh();
    void refreshAt(std::chrono::steady_clock::time_point deadline);
    // Retry an unsuccessful backend operation without calling into the HAL inline.
    void requestRetry();
    bool isDisplayOn() const;
    Power power() const;
    std::chrono::milliseconds wakeGrace() const;
    // Call without holding locks required by the callbacks.
    void stop();

  private:
    using Input = std::shared_ptr<android::base::unique_fd>;

    void monitor();
    bool readInput(const Input& input);
    void wakeLocked();

    const ScreenCallback mOnScreen;
    const EventCallback mOnEvent;
    std::mutex mLifecycleMutex;
    mutable std::mutex mMutex;
    std::thread mThread;
    android::base::unique_fd mWakeFd;
    Input mInput;
    bool mRunning = false;
    bool mDisplayReady = false;
    bool mOffline = false;
    bool mRefresh = false;
    std::optional<std::chrono::steady_clock::time_point> mRetryAt;
};

}  // namespace op46b1
