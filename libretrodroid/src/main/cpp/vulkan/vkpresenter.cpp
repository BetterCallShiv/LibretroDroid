#include "vkpresenter.h"

#include <algorithm>
#include <cmath>

namespace libretrodroid {

namespace {

const uint64_t FENCE_WAIT_STEP_NS = 2000000000ull;
const int FENCE_WAIT_STEPS = 5;
const uint64_t STATS_INTERVAL_FRAMES = 600;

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

bool isRotated(VkSurfaceTransformFlagBitsKHR transform) {
    const VkSurfaceTransformFlagsKHR rotated =
        VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
        VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
        VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR |
        VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
    return (transform & rotated) != 0;
}

}

VulkanPresenter::VulkanPresenter(VulkanContext& context) : context(context) { }

VulkanPresenter::~VulkanPresenter() {
    destroy();
}

bool VulkanPresenter::attachWindow(ANativeWindow* newWindow) {
    if (newWindow == nullptr) {
        VKLOGE("vkpresenter: attachWindow without a window");
        return false;
    }
    if (window != nullptr) {
        VKLOGE("vkpresenter: attachWindow while a window is attached");
        ANativeWindow_release(newWindow);
        return false;
    }
    if (!context.isInstanceAlive()) {
        VKLOGE("vkpresenter: attachWindow without an instance");
        ANativeWindow_release(newWindow);
        return false;
    }

    VkAndroidSurfaceCreateInfoKHR createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    createInfo.window = newWindow;

    VkSurfaceKHR handle = VK_NULL_HANDLE;
    const VkInstanceFns& instanceFns = context.instance();
    VkResult result = instanceFns.vkCreateAndroidSurfaceKHR(instanceFns.instance, &createInfo, nullptr, &handle);
    surfacesCreated++;
    VKLOGI("vkpresenter: vkCreateAndroidSurfaceKHR #%u result %d", surfacesCreated, result);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        ANativeWindow_release(newWindow);
        return false;
    }

    window = newWindow;
    surfaceHandle = handle;
    viewWidth = 0;
    viewHeight = 0;
    recreatePending = false;
    windowUnusable = false;
    return true;
}

bool VulkanPresenter::checkPresentSupport() {
    if (!context.isDeviceAlive() || surfaceHandle == VK_NULL_HANDLE) {
        return false;
    }
    VkBool32 supported = VK_FALSE;
    VkResult result = context.instance().vkGetPhysicalDeviceSurfaceSupportKHR(
        context.physicalDevice(),
        context.queueFamilyIndex(),
        surfaceHandle,
        &supported
    );
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkGetPhysicalDeviceSurfaceSupportKHR failed: %d", result);
        return false;
    }
    if (!supported) {
        VKLOGE("vkpresenter: queue family %u cannot present to this surface", context.queueFamilyIndex());
        return false;
    }
    return true;
}

bool VulkanPresenter::createDeviceObjects() {
    if (deviceObjectsCreated) {
        return true;
    }
    if (!context.isDeviceAlive()) {
        return false;
    }
    const VkDeviceFns& dev = context.device();
    for (auto& slot : slots) {
        VkCommandPoolCreateInfo poolInfo {};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = context.queueFamilyIndex();
        VkResult result = dev.vkCreateCommandPool(dev.device, &poolInfo, nullptr, &slot.commandPool);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateCommandPool failed: %d", result);
            slot.commandPool = VK_NULL_HANDLE;
            destroyDeviceObjects();
            return false;
        }

        VkCommandBufferAllocateInfo allocateInfo {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = slot.commandPool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;
        result = dev.vkAllocateCommandBuffers(dev.device, &allocateInfo, &slot.commandBuffer);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkAllocateCommandBuffers failed: %d", result);
            slot.commandBuffer = VK_NULL_HANDLE;
            destroyDeviceObjects();
            return false;
        }

        VkFenceCreateInfo fenceInfo {};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        result = dev.vkCreateFence(dev.device, &fenceInfo, nullptr, &slot.fence);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateFence failed: %d", result);
            slot.fence = VK_NULL_HANDLE;
            destroyDeviceObjects();
            return false;
        }

        VkSemaphoreCreateInfo semaphoreInfo {};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        result = dev.vkCreateSemaphore(dev.device, &semaphoreInfo, nullptr, &slot.acquireSemaphore);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateSemaphore failed: %d", result);
            slot.acquireSemaphore = VK_NULL_HANDLE;
            destroyDeviceObjects();
            return false;
        }
        slot.submitted = false;
    }
    deviceObjectsCreated = true;
    slotIndex = 0;
    return true;
}

void VulkanPresenter::destroyDeviceObjects() {
    if (!context.isDeviceAlive()) {
        return;
    }
    const VkDeviceFns& dev = context.device();
    for (auto& slot : slots) {
        if (slot.commandPool != VK_NULL_HANDLE) {
            dev.vkDestroyCommandPool(dev.device, slot.commandPool, nullptr);
        }
        if (slot.fence != VK_NULL_HANDLE) {
            dev.vkDestroyFence(dev.device, slot.fence, nullptr);
        }
        if (slot.acquireSemaphore != VK_NULL_HANDLE) {
            dev.vkDestroySemaphore(dev.device, slot.acquireSemaphore, nullptr);
        }
        slot = FrameSlot();
    }
    deviceObjectsCreated = false;
}

bool VulkanPresenter::createRenderPasses(VkFormat format) {
    if (renderPassFormat == format && clearRenderPass != VK_NULL_HANDLE && markerRenderPass != VK_NULL_HANDLE) {
        return true;
    }
    destroyRenderPasses();
    const VkDeviceFns& dev = context.device();

    VkAttachmentReference colorReference {};
    colorReference.attachment = 0;
    colorReference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;

    VkAttachmentDescription attachment {};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

    VkSubpassDependency clearDependency {};
    clearDependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    clearDependency.dstSubpass = 0;
    clearDependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    clearDependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    clearDependency.srcAccessMask = 0;
    clearDependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkRenderPassCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    createInfo.attachmentCount = 1;
    createInfo.pAttachments = &attachment;
    createInfo.subpassCount = 1;
    createInfo.pSubpasses = &subpass;
    createInfo.dependencyCount = 1;
    createInfo.pDependencies = &clearDependency;

    VkResult result = dev.vkCreateRenderPass(dev.device, &createInfo, nullptr, &clearRenderPass);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateRenderPass (clear) failed: %d", result);
        clearRenderPass = VK_NULL_HANDLE;
        return false;
    }

    VkSubpassDependency markerDependencies[2] {};
    markerDependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    markerDependencies[0].dstSubpass = 0;
    markerDependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    markerDependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    markerDependencies[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    markerDependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    markerDependencies[1].srcSubpass = 0;
    markerDependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    markerDependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    markerDependencies[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    markerDependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    markerDependencies[1].dstAccessMask = 0;

    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    createInfo.dependencyCount = 2;
    createInfo.pDependencies = markerDependencies;

    result = dev.vkCreateRenderPass(dev.device, &createInfo, nullptr, &markerRenderPass);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateRenderPass (marker) failed: %d", result);
        markerRenderPass = VK_NULL_HANDLE;
        destroyRenderPasses();
        return false;
    }
    renderPassFormat = format;
    return true;
}

void VulkanPresenter::destroyRenderPasses() {
    if (!context.isDeviceAlive()) {
        return;
    }
    const VkDeviceFns& dev = context.device();
    if (clearRenderPass != VK_NULL_HANDLE) {
        dev.vkDestroyRenderPass(dev.device, clearRenderPass, nullptr);
        clearRenderPass = VK_NULL_HANDLE;
    }
    if (markerRenderPass != VK_NULL_HANDLE) {
        dev.vkDestroyRenderPass(dev.device, markerRenderPass, nullptr);
        markerRenderPass = VK_NULL_HANDLE;
    }
    renderPassFormat = VK_FORMAT_UNDEFINED;
}

bool VulkanPresenter::setWindowSize(int width, int height) {
    viewWidth = width;
    viewHeight = height;
    if (window == nullptr || surfaceHandle == VK_NULL_HANDLE || windowUnusable || fatal) {
        return false;
    }
    return createSwapchain(swapchain == VK_NULL_HANDLE ? "surfaceChanged-first" : "surfaceChanged");
}

bool VulkanPresenter::waitSlot(FrameSlot& slot) {
    if (!slot.submitted) {
        return true;
    }
    const VkDeviceFns& dev = context.device();
    for (int step = 0; step < FENCE_WAIT_STEPS; step++) {
        VkResult result = dev.vkWaitForFences(dev.device, 1, &slot.fence, VK_TRUE, FENCE_WAIT_STEP_NS);
        if (result == VK_SUCCESS) {
            slot.submitted = false;
            return true;
        }
        if (result == VK_TIMEOUT) {
            VKLOGW("vkpresenter: slot fence not signalled after %d s", (step + 1) * 2);
            continue;
        }
        VKLOGE("vkpresenter: vkWaitForFences failed: %d", result);
        fatal = true;
        return false;
    }
    VKLOGE("vkpresenter: slot fence timeout after %d s", FENCE_WAIT_STEPS * 2);
    fatal = true;
    return false;
}

void VulkanPresenter::waitIdle() {
    if (!context.isDeviceAlive()) {
        return;
    }
    for (auto& slot : slots) {
        waitSlot(slot);
    }
    std::lock_guard<std::mutex> lock(context.queueMutex());
    VkResult result = context.device().vkQueueWaitIdle(context.queue());
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkQueueWaitIdle failed: %d", result);
        fatal = true;
    }
}

void VulkanPresenter::destroySwapchainResources() {
    if (!context.isDeviceAlive()) {
        return;
    }
    const VkDeviceFns& dev = context.device();
    for (VkFramebuffer framebuffer : framebuffers) {
        if (framebuffer != VK_NULL_HANDLE) {
            dev.vkDestroyFramebuffer(dev.device, framebuffer, nullptr);
        }
    }
    framebuffers.clear();
    for (VkImageView view : swapchainViews) {
        if (view != VK_NULL_HANDLE) {
            dev.vkDestroyImageView(dev.device, view, nullptr);
        }
    }
    swapchainViews.clear();
    for (VkSemaphore semaphore : renderDoneSemaphores) {
        if (semaphore != VK_NULL_HANDLE) {
            dev.vkDestroySemaphore(dev.device, semaphore, nullptr);
        }
    }
    renderDoneSemaphores.clear();
    swapchainImages.clear();
}

bool VulkanPresenter::createSwapchain(const char* reason) {
    if (viewWidth <= 0 || viewHeight <= 0 || surfaceHandle == VK_NULL_HANDLE || !context.isDeviceAlive()) {
        return false;
    }
    const VkInstanceFns& inst = context.instance();
    const VkDeviceFns& dev = context.device();
    VkPhysicalDevice gpu = context.physicalDevice();

    VkSurfaceCapabilitiesKHR caps {};
    VkResult result = inst.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surfaceHandle, &caps);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: %d", result);
        if (result == VK_ERROR_SURFACE_LOST_KHR) {
            windowUnusable = true;
        } else {
            fatal = true;
        }
        return false;
    }

    std::vector<VkSurfaceFormatKHR> formats;
    result = enumerateAll<VkSurfaceFormatKHR>(
        [&](uint32_t* count, VkSurfaceFormatKHR* data) {
            return inst.vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surfaceHandle, count, data);
        },
        formats
    );
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkGetPhysicalDeviceSurfaceFormatsKHR failed: %d", result);
        if (result == VK_ERROR_SURFACE_LOST_KHR) {
            windowUnusable = true;
        } else {
            fatal = true;
        }
        return false;
    }
    VkSurfaceFormatKHR chosenFormat {VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
        chosenFormat.format = VK_FORMAT_R8G8B8A8_UNORM;
    } else {
        const VkFormat preferred[] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM };
        for (VkFormat candidate : preferred) {
            auto it = std::find_if(formats.begin(), formats.end(), [&](const VkSurfaceFormatKHR& f) {
                return f.format == candidate && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            });
            if (it != formats.end()) {
                chosenFormat = *it;
                break;
            }
        }
    }
    if (chosenFormat.format == VK_FORMAT_UNDEFINED) {
        VKLOGE("vkpresenter: no R8G8B8A8_UNORM or B8G8R8A8_UNORM surface format (%zu listed)", formats.size());
        fatal = true;
        return false;
    }

    std::vector<VkPresentModeKHR> presentModes;
    result = enumerateAll<VkPresentModeKHR>(
        [&](uint32_t* count, VkPresentModeKHR* data) {
            return inst.vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surfaceHandle, count, data);
        },
        presentModes
    );
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkGetPhysicalDeviceSurfacePresentModesKHR failed: %d", result);
        if (result == VK_ERROR_SURFACE_LOST_KHR) {
            windowUnusable = true;
        } else {
            fatal = true;
        }
        return false;
    }
    if (std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_FIFO_KHR) == presentModes.end()) {
        VKLOGE("vkpresenter: FIFO present mode not listed");
        fatal = true;
        return false;
    }

    if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0) {
        VKLOGE("vkpresenter: swapchain images do not support COLOR_ATTACHMENT usage");
        fatal = true;
        return false;
    }

    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if ((caps.supportedTransforms & transform) == 0) {
        VKLOGW(
            "vkpresenter: currentTransform 0x%x not in supportedTransforms 0x%x",
            static_cast<unsigned>(transform),
            static_cast<unsigned>(caps.supportedTransforms)
        );
    }

    uint32_t viewW = static_cast<uint32_t>(viewWidth);
    uint32_t viewH = static_cast<uint32_t>(viewHeight);
    VkExtent2D extent = isRotated(transform) ? VkExtent2D {viewH, viewW} : VkExtent2D {viewW, viewH};
    if (caps.maxImageExtent.width == 0 || caps.maxImageExtent.height == 0) {
        VKLOGW("vkpresenter: surface maxImageExtent is 0, no swapchain");
        return false;
    }
    extent.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
    extent.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);

    uint32_t imageCount = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount > 0) {
        imageCount = std::min(imageCount, caps.maxImageCount);
    }

    VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0) {
        const VkCompositeAlphaFlagBitsKHR fallbacks[] = {
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
        };
        compositeAlpha = static_cast<VkCompositeAlphaFlagBitsKHR>(0);
        for (VkCompositeAlphaFlagBitsKHR candidate : fallbacks) {
            if ((caps.supportedCompositeAlpha & candidate) != 0) {
                compositeAlpha = candidate;
                break;
            }
        }
        if (compositeAlpha == 0) {
            VKLOGE("vkpresenter: no usable composite alpha mode (0x%x)", static_cast<unsigned>(caps.supportedCompositeAlpha));
            fatal = true;
            return false;
        }
    }

    waitIdle();
    if (fatal) {
        return false;
    }
    destroySwapchainResources();

    VkSwapchainKHR oldSwapchain = swapchain;
    VkSwapchainCreateInfoKHR createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    createInfo.surface = surfaceHandle;
    createInfo.minImageCount = imageCount;
    createInfo.imageFormat = chosenFormat.format;
    createInfo.imageColorSpace = chosenFormat.colorSpace;
    createInfo.imageExtent = extent;
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    createInfo.preTransform = transform;
    createInfo.compositeAlpha = compositeAlpha;
    createInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    createInfo.clipped = VK_TRUE;
    createInfo.oldSwapchain = oldSwapchain;

    VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
    result = dev.vkCreateSwapchainKHR(dev.device, &createInfo, nullptr, &newSwapchain);
    if (oldSwapchain != VK_NULL_HANDLE) {
        dev.vkDestroySwapchainKHR(dev.device, oldSwapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
    }
    if (result != VK_SUCCESS || newSwapchain == VK_NULL_HANDLE) {
        VKLOGE("vkpresenter: vkCreateSwapchainKHR failed: %d", result);
        if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
            windowUnusable = true;
        } else {
            fatal = true;
        }
        return false;
    }
    swapchain = newSwapchain;
    swapchainsCreated++;

    result = enumerateAll<VkImage>(
        [&](uint32_t* count, VkImage* data) {
            return dev.vkGetSwapchainImagesKHR(dev.device, swapchain, count, data);
        },
        swapchainImages
    );
    bool ok = result == VK_SUCCESS && !swapchainImages.empty();
    if (!ok) {
        VKLOGE("vkpresenter: vkGetSwapchainImagesKHR failed: %d", result);
    }
    if (ok && !createRenderPasses(chosenFormat.format)) {
        ok = false;
    }

    for (size_t i = 0; ok && i < swapchainImages.size(); i++) {
        VkImageViewCreateInfo viewInfo {};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = swapchainImages[i];
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = chosenFormat.format;
        viewInfo.components = {
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY
        };
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        VkImageView view = VK_NULL_HANDLE;
        result = dev.vkCreateImageView(dev.device, &viewInfo, nullptr, &view);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateImageView failed: %d", result);
            ok = false;
            break;
        }
        swapchainViews.push_back(view);

        VkFramebufferCreateInfo framebufferInfo {};
        framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        framebufferInfo.renderPass = clearRenderPass;
        framebufferInfo.attachmentCount = 1;
        framebufferInfo.pAttachments = &view;
        framebufferInfo.width = extent.width;
        framebufferInfo.height = extent.height;
        framebufferInfo.layers = 1;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        result = dev.vkCreateFramebuffer(dev.device, &framebufferInfo, nullptr, &framebuffer);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateFramebuffer failed: %d", result);
            ok = false;
            break;
        }
        framebuffers.push_back(framebuffer);

        VkSemaphoreCreateInfo semaphoreInfo {};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VkSemaphore semaphore = VK_NULL_HANDLE;
        result = dev.vkCreateSemaphore(dev.device, &semaphoreInfo, nullptr, &semaphore);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateSemaphore (render done) failed: %d", result);
            ok = false;
            break;
        }
        renderDoneSemaphores.push_back(semaphore);
    }

    if (!ok) {
        destroySwapchainResources();
        dev.vkDestroySwapchainKHR(dev.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        fatal = true;
        return false;
    }

    swapchainFormat = chosenFormat.format;
    swapchainExtent = extent;
    swapchainTransform = transform;
    recreatePending = false;
    VKLOGI(
        "vkpresenter: swapchain #%u (%s): extent %ux%u view %dx%d currentExtent %ux%u, format %d, images %zu (requested %u, min %u max %u), present mode FIFO, preTransform 0x%x currentTransform 0x%x, alpha 0x%x",
        swapchainsCreated,
        reason,
        extent.width,
        extent.height,
        viewWidth,
        viewHeight,
        caps.currentExtent.width,
        caps.currentExtent.height,
        static_cast<int>(chosenFormat.format),
        swapchainImages.size(),
        imageCount,
        caps.minImageCount,
        caps.maxImageCount,
        static_cast<unsigned>(transform),
        static_cast<unsigned>(caps.currentTransform),
        static_cast<unsigned>(compositeAlpha)
    );
    return true;
}

VkRect2D VulkanPresenter::viewRectToFramebuffer(float x, float y, float width, float height) const {
    float nx0 = x / static_cast<float>(viewWidth);
    float nx1 = (x + width) / static_cast<float>(viewWidth);
    float ny0 = y / static_cast<float>(viewHeight);
    float ny1 = (y + height) / static_cast<float>(viewHeight);

    float u0 = nx0;
    float u1 = nx1;
    float v0 = ny0;
    float v1 = ny1;
    switch (swapchainTransform) {
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
            u0 = 1.0f - ny1;
            u1 = 1.0f - ny0;
            v0 = nx0;
            v1 = nx1;
            break;
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR:
            u0 = 1.0f - nx1;
            u1 = 1.0f - nx0;
            v0 = 1.0f - ny1;
            v1 = 1.0f - ny0;
            break;
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
            u0 = ny0;
            u1 = ny1;
            v0 = 1.0f - nx1;
            v1 = 1.0f - nx0;
            break;
        default:
            break;
    }

    auto toPixels = [](float value, uint32_t size) {
        float clamped = std::clamp(value, 0.0f, 1.0f);
        return static_cast<int32_t>(std::lround(clamped * static_cast<float>(size)));
    };
    int32_t left = toPixels(u0, swapchainExtent.width);
    int32_t right = toPixels(u1, swapchainExtent.width);
    int32_t top = toPixels(v0, swapchainExtent.height);
    int32_t bottom = toPixels(v1, swapchainExtent.height);

    VkRect2D rect {};
    rect.offset = {left, top};
    rect.extent = {
        static_cast<uint32_t>(std::max(right - left, 1)),
        static_cast<uint32_t>(std::max(bottom - top, 1))
    };
    if (rect.offset.x + static_cast<int32_t>(rect.extent.width) > static_cast<int32_t>(swapchainExtent.width)) {
        rect.offset.x = static_cast<int32_t>(swapchainExtent.width) - static_cast<int32_t>(rect.extent.width);
    }
    if (rect.offset.y + static_cast<int32_t>(rect.extent.height) > static_cast<int32_t>(swapchainExtent.height)) {
        rect.offset.y = static_cast<int32_t>(swapchainExtent.height) - static_cast<int32_t>(rect.extent.height);
    }
    return rect;
}

VulkanPresenter::FrameResult VulkanPresenter::renderClearFrame() {
    if (fatal || windowUnusable || swapchain == VK_NULL_HANDLE || !deviceObjectsCreated) {
        return FrameResult::PARKED;
    }
    if (recreatePending) {
        if (!createSwapchain("suboptimal-or-out-of-date")) {
            return FrameResult::PARKED;
        }
    }

    const VkDeviceFns& dev = context.device();
    FrameSlot& slot = slots[slotIndex];
    slotIndex = (slotIndex + 1) % FRAME_SLOTS;
    if (!waitSlot(slot)) {
        return FrameResult::PARKED;
    }

    uint32_t imageIndex = 0;
    VkResult result = dev.vkAcquireNextImageKHR(
        dev.device,
        swapchain,
        ACQUIRE_TIMEOUT_NS,
        slot.acquireSemaphore,
        VK_NULL_HANDLE,
        &imageIndex
    );
    switch (result) {
        case VK_SUCCESS:
            break;
        case VK_SUBOPTIMAL_KHR:
            suboptimalCount++;
            recreatePending = true;
            VKLOGI("vkpresenter: acquire returned VK_SUBOPTIMAL_KHR (#%u), recreate at next frame", suboptimalCount);
            break;
        case VK_ERROR_OUT_OF_DATE_KHR:
            outOfDateCount++;
            recreatePending = true;
            VKLOGI("vkpresenter: acquire returned VK_ERROR_OUT_OF_DATE_KHR (#%u)", outOfDateCount);
            return FrameResult::SKIPPED;
        case VK_TIMEOUT:
        case VK_NOT_READY:
            acquireTimeoutCount++;
            VKLOGW("vkpresenter: acquire timeout or not ready: %d (#%u)", result, acquireTimeoutCount);
            return FrameResult::SKIPPED;
        case VK_ERROR_SURFACE_LOST_KHR:
            VKLOGW("vkpresenter: acquire returned VK_ERROR_SURFACE_LOST_KHR, window unusable until detach");
            windowUnusable = true;
            return FrameResult::PARKED;
        default:
            VKLOGE("vkpresenter: vkAcquireNextImageKHR failed: %d", result);
            fatal = true;
            return FrameResult::PARKED;
    }
    if (imageIndex >= framebuffers.size()) {
        VKLOGE("vkpresenter: acquired image index %u out of range", imageIndex);
        fatal = true;
        return FrameResult::PARKED;
    }

    result = dev.vkResetCommandPool(dev.device, slot.commandPool, 0);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkResetCommandPool failed: %d", result);
        fatal = true;
        return FrameResult::PARKED;
    }
    VkCommandBufferBeginInfo beginInfo {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = dev.vkBeginCommandBuffer(slot.commandBuffer, &beginInfo);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkBeginCommandBuffer failed: %d", result);
        fatal = true;
        return FrameResult::PARKED;
    }

    VkClearValue background {};
    background.color = {{0.0f, 0.1f, 0.4f, 1.0f}};
    VkRenderPassBeginInfo passInfo {};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = clearRenderPass;
    passInfo.framebuffer = framebuffers[imageIndex];
    passInfo.renderArea.offset = {0, 0};
    passInfo.renderArea.extent = swapchainExtent;
    passInfo.clearValueCount = 1;
    passInfo.pClearValues = &background;
    dev.vkCmdBeginRenderPass(slot.commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
    dev.vkCmdEndRenderPass(slot.commandBuffer);

    VkClearValue marker {};
    marker.color = {{0.9f, 0.1f, 0.1f, 1.0f}};
    passInfo.renderPass = markerRenderPass;
    passInfo.renderArea = viewRectToFramebuffer(
        0.0f,
        0.0f,
        static_cast<float>(viewWidth) * 0.5f,
        static_cast<float>(viewHeight) * 0.125f
    );
    passInfo.pClearValues = &marker;
    dev.vkCmdBeginRenderPass(slot.commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
    dev.vkCmdEndRenderPass(slot.commandBuffer);

    result = dev.vkEndCommandBuffer(slot.commandBuffer);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkEndCommandBuffer failed: %d", result);
        fatal = true;
        return FrameResult::PARKED;
    }

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submitInfo {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = &slot.acquireSemaphore;
    submitInfo.pWaitDstStageMask = &waitStage;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &slot.commandBuffer;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &renderDoneSemaphores[imageIndex];

    VkPresentInfoKHR presentInfo {};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &renderDoneSemaphores[imageIndex];
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &swapchain;
    presentInfo.pImageIndices = &imageIndex;

    VkResult presentResult = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> lock(context.queueMutex());
        result = dev.vkResetFences(dev.device, 1, &slot.fence);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkResetFences failed: %d", result);
            fatal = true;
            return FrameResult::PARKED;
        }
        result = dev.vkQueueSubmit(context.queue(), 1, &submitInfo, slot.fence);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkQueueSubmit failed: %d", result);
            fatal = true;
            return FrameResult::PARKED;
        }
        slot.submitted = true;
        presentResult = dev.vkQueuePresentKHR(context.queue(), &presentInfo);
    }

    switch (presentResult) {
        case VK_SUCCESS:
            break;
        case VK_SUBOPTIMAL_KHR:
            suboptimalCount++;
            recreatePending = true;
            VKLOGI("vkpresenter: present returned VK_SUBOPTIMAL_KHR (#%u), recreate at next frame", suboptimalCount);
            break;
        case VK_ERROR_OUT_OF_DATE_KHR:
            outOfDateCount++;
            recreatePending = true;
            VKLOGI("vkpresenter: present returned VK_ERROR_OUT_OF_DATE_KHR (#%u)", outOfDateCount);
            return FrameResult::SKIPPED;
        case VK_ERROR_SURFACE_LOST_KHR:
            VKLOGW("vkpresenter: present returned VK_ERROR_SURFACE_LOST_KHR, window unusable until detach");
            windowUnusable = true;
            return FrameResult::PARKED;
        default:
            VKLOGE("vkpresenter: vkQueuePresentKHR failed: %d", presentResult);
            fatal = true;
            return FrameResult::PARKED;
    }

    framesPresented++;
    if (framesPresented % STATS_INTERVAL_FRAMES == 0) {
        VKLOGI(
            "vkpresenter: %llu frames presented, swapchains %u, suboptimal %u, out of date %u, acquire timeouts %u",
            static_cast<unsigned long long>(framesPresented),
            swapchainsCreated,
            suboptimalCount,
            outOfDateCount,
            acquireTimeoutCount
        );
    }
    return FrameResult::PRESENTED;
}

void VulkanPresenter::detachWindow() {
    if (window == nullptr && surfaceHandle == VK_NULL_HANDLE) {
        return;
    }
    if (context.isDeviceAlive()) {
        waitIdle();
        destroySwapchainResources();
        if (swapchain != VK_NULL_HANDLE) {
            context.device().vkDestroySwapchainKHR(context.device().device, swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
    }
    if (surfaceHandle != VK_NULL_HANDLE && context.isInstanceAlive()) {
        const VkInstanceFns& inst = context.instance();
        inst.vkDestroySurfaceKHR(inst.instance, surfaceHandle, nullptr);
    }
    surfaceHandle = VK_NULL_HANDLE;
    if (window != nullptr) {
        ANativeWindow_release(window);
        window = nullptr;
    }
    viewWidth = 0;
    viewHeight = 0;
    recreatePending = false;
    windowUnusable = false;
    VKLOGI("vkpresenter: window detached, swapchain and surface destroyed, window released");
}

void VulkanPresenter::destroy() {
    detachWindow();
    if (context.isDeviceAlive()) {
        waitIdle();
        destroyRenderPasses();
        destroyDeviceObjects();
    }
}

}
