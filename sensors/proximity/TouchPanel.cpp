// SPDX-License-Identifier: Apache-2.0
#include "TouchPanel.h"

#include <fcntl.h>
#include <linux/input.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <utility>

namespace op46b1 {
namespace {

using android::base::unique_fd;

constexpr char kPower[] = "/sys/kernel/oppo_display/proximity_power";
constexpr char kLegacyPower[] = "/sys/kernel/oppo_display/power_status";
constexpr char kEnable[] = "/proc/touchpanel/fd_enable";
constexpr char kEventName[] = "/proc/touchpanel/event_num";
constexpr int kRetryMs = 1000;

Power readPower(int fd) {
    char buf[16];
    ssize_t n = TEMP_FAILURE_RETRY(pread(fd, buf, sizeof(buf), 0));
    if (n < 1 || (n != 1 && (n != 2 || buf[1] != '\n')) ||
        buf[0] < '0' || buf[0] > '4') {
        return Power::Unknown;
    }
    return static_cast<Power>(buf[0] - '0');
}

bool writeEnable(bool enabled) {
    unique_fd fd(TEMP_FAILURE_RETRY(open(kEnable, O_WRONLY | O_CLOEXEC)));
    return fd.get() >= 0 && TEMP_FAILURE_RETRY(write(fd.get(), enabled ? "1" : "0", 1)) == 1;
}

unique_fd openInput() {
    unique_fd nameFd(TEMP_FAILURE_RETRY(open(kEventName, O_RDONLY | O_CLOEXEC)));
    char buf[32];
    if (nameFd.get() < 0) return {};
    ssize_t n = TEMP_FAILURE_RETRY(read(nameFd.get(), buf, sizeof(buf)));
    if (n <= 0 || n == sizeof(buf)) return {};
    std::string name(buf, n);
    if (name.back() == '\n') name.pop_back();
    if (name.size() <= 5 || name.compare(0, 5, "event") != 0 ||
        name.find_first_not_of("0123456789", 5) != std::string::npos) {
        return {};
    }
    std::string path = "/dev/input/" + name;
    unique_fd fd(TEMP_FAILURE_RETRY(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)));
    int clock = CLOCK_BOOTTIME;
    if (fd.get() < 0 || TEMP_FAILURE_RETRY(ioctl(fd.get(), EVIOCSCLOCKID, &clock)) < 0) return {};
    return fd;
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
    // Keep synchronous reads and poll on the same node, including on older kernels.
    unique_fd early(TEMP_FAILURE_RETRY(open(kPower, O_RDONLY | O_CLOEXEC)));
    mEarlyPower = early.get() >= 0;
    if (!mEarlyPower) ALOGW("Using late panel power_status notifications");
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
        mInput.reset();
        if (!writeEnable(false)) ALOGW("Could not disarm TP face detection at shutdown");
        wakeLocked();
    }
    mThread.join();
    mWakeFd.reset();
}

Power TouchPanel::power() const {
    std::lock_guard lock(mMutex);
    // A separate open avoids acknowledging a notification on the poll fd.
    const char* path = mEarlyPower ? kPower : kLegacyPower;
    unique_fd fd(TEMP_FAILURE_RETRY(open(path, O_RDONLY | O_CLOEXEC)));
    Power panel = fd.get() < 0 ? Power::Unknown : readPower(fd.get());
    if (mOffline && (panel == Power::On || panel == Power::Off)) return Power::Unknown;
    return panel;
}

std::chrono::milliseconds TouchPanel::wakeGrace() const {
    // SystemUI can subscribe ~30 ms before DSI ON. Legacy kernels only
    // notify after the panel's additional ~90 ms ON command sequence.
    return std::chrono::milliseconds(mEarlyPower ? 50 : 150);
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
        int64_t timestamp = static_cast<int64_t>(event.input_event_sec) * 1000000000LL +
                            event.input_event_usec * 1000LL;
        mOnEvent((event.value & 0xf) != 0, timestamp);
    }
    return true;
}

void TouchPanel::monitor() {
    unique_fd power;
    bool wasOffline = false;
    bool powerChanged = true;
    while (true) {
        if (power.get() < 0) {
            power.reset(TEMP_FAILURE_RETRY(open(mEarlyPower ? kPower : kLegacyPower,
                                                O_RDONLY | O_CLOEXEC)));
            powerChanged = true;
        }

        Input input;
        bool offline;
        bool refresh;
        int timeout = -1;
        {
            std::lock_guard lock(mMutex);
            if (!mRunning) return;
            input = mInput;
            offline = mOffline;
            refresh = std::exchange(mRefresh, false);
            if (mRetryAt) {
                auto delay = *mRetryAt - std::chrono::steady_clock::now();
                if (delay <= decltype(delay)::zero()) {
                    refresh = true;
                    mRetryAt.reset();
                } else {
                    timeout = std::chrono::ceil<std::chrono::milliseconds>(delay).count();
                }
            }
        }
        if (powerChanged) {
            // Drain every notification, including a rapid ON/OFF pair whose
            // final value matches the last one observed by this thread.
            if (power.get() >= 0 && readPower(power.get()) == Power::Unknown) power.reset();
            refresh = true;
            powerChanged = false;
        }
        if (refresh || offline != wasOffline) {
            wasOffline = offline;
            mOnScreen();
        }

        pollfd fds[] = {{mWakeFd.get(), POLLIN, 0}, {power.get(), POLLPRI, 0},
                        {input ? input->get() : -1, POLLIN, 0}};
        if (timeout < 0 && (offline || power.get() < 0)) timeout = kRetryMs;
        int rc = TEMP_FAILURE_RETRY(poll(fds, 3, timeout));
        if (rc < 0) {
            ALOGE("TP monitor poll failed: %m");
            std::this_thread::sleep_for(std::chrono::milliseconds(kRetryMs));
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
            // kernfs returns POLLERR together with POLLPRI on notification.
            powerChanged = true;
            if (fds[1].revents & (POLLHUP | POLLNVAL)) power.reset();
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
