# raw-voice-native

A Sunbird plugin that makes Discord's voice-message record raw, unprocessed microphone
audio on Android, with an optional volume boost. A small native library plus a JavaScript file.

## What it does

- Changes the microphone input preset Discord asks Android for (default: unprocessed).
- Boosts the captured samples (default 2x, about +6 dB), with a soft limiter so peaks don't clip.

It affects every Discord recording, voice calls included. Turning the switch off before a call is recommended.

It does not turn off Android's separate echo canceller or noise suppressor effects. Discord switches
the noise suppressor off itself, and the unprocessed source should not use the echo canceller either.