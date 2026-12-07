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

#include <algorithm>
#include <cmath>

#include "videolayout.h"
#include "log.h"

namespace libretrodroid {

VideoLayout::VideoLayout(
    bool bottomLeftOrigin,
    float rotation,
    Rect viewportRect,
    unsigned int viewportAlignment,
    unsigned int aspectRatioMode,
    std::array<float, 4> overscanCrop
) :
    bottomLeftOrigin(bottomLeftOrigin),
    rotation(rotation),
    viewportRect(viewportRect),
    viewportAlignment(viewportAlignment),
    aspectRatioMode(aspectRatioMode),
    cropLeft(std::clamp(overscanCrop[0], 0.0F, 0.45F)),
    cropTop(std::clamp(overscanCrop[1], 0.0F, 0.45F)),
    cropRight(std::clamp(overscanCrop[2], 0.0F, 0.45F)),
    cropBottom(std::clamp(overscanCrop[3], 0.0F, 0.45F))
{
    updateBuffers();
}

void VideoLayout::updateBuffers() {
    updateTextureCoordinates();
    updateForegroundVertices();
    updateBackgroundVertices();
    updateRelativeForegroundBounds();
}

void VideoLayout::updateTextureCoordinates() {
    float u0 = cropLeft;
    float u1 = 1.0F - cropRight;
    float v0 = bottomLeftOrigin ? cropBottom : cropTop;
    float v1 = bottomLeftOrigin ? (1.0F - cropTop) : (1.0F - cropBottom);

    textureCoordinates = {
        u0, v0,
        u0, v1,
        u1, v0,
        u1, v0,
        u0, v1,
        u1, v1,
    };
}

float VideoLayout::getCroppedContentAspect() const {
    float baseAspect = aspectRatio > 0.0F ? aspectRatio : 1.0F;
    float activeW = std::max(0.05F, 1.0F - cropLeft - cropRight);
    float activeH = std::max(0.05F, 1.0F - cropTop - cropBottom);
    return baseAspect * (activeW / activeH);
}

void VideoLayout::updateForegroundVertices() {
    float cosTheta = cos(-rotation);
    float sinTheta = sin(-rotation);

    LOGD(
        "Computing foreground vertices from screen (%d x %d), aspect ratio (%f) with rotation (%f radians)",
        screenWidth,
        screenHeight,
        aspectRatio,
        rotation
    );

    float screenW = screenWidth * viewportRect.getWidth();
    float screenH = screenHeight * viewportRect.getHeight();
    float screenAspect = screenW / screenH;

    float scaleX = viewportRect.getWidth();
    float scaleY = viewportRect.getHeight();
    if (aspectRatioMode != ASPECT_RATIO_STRETCH) {
        float contentAspect = getCroppedContentAspect();
        if (aspectRatioMode == ASPECT_RATIO_4_3) {
            contentAspect = 4.0F / 3.0F;
        } else if (aspectRatioMode == ASPECT_RATIO_16_9) {
            contentAspect = 16.0F / 9.0F;
        }
        if (contentAspect > screenAspect) {
            scaleY *= screenAspect / contentAspect;
        } else {
            scaleX *= contentAspect / screenAspect;
        }
    }

    float viewportXOffset = (viewportRect.getX() * 2.0f) - (1.0F - viewportRect.getWidth());
    float viewportYOffset = (viewportRect.getY() * 2.0f) - (1.0F - viewportRect.getHeight());

    float emptyVerticalSpace = viewportRect.getHeight() - scaleY;
    switch (viewportAlignment) {
        case V_ALIGN_TOP:
            viewportYOffset -= emptyVerticalSpace;
            break;
        case V_ALIGN_BOTTOM:
            viewportYOffset += emptyVerticalSpace;
            break;
        case V_ALIGN_CENTER:
            // do nothing
            break;
    }

    float factorX = scaleX / (scaleX * fabs(cosTheta) + scaleY * fabs(sinTheta));
    float factorY = scaleY / (scaleX * fabs(sinTheta) + scaleY * fabs(cosTheta));

    float uv[4][2] = {
        { -1.0F, bottomLeftOrigin ? -1.0F : +1.0F },
        { -1.0F, bottomLeftOrigin ? +1.0F : -1.0F },
        { +1.0F, bottomLeftOrigin ? -1.0F : +1.0F },
        { +1.0F, bottomLeftOrigin ? +1.0F : -1.0F }
    };

    float rotatedQuad[4][2];
    for (int i = 0; i < 4; i++) {
        float u = uv[i][0];
        float v = uv[i][1];

        float origX = u * scaleX;
        float origY = v * scaleY;

        float rawX = origX * cosTheta - origY * sinTheta;
        float rawY = origX * sinTheta + origY * cosTheta;

        float finalX = rawX * factorX + viewportXOffset;
        float finalY = rawY * factorY - viewportYOffset;

        rotatedQuad[i][0] = finalX;
        rotatedQuad[i][1] = finalY;
    }

    foregroundVertices[0] = rotatedQuad[0][0];
    foregroundVertices[1] = rotatedQuad[0][1];

    foregroundVertices[2] = rotatedQuad[1][0];
    foregroundVertices[3] = rotatedQuad[1][1];

    foregroundVertices[4] = rotatedQuad[2][0];
    foregroundVertices[5] = rotatedQuad[2][1];

    foregroundVertices[6] = rotatedQuad[2][0];
    foregroundVertices[7] = rotatedQuad[2][1];

    foregroundVertices[8] = rotatedQuad[1][0];
    foregroundVertices[9] = rotatedQuad[1][1];

    foregroundVertices[10] = rotatedQuad[3][0];
    foregroundVertices[11] = rotatedQuad[3][1];
}

void VideoLayout::updateBackgroundVertices() {
    float cosTheta = cos(-rotation);
    float sinTheta = sin(-rotation);

    float uv[4][2] = {
        { -1.0F, bottomLeftOrigin ? -1.0F : +1.0F },
        { -1.0F, bottomLeftOrigin ? +1.0F : -1.0F },
        { +1.0F, bottomLeftOrigin ? -1.0F : +1.0F },
        { +1.0F, bottomLeftOrigin ? +1.0F : -1.0F }
    };

    float rotatedQuad[4][2];
    for (int i = 0; i < 4; i++) {
        float u = uv[i][0];
        float v = uv[i][1];

        rotatedQuad[i][0] = u * cosTheta - v * sinTheta;
        rotatedQuad[i][1] = u * sinTheta + v * cosTheta;
    }

    backgroundVertices[0] = rotatedQuad[0][0];
    backgroundVertices[1] = rotatedQuad[0][1];

    backgroundVertices[2] = rotatedQuad[1][0];
    backgroundVertices[3] = rotatedQuad[1][1];

    backgroundVertices[4] = rotatedQuad[2][0];
    backgroundVertices[5] = rotatedQuad[2][1];

    backgroundVertices[6] = rotatedQuad[2][0];
    backgroundVertices[7] = rotatedQuad[2][1];

    backgroundVertices[8] = rotatedQuad[1][0];
    backgroundVertices[9] = rotatedQuad[1][1];

    backgroundVertices[10] = rotatedQuad[3][0];
    backgroundVertices[11] = rotatedQuad[3][1];
}

void libretrodroid::VideoLayout::updateAspectRatio(float aspectRatio) {
    LOGD("Updated aspect ratio to : %f", aspectRatio);

    this->aspectRatio = aspectRatio;
    updateBuffers();
}

void VideoLayout::updateAspectRatioMode(unsigned int aspectRatioMode) {
    LOGD("Updated aspect ratio mode to : %d", aspectRatioMode);

    this->aspectRatioMode = aspectRatioMode;
    updateBuffers();
}

void VideoLayout::updateOverscanCrop(float left, float top, float right, float bottom) {
    float clampedLeft = std::clamp(left, 0.0F, 0.45F);
    float clampedRight = std::clamp(right, 0.0F, 0.45F);
    float clampedTop = std::clamp(top, 0.0F, 0.45F);
    float clampedBottom = std::clamp(bottom, 0.0F, 0.45F);

    if (clampedLeft + clampedRight > 0.90F) {
        float scale = 0.90F / (clampedLeft + clampedRight);
        clampedLeft *= scale;
        clampedRight *= scale;
    }
    if (clampedTop + clampedBottom > 0.90F) {
        float scale = 0.90F / (clampedTop + clampedBottom);
        clampedTop *= scale;
        clampedBottom *= scale;
    }

    this->cropLeft = clampedLeft;
    this->cropTop = clampedTop;
    this->cropRight = clampedRight;
    this->cropBottom = clampedBottom;
    updateBuffers();
}

void libretrodroid::VideoLayout::updateScreenSize(unsigned int width,unsigned int height) {
    LOGD("Updating screen size: %d x %d", screenWidth, screenHeight);

    this->screenWidth = width;
    this->screenHeight = height;
    updateBuffers();
}

void libretrodroid::VideoLayout::updateViewportSize(Rect viewport) {
    LOGD(
        "Updating viewport size: (%f, %f, %f, %f)",
        viewport.getX(),
        viewport.getY(),
        viewport.getWidth(),
        viewport.getHeight()
    );

    this->viewportRect = viewport;
    updateBuffers();
}

void VideoLayout::updateViewportAlignment(unsigned int viewportAlignment) {
    LOGD("Updated viewport alignment to : %d", viewportAlignment);

    this->viewportAlignment = viewportAlignment;
    updateBuffers();
}

void VideoLayout::updateRotation(float rotation) {
    LOGD("Updated rotation to : %f", rotation);

    this->rotation = rotation;
    updateBuffers();
}

std::pair<float, float> VideoLayout::getRelativePosition(float touchX, float touchY) {
    float xMin = std::numeric_limits<float>::max();
    float xMax = std::numeric_limits<float>::lowest();
    float yMin = std::numeric_limits<float>::max();
    float yMax = std::numeric_limits<float>::lowest();

    for (size_t i = 0; i < foregroundVertices.size(); i += 2) {
        float x = foregroundVertices[i];
        float y = foregroundVertices[i + 1];
        xMin = std::min(xMin, x);
        xMax = std::max(xMax, x);
        yMin = std::min(yMin, -y);
        yMax = std::max(yMax, -y);
    }

    if (touchX < xMin || touchX > xMax || touchY < yMin || touchY > yMax) {
        return {-10.0f, -10.0f};
    }

    float relativeX = cropLeft + ((touchX - xMin) / (xMax - xMin)) * (1.0F - cropLeft - cropRight);
    float relativeY = cropTop + ((touchY - yMin) / (yMax - yMin)) * (1.0F - cropTop - cropBottom);

    LOGD("Computed relative touch position: %.2f, %.2f", relativeX, relativeY);

    return {relativeX, relativeY};
}

void VideoLayout::updateRelativeForegroundBounds() {
    float xMin = std::numeric_limits<float>::max();
    float xMax = std::numeric_limits<float>::lowest();
    float yMin = std::numeric_limits<float>::max();
    float yMax = std::numeric_limits<float>::lowest();

    for (size_t i = 2; i < foregroundVertices.size(); i += 2) {
        xMin = std::min(xMin, foregroundVertices[i]);
        xMax = std::max(xMax, foregroundVertices[i]);
        yMin = std::min(yMin, (bottomLeftOrigin ? 1.0F : -1.0F) * foregroundVertices[i + 1]);
        yMax = std::max(yMax, (bottomLeftOrigin ? 1.0F : -1.0F) * foregroundVertices[i + 1]);
    }

    relativeForegroundBounds[0] = (xMin + 1.0F) / 2.0F;
    relativeForegroundBounds[1] = (yMin + 1.0F) / 2.0F;
    relativeForegroundBounds[2] = (xMax + 1.0F) / 2.0F;
    relativeForegroundBounds[3] = (yMax + 1.0F) / 2.0F;

    LOGD(
        "Computed relative foreground bounds: (%.2f, %.2f, %.2f, %.2f)",
        relativeForegroundBounds[0],
        relativeForegroundBounds[1],
        relativeForegroundBounds[2],
        relativeForegroundBounds[3]
    );
}

float VideoLayout::getDisplayAspectRatio() const {
    if (aspectRatio <= 0.0F) {
        return 1.0F;
    }
    float cropped = getCroppedContentAspect();
    if (std::abs(std::sin(rotation)) > 0.707F) {
        return 1.0F / cropped;
    }
    return cropped;
}

std::array<float, 4> VideoLayout::getRenderedViewportBounds() const {
    float xMin = foregroundVertices[0];
    float xMax = foregroundVertices[0];
    float yMin = foregroundVertices[1];
    float yMax = foregroundVertices[1];

    for (size_t i = 2; i < foregroundVertices.size(); i += 2) {
        xMin = std::min(xMin, foregroundVertices[i]);
        xMax = std::max(xMax, foregroundVertices[i]);
        yMin = std::min(yMin, foregroundVertices[i + 1]);
        yMax = std::max(yMax, foregroundVertices[i + 1]);
    }

    float left = std::clamp((xMin + 1.0F) / 2.0F, 0.0F, 1.0F);
    float top = std::clamp((1.0F - yMax) / 2.0F, 0.0F, 1.0F);
    float right = std::clamp((xMax + 1.0F) / 2.0F, 0.0F, 1.0F);
    float bottom = std::clamp((1.0F - yMin) / 2.0F, 0.0F, 1.0F);
    return { left, top, right, bottom };
}

}