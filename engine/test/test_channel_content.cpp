#include "doctest.h"
#include "ChannelContentDetector.h"

#include <array>
#include <cstdint>

namespace {
constexpr uint32_t kFivePointOneBackMask = 0x3Fu;
}

TEST_CASE("six-channel endpoint carrying stereo content selects PCM")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[0] = 0.2f;
  samples[1] = -0.2f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());
}

TEST_CASE("mono content mapped to center remains uncompressed PCM")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[2] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());
}

TEST_CASE("three active front and center channels select multichannel encoding")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[0] = 0.1f;
  samples[1] = 0.1f;
  samples[2] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("LFE or surround activity with stereo fronts selects multichannel encoding")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[0] = 0.1f;
  samples[1] = 0.1f;
  samples[3] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());

  detector.Reset();
  samples.fill(0.0f);
  samples[0] = 0.1f;
  samples[1] = 0.1f;
  samples[4] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("multichannel classification has a five-second hold while front audio continues")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[0] = 0.1f;
  samples[1] = 0.1f;
  samples[2] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  REQUIRE(detector.IsMultichannelActive());

  for (int i = 0; i < 469; ++i)
  {
    samples.fill(0.0f);
    samples[0] = 0.1f;
    samples[1] = 0.1f;
    detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  }
  CHECK_FALSE(detector.IsMultichannelActive());
  CHECK(detector.IsAudioActive());
}

TEST_CASE("a completed silence interval clears the previous channel layout")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[0] = 0.1f;
  samples[1] = 0.1f;
  samples[4] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  REQUIRE(detector.IsMultichannelActive());

  samples.fill(0.0f);
  for (int i = 0; i < 71; ++i)
    detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK_FALSE(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());
}

TEST_CASE("an unknown multichannel speaker mask fails safe instead of downmixing")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, 0, 32, true);
  std::array<float, 512 * 6> samples{};
  samples[0] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("two-channel endpoints always use the PCM route")
{
  ChannelContentDetector detector;
  detector.Configure(2, 48000, 0x3u, 32, true);
  std::array<float, 512 * 2> samples{};
  samples[0] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());
}
