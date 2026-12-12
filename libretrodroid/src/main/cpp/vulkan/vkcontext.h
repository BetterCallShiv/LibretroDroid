#ifndef LIBRETRODROID_VULKAN_VKCONTEXT_H
#define LIBRETRODROID_VULKAN_VKCONTEXT_H

#include "vkloader.h"

#include <mutex>

namespace libretrodroid {

class VulkanContext {
public:
    VulkanContext() = default;
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    bool createInstance();
    bool createDevice(VkSurfaceKHR surface);
    void destroy();

    bool isInstanceAlive() const { return instanceAlive; }
    bool isDeviceAlive() const { return deviceAlive; }

    const VkInstanceFns& instance() const { return instanceFns; }
    const VkDeviceFns& device() const { return deviceFns; }
    VkPhysicalDevice physicalDevice() const { return gpu; }
    uint32_t queueFamilyIndex() const { return queueFamily; }
    VkQueue queue() const { return graphicsQueue; }
    std::mutex& queueMutex() { return queueLock; }

private:
    bool pickPhysicalDevice();
    void destroyDevice();
    void destroyInstance();

    VkInstanceFns instanceFns;
    VkDeviceFns deviceFns;
#ifndef NDEBUG
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroyDebugMessenger = nullptr;
#endif
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    std::mutex queueLock;
    bool instanceAlive = false;
    bool deviceAlive = false;
};

}

#endif
