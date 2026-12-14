#include "vkfilterchain.h"
#include "vkloader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace libretrodroid {

namespace {

std::mutex spirvCacheMutex;
std::unordered_map<std::string, VkPassSpirv> spirvCache;

bool compileCached(const ShaderManager::Pass& pass, VkPassSpirv& out, std::string& error) {
    std::string key = pass.vertex;
    key.push_back('\0');
    key += pass.fragment;
    {
        std::lock_guard<std::mutex> lock(spirvCacheMutex);
        auto found = spirvCache.find(key);
        if (found != spirvCache.end()) {
            out = found->second;
            return true;
        }
    }
    if (!VkShaderCompiler::compile(pass, out, error)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(spirvCacheMutex);
    spirvCache[key] = out;
    return true;
}

void clampDimensions(uint32_t& width, uint32_t& height, uint32_t maxDimension) {
    width = std::max(1U, width);
    height = std::max(1U, height);
    uint32_t longest = std::max(width, height);
    if (longest > maxDimension) {
        double ratio = static_cast<double>(maxDimension) / static_cast<double>(longest);
        width = std::max(1U, static_cast<uint32_t>(std::lround(width * ratio)));
        height = std::max(1U, static_cast<uint32_t>(std::lround(height * ratio)));
    }
}

}

VkFilterChain::VkFilterChain(VulkanContext& context) : context(context) {
}

VkFilterChain::~VkFilterChain() {
    destroy();
}

bool VkFilterChain::wanted(const VkVideoFrameParams& params) {
    if (!params.shaderConfig) {
        return false;
    }
    return params.shaderConfig->type != ShaderManager::Type::SHADER_DEFAULT || !params.shaderConfig->params.empty();
}

bool VkFilterChain::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wantedFlags, uint32_t& out) const {
    VkPhysicalDeviceMemoryProperties memoryProperties {};
    context.instance().vkGetPhysicalDeviceMemoryProperties(context.physicalDevice(), &memoryProperties);
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) != 0 &&
            (memoryProperties.memoryTypes[i].propertyFlags & wantedFlags) == wantedFlags) {
            out = i;
            return true;
        }
    }
    return false;
}

bool VkFilterChain::createOffscreenRenderPass(VkFormat format, VkRenderPass& out) {
    const VkDeviceFns& dev = context.device();

    VkAttachmentDescription attachment {};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkAttachmentReference colorReference {};
    colorReference.attachment = 0;
    colorReference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;

    VkSubpassDependency dependencies[2] {};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].srcSubpass = 0;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo createInfo {};
    createInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    createInfo.attachmentCount = 1;
    createInfo.pAttachments = &attachment;
    createInfo.subpassCount = 1;
    createInfo.pSubpasses = &subpass;
    createInfo.dependencyCount = 2;
    createInfo.pDependencies = dependencies;

    VkResult result = dev.vkCreateRenderPass(dev.device, &createInfo, nullptr, &out);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateRenderPass (offscreen, format %d) failed: %d", static_cast<int>(format), result);
        out = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkFilterChain::createDeviceObjects(uint32_t frameSlots) {
    if (deviceObjectsCreated) {
        return true;
    }
    if (!context.isDeviceAlive()) {
        return false;
    }
    const VkDeviceFns& dev = context.device();
    slots = frameSlots;

    VkDescriptorSetLayoutBinding bindings[VkShaderCompiler::BINDING_COUNT] {};
    for (uint32_t i = 0; i < VkShaderCompiler::BINDING_COUNT; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[i].descriptorType = i == VkShaderCompiler::BINDING_PASS_UNIFORMS
            ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
            : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo {};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = VkShaderCompiler::BINDING_COUNT;
    layoutInfo.pBindings = bindings;
    VkResult result = dev.vkCreateDescriptorSetLayout(dev.device, &layoutInfo, nullptr, &setLayout);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateDescriptorSetLayout failed: %d", result);
        setLayout = VK_NULL_HANDLE;
        destroy();
        return false;
    }

    VkPushConstantRange pushRange {};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = PUSH_CONSTANT_FLOATS * sizeof(float);
    VkPipelineLayoutCreateInfo pipelineLayoutInfo {};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    result = dev.vkCreatePipelineLayout(dev.device, &pipelineLayoutInfo, nullptr, &pipelineLayout);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreatePipelineLayout failed: %d", result);
        pipelineLayout = VK_NULL_HANDLE;
        destroy();
        return false;
    }

    uint32_t setCount = slots * SETS_PER_SLOT;
    VkDescriptorPoolSize poolSizes[2] {};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSizes[0].descriptorCount = setCount * (VkShaderCompiler::BINDING_COUNT - 1);
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    poolSizes[1].descriptorCount = setCount;
    VkDescriptorPoolCreateInfo poolInfo {};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = setCount;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = poolSizes;
    result = dev.vkCreateDescriptorPool(dev.device, &poolInfo, nullptr, &descriptorPool);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateDescriptorPool failed: %d", result);
        descriptorPool = VK_NULL_HANDLE;
        destroy();
        return false;
    }
    std::vector<VkDescriptorSetLayout> setLayouts(setCount, setLayout);
    descriptorSets.assign(setCount, VK_NULL_HANDLE);
    VkDescriptorSetAllocateInfo setInfo {};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setInfo.descriptorPool = descriptorPool;
    setInfo.descriptorSetCount = setCount;
    setInfo.pSetLayouts = setLayouts.data();
    result = dev.vkAllocateDescriptorSets(dev.device, &setInfo, descriptorSets.data());
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkAllocateDescriptorSets failed: %d", result);
        descriptorSets.clear();
        destroy();
        return false;
    }

    VkSamplerCreateInfo samplerInfo {};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.maxAnisotropy = 1.0f;
    samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &nearestSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateSampler (nearest) failed: %d", result);
        nearestSampler = VK_NULL_HANDLE;
        destroy();
        return false;
    }
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &linearSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateSampler (linear) failed: %d", result);
        linearSampler = VK_NULL_HANDLE;
        destroy();
        return false;
    }

    VkPhysicalDeviceProperties properties {};
    context.instance().vkGetPhysicalDeviceProperties(context.physicalDevice(), &properties);
    maxTargetDimension = std::max(64U, std::min(properties.limits.maxImageDimension2D, 2560U));
    VkDeviceSize alignment = std::max<VkDeviceSize>(1, properties.limits.minUniformBufferOffsetAlignment);
    uniformStride = ((sizeof(VkPassUniforms) + alignment - 1) / alignment) * alignment;

    uniformBuffers.assign(slots, UniformBuffer {});
    for (UniformBuffer& uniform : uniformBuffers) {
        VkBufferCreateInfo bufferInfo {};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = uniformStride * SETS_PER_SLOT;
        bufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        result = dev.vkCreateBuffer(dev.device, &bufferInfo, nullptr, &uniform.buffer);
        if (result != VK_SUCCESS) {
            VKLOGE("vkfilters: vkCreateBuffer (uniforms) failed: %d", result);
            uniform.buffer = VK_NULL_HANDLE;
            destroy();
            return false;
        }
        VkMemoryRequirements requirements {};
        dev.vkGetBufferMemoryRequirements(dev.device, uniform.buffer, &requirements);
        uint32_t typeIndex = 0;
        if (!findMemoryType(
                requirements.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                typeIndex)) {
            VKLOGE("vkfilters: no host-visible coherent memory for uniforms");
            destroy();
            return false;
        }
        VkMemoryAllocateInfo allocateInfo {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocateInfo.allocationSize = requirements.size;
        allocateInfo.memoryTypeIndex = typeIndex;
        result = dev.vkAllocateMemory(dev.device, &allocateInfo, nullptr, &uniform.memory);
        if (result != VK_SUCCESS) {
            VKLOGE("vkfilters: vkAllocateMemory (uniforms) failed: %d", result);
            uniform.memory = VK_NULL_HANDLE;
            destroy();
            return false;
        }
        result = dev.vkBindBufferMemory(dev.device, uniform.buffer, uniform.memory, 0);
        if (result != VK_SUCCESS) {
            VKLOGE("vkfilters: vkBindBufferMemory (uniforms) failed: %d", result);
            destroy();
            return false;
        }
        void* mapped = nullptr;
        result = dev.vkMapMemory(dev.device, uniform.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        if (result != VK_SUCCESS) {
            VKLOGE("vkfilters: vkMapMemory (uniforms) failed: %d", result);
            destroy();
            return false;
        }
        uniform.mapped = static_cast<uint8_t*>(mapped);
    }

    if (!createOffscreenRenderPass(VK_FORMAT_R8G8B8A8_UNORM, offscreenRenderPassUnorm)) {
        destroy();
        return false;
    }
    VkFormatProperties formatProperties {};
    context.instance().vkGetPhysicalDeviceFormatProperties(
        context.physicalDevice(),
        VK_FORMAT_R16G16B16A16_SFLOAT,
        &formatProperties
    );
    const VkFormatFeatureFlags floatFeatures =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    floatTargetsSupported = (formatProperties.optimalTilingFeatures & floatFeatures) == floatFeatures &&
        createOffscreenRenderPass(VK_FORMAT_R16G16B16A16_SFLOAT, offscreenRenderPassFloat);

    deviceObjectsCreated = true;
    VKLOGI(
        "vkfilters: device objects ready, %u slots, uniform stride %llu, max target %u, float targets %s",
        slots,
        static_cast<unsigned long long>(uniformStride),
        maxTargetDimension,
        floatTargetsSupported ? "yes" : "no"
    );
    return true;
}

void VkFilterChain::destroy() {
    bool alive = context.isDeviceAlive();
    if (alive) {
        destroyChain();
        const VkDeviceFns& dev = context.device();
        if (offscreenRenderPassUnorm != VK_NULL_HANDLE) {
            dev.vkDestroyRenderPass(dev.device, offscreenRenderPassUnorm, nullptr);
        }
        if (offscreenRenderPassFloat != VK_NULL_HANDLE) {
            dev.vkDestroyRenderPass(dev.device, offscreenRenderPassFloat, nullptr);
        }
        for (UniformBuffer& uniform : uniformBuffers) {
            if (uniform.mapped != nullptr) {
                dev.vkUnmapMemory(dev.device, uniform.memory);
            }
            if (uniform.buffer != VK_NULL_HANDLE) {
                dev.vkDestroyBuffer(dev.device, uniform.buffer, nullptr);
            }
            if (uniform.memory != VK_NULL_HANDLE) {
                dev.vkFreeMemory(dev.device, uniform.memory, nullptr);
            }
        }
        if (nearestSampler != VK_NULL_HANDLE) {
            dev.vkDestroySampler(dev.device, nearestSampler, nullptr);
        }
        if (linearSampler != VK_NULL_HANDLE) {
            dev.vkDestroySampler(dev.device, linearSampler, nullptr);
        }
        if (descriptorPool != VK_NULL_HANDLE) {
            dev.vkDestroyDescriptorPool(dev.device, descriptorPool, nullptr);
        }
        if (pipelineLayout != VK_NULL_HANDLE) {
            dev.vkDestroyPipelineLayout(dev.device, pipelineLayout, nullptr);
        }
        if (setLayout != VK_NULL_HANDLE) {
            dev.vkDestroyDescriptorSetLayout(dev.device, setLayout, nullptr);
        }
    }
    passes.clear();
    destroyHistory();
    historyPass = Pass {};
    usesPrevFrame = false;
    offscreenRenderPassUnorm = VK_NULL_HANDLE;
    offscreenRenderPassFloat = VK_NULL_HANDLE;
    uniformBuffers.clear();
    nearestSampler = VK_NULL_HANDLE;
    linearSampler = VK_NULL_HANDLE;
    descriptorPool = VK_NULL_HANDLE;
    descriptorSets.clear();
    pipelineLayout = VK_NULL_HANDLE;
    setLayout = VK_NULL_HANDLE;
    floatTargetsSupported = false;
    builtRevision = 0;
    buildFailed = false;
    finalPass = VK_NULL_HANDLE;
    finalPassGeneration = 0;
    targetsReady = false;
    deviceObjectsCreated = false;
}

void VkFilterChain::waitIdle() {
    if (!context.isDeviceAlive()) {
        return;
    }
    std::lock_guard<std::mutex> lock(context.queueMutex());
    VkResult result = context.device().vkQueueWaitIdle(context.queue());
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkQueueWaitIdle failed: %d", result);
    }
}

void VkFilterChain::destroyTarget(Target& target) {
    const VkDeviceFns& dev = context.device();
    if (target.framebuffer != VK_NULL_HANDLE) {
        dev.vkDestroyFramebuffer(dev.device, target.framebuffer, nullptr);
    }
    if (target.view != VK_NULL_HANDLE) {
        dev.vkDestroyImageView(dev.device, target.view, nullptr);
    }
    if (target.image != VK_NULL_HANDLE) {
        dev.vkDestroyImage(dev.device, target.image, nullptr);
    }
    if (target.memory != VK_NULL_HANDLE) {
        dev.vkFreeMemory(dev.device, target.memory, nullptr);
    }
    target = Target {};
}

void VkFilterChain::destroyTargets() {
    if (context.isDeviceAlive()) {
        for (Pass& pass : passes) {
            destroyTarget(pass.target);
        }
        destroyTarget(cropPass.target);
    }
    targetCropPrepass = false;
    targetsReady = false;
}

void VkFilterChain::destroyPass(Pass& pass) {
    const VkDeviceFns& dev = context.device();
    if (pass.pipeline != VK_NULL_HANDLE) {
        dev.vkDestroyPipeline(dev.device, pass.pipeline, nullptr);
    }
    if (pass.vertex != VK_NULL_HANDLE) {
        dev.vkDestroyShaderModule(dev.device, pass.vertex, nullptr);
    }
    if (pass.fragment != VK_NULL_HANDLE) {
        dev.vkDestroyShaderModule(dev.device, pass.fragment, nullptr);
    }
    pass.pipeline = VK_NULL_HANDLE;
    pass.vertex = VK_NULL_HANDLE;
    pass.fragment = VK_NULL_HANDLE;
}

void VkFilterChain::destroyHistory() {
    if (context.isDeviceAlive()) {
        for (Target& target : history) {
            destroyTarget(target);
        }
    }
    history = {};
    historySourceWidth = 0;
    historySourceHeight = 0;
    historyLatest = 0;
    historyFrames = 0;
}

bool VkFilterChain::createHistory(uint32_t width, uint32_t height) {
    uint32_t targetWidth = width;
    uint32_t targetHeight = height;
    clampDimensions(targetWidth, targetHeight, maxTargetDimension);
    for (Target& target : history) {
        if (!createTarget(target, targetWidth, targetHeight, false)) {
            destroyHistory();
            return false;
        }
    }
    historySourceWidth = width;
    historySourceHeight = height;
    historyLatest = 0;
    historyFrames = 0;
    return true;
}

void VkFilterChain::destroyChain() {
    destroyTargets();
    destroyHistory();
    if (context.isDeviceAlive()) {
        for (Pass& pass : passes) {
            destroyPass(pass);
        }
        destroyPass(cropPass);
        destroyPass(historyPass);
    }
    passes.clear();
    cropPass = Pass {};
    historyPass = Pass {};
    usesPrevFrame = false;
    finalPass = VK_NULL_HANDLE;
    finalPassGeneration = 0;
}

void VkFilterChain::release() {
    if (passes.empty() && !buildFailed && builtRevision == 0) {
        return;
    }
    if (!passes.empty()) {
        waitIdle();
    }
    destroyChain();
    builtRevision = 0;
    buildFailed = false;
    VKLOGI("vkfilters: chain released, Default is drawn");
}

bool VkFilterChain::createTarget(Target& target, uint32_t width, uint32_t height, bool floatingPoint) {
    const VkDeviceFns& dev = context.device();
    target.format = floatingPoint ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    target.width = width;
    target.height = height;

    VkImageCreateInfo imageInfo {};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = target.format;
    imageInfo.extent = { width, height, 1 };
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult result = dev.vkCreateImage(dev.device, &imageInfo, nullptr, &target.image);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateImage %ux%u failed: %d", width, height, result);
        target.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements {};
    dev.vkGetImageMemoryRequirements(dev.device, target.image, &requirements);
    uint32_t typeIndex = 0;
    if (!findMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, typeIndex) &&
        !findMemoryType(requirements.memoryTypeBits, 0, typeIndex)) {
        VKLOGE("vkfilters: no memory type for a %ux%u target", width, height);
        return false;
    }
    VkMemoryAllocateInfo allocateInfo {};
    allocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocateInfo.allocationSize = requirements.size;
    allocateInfo.memoryTypeIndex = typeIndex;
    result = dev.vkAllocateMemory(dev.device, &allocateInfo, nullptr, &target.memory);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkAllocateMemory for a %ux%u target failed: %d", width, height, result);
        target.memory = VK_NULL_HANDLE;
        return false;
    }
    result = dev.vkBindImageMemory(dev.device, target.image, target.memory, 0);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkBindImageMemory failed: %d", result);
        return false;
    }

    VkImageViewCreateInfo viewInfo {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = target.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = target.format;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    result = dev.vkCreateImageView(dev.device, &viewInfo, nullptr, &target.view);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateImageView failed: %d", result);
        target.view = VK_NULL_HANDLE;
        return false;
    }

    VkFramebufferCreateInfo framebufferInfo {};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = floatingPoint ? offscreenRenderPassFloat : offscreenRenderPassUnorm;
    framebufferInfo.attachmentCount = 1;
    framebufferInfo.pAttachments = &target.view;
    framebufferInfo.width = width;
    framebufferInfo.height = height;
    framebufferInfo.layers = 1;
    result = dev.vkCreateFramebuffer(dev.device, &framebufferInfo, nullptr, &target.framebuffer);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateFramebuffer failed: %d", result);
        target.framebuffer = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkFilterChain::createTargets(
    uint32_t baseWidth,
    uint32_t baseHeight,
    uint32_t viewportWidth,
    uint32_t viewportHeight,
    bool cropPrepass
) {
    if (cropPrepass && !createTarget(cropPass.target, baseWidth, baseHeight, false)) {
        destroyTargets();
        return false;
    }
    for (size_t i = 0; i + 1 < passes.size(); i++) {
        const ShaderManager::Pass& source = passes[i].source;
        uint32_t width;
        uint32_t height;
        if (source.scaleToViewport && viewportWidth > 0 && viewportHeight > 0) {
            width = viewportWidth;
            height = viewportHeight;
        } else {
            width = static_cast<uint32_t>(std::max(1L, std::lround(baseWidth * source.scale)));
            height = static_cast<uint32_t>(std::max(1L, std::lround(baseHeight * source.scale)));
        }
        clampDimensions(width, height, maxTargetDimension);
        if (!createTarget(passes[i].target, width, height, source.fpFramebuffer && floatTargetsSupported)) {
            destroyTargets();
            return false;
        }
    }
    targetBaseWidth = baseWidth;
    targetBaseHeight = baseHeight;
    targetViewportWidth = viewportWidth;
    targetViewportHeight = viewportHeight;
    targetCropPrepass = cropPrepass;
    targetsReady = true;
    return true;
}

bool VkFilterChain::createPipeline(Pass& pass, VkRenderPass renderPass) {
    const VkDeviceFns& dev = context.device();

    VkPipelineShaderStageCreateInfo stages[2] {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = pass.vertex;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = pass.fragment;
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

    VkResult result = dev.vkCreateGraphicsPipelines(dev.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pass.pipeline);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: vkCreateGraphicsPipelines failed: %d", result);
        pass.pipeline = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkFilterChain::compilePass(Pass& pass, size_t index) {
    const VkDeviceFns& dev = context.device();
    VkPassSpirv spirv;
    std::string error;
    if (!compileCached(pass.source, spirv, error)) {
        VKLOGE("vkfilters: pass %zu does not compile: %s", index, error.c_str());
        return false;
    }
    VkShaderModuleCreateInfo moduleInfo {};
    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    moduleInfo.codeSize = spirv.vertex.size() * sizeof(uint32_t);
    moduleInfo.pCode = spirv.vertex.data();
    VkResult result = dev.vkCreateShaderModule(dev.device, &moduleInfo, nullptr, &pass.vertex);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: pass %zu vkCreateShaderModule (vertex) failed: %d", index, result);
        pass.vertex = VK_NULL_HANDLE;
        return false;
    }
    moduleInfo.codeSize = spirv.fragment.size() * sizeof(uint32_t);
    moduleInfo.pCode = spirv.fragment.data();
    result = dev.vkCreateShaderModule(dev.device, &moduleInfo, nullptr, &pass.fragment);
    if (result != VK_SUCCESS) {
        VKLOGE("vkfilters: pass %zu vkCreateShaderModule (fragment) failed: %d", index, result);
        pass.fragment = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkFilterChain::buildChain(const ShaderManager::Chain& chain) {
    auto start = std::chrono::steady_clock::now();
    linearTexture = chain.linearTexture;
    hasMixFramesPrefix = chain.hasMixFramesPrefix;
    usesPrevFrame = chain.usesPrevFrame;
    passes.assign(chain.passes.size(), Pass {});
    for (size_t i = 0; i < chain.passes.size(); i++) {
        Pass& pass = passes[i];
        pass.source = chain.passes[i];
        if (!compilePass(pass, i)) {
            return false;
        }
        if (i + 1 < chain.passes.size()) {
            VkRenderPass renderPass = pass.source.fpFramebuffer && floatTargetsSupported
                ? offscreenRenderPassFloat
                : offscreenRenderPassUnorm;
            if (!createPipeline(pass, renderPass)) {
                return false;
            }
        }
    }
    cropPass = Pass {};
    if (chain.passes.size() > 1 && !hasMixFramesPrefix) {
        cropPass.source = ShaderManager::getPassthroughCropPass();
        if (!compilePass(cropPass, MAX_PASSES - 1) || !createPipeline(cropPass, offscreenRenderPassUnorm)) {
            return false;
        }
    }
    historyPass = Pass {};
    if (usesPrevFrame) {
        historyPass.source = ShaderManager::getPassthroughCropPass();
        if (!compilePass(historyPass, HISTORY_SET) || !createPipeline(historyPass, offscreenRenderPassUnorm)) {
            return false;
        }
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    VKLOGI("vkfilters: chain with %zu passes built in %.1f ms", passes.size(), ms);
    return true;
}

void VkFilterChain::computeSizes(
    const VkVideoFrameParams& params,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint32_t& baseWidth,
    uint32_t& baseHeight,
    uint32_t& viewportWidth,
    uint32_t& viewportHeight,
    float& finalOutWidth,
    float& finalOutHeight
) const {
    const std::array<float, 4>& bounds = params.renderedBounds;
    finalOutWidth = std::max(1.0F, (bounds[2] - bounds[0]) * static_cast<float>(params.screenWidth));
    finalOutHeight = std::max(1.0F, (bounds[3] - bounds[1]) * static_cast<float>(params.screenHeight));
    viewportWidth = static_cast<uint32_t>(std::lround(finalOutWidth));
    viewportHeight = static_cast<uint32_t>(std::lround(finalOutHeight));
    bool cropped = params.overscanCrop && passes.size() > 1 && sourceWidth > 0 && sourceHeight > 0;
    if (cropped) {
        baseWidth = std::max(1U, static_cast<uint32_t>(std::lround(sourceWidth * params.activeWidthFraction)));
        baseHeight = std::max(1U, static_cast<uint32_t>(std::lround(sourceHeight * params.activeHeightFraction)));
    } else {
        baseWidth = sourceWidth;
        baseHeight = sourceHeight;
    }
}

bool VkFilterChain::prepare(
    const VkVideoFrameParams& params,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    VkRenderPass finalRenderPass,
    uint64_t finalRenderPassGeneration
) {
    if (!deviceObjectsCreated || !params.shaderConfig || finalRenderPass == VK_NULL_HANDLE ||
        sourceWidth == 0 || sourceHeight == 0) {
        return false;
    }
    if (params.shaderRevision != builtRevision) {
        if (!passes.empty()) {
            waitIdle();
        }
        destroyChain();
        builtRevision = params.shaderRevision;
        buildFailed = false;
        ShaderManager::Chain chain = ShaderManager::getShader(*params.shaderConfig);
        if (chain.passes.empty() || chain.passes.size() > MAX_PASSES - 1) {
            VKLOGW("vkfilters: shader type %d has %zu passes, using Default",
                static_cast<int>(params.shaderConfig->type), chain.passes.size());
            buildFailed = true;
        } else if (!buildChain(chain)) {
            VKLOGW("vkfilters: shader type %d could not be built, using Default",
                static_cast<int>(params.shaderConfig->type));
            destroyChain();
            buildFailed = true;
        }
    }
    if (buildFailed) {
        return false;
    }

    if (finalPass != finalRenderPass || finalPassGeneration != finalRenderPassGeneration) {
        Pass& last = passes.back();
        if (last.pipeline != VK_NULL_HANDLE) {
            waitIdle();
            context.device().vkDestroyPipeline(context.device().device, last.pipeline, nullptr);
            last.pipeline = VK_NULL_HANDLE;
        }
        if (!createPipeline(last, finalRenderPass)) {
            destroyChain();
            buildFailed = true;
            return false;
        }
        finalPass = finalRenderPass;
        finalPassGeneration = finalRenderPassGeneration;
    }

    uint32_t baseWidth = 0;
    uint32_t baseHeight = 0;
    uint32_t viewportWidth = 0;
    uint32_t viewportHeight = 0;
    float outWidth = 1.0F;
    float outHeight = 1.0F;
    computeSizes(
        params,
        sourceWidth,
        sourceHeight,
        baseWidth,
        baseHeight,
        viewportWidth,
        viewportHeight,
        outWidth,
        outHeight
    );
    bool cropped = baseWidth != sourceWidth || baseHeight != sourceHeight;
    bool cropPrepass = cropped && !hasMixFramesPrefix && cropPass.pipeline != VK_NULL_HANDLE;
    bool sizesChanged = baseWidth != targetBaseWidth || baseHeight != targetBaseHeight ||
        viewportWidth != targetViewportWidth || viewportHeight != targetViewportHeight ||
        cropPrepass != targetCropPrepass;
    if (passes.size() > 1 && (!targetsReady || sizesChanged)) {
        if (targetsReady) {
            waitIdle();
        }
        destroyTargets();
        if (!createTargets(baseWidth, baseHeight, viewportWidth, viewportHeight, cropPrepass)) {
            VKLOGW("vkfilters: intermediate images could not be created, using Default");
            destroyChain();
            buildFailed = true;
            return false;
        }
        VKLOGI(
            "vkfilters: intermediate images for source %ux%u (base %ux%u, crop prepass %s), viewport %ux%u",
            sourceWidth,
            sourceHeight,
            baseWidth,
            baseHeight,
            cropPrepass ? "yes" : "no",
            viewportWidth,
            viewportHeight
        );
    }

    if (usesPrevFrame &&
        (history[0].image == VK_NULL_HANDLE ||
         historySourceWidth != sourceWidth ||
         historySourceHeight != sourceHeight)) {
        if (history[0].image != VK_NULL_HANDLE) {
            waitIdle();
        }
        destroyHistory();
        if (!createHistory(sourceWidth, sourceHeight)) {
            VKLOGW("vkfilters: previous-frame images could not be created, using Default");
            destroyChain();
            buildFailed = true;
            return false;
        }
        VKLOGI(
            "vkfilters: previous-frame images %ux%u for source %ux%u",
            history[0].width,
            history[0].height,
            sourceWidth,
            sourceHeight
        );
    }

    frameSourceWidth = sourceWidth;
    frameSourceHeight = sourceHeight;
    frameBaseWidth = baseWidth;
    frameBaseHeight = baseHeight;
    frameCropped = cropped;
    frameCropPrepass = cropPrepass && passes.size() > 1;
    frameOutWidth = outWidth;
    frameOutHeight = outHeight;
    return true;
}

void VkFilterChain::recordPass(VkCommandBuffer commandBuffer, const Frame& frame, uint32_t index, bool last) {
    const VkDeviceFns& dev = context.device();
    const VkVideoFrameParams& params = *frame.params;
    const Pass& pass = passes[index];
    VkDescriptorSet set = descriptorSets[frame.slot * SETS_PER_SLOT + index];

    VkDescriptorImageInfo source {};
    if (hasMixFramesPrefix && index > 0) {
        source.sampler = passes[0].source.linear ? linearSampler : nearestSampler;
        source.imageView = passes[0].target.view;
        source.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else if (frameCropPrepass) {
        source.sampler = linearTexture ? linearSampler : nearestSampler;
        source.imageView = cropPass.target.view;
        source.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        source.sampler = linearTexture ? linearSampler : nearestSampler;
        source.imageView = frame.sourceView;
        source.imageLayout = frame.sourceLayout;
    }
    VkDescriptorImageInfo previous = source;
    if (index > 0) {
        previous.sampler = passes[index - 1].source.linear ? linearSampler : nearestSampler;
        previous.imageView = passes[index - 1].target.view;
        previous.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkDescriptorImageInfo previous2 = source;
    uint32_t firstWithPrev2 = hasMixFramesPrefix ? 3U : 2U;
    if (index >= firstWithPrev2) {
        previous2.sampler = passes[index - 2].source.linear ? linearSampler : nearestSampler;
        previous2.imageView = passes[index - 2].target.view;
        previous2.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkDescriptorImageInfo prevFrame {};
    prevFrame.sampler = linearTexture ? linearSampler : nearestSampler;
    prevFrame.imageView = frame.sourceView;
    prevFrame.imageLayout = frame.sourceLayout;
    if (usesPrevFrame && framePrevView != VK_NULL_HANDLE) {
        prevFrame.imageView = framePrevView;
        prevFrame.imageLayout = framePrevLayout;
    }
    VkDescriptorImageInfo images[4] = { source, previous, previous2, prevFrame };

    VkDescriptorBufferInfo bufferInfo {};
    bufferInfo.buffer = uniformBuffers[frame.slot].buffer;
    bufferInfo.offset = uniformStride * index;
    bufferInfo.range = sizeof(VkPassUniforms);

    VkWriteDescriptorSet writes[VkShaderCompiler::BINDING_COUNT] {};
    for (uint32_t i = 0; i < VkShaderCompiler::BINDING_COUNT; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        if (i == VkShaderCompiler::BINDING_PASS_UNIFORMS) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = &bufferInfo;
        } else {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
    }
    dev.vkUpdateDescriptorSets(dev.device, VkShaderCompiler::BINDING_COUNT, writes, 0, nullptr);
    descriptorWrites++;

    bool croppedSize = frameCropped && (frameCropPrepass || index > 0);
    float textureWidth = croppedSize ? static_cast<float>(frameBaseWidth) : static_cast<float>(frameSourceWidth);
    float textureHeight = croppedSize ? static_cast<float>(frameBaseHeight) : static_cast<float>(frameSourceHeight);
    VkPassUniforms uniforms;
    uniforms.textureSize[0] = textureWidth;
    uniforms.textureSize[1] = textureHeight;
    uniforms.outputSize[0] = last ? frameOutWidth : static_cast<float>(pass.target.width);
    uniforms.outputSize[1] = last ? frameOutHeight : static_cast<float>(pass.target.height);
    if (index == 0) {
        uniforms.previousPassSize[0] = static_cast<float>(frameBaseWidth);
        uniforms.previousPassSize[1] = static_cast<float>(frameBaseHeight);
    } else {
        uniforms.previousPassSize[0] = static_cast<float>(passes[index - 1].target.width);
        uniforms.previousPassSize[1] = static_cast<float>(passes[index - 1].target.height);
    }
    uniforms.screenDensity = textureWidth > 0.0F && textureHeight > 0.0F
        ? std::min(
            static_cast<float>(params.screenWidth) / textureWidth,
            static_cast<float>(params.screenHeight) / textureHeight
        )
        : 1.0F;
    uniforms.frameCount = static_cast<float>(frame.frameCount % 100000U);
    std::memcpy(uniformBuffers[frame.slot].mapped + uniformStride * index, &uniforms, sizeof(uniforms));

    float pushConstants[PUSH_CONSTANT_FLOATS];
    if (last) {
        std::copy(frame.finalTransform, frame.finalTransform + 4, pushConstants);
        std::copy(params.positions.begin(), params.positions.end(), pushConstants + 4);
    } else {
        pushConstants[0] = 1.0F;
        pushConstants[1] = 0.0F;
        pushConstants[2] = 0.0F;
        pushConstants[3] = 1.0F;
        std::copy(params.framebufferPositions.begin(), params.framebufferPositions.end(), pushConstants + 4);
    }
    if (index == 0 && !frameCropPrepass) {
        std::copy(params.texCoords.begin(), params.texCoords.end(), pushConstants + 16);
    } else {
        std::copy(params.fullTexCoords.begin(), params.fullTexCoords.end(), pushConstants + 16);
    }

    VkViewport viewport {};
    viewport.width = static_cast<float>(last ? frame.swapchainExtent.width : pass.target.width);
    viewport.height = static_cast<float>(last ? frame.swapchainExtent.height : pass.target.height);
    viewport.maxDepth = 1.0f;
    VkRect2D scissor {};
    scissor.extent = last ? frame.swapchainExtent : VkExtent2D { pass.target.width, pass.target.height };

    dev.vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pass.pipeline);
    dev.vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    dev.vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
    dev.vkCmdBindDescriptorSets(
        commandBuffer,
        VK_PIPELINE_BIND_POINT_GRAPHICS,
        pipelineLayout,
        0,
        1,
        &set,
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

void VkFilterChain::recordCropPrepass(VkCommandBuffer commandBuffer, const Frame& frame) {
    const VkDeviceFns& dev = context.device();
    const VkVideoFrameParams& params = *frame.params;
    const uint32_t index = MAX_PASSES - 1;
    VkDescriptorSet set = descriptorSets[frame.slot * SETS_PER_SLOT + index];

    VkDescriptorImageInfo source {};
    source.sampler = linearTexture ? linearSampler : nearestSampler;
    source.imageView = frame.sourceView;
    source.imageLayout = frame.sourceLayout;
    VkDescriptorImageInfo images[4] = { source, source, source, source };
    VkDescriptorBufferInfo bufferInfo {};
    bufferInfo.buffer = uniformBuffers[frame.slot].buffer;
    bufferInfo.offset = uniformStride * index;
    bufferInfo.range = sizeof(VkPassUniforms);
    VkWriteDescriptorSet writes[VkShaderCompiler::BINDING_COUNT] {};
    for (uint32_t i = 0; i < VkShaderCompiler::BINDING_COUNT; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        if (i == VkShaderCompiler::BINDING_PASS_UNIFORMS) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = &bufferInfo;
        } else {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
    }
    dev.vkUpdateDescriptorSets(dev.device, VkShaderCompiler::BINDING_COUNT, writes, 0, nullptr);
    descriptorWrites++;

    VkPassUniforms uniforms;
    uniforms.textureSize[0] = static_cast<float>(frameSourceWidth);
    uniforms.textureSize[1] = static_cast<float>(frameSourceHeight);
    uniforms.outputSize[0] = static_cast<float>(cropPass.target.width);
    uniforms.outputSize[1] = static_cast<float>(cropPass.target.height);
    uniforms.previousPassSize[0] = static_cast<float>(frameSourceWidth);
    uniforms.previousPassSize[1] = static_cast<float>(frameSourceHeight);
    uniforms.screenDensity = 1.0F;
    uniforms.frameCount = static_cast<float>(frame.frameCount % 100000U);
    std::memcpy(uniformBuffers[frame.slot].mapped + uniformStride * index, &uniforms, sizeof(uniforms));

    float pushConstants[PUSH_CONSTANT_FLOATS];
    pushConstants[0] = 1.0F;
    pushConstants[1] = 0.0F;
    pushConstants[2] = 0.0F;
    pushConstants[3] = 1.0F;
    std::copy(params.framebufferPositions.begin(), params.framebufferPositions.end(), pushConstants + 4);
    std::copy(params.texCoords.begin(), params.texCoords.end(), pushConstants + 16);

    VkRenderPassBeginInfo passInfo {};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = offscreenRenderPassUnorm;
    passInfo.framebuffer = cropPass.target.framebuffer;
    passInfo.renderArea.extent = { cropPass.target.width, cropPass.target.height };
    dev.vkCmdBeginRenderPass(commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport {};
    viewport.width = static_cast<float>(cropPass.target.width);
    viewport.height = static_cast<float>(cropPass.target.height);
    viewport.maxDepth = 1.0f;
    VkRect2D scissor {};
    scissor.extent = { cropPass.target.width, cropPass.target.height };
    dev.vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, cropPass.pipeline);
    dev.vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    dev.vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
    dev.vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &set, 0, nullptr);
    dev.vkCmdPushConstants(
        commandBuffer,
        pipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT,
        0,
        sizeof(pushConstants),
        pushConstants
    );
    dev.vkCmdDraw(commandBuffer, 6, 1, 0, 0);
    dev.vkCmdEndRenderPass(commandBuffer);
}

void VkFilterChain::recordHistory(VkCommandBuffer commandBuffer, const Frame& frame) {
    framePrevView = frame.sourceView;
    framePrevLayout = frame.sourceLayout;
    if (!frame.newFrame) {
        if (historyFrames > 1) {
            framePrevView = history[1 - historyLatest].view;
            framePrevLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        return;
    }
    uint32_t write = historyLatest;
    if (historyFrames > 0) {
        framePrevView = history[historyLatest].view;
        framePrevLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        write = 1 - historyLatest;
    }

    const VkDeviceFns& dev = context.device();
    const VkVideoFrameParams& params = *frame.params;
    const Target& target = history[write];
    VkDescriptorSet set = descriptorSets[frame.slot * SETS_PER_SLOT + HISTORY_SET];

    VkDescriptorImageInfo source {};
    source.sampler = nearestSampler;
    source.imageView = frame.sourceView;
    source.imageLayout = frame.sourceLayout;
    VkDescriptorImageInfo images[4] = { source, source, source, source };
    VkDescriptorBufferInfo bufferInfo {};
    bufferInfo.buffer = uniformBuffers[frame.slot].buffer;
    bufferInfo.offset = uniformStride * HISTORY_SET;
    bufferInfo.range = sizeof(VkPassUniforms);
    VkWriteDescriptorSet writes[VkShaderCompiler::BINDING_COUNT] {};
    for (uint32_t i = 0; i < VkShaderCompiler::BINDING_COUNT; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        if (i == VkShaderCompiler::BINDING_PASS_UNIFORMS) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = &bufferInfo;
        } else {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
    }
    dev.vkUpdateDescriptorSets(dev.device, VkShaderCompiler::BINDING_COUNT, writes, 0, nullptr);
    descriptorWrites++;

    VkPassUniforms uniforms;
    uniforms.textureSize[0] = static_cast<float>(frameSourceWidth);
    uniforms.textureSize[1] = static_cast<float>(frameSourceHeight);
    uniforms.outputSize[0] = static_cast<float>(target.width);
    uniforms.outputSize[1] = static_cast<float>(target.height);
    uniforms.previousPassSize[0] = static_cast<float>(frameSourceWidth);
    uniforms.previousPassSize[1] = static_cast<float>(frameSourceHeight);
    uniforms.screenDensity = 1.0F;
    uniforms.frameCount = static_cast<float>(frame.frameCount % 100000U);
    std::memcpy(uniformBuffers[frame.slot].mapped + uniformStride * HISTORY_SET, &uniforms, sizeof(uniforms));

    float pushConstants[PUSH_CONSTANT_FLOATS];
    pushConstants[0] = 1.0F;
    pushConstants[1] = 0.0F;
    pushConstants[2] = 0.0F;
    pushConstants[3] = 1.0F;
    std::copy(params.framebufferPositions.begin(), params.framebufferPositions.end(), pushConstants + 4);
    std::copy(params.fullTexCoords.begin(), params.fullTexCoords.end(), pushConstants + 16);

    VkRenderPassBeginInfo passInfo {};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = offscreenRenderPassUnorm;
    passInfo.framebuffer = target.framebuffer;
    passInfo.renderArea.extent = { target.width, target.height };
    dev.vkCmdBeginRenderPass(commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport {};
    viewport.width = static_cast<float>(target.width);
    viewport.height = static_cast<float>(target.height);
    viewport.maxDepth = 1.0f;
    VkRect2D scissor {};
    scissor.extent = { target.width, target.height };
    dev.vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, historyPass.pipeline);
    dev.vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    dev.vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
    dev.vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &set, 0, nullptr);
    dev.vkCmdPushConstants(
        commandBuffer,
        pipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT,
        0,
        sizeof(pushConstants),
        pushConstants
    );
    dev.vkCmdDraw(commandBuffer, 6, 1, 0, 0);
    dev.vkCmdEndRenderPass(commandBuffer);

    historyLatest = write;
    historyFrames = std::min(historyFrames + 1, 2U);
}

void VkFilterChain::recordOffscreen(VkCommandBuffer commandBuffer, const Frame& frame) {
    const VkDeviceFns& dev = context.device();
    framePrevView = VK_NULL_HANDLE;
    framePrevLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (usesPrevFrame) {
        recordHistory(commandBuffer, frame);
    }
    if (frameCropPrepass) {
        recordCropPrepass(commandBuffer, frame);
    }
    for (uint32_t i = 0; i + 1 < passes.size(); i++) {
        const Target& target = passes[i].target;
        VkRenderPassBeginInfo passInfo {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        passInfo.renderPass = target.format == VK_FORMAT_R16G16B16A16_SFLOAT
            ? offscreenRenderPassFloat
            : offscreenRenderPassUnorm;
        passInfo.framebuffer = target.framebuffer;
        passInfo.renderArea.extent = { target.width, target.height };
        dev.vkCmdBeginRenderPass(commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
        recordPass(commandBuffer, frame, i, false);
        dev.vkCmdEndRenderPass(commandBuffer);
    }
}

void VkFilterChain::recordFinal(VkCommandBuffer commandBuffer, const Frame& frame) {
    recordPass(commandBuffer, frame, static_cast<uint32_t>(passes.size() - 1), true);
}

}
