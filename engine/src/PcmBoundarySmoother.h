// PcmBoundarySmoother.h
//
// Applies short, deterministic edge ramps to packed PCM without allocating.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

class PcmBoundarySmoother
{
public:
  static void FadeInHead(uint8_t* data, size_t frames, size_t channels,
                         unsigned bitsPerSample, bool isFloat, size_t fadeFrames) noexcept
  {
    Apply(data, frames, channels, bitsPerSample, isFloat, fadeFrames, true);
  }

  static void FadeOutTail(uint8_t* data, size_t frames, size_t channels,
                          unsigned bitsPerSample, bool isFloat, size_t fadeFrames) noexcept
  {
    Apply(data, frames, channels, bitsPerSample, isFloat, fadeFrames, false);
  }

private:
  template <typename Sample>
  static void ApplyTyped(uint8_t* data, size_t frames, size_t channels,
                         size_t fadeFrames, bool fadeIn) noexcept
  {
    const size_t count = std::min(frames, fadeFrames);
    if (count == 0)
      return;

    auto* samples = reinterpret_cast<Sample*>(data);
    const size_t firstFrame = fadeIn ? 0 : frames - count;
    const double denominator = count > 1 ? static_cast<double>(count - 1) : 1.0;
    for (size_t frame = 0; frame < count; ++frame)
    {
      const double position = count > 1 ? static_cast<double>(frame) / denominator : 1.0;
      const double gain = fadeIn ? position : 1.0 - position;
      const size_t firstSample = (firstFrame + frame) * channels;
      for (size_t channel = 0; channel < channels; ++channel)
      {
        const size_t index = firstSample + channel;
        const double value = static_cast<double>(samples[index]) * gain;
        if constexpr (std::is_floating_point_v<Sample>)
          samples[index] = static_cast<Sample>(value);
        else
          samples[index] = static_cast<Sample>(std::clamp(
              std::llround(value),
              static_cast<long long>(std::numeric_limits<Sample>::min()),
              static_cast<long long>(std::numeric_limits<Sample>::max())));
      }
    }
  }

  static void Apply(uint8_t* data, size_t frames, size_t channels, unsigned bitsPerSample,
                    bool isFloat, size_t fadeFrames, bool fadeIn) noexcept
  {
    if (!data || frames == 0 || channels == 0 || fadeFrames == 0)
      return;
    if (isFloat && bitsPerSample == 32)
      ApplyTyped<float>(data, frames, channels, fadeFrames, fadeIn);
    else if (!isFloat && bitsPerSample == 16)
      ApplyTyped<int16_t>(data, frames, channels, fadeFrames, fadeIn);
    else if (!isFloat && bitsPerSample == 32)
      ApplyTyped<int32_t>(data, frames, channels, fadeFrames, fadeIn);
  }
};
