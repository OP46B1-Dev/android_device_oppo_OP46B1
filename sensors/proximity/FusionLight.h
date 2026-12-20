// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace op46b1 {

// The SSC callback never waits on Binder, panel I/O or a display fence.
class FusionLight {
  public:
    FusionLight();
    ~FusionLight();
    void setEnabled(bool enabled);
    float correct(int64_t timestamp, float lux);

  private:
    struct Sample {
        int64_t timestamp = 0;
        float leakage = 0;
        bool fingerprint = false;
    };

    void run();

    std::mutex mMutex;
    std::condition_variable mChanged;
    bool mEnabled = false;
    bool mStopping = false;
    uint64_t mGeneration = 0;
    std::array<Sample, 5> mHistory{};
    size_t mNext = 0;
    std::optional<float> mLastLux;
    std::thread mThread;
};

}  // namespace op46b1
