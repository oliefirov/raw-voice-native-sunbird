#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
   uint32_t version;
   size_t context;
   void (*log)(size_t, uint32_t, const uint8_t *, size_t);
   int32_t (*hook)(size_t, void *, void *, void **);
   int32_t (*unhook)(size_t, void *);
} Api;
typedef void (*Reply)(void *, const uint8_t *, size_t);
typedef int32_t (*DataCallback)(void *, void *, void *, int32_t);
typedef struct {
   int32_t direction, format, channels, preset;
   int32_t sample_rate, device_id, session_id, sharing_mode;
   int32_t performance_mode, frames_per_burst, frames_per_callback;
} Stream;

#define MAX 16
static struct { void *target, *detour; } hooks[MAX];
static int nhooks;
static char reply_buf[1200];
static int failures;

static void fake_log(size_t c, uint32_t l, const uint8_t *t, size_t n) { (void)c; printf("  [log %u] %.*s\n", l, (int)n, t); }
static int32_t fake_hook(size_t c, void *target, void *detour, void **orig) { (void)c; hooks[nhooks].target = target; hooks[nhooks].detour = detour; nhooks++; *orig = target; return 0; }
static int32_t fake_unhook(size_t c, void *t) { (void)c; (void)t; return 0; }
static void fake_reply(void *slot, const uint8_t *b, size_t n) { (void)slot; memcpy(reply_buf, b, n); reply_buf[n] = 0; }

static void *detour_of(void *lib, const char *name) {
   void *t = dlsym(lib, name);
   for (int i = 0; i < nhooks; i++) if (hooks[i].target == t) return hooks[i].detour;
   return NULL;
}
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) failures++; }
static int near(float a, float b) { return fabsf(a - b) < 0.002f; }

static float seen[4];
static int32_t app_cb(void *s, void *u, void *audio, int32_t frames) { (void)s; (void)u; memcpy(seen, audio, sizeof(float) * frames); return 0; }
static int16_t seen16[2];
static int32_t app_cb16(void *s, void *u, void *audio, int32_t frames) { (void)s; (void)u; memcpy(seen16, audio, sizeof(int16_t) * frames); return 0; }

int main(void) {
   void *aaudio = dlopen("libaaudio.so", RTLD_NOW | RTLD_GLOBAL);
   void *lib = dlopen("/tmp/libraw_voice_native.so", RTLD_NOW);
   if (!aaudio || !lib) { printf("load failed: %s\n", dlerror()); return 1; }
   Api api = {1, 7, fake_log, fake_hook, fake_unhook};
   int32_t (*init)(const Api *) = dlsym(lib, "sunbird_native_init");
   void (*unload)(void) = dlsym(lib, "sunbird_native_unload");
   void (*configure)(const uint8_t *, size_t, Reply, void *) = dlsym(lib, "rawvoice_configure");
   void (*status)(const uint8_t *, size_t, Reply, void *) = dlsym(lib, "rawvoice_status");
   int32_t *last_preset = dlsym(aaudio, "fake_last_preset");
   float *read_value = dlsym(aaudio, "fake_read_value");

   check(init(&api) == 0 && nhooks == 8, "init installs 8 hooks");
   status(NULL, 0, fake_reply, NULL);
   check(strstr(reply_buf, "bypass_session_effects=1") != NULL,
         "native session-effect bypass defaults on before JavaScript configuration");
   Api bad = {2, 0, 0, 0, 0};
   check(init(&bad) == 1, "init refuses an unknown ABI version");

   void (*preset)(void *, int32_t) = (void (*)(void *, int32_t))detour_of(aaudio, "AAudioStreamBuilder_setInputPreset");
   void (*direction)(void *, int32_t) = (void (*)(void *, int32_t))detour_of(aaudio, "AAudioStreamBuilder_setDirection");
   void (*session_id)(void *, int32_t) = (void (*)(void *, int32_t))detour_of(aaudio, "AAudioStreamBuilder_setSessionId");
   void (*builder_delete)(void *) = (void (*)(void *))detour_of(aaudio, "AAudioStreamBuilder_delete");
   void (*setcb)(void *, DataCallback, void *) = (void (*)(void *, DataCallback, void *))detour_of(aaudio, "AAudioStreamBuilder_setDataCallback");
   int32_t (*open_stream)(void *, void **) = detour_of(aaudio, "AAudioStreamBuilder_openStream");
   int32_t (*close_stream)(void *) = detour_of(aaudio, "AAudioStream_close");
   int32_t (*rd)(void *, void *, int32_t, int64_t) = detour_of(aaudio, "AAudioStream_read");

   configure((const uint8_t *)"enabled=1 gain=2 preset=9 bypass_session_effects=0", strlen("enabled=1 gain=2 preset=9 bypass_session_effects=0"), fake_reply, NULL);
   printf("  config reply: %s\n", reply_buf);
   preset(NULL, 7);
   check(*last_preset == 9, "preset 7 becomes 9");
   direction(NULL, 1);
   session_id(NULL, 0); /* AAUDIO_SESSION_ID_ALLOCATE */
   Stream out = {0, 2, 1, 0, 48000, 0, -1, 1, 10, 192, 192};
   float buf[4] = {0.1f, 0.4f, -0.5f, 0.9f};
   setcb(NULL, app_cb, NULL);
   void *opened = NULL;
   check(open_stream(NULL, &opened) == 0 && opened != NULL, "open-stream hook observes stream creation");
   Stream *in = (Stream *)opened;
   check(in->session_id == 42, "session-effect bypass off preserves the allocated input session");
   DataCallback tramp = *(DataCallback *)dlsym(aaudio, "fake_cb");
   void *wrapped = *(void **)dlsym(aaudio, "fake_cb_user");
   check(tramp != NULL && tramp != app_cb && wrapped != NULL, "callback is wrapped");
   tramp(in, wrapped, buf, 4);
   status(NULL, 0, fake_reply, NULL);
   check(strstr(reply_buf, "peak_before_milli=900") != NULL && strstr(reply_buf, "peak_after_milli=998") != NULL, "status measures gain-stage peak change");
   check(strstr(reply_buf, "peak_before_micro=900000") != NULL && strstr(reply_buf, "peak_after_micro=998022") != NULL, "status preserves sub-milli peak detail");
   check(strstr(reply_buf, "max_levels=since_load") != NULL && strstr(reply_buf, "peak_before_micro=900000") != NULL, "status tracks maximum levels across callback buffers");
   check(strstr(reply_buf, "config: enabled=1 gain=2 preset=9 bypass_session_effects=0") != NULL, "status reports the native library's active gain configuration");
   check(near(buf[0], 0.1f) && near(buf[1], 0.4f), "AAudio source callback buffer remains unchanged; modified copy is forwarded");
   check(near(seen[0], 0.2f) && near(seen[1], 0.7848f) && near(seen[2], -0.9046f) && near(seen[3], 0.9980f), "float input boosted with soft limit");
   float quiet[4] = {0.1f, 0.4f, -0.5f, 0.9f};
   tramp(&out, wrapped, quiet, 4);
   check(near(seen[1], 0.4f) && near(seen[3], 0.9f), "output stream untouched");

   int16_t s16[2] = {8000, -8000};
   in->format = 1;
   setcb(NULL, (DataCallback)app_cb16, NULL);
   tramp = *(DataCallback *)dlsym(aaudio, "fake_cb");
   wrapped = *(void **)dlsym(aaudio, "fake_cb_user");
   tramp(in, wrapped, s16, 2);
   check(abs(seen16[0] - 15985) < 40 && abs(seen16[1] + 15985) < 40, "int16 input boosted");

   float rbuf[3];
   *read_value = 0.25f;
   in->format = 2;
   int32_t n = rd(in, rbuf, 3, 0);
   check(n == 3 && near(rbuf[0], 0.5f) && near(rbuf[2], 0.5f), "blocking read boosted");

   configure((const uint8_t *)"gain=-1", 7, fake_reply, NULL);
   check(strstr(reply_buf, "gain=2 ") != NULL, "negative gain ignored");
   configure((const uint8_t *)"gain=abc", 8, fake_reply, NULL);
   check(strstr(reply_buf, "gain=2 ") != NULL, "non-numeric gain ignored");
   configure((const uint8_t *)"gain=100", 8, fake_reply, NULL);
   check(strstr(reply_buf, "gain=2 ") != NULL, "gain above 64 ignored");
   configure((const uint8_t *)"gain=1", 6, fake_reply, NULL);
   float same[2] = {0.3f, -0.3f};
   tramp = *(DataCallback *)dlsym(aaudio, "fake_cb");
   in->format = 2;
   setcb(NULL, app_cb, NULL);
   tramp = *(DataCallback *)dlsym(aaudio, "fake_cb");
   wrapped = *(void **)dlsym(aaudio, "fake_cb_user");
   tramp(in, wrapped, same, 2);
   check(near(seen[0], 0.3f), "gain 1 leaves samples alone");

   configure((const uint8_t *)"enabled=0 gain=4", 16, fake_reply, NULL);
   preset(NULL, 7);
   check(*last_preset == 7, "disabled: preset passes through");
   tramp(in, wrapped, same, 2);
   check(near(seen[0], 0.3f), "disabled: no boost");

   status(NULL, 0, fake_reply, NULL);
   printf("  status: %s\n", reply_buf);
   check(strstr(reply_buf, "hooks: preset=1 direction=1 session_id=1 builder_delete=1 open=1 close=1 callback=1 read=1") != NULL, "status shows all hooks");
   check(strstr(reply_buf, "actual_input_preset=9") != NULL, "status reports the opened input stream preset");
   check(strstr(reply_buf, "stream: sample_rate=48000 device_id=5 session_id=42 sharing_mode=1 performance_mode=12 frames_per_burst=192 frames_per_callback=192") != NULL,
         "status reports actual AAudio stream metadata");
   check(strstr(reply_buf, "unprocessed_supported=unknown") != NULL,
         "host test safely reports Android-only framework properties as unavailable");
   check(strstr(reply_buf, "AAudio input buffers=5") != NULL, "status detects input activity even when boost is off");
   check(strstr(reply_buf, "boosted=3") != NULL, "status counts buffers that were actually boosted");
   check(strstr(reply_buf, "changed_buffers=3") != NULL, "status counts buffers containing changed samples");
   check(strstr(reply_buf, "processed_samples=13") != NULL, "status counts all processed samples");
   check(strstr(reply_buf, "nonzero_samples=13") != NULL, "status counts non-zero source samples");
   check(strstr(reply_buf, "callback_copy_bypassed=0") != NULL, "callback input was copied before modification");
   check(strstr(reply_buf, "peak_before_milli=") != NULL && strstr(reply_buf, "rms_after_milli=") != NULL, "status reports input/output sample levels");

   configure((const uint8_t *)"enabled=1 gain=16 preset=9", strlen("enabled=1 gain=16 preset=9"), fake_reply, NULL);
   float small16[2] = {0.001f, -0.001f};
   setcb(NULL, app_cb, NULL);
   tramp = *(DataCallback *)dlsym(aaudio, "fake_cb");
   wrapped = *(void **)dlsym(aaudio, "fake_cb_user");
   tramp(in, wrapped, small16, 2);
   check(near(seen[0], 0.016f) && near(seen[1], -0.016f), "16x gain reaches the app callback");
   status(NULL, 0, fake_reply, NULL);
   check(strstr(reply_buf, "config: enabled=1 gain=16 preset=9") != NULL, "status confirms 16x is active in native code");

   configure((const uint8_t *)"enabled=1 gain=64 preset=9", strlen("enabled=1 gain=64 preset=9"), fake_reply, NULL);
   float small64[2] = {0.001f, -0.001f};
   tramp = *(DataCallback *)dlsym(aaudio, "fake_cb");
   wrapped = *(void **)dlsym(aaudio, "fake_cb_user");
   tramp(in, wrapped, small64, 2);
   check(near(seen[0], 0.064f) && near(seen[1], -0.064f), "64x gain reaches the app callback");
   status(NULL, 0, fake_reply, NULL);
   check(strstr(reply_buf, "config: enabled=1 gain=64 preset=9 bypass_session_effects=0") != NULL, "status confirms 64x is active in native code");

   configure((const uint8_t *)"enabled=1 gain=8 preset=9 bypass_session_effects=1",
             strlen("enabled=1 gain=8 preset=9 bypass_session_effects=1"), fake_reply, NULL);
   direction(NULL, 1);
   session_id(NULL, 0);
   void *opened_bypassed = NULL;
   check(open_stream(NULL, &opened_bypassed) == 0 && ((Stream *)opened_bypassed)->session_id == -1,
         "bypass mode forces AAUDIO_SESSION_ID_NONE for input streams");
   status(NULL, 0, fake_reply, NULL);
   check(strstr(reply_buf, "config: enabled=1 gain=8 preset=9 bypass_session_effects=1") != NULL,
         "status confirms session-effect bypass setting");
   check(strstr(reply_buf, "session_control: bypass=1 direction=1 requested=0 applied=-1 actual=-1 forced=1") != NULL,
         "status verifies requested, applied and actual session IDs");

   /* Phoenix may call setSessionId before setDirection; open must still reapply NONE. */
   int reverse_order_builder = 1;
   session_id(&reverse_order_builder, 0);
   direction(&reverse_order_builder, 1);
   void *opened_reverse_order = NULL;
   check(open_stream(&reverse_order_builder, &opened_reverse_order) == 0 &&
         ((Stream *)opened_reverse_order)->direction == 1 && ((Stream *)opened_reverse_order)->session_id == -1,
         "bypass forces NONE even when session ID was requested before input direction");
   builder_delete(&reverse_order_builder);

   /* The bypass must not strip session IDs from output builders. */
   direction(NULL, 0);
   session_id(NULL, 0);
   void *opened_output = NULL;
   check(open_stream(NULL, &opened_output) == 0 && ((Stream *)opened_output)->direction == 0 &&
         ((Stream *)opened_output)->session_id == 42,
         "bypass mode leaves output-stream session IDs unchanged");
   builder_delete(NULL);
   int32_t *deleted_count = dlsym(aaudio, "fake_builder_delete_count");
   check(deleted_count && *deleted_count == 2, "builder-delete hook forwards and cleans up state");

   check(close_stream(opened) == 0, "close hook releases the stream context for reuse");
   unload();
   configure(NULL, 0, fake_reply, NULL);
   check(strstr(reply_buf, "enabled=0") != NULL, "unload turns it off");
   printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
   return failures != 0;
}
