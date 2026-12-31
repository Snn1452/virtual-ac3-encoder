// PcmSignalDiagnostics.h
//
// Allocation-free signal metrics for locating PCM discontinuities between capture and render.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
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
    uint64_t internalStepBlock = 0;
    size_t internalStepFrame = 0;
    int64_t internalStepTimeUs = 0;
    double internalStepBefore = 0.0;
    double internalStepAfter = 0.0;
    double internalStepBeforePrevious = 0.0;
    double internalStepAfterNext = 0.0;
    uint8_t internalStepContextFlags = 0;
    uint64_t internalStepsOver025 = 0;
    uint64_t boundaryStepBlock = 0;
    size_t boundaryStepFrame = 0;
    int64_t boundaryStepTimeUs = 0;
    double boundaryStepBefore = 0.0;
    double boundaryStepAfter = 0.0;
    uint64_t boundaryStepsOver025 = 0;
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
    blockSequence_ = 0;
    previous_.fill(0.0);
    hasPrevious_.fill(false);
    ResetWindow();
  }

  void Observe(const uint8_t* interleaved, size_t frames, size_t channels,
               unsigned bitsPerSample, bool isFloat) noexcept
  {
    if (!interleaved || frames == 0 || channels == 0)
      return;

    const uint64_t blockSequence = ++blockSequence_;
    const int64_t monotonicTimeUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    constexpr double kLargeStepThreshold = 0.25;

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
      bool previousBeforeInBlockValid = false;
      double previousBeforeInBlock = 0.0;
      bool pendingInternalStepContext = false;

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
          previousBeforeInBlockValid = false;
          pendingInternalStepContext = false;
          if (frame + 1 == frames)
            hasPrevious_[channel] = false;
          continue;
        }

        if (pendingInternalStepContext)
        {
          stats.internalStepAfterNext = value;
          stats.internalStepContextFlags |= 0x02;
          pendingInternalStepContext = false;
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
          {
            const double delta = std::fabs(value - previous_[channel]);
            if (delta > stats.maxBlockBoundaryStep)
            {
              stats.maxBlockBoundaryStep = delta;
              stats.boundaryStepBlock = blockSequence;
              stats.boundaryStepFrame = frame;
              stats.boundaryStepTimeUs = monotonicTimeUs;
              stats.boundaryStepBefore = previous_[channel];
              stats.boundaryStepAfter = value;
            }
            if (delta >= kLargeStepThreshold)
              ++stats.boundaryStepsOver025;
          }
        }
        else if (previousInBlockValid)
        {
          const double delta = std::fabs(value - previousInBlock);
          if (delta > stats.maxInternalStep)
          {
            stats.maxInternalStep = delta;
            stats.internalStepBlock = blockSequence;
            stats.internalStepFrame = frame;
            stats.internalStepTimeUs = monotonicTimeUs;
            stats.internalStepBefore = previousInBlock;
            stats.internalStepAfter = value;
            stats.internalStepBeforePrevious = previousBeforeInBlock;
            stats.internalStepAfterNext = 0.0;
            stats.internalStepContextFlags = previousBeforeInBlockValid ? 0x01 : 0;
            pendingInternalStepContext = true;
          }
          if (delta >= kLargeStepThreshold)
            ++stats.internalStepsOver025;
        }

        if (previousInBlockValid)
        {
          previousBeforeInBlock = previousInBlock;
          previousBeforeInBlockValid = true;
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
      destination.internalStepBlock = source.internalStepBlock;
      destination.internalStepFrame = source.internalStepFrame;
      destination.internalStepTimeUs = source.internalStepTimeUs;
      destination.internalStepBefore = source.internalStepBefore;
      destination.internalStepAfter = source.internalStepAfter;
      destination.internalStepBeforePrevious = source.internalStepBeforePrevious;
      destination.internalStepAfterNext = source.internalStepAfterNext;
      destination.internalStepContextFlags = source.internalStepContextFlags;
      destination.internalStepsOver025 = source.internalStepsOver025;
      destination.boundaryStepBlock = source.boundaryStepBlock;
      destination.boundaryStepFrame = source.boundaryStepFrame;
      destination.boundaryStepTimeUs = source.boundaryStepTimeUs;
      destination.boundaryStepBefore = source.boundaryStepBefore;
      destination.boundaryStepAfter = source.boundaryStepAfter;
      destination.boundaryStepsOver025 = source.boundaryStepsOver025;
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
                   " ch%zu[peak=%.4f rms=%.4f step=%.4f@%lldus/b%llu:f%zu(%.4f>%.4f;ctx=%u[prev2=%.4f,next=%.4f])#%llu edge=%.4f@%lldus/b%llu:f%zu(%.4f>%.4f)#%llu nan=%llu >1=%llu]",
                   channel, stats.peak, stats.rms,
                   stats.maxInternalStep,
                   static_cast<long long>(stats.internalStepTimeUs),
                   static_cast<unsigned long long>(stats.internalStepBlock),
                   stats.internalStepFrame, stats.internalStepBefore, stats.internalStepAfter,
                   static_cast<unsigned>(stats.internalStepContextFlags),
                   stats.internalStepBeforePrevious, stats.internalStepAfterNext,
                   static_cast<unsigned long long>(stats.internalStepsOver025),
                   stats.maxBlockBoundaryStep,
                   static_cast<long long>(stats.boundaryStepTimeUs),
                   static_cast<unsigned long long>(stats.boundaryStepBlock),
                   stats.boundaryStepFrame, stats.boundaryStepBefore, stats.boundaryStepAfter,
                   static_cast<unsigned long long>(stats.boundaryStepsOver025),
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
    uint64_t internalStepBlock = 0;
    size_t internalStepFrame = 0;
    int64_t internalStepTimeUs = 0;
    double internalStepBefore = 0.0;
    double internalStepAfter = 0.0;
    double internalStepBeforePrevious = 0.0;
    double internalStepAfterNext = 0.0;
    uint8_t internalStepContextFlags = 0;
    uint64_t internalStepsOver025 = 0;
    uint64_t boundaryStepBlock = 0;
    size_t boundaryStepFrame = 0;
    int64_t boundaryStepTimeUs = 0;
    double boundaryStepBefore = 0.0;
    double boundaryStepAfter = 0.0;
    uint64_t boundaryStepsOver025 = 0;
  };

  void ResetWindow() noexcept
  {
    for (auto& channel : window_)
      channel = {};
    unsupportedPackets_ = 0;
  }

  size_t channelCount_ = 0;
  uint64_t blockSequence_ = 0;
  std::array<WindowChannel, kMaxChannels> window_{};
  std::array<double, kMaxChannels> previous_{};
  std::array<bool, kMaxChannels> hasPrevious_{};
  uint64_t unsupportedPackets_ = 0;
};
