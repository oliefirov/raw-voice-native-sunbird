#include <stdint.h>
#include <string.h>

typedef int32_t (*DataCallback)(void *, void *, void *, int32_t);
typedef struct {
   int32_t direction, format, channels, preset;
   int32_t sample_rate, device_id, session_id, sharing_mode;
   int32_t performance_mode, frames_per_burst, frames_per_callback;
} Stream;

int32_t fake_last_preset = -1;
int32_t fake_last_direction = 0;
int32_t fake_last_session_id = 0;
int32_t fake_builder_delete_count = 0;
DataCallback fake_cb;
void *fake_cb_user;
float fake_read_value = 0.1f;
static Stream fake_opened_stream = {1, 2, 1, 9, 48000, 5, 42, 1, 12, 192, 192};

void AAudioStreamBuilder_setInputPreset(void *b, int32_t p) { (void)b; fake_last_preset = p; fake_opened_stream.preset = p; }
void AAudioStreamBuilder_setDirection(void *b, int32_t d) { (void)b; fake_last_direction = d; }
void AAudioStreamBuilder_setSessionId(void *b, int32_t id) { (void)b; fake_last_session_id = id; }
void AAudioStreamBuilder_delete(void *b) { (void)b; fake_builder_delete_count++; }
int32_t AAudioStreamBuilder_openStream(void *b, void **out) {
   (void)b;
   fake_opened_stream.direction = fake_last_direction;
   fake_opened_stream.session_id = fake_last_session_id == 0 ? 42 : fake_last_session_id;
   *out = &fake_opened_stream;
   return 0;
}
int32_t AAudioStream_close(void *s) { (void)s; return 0; }
int32_t AAudioStream_getInputPreset(void *s) { return ((Stream *)s)->preset; }
int32_t AAudioStream_getBufferCapacityInFrames(void *s) { (void)s; return 4; }
void AAudioStreamBuilder_setDataCallback(void *b, DataCallback cb, void *u) { (void)b; fake_cb = cb; fake_cb_user = u; }
int32_t AAudioStream_getDirection(void *s) { return ((Stream *)s)->direction; }
int32_t AAudioStream_getFormat(void *s) { return ((Stream *)s)->format; }
int32_t AAudioStream_getChannelCount(void *s) { return ((Stream *)s)->channels; }
int32_t AAudioStream_getSampleRate(void *s) { return ((Stream *)s)->sample_rate; }
int32_t AAudioStream_getDeviceId(void *s) { return ((Stream *)s)->device_id; }
int32_t AAudioStream_getSessionId(void *s) { return ((Stream *)s)->session_id; }
int32_t AAudioStream_getSharingMode(void *s) { return ((Stream *)s)->sharing_mode; }
int32_t AAudioStream_getPerformanceMode(void *s) { return ((Stream *)s)->performance_mode; }
int32_t AAudioStream_getFramesPerBurst(void *s) { return ((Stream *)s)->frames_per_burst; }
int32_t AAudioStream_getFramesPerDataCallback(void *s) { return ((Stream *)s)->frames_per_callback; }
int32_t AAudioStream_read(void *s, void *buf, int32_t frames, int64_t timeout) {
   (void)timeout;
   Stream *st = s;
   for (int32_t i = 0; i < frames * st->channels; i++) ((float *)buf)[i] = fake_read_value;
   return frames;
}
