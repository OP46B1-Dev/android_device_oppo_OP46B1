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

constexpr char kPower[] = "/sys/kernel/oppo_display/power_status";
constexpr char kEnable[] = "/proc/touchpanel/fd_enable";
constexpr char kEventName[] = "/proc/touchpanel/event_num";
constexpr int kRetryMs = 1000;

enum class Power { Unknown = -1, Off, Doze, On, DozeSuspend, OnUnknown };

Power readPower(int fd) {
    char buf[16];
    ssize_t n = TEMP_FAILURE_RETRY(pread(fd, buf, sizeof(buf), 0));
    if (n < 1 || (n != 1 && (n != 2 || buf[1] != '\n')) ||
        buf[0] < '0' || buf[0] > '4') {
        return Power::Unknown;
    }
    return static_cast<Power>(buf[0] - '0');
}

Power currentPower() {
    unique_fd fd(TEMP_FAILURE_RETRY(open(kPower, O_RDONLY | O_CLOEXEC)));
    return fd.get() < 0 ? Power::Unknown : readPower(fd.get());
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

void TouchPanel::requestRetry() {
    std::lock_guard lock(mMutex);
    if (mRunning && !mRetryAt) {
        mRetryAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRetryMs);
        wakeLocked();
    }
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

bool TouchPanel::isPanelOn() const {
    std::lock_guard lock(mMutex);
    return !mOffline && currentPower() == Power::On;
}

bool TouchPanel::isDozing() const {
    Power state = currentPower();
    return state == Power::Doze || state == Power::DozeSuspend;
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
        if (event.type != EV_MSC || event.code != MSC_RAW || event.value == -1) continue;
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
    Power panel = Power::Unknown;
    std::optional<Power> lastPanel;
    bool lastAvailable = false;
    bool powerChanged = true;
    while (true) {
        if (power.get() < 0) {
            power.reset(TEMP_FAILURE_RETRY(open(kPower, O_RDONLY | O_CLOEXEC)));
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
        if (refresh || powerChanged) {
            panel = power.get() >= 0 ? readPower(power.get()) : Power::Unknown;
            if (panel == Power::Unknown) power.reset();
            powerChanged = false;
        }
        bool available = panel == Power::On && !offline;
        if (refresh || lastPanel != panel || lastAvailable != available) {
            lastPanel = panel;
            lastAvailable = available;
            mOnScreen(available);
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
