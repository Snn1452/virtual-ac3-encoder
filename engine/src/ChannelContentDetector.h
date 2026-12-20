// ChannelContentDetector.h
//
// Shared-mode endpoint formats describe the endpoint mix, not an application's source
// stream. Classify the actual speaker channels carrying meaningful PCM energy instead.
#pragma once

#include "AudioActivityDetector.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

class ChannelContentDetector
{
public:
  static constexpr uint32_t kDefaultMultichannelHoldMs = 5000;
  static constexpr double kChannelRmsThreshold = 0.00012589254117941673; // -78 dBFS

  void Configure(unsigned channels, unsigned sampleRate, uint32_t channelMask,
                 unsigned bitsPerSample, bool isFloat,
                 uint32_t multichannelHoldMs = kDefaultMultichannelHoldMs,
                 bool encodeIsolatedSpeakers = true) noexcept
  {
    channels_ = channels;
    sampleRate_ = sampleRate;
    channelMask_ = channelMask;
    bitsPerSample_ = bitsPerSample;
    isFloat_ = isFloat;
    encodeIsolatedSpeakers_ = encodeIsolatedSpeakers;

    const uint64_t holdProduct = static_cast<uint64_t>(sampleRate_) * multichannelHoldMs;
    multichannelHoldFrames_ = std::max<uint64_t>(1, (holdProduct + 999u) / 1000u);
    multichannelFramesRemaining_ = 0;

    unknownMultichannelLayout_ = channels_ > 2 &&
        (channelMask_ == 0 || PopCount(channelMask_) != channels_ ||
         (channelMask_ & (kFrontLeft | kFrontRight)) != (kFrontLeft | kFrontRight));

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

    if (unknownMultichannelLayout_ || HasMultichannelContent(interleaved, frames))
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
  static constexpr uint32_t kFrontLeft = 0x00000001u;
  static constexpr uint32_t kFrontRight = 0x00000002u;
  static constexpr uint32_t kFrontCenter = 0x00000004u;
  static constexpr uint32_t kLowFrequency = 0x00000008u;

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

  double ReadSample(const uint8_t* sample) const noexcept
  {
    if (isFloat_ && bitsPerSample_ == 32)
    {
      float value = 0.0f;
      std::memcpy(&value, sample, sizeof(value));
      return std::isfinite(value) ? static_cast<double>(value) : 0.0;
    }
    if (!isFloat_ && bitsPerSample_ == 16)
    {
      int16_t value = 0;
      std::memcpy(&value, sample, sizeof(value));
      return static_cast<double>(value) / 32768.0;
    }
    if (!isFloat_ && bitsPerSample_ == 32)
    {
      int32_t value = 0;
      std::memcpy(&value, sample, sizeof(value));
      return static_cast<double>(value) / 2147483648.0;
    }

    // Unsupported formats must fail safe to multichannel rather than discard channels.
    return std::numeric_limits<double>::quiet_NaN();
  }

  bool IsChannelActive(const uint8_t* interleaved, size_t frames,
                       unsigned channelIndex) const noexcept
  {
    if (!interleaved || frames == 0)
      return false;

    const size_t bytesPerSample = bitsPerSample_ / 8;
    if (bytesPerSample == 0 || channelIndex >= channels_)
      return true;

    double sumSquares = 0.0;
    for (size_t frame = 0; frame < frames; ++frame)
    {
      const size_t sampleIndex = frame * channels_ + channelIndex;
      const double sample = ReadSample(interleaved + sampleIndex * bytesPerSample);
      if (!std::isfinite(sample))
        return true;
      sumSquares += sample * sample;
    }

    const double rms = std::sqrt(sumSquares / static_cast<double>(frames));
    return rms >= kChannelRmsThreshold;
  }

  bool HasMultichannelContent(const uint8_t* interleaved, size_t frames) const noexcept
  {
    if (!interleaved || frames == 0)
      return false;

    bool frontLeftActive = false;
    bool frontRightActive = false;
    bool centerActive = false;
    bool discreteOtherActive = false;
    unsigned channelIndex = 0;

    // WAVEFORMATEXTENSIBLE stores channels in ascending speaker-bit order.
    for (unsigned bit = 0; bit < 32; ++bit)
    {
      const uint32_t speaker = 1u << bit;
      if ((channelMask_ & speaker) == 0)
        continue;

      const bool active = IsChannelActive(interleaved, frames, channelIndex);
      if (active)
      {
        if (speaker == kFrontLeft)
          frontLeftActive = true;
        else if (speaker == kFrontRight)
          frontRightActive = true;
        else if (speaker == kFrontCenter)
          centerActive = true;
        else
          discreteOtherActive = true; // LFE, side/back surround, height, or other speaker.
      }
      ++channelIndex;
    }

    if (!encodeIsolatedSpeakers_)
    {
      // Previous Auto behaviour: isolated FL/FR and Center-only signals use PCM.
      const bool frontActive = frontLeftActive || frontRightActive;
      return discreteOtherActive || (centerActive && frontActive);
    }

    // Optional speaker-preserving behaviour for isolated front/center signals.
    return discreteOtherActive || centerActive || (frontLeftActive != frontRightActive);
  }

  AudioActivityDetector audioActivity_;
  unsigned channels_ = 0;
  unsigned sampleRate_ = 0;
  unsigned bitsPerSample_ = 0;
  uint32_t channelMask_ = 0;
  bool isFloat_ = false;
  bool encodeIsolatedSpeakers_ = true;
  bool unknownMultichannelLayout_ = false;
  uint64_t multichannelHoldFrames_ = 240000;
  uint64_t multichannelFramesRemaining_ = 0;
};
