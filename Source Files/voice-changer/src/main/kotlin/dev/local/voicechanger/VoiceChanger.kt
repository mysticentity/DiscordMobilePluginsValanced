@file:JvmName("VoiceChanger")

package dev.local.voicechanger

import android.app.Application
import android.content.Context
import android.os.Process
import android.util.Log
import app.valenced.plugins.plugin
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread

private const val TAG = "VoiceChanger"
private const val CONFIG_NAME = "voicechanger.cfg"

private val watching = AtomicBoolean(false)
private var nativeReady = false

val voiceChanger = plugin {
    start { startVoiceChanger() }
    stop { stopVoiceChanger() }
}

private fun startVoiceChanger() {
    val ctx = appContext()
    if (ctx == null) {
        Log.e(TAG, "Could not get the application context")
        return
    }
    if (!loadNative(ctx)) return
    if (!NativeVoice.nativeInstall()) {
        Log.e(TAG, "nativeInstall failed. If an OpenSL ES engine already exists, fully restart the app.")
        return
    }
    nativeReady = true
    startConfigWatcher(ctx)
}

private fun stopVoiceChanger() {
    watching.set(false)
    // Hooks stay installed (they cannot be safely unloaded), but processing is switched off.
    if (nativeReady) NativeVoice.nativeSetParams(false, 0f)
    Log.i(TAG, "Stopped: processing disabled (restart the app to fully remove hooks)")
}

private fun appContext(): Context? = try {
    Class.forName("android.app.ActivityThread")
        .getMethod("currentApplication")
        .invoke(null) as? Application
} catch (t: Throwable) {
    Log.e(TAG, "appContext failed: $t")
    null
}

/** Copies the .so out of plugin.jar's resources and loads it. */
private fun loadNative(ctx: Context): Boolean {
    return try {
        val abi = if (Process.is64Bit()) "arm64-v8a" else "armeabi-v7a"
        val resource = "native/$abi/libvoicechanger.so"
        val stream = NativeVoice::class.java.classLoader?.getResourceAsStream(resource)
        if (stream == null) {
            Log.e(TAG, "Missing resource $resource in plugin.jar (did you run cpp/build-native.sh?)")
            return false
        }
        val out = File(ctx.codeCacheDir, "libvoicechanger.so")
        if (out.exists()) out.delete()
        stream.use { input -> out.outputStream().use { input.copyTo(it) } }
        out.setReadOnly() // Android 14+ requires dynamically loaded code to be read-only
        System.load(out.absolutePath)
        Log.i(TAG, "Loaded native library for $abi")
        true
    } catch (t: Throwable) {
        Log.e(TAG, "loadNative failed: $t")
        false
    }
}

/**
 * Settings come from a small text file, re-read every 500 ms, until the in-app settings page exists:
 *   <external files dir>/voicechanger.cfg   e.g. /sdcard/Android/data/<package>/files/voicechanger.cfg
 * Keys: enabled=0|1, semitones=-12..12
 */
private fun startConfigWatcher(ctx: Context) {
    val dir = ctx.getExternalFilesDir(null) ?: ctx.filesDir
    val file = File(dir, CONFIG_NAME)
    if (!file.exists()) {
        runCatching { file.writeText("# Voice Changer (re-read every 500 ms)\nenabled=0\nsemitones=-4\n") }
    }
    Log.i(TAG, "Watching config: ${file.absolutePath}")

    if (!watching.compareAndSet(false, true)) return
    thread(isDaemon = true, name = "voicechanger-config") {
        var lastModified = -1L
        while (watching.get()) {
            try {
                if (file.exists() && file.lastModified() != lastModified) {
                    lastModified = file.lastModified()
                    var enabled = false
                    var semitones = 0f
                    file.readLines().forEach { raw ->
                        val line = raw.trim()
                        if (line.isEmpty() || line.startsWith("#")) return@forEach
                        val (k, v) = line.split("=", limit = 2).let { it[0].trim() to it.getOrElse(1) { "" }.trim() }
                        when (k) {
                            "enabled" -> enabled = v == "1" || v.equals("true", ignoreCase = true)
                            "semitones" -> semitones = v.toFloatOrNull() ?: 0f
                        }
                    }
                    NativeVoice.nativeSetParams(enabled, semitones)
                    Log.i(TAG, "Config applied: enabled=$enabled semitones=$semitones")
                }
            } catch (t: Throwable) {
                Log.w(TAG, "Config read failed: $t")
            }
            Thread.sleep(500)
        }
    }
}
