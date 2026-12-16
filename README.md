# raw-voice-native

A Sunbird native plugin for Android arm64. It requests Android's **AAudio** `UNPROCESSED` input
preset and can boost samples delivered by AAudio input callbacks or blocking reads. It preallocates
a per-stream copy for callback input, so it does not modify AAudio's original input buffer.

## Settings

- **Raw microphone**: request the selected input preset for newly created AAudio streams and enable
  the optional sample boost. Turning it off passes the app's requested preset through and disables
  sample boosting.
- **Microphone preset**: Unprocessed (`9`), Generic (`1`), or Voice recognition (`6`).
- **Volume boost**: choose 1×, 2×, 4×, 8×, 16×, 32×, or 64× from a selector. Changes apply immediately; the diagnostic shows the gain value confirmed by the native library.
- **Show status / diagnose**: opens a scrollable native report with hook counts, opened-stream input preset, changed-sample counts, processed/non-zero sample totals, precise peak/RMS values for the last buffer, and the loudest-buffer peak/RMS since plugin load. The report can be copied to the clipboard; it is not shown in a short toast.

Settings apply to streams created after the change. Stop and start the recording or call before
checking the counters. Do not leave the boost enabled for calls unless that is what you intend.
