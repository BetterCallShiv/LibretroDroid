/*
 *     Copyright (C) 2019  Filippo Scognamiglio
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

#ifndef LIBRETRODROID_LIBRETRODROID_H
#define LIBRETRODROID_LIBRETRODROID_H

#include <jni.h>

#include <EGL/egl.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <array>
#include <functional>
#include <string>
#include <vector>
#include <unordered_set>
#include <mutex>
#include <memory>
#include <optional>

#include "log.h"
#include "core.h"
#include "audio.h"
#include "video.h"
#include "renderers/renderer.h"
#include "fpssync.h"
#include "rewindbuffer.h"
#include "input.h"
#include "rumble.h"
#include "shadermanager.h"
#include "utils/javautils.h"
#include "environment.h"
#include "vfs/vfsfile.h"
#include "renderers/es3/framebufferrenderer.h"
#include "renderers/es2/imagerendereres2.h"
#include "renderers/es3/imagerendereres3.h"
#include "utils/rect.h"
#include "vulkan/vkvideo.h"

namespace libretrodroid {

class VulkanHwRender;

class LibretroDroid {
public:
    static LibretroDroid& getInstance()
    {
        static LibretroDroid instance;
        return instance;
    }
    LibretroDroid(LibretroDroid const&) = delete;
    void operator=(LibretroDroid const&) = delete;

    void setViewport(Rect viewportRect);

private:
    LibretroDroid() {}

public:
    void setCheat(unsigned index, bool enabled, const std::string& code);
    void resetCheat();

    bool canSerializeState();
    std::pair<int8_t*, size_t> serializeState();
    bool unserializeState(int8_t *data, size_t size);

    std::pair<int8_t *, size_t> serializeSRAM();
    jboolean unserializeSRAM(int8_t *data, size_t size);

    std::pair<int8_t *, size_t> serializeRTC();
    jboolean unserializeRTC(int8_t *data, size_t size);

    void onSurfaceCreated();
    void onSurfaceChanged(unsigned int width, unsigned int height);

    void create(
        unsigned int GLESVersion,
        const std::string& soFilePath,
        const std::string& systemDir,
        const std::string& savesDir,
        std::vector<Variable> variables,
        const ShaderManager::Config& shaderConfig,
        float refreshRate,
        bool lowLatencyAudio,
        bool enableVirtualFileSystem,
        bool enableMicrophone,
        bool enableCoreMessages,
        bool enableSensors,
        bool duplicateFrames,
        std::optional<ImmersiveMode::Config> immersiveModeConfig,
        const std::string& language,
        GraphicsApi graphicsApi
    );
    void resume();
    void step();
    int64_t vulkanFrameWaitNanos();
    bool vulkanNeedsVsyncPacer();
    bool stepFrame();
    void pause();
    void destroy();

    void reset();

    void loadGameFromPath(const std::string &gamePath);
    void loadGameFromBytes(const int8_t *data, size_t size);
    void loadGameFromVirtualFiles(std::vector<VFSFile> virtualFiles);
    void vkRestoreSaveMemory(std::vector<int8_t>* sram, std::vector<int8_t>* rtc);
    int takeVulkanLoadError();
    void setVulkanTeardownHook(std::function<void()> hook);
    bool awaitVulkanTeardown(int64_t timeoutMs);
    int takeRejectedCreateError();
    bool takeVulkanBootTimeout();
    void endVulkanSession();
    bool ownsVulkanSession();
    void vkContextReset(VulkanHwRender* hwRender);
    bool takeVulkanFrameParams(VkVideoFrameParams& out);

    void onKeyEvent(unsigned int port, int action, int keyCode);
    bool setCoreText(unsigned int requestId, const std::u16string& text);
    void onMotionEvent(unsigned int port, unsigned int source, float xAxis, float yAxis);
    void onTouchEvent(float xAxis, float yAxis);
    void onTouchPoints(std::vector<std::pair<float, float>> points);
    void setSensorDisplayRotation(int rotation);

    void refreshAspectRatio();
    float getAspectRatio();
    float getDisplayAspectRatio();
    std::array<float, 4> getRenderedViewportBounds();

    void* getCoreMemoryData(unsigned id);
    size_t getCoreMemorySize(unsigned id);
    bool isGameLoaded() const { return gameLoaded; }
    uint64_t getUniqueFrameCount() const { return uniqueFrameCount.load(std::memory_order_relaxed); }
    std::string coreIdentity();

    bool requiresVideoRefresh() const;
    void clearRequiresVideoRefresh();

    std::vector<Variable> getVariables();
    std::vector<Variable> probeVariables(
        const std::string& soFilePath,
        const std::string& systemDir,
        const std::string& savesDir,
        const std::string& language
    );
    void updateVariable(const Variable& variable);

    std::vector<std::vector<struct Controller>> getControllers();
    void setControllerType(unsigned int port, unsigned int type);

    int availableDisks();
    int currentDisk();
    void changeDisk(unsigned int index);

    void setRumbleEnabled(bool enabled);
    bool isRumbleEnabled() const;
    void handleRumbleUpdates(const std::function<void(int, float, float)> &handler);

    void setFrameSpeed(unsigned int speed);
    void configureRewind(bool enabled, int maxMemoryMB, int intervalFrames, int maxSingleStateMB);
    void setRewinding(bool active, unsigned int speed);
    bool isRewinding() const;
    bool canRewind() const;
    float getRewindBufferUsage() const;
    void clearRewindBuffer();

    void setAudioEnabled(bool enabled);

    void updateRefreshRate(float refreshRate);

    void setShaderConfig(ShaderManager::Config shaderConfig);

    void setViewportAlignment(unsigned int viewportAlignment);

    void setAspectRatioMode(unsigned int aspectRatioMode);

    void setOverscanCrop(float left, float top, float right, float bottom);

    void resetGlobalVariables();
    void setDeviceGLESVersion(unsigned int majorVersion, unsigned int minorVersion);

    // Handle callbacks
    void handleVideoRefresh(const void *data, unsigned width, unsigned height, size_t pitch);
    size_t handleAudioCallback(const int16_t* data, size_t frames);
    int16_t handleSetInputState(unsigned port, unsigned device, unsigned index, unsigned id);
    uintptr_t handleGetCurrentFrameBuffer();

private:
    std::pair<int8_t *, size_t> serializeMemory(unsigned id);
    jboolean unserializeMemory(unsigned id, int8_t *data, size_t size);
    void updateAudioSampleRateMultiplier();
    void queueSingleAudioSample(int16_t left, int16_t right);
    void flushSingleAudioSamples();
    float findDefaultAspectRatio(const retro_system_av_info &system_av_info);
    void afterGameLoad();
    void refreshAspectRatioLocked();
    void finishVulkanGameLoad(bool loaded);
    void destroyVulkanCoreLocked();
    bool canStepVulkanLocked();
    bool vulkanCoreBootingLocked();
    void runVulkanCoreFrame(bool presentLast);
    void refreshVulkanAspectRatioLocked();
    void resolveTouchPointsLocked();
    bool sendPhoneKey(unsigned int port, int action, int keyCode);
    void releasePhoneKeysLocked();

protected:
    static void callback_hw_video_refresh(const void *data, unsigned width, unsigned height, size_t pitch);
    static size_t callback_set_audio_sample_batch(const int16_t* data, size_t frames);
    static void callback_audio_sample(int16_t left, int16_t right);
    static int16_t callback_set_input_state(unsigned port, unsigned device, unsigned index, unsigned id);
    static uintptr_t callback_get_current_framebuffer();
    static void callback_retro_set_input_poll();

private:
    unsigned int frameSpeed = 1;
    std::atomic<bool> rewinding { false };
    std::atomic<unsigned int> rewindSpeed { 1 };
    std::atomic<bool> hasRewindStates { false };
    std::atomic<float> rewindBufferUsage { 0.0f };
    std::atomic<bool> suppressInputCallback { false };
    bool suppressAudioCallback = false;
    bool audioEnabled = true;
    bool preferLowLatencyAudio = false;
    bool rumbleEnabled = false;
    bool gameLoaded = false;

    struct VulkanCoreCallCounts {
        int init = 0;
        int loadGame = 0;
        int unloadGame = 0;
        int deinit = 0;
        int contextReset = 0;
        int contextDestroy = 0;
    };

    std::atomic<GraphicsApi> graphicsApi {GraphicsApi::OPENGL};
    bool vkCoreInited = false;
    bool vkCoreGameLoaded = false;
    bool vkContextResetCalled = false;
    bool vkRetroRunCalled = false;
    bool sramRestored = false;
    int vulkanLoadError = 0;
    VulkanCoreCallCounts vulkanCoreCalls {};
    std::function<void()> vulkanTeardownHook;
    VulkanHwRender* vulkanHwRender = nullptr;
    bool vkDeviceLostLogged = false;
    static constexpr int64_t VK_BOOT_POLL_NANOS = 4000000;
    int (*vkCoreBootState)() = nullptr;
    bool vkBootWaitStarted = false;
    bool vkBootTimedOut = false;
    std::atomic<bool> vkBootTimeoutPending {false};
    std::chrono::steady_clock::time_point vkBootWaitStart {};
    std::unique_ptr<VkVideo> vkVideo;
    VkVideoFrameParams vkFrameParams {};
    bool vkFrameParamsReady = false;

    ShaderManager::Config fragmentShaderConfig = ShaderManager::Config {
        ShaderManager::Type::SHADER_DEFAULT, { }
    };

    Rect viewportRect = Rect(0.0F, 0.0F, 1.0F, 1.0F);
    unsigned int viewportAlignment = V_ALIGN_CENTER;
    unsigned int aspectRatioMode = ASPECT_RATIO_ORIGINAL;
    std::array<float, 4> overscanCrop { 0.0F, 0.0F, 0.0F, 0.0F };
    float screenRefreshRate = 60.0;
    int openglESVersion = 2;
    unsigned int deviceGLESMajorVersion = 3;
    unsigned int deviceGLESMinorVersion = 0;
    bool skipDuplicateFrames = false;
    bool immersiveModeEnabled = false;
    ImmersiveMode::Config immersiveModeConfig {};

    float defaultAspectRatio = 1.0;
    bool dirtyVideo = false;
    double currentContentFps = 60.0;
    double currentCoreSampleRate = 48000.0;
    bool geometryUpdatesCarryTiming = false;
    bool buttonsReadAsAnalog = false;
    bool reportsFastForward = false;
    std::atomic<bool> usesPhoneKeys { false };
    std::unordered_set<unsigned> pressedPhoneKeys;
    bool (*setCoreTextFunction)(uint32_t id, const uint16_t* text, int32_t length) = nullptr;

    static constexpr size_t SINGLE_SAMPLE_BATCH_FRAMES = 64;
    std::array<int16_t, SINGLE_SAMPLE_BATCH_FRAMES * 2> singleSampleBuffer {};
    size_t singleSampleFrames = 0;

    std::mutex coreLock;
    std::mutex probeMutex;
    std::mutex inputMutex;

    std::mutex identityMutex;
    std::string coreLibraryName;
    std::string coreLibraryVersion;
    std::string coreLibraryPath;
    std::string coreFileIdentity;

    std::unique_ptr<Core> core;
    std::vector<std::unique_ptr<Core>> retainedVulkanCores;

    std::mutex teardownMutex;
    std::condition_variable teardownDone;
    bool vulkanSessionOpen = false;
    int openGlSessions = 0;
    std::atomic<int> rejectedCreateError {0};
    std::atomic<uint64_t> uniqueFrameCount {0};
    std::thread::id vulkanSessionThread;
    std::unique_ptr<Audio> audio;
    std::unique_ptr<Video> video;
    std::unique_ptr<FPSSync> fpsSync;
    std::unique_ptr<Input> input;
    std::unique_ptr<Rumble> rumble;
    RewindBuffer rewindBuffer;
    std::vector<uint8_t> rewindCaptureScratch;
    std::vector<uint8_t> rewindRestoreScratch;
};

} //namespace libretrodroid

#endif //LIBRETRODROID_LIBRETRODROID_H
