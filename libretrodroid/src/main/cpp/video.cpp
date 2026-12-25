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

#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <cstdlib>
#include <string>
#include <cmath>
#include <utility>
#include <sstream>

#include "log.h"

#include "video.h"
#include "utils/glstateguard.h"
#include "renderers/es3/framebufferrenderer.h"
#include "renderers/es3/imagerendereres3.h"
#include "renderers/es2/imagerendereres2.h"

namespace libretrodroid {

static void printGLString(const char *name, GLenum s) {
    const char *v = (const char *) glGetString(s);
    LOGI("GL %s = %s\n", name, v);
}

GLuint loadShader(GLenum shaderType, const char* pSource) {
    GLuint shader = glCreateShader(shaderType);
    if (shader) {
        glShaderSource(shader, 1, &pSource, nullptr);
        glCompileShader(shader);
        GLint compiled = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (!compiled) {
            GLint infoLen = 0;
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &infoLen);
            if (infoLen) {
                char* buf = (char*) malloc(infoLen);
                if (buf) {
                    glGetShaderInfoLog(shader, infoLen, nullptr, buf);
                    LOGE("Could not compile shader %d:\n%s\n",
                         shaderType, buf);
                    free(buf);
                }
            }
            glDeleteShader(shader);
            shader = 0;
        }
    }
    return shader;
}

GLuint createProgram(const char* pVertexSource, const char* pFragmentSource) {
    GLuint vertexShader = loadShader(GL_VERTEX_SHADER, pVertexSource);
    if (!vertexShader) {
        return 0;
    }

    GLuint pixelShader = loadShader(GL_FRAGMENT_SHADER, pFragmentSource);
    if (!pixelShader) {
        glDeleteShader(vertexShader);
        return 0;
    }

    GLuint program = glCreateProgram();
    if (program) {
        glAttachShader(program, vertexShader);
        glAttachShader(program, pixelShader);
        glLinkProgram(program);
        GLint linkStatus = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
        glDetachShader(program, vertexShader);
        glDetachShader(program, pixelShader);
        if (linkStatus != GL_TRUE) {
            GLint bufLength = 0;
            glGetProgramiv(program, GL_INFO_LOG_LENGTH, &bufLength);
            if (bufLength) {
                char* buf = (char*) malloc(bufLength);
                if (buf) {
                    glGetProgramInfoLog(program, bufLength, nullptr, buf);
                    LOGE("Could not link program:\n%s\n", buf);
                    free(buf);
                }
            }
            glDeleteProgram(program);
            program = 0;
        }
    }
    glDeleteShader(vertexShader);
    glDeleteShader(pixelShader);
    return program;
}

ShaderManager::Chain Video::resolveShaders(const ShaderManager::Config& config) const {
    if (!supportsMultiPass) {
        ShaderManager::Config sanitized = config;
        sanitized.params.erase("MIX_FRAMES");
        sanitized.params.erase("CAS_SHARPEN");
        auto shaders = ShaderManager::getShader(sanitized);
        if (shaders.passes.size() > 1) {
            return ShaderManager::getShader({ ShaderManager::Type::SHADER_DEFAULT, {} });
        }
        return shaders;
    }
    return ShaderManager::getShader(config);
}

void Video::updateProgram() {
    ShaderManager::Config desiredShaderConfig;
    {
        std::lock_guard<std::mutex> lock(shaderConfigMutex);
        if (loadedShaderType.has_value() && loadedShaderType.value() == requestedShaderConfig) {
            return;
        }
        desiredShaderConfig = requestedShaderConfig;
        loadedShaderType = desiredShaderConfig;
    }

    auto shaders = resolveShaders(desiredShaderConfig);

    for (const auto& existing : shadersChain) {
        if (existing.gProgram != 0) {
            glDeleteProgram(existing.gProgram);
        }
    }
    shadersChain = {};

    auto compileChain = [&](const ShaderManager::Chain& chain, std::vector<ShaderChainEntry>& out) -> bool {
        out.clear();
        for (const auto& item : chain.passes) {
            auto shader = ShaderChainEntry { };
            shader.gProgram = createProgram(item.vertex.data(), item.fragment.data());
            if (!shader.gProgram) {
                LOGE("Could not create gl program.");
                for (const auto& partial : out) {
                    if (partial.gProgram != 0) {
                        glDeleteProgram(partial.gProgram);
                    }
                }
                out.clear();
                return false;
            }

            shader.gvPositionHandle = glGetAttribLocation(shader.gProgram, "vPosition");
            shader.gvCoordinateHandle = glGetAttribLocation(shader.gProgram, "vCoordinate");
            shader.gTextureHandle = glGetUniformLocation(shader.gProgram, "texture");
            shader.gPreviousPassTextureHandle = glGetUniformLocation(shader.gProgram, "previousPass");
            shader.gPassPrev2TextureHandle = glGetUniformLocation(shader.gProgram, "passPrev2");
            shader.gPrevFrameTextureHandle = glGetUniformLocation(shader.gProgram, "prevFrame");
            shader.gTextureSizeHandle = glGetUniformLocation(shader.gProgram, "textureSize");
            shader.gOutputSizeHandle = glGetUniformLocation(shader.gProgram, "outputSize");
            shader.gPreviousPassSizeHandle = glGetUniformLocation(shader.gProgram, "previousPassSize");
            shader.gScreenDensityHandle = glGetUniformLocation(shader.gProgram, "screenDensity");
            shader.gFrameCountHandle = glGetUniformLocation(shader.gProgram, "frameCount");

            out.push_back(shader);
        }
        return true;
    };

    if (!compileChain(shaders, shadersChain)) {
        LOGE("Shader compilation failed, falling back to SHADER_DEFAULT.");
        shaders = ShaderManager::getShader({ ShaderManager::Type::SHADER_DEFAULT, {} });
        if (!compileChain(shaders, shadersChain)) {
            LOGE("Fallback SHADER_DEFAULT compilation failed.");
            return;
        }
    }

    loadedChainLinearTexture = shaders.linearTexture;
    loadedHasMixFramesPrefix = shaders.hasMixFramesPrefix;
    renderer->setShaders(shaders);
}

bool Video::renderCropPrepass(unsigned int croppedWidth, unsigned int croppedHeight) {
    if (cropProgram == 0) {
        auto pass = ShaderManager::getPassthroughCropPass();
        cropProgram = createProgram(pass.vertex.data(), pass.fragment.data());
        if (!cropProgram) {
            LOGE("Could not create crop prepass gl program.");
            return false;
        }
        cropPositionHandle = glGetAttribLocation(cropProgram, "vPosition");
        cropCoordinateHandle = glGetAttribLocation(cropProgram, "vCoordinate");
        cropTextureHandle = glGetUniformLocation(cropProgram, "texture");
    }

    if (cropFramebuffer == nullptr ||
        cropFramebuffer->width != croppedWidth ||
        cropFramebuffer->height != croppedHeight ||
        cropFramebufferLinear != loadedChainLinearTexture) {
        ES3Utils::deleteFramebuffer(std::move(cropFramebuffer));
        cropFramebuffer = ES3Utils::createFramebuffer(
            croppedWidth,
            croppedHeight,
            loadedChainLinearTexture,
            false,
            false,
            false
        );
        cropFramebufferLinear = loadedChainLinearTexture;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, cropFramebuffer->framebuffer);
    glViewport(0, 0, croppedWidth, croppedHeight);

    glUseProgram(cropProgram);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    auto vertices = videoLayout.getFramebufferVertices();
    if (cropPositionHandle >= 0) {
        glVertexAttribPointer(cropPositionHandle, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
        glEnableVertexAttribArray(cropPositionHandle);
    }

    auto coordinates = videoLayout.getTextureCoordinates();
    if (cropCoordinateHandle >= 0) {
        glVertexAttribPointer(cropCoordinateHandle, 2, GL_FLOAT, GL_FALSE, 0, coordinates.data());
        glEnableVertexAttribArray(cropCoordinateHandle);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, renderer->getTexture());
    glUniform1i(cropTextureHandle, 0);

    glDrawArrays(GL_TRIANGLES, 0, 6);

    if (cropPositionHandle >= 0) {
        glDisableVertexAttribArray(cropPositionHandle);
    }
    if (cropCoordinateHandle >= 0) {
        glDisableVertexAttribArray(cropCoordinateHandle);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

void Video::renderFrame(bool forceRender) {
    if (!forceRender && skipDuplicateFrames && !isDirty) return;
    isDirty = false;

    ScopedGLStateGuard stateGuard(hardwareAccelerated, true, isOpenGLES3);

    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    updateProgram();

    bool hasCrop = videoLayout.hasOverscanCrop();
    bool isMultiPass = supportsMultiPass && shadersChain.size() > 1;
    unsigned int rawW = getTextureWidth() > 0.0F
        ? static_cast<unsigned int>(std::lround(getTextureWidth()))
        : 0U;
    unsigned int rawH = getTextureHeight() > 0.0F
        ? static_cast<unsigned int>(std::lround(getTextureHeight()))
        : 0U;
    unsigned int croppedW = 0U;
    unsigned int croppedH = 0U;
    if (hasCrop && isMultiPass && rawW > 0U && rawH > 0U) {
        croppedW = std::max(1U, static_cast<unsigned int>(std::lround(rawW * videoLayout.getActiveWidthFraction())));
        croppedH = std::max(1U, static_cast<unsigned int>(std::lround(rawH * videoLayout.getActiveHeightFraction())));
    }
    renderer->updateCroppedSourceSize(croppedW, croppedH);

    bool cropPrepassActive = false;
    if (croppedW > 0U && croppedH > 0U && !loadedHasMixFramesPrefix) {
        cropPrepassActive = renderCropPrepass(croppedW, croppedH);
    }
    if (!cropPrepassActive && cropFramebuffer != nullptr) {
        ES3Utils::deleteFramebuffer(std::move(cropFramebuffer));
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);

    if (immersiveModeEnabled) {
        immersiveMode.renderBackground(
            videoLayout.getScreenWidth(),
            videoLayout.getScreenHeight(),
            videoLayout.getBackgroundVertices(),
            videoLayout.getRelativeForegroundBounds(),
            videoLayout.getFramebufferVertices().data(),
            renderer->getTexture()
        );
    }

    auto renderedBounds = videoLayout.getRenderedViewportBounds();
    float finalOutW = std::max(
        1.0F,
        (renderedBounds[2] - renderedBounds[0]) * static_cast<float>(videoLayout.getScreenWidth())
    );
    float finalOutH = std::max(
        1.0F,
        (renderedBounds[3] - renderedBounds[1]) * static_cast<float>(videoLayout.getScreenHeight())
    );
    renderer->updateViewportSize(
        static_cast<unsigned int>(std::lround(finalOutW)),
        static_cast<unsigned int>(std::lround(finalOutH))
    );

    for (int i = 0; i < shadersChain.size(); ++i) {
        auto shader = shadersChain[i];
        auto passData = renderer->getPassData(i);
        auto isLastPass = i == shadersChain.size() - 1;

        glBindFramebuffer(GL_FRAMEBUFFER, passData.framebuffer.value_or(0));

        glViewport(
            0,
            0,
            passData.width.value_or(videoLayout.getScreenWidth()),
            passData.height.value_or(videoLayout.getScreenHeight())
        );

        glUseProgram(shader.gProgram);
        glBindBuffer(GL_ARRAY_BUFFER, 0);

        auto vertices = isLastPass ? videoLayout.getForegroundVertices() : videoLayout.getFramebufferVertices();
        if (shader.gvPositionHandle >= 0) {
            glVertexAttribPointer(shader.gvPositionHandle, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
            glEnableVertexAttribArray(shader.gvPositionHandle);
        }

        auto coordinates = (i == 0 && !cropPrepassActive)
            ? videoLayout.getTextureCoordinates()
            : videoLayout.getFullTextureCoordinates();
        if (shader.gvCoordinateHandle >= 0) {
            glVertexAttribPointer(shader.gvCoordinateHandle, 2, GL_FLOAT, GL_FALSE, 0, coordinates.data());
            glEnableVertexAttribArray(shader.gvCoordinateHandle);
        }

        uintptr_t baseTex = cropPrepassActive ? cropFramebuffer->texture : renderer->getTexture();
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, passData.sourceTexture.value_or(baseTex));
        glUniform1i(shader.gTextureHandle, 0);

        if (shader.gPreviousPassTextureHandle != -1 && passData.texture.has_value()) {
            glActiveTexture(GL_TEXTURE0 + 1);
            glBindTexture(GL_TEXTURE_2D, passData.texture.value());
            glUniform1i(shader.gPreviousPassTextureHandle, 1);
        }

        if (shader.gPrevFrameTextureHandle != -1) {
            glActiveTexture(GL_TEXTURE0 + 2);
            glBindTexture(GL_TEXTURE_2D, renderer->getPreviousTexture());
            glUniform1i(shader.gPrevFrameTextureHandle, 2);
        }

        if (shader.gPassPrev2TextureHandle != -1 && passData.passPrev2Texture.has_value()) {
            glActiveTexture(GL_TEXTURE0 + 3);
            glBindTexture(GL_TEXTURE_2D, passData.passPrev2Texture.value());
            glUniform1i(shader.gPassPrev2TextureHandle, 3);
        }

        float effectiveTexW = (croppedW > 0U && (cropPrepassActive || i > 0))
            ? static_cast<float>(croppedW)
            : getTextureWidth();
        float effectiveTexH = (croppedH > 0U && (cropPrepassActive || i > 0))
            ? static_cast<float>(croppedH)
            : getTextureHeight();

        glUniform2f(shader.gTextureSizeHandle, effectiveTexW, effectiveTexH);

        if (shader.gOutputSizeHandle != -1) {
            float passOutW = isLastPass
                ? finalOutW
                : static_cast<float>(passData.width.value_or(static_cast<unsigned int>(finalOutW)));
            float passOutH = isLastPass
                ? finalOutH
                : static_cast<float>(passData.height.value_or(static_cast<unsigned int>(finalOutH)));
            glUniform2f(shader.gOutputSizeHandle, passOutW, passOutH);
        }

        if (shader.gPreviousPassSizeHandle != -1) {
            float prevPassW = static_cast<float>(
                passData.inputWidth.value_or(static_cast<unsigned int>(std::max(1.0F, effectiveTexW)))
            );
            float prevPassH = static_cast<float>(
                passData.inputHeight.value_or(static_cast<unsigned int>(std::max(1.0F, effectiveTexH)))
            );
            glUniform2f(shader.gPreviousPassSizeHandle, prevPassW, prevPassH);
        }

        float density = (effectiveTexW > 0.0F && effectiveTexH > 0.0F)
            ? std::min(videoLayout.getScreenWidth() / effectiveTexW, videoLayout.getScreenHeight() / effectiveTexH)
            : getScreenDensity();
        glUniform1f(shader.gScreenDensityHandle, density);

        if (shader.gFrameCountHandle != -1) {
            glUniform1f(shader.gFrameCountHandle, static_cast<float>(frameCount % 100000U));
        }

        glDrawArrays(GL_TRIANGLES, 0, 6);

        if (shader.gvPositionHandle >= 0) {
            glDisableVertexAttribArray(shader.gvPositionHandle);
        }
        if (shader.gvCoordinateHandle >= 0) {
            glDisableVertexAttribArray(shader.gvCoordinateHandle);
        }

        if (shader.gPassPrev2TextureHandle != -1 && passData.passPrev2Texture.has_value()) {
            glActiveTexture(GL_TEXTURE0 + 3);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        if (shader.gPrevFrameTextureHandle != -1) {
            glActiveTexture(GL_TEXTURE0 + 2);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        if (shader.gPreviousPassTextureHandle != -1 && passData.texture.has_value()) {
            glActiveTexture(GL_TEXTURE0 + 1);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);

        glUseProgram(0);
    }
}

float Video::getScreenDensity() {
    float texW = getTextureWidth();
    float texH = getTextureHeight();
    if (texW <= 0.0F || texH <= 0.0F) {
        return 1.0F;
    }
    return std::min(videoLayout.getScreenWidth() / texW, videoLayout.getScreenHeight() / texH);
}

float Video::getTextureWidth() {
    return renderer->lastFrameSize.first;
}

float Video::getTextureHeight() {
    return renderer->lastFrameSize.second;
}

void Video::onNewFrame(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (data != nullptr) {
        renderer->onNewFrame(data, width, height, pitch);
        frameCount = (frameCount + 1) % 100000U;
        isDirty = true;
    }
}

void Video::updateScreenSize(unsigned width, unsigned height) {
    videoLayout.updateScreenSize(width, height);
}

void Video::updateViewportSize(Rect viewportRect) {
    videoLayout.updateViewportSize(viewportRect);
}

void Video::updateViewportAlignment(unsigned int viewportAlignment) {
    videoLayout.updateViewportAlignment(viewportAlignment);
}

void Video::updateAspectRatioMode(unsigned int aspectRatioMode) {
    videoLayout.updateAspectRatioMode(aspectRatioMode);
    isDirty = true;
}

void Video::updateOverscanCrop(float left, float top, float right, float bottom) {
    videoLayout.updateOverscanCrop(left, top, right, bottom);
    isDirty = true;
}

void Video::updateRendererSize(unsigned int width, unsigned int height) {
    LOGD("Updating renderer size: %d x %d", width, height);
    renderer->updateRenderedResolution(width, height);
}

void Video::updateRotation(float rotation) {
    videoLayout.updateRotation(rotation);
}

Video::Video(
    RenderingOptions renderingOptions,
    ShaderManager::Config shaderConfig,
    bool bottomLeftOrigin,
    float rotation,
    bool skipDuplicateFrames,
    bool immersiveModeEnabled,
    Rect viewportRect,
    ImmersiveMode::Config immersiveModeConfig,
    unsigned int viewportAlignment,
    unsigned int aspectRatioMode,
    std::array<float, 4> overscanCrop
) :
    requestedShaderConfig(std::move(shaderConfig)),
    skipDuplicateFrames(skipDuplicateFrames),
    immersiveModeEnabled(immersiveModeEnabled),
    immersiveMode(immersiveModeConfig),
    videoLayout(bottomLeftOrigin, rotation, viewportRect, viewportAlignment, aspectRatioMode, overscanCrop) {

    printGLString("Version", GL_VERSION);
    printGLString("Vendor", GL_VENDOR);
    printGLString("Renderer", GL_RENDERER);
    printGLString("Extensions", GL_EXTENSIONS);
    initializeGLESLogCallbackIfNeeded();

    LOGI("Initializing graphics");

    glViewport(0, 0, videoLayout.getScreenWidth(), videoLayout.getScreenHeight());

    glUseProgram(0);

    initializeRenderer(renderingOptions);
}

void Video::updateShaderType(ShaderManager::Config shaderConfig) {
    std::lock_guard<std::mutex> lock(shaderConfigMutex);
    requestedShaderConfig = std::move(shaderConfig);
    isDirty = true;
}

void Video::initializeRenderer(RenderingOptions renderingOptions) {
    hardwareAccelerated = renderingOptions.hardwareAccelerated;
    isOpenGLES3 = renderingOptions.openglESVersion >= 3;
    supportsMultiPass = renderingOptions.hardwareAccelerated || isOpenGLES3;
    auto shaders = resolveShaders(requestedShaderConfig);

    if (renderingOptions.hardwareAccelerated) {
        renderer = new FramebufferRenderer(
            renderingOptions.width,
            renderingOptions.height,
            renderingOptions.useDepth,
            renderingOptions.useStencil,
            std::move(shaders)
        );
    } else {
        if (renderingOptions.openglESVersion >= 3) {
            renderer = new ImageRendererES3();
        } else {
            renderer = new ImageRendererES2();
        }
    }

    renderer->setPixelFormat(renderingOptions.pixelFormat);
    updateProgram();
}

Video::~Video() {
    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        for (const auto& entry : shadersChain) {
            if (entry.gProgram != 0) {
                glDeleteProgram(entry.gProgram);
            }
        }
        if (cropProgram != 0) {
            glDeleteProgram(cropProgram);
            cropProgram = 0;
        }
        if (cropFramebuffer != nullptr) {
            ES3Utils::deleteFramebuffer(std::move(cropFramebuffer));
        }
    }
    delete renderer;
    renderer = nullptr;
}

void Video::updateAspectRatio(float aspectRatio) {
    videoLayout.updateAspectRatio(aspectRatio);
}

} //namespace libretrodroid
