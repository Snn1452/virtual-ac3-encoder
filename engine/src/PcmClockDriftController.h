// PcmClockDriftController.h
//
// Converts average PCM queue-fill error into a bounded, soft resampler correction.
// Positive sampleDelta asks libswresample for more output per input sample; negative
// sampleDelta consumes input slightly faster to bring an over-filled queue down.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

class PcmClockDriftController
{
public:
  static constexpr uint32_t kMaximumCorrectionPpm = 250;
  static constexpr double kProportionalGain = 0.05;

  void Configure(uint32_t sampleRate, uint32_t targetQueueFrames) noexcept
  {
    sampleRate_ = sampleRate;
    targetQueueFrames_ = targetQueueFrames;
    inputFrameRemainderNumerator_ = 0;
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

  int NextInputFrameAdjustment(uint32_t outputFrames, int sampleDelta) noexcept
  {
    if (sampleRate_ == 0 || outputFrames == 0 || sampleDelta == 0)
      return 0;

    inputFrameRemainderNumerator_ +=
        -static_cast<int64_t>(sampleDelta) * static_cast<int64_t>(outputFrames);
    const int adjustment = static_cast<int>(inputFrameRemainderNumerator_ /
                                            static_cast<int64_t>(sampleRate_));
    inputFrameRemainderNumerator_ -=
        static_cast<int64_t>(adjustment) * static_cast<int64_t>(sampleRate_);
    return adjustment;
  }

  uint32_t TargetQueueFrames() const noexcept { return targetQueueFrames_; }

private:
  uint32_t sampleRate_ = 0;
  uint32_t targetQueueFrames_ = 0;
  int64_t inputFrameRemainderNumerator_ = 0;
};
