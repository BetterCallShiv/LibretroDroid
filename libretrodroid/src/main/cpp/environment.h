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

#ifndef LIBRETRODROID_ENVIRONMENT_H
#define LIBRETRODROID_ENVIRONMENT_H

#define MODULE_NAME_CORE "Libretro Core"

#include <vector>
#include <string>
#include <cstring>
#include <cmath>
#include <EGL/egl.h>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <mutex>
#include <atomic>

#include "../../libretro-common/include/libretro.h"
#include "log.h"
#include "rumblestate.h"

enum class GraphicsApi {
    OPENGL = 0,
    VULKAN = 1
};

enum class HwContextType {
    NONE,
    OPENGL,
    VULKAN
};

class Environment {
public:
    static Environment& getInstance()
    {
        static Environment instance;
        return instance;
    }
    Environment(Environment const&) = delete;
    void operator=(Environment const&) = delete;

    static void callback_retro_log(enum retro_log_level level, const char *fmt, ...);

    static bool callback_set_rumble_state(
        unsigned port,
        enum retro_rumble_effect effect,
        uint16_t strength
    );

    static bool callback_environment(unsigned cmd, void *data);

    void setEnableVirtualFileSystem(bool value);
    void setEnableMicrophone(bool value);
    void setEnableCoreMessages(bool value);
    void setEnableSensors(bool value);

    struct CoreMessage {
        std::string text;
        unsigned durationMs = 0;
        int level = RETRO_LOG_INFO;
        int type = RETRO_MESSAGE_TYPE_NOTIFICATION;
        int priority = 0;
        int progress = -1;
    };

    struct TextRequest {
        unsigned id = 0;
        unsigned constraints = 0;
        int maxLength = 0;
        bool multiline = false;
        std::u16string text;
    };

    bool hasPendingCoreEvents() const { return pendingCoreEvents.load(std::memory_order_acquire); }
    void setFastForwardRate(float rate) { fastForwardRate = rate; }
    void setAnswersFastForwarding(bool answers) { answersFastForwarding = answers; }
    void setAnswersTextRequests(bool answers) { answersTextRequests = answers; }
    retro_keyboard_event_t getKeyboardCallback() const { return keyboardCallback; }
    bool isCoreShutdownRequested() const { return coreShutdownRequested.load(std::memory_order_acquire); }
    std::vector<CoreMessage> takeCoreMessages();
    bool takeShutdownRequest();
    bool takeTextRequest(TextRequest& request);

private:
    Environment() {}

public:
    void initialize(
        const std::string &requiredSystemDirectory,
        const std::string &requiredSavesDirectory,
        retro_hw_get_current_framebuffer_t required_callback_get_current_framebuffer
    );

    void setHWGLESVersion(unsigned majorVersion, unsigned minorVersion);

    void setGraphicsApi(GraphicsApi api);
    GraphicsApi getGraphicsApi() const { return graphicsApi; }
    HwContextType getHwContextType() const;
    bool isApiMismatch() const { return apiMismatch; }
    bool isRequestedVulkan() const { return requestedVulkan; }
    const struct retro_hw_render_context_negotiation_interface* getNegotiationInterface() const {
        return negotiationInterface;
    }
    unsigned getNegotiationMaxVersion() const { return negotiationMaxVersion; }
    void setVulkanHwRenderInterface(const struct retro_hw_render_interface* hwRenderInterface) {
        vulkanHwRenderInterface = hwRenderInterface;
    }

    void deinitialize();

    void updateVariable(const std::string &key, const std::string &value);
    void setInitialVariable(const std::string &key, const std::string &value);

    void setLanguage(const std::string &androidLanguage);

    float retrieveGameSpecificAspectRatio();

    bool handle_callback_set_rumble_state(
        unsigned port,
        enum retro_rumble_effect effect,
        uint16_t strength
    );

    bool handle_callback_environment(unsigned cmd, void *data);

    retro_hw_context_reset_t getHwContextReset() const;
    retro_hw_context_reset_t getHwContextDestroy() const;

    const struct retro_disk_control_ext_callback* getRetroDiskControlCallback() const;

    int getPixelFormat() const;
    bool isUseHwAcceleration() const;
    bool isUseDepth() const;
    bool isUseStencil() const;
    bool isBottomLeftOrigin() const;

    float getScreenRotation() const;
    bool isScreenRotationUpdated() const;
    void clearScreenRotationUpdated();

    unsigned int getGameGeometryWidth() const;
    unsigned int getGameGeometryHeight() const;
    float getGameGeometryAspectRatio() const;
    bool isGameGeometryUpdated() const;
    void clearGameGeometryUpdated();

    double getSystemAVTimingFps() const;
    double getSystemAVTimingSampleRate() const;
    bool isSystemAVTimingUpdated() const;
    void clearSystemAVTimingUpdated();

    std::array<libretrodroid::RumbleState, 4> & getLastRumbleStates();

    const std::vector<struct Variable> getVariables() const;

    const std::vector<std::vector<struct Controller>> &getControllers() const;

    const std::string& getSavesDirectory() const { return savesDirectory; }
    const std::string& getSystemDirectory() const { return systemDirectory; }

    const struct retro_memory_map* getMemoryMap() const {
        return hasMemoryMap ? &memoryMap : nullptr;
    }

    uint32_t getMemoryMapRevision() const {
        return memoryMapRevision.load(std::memory_order_acquire);
    }

private:
    bool environment_handle_set_variables(const struct retro_variable* received);
    bool environment_handle_get_variable(struct retro_variable* requested);
    bool environment_handle_set_controller_info(const struct retro_controller_info* received);
    bool environment_handle_set_hw_render(struct retro_hw_render_callback* hw_render_callback);
    bool environment_handle_set_hw_render_vulkan_mode(struct retro_hw_render_callback* hw_render_callback);
    bool environment_handle_vulkan_negotiation_support(struct retro_hw_render_context_negotiation_interface* iface);
    bool environment_handle_set_vulkan_negotiation(const struct retro_hw_render_context_negotiation_interface* iface);
    void traceVulkanEnv(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    bool environment_handle_get_vfs_interface(struct retro_vfs_interface_info* vfs_interface_info);
    bool environment_handle_get_microphone_interface(struct retro_microphone_interface* microphone_interface);
    bool environment_handle_get_sensor_interface(struct retro_sensor_interface* sensor_interface);
    void queueCoreMessage(CoreMessage message);
    bool environment_handle_set_text_request(const void* data);

private:
    retro_hw_context_reset_t hw_context_reset = nullptr;
    retro_hw_context_reset_t hw_context_destroy = nullptr;
    struct retro_disk_control_ext_callback retro_disk_control_callback{};
    bool hasDiskControlCallback = false;

    std::string savesDirectory;
    std::string systemDirectory;
    retro_hw_get_current_framebuffer_t callback_get_current_framebuffer = nullptr;
    unsigned language = RETRO_LANGUAGE_ENGLISH;
    bool useVirtualFileSystem = false;
    bool enableMicrophone = false;
    bool enableCoreMessages = false;
    bool enableSensors = false;

    static constexpr size_t MAX_PENDING_CORE_MESSAGES = 32;
    static constexpr unsigned MAX_CORE_MESSAGE_DURATION_MS = 0x7fffffffu;
    std::mutex coreEventsMutex;
    std::vector<CoreMessage> pendingCoreMessages;
    bool shutdownRequested = false;
    bool textRequestPending = false;
    TextRequest textRequest;
    std::atomic<bool> pendingCoreEvents { false };
    std::atomic<bool> coreShutdownRequested { false };
    float fastForwardRate = 0.0f;
    bool answersFastForwarding = false;
    bool answersTextRequests = false;
    retro_keyboard_event_t keyboardCallback = nullptr;

    int pixelFormat = RETRO_PIXEL_FORMAT_RGB565;
    unsigned hwGLESMajorVersion = 3;
    unsigned hwGLESMinorVersion = 0;
    bool useHWAcceleration = false;
    bool useDepth = false;
    bool useStencil = false;
    bool bottomLeftOrigin = false;

    GraphicsApi graphicsApi = GraphicsApi::OPENGL;
    HwContextType hwContextType = HwContextType::NONE;
    bool apiMismatch = false;
    bool requestedVulkan = false;
    const struct retro_hw_render_context_negotiation_interface* negotiationInterface = nullptr;
    unsigned negotiationMaxVersion = 0;
    const struct retro_hw_render_interface* vulkanHwRenderInterface = nullptr;
    std::mutex vulkanEnvTraceMutex;
    std::unordered_set<std::string> vulkanEnvTrace;

    float screenRotation = 0;
    bool screenRotationUpdated = false;

    bool gameGeometryUpdated = false;
    unsigned gameGeometryWidth = 0;
    unsigned gameGeometryHeight = 0;
    float gameGeometryAspectRatio = -1.0f;

    bool systemAVTimingUpdated = false;
    double systemAVTimingFps = 0.0;
    double systemAVTimingSampleRate = 0.0;

    std::array<libretrodroid::RumbleState, 4> rumbleStates;

    mutable std::mutex variablesMutex;
    std::unordered_map<std::string, struct Variable> variables;
    std::unordered_set<std::string> variableValuePool;
    bool dirtyVariables = false;

    std::vector<std::vector<struct Controller>> controllers;

    struct retro_memory_map memoryMap{};
    std::vector<struct retro_memory_descriptor> memoryDescriptors;
    bool hasMemoryMap = false;
    std::atomic<uint32_t> memoryMapRevision { 0 };
};

struct Variable {
public:
    std::string key;
    std::string value;
    std::string description;
};

struct Controller {
public:
    unsigned id;
    std::string description;
};

#endif //LIBRETRODROID_ENVIRONMENT_H

