#ifndef LIBRETRODROID_VULKAN_VKCONTEXT_H
#define LIBRETRODROID_VULKAN_VKCONTEXT_H

#include "vkloader.h"

#include <libretro_vulkan.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace libretrodroid {

namespace VkLockOrder {

enum Lock : uint32_t {
    CORE = 1u << 0,
    QUEUE = 1u << 1,
    SLOT = 1u << 2,
};

void acquired(Lock lock);
void released(Lock lock);
void beforeFenceWait(const char* where);
void beforeCoreCall(const char* where);
uint32_t violations();

class ScopedCoreLock {
public:
    explicit ScopedCoreLock(bool active) : active(active) {
        if (active) {
            acquired(CORE);
        }
    }
    ~ScopedCoreLock() {
        if (active) {
            released(CORE);
        }
    }
    ScopedCoreLock(const ScopedCoreLock&) = delete;
    ScopedCoreLock& operator=(const ScopedCoreLock&) = delete;

private:
    bool active;
};

}

class VulkanHwRender;

class VulkanContext {
public:
    VulkanContext() = default;
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    bool createInstance();
    bool createInstance(
        const struct retro_hw_render_context_negotiation_interface_vulkan* negotiation,
        unsigned maxNegotiationVersion
    );
    bool createDevice(VkSurfaceKHR surface);
    bool createHwRender();
    VulkanHwRender* hwRender() const { return hwRenderer.get(); }
    void destroyCoreDeviceResources();
    void destroy();

    bool isInstanceAlive() const { return instanceAlive; }
    bool isDeviceAlive() const { return deviceAlive; }
    bool isDeviceCreatedByCore() const { return deviceCreatedByCore; }

    const VkInstanceFns& instance() const { return instanceFns; }
    const VkDeviceFns& device() const { return deviceFns; }
    VkPhysicalDevice physicalDevice() const { return gpu; }
    uint32_t queueFamilyIndex() const { return queueFamily; }
    VkQueue queue() const { return graphicsQueue; }
    std::mutex& queueMutex() { return queueLock; }

private:
    struct InstanceRequest {
        std::vector<std::string> extensions;
        std::vector<std::string> layers;
        bool debugUtils = false;
    };

    static VkInstance createInstanceWrapper(void* opaque, const VkInstanceCreateInfo* createInfo);
    static VkDevice createDeviceWrapper(VkPhysicalDevice gpu, void* opaque, const VkDeviceCreateInfo* createInfo);

    bool prepareInstanceRequest();
    VkApplicationInfo makeApplicationInfo();
    VkInstance createInstanceDirect(const VkApplicationInfo& applicationInfo);
    VkInstance createInstanceFromCore(const VkApplicationInfo& applicationInfo);
    VkInstance callCreateInstance(const VkInstanceCreateInfo& coreInfo);
    bool finishInstance(VkInstance handle);
    void destroyUnownedInstance(VkInstance handle);

    bool pickPhysicalDevice();
    void logQueueFamilies(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface);
    bool deviceSupportsSwapchain(VkPhysicalDevice physicalDevice);
    bool createDeviceDirect(VkSurfaceKHR surface);
    bool createDeviceFromCore(VkSurfaceKHR surface);
    bool callCoreCreateDevice(VkPhysicalDevice requestedGpu, VkSurfaceKHR surface, struct retro_vulkan_context& out);
    bool adoptCoreDevice(const struct retro_vulkan_context& coreContext, bool corePickedGpu, VkSurfaceKHR surface);
    bool finishDevice(VkDevice handle);
    void releaseFailedCoreDevice(VkDevice handle);
    bool isCpuDevice(VkPhysicalDevice physicalDevice);
    void destroyHwRender();
    void destroyDevice();
    void destroyInstance();

    std::unique_ptr<VulkanHwRender> hwRenderer;

    VkInstanceFns instanceFns;
    VkDeviceFns deviceFns;
#ifndef NDEBUG
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroyDebugMessenger = nullptr;
#endif
    const struct retro_hw_render_context_negotiation_interface_vulkan* negotiation = nullptr;
    unsigned negotiationVersion = 0;
    bool ignoreCoreDevice = false;
    bool forceCpuDevice = false;
    InstanceRequest instanceRequest;
    uint32_t requestedApiVersion = VK_API_VERSION_1_0;
    VkInstance wrapperInstance = VK_NULL_HANDLE;
    uint32_t wrapperApiVersion = VK_API_VERSION_1_0;
    bool wrapperGpdp2 = false;
    bool wrapperDebugUtils = false;
    VkDevice wrapperDevice = VK_NULL_HANDLE;
    VkResult wrapperDeviceResult = VK_SUCCESS;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    std::mutex queueLock;
    bool instanceAlive = false;
    bool deviceAlive = false;
    bool deviceCreatedByCore = false;
};

class VulkanHwRender {
public:
    static constexpr uint32_t SLOT_COUNT = 2;

    explicit VulkanHwRender(VulkanContext& context);
    ~VulkanHwRender();

    VulkanHwRender(const VulkanHwRender&) = delete;
    VulkanHwRender& operator=(const VulkanHwRender&) = delete;

    bool create();
    void destroy();

    const struct retro_hw_render_interface* hwRenderInterface() const {
        return reinterpret_cast<const struct retro_hw_render_interface*>(&iface);
    }
    bool beginSlot();
    void endSlot();
    void onVideoRefresh(bool valid, bool softwareFrame);
    bool isDeviceLost() const { return deviceLost.load(std::memory_order_acquire); }
    void logCounters(const char* when);

private:
    struct Slot {
        VkFence fence = VK_NULL_HANDLE;
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        bool submitted = false;
        uint64_t fenceResets = 0;
        uint64_t fenceSubmits = 0;
        std::mutex mutex;
    };

    struct Counters {
        std::atomic<uint64_t> slotsBegun {0};
        std::atomic<uint64_t> submits {0};
        std::atomic<uint64_t> setImageCalls {0};
        std::atomic<uint64_t> validFrames {0};
        std::atomic<uint64_t> dupeFrames {0};
        std::atomic<uint64_t> softwareFrames {0};
        std::atomic<uint64_t> semaphoresReceived {0};
        std::atomic<uint64_t> semaphoresWaited {0};
        std::atomic<uint64_t> semaphoresSkipped {0};
        std::atomic<uint64_t> commandBuffersReceived {0};
        std::atomic<uint64_t> commandBuffersSubmitted {0};
        std::atomic<uint64_t> commandBuffersDropped {0};
        std::atomic<uint64_t> signalSemaphoresReceived {0};
        std::atomic<uint64_t> signalSemaphoresSignaled {0};
        std::atomic<uint64_t> ownershipAcquires {0};
        std::atomic<uint64_t> ownershipReleases {0};
        std::atomic<uint64_t> lockQueueCalls {0};
        std::atomic<uint64_t> unlockQueueCalls {0};
        std::atomic<uint64_t> waitSyncIndexCalls {0};
        std::atomic<uint64_t> waitSyncIndexOtherThread {0};
        std::atomic<uint64_t> setCallsOtherThread {0};
    };

    struct OwnershipTransfer {
        bool needed = false;
        VkImage image = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageSubresourceRange range {};
        uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED;
    };

    static void setImage(void* handle, const struct retro_vulkan_image* image, uint32_t numSemaphores,
                         const VkSemaphore* semaphores, uint32_t srcQueueFamily);
    static uint32_t getSyncIndex(void* handle);
    static uint32_t getSyncIndexMask(void* handle);
    static void setCommandBuffers(void* handle, uint32_t numCommandBuffers, const VkCommandBuffer* commandBuffers);
    static void waitSyncIndex(void* handle);
    static void lockQueue(void* handle);
    static void unlockQueue(void* handle);
    static void setSignalSemaphore(void* handle, VkSemaphore semaphore);

    bool waitFence(VkFence fence, const char* where);
    void markDeviceLost(const char* reason);
    bool recordOwnershipTransfer(Slot& slot, const OwnershipTransfer& transfer);
    void noteCallerThread();
    void clearBatchLocked();

    VulkanContext& context;
    struct retro_hw_render_interface_vulkan iface {};
    Slot slots[SLOT_COUNT];
    std::atomic<uint32_t> currentSlot {SLOT_COUNT - 1};
    std::atomic<bool> deviceLost {false};
    std::atomic<bool> created {false};
    std::atomic<std::thread::id> runThread {};
    Counters counters;

    std::mutex stateMutex;
    bool imageSet = false;
    struct retro_vulkan_image image {};
    uint32_t imageSrcFamily = VK_QUEUE_FAMILY_IGNORED;
    std::vector<VkSemaphore> pendingSemaphores;
    bool commandBuffersSet = false;
    std::vector<VkCommandBuffer> pendingCommandBuffers;
    bool signalSemaphoreSet = false;
    VkSemaphore pendingSignalSemaphore = VK_NULL_HANDLE;
    bool loggedValidWithoutImage = false;
    bool loggedSoftwareFrame = false;

    std::vector<VkSemaphore> batchWaitSemaphores;
    std::vector<VkPipelineStageFlags> batchWaitStages;
    std::vector<VkCommandBuffer> batchCommandBuffers;
    std::vector<VkSemaphore> batchSignalSemaphores;
    OwnershipTransfer batchTransfer;
};

}

#endif
