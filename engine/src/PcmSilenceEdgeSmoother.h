// PcmSilenceEdgeSmoother.h
//
// Suppresses clicks at hard digital-silence edges in the PCM render path.
// Ordinary zero crossings and non-silent transients are left unchanged.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

class PcmSilenceEdgeSmoother
{
public:
  struct Stats
  {
    uint64_t fadeOutEdges = 0;
    uint64_t fadeInEdges = 0;
    uint64_t repairedSamples = 0;
  };

  static constexpr size_t kDefaultFadeFrames = 96; // 2 ms at 48 kHz
  static constexpr size_t kDefaultSustainedSilenceFrames = 24; // 0.5 ms at 48 kHz
  static constexpr double kDigitalSilenceThreshold = 0.00001;
  static constexpr double kEdgeThreshold = 0.005;
  static constexpr double kSingleSampleDropoutPeakThreshold = 0.05;
  static constexpr double kSingleSampleDropoutLevelRatio = 0.10;
  static constexpr double kSingleSampleNeighbourDeltaFloor = 0.02;
  static constexpr double kSingleSampleNeighbourDeltaRatio = 0.20;
  static constexpr double kSingleSampleDeviationFloor = 0.05;
  static constexpr double kSingleSampleDeviationRatio = 0.40;

  void Reset() noexcept
  {
    trailingSilenceFrames_.fill(0);
  }

  Stats Process(uint8_t* data, size_t frames, size_t channels,
                unsigned bitsPerSample, bool isFloat,
                size_t fadeFrames = kDefaultFadeFrames,
                size_t sustainedSilenceFrames = kDefaultSustainedSilenceFrames) noexcept
  {
    if (!data || frames == 0 || channels == 0 || channels > kMaxChannels ||
        fadeFrames < 2 || sustainedSilenceFrames == 0)
      return {};

    if (isFloat && bitsPerSample == 32)
      return ProcessTyped<float>(data, frames, channels, fadeFrames, sustainedSilenceFrames);
    if (!isFloat && bitsPerSample == 16)
      return ProcessTyped<int16_t>(data, frames, channels, fadeFrames, sustainedSilenceFrames);
    if (!isFloat && bitsPerSample == 32)
      return ProcessTyped<int32_t>(data, frames, channels, fadeFrames, sustainedSilenceFrames);
    return {};
  }

private:
  static constexpr size_t kMaxChannels = 8;

  template <typename Sample>
  static double ToNormalized(Sample sample) noexcept
  {
    if constexpr (std::is_floating_point_v<Sample>)
      return static_cast<double>(sample);
    else
      return static_cast<double>(sample) /
          (sizeof(Sample) == sizeof(int16_t) ? 32768.0 : 2147483648.0);
  }

  template <typename Sample>
  static void SetNormalized(Sample& sample, double value) noexcept
  {
    if constexpr (std::is_floating_point_v<Sample>)
      sample = static_cast<Sample>(value);
    else
    {
      constexpr double scale = sizeof(Sample) == sizeof(int16_t)
          ? 32768.0 : 2147483648.0;
      sample = static_cast<Sample>(std::clamp(
          std::llround(value * scale),
          static_cast<long long>(std::numeric_limits<Sample>::min()),
          static_cast<long long>(std::numeric_limits<Sample>::max())));
    }
  }

  template <typename Sample>
  static bool IsDigitalSilence(Sample sample) noexcept
  {
    return std::fabs(ToNormalized(sample)) <= kDigitalSilenceThreshold;
  }

  template <typename Sample>
  static size_t FindNextSustainedSilenceStart(const Sample* samples, size_t startFrame,
                                               size_t frames, size_t channel,
                                               size_t channels, size_t minimumFrames) noexcept
  {
    size_t frame = startFrame;
    while (frame < frames)
    {
      if (!IsDigitalSilence(samples[frame * channels + channel]))
      {
        ++frame;
        continue;
      }

      const size_t runStart = frame;
      while (frame < frames && IsDigitalSilence(samples[frame * channels + channel]))
        ++frame;
      if (frame - runStart >= minimumFrames)
        return runStart;
    }

    return frames;
  }

  template <typename Sample>
  static double PeakMagnitude(const Sample* samples, size_t firstFrame, size_t count,
                              size_t channel, size_t channels) noexcept
  {
    double peak = 0.0;
    for (size_t i = 0; i < count; ++i)
      peak = std::max(peak,
          std::fabs(ToNormalized(samples[(firstFrame + i) * channels + channel])));
    return peak;
  }

  template <typename Sample>
  static void ApplyFade(Sample* samples, size_t firstFrame, size_t count,
                        size_t channel, size_t channels, bool fadeIn) noexcept
  {
    if (count < 2)
      return;

    const double denominator = static_cast<double>(count - 1);
    for (size_t i = 0; i < count; ++i)
    {
      const double position = static_cast<double>(i) / denominator;
      const double gain = fadeIn ? position : 1.0 - position;
      auto& sample = samples[(firstFrame + i) * channels + channel];
      SetNormalized(sample, ToNormalized(sample) * gain);
    }
  }

  template <typename Sample>
  Stats ProcessTyped(uint8_t* data, size_t frames, size_t channels,
                     size_t fadeFrames, size_t minimumSilenceFrames) noexcept
  {
    auto* samples = reinterpret_cast<Sample*>(data);
    Stats result;

    for (size_t channel = 0; channel < channels; ++channel)
    {
      // Repair a single near-zero sample only when its surrounding samples are
      // same-polarity and locally continuous. This catches non-zero dropouts
      // (for example 0.73 -> 0.01 -> 0.72) without flattening real transients.
      for (size_t frame = 1; frame + 1 < frames; ++frame)
      {
        auto& currentSample = samples[frame * channels + channel];
        const double before = ToNormalized(samples[(frame - 1) * channels + channel]);
        const double current = ToNormalized(currentSample);
        const double after = ToNormalized(samples[(frame + 1) * channels + channel]);
        const double beforeMagnitude = std::fabs(before);
        const double afterMagnitude = std::fabs(after);
        const double referencePeak = std::max(beforeMagnitude, afterMagnitude);
        const double neighbourDelta = std::fabs(after - before);
        const double expected = before + (after - before) * 0.5;
        const double deviation = std::fabs(current - expected);

        if (before * after <= 0.0 ||
            std::min(beforeMagnitude, afterMagnitude) < kSingleSampleDropoutPeakThreshold ||
            std::fabs(current) > referencePeak * kSingleSampleDropoutLevelRatio ||
            neighbourDelta > std::max(kSingleSampleNeighbourDeltaFloor,
                                      referencePeak * kSingleSampleNeighbourDeltaRatio) ||
            deviation < std::max(kSingleSampleDeviationFloor,
                                 referencePeak * kSingleSampleDeviationRatio))
          continue;

        SetNormalized(currentSample, expected);
        ++result.repairedSamples;
      }

      const size_t previousSilence = std::min(
          trailingSilenceFrames_[channel], minimumSilenceFrames);
      size_t activeRunStart = 0;
      size_t scanStartFrame = 0;

      // Continue a fade-in when a sustained digital-silence run ended in the
      // preceding render block. Limit it so a following fade-out cannot overlap.
      if (previousSilence >= minimumSilenceFrames &&
          !IsDigitalSilence(samples[channel]))
      {
        const size_t nextSilenceStart = FindNextSustainedSilenceStart(
            samples, 0, frames, channel, channels, minimumSilenceFrames);
        const size_t activeFrames = nextSilenceStart;
        size_t fadeCount = std::min(fadeFrames, activeFrames);
        if (nextSilenceStart < frames)
          fadeCount = std::min(fadeCount, activeFrames / 2);

        if (fadeCount >= 2 &&
            PeakMagnitude(samples, 0, fadeCount, channel, channels) >= kEdgeThreshold)
        {
          ApplyFade(samples, 0, fadeCount, channel, channels, true);
          ++result.fadeInEdges;
          // The ramp begins at exact digital zero. Do not rediscover its own first
          // sample as an input silence edge during the scan below.
          activeRunStart = fadeCount;
          scanStartFrame = fadeCount;
        }
      }

      size_t frame = scanStartFrame;
      while (frame < frames)
      {
        if (!IsDigitalSilence(samples[frame * channels + channel]))
        {
          ++frame;
          continue;
        }

        const size_t runStart = frame;
        while (frame < frames && IsDigitalSilence(samples[frame * channels + channel]))
          ++frame;
        const size_t runEnd = frame;
        const size_t runLength = runEnd - runStart;
        const size_t combinedSilence = runLength +
            (runStart == 0 ? previousSilence : 0);

        if (combinedSilence < minimumSilenceFrames)
        {
          // Repair a short same-polarity zero dropout by interpolation. Opposite
          // polarity neighbours identify a normal waveform zero crossing.
          if (runStart > 0 && runEnd < frames)
          {
            const double before = ToNormalized(samples[(runStart - 1) * channels + channel]);
            const double after = ToNormalized(samples[runEnd * channels + channel]);
            if (before * after > 0.0 &&
                std::fabs(before) >= kSingleSampleDropoutPeakThreshold &&
                std::fabs(after) >= kSingleSampleDropoutPeakThreshold)
            {
              const double denominator = static_cast<double>(runLength + 1);
              for (size_t i = 0; i < runLength; ++i)
              {
                const double position = static_cast<double>(i + 1) / denominator;
                SetNormalized(samples[(runStart + i) * channels + channel],
                              before + (after - before) * position);
                ++result.repairedSamples;
              }
            }
          }
          continue;
        }

        if (runStart > activeRunStart)
        {
          const size_t availableFrames = runStart - activeRunStart;
          const size_t fadeCount = std::min(fadeFrames, availableFrames);
          if (fadeCount >= 2 &&
              PeakMagnitude(samples, runStart - fadeCount, fadeCount,
                            channel, channels) >= kEdgeThreshold)
          {
            ApplyFade(samples, runStart - fadeCount, fadeCount,
                      channel, channels, false);
            ++result.fadeOutEdges;
          }
        }

        activeRunStart = runEnd;
        if (runEnd < frames)
        {
          const size_t nextSilenceStart = FindNextSustainedSilenceStart(
              samples, runEnd, frames, channel, channels, minimumSilenceFrames);
          const size_t activeFrames = nextSilenceStart - runEnd;
          size_t fadeCount = std::min(fadeFrames, activeFrames);
          if (nextSilenceStart < frames)
            fadeCount = std::min(fadeCount, activeFrames / 2);

          if (fadeCount >= 2 &&
              PeakMagnitude(samples, runEnd, fadeCount, channel, channels) >= kEdgeThreshold)
          {
            ApplyFade(samples, runEnd, fadeCount, channel, channels, true);
            ++result.fadeInEdges;
            activeRunStart = runEnd + fadeCount;
            // Skip the samples just rewritten by this fade-in so its exact-zero
            // first frame is not mistaken for a fresh dropout by the same scan.
            frame = activeRunStart;
          }
        }
      }

      size_t trailing = 0;
      while (trailing < frames &&
             IsDigitalSilence(samples[(frames - trailing - 1) * channels + channel]))
        ++trailing;
      trailingSilenceFrames_[channel] = trailing == frames
          ? std::min(previousSilence + trailing, minimumSilenceFrames)
          : std::min(trailing, minimumSilenceFrames);
    }

    return result;
  }

  std::array<size_t, kMaxChannels> trailingSilenceFrames_{};
};
