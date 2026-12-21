/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "FingerprintRefresh.OP46B1"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <config/client_interface.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace {
constexpr char kRefresh[] =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/fingerprint_refresh";

struct Callback final : DisplayConfig::ConfigCallback {};
}  // namespace

// A command-mode panel can retain the last dimmed frame after cancellation.
// Request composition outside the fingerprint and display driver locks.
void watchFingerprintRefresh() {
    android::base::unique_fd fd(TEMP_FAILURE_RETRY(open(kRefresh, O_RDONLY | O_CLOEXEC)));
    if (fd < 0) {
        PLOG(ERROR) << "Cannot watch " << kRefresh;
        return;
    }

    Callback callback;
    DisplayConfig::ClientInterface* client = nullptr;
    pollfd event{fd.get(), POLLPRI, 0};
    char value[8];
    // Reading at offset zero acknowledges the sysfs event. Repaint once on
    // startup too, in case the fingerprint service restarted during a session.
    while (TEMP_FAILURE_RETRY(pread(fd.get(), value, sizeof(value), 0)) > 0) {
        if (!client && DisplayConfig::ClientInterface::Create("OP46B1", &callback, &client)) {
            LOG(ERROR) << "Cannot connect to DisplayConfig";
        } else if (client->RefreshScreen()) {
            LOG(ERROR) << "Cannot refresh fingerprint mask";
            DisplayConfig::ClientInterface::Destroy(client);
            client = nullptr;
        }
        // sysfs sends POLLERR together with POLLPRI on normal notifications.
        if (TEMP_FAILURE_RETRY(poll(&event, 1, -1)) < 0 || !(event.revents & POLLPRI)) break;
    }
    LOG(ERROR) << "Stopped watching " << kRefresh;
    if (client) DisplayConfig::ClientInterface::Destroy(client);
}
