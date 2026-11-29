package dev.local.voicechanger

/** JNI bridge to libvoicechanger.so. Symbol names in cpp/voicechanger.cpp depend on this package and class name. */
object NativeVoice {
    /** Patches OpenSL ES so recorder buffers pass through the engine. Safe to call more than once. */
    @JvmStatic
    external fun nativeInstall(): Boolean

    /** Enables or disables processing and sets the pitch shift (clamped to -12..+12 semitones). */
    @JvmStatic
    external fun nativeSetParams(enabled: Boolean, semitones: Float)
}
