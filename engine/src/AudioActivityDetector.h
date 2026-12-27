// AudioActivityDetector.h
//
// Detects audible PCM independently of upmixing. The hangover advances from PCM
// frames when packets arrive and from the steady clock when capture packets stop.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

class AudioActivityDetector
{
public:
  static constexpr uint32_t kDefaultSilenceTimeoutMs = 3000;
  static constexpr float kFloatThreshold = 0.0000316227766f; // -90 dBFS
  static constexpr int32_t kInt16Threshold = 2;               // nearest S16 step above -90 dBFS
  static constexpr int64_t kInt32Threshold = 67861;           // nearest S32 step above -90 dBFS

  void Configure(uint32_t sampleRate, uint32_t silenceTimeoutMs = kDefaultSilenceTimeoutMs) noexcept
  {
    const uint64_t timeoutProduct = static_cast<uint64_t>(sampleRate) * silenceTimeoutMs;
    silenceTimeoutFrames_ = std::max<uint64_t>(1, (timeoutProduct + 999u) / 1000u);
    silenceTimeout_ = std::chrono::milliseconds(std::max<uint32_t>(1, silenceTimeoutMs));
    Reset();
  }

  void Reset() noexcept
  {
    active_ = false;
    silentFrames_ = 0;
    lastSignalTime_ = {};
  }

  bool IsActive() const noexcept { return active_; }

  bool Update() noexcept
  {
    if (active_ && lastSignalTime_ != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() - lastSignalTime_ >= silenceTimeout_)
    {
      active_ = false;
      silentFrames_ = silenceTimeoutFrames_;
    }
    return active_;
  }

  bool Observe(const uint8_t* interleaved, size_t frames, size_t channels,
               unsigned bitsPerSample, bool isFloat) noexcept
  {
    Update();
    if (HasSignal(interleaved, frames, channels, bitsPerSample, isFloat))
    {
      active_ = true;
      silentFrames_ = 0;
      lastSignalTime_ = std::chrono::steady_clock::now();
      return true;
    }

    if (!active_ || frames == 0)
      return active_;

    const uint64_t frameCount = static_cast<uint64_t>(frames);
    const uint64_t remaining = silenceTimeoutFrames_ -
        std::min(silentFrames_, silenceTimeoutFrames_);
    if (frameCount >= remaining)
    {
      silentFrames_ = silenceTimeoutFrames_;
      active_ = false;
    }
    else
    {
      silentFrames_ += frameCount;
    }
    return active_;
  }

  static bool HasSignal(const uint8_t* interleaved, size_t frames, size_t channels,
                        unsigned bitsPerSample, bool isFloat) noexcept
  {
    if (!interleaved || frames == 0 || channels == 0)
      return false;
    if (frames > std::numeric_limits<size_t>::max() / channels)
      return true;

    const size_t sampleCount = frames * channels;
    if (isFloat && bitsPerSample == 32)
    {
      const auto* samples = reinterpret_cast<const float*>(interleaved);
      for (size_t i = 0; i < sampleCount; ++i)
      {
        const float value = samples[i];
        if (std::isfinite(value) && std::fabs(value) > kFloatThreshold)
          return true;
      }
      return false;
    }

    if (!isFloat && bitsPerSample == 16)
    {
      const auto* samples = reinterpret_cast<const int16_t*>(interleaved);
      for (size_t i = 0; i < sampleCount; ++i)
        if (samples[i] >= kInt16Threshold || samples[i] <= -kInt16Threshold)
          return true;
      return false;
    }

    if (!isFloat && bitsPerSample == 32)
    {
      const auto* samples = reinterpret_cast<const int32_t*>(interleaved);
      for (size_t i = 0; i < sampleCount; ++i)
      {
        const int64_t value = samples[i];
        if (value >= kInt32Threshold || value <= -kInt32Threshold)
          return true;
      }
      return false;
    }

    // Unknown sample formats are treated as active rather than risking lost audio.
    return true;
  }

private:
  uint64_t silenceTimeoutFrames_ = 36000;
  uint64_t silentFrames_ = 0;
  std::chrono::milliseconds silenceTimeout_{kDefaultSilenceTimeoutMs};
  std::chrono::steady_clock::time_point lastSignalTime_{};
  bool active_ = false;
};
