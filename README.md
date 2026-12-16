# Raw Voice Native

Raw Voice Native is a Sunbird plugin for Android arm64. It requests AAudio's **Unprocessed** input preset, applies configurable microphone gain, and bypasses Android audio effects attached to the AAudio input session.

## Settings

- **Raw microphone** — enables or disables preset and gain processing.
- **Microphone preset** — Unprocessed (default), Generic, or Voice recognition.
- **Volume boost** — 1×–64× (default 2×). Higher values can clip audio and amplify background noise.
- **Bypass session-based audio effects** — enabled by default. New input streams use `AAUDIO_SESSION_ID_NONE` (`-1`), preventing session-attached effects such as AEC from attaching. This can reduce echo cancellation during live calls.
- **Show status / diagnose** — displays hook, stream, bypass, and audio-level diagnostics; the report can be copied.

Changes apply to newly opened AAudio input streams. Stop and restart recording after changing settings.

## Requirements and limitations

- Sunbird on Android arm64; grant the plugin's `native` and `hooks` permissions.
- Only AAudio capture is modified. Java `AudioRecord`, `MediaRecorder`, and other capture paths are not intercepted.
- Session bypass does not disable vendor audio-HAL processing or DSP applied later by Phoenix.
- Diagnostic levels are measured at the plugin hook, not on the final encoded voice message.
