#include "vkcontext.h"

#include <atomic>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace libretrodroid {

namespace {

#ifndef NDEBUG
const char* const VALIDATION_LAYER_NAME = "VK_LAYER_KHRONOS_validation";

std::atomic<uint32_t> validationErrors {0};
std::atomic<uint32_t> validationWarnings {0};

VKAPI_ATTR VkBool32 VKAPI_CALL validationCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* userData
) {
    const char* idName = data != nullptr && data->pMessageIdName != nullptr ? data->pMessageIdName : "";
    const char* message = data != nullptr && data->pMessage != nullptr ? data->pMessage : "";
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
        validationErrors++;
        VKLOGE("validation error (type 0x%x) [%s] %s", types, idName, message);
    } else if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0) {
        validationWarnings++;
        VKLOGW("validation warning (type 0x%x) [%s] %s", types, idName, message);
    } else {
        VKLOGI("validation info (type 0x%x) [%s] %s", types, idName, message);
    }
    return VK_FALSE;
}

VkDebugUtilsMessengerCreateInfoEXT messengerCreateInfo() {
    VkDebugUtilsMessengerCreateInfoEXT info {};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = validationCallback;
    return info;
}
#endif

template <typename T, typename F>
VkResult enumerateAll(F&& call, std::vector<T>& out) {
    out.clear();
    for (int attempt = 0; attempt < 4; attempt++) {
        uint32_t count = 0;
        VkResult result = call(&count, nullptr);
        if (result != VK_SUCCESS) {
            return result;
        }
        if (count == 0) {
            return VK_SUCCESS;
        }
        out.resize(count);
        result = call(&count, out.data());
        if (result == VK_INCOMPLETE) {
            continue;
        }
        if (result != VK_SUCCESS) {
            out.clear();
            return result;
        }
        out.resize(count);
        return VK_SUCCESS;
    }
    out.clear();
    return VK_INCOMPLETE;
}

std::set<std::string> extensionNames(const std::vector<VkExtensionProperties>& properties) {
    std::set<std::string> names;
    for (const auto& property : properties) {
        names.insert(std::string(property.extensionName, strnlen(property.extensionName, VK_MAX_EXTENSION_NAME_SIZE)));
    }
    return names;
}

}

VulkanContext::~VulkanContext() {
    destroy();
}

bool VulkanContext::createInstance() {
    if (instanceAlive) {
        return true;
    }
    if (!VkLoader::load()) {
        VKLOGE("vkcontext: loader not available");
        return false;
    }
    const VkGlobalFns* global = VkLoader::globalFns();
    if (global == nullptr) {
        VKLOGE("vkcontext: global functions not available");
        return false;
    }

    std::vector<VkExtensionProperties> extensionProperties;
    VkResult result = enumerateAll<VkExtensionProperties>(
        [&](uint32_t* count, VkExtensionProperties* data) {
            return global->vkEnumerateInstanceExtensionProperties(nullptr, count, data);
        },
        extensionProperties
    );
    if (result != VK_SUCCESS) {
        VKLOGE("vkcontext: vkEnumerateInstanceExtensionProperties failed: %d", result);
        return false;
    }
    std::set<std::string> extensions = extensionNames(extensionProperties);
    if (extensions.count(VK_KHR_SURFACE_EXTENSION_NAME) == 0 ||
        extensions.count(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME) == 0) {
        VKLOGE("vkcontext: VK_KHR_surface or VK_KHR_android_surface not listed");
        return false;
    }

    uint32_t apiVersion = VkLoader::instanceApiVersion(VK_API_VERSION_1_1, VkLoader::loaderVersion());
    bool enableGpdp2 = apiVersion < VK_API_VERSION_1_1 &&
        extensions.count(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) > 0;

    std::vector<const char*> enabledExtensions = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };
    if (enableGpdp2) {
        enabledExtensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    }

    std::vector<const char*> enabledLayers;
#ifndef NDEBUG
    bool enableDebugUtils = false;
    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo = messengerCreateInfo();
    std::vector<VkLayerProperties> layerProperties;
    result = enumerateAll<VkLayerProperties>(
        [&](uint32_t* count, VkLayerProperties* data) {
            return global->vkEnumerateInstanceLayerProperties(count, data);
        },
        layerProperties
    );
    if (result != VK_SUCCESS) {
        VKLOGW("vkcontext: vkEnumerateInstanceLayerProperties failed: %d", result);
    }
    for (const auto& layer : layerProperties) {
        if (strncmp(layer.layerName, VALIDATION_LAYER_NAME, VK_MAX_EXTENSION_NAME_SIZE) == 0) {
            enabledLayers.push_back(VALIDATION_LAYER_NAME);
            break;
        }
    }
    if (!enabledLayers.empty()) {
        bool listed = extensions.count(VK_EXT_DEBUG_UTILS_EXTENSION_NAME) > 0;
        if (!listed) {
            std::vector<VkExtensionProperties> layerExtensions;
            result = enumerateAll<VkExtensionProperties>(
                [&](uint32_t* count, VkExtensionProperties* data) {
                    return global->vkEnumerateInstanceExtensionProperties(VALIDATION_LAYER_NAME, count, data);
                },
                layerExtensions
            );
            if (result != VK_SUCCESS) {
                VKLOGW("vkcontext: validation layer extensions not enumerated: %d", result);
            }
            listed = extensionNames(layerExtensions).count(VK_EXT_DEBUG_UTILS_EXTENSION_NAME) > 0;
        }
        if (listed) {
            enableDebugUtils = true;
            enabledExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }
    }
    VKLOGI(
        "vkcontext: validation %s, VK_EXT_debug_utils %s",
        enabledLayers.empty() ? "not present" : "enabled",
        enableDebugUtils ? "enabled" : "not enabled"
    );
#endif

    VkApplicationInfo applicationInfo {};
    applicationInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    applicationInfo.pApplicationName = "LibretroDroid";
    applicationInfo.applicationVersion = 1;
    applicationInfo.pEngineName = "LibretroDroid";
    applicationInfo.engineVersion = 1;
    applicationInfo.apiVersion = apiVersion;

    VkInstanceCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &applicationInfo;
    createInfo.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    createInfo.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExtensions.size());
    createInfo.ppEnabledExtensionNames = enabledExtensions.data();
#ifndef NDEBUG
    if (enableDebugUtils) {
        createInfo.pNext = &debugCreateInfo;
    }
#endif

    VkInstance handle = VK_NULL_HANDLE;
    result = global->vkCreateInstance(&createInfo, nullptr, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: vkCreateInstance failed: %d", result);
        return false;
    }

    VkInstanceLoadInfo loadInfo;
    loadInfo.instance = handle;
    loadInfo.apiVersion = apiVersion;
    loadInfo.getPhysicalDeviceProperties2Khr = enableGpdp2;
    loadInfo.surfaceKhr = true;
    loadInfo.androidSurfaceKhr = true;
    if (!VkLoader::loadInstanceFns(loadInfo, instanceFns)) {
        auto destroyInstanceFn = reinterpret_cast<PFN_vkDestroyInstance>(
            global->vkGetInstanceProcAddr(handle, "vkDestroyInstance")
        );
        if (destroyInstanceFn != nullptr) {
            destroyInstanceFn(handle, nullptr);
        } else {
            VKLOGE("vkcontext: vkDestroyInstance not available, instance leaked");
        }
        instanceFns = VkInstanceFns();
        return false;
    }

    instanceAlive = true;
#ifndef NDEBUG
    if (enableDebugUtils) {
        auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            global->vkGetInstanceProcAddr(handle, "vkCreateDebugUtilsMessengerEXT")
        );
        auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            global->vkGetInstanceProcAddr(handle, "vkDestroyDebugUtilsMessengerEXT")
        );
        if (createMessenger == nullptr || destroyMessenger == nullptr) {
            VKLOGW("vkcontext: debug utils messenger functions not available");
        } else {
            result = createMessenger(handle, &debugCreateInfo, nullptr, &debugMessenger);
            if (result != VK_SUCCESS) {
                VKLOGW("vkcontext: vkCreateDebugUtilsMessengerEXT failed: %d", result);
                debugMessenger = VK_NULL_HANDLE;
            } else {
                destroyDebugMessenger = destroyMessenger;
                VKLOGI("vkcontext: validation messages logged under " LIBRETRODROID_VK_TAG);
            }
        }
    }
#endif
    VKLOGI(
        "vkcontext: instance %u.%u created (frontend), VK_KHR_get_physical_device_properties2 %s",
        VK_API_VERSION_MAJOR(apiVersion),
        VK_API_VERSION_MINOR(apiVersion),
        enableGpdp2 ? "enabled" : "not enabled"
    );
    return true;
}

bool VulkanContext::pickPhysicalDevice() {
    std::vector<VkPhysicalDevice> devices;
    VkResult result = enumerateAll<VkPhysicalDevice>(
        [&](uint32_t* count, VkPhysicalDevice* data) {
            return instanceFns.vkEnumeratePhysicalDevices(instanceFns.instance, count, data);
        },
        devices
    );
    if (result != VK_SUCCESS) {
        VKLOGE("vkcontext: vkEnumeratePhysicalDevices failed: %d", result);
        return false;
    }
    for (size_t i = 0; i < devices.size(); i++) {
        VkPhysicalDeviceProperties properties {};
        instanceFns.vkGetPhysicalDeviceProperties(devices[i], &properties);
        VKLOGI(
            "vkcontext: device %zu: %s type %d vendor 0x%04x api %u.%u.%u driver 0x%08x",
            i,
            std::string(properties.deviceName, strnlen(properties.deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE)).c_str(),
            static_cast<int>(properties.deviceType),
            properties.vendorID,
            VK_API_VERSION_MAJOR(properties.apiVersion),
            VK_API_VERSION_MINOR(properties.apiVersion),
            VK_API_VERSION_PATCH(properties.apiVersion),
            properties.driverVersion
        );
        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            continue;
        }
        if (gpu == VK_NULL_HANDLE) {
            gpu = devices[i];
        }
    }
    if (gpu == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: no non-CPU physical device");
        return false;
    }
    return true;
}

bool VulkanContext::createDevice(VkSurfaceKHR surface) {
    if (deviceAlive) {
        return true;
    }
    if (!instanceAlive || surface == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: createDevice without instance or surface");
        return false;
    }
    gpu = VK_NULL_HANDLE;
    if (!pickPhysicalDevice()) {
        return false;
    }

    std::vector<VkExtensionProperties> extensionProperties;
    VkResult result = enumerateAll<VkExtensionProperties>(
        [&](uint32_t* count, VkExtensionProperties* data) {
            return instanceFns.vkEnumerateDeviceExtensionProperties(gpu, nullptr, count, data);
        },
        extensionProperties
    );
    if (result != VK_SUCCESS) {
        VKLOGE("vkcontext: vkEnumerateDeviceExtensionProperties failed: %d", result);
        return false;
    }
    if (extensionNames(extensionProperties).count(VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
        VKLOGE("vkcontext: VK_KHR_swapchain not listed");
        return false;
    }

    uint32_t familyCount = 0;
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, families.data());
    families.resize(familyCount);

    const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    bool found = false;
    for (uint32_t i = 0; i < familyCount; i++) {
        VkBool32 presentSupport = VK_FALSE;
        result = instanceFns.vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, surface, &presentSupport);
        if (result != VK_SUCCESS) {
            VKLOGE("vkcontext: vkGetPhysicalDeviceSurfaceSupportKHR(%u) failed: %d", i, result);
            return false;
        }
        VKLOGI(
            "vkcontext: queue family %u: flags 0x%x count %u present %s",
            i,
            families[i].queueFlags,
            families[i].queueCount,
            presentSupport ? "yes" : "no"
        );
        if (!found && (families[i].queueFlags & required) == required && families[i].queueCount > 0 && presentSupport) {
            queueFamily = i;
            found = true;
        }
    }
    if (!found) {
        VKLOGE("vkcontext: no queue family with graphics, compute and present support");
        return false;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo {};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = queueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    const char* deviceExtensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };

    VkDeviceCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    createInfo.queueCreateInfoCount = 1;
    createInfo.pQueueCreateInfos = &queueInfo;
    createInfo.enabledExtensionCount = 1;
    createInfo.ppEnabledExtensionNames = deviceExtensions;

    VkDevice handle = VK_NULL_HANDLE;
    result = instanceFns.vkCreateDevice(gpu, &createInfo, nullptr, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: vkCreateDevice failed: %d", result);
        return false;
    }

    if (!VkLoader::loadDeviceFns(instanceFns, handle, true, deviceFns)) {
        auto destroyDeviceFn = reinterpret_cast<PFN_vkDestroyDevice>(
            instanceFns.vkGetDeviceProcAddr(handle, "vkDestroyDevice")
        );
        if (destroyDeviceFn != nullptr) {
            destroyDeviceFn(handle, nullptr);
        } else {
            VKLOGE("vkcontext: vkDestroyDevice not available, device leaked");
        }
        deviceFns = VkDeviceFns();
        return false;
    }

    deviceFns.vkGetDeviceQueue(handle, queueFamily, 0, &graphicsQueue);
    if (graphicsQueue == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: vkGetDeviceQueue returned no queue");
        deviceFns.vkDestroyDevice(handle, nullptr);
        deviceFns = VkDeviceFns();
        return false;
    }

    deviceAlive = true;
    VKLOGI("vkcontext: device created (frontend), queue family %u, VK_KHR_swapchain enabled", queueFamily);
    return true;
}

void VulkanContext::destroyDevice() {
    if (!deviceAlive) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(queueLock);
        VkResult result = deviceFns.vkDeviceWaitIdle(deviceFns.device);
        if (result != VK_SUCCESS) {
            VKLOGE("vkcontext: vkDeviceWaitIdle failed: %d", result);
        }
    }
    deviceFns.vkDestroyDevice(deviceFns.device, nullptr);
    deviceFns = VkDeviceFns();
    graphicsQueue = VK_NULL_HANDLE;
    deviceAlive = false;
    VKLOGI("vkcontext: device destroyed");
}

void VulkanContext::destroyInstance() {
    if (!instanceAlive) {
        return;
    }
#ifndef NDEBUG
    if (debugMessenger != VK_NULL_HANDLE && destroyDebugMessenger != nullptr) {
        destroyDebugMessenger(instanceFns.instance, debugMessenger, nullptr);
    }
    debugMessenger = VK_NULL_HANDLE;
    destroyDebugMessenger = nullptr;
#endif
    instanceFns.vkDestroyInstance(instanceFns.instance, nullptr);
    instanceFns = VkInstanceFns();
    gpu = VK_NULL_HANDLE;
    instanceAlive = false;
    VKLOGI("vkcontext: instance destroyed");
#ifndef NDEBUG
    VKLOGI(
        "vkcontext: validation totals so far: %u errors, %u warnings",
        validationErrors.load(),
        validationWarnings.load()
    );
#endif
}

void VulkanContext::destroy() {
    destroyDevice();
    destroyInstance();
}

}
