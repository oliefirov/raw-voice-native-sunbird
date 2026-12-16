# Raw Voice Native

Raw Voice Native is a Sunbird plugin for Android arm64. It requests Android's AAudio **Unprocessed** microphone preset, applies configurable microphone gain, and bypasses session-attached Android audio effects on input streams.

## Settings

- **Raw microphone** — enables the selected input preset and microphone gain.
- **Microphone preset** — Unprocessed (default), Generic, or Voice recognition.
- **Volume boost** — 1× to 64×. The default is 2×; higher gain can clip or amplify background noise.
- **Bypass session-based audio effects** — **on by default**. New AAudio input streams use `AAUDIO_SESSION_ID_NONE` (`-1`), preventing Android effects attached by session, including session-based Acoustic Echo Cancellation, from attaching to that stream. Turn it off to restore Phoenix's requested session. This can reduce echo cancellation during live calls.
- **Show status / diagnose** — displays and can copy hook status, stream details, and before/after audio levels.

Settings affect newly opened AAudio input streams. Stop and restart the recording after changing them.

## Compatibility and limitations

- Requires Sunbird on Android arm64 and the plugin's `native` and `hooks` permissions.
- Hooks AAudio input only. It does not intercept Java `AudioRecord`, `MediaRecorder`, or capture paths that do not use AAudio.
- Session bypass prevents session-attached Android effects from attaching through the stream's session ID. It does not disable vendor audio-HAL processing or DSP applied later by Phoenix.
- The diagnostic levels describe audio at the plugin's AAudio hook, not the final encoded voice message.
