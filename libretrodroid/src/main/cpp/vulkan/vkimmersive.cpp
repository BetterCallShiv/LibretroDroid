#include "vkimmersive.h"
#include "vkloader.h"
#include "vkshadercompiler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <sstream>

namespace libretrodroid {

namespace {

const char* const PUSH_BLOCK =
    "layout(push_constant, std430) uniform LrdImmersivePush {\n"
    "    vec4 transform;\n"
    "    vec2 positions[6];\n"
    "    vec4 params;\n"
    "} pc;\n";

std::string vertexSource() {
    return std::string("#version 450\n") + PUSH_BLOCK +
        "layout(location = 0) out mediump vec2 vTexCoord;\n"
        "const vec2 lrdTexCoords[6] = vec2[6](\n"
        "    vec2(0.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 0.0),\n"
        "    vec2(1.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 1.0)\n"
        ");\n"
        "void main() {\n"
        "    vec2 position = pc.positions[gl_VertexIndex];\n"
        "    gl_Position = vec4(\n"
        "        pc.transform.x * position.x + pc.transform.y * position.y,\n"
        "        pc.transform.z * position.x + pc.transform.w * position.y,\n"
        "        0.0,\n"
        "        1.0\n"
        "    );\n"
        "    vTexCoord = lrdTexCoords[gl_VertexIndex];\n"
        "}\n";
}

std::string blendFragmentSource() {
    return std::string("#version 450\n") +
        "precision mediump float;\n" + PUSH_BLOCK +
        "layout(location = 0) in mediump vec2 vTexCoord;\n"
        "layout(set = 0, binding = 0) uniform lowp sampler2D currentFrame;\n"
        "layout(set = 0, binding = 1) uniform lowp sampler2D previousFrame;\n"
        "layout(location = 0) out vec4 lrdFragColor;\n"
        "void main() {\n"
        "    mediump float blendFactor = pc.params.x;\n"
        "    lowp float margin = -0.125;\n"
        "    mediump vec2 adjustedCoord = vTexCoord * (1.0 - 2.0 * margin) + margin;\n"
        "    lowp vec4 currentColor = texture(currentFrame, adjustedCoord);\n"
        "    lowp vec4 prevColor = texture(previousFrame, vTexCoord);\n"
        "    lrdFragColor = mix(prevColor, currentColor, blendFactor);\n"
        "}\n";
}

std::string displayFragmentSource() {
    return std::string("#version 450\n") +
        "precision mediump float;\n" + PUSH_BLOCK +
        "layout(location = 0) in mediump vec2 vTexCoord;\n"
        "layout(set = 0, binding = 0) uniform lowp sampler2D lrdTexture;\n"
        "layout(location = 0) out vec4 lrdFragColor;\n"
        "void main() {\n"
        "    mediump vec4 foregroundBounds = pc.params;\n"
        "    mediump vec2 normalizedCoords = (vTexCoord - foregroundBounds.xy) / abs(foregroundBounds.zw - foregroundBounds.xy);\n"
        "    lowp vec2 speed = abs(foregroundBounds.zw - foregroundBounds.xy);\n"
        "    mediump vec2 adjustedCoords = vec2(0.0);\n"
        "    adjustedCoords -= speed * normalizedCoords;\n"
        "    adjustedCoords += (1.0 + speed) * step(vec2(0.0), normalizedCoords) * normalizedCoords;\n"
        "    adjustedCoords -= (1.0 - speed) * step(vec2(1.0), normalizedCoords) * (normalizedCoords - 1.0);\n"
        "    lrdFragColor = texture(lrdTexture, adjustedCoords);\n"
        "}\n";
}

std::vector<float> smoothingWeights(int size, float brightness) {
    std::vector<float> kernel(size);
    float sigma = size / 3.0f;
    float sum = 0.0f;
    int halfSize = size / 2;
    for (int i = 0; i < size; i++) {
        int x = i - halfSize;
        kernel[i] = exp(-(x * x) / (2 * sigma * sigma));
        sum += kernel[i];
    }
    for (int i = 0; i < size; i++) {
        kernel[i] = (kernel[i] / sum) * brightness;
    }
    return kernel;
}

}

VkImmersiveMode::VkImmersiveMode(VulkanContext& context) : context(context) {
}

VkImmersiveMode::~VkImmersiveMode() {
    destroy();
}

std::string VkImmersiveMode::blurFragmentSource() const {
    std::vector<float> kernel = smoothingWeights(blurMaskSize, sqrt(blurBrightness));
    int halfMask = blurMaskSize / 2;
    std::ostringstream result;
    result << "#version 450\n"
           << "precision mediump float;\n"
           << PUSH_BLOCK
           << "layout(location = 0) in mediump vec2 vTexCoord;\n"
           << "layout(set = 0, binding = 0) uniform lowp sampler2D lrdTexture;\n"
           << "layout(location = 0) out vec4 lrdFragColor;\n"
           << "void main() {\n"
           << "    mediump vec2 direction = pc.params.xy;\n"
           << "    lowp vec4 result = vec4(0.0);\n"
           << "    lowp float kernel[" << blurMaskSize << "];\n";
    for (int i = 0; i < blurMaskSize; i++) {
        result << "    kernel[" << i << "] = " << kernel[i] << ";\n";
    }
    result << "    for (int i = -" << halfMask << "; i <= " << halfMask << "; i++) {\n"
           << "        lowp vec2 offset = vec2(float(i)) * direction;\n"
           << "        result += texture(lrdTexture, vTexCoord + offset) * kernel[i + " << halfMask << "];\n"
           << "    }\n"
           << "    lrdFragColor = result;\n"
           << "}\n";
    return result.str();
}

bool VkImmersiveMode::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wantedFlags, uint32_t& out) const {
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

void VkImmersiveMode::waitIdle() {
    if (!context.isDeviceAlive()) {
        return;
    }
    std::lock_guard<std::mutex> lock(context.queueMutex());
    VkResult result = context.device().vkQueueWaitIdle(context.queue());
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkQueueWaitIdle failed: %d", result);
    }
}

bool VkImmersiveMode::createRenderPass() {
    const VkDeviceFns& dev = context.device();

    VkAttachmentDescription attachment {};
    attachment.format = VK_FORMAT_R8G8B8A8_UNORM;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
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

    VkResult result = dev.vkCreateRenderPass(dev.device, &createInfo, nullptr, &offscreenRenderPass);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateRenderPass failed: %d", result);
        offscreenRenderPass = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkImmersiveMode::createTarget(Target& target) {
    const VkDeviceFns& dev = context.device();
    uint32_t width = static_cast<uint32_t>(downscaledWidth);
    uint32_t height = static_cast<uint32_t>(downscaledHeight);

    VkImageCreateInfo imageInfo {};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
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
        VKLOGE("vkimmersive: vkCreateImage %ux%u failed: %d", width, height, result);
        target.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements {};
    dev.vkGetImageMemoryRequirements(dev.device, target.image, &requirements);
    uint32_t typeIndex = 0;
    if (!findMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, typeIndex) &&
        !findMemoryType(requirements.memoryTypeBits, 0, typeIndex)) {
        VKLOGE("vkimmersive: no memory type for a %ux%u image", width, height);
        return false;
    }
    VkMemoryAllocateInfo allocateInfo {};
    allocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocateInfo.allocationSize = requirements.size;
    allocateInfo.memoryTypeIndex = typeIndex;
    result = dev.vkAllocateMemory(dev.device, &allocateInfo, nullptr, &target.memory);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkAllocateMemory failed: %d", result);
        target.memory = VK_NULL_HANDLE;
        return false;
    }
    result = dev.vkBindImageMemory(dev.device, target.image, target.memory, 0);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkBindImageMemory failed: %d", result);
        return false;
    }

    VkImageViewCreateInfo viewInfo {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = target.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    result = dev.vkCreateImageView(dev.device, &viewInfo, nullptr, &target.view);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateImageView failed: %d", result);
        target.view = VK_NULL_HANDLE;
        return false;
    }

    VkFramebufferCreateInfo framebufferInfo {};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = offscreenRenderPass;
    framebufferInfo.attachmentCount = 1;
    framebufferInfo.pAttachments = &target.view;
    framebufferInfo.width = width;
    framebufferInfo.height = height;
    framebufferInfo.layers = 1;
    result = dev.vkCreateFramebuffer(dev.device, &framebufferInfo, nullptr, &target.framebuffer);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateFramebuffer failed: %d", result);
        target.framebuffer = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void VkImmersiveMode::destroyTarget(Target& target) {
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

bool VkImmersiveMode::createModule(const std::vector<uint32_t>& code, VkShaderModule& out) {
    const VkDeviceFns& dev = context.device();
    VkShaderModuleCreateInfo moduleInfo {};
    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    moduleInfo.codeSize = code.size() * sizeof(uint32_t);
    moduleInfo.pCode = code.data();
    VkResult result = dev.vkCreateShaderModule(dev.device, &moduleInfo, nullptr, &out);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateShaderModule failed: %d", result);
        out = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkImmersiveMode::createPipeline(VkShaderModule fragment, VkRenderPass renderPass, VkPipeline& out) {
    const VkDeviceFns& dev = context.device();

    VkPipelineShaderStageCreateInfo stages[2] {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertexModule;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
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

    VkResult result = dev.vkCreateGraphicsPipelines(dev.device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &out);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateGraphicsPipelines failed: %d", result);
        out = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkImmersiveMode::build(const ImmersiveMode::Config& config, uint32_t frameSlots) {
    auto start = std::chrono::steady_clock::now();
    const VkDeviceFns& dev = context.device();
    slots = frameSlots;
    downscaledWidth = std::max(1, config.downscaledWidth);
    downscaledHeight = std::max(1, config.downscaledHeight);
    blurMaskSize = config.blurMaskSize;
    blurBrightness = config.blurBrightness;
    blurSkipUpdate = config.blurSkipUpdate > 0 ? config.blurSkipUpdate : 1;
    blendFactor = config.blendFactor;
    if (blurMaskSize <= 0 || blurMaskSize % 2 == 0) {
        VKLOGE("vkimmersive: blur mask size %d must be odd", blurMaskSize);
        return false;
    }

    if (!createRenderPass()) {
        return false;
    }

    VkDescriptorSetLayoutBinding bindings[2] {};
    for (uint32_t i = 0; i < 2; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorCount = 1;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo {};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 2;
    layoutInfo.pBindings = bindings;
    VkResult result = dev.vkCreateDescriptorSetLayout(dev.device, &layoutInfo, nullptr, &setLayout);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateDescriptorSetLayout failed: %d", result);
        setLayout = VK_NULL_HANDLE;
        return false;
    }

    VkPushConstantRange pushRange {};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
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
        VKLOGE("vkimmersive: vkCreatePipelineLayout failed: %d", result);
        pipelineLayout = VK_NULL_HANDLE;
        return false;
    }

    uint32_t setCount = slots * SETS_PER_SLOT;
    VkDescriptorPoolSize poolSize {};
    poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = setCount * 2;
    VkDescriptorPoolCreateInfo poolInfo {};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = setCount;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    result = dev.vkCreateDescriptorPool(dev.device, &poolInfo, nullptr, &descriptorPool);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateDescriptorPool failed: %d", result);
        descriptorPool = VK_NULL_HANDLE;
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
        VKLOGE("vkimmersive: vkAllocateDescriptorSets failed: %d", result);
        descriptorSets.clear();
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
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &linearSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateSampler (linear) failed: %d", result);
        linearSampler = VK_NULL_HANDLE;
        return false;
    }
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &nearestSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateSampler (nearest) failed: %d", result);
        nearestSampler = VK_NULL_HANDLE;
        return false;
    }
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    result = dev.vkCreateSampler(dev.device, &samplerInfo, nullptr, &mirrorSampler);
    if (result != VK_SUCCESS) {
        VKLOGE("vkimmersive: vkCreateSampler (mirror) failed: %d", result);
        mirrorSampler = VK_NULL_HANDLE;
        return false;
    }

    std::string vertex = vertexSource();
    VkPassSpirv blendSpirv;
    VkPassSpirv blurSpirv;
    VkPassSpirv displaySpirv;
    std::string error;
    if (!VkShaderCompiler::compileVulkanGlsl(vertex, blendFragmentSource(), blendSpirv, error) ||
        !VkShaderCompiler::compileVulkanGlsl(vertex, blurFragmentSource(), blurSpirv, error) ||
        !VkShaderCompiler::compileVulkanGlsl(vertex, displayFragmentSource(), displaySpirv, error)) {
        VKLOGE("vkimmersive: shaders do not compile: %s", error.c_str());
        return false;
    }
    if (!createModule(blendSpirv.vertex, vertexModule) ||
        !createModule(blendSpirv.fragment, blendModule) ||
        !createModule(blurSpirv.fragment, blurModule) ||
        !createModule(displaySpirv.fragment, displayModule)) {
        return false;
    }
    if (!createPipeline(blendModule, offscreenRenderPass, blendPipeline) ||
        !createPipeline(blurModule, offscreenRenderPass, blurPipeline)) {
        return false;
    }

    for (Target& target : targets) {
        if (!createTarget(target)) {
            return false;
        }
    }
    targetsCleared = false;
    blendWriteIndex = 0;
    blendCurrent = 0;

    built = true;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    VKLOGI(
        "vkimmersive: ready in %.1f ms, %dx%d, mask %d, brightness %.2f, skip %d, blend %.2f",
        ms,
        downscaledWidth,
        downscaledHeight,
        blurMaskSize,
        blurBrightness,
        blurSkipUpdate,
        blendFactor
    );
    return true;
}

void VkImmersiveMode::destroy() {
    if (context.isDeviceAlive()) {
        const VkDeviceFns& dev = context.device();
        for (Target& target : targets) {
            destroyTarget(target);
        }
        VkPipeline pipelines[] = { blendPipeline, blurPipeline, displayPipeline };
        for (VkPipeline pipeline : pipelines) {
            if (pipeline != VK_NULL_HANDLE) {
                dev.vkDestroyPipeline(dev.device, pipeline, nullptr);
            }
        }
        VkShaderModule modules[] = { vertexModule, blendModule, blurModule, displayModule };
        for (VkShaderModule module : modules) {
            if (module != VK_NULL_HANDLE) {
                dev.vkDestroyShaderModule(dev.device, module, nullptr);
            }
        }
        VkSampler samplers[] = { linearSampler, nearestSampler, mirrorSampler };
        for (VkSampler sampler : samplers) {
            if (sampler != VK_NULL_HANDLE) {
                dev.vkDestroySampler(dev.device, sampler, nullptr);
            }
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
        if (offscreenRenderPass != VK_NULL_HANDLE) {
            dev.vkDestroyRenderPass(dev.device, offscreenRenderPass, nullptr);
        }
    }
    targets = {};
    blendPipeline = VK_NULL_HANDLE;
    blurPipeline = VK_NULL_HANDLE;
    displayPipeline = VK_NULL_HANDLE;
    vertexModule = VK_NULL_HANDLE;
    blendModule = VK_NULL_HANDLE;
    blurModule = VK_NULL_HANDLE;
    displayModule = VK_NULL_HANDLE;
    linearSampler = VK_NULL_HANDLE;
    nearestSampler = VK_NULL_HANDLE;
    mirrorSampler = VK_NULL_HANDLE;
    descriptorPool = VK_NULL_HANDLE;
    descriptorSets.clear();
    pipelineLayout = VK_NULL_HANDLE;
    setLayout = VK_NULL_HANDLE;
    offscreenRenderPass = VK_NULL_HANDLE;
    finalPass = VK_NULL_HANDLE;
    finalPassGeneration = 0;
    targetsCleared = false;
    blendWriteIndex = 0;
    blendCurrent = 0;
    built = false;
    buildFailed = false;
}

bool VkImmersiveMode::prepare(
    const VkVideoFrameParams& params,
    uint32_t frameSlots,
    VkRenderPass finalRenderPass,
    uint64_t finalRenderPassGeneration
) {
    if (!params.immersiveMode || finalRenderPass == VK_NULL_HANDLE || frameSlots == 0 ||
        buildFailed || !context.isDeviceAlive()) {
        return false;
    }
    if (!built && !build(params.immersiveConfig, frameSlots)) {
        VKLOGW("vkimmersive: could not be set up, the background stays black");
        destroy();
        buildFailed = true;
        return false;
    }
    if (finalPass != finalRenderPass || finalPassGeneration != finalRenderPassGeneration) {
        if (displayPipeline != VK_NULL_HANDLE) {
            waitIdle();
            context.device().vkDestroyPipeline(context.device().device, displayPipeline, nullptr);
            displayPipeline = VK_NULL_HANDLE;
        }
        if (!createPipeline(displayModule, finalRenderPass, displayPipeline)) {
            VKLOGW("vkimmersive: background pipeline could not be created, the background stays black");
            waitIdle();
            destroy();
            buildFailed = true;
            return false;
        }
        finalPass = finalRenderPass;
        finalPassGeneration = finalRenderPassGeneration;
    }
    return true;
}

void VkImmersiveMode::writeSet(
    VkDescriptorSet set,
    VkImageView view,
    VkImageLayout layout,
    VkSampler sampler,
    VkImageView secondView,
    VkSampler secondSampler
) {
    const VkDeviceFns& dev = context.device();
    VkDescriptorImageInfo images[2] {};
    images[0].sampler = sampler;
    images[0].imageView = view;
    images[0].imageLayout = layout;
    images[1].sampler = secondSampler;
    images[1].imageView = secondView;
    images[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (secondView == view) {
        images[1].imageLayout = layout;
    }
    VkWriteDescriptorSet writes[2] {};
    for (uint32_t i = 0; i < 2; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &images[i];
    }
    dev.vkUpdateDescriptorSets(dev.device, 2, writes, 0, nullptr);
    descriptorWrites++;
}

void VkImmersiveMode::draw(
    VkCommandBuffer commandBuffer,
    VkPipeline pipeline,
    VkDescriptorSet set,
    const float* transform,
    const std::array<float, 12>& positions,
    const float* fragmentParams,
    VkExtent2D extent
) {
    const VkDeviceFns& dev = context.device();
    float pushConstants[PUSH_CONSTANT_FLOATS];
    std::copy(transform, transform + 4, pushConstants);
    std::copy(positions.begin(), positions.end(), pushConstants + 4);
    std::copy(fragmentParams, fragmentParams + 4, pushConstants + 16);

    VkViewport viewport {};
    viewport.width = static_cast<float>(extent.width);
    viewport.height = static_cast<float>(extent.height);
    viewport.maxDepth = 1.0f;
    VkRect2D scissor {};
    scissor.extent = extent;

    dev.vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    dev.vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    dev.vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
    dev.vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0, 1, &set, 0, nullptr);
    dev.vkCmdPushConstants(
        commandBuffer,
        pipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0,
        sizeof(pushConstants),
        pushConstants
    );
    dev.vkCmdDraw(commandBuffer, 6, 1, 0, 0);
}

void VkImmersiveMode::drawOffscreen(
    VkCommandBuffer commandBuffer,
    uint32_t targetIndex,
    VkPipeline pipeline,
    VkDescriptorSet set,
    const std::array<float, 12>& positions,
    const float* fragmentParams
) {
    const VkDeviceFns& dev = context.device();
    VkExtent2D extent { static_cast<uint32_t>(downscaledWidth), static_cast<uint32_t>(downscaledHeight) };
    VkClearValue clearValue {};
    clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkRenderPassBeginInfo passInfo {};
    passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    passInfo.renderPass = offscreenRenderPass;
    passInfo.framebuffer = targets[targetIndex].framebuffer;
    passInfo.renderArea.extent = extent;
    passInfo.clearValueCount = 1;
    passInfo.pClearValues = &clearValue;
    dev.vkCmdBeginRenderPass(commandBuffer, &passInfo, VK_SUBPASS_CONTENTS_INLINE);
    if (pipeline != VK_NULL_HANDLE) {
        static const float identity[4] = { 1.0F, 0.0F, 0.0F, 1.0F };
        draw(commandBuffer, pipeline, set, identity, positions, fragmentParams, extent);
    }
    dev.vkCmdEndRenderPass(commandBuffer);
}

void VkImmersiveMode::recordOffscreen(
    VkCommandBuffer commandBuffer,
    uint32_t slot,
    VkImageView sourceView,
    VkImageLayout sourceLayout,
    bool sourceLinear,
    const VkVideoFrameParams& params
) {
    if (!built || slot >= slots) {
        return;
    }
    const float none[4] = { 0.0F, 0.0F, 0.0F, 0.0F };
    if (!targetsCleared) {
        drawOffscreen(commandBuffer, static_cast<uint32_t>((blendWriteIndex + 1) % 2), VK_NULL_HANDLE, VK_NULL_HANDLE, params.framebufferPositions, none);
        targetsCleared = true;
    }

    if (blendCurrent == 0) {
        int readIndex = (blendWriteIndex + 1) % 2;
        VkDescriptorSet blendSet = descriptorSets[slot * SETS_PER_SLOT];
        VkDescriptorSet horizontalSet = descriptorSets[slot * SETS_PER_SLOT + 1];
        VkDescriptorSet verticalSet = descriptorSets[slot * SETS_PER_SLOT + 2];

        writeSet(
            blendSet,
            sourceView,
            sourceLayout,
            sourceLinear ? linearSampler : nearestSampler,
            targets[readIndex].view,
            linearSampler
        );
        const float blendParams[4] = { blendFactor, 0.0F, 0.0F, 0.0F };
        drawOffscreen(commandBuffer, static_cast<uint32_t>(blendWriteIndex), blendPipeline, blendSet, params.framebufferPositions, blendParams);

        writeSet(
            horizontalSet,
            targets[blendWriteIndex].view,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            linearSampler,
            targets[blendWriteIndex].view,
            linearSampler
        );
        const float horizontalParams[4] = { 1.0F / static_cast<float>(downscaledWidth), 0.0F, 0.0F, 0.0F };
        drawOffscreen(commandBuffer, 2, blurPipeline, horizontalSet, params.framebufferPositions, horizontalParams);

        writeSet(
            verticalSet,
            targets[2].view,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            linearSampler,
            targets[2].view,
            linearSampler
        );
        const float verticalParams[4] = { 0.0F, 1.0F / static_cast<float>(downscaledHeight), 0.0F, 0.0F };
        drawOffscreen(commandBuffer, 3, blurPipeline, verticalSet, params.framebufferPositions, verticalParams);

        blendWriteIndex = readIndex;
    }
    blendCurrent = (blendCurrent + 1) % blurSkipUpdate;
}

void VkImmersiveMode::recordBackground(
    VkCommandBuffer commandBuffer,
    uint32_t slot,
    const float* finalTransform,
    const VkVideoFrameParams& params,
    VkExtent2D extent
) {
    if (!built || displayPipeline == VK_NULL_HANDLE || slot >= slots || !targetsCleared) {
        return;
    }
    VkDescriptorSet displaySet = descriptorSets[slot * SETS_PER_SLOT + 3];
    writeSet(
        displaySet,
        targets[3].view,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        mirrorSampler,
        targets[3].view,
        mirrorSampler
    );
    draw(
        commandBuffer,
        displayPipeline,
        displaySet,
        finalTransform,
        params.backgroundPositions,
        params.foregroundBounds.data(),
        extent
    );
}

}
