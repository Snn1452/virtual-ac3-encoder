// test_pcm_timing.cpp — PCM boundary and clock-drift contracts.
#include "doctest.h"
#include "PcmBoundarySmoother.h"
#include "PcmClockDriftController.h"
#include "PcmOutputFifo.h"
#include "PcmSignalDiagnostics.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

TEST_CASE("PCM fade-in starts at exact silence and reaches unity smoothly")
{
  std::array<float, 16> samples{};
  samples.fill(1.0f);

  PcmBoundarySmoother::FadeInHead(reinterpret_cast<uint8_t*>(samples.data()),
                                  8, 2, 32, true, 4);

  CHECK(samples[0] == 0.0f);
  CHECK(samples[1] == 0.0f);
  CHECK(samples[2] > 0.0f);
  CHECK(samples[4] > samples[2]);
  CHECK(samples[6] == 1.0f);
  CHECK(samples[7] == 1.0f);
  CHECK(samples[8] == 1.0f);
}

TEST_CASE("PCM fade-out reaches exact silence without changing earlier frames")
{
  std::array<int16_t, 16> samples{};
  samples.fill(12000);

  PcmBoundarySmoother::FadeOutTail(reinterpret_cast<uint8_t*>(samples.data()),
                                   8, 2, 16, false, 4);

  CHECK(samples[6] == 12000);
  CHECK(samples[8] == 12000);
  CHECK(samples[10] < samples[8]);
  CHECK(samples[12] < samples[10]);
  CHECK(samples[14] == 0);
  CHECK(samples[15] == 0);
}

TEST_CASE("PCM drift controller corrects queue direction and has a deadband")
{
  PcmClockDriftController controller;
  controller.Configure(48000, 2000);

  CHECK(controller.Update(2300) < 0);
  CHECK(controller.Update(1700) > 0);
  CHECK(controller.Update(2020) == 0);
}

TEST_CASE("PCM drift correction stays within the configured ppm ceiling")
{
  PcmClockDriftController controller;
  controller.Configure(48000, 2000);

  const int maxDelta = static_cast<int>(
      (48000u * PcmClockDriftController::kMaximumCorrectionPpm + 999999u) / 1000000u);
  CHECK(std::abs(controller.Update(12000)) <= maxDelta);
  CHECK(std::abs(controller.Update(0)) <= maxDelta);
}

TEST_CASE("PCM drift queue measurement includes frames already queued in WASAPI")
{
  const uint32_t queued = PcmClockDriftController::MeasureQueueFrames(1312, 32, 16, 480);
  CHECK(queued == 1840);

  PcmClockDriftController controller;
  controller.Configure(48000, queued);
  CHECK(controller.Update(queued) == 0);
}

TEST_CASE("PCM drift queue measurement saturates without overflowing")
{
  CHECK(PcmClockDriftController::MeasureQueueFrames(
      std::numeric_limits<uint64_t>::max(), 1, 1, 1) ==
      std::numeric_limits<uint32_t>::max());
}

TEST_CASE("PCM signal diagnostics separates packet-edge jumps from normal sample steps")
{
  PcmSignalDiagnostics diagnostics;
  const std::array<float, 4> firstBlock{{0.1f, -0.1f, 0.2f, -0.2f}};
  const std::array<float, 4> secondBlock{{0.8f, -0.8f, 0.9f, -0.9f}};

  diagnostics.Observe(reinterpret_cast<const uint8_t*>(firstBlock.data()), 2, 2, 32, true);
  diagnostics.Observe(reinterpret_cast<const uint8_t*>(secondBlock.data()), 2, 2, 32, true);
  const auto stats = diagnostics.TakeSnapshot();

  REQUIRE(stats.channels == 2);
  CHECK(stats.channel[0].maxBlockBoundaryStep == doctest::Approx(0.6).epsilon(0.0001));
  CHECK(stats.channel[1].maxBlockBoundaryStep == doctest::Approx(0.6).epsilon(0.0001));
  CHECK(stats.channel[0].maxInternalStep == doctest::Approx(0.1).epsilon(0.0001));
  CHECK(stats.channel[1].maxInternalStep == doctest::Approx(0.1).epsilon(0.0001));
  CHECK(stats.channel[0].finiteSamples == 4);
}

TEST_CASE("PCM signal diagnostics reports the exact block and frame for internal and boundary jumps")
{
  PcmSignalDiagnostics diagnostics;
  const std::array<float, 4> firstBlock{{0.1f, -0.1f, 0.2f, -0.2f}};
  const std::array<float, 4> secondBlock{{0.8f, -0.8f, 0.85f, -0.85f}};

  diagnostics.Observe(reinterpret_cast<const uint8_t*>(firstBlock.data()), 2, 2, 32, true);
  diagnostics.Observe(reinterpret_cast<const uint8_t*>(secondBlock.data()), 2, 2, 32, true);
  const auto stats = diagnostics.TakeSnapshot();

  CHECK(stats.channel[0].internalStepBlock == 1);
  CHECK(stats.channel[0].internalStepFrame == 1);
  CHECK(stats.channel[0].internalStepBefore == doctest::Approx(0.1));
  CHECK(stats.channel[0].internalStepAfter == doctest::Approx(0.2));
  CHECK(stats.channel[0].boundaryStepBlock == 2);
  CHECK(stats.channel[0].boundaryStepFrame == 0);
  CHECK(stats.channel[0].boundaryStepBefore == doctest::Approx(0.2));
  CHECK(stats.channel[0].boundaryStepAfter == doctest::Approx(0.8));
  CHECK(stats.channel[0].boundaryStepsOver025 == 1);
  CHECK(stats.channel[0].boundaryStepTimeUs > 0);
}

TEST_CASE("PCM signal diagnostics counts non-finite and over-range float samples")
{
  PcmSignalDiagnostics diagnostics;
  const std::array<float, 4> samples{{
      std::numeric_limits<float>::quiet_NaN(),
      std::numeric_limits<float>::infinity(),
      1.25f,
      -0.5f
  }};

  diagnostics.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 2, 2, 32, true);
  const auto stats = diagnostics.TakeSnapshot();

  CHECK(stats.channel[0].nonFiniteSamples == 1);
  CHECK(stats.channel[1].nonFiniteSamples == 1);
  CHECK(stats.channel[0].overRangeSamples == 1);
  CHECK(stats.channel[1].overRangeSamples == 0);
  CHECK(stats.channel[0].peak == doctest::Approx(1.25));
}

TEST_CASE("PCM output FIFO retains resampler surplus across fixed WASAPI blocks")
{
  PcmOutputFifo fifo;
  REQUIRE(fifo.Configure(8, sizeof(int16_t) * 2));

  std::array<int16_t, 12> firstSamples{};
  for (int frame = 0; frame < 6; ++frame)
  {
    firstSamples[frame * 2] = static_cast<int16_t>(frame);
    firstSamples[frame * 2 + 1] = static_cast<int16_t>(frame + 100);
  }
  std::memcpy(fifo.WritableData(), firstSamples.data(), sizeof(firstSamples));
  REQUIRE(fifo.Commit(6));

  std::array<int16_t, 8> firstBlock{};
  CHECK(fifo.Read(reinterpret_cast<uint8_t*>(firstBlock.data()), 4) == 4);
  CHECK(firstBlock[0] == 0);
  CHECK(firstBlock[2] == 1);
  CHECK(firstBlock[6] == 3);
  CHECK(fifo.AvailableFrames() == 2);

  std::array<int16_t, 8> secondSamples{};
  for (int frame = 0; frame < 4; ++frame)
  {
    secondSamples[frame * 2] = static_cast<int16_t>(frame + 6);
    secondSamples[frame * 2 + 1] = static_cast<int16_t>(frame + 106);
  }
  std::memcpy(fifo.WritableData(), secondSamples.data(), sizeof(secondSamples));
  REQUIRE(fifo.Commit(4));

  std::array<int16_t, 8> secondBlock{};
  CHECK(fifo.Read(reinterpret_cast<uint8_t*>(secondBlock.data()), 4) == 4);
  CHECK(secondBlock[0] == 4);
  CHECK(secondBlock[2] == 5);
  CHECK(secondBlock[4] == 6);
  CHECK(secondBlock[6] == 7);
  CHECK(fifo.AvailableFrames() == 2);
}

TEST_CASE("PCM output FIFO rejects writes beyond preallocated capacity")
{
  PcmOutputFifo fifo;
  REQUIRE(fifo.Configure(4, sizeof(float) * 2));

  CHECK_FALSE(fifo.Commit(5));
  CHECK(fifo.FreeFrames() == 4);
}
