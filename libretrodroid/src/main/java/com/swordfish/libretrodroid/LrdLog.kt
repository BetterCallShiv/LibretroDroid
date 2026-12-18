package com.swordfish.libretrodroid

import android.util.Log

internal object LrdLog {

    fun w(tag: String, message: String, tr: Throwable? = null) {
        if (tr != null) {
            Log.w(tag, message, tr)
        } else {
            Log.w(tag, message)
        }
        forwardToNativeFile(Log.WARN, tag, message, tr)
    }

    fun e(tag: String, message: String, tr: Throwable? = null) {
        if (tr != null) {
            Log.e(tag, message, tr)
        } else {
            Log.e(tag, message)
        }
        forwardToNativeFile(Log.ERROR, tag, message, tr)
    }

    private fun forwardToNativeFile(priority: Int, tag: String, message: String, tr: Throwable?) {
        runCatching {
            if (!LibretroDroid.isNativeFileLoggingEnabled()) {
                return
            }
            val fullMessage = if (tr != null) {
                "$message\n${Log.getStackTraceString(tr)}"
            } else {
                message
            }
            LibretroDroid.appendNativeLog(priority, tag, fullMessage)
        }
    }
}
