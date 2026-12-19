// test_audio_activity.cpp — digital-silence detection and carrier hangover contracts.
#include "doctest.h"
#include "AudioActivityDetector.h"
#include "Config.h"

#include <array>
#include <cstdint>

TEST_CASE("audio activity ignores digital silence and one-LSB integer dither")
{
  AudioActivityDetector detector;
  detector.Configure(48000, 750);

  std::array<float, 512 * 6> floatSilence{};
  CHECK_FALSE(detector.Observe(reinterpret_cast<const uint8_t*>(floatSilence.data()),
                               512, 6, 32, true));

  std::array<int16_t, 512 * 6> int16Silence{};
  int16Silence[0] = 1;
  CHECK_FALSE(AudioActivityDetector::HasSignal(reinterpret_cast<const uint8_t*>(int16Silence.data()),
                                                512, 6, 16, false));
  int16Silence[0] = 2;
  CHECK(AudioActivityDetector::HasSignal(reinterpret_cast<const uint8_t*>(int16Silence.data()),
                                          512, 6, 16, false));
}

TEST_CASE("audio activity detects signal in any of the 5.1 channels")
{
  AudioActivityDetector detector;
  detector.Configure(48000, 750);

  std::array<float, 512 * 6> samples{};
  samples[4] = 0.25f;
  CHECK(detector.Observe(reinterpret_cast<const uint8_t*>(samples.data()), 512, 6, 32, true));
  CHECK(detector.IsActive());
}

TEST_CASE("audio activity keeps the carrier through short gaps and idles after the hangover")
{
  AudioActivityDetector detector;
  detector.Configure(48000, 750);

  std::array<float, 512 * 6> audio{};
  audio[0] = 0.1f;
  std::array<float, 512 * 6> silence{};

  REQUIRE(detector.Observe(reinterpret_cast<const uint8_t*>(audio.data()), 512, 6, 32, true));

  for (int i = 0; i < 70; ++i)
    CHECK(detector.Observe(reinterpret_cast<const uint8_t*>(silence.data()), 512, 6, 32, true));
  CHECK(detector.IsActive());

  CHECK_FALSE(detector.Observe(reinterpret_cast<const uint8_t*>(silence.data()), 512, 6, 32, true));
  CHECK_FALSE(detector.IsActive());

  audio[0] = 0.05f;
  CHECK(detector.Observe(reinterpret_cast<const uint8_t*>(audio.data()), 512, 6, 32, true));
  CHECK(detector.IsActive());
}

TEST_CASE("audio activity supports signed 16-bit and 32-bit PCM thresholds")
{
  AudioActivityDetector detector;
  detector.Configure(48000, 750);

  std::array<int16_t, 6> s16{};
  s16[5] = -2;
  CHECK(detector.Observe(reinterpret_cast<const uint8_t*>(s16.data()), 1, 6, 16, false));

  detector.Reset();
  std::array<int32_t, 6> s32{};
  s32[2] = 67861;
  CHECK(detector.Observe(reinterpret_cast<const uint8_t*>(s32.data()), 1, 6, 32, false));
}

TEST_CASE("audio activity fails safe for unsupported PCM formats")
{
  const std::array<uint8_t, 8> unknown{};
  CHECK(AudioActivityDetector::HasSignal(unknown.data(), 1, 2, 24, false));
  CHECK_FALSE(AudioActivityDetector::HasSignal(nullptr, 1, 2, 32, true));
}

TEST_CASE("new configurations default to source-preserving no-upmix mode")
{
  const Config config;
  CHECK(config.upmix == "off");
}
