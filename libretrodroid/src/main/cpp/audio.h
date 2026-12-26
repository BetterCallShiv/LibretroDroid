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

class Audio: public oboe::AudioStreamDataCallback {
private:
    class ErrorCallbackProxy : public oboe::AudioStreamErrorCallback {
    public:
        explicit ErrorCallbackProxy(Audio* owner) : owner(owner) {}

        void detach() {
            std::lock_guard<std::mutex> lock(mutex);
            owner = nullptr;
        }

        void onErrorAfterClose(oboe::AudioStream* oldStream, oboe::Result result) override {
            std::lock_guard<std::mutex> lock(mutex);
            if (owner != nullptr) {
                owner->handleStreamErrorAfterClose(oldStream, result);
            }
        }

    private:
        std::mutex mutex;
        Audio* owner = nullptr;
    };

    struct AudioLatencySettings {
        unsigned bufferSizeInVideoFrames;
        bool useLowLatencyStream;
    };

    const AudioLatencySettings DEFAULT_LATENCY_SETTINGS { 12, false };
    const AudioLatencySettings LOW_LATENCY_SETTINGS { 6, true };

public:
    Audio(double sampleRate, double refreshRate, bool preferLowLatencyAudio);
    ~Audio() override;

    void start();
    void stop();
    void updateTiming(double newSampleRate, double newRefreshRate, bool rebuffer = true);

    oboe::DataCallbackResult onAudioReady(
        oboe::AudioStream *oboeStream,
        void *audioData,
        int32_t numFrames
    ) override;

    void handleStreamErrorAfterClose(oboe::AudioStream *oldStream, oboe::Result result);

public:
    void write(const int16_t *data, size_t frames);
    void setPlaybackSpeed(const double newPlaybackSpeed);
    void setMuted(bool muted);

private:
    static int32_t roundToEven(int32_t x);
    static void fadeOutputToSilence(int16_t* outputArray, int32_t startFrame, int32_t numFrames, float& lastL, float& lastR);
    void applyFadeIn(int16_t* outputArray, int32_t frames);
    void fadeAndTrackUnderrun(int16_t* outputArray, int32_t startFrame, int32_t numFrames);
    void appendRecentOutput(const int16_t* samples, int32_t frames);
    int32_t pullSourceFrames(oboe::FifoBuffer& fifo, double factor, int32_t targetTotalFrames);
    bool generateStretchHop(oboe::FifoBuffer& fifo, double factor, double tempo);
    void resetTimeStretchState();
    void trackFastForwardSpeed(double currentSpeed, double expectedFrames, double dt);
    double computeDynamicBufferConversionFactor(double dt, bool freezeIntegral, int32_t capacity, bool fastForward);
    int32_t computeAudioBufferSize();
    int32_t computeBufferCapacity(double speed) const;
    bool initializeStreamLocked();
    void startLocked();
    std::unique_ptr<Audio::AudioLatencySettings> findBestLatencySettings(bool preferLowLatencyAudio);
    double computeMaximumLatency() const;

private:
    const double kp = 0.010;
    const double ki = 0.0010;
    const double maxp = 0.005;
    const double maxi = 0.030;

    std::mutex controlMutex;
    SincResampler resampler;
    std::unique_ptr<oboe::FifoBuffer> fifoBuffer = nullptr;
    int32_t baseCapacityFrames = 0;

    std::shared_ptr<ErrorCallbackProxy> errorCallback = nullptr;
    std::shared_ptr<oboe::AudioStream> stream = nullptr;
    std::unique_ptr<oboe::LatencyTuner> latencyTuner = nullptr;

    std::atomic<bool> streamActive { false };
    double inputSampleRate = 48000.0;
    double contentRefreshRate = 60.0;

    std::atomic<double> baseConversionFactor { 1.0 };
    std::atomic<double> playbackSpeed { 1.0 };
    std::atomic<bool> prebuffering { true };
    std::atomic<bool> resetPending { true };
    std::atomic<bool> muted { false };
    std::atomic<uint64_t> writtenFramesTotal { 0 };

    static constexpr int64_t CALLBACK_STALL_THRESHOLD_NS = 500000000LL;
    static constexpr int32_t MAX_UNDERRUN_CALLBACKS_BEFORE_REBUFFER = 4;
    static constexpr int32_t MAX_BUFFER_SPEED = 10;
    static constexpr double FAST_FORWARD_KP = 0.025;
    static constexpr double FAST_FORWARD_MAX_P = 0.015;
    static constexpr double FAST_FORWARD_TRACKING_KP = 0.05;
    static constexpr double FAST_FORWARD_TRACKING_MAX_P = 0.04;
    static constexpr double FAST_FORWARD_RATE_WINDOW_SEC = 0.35;
    static constexpr double FAST_FORWARD_EMA_KEEP = 0.85;
    static constexpr double FAST_FORWARD_EMA_UPDATE = 0.15;
    static constexpr double FAST_FORWARD_LOCK_THRESHOLD = 0.995;
    static constexpr double FAST_FORWARD_UNLOCK_THRESHOLD = 0.985;
    static constexpr double FAST_FORWARD_CATCH_UP_THRESHOLD = 0.03;
    static constexpr double FAST_FORWARD_JUMP_THRESHOLD = 0.15;
    static constexpr double FAST_FORWARD_MAX_SLOWDOWN = 0.65;
    static constexpr double FAST_FORWARD_MAX_SPEEDUP = 1.15;
    static constexpr int32_t FADE_IN_FRAMES = 128;
    static constexpr int32_t STRETCH_SEQ_FRAMES = 640;
    static constexpr int32_t STRETCH_OVERLAP_FRAMES = 192;
    static constexpr int32_t STRETCH_HOP_OUT = STRETCH_SEQ_FRAMES - STRETCH_OVERLAP_FRAMES;
    static constexpr int32_t STRETCH_MIN_HOP = 192;
    static constexpr int32_t STRETCH_SEEK_HALF = 128;
    static constexpr int32_t STRETCH_SRC_CAPACITY = 8192;
    static constexpr int32_t STRETCH_OUT_CAPACITY = 2048;

    double errorIntegral = 0.0;
    float lastOutputL = 0.0f;
    float lastOutputR = 0.0f;
    bool needsFadeIn = false;
    int32_t consecutiveUnderruns = 0;
    double lastCallbackSpeed = 1.0;
    double effectiveFastForwardSpeed = 1.0;
    double smoothedFastForwardSpeed = 1.0;
    double recentFastForwardSpeed = 1.0;
    uint64_t lastObservedWrittenFrames = 0;
    uint64_t rateWindowInFrames = 0;
    double rateWindowExpected1x = 0.0;
    double rateWindowDt = 0.0;
    std::atomic<int64_t> lastCallbackTimeNs { 0 };
    std::atomic<bool> shuttingDown { false };

    std::array<int16_t, STRETCH_SRC_CAPACITY * 2> stretchSrcBuf {};
    int32_t stretchSrcCount = 0;
    std::array<int16_t, STRETCH_OVERLAP_FRAMES * 2> stretchPrevTail {};
    std::array<int16_t, STRETCH_OUT_CAPACITY * 2> stretchOutBuf {};
    int32_t stretchOutReadPos = 0;
    int32_t stretchOutCount = 0;
    bool stretchActive = false;

    std::unique_ptr<AudioLatencySettings> audioLatencySettings;
};

} // namespace libretrodroid

#endif //LIBRETRODROID_AUDIO_H
