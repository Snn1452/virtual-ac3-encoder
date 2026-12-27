// WasapiCapture.h
//
// Captures PCM from a WASAPI endpoint (the virtual cable's recording side) in shared,
// event-driven mode and pushes interleaved samples into a RingBuffer. Runs on its own
// thread; this is the producer / input-clock side of the pipeline.
#pragma once

#include "ChannelContentDetector.h"
#include "ComUtil.h"
#include "RingBuffer.h"

#include <audioclient.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <thread>

struct CaptureFormat
{
  unsigned channels = 0;
  unsigned sampleRate = 0;
  unsigned bits = 0;
  unsigned validBits = 0;
  bool isFloat = false;
  uint32_t channelMask = 0;

  size_t bytesPerFrame() const { return static_cast<size_t>(channels) * (bits / 8); }
};

class WasapiCapture
{
public:
  WasapiCapture() = default;
  ~WasapiCapture();

  // Both recording endpoints and render-endpoint loopback use shared-mode event capture.
  bool Init(IMMDevice* dev, bool loopback = false);
  void SetRing(RingBuffer* ring) { ring_ = ring; }
  bool Start();
  void Stop();

  const CaptureFormat& Format() const { return fmt_; }
  HANDLE AudioDataEvent() const { return audioDataEvent_; }
  HANDLE ActivityEvent() const { return activityEvent_; }
  bool IsAudioActive() const { return audioActive_.load(std::memory_order_relaxed); }
  bool IsMultichannelActive() const { return multichannelActive_.load(std::memory_order_relaxed); }

private:
  void ThreadProc();

  RingBuffer* ring_ = nullptr;
  ChannelContentDetector contentDetector_;
  std::atomic_bool audioActive_{false};
  std::atomic_bool multichannelActive_{false};
  ComPtr<IAudioClient> client_;
  ComPtr<IAudioCaptureClient> capture_;
  CaptureFormat fmt_{};

  bool loopback_ = false;
  UINT32 bufferFrames_ = 0;
  HANDLE dataEvent_ = nullptr;
  HANDLE audioDataEvent_ = nullptr;
  HANDLE activityEvent_ = nullptr;
  HANDLE stopEvent_ = nullptr;
  std::thread thread_;
  std::atomic_bool running_{false};
};
