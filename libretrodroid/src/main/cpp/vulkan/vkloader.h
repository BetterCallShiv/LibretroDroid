#ifndef LIBRETRODROID_VULKAN_VKLOADER_H
#define LIBRETRODROID_VULKAN_VKLOADER_H

#ifndef VK_NO_PROTOTYPES
#error "VK_NO_PROTOTYPES must be defined for the libretrodroid target (CMakeLists.txt)"
#endif
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#error "VK_USE_PLATFORM_ANDROID_KHR must be defined for the libretrodroid target (CMakeLists.txt)"
#endif

#include <vulkan/vulkan.h>

namespace libretrodroid {

}

#endif
