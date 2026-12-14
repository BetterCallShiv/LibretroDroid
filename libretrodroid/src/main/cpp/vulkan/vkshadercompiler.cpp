#include "vkshadercompiler.h"
#include "vkloader.h"

#include <glslang/Public/ShaderLang.h>
#include <glslang/Include/ResourceLimits.h>
#include <SPIRV/GlslangToSpv.h>

#include <chrono>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>

namespace libretrodroid {

namespace {

const char* const PRECISION_PATTERN = "(?:(?:lowp|mediump|highp|HIGHP)\\s+)?";

const TBuiltInResource& builtInResources() {
    static const TBuiltInResource resources = [] {
        TBuiltInResource r {};
        r.maxLights = 32;
        r.maxClipPlanes = 6;
        r.maxTextureUnits = 32;
        r.maxTextureCoords = 32;
        r.maxVertexAttribs = 64;
        r.maxVertexUniformComponents = 4096;
        r.maxVaryingFloats = 64;
        r.maxVertexTextureImageUnits = 32;
        r.maxCombinedTextureImageUnits = 80;
        r.maxTextureImageUnits = 32;
        r.maxFragmentUniformComponents = 4096;
        r.maxDrawBuffers = 8;
        r.maxVertexUniformVectors = 128;
        r.maxVaryingVectors = 16;
        r.maxFragmentUniformVectors = 128;
        r.maxVertexOutputVectors = 16;
        r.maxFragmentInputVectors = 15;
        r.minProgramTexelOffset = -8;
        r.maxProgramTexelOffset = 7;
        r.maxClipDistances = 8;
        r.maxVaryingComponents = 60;
        r.maxVertexOutputComponents = 64;
        r.maxFragmentInputComponents = 128;
        r.maxImageUnits = 8;
        r.maxCombinedImageUnitsAndFragmentOutputs = 8;
        r.maxCombinedShaderOutputResources = 8;
        r.maxViewports = 16;
        r.maxCullDistances = 8;
        r.maxCombinedClipAndCullDistances = 8;
        r.maxSamples = 4;
        r.maxDualSourceDrawBuffersEXT = 1;
        r.limits.nonInductiveForLoops = true;
        r.limits.whileLoops = true;
        r.limits.doWhileLoops = true;
        r.limits.generalUniformIndexing = true;
        r.limits.generalAttributeMatrixVectorIndexing = true;
        r.limits.generalVaryingIndexing = true;
        r.limits.generalSamplerIndexing = true;
        r.limits.generalVariableIndexing = true;
        r.limits.generalConstantMatrixVectorIndexing = true;
        return r;
    }();
    return resources;
}

void ensureInitialized() {
    static std::once_flag flag;
    std::call_once(flag, [] { glslang::InitializeProcess(); });
}

std::string versionPreamble() {
    return "#version 450\n"
           "#define texture2D texture\n";
}

std::string uniformBlock() {
    return "layout(set = 0, binding = " + std::to_string(VkShaderCompiler::BINDING_PASS_UNIFORMS) +
           ", std140) uniform LrdPassUniforms {\n"
           "    highp vec2 textureSize;\n"
           "    highp vec2 outputSize;\n"
           "    highp vec2 previousPassSize;\n"
           "    highp float screenDensity;\n"
           "    highp float frameCount;\n"
           "};\n";
}

std::string pushConstantBlock() {
    return "layout(push_constant, std430) uniform LrdPushConstants {\n"
           "    vec4 transform;\n"
           "    vec2 positions[6];\n"
           "    vec2 texCoords[6];\n"
           "} lrdPc;\n";
}

size_t countMatches(const std::string& text, const std::regex& pattern) {
    return static_cast<size_t>(std::distance(
        std::sregex_iterator(text.begin(), text.end(), pattern),
        std::sregex_iterator()
    ));
}

std::regex varyingPattern() {
    return std::regex(
        std::string("\\bvarying\\s+(") + PRECISION_PATTERN + ")(float|vec2|vec3|vec4)\\s+(\\w+)\\s*;"
    );
}

bool collectVaryings(const std::string& text, std::map<std::string, uint32_t>& locations, std::string& error) {
    std::regex pattern = varyingPattern();
    size_t found = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), pattern); it != std::sregex_iterator(); ++it) {
        found++;
        std::string name = (*it)[3].str();
        if (locations.find(name) == locations.end()) {
            uint32_t next = static_cast<uint32_t>(locations.size());
            locations[name] = next;
        }
    }
    if (found != countMatches(text, std::regex("\\bvarying\\b"))) {
        error = "unsupported varying declaration";
        return false;
    }
    return true;
}

std::string rewriteVaryings(
    const std::string& text,
    const std::map<std::string, uint32_t>& locations,
    const char* direction
) {
    std::regex pattern = varyingPattern();
    std::string result;
    auto last = text.cbegin();
    for (auto it = std::sregex_iterator(text.begin(), text.end(), pattern); it != std::sregex_iterator(); ++it) {
        const std::smatch& match = *it;
        result.append(last, match[0].first);
        result += "layout(location = " + std::to_string(locations.at(match[3].str())) + ") " + direction + " " +
                  match[1].str() + match[2].str() + " " + match[3].str() + ";";
        last = match[0].second;
    }
    result.append(last, text.cend());
    return result;
}

bool rewriteUniforms(const std::string& text, std::string& out, std::string& error) {
    std::string stripped = std::regex_replace(
        text,
        std::regex(
            std::string("\\buniform\\s+") + PRECISION_PATTERN +
            "(?:float|vec2)\\s+(?:textureSize|outputSize|previousPassSize|screenDensity|frameCount)\\s*;"
        ),
        ""
    );

    static const std::map<std::string, uint32_t> samplerBindings = {
        { "lrdSource", VkShaderCompiler::BINDING_SOURCE },
        { "previousPass", VkShaderCompiler::BINDING_PREVIOUS_PASS },
        { "passPrev2", VkShaderCompiler::BINDING_PASS_PREV2 },
        { "prevFrame", VkShaderCompiler::BINDING_PREV_FRAME },
    };
    std::regex samplerPattern("\\buniform\\s+((?:(?:lowp|mediump|highp)\\s+)?)sampler2D\\s+(\\w+)\\s*;");
    std::string result;
    auto last = stripped.cbegin();
    for (auto it = std::sregex_iterator(stripped.begin(), stripped.end(), samplerPattern);
         it != std::sregex_iterator();
         ++it) {
        const std::smatch& match = *it;
        auto binding = samplerBindings.find(match[2].str());
        if (binding == samplerBindings.end()) {
            error = "unsupported sampler " + match[2].str();
            return false;
        }
        result.append(last, match[0].first);
        result += "layout(set = 0, binding = " + std::to_string(binding->second) + ") uniform " +
                  match[1].str() + "sampler2D " + match[2].str() + ";";
        last = match[0].second;
    }
    result.append(last, stripped.cend());

    std::regex leftover(std::string("\\buniform\\s+(?!") + PRECISION_PATTERN + "sampler2D\\b)\\w+");
    std::smatch match;
    if (std::regex_search(result, match, leftover)) {
        error = "unsupported uniform: " + match[0].str();
        return false;
    }
    out = result;
    return true;
}

bool translateVertex(
    const std::string& source,
    const std::map<std::string, uint32_t>& locations,
    std::string& out,
    std::string& error
) {
    std::string body;
    if (!rewriteUniforms(source, body, error)) {
        return false;
    }
    body = rewriteVaryings(body, locations, "out");

    std::regex attributePattern(
        std::string("\\battribute\\s+(") + PRECISION_PATTERN + "(?:vec2|vec4)\\s+(vPosition|vCoordinate))\\s*;"
    );
    bool hasPosition = false;
    bool hasCoordinate = false;
    for (auto it = std::sregex_iterator(body.begin(), body.end(), attributePattern); it != std::sregex_iterator(); ++it) {
        if ((*it)[2].str() == "vPosition") {
            hasPosition = true;
        } else {
            hasCoordinate = true;
        }
    }
    body = std::regex_replace(body, attributePattern, "$1;");
    if (countMatches(body, std::regex("\\battribute\\b")) > 0) {
        error = "unsupported attribute declaration";
        return false;
    }

    std::regex mainPattern("\\bvoid\\s+main\\s*\\(\\s*(?:void)?\\s*\\)");
    if (countMatches(body, mainPattern) != 1) {
        error = "vertex shader main not found";
        return false;
    }
    body = std::regex_replace(body, mainPattern, "void lrdMain()");

    std::string wrapper = "void main() {\n";
    if (hasPosition) {
        wrapper += "    vPosition = vec4(lrdPc.positions[gl_VertexIndex], 0.0, 1.0);\n";
    }
    if (hasCoordinate) {
        wrapper += "    vCoordinate = lrdPc.texCoords[gl_VertexIndex];\n";
    }
    wrapper +=
        "    lrdMain();\n"
        "    gl_Position = vec4(\n"
        "        lrdPc.transform.x * gl_Position.x + lrdPc.transform.y * gl_Position.y,\n"
        "        lrdPc.transform.z * gl_Position.x + lrdPc.transform.w * gl_Position.y,\n"
        "        gl_Position.z,\n"
        "        gl_Position.w\n"
        "    );\n"
        "}\n";

    out = versionPreamble() + uniformBlock() + pushConstantBlock() + body + "\n" + wrapper;
    return true;
}

bool translateFragment(
    const std::string& source,
    const std::map<std::string, uint32_t>& locations,
    std::string& out,
    std::string& error
) {
    std::string body;
    if (!rewriteUniforms(source, body, error)) {
        return false;
    }
    body = rewriteVaryings(body, locations, "in");
    if (countMatches(body, std::regex("\\battribute\\b")) > 0) {
        error = "attribute in a fragment shader";
        return false;
    }
    out = versionPreamble() +
          "layout(location = 0) out highp vec4 lrdFragColor;\n"
          "#define gl_FragColor lrdFragColor\n" +
          uniformBlock() + body;
    return true;
}

void logSourceLines(const std::string& source, const std::string& log) {
    std::vector<std::string> lines;
    std::istringstream sourceStream(source);
    std::string line;
    while (std::getline(sourceStream, line)) {
        lines.push_back(line);
    }
    std::istringstream logStream(log);
    std::regex locationPattern("ERROR: \\d+:(\\d+):");
    int logged = 0;
    while (std::getline(logStream, line) && logged < 12) {
        if (line.empty()) {
            continue;
        }
        VKLOGE("vkfilters:   %s", line.c_str());
        logged++;
        std::smatch match;
        if (std::regex_search(line, match, locationPattern)) {
            size_t index = static_cast<size_t>(std::stoul(match[1].str()));
            if (index >= 1 && index <= lines.size()) {
                VKLOGE("vkfilters:     line %zu: %s", index, lines[index - 1].c_str());
            }
        }
    }
}

bool compileStage(EShLanguage stage, const std::string& text, std::vector<uint32_t>& out, std::string& error) {
    ensureInitialized();
    glslang::TShader shader(stage);
    const char* strings[] = { text.c_str() };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
    auto messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(&builtInResources(), 450, false, messages)) {
        error = shader.getInfoLog();
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages)) {
        error = program.getInfoLog();
        return false;
    }
    glslang::SpvOptions options;
    options.generateDebugInfo = false;
    options.disableOptimizer = true;
    options.optimizeSize = false;
    out.clear();
    glslang::GlslangToSpv(*program.getIntermediate(stage), out, &options);
    if (out.empty()) {
        error = "SPIR-V generation produced no code";
        return false;
    }
    return true;
}

}

bool VkShaderCompiler::translate(
    const std::string& vertexGl,
    const std::string& fragmentGl,
    std::string& vertexOut,
    std::string& fragmentOut,
    std::string& error
) {
    std::regex samplerName("\\btexture\\b");
    std::string vertex = std::regex_replace(vertexGl, samplerName, "lrdSource");
    std::string fragment = std::regex_replace(fragmentGl, samplerName, "lrdSource");

    std::map<std::string, uint32_t> locations;
    if (!collectVaryings(vertex, locations, error) || !collectVaryings(fragment, locations, error)) {
        return false;
    }
    return translateVertex(vertex, locations, vertexOut, error) &&
           translateFragment(fragment, locations, fragmentOut, error);
}

bool VkShaderCompiler::compile(const ShaderManager::Pass& pass, VkPassSpirv& out, std::string& error) {
    std::string vertex;
    std::string fragment;
    if (!translate(pass.vertex, pass.fragment, vertex, fragment, error)) {
        error = "translate: " + error;
        return false;
    }
    if (!compileStage(EShLangVertex, vertex, out.vertex, error)) {
        VKLOGE("vkfilters: vertex stage failed");
        logSourceLines(vertex, error);
        error = "vertex: " + error.substr(0, error.find('\n'));
        return false;
    }
    if (!compileStage(EShLangFragment, fragment, out.fragment, error)) {
        VKLOGE("vkfilters: fragment stage failed");
        logSourceLines(fragment, error);
        error = "fragment: " + error.substr(0, error.find('\n'));
        return false;
    }
    return true;
}

bool VkShaderCompiler::compileVulkanGlsl(
    const std::string& vertex,
    const std::string& fragment,
    VkPassSpirv& out,
    std::string& error
) {
    if (!compileStage(EShLangVertex, vertex, out.vertex, error)) {
        VKLOGE("vkfilters: vertex stage failed");
        logSourceLines(vertex, error);
        error = "vertex: " + error.substr(0, error.find('\n'));
        return false;
    }
    if (!compileStage(EShLangFragment, fragment, out.fragment, error)) {
        VKLOGE("vkfilters: fragment stage failed");
        logSourceLines(fragment, error);
        error = "fragment: " + error.substr(0, error.find('\n'));
        return false;
    }
    return true;
}

void VkShaderCompiler::selfTest() {
    struct Case {
        std::string name;
        ShaderManager::Chain chain;
    };
    std::vector<Case> cases;
    int lastType = static_cast<int>(ShaderManager::Type::SHADER_SCALEFX_RAA);
    for (int type = 0; type <= lastType; type++) {
        ShaderManager::Config config { static_cast<ShaderManager::Type>(type), { } };
        cases.push_back({ "type " + std::to_string(type), ShaderManager::getShader(config) });
    }
    ShaderManager::Config mixConfig { ShaderManager::Type::SHADER_SHARP, { { "MIX_FRAMES", "1" } } };
    cases.push_back({ "sharp + mix frames", ShaderManager::getShader(mixConfig) });
    ShaderManager::Config casConfig { ShaderManager::Type::SHADER_SHARP, { { "CAS_SHARPEN", "1" } } };
    cases.push_back({ "sharp + cas", ShaderManager::getShader(casConfig) });
    ShaderManager::Chain cropChain;
    cropChain.passes.push_back(ShaderManager::getPassthroughCropPass());
    cropChain.linearTexture = false;
    cases.push_back({ "crop prepass", cropChain });

    size_t passed = 0;
    size_t failed = 0;
    auto start = std::chrono::steady_clock::now();
    for (const Case& item : cases) {
        for (size_t i = 0; i < item.chain.passes.size(); i++) {
            auto passStart = std::chrono::steady_clock::now();
            VkPassSpirv spirv;
            std::string error;
            bool ok = compile(item.chain.passes[i], spirv, error);
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - passStart).count();
            if (ok) {
                passed++;
                VKLOGI(
                    "vkfilters: %s pass %zu OK, %zu + %zu words, %.1f ms",
                    item.name.c_str(),
                    i,
                    spirv.vertex.size(),
                    spirv.fragment.size(),
                    ms
                );
            } else {
                failed++;
                VKLOGE("vkfilters: %s pass %zu FAILED: %s", item.name.c_str(), i, error.c_str());
            }
        }
    }
    double totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    VKLOGI("vkfilters: self-test %zu passes OK, %zu failed, %.0f ms", passed, failed, totalMs);
}

}
