/*
 *     Copyright (C) 2020  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#define MODULE_NAME_CORE "Libretro Core"

#include <utility>
#include <vector>
#include <string>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <cstdarg>
#include <algorithm>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <unordered_map>

#include "../../libretro-common/include/libretro.h"
#include "log.h"
#include "environment.h"
#include "vfs/vfsinterfacenegotiation.h"
#include "vfs/vfs.h"
#include "microphone/microphoneinterface.h"
#include "sensors/sensorinterface.h"
#include "vulkan/vkloader.h"
#include "vulkan/vkprobe.h"
#include <libretro_vulkan.h>

void Environment::initialize(
    const std::string &requiredSystemDirectory,
    const std::string &requiredSavesDirectory,
    retro_hw_get_current_framebuffer_t required_callback_get_current_framebuffer
) {
    callback_get_current_framebuffer = required_callback_get_current_framebuffer;
    systemDirectory = requiredSystemDirectory;
    savesDirectory = requiredSavesDirectory;
}

void Environment::setHWGLESVersion(unsigned majorVersion, unsigned minorVersion) {
    hwGLESMajorVersion = majorVersion;
    hwGLESMinorVersion = minorVersion;
}

void Environment::setGraphicsApi(GraphicsApi api) {
    graphicsApi = api;
    hwContextType = HwContextType::NONE;
    apiMismatch = false;
    requestedVulkan = false;
    negotiationInterface = nullptr;
    negotiationMaxVersion = 0;
    vulkanHwRenderInterface = nullptr;
    {
        std::lock_guard<std::mutex> lock(vulkanEnvTraceMutex);
        vulkanEnvTrace.clear();
    }
    if (api == GraphicsApi::VULKAN) {
#ifndef NDEBUG
        libretrodroid::VulkanProbeDebugHooks hooks = libretrodroid::VkProbe::debugHooks();
        if (hooks.noNegotiation) {
            negotiationMaxVersion = 0;
        } else if (hooks.negotiationV1) {
            negotiationMaxVersion = 1;
        } else {
            negotiationMaxVersion = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
        }
#else
        negotiationMaxVersion = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
#endif
    }
}

HwContextType Environment::getHwContextType() const {
    if (graphicsApi == GraphicsApi::VULKAN) {
        return hwContextType;
    }
    return useHWAcceleration ? HwContextType::OPENGL : HwContextType::NONE;
}

void Environment::traceVulkanEnv(const char* fmt, ...) {
#ifdef NDEBUG
    if (!::libretrodroid::NativeLog::isDebugEnabled() &&
        !::libretrodroid::NativeLog::isFileLoggingEnabled()) {
        return;
    }
#endif
    char line[256] {};
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (written < 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(vulkanEnvTraceMutex);
    if (vulkanEnvTrace.insert(line).second) {
        VKLOGI("env: %s", line);
    }
}

bool Environment::environment_handle_set_hw_render_vulkan_mode(struct retro_hw_render_callback* hw_render_callback) {
    if (hw_render_callback == nullptr) {
        traceVulkanEnv("SET_HW_RENDER null -> false");
        return false;
    }
    switch (hw_render_callback->context_type) {
        case RETRO_HW_CONTEXT_NONE:
        case RETRO_HW_CONTEXT_DUMMY:
            hwContextType = HwContextType::NONE;
            useHWAcceleration = false;
            useDepth = false;
            useStencil = false;
            bottomLeftOrigin = false;
            hw_context_destroy = nullptr;
            hw_context_reset = nullptr;
            traceVulkanEnv("SET_HW_RENDER type=%d (no HW) -> true", hw_render_callback->context_type);
            return true;
        case RETRO_HW_CONTEXT_VULKAN:
            hwContextType = HwContextType::VULKAN;
            useHWAcceleration = true;
            requestedVulkan = true;
            useDepth = false;
            useStencil = false;
            bottomLeftOrigin = false;
            hw_context_destroy = hw_render_callback->context_destroy;
            hw_context_reset = hw_render_callback->context_reset;
            traceVulkanEnv(
                "SET_HW_RENDER VULKAN version=%u.%u context_reset=%s context_destroy=%s -> true",
                hw_render_callback->version_major,
                hw_render_callback->version_minor,
                hw_render_callback->context_reset != nullptr ? "yes" : "no",
                hw_render_callback->context_destroy != nullptr ? "yes" : "no"
            );
            return true;
        case RETRO_HW_CONTEXT_OPENGLES2:
        case RETRO_HW_CONTEXT_OPENGLES3:
        case RETRO_HW_CONTEXT_OPENGLES_VERSION:
            apiMismatch = true;
            traceVulkanEnv(
                "SET_HW_RENDER GLES type=%d version=%u.%u -> false (api mismatch)",
                hw_render_callback->context_type,
                hw_render_callback->version_major,
                hw_render_callback->version_minor
            );
            return false;
        default:
            traceVulkanEnv("SET_HW_RENDER type=%d -> false (unsupported)", hw_render_callback->context_type);
            return false;
    }
}

bool Environment::environment_handle_vulkan_negotiation_support(struct retro_hw_render_context_negotiation_interface* iface) {
    if (iface == nullptr) {
        traceVulkanEnv("GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT null -> false");
        return false;
    }
    if (iface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
#ifndef NDEBUG
        if (negotiationMaxVersion == 0) {
            iface->interface_version = 0;
            traceVulkanEnv("GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT VULKAN -> false (debug hook nonego)");
            return false;
        }
#endif
        iface->interface_version = negotiationMaxVersion;
    } else {
        iface->interface_version = 0;
    }
    traceVulkanEnv(
        "GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT type=%d -> version %u, true",
        iface->interface_type,
        iface->interface_version
    );
    return true;
}

bool Environment::environment_handle_set_vulkan_negotiation(const struct retro_hw_render_context_negotiation_interface* iface) {
    if (iface == nullptr) {
        traceVulkanEnv("SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE null -> false");
        return false;
    }
    if (iface->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
        traceVulkanEnv(
            "SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE type=%d version=%u -> false",
            iface->interface_type,
            iface->interface_version
        );
        return false;
    }
#ifndef NDEBUG
    if (negotiationMaxVersion == 0) {
        traceVulkanEnv(
            "SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE VULKAN version=%u -> false (debug hook nonego)",
            iface->interface_version
        );
        return false;
    }
#endif
    negotiationInterface = iface;
    traceVulkanEnv(
        "SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE VULKAN version=%u -> true",
        iface->interface_version
    );
    return true;
}

void Environment::deinitialize() {
    callback_get_current_framebuffer = nullptr;
    hw_context_reset = nullptr;
    hw_context_destroy = nullptr;

    hasDiskControlCallback = false;
    std::memset(&retro_disk_control_callback, 0, sizeof(retro_disk_control_callback));

    savesDirectory = std::string();
    systemDirectory = std::string();
    language = RETRO_LANGUAGE_ENGLISH;

    pixelFormat = RETRO_PIXEL_FORMAT_RGB565;
    hwGLESMajorVersion = 3;
    hwGLESMinorVersion = 0;
    useHWAcceleration = false;
    useDepth = false;
    useStencil = false;
    bottomLeftOrigin = false;
    graphicsApi = GraphicsApi::OPENGL;
    hwContextType = HwContextType::NONE;
    apiMismatch = false;
    requestedVulkan = false;
    negotiationInterface = nullptr;
    negotiationMaxVersion = 0;
    vulkanHwRenderInterface = nullptr;
    {
        std::lock_guard<std::mutex> lock(vulkanEnvTraceMutex);
        vulkanEnvTrace.clear();
    }
    screenRotation = 0;
    screenRotationUpdated = false;
    useVirtualFileSystem = false;
    enableMicrophone = false;
    enableCoreMessages = false;
    enableSensors = false;
    {
        std::lock_guard<std::mutex> lock(coreEventsMutex);
        pendingCoreMessages.clear();
        shutdownRequested = false;
        textRequestPending = false;
        textRequest = TextRequest();
        pendingCoreEvents.store(false, std::memory_order_release);
    }
    coreShutdownRequested.store(false, std::memory_order_release);
    fastForwardRate = 0.0f;
    answersFastForwarding = false;
    answersTextRequests = false;
    keyboardCallback = nullptr;
    libretrodroid::SensorInterface::reset();

    gameGeometryUpdated = false;
    gameGeometryWidth = 0;
    gameGeometryHeight = 0;
    gameGeometryAspectRatio = -1.0f;

    systemAVTimingUpdated = false;
    systemAVTimingFps = 0.0;
    systemAVTimingSampleRate = 0.0;

    rumbleStates.fill(libretrodroid::RumbleState {});

    hasMemoryMap = false;
    memoryDescriptors.clear();
    memset(&memoryMap, 0, sizeof(memoryMap));

    controllers.clear();
    {
        std::lock_guard<std::mutex> lock(variablesMutex);
        variables.clear();
        variableValuePool.clear();
        dirtyVariables = false;
    }
}

void Environment::updateVariable(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(variablesMutex);
    auto current = variables[key];
    current.key = key;

    if (value != current.value) {
        current.value = value;
        variables[key] = current;
        dirtyVariables = true;
        LOGI("Updating variable %s: %s", key.c_str(), value.c_str());
    }
}

void Environment::setInitialVariable(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(variablesMutex);
    auto current = variables[key];
    current.key = key;

    if (value != current.value) {
        current.value = value;
        variables[key] = current;
        LOGI("Initial variable %s: %s", key.c_str(), value.c_str());
    }
}

bool Environment::environment_handle_set_variables(const struct retro_variable* received) {
    std::lock_guard<std::mutex> lock(variablesMutex);
    unsigned count = 0;
    while (received != nullptr && received[count].key != nullptr) {
        if (received[count].value == nullptr) {
            count++;
            continue;
        }
        LOGD("Received variable %s: %s", received[count].key, received[count].value);

        std::string key(received[count].key);
        std::string description(received[count].value);
        std::string value(received[count].value);

        auto sep = value.find(';');
        if (sep == std::string::npos || sep + 2 > value.size()) {
            count++;
            continue;
        }
        auto firstValueStart = sep + 2;
        auto firstValueEnd = value.find('|', firstValueStart);
        value = value.substr(firstValueStart, firstValueEnd - firstValueStart);

        auto currentVariable = variables[key];
        currentVariable.key = key;
        currentVariable.description = description;

        if (currentVariable.value.empty()) {
            currentVariable.value = value;
        }

        variables[key] = currentVariable;
        LOGD("Assigning variable %s: %s", currentVariable.key.c_str(), currentVariable.value.c_str());

        count++;
    }

    return true;
}

bool Environment::environment_handle_get_variable(struct retro_variable* requested) {
    if (requested == nullptr || requested->key == nullptr) {
        return false;
    }
    LOGV("Variable requested %s", requested->key);
    std::lock_guard<std::mutex> lock(variablesMutex);
    auto foundVariable = variables.find(std::string(requested->key));

    if (foundVariable == variables.end()) {
        return false;
    }

    auto [it, _] = variableValuePool.insert(foundVariable->second.value);
    requested->value = it->c_str();
    return true;
}

bool Environment::environment_handle_set_controller_info(const struct retro_controller_info* received) {
    controllers.clear();

    unsigned player = 0;
    while (received[player].types != nullptr) {

        auto currentPlayer = received[player];

        controllers.emplace_back();

        unsigned controller = 0;
        while (controller < currentPlayer.num_types && currentPlayer.types[controller].desc != nullptr) {
            auto currentController = currentPlayer.types[controller];
            LOGD("Received controller for player %d: %d %s", player, currentController.id, currentController.desc);

            controllers[player].push_back(Controller { currentController.id, currentController.desc });
            controller++;
        }

        player++;
    }

    return true;
}

static retro_proc_address_t callback_get_proc_address(const char* sym) {
    if (sym == nullptr) {
        return nullptr;
    }
    retro_proc_address_t proc = eglGetProcAddress(sym);
    if (proc != nullptr) {
        return proc;
    }
    static void* gles3Handle = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
    if (gles3Handle != nullptr) {
        proc = reinterpret_cast<retro_proc_address_t>(dlsym(gles3Handle, sym));
        if (proc != nullptr) {
            return proc;
        }
    }
    static void* gles2Handle = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    if (gles2Handle != nullptr) {
        proc = reinterpret_cast<retro_proc_address_t>(dlsym(gles2Handle, sym));
    }
    return proc;
}

bool Environment::environment_handle_set_hw_render(struct retro_hw_render_callback* hw_render_callback) {
    if (hw_render_callback->context_type == RETRO_HW_CONTEXT_NONE ||
        hw_render_callback->context_type == RETRO_HW_CONTEXT_DUMMY) {
        useHWAcceleration = false;
        useDepth = false;
        useStencil = false;
        bottomLeftOrigin = false;
        hw_context_destroy = nullptr;
        hw_context_reset = nullptr;
        return true;
    }

    unsigned effectiveMajor = hwGLESMajorVersion;
    unsigned effectiveMinor = hwGLESMinorVersion;
    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        const char* versionStr = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        unsigned ctxMajor = 0;
        unsigned ctxMinor = 0;
        if (versionStr != nullptr && std::sscanf(versionStr, "OpenGL ES %u.%u", &ctxMajor, &ctxMinor) == 2) {
            if (ctxMajor > effectiveMajor || (ctxMajor == effectiveMajor && ctxMinor > effectiveMinor)) {
                effectiveMajor = ctxMajor;
                effectiveMinor = ctxMinor;
            }
        }
    }

    switch (hw_render_callback->context_type) {
        case RETRO_HW_CONTEXT_OPENGLES2:
            break;
        case RETRO_HW_CONTEXT_OPENGLES3:
            if (effectiveMajor < 3) {
                LOGW("Rejecting RETRO_HW_CONTEXT_OPENGLES3 on GLES %u.%u", effectiveMajor, effectiveMinor);
                return false;
            }
            break;
        case RETRO_HW_CONTEXT_OPENGLES_VERSION:
            if (hw_render_callback->version_major > effectiveMajor ||
                (hw_render_callback->version_major == effectiveMajor &&
                 hw_render_callback->version_minor > effectiveMinor)) {
                LOGW(
                    "Rejecting RETRO_HW_CONTEXT_OPENGLES_VERSION %u.%u on GLES %u.%u",
                    hw_render_callback->version_major,
                    hw_render_callback->version_minor,
                    effectiveMajor,
                    effectiveMinor
                );
                return false;
            }
            break;
        default:
            LOGW("Rejecting unsupported HW render context_type = %d", hw_render_callback->context_type);
            return false;
    }

    useHWAcceleration = true;
    useDepth = hw_render_callback->depth;
    useStencil = hw_render_callback->stencil;
    bottomLeftOrigin = hw_render_callback->bottom_left_origin;

    hw_context_destroy = hw_render_callback->context_destroy;
    hw_context_reset = hw_render_callback->context_reset;
    hw_render_callback->get_current_framebuffer = callback_get_current_framebuffer;
    hw_render_callback->get_proc_address = &callback_get_proc_address;

    return true;
}

bool Environment::environment_handle_get_vfs_interface(struct retro_vfs_interface_info* vfsInterfaceInfo) {
    return libretrodroid::negotiateVFSInterface(
        vfsInterfaceInfo,
        useVirtualFileSystem,
        libretrodroid::VFS::SUPPORTED_VERSION,
        libretrodroid::VFS::getInterface()
    );
}

bool Environment::environment_handle_get_microphone_interface(struct retro_microphone_interface* microphone_interface) {
    if (!enableMicrophone) {
        return false;
    }

    *microphone_interface = *libretrodroid::MicrophoneInterface::getInterface();
    return true;
}

bool Environment::environment_handle_get_sensor_interface(struct retro_sensor_interface* sensor_interface) {
    if (!enableSensors || sensor_interface == nullptr) {
        return false;
    }

    libretrodroid::SensorInterface::fillInterface(sensor_interface);
    return true;
}

void Environment::queueCoreMessage(CoreMessage message) {
    LOGI("Core message (level %d, type %d, %u ms): %s", message.level, message.type, message.durationMs, message.text.c_str());
    std::lock_guard<std::mutex> lock(coreEventsMutex);
    if (pendingCoreMessages.size() >= MAX_PENDING_CORE_MESSAGES) {
        pendingCoreMessages.erase(pendingCoreMessages.begin());
    }
    pendingCoreMessages.push_back(std::move(message));
    pendingCoreEvents.store(true, std::memory_order_release);
}

std::vector<Environment::CoreMessage> Environment::takeCoreMessages() {
    std::lock_guard<std::mutex> lock(coreEventsMutex);
    std::vector<CoreMessage> result;
    result.swap(pendingCoreMessages);
    pendingCoreEvents.store(shutdownRequested || textRequestPending, std::memory_order_release);
    return result;
}

bool Environment::takeShutdownRequest() {
    std::lock_guard<std::mutex> lock(coreEventsMutex);
    bool result = shutdownRequested;
    shutdownRequested = false;
    pendingCoreEvents.store(!pendingCoreMessages.empty() || textRequestPending, std::memory_order_release);
    return result;
}

bool Environment::takeTextRequest(TextRequest& request) {
    std::lock_guard<std::mutex> lock(coreEventsMutex);
    if (!textRequestPending) {
        return false;
    }
    textRequestPending = false;
    request = std::move(textRequest);
    textRequest = TextRequest();
    pendingCoreEvents.store(!pendingCoreMessages.empty() || shutdownRequested, std::memory_order_release);
    return true;
}

namespace {

constexpr unsigned NANO_J2ME_SET_TEXT_REQUEST = 0x4A54 | RETRO_ENVIRONMENT_PRIVATE;

struct NanoJ2meTextRequest {
    uint32_t id;
    uint32_t constraints;
    int32_t maxLength;
    int32_t multiline;
    int32_t length;
    const uint16_t* text;
};

}

bool Environment::environment_handle_set_text_request(const void* data) {
    if (data == nullptr || !answersTextRequests) {
        return false;
    }
    const auto* source = static_cast<const NanoJ2meTextRequest*>(data);
    TextRequest request;
    request.id = source->id;
    request.constraints = source->constraints;
    request.maxLength = source->maxLength;
    request.multiline = source->multiline != 0;
    if (source->text != nullptr && source->length > 0) {
        request.text.assign(source->text, source->text + source->length);
    }
    std::lock_guard<std::mutex> lock(coreEventsMutex);
    textRequest = std::move(request);
    textRequestPending = true;
    pendingCoreEvents.store(true, std::memory_order_release);
    return true;
}

void Environment::callback_retro_log(enum retro_log_level level, const char *fmt, ...) {
    va_list argptr;
    va_start(argptr, fmt);

    switch (level) {
        case RETRO_LOG_DEBUG:
            if (::libretrodroid::NativeLog::isDebugEnabled()) {
                ::libretrodroid::NativeLog::logVPrint(ANDROID_LOG_DEBUG, MODULE_NAME_CORE, fmt, argptr);
            }
            break;
        case RETRO_LOG_INFO:
            ::libretrodroid::NativeLog::logVPrint(ANDROID_LOG_INFO, MODULE_NAME_CORE, fmt, argptr);
            break;
        case RETRO_LOG_WARN:
            ::libretrodroid::NativeLog::logVPrint(ANDROID_LOG_WARN, MODULE_NAME_CORE, fmt, argptr);
            break;
        case RETRO_LOG_ERROR:
            ::libretrodroid::NativeLog::logVPrint(ANDROID_LOG_ERROR, MODULE_NAME_CORE, fmt, argptr);
            break;
        default:
            // Log nothing in here.
            break;
    }
    va_end(argptr);
}

bool Environment::callback_set_rumble_state(unsigned port, enum retro_rumble_effect effect, uint16_t strength) {
    return Environment::getInstance().handle_callback_set_rumble_state(port, effect, strength);
}

bool Environment::handle_callback_set_rumble_state(unsigned port, enum retro_rumble_effect effect, uint16_t strength) {
    LOGV("Setting rumble strength for port %i to %i", port, strength);
    if (port < 0 || port > 3) return false;

    if (effect == RETRO_RUMBLE_STRONG) {
        rumbleStates[port].strengthStrong = strength;
    } else if (effect == RETRO_RUMBLE_WEAK) {
        rumbleStates[port].strengthWeak = strength;
    }

    return true;
}

bool Environment::callback_environment(unsigned cmd, void *data) {
    return Environment::getInstance().handle_callback_environment(cmd, data);
}

bool Environment::handle_callback_environment(unsigned cmd, void *data) {
    switch (cmd) {
        case RETRO_ENVIRONMENT_GET_CAN_DUPE:
            *((bool*) data) = true;
            return true;

        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
            LOGD("Called SET_PIXEL_FORMAT");
            pixelFormat = *static_cast<enum retro_pixel_format *>(data);
            return true;
        }

        case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
            LOGD("Called SET_INPUT_DESCRIPTORS");
            return false;

        case RETRO_ENVIRONMENT_GET_VARIABLE:
            LOGV("Called RETRO_ENVIRONMENT_GET_VARIABLE");
            return environment_handle_get_variable(static_cast<struct retro_variable*>(data));

        case RETRO_ENVIRONMENT_SET_VARIABLES:
            LOGD("Called RETRO_ENVIRONMENT_SET_VARIABLES");
            return environment_handle_set_variables(static_cast<const struct retro_variable*>(data));

        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: {
            std::lock_guard<std::mutex> lock(variablesMutex);
            LOGV("Called RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE. Is dirty?: %d", dirtyVariables);
            *((bool*) data) = dirtyVariables;
            dirtyVariables = false;
            return true;
        }

        case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER: {
            LOGD("Called RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER");
            if (graphicsApi == GraphicsApi::VULKAN) {
                *((unsigned*) data) = retro_hw_context_type::RETRO_HW_CONTEXT_VULKAN;
                traceVulkanEnv("GET_PREFERRED_HW_RENDER -> VULKAN");
                return true;
            }
            *((unsigned*) data) = (hwGLESMajorVersion >= 3)
                ? retro_hw_context_type::RETRO_HW_CONTEXT_OPENGLES3
                : retro_hw_context_type::RETRO_HW_CONTEXT_OPENGLES2;
            return true;
        }

        case RETRO_ENVIRONMENT_SET_HW_RENDER:
            LOGD("Called RETRO_ENVIRONMENT_SET_HW_RENDER");
            if (graphicsApi == GraphicsApi::VULKAN) {
                return environment_handle_set_hw_render_vulkan_mode(static_cast<struct retro_hw_render_callback*>(data));
            }
            return environment_handle_set_hw_render(static_cast<struct retro_hw_render_callback*>(data));

        case RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT:
            if (graphicsApi == GraphicsApi::VULKAN) {
                return environment_handle_vulkan_negotiation_support(
                    static_cast<struct retro_hw_render_context_negotiation_interface*>(data)
                );
            }
            LOGV("callback environment has been called: %u", cmd);
            return false;

        case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
            if (graphicsApi == GraphicsApi::VULKAN) {
                return environment_handle_set_vulkan_negotiation(
                    static_cast<const struct retro_hw_render_context_negotiation_interface*>(data)
                );
            }
            LOGV("callback environment has been called: %u", cmd);
            return false;

        case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
            if (graphicsApi == GraphicsApi::VULKAN) {
                if (vulkanHwRenderInterface == nullptr || data == nullptr) {
                    traceVulkanEnv("GET_HW_RENDER_INTERFACE -> false (no context yet)");
                    return false;
                }
                *static_cast<const struct retro_hw_render_interface**>(data) = vulkanHwRenderInterface;
                traceVulkanEnv(
                    "GET_HW_RENDER_INTERFACE -> VULKAN interface version %u",
                    vulkanHwRenderInterface->interface_version
                );
                return true;
            }
            LOGV("callback environment has been called: %u", cmd);
            return false;

        case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
            LOGD("Called RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE");
            ((struct retro_rumble_interface*) data)->set_rumble_state = &callback_set_rumble_state;
            return true;

        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
            LOGD("Called RETRO_ENVIRONMENT_GET_LOG_INTERFACE");
            ((struct retro_log_callback*) data)->log = &callback_retro_log;
            return true;

        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            LOGD("Called RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY");
            *(const char**) data = savesDirectory.c_str();
            return !savesDirectory.empty();

        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
            LOGD("Called RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY");
            *(const char**) data = systemDirectory.c_str();
            return !systemDirectory.empty();

        case RETRO_ENVIRONMENT_SET_ROTATION: {
            LOGD("Called RETRO_ENVIRONMENT_SET_ROTATION");
            if (data == nullptr) {
                return false;
            }
            unsigned screenRotationIndex = (*static_cast<unsigned*>(data));
            screenRotation = screenRotationIndex * (float) (-M_PI / 2.0);
            screenRotationUpdated = true;
            return true;
        }

        case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION: {
            LOGD("Called RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION");
            if (data == nullptr) {
                return false;
            }
            *static_cast<unsigned*>(data) = 1;
            return true;
        }

        case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE: {
            LOGD("Called RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE");
            std::memset(&retro_disk_control_callback, 0, sizeof(retro_disk_control_callback));
            if (data == nullptr) {
                hasDiskControlCallback = false;
                return true;
            }
            // Cores may pass a stack-allocated callback struct, so copy by value.
            const auto* cb = static_cast<const struct retro_disk_control_callback*>(data);
            retro_disk_control_callback.set_eject_state = cb->set_eject_state;
            retro_disk_control_callback.get_eject_state = cb->get_eject_state;
            retro_disk_control_callback.get_image_index = cb->get_image_index;
            retro_disk_control_callback.set_image_index = cb->set_image_index;
            retro_disk_control_callback.get_num_images = cb->get_num_images;
            retro_disk_control_callback.replace_image_index = cb->replace_image_index;
            retro_disk_control_callback.add_image_index = cb->add_image_index;
            hasDiskControlCallback = true;
            return true;
        }

        case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE: {
            LOGD("Called RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE");
            std::memset(&retro_disk_control_callback, 0, sizeof(retro_disk_control_callback));
            if (data == nullptr) {
                hasDiskControlCallback = false;
                return true;
            }
            retro_disk_control_callback =
                *static_cast<const struct retro_disk_control_ext_callback*>(data);
            hasDiskControlCallback = true;
            return true;
        }

        case RETRO_ENVIRONMENT_GET_PERF_INTERFACE:
            LOGD("Called RETRO_ENVIRONMENT_GET_PERF_INTERFACE");
            return false;

        case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
            const auto *avInfo = static_cast<const struct retro_system_av_info *>(data);
            if (avInfo != nullptr) {
                gameGeometryHeight = avInfo->geometry.base_height;
                gameGeometryWidth = avInfo->geometry.base_width;
                gameGeometryAspectRatio = avInfo->geometry.aspect_ratio;
                gameGeometryUpdated = true;
                if (avInfo->timing.fps > 0.0 && avInfo->timing.sample_rate > 0.0) {
                    systemAVTimingFps = avInfo->timing.fps;
                    systemAVTimingSampleRate = avInfo->timing.sample_rate;
                    systemAVTimingUpdated = true;
                }
            }
            return true;
        }

        case RETRO_ENVIRONMENT_SET_GEOMETRY: {
            const auto* geometry = static_cast<const struct retro_game_geometry*>(data);
            if (geometry == nullptr) {
                return false;
            }
            gameGeometryHeight = geometry->base_height;
            gameGeometryWidth = geometry->base_width;
            gameGeometryAspectRatio = geometry->aspect_ratio;
            gameGeometryUpdated = true;
            return true;
        }

        case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
            LOGD("Called RETRO_ENVIRONMENT_SET_CONTROLLER_INFO");
            return environment_handle_set_controller_info(static_cast<const struct retro_controller_info*>(data));

        case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
            LOGD("Called RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE");
            return false;

        case RETRO_ENVIRONMENT_GET_LANGUAGE:
            LOGD("Called RETRO_ENVIRONMENT_GET_LANGUAGE");
            if (data == nullptr) {
                return false;
            }
            *((unsigned*) data) = language;
            return true;

        case RETRO_ENVIRONMENT_GET_VFS_INTERFACE:
            LOGD("Called RETRO_ENVIRONMENT_GET_VFS_INTERFACE");
            return environment_handle_get_vfs_interface(static_cast<struct retro_vfs_interface_info*>(data));

        case RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE:
            LOGD("Called RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE");
            return environment_handle_get_microphone_interface(static_cast<struct retro_microphone_interface*>(data));

        case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE:
            LOGD("Called RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE");
            return environment_handle_get_sensor_interface(static_cast<struct retro_sensor_interface*>(data));

        case RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION:
            LOGD("Called RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION");
            if (!enableCoreMessages || data == nullptr) {
                return false;
            }
            *static_cast<unsigned*>(data) = 1;
            return true;

        case RETRO_ENVIRONMENT_SET_MESSAGE: {
            const auto* message = static_cast<const struct retro_message*>(data);
            if (!enableCoreMessages || message == nullptr || message->msg == nullptr) {
                return false;
            }
            CoreMessage coreMessage;
            coreMessage.text = message->msg;
            coreMessage.durationMs = static_cast<unsigned>(std::min<uint64_t>(
                static_cast<uint64_t>(message->frames) * 1000u / 60u,
                MAX_CORE_MESSAGE_DURATION_MS
            ));
            queueCoreMessage(std::move(coreMessage));
            return true;
        }

        case RETRO_ENVIRONMENT_SET_MESSAGE_EXT: {
            const auto* message = static_cast<const struct retro_message_ext*>(data);
            if (!enableCoreMessages || message == nullptr || message->msg == nullptr) {
                return false;
            }
            if (message->target == RETRO_MESSAGE_TARGET_LOG) {
                LOGI("Core log message: %s", message->msg);
                return true;
            }
            CoreMessage coreMessage;
            coreMessage.text = message->msg;
            coreMessage.durationMs = std::min<unsigned>(message->duration, MAX_CORE_MESSAGE_DURATION_MS);
            coreMessage.level = message->level;
            coreMessage.type = message->type;
            coreMessage.priority = message->priority;
            coreMessage.progress = message->progress;
            queueCoreMessage(std::move(coreMessage));
            return true;
        }

        case RETRO_ENVIRONMENT_SHUTDOWN: {
            if (!enableCoreMessages) {
                return false;
            }
            LOGI("Core requested shutdown");
            std::lock_guard<std::mutex> lock(coreEventsMutex);
            shutdownRequested = true;
            coreShutdownRequested.store(true, std::memory_order_release);
            pendingCoreEvents.store(true, std::memory_order_release);
            return true;
        }

        case RETRO_ENVIRONMENT_SET_MEMORY_MAPS: {
            LOGD("Called RETRO_ENVIRONMENT_SET_MEMORY_MAPS");
            const auto* mmap = static_cast<const struct retro_memory_map*>(data);
            if (mmap && mmap->descriptors && mmap->num_descriptors > 0) {
                memoryDescriptors.assign(mmap->descriptors, mmap->descriptors + mmap->num_descriptors);
                memoryMap.descriptors = memoryDescriptors.data();
                memoryMap.num_descriptors = memoryDescriptors.size();
                hasMemoryMap = true;
                memoryMapRevision.fetch_add(1, std::memory_order_acq_rel);
            }
            return true;
        }

        case RETRO_ENVIRONMENT_GET_THROTTLE_STATE: {
            if (data == nullptr || fastForwardRate <= 0.0f) {
                return false;
            }
            auto throttleState = static_cast<struct retro_throttle_state*>(data);
            throttleState->mode = RETRO_THROTTLE_FAST_FORWARD;
            throttleState->rate = fastForwardRate;
            return true;
        }

        case RETRO_ENVIRONMENT_GET_FASTFORWARDING:
            if (data == nullptr || !answersFastForwarding) {
                LOGV("callback environment has been called: %u", cmd);
                return false;
            }
            *static_cast<bool*>(data) = fastForwardRate > 0.0f;
            return true;

        case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK: {
            LOGV("callback environment has been called: %u", cmd);
            const auto* keyboard = static_cast<const struct retro_keyboard_callback*>(data);
            keyboardCallback = keyboard != nullptr ? keyboard->callback : nullptr;
            return false;
        }

        case NANO_J2ME_SET_TEXT_REQUEST:
            return environment_handle_set_text_request(data);

        default:
            LOGV("callback environment has been called: %u", cmd);
            return false;
    }
}

void Environment::setLanguage(const std::string& androidLanguage) {
    std::unordered_map<std::string, unsigned> languages {
            { "en", RETRO_LANGUAGE_ENGLISH },
            { "jp", RETRO_LANGUAGE_JAPANESE },
            { "fr", RETRO_LANGUAGE_FRENCH },
            { "es", RETRO_LANGUAGE_SPANISH },
            { "de", RETRO_LANGUAGE_GERMAN },
            { "it", RETRO_LANGUAGE_ITALIAN },
            { "nl", RETRO_LANGUAGE_DUTCH },
            { "pt", RETRO_LANGUAGE_PORTUGUESE_PORTUGAL },
            { "ru", RETRO_LANGUAGE_RUSSIAN },
            { "ko", RETRO_LANGUAGE_KOREAN },
            { "zh", RETRO_LANGUAGE_CHINESE_TRADITIONAL },
            { "eo", RETRO_LANGUAGE_ESPERANTO },
            { "pl", RETRO_LANGUAGE_POLISH },
            { "vi", RETRO_LANGUAGE_VIETNAMESE },
            { "ar", RETRO_LANGUAGE_ARABIC },
            { "el", RETRO_LANGUAGE_GREEK },
            { "tr", RETRO_LANGUAGE_TURKISH }
    };

    if (languages.find(androidLanguage) != languages.end()) {
        language = languages[androidLanguage];
    }
}

retro_hw_context_reset_t Environment::getHwContextReset() const {
    return hw_context_reset;
}

retro_hw_context_reset_t Environment::getHwContextDestroy() const {
    return hw_context_destroy;
}

const struct retro_disk_control_ext_callback* Environment::getRetroDiskControlCallback() const {
    return hasDiskControlCallback ? &retro_disk_control_callback : nullptr;
}

int Environment::getPixelFormat() const {
    return pixelFormat;
}

bool Environment::isUseHwAcceleration() const {
    return useHWAcceleration;
}

bool Environment::isUseDepth() const {
    return useDepth;
}

bool Environment::isUseStencil() const {
    return useStencil;
}

bool Environment::isBottomLeftOrigin() const {
    return bottomLeftOrigin;
}

float Environment::getScreenRotation() const {
    return screenRotation;
}

bool Environment::isGameGeometryUpdated() const {
    return gameGeometryUpdated;
}

void Environment::clearGameGeometryUpdated() {
    gameGeometryUpdated = false;
}

unsigned int Environment::getGameGeometryWidth() const {
    return gameGeometryWidth;
}

unsigned int Environment::getGameGeometryHeight() const {
    return gameGeometryHeight;
}

float Environment::getGameGeometryAspectRatio() const {
    return gameGeometryAspectRatio;
}

double Environment::getSystemAVTimingFps() const {
    return systemAVTimingFps;
}

double Environment::getSystemAVTimingSampleRate() const {
    return systemAVTimingSampleRate;
}

bool Environment::isSystemAVTimingUpdated() const {
    return systemAVTimingUpdated;
}

void Environment::clearSystemAVTimingUpdated() {
    systemAVTimingUpdated = false;
}

const std::vector<struct Variable> Environment::getVariables() const {
    std::vector<struct Variable> result;
    std::lock_guard<std::mutex> lock(variablesMutex);

    std::for_each(
        variables.begin(),
        variables.end(),
        [&](std::pair<std::string, struct Variable> item) {
            result.push_back(item.second);
        }
    );

    std::sort(
        result.begin(),
        result.end(),
        [](struct Variable v1, struct Variable v2) {
            return v1.key < v2.key;
        }
    );

    return result;
}

const std::vector<std::vector<struct Controller>> &Environment::getControllers() const {
    return controllers;
}

float Environment::retrieveGameSpecificAspectRatio() {
    if (getGameGeometryAspectRatio() > 0) {
        return getGameGeometryAspectRatio();
    }

    if (getGameGeometryWidth() > 0 && getGameGeometryHeight() > 0) {
        return (float) getGameGeometryWidth() / (float) getGameGeometryHeight();
    }

    return -1.0f;
}

bool Environment::isScreenRotationUpdated() const {
    return screenRotationUpdated;
}

void Environment::clearScreenRotationUpdated() {
    screenRotationUpdated = false;
}

std::array<libretrodroid::RumbleState, 4>& Environment::getLastRumbleStates() {
    return rumbleStates;
}

void Environment::setEnableVirtualFileSystem(bool value) {
    this->useVirtualFileSystem = value;
}

void Environment::setEnableMicrophone(bool value) {
    this->enableMicrophone = value;
}

void Environment::setEnableCoreMessages(bool value) {
    this->enableCoreMessages = value;
}

void Environment::setEnableSensors(bool value) {
    this->enableSensors = value;
}
