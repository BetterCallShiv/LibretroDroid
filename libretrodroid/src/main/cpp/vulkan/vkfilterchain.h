#ifndef LIBRETRODROID_VULKAN_VKFILTERCHAIN_H
#define LIBRETRODROID_VULKAN_VKFILTERCHAIN_H

#include "vkcontext.h"
#include "vkshadercompiler.h"
#include "vkvideo.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace libretrodroid {

class VkFilterChain {
public:
    static constexpr uint32_t MAX_PASSES = 12;
    static constexpr uint32_t SETS_PER_SLOT = MAX_PASSES + 1;
    static constexpr uint32_t HISTORY_SET = MAX_PASSES;
    static constexpr uint32_t PUSH_CONSTANT_FLOATS = 28;

    struct Frame {
        uint32_t slot = 0;
        VkImageView sourceView = VK_NULL_HANDLE;
        VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        const VkVideoFrameParams* params = nullptr;
        const float* finalTransform = nullptr;
        VkExtent2D swapchainExtent {0, 0};
        uint32_t frameCount = 0;
        bool newFrame = true;
    };

    explicit VkFilterChain(VulkanContext& context);
    ~VkFilterChain();

    VkFilterChain(const VkFilterChain&) = delete;
    VkFilterChain& operator=(const VkFilterChain&) = delete;

    static bool wanted(const VkVideoFrameParams& params);

    bool createDeviceObjects(uint32_t frameSlots);
    void destroy();
    bool prepare(
        const VkVideoFrameParams& params,
        uint32_t sourceWidth,
        uint32_t sourceHeight,
        VkRenderPass finalRenderPass,
        uint64_t finalRenderPassGeneration
    );
    void recordOffscreen(VkCommandBuffer commandBuffer, const Frame& frame);
    void recordFinal(VkCommandBuffer commandBuffer, const Frame& frame);
    void release();
    uint64_t descriptorWriteCount() const { return descriptorWrites; }
    bool sourceLinear() const { return linearTexture; }

private:
    struct Target {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    struct Pass {
        ShaderManager::Pass source;
        VkShaderModule vertex = VK_NULL_HANDLE;
        VkShaderModule fragment = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        Target target;
    };

    struct UniformBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t* mapped = nullptr;
    };

    bool buildChain(const ShaderManager::Chain& chain);
    void destroyChain();
    bool createPipeline(Pass& pass, VkRenderPass renderPass);
    void destroyTargets();
    bool createTargets(
        uint32_t baseWidth,
        uint32_t baseHeight,
        uint32_t viewportWidth,
        uint32_t viewportHeight,
        bool cropPrepass
    );
    void destroyPass(Pass& pass);
    bool compilePass(Pass& pass, size_t index);
    void recordCropPrepass(VkCommandBuffer commandBuffer, const Frame& frame);
    bool createHistory(uint32_t width, uint32_t height);
    void destroyHistory();
    void recordHistory(VkCommandBuffer commandBuffer, const Frame& frame);
    bool createTarget(Target& target, uint32_t width, uint32_t height, bool floatingPoint);
    void destroyTarget(Target& target);
    bool createOffscreenRenderPass(VkFormat format, VkRenderPass& out);
    bool findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wanted, uint32_t& out) const;
    void waitIdle();
    void computeSizes(
        const VkVideoFrameParams& params,
        uint32_t sourceWidth,
        uint32_t sourceHeight,
        uint32_t& baseWidth,
        uint32_t& baseHeight,
        uint32_t& viewportWidth,
        uint32_t& viewportHeight,
        float& finalOutWidth,
        float& finalOutHeight
    ) const;
    void recordPass(VkCommandBuffer commandBuffer, const Frame& frame, uint32_t index, bool last);

    VulkanContext& context;
    uint32_t slots = 0;
    bool deviceObjectsCreated = false;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> descriptorSets;
    std::vector<UniformBuffer> uniformBuffers;
    VkDeviceSize uniformStride = 0;
    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler linearSampler = VK_NULL_HANDLE;
    VkRenderPass offscreenRenderPassUnorm = VK_NULL_HANDLE;
    VkRenderPass offscreenRenderPassFloat = VK_NULL_HANDLE;
    bool floatTargetsSupported = false;
    uint32_t maxTargetDimension = 2560;

    std::vector<Pass> passes;
    Pass cropPass;
    Pass historyPass;
    std::array<Target, 2> history {};
    uint32_t historySourceWidth = 0;
    uint32_t historySourceHeight = 0;
    uint32_t historyLatest = 0;
    uint32_t historyFrames = 0;
    VkImageView framePrevView = VK_NULL_HANDLE;
    VkImageLayout framePrevLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool linearTexture = true;
    bool hasMixFramesPrefix = false;
    bool usesPrevFrame = false;
    uint64_t builtRevision = 0;
    bool buildFailed = false;
    VkRenderPass finalPass = VK_NULL_HANDLE;
    uint64_t finalPassGeneration = 0;
    uint32_t targetBaseWidth = 0;
    uint32_t targetBaseHeight = 0;
    uint32_t targetViewportWidth = 0;
    uint32_t targetViewportHeight = 0;
    bool targetCropPrepass = false;
    bool targetsReady = false;

    uint32_t frameSourceWidth = 0;
    uint32_t frameSourceHeight = 0;
    uint32_t frameBaseWidth = 0;
    uint32_t frameBaseHeight = 0;
    bool frameCropped = false;
    bool frameCropPrepass = false;
    float frameOutWidth = 1.0F;
    float frameOutHeight = 1.0F;
    uint64_t descriptorWrites = 0;
};

}

#endif
