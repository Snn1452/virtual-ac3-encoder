// ChannelContentDetector.h
//
// Shared-mode endpoint channel counts describe the endpoint mix, not the source
// stream. Detect the number of channels carrying meaningful PCM energy instead.
#pragma once

#include "AudioActivityDetector.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

class ChannelContentDetector
{
public:
  static constexpr uint32_t kDefaultMultichannelHoldMs = 5000;
  static constexpr float kFloatChannelThreshold = AudioActivityDetector::kFloatThreshold;
  static constexpr int16_t kInt16ChannelThreshold = AudioActivityDetector::kInt16Threshold;
  static constexpr int32_t kInt32ChannelThreshold = AudioActivityDetector::kInt32Threshold;

  void Configure(unsigned channels, unsigned sampleRate, uint32_t channelMask,
                 unsigned bitsPerSample, bool isFloat,
                 uint32_t multichannelHoldMs = kDefaultMultichannelHoldMs) noexcept
  {
    channels_ = channels;
    sampleRate_ = sampleRate;
    channelMask_ = channelMask;
    bitsPerSample_ = bitsPerSample;
    isFloat_ = isFloat;
    const uint64_t holdProduct = static_cast<uint64_t>(sampleRate) * multichannelHoldMs;
    multichannelHoldFrames_ = std::max<uint64_t>(1, (holdProduct + 999u) / 1000u);
    multichannelFramesRemaining_ = 0;

    if (channels_ <= 2)
      unknownMultichannelLayout_ = false;
    else
      unknownMultichannelLayout_ = channelMask_ == 0 ||
          PopCount(channelMask_) != channels_ || (channelMask_ & 0x3u) != 0x3u;

    audioActivity_.Configure(sampleRate_, AudioActivityDetector::kDefaultSilenceTimeoutMs);
  }

  void Reset() noexcept
  {
    audioActivity_.Reset();
    multichannelFramesRemaining_ = 0;
  }

  void Observe(const uint8_t* interleaved, size_t frames) noexcept
  {
    if (!audioActivity_.Observe(interleaved, frames, channels_, bitsPerSample_, isFloat_))
    {
      multichannelFramesRemaining_ = 0;
      return;
    }

    if (channels_ <= 2)
      return;

    if (unknownMultichannelLayout_ || HasMoreThanTwoActiveChannels(interleaved, frames))
    {
      multichannelFramesRemaining_ = multichannelHoldFrames_;
      return;
    }

    const uint64_t frameCount = static_cast<uint64_t>(frames);
    multichannelFramesRemaining_ = frameCount >= multichannelFramesRemaining_
        ? 0
        : multichannelFramesRemaining_ - frameCount;
  }

  bool IsAudioActive() const noexcept { return audioActivity_.IsActive(); }

  bool IsMultichannelActive() const noexcept
  {
    return IsAudioActive() && (unknownMultichannelLayout_ || multichannelFramesRemaining_ > 0);
  }

private:
  static unsigned PopCount(uint32_t value) noexcept
  {
    unsigned count = 0;
    while (value)
    {
      value &= value - 1;
      ++count;
    }
    return count;
  }

  bool SampleExceedsThreshold(const uint8_t* sample) const noexcept
  {
    if (isFloat_ && bitsPerSample_ == 32)
    {
      float value = 0.0f;
      std::memcpy(&value, sample, sizeof(value));
      return std::isfinite(value) && std::fabs(value) > kFloatChannelThreshold;
    }
    if (!isFloat_ && bitsPerSample_ == 16)
    {
      int16_t value = 0;
      std::memcpy(&value, sample, sizeof(value));
      return value >= kInt16ChannelThreshold || value <= -kInt16ChannelThreshold;
    }
    if (!isFloat_ && bitsPerSample_ == 32)
    {
      int32_t value = 0;
      std::memcpy(&value, sample, sizeof(value));
      return value >= kInt32ChannelThreshold || value <= -kInt32ChannelThreshold;
    }
    return true;
  }

  bool HasMoreThanTwoActiveChannels(const uint8_t* interleaved, size_t frames) const noexcept
  {
    if (!interleaved || frames == 0)
      return false;

    const size_t bytesPerSample = bitsPerSample_ / 8;
    if (bytesPerSample == 0)
      return true;

    unsigned activeChannels = 0;
    unsigned channelIndex = 0;
    for (unsigned bit = 0; bit < 32; ++bit)
    {
      const uint32_t speaker = 1u << bit;
      if ((channelMask_ & speaker) == 0)
        continue;

      bool active = false;
      for (size_t frame = 0; frame < frames; ++frame)
      {
        const size_t sampleIndex = frame * channels_ + channelIndex;
        if (SampleExceedsThreshold(interleaved + sampleIndex * bytesPerSample))
        {
          active = true;
          break;
        }
      }

      if (active && ++activeChannels > 2)
        return true;

      ++channelIndex;
    }
    return false;
  }

  AudioActivityDetector audioActivity_;
  unsigned channels_ = 0;
  unsigned sampleRate_ = 0;
  unsigned bitsPerSample_ = 0;
  uint32_t channelMask_ = 0;
  bool isFloat_ = false;
  bool unknownMultichannelLayout_ = false;
  uint64_t multichannelHoldFrames_ = 240000;
  uint64_t multichannelFramesRemaining_ = 0;
};
