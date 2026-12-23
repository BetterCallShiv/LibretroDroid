package com.swordfish.libretrodroid

sealed class CoreEvent {
    data class Message(
        val text: String,
        val durationMs: Int,
        val level: Int,
        val type: Int,
        val priority: Int,
        val progress: Int,
    ) : CoreEvent()

    data class TextRequest(
        val id: Int,
        val constraints: Int,
        val maxLength: Int,
        val multiline: Boolean,
        val text: String,
    ) : CoreEvent()

    object TextRequestEnded : CoreEvent()

    object Shutdown : CoreEvent()

    companion object {
        const val LEVEL_DEBUG = 0
        const val LEVEL_INFO = 1
        const val LEVEL_WARN = 2
        const val LEVEL_ERROR = 3

        const val TYPE_NOTIFICATION = 0
        const val TYPE_NOTIFICATION_ALT = 1
        const val TYPE_STATUS = 2
        const val TYPE_PROGRESS = 3
    }
}
