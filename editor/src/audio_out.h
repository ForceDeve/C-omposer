/*
 * audio_out.h — sound to the speakers, as it is made (live play).
 *
 * PulseAudio's simple API (PipeWire serves it too), loaded at run time so
 * the editor builds and runs without it; else a pipe into pw-cat, pacat or
 * aplay. Stereo float32 at the engine's rate.
 */
#pragma once

#include <glib.h>

typedef struct AudioOut AudioOut;

AudioOut *audio_out_open(unsigned rate, char **error);
/* Blocks while the device's buffer is full: that paces the caller. */
gboolean  audio_out_write(AudioOut *o, const float *interleaved, unsigned frames);
/* drain: let what was written finish; else stop now. */
void      audio_out_close(AudioOut *o, gboolean drain);
/* Microseconds between a write and it being heard (0 if unknown). */
gint64    audio_out_latency(AudioOut *o);
