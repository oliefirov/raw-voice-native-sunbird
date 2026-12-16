const assert = require("assert");
const fs = require("fs");
const vm = require("vm");

const source = fs.readFileSync("plugin/raw-voice-native.js.in", "utf8");

async function runReport(raw) {
  let config;
  let report = "";
  global.phoenix = {
    settings: {
      define(definition) {
        config = definition;
        return { enabled: true, source: "9", gain: 2 };
      },
    },
    native: {
      load: async () => 1,
      call: () => raw,
    },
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
  return report;
}

(async () => {
  const currentNativeStatus =
    "hooks: preset=1 open=1 close=1 callback=1 read=1 | " +
    "calls: preset=1 open=1 close=1 callback=589 read=0 | " +
    "input_streams=1 | AAudio input buffers=589 | boosted=589 | " +
    "changed_buffers=553 changed_samples=373177 processed_samples=376960 nonzero_samples=374000 callback_copy_bypassed=0 | " +
    "preset_applied=9 actual_input_preset=9 | " +
    "last=callback format=2 channels=1 peak_before_milli=0 peak_after_milli=0 rms_before_milli=0 rms_after_milli=0 peak_before_micro=120 peak_after_micro=240 rms_before_micro=40 rms_after_micro=80 | " +
    "max_levels=since_load peak_before_micro=16000 peak_after_micro=32000 rms_before_micro=4500 rms_after_micro=9000";

  const report = await runReport(currentNativeStatus);
  assert(report.includes("553 buffer(s) contained sample changes"));
  assert(report.includes("373177 of 376960 processed samples changed"));
  assert(report.includes("0.016000"));
  assert(report.includes("max_levels=since_load"));
  assert(!report.includes("changed_buffers=unavailable"));
  assert(!report.includes("across ? sample"));

  // v0.6.0 grouped the changed counters into the same segment as boosted=.
  const legacyStatus = currentNativeStatus
    .replace("boosted=589 | changed_buffers=", "boosted=589 changed_buffers=")
    .replace(" processed_samples=376960 nonzero_samples=374000", "");
  const legacyReport = await runReport(legacyStatus);
  assert(legacyReport.includes("553 buffer(s) contained sample changes"));
  assert(legacyReport.includes("373177 sample(s) changed"));
  assert(!legacyReport.includes("changed_buffers=unavailable"));

  process.stdout.write("PASS current diagnostic parser\nPASS legacy diagnostic parser\n");
})().catch((error) => {
  process.stderr.write(`${error.stack || error}\n`);
  process.exitCode = 1;
});
