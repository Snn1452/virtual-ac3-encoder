// PcmOutputFifo.h
//
// Small preallocated FIFO between libswresample and fixed-size WASAPI render blocks.
// Resampler output counts can vary slightly during soft clock compensation; retaining the
// surplus here prevents short output blocks from being padded with audible digital silence.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

class PcmOutputFifo
{
public:
  bool Configure(size_t capacityFrames, size_t bytesPerFrame)
  {
    if (capacityFrames == 0 || bytesPerFrame == 0 ||
        capacityFrames > std::numeric_limits<size_t>::max() / bytesPerFrame)
      return false;

    storage_.assign(capacityFrames * bytesPerFrame, 0);
    bytesPerFrame_ = bytesPerFrame;
    framesAvailable_ = 0;
    return true;
  }

  uint8_t* WritableData() noexcept
  {
    return FreeFrames() ? storage_.data() + framesAvailable_ * bytesPerFrame_ : nullptr;
  }

  size_t FreeFrames() const noexcept
  {
    return bytesPerFrame_ ? storage_.size() / bytesPerFrame_ - framesAvailable_ : 0;
  }

  size_t AvailableFrames() const noexcept { return framesAvailable_; }

  void Clear() noexcept { framesAvailable_ = 0; }

  bool Commit(size_t frames) noexcept
  {
    if (frames > FreeFrames())
      return false;
    framesAvailable_ += frames;
    return true;
  }

  size_t Read(uint8_t* destination, size_t frames) noexcept
  {
    if (!destination || !bytesPerFrame_ || frames == 0)
      return 0;

    const size_t framesRead = std::min(frames, framesAvailable_);
    const size_t bytesRead = framesRead * bytesPerFrame_;
    if (bytesRead)
      std::memcpy(destination, storage_.data(), bytesRead);

    framesAvailable_ -= framesRead;
    if (framesAvailable_)
      std::memmove(storage_.data(), storage_.data() + bytesRead,
                   framesAvailable_ * bytesPerFrame_);
    return framesRead;
  }

private:
  std::vector<uint8_t> storage_;
  size_t bytesPerFrame_ = 0;
  size_t framesAvailable_ = 0;
};
