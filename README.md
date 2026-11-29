# Voice Changer (Valenced plugin)

Native OpenSL ES interposition + real-time pitch shifter. Version 0.1: native engine and a
config-file control. In-app settings UI comes next.

## Build
1. Copy this folder to `plugins/voice-changer/` in your Valenced plugin template repo.
2. `export ANDROID_NDK_HOME=/path/to/ndk && plugins/voice-changer/cpp/build-native.sh`
3. `./gradlew packageVoiceChanger` -> ZIP in `build/dist/`
4. Sideload in Valenced (Plugins -> Install from file), enable it, then fully restart Discord.

## Test (two stages)
Has not been tested and I don't know if it will even work.

Stage 1 (observe only, default `enabled=0`): join a voice channel and unmute. Expect:
  - `patched ...` six times, then `installed`
  - `recorder created: rate=... ch=1 bits=16`, `recorder buffer queue attached`
  - a `capture ... peak=...` line every 2 s; `peak` should rise when you speak.
If you see peak values, the capture path is confirmed and the audio buffers are reachable.

Stage 2 (process): edit `<external files dir>/voicechanger.cfg` (path is logged as "Watching config"),
for example `/sdcard/Android/data/<discord package>/files/voicechanger.cfg`:
    enabled=1
    semitones=-4
Applied within 500 ms. Have a friend (or a second account) listen.

## Known limits
- Hooks cannot be removed at runtime: disabling the plugin only switches processing off.
- Only mono 16-bit recorders are processed; other formats pass through (logged).
- If Discord created its OpenSL ES engine before the plugin ran, install may fail: restart the app.
- Pitch shift moves formants too (chipmunk/deep-voice). Formant-preserving shift is a later step.
- Native-library loading from plugin.jar resources is my design, not something the docs confirm.
