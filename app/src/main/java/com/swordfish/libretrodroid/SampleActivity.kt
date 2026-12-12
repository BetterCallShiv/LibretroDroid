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

import android.graphics.Color
import android.os.Bundle
import android.os.SystemClock
import android.util.Log
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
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
        private const val GRAPHICS_API_VULKAN = "vulkan"
        private const val EXTRA_CORE = "core"
        private const val EXTRA_GAME = "game"
        private const val EXTRA_VARIABLES = "variables"
        private const val DEFAULT_CORE = "libmgba_libretro_android.so"
        private const val DEFAULT_GAME = "/data/data/com.android.gl2jni/files/example.gba"
    }

    private lateinit var retroView: GLRetroView

    private lateinit var leftPad: RadialGamePad
    private lateinit var rightPad: RadialGamePad

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.sample_activity)

        if (intent.getStringExtra(EXTRA_GRAPHICS_API) == GRAPHICS_API_VULKAN) {
            showVulkanView()
            return
        }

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
        }
        Log.i(
            TAG_LOG,
            "Graphics API: Vulkan, core $coreFile, game $gameFile, variables ${data.variables.joinToString { "${it.key}=${it.value}" }}"
        )
        val vulkanView = VulkanRetroView(this, data)
        lifecycle.addObserver(vulkanView)
        lifecycleScope.launch {
            vulkanView.getGLRetroErrors()
                .flowWithLifecycle(lifecycle, Lifecycle.State.CREATED)
                .collect { errorCode ->
                    val sramSize = LibretroDroid.serializeSRAM()?.size
                    Log.e(TAG_LOG, "Vulkan view error $errorCode, serializeSRAM size ${sramSize ?: "null"}")
                }
        }
        findViewById<FrameLayout>(R.id.gamecontainer).addView(
            vulkanView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )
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
        if (event != null && ::retroView.isInitialized) {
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
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (::retroView.isInitialized) {
            retroView.sendKeyEvent(event.action, keyCode)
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
        retroView.sendMotionEvent(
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
