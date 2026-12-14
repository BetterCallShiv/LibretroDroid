#ifndef LIBRETRODROID_VULKAN_VKVIDEO_H
#define LIBRETRODROID_VULKAN_VKVIDEO_H

#include "../immersivemode.h"
#include "../shadermanager.h"
#include "../videolayout.h"
#include "../utils/rect.h"

#include <array>
#include <cstdint>
#include <memory>

namespace libretrodroid {

struct VkVideoFrameParams {
    std::array<float, 12> positions {};
    std::array<float, 12> texCoords {};
    bool linearFilter = true;
    std::array<float, 12> framebufferPositions {};
    std::array<float, 12> fullTexCoords {};
    std::array<float, 4> renderedBounds {};
    int screenWidth = 0;
    int screenHeight = 0;
    bool overscanCrop = false;
    float activeWidthFraction = 1.0F;
    float activeHeightFraction = 1.0F;
    std::shared_ptr<const ShaderManager::Config> shaderConfig;
    uint64_t shaderRevision = 0;
    bool immersiveMode = false;
    ImmersiveMode::Config immersiveConfig {};
    std::array<float, 12> backgroundPositions {};
    std::array<float, 4> foregroundBounds {};
};

class VkVideo {
public:
    VkVideo(
        ShaderManager::Config shaderConfig,
        float rotation,
        Rect viewportRect,
        unsigned int viewportAlignment,
        unsigned int aspectRatioMode,
        std::array<float, 4> overscanCrop,
        bool immersiveMode,
        ImmersiveMode::Config immersiveConfig
    );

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

    VkVideoFrameParams frameParams();

private:
    void resolveShader(const ShaderManager::Config& shaderConfig);

    VideoLayout videoLayout;
    bool linearFilter = true;
    std::shared_ptr<const ShaderManager::Config> shaderConfig;
    uint64_t shaderRevision = 0;
    bool immersiveMode = false;
    ImmersiveMode::Config immersiveConfig {};
};

}

#endif
