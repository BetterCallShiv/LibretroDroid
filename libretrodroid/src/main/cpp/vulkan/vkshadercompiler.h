#ifndef LIBRETRODROID_VULKAN_VKSHADERCOMPILER_H
#define LIBRETRODROID_VULKAN_VKSHADERCOMPILER_H

#include "../shadermanager.h"

#include <cstdint>
#include <string>
#include <vector>

namespace libretrodroid {

struct VkPassSpirv {
    std::vector<uint32_t> vertex;
    std::vector<uint32_t> fragment;
};

struct VkPassUniforms {
    float textureSize[2] = { 0.0F, 0.0F };
    float outputSize[2] = { 0.0F, 0.0F };
    float previousPassSize[2] = { 0.0F, 0.0F };
    float screenDensity = 0.0F;
    float frameCount = 0.0F;
};

class VkShaderCompiler {
public:
    static constexpr uint32_t BINDING_SOURCE = 0;
    static constexpr uint32_t BINDING_PREVIOUS_PASS = 1;
    static constexpr uint32_t BINDING_PASS_PREV2 = 2;
    static constexpr uint32_t BINDING_PREV_FRAME = 3;
    static constexpr uint32_t BINDING_PASS_UNIFORMS = 4;
    static constexpr uint32_t BINDING_COUNT = 5;

    static bool translate(
        const std::string& vertexGl,
        const std::string& fragmentGl,
        std::string& vertexOut,
        std::string& fragmentOut,
        std::string& error
    );
    static bool compile(const ShaderManager::Pass& pass, VkPassSpirv& out, std::string& error);
    static bool compileVulkanGlsl(
        const std::string& vertex,
        const std::string& fragment,
        VkPassSpirv& out,
        std::string& error
    );
    static void selfTest();
};

}

#endif
