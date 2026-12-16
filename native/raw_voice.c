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
   void *builder;
} Wrapped;

typedef struct {
   atomic_bool ready;
   void *stream;
   void *scratch;
   size_t scratch_bytes;
} StreamContext;

#define MAX_TRACKED_WRAPPERS 256
#define MAX_TRACKED_STREAMS 64
#define MAX_CALLBACK_COPY_BYTES (1024u * 1024u)

static SunbirdApi api;
static atomic_bool have_api;
static void *aaudio_handle;

static atomic_bool enabled = 1;
static _Atomic float gain = 2.0f;
static atomic_int preset = 9; /* AAUDIO_INPUT_PRESET_UNPROCESSED */

static atomic_ullong preset_calls;
static atomic_ullong open_calls;
static atomic_ullong close_calls;
static atomic_ullong input_streams;
static atomic_ullong callback_calls;
static atomic_ullong read_calls;
static atomic_ullong input_buffers;
static atomic_ullong boosted_buffers;
static atomic_ullong changed_buffers;
static atomic_ullong changed_samples;
static atomic_ullong callback_copy_bypassed;
static atomic_ullong wrapped_callbacks;
static atomic_int last_requested_preset;
static atomic_int last_actual_preset = -1;
static atomic_int last_peak_before_milli;
static atomic_int last_peak_after_milli;
static atomic_int last_rms_before_milli;
static atomic_int last_rms_after_milli;
/* Micro-scale values retain useful detail for quiet microphone signals. */
static atomic_int last_peak_before_micro;
static atomic_int last_peak_after_micro;
static atomic_int last_rms_before_micro;
static atomic_int last_rms_after_micro;
/* Loudest single buffer observed since native initialization. */
static atomic_int max_peak_before_micro;
static atomic_int max_peak_after_micro;
static atomic_int max_rms_before_micro;
static atomic_int max_rms_after_micro;
static atomic_ullong processed_samples;
static atomic_ullong nonzero_samples;
static atomic_int last_format;
static atomic_int last_channels;
static atomic_int last_path;

static void *orig_preset;
static void *orig_open;
static void *orig_close;
static void *orig_callback;
static void *orig_read;

static int32_t (*get_direction)(void *);
static int32_t (*get_format)(void *);
static int32_t (*get_channels)(void *);
static int32_t (*get_input_preset)(void *);
static int32_t (*get_buffer_capacity)(void *);

static atomic_bool hooked_preset, hooked_open, hooked_close, hooked_callback, hooked_read;
static _Atomic(Wrapped *) wrapper_list[MAX_TRACKED_WRAPPERS];
static atomic_uint wrapper_count;
static StreamContext stream_contexts[MAX_TRACKED_STREAMS];
static atomic_uint stream_context_count;
static atomic_flag stream_context_lock = ATOMIC_FLAG_INIT;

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

static void update_atomic_max(atomic_int *target, int value) {
   int current = atomic_load(target);
   while (value > current &&
          !atomic_compare_exchange_weak(target, &current, value)) { }
}

static void boost(void *stream, void *data, int32_t frames, int path) {
   if (frames <= 0 || data == NULL || !get_direction || !get_format || !get_channels) return;
   if (get_direction(stream) != AAUDIO_DIRECTION_INPUT) return;

   atomic_fetch_add(&input_buffers, 1);
   atomic_store(&last_path, path);

   int32_t format = get_format(stream);
   int32_t channels = get_channels(stream);
   if (channels < 1 || channels > 32) return;
   atomic_store(&last_format, format);
   atomic_store(&last_channels, channels);

   size_t count = (size_t)frames * (size_t)channels;
   int apply_gain = atomic_load(&enabled);
   float g = apply_gain ? atomic_load(&gain) : 1.0f;
   if (g < 0.0001f) g = 1.0f;

   double sum_sq_before = 0.0;
   double sum_sq_after = 0.0;
   float peak_before = 0.0f;
   float peak_after = 0.0f;
   uint64_t changed = 0;
   uint64_t nonzero = 0;

   if (format == FORMAT_FLOAT) {
      float *samples = data;
      for (size_t i = 0; i < count; i++) {
         float before = samples[i];
         float after = apply_gain && g != 1.0f ? shape(before * g) : before;
         float abs_before = fabsf(before);
         float abs_after = fabsf(after);
         if (before != 0.0f) nonzero++;
         if (abs_before > peak_before) peak_before = abs_before;
         if (abs_after > peak_after) peak_after = abs_after;
         sum_sq_before += (double)before * before;
         sum_sq_after += (double)after * after;
         if (after != before) changed++;
         samples[i] = after;
      }
   } else if (format == FORMAT_I16) {
      int16_t *samples = data;
      for (size_t i = 0; i < count; i++) {
         int16_t original = samples[i];
         float before = (float)original / 32768.0f;
         int16_t result = original;
         if (apply_gain && g != 1.0f) {
            float scaled = shape(before * g) * 32767.0f;
            result = (int16_t)lrintf(scaled);
         }
         float after = (float)result / 32768.0f;
         float abs_before = fabsf(before);
         float abs_after = fabsf(after);
         if (original != 0) nonzero++;
         if (abs_before > peak_before) peak_before = abs_before;
         if (abs_after > peak_after) peak_after = abs_after;
         sum_sq_before += (double)before * before;
         sum_sq_after += (double)after * after;
         if (result != original) changed++;
         samples[i] = result;
      }
   } else if (format == FORMAT_I32) {
      int32_t *samples = data;
      for (size_t i = 0; i < count; i++) {
         int32_t original = samples[i];
         float before = (float)((double)original / 2147483648.0);
         int32_t result = original;
         if (apply_gain && g != 1.0f) {
            double scaled = (double)shape(before * g) * 2147483647.0;
            result = (int32_t)llrint(scaled);
         }
         float after = (float)((double)result / 2147483648.0);
         float abs_before = fabsf(before);
         float abs_after = fabsf(after);
         if (original != 0) nonzero++;
         if (abs_before > peak_before) peak_before = abs_before;
         if (abs_after > peak_after) peak_after = abs_after;
         sum_sq_before += (double)before * before;
         sum_sq_after += (double)after * after;
         if (result != original) changed++;
         samples[i] = result;
      }
   } else {
      return;
   }

   float rms_before = count ? sqrtf((float)(sum_sq_before / (double)count)) : 0.0f;
   float rms_after = count ? sqrtf((float)(sum_sq_after / (double)count)) : 0.0f;
   int peak_before_micro = (int)lrintf(peak_before * 1000000.0f);
   int peak_after_micro = (int)lrintf(peak_after * 1000000.0f);
   int rms_before_micro = (int)lrintf(rms_before * 1000000.0f);
   int rms_after_micro = (int)lrintf(rms_after * 1000000.0f);
   atomic_store(&last_peak_before_milli, (int)lrintf(peak_before * 1000.0f));
   atomic_store(&last_peak_after_milli, (int)lrintf(peak_after * 1000.0f));
   atomic_store(&last_rms_before_milli, (int)lrintf(rms_before * 1000.0f));
   atomic_store(&last_rms_after_milli, (int)lrintf(rms_after * 1000.0f));
   atomic_store(&last_peak_before_micro, peak_before_micro);
   atomic_store(&last_peak_after_micro, peak_after_micro);
   atomic_store(&last_rms_before_micro, rms_before_micro);
   atomic_store(&last_rms_after_micro, rms_after_micro);
   update_atomic_max(&max_peak_before_micro, peak_before_micro);
   update_atomic_max(&max_peak_after_micro, peak_after_micro);
   update_atomic_max(&max_rms_before_micro, rms_before_micro);
   update_atomic_max(&max_rms_after_micro, rms_after_micro);
   atomic_fetch_add(&processed_samples, count);
   atomic_fetch_add(&nonzero_samples, nonzero);

   if (apply_gain && g != 1.0f) atomic_fetch_add(&boosted_buffers, 1);
   if (changed > 0) {
      atomic_fetch_add(&changed_buffers, 1);
      atomic_fetch_add(&changed_samples, changed);
   }
}

/* NDK signature: void AAudioStreamBuilder_setInputPreset(builder, preset). */
static void detour_preset(void *builder, int32_t wanted) {
   void (*orig)(void *, int32_t) = (void (*)(void *, int32_t))orig_preset;
   atomic_fetch_add(&preset_calls, 1);
   int32_t use = atomic_load(&enabled) ? atomic_load(&preset) : wanted;
   atomic_store(&last_requested_preset, use);
   if (use != wanted) say(LOG_INFO, "input preset %d -> %d", wanted, use);
   orig(builder, use);
}

static size_t bytes_per_sample(int32_t format) {
   switch (format) {
      case FORMAT_I16: return 2;
      case FORMAT_FLOAT: return 4;
      case 3: return 3; /* PCM I24 packed: copied safely, gain not currently implemented. */
      case FORMAT_I32: return 4;
      default: return 0;
   }
}

static Wrapped *find_wrapper_for_builder(void *builder) {
   unsigned count = atomic_load(&wrapper_count);
   if (count > MAX_TRACKED_WRAPPERS) count = MAX_TRACKED_WRAPPERS;
   while (count > 0) {
      Wrapped *w = atomic_load(&wrapper_list[--count]);
      if (w != NULL && w->builder == builder) return w;
   }
   return NULL;
}

static StreamContext *find_stream_context(void *stream) {
   unsigned count = atomic_load(&stream_context_count);
   if (count > MAX_TRACKED_STREAMS) count = MAX_TRACKED_STREAMS;
   for (unsigned i = 0; i < count; i++) {
      StreamContext *ctx = &stream_contexts[i];
      if (atomic_load_explicit(&ctx->ready, memory_order_acquire) && ctx->stream == stream) return ctx;
   }
   return NULL;
}

static void count_unmodified_callback_input(void *stream, int32_t frames) {
   (void)frames;
   atomic_fetch_add(&input_buffers, 1);
   atomic_fetch_add(&callback_copy_bypassed, 1);
   atomic_store(&last_path, PATH_CALLBACK);
   if (get_format) atomic_store(&last_format, get_format(stream));
   if (get_channels) atomic_store(&last_channels, get_channels(stream));
}

static void register_stream_context(void *stream, size_t copy_bytes) {
   while (atomic_flag_test_and_set_explicit(&stream_context_lock, memory_order_acquire)) { }
   for (unsigned i = 0; i < MAX_TRACKED_STREAMS; i++) {
      StreamContext *ctx = &stream_contexts[i];
      if (atomic_load_explicit(&ctx->ready, memory_order_relaxed)) continue;
      if (ctx->scratch_bytes < copy_bytes) {
         void *grown = realloc(ctx->scratch, copy_bytes);
         if (grown == NULL) break;
         ctx->scratch = grown;
         ctx->scratch_bytes = copy_bytes;
      }
      ctx->stream = stream;
      atomic_store_explicit(&ctx->ready, 1, memory_order_release);
      unsigned count = atomic_load(&stream_context_count);
      if (count < i + 1) atomic_store(&stream_context_count, i + 1);
      break;
   }
   atomic_flag_clear_explicit(&stream_context_lock, memory_order_release);
}

/* Capture the configuration actually reported by each opened AAudio input stream. */
static int32_t detour_open_stream(void *builder, void **stream_out) {
   int32_t (*orig)(void *, void **) = (int32_t (*)(void *, void **))orig_open;
   int32_t result = orig(builder, stream_out);
   atomic_fetch_add(&open_calls, 1);
   if (result == 0 && stream_out != NULL && *stream_out != NULL && get_direction &&
       get_direction(*stream_out) == AAUDIO_DIRECTION_INPUT) {
      atomic_fetch_add(&input_streams, 1);
      int32_t actual = get_input_preset ? get_input_preset(*stream_out) : -1;
      atomic_store(&last_actual_preset, actual);

      Wrapped *w = find_wrapper_for_builder(builder);
      if (w != NULL && get_format && get_channels) {
         int32_t format = get_format(*stream_out);
         int32_t channels = get_channels(*stream_out);
         size_t sample_bytes = bytes_per_sample(format);
         int32_t capacity_frames = get_buffer_capacity ? get_buffer_capacity(*stream_out) : 0;
         size_t copy_bytes = MAX_CALLBACK_COPY_BYTES;
         if (capacity_frames > 0 && channels > 0 && channels <= 32 && sample_bytes > 0) {
            size_t needed = (size_t)capacity_frames * (size_t)channels * sample_bytes;
            if (needed > 0 && needed <= MAX_CALLBACK_COPY_BYTES) copy_bytes = needed;
            else if (needed > MAX_CALLBACK_COPY_BYTES) copy_bytes = 0;
         }
         if (copy_bytes > 0) register_stream_context(*stream_out, copy_bytes);
      }
   }
   return result;
}

/* Recycle the per-stream scratch slot after AAudio has closed the stream. */
static int32_t detour_close_stream(void *stream) {
   int32_t (*orig)(void *) = (int32_t (*)(void *))orig_close;
   int32_t result = orig(stream);
   atomic_fetch_add(&close_calls, 1);
   if (result == 0) {
      while (atomic_flag_test_and_set_explicit(&stream_context_lock, memory_order_acquire)) { }
      for (unsigned i = 0; i < MAX_TRACKED_STREAMS; i++) {
         StreamContext *ctx = &stream_contexts[i];
         if (atomic_load_explicit(&ctx->ready, memory_order_relaxed) && ctx->stream == stream) {
            atomic_store_explicit(&ctx->ready, 0, memory_order_release);
            ctx->stream = NULL;
            break;
         }
      }
      atomic_flag_clear_explicit(&stream_context_lock, memory_order_release);
   }
   return result;
}

/* The callback AAudio runs for each buffer, in place of the app's own. */
static int32_t data_trampoline(void *stream, void *user, void *audio, int32_t frames) {
   Wrapped *w = user;
   atomic_fetch_add(&callback_calls, 1);
   if (get_direction && get_direction(stream) == AAUDIO_DIRECTION_INPUT) {
      StreamContext *ctx = find_stream_context(stream);
      int32_t format = get_format ? get_format(stream) : 0;
      int32_t channels = get_channels ? get_channels(stream) : 0;
      size_t sample_bytes = bytes_per_sample(format);
      size_t needed = (frames > 0 && channels > 0 && channels <= 32 && sample_bytes > 0)
         ? (size_t)frames * (size_t)channels * sample_bytes : 0;
      if (ctx && ctx->scratch && needed > 0 && needed <= ctx->scratch_bytes) {
         /* AAudio input callback buffers may be read-only: modify a preallocated copy. */
         memcpy(ctx->scratch, audio, needed);
         boost(stream, ctx->scratch, frames, PATH_CALLBACK);
         return w->callback(stream, w->user, ctx->scratch, frames);
      }
      count_unmodified_callback_input(stream, frames);
      return w->callback(stream, w->user, audio, frames);
   }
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
   w->builder = builder;
   unsigned wrapper_slot = atomic_fetch_add(&wrapper_count, 1);
   if (wrapper_slot < MAX_TRACKED_WRAPPERS) {
      atomic_store(&wrapper_list[wrapper_slot], w);
   }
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
   atomic_store(&hooked_open, 0);
   atomic_store(&hooked_close, 0);
   atomic_store(&hooked_callback, 0);
   atomic_store(&hooked_read, 0);
   atomic_store(&last_actual_preset, -1);
   atomic_store(&preset_calls, 0);
   atomic_store(&open_calls, 0);
   atomic_store(&close_calls, 0);
   atomic_store(&input_streams, 0);
   atomic_store(&callback_calls, 0);
   atomic_store(&read_calls, 0);
   atomic_store(&input_buffers, 0);
   atomic_store(&boosted_buffers, 0);
   atomic_store(&changed_buffers, 0);
   atomic_store(&changed_samples, 0);
   atomic_store(&processed_samples, 0);
   atomic_store(&nonzero_samples, 0);
   atomic_store(&callback_copy_bypassed, 0);
   atomic_store(&last_requested_preset, 9);
   atomic_store(&last_path, PATH_NONE);
   atomic_store(&last_format, 0);
   atomic_store(&last_channels, 0);
   atomic_store(&last_peak_before_milli, 0);
   atomic_store(&last_peak_after_milli, 0);
   atomic_store(&last_rms_before_milli, 0);
   atomic_store(&last_rms_after_milli, 0);
   atomic_store(&last_peak_before_micro, 0);
   atomic_store(&last_peak_after_micro, 0);
   atomic_store(&last_rms_before_micro, 0);
   atomic_store(&last_rms_after_micro, 0);
   atomic_store(&max_peak_before_micro, 0);
   atomic_store(&max_peak_after_micro, 0);
   atomic_store(&max_rms_before_micro, 0);
   atomic_store(&max_rms_after_micro, 0);
   atomic_store(&wrapper_count, 0);
   atomic_store(&stream_context_count, 0);
   atomic_store(&callback_copy_bypassed, 0);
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
   get_input_preset = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getInputPreset");
   get_buffer_capacity = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getBufferCapacityInFrames");
   if (!get_direction || !get_format || !get_channels) {
      say(LOG_WARN, "AAudio stream query functions are missing; sample boosting is unavailable");
   }

   atomic_store(&enabled, 1);
   int ok = 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setInputPreset", (void *)detour_preset,
                 &orig_preset, &hooked_preset) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_openStream", (void *)detour_open_stream,
                 &orig_open, &hooked_open) == 0;
   ok += install(aaudio_handle, "AAudioStream_close", (void *)detour_close_stream,
                 &orig_close, &hooked_close) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setDataCallback", (void *)detour_callback,
                 &orig_callback, &hooked_callback) == 0;
   ok += install(aaudio_handle, "AAudioStream_read", (void *)detour_read,
                 &orig_read, &hooked_read) == 0;
   say(LOG_INFO, "%d of 5 AAudio hooks installed", ok);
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

   char out[1600];
   snprintf(out, sizeof out,
            "hooks: preset=%d open=%d close=%d callback=%d read=%d | "
            "calls: preset=%llu open=%llu close=%llu callback=%llu read=%llu | "
            "config: enabled=%d gain=%g preset=%d | "
            "input_streams=%llu | AAudio input buffers=%llu | "
            "boosted=%llu | changed_buffers=%llu changed_samples=%llu processed_samples=%llu nonzero_samples=%llu callback_copy_bypassed=%llu | "
            "preset_applied=%d actual_input_preset=%d | "
            "last=%s format=%d channels=%d peak_before_milli=%d peak_after_milli=%d "
            "rms_before_milli=%d rms_after_milli=%d peak_before_micro=%d peak_after_micro=%d "
            "rms_before_micro=%d rms_after_micro=%d | "
            "max_levels=since_load peak_before_micro=%d peak_after_micro=%d rms_before_micro=%d rms_after_micro=%d",
            atomic_load(&hooked_preset) ? 1 : 0,
            atomic_load(&hooked_open) ? 1 : 0,
            atomic_load(&hooked_close) ? 1 : 0,
            atomic_load(&hooked_callback) ? 1 : 0,
            atomic_load(&hooked_read) ? 1 : 0,
            atomic_load(&preset_calls),
            atomic_load(&open_calls),
            atomic_load(&close_calls),
            atomic_load(&callback_calls),
            atomic_load(&read_calls),
            atomic_load(&enabled) ? 1 : 0,
            (double)atomic_load(&gain),
            atomic_load(&preset),
            atomic_load(&input_streams),
            atomic_load(&input_buffers),
            atomic_load(&boosted_buffers),
            atomic_load(&changed_buffers),
            atomic_load(&changed_samples),
            atomic_load(&processed_samples),
            atomic_load(&nonzero_samples),
            atomic_load(&callback_copy_bypassed),
            atomic_load(&last_requested_preset),
            atomic_load(&last_actual_preset),
            last,
            atomic_load(&last_format),
            atomic_load(&last_channels),
            atomic_load(&last_peak_before_milli),
            atomic_load(&last_peak_after_milli),
            atomic_load(&last_rms_before_milli),
            atomic_load(&last_rms_after_milli),
            atomic_load(&last_peak_before_micro),
            atomic_load(&last_peak_after_micro),
            atomic_load(&last_rms_before_micro),
            atomic_load(&last_rms_after_micro),
            atomic_load(&max_peak_before_micro),
            atomic_load(&max_peak_after_micro),
            atomic_load(&max_rms_before_micro),
            atomic_load(&max_rms_after_micro));
   answer(reply, slot, out);
}
