// test_pcm_timing.cpp — PCM boundary and clock-drift contracts.
#include "doctest.h"
#include "PcmBoundarySmoother.h"
#include "PcmClockDriftController.h"

#include <array>
#include <cmath>
#include <cstdint>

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

TEST_CASE("fractional PCM input correction accumulates without periodic frame jumps")
{
  PcmClockDriftController controller;
  controller.Configure(48000, 2000);

  int totalAdjustment = 0;
  for (int i = 0; i < 10; ++i)
    totalAdjustment += controller.NextInputFrameAdjustment(480, -10);
  CHECK(totalAdjustment == 1);

  totalAdjustment = 0;
  for (int i = 0; i < 10; ++i)
    totalAdjustment += controller.NextInputFrameAdjustment(480, 10);
  CHECK(totalAdjustment == -1);
}
