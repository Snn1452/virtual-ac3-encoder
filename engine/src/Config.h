// Config.h — engine runtime configuration (CLI-driven for now; file-based in Phase 4).
#pragma once

#include <string>

struct Config
{
  bool listDevices = false;
  bool probe = false;    // probe all render endpoints for AC3 passthrough support, then exit
  bool loopback = true; // prefer WASAPI loopback from the virtual playback endpoint
                        // (CABLE Input; direct CABLE Output capture remains available)
  bool monitor = false;  // capture-only diagnostic: report input throughput, then exit
  int  monitorSeconds = 5;
  int  durationSeconds = 0; // 0 = run until Ctrl+C; otherwise auto-stop after N seconds

  // Optional input friendly-name override. When empty, ResolveCapture selects
  // CABLE Input for loopback or CABLE Output for direct recording capture.
  std::wstring inName;
  std::wstring inId;                     // exact endpoint id (overrides inName)

  // Output endpoint — the optical / Toslink device.
  std::wstring outName;  // friendly-name substring
  std::wstring outId;    // exact endpoint id (overrides outName / auto)
  bool outAutoSpdif = false; // pick the first render endpoint with SPDIF form factor

  int64_t  bitRate = 640000;
  uint32_t safeFrames = 1536;
  bool     customSafeFrames = false;
  std::string latencyMode = "balanced"; // "extreme", "fast", "balanced", "safe", "relaxed"

  uint32_t GetEffectiveSafeFrames() const
  {
    if (customSafeFrames && safeFrames > 0)
      return safeFrames;

    const bool dts = (outputMode == "dts" || outputMode == "auto");
    if (dts)
    {
      // DTS frames are 512 samples. WASAPI shared-mode capture operates on a 480-sample (10 ms) quantum.
      // Generous buffer reserve floors absorb packet boundary jitter and OS thread scheduling latency.
      if (latencyMode == "extreme" || latencyMode == "ultra")
        return 512;
      if (latencyMode == "fast" || latencyMode == "low")
        return 768;
      if (latencyMode == "balanced")
        return 1024;
      if (latencyMode == "safe")
        return 1536;
      return 2048;
    }

    if (latencyMode == "extreme" || latencyMode == "ultra")
      return 256;
    if (latencyMode == "fast" || latencyMode == "low")
      return 512;
    if (latencyMode == "balanced")
      return 768;
    if (latencyMode == "safe")
      return 1024;
    // "relaxed", "normal", or default
    return 1536;
  }

  // Optional stereo->5.1 upmix mode. "off" preserves the source channels and is the default;
  // "surround" applies the FFmpeg `surround` filter to stereo content. Multichannel input is
  // always mapped to the encoder channel layout without synthetic surround when Off is selected.
  // "auto" keeps front-only stereo uncompressed and switches to DTS Core for active multichannel content.
  // Manual modes remain available: "dts", "ac3", and "pcm".
  std::string outputMode = "auto";
  int encodedChannels = 6; // 6 = 5.1 (default), 2 = stereo test output.
  bool frontOnlyTest = false; // Diagnostic 5.1 stream with only FL/FR active.
  int64_t dtsBitRate = 1536000; // DTS Core: 1536000 (full-rate 1.5 Mbps) or 768000 (half-rate)
  std::string upmix = "off";
};
