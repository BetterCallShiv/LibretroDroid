#ifndef LIBRETRODROID_VULKAN_VKPRESENTER_H
#define LIBRETRODROID_VULKAN_VKPRESENTER_H

#include "vkcontext.h"

#include <android/native_window.h>

#include <cstdint>
#include <vector>

namespace libretrodroid {

class VulkanPresenter {
public:
    enum class FrameResult {
        PRESENTED = 0,
        SKIPPED = 1,
        PARKED = 2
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
    FrameResult renderClearFrame();
    void destroy();

    bool hasWindow() const { return window != nullptr; }
    VkSurfaceKHR surface() const { return surfaceHandle; }

private:
    static constexpr uint32_t FRAME_SLOTS = 2;
    static constexpr uint64_t ACQUIRE_TIMEOUT_NS = 100000000ull;

    struct FrameSlot {
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquireSemaphore = VK_NULL_HANDLE;
        bool submitted = false;
    };

    bool createSwapchain(const char* reason);
    void destroySwapchainResources();
    bool createRenderPasses(VkFormat format);
    void destroyRenderPasses();
    void destroyDeviceObjects();
    bool waitSlot(FrameSlot& slot);
    void waitIdle();
    VkRect2D viewRectToFramebuffer(float x, float y, float width, float height) const;

    VulkanContext& context;
    ANativeWindow* window = nullptr;
    VkSurfaceKHR surfaceHandle = VK_NULL_HANDLE;
    uint32_t surfacesCreated = 0;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D swapchainExtent {0, 0};
    VkSurfaceTransformFlagBitsKHR swapchainTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    std::vector<VkImage> swapchainImages;
    std::vector<VkImageView> swapchainViews;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkSemaphore> renderDoneSemaphores;
    uint32_t swapchainsCreated = 0;

    VkFormat renderPassFormat = VK_FORMAT_UNDEFINED;
    VkRenderPass clearRenderPass = VK_NULL_HANDLE;
    VkRenderPass markerRenderPass = VK_NULL_HANDLE;

    FrameSlot slots[FRAME_SLOTS];
    bool deviceObjectsCreated = false;
    uint32_t slotIndex = 0;

    int viewWidth = 0;
    int viewHeight = 0;
    bool recreatePending = false;
    bool windowUnusable = false;
    bool fatal = false;
    uint64_t framesPresented = 0;
    uint32_t suboptimalCount = 0;
    uint32_t outOfDateCount = 0;
    uint32_t acquireTimeoutCount = 0;
};

}

#endif
