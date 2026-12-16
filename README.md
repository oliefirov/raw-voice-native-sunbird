# raw-voice-native

Source baseline: user-supplied v1.0 release archive. This development update is v1.3.0.

A Sunbird native plugin for Android arm64. It requests Android's **AAudio** `UNPROCESSED` input
preset and can boost samples delivered by AAudio input callbacks or blocking reads. It preallocates
a per-stream copy for callback input, so it does not modify AAudio's original input buffer.

## Settings

- **Raw microphone**: request the selected input preset for newly created AAudio streams and enable
  the optional sample boost. Turning it off passes the app's requested preset through and disables
  sample boosting.
- **Microphone preset**: Unprocessed (`9`), Generic (`1`), or Voice recognition (`6`).
- **Volume boost**: choose 1×, 2×, 4×, 8×, 16×, 32×, or 64× from a selector. Changes apply immediately; the diagnostic shows the gain value confirmed by the native library.
- **Bypass session-based audio effects (experimental)**: off by default. When enabled, the plugin forces newly opened AAudio input builders to use `AAUDIO_SESSION_ID_NONE` (`-1`) immediately before stream creation. It only targets input streams; output stream session IDs are left untouched. If the opened input stream reports session ID `-1`, Android's session-attached `AudioEffect` processors (including session-based AEC) cannot attach to that stream through a per-session ID. This is broader than disabling AEC: it can also prevent other session-bound effects, and may reduce echo handling in live calls. Test voice messages first and leave it off for calls unless that trade-off is intended. Stop and restart recording after toggling.
- **Show status / diagnose**: opens a scrollable native report with hook counts, opened-stream preset, sample rate, device ID, AAudio session ID, sharing/performance modes, callback/burst sizes, changed-sample counts, precise peak/RMS values, plus AAudio stream details and accurately labelled Phoenix Voice host-bridge dispatch acknowledgements. The report can be copied to the clipboard.

Settings apply to streams created after the change. Stop and start the recording or call before
checking the counters. Do not leave the boost enabled for calls unless that is what you intend.

## What the diagnostics can and cannot prove

The stream's `UNPROCESSED` preset value only reports the AAudio configuration. The plugin also
queries `AudioManager.PROPERTY_SUPPORT_AUDIO_SOURCE_UNPROCESSED`, which Android documents as the
support signal for an unprocessed source with the expected frequency range and level response. It
reads the current Android audio mode and, when an AAudio session ID exists and the runtime permits
it, attempts `AudioEffect.queryPreProcessings(session)` to list pre-processing effect descriptors
registered to that session. This last method is a hidden (`@hide`) Android framework API, so hidden-API
policy or OEM changes may block it; the report explicitly labels blocked/unknown results as inconclusive.

AAudio's `AAUDIO_SESSION_ID_NONE` (`-1`) means that session-based effects cannot be used with the
stream. With the experimental bypass off, the plugin preserves the session ID requested by Phoenix.
With it on, the plugin hooks `AAudioStreamBuilder_setDirection`, `AAudioStreamBuilder_setSessionId`,
`AAudioStreamBuilder_openStream`, and builder deletion; it identifies input builders and reapplies
session ID `-1` immediately before opening the input stream. Output builders are not modified.
The report distinguishes requested, applied, and actual session IDs. Only treat the bypass as
confirmed when `forced=1` and the opened input stream reports `actual=-1`.

This is not a direct call to `AcousticEchoCanceler.setEnabled(false)`. It prevents session-attached
Android `AudioEffect` processors from attaching through that AAudio stream's session ID. It is a
broader intervention than disabling AEC and can remove echo cancellation or other session effects
that Phoenix expected. The user's AudioFlinger capture-session dump showed an enabled AOSP Acoustic
Echo Canceler and a registered-but-disabled Noise Suppression effect on the Discord session. This
makes session bypass a targeted experiment, not a proven cure. Keep it off for live calls unless
this is acceptable. It does not disable proprietary vendor-HAL processing or DSP implemented inside
Phoenix after its AAudio callback.
It only affects new AAudio input streams, so stop and restart recording after toggling. The plugin
does not change Android communication mode or system-wide audio routing.


## Phoenix Voice bridge acknowledgement limitation

The three Voice host method IDs (`capabilities`, `messageCapabilities`, and `permissionState`) are listed in the Phoenix Android schema for versionCode `356207`. Sunbird's documented `phoenix.bridge.invoke(moduleId, methodId, args?, body?)` API returns a boolean. A `true` value is only a bridge dispatch acknowledgement, not the Voice method's result. This plugin therefore labels these values as acknowledgements and does not infer microphone permissions, supported codecs, noise suppression, or other capability values from them. The plugin does not currently have a documented bridge response subscription API.

For further host-side investigation, Sunbird's own DevTools `-Events` view can show host dispatch events, including the `@voice` event family (event ID 376 in schema 356207). If a response appears there after the probes run, capture only the relevant event metadata and redact account data. Do not treat a dispatch acknowledgement as evidence that Phoenix has or has not applied audio processing. Host method IDs are build-specific; verify the Phoenix schema version before relying on them after a client update.
