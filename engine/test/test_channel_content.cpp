#include "doctest.h"
#include "ChannelContentDetector.h"

#include <array>
#include <cstdint>

namespace {
constexpr uint32_t kFivePointOneBackMask = 0x3Fu;
}

TEST_CASE("six-channel endpoint carrying paired front stereo content selects PCM")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  for (size_t frame = 0; frame < 512; ++frame)
  {
    samples[frame * 6] = 0.2f;
    samples[frame * 6 + 1] = -0.2f;
  }
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());
}

TEST_CASE("a center-only speaker signal selects multichannel encoding")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6 + 2] = 0.1f;
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("an isolated front-left or front-right speaker signal selects multichannel encoding")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};

  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6] = 0.1f; // Front Left only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK(detector.IsMultichannelActive());

  detector.Reset();
  samples.fill(0.0f);
  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6 + 1] = 0.1f; // Front Right only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("center together with either front channel selects multichannel encoding")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  for (size_t frame = 0; frame < 512; ++frame)
  {
    samples[frame * 6] = 0.1f;
    samples[frame * 6 + 2] = 0.1f;
  }
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("a single LFE or surround channel is never mistaken for stereo")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};

  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6 + 3] = 0.1f; // LFE only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());

  detector.Reset();
  samples.fill(0.0f);
  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6 + 4] = 0.1f; // Surround Left only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("two active channels including LFE select multichannel encoding")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  for (size_t frame = 0; frame < 512; ++frame)
  {
    samples[frame * 6] = 0.1f;
    samples[frame * 6 + 3] = 0.1f;
  }
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("Auto isolated-speaker encoding can be disabled without downmixing rear channels")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true,
                     ChannelContentDetector::kDefaultMultichannelHoldMs, false);
  std::array<float, 512 * 6> samples{};

  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6] = 0.1f; // Front Left only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());

  detector.Reset();
  samples.fill(0.0f);
  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6 + 2] = 0.1f; // Center only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());

  detector.Reset();
  samples.fill(0.0f);
  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6 + 4] = 0.1f; // Rear Left only.
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK(detector.IsMultichannelActive());
}

TEST_CASE("a sequential Windows 5.1 speaker test keeps every isolated channel encoded")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};

  for (unsigned channel = 0; channel < 6; ++channel)
  {
    samples.fill(0.0f);
    for (size_t frame = 0; frame < 512; ++frame)
      samples[frame * 6 + channel] = 0.1f;

    detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
    CHECK(detector.IsAudioActive());
    CHECK(detector.IsMultichannelActive());
  }
}

TEST_CASE("multichannel classification has a five-second hold while front audio continues")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  for (size_t frame = 0; frame < 512; ++frame)
  {
    samples[frame * 6] = 0.1f;
    samples[frame * 6 + 1] = 0.1f;
    samples[frame * 6 + 2] = 0.1f;
  }
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  REQUIRE(detector.IsMultichannelActive());

  for (int i = 0; i < 469; ++i)
  {
    for (size_t frame = 0; frame < 512; ++frame)
    {
      samples[frame * 6] = 0.1f;
      samples[frame * 6 + 1] = 0.1f;
      samples[frame * 6 + 2] = 0.0f;
    }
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
  for (size_t frame = 0; frame < 512; ++frame)
  {
    samples[frame * 6] = 0.1f;
    samples[frame * 6 + 4] = 0.1f;
  }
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
  for (size_t frame = 0; frame < 512; ++frame)
    samples[frame * 6] = 0.1f;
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

TEST_CASE("low-level crosstalk on a discrete channel does not force DTS")
{
  ChannelContentDetector detector;
  detector.Configure(6, 48000, kFivePointOneBackMask, 32, true);
  std::array<float, 512 * 6> samples{};
  for (size_t frame = 0; frame < 512; ++frame)
  {
    samples[frame * 6] = 0.2f;
    samples[frame * 6 + 1] = 0.2f;
    samples[frame * 6 + 4] = 0.00005f; // Below -78 dBFS RMS.
  }
  detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512);
  CHECK(detector.IsAudioActive());
  CHECK_FALSE(detector.IsMultichannelActive());
}
