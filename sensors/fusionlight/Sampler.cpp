// SPDX-License-Identifier: Apache-2.0

#include "PanelProfile.h"

#include <aidl/vendor/oplus/hardware/fusionlight/BnFusionLight.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/gui/BnScreenCaptureListener.h>
#include <gui/AidlUtil.h>
#include <gui/ScreenCaptureResults.h>
#include <gui/SurfaceComposerClient.h>
#include <ui/DisplayState.h>
#include <ui/GraphicBuffer.h>
#include <ui/Transform.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <mutex>
#include <optional>
#include <string>

namespace {

using android::GraphicBuffer;
using android::SurfaceComposerClient;
using namespace std::chrono_literals;
namespace gui = android::gui;
namespace ui = android::ui;
using Clock = std::chrono::steady_clock;

constexpr auto kTimeout = 80ms;
constexpr float kUnavailable = -1.0f;
constexpr ui::Size kPanelSize{1080, 2340};
// The ColorOS crop is centered at (380, 188). Sweeping a black/white edge
// across the sensor places its optical center at (385, 181) in panel pixels.
constexpr int kRadius = 32;
const android::Rect kSensorRect{385 - kRadius, 181 - kRadius, 385 + kRadius, 181 + kRadius};

// A 30x30 white patch in the stock crop produces only half the local leakage.
// Use a separable Gaussian fitted to the horizontal and vertical edge sweeps.
const auto kWeights = [] {
    constexpr double sigma = 13.5;
    std::array<double, 2 * kRadius> weights;
    double sum = 0;
    for (size_t i = 0; i < weights.size(); ++i) {
        const double distance = (i + 0.5 - kRadius) / sigma;
        weights[i] = std::exp(-0.5 * distance * distance);
        sum += weights[i];
    }
    for (double& weight : weights) weight /= sum;
    return weights;
}();

android::sp<android::IBinder> internalDisplay() {
    for (const auto id : SurfaceComposerClient::getPhysicalDisplayIds()) {
        ui::StaticDisplayInfo info;
        if (SurfaceComposerClient::getStaticDisplayInfo(id.value, &info) == android::OK &&
            info.connectionType == ui::DisplayConnectionType::Internal &&
            info.installOrientation == ui::ROTATION_0) {
            return SurfaceComposerClient::getPhysicalDisplayToken(id);
        }
    }
    return nullptr;
}

struct CaptureListener final : gui::BnScreenCaptureListener {
    android::binder::Status onScreenCaptureCompleted(
            const gui::ScreenCaptureResults& result) override {
        promise.set_value(result);
        return android::binder::Status::ok();
    }

    std::promise<gui::ScreenCaptureResults> promise;
};

float averageLevel(GraphicBuffer& buffer) {
    const auto width = buffer.getWidth();
    const auto height = buffer.getHeight();
    const size_t stride = buffer.getStride();
    if (width != static_cast<uint32_t>(kSensorRect.width()) ||
        height != static_cast<uint32_t>(kSensorRect.height()) || stride < width ||
        buffer.getPixelFormat() != android::PIXEL_FORMAT_RGBA_8888 ||
        (buffer.getUsage() & GraphicBuffer::USAGE_PROTECTED)) {
        return kUnavailable;
    }

    void* pixels = nullptr;
    if (buffer.lock(GraphicBuffer::USAGE_SW_READ_OFTEN, &pixels) != android::OK) {
        return kUnavailable;
    }
    double sum = 0;
    if (pixels) {
        for (size_t y = 0; y < height; ++y) {
            const auto* row = static_cast<const uint8_t*>(pixels) + 4 * y * stride;
            double line = 0;
            for (size_t x = 0; x < width; ++x) {
                const auto* rgb = row + 4 * x;
                line += kWeights[x] * op46b1::screenLevel(rgb[0], rgb[1], rgb[2]);
            }
            sum += kWeights[y] * line;
        }
    }
    if (buffer.unlock() != android::OK || !pixels || !std::isfinite(sum)) {
        return kUnavailable;
    }
    return std::clamp(sum, 0.0, 1.0);
}

float sample(Clock::time_point deadline) {
    gui::DisplayCaptureArgs args;
    args.displayToken = internalDisplay();
    ui::DisplayState state;
    if (!args.displayToken ||
        SurfaceComposerClient::getDisplayState(args.displayToken, &state) != android::OK) {
        return kUnavailable;
    }

    // SurfaceFlinger takes the crop in layer-stack space. Undo its display projection.
    auto size = kPanelSize;
    size.rotate(state.orientation);
    const auto rotation = ui::Transform::toRotationFlags(state.orientation);
    if (state.layerStackSpaceRect != size || rotation == ui::Transform::ROT_INVALID) {
        return kUnavailable;
    }
    const ui::Transform toPanel(rotation, kPanelSize.width, kPanelSize.height);
    const auto crop = toPanel.inverse().transform(kSensorRect);
    args.width = crop.width();
    args.height = crop.height();
    args.captureArgs.sourceCrop = gui::aidl_utils::toARect(crop);
    args.captureArgs.pixelFormat = android::PIXEL_FORMAT_RGBA_8888;
    args.captureArgs.dataspace = static_cast<int32_t>(ui::Dataspace::V0_SRGB);
    args.captureArgs.secureLayerMode = gui::SecureLayerMode::Redact;
    args.captureArgs.protectedLayerMode = gui::ProtectedLayerMode::Redact;

    auto listener = android::sp<CaptureListener>::make();
    auto capture = listener->promise.get_future();
    if (Clock::now() >= deadline ||
        android::ScreenshotClient::captureDisplay(args, listener) != android::OK ||
        capture.wait_until(deadline) != std::future_status::ready) {
        return kUnavailable;
    }
    const auto result = capture.get();
    if (result.capturedSecureLayers || !result.buffer || !result.fenceResult.ok() ||
        result.capturedDataspace != ui::Dataspace::V0_SRGB) {
        return kUnavailable;
    }
    const auto& fence = result.fenceResult.value();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
    if (!fence || remaining <= 0ms || fence->wait(remaining.count()) != android::OK) {
        return kUnavailable;
    }

    // A concurrent rotation or projection change invalidates the crop.
    ui::DisplayState current;
    if (SurfaceComposerClient::getDisplayState(args.displayToken, &current) != android::OK ||
        current.orientation != state.orientation || current.layerStack != state.layerStack ||
        current.layerStackSpaceRect != size || Clock::now() >= deadline) {
        return kUnavailable;
    }
    return averageLevel(*result.buffer);
}

class FusionLight final : public aidl::vendor::oplus::hardware::fusionlight::BnFusionLight {
  public:
    ndk::ScopedAStatus getScreenLevel(float* level) override {
        *level = kUnavailable;
        std::unique_lock lock(mMutex);
        if (mPending) {
            return ndk::ScopedAStatus::ok();
        }
        const auto deadline = Clock::now() + kTimeout;
        mDeadline = deadline;
        auto response = mPending.emplace().get_future();
        lock.unlock();
        mWake.notify_one();
        if (response.wait_until(deadline) == std::future_status::ready) {
            *level = response.get();
        }
        return ndk::ScopedAStatus::ok();
    }

    // Run SF calls as graphics on the main thread, outside the incoming Binder
    // transaction. A stalled SF or mapper cannot pin the HAL or queue more work.
    [[noreturn]] void run() {
        std::unique_lock lock(mMutex);
        for (;;) {
            mWake.wait(lock, [this] { return mPending.has_value(); });
            const auto deadline = mDeadline;
            lock.unlock();
            const float level = sample(deadline);
            lock.lock();
            mPending->set_value(level);
            mPending.reset();
        }
    }

  private:
    std::mutex mMutex;
    std::condition_variable mWake;
    Clock::time_point mDeadline;
    std::optional<std::promise<float>> mPending;
};

}  // namespace

int main() {
    // The screen capture callback also arrives on this process's Binder pool.
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();
    auto service = ndk::SharedRefBase::make<FusionLight>();
    const std::string instance = std::string(FusionLight::descriptor) + "/default";
    if (AServiceManager_addService(service->asBinder().get(), instance.c_str()) != STATUS_OK) {
        return EXIT_FAILURE;
    }
    service->run();
}
