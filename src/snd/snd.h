#pragma once
#include "core/threads.h"
#include <stdint.h>
#include <string.h>

// wrapper for potential different backends

typedef struct dt_snd_t
{
  void *handle;
  int sample_rate;
  int channels;
  int format;
  int planar;
  threads_mutex_t mutex;
}
dt_snd_t;

void dt_snd_cleanup(dt_snd_t *snd);
int dt_snd_init(
    dt_snd_t *snd,
    int       sample_rate,
    int       channels,
    int       format);

// global initialisation of the dt_snd_t struct without handle
static inline void dt_snd_global_cleanup(dt_snd_t *snd)
{
  threads_mutex_destroy(&snd->mutex);
  memset(snd, 0, sizeof(dt_snd_t));
}
static inline void dt_snd_global_init(dt_snd_t *snd)
{
  threads_mutex_init(&snd->mutex, 0);
  memset(snd, 0, sizeof(dt_snd_t));
}
