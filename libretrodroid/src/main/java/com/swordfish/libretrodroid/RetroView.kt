package com.swordfish.libretrodroid

import android.graphics.RectF
import android.view.SurfaceView
import androidx.lifecycle.LifecycleObserver
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.StateFlow

interface RetroView : LifecycleObserver {

    var audioEnabled: Boolean
    var frameSpeed: Int
    var shader: ShaderConfig
    var viewport: RectF
    var viewportAlignment: ViewportAlignment
    var aspectRatioMode: AspectRatioMode
    var overscanCrop: RectF

    val surfaceView: SurfaceView

    fun queueRenderEvent(r: Runnable)

    fun sendKeyEvent(action: Int, keyCode: Int, port: Int = 0)

    fun sendMotionEvent(source: Int, xAxis: Float, yAxis: Float, port: Int = 0)

    fun canSerializeState(useEmulationThread: Boolean = true): Boolean

    fun serializeState(useEmulationThread: Boolean = true): ByteArray

    fun serializeStateIfReady(timeoutMs: Long = 1000L): ByteArray

    fun setCheat(index: Int, enable: Boolean, code: String, useEmulationThread: Boolean = true)

    fun unserializeState(data: ByteArray, useEmulationThread: Boolean = true): Boolean

    fun serializeSRAM(useEmulationThread: Boolean = true): ByteArray

    fun unserializeSRAM(data: ByteArray, useEmulationThread: Boolean = true): Boolean

    fun serializeRTC(useEmulationThread: Boolean = true): ByteArray

    fun unserializeRTC(data: ByteArray, useEmulationThread: Boolean = true): Boolean

    fun reset(useEmulationThread: Boolean = true)

    fun configureRewind(
        enabled: Boolean,
        maxMemoryMB: Int = 64,
        intervalFrames: Int = 1,
        maxSingleStateMB: Int = 16,
        useEmulationThread: Boolean = true,
    )

    fun setRewinding(active: Boolean, speed: Int = 1)

    fun isRewinding(): Boolean

    fun canRewind(): Boolean

    fun getRewindBufferUsage(): Float

    fun clearRewindBuffer(useEmulationThread: Boolean = true)

    fun getGLRetroEvents(): Flow<GLRetroView.GLRetroEvents>

    fun getGLRetroErrors(): Flow<Int>

    fun getRumbleEvents(): Flow<RumbleEvent>

    fun getCoreEvents(): Flow<CoreEvent>

    fun sendCoreText(requestId: Int, text: String)

    fun getGameAspectRatio(): StateFlow<Float?>

    fun getRenderedViewport(useEmulationThread: Boolean = true): RectF

    fun getControllers(): Array<Array<Controller>>

    fun setControllerType(port: Int, type: Int)

    fun getVariables(): Array<Variable>

    fun updateVariables(vararg variables: Variable)

    fun getAvailableDisks(useEmulationThread: Boolean = true): Int

    fun getCurrentDisk(useEmulationThread: Boolean = true): Int

    fun changeDisk(index: Int, useEmulationThread: Boolean = true)

    companion object {
        const val ERROR_LOAD_LIBRARY = LibretroDroid.ERROR_LOAD_LIBRARY
        const val ERROR_LOAD_GAME = LibretroDroid.ERROR_LOAD_GAME
        const val ERROR_GL_NOT_COMPATIBLE = LibretroDroid.ERROR_GL_NOT_COMPATIBLE
        const val ERROR_SERIALIZATION = LibretroDroid.ERROR_SERIALIZATION
        const val ERROR_CHEAT = LibretroDroid.ERROR_CHEAT
        const val ERROR_VULKAN_INIT = LibretroDroid.ERROR_VULKAN_INIT
        const val ERROR_GRAPHICS_API_MISMATCH = LibretroDroid.ERROR_GRAPHICS_API_MISMATCH
        const val ERROR_VULKAN_DEVICE_LOST = LibretroDroid.ERROR_VULKAN_DEVICE_LOST
        const val ERROR_GENERIC = LibretroDroid.ERROR_GENERIC
    }
}
