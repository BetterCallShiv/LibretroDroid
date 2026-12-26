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

package com.swordfish.libretrodroid;

import android.view.Surface;

import java.util.List;

public class LibretroDroid {

    static {
        System.loadLibrary("libretrodroid");
    }

    public static final int MOTION_SOURCE_DPAD = 0;
    public static final int MOTION_SOURCE_ANALOG_LEFT = 1;
    public static final int MOTION_SOURCE_ANALOG_RIGHT = 2;
    public static final int MOTION_SOURCE_POINTER = 3;

    public static final int SHADER_DEFAULT = 0;
    public static final int SHADER_CRT = 1;
    public static final int SHADER_LCD = 2;
    public static final int SHADER_SHARP = 3;
    public static final int SHADER_UPSCALE_CUT = 4;
    public static final int SHADER_UPSCALE_CUT2 = 5;
    public static final int SHADER_UPSCALE_CUT3 = 6;
    public static final int SHADER_AANN = 7;
    public static final int SHADER_PIXEL_AA = 8;
    public static final int SHADER_SMUBERSTEP = 9;
    public static final int SHADER_PIXELLATE = 10;
    public static final int SHADER_SHARP_BILINEAR = 11;
    public static final int SHADER_ZFAST_CRT = 12;
    public static final int SHADER_FAKE_CRT_GEOM = 13;
    public static final int SHADER_CRT_GEOM = 14;
    public static final int SHADER_DOT = 15;
    public static final int SHADER_LCD_GRID_V2 = 16;
    public static final int SHADER_RETRO_V2 = 17;
    public static final int SHADER_SUPEREAGLE = 18;
    public static final int SHADER_SABR = 19;
    public static final int SHADER_MIX_FRAMES = 20;
    public static final int SHADER_XBRZ_FREESCALE = 21;
    public static final int SHADER_3XBRZ = 22;
    public static final int SHADER_SCALEFX = 23;
    public static final int SHADER_FIDELITYFX_CAS = 24;
    public static final int SHADER_SCALEFX_HYBRID = 25;
    public static final int SHADER_SCALEFX_RAA = 26;

    public static final String SHADER_PARAM_MIX_FRAMES = "MIX_FRAMES";
    public static final String SHADER_PARAM_CAS_SHARPEN = "CAS_SHARPEN";
    public static final String SHADER_PARAM_CAS_STRENGTH = "CAS_STRENGTH";

    public static final String SHADER_UPSCALE_CUT_PARAM_USE_DYNAMIC_BLEND = "USE_DYNAMIC_BLEND";
    public static final String SHADER_UPSCALE_CUT_PARAM_BLEND_MIN_CONTRAST_EDGE = "BLEND_MIN_CONTRAST_EDGE";
    public static final String SHADER_UPSCALE_CUT_PARAM_BLEND_MAX_CONTRAST_EDGE = "BLEND_MAX_CONTRAST_EDGE";
    public static final String SHADER_UPSCALE_CUT_PARAM_BLEND_MIN_SHARPNESS = "BLEND_MIN_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT_PARAM_BLEND_MAX_SHARPNESS = "BLEND_MAX_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT_PARAM_STATIC_BLEND_SHARPNESS = "STATIC_BLEND_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT_PARAM_EDGE_USE_FAST_LUMA = "EDGE_USE_FAST_LUMA";
    public static final String SHADER_UPSCALE_CUT_PARAM_EDGE_MIN_VALUE = "EDGE_MIN_VALUE";
    public static final String SHADER_UPSCALE_CUT_PARAM_EDGE_MIN_CONTRAST = "EDGE_MIN_CONTRAST";

    public static final String SHADER_UPSCALE_CUT2_PARAM_USE_DYNAMIC_BLEND = "USE_DYNAMIC_BLEND";
    public static final String SHADER_UPSCALE_CUT2_PARAM_BLEND_MIN_CONTRAST_EDGE = "BLEND_MIN_CONTRAST_EDGE";
    public static final String SHADER_UPSCALE_CUT2_PARAM_BLEND_MAX_CONTRAST_EDGE = "BLEND_MAX_CONTRAST_EDGE";
    public static final String SHADER_UPSCALE_CUT2_PARAM_BLEND_MIN_SHARPNESS = "BLEND_MIN_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT2_PARAM_BLEND_MAX_SHARPNESS = "BLEND_MAX_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT2_PARAM_STATIC_BLEND_SHARPNESS = "STATIC_BLEND_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT2_PARAM_EDGE_USE_FAST_LUMA = "EDGE_USE_FAST_LUMA";
    public static final String SHADER_UPSCALE_CUT2_PARAM_SOFT_EDGES_SHARPENING = "SOFT_EDGES_SHARPENING";
    public static final String SHADER_UPSCALE_CUT2_PARAM_SOFT_EDGES_SHARPENING_AMOUNT = "SOFT_EDGES_SHARPENING_AMOUNT";
    public static final String SHADER_UPSCALE_CUT2_PARAM_HARD_EDGES_SEARCH_MAX_ERROR = "HARD_EDGES_SEARCH_MAX_ERROR";

    public static final String SHADER_UPSCALE_CUT3_PARAM_USE_DYNAMIC_BLEND = "USE_DYNAMIC_BLEND";
    public static final String SHADER_UPSCALE_CUT3_PARAM_BLEND_MIN_CONTRAST_EDGE = "BLEND_MIN_CONTRAST_EDGE";
    public static final String SHADER_UPSCALE_CUT3_PARAM_BLEND_MAX_CONTRAST_EDGE = "BLEND_MAX_CONTRAST_EDGE";
    public static final String SHADER_UPSCALE_CUT3_PARAM_BLEND_MIN_SHARPNESS = "BLEND_MIN_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT3_PARAM_BLEND_MAX_SHARPNESS = "BLEND_MAX_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT3_PARAM_STATIC_BLEND_SHARPNESS = "STATIC_BLEND_SHARPNESS";
    public static final String SHADER_UPSCALE_CUT3_PARAM_EDGE_USE_FAST_LUMA = "EDGE_USE_FAST_LUMA";
    public static final String SHADER_UPSCALE_CUT3_PARAM_SOFT_EDGES_SHARPENING = "SOFT_EDGES_SHARPENING";
    public static final String SHADER_UPSCALE_CUT3_PARAM_SOFT_EDGES_SHARPENING_AMOUNT = "SOFT_EDGES_SHARPENING_AMOUNT";
    public static final String SHADER_UPSCALE_CUT3_PARAM_HARD_EDGES_SEARCH_MAX_ERROR = "HARD_EDGES_SEARCH_MAX_ERROR";
    public static final String SHADER_UPSCALE_CUT3_PARAM_HARD_EDGES_SEARCH_MAX_DISTANCE = "HARD_EDGES_SEARCH_MAX_DISTANCE";

    public static final int ERROR_LOAD_LIBRARY = 0;
    public static final int ERROR_LOAD_GAME = 1;
    public static final int ERROR_GL_NOT_COMPATIBLE = 2;
    public static final int ERROR_SERIALIZATION = 3;
    public static final int ERROR_CHEAT = 4;
    public static final int ERROR_VULKAN_INIT = 5;
    public static final int ERROR_GRAPHICS_API_MISMATCH = 6;
    public static final int ERROR_VULKAN_DEVICE_LOST = 7;
    public static final int ERROR_TEARDOWN_PENDING = 8;
    public static final int ERROR_GENERIC = -1;

    public static final int GRAPHICS_API_OPENGL = 0;
    public static final int GRAPHICS_API_VULKAN = 1;

    private static volatile boolean nativeFileLoggingEnabled = false;
    private static volatile boolean debugLoggingEnabled = false;

    public static synchronized void configureLogging(
        String logFilePath,
        boolean debugLoggingEnabled,
        boolean traceLoggingEnabled,
        boolean glesLoggingEnabled
    ) {
        LibretroDroid.debugLoggingEnabled = debugLoggingEnabled || traceLoggingEnabled;
        if (logFilePath == null || logFilePath.isEmpty()) {
            LibretroDroid.nativeFileLoggingEnabled = false;
        }
        LibretroDroid.nativeFileLoggingEnabled = nativeConfigureLogging(
            logFilePath,
            debugLoggingEnabled,
            traceLoggingEnabled,
            glesLoggingEnabled
        );
    }

    public static boolean isNativeFileLoggingEnabled() {
        return nativeFileLoggingEnabled;
    }

    public static boolean isDebugLoggingEnabled() {
        return debugLoggingEnabled;
    }

    private static native boolean nativeConfigureLogging(
        String logFilePath,
        boolean debugLoggingEnabled,
        boolean traceLoggingEnabled,
        boolean glesLoggingEnabled
    );

    public static native void appendNativeLog(int priority, String tag, String message);
    public static native void flushLogs();

    public static native void setDeviceGLESVersion(int majorVersion, int minorVersion);

    public static void create(
        int GLESVersion,
        String coreFilePath,
        String systemDir,
        String savesDir,
        Variable[] variables,
        GLRetroShader shaderConfig,
        float refreshRate,
        boolean preferLowLatencyAudio,
        boolean enableVirtualFileSystem,
        boolean enableMicrophone,
        boolean enableCoreMessages,
        boolean enableSensors,
        boolean skipDuplicateFrames,
        ImmersiveMode immersiveMode,
        String language
    ) {
        create(
            GLESVersion,
            coreFilePath,
            systemDir,
            savesDir,
            variables,
            shaderConfig,
            refreshRate,
            preferLowLatencyAudio,
            enableVirtualFileSystem,
            enableMicrophone,
            enableCoreMessages,
            enableSensors,
            skipDuplicateFrames,
            immersiveMode,
            language,
            GRAPHICS_API_OPENGL
        );
    }

    public static native void create(
        int GLESVersion,
        String coreFilePath,
        String systemDir,
        String savesDir,
        Variable[] variables,
        GLRetroShader shaderConfig,
        float refreshRate,
        boolean preferLowLatencyAudio,
        boolean enableVirtualFileSystem,
        boolean enableMicrophone,
        boolean enableCoreMessages,
        boolean enableSensors,
        boolean skipDuplicateFrames,
        ImmersiveMode immersiveMode,
        String language,
        int graphicsApi
    );

    public static native void loadGameFromPath(String gameFilePath);
    public static native void loadGameFromBytes(byte[] gameFileBytes);
    public static native void loadGameFromVirtualFiles(List<DetachedVirtualFile> virtualFiles);
    public static native void resume();

    public static native void onSurfaceCreated();
    public static native void onSurfaceChanged(int width, int height);

    public static native void pause();
    public static native void destroy();

    public static native void step(GLRetroView retroView);
    public static native boolean stepFrame(GLRetroView retroView);
    public static native long getUniqueFrameCount();

    public static native void reset();

    public static native void setRumbleEnabled(boolean enabled);
    public static native void setFrameSpeed(int speed);
    public static native void configureRewind(boolean enabled, int maxMemoryMB, int intervalFrames, int maxSingleStateMB);
    public static native void setRewinding(boolean active, int speed);
    public static native boolean isRewinding();
    public static native boolean canRewind();
    public static native float getRewindBufferUsage();
    public static native void clearRewindBuffer();
    public static native void setAudioEnabled(boolean enabled);
    public static native void updateRefreshRate(float refreshRate);
    public static native void setShaderConfig(GLRetroShader shader);
    public static native void setViewport(float x, float y, float width, float height);
    public static native void setViewportAlignment(int viewportAlignment);
    public static native void setAspectRatioMode(int aspectRatioMode);
    public static native void setOverscanCrop(float left, float top, float right, float bottom);

    public static native boolean canSerializeState();
    public static native byte[] serializeState();
    public static native boolean unserializeState(byte[] state);

    public static native void setCheat(int index, boolean enable, String code);
    public static native void resetCheat();

    public static native byte[] serializeSRAM();
    public static native boolean unserializeSRAM(byte[] sram);

    public static native byte[] serializeRTC();
    public static native boolean unserializeRTC(byte[] rtc);

    public static native void updateVariable(Variable variable);
    public static native Variable[] getVariables();
    public static native Variable[] probeVariables(
        String coreFilePath,
        String systemDir,
        String savesDir,
        String language
    );

    public static native int availableDisks();
    public static native int currentDisk();
    public static native void changeDisk(int index);

    public static native void onMotionEvent(int port, int motionSource, float xAxis, float yAxis);
    public static native void onTouchEvent(float xAxis, float yAxis);
    public static native void onTouchPoints(float[] coordinates);
    public static native void setSensorDisplayRotation(int rotation);

    public static native void onKeyEvent(int port, int action, int keyCode);
    public static native boolean setCoreText(int requestId, String text);

    public static native void refreshAspectRatio();
    public static native float getDisplayAspectRatio();
    public static native float[] getRenderedViewport();

    public static native Controller[][] getControllers();
    public static native void setControllerType(int port, int type);

    public static native void initRetroAchievements(
        String username,
        String token,
        boolean hardcore,
        RetroAchievementsListener listener
    );

    public static native void loginRetroAchievements(
        String username,
        String passwordOrToken,
        boolean isPassword
    );

    public static native void loadRetroAchievementsGame(
        int consoleId,
        String hash,
        String gamePath
    );

    public static native String generateRetroAchievementsHash(
        int consoleId,
        String gamePath,
        byte[] buffer
    );

    public static native String generateRetroAchievementsHashFromFd(
        int consoleId,
        int fd,
        String fileName
    );

    public static native String generateRetroAchievementsHashFromVirtualFiles(
        int consoleId,
        List<DetachedVirtualFile> virtualFiles
    );

    public static native void sendRetroAchievementsServerResponse(
        long requestId,
        int statusCode,
        String responseBody
    );

    public static native SevenZipEntryInfo[] listSevenZipEntries(int fd);

    public static native byte[] readSevenZipEntryHead(
        int fd,
        String entryName,
        int maxBytes
    );

    public static native boolean extractSevenZipEntry(
        int fd,
        String entryName,
        String destFilePath
    );

    public static native String[] extractSevenZipAll(
        int fd,
        String destDirPath,
        String[] ignoredEntries
    );

    public static native byte[] readChdDataSectors(
        int fd,
        int dataTrack,
        int firstSector,
        int sectorCount
    );

    public static native boolean isCustomVulkanDriverSupported();

    public static native boolean configureCustomVulkanDriver(
        String hookLibDir,
        String tmpLibDir,
        String customDriverDir,
        String customDriverName,
        String fileRedirectDir,
        boolean enableFileRedirect
    );

    public static native void clearCustomVulkanDriver();

    public static native VulkanSupportInfo queryVulkanSupport();

    public static native String coreIdentity();

    public static native void vkLoadGameFromPath(String gameFilePath, byte[] sram, byte[] rtc);
    public static native void vkLoadGameFromBytes(byte[] gameFileBytes, byte[] sram, byte[] rtc);
    public static native void vkLoadGameFromVirtualFiles(List<DetachedVirtualFile> virtualFiles, byte[] sram, byte[] rtc);

    public static native int vkAttachWindow(Surface surface);
    public static native int vkWindowChanged(int width, int height);
    public static native String vkFailureReason();
    public static native void vkDetachWindow();
    public static native void vkWindowGone();

    public static native void vkTagInput(long eventNanos);
    public static native int vkStepFrame(VulkanRetroView retroView);
    public static native long vkFrameWaitNanos();
    public static native void vkSetLowLatency(boolean enabled);
    public static native boolean vkMailboxActive();
    public static native boolean vkNeedsFramePacer();
    public static native void vkReleaseContext();

    public static native boolean awaitTeardown(long timeoutMs);
}
