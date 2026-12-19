/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.lineage.touch-service.OP46B1"

#include <aidl/vendor/lineage/touch/BnTouchscreenGesture.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {
using aidl::vendor::lineage::touch::BnTouchscreenGesture;
using aidl::vendor::lineage::touch::Gesture;
using ndk::ScopedAStatus;

constexpr char kMask[] = "/proc/touchpanel/double_tap_enable_indep";

// S3706 maps F12 bits 2..13 to scan codes 248..259 in touchpanel.kl.
// Double tap and optical wake have independent sensor subscriptions.
const std::vector<Gesture> kGestures = {
        {0, "Down arrow", 248},
        {1, "Up arrow", 249},
        {2, "Right arrow", 250},
        {3, "Left arrow", 251},
        {4, "Letter O", 252},
        {5, "Two fingers down swipe", 253},
        {6, "One finger right swipe", 254},
        {7, "One finger left swipe", 255},
        {8, "One finger down swipe", 256},
        {9, "One finger up swipe", 257},
        {10, "Letter M", 258},
        {11, "Letter W", 259},
};

class TouchscreenGesture final : public BnTouchscreenGesture {
  public:
    ScopedAStatus getSupportedGestures(std::vector<Gesture>* gestures) override {
        *gestures = kGestures;
        return ScopedAStatus::ok();
    }

    ScopedAStatus setGestureEnabled(const Gesture& gesture, bool enabled) override {
        if (static_cast<size_t>(gesture.id) >= kGestures.size() ||
            gesture.keycode != kGestures[gesture.id].keycode) {
            return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        std::string contents;
        unsigned int mask;
        if (!android::base::ReadFileToString(kMask, &contents) ||
            !android::base::ParseUint(android::base::Trim(contents), &mask)) {
            return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }

        unsigned int bit = 1u << (gesture.id + 2);
        mask = enabled ? mask | bit : mask & ~bit;
        if (!android::base::WriteStringToFile(std::to_string(mask), kMask)) {
            return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        return ScopedAStatus::ok();
    }
};
}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto service = ndk::SharedRefBase::make<TouchscreenGesture>();
    const std::string instance = std::string(TouchscreenGesture::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(service->asBinder().get(), instance.c_str()), STATUS_OK);
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
