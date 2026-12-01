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

#include <algorithm>
#include <cmath>
#include "fpssync.h"
#include "log.h"

namespace libretrodroid {

unsigned FPSSync::advanceFrames() {
    auto now = std::chrono::steady_clock::now();
    if (lastUpdate == MIN_TIME) {
        start();
        lastUpdate = now;
        emaFramePeriod = frameDuration;
        return 1;
    }

    double elapsed = std::chrono::duration<double>(now - lastUpdate).count();
    lastUpdate = now;

    if (useVSync) {
        if (elapsed > 0.001 && elapsed < frameDuration * 2.5) {
            emaFramePeriod = emaFramePeriod * 0.85 + elapsed * 0.15;
        }
        if (emaFramePeriod >= frameDuration * 0.84) {
            return 1;
        }
        useVSync = false;
        timingChanged = true;
        accumulatedSeconds = std::min(std::max(0.0, elapsed), frameDuration * 2.0);
        unsigned frames = static_cast<unsigned>(std::floor(accumulatedSeconds / frameDuration));
        accumulatedSeconds -= static_cast<double>(frames) * frameDuration;
        return frames;
    }

    accumulatedSeconds = std::min(accumulatedSeconds + std::max(0.0, elapsed), frameDuration * 2.0);

    unsigned frames = static_cast<unsigned>(std::floor(accumulatedSeconds / frameDuration));
    accumulatedSeconds -= static_cast<double>(frames) * frameDuration;
    return frames;
}

FPSSync::FPSSync(double contentRefreshRate, double screenRefreshRate) {
    this->contentRefreshRate = contentRefreshRate > 0.0 ? contentRefreshRate : 60.0;
    this->screenRefreshRate = screenRefreshRate > 0.0 ? screenRefreshRate : 60.0;
    this->useVSync = std::abs(this->contentRefreshRate - this->screenRefreshRate) < FPS_TOLERANCE;
    this->frameDuration = 1.0 / this->contentRefreshRate;
    reset();
}

void FPSSync::start() {
    LOGI("Starting game with fps %f on a screen with refresh rate %f. Using vsync: %d", contentRefreshRate, screenRefreshRate, useVSync);
    lastUpdate = std::chrono::steady_clock::now();
    accumulatedSeconds = 0.0;
}

void FPSSync::reset() {
    lastUpdate = MIN_TIME;
    accumulatedSeconds = 0.0;
    emaFramePeriod = frameDuration;
    timingChanged = false;
}

bool FPSSync::consumeTimingChanged() {
    bool changed = timingChanged;
    timingChanged = false;
    return changed;
}

double FPSSync::getTimeStretchFactor() {
    // Under VSync the core runs at screenRefreshRate instead of contentRefreshRate,
    // so audio samples arrive scaled by screenRefreshRate / contentRefreshRate.
    return useVSync ? screenRefreshRate / contentRefreshRate : 1.0;
}

void FPSSync::wait() {
}

} //namespace libretrodroid
