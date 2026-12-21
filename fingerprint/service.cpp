/*
 * Copyright (C) 2019 The LineageOS Project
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

#define LOG_TAG "android.hardware.biometrics.fingerprint@2.3-service.OP46B1"

#include <android-base/logging.h>
#include <hidl/HidlTransportSupport.h>

#include <thread>

#include "BiometricsFingerprint.h"

using namespace android::hardware::biometrics::fingerprint::V2_3::implementation;

void watchFingerprintRefresh();

int main() {
    android::hardware::configureRpcThreadpool(1, true /* callerWillJoin */);
    auto hal = oplus::IBiometricsFingerprint::getService();
    if (hal == nullptr) {
        LOG(ERROR) << "Cannot connect to the OPlus fingerprint HAL";
        return 1;
    }
    auto adapter = android::sp<BiometricsFingerprint>::make(hal);
    if (adapter->registerAsService() != android::OK) {
        LOG(ERROR) << "Cannot register the fingerprint adapter";
        return 1;
    }
    std::thread(watchFingerprintRefresh).detach();
    android::hardware::joinRpcThreadpool();
    return 1;
}
