// test_encoder.cpp — contract tests for SpdifEncoder (PCM -> AC3 -> IEC 61937).
#include "doctest.h"
#include "SpdifEncoder.h"
#include "Config.h"
#include "MeterSharedState.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

namespace {

// IEC 61937 burst preamble Pa=0xF872, Pb=0x4E1F. Accept either byte order, since the
// only thing that matters is that the muxer produced a real burst (Phase 1 already
// proved ffmpeg can demux/decode it back to AC3).
bool HasIec61937Sync(const uint8_t* b)
{
  const bool le = (b[0] == 0x72 && b[1] == 0xF8 && b[2] == 0x1F && b[3] == 0x4E);
  const bool be = (b[0] == 0xF8 && b[1] == 0x72 && b[2] == 0x4E && b[3] == 0x1F);
  return le || be;
}

// DTS frame syncword: 0x7FFE8001 (16-bit core) in BE/LE, or 14-bit core in BE/LE.
// When DTS is encoded at full rate (1536 kbps), the 2048-byte DTS payload completely fills
// the S/PDIF slot, so the IEC 61937 preamble is omitted by FFmpeg and the burst begins
// directly with the DTS syncword.
bool HasDtsSync(const uint8_t* b)
{
  const bool be16 = (b[0] == 0x7F && b[1] == 0xFE && b[2] == 0x80 && b[3] == 0x01);
  const bool le16 = (b[0] == 0xFE && b[1] == 0x7F && b[2] == 0x01 && b[3] == 0x80);
  const bool be14 = (b[0] == 0x1F && b[1] == 0xFE && b[2] == 0x80 && b[3] == 0x00);
  const bool le14 = (b[0] == 0xFF && b[1] == 0x1F && b[2] == 0x00 && b[3] == 0xE8);
  return be16 || le16 || be14 || le14;
}

// Helper: init an encoder for `channels` interleaved samples in `fmt`.
bool InitFor(SpdifEncoder& enc, int channels, AVSampleFormat fmt, int rate = 48000,
             SpdifEncoder::Codec codec = SpdifEncoder::Codec::AC3,
             int64_t dtsBitRate = 768000, int encodedChannels = 6, bool frontOnlyTest = false)
{
  SpdifEncoder::Params p;
  p.codec = codec;
  p.sampleRate = rate;
  p.dtsBitRate = dtsBitRate;
  p.encodedChannels = encodedChannels;
  p.frontOnlyTest = frontOnlyTest;
  p.inSampleFmt = fmt;
  av_channel_layout_default(&p.inLayout, channels);
  const bool ok = enc.Init(p);
  av_channel_layout_uninit(&p.inLayout);
  return ok;
}

struct MemorySpdifInput
{
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t offset = 0;
};

int ReadMemorySpdif(void* opaque, uint8_t* buffer, int bufferSize)
{
  auto* input = static_cast<MemorySpdifInput*>(opaque);
  if (!input || !buffer || bufferSize <= 0 || input->offset >= input->size)
    return AVERROR_EOF;

  const size_t bytes = (std::min)(static_cast<size_t>(bufferSize), input->size - input->offset);
  std::memcpy(buffer, input->data + input->offset, bytes);
  input->offset += bytes;
  return static_cast<int>(bytes);
}

struct DecodedFrontLevels
{
  double leftSumSquares = 0.0;
  double rightSumSquares = 0.0;
  double centerSumSquares = 0.0;
  uint64_t sampleCount = 0;
  uint64_t centerSampleCount = 0;
  bool hasCenterChannel = false;

  double LeftRms() const
  {
    return sampleCount ? std::sqrt(leftSumSquares / static_cast<double>(sampleCount)) : 0.0;
  }

  double RightRms() const
  {
    return sampleCount ? std::sqrt(rightSumSquares / static_cast<double>(sampleCount)) : 0.0;
  }

  double CenterRms() const
  {
    return centerSampleCount
        ? std::sqrt(centerSumSquares / static_cast<double>(centerSampleCount)) : 0.0;
  }
};

struct SpdifDecodeResources
{
  AVFormatContext* format = nullptr;
  AVIOContext* io = nullptr;
  AVCodecContext* decoder = nullptr;
  AVPacket* packet = nullptr;
  AVFrame* frame = nullptr;

  ~SpdifDecodeResources()
  {
    if (packet) av_packet_free(&packet);
    if (frame) av_frame_free(&frame);
    if (decoder) avcodec_free_context(&decoder);
    if (format) avformat_close_input(&format);
    if (io)
    {
      av_freep(&io->buffer);
      avio_context_free(&io);
    }
  }
};

double ReadDecodedSample(const AVFrame* frame, int channel, int sample)
{
  const AVSampleFormat sampleFormat = static_cast<AVSampleFormat>(frame->format);
  const AVSampleFormat packedFormat = av_get_packed_sample_fmt(sampleFormat);
  const bool planar = av_sample_fmt_is_planar(sampleFormat) != 0;
  const int bytesPerSample = av_get_bytes_per_sample(sampleFormat);
  const int channels = frame->ch_layout.nb_channels;
  if (bytesPerSample <= 0 || channel < 0 || channel >= channels ||
      sample < 0 || sample >= frame->nb_samples)
    return 0.0;

  const uint8_t* plane = frame->extended_data[planar ? channel : 0];
  if (!plane)
    return 0.0;

  const size_t sampleIndex = planar
      ? static_cast<size_t>(sample)
      : static_cast<size_t>(sample) * static_cast<size_t>(channels) + static_cast<size_t>(channel);
  const uint8_t* value = plane + sampleIndex * static_cast<size_t>(bytesPerSample);

  switch (packedFormat)
  {
    case AV_SAMPLE_FMT_U8:
      return (static_cast<double>(*value) - 128.0) / 128.0;
    case AV_SAMPLE_FMT_S16:
    {
      int16_t sampleValue = 0;
      std::memcpy(&sampleValue, value, sizeof(sampleValue));
      return static_cast<double>(sampleValue) / 32768.0;
    }
    case AV_SAMPLE_FMT_S32:
    {
      int32_t sampleValue = 0;
      std::memcpy(&sampleValue, value, sizeof(sampleValue));
      return static_cast<double>(sampleValue) / 2147483648.0;
    }
    case AV_SAMPLE_FMT_S64:
    {
      int64_t sampleValue = 0;
      std::memcpy(&sampleValue, value, sizeof(sampleValue));
      return static_cast<double>(sampleValue) / 9223372036854775808.0;
    }
    case AV_SAMPLE_FMT_FLT:
    {
      float sampleValue = 0.0f;
      std::memcpy(&sampleValue, value, sizeof(sampleValue));
      return std::isfinite(sampleValue) ? static_cast<double>(sampleValue) : 0.0;
    }
    case AV_SAMPLE_FMT_DBL:
    {
      double sampleValue = 0.0;
      std::memcpy(&sampleValue, value, sizeof(sampleValue));
      return std::isfinite(sampleValue) ? sampleValue : 0.0;
    }
    default:
      return 0.0;
  }
}

bool AccumulateDecodedFrames(AVCodecContext* decoder, AVFrame* frame, DecodedFrontLevels& levels)
{
  for (;;)
  {
    const int result = avcodec_receive_frame(decoder, frame);
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
      return true;
    if (result < 0)
      return false;

    const int leftChannel = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_FRONT_LEFT);
    const int rightChannel = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_FRONT_RIGHT);
    const int centerChannel = av_channel_layout_index_from_channel(&frame->ch_layout, AV_CHAN_FRONT_CENTER);
    if (leftChannel < 0 || rightChannel < 0)
    {
      av_frame_unref(frame);
      return false;
    }

    if (centerChannel >= 0)
      levels.hasCenterChannel = true;
    for (int i = 0; i < frame->nb_samples; ++i)
    {
      const double left = ReadDecodedSample(frame, leftChannel, i);
      const double right = ReadDecodedSample(frame, rightChannel, i);
      levels.leftSumSquares += left * left;
      levels.rightSumSquares += right * right;
      ++levels.sampleCount;
      if (centerChannel >= 0)
      {
        const double center = ReadDecodedSample(frame, centerChannel, i);
        levels.centerSumSquares += center * center;
        ++levels.centerSampleCount;
      }
    }
    av_frame_unref(frame);
  }
}

bool SendPacketAndAccumulate(AVCodecContext* decoder, AVPacket* packet, AVFrame* frame,
                             DecodedFrontLevels& levels)
{
  const int result = avcodec_send_packet(decoder, packet);
  return result >= 0 && AccumulateDecodedFrames(decoder, frame, levels);
}

bool FlushDecoder(AVCodecContext* decoder, AVFrame* frame, DecodedFrontLevels& levels)
{
  const int result = avcodec_send_packet(decoder, nullptr);
  if (result < 0 && result != AVERROR_EOF)
    return false;
  return AccumulateDecodedFrames(decoder, frame, levels);
}

bool EncodeStereoTestSignal(SpdifEncoder::Codec codec, int encodedChannels,
                            std::vector<uint8_t>& encodedBursts)
{
  SpdifEncoder encoder;
  const int64_t bitRate = codec == SpdifEncoder::Codec::DTS ? 1536000 : 640000;
  if (!InitFor(encoder, 2, AV_SAMPLE_FMT_FLT, 48000, codec, bitRate, encodedChannels))
    return false;

  const int framesPerPacket = encoder.FramesPerPacket();
  std::vector<float> input(static_cast<size_t>(framesPerPacket) * 2);
  std::vector<uint8_t> burst(SpdifEncoder::kMaxBytesPerPacket);
  constexpr int kPacketCount = 16;
  constexpr double kLeftAmplitude = 0.20;
  constexpr double kRightAmplitude = 0.12;
  constexpr double kLeftFrequency = 440.0;
  constexpr double kRightFrequency = 997.0;
  const int expectedBurstBytes = codec == SpdifEncoder::Codec::AC3 ? 6144 : 2048;

  for (int packetIndex = 0; packetIndex < kPacketCount; ++packetIndex)
  {
    for (int i = 0; i < framesPerPacket; ++i)
    {
      const double time = static_cast<double>(packetIndex * framesPerPacket + i) / 48000.0;
      input[static_cast<size_t>(i) * 2] = static_cast<float>(
          kLeftAmplitude * std::sin(2.0 * 3.14159265358979323846 * kLeftFrequency * time));
      input[static_cast<size_t>(i) * 2 + 1] = static_cast<float>(
          kRightAmplitude * std::sin(2.0 * 3.14159265358979323846 * kRightFrequency * time));
    }

    const int bytes = encoder.EncodePacket(reinterpret_cast<const uint8_t*>(input.data()),
                                           burst.data(), static_cast<int>(burst.size()));
    if (bytes <= 0 || bytes != expectedBurstBytes)
      return false;
    if (codec == SpdifEncoder::Codec::AC3 ? !HasIec61937Sync(burst.data()) : !HasDtsSync(burst.data()))
      return false;
    encodedBursts.insert(encodedBursts.end(), burst.begin(), burst.begin() + bytes);
  }

  return !encodedBursts.empty();
}

bool DecodeAc3SpdifFrontLevels(const std::vector<uint8_t>& encodedBursts, DecodedFrontLevels& levels)
{
  SpdifDecodeResources resources;
  MemorySpdifInput input{encodedBursts.data(), encodedBursts.size(), 0};
  resources.format = avformat_alloc_context();
  if (!resources.format)
    return false;

  uint8_t* ioBuffer = static_cast<uint8_t*>(av_malloc(32768));
  if (!ioBuffer)
    return false;

  resources.io = avio_alloc_context(ioBuffer, 32768, 0, &input, &ReadMemorySpdif, nullptr, nullptr);
  if (!resources.io)
  {
    av_free(ioBuffer);
    return false;
  }

  resources.format->pb = resources.io;
  resources.format->flags |= AVFMT_FLAG_CUSTOM_IO;
  const AVInputFormat* spdifDemuxer = av_find_input_format("spdif");
  if (!spdifDemuxer || avformat_open_input(&resources.format, nullptr, spdifDemuxer, nullptr) < 0)
    return false;
  if (avformat_find_stream_info(resources.format, nullptr) < 0)
    return false;

  const int streamIndex = av_find_best_stream(resources.format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  if (streamIndex < 0)
    return false;

  const AVCodec* codec = avcodec_find_decoder(resources.format->streams[streamIndex]->codecpar->codec_id);
  if (!codec)
    return false;

  resources.decoder = avcodec_alloc_context3(codec);
  resources.packet = av_packet_alloc();
  resources.frame = av_frame_alloc();
  if (!resources.decoder || !resources.packet || !resources.frame)
    return false;
  if (avcodec_parameters_to_context(resources.decoder,
                                    resources.format->streams[streamIndex]->codecpar) < 0 ||
      avcodec_open2(resources.decoder, codec, nullptr) < 0)
    return false;

  int readResult = 0;
  while ((readResult = av_read_frame(resources.format, resources.packet)) >= 0)
  {
    if (resources.packet->stream_index == streamIndex &&
        !SendPacketAndAccumulate(resources.decoder, resources.packet, resources.frame, levels))
      return false;
    av_packet_unref(resources.packet);
  }

  if (readResult != AVERROR_EOF)
    return false;
  return FlushDecoder(resources.decoder, resources.frame, levels) && levels.sampleCount > 0;
}

bool DecodeDtsCoreFrontLevels(const std::vector<uint8_t>& encodedBursts, DecodedFrontLevels& levels)
{
  SpdifDecodeResources resources;
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_DTS);
  if (!codec)
    return false;

  resources.decoder = avcodec_alloc_context3(codec);
  resources.packet = av_packet_alloc();
  resources.frame = av_frame_alloc();
  if (!resources.decoder || !resources.packet || !resources.frame ||
      avcodec_open2(resources.decoder, codec, nullptr) < 0)
    return false;

  constexpr size_t kDtsBurstBytes = 2048;
  if (encodedBursts.empty() || encodedBursts.size() % kDtsBurstBytes != 0)
    return false;

  for (size_t offset = 0; offset < encodedBursts.size(); offset += kDtsBurstBytes)
  {
    const uint8_t* data = encodedBursts.data() + offset;
    if (!HasDtsSync(data) || av_new_packet(resources.packet, static_cast<int>(kDtsBurstBytes)) < 0)
      return false;
    std::memcpy(resources.packet->data, data, kDtsBurstBytes);
    const bool decoded = SendPacketAndAccumulate(resources.decoder, resources.packet,
                                                  resources.frame, levels);
    av_packet_unref(resources.packet);
    if (!decoded)
      return false;
  }

  return FlushDecoder(resources.decoder, resources.frame, levels) && levels.sampleCount > 0;
}

double DifferenceDb(double first, double second)
{
  if (first <= 0.0 || second <= 0.0)
    return std::numeric_limits<double>::infinity();
  return 20.0 * std::log10(first / second);
}

} // namespace

TEST_CASE("default audio configuration does not synthesize surround channels")
{
  const Config config;
  CHECK(config.upmix == "off");
  CHECK(config.encodedChannels == 6);
  CHECK(config.frontOnlyTest == false);
}

TEST_CASE("init: 5.1 float")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT));
  CHECK(enc.IsOpen());
  CHECK(enc.FramesPerPacket() == 1536);
  CHECK(enc.InChannels() == 6);
}

TEST_CASE("encode: 5.1 float -> 6144-byte IEC 61937 burst")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT));
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.25f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  int n = enc.EncodePacket(reinterpret_cast<uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  REQUIRE(n > 0);
  CHECK(n == 6144);
  CHECK(HasIec61937Sync(out.data()));
}

TEST_CASE("encode: 7.1 input is downmixed to 5.1")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 8, AV_SAMPLE_FMT_FLT));
  CHECK(enc.InChannels() == 8);
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 8, 0.1f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  int n = enc.EncodePacket(reinterpret_cast<uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  CHECK(n > 0);
  CHECK(HasIec61937Sync(out.data()));
}

TEST_CASE("encode: stereo input is accepted")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 2, AV_SAMPLE_FMT_FLT));
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 2, 0.1f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  CHECK(enc.EncodePacket(reinterpret_cast<uint8_t*>(in.data()), out.data(),
                         static_cast<int>(out.size())) > 0);
}

TEST_CASE("encode: 6-channel capture is encoded as genuine 2.0 AC3")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::AC3, 768000, 2));
  CHECK(enc.OutChannels() == 2);
  CHECK(enc.FramesPerPacket() == 1536);
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.0f);
  for (int i = 0; i < enc.FramesPerPacket(); ++i) {
    in[static_cast<size_t>(i) * 6] = 0.1f;
    in[static_cast<size_t>(i) * 6 + 1] = -0.1f;
  }
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  const int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(), static_cast<int>(out.size()));
  REQUIRE(n > 0);
  CHECK(n == 6144);
  CHECK(HasIec61937Sync(out.data()));
}

TEST_CASE("encode: 16-bit integer input is accepted")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_S16));
  std::vector<int16_t> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 1000);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  int n = enc.EncodePacket(reinterpret_cast<uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  CHECK(n > 0);
  CHECK(HasIec61937Sync(out.data()));
}

TEST_CASE("encode: consecutive packets keep producing bursts")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT));
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.2f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  int produced = 0;
  for (int i = 0; i < 10; ++i)
    if (enc.EncodePacket(reinterpret_cast<uint8_t*>(in.data()), out.data(),
                         static_cast<int>(out.size())) == 6144)
      ++produced;
  CHECK(produced >= 9); // allow at most one priming call to yield nothing
}

TEST_CASE("init: AC3-invalid sample rate fails cleanly")
{
  SpdifEncoder enc;
  CHECK_FALSE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 96000)); // AC3 supports 48/44.1/32k only
}

TEST_CASE("init: DTS 5.1 encoder (full rate 1536k and half rate 768k)")
{
  SpdifEncoder encFull;
  REQUIRE(InitFor(encFull, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::DTS, 1536000));
  CHECK(encFull.IsOpen());
  CHECK(encFull.FramesPerPacket() == 512);
  CHECK(encFull.InChannels() == 6);

  SpdifEncoder encHalf;
  REQUIRE(InitFor(encHalf, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::DTS, 768000));
  CHECK(encHalf.IsOpen());
  CHECK(encHalf.FramesPerPacket() == 512);
  CHECK(encHalf.InChannels() == 6);
}

TEST_CASE("DTS 5.1 -> 2048-byte IEC 61937 burst")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::DTS));
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.1f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);

  int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  REQUIRE(n > 0);
  CHECK(n == 2048);
  CHECK(HasIec61937Sync(out.data()));
}

TEST_CASE("DTS 5.1 -> 2048-byte burst (full rate 1536k)")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::DTS, 1536000));
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.1f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);

  int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  REQUIRE(n > 0);
  CHECK(n == 2048);
  CHECK((HasIec61937Sync(out.data()) || HasDtsSync(out.data())));
}

TEST_CASE("DTS 6-channel capture is encoded as genuine 2.0")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::DTS, 1536000, 2));
  CHECK(enc.OutChannels() == 2);
  CHECK(enc.FramesPerPacket() == 512);
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.0f);
  for (int i = 0; i < enc.FramesPerPacket(); ++i) {
    in[static_cast<size_t>(i) * 6] = 0.1f;
    in[static_cast<size_t>(i) * 6 + 1] = -0.1f;
  }
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  const int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(), static_cast<int>(out.size()));
  REQUIRE(n > 0);
  CHECK(n == 2048);
  CHECK((HasIec61937Sync(out.data()) || HasDtsSync(out.data())));
}

TEST_CASE("DTS 5.1 -> 2048-byte IEC 61937 burst (half rate 768k)")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::DTS, 768000));
  std::vector<float> in(static_cast<size_t>(enc.FramesPerPacket()) * 6, 0.1f);
  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);

  int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  REQUIRE(n > 0);
  CHECK(n == 2048);
  CHECK(HasIec61937Sync(out.data()));
}

TEST_CASE("diagnostic: 5.1 front-only mode forces all non-front channels to digital zero")
{
  const SpdifEncoder::Codec codecs[] = { SpdifEncoder::Codec::AC3, SpdifEncoder::Codec::DTS };
  for (const auto codec : codecs)
  {
    SpdifEncoder enc;
    REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, codec, 1536000, 6, true));
    CHECK(enc.OutChannels() == 6);

    const int frames = enc.FramesPerPacket();
    std::vector<float> in(static_cast<size_t>(frames) * 6, 0.0f);
    for (int i = 0; i < frames; ++i)
    {
      const size_t base = static_cast<size_t>(i) * 6;
      in[base + 0] = 0.25f;
      in[base + 1] = -0.125f;
      in[base + 2] = 0.40f;
      in[base + 3] = 0.35f;
      in[base + 4] = 0.30f;
      in[base + 5] = 0.20f;
    }

    std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
    const int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(),
                                   static_cast<int>(out.size()));
    REQUIRE(n > 0);
    CHECK(n == (codec == SpdifEncoder::Codec::AC3 ? 6144 : 2048));

    float peaks[6] = {};
    float rms[6] = {};
    enc.GetChannelLevels(peaks, rms);
    CHECK(peaks[0] == doctest::Approx(0.25f).epsilon(0.01f));
    CHECK(peaks[1] == doctest::Approx(0.125f).epsilon(0.01f));
    CHECK(rms[0] == doctest::Approx(0.25f).epsilon(0.01f));
    CHECK(rms[1] == doctest::Approx(0.125f).epsilon(0.01f));
    for (int ch = 2; ch < 6; ++ch)
    {
      CHECK(peaks[ch] == 0.0f);
      CHECK(rms[ch] == 0.0f);
    }
  }
}

TEST_CASE("roundtrip: stereo source keeps the same decoded front level in 2.0 and 5.1 AC3/DTS")
{
  const SpdifEncoder::Codec codecs[] = { SpdifEncoder::Codec::AC3, SpdifEncoder::Codec::DTS };
  for (const auto codec : codecs)
  {
    std::vector<uint8_t> stereoBursts;
    std::vector<uint8_t> surroundBursts;
    REQUIRE(EncodeStereoTestSignal(codec, 2, stereoBursts));
    REQUIRE(EncodeStereoTestSignal(codec, 6, surroundBursts));

    DecodedFrontLevels stereoLevels;
    DecodedFrontLevels surroundLevels;
    const bool stereoDecoded = codec == SpdifEncoder::Codec::AC3
        ? DecodeAc3SpdifFrontLevels(stereoBursts, stereoLevels)
        : DecodeDtsCoreFrontLevels(stereoBursts, stereoLevels);
    const bool surroundDecoded = codec == SpdifEncoder::Codec::AC3
        ? DecodeAc3SpdifFrontLevels(surroundBursts, surroundLevels)
        : DecodeDtsCoreFrontLevels(surroundBursts, surroundLevels);

    INFO("codec=" << (codec == SpdifEncoder::Codec::AC3 ? "AC-3" : "DTS")
         << ", 2.0 FL RMS=" << stereoLevels.LeftRms()
         << ", 5.1 FL RMS=" << surroundLevels.LeftRms()
         << ", 2.0 FR RMS=" << stereoLevels.RightRms()
         << ", 5.1 FR RMS=" << surroundLevels.RightRms()
         << ", 5.1 FC RMS=" << surroundLevels.CenterRms()
         << ", 5.1 has FC channel=" << surroundLevels.hasCenterChannel);
    REQUIRE(stereoDecoded);
    REQUIRE(surroundDecoded);
    CHECK(stereoLevels.sampleCount > 0);
    CHECK(surroundLevels.sampleCount > 0);
    CHECK(std::abs(DifferenceDb(surroundLevels.LeftRms(), stereoLevels.LeftRms())) < 1.0);
    CHECK(std::abs(DifferenceDb(surroundLevels.RightRms(), stereoLevels.RightRms())) < 1.0);
    REQUIRE(surroundLevels.hasCenterChannel);
    CHECK(surroundLevels.CenterRms() < 0.00001);
  }
}

TEST_CASE("latency: Config::GetEffectiveSafeFrames scales correctly")
{
  Config c;
  c.outputMode = "dts";
  c.latencyMode = "extreme";
  CHECK(c.GetEffectiveSafeFrames() == 512);

  c.latencyMode = "fast";
  CHECK(c.GetEffectiveSafeFrames() == 768);

  c.latencyMode = "balanced";
  CHECK(c.GetEffectiveSafeFrames() == 1024);

  c.latencyMode = "safe";
  CHECK(c.GetEffectiveSafeFrames() == 1536);

  c.latencyMode = "relaxed";
  CHECK(c.GetEffectiveSafeFrames() == 2048);

  // AC3 mode
  c.outputMode = "ac3";
  c.latencyMode = "extreme";
  CHECK(c.GetEffectiveSafeFrames() == 256);

  c.latencyMode = "fast";
  CHECK(c.GetEffectiveSafeFrames() == 512);

  c.latencyMode = "balanced";
  CHECK(c.GetEffectiveSafeFrames() == 768);

  c.latencyMode = "safe";
  CHECK(c.GetEffectiveSafeFrames() == 1024);

  c.latencyMode = "relaxed";
  CHECK(c.GetEffectiveSafeFrames() == 1536);

  // Custom numeric override
  c.safeFrames = 333;
  c.customSafeFrames = true;
  CHECK(c.GetEffectiveSafeFrames() == 333);
}

TEST_CASE("telemetry: SpdifEncoder calculates channel peak and RMS levels")
{
  SpdifEncoder enc;
  REQUIRE(InitFor(enc, 6, AV_SAMPLE_FMT_FLT, 48000, SpdifEncoder::Codec::AC3));
  const int fpp = enc.FramesPerPacket();
  std::vector<float> in(static_cast<size_t>(fpp) * 6, 0.0f);
  for (int i = 0; i < fpp; ++i)
  {
    in[static_cast<size_t>(i) * 6 + 0] = 0.5f;  // FL
    in[static_cast<size_t>(i) * 6 + 1] = -0.25f; // FR
  }

  std::vector<uint8_t> out(SpdifEncoder::kMaxBytesPerPacket);
  int n = enc.EncodePacket(reinterpret_cast<const uint8_t*>(in.data()), out.data(),
                           static_cast<int>(out.size()));
  REQUIRE(n > 0);

  float peaks[6] = {0};
  float rms[6] = {0};
  enc.GetChannelLevels(peaks, rms);
  CHECK(peaks[0] == doctest::Approx(0.5f).epsilon(0.01f));
  CHECK(peaks[1] == doctest::Approx(0.25f).epsilon(0.01f));
  CHECK(rms[0] == doctest::Approx(0.5f).epsilon(0.01f));
  CHECK(rms[1] == doctest::Approx(0.25f).epsilon(0.01f));
  CHECK(peaks[2] == doctest::Approx(0.0f).epsilon(0.001f));
  CHECK(peaks[3] == doctest::Approx(0.0f).epsilon(0.001f));
}

TEST_CASE("telemetry: MeterSharedMemory IPC producer and consumer transfer data")
{
  MeterSharedMemory producer;
  REQUIRE(producer.OpenProducer());
  MeterSharedState* pState = producer.Get();
  REQUIRE(pState != nullptr);
  pState->active = 1;
  pState->peakLevels[0] = 0.85f;
  pState->peakLevels[1] = 0.72f;
  pState->frameCounter = 12345;

  MeterSharedMemory consumer;
  REQUIRE(consumer.OpenConsumer());
  const MeterSharedState* cState = consumer.Get();
  REQUIRE(cState != nullptr);
  CHECK(cState->magic == kMeterMagic);
  CHECK(cState->active == 1);
  CHECK(cState->peakLevels[0] == doctest::Approx(0.85f));
  CHECK(cState->peakLevels[1] == doctest::Approx(0.72f));
  CHECK(cState->frameCounter == 12345);

  consumer.Close();
  producer.Close();
}

TEST_CASE("telemetry: RuntimeControlState parsing handles reload and gain trims")
{
  // Test parsing logic matching engine's LoadRuntimeControlState
  struct ControlState
  {
    bool stop = false;
    int reloadId = 0;
    std::array<float, 6> gainsDb{{0, 0, 0, 0, 0, 0}};
  } state;

  auto parseControl = [](const std::string& text, ControlState& s) {
    const char* keys[6] = {"fl_db", "fr_db", "c_db", "lfe_db", "sl_db", "sr_db"};
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line))
    {
      const size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      const std::string key = line.substr(0, eq);
      const std::string val = line.substr(eq + 1);
      if (key == "stop") s.stop = (val == "1");
      else if (key == "reload") s.reloadId = std::stoi(val);
      for (size_t i = 0; i < 6; ++i)
      {
        if (key == keys[i]) {
          s.gainsDb[i] = std::stof(val);
          break;
        }
      }
    }
  };

  std::string ini = "stop=0\nreload=15\nfl_db=-3.5\nfr_db=-3.5\nc_db=0\nlfe_db=-10\nsl_db=-60\nsr_db=0\n";
  parseControl(ini, state);

  CHECK(state.stop == false);
  CHECK(state.reloadId == 15);
  CHECK(state.gainsDb[0] == doctest::Approx(-3.5f));
  CHECK(state.gainsDb[1] == doctest::Approx(-3.5f));
  CHECK(state.gainsDb[2] == doctest::Approx(0.0f));
  CHECK(state.gainsDb[3] == doctest::Approx(-10.0f));
  CHECK(state.gainsDb[4] == doctest::Approx(-60.0f));
  CHECK(state.gainsDb[5] == doctest::Approx(0.0f));
}

// (The surround upmix is covered by a meaningful behavioral test in test_upmix.cpp:
//  it decodes the AC3 output and checks that energy actually lands in the surround channels.)
