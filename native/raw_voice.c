/*
 * raw-voice native library for Sunbird.
 *
 * This implementation hooks the public Android AAudio C API only. It can change
 * the preset used by new AAudio input streams and boost samples delivered through
 * AAudio callbacks / blocking reads. It does NOT hook Java AudioRecord or
 * MediaRecorder; the status counters make it possible to tell when the active
 * recording path is not AAudio.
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

/* The prefix through `unhook` matches Api in Sunbird's native ABI v1. */
typedef struct {
   uint32_t version;
   size_t context;
   void (*log)(size_t context, uint32_t level, const uint8_t *text, size_t len);
   int32_t (*hook)(size_t context, void *target, void *detour, void **original);
   int32_t (*unhook)(size_t context, void *target);
} SunbirdApi;

typedef void (*Reply)(void *slot, const uint8_t *bytes, size_t len);

enum { LOG_ERROR = 0, LOG_WARN = 1, LOG_INFO = 2 };
enum { AAUDIO_DIRECTION_INPUT = 1 };
enum { FORMAT_I16 = 1, FORMAT_FLOAT = 2, FORMAT_I32 = 4 };
enum { PATH_NONE = 0, PATH_CALLBACK = 1, PATH_READ = 2 };

typedef int32_t (*DataCallback)(void *stream, void *user, void *audio, int32_t frames);

typedef struct {
   DataCallback callback;
   void *user;
} Wrapped;

static SunbirdApi api;
static atomic_bool have_api;
static void *aaudio_handle;

static atomic_bool enabled = 1;
static _Atomic float gain = 2.0f;
static atomic_int preset = 9; /* AAUDIO_INPUT_PRESET_UNPROCESSED */

static atomic_ullong preset_calls;
static atomic_ullong callback_calls;
static atomic_ullong read_calls;
static atomic_ullong input_buffers;
static atomic_ullong boosted_buffers;
static atomic_ullong wrapped_callbacks;
static atomic_int last_format;
static atomic_int last_channels;
static atomic_int last_path;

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
   if ((size_t)n >= sizeof text) n = (int)sizeof text - 1;
   if (atomic_load(&have_api) && api.log) {
      api.log(api.context, level, (const uint8_t *)text, (size_t)n);
   }
}

/* Below the knee samples are linear; louder samples bend smoothly toward full scale. */
#define KNEE 0.6f
static float shape(float x) {
   float a = fabsf(x);
   if (a <= KNEE) return x;
   float y = KNEE + (1.0f - KNEE) * tanhf((a - KNEE) / (1.0f - KNEE));
   return x < 0.0f ? -y : y;
}

static void boost(void *stream, void *data, int32_t frames, int path) {
   if (frames <= 0 || data == NULL || !get_direction || !get_format || !get_channels) return;
   if (get_direction(stream) != AAUDIO_DIRECTION_INPUT) return;

   atomic_fetch_add(&input_buffers, 1);
   atomic_store(&last_path, path);

   /* Track active AAudio input even when boosting is switched off or set to 1x. */
   if (!atomic_load(&enabled)) return;
   float g = atomic_load(&gain);
   if (g == 1.0f) return;

   int32_t format = get_format(stream);
   int32_t channels = get_channels(stream);
   if (channels < 1 || channels > 32) return;

   size_t count = (size_t)frames * (size_t)channels;
   if (format == FORMAT_FLOAT) {
      float *s = data;
      for (size_t i = 0; i < count; i++) s[i] = shape(s[i] * g);
   } else if (format == FORMAT_I16) {
      int16_t *s = data;
      for (size_t i = 0; i < count; i++) {
         float sample = ((float)s[i] / 32768.0f) * g;
         s[i] = (int16_t)lrintf(shape(sample) * 32767.0f);
      }
   } else if (format == FORMAT_I32) {
      int32_t *s = data;
      for (size_t i = 0; i < count; i++) {
         float sample = (float)((double)s[i] / 2147483648.0) * g;
         s[i] = (int32_t)lrint(shape(sample) * 2147483647.0);
      }
   } else {
      return;
   }

   atomic_fetch_add(&boosted_buffers, 1);
   atomic_store(&last_format, format);
   atomic_store(&last_channels, channels);
}

/* NDK signature: void AAudioStreamBuilder_setInputPreset(builder, preset). */
static void detour_preset(void *builder, int32_t wanted) {
   void (*orig)(void *, int32_t) = (void (*)(void *, int32_t))orig_preset;
   atomic_fetch_add(&preset_calls, 1);
   int32_t use = atomic_load(&enabled) ? atomic_load(&preset) : wanted;
   if (use != wanted) say(LOG_INFO, "input preset %d -> %d", wanted, use);
   orig(builder, use);
}

/* The callback AAudio runs for each buffer, in place of the app's own. */
static int32_t data_trampoline(void *stream, void *user, void *audio, int32_t frames) {
   Wrapped *w = user;
   atomic_fetch_add(&callback_calls, 1);
   boost(stream, audio, frames, PATH_CALLBACK);
   return w->callback(stream, w->user, audio, frames);
}

/* void AAudioStreamBuilder_setDataCallback(builder, callback, userData). */
static void detour_callback(void *builder, DataCallback callback, void *user) {
   void (*orig)(void *, DataCallback, void *) = (void (*)(void *, DataCallback, void *))orig_callback;
   if (callback == NULL) {
      orig(builder, NULL, user);
      return;
   }

   Wrapped *w = malloc(sizeof *w);
   if (w == NULL) {
      say(LOG_WARN, "could not allocate callback wrapper; leaving callback unchanged");
      orig(builder, callback, user);
      return;
   }
   w->callback = callback;
   w->user = user;
   atomic_fetch_add(&wrapped_callbacks, 1);
   orig(builder, data_trampoline, w);
}

/* aaudio_result_t AAudioStream_read(stream, buffer, numFrames, timeoutNanos). */
static int32_t detour_read(void *stream, void *buffer, int32_t frames, int64_t timeout) {
   int32_t (*orig)(void *, void *, int32_t, int64_t) =
      (int32_t (*)(void *, void *, int32_t, int64_t))orig_read;
   int32_t got = orig(stream, buffer, frames, timeout);
   if (got > 0) {
      atomic_fetch_add(&read_calls, 1);
      boost(stream, buffer, got, PATH_READ);
   }
   return got;
}

static int install(void *lib, const char *name, void *detour, void **original, atomic_bool *flag) {
   dlerror();
   void *target = dlsym(lib, name);
   const char *error = dlerror();
   if (target == NULL || error != NULL) {
      say(LOG_WARN, "%s not found in libaaudio.so%s%s", name, error ? ": " : "", error ? error : "");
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
   if (given == NULL || given->version != 1 || given->hook == NULL) return 1;

   api = *given;
   atomic_store(&have_api, 1);
   atomic_store(&hooked_preset, 0);
   atomic_store(&hooked_callback, 0);
   atomic_store(&hooked_read, 0);

   if (aaudio_handle == NULL) {
      dlerror();
      aaudio_handle = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
   }
   if (aaudio_handle == NULL) {
      const char *error = dlerror();
      say(LOG_ERROR, "libaaudio.so did not load: %s", error ? error : "unknown error");
      return 2;
   }

   get_direction = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getDirection");
   get_format = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getFormat");
   get_channels = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getChannelCount");
   if (!get_direction || !get_format || !get_channels) {
      say(LOG_WARN, "AAudio stream query functions are missing; sample boosting is unavailable");
   }

   atomic_store(&enabled, 1);
   int ok = 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setInputPreset", (void *)detour_preset,
                 &orig_preset, &hooked_preset) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setDataCallback", (void *)detour_callback,
                 &orig_callback, &hooked_callback) == 0;
   ok += install(aaudio_handle, "AAudioStream_read", (void *)detour_read,
                 &orig_read, &hooked_read) == 0;
   say(LOG_INFO, "%d of 3 AAudio hooks installed", ok);
   return ok > 0 ? 0 : 3;
}

EXPORT void sunbird_native_unload(void) {
   /* Sunbird detaches our hooks after this callback; streams already in flight go quiet. */
   atomic_store(&enabled, 0);
}

/* Reads key=value pairs (enabled, gain, preset), separated by whitespace or commas. */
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
      const char *key = tok;
      const char *value = eq + 1;
      char *end = NULL;

      if (strcmp(key, "enabled") == 0) {
         if (strcmp(value, "0") == 0 || strcmp(value, "1") == 0) {
            atomic_store(&enabled, value[0] == '1');
         }
      } else if (strcmp(key, "gain") == 0) {
         float v = strtof(value, &end);
         if (end != value && *end == '\0' && isfinite(v) && v > 0.0f && v <= 64.0f) {
            atomic_store(&gain, v);
         }
      } else if (strcmp(key, "preset") == 0) {
         long v = strtol(value, &end, 10);
         if (end != value && *end == '\0' && v >= 1 && v <= 10) atomic_store(&preset, (int)v);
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

   char out[128];
   snprintf(out, sizeof out, "enabled=%d gain=%g preset=%d",
            atomic_load(&enabled) ? 1 : 0, (double)atomic_load(&gain), atomic_load(&preset));
   answer(reply, slot, out);
}

EXPORT void rawvoice_status(const uint8_t *arg, size_t len, Reply reply, void *slot) {
   (void)arg;
   (void)len;
   const char *last = "none";
   switch (atomic_load(&last_path)) {
      case PATH_CALLBACK: last = "callback"; break;
      case PATH_READ: last = "read"; break;
      default: break;
   }

   char out[384];
   snprintf(out, sizeof out,
            "hooks: preset=%d callback=%d read=%d | calls: preset=%llu callback=%llu read=%llu "
            "| AAudio input buffers=%llu | boosted=%llu | last=%s format=%d channels=%d",
            atomic_load(&hooked_preset) ? 1 : 0,
            atomic_load(&hooked_callback) ? 1 : 0,
            atomic_load(&hooked_read) ? 1 : 0,
            atomic_load(&preset_calls),
            atomic_load(&callback_calls),
            atomic_load(&read_calls),
            atomic_load(&input_buffers),
            atomic_load(&boosted_buffers),
            last,
            atomic_load(&last_format),
            atomic_load(&last_channels));
   answer(reply, slot, out);
}
