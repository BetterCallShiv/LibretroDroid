#ifndef LIBRETRODROID_VULKAN_VKPRESENTER_H
#define LIBRETRODROID_VULKAN_VKPRESENTER_H

#include "vkcontext.h"
#include "vkfilterchain.h"
#include "vkimmersive.h"
#include "vkvideo.h"

#include <android/native_window.h>

#include <cstdint>
#include <string>
#include <vector>

namespace libretrodroid {

class VulkanPresenter {
public:
    enum class FrameResult {
        PRESENTED = 0,
        SKIPPED = 1,
        PARKED = 2,
        NO_FRAME = 3
    };

    explicit VulkanPresenter(VulkanContext& context);
    ~VulkanPresenter();

    VulkanPresenter(const VulkanPresenter&) = delete;
    VulkanPresenter& operator=(const VulkanPresenter&) = delete;

    bool attachWindow(ANativeWindow* window);
    bool createDeviceObjects();
    bool checkPresentSupport();
    bool setWindowSize(int width, int height);
    void detachWindow();
    FrameResult presentFrame(
        VulkanHwRender& hwRender,
        VulkanHwRender::PresentBatch& batch,
        const VkVideoFrameParams& params,
        uint64_t stepNs
    );
    void destroy();

    bool hasWindow() const { return window != nullptr; }
    bool isFatal() const { return fatal; }
    VkSurfaceKHR surface() const { return surfaceHandle; }
    void setLowLatency(bool enabled);
    bool isMailbox() const { return swapchain != VK_NULL_HANDLE && swapchainPresentMode == VK_PRESENT_MODE_MAILBOX_KHR; }

private:
    static constexpr uint32_t FRAME_SLOTS = VulkanHwRender::SLOT_COUNT;
    static constexpr uint64_t ACQUIRE_TIMEOUT_NS = 100000000ull;
    static constexpr uint32_t PUSH_CONSTANT_FLOATS = 28;

    struct ReadbackBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
    };

    struct FrameStats {
        std::vector<uint64_t> stepNs;
        std::vector<uint64_t> acquireNs;
        std::vector<uint64_t> presentNs;
        std::vector<uint64_t> intervalNs;
        std::vector<uint64_t> proxyNs;
        int64_t lastPresentEndNs = 0;
        uint64_t gaps = 0;
        uint64_t windowStartFrame = 0;
        uint64_t skippedAtStart = 0;
    };

#ifndef NDEBUG
    void recordFrameStats(uint64_t stepNs, uint64_t acquireNs, uint64_t presentNs, VulkanHwRender& hwRender);
    void logFrameStats();
#endif
    bool createSwapchain(const char* reason);
    void destroySwapchainResources();
    bool createRenderPass(VkFormat format);
    bool createPipeline();
    void destroyRenderPass();
    void destroyDeviceObjects();
    void waitIdle();
    FrameResult consume(VulkanHwRender& hwRender, VulkanHwRender::PresentBatch& batch, FrameResult result);
    void fillPushConstants(const VkVideoFrameParams& params, float* out) const;

    bool readbackRequested(const VulkanHwRender::PresentBatch& batch) const;
    bool createReadbackBuffer(VkDeviceSize size, ReadbackBuffer& out);
    void destroyReadbackBuffer(ReadbackBuffer& buffer);
    bool recordCoreReadback(VkCommandBuffer commandBuffer, const VulkanHwRender::PresentImage& image, ReadbackBuffer& out);
    bool recordSwapchainReadback(VkCommandBuffer commandBuffer, VkImage image, ReadbackBuffer& out);
    void writeReadback(ReadbackBuffer& buffer, const char* name);

    VulkanContext& context;
    ANativeWindow* window = nullptr;
    VkSurfaceKHR surfaceHandle = VK_NULL_HANDLE;
    uint32_t surfacesCreated = 0;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D swapchainExtent {0, 0};
    VkSurfaceTransformFlagBitsKHR swapchainTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    bool swapchainTransferSrc = false;
    VkPresentModeKHR swapchainPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t swapchainImageRequest = 0;
    std::vector<VkImage> swapchainImages;
    std::vector<VkImageView> swapchainViews;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkSemaphore> renderDoneSemaphores;
    uint32_t swapchainsCreated = 0;

    VkFormat renderPassFormat = VK_FORMAT_UNDEFINED;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;

    VkSemaphore acquireSemaphores[FRAME_SLOTS] {};
    VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSets[FRAME_SLOTS] {};
    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler linearSampler = VK_NULL_HANDLE;
    VkShaderModule vertexShader = VK_NULL_HANDLE;
    VkShaderModule fragmentShader = VK_NULL_HANDLE;
    bool deviceObjectsCreated = false;
    VkFilterChain filterChain;
    VkImmersiveMode immersive;
    uint64_t renderPassGeneration = 0;

    int viewWidth = 0;
    int viewHeight = 0;
    bool recreatePending = false;
    bool lowLatencyRequested = false;
    bool windowUnusable = false;
    bool fatal = false;
    uint64_t framesPresented = 0;
    uint64_t framesSkipped = 0;
    uint32_t suboptimalCount = 0;
    uint32_t outOfDateCount = 0;
    uint32_t acquireTimeoutCount = 0;
    uint64_t acquireAttempts = 0;
    uint32_t forcedOutOfDateCount = 0;
    uint64_t descriptorWrites = 0;
#ifndef NDEBUG
    bool debugForceOutOfDate = false;
#else
    static constexpr bool debugForceOutOfDate = false;
#endif
#ifndef NDEBUG
    bool debugSwapchainFail = false;
    bool debugNoPresentSecond = false;
#endif
    bool debugPresentModeSet = false;
    VkPresentModeKHR debugPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    int debugImageCount = 0;
    FrameStats stats;

    int64_t readbackFrame = -1;
    bool readbackDone = false;
};

}

#endif
