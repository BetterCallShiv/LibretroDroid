#include "vkloader.h"

#include <dlfcn.h>
#include <algorithm>
#include <mutex>

namespace libretrodroid {

namespace {

struct LoaderState {
    std::mutex mutex;
    bool attempted = false;
    bool loaded = false;
    void* handle = nullptr;
    VkGlobalFns fns;
    uint32_t loaderVersion = VK_API_VERSION_1_0;
};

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

    void* handle = dlopen(libraryName, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char* error = dlerror();
        VKLOGE("vkloader: dlopen %s failed: %s", libraryName, error != nullptr ? error : "unknown");
        return false;
    }
    state.handle = handle;

    auto getProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vkGetInstanceProcAddr"));
    if (getProcAddr == nullptr) {
        VKLOGE("vkloader: vkGetInstanceProcAddr not exported by %s", libraryName);
        return false;
    }

    VkGlobalFns fns;
    fns.vkGetInstanceProcAddr = getProcAddr;
    bool ok = true;
    LIBRETRODROID_VK_GLOBAL(vkEnumerateInstanceExtensionProperties);
    LIBRETRODROID_VK_GLOBAL(vkEnumerateInstanceLayerProperties);
    LIBRETRODROID_VK_GLOBAL(vkCreateInstance);
    if (!ok) {
        return false;
    }

    fns.vkEnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        getProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion")
    );

    uint32_t version = VK_API_VERSION_1_0;
    if (fns.vkEnumerateInstanceVersion != nullptr) {
        VkResult result = fns.vkEnumerateInstanceVersion(&version);
        if (result != VK_SUCCESS) {
            VKLOGE("vkloader: vkEnumerateInstanceVersion failed: %d", result);
            return false;
        }
    }

    state.fns = fns;
    state.loaderVersion = version;
    state.loaded = true;

    VKLOGI(
        "vkloader: loaded %s, loader version %u.%u.%u (vkEnumerateInstanceVersion %s)",
        libraryName,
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
