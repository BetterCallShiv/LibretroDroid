#include "vkcontext.h"
#include "vkprobe.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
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

VkDebugUtilsMessengerCreateInfoEXT messengerCreateInfo(bool withInfo) {
    VkDebugUtilsMessengerCreateInfoEXT info {};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    if (withInfo) {
        info.messageSeverity |= VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT;
    }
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

class NameList {
public:
    void add(const char* name) {
        if (name != nullptr && seen.insert(name).second) {
            names.push_back(name);
        }
    }

    bool contains(const char* name) const { return seen.count(name) > 0; }
    uint32_t count() const { return static_cast<uint32_t>(names.size()); }
    const char* const* data() const { return names.empty() ? nullptr : names.data(); }

private:
    std::set<std::string> seen;
    std::vector<const char*> names;
};

const char* yesNo(bool value) {
    return value ? "yes" : "no";
}

const char* handleText(const void* handle) {
    return handle != nullptr ? "set" : "null";
}

}

VulkanContext::~VulkanContext() {
    destroy();
}

bool VulkanContext::createInstance() {
    return createInstance(nullptr, 0);
}

bool VulkanContext::createInstance(
    const struct retro_hw_render_context_negotiation_interface_vulkan* negotiationInterface,
    unsigned maxNegotiationVersion
) {
    if (instanceAlive) {
        return true;
    }

#ifndef NDEBUG
    VulkanProbeDebugHooks hooks = VkProbe::debugHooks();
    ignoreCoreDevice = hooks.ignoreCoreDevice;
    forceCpuDevice = hooks.forceCpuDevice;
    syncValidationRequested = hooks.syncValidation;
    debugHangIdle = hooks.hangDeviceWaitIdle;
#endif

    negotiation = nullptr;
    negotiationVersion = 0;
    if (negotiationInterface != nullptr &&
        negotiationInterface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
        negotiationVersion = std::min(negotiationInterface->interface_version, maxNegotiationVersion);
        if (negotiationVersion > 0) {
            negotiation = negotiationInterface;
        }
        VKLOGI(
            "vkcontext: negotiation core version %u, frontend max %u -> using %u; get_application_info=%s create_device=%s destroy_device=%s create_instance=%s create_device2=%s",
            negotiationInterface->interface_version,
            maxNegotiationVersion,
            negotiationVersion,
            handleText(reinterpret_cast<const void*>(negotiationInterface->get_application_info)),
            handleText(reinterpret_cast<const void*>(negotiationInterface->create_device)),
            handleText(reinterpret_cast<const void*>(negotiationInterface->destroy_device)),
            negotiationInterface->interface_version >= 2
                ? handleText(reinterpret_cast<const void*>(negotiationInterface->create_instance))
                : "n/a",
            negotiationInterface->interface_version >= 2
                ? handleText(reinterpret_cast<const void*>(negotiationInterface->create_device2))
                : "n/a"
        );
    } else {
        VKLOGI("vkcontext: no negotiation interface");
    }
#ifndef NDEBUG
    if (ignoreCoreDevice && negotiation != nullptr) {
        VKLOGW("vkcontext: debug hook nocoredevice: core create_instance and create_device are ignored");
    }
#endif

    if (!VkLoader::load()) {
        VKLOGE("vkcontext: loader not available");
        return false;
    }
    if (VkLoader::globalFns() == nullptr) {
        VKLOGE("vkcontext: global functions not available");
        return false;
    }

    VkApplicationInfo applicationInfo = makeApplicationInfo();
    if (!prepareInstanceRequest()) {
        return false;
    }

    bool useCore = negotiation != nullptr && !ignoreCoreDevice && negotiationVersion >= 2 &&
        negotiation->create_instance != nullptr;
    VkInstance handle = useCore ? createInstanceFromCore(applicationInfo) : createInstanceDirect(applicationInfo);
    if (handle == VK_NULL_HANDLE) {
        return false;
    }
    if (!finishInstance(handle)) {
        return false;
    }
    VKLOGI(
        "vkcontext: instance %u.%u created (%s), VK_KHR_get_physical_device_properties2 %s",
        VK_API_VERSION_MAJOR(instanceFns.apiVersion),
        VK_API_VERSION_MINOR(instanceFns.apiVersion),
        useCore ? "core create_instance" : "frontend",
        wrapperGpdp2 ? "enabled" : "not enabled"
    );
    return true;
}

VkApplicationInfo VulkanContext::makeApplicationInfo() {
    VkApplicationInfo info {};
    info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    info.pApplicationName = "LibretroDroid";
    info.applicationVersion = 1;
    info.pEngineName = "LibretroDroid";
    info.engineVersion = 1;

    const VkApplicationInfo* coreInfo = nullptr;
    if (negotiation != nullptr && negotiation->get_application_info != nullptr) {
        coreInfo = negotiation->get_application_info();
        if (coreInfo == nullptr) {
            VKLOGW("vkcontext: get_application_info returned null, default used");
        }
    }
    uint32_t requested = VK_API_VERSION_1_1;
    if (coreInfo != nullptr) {
        info = *coreInfo;
        requested = coreInfo->apiVersion;
    }
    info.apiVersion = VkLoader::instanceApiVersion(requested, VkLoader::loaderVersion());
    requestedApiVersion = info.apiVersion;
    VKLOGI(
        "vkcontext: application info %s: %s, apiVersion requested %u.%u.%u -> %u.%u (loader %u.%u)",
        coreInfo != nullptr ? "from core" : "default",
        info.pApplicationName != nullptr ? info.pApplicationName : "(none)",
        VK_API_VERSION_MAJOR(requested),
        VK_API_VERSION_MINOR(requested),
        VK_API_VERSION_PATCH(requested),
        VK_API_VERSION_MAJOR(info.apiVersion),
        VK_API_VERSION_MINOR(info.apiVersion),
        VK_API_VERSION_MAJOR(VkLoader::loaderVersion()),
        VK_API_VERSION_MINOR(VkLoader::loaderVersion())
    );
    return info;
}

bool VulkanContext::prepareInstanceRequest() {
    const VkGlobalFns* global = VkLoader::globalFns();
    instanceRequest = InstanceRequest();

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
    instanceRequest.extensions.emplace_back(VK_KHR_SURFACE_EXTENSION_NAME);
    instanceRequest.extensions.emplace_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    if (requestedApiVersion < VK_API_VERSION_1_1 &&
        extensions.count(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) > 0) {
        instanceRequest.extensions.emplace_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    }

#ifndef NDEBUG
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
            instanceRequest.layers.emplace_back(VALIDATION_LAYER_NAME);
            break;
        }
    }
    if (!instanceRequest.layers.empty()) {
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
        std::set<std::string> layerExtensionNames = extensionNames(layerExtensions);
        if (extensions.count(VK_EXT_DEBUG_UTILS_EXTENSION_NAME) > 0 ||
            layerExtensionNames.count(VK_EXT_DEBUG_UTILS_EXTENSION_NAME) > 0) {
            instanceRequest.debugUtils = true;
            instanceRequest.extensions.emplace_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }
        if (syncValidationRequested) {
            if (extensions.count(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME) > 0 ||
                layerExtensionNames.count(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME) > 0) {
                instanceRequest.syncValidation = true;
                instanceRequest.extensions.emplace_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
            } else {
                VKLOGW("vkcontext: synchronization validation requested, but VK_EXT_validation_features is not listed");
            }
        }
    }
    VKLOGI(
        "vkcontext: validation %s, VK_EXT_debug_utils %s, synchronization validation %s",
        instanceRequest.layers.empty() ? "not present" : "enabled",
        instanceRequest.debugUtils ? "enabled" : "not enabled",
        instanceRequest.syncValidation ? "requested" : "off"
    );
#endif
    return true;
}

VkInstance VulkanContext::createInstanceDirect(const VkApplicationInfo& applicationInfo) {
    VkInstanceCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &applicationInfo;
    return callCreateInstance(createInfo);
}

VkInstance VulkanContext::createInstanceFromCore(const VkApplicationInfo& applicationInfo) {
    wrapperInstance = VK_NULL_HANDLE;
    VkInstance handle = negotiation->create_instance(
        VkLoader::globalFns()->vkGetInstanceProcAddr,
        &applicationInfo,
        &VulkanContext::createInstanceWrapper,
        this
    );
    if (handle == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: core create_instance returned VK_NULL_HANDLE -> ERROR_VULKAN_INIT");
        return VK_NULL_HANDLE;
    }
    if (handle != wrapperInstance) {
        VKLOGE("vkcontext: core create_instance returned an instance not created through the wrapper -> ERROR_VULKAN_INIT");
        destroyUnownedInstance(handle);
        return VK_NULL_HANDLE;
    }
    return handle;
}

VkInstance VulkanContext::createInstanceWrapper(void* opaque, const VkInstanceCreateInfo* createInfo) {
    auto* self = static_cast<VulkanContext*>(opaque);
    if (self == nullptr || createInfo == nullptr) {
        VKLOGE("vkcontext: create_instance wrapper called without context or create info");
        return VK_NULL_HANDLE;
    }
    return self->callCreateInstance(*createInfo);
}

VkInstance VulkanContext::callCreateInstance(const VkInstanceCreateInfo& coreInfo) {
    const VkGlobalFns* global = VkLoader::globalFns();

    NameList extensions;
    for (uint32_t i = 0; i < coreInfo.enabledExtensionCount; i++) {
        extensions.add(coreInfo.ppEnabledExtensionNames[i]);
    }
    uint32_t coreExtensionCount = extensions.count();
    for (const auto& name : instanceRequest.extensions) {
        extensions.add(name.c_str());
    }

    NameList layers;
    for (uint32_t i = 0; i < coreInfo.enabledLayerCount; i++) {
        layers.add(coreInfo.ppEnabledLayerNames[i]);
    }
    for (const auto& name : instanceRequest.layers) {
        layers.add(name.c_str());
    }

    VkApplicationInfo applicationInfo {};
    applicationInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    uint32_t requested = VK_API_VERSION_1_0;
    if (coreInfo.pApplicationInfo != nullptr) {
        applicationInfo = *coreInfo.pApplicationInfo;
        requested = coreInfo.pApplicationInfo->apiVersion;
    }
    applicationInfo.apiVersion = VkLoader::instanceApiVersion(requested, VkLoader::loaderVersion());

    VkInstanceCreateInfo createInfo = coreInfo;
    createInfo.pApplicationInfo = &applicationInfo;
    createInfo.enabledExtensionCount = extensions.count();
    createInfo.ppEnabledExtensionNames = extensions.data();
    createInfo.enabledLayerCount = layers.count();
    createInfo.ppEnabledLayerNames = layers.data();
#ifndef NDEBUG
    const VkValidationFeatureEnableEXT syncValidationEnable = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT validationFeatures {};
    validationFeatures.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
    validationFeatures.enabledValidationFeatureCount = 1;
    validationFeatures.pEnabledValidationFeatures = &syncValidationEnable;
    if (instanceRequest.syncValidation && extensions.contains(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME)) {
        validationFeatures.pNext = createInfo.pNext;
        createInfo.pNext = &validationFeatures;
        VKLOGI("vkcontext: synchronization validation enabled through VK_EXT_validation_features");
    }
    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo = messengerCreateInfo(instanceRequest.syncValidation);
    if (extensions.contains(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        debugCreateInfo.pNext = createInfo.pNext;
        createInfo.pNext = &debugCreateInfo;
    }
#endif

    VkInstance handle = VK_NULL_HANDLE;
    VkResult result = global->vkCreateInstance(&createInfo, nullptr, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: vkCreateInstance failed: %d", result);
        return VK_NULL_HANDLE;
    }
    wrapperInstance = handle;
    wrapperApiVersion = applicationInfo.apiVersion;
    wrapperGpdp2 = extensions.contains(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    wrapperDebugUtils = extensions.contains(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    VKLOGI(
        "vkcontext: vkCreateInstance apiVersion %u.%u, extensions %u (core %u), layers %u",
        VK_API_VERSION_MAJOR(applicationInfo.apiVersion),
        VK_API_VERSION_MINOR(applicationInfo.apiVersion),
        extensions.count(),
        coreExtensionCount,
        layers.count()
    );
    return handle;
}

bool VulkanContext::finishInstance(VkInstance handle) {
    VkInstanceLoadInfo loadInfo;
    loadInfo.instance = handle;
    loadInfo.apiVersion = wrapperApiVersion;
    loadInfo.getPhysicalDeviceProperties2Khr = wrapperGpdp2;
    loadInfo.surfaceKhr = true;
    loadInfo.androidSurfaceKhr = true;
    if (!VkLoader::loadInstanceFns(loadInfo, instanceFns)) {
        instanceFns = VkInstanceFns();
        destroyUnownedInstance(handle);
        return false;
    }

    instanceAlive = true;
#ifndef NDEBUG
    if (wrapperDebugUtils) {
        const VkGlobalFns* global = VkLoader::globalFns();
        auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            global->vkGetInstanceProcAddr(handle, "vkCreateDebugUtilsMessengerEXT")
        );
        auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            global->vkGetInstanceProcAddr(handle, "vkDestroyDebugUtilsMessengerEXT")
        );
        if (createMessenger == nullptr || destroyMessenger == nullptr) {
            VKLOGW("vkcontext: debug utils messenger functions not available");
        } else {
            VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo = messengerCreateInfo(instanceRequest.syncValidation);
            VkResult result = createMessenger(handle, &debugCreateInfo, nullptr, &debugMessenger);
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
    return true;
}

void VulkanContext::destroyUnownedInstance(VkInstance handle) {
    auto destroyInstanceFn = reinterpret_cast<PFN_vkDestroyInstance>(
        VkLoader::globalFns()->vkGetInstanceProcAddr(handle, "vkDestroyInstance")
    );
    if (destroyInstanceFn != nullptr) {
        destroyInstanceFn(handle, nullptr);
    } else {
        VKLOGE("vkcontext: vkDestroyInstance not available, instance leaked");
    }
}

bool VulkanContext::isCpuDevice(VkPhysicalDevice physicalDevice) {
    VkPhysicalDeviceProperties properties {};
    instanceFns.vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    return forceCpuDevice || properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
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
#ifndef NDEBUG
    if (forceCpuDevice) {
        VKLOGW("vkcontext: debug hook cpu: every physical device is treated as CPU");
    }
#endif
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
        if (isCpuDevice(devices[i])) {
            continue;
        }
        if (gpu == VK_NULL_HANDLE) {
            gpu = devices[i];
        }
    }
    if (gpu == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: no non-CPU physical device -> ERROR_VULKAN_INIT");
        return false;
    }
    return true;
}

void VulkanContext::logQueueFamilies(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface) {
    uint32_t familyCount = 0;
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());
    families.resize(familyCount);
    for (uint32_t i = 0; i < familyCount; i++) {
        VkBool32 presentSupport = VK_FALSE;
        VkResult result = instanceFns.vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, i, surface, &presentSupport);
        if (result != VK_SUCCESS) {
            VKLOGW("vkcontext: vkGetPhysicalDeviceSurfaceSupportKHR(%u) failed: %d", i, result);
        }
        VKLOGI(
            "vkcontext: queue family %u: flags 0x%x count %u present %s",
            i,
            families[i].queueFlags,
            families[i].queueCount,
            result == VK_SUCCESS ? yesNo(presentSupport == VK_TRUE) : "unknown"
        );
    }
}

bool VulkanContext::deviceSupportsSwapchain(VkPhysicalDevice physicalDevice) {
    std::vector<VkExtensionProperties> extensionProperties;
    VkResult result = enumerateAll<VkExtensionProperties>(
        [&](uint32_t* count, VkExtensionProperties* data) {
            return instanceFns.vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, count, data);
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
    logQueueFamilies(gpu, surface);
    if (!deviceSupportsSwapchain(gpu)) {
        return false;
    }

    bool coreCanCreate = negotiation != nullptr &&
        ((negotiationVersion >= 2 && negotiation->create_device2 != nullptr) || negotiation->create_device != nullptr);
    if (coreCanCreate && !ignoreCoreDevice) {
        return createDeviceFromCore(surface);
    }
    return createDeviceDirect(surface);
}

bool VulkanContext::createDeviceDirect(VkSurfaceKHR surface) {
    uint32_t familyCount = 0;
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, families.data());
    families.resize(familyCount);

    const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    bool found = false;
    for (uint32_t i = 0; i < familyCount && !found; i++) {
        VkBool32 presentSupport = VK_FALSE;
        VkResult result = instanceFns.vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, surface, &presentSupport);
        if (result != VK_SUCCESS) {
            VKLOGE("vkcontext: vkGetPhysicalDeviceSurfaceSupportKHR(%u) failed: %d", i, result);
            return false;
        }
        if ((families[i].queueFlags & required) == required && families[i].queueCount > 0 && presentSupport) {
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
    VkResult result = instanceFns.vkCreateDevice(gpu, &createInfo, nullptr, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: vkCreateDevice failed: %d", result);
        return false;
    }

    if (!finishDevice(handle)) {
        auto destroyDeviceFn = reinterpret_cast<PFN_vkDestroyDevice>(
            instanceFns.vkGetDeviceProcAddr(handle, "vkDestroyDevice")
        );
        if (destroyDeviceFn != nullptr) {
            destroyDeviceFn(handle, nullptr);
        } else {
            VKLOGE("vkcontext: vkDestroyDevice not available, device leaked");
        }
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

bool VulkanContext::createDeviceFromCore(VkSurfaceKHR surface) {
    bool useDevice2 = negotiationVersion >= 2 && negotiation->create_device2 != nullptr;
    struct retro_vulkan_context coreContext {};
    bool corePickedGpu = false;
    bool created = callCoreCreateDevice(gpu, surface, coreContext);
    if (!created && useDevice2) {
        VKLOGW("vkcontext: core create_device2 failed with the frontend gpu, retrying with VK_NULL_HANDLE");
        coreContext = {};
        corePickedGpu = true;
        created = callCoreCreateDevice(VK_NULL_HANDLE, surface, coreContext);
    }
    if (!created) {
        VKLOGE(
            "vkcontext: core %s failed, no default device fallback (D6a) -> ERROR_VULKAN_INIT",
            useDevice2 ? "create_device2" : "create_device"
        );
        return false;
    }
    deviceCreatedByCore = true;
    if (!adoptCoreDevice(coreContext, corePickedGpu, surface)) {
        releaseFailedCoreDevice(coreContext.device);
        return false;
    }
    VKLOGI(
        "vkcontext: device created (core %s%s), queue family %u, presentation family %u",
        useDevice2 ? "create_device2" : "create_device",
        corePickedGpu ? ", core picked the gpu" : "",
        queueFamily,
        coreContext.presentation_queue_family_index
    );
    return true;
}

bool VulkanContext::callCoreCreateDevice(VkPhysicalDevice requestedGpu, VkSurfaceKHR surface, struct retro_vulkan_context& out) {
    wrapperDevice = VK_NULL_HANDLE;
    wrapperDeviceResult = VK_SUCCESS;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = VkLoader::globalFns()->vkGetInstanceProcAddr;
    bool created;
    if (negotiationVersion >= 2 && negotiation->create_device2 != nullptr) {
        created = negotiation->create_device2(
            &out,
            instanceFns.instance,
            requestedGpu,
            surface,
            getInstanceProcAddr,
            &VulkanContext::createDeviceWrapper,
            this
        );
        VKLOGI(
            "vkcontext: core create_device2(gpu %s) -> %s, wrapper %s (result %d)",
            requestedGpu != VK_NULL_HANDLE ? "frontend" : "VK_NULL_HANDLE",
            created ? "true" : "false",
            wrapperDevice != VK_NULL_HANDLE ? "used" : "not used",
            wrapperDeviceResult
        );
    } else {
        const char* requiredExtensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkPhysicalDeviceFeatures requiredFeatures {};
        created = negotiation->create_device(
            &out,
            instanceFns.instance,
            requestedGpu,
            surface,
            getInstanceProcAddr,
            requiredExtensions,
            1,
            nullptr,
            0,
            &requiredFeatures
        );
        VKLOGI("vkcontext: core create_device(VK_KHR_swapchain) -> %s", created ? "true" : "false");
    }
    return created;
}

VkDevice VulkanContext::createDeviceWrapper(VkPhysicalDevice physicalDevice, void* opaque, const VkDeviceCreateInfo* createInfo) {
    auto* self = static_cast<VulkanContext*>(opaque);
    if (self == nullptr || createInfo == nullptr || physicalDevice == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: create_device wrapper called without context, create info or gpu");
        return VK_NULL_HANDLE;
    }
    NameList extensions;
    for (uint32_t i = 0; i < createInfo->enabledExtensionCount; i++) {
        extensions.add(createInfo->ppEnabledExtensionNames[i]);
    }
    uint32_t coreExtensionCount = extensions.count();
    extensions.add(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

    VkDeviceCreateInfo info = *createInfo;
    info.enabledExtensionCount = extensions.count();
    info.ppEnabledExtensionNames = extensions.data();

    VkDevice handle = VK_NULL_HANDLE;
    VkResult result = self->instanceFns.vkCreateDevice(physicalDevice, &info, nullptr, &handle);
    self->wrapperDeviceResult = result;
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        VKLOGE("vkcontext: create_device wrapper: vkCreateDevice failed: %d", result);
        return VK_NULL_HANDLE;
    }
    self->wrapperDevice = handle;
    VKLOGI(
        "vkcontext: create_device wrapper: device created, extensions %u (core %u), queue create infos %u, pNext %s",
        extensions.count(),
        coreExtensionCount,
        info.queueCreateInfoCount,
        handleText(info.pNext)
    );
    return handle;
}

bool VulkanContext::adoptCoreDevice(const struct retro_vulkan_context& coreContext, bool corePickedGpu, VkSurfaceKHR surface) {
    if (coreContext.gpu == VK_NULL_HANDLE || coreContext.device == VK_NULL_HANDLE || coreContext.queue == VK_NULL_HANDLE) {
        VKLOGE(
            "vkcontext: core context incomplete (gpu %s, device %s, queue %s) -> ERROR_VULKAN_INIT",
            handleText(coreContext.gpu),
            handleText(coreContext.device),
            handleText(coreContext.queue)
        );
        return false;
    }
    if (!corePickedGpu && coreContext.gpu != gpu) {
        VKLOGE("vkcontext: core returned a different gpu than the one given -> ERROR_VULKAN_INIT");
        return false;
    }
    bool useDevice2 = negotiationVersion >= 2 && negotiation->create_device2 != nullptr;
    if (useDevice2 && coreContext.device != wrapperDevice) {
        VKLOGE("vkcontext: core create_device2 returned a device not created through the wrapper -> ERROR_VULKAN_INIT");
        return false;
    }
    if (corePickedGpu) {
        if (isCpuDevice(coreContext.gpu)) {
            VKLOGE("vkcontext: core picked a CPU physical device -> ERROR_VULKAN_INIT");
            return false;
        }
        logQueueFamilies(coreContext.gpu, surface);
    }

    uint32_t familyCount = 0;
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(coreContext.gpu, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    instanceFns.vkGetPhysicalDeviceQueueFamilyProperties(coreContext.gpu, &familyCount, families.data());
    families.resize(familyCount);
    const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    if (coreContext.queue_family_index >= familyCount ||
        (families[coreContext.queue_family_index].queueFlags & required) != required) {
        VKLOGE("vkcontext: core queue family %u lacks graphics or compute -> ERROR_VULKAN_INIT", coreContext.queue_family_index);
        return false;
    }
    if (coreContext.presentation_queue_family_index >= familyCount) {
        VKLOGE("vkcontext: core presentation family %u out of range -> ERROR_VULKAN_INIT", coreContext.presentation_queue_family_index);
        return false;
    }
    VkBool32 presentSupport = VK_FALSE;
    VkResult result = instanceFns.vkGetPhysicalDeviceSurfaceSupportKHR(
        coreContext.gpu,
        coreContext.presentation_queue_family_index,
        surface,
        &presentSupport
    );
    if (result != VK_SUCCESS || presentSupport != VK_TRUE) {
        VKLOGE(
            "vkcontext: core presentation family %u cannot present (result %d) -> ERROR_VULKAN_INIT",
            coreContext.presentation_queue_family_index,
            result
        );
        return false;
    }
    if (coreContext.presentation_queue != coreContext.queue) {
        VKLOGE("vkcontext: core gave a separate presentation queue, not supported yet -> ERROR_VULKAN_INIT");
        return false;
    }

    gpu = coreContext.gpu;
    if (!finishDevice(coreContext.device)) {
        return false;
    }
    queueFamily = coreContext.queue_family_index;
    graphicsQueue = coreContext.queue;
    deviceAlive = true;
    return true;
}

bool VulkanContext::finishDevice(VkDevice handle) {
    if (!VkLoader::loadDeviceFns(instanceFns, handle, true, deviceFns)) {
        deviceFns = VkDeviceFns();
        return false;
    }
    VkPhysicalDeviceProperties properties {};
    instanceFns.vkGetPhysicalDeviceProperties(gpu, &properties);
    uint32_t effective = VkLoader::effectiveApiVersion(instanceFns.apiVersion, properties.apiVersion);
    VKLOGI(
        "vkcontext: device api %u.%u.%u, instance %u.%u, effective %u.%u",
        VK_API_VERSION_MAJOR(properties.apiVersion),
        VK_API_VERSION_MINOR(properties.apiVersion),
        VK_API_VERSION_PATCH(properties.apiVersion),
        VK_API_VERSION_MAJOR(instanceFns.apiVersion),
        VK_API_VERSION_MINOR(instanceFns.apiVersion),
        VK_API_VERSION_MAJOR(effective),
        VK_API_VERSION_MINOR(effective)
    );
    return true;
}

void VulkanContext::releaseFailedCoreDevice(VkDevice handle) {
    if (handle != VK_NULL_HANDLE) {
        auto waitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(
            instanceFns.vkGetDeviceProcAddr(handle, "vkDeviceWaitIdle")
        );
        if (waitIdle != nullptr) {
            VkResult result = waitIdle(handle);
            if (result != VK_SUCCESS) {
                VKLOGE("vkcontext: vkDeviceWaitIdle failed: %d", result);
            }
        }
    }
    if (deviceCreatedByCore && negotiation != nullptr && negotiation->destroy_device != nullptr) {
        negotiation->destroy_device();
        VKLOGI("vkcontext: core destroy_device called (failed context)");
    }
    deviceCreatedByCore = false;
    if (handle != VK_NULL_HANDLE) {
        auto destroyDeviceFn = reinterpret_cast<PFN_vkDestroyDevice>(
            instanceFns.vkGetDeviceProcAddr(handle, "vkDestroyDevice")
        );
        if (destroyDeviceFn != nullptr) {
            destroyDeviceFn(handle, nullptr);
            VKLOGI("vkcontext: core-created device destroyed (failed context)");
        } else {
            VKLOGE("vkcontext: vkDestroyDevice not available, device leaked");
        }
    }
    deviceFns = VkDeviceFns();
    graphicsQueue = VK_NULL_HANDLE;
}

void VulkanContext::destroyCoreDeviceResources() {
    if (!deviceCreatedByCore) {
        return;
    }
    if (deviceAlive) {
        std::lock_guard<std::mutex> lock(queueLock);
        VkResult result = waitDeviceIdle();
        if (result != VK_SUCCESS) {
            VKLOGE("vkcontext: vkDeviceWaitIdle failed: %d", result);
        }
    }
    if (negotiation != nullptr && negotiation->destroy_device != nullptr) {
        negotiation->destroy_device();
        VKLOGI("vkcontext: core destroy_device called");
    }
    deviceCreatedByCore = false;
}

VkResult VulkanContext::waitDeviceIdle() {
#ifndef NDEBUG
    if (debugHangIdle) {
        debugHangIdle = false;
        const int hangMs = 30000;
        VKLOGW("vkcontext: debug hook hangidle, vkDeviceWaitIdle held for %d ms", hangMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(hangMs));
        VKLOGW("vkcontext: debug hook hangidle released");
    }
#endif
    return deviceFns.vkDeviceWaitIdle(deviceFns.device);
}

void VulkanContext::destroyDevice() {
    if (!deviceAlive) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(queueLock);
        VkResult result = waitDeviceIdle();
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
    negotiation = nullptr;
    negotiationVersion = 0;
    wrapperInstance = VK_NULL_HANDLE;
    VKLOGI("vkcontext: instance destroyed");
#ifndef NDEBUG
    VKLOGI(
        "vkcontext: validation totals so far: %u errors, %u warnings",
        validationErrors.load(),
        validationWarnings.load()
    );
#endif
}

bool VulkanContext::createHwRender() {
    if (hwRenderer) {
        return true;
    }
    if (!deviceAlive) {
        VKLOGE("vkcontext: HW render interface needs a device");
        return false;
    }
    auto render = std::make_unique<VulkanHwRender>(*this);
    if (!render->create()) {
        return false;
    }
    hwRenderer = std::move(render);
    return true;
}

void VulkanContext::destroyHwRender() {
    if (hwRenderer) {
        hwRenderer->destroy();
        hwRenderer.reset();
    }
}

void VulkanContext::destroy() {
    destroyCoreDeviceResources();
    destroyHwRender();
    destroyDevice();
    destroyInstance();
}

namespace VkLockOrder {

#ifndef NDEBUG
namespace {

thread_local uint32_t heldLocks = 0;
std::atomic<uint32_t> violationCount {0};

void report(const char* what, const char* where) {
    violationCount++;
    VKLOGE("lock order: %s (%s)", what, where);
}

}

void acquired(Lock lock) {
    if (lock == CORE && (heldLocks & (QUEUE | SLOT)) != 0) {
        report("coreLock taken while holding queueMutex or a slot mutex", "acquire coreLock");
    }
    if (lock == QUEUE && (heldLocks & SLOT) != 0) {
        report("queueMutex taken while holding a slot mutex", "acquire queueMutex");
    }
    if (lock == SLOT && (heldLocks & SLOT) != 0) {
        report("slot mutex taken while holding a slot mutex", "acquire slot mutex");
    }
    heldLocks |= lock;
}

void released(Lock lock) {
    heldLocks &= ~static_cast<uint32_t>(lock);
}

void beforeFenceWait(const char* where) {
    if ((heldLocks & SLOT) != 0) {
        report("vkWaitForFences while holding a slot mutex", where);
    }
}

void beforeCoreCall(const char* where) {
    if ((heldLocks & QUEUE) != 0) {
        report("core call while holding queueMutex", where);
    }
}

void beforeAcquireOrPresent(const char* where) {
    if ((heldLocks & CORE) != 0) {
        report("acquire or present while holding coreLock", where);
    }
}

uint32_t violations() {
    return violationCount.load();
}
#else
void acquired(Lock) {}
void released(Lock) {}
void beforeFenceWait(const char*) {}
void beforeCoreCall(const char*) {}
void beforeAcquireOrPresent(const char*) {}
uint32_t violations() { return 0; }
#endif

}

namespace {

const uint64_t HW_FENCE_WAIT_STEP_NS = 2000000000ull;
const uint64_t HW_FENCE_WAIT_LIMIT_NS = 10000000000ull;
#ifndef NDEBUG
const uint64_t HW_PERIODIC_LOG_SLOTS = 600;
const uint64_t HW_DEBUG_LOST_AFTER_SLOTS = 600;
#endif

unsigned long long asULL(uint64_t value) {
    return static_cast<unsigned long long>(value);
}

class CheckedLock {
public:
    CheckedLock(std::mutex& mutex, VkLockOrder::Lock lock) : mutex(mutex), lock(lock) {
        VkLockOrder::acquired(lock);
        mutex.lock();
    }
    ~CheckedLock() {
        mutex.unlock();
        VkLockOrder::released(lock);
    }
    CheckedLock(const CheckedLock&) = delete;
    CheckedLock& operator=(const CheckedLock&) = delete;

private:
    std::mutex& mutex;
    VkLockOrder::Lock lock;
};

}

VulkanHwRender::VulkanHwRender(VulkanContext& context) : context(context) {}

VulkanHwRender::~VulkanHwRender() {
    destroy();
}

bool VulkanHwRender::create() {
    const VkDeviceFns& dev = context.device();
    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        Slot& slot = slots[i];

        VkFenceCreateInfo fenceInfo {};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VkResult result = dev.vkCreateFence(dev.device, &fenceInfo, nullptr, &slot.fence);
        if (result != VK_SUCCESS) {
            VKLOGE("hwrender: vkCreateFence(slot %u) failed: %d", i, result);
            slot.fence = VK_NULL_HANDLE;
            destroy();
            return false;
        }

        VkCommandPoolCreateInfo poolInfo {};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = context.queueFamilyIndex();
        result = dev.vkCreateCommandPool(dev.device, &poolInfo, nullptr, &slot.commandPool);
        if (result != VK_SUCCESS) {
            VKLOGE("hwrender: vkCreateCommandPool(slot %u) failed: %d", i, result);
            slot.commandPool = VK_NULL_HANDLE;
            destroy();
            return false;
        }

        VkCommandBufferAllocateInfo allocateInfo {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = slot.commandPool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;
        result = dev.vkAllocateCommandBuffers(dev.device, &allocateInfo, &slot.commandBuffer);
        if (result != VK_SUCCESS) {
            VKLOGE("hwrender: vkAllocateCommandBuffers(slot %u) failed: %d", i, result);
            slot.commandBuffer = VK_NULL_HANDLE;
            destroy();
            return false;
        }
        slot.submitted = false;
        slot.fenceResets = 0;
        slot.fenceSubmits = 0;
    }

    iface = {};
    iface.interface_type = RETRO_HW_RENDER_INTERFACE_VULKAN;
    iface.interface_version = RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION;
    iface.handle = this;
    iface.instance = context.instance().instance;
    iface.gpu = context.physicalDevice();
    iface.device = dev.device;
    iface.get_device_proc_addr = context.instance().vkGetDeviceProcAddr;
    iface.get_instance_proc_addr = VkLoader::globalFns()->vkGetInstanceProcAddr;
    iface.queue = context.queue();
    iface.queue_index = context.queueFamilyIndex();
    iface.set_image = &VulkanHwRender::setImage;
    iface.get_sync_index = &VulkanHwRender::getSyncIndex;
    iface.get_sync_index_mask = &VulkanHwRender::getSyncIndexMask;
    iface.set_command_buffers = &VulkanHwRender::setCommandBuffers;
    iface.wait_sync_index = &VulkanHwRender::waitSyncIndex;
    iface.lock_queue = &VulkanHwRender::lockQueue;
    iface.unlock_queue = &VulkanHwRender::unlockQueue;
    iface.set_signal_semaphore = &VulkanHwRender::setSignalSemaphore;

    debugValidFrames = 0;
#ifndef NDEBUG
    VulkanProbeDebugHooks hooks = VkProbe::debugHooks();
    debugTwoFrames = hooks.forceTwoFrames;
    debugSpeed = hooks.frameSpeed4 ? 4u : 1u;
    debugSlowRun = hooks.slowRun;
    debugLongRun = hooks.longRun;
    debugForceLost = hooks.forceDeviceLost;
    debugSubmitLost = hooks.forceSubmitLost;
    debugStallMs = hooks.fenceStallMs;
    debugStallArmed = false;
    debugStallUntilNs.store(0, std::memory_order_release);
    debugFakeDupes = hooks.fakeDupes;
#endif

    currentSlot.store(SLOT_COUNT - 1, std::memory_order_release);
    failureReason.store(nullptr, std::memory_order_release);
    deviceLost.store(false, std::memory_order_release);
    created.store(true, std::memory_order_release);
    VKLOGI(
        "hwrender: interface version %u, %u frame slots (mask 0x%x), queue family %u",
        iface.interface_version,
        SLOT_COUNT,
        (1u << SLOT_COUNT) - 1,
        iface.queue_index
    );
    return true;
}

void VulkanHwRender::destroy() {
    bool hasObjects = false;
    for (const Slot& slot : slots) {
        hasObjects = hasObjects || slot.fence != VK_NULL_HANDLE || slot.commandPool != VK_NULL_HANDLE;
    }
    bool wasCreated = created.exchange(false, std::memory_order_acq_rel);
    if (!hasObjects) {
        return;
    }
    PresentBatch leftover;
    if (takePresentBatch(leftover)) {
        counters.commandBuffersDropped += leftover.commandBuffers.size();
        counters.semaphoresSkipped += leftover.waits.size();
        VKLOGW("hwrender: deferred frame of slot %u dropped at teardown", leftover.slot);
    }
    const VkDeviceFns& dev = context.device();
    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        Slot& slot = slots[i];
        bool submitted;
        {
            CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
            submitted = slot.submitted;
        }
        if (submitted && slot.fence != VK_NULL_HANDLE && !isDeviceLost()) {
            waitFence(slot.fence, "teardown");
        }
    }
    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        Slot& slot = slots[i];
        if (slot.commandPool != VK_NULL_HANDLE) {
            dev.vkDestroyCommandPool(dev.device, slot.commandPool, nullptr);
        }
        if (slot.fence != VK_NULL_HANDLE) {
            dev.vkDestroyFence(dev.device, slot.fence, nullptr);
        }
    }
    if (wasCreated) {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            counters.commandBuffersDropped += pendingCommandBuffers.size() + batchCommandBuffers.size();
        }
#ifndef NDEBUG
        logCounters("teardown");
#endif
    }
    for (Slot& slot : slots) {
        CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
        slot.fence = VK_NULL_HANDLE;
        slot.commandPool = VK_NULL_HANDLE;
        slot.commandBuffer = VK_NULL_HANDLE;
        slot.submitted = false;
        finishPresentPending(slot);
    }
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        imageSet = false;
        pendingSemaphores.clear();
        commandBuffersSet = false;
        pendingCommandBuffers.clear();
        signalSemaphoreSet = false;
        pendingSignalSemaphore = VK_NULL_HANDLE;
        clearBatchLocked();
        batchNewFrame = false;
        drawImage = PresentImage();
        deferredBatch = PresentBatch();
    }
    VKLOGI("hwrender: frame slots destroyed");
}

void VulkanHwRender::quiesce() {
    if (!created.load(std::memory_order_acquire)) {
        return;
    }
    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        Slot& slot = slots[i];
        bool submitted;
        VkFence fence;
        {
            CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
            submitted = slot.submitted;
            fence = slot.fence;
        }
        if (submitted && fence != VK_NULL_HANDLE && !isDeviceLost()) {
            waitFence(fence, "teardown step 2");
        }
    }
    if (!isDeviceLost()) {
        const VkDeviceFns& dev = context.device();
        CheckedLock queueLock(context.queueMutex(), VkLockOrder::QUEUE);
        VkResult result = dev.vkQueueWaitIdle(context.queue());
        if (result == VK_ERROR_DEVICE_LOST) {
            markDeviceLost("LOST (teardown queue idle)");
        } else if (result != VK_SUCCESS) {
            VKLOGE("hwrender: teardown: vkQueueWaitIdle failed: %d", result);
        }
    }
    VKLOGI("teardown: step 2 slot fences waited, queue idle%s", isDeviceLost() ? " (device lost)" : "");
}

bool VulkanHwRender::waitFence(VkFence fence, const char* where) {
    VkLockOrder::beforeFenceWait(where);
    const VkDeviceFns& dev = context.device();
    uint64_t waitedNs = 0;
    while (true) {
        VkResult result = dev.vkWaitForFences(dev.device, 1, &fence, VK_TRUE, HW_FENCE_WAIT_STEP_NS);
        bool stalled = result == VK_SUCCESS && debugStallStep();
        if (stalled) {
            result = VK_TIMEOUT;
        }
        if (result == VK_SUCCESS) {
            return true;
        }
        if (result == VK_ERROR_DEVICE_LOST) {
            markDeviceLost("LOST (fence wait)");
            return false;
        }
        if (result != VK_TIMEOUT) {
            VKLOGE("hwrender: %s: vkWaitForFences failed: %d", where, result);
            markDeviceLost("LOST (fence wait error)");
            return false;
        }
        waitedNs += HW_FENCE_WAIT_STEP_NS;
        VkResult status = stalled ? VK_NOT_READY : dev.vkGetFenceStatus(dev.device, fence);
        if (status == VK_SUCCESS) {
            return true;
        }
        if (status == VK_ERROR_DEVICE_LOST) {
            markDeviceLost("LOST (fence status)");
            return false;
        }
        if (status != VK_NOT_READY) {
            VKLOGE("hwrender: %s: vkGetFenceStatus failed: %d", where, status);
            markDeviceLost("LOST (fence status error)");
            return false;
        }
        if (waitedNs >= HW_FENCE_WAIT_LIMIT_NS) {
            markDeviceLost("TIMEOUT");
            return false;
        }
        VKLOGW("hwrender: %s: fence not signaled after %llu ms, still waiting", where, asULL(waitedNs / 1000000ull));
    }
}

bool VulkanHwRender::debugStallStep() {
#ifndef NDEBUG
    int64_t until = debugStallUntilNs.load(std::memory_order_acquire);
    if (until == 0) {
        return false;
    }
    int64_t now = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count());
    if (now >= until) {
        return false;
    }
    int64_t remaining = until - now;
    int64_t step = static_cast<int64_t>(HW_FENCE_WAIT_STEP_NS);
    std::this_thread::sleep_for(std::chrono::nanoseconds(std::min(remaining, step)));
    return remaining > step;
#else
    return false;
#endif
}

void VulkanHwRender::markDeviceLost(const char* reason) {
    const char* expected = nullptr;
    failureReason.compare_exchange_strong(expected, reason, std::memory_order_acq_rel);
    if (!deviceLost.exchange(true, std::memory_order_acq_rel)) {
        VKLOGE("hwrender: device lost, reason %s", reason);
    }
}

void VulkanHwRender::markSessionFailed(const char* reason) {
    const char* expected = nullptr;
    if (failureReason.compare_exchange_strong(expected, reason, std::memory_order_acq_rel)) {
        VKLOGE("hwrender: session failed, reason %s", reason);
    }
}

const char* VulkanHwRender::sessionFailureReason() const {
    const char* reason = failureReason.load(std::memory_order_acquire);
    return reason != nullptr ? reason : "";
}

void VulkanHwRender::noteCallerThread() {
    std::thread::id owner = runThread.load(std::memory_order_acquire);
    if (owner != std::thread::id() && owner != std::this_thread::get_id()) {
        counters.setCallsOtherThread++;
    }
}

void VulkanHwRender::clearBatchLocked() {
    batchWaitSemaphores.clear();
    batchWaitStages.clear();
    batchCommandBuffers.clear();
    batchSignalSemaphores.clear();
    batchTransfer = OwnershipTransfer();
}

bool VulkanHwRender::beginSlot() {
    if (!created.load(std::memory_order_acquire) || isDeviceLost()) {
        return false;
    }
#ifndef NDEBUG
    if (debugForceLost && counters.slotsBegun.load(std::memory_order_relaxed) >= HW_DEBUG_LOST_AFTER_SLOTS) {
        markDeviceLost("DEBUG (hook lostafter)");
        return false;
    }
    if (debugStallMs > 0 && !debugStallArmed && counters.slotsBegun.load(std::memory_order_relaxed) >= HW_DEBUG_LOST_AFTER_SLOTS) {
        debugStallArmed = true;
        int64_t now = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count());
        debugStallUntilNs.store(now + static_cast<int64_t>(debugStallMs) * 1000000ll, std::memory_order_release);
        VKLOGW("hwrender: debug hook stalls fence waits for %u ms", debugStallMs);
    }
#endif
    uint32_t previous = currentSlot.load(std::memory_order_acquire);
    uint32_t index = (previous + 1) % SLOT_COUNT;
    Slot& slot = slots[index];
    bool submitted;
    VkFence fence;
    {
        CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
        submitted = slot.submitted;
        fence = slot.fence;
    }
    if (submitted && !waitFence(fence, "beginSlot")) {
        return false;
    }
    const VkDeviceFns& dev = context.device();
    VkResult result = dev.vkResetCommandPool(dev.device, slot.commandPool, 0);
    if (result != VK_SUCCESS) {
        VKLOGE("hwrender: vkResetCommandPool(slot %u) failed: %d", index, result);
        markDeviceLost(result == VK_ERROR_DEVICE_LOST ? "LOST (command pool reset)" : "command pool reset error");
        return false;
    }
    runThread.store(std::this_thread::get_id(), std::memory_order_release);
    currentSlot.store(index, std::memory_order_release);
    counters.slotsBegun++;
    if (index != previous) {
        counters.syncIndexChanges++;
    }
#ifndef NDEBUG
    if (debugLongRun) {
        std::this_thread::sleep_for(std::chrono::milliseconds(4000));
    } else if (debugSlowRun) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    }
#endif
    return true;
}

void VulkanHwRender::recordOwnershipAcquire(
    VkCommandBuffer commandBuffer,
    const OwnershipTransfer& transfer,
    VkPipelineStageFlags dstStage
) {
    const VkDeviceFns& dev = context.device();
    VkImageMemoryBarrier acquire {};
    acquire.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    acquire.srcAccessMask = 0;
    acquire.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    acquire.oldLayout = transfer.layout;
    acquire.newLayout = transfer.layout;
    acquire.srcQueueFamilyIndex = transfer.srcFamily;
    acquire.dstQueueFamilyIndex = context.queueFamilyIndex();
    acquire.image = transfer.image;
    acquire.subresourceRange = transfer.range;
    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        dstStage,
        0,
        0, nullptr,
        0, nullptr,
        1, &acquire
    );
}

void VulkanHwRender::recordOwnershipRelease(
    VkCommandBuffer commandBuffer,
    const OwnershipTransfer& transfer,
    VkPipelineStageFlags srcStage
) {
    const VkDeviceFns& dev = context.device();
    VkImageMemoryBarrier release {};
    release.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    release.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    release.dstAccessMask = 0;
    release.oldLayout = transfer.layout;
    release.newLayout = transfer.layout;
    release.srcQueueFamilyIndex = context.queueFamilyIndex();
    release.dstQueueFamilyIndex = transfer.srcFamily;
    release.image = transfer.image;
    release.subresourceRange = transfer.range;
    dev.vkCmdPipelineBarrier(
        commandBuffer,
        srcStage,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0,
        0, nullptr,
        0, nullptr,
        1, &release
    );
}

bool VulkanHwRender::recordOwnershipTransfer(Slot& slot, const OwnershipTransfer& transfer) {
    const VkDeviceFns& dev = context.device();
    VkCommandBufferBeginInfo beginInfo {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = dev.vkBeginCommandBuffer(slot.commandBuffer, &beginInfo);
    if (result != VK_SUCCESS) {
        VKLOGE("hwrender: vkBeginCommandBuffer failed: %d", result);
        return false;
    }
    recordOwnershipAcquire(slot.commandBuffer, transfer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    recordOwnershipRelease(slot.commandBuffer, transfer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    result = dev.vkEndCommandBuffer(slot.commandBuffer);
    if (result != VK_SUCCESS) {
        VKLOGE("hwrender: vkEndCommandBuffer failed: %d", result);
        return false;
    }
    return true;
}

void VulkanHwRender::finishPresentPending(Slot& slot) {
    slot.presentPending = false;
    slot.presentDone.notify_all();
}

VkResult VulkanHwRender::submitSlot(
    PresentBatch& batch,
    const std::vector<VkCommandBuffer>& commandBuffers,
    const std::vector<VkSemaphore>& extraWaits,
    const std::vector<VkPipelineStageFlags>& extraWaitStages,
    const std::vector<VkSemaphore>& extraSignals,
    const VkPresentInfoKHR* presentInfo,
    VkResult* presentResult
) {
    Slot& slot = slots[batch.slot];
    std::vector<VkSemaphore> waits = extraWaits;
    std::vector<VkPipelineStageFlags> waitStages = extraWaitStages;
    waits.insert(waits.end(), batch.waits.begin(), batch.waits.end());
    waitStages.insert(waitStages.end(), batch.waitStages.begin(), batch.waitStages.end());
    std::vector<VkSemaphore> signals = extraSignals;
    signals.insert(signals.end(), batch.signals.begin(), batch.signals.end());

    VkSubmitInfo submitInfo {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.waitSemaphoreCount = static_cast<uint32_t>(waits.size());
    submitInfo.pWaitSemaphores = waits.empty() ? nullptr : waits.data();
    submitInfo.pWaitDstStageMask = waitStages.empty() ? nullptr : waitStages.data();
    submitInfo.commandBufferCount = static_cast<uint32_t>(commandBuffers.size());
    submitInfo.pCommandBuffers = commandBuffers.empty() ? nullptr : commandBuffers.data();
    submitInfo.signalSemaphoreCount = static_cast<uint32_t>(signals.size());
    submitInfo.pSignalSemaphores = signals.empty() ? nullptr : signals.data();

    const VkDeviceFns& dev = context.device();
    VkResult result;
    {
        CheckedLock queueLock(context.queueMutex(), VkLockOrder::QUEUE);
        {
            VkLockOrder::acquired(VkLockOrder::SLOT);
            std::unique_lock<std::mutex> slotLock(slot.mutex);
            bool waitersTimedOut = false;
            if (slot.fenceWaiters > 0) {
                counters.resetWaitsForFenceWaiters++;
                uint64_t waitedNs = 0;
                while (slot.fenceWaiters > 0) {
                    if (waitedNs >= HW_FENCE_WAIT_LIMIT_NS) {
                        waitersTimedOut = true;
                        break;
                    }
                    slot.waitersDone.wait_for(slotLock, std::chrono::nanoseconds(HW_FENCE_WAIT_STEP_NS));
                    waitedNs += HW_FENCE_WAIT_STEP_NS;
                }
            }
            if (waitersTimedOut) {
                markDeviceLost("TIMEOUT (fence waiters)");
                result = VK_TIMEOUT;
            } else {
                result = dev.vkResetFences(dev.device, 1, &slot.fence);
                if (result != VK_SUCCESS) {
                    slot.submitted = false;
                } else {
                    slot.fenceResets++;
#ifndef NDEBUG
                    if (debugSubmitLost && counters.submits.load(std::memory_order_relaxed) >= HW_DEBUG_LOST_AFTER_SLOTS) {
                        VKLOGW("hwrender: debug hook returns VK_ERROR_DEVICE_LOST from vkQueueSubmit (slot %u)", batch.slot);
                        result = VK_ERROR_DEVICE_LOST;
                    } else {
                        result = dev.vkQueueSubmit(context.queue(), 1, &submitInfo, slot.fence);
                    }
#else
                    result = dev.vkQueueSubmit(context.queue(), 1, &submitInfo, slot.fence);
#endif
                    slot.submitted = result == VK_SUCCESS;
                    if (slot.submitted) {
                        slot.fenceSubmits++;
                    }
                }
            }
            finishPresentPending(slot);
            slotLock.unlock();
            VkLockOrder::released(VkLockOrder::SLOT);
        }
        if (result == VK_SUCCESS && presentInfo != nullptr && presentResult != nullptr) {
            VkLockOrder::beforeAcquireOrPresent("vkQueuePresentKHR");
            auto presentStart = std::chrono::steady_clock::now();
            *presentResult = dev.vkQueuePresentKHR(context.queue(), presentInfo);
            presentCallNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - presentStart
            ).count());
        }
    }
    batch.pending = false;
    if (result != VK_SUCCESS) {
        VKLOGE("hwrender: slot %u fence reset or submit failed: %d", batch.slot, result);
        counters.commandBuffersDropped += batch.commandBuffers.size();
        markDeviceLost(result == VK_ERROR_DEVICE_LOST ? "LOST (submit)" : "submit error");
        return result;
    }

    counters.submits++;
    counters.semaphoresWaited += batch.waits.size();
    counters.commandBuffersSubmitted += batch.commandBuffers.size();
    counters.signalSemaphoresSignaled += batch.signals.size();
#ifndef NDEBUG
    if (counters.submits.load() % HW_PERIODIC_LOG_SLOTS == 0) {
        logCounters("periodic");
    }
#endif
    return VK_SUCCESS;
}

void VulkanHwRender::debugTagInput(int64_t eventNs) {
#ifndef NDEBUG
    if (eventNs <= 0) {
        return;
    }
    struct timespec now {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        int64_t nowNs = static_cast<int64_t>(now.tv_sec) * 1000000000ll + now.tv_nsec;
        int64_t ageNs = nowNs - eventNs;
        debugInputTags++;
        if (debugInputTags <= 3 || ageNs < 0 || ageNs > 1000000000ll) {
            VKLOGI("hwrender: input tag #%u reached the render thread %.3f ms after the event", debugInputTags, ageNs / 1e6);
        }
    }
    debugInputPending.store(eventNs, std::memory_order_release);
#else
    (void) eventNs;
#endif
}

void VulkanHwRender::debugMarkInputRead() {
#ifndef NDEBUG
    int64_t pending = debugInputPending.load(std::memory_order_relaxed);
    if (pending == 0 || !debugInputPending.compare_exchange_strong(pending, 0, std::memory_order_acq_rel)) {
        return;
    }
    struct timespec now {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return;
    }
    debugInputReadAt.store(static_cast<int64_t>(now.tv_sec) * 1000000000ll + now.tv_nsec, std::memory_order_relaxed);
    debugInputRead.store(pending, std::memory_order_release);
#endif
}

bool VulkanHwRender::debugTakeInputRead(int64_t& eventNs, int64_t& readNs) {
#ifndef NDEBUG
    int64_t event = debugInputRead.exchange(0, std::memory_order_acq_rel);
    if (event == 0) {
        return false;
    }
    eventNs = event;
    readNs = debugInputReadAt.load(std::memory_order_relaxed);
    return true;
#else
    (void) eventNs;
    (void) readNs;
    return false;
#endif
}

void VulkanHwRender::submitConsumeOnly(PresentBatch& batch) {
    if (!batch.pending) {
        return;
    }
    Slot& slot = slots[batch.slot];
    if (isDeviceLost()) {
        counters.commandBuffersDropped += batch.commandBuffers.size();
        {
            CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
            finishPresentPending(slot);
        }
        batch.pending = false;
        return;
    }
    std::vector<VkCommandBuffer> commandBuffers = batch.commandBuffers;
    bool transferRecorded = false;
    if (batch.transfer.needed) {
        transferRecorded = recordOwnershipTransfer(slot, batch.transfer);
        if (transferRecorded) {
            commandBuffers.push_back(slot.commandBuffer);
        } else {
            VKLOGE("hwrender: ownership transfer not recorded, frame submitted without it");
        }
    }
    if (submitSlot(batch, commandBuffers, {}, {}, {}, nullptr, nullptr) != VK_SUCCESS) {
        return;
    }
    counters.consumeOnlySubmits++;
    if (transferRecorded) {
        counters.ownershipAcquires++;
        counters.ownershipReleases++;
    }
}

void VulkanHwRender::endSlot(bool deferPresent) {
    if (!created.load(std::memory_order_acquire)) {
        return;
    }
    PresentBatch batch;
    batch.slot = currentSlot.load(std::memory_order_acquire);
    batch.pending = true;
    PresentBatch stale;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        batch.waits.swap(batchWaitSemaphores);
        batch.waitStages.swap(batchWaitStages);
        batch.commandBuffers.swap(batchCommandBuffers);
        batch.signals.swap(batchSignalSemaphores);
        batch.transfer = batchTransfer;
        batch.newFrame = batchNewFrame;
        batch.image = drawImage;
        batchNewFrame = false;
        clearBatchLocked();
        if (deferPresent && deferredBatch.pending) {
            stale = std::move(deferredBatch);
            deferredBatch = PresentBatch();
        }
    }
    batch.skipDraw = !batch.newFrame && batch.image.set && batch.image.foreignFamily;
    if (deferPresent && batch.skipDraw) {
        counters.dupesSkippedForTransfer++;
    }

    if (stale.pending) {
        VKLOGE("hwrender: deferred frame of slot %u was never presented, consumed now", stale.slot);
        submitConsumeOnly(stale);
    }

    if (!deferPresent) {
        submitConsumeOnly(batch);
        return;
    }

    Slot& slot = slots[batch.slot];
    {
        CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
        slot.presentPending = true;
    }
    counters.deferredPresents++;
    std::lock_guard<std::mutex> lock(stateMutex);
    deferredBatch = std::move(batch);
}

bool VulkanHwRender::takePresentBatch(PresentBatch& out) {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!deferredBatch.pending) {
        return false;
    }
    out = std::move(deferredBatch);
    deferredBatch = PresentBatch();
    return true;
}

VkCommandBuffer VulkanHwRender::beginPresentCommands(const PresentBatch& batch) {
    const VkDeviceFns& dev = context.device();
    VkCommandBuffer commandBuffer = slots[batch.slot].commandBuffer;
    VkCommandBufferBeginInfo beginInfo {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = dev.vkBeginCommandBuffer(commandBuffer, &beginInfo);
    if (result != VK_SUCCESS) {
        VKLOGE("hwrender: vkBeginCommandBuffer (present) failed: %d", result);
        return VK_NULL_HANDLE;
    }
    return commandBuffer;
}

VkResult VulkanHwRender::submitPresentBatch(
    PresentBatch& batch,
    VkCommandBuffer frontendCommands,
    VkSemaphore acquireSemaphore,
    VkSemaphore renderDone,
    VkPipelineStageFlags coreWaitStage,
    const VkPresentInfoKHR* presentInfo,
    VkResult* presentResult
) {
    for (VkPipelineStageFlags& stage : batch.waitStages) {
        stage = coreWaitStage;
    }
    std::vector<VkCommandBuffer> commandBuffers = batch.commandBuffers;
    commandBuffers.push_back(frontendCommands);
    VkResult result = submitSlot(
        batch,
        commandBuffers,
        {acquireSemaphore},
        {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT},
        {renderDone},
        presentInfo,
        presentResult
    );
    if (result == VK_SUCCESS) {
        counters.presentSubmits++;
        if (batch.transfer.needed) {
            counters.ownershipAcquires++;
            counters.ownershipReleases++;
        }
    }
    return result;
}

bool VulkanHwRender::waitPresentFence(const PresentBatch& batch) {
    Slot& slot = slots[batch.slot];
    bool submitted;
    VkFence fence;
    {
        CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
        submitted = slot.submitted;
        fence = slot.fence;
    }
    return !submitted || waitFence(fence, "readback");
}

void VulkanHwRender::onVideoRefresh(bool valid, bool softwareFrame, unsigned width, unsigned height) {
    std::lock_guard<std::mutex> lock(stateMutex);
    bool usedCommandBuffers = commandBuffersSet;
    if (commandBuffersSet) {
        batchCommandBuffers.insert(batchCommandBuffers.end(), pendingCommandBuffers.begin(), pendingCommandBuffers.end());
        pendingCommandBuffers.clear();
        commandBuffersSet = false;
    }

    if (softwareFrame) {
        counters.softwareFrames++;
        if (!loggedSoftwareFrame) {
            loggedSoftwareFrame = true;
            VKLOGW("hwrender: core sent a software frame in Vulkan mode, treated as a dupe");
        }
    }
    bool validFrame = valid && !softwareFrame;
    bool fakeDupe = false;
#ifndef NDEBUG
    if (validFrame && imageSet && debugFakeDupes) {
        debugValidFrames++;
        if (debugValidFrames % 2 == 0) {
            if (pendingSemaphores.empty() || usedCommandBuffers) {
                fakeDupe = true;
                counters.fakeDupes++;
            } else {
                counters.fakeDupesRefused++;
            }
        }
    }
#endif
    if (validFrame) {
        if (fakeDupe) {
            counters.dupeFrames++;
        } else {
            counters.validFrames++;
        }
        if (!imageSet && !loggedValidWithoutImage) {
            loggedValidWithoutImage = true;
            VKLOGW("hwrender: valid frame without set_image");
        }
        if (imageSet) {
            uint32_t ourFamily = context.queueFamilyIndex();
            bool formatChanged = !drawImage.set ||
                drawImage.image.create_info.format != image.create_info.format ||
                drawImage.image.image_layout != image.image_layout ||
                drawImage.width != width ||
                drawImage.height != height;
            drawImage.set = true;
            drawImage.image = image;
            drawImage.width = width;
            drawImage.height = height;
            drawImage.foreignFamily = imageSrcFamily != VK_QUEUE_FAMILY_IGNORED && imageSrcFamily != ourFamily;
            if (!fakeDupe) {
                batchNewFrame = true;
            }
            if (formatChanged) {
                VKLOGI(
                    "hwrender: core image %ux%u format %d layout %d view type %d src family %u",
                    width,
                    height,
                    static_cast<int>(image.create_info.format),
                    static_cast<int>(image.image_layout),
                    static_cast<int>(image.create_info.viewType),
                    imageSrcFamily
                );
            }
        }
    } else {
        counters.dupeFrames++;
    }

    if (!pendingSemaphores.empty()) {
        if (validFrame && imageSet && !usedCommandBuffers && !fakeDupe) {
            for (VkSemaphore semaphore : pendingSemaphores) {
                batchWaitSemaphores.push_back(semaphore);
                batchWaitStages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            }
            uint32_t ourFamily = context.queueFamilyIndex();
            if (imageSrcFamily != VK_QUEUE_FAMILY_IGNORED && imageSrcFamily != ourFamily) {
                batchTransfer.needed = true;
                batchTransfer.image = image.create_info.image;
                batchTransfer.layout = image.image_layout;
                batchTransfer.range = image.create_info.subresourceRange;
                batchTransfer.srcFamily = imageSrcFamily;
            }
        } else {
            counters.semaphoresSkipped += pendingSemaphores.size();
        }
        pendingSemaphores.clear();
    }

    if (signalSemaphoreSet) {
        if (pendingSignalSemaphore != VK_NULL_HANDLE) {
            batchSignalSemaphores.push_back(pendingSignalSemaphore);
        }
        pendingSignalSemaphore = VK_NULL_HANDLE;
        signalSemaphoreSet = false;
    }
}

void VulkanHwRender::setImage(
    void* handle,
    const struct retro_vulkan_image* newImage,
    uint32_t numSemaphores,
    const VkSemaphore* semaphores,
    uint32_t srcQueueFamily
) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return;
    }
    self->noteCallerThread();
    std::lock_guard<std::mutex> lock(self->stateMutex);
    self->counters.setImageCalls++;
    if (newImage != nullptr) {
        self->image = *newImage;
        self->image.create_info.pNext = nullptr;
        self->imageSet = true;
    } else {
        self->imageSet = false;
    }
    self->imageSrcFamily = srcQueueFamily;
    self->counters.semaphoresSkipped += self->pendingSemaphores.size();
    self->pendingSemaphores.clear();
    if (semaphores != nullptr && numSemaphores > 0) {
        self->pendingSemaphores.assign(semaphores, semaphores + numSemaphores);
        self->counters.semaphoresReceived += numSemaphores;
    }
}

uint32_t VulkanHwRender::getSyncIndex(void* handle) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return 0;
    }
    return self->currentSlot.load(std::memory_order_acquire);
}

uint32_t VulkanHwRender::getSyncIndexMask(void* handle) {
    return (1u << SLOT_COUNT) - 1;
}

void VulkanHwRender::setCommandBuffers(void* handle, uint32_t numCommandBuffers, const VkCommandBuffer* commandBuffers) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return;
    }
    self->noteCallerThread();
    std::lock_guard<std::mutex> lock(self->stateMutex);
    if (commandBuffers != nullptr && numCommandBuffers > 0) {
        self->pendingCommandBuffers.insert(
            self->pendingCommandBuffers.end(),
            commandBuffers,
            commandBuffers + numCommandBuffers
        );
        self->counters.commandBuffersReceived += numCommandBuffers;
    }
    self->commandBuffersSet = true;
}

void VulkanHwRender::waitSyncIndex(void* handle) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return;
    }
    self->counters.waitSyncIndexCalls++;
    std::thread::id owner = self->runThread.load(std::memory_order_acquire);
    if (owner != std::thread::id() && owner != std::this_thread::get_id()) {
        self->counters.waitSyncIndexOtherThread++;
    }
    if (!self->created.load(std::memory_order_acquire) || self->isDeviceLost()) {
        return;
    }
    auto start = std::chrono::steady_clock::now();
    Slot& slot = self->slots[self->currentSlot.load(std::memory_order_acquire)];
    bool submitted;
    VkFence fence;
    bool presentTimedOut = false;
    {
        VkLockOrder::acquired(VkLockOrder::SLOT);
        std::unique_lock<std::mutex> slotLock(slot.mutex);
        if (slot.presentPending) {
            self->counters.waitSyncIndexPresentPending++;
            uint64_t waitedNs = 0;
            while (slot.presentPending && !self->isDeviceLost()) {
                if (waitedNs >= HW_FENCE_WAIT_LIMIT_NS) {
                    presentTimedOut = true;
                    break;
                }
                slot.presentDone.wait_for(slotLock, std::chrono::nanoseconds(HW_FENCE_WAIT_STEP_NS));
                waitedNs += HW_FENCE_WAIT_STEP_NS;
            }
        }
        submitted = slot.submitted && !presentTimedOut;
        fence = slot.fence;
        if (submitted) {
            slot.fenceWaiters++;
        }
        slotLock.unlock();
        VkLockOrder::released(VkLockOrder::SLOT);
    }
    if (presentTimedOut) {
        self->markDeviceLost("TIMEOUT (present pending)");
        return;
    }
    if (submitted) {
        self->waitFence(fence, "wait_sync_index");
        CheckedLock slotLock(slot.mutex, VkLockOrder::SLOT);
        slot.fenceWaiters--;
        slot.waitersDone.notify_all();
    }
    auto waited = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    if (waited.count() > 0) {
        self->counters.waitSyncIndexBlocked++;
    }
}

void VulkanHwRender::lockQueue(void* handle) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return;
    }
    VkLockOrder::acquired(VkLockOrder::QUEUE);
    self->context.queueMutex().lock();
    self->counters.lockQueueCalls++;
}

void VulkanHwRender::unlockQueue(void* handle) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return;
    }
    self->counters.unlockQueueCalls++;
    self->context.queueMutex().unlock();
    VkLockOrder::released(VkLockOrder::QUEUE);
}

void VulkanHwRender::setSignalSemaphore(void* handle, VkSemaphore semaphore) {
    auto* self = static_cast<VulkanHwRender*>(handle);
    if (self == nullptr) {
        return;
    }
    self->noteCallerThread();
    std::lock_guard<std::mutex> lock(self->stateMutex);
    self->pendingSignalSemaphore = semaphore;
    self->signalSemaphoreSet = true;
    if (semaphore != VK_NULL_HANDLE) {
        self->counters.signalSemaphoresReceived++;
    }
}

#ifndef NDEBUG
void VulkanHwRender::logCounters(const char* when) {
    uint64_t pendingSemaphoreCount;
    uint64_t pendingCommandBufferCount;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        pendingSemaphoreCount = pendingSemaphores.size() + batchWaitSemaphores.size();
        pendingCommandBufferCount = pendingCommandBuffers.size() + batchCommandBuffers.size();
    }
    uint64_t semReceived = counters.semaphoresReceived.load();
    uint64_t semWaited = counters.semaphoresWaited.load();
    uint64_t semSkipped = counters.semaphoresSkipped.load();
    uint64_t cmdReceived = counters.commandBuffersReceived.load();
    uint64_t cmdSubmitted = counters.commandBuffersSubmitted.load();
    uint64_t cmdDropped = counters.commandBuffersDropped.load();
    uint64_t sigReceived = counters.signalSemaphoresReceived.load();
    uint64_t sigSignaled = counters.signalSemaphoresSignaled.load();
    uint64_t acquires = counters.ownershipAcquires.load();
    uint64_t releases = counters.ownershipReleases.load();
    uint64_t locks = counters.lockQueueCalls.load();
    uint64_t unlocks = counters.unlockQueueCalls.load();
    bool i1 = semReceived == semWaited + semSkipped + pendingSemaphoreCount;
    bool i2 = cmdReceived == cmdSubmitted + cmdDropped + pendingCommandBufferCount;
    bool i4 = acquires == releases;
    bool i6 = locks == unlocks;
    bool i9 = true;
    for (const Slot& slot : slots) {
        i9 = i9 && slot.fenceResets == slot.fenceSubmits;
    }

    VKLOGI(
        "hwrender %s: slots %llu, submits %llu, set_image %llu, frames valid %llu dupe %llu software %llu, "
        "wait_sync_index %llu (other thread %llu, present pending %llu), reset waits for fence waiters %llu, "
        "set calls from another thread %llu, "
        "submits present %llu consume-only %llu deferred %llu",
        when,
        asULL(counters.slotsBegun.load()),
        asULL(counters.submits.load()),
        asULL(counters.setImageCalls.load()),
        asULL(counters.validFrames.load()),
        asULL(counters.dupeFrames.load()),
        asULL(counters.softwareFrames.load()),
        asULL(counters.waitSyncIndexCalls.load()),
        asULL(counters.waitSyncIndexOtherThread.load()),
        asULL(counters.waitSyncIndexPresentPending.load()),
        asULL(counters.resetWaitsForFenceWaiters.load()),
        asULL(counters.setCallsOtherThread.load()),
        asULL(counters.presentSubmits.load()),
        asULL(counters.consumeOnlySubmits.load()),
        asULL(counters.deferredPresents.load())
    );
    VKLOGI(
        "hwrender %s: I1 semaphores received %llu waited %llu skipped %llu pending %llu %s; "
        "I2 command buffers received %llu submitted %llu dropped %llu pending %llu %s; "
        "I3 signal semaphores received %llu signaled %llu",
        when,
        asULL(semReceived), asULL(semWaited), asULL(semSkipped), asULL(pendingSemaphoreCount), i1 ? "OK" : "MISMATCH",
        asULL(cmdReceived), asULL(cmdSubmitted), asULL(cmdDropped), asULL(pendingCommandBufferCount), i2 ? "OK" : "MISMATCH",
        asULL(sigReceived), asULL(sigSignaled)
    );
    VKLOGI(
        "hwrender %s: I4 ownership acquires %llu releases %llu %s; I6 lock_queue %llu unlock_queue %llu %s; "
        "I9 fence resets/submits slot0 %llu/%llu slot1 %llu/%llu %s; lock-order violations %u; device lost %s",
        when,
        asULL(acquires), asULL(releases), i4 ? "OK" : "MISMATCH",
        asULL(locks), asULL(unlocks), i6 ? "OK" : "MISMATCH",
        asULL(slots[0].fenceResets), asULL(slots[0].fenceSubmits),
        asULL(slots[1].fenceResets), asULL(slots[1].fenceSubmits),
        i9 ? "OK" : "MISMATCH",
        VkLockOrder::violations(),
        yesNo(isDeviceLost())
    );
    VKLOGI(
        "hwrender %s: sync index changes %llu of %llu slots, wait_sync_index blocked %llu, "
        "dupes skipped for ownership transfer %llu, debug dupes %llu refused %llu",
        when,
        asULL(counters.syncIndexChanges.load()),
        asULL(counters.slotsBegun.load()),
        asULL(counters.waitSyncIndexBlocked.load()),
        asULL(counters.dupesSkippedForTransfer.load()),
        asULL(counters.fakeDupes.load()),
        asULL(counters.fakeDupesRefused.load())
    );
}
#endif

}
