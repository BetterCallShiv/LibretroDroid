/*
 *     Copyright (C) 2022  Filippo Scognamiglio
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

#include "es3utils.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../../log.h"

namespace libretrodroid {

static bool supportsHalfFloatColorBuffer() {
    const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (extensions == nullptr) {
        return false;
    }
    return std::strstr(extensions, "GL_EXT_color_buffer_half_float") != nullptr ||
           std::strstr(extensions, "GL_EXT_color_buffer_float") != nullptr;
}

static void clampFramebufferDimensions(
    unsigned int& width,
    unsigned int& height,
    unsigned int maxDimension
) {
    width = std::max(1U, width);
    height = std::max(1U, height);
    unsigned int longest = std::max(width, height);
    if (longest > maxDimension) {
        double ratio = static_cast<double>(maxDimension) / static_cast<double>(longest);
        width = std::max(1U, static_cast<unsigned int>(std::lround(width * ratio)));
        height = std::max(1U, static_cast<unsigned int>(std::lround(height * ratio)));
    }
}

std::unique_ptr<ES3Utils::Framebuffer> ES3Utils::createFramebuffer(
    unsigned int width,
    unsigned int height,
    bool linear,
    bool repeat,
    bool includeDepth,
    bool includeStencil,
    unsigned int existingFramebuffer,
    bool fpFramebuffer
) {
    auto result = std::make_unique<Framebuffer>();
    result->width = std::max(1U, width);
    result->height = std::max(1U, height);

    if (existingFramebuffer != 0) {
        result->framebuffer = existingFramebuffer;
    } else {
        glGenFramebuffers(1, &result->framebuffer);
    }

    auto allocateColorTexture = [&](GLenum internalFormat) -> bool {
        if (result->texture != 0) {
            glDeleteTextures(1, &result->texture);
            result->texture = 0;
        }
        glGenTextures(1, &result->texture);
        glBindTexture(GL_TEXTURE_2D, result->texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, internalFormat, result->width, result->height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, repeat ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, repeat ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, result->texture, 0);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    };

    if (includeDepth) {
        unsigned int depthBuffer;
        glGenRenderbuffers(1, &depthBuffer);
        result->depth = depthBuffer;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, result->framebuffer);

    if (includeDepth) {
        glBindRenderbuffer(GL_RENDERBUFFER, result->depth.value());
        glRenderbufferStorage(
            GL_RENDERBUFFER,
            includeStencil ? GL_DEPTH24_STENCIL8 : GL_DEPTH_COMPONENT16,
            result->width,
            result->height
        );
        glFramebufferRenderbuffer(
            GL_FRAMEBUFFER,
            includeStencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
            GL_RENDERBUFFER,
            result->depth.value()
        );
    } else if (existingFramebuffer != 0) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    }

    bool useHalfFloat = fpFramebuffer && supportsHalfFloatColorBuffer();
    bool complete = false;
    if (useHalfFloat) {
        complete = allocateColorTexture(GL_RGBA16F);
        if (!complete) {
            LOGW("GL_RGBA16F framebuffer incomplete, falling back to GL_RGBA8");
        }
    }
    if (!complete) {
        complete = allocateColorTexture(GL_RGBA8);
    }

    if (!complete) {
        LOGE("Error while creating framebuffer. Leaving!");
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        deleteFramebuffer(std::move(result), existingFramebuffer == 0);
        throw std::runtime_error("Cannot create framebuffer");
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    return result;
}

void ES3Utils::deleteFramebuffer(std::unique_ptr<ES3Utils::Framebuffer> data, bool deleteFramebufferObject) {
    if (data == nullptr) {
        return;
    }

    if (deleteFramebufferObject && data->framebuffer != 0) {
        glDeleteFramebuffers(1, &data->framebuffer);
    }
    if (data->texture != 0) {
        glDeleteTextures(1, &data->texture);
    }

    if (data->depth.has_value()) {
        glDeleteRenderbuffers(1, &data->depth.value());
    }
}

std::unique_ptr<ES3Utils::Framebuffers> ES3Utils::buildShaderPasses(
    unsigned int width,
    unsigned int height,
    const libretrodroid::ShaderManager::Chain &shaders,
    unsigned int viewportWidth,
    unsigned int viewportHeight
) {
    auto result = std::make_unique<std::vector<std::unique_ptr<ES3Utils::Framebuffer>>>();
    auto passes = shaders.passes;
    if (passes.size() <= 1) {
        return result;
    }

    GLint maxTexSize = 2560;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
    unsigned int maxDimension = static_cast<unsigned int>(std::clamp(maxTexSize, 64, 2560));

    for (size_t i = 0; i < passes.size() - 1; ++i) {
        auto pass = passes[i];
        unsigned int passWidth;
        unsigned int passHeight;
        if (pass.scaleToViewport && viewportWidth > 0 && viewportHeight > 0) {
            passWidth = viewportWidth;
            passHeight = viewportHeight;
        } else {
            passWidth = static_cast<unsigned int>(std::max(1L, std::lround(width * pass.scale)));
            passHeight = static_cast<unsigned int>(std::max(1L, std::lround(height * pass.scale)));
        }
        clampFramebufferDimensions(passWidth, passHeight, maxDimension);

        std::unique_ptr<ES3Utils::Framebuffer> data = ES3Utils::createFramebuffer(
            passWidth,
            passHeight,
            pass.linear,
            false,
            false,
            false,
            0,
            pass.fpFramebuffer
        );
        result->push_back(std::move(data));
    }

    return result;
}

Renderer::PassData ES3Utils::buildPassData(
    unsigned int layer,
    const Framebuffers& framebuffers,
    unsigned int baseWidth,
    unsigned int baseHeight,
    bool hasMixFramesPrefix
) {
    Renderer::PassData result;

    if (layer < framebuffers.size()) {
        result.framebuffer = framebuffers.at(layer)->framebuffer;
        result.width = framebuffers.at(layer)->width;
        result.height = framebuffers.at(layer)->height;
    }

    if (layer == 0) {
        if (baseWidth > 0 && baseHeight > 0) {
            result.inputWidth = baseWidth;
            result.inputHeight = baseHeight;
        }
    } else if (layer < framebuffers.size() + 1) {
        result.texture = framebuffers.at(layer - 1)->texture;
        result.inputWidth = framebuffers.at(layer - 1)->width;
        result.inputHeight = framebuffers.at(layer - 1)->height;
        unsigned int minLayerForPrev2 = hasMixFramesPrefix ? 3U : 2U;
        if (layer >= minLayerForPrev2 && (layer - 2) < framebuffers.size()) {
            result.passPrev2Texture = framebuffers.at(layer - 2)->texture;
        }
        if (hasMixFramesPrefix && !framebuffers.empty()) {
            result.sourceTexture = framebuffers.at(0)->texture;
        }
    }

    return result;
}

} //namespace libretrodroid