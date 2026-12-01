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

#ifndef LIBRETRODROID_SINCRESAMPLER_H
#define LIBRETRODROID_SINCRESAMPLER_H

#include <array>
#include <cstdint>
#include <oboe/FifoBuffer.h>

#include "resampler.h"

namespace libretrodroid {

class SincResampler : public Resampler {
public:
    explicit SincResampler(int taps = MAX_TAPS);
    ~SincResampler() override = default;

    void resample(const int16_t *source, int32_t inputFrames, int16_t *sink, int32_t sinkFrames) override;

    bool resampleFromFifo(
        oboe::FifoBuffer& fifo,
        int16_t* sink,
        int32_t sinkFrames,
        double phaseStep,
        int32_t& outUnderrunAtFrame
    );

    void reset();

private:
    static float sinc(float x);
    static double besselI0(double x);
    void rebuildSincTable(double cutoff);
    void pushInputFrame(const int16_t* stereoFrame);
    void interpolateOutput(double mu, int16_t* outStereoFrame) const;

private:
    static constexpr float PI_F = 3.14159265358979f;
    static constexpr int32_t MAX_TAPS = 16;
    static constexpr int32_t HALF_TAPS = MAX_TAPS / 2;
    static constexpr int32_t PRIME_FRAMES = HALF_TAPS + 1;
    static constexpr int32_t PHASE_STEPS = 256;
    static constexpr double KAISER_BETA = 6.0;

    int32_t halfTaps;
    std::array<float, MAX_TAPS * 4> historyRing {};
    std::array<std::array<float, MAX_TAPS>, PHASE_STEPS> sincTable {};
    int32_t writeCursor = 0;
    double fractionalPhase = 0.0;
    bool primed = false;
    double activeCutoff = -1.0;
};

} //namespace libretrodroid

#endif //LIBRETRODROID_SINCRESAMPLER_H
