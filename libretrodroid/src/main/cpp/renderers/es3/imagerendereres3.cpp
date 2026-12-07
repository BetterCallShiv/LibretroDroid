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

#include "imagerendereres3.h"
#include "../../libretro-common/include/libretro.h"
#include "es3utils.h"

namespace libretrodroid {

ImageRendererES3::ImageRendererES3() {
    glGenTextures(2, textures);
    glBindTexture(GL_TEXTURE_2D, textures[0]);
}

void ImageRendererES3::onNewFrame(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (pixelFormat == RETRO_PIXEL_FORMAT_0RGB1555) {
        convertDataFrom0RGB1555(data, width, height, pitch);
    }

    if (lastFrameSize.first != width || lastFrameSize.second != height || texturesDirty) {
        initializeTextures(width, height);
    } else if (passesDirty) {
        rebuildShaderPasses(width, height);
        updateTextureParameters();
    }

    if (!hasValidFrame) {
        hasValidFrame = true;
        hasPreviousFrame = false;
    } else {
        currentIndex = 1 - currentIndex;
        hasPreviousFrame = true;
    }

    glBindTexture(GL_TEXTURE_2D, textures[currentIndex]);

    glPixelStorei(GL_UNPACK_ALIGNMENT, bytesPerPixel);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch / bytesPerPixel);

    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, glFormat, glType, data);

    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    glBindTexture(GL_TEXTURE_2D, 0);

    Renderer::onNewFrame(data, width, height, pitch);
}

void ImageRendererES3::rebuildShaderPasses(unsigned int width, unsigned int height) {
    for (auto& i : *framebuffers) {
        ES3Utils::deleteFramebuffer(std::move(i));
    }
    unsigned int effectiveW = cropSourceWidth > 0 ? cropSourceWidth : width;
    unsigned int effectiveH = cropSourceHeight > 0 ? cropSourceHeight : height;
    framebuffers = libretrodroid::ES3Utils::buildShaderPasses(
        effectiveW,
        effectiveH,
        shaders,
        viewportWidth,
        viewportHeight
    );
    passesDirty = false;
}

void ImageRendererES3::updateCroppedSourceSize(unsigned int width, unsigned int height) {
    if (cropSourceWidth == width && cropSourceHeight == height) {
        return;
    }
    cropSourceWidth = width;
    cropSourceHeight = height;
    if (lastFrameSize.first > 0 && lastFrameSize.second > 0) {
        rebuildShaderPasses(
            static_cast<unsigned int>(lastFrameSize.first),
            static_cast<unsigned int>(lastFrameSize.second)
        );
        updateTextureParameters();
    } else {
        passesDirty = true;
    }
}

void ImageRendererES3::updateViewportSize(unsigned int width, unsigned int height) {
    if (viewportWidth == width && viewportHeight == height) {
        return;
    }
    viewportWidth = width;
    viewportHeight = height;
    bool hasViewportPass = false;
    for (size_t i = 0; i + 1 < shaders.passes.size(); ++i) {
        if (shaders.passes[i].scaleToViewport) {
            hasViewportPass = true;
            break;
        }
    }
    if (hasViewportPass) {
        if (lastFrameSize.first > 0 && lastFrameSize.second > 0) {
            rebuildShaderPasses(
                static_cast<unsigned int>(lastFrameSize.first),
                static_cast<unsigned int>(lastFrameSize.second)
            );
        } else {
            passesDirty = true;
        }
    }
}

void ImageRendererES3::updateTextureParameters() {
    GLint filter = shaders.linearTexture ? GL_LINEAR : GL_NEAREST;
    for (unsigned int tex : textures) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        if (swapRedAndBlueChannels) {
            applyGLSwizzle(GL_BLUE, GL_GREEN, GL_RED, GL_ALPHA);
        } else {
            applyGLSwizzle(GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA);
        }
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

void ImageRendererES3::initializeTextures(unsigned int width, unsigned int height) {
    rebuildShaderPasses(width, height);

    for (unsigned int tex : textures) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, glInternalFormat, width, height, 0, glFormat, glType, nullptr);
    }
    updateTextureParameters();

    texturesDirty = false;
    hasValidFrame = false;
    hasPreviousFrame = false;
}

void ImageRendererES3::applyGLSwizzle(int r, int g, int b, int a) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, r);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, g);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, b);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, a);
}

uintptr_t ImageRendererES3::getTexture() {
    return textures[currentIndex];
}

uintptr_t ImageRendererES3::getPreviousTexture() {
    return hasPreviousFrame ? textures[1 - currentIndex] : textures[currentIndex];
}

uintptr_t ImageRendererES3::getFramebuffer() {
    return 0; // ImageRender does not really expose a framebuffer.
}

void ImageRendererES3::setPixelFormat(int pixelFormat) {
    if (this->pixelFormat != pixelFormat) {
        texturesDirty = true;
    }
    this->pixelFormat = pixelFormat;

    switch (pixelFormat) {

        case RETRO_PIXEL_FORMAT_XRGB8888:
            this->glInternalFormat = GL_RGBA;
            this->glFormat = GL_RGBA;
            this->glType = GL_UNSIGNED_BYTE;
            this->bytesPerPixel = 4;
            this->swapRedAndBlueChannels = true;
            break;

        default:
        case RETRO_PIXEL_FORMAT_0RGB1555:
        case RETRO_PIXEL_FORMAT_RGB565:
            this->glInternalFormat = GL_RGB565;
            this->glFormat = GL_RGB;
            this->glType = GL_UNSIGNED_SHORT_5_6_5;
            this->bytesPerPixel = 2;
            this->swapRedAndBlueChannels = false;
            break;
    }
}

void ImageRendererES3::convertDataFrom0RGB1555(const void *data, unsigned int width, unsigned int height, size_t pitch) const {
    auto castData = (uint16_t*) data;

    for (int i = 0; i < height * pitch / bytesPerPixel; ++i) {
        castData[i] = ((0x1Fu) & castData[i])
            | (((0x1Fu << 5) & castData[i]) << 1)
            | (((0x1Fu << 10) & castData[i]) << 1);
    }
}

void ImageRendererES3::updateRenderedResolution(unsigned int width, unsigned int height) {}

bool ImageRendererES3::rendersInVideoCallback() {
    return false;
}

void ImageRendererES3::setShaders(ShaderManager::Chain newShaders) {
    if (this->shaders != newShaders) {
        this->shaders = std::move(newShaders);
        if (lastFrameSize.first > 0 && lastFrameSize.second > 0) {
            rebuildShaderPasses(
                static_cast<unsigned int>(lastFrameSize.first),
                static_cast<unsigned int>(lastFrameSize.second)
            );
            updateTextureParameters();
        } else {
            this->passesDirty = true;
        }
    }
}

Renderer::PassData ImageRendererES3::getPassData(unsigned int layer) {
    unsigned int rawW = lastFrameSize.first > 0 ? static_cast<unsigned int>(lastFrameSize.first) : 0;
    unsigned int rawH = lastFrameSize.second > 0 ? static_cast<unsigned int>(lastFrameSize.second) : 0;
    unsigned int baseW = cropSourceWidth > 0 ? cropSourceWidth : rawW;
    unsigned int baseH = cropSourceHeight > 0 ? cropSourceHeight : rawH;
    return ES3Utils::buildPassData(layer, *framebuffers, baseW, baseH, shaders.hasMixFramesPrefix);
}

} //namespace libretrodroid
