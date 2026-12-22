# Dolby Control Center (`virtual-ac3-encoder`)

[![CI](https://github.com/PatalJunior/virtual-ac3-encoder/actions/workflows/ci.yml/badge.svg)](https://github.com/PatalJunior/virtual-ac3-encoder/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

A real-time Windows 10/11 software implementation of **Dolby Digital Live (DDL)** and **DTS Connect** — a virtual surround audio processor and **DirectX 11 Control Center** that captures stereo or 5.1 PCM audio, encodes it in real time to **DTS 5.1**, **Dolby Digital (AC-3) 5.1**, or **PCM Stereo 2.0**, wraps it as an **IEC 61937 / S-PDIF** bitstream, and streams it over a single **Toslink optical** cable to your AV receiver or soundbar.

> **Why this exists:** Optical (S/PDIF / Toslink) only has enough bandwidth for uncompressed **2.0 stereo PCM** *or* a compressed **5.1 bitstream** (Dolby Digital / DTS) — never uncompressed 5.1 PCM. Most modern motherboards and USB DACs (Realtek, etc.) omit Dolby Digital Live and DTS Interactive licensing, leaving PC games, movies, and music stuck in 2.0 stereo over optical. This project performs the real-time 5.1 encoding and stereo-to-surround upmixing in software with ultra-low latency.

---

## Key Features

| Feature | Details |
| :--- | :--- |
| **Multi-Format Digital Output** | Automatic uncompressed PCM Stereo 2.0 for front-only stereo content, with DTS Core 5.1 or Dolby Digital AC-3 5.1 for active multichannel content; both codecs remain manually selectable. |
| **Automatic Bitstream Idle** | Starts DTS/AC-3 only when audible PCM arrives; stops the IEC 61937 stream after `750 ms` of digital silence and restarts automatically with a short receiver-lock pre-roll. |
| **Smart Multi-Layout Upmixing (`5.1` / `3.1` / `3.0` / `2.1`)** | **Dynamic Surround 5.1** (auto-detects stereo inside 5.1 streams and upmixes to all 6 speakers while passing true discrete 5.1 untouched), **Front Stage 3.1** (`FL+FR+C+LFE`), **Front Stage 3.0** (`FL+FR+C`, ideal for 3.0 HDMI ARC soundbars), **Stereo + Sub 2.1** (`FL+FR+LFE`), **Always 5.1 / 3.1**, or **Off**. |
| **Dolby Control Center (DX11 GUI)** | Hardware-accelerated **Dear ImGui + DirectX 11** dark studio UI with **60 FPS 6-channel VU meters** (peak hold + dB readouts), per-speaker level trims (`-60 dB` to `0 dB` + mute), live hot-reload (zero audio interruption when changing modes/trims), and system tray integration. |
| **5-Tier Latency Presets** | **Extreme** (`~3 ms`), **Fast** (`~7 ms`), **Balanced** (`~12 ms`, default), **Safe** (`~20 ms`), and **Relaxed** (`~35 ms`), backed by a lock-free SPSC ring buffer and master-clock drift compensation. |
| **Flexible Audio Capture** | Works out-of-the-box with **Secure Boot ON** via **[VB-CABLE](https://vb-audio.com/Cable/)** (WASAPI loopback or recording capture), or with the included **WDK WaveRT Virtual 5.1 Driver** (`driver/`). |

---

## System Architecture & Audio Flowcharts

### 1. End-to-End Real-Time Pipeline

```mermaid
flowchart LR
    subgraph Sources["Windows Audio Sources"]
        App["Games / Movies / Music\n(Stereo 2.0 or Discrete 5.1 PCM)"]
        Cable["Virtual Endpoint\n(VB-CABLE Input or WaveRT 5.1 Driver)"]
        App --> Cable
    end

    subgraph Engine["Real-Time Engine (engine.exe)"]
        Cap["WasapiCapture\n(Loopback or Event Capture)"]
        Ring["Lock-Free SPSC RingBuffer\n(Pre-Roll Cushion + Drift Trim)"]
        DSP["SpdifEncoder DSP\n(5.1 / 3.1 Upmix + Channel Trims)"]
        Enc{"Output Mode"}
        AC3["FFmpeg AC-3 Encoder\n1536 frames -> 6144B IEC 61937"]
        DTS["FFmpeg DCA (DTS) Encoder\n512 frames -> 2048B IEC 61937"]
        PCM["WASAPI Shared Render\nStereo 2.0 PCM"]
        Pass["WasapiPassthrough\n(EXCLUSIVE Event Master Clock)"]

        Cap --> Ring --> DSP --> Enc
        Enc -->|Dolby Digital 5.1| AC3 --> Pass
        Enc -->|DTS 5.1| DTS --> Pass
        Enc -->|PCM 2.0| PCM
    end

    subgraph GUI["Dolby Control Center (control_center.exe)"]
        Shm["Shared Memory Telemetry\n(6-Ch Peak & RMS Levels)"]
        Ini["Live Hot-Reload IPC\n(virtual-ac3-encoder.conf + ac3-control.ini)"]
    end

    Hw["Optical S/PDIF (Toslink)\n-> AV Receiver / Soundbar"]

    Cable --> Cap
    DSP -.->|60 FPS Lock-Free Atomics| Shm
    Ini -.->|Seamless Live Re-Init| Engine
    Pass --> Hw
    PCM --> Hw
```

### 2. Dynamic Stereo & Surround Upmix Decision Flow

```mermaid
flowchart TD
    In["Incoming PCM Frame\n(2.0 Stereo or 5.1 Multichannel)"] --> Mode{"Selected Upmix Mode"}

    Mode -->|Off| SwrPass["libswresample Rematrix\n(Direct Pass-Through)"]
    Mode -->|Always 5.1| Filt51["FFmpeg surround Filter Graph\n(Full 5.1: FL, FR, C, LFE, SL, SR)"]
    Mode -->|Always Front Stage 3.1| Filt31["FFmpeg surround Filter Graph\n(3.1 Stage: FL, FR, C, LFE | SL/SR Muted)"]

    Mode -->|Dynamic 5.1 / 3.1 / 3.0 / 2.1| Detect{"Discrete Energy on\nC / LFE / SL / SR > -66 dB?\n(3s Multichannel Hold)"}

    Detect -->|Yes: True Discrete 5.1\ne.g. Netflix / 5.1 Game| SwrPass
    Detect -->|No: Stereo-in-5.1\ne.g. YouTube / Music / VoIP| Extract["Extract FL + FR Pair"]

    Extract --> StageChoice{"Speaker Layout Target"}
    StageChoice -->|Dynamic 5.1| Filt51
    StageChoice -->|Front Stage 3.1| Filt31
    StageChoice -->|Front Stage 3.0| Filt30["3.0 Stage: FL, FR, C\n(LFE & SL/SR Muted - HDMI ARC / Soundbar)"]
    StageChoice -->|Stereo + Sub 2.1| Filt21["2.1 Stage: FL, FR + LFE Bass\n(Center Folded to L/R, C & SL/SR Muted)"]

    SwrPass --> Gains["Per-Speaker Gain Trims (-60..0 dB)\n& 6-Channel Peak/RMS Metering"]
    Filt51 --> Gains
    Filt31 --> Gains
    Filt30 --> Gains
    Filt21 --> Gains
```

---

## Quick Start (Download & Install)

### 1. Install the FFmpeg Shared runtime (required)
Release packages intentionally omit FFmpeg DLLs to reduce download size. Install the shared runtime separately:

```powershell
winget install --id Gyan.FFmpeg.Shared --exact --version 9.1
```

The FFmpeg `bin` directory must be present on `PATH`. A per-user WinGet installation normally adds it automatically. If the installer reports that FFmpeg is missing, add this directory to your user `PATH` and reopen the installer:

```text
%LOCALAPPDATA%\Microsoft\WinGet\Packages\Gyan.FFmpeg.Shared_Microsoft.Winget.Source_8wekyb3d8bbwe\ffmpeg-9.1-full_build-shared\bin
```

The required shared-library ABI is FFmpeg 9.x (`avcodec-63`, `avfilter-12`, `avformat-63`, `avutil-61`, `swresample-7`, and `swscale-10`). Gyan's full Shared build is GPL-3.0; see [NOTICE.md](NOTICE.md).

### 2. Install VB-CABLE (Virtual Audio Device)
1. Download and install **[VB-CABLE](https://vb-audio.com/Cable/)**.
2. Open **Windows Sound Settings (`mmsys.cpl`)**:
   - Set **CABLE Input (VB-Audio Virtual Cable)** as your **Default Playback Device**.
   - Select **CABLE Input** -> **Configure** -> **5.1 Surround** so games and applications are offered a standard 5.1 speaker layout. Upmix is off by default; stereo sources remain stereo in the front channels.
3. Connect your PC's **Optical (S/PDIF / Toslink)** port to your AV receiver or soundbar.

### 3. Install Dolby Control Center
Download the latest release from **[Releases](https://github.com/PatalJunior/virtual-ac3-encoder/releases/latest)**:
- **`virtual-ac3-encoder-setup-x.y.z.exe`** *(Recommended)* — Per-user installer (no admin required). Installs **Dolby Control Center**, sets up automatic system-tray startup at Windows logon, and adds Start Menu shortcuts.
- **`virtual-ac3-encoder-x.y.z-win64.zip`** — Portable zip; extract anywhere and run `control_center.exe` (or `engine.exe` from CLI).
---

## Dolby Control Center Guide

### Output Modes
- **DTS 5.1 Surround (`1536 kbps` / `768 kbps`)**: Highest-bitrate optical surround (`512`-sample frames for ultra-low latency).
- **Dolby Digital 5.1 (`640 kbps` / `448 kbps`)**: Universal AC-3 optical bitstream supported by virtually all AV receivers and soundbars.
- **PCM Stereo 2.0**: Uncompressed stereo pass-through over WASAPI shared mode.

### Encoded Channel Layout (A/B Test)
Manual **DTS** and **AC-3** modes default to **5.1**. The Control Center offers **2.0 Stereo (Test)**, which opens a genuine two-channel encoder, and **5.1 Front Only (Test)**, which retains genuine 5.1 framing while forcing Center, LFE, and both surround channels to digital zero after channel conversion. The front-only test disables upmix and exposes all six output meters so the four zeroed channels can be verified. Automatic modes retain their existing route, and normal 5.1 remains the default.

### Stereo Upmix & Speaker Layout Modes
- **Dynamic Surround 5.1**: Optional mode that detects stereo content inside multichannel streams and applies the FFmpeg `surround` filter; true 5.1 sources pass through untouched.
- **Front Stage 3.1 (Home Theater Recommended)**: Dynamically steers vocals to the **Center** speaker and deep bass to the **Subwoofer (LFE)** while keeping rear surrounds completely silent.
- **Front Stage 3.0 (HDMI ARC / Soundbar)**: Dynamically steers vocals to the **Center** speaker alongside **Front Left & Right** while keeping both Subwoofer (LFE) and rear surrounds silent — ideal for 3.0 soundbars and LCR setups without a dedicated subwoofer.
- **Stereo + Sub 2.1 (Bookshelf + Subwoofer)**: Extracts low-frequency bass (`< 140 Hz`) to the **Subwoofer (LFE)** while folding centered vocals back into **Front Left & Right** and keeping Center and rear surrounds silent.
- **Always Surround 5.1 / Always Front Stage 3.1**: Forces upmixing unconditionally on all inputs.
- **Off (Default)**: No generated surround channels; preserves source channel content. The selected DTS/AC-3 transport remains multichannel while audio is present.

### WASAPI PCM Sample Alignment

The capture path reads both the container width and the valid-bit width reported by `WAVEFORMATEXTENSIBLE`. If a driver supplies valid integer PCM right-aligned inside a wider container, the capture stage detects that packet layout and shifts the valid samples into the standard left-aligned representation before activity detection, channel analysis, and encoding. Standard left-aligned PCM, floating-point audio, and digital silence are left unchanged.

### Automatic PCM / Multichannel Routing

In **Auto (PCM/DTS)** mode, the endpoint's reported channel count is not treated as the source channel count. Shared-mode virtual endpoints commonly expose a fixed 5.1 mix format even when an application is playing stereo. The engine therefore examines actual PCM samples mapped through the speaker channel mask:

- Front Left/Right-only content: send ordinary uncompressed stereo PCM without surround encoding.
- Center-only mono content: fold Center equally into stereo PCM at -3 dB per side.
- Any active LFE or surround channel, or Center combined with another active channel: send the selected multichannel bitstream (DTS by default). This avoids the old mistake of treating two active channels such as Front Left + LFE as stereo.
- Channel activity is measured as per-channel RMS over each capture packet (−78 dBFS threshold), not by a single non-zero sample. A five-second multichannel hold avoids route flapping during short gaps.
- Unknown or inconsistent multichannel speaker masks: fail safe to encoded multichannel output rather than silently downmixing unknown channels. For automatic routing, use an input endpoint with a valid speaker mask (for example, standard VB-CABLE **CABLE Input** configured as 5.1); a DirectOut/zero-mask endpoint such as some 16-channel Line Out pins is intentionally treated as unknown.

The PCM stereo matrix preserves Front Left/Right at unity and only folds Center when it is the sole active non-front channel; LFE and surround are never silently discarded by the PCM path. The PCM output uses an event-driven shared-mode render queue with startup priming and whole-block underrun handling; it is uncompressed, although Windows/device format conversion means this path is not guaranteed to be bit-perfect. The manual **DTS**, **AC-3**, and **PCM** modes remain available. If the endpoint cannot open PCM output, Auto mode falls back to the selected DTS/AC-3 route instead of remaining silent.

### Automatic S/PDIF Idle

The engine remains armed while its PCM input is silent, but it does not start the exclusive IEC 61937 render stream until audio rises above the digital-silence floor (approximately **-90 dBFS**). While transmitting, short pauses are bridged; after **750 ms** of continuous digital silence the WASAPI stream is stopped, so the receiver no longer sees a continuous DTS/AC-3 carrier. When audio returns, the input ring is re-primed and approximately **64 ms** of encoded silence is sent first to let the receiver reacquire the bitstream before program audio resumes.

This idle gate is independent of **Stereo Upmix**: **Off** disables generated surround channels, not the selected DTS/AC-3 encoder.

### Speaker Level Trims & Master Release
- **6-Speaker Trims (`FL`, `FR`, `C`, `LFE`, `SL`, `SR`)**: Adjust any speaker from `-60 dB` to `0 dB` or toggle **Mute** in real time while audio is playing.
- **Master Power Button**: The Control Center shows `ACTIVE` while an IEC 61937 stream is transmitting and `ARMED` while waiting for audio. Click the button (or use the system tray) to stop the engine and release exclusive ownership of the optical port.

---

## CLI Reference (`engine.exe`)

While `control_center.exe` manages `engine.exe` automatically, you can also run `engine.exe` standalone:

```powershell
# List all playback and recording endpoints
engine.exe --list

# Probe which playback endpoints support AC-3 passthrough
engine.exe --probe

# Capture "CABLE Input" via WASAPI loopback and output AC-3 5.1 to Realtek Digital Output
engine.exe --loopback --in "CABLE Input" --out "Realtek Digital Output"

# Capture "CABLE Output" recording endpoint directly
engine.exe --in "CABLE Output" --out-spdif --bitrate 640000 --upmix surround

# Genuine stereo AC-3 output for an A/B test
engine.exe --in "CABLE Output" --out-spdif --output-mode ac3 --encoded-channels 2 --upmix off

# Genuine 5.1 AC-3 framing with only FL/FR active (receiver-path diagnostic)
engine.exe --in "CABLE Output" --out-spdif --output-mode ac3 --front-only-5.1-test
```

| Flag | Description |
| :--- | :--- |
| `--list` | List all active Windows render and capture endpoints. |
| `--probe` | Query `IAudioClient::IsFormatSupported` for IEC 61937 AC-3 support on all render endpoints. |
| `--mon` | Run a 5-second capture-only throughput diagnostic. |
| `--loopback` | Capture `--in` as a *render* endpoint via WASAPI loopback (default for `CABLE Input` / virtual driver). |
| `--in <name>` / `--in-id <id>` | Capture device friendly-name substring or exact endpoint ID. |
| `--out <name>` / `--out-id <id>` | Optical output device friendly-name substring or exact endpoint ID. |
| `--out-spdif` | Automatically pick the first render endpoint with an `SPDIF` form factor. |
| `--bitrate <bps>` | AC-3 bitrate (`640000` or `448000`). |
| `--safe <frames>` | Target ring-buffer drift floor in sample frames. |
| `--upmix <mode>` | `surround` (`5.1`), `front` (`3.1`), `3.0`, `2.1`, `always`, `always_front`, or `off`. |
| `--encoded-channels <2|6>` | For forced `--output-mode dts` or `ac3`: `2` selects genuine stereo test output; `6` keeps 5.1. |
| `--front-only-5.1-test` | For forced DTS/AC-3: keep 5.1 framing, disable upmix, and force C/LFE/SL/SR to digital zero. |
| `--config <path>` | Path to config file (defaults to `virtual-ac3-encoder.conf` next to `engine.exe`). |
| `--hidden` / `--log <path>` | Run with hidden console window / append output to log file. |

---

## Building from Source

### 1. User-Mode Engine & Dolby Control Center (`engine/`)
Requires **Visual Studio 2022** (Desktop development with C++ workload), **CMake 3.20+**, and **PowerShell**:

```powershell
# 1. Fetch prebuilt FFmpeg shared dev libraries & Dear ImGui sources (build/test only)
.\scripts\fetch-ffmpeg.ps1
.\scripts\fetch-imgui.ps1

# 2. Configure & build Release x64 targets (ac3core, engine, control_center, encode_wav, unit_tests)
cmake -S engine -B engine\build -G "Visual Studio 17 2022" -A x64
cmake --build engine\build --config Release

# 3. Run the doctest unit test suite
ctest --test-dir engine\build -C Release --output-on-failure
```

### 2. Optional Kernel Virtual 5.1 Driver (`driver/`)
Derived from Microsoft's WaveRT `SimpleAudioSample`, configured as a single 5.1 render-only endpoint (`KSAUDIO_SPEAKER_5POINT1`, 48 kHz 16-bit). Requires **WDK 10.0.26100** and **Secure Boot OFF** (for test-signed loading):

```powershell
# Build with 64-bit MSBuild
& "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\amd64\MSBuild.exe" `
  driver\SimpleAudioSample.sln /p:Configuration=Release /p:Platform=x64 /p:SpectreMitigation=false

# Install (Elevated PowerShell, Secure Boot OFF):
.\scripts\install-driver.ps1 -EnableTestSigning   # Reboot after enabling test signing
.\scripts\install-driver.ps1
```

---

## License & Attributions

Licensed under the **MIT License** — see [`LICENSE`](LICENSE).
- Real-time master-clock ring-buffer architecture modeled on [SoundPusher](https://codeberg.org/q-p/SoundPusher) (MIT, Daniel Vollmer).
- Kernel virtual audio driver derived from Microsoft's [Windows Driver Samples `SimpleAudioSample`](https://github.com/microsoft/Windows-driver-samples) (MIT).
- Dynamically links **FFmpeg** (LGPL) and uses **Dear ImGui** (MIT) for the DirectX 11 Control Center. Full attributions in [`NOTICE.md`](NOTICE.md).
