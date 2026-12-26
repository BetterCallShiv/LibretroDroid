#include "vkloader.h"

#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>

#if defined(LIBRETRODROID_HAS_ADRENOTOOLS) && LIBRETRODROID_HAS_ADRENOTOOLS
#include <android/api-level.h>
#include <adrenotools/driver.h>
#endif

namespace libretrodroid {

namespace {

struct LoaderState {
    std::mutex mutex;
    bool attempted = false;
    bool loaded = false;
    void* handle = nullptr;
    VkGlobalFns fns;
    uint32_t loaderVersion = VK_API_VERSION_1_0;
    VkCustomDriverConfig customConfig;
    std::string lastFailureReason;
};

std::string normalizeDriverDir(std::string dir) {
    if (!dir.empty() && dir.back() != '/') {
        dir.push_back('/');
    }
    return dir;
}

std::string normalizeRedirectDir(std::string dir) {
    while (dir.size() > 1 && dir.back() == '/') {
        dir.pop_back();
    }
    return dir;
}

std::string trimWhitespace(const std::string& input) {
    size_t start = 0;
    while (start < input.size() && (input[start] == ' ' || input[start] == '\t' || input[start] == '\r' || input[start] == '\n')) {
        start++;
    }
    size_t end = input.size();
    while (end > start && (input[end - 1] == ' ' || input[end - 1] == '\t' || input[end - 1] == '\r' || input[end - 1] == '\n')) {
        end--;
    }
    return input.substr(start, end - start);
}

std::string extractMapsPath(const std::string& line) {
    size_t pos = 0;
    for (int col = 0; col < 5; col++) {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            pos++;
        }
        while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') {
            pos++;
        }
    }
    if (pos >= line.size()) {
        return {};
    }
    std::string path = trimWhitespace(line.substr(pos));
    const std::string deletedSuffix = " (deleted)";
    if (path.size() > deletedSuffix.size() &&
        path.compare(path.size() - deletedSuffix.size(), deletedSuffix.size(), deletedSuffix) == 0) {
        path.erase(path.size() - deletedSuffix.size());
    }
    return path;
}

LoaderState& loaderState() {
    static LoaderState state;
    return state;
}

template <typename T>
bool resolveInstanceFn(PFN_vkGetInstanceProcAddr getProcAddr, VkInstance instance, const char* name, T& out) {
    out = reinterpret_cast<T>(getProcAddr(instance, name));
    if (out == nullptr) {
        VKLOGE("vkloader: %s not found", name);
        return false;
    }
    return true;
}

template <typename T>
bool resolveDeviceFn(PFN_vkGetDeviceProcAddr getProcAddr, VkDevice device, const char* name, T& out) {
    out = reinterpret_cast<T>(getProcAddr(device, name));
    if (out == nullptr) {
        VKLOGE("vkloader: %s not found", name);
        return false;
    }
    return true;
}

}

#define LIBRETRODROID_VK_GLOBAL(fn) ok = resolveInstanceFn(getProcAddr, VK_NULL_HANDLE, #fn, fns.fn) && ok
#define LIBRETRODROID_VK_INSTANCE(fn) ok = resolveInstanceFn(getProcAddr, info.instance, #fn, fns.fn) && ok
#define LIBRETRODROID_VK_DEVICE(fn) ok = resolveDeviceFn(getProcAddr, device, #fn, fns.fn) && ok

const char* const VkLoader::LIBRARY_NAME = "libvulkan.so";

bool VkLoader::isCustomDriverSupported() {
#if defined(LIBRETRODROID_HAS_ADRENOTOOLS) && LIBRETRODROID_HAS_ADRENOTOOLS
    return android_get_device_api_level() >= 28;
#else
    return false;
#endif
}

bool VkLoader::configureCustomDriver(const VkCustomDriverConfig& config) {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    VkCustomDriverConfig normalized = config;
    normalized.customDriverDir = normalizeDriverDir(std::move(normalized.customDriverDir));
    normalized.fileRedirectDir = normalizeRedirectDir(std::move(normalized.fileRedirectDir));
    normalized.tmpLibDir = normalizeRedirectDir(std::move(normalized.tmpLibDir));
    normalized.hookLibDir = normalizeRedirectDir(std::move(normalized.hookLibDir));
    if (state.attempted) {
        bool sameConfig = state.loaded &&
            state.customConfig.enabled == normalized.enabled &&
            state.customConfig.hookLibDir == normalized.hookLibDir &&
            state.customConfig.tmpLibDir == normalized.tmpLibDir &&
            state.customConfig.customDriverDir == normalized.customDriverDir &&
            state.customConfig.customDriverName == normalized.customDriverName &&
            state.customConfig.fileRedirectDir == normalized.fileRedirectDir &&
            state.customConfig.enableFileRedirect == normalized.enableFileRedirect;
        if (sameConfig) {
            return true;
        }
        VKLOGW("vkloader: cannot configure custom driver after loader init");
        return false;
    }
    state.customConfig = std::move(normalized);
    VKLOGI(
        "vkloader: configured custom driver enabled=%s dir=%s name=%s redirect=%s",
        state.customConfig.enabled ? "yes" : "no",
        state.customConfig.customDriverDir.c_str(),
        state.customConfig.customDriverName.c_str(),
        state.customConfig.enableFileRedirect ? state.customConfig.fileRedirectDir.c_str() : "off"
    );
    return true;
}

void VkLoader::clearCustomDriverConfig() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.attempted) {
        VKLOGW("vkloader: cannot clear custom driver config after loader init");
        return;
    }
    state.customConfig = VkCustomDriverConfig();
}

bool VkLoader::isCustomDriverConfigured() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.customConfig.enabled;
}

std::string VkLoader::customDriverFullPath() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.customConfig.enabled) {
        return {};
    }
    return state.customConfig.customDriverDir + state.customConfig.customDriverName;
}

bool VkLoader::isCustomDriverMappedInProcess() {
    const std::string targetPath = customDriverFullPath();
    if (targetPath.empty()) {
        return false;
    }
    std::string resolvedPath;
    char resolvedBuf[PATH_MAX] = {};
    if (realpath(targetPath.c_str(), resolvedBuf) != nullptr) {
        resolvedPath = resolvedBuf;
    }

    std::ifstream maps("/proc/self/maps");
    if (!maps.is_open()) {
        VKLOGW("vkloader: failed to open /proc/self/maps while verifying custom driver");
        return false;
    }
    std::string line;
    while (std::getline(maps, line)) {
        std::string mappedPath = extractMapsPath(line);
        if (mappedPath.empty()) {
            continue;
        }
        if (mappedPath == targetPath || (!resolvedPath.empty() && mappedPath == resolvedPath)) {
            return true;
        }
    }
    return false;
}

std::string VkLoader::lastLoadFailureReason() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.lastFailureReason;
}

bool VkLoader::load() {
    return load(LIBRARY_NAME);
}

bool VkLoader::load(const char* libraryName) {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.attempted) {
        return state.loaded;
    }
    state.attempted = true;
    state.lastFailureReason.clear();

    const bool useCustomDriver = state.customConfig.enabled &&
        (libraryName == nullptr || std::strcmp(libraryName, LIBRARY_NAME) == 0);
    const char* effectiveLibraryLabel = libraryName != nullptr ? libraryName : LIBRARY_NAME;
    void* handle = nullptr;

    if (useCustomDriver) {
#if defined(LIBRETRODROID_HAS_ADRENOTOOLS) && LIBRETRODROID_HAS_ADRENOTOOLS
        const VkCustomDriverConfig& cfg = state.customConfig;
        if (cfg.hookLibDir.empty() || cfg.customDriverDir.empty() || cfg.customDriverName.empty()) {
            state.lastFailureReason = "adrenotools-invalid-config";
            VKLOGE("vkloader: invalid custom driver config (missing hook/driver path)");
            return false;
        }
        int featureFlags = ADRENOTOOLS_DRIVER_CUSTOM;
        const char* redirectPtr = nullptr;
        if (cfg.enableFileRedirect && !cfg.fileRedirectDir.empty()) {
            featureFlags |= ADRENOTOOLS_DRIVER_FILE_REDIRECT;
            redirectPtr = cfg.fileRedirectDir.c_str();
        }
        const char* tmpPtr = cfg.tmpLibDir.empty() ? nullptr : cfg.tmpLibDir.c_str();

        handle = adrenotools_open_libvulkan(
            RTLD_NOW | RTLD_LOCAL,
            featureFlags,
            tmpPtr,
            cfg.hookLibDir.c_str(),
            cfg.customDriverDir.c_str(),
            cfg.customDriverName.c_str(),
            redirectPtr,
            nullptr
        );
        if (handle == nullptr) {
            state.lastFailureReason = "adrenotools-open-failed";
            VKLOGE(
                "vkloader: adrenotools_open_libvulkan failed for %s%s (hookDir=%s redirect=%s)",
                cfg.customDriverDir.c_str(),
                cfg.customDriverName.c_str(),
                cfg.hookLibDir.c_str(),
                redirectPtr != nullptr ? redirectPtr : "none"
            );
            return false;
        }
        VKLOGI(
            "vkloader: opened adrenotools handle for %s%s",
            cfg.customDriverDir.c_str(),
            cfg.customDriverName.c_str()
        );
#else
        state.lastFailureReason = "adrenotools-unsupported-abi";
        VKLOGE("vkloader: custom Vulkan drivers are not supported on this ABI");
        return false;
#endif
    } else {
        handle = dlopen(effectiveLibraryLabel, RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) {
            const char* error = dlerror();
            state.lastFailureReason = "dlopen";
            VKLOGE("vkloader: dlopen %s failed: %s", effectiveLibraryLabel, error != nullptr ? error : "unknown");
            return false;
        }
    }
    state.handle = handle;

    auto getProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vkGetInstanceProcAddr"));
    if (getProcAddr == nullptr) {
        state.lastFailureReason = "dlsym-vkGetInstanceProcAddr";
        VKLOGE("vkloader: vkGetInstanceProcAddr not exported by %s", effectiveLibraryLabel);
        return false;
    }

    VkGlobalFns fns;
    fns.vkGetInstanceProcAddr = getProcAddr;
    bool ok = true;
    LIBRETRODROID_VK_GLOBAL(vkEnumerateInstanceExtensionProperties);
    LIBRETRODROID_VK_GLOBAL(vkEnumerateInstanceLayerProperties);
    LIBRETRODROID_VK_GLOBAL(vkCreateInstance);
    if (!ok) {
        state.lastFailureReason = "global-functions";
        return false;
    }

    fns.vkEnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        getProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion")
    );

    uint32_t version = VK_API_VERSION_1_0;
    if (fns.vkEnumerateInstanceVersion != nullptr) {
        VkResult result = fns.vkEnumerateInstanceVersion(&version);
        if (result != VK_SUCCESS) {
            state.lastFailureReason = "enumerate-instance-version";
            VKLOGE("vkloader: vkEnumerateInstanceVersion failed: %d", result);
            return false;
        }
    }

    state.fns = fns;
    state.loaderVersion = version;
    state.loaded = true;

    VKLOGI(
        "vkloader: loaded %s (%s), loader version %u.%u.%u (vkEnumerateInstanceVersion %s)",
        effectiveLibraryLabel,
        useCustomDriver ? "adrenotools" : "system",
        VK_API_VERSION_MAJOR(version),
        VK_API_VERSION_MINOR(version),
        VK_API_VERSION_PATCH(version),
        fns.vkEnumerateInstanceVersion != nullptr ? "present" : "absent"
    );
    return true;
}

bool VkLoader::isLoaded() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.loaded;
}

const VkGlobalFns* VkLoader::globalFns() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.loaded ? &state.fns : nullptr;
}

uint32_t VkLoader::loaderVersion() {
    LoaderState& state = loaderState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.loaded ? state.loaderVersion : VK_API_VERSION_1_0;
}

bool VkLoader::loadInstanceFns(const VkInstanceLoadInfo& info, VkInstanceFns& out) {
    out = VkInstanceFns();
    const VkGlobalFns* global = globalFns();
    if (global == nullptr || info.instance == VK_NULL_HANDLE) {
        VKLOGE("vkloader: loadInstanceFns without loader or instance");
        return false;
    }

    PFN_vkGetInstanceProcAddr getProcAddr = global->vkGetInstanceProcAddr;
    VkInstanceFns fns;
    fns.instance = info.instance;
    fns.apiVersion = info.apiVersion;
    bool ok = true;

    LIBRETRODROID_VK_INSTANCE(vkDestroyInstance);
    LIBRETRODROID_VK_INSTANCE(vkEnumeratePhysicalDevices);
    LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceProperties);
    LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceFeatures);
    LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceFormatProperties);
    LIBRETRODROID_VK_INSTANCE(vkEnumerateDeviceExtensionProperties);
    LIBRETRODROID_VK_INSTANCE(vkCreateDevice);
    LIBRETRODROID_VK_INSTANCE(vkGetDeviceProcAddr);

    if (majorMinor(info.apiVersion) >= VK_API_VERSION_1_1) {
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceFeatures2);
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceProperties2);
    }

    if (info.getPhysicalDeviceProperties2Khr) {
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceFeatures2KHR);
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceProperties2KHR);
    }

    if (info.surfaceKhr) {
        LIBRETRODROID_VK_INSTANCE(vkDestroySurfaceKHR);
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceSurfaceSupportKHR);
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceSurfaceFormatsKHR);
        LIBRETRODROID_VK_INSTANCE(vkGetPhysicalDeviceSurfacePresentModesKHR);
    }

    if (info.androidSurfaceKhr) {
        LIBRETRODROID_VK_INSTANCE(vkCreateAndroidSurfaceKHR);
    }

    if (!ok) {
        return false;
    }
    out = fns;
    return true;
}

bool VkLoader::loadDeviceFns(const VkInstanceFns& instanceFns, VkDevice device, bool swapchainKhr, VkDeviceFns& out) {
    out = VkDeviceFns();
    if (instanceFns.vkGetDeviceProcAddr == nullptr || device == VK_NULL_HANDLE) {
        VKLOGE("vkloader: loadDeviceFns without vkGetDeviceProcAddr or device");
        return false;
    }

    PFN_vkGetDeviceProcAddr getProcAddr = instanceFns.vkGetDeviceProcAddr;
    VkDeviceFns fns;
    fns.device = device;
    bool ok = true;

    LIBRETRODROID_VK_DEVICE(vkDestroyDevice);
    LIBRETRODROID_VK_DEVICE(vkGetDeviceQueue);
    LIBRETRODROID_VK_DEVICE(vkDeviceWaitIdle);
    LIBRETRODROID_VK_DEVICE(vkQueueSubmit);
    LIBRETRODROID_VK_DEVICE(vkQueueWaitIdle);

    LIBRETRODROID_VK_DEVICE(vkCreateFence);
    LIBRETRODROID_VK_DEVICE(vkDestroyFence);
    LIBRETRODROID_VK_DEVICE(vkResetFences);
    LIBRETRODROID_VK_DEVICE(vkWaitForFences);
    LIBRETRODROID_VK_DEVICE(vkGetFenceStatus);
    LIBRETRODROID_VK_DEVICE(vkCreateSemaphore);
    LIBRETRODROID_VK_DEVICE(vkDestroySemaphore);

    LIBRETRODROID_VK_DEVICE(vkCreateCommandPool);
    LIBRETRODROID_VK_DEVICE(vkDestroyCommandPool);
    LIBRETRODROID_VK_DEVICE(vkResetCommandPool);
    LIBRETRODROID_VK_DEVICE(vkAllocateCommandBuffers);
    LIBRETRODROID_VK_DEVICE(vkFreeCommandBuffers);
    LIBRETRODROID_VK_DEVICE(vkBeginCommandBuffer);
    LIBRETRODROID_VK_DEVICE(vkEndCommandBuffer);

    LIBRETRODROID_VK_DEVICE(vkCmdPipelineBarrier);
    LIBRETRODROID_VK_DEVICE(vkCmdBeginRenderPass);
    LIBRETRODROID_VK_DEVICE(vkCmdEndRenderPass);
    LIBRETRODROID_VK_DEVICE(vkCmdBindPipeline);
    LIBRETRODROID_VK_DEVICE(vkCmdBindDescriptorSets);
    LIBRETRODROID_VK_DEVICE(vkCmdPushConstants);
    LIBRETRODROID_VK_DEVICE(vkCmdSetViewport);
    LIBRETRODROID_VK_DEVICE(vkCmdSetScissor);
    LIBRETRODROID_VK_DEVICE(vkCmdDraw);
    LIBRETRODROID_VK_DEVICE(vkCmdClearColorImage);
    LIBRETRODROID_VK_DEVICE(vkCmdCopyImage);
    LIBRETRODROID_VK_DEVICE(vkCmdCopyImageToBuffer);

    LIBRETRODROID_VK_DEVICE(vkCreateImage);
    LIBRETRODROID_VK_DEVICE(vkDestroyImage);
    LIBRETRODROID_VK_DEVICE(vkGetImageMemoryRequirements);
    LIBRETRODROID_VK_DEVICE(vkBindImageMemory);
    LIBRETRODROID_VK_DEVICE(vkCreateBuffer);
    LIBRETRODROID_VK_DEVICE(vkDestroyBuffer);
    LIBRETRODROID_VK_DEVICE(vkGetBufferMemoryRequirements);
    LIBRETRODROID_VK_DEVICE(vkBindBufferMemory);
    LIBRETRODROID_VK_DEVICE(vkAllocateMemory);
    LIBRETRODROID_VK_DEVICE(vkFreeMemory);
    LIBRETRODROID_VK_DEVICE(vkMapMemory);
    LIBRETRODROID_VK_DEVICE(vkUnmapMemory);

    LIBRETRODROID_VK_DEVICE(vkCreateImageView);
    LIBRETRODROID_VK_DEVICE(vkDestroyImageView);
    LIBRETRODROID_VK_DEVICE(vkCreateSampler);
    LIBRETRODROID_VK_DEVICE(vkDestroySampler);
    LIBRETRODROID_VK_DEVICE(vkCreateRenderPass);
    LIBRETRODROID_VK_DEVICE(vkDestroyRenderPass);
    LIBRETRODROID_VK_DEVICE(vkCreateFramebuffer);
    LIBRETRODROID_VK_DEVICE(vkDestroyFramebuffer);
    LIBRETRODROID_VK_DEVICE(vkCreateShaderModule);
    LIBRETRODROID_VK_DEVICE(vkDestroyShaderModule);
    LIBRETRODROID_VK_DEVICE(vkCreatePipelineLayout);
    LIBRETRODROID_VK_DEVICE(vkDestroyPipelineLayout);
    LIBRETRODROID_VK_DEVICE(vkCreateGraphicsPipelines);
    LIBRETRODROID_VK_DEVICE(vkDestroyPipeline);
    LIBRETRODROID_VK_DEVICE(vkCreateDescriptorSetLayout);
    LIBRETRODROID_VK_DEVICE(vkDestroyDescriptorSetLayout);
    LIBRETRODROID_VK_DEVICE(vkCreateDescriptorPool);
    LIBRETRODROID_VK_DEVICE(vkDestroyDescriptorPool);
    LIBRETRODROID_VK_DEVICE(vkResetDescriptorPool);
    LIBRETRODROID_VK_DEVICE(vkAllocateDescriptorSets);
    LIBRETRODROID_VK_DEVICE(vkUpdateDescriptorSets);

    if (swapchainKhr) {
        LIBRETRODROID_VK_DEVICE(vkCreateSwapchainKHR);
        LIBRETRODROID_VK_DEVICE(vkDestroySwapchainKHR);
        LIBRETRODROID_VK_DEVICE(vkGetSwapchainImagesKHR);
        LIBRETRODROID_VK_DEVICE(vkAcquireNextImageKHR);
        LIBRETRODROID_VK_DEVICE(vkQueuePresentKHR);
    }

    if (!ok) {
        return false;
    }
    out = fns;
    return true;
}

#undef LIBRETRODROID_VK_GLOBAL
#undef LIBRETRODROID_VK_INSTANCE
#undef LIBRETRODROID_VK_DEVICE

uint32_t VkLoader::majorMinor(uint32_t version) {
    return VK_MAKE_API_VERSION(0, VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), 0);
}

uint32_t VkLoader::instanceApiVersion(uint32_t applicationApiVersion, uint32_t loaderApiVersion) {
    return std::min(std::max(majorMinor(applicationApiVersion), VK_API_VERSION_1_1), majorMinor(loaderApiVersion));
}

uint32_t VkLoader::effectiveApiVersion(uint32_t instanceApiVersion, uint32_t physicalDeviceApiVersion) {
    return std::min(majorMinor(instanceApiVersion), majorMinor(physicalDeviceApiVersion));
}

}
