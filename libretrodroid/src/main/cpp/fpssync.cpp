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

unsigned FPSSync::stepAccumulated(double elapsed) {
    accumulatedSeconds = std::min(accumulatedSeconds + std::max(0.0, elapsed), frameDuration * 2.0);
    unsigned frames = static_cast<unsigned>(std::floor(accumulatedSeconds / frameDuration));
    accumulatedSeconds -= static_cast<double>(frames) * frameDuration;
    return frames;
}

unsigned FPSSync::advanceFrames() {
    auto now = std::chrono::steady_clock::now();
    if (lastUpdate == MIN_TIME) {
        start();
        lastUpdate = now;
        emaFramePeriod = frameDuration;
        fastVSyncFrames = 0;
        return 1;
    }

    double elapsed = std::chrono::duration<double>(now - lastUpdate).count();
    lastUpdate = now;

    if (warmupFramesRemaining > 0) {
        warmupFramesRemaining--;
        emaFramePeriod = frameDuration;
        fastVSyncFrames = 0;
        if (useVSync) {
            return 1;
        }
        return stepAccumulated(elapsed);
    }

    if (elapsed > 0.001 && elapsed < frameDuration * 2.5) {
        emaFramePeriod = emaFramePeriod * 0.85 + elapsed * 0.15;
    }

    if (useVSync) {
        if (emaFramePeriod < frameDuration * 0.84 && elapsed < frameDuration * 0.88) {
            if (++fastVSyncFrames >= 12) {
                useVSync = false;
                fastVSyncFrames = 0;
                recoveryStableFrames = 0;
                timingChanged = true;
                accumulatedSeconds = 0.0;
                return stepAccumulated(elapsed);
            }
        } else {
            fastVSyncFrames = 0;
        }

        if (elapsed >= frameDuration * 1.65 && emaFramePeriod < frameDuration * 1.35) {
            return std::min(2u, static_cast<unsigned>(std::floor((elapsed + frameDuration * 0.25) / frameDuration)));
        }
        return 1;
    }

    // Recover VSync pacing only after sustained stability near content rate to avoid hysteresis bounce.
    if (matchesScreenRefreshRate && emaFramePeriod >= frameDuration * 0.94) {
        if (++recoveryStableFrames >= 30) {
            useVSync = true;
            fastVSyncFrames = 0;
            recoveryStableFrames = 0;
            timingChanged = true;
            accumulatedSeconds = 0.0;
            return 1;
        }
    } else {
        recoveryStableFrames = 0;
    }

    if (emaFramePeriod >= frameDuration * 1.35 && elapsed >= frameDuration * 1.35) {
        accumulatedSeconds = 0.0;
        return 1;
    }

    return stepAccumulated(elapsed);
}

double FPSSync::secondsUntilNextFrame() const {
    if (useVSync || lastUpdate == MIN_TIME) {
        return 0.0;
    }
    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - lastUpdate).count();
    return std::min(frameDuration, std::max(0.0, frameDuration - accumulatedSeconds - elapsed));
}

FPSSync::FPSSync(double contentRefreshRate, double screenRefreshRate) {
    this->contentRefreshRate = (std::isfinite(contentRefreshRate) && contentRefreshRate > 0.0) ? contentRefreshRate : 60.0;
    this->screenRefreshRate = (std::isfinite(screenRefreshRate) && screenRefreshRate > 0.0) ? screenRefreshRate : 60.0;
    this->matchesScreenRefreshRate = std::abs(this->contentRefreshRate - this->screenRefreshRate) < FPS_TOLERANCE;
    this->useVSync = this->matchesScreenRefreshRate;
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
    warmupFramesRemaining = 10;
    fastVSyncFrames = 0;
    recoveryStableFrames = 0;
    if (useVSync != matchesScreenRefreshRate) {
        useVSync = matchesScreenRefreshRate;
        timingChanged = true;
    } else {
        timingChanged = false;
    }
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
