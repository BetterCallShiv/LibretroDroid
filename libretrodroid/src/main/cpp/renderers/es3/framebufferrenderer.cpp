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

#include "framebufferrenderer.h"
#include "es3utils.h"
#include "../../log.h"
#include "../../utils/glstateguard.h"

namespace libretrodroid {

FramebufferRenderer::FramebufferRenderer(
    unsigned width,
    unsigned height,
    bool depth,
    bool stencil,
    ShaderManager::Chain shaders
) {
    this->depth = depth;
    this->stencil = stencil;
    this->width = width;
    this->height = height;
    this->shaders = std::move(shaders);

    initializeBuffers();
}

void FramebufferRenderer::onNewFrame(const void *data, unsigned width, unsigned height, size_t pitch) {
    bool sizeChanged = (data != nullptr && width > 0 && height > 0 && (this->width != width || this->height != height));
    if (data != nullptr && width > 0 && height > 0) {
        updateRenderedResolution(width, height);
    }
    bool fboSizeMismatch = coreFramebuffers[0] == nullptr ||
                           coreFramebuffers[0]->width != this->width ||
                           coreFramebuffers[0]->height != this->height;
    sizeChanged = sizeChanged || fboSizeMismatch;

    Renderer::onNewFrame(data, width, height, pitch);

    if (!sizeChanged && !buffersDirty && !passesDirty) {
        if (shaders.usesPrevFrame && hasValidFrame && coreFramebuffers[1] != nullptr) {
            currentIndex = 1 - currentIndex;
            hasPreviousFrame = true;
        } else {
            hasValidFrame = true;
            hasPreviousFrame = false;
        }
        return;
    }

    ScopedGLStateGuard stateGuard(true, false, true);

    if (sizeChanged) {
        initializeBuffers();
        buffersDirty = false;
        passesDirty = false;
        return;
    }

    if (shaders.usesPrevFrame && hasValidFrame && coreFramebuffers[1] != nullptr) {
        currentIndex = 1 - currentIndex;
        hasPreviousFrame = true;
    } else {
        hasValidFrame = true;
        hasPreviousFrame = false;
    }

    if (buffersDirty) {
        if (shaders.usesPrevFrame && coreFramebuffers[1] == nullptr) {
            coreFramebuffers[1] = allocateCoreFramebuffer();
        } else if (!shaders.usesPrevFrame && coreFramebuffers[1] != nullptr) {
            if (currentIndex == 1) {
                std::swap(coreFramebuffers[0], coreFramebuffers[1]);
                currentIndex = 0;
            }
            ES3Utils::deleteFramebuffer(std::move(coreFramebuffers[1]));
            hasPreviousFrame = false;
        }
        buffersDirty = false;
    }

    if (passesDirty) {
        rebuildShaderPasses();
        updateCoreTextureFilter();
        passesDirty = false;
    }
}

std::unique_ptr<ES3Utils::Framebuffer> FramebufferRenderer::allocateCoreFramebuffer(unsigned int existingFramebuffer) {
    auto fb = ES3Utils::createFramebuffer(
        width,
        height,
        shaders.linearTexture,
        false,
        depth,
        stencil,
        existingFramebuffer
    );

    glBindFramebuffer(GL_FRAMEBUFFER, fb->framebuffer);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (depth) {
        glDepthMask(GL_TRUE);
    }
    if (stencil) {
        glStencilMask(0xFF);
    }
    glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT | (depth ? GL_DEPTH_BUFFER_BIT : 0) | (stencil ? GL_STENCIL_BUFFER_BIT : 0));
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return fb;
}

void FramebufferRenderer::rebuildShaderPasses() {
    for (auto& pass : *framebuffers) {
        ES3Utils::deleteFramebuffer(std::move(pass));
    }
    unsigned int effectiveW = cropSourceWidth > 0 ? cropSourceWidth : width;
    unsigned int effectiveH = cropSourceHeight > 0 ? cropSourceHeight : height;
    framebuffers = ES3Utils::buildShaderPasses(effectiveW, effectiveH, shaders, viewportWidth, viewportHeight);
}

void FramebufferRenderer::updateCroppedSourceSize(unsigned int croppedWidth, unsigned int croppedHeight) {
    if (cropSourceWidth == croppedWidth && cropSourceHeight == croppedHeight) {
        return;
    }
    cropSourceWidth = croppedWidth;
    cropSourceHeight = croppedHeight;
    if (width > 0 && height > 0) {
        rebuildShaderPasses();
    } else {
        passesDirty = true;
    }
}

void FramebufferRenderer::updateViewportSize(unsigned int newWidth, unsigned int newHeight) {
    if (viewportWidth == newWidth && viewportHeight == newHeight) {
        return;
    }
    viewportWidth = newWidth;
    viewportHeight = newHeight;
    bool hasViewportPass = false;
    for (size_t i = 0; i + 1 < shaders.passes.size(); ++i) {
        if (shaders.passes[i].scaleToViewport) {
            hasViewportPass = true;
            break;
        }
    }
    if (hasViewportPass) {
        if (width > 0 && height > 0) {
            rebuildShaderPasses();
        } else {
            passesDirty = true;
        }
    }
}

void FramebufferRenderer::updateCoreTextureFilter() {
    GLint filter = shaders.linearTexture ? GL_LINEAR : GL_NEAREST;
    for (auto& fb : coreFramebuffers) {
        if (fb != nullptr && fb->texture != 0) {
            glBindTexture(GL_TEXTURE_2D, fb->texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        }
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

void FramebufferRenderer::initializeBuffers() {
    rebuildShaderPasses();

    unsigned int existing0 = coreFramebuffers[0] ? coreFramebuffers[0]->framebuffer : 0;
    unsigned int existing1 = coreFramebuffers[1] ? coreFramebuffers[1]->framebuffer : 0;
    ES3Utils::deleteFramebuffer(std::move(coreFramebuffers[0]), false);
    ES3Utils::deleteFramebuffer(std::move(coreFramebuffers[1]), !shaders.usesPrevFrame);

    coreFramebuffers[0] = allocateCoreFramebuffer(existing0);
    if (shaders.usesPrevFrame) {
        coreFramebuffers[1] = allocateCoreFramebuffer(existing1);
    }

    currentIndex = 0;
    hasValidFrame = false;
    hasPreviousFrame = false;
}

uintptr_t FramebufferRenderer::getTexture() {
    return coreFramebuffers[currentIndex]->texture;
}

uintptr_t FramebufferRenderer::getPreviousTexture() {
    if (shaders.usesPrevFrame && hasPreviousFrame && coreFramebuffers[1] != nullptr) {
        return coreFramebuffers[1 - currentIndex]->texture;
    }
    return coreFramebuffers[currentIndex]->texture;
}

uintptr_t FramebufferRenderer::getFramebuffer() {
    unsigned int writeIdx = (shaders.usesPrevFrame && hasValidFrame && coreFramebuffers[1] != nullptr)
        ? (1 - currentIndex)
        : currentIndex;
    return coreFramebuffers[writeIdx]->framebuffer;
}

void FramebufferRenderer::setPixelFormat(int pixelFormat) {
    // TODO... Here we should handle 32bit framebuffers.
}

void FramebufferRenderer::updateRenderedResolution(unsigned int width, unsigned int height) {
    if (this->width != width || this->height != height) {
        this->width = width;
        this->height = height;
        buffersDirty = true;
        passesDirty = true;
    }
}

bool FramebufferRenderer::rendersInVideoCallback() {
    return true;
}

void FramebufferRenderer::setShaders(ShaderManager::Chain newShaders) {
    if (newShaders != this->shaders) {
        if (newShaders.usesPrevFrame != this->shaders.usesPrevFrame) {
            buffersDirty = true;
        }
        this->shaders = std::move(newShaders);
        if (width > 0 && height > 0) {
            rebuildShaderPasses();
            updateCoreTextureFilter();
            passesDirty = false;
        } else {
            passesDirty = true;
        }
    }
}

Renderer::PassData FramebufferRenderer::getPassData(unsigned int layer) {
    unsigned int baseW = cropSourceWidth > 0 ? cropSourceWidth : width;
    unsigned int baseH = cropSourceHeight > 0 ? cropSourceHeight : height;
    return ES3Utils::buildPassData(layer, *framebuffers, baseW, baseH, shaders.hasMixFramesPrefix);
}

} //namespace libretrodroid
