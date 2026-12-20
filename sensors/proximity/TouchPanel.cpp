// SPDX-License-Identifier: Apache-2.0
#include "TouchPanel.h"

#include "../TouchInput.h"

#include <fcntl.h>
#include <linux/input.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <algorithm>
#include <string_view>
#include <utility>

namespace op46b1 {
namespace {

using android::base::unique_fd;

constexpr char kDisplay[] = "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/panel_blank";
constexpr char kEnable[] = "/proc/touchpanel/fd_enable";
constexpr int kRetryMs = 1000;

unique_fd openDisplay() {
    return unique_fd(TEMP_FAILURE_RETRY(open(kDisplay, O_RDONLY | O_NONBLOCK | O_CLOEXEC)));
}

Power readPower(int fd) {
    char buf[16];
    ssize_t n = TEMP_FAILURE_RETRY(pread(fd, buf, sizeof(buf), 0));
    if (n <= 0) return Power::Unknown;
    std::string_view state(buf, n);
    if (state == "on\n") return Power::On;
    if (state == "doze\n") return Power::Doze;
    if (state == "off\n") return Power::Off;
    return Power::Unknown;
}

bool writeEnable(bool enabled) {
    unique_fd fd(TEMP_FAILURE_RETRY(open(kEnable, O_WRONLY | O_CLOEXEC)));
    return fd.get() >= 0 && TEMP_FAILURE_RETRY(write(fd.get(), enabled ? "1" : "0", 1)) == 1;
}

}  // namespace

TouchPanel::TouchPanel(ScreenCallback onScreen, EventCallback onEvent)
    : mOnScreen(std::move(onScreen)), mOnEvent(std::move(onEvent)) {}

TouchPanel::~TouchPanel() {
    stop();
}

bool TouchPanel::start() {
    std::lock_guard lifecycle(mLifecycleMutex);
    std::lock_guard lock(mMutex);
    if (mRunning) return true;
    mWakeFd.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (mWakeFd.get() < 0) return false;
    mDisplayReady = false;
    mRefresh = false;
    // A restarted sensors process may have left face detection armed.
    mOffline = !writeEnable(false);
    mRetryAt.reset();
    mRunning = true;
    mThread = std::thread(&TouchPanel::monitor, this);
    return true;
}

void TouchPanel::wakeLocked() {
    eventfd_t value = 1;
    TEMP_FAILURE_RETRY(write(mWakeFd.get(), &value, sizeof(value)));
}

void TouchPanel::refresh() {
    std::lock_guard lock(mMutex);
    if (mRunning) {
        mRefresh = true;
        wakeLocked();
    }
}

void TouchPanel::refreshAt(std::chrono::steady_clock::time_point deadline) {
    std::lock_guard lock(mMutex);
    if (mRunning && (!mRetryAt || deadline < *mRetryAt)) {
        mRetryAt = deadline;
        wakeLocked();
    }
}

void TouchPanel::requestRetry() {
    refreshAt(std::chrono::steady_clock::now() + std::chrono::milliseconds(kRetryMs));
}

void TouchPanel::stop() {
    std::lock_guard lifecycle(mLifecycleMutex);
    {
        std::lock_guard lock(mMutex);
        if (!mRunning) return;
        mRunning = false;
        mDisplayReady = false;
        mInput.reset();
        if (!writeEnable(false)) ALOGW("Could not disarm TP face detection at shutdown");
        wakeLocked();
    }
    mThread.join();
    mWakeFd.reset();
}

bool TouchPanel::isDisplayOn() const {
    // The ALS needs only a valid display state, even when TP proximity is offline.
    std::lock_guard lock(mMutex);
    return mDisplayReady && readPower(openDisplay().get()) == Power::On;
}

Power TouchPanel::power() const {
    std::lock_guard lock(mMutex);
    if (!mDisplayReady) return Power::Unknown;
    // A separate open avoids acknowledging a notification on the poll fd.
    auto snapshot = openDisplay();
    Power panel = readPower(snapshot.get());
    if (mOffline && (panel == Power::On || panel == Power::Off)) return Power::Unknown;
    return panel;
}

std::chrono::milliseconds TouchPanel::wakeGrace() const {
    // SystemUI can subscribe ~30 ms before DSI ON.
    return std::chrono::milliseconds(50);
}

bool TouchPanel::setEnabled(bool enabled) {
    std::lock_guard lock(mMutex);
    if (!mRunning) return !enabled;
    if (static_cast<bool>(mInput) == enabled) return true;
    if (enabled) {
        // Open a new evdev queue before arming: the driver can emit its first
        // MSC_RAW synchronously from the fd_enable write.
        auto input = openInput();
        if (input.get() >= 0 && writeEnable(true)) {
            mInput = std::make_shared<unique_fd>(std::move(input));
            mOffline = false;
        } else {
            if (!mOffline) ALOGW("Could not arm TP face detection");
            mOffline = true;
        }
    } else {
        mInput.reset();
        if (!writeEnable(false)) {
            ALOGW("Could not disarm TP face detection");
            mOffline = true;
        }
    }
    wakeLocked();
    return !mOffline;
}

bool TouchPanel::readInput(const Input& input) {
    input_event events[32];
    ssize_t n = TEMP_FAILURE_RETRY(read(input->get(), events, sizeof(events)));
    if (n < 0 && errno == EAGAIN) return true;
    if (n <= 0 || n % sizeof(input_event) != 0) return false;
    for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(input_event); ++i) {
        const auto& event = events[i];
        // MSC_RAW has no EVIOCG* snapshot. Re-arm the device after a dropped
        // queue so the driver supplies its initial sample again.
        if (event.type == EV_SYN && event.code == SYN_DROPPED) return false;
        if (event.type != EV_MSC || event.code != MSC_RAW) continue;
        // A deferred fd_enable request failed when the controller resumed.
        if (event.value == -1) return false;
        {
            std::lock_guard lock(mMutex);
            if (mInput != input) return true;
        }
        mOnEvent((event.value & 0xf) != 0, timestampNs(event));
    }
    return true;
}

void TouchPanel::monitor() {
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;

    unique_fd display;
    auto reconnect = Clock::now();
    bool notify = true;
    bool wasOffline = false;
    while (true) {
        Input input;
        bool offline;
        int timeout = -1;
        {
            std::lock_guard lock(mMutex);
            if (!mRunning) return;
            auto now = Clock::now();
            if (!mDisplayReady && now >= reconnect) {
                display = openDisplay();
                mDisplayReady = readPower(display.get()) != Power::Unknown;
                if (mDisplayReady) {
                    notify = true;
                } else {
                    display.reset();
                    reconnect = now + milliseconds(kRetryMs);
                }
            }

            input = mInput;
            offline = mOffline;
            if (std::exchange(mRefresh, false)) notify = true;
            if (mRetryAt && now >= *mRetryAt) {
                notify = true;
                mRetryAt.reset();
            }
            auto deadline = mRetryAt.value_or(Clock::time_point::max());
            if (!mDisplayReady) deadline = std::min(deadline, reconnect);
            if (offline) deadline = std::min(deadline, now + milliseconds(kRetryMs));
            if (deadline != Clock::time_point::max()) {
                timeout = std::chrono::ceil<milliseconds>(deadline - now).count();
            }
        }
        if (notify || offline != wasOffline) {
            notify = false;
            wasOffline = offline;
            mOnScreen();
            // Routing may have replaced the input queue or scheduled a deadline.
            continue;
        }

        pollfd fds[] = {{mWakeFd.get(), POLLIN, 0}, {display.get(), POLLPRI, 0},
                        {input ? input->get() : -1, POLLIN, 0}};
        int rc = TEMP_FAILURE_RETRY(poll(fds, 3, timeout));
        if (rc < 0) {
            ALOGE("TP monitor poll failed: %m");
            std::this_thread::sleep_for(milliseconds(kRetryMs));
            continue;
        }
        if (rc == 0 && offline) {
            std::lock_guard lock(mMutex);
            if (mRunning && mOffline && writeEnable(false) && openInput().get() >= 0) {
                mOffline = false;
            }
        }
        if (fds[0].revents) {
            eventfd_t value;
            TEMP_FAILURE_RETRY(read(mWakeFd.get(), &value, sizeof(value)));
        }
        if (fds[1].revents) {
            // Acknowledge only this subscriber. Re-evaluate the live state in
            // route(), even if a burst of changes ended where it started.
            // kernfs returns POLLERR together with POLLPRI on notification.
            if (!(fds[1].revents & POLLPRI) ||
                readPower(display.get()) == Power::Unknown) {
                display.reset();
                std::lock_guard lock(mMutex);
                mDisplayReady = false;
                reconnect = Clock::now() + milliseconds(kRetryMs);
            }
            notify = true;
            continue;
        }
        if (!input || !fds[2].revents) continue;
        if (!(fds[2].revents & (POLLHUP | POLLERR | POLLNVAL)) && readInput(input)) continue;
        std::lock_guard lock(mMutex);
        if (mInput == input) {
            ALOGW("Lost TP input stream");
            mInput.reset();
            writeEnable(false);
            mOffline = true;
        }
    }
}

}  // namespace op46b1
