#ifndef LIBRETRODROID_VULKAN_VKPROBE_H
#define LIBRETRODROID_VULKAN_VKPROBE_H

#include <cstdint>
#include <string>

namespace libretrodroid {

struct VulkanSupportInfo {
    bool available = false;
    std::string failureReason;
    uint32_t loaderVersion = 0;
    uint32_t instanceVersion = 0;
    uint32_t deviceApiVersion = 0;
    uint32_t effectiveApiVersion = 0;
    uint32_t driverVersion = 0;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    int32_t deviceType = -1;
    std::string deviceName;
    bool swapchain = false;
    bool storage16 = false;
    bool storage8 = false;
    bool float16Int8 = false;
    bool timelineSemaphore = false;
    bool externalMemoryHost = false;
    std::string flagSources;
    std::string driverName;
    std::string driverInfo;
    bool customDriverRequested = false;
    bool customDriverLoaded = false;
};

struct VulkanProbeDebugHooks {
    bool failDlopen = false;
    bool forceCpuDevice = false;
    bool hide8BitStorage = false;
    bool forceLoader10 = false;
    bool forceLoadFail = false;
    bool ignoreCoreDevice = false;
    bool negotiationV1 = false;
    bool noNegotiation = false;
    bool forceTwoFrames = false;
    bool frameSpeed4 = false;
    bool slowRun = false;
    bool forceOutOfDate = false;
    bool fakeDupes = false;
    bool syncValidation = false;
    bool longRun = false;
    bool forceDeviceLost = false;
    bool hangDeviceWaitIdle = false;
    bool forceSubmitLost = false;
    unsigned fenceStallMs = 0;
    bool failSwapchainRecreate = false;
    bool noPresentSecondSurface = false;
};

class VkProbe {
public:
#ifndef NDEBUG
    static const char* const DEBUG_HOOKS_PROPERTY;
#endif

    static VulkanSupportInfo query();
    static VulkanProbeDebugHooks debugHooks();
};

class CoreIdentity {
public:
    static std::string loadedLibraryPath(const void* coreSymbol, const std::string& fallbackPath);
    static void logNameVersion(const std::string& name, const std::string& version);
    static std::string describeFile(const std::string& path);
    static void logFileIdentityAsync(const std::string& path);
    static bool fileIdentityEnabled();
};

}

#endif
