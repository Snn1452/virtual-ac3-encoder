// PcmBoundarySmoother.h
//
// Applies short edge ramps when the real-time capture queue under-runs or samples
// are discarded for clock-drift correction. This prevents a discontinuous sample
// boundary from reaching the PCM renderer or the block encoder.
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
  static constexpr size_t kFadeFrames = 64;

  static void FadeOutTail(uint8_t* data, size_t frames, size_t channels,
                          unsigned bitsPerSample, bool isFloat) noexcept
  {
    Apply(data, frames, channels, bitsPerSample, isFloat, false);
  }

  static void FadeInHead(uint8_t* data, size_t frames, size_t channels,
                         unsigned bitsPerSample, bool isFloat) noexcept
  {
    Apply(data, frames, channels, bitsPerSample, isFloat, true);
  }

private:
  template <typename Sample>
  static void ApplyTyped(uint8_t* data, size_t frames, size_t channels, bool fadeIn) noexcept
  {
    const size_t count = std::min(frames, kFadeFrames);
    if (count == 0)
      return;

    auto* samples = reinterpret_cast<Sample*>(data);
    const size_t start = fadeIn ? 0 : frames - count;
    for (size_t frame = 0; frame < count; ++frame)
    {
      const double position = static_cast<double>(frame + 1) / static_cast<double>(count);
      const double gain = fadeIn ? position : 1.0 - position;
      const size_t sampleStart = (start + frame) * channels;
      for (size_t channel = 0; channel < channels; ++channel)
      {
        const size_t index = sampleStart + channel;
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

  static void Apply(uint8_t* data, size_t frames, size_t channels,
                    unsigned bitsPerSample, bool isFloat, bool fadeIn) noexcept
  {
    if (!data || frames == 0 || channels == 0)
      return;

    if (isFloat && bitsPerSample == 32)
      ApplyTyped<float>(data, frames, channels, fadeIn);
    else if (!isFloat && bitsPerSample == 16)
      ApplyTyped<int16_t>(data, frames, channels, fadeIn);
    else if (!isFloat && bitsPerSample == 32)
      ApplyTyped<int32_t>(data, frames, channels, fadeIn);
  }
};
