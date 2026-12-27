// test_audio_activity.cpp — digital-silence detection and carrier hangover contracts.
#include "doctest.h"
#include "AudioActivityDetector.h"
#include "Config.h"
#include "PcmSampleNormalizer.h"

#include <array>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <thread>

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

TEST_CASE("configured three-second audio activity hold bridges Windows speaker-test gaps")
{
  AudioActivityDetector detector;
  detector.Configure(48000, 3000);

  std::array<float, 512 * 2> audio{};
  audio[0] = 0.1f;
  std::array<float, 512 * 2> silence{};
  REQUIRE(detector.Observe(reinterpret_cast<const uint8_t*>(audio.data()), 512, 2, 32, true));

  for (int i = 0; i < 281; ++i)
    CHECK(detector.Observe(reinterpret_cast<const uint8_t*>(silence.data()), 512, 2, 32, true));
  CHECK(detector.IsActive());

  CHECK_FALSE(detector.Observe(reinterpret_cast<const uint8_t*>(silence.data()), 512, 2, 32, true));
  CHECK_FALSE(detector.IsActive());
}

TEST_CASE("audio activity expires when capture stops delivering packets")
{
  AudioActivityDetector detector;
  detector.Configure(48000, 25);

  std::array<float, 512 * 2> audio{};
  audio[0] = 0.1f;
  REQUIRE(detector.Observe(reinterpret_cast<const uint8_t*>(audio.data()), 512, 2, 32, true));

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK_FALSE(detector.Update());
  CHECK_FALSE(detector.IsActive());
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


TEST_CASE("right-aligned 16-bit PCM in a 32-bit container is normalized to full scale")
{
  std::array<int32_t, 6> rightAligned{};
  rightAligned[0] = 0x00001000;
  rightAligned[1] = static_cast<int32_t>(0xFFFFF000u);
  std::vector<uint8_t> normalized;

  REQUIRE(PcmSampleNormalizer::NormalizeIfRightAligned(
      reinterpret_cast<const uint8_t*>(rightAligned.data()), 1, 6, 32, 16, false, normalized));
  REQUIRE(normalized.size() == sizeof(rightAligned));

  std::array<int32_t, 6> result{};
  std::memcpy(result.data(), normalized.data(), normalized.size());
  CHECK(result[0] == 0x10000000);
  CHECK(static_cast<uint32_t>(result[1]) == 0xF0000000u);
  CHECK(AudioActivityDetector::HasSignal(reinterpret_cast<const uint8_t*>(result.data()),
                                          1, 6, 32, false));
}

TEST_CASE("right-aligned 24-bit PCM in a 32-bit container is normalized")
{
  std::array<int32_t, 6> rightAligned{};
  rightAligned[0] = 0x00123456;
  rightAligned[1] = static_cast<int32_t>(0xFFEDCBAAu);
  std::vector<uint8_t> normalized;

  REQUIRE(PcmSampleNormalizer::NormalizeIfRightAligned(
      reinterpret_cast<const uint8_t*>(rightAligned.data()), 1, 6, 32, 24, false, normalized));
  std::array<int32_t, 6> result{};
  std::memcpy(result.data(), normalized.data(), normalized.size());
  CHECK(result[0] == 0x12345600);
  CHECK(static_cast<uint32_t>(result[1]) == 0xEDCBAA00u);
}

TEST_CASE("left-aligned PCM is left untouched")
{
  std::array<int32_t, 6> leftAligned{};
  leftAligned[0] = 0x10000000;
  leftAligned[1] = static_cast<int32_t>(0xF0000000u);
  std::vector<uint8_t> normalized;

  CHECK_FALSE(PcmSampleNormalizer::NormalizeIfRightAligned(
      reinterpret_cast<const uint8_t*>(leftAligned.data()), 1, 6, 32, 16, false, normalized));
  CHECK(normalized.empty());
}

TEST_CASE("digital silence and floating-point samples are never rewritten")
{
  std::array<int32_t, 6> silence{};
  std::vector<uint8_t> normalized;
  CHECK_FALSE(PcmSampleNormalizer::NormalizeIfRightAligned(
      reinterpret_cast<const uint8_t*>(silence.data()), 1, 6, 32, 16, false, normalized));

  std::array<float, 6> floating{};
  floating[0] = 0.25f;
  CHECK_FALSE(PcmSampleNormalizer::NormalizeIfRightAligned(
      reinterpret_cast<const uint8_t*>(floating.data()), 1, 6, 32, 16, true, normalized));
}
