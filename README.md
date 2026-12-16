# raw-voice-native

A Sunbird native plugin for Android arm64. It requests Android's **AAudio** `UNPROCESSED` input
preset and can boost samples delivered by AAudio input callbacks or blocking reads. It preallocates
a per-stream copy for callback input, so it does not modify AAudio's original input buffer.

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
