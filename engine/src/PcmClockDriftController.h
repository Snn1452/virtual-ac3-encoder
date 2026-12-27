// PcmClockDriftController.h
//
// Converts average PCM queue-fill error into a bounded, soft resampler correction.
// The correction is applied only through libswresample; input frame counts are never
// independently adjusted, which would apply the same clock correction twice.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>

class PcmClockDriftController
{
public:
  static constexpr uint32_t kMaximumCorrectionPpm = 250;
  static constexpr double kProportionalGain = 0.05;

  static uint32_t MeasureQueueFrames(uint64_t captureFrames, uint64_t fifoFrames,
                                     uint64_t converterDelayFrames,
                                     uint64_t renderPaddingFrames) noexcept
  {
    constexpr uint64_t maximum = std::numeric_limits<uint32_t>::max();
    uint64_t total = 0;
    const uint64_t components[] = {
      captureFrames, fifoFrames, converterDelayFrames, renderPaddingFrames
    };
    for (const uint64_t component : components)
      total += std::min(component, maximum - total);
    return static_cast<uint32_t>(total);
  }

  void Configure(uint32_t sampleRate, uint32_t targetQueueFrames) noexcept
  {
    sampleRate_ = sampleRate;
    targetQueueFrames_ = targetQueueFrames;
  }

  int Update(uint32_t averageQueuedFrames) const noexcept
  {
    if (sampleRate_ == 0)
      return 0;

    const int64_t error = static_cast<int64_t>(averageQueuedFrames) -
                          static_cast<int64_t>(targetQueueFrames_);
    const int64_t deadband = std::max<int64_t>(8, sampleRate_ / 2000);
    if (std::abs(error) <= deadband)
      return 0;

    const int maxDelta = std::max(1, static_cast<int>(
        (static_cast<uint64_t>(sampleRate_) * kMaximumCorrectionPpm + 999999u) / 1000000u));
    const double requested = -static_cast<double>(error) * kProportionalGain;
    return static_cast<int>(std::clamp(std::llround(requested),
                                       -static_cast<long long>(maxDelta),
                                        static_cast<long long>(maxDelta)));
  }


  uint32_t TargetQueueFrames() const noexcept { return targetQueueFrames_; }

private:
  uint32_t sampleRate_ = 0;
  uint32_t targetQueueFrames_ = 0;
};
