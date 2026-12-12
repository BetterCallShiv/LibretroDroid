package com.swordfish.libretrodroid

import android.content.Context
import android.util.Log
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.OnLifecycleEvent
import androidx.lifecycle.coroutineScope
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.launch
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

class VulkanRetroView(context: Context) : SurfaceView(context), SurfaceHolder.Callback, LifecycleObserver {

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
                Log.e(TAG_LOG, "Render task failed", e)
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
    }

    private val lock = ReentrantLock()
    private val wakeUp = lock.newCondition()
    private val renderTasks = ArrayDeque<RenderTask>()
    private val windowEvents = ArrayList<WindowEvent>()
    private var resumed = false
    private var destroyRequested = false
    private var threadRunning = false
    @Volatile
    private var renderThread: Thread? = null
    private val releaseLatch = CountDownLatch(1)
    private var previousRelease: CountDownLatch? = null

    private var swapchainReady = false
    private var nativeEnabled = false

    private val rumbleEventsSubject = MutableSharedFlow<RumbleEvent>()
    private var lifecycle: Lifecycle? = null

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
        lock.withLock {
            resumed = true
            wakeUp.signalAll()
        }
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_PAUSE)
    fun onPause() {
        lock.withLock {
            resumed = false
            wakeUp.signalAll()
        }
    }

    @OnLifecycleEvent(Lifecycle.Event.ON_DESTROY)
    fun onDestroy() {
        val thread = lock.withLock {
            destroyRequested = true
            cancelRenderTasksLocked()
            wakeUp.signalAll()
            renderThread
        }
        if (thread != null && thread !== Thread.currentThread()) {
            thread.join(DESTROY_TIMEOUT_MS)
            if (thread.isAlive) {
                Log.w(TAG_LOG, "RetroVkThread did not stop within $DESTROY_TIMEOUT_MS ms")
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
        if (!done.await(SURFACE_DESTROYED_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
            Log.w(TAG_LOG, "surfaceDestroyed: window not released within $SURFACE_DESTROYED_TIMEOUT_MS ms")
        }
    }

    fun isRenderThread(): Boolean {
        return Thread.currentThread() === renderThread
    }

    fun queueRenderTask(runnable: Runnable): Boolean {
        return enqueueRenderTask(RenderTask(runnable))
    }

    fun runRenderTask(timeoutMs: Long, runnable: Runnable): Boolean {
        if (isRenderThread()) {
            runnable.run()
            return true
        }
        val task = RenderTask(runnable)
        if (!enqueueRenderTask(task)) {
            return false
        }
        if (task.await(timeoutMs)) {
            return true
        }
        if (task.cancel()) {
            lock.withLock { renderTasks.remove(task) }
        }
        return false
    }

    fun getRumbleEvents(): Flow<RumbleEvent> {
        return rumbleEventsSubject
    }

    private fun sendRumbleEvent(port: Int, strengthWeak: Float, strengthStrong: Float) {
        lifecycle?.coroutineScope?.launch {
            rumbleEventsSubject.emit(RumbleEvent(port, strengthWeak, strengthStrong))
        }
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
            if (destroyRequested) {
                task.cancel()
                return false
            }
            renderTasks.addLast(task)
            startRenderThreadLocked()
            wakeUp.signalAll()
        }
        return true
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
        previousRelease = lastRelease.getAndSet(releaseLatch)
        renderThread = thread
        threadRunning = true
        thread.start()
        return true
    }

    private fun renderLoop() {
        try {
            nativeEnabled = awaitPreviousRelease()
            while (true) {
                val tasks: List<RenderTask>
                val events: List<WindowEvent>
                val quit: Boolean
                lock.withLock {
                    while (!destroyRequested &&
                        renderTasks.isEmpty() &&
                        windowEvents.isEmpty() &&
                        !(resumed && swapchainReady)
                    ) {
                        wakeUp.awaitUninterruptibly()
                    }
                    tasks = renderTasks.toList()
                    renderTasks.clear()
                    events = windowEvents.toList()
                    windowEvents.clear()
                    quit = destroyRequested
                }

                tasks.forEach { it.run() }
                handleWindowEvents(events)

                if (quit) {
                    break
                }

                val render = lock.withLock { resumed && swapchainReady }
                if (render) {
                    renderFrame()
                }
            }
        } catch (e: Exception) {
            Log.e(TAG_LOG, "RetroVkThread failed", e)
        } finally {
            if (nativeEnabled) {
                runCatching { LibretroDroid.vkReleaseContext() }
                    .onFailure { Log.e(TAG_LOG, "vkReleaseContext failed", it) }
            }
            nativeEnabled = false
            swapchainReady = false
            val leftover = lock.withLock {
                threadRunning = false
                cancelRenderTasksLocked()
                val remaining = windowEvents.toList()
                windowEvents.clear()
                remaining
            }
            leftover.filterIsInstance<WindowEvent.Detach>().forEach { it.done.countDown() }
            releaseLatch.countDown()
        }
    }

    private fun awaitPreviousRelease(): Boolean {
        val previous = previousRelease ?: return true
        if (previous.await(PREVIOUS_RELEASE_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
            return true
        }
        Log.e(TAG_LOG, "Previous VulkanRetroView not released within $PREVIOUS_RELEASE_TIMEOUT_MS ms, Vulkan disabled for this view")
        return false
    }

    private fun handleWindowEvents(events: List<WindowEvent>) {
        events.forEachIndexed { index, event ->
            val later = events.subList(index + 1, events.size)
            when (event) {
                is WindowEvent.Attach -> {
                    if (nativeEnabled && later.none { it is WindowEvent.Detach }) {
                        swapchainReady = false
                        if (!LibretroDroid.vkAttachWindow(event.surface)) {
                            Log.e(TAG_LOG, "vkAttachWindow failed")
                        }
                    }
                }
                is WindowEvent.Changed -> {
                    if (later.none { it is WindowEvent.Changed || it is WindowEvent.Detach }) {
                        swapchainReady = nativeEnabled && LibretroDroid.vkWindowChanged(event.width, event.height)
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

    private fun renderFrame() {
        when (LibretroDroid.vkRenderClearFrame()) {
            FRAME_PRESENTED, FRAME_SKIPPED -> Unit
            else -> {
                swapchainReady = false
                Log.w(TAG_LOG, "Vulkan presenter parked until the next surface change")
            }
        }
    }

    companion object {
        private val TAG_LOG = VulkanRetroView::class.java.simpleName
        private const val RENDER_THREAD_NAME = "RetroVkThread"
        private const val SURFACE_DESTROYED_TIMEOUT_MS = 1000L
        private const val DESTROY_TIMEOUT_MS = 1000L
        private const val PREVIOUS_RELEASE_TIMEOUT_MS = 5000L
        private const val FRAME_PRESENTED = 0
        private const val FRAME_SKIPPED = 1
        private const val TASK_PENDING = 0
        private const val TASK_RUNNING = 1
        private const val TASK_DONE = 2
        private const val TASK_CANCELLED = 3

        private val lastRelease = AtomicReference<CountDownLatch?>(null)
    }
}
