# Third-party notices & attributions

This project (MIT, see `LICENSE`) builds on the following. None of their binaries are
committed to this repository; they are fetched or installed separately.

## Kernel driver — `driver/`
Derived from Microsoft's **Windows-driver-samples** "SimpleAudioSample"
(<https://github.com/microsoft/Windows-driver-samples>), which is licensed under the **MIT
License**, Copyright (c) Microsoft Corporation. The original per-file copyright headers are
retained. Modifications here: trimmed to a single 5.1 render-only endpoint, rebranded
"Virtual AC3 Encoder (5.1)", and the INF target-OS decoration lowered for Windows 10.

## Engine design — `engine/`
The real-time encode/forward design (output clock as master, lock-free ring buffer, periodic
drift-trim) is modeled on **SoundPusher** by Daniel Vollmer
(<https://codeberg.org/q-p/SoundPusher>), **MIT License**. No SoundPusher source is copied; it
is reimplemented for Windows/WASAPI against the modern FFmpeg API.

## FFmpeg (external dependency)
The engine dynamically links FFmpeg shared libraries (`libavcodec`, `libavformat`,
`libavfilter`, `libavutil`, and `libswresample`) for encoding, filtering, resampling, and
IEC 61937 muxing. **Release ZIPs and installers do not include FFmpeg DLLs**; the runtime
must be installed separately and its `bin` directory must be available through `PATH`.

The released engine currently targets the FFmpeg 9.x shared-library ABI (`avcodec-63.dll`,
`avfilter-12.dll`, `avformat-63.dll`, `avutil-61.dll`, `swresample-7.dll`, and
`swscale-10.dll`). Gyan FFmpeg Shared 9.1 is the tested WinGet runtime:
`winget install --id Gyan.FFmpeg.Shared --exact --version 9.1`.

The GitHub Actions build and unit tests use a separately cached BtbN LGPL shared
development package fetched by `scripts/fetch-ffmpeg.ps1`. Its headers, import libraries,
and DLLs are build/test dependencies only; those DLLs are not copied into release assets.

Gyan's full Shared build is GPL-3.0. FFmpeg explains that enabling GPL components makes
the FFmpeg build GPL-licensed; using that runtime therefore carries GPL implications for
the combined application. The source files in this repository remain MIT-licensed, but
that project license does not override the license of an external FFmpeg build. See
<https://www.ffmpeg.org/legal.html> and <https://www.gyan.dev/ffmpeg/builds/>.
## doctest (vendored)
`third_party/doctest/doctest.h` is the **doctest** single-header test framework by Viktor Kirilov
(<https://github.com/doctest/doctest>), **MIT License**. It is vendored (committed) so the unit
tests build without a separate fetch.

## VB-CABLE (optional runtime, not included)
On systems with Secure Boot enabled (where the bundled test-signed driver cannot load),
**VB-CABLE** by VB-Audio Software (<https://vb-audio.com/Cable/>) can be used as the virtual
audio source instead. VB-CABLE is proprietary freeware and is **not** distributed here;
download it from VB-Audio.

## Reference only (not distributed)
- `jakemoroni/audio_async_loopback` — referenced for Windows S/PDIF AC3 loopback timing.
- Kodi / xbmc AudioEngine (GPL-2.0-or-later) — read for WASAPI passthrough patterns; **no code copied**.
