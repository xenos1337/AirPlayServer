/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

#ifndef RAOP_RTP_H
#define RAOP_RTP_H

/* For raop_callbacks_t */
#include "raop.h"
#include "logger.h"

#define RAOP_AESIV_LEN  16
#define RAOP_AESKEY_LEN 16
#define RAOP_PACKET_LEN 32768

typedef struct raop_rtp_s raop_rtp_t;

/* Called on a stream thread when the stream cannot go on by itself. It must
 * not block and must not stop or destroy the stream. */
typedef void (*raop_stream_lost_cb_t)(void *opaque);

raop_rtp_t *raop_rtp_init(logger_t *logger, raop_callbacks_t *callbacks, const unsigned char *remote, int remotelen,
                          const char* remoteName, const char* remoteDeviceId,
                          const unsigned char *aeskey, const unsigned char *aesiv, const unsigned char *ecdh_secret, unsigned short timing_rport);
void raop_rtp_set_lost_callback(raop_rtp_t *raop_rtp, raop_stream_lost_cb_t callback, void *opaque);

/* Starts the audio threads. Returns 0 on success (also when they already
 * run) and -1 if the sockets or threads could not be created. */
int raop_rtp_start_audio(raop_rtp_t *raop_rtp, unsigned short control_rport,
                     unsigned short *control_lport, unsigned short *timing_lport, unsigned short *data_lport);
int raop_rtp_is_running(raop_rtp_t *raop_rtp);

/* Selects the audio decoder from the SETUP stream's compression type. A
 * running stream is stopped if its format changes; start it again afterwards.
 * Returns -1 for a type that cannot be decoded, which changes nothing. */
int raop_rtp_set_audio_format(raop_rtp_t *raop_rtp, int compression, int samples_per_frame);
void raop_rtp_set_volume(raop_rtp_t *raop_rtp, float volume);
void raop_rtp_set_metadata(raop_rtp_t *raop_rtp, const char *data, int datalen);
void raop_rtp_set_coverart(raop_rtp_t *raop_rtp, const char *data, int datalen);
void raop_rtp_remote_control_id(raop_rtp_t *raop_rtp, const char *dacp_id, const char *active_remote_header);
void raop_rtp_set_progress(raop_rtp_t *raop_rtp, unsigned int start, unsigned int curr, unsigned int end);
void raop_rtp_flush(raop_rtp_t *raop_rtp, int next_seq);
/* Stop and destroy may only be called from the control thread. */
void raop_rtp_stop(raop_rtp_t *raop_rtp);
void raop_rtp_destroy(raop_rtp_t *raop_rtp);

#endif