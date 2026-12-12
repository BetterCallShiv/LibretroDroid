#ifndef LIBRETRODROID_VULKAN_VKCONTEXT_H
#define LIBRETRODROID_VULKAN_VKCONTEXT_H

#include "vkloader.h"

#include <libretro_vulkan.h>

#include <mutex>
#include <string>
#include <vector>

namespace libretrodroid {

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
    void destroyDevice();
    void destroyInstance();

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

}

#endif
