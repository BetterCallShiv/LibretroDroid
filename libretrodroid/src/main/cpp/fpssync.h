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

#ifndef LIBRETRODROID_FPSSYNC_H
#define LIBRETRODROID_FPSSYNC_H

#include <chrono>

namespace libretrodroid {

typedef std::chrono::steady_clock::time_point TimePoint;

class FPSSync {
public:
    FPSSync(double contentRefreshRate, double screenRefreshRate);
    ~FPSSync() = default;

    void reset();
    unsigned advanceFrames();
    double secondsUntilNextFrame() const;
    void wait();
    double getTimeStretchFactor();
    bool consumeTimingChanged();
    bool isUsingVSync() const { return useVSync; }

private:
    double screenRefreshRate;
    double contentRefreshRate;
    bool matchesScreenRefreshRate = false;
    bool useVSync;
    bool timingChanged = false;
    unsigned warmupFramesRemaining = 0;
    unsigned fastVSyncFrames = 0;
    unsigned recoveryStableFrames = 0;
    const double FPS_TOLERANCE = 1.5;

    const TimePoint MIN_TIME = TimePoint::min();
    void start();
    unsigned stepAccumulated(double elapsed);

    TimePoint lastUpdate = MIN_TIME;
    double frameDuration = 1.0 / 60.0;
    double accumulatedSeconds = 0.0;
    double emaFramePeriod = 1.0 / 60.0;
};

}

#endif //LIBRETRODROID_FPSSYNC_H
