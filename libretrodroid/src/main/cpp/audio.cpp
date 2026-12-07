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

    contentRefreshRate = refreshRate;
    inputSampleRate = sampleRate;
    audioLatencySettings = findBestLatencySettings(preferLowLatencyAudio);
    std::lock_guard<std::mutex> lock(controlMutex);
    initializeStreamLocked();
}

bool Audio::initializeStreamLocked() {
    LOGI("Using low latency stream: %d", audioLatencySettings->useLowLatencyStream);

    int32_t audioBufferSizeFrames = computeAudioBufferSize();

    oboe::AudioStreamBuilder builder;
    builder.setChannelCount(2);
    builder.setDirection(oboe::Direction::Output);
    builder.setFormat(oboe::AudioFormat::I16);
    builder.setDataCallback(this);
    builder.setErrorCallback(this);

    if (audioLatencySettings->useLowLatencyStream) {
        builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    } else {
        int32_t defaultOutputRate = oboe::DefaultStreamValues::SampleRate > 0
            ? oboe::DefaultStreamValues::SampleRate
            : 48000;
        int32_t outputCallbackFrames = std::clamp(
            roundToEven(static_cast<int32_t>(std::lround(defaultOutputRate * 0.02))),
            256,
            960
        );
        builder.setFramesPerCallback(outputCallbackFrames);
    }

    oboe::Result result = builder.openManagedStream(stream);
    if (result == oboe::Result::OK) {
        double streamRate = static_cast<double>(stream->getSampleRate());
        baseConversionFactor.store(
            streamRate > 0.0 ? (inputSampleRate / streamRate) : 1.0,
            std::memory_order_relaxed
        );
        fifoBuffer = std::make_unique<oboe::FifoBuffer>(sizeof(int16_t) * 2, audioBufferSizeFrames);
        latencyTuner = audioLatencySettings->useLowLatencyStream
            ? std::make_unique<oboe::LatencyTuner>(*stream)
            : nullptr;
        prebuffering.store(true, std::memory_order_release);
        resetPending.store(true, std::memory_order_release);
        lastCallbackTimeNs.store(0, std::memory_order_release);
        return true;
    } else {
        LOGE("Failed to create stream. Error: %s", oboe::convertToText(result));
        stream = nullptr;
        latencyTuner = nullptr;
        return false;
    }
}

void Audio::updateTiming(double newSampleRate, double newRefreshRate) {
    if (newSampleRate <= 0.0 || newRefreshRate <= 0.0) {
        return;
    }
    std::lock_guard<std::mutex> lock(controlMutex);
    inputSampleRate = newSampleRate;
    contentRefreshRate = newRefreshRate;
    if (stream != nullptr) {
        double streamRate = static_cast<double>(stream->getSampleRate());
        if (streamRate > 0.0) {
            baseConversionFactor.store(inputSampleRate / streamRate, std::memory_order_relaxed);
        }
    }
    prebuffering.store(true, std::memory_order_release);
    resetPending.store(true, std::memory_order_release);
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

double Audio::computeMaximumLatency() const {
    double maxLatency = (audioLatencySettings->bufferSizeInVideoFrames / contentRefreshRate) * 1000.0;
    return std::max(maxLatency, 32.0);
}

void Audio::start() {
    std::lock_guard<std::mutex> lock(controlMutex);
    startLocked();
}

void Audio::startLocked() {
    if (stream != nullptr && stream->getState() != oboe::StreamState::Started) {
        if (fifoBuffer) {
            fifoBuffer->setReadCounter(fifoBuffer->getWriteCounter());
        }
        lastCallbackTimeNs.store(0, std::memory_order_release);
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
    fifoBuffer->write(data, requested);
}

void Audio::setPlaybackSpeed(const double newPlaybackSpeed) {
    playbackSpeed.store(newPlaybackSpeed, std::memory_order_relaxed);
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
        consecutiveUnderruns = 0;
        prebuffering.store(true, std::memory_order_relaxed);
    }

    int32_t capacity = static_cast<int32_t>(fifoBuffer->getBufferCapacityInFrames());
    int32_t available = static_cast<int32_t>(fifoBuffer->getFullFramesAvailable());

    int32_t targetPrebuffer = std::max<int32_t>(capacity / 3, 16);
    if (prebuffering.load(std::memory_order_relaxed)) {
        if (available < targetPrebuffer) {
            std::memset(outputArray, 0, static_cast<size_t>(numFrames) * 2 * sizeof(int16_t));
            return oboe::DataCallbackResult::Continue;
        }
        prebuffering.store(false, std::memory_order_relaxed);
        consecutiveUnderruns = 0;
    }

    if (available == 0) {
        fadeOutputToSilence(outputArray, 0, numFrames, lastOutputL, lastOutputR);
        consecutiveUnderruns++;
        if (consecutiveUnderruns >= MAX_UNDERRUN_CALLBACKS_BEFORE_REBUFFER) {
            prebuffering.store(true, std::memory_order_relaxed);
            resetPending.store(true, std::memory_order_relaxed);
        }
        return oboe::DataCallbackResult::Continue;
    }

    double dynamicBufferFactor = computeDynamicBufferConversionFactor(0.001 * numFrames);
    double currentSpeed = playbackSpeed.load(std::memory_order_relaxed);
    double finalConversionFactor =
        baseConversionFactor.load(std::memory_order_relaxed) * dynamicBufferFactor * currentSpeed;

    int32_t underrunFrame = numFrames;
    bool ok = resampler.resampleFromFifo(*fifoBuffer, outputArray, numFrames, finalConversionFactor, underrunFrame);

    if (ok) {
        lastOutputL = static_cast<float>(outputArray[(numFrames - 1) * 2]);
        lastOutputR = static_cast<float>(outputArray[(numFrames - 1) * 2 + 1]);
        consecutiveUnderruns = 0;
    } else {
        if (underrunFrame > 0) {
            lastOutputL = static_cast<float>(outputArray[(underrunFrame - 1) * 2]);
            lastOutputR = static_cast<float>(outputArray[(underrunFrame - 1) * 2 + 1]);
        }
        fadeOutputToSilence(outputArray, underrunFrame, numFrames, lastOutputL, lastOutputR);
        if (fifoBuffer->getFullFramesAvailable() == 0) {
            consecutiveUnderruns++;
            if (consecutiveUnderruns >= MAX_UNDERRUN_CALLBACKS_BEFORE_REBUFFER) {
                prebuffering.store(true, std::memory_order_relaxed);
                resetPending.store(true, std::memory_order_relaxed);
            }
        }
    }

    if (latencyTuner) {
        latencyTuner->tune();
    }

    return oboe::DataCallbackResult::Continue;
}

double Audio::computeDynamicBufferConversionFactor(double dt) {
    double framesCapacityInBuffer = fifoBuffer->getBufferCapacityInFrames();
    double framesAvailableInBuffer = fifoBuffer->getFullFramesAvailable();

    double errorMeasure = (framesCapacityInBuffer - 2.0 * framesAvailableInBuffer) / framesCapacityInBuffer;

    double maxIntegral = maxi / ki;
    errorIntegral = std::clamp(errorIntegral + errorMeasure * dt, -maxIntegral, maxIntegral);

    double proportionalAdjustment = std::clamp(kp * errorMeasure, -maxp, maxp);
    double integralAdjustment = std::clamp(ki * errorIntegral, -maxi, maxi);

    double finalAdjustment = proportionalAdjustment + integralAdjustment;

    LOGD("Audio speed adjustments (p: %f) (i: %f)", proportionalAdjustment, integralAdjustment);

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

void Audio::onErrorAfterClose(oboe::AudioStream* oldStream, oboe::Result result) {
    AudioStreamErrorCallback::onErrorAfterClose(oldStream, result);
    LOGI("Stream error in oboe::onErrorAfterClose %s", oboe::convertToText(result));

    if (result != oboe::Result::ErrorDisconnected) {
        return;
    }

    std::lock_guard<std::mutex> lock(controlMutex);
    initializeStreamLocked();
    if (streamActive.load(std::memory_order_acquire)) {
        startLocked();
    }
}

} //namespace libretrodroid
