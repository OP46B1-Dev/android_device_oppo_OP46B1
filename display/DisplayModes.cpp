/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "DisplayModes.OP46B1"

#include <aidl/vendor/lineage/livedisplay/BnDisplayModes.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
using aidl::vendor::lineage::livedisplay::BnDisplayModes;
using aidl::vendor::lineage::livedisplay::DisplayMode;
using ndk::ScopedAStatus;

constexpr char kColorMode[] =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/color_mode";
constexpr char kDefaultPath[] = "/data/vendor/display/default_display_mode";
constexpr char kTempPath[] = "/data/vendor/display/default_display_mode.tmp";

// The AMS641RW01 has two calibrated SEED tables and a bypass mode.
const std::vector<DisplayMode> kModes = {{0, "Vivid"}, {1, "Natural"}, {2, "Cinematic"}};

class DisplayModes final : public BnDisplayModes {
  public:
    DisplayModes() {
        std::string saved;
        if (android::base::ReadFileToString(kDefaultPath, &saved)) {
            for (size_t i = 0; i < kModes.size(); ++i) {
                if (saved == std::to_string(i)) mDefault = i;
            }
        }
        if (!setDisplayMode(mDefault, false).isOk()) {
            PLOG(ERROR) << "Failed to restore SEED mode " << mDefault;
        }
    }

    ScopedAStatus getDisplayModes(std::vector<DisplayMode>* modes) override {
        *modes = kModes;
        return ScopedAStatus::ok();
    }

    ScopedAStatus getCurrentDisplayMode(DisplayMode* mode) override {
        std::string value;
        unsigned int id;
        if (!android::base::ReadFileToString(kColorMode, &value) ||
            !android::base::ParseUint(android::base::Trim(value), &id) || id >= kModes.size()) {
            return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        *mode = kModes[id];
        return ScopedAStatus::ok();
    }

    ScopedAStatus getDefaultDisplayMode(DisplayMode* mode) override {
        *mode = kModes[mDefault];
        return ScopedAStatus::ok();
    }

    ScopedAStatus setDisplayMode(int32_t modeId, bool makeDefault) override {
        unsigned int id = static_cast<unsigned int>(modeId);
        if (id >= kModes.size()) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        if (!android::base::WriteStringToFile(std::to_string(id), kColorMode)) {
            return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        if (makeDefault) {
            if (!android::base::WriteStringToFile(std::to_string(id), kTempPath) ||
                rename(kTempPath, kDefaultPath) != 0) {
                unlink(kTempPath);
                return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
            }
            mDefault = modeId;
        }
        return ScopedAStatus::ok();
    }

  private:
    int32_t mDefault = 0;
};
}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto service = ndk::SharedRefBase::make<DisplayModes>();
    const std::string instance = std::string(DisplayModes::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(service->asBinder().get(), instance.c_str()), STATUS_OK);
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
