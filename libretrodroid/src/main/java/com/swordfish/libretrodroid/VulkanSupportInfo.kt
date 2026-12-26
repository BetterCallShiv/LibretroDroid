package com.swordfish.libretrodroid

data class VulkanSupportInfo(
    val available: Boolean,
    val failureReason: String,
    val loaderVersion: Int,
    val instanceVersion: Int,
    val deviceApiVersion: Int,
    val effectiveApiVersion: Int,
    val driverVersion: Long,
    val vendorId: Int,
    val deviceId: Int,
    val deviceType: Int,
    val deviceName: String,
    val swapchain: Boolean,
    val storage16: Boolean,
    val storage8: Boolean,
    val float16Int8: Boolean,
    val timelineSemaphore: Boolean,
    val externalMemoryHost: Boolean,
    val flagSources: String,
    val driverName: String = "",
    val driverInfo: String = "",
    val customDriverRequested: Boolean = false,
    val customDriverLoaded: Boolean = false,
) {
    companion object {
        fun versionName(version: Int): String {
            val major = (version ushr 22) and 0x7F
            val minor = (version ushr 12) and 0x3FF
            val patch = version and 0xFFF
            return "$major.$minor.$patch"
        }
    }
}
