#include <stdint.h>
#include <string.h>

typedef int32_t (*DataCallback)(void *, void *, void *, int32_t);
typedef struct { int32_t direction, format, channels; } Stream;

int32_t fake_last_preset = -1;
DataCallback fake_cb;
void *fake_cb_user;
float fake_read_value = 0.1f;

int32_t AAudioStreamBuilder_setInputPreset(void *b, int32_t p) { (void)b; fake_last_preset = p; return 0; }
void AAudioStreamBuilder_setDataCallback(void *b, DataCallback cb, void *u) { (void)b; fake_cb = cb; fake_cb_user = u; }
int32_t AAudioStream_getDirection(void *s) { return ((Stream *)s)->direction; }
int32_t AAudioStream_getFormat(void *s) { return ((Stream *)s)->format; }
int32_t AAudioStream_getChannelCount(void *s) { return ((Stream *)s)->channels; }
int32_t AAudioStream_read(void *s, void *buf, int32_t frames, int64_t timeout) {
   (void)timeout;
   Stream *st = s;
   for (int32_t i = 0; i < frames * st->channels; i++) ((float *)buf)[i] = fake_read_value;
   return frames;
}
