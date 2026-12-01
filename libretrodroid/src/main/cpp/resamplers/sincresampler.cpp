/*
 *     Copyright (C) 2020  Filippo Scognamiglio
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

#include <algorithm>
#include <cmath>

#include "sincresampler.h"

namespace libretrodroid {

SincResampler::SincResampler(const int taps)
    : halfTaps(std::clamp(taps / 2, 1, HALF_TAPS)) {
    rebuildSincTable(0.95);
    reset();
}

void SincResampler::reset() {
    historyRing.fill(0.0f);
    writeCursor = 0;
    fractionalPhase = 0.0;
    primed = false;
}

bool SincResampler::resampleFromFifo(
    oboe::FifoBuffer& fifo,
    int16_t* sink,
    int32_t sinkFrames,
    double phaseStep,
    int32_t& outUnderrunAtFrame
) {
    outUnderrunAtFrame = sinkFrames;
    if (sinkFrames <= 0 || phaseStep <= 0.0) {
        return true;
    }

    double downsampleRatio = std::max(1.0, phaseStep);
    double targetCutoff = std::clamp(0.95 / downsampleRatio, 0.1, 0.95);
    if (std::abs(targetCutoff - activeCutoff) > 0.02) {
        rebuildSincTable(targetCutoff);
    }

    if (!primed) {
        if (static_cast<int32_t>(fifo.getFullFramesAvailable()) < PRIME_FRAMES) {
            outUnderrunAtFrame = 0;
            return false;
        }
        int16_t primeBuf[PRIME_FRAMES * 2];
        int32_t readCount = fifo.read(primeBuf, PRIME_FRAMES);
        for (int32_t p = 0; p < readCount; ++p) {
            pushInputFrame(&primeBuf[p * 2]);
        }
        if (readCount < PRIME_FRAMES) {
            outUnderrunAtFrame = 0;
            return false;
        }
        fractionalPhase = 0.0;
        primed = true;
    }

    for (int32_t i = 0; i < sinkFrames; ++i) {
        while (fractionalPhase >= 1.0) {
            int16_t nextStereoFrame[2];
            if (fifo.read(nextStereoFrame, 1) < 1) {
                outUnderrunAtFrame = i;
                return false;
            }
            pushInputFrame(nextStereoFrame);
            fractionalPhase -= 1.0;
        }
        interpolateOutput(fractionalPhase, &sink[i * 2]);
        fractionalPhase += phaseStep;
    }

    return true;
}

void SincResampler::resample(const int16_t *source, int32_t inputFrames, int16_t *sink, int32_t sinkFrames) {
    if (sinkFrames <= 0) {
        return;
    }
    if (inputFrames <= 0 || source == nullptr) {
        std::fill_n(sink, sinkFrames * 2, 0);
        return;
    }

    double phaseStep = static_cast<double>(inputFrames) / static_cast<double>(sinkFrames);
    double downsampleRatio = std::max(1.0, phaseStep);
    double targetCutoff = std::clamp(0.95 / downsampleRatio, 0.1, 0.95);
    if (std::abs(targetCutoff - activeCutoff) > 0.02) {
        rebuildSincTable(targetCutoff);
    }

    for (int32_t i = 0; i < sinkFrames; ++i) {
        double srcPos = i * phaseStep;
        int32_t centerIdx = static_cast<int32_t>(std::floor(srcPos));
        double mu = srcPos - centerIdx;
        int32_t row = std::clamp(static_cast<int32_t>(mu * PHASE_STEPS), 0, PHASE_STEPS - 1);
        const auto& weights = sincTable[row];

        float accL = 0.0f;
        float accR = 0.0f;
        for (int32_t j = 0; j < MAX_TAPS; ++j) {
            int32_t sampleIdx = std::clamp(centerIdx - (HALF_TAPS - 1) + j, 0, inputFrames - 1);
            float w = weights[j];
            accL += source[sampleIdx * 2] * w;
            accR += source[sampleIdx * 2 + 1] * w;
        }
        sink[i * 2] = static_cast<int16_t>(std::clamp(std::lroundf(accL), -32768L, 32767L));
        sink[i * 2 + 1] = static_cast<int16_t>(std::clamp(std::lroundf(accR), -32768L, 32767L));
    }
}

void SincResampler::pushInputFrame(const int16_t* stereoFrame) {
    const int32_t idxA = writeCursor * 2;
    const int32_t idxB = (writeCursor + MAX_TAPS) * 2;
    const float l = static_cast<float>(stereoFrame[0]);
    const float r = static_cast<float>(stereoFrame[1]);
    historyRing[idxA] = l;
    historyRing[idxA + 1] = r;
    historyRing[idxB] = l;
    historyRing[idxB + 1] = r;
    writeCursor = (writeCursor + 1) % MAX_TAPS;
}

void SincResampler::interpolateOutput(double mu, int16_t* outStereoFrame) const {
    const int32_t row = std::clamp(static_cast<int32_t>(mu * PHASE_STEPS), 0, PHASE_STEPS - 1);
    const auto& weights = sincTable[row];
    const float* ring = &historyRing[writeCursor * 2];

    float accL = 0.0f;
    float accR = 0.0f;
    for (int32_t j = 0; j < MAX_TAPS; ++j) {
        const float w = weights[j];
        accL += ring[j * 2] * w;
        accR += ring[j * 2 + 1] * w;
    }

    outStereoFrame[0] = static_cast<int16_t>(std::clamp(std::lroundf(accL), -32768L, 32767L));
    outStereoFrame[1] = static_cast<int16_t>(std::clamp(std::lroundf(accR), -32768L, 32767L));
}

void SincResampler::rebuildSincTable(double cutoff) {
    activeCutoff = cutoff;
    const double i0Zero = besselI0(KAISER_BETA);

    for (int32_t row = 0; row < PHASE_STEPS; ++row) {
        const double p = static_cast<double>(row) / static_cast<double>(PHASE_STEPS);
        double rowSum = 0.0;
        std::array<double, MAX_TAPS> tempWeights {};

        for (int32_t j = 0; j < MAX_TAPS; ++j) {
            const double delta = static_cast<double>(HALF_TAPS - 1) + p - static_cast<double>(j);
            const double windowPos = delta / static_cast<double>(HALF_TAPS);
            double window = 0.0;
            if (std::abs(windowPos) <= 1.0) {
                window = besselI0(KAISER_BETA * std::sqrt(std::max(0.0, 1.0 - windowPos * windowPos))) / i0Zero;
            }
            const double weight = cutoff * sinc(static_cast<float>(delta * cutoff)) * window;
            tempWeights[j] = weight;
            rowSum += weight;
        }

        const double invSum = rowSum != 0.0 ? (1.0 / rowSum) : 1.0;
        for (int32_t j = 0; j < MAX_TAPS; ++j) {
            sincTable[row][j] = static_cast<float>(tempWeights[j] * invSum);
        }
    }
}

float SincResampler::sinc(float x) {
    if (std::abs(x) < 1.0e-7f) {
        return 1.0f;
    }
    return std::sinf(x * PI_F) / (x * PI_F);
}

double SincResampler::besselI0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double halfXSq = 0.25 * x * x;
    for (int k = 1; k < 25; ++k) {
        term *= halfXSq / (k * k);
        sum += term;
        if (term < 1e-12 * sum) {
            break;
        }
    }
    return sum;
}

} //namespace libretrodroid
