// PcmSampleNormalizer.h
//
// Some WAVEFORMATEXTENSIBLE drivers expose valid PCM bits right-aligned in a wider
// sample container. Normalize only when every non-zero sample in the packet
// unambiguously has that right-aligned form.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

class PcmSampleNormalizer
{
public:
  static bool NormalizeIfRightAligned(const uint8_t* input, size_t frames, size_t channels,
                                      unsigned containerBits, unsigned validBits, bool isFloat,
                                      std::vector<uint8_t>& output)
  {
    if (!input || frames == 0 || channels == 0 || isFloat ||
        (containerBits != 16 && containerBits != 32) ||
        validBits == 0 || validBits >= containerBits)
      return false;

    if (frames > std::numeric_limits<size_t>::max() / channels)
      return false;

    const size_t sampleCount = frames * channels;
    const size_t bytesPerSample = containerBits / 8;
    if (sampleCount > std::numeric_limits<size_t>::max() / bytesPerSample)
      return false;

    const unsigned paddingBits = containerBits - validBits;
    const uint64_t containerMask = (uint64_t{1} << containerBits) - 1;
    const uint64_t validMask = (uint64_t{1} << validBits) - 1;
    const uint64_t paddingMask = (uint64_t{1} << paddingBits) - 1;
    const uint64_t upperMask = containerMask & ~validMask;
    const uint64_t signMask = uint64_t{1} << (containerBits - 1);

    bool hasNonZeroSample = false;
    bool allLeftAligned = true;
    bool allRightAligned = true;

    for (size_t i = 0; i < sampleCount; ++i)
    {
      uint32_t raw = 0;
      std::memcpy(&raw, input + i * bytesPerSample, bytesPerSample);
      const uint64_t bits = static_cast<uint64_t>(raw) & containerMask;
      if (bits == 0)
        continue;

      hasNonZeroSample = true;
      allLeftAligned = allLeftAligned && ((bits & paddingMask) == 0);

      const bool negative = (bits & signMask) != 0;
      const uint64_t expectedUpper = negative ? upperMask : 0;
      allRightAligned = allRightAligned && ((bits & upperMask) == expectedUpper);
    }

    // Preserve the WAVEFORMATEXTENSIBLE-compliant left-aligned representation.
    // Do not guess when a packet mixes alignment patterns or contains only silence.
    if (!hasNonZeroSample || allLeftAligned || !allRightAligned)
      return false;

    output.resize(sampleCount * bytesPerSample);
    for (size_t i = 0; i < sampleCount; ++i)
    {
      uint32_t raw = 0;
      std::memcpy(&raw, input + i * bytesPerSample, bytesPerSample);
      const uint32_t normalized = static_cast<uint32_t>(
          (static_cast<uint64_t>(raw) << paddingBits) & containerMask);
      std::memcpy(output.data() + i * bytesPerSample, &normalized, bytesPerSample);
    }

    return true;
  }
};
