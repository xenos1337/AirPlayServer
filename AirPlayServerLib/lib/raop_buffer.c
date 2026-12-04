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
#ifdef WIN32
#include <stdio.h>
#endif // WIN32

#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <math.h>

#include "raop_buffer.h"
#include "raop_rtp.h"
#include "alac_decoder.h"

#include <stdint.h>
#include <sha512.h>
#include "crypto/crypto.h"
#include "aes.h"
#include "compat.h"
#include "stream.h"

#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>


#define RAOP_BUFFER_LENGTH 64  // Reduced from 512 to minimize latency (5.12s -> 640ms max buffer)
#define RAOP_AUDIO_MAX_CHANNELS 2
#define RAOP_AUDIO_MAX_SAMPLES_PER_FRAME 2048

typedef struct {
	AVCodecContext *context;
	AVFrame *frame;
} raop_aac_decoder_t;

typedef struct {
	/* Packet available */
	int available;

	/* RTP header */
	unsigned char flags;
	unsigned char type;
	unsigned short seqnum;
	unsigned int timestamp;
	unsigned int ssrc;

	uint32_t sample_rate;
	uint16_t channels;
	uint16_t bits_per_sample;

	/* memory size */
	int audio_buffer_size;
	/* decoded length */
	int audio_buffer_len;
	void *audio_buffer;
} raop_buffer_entry_t;

struct raop_buffer_s {
    logger_t *logger;
	/* key and IV for decryption */
	unsigned char aeskey[RAOP_AESKEY_LEN];
	unsigned char aesiv[RAOP_AESIV_LEN];

	/* Compression type from the audio SETUP; exactly one decoder exists for
	 * the compressed types, none for PCM. */
	int compression;
	int samples_per_frame;
	raop_aac_decoder_t *decoder;
	alac_decoder_t *alac;

	/* First and last seqnum */
	int is_empty;
	// playback sequence number
	unsigned short first_seqnum;
	// received sequence number
	unsigned short last_seqnum;

	/* RTP buffer entries */
	raop_buffer_entry_t entries[RAOP_BUFFER_LENGTH];

	/* Buffer of all audio buffers */
	int buffer_size;
	void *buffer;
};

/* period size 480 samples */
#define N_SAMPLE 480

static void
log_ffmpeg_error(logger_t *logger, int level, const char *message, int error)
{
	char error_message[AV_ERROR_MAX_STRING_SIZE] = {0};
	if (av_strerror(error, error_message, sizeof(error_message)) < 0) {
		strcpy(error_message, "unknown FFmpeg error");
	}
	logger_log(logger, level, "%s: %s (%d)", message, error_message, error);
}

static void
destroy_ffmpeg_aac_decoder(raop_aac_decoder_t *decoder)
{
	if (!decoder) {
		return;
	}
	av_frame_free(&decoder->frame);
	avcodec_free_context(&decoder->context);
	free(decoder);
}

static raop_aac_decoder_t *
create_ffmpeg_aac_decoder(logger_t *logger, int compression)
{
	/* AudioSpecificConfig for 44.1 kHz stereo: AAC-ELD is what mirroring
	 * sends, AAC-LC what some apps send to an audio-only session. */
	static const unsigned char eld_config[] = {0xF8, 0xE8, 0x50, 0x00};
	static const unsigned char lc_config[] = {0x12, 0x10};
	const int eld = compression == RAOP_COMPRESSION_AAC_ELD;
	const unsigned char *config = eld ? eld_config : lc_config;
	const int config_size = eld ? (int)sizeof(eld_config) : (int)sizeof(lc_config);
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
	raop_aac_decoder_t *decoder;
	int ret;

	if (!codec) {
		logger_log(logger, LOGGER_ERR,
			"FFmpeg AAC decoder initialization failed: AAC decoder unavailable");
		return NULL;
	}

	decoder = calloc(1, sizeof(raop_aac_decoder_t));
	if (!decoder) {
		return NULL;
	}
	decoder->context = avcodec_alloc_context3(codec);
	decoder->frame = av_frame_alloc();
	if (!decoder->context || !decoder->frame) {
		logger_log(logger, LOGGER_ERR,
			"FFmpeg AAC decoder initialization failed: allocation error");
		destroy_ffmpeg_aac_decoder(decoder);
		return NULL;
	}

	decoder->context->extradata = av_mallocz(config_size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (!decoder->context->extradata) {
		logger_log(logger, LOGGER_ERR,
			"FFmpeg AAC decoder initialization failed: extradata allocation error");
		destroy_ffmpeg_aac_decoder(decoder);
		return NULL;
	}
	memcpy(decoder->context->extradata, config, config_size);
	decoder->context->extradata_size = config_size;
	/* FFmpeg 8 validates the first decoded AVFrame before the AAC decoder
	 * promotes the rate parsed from this ASC onto AVCodecContext. Seed the
	 * same fixed AirPlay format here so that otherwise-valid ELD frames are
	 * not rejected with AVERROR_BUG. */
	decoder->context->sample_rate = 44100;
	av_channel_layout_default(&decoder->context->ch_layout, 2);
	decoder->context->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;

	ret = avcodec_open2(decoder->context, codec, NULL);
	if (ret < 0) {
		log_ffmpeg_error(logger, LOGGER_ERR,
			"FFmpeg AAC decoder initialization failed", ret);
		destroy_ffmpeg_aac_decoder(decoder);
		return NULL;
	}

	logger_log(logger, LOGGER_DEBUG,
		"FFmpeg %s decoder ready: channels=%d sample_rate=%d frame_size=%d",
		eld ? "AAC-ELD" : "AAC-LC",
		decoder->context->ch_layout.nb_channels, decoder->context->sample_rate,
		decoder->context->frame_size);
	return decoder;
}

static short
float_to_s16(double sample)
{
	if (sample <= -1.0) {
		return SHRT_MIN;
	}
	if (sample >= 1.0) {
		return SHRT_MAX;
	}
	const long value = lrint(sample * 32768.0);
	return (short)(value > SHRT_MAX ? SHRT_MAX : value);
}

static int
convert_ffmpeg_audio_frame(const AVFrame *frame, void *output, int output_capacity,
	int *output_length, uint32_t *sample_rate, uint16_t *channels,
	uint16_t *bits_per_sample)
{
	const enum AVSampleFormat format = (enum AVSampleFormat)frame->format;
	const enum AVSampleFormat packed_format = av_get_packed_sample_fmt(format);
	const int planar = av_sample_fmt_is_planar(format);
	const int channel_count = frame->ch_layout.nb_channels;
	const int sample_count = frame->nb_samples;
	const int output_size = sample_count * channel_count * (int)sizeof(short);
	short *destination = output;
	int sample;
	int channel;

	if (!frame->extended_data || frame->sample_rate <= 0 || channel_count <= 0
		|| channel_count > RAOP_AUDIO_MAX_CHANNELS || sample_count <= 0
		|| sample_count > RAOP_AUDIO_MAX_SAMPLES_PER_FRAME
		|| output_size <= 0 || output_size > output_capacity) {
		return -1;
	}

	if (!planar && packed_format == AV_SAMPLE_FMT_S16) {
		memcpy(destination, frame->extended_data[0], output_size);
	} else {
		for (sample = 0; sample < sample_count; sample++) {
			for (channel = 0; channel < channel_count; channel++) {
				const unsigned char *plane = frame->extended_data[planar ? channel : 0];
				const int source_index = planar ? sample : sample * channel_count + channel;
				short value;

				switch (packed_format) {
				case AV_SAMPLE_FMT_U8:
					value = (short)((((const unsigned char *)plane)[source_index] - 128) * 256);
					break;
				case AV_SAMPLE_FMT_S16:
					value = ((const short *)plane)[source_index];
					break;
				case AV_SAMPLE_FMT_S32:
					value = (short)(((const int32_t *)plane)[source_index] / 65536);
					break;
				case AV_SAMPLE_FMT_FLT:
					value = float_to_s16(((const float *)plane)[source_index]);
					break;
				case AV_SAMPLE_FMT_DBL:
					value = float_to_s16(((const double *)plane)[source_index]);
					break;
				case AV_SAMPLE_FMT_S64:
					value = (short)(((const int64_t *)plane)[source_index] / 4294967296LL);
					break;
				default:
					return -1;
				}
				destination[sample * channel_count + channel] = value;
			}
		}
	}

	*output_length = output_size;
	*sample_rate = frame->sample_rate;
	*channels = (uint16_t)channel_count;
	*bits_per_sample = 16;
	return 0;
}

static int
decode_ffmpeg_aac(raop_aac_decoder_t *decoder, logger_t *logger,
	const unsigned char *packet_data, int packet_size, void *output,
	int output_capacity, int *output_length, uint32_t *sample_rate,
	uint16_t *channels, uint16_t *bits_per_sample)
{
	AVPacket packet = {0};
	int ret;

	packet.data = (unsigned char *)packet_data;
	packet.size = packet_size;
	av_frame_unref(decoder->frame);

	ret = avcodec_send_packet(decoder->context, &packet);
	if (ret < 0) {
		log_ffmpeg_error(logger, LOGGER_ERR,
			"FFmpeg AAC decode error while submitting a packet", ret);
		return -1;
	}

	ret = avcodec_receive_frame(decoder->context, decoder->frame);
	if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
		return 0;
	}
	if (ret < 0) {
		log_ffmpeg_error(logger, LOGGER_ERR,
			"FFmpeg AAC decode error while receiving a frame", ret);
		return -1;
	}

	if (convert_ffmpeg_audio_frame(decoder->frame, output, output_capacity,
		output_length, sample_rate, channels, bits_per_sample) < 0) {
		logger_log(logger, LOGGER_ERR,
			"FFmpeg AAC decode error: unsupported or oversized PCM frame "
			"(format=%d channels=%d samples=%d sample_rate=%d)",
			decoder->frame->format, decoder->frame->ch_layout.nb_channels,
			decoder->frame->nb_samples, decoder->frame->sample_rate);
		return -1;
	}

	return 1;
}

static void
destroy_decoders(raop_buffer_t *raop_buffer)
{
	destroy_ffmpeg_aac_decoder(raop_buffer->decoder);
	raop_buffer->decoder = NULL;
	alac_decoder_destroy(raop_buffer->alac);
	raop_buffer->alac = NULL;
}

static int
create_decoder(raop_buffer_t *raop_buffer, int compression, int samples_per_frame)
{
	switch (compression) {
	case RAOP_COMPRESSION_PCM:
		break;
	case RAOP_COMPRESSION_ALAC:
		if (samples_per_frame <= 0 || samples_per_frame > RAOP_AUDIO_MAX_SAMPLES_PER_FRAME) {
			samples_per_frame = 352;
		}
		raop_buffer->alac = alac_decoder_create(samples_per_frame, 44100, RAOP_AUDIO_MAX_CHANNELS);
		if (!raop_buffer->alac) {
			logger_log(raop_buffer->logger, LOGGER_ERR, "ALAC decoder initialization failed");
			return -1;
		}
		logger_log(raop_buffer->logger, LOGGER_DEBUG,
			"ALAC decoder ready: channels=2 sample_rate=44100 frame_size=%d", samples_per_frame);
		break;
	case RAOP_COMPRESSION_AAC_LC:
	case RAOP_COMPRESSION_AAC_ELD:
		raop_buffer->decoder = create_ffmpeg_aac_decoder(raop_buffer->logger, compression);
		if (!raop_buffer->decoder) {
			return -1;
		}
		break;
	default:
		logger_log(raop_buffer->logger, LOGGER_ERR, "Unsupported audio compression type %d", compression);
		return -1;
	}
	raop_buffer->compression = compression;
	return 0;
}

/* Decodes one decrypted packet to interleaved S16 PCM. Returns 1 with PCM,
 * 0 when the decoder needs more input, -1 on error. */
static int
decode_packet(raop_buffer_t *raop_buffer, const unsigned char *packet, int packet_size,
	raop_buffer_entry_t *entry)
{
	const int max_samples = entry->audio_buffer_size / (RAOP_AUDIO_MAX_CHANNELS * (int)sizeof(short));
	short *output = entry->audio_buffer;
	int samples;
	int i;

	switch (raop_buffer->compression) {
	case RAOP_COMPRESSION_PCM:
		/* Big-endian signed 16-bit stereo. */
		samples = packet_size / (RAOP_AUDIO_MAX_CHANNELS * (int)sizeof(short));
		if (samples <= 0 || samples > max_samples) {
			return -1;
		}
		for (i = 0; i < samples * RAOP_AUDIO_MAX_CHANNELS; i++) {
			output[i] = (short)((packet[2 * i] << 8) | packet[2 * i + 1]);
		}
		break;
	case RAOP_COMPRESSION_ALAC:
		samples = alac_decoder_decode(raop_buffer->alac, packet, packet_size, output, max_samples);
		if (samples < 0) {
			logger_log(raop_buffer->logger, LOGGER_ERR, "ALAC decode error (packet size %d)", packet_size);
			return -1;
		}
		if (samples == 0) {
			return 0;
		}
		break;
	case RAOP_COMPRESSION_AAC_LC:
	case RAOP_COMPRESSION_AAC_ELD:
		return decode_ffmpeg_aac(raop_buffer->decoder, raop_buffer->logger,
			packet, packet_size, entry->audio_buffer, entry->audio_buffer_size,
			&entry->audio_buffer_len, &entry->sample_rate, &entry->channels,
			&entry->bits_per_sample);
	default:
		return -1;
	}

	entry->audio_buffer_len = samples * RAOP_AUDIO_MAX_CHANNELS * (int)sizeof(short);
	entry->sample_rate = 44100;
	entry->channels = RAOP_AUDIO_MAX_CHANNELS;
	entry->bits_per_sample = 16;
	return 1;
}

int
raop_buffer_set_format(raop_buffer_t *raop_buffer, int compression, int samples_per_frame)
{
	assert(raop_buffer);
	if (compression == raop_buffer->compression
		&& (compression != RAOP_COMPRESSION_ALAC || samples_per_frame == raop_buffer->samples_per_frame)) {
		return 0;
	}
	logger_log(raop_buffer->logger, LOGGER_INFO,
		"Audio format: compression type %d, %d samples per frame", compression, samples_per_frame);
	destroy_decoders(raop_buffer);
	raop_buffer->compression = 0;
	raop_buffer->samples_per_frame = samples_per_frame;
	return create_decoder(raop_buffer, compression, samples_per_frame);
}

void
raop_buffer_init_key_iv(raop_buffer_t *raop_buffer,
                     const unsigned char *aeskey,
                     const unsigned char *aesiv,
                     const unsigned char *ecdh_secret)
{
    // initialize key
    unsigned char eaeskey[64];
    memcpy(eaeskey, aeskey, 16);
    sha512_context ctx;
    sha512_init(&ctx);
    sha512_update(&ctx, eaeskey, 16);
    sha512_update(&ctx, ecdh_secret, 32);
    sha512_final(&ctx, eaeskey);
    memcpy(raop_buffer->aeskey, eaeskey, 16);
    memcpy(raop_buffer->aesiv, aesiv, RAOP_AESIV_LEN);
#ifdef DUMP_AUDIO
    if (file_keyiv != NULL) {
        fwrite(raop_buffer->aeskey, 16, 1, file_keyiv);
        fwrite(raop_buffer->aesiv, 16, 1, file_keyiv);
        fclose(file_keyiv);
    }
#endif
}

raop_buffer_t *
raop_buffer_init(logger_t *logger,
                 const unsigned char *aeskey,
                 const unsigned char *aesiv,
                 const unsigned char *ecdh_secret)
{
	raop_buffer_t *raop_buffer;
	int audio_buffer_size;
	assert(aeskey);
    assert(aesiv);
    assert(ecdh_secret);
	raop_buffer = calloc(1, sizeof(raop_buffer_t));
	if (!raop_buffer) {
		return NULL;
	}
    raop_buffer->logger = logger;

	/* Allocate bounded interleaved signed 16-bit PCM output buffers. */
	audio_buffer_size = RAOP_AUDIO_MAX_SAMPLES_PER_FRAME
		* RAOP_AUDIO_MAX_CHANNELS * sizeof(short);
	/* Mirroring audio is AAC-ELD; an audio SETUP may switch the format. */
	if (create_decoder(raop_buffer, RAOP_COMPRESSION_AAC_ELD, 0) < 0) {
        free(raop_buffer);
        return NULL;
    }
	raop_buffer->buffer_size = audio_buffer_size * RAOP_BUFFER_LENGTH;
	raop_buffer->buffer = malloc(raop_buffer->buffer_size);
	if (!raop_buffer->buffer) {
		destroy_decoders(raop_buffer);
		free(raop_buffer);
		return NULL;
	}
	for (int i=0; i<RAOP_BUFFER_LENGTH; i++) {
		raop_buffer_entry_t *entry = &raop_buffer->entries[i];
		entry->audio_buffer_size = audio_buffer_size;
		entry->audio_buffer_len = 0;
		entry->audio_buffer = (char *)raop_buffer->buffer+i*audio_buffer_size;
	}
    raop_buffer_init_key_iv(raop_buffer, aeskey, aesiv, ecdh_secret);
	/* Mark buffer as empty */
	raop_buffer->is_empty = 1;

	return raop_buffer;
}

void
raop_buffer_destroy(raop_buffer_t *raop_buffer)
{
	if (raop_buffer) {
		destroy_decoders(raop_buffer);
		free(raop_buffer->buffer);
		free(raop_buffer);
	}
#ifdef DUMP_AUDIO
    if (file_aac != NULL) {
        fclose(file_aac);
    }
    if (file_source != NULL) {
        fclose(file_source);
    }
    if (file_pcm != NULL) {
        fclose(file_pcm);
    }
#endif

}

static short
seqnum_cmp(unsigned short s1, unsigned short s2)
{
	return (s1 - s2);
}

short dithered_vol(int sample, int v) {
    int out = sample * v;
/*    if (v < 65536) {
        out = (out + rand_a) - rand_b;
    }*/
    return (short) (out >> 16);
}

int
stuff_buffer(short* input, short* output, int vol) {
    int i;
    int i2;
    int l;
    int stuffsamp = 480;
    int l2 = 0;
    int j = 0;
    for (i = 0; i < stuffsamp; i++) {
        i2 = j + 1;
        l = l2 + 1;
        output[j] = dithered_vol(input[l2], vol);
        j = i2 + 1;
        l2 = l + 1;
        output[i2] = dithered_vol(input[l], vol);
    }
    return 480;
}

//#define DUMP_AUDIO

#ifdef DUMP_AUDIO
static FILE* file_aac = NULL;
static FILE* file_source = NULL;
static FILE* file_keyiv = NULL;
static FILE* file_pcm = NULL;
#endif


int
raop_buffer_queue(raop_buffer_t *raop_buffer, unsigned char *data, unsigned short datalen, raop_callbacks_t *callbacks)
{
    assert(raop_buffer);
    int encryptedlen;
    raop_buffer_entry_t *entry;
#ifdef DUMP_AUDIO
    if (file_aac == NULL) {
        file_aac = fopen("demo-audio.aac", "wb");
        file_source = fopen("demo-audio.source", "wb");
        file_keyiv = fopen("demo-audio.keyiv", "wb");
        file_pcm = fopen("demo-audio.pcm", "wb");
    }
#endif

    /* Check packet data length is valid */
    if (datalen < 12 || datalen > RAOP_PACKET_LEN) {
        return -1;
    }
    unsigned short seqnum = (data[2] << 8) | data[3];
    if (datalen == 16 && data[12] == 0x0 && data[13] == 0x68 && data[14] == 0x34 && data[15] == 0x0) {
        return 0;
    }
    int payloadsize = datalen - 12;
#ifdef DUMP_AUDIO
    // unencrypted file
    if (file_source != NULL) {
        fwrite(&data[12], payloadsize, 1, file_source);
    }
#endif
    //logger_log(raop_buffer->logger, LOGGER_DEBUG, "seqnum = %d payloadsize = %d", seqnum, payloadsize);


	if (!raop_buffer->is_empty && seqnum_cmp(seqnum, raop_buffer->first_seqnum) < 0) {
		return 0;
	}
	/* Check that there is always space in the buffer, otherwise flush */
	if (seqnum_cmp(seqnum, raop_buffer->first_seqnum+RAOP_BUFFER_LENGTH) >= 0) {
		raop_buffer_flush(raop_buffer, seqnum);
	}
	entry = &raop_buffer->entries[seqnum % RAOP_BUFFER_LENGTH];
	if (entry->available && seqnum_cmp(entry->seqnum, seqnum) == 0) {
		/* Packet resend, we can safely ignore */
		return 0;
	}
    entry->flags = data[0];
    entry->type = data[1];
    entry->seqnum = seqnum;
    // pts starts from byte 4
    entry->timestamp = (data[4] << 24) | (data[5] << 16) |
                       (data[6] << 8) | data[7];
    entry->ssrc = (data[8] << 24) | (data[9] << 16) |
                  (data[10] << 8) | data[11];
    entry->available = 1;
	entry->audio_buffer_len = 0;
	entry->sample_rate = 0;
	entry->channels = 0;
	entry->bits_per_sample = 0;

    encryptedlen = payloadsize/16*16;
	/* FFmpeg bitstream readers require zeroed padding after compressed input. */
	unsigned char* packetbuf = malloc(payloadsize + AV_INPUT_BUFFER_PADDING_SIZE);
	if (!packetbuf) {
		entry->available = 0;
		return -1;
	}
	memset(packetbuf, 0, payloadsize + AV_INPUT_BUFFER_PADDING_SIZE);
	// needs to be initialized internally
    AES_CTX aes_ctx_audio;
	AES_set_key(&aes_ctx_audio, raop_buffer->aeskey, raop_buffer->aesiv, AES_MODE_128);
	AES_convert_key(&aes_ctx_audio);
    AES_cbc_decrypt(&aes_ctx_audio, &data[12], packetbuf, encryptedlen);
    memcpy(packetbuf+encryptedlen, &data[12+encryptedlen], payloadsize-encryptedlen);
#ifdef DUMP_AUDIO
    // decrypted file
    if (file_aac != NULL) {
        fwrite(packetbuf, payloadsize, 1, file_aac);
    }
#endif
	int ret = decode_packet(raop_buffer, packetbuf, payloadsize, entry);
	if (ret <= 0) {
		/* Preserve RTP sequence progression, but never expose stale or
		 * uninitialized PCM after a decode failure or delay. */
		entry->available = 0;
	}
#ifdef DUMP_AUDIO
    if (file_pcm != NULL) {
        fwrite(entry->audio_buffer, entry->audio_buffer_len, 1, file_pcm);
    }
#endif

	/* Update the raop_buffer seqnums */
	if (raop_buffer->is_empty) {
		raop_buffer->first_seqnum = seqnum;
		raop_buffer->last_seqnum = seqnum;
		raop_buffer->is_empty = 0;
	}
	if (seqnum_cmp(seqnum, raop_buffer->last_seqnum) > 0) {
		raop_buffer->last_seqnum = seqnum;
	}
	free(packetbuf);

    return 1;
}

const void *
raop_buffer_dequeue(raop_buffer_t *raop_buffer, int *length, unsigned int* pts, int no_resend,
	uint32_t* sample_rate, uint16_t* channels, uint16_t* bits_per_sample)
{
	short buflen;
	raop_buffer_entry_t *entry;

	/* Calculate number of entries in the current buffer */
	buflen = seqnum_cmp(raop_buffer->last_seqnum, raop_buffer->first_seqnum) + 1;

	/* Cannot dequeue from empty buffer */
	if (raop_buffer->is_empty || buflen <= 0) {
		return NULL;
	}

	/* Get the first buffer entry for inspection */
	entry = &raop_buffer->entries[raop_buffer->first_seqnum % RAOP_BUFFER_LENGTH];
	if (no_resend) {
		/* If we do no resends, always return the first entry */
	} else if (!entry->available) {
		/* Check how much we have space left in the buffer */
		if (buflen < 4) {  // Reduced from RAOP_BUFFER_LENGTH to start playback faster (~40ms vs 640ms)
			/* Return nothing and hope resend gets on time */
			return NULL;
		}
		/* Risk of buffer overrun, return empty buffer */
	}

	/* Update buffer and validate entry */
	raop_buffer->first_seqnum += 1;
	if (!entry->available) {
		/* Advance over gaps and failed decodes without synthesizing PCM with
		 * unknown format metadata. The caller skips this zero-length entry. */
		*length = 0;
		*pts = 0;
		*sample_rate = 0;
		*channels = 0;
		*bits_per_sample = 0;
		return entry->audio_buffer;
	}
	entry->available = 0;

	/* Return entry audio buffer */
	*length = entry->audio_buffer_len;
	*pts = entry->timestamp;
	*sample_rate = entry->sample_rate;
	*channels = entry->channels;
	*bits_per_sample = entry->bits_per_sample;

	entry->audio_buffer_len = 0;
	return entry->audio_buffer;
}

void
raop_buffer_handle_resends(raop_buffer_t *raop_buffer, raop_resend_cb_t resend_cb, void *opaque)
{
	raop_buffer_entry_t *entry;

	assert(raop_buffer);
	assert(resend_cb);

	if (seqnum_cmp(raop_buffer->first_seqnum, raop_buffer->last_seqnum) < 0) {
		int seqnum, count;

		for (seqnum=raop_buffer->first_seqnum; seqnum_cmp(seqnum, raop_buffer->last_seqnum)<0; seqnum++) {
			entry = &raop_buffer->entries[seqnum % RAOP_BUFFER_LENGTH];
			if (entry->available) {
				break;
			}
		}
		if (seqnum_cmp(seqnum, raop_buffer->first_seqnum) == 0) {
			return;
		}
		count = seqnum_cmp(seqnum, raop_buffer->first_seqnum);
		resend_cb(opaque, raop_buffer->first_seqnum, count);
	}
}

void
raop_buffer_flush(raop_buffer_t *raop_buffer, int next_seq)
{
	int i;
	assert(raop_buffer);
	for (i=0; i<RAOP_BUFFER_LENGTH; i++) {
		raop_buffer->entries[i].available = 0;
		raop_buffer->entries[i].audio_buffer_len = 0;
	}
	if (raop_buffer->decoder && raop_buffer->decoder->context) {
		avcodec_flush_buffers(raop_buffer->decoder->context);
	}
	if (next_seq < 0 || next_seq > 0xffff) {
		raop_buffer->is_empty = 1;
	} else {
		raop_buffer->first_seqnum = next_seq;
		raop_buffer->last_seqnum = next_seq-1;
	}
}
