// WasapiCapture.cpp — shared-mode event-driven capture and loopback.
#include "WasapiCapture.h"
#include "PcmSampleNormalizer.h"
#include "PcmSignalDiagnostics.h"

#include <mmreg.h>
#include <ksmedia.h>

#include <avrt.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

WasapiCapture::~WasapiCapture()
{
  Stop();
  if (dataEvent_) CloseHandle(dataEvent_);
  if (audioDataEvent_) CloseHandle(audioDataEvent_);
  if (activityEvent_) CloseHandle(activityEvent_);
  if (stopEvent_) CloseHandle(stopEvent_);
}

bool WasapiCapture::Init(IMMDevice* dev, bool loopback)
{
  if (!dev)
    return false;

  loopback_ = loopback;
  HR_FAIL(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client_), "Activate IAudioClient");

  WAVEFORMATEX* mix = nullptr;
  HR_FAIL(client_->GetMixFormat(&mix), "GetMixFormat");

  fmt_.channels = mix->nChannels;
  fmt_.sampleRate = mix->nSamplesPerSec;
  fmt_.bits = mix->wBitsPerSample;
  fmt_.validBits = mix->wBitsPerSample;
  fmt_.isFloat = (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
  if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22)
  {
    auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix);
    fmt_.channelMask = ext->dwChannelMask;
    fmt_.validBits = ext->Samples.wValidBitsPerSample ? ext->Samples.wValidBitsPerSample : mix->wBitsPerSample;
    fmt_.isFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
  }
  // Keep a live PCM/S/PDIF endpoint across the short gaps between Windows speaker-test
  // tones and other brief source pauses, while retaining the detector's 750 ms default
  // for other users of ChannelContentDetector.
  constexpr uint32_t kOutputSilenceHangoverMs = 15000;
  contentDetector_.Configure(fmt_.channels, fmt_.sampleRate, fmt_.channelMask, fmt_.bits,
                             fmt_.isFloat, ChannelContentDetector::kDefaultMultichannelHoldMs,
                             kOutputSilenceHangoverMs);
  audioActive_.store(false, std::memory_order_relaxed);
  multichannelActive_.store(false, std::memory_order_relaxed);

  DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
  if (loopback_)
    flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;

  // Shared-mode event-driven streams require zero buffer duration and periodicity.
  // Event-driven loopback is supported on the project's Windows 10 19041+ baseline.
  HRESULT hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, mix, nullptr);
  CoTaskMemFree(mix);
  if (FAILED(hr))
  {
    std::fprintf(stderr, "[WasapiCapture] shared event-driven Initialize failed: %s\n", HrStr(hr).c_str());
    return false;
  }

  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  audioDataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  activityEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  dataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!stopEvent_ || !audioDataEvent_ || !activityEvent_ || !dataEvent_)
  {
    std::fprintf(stderr, "[WasapiCapture] CreateEvent failed: %lu\n", GetLastError());
    return false;
  }

  HR_FAIL(client_->SetEventHandle(dataEvent_), "SetEventHandle");
  HR_FAIL(client_->GetBufferSize(&bufferFrames_), "GetBufferSize");
  HR_FAIL(client_->GetService(__uuidof(IAudioCaptureClient), &capture_), "GetService(IAudioCaptureClient)");

  std::printf("[WasapiCapture] %s (event-driven): %u ch, %u Hz, %u-bit container / %u valid-bit %s, mask=0x%X, buffer=%u frames (%.2f ms)\n",
              loopback_ ? "loopback" : "capture", fmt_.channels, fmt_.sampleRate, fmt_.bits, fmt_.validBits,
              fmt_.isFloat ? "float" : "int", fmt_.channelMask, bufferFrames_,
              fmt_.sampleRate ? 1000.0 * bufferFrames_ / fmt_.sampleRate : 0.0);
  return true;
}

bool WasapiCapture::Start()
{
  if (!ring_)
  {
    std::fprintf(stderr, "[WasapiCapture] SetRing() not called before Start()\n");
    return false;
  }
  if (running_.exchange(true))
    return true;

  ResetEvent(stopEvent_);
  ResetEvent(dataEvent_);
  ResetEvent(audioDataEvent_);
  ResetEvent(activityEvent_);
  contentDetector_.Reset();
  audioActive_.store(false, std::memory_order_relaxed);
  multichannelActive_.store(false, std::memory_order_relaxed);

  HR_FAIL(client_->Start(), "client Start");
  thread_ = std::thread(&WasapiCapture::ThreadProc, this);
  return true;
}

void WasapiCapture::Stop()
{
  if (!running_.exchange(false))
    return;
  if (stopEvent_)
    SetEvent(stopEvent_);
  if (thread_.joinable())
    thread_.join();
  if (client_)
  {
    client_->Stop();
    client_.Reset();
  }
  capture_.Reset();
  if (dataEvent_) { CloseHandle(dataEvent_); dataEvent_ = nullptr; }
  if (audioDataEvent_) { CloseHandle(audioDataEvent_); audioDataEvent_ = nullptr; }
  if (activityEvent_) { CloseHandle(activityEvent_); activityEvent_ = nullptr; }
  if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
}

void WasapiCapture::ThreadProc()
{
  DWORD taskIndex = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

  const size_t bytesPerFrame = fmt_.bytesPerFrame();
  const size_t maxPacketBytes = static_cast<size_t>(bufferFrames_) * bytesPerFrame;
  std::vector<uint8_t> normalizedSamples;
  normalizedSamples.reserve(maxPacketBytes);
  std::vector<uint8_t> silentSamples(maxPacketBytes, 0);
  std::vector<uint8_t> missingDataSamples(maxPacketBytes, 0);
  bool loggedAlignmentCorrection = false;
  PcmSignalDiagnostics signalDiagnostics;

  uint64_t packetsCaptured = 0;
  uint64_t capturedFrames = 0;
  uint64_t captureDiscontinuities = 0;
  uint64_t captureTimestampErrors = 0;
  uint64_t droppedFrames = 0;
  size_t peakQueuedFrames = 0;
  UINT64 lastDevicePosition = 0;
  UINT64 lastQpcPosition = 0;
  auto nextStats = std::chrono::steady_clock::now() + std::chrono::seconds(2);

  auto publishActivity = [&]() {
    const bool audio = contentDetector_.IsAudioActive();
    const bool multichannel = contentDetector_.IsMultichannelActive();
    const bool audioChanged = audioActive_.exchange(audio, std::memory_order_relaxed) != audio;
    const bool channelsChanged = multichannelActive_.exchange(multichannel, std::memory_order_relaxed) != multichannel;
    if (audioChanged || channelsChanged)
      SetEvent(activityEvent_);
  };

  auto drain = [&]() {
    for (;;)
    {
      UINT32 packetFrames = 0;
      const HRESULT packetHr = capture_->GetNextPacketSize(&packetFrames);
      if (FAILED(packetHr))
      {
        std::fprintf(stderr, "[WasapiCapture] GetNextPacketSize failed: %s\n", HrStr(packetHr).c_str());
        break;
      }
      if (packetFrames == 0)
        break;

      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      UINT64 devicePosition = 0;
      UINT64 qpcPosition = 0;
      const HRESULT getHr = capture_->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition);
      if (FAILED(getHr))
      {
        std::fprintf(stderr, "[WasapiCapture] GetBuffer failed: %s\n", HrStr(getHr).c_str());
        break;
      }

      const size_t bytes = static_cast<size_t>(frames) * bytesPerFrame;
      if (bytes > maxPacketBytes)
      {
        std::fprintf(stderr, "[WasapiCapture] packet exceeded initialized endpoint buffer (%zu > %zu bytes).\n",
                     bytes, maxPacketBytes);
        capture_->ReleaseBuffer(frames);
        continue;
      }

      ++packetsCaptured;
      capturedFrames += frames;
      lastDevicePosition = devicePosition;
      lastQpcPosition = qpcPosition;
      if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)
        ++captureDiscontinuities;
      if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
        ++captureTimestampErrors;

      const uint8_t* input = data;
      if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && input &&
          PcmSampleNormalizer::NormalizeIfRightAligned(input, frames, fmt_.channels,
                                                       fmt_.bits, fmt_.validBits, fmt_.isFloat,
                                                       normalizedSamples))
      {
        input = normalizedSamples.data();
        if (!loggedAlignmentCorrection)
        {
          std::fprintf(stderr,
                       "[WasapiCapture] normalized right-aligned %u-valid-bit PCM in a %u-bit container.\n",
                       fmt_.validBits, fmt_.bits);
          loggedAlignmentCorrection = true;
        }
      }

      if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
        input = silentSamples.data();
      if (!input)
        input = missingDataSamples.data();

      signalDiagnostics.Observe(input, frames, fmt_.channels, fmt_.bits, fmt_.isFloat);
      contentDetector_.Observe(input, frames);

      const size_t written = ring_->WriteAligned(input, bytes, bytesPerFrame);
      publishActivity();
      if (written < bytes)
        droppedFrames += (bytes - written) / bytesPerFrame;
      const size_t queuedFrames = ring_->BytesAvailable() / bytesPerFrame;
      peakQueuedFrames = std::max(peakQueuedFrames, queuedFrames);

      // Wake the encoded route on real capture packets; its own detector validates samples.
      if (written > 0 && !(flags & AUDCLNT_BUFFERFLAGS_SILENT))
        SetEvent(audioDataEvent_);

      const HRESULT releaseHr = capture_->ReleaseBuffer(frames);
      if (FAILED(releaseHr))
      {
        std::fprintf(stderr, "[WasapiCapture] ReleaseBuffer failed: %s\n", HrStr(releaseHr).c_str());
        break;
      }
    }
  };

  HANDLE waits[2] = { dataEvent_, stopEvent_ };
  while (running_.load(std::memory_order_relaxed))
  {
    const DWORD waitResult = WaitForMultipleObjects(2, waits, FALSE, 25);
    if (waitResult == WAIT_OBJECT_0 + 1)
      break;
    if (waitResult != WAIT_OBJECT_0 && waitResult != WAIT_TIMEOUT)
    {
      std::fprintf(stderr, "[WasapiCapture] event wait failed: %lu\n", GetLastError());
      break;
    }

    // Drain after either an event or timeout. The timeout advances activity expiry even
    // when an idle loopback endpoint emits no capture packets.
    drain();
    contentDetector_.Update();
    publishActivity();

    const auto now = std::chrono::steady_clock::now();
    if (now >= nextStats)
    {
      const size_t queuedFrames = ring_->BytesAvailable() / bytesPerFrame;
      std::fprintf(stderr,
          "[WasapiCapture] stats: packets=%llu frames=%llu discontinuities=%llu timestampErrors=%llu dropped=%llu queued=%zu/%zu peak=%zu frames; devicePos=%llu qpc100ns=%llu\n",
          static_cast<unsigned long long>(packetsCaptured),
          static_cast<unsigned long long>(capturedFrames),
          static_cast<unsigned long long>(captureDiscontinuities),
          static_cast<unsigned long long>(captureTimestampErrors),
          static_cast<unsigned long long>(droppedFrames),
          queuedFrames, ring_->Capacity() / bytesPerFrame, peakQueuedFrames,
          static_cast<unsigned long long>(lastDevicePosition),
          static_cast<unsigned long long>(lastQpcPosition));
      signalDiagnostics.LogAndReset(stderr, "[WasapiCapture]");
      peakQueuedFrames = queuedFrames;
      nextStats = now + std::chrono::seconds(10);
    }
  }

  if (mmcss)
    AvRevertMmThreadCharacteristics(mmcss);
}
