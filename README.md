# raw-voice-native

Source baseline: user-supplied v1.0 release archive. This development update is v1.2.2.

A Sunbird native plugin for Android arm64. It requests Android's **AAudio** `UNPROCESSED` input
preset and can boost samples delivered by AAudio input callbacks or blocking reads. It preallocates
a per-stream copy for callback input, so it does not modify AAudio's original input buffer.

## Settings

- **Raw microphone**: request the selected input preset for newly created AAudio streams and enable
  the optional sample boost. Turning it off passes the app's requested preset through and disables
  sample boosting.
- **Microphone preset**: Unprocessed (`9`), Generic (`1`), or Voice recognition (`6`).
- **Volume boost**: choose 1×, 2×, 4×, 8×, 16×, 32×, or 64× from a selector. Changes apply immediately; the diagnostic shows the gain value confirmed by the native library.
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

AAudio returns `AAUDIO_SESSION_ID_NONE` by default unless the app requests/allocates a session ID.
This plugin deliberately does not allocate one: Android notes that allocating or setting a session
ID may increase stream latency. With session ID `-1`, per-session AudioEffect enumeration is not
available through that stream ID.

These are read-only diagnostics: the plugin does not change communication mode or disable effects.
They cannot enumerate proprietary vendor-HAL processing or DSP implemented inside Phoenix after its
AAudio callback. If the support property is true, the session query finds no effects (or cannot run),
and the recording still sounds processed, the next investigation should instrument Phoenix's
downstream capture/DSP pipeline rather than alter Android routing blindly.


## Phoenix Voice bridge acknowledgement limitation

The three Voice host method IDs (`capabilities`, `messageCapabilities`, and `permissionState`) are listed in the Phoenix Android schema for versionCode `356207`. Sunbird's documented `phoenix.bridge.invoke(moduleId, methodId, args?, body?)` API returns a boolean. A `true` value is only a bridge dispatch acknowledgement, not the Voice method's result. This plugin therefore labels these values as acknowledgements and does not infer microphone permissions, supported codecs, noise suppression, or other capability values from them. The plugin does not currently have a documented bridge response subscription API.

For further host-side investigation, Sunbird's own DevTools `-Events` view can show host dispatch events, including the `@voice` event family (event ID 376 in schema 356207). If a response appears there after the probes run, capture only the relevant event metadata and redact account data. Do not treat a dispatch acknowledgement as evidence that Phoenix has or has not applied audio processing. Host method IDs are build-specific; verify the Phoenix schema version before relying on them after a client update.
