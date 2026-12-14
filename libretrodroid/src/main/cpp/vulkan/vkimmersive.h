#ifndef LIBRETRODROID_VULKAN_VKIMMERSIVE_H
#define LIBRETRODROID_VULKAN_VKIMMERSIVE_H

#include "vkcontext.h"
#include "vkvideo.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace libretrodroid {

class VkImmersiveMode {
public:
    static constexpr uint32_t PUSH_CONSTANT_FLOATS = 20;

    explicit VkImmersiveMode(VulkanContext& context);
    ~VkImmersiveMode();

    VkImmersiveMode(const VkImmersiveMode&) = delete;
    VkImmersiveMode& operator=(const VkImmersiveMode&) = delete;

    bool prepare(
        const VkVideoFrameParams& params,
        uint32_t frameSlots,
        VkRenderPass finalRenderPass,
        uint64_t finalRenderPassGeneration
    );
    void recordOffscreen(
        VkCommandBuffer commandBuffer,
        uint32_t slot,
        VkImageView sourceView,
        VkImageLayout sourceLayout,
        bool sourceLinear,
        const VkVideoFrameParams& params
    );
    void recordBackground(
        VkCommandBuffer commandBuffer,
        uint32_t slot,
        const float* finalTransform,
        const VkVideoFrameParams& params,
        VkExtent2D extent
    );
    void destroy();
    uint64_t descriptorWriteCount() const { return descriptorWrites; }

private:
    static constexpr uint32_t TARGET_COUNT = 4;
    static constexpr uint32_t SETS_PER_SLOT = 4;

    struct Target {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
    };

    bool build(const ImmersiveMode::Config& config, uint32_t frameSlots);
    bool createRenderPass();
    bool createTarget(Target& target);
    void destroyTarget(Target& target);
    bool createModule(const std::vector<uint32_t>& code, VkShaderModule& out);
    bool createPipeline(VkShaderModule fragment, VkRenderPass renderPass, VkPipeline& out);
    bool findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wanted, uint32_t& out) const;
    std::string blurFragmentSource() const;
    void writeSet(VkDescriptorSet set, VkImageView view, VkImageLayout layout, VkSampler sampler, VkImageView secondView, VkSampler secondSampler);
    void draw(
        VkCommandBuffer commandBuffer,
        VkPipeline pipeline,
        VkDescriptorSet set,
        const float* transform,
        const std::array<float, 12>& positions,
        const float* fragmentParams,
        VkExtent2D extent
    );
    void drawOffscreen(
        VkCommandBuffer commandBuffer,
        uint32_t targetIndex,
        VkPipeline pipeline,
        VkDescriptorSet set,
        const std::array<float, 12>& positions,
        const float* fragmentParams
    );
    void waitIdle();

    VulkanContext& context;
    bool built = false;
    bool buildFailed = false;
    uint32_t slots = 0;
    int downscaledWidth = 8;
    int downscaledHeight = 8;
    int blurMaskSize = 5;
    float blurBrightness = 0.5F;
    int blurSkipUpdate = 2;
    float blendFactor = 0.1F;

    VkRenderPass offscreenRenderPass = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> descriptorSets;
    VkSampler linearSampler = VK_NULL_HANDLE;
    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler mirrorSampler = VK_NULL_HANDLE;
    VkShaderModule vertexModule = VK_NULL_HANDLE;
    VkShaderModule blendModule = VK_NULL_HANDLE;
    VkShaderModule blurModule = VK_NULL_HANDLE;
    VkShaderModule displayModule = VK_NULL_HANDLE;
    VkPipeline blendPipeline = VK_NULL_HANDLE;
    VkPipeline blurPipeline = VK_NULL_HANDLE;
    VkPipeline displayPipeline = VK_NULL_HANDLE;
    VkRenderPass finalPass = VK_NULL_HANDLE;
    uint64_t finalPassGeneration = 0;
    std::array<Target, TARGET_COUNT> targets {};
    bool targetsCleared = false;
    int blendWriteIndex = 0;
    int blendCurrent = 0;
    uint64_t descriptorWrites = 0;
};

}

#endif
