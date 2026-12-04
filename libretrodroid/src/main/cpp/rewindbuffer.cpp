#include "rewindbuffer.h"

#include <algorithm>
#include <cstring>
#include <zlib.h>

namespace libretrodroid {

namespace {

void xorBuffers(const uint8_t* a, const uint8_t* b, uint8_t* out, size_t size) {
    size_t i = 0;
    const size_t wordLimit = size & ~static_cast<size_t>(7);
    for (; i < wordLimit; i += 8) {
        uint64_t va = 0;
        uint64_t vb = 0;
        std::memcpy(&va, a + i, 8);
        std::memcpy(&vb, b + i, 8);
        uint64_t vr = va ^ vb;
        std::memcpy(out + i, &vr, 8);
    }
    for (; i < size; ++i) {
        out[i] = a[i] ^ b[i];
    }
}

void xorInPlace(uint8_t* dst, const uint8_t* mask, size_t size) {
    size_t i = 0;
    const size_t wordLimit = size & ~static_cast<size_t>(7);
    for (; i < wordLimit; i += 8) {
        uint64_t vd = 0;
        uint64_t vm = 0;
        std::memcpy(&vd, dst + i, 8);
        std::memcpy(&vm, mask + i, 8);
        vd ^= vm;
        std::memcpy(dst + i, &vd, 8);
    }
    for (; i < size; ++i) {
        dst[i] ^= mask[i];
    }
}

} // namespace

void RewindBuffer::configure(
    bool newEnabled,
    size_t newMaxBufferBytes,
    unsigned int newBaseIntervalFrames,
    size_t newMaxSingleStateBytes
) {
    maxBufferBytes = std::max<size_t>(newMaxBufferBytes, 4u * 1024u * 1024u);
    baseIntervalFrames = std::max(newBaseIntervalFrames, 1u);
    maxSingleStateBytes = std::max<size_t>(newMaxSingleStateBytes, 64u * 1024u);

    if (enabled.load(std::memory_order_acquire) != newEnabled) {
        enabled.store(newEnabled, std::memory_order_release);
        if (!newEnabled) {
            clear();
        }
    } else if (newEnabled) {
        evictIfNeeded();
    }
}

void RewindBuffer::clear() {
    deltas.clear();
    anchorState.clear();
    xorScratch.clear();
    compressScratch.clear();
    stateSize = 0;
    totalStoredBytes = 0;
    framesSinceCapture = 0;
    rewindFrameAccumulator = 0;
}

float RewindBuffer::getUsageRatio() const {
    if (maxBufferBytes == 0) {
        return 0.0f;
    }
    double ratio = static_cast<double>(totalStoredBytes) / static_cast<double>(maxBufferBytes);
    return static_cast<float>(std::clamp(ratio, 0.0, 1.0));
}

unsigned int RewindBuffer::computeAdaptiveInterval(size_t currentSize) const {
    if (currentSize > 4u * 1024u * 1024u) {
        return std::max(baseIntervalFrames, 4u);
    }
    if (currentSize > 1024u * 1024u) {
        return std::max(baseIntervalFrames, 3u);
    }
    if (currentSize > 256u * 1024u) {
        return std::max(baseIntervalFrames, 2u);
    }
    return baseIntervalFrames;
}

bool RewindBuffer::shouldCaptureNextFrame(size_t currentSize) {
    if (!enabled.load(std::memory_order_acquire) || currentSize == 0 || currentSize > maxSingleStateBytes) {
        return false;
    }
    if (anchorState.empty() || stateSize != currentSize) {
        framesSinceCapture = 0;
        return true;
    }
    framesSinceCapture++;
    unsigned int interval = computeAdaptiveInterval(currentSize);
    if (framesSinceCapture >= interval) {
        framesSinceCapture = 0;
        return true;
    }
    return false;
}

bool RewindBuffer::captureState(size_t currentSize, const uint8_t* rawStateData) {
    if (!enabled.load(std::memory_order_acquire) || rawStateData == nullptr || currentSize == 0 || currentSize > maxSingleStateBytes) {
        return false;
    }

    if (stateSize != currentSize || anchorState.size() != currentSize) {
        clear();
        stateSize = currentSize;
        anchorState.assign(rawStateData, rawStateData + currentSize);
        xorScratch.resize(currentSize);
        return true;
    }

    std::vector<uint8_t> compressed;
    if (!compressXor(rawStateData, anchorState.data(), currentSize, compressed)) {
        return false;
    }

    if (compressed.size() >= maxBufferBytes) {
        return false;
    }

    deltas.push_back(std::move(compressed));
    totalStoredBytes += deltas.back().size();
    std::memcpy(anchorState.data(), rawStateData, currentSize);
    rewindFrameAccumulator = 0;
    evictIfNeeded();
    return true;
}

bool RewindBuffer::stepBackward(unsigned int frames, unsigned int rewindSpeed, std::vector<uint8_t>& outState) {
    if (frames == 0) {
        return false;
    }
    if (deltas.empty() || anchorState.size() != stateSize || stateSize == 0) {
        rewindFrameAccumulator = 0;
        return false;
    }

    unsigned int interval = computeAdaptiveInterval(stateSize);
    unsigned int requestedTicks = frames * std::max(rewindSpeed, 1u);
    rewindFrameAccumulator += requestedTicks;

    unsigned int popsNeeded = rewindFrameAccumulator / interval;
    if (popsNeeded == 0) {
        return false;
    }
    rewindFrameAccumulator %= interval;

    bool poppedAny = false;
    while (popsNeeded > 0 && !deltas.empty()) {
        auto chunk = std::move(deltas.back());
        totalStoredBytes -= chunk.size();
        deltas.pop_back();

        if (!decompressAndXor(chunk, anchorState)) {
            clear();
            return false;
        }
        poppedAny = true;
        popsNeeded--;
    }

    if (!poppedAny) {
        return false;
    }

    framesSinceCapture = 0;
    outState = anchorState;
    return true;
}

bool RewindBuffer::compressXor(
    const uint8_t* current,
    const uint8_t* previous,
    size_t size,
    std::vector<uint8_t>& outCompressed
) {
    if (xorScratch.size() != size) {
        xorScratch.resize(size);
    }
    xorBuffers(current, previous, xorScratch.data(), size);

    uLongf bound = compressBound(static_cast<uLong>(size));
    if (compressScratch.size() < bound) {
        compressScratch.resize(bound);
    }

    uLongf destLen = bound;
    int res = compress2(
        compressScratch.data(),
        &destLen,
        xorScratch.data(),
        static_cast<uLong>(size),
        Z_BEST_SPEED
    );
    if (res != Z_OK) {
        return false;
    }

    outCompressed.assign(compressScratch.data(), compressScratch.data() + destLen);
    return true;
}

bool RewindBuffer::decompressAndXor(const std::vector<uint8_t>& compressed, std::vector<uint8_t>& inOutState) const {
    if (inOutState.size() != stateSize || stateSize == 0) {
        return false;
    }

    std::vector<uint8_t> decoded(stateSize);
    uLongf destLen = static_cast<uLongf>(stateSize);
    int res = uncompress(
        decoded.data(),
        &destLen,
        compressed.data(),
        static_cast<uLong>(compressed.size())
    );
    if (res != Z_OK || destLen != stateSize) {
        return false;
    }

    xorInPlace(inOutState.data(), decoded.data(), stateSize);
    return true;
}

void RewindBuffer::evictIfNeeded() {
    while (totalStoredBytes > maxBufferBytes && !deltas.empty()) {
        totalStoredBytes -= deltas.front().size();
        deltas.pop_front();
    }
}

} // namespace libretrodroid
