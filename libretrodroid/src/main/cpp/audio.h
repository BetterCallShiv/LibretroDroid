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

#ifndef LIBRETRODROID_AUDIO_H
#define LIBRETRODROID_AUDIO_H

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <oboe/Oboe.h>
#include <oboe/FifoBuffer.h>

#include "resamplers/sincresampler.h"

namespace libretrodroid {

class Audio: public oboe::AudioStreamDataCallback, oboe::AudioStreamErrorCallback {
private:
    struct AudioLatencySettings {
        unsigned bufferSizeInVideoFrames;
        bool useLowLatencyStream;
    };

    const AudioLatencySettings DEFAULT_LATENCY_SETTINGS { 12, false };
    const AudioLatencySettings LOW_LATENCY_SETTINGS { 6, true };

public:
    Audio(double sampleRate, double refreshRate, bool preferLowLatencyAudio);
    ~Audio() override = default;

    void start();
    void stop();
    void updateTiming(double newSampleRate, double newRefreshRate);

    oboe::DataCallbackResult onAudioReady(
        oboe::AudioStream *oboeStream,
        void *audioData,
        int32_t numFrames
    ) override;

    void onErrorAfterClose(oboe::AudioStream *oldStream, oboe::Result result) override;

public:
    void write(const int16_t *data, size_t frames);
    void setPlaybackSpeed(const double newPlaybackSpeed);
    void setMuted(bool muted);

private:
    static int32_t roundToEven(int32_t x);
    static void fadeOutputToSilence(int16_t* outputArray, int32_t startFrame, int32_t numFrames, float& lastL, float& lastR);
    double computeDynamicBufferConversionFactor(double dt);
    int32_t computeAudioBufferSize();
    bool initializeStreamLocked();
    void startLocked();
    std::unique_ptr<Audio::AudioLatencySettings> findBestLatencySettings(bool preferLowLatencyAudio);
    double computeMaximumLatency() const;

private:
    const double kp = 0.010;
    const double ki = 0.00003;
    const double maxp = 0.005;
    const double maxi = 0.030;

    std::mutex controlMutex;
    SincResampler resampler;
    std::unique_ptr<oboe::FifoBuffer> fifoBuffer = nullptr;

    oboe::ManagedStream stream = nullptr;
    std::unique_ptr<oboe::LatencyTuner> latencyTuner = nullptr;

    std::atomic<bool> streamActive { false };
    double inputSampleRate = 48000.0;
    double contentRefreshRate = 60.0;

    std::atomic<double> baseConversionFactor { 1.0 };
    std::atomic<double> playbackSpeed { 1.0 };
    std::atomic<bool> prebuffering { true };
    std::atomic<bool> resetPending { true };
    std::atomic<bool> muted { false };

    static constexpr int64_t CALLBACK_STALL_THRESHOLD_NS = 500000000LL;
    static constexpr int32_t MAX_UNDERRUN_CALLBACKS_BEFORE_REBUFFER = 4;

    double errorIntegral = 0.0;
    float lastOutputL = 0.0f;
    float lastOutputR = 0.0f;
    int32_t consecutiveUnderruns = 0;
    std::atomic<int64_t> lastCallbackTimeNs { 0 };

    std::unique_ptr<AudioLatencySettings> audioLatencySettings;
};

} // namespace libretrodroid

#endif //LIBRETRODROID_AUDIO_H
