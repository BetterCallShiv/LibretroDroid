#include "vkpresenter.h"
#include "vkprobe.h"
#include "vkshadercompiler.h"
#include "shaders/default.vert.spv.h"
#include "shaders/default.frag.spv.h"
#include "../environment.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#ifndef NDEBUG
#include <sys/system_properties.h>
#include <zlib.h>
#endif

namespace libretrodroid {

namespace {

#ifndef NDEBUG
const uint64_t STATS_INTERVAL_FRAMES = 600;
const uint64_t STEP_BUDGET_NS = 16666667ull;
const int64_t STATS_GAP_NS = 1000000000ll;
#endif

#ifndef NDEBUG
int64_t monotonicNs() {
    struct timespec now {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return static_cast<int64_t>(now.tv_sec) * 1000000000ll + now.tv_nsec;
}
#endif

const char* presentModeName(VkPresentModeKHR mode) {
    switch (mode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR:
            return "IMMEDIATE";
        case VK_PRESENT_MODE_MAILBOX_KHR:
            return "MAILBOX";
        case VK_PRESENT_MODE_FIFO_KHR:
            return "FIFO";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
            return "FIFO_RELAXED";
        case VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR:
            return "SHARED_DEMAND_REFRESH";
        case VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR:
            return "SHARED_CONTINUOUS_REFRESH";
        default:
            return "OTHER";
    }
}

std::string presentModeList(const std::vector<VkPresentModeKHR>& modes) {
    std::string out;
    for (VkPresentModeKHR mode : modes) {
        if (!out.empty()) {
            out += ",";
        }
        out += presentModeName(mode);
        if (std::strcmp(presentModeName(mode), "OTHER") == 0) {
            out += "(" + std::to_string(static_cast<int>(mode)) + ")";
        }
    }
    return out;
}

#ifndef NDEBUG
struct Summary {
    double avgMs = 0.0;
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double maxMs = 0.0;
    double sdMs = 0.0;
};

Summary summarize(std::vector<uint64_t>& values) {
    Summary out;
    if (values.empty()) {
        return out;
    }
    std::sort(values.begin(), values.end(), [](uint64_t a, uint64_t b) { return a < b; });
    double sum = 0.0;
    for (uint64_t value : values) {
        sum += static_cast<double>(value);
    }
    double mean = sum / static_cast<double>(values.size());
    double variance = 0.0;
    for (uint64_t value : values) {
        double delta = static_cast<double>(value) - mean;
        variance += delta * delta;
    }
    variance /= static_cast<double>(values.size());
    auto at = [&](double p) {
        size_t index = static_cast<size_t>(std::ceil(p * static_cast<double>(values.size())));
        index = index == 0 ? 0 : index - 1;
        return static_cast<double>(values[std::min(index, values.size() - 1)]) / 1e6;
    };
    out.avgMs = mean / 1e6;
    out.p50Ms = at(0.50);
    out.p95Ms = at(0.95);
    out.p99Ms = at(0.99);
    out.maxMs = static_cast<double>(values.back()) / 1e6;
    out.sdMs = std::sqrt(variance) / 1e6;
    return out;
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

bool isRotated(VkSurfaceTransformFlagBitsKHR transform) {
    const VkSurfaceTransformFlagsKHR rotated =
        VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
        VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
        VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR |
        VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
    return (transform & rotated) != 0;
}

}

VulkanPresenter::VulkanPresenter(VulkanContext& context) : context(context), filterChain(context), immersive(context) {
#ifndef NDEBUG
    char value[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.libretrodroid.vkreadback", value) > 0) {
        readbackFrame = std::atoll(value);
        if (readbackFrame > 0) {
            VKLOGI("vkpresenter: debug readback requested at frame %lld", static_cast<long long>(readbackFrame));
        }
    }
    char filterTest[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.libretrodroid.vkfiltertest", filterTest) > 0 && std::atoi(filterTest) == 1) {
        VkShaderCompiler::selfTest();
    }
    VulkanProbeDebugHooks hooks = VkProbe::debugHooks();
    debugForceOutOfDate = hooks.forceOutOfDate;
    if (debugForceOutOfDate) {
        VKLOGW("vkpresenter: debug hook forces VK_ERROR_OUT_OF_DATE_KHR on every 10th acquire");
    }
    debugSwapchainFail = hooks.failSwapchainRecreate;
    if (debugSwapchainFail) {
        VKLOGW("vkpresenter: debug hook fails every swapchain creation after the first");
    }
    debugNoPresentSecond = hooks.noPresentSecondSurface;
    if (debugNoPresentSecond) {
        VKLOGW("vkpresenter: debug hook reports no present support from the second surface on");
    }
    char mode[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.libretrodroid.vkpresentmode", mode) > 0) {
        std::string value(mode);
        if (value == "fifo") {
            debugPresentModeSet = true;
            debugPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        } else if (value == "relaxed") {
            debugPresentModeSet = true;
            debugPresentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        } else if (value == "mailbox") {
            debugPresentModeSet = true;
            debugPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        } else {
            VKLOGW("vkpresenter: debug present mode override '%s' not recognised (fifo, relaxed, mailbox)", mode);
        }
        if (debugPresentModeSet) {
            VKLOGW("vkpresenter: debug present mode override %s", presentModeName(debugPresentMode));
        }
    }
    char images[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.libretrodroid.vkimages", images) > 0) {
        std::string value(images);
        if (value == "min+1") {
            debugImageCount = -1;
        } else {
            int count = std::atoi(images);
            if (count > 0) {
                debugImageCount = count;
            } else {
                VKLOGW("vkpresenter: debug image count override '%s' not recognised (min+1 or a number)", images);
            }
        }
        if (debugImageCount != 0) {
            VKLOGW("vkpresenter: debug image count override %s", images);
        }
    }
#endif
}

VulkanPresenter::~VulkanPresenter() {
    destroy();
}

void VulkanPresenter::setLowLatency(bool enabled) {
    if (lowLatencyRequested == enabled) {
        return;
    }
    lowLatencyRequested = enabled;
    VKLOGI("vkpresenter: low-latency video %s", enabled ? "on" : "off");
    if (swapchain != VK_NULL_HANDLE) {
        recreatePending = true;
    }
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
#ifndef NDEBUG
    if (debugNoPresentSecond && surfacesCreated >= 2) {
        VKLOGE("vkpresenter: debug hook nopresent2: queue family %u reported unable to present to surface #%u", context.queueFamilyIndex(), surfacesCreated);
        return false;
    }
#endif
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

    for (uint32_t i = 0; i < FRAME_SLOTS; i++) {
        VkSemaphoreCreateInfo semaphoreInfo {};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VkResult result = dev.vkCreateSemaphore(dev.device, &semaphoreInfo, nullptr, &acquireSemaphores[i]);
        if (result != VK_SUCCESS) {
            VKLOGE("vkpresenter: vkCreateSemaphore (acquire) failed: %d", result);
            acquireSemaphores[i] = VK_NULL_HANDLE;
            destroyDeviceObjects();
            return false;
        }
    }

    VkDescriptorSetLayoutBinding binding {};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo layoutInfo {};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 1;
    layoutInfo.pBindings = &binding;
    VkResult result = dev.vkCreateDescriptorSetLayout(dev.device, &layoutInfo, nullptr, &descriptorSetLayout);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateDescriptorSetLayout failed: %d", result);
        descriptorSetLayout = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }

    VkPushConstantRange pushRange {};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = PUSH_CONSTANT_FLOATS * sizeof(float);
    VkPipelineLayoutCreateInfo pipelineLayoutInfo {};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &descriptorSetLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    result = dev.vkCreatePipelineLayout(dev.device, &pipelineLayoutInfo, nullptr, &pipelineLayout);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreatePipelineLayout failed: %d", result);
        pipelineLayout = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }

    VkDescriptorPoolSize poolSize {};
    poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = FRAME_SLOTS;
    VkDescriptorPoolCreateInfo poolInfo {};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = FRAME_SLOTS;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    result = dev.vkCreateDescriptorPool(dev.device, &poolInfo, nullptr, &descriptorPool);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateDescriptorPool failed: %d", result);
        descriptorPool = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }
    VkDescriptorSetLayout setLayouts[FRAME_SLOTS];
    for (uint32_t i = 0; i < FRAME_SLOTS; i++) {
        setLayouts[i] = descriptorSetLayout;
    }
    VkDescriptorSetAllocateInfo setInfo {};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setInfo.descriptorPool = descriptorPool;
    setInfo.descriptorSetCount = FRAME_SLOTS;
    setInfo.pSetLayouts = setLayouts;
    result = dev.vkAllocateDescriptorSets(dev.device, &setInfo, descriptorSets);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkAllocateDescriptorSets failed: %d", result);
        for (VkDescriptorSet& set : descriptorSets) {
            set = VK_NULL_HANDLE;
        }
        destroyDeviceObjects();
        return false;
    }

    VkSamplerCreateInfo samplerInfo {};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxAnisotropy = 1.0f;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;
    samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &nearestSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateSampler (nearest) failed: %d", result);
        nearestSampler = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &linearSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateSampler (linear) failed: %d", result);
        linearSampler = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }

    VkShaderModuleCreateInfo moduleInfo {};
    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    moduleInfo.codeSize = sizeof(spv::defaultVert);
    moduleInfo.pCode = spv::defaultVert;
    result = dev.vkCreateShaderModule(dev.device, &moduleInfo, nullptr, &vertexShader);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateShaderModule (vertex) failed: %d", result);
        vertexShader = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }
    moduleInfo.codeSize = sizeof(spv::defaultFrag);
    moduleInfo.pCode = spv::defaultFrag;
    result = dev.vkCreateShaderModule(dev.device, &moduleInfo, nullptr, &fragmentShader);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateShaderModule (fragment) failed: %d", result);
        fragmentShader = VK_NULL_HANDLE;
        destroyDeviceObjects();
        return false;
    }

    if (!filterChain.createDeviceObjects(FRAME_SLOTS)) {
        VKLOGW("vkpresenter: display filter objects could not be created, only Default is drawn");
    }
    deviceObjectsCreated = true;
    return true;
}

void VulkanPresenter::destroyDeviceObjects() {
    filterChain.destroy();
    immersive.destroy();
    resetCadenceState(true);
    if (!context.isDeviceAlive()) {
        return;
    }
    const VkDeviceFns& dev = context.device();
    if (vertexShader != VK_NULL_HANDLE) {
        dev.vkDestroyShaderModule(dev.device, vertexShader, nullptr);
        vertexShader = VK_NULL_HANDLE;
    }
    if (fragmentShader != VK_NULL_HANDLE) {
        dev.vkDestroyShaderModule(dev.device, fragmentShader, nullptr);
        fragmentShader = VK_NULL_HANDLE;
    }
    if (nearestSampler != VK_NULL_HANDLE) {
        dev.vkDestroySampler(dev.device, nearestSampler, nullptr);
        nearestSampler = VK_NULL_HANDLE;
    }
    if (linearSampler != VK_NULL_HANDLE) {
        dev.vkDestroySampler(dev.device, linearSampler, nullptr);
        linearSampler = VK_NULL_HANDLE;
    }
    if (descriptorPool != VK_NULL_HANDLE) {
        dev.vkDestroyDescriptorPool(dev.device, descriptorPool, nullptr);
        descriptorPool = VK_NULL_HANDLE;
    }
    for (VkDescriptorSet& set : descriptorSets) {
        set = VK_NULL_HANDLE;
    }
    if (pipelineLayout != VK_NULL_HANDLE) {
        dev.vkDestroyPipelineLayout(dev.device, pipelineLayout, nullptr);
        pipelineLayout = VK_NULL_HANDLE;
    }
    if (descriptorSetLayout != VK_NULL_HANDLE) {
        dev.vkDestroyDescriptorSetLayout(dev.device, descriptorSetLayout, nullptr);
        descriptorSetLayout = VK_NULL_HANDLE;
    }
    for (VkSemaphore& semaphore : acquireSemaphores) {
        if (semaphore != VK_NULL_HANDLE) {
            dev.vkDestroySemaphore(dev.device, semaphore, nullptr);
            semaphore = VK_NULL_HANDLE;
        }
    }
    deviceObjectsCreated = false;
}

bool VulkanPresenter::createRenderPass(VkFormat format) {
    if (renderPassFormat == format && renderPass != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE) {
        return true;
    }
    destroyRenderPass();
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
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkSubpassDependency dependencies[2] {};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].srcAccessMask = 0;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].srcSubpass = 0;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstAccessMask = 0;

    VkRenderPassCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    createInfo.attachmentCount = 1;
    createInfo.pAttachments = &attachment;
    createInfo.subpassCount = 1;
    createInfo.pSubpasses = &subpass;
    createInfo.dependencyCount = 2;
    createInfo.pDependencies = dependencies;

    VkResult result = dev.vkCreateRenderPass(dev.device, &createInfo, nullptr, &renderPass);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateRenderPass failed: %d", result);
        renderPass = VK_NULL_HANDLE;
        return false;
    }
    renderPassFormat = format;
    if (!createPipeline()) {
        destroyRenderPass();
        return false;
    }
    renderPassGeneration++;
    return true;
}

bool VulkanPresenter::createPipeline() {
    const VkDeviceFns& dev = context.device();

    VkPipelineShaderStageCreateInfo stages[2] {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertexShader;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragmentShader;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vertexInput {};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly {};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState {};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterization {};
    rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterization.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample {};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blendAttachment {};
    blendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend {};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;

    VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dynamic {};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamicStates;

    VkGraphicsPipelineCreateInfo pipelineInfo {};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterization;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &blend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = pipelineLayout;
    pipelineInfo.renderPass = renderPass;
    pipelineInfo.subpass = 0;

    VkResult result = dev.vkCreateGraphicsPipelines(dev.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkCreateGraphicsPipelines failed: %d", result);
        pipeline = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void VulkanPresenter::destroyRenderPass() {
    if (!context.isDeviceAlive()) {
        return;
    }
    const VkDeviceFns& dev = context.device();
    if (pipeline != VK_NULL_HANDLE) {
        dev.vkDestroyPipeline(dev.device, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    }
    if (renderPass != VK_NULL_HANDLE) {
        dev.vkDestroyRenderPass(dev.device, renderPass, nullptr);
        renderPass = VK_NULL_HANDLE;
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

void VulkanPresenter::waitIdle() {
    if (!context.isDeviceAlive()) {
        return;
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
#ifndef NDEBUG
    if (debugSwapchainFail && swapchainsCreated > 0) {
        VKLOGE("vkpresenter: debug hook swapfail: swapchain creation (%s) failed", reason);
        fatal = true;
        return false;
    }
#endif
    const VkInstanceFns& inst = context.instance();
    const VkDeviceFns& dev = context.device();
    VkPhysicalDevice gpu = context.physicalDevice();

    VkSurfaceCapabilitiesKHR caps {};
    VkResult result = inst.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surfaceHandle, &caps);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: %d", result);
        if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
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
        if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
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
        if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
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
    VkPresentModeKHR requestedMode = (lowLatencyRequested && cadence == 1) ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    if (debugPresentModeSet) {
        requestedMode = debugPresentMode;
    }
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (std::find(presentModes.begin(), presentModes.end(), requestedMode) != presentModes.end()) {
        presentMode = requestedMode;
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

    bool transferSrc = readbackFrame > 0 && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;

    uint32_t imageCount = std::max(caps.minImageCount, 2u);
    const char* imageRule = "D7";
    if (debugImageCount < 0) {
        imageCount = caps.minImageCount + 1;
        imageRule = "min+1";
    } else if (debugImageCount > 0) {
        imageCount = std::max(caps.minImageCount, static_cast<uint32_t>(debugImageCount));
        imageRule = "explicit";
    }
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
    createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (transferSrc ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    createInfo.preTransform = transform;
    createInfo.compositeAlpha = compositeAlpha;
    createInfo.presentMode = presentMode;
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
        if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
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
    if (ok && !createRenderPass(chosenFormat.format)) {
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
        framebufferInfo.renderPass = renderPass;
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
    swapchainTransferSrc = transferSrc;
    swapchainPresentMode = presentMode;
    swapchainImageRequest = imageCount;
    recreatePending = false;
    VKLOGI(
        "vkpresenter: swapchain #%u (%s): present mode %s (requested %s%s, reported %s), images %zu (requested %u by %s, min %u max %u)",
        swapchainsCreated,
        reason,
        presentModeName(presentMode),
        presentModeName(requestedMode),
        presentMode == requestedMode ? "" : ", not reported, FIFO used",
        presentModeList(presentModes).c_str(),
        swapchainImages.size(),
        imageCount,
        imageRule,
        caps.minImageCount,
        caps.maxImageCount
    );
    VKLOGI(
        "vkpresenter: swapchain #%u (%s): extent %ux%u view %dx%d currentExtent %ux%u, format %d, images %zu (requested %u, min %u max %u), present mode %s, preTransform 0x%x currentTransform 0x%x, alpha 0x%x, transfer src %s",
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
        presentModeName(presentMode),
        static_cast<unsigned>(transform),
        static_cast<unsigned>(caps.currentTransform),
        static_cast<unsigned>(compositeAlpha),
        transferSrc ? "yes" : "no"
    );
    return true;
}

void VulkanPresenter::fillPushConstants(const VkVideoFrameParams& params, float* out) const {
    float transform[4] = {1.0f, 0.0f, 0.0f, -1.0f};
    switch (swapchainTransform) {
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
            transform[0] = 0.0f;
            transform[1] = 1.0f;
            transform[2] = 1.0f;
            transform[3] = 0.0f;
            break;
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR:
            transform[0] = -1.0f;
            transform[1] = 0.0f;
            transform[2] = 0.0f;
            transform[3] = 1.0f;
            break;
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
            transform[0] = 0.0f;
            transform[1] = -1.0f;
            transform[2] = -1.0f;
            transform[3] = 0.0f;
            break;
        default:
            break;
    }
    std::copy(transform, transform + 4, out);
    std::copy(params.positions.begin(), params.positions.end(), out + 4);
    std::copy(params.texCoords.begin(), params.texCoords.end(), out + 16);
}

VulkanPresenter::FrameResult VulkanPresenter::consume(
    VulkanHwRender& hwRender,
    VulkanHwRender::PresentBatch& batch,
    FrameResult result
) {
    hwRender.submitConsumeOnly(batch);
    if (result == FrameResult::SKIPPED) {
        framesSkipped++;
    }
    return result;
}

VulkanPresenter::FrameResult VulkanPresenter::presentFrame(
    VulkanHwRender& hwRender,
    VulkanHwRender::PresentBatch& batch,
    const VkVideoFrameParams& params,
    uint64_t stepNs
) {
    if (fatal || windowUnusable || swapchain == VK_NULL_HANDLE || !deviceObjectsCreated || pipeline == VK_NULL_HANDLE) {
        return consume(hwRender, batch, FrameResult::PARKED);
    }
    if (batch.skipDraw) {
        return consume(hwRender, batch, FrameResult::SKIPPED);
    }
    if (recreatePending && !createSwapchain("suboptimal-or-out-of-date")) {
        return consume(hwRender, batch, FrameResult::PARKED);
    }
    bool filterWanted = VkFilterChain::wanted(params);
    if (!filterWanted && params.shaderConfig) {
        filterChain.release();
    }
    bool useFilterChain = batch.image.set && filterWanted &&
        filterChain.prepare(params, batch.image.width, batch.image.height, renderPass, renderPassGeneration);
    bool useImmersive = batch.image.set && params.immersiveMode &&
        immersive.prepare(params, FRAME_SLOTS, renderPass, renderPassGeneration);

    const VkDeviceFns& dev = context.device();
    VkSemaphore acquireSemaphore = acquireSemaphores[batch.slot];
    uint32_t imageIndex = 0;
    acquireAttempts++;
    bool forceOutOfDate = debugForceOutOfDate && acquireAttempts % 10 == 0;
    VkResult result = VK_ERROR_OUT_OF_DATE_KHR;
#ifndef NDEBUG
    uint64_t acquireNs = 0;
#endif
    if (forceOutOfDate) {
        forcedOutOfDateCount++;
    } else {
        VkLockOrder::beforeAcquireOrPresent("vkAcquireNextImageKHR");
#ifndef NDEBUG
        int64_t acquireStart = monotonicNs();
#endif
        result = dev.vkAcquireNextImageKHR(
            dev.device,
            swapchain,
            ACQUIRE_TIMEOUT_NS,
            acquireSemaphore,
            VK_NULL_HANDLE,
            &imageIndex
        );
#ifndef NDEBUG
        acquireNs = static_cast<uint64_t>(std::max<int64_t>(0, monotonicNs() - acquireStart));
#endif
    }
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
#ifndef NDEBUG
            if (forceOutOfDate) {
                if (forcedOutOfDateCount == 1 || forcedOutOfDateCount % 100 == 0) {
                    VKLOGI("vkpresenter: debug hook forced VK_ERROR_OUT_OF_DATE_KHR (#%u)", forcedOutOfDateCount);
                }
            } else {
                VKLOGI("vkpresenter: acquire returned VK_ERROR_OUT_OF_DATE_KHR (#%u)", outOfDateCount);
            }
#else
            VKLOGI("vkpresenter: acquire returned VK_ERROR_OUT_OF_DATE_KHR (#%u)", outOfDateCount);
#endif
            return consume(hwRender, batch, FrameResult::SKIPPED);
        case VK_TIMEOUT:
        case VK_NOT_READY:
            acquireTimeoutCount++;
            VKLOGW("vkpresenter: acquire timeout or not ready: %d (#%u)", result, acquireTimeoutCount);
            return consume(hwRender, batch, FrameResult::SKIPPED);
        case VK_ERROR_SURFACE_LOST_KHR:
            VKLOGW("vkpresenter: acquire returned VK_ERROR_SURFACE_LOST_KHR, window unusable until detach");
            windowUnusable = true;
            return consume(hwRender, batch, FrameResult::PARKED);
        default:
            VKLOGE("vkpresenter: vkAcquireNextImageKHR failed: %d", result);
            if (result == VK_ERROR_DEVICE_LOST) {
                hwRender.markDeviceLost("LOST (acquire)");
            }
            fatal = true;
            return consume(hwRender, batch, FrameResult::PARKED);
    }
    if (imageIndex >= framebuffers.size()) {
        VKLOGE("vkpresenter: acquired image index %u out of range", imageIndex);
        fatal = true;
        return consume(hwRender, batch, FrameResult::PARKED);
    }

    VkCommandBuffer commandBuffer = hwRender.beginPresentCommands(batch);
    if (commandBuffer == VK_NULL_HANDLE) {
        fatal = true;
        return consume(hwRender, batch, FrameResult::PARKED);
    }

    bool hasImage = batch.image.set;
    if (!hasImage) {
        resetCadenceState(false);
    }
    VkImageView drawView = hasImage ? batch.image.image.image_view : VK_NULL_HANDLE;
    VkImageLayout drawLayout = hasImage ? batch.image.image.image_layout : VK_IMAGE_LAYOUT_UNDEFINED;
    bool drawNewFrame = batch.newFrame;

    bool readback = readbackRequested(batch);
    VkPipelineStageFlags readStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    if (readback || (hasImage && !cadenceDisabledForFormat && (cadence == 2 || cadenceStableNd >= 6))) {
        readStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    bool transfer = hasImage && batch.transfer.needed;
    if (transfer) {
        hwRender.recordOwnershipAcquire(commandBuffer, batch.transfer, readStage);
    }

    if (hasImage) {
        VkFormat fmt = batch.image.image.create_info.format;
        uint32_t imgW = batch.image.width;
        uint32_t imgH = batch.image.height;
        if (fmt != cadenceFormat || imgW != cadenceWidth || imgH != cadenceHeight) {
            resetCadenceState(true);
            cadenceFormat = fmt;
            cadenceWidth = imgW;
            cadenceHeight = imgH;
            cadenceDisabledForFormat = false;
        }
        if (!cadenceDisabledForFormat) {
            auto copyOrDisable = [&](int idx) -> bool {
                if (!ensureCadenceImage(cadenceImages[idx], fmt, imgW, imgH)) {
                    resetCadenceState(true);
                    cadenceDisabledForFormat = true;
                    return false;
                }
                if (!recordCopyToCadenceImage(commandBuffer, batch.image, cadenceImages[idx])) {
                    resetCadenceState(true);
                    cadenceDisabledForFormat = true;
                    return false;
                }
                readStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                return true;
            };
            if (cadence == 1) {
                if (batch.newFrame) {
                    if (cadencePrevWasNew) {
                        cadenceStableNd = 0;
                    }
                    cadencePrevWasNew = true;
                    if (cadenceStableNd >= 6) {
                        copyOrDisable(cadencePrevIdx);
                    }
                } else {
                    if (cadencePrevWasNew) {
                        cadenceStableNd++;
                        if (cadenceStableNd >= 10 && cadenceImages[cadencePrevIdx].view != VK_NULL_HANDLE) {
                            cadence = 2;
                            cadenceTicksSinceNew = 1;
                            cadenceEarlyStreak = 0;
                            cadenceHasHeld = false;
                            cadenceLockCount++;
                            if (isMailbox()) {
                                recreatePending = true;
                            }
                            VKLOGI(
                                "vkpresenter: cadence lock 2 (presentMode=%s -> FIFO)",
                                presentModeName(swapchainPresentMode)
                            );
                        }
                    } else {
                        cadenceStableNd = 0;
                    }
                    cadencePrevWasNew = false;
                }
            } else {
                cadenceTicksSinceNew++;
                if (cadenceHasHeld) {
                    if (batch.newFrame) {
                        cadence = 1;
                        cadenceHasHeld = false;
                        cadenceStableNd = 0;
                        cadencePrevWasNew = true;
                        cadenceEarlyStreak = 0;
                        cadenceUnlockCount++;
                        if (lowLatencyRequested && !isMailbox()) {
                            recreatePending = true;
                        }
                        VKLOGI("vkpresenter: cadence unlock 1");
                    } else {
                        drawView = cadenceImages[cadenceHeldIdx].view;
                        drawLayout = cadenceImages[cadenceHeldIdx].layout;
                        drawNewFrame = true;
                        std::swap(cadencePrevIdx, cadenceHeldIdx);
                        cadenceHasHeld = false;
                        cadenceEarlyStreak = 0;
                        cadenceTicksSinceNew = 0;
                    }
                } else {
                    if (batch.newFrame) {
                        if (cadenceTicksSinceNew == 1 && cadenceImages[cadencePrevIdx].view != VK_NULL_HANDLE) {
                            if (copyOrDisable(cadenceHeldIdx)) {
                                drawView = cadenceImages[cadencePrevIdx].view;
                                drawLayout = cadenceImages[cadencePrevIdx].layout;
                                drawNewFrame = false;
                                cadenceHasHeld = true;
                                cadenceEarlyStreak = 1;
                                cadenceHoldCount++;
                            } else {
                                cadenceTicksSinceNew = 0;
                            }
                        } else {
                            copyOrDisable(cadencePrevIdx);
                            cadenceEarlyStreak = 0;
                            cadenceTicksSinceNew = 0;
                        }
                    } else {
                        cadenceEarlyStreak = 0;
                        if (cadenceImages[cadencePrevIdx].view != VK_NULL_HANDLE) {
                            drawView = cadenceImages[cadencePrevIdx].view;
                            drawLayout = cadenceImages[cadencePrevIdx].layout;
                            drawNewFrame = false;
                        }
                    }
                }
            }
        }
    }

    ReadbackBuffer coreReadback;
    ReadbackBuffer swapchainReadback;
    bool coreReadbackRecorded = readback && recordCoreReadback(commandBuffer, batch.image, coreReadback);

    float filterTransform[PUSH_CONSTANT_FLOATS];
    VkFilterChain::Frame filterFrame;
    if (useFilterChain) {
        fillPushConstants(params, filterTransform);
        filterFrame.slot = batch.slot;
        filterFrame.sourceView = drawView;
        filterFrame.sourceLayout = drawLayout;
        filterFrame.params = &params;
        filterFrame.finalTransform = filterTransform;
        filterFrame.swapchainExtent = swapchainExtent;
        filterFrame.frameCount = static_cast<uint32_t>(framesPresented % 100000U);
        filterFrame.newFrame = drawNewFrame;
        filterChain.recordOffscreen(commandBuffer, filterFrame);
    }

    float immersiveTransform[PUSH_CONSTANT_FLOATS];
    if (useImmersive) {
        fillPushConstants(params, immersiveTransform);
        immersive.recordOffscreen(
            commandBuffer,
            batch.slot,
            drawView,
            drawLayout,
            useFilterChain ? filterChain.sourceLinear() : params.linearFilter,
            params
        );
    }

    VkClearValue clearValue {};
    clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    VkRenderPassBeginInfo passInfo {};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = renderPass;
    passInfo.framebuffer = framebuffers[imageIndex];
    passInfo.renderArea.offset = {0, 0};
    passInfo.renderArea.extent = swapchainExtent;
    passInfo.clearValueCount = 1;
    passInfo.pClearValues = &clearValue;
    dev.vkCmdBeginRenderPass(commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);

    if (useImmersive) {
        immersive.recordBackground(commandBuffer, batch.slot, immersiveTransform, params, swapchainExtent);
    }

    if (useFilterChain) {
        filterChain.recordFinal(commandBuffer, filterFrame);
    } else if (hasImage) {
        VkDescriptorImageInfo imageInfo {};
        imageInfo.sampler = params.linearFilter ? linearSampler : nearestSampler;
        imageInfo.imageView = drawView;
        imageInfo.imageLayout = drawLayout;
        VkWriteDescriptorSet write {};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = descriptorSets[batch.slot];
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &imageInfo;
        dev.vkUpdateDescriptorSets(dev.device, 1, &write, 0, nullptr);
        descriptorWrites++;

        VkViewport viewport {};
        viewport.x = 0.0f;
        viewport.y = 0.0f;
        viewport.width = static_cast<float>(swapchainExtent.width);
        viewport.height = static_cast<float>(swapchainExtent.height);
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;
        VkRect2D scissor {};
        scissor.offset = {0, 0};
        scissor.extent = swapchainExtent;
        float pushConstants[PUSH_CONSTANT_FLOATS];
        fillPushConstants(params, pushConstants);

        dev.vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        dev.vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
        dev.vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
        dev.vkCmdBindDescriptorSets(
            commandBuffer,
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            pipelineLayout,
            0,
            1,
            &descriptorSets[batch.slot],
            0,
            nullptr
        );
        dev.vkCmdPushConstants(
            commandBuffer,
            pipelineLayout,
            VK_SHADER_STAGE_VERTEX_BIT,
            0,
            sizeof(pushConstants),
            pushConstants
        );
        dev.vkCmdDraw(commandBuffer, 6, 1, 0, 0);
    }

    dev.vkCmdEndRenderPass(commandBuffer);

    bool swapchainReadbackRecorded = readback &&
        recordSwapchainReadback(commandBuffer, swapchainImages[imageIndex], swapchainReadback);

    if (hasImage) {
        dev.vkCmdPipelineBarrier(
            commandBuffer,
            readStage,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0,
            0, nullptr,
            0, nullptr,
            0, nullptr
        );
    }

    if (transfer) {
        hwRender.recordOwnershipRelease(commandBuffer, batch.transfer, readStage);
    }

    result = dev.vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: vkEndCommandBuffer failed: %d", result);
        fatal = true;
        destroyReadbackBuffer(coreReadback);
        destroyReadbackBuffer(swapchainReadback);
        batch.transfer.needed = false;
        return consume(hwRender, batch, FrameResult::PARKED);
    }

    VkPresentInfoKHR presentInfo {};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &renderDoneSemaphores[imageIndex];
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &swapchain;
    presentInfo.pImageIndices = &imageIndex;

    VkResult presentResult = VK_SUCCESS;
    result = hwRender.submitPresentBatch(
        batch,
        commandBuffer,
        acquireSemaphore,
        renderDoneSemaphores[imageIndex],
        readStage,
        &presentInfo,
        &presentResult
    );
    if (result != VK_SUCCESS) {
        fatal = true;
        destroyReadbackBuffer(coreReadback);
        destroyReadbackBuffer(swapchainReadback);
        return FrameResult::PARKED;
    }

    if (coreReadbackRecorded || swapchainReadbackRecorded) {
        readbackDone = true;
        if (hwRender.waitPresentFence(batch)) {
            VKLOGI(
                "vkpresenter: readback frame %llu, swapchain %ux%u transform 0x%x, quad %.4f %.4f | %.4f %.4f | %.4f %.4f | %.4f %.4f | %.4f %.4f | %.4f %.4f",
                static_cast<unsigned long long>(framesPresented + 1),
                swapchainExtent.width,
                swapchainExtent.height,
                static_cast<unsigned>(swapchainTransform),
                params.positions[0], params.positions[1], params.positions[2], params.positions[3],
                params.positions[4], params.positions[5], params.positions[6], params.positions[7],
                params.positions[8], params.positions[9], params.positions[10], params.positions[11]
            );
            writeReadback(coreReadback, "core");
            writeReadback(swapchainReadback, "swapchain");
        } else {
            VKLOGE("vkpresenter: readback fence wait failed, readback buffers not freed");
        }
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
            framesSkipped++;
            VKLOGI("vkpresenter: present returned VK_ERROR_OUT_OF_DATE_KHR (#%u)", outOfDateCount);
            return FrameResult::SKIPPED;
        case VK_ERROR_SURFACE_LOST_KHR:
            VKLOGW("vkpresenter: present returned VK_ERROR_SURFACE_LOST_KHR, window unusable until detach");
            windowUnusable = true;
            return FrameResult::PARKED;
        default:
            VKLOGE("vkpresenter: vkQueuePresentKHR failed: %d", presentResult);
            if (presentResult == VK_ERROR_DEVICE_LOST) {
                hwRender.markDeviceLost("LOST (present)");
            }
            fatal = true;
            return FrameResult::PARKED;
    }

    framesPresented++;
    if (drawNewFrame) {
        cadenceNewPresented++;
    }
    if (framesPresented % 300 == 0) {
        VKLOGI(
            "vkpresenter: pacing frames=%llu new=%llu cadence=%d mode=%s holds=%llu locks=%llu unlocks=%llu",
            static_cast<unsigned long long>(framesPresented),
            static_cast<unsigned long long>(cadenceNewPresented),
            cadence,
            presentModeName(swapchainPresentMode),
            static_cast<unsigned long long>(cadenceHoldCount),
            static_cast<unsigned long long>(cadenceLockCount),
            static_cast<unsigned long long>(cadenceUnlockCount)
        );
    }
#ifndef NDEBUG
    recordFrameStats(stepNs, acquireNs, hwRender.lastPresentCallNs(), hwRender);
    if (framesPresented % STATS_INTERVAL_FRAMES == 0) {
        logFrameStats();
        VKLOGI(
            "vkpresenter: %llu frames presented, %llu skipped, swapchains %u, suboptimal %u, out of date %u (forced %u), "
            "acquire timeouts %u, descriptor writes %llu",
            static_cast<unsigned long long>(framesPresented),
            static_cast<unsigned long long>(framesSkipped),
            swapchainsCreated,
            suboptimalCount,
            outOfDateCount,
            forcedOutOfDateCount,
            acquireTimeoutCount,
            static_cast<unsigned long long>(
                descriptorWrites + filterChain.descriptorWriteCount() + immersive.descriptorWriteCount()
            )
        );
    }
#endif
    return FrameResult::PRESENTED;
}

#ifndef NDEBUG
void VulkanPresenter::recordFrameStats(
    uint64_t stepNs,
    uint64_t acquireNs,
    uint64_t presentNs,
    VulkanHwRender& hwRender
) {
    int64_t presentEnd = monotonicNs();
    if (stats.stepNs.empty()) {
        stats.windowStartFrame = framesPresented;
        stats.skippedAtStart = framesSkipped;
        stats.stepNs.reserve(STATS_INTERVAL_FRAMES);
        stats.acquireNs.reserve(STATS_INTERVAL_FRAMES);
        stats.presentNs.reserve(STATS_INTERVAL_FRAMES);
        stats.intervalNs.reserve(STATS_INTERVAL_FRAMES);
    }
    stats.stepNs.push_back(stepNs);
    stats.acquireNs.push_back(acquireNs);
    stats.presentNs.push_back(presentNs);
    if (stats.lastPresentEndNs > 0 && presentEnd > stats.lastPresentEndNs) {
        int64_t interval = presentEnd - stats.lastPresentEndNs;
        if (interval >= STATS_GAP_NS) {
            stats.gaps++;
        } else {
            stats.intervalNs.push_back(static_cast<uint64_t>(interval));
        }
    }
    stats.lastPresentEndNs = presentEnd;

#ifndef NDEBUG
    int64_t eventNs = 0;
    int64_t readNs = 0;
    if (hwRender.debugTakeInputRead(eventNs, readNs) && presentEnd > 0) {
        int64_t proxy = presentEnd - eventNs;
        stats.proxyNs.push_back(static_cast<uint64_t>(std::max<int64_t>(0, proxy)));
        VKLOGI(
            "vkpresenter: input proxy %.3f ms (event to core read %.3f ms, core read to present %.3f ms), frame %llu",
            proxy / 1e6,
            (readNs - eventNs) / 1e6,
            (presentEnd - readNs) / 1e6,
            static_cast<unsigned long long>(framesPresented)
        );
    }
#else
    (void) hwRender;
#endif
}

void VulkanPresenter::logFrameStats() {
    if (stats.stepNs.empty()) {
        return;
    }
    size_t frames = stats.stepNs.size();
    size_t stepsOverBudget = static_cast<size_t>(std::count_if(
        stats.stepNs.begin(),
        stats.stepNs.end(),
        [](uint64_t value) { return value > STEP_BUDGET_NS; }
    ));
    Summary step = summarize(stats.stepNs);
    Summary acquire = summarize(stats.acquireNs);
    Summary present = summarize(stats.presentNs);
    Summary interval = summarize(stats.intervalNs);
    double slowLimitMs = interval.p50Ms * 1.5;
    size_t slowIntervals = static_cast<size_t>(std::count_if(
        stats.intervalNs.begin(),
        stats.intervalNs.end(),
        [&](uint64_t value) { return static_cast<double>(value) / 1e6 > slowLimitMs; }
    ));
    VKLOGI(
        "vkpresenter: stats frames %llu-%llu (%zu): step ms avg %.3f p95 %.3f p99 %.3f max %.3f over16.7 %zu | "
        "acquire ms avg %.3f p95 %.3f max %.3f | present ms avg %.3f p95 %.3f max %.3f | "
        "interval ms avg %.3f median %.3f sd %.3f max %.3f over1.5x %zu gaps %llu | skipped %llu | mode %s images %zu requested %u",
        static_cast<unsigned long long>(stats.windowStartFrame),
        static_cast<unsigned long long>(framesPresented),
        frames,
        step.avgMs, step.p95Ms, step.p99Ms, step.maxMs, stepsOverBudget,
        acquire.avgMs, acquire.p95Ms, acquire.maxMs,
        present.avgMs, present.p95Ms, present.maxMs,
        interval.avgMs, interval.p50Ms, interval.sdMs, interval.maxMs, slowIntervals,
        static_cast<unsigned long long>(stats.gaps),
        static_cast<unsigned long long>(framesSkipped - stats.skippedAtStart),
        presentModeName(swapchainPresentMode),
        swapchainImages.size(),
        swapchainImageRequest
    );
#ifndef NDEBUG
    if (!stats.proxyNs.empty()) {
        size_t samples = stats.proxyNs.size();
        Summary proxy = summarize(stats.proxyNs);
        VKLOGI(
            "vkpresenter: stats frames %llu-%llu: input proxy n %zu avg %.3f p95 %.3f max %.3f ms",
            static_cast<unsigned long long>(stats.windowStartFrame),
            static_cast<unsigned long long>(framesPresented),
            samples,
            proxy.avgMs,
            proxy.p95Ms,
            proxy.maxMs
        );
    }
#endif
    stats.stepNs.clear();
    stats.acquireNs.clear();
    stats.presentNs.clear();
    stats.intervalNs.clear();
    stats.proxyNs.clear();
    stats.gaps = 0;
}
#endif

#ifndef NDEBUG
namespace {

bool readbackFormat(VkFormat format, bool& swapRedBlue) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            swapRedBlue = false;
            return true;
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            swapRedBlue = true;
            return true;
        default:
            return false;
    }
}

void appendBigEndian(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void appendChunk(std::vector<uint8_t>& out, const char* type, const uint8_t* data, size_t size) {
    appendBigEndian(out, static_cast<uint32_t>(size));
    size_t typeStart = out.size();
    out.insert(out.end(), type, type + 4);
    if (size > 0) {
        out.insert(out.end(), data, data + size);
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out.data() + typeStart, static_cast<uInt>(4 + size));
    appendBigEndian(out, static_cast<uint32_t>(crc));
}

bool writePng(const std::string& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& rows) {
    uLongf compressedSize = compressBound(static_cast<uLong>(rows.size()));
    std::vector<uint8_t> compressed(compressedSize);
    if (compress2(compressed.data(), &compressedSize, rows.data(), static_cast<uLong>(rows.size()), 6) != Z_OK) {
        return false;
    }
    compressed.resize(compressedSize);

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> header;
    appendBigEndian(header, width);
    appendBigEndian(header, height);
    header.push_back(8);
    header.push_back(6);
    header.push_back(0);
    header.push_back(0);
    header.push_back(0);
    appendChunk(png, "IHDR", header.data(), header.size());
    appendChunk(png, "IDAT", compressed.data(), compressed.size());
    appendChunk(png, "IEND", nullptr, 0);

    FILE* file = fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    size_t written = fwrite(png.data(), 1, png.size(), file);
    bool closed = fclose(file) == 0;
    return written == png.size() && closed;
}

}
#endif

bool VulkanPresenter::readbackRequested(const VulkanHwRender::PresentBatch& batch) const {
#ifndef NDEBUG
    return readbackFrame > 0 &&
        !readbackDone &&
        batch.image.set &&
        batch.newFrame &&
        static_cast<int64_t>(framesPresented + 1) >= readbackFrame;
#else
    return false;
#endif
}

bool VulkanPresenter::createReadbackBuffer(VkDeviceSize size, ReadbackBuffer& out) {
#ifndef NDEBUG
    const VkDeviceFns& dev = context.device();
    VkBufferCreateInfo bufferInfo {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = dev.vkCreateBuffer(dev.device, &bufferInfo, nullptr, &out.buffer);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: readback vkCreateBuffer failed: %d", result);
        out.buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements {};
    dev.vkGetBufferMemoryRequirements(dev.device, out.buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memoryProperties {};
    context.instance().vkGetPhysicalDeviceMemoryProperties(context.physicalDevice(), &memoryProperties);
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t typeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++) {
        if ((requirements.memoryTypeBits & (1u << i)) != 0 &&
            (memoryProperties.memoryTypes[i].propertyFlags & wanted) == wanted) {
            typeIndex = i;
            break;
        }
    }
    if (typeIndex == UINT32_MAX) {
        VKLOGE("vkpresenter: readback has no host-visible coherent memory type");
        destroyReadbackBuffer(out);
        return false;
    }
    VkMemoryAllocateInfo allocateInfo {};
    allocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocateInfo.allocationSize = requirements.size;
    allocateInfo.memoryTypeIndex = typeIndex;
    result = dev.vkAllocateMemory(dev.device, &allocateInfo, nullptr, &out.memory);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: readback vkAllocateMemory failed: %d", result);
        out.memory = VK_NULL_HANDLE;
        destroyReadbackBuffer(out);
        return false;
    }
    result = dev.vkBindBufferMemory(dev.device, out.buffer, out.memory, 0);
    if (result != VK_SUCCESS) {
        VKLOGE("vkpresenter: readback vkBindBufferMemory failed: %d", result);
        destroyReadbackBuffer(out);
        return false;
    }
    out.size = size;
    return true;
#else
    return false;
#endif
}

void VulkanPresenter::destroyReadbackBuffer(ReadbackBuffer& buffer) {
    if (!context.isDeviceAlive()) {
        buffer = ReadbackBuffer();
        return;
    }
    const VkDeviceFns& dev = context.device();
    if (buffer.buffer != VK_NULL_HANDLE) {
        dev.vkDestroyBuffer(dev.device, buffer.buffer, nullptr);
    }
    if (buffer.memory != VK_NULL_HANDLE) {
        dev.vkFreeMemory(dev.device, buffer.memory, nullptr);
    }
    buffer = ReadbackBuffer();
}

bool VulkanPresenter::recordCoreReadback(
    VkCommandBuffer commandBuffer,
    const VulkanHwRender::PresentImage& image,
    ReadbackBuffer& out
) {
#ifndef NDEBUG
    bool swapRedBlue = false;
    VkFormat format = image.image.create_info.format;
    if (!image.set || image.width == 0 || image.height == 0 || !readbackFormat(format, swapRedBlue)) {
        VKLOGW("vkpresenter: core readback skipped, image %ux%u format %d", image.width, image.height, static_cast<int>(format));
        return false;
    }
    if (!createReadbackBuffer(static_cast<VkDeviceSize>(image.width) * image.height * 4, out)) {
        return false;
    }
    out.width = image.width;
    out.height = image.height;
    out.format = format;

    const VkDeviceFns& dev = context.device();
    VkImageLayout layout = image.image.image_layout;
    bool general = layout == VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout copyLayout = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageSubresourceRange range = image.image.create_info.subresourceRange;

    VkImageMemoryBarrier toTransfer {};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toTransfer.oldLayout = layout;
    toTransfer.newLayout = copyLayout;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = image.image.create_info.image;
    toTransfer.subresourceRange = range;
    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,
        0, nullptr,
        0, nullptr,
        1, &toTransfer
    );

    VkBufferImageCopy region {};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = range.baseMipLevel;
    region.imageSubresource.baseArrayLayer = range.baseArrayLayer;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {image.width, image.height, 1};
    dev.vkCmdCopyImageToBuffer(commandBuffer, image.image.create_info.image, copyLayout, out.buffer, 1, &region);

    VkImageMemoryBarrier back = toTransfer;
    back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    back.oldLayout = copyLayout;
    back.newLayout = layout;
    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0,
        0, nullptr,
        0, nullptr,
        1, &back
    );
    return true;
#else
    return false;
#endif
}

bool VulkanPresenter::recordSwapchainReadback(VkCommandBuffer commandBuffer, VkImage image, ReadbackBuffer& out) {
#ifndef NDEBUG
    bool swapRedBlue = false;
    if (!swapchainTransferSrc || !readbackFormat(swapchainFormat, swapRedBlue)) {
        VKLOGW("vkpresenter: swapchain readback skipped, transfer src %d format %d", swapchainTransferSrc, static_cast<int>(swapchainFormat));
        return false;
    }
    if (!createReadbackBuffer(static_cast<VkDeviceSize>(swapchainExtent.width) * swapchainExtent.height * 4, out)) {
        return false;
    }
    out.width = swapchainExtent.width;
    out.height = swapchainExtent.height;
    out.format = swapchainFormat;

    const VkDeviceFns& dev = context.device();
    VkImageMemoryBarrier toTransfer {};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = image;
    toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,
        0, nullptr,
        0, nullptr,
        1, &toTransfer
    );

    VkBufferImageCopy region {};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {swapchainExtent.width, swapchainExtent.height, 1};
    dev.vkCmdCopyImageToBuffer(commandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &region);

    VkImageMemoryBarrier back = toTransfer;
    back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    back.dstAccessMask = 0;
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    back.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0,
        0, nullptr,
        0, nullptr,
        1, &back
    );
    return true;
#else
    return false;
#endif
}

void VulkanPresenter::writeReadback(ReadbackBuffer& buffer, const char* name) {
#ifndef NDEBUG
    if (buffer.buffer == VK_NULL_HANDLE) {
        return;
    }
    const VkDeviceFns& dev = context.device();
    void* mapped = nullptr;
    VkResult result = dev.vkMapMemory(dev.device, buffer.memory, 0, buffer.size, 0, &mapped);
    if (result != VK_SUCCESS || mapped == nullptr) {
        VKLOGE("vkpresenter: readback vkMapMemory failed: %d", result);
        destroyReadbackBuffer(buffer);
        return;
    }
    bool swapRedBlue = false;
    readbackFormat(buffer.format, swapRedBlue);
    const uint8_t* pixels = static_cast<const uint8_t*>(mapped);
    size_t rowBytes = static_cast<size_t>(buffer.width) * 4;
    std::vector<uint8_t> rows((rowBytes + 1) * buffer.height);
    for (uint32_t y = 0; y < buffer.height; y++) {
        uint8_t* row = rows.data() + y * (rowBytes + 1);
        row[0] = 0;
        const uint8_t* source = pixels + y * rowBytes;
        for (uint32_t x = 0; x < buffer.width; x++) {
            const uint8_t* pixel = source + x * 4;
            uint8_t* target = row + 1 + x * 4;
            target[0] = swapRedBlue ? pixel[2] : pixel[0];
            target[1] = pixel[1];
            target[2] = swapRedBlue ? pixel[0] : pixel[2];
            target[3] = pixel[3];
        }
    }
    dev.vkUnmapMemory(dev.device, buffer.memory);

    std::string path = Environment::getInstance().getSavesDirectory() + "/vk_readback_" + name + "_f" +
        std::to_string(readbackFrame) + ".png";
    bool written = writePng(path, buffer.width, buffer.height, rows);
    VKLOGI(
        "vkpresenter: readback %s %ux%u format %d -> %s (%s)",
        name,
        buffer.width,
        buffer.height,
        static_cast<int>(buffer.format),
        path.c_str(),
        written ? "written" : "write failed"
    );
    destroyReadbackBuffer(buffer);
#endif
}

bool VulkanPresenter::ensureCadenceImage(OwnedImage& out, VkFormat format, uint32_t width, uint32_t height) {
    if (out.image != VK_NULL_HANDLE && out.view != VK_NULL_HANDLE &&
        out.format == format && out.width == width && out.height == height) {
        return true;
    }
    if (!context.isDeviceAlive() || width == 0 || height == 0 || format == VK_FORMAT_UNDEFINED) {
        return false;
    }
    VkFormatProperties fmtProps {};
    context.instance().vkGetPhysicalDeviceFormatProperties(context.physicalDevice(), format, &fmtProps);
    const VkFormatFeatureFlags neededFeatures = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((fmtProps.optimalTilingFeatures & neededFeatures) != neededFeatures) {
        return false;
    }
    const VkDeviceFns& dev = context.device();
    if (out.view != VK_NULL_HANDLE) {
        dev.vkDestroyImageView(dev.device, out.view, nullptr);
    }
    if (out.image != VK_NULL_HANDLE) {
        dev.vkDestroyImage(dev.device, out.image, nullptr);
    }
    if (out.memory != VK_NULL_HANDLE) {
        dev.vkFreeMemory(dev.device, out.memory, nullptr);
    }
    out = OwnedImage();

    VkImageCreateInfo imgInfo {};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = format;
    imgInfo.extent = {width, height, 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (dev.vkCreateImage(dev.device, &imgInfo, nullptr, &out.image) != VK_SUCCESS) {
        out = OwnedImage();
        return false;
    }
    VkMemoryRequirements req {};
    dev.vkGetImageMemoryRequirements(dev.device, out.image, &req);
    VkPhysicalDeviceMemoryProperties memProps {};
    context.instance().vkGetPhysicalDeviceMemoryProperties(context.physicalDevice(), &memProps);
    uint32_t typeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((req.memoryTypeBits & (1u << i)) != 0 &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
            typeIndex = i;
            break;
        }
    }
    if (typeIndex == UINT32_MAX) {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
            if ((req.memoryTypeBits & (1u << i)) != 0) {
                typeIndex = i;
                break;
            }
        }
    }
    if (typeIndex == UINT32_MAX) {
        dev.vkDestroyImage(dev.device, out.image, nullptr);
        out = OwnedImage();
        return false;
    }
    VkMemoryAllocateInfo allocInfo {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex = typeIndex;
    if (dev.vkAllocateMemory(dev.device, &allocInfo, nullptr, &out.memory) != VK_SUCCESS) {
        dev.vkDestroyImage(dev.device, out.image, nullptr);
        out = OwnedImage();
        return false;
    }
    if (dev.vkBindImageMemory(dev.device, out.image, out.memory, 0) != VK_SUCCESS) {
        dev.vkDestroyImage(dev.device, out.image, nullptr);
        dev.vkFreeMemory(dev.device, out.memory, nullptr);
        out = OwnedImage();
        return false;
    }
    VkImageViewCreateInfo viewInfo {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = out.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (dev.vkCreateImageView(dev.device, &viewInfo, nullptr, &out.view) != VK_SUCCESS) {
        dev.vkDestroyImage(dev.device, out.image, nullptr);
        dev.vkFreeMemory(dev.device, out.memory, nullptr);
        out = OwnedImage();
        return false;
    }
    out.format = format;
    out.width = width;
    out.height = height;
    out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

void VulkanPresenter::destroyCadenceImages() {
    if (!context.isDeviceAlive()) {
        for (OwnedImage& img : cadenceImages) {
            img = OwnedImage();
        }
        return;
    }
    bool hasImages = std::any_of(std::begin(cadenceImages), std::end(cadenceImages), [](const OwnedImage& img) {
        return img.image != VK_NULL_HANDLE;
    });
    if (!hasImages) {
        return;
    }
    waitIdle();
    const VkDeviceFns& dev = context.device();
    for (OwnedImage& img : cadenceImages) {
        if (img.view != VK_NULL_HANDLE) {
            dev.vkDestroyImageView(dev.device, img.view, nullptr);
        }
        if (img.image != VK_NULL_HANDLE) {
            dev.vkDestroyImage(dev.device, img.image, nullptr);
        }
        if (img.memory != VK_NULL_HANDLE) {
            dev.vkFreeMemory(dev.device, img.memory, nullptr);
        }
        img = OwnedImage();
    }
}

void VulkanPresenter::resetCadenceState(bool destroyImages) {
    if (destroyImages) {
        destroyCadenceImages();
        cadenceFormat = VK_FORMAT_UNDEFINED;
        cadenceWidth = 0;
        cadenceHeight = 0;
    }
    cadencePrevIdx = 0;
    cadenceHeldIdx = 1;
    cadence = 1;
    cadenceStableNd = 0;
    cadencePrevWasNew = false;
    cadenceEarlyStreak = 0;
    cadenceHasHeld = false;
    cadenceTicksSinceNew = 0;
}

bool VulkanPresenter::recordCopyToCadenceImage(
    VkCommandBuffer commandBuffer,
    const VulkanHwRender::PresentImage& src,
    OwnedImage& dst
) {
    if (!src.set || src.width == 0 || src.height == 0 || dst.image == VK_NULL_HANDLE) {
        return false;
    }
    const VkDeviceFns& dev = context.device();
    VkImageLayout srcLayout = src.image.image_layout;
    bool keepSrcLayout = srcLayout == VK_IMAGE_LAYOUT_GENERAL || srcLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageLayout copySrcLayout = keepSrcLayout ? srcLayout : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageSubresourceRange srcRange = src.image.create_info.subresourceRange;

    VkImageMemoryBarrier barriers[2] {};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].oldLayout = srcLayout;
    barriers[0].newLayout = copySrcLayout;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].image = src.image.create_info.image;
    barriers[0].subresourceRange = srcRange;

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = dst.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].oldLayout = dst.layout;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].image = dst.image;
    barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,
        0, nullptr,
        0, nullptr,
        2, barriers
    );

    VkImageCopy region {};
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.mipLevel = srcRange.baseMipLevel;
    region.srcSubresource.baseArrayLayer = srcRange.baseArrayLayer;
    region.srcSubresource.layerCount = 1;
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.mipLevel = 0;
    region.dstSubresource.baseArrayLayer = 0;
    region.dstSubresource.layerCount = 1;
    region.extent = {src.width, src.height, 1};
    dev.vkCmdCopyImage(
        commandBuffer,
        src.image.create_info.image,
        copySrcLayout,
        dst.image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1,
        &region
    );

    uint32_t backCount = 0;
    VkImageMemoryBarrier backBarriers[2] {};
    if (!keepSrcLayout) {
        backBarriers[backCount] = barriers[0];
        backBarriers[backCount].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        backBarriers[backCount].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        backBarriers[backCount].oldLayout = copySrcLayout;
        backBarriers[backCount].newLayout = srcLayout;
        backCount++;
    }
    backBarriers[backCount] = barriers[1];
    backBarriers[backCount].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    backBarriers[backCount].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    backBarriers[backCount].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    backBarriers[backCount].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    backCount++;

    dev.vkCmdPipelineBarrier(
        commandBuffer,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0,
        0, nullptr,
        0, nullptr,
        backCount, backBarriers
    );
    dst.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return true;
}

void VulkanPresenter::detachWindow() {
    if (window == nullptr && surfaceHandle == VK_NULL_HANDLE) {
        return;
    }
    stats.lastPresentEndNs = 0;
    resetCadenceState(false);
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
        destroyRenderPass();
        destroyDeviceObjects();
    }
}

}
