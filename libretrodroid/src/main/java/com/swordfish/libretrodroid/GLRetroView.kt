/*
 *     Copyright (C) 2022  Filippo Scognamiglio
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

package com.swordfish.libretrodroid

import android.app.ActivityManager
import android.content.Context
import android.graphics.PointF
import android.graphics.RectF
import android.hardware.display.DisplayManager
import android.opengl.GLSurfaceView
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Display
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceView
import android.view.WindowManager
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.OnLifecycleEvent
import androidx.lifecycle.coroutineScope
import com.swordfish.libretrodroid.KtUtils.awaitUninterruptibly
import com.swordfish.libretrodroid.gamepad.GamepadsManager
import kotlinx.coroutines.GlobalScope
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import java.util.Locale
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import javax.microedition.khronos.egl.EGLConfig
import javax.microedition.khronos.opengles.GL10
import kotlin.properties.Delegates

class GLRetroView(
    context: Context,
    private val data: GLRetroViewData,
) : GLSurfaceView(context), RetroView {

    override var audioEnabled: Boolean by Delegates.observable(true) { _, _, value ->
        LibretroDroid.setAudioEnabled(value)
    }

    override var frameSpeed: Int by Delegates.observable(1) { _, _, value ->
        LibretroDroid.setFrameSpeed(value)
    }

    override var shader: ShaderConfig by Delegates.observable(data.shader) { _, _, value ->
        val resolved = buildShader(value)
        queueEvent {
            LibretroDroid.setShaderConfig(resolved)
        }
        requestRender()
    }

    override var viewport: RectF by Delegates.observable(RectF(0f, 0f, 1f, 1f)) { _, _, value ->
        runOnEmulationThread(true) {
            LibretroDroid.setViewport(value.left, value.top, value.width(), value.height())
        }
    }

    override var viewportAlignment: ViewportAlignment by Delegates.observable(ViewportAlignment.CENTER) { _, _, value ->
        queueEvent {
            LibretroDroid.setViewportAlignment(value.value)
        }
        requestRender()
    }

    override var aspectRatioMode: AspectRatioMode by Delegates.observable(data.aspectRatioMode) { _, _, value ->
        runOnEmulationThread(true) {
            LibretroDroid.setAspectRatioMode(value.value)
        }
        requestRender()
    }

    override var overscanCrop: RectF by Delegates.observable(data.overscanCrop) { _, _, value ->
        queueEvent {
            LibretroDroid.setOverscanCrop(value.left, value.top, value.right, value.bottom)
            publishDisplayAspectRatio()
        }
        requestRender()
    }

    private val openGLESVersion: Int
    private val openGLESMinorVersion: Int

    @Volatile
    private var isGameLoaded = false
    @Volatile
    private var isEmulationReady = false
    @Volatile
    private var isAborted = false
    @Volatile
    private var isDestroyed = false

    private class PendingActiveGLTask<T>(
        private val block: () -> T,
        fallbackValue: T,
    ) {
        private val executed = AtomicBoolean(false)
        private val latch = CountDownLatch(1)
        @Volatile
        var result: T = fallbackValue
            private set
        @Volatile
        var error: Throwable? = null
            private set
        @Volatile
        var cancelled: Boolean = false
            private set

        fun runIfPending() {
            if (executed.compareAndSet(false, true)) {
                try {
                    result = block()
                } catch (t: Throwable) {
                    error = t
                } finally {
                    latch.countDown()
                }
            }
        }

        fun cancel() {
            if (executed.compareAndSet(false, true)) {
                cancelled = true
                latch.countDown()
            }
        }

        fun await(timeoutMs: Long): Boolean {
            return if (timeoutMs > 0L) {
                runCatching { latch.await(timeoutMs, TimeUnit.MILLISECONDS) }.getOrDefault(false)
            } else {
                latch.awaitUninterruptibly()
                true
            }
        }
    }

    private val pendingActiveGLTasks = ConcurrentLinkedQueue<PendingActiveGLTask<*>>()
    private val pendingEmulationTasks = ConcurrentLinkedQueue<PendingActiveGLTask<*>>()

    private val retroGLEventsSubject =
        MutableSharedFlow<GLRetroEvents>(
            replay = 1,
            extraBufferCapacity = 8,
            onBufferOverflow = BufferOverflow.DROP_OLDEST,
        )
    private val retroGLIssuesErrors = MutableSharedFlow<Int>(1)

    private val rumbleEventsSubject = MutableSharedFlow<RumbleEvent>()
    private val gameAspectRatioFlow = MutableStateFlow<Float?>(null)

    private var lifecycle: Lifecycle? = null
    private var lastReportedRefreshRate: Float = 60f
    private var displayManager: DisplayManager? = null
    private var displayListener: DisplayManager.DisplayListener? = null
    private var activeTouchPointerId: Int = MotionEvent.INVALID_POINTER_ID

    init {
        val (majorVersion, minorVersion) = resolveGLESVersion(context)
        openGLESVersion = majorVersion
        openGLESMinorVersion = minorVersion
        preserveEGLContextOnPause = true
        setEGLContextClientVersion(openGLESVersion)
        // Frontend presentation only draws a textured quad to FBO 0 and never uses a window depth buffer.
        setEGLConfigChooser(8, 8, 8, 8, 0, 0)
        setRenderer(Renderer())
        keepScreenOn = true
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_CREATE)
    fun onCreate(lifecycleOwner: LifecycleOwner) = catchExceptions {
        lifecycle = lifecycleOwner.lifecycle
        val initialRefreshRate = getDefaultRefreshRate()
        lastReportedRefreshRate = initialRefreshRate
        LibretroDroid.setDeviceGLESVersion(openGLESVersion, openGLESMinorVersion)
        LibretroDroid.create(
            openGLESVersion,
            data.coreFilePath,
            data.systemDirectory,
            data.savesDirectory,
            data.variables,
            buildShader(data.shader),
            initialRefreshRate,
            data.preferLowLatencyAudio,
            data.gameVirtualFiles.isNotEmpty(),
            data.enableMicrophone,
            data.skipDuplicateFrames,
            data.immersiveMode,
            getDeviceLanguage()
        )
        LibretroDroid.setRumbleEnabled(data.rumbleEventsEnabled)
        LibretroDroid.setViewportAlignment(data.viewportAlignment.value)
        LibretroDroid.setAspectRatioMode(data.aspectRatioMode.value)
        LibretroDroid.setOverscanCrop(
            data.overscanCrop.left,
            data.overscanCrop.top,
            data.overscanCrop.right,
            data.overscanCrop.bottom
        )
    }

    override fun queueEvent(r: Runnable?) {
        if (isDestroyed || isAborted || r == null) {
            return
        }
        super.queueEvent(r)
    }

    override val surfaceView: SurfaceView
        get() = this

    override fun queueRenderEvent(r: Runnable) {
        queueEvent(r)
    }

    override fun onDetachedFromWindow() {
        isDestroyed = true
        cancelPendingTasks(pendingActiveGLTasks)
        cancelPendingTasks(pendingEmulationTasks)
        super.onDetachedFromWindow()
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_DESTROY)
    fun onDestroy() {
        isDestroyed = true
        cancelPendingTasks(pendingActiveGLTasks)
        cancelPendingTasks(pendingEmulationTasks)
        runCatching { unregisterDisplayListener() }
        runCatching { LibretroDroid.destroy() }
        lifecycle = null
    }

    private fun getDeviceLanguage() = Locale.getDefault().language

    @Suppress("DEPRECATION")
    private fun getDefaultRefreshRate(): Float {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            runCatching { context.display?.refreshRate }
                .getOrNull()
                ?.takeIf { it > 0f }
                ?.let { return it }
        }
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        dm?.getDisplay(Display.DEFAULT_DISPLAY)
            ?.refreshRate
            ?.takeIf { it > 0f }
            ?.let { return it }
        return (context.getSystemService(Context.WINDOW_SERVICE) as WindowManager).defaultDisplay.refreshRate
    }

    private fun registerDisplayListener() {
        if (displayListener != null) return
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager ?: return
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit
            override fun onDisplayRemoved(displayId: Int) = Unit
            override fun onDisplayChanged(displayId: Int) {
                if (displayId == currentDisplayId()) {
                    val updatedRate = dm.getDisplay(displayId)?.refreshRate
                    syncRefreshRateIfChanged(updatedRate)
                }
            }
        }
        dm.registerDisplayListener(listener, Handler(Looper.getMainLooper()))
        displayManager = dm
        displayListener = listener
    }

    private fun unregisterDisplayListener() {
        displayListener?.let { listener ->
            displayManager?.unregisterDisplayListener(listener)
        }
        displayListener = null
        displayManager = null
    }

    private fun currentDisplayId(): Int {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            runCatching { context.display?.displayId }
                .getOrNull()
                ?.let { return it }
        }
        @Suppress("DEPRECATION")
        return (context.getSystemService(Context.WINDOW_SERVICE) as WindowManager).defaultDisplay.displayId
    }

    private fun syncRefreshRateIfChanged(reportedRefreshRate: Float? = null) {
        val currentRefreshRate = reportedRefreshRate?.takeIf { it > 0f } ?: getDefaultRefreshRate()
        if (currentRefreshRate > 0f && kotlin.math.abs(currentRefreshRate - lastReportedRefreshRate) > 0.5f) {
            lastReportedRefreshRate = currentRefreshRate
            LibretroDroid.updateRefreshRate(currentRefreshRate)
        }
    }

    override fun sendKeyEvent(action: Int, keyCode: Int, port: Int) {
        queueEvent { LibretroDroid.onKeyEvent(port, action, keyCode) }
    }

    override fun sendMotionEvent(source: Int, xAxis: Float, yAxis: Float, port: Int) {
        queueEvent { LibretroDroid.onMotionEvent(port, source, xAxis, yAxis) }
    }

    override fun onTouchEvent(event: MotionEvent?): Boolean {
        if (event == null || width <= 0 || height <= 0) {
            return true
        }

        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val x = event.getX(0)
                val y = event.getY(0)
                if (isPointInsideViewport(x, y)) {
                    activeTouchPointerId = event.getPointerId(0)
                    val position = normalizeTouchCoordinates(x, y)
                    LibretroDroid.onTouchEvent(position.x, position.y)
                } else {
                    activeTouchPointerId = MotionEvent.INVALID_POINTER_ID
                }
            }

            MotionEvent.ACTION_POINTER_DOWN -> {
                if (activeTouchPointerId == MotionEvent.INVALID_POINTER_ID) {
                    val index = event.actionIndex
                    val x = event.getX(index)
                    val y = event.getY(index)
                    if (isPointInsideViewport(x, y)) {
                        activeTouchPointerId = event.getPointerId(index)
                        val position = normalizeTouchCoordinates(x, y)
                        LibretroDroid.onTouchEvent(position.x, position.y)
                    }
                }
            }

            MotionEvent.ACTION_MOVE -> {
                if (activeTouchPointerId != MotionEvent.INVALID_POINTER_ID) {
                    val index = event.findPointerIndex(activeTouchPointerId)
                    if (index != -1) {
                        val position = normalizeTouchCoordinates(event.getX(index), event.getY(index))
                        LibretroDroid.onTouchEvent(position.x, position.y)
                    } else {
                        activeTouchPointerId = MotionEvent.INVALID_POINTER_ID
                        LibretroDroid.onTouchEvent(TOUCH_EVENT_OUTSIDE.x, TOUCH_EVENT_OUTSIDE.y)
                    }
                }
            }

            MotionEvent.ACTION_POINTER_UP -> {
                val liftedIndex = event.actionIndex
                if (event.getPointerId(liftedIndex) == activeTouchPointerId) {
                    val nextIndex =
                        (0 until event.pointerCount).firstOrNull { index ->
                            index != liftedIndex && isPointInsideViewport(event.getX(index), event.getY(index))
                        }
                    if (nextIndex != null) {
                        activeTouchPointerId = event.getPointerId(nextIndex)
                        val position = normalizeTouchCoordinates(event.getX(nextIndex), event.getY(nextIndex))
                        LibretroDroid.onTouchEvent(position.x, position.y)
                    } else {
                        activeTouchPointerId = MotionEvent.INVALID_POINTER_ID
                        LibretroDroid.onTouchEvent(TOUCH_EVENT_OUTSIDE.x, TOUCH_EVENT_OUTSIDE.y)
                    }
                }
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (activeTouchPointerId != MotionEvent.INVALID_POINTER_ID) {
                    activeTouchPointerId = MotionEvent.INVALID_POINTER_ID
                    LibretroDroid.onTouchEvent(TOUCH_EVENT_OUTSIDE.x, TOUCH_EVENT_OUTSIDE.y)
                }
            }
        }

        return true
    }

    private fun isPointInsideViewport(x: Float, y: Float): Boolean {
        val normalizedX = x / width
        val normalizedY = y / height
        return normalizedX in viewport.left..viewport.right &&
            normalizedY in viewport.top..viewport.bottom
    }

    private fun clamp(x: Float, min: Float, max: Float) = minOf(maxOf(x, min), max)

    private fun normalizeTouchCoordinates(x: Float, y: Float): PointF {
        val x = clamp(2f * x / width - 1f, -1f, +1f)
        val y = clamp(2f * y / height - 1f, -1f, +1f)
        return PointF(x, y)
    }

    override fun canSerializeState(useEmulationThread: Boolean): Boolean {
        return runOnEmulationThread(useEmulationThread) {
            LibretroDroid.canSerializeState()
        }
    }

    override fun serializeState(useEmulationThread: Boolean): ByteArray {
        return runOnActiveGLThread(useEmulationThread, 5000L, ByteArray(0)) {
            LibretroDroid.serializeState()
        }
    }

    /**
     * Captures a save state on the active GL frame loop when rendering is live so HW cores
     * have a bound EGL context, falling back to direct serialization only if the wait times out or
     * rendering is already paused (native code refuses HW off-context serialization safely).
     */
    override fun serializeStateIfReady(timeoutMs: Long): ByteArray {
        if (Thread.currentThread().name.startsWith("GLThread")) {
            return LibretroDroid.serializeState()
        }
        if (isGameLoaded && isEmulationReady && !isDestroyed && !isAborted) {
            val (completed, bytes) = submitPendingActiveGLTask(timeoutMs, ByteArray(0)) {
                LibretroDroid.serializeState()
            }
            if (completed) {
                return bytes
            }
        }
        return LibretroDroid.serializeState()
    }

    override fun setCheat(index: Int, enable: Boolean, code: String, useEmulationThread: Boolean) {
        runOnEmulationThread(useEmulationThread) {
            LibretroDroid.setCheat(index, enable, code)
        }
    }

    override fun unserializeState(data: ByteArray, useEmulationThread: Boolean): Boolean {
        return runOnActiveGLThread(useEmulationThread, 5000L, false) {
            LibretroDroid.unserializeState(data)
        }
    }

    override fun serializeSRAM(useEmulationThread: Boolean): ByteArray {
        return runOnEmulationThread(useEmulationThread) {
            LibretroDroid.serializeSRAM()
        }
    }

    override fun unserializeSRAM(data: ByteArray, useEmulationThread: Boolean): Boolean {
        return runOnEmulationThread(useEmulationThread) {
            LibretroDroid.unserializeSRAM(data)
        }
    }

    override fun serializeRTC(useEmulationThread: Boolean): ByteArray {
        return runOnEmulationThread(useEmulationThread) {
            LibretroDroid.serializeRTC()
        }
    }

    override fun unserializeRTC(data: ByteArray, useEmulationThread: Boolean): Boolean {
        return runOnEmulationThread(useEmulationThread) {
            LibretroDroid.unserializeRTC(data)
        }
    }

    override fun reset(useEmulationThread: Boolean) = runOnActiveGLThread(useEmulationThread, 5000L, Unit) {
        LibretroDroid.reset()
    }

    override fun configureRewind(
        enabled: Boolean,
        maxMemoryMB: Int,
        intervalFrames: Int,
        maxSingleStateMB: Int,
        useEmulationThread: Boolean,
    ) = runOnEmulationThread(useEmulationThread) {
        LibretroDroid.configureRewind(enabled, maxMemoryMB, intervalFrames, maxSingleStateMB)
    }

    override fun setRewinding(active: Boolean, speed: Int) {
        LibretroDroid.setRewinding(active, speed)
    }

    override fun isRewinding(): Boolean = LibretroDroid.isRewinding()

    override fun canRewind(): Boolean = LibretroDroid.canRewind()

    override fun getRewindBufferUsage(): Float = LibretroDroid.getRewindBufferUsage()

    override fun clearRewindBuffer(useEmulationThread: Boolean) = runOnEmulationThread(useEmulationThread) {
        LibretroDroid.clearRewindBuffer()
    }

    override fun getGLRetroEvents(): Flow<GLRetroEvents> {
        return retroGLEventsSubject
    }

    override fun getGLRetroErrors(): Flow<Int> {
        return retroGLIssuesErrors
    }

    override fun getRumbleEvents(): Flow<RumbleEvent> {
        return rumbleEventsSubject
    }

    override fun getGameAspectRatio(): StateFlow<Float?> {
        return gameAspectRatioFlow.asStateFlow()
    }

    override fun getRenderedViewport(useEmulationThread: Boolean): RectF {
        val bounds = runOnEmulationThread(useEmulationThread) {
            LibretroDroid.getRenderedViewport()
        }
        return if (bounds != null && bounds.size == 4 && bounds[2] > bounds[0] && bounds[3] > bounds[1]) {
            RectF(bounds[0], bounds[1], bounds[2], bounds[3])
        } else {
            RectF(viewport)
        }
    }

    override fun getControllers(): Array<Array<Controller>> {
        return LibretroDroid.getControllers()
    }

    override fun setControllerType(port: Int, type: Int) {
        LibretroDroid.setControllerType(port, type)
    }

    override fun getVariables(): Array<Variable> {
        return LibretroDroid.getVariables()
    }

    override fun updateVariables(vararg variables: Variable) {
        variables.forEach {
            LibretroDroid.updateVariable(it)
        }
    }

    override fun getAvailableDisks(useEmulationThread: Boolean): Int {
        return runOnEmulationThread(useEmulationThread) { LibretroDroid.availableDisks() }
    }

    override fun getCurrentDisk(useEmulationThread: Boolean): Int {
        return runOnEmulationThread(useEmulationThread) { LibretroDroid.currentDisk() }
    }

    override fun changeDisk(index: Int, useEmulationThread: Boolean) {
        runOnEmulationThread(useEmulationThread) { LibretroDroid.changeDisk(index) }
    }

    private fun resolveGLESVersion(context: Context): Pair<Int, Int> {
        val activityManager = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
        val reqVersion = activityManager.deviceConfigurationInfo.reqGlEsVersion
        return if (reqVersion >= 0x30000) {
            3 to (reqVersion and 0xFFFF)
        } else {
            2 to 0
        }
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        val mappedKey = GamepadsManager.getGamepadKeyEvent(keyCode)
        val port = (event?.device?.controllerNumber ?: 0) - 1

        if (event != null && port >= 0 && keyCode in GamepadsManager.GAMEPAD_KEYS) {
            sendKeyEvent(KeyEvent.ACTION_DOWN, mappedKey, port)
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent?): Boolean {
        val mappedKey = GamepadsManager.getGamepadKeyEvent(keyCode)
        val port = (event?.device?.controllerNumber ?: 0) - 1

        if (event != null && port >= 0 && keyCode in GamepadsManager.GAMEPAD_KEYS) {
            sendKeyEvent(KeyEvent.ACTION_UP, mappedKey, port)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    override fun onGenericMotionEvent(event: MotionEvent?): Boolean {
        val port = (event?.device?.controllerNumber ?: 0) - 1
        if (port >= 0) {
            if (((event?.source ?: 0) and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK && event != null) {
                sendMotionEvent(
                    MOTION_SOURCE_DPAD,
                    event.getAxisValue(MotionEvent.AXIS_HAT_X),
                    event.getAxisValue(MotionEvent.AXIS_HAT_Y),
                    port
                )
                sendMotionEvent(
                    MOTION_SOURCE_ANALOG_LEFT,
                    event.getAxisValue(MotionEvent.AXIS_X),
                    event.getAxisValue(MotionEvent.AXIS_Y),
                    port
                )
                sendMotionEvent(
                    MOTION_SOURCE_ANALOG_RIGHT,
                    event.getAxisValue(MotionEvent.AXIS_Z),
                    event.getAxisValue(MotionEvent.AXIS_RZ),
                    port
                )
            }
        }
        return super.onGenericMotionEvent(event)
    }

    // These functions are called only after the GLSurfaceView has been created.
    private inner class RenderLifecycleObserver : LifecycleObserver {
        @OnLifecycleEvent(Lifecycle.Event.ON_RESUME)
        private fun resume() = catchExceptions {
            syncRefreshRateIfChanged()
            registerDisplayListener()
            LibretroDroid.resume()
            onResume()
            isEmulationReady = true
        }

        @OnLifecycleEvent(Lifecycle.Event.ON_PAUSE)
        private fun pause() = catchExceptions {
            unregisterDisplayListener()
            isEmulationReady = false
            onPause()
            LibretroDroid.pause()
        }
    }

    inner class Renderer : GLSurfaceView.Renderer {
        override fun onDrawFrame(gl: GL10) = catchExceptions {
            if (isGameLoaded) {
                drainPendingActiveGLTasks()
            }
            if (isEmulationReady) {
                val stepped = LibretroDroid.stepFrame(this@GLRetroView)
                publishDisplayAspectRatio()
                if (stepped) {
                    retroGLEventsSubject.tryEmit(GLRetroEvents.FrameRendered)
                }
            }
        }

        override fun onSurfaceChanged(gl: GL10, width: Int, height: Int) = catchExceptions {
            Thread.currentThread().priority = Thread.MAX_PRIORITY
            LibretroDroid.onSurfaceChanged(width, height)
        }


        override fun onSurfaceCreated(gl: GL10, config: EGLConfig) = catchExceptions {
            Thread.currentThread().priority = Thread.MAX_PRIORITY
            initializeCore()
        }
    }

    // These functions are called from the GL thread.
    private fun initializeCore() = catchExceptions {
        if (!isGameLoaded) {
            when {
                data.gameFilePath != null -> loadGameFromPath(data.gameFilePath!!)
                data.gameFileBytes != null -> loadGameFromBytes(data.gameFileBytes!!)
                data.gameVirtualFiles.isNotEmpty() -> loadGameFromVirtualFiles(data.gameVirtualFiles)
            }
            data.saveRAMState?.let {
                LibretroDroid.unserializeSRAM(it)
                data.saveRAMState = null
            }
            data.rtcState?.let {
                LibretroDroid.unserializeRTC(it)
                data.rtcState = null
            }
            LibretroDroid.onSurfaceCreated()
            LibretroDroid.refreshAspectRatio()
            publishDisplayAspectRatio()
            isGameLoaded = true

            KtUtils.runOnUIThread {
                lifecycle?.addObserver(RenderLifecycleObserver())
            }
        } else {
            // Re-initialize GL video resources and HW context on EGL context recreation.
            LibretroDroid.onSurfaceCreated()
            LibretroDroid.refreshAspectRatio()
            publishDisplayAspectRatio()
        }
        retroGLEventsSubject.tryEmit(GLRetroEvents.SurfaceCreated)
    }

    private fun loadGameFromVirtualFiles(virtualFiles: List<VirtualFile>) {
        val detachedVirtualFiles = virtualFiles
            .map { DetachedVirtualFile(it.virtualPath, it.fileDescriptor.detachFd()) }
        LibretroDroid.loadGameFromVirtualFiles(detachedVirtualFiles)
    }

    private fun loadGameFromBytes(gameFileBytes: ByteArray) {
        LibretroDroid.loadGameFromBytes(gameFileBytes)
    }

    private fun loadGameFromPath(gameFilePath: String) {
        LibretroDroid.loadGameFromPath(gameFilePath)
    }

    private fun catchExceptions(block: () -> Unit) {
        try {
            if (isAborted) return
            block()
        } catch (e: RetroException) {
            isAborted = true
            cancelPendingTasks(pendingActiveGLTasks)
            cancelPendingTasks(pendingEmulationTasks)
            GlobalScope.launch {
                retroGLIssuesErrors.emit(e.errorCode)
            }
        } catch (e: Exception) {
            Log.e(TAG_LOG, "Error in GLRetroView", e)
            GlobalScope.launch {
                retroGLIssuesErrors.emit(LibretroDroid.ERROR_GENERIC)
            }
        }
    }

    private fun drainPendingActiveGLTasks() {
        while (!isDestroyed) {
            val task = pendingActiveGLTasks.poll() ?: break
            task.runIfPending()
        }
    }

    private fun cancelPendingTasks(queue: ConcurrentLinkedQueue<PendingActiveGLTask<*>>) {
        while (true) {
            val task = queue.poll() ?: break
            task.cancel()
        }
    }

    private fun <T> submitPendingActiveGLTask(
        timeoutMs: Long,
        fallbackValue: T,
        block: () -> T,
    ): Pair<Boolean, T> {
        val task = PendingActiveGLTask(block, fallbackValue)
        pendingActiveGLTasks.add(task)
        if (isDestroyed || isAborted) {
            task.cancel()
            pendingActiveGLTasks.remove(task)
            return false to fallbackValue
        }
        requestRender()
        val completed = task.await(timeoutMs)
        if (!completed) {
            task.cancel()
            pendingActiveGLTasks.remove(task)
        }
        task.error?.let { throw it }
        val executedSuccessfully = completed && !task.cancelled
        return executedSuccessfully to task.result
    }

    private fun <T> runOnActiveGLThread(
        useEmulationThread: Boolean,
        timeoutMs: Long,
        fallbackValue: T,
        block: () -> T,
    ): T {
        if (!useEmulationThread) {
            return block()
        }
        if (Thread.currentThread().name.startsWith("GLThread")) {
            return block()
        }
        val (_, value) = submitPendingActiveGLTask(timeoutMs, fallbackValue, block)
        return value
    }

    private fun <T> runOnEmulationThread(useEmulationThread: Boolean, block: () -> T): T {
        if (!useEmulationThread || Thread.currentThread().name.startsWith("GLThread")) {
            return block()
        }

        @Suppress("UNCHECKED_CAST")
        val task = PendingActiveGLTask(block, null as T)
        pendingEmulationTasks.add(task)
        if (isDestroyed || isAborted) {
            task.cancel()
            pendingEmulationTasks.remove(task)
            throw IllegalStateException("GLRetroView is destroyed or aborted")
        }
        queueEvent {
            pendingEmulationTasks.remove(task)
            task.runIfPending()
        }
        if (isDestroyed || isAborted) {
            task.cancel()
            pendingEmulationTasks.remove(task)
            throw IllegalStateException("GLRetroView is destroyed or aborted")
        }

        task.await(0L)
        task.error?.let { throw it }
        if (task.cancelled) {
            throw IllegalStateException("GLRetroView task was cancelled")
        }
        return task.result
    }

    private fun buildShader(config: ShaderConfig): GLRetroShader {
        return when (config) {
            is ShaderConfig.Default -> GLRetroShader(LibretroDroid.SHADER_DEFAULT)
            is ShaderConfig.CRT -> GLRetroShader(LibretroDroid.SHADER_CRT)
            is ShaderConfig.LCD -> GLRetroShader(LibretroDroid.SHADER_LCD)
            is ShaderConfig.Sharp -> GLRetroShader(LibretroDroid.SHADER_SHARP)
            is ShaderConfig.AANN -> GLRetroShader(LibretroDroid.SHADER_AANN)
            is ShaderConfig.PixelAA -> GLRetroShader(LibretroDroid.SHADER_PIXEL_AA)
            is ShaderConfig.Smuberstep -> GLRetroShader(LibretroDroid.SHADER_SMUBERSTEP)
            is ShaderConfig.Pixellate -> GLRetroShader(LibretroDroid.SHADER_PIXELLATE)
            is ShaderConfig.SharpBilinear -> GLRetroShader(LibretroDroid.SHADER_SHARP_BILINEAR)
            is ShaderConfig.ZFastCRT -> GLRetroShader(LibretroDroid.SHADER_ZFAST_CRT)
            is ShaderConfig.FakeCRTGeom -> GLRetroShader(LibretroDroid.SHADER_FAKE_CRT_GEOM)
            is ShaderConfig.CRTGeom -> GLRetroShader(LibretroDroid.SHADER_CRT_GEOM)
            is ShaderConfig.DOT -> GLRetroShader(LibretroDroid.SHADER_DOT)
            is ShaderConfig.LCDGridV2 -> GLRetroShader(LibretroDroid.SHADER_LCD_GRID_V2)
            is ShaderConfig.RetroV2 -> GLRetroShader(LibretroDroid.SHADER_RETRO_V2)
            is ShaderConfig.SuperEagle -> GLRetroShader(LibretroDroid.SHADER_SUPEREAGLE)
            is ShaderConfig.SABR -> GLRetroShader(LibretroDroid.SHADER_SABR)
            is ShaderConfig.MixFrames -> GLRetroShader(LibretroDroid.SHADER_MIX_FRAMES)
            is ShaderConfig.XBRZFreescale -> GLRetroShader(LibretroDroid.SHADER_XBRZ_FREESCALE)
            is ShaderConfig.ThreeXBRZ -> GLRetroShader(LibretroDroid.SHADER_3XBRZ)
            is ShaderConfig.ScaleFX -> GLRetroShader(LibretroDroid.SHADER_SCALEFX)
            is ShaderConfig.ScaleFXHybrid -> GLRetroShader(LibretroDroid.SHADER_SCALEFX_HYBRID)
            is ShaderConfig.ScaleFXRAA -> GLRetroShader(LibretroDroid.SHADER_SCALEFX_RAA)
            is ShaderConfig.FidelityFXCAS -> GLRetroShader(
                LibretroDroid.SHADER_FIDELITYFX_CAS,
                buildParams(
                    LibretroDroid.SHADER_PARAM_CAS_STRENGTH to toParam(
                        (if (config.strength.isFinite()) config.strength else 0.65f).coerceIn(0f, 1f)
                    ),
                )
            )
            is ShaderConfig.WithMotionBlur -> {
                val baseShader = buildShader(config.base)
                GLRetroShader(
                    baseShader.type,
                    baseShader.params + (LibretroDroid.SHADER_PARAM_MIX_FRAMES to "1"),
                )
            }
            is ShaderConfig.WithCAS -> {
                val baseShader = buildShader(config.base)
                GLRetroShader(
                    baseShader.type,
                    baseShader.params + mapOf(
                        LibretroDroid.SHADER_PARAM_CAS_SHARPEN to "1",
                        LibretroDroid.SHADER_PARAM_CAS_STRENGTH to toParam(
                            (if (config.strength.isFinite()) config.strength else 0.65f).coerceIn(0f, 1f)
                        ),
                    ),
                )
            }
            is ShaderConfig.CUT -> GLRetroShader(
                LibretroDroid.SHADER_UPSCALE_CUT,
                buildParams(
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_USE_DYNAMIC_BLEND to toParam(config.useDynamicBlend),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MIN_CONTRAST_EDGE to toParam(config.blendMinContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MAX_CONTRAST_EDGE to toParam(config.blendMaxContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MIN_SHARPNESS to toParam(config.blendMinSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MAX_SHARPNESS to toParam(config.blendMaxSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_STATIC_BLEND_SHARPNESS to toParam(config.staticSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_EDGE_USE_FAST_LUMA to toParam(config.edgeUseFastLuma),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_EDGE_MIN_VALUE to toParam(config.edgeMinValue),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_EDGE_MIN_CONTRAST to toParam(config.edgeMinContrast),
                )
            )

            is ShaderConfig.CUT2 -> GLRetroShader(
                LibretroDroid.SHADER_UPSCALE_CUT2,
                buildParams(
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_USE_DYNAMIC_BLEND to toParam(config.useDynamicBlend),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MIN_CONTRAST_EDGE to toParam(config.blendMinContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MAX_CONTRAST_EDGE to toParam(config.blendMaxContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MIN_SHARPNESS to toParam(config.blendMinSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MAX_SHARPNESS to toParam(config.blendMaxSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_STATIC_BLEND_SHARPNESS to toParam(config.staticSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_EDGE_USE_FAST_LUMA to toParam(config.edgeUseFastLuma),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_SOFT_EDGES_SHARPENING to toParam(config.softEdgesSharpening),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_SOFT_EDGES_SHARPENING_AMOUNT to toParam(config.softEdgesSharpeningAmount),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_HARD_EDGES_SEARCH_MAX_ERROR to toParam(config.hardEdgesSearchMaxError),
                )
            )

            is ShaderConfig.CUT3 -> GLRetroShader(
                LibretroDroid.SHADER_UPSCALE_CUT3,
                buildParams(
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_USE_DYNAMIC_BLEND to toParam(config.useDynamicBlend),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MIN_CONTRAST_EDGE to toParam(config.blendMinContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MAX_CONTRAST_EDGE to toParam(config.blendMaxContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MIN_SHARPNESS to toParam(config.blendMinSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MAX_SHARPNESS to toParam(config.blendMaxSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_STATIC_BLEND_SHARPNESS to toParam(config.staticSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_EDGE_USE_FAST_LUMA to toParam(config.edgeUseFastLuma),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_SOFT_EDGES_SHARPENING to toParam(config.softEdgesSharpening),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_SOFT_EDGES_SHARPENING_AMOUNT to toParam(config.softEdgesSharpeningAmount),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_HARD_EDGES_SEARCH_MAX_ERROR to toParam(config.hardEdgesSearchMaxError),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_HARD_EDGES_SEARCH_MAX_DISTANCE to toParam(config.hardEdgesSearchMaxDistance),
                )
            )
        }
    }

    private fun toParam(param: Float): String {
        return param.toString()
    }

    private fun toParam(param: Boolean): String {
        return if (param) {
            "1"
        } else {
            "0"
        }
    }

    private fun toParam(param: Int): String {
        return param.toString()
    }

    private fun buildParams(vararg pairs: Pair<String, String?>): Map<String, String> {
        return pairs
            .filter { (key, value) -> value != null }
            .associate { (key, value) -> key to value!! }
    }

    /** This function gets called from the jni side.*/
    private fun sendRumbleEvent(port: Int, strengthWeak: Float, strengthStrong: Float) {
        lifecycle?.coroutineScope?.launch {
            rumbleEventsSubject.emit(RumbleEvent(port, strengthWeak, strengthStrong))
        }
    }

    private fun publishDisplayAspectRatio() {
        val ratio = LibretroDroid.getDisplayAspectRatio()
        if (ratio > 0f && gameAspectRatioFlow.value != ratio) {
            gameAspectRatioFlow.value = ratio
        }
    }

    private fun refreshAspectRatio() {
        runOnEmulationThread(true) {
            LibretroDroid.refreshAspectRatio()
            publishDisplayAspectRatio()
        }
    }

    sealed class GLRetroEvents {
        object FrameRendered : GLRetroEvents()
        object SurfaceCreated : GLRetroEvents()
    }

    companion object {
        private val TAG_LOG = GLRetroView::class.java.simpleName

        const val MOTION_SOURCE_DPAD = LibretroDroid.MOTION_SOURCE_DPAD
        const val MOTION_SOURCE_ANALOG_LEFT = LibretroDroid.MOTION_SOURCE_ANALOG_LEFT
        const val MOTION_SOURCE_ANALOG_RIGHT = LibretroDroid.MOTION_SOURCE_ANALOG_RIGHT
        const val MOTION_SOURCE_POINTER = LibretroDroid.MOTION_SOURCE_POINTER

        const val ERROR_LOAD_LIBRARY = LibretroDroid.ERROR_LOAD_LIBRARY
        const val ERROR_LOAD_GAME = LibretroDroid.ERROR_LOAD_GAME
        const val ERROR_GL_NOT_COMPATIBLE = LibretroDroid.ERROR_GL_NOT_COMPATIBLE
        const val ERROR_SERIALIZATION = LibretroDroid.ERROR_SERIALIZATION
        const val ERROR_CHEAT = LibretroDroid.ERROR_CHEAT
        const val ERROR_GENERIC = LibretroDroid.ERROR_GENERIC

        private val TOUCH_EVENT_OUTSIDE = PointF(-10f, 10f)
    }
}
