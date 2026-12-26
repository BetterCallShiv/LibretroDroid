/*
 *     Copyright (C) 2021  Filippo Scognamiglio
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

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <unordered_set>
#include <mutex>
#include <optional>
#include <chrono>

#include "libretrodroid.h"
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
#include "errorcodes.h"
#include "environment.h"
#include "renderers/es3/framebufferrenderer.h"
#include "renderers/es2/imagerendereres2.h"
#include "renderers/es3/imagerendereres3.h"
#include "retroachievements.h"
#include "sevenzip.h"
#include "chdreader.h"
#include "utils/jnistring.h"
#include "vulkan/vkloader.h"
#include "vulkan/vkprobe.h"
#include "vulkan/vkcontext.h"
#include "vulkan/vkpresenter.h"

#include <android/native_window_jni.h>

namespace libretrodroid {

extern "C" {
#include "utils/utils.h"
#include "../../libretro-common/include/libretro.h"
#include "utils/libretrodroidexception.h"
}

namespace {

std::mutex vulkanViewMutex;
std::unique_ptr<VulkanContext> vulkanViewContext;
std::unique_ptr<VulkanPresenter> vulkanViewPresenter;
std::atomic<bool> vulkanWindowGone {false};
std::atomic<bool> vulkanLowLatency {false};

std::unique_ptr<std::vector<int8_t>> optionalBytesFromJava(JNIEnv* env, jbyteArray array) {
    if (array == nullptr) {
        return nullptr;
    }
    jsize size = env->GetArrayLength(array);
    auto bytes = std::make_unique<std::vector<int8_t>>(static_cast<size_t>(size));
    if (size > 0) {
        env->GetByteArrayRegion(array, 0, size, reinterpret_cast<jbyte*>(bytes->data()));
    }
    return bytes;
}

void vulkanLoadAndRestore(
    JNIEnv* env,
    const char* name,
    jbyteArray sram,
    jbyteArray rtc,
    const std::function<void()>& load
) {
    try {
        auto sramBytes = optionalBytesFromJava(env, sram);
        auto rtcBytes = optionalBytesFromJava(env, rtc);
        load();
        LibretroDroid::getInstance().vkRestoreSaveMemory(sramBytes.get(), rtcBytes.get());
    } catch (std::exception& exception) {
        LOGE("Error in %s: %s", name, exception.what());
        int errorCode = LibretroDroid::getInstance().takeVulkanLoadError();
        JavaUtils::throwRetroException(env, errorCode != 0 ? errorCode : ERROR_LOAD_GAME);
    }
}

const jint VK_ATTACH_OK = 0;
const jint VK_ATTACH_CONTEXT_FAILED = 2;
const jint VK_ATTACH_LOST = 3;

const jint VK_WINDOW_NOT_READY = 0;
const jint VK_WINDOW_READY = 1;
const jint VK_WINDOW_INIT_FAILED = 2;
const jint VK_WINDOW_LOST = 3;

const jint VK_STEP_LOST = 4;
const jint VK_STEP_BOOT_TIMEOUT = 5;

enum class VulkanFailure {
    NONE,
    INIT,
    LOST
};

VulkanFailure vulkanFailureLocked(const char* surfaceReason) {
    VulkanHwRender* hwRender = vulkanViewContext ? vulkanViewContext->hwRender() : nullptr;
    if (hwRender != nullptr && hwRender->isSessionFailed()) {
        return VulkanFailure::LOST;
    }
    if (surfaceReason == nullptr && !(vulkanViewPresenter && vulkanViewPresenter->isFatal())) {
        return VulkanFailure::NONE;
    }
    if (hwRender != nullptr && hwRender->hasRunFrames()) {
        hwRender->markSessionFailed(surfaceReason != nullptr ? surfaceReason : "SURFACE (presenter failure)");
        return VulkanFailure::LOST;
    }
    return VulkanFailure::INIT;
}

void releaseVulkanView() {
    if (vulkanViewContext) {
        vulkanViewContext->destroyCoreDeviceResources();
    }
    if (vulkanViewPresenter) {
        vulkanViewPresenter->destroy();
        vulkanViewPresenter.reset();
    }
    if (vulkanViewContext) {
        vulkanViewContext->destroy();
        vulkanViewContext.reset();
    }
}

jint attachFailureLocked() {
    return vulkanFailureLocked("SURFACE (attach failed)") == VulkanFailure::LOST ? VK_ATTACH_LOST : VK_ATTACH_CONTEXT_FAILED;
}

jint attachFailure() {
    std::lock_guard<std::mutex> lock(vulkanViewMutex);
    return attachFailureLocked();
}

jint attachVulkanWindow(JNIEnv* env, jobject surface, VulkanHwRender*& hwRender) {
    std::lock_guard<std::mutex> lock(vulkanViewMutex);
    if (vulkanFailureLocked(nullptr) == VulkanFailure::LOST) {
        LOGE("vkAttachWindow: session already failed, window not attached");
        return VK_ATTACH_LOST;
    }
    if (surface == nullptr) {
        LOGE("vkAttachWindow: null surface");
        return attachFailureLocked();
    }
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (window == nullptr) {
        LOGE("vkAttachWindow: ANativeWindow_fromSurface returned null");
        return attachFailureLocked();
    }
    if (!vulkanViewContext) {
        vulkanViewContext = std::make_unique<VulkanContext>();
    }
    const Environment& environment = Environment::getInstance();
    auto negotiation = reinterpret_cast<const struct retro_hw_render_context_negotiation_interface_vulkan*>(
        environment.getNegotiationInterface()
    );
    if (!vulkanViewContext->createInstance(negotiation, environment.getNegotiationMaxVersion())) {
        ANativeWindow_release(window);
        return attachFailureLocked();
    }
    if (!vulkanViewPresenter) {
        vulkanViewPresenter = std::make_unique<VulkanPresenter>(*vulkanViewContext);
    }
    vulkanViewPresenter->setLowLatency(vulkanLowLatency.load(std::memory_order_acquire));
    if (!vulkanViewPresenter->attachWindow(window)) {
        return attachFailureLocked();
    }
    if (!vulkanViewContext->isDeviceAlive() && !vulkanViewContext->createDevice(vulkanViewPresenter->surface())) {
        vulkanViewPresenter->detachWindow();
        return attachFailureLocked();
    }
    if (!vulkanViewContext->createHwRender()) {
        vulkanViewPresenter->detachWindow();
        return attachFailureLocked();
    }
    if (!vulkanViewPresenter->createDeviceObjects() || !vulkanViewPresenter->checkPresentSupport()) {
        vulkanViewPresenter->detachWindow();
        return attachFailureLocked();
    }
    hwRender = vulkanViewContext->hwRender();
    return VK_ATTACH_OK;
}

jstring newJniStringUtf8(JNIEnv* env, const std::string& utf8) {
    std::vector<jchar> utf16;
    utf16.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        uint8_t b0 = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0xFFFDu;
        if (b0 < 0x80u) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < utf8.size()) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < utf8.size()) {
            cp = ((b0 & 0x0Fu) << 12) |
                ((static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu) << 6) |
                (static_cast<uint8_t>(utf8[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < utf8.size()) {
            cp = ((b0 & 0x07u) << 18) |
                ((static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu) << 12) |
                ((static_cast<uint8_t>(utf8[i + 2]) & 0x3Fu) << 6) |
                (static_cast<uint8_t>(utf8[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            i += 1;
        }

        if (cp <= 0xFFFFu) {
            utf16.push_back(static_cast<jchar>(cp));
        } else {
            cp -= 0x10000u;
            utf16.push_back(static_cast<jchar>(0xD800u + (cp >> 10)));
            utf16.push_back(static_cast<jchar>(0xDC00u + (cp & 0x3FFu)));
        }
    }
    return env->NewString(utf16.data(), static_cast<jsize>(utf16.size()));
}

}

extern "C" {

JNIEXPORT jint JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_availableDisks(
    JNIEnv* env,
    jclass obj
) {
    return LibretroDroid::getInstance().availableDisks();
}

JNIEXPORT jint JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_currentDisk(
    JNIEnv* env,
    jclass obj
) {
    return LibretroDroid::getInstance().currentDisk();
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_changeDisk(
    JNIEnv* env,
    jclass obj,
    jint index
) {
    return LibretroDroid::getInstance().changeDisk(index);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_updateVariable(
    JNIEnv* env,
    jclass obj,
    jobject variable
) {
    Variable v = JavaUtils::variableFromJava(env, variable);
    Environment::getInstance().updateVariable(v.key, v.value);
}

static jobjectArray variablesToJavaArray(JNIEnv* env, const std::vector<Variable>& variables) {
    jclass variableClass = env->FindClass("com/swordfish/libretrodroid/Variable");
    if (variableClass == nullptr) {
        return nullptr;
    }
    jmethodID variableMethodID = env->GetMethodID(variableClass, "<init>", "()V");
    jfieldID jKeyField = env->GetFieldID(variableClass, "key", "Ljava/lang/String;");
    jfieldID jValueField = env->GetFieldID(variableClass, "value", "Ljava/lang/String;");
    jfieldID jDescriptionField = env->GetFieldID(variableClass, "description", "Ljava/lang/String;");
    if (variableMethodID == nullptr || jKeyField == nullptr || jValueField == nullptr || jDescriptionField == nullptr) {
        env->DeleteLocalRef(variableClass);
        return nullptr;
    }

    jobjectArray result = env->NewObjectArray(static_cast<jsize>(variables.size()), variableClass, nullptr);
    if (result == nullptr) {
        env->DeleteLocalRef(variableClass);
        return nullptr;
    }
    for (size_t i = 0; i < variables.size(); i++) {
        jobject jVariable = env->NewObject(variableClass, variableMethodID);
        if (jVariable == nullptr) {
            continue;
        }
        jstring jKey = newJniStringUtf8(env, variables[i].key);
        jstring jValue = newJniStringUtf8(env, variables[i].value);
        jstring jDescription = newJniStringUtf8(env, variables[i].description);
        if (jKey != nullptr) {
            env->SetObjectField(jVariable, jKeyField, jKey);
            env->DeleteLocalRef(jKey);
        }
        if (jValue != nullptr) {
            env->SetObjectField(jVariable, jValueField, jValue);
            env->DeleteLocalRef(jValue);
        }
        if (jDescription != nullptr) {
            env->SetObjectField(jVariable, jDescriptionField, jDescription);
            env->DeleteLocalRef(jDescription);
        }
        env->SetObjectArrayElement(result, static_cast<jsize>(i), jVariable);
        env->DeleteLocalRef(jVariable);
    }
    env->DeleteLocalRef(variableClass);
    return result;
}

JNIEXPORT jobjectArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_getVariables(
    JNIEnv* env,
    jclass obj
) {
    return variablesToJavaArray(env, Environment::getInstance().getVariables());
}

JNIEXPORT jobjectArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_probeVariables(
    JNIEnv* env,
    jclass obj,
    jstring coreFilePath,
    jstring systemDir,
    jstring savesDir,
    jstring language
) {
    if (coreFilePath == nullptr) {
        return variablesToJavaArray(env, {});
    }
    try {
        auto corePath = JniString(env, coreFilePath);
        auto systemDirectory = systemDir != nullptr ? JniString(env, systemDir).stdString() : std::string();
        auto savesDirectory = savesDir != nullptr ? JniString(env, savesDir).stdString() : std::string();
        auto deviceLanguage = language != nullptr ? JniString(env, language).stdString() : std::string("en");
        auto variables = LibretroDroid::getInstance().probeVariables(
            corePath.stdString(),
            systemDirectory,
            savesDirectory,
            deviceLanguage
        );
        return variablesToJavaArray(env, variables);
    } catch (std::exception& exception) {
        LOGE("Error in probeVariables: %s", exception.what());
        return variablesToJavaArray(env, {});
    }
}

JNIEXPORT jobjectArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_getControllers(
    JNIEnv* env,
    jclass obj
) {
    jclass variableClass = env->FindClass("[Lcom/swordfish/libretrodroid/Controller;");

    auto controllers = Environment::getInstance().getControllers();
    jobjectArray result = env->NewObjectArray(controllers.size(), variableClass, nullptr);

    for (int i = 0; i < controllers.size(); i++) {
        jclass variableClass2 = env->FindClass("com/swordfish/libretrodroid/Controller");
        jobjectArray controllerArray = env->NewObjectArray(
            controllers[i].size(),
            variableClass2,
            nullptr
        );
        jmethodID variableMethodID = env->GetMethodID(variableClass2, "<init>", "()V");

        for (int j = 0; j < controllers[i].size(); j++) {
            jobject jController = env->NewObject(variableClass2, variableMethodID);

            jfieldID jIdField = env->GetFieldID(variableClass2, "id", "I");
            jfieldID jDescriptionField = env->GetFieldID(
                variableClass2,
                "description",
                "Ljava/lang/String;"
            );

            env->SetIntField(jController, jIdField, (int) controllers[i][j].id);
            env->SetObjectField(
                jController,
                jDescriptionField,
                env->NewStringUTF(controllers[i][j].description.data()));

            env->SetObjectArrayElement(controllerArray, j, jController);
        }

        env->SetObjectArrayElement(result, i, controllerArray);
    }
    return result;
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setControllerType(
    JNIEnv* env,
    jclass obj,
    jint port,
    jint type
) {
    LibretroDroid::getInstance().setControllerType(port, type);
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_unserializeState(
    JNIEnv* env,
    jclass obj,
    jbyteArray state
) {
    if (state == nullptr) {
        return JNI_FALSE;
    }
    jboolean isCopy = JNI_FALSE;
    jbyte* data = env->GetByteArrayElements(state, &isCopy);
    if (data == nullptr) {
        return JNI_FALSE;
    }
    try {
        jsize size = env->GetArrayLength(state);

        bool result = LibretroDroid::getInstance().unserializeState(data, size);
        env->ReleaseByteArrayElements(state, data, JNI_ABORT);

        return result ? JNI_TRUE : JNI_FALSE;

    } catch (std::exception &exception) {
        env->ReleaseByteArrayElements(state, data, JNI_ABORT);
        LOGE("Error in unserializeState: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_SERIALIZATION);
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_canSerializeState(
    JNIEnv* env,
    jclass obj
) {
    try {
        return LibretroDroid::getInstance().canSerializeState() ? JNI_TRUE : JNI_FALSE;
    } catch (std::exception &exception) {
        LOGE("Error in canSerializeState: %s", exception.what());
        return JNI_FALSE;
    }
}

JNIEXPORT jbyteArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_serializeState(
    JNIEnv* env,
    jclass obj
) {
    try {
        auto [data, size] = LibretroDroid::getInstance().serializeState();

        jbyteArray result = env->NewByteArray(size);
        if (result == nullptr) {
            delete[] data;
            return nullptr;
        }
        if (size > 0 && data != nullptr) {
            env->SetByteArrayRegion(result, 0, size, data);
        }
        if (data != nullptr) {
            delete[] data;
        }

        return result;

    } catch (std::exception &exception) {
        LOGE("Error in serializeState: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_SERIALIZATION);
    }

    return nullptr;
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setCheat(
    JNIEnv* env,
    jclass obj,
    jint index,
    jboolean enabled,
    jstring code
) {
    try {
        auto codeString = JniString(env, code);
        LibretroDroid::getInstance().setCheat(index, enabled, codeString.stdString());
    } catch (std::exception &exception) {
        LOGE("Error in setCheat: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_CHEAT);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_resetCheat(
    JNIEnv* env,
    jclass obj
) {
    try {
        LibretroDroid::getInstance().resetCheat();
    } catch (std::exception &exception) {
        LOGE("Error in resetCheat: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_CHEAT);
    }
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_unserializeSRAM(
    JNIEnv* env,
    jclass obj,
    jbyteArray sram
) {
    if (sram == nullptr) {
        return JNI_FALSE;
    }
    jboolean isCopy = JNI_FALSE;
    jbyte* data = env->GetByteArrayElements(sram, &isCopy);
    if (data == nullptr) {
        return JNI_FALSE;
    }
    try {
        jsize size = env->GetArrayLength(sram);

        jboolean result = LibretroDroid::getInstance().unserializeSRAM(data, size);

        env->ReleaseByteArrayElements(sram, data, JNI_ABORT);
        return result;

    } catch (std::exception &exception) {
        env->ReleaseByteArrayElements(sram, data, JNI_ABORT);
        LOGE("Error in unserializeSRAM: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_SERIALIZATION);
        return JNI_FALSE;
    }
}

JNIEXPORT jbyteArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_serializeSRAM(
    JNIEnv* env,
    jclass obj
) {
    try {
        auto [data, size] = LibretroDroid::getInstance().serializeSRAM();

        jbyteArray result = env->NewByteArray(size);
        if (result == nullptr) {
            delete[] data;
            return nullptr;
        }
        if (size > 0 && data != nullptr) {
            env->SetByteArrayRegion(result, 0, size, (jbyte *) data);
        }
        if (data != nullptr) {
            delete[] data;
        }

        return result;

    } catch (std::exception &exception) {
        LOGE("Error in serializeSRAM: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_SERIALIZATION);
    }

    return nullptr;
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_unserializeRTC(
    JNIEnv* env,
    jclass obj,
    jbyteArray rtc
) {
    if (rtc == nullptr) {
        return JNI_FALSE;
    }
    jboolean isCopy = JNI_FALSE;
    jbyte* data = env->GetByteArrayElements(rtc, &isCopy);
    if (data == nullptr) {
        return JNI_FALSE;
    }
    try {
        jsize size = env->GetArrayLength(rtc);

        jboolean result = LibretroDroid::getInstance().unserializeRTC(data, size);

        env->ReleaseByteArrayElements(rtc, data, JNI_ABORT);
        return result;

    } catch (std::exception &exception) {
        env->ReleaseByteArrayElements(rtc, data, JNI_ABORT);
        LOGE("Error in unserializeRTC: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_SERIALIZATION);
        return JNI_FALSE;
    }
}

JNIEXPORT jbyteArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_serializeRTC(
    JNIEnv* env,
    jclass obj
) {
    try {
        auto [data, size] = LibretroDroid::getInstance().serializeRTC();

        jbyteArray result = env->NewByteArray(size);
        if (result == nullptr) {
            delete[] data;
            return nullptr;
        }
        if (size > 0 && data != nullptr) {
            env->SetByteArrayRegion(result, 0, size, (jbyte *) data);
        }
        if (data != nullptr) {
            delete[] data;
        }

        return result;

    } catch (std::exception &exception) {
        LOGE("Error in serializeRTC: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_SERIALIZATION);
    }

    return nullptr;
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_reset(
    JNIEnv* env,
    jclass obj
) {
    try {
        LibretroDroid::getInstance().reset();
    } catch (std::exception &exception) {
        LOGE("Error in clear: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_GENERIC);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_onSurfaceChanged(
    JNIEnv* env,
    jclass obj,
    jint width,
    jint height
) {
    LibretroDroid::getInstance().onSurfaceChanged(width, height);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_onSurfaceCreated(
    JNIEnv* env,
    jclass obj
) {
    LibretroDroid::getInstance().onSurfaceCreated();
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_onMotionEvent(
    JNIEnv* env,
    jclass obj,
    jint port,
    jint source,
    jfloat xAxis,
    jfloat yAxis
) {
    LibretroDroid::getInstance().onMotionEvent(port, source, xAxis, yAxis);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_onTouchEvent(
    JNIEnv* env,
    jclass obj,
    jfloat xAxis,
    jfloat yAxis
) {
    LibretroDroid::getInstance().onTouchEvent(xAxis, yAxis);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_onTouchPoints(
    JNIEnv* env,
    jclass obj,
    jfloatArray coordinates
) {
    std::vector<std::pair<float, float>> points;
    if (coordinates != nullptr) {
        jsize length = std::min<jsize>(
            env->GetArrayLength(coordinates),
            static_cast<jsize>(Input::MAX_TOUCH_POINTS * 2)
        );
        std::vector<jfloat> values(static_cast<size_t>(length));
        if (length > 0) {
            env->GetFloatArrayRegion(coordinates, 0, length, values.data());
        }
        for (jsize i = 0; i + 1 < length && points.size() < Input::MAX_TOUCH_POINTS; i += 2) {
            points.emplace_back(values[i], values[i + 1]);
        }
    }
    LibretroDroid::getInstance().onTouchPoints(std::move(points));
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setSensorDisplayRotation(
    JNIEnv* env,
    jclass obj,
    jint rotation
) {
    LibretroDroid::getInstance().setSensorDisplayRotation(rotation);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_onKeyEvent(
    JNIEnv* env,
    jclass obj,
    jint port,
    jint action,
    jint keyCode
) {
    LibretroDroid::getInstance().onKeyEvent(port, action, keyCode);
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setCoreText(
    JNIEnv* env,
    jclass obj,
    jint requestId,
    jstring text
) {
    jsize length = env->GetStringLength(text);
    std::u16string value(static_cast<size_t>(length), u'\0');
    if (length > 0) {
        env->GetStringRegion(text, 0, length, reinterpret_cast<jchar*>(&value[0]));
    }
    return LibretroDroid::getInstance().setCoreText(static_cast<unsigned int>(requestId), value);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setDeviceGLESVersion(
    JNIEnv* env,
    jclass obj,
    jint majorVersion,
    jint minorVersion
) {
    LibretroDroid::getInstance().setDeviceGLESVersion(
        static_cast<unsigned int>(majorVersion > 0 ? majorVersion : 2),
        static_cast<unsigned int>(minorVersion > 0 ? minorVersion : 0)
    );
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_create(
    JNIEnv* env,
    jclass obj,
    jint GLESVersion,
    jstring soFilePath,
    jstring systemDir,
    jstring savesDir,
    jobjectArray jVariables,
    jobject shaderConfig,
    jfloat refreshRate,
    jboolean preferLowLatencyAudio,
    jboolean enableVirtualFileSystem,
    jboolean enableMicrophone,
    jboolean enableCoreMessages,
    jboolean enableSensors,
    jboolean skipDuplicateFrames,
    jobject immersiveMode,
    jstring language,
    jint graphicsApi
) {
    try {
        auto corePath = JniString(env, soFilePath);
        auto deviceLanguage = JniString(env, language);
        auto systemDirectory = JniString(env, systemDir);
        auto savesDirectory = JniString(env, savesDir);

        std::vector<Variable> variables;
        int size = env->GetArrayLength(jVariables);
        for (int i = 0; i < size; i++) {
            auto jVariable = (jobject) env->GetObjectArrayElement(jVariables, i);
            auto variable = JavaUtils::variableFromJava(env, jVariable);
            variables.push_back(variable);
        }

        std::optional<ImmersiveMode::Config> parsedConfig = std::nullopt;
        if (immersiveMode != nullptr) {
            jclass configClass = env->GetObjectClass(immersiveMode);
            jfieldID downscaledWidthField = env->GetFieldID(configClass, "downscaledWidth", "I");
            jfieldID downscaledHeightField = env->GetFieldID(configClass, "downscaledHeight", "I");
            jfieldID blurMaskSizeField = env->GetFieldID(configClass, "blurMaskSize", "I");
            jfieldID blurBrightnessField = env->GetFieldID(configClass, "blurBrightness", "F");
            jfieldID blurSkipUpdateField = env->GetFieldID(configClass, "blurSkipUpdate", "I");
            jfieldID blendFactorField = env->GetFieldID(configClass, "blendFactor", "F");

            ImmersiveMode::Config config {};
            config.downscaledWidth = env->GetIntField(immersiveMode, downscaledWidthField);
            config.downscaledHeight = env->GetIntField(immersiveMode, downscaledHeightField);
            config.blurMaskSize = env->GetIntField(immersiveMode, blurMaskSizeField);
            config.blurBrightness = env->GetFloatField(immersiveMode, blurBrightnessField);
            config.blurSkipUpdate = env->GetIntField(immersiveMode, blurSkipUpdateField);
            config.blendFactor = env->GetFloatField(immersiveMode, blendFactorField);
            parsedConfig = config;
        }

        LibretroDroid::getInstance().create(
            GLESVersion,
            corePath.stdString(),
            systemDirectory.stdString(),
            savesDirectory.stdString(),
            variables,
            JavaUtils::shaderFromJava(env, shaderConfig),
            refreshRate,
            preferLowLatencyAudio,
            enableVirtualFileSystem,
            enableMicrophone,
            enableCoreMessages,
            enableSensors,
            skipDuplicateFrames,
            parsedConfig,
            deviceLanguage.stdString(),
            graphicsApi == 1 ? GraphicsApi::VULKAN : GraphicsApi::OPENGL
        );

    } catch (libretrodroid::LibretroDroidError& exception) {
        LOGE("Error in create: %s", exception.what());
        JavaUtils::throwRetroException(env, exception.getErrorCode());
    } catch (std::exception &exception) {
        LOGE("Error in create: %s", exception.what());
        int errorCode = LibretroDroid::getInstance().takeRejectedCreateError();
        JavaUtils::throwRetroException(env, errorCode == ERROR_TEARDOWN_PENDING ? errorCode : ERROR_LOAD_LIBRARY);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_loadGameFromPath(
    JNIEnv* env,
    jclass obj,
    jstring gameFilePath
) {
    auto gamePath = JniString(env, gameFilePath);

    try {
        LibretroDroid::getInstance().loadGameFromPath(gamePath.stdString());
    } catch (std::exception &exception) {
        LOGE("Error in loadGameFromPath: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_LOAD_GAME);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_loadGameFromBytes(
    JNIEnv* env,
    jclass obj,
    jbyteArray gameFileBytes
) {
    try {
        size_t size = env->GetArrayLength(gameFileBytes);
        auto* data = new int8_t[size];
        env->GetByteArrayRegion(
            gameFileBytes,
            0,
            size,
            reinterpret_cast<int8_t*>(data)
        );
        LibretroDroid::getInstance().loadGameFromBytes(data, size);
    } catch (std::exception &exception) {
        LOGE("Error in loadGameFromBytes: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_LOAD_GAME);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_loadGameFromVirtualFiles(
        JNIEnv* env,
        jclass obj,
        jobject virtualFileList
) {

    try {
        jmethodID getVirtualFileMethodID = env->GetMethodID(
                env->FindClass("com/swordfish/libretrodroid/DetachedVirtualFile"),
                "getVirtualPath",
                "()Ljava/lang/String;"
        );
        jmethodID getFileDescriptorMethodID = env->GetMethodID(
                env->FindClass("com/swordfish/libretrodroid/DetachedVirtualFile"),
                "getFileDescriptor",
                "()I"
        );

        std::vector<VFSFile> virtualFiles;

        JavaUtils::forEachOnJavaIterable(env, virtualFileList, [&](jobject item) {
            JniString virtualFileName(env,(jstring) env->CallObjectMethod(
                item,
                getVirtualFileMethodID
            ));

            int fileDescriptor = env->CallIntMethod(item, getFileDescriptorMethodID);
            virtualFiles.emplace_back(VFSFile(virtualFileName.stdString(), fileDescriptor));
        });

        LibretroDroid::getInstance().loadGameFromVirtualFiles(std::move(virtualFiles));
    } catch (std::exception &exception) {
        LOGE("Error in loadGameFromDescriptors: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_LOAD_GAME);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_destroy(
    JNIEnv* env,
    jclass obj
) {
    try {
        LibretroDroid::getInstance().destroy();
    } catch (std::exception &exception) {
        LOGE("Error in destroy: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_GENERIC);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_resume(
    JNIEnv* env,
    jclass obj
) {
    try {
        LibretroDroid::getInstance().resume();
    } catch (std::exception &exception) {
        LOGE("Error in resume: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_GENERIC);
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_pause(
    JNIEnv* env,
    jclass obj
) {
    try {
        LibretroDroid::getInstance().pause();
    } catch (std::exception &exception) {
        LOGE("Error in pause: %s", exception.what());
        JavaUtils::throwRetroException(env, ERROR_GENERIC);
    }
}

static void clearCoreEventException(JNIEnv* env, const char* step) {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("Core event delivery failed at %s", step);
    }
}

static void deliverCoreEvents(JNIEnv* env, jobject retroView) {
    std::vector<Environment::CoreMessage> messages = Environment::getInstance().takeCoreMessages();
    bool shutdown = Environment::getInstance().takeShutdownRequest();
    Environment::TextRequest textRequest;
    bool hasTextRequest = Environment::getInstance().takeTextRequest(textRequest);
    if (messages.empty() && !shutdown && !hasTextRequest) {
        return;
    }
    jclass cls = env->GetObjectClass(retroView);
    if (cls == nullptr) {
        clearCoreEventException(env, "GetObjectClass");
        return;
    }
    jmethodID sendCoreMessageMethodID = env->GetMethodID(cls, "sendCoreMessage", "([BIIIII)V");
    clearCoreEventException(env, "sendCoreMessage lookup");
    jmethodID sendCoreShutdownMethodID = env->GetMethodID(cls, "sendCoreShutdown", "()V");
    clearCoreEventException(env, "sendCoreShutdown lookup");
    jmethodID sendCoreTextRequestMethodID = nullptr;
    if (hasTextRequest) {
        sendCoreTextRequestMethodID =
            env->GetMethodID(cls, "sendCoreTextRequest", "(IIIZLjava/lang/String;)V");
        clearCoreEventException(env, "sendCoreTextRequest lookup");
    }
    env->DeleteLocalRef(cls);
    if (sendCoreMessageMethodID != nullptr) {
        for (const auto& message : messages) {
            auto length = static_cast<jsize>(message.text.size());
            jbyteArray text = env->NewByteArray(length);
            if (text == nullptr) {
                clearCoreEventException(env, "NewByteArray");
                continue;
            }
            env->SetByteArrayRegion(text, 0, length, reinterpret_cast<const jbyte*>(message.text.data()));
            env->CallVoidMethod(
                retroView,
                sendCoreMessageMethodID,
                text,
                static_cast<jint>(message.durationMs),
                static_cast<jint>(message.level),
                static_cast<jint>(message.type),
                static_cast<jint>(message.priority),
                static_cast<jint>(message.progress)
            );
            env->DeleteLocalRef(text);
            clearCoreEventException(env, "sendCoreMessage");
        }
    }
    if (shutdown && sendCoreShutdownMethodID != nullptr) {
        env->CallVoidMethod(retroView, sendCoreShutdownMethodID);
        clearCoreEventException(env, "sendCoreShutdown");
    }
    if (sendCoreTextRequestMethodID != nullptr) {
        jstring text = env->NewString(
            reinterpret_cast<const jchar*>(textRequest.text.data()),
            static_cast<jsize>(textRequest.text.size())
        );
        if (text == nullptr) {
            clearCoreEventException(env, "NewString");
            return;
        }
        env->CallVoidMethod(
            retroView,
            sendCoreTextRequestMethodID,
            static_cast<jint>(textRequest.id),
            static_cast<jint>(textRequest.constraints),
            static_cast<jint>(textRequest.maxLength),
            static_cast<jboolean>(textRequest.multiline),
            text
        );
        env->DeleteLocalRef(text);
        clearCoreEventException(env, "sendCoreTextRequest");
    }
}

static bool runStepWithCallbacks(JNIEnv* env, jobject glRetroView) {
    bool stepped = LibretroDroid::getInstance().stepFrame();

    if (LibretroDroid::getInstance().requiresVideoRefresh()) {
        LibretroDroid::getInstance().clearRequiresVideoRefresh();
        jclass cls = env->GetObjectClass(glRetroView);
        if (cls != nullptr) {
            jmethodID requestAspectRatioUpdate = env->GetMethodID(cls, "refreshAspectRatio", "()V");
            if (requestAspectRatioUpdate != nullptr) {
                env->CallVoidMethod(glRetroView, requestAspectRatioUpdate);
            }
            env->DeleteLocalRef(cls);
        }
        if (env->ExceptionCheck()) {
            return stepped;
        }
    }

    if (Environment::getInstance().hasPendingCoreEvents()) {
        deliverCoreEvents(env, glRetroView);
        if (env->ExceptionCheck()) {
            return stepped;
        }
    }

    if (LibretroDroid::getInstance().isRumbleEnabled()) {
        jclass cls = env->GetObjectClass(glRetroView);
        if (cls == nullptr) {
            return stepped;
        }
        jmethodID sendRumbleStrengthMethodID = env->GetMethodID(cls, "sendRumbleEvent", "(IFF)V");
        env->DeleteLocalRef(cls);
        if (sendRumbleStrengthMethodID == nullptr || env->ExceptionCheck()) {
            return stepped;
        }
        LibretroDroid::getInstance().handleRumbleUpdates([&](int port, float weak, float strong) {
            if (!env->ExceptionCheck()) {
                env->CallVoidMethod(glRetroView, sendRumbleStrengthMethodID, port, weak, strong);
            }
        });
    }

    return stepped;
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_step(
    JNIEnv* env,
    jclass obj,
    jobject glRetroView
) {
    runStepWithCallbacks(env, glRetroView);
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_stepFrame(
    JNIEnv* env,
    jclass obj,
    jobject glRetroView
) {
    return runStepWithCallbacks(env, glRetroView) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_getUniqueFrameCount(
    JNIEnv* env,
    jclass obj
) {
    return static_cast<jlong>(LibretroDroid::getInstance().getUniqueFrameCount());
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setRumbleEnabled(
    JNIEnv* env,
    jclass obj,
    jboolean enabled
) {
    LibretroDroid::getInstance().setRumbleEnabled(enabled);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setFrameSpeed(
    JNIEnv* env,
    jclass obj,
    jint speed
) {
    LibretroDroid::getInstance().setFrameSpeed(speed);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_configureRewind(
    JNIEnv* env,
    jclass obj,
    jboolean enabled,
    jint maxMemoryMB,
    jint intervalFrames,
    jint maxSingleStateMB
) {
    LibretroDroid::getInstance().configureRewind(
        enabled == JNI_TRUE,
        maxMemoryMB,
        intervalFrames,
        maxSingleStateMB
    );
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setRewinding(
    JNIEnv* env,
    jclass obj,
    jboolean active,
    jint speed
) {
    LibretroDroid::getInstance().setRewinding(active == JNI_TRUE, static_cast<unsigned int>(std::max(1, speed)));
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_isRewinding(
    JNIEnv* env,
    jclass obj
) {
    return LibretroDroid::getInstance().isRewinding() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_canRewind(
    JNIEnv* env,
    jclass obj
) {
    return LibretroDroid::getInstance().canRewind() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jfloat JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_getRewindBufferUsage(
    JNIEnv* env,
    jclass obj
) {
    return LibretroDroid::getInstance().getRewindBufferUsage();
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_clearRewindBuffer(
    JNIEnv* env,
    jclass obj
) {
    LibretroDroid::getInstance().clearRewindBuffer();
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setAudioEnabled(
    JNIEnv* env,
    jclass obj,
    jboolean enabled
) {
    LibretroDroid::getInstance().setAudioEnabled(enabled);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_updateRefreshRate(
    JNIEnv* env,
    jclass obj,
    jfloat refreshRate
) {
    LibretroDroid::getInstance().updateRefreshRate(refreshRate);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setShaderConfig(
    JNIEnv* env,
    jclass obj,
    jobject shaderConfig
) {
    LibretroDroid::getInstance().setShaderConfig(JavaUtils::shaderFromJava(env, shaderConfig));
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setViewport(
    JNIEnv* env,
    jclass obj,
    jfloat x,
    jfloat y,
    jfloat width,
    jfloat height
) {
    LibretroDroid::getInstance().setViewport(Rect(x, y, width, height));
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setViewportAlignment(
        JNIEnv* env,
        jclass obj,
        jint viewportAlignment
) {
    LibretroDroid::getInstance().setViewportAlignment(viewportAlignment);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setAspectRatioMode(
        JNIEnv* env,
        jclass obj,
        jint aspectRatioMode
) {
    LibretroDroid::getInstance().setAspectRatioMode(aspectRatioMode);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_setOverscanCrop(
        JNIEnv* env,
        jclass obj,
        jfloat left,
        jfloat top,
        jfloat right,
        jfloat bottom
) {
    LibretroDroid::getInstance().setOverscanCrop(left, top, right, bottom);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_refreshAspectRatio(
    JNIEnv* env,
    jclass obj
) {
    LibretroDroid::getInstance().refreshAspectRatio();
}

JNIEXPORT jfloat JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_getDisplayAspectRatio(
    JNIEnv* env,
    jclass obj
) {
    return LibretroDroid::getInstance().getDisplayAspectRatio();
}

JNIEXPORT jfloatArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_getRenderedViewport(
    JNIEnv* env,
    jclass obj
) {
    auto bounds = LibretroDroid::getInstance().getRenderedViewportBounds();
    jfloatArray result = env->NewFloatArray(4);
    if (result != nullptr) {
        env->SetFloatArrayRegion(result, 0, 4, bounds.data());
    }
    return result;
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_initRetroAchievements(
    JNIEnv* env,
    jclass obj,
    jstring jUsername,
    jstring jToken,
    jboolean jHardcore,
    jobject jListener
) {
    JavaVM* vm = nullptr;
    env->GetJavaVM(&vm);
    std::string username = JniString(env, jUsername).stdString();
    std::string token = JniString(env, jToken).stdString();
    RetroAchievementsManager::getInstance().init(vm, jListener, username, token, (bool) jHardcore);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_loadRetroAchievementsGame(
    JNIEnv* env,
    jclass obj,
    jint jConsoleId,
    jstring jHash,
    jstring jGamePath
) {
    std::string hash = JniString(env, jHash).stdString();
    std::string gamePath = JniString(env, jGamePath).stdString();
    RetroAchievementsManager::getInstance().loadGame((uint32_t) jConsoleId, hash, gamePath);
}

JNIEXPORT jstring JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_generateRetroAchievementsHash(
    JNIEnv* env,
    jclass obj,
    jint jConsoleId,
    jstring jGamePath,
    jbyteArray jBuffer
) {
    std::string gamePath = jGamePath ? JniString(env, jGamePath).stdString() : "";
    std::string hash;
    if (jBuffer != nullptr) {
        jsize len = env->GetArrayLength(jBuffer);
        jbyte* bytes = env->GetByteArrayElements(jBuffer, nullptr);
        if (bytes != nullptr) {
            hash = RetroAchievementsManager::getInstance().generateHash(
                (uint32_t) jConsoleId,
                gamePath,
                reinterpret_cast<const uint8_t*>(bytes),
                (size_t) len
            );
            env->ReleaseByteArrayElements(jBuffer, bytes, JNI_ABORT);
        }
    } else {
        hash = RetroAchievementsManager::getInstance().generateHash(
            (uint32_t) jConsoleId,
            gamePath,
            nullptr,
            0
        );
    }
    return env->NewStringUTF(hash.c_str());
}

JNIEXPORT jstring JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_generateRetroAchievementsHashFromFd(
    JNIEnv* env,
    jclass obj,
    jint jConsoleId,
    jint jFd,
    jstring jFileName
) {
    std::string fileName = jFileName ? JniString(env, jFileName).stdString() : "";
    std::string hash = RetroAchievementsManager::getInstance().generateHashFromFd(
        (uint32_t) jConsoleId,
        (int) jFd,
        fileName
    );
    return env->NewStringUTF(hash.c_str());
}

JNIEXPORT jstring JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_generateRetroAchievementsHashFromVirtualFiles(
    JNIEnv* env,
    jclass obj,
    jint jConsoleId,
    jobject virtualFileList
) {
    jclass detachedClass = env->FindClass("com/swordfish/libretrodroid/DetachedVirtualFile");
    if (!detachedClass || !virtualFileList) {
        return env->NewStringUTF("");
    }
    jmethodID getVirtualFileMethodID = env->GetMethodID(
        detachedClass,
        "getVirtualPath",
        "()Ljava/lang/String;"
    );
    jmethodID getFileDescriptorMethodID = env->GetMethodID(
        detachedClass,
        "getFileDescriptor",
        "()I"
    );

    std::vector<VFSFile> virtualFiles;
    JavaUtils::forEachOnJavaIterable(env, virtualFileList, [&](jobject item) {
        JniString virtualFileName(
            env,
            (jstring) env->CallObjectMethod(item, getVirtualFileMethodID)
        );
        int fileDescriptor = env->CallIntMethod(item, getFileDescriptorMethodID);
        virtualFiles.emplace_back(VFSFile(virtualFileName.stdString(), fileDescriptor));
    });

    std::string hash = RetroAchievementsManager::getInstance().generateHashFromVirtualFiles(
        (uint32_t) jConsoleId,
        std::move(virtualFiles)
    );
    return env->NewStringUTF(hash.c_str());
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_sendRetroAchievementsServerResponse(
    JNIEnv* env,
    jclass obj,
    jlong jRequestId,
    jint jStatusCode,
    jstring jResponseBody
) {
    std::string body = JniString(env, jResponseBody).stdString();
    RetroAchievementsManager::getInstance().sendServerResponse((int64_t) jRequestId, (int) jStatusCode, body);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_loginRetroAchievements(
    JNIEnv* env,
    jclass obj,
    jstring jUsername,
    jstring jPasswordOrToken,
    jboolean jIsPassword
) {
    std::string username = JniString(env, jUsername).stdString();
    std::string credential = JniString(env, jPasswordOrToken).stdString();
    RetroAchievementsManager::getInstance().login(username, credential, (bool) jIsPassword);
}

JNIEXPORT jobjectArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_listSevenZipEntries(
    JNIEnv* env,
    jclass obj,
    jint jFd
) {
    std::vector<SevenZipEntryInfo> entries;
    std::string error;
    if (!SevenZipReader::listEntries((int) jFd, entries, error)) {
        LOGE("listSevenZipEntries failed: %s", error.c_str());
        return nullptr;
    }

    jclass entryClass = env->FindClass("com/swordfish/libretrodroid/SevenZipEntryInfo");
    if (!entryClass) return nullptr;
    jmethodID ctor = env->GetMethodID(entryClass, "<init>", "(Ljava/lang/String;JJZ)V");
    if (!ctor) {
        env->DeleteLocalRef(entryClass);
        return nullptr;
    }
    jobjectArray result = env->NewObjectArray((jsize) entries.size(), entryClass, nullptr);
    if (!result) {
        env->DeleteLocalRef(entryClass);
        return nullptr;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        jstring jName = newJniStringUtf8(env, entries[i].name);
        jobject jEntry = env->NewObject(
            entryClass,
            ctor,
            jName,
            (jlong) entries[i].size,
            (jlong) entries[i].crc,
            (jboolean) (entries[i].isDirectory ? JNI_TRUE : JNI_FALSE)
        );
        if (jEntry != nullptr) {
            env->SetObjectArrayElement(result, (jsize) i, jEntry);
            env->DeleteLocalRef(jEntry);
        }
        if (jName != nullptr) {
            env->DeleteLocalRef(jName);
        }
    }
    env->DeleteLocalRef(entryClass);
    return result;
}

JNIEXPORT jbyteArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_readSevenZipEntryHead(
    JNIEnv* env,
    jclass obj,
    jint jFd,
    jstring jEntryName,
    jint jMaxBytes
) {
    if (!jEntryName || jMaxBytes <= 0) {
        return nullptr;
    }
    std::string entryName = JniString(env, jEntryName).stdString();
    std::vector<uint8_t> bytes;
    std::string error;
    if (!SevenZipReader::readEntryHead((int) jFd, entryName, (size_t) jMaxBytes, bytes, error)) {
        LOGE("readSevenZipEntryHead failed (%s): %s", entryName.c_str(), error.c_str());
        return nullptr;
    }
    jbyteArray result = env->NewByteArray((jsize) bytes.size());
    if (result == nullptr) {
        return nullptr;
    }
    if (!bytes.empty()) {
        env->SetByteArrayRegion(result, 0, (jsize) bytes.size(), reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return result;
}

JNIEXPORT jbyteArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_readChdDataSectors(
    JNIEnv* env,
    jclass obj,
    jint jFd,
    jint jDataTrack,
    jint jFirstSector,
    jint jSectorCount
) {
    if (jFd < 0 || jDataTrack < 0 || jFirstSector < 0 || jSectorCount <= 0) {
        return nullptr;
    }
    std::vector<uint8_t> bytes;
    std::string error;
    bool success = false;
    try {
        success = ChdReader::readDataSectors(
            (int) jFd,
            (uint32_t) jDataTrack,
            (uint32_t) jFirstSector,
            (uint32_t) jSectorCount,
            bytes,
            error
        );
    } catch (const std::exception& exception) {
        error = exception.what();
    }
    if (!success) {
        LOGD("readChdDataSectors failed: %s", error.c_str());
        return nullptr;
    }
    jbyteArray result = env->NewByteArray((jsize) bytes.size());
    if (result == nullptr) {
        return nullptr;
    }
    env->SetByteArrayRegion(result, 0, (jsize) bytes.size(), reinterpret_cast<const jbyte*>(bytes.data()));
    return result;
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_extractSevenZipEntry(
    JNIEnv* env,
    jclass obj,
    jint jFd,
    jstring jEntryName,
    jstring jDestFilePath
) {
    if (!jEntryName || !jDestFilePath) {
        return JNI_FALSE;
    }
    std::string entryName = JniString(env, jEntryName).stdString();
    std::string destPath = JniString(env, jDestFilePath).stdString();
    std::string error;
    if (!SevenZipReader::extractEntry((int) jFd, entryName, destPath, error)) {
        LOGE("extractSevenZipEntry failed (%s -> %s): %s", entryName.c_str(), destPath.c_str(), error.c_str());
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

JNIEXPORT jobjectArray JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_extractSevenZipAll(
    JNIEnv* env,
    jclass obj,
    jint jFd,
    jstring jDestDirPath,
    jobjectArray jIgnoredEntries
) {
    if (!jDestDirPath) {
        return nullptr;
    }
    std::string destDir = JniString(env, jDestDirPath).stdString();
    std::vector<std::string> ignoredEntries;
    if (jIgnoredEntries != nullptr) {
        jsize count = env->GetArrayLength(jIgnoredEntries);
        ignoredEntries.reserve((size_t) count);
        for (jsize i = 0; i < count; ++i) {
            auto jItem = (jstring) env->GetObjectArrayElement(jIgnoredEntries, i);
            if (jItem != nullptr) {
                ignoredEntries.push_back(JniString(env, jItem).stdString());
                env->DeleteLocalRef(jItem);
            }
        }
    }

    std::vector<std::string> extractedPaths;
    std::string error;
    if (!SevenZipReader::extractAll((int) jFd, destDir, ignoredEntries, extractedPaths, error)) {
        LOGE("extractSevenZipAll failed (%s): %s", destDir.c_str(), error.c_str());
        return nullptr;
    }

    jclass stringClass = env->FindClass("java/lang/String");
    if (!stringClass) return nullptr;
    jobjectArray result = env->NewObjectArray((jsize) extractedPaths.size(), stringClass, nullptr);
    if (!result) {
        env->DeleteLocalRef(stringClass);
        return nullptr;
    }
    for (size_t i = 0; i < extractedPaths.size(); ++i) {
        jstring jRel = newJniStringUtf8(env, extractedPaths[i]);
        if (jRel != nullptr) {
            env->SetObjectArrayElement(result, (jsize) i, jRel);
            env->DeleteLocalRef(jRel);
        }
    }
    env->DeleteLocalRef(stringClass);
    return result;
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_isCustomVulkanDriverSupported(
    JNIEnv* env,
    jclass obj
) {
    return VkLoader::isCustomDriverSupported() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_configureCustomVulkanDriver(
    JNIEnv* env,
    jclass obj,
    jstring hookLibDir,
    jstring tmpLibDir,
    jstring customDriverDir,
    jstring customDriverName,
    jstring fileRedirectDir,
    jboolean enableFileRedirect
) {
    try {
        VkCustomDriverConfig config;
        config.enabled = true;
        config.hookLibDir = hookLibDir != nullptr ? JniString(env, hookLibDir).stdString() : std::string();
        config.tmpLibDir = tmpLibDir != nullptr ? JniString(env, tmpLibDir).stdString() : std::string();
        config.customDriverDir = customDriverDir != nullptr ? JniString(env, customDriverDir).stdString() : std::string();
        config.customDriverName = customDriverName != nullptr ? JniString(env, customDriverName).stdString() : std::string();
        config.fileRedirectDir = fileRedirectDir != nullptr ? JniString(env, fileRedirectDir).stdString() : std::string();
        config.enableFileRedirect = enableFileRedirect == JNI_TRUE;
        return VkLoader::configureCustomDriver(config) ? JNI_TRUE : JNI_FALSE;
    } catch (std::exception& exception) {
        LOGE("Error in configureCustomVulkanDriver: %s", exception.what());
        return JNI_FALSE;
    } catch (...) {
        LOGE("Error in configureCustomVulkanDriver");
        return JNI_FALSE;
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_clearCustomVulkanDriver(
    JNIEnv* env,
    jclass obj
) {
    VkLoader::clearCustomDriverConfig();
}

JNIEXPORT jobject JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_queryVulkanSupport(
    JNIEnv* env,
    jclass obj
) {
    try {
        VulkanSupportInfo info = VkProbe::query();

        jclass infoClass = env->FindClass("com/swordfish/libretrodroid/VulkanSupportInfo");
        if (infoClass == nullptr) {
            env->ExceptionClear();
            LOGE("queryVulkanSupport: VulkanSupportInfo class not found");
            return nullptr;
        }
        jmethodID ctor = env->GetMethodID(
            infoClass,
            "<init>",
            "(ZLjava/lang/String;IIIIJIIILjava/lang/String;ZZZZZZLjava/lang/String;Ljava/lang/String;Ljava/lang/String;ZZ)V"
        );
        if (ctor == nullptr) {
            env->ExceptionClear();
            env->DeleteLocalRef(infoClass);
            LOGE("queryVulkanSupport: VulkanSupportInfo constructor not found");
            return nullptr;
        }

        jstring failureReason = newJniStringUtf8(env, info.failureReason);
        jstring deviceName = newJniStringUtf8(env, info.deviceName);
        jstring flagSources = newJniStringUtf8(env, info.flagSources);
        jstring driverName = newJniStringUtf8(env, info.driverName);
        jstring driverInfo = newJniStringUtf8(env, info.driverInfo);
        jobject result = nullptr;
        if (failureReason != nullptr && deviceName != nullptr && flagSources != nullptr &&
            driverName != nullptr && driverInfo != nullptr) {
            result = env->NewObject(
                infoClass,
                ctor,
                (jboolean) info.available,
                failureReason,
                (jint) info.loaderVersion,
                (jint) info.instanceVersion,
                (jint) info.deviceApiVersion,
                (jint) info.effectiveApiVersion,
                (jlong) info.driverVersion,
                (jint) info.vendorId,
                (jint) info.deviceId,
                (jint) info.deviceType,
                deviceName,
                (jboolean) info.swapchain,
                (jboolean) info.storage16,
                (jboolean) info.storage8,
                (jboolean) info.float16Int8,
                (jboolean) info.timelineSemaphore,
                (jboolean) info.externalMemoryHost,
                flagSources,
                driverName,
                driverInfo,
                (jboolean) info.customDriverRequested,
                (jboolean) info.customDriverLoaded
            );
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            result = nullptr;
        }
        if (failureReason != nullptr) env->DeleteLocalRef(failureReason);
        if (deviceName != nullptr) env->DeleteLocalRef(deviceName);
        if (flagSources != nullptr) env->DeleteLocalRef(flagSources);
        if (driverName != nullptr) env->DeleteLocalRef(driverName);
        if (driverInfo != nullptr) env->DeleteLocalRef(driverInfo);
        env->DeleteLocalRef(infoClass);
        return result;
    } catch (std::exception& exception) {
        LOGE("Error in queryVulkanSupport: %s", exception.what());
        return nullptr;
    } catch (...) {
        LOGE("Error in queryVulkanSupport");
        return nullptr;
    }
}

JNIEXPORT jstring JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_coreIdentity(
    JNIEnv* env,
    jclass obj
) {
    try {
        jstring result = newJniStringUtf8(env, LibretroDroid::getInstance().coreIdentity());
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return nullptr;
        }
        return result;
    } catch (std::exception& exception) {
        LOGE("Error in coreIdentity: %s", exception.what());
        return nullptr;
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkLoadGameFromPath(
    JNIEnv* env,
    jclass obj,
    jstring gameFilePath,
    jbyteArray sram,
    jbyteArray rtc
) {
    vulkanLoadAndRestore(env, "vkLoadGameFromPath", sram, rtc, [&]() {
        auto gamePath = JniString(env, gameFilePath);
        LibretroDroid::getInstance().loadGameFromPath(gamePath.stdString());
    });
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkLoadGameFromBytes(
    JNIEnv* env,
    jclass obj,
    jbyteArray gameFileBytes,
    jbyteArray sram,
    jbyteArray rtc
) {
    vulkanLoadAndRestore(env, "vkLoadGameFromBytes", sram, rtc, [&]() {
        size_t size = env->GetArrayLength(gameFileBytes);
        auto* data = new int8_t[size];
        env->GetByteArrayRegion(
            gameFileBytes,
            0,
            size,
            reinterpret_cast<int8_t*>(data)
        );
        LibretroDroid::getInstance().loadGameFromBytes(data, size);
    });
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkLoadGameFromVirtualFiles(
    JNIEnv* env,
    jclass obj,
    jobject virtualFileList,
    jbyteArray sram,
    jbyteArray rtc
) {
    vulkanLoadAndRestore(env, "vkLoadGameFromVirtualFiles", sram, rtc, [&]() {
        jmethodID getVirtualFileMethodID = env->GetMethodID(
            env->FindClass("com/swordfish/libretrodroid/DetachedVirtualFile"),
            "getVirtualPath",
            "()Ljava/lang/String;"
        );
        jmethodID getFileDescriptorMethodID = env->GetMethodID(
            env->FindClass("com/swordfish/libretrodroid/DetachedVirtualFile"),
            "getFileDescriptor",
            "()I"
        );

        std::vector<VFSFile> virtualFiles;

        JavaUtils::forEachOnJavaIterable(env, virtualFileList, [&](jobject item) {
            JniString virtualFileName(env, (jstring) env->CallObjectMethod(
                item,
                getVirtualFileMethodID
            ));

            int fileDescriptor = env->CallIntMethod(item, getFileDescriptorMethodID);
            virtualFiles.emplace_back(VFSFile(virtualFileName.stdString(), fileDescriptor));
        });

        LibretroDroid::getInstance().loadGameFromVirtualFiles(std::move(virtualFiles));
    });
}

JNIEXPORT jint JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkAttachWindow(
    JNIEnv* env,
    jclass obj,
    jobject surface
) {
    try {
        LibretroDroid::getInstance().setVulkanTeardownHook([]() {
            std::lock_guard<std::mutex> lock(vulkanViewMutex);
            releaseVulkanView();
        });
        vulkanWindowGone.store(false, std::memory_order_release);
        VulkanHwRender* hwRender = nullptr;
        jint attachResult = attachVulkanWindow(env, surface, hwRender);
        if (attachResult == VK_ATTACH_OK && hwRender != nullptr) {
            LibretroDroid::getInstance().vkContextReset(hwRender);
        }
        return attachResult;
    } catch (std::exception& exception) {
        LOGE("Error in vkAttachWindow: %s", exception.what());
        return attachFailure();
    }
}

JNIEXPORT jint JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkStepFrame(
    JNIEnv* env,
    jclass obj,
    jobject retroView
) {
    try {
        auto stepStart = std::chrono::steady_clock::now();
        runStepWithCallbacks(env, retroView);
        if (LibretroDroid::getInstance().takeVulkanBootTimeout()) {
            return VK_STEP_BOOT_TIMEOUT;
        }
        uint64_t stepNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - stepStart
        ).count());
        VkVideoFrameParams params;
        LibretroDroid::getInstance().takeVulkanFrameParams(params);
        std::lock_guard<std::mutex> lock(vulkanViewMutex);
        VulkanHwRender* hwRender = vulkanViewContext ? vulkanViewContext->hwRender() : nullptr;
        if (hwRender == nullptr) {
            return static_cast<jint>(VulkanPresenter::FrameResult::NO_FRAME);
        }
        VulkanHwRender::PresentBatch batch;
        bool hasBatch = hwRender->takePresentBatch(batch);
        if (hwRender->isSessionFailed()) {
            if (hasBatch) {
                hwRender->submitConsumeOnly(batch);
            }
            return VK_STEP_LOST;
        }
        if (!hasBatch) {
            return static_cast<jint>(VulkanPresenter::FrameResult::NO_FRAME);
        }
        if (!vulkanViewPresenter) {
            hwRender->submitConsumeOnly(batch);
            return static_cast<jint>(VulkanPresenter::FrameResult::PARKED);
        }
        if (vulkanWindowGone.load(std::memory_order_acquire) && vulkanViewPresenter->hasWindow()) {
            VKLOGW("vkStepFrame: window already released by the UI, present skipped, frame consumed");
            hwRender->submitConsumeOnly(batch);
            return static_cast<jint>(VulkanPresenter::FrameResult::PARKED);
        }
        VulkanPresenter::FrameResult result = vulkanViewPresenter->presentFrame(*hwRender, batch, params, stepNs);
        if (vulkanFailureLocked(nullptr) == VulkanFailure::LOST) {
            return VK_STEP_LOST;
        }
        return static_cast<jint>(result);
    } catch (std::exception& exception) {
        LOGE("Error in vkStepFrame: %s", exception.what());
        return static_cast<jint>(VulkanPresenter::FrameResult::PARKED);
    }
}

JNIEXPORT jint JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkWindowChanged(
    JNIEnv* env,
    jclass obj,
    jint width,
    jint height
) {
    try {
        std::lock_guard<std::mutex> lock(vulkanViewMutex);
        if (vulkanFailureLocked(nullptr) == VulkanFailure::LOST) {
            return VK_WINDOW_LOST;
        }
        if (!vulkanViewPresenter || !vulkanViewPresenter->hasWindow()) {
            return VK_WINDOW_NOT_READY;
        }
        bool ready = vulkanViewPresenter->setWindowSize(width, height);
        switch (vulkanFailureLocked(nullptr)) {
            case VulkanFailure::LOST:
                return VK_WINDOW_LOST;
            case VulkanFailure::INIT:
                return VK_WINDOW_INIT_FAILED;
            case VulkanFailure::NONE:
                break;
        }
        return ready ? VK_WINDOW_READY : VK_WINDOW_NOT_READY;
    } catch (std::exception& exception) {
        LOGE("Error in vkWindowChanged: %s", exception.what());
        return VK_WINDOW_NOT_READY;
    }
}

JNIEXPORT jstring JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkFailureReason(
    JNIEnv* env,
    jclass obj
) {
    try {
        std::lock_guard<std::mutex> lock(vulkanViewMutex);
        VulkanHwRender* hwRender = vulkanViewContext ? vulkanViewContext->hwRender() : nullptr;
        if (hwRender == nullptr || !hwRender->isSessionFailed()) {
            return nullptr;
        }
        return env->NewStringUTF(hwRender->sessionFailureReason());
    } catch (std::exception& exception) {
        LOGE("Error in vkFailureReason: %s", exception.what());
        return nullptr;
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkDetachWindow(
    JNIEnv* env,
    jclass obj
) {
    try {
        std::lock_guard<std::mutex> lock(vulkanViewMutex);
        if (vulkanViewPresenter) {
            vulkanViewPresenter->detachWindow();
        }
        vulkanWindowGone.store(false, std::memory_order_release);
    } catch (std::exception& exception) {
        LOGE("Error in vkDetachWindow: %s", exception.what());
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkWindowGone(
    JNIEnv* env,
    jclass obj
) {
    vulkanWindowGone.store(true, std::memory_order_release);
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkTagInput(
    JNIEnv* env,
    jclass obj,
    jlong eventNanos
) {
#ifndef NDEBUG
    try {
        std::lock_guard<std::mutex> lock(vulkanViewMutex);
        VulkanHwRender* hwRender = vulkanViewContext ? vulkanViewContext->hwRender() : nullptr;
        if (hwRender != nullptr) {
            hwRender->debugTagInput(static_cast<int64_t>(eventNanos));
        }
    } catch (std::exception& exception) {
        LOGE("Error in vkTagInput: %s", exception.what());
    }
#else
    (void) eventNanos;
#endif
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkSetLowLatency(
    JNIEnv* env,
    jclass obj,
    jboolean enabled
) {
    vulkanLowLatency.store(enabled == JNI_TRUE, std::memory_order_release);
    std::lock_guard<std::mutex> lock(vulkanViewMutex);
    if (vulkanViewPresenter) {
        vulkanViewPresenter->setLowLatency(enabled == JNI_TRUE);
    }
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkMailboxActive(
    JNIEnv* env,
    jclass obj
) {
    std::lock_guard<std::mutex> lock(vulkanViewMutex);
    return vulkanViewPresenter && vulkanViewPresenter->isMailbox() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkNeedsFramePacer(
    JNIEnv* env,
    jclass obj
) {
    bool mailboxActive = false;
    {
        std::lock_guard<std::mutex> lock(vulkanViewMutex);
        mailboxActive = vulkanViewPresenter && vulkanViewPresenter->isMailbox();
    }
    if (mailboxActive) {
        return JNI_TRUE;
    }
    try {
        return LibretroDroid::getInstance().vulkanNeedsVsyncPacer() ? JNI_TRUE : JNI_FALSE;
    } catch (std::exception& exception) {
        LOGE("Error in vkNeedsFramePacer: %s", exception.what());
        return JNI_FALSE;
    }
}

JNIEXPORT jlong JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkFrameWaitNanos(
    JNIEnv* env,
    jclass obj
) {
    try {
        return static_cast<jlong>(LibretroDroid::getInstance().vulkanFrameWaitNanos());
    } catch (std::exception& exception) {
        LOGE("Error in vkFrameWaitNanos: %s", exception.what());
        return 0;
    }
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_vkReleaseContext(
    JNIEnv* env,
    jclass obj
) {
    try {
        if (!LibretroDroid::getInstance().ownsVulkanSession()) {
            LOGE("vkReleaseContext: ignored, this thread does not own the Vulkan session");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(vulkanViewMutex);
            releaseVulkanView();
        }
        LibretroDroid::getInstance().endVulkanSession();
    } catch (std::exception& exception) {
        LOGE("Error in vkReleaseContext: %s", exception.what());
    }
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_awaitTeardown(
    JNIEnv* env,
    jclass obj,
    jlong timeoutMs
) {
    try {
        return LibretroDroid::getInstance().awaitVulkanTeardown(static_cast<int64_t>(timeoutMs)) ? JNI_TRUE : JNI_FALSE;
    } catch (std::exception& exception) {
        LOGE("Error in awaitTeardown: %s", exception.what());
        return JNI_FALSE;
    }
}

JNIEXPORT jboolean JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_nativeConfigureLogging(
    JNIEnv* env,
    jclass obj,
    jstring logFilePath,
    jboolean debugLoggingEnabled,
    jboolean traceLoggingEnabled,
    jboolean glesLoggingEnabled
) {
    std::string path = logFilePath != nullptr ? JniString(env, logFilePath).stdString() : std::string();
    NativeLog::configure(
        path,
        debugLoggingEnabled == JNI_TRUE,
        traceLoggingEnabled == JNI_TRUE,
        glesLoggingEnabled == JNI_TRUE
    );
    return NativeLog::isFileLoggingEnabled() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_appendNativeLog(
    JNIEnv* env,
    jclass obj,
    jint priority,
    jstring tag,
    jstring message
) {
    if (!NativeLog::isFileLoggingEnabled() || message == nullptr) {
        return;
    }
    std::string tagStr = tag != nullptr ? JniString(env, tag).stdString() : std::string(MODULE_NAME);
    std::string msgStr = JniString(env, message).stdString();
    NativeLog::appendToFile(static_cast<int>(priority), tagStr.c_str(), msgStr.c_str());
}

JNIEXPORT void JNICALL Java_com_swordfish_libretrodroid_LibretroDroid_flushLogs(
    JNIEnv* env,
    jclass obj
) {
    NativeLog::flush();
}

}

}
