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

#ifndef LIBRETRODROID_VIDEO_H
#define LIBRETRODROID_VIDEO_H

#include <GLES2/gl2.h>
#include <optional>
#include <array>
#include <atomic>
#include <mutex>

#include "renderers/renderer.h"
#include "renderers/es3/es3utils.h"
#include "shadermanager.h"
#include "utils/rect.h"
#include "immersivemode.h"
#include "videolayout.h"

namespace libretrodroid {

class Video {
public:

    struct RenderingOptions {
        bool hardwareAccelerated = false;
        unsigned int width;
        unsigned int height;
        bool useDepth;
        bool useStencil;
        int openglESVersion;
        int pixelFormat;
    };

    struct ShaderChainEntry {
        GLint gProgram = 0;
        GLint gvPositionHandle = 0;
        GLint gvCoordinateHandle = 0;
        GLint gTextureHandle = 0;
        GLint gPreviousPassTextureHandle = 0;
        GLint gPassPrev2TextureHandle = -1;
        GLint gPrevFrameTextureHandle = -1;
        GLint gScreenDensityHandle = 0;
        GLint gTextureSizeHandle = 0;
        GLint gOutputSizeHandle = -1;
        GLint gPreviousPassSizeHandle = -1;
        GLint gFrameCountHandle = -1;
    };

    Video(
        RenderingOptions renderingOptions,
        ShaderManager::Config shaderConfig,
        bool bottomLeftOrigin,
        float rotation,
        bool skipDuplicateFrames,
        bool immersiveMode,
        Rect viewportRect,
        ImmersiveMode::Config immersiveModeConfig,
        unsigned int viewportAlignment,
        unsigned int aspectRatioMode = ASPECT_RATIO_ORIGINAL,
        std::array<float, 4> overscanCrop = { 0.0F, 0.0F, 0.0F, 0.0F }
    );

    ~Video();

    VideoLayout& getLayout() { return videoLayout; }

    void updateAspectRatio(float aspectRatio);
    void updateAspectRatioMode(unsigned int aspectRatioMode);
    void updateOverscanCrop(float left, float top, float right, float bottom);
    void updateScreenSize(unsigned screenWidth, unsigned screenHeight);
    void updateViewportSize(Rect viewportRect);
    void updateViewportAlignment(unsigned int viewportAlignment);
    void updateRendererSize(unsigned width, unsigned height);
    void updateRotation(float rotation);
    void updateShaderType(ShaderManager::Config shaderConfig);

    void renderFrame(bool forceRender = false);

    void onNewFrame(const void *data, unsigned width, unsigned height, size_t pitch);

    uintptr_t getCurrentFramebuffer() {
        return renderer->getFramebuffer();
    };

    bool rendersInVideoCallback() {
        return renderer->rendersInVideoCallback();
    }

    bool isHardwareAccelerated() const {
        return hardwareAccelerated;
    }

    bool isGLES3() const {
        return isOpenGLES3;
    }

private:
    ShaderManager::Chain resolveShaders(const ShaderManager::Config& config) const;
    void updateProgram();
    bool renderCropPrepass(unsigned int croppedWidth, unsigned int croppedHeight);

    float getScreenDensity();
    float getTextureWidth();
    float getTextureHeight();

    void initializeRenderer(RenderingOptions renderingOptions);

private:
    ShaderManager::Config requestedShaderConfig = ShaderManager::Config {
        ShaderManager::Type::SHADER_DEFAULT
    };
    std::optional<ShaderManager::Config> loadedShaderType = std::nullopt;
    std::mutex shaderConfigMutex;

    std::atomic<bool> isDirty { false };
    bool skipDuplicateFrames = false;
    bool hardwareAccelerated = false;
    bool supportsMultiPass = false;
    bool isOpenGLES3 = false;
    unsigned int frameCount = 0;

    std::vector<ShaderChainEntry> shadersChain;
    bool loadedChainLinearTexture = false;
    bool loadedHasMixFramesPrefix = false;

    GLint cropProgram = 0;
    GLint cropPositionHandle = -1;
    GLint cropCoordinateHandle = -1;
    GLint cropTextureHandle = -1;
    std::unique_ptr<ES3Utils::Framebuffer> cropFramebuffer = nullptr;
    bool cropFramebufferLinear = false;

    bool immersiveModeEnabled = false;
    ImmersiveMode immersiveMode;
    VideoLayout videoLayout;

    Renderer* renderer;
};

}

#endif //LIBRETRODROID_VIDEO_H
