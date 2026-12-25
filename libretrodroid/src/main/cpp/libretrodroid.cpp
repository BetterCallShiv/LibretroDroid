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

#include <jni.h>

#include <EGL/egl.h>
#include <android/input.h>
#include <android/keycodes.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <utility>
#include <vector>
#include <unordered_set>

#include "libretrodroid.h"
#include "utils/libretrodroidexception.h"
#include "log.h"
#include "core.h"
#include "audio.h"
#include "video.h"
#include "renderers/renderer.h"
#include "fpssync.h"
#include "input.h"
#include "rumble.h"
#include "shadermanager.h"
#include "utils/javautils.h"
#include "environment.h"
#include "retroachievements.h"
#include "renderers/es3/framebufferrenderer.h"
#include "renderers/es2/imagerendereres2.h"
#include "renderers/es3/imagerendereres3.h"
#include "utils/glstateguard.h"
#include "utils/utils.h"
#include "utils/rect.h"
#include "errorcodes.h"
#include "vfs/vfs.h"
#include "sensors/sensorinterface.h"
#include "vulkan/vkprobe.h"
#include "vulkan/vkloader.h"
#include "vulkan/vkcontext.h"

namespace libretrodroid {

uintptr_t LibretroDroid::callback_get_current_framebuffer() {
    return LibretroDroid::getInstance().handleGetCurrentFrameBuffer();
}

void LibretroDroid::callback_hw_video_refresh(
    const void *data,
    unsigned width,
    unsigned height,
    size_t pitch
) {
    LOGV("hw video refresh callback called %i %i", width, height);
    LibretroDroid::getInstance().handleVideoRefresh(data, width, height, pitch);
}

void LibretroDroid::callback_audio_sample(int16_t left, int16_t right) {
    LibretroDroid::getInstance().queueSingleAudioSample(left, right);
}

size_t LibretroDroid::callback_set_audio_sample_batch(const int16_t *data, size_t frames) {
    LibretroDroid& instance = LibretroDroid::getInstance();
    instance.flushSingleAudioSamples();
    return instance.handleAudioCallback(data, frames);
}

void LibretroDroid::queueSingleAudioSample(int16_t left, int16_t right) {
    if (suppressAudioCallback) {
        return;
    }
    singleSampleBuffer[singleSampleFrames * 2] = left;
    singleSampleBuffer[singleSampleFrames * 2 + 1] = right;
    singleSampleFrames++;
    if (singleSampleFrames >= SINGLE_SAMPLE_BATCH_FRAMES) {
        flushSingleAudioSamples();
    }
}

void LibretroDroid::flushSingleAudioSamples() {
    if (singleSampleFrames > 0) {
        size_t framesToFlush = singleSampleFrames;
        singleSampleFrames = 0;
        handleAudioCallback(singleSampleBuffer.data(), framesToFlush);
    }
}

void LibretroDroid::callback_retro_set_input_poll() {
    // Do nothing in here...
}

int16_t LibretroDroid::callback_set_input_state(
    unsigned int port,
    unsigned int device,
    unsigned int index,
    unsigned int id
) {
    return LibretroDroid::getInstance().handleSetInputState(port, device, index, id);
}

void LibretroDroid::updateAudioSampleRateMultiplier() {
    if (audio) {
        audio->setPlaybackSpeed(frameSpeed);
    }
}

// TODO... Do we really need this?
void LibretroDroid::resetGlobalVariables() {
    core = nullptr;
    audio = nullptr;
    video = nullptr;
    fpsSync = nullptr;
    input = nullptr;
    rumble = nullptr;
    rewindBuffer.clear();
    rewindCaptureScratch.clear();
    rewindRestoreScratch.clear();
    rewinding.store(false, std::memory_order_release);
    hasRewindStates.store(false, std::memory_order_release);
    rewindBufferUsage.store(0.0f, std::memory_order_release);
    suppressInputCallback.store(false, std::memory_order_release);
    suppressAudioCallback = false;
    overscanCrop = { 0.0F, 0.0F, 0.0F, 0.0F };
    singleSampleFrames = 0;
    currentContentFps = 60.0;
    currentCoreSampleRate = 48000.0;
    usesPhoneKeys.store(false, std::memory_order_release);
    pressedPhoneKeys.clear();
    setCoreTextFunction = nullptr;
    uniqueFrameCount.store(0, std::memory_order_relaxed);
}

int LibretroDroid::availableDisks() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded) {
        return 0;
    }
    const auto* diskCallback = Environment::getInstance().getRetroDiskControlCallback();
    if (diskCallback == nullptr || diskCallback->get_num_images == nullptr) {
        return 0;
    }
    return static_cast<int>(diskCallback->get_num_images());
}

int LibretroDroid::currentDisk() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded) {
        return 0;
    }
    const auto* diskCallback = Environment::getInstance().getRetroDiskControlCallback();
    if (diskCallback == nullptr || diskCallback->get_image_index == nullptr) {
        return 0;
    }
    return static_cast<int>(diskCallback->get_image_index());
}

void LibretroDroid::changeDisk(unsigned int index) {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded) {
        return;
    }
    const auto* diskCallback = Environment::getInstance().getRetroDiskControlCallback();
    if (diskCallback == nullptr ||
        diskCallback->get_num_images == nullptr ||
        diskCallback->get_image_index == nullptr ||
        diskCallback->set_eject_state == nullptr ||
        diskCallback->set_image_index == nullptr) {
        LOGE("Cannot swap disk. This platform does not support it.");
        return;
    }

    if (index >= diskCallback->get_num_images()) {
        LOGE("Requested image index is not valid.");
        return;
    }

    if (diskCallback->get_image_index() != index) {
        diskCallback->set_eject_state(true);
        diskCallback->set_image_index(index);
        diskCallback->set_eject_state(false);
        rewindBuffer.clear();
        hasRewindStates.store(false, std::memory_order_release);
        rewindBufferUsage.store(0.0f, std::memory_order_release);
    }
}

void LibretroDroid::updateVariable(const Variable& variable) {
    Environment::getInstance().updateVariable(variable.key, variable.value);
}

namespace {

uintptr_t probeDummyFramebuffer() {
    return 0;
}

void probeDummyVideoRefresh(const void*, unsigned, unsigned, size_t) {
}

void probeDummyAudioSample(int16_t, int16_t) {
}

size_t probeDummyAudioSampleBatch(const int16_t*, size_t frames) {
    return frames;
}

void probeDummyInputPoll() {
}

int16_t probeDummyInputState(unsigned, unsigned, unsigned, unsigned) {
    return 0;
}

} // namespace

std::vector<Variable> LibretroDroid::getVariables() {
    return Environment::getInstance().getVariables();
}

std::vector<Variable> LibretroDroid::probeVariables(
    const std::string& soFilePath,
    const std::string& systemDir,
    const std::string& savesDir,
    const std::string& language
) {
    std::lock_guard<std::mutex> probeGuard(probeMutex);
    if (soFilePath.empty()) {
        return {};
    }
    {
        std::lock_guard<std::mutex> latch(teardownMutex);
        if (vulkanSessionOpen || openGlSessions > 0 || core != nullptr || gameLoaded) {
            LOGW("probeVariables: active session exists, refusing probe");
            return {};
        }
        openGlSessions++;
    }

    std::unique_ptr<Core> probeCore;
    bool didInit = false;
    auto cleanup = [&]() {
        if (didInit && probeCore && probeCore->retro_deinit != nullptr) {
            try {
                probeCore->retro_deinit();
            } catch (...) {
            }
            didInit = false;
        }
        probeCore.reset();
        Environment::getInstance().deinitialize();
        std::lock_guard<std::mutex> latch(teardownMutex);
        if (openGlSessions > 0) {
            openGlSessions--;
        }
        teardownDone.notify_all();
    };

    try {
        Environment::getInstance().deinitialize();
        Environment::getInstance().initialize(systemDir, savesDir, &probeDummyFramebuffer);
        Environment::getInstance().setGraphicsApi(GraphicsApi::OPENGL);
        Environment::getInstance().setHWGLESVersion(3, 0);
        Environment::getInstance().setLanguage(language);
        Environment::getInstance().setEnableVirtualFileSystem(false);
        Environment::getInstance().setEnableMicrophone(false);

        probeCore = std::make_unique<Core>(soFilePath);
        probeCore->retro_set_video_refresh(&probeDummyVideoRefresh);
        probeCore->retro_set_environment(&Environment::callback_environment);
        probeCore->retro_set_audio_sample(&probeDummyAudioSample);
        probeCore->retro_set_audio_sample_batch(&probeDummyAudioSampleBatch);
        probeCore->retro_set_input_poll(&probeDummyInputPoll);
        probeCore->retro_set_input_state(&probeDummyInputState);

        std::vector<Variable> vars = Environment::getInstance().getVariables();
        if (vars.empty() && probeCore->retro_init != nullptr) {
            probeCore->retro_init();
            didInit = true;
            vars = Environment::getInstance().getVariables();
        }
        cleanup();
        LOGD("probeVariables: probed %zu variables from %s", vars.size(), soFilePath.c_str());
        return vars;
    } catch (std::exception& e) {
        LOGE("probeVariables failed for %s: %s", soFilePath.c_str(), e.what());
        cleanup();
        return {};
    } catch (...) {
        LOGE("probeVariables failed with unknown error for %s", soFilePath.c_str());
        cleanup();
        return {};
    }
}

std::vector<std::vector<struct Controller>> LibretroDroid::getControllers() {
    return Environment::getInstance().getControllers();
}

void LibretroDroid::setControllerType(unsigned int port, unsigned int type) {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded || !core) {
        return;
    }
    core->retro_set_controller_port_device(port, type);
}

namespace {

struct StateGLContext {
    bool canProceed;
    bool guardGL;
    bool isGLES3;
};

StateGLContext prepareStateContext(const char* opName, const Video* video, int openglESVersion, const VulkanHwRender* vulkanHwRender) {
    if (Environment::getInstance().getHwContextType() == HwContextType::VULKAN) {
        if (vulkanHwRender == nullptr || vulkanHwRender->isSessionFailed()) {
            VKLOGW("state: %s refused, no Vulkan context or session failed", opName);
            return { false, false, false };
        }
        VkLockOrder::beforeCoreCall(opName);
        return { true, false, false };
    }
    const bool useHwAccel = Environment::getInstance().isUseHwAcceleration();
    const bool hasCurrentContext = eglGetCurrentContext() != EGL_NO_CONTEXT;
    if (useHwAccel && !hasCurrentContext) {
        LOGE("Refusing %s on hardware-accelerated core without current EGL context.", opName);
        return { false, false, false };
    }
    const bool guardGL = useHwAccel && hasCurrentContext && video != nullptr && video->isHardwareAccelerated();
    const bool isGLES3 = video != nullptr ? video->isGLES3() : (openglESVersion >= 3);
    return { true, guardGL, isGLES3 };
}

} // namespace

bool LibretroDroid::unserializeState(int8_t *data, size_t size) {
    std::lock_guard<std::mutex> lock(coreLock);
    VkLockOrder::ScopedCoreLock coreLockMark(graphicsApi == GraphicsApi::VULKAN);

    if (!gameLoaded || !core) {
        return false;
    }

    const StateGLContext stateGL = prepareStateContext("unserializeState", video.get(), openglESVersion, vulkanHwRender);
    if (!stateGL.canProceed) {
        return false;
    }

    ScopedGLStateGuard stateGuard(stateGL.guardGL, stateGL.guardGL, stateGL.isGLES3);

    bool ok = core->retro_unserialize(data, size);
    if (ok) {
        rewindBuffer.clear();
        rewinding.store(false, std::memory_order_release);
        hasRewindStates.store(false, std::memory_order_release);
        rewindBufferUsage.store(0.0f, std::memory_order_release);
        dirtyVideo = true;
        if (fpsSync) {
            fpsSync->reset();
        }
        if (audio) {
            audio->setMuted(false);
        }
    }
    return ok;
}

jboolean LibretroDroid::unserializeMemory(unsigned id, int8_t* data, size_t size) {
    std::lock_guard<std::mutex> lock(coreLock);

    if (!gameLoaded || !core) {
        return false;
    }

    size_t memSize = core->retro_get_memory_size(id);
    void* memState = core->retro_get_memory_data(id);

    if (memState == nullptr || memSize == 0) {
        return false;
    }

    if (size > memSize) {
        LOGE("Cannot load memory id=%u: size mismatch (%zu > %zu)", id, size, memSize);
        return false;
    }

    memcpy(memState, data, size);
    return true;
}

std::pair<int8_t*, size_t> LibretroDroid::serializeMemory(unsigned id) {
    std::lock_guard<std::mutex> lock(coreLock);

    if (!gameLoaded || !core) {
        return std::pair(nullptr, 0);
    }

    if (graphicsApi == GraphicsApi::VULKAN && !sramRestored) {
        VKLOGW("serialize memory %u refused: save memory was not restored in this session", id);
        return std::pair(nullptr, 0);
    }

    size_t size = core->retro_get_memory_size(id);
    void* memState = core->retro_get_memory_data(id);
    if (size == 0 || memState == nullptr) {
        return std::pair(nullptr, 0);
    }

    auto* data = new int8_t[size];
    memcpy(data, (int8_t*) memState, size);

    return std::pair(data, size);
}

JNIEXPORT jboolean JNICALL LibretroDroid::unserializeSRAM(int8_t* data, size_t size) {
    return unserializeMemory(RETRO_MEMORY_SAVE_RAM, data, size);
}

std::pair<int8_t*, size_t> LibretroDroid::serializeSRAM() {
    return serializeMemory(RETRO_MEMORY_SAVE_RAM);
}

jboolean LibretroDroid::unserializeRTC(int8_t* data, size_t size) {
    return unserializeMemory(RETRO_MEMORY_RTC, data, size);
}

std::pair<int8_t*, size_t> LibretroDroid::serializeRTC() {
    return serializeMemory(RETRO_MEMORY_RTC);
}

void LibretroDroid::onSurfaceChanged(unsigned int width, unsigned int height) {
    std::lock_guard<std::mutex> lock(coreLock);
    LOGD("Performing libretrodroid onSurfaceChanged");
    if (video) {
        video->updateScreenSize(width, height);
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkVideo->updateScreenSize(width, height);
    }
}

void LibretroDroid::onSurfaceCreated() {
    std::lock_guard<std::mutex> lock(coreLock);
    LOGD("Performing libretrodroid onSurfaceCreated");

    if (!core) {
        return;
    }

    struct retro_system_av_info system_av_info {};
    core->retro_get_system_av_info(&system_av_info);

    video = nullptr;

    Video::RenderingOptions renderingOptions {
        Environment::getInstance().isUseHwAcceleration(),
        system_av_info.geometry.base_width,
        system_av_info.geometry.base_height,
        Environment::getInstance().isUseDepth(),
        Environment::getInstance().isUseStencil(),
        openglESVersion,
        Environment::getInstance().getPixelFormat()
    };

    auto newVideo = new Video(
        renderingOptions,
        fragmentShaderConfig,
        Environment::getInstance().isBottomLeftOrigin(),
        Environment::getInstance().getScreenRotation(),
        skipDuplicateFrames,
        immersiveModeEnabled,
        viewportRect,
        immersiveModeConfig,
        viewportAlignment,
        aspectRatioMode,
        overscanCrop
    );

    video = std::unique_ptr<Video>(newVideo);

    if (Environment::getInstance().getHwContextReset() != nullptr) {
        Environment::getInstance().getHwContextReset()();
    }
}

void LibretroDroid::onMotionEvent(
    unsigned int port,
    unsigned int source,
    float xAxis,
    float yAxis
) {
    LOGV("Received motion event: %d %.2f, %.2f", source, xAxis, yAxis);
    std::lock_guard<std::mutex> lock(inputMutex);
    if (input) {
        input->onMotionEvent(port, source, xAxis, yAxis);
    }
}

void LibretroDroid::onTouchEvent(float xAxis, float yAxis) {
    LOGV("Received touch event: %.2f, %.2f", xAxis, yAxis);
    if (graphicsApi == GraphicsApi::VULKAN) {
        std::unique_lock<std::mutex> lock(coreLock, std::try_to_lock);
        if (!lock.owns_lock()) {
            return;
        }
        std::lock_guard<std::mutex> inputLock(inputMutex);
        if (input && vkVideo) {
            auto [x, y] = vkVideo->getLayout().getRelativePosition(xAxis, yAxis);
            input->onMotionEvent(0, Input::MOTION_SOURCE_POINTER, x, y);
        }
        return;
    }
    std::lock_guard<std::mutex> lock(coreLock);
    std::lock_guard<std::mutex> inputLock(inputMutex);
    if (input && video) {
        auto [x, y] = video->getLayout().getRelativePosition(xAxis, yAxis);
        input->onMotionEvent(0, Input::MOTION_SOURCE_POINTER, x, y);
    }
    if (graphicsApi == GraphicsApi::VULKAN && input && vkVideo) {
        auto [x, y] = vkVideo->getLayout().getRelativePosition(xAxis, yAxis);
        input->onMotionEvent(0, Input::MOTION_SOURCE_POINTER, x, y);
    }
}

void LibretroDroid::onTouchPoints(std::vector<std::pair<float, float>> points) {
    std::lock_guard<std::mutex> inputLock(inputMutex);
    if (input) {
        input->setTouchPoints(std::move(points));
    }
}

void LibretroDroid::resolveTouchPointsLocked() {
    std::lock_guard<std::mutex> inputLock(inputMutex);
    if (!input || !input->hasTouchPoints()) {
        return;
    }
    VideoLayout* layout = nullptr;
    if (graphicsApi == GraphicsApi::VULKAN) {
        if (vkVideo) {
            layout = &vkVideo->getLayout();
        }
    } else if (video) {
        layout = &video->getLayout();
    }
    std::vector<std::pair<float, float>> resolved;
    if (layout != nullptr) {
        for (const auto& point : input->getRawTouchPoints()) {
            auto [x, y] = layout->getRelativePosition(point.first, point.second);
            if (!(x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f)) {
                continue;
            }
            resolved.emplace_back(x, y);
        }
    }
    input->setResolvedTouchPoints(std::move(resolved));
}

void LibretroDroid::setSensorDisplayRotation(int rotation) {
    SensorInterface::setDisplayRotation(rotation);
}

namespace {

unsigned phoneKeyForAndroidKey(int keyCode) {
    if (keyCode >= AKEYCODE_0 && keyCode <= AKEYCODE_9) {
        return RETROK_0 + static_cast<unsigned>(keyCode - AKEYCODE_0);
    }
    if (keyCode == AKEYCODE_STAR) {
        return RETROK_ASTERISK;
    }
    return keyCode == AKEYCODE_POUND ? RETROK_HASH : RETROK_UNKNOWN;
}

}

bool LibretroDroid::sendPhoneKey(unsigned int port, int action, int keyCode) {
    unsigned phoneKey = phoneKeyForAndroidKey(keyCode);
    if (phoneKey == RETROK_UNKNOWN) {
        return false;
    }
    if (port != 0) {
        return true;
    }

    std::lock_guard<std::mutex> lock(coreLock);
    retro_keyboard_event_t callback = Environment::getInstance().getKeyboardCallback();
    if (!usesPhoneKeys.load(std::memory_order_acquire) || !gameLoaded || !core || callback == nullptr) {
        return true;
    }
    {
        std::lock_guard<std::mutex> inputLock(inputMutex);
        if (!input) {
            return true;
        }
    }

    if (action == AKEY_EVENT_ACTION_DOWN && pressedPhoneKeys.insert(phoneKey).second) {
        callback(true, phoneKey, phoneKey, RETROKMOD_NONE);
    } else if (action == AKEY_EVENT_ACTION_UP && pressedPhoneKeys.erase(phoneKey) > 0) {
        callback(false, phoneKey, phoneKey, RETROKMOD_NONE);
    }
    return true;
}

void LibretroDroid::releasePhoneKeysLocked() {
    retro_keyboard_event_t callback = Environment::getInstance().getKeyboardCallback();
    if (!pressedPhoneKeys.empty()) {
        LOGD("Java core: releasing %zu held phone keys", pressedPhoneKeys.size());
    }
    if (gameLoaded && core && callback != nullptr) {
        for (unsigned phoneKey : pressedPhoneKeys) {
            callback(false, phoneKey, phoneKey, RETROKMOD_NONE);
        }
    }
    pressedPhoneKeys.clear();
}

bool LibretroDroid::setCoreText(unsigned int requestId, const std::u16string& text) {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded || !core || setCoreTextFunction == nullptr) {
        LOGW("Java core: text for request %u dropped, no game or no text input", requestId);
        return false;
    }
    bool accepted = setCoreTextFunction(
        requestId,
        reinterpret_cast<const uint16_t*>(text.data()),
        static_cast<int32_t>(text.size())
    );
    if (!accepted) {
        LOGW("Java core: text for request %u not accepted", requestId);
    }
    return accepted;
}

void LibretroDroid::onKeyEvent(unsigned int port, int action, int keyCode) {
    LOGV("Received key event with action (%d) and keycode (%d)", action, keyCode);
    if (usesPhoneKeys.load(std::memory_order_acquire) && sendPhoneKey(port, action, keyCode)) {
        return;
    }
    std::lock_guard<std::mutex> lock(inputMutex);
    if (input) {
        input->onKeyEvent(port, action, keyCode);
    }
}

void LibretroDroid::setDeviceGLESVersion(unsigned int majorVersion, unsigned int minorVersion) {
    deviceGLESMajorVersion = majorVersion;
    deviceGLESMinorVersion = minorVersion;
}

void LibretroDroid::create(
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
) {
    LOGD("Performing libretrodroid create");

    {
        std::lock_guard<std::mutex> latch(teardownMutex);
        if (vulkanSessionOpen || (graphicsApi == GraphicsApi::VULKAN && openGlSessions > 0)) {
            VKLOGW("create: a previous session is still open or tearing down, ERROR_TEARDOWN_PENDING");
            rejectedCreateError.store(ERROR_TEARDOWN_PENDING, std::memory_order_release);
            throw LibretroDroidError("Teardown pending", ERROR_TEARDOWN_PENDING);
        }
        if (graphicsApi == GraphicsApi::VULKAN) {
            vulkanSessionOpen = true;
            vulkanSessionThread = std::this_thread::get_id();
        } else {
            openGlSessions++;
        }
    }

    resetGlobalVariables();

    this->graphicsApi = graphicsApi;
    vkCoreInited = false;
    vkCoreGameLoaded = false;
    vkContextResetCalled = false;
    vkRetroRunCalled = false;
    sramRestored = false;
    vulkanLoadError = 0;
    vulkanCoreCalls = VulkanCoreCallCounts {};
    vulkanTeardownHook = nullptr;
    vulkanHwRender = nullptr;
    vkDeviceLostLogged = false;
    vkCoreBootState = nullptr;
    vkBootWaitStarted = false;
    vkBootTimedOut = false;
    vkBootTimeoutPending.store(false, std::memory_order_release);
    vkVideo = nullptr;
    vkFrameParamsReady = false;

    Environment::getInstance().initialize(systemDir, savesDir, &callback_get_current_framebuffer);
    Environment::getInstance().setGraphicsApi(graphicsApi);
    Environment::getInstance().setHWGLESVersion(
        deviceGLESMajorVersion > 0 ? std::min(GLESVersion, deviceGLESMajorVersion) : GLESVersion,
        GLESVersion >= 3 ? deviceGLESMinorVersion : 0
    );
    Environment::getInstance().setLanguage(language);
    Environment::getInstance().setEnableVirtualFileSystem(enableVirtualFileSystem);
    Environment::getInstance().setEnableMicrophone(enableMicrophone);
    Environment::getInstance().setEnableCoreMessages(enableCoreMessages);
    Environment::getInstance().setEnableSensors(enableSensors);

    openglESVersion = GLESVersion;
    screenRefreshRate = refreshRate;
    skipDuplicateFrames = duplicateFrames;
    immersiveModeEnabled = GLESVersion >= 3 && immersiveModeConfig.has_value();
    this->immersiveModeConfig = immersiveModeConfig.value_or(ImmersiveMode::Config{});
    audioEnabled = true;
    frameSpeed = 1;

    core = std::make_unique<Core>(soFilePath);

    std::for_each(variables.begin(), variables.end(), [&](const Variable& v) {
        Environment::getInstance().setInitialVariable(v.key, v.value);
    });

    core->retro_set_video_refresh(&callback_hw_video_refresh);
    core->retro_set_environment(&Environment::callback_environment);
    core->retro_set_audio_sample(&callback_audio_sample);
    core->retro_set_audio_sample_batch(&callback_set_audio_sample_batch);
    core->retro_set_input_poll(&callback_retro_set_input_poll);
    core->retro_set_input_state(&callback_set_input_state);

    core->retro_init();

    if (graphicsApi == GraphicsApi::VULKAN) {
        vkCoreInited = true;
        vulkanCoreCalls.init++;
        VKLOGI("create: Vulkan mode, retro_init done");
    }

    preferLowLatencyAudio = lowLatencyAudio;

    // HW accelerated cores are only supported on opengles 3.
    if (graphicsApi == GraphicsApi::OPENGL && Environment::getInstance().isUseHwAcceleration() && openglESVersion < 3) {
        core->retro_deinit();
        core = nullptr;
        throw LibretroDroidError("OpenGL ES 3 is required for this Core", ERROR_GL_NOT_COMPATIBLE);
    }

    fragmentShaderConfig = shaderConfig;

    rumble = std::make_unique<Rumble>();
}

void LibretroDroid::loadGameFromPath(const std::string& gamePath) {
    LOGD("Performing libretrodroid loadGameFromPath");
    struct retro_system_info system_info {};
    core->retro_get_system_info(&system_info);

    struct retro_game_info game_info {};
    game_info.path = Utils::cloneToCString(gamePath);
    game_info.meta = nullptr;

    if (system_info.need_fullpath) {
        game_info.data = nullptr;
        game_info.size = 0;
    } else {
        struct Utils::ReadResult file = Utils::readFileAsBytes(gamePath);
        game_info.data = file.data;
        game_info.size = file.size;
    }

    bool result = core->retro_load_game(&game_info);
    if (graphicsApi == GraphicsApi::VULKAN) {
        finishVulkanGameLoad(result);
        return;
    }
    if (!result) {
        LOGE("Cannot load game. Leaving.");
        throw std::runtime_error("Cannot load game");
    }

    afterGameLoad();
}

void LibretroDroid::loadGameFromBytes(const int8_t *data, size_t size) {
    LOGD("Performing libretrodroid loadGameFromBytes");

    struct retro_system_info system_info {};
    core->retro_get_system_info(&system_info);

    struct retro_game_info game_info {};
    game_info.path = nullptr;
    game_info.meta = nullptr;

    if (system_info.need_fullpath) {
        game_info.data = nullptr;
        game_info.size = 0;
    } else {
        game_info.data = data;
        game_info.size = size;
    }

    bool result = core->retro_load_game(&game_info);
    if (graphicsApi == GraphicsApi::VULKAN) {
        finishVulkanGameLoad(result);
        return;
    }
    if (!result) {
        LOGE("Cannot load game. Leaving.");
        throw std::runtime_error("Cannot load game");
    }

    afterGameLoad();
}

void LibretroDroid::loadGameFromVirtualFiles(std::vector<VFSFile> virtualFiles) {
    LOGD("Performing libretrodroid loadGameFromVirtualFiles");
    struct retro_system_info system_info {};
    core->retro_get_system_info(&system_info);

    if (virtualFiles.empty()) {
        LOGE("Calling loadGameFromVirtualFiles without any file.");
        throw std::runtime_error("Calling loadGameFromVirtualFiles without any file.");
    }

    std::string firstFilePath = virtualFiles[0].getFileName();
    int firstFileFD = virtualFiles[0].getFD();

    bool loadUsingVFS = system_info.need_fullpath || virtualFiles.size() > 1;

    struct retro_game_info game_info {};
    game_info.path = Utils::cloneToCString(firstFilePath);
    game_info.meta = nullptr;

    if (loadUsingVFS) {
        VFS::getInstance().initialize(std::move(virtualFiles));
    }

    if (loadUsingVFS) {
        game_info.data = nullptr;
        game_info.size = 0;
    } else {
        struct Utils::ReadResult file = Utils::readFileAsBytes(firstFileFD);
        game_info.data = file.data;
        game_info.size = file.size;
    }

    bool result = core->retro_load_game(&game_info);
    if (graphicsApi == GraphicsApi::VULKAN) {
        finishVulkanGameLoad(result);
        return;
    }
    if (!result) {
        LOGE("Cannot load game. Leaving.");
        throw std::runtime_error("Cannot load game");
    }

    afterGameLoad();
}

void LibretroDroid::destroy() {
    if (graphicsApi == GraphicsApi::VULKAN) {
        std::lock_guard<std::mutex> latch(teardownMutex);
        if (vulkanSessionOpen && vulkanSessionThread != std::this_thread::get_id()) {
            VKLOGW("destroy: ignored, the open Vulkan session belongs to another thread");
            return;
        }
    }

    std::lock_guard<std::mutex> lock(coreLock);

    releasePhoneKeysLocked();
    usesPhoneKeys.store(false, std::memory_order_release);
    setCoreTextFunction = nullptr;

    bool wasGameLoaded = gameLoaded;
    gameLoaded = false;
    LOGD("Performing libretrodroid destroy");
    RetroAchievementsManager::getInstance().onGameUnloading();

    if (graphicsApi == GraphicsApi::VULKAN) {
        destroyVulkanCoreLocked();
    } else if (core) {
        if (Environment::getInstance().getHwContextDestroy() != nullptr) {
            Environment::getInstance().getHwContextDestroy()();
        }
        if (wasGameLoaded) {
            core->retro_unload_game();
        }
        core->retro_deinit();
    }

    RetroAchievementsManager::getInstance().destroy();

    {
        std::lock_guard<std::mutex> inputLock(inputMutex);
        input = nullptr;
    }

    rewindBuffer.clear();
    std::vector<uint8_t>().swap(rewindCaptureScratch);
    std::vector<uint8_t>().swap(rewindRestoreScratch);
    rewinding.store(false, std::memory_order_release);
    hasRewindStates.store(false, std::memory_order_release);
    rewindBufferUsage.store(0.0f, std::memory_order_release);
    suppressInputCallback.store(false, std::memory_order_release);
    suppressAudioCallback = false;
    overscanCrop = { 0.0F, 0.0F, 0.0F, 0.0F };

    video = nullptr;
    if (graphicsApi == GraphicsApi::VULKAN) {
        vkVideo = nullptr;
        vkFrameParamsReady = false;
        if (core && !vkRetroRunCalled) {
            VKLOGW("teardown: step 10 no retro_run in this session, core library kept loaded (D21)");
            retainedVulkanCores.push_back(std::move(core));
        } else if (core) {
            VKLOGI("teardown: step 10 core library closed");
        }
    }
    core = nullptr;
    rumble = nullptr;
    fpsSync = nullptr;
    audio = nullptr;
    singleSampleFrames = 0;

    Environment::getInstance().deinitialize();
    VFS::getInstance().deinitialize();

    if (graphicsApi == GraphicsApi::OPENGL) {
        bool released = false;
        {
            std::lock_guard<std::mutex> latch(teardownMutex);
            if (openGlSessions > 0) {
                openGlSessions--;
                released = openGlSessions == 0;
            }
        }
        if (released) {
            teardownDone.notify_all();
        }
    }

    NativeLog::flush();
}

void LibretroDroid::resume() {
    std::lock_guard<std::mutex> lock(coreLock);
    LOGD("Performing libretrodroid resume");

    {
        std::lock_guard<std::mutex> inputLock(inputMutex);
        input = std::make_unique<Input>();
    }
    SensorInterface::resume();

    if (fpsSync) {
        fpsSync->reset();
    }
    if (audio) {
        audio->start();
    }
    if (video) {
        refreshAspectRatioLocked();
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        refreshVulkanAspectRatioLocked();
    }
}

void LibretroDroid::pause() {
    std::lock_guard<std::mutex> lock(coreLock);
    LOGD("Performing libretrodroid pause");
    rewinding.store(false, std::memory_order_release);
    if (audio) {
        audio->setMuted(false);
        audio->stop();
    }
    singleSampleFrames = 0;

    RetroAchievementsManager::getInstance().idle();

    releasePhoneKeysLocked();
    {
        std::lock_guard<std::mutex> inputLock(inputMutex);
        input = nullptr;
    }
    SensorInterface::pause();
}

void LibretroDroid::step() {
    stepFrame();
}

int64_t LibretroDroid::vulkanFrameWaitNanos() {
    std::lock_guard<std::mutex> lock(coreLock);
    VkLockOrder::ScopedCoreLock coreLockMark(graphicsApi == GraphicsApi::VULKAN);
    if (graphicsApi != GraphicsApi::VULKAN || !fpsSync) {
        return 0;
    }
    if (vkBootWaitStarted && vkCoreBootState != nullptr) {
        return VK_BOOT_POLL_NANOS;
    }
    return static_cast<int64_t>(fpsSync->secondsUntilNextFrame() * 1e9);
}

bool LibretroDroid::vulkanNeedsVsyncPacer() {
    std::lock_guard<std::mutex> lock(coreLock);
    VkLockOrder::ScopedCoreLock coreLockMark(graphicsApi == GraphicsApi::VULKAN);
    if (graphicsApi != GraphicsApi::VULKAN || !fpsSync) {
        return false;
    }
    if (vkBootWaitStarted && vkCoreBootState != nullptr) {
        return false;
    }
    return !fpsSync->isUsingVSync();
}

bool LibretroDroid::stepFrame() {
    std::lock_guard<std::mutex> lock(coreLock);
    VkLockOrder::ScopedCoreLock coreLockMark(graphicsApi == GraphicsApi::VULKAN);

    if (!gameLoaded || !core) {
        return false;
    }

    if (Environment::getInstance().isCoreShutdownRequested()) {
        return false;
    }

    if (graphicsApi == GraphicsApi::VULKAN && !canStepVulkanLocked()) {
        return false;
    }

    if (graphicsApi == GraphicsApi::VULKAN && vulkanCoreBootingLocked()) {
        return false;
    }

    LOGV("Stepping into retro_run()");

    resolveTouchPointsLocked();

    unsigned frames = 1;
    if (fpsSync) {
        unsigned requestedFrames = fpsSync->advanceFrames();

        // If the application runs too slow it's better to just skip those frames.
        frames = std::min(requestedFrames, 2u);

        if (fpsSync->consumeTimingChanged() && audio) {
            double inputSampleRate = currentCoreSampleRate * fpsSync->getTimeStretchFactor();
            audio->updateTiming(inputSampleRate, currentContentFps, false);
            updateAudioSampleRateMultiplier();
        }
    }

#ifndef NDEBUG
    if (graphicsApi == GraphicsApi::VULKAN && vulkanHwRender != nullptr && vulkanHwRender->debugForceTwoFrames()) {
        frames = 2;
    }
#endif

    bool isCurrentlyRewinding =
        rewinding.load(std::memory_order_acquire) &&
        rewindBuffer.isEnabled() &&
        !RetroAchievementsManager::getInstance().isHardcoreEnabled();

    bool renderedDuplicateRewindFrame = false;
    if (isCurrentlyRewinding && rewindBuffer.canPop()) {
        if (audio) {
            audio->setMuted(true);
        }
        bool popped = false;
        if (frames > 0) {
            popped = rewindBuffer.stepBackward(
                frames,
                rewindSpeed.load(std::memory_order_acquire),
                rewindRestoreScratch
            );
        }
        if (popped) {
            const StateGLContext stateGL = prepareStateContext("rewind_unserialize", video.get(), openglESVersion, vulkanHwRender);
            bool restored = false;
            if (stateGL.canProceed) {
                ScopedGLStateGuard stateGuard(stateGL.guardGL, stateGL.guardGL, stateGL.isGLES3);
                restored = core->retro_unserialize(rewindRestoreScratch.data(), rewindRestoreScratch.size());
            }
            if (restored) {
                suppressInputCallback.store(true, std::memory_order_release);
                suppressAudioCallback = true;
                singleSampleFrames = 0;
                if (graphicsApi == GraphicsApi::VULKAN) {
                    runVulkanCoreFrame(true);
                } else {
                    core->retro_run();
                }
                singleSampleFrames = 0;
                suppressAudioCallback = false;
                suppressInputCallback.store(false, std::memory_order_release);
            } else {
                rewindBuffer.clear();
                rewinding.store(false, std::memory_order_release);
                if (audio) {
                    audio->setMuted(false);
                }
                renderedDuplicateRewindFrame = true;
            }
        } else {
            renderedDuplicateRewindFrame = true;
        }
        if (!rewindBuffer.canPop()) {
            rewinding.store(false, std::memory_order_release);
            if (audio) {
                audio->setMuted(false);
            }
        }
    } else {
        if (rewinding.load(std::memory_order_acquire)) {
            rewinding.store(false, std::memory_order_release);
        }
        if (audio) {
            audio->setMuted(false);
        }
        if (reportsFastForward) {
            Environment::getInstance().setFastForwardRate(
                frameSpeed > 1 ? static_cast<float>(currentContentFps * frameSpeed) : 0.0f
            );
        }
        for (size_t i = 0; i < frames * frameSpeed; i++) {
            if (graphicsApi == GraphicsApi::VULKAN) {
                runVulkanCoreFrame(i + 1 == frames * frameSpeed);
            } else {
                core->retro_run();
            }
            RetroAchievementsManager::getInstance().doFrame();
        }
        flushSingleAudioSamples();

        if (rewindBuffer.isEnabled() && !RetroAchievementsManager::getInstance().isHardcoreEnabled() &&
            rewindBuffer.isCaptureDue()) {
            size_t serializeSize = core->retro_serialize_size();
            if (rewindBuffer.shouldCaptureNextFrame(serializeSize)) {
                if (rewindCaptureScratch.size() != serializeSize) {
                    rewindCaptureScratch.resize(serializeSize);
                }
                const StateGLContext stateGL = prepareStateContext("rewind_serialize", video.get(), openglESVersion, vulkanHwRender);
                if (stateGL.canProceed) {
                    ScopedGLStateGuard stateGuard(stateGL.guardGL, stateGL.guardGL, stateGL.isGLES3);
                    if (core->retro_serialize(rewindCaptureScratch.data(), serializeSize)) {
                        rewindBuffer.captureState(serializeSize, rewindCaptureScratch.data());
                    }
                }
            }
        }
    }
    hasRewindStates.store(rewindBuffer.canPop(), std::memory_order_release);
    rewindBufferUsage.store(rewindBuffer.getUsageRatio(), std::memory_order_release);

    if (geometryUpdatesCarryTiming && Environment::getInstance().isGameGeometryUpdated()) {
        struct retro_system_av_info av_info {};
        core->retro_get_system_av_info(&av_info);
        Environment::getInstance().handle_callback_environment(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &av_info);
    }

    if (Environment::getInstance().isSystemAVTimingUpdated()) {
        double newFps = Environment::getInstance().getSystemAVTimingFps();
        double newSampleRate = Environment::getInstance().getSystemAVTimingSampleRate();
        Environment::getInstance().clearSystemAVTimingUpdated();

        struct retro_system_av_info av_info {};
        core->retro_get_system_av_info(&av_info);
        defaultAspectRatio = findDefaultAspectRatio(av_info);

        if (std::abs(newFps - currentContentFps) > 1e-4 ||
            std::abs(newSampleRate - currentCoreSampleRate) > 0.5) {
            bool sampleRateChanged = std::abs(newSampleRate - currentCoreSampleRate) > 0.5;
            currentContentFps = newFps;
            currentCoreSampleRate = newSampleRate;
            fpsSync = std::make_unique<FPSSync>(currentContentFps, screenRefreshRate);
            if (audio) {
                double inputSampleRate = currentCoreSampleRate * fpsSync->getTimeStretchFactor();
                audio->updateTiming(inputSampleRate, currentContentFps, sampleRateChanged);
            }
        }
    }

    if (video && (frames == 0 || renderedDuplicateRewindFrame || !video->rendersInVideoCallback())) {
        video->renderFrame(frames == 0 || renderedDuplicateRewindFrame);
    }

    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkFrameParams = vkVideo->frameParams();
        vkFrameParamsReady = true;
    }

    if (fpsSync) {
        fpsSync->wait();
    }

    if (rumble && rumbleEnabled) {
        rumble->fetchFromEnvironment();
    }

    // Some games override the core geometry at runtime. These fields get updated in retro_run().
    if (video && Environment::getInstance().isGameGeometryUpdated()) {
        Environment::getInstance().clearGameGeometryUpdated();

        video->updateRendererSize(
            Environment::getInstance().getGameGeometryWidth(),
            Environment::getInstance().getGameGeometryHeight()
        );

        dirtyVideo = true;
    }

    if (video && Environment::getInstance().isScreenRotationUpdated()) {
        Environment::getInstance().clearScreenRotationUpdated();

        video->updateRotation(Environment::getInstance().getScreenRotation());
        dirtyVideo = true;
    }

    if (graphicsApi == GraphicsApi::VULKAN && vkVideo && Environment::getInstance().isGameGeometryUpdated()) {
        Environment::getInstance().clearGameGeometryUpdated();
        vkVideo->updateRendererSize(
            Environment::getInstance().getGameGeometryWidth(),
            Environment::getInstance().getGameGeometryHeight()
        );
        dirtyVideo = true;
    }

    if (graphicsApi == GraphicsApi::VULKAN && vkVideo && Environment::getInstance().isScreenRotationUpdated()) {
        Environment::getInstance().clearScreenRotationUpdated();
        vkVideo->updateRotation(Environment::getInstance().getScreenRotation());
        dirtyVideo = true;
    }

    return frames > 0;
}

float LibretroDroid::getAspectRatio() {
    float gameAspectRatio = Environment::getInstance().retrieveGameSpecificAspectRatio();
    return gameAspectRatio > 0 ? gameAspectRatio : defaultAspectRatio;
}

float LibretroDroid::getDisplayAspectRatio() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded || !core) {
        return 0.0F;
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        return vkVideo->getLayout().getDisplayAspectRatio();
    }
    return video ? video->getLayout().getDisplayAspectRatio() : getAspectRatio();
}

std::array<float, 4> LibretroDroid::getRenderedViewportBounds() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (video) {
        return video->getLayout().getRenderedViewportBounds();
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        return vkVideo->getLayout().getRenderedViewportBounds();
    }
    return {
        viewportRect.getX(),
        viewportRect.getY(),
        viewportRect.getX() + viewportRect.getWidth(),
        viewportRect.getY() + viewportRect.getHeight(),
    };
}

void LibretroDroid::refreshAspectRatio() {
    std::lock_guard<std::mutex> lock(coreLock);
    refreshAspectRatioLocked();
}

void LibretroDroid::refreshAspectRatioLocked() {
    if (video) {
        video->updateAspectRatio(getAspectRatio());
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        refreshVulkanAspectRatioLocked();
    }
}

void LibretroDroid::refreshVulkanAspectRatioLocked() {
    if (vkVideo) {
        vkVideo->updateAspectRatio(getAspectRatio());
    }
}

void* LibretroDroid::getCoreMemoryData(unsigned id) {
    if (!gameLoaded || !core) return nullptr;
    return core->retro_get_memory_data(id);
}

size_t LibretroDroid::getCoreMemorySize(unsigned id) {
    if (!gameLoaded || !core) return 0;
    return core->retro_get_memory_size(id);
}

void LibretroDroid::setRumbleEnabled(bool enabled) {
    rumbleEnabled = enabled;
}

bool LibretroDroid::isRumbleEnabled() const {
    return rumbleEnabled;
}

void LibretroDroid::setFrameSpeed(unsigned int speed) {
    frameSpeed = speed;
    updateAudioSampleRateMultiplier();
}

void LibretroDroid::configureRewind(bool enabled, int maxMemoryMB, int intervalFrames, int maxSingleStateMB) {
    std::lock_guard<std::mutex> lock(coreLock);
    size_t maxBytes = static_cast<size_t>(std::max(maxMemoryMB, 4)) * 1024u * 1024u;
    size_t maxStateBytes = static_cast<size_t>(std::max(maxSingleStateMB, 1)) * 1024u * 1024u;
    unsigned int interval = static_cast<unsigned int>(std::max(intervalFrames, 1));
    bool effectiveEnabled = enabled && !RetroAchievementsManager::getInstance().isHardcoreEnabled();
    rewindBuffer.configure(effectiveEnabled, maxBytes, interval, maxStateBytes);
    if (!effectiveEnabled) {
        rewinding.store(false, std::memory_order_release);
        if (audio) {
            audio->setMuted(false);
        }
    }
    hasRewindStates.store(rewindBuffer.canPop(), std::memory_order_release);
    rewindBufferUsage.store(rewindBuffer.getUsageRatio(), std::memory_order_release);
}

void LibretroDroid::setRewinding(bool active, unsigned int speed) {
    rewindSpeed.store(std::max(speed, 1u), std::memory_order_release);
    bool canEngage =
        active &&
        rewindBuffer.isEnabled() &&
        hasRewindStates.load(std::memory_order_acquire) &&
        !RetroAchievementsManager::getInstance().isHardcoreEnabled();
    rewinding.store(canEngage, std::memory_order_release);
}

bool LibretroDroid::isRewinding() const {
    return rewinding.load(std::memory_order_acquire);
}

bool LibretroDroid::canRewind() const {
    return rewindBuffer.isEnabled() &&
        hasRewindStates.load(std::memory_order_acquire) &&
        !RetroAchievementsManager::getInstance().isHardcoreEnabled();
}

float LibretroDroid::getRewindBufferUsage() const {
    return rewindBufferUsage.load(std::memory_order_acquire);
}

void LibretroDroid::clearRewindBuffer() {
    std::lock_guard<std::mutex> lock(coreLock);
    rewindBuffer.clear();
    rewinding.store(false, std::memory_order_release);
    hasRewindStates.store(false, std::memory_order_release);
    rewindBufferUsage.store(0.0f, std::memory_order_release);
    if (fpsSync) {
        fpsSync->reset();
    }
    if (audio) {
        audio->setMuted(false);
    }
}

void LibretroDroid::setAudioEnabled(bool enabled) {
    audioEnabled = enabled;
}

void LibretroDroid::updateRefreshRate(float refreshRate) {
    std::lock_guard<std::mutex> lock(coreLock);
    if (refreshRate <= 0.0f || std::abs(refreshRate - screenRefreshRate) < 0.5f) {
        return;
    }
    screenRefreshRate = refreshRate;
    if (gameLoaded) {
        fpsSync = std::make_unique<FPSSync>(currentContentFps, screenRefreshRate);
        if (audio) {
            double inputSampleRate = currentCoreSampleRate * fpsSync->getTimeStretchFactor();
            audio->updateTiming(inputSampleRate, currentContentFps, false);
            updateAudioSampleRateMultiplier();
        }
    }
}

void LibretroDroid::setShaderConfig(ShaderManager::Config shaderConfig) {
    std::lock_guard<std::mutex> lock(coreLock);
    fragmentShaderConfig = std::move(shaderConfig);
    if (video) {
        video->updateShaderType(fragmentShaderConfig);
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkVideo->updateShaderType(fragmentShaderConfig);
    }
}

void LibretroDroid::handleVideoRefresh(
    const void *data,
    unsigned int width,
    unsigned int height,
    size_t pitch
) {
    if (graphicsApi == GraphicsApi::VULKAN) {
        bool valid = data == RETRO_HW_FRAME_BUFFER_VALID;
        if (valid && width > 0 && height > 0) {
            uniqueFrameCount.fetch_add(1, std::memory_order_relaxed);
        }
        if (vulkanHwRender != nullptr) {
            vulkanHwRender->onVideoRefresh(valid, data != nullptr && !valid, width, height);
        }
        return;
    }
    if (data != nullptr && width > 0 && height > 0) {
        uniqueFrameCount.fetch_add(1, std::memory_order_relaxed);
    }
    if (video) {
        video->onNewFrame(data, width, height, pitch);

        if (video->rendersInVideoCallback()) {
            video->renderFrame();
        }
    }
}

size_t LibretroDroid::handleAudioCallback(const int16_t *data, size_t frames) {
    if (suppressAudioCallback) {
        return frames;
    }
    if (audio && audioEnabled) {
        audio->write(data, frames);
    }
    return frames;
}

int16_t LibretroDroid::handleSetInputState(
    unsigned int port,
    unsigned int device,
    unsigned int index,
    unsigned int id
) {
    std::lock_guard<std::mutex> lock(inputMutex);
    if (input && !suppressInputCallback.load(std::memory_order_acquire)) {
#ifndef NDEBUG
        if (graphicsApi == GraphicsApi::VULKAN && vulkanHwRender != nullptr) {
            vulkanHwRender->debugMarkInputRead();
        }
#endif
        if (buttonsReadAsAnalog && device == RETRO_DEVICE_ANALOG && index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) {
            return input->getInputState(port, RETRO_DEVICE_JOYPAD, 0, id) != 0 ? Input::MAX_RANGE_MOTION : 0;
        }
        return input->getInputState(port, device, index, id);
    }
    return 0;
}

uintptr_t LibretroDroid::handleGetCurrentFrameBuffer() {
    if (video) {
        return video->getCurrentFramebuffer();
    }
    return 0;
}

void LibretroDroid::reset() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded || !core) {
        return;
    }

    releasePhoneKeysLocked();
    core->retro_reset();
    RetroAchievementsManager::getInstance().reset();
    rewindBuffer.clear();
    rewinding.store(false, std::memory_order_release);
    hasRewindStates.store(false, std::memory_order_release);
    rewindBufferUsage.store(0.0f, std::memory_order_release);
    if (fpsSync) {
        fpsSync->reset();
    }
    if (audio) {
        audio->setMuted(false);
    }
}

bool LibretroDroid::canSerializeState() {
    std::lock_guard<std::mutex> lock(coreLock);

    if (!gameLoaded || !core) {
        return false;
    }

    return core->retro_serialize_size() > 0;
}

std::pair<int8_t*, size_t> LibretroDroid::serializeState() {
    std::lock_guard<std::mutex> lock(coreLock);
    VkLockOrder::ScopedCoreLock coreLockMark(graphicsApi == GraphicsApi::VULKAN);

    if (!gameLoaded || !core) {
        return std::pair(nullptr, 0);
    }

    const StateGLContext stateGL = prepareStateContext("serializeState", video.get(), openglESVersion, vulkanHwRender);
    if (!stateGL.canProceed) {
        return std::pair(nullptr, 0);
    }

    ScopedGLStateGuard stateGuard(stateGL.guardGL, stateGL.guardGL, stateGL.isGLES3);

    size_t size = core->retro_serialize_size();
    if (size == 0) {
        return std::pair(nullptr, 0);
    }

    auto data = new int8_t[size];
    if (!core->retro_serialize(data, size)) {
        delete[] data;
        return std::pair(nullptr, 0);
    }

    return std::pair(data, size);
}

void LibretroDroid::resetCheat() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded || !core) {
        return;
    }

    core->retro_cheat_reset();
}

void LibretroDroid::setCheat(unsigned index, bool enabled, const std::string& code) {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!gameLoaded || !core) {
        return;
    }

    core->retro_cheat_set(index, enabled, Utils::cloneToCString(code));
}

bool LibretroDroid::requiresVideoRefresh() const {
    return dirtyVideo;
}

void LibretroDroid::clearRequiresVideoRefresh() {
    dirtyVideo = false;
}

namespace {

const char* const DOLPHIN_LIBRARY_NAME = "dolphin-emu";
const char* const DOSBOX_PURE_LIBRARY_NAME = "DOSBox-pure";
const char* const NANO_J2ME_LIBRARY_NAME = "nano_j2me";
const double DOLPHIN_MAX_FIELD_RATE = 60.0;
const char* const CORE_EVENT_SETTER_SYMBOL = "retro_armsx2_set_frame_callback";
const char* const CORE_TEXT_SETTER_SYMBOL = "nano_j2me_set_text";

}

void LibretroDroid::afterGameLoad() {
    struct retro_system_info identityInfo {};
    core->retro_get_system_info(&identityInfo);
    std::string identityName = identityInfo.library_name != nullptr ? identityInfo.library_name : "";
    bool isDolphin = identityName == DOLPHIN_LIBRARY_NAME;
    geometryUpdatesCarryTiming = isDolphin;
    buttonsReadAsAnalog = isDolphin;
    bool isNanoJ2me = identityName == NANO_J2ME_LIBRARY_NAME;
    usesPhoneKeys.store(isNanoJ2me, std::memory_order_release);
    reportsFastForward = identityName == DOSBOX_PURE_LIBRARY_NAME || isNanoJ2me;
    Environment::getInstance().setAnswersFastForwarding(isNanoJ2me);
    setCoreTextFunction = isNanoJ2me
        ? reinterpret_cast<decltype(setCoreTextFunction)>(core->findSymbol(CORE_TEXT_SETTER_SYMBOL))
        : nullptr;
    Environment::getInstance().setAnswersTextRequests(setCoreTextFunction != nullptr);
    if (isNanoJ2me) {
        LOGI(
            "Java core: phone keys %s, text input %s",
            Environment::getInstance().getKeyboardCallback() != nullptr ? "on" : "missing",
            setCoreTextFunction != nullptr ? "on" : "missing"
        );
    }

    struct retro_system_av_info system_av_info {};
    core->retro_get_system_av_info(&system_av_info);
    Environment::getInstance().clearSystemAVTimingUpdated();

    currentContentFps = system_av_info.timing.fps;
    currentCoreSampleRate = system_av_info.timing.sample_rate;

    fpsSync = std::make_unique<FPSSync>(currentContentFps, screenRefreshRate);

    double inputSampleRate = currentCoreSampleRate * fpsSync->getTimeStretchFactor();

    audio = std::make_unique<Audio>(
        inputSampleRate,
        geometryUpdatesCarryTiming ? std::min(currentContentFps, DOLPHIN_MAX_FIELD_RATE) : currentContentFps,
        preferLowLatencyAudio
    );

    updateAudioSampleRateMultiplier();

    defaultAspectRatio = findDefaultAspectRatio(system_av_info);
    gameLoaded = true;
    RetroAchievementsManager::getInstance().onGameLoadedInCore(
        reinterpret_cast<RetroAchievementsManager::CoreEventSetter>(core->findSymbol(CORE_EVENT_SETTER_SYMBOL))
    );

    std::string identityVersion = identityInfo.library_version != nullptr ? identityInfo.library_version : "";
    std::string identityPath = CoreIdentity::loadedLibraryPath(
        reinterpret_cast<const void*>(core->retro_get_system_info),
        ""
    );
    {
        std::lock_guard<std::mutex> lock(identityMutex);
        coreLibraryName = identityName;
        coreLibraryVersion = identityVersion;
        coreLibraryPath = identityPath;
        coreFileIdentity.clear();
    }
    CoreIdentity::logNameVersion(identityName, identityVersion);
    if (CoreIdentity::fileIdentityEnabled()) {
        CoreIdentity::logFileIdentityAsync(identityPath);
    }
}

namespace {

const char* const CORE_BOOT_STATE_SYMBOL = "_Z16PSP_GetBootStatev";
const int CORE_BOOT_STATE_BOOTING = 1;
const long long CORE_BOOT_WAIT_MS = 30000;

const char* hwContextTypeName(HwContextType type) {
    switch (type) {
        case HwContextType::VULKAN:
            return "vulkan";
        case HwContextType::OPENGL:
            return "opengl";
        default:
            return "none";
    }
}

const char* yesNoText(bool value) {
    return value ? "yes" : "no";
}

std::string describeRestore(const std::vector<int8_t>* bytes, bool restored) {
    if (bytes == nullptr) {
        return "none";
    }
    return std::to_string(bytes->size()) + " bytes " + (restored ? "ok" : "failed");
}

}

void LibretroDroid::finishVulkanGameLoad(bool loaded) {
    vulkanCoreCalls.loadGame++;
    Environment& environment = Environment::getInstance();
    if (loaded) {
        vkCoreGameLoaded = true;
    }

    bool hookFail = false;
#ifndef NDEBUG
    hookFail = loaded && environment.isRequestedVulkan() && VkProbe::debugHooks().forceLoadFail;
    if (hookFail) {
        VKLOGW("load: debug hook loadfail, treating a successful load as failed");
    }
#endif

    if (!loaded || hookFail) {
        if (environment.isRequestedVulkan() || environment.isApiMismatch()) {
            VKLOGE(
                "load: retro_load_game failed, requestedVulkan=%s apiMismatch=%s -> ERROR_GRAPHICS_API_MISMATCH",
                yesNoText(environment.isRequestedVulkan()),
                yesNoText(environment.isApiMismatch())
            );
            vulkanLoadError = ERROR_GRAPHICS_API_MISMATCH;
            throw LibretroDroidError("Vulkan-specific load failure", ERROR_GRAPHICS_API_MISMATCH);
        }
        VKLOGE("load: retro_load_game failed -> ERROR_LOAD_GAME");
        vulkanLoadError = ERROR_LOAD_GAME;
        throw LibretroDroidError("Cannot load game", ERROR_LOAD_GAME);
    }

    HwContextType hwContextType = environment.getHwContextType();
    if (hwContextType != HwContextType::VULKAN) {
        VKLOGE(
            "load: core did not select Vulkan, hw context %s, apiMismatch=%s -> ERROR_GRAPHICS_API_MISMATCH",
            hwContextTypeName(hwContextType),
            yesNoText(environment.isApiMismatch())
        );
        vulkanLoadError = ERROR_GRAPHICS_API_MISMATCH;
        throw LibretroDroidError("Core did not select Vulkan", ERROR_GRAPHICS_API_MISMATCH);
    }

    const auto* negotiation = environment.getNegotiationInterface();
    if (negotiation != nullptr) {
        VKLOGI("load: core selected Vulkan, negotiation interface version %u", negotiation->interface_version);
    } else {
        VKLOGI("load: core selected Vulkan, no negotiation interface");
    }

    vkCoreBootState = reinterpret_cast<int (*)()>(core->findSymbol(CORE_BOOT_STATE_SYMBOL));

    afterGameLoad();
}

int LibretroDroid::takeVulkanLoadError() {
    int error = vulkanLoadError;
    vulkanLoadError = 0;
    return error;
}

void LibretroDroid::setVulkanTeardownHook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(coreLock);
    vulkanTeardownHook = std::move(hook);
}

bool LibretroDroid::takeVulkanBootTimeout() {
    return vkBootTimeoutPending.exchange(false, std::memory_order_acq_rel);
}

bool LibretroDroid::vulkanCoreBootingLocked() {
    if (vkBootTimedOut) {
        return true;
    }
    if (vkCoreBootState == nullptr) {
        return false;
    }
    auto finishBoot = [&](int finishedState) {
        if (vkBootWaitStarted) {
            long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - vkBootWaitStart
            ).count();
            VKLOGI("boot: core boot finished (state %d) after %lld ms, starting retro_run", finishedState, elapsedMs);
            if (fpsSync) {
                fpsSync->reset();
            }
        } else {
            VKLOGI("boot: core boot already finished (state %d), no wait", finishedState);
        }
        vkCoreBootState = nullptr;
        vkBootWaitStarted = false;
    };

    int state = vkCoreBootState();
    auto now = std::chrono::steady_clock::now();
    long long waitedMs = vkBootWaitStarted
        ? std::chrono::duration_cast<std::chrono::milliseconds>(now - vkBootWaitStart).count()
        : 0;
    if (state != CORE_BOOT_STATE_BOOTING) {
        finishBoot(state);
        return false;
    }
    if (!vkBootWaitStarted) {
        vkBootWaitStarted = true;
        vkBootWaitStart = now;
        VKLOGI("boot: core still booting, pumping retro_run until the boot finishes (max %lld ms)", CORE_BOOT_WAIT_MS);
    } else if (waitedMs >= CORE_BOOT_WAIT_MS) {
        VKLOGE("boot: core still booting after %lld ms, giving up -> ERROR_VULKAN_INIT", waitedMs);
        vkCoreBootState = nullptr;
        vkBootWaitStarted = false;
        vkBootTimedOut = true;
        vkBootTimeoutPending.store(true, std::memory_order_release);
        return true;
    }

    runVulkanCoreFrame(false);
    if (vkCoreBootState != nullptr) {
        int postState = vkCoreBootState();
        if (postState != CORE_BOOT_STATE_BOOTING) {
            finishBoot(postState);
        }
    }
    return true;
}

int LibretroDroid::takeRejectedCreateError() {
    return rejectedCreateError.exchange(0, std::memory_order_acq_rel);
}

bool LibretroDroid::awaitVulkanTeardown(int64_t timeoutMs) {
    std::unique_lock<std::mutex> latch(teardownMutex);
    return teardownDone.wait_for(
        latch,
        std::chrono::milliseconds(std::max<int64_t>(timeoutMs, 0)),
        [this]() { return !vulkanSessionOpen && openGlSessions == 0; }
    );
}

bool LibretroDroid::ownsVulkanSession() {
    std::lock_guard<std::mutex> latch(teardownMutex);
    return vulkanSessionOpen && vulkanSessionThread == std::this_thread::get_id();
}

void LibretroDroid::endVulkanSession() {
    {
        std::lock_guard<std::mutex> latch(teardownMutex);
        if (!vulkanSessionOpen || vulkanSessionThread != std::this_thread::get_id()) {
            return;
        }
        vulkanSessionOpen = false;
        vulkanSessionThread = std::thread::id();
    }
    teardownDone.notify_all();
    VKLOGI("teardown: done, teardown latch released");
}

void LibretroDroid::vkRestoreSaveMemory(std::vector<int8_t>* sram, std::vector<int8_t>* rtc) {
    if (graphicsApi != GraphicsApi::VULKAN || !gameLoaded) {
        VKLOGE("load: save memory restore skipped, no Vulkan game loaded");
        return;
    }
    bool sramOk = sram != nullptr && unserializeSRAM(sram->data(), sram->size());
    bool rtcOk = rtc != nullptr && unserializeRTC(rtc->data(), rtc->size());
    {
        std::lock_guard<std::mutex> lock(coreLock);
        sramRestored = true;
    }
    VKLOGI(
        "load: SRAM restore %s, RTC restore %s, sramRestored=yes, before context creation",
        describeRestore(sram, sramOk).c_str(),
        describeRestore(rtc, rtcOk).c_str()
    );
}

void LibretroDroid::vkContextReset(VulkanHwRender* hwRender) {
    std::lock_guard<std::mutex> lock(coreLock);
    VkLockOrder::ScopedCoreLock coreLockMark(true);
    if (graphicsApi != GraphicsApi::VULKAN || hwRender == nullptr || !vkCoreGameLoaded || !gameLoaded) {
        VKLOGE("context: context_reset skipped, no Vulkan game or no HW render interface");
        return;
    }
    if (vkContextResetCalled) {
        return;
    }
    vulkanHwRender = hwRender;
#ifndef NDEBUG
    if (hwRender->debugFrameSpeed() > 1) {
        setFrameSpeed(hwRender->debugFrameSpeed());
        VKLOGW("context: debug hook sets frame speed %u", hwRender->debugFrameSpeed());
    }
#endif
    if (!vkVideo) {
        vkVideo = std::make_unique<VkVideo>(
            fragmentShaderConfig,
            Environment::getInstance().getScreenRotation(),
            viewportRect,
            viewportAlignment,
            aspectRatioMode,
            overscanCrop,
            immersiveModeEnabled,
            immersiveModeConfig
        );
        refreshVulkanAspectRatioLocked();
    }
    Environment::getInstance().setVulkanHwRenderInterface(hwRender->hwRenderInterface());
    vkContextResetCalled = true;
    vulkanCoreCalls.contextReset++;
    auto contextReset = Environment::getInstance().getHwContextReset();
    if (contextReset == nullptr) {
        VKLOGW("context: core has no context_reset");
        return;
    }
    VKLOGI("context: calling core context_reset");
    VkLockOrder::beforeCoreCall("context_reset");
    contextReset();
    VKLOGI("context: core context_reset returned");
}

bool LibretroDroid::canStepVulkanLocked() {
    if (!vkContextResetCalled || vulkanHwRender == nullptr) {
        return false;
    }
    if (vulkanHwRender->isSessionFailed()) {
        if (!vkDeviceLostLogged) {
            vkDeviceLostLogged = true;
            VKLOGE("step: session failed (%s), core frames stopped", vulkanHwRender->sessionFailureReason());
        }
        return false;
    }
    return true;
}

void LibretroDroid::runVulkanCoreFrame(bool presentLast) {
    if (vulkanHwRender == nullptr || !vulkanHwRender->beginSlot()) {
        return;
    }
    VkLockOrder::beforeCoreCall("retro_run");
    vkRetroRunCalled = true;
    core->retro_run();
    vulkanHwRender->endSlot(presentLast);
}

bool LibretroDroid::takeVulkanFrameParams(VkVideoFrameParams& out) {
    std::lock_guard<std::mutex> lock(coreLock);
    if (graphicsApi != GraphicsApi::VULKAN || !vkFrameParamsReady) {
        return false;
    }
    out = vkFrameParams;
    vkFrameParamsReady = false;
    return true;
}

void LibretroDroid::destroyVulkanCoreLocked() {
    VkLockOrder::ScopedCoreLock coreLockMark(true);
    VKLOGI("teardown: step 1 loop left, coreLock held");
    if (vulkanHwRender != nullptr) {
        vulkanHwRender->quiesce();
    }
    auto contextDestroy = Environment::getInstance().getHwContextDestroy();
    if (vkContextResetCalled && contextDestroy != nullptr) {
        VKLOGI("teardown: step 3 context_destroy");
        VkLockOrder::beforeCoreCall("context_destroy");
        contextDestroy();
        vulkanCoreCalls.contextDestroy++;
    }
    vkContextResetCalled = false;
    Environment::getInstance().setVulkanHwRenderInterface(nullptr);

    if (vkCoreGameLoaded) {
        VKLOGI("teardown: step 4 retro_unload_game");
        core->retro_unload_game();
        vulkanCoreCalls.unloadGame++;
        vkCoreGameLoaded = false;
    }

    if (vkCoreInited) {
        VKLOGI("teardown: step 5 retro_deinit");
        core->retro_deinit();
        vulkanCoreCalls.deinit++;
        vkCoreInited = false;
    }

    vulkanHwRender = nullptr;

    if (vulkanTeardownHook) {
        std::function<void()> hook = std::move(vulkanTeardownHook);
        vulkanTeardownHook = nullptr;
        hook();
    }

#ifndef NDEBUG
    VKLOGI(
        "teardown: core calls retro_init=%d retro_load_game=%d context_reset=%d context_destroy=%d "
        "retro_unload_game=%d retro_deinit=%d",
        vulkanCoreCalls.init,
        vulkanCoreCalls.loadGame,
        vulkanCoreCalls.contextReset,
        vulkanCoreCalls.contextDestroy,
        vulkanCoreCalls.unloadGame,
        vulkanCoreCalls.deinit
    );
    if (vulkanCoreCalls.init > 1 || vulkanCoreCalls.loadGame > 1 || vulkanCoreCalls.unloadGame > 1 ||
        vulkanCoreCalls.deinit > 1 || vulkanCoreCalls.contextReset > 1 || vulkanCoreCalls.contextDestroy > 1) {
        VKLOGE("teardown: a core entry point was called more than once in this session");
    }
#endif
}

std::string LibretroDroid::coreIdentity() {
    std::string name;
    std::string version;
    std::string path;
    std::string fileIdentity;
    {
        std::lock_guard<std::mutex> lock(identityMutex);
        if (coreLibraryName.empty() && coreLibraryPath.empty()) {
            return "";
        }
        name = coreLibraryName;
        version = coreLibraryVersion;
        path = coreLibraryPath;
        fileIdentity = coreFileIdentity;
    }
    if (fileIdentity.empty()) {
        fileIdentity = CoreIdentity::describeFile(path);
        std::lock_guard<std::mutex> lock(identityMutex);
        if (coreLibraryPath == path) {
            coreFileIdentity = fileIdentity;
        }
    }
    return name + " " + version + " | " + fileIdentity;
}

float LibretroDroid::findDefaultAspectRatio(const retro_system_av_info& system_av_info) {
    float result = system_av_info.geometry.aspect_ratio;
    if (result <= 0 && system_av_info.geometry.base_height > 0) {
        result =
            (float) system_av_info.geometry.base_width / (float) system_av_info.geometry.base_height;
    }
    return result;
}

void LibretroDroid::handleRumbleUpdates(const std::function<void(int, float, float)> &handler) {
    if (rumble && rumbleEnabled) {
        rumble->handleRumbleUpdates(handler);
    }
}

void LibretroDroid::setViewport(Rect viewportRect) {
    std::lock_guard<std::mutex> lock(coreLock);
    this->viewportRect = viewportRect;

    if (video != nullptr) {
        video->updateViewportSize(viewportRect);
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkVideo->updateViewportSize(viewportRect);
    }
}

void LibretroDroid::setViewportAlignment(unsigned int viewportAlignment) {
    std::lock_guard<std::mutex> lock(coreLock);
    this->viewportAlignment = viewportAlignment;

    if (video) {
        this->video->updateViewportAlignment(viewportAlignment);
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkVideo->updateViewportAlignment(viewportAlignment);
    }
}

void LibretroDroid::setAspectRatioMode(unsigned int aspectRatioMode) {
    std::lock_guard<std::mutex> lock(coreLock);
    this->aspectRatioMode = aspectRatioMode;

    if (video) {
        this->video->updateAspectRatioMode(aspectRatioMode);
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkVideo->updateAspectRatioMode(aspectRatioMode);
    }
}

void LibretroDroid::setOverscanCrop(float left, float top, float right, float bottom) {
    std::lock_guard<std::mutex> lock(coreLock);
    this->overscanCrop = { left, top, right, bottom };

    if (video) {
        this->video->updateOverscanCrop(left, top, right, bottom);
    }
    if (graphicsApi == GraphicsApi::VULKAN && vkVideo) {
        vkVideo->updateOverscanCrop(left, top, right, bottom);
    }
}

} //namespace libretrodroid
