// WasapiPcmOutput.cpp — shared-mode stereo PCM renderer.
#include "WasapiPcmOutput.h"
#include "PcmBoundarySmoother.h"
#include "PcmClockDriftController.h"
#include "PcmOutputFifo.h"
#include "PcmSignalDiagnostics.h"

#include <mmreg.h>
#include <ksmedia.h>
#include <avrt.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <chrono>
#include <thread>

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
  if (!outputFifo_.Configure(static_cast<size_t>(bufferFrames_) * 3 + 128, outBytesPerFrame_))
  {
    std::fprintf(stderr, "[WasapiPcmOutput] could not allocate the resampler output FIFO.\n");
    return false;
  }
  inputStaging_.assign((static_cast<size_t>(bufferFrames_) + 32) * capBytesPerFrame_, 0);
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
  if (!client_ || !render_ || !dataEvent_ || !stopEvent_ || !swr_ || !ring_ ||
      !capBytesPerFrame_ || !outBytesPerFrame_)
  {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] Start requested before successful Init\n");
    return false;
  }

  ResetEvent(stopEvent_);
  primed_ = false;
  underrunCount_ = 0;
  outputFifo_.Clear();
  outputSignalDiagnostics_.Reset();
  silenceEdgeSmoother_.Reset();
  smoothedFadeOutEdges_ = 0;
  smoothedFadeInEdges_ = 0;
  repairedZeroSamples_ = 0;

  const size_t startupReserveFrames =
      std::max<size_t>(safeFrames_, static_cast<size_t>(bufferFrames_));
  const size_t requiredCaptureFrames = startupReserveFrames + bufferFrames_ + 128;
  const auto primeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (ring_->BytesAvailable() / capBytesPerFrame_ < requiredCaptureFrames &&
         std::chrono::steady_clock::now() < primeDeadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const size_t queuedInputFrames = ring_->BytesAvailable() / capBytesPerFrame_;
  if (!FillOutputFifo(bufferFrames_) || outputFifo_.AvailableFrames() < bufferFrames_)
  {
    const size_t convertedFrames = outputFifo_.AvailableFrames();
    outputFifo_.Clear();
    running_.store(false);
    std::fprintf(stderr,
                 "[WasapiPcmOutput] could not prefill the initial render buffer with PCM (capture=%zu, converted=%zu, required=%u frames).\n",
                 queuedInputFrames, convertedFrames, bufferFrames_);
    return false;
  }

  // Fill the initial shared-mode render buffer with real PCM before Start().
  // Starting with a silent block and sending the first audio only after the next
  // render event creates an avoidable start boundary on S/PDIF receivers.
  BYTE* initialOutput = nullptr;
  HRESULT hr = render_->GetBuffer(bufferFrames_, &initialOutput);
  if (FAILED(hr) || !initialOutput)
  {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] initial GetBuffer failed: %s\n", HrStr(hr).c_str());
    return false;
  }

  const size_t initialFrames = outputFifo_.Read(initialOutput, bufferFrames_);
  if (initialFrames != bufferFrames_)
  {
    render_->ReleaseBuffer(bufferFrames_, AUDCLNT_BUFFERFLAGS_SILENT);
    outputFifo_.Clear();
    running_.store(false);
    std::fprintf(stderr,
                 "[WasapiPcmOutput] initial PCM prefill was incomplete (%zu/%u frames).\n",
                 initialFrames, bufferFrames_);
    return false;
  }

  const size_t fadeFrames = std::max<size_t>(1, outRate_ / 100); // 10 ms
  PcmBoundarySmoother::FadeInHead(initialOutput, initialFrames, 2,
                                  outBits_, outSampleFmt_ == AV_SAMPLE_FMT_FLT, fadeFrames);
  const auto initialSmoothing = silenceEdgeSmoother_.Process(
      initialOutput, initialFrames, 2, outBits_, outSampleFmt_ == AV_SAMPLE_FMT_FLT,
      std::max<size_t>(2, outRate_ / 500),
      std::max<size_t>(1, outRate_ / 2000));
  smoothedFadeOutEdges_ += initialSmoothing.fadeOutEdges;
  smoothedFadeInEdges_ += initialSmoothing.fadeInEdges;
  repairedZeroSamples_ += initialSmoothing.repairedSamples;
  ApplyStereoGains(initialOutput, static_cast<uint32_t>(initialFrames));
  outputSignalDiagnostics_.Observe(initialOutput, initialFrames, 2, outBits_,
                                   outSampleFmt_ == AV_SAMPLE_FMT_FLT);

  hr = render_->ReleaseBuffer(bufferFrames_, 0);
  if (FAILED(hr))
  {
    running_.store(false);
    std::fprintf(stderr, "[WasapiPcmOutput] initial PCM ReleaseBuffer failed: %s\n", HrStr(hr).c_str());
    return false;
  }

  primed_ = true;
  std::printf(
      "[WasapiPcmOutput] preloaded initial render buffer with %zu PCM frames before Start (capture=%zu, fifo=%zu); applying a %zu-frame fade-in.\n",
      initialFrames, queuedInputFrames, outputFifo_.AvailableFrames(), fadeFrames);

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

bool WasapiPcmOutput::FillOutputFifo(size_t targetFrames)
{
  while (outputFifo_.AvailableFrames() < targetFrames)
  {
    const size_t availableInputFrames = ring_->BytesAvailable() / capBytesPerFrame_;
    if (availableInputFrames == 0 || outputFifo_.FreeFrames() == 0)
      break;

    const size_t neededOutputFrames = targetFrames - outputFifo_.AvailableFrames();
    const size_t maxInputFrames = inputStaging_.size() / capBytesPerFrame_;
    const size_t requestedInputFrames = std::min(
        availableInputFrames, std::min(maxInputFrames, neededOutputFrames + 32));
    const size_t requestedInputBytes = requestedInputFrames * capBytesPerFrame_;
    const size_t got = ring_->Read(inputStaging_.data(), requestedInputBytes);
    const size_t readFrames = got / capBytesPerFrame_;
    if (readFrames == 0)
      break;

    const int outputUpperBound = swr_get_out_samples(swr_, static_cast<int>(readFrames));
    if (outputUpperBound < 0)
    {
      std::fprintf(stderr, "[WasapiPcmOutput] swr_get_out_samples failed: %d\n", outputUpperBound);
      return false;
    }

    const size_t outputCapacity = std::min(
        outputFifo_.FreeFrames(), static_cast<size_t>(outputUpperBound));
    if (outputCapacity == 0)
    {
      std::fprintf(stderr, "[WasapiPcmOutput] resampler output FIFO unexpectedly full.\n");
      return false;
    }

    const uint8_t* inPlanes[1] = { inputStaging_.data() };
    uint8_t* outPlanes[1] = { outputFifo_.WritableData() };
    const int convertedFrames = swr_convert(swr_, outPlanes, static_cast<int>(outputCapacity),
                                            inPlanes, static_cast<int>(readFrames));
    if (convertedFrames < 0)
    {
      std::fprintf(stderr, "[WasapiPcmOutput] swr_convert failed: %d\n", convertedFrames);
      return false;
    }
    if (convertedFrames > 0 && !outputFifo_.Commit(static_cast<size_t>(convertedFrames)))
    {
      std::fprintf(stderr, "[WasapiPcmOutput] could not commit converted samples to the output FIFO.\n");
      return false;
    }
  }

  return true;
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

  const size_t startupReserveFrames =
      std::max<size_t>(safeFrames_, static_cast<size_t>(bufferFrames_));
  const size_t fadeFrames = std::max<size_t>(1, outRate_ / 100); // 10 ms
  HANDLE waits[2] = { dataEvent_, stopEvent_ };

  PcmClockDriftController driftController;
  bool driftControllerConfigured = false;
  bool fadeInPending = !primed_;
  int compensationDelta = 0;
  uint64_t outputFramesInWindow = 0;
  uint64_t queuedFramesInWindow = 0;
  uint32_t queueSamplesInWindow = 0;
  uint64_t underrunCount = 0;
  auto nextSignalStats = std::chrono::steady_clock::now() + std::chrono::seconds(2);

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

    size_t availableInputFrames = ring_->BytesAvailable() / capBytesPerFrame_;
    if (!primed_)
    {
      if (availableInputFrames < startupReserveFrames + writableFrames)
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

      primed_ = true;
      std::printf("[WasapiPcmOutput] startup primed with %zu queued frames; applying a %zu-frame PCM fade-in.\n",
                  availableInputFrames, fadeFrames);
    }

    const bool conversionSucceeded = FillOutputFifo(writableFrames);
    if (!conversionSucceeded)
    {
      outputFifo_.Clear();
      fadeInPending = true;
    }

    const size_t realFrames = outputFifo_.Read(output, writableFrames);
    if (realFrames < writableFrames)
    {
      ++underrunCount;
      std::memset(output + realFrames * outBytesPerFrame_, 0,
                  (static_cast<size_t>(writableFrames) - realFrames) * outBytesPerFrame_);
      if (underrunCount == 1 || (underrunCount % 100) == 0)
      {
        std::fprintf(stderr,
                     "[WasapiPcmOutput] output underrun #%llu: FIFO supplied %zu of %u frames.\n",
                     static_cast<unsigned long long>(underrunCount), realFrames, writableFrames);
      }
    }

    if (realFrames > 0)
    {
      if (fadeInPending)
      {
        PcmBoundarySmoother::FadeInHead(output, realFrames, 2,
                                        outBits_, outSampleFmt_ == AV_SAMPLE_FMT_FLT, fadeFrames);
        fadeInPending = false;
      }
      if (realFrames == writableFrames)
      {
        const auto smoothing = silenceEdgeSmoother_.Process(
            output, realFrames, 2, outBits_, outSampleFmt_ == AV_SAMPLE_FMT_FLT,
            std::max<size_t>(2, outRate_ / 500),
            std::max<size_t>(1, outRate_ / 2000));
        smoothedFadeOutEdges_ += smoothing.fadeOutEdges;
        smoothedFadeInEdges_ += smoothing.fadeInEdges;
        repairedZeroSamples_ += smoothing.repairedSamples;
      }

      if (realFrames < writableFrames)
      {
        PcmBoundarySmoother::FadeOutTail(output, realFrames, 2, outBits_,
                                         outSampleFmt_ == AV_SAMPLE_FMT_FLT, fadeFrames);
        fadeInPending = true;
      }

      ApplyStereoGains(output, static_cast<uint32_t>(realFrames));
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
            for (size_t i = 0; i < realFrames; ++i)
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
            for (size_t i = 0; i < realFrames; ++i)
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
            for (size_t i = 0; i < realFrames; ++i)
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
          ms->rmsLevels[0] = static_cast<float>(std::sqrt(sqL / realFrames));
          ms->rmsLevels[1] = static_cast<float>(std::sqrt(sqR / realFrames));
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
    else
    {
      fadeInPending = true;
    }

    outputSignalDiagnostics_.Observe(output, writableFrames, 2, outBits_,
                                     outSampleFmt_ == AV_SAMPLE_FMT_FLT);

    hr = render_->ReleaseBuffer(writableFrames,
        realFrames == 0 ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
    if (FAILED(hr))
    {
      std::fprintf(stderr, "[WasapiPcmOutput] ReleaseBuffer failed: %s\n", HrStr(hr).c_str());
      break;
    }

    const auto signalStatsNow = std::chrono::steady_clock::now();
    if (signalStatsNow >= nextSignalStats)
    {
      outputSignalDiagnostics_.LogAndReset(stderr, "[WasapiPcmOutput]");
      if (smoothedFadeOutEdges_ || smoothedFadeInEdges_ || repairedZeroSamples_)
      {
        std::fprintf(stderr,
                     "[WasapiPcmOutput] silence-edge smoothing: fadeOut=%llu fadeIn=%llu repairedSamples=%llu (last 2s).\n",
                     static_cast<unsigned long long>(smoothedFadeOutEdges_),
                     static_cast<unsigned long long>(smoothedFadeInEdges_),
                     static_cast<unsigned long long>(repairedZeroSamples_));
      }
      smoothedFadeOutEdges_ = 0;
      smoothedFadeInEdges_ = 0;
      repairedZeroSamples_ = 0;
      nextSignalStats = signalStatsNow + std::chrono::seconds(2);
    }

    UINT32 renderPadding = 0;
    const HRESULT paddingHr = client_->GetCurrentPadding(&renderPadding);
    if (FAILED(paddingHr))
    {
      std::fprintf(stderr, "[WasapiPcmOutput] GetCurrentPadding after render failed: %s\n",
                   HrStr(paddingHr).c_str());
    }
    else
    {
      const int64_t converterDelay = std::max<int64_t>(0, swr_get_delay(swr_, outRate_));
      const size_t captureFrames = ring_->BytesAvailable() / capBytesPerFrame_;
      const size_t fifoFrames = outputFifo_.AvailableFrames();
      const uint32_t queuedFrames = PcmClockDriftController::MeasureQueueFrames(
          captureFrames, fifoFrames, static_cast<uint64_t>(converterDelay), renderPadding);

      if (!driftControllerConfigured && primed_)
      {
        const uint32_t minimumTarget = static_cast<uint32_t>(std::min<size_t>(
            startupReserveFrames, std::numeric_limits<uint32_t>::max()));
        const uint32_t targetQueueFrames = std::max(minimumTarget, queuedFrames);
        driftController.Configure(outRate_, targetQueueFrames);
        driftControllerConfigured = true;
        std::printf(
            "[WasapiPcmOutput] clock baseline: capture=%zu fifo=%zu swrDelay=%lld renderPadding=%u total=%u target=%u frames.\n",
            captureFrames, fifoFrames, static_cast<long long>(converterDelay),
            renderPadding, queuedFrames, targetQueueFrames);
      }

      if (driftControllerConfigured)
      {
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
            std::fprintf(stderr, "[WasapiPcmOutput] soft clock compensation failed: %s\n",
                         HrStr(compensationResult).c_str());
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
  }

  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
  running_.store(false, std::memory_order_relaxed);
}