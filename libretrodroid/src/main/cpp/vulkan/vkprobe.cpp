#include "vkprobe.h"

#include "vkloader.h"

#include <dlfcn.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

namespace libretrodroid {

namespace {

const char* const FORCED_DLOPEN_FAILURE_LIBRARY = "libdoesnotexist_vk.so";
#ifndef NDEBUG
const char* const VALIDATION_LAYER_NAME = "VK_LAYER_KHRONOS_validation";
#endif
const size_t SHA256_PREFIX_LENGTH = 16;

std::string versionString(uint32_t version) {
    char buffer[48];
    snprintf(
        buffer,
        sizeof(buffer),
        "%u.%u.%u",
        VK_API_VERSION_MAJOR(version),
        VK_API_VERSION_MINOR(version),
        VK_API_VERSION_PATCH(version)
    );
    return buffer;
}

std::string resultString(const char* step, VkResult result) {
    char buffer[96];
    snprintf(buffer, sizeof(buffer), "%s:%d", step, static_cast<int>(result));
    return buffer;
}

const char* yesNo(bool value) {
    return value ? "yes" : "no";
}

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

std::string printableName(const char* name, size_t maxLength) {
    std::string result(name, strnlen(name, maxLength));
    for (char& c : result) {
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7f) {
            c = '?';
        }
    }
    return result;
}

class ProbeInstance {
public:
    ProbeInstance(VkInstance instance, PFN_vkDestroyInstance destroyInstance)
        : instance(instance), destroyInstance(destroyInstance) { }

    ~ProbeInstance() {
        if (instance == VK_NULL_HANDLE) {
            return;
        }
        if (destroyInstance == nullptr) {
            VKLOGE("vkprobe: vkDestroyInstance not available, probe instance leaked");
            return;
        }
        destroyInstance(instance, nullptr);
    }

    ProbeInstance(const ProbeInstance&) = delete;
    ProbeInstance& operator=(const ProbeInstance&) = delete;

private:
    VkInstance instance;
    PFN_vkDestroyInstance destroyInstance;
};

void setFailure(VulkanSupportInfo& info, const std::string& reason) {
    if (info.failureReason.empty()) {
        info.failureReason = reason;
    }
}

void addFlagSource(VulkanSupportInfo& info, const std::string& line) {
    if (!info.flagSources.empty()) {
        info.flagSources += "\n";
    }
    info.flagSources += line;
}

void probeFeatures(
    VulkanSupportInfo& info,
    const VkInstanceFns& fns,
    VkPhysicalDevice physicalDevice,
    const std::set<std::string>& deviceExtensions,
    bool instanceHasGpdp2
) {
    bool listed16 = deviceExtensions.count(VK_KHR_16BIT_STORAGE_EXTENSION_NAME) > 0;
    bool listed8 = deviceExtensions.count(VK_KHR_8BIT_STORAGE_EXTENSION_NAME) > 0;
    bool listedFloat16Int8 = deviceExtensions.count(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) > 0;
    bool listedTimeline = deviceExtensions.count(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME) > 0;
    bool listedExternalMemoryHost = deviceExtensions.count(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) > 0;

    PFN_vkGetPhysicalDeviceFeatures2 getFeatures2 = nullptr;
    const char* queryPath = "none";
    if (info.effectiveApiVersion >= VK_API_VERSION_1_1 && fns.vkGetPhysicalDeviceFeatures2 != nullptr) {
        getFeatures2 = fns.vkGetPhysicalDeviceFeatures2;
        queryPath = "vkGetPhysicalDeviceFeatures2";
    } else if (instanceHasGpdp2 && fns.vkGetPhysicalDeviceFeatures2KHR != nullptr) {
        getFeatures2 = fns.vkGetPhysicalDeviceFeatures2KHR;
        queryPath = "vkGetPhysicalDeviceFeatures2KHR";
    }

    bool chain16 = getFeatures2 != nullptr && (info.effectiveApiVersion >= VK_API_VERSION_1_1 || listed16);
    bool chain8 = getFeatures2 != nullptr && listed8;
    bool chainFloat16Int8 = getFeatures2 != nullptr && listedFloat16Int8;
    bool chainTimeline = getFeatures2 != nullptr && listedTimeline;

    VkPhysicalDevice16BitStorageFeatures storage16Features {};
    storage16Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
    VkPhysicalDevice8BitStorageFeaturesKHR storage8Features {};
    storage8Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES_KHR;
    VkPhysicalDeviceShaderFloat16Int8FeaturesKHR float16Int8Features {};
    float16Int8Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR;
    VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timelineFeatures {};
    timelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR;

    VkPhysicalDeviceFeatures2 features2 {};
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    void** next = &features2.pNext;
    if (chain16) {
        *next = &storage16Features;
        next = &storage16Features.pNext;
    }
    if (chain8) {
        *next = &storage8Features;
        next = &storage8Features.pNext;
    }
    if (chainFloat16Int8) {
        *next = &float16Int8Features;
        next = &float16Int8Features.pNext;
    }
    if (chainTimeline) {
        *next = &timelineFeatures;
        next = &timelineFeatures.pNext;
    }

    if (getFeatures2 != nullptr) {
        getFeatures2(physicalDevice, &features2);
    }

    info.storage16 = chain16 && storage16Features.storageBuffer16BitAccess == VK_TRUE;
    info.storage8 = chain8 && storage8Features.storageBuffer8BitAccess == VK_TRUE;
    info.float16Int8 = chainFloat16Int8 && float16Int8Features.shaderFloat16 == VK_TRUE && float16Int8Features.shaderInt8 == VK_TRUE;
    info.timelineSemaphore = chainTimeline && timelineFeatures.timelineSemaphore == VK_TRUE;
    info.externalMemoryHost = listedExternalMemoryHost;

    char line[256];
    snprintf(line, sizeof(line), "query: %s (effective API %s)", queryPath, versionString(info.effectiveApiVersion).c_str());
    addFlagSource(info, line);
    snprintf(
        line,
        sizeof(line),
        "storage16: VK_KHR_16bit_storage listed=%s chained=%s storageBuffer16BitAccess=%u",
        yesNo(listed16),
        yesNo(chain16),
        chain16 ? storage16Features.storageBuffer16BitAccess : 0u
    );
    addFlagSource(info, line);
    snprintf(
        line,
        sizeof(line),
        "storage8: VK_KHR_8bit_storage listed=%s chained=%s storageBuffer8BitAccess=%u",
        yesNo(listed8),
        yesNo(chain8),
        chain8 ? storage8Features.storageBuffer8BitAccess : 0u
    );
    addFlagSource(info, line);
    snprintf(
        line,
        sizeof(line),
        "float16Int8: VK_KHR_shader_float16_int8 listed=%s chained=%s shaderFloat16=%u shaderInt8=%u",
        yesNo(listedFloat16Int8),
        yesNo(chainFloat16Int8),
        chainFloat16Int8 ? float16Int8Features.shaderFloat16 : 0u,
        chainFloat16Int8 ? float16Int8Features.shaderInt8 : 0u
    );
    addFlagSource(info, line);
    snprintf(
        line,
        sizeof(line),
        "timelineSemaphore: VK_KHR_timeline_semaphore listed=%s chained=%s timelineSemaphore=%u",
        yesNo(listedTimeline),
        yesNo(chainTimeline),
        chainTimeline ? timelineFeatures.timelineSemaphore : 0u
    );
    addFlagSource(info, line);
    snprintf(
        line,
        sizeof(line),
        "externalMemoryHost: VK_EXT_external_memory_host listed=%s",
        yesNo(listedExternalMemoryHost)
    );
    addFlagSource(info, line);
}

void runProbe(VulkanSupportInfo& info) {
    VulkanProbeDebugHooks hooks = VkProbe::debugHooks();
    info.customDriverRequested = VkLoader::isCustomDriverConfigured();

    bool loaded = hooks.failDlopen ? VkLoader::load(FORCED_DLOPEN_FAILURE_LIBRARY) : VkLoader::load();
    const VkGlobalFns* global = VkLoader::globalFns();
    if (!loaded || global == nullptr) {
        std::string reason = VkLoader::lastLoadFailureReason();
        setFailure(info, !reason.empty() ? reason : "dlopen");
        return;
    }

    uint32_t realLoaderVersion = VkLoader::loaderVersion();
    info.loaderVersion = hooks.forceLoader10 ? VK_API_VERSION_1_0 : realLoaderVersion;
    if (hooks.forceLoader10) {
        VKLOGW("vkprobe: debug hook: loader %s treated as 1.0", versionString(realLoaderVersion).c_str());
    }

    std::vector<VkExtensionProperties> instanceExtensionProperties;
    VkResult result = enumerateAll<VkExtensionProperties>(
        [&](uint32_t* count, VkExtensionProperties* data) {
            return global->vkEnumerateInstanceExtensionProperties(nullptr, count, data);
        },
        instanceExtensionProperties
    );
    if (result != VK_SUCCESS) {
        setFailure(info, resultString("instance-extensions", result));
        return;
    }
    std::set<std::string> instanceExtensions = extensionNames(instanceExtensionProperties);
    bool hasSurface = instanceExtensions.count(VK_KHR_SURFACE_EXTENSION_NAME) > 0;
    bool hasAndroidSurface = instanceExtensions.count(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME) > 0;
    bool hasGpdp2 = instanceExtensions.count(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) > 0;
    VKLOGI(
        "vkprobe: instance extensions: %zu, VK_KHR_surface=%s VK_KHR_android_surface=%s VK_KHR_get_physical_device_properties2=%s",
        instanceExtensions.size(),
        yesNo(hasSurface),
        yesNo(hasAndroidSurface),
        yesNo(hasGpdp2)
    );
    if (!hasSurface || !hasAndroidSurface) {
        setFailure(info, "no-android-surface");
    }

    info.instanceVersion = VkLoader::instanceApiVersion(VK_API_VERSION_1_1, info.loaderVersion);
    bool enableGpdp2 = info.instanceVersion < VK_API_VERSION_1_1 && hasGpdp2;

    std::vector<const char*> enabledExtensions;
    if (enableGpdp2) {
        enabledExtensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    }

    std::vector<const char*> enabledLayers;
#ifndef NDEBUG
    std::vector<VkLayerProperties> layerProperties;
    result = enumerateAll<VkLayerProperties>(
        [&](uint32_t* count, VkLayerProperties* data) {
            return global->vkEnumerateInstanceLayerProperties(count, data);
        },
        layerProperties
    );
    if (result != VK_SUCCESS) {
        VKLOGW("vkprobe: vkEnumerateInstanceLayerProperties failed: %d", result);
    }
    for (const auto& layer : layerProperties) {
        if (strncmp(layer.layerName, VALIDATION_LAYER_NAME, VK_MAX_EXTENSION_NAME_SIZE) == 0) {
            enabledLayers.push_back(VALIDATION_LAYER_NAME);
            break;
        }
    }
    VKLOGI("vkprobe: %zu instance layers, validation %s", layerProperties.size(), enabledLayers.empty() ? "not present" : "enabled");
#endif

    VkApplicationInfo applicationInfo {};
    applicationInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    applicationInfo.pApplicationName = "LibretroDroid";
    applicationInfo.applicationVersion = 1;
    applicationInfo.pEngineName = "LibretroDroid";
    applicationInfo.engineVersion = 1;
    applicationInfo.apiVersion = info.instanceVersion;

    VkInstanceCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &applicationInfo;
    createInfo.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    createInfo.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExtensions.size());
    createInfo.ppEnabledExtensionNames = enabledExtensions.empty() ? nullptr : enabledExtensions.data();

    VkInstance instance = VK_NULL_HANDLE;
    result = global->vkCreateInstance(&createInfo, nullptr, &instance);
    if (result != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        setFailure(info, resultString("create-instance", result));
        return;
    }
    auto destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(
        global->vkGetInstanceProcAddr(instance, "vkDestroyInstance")
    );
    ProbeInstance probeInstance(instance, destroyInstance);
    VKLOGI(
        "vkprobe: instance %s created, VK_KHR_get_physical_device_properties2 %s",
        versionString(info.instanceVersion).c_str(),
        enableGpdp2 ? "enabled" : "not enabled"
    );

    VkInstanceLoadInfo loadInfo;
    loadInfo.instance = instance;
    loadInfo.apiVersion = info.instanceVersion;
    loadInfo.getPhysicalDeviceProperties2Khr = enableGpdp2;
    VkInstanceFns fns;
    if (!VkLoader::loadInstanceFns(loadInfo, fns)) {
        setFailure(info, "instance-functions");
        return;
    }

    std::vector<VkPhysicalDevice> physicalDevices;
    result = enumerateAll<VkPhysicalDevice>(
        [&](uint32_t* count, VkPhysicalDevice* data) {
            return fns.vkEnumeratePhysicalDevices(instance, count, data);
        },
        physicalDevices
    );
    if (result != VK_SUCCESS) {
        setFailure(info, resultString("enumerate-devices", result));
        return;
    }
    if (physicalDevices.empty()) {
        setFailure(info, "no-device");
        return;
    }

    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties chosenProperties {};
    for (size_t i = 0; i < physicalDevices.size(); i++) {
        VkPhysicalDeviceProperties properties {};
        fns.vkGetPhysicalDeviceProperties(physicalDevices[i], &properties);
        VkPhysicalDeviceType type = properties.deviceType;
        if (hooks.forceCpuDevice) {
            VKLOGW("vkprobe: debug hook: device %zu type %d treated as CPU", i, static_cast<int>(type));
            type = VK_PHYSICAL_DEVICE_TYPE_CPU;
        }
        VKLOGI(
            "vkprobe: device %zu: %s type %d vendor 0x%04x device 0x%04x api %s driver 0x%08x",
            i,
            printableName(properties.deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE).c_str(),
            static_cast<int>(type),
            properties.vendorID,
            properties.deviceID,
            versionString(properties.apiVersion).c_str(),
            properties.driverVersion
        );
        if (type == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            continue;
        }
        if (chosen == VK_NULL_HANDLE) {
            chosen = physicalDevices[i];
            chosenProperties = properties;
            chosenProperties.deviceType = type;
        }
    }
    if (chosen == VK_NULL_HANDLE) {
        info.deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
        setFailure(info, "cpu-only");
        return;
    }

    info.deviceApiVersion = chosenProperties.apiVersion;
    info.effectiveApiVersion = VkLoader::effectiveApiVersion(info.instanceVersion, chosenProperties.apiVersion);
    info.driverVersion = chosenProperties.driverVersion;
    info.vendorId = chosenProperties.vendorID;
    info.deviceId = chosenProperties.deviceID;
    info.deviceType = static_cast<int32_t>(chosenProperties.deviceType);
    info.deviceName = printableName(chosenProperties.deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE);

    std::vector<VkExtensionProperties> deviceExtensionProperties;
    result = enumerateAll<VkExtensionProperties>(
        [&](uint32_t* count, VkExtensionProperties* data) {
            return fns.vkEnumerateDeviceExtensionProperties(chosen, nullptr, count, data);
        },
        deviceExtensionProperties
    );
    if (result != VK_SUCCESS) {
        setFailure(info, resultString("device-extensions", result));
        return;
    }
    std::set<std::string> deviceExtensions = extensionNames(deviceExtensionProperties);
    if (hooks.hide8BitStorage && deviceExtensions.erase(VK_KHR_8BIT_STORAGE_EXTENSION_NAME) > 0) {
        VKLOGW("vkprobe: debug hook: VK_KHR_8bit_storage hidden");
    }
    VKLOGI("vkprobe: %zu device extensions", deviceExtensions.size());

    info.swapchain = deviceExtensions.count(VK_KHR_SWAPCHAIN_EXTENSION_NAME) > 0;
    if (!info.swapchain) {
        setFailure(info, "no-swapchain");
    }

    PFN_vkGetPhysicalDeviceProperties2 getProperties2 = nullptr;
    if (info.effectiveApiVersion >= VK_API_VERSION_1_1 && fns.vkGetPhysicalDeviceProperties2 != nullptr) {
        getProperties2 = fns.vkGetPhysicalDeviceProperties2;
    } else if (enableGpdp2 && fns.vkGetPhysicalDeviceProperties2KHR != nullptr) {
        getProperties2 = fns.vkGetPhysicalDeviceProperties2KHR;
    }
    bool hasDriverProps = info.effectiveApiVersion >= VK_API_VERSION_1_2 ||
        deviceExtensions.count(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME) > 0;
    if (getProperties2 != nullptr && hasDriverProps) {
        VkPhysicalDeviceDriverProperties driverProps {};
        driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 props2 {};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &driverProps;
        getProperties2(chosen, &props2);
        info.driverName = printableName(driverProps.driverName, VK_MAX_DRIVER_NAME_SIZE);
        info.driverInfo = printableName(driverProps.driverInfo, VK_MAX_DRIVER_INFO_SIZE);
    }

    if (info.customDriverRequested) {
        info.customDriverLoaded = VkLoader::isCustomDriverMappedInProcess();
        if (!info.customDriverLoaded) {
            VKLOGW(
                "vkprobe: custom driver %s was NOT mapped (hook fell back to system driver: %s / %s)",
                VkLoader::customDriverFullPath().c_str(),
                info.driverName.empty() ? "unknown" : info.driverName.c_str(),
                info.driverInfo.empty() ? "unknown" : info.driverInfo.c_str()
            );
            setFailure(info, "custom-driver-fallback");
        }
    }

    probeFeatures(info, fns, chosen, deviceExtensions, enableGpdp2);

    uint32_t queueFamilyCount = 0;
    fns.vkGetPhysicalDeviceQueueFamilyProperties(chosen, &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    if (queueFamilyCount > 0) {
        fns.vkGetPhysicalDeviceQueueFamilyProperties(chosen, &queueFamilyCount, queueFamilies.data());
        queueFamilies.resize(queueFamilyCount);
    }
    bool hasGraphicsCompute = false;
    const VkQueueFlags graphicsCompute = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    for (size_t i = 0; i < queueFamilies.size(); i++) {
        VKLOGI(
            "vkprobe: queue family %zu flags 0x%x count %u",
            i,
            queueFamilies[i].queueFlags,
            queueFamilies[i].queueCount
        );
        if ((queueFamilies[i].queueFlags & graphicsCompute) == graphicsCompute && queueFamilies[i].queueCount > 0) {
            hasGraphicsCompute = true;
        }
    }
    if (!hasGraphicsCompute) {
        setFailure(info, "no-graphics-compute-queue");
    }
}

void logSummary(const VulkanSupportInfo& info, long long elapsedMicros) {
    VKLOGI(
        "vkprobe: available=%s reason=%s loader=%s instance=%s device=%s effective=%s name=%s driverName=%s driverInfo=%s customRequested=%s customLoaded=%s type=%d vendor=0x%04x deviceId=0x%04x driver=0x%08x swapchain=%s storage16=%s storage8=%s float16Int8=%s timelineSemaphore=%s externalMemoryHost=%s time=%lldus",
        yesNo(info.available),
        info.failureReason.empty() ? "none" : info.failureReason.c_str(),
        versionString(info.loaderVersion).c_str(),
        versionString(info.instanceVersion).c_str(),
        versionString(info.deviceApiVersion).c_str(),
        versionString(info.effectiveApiVersion).c_str(),
        info.deviceName.empty() ? "none" : info.deviceName.c_str(),
        info.driverName.empty() ? "none" : info.driverName.c_str(),
        info.driverInfo.empty() ? "none" : info.driverInfo.c_str(),
        yesNo(info.customDriverRequested),
        yesNo(info.customDriverLoaded),
        info.deviceType,
        info.vendorId,
        info.deviceId,
        info.driverVersion,
        yesNo(info.swapchain),
        yesNo(info.storage16),
        yesNo(info.storage8),
        yesNo(info.float16Int8),
        yesNo(info.timelineSemaphore),
        yesNo(info.externalMemoryHost),
        elapsedMicros
    );
    std::istringstream lines(info.flagSources);
    std::string line;
    while (std::getline(lines, line)) {
        VKLOGI("vkprobe: %s", line.c_str());
    }
}

class Sha256 {
public:
    Sha256() = default;

    void update(const uint8_t* data, size_t length) {
        totalLength += length;
        updateBlockOnly(data, length);
    }

    std::string hexDigest() {
        uint64_t totalBits = totalLength * 8;
        uint8_t padding = 0x80;
        updateBlockOnly(&padding, 1);
        uint8_t zero = 0;
        while (bufferLength != 56) {
            updateBlockOnly(&zero, 1);
        }
        uint8_t lengthBytes[8];
        for (int i = 0; i < 8; i++) {
            lengthBytes[i] = static_cast<uint8_t>(totalBits >> (56 - i * 8));
        }
        updateBlockOnly(lengthBytes, 8);

        char hex[65];
        for (int i = 0; i < 8; i++) {
            snprintf(hex + i * 8, 9, "%08x", state[i]);
        }
        return std::string(hex, 64);
    }

private:
    static constexpr uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };

    static uint32_t rotr(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32 - n));
    }

    void updateBlockOnly(const uint8_t* data, size_t length) {
        while (length > 0) {
            size_t take = std::min(length, sizeof(buffer) - bufferLength);
            memcpy(buffer + bufferLength, data, take);
            bufferLength += take;
            data += take;
            length -= take;
            if (bufferLength == sizeof(buffer)) {
                transform(buffer);
                bufferLength = 0;
            }
        }
    }

    void transform(const uint8_t* block) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state[0];
        uint32_t b = state[1];
        uint32_t c = state[2];
        uint32_t d = state[3];
        uint32_t e = state[4];
        uint32_t f = state[5];
        uint32_t g = state[6];
        uint32_t h = state[7];

        for (int i = 0; i < 64; i++) {
            uint32_t bigSigma1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t choose = (e & f) ^ (~e & g);
            uint32_t t1 = h + bigSigma1 + choose + K[i] + w[i];
            uint32_t bigSigma0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = bigSigma0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }

    uint32_t state[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    uint8_t buffer[64] = {};
    size_t bufferLength = 0;
    uint64_t totalLength = 0;
};

constexpr uint32_t Sha256::K[64];

}

#ifndef NDEBUG
const char* const VkProbe::DEBUG_HOOKS_PROPERTY = "debug.libretrodroid.vkhooks";
#endif

VulkanSupportInfo VkProbe::query() {
    static std::mutex mutex;
    static bool cached = false;
    static VulkanSupportInfo cachedInfo;

    std::lock_guard<std::mutex> lock(mutex);
    if (cached) {
        return cachedInfo;
    }

    auto start = std::chrono::steady_clock::now();
    VulkanSupportInfo info;
    try {
        runProbe(info);
    } catch (std::exception& exception) {
        VKLOGE("vkprobe: exception: %s", exception.what());
        setFailure(info, "exception");
    } catch (...) {
        VKLOGE("vkprobe: unknown exception");
        setFailure(info, "exception");
    }
    info.available = info.failureReason.empty();
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);

    logSummary(info, static_cast<long long>(elapsed.count()));

    cachedInfo = info;
    cached = true;
    return cachedInfo;
}

VulkanProbeDebugHooks VkProbe::debugHooks() {
    VulkanProbeDebugHooks hooks;
#ifndef NDEBUG
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(DEBUG_HOOKS_PROPERTY, value) <= 0) {
        return hooks;
    }
    std::istringstream tokens(value);
    std::string token;
    while (std::getline(tokens, token, ',')) {
        if (token == "nodlopen") {
            hooks.failDlopen = true;
        } else if (token == "cpu") {
            hooks.forceCpuDevice = true;
        } else if (token == "no8bit") {
            hooks.hide8BitStorage = true;
        } else if (token == "loader10") {
            hooks.forceLoader10 = true;
        } else if (token == "loadfail") {
            hooks.forceLoadFail = true;
        } else if (token == "nocoredevice") {
            hooks.ignoreCoreDevice = true;
        } else if (token == "negv1") {
            hooks.negotiationV1 = true;
        } else if (token == "nonego") {
            hooks.noNegotiation = true;
        } else if (token == "frames2") {
            hooks.forceTwoFrames = true;
        } else if (token == "speed4") {
            hooks.frameSpeed4 = true;
        } else if (token == "slowrun") {
            hooks.slowRun = true;
        } else if (token == "outofdate") {
            hooks.forceOutOfDate = true;
        } else if (token == "dupe") {
            hooks.fakeDupes = true;
        } else if (token == "syncval") {
            hooks.syncValidation = true;
        } else if (token == "longrun") {
            hooks.longRun = true;
        } else if (token == "lostafter") {
            hooks.forceDeviceLost = true;
        } else if (token == "hangidle") {
            hooks.hangDeviceWaitIdle = true;
        } else if (token == "lostsubmit") {
            hooks.forceSubmitLost = true;
        } else if (token == "stall3") {
            hooks.fenceStallMs = 3000;
        } else if (token == "stall11") {
            hooks.fenceStallMs = 11000;
        } else if (token == "swapfail") {
            hooks.failSwapchainRecreate = true;
        } else if (token == "nopresent2") {
            hooks.noPresentSecondSurface = true;
        } else if (!token.empty()) {
            VKLOGW("vkprobe: unknown debug hook %s", token.c_str());
        }
    }
    VKLOGW(
        "vkprobe: debug hooks %s: nodlopen=%s cpu=%s no8bit=%s loader10=%s loadfail=%s nocoredevice=%s negv1=%s nonego=%s "
        "frames2=%s speed4=%s slowrun=%s outofdate=%s dupe=%s syncval=%s longrun=%s lostafter=%s hangidle=%s "
        "lostsubmit=%s stall=%u ms swapfail=%s nopresent2=%s",
        value,
        yesNo(hooks.failDlopen),
        yesNo(hooks.forceCpuDevice),
        yesNo(hooks.hide8BitStorage),
        yesNo(hooks.forceLoader10),
        yesNo(hooks.forceLoadFail),
        yesNo(hooks.ignoreCoreDevice),
        yesNo(hooks.negotiationV1),
        yesNo(hooks.noNegotiation),
        yesNo(hooks.forceTwoFrames),
        yesNo(hooks.frameSpeed4),
        yesNo(hooks.slowRun),
        yesNo(hooks.forceOutOfDate),
        yesNo(hooks.fakeDupes),
        yesNo(hooks.syncValidation),
        yesNo(hooks.longRun),
        yesNo(hooks.forceDeviceLost),
        yesNo(hooks.hangDeviceWaitIdle),
        yesNo(hooks.forceSubmitLost),
        hooks.fenceStallMs,
        yesNo(hooks.failSwapchainRecreate),
        yesNo(hooks.noPresentSecondSurface)
    );
#endif
    return hooks;
}

std::string CoreIdentity::loadedLibraryPath(const void* coreSymbol, const std::string& fallbackPath) {
    Dl_info dlInfo {};
    if (coreSymbol != nullptr && dladdr(coreSymbol, &dlInfo) != 0 && dlInfo.dli_fname != nullptr) {
        return dlInfo.dli_fname;
    }
    return fallbackPath;
}

void CoreIdentity::logNameVersion(const std::string& name, const std::string& version) {
    VKLOGI("core: %s %s", name.c_str(), version.c_str());
}

std::string CoreIdentity::describeFile(const std::string& path) {
    if (path.empty()) {
        return "path=unknown";
    }
    if (path.find("!/") != std::string::npos) {
        return "path=" + path + " size=unknown sha256=unavailable (inside APK)";
    }

    FILE* file = fopen(path.c_str(), "rbe");
    if (file == nullptr) {
        int error = errno;
        return "path=" + path + " open failed: " + strerror(error);
    }

    Sha256 sha;
    std::vector<uint8_t> chunk(64 * 1024);
    uint64_t size = 0;
    while (true) {
        size_t read = fread(chunk.data(), 1, chunk.size(), file);
        if (read > 0) {
            sha.update(chunk.data(), read);
            size += read;
        }
        if (read < chunk.size()) {
            break;
        }
    }
    bool readError = ferror(file) != 0;
    fclose(file);
    if (readError) {
        return "path=" + path + " read failed";
    }

    char sizeText[32];
    snprintf(sizeText, sizeof(sizeText), "%" PRIu64, size);
    return "path=" + path + " size=" + sizeText + " sha256=" + sha.hexDigest().substr(0, SHA256_PREFIX_LENGTH);
}

void CoreIdentity::logFileIdentityAsync(const std::string& path) {
    try {
        std::thread([path]() {
            try {
                VKLOGI("core file: %s", describeFile(path).c_str());
            } catch (...) {
                VKLOGE("core file: identity failed");
            }
        }).detach();
    } catch (std::exception& exception) {
        VKLOGE("core file: cannot start identity thread: %s", exception.what());
    }
}

bool CoreIdentity::fileIdentityEnabled() {
#ifndef NDEBUG
    return true;
#else
    return false;
#endif
}

}
