/*
 * raw-voice native library for Sunbird.
 *
 * Asks Android for unprocessed microphone audio in Discord (AAudio input preset), and
 * optionally boosts the captured samples. Controlled from the JS plugin through
 * phoenix.native.call -> rawvoice_configure / rawvoice_status.
 *
 * Built for aarch64-linux-android as libraw_voice_native.so, and for the host as a test.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

/* The start of `Api` in sunbird crates/runtime/src/native.rs (version 1). Only the fields
 * up to `unhook` are used, so only those are declared. */
typedef struct {
   uint32_t version;
   size_t context;
   void (*log)(size_t context, uint32_t level, const uint8_t *text, size_t len);
   int32_t (*hook)(size_t context, void *target, void *detour, void **original);
   int32_t (*unhook)(size_t context, void *target);
} SunbirdApi;

typedef void (*Reply)(void *slot, const uint8_t *bytes, size_t len);

enum { LOG_ERROR = 0, LOG_WARN = 1, LOG_INFO = 2 };

/* AAudio constants. */
enum { AAUDIO_DIRECTION_INPUT = 1 };
enum { FORMAT_I16 = 1, FORMAT_FLOAT = 2, FORMAT_I32 = 4 };

typedef int32_t (*DataCallback)(void *stream, void *user, void *audio, int32_t frames);

typedef struct {
   DataCallback callback;
   void *user;
} Wrapped;

static SunbirdApi api;
static atomic_bool have_api;

static atomic_bool enabled = 1;
static _Atomic float gain = 2.0f;
static atomic_int preset = 9; /* AAUDIO_INPUT_PRESET_UNPROCESSED */

static atomic_ullong boosted_buffers;
static atomic_ullong wrapped_callbacks;
static atomic_int last_format;
static atomic_int last_channels;
static const char *last_path = "none";

static void *orig_preset;
static void *orig_callback;
static void *orig_read;

static int32_t (*get_direction)(void *);
static int32_t (*get_format)(void *);
static int32_t (*get_channels)(void *);

static atomic_bool hooked_preset, hooked_callback, hooked_read;

static void say(uint32_t level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(uint32_t level, const char *fmt, ...) {
   char text[256];
   va_list args;
   va_start(args, fmt);
   int n = vsnprintf(text, sizeof text, fmt, args);
   va_end(args);
   if (n < 0) return;
   if ((size_t)n >= sizeof text) n = sizeof text - 1;
   if (atomic_load(&have_api) && api.log) api.log(api.context, level, (const uint8_t *)text, (size_t)n);
}

/* Samples below the knee pass untouched; above it they bend toward full scale and never reach it. */
#define KNEE 0.6f
static float shape(float x) {
   float a = fabsf(x);
   if (a <= KNEE) return x;
   float y = KNEE + (1.0f - KNEE) * tanhf((a - KNEE) / (1.0f - KNEE));
   return x < 0 ? -y : y;
}

static void boost(void *stream, void *data, int32_t frames, const char *path) {
   if (!atomic_load(&enabled) || frames <= 0 || data == NULL) return;
   float g = atomic_load(&gain);
   if (g == 1.0f) return;
   if (!get_direction || !get_format || !get_channels) return;
   if (get_direction(stream) != AAUDIO_DIRECTION_INPUT) return;
   int32_t format = get_format(stream);
   int32_t channels = get_channels(stream);
   if (channels < 1) channels = 1;
   size_t count = (size_t)frames * (size_t)channels;
   if (format == FORMAT_FLOAT) {
      float *s = data;
      for (size_t i = 0; i < count; i++) s[i] = shape(s[i] * g);
   } else if (format == FORMAT_I16) {
      int16_t *s = data;
      for (size_t i = 0; i < count; i++) s[i] = (int16_t)lrintf(shape(((float)s[i] / 32768.0f) * g) * 32767.0f);
   } else if (format == FORMAT_I32) {
      int32_t *s = data;
      for (size_t i = 0; i < count; i++) s[i] = (int32_t)lrint(shape((float)((double)s[i] / 2147483648.0) * g) * 2147483647.0);
   } else {
      return;
   }
   atomic_fetch_add(&boosted_buffers, 1);
   atomic_store(&last_format, format);
   atomic_store(&last_channels, channels);
   last_path = path;
}

/* AAudioStreamBuilder_setInputPreset(builder, preset) */
static int32_t detour_preset(void *builder, int32_t wanted) {
   int32_t (*orig)(void *, int32_t) = (int32_t (*)(void *, int32_t))orig_preset;
   int32_t use = atomic_load(&enabled) ? atomic_load(&preset) : wanted;
   if (use != wanted) say(LOG_INFO, "input preset %d -> %d", wanted, use);
   return orig(builder, use);
}

/* The callback AAudio runs for each buffer, in place of the app's own. */
static int32_t data_trampoline(void *stream, void *user, void *audio, int32_t frames) {
   Wrapped *w = user;
   boost(stream, audio, frames, "callback");
   return w->callback(stream, w->user, audio, frames);
}

/* AAudioStreamBuilder_setDataCallback(builder, callback, userData) */
static void detour_callback(void *builder, DataCallback callback, void *user) {
   void (*orig)(void *, DataCallback, void *) = (void (*)(void *, DataCallback, void *))orig_callback;
   if (callback == NULL) {
      orig(builder, NULL, user);
      return;
   }
   Wrapped *w = malloc(sizeof *w);
   if (w == NULL) {
      orig(builder, callback, user);
      return;
   }
   w->callback = callback;
   w->user = user;
   atomic_fetch_add(&wrapped_callbacks, 1);
   orig(builder, data_trampoline, w);
}

/* AAudioStream_read(stream, buffer, numFrames, timeoutNanos) */
static int32_t detour_read(void *stream, void *buffer, int32_t frames, int64_t timeout) {
   int32_t (*orig)(void *, void *, int32_t, int64_t) = (int32_t (*)(void *, void *, int32_t, int64_t))orig_read;
   int32_t got = orig(stream, buffer, frames, timeout);
   if (got > 0) boost(stream, buffer, got, "read");
   return got;
}

static int install(void *lib, const char *name, void *detour, void **original, atomic_bool *flag) {
   void *target = dlsym(lib, name);
   if (target == NULL) {
      say(LOG_WARN, "%s not found, skipped", name);
      return -1;
   }
   int32_t rc = api.hook(api.context, target, detour, original);
   if (rc != 0) {
      say(LOG_ERROR, "hooking %s failed (%d)", name, rc);
      return -1;
   }
   atomic_store(flag, 1);
   return 0;
}

EXPORT int32_t sunbird_native_init(const SunbirdApi *given) {
   if (given == NULL || given->version != 1) return 1;
   api = *given;
   atomic_store(&have_api, 1);

   void *lib = dlopen("libaaudio.so", RTLD_NOW);
   if (lib == NULL) {
      say(LOG_ERROR, "libaaudio.so did not load: %s", dlerror());
      return 2;
   }
   get_direction = (int32_t (*)(void *))dlsym(lib, "AAudioStream_getDirection");
   get_format = (int32_t (*)(void *))dlsym(lib, "AAudioStream_getFormat");
   get_channels = (int32_t (*)(void *))dlsym(lib, "AAudioStream_getChannelCount");
   if (!get_direction || !get_format || !get_channels) say(LOG_WARN, "stream queries missing, volume boost unavailable");

   atomic_store(&enabled, 1);
   int ok = 0;
   ok += install(lib, "AAudioStreamBuilder_setInputPreset", (void *)detour_preset, &orig_preset, &hooked_preset) == 0;
   ok += install(lib, "AAudioStreamBuilder_setDataCallback", (void *)detour_callback, &orig_callback, &hooked_callback) == 0;
   ok += install(lib, "AAudioStream_read", (void *)detour_read, &orig_read, &hooked_read) == 0;
   say(LOG_INFO, "%d of 3 hooks installed", ok);
   return ok > 0 ? 0 : 3;
}

EXPORT void sunbird_native_unload(void) {
   /* Hooks come off by themselves. Streams already running keep a wrapper, so go quiet. */
   atomic_store(&enabled, 0);
}

/* Reads "key=value" pairs (enabled, gain, preset) separated by spaces, commas or newlines. */
static void parse(const char *text) {
   char copy[128];
   size_t n = strlen(text);
   if (n >= sizeof copy) n = sizeof copy - 1;
   memcpy(copy, text, n);
   copy[n] = 0;
   char *save = NULL;
   for (char *tok = strtok_r(copy, " ,;\n\t", &save); tok; tok = strtok_r(NULL, " ,;\n\t", &save)) {
      char *eq = strchr(tok, '=');
      if (!eq) continue;
      *eq = 0;
      const char *key = tok, *value = eq + 1;
      char *end = NULL;
      if (strcmp(key, "enabled") == 0) {
         atomic_store(&enabled, atoi(value) != 0);
      } else if (strcmp(key, "gain") == 0) {
         float v = strtof(value, &end);
         if (end != value && isfinite(v) && v > 0.0f && v <= 64.0f) atomic_store(&gain, v);
      } else if (strcmp(key, "preset") == 0) {
         long v = strtol(value, &end, 10);
         if (end != value && v >= 1 && v <= 10) atomic_store(&preset, (int)v);
      }
   }
}

static void answer(Reply reply, void *slot, const char *text) {
   if (reply) reply(slot, (const uint8_t *)text, strlen(text));
}

EXPORT void rawvoice_configure(const uint8_t *arg, size_t len, Reply reply, void *slot) {
   char text[128];
   size_t n = len < sizeof text - 1 ? len : sizeof text - 1;
   if (arg && n) memcpy(text, arg, n);
   text[n] = 0;
   parse(text);
   char out[96];
   snprintf(out, sizeof out, "enabled=%d gain=%g preset=%d", atomic_load(&enabled) ? 1 : 0, (double)atomic_load(&gain), atomic_load(&preset));
   answer(reply, slot, out);
}

EXPORT void rawvoice_status(const uint8_t *arg, size_t len, Reply reply, void *slot) {
   (void)arg;
   (void)len;
   char out[256];
   snprintf(out, sizeof out,
            "hooks: preset=%d callback=%d read=%d | wrapped callbacks=%llu | boosted buffers=%llu (last: %s, format=%d, channels=%d)",
            atomic_load(&hooked_preset) ? 1 : 0, atomic_load(&hooked_callback) ? 1 : 0, atomic_load(&hooked_read) ? 1 : 0,
            atomic_load(&wrapped_callbacks), atomic_load(&boosted_buffers), last_path, atomic_load(&last_format),
            atomic_load(&last_channels));
   answer(reply, slot, out);
}
