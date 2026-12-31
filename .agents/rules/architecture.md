---
trigger: always_on
description: Core real-time WASAPI audio pipeline, FFmpeg 8 codec/filter contracts, live hot-reload IPC, and WDK driver constraints for virtual-ac3-encoder
---

# Architecture Rules

## 1. Stack & Components
- **Audio Engine (`engine/`)**: C++17, CMake + MSVC (`/W4 /permissive-`), WASAPI, FFmpeg 8 (`avcodec`, `avformat`, `avfilter`, `avutil`, `swresample`). Targets: `ac3core`, `engine`, `encode_wav`, `control_center`, `unit_tests`.
- **Control Center (`engine/src/ControlCenter.cpp`)**: Dear ImGui + DirectX 11 + Win32 (`UNICODE`), single-instance mutex, system tray, shared-memory 5.1 VU meters (`MeterSharedState.h`), and live config/gain reload (`ac3-control.ini`).
- **Kernel Driver (`driver/`)**: WDK WaveRT virtual 5.1 render-only endpoint (`SimpleAudioSample.sln`, `KSAUDIO_SPEAKER_5POINT1` 48 kHz 16-bit, `g_cCaptureEndpoints = 0`, INF target `19041+`).

## 2. Real-Time Pipeline & Clock-Drift Contract
`WasapiCapture (shared event-driven capture or render-endpoint loopback, bounded event wait and packet/QPC diagnostics) ➔ Lock-free SPSC RingBuffer ➔ Auto route: front-only content ➔ WasapiPcmOutput (10 ms startup/boundary ramps + soft clock compensation); active Center/LFE/Surround ➔ SpdifEncoder ➔ WasapiPassthrough (exclusive event-driven clock, silence gate + receiver-lock pre-roll)`

- **Codec Frame Quanta**:
  - **AC3 (`Codec::AC3`)**: `1536` frames/packet (`6144`-byte IEC 61937 burst), `AV_SAMPLE_FMT_FLTP`, `640k` / `448k` bps, `48000`/`44100`/`32000` Hz.
  - **DTS (`Codec::DTS`)**: `512` frames/packet (`2048`-byte IEC 61937 burst), FLTP converted via `dtsS32Swr_` to packed `AV_SAMPLE_FMT_S32`, `1536k` (full) / `768k` (half) bps at `48000` Hz (`strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL` for `dca`).
- **Upmix Modes (`SpdifEncoder::Upmix`)**:
  - `Off` (swr default), `Surround` (dynamic stereo-in-multichannel detection -> 5.1 `surround` filter), `FrontStage` (dynamic 3.1 FL+FR+FC+LFE, silent rears), `Always` (unconditional 5.1 upmix), `AlwaysFront` (unconditional 3.1 upmix).
  - Keep both the `libavfilter` graph and `swr_` initialized in dynamic mode to avoid FFT re-priming latency spikes.

## 3. WASAPI, COM & Live Reload Invariants (Non-Negotiable)
- **COM Activation Order**: `WasapiPassthrough::InitExclusive` MUST call `device->Activate(IID_IAudioClient, ...)` BEFORE `IsFormatSupported` (prevent null dereference `0xC0000005`).
- **Loopback and Capture Events**: On the supported Windows 10 19041+ baseline, both ordinary shared-mode capture and render-endpoint loopback use `AUDCLNT_STREAMFLAGS_EVENTCALLBACK` with zero `hnsBufferDuration` and `hnsPeriodicity`. A bounded event wait advances the silence timeout when an idle loopback endpoint emits no packets.
- **Automatic Content Routing**: The endpoint mix channel count is not source metadata. Inspect actual PCM channel activity; use stereo PCM for front-only content and the selected DTS/AC-3 bitstream when non-front channels carry audio. Apply a five-second multichannel hold and fail safe to encoded output when the speaker mask is unknown.
- **Silence-Gated Output Lifetime**: The shared capture route uses a 15 s output-activity hangover from PCM frames and elapsed wall time so short Windows speaker-test gaps do not repeatedly recreate the endpoint; other ChannelContentDetector users retain the 750 ms default. Every output mode opens its selected PCM/encoded endpoint only while input is active and releases the render client after silence; Auto additionally chooses PCM versus encoded output from channel content.
- **PCM Signal Diagnostics**: For the largest internal PCM sample step in a diagnostics window, log the sample immediately before the pair and the sample immediately after it. This four-sample context is diagnostic only; do not infer or repair an artefact from a large adjacent-sample delta alone.
- **PCM Startup, Silence Edges & Clock Continuity**: Preload the first WASAPI render buffer with converted PCM before calling `IAudioClient::Start`, applying the 10 ms fade-in there; do not start an active PCM endpoint with a full silent buffer, and fade partial underrun boundaries. On full PCM render blocks, smooth only sustained near-digital-silence edges with a short per-channel ramp; reconstruct isolated near-zero sample dropouts only when same-polarity neighbours form a locally continuous waveform, preserving opposite-polarity zero crossings, real transients and quiet nonzero audio. Skip this processing on partial underruns, which already use the underrun fade. Keep converted output in a preallocated FIFO so resampler compensation never causes short WASAPI blocks to be padded with silence. Correct sustained capture/render clock drift only through bounded `swr_set_compensation`, measuring capture, FIFO, converter-delay and WASAPI render-padding frames as one queue; never alter input frame counts independently or bulk-discard PCM samples.
- **Hot-Reload IPC (`ac3-control.ini` & `MeterSharedState.h`)**:
  - Per-channel gains (`fl_db`, `fr_db`, `c_db`, `lfe_db`, `sl_db`, `sr_db` in `-60..0` dB; `-60` = mute) and `reload_id` are polled by `engine.exe` to apply gain changes immediately and trigger seamless in-process pipeline re-init on mode/bitrate/latency/upmix changes.
