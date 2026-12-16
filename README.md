# raw-voice-native

A Sunbird native plugin for Android arm64. It requests Android's **AAudio** `UNPROCESSED` input
preset and can boost samples delivered by AAudio input callbacks or blocking reads. It preallocates
a per-stream copy for callback input, so it does not modify AAudio's original input buffer. Version
0.6 adds stream-context recycling on close; version 0.6.1 fixes diagnostic counter parsing, adds micro-scale
level precision and loudest-buffer measurements since plugin load, and reports total/non-zero sample counts.
Version 0.5 added safe callback copies; version 0.4 added opened-stream preset verification and before/after sample levels.

## Important limitation

This plugin hooks the public **AAudio C API only**. It does not hook Java `android.media.AudioRecord`,
`MediaRecorder`, Oboe's alternative backends, or Android's system audio-effect framework directly.
Phoenix may use a different capture path for voice messages or calls. If the status screen continues
to show `AAudio input buffers=0` after a fresh recording has started, that recording did not reach
these AAudio hooks and this plugin cannot change it. The original implementation incorrectly implied
that it affected every Discord recording; that is not guaranteed.

The `UNPROCESSED` preset is a request to Android. The diagnostic now reports the preset returned
for the opened AAudio input stream, but this still cannot prove every vendor audio-HAL effect is off. Echo cancellation, noise suppression, and automatic gain control may
also be controlled separately by the app, Android, or the device manufacturer.

## Settings

- **Raw microphone**: request the selected input preset for newly created AAudio streams and enable
  the optional sample boost. Turning it off passes the app's requested preset through and disables
  sample boosting.
- **Microphone preset**: Unprocessed (`9`), Generic (`1`), or Voice recognition (`6`).
- **Volume boost**: choose 1×, 2×, 4×, 8×, 16×, 32×, or 64× from a selector. Changes apply immediately; the diagnostic shows the gain value confirmed by the native library.
- **Show status / diagnose**: opens a scrollable native report with hook counts, opened-stream input preset, changed-sample counts, processed/non-zero sample totals, precise peak/RMS values for the last buffer, and the loudest-buffer peak/RMS since plugin load. The report can be copied to the clipboard; it is not shown in a short toast.

Settings apply to streams created after the change. Stop and start the recording or call before
checking the counters. Do not leave the boost enabled for calls unless that is what you intend.

## Build and install

1. Push a version tag such as `v0.6.2`. The GitHub Actions workflow builds `libraw_voice_native.so`
   for Android arm64, renders `raw-voice-native.js` with that release's URL and SHA-256, and attaches
   both files to the release.
2. Install **`raw-voice-native.js`** in Sunbird → Settings → Sunbird → Plugins. The `.js.in` file in
   this repository is a build template, not an installable plugin.
3. Approve the plugin's native-code permission when Sunbird asks. If the plugin was already running
   before permission was approved, disable and re-enable it so the native library is loaded.
4. Start a new recording and press **Show status / diagnose**.

A manually dispatched workflow run on a branch is validation-only and uploads the native binary as
an artifact; it does not create an installable JavaScript file. A tagged release is required because
`phoenix.native.load()` fetches the `.so` over HTTPS and checks its pinned SHA-256.

## Tests

The host test uses a fake AAudio shared library to validate preset replacement, opened-stream inspection, callback/read sample boosting, settings parsing, unload behavior, and diagnostic sample-level counters. Passing these tests verifies
the native logic against the fake API; it does not prove that a particular Phoenix build uses AAudio.
