#ifndef LIBRETRODROID_REWINDBUFFER_H
#define LIBRETRODROID_REWINDBUFFER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace libretrodroid {

class RewindBuffer {
public:
    void configure(bool enabled, size_t maxBufferBytes, unsigned int baseIntervalFrames, size_t maxSingleStateBytes);
    void clear();

    bool isEnabled() const { return enabled.load(std::memory_order_acquire); }
    bool canPop() const { return !deltas.empty(); }
    float getUsageRatio() const;

    void onFrameAdvanced(size_t currentStateSize, const uint8_t* rawStateData);
    bool captureState(size_t stateSize, const uint8_t* rawStateData);

    bool isCaptureDue();
    bool shouldCaptureNextFrame(size_t stateSize);
    unsigned int computeAdaptiveInterval(size_t stateSize) const;

    bool stepBackward(unsigned int frames, unsigned int rewindSpeed, std::vector<uint8_t>& outState);

private:
    bool compressXor(const uint8_t* current, const uint8_t* previous, size_t size, std::vector<uint8_t>& outCompressed);
    bool decompressAndXor(const std::vector<uint8_t>& compressed, std::vector<uint8_t>& inOutState) const;
    void evictIfNeeded();

private:
    std::atomic<bool> enabled { false };
    size_t maxBufferBytes = 64u * 1024u * 1024u;
    unsigned int baseIntervalFrames = 1;
    size_t maxSingleStateBytes = 16u * 1024u * 1024u;

    size_t stateSize = 0;
    size_t totalStoredBytes = 0;
    unsigned int framesSinceCapture = 0;
    unsigned int rewindFrameAccumulator = 0;

    std::vector<uint8_t> anchorState;
    std::vector<uint8_t> xorScratch;
    std::vector<uint8_t> compressScratch;
    std::deque<std::vector<uint8_t>> deltas;
};

} // namespace libretrodroid

#endif // LIBRETRODROID_REWINDBUFFER_H
