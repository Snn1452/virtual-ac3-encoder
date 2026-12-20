// WasapiPassthrough.cpp — see WasapiPassthrough.h.
#include "WasapiPassthrough.h"
#include "PcmBoundarySmoother.h"

#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <avrt.h>
#include <algorithm>
#include <cstdint>
#include <numeric>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

namespace {

bool HasIec61937Sync(const uint8_t* data, size_t size)
{
  if (!data || size < 4)
    return false;

  const bool littleEndian = data[0] == 0x72 && data[1] == 0xF8 &&
                            data[2] == 0x1F && data[3] == 0x4E;
  const bool bigEndian = data[0] == 0xF8 && data[1] == 0x72 &&
                         data[2] == 0x4E && data[3] == 0x1F;
  return littleEndian || bigEndian;
}

bool HasDtsCoreSync(const uint8_t* data, size_t size)
{
  if (!data || size < 4)
    return false;

  const bool be16 = data[0] == 0x7F && data[1] == 0xFE &&
                    data[2] == 0x80 && data[3] == 0x01;
  const bool le16 = data[0] == 0xFE && data[1] == 0x7F &&
                    data[2] == 0x01 && data[3] == 0x80;
  const bool be14 = data[0] == 0x1F && data[1] == 0xFE &&
                    data[2] == 0x80 && data[3] == 0x00;
  const bool le14 = data[0] == 0xFF && data[1] == 0x1F &&
                    data[2] == 0x00 && data[3] == 0xE8;
  return be16 || le16 || be14 || le14;
}

bool HasValidCarrierBurst(const uint8_t* data, size_t size, SpdifEncoder::Codec codec)
{
  return HasIec61937Sync(data, size) ||
         (codec == SpdifEncoder::Codec::DTS && HasDtsCoreSync(data, size));
}

AVSampleFormat MapSampleFmt(const CaptureFormat& f)
{
  if (f.isFloat && f.bits == 32) return AV_SAMPLE_FMT_FLT;
  if (!f.isFloat && f.bits == 16) return AV_SAMPLE_FMT_S16;
  if (!f.isFloat && f.bits == 32) return AV_SAMPLE_FMT_S32;
  return AV_SAMPLE_FMT_NONE;
}

// Build the AC3-over-S/PDIF format. `extended` uses the full WAVEFORMATEXTENSIBLE_IEC61937
// (MSDN-canonical); otherwise a plain WAVEFORMATEXTENSIBLE (Kodi-style, broader compat).
void FillAc3Format(WAVEFORMATEXTENSIBLE_IEC61937& w, int rate, bool extended)
{
  ZeroMemory(&w, sizeof w);
  WAVEFORMATEXTENSIBLE& x = w.FormatExt;
  x.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  x.Format.nChannels = 2;                       // IEC 60958 carrier is 2-channel
  x.Format.nSamplesPerSec = rate;
  x.Format.wBitsPerSample = 16;
  x.Format.nBlockAlign = 4;
  x.Format.nAvgBytesPerSec = rate * 4;
  x.Samples.wValidBitsPerSample = 16;
  x.dwChannelMask = KSAUDIO_SPEAKER_5POINT1;    // hints encoded 5.1 content
  x.SubFormat = KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_DIGITAL;
  if (extended)
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE_IEC61937) - sizeof(WAVEFORMATEX);
    w.dwEncodedSamplesPerSec = rate;
    w.dwEncodedChannelCount = 6;
    w.dwAverageBytesPerSec = 0;
  }
  else
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  }
}

void FillDtsFormat(WAVEFORMATEXTENSIBLE_IEC61937& w, int rate, bool extended)
{
  ZeroMemory(&w, sizeof w);
  WAVEFORMATEXTENSIBLE& x = w.FormatExt;
  x.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  x.Format.nChannels = 2;
  x.Format.nSamplesPerSec = rate;
  x.Format.wBitsPerSample = 16;
  x.Format.nBlockAlign = 4;
  x.Format.nAvgBytesPerSec = rate * 4;
  x.Samples.wValidBitsPerSample = 16;
  x.dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
  x.SubFormat = KSDATAFORMAT_SUBTYPE_IEC61937_DTS;
  if (extended)
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE_IEC61937) - sizeof(WAVEFORMATEX);
    w.dwEncodedSamplesPerSec = rate;
    w.dwEncodedChannelCount = 6;
    w.dwAverageBytesPerSec = 0;
  }
  else
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  }
}
} // namespace

WasapiPassthrough::~WasapiPassthrough()
{
  Stop();
  if (dataEvent_) CloseHandle(dataEvent_);
  if (stopEvent_) CloseHandle(stopEvent_);
}

bool WasapiPassthrough::ProbeAc3(IMMDevice* dev, int rate)
{
  ComPtr<IAudioClient> c;
  if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c)))
    return false;
  WAVEFORMATEXTENSIBLE_IEC61937 w;
  FillAc3Format(w, rate, true);
  if (c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK)
    return true;
  FillAc3Format(w, rate, false);
  return c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK;
}

bool WasapiPassthrough::ProbeDts(IMMDevice* dev, int rate)
{
  ComPtr<IAudioClient> c;
  if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c)))
    return false;
  WAVEFORMATEXTENSIBLE_IEC61937 w;
  FillDtsFormat(w, rate, true);
  if (c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK)
    return true;
  FillDtsFormat(w, rate, false);
  return c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK;
}
bool WasapiPassthrough::Init(IMMDevice* dev, RingBuffer* ring, const CaptureFormat& capFmt,
                             const Params& p)
{
  dev_ = dev;
  ring_ = ring;
  capFmt_ = capFmt;
  params_ = p;
  if (!params_.audioDataEvent)
  {
    std::fprintf(stderr, "[WasapiPassthrough] capture audio event is required for idle wakeups.\n");
    return false;
  }
  capBytesPerFrame_ = capFmt.bytesPerFrame();
  activity_.Configure(capFmt.sampleRate, params_.silenceTimeoutMs);

  const int rate = static_cast<int>(capFmt.sampleRate);
  if (params_.codec == SpdifEncoder::Codec::DTS && rate != 48000)
  {
    std::fprintf(stderr, "[WasapiPassthrough] DTS mode currently requires 48000 Hz input.\n");
    return false;
  }
  if (params_.codec == SpdifEncoder::Codec::AC3 &&
      rate != 48000 && rate != 44100 && rate != 32000)
  {
    std::fprintf(stderr, "[WasapiPassthrough] AC3 capture rate %d unsupported; use 48000, 44100 or 32000 Hz.\n", rate);
    return false;
  }

  AVSampleFormat inFmt = MapSampleFmt(capFmt);
  if (inFmt == AV_SAMPLE_FMT_NONE)
  {
    std::fprintf(stderr, "[WasapiPassthrough] unsupported capture sample format (%u-bit %s)\n",
                 capFmt.bits, capFmt.isFloat ? "float" : "int");
    return false;
  }

  // Configure the encoder. Input = the capture layout; downmixed to 5.1 internally.
  SpdifEncoder::Params ep;
  ep.codec = params_.codec;
  ep.sampleRate = rate;
  ep.bitRate = params_.bitRate;
  ep.dtsBitRate = params_.dtsBitRate;
  ep.inSampleFmt = inFmt;
  ep.upmix = (params_.upmix != SpdifEncoder::Upmix::Off) ? params_.upmix
           : (params_.upmixSurround ? SpdifEncoder::Upmix::Surround : SpdifEncoder::Upmix::Off);
  if (capFmt.channelMask)
    av_channel_layout_from_mask(&ep.inLayout, capFmt.channelMask);
  else
    av_channel_layout_default(&ep.inLayout, static_cast<int>(capFmt.channels));

  bool encOk = enc_.Init(ep);
  av_channel_layout_uninit(&ep.inLayout);
  if (!encOk)
    return false;
  framesPerPacket_ = enc_.FramesPerPacket();
  burstBytes_ = static_cast<size_t>(framesPerPacket_) * kCarrierBytesPerFrame;
  if (framesPerPacket_ <= 0 || burstBytes_ == 0 || burstBytes_ > kMaxBurstBytes)
  {
    std::fprintf(stderr, "[WasapiPassthrough] invalid encoder frame/burst size: %d frames, %zu bytes\n",
                 framesPerPacket_, burstBytes_);
    return false;
  }

  if (!InitExclusive(rate))
    return false;

  const size_t pktBytes = static_cast<size_t>(framesPerPacket_) * capBytesPerFrame_;
  staging_.resize(pktBytes);
  silence_.assign(pktBytes, 0);
  burst_.resize(kMaxBurstBytes);
  silenceBurst_.resize(burstBytes_);
  if (!PrimeSilenceBurst())
    return false;

  burstOffset_ = burstBytes_;
  sharedMem_.OpenProducer();
  return true;
}

bool WasapiPassthrough::PrimeSilenceBurst()
{
  constexpr int kMaxPrimePackets = 32;
  for (int attempt = 0; attempt < kMaxPrimePackets; ++attempt)
  {
    const int bytes = enc_.EncodePacket(silence_.data(), burst_.data(),
                                        static_cast<int>(burst_.size()));
    if (bytes < 0)
    {
      std::fprintf(stderr, "[WasapiPassthrough] encoder failed while preparing a valid silence burst.\n");
      return false;
    }
    if (bytes == 0)
      continue;
    if (static_cast<size_t>(bytes) != burstBytes_ ||
        !HasValidCarrierBurst(burst_.data(), static_cast<size_t>(bytes), params_.codec))
    {
      std::fprintf(stderr,
                   "[WasapiPassthrough] encoder produced an invalid silence burst: %d bytes, expected %zu.\n",
                   bytes, burstBytes_);
      return false;
    }

    std::memcpy(silenceBurst_.data(), burst_.data(), burstBytes_);
    std::printf("[WasapiPassthrough] prepared a valid %s silence burst after %d encoder frame(s).\n",
                params_.codec == SpdifEncoder::Codec::DTS ? "DTS" : "AC-3", attempt + 1);
    return true;
  }

  std::fprintf(stderr,
               "[WasapiPassthrough] encoder did not produce a valid silence burst after %d frames.\n",
               kMaxPrimePackets);
  return false;
}

bool WasapiPassthrough::InitExclusive(int rate)
{
  HR_FAIL(dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client_),
          "Activate IAudioClient");

  WAVEFORMATEXTENSIBLE_IEC61937 w;
  const bool dtsMode = params_.codec == SpdifEncoder::Codec::DTS;
  auto fillFormat = [&](bool isExtended)
  {
    if (dtsMode) FillDtsFormat(w, rate, isExtended);
    else FillAc3Format(w, rate, isExtended);
  };
  bool extended = true;
  fillFormat(true);
  HRESULT hr = client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr);
  if (hr != S_OK)
  {
    FillAc3Format(w, rate, false);
    if (dtsMode) FillDtsFormat(w, rate, false);
    extended = false;
    hr = client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr);
  }
  if (hr != S_OK)
  {
    std::fprintf(stderr, "[WasapiPassthrough] device does not support %s passthrough (IsFormatSupported = %s).\n",
                 dtsMode ? "DTS" : "AC3", HrStr(hr).c_str());
    return false;
  }
  std::printf("[WasapiPassthrough] %s format accepted (%s WAVEFORMATEXTENSIBLE_IEC61937)\n",
              dtsMode ? "DTS" : "AC3", extended ? "extended" : "plain");

  REFERENCE_TIME defPeriod = 0;
  HR_FAIL(client_->GetDevicePeriod(&defPeriod, nullptr), "GetDevicePeriod");

  REFERENCE_TIME burstHns =
      static_cast<REFERENCE_TIME>(10000000.0 * framesPerPacket_ / rate + 0.5);
  REFERENCE_TIME bufferHns = burstHns > defPeriod ? burstHns : defPeriod;
  bool needNewClient = false;

  do
  {
    if (needNewClient)
      HR_FAIL(dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(client_.ReleaseAndGetAddressOf())),
              "re-Activate IAudioClient");

    hr = client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                             AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
                             bufferHns, bufferHns, &w.FormatExt.Format, nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
    {
      UINT32 alignedFrames = 0;
      HR_FAIL(client_->GetBufferSize(&alignedFrames), "GetBufferSize (align)");
      bufferHns = static_cast<REFERENCE_TIME>(10000.0 * 1000 / rate * alignedFrames + 0.5);
      needNewClient = true;
    }
    else if (hr == AUDCLNT_E_BUFFER_SIZE_ERROR || hr == AUDCLNT_E_INVALID_DEVICE_PERIOD ||
             hr == E_OUTOFMEMORY)
    {
      bufferHns -= defPeriod;
      needNewClient = false;
    }
    else
    {
      break;
    }
  } while (bufferHns >= defPeriod);

  if (FAILED(hr))
  {
    if (hr == static_cast<HRESULT>(0x8889000A))
    {
      std::fprintf(stderr,
                   "[WasapiPassthrough] exclusive Initialize failed: 0x8889000a (AUDCLNT_E_DEVICE_IN_USE).\n"
                   "  -> Device in use by another exclusive application or duplicate engine instance.\n");
    }
    else
    {
      std::fprintf(stderr, "[WasapiPassthrough] exclusive Initialize failed: %s\n", HrStr(hr).c_str());
    }
    return false;
  }

  HR_FAIL(client_->GetBufferSize(&bufferFrames_), "GetBufferSize");
  const uint64_t packetFrames = static_cast<uint64_t>(framesPerPacket_);
  const uint64_t renderFrames = static_cast<uint64_t>(bufferFrames_);
  const uint64_t offsetCycle = std::gcd(packetFrames, renderFrames);
  const uint64_t maximumFrames = renderFrames + packetFrames - offsetCycle;
  burstsPerBuffer_ = static_cast<int>((maximumFrames + packetFrames - 1) / packetFrames);
  if (burstsPerBuffer_ < 1)
  {
    std::fprintf(stderr, "[WasapiPassthrough] buffer (%u frames) is invalid\n", bufferFrames_);
    return false;
  }

  dataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!dataEvent_ || !stopEvent_) return false;
  HR_FAIL(client_->SetEventHandle(dataEvent_), "SetEventHandle");
  HR_FAIL(client_->GetService(__uuidof(IAudioRenderClient), &render_), "GetService(IAudioRenderClient)");

  std::printf("[WasapiPassthrough] exclusive buffer = %u frames (up to %d burst(s)/buffer, ~%.1f ms)\n",
              bufferFrames_, burstsPerBuffer_, 1000.0 * bufferFrames_ / rate);
  return true;
}

bool WasapiPassthrough::EncodeIntoBuffer(BYTE* out, bool& shouldStop)
{
  const size_t pktBytes = staging_.size();
  const uint32_t required = static_cast<uint32_t>(burstsPerBuffer_) * framesPerPacket_;
  const uint32_t primeTargetFrames = required + params_.safeFrames;
  const size_t primeTargetBytes = static_cast<size_t>(primeTargetFrames) * capBytesPerFrame_;
  const size_t totalBytes = static_cast<size_t>(bufferFrames_) * kCarrierBytesPerFrame;

  if (!primed_ && ring_->BytesAvailable() >= primeTargetBytes)
    primed_ = true;

  size_t outOff = 0;
  bool hadInput = false;
  while (outOff < totalBytes)
  {
    if (burstOffset_ >= burstBytes_)
    {
      const uint8_t* in = nullptr;
      const bool isPreroll = startupPrerollBurstsRemaining_ > 0;
      if (isPreroll)
      {
        in = silence_.data();
        --startupPrerollBurstsRemaining_;
      }
      else if (primed_)
      {
        // Advance the output timeline on every codec packet. If capture is short,
        // consume the available frames and pad only the missing tail; retaining a
        // partial packet here would replay stale audio after an inserted silence burst.
        std::fill(staging_.begin(), staging_.end(), 0);
        const size_t availableBytes = std::min(pktBytes, ring_->BytesAvailable());
        const size_t readableBytes = availableBytes - (availableBytes % capBytesPerFrame_);
        const size_t got = readableBytes ? ring_->Read(staging_.data(), readableBytes) : 0;
        const size_t readFrames = got / capBytesPerFrame_;
        in = staging_.data();
        hadInput = got > 0;

        if (readFrames > 0 && fadeInNextPacket_)
        {
          PcmBoundarySmoother::FadeInHead(staging_.data(), readFrames, capFmt_.channels,
                                          capFmt_.bits, capFmt_.isFloat);
          fadeInNextPacket_ = false;
        }

        if (readFrames < static_cast<size_t>(framesPerPacket_))
        {
          ++inputUnderrunCount_;
          if (inputUnderrunCount_ == 1 || (inputUnderrunCount_ % 100) == 0)
            std::fprintf(stderr,
                         "[WasapiPassthrough] capture underrun: %zu of %d PCM frames available; padding the missing frames with silence.\\n",
                         readFrames, framesPerPacket_);
          if (readFrames > 0)
            PcmBoundarySmoother::FadeOutTail(staging_.data(), readFrames, capFmt_.channels,
                                             capFmt_.bits, capFmt_.isFloat);
          fadeInNextPacket_ = true;
        }
      }
      else
      {
        in = silence_.data();
      }

      if (!isPreroll)
        activity_.Observe(in, static_cast<size_t>(framesPerPacket_), capFmt_.channels,
                          capFmt_.bits, capFmt_.isFloat);

      const int bytes = enc_.EncodePacket(in, burst_.data(), static_cast<int>(burst_.size()));
      const bool validBurst = bytes == static_cast<int>(burstBytes_) &&
                              HasValidCarrierBurst(burst_.data(), burstBytes_, params_.codec);
      if (!validBurst)
      {
        static int fallbackLogs = 0;
        if (fallbackLogs < 10)
        {
          std::fprintf(stderr,
                       "[WasapiPassthrough] encoder returned %d bytes for a %zu-byte burst; "
                       "sending a valid silent burst instead.\n",
                       bytes, burstBytes_);
          ++fallbackLogs;
        }
        std::memcpy(burst_.data(), silenceBurst_.data(), burstBytes_);
      }

      burstOffset_ = 0;
    }

    const size_t bytesAvailable = burstBytes_ - burstOffset_;
    const size_t bytesToCopy = std::min(totalBytes - outOff, bytesAvailable);
    std::memcpy(out + outOff, burst_.data() + burstOffset_, bytesToCopy);
    outOff += bytesToCopy;
    burstOffset_ += bytesToCopy;
  }

  shouldStop = AudioActivityDetector::ShouldStopBitstream(params_.stopBitstreamDuringSilence,
                                                          activity_.IsActive());
  return hadInput;
}

void WasapiPassthrough::SetMeterActive(bool active)
{
  if (!sharedMem_.IsOpen())
    return;

  MeterSharedState* ms = sharedMem_.Get();
  if (!ms)
    return;

  ms->active = active ? 1u : 0u;
  ms->sampleRate = static_cast<uint32_t>(capFmt_.sampleRate);
  ms->channels = 6;
  ms->isDts = (params_.codec == SpdifEncoder::Codec::DTS ? 1u : 0u);
  ms->safeFrames = params_.safeFrames;
  if (!active)
  {
    for (int i = 0; i < 6; ++i)
    {
      ms->peakLevels[i] = 0.0f;
      ms->rmsLevels[i] = 0.0f;
    }
  }
}

bool WasapiPassthrough::StartOutput()
{
  if (!client_ || !render_)
    return false;

  const HRESULT resetHr = client_->Reset();
  if (FAILED(resetHr))
  {
    std::fprintf(stderr, "[WasapiPassthrough] Reset before stream start failed: %s\n",
                 HrStr(resetHr).c_str());
    return false;
  }

  cycle_ = 0;
  minAvail_ = 0xFFFFFFFFu;
  primed_ = false;
  fadeInNextPacket_ = true;
  burstOffset_ = burstBytes_;
  activity_.Reset();

  if (params_.stopBitstreamDuringSilence)
  {
    if (!AudioActivityDetector::HasSignal(staging_.data(), static_cast<size_t>(framesPerPacket_),
                                          capFmt_.channels, capFmt_.bits, capFmt_.isFloat))
    {
      std::fprintf(stderr,
                   "[WasapiPassthrough] capture event reached output startup, but the first %d-frame packet "
                   "was below the audio threshold (%u ch, %u-bit %s).\n",
                   framesPerPacket_, capFmt_.channels, capFmt_.bits,
                   capFmt_.isFloat ? "float" : "integer");
      return false;
    }
    activity_.Observe(staging_.data(), static_cast<size_t>(framesPerPacket_),
                      capFmt_.channels, capFmt_.bits, capFmt_.isFloat);
  }
  else
  {
    // The carrier is deliberately continuous; start with valid digital silence
    // and let the same encoder stream transition into captured PCM when it arrives.
    activity_.Reset();
  }

  const uint32_t receiverLockPrerollMs = std::max<uint32_t>(1, params_.receiverPrerollMs);
  const uint64_t prerollFrames =
      (static_cast<uint64_t>(capFmt_.sampleRate) * receiverLockPrerollMs + 999u) / 1000u;
  const uint32_t prerollBursts = static_cast<uint32_t>(
      std::max<uint64_t>(1, (prerollFrames + static_cast<uint64_t>(framesPerPacket_) - 1) /
                               static_cast<uint64_t>(framesPerPacket_)));
  startupPrerollBurstsRemaining_ = prerollBursts;
  std::printf("[WasapiPassthrough] receiver pre-roll: %u ms (%u codec burst(s)).\n",
              receiverLockPrerollMs, prerollBursts);

  BYTE* out = nullptr;
  HRESULT hr = render_->GetBuffer(bufferFrames_, &out);
  if (FAILED(hr) || !out)
  {
    std::fprintf(stderr, "[WasapiPassthrough] initial GetBuffer failed: %s\n", HrStr(hr).c_str());
    startupPrerollBurstsRemaining_ = 0;
    client_->Reset();
    return false;
  }

  bool shouldStop = false;
  EncodeIntoBuffer(out, shouldStop);
  hr = render_->ReleaseBuffer(bufferFrames_, 0);
  if (FAILED(hr))
  {
    std::fprintf(stderr, "[WasapiPassthrough] initial ReleaseBuffer failed: %s\n", HrStr(hr).c_str());
    startupPrerollBurstsRemaining_ = 0;
    client_->Reset();
    return false;
  }

  if (params_.stopBitstreamDuringSilence && (!activity_.IsActive() || shouldStop))
  {
    std::fprintf(stderr,
                 "[WasapiPassthrough] startup pre-roll contained no active PCM; output remains armed. "
                 "active=%u stop=%u.\n",
                 activity_.IsActive() ? 1u : 0u, shouldStop ? 1u : 0u);
    startupPrerollBurstsRemaining_ = 0;
    client_->Reset();
    return false;
  }

  hr = client_->Start();
  if (FAILED(hr))
  {
    std::fprintf(stderr, "[WasapiPassthrough] client Start failed: %s\n", HrStr(hr).c_str());
    startupPrerollBurstsRemaining_ = 0;
    client_->Reset();
    return false;
  }

  SetMeterActive(true);
  if (sharedMem_.IsOpen())
  {
    MeterSharedState* ms = sharedMem_.Get();
    if (ms)
      ++ms->frameCounter;
  }

  if (params_.stopBitstreamDuringSilence)
    std::printf("[WasapiPassthrough] audible input detected; %s stream started (%u ms receiver pre-roll).\n",
                params_.codec == SpdifEncoder::Codec::DTS ? "DTS" : "AC-3",
                receiverLockPrerollMs);
  else
    std::printf("[WasapiPassthrough] continuous %s bitstream started; encoded silence is sent while idle.\n",
                params_.codec == SpdifEncoder::Codec::DTS ? "DTS" : "AC-3");
  return true;
}

void WasapiPassthrough::StopOutput()
{
  if (client_)
  {
    const HRESULT stopHr = client_->Stop();
    if (FAILED(stopHr))
      std::fprintf(stderr, "[WasapiPassthrough] client Stop failed: %s\n", HrStr(stopHr).c_str());

    const HRESULT resetHr = client_->Reset();
    if (FAILED(resetHr))
      std::fprintf(stderr, "[WasapiPassthrough] client Reset after idle failed: %s\n", HrStr(resetHr).c_str());
  }

  startupPrerollBurstsRemaining_ = 0;
  burstOffset_ = burstBytes_;
  primed_ = false;
  fadeInNextPacket_ = false;
  inputUnderrunCount_ = 0;
  cycle_ = 0;
  minAvail_ = 0xFFFFFFFFu;
  activity_.Reset();
  SetMeterActive(false);
}

bool WasapiPassthrough::Start()
{
  if (running_.exchange(true))
    return true;
  if (!client_ || !render_ || !dataEvent_ || !stopEvent_)
  {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPassthrough] Start requested before successful Init\n");
    return false;
  }

  ResetEvent(stopEvent_);
  cycle_ = 0;
  minAvail_ = 0xFFFFFFFFu;
  primed_ = false;
  startupPrerollBurstsRemaining_ = 0;
  fadeInNextPacket_ = false;
  inputUnderrunCount_ = 0;
  activity_.Reset();
  SetMeterActive(false);

  thread_ = std::thread(&WasapiPassthrough::ThreadProc, this);
  if (params_.stopBitstreamDuringSilence)
    std::printf("[WasapiPassthrough] armed; waiting for audible input before starting S/PDIF.\n");
  else
    std::printf("[WasapiPassthrough] starting continuous %s bitstream, including digital silence.\n",
                params_.codec == SpdifEncoder::Codec::DTS ? "DTS" : "AC-3");
  return true;
}

void WasapiPassthrough::Stop()
{
  if (!running_.exchange(false))
    return;
  if (stopEvent_) SetEvent(stopEvent_);
  if (thread_.joinable()) thread_.join();

  if (client_)
  {
    const HRESULT stopHr = client_->Stop();
    if (FAILED(stopHr))
      std::fprintf(stderr, "[WasapiPassthrough] client Stop during shutdown failed: %s\n",
                   HrStr(stopHr).c_str());
    const HRESULT resetHr = client_->Reset();
    if (FAILED(resetHr))
      std::fprintf(stderr, "[WasapiPassthrough] client Reset during shutdown failed: %s\n",
                   HrStr(resetHr).c_str());
  }

  SetMeterActive(false);
  render_.Reset();
  dev_.Reset();
  if (dataEvent_) { CloseHandle(dataEvent_); dataEvent_ = nullptr; }
  if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
}

void WasapiPassthrough::ThreadProc()
{
  DWORD taskIndex = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

  const size_t packetBytes = staging_.size();
  const uint32_t required = static_cast<uint32_t>(burstsPerBuffer_) * framesPerPacket_;
  const uint32_t driftTargetFrames = bufferFrames_ + params_.safeFrames;
  const size_t primeTargetBytes =
      static_cast<size_t>(required + params_.safeFrames) * capBytesPerFrame_;
  HANDLE waits[2] = { dataEvent_, stopEvent_ };
  bool outputStarted = false;

  while (running_.load(std::memory_order_relaxed))
  {
    if (!outputStarted)
    {
      if (!params_.stopBitstreamDuringSilence)
      {
        outputStarted = StartOutput();
        if (!outputStarted && WaitForSingleObject(stopEvent_, 50) == WAIT_OBJECT_0)
          break;
        continue;
      }

      bool foundAudio = false;
      while (ring_->BytesAvailable() >= packetBytes)
      {
        if (ring_->Peek(staging_.data(), packetBytes) != packetBytes)
          break;
        if (AudioActivityDetector::HasSignal(staging_.data(), static_cast<size_t>(framesPerPacket_),
                                             capFmt_.channels, capFmt_.bits, capFmt_.isFloat))
        {
          foundAudio = true;
          break;
        }
        ring_->Discard(packetBytes);
      }

      if (foundAudio && ring_->BytesAvailable() >= primeTargetBytes)
      {
        outputStarted = StartOutput();
        if (!outputStarted)
          std::fprintf(stderr,
                       "[WasapiPassthrough] encoded stream start attempt failed; retrying on next capture packet. "
                       "queued=%zu frames, codec=%s.\n",
                       ring_->BytesAvailable() / capBytesPerFrame_,
                       params_.codec == SpdifEncoder::Codec::DTS ? "DTS" : "AC-3");
        if (!outputStarted && WaitForSingleObject(stopEvent_, 50) == WAIT_OBJECT_0)
          break;
        continue;
      }

      if (params_.audioDataEvent)
      {
        HANDLE idleWaits[2] = { params_.audioDataEvent, stopEvent_ };
        const DWORD waitResult = WaitForMultipleObjects(2, idleWaits, FALSE, INFINITE);
        if (waitResult == WAIT_OBJECT_0 + 1)
          break;
        if (waitResult != WAIT_OBJECT_0)
        {
          std::fprintf(stderr, "[WasapiPassthrough] audio event wait failed: %lu\n", GetLastError());
          break;
        }
      }
      else if (WaitForSingleObject(stopEvent_, 50) == WAIT_OBJECT_0)
      {
        break;
      }
      continue;
    }

    DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 2000);
    if (wr == WAIT_OBJECT_0 + 1)
      break;
    if (wr == WAIT_TIMEOUT)
    {
      std::fprintf(stderr, "[WasapiPassthrough] render event timed out\n");
      continue;
    }

    if (primed_)
    {
      const uint32_t avail =
          static_cast<uint32_t>(ring_->BytesAvailable() / capBytesPerFrame_);
      if (avail < minAvail_)
        minAvail_ = avail;

      const uint32_t driftCycles = (framesPerPacket_ <= 512) ? 192 : 64;
      if (cycle_++ % driftCycles == 0)
      {
        const uint32_t hysteresis = std::max<uint32_t>(static_cast<uint32_t>(framesPerPacket_) * 2, 1024u);
        if (minAvail_ != 0xFFFFFFFFu && minAvail_ > driftTargetFrames + hysteresis)
        {
          const uint32_t excess = minAvail_ - (driftTargetFrames + hysteresis / 2);
          const uint32_t maxTrim = framesPerPacket_ / 2;
          const uint32_t trim = std::min(excess, maxTrim);
          ring_->Discard(static_cast<size_t>(trim) * capBytesPerFrame_);
          fadeInNextPacket_ = true;
        }
        minAvail_ = 0xFFFFFFFFu;
      }
    }
    else
    {
      minAvail_ = 0xFFFFFFFFu;
      cycle_ = 0;
    }

    BYTE* out = nullptr;
    HRESULT hr = render_->GetBuffer(bufferFrames_, &out);
    if (FAILED(hr) || !out)
    {
      std::fprintf(stderr, "[WasapiPassthrough] GetBuffer failed: %s\n", HrStr(hr).c_str());
      break;
    }

    bool shouldStop = false;
    const bool hadInput = EncodeIntoBuffer(out, shouldStop);
    hr = render_->ReleaseBuffer(bufferFrames_, 0);
    if (FAILED(hr))
    {
      std::fprintf(stderr, "[WasapiPassthrough] ReleaseBuffer failed: %s\n", HrStr(hr).c_str());
      break;
    }

    if (sharedMem_.IsOpen())
    {
      MeterSharedState* ms = sharedMem_.Get();
      if (ms)
      {
        if (hadInput)
          enc_.GetChannelLevels(ms->peakLevels, ms->rmsLevels);
        ++ms->frameCounter;
      }
    }

    if (shouldStop)
    {
      StopOutput();
      outputStarted = false;
      std::printf("[WasapiPassthrough] no audible PCM for %u ms; S/PDIF bitstream stopped.\n",
                  params_.silenceTimeoutMs);
    }
  }

  if (outputStarted)
    StopOutput();
  else
    SetMeterActive(false);

  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}
