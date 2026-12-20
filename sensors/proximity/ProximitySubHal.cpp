// SPDX-License-Identifier: Apache-2.0

#include "FusionLight.h"
#include "TouchPanel.h"

#include <V2_0/SubHal.h>
#include <dlfcn.h>
#include <log/log.h>
#include <utils/SystemClock.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <vector>

namespace op46b1 {
namespace {

using android::elapsedRealtimeNano;
using android::sp;
using android::hardware::hidl_handle;
using android::hardware::hidl_string;
using android::hardware::hidl_vec;
using android::hardware::Return;
using android::hardware::Void;
using namespace android::hardware::sensors::V1_0;
using android::hardware::sensors::V2_0::implementation::IHalProxyCallback;
using android::hardware::sensors::V2_0::implementation::ISensorsSubHal;
using android::hardware::sensors::V2_0::implementation::ScopedWakelock;

constexpr auto kInfraredType = static_cast<SensorType>(33171005);
constexpr int64_t kDefaultPeriodNs = 50'000'000;
constexpr int64_t kDozePeriodNs = 200'000'000;
constexpr float kFarCm = 5.0f;

enum class Source { None, Touch, Infrared };

struct Timing {
    int64_t period = kDefaultPeriodNs;
    int64_t latency = 0;
};

Result checked(Return<Result> result) {
    return result.isOk() ? static_cast<Result>(result) : Result::INVALID_OPERATION;
}

class ProximitySubHal final : public ISensorsSubHal {
    // One callback per initialize(). An old QTI worker may still own its previous callback.
    class Callback final : public IHalProxyCallback {
      public:
        Callback(ProximitySubHal& owner, sp<IHalProxyCallback> target)
            : hal(owner), outer(std::move(target)) {}

        ScopedWakelock createScopedWakelock(bool lock) override {
            return outer->createScopedWakelock(lock);
        }

        void postEvents(const std::vector<Event>& events, ScopedWakelock lock) override {
            hal.postQti(*this, events, std::move(lock));
        }

        Return<void> onDynamicSensorsConnected(const hidl_vec<SensorInfo>& sensors) override {
            std::lock_guard lock(hal.mEvents);
            if (hal.mCallback.get() != this) return Void();
            for (const auto& info : sensors) {
                if (info.flags & SensorFlagBits::WAKE_UP) {
                    hal.mWakeHandles.insert(info.sensorHandle);
                }
            }
            return outer->onDynamicSensorsConnected(sensors);
        }

        Return<void> onDynamicSensorsDisconnected(const hidl_vec<int32_t>& handles) override {
            std::lock_guard lock(hal.mEvents);
            if (hal.mCallback.get() != this) return Void();
            for (int handle : handles) hal.mWakeHandles.erase(handle);
            return outer->onDynamicSensorsDisconnected(handles);
        }

        ProximitySubHal& hal;
        const sp<IHalProxyCallback> outer;
    };

  public:
    explicit ProximitySubHal(ISensorsSubHal* qti)
        : mQti(qti),
          mTouch([this] { screenChanged(); },
                 [this](bool near, int64_t time) { touchEvent(near, time); }) {
        // HalProxy enumerates sensors before initialize(). Keep all original QTI handles,
        // including the private IR sensor for clients that explicitly requested it.
        auto ret = mQti->getSensorsList([this](const auto& sensors) {
            std::unordered_set<int> used;
            int standardWakeIr = -1;
            for (const auto& info : sensors) {
                used.insert(info.sensorHandle);
                if (info.type == SensorType::LIGHT &&
                    !(info.flags & SensorFlagBits::WAKE_UP)) {
                    mLightHandle = info.sensorHandle;
                }
                if (info.type == SensorType::PROXIMITY) {
                    if (info.flags & SensorFlagBits::WAKE_UP) standardWakeIr = info.sensorHandle;
                    mHidden.insert(info.sensorHandle);
                    continue;
                }
                mList.push_back(info);
                if (info.flags & SensorFlagBits::WAKE_UP) {
                    mStaticWakeHandles.insert(info.sensorHandle);
                    if (info.type == kInfraredType) mIrHandle = info.sensorHandle;
                }
            }
            if (mIrHandle < 0 && standardWakeIr >= 0) {
                // Some SSC sensor registries expose optical proximity under the standard type.
                mIrHandle = standardWakeIr;
                mIrType = SensorType::PROXIMITY;
            }
            // The top byte belongs to Multi-HAL. Allocate outside QTI's normal handle range.
            while (used.count(mLogicalHandle)) --mLogicalHandle;
            SensorInfo proximity{};
            proximity.sensorHandle = mLogicalHandle;
            proximity.name = "OP46B1 Proximity";
            proximity.vendor = "OPPO";
            proximity.version = 1;
            proximity.type = SensorType::PROXIMITY;
            proximity.typeAsString = "android.sensor.proximity";
            proximity.maxRange = kFarCm;
            proximity.resolution = 1.0f;
            proximity.maxDelay = 200000;
            for (const auto& info : sensors) {
                if (info.sensorHandle == mIrHandle) proximity.power = info.power;
            }
            proximity.flags = SensorFlagBits::WAKE_UP | SensorFlagBits::ON_CHANGE_MODE;
            mList.push_back(proximity);
        });
        if (!ret.isOk() || mIrHandle < 0) ALOGE("Unable to enumerate the QTI wake-up IR sensor");
    }

    const std::string getName() override { return "OP46B1 Sensors"; }

    Return<void> getSensorsList(getSensorsList_cb cb) override {
        cb(mList);
        return Void();
    }

    Return<Result> initialize(const sp<IHalProxyCallback>& callback) override {
        std::lock_guard lock(mControl);
        // Stop publishing into the previous framework session before touching either producer.
        {
            std::lock_guard events(mEvents);
            mCallback.clear();
            mSource = Source::None;
            mPublishRaw = false;
            mIrSince = INT64_MAX;
            mFlushTargets.clear();
            mCachedIr.reset();
            mLastDistance.reset();
        }
        mFusionLight.setEnabled(false);
        if (mWantLight) checked(mQti->activate(mLightHandle, false));
        mWantLight = false;
        if (mIrOn) checked(mQti->activate(mIrHandle, false));
        mStartupLock.reset();
        mTouch.setEnabled(false);
        mIrOn = mWantLogical = mWantRaw = false;
        mRawTiming = Timing{};
        mLogicalTiming = {0, 0};
        mMode = OperationMode::NORMAL;
        sp<Callback> bridge = new Callback(*this, callback);
        {
            std::lock_guard events(mEvents);
            mWakeHandles = mStaticWakeHandles;
            mCallback = bridge;
        }
        Result result = checked(mQti->initialize(bridge));
        if (result != Result::OK) {
            std::lock_guard events(mEvents);
            mCallback.clear();
            return result;
        }
        mMonitoring = mTouch.start();
        if (!mMonitoring) ALOGE("Touch monitor unavailable, using infrared proximity");
        return Result::OK;
    }

    Return<Result> activate(int32_t handle, bool enabled) override {
        if (handle < 0 || mHidden.count(handle)) return Result::BAD_VALUE;
        if (handle == mLightHandle) {
            std::lock_guard lock(mControl);
            Result result = checked(mQti->activate(handle, enabled));
            if (result == Result::OK) {
                mWantLight = enabled;
                updateLight();
            }
            return result;
        }
        if (handle != mIrHandle && handle != mLogicalHandle) return mQti->activate(handle, enabled);
        std::lock_guard lock(mControl);
        if (enabled && mMode != OperationMode::NORMAL && handle == mLogicalHandle) {
            return Result::INVALID_OPERATION;
        }
        bool& wanted = handle == mLogicalHandle ? mWantLogical : mWantRaw;
        if (wanted == enabled) return Result::OK;
        wanted = enabled;
        Result result = route(enabled && handle == mLogicalHandle);
        if (result != Result::OK) {
            wanted = !enabled;
            if (route() != Result::OK) mTouch.requestRetry();
        }
        return result;
    }

    Return<Result> batch(int32_t handle, int64_t period, int64_t latency) override {
        if (handle < 0 || mHidden.count(handle)) return Result::BAD_VALUE;
        if (handle != mIrHandle && handle != mLogicalHandle)
            return mQti->batch(handle, period, latency);
        if (period < 0 || latency < 0) return Result::BAD_VALUE;
        std::lock_guard lock(mControl);
        Timing& timing = handle == mLogicalHandle ? mLogicalTiming : mRawTiming;
        Timing old = timing;
        timing = {period, latency};
        // QTI requires batch before activate. Parameters for an inactive client take effect
        // when it first needs the backend, with zero latency whenever logical IR is in use.
        bool logicalIr = source() == Source::Infrared;
        if (!mIrOn || (handle == mLogicalHandle && !logicalIr) ||
            (handle == mIrHandle && !mWantRaw))
            return Result::OK;
        Result result = batchIr(logicalIr, mTouch.power());
        if (result != Result::OK) timing = old;
        return result;
    }

    Return<Result> flush(int32_t handle) override {
        if (handle < 0 || mHidden.count(handle)) return Result::BAD_VALUE;
        if (handle != mIrHandle && handle != mLogicalHandle) return mQti->flush(handle);
        std::lock_guard lock(mControl);
        if ((handle == mIrHandle && !mWantRaw) || (handle == mLogicalHandle && !mWantLogical)) {
            return Result::BAD_VALUE;
        }
        {
            std::lock_guard events(mEvents);
            if (!mCallback) return Result::INVALID_OPERATION;
            if (handle == mLogicalHandle && mSource != Source::Infrared && !hasLogicalFlush()) {
                // Neither TP nor a pending first subscription has a FIFO.
                Event complete{};
                complete.sensorHandle = handle;
                complete.sensorType = SensorType::META_DATA;
                complete.u.meta.what = MetaDataEventType::META_DATA_FLUSH_COMPLETE;
                mCallback->outer->postEvents({complete}, mCallback->createScopedWakelock(true));
                return Result::OK;
            }
            // Both clients share one QTI handle. QTI completes flushes in request order.
            mFlushTargets.push_back(handle);
        }
        Result result = checked(mQti->flush(mIrHandle));
        if (result != Result::OK) {
            std::lock_guard events(mEvents);
            // The control mutex serializes requests. A failed flush has no completion.
            if (!mFlushTargets.empty()) mFlushTargets.pop_back();
        }
        return result;
    }

    Return<Result> setOperationMode(OperationMode mode) override {
        std::lock_guard lock(mControl);
        if (mode != mMode && mWantLogical) return Result::INVALID_OPERATION;
        Result result = checked(mQti->setOperationMode(mode));
        if (result == Result::OK) {
            mMode = mode;
            updateLight();
        }
        return result;
    }

    Return<Result> injectSensorData(const Event& event) override {
        if (mHidden.count(event.sensorHandle)) return Result::BAD_VALUE;
        if (event.sensorHandle == mLogicalHandle) return Result::INVALID_OPERATION;
        return mQti->injectSensorData(event);
    }

    Return<void> registerDirectChannel(const SharedMemInfo& mem,
                                       registerDirectChannel_cb cb) override {
        return mQti->registerDirectChannel(mem, cb);
    }

    Return<Result> unregisterDirectChannel(int32_t channel) override {
        return mQti->unregisterDirectChannel(channel);
    }

    Return<void> configDirectReport(int32_t handle, int32_t channel, RateLevel rate,
                                    configDirectReport_cb cb) override {
        if (mHidden.count(handle) || handle == mLogicalHandle) {
            cb(Result::BAD_VALUE, 0);
            return Void();
        }
        return mQti->configDirectReport(handle, channel, rate, cb);
    }

    Return<void> debug(const hidl_handle& fd, const hidl_vec<hidl_string>& args) override {
        if (fd.getNativeHandle() && fd->numFds > 0) {
            std::lock_guard lock(mControl);
            auto active = source();
            const char* name = mStartupLock                 ? "pending"
                               : active == Source::Touch    ? "TP"
                               : active == Source::Infrared ? "IR"
                                                            : "inactive";
            dprintf(fd->data[0], "OP46B1 proximity handle=%d source=%s privateIR=%d raw=%d irOn=%d\n",
                    mLogicalHandle, name, mIrHandle, mWantRaw, mIrOn);
        }
        return mQti->debug(fd, args);
    }

  private:
    Source source() {
        std::lock_guard lock(mEvents);
        return mSource;
    }

    // Called with mEvents held. A flush issued just before disable/re-enable must still
    // complete before a later flush to the same logical handle.
    bool hasLogicalFlush() const {
        return std::find(mFlushTargets.begin(), mFlushTargets.end(), mLogicalHandle) !=
               mFlushTargets.end();
    }

    void updateLight() {
        mFusionLight.setEnabled(mWantLight && mMode == OperationMode::NORMAL &&
                                mMonitoring && mTouch.isDisplayOn());
    }

    void screenChanged() {
        std::lock_guard lock(mControl);
        updateLight();
        if ((mWantLogical || mIrOn) && route() != Result::OK) {
            ALOGW("Unable to switch active proximity sensor; retrying");
            mTouch.requestRetry();
        }
    }

    Result batchIr(bool logicalIr, Power panel) {
        if (mIrHandle < 0) return Result::INVALID_OPERATION;
        Timing timing = mRawTiming;
        if (logicalIr) {
            // Stock uses 20 Hz when OFF and 5 Hz in doze for ordinary clients.
            bool dozing = panel == Power::Doze;
            int64_t period = dozing ? kDozePeriodNs : kDefaultPeriodNs;
            if (mLogicalTiming.period > 0) period = std::min(period, mLogicalTiming.period);
            timing = {mWantRaw ? std::min(period, timing.period) : period, 0};
        }
        if (!mIrOn || timing.period != mAppliedTiming.period ||
            timing.latency != mAppliedTiming.latency) {
            Result result = checked(mQti->batch(mIrHandle, timing.period, timing.latency));
            if (result != Result::OK) return result;
            mAppliedTiming = timing;
        }
        return Result::OK;
    }

    Result setIrEnabled(bool enable) {
        if (mIrOn == enable) return Result::OK;
        if (!enable) {
            // Deactivating an SSC stream can discard its pending flush markers. The last
            // completion schedules a route refresh on the TP worker (outside the QTI callback).
            std::unique_lock events(mEvents);
            if (!mFlushTargets.empty()) {
                if (mMonitoring) return Result::OK;
                // If the monitor failed to start there is no worker to service refresh().
                // The QTI callback is independent of the HAL control lock and can drain here.
                if (!mFlushed.wait_for(events, std::chrono::milliseconds(500),
                                       [this] { return mFlushTargets.empty(); })) {
                    return Result::INVALID_OPERATION;
                }
            }
        }
        if (enable) {
            std::lock_guard events(mEvents);
            mCachedIr.reset();
            mIrSince = elapsedRealtimeNano();
        }
        // QTI may synchronously invoke our callback. Never call it while holding mEvents.
        Result result = checked(mQti->activate(mIrHandle, enable));
        if (result == Result::OK) mIrOn = enable;
        if (!mIrOn) {
            std::lock_guard events(mEvents);
            mIrSince = INT64_MAX;
            mCachedIr.reset();
        }
        return result;
    }

    Result route(bool starting = false) {
        // A queued OFF notification may already be stale when we acquire mControl.
        Power panel = mMonitoring && mWantLogical ? mTouch.power() : Power::Unknown;
        if (panel == Power::Off && !mIrOn && !mWantRaw && mIrHandle >= 0) {
            // A new wake-up subscription can precede the first display commit.
            // Never delay an existing call moving from TP to IR on blank.
            if (starting) {
                std::lock_guard events(mEvents);
                if (!mCallback) return Result::INVALID_OPERATION;
                mStartupLock.emplace(mCallback->createScopedWakelock(true));
                mIrDeadline = std::chrono::steady_clock::now() + mTouch.wakeGrace();
            }
            if (mStartupLock && mStartupLock->isLocked() &&
                std::chrono::steady_clock::now() < mIrDeadline) {
                mTouch.refreshAt(mIrDeadline);
                return Result::OK;
            }
        }
        Result result = switchSource(panel);
        mStartupLock.reset();
        return result;
    }

    Result switchSource(Power panel) {
        const int64_t requestTime = elapsedRealtimeNano();
        Source desired = mWantLogical ? (panel == Power::On ? Source::Touch : Source::Infrared)
                                      : Source::None;
        Source previous;
        {
            std::lock_guard events(mEvents);
            if (!mCallback) return Result::INVALID_OPERATION;
            previous = mSource;
            if (previous == Source::Infrared && desired == Source::Touch && hasLogicalFlush()) {
                // Deliver all samples covered by a logical IR flush before handing over to TP.
                desired = Source::Infrared;
            }
        }

        if (desired == Source::Infrared || mWantRaw) {
            Result result = batchIr(desired == Source::Infrared, panel);
            if (result != Result::OK) return result;
            // The display can start waking while QTI processes batch().
            if (!mIrOn && !mWantRaw && mMonitoring && mTouch.power() == Power::On)
                desired = Source::Touch;
        }

        // On unblank, disarm IR before arming TP as on stock. On blank start
        // IR promptly, since fd_enable can block on the TP suspend mutex.
        Result result = setIrEnabled(desired == Source::Infrared || mWantRaw);
        if (result != Result::OK) return result;
        if (desired == Source::Touch) {
            if (previous != Source::Touch) {
                // Accept the initial evdev sample even if it arrives during setEnabled().
                std::lock_guard events(mEvents);
                mSourceSince = elapsedRealtimeNano() / 1000 * 1000;
                mSource = Source::Touch;
            }
            if (!mTouch.setEnabled(true)) {
                {
                    std::lock_guard events(mEvents);
                    mSource = Source::None;
                }
                desired = Source::Infrared;
                result = batchIr(true, panel);
                if (result != Result::OK) return result;
                result = setIrEnabled(true);
                if (result != Result::OK) return result;
            }
        }

        publishIr(desired, requestTime);
        if (previous == Source::Touch && desired != Source::Touch) mTouch.setEnabled(false);
        return Result::OK;
    }

    void publishIr(Source desired, int64_t requestTime) {
        std::lock_guard events(mEvents);
        if (desired == Source::None) mSource = Source::None;
        // An independent private client can keep IR powered on across a screen transition.
        // An on-change device may never repeat that sample, so replay it to the new reader.
        std::vector<Event> first;
        if (mWantRaw && !mPublishRaw) {
            mRawSince = requestTime;
            mNeedRawSnapshot = !mCachedIr;
            if (mCachedIr) {
                first.push_back(*mCachedIr);
                first.back().timestamp = std::max(mCachedIr->timestamp, requestTime);
            }
        }
        mPublishRaw = mWantRaw;
        if (desired == Source::Infrared && mSource != Source::Infrared) {
            mSource = Source::Infrared;
            mSourceSince = requestTime;
            mNeedIrSnapshot = !mCachedIr;
            if (mCachedIr) {
                appendDistance(first, infraredNear(*mCachedIr),
                               std::max(mCachedIr->timestamp, requestTime));
            }
        }
        if (!mWantLogical) mLastDistance.reset();
        if (!first.empty())
            mCallback->outer->postEvents(first, mCallback->createScopedWakelock(true));
    }

    bool infraredNear(const Event& event) const {
        return (mIrType == SensorType::PROXIMITY ? event.u.scalar : event.u.data[0]) <= 1.0f;
    }

    void appendDistance(std::vector<Event>& output, bool near, int64_t timestamp) {
        const float distance = near ? 0.0f : kFarCm;
        if (mLastDistance == distance) return;
        Event e{};
        e.sensorHandle = mLogicalHandle;
        e.sensorType = SensorType::PROXIMITY;
        e.timestamp = timestamp;
        e.u.scalar = distance;
        output.push_back(e);
        mLastDistance = distance;
    }

    void touchEvent(bool near, int64_t timestamp) {
        std::lock_guard lock(mEvents);
        if (!mCallback || mSource != Source::Touch || timestamp < mSourceSince) return;
        std::vector<Event> out;
        appendDistance(out, near, timestamp);
        if (!out.empty()) mCallback->outer->postEvents(out, mCallback->createScopedWakelock(true));
    }

    void postQti(Callback& bridge, const std::vector<Event>& input, ScopedWakelock wakelock) {
        std::unique_lock lock(mEvents);
        if (mCallback.get() != &bridge) return;
        if (std::none_of(input.begin(), input.end(), [this](const auto& e) {
                return e.sensorHandle == mIrHandle || e.sensorHandle == mLightHandle ||
                       mHidden.count(e.sensorHandle);
            })) {
            bridge.outer->postEvents(input, std::move(wakelock));
            return;
        }
        bool refresh = false;
        std::vector<Event> output;
        for (const Event& e : input) {
            if (e.sensorHandle != mIrHandle) {
                if (mHidden.count(e.sensorHandle)) continue;
                output.push_back(e);
                if (e.sensorHandle == mLightHandle && e.sensorType == SensorType::LIGHT) {
                    output.back().u.scalar = mFusionLight.correct(e.timestamp, e.u.scalar);
                }
                continue;
            }
            if (e.sensorType == SensorType::META_DATA) {
                if (e.u.meta.what == MetaDataEventType::META_DATA_FLUSH_COMPLETE &&
                    !mFlushTargets.empty()) {
                    output.push_back(e);
                    output.back().sensorHandle = mFlushTargets.front();
                    mFlushTargets.pop_front();
                    if (mFlushTargets.empty()) mFlushed.notify_all();
                    refresh |= mFlushTargets.empty() || output.back().sensorHandle == mLogicalHandle;
                }
                continue;
            }
            if (e.sensorType != mIrType) {
                if (mPublishRaw) output.push_back(e);
                continue;
            }
            if (e.timestamp < mIrSince || (mCachedIr && e.timestamp < mCachedIr->timestamp))
                continue;
            mCachedIr = e;
            // If SSC was already running for the other reader, its initial snapshot can
            // have been measured before this reader subscribed and delivered afterwards.
            if (mPublishRaw && (mNeedRawSnapshot || e.timestamp >= mRawSince)) {
                output.push_back(e);
                output.back().timestamp = std::max(e.timestamp, mRawSince);
                mNeedRawSnapshot = false;
            }
            if (mSource == Source::Infrared && (mNeedIrSnapshot || e.timestamp >= mSourceSince)) {
                appendDistance(output, infraredNear(e), std::max(e.timestamp, mSourceSince));
                mNeedIrSnapshot = false;
            }
        }
        if (output.empty()) return;
        bool wake = std::any_of(output.begin(), output.end(), [this](const auto& e) {
            return e.sensorHandle == mLogicalHandle || mWakeHandles.count(e.sensorHandle) != 0;
        });
        if (wake == wakelock.isLocked())
            bridge.outer->postEvents(output, std::move(wakelock));
        else
            bridge.outer->postEvents(output, bridge.createScopedWakelock(wake));
        // A pending TP write can hold the monitor mutex across hardware I/O.
        lock.unlock();
        if (refresh) mTouch.refresh();
    }

    ISensorsSubHal* const mQti;
    FusionLight mFusionLight;
    TouchPanel mTouch;
    std::vector<SensorInfo> mList;
    int mLogicalHandle = 0x00fffffe;
    int mIrHandle = -1;
    int mLightHandle = -1;
    SensorType mIrType = kInfraredType;
    std::unordered_set<int> mHidden;
    std::unordered_set<int> mStaticWakeHandles;

    // Control calls and screen transitions can invoke the backend. Its callbacks only take mEvents.
    std::mutex mControl;
    bool mMonitoring = false;
    bool mWantLight = false;
    bool mWantLogical = false;
    bool mWantRaw = false;
    bool mIrOn = false;
    std::optional<ScopedWakelock> mStartupLock;
    std::chrono::steady_clock::time_point mIrDeadline;
    Timing mLogicalTiming{0, 0}, mRawTiming, mAppliedTiming;
    OperationMode mMode = OperationMode::NORMAL;

    std::mutex mEvents;
    sp<Callback> mCallback;
    Source mSource = Source::None;
    bool mPublishRaw = false;
    bool mNeedRawSnapshot = false;
    bool mNeedIrSnapshot = false;
    int64_t mSourceSince = 0, mRawSince = 0, mIrSince = INT64_MAX;
    std::optional<float> mLastDistance;
    std::optional<Event> mCachedIr;
    std::deque<int> mFlushTargets;
    std::condition_variable mFlushed;
    std::unordered_set<int> mWakeHandles;
};

ISensorsSubHal* load() {
    // Both sub-HALs export sensorsHalGetSubHal. Resolve QTI's factory on
    // its own handle once, then keep SSC alive for all its other sensors.
    void* lib = dlopen("sensors.ssc.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        ALOGE("Loading QTI sensors failed: %s", dlerror());
        return nullptr;
    }
    auto get = reinterpret_cast<decltype(&sensorsHalGetSubHal)>(dlsym(lib, "sensorsHalGetSubHal"));
    uint32_t version = 0;
    ISensorsSubHal* qti = get ? get(&version) : nullptr;
    if (!qti || version != SUB_HAL_2_0_VERSION) {
        ALOGE("Invalid QTI Multi-HAL entry point or ABI (0x%x)", version);
        return nullptr;
    }
    // Multi-HAL and QTI both use process-lifetime singletons and QTI owns background workers.
    return new ProximitySubHal(qti);
}

}  // namespace
}  // namespace op46b1

extern "C" ISensorsSubHal* sensorsHalGetSubHal(uint32_t* version) {
    static auto* hal = op46b1::load();
    *version = hal ? SUB_HAL_2_0_VERSION : 0;
    return hal;
}
