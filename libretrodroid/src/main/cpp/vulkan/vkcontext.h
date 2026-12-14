#ifndef LIBRETRODROID_VULKAN_VKCONTEXT_H
#define LIBRETRODROID_VULKAN_VKCONTEXT_H

#include "vkloader.h"

#include <libretro_vulkan.h>

#include <atomic>
#include <condition_variable>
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
void beforeAcquireOrPresent(const char* where);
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
        bool syncValidation = false;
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
    VkResult waitDeviceIdle();
    void destroyDevice();
    void destroyInstance();

    std::unique_ptr<VulkanHwRender> hwRenderer;

    VkInstanceFns instanceFns;
    VkDeviceFns deviceFns;
#ifndef NDEBUG
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroyDebugMessenger = nullptr;
    bool debugHangIdle = false;
#endif
    const struct retro_hw_render_context_negotiation_interface_vulkan* negotiation = nullptr;
    unsigned negotiationVersion = 0;
#ifndef NDEBUG
    bool ignoreCoreDevice = false;
    bool forceCpuDevice = false;
    bool syncValidationRequested = false;
#else
    static constexpr bool ignoreCoreDevice = false;
    static constexpr bool forceCpuDevice = false;
#endif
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

    struct OwnershipTransfer {
        bool needed = false;
        VkImage image = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageSubresourceRange range {};
        uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED;
    };

    struct PresentImage {
        bool set = false;
        struct retro_vulkan_image image {};
        unsigned width = 0;
        unsigned height = 0;
        bool foreignFamily = false;
    };

    struct PresentBatch {
        bool pending = false;
        uint32_t slot = 0;
        bool newFrame = false;
        bool skipDraw = false;
        PresentImage image;
        std::vector<VkSemaphore> waits;
        std::vector<VkPipelineStageFlags> waitStages;
        std::vector<VkCommandBuffer> commandBuffers;
        std::vector<VkSemaphore> signals;
        OwnershipTransfer transfer;
    };

    explicit VulkanHwRender(VulkanContext& context);
    ~VulkanHwRender();

    VulkanHwRender(const VulkanHwRender&) = delete;
    VulkanHwRender& operator=(const VulkanHwRender&) = delete;

    bool create();
    void destroy();
    void quiesce();

    const struct retro_hw_render_interface* hwRenderInterface() const {
        return reinterpret_cast<const struct retro_hw_render_interface*>(&iface);
    }
    bool beginSlot();
    void endSlot(bool deferPresent = false);
    void onVideoRefresh(bool valid, bool softwareFrame, unsigned width, unsigned height);
    bool takePresentBatch(PresentBatch& out);
    VkCommandBuffer beginPresentCommands(const PresentBatch& batch);
    void recordOwnershipAcquire(VkCommandBuffer commandBuffer, const OwnershipTransfer& transfer, VkPipelineStageFlags dstStage);
    void recordOwnershipRelease(VkCommandBuffer commandBuffer, const OwnershipTransfer& transfer, VkPipelineStageFlags srcStage);
    VkResult submitPresentBatch(
        PresentBatch& batch,
        VkCommandBuffer frontendCommands,
        VkSemaphore acquireSemaphore,
        VkSemaphore renderDone,
        VkPipelineStageFlags coreWaitStage,
        const VkPresentInfoKHR* presentInfo,
        VkResult* presentResult
    );
    void submitConsumeOnly(PresentBatch& batch);
    bool waitPresentFence(const PresentBatch& batch);
    bool isDeviceLost() const { return deviceLost.load(std::memory_order_acquire); }
    bool isSessionFailed() const { return failureReason.load(std::memory_order_acquire) != nullptr; }
    const char* sessionFailureReason() const;
    bool hasRunFrames() const { return counters.slotsBegun.load(std::memory_order_acquire) > 0; }
    void markDeviceLost(const char* reason);
    void markSessionFailed(const char* reason);
#ifndef NDEBUG
    void logCounters(const char* when);
#endif
    bool debugForceTwoFrames() const { return debugTwoFrames; }
    unsigned debugFrameSpeed() const { return debugSpeed; }
    uint64_t lastPresentCallNs() const { return presentCallNs; }
    void debugTagInput(int64_t eventNs);
    void debugMarkInputRead();
    bool debugTakeInputRead(int64_t& eventNs, int64_t& readNs);

private:
    struct Slot {
        VkFence fence = VK_NULL_HANDLE;
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        bool submitted = false;
        uint64_t fenceResets = 0;
        uint64_t fenceSubmits = 0;
        bool presentPending = false;
        uint32_t fenceWaiters = 0;
        std::mutex mutex;
        std::condition_variable presentDone;
        std::condition_variable waitersDone;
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
        std::atomic<uint64_t> deferredPresents {0};
        std::atomic<uint64_t> presentSubmits {0};
        std::atomic<uint64_t> consumeOnlySubmits {0};
        std::atomic<uint64_t> waitSyncIndexPresentPending {0};
        std::atomic<uint64_t> resetWaitsForFenceWaiters {0};
        std::atomic<uint64_t> syncIndexChanges {0};
        std::atomic<uint64_t> waitSyncIndexBlocked {0};
        std::atomic<uint64_t> fakeDupes {0};
        std::atomic<uint64_t> fakeDupesRefused {0};
        std::atomic<uint64_t> dupesSkippedForTransfer {0};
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
    bool debugStallStep();
    bool recordOwnershipTransfer(Slot& slot, const OwnershipTransfer& transfer);
    VkResult submitSlot(
        PresentBatch& batch,
        const std::vector<VkCommandBuffer>& commandBuffers,
        const std::vector<VkSemaphore>& extraWaits,
        const std::vector<VkPipelineStageFlags>& extraWaitStages,
        const std::vector<VkSemaphore>& extraSignals,
        const VkPresentInfoKHR* presentInfo,
        VkResult* presentResult
    );
    void finishPresentPending(Slot& slot);
    void noteCallerThread();
    void clearBatchLocked();

    VulkanContext& context;
    struct retro_hw_render_interface_vulkan iface {};
    Slot slots[SLOT_COUNT];
    std::atomic<uint32_t> currentSlot {SLOT_COUNT - 1};
    std::atomic<bool> deviceLost {false};
    std::atomic<const char*> failureReason {nullptr};
    std::atomic<bool> created {false};
    std::atomic<std::thread::id> runThread {};
    Counters counters;
    bool debugTwoFrames = false;
    unsigned debugSpeed = 1;
#ifndef NDEBUG
    bool debugSlowRun = false;
    bool debugLongRun = false;
    bool debugForceLost = false;
    bool debugSubmitLost = false;
    unsigned debugStallMs = 0;
    bool debugStallArmed = false;
    std::atomic<int64_t> debugStallUntilNs {0};
    bool debugFakeDupes = false;
    std::atomic<int64_t> debugInputPending {0};
    std::atomic<int64_t> debugInputRead {0};
    std::atomic<int64_t> debugInputReadAt {0};
    uint32_t debugInputTags = 0;
#endif
    uint64_t debugValidFrames = 0;
    uint64_t presentCallNs = 0;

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
    bool batchNewFrame = false;
    PresentImage drawImage;
    PresentBatch deferredBatch;
};

}

#endif
