// WasapiPassthrough.cpp — see WasapiPassthrough.h.
#include "WasapiPassthrough.h"

#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <avrt.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

namespace {

AVSampleFormat MapSampleFmt(const CaptureFormat& f)
{
  if (f.isFloat && f.bits == 32) return AV_SAMPLE_FMT_FLT;
  if (!f.isFloat && f.bits == 16) return AV_SAMPLE_FMT_S16;
  if (!f.isFloat && f.bits == 32) return AV_SAMPLE_FMT_S32;
  return AV_SAMPLE_FMT_NONE;
}

// Build the AC3-over-S/PDIF format. `extended` uses the full WAVEFORMATEXTENSIBLE_IEC61937
// (MSDN-canonical); otherwise a plain WAVEFORMATEXTENSIBLE (Kodi-style, broader compat).
void FillAc3Format(WAVEFORMATEXTENSIBLE_IEC61937& w, int rate, int encodedChannels, bool extended)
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
  x.dwChannelMask = encodedChannels == 2 ? KSAUDIO_SPEAKER_STEREO : KSAUDIO_SPEAKER_5POINT1;
  x.SubFormat = KSDATAFORMAT_SUBTYPE_IEC61937_DOLBY_DIGITAL;
  if (extended)
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE_IEC61937) - sizeof(WAVEFORMATEX);
    w.dwEncodedSamplesPerSec = rate;
    w.dwEncodedChannelCount = static_cast<DWORD>(encodedChannels);
    w.dwAverageBytesPerSec = 0;
  }
  else
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  }
}

void FillDtsFormat(WAVEFORMATEXTENSIBLE_IEC61937& w, int rate, int encodedChannels, bool extended)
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
  x.dwChannelMask = encodedChannels == 2 ? KSAUDIO_SPEAKER_STEREO : KSAUDIO_SPEAKER_5POINT1;
  x.SubFormat = KSDATAFORMAT_SUBTYPE_IEC61937_DTS;
  if (extended)
  {
    x.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE_IEC61937) - sizeof(WAVEFORMATEX);
    w.dwEncodedSamplesPerSec = rate;
    w.dwEncodedChannelCount = static_cast<DWORD>(encodedChannels);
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
  FillAc3Format(w, rate, 6, true);
  if (c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK)
    return true;
  FillAc3Format(w, rate, 6, false);
  return c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK;
}

bool WasapiPassthrough::ProbeDts(IMMDevice* dev, int rate)
{
  ComPtr<IAudioClient> c;
  if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c)))
    return false;
  WAVEFORMATEXTENSIBLE_IEC61937 w;
  FillDtsFormat(w, rate, 6, true);
  if (c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK)
    return true;
  FillDtsFormat(w, rate, 6, false);
  return c->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr) == S_OK;
}
bool WasapiPassthrough::Init(IMMDevice* dev, RingBuffer* ring, const CaptureFormat& capFmt,
                             const Params& p)
{
  dev_ = dev;
  ring_ = ring;
  capFmt_ = capFmt;
  params_ = p;
  if (params_.encodedChannels != 2 && params_.encodedChannels != 6)
  {
    std::fprintf(stderr, "[WasapiPassthrough] encoded channel count must be 2 or 6 (got %d).\n",
                 params_.encodedChannels);
    return false;
  }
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
  ep.encodedChannels = params_.encodedChannels;
  ep.frontOnlyTest = params_.frontOnlyTest;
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
  sharedMem_.OpenProducer();
  return true;
}

bool WasapiPassthrough::InitExclusive(int rate)
{
  HR_FAIL(dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client_),
          "Activate IAudioClient");

  WAVEFORMATEXTENSIBLE_IEC61937 w;
  const bool dtsMode = params_.codec == SpdifEncoder::Codec::DTS;
  auto fillFormat = [&](bool isExtended)
  {
    if (dtsMode) FillDtsFormat(w, rate, params_.encodedChannels, isExtended);
    else FillAc3Format(w, rate, params_.encodedChannels, isExtended);
  };
  bool extended = true;
  fillFormat(true);
  HRESULT hr = client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr);
  if (hr != S_OK)
  {
    fillFormat(false);
    extended = false;
    hr = client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.FormatExt.Format, nullptr);
  }
  if (hr != S_OK)
  {
    std::fprintf(stderr, "[WasapiPassthrough] device does not support %s passthrough (IsFormatSupported = %s).\n",
                 dtsMode ? "DTS" : "AC3", HrStr(hr).c_str());
    return false;
  }
  std::printf("[WasapiPassthrough] %s %s format accepted (%s WAVEFORMATEXTENSIBLE_IEC61937)\n",
              dtsMode ? "DTS" : "AC3", params_.encodedChannels == 2 ? "2.0" : "5.1",
              extended ? "extended" : "plain");

  REFERENCE_TIME defPeriod = 0;
  HR_FAIL(client_->GetDevicePeriod(&defPeriod, nullptr), "GetDevicePeriod");

  // One AC3 burst = 1536 carrier frames. Start from a one-burst buffer and let WASAPI's
  // alignment requirements adjust it.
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
      UINT32 n = 0;
      HR_FAIL(client_->GetBufferSize(&n), "GetBufferSize (align)");
      bufferHns = static_cast<REFERENCE_TIME>(10000.0 * 1000 / rate * n + 0.5);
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
  burstsPerCycle_ = static_cast<int>(bufferFrames_ / framesPerPacket_);
  if (burstsPerCycle_ < 1)
  {
    std::fprintf(stderr, "[WasapiPassthrough] buffer (%u frames) smaller than one AC3 burst\n",
                 bufferFrames_);
    return false;
  }
  if (bufferFrames_ % framesPerPacket_ != 0)
    std::fprintf(stderr, "[WasapiPassthrough] note: buffer %u not a multiple of %d; "
                         "remainder will be zero-stuffed\n", bufferFrames_, framesPerPacket_);

  dataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!dataEvent_ || !stopEvent_) return false;
  HR_FAIL(client_->SetEventHandle(dataEvent_), "SetEventHandle");
  HR_FAIL(client_->GetService(__uuidof(IAudioRenderClient), &render_), "GetService(IAudioRenderClient)");

  std::printf("[WasapiPassthrough] exclusive buffer = %u frames (%d burst(s)/cycle, ~%.1f ms)\n",
              bufferFrames_, burstsPerCycle_, 1000.0 * bufferFrames_ / rate);
  return true;
}

bool WasapiPassthrough::EncodeIntoBuffer(BYTE* out, bool& shouldStop)
{
  const size_t pktBytes = staging_.size();
  const uint32_t required = static_cast<uint32_t>(burstsPerCycle_) * framesPerPacket_;
  const uint32_t primeTargetFrames = required + params_.safeFrames;
  const size_t primeTargetBytes = static_cast<size_t>(primeTargetFrames) * capBytesPerFrame_;

  if (!primed_ && ring_->BytesAvailable() >= primeTargetBytes)
    primed_ = true;

  size_t outOff = 0;
  bool hadInput = false;
  for (int b = 0; b < burstsPerCycle_; ++b)
  {
    const uint8_t* in = nullptr;
    const bool isPreroll = startupPrerollBurstsRemaining_ > 0;
    if (isPreroll)
    {
      in = silence_.data();
      --startupPrerollBurstsRemaining_;
    }
    else if (primed_ && ring_->BytesAvailable() >= pktBytes)
    {
      ring_->Read(staging_.data(), pktBytes);
      in = staging_.data();
      hadInput = true;
    }
    else
    {
      if (ring_->BytesAvailable() == 0)
        primed_ = false;
      in = silence_.data();
    }

    if (!isPreroll)
      activity_.Observe(in, static_cast<size_t>(framesPerPacket_), capFmt_.channels,
                        capFmt_.bits, capFmt_.isFloat);

    const size_t slotBytes = burstBytes_;
    const int n = enc_.EncodePacket(in, burst_.data(), static_cast<int>(burst_.size()));
    if (n <= 0 || static_cast<size_t>(n) != slotBytes)
    {
      static int mismatchLogs = 0;
      if (mismatchLogs < 10)
      {
        std::fprintf(stderr,
          "[WasapiPassthrough] burst size mismatch: actual=%d expected=%llu\n",
          n, static_cast<unsigned long long>(slotBytes));
        ++mismatchLogs;
      }
      std::memset(burst_.data(), 0, slotBytes);
    }
    std::memcpy(out + outOff, burst_.data(), slotBytes);
    outOff += slotBytes;
  }

  const size_t totalBytes = static_cast<size_t>(bufferFrames_) * kCarrierBytesPerFrame;
  if (outOff < totalBytes)
    std::memset(out + outOff, 0, totalBytes - outOff);

  shouldStop = !activity_.IsActive();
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
  ms->channels = static_cast<uint32_t>(params_.encodedChannels);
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
  activity_.Reset();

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

  constexpr uint32_t kReceiverLockPrerollMs = 64;
  const uint64_t prerollFrames =
      (static_cast<uint64_t>(capFmt_.sampleRate) * kReceiverLockPrerollMs + 999u) / 1000u;
  startupPrerollBurstsRemaining_ = static_cast<uint32_t>(
      std::max<uint64_t>(1, (prerollFrames + static_cast<uint64_t>(framesPerPacket_) - 1) /
                               static_cast<uint64_t>(framesPerPacket_)));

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

  if (!activity_.IsActive() || shouldStop)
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

  std::printf("[WasapiPassthrough] audible input detected; %s stream started (64 ms receiver pre-roll).\n",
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
  primed_ = false;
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
  activity_.Reset();
  SetMeterActive(false);

  thread_ = std::thread(&WasapiPassthrough::ThreadProc, this);
  std::printf("[WasapiPassthrough] armed; waiting for audible input before starting S/PDIF.\n");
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
  const uint32_t required = static_cast<uint32_t>(burstsPerCycle_) * framesPerPacket_;
  const size_t primeTargetBytes =
      static_cast<size_t>(required + params_.safeFrames) * capBytesPerFrame_;
  HANDLE waits[2] = { dataEvent_, stopEvent_ };
  bool outputStarted = false;

  while (running_.load(std::memory_order_relaxed))
  {
    if (!outputStarted)
    {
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
        if (minAvail_ != 0xFFFFFFFFu && minAvail_ > (required + params_.safeFrames) + hysteresis)
        {
          const uint32_t excess = minAvail_ - ((required + params_.safeFrames) + hysteresis / 2);
          const uint32_t maxTrim = framesPerPacket_ / 2;
          const uint32_t trim = std::min(excess, maxTrim);
          ring_->Discard(static_cast<size_t>(trim) * capBytesPerFrame_);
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
