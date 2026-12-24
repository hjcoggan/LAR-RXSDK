/*
 * FFmpeg's configuration with the MP3 decoder switched on.
 *
 * The XMA passthrough packets carry the frames of an MP3 file, and FFmpeg's configurations for
 * ARM64 and for macOS are generated without that decoder: it builds all the same, and such a
 * stream plays as silence. The sources are compiled on every platform already.
 *
 * Only comments and preprocessor lines here, because the assembly sources include this too.
 *
 * LGPL-2.1-or-later, as FFmpeg.
 */
#ifndef REX_FFMPEG_OVERLAY_CONFIG_H
#define REX_FFMPEG_OVERLAY_CONFIG_H

#include_next "config.h"

#undef CONFIG_MPEGAUDIO
#define CONFIG_MPEGAUDIO 1
#undef CONFIG_MPEGAUDIODSP
#define CONFIG_MPEGAUDIODSP 1
#undef CONFIG_MPEGAUDIOHEADER
#define CONFIG_MPEGAUDIOHEADER 1
#undef CONFIG_MP3FLOAT_DECODER
#define CONFIG_MP3FLOAT_DECODER 1
#undef CONFIG_MP3_DECODER
#define CONFIG_MP3_DECODER 1

#endif
