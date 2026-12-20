// WasapiCapture.cpp — see WasapiCapture.h.
#include "WasapiCapture.h"
#include "PcmSampleNormalizer.h"
#include "PcmBoundarySmoother.h"

#include <mmreg.h>
#include <ksmedia.h>

#include <avrt.h>
#include <vector>

WasapiCapture::~WasapiCapture()
{
  Stop();
  if (dataEvent_) CloseHandle(dataEvent_);
  if (audioDataEvent_) CloseHandle(audioDataEvent_);
  if (stopEvent_) CloseHandle(stopEvent_);
}

bool WasapiCapture::Init(IMMDevice* dev, bool loopback, REFERENCE_TIME bufferHns,
                         bool encodeIsolatedSpeakers)
{
  loopback_ = loopback;
  bufferHns_ = (bufferHns > 0) ? bufferHns : 100000;
  if (loopback_ && bufferHns_ < 200000)
    bufferHns_ = 200000;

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
  contentDetector_.Configure(fmt_.channels, fmt_.sampleRate, fmt_.channelMask, fmt_.bits, fmt_.isFloat,
                             ChannelContentDetector::kDefaultMultichannelHoldMs,
                             encodeIsolatedSpeakers);
  audioActive_.store(false, std::memory_order_relaxed);
  multichannelActive_.store(false, std::memory_order_relaxed);

  isEventDriven_ = !loopback_;
  DWORD flags = loopback_ ? AUDCLNT_STREAMFLAGS_LOOPBACK : AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
  HRESULT hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, bufferHns_, 0, mix, nullptr);
  CoTaskMemFree(mix);
  if (FAILED(hr)) { std::fprintf(stderr, "[WasapiCapture] Initialize failed: %s\n", HrStr(hr).c_str()); return false; }

  stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr); // manual-reset
  audioDataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); // auto-reset, signaled when capture contains audio
  if (!stopEvent_ || !audioDataEvent_) return false;
  if (isEventDriven_)
  {
    dataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!dataEvent_) return false;
    hr = client_->SetEventHandle(dataEvent_);
    if (FAILED(hr))
    {
      HR_FAIL(hr, "SetEventHandle");
    }
  }
  HR_FAIL(client_->GetService(__uuidof(IAudioCaptureClient), &capture_), "GetService(IAudioCaptureClient)");

  std::printf("[WasapiCapture] %s (%s): %u ch, %u Hz, %u-bit container / %u valid-bit %s, mask=0x%X\n",
              loopback_ ? "loopback" : "capture", isEventDriven_ ? "event-driven" : "polled",
              fmt_.channels, fmt_.sampleRate, fmt_.bits, fmt_.validBits,
              fmt_.isFloat ? "float" : "int", fmt_.channelMask);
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
  ResetEvent(audioDataEvent_);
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
  if (stopEvent_) SetEvent(stopEvent_);
  if (thread_.joinable()) thread_.join();
  if (client_) {
    client_->Stop();
    client_.Reset();
  }
  capture_.Reset();
  if (dataEvent_) { CloseHandle(dataEvent_); dataEvent_ = nullptr; }
  if (audioDataEvent_) { CloseHandle(audioDataEvent_); audioDataEvent_ = nullptr; }
  if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
}

void WasapiCapture::ThreadProc()
{
  DWORD taskIndex = 0;
  HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

  const size_t bpf = fmt_.bytesPerFrame();
  std::vector<uint8_t> normalizedSamples;
  std::vector<uint8_t> boundarySamples;
  bool loggedAlignmentCorrection = false;
  bool fadeInNextPacket = false;
  uint64_t captureDiscontinuities = 0;
  uint64_t captureTimestampErrors = 0;
  uint64_t droppedFrames = 0;

  auto drain = [&]() {
    UINT32 packet = 0;
    while (SUCCEEDED(capture_->GetNextPacketSize(&packet)) && packet > 0)
    {
      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      if (FAILED(capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr)))
        break;

      const size_t bytes = static_cast<size_t>(frames) * bpf;
      if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)
      {
        ++captureDiscontinuities;
        if (captureDiscontinuities == 1 || (captureDiscontinuities % 100) == 0)
          std::fprintf(stderr,
                       "[WasapiCapture] WASAPI reported %llu data discontinuities.\n",
                       static_cast<unsigned long long>(captureDiscontinuities));
      }
      if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
      {
        ++captureTimestampErrors;
        if (captureTimestampErrors == 1 || (captureTimestampErrors % 100) == 0)
          std::fprintf(stderr,
                       "[WasapiCapture] WASAPI reported %llu timestamp errors.\n",
                       static_cast<unsigned long long>(captureTimestampErrors));
      }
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
      {
        // Keep the timeline continuous and let both detectors observe true silence.
        static thread_local std::vector<uint8_t> zeros;
        if (zeros.size() < bytes) zeros.assign(bytes, 0);
        input = zeros.data();
      }

      if (input)
      {
      if (input && !(flags & AUDCLNT_BUFFERFLAGS_SILENT) &&
          (fadeInNextPacket || (flags & (AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY |
                                         AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR))))
      {
        boundarySamples.assign(input, input + bytes);
        PcmBoundarySmoother::FadeInHead(boundarySamples.data(), frames, fmt_.channels,
                                        fmt_.bits, fmt_.isFloat);
        input = boundarySamples.data();
        fadeInNextPacket = false;
      }

        contentDetector_.Observe(input, frames);
        const bool isAudioActive = contentDetector_.IsAudioActive();
        audioActive_.store(isAudioActive, std::memory_order_relaxed);
        multichannelActive_.store(contentDetector_.IsMultichannelActive(), std::memory_order_relaxed);
        const size_t written = ring_->WriteAligned(input, bytes, bpf);
        if (written < bytes)
        {
          fadeInNextPacket = true;
          droppedFrames += (bytes - written) / bpf;
          if (droppedFrames <= frames || (droppedFrames % 48000) < frames)
            std::fprintf(stderr,
                         "[WasapiCapture] ring overflow dropped %llu capture frames in total.\n",
                         static_cast<unsigned long long>(droppedFrames));
        }
        // A normal (non-SILENT) WASAPI packet is a useful wakeup even if the software
        // activity detector rejects its level/format. The passthrough consumer verifies
        // actual sample activity before starting the IEC 61937 carrier.
        if (written > 0 && (isAudioActive || !(flags & AUDCLNT_BUFFERFLAGS_SILENT)))
          SetEvent(audioDataEvent_);
      }
      else
      {
        // A null packet without AUDCLNT_BUFFERFLAGS_SILENT is treated as silence.
        // Never pass a null pointer into the ring or advertise a fake active stream.
        static thread_local std::vector<uint8_t> missingDataZeros;
        if (missingDataZeros.size() < bytes)
          missingDataZeros.assign(bytes, 0);
        contentDetector_.Observe(missingDataZeros.data(), frames);
        audioActive_.store(contentDetector_.IsAudioActive(), std::memory_order_relaxed);
        multichannelActive_.store(contentDetector_.IsMultichannelActive(), std::memory_order_relaxed);
        const size_t written = ring_->WriteAligned(missingDataZeros.data(), bytes, bpf);
        if (written < bytes)
        {
          fadeInNextPacket = true;
          droppedFrames += (bytes - written) / bpf;
          if (droppedFrames <= frames || (droppedFrames % 48000) < frames)
            std::fprintf(stderr,
                         "[WasapiCapture] ring overflow dropped %llu capture frames in total.\n",
                         static_cast<unsigned long long>(droppedFrames));
        }
      }
      capture_->ReleaseBuffer(frames);
    }
  };

  if (isEventDriven_ && dataEvent_)
  {
    HANDLE waits[2] = { dataEvent_, stopEvent_ };
    while (running_.load(std::memory_order_relaxed))
    {
      const DWORD waitResult = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
      if (waitResult == WAIT_OBJECT_0 + 1) // stop
        break;
      if (waitResult != WAIT_OBJECT_0)
      {
        std::fprintf(stderr, "[WasapiCapture] event wait failed: %lu\n", GetLastError());
        break;
      }
      drain();
    }
  }
  else
  {
    // Polled loopback fallback with 1 ms high-resolution timer
    while (running_.load(std::memory_order_relaxed))
    {
      if (WaitForSingleObject(stopEvent_, 1) == WAIT_OBJECT_0)
        break;
      drain();
    }
  }

  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

        {
          droppedFrames += (bytes - written) / bpf;
          if (droppedFrames <= frames || (droppedFrames % 48000) < frames)
            std::fprintf(stderr,
                         "[WasapiCapture] ring overflow dropped %llu capture frames in total.\n",
                         static_cast<unsigned long long>(droppedFrames));
        }
      }
      capture_->ReleaseBuffer(frames);
    }
  };

  if (isEventDriven_ && dataEvent_)
  {
    HANDLE waits[2] = { dataEvent_, stopEvent_ };
    while (running_.load(std::memory_order_relaxed))
    {
      const DWORD waitResult = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
      if (waitResult == WAIT_OBJECT_0 + 1) // stop
        break;
      if (waitResult != WAIT_OBJECT_0)
      {
        std::fprintf(stderr, "[WasapiCapture] event wait failed: %lu\n", GetLastError());
        break;
      }
      drain();
    }
  }
  else
  {
    // Polled loopback fallback with 1 ms high-resolution timer
    while (running_.load(std::memory_order_relaxed))
    {
      if (WaitForSingleObject(stopEvent_, 1) == WAIT_OBJECT_0)
        break;
      drain();
    }
  }

  if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}
