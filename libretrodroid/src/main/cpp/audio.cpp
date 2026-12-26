/*
 *     Copyright (C) 2019  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "log.h"

#include "audio.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>

namespace libretrodroid {

Audio::Audio(double sampleRate, double refreshRate, bool preferLowLatencyAudio) {
    LOGI("Audio initialization has been called with input sample rate %.3f", sampleRate);

    contentRefreshRate = (std::isfinite(refreshRate) && refreshRate > 0.0) ? refreshRate : 60.0;
    inputSampleRate = (std::isfinite(sampleRate) && sampleRate > 0.0) ? sampleRate : 44100.0;
    audioLatencySettings = findBestLatencySettings(preferLowLatencyAudio);
    errorCallback = std::make_shared<ErrorCallbackProxy>(this);
    std::lock_guard<std::mutex> lock(controlMutex);
    initializeStreamLocked();
}

Audio::~Audio() {
    shuttingDown.store(true, std::memory_order_release);
    if (errorCallback != nullptr) {
        errorCallback->detach();
    }
    std::lock_guard<std::mutex> lock(controlMutex);
    streamActive.store(false, std::memory_order_release);
    if (stream != nullptr) {
        stream->requestStop();
        latencyTuner.reset();
        stream->close();
        stream.reset();
    } else {
        latencyTuner.reset();
    }
    fifoBuffer.reset();
}

bool Audio::initializeStreamLocked() {
    LOGI("Using low latency stream: %d", audioLatencySettings->useLowLatencyStream);

    int32_t audioBufferSizeFrames = computeAudioBufferSize();

    oboe::AudioStreamBuilder builder;
    builder.setChannelCount(2);
    builder.setDirection(oboe::Direction::Output);
    builder.setFormat(oboe::AudioFormat::I16);
    builder.setDataCallback(this);
    builder.setErrorCallback(errorCallback);

    if (audioLatencySettings->useLowLatencyStream) {
        builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    }

    std::shared_ptr<oboe::AudioStream> newStream = nullptr;
    oboe::Result result = builder.openStream(newStream);
    if (result == oboe::Result::OK && newStream != nullptr) {
        stream = std::move(newStream);
        double streamRate = static_cast<double>(stream->getSampleRate());
        double rateRatio = streamRate > 0.0 ? (inputSampleRate / streamRate) : 1.0;
        baseConversionFactor.store(
            rateRatio,
            std::memory_order_relaxed
        );
        if (!audioLatencySettings->useLowLatencyStream) {
            int32_t streamBufferFrames = stream->getBufferSizeInFrames();
            if (streamBufferFrames > 0) {
                int32_t burstHeadroomFrames = roundToEven(
                    static_cast<int32_t>(std::lround(static_cast<double>(streamBufferFrames) * rateRatio * 2.0))
                );
                int32_t maxLegacyFrames = roundToEven(
                    static_cast<int32_t>(std::lround(inputSampleRate * 0.3))
                );
                audioBufferSizeFrames = std::max(
                    audioBufferSizeFrames,
                    std::min(burstHeadroomFrames, std::max(audioBufferSizeFrames, maxLegacyFrames))
                );
            }
        }
        baseCapacityFrames = audioBufferSizeFrames;
        fifoBuffer = std::make_unique<oboe::FifoBuffer>(sizeof(int16_t) * 2, audioBufferSizeFrames * MAX_BUFFER_SPEED);
        latencyTuner = audioLatencySettings->useLowLatencyStream
            ? std::make_unique<oboe::LatencyTuner>(*stream)
            : nullptr;
        prebuffering.store(true, std::memory_order_release);
        resetPending.store(true, std::memory_order_release);
        lastCallbackTimeNs.store(0, std::memory_order_release);
        return true;
    } else {
        LOGE("Failed to create stream. Error: %s", oboe::convertToText(result));
        latencyTuner.reset();
        stream.reset();
        return false;
    }
}

void Audio::updateTiming(double newSampleRate, double newRefreshRate, bool rebuffer) {
    if (!std::isfinite(newSampleRate) || newSampleRate <= 0.0 ||
        !std::isfinite(newRefreshRate) || newRefreshRate <= 0.0) {
        return;
    }
    std::lock_guard<std::mutex> lock(controlMutex);
    inputSampleRate = newSampleRate;
    contentRefreshRate = newRefreshRate;
    if (stream != nullptr) {
        double streamRate = static_cast<double>(stream->getSampleRate());
        if (streamRate > 0.0) {
            baseConversionFactor.store(
                inputSampleRate / streamRate,
                rebuffer ? std::memory_order_relaxed : std::memory_order_release
            );
        }
    }
    if (rebuffer) {
        prebuffering.store(true, std::memory_order_release);
        resetPending.store(true, std::memory_order_release);
    }
}

std::unique_ptr<Audio::AudioLatencySettings> Audio::findBestLatencySettings(bool preferLowLatencyAudio) {
    if (oboe::AudioStreamBuilder::isAAudioRecommended() && preferLowLatencyAudio) {
        return std::make_unique<AudioLatencySettings>(LOW_LATENCY_SETTINGS);
    } else {
        return std::make_unique<AudioLatencySettings>(DEFAULT_LATENCY_SETTINGS);
    }
}

int32_t Audio::computeAudioBufferSize() {
    double maxLatency = computeMaximumLatency();
    LOGI("Average audio latency set to: %f ms", maxLatency * 0.5);
    double sampleRateDivisor = 1000.0 / maxLatency;
    return std::max(roundToEven(static_cast<int32_t>(std::lround(inputSampleRate / sampleRateDivisor))), 64);
}

int32_t Audio::computeBufferCapacity(double speed) const {
    return static_cast<int32_t>(baseCapacityFrames * std::clamp(speed, 1.0, static_cast<double>(MAX_BUFFER_SPEED)));
}

double Audio::computeMaximumLatency() const {
    double maxLatency = (audioLatencySettings->bufferSizeInVideoFrames / contentRefreshRate) * 1000.0;
    return std::max(maxLatency, 32.0);
}

void Audio::start() {
    std::lock_guard<std::mutex> lock(controlMutex);
    startLocked();
}

void Audio::startLocked() {
    if (stream != nullptr) {
        const auto state = stream->getState();
        if (state != oboe::StreamState::Started) {
            if (fifoBuffer && state != oboe::StreamState::Starting) {
                fifoBuffer->setReadCounter(fifoBuffer->getWriteCounter());
            }
            lastCallbackTimeNs.store(0, std::memory_order_release);
        }
    }
    prebuffering.store(true, std::memory_order_release);
    resetPending.store(true, std::memory_order_release);
    streamActive.store(true, std::memory_order_release);
    if (stream != nullptr) {
        stream->requestStart();
    }
}

void Audio::stop() {
    std::lock_guard<std::mutex> lock(controlMutex);
    streamActive.store(false, std::memory_order_release);
    lastCallbackTimeNs.store(0, std::memory_order_release);
    prebuffering.store(true, std::memory_order_release);
    resetPending.store(true, std::memory_order_release);
    if (stream != nullptr) {
        stream->requestStop();
    }
}

void Audio::write(const int16_t *data, size_t frames) {
    if (data == nullptr || frames == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(controlMutex);
    if (!fifoBuffer || !streamActive.load(std::memory_order_acquire)) {
        return;
    }
    int64_t lastCbNs = lastCallbackTimeNs.load(std::memory_order_acquire);
    if (lastCbNs != 0) {
        int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count();
        if ((nowNs - lastCbNs) > CALLBACK_STALL_THRESHOLD_NS) {
            return;
        }
    }

    int32_t requested = static_cast<int32_t>(frames);
    writtenFramesTotal.fetch_add(static_cast<uint64_t>(requested), std::memory_order_relaxed);
    int32_t capacity = computeBufferCapacity(playbackSpeed.load(std::memory_order_acquire));
    int32_t room = std::max(0, capacity - static_cast<int32_t>(fifoBuffer->getFullFramesAvailable()));
    int32_t toWrite = std::min(requested, room);
    if (toWrite > 0) {
        fifoBuffer->write(data, toWrite);
    }
}

void Audio::setPlaybackSpeed(const double newPlaybackSpeed) {
    playbackSpeed.store(newPlaybackSpeed, std::memory_order_release);
}

void Audio::setMuted(bool newMuted) {
    bool prev = muted.exchange(newMuted, std::memory_order_acq_rel);
    if (prev && !newMuted) {
        prebuffering.store(true, std::memory_order_release);
        resetPending.store(true, std::memory_order_release);
    }
}

oboe::DataCallbackResult Audio::onAudioReady(oboe::AudioStream *oboeStream, void *audioData, int32_t numFrames) {
    if (numFrames <= 0) {
        return oboe::DataCallbackResult::Continue;
    }

    int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
    int64_t prevNs = lastCallbackTimeNs.load(std::memory_order_relaxed);
    if (prevNs != 0 && (nowNs - prevNs) > CALLBACK_STALL_THRESHOLD_NS) {
        if (fifoBuffer) {
            fifoBuffer->setReadCounter(fifoBuffer->getWriteCounter());
        }
        resetPending.store(true, std::memory_order_release);
    }
    lastCallbackTimeNs.store(nowNs, std::memory_order_release);

    auto outputArray = reinterpret_cast<int16_t *>(audioData);
    if (muted.load(std::memory_order_acquire) || !fifoBuffer) {
        if (fifoBuffer) {
            fifoBuffer->setReadCounter(fifoBuffer->getWriteCounter());
        }
        std::memset(outputArray, 0, static_cast<size_t>(numFrames) * 2 * sizeof(int16_t));
        return oboe::DataCallbackResult::Continue;
    }

    if (resetPending.exchange(false, std::memory_order_acq_rel)) {
        resampler.reset();
        errorIntegral = 0.0;
        lastOutputL = 0.0f;
        lastOutputR = 0.0f;
        needsFadeIn = true;
        consecutiveUnderruns = 0;
        resetTimeStretchState();
        prebuffering.store(true, std::memory_order_relaxed);
    }

    double currentSpeed = playbackSpeed.load(std::memory_order_acquire);
    bool fastForward = currentSpeed > 1.05;
    int32_t capacity = computeBufferCapacity(currentSpeed);
    int32_t available = static_cast<int32_t>(fifoBuffer->getFullFramesAvailable());

    bool speedChanged = currentSpeed != lastCallbackSpeed;
    bool speedIncreased = currentSpeed > lastCallbackSpeed;
    lastCallbackSpeed = currentSpeed;
    if (speedChanged) {
        effectiveFastForwardSpeed = currentSpeed;
        smoothedFastForwardSpeed = currentSpeed;
        recentFastForwardSpeed = currentSpeed;
        errorIntegral = 0.0;
        rateWindowInFrames = 0;
        rateWindowExpected1x = 0.0;
        rateWindowDt = 0.0;
        lastObservedWrittenFrames = writtenFramesTotal.load(std::memory_order_relaxed);
    }

    double streamRate = oboeStream != nullptr ? static_cast<double>(oboeStream->getSampleRate()) : 48000.0;
    double dt = streamRate > 0.0 ? static_cast<double>(numFrames) / streamRate : 0.01;
    double baseRate = baseConversionFactor.load(std::memory_order_acquire);
    if (fastForward) {
        trackFastForwardSpeed(currentSpeed, baseRate * static_cast<double>(numFrames), dt);
    }

    int32_t effectiveCapacity = fastForward
        ? std::clamp(computeBufferCapacity(effectiveFastForwardSpeed), baseCapacityFrames, capacity)
        : capacity;
    int32_t targetPrebuffer = std::max<int32_t>(effectiveCapacity / 2, 16);
    if (available > capacity) {
        fifoBuffer->setReadCounter(fifoBuffer->getWriteCounter() - static_cast<uint64_t>(targetPrebuffer));
        available = targetPrebuffer;
        needsFadeIn = true;
    }
    if (speedIncreased && available < targetPrebuffer && !prebuffering.load(std::memory_order_relaxed)) {
        prebuffering.store(true, std::memory_order_relaxed);
        resetTimeStretchState();
        fadeOutputToSilence(outputArray, 0, numFrames, lastOutputL, lastOutputR);
        return oboe::DataCallbackResult::Continue;
    }
    if (prebuffering.load(std::memory_order_relaxed)) {
        if (available < targetPrebuffer) {
            std::memset(outputArray, 0, static_cast<size_t>(numFrames) * 2 * sizeof(int16_t));
            return oboe::DataCallbackResult::Continue;
        }
        prebuffering.store(false, std::memory_order_relaxed);
        needsFadeIn = true;
        consecutiveUnderruns = 0;
    }

    double effectiveSpeed = currentSpeed;
    if (fastForward) {
        effectiveSpeed = effectiveFastForwardSpeed;
        effectiveCapacity = std::clamp(computeBufferCapacity(effectiveSpeed), baseCapacityFrames, capacity);
    }

    double dynamicBufferFactor = computeDynamicBufferConversionFactor(dt, stretchActive, effectiveCapacity, fastForward);
    double baseFactor = baseRate * effectiveSpeed;
    double finalConversionFactor = baseFactor * dynamicBufferFactor;
    bool allowTimeStretch = !fastForward && currentSpeed > 0.0;

    int32_t outPos = 0;
    while (outPos < numFrames) {
        if (stretchOutCount > 0) {
            int32_t copyFrames = std::min(numFrames - outPos, stretchOutCount);
            const int16_t* src = &stretchOutBuf[stretchOutReadPos * 2];
            std::memcpy(&outputArray[outPos * 2], src, static_cast<size_t>(copyFrames) * 2 * sizeof(int16_t));
            if (needsFadeIn) {
                applyFadeIn(&outputArray[outPos * 2], copyFrames);
            }
            if (!stretchActive) {
                appendRecentOutput(&outputArray[outPos * 2], copyFrames);
            }
            stretchOutReadPos += copyFrames;
            stretchOutCount -= copyFrames;
            if (stretchOutCount == 0) {
                stretchOutReadPos = 0;
            }
            outPos += copyFrames;
            consecutiveUnderruns = 0;
            lastOutputL = static_cast<float>(outputArray[(outPos - 1) * 2]);
            lastOutputR = static_cast<float>(outputArray[(outPos - 1) * 2 + 1]);
            continue;
        }

        int32_t curAvail = static_cast<int32_t>(fifoBuffer->getFullFramesAvailable());
        double fill = capacity > 0 ? static_cast<double>(curAvail) / static_cast<double>(capacity) : 1.0;

        if (stretchActive) {
            if (!allowTimeStretch || fill >= 0.34) {
                int32_t flushCount = std::max(0, stretchSrcCount - STRETCH_HOP_OUT);
                flushCount = std::min(flushCount, STRETCH_OUT_CAPACITY);
                if (flushCount > 0) {
                    std::memcpy(
                        stretchOutBuf.data(),
                        &stretchSrcBuf[STRETCH_HOP_OUT * 2],
                        static_cast<size_t>(flushCount) * 2 * sizeof(int16_t)
                    );
                    stretchOutReadPos = 0;
                    stretchOutCount = flushCount;
                } else {
                    needsFadeIn = true;
                }
                stretchSrcCount = 0;
                stretchActive = false;
                continue;
            }

            double norm = std::clamp((fill - 0.04) / (0.30 - 0.04), 0.0, 1.0);
            double tempo = 0.45 + 0.53 * norm;
            if (generateStretchHop(*fifoBuffer, baseFactor, tempo)) {
                continue;
            }
            // Genuine FIFO depletion (e.g., long load freeze): flush unplayed source tail then fade cleanly.
            int32_t remainingSrc = std::max(0, stretchSrcCount - STRETCH_HOP_OUT);
            if (remainingSrc > 0) {
                int32_t copyFrames = std::min(numFrames - outPos, remainingSrc);
                std::memcpy(
                    &outputArray[outPos * 2],
                    &stretchSrcBuf[STRETCH_HOP_OUT * 2],
                    static_cast<size_t>(copyFrames) * 2 * sizeof(int16_t)
                );
                stretchSrcCount -= copyFrames;
                if (copyFrames < remainingSrc) {
                    std::memmove(
                        &stretchSrcBuf[STRETCH_HOP_OUT * 2],
                        &stretchSrcBuf[(STRETCH_HOP_OUT + copyFrames) * 2],
                        static_cast<size_t>(remainingSrc - copyFrames) * 2 * sizeof(int16_t)
                    );
                }
                outPos += copyFrames;
                consecutiveUnderruns = 0;
                lastOutputL = static_cast<float>(outputArray[(outPos - 1) * 2]);
                lastOutputR = static_cast<float>(outputArray[(outPos - 1) * 2 + 1]);
                continue;
            }
            stretchActive = false;
            stretchSrcCount = 0;
            fadeAndTrackUnderrun(outputArray, outPos, numFrames);
            break;
        }

        if (allowTimeStretch && fill < 0.24 && stretchSrcCount >= STRETCH_SEQ_FRAMES && baseFactor > 0.0) {
            int32_t safePullAvail = static_cast<int32_t>(std::floor(std::max(0, curAvail - 16) / baseFactor));
            int32_t minPullForFirstHop = STRETCH_OVERLAP_FRAMES + (STRETCH_HOP_OUT - STRETCH_SEEK_HALF);
            if (safePullAvail >= minPullForFirstHop) {
                int32_t pulled = pullSourceFrames(
                    *fifoBuffer,
                    baseFactor,
                    STRETCH_SEQ_FRAMES + STRETCH_OVERLAP_FRAMES + STRETCH_HOP_OUT
                );
                if (pulled >= minPullForFirstHop &&
                    stretchSrcCount >= STRETCH_SEQ_FRAMES + STRETCH_OVERLAP_FRAMES) {
                    std::memcpy(
                        stretchPrevTail.data(),
                        &stretchSrcBuf[STRETCH_SEQ_FRAMES * 2],
                        static_cast<size_t>(STRETCH_OVERLAP_FRAMES) * 2 * sizeof(int16_t)
                    );
                    constexpr int32_t shift = STRETCH_SEQ_FRAMES - STRETCH_HOP_OUT;
                    static_assert(shift == STRETCH_OVERLAP_FRAMES, "Stretch seam must stay aligned");
                    std::memmove(
                        stretchSrcBuf.data(),
                        &stretchSrcBuf[shift * 2],
                        static_cast<size_t>(stretchSrcCount - shift) * 2 * sizeof(int16_t)
                    );
                    stretchSrcCount -= shift;
                    stretchOutReadPos = 0;
                    stretchOutCount = 0;
                    stretchActive = true;
                    continue;
                }
            }
        }

        if (curAvail == 0 || finalConversionFactor <= 0.0) {
            fadeAndTrackUnderrun(outputArray, outPos, numFrames);
            break;
        }

        int32_t remaining = numFrames - outPos;
        int32_t underrunFrame = remaining;
        bool ok = resampler.resampleFromFifo(*fifoBuffer, &outputArray[outPos * 2], remaining, finalConversionFactor, underrunFrame);
        int32_t produced = ok ? remaining : underrunFrame;
        if (produced > 0) {
            if (needsFadeIn) {
                applyFadeIn(&outputArray[outPos * 2], produced);
            }
            appendRecentOutput(&outputArray[outPos * 2], produced);
            lastOutputL = static_cast<float>(outputArray[(outPos + produced - 1) * 2]);
            lastOutputR = static_cast<float>(outputArray[(outPos + produced - 1) * 2 + 1]);
            outPos += produced;
        }
        if (ok) {
            consecutiveUnderruns = 0;
        } else {
            fadeAndTrackUnderrun(outputArray, outPos, numFrames);
            break;
        }
    }

    if (latencyTuner) {
        latencyTuner->tune();
    }

    return oboe::DataCallbackResult::Continue;
}

void Audio::resetTimeStretchState() {
    stretchSrcCount = 0;
    stretchOutReadPos = 0;
    stretchOutCount = 0;
    stretchActive = false;
    stretchPrevTail.fill(0);
}

void Audio::appendRecentOutput(const int16_t* samples, int32_t frames) {
    if (samples == nullptr || frames <= 0) {
        return;
    }
    if (frames >= STRETCH_SEQ_FRAMES) {
        const int16_t* tail = &samples[(frames - STRETCH_SEQ_FRAMES) * 2];
        std::memcpy(stretchSrcBuf.data(), tail, static_cast<size_t>(STRETCH_SEQ_FRAMES) * 2 * sizeof(int16_t));
        stretchSrcCount = STRETCH_SEQ_FRAMES;
        return;
    }
    int32_t keep = std::min(stretchSrcCount, STRETCH_SEQ_FRAMES - frames);
    if (keep > 0 && keep < stretchSrcCount) {
        std::memmove(
            stretchSrcBuf.data(),
            &stretchSrcBuf[(stretchSrcCount - keep) * 2],
            static_cast<size_t>(keep) * 2 * sizeof(int16_t)
        );
    }
    std::memcpy(
        &stretchSrcBuf[keep * 2],
        samples,
        static_cast<size_t>(frames) * 2 * sizeof(int16_t)
    );
    stretchSrcCount = keep + frames;
}

int32_t Audio::pullSourceFrames(oboe::FifoBuffer& fifo, double factor, int32_t targetTotalFrames) {
    if (factor <= 0.0 || stretchSrcCount >= targetTotalFrames) {
        return 0;
    }
    int32_t wanted = std::min(targetTotalFrames - stretchSrcCount, STRETCH_SRC_CAPACITY - stretchSrcCount);
    if (wanted <= 0) {
        return 0;
    }
    int32_t fifoAvail = static_cast<int32_t>(fifo.getFullFramesAvailable());
    int32_t safeMaxOut = static_cast<int32_t>(std::floor(std::max(0, fifoAvail - 16) / factor));
    int32_t toPull = std::min(wanted, safeMaxOut);
    if (toPull <= 0) {
        return 0;
    }
    int32_t underrunFrame = toPull;
    bool ok = resampler.resampleFromFifo(fifo, &stretchSrcBuf[stretchSrcCount * 2], toPull, factor, underrunFrame);
    int32_t produced = ok ? toPull : underrunFrame;
    stretchSrcCount += produced;
    return produced;
}

bool Audio::generateStretchHop(oboe::FifoBuffer& fifo, double factor, double tempo) {
    int32_t step = std::clamp(
        static_cast<int32_t>(std::lround(tempo * static_cast<double>(STRETCH_HOP_OUT))),
        STRETCH_MIN_HOP,
        STRETCH_HOP_OUT
    );
    int32_t searchMin = std::max(0, step - STRETCH_SEEK_HALF);
    int32_t searchMax = step + STRETCH_SEEK_HALF;

    pullSourceFrames(fifo, factor, searchMax + STRETCH_SEQ_FRAMES);

    int32_t maxPossiblePos = stretchSrcCount - STRETCH_SEQ_FRAMES;
    if (maxPossiblePos < searchMin) {
        return false;
    }
    searchMax = std::min(searchMax, maxPossiblePos);

    int32_t maxAmp = 0;
    for (int32_t i = 0; i < STRETCH_OVERLAP_FRAMES; i += 8) {
        maxAmp = std::max(maxAmp, std::abs(static_cast<int32_t>(stretchPrevTail[i * 2])));
        maxAmp = std::max(maxAmp, std::abs(static_cast<int32_t>(stretchPrevTail[i * 2 + 1])));
    }

    int32_t bestPos = std::clamp(step, searchMin, searchMax);
    if (maxAmp >= 16) {
        int64_t bestSad = INT64_MAX;
        for (int32_t pos = searchMin; pos <= searchMax; pos += 4) {
            int64_t sad = 0;
            const int16_t* cand = &stretchSrcBuf[pos * 2];
            for (int32_t k = 0; k < STRETCH_OVERLAP_FRAMES; k += 4) {
                sad += std::abs(static_cast<int32_t>(stretchPrevTail[k * 2]) - cand[k * 2])
                     + std::abs(static_cast<int32_t>(stretchPrevTail[k * 2 + 1]) - cand[k * 2 + 1]);
            }
            if (sad < bestSad) {
                bestSad = sad;
                bestPos = pos;
            }
        }
        int32_t coarsePos = bestPos;
        int32_t minRefine = std::max(searchMin, coarsePos - 3);
        int32_t maxRefine = std::min(searchMax, coarsePos + 3);
        bestSad = INT64_MAX;
        for (int32_t pos = minRefine; pos <= maxRefine; ++pos) {
            int64_t sad = 0;
            const int16_t* cand = &stretchSrcBuf[pos * 2];
            for (int32_t k = 0; k < STRETCH_OVERLAP_FRAMES; k += 2) {
                sad += std::abs(static_cast<int32_t>(stretchPrevTail[k * 2]) - cand[k * 2])
                     + std::abs(static_cast<int32_t>(stretchPrevTail[k * 2 + 1]) - cand[k * 2 + 1]);
            }
            if (sad < bestSad) {
                bestSad = sad;
                bestPos = pos;
            }
        }
    }

    constexpr float kPi = 3.14159265358979f;
    const int16_t* chosen = &stretchSrcBuf[bestPos * 2];
    for (int32_t i = 0; i < STRETCH_OVERLAP_FRAMES; ++i) {
        float w = 0.5f * (1.0f - std::cos(kPi * (i + 0.5f) / static_cast<float>(STRETCH_OVERLAP_FRAMES)));
        float outL = (1.0f - w) * stretchPrevTail[i * 2] + w * chosen[i * 2];
        float outR = (1.0f - w) * stretchPrevTail[i * 2 + 1] + w * chosen[i * 2 + 1];
        stretchOutBuf[i * 2] = static_cast<int16_t>(std::lroundf(outL));
        stretchOutBuf[i * 2 + 1] = static_cast<int16_t>(std::lroundf(outR));
    }

    int32_t bodyFrames = STRETCH_HOP_OUT - STRETCH_OVERLAP_FRAMES;
    std::memcpy(
        &stretchOutBuf[STRETCH_OVERLAP_FRAMES * 2],
        &chosen[STRETCH_OVERLAP_FRAMES * 2],
        static_cast<size_t>(bodyFrames) * 2 * sizeof(int16_t)
    );

    std::memcpy(
        stretchPrevTail.data(),
        &chosen[STRETCH_HOP_OUT * 2],
        static_cast<size_t>(STRETCH_OVERLAP_FRAMES) * 2 * sizeof(int16_t)
    );

    if (bestPos > 0) {
        std::memmove(
            stretchSrcBuf.data(),
            &stretchSrcBuf[bestPos * 2],
            static_cast<size_t>(stretchSrcCount - bestPos) * 2 * sizeof(int16_t)
        );
        stretchSrcCount -= bestPos;
    }

    stretchOutReadPos = 0;
    stretchOutCount = STRETCH_HOP_OUT;
    return true;
}

void Audio::trackFastForwardSpeed(double currentSpeed, double expectedFrames, double dt) {
    uint64_t currentWritten = writtenFramesTotal.load(std::memory_order_relaxed);
    rateWindowInFrames += currentWritten - lastObservedWrittenFrames;
    lastObservedWrittenFrames = currentWritten;
    rateWindowExpected1x += expectedFrames;
    rateWindowDt += dt;
    if (rateWindowDt < FAST_FORWARD_RATE_WINDOW_SEC || rateWindowExpected1x <= 0.0) {
        return;
    }

    double measuredSpeed = static_cast<double>(rateWindowInFrames) / rateWindowExpected1x;
    rateWindowInFrames = 0;
    rateWindowExpected1x = 0.0;
    rateWindowDt = 0.0;
    if (measuredSpeed <= 0.0) {
        return;
    }

    measuredSpeed = std::clamp(
        measuredSpeed,
        smoothedFastForwardSpeed * FAST_FORWARD_MAX_SLOWDOWN,
        currentSpeed * FAST_FORWARD_MAX_SPEEDUP
    );
    recentFastForwardSpeed = (recentFastForwardSpeed + measuredSpeed) * 0.5;
    smoothedFastForwardSpeed =
        smoothedFastForwardSpeed * FAST_FORWARD_EMA_KEEP + measuredSpeed * FAST_FORWARD_EMA_UPDATE;
    if (std::abs(measuredSpeed - smoothedFastForwardSpeed) > smoothedFastForwardSpeed * FAST_FORWARD_JUMP_THRESHOLD) {
        recentFastForwardSpeed = measuredSpeed;
        smoothedFastForwardSpeed = measuredSpeed;
    } else if (std::abs(recentFastForwardSpeed - smoothedFastForwardSpeed) >
        smoothedFastForwardSpeed * FAST_FORWARD_CATCH_UP_THRESHOLD) {
        smoothedFastForwardSpeed = recentFastForwardSpeed;
    }

    double lockThreshold = effectiveFastForwardSpeed >= currentSpeed
        ? FAST_FORWARD_UNLOCK_THRESHOLD
        : FAST_FORWARD_LOCK_THRESHOLD;
    effectiveFastForwardSpeed = smoothedFastForwardSpeed >= currentSpeed * lockThreshold
        ? currentSpeed
        : std::clamp(smoothedFastForwardSpeed, 0.5, currentSpeed);
}

double Audio::computeDynamicBufferConversionFactor(double dt, bool freezeIntegral, int32_t capacity, bool fastForward) {
    double framesCapacityInBuffer = capacity;
    double framesAvailableInBuffer = fifoBuffer->getFullFramesAvailable();

    double errorMeasure = (framesCapacityInBuffer - 2.0 * framesAvailableInBuffer) / framesCapacityInBuffer;

    if (fastForward) {
        errorIntegral = 0.0;
        bool holdingSpeed = effectiveFastForwardSpeed >= lastCallbackSpeed;
        double gain = holdingSpeed ? FAST_FORWARD_KP : FAST_FORWARD_TRACKING_KP;
        double limit = holdingSpeed ? FAST_FORWARD_MAX_P : FAST_FORWARD_TRACKING_MAX_P;
        double proportionalAdjustment = std::clamp(gain * errorMeasure, -limit, limit);
        return 1.0 - proportionalAdjustment;
    }

    double maxIntegral = maxi / ki;
    if (freezeIntegral) {
        errorIntegral *= 0.85;
    } else {
        errorIntegral = std::clamp(errorIntegral + errorMeasure * dt, -maxIntegral, maxIntegral);
    }

    double proportionalAdjustment = std::clamp(kp * errorMeasure, -maxp, maxp);
    double integralAdjustment = std::clamp(ki * errorIntegral, -maxi, maxi);

    double finalAdjustment = proportionalAdjustment + integralAdjustment;

    return 1.0 - finalAdjustment;
}

int32_t Audio::roundToEven(int32_t x) {
    return (x / 2) * 2;
}

void Audio::fadeOutputToSilence(
    int16_t* outputArray,
    int32_t startFrame,
    int32_t numFrames,
    float& lastL,
    float& lastR
) {
    for (int32_t i = startFrame; i < numFrames; ++i) {
        lastL *= 0.94f;
        lastR *= 0.94f;
        outputArray[i * 2] = static_cast<int16_t>(std::lroundf(lastL));
        outputArray[i * 2 + 1] = static_cast<int16_t>(std::lroundf(lastR));
    }
}

void Audio::applyFadeIn(int16_t* outputArray, int32_t frames) {
    if (frames <= 0) {
        return;
    }
    int32_t fadeFrames = std::min(frames, FADE_IN_FRAMES);
    float invFade = 1.0f / static_cast<float>(fadeFrames);
    for (int32_t i = 0; i < fadeFrames; ++i) {
        float t = static_cast<float>(i + 1) * invFade;
        float sampleL = lastOutputL + (static_cast<float>(outputArray[i * 2]) - lastOutputL) * t;
        float sampleR = lastOutputR + (static_cast<float>(outputArray[i * 2 + 1]) - lastOutputR) * t;
        outputArray[i * 2] = static_cast<int16_t>(std::clamp(std::lroundf(sampleL), -32768L, 32767L));
        outputArray[i * 2 + 1] = static_cast<int16_t>(std::clamp(std::lroundf(sampleR), -32768L, 32767L));
    }
    needsFadeIn = false;
}

void Audio::fadeAndTrackUnderrun(int16_t* outputArray, int32_t startFrame, int32_t numFrames) {
    fadeOutputToSilence(outputArray, startFrame, numFrames, lastOutputL, lastOutputR);
    needsFadeIn = true;
    if (fifoBuffer && fifoBuffer->getFullFramesAvailable() == 0 &&
        ++consecutiveUnderruns >= MAX_UNDERRUN_CALLBACKS_BEFORE_REBUFFER) {
        if (lastCallbackSpeed > 1.05) {
            effectiveFastForwardSpeed = std::max(0.5, effectiveFastForwardSpeed * 0.85);
        }
        prebuffering.store(true, std::memory_order_relaxed);
        resetPending.store(true, std::memory_order_relaxed);
    }
}

void Audio::handleStreamErrorAfterClose(oboe::AudioStream* oldStream, oboe::Result result) {
    LOGI("Stream error in oboe::onErrorAfterClose %s", oboe::convertToText(result));

    if (result != oboe::Result::ErrorDisconnected || shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard<std::mutex> lock(controlMutex);
    if (shuttingDown.load(std::memory_order_acquire) || stream.get() != oldStream) {
        return;
    }
    latencyTuner.reset();
    stream.reset();
    initializeStreamLocked();
    if (streamActive.load(std::memory_order_acquire)) {
        startLocked();
    }
}

} //namespace libretrodroid
