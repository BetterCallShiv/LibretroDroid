package com.swordfish.libretrodroid

import android.content.Context
import android.graphics.RectF
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.view.Choreographer
import android.view.Display
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.OnLifecycleEvent
import androidx.lifecycle.coroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.receiveAsFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock
import kotlin.properties.Delegates

class VulkanRetroView(
    context: Context,
    private val data: GLRetroViewData
) : SurfaceView(context), SurfaceHolder.Callback, RetroView {

    private sealed class WindowEvent {
        class Attach(val surface: Surface) : WindowEvent()
        class Changed(val width: Int, val height: Int) : WindowEvent()
        class Detach(val done: CountDownLatch) : WindowEvent()
    }

    private class RenderTask(private val runnable: Runnable) {
        private val state = AtomicInteger(TASK_PENDING)
        private val done = CountDownLatch(1)

        fun run() {
            if (!state.compareAndSet(TASK_PENDING, TASK_RUNNING)) {
                done.countDown()
                return
            }
            try {
                runnable.run()
            } catch (e: Exception) {
                LrdLog.e(TAG_LOG, "Render task failed", e)
            } finally {
                state.set(TASK_DONE)
                done.countDown()
            }
        }

        fun cancel(): Boolean {
            val cancelled = state.compareAndSet(TASK_PENDING, TASK_CANCELLED)
            done.countDown()
            return cancelled
        }

        fun await(timeoutMs: Long): Boolean {
            done.await(timeoutMs, TimeUnit.MILLISECONDS)
            return state.get() == TASK_DONE
        }

        fun wasCancelled(): Boolean = state.get() == TASK_CANCELLED
    }

    private val lock = ReentrantLock()
    private val wakeUp = lock.newCondition()
    private val renderTasks = ArrayDeque<RenderTask>()
    private val windowEvents = ArrayList<WindowEvent>()
    private var resumed = false
    private var lifecycleChanged = false
    private var nativeResumed = false
    private var destroyRequested = false
    private var threadRunning = false
    @Volatile
    private var renderThread: Thread? = null

    private var swapchainReady = false
    private var vsyncThread: HandlerThread? = null
    @Volatile
    private var vsyncChoreographer: Choreographer? = null
    private var vsyncCount = 0L
    private var vsyncPosted = false
    private val vsyncCallback = Choreographer.FrameCallback {
        lock.withLock {
            vsyncPosted = false
            vsyncCount++
            wakeUp.signalAll()
        }
    }
    @Volatile
    private var nativeEnabled = false
    private var coreCreateAttempted = false
    private var gameLoadAttempted = false
    private var gameLoaded = false
    private var aborted = false
    @Volatile
    private var sessionLost = false
    @Volatile
    var deviceLostReason: String? = null
        private set

    private val retroErrors = MutableSharedFlow<Int>(1)
    private val rumbleEventsSubject = MutableSharedFlow<RumbleEvent>()
    private val coreEventsChannel = Channel<CoreEvent>(CORE_EVENTS_CAPACITY, BufferOverflow.DROP_OLDEST)
    private val retroEvents =
        MutableSharedFlow<GLRetroView.GLRetroEvents>(
            replay = 1,
            extraBufferCapacity = 8,
            onBufferOverflow = BufferOverflow.DROP_OLDEST,
        )
    private val gameAspectRatioFlow = MutableStateFlow<Float?>(null)
    private var lifecycle: Lifecycle? = null
    @Volatile
    private var lastReportedRefreshRate: Float = DEFAULT_REFRESH_RATE
    private var displayManager: DisplayManager? = null
    private var displayListener: DisplayManager.DisplayListener? = null

    init {
        holder.addCallback(this)
        keepScreenOn = true
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_CREATE)
    fun onCreate(lifecycleOwner: LifecycleOwner) {
        lifecycle = lifecycleOwner.lifecycle
        startRenderThread()
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_RESUME)
    fun onResume() {
        registerDisplayListener()
        updateSensorDisplayRotation()
        queueRenderTask {
            if (canUseCore()) {
                syncRefreshRateIfChanged()
            }
        }
        lock.withLock {
            resumed = true
            lifecycleChanged = true
            wakeUp.signalAll()
        }
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_PAUSE)
    fun onPause() {
        unregisterDisplayListener()
        lock.withLock {
            resumed = false
            lifecycleChanged = true
            wakeUp.signalAll()
        }
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_DESTROY)
    fun onDestroy() {
        runCatching { unregisterDisplayListener() }
        val thread = lock.withLock {
            destroyRequested = true
            cancelRenderTasksLocked()
            wakeUp.signalAll()
            renderThread
        }
        if (thread != null && thread !== Thread.currentThread()) {
            thread.join(DESTROY_TIMEOUT_MS)
            if (thread.isAlive) {
                LrdLog.w(TAG_LOG, "RetroVkThread did not stop within $DESTROY_TIMEOUT_MS ms")
            }
        }
        lifecycle = null
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        postWindowEvent(WindowEvent.Attach(holder.surface))
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        postWindowEvent(WindowEvent.Changed(width, height))
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        val done = CountDownLatch(1)
        if (!postWindowEvent(WindowEvent.Detach(done))) {
            return
        }
        if (nativeEnabled) {
            LibretroDroid.vkWindowGone()
        }
        if (!done.await(SURFACE_DESTROYED_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
            LrdLog.w(TAG_LOG, "surfaceDestroyed: window not released within $SURFACE_DESTROYED_TIMEOUT_MS ms")
        }
    }

    fun isRenderThread(): Boolean {
        return Thread.currentThread() === renderThread
    }

    fun queueRenderTask(runnable: Runnable): Boolean {
        return enqueueRenderTask(RenderTask(runnable))
    }

    fun runRenderTask(timeoutMs: Long, runnable: Runnable): Boolean {
        return runRenderTaskResult(timeoutMs, runnable) == TASK_RESULT_DONE
    }

    suspend fun awaitTeardown(): Boolean = withContext(Dispatchers.IO) {
        LibretroDroid.awaitTeardown(TEARDOWN_TIMEOUT_MS)
    }

    private fun runRenderTaskResult(timeoutMs: Long, runnable: Runnable): Int {
        if (isRenderThread()) {
            runnable.run()
            return TASK_RESULT_DONE
        }
        val task = RenderTask(runnable)
        if (!enqueueRenderTask(task)) {
            return TASK_RESULT_STOPPED
        }
        if (task.await(timeoutMs)) {
            return TASK_RESULT_DONE
        }
        if (task.wasCancelled()) {
            return TASK_RESULT_STOPPED
        }
        if (task.cancel()) {
            lock.withLock { renderTasks.remove(task) }
            return TASK_RESULT_TIMEOUT
        }
        return if (task.await(0L)) TASK_RESULT_DONE else TASK_RESULT_TIMEOUT
    }

    override var audioEnabled: Boolean by Delegates.observable(true) { _, _, value ->
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setAudioEnabled(value)
            }
        }
    }

    override var frameSpeed: Int by Delegates.observable(1) { _, _, value ->
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setFrameSpeed(value)
            }
        }
    }

    override var shader: ShaderConfig by Delegates.observable(data.shader) { _, _, value ->
        val resolved = ShaderConfigMapper.build(value)
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setShaderConfig(resolved)
            }
        }
    }

    override var viewport: RectF by Delegates.observable(RectF(0f, 0f, 1f, 1f)) { _, _, value ->
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setViewport(value.left, value.top, value.width(), value.height())
            }
        }
    }

    override var viewportAlignment: ViewportAlignment by Delegates.observable(data.viewportAlignment) { _, _, value ->
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setViewportAlignment(value.value)
            }
        }
    }

    override var aspectRatioMode: AspectRatioMode by Delegates.observable(data.aspectRatioMode) { _, _, value ->
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setAspectRatioMode(value.value)
                publishDisplayAspectRatio()
            }
        }
    }

    override var overscanCrop: RectF by Delegates.observable(data.overscanCrop) { _, _, value ->
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setOverscanCrop(value.left, value.top, value.right, value.bottom)
                publishDisplayAspectRatio()
            }
        }
    }

    override val surfaceView: SurfaceView
        get() = this

    override fun queueRenderEvent(r: Runnable) {
        val queued = queueRenderTask {
            if (canUseCore()) {
                r.run()
            } else {
                LrdLog.w(TAG_LOG, "Render event skipped: no active Vulkan session")
            }
        }
        if (!queued) {
            throw IllegalStateException("VulkanRetroView is destroyed")
        }
    }

    override fun sendKeyEvent(action: Int, keyCode: Int, port: Int) {
        val eventNanos = System.nanoTime()
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.onKeyEvent(port, action, keyCode)
                LibretroDroid.vkTagInput(eventNanos)
            }
        }
    }

    override fun sendMotionEvent(source: Int, xAxis: Float, yAxis: Float, port: Int) {
        val eventNanos = System.nanoTime()
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.onMotionEvent(port, source, xAxis, yAxis)
                LibretroDroid.vkTagInput(eventNanos)
            }
        }
    }

    override fun canSerializeState(useEmulationThread: Boolean): Boolean {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, false) {
            LibretroDroid.canSerializeState()
        }
    }

    override fun serializeState(useEmulationThread: Boolean): ByteArray {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, ByteArray(0), true) {
            LibretroDroid.serializeState()
        }
    }

    override fun serializeStateIfReady(timeoutMs: Long): ByteArray {
        if (isRenderThread()) {
            return LibretroDroid.serializeState()
        }
        val bytes = AtomicReference<ByteArray?>(null)
        val completed = runRenderTask(timeoutMs) {
            if (canUseCore()) {
                bytes.set(LibretroDroid.serializeState())
            }
        }
        if (completed) {
            bytes.get()?.let { return it }
        }
        if (!nativeEnabled) {
            return ByteArray(0)
        }
        LrdLog.w(TAG_LOG, "serializeStateIfReady: render thread busy for $timeoutMs ms, serializing on the caller thread")
        return LibretroDroid.serializeState()
    }

    override fun unserializeState(data: ByteArray, useEmulationThread: Boolean): Boolean {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, false) {
            LibretroDroid.unserializeState(data)
        }
    }

    override fun setCheat(index: Int, enable: Boolean, code: String, useEmulationThread: Boolean) {
        runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, Unit, true) {
            LibretroDroid.setCheat(index, enable, code)
        }
    }

    override fun serializeSRAM(useEmulationThread: Boolean): ByteArray {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, ByteArray(0), true) {
            LibretroDroid.serializeSRAM()
        }
    }

    override fun unserializeSRAM(data: ByteArray, useEmulationThread: Boolean): Boolean {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, false, true) {
            LibretroDroid.unserializeSRAM(data)
        }
    }

    override fun serializeRTC(useEmulationThread: Boolean): ByteArray {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, ByteArray(0), true) {
            LibretroDroid.serializeRTC()
        }
    }

    override fun unserializeRTC(data: ByteArray, useEmulationThread: Boolean): Boolean {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, false, true) {
            LibretroDroid.unserializeRTC(data)
        }
    }

    override fun reset(useEmulationThread: Boolean) = runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, Unit, true) {
        LibretroDroid.reset()
    }

    override fun configureRewind(
        enabled: Boolean,
        maxMemoryMB: Int,
        intervalFrames: Int,
        maxSingleStateMB: Int,
        useEmulationThread: Boolean,
    ) = runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, Unit, true) {
        LibretroDroid.configureRewind(enabled, maxMemoryMB, intervalFrames, maxSingleStateMB)
    }

    override fun setRewinding(active: Boolean, speed: Int) {
        LibretroDroid.setRewinding(active, speed)
    }

    override fun isRewinding(): Boolean = LibretroDroid.isRewinding()

    override fun canRewind(): Boolean = LibretroDroid.canRewind()

    override fun getRewindBufferUsage(): Float = LibretroDroid.getRewindBufferUsage()

    override fun clearRewindBuffer(useEmulationThread: Boolean) = runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, Unit, true) {
        LibretroDroid.clearRewindBuffer()
    }

    override fun getRenderedViewport(useEmulationThread: Boolean): RectF {
        val bounds = runOnRenderThread<FloatArray?>(useEmulationThread, VIEWPORT_TIMEOUT_MS, null) {
            LibretroDroid.getRenderedViewport()
        }
        return if (bounds != null && bounds.size == 4 && bounds[2] > bounds[0] && bounds[3] > bounds[1]) {
            RectF(bounds[0], bounds[1], bounds[2], bounds[3])
        } else {
            RectF(viewport)
        }
    }

    override fun getCoreEvents(): Flow<CoreEvent> {
        return coreEventsChannel.receiveAsFlow()
    }

    override fun sendCoreText(requestId: Int, text: String) {
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setCoreText(requestId, text)
            }
        }
    }

    override fun getRumbleEvents(): Flow<RumbleEvent> {
        return rumbleEventsSubject
    }

    override fun getGLRetroErrors(): Flow<Int> {
        return retroErrors
    }

    override fun getGLRetroEvents(): Flow<GLRetroView.GLRetroEvents> {
        return retroEvents
    }

    override fun getGameAspectRatio(): StateFlow<Float?> {
        return gameAspectRatioFlow.asStateFlow()
    }

    override fun getControllers(): Array<Array<Controller>> {
        return LibretroDroid.getControllers()
    }

    override fun setControllerType(port: Int, type: Int) {
        queueRenderTask {
            if (canUseCore()) {
                LibretroDroid.setControllerType(port, type)
            }
        }
    }

    override fun getVariables(): Array<Variable> {
        return LibretroDroid.getVariables()
    }

    override fun updateVariables(vararg variables: Variable) {
        val pending = variables.toList()
        queueRenderTask {
            if (canUseCore()) {
                pending.forEach { LibretroDroid.updateVariable(it) }
            }
        }
    }

    override fun getAvailableDisks(useEmulationThread: Boolean): Int {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, 0) {
            LibretroDroid.availableDisks()
        }
    }

    override fun getCurrentDisk(useEmulationThread: Boolean): Int {
        return runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, 0) {
            LibretroDroid.currentDisk()
        }
    }

    override fun changeDisk(index: Int, useEmulationThread: Boolean) {
        runOnRenderThread(useEmulationThread, STATE_TIMEOUT_MS, Unit, true) {
            LibretroDroid.changeDisk(index)
        }
    }

    private fun publishDisplayAspectRatio() {
        val ratio = LibretroDroid.getDisplayAspectRatio()
        if (ratio > 0f && gameAspectRatioFlow.value != ratio) {
            gameAspectRatioFlow.value = ratio
        }
    }

    private fun sendRumbleEvent(port: Int, strengthWeak: Float, strengthStrong: Float) {
        lifecycle?.coroutineScope?.launch {
            rumbleEventsSubject.emit(RumbleEvent(port, strengthWeak, strengthStrong))
        }
    }

    private fun sendCoreMessage(text: ByteArray, durationMs: Int, level: Int, type: Int, priority: Int, progress: Int) {
        coreEventsChannel.trySend(
            CoreEvent.Message(String(text, Charsets.UTF_8), durationMs, level, type, priority, progress)
        )
    }

    private fun sendCoreShutdown() {
        coreEventsChannel.trySend(CoreEvent.Shutdown)
    }

    private fun sendCoreTextRequest(id: Int, constraints: Int, maxLength: Int, multiline: Boolean, text: String) {
        coreEventsChannel.trySend(
            if (id == 0) {
                CoreEvent.TextRequestEnded
            } else {
                CoreEvent.TextRequest(id, constraints, maxLength, multiline, text)
            }
        )
    }

    @Suppress("DEPRECATION")
    private fun updateSensorDisplayRotation() {
        if (!data.enableSensors) return
        val rotation =
            display?.rotation
                ?: (context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager)?.defaultDisplay?.rotation
                ?: return
        LibretroDroid.setSensorDisplayRotation(rotation)
    }

    private fun refreshAspectRatio() {
        if (isRenderThread()) {
            LibretroDroid.refreshAspectRatio()
        } else {
            queueRenderTask { LibretroDroid.refreshAspectRatio() }
        }
    }

    private fun enqueueRenderTask(task: RenderTask): Boolean {
        lock.withLock {
            if (destroyRequested || !startRenderThreadLocked()) {
                task.cancel()
                return false
            }
            renderTasks.addLast(task)
            wakeUp.signalAll()
        }
        return true
    }

    private fun <T> runOnRenderThread(
        useRenderThread: Boolean,
        timeoutMs: Long,
        fallbackValue: T,
        throwWhenStopped: Boolean = false,
        block: () -> T,
    ): T {
        if (!useRenderThread || isRenderThread()) {
            return block()
        }
        val result = AtomicReference(fallbackValue)
        val error = AtomicReference<Throwable?>(null)
        val skipped = AtomicReference(false)
        val outcome = runRenderTaskResult(timeoutMs) {
            if (canUseCore()) {
                try {
                    result.set(block())
                } catch (e: Throwable) {
                    error.set(e)
                }
            } else {
                skipped.set(true)
            }
        }
        error.get()?.let { throw it }
        if (throwWhenStopped && (outcome == TASK_RESULT_STOPPED || skipped.get())) {
            throw IllegalStateException("VulkanRetroView is destroyed or aborted")
        }
        return if (outcome == TASK_RESULT_DONE) result.get() else fallbackValue
    }

    private fun cancelRenderTasksLocked() {
        while (renderTasks.isNotEmpty()) {
            renderTasks.removeFirst().cancel()
        }
    }

    private fun postWindowEvent(event: WindowEvent): Boolean {
        lock.withLock {
            if (destroyRequested && !threadRunning) {
                return false
            }
            if (!startRenderThreadLocked()) {
                return false
            }
            windowEvents.add(event)
            wakeUp.signalAll()
        }
        return true
    }

    private fun startRenderThread() {
        lock.withLock { startRenderThreadLocked() }
    }

    private fun startRenderThreadLocked(): Boolean {
        if (threadRunning) {
            return true
        }
        if (destroyRequested || renderThread != null) {
            return false
        }
        val thread = Thread({ renderLoop() }, RENDER_THREAD_NAME)
        renderThread = thread
        threadRunning = true
        thread.start()
        return true
    }

    private fun renderLoop() {
        try {
            openSession()
            while (true) {
                val tasks: List<RenderTask>
                val events: List<WindowEvent>
                val quit: Boolean
                val tasksReady = gameLoadAttempted || !canUseCore()
                lock.withLock {
                    while (!destroyRequested &&
                        (renderTasks.isEmpty() || !tasksReady) &&
                        windowEvents.isEmpty() &&
                        !lifecycleChanged &&
                        !(resumed && swapchainReady)
                    ) {
                        wakeUp.awaitUninterruptibly()
                    }
                    lifecycleChanged = false
                    if (tasksReady) {
                        tasks = renderTasks.toList()
                        renderTasks.clear()
                    } else {
                        tasks = emptyList()
                    }
                    events = windowEvents.toList()
                    windowEvents.clear()
                    quit = destroyRequested
                }

                tasks.forEach { it.run() }
                handleWindowEvents(events)
                syncNativeLifecycle()

                if (quit) {
                    break
                }

                val render = lock.withLock { resumed && swapchainReady }
                if (render) {
                    val needsPacer = LibretroDroid.vkNeedsFramePacer()
                    val pacer = if (needsPacer) vsyncSource() else null
                    val tick = if (pacer != null) armVsync(pacer) else 0L
                    val result = renderFrame()
                    val canPace = result != FRAME_LOST && result != FRAME_BOOT_TIMEOUT && result != FRAME_PARKED
                    if (canPace && pacer != null) {
                        waitForVsync(tick)
                    } else if (result == FRAME_SKIPPED) {
                        vsyncSource()?.let { waitForVsync(armVsync(it)) } ?: waitForNextFrame()
                    } else if (canPace && (result == FRAME_NONE || needsPacer)) {
                        waitForNextFrame()
                    }
                }
            }
        } catch (e: Exception) {
            LrdLog.e(TAG_LOG, "RetroVkThread failed", e)
        } finally {
            if (nativeEnabled) {
                if (coreCreateAttempted) {
                    runCatching { LibretroDroid.destroy() }
                        .onFailure { LrdLog.e(TAG_LOG, "destroy failed", it) }
                }
                runCatching { LibretroDroid.vkReleaseContext() }
                    .onFailure { LrdLog.e(TAG_LOG, "vkReleaseContext failed", it) }
            }
            nativeEnabled = false
            swapchainReady = false
            vsyncChoreographer = null
            vsyncThread?.quitSafely()
            vsyncThread = null
            val leftover = lock.withLock {
                threadRunning = false
                cancelRenderTasksLocked()
                val remaining = windowEvents.toList()
                windowEvents.clear()
                remaining
            }
            leftover.filterIsInstance<WindowEvent.Detach>().forEach { it.done.countDown() }
        }
    }

    private fun openSession() {
        if (tryCreateCore()) {
            return
        }
        LrdLog.w(TAG_LOG, "Previous Vulkan session still open, waiting up to $TEARDOWN_TIMEOUT_MS ms")
        if (!LibretroDroid.awaitTeardown(TEARDOWN_TIMEOUT_MS)) {
            LrdLog.e(TAG_LOG, "Previous Vulkan session not torn down within $TEARDOWN_TIMEOUT_MS ms")
            abort(LibretroDroid.ERROR_GENERIC)
            return
        }
        if (lock.withLock { destroyRequested }) {
            return
        }
        if (!tryCreateCore()) {
            LrdLog.e(TAG_LOG, "Vulkan session still pending after the teardown latch opened")
            abort(LibretroDroid.ERROR_GENERIC)
        }
    }

    private fun tryCreateCore(): Boolean {
        try {
            createCore()
        } catch (e: RetroException) {
            if (e.errorCode == LibretroDroid.ERROR_TEARDOWN_PENDING) {
                return false
            }
            nativeEnabled = true
            coreCreateAttempted = true
            abort(e.errorCode)
        } catch (e: Exception) {
            LrdLog.e(TAG_LOG, "Error in VulkanRetroView", e)
            nativeEnabled = true
            coreCreateAttempted = true
            abort(LibretroDroid.ERROR_GENERIC)
        }
        return true
    }

    private fun handleWindowEvents(events: List<WindowEvent>) {
        events.forEachIndexed { index, event ->
            val later = events.subList(index + 1, events.size)
            when (event) {
                is WindowEvent.Attach -> {
                    if (canUseCore() && later.none { it is WindowEvent.Detach }) {
                        if (!gameLoadAttempted) {
                            loadGame()
                        }
                        if (gameLoaded && !aborted && !sessionLost) {
                            swapchainReady = false
                            when (LibretroDroid.vkAttachWindow(event.surface)) {
                                ATTACH_OK -> Unit
                                ATTACH_CONTEXT_FAILED -> abort(LibretroDroid.ERROR_VULKAN_INIT)
                                ATTACH_LOST -> reportSessionLost()
                                else -> LrdLog.e(TAG_LOG, "vkAttachWindow failed")
                            }
                        }
                    }
                }
                is WindowEvent.Changed -> {
                    if (later.none { it is WindowEvent.Changed || it is WindowEvent.Detach }) {
                        if (canUseCore() && gameLoaded) {
                            LibretroDroid.onSurfaceChanged(event.width, event.height)
                            LibretroDroid.refreshAspectRatio()
                        }
                        val windowState = if (canUseCore() && gameLoaded && !sessionLost) {
                            LibretroDroid.vkWindowChanged(event.width, event.height)
                        } else {
                            WINDOW_NOT_READY
                        }
                        swapchainReady = windowState == WINDOW_READY
                        when (windowState) {
                            WINDOW_INIT_FAILED -> abort(LibretroDroid.ERROR_VULKAN_INIT)
                            WINDOW_LOST -> reportSessionLost()
                        }
                    }
                }
                is WindowEvent.Detach -> {
                    swapchainReady = false
                    if (nativeEnabled) {
                        LibretroDroid.vkDetachWindow()
                    }
                    event.done.countDown()
                }
            }
        }
    }

    private fun syncNativeLifecycle() {
        val wanted = lock.withLock { resumed } && canUseCore() && gameLoaded
        if (wanted == nativeResumed) {
            return
        }
        nativeResumed = wanted
        runNative {
            if (wanted) {
                LibretroDroid.resume()
            } else {
                LibretroDroid.pause()
            }
        }
    }

    private fun canUseCore(): Boolean {
        return nativeEnabled && coreCreateAttempted && !aborted
    }

    private fun createCore() {
        val initialRefreshRate = getDefaultRefreshRate()
        lastReportedRefreshRate = initialRefreshRate
        LibretroDroid.create(
            VULKAN_GLES_VERSION,
            data.coreFilePath,
            data.systemDirectory,
            data.savesDirectory,
            data.variables,
            ShaderConfigMapper.build(shader),
            initialRefreshRate,
            data.preferLowLatencyAudio,
            data.gameVirtualFiles.isNotEmpty(),
            data.enableMicrophone,
            data.enableCoreMessages,
            data.enableSensors,
            data.skipDuplicateFrames,
            data.immersiveMode,
            Locale.getDefault().language,
            LibretroDroid.GRAPHICS_API_VULKAN
        )
        nativeEnabled = true
        coreCreateAttempted = true
        LibretroDroid.vkSetLowLatency(data.lowLatencyVideo)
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

    private fun loadGame() {
        gameLoadAttempted = true
        runNative {
            val sram = data.saveRAMState
            val rtc = data.rtcState
            val gameFilePath = data.gameFilePath
            val gameFileBytes = data.gameFileBytes
            val gameVirtualFiles = data.gameVirtualFiles
            when {
                gameFilePath != null -> LibretroDroid.vkLoadGameFromPath(gameFilePath, sram, rtc)
                gameFileBytes != null -> LibretroDroid.vkLoadGameFromBytes(gameFileBytes, sram, rtc)
                gameVirtualFiles.isNotEmpty() -> LibretroDroid.vkLoadGameFromVirtualFiles(
                    gameVirtualFiles.map { DetachedVirtualFile(it.virtualPath, it.fileDescriptor.detachFd()) },
                    sram,
                    rtc
                )
                else -> throw RetroException(LibretroDroid.ERROR_LOAD_GAME)
            }
            data.saveRAMState = null
            data.rtcState = null
            gameLoaded = true
        }
    }

    private fun runNative(block: () -> Unit) {
        try {
            block()
        } catch (e: RetroException) {
            abort(e.errorCode)
        } catch (e: Exception) {
            LrdLog.e(TAG_LOG, "Error in VulkanRetroView", e)
            abort(LibretroDroid.ERROR_GENERIC)
        }
    }

    private fun abort(errorCode: Int) {
        aborted = true
        swapchainReady = false
        LrdLog.e(TAG_LOG, "Vulkan session stopped with error $errorCode")
        retroErrors.tryEmit(errorCode)
    }

    private fun reportSessionLost() {
        swapchainReady = false
        if (sessionLost) {
            return
        }
        val reason = LibretroDroid.vkFailureReason() ?: "unknown"
        deviceLostReason = if (reason.startsWith(TIMEOUT_REASON_PREFIX)) DEVICE_LOST_REASON_TIMEOUT else DEVICE_LOST_REASON_LOST
        sessionLost = true
        LrdLog.e(TAG_LOG, "Vulkan session lost ($reason), stepping stopped, error ${LibretroDroid.ERROR_VULKAN_DEVICE_LOST}")
        retroErrors.tryEmit(LibretroDroid.ERROR_VULKAN_DEVICE_LOST)
    }

    @Suppress("DEPRECATION")
    private fun getDefaultRefreshRate(): Float {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            runCatching { context.display?.refreshRate }
                .getOrNull()
                ?.takeIf { it > 0f }
                ?.let { return it }
        }
        val displayManager = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        displayManager?.getDisplay(Display.DEFAULT_DISPLAY)
            ?.refreshRate
            ?.takeIf { it > 0f }
            ?.let { return it }
        return (context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager)
            ?.defaultDisplay
            ?.refreshRate
            ?.takeIf { it > 0f }
            ?: DEFAULT_REFRESH_RATE
    }

    private fun registerDisplayListener() {
        if (displayListener != null) return
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager ?: return
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit
            override fun onDisplayRemoved(displayId: Int) = Unit
            override fun onDisplayChanged(displayId: Int) {
                if (displayId == currentDisplayId()) {
                    updateSensorDisplayRotation()
                    val updatedRate = dm.getDisplay(displayId)?.refreshRate
                    if (updatedRate != null && kotlin.math.abs(updatedRate - lastReportedRefreshRate) <= 0.5f) {
                        return
                    }
                    queueRenderTask {
                        if (canUseCore()) {
                            syncRefreshRateIfChanged(updatedRate)
                        }
                    }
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

    @Suppress("DEPRECATION")
    private fun currentDisplayId(): Int {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            runCatching { context.display?.displayId }
                .getOrNull()
                ?.let { return it }
        }
        return (context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager)
            ?.defaultDisplay
            ?.displayId
            ?: Display.DEFAULT_DISPLAY
    }

    private fun syncRefreshRateIfChanged(reportedRefreshRate: Float? = null) {
        val currentRefreshRate = reportedRefreshRate?.takeIf { it > 0f } ?: getDefaultRefreshRate()
        if (currentRefreshRate > 0f && kotlin.math.abs(currentRefreshRate - lastReportedRefreshRate) > 0.5f) {
            lastReportedRefreshRate = currentRefreshRate
            LibretroDroid.updateRefreshRate(currentRefreshRate)
        }
    }

    private fun renderFrame(): Int {
        val result = LibretroDroid.vkStepFrame(this)
        if (result == FRAME_LOST) {
            reportSessionLost()
            return result
        }
        if (result == FRAME_BOOT_TIMEOUT) {
            abort(LibretroDroid.ERROR_VULKAN_INIT)
            return result
        }
        if (result == FRAME_PARKED) {
            swapchainReady = false
            LrdLog.w(TAG_LOG, "Vulkan presenter parked until the next surface change")
        }
        if (result == FRAME_PRESENTED || result == FRAME_SKIPPED) {
            publishDisplayAspectRatio()
            retroEvents.tryEmit(GLRetroView.GLRetroEvents.FrameRendered)
        }
        return result
    }

    private fun waitForNextFrame() {
        val nanos = LibretroDroid.vkFrameWaitNanos()
        if (nanos <= 0L) {
            return
        }
        lock.withLock {
            if (!destroyRequested &&
                renderTasks.isEmpty() &&
                windowEvents.isEmpty() &&
                !lifecycleChanged
            ) {
                try {
                    wakeUp.awaitNanos(nanos)
                } catch (e: InterruptedException) {
                    LrdLog.w(TAG_LOG, "Frame wait interrupted", e)
                }
            }
        }
    }

    private fun vsyncSource(): Choreographer? {
        vsyncChoreographer?.let { return it }
        if (vsyncThread != null) {
            return null
        }
        val thread = HandlerThread(VSYNC_THREAD_NAME)
        thread.start()
        vsyncThread = thread
        val ready = CountDownLatch(1)
        Handler(thread.looper).post {
            vsyncChoreographer = Choreographer.getInstance()
            ready.countDown()
        }
        try {
            ready.await(VSYNC_START_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        } catch (e: InterruptedException) {
            LrdLog.w(TAG_LOG, "Vsync source start interrupted", e)
        }
        return vsyncChoreographer
    }

    private fun armVsync(pacer: Choreographer): Long {
        return lock.withLock {
            if (!vsyncPosted) {
                vsyncPosted = true
                pacer.postFrameCallback(vsyncCallback)
            }
            vsyncCount
        }
    }

    private fun waitForVsync(tick: Long) {
        lock.withLock {
            var remaining = VSYNC_WAIT_TIMEOUT_NANOS
            try {
                while (vsyncCount == tick &&
                    remaining > 0L &&
                    !destroyRequested &&
                    windowEvents.isEmpty() &&
                    !lifecycleChanged
                ) {
                    remaining = wakeUp.awaitNanos(remaining)
                }
            } catch (e: InterruptedException) {
                LrdLog.w(TAG_LOG, "Vsync wait interrupted", e)
            }
        }
    }

    companion object {
        const val DEVICE_LOST_REASON_LOST = "DEVICE_LOST"
        const val DEVICE_LOST_REASON_TIMEOUT = "TIMEOUT"
        private const val TIMEOUT_REASON_PREFIX = "TIMEOUT"
        private val TAG_LOG = VulkanRetroView::class.java.simpleName
        private const val RENDER_THREAD_NAME = "RetroVkThread"
        private const val VSYNC_THREAD_NAME = "RetroVkVsync"
        private const val CORE_EVENTS_CAPACITY = 64
        private const val VSYNC_START_TIMEOUT_MS = 500L
        private const val VSYNC_WAIT_TIMEOUT_NANOS = 50_000_000L
        private const val SURFACE_DESTROYED_TIMEOUT_MS = 1000L
        private const val DESTROY_TIMEOUT_MS = 3000L
        private const val TEARDOWN_TIMEOUT_MS = 5000L
        private const val FRAME_PRESENTED = 0
        private const val FRAME_SKIPPED = 1
        private const val FRAME_PARKED = 2
        private const val FRAME_NONE = 3
        private const val FRAME_LOST = 4
        private const val FRAME_BOOT_TIMEOUT = 5
        private const val ATTACH_OK = 0
        private const val ATTACH_CONTEXT_FAILED = 2
        private const val ATTACH_LOST = 3
        private const val WINDOW_NOT_READY = 0
        private const val WINDOW_READY = 1
        private const val WINDOW_INIT_FAILED = 2
        private const val WINDOW_LOST = 3
        private const val TASK_PENDING = 0
        private const val TASK_RUNNING = 1
        private const val TASK_DONE = 2
        private const val TASK_CANCELLED = 3
        private const val TASK_RESULT_DONE = 0
        private const val TASK_RESULT_TIMEOUT = 1
        private const val TASK_RESULT_STOPPED = 2
        private const val VULKAN_GLES_VERSION = 3
        private const val DEFAULT_REFRESH_RATE = 60f
        private const val STATE_TIMEOUT_MS = 12000L
        private const val VIEWPORT_TIMEOUT_MS = 1000L
    }
}
