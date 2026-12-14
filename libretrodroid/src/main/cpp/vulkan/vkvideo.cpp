#include "vkvideo.h"
#include "vkloader.h"

namespace libretrodroid {

VkVideo::VkVideo(
    ShaderManager::Config shaderConfig,
    float rotation,
    Rect viewportRect,
    unsigned int viewportAlignment,
    unsigned int aspectRatioMode,
    std::array<float, 4> overscanCrop,
    bool immersiveMode,
    ImmersiveMode::Config immersiveConfig
) :
    videoLayout(false, rotation, viewportRect, viewportAlignment, aspectRatioMode, overscanCrop),
    immersiveMode(immersiveMode),
    immersiveConfig(immersiveConfig) {
    resolveShader(shaderConfig);
}

void VkVideo::resolveShader(const ShaderManager::Config& config) {
    ShaderManager::Config resolved { ShaderManager::Type::SHADER_DEFAULT, { } };
    linearFilter = ShaderManager::getShader(resolved).linearTexture;
    shaderConfig = std::make_shared<const ShaderManager::Config>(config);
    shaderRevision++;
    VKLOGI(
        "vkvideo: shader type %d with %zu params requested (revision %llu)",
        static_cast<int>(config.type),
        config.params.size(),
        static_cast<unsigned long long>(shaderRevision)
    );
}

void VkVideo::updateAspectRatio(float aspectRatio) {
    videoLayout.updateAspectRatio(aspectRatio);
}

void VkVideo::updateAspectRatioMode(unsigned int aspectRatioMode) {
    videoLayout.updateAspectRatioMode(aspectRatioMode);
}

void VkVideo::updateOverscanCrop(float left, float top, float right, float bottom) {
    videoLayout.updateOverscanCrop(left, top, right, bottom);
}

void VkVideo::updateScreenSize(unsigned screenWidth, unsigned screenHeight) {
    videoLayout.updateScreenSize(screenWidth, screenHeight);
}

void VkVideo::updateViewportSize(Rect viewportRect) {
    videoLayout.updateViewportSize(viewportRect);
}

void VkVideo::updateViewportAlignment(unsigned int viewportAlignment) {
    videoLayout.updateViewportAlignment(viewportAlignment);
}

void VkVideo::updateRendererSize(unsigned width, unsigned height) {
    VKLOGI("vkvideo: game geometry %ux%u", width, height);
}

void VkVideo::updateRotation(float rotation) {
    videoLayout.updateRotation(rotation);
}

void VkVideo::updateShaderType(ShaderManager::Config shaderConfig) {
    resolveShader(shaderConfig);
}

VkVideoFrameParams VkVideo::frameParams() {
    VkVideoFrameParams params;
    params.positions = videoLayout.getForegroundVertices();
    params.texCoords = videoLayout.getTextureCoordinates();
    params.linearFilter = linearFilter;
    params.framebufferPositions = videoLayout.getFramebufferVertices();
    params.fullTexCoords = videoLayout.getFullTextureCoordinates();
    params.renderedBounds = videoLayout.getRenderedViewportBounds();
    params.screenWidth = videoLayout.getScreenWidth();
    params.screenHeight = videoLayout.getScreenHeight();
    params.overscanCrop = videoLayout.hasOverscanCrop();
    params.activeWidthFraction = videoLayout.getActiveWidthFraction();
    params.activeHeightFraction = videoLayout.getActiveHeightFraction();
    params.shaderConfig = shaderConfig;
    params.shaderRevision = shaderRevision;
    params.immersiveMode = immersiveMode;
    params.immersiveConfig = immersiveConfig;
    params.backgroundPositions = videoLayout.getBackgroundVertices();
    params.foregroundBounds = videoLayout.getRelativeForegroundBounds();
    return params;
}

}
