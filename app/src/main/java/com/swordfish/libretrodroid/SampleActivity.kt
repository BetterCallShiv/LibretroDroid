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

import android.content.pm.ApplicationInfo
import android.graphics.Color
import android.graphics.RectF
import android.os.Bundle
import android.os.Process
import android.os.SystemClock
import android.util.Log
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import android.widget.ScrollView
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.flowWithLifecycle
import androidx.lifecycle.lifecycleScope
import com.android.libretrodroid.R
import com.swordfish.radialgamepad.library.RadialGamePad
import com.swordfish.radialgamepad.library.event.Event
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.merge
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

class SampleActivity : AppCompatActivity() {

    companion object {
        private val TAG_LOG = SampleActivity::class.java.simpleName
        private const val EXTRA_VULKAN_PROBE = "vulkan_probe"
        private const val EXTRA_GRAPHICS_API = "graphics_api"
        private const val TEARDOWN_WAIT_MS = 5000L
        private const val GRAPHICS_API_VULKAN = "vulkan"
        private const val EXTRA_CORE = "core"
        private const val EXTRA_GAME = "game"
        private const val EXTRA_VARIABLES = "variables"
        private const val EXTRA_ASPECT_MODE = "aspect_mode"
        private const val EXTRA_ALIGNMENT = "alignment"
        private const val EXTRA_OVERSCAN = "overscan"
        private const val EXTRA_VIEWPORT = "viewport"
        private const val VIEWPORT_LOG_DELAY_MS = 5000L
        private const val DEFAULT_CORE = "libmgba_libretro_android.so"
        private const val DEFAULT_GAME = "/data/data/com.android.gl2jni/files/example.gba"
    }

    private lateinit var retroView: GLRetroView
    private var vulkanView: VulkanRetroView? = null

    private lateinit var leftPad: RadialGamePad
    private lateinit var rightPad: RadialGamePad

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.sample_activity)

        if (intent.getStringExtra(EXTRA_GRAPHICS_API) == GRAPHICS_API_VULKAN) {
            showVulkanView()
            return
        }

        if (LibretroDroid.awaitTeardown(0L)) {
            showGLView()
            return
        }
        Log.i(TAG_LOG, "Previous session still open, GL view waits for its teardown")
        lifecycleScope.launch {
            val released = withContext(Dispatchers.IO) { LibretroDroid.awaitTeardown(TEARDOWN_WAIT_MS) }
            if (!released) {
                Log.e(TAG_LOG, "Previous session not torn down within $TEARDOWN_WAIT_MS ms, GL view not created")
                return@launch
            }
            showGLView()
        }
    }

    private fun showGLView() {
        /* Prepare config for GLRetroView */
        val data = GLRetroViewData(this).apply {
            /*
             * The name of the LibRetro core to load.
             * The typical location that libraries should be stored in is
             * app/src/main/jniLibs/<ABI>/
             *
             * ABI can be arm64-v8a, armeabi-v7a, x86, or x86_64
             */
            coreFilePath = "libmgba_libretro_android.so"

            /*
             * The path to the ROM to load.
             * Example: /data/data/<package-id>/files/example.gba
             *
             * Add files via
             * 1. adb push example.gba /data/local/tmp/example.gba
             * 2. adb shell
             * 3. run-as package-id
             * 4. cp /data/local/tmp/example.gba /data/data/package-id/files/example.gba
             */
            gameFilePath = "/data/data/com.android.gl2jni/files/example.gba"

            /*
             * Direct ROM bytes to load.
             * This is mutually exclusive with gameFilePath.
             */
            gameFileBytes = null

            /* (Optional) System directory */
            systemDirectory = filesDir.absolutePath

            /* (Optional) Save file directory */
            savesDirectory = filesDir.absolutePath

            /* (Optional) Variables to give the LibRetro core */
            variables = arrayOf()

            /*
            * (Optional) SRAM state to deserialize upon init.
            * When games save their data, they store it in their SRAM.
            * It is necessary to preserve the SRAM upon closing the app
            * in order to load it again later.
            *
            * The SRAM can be serialized to a ByteArray via serializeSRAM().
            */
            saveRAMState = null

            /*
             * (Optional) Shader to apply to the view.
             *
             * SHADER_DEFAULT:      Bilinear filtering, can cause fuzziness in retro games.
             * SHADER_CRT:          Classic CRT scan lines.
             * SHADER_LCD:          Grid layout, similar to Nintendo DS bottom screens.
             * SHADER_SHARP:        Raw, unfiltered image.
             * SHADER_UPSCALING:    Improve the quality of retro graphics.
             */
            shader = ShaderConfig.Default

            /* (Optional) Viewport alignment to apply to the view: CENTER, TOP, BOTTOM */
            viewportAlignment = ViewportAlignment.CENTER

            /* Rumble events enabled */
            rumbleEventsEnabled = true

            /* Use low-latency audio on supported devices */
            preferLowLatencyAudio = true

            intent.getStringExtra(EXTRA_CORE)?.let { coreFilePath = it }
            intent.getStringExtra(EXTRA_GAME)?.let { gameFilePath = it }
            intent.getStringExtra(EXTRA_VARIABLES)?.let { variables = parseVariables(it) }
            applyLayoutExtras(this)
        }

        /* Initialize the main emulator view */
        retroView = GLRetroView(this, data)

        lifecycle.addObserver(retroView)

        /* Get the FrameLayout to house the GLRetroView */
        val frameLayout = findViewById<FrameLayout>(R.id.gamecontainer)

        /* Add and center the GLRetroView */
        frameLayout.addView(retroView)
        retroView.layoutParams = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            gravity = Gravity.CENTER_HORIZONTAL
        }

        initializeVirtualGamePad()

        if ((applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0) {
            addTouchPad(findViewById(android.R.id.content)) { action, keyCode ->
                retroView.sendKeyEvent(action, keyCode)
            }
        }

        parseRect(intent.getStringExtra(EXTRA_VIEWPORT))?.let { retroView.viewport = it }
        lifecycleScope.launch {
            delay(VIEWPORT_LOG_DELAY_MS)
            Log.i(TAG_LOG, "GL rendered viewport ${retroView.getRenderedViewport(true)}")
        }

        lifecycleScope.launch {
            retroView.getRumbleEvents()
                .flowWithLifecycle(lifecycle, Lifecycle.State.RESUMED)
                .collect {
                    handleRumbleEvent(it)
                }
        }

        if (intent.getBooleanExtra(EXTRA_VULKAN_PROBE, false)) {
            showVulkanProbeScreen()
        }
    }

    private fun showVulkanView() {
        val coreFile = intent.getStringExtra(EXTRA_CORE) ?: DEFAULT_CORE
        val gameFile = intent.getStringExtra(EXTRA_GAME) ?: DEFAULT_GAME
        val data = GLRetroViewData(this).apply {
            coreFilePath = coreFile
            gameFilePath = gameFile
            systemDirectory = filesDir.absolutePath
            savesDirectory = filesDir.absolutePath
            saveRAMState = readSideFile(gameFile, "srm")
            rtcState = readSideFile(gameFile, "rtc")
            variables = parseVariables(intent.getStringExtra(EXTRA_VARIABLES))
            applyLayoutExtras(this)
        }
        Log.i(
            TAG_LOG,
            "Graphics API: Vulkan, core $coreFile, game $gameFile, variables ${data.variables.joinToString { "${it.key}=${it.value}" }}"
        )
        val vulkanView = VulkanRetroView(this, data)
        this.vulkanView = vulkanView
        parseRect(intent.getStringExtra(EXTRA_VIEWPORT))?.let { vulkanView.viewport = it }
        lifecycle.addObserver(vulkanView)
        lifecycleScope.launch {
            delay(VIEWPORT_LOG_DELAY_MS)
            Log.i(TAG_LOG, "Vulkan rendered viewport ${vulkanView.getRenderedViewport()}")
        }
        lifecycleScope.launch {
            vulkanView.getGLRetroErrors()
                .flowWithLifecycle(lifecycle, Lifecycle.State.CREATED)
                .collect { errorCode ->
                    if (errorCode == LibretroDroid.ERROR_GENERIC) {
                        Log.e(TAG_LOG, "Vulkan view error $errorCode, killing the process")
                        Process.killProcess(Process.myPid())
                        return@collect
                    }
                    withContext(Dispatchers.IO) {
                        val sramSize = LibretroDroid.serializeSRAM()?.size
                        val rtcSize = LibretroDroid.serializeRTC()?.size
                        val stateSize = runCatching { vulkanView.serializeState().size }.getOrElse { -1 }
                        Log.e(
                            TAG_LOG,
                            "Vulkan view error $errorCode, reason ${vulkanView.deviceLostReason}, " +
                                "serializeSRAM size ${sramSize ?: "null"}, serializeRTC size ${rtcSize ?: "null"}, " +
                                "serializeState size $stateSize"
                        )
                    }
                }
        }
        val container = findViewById<FrameLayout>(R.id.gamecontainer)
        container.addView(
            vulkanView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )
        if ((applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0) {
            addTouchPad(container) { action, keyCode -> vulkanView.sendKeyEvent(action, keyCode) }
        }
    }

    private fun addTouchPad(container: FrameLayout, sendKey: (Int, Int) -> Unit) {
        val density = resources.displayMetrics.density
        fun px(dp: Int) = (dp * density).toInt()
        fun add(label: String, keyCode: Int, width: Int, height: Int, gravity: Int, x: Int, y: Int) {
            val button = TextView(this).apply {
                text = label
                this.gravity = Gravity.CENTER
                textSize = 14f
                setTextColor(Color.WHITE)
                setBackgroundColor(Color.argb(90, 255, 255, 255))
                isFocusable = false
                setOnTouchListener { v: View, event: MotionEvent ->
                    when (event.actionMasked) {
                        MotionEvent.ACTION_DOWN -> {
                            v.alpha = 0.5f
                            sendKey(KeyEvent.ACTION_DOWN, keyCode)
                        }
                        MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                            v.alpha = 1f
                            sendKey(KeyEvent.ACTION_UP, keyCode)
                        }
                    }
                    true
                }
            }
            val params = FrameLayout.LayoutParams(px(width), px(height), gravity).apply {
                if (gravity and Gravity.HORIZONTAL_GRAVITY_MASK == Gravity.END) {
                    rightMargin = px(x)
                } else {
                    leftMargin = px(x)
                }
                bottomMargin = px(y)
            }
            container.addView(button, params)
        }
        val left = Gravity.BOTTOM or Gravity.START
        val right = Gravity.BOTTOM or Gravity.END
        val center = Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
        add("\u25B2", KeyEvent.KEYCODE_DPAD_UP, 52, 52, left, 72, 124)
        add("\u25C0", KeyEvent.KEYCODE_DPAD_LEFT, 52, 52, left, 16, 68)
        add("\u25B6", KeyEvent.KEYCODE_DPAD_RIGHT, 52, 52, left, 128, 68)
        add("\u25BC", KeyEvent.KEYCODE_DPAD_DOWN, 52, 52, left, 72, 12)
        add("A \u2715", KeyEvent.KEYCODE_BUTTON_B, 56, 56, right, 72, 12)
        add("B \u25CB", KeyEvent.KEYCODE_BUTTON_A, 56, 56, right, 16, 76)
        add("SELECT", KeyEvent.KEYCODE_BUTTON_SELECT, 72, 36, center, -44, 12)
        add("START", KeyEvent.KEYCODE_BUTTON_START, 72, 36, center, 44, 12)
    }

    private fun applyLayoutExtras(data: GLRetroViewData) {
        if (intent.hasExtra(EXTRA_ASPECT_MODE)) {
            val value = intent.getIntExtra(EXTRA_ASPECT_MODE, 0)
            AspectRatioMode.values().firstOrNull { it.value == value }?.let { data.aspectRatioMode = it }
        }
        if (intent.hasExtra(EXTRA_ALIGNMENT)) {
            val value = intent.getIntExtra(EXTRA_ALIGNMENT, 0)
            ViewportAlignment.values().firstOrNull { it.value == value }?.let { data.viewportAlignment = it }
        }
        parseRect(intent.getStringExtra(EXTRA_OVERSCAN))?.let { data.overscanCrop = it }
        Log.i(
            TAG_LOG,
            "Layout: aspect ${data.aspectRatioMode}, alignment ${data.viewportAlignment}, overscan ${data.overscanCrop}, viewport ${intent.getStringExtra(EXTRA_VIEWPORT)}"
        )
    }

    private fun parseRect(text: String?): RectF? {
        val values = text?.split(',')?.mapNotNull { it.trim().toFloatOrNull() } ?: return null
        if (values.size != 4) {
            return null
        }
        return RectF(values[0], values[1], values[2], values[3])
    }

    private fun parseVariables(text: String?): Array<Variable> {
        return text.orEmpty()
            .split(';')
            .map { it.trim() }
            .filter { it.contains('=') }
            .map { Variable(it.substringBefore('=').trim(), it.substringAfter('=').trim()) }
            .toTypedArray()
    }

    private fun readSideFile(gameFile: String, extension: String): ByteArray? {
        val file = File(gameFile.substringBeforeLast('.') + "." + extension)
        return if (file.isFile) file.readBytes() else null
    }

    private fun showVulkanProbeScreen() {
        val textView = TextView(this).apply {
            setTextColor(Color.WHITE)
            setBackgroundColor(0xCC000000.toInt())
            textSize = 11f
            setPadding(16, 16, 16, 16)
            text = "Vulkan probe running..."
        }
        val scrollView = ScrollView(this).apply { addView(textView) }
        findViewById<FrameLayout>(android.R.id.content).addView(
            scrollView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT
            )
        )

        lifecycleScope.launch {
            val probeText = withContext(Dispatchers.IO) {
                val threadName = Thread.currentThread().name
                val firstStart = SystemClock.elapsedRealtimeNanos()
                val info = LibretroDroid.queryVulkanSupport()
                val firstEnd = SystemClock.elapsedRealtimeNanos()
                val cached = LibretroDroid.queryVulkanSupport()
                val secondEnd = SystemClock.elapsedRealtimeNanos()
                formatProbe(info, cached, threadName, firstEnd - firstStart, secondEnd - firstEnd)
            }
            Log.i(TAG_LOG, probeText)
            textView.text = probeText

            retroView.getGLRetroEvents().first { it is GLRetroView.GLRetroEvents.FrameRendered }
            val identity = withContext(Dispatchers.IO) { LibretroDroid.coreIdentity() }
            Log.i(TAG_LOG, "Core identity: $identity")
            textView.text = "$probeText\n\nCore identity:\n$identity"
        }
    }

    private fun formatProbe(
        info: VulkanSupportInfo?,
        cached: VulkanSupportInfo?,
        threadName: String,
        firstCallNanos: Long,
        secondCallNanos: Long,
    ): String {
        if (info == null) {
            return "queryVulkanSupport returned null"
        }
        return buildString {
            appendLine("available: ${info.available}")
            appendLine("failureReason: ${info.failureReason.ifEmpty { "none" }}")
            appendLine("loader: ${VulkanSupportInfo.versionName(info.loaderVersion)}")
            appendLine("instance: ${VulkanSupportInfo.versionName(info.instanceVersion)}")
            appendLine("device API: ${VulkanSupportInfo.versionName(info.deviceApiVersion)}")
            appendLine("effective API: ${VulkanSupportInfo.versionName(info.effectiveApiVersion)}")
            appendLine("device: ${info.deviceName} type ${info.deviceType}")
            appendLine("vendor: 0x${Integer.toHexString(info.vendorId)} device: 0x${Integer.toHexString(info.deviceId)}")
            appendLine("driver: 0x${java.lang.Long.toHexString(info.driverVersion)}")
            appendLine("swapchain: ${info.swapchain}")
            appendLine("storage16: ${info.storage16} storage8: ${info.storage8}")
            appendLine("float16Int8: ${info.float16Int8} timelineSemaphore: ${info.timelineSemaphore}")
            appendLine("externalMemoryHost: ${info.externalMemoryHost}")
            appendLine()
            appendLine(info.flagSources)
            appendLine()
            appendLine("thread: $threadName")
            appendLine("first call: ${firstCallNanos / 1000} us")
            appendLine("second call: ${secondCallNanos / 1000} us, same result: ${info == cached}")
        }.trimEnd()
    }

    /* Pipe motion events to the GLRetroView */
    override fun onGenericMotionEvent(event: MotionEvent?): Boolean {
        if (event != null && (::retroView.isInitialized || vulkanView != null)) {
            sendMotionEvent(
                event,
                GLRetroView.MOTION_SOURCE_DPAD,
                MotionEvent.AXIS_HAT_X,
                MotionEvent.AXIS_HAT_Y,
                0
            )
            sendMotionEvent(
                event,
                GLRetroView.MOTION_SOURCE_ANALOG_LEFT,
                MotionEvent.AXIS_X,
                MotionEvent.AXIS_Y,
                0
            )
            sendMotionEvent(
                event,
                GLRetroView.MOTION_SOURCE_ANALOG_RIGHT,
                MotionEvent.AXIS_Z,
                MotionEvent.AXIS_RZ,
                0
            )
        }
        return super.onGenericMotionEvent(event)
    }

    /*
     * Pipe hardware key events to the GLRetroView.
     *
     * WARNING: This method can override volume key events.
     */
    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (::retroView.isInitialized) {
            retroView.sendKeyEvent(event.action, keyCode)
        }
        vulkanView?.let {
            it.sendKeyEvent(event.action, keyCode)
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (::retroView.isInitialized) {
            retroView.sendKeyEvent(event.action, keyCode)
        }
        vulkanView?.let {
            it.sendKeyEvent(event.action, keyCode)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun sendMotionEvent(
            event: MotionEvent,
            source: Int,
            xAxis: Int,
            yAxis: Int,
            port: Int
    ) {
        if (::retroView.isInitialized) {
            retroView.sendMotionEvent(
                source,
                event.getAxisValue(xAxis),
                event.getAxisValue(yAxis),
                port
            )
        }
        vulkanView?.sendMotionEvent(
            source,
            event.getAxisValue(xAxis),
            event.getAxisValue(yAxis),
            port
        )
    }

    private fun handleEvent(event: Event) {
        when (event) {
            is Event.Button -> retroView.sendKeyEvent(event.action, event.id)
            is Event.Direction -> retroView.sendMotionEvent(event.id, event.xAxis, event.yAxis)
        }
    }

    private fun handleRumbleEvent(rumbleEvent: RumbleEvent) {
        Log.i(TAG_LOG, "Received rumble event: $rumbleEvent")
    }

    private fun initializeVirtualGamePad() {
        leftPad = RadialGamePad(VirtualGamePadConfigs.RETRO_PAD_LEFT, 8f, this)
        rightPad = RadialGamePad(VirtualGamePadConfigs.RETRO_PAD_RIGHT, 8f,this)

        // We want the pad anchored to the bottom of the screen
        leftPad.gravityX = -1f
        leftPad.gravityY = 1f

        rightPad.gravityX = 1f
        rightPad.gravityY = 1f

        findViewById<FrameLayout>(R.id.leftcontainer).addView(leftPad)
        findViewById<FrameLayout>(R.id.rightcontainer).addView(rightPad)

        lifecycleScope.launch {
            merge(leftPad.events(), rightPad.events())
                .flowWithLifecycle(lifecycle, Lifecycle.State.RESUMED)
                .collect {
                    handleEvent(it)
                }
        }
    }
}
