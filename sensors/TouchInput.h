// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <string>

namespace op46b1 {

// Every client opens its own queue. Event numbers can change across boots.
inline android::base::unique_fd openInput() {
    using android::base::unique_fd;
    constexpr char kEventName[] = "/proc/touchpanel/event_num";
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
    char device[64] = {};
    if (fd.get() < 0 ||
        TEMP_FAILURE_RETRY(ioctl(fd.get(), EVIOCGNAME(sizeof(device)), device)) < 0 ||
        strcmp(device, "touchpanel_ps") != 0) {
        return {};
    }
    int clock = CLOCK_BOOTTIME;
    if (TEMP_FAILURE_RETRY(ioctl(fd.get(), EVIOCSCLOCKID, &clock)) < 0) return {};
    return fd;
}

inline int64_t timestampNs(const input_event& event) {
    return static_cast<int64_t>(event.input_event_sec) * 1000000000LL +
           event.input_event_usec * 1000LL;
}

}  // namespace op46b1
