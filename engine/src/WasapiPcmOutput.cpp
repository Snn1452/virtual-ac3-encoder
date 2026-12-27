// WasapiPcmOutput.cpp — shared-mode stereo PCM renderer.
#include "WasapiPcmOutput.h"
#include "PcmBoundarySmoother.h"
#include "PcmClockDriftController.h"

#include <mmreg.h>
#include <ksmedia.h>
#include <avrt.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

AVSampleFormat MapCaptureSampleFormat(const CaptureFormat& f)
{
  if (f.isFloat && f.bits == 32) return AV_SAMPLE_FMT_FLT;
  if (!f.isFloat && f.bits == 16) return AV_SAMPLE_FMT_S16;
  if (!f.isFloat && f.bits == 32) return AV_SAMPLE_FMT_S32;
  return AV_SAMPLE_FMT_NONE;
}

AVSampleFormat MapWaveSampleFormat(const WAVEFORMATEX* f)
{
  if (!f) return AV_SAMPLE_FMT_NONE;
  bool isFloat = false;
  bool isPcm = false;

  if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    if (f->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
      return AV_SAMPLE_FMT_NONE;
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
    isFloat = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
    isPcm = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) != FALSE;
  } else {
    isFloat = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    isPcm = f->wFormatTag == WAVE_FORMAT_PCM;
  }

  if (isFloat && f->wBitsPerSample == 32) return AV_SAMPLE_FMT_FLT;
  if (isPcm && f->wBitsPerSample == 16) return AV_SAMPLE_FMT_S16;
  if (isPcm && f->wBitsPerSample == 32) return AV_SAMPLE_FMT_S32;
  return AV_SAMPLE_FMT_NONE;
}

float DbToLinear(float db)
{
  db = std::clamp(db, -60.0f, 0.0f);
  return db <= -60.0f ? 0.0f : std::pow(10.0f, db / 20.0f);
}

} // namespace

WasapiPcmOutput::WasapiPcmOutput()
{
  gainsLinear_[0].store(1.0f, std::memory_order_relaxed);
  gainsLinear_[1].store(1.0f, std::memory_order_relaxed);
}

WasapiPcmOutput::~WasapiPcmOutput()
{
  Stop();
  if (stopEvent_) CloseHandle(stopEvent_);
  if (swr_) swr_free(&swr_);
}

bool WasapiPcmOutput::Init(IMMDevice* dev, RingBuffer* ring, const CaptureFormat& capFmt,
                           uint32_t safeFrames)
{
  if (!dev || !ring) {
    std::fprintf(stderr, "[WasapiPcmOutput] invalid output device or ring buffer\n");
    return false;
  }
  dev_ = dev;
  ring_ = ring;
  capFmt_ = capFmt;
  capBytesPerFrame_ = capFmt_.bytesPerFrame();
  safeFrames_ = safeFrames ? safeFrames : 1536;
  inSampleFmt_ = MapCaptureSampleFormat(capFmt_);
  if (!capBytesPerFrame_ || inSampleFmt_ == AV_SAMPLE_FMT_NONE || capFmt_.sampleRate == 0) {
    std::fprintf(stderr,
      "[WasapiPcmOutput] unsupported capture format (%u ch, %u Hz, %u-bit %s); PCM mode supports float32, s16 or s32 input\n",
      capFmt_.channels, capFmt_.sampleRate, capFmt_.bits, capFmt_.isFloat ? "float" : "int");
    return false;
  }

  HR_FAIL(dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client_),
          "Activate PCM IAudioClient");

  WAVEFORMATEX* mix = nullptr;
  HRESULT hr = client_->GetMixFormat(&mix);
  if (FAILED(hr) || !mix) {
    std::fprintf(stderr, "[WasapiPcmOutput] GetMixFormat failed: %s\n", HrStr(hr).c_str());
    if (mix) CoTaskMemFree(mix);
    return false;
  }

  const unsigned mixChannels = mix->nChannels;
  const unsigned mixRate = mix->nSamplesPerSec;
  const unsigned mixBits = mix->wBitsPerSample;
  outSampleFmt_ = MapWaveSampleFormat(mix);
  if (mixChannels != 2) {
    std::fprintf(stderr, "[WasapiPcmOutput] output mix format has %u channels; PCM S/PDIF mode requires 2 channels\n",
                 mixChannels);
    CoTaskMemFree(mix);
    return false;
  }
  if (mixRate != capFmt_.sampleRate) {
    std::fprintf(stderr, "[WasapiPcmOutput] sample-rate mismatch: capture=%u Hz, output mix=%u Hz; set both to the same rate (normally 48000 Hz)\n",
                 capFmt_.sampleRate, mixRate);
    CoTaskMemFree(mix);
    return false;
  }
  if (outSampleFmt_ == AV_SAMPLE_FMT_NONE || (mixBits != 16 && mixBits != 32)) {
    std::fprintf(stderr, "[WasapiPcmOutput] unsupported Windows output mix format (%u-bit, tag=0x%04X)\n",
                 mixBits, mix->wFormatTag);
    CoTaskMemFree(mix);
    return false;
  }

  outRate_ = mixRate;
  outBits_ = mixBits;
  outBytesPerFrame_ = static_cast<size_t>(mixChannels) * (mixBits / 8);

  AVChannelLayout inLayout{};
  AVChannelLayout outLayout{};
  int layoutResult = 0;
  if (capFmt_.channelMask != 0)
    layoutResult = av_channel_layout_from_mask(&inLayout, capFmt_.channelMask);
  if (capFmt_.channelMask == 0 || layoutResult < 0)
    av_channel_layout_default(&inLayout, static_cast<int>(capFmt_.channels));
  av_channel_layout_default(&outLayout, 2);

  int swrResult = swr_alloc_set_opts2(&swr_, &outLayout, outSampleFmt_, static_cast<int>(outRate_),
                                      &inLayout, inSampleFmt_, static_cast<int>(capFmt_.sampleRate),
                                      0, nullptr);
  if (swrResult >= 0 && swr_)
  {
    // Auto PCM routing only reaches this output for front-only stereo or center-only mono.
    // Preserve FL/FR unchanged; fold a center-only mono source equally into L/R. Do not
    // allow the default 5.1 downmix matrix to silently mix LFE or surround into stereo.
    std::vector<double> matrix(static_cast<size_t>(2) * capFmt_.channels, 0.0);
    const int frontLeft = av_channel_layout_index_from_channel(&inLayout, AV_CHAN_FRONT_LEFT);
    const int frontRight = av_channel_layout_index_from_channel(&inLayout, AV_CHAN_FRONT_RIGHT);
    const int frontCenter = av_channel_layout_index_from_channel(&inLayout, AV_CHAN_FRONT_CENTER);
    constexpr double kCenterDownmix = 0.70710678118654752440;
    if (frontLeft >= 0)
      matrix[static_cast<size_t>(frontLeft)] = 1.0;
    if (frontRight >= 0)
      matrix[capFmt_.channels + static_cast<size_t>(frontRight)] = 1.0;
    if (frontCenter >= 0)
    {
      matrix[static_cast<size_t>(frontCenter)] = kCenterDownmix;
      matrix[capFmt_.channels + static_cast<size_t>(frontCenter)] = kCenterDownmix;
    }

    if (frontLeft < 0 && frontRight < 0 && frontCenter < 0)
      swrResult = AVERROR(EINVAL);
    else
      swrResult = swr_set_matrix(swr_, matrix.data(), static_cast<int>(capFmt_.channels));
  }

  if (swrResult >= 0 && swr_)
    swrResult = swr_init(swr_);
  // This call also enables SWR_FLAG_RESAMPLE when the context was initialized
  // without a resampling stage, allowing bounded clock-drift compensation later.
  if (swrResult >= 0 && swr_)
    swrResult = swr_set_compensation(swr_, 0, 0);

  av_channel_layout_uninit(&inLayout);
  av_channel_layout_uninit(&outLayout);
  if (swrResult >= 0 && swr_)
  {
    // Prime the resampler's filter history with silence to avoid a cold-filter transient.
    std::vector<uint8_t> warmupInput(64 * capBytesPerFrame_, 0);
    std::vector<uint8_t> warmupOutput(64 * outBytesPerFrame_, 0);
    const uint8_t* warmupInputPlanes[1] = { warmupInput.data() };
    uint8_t* warmupOutputPlanes[1] = { warmupOutput.data() };
    const int warmupFrames = swr_convert(swr_, warmupOutputPlanes, 64, warmupInputPlanes, 64);
    if (warmupFrames < 0)
      swrResult = warmupFrames;
  }
  if (swrResult < 0 || !swr_) {
    std::fprintf(stderr, "[WasapiPcmOutput] could not initialize PCM format converter with a safe stereo matrix\n");
    CoTaskMemFree(mix);
    return false;
  }

  // Shared-mode format is ordinary PCM/float, not IEC 61937. A receiver should switch
  // from its Dolby Digital indicator to PCM/Stereo when this stream becomes active.
  hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                           AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST,
                           0, 0, mix, nullptr);
  CoTaskMemFree(mix);
  if (FAILED(hr)) {
    std::fprintf(stderr, "[WasapiPcmOutput] shared-mode PCM Initialize failed: %s\n", HrStr(hr).c_str());
    return false;
  }

  dataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!dataEvent_ || !stopEvent_) {
    std::fprintf(stderr, "[WasapiPcmOutput] CreateEvent failed: %lu\n", GetLastError());
    return false;
  }
  HR_FAIL(client_->SetEventHandle(dataEvent_), "PCM SetEventHandle");
  HR_FAIL(client_->GetBufferSize(&bufferFrames_), "PCM GetBufferSize");
  HR_FAIL(client_->GetService(__uuidof(IAudioRenderClient), &render_), "PCM GetService(IAudioRenderClient)");

  std::printf("[WasapiPcmOutput] initialized normal PCM output: 2 ch, %u Hz, %u-bit %s (shared mode, not IEC 61937)\n",
              outRate_, outBits_, outSampleFmt_ == AV_SAMPLE_FMT_FLT ? "float" : "integer");
  sharedMem_.OpenProducer();
  return true;
}

void WasapiPcmOutput::SetChannelGainsDb(const std::array<float, 6>& gainsDb)
{
  gainsLinear_[0].store(DbToLinear(gainsDb[0]), std::memory_order_relaxed);
  gainsLinear_[1].store(DbToLinear(gainsDb[1]), std::memory_order_relaxed);
}

bool WasapiPcmOutput::Start()
{
  if (running_.exchange(true)) return true;
  if (!client_ || !render_ || !dataEvent_ || !stopEvent_ || !swr_) {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] Start requested before successful Init\n");
    return false;
  }
  ResetEvent(stopEvent_);
  primed_ = false;
  underrunCount_ = 0;

  // Event-driven render clients must have a complete initial buffer before Start().
  BYTE* initialOutput = nullptr;
  HRESULT hr = render_->GetBuffer(bufferFrames_, &initialOutput);
  if (FAILED(hr) || !initialOutput)
  {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] initial GetBuffer failed: %s\n", HrStr(hr).c_str());
    return false;
  }
  std::memset(initialOutput, 0, static_cast<size_t>(bufferFrames_) * outBytesPerFrame_);
  hr = render_->ReleaseBuffer(bufferFrames_, AUDCLNT_BUFFERFLAGS_SILENT);
  if (FAILED(hr))
  {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] initial ReleaseBuffer failed: %s\n", HrStr(hr).c_str());
    return false;
  }

  hr = client_->Start();
  if (FAILED(hr)) {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] client Start failed: %s\n", HrStr(hr).c_str());
    return false;
  }
  if (sharedMem_.IsOpen())
  {
    MeterSharedState* ms = sharedMem_.Get();
    if (ms)
    {
      ms->active = 1;
      ms->sampleRate = outRate_;
      ms->channels = 2;
      ms->isDts = 2;
      ms->safeFrames = safeFrames_;
    }
  }
  thread_ = std::thread(&WasapiPcmOutput::ThreadProc, this);
  return true;
}

void WasapiPcmOutput::Stop()
{
  running_.store(false, std::memory_order_relaxed);
  if (sharedMem_.IsOpen())
  {
    MeterSharedState* ms = sharedMem_.Get();
    if (ms)
    {
      ms->active = 0;
      for (int i = 0; i < 6; ++i) { ms->peakLevels[i] = 0.0f; ms->rmsLevels[i] = 0.0f; }
    }
  }
  if (stopEvent_) SetEvent(stopEvent_);
  if (thread_.joinable()) thread_.join();
  if (client_) {
    client_->Stop();
    client_.Reset();
  }
  render_.Reset();
  dev_.Reset();
  if (dataEvent_) { CloseHandle(dataEvent_); dataEvent_ = nullptr; }
  if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
  if (swr_) { swr_free(&swr_); swr_ = nullptr; }
}

void WasapiPcmOutput::ApplyStereoGains(uint8_t* data, uint32_t frames)
{
  if (!data || frames == 0) return;
  const float left = gainsLinear_[0].load(std::memory_order_relaxed);
  const float right = gainsLinear_[1].load(std::memory_order_relaxed);
  if (left >= 0.999999f && right >= 0.999999f) return;

  if (outSampleFmt_ == AV_SAMPLE_FMT_FLT) {
    auto* s = reinterpret_cast<float*>(data);
    for (uint32_t i = 0; i < frames; ++i) {
      if (left < 0.999999f) s[2 * i] *= left;
      if (right < 0.999999f) s[2 * i + 1] *= right;
    }
  } else if (outSampleFmt_ == AV_SAMPLE_FMT_S16) {
    auto* s = reinterpret_cast<int16_t*>(data);
    for (uint32_t i = 0; i < frames; ++i) {
      const long l = std::lround(static_cast<double>(s[2 * i]) * left);
      const long r = std::lround(static_cast<double>(s[2 * i + 1]) * right);
      s[2 * i] = static_cast<int16_t>(std::clamp(l, -32768L, 32767L));
      s[2 * i + 1] = static_cast<int16_t>(std::clamp(r, -32768L, 32767L));
    }
  } else if (outSampleFmt_ == AV_SAMPLE_FMT_S32) {
    auto* s = reinterpret_cast<int32_t*>(data);
    for (uint32_t i = 0; i < frames; ++i) {
      const double l = std::round(static_cast<double>(s[2 * i]) * left);
      const double r = std::round(static_cast<double>(s[2 * i + 1]) * right);
      s[2 * i] = static_cast<int32_t>(std::clamp(l,
          static_cast<double>(std::numeric_limits<int32_t>::min()),
          static_cast<double>(std::numeric_limits<int32_t>::max())));
      s[2 * i + 1] = static_cast<int32_t>(std::clamp(r,
          static_cast<double>(std::numeric_limits<int32_t>::min()),
          static_cast<double>(std::numeric_limits<int32_t>::max())));
    }
  }
}

void WasapiPcmOutput::ThreadProc()
{
  DWORD taskIndex = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

  constexpr uint32_t kMaximumCorrectionPpm = PcmClockDriftController::kMaximumCorrectionPpm;
  const size_t maxAdjustmentFrames =
      (static_cast<size_t>(outRate_) * kMaximumCorrectionPpm + 999999u) / 1000000u + 2u;
  const size_t maxInputFrames = static_cast<size_t>(bufferFrames_) + maxAdjustmentFrames;
  inputStaging_.assign(maxInputFrames * capBytesPerFrame_, 0);

  const size_t startupReserveFrames =
      std::max<size_t>(safeFrames_, static_cast<size_t>(bufferFrames_));
  const size_t fadeFrames = std::max<size_t>(1, outRate_ / 100); // 10 ms
  HANDLE waits[2] = { dataEvent_, stopEvent_ };

  PcmClockDriftController driftController;
  bool driftControllerConfigured = false;
  bool fadeInPending = true;
  int compensationDelta = 0;
  uint64_t outputFramesInWindow = 0;
  uint64_t queuedFramesInWindow = 0;
  uint32_t queueSamplesInWindow = 0;
  uint64_t underrunCount = 0;

  while (running_.load(std::memory_order_relaxed))
  {
    const DWORD waitResult = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (waitResult == WAIT_OBJECT_0 + 1)
      break;
    if (waitResult != WAIT_OBJECT_0)
    {
      std::fprintf(stderr, "[WasapiPcmOutput] render event wait failed: %lu\n", GetLastError());
      break;
    }

    UINT32 padding = 0;
    HRESULT hr = client_->GetCurrentPadding(&padding);
    if (FAILED(hr))
    {
      std::fprintf(stderr, "[WasapiPcmOutput] GetCurrentPadding failed: %s\n", HrStr(hr).c_str());
      break;
    }
    if (padding >= bufferFrames_)
      continue;

    const UINT32 writableFrames = bufferFrames_ - padding;
    if (writableFrames == 0)
      continue;

    BYTE* output = nullptr;
    hr = render_->GetBuffer(writableFrames, &output);
    if (FAILED(hr) || !output)
    {
      std::fprintf(stderr, "[WasapiPcmOutput] GetBuffer failed: %s\n", HrStr(hr).c_str());
      break;
    }

    size_t availableFrames = ring_->BytesAvailable() / capBytesPerFrame_;
    if (!primed_)
    {
      if (availableFrames < startupReserveFrames + writableFrames)
      {
        fadeInPending = true;
        std::memset(output, 0, static_cast<size_t>(writableFrames) * outBytesPerFrame_);
        hr = render_->ReleaseBuffer(writableFrames, AUDCLNT_BUFFERFLAGS_SILENT);
        if (FAILED(hr))
        {
          std::fprintf(stderr, "[WasapiPcmOutput] ReleaseBuffer during startup priming failed: %s\n",
                       HrStr(hr).c_str());
          break;
        }
        continue;
      }

      // Preserve the initial queue instead of trimming it on the first render cycle.
      // Its post-read fill becomes the reference point for long-term clock correction.
      const size_t targetQueueFrames = availableFrames > writableFrames
          ? availableFrames - writableFrames : startupReserveFrames;
      driftController.Configure(outRate_, static_cast<uint32_t>(
          std::max(startupReserveFrames, targetQueueFrames)));
      driftControllerConfigured = true;
      primed_ = true;
      std::printf("[WasapiPcmOutput] startup primed with %zu queued frames; applying a %zu-frame PCM fade-in.\n",
                  availableFrames, fadeFrames);
    }

    const int inputAdjustment = driftControllerConfigured
        ? driftController.NextInputFrameAdjustment(writableFrames, compensationDelta) : 0;
    const int64_t adjustedInputFrames =
        static_cast<int64_t>(writableFrames) + static_cast<int64_t>(inputAdjustment);
    const size_t requestedInputFrames = static_cast<size_t>(
        std::clamp<int64_t>(adjustedInputFrames, 1, static_cast<int64_t>(maxInputFrames)));
    const size_t requestedInputBytes = requestedInputFrames * capBytesPerFrame_;
    std::memset(inputStaging_.data(), 0, requestedInputBytes);

    availableFrames = ring_->BytesAvailable() / capBytesPerFrame_;
    const size_t framesToRead = std::min(availableFrames, requestedInputFrames);
    const size_t bytesToRead = framesToRead * capBytesPerFrame_;
    const size_t got = bytesToRead ? ring_->Read(inputStaging_.data(), bytesToRead) : 0;
    const size_t readFrames = got / capBytesPerFrame_;
    bool underrun = readFrames < requestedInputFrames;
    if (underrun)
    {
      ++underrunCount;
      if (underrunCount == 1 || (underrunCount % 100) == 0)
      {
        std::fprintf(stderr,
                     "[WasapiPcmOutput] input underrun #%llu: read %zu of %zu requested frames (render=%u).\n",
                     static_cast<unsigned long long>(underrunCount), readFrames,
                     requestedInputFrames, writableFrames);
      }
    }

    const uint8_t* inPlanes[1] = { inputStaging_.data() };
    uint8_t* outPlanes[1] = { output };
    int produced = swr_convert(swr_, outPlanes, static_cast<int>(writableFrames),
                               inPlanes, static_cast<int>(requestedInputFrames));

    if (produced < 0)
    {
      std::fprintf(stderr, "[WasapiPcmOutput] swr_convert failed: %d\n", produced);
      produced = 0;
      std::memset(output, 0, static_cast<size_t>(writableFrames) * outBytesPerFrame_);
      fadeInPending = true;
    }
    else if (static_cast<UINT32>(produced) < writableFrames)
    {
      underrun = true;
      std::memset(output + static_cast<size_t>(produced) * outBytesPerFrame_, 0,
                  static_cast<size_t>(writableFrames - static_cast<UINT32>(produced)) * outBytesPerFrame_);
    }

    if (produced == 0)
      fadeInPending = true;

    if (produced > 0)
    {
      if (fadeInPending && readFrames > 0)
      {
        PcmBoundarySmoother::FadeInHead(output, static_cast<size_t>(produced), 2,
                                        outBits_, outSampleFmt_ == AV_SAMPLE_FMT_FLT, fadeFrames);
        fadeInPending = false;
      }
      if (underrun)
      {
        PcmBoundarySmoother::FadeOutTail(output, static_cast<size_t>(produced), 2, outBits_,
                                         outSampleFmt_ == AV_SAMPLE_FMT_FLT, fadeFrames);
        fadeInPending = true;
      }

      ApplyStereoGains(output, static_cast<uint32_t>(produced));
      if (sharedMem_.IsOpen())
      {
        MeterSharedState* ms = sharedMem_.Get();
        if (ms)
        {
          float pL = 0.0f, pR = 0.0f;
          double sqL = 0.0, sqR = 0.0;
          if (outSampleFmt_ == AV_SAMPLE_FMT_FLT)
          {
            const float* f = reinterpret_cast<const float*>(output);
            for (int i = 0; i < produced; ++i)
            {
              const float l = std::fabs(f[2 * i]), r = std::fabs(f[2 * i + 1]);
              if (l > pL) pL = l;
              if (r > pR) pR = r;
              sqL += l * l;
              sqR += r * r;
            }
          }
          else if (outSampleFmt_ == AV_SAMPLE_FMT_S16)
          {
            const int16_t* samples = reinterpret_cast<const int16_t*>(output);
            for (int i = 0; i < produced; ++i)
            {
              const float l = std::fabs(samples[2 * i] / 32768.0f);
              const float r = std::fabs(samples[2 * i + 1] / 32768.0f);
              if (l > pL) pL = l;
              if (r > pR) pR = r;
              sqL += l * l;
              sqR += r * r;
            }
          }
          else if (outSampleFmt_ == AV_SAMPLE_FMT_S32)
          {
            const int32_t* samples = reinterpret_cast<const int32_t*>(output);
            for (int i = 0; i < produced; ++i)
            {
              const float l = static_cast<float>(std::fabs(static_cast<double>(samples[2 * i]) / 2147483648.0));
              const float r = static_cast<float>(std::fabs(static_cast<double>(samples[2 * i + 1]) / 2147483648.0));
              if (l > pL) pL = l;
              if (r > pR) pR = r;
              sqL += l * l;
              sqR += r * r;
            }
          }
          ms->peakLevels[0] = pL;
          ms->peakLevels[1] = pR;
          ms->rmsLevels[0] = static_cast<float>(std::sqrt(sqL / produced));
          ms->rmsLevels[1] = static_cast<float>(std::sqrt(sqR / produced));
          for (int c = 2; c < 6; ++c)
          {
            ms->peakLevels[c] = 0.0f;
            ms->rmsLevels[c] = 0.0f;
          }
          ms->active = 1;
          ++ms->frameCounter;
        }
      }
    }

    hr = render_->ReleaseBuffer(writableFrames,
        produced == 0 ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
    if (FAILED(hr))
    {
      std::fprintf(stderr, "[WasapiPcmOutput] ReleaseBuffer failed: %s\n", HrStr(hr).c_str());
      break;
    }

    if (driftControllerConfigured)
    {
      const size_t queuedFrames = ring_->BytesAvailable() / capBytesPerFrame_;
      queuedFramesInWindow += queuedFrames;
      ++queueSamplesInWindow;
      outputFramesInWindow += writableFrames;
      if (outputFramesInWindow >= outRate_)
      {
        const uint32_t averageQueuedFrames = queueSamplesInWindow
            ? static_cast<uint32_t>(queuedFramesInWindow / queueSamplesInWindow) : 0;
        const int nextCompensation = driftController.Update(averageQueuedFrames);
        const int compensationResult = swr_set_compensation(
            swr_, nextCompensation, static_cast<int>(outRate_));
        if (compensationResult < 0)
        {
          std::fprintf(stderr, "[WasapiPcmOutput] soft clock compensation failed: %d\n",
                       compensationResult);
        }
        else
        {
          if (nextCompensation != compensationDelta)
          {
            std::fprintf(stderr,
                         "[WasapiPcmOutput] soft clock correction=%d samples/s, average queue=%u frames, target=%u.\n",
                         nextCompensation, averageQueuedFrames, driftController.TargetQueueFrames());
          }
          compensationDelta = nextCompensation;
        }
        outputFramesInWindow -= outRate_;
        queuedFramesInWindow = 0;
        queueSamplesInWindow = 0;
      }
    }
  }

  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
  running_.store(false, std::memory_order_relaxed);
}