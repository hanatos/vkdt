// pipewire audio output
#include "core/log.h"
#include "gui/view.h"

#include <spa/param/audio/format-utils.h>
#include <pipewire/pipewire.h>

typedef struct dt_pw_t
{
  int sample_rate; // e.g. 44100
  int channels;    // e.g. 2
  int planar;      // 0 if inline, 1 if planar data
  int format;      // e.g. SPA_AUDIO_FORMAT_S16
  int stride;      // sizeof(sample) * channels or sizeof(sample) if planar
  int tid;
  struct pw_main_loop *loop;
  struct pw_stream *stream;
}
dt_pw_t;

static void on_process(void *data)
{
  dt_snd_t *snd = data;
  dt_pw_t *pw = snd->handle;
  if(!pw->stream) return; // shutdown by other  thread
  struct pw_buffer *b = pw_stream_dequeue_buffer(pw->stream);
  if(!b) return;
  struct spa_buffer *buf = b->buffer;
  if(!buf->datas[0].data) return;
  uint32_t stride = pw->stride;
  uint32_t frame_cnt = buf->datas[0].maxsize / stride;
  if(b->requested) frame_cnt = MIN(b->requested, frame_cnt);

  // pass pointers for planar formats:
  uint8_t **plane = alloca(sizeof(uint8_t*)*pw->channels);
  plane[0] = buf->datas[0].data;
  if(pw->planar) for(int i=1;i<pw->channels;i++)
    plane[i] = buf->datas[i].data;
  uint32_t size = dt_view_snd_process(plane, frame_cnt * stride);
  if(!size) return;

  for(int i=0;i<(pw->planar ? pw->channels : 1);i++)
  {
    buf->datas[i].chunk->offset = 0;
    buf->datas[i].chunk->stride = stride;
    buf->datas[i].chunk->size   = size;
  }
  pw_stream_queue_buffer(pw->stream, b);
}

static void
task_snd_work(uint32_t item, void *data)
{
  dt_snd_t *snd = data;
  dt_pw_t *pw = snd->handle;
  if(!pw)
  { // shut down already
    threads_mutex_unlock(&snd->mutex);
    return;
  }
  const struct spa_pod *params[1];
  uint8_t buffer[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

  const struct pw_stream_events stream_events = {
    .version = PW_VERSION_STREAM_EVENTS,
    .process = on_process,
  };
  pw->loop = pw_main_loop_new(NULL);

  pw->stream = pw_stream_new_simple(
      pw_main_loop_get_loop(pw->loop),
      "audio-src",
      pw_properties_new(
        PW_KEY_MEDIA_TYPE,     "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE,     "Music",
        NULL),
      &stream_events,
      data);

  params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
      &SPA_AUDIO_INFO_RAW_INIT(
        .format   = pw->format, // like SPA_AUDIO_FORMAT_S16
        .channels = pw->channels,
        .rate     = pw->sample_rate));

  pw_stream_connect(pw->stream,
      PW_DIRECTION_OUTPUT,
      PW_ID_ANY,
      PW_STREAM_FLAG_AUTOCONNECT |
      PW_STREAM_FLAG_MAP_BUFFERS |
      PW_STREAM_FLAG_RT_PROCESS,
      params, 1);

  threads_mutex_unlock(&snd->mutex);
  pw_main_loop_run(pw->loop); // blocks until pw_main_loop_quit
}

int dt_snd_init(
    dt_snd_t *snd,
    int       sample_rate,
    int       channels,
    int       format)
{
  pw_init(0, 0);
  threads_mutex_lock(&snd->mutex);
  dt_pw_t *pw = malloc(sizeof(*pw));
  snd->handle = pw;
  pw->sample_rate = snd->sample_rate = sample_rate;
  pw->channels = snd->channels = channels;
  pw->planar = snd->planar = 0;
  pw->format = snd->format = format;
  pw->tid = -1;
  int size = 0;
  switch(pw->format) {
    case SPA_AUDIO_FORMAT_U8:     size = 1; dt_log(s_log_pipe, "pw audio u8");  break;
    case SPA_AUDIO_FORMAT_S16_LE: size = 2; dt_log(s_log_pipe, "pw audio s16"); break;
    case SPA_AUDIO_FORMAT_S32_LE: size = 4; dt_log(s_log_pipe, "pw audio s32"); break;
    case SPA_AUDIO_FORMAT_F32_LE: size = 4; dt_log(s_log_pipe, "pw audio f32"); break;
    case SPA_AUDIO_FORMAT_F64_LE: size = 8; dt_log(s_log_pipe, "pw audio f64"); break;
    case SPA_AUDIO_FORMAT_U8P:    size = 1; dt_log(s_log_pipe, "pw audio planar u8");  break;
    case SPA_AUDIO_FORMAT_S16P:   size = 2; dt_log(s_log_pipe, "pw audio planar s16"); break;
    case SPA_AUDIO_FORMAT_S32P:   size = 4; dt_log(s_log_pipe, "pw audio planar s32"); break;
    case SPA_AUDIO_FORMAT_F32P:   size = 4; dt_log(s_log_pipe, "pw audio planar f32"); break;
    case SPA_AUDIO_FORMAT_F64P:   size = 8; dt_log(s_log_pipe, "pw audio planar f64"); break;
    default: size = 0;
  }
  switch(pw->format) {
    case SPA_AUDIO_FORMAT_U8P:
    case SPA_AUDIO_FORMAT_S16P:
    case SPA_AUDIO_FORMAT_S32P:
    case SPA_AUDIO_FORMAT_F32P:
    case SPA_AUDIO_FORMAT_F64P:
      pw->planar = snd->planar = 1;
      break;
    default: pw->planar = snd->planar = 0;
  }
  if(size == 0)
  {
    dt_log(s_log_snd, "unsupported audio format!");
    goto out; // unsupported sample format
  }
  pw->stride = pw->planar ? size : channels * size;
  pw->tid = threads_task("snd", 1, -1, snd, &task_snd_work, 0);
out:
  threads_mutex_unlock(&snd->mutex);
  return 0;
}

void dt_snd_cleanup(dt_snd_t *snd)
{
  threads_mutex_lock(&snd->mutex);
  dt_pw_t *pw = snd->handle;
  if(!pw) goto out;
  if(pw->tid >= 0 && pw->stream && pw->loop)
  {
    pw_main_loop_quit(pw->loop);
    threads_wait(pw->tid);
    pw_stream_destroy(pw->stream);
    pw_main_loop_destroy(pw->loop);
    pw->tid = -1;
    pw->loop = 0;
    pw->stream = 0;
  }
  free(snd->handle);
  snd->handle = 0;
out:
  threads_mutex_unlock(&snd->mutex);
}
