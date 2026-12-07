/*
 *     Copyright (C) 2025  Filippo Scognamiglio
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

#ifndef LIBRETRODROID_VIDEOLAYOUT_H
#define LIBRETRODROID_VIDEOLAYOUT_H

#include <array>

#include "utils/rect.h"

#define V_ALIGN_CENTER  0
#define V_ALIGN_TOP     1
#define V_ALIGN_BOTTOM  2

#define ASPECT_RATIO_ORIGINAL 0
#define ASPECT_RATIO_STRETCH  1
#define ASPECT_RATIO_4_3      2
#define ASPECT_RATIO_16_9     3

namespace libretrodroid {

class VideoLayout {
public:
    VideoLayout(
        bool bottomLeftOrigin,
        float rotation,
        Rect viewportRect,
        unsigned int viewportAlignment,
        unsigned int aspectRatioMode = ASPECT_RATIO_ORIGINAL,
        std::array<float, 4> overscanCrop = { 0.0F, 0.0F, 0.0F, 0.0F }
    );

    void updateAspectRatio(float aspectRatio);

    void updateAspectRatioMode(unsigned int aspectRatioMode);

    void updateOverscanCrop(float left, float top, float right, float bottom);

    void updateScreenSize(unsigned screenWidth, unsigned screenHeight);

    void updateViewportSize(Rect viewportRect);

    void updateViewportAlignment(unsigned int viewportAlignment);

    void updateRotation(float rotation);

    std::array<float, 12>& getForegroundVertices() { return foregroundVertices; }
    std::array<float, 12>& getBackgroundVertices() { return backgroundVertices; }
    std::array<float, 12>& getFramebufferVertices() { return framebufferVertices; }
    std::array<float, 12>& getTextureCoordinates() { return textureCoordinates; }
    std::array<float, 12>& getFullTextureCoordinates() { return fullTextureCoordinates; }
    std::array<float, 4>& getRelativeForegroundBounds() { return relativeForegroundBounds; }

    float getDisplayAspectRatio() const;
    std::array<float, 4> getRenderedViewportBounds() const;

    bool hasOverscanCrop() const {
        return cropLeft > 0.0F || cropTop > 0.0F || cropRight > 0.0F || cropBottom > 0.0F;
    }

    float getActiveWidthFraction() const {
        return cropLeft + cropRight < 0.95F ? (1.0F - cropLeft - cropRight) : 0.05F;
    }

    float getActiveHeightFraction() const {
        return cropTop + cropBottom < 0.95F ? (1.0F - cropTop - cropBottom) : 0.05F;
    }

    int getScreenWidth() { return screenWidth; }

    int getScreenHeight() { return screenHeight; }

    std::pair<float, float> getRelativePosition(float touchX, float touchY);

private:
    void updateBuffers();

    void updateTextureCoordinates();

    float getCroppedContentAspect() const;

    void updateForegroundVertices();

    void updateBackgroundVertices();

    void updateRelativeForegroundBounds();

private:
    std::array<float, 12> foregroundVertices = {
        -1.0F,
        -1.0F,

        -1.0F,
        +1.0F,

        +1.0F,
        -1.0F,

        +1.0F,
        -1.0F,

        -1.0F,
        +1.0F,

        +1.0F,
        +1.0F,
    };

    std::array<float, 12> textureCoordinates {
        0.0F,
        0.0F,

        0.0F,
        1.0F,

        1.0F,
        0.0F,

        1.0F,
        0.0F,

        0.0F,
        1.0F,

        1.0F,
        1.0F,
    };

    std::array<float, 12> fullTextureCoordinates {
        0.0F,
        0.0F,

        0.0F,
        1.0F,

        1.0F,
        0.0F,

        1.0F,
        0.0F,

        0.0F,
        1.0F,

        1.0F,
        1.0F,
    };

    std::array<float, 12> backgroundVertices = {
        -1.0F,
        -1.0F,

        -1.0F,
        +1.0F,

        +1.0F,
        -1.0F,

        +1.0F,
        -1.0F,

        -1.0F,
        +1.0F,

        +1.0F,
        +1.0F,
    };

    std::array<float, 12> framebufferVertices = {
        -1.0F,
        -1.0F,

        -1.0F,
        +1.0F,

        +1.0F,
        -1.0F,

        +1.0F,
        -1.0F,

        -1.0F,
        +1.0F,

        +1.0F,
        +1.0F,
    };

    std::array<float, 4> relativeForegroundBounds = {
        +0.0F,
        +0.0F,
        +1.0F,
        +1.0F,
    };

    bool bottomLeftOrigin = false;
    float rotation = 0.0F;
    float aspectRatio = 1;
    Rect viewportRect = Rect(0.0F, 0.0F, 1.0F, 1.0F);

    unsigned screenWidth = 0;
    unsigned screenHeight = 0;

    unsigned viewportAlignment = V_ALIGN_CENTER;
    unsigned aspectRatioMode = ASPECT_RATIO_ORIGINAL;
    float cropLeft = 0.0F;
    float cropTop = 0.0F;
    float cropRight = 0.0F;
    float cropBottom = 0.0F;
};

} // namespace libretrodroid

#endif //LIBRETRODROID_VIDEOLAYOUT_H
