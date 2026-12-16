const assert = require("assert");
const fs = require("fs");
const vm = require("vm");

const source = fs.readFileSync("plugin/raw-voice-native.js.in", "utf8");

// Sunbird JavaScript plugin permissions are whitespace-separated. Keep this
// header comma-free: "native," is parsed as an invalid permission token.
assert.match(source, /^\/\/ @version 1\.3\.1$/m);
assert.match(source, /^\/\/ @permissions native hooks$/m);
assert.doesNotMatch(source, /^\/\/ @permissions .*[,]/m);
assert.match(source, /title: "Bypass session-based audio effects"/);
assert.doesNotMatch(source, /experimental/i);

async function bootPlugin(raw, withBridge = true) {
  let config;
  let report = "";
  const calls = [];
  const bridgeCalls = [];
  const chosen = { enabled: true, source: "9", gain: "2", bypassSessionEffects: true };
  global.phoenix = {
    settings: {
      define(definition) {
        config = definition;
        return chosen;
      },
    },
    native: {
      load: async () => 1,
      call: (_lib, name, argument) => {
        calls.push({ name, argument });
        if (name === "rawvoice_configure") return String(argument);
        return raw;
      },
    },
    ...(withBridge ? {
      bridge: {
        invoke: (moduleId, methodId) => {
          bridgeCalls.push({ moduleId, methodId });
          if (moduleId !== 61) throw new Error("unexpected host module");
          if ([246, 252, 255].includes(methodId)) return true;
          throw new Error("unexpected Voice method");
        },
      },
    } : {}),
    ui: {
      showSheet: async (args) => {
        report = args.text;
        return null;
      },
      toast() {},
      copy() {},
    },
    log: { info() {}, warn() {}, error() {} },
  };

  vm.runInThisContext(source, { filename: "raw-voice-native.js.in" });
  await new Promise((resolve) => setImmediate(resolve));
  await config.status.onPress();
  return { report, config, calls, bridgeCalls, chosen };
}

async function runReport(raw) {
  return (await bootPlugin(raw)).report;
}

(async () => {
  const currentNativeStatus =
    "hooks: preset=1 open=1 close=1 callback=1 read=1 | " +
    "calls: preset=1 open=1 close=1 callback=589 read=0 | " +
    "config: enabled=1 gain=64 preset=9 bypass_session_effects=0 | " +
    "input_streams=1 | " +
    "stream: sample_rate=48000 device_id=5 session_id=42 sharing_mode=1 performance_mode=12 frames_per_burst=192 frames_per_callback=192 | " +
    "session_control: bypass=0 direction=1 requested=0 applied=0 actual=42 forced=0 | " +
    "android: jni=ok audio_mode=3 unprocessed_supported=true session_effects=Acoustic_Echo_Canceler,Noise_Suppression | " +
    "AAudio input buffers=589 | boosted=589 | " +
    "changed_buffers=553 changed_samples=373177 processed_samples=376960 nonzero_samples=374000 callback_copy_bypassed=0 | " +
    "preset_applied=9 actual_input_preset=9 | " +
    "last=callback format=2 channels=1 peak_before_milli=0 peak_after_milli=0 rms_before_milli=0 rms_after_milli=0 peak_before_micro=120 peak_after_micro=240 rms_before_micro=40 rms_after_micro=80 | " +
    "max_levels=since_load peak_before_micro=16000 peak_after_micro=32000 rms_before_micro=4500 rms_after_micro=9000";

  const report = await runReport(currentNativeStatus);
  assert(report.includes("Native library confirms active gain=64x"));
  assert(report.includes("553 buffer(s) contained sample changes"));
  assert(report.includes("373177 of 376960 processed samples changed"));
  assert(report.includes("0.016000"));
  assert(report.includes("max_levels=since_load"));
  assert(report.includes("sample_rate=48000 Hz"));
  assert(report.includes("device_id=5"));
  assert(report.includes("session_id=42"));
  assert(report.includes("Session-based effect bypass is OFF"));
  assert(report.includes("IN_COMMUNICATION"));
  assert(report.includes("UNPROCESSED source is supported"));
  assert(report.includes("Acoustic_Echo_Canceler,Noise_Suppression"));
  assert(report.includes("PHOENIX VOICE HOST BRIDGE (DISPATCH ACKNOWLEDGEMENTS ONLY)"));
  assert(report.includes("Sunbird Bridge.invoke returns a boolean"));
  assert(report.includes("pinned to Phoenix Android schema versionCode 356207"));
  assert(report.includes("Voice.capabilities: bridge.invoke returned true (boolean only; not the Voice method result)"));
  assert(report.includes("Voice.messageCapabilities: bridge.invoke returned true (boolean only; not the Voice method result)"));
  assert(report.includes("Voice.permissionState: bridge.invoke returned true (boolean only; not the Voice method result)"));
  assert(!report.includes("supportsUnprocessed"));
  assert(!report.includes("maxDurationMs"));
  assert(!report.includes('"microphone":"granted"'));
  assert(!report.includes("changed_buffers=unavailable"));
  assert(!report.includes("across ? sample"));


  const noSessionStatus = currentNativeStatus
    .replace("session_id=42", "session_id=-1")
    .replace("bypass_session_effects=0", "bypass_session_effects=1")
    .replace("session_control: bypass=0 direction=1 requested=0 applied=0 actual=42 forced=0", "session_control: bypass=1 direction=1 requested=0 applied=-1 actual=-1 forced=1")
    .replace("unprocessed_supported=true", "unprocessed_supported=false")
    .replace("session_effects=Acoustic_Echo_Canceler,Noise_Suppression", "session_effects=not_queryable_no_session_id");
  const noSessionReport = await runReport(noSessionStatus);
  assert(noSessionReport.includes("UNPROCESSED source is not supported"));
  assert(noSessionReport.includes("AAUDIO_SESSION_ID_NONE (-1)"));
  assert(noSessionReport.includes("not rule out device/HAL processing"));
  assert(noSessionReport.includes("SESSION-EFFECT BYPASS CONFIRMED"));
  assert(noSessionReport.includes("per-session AudioEffect processors such as AEC cannot attach"));

  const nullEffectsStatus = currentNativeStatus.replace(
    "session_effects=Acoustic_Echo_Canceler,Noise_Suppression",
    "session_effects=none_or_null"
  );
  const nullEffectsReport = await runReport(nullEffectsStatus);
  assert(nullEffectsReport.includes("returned a null descriptor list"));
  assert(!nullEffectsReport.includes("Android reports these pre-processing effect descriptors"));

  const hiddenEffectsStatus = currentNativeStatus.replace(
    "session_effects=Acoustic_Echo_Canceler,Noise_Suppression",
    "session_effects=query_hidden_or_unavailable"
  );
  const hiddenEffectsReport = await runReport(hiddenEffectsStatus);
  assert(hiddenEffectsReport.includes("could not query its pre-processing effect list"));

  // v0.6.0 grouped the changed counters into the same segment as boosted=.
  const legacyStatus = currentNativeStatus
    .replace("boosted=589 | changed_buffers=", "boosted=589 changed_buffers=")
    .replace(" processed_samples=376960 nonzero_samples=374000", "");
  const legacyReport = await runReport(legacyStatus);
  assert(legacyReport.includes("553 buffer(s) contained sample changes"));
  assert(legacyReport.includes("373177 sample(s) changed"));
  assert(!legacyReport.includes("changed_buffers=unavailable"));

  // Bridge.invoke returns a boolean acknowledgement, not a Voice method result.
  // The diagnostics must not treat a successful dispatch as capabilities data.
  assert(source.includes("boolean only; not the Voice method result"));

  // Sunbird invokes onChange with the committed select value. The plugin must
  // forward that exact value, not a stale getter value from its prior setting.
  const plugin = await bootPlugin(currentNativeStatus);
  assert.strictEqual(plugin.config.bypassSessionEffects.default, true, "session-effect bypass is on by default");
  const startupConfig = plugin.calls.filter((call) => call.name === "rawvoice_configure").at(-1);
  assert(startupConfig.argument.includes("bypass_session_effects=1"), "startup sends the default-on bypass to native code");
  assert.deepStrictEqual(plugin.bridgeCalls, [
    { moduleId: 61, methodId: 246 },
    { moduleId: 61, methodId: 252 },
    { moduleId: 61, methodId: 255 },
  ]);
  plugin.config.gain.onChange("16");
  const gainCall = plugin.calls.filter((call) => call.name === "rawvoice_configure").at(-1);
  assert(gainCall.argument.includes("gain=16"));
  plugin.config.gain.onChange("64");
  const maxGainCall = plugin.calls.filter((call) => call.name === "rawvoice_configure").at(-1);
  assert(maxGainCall.argument.includes("gain=64"));
  plugin.config.bypassSessionEffects.onChange(true);
  const bypassCall = plugin.calls.filter((call) => call.name === "rawvoice_configure").at(-1);
  assert(bypassCall.argument.includes("bypass_session_effects=1"));
  plugin.config.bypassSessionEffects.onChange(false);
  const bypassOffCall = plugin.calls.filter((call) => call.name === "rawvoice_configure").at(-1);
  assert(bypassOffCall.argument.includes("bypass_session_effects=0"));

  const withoutBridge = await bootPlugin(currentNativeStatus, false);
  assert(withoutBridge.report.includes("unavailable: hooks permission or Android host bridge unavailable"));

  process.stdout.write("PASS current diagnostic parser\nPASS legacy diagnostic parser\nPASS Phoenix Voice bridge boolean-result labeling\nPASS graceful no-bridge fallback\nPASS gain selector forwards committed values\nPASS session-effect bypass defaults on and selector forwards on/off values\n");
})().catch((error) => {
  process.stderr.write(`${error.stack || error}\n`);
  process.exitCode = 1;
});
