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

#ifndef RAOP_BUFFER_H
#define RAOP_BUFFER_H

#include "logger.h"
#include "raop_rtp.h"

typedef struct raop_buffer_s raop_buffer_t;

raop_buffer_t *raop_buffer_init(logger_t *logger,
                                const unsigned char *aeskey,
                                const unsigned char *aesiv,
								const unsigned char *ecdh_secret);

/* Compression types ("ct") of an AirPlay audio stream. */
#define RAOP_COMPRESSION_PCM     1
#define RAOP_COMPRESSION_ALAC    2
#define RAOP_COMPRESSION_AAC_LC  4
#define RAOP_COMPRESSION_AAC_ELD 8

/* Returns 0 if the buffer already decodes this format, 1 if the decoder has
 * to be replaced for it and -1 if the compression type cannot be decoded. */
int raop_buffer_check_format(raop_buffer_t *raop_buffer, int compression, int samples_per_frame);
/* Replaces the decoder if the format differs; only call while no audio thread
 * uses the buffer. Returns 0 on success and -1 if the format cannot be
 * decoded. */
int raop_buffer_set_format(raop_buffer_t *raop_buffer, int compression, int samples_per_frame);

/* Whether an RTP packet is the marker senders repeat while they have no audio. */
int raop_buffer_is_no_data_marker(const unsigned char *data, int datalen);
/* Decrypts and decodes one RTP packet. Returns 1 if it was stored, 0 if it
 * was ignored and -1 if it is invalid. */
int raop_buffer_queue(raop_buffer_t *raop_buffer, unsigned char *data, unsigned short datalen, raop_callbacks_t *callbacks);
const void *raop_buffer_dequeue(raop_buffer_t *raop_buffer, int *length, unsigned int* pts,
    uint32_t* sample_rate, uint16_t* channels, uint16_t* bits_per_sample);
void raop_buffer_flush(raop_buffer_t *raop_buffer, int next_seq);
void raop_buffer_destroy(raop_buffer_t *raop_buffer);

#endif
