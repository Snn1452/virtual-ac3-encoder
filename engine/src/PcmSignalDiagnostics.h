// PcmSignalDiagnostics.h
//
// Allocation-free signal metrics for locating PCM discontinuities between capture and render.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

class PcmSignalDiagnostics
{
public:
  static constexpr size_t kMaxChannels = 8;

  struct ChannelSnapshot
  {
    double peak = 0.0;
    double rms = 0.0;
    double maxInternalStep = 0.0;
    double maxBlockBoundaryStep = 0.0;
    uint64_t finiteSamples = 0;
    uint64_t nonFiniteSamples = 0;
    uint64_t overRangeSamples = 0;
  };

  struct Snapshot
  {
    size_t channels = 0;
    std::array<ChannelSnapshot, kMaxChannels> channel{};
    uint64_t unsupportedPackets = 0;
  };

  void Reset() noexcept
  {
    channelCount_ = 0;
    previous_.fill(0.0);
    hasPrevious_.fill(false);
    ResetWindow();
  }

  void Observe(const uint8_t* interleaved, size_t frames, size_t channels,
               unsigned bitsPerSample, bool isFloat) noexcept
  {
    if (!interleaved || frames == 0 || channels == 0)
      return;

    const size_t trackedChannels = std::min(channels, kMaxChannels);
    if (trackedChannels != channelCount_)
    {
      previous_.fill(0.0);
      hasPrevious_.fill(false);
      channelCount_ = trackedChannels;
    }

    if (!((isFloat && bitsPerSample == 32) ||
          (!isFloat && (bitsPerSample == 16 || bitsPerSample == 32))))
    {
      ++unsupportedPackets_;
      return;
    }

    const size_t bytesPerSample = bitsPerSample / 8;
    for (size_t channel = 0; channel < trackedChannels; ++channel)
    {
      auto& stats = window_[channel];
      bool previousInBlockValid = false;
      double previousInBlock = 0.0;

      for (size_t frame = 0; frame < frames; ++frame)
      {
        const size_t sampleIndex = frame * channels + channel;
        const uint8_t* address = interleaved + sampleIndex * bytesPerSample;
        double value = 0.0;
        bool finite = true;

        if (isFloat)
        {
          float sample = 0.0f;
          std::memcpy(&sample, address, sizeof(sample));
          finite = std::isfinite(sample);
          value = finite ? static_cast<double>(sample) : 0.0;
        }
        else if (bitsPerSample == 16)
        {
          int16_t sample = 0;
          std::memcpy(&sample, address, sizeof(sample));
          value = static_cast<double>(sample) / 32768.0;
        }
        else
        {
          int32_t sample = 0;
          std::memcpy(&sample, address, sizeof(sample));
          value = static_cast<double>(sample) / 2147483648.0;
        }

        if (!finite)
        {
          ++stats.nonFiniteSamples;
          previousInBlockValid = false;
          if (frame + 1 == frames)
            hasPrevious_[channel] = false;
          continue;
        }

        const double magnitude = std::fabs(value);
        stats.peak = std::max(stats.peak, magnitude);
        stats.sumSquares += value * value;
        ++stats.finiteSamples;
        if (magnitude > 1.0)
          ++stats.overRangeSamples;

        if (frame == 0)
        {
          if (hasPrevious_[channel])
            stats.maxBlockBoundaryStep = std::max(
                stats.maxBlockBoundaryStep, std::fabs(value - previous_[channel]));
        }
        else if (previousInBlockValid)
        {
          stats.maxInternalStep = std::max(
              stats.maxInternalStep, std::fabs(value - previousInBlock));
        }

        previousInBlock = value;
        previousInBlockValid = true;
        previous_[channel] = value;
        hasPrevious_[channel] = true;
      }
    }
  }

  Snapshot TakeSnapshot() noexcept
  {
    Snapshot result;
    result.channels = channelCount_;
    result.unsupportedPackets = unsupportedPackets_;

    for (size_t channel = 0; channel < channelCount_; ++channel)
    {
      const auto& source = window_[channel];
      auto& destination = result.channel[channel];
      destination.peak = source.peak;
      destination.rms = source.finiteSamples
          ? std::sqrt(source.sumSquares / static_cast<double>(source.finiteSamples)) : 0.0;
      destination.maxInternalStep = source.maxInternalStep;
      destination.maxBlockBoundaryStep = source.maxBlockBoundaryStep;
      destination.finiteSamples = source.finiteSamples;
      destination.nonFiniteSamples = source.nonFiniteSamples;
      destination.overRangeSamples = source.overRangeSamples;
    }

    ResetWindow();
    return result;
  }

  void LogAndReset(FILE* stream, const char* tag) noexcept
  {
    if (!stream)
      return;

    const Snapshot snapshot = TakeSnapshot();
    std::fprintf(stream, "%s signal:", tag ? tag : "[PCM]");
    for (size_t channel = 0; channel < snapshot.channels; ++channel)
    {
      const auto& stats = snapshot.channel[channel];
      std::fprintf(stream,
                   " ch%zu[peak=%.4f rms=%.4f step=%.4f edge=%.4f nan=%llu >1=%llu]",
                   channel, stats.peak, stats.rms, stats.maxInternalStep,
                   stats.maxBlockBoundaryStep,
                   static_cast<unsigned long long>(stats.nonFiniteSamples),
                   static_cast<unsigned long long>(stats.overRangeSamples));
    }
    std::fprintf(stream, " unsupported=%llu\n",
                 static_cast<unsigned long long>(snapshot.unsupportedPackets));
  }

private:
  struct WindowChannel
  {
    double peak = 0.0;
    double sumSquares = 0.0;
    double maxInternalStep = 0.0;
    double maxBlockBoundaryStep = 0.0;
    uint64_t finiteSamples = 0;
    uint64_t nonFiniteSamples = 0;
    uint64_t overRangeSamples = 0;
  };

  void ResetWindow() noexcept
  {
    for (auto& channel : window_)
      channel = {};
    unsupportedPackets_ = 0;
  }

  size_t channelCount_ = 0;
  std::array<WindowChannel, kMaxChannels> window_{};
  std::array<double, kMaxChannels> previous_{};
  std::array<bool, kMaxChannels> hasPrevious_{};
  uint64_t unsupportedPackets_ = 0;
};
