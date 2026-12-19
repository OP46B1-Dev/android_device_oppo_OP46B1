/*
 * Copyright (C) 2021 The LineageOS Project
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
#define LOG_TAG "FingerprintAdapter.OP46B1"

#include "BiometricsFingerprint.h"

#include <android-base/file.h>
#include <android/hardware/biometrics/fingerprint/2.2/IBiometricsFingerprintClientCallback.h>
#include <log/log.h>

#include <cerrno>
#include <cstring>
#include <mutex>

namespace android::hardware::biometrics::fingerprint::V2_3::implementation {
namespace {

constexpr char kFpEnable[] = "/proc/touchpanel/fp_enable";
constexpr char kFingerprintHbm[] =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/fingerprint_hbm";

enum class Operation { Idle, Authenticate, Enroll, Enumerate };

bool isCapture(Operation op) {
    return op == Operation::Authenticate || op == Operation::Enroll;
}

bool writeSwitch(const char* path, bool enabled) {
    if (::android::base::WriteStringToFile(enabled ? "1" : "0", path)) return true;
    ALOGE("Cannot set %s to %d: %s", path, enabled, strerror(errno));
    return false;
}

void disableCapture() {
    writeSwitch(kFingerprintHbm, false);
    writeSwitch(kFpEnable, false);
}

// OPlus uses the same errno values as the standard 2.1 interface.
RequestStatus statusOf(Return<oplus::RequestStatus> result) {
    if (!result.isOk()) return RequestStatus::SYS_EIO;
    const oplus::RequestStatus status = result;
    for (auto known : hidl_enum_range<RequestStatus>()) {
        if (static_cast<oplus::RequestStatus>(known) == status) return known;
    }
    return RequestStatus::SYS_UNKNOWN;
}

}  // namespace

// The vendor service keeps this callback across operations. Never hold the
// state lock across a Binder call, including calls that can complete inline.
class OplusCallback final : public oplus::IBiometricsFingerprintClientCallback,
                            public hidl_death_recipient {
public:
    explicit OplusCallback(const sp<V2_1::IBiometricsFingerprintClientCallback>& client)
        : mClient(client),
          mClient22(V2_2::IBiometricsFingerprintClientCallback::castFrom(client)
                            .withDefault(nullptr)) {}

    template <typename Request>
    RequestStatus start(Operation op, Request request) {
        {
            std::lock_guard lock(mLock);
            if (mOperation != Operation::Idle) return RequestStatus::SYS_EBUSY;
            if (isCapture(op)) {
                if (!writeSwitch(kFpEnable, true)) return RequestStatus::SYS_EIO;
                // SDE gates pre-illumination on an awake display. Keep this
                // request armed across non-matches and partial enrollment.
                if (!writeSwitch(kFingerprintHbm, true)) {
                    disableCapture();
                    return RequestStatus::SYS_EIO;
                }
            }
            mOperation = op;
        }
        const auto status = statusOf(request());
        if (status != RequestStatus::SYS_OK) finish(op);
        return status;
    }

    void reset() {
        std::lock_guard lock(mLock);
        if (isCapture(mOperation)) disableCapture();
        mOperation = Operation::Idle;
    }

    void serviceDied(uint64_t, const wp<::android::hidl::base::V1_0::IBase>&) override {
        reset();
    }

    Return<void> onEnrollResult(uint64_t id, uint32_t fid, uint32_t gid,
                                uint32_t remaining) override {
        if (!accept(Operation::Enroll, remaining == 0)) return Void();
        return mClient->onEnrollResult(id, fid, gid, remaining);
    }

    Return<void> onAuthenticated(uint64_t id, uint32_t fid, uint32_t gid,
                                 const hidl_vec<uint8_t>& token) override {
        if (!accept(Operation::Authenticate, fid != 0)) return Void();
        return mClient->onAuthenticated(id, fid, gid, token);
    }

    Return<void> onAcquired(uint64_t id, oplus::FingerprintAcquiredInfo info,
                            int32_t code) override {
        using Acquired = V2_1::FingerprintAcquiredInfo;
        Operation op;
        {
            std::lock_guard lock(mLock);
            op = mOperation;
        }
        // Goodix can report GOOD again after the terminal result.
        if (!isCapture(op)) return Void();

        // G2 reports 1003 at authentication start. The OPlus service splits
        // this into ACQUIRED_VENDOR and code 3.
        if (op == Operation::Authenticate &&
            info == oplus::FingerprintAcquiredInfo::ACQUIRED_VENDOR && code == 3) {
            if (!mClient22) return Void();
            return mClient22->onAcquired_2_2(id, V2_2::FingerprintAcquiredInfo::START, 0);
        }
        const auto value = static_cast<int32_t>(info);
        if (value >= 0 && value <= static_cast<int32_t>(Acquired::ACQUIRED_VENDOR)) {
            return mClient->onAcquired(id, static_cast<Acquired>(info), code);
        }
        // TOO_SIMILAR and ALREADY_ENROLLED arrive as raw vendor values.
        return mClient->onAcquired(id, Acquired::ACQUIRED_VENDOR, value >= 1000 ? value - 1000 : value);
    }

    Return<void> onError(uint64_t id, oplus::FingerprintError error, int32_t code) override {
        reset();
        using Error = V2_1::FingerprintError;
        if (error < oplus::FingerprintError::ERROR_NO_ERROR ||
            error > oplus::FingerprintError::ERROR_VENDOR) {
            return mClient->onError(id, Error::ERROR_VENDOR, static_cast<int32_t>(error));
        }
        return mClient->onError(id, static_cast<Error>(error), code);
    }

    Return<void> onRemoved(uint64_t id, uint32_t fid, uint32_t gid,
                           uint32_t remaining) override {
        return mClient->onRemoved(id, fid, gid, remaining);
    }

    Return<void> onEnumerate(uint64_t id, uint32_t fid, uint32_t gid,
                             uint32_t remaining) override {
        if (!accept(Operation::Enumerate, remaining == 0)) return Void();
        return mClient->onEnumerate(id, fid, gid, remaining);
    }

    Return<void> onSyncTemplates(uint64_t id, const hidl_vec<uint32_t>& fingers,
                                 uint32_t gid) override {
        // setActiveGroup also triggers a sync. Only answer explicit enumerations.
        if (!finish(Operation::Enumerate)) return Void();
        uint32_t remaining = fingers.size();
        if (!remaining) return mClient->onEnumerate(id, 0, gid, 0);
        for (auto fid : fingers) {
            auto result = mClient->onEnumerate(id, fid, gid, --remaining);
            if (!result.isOk()) return result;
        }
        return Void();
    }

    // These are touch notifications, not acquisition results. SurfaceFlinger
    // tags the actual pressed frame through UdfpsExtension.
    Return<void> onTouchDown(uint64_t) override { return Void(); }
    Return<void> onTouchUp(uint64_t) override { return Void(); }
    Return<void> onFingerprintCmd(int32_t, const hidl_vec<int8_t>&, uint32_t) override {
        return Void();
    }
    Return<void> onImageInfoAcquired(uint32_t, uint32_t, uint32_t) override { return Void(); }
    Return<void> onMonitorEventTriggered(uint32_t, const hidl_string&) override { return Void(); }
    Return<void> onEngineeringInfoUpdated(uint32_t, const hidl_vec<uint32_t>&,
                                           const hidl_vec<hidl_string>&) override {
        return Void();
    }

private:
    bool finish(Operation op) { return accept(op, true); }

    bool accept(Operation op, bool last) {
        std::lock_guard lock(mLock);
        if (mOperation != op) return false;
        if (last) {
            if (isCapture(op)) disableCapture();
            mOperation = Operation::Idle;
        }
        return true;
    }

    const sp<V2_1::IBiometricsFingerprintClientCallback> mClient;
    const sp<V2_2::IBiometricsFingerprintClientCallback> mClient22;
    std::mutex mLock;
    Operation mOperation = Operation::Idle;
};

BiometricsFingerprint::BiometricsFingerprint(const sp<oplus::IBiometricsFingerprint>& hal)
    : mHal(hal) {
    disableCapture();
}

BiometricsFingerprint::~BiometricsFingerprint() = default;

Return<uint64_t> BiometricsFingerprint::setNotify(
        const sp<IBiometricsFingerprintClientCallback>& client) {
    if (!client) return 0;
    auto callback = sp<OplusCallback>::make(client);
    if (!client->linkToDeath(callback, 0).withDefault(false)) return 0;
    auto id = mHal->setNotify(callback).withDefault(0);
    if (id) {
        if (mCallback) mCallback->reset();
        mCallback = callback;
    }
    return id;
}

Return<uint64_t> BiometricsFingerprint::preEnroll() {
    return mHal->preEnroll().withDefault(0);
}

Return<RequestStatus> BiometricsFingerprint::enroll(const hidl_array<uint8_t, 69>& hat,
                                                    uint32_t gid, uint32_t timeout) {
    if (!mCallback) return RequestStatus::SYS_EINVAL;
    return mCallback->start(Operation::Enroll, [&] { return mHal->enroll(hat, gid, timeout); });
}

Return<RequestStatus> BiometricsFingerprint::postEnroll() {
    if (mCallback) mCallback->reset();
    return statusOf(mHal->postEnroll());
}

Return<uint64_t> BiometricsFingerprint::getAuthenticatorId() {
    return mHal->getAuthenticatorId().withDefault(0);
}

Return<RequestStatus> BiometricsFingerprint::cancel() {
    if (mCallback) mCallback->reset();
    return statusOf(mHal->cancel());
}

Return<RequestStatus> BiometricsFingerprint::enumerate() {
    if (!mCallback) return RequestStatus::SYS_EINVAL;
    return mCallback->start(Operation::Enumerate, [&] { return mHal->enumerate(); });
}

Return<RequestStatus> BiometricsFingerprint::remove(uint32_t gid, uint32_t fid) {
    return statusOf(mHal->remove(gid, fid));
}

Return<RequestStatus> BiometricsFingerprint::setActiveGroup(uint32_t gid,
                                                            const hidl_string& path) {
    return statusOf(mHal->setActiveGroup(gid, path));
}

Return<RequestStatus> BiometricsFingerprint::authenticate(uint64_t operationId, uint32_t gid) {
    if (!mCallback) return RequestStatus::SYS_EINVAL;
    return mCallback->start(Operation::Authenticate,
                            [&] { return mHal->authenticate(operationId, gid); });
}

Return<bool> BiometricsFingerprint::isUdfps(uint32_t) {
    return true;
}

Return<void> BiometricsFingerprint::onFingerDown(uint32_t, uint32_t, float, float) {
    return Void();
}

Return<void> BiometricsFingerprint::onFingerUp() {
    return Void();
}

}  // namespace android::hardware::biometrics::fingerprint::V2_3::implementation
