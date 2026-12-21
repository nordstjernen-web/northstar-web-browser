/* Northstar Web Browser — MP3 decoding through the system's decoder.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef NS_AUDIO_MP3_H
#define NS_AUDIO_MP3_H

#include <stddef.h>

#include <glib.h>

G_BEGIN_DECLS

/* Loads the system MP3 decoder. Must run before the sandbox, which
 * refuses the executable mappings that loading a library needs. */
void     ns_mp3_preinit(void);
gboolean ns_mp3_available(void);

/* Decodes a whole MP3 file to interleaved float PCM allocated with
 * malloc(), stopping after max_floats samples. Returns 0 on failure. */
int      ns_mp3_decode(const unsigned char *bytes, size_t n, size_t max_floats,
                       float **out_pcm, size_t *out_frames,
                       int *out_rate, int *out_ch);

G_END_DECLS

#endif
