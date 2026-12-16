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
#ifdef __ANDROID__
#include <jni.h>
#endif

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
enum { AAUDIO_DIRECTION_OUTPUT = 0, AAUDIO_DIRECTION_INPUT = 1 };
enum { AAUDIO_SESSION_ID_ALLOCATE = 0, AAUDIO_SESSION_ID_NONE = -1 };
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
/* Opt-in: detach new AAudio input streams from session-based AudioEffect chains. */
static atomic_bool bypass_session_effects;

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
/* Actual AAudio input-stream configuration (-2 means unavailable/not queried). */
static atomic_int last_stream_sample_rate = -2;
static atomic_int last_stream_device_id = -2;
static atomic_int last_stream_session_id = -2;
static atomic_int last_stream_sharing_mode = -2;
static atomic_int last_stream_performance_mode = -2;
static atomic_int last_stream_frames_per_burst = -2;
static atomic_int last_stream_frames_per_callback = -2;
static atomic_int last_requested_session_id = -2;
static atomic_int last_applied_session_id = -2;
static atomic_int last_session_direction = -2;
static atomic_bool last_session_bypass_forced;
static atomic_ullong direction_calls;
static atomic_ullong session_id_calls;
static atomic_ullong builder_delete_calls;

#define MAX_TRACKED_BUILDERS 128
typedef struct {
   int used;
   void *builder;
   int direction;
   int requested_session_id;
   int applied_session_id;
} BuilderState;
static BuilderState builder_states[MAX_TRACKED_BUILDERS];
static atomic_flag builder_state_lock = ATOMIC_FLAG_INIT;

static void *orig_preset;
static void *orig_direction;
static void *orig_session_id;
static void *orig_builder_delete;
static void *orig_open;
static void *orig_close;
static void *orig_callback;
static void *orig_read;

static int32_t (*get_direction)(void *);
static int32_t (*get_format)(void *);
static int32_t (*get_channels)(void *);
static int32_t (*get_input_preset)(void *);
static int32_t (*get_buffer_capacity)(void *);
static int32_t (*get_sample_rate)(void *);
static int32_t (*get_device_id)(void *);
static int32_t (*get_session_id)(void *);
static int32_t (*get_sharing_mode)(void *);
static int32_t (*get_performance_mode)(void *);
static int32_t (*get_frames_per_burst)(void *);
static int32_t (*get_frames_per_callback)(void *);

static atomic_bool hooked_preset, hooked_direction, hooked_session_id, hooked_builder_delete, hooked_open, hooked_close, hooked_callback, hooked_read;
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

/* Builder metadata is tracked outside the audio callback to target input streams only. */
static void lock_builder_states(void) {
   while (atomic_flag_test_and_set_explicit(&builder_state_lock, memory_order_acquire)) { }
}
static void unlock_builder_states(void) {
   atomic_flag_clear_explicit(&builder_state_lock, memory_order_release);
}
static BuilderState *find_builder_state_locked(void *builder, int create) {
   BuilderState *empty = NULL;
   for (unsigned i = 0; i < MAX_TRACKED_BUILDERS; i++) {
      BuilderState *state = &builder_states[i];
      if (state->used && state->builder == builder) return state;
      if (!state->used && empty == NULL) empty = state;
   }
   if (!create || empty == NULL) return NULL;
   empty->used = 1;
   empty->builder = builder;
   empty->direction = -2;
   empty->requested_session_id = -2;
   empty->applied_session_id = -2;
   return empty;
}
static void update_builder_direction(void *builder, int direction) {
   lock_builder_states();
   BuilderState *state = find_builder_state_locked(builder, 1);
   if (state) state->direction = direction;
   unlock_builder_states();
}
static void update_builder_session(void *builder, int requested, int applied) {
   lock_builder_states();
   BuilderState *state = find_builder_state_locked(builder, 1);
   if (state) {
      state->requested_session_id = requested;
      state->applied_session_id = applied;
   }
   unlock_builder_states();
}
static int read_builder_state(void *builder, BuilderState *out) {
   int found = 0;
   lock_builder_states();
   BuilderState *state = find_builder_state_locked(builder, 0);
   if (state) { *out = *state; found = 1; }
   unlock_builder_states();
   return found;
}
static void clear_builder_state(void *builder) {
   lock_builder_states();
   BuilderState *state = find_builder_state_locked(builder, 0);
   if (state) memset(state, 0, sizeof *state);
   unlock_builder_states();
}

/* AAudio direction defaults to output; only explicitly input builders are altered. */
static void detour_direction(void *builder, int32_t direction) {
   void (*orig)(void *, int32_t) = (void (*)(void *, int32_t))orig_direction;
   atomic_fetch_add(&direction_calls, 1);
   update_builder_direction(builder, direction);
   orig(builder, direction);
}

/* AAUDIO_SESSION_ID_NONE prevents AudioEffect session processors attaching to this stream. */
static void detour_session_id(void *builder, int32_t wanted) {
   void (*orig)(void *, int32_t) = (void (*)(void *, int32_t))orig_session_id;
   atomic_fetch_add(&session_id_calls, 1);
   BuilderState state = {0};
   int known = read_builder_state(builder, &state);
   int32_t applied = wanted;
   if (atomic_load(&bypass_session_effects) && known && state.direction == AAUDIO_DIRECTION_INPUT) {
      applied = AAUDIO_SESSION_ID_NONE;
   }
   update_builder_session(builder, wanted, applied);
   orig(builder, applied);
}

static void detour_builder_delete(void *builder) {
   void (*orig)(void *) = (void (*)(void *))orig_builder_delete;
   atomic_fetch_add(&builder_delete_calls, 1);
   clear_builder_state(builder);
   orig(builder);
}

/* Capture the configuration actually reported by each opened AAudio input stream. */
static int32_t detour_open_stream(void *builder, void **stream_out) {
   int32_t (*orig)(void *, void **) = (int32_t (*)(void *, void **))orig_open;
   BuilderState builder_state = {0};
   int have_builder_state = read_builder_state(builder, &builder_state);
   int force_no_session = atomic_load(&bypass_session_effects) && have_builder_state &&
      builder_state.direction == AAUDIO_DIRECTION_INPUT;
   if (force_no_session && orig_session_id != NULL) {
      void (*set_session)(void *, int32_t) = (void (*)(void *, int32_t))orig_session_id;
      /* Re-apply immediately before open in case Phoenix set its session before direction. */
      set_session(builder, AAUDIO_SESSION_ID_NONE);
      builder_state.applied_session_id = AAUDIO_SESSION_ID_NONE;
      update_builder_session(builder, builder_state.requested_session_id, AAUDIO_SESSION_ID_NONE);
   }
   int32_t result = orig(builder, stream_out);
   atomic_fetch_add(&open_calls, 1);
   if (result == 0 && stream_out != NULL && *stream_out != NULL && get_direction &&
       get_direction(*stream_out) == AAUDIO_DIRECTION_INPUT) {
      atomic_fetch_add(&input_streams, 1);
      int32_t actual = get_input_preset ? get_input_preset(*stream_out) : -1;
      atomic_store(&last_actual_preset, actual);
      atomic_store(&last_stream_sample_rate, get_sample_rate ? get_sample_rate(*stream_out) : -2);
      atomic_store(&last_stream_device_id, get_device_id ? get_device_id(*stream_out) : -2);
      int32_t actual_session = get_session_id ? get_session_id(*stream_out) : -2;
      atomic_store(&last_stream_session_id, actual_session);
      atomic_store(&last_session_direction, AAUDIO_DIRECTION_INPUT);
      atomic_store(&last_requested_session_id, have_builder_state ? builder_state.requested_session_id : -2);
      atomic_store(&last_applied_session_id, force_no_session ? AAUDIO_SESSION_ID_NONE :
                   (have_builder_state && builder_state.applied_session_id != -2 ? builder_state.applied_session_id : AAUDIO_SESSION_ID_NONE));
      atomic_store(&last_session_bypass_forced, force_no_session && orig_session_id != NULL);
      atomic_store(&last_stream_sharing_mode, get_sharing_mode ? get_sharing_mode(*stream_out) : -2);
      atomic_store(&last_stream_performance_mode, get_performance_mode ? get_performance_mode(*stream_out) : -2);
      atomic_store(&last_stream_frames_per_burst, get_frames_per_burst ? get_frames_per_burst(*stream_out) : -2);
      atomic_store(&last_stream_frames_per_callback, get_frames_per_callback ? get_frames_per_callback(*stream_out) : -2);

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
   atomic_store(&hooked_direction, 0);
   atomic_store(&hooked_session_id, 0);
   atomic_store(&hooked_builder_delete, 0);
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
   atomic_store(&last_stream_sample_rate, -2);
   atomic_store(&last_stream_device_id, -2);
   atomic_store(&last_stream_session_id, -2);
   atomic_store(&last_stream_sharing_mode, -2);
   atomic_store(&last_stream_performance_mode, -2);
   atomic_store(&last_stream_frames_per_burst, -2);
   atomic_store(&last_stream_frames_per_callback, -2);
   atomic_store(&last_requested_session_id, -2);
   atomic_store(&last_applied_session_id, -2);
   atomic_store(&last_session_direction, -2);
   atomic_store(&last_session_bypass_forced, 0);
   atomic_store(&direction_calls, 0);
   atomic_store(&session_id_calls, 0);
   atomic_store(&builder_delete_calls, 0);
   memset(builder_states, 0, sizeof builder_states);
   atomic_flag_clear(&builder_state_lock);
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
   get_sample_rate = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getSampleRate");
   get_device_id = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getDeviceId");
   get_session_id = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getSessionId");
   get_sharing_mode = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getSharingMode");
   get_performance_mode = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getPerformanceMode");
   get_frames_per_burst = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getFramesPerBurst");
   get_frames_per_callback = (int32_t (*)(void *))dlsym(aaudio_handle, "AAudioStream_getFramesPerDataCallback");
   if (!get_direction || !get_format || !get_channels) {
      say(LOG_WARN, "AAudio stream query functions are missing; sample boosting is unavailable");
   }

   atomic_store(&enabled, 1);
   /* Default to bypassing session-attached effects for newly opened input streams. */
   atomic_store(&bypass_session_effects, 1);
   int ok = 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setInputPreset", (void *)detour_preset,
                 &orig_preset, &hooked_preset) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setDirection", (void *)detour_direction,
                 &orig_direction, &hooked_direction) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setSessionId", (void *)detour_session_id,
                 &orig_session_id, &hooked_session_id) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_delete", (void *)detour_builder_delete,
                 &orig_builder_delete, &hooked_builder_delete) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_openStream", (void *)detour_open_stream,
                 &orig_open, &hooked_open) == 0;
   ok += install(aaudio_handle, "AAudioStream_close", (void *)detour_close_stream,
                 &orig_close, &hooked_close) == 0;
   ok += install(aaudio_handle, "AAudioStreamBuilder_setDataCallback", (void *)detour_callback,
                 &orig_callback, &hooked_callback) == 0;
   ok += install(aaudio_handle, "AAudioStream_read", (void *)detour_read,
                 &orig_read, &hooked_read) == 0;
   say(LOG_INFO, "%d of 8 AAudio hooks installed", ok);
   return ok > 0 ? 0 : 3;
}

EXPORT void sunbird_native_unload(void) {
   /* Sunbird detaches our hooks after this callback; streams already in flight go quiet. */
   atomic_store(&enabled, 0);
   atomic_store(&bypass_session_effects, 0);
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
      } else if (strcmp(key, "bypass_session_effects") == 0) {
         if (strcmp(value, "0") == 0 || strcmp(value, "1") == 0) {
            atomic_store(&bypass_session_effects, value[0] == '1');
         }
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

   char out[192];
   snprintf(out, sizeof out, "enabled=%d gain=%g preset=%d bypass_session_effects=%d",
            atomic_load(&enabled) ? 1 : 0, (double)atomic_load(&gain), atomic_load(&preset),
            atomic_load(&bypass_session_effects) ? 1 : 0);
   answer(reply, slot, out);
}

/*
 * Read-only framework diagnostics. These calls run only when the user opens the
 * status sheet, never on AAudio's real-time callback thread. If the Android
 * runtime hides JNI entry points or hidden AudioEffect query APIs, the report
 * degrades to "unavailable" rather than changing the audio path.
 */
#ifdef __ANDROID__
static void clear_jni_exception(JNIEnv *env) {
   if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

static void copy_jstring(JNIEnv *env, jstring value, char *out, size_t out_size) {
   if (out_size == 0) return;
   out[0] = 0;
   if (value == NULL) return;
   const char *chars = (*env)->GetStringUTFChars(env, value, NULL);
   if (chars == NULL) { clear_jni_exception(env); return; }
   snprintf(out, out_size, "%s", chars);
   (*env)->ReleaseStringUTFChars(env, value, chars);
}

static void android_framework_diagnostics(char *out, size_t out_size, int session_id) {
   if (out_size == 0) return;
   snprintf(out, out_size,
      "android: jni=unavailable audio_mode=unknown unprocessed_supported=unknown session_effects=unknown");

   void *art = dlopen("libart.so", RTLD_NOW | RTLD_LOCAL);
   void *symbol = dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
   if (symbol == NULL && art != NULL) symbol = dlsym(art, "JNI_GetCreatedJavaVMs");
   if (symbol == NULL) return;

   typedef jint (*GetCreatedVMs)(JavaVM **, jsize, jsize *);
   GetCreatedVMs get_vms = (GetCreatedVMs)symbol;
   JavaVM *vm = NULL;
   jsize count = 0;
   if (get_vms(&vm, 1, &count) != JNI_OK || count < 1 || vm == NULL) return;

   JNIEnv *env = NULL;
   int attached_here = 0;
   jint env_result = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6);
   if (env_result == JNI_EDETACHED) {
      if ((*vm)->AttachCurrentThread(vm, (void **)&env, NULL) != JNI_OK || env == NULL) return;
      attached_here = 1;
   } else if (env_result != JNI_OK || env == NULL) {
      return;
   }

   int mode = -1;
   char unprocessed[32] = "unknown";
   char effects[384] = "not-queryable";

   jclass activity_thread = (*env)->FindClass(env, "android/app/ActivityThread");
   if (activity_thread != NULL) {
      jmethodID current_application = (*env)->GetStaticMethodID(
         env, activity_thread, "currentApplication", "()Landroid/app/Application;");
      if (current_application != NULL && !(*env)->ExceptionCheck(env)) {
         jobject application = (*env)->CallStaticObjectMethod(env, activity_thread, current_application);
         if (!(*env)->ExceptionCheck(env) && application != NULL) {
            jclass context_class = (*env)->FindClass(env, "android/content/Context");
            jmethodID get_service = context_class ? (*env)->GetMethodID(
               env, context_class, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : NULL;
            if (get_service != NULL && !(*env)->ExceptionCheck(env)) {
               jstring service_name = (*env)->NewStringUTF(env, "audio");
               jobject audio_manager = service_name ? (*env)->CallObjectMethod(
                  env, application, get_service, service_name) : NULL;
               if (!(*env)->ExceptionCheck(env) && audio_manager != NULL) {
                  jclass manager_class = (*env)->FindClass(env, "android/media/AudioManager");
                  if (manager_class != NULL) {
                     jmethodID get_mode = (*env)->GetMethodID(env, manager_class, "getMode", "()I");
                     if (get_mode != NULL && !(*env)->ExceptionCheck(env)) {
                        mode = (*env)->CallIntMethod(env, audio_manager, get_mode);
                        if ((*env)->ExceptionCheck(env)) { clear_jni_exception(env); mode = -1; }
                     }
                     jmethodID get_property = (*env)->GetMethodID(
                        env, manager_class, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;");
                     if (get_property != NULL && !(*env)->ExceptionCheck(env)) {
                        jstring key = (*env)->NewStringUTF(
                           env, "android.media.property.SUPPORT_AUDIO_SOURCE_UNPROCESSED");
                        jstring property = key ? (jstring)(*env)->CallObjectMethod(
                           env, audio_manager, get_property, key) : NULL;
                        if ((*env)->ExceptionCheck(env)) {
                           clear_jni_exception(env);
                        } else if (property != NULL) {
                           copy_jstring(env, property, unprocessed, sizeof unprocessed);
                        } else {
                           snprintf(unprocessed, sizeof unprocessed, "null");
                        }
                        if (key) (*env)->DeleteLocalRef(env, key);
                        if (property) (*env)->DeleteLocalRef(env, property);
                     } else {
                        clear_jni_exception(env);
                     }
                     (*env)->DeleteLocalRef(env, manager_class);
                  } else {
                     clear_jni_exception(env);
                  }
                  (*env)->DeleteLocalRef(env, audio_manager);
               } else {
                  clear_jni_exception(env);
               }
               if (service_name) (*env)->DeleteLocalRef(env, service_name);
            } else {
               clear_jni_exception(env);
            }
            if (context_class) (*env)->DeleteLocalRef(env, context_class);
            (*env)->DeleteLocalRef(env, application);
         } else {
            clear_jni_exception(env);
         }
      } else {
         clear_jni_exception(env);
      }
      (*env)->DeleteLocalRef(env, activity_thread);
   } else {
      clear_jni_exception(env);
   }

   if (session_id > 0) {
      jclass effect_class = (*env)->FindClass(env, "android/media/audiofx/AudioEffect");
      if (effect_class != NULL) {
         jmethodID query = (*env)->GetStaticMethodID(
            env, effect_class, "queryPreProcessings",
            "(I)[Landroid/media/audiofx/AudioEffect$Descriptor;");
         if (query != NULL && !(*env)->ExceptionCheck(env)) {
            jobjectArray descriptors = (jobjectArray)(*env)->CallStaticObjectMethod(
               env, effect_class, query, (jint)session_id);
            if (!(*env)->ExceptionCheck(env)) {
               if (descriptors == NULL) {
                  snprintf(effects, sizeof effects, "none_or_null");
               } else {
                  jsize n = (*env)->GetArrayLength(env, descriptors);
                  if (n == 0) {
                     snprintf(effects, sizeof effects, "none");
                  } else {
                     effects[0] = 0;
                     jclass desc_class = (*env)->FindClass(env, "android/media/audiofx/AudioEffect$Descriptor");
                     jfieldID name_field = desc_class ? (*env)->GetFieldID(
                        env, desc_class, "name", "Ljava/lang/String;") : NULL;
                     if (name_field == NULL) clear_jni_exception(env);
                     for (jsize i = 0; i < n && name_field != NULL; i++) {
                        jobject descriptor = (*env)->GetObjectArrayElement(env, descriptors, i);
                        jstring name = descriptor ? (jstring)(*env)->GetObjectField(
                           env, descriptor, name_field) : NULL;
                        char name_text[96] = "unnamed";
                        copy_jstring(env, name, name_text, sizeof name_text);
                        for (char *ch = name_text; *ch; ch++) {
                           if (*ch == ' ' || *ch == '\t' || *ch == '\n') *ch = '_';
                        }
                        size_t used = strlen(effects);
                        if (used < sizeof effects - 1) {
                           snprintf(effects + used, sizeof effects - used,
                              "%s%s", used ? "," : "", name_text);
                        }
                        if (name) (*env)->DeleteLocalRef(env, name);
                        if (descriptor) (*env)->DeleteLocalRef(env, descriptor);
                     }
                     if (desc_class) (*env)->DeleteLocalRef(env, desc_class);
                     if (effects[0] == 0) snprintf(effects, sizeof effects, "query_unavailable");
                  }
               }
               if (descriptors) (*env)->DeleteLocalRef(env, descriptors);
            } else {
               clear_jni_exception(env);
               snprintf(effects, sizeof effects, "query_blocked_or_failed");
            }
         } else {
            clear_jni_exception(env);
            snprintf(effects, sizeof effects, "query_hidden_or_unavailable");
         }
         (*env)->DeleteLocalRef(env, effect_class);
      } else {
         clear_jni_exception(env);
         snprintf(effects, sizeof effects, "class_unavailable");
      }
   } else if (session_id == -1) {
      snprintf(effects, sizeof effects, "not_queryable_no_session_id");
   }

   snprintf(out, out_size,
      "android: jni=ok audio_mode=%d unprocessed_supported=%s session_effects=%s",
      mode, unprocessed, effects);

   if (attached_here) (*vm)->DetachCurrentThread(vm);
   if (art != NULL) dlclose(art);
}
#else
static void android_framework_diagnostics(char *out, size_t out_size, int session_id) {
   (void)session_id;
   if (out_size) snprintf(out, out_size,
      "android: jni=not_available_in_host_test audio_mode=unknown unprocessed_supported=unknown session_effects=unknown");
}
#endif

EXPORT void rawvoice_status(const uint8_t *arg, size_t len, Reply reply, void *slot) {
   (void)arg;
   (void)len;
   const char *last = "none";
   switch (atomic_load(&last_path)) {
      case PATH_CALLBACK: last = "callback"; break;
      case PATH_READ: last = "read"; break;
      default: break;
   }

   char android_info[640];
   const int session_id = atomic_load(&last_stream_session_id);
   android_framework_diagnostics(android_info, sizeof android_info, session_id);

   char out[3800];
   snprintf(out, sizeof out,
            "hooks: preset=%d direction=%d session_id=%d builder_delete=%d open=%d close=%d callback=%d read=%d | "
            "calls: preset=%llu direction=%llu session_id=%llu builder_delete=%llu open=%llu close=%llu callback=%llu read=%llu | "
            "config: enabled=%d gain=%g preset=%d bypass_session_effects=%d | "
            "input_streams=%llu | "
            "stream: sample_rate=%d device_id=%d session_id=%d sharing_mode=%d performance_mode=%d frames_per_burst=%d frames_per_callback=%d | "
            "session_control: bypass=%d direction=%d requested=%d applied=%d actual=%d forced=%d | "
            "%s | AAudio input buffers=%llu | "
            "boosted=%llu | changed_buffers=%llu changed_samples=%llu processed_samples=%llu nonzero_samples=%llu callback_copy_bypassed=%llu | "
            "preset_applied=%d actual_input_preset=%d | "
            "last=%s format=%d channels=%d peak_before_milli=%d peak_after_milli=%d "
            "rms_before_milli=%d rms_after_milli=%d peak_before_micro=%d peak_after_micro=%d "
            "rms_before_micro=%d rms_after_micro=%d | "
            "max_levels=since_load peak_before_micro=%d peak_after_micro=%d rms_before_micro=%d rms_after_micro=%d",
            atomic_load(&hooked_preset) ? 1 : 0,
            atomic_load(&hooked_direction) ? 1 : 0,
            atomic_load(&hooked_session_id) ? 1 : 0,
            atomic_load(&hooked_builder_delete) ? 1 : 0,
            atomic_load(&hooked_open) ? 1 : 0,
            atomic_load(&hooked_close) ? 1 : 0,
            atomic_load(&hooked_callback) ? 1 : 0,
            atomic_load(&hooked_read) ? 1 : 0,
            atomic_load(&preset_calls),
            atomic_load(&direction_calls),
            atomic_load(&session_id_calls),
            atomic_load(&builder_delete_calls),
            atomic_load(&open_calls),
            atomic_load(&close_calls),
            atomic_load(&callback_calls),
            atomic_load(&read_calls),
            atomic_load(&enabled) ? 1 : 0,
            (double)atomic_load(&gain),
            atomic_load(&preset),
            atomic_load(&bypass_session_effects) ? 1 : 0,
            atomic_load(&input_streams),
            atomic_load(&last_stream_sample_rate),
            atomic_load(&last_stream_device_id),
            atomic_load(&last_stream_session_id),
            atomic_load(&last_stream_sharing_mode),
            atomic_load(&last_stream_performance_mode),
            atomic_load(&last_stream_frames_per_burst),
            atomic_load(&last_stream_frames_per_callback),
            atomic_load(&bypass_session_effects) ? 1 : 0,
            atomic_load(&last_session_direction),
            atomic_load(&last_requested_session_id),
            atomic_load(&last_applied_session_id),
            atomic_load(&last_stream_session_id),
            atomic_load(&last_session_bypass_forced) ? 1 : 0,
            android_info,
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
