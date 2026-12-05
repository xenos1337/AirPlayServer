#include "alac_decoder.h"

#include <new>
#include <stdlib.h>
#include <string.h>

#include "alac/ALACBitUtilities.h"
#include "alac/ALACDecoder.h"

/* The decoder reads the header of an element (up to 137 bytes) before it
 * checks how much input is left, and its bit reader looks a few bytes ahead.
 * Packets are therefore decoded from a copy with this much zeroed room behind
 * them. */
#define ALAC_INPUT_PADDING 256
/* AirPlay uses frames of 352 and 4096 samples. */
#define ALAC_MAX_FRAME_LENGTH 8192
#define ALAC_MAX_CHANNELS 2

struct alac_decoder_s {
	ALACDecoder decoder;
	int channels;
	unsigned char *input;
	size_t input_capacity;
};

static void put_be16(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

static void put_be32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

alac_decoder_t *alac_decoder_create(int frame_length, int sample_rate, int channels)
{
	if (frame_length <= 0 || frame_length > ALAC_MAX_FRAME_LENGTH || sample_rate <= 0 ||
		channels <= 0 || channels > ALAC_MAX_CHANNELS) {
		return NULL;
	}

	/* ALACSpecificConfig, big-endian, as stored in an MP4 'alac' atom. */
	unsigned char cookie[24] = {0};
	put_be32(cookie, (unsigned int)frame_length);
	cookie[4] = 0;      /* compatibleVersion */
	cookie[5] = 16;     /* bitDepth */
	cookie[6] = 40;     /* pb */
	cookie[7] = 10;     /* mb */
	cookie[8] = 14;     /* kb */
	cookie[9] = (unsigned char)channels;
	put_be16(cookie + 10, 255);  /* maxRun */
	put_be32(cookie + 12, 0);    /* maxFrameBytes */
	put_be32(cookie + 16, 0);    /* avgBitRate */
	put_be32(cookie + 20, (unsigned int)sample_rate);

	alac_decoder_t *decoder = new (std::nothrow) alac_decoder_t;
	if (decoder == NULL) {
		return NULL;
	}
	decoder->channels = channels;
	decoder->input = NULL;
	decoder->input_capacity = 0;
	if (decoder->decoder.Init(cookie, sizeof(cookie)) != 0) {
		delete decoder;
		return NULL;
	}
	return decoder;
}

int alac_decoder_decode(alac_decoder_t *decoder, const unsigned char *packet, int packet_size,
	short *output, int output_samples)
{
	if (decoder == NULL || packet == NULL || packet_size <= 0 || output == NULL || output_samples <= 0) {
		return -1;
	}
	/* Decode writes up to a full frame; never let it write past output. */
	const uint32_t frame_length = decoder->decoder.mConfig.frameLength;
	if (frame_length > (uint32_t)output_samples) {
		return -1;
	}

	const size_t needed = (size_t)packet_size + ALAC_INPUT_PADDING;
	if (needed > decoder->input_capacity) {
		unsigned char *input = static_cast<unsigned char *>(realloc(decoder->input, needed));
		if (input == NULL) {
			return -1;
		}
		decoder->input = input;
		decoder->input_capacity = needed;
	}
	memcpy(decoder->input, packet, (size_t)packet_size);
	memset(decoder->input + packet_size, 0, ALAC_INPUT_PADDING);
	/* A frame without an audio element leaves the output untouched. */
	memset(output, 0, (size_t)frame_length * (size_t)decoder->channels * sizeof(short));

	BitBuffer bits;
	BitBufferInit(&bits, decoder->input, (uint32_t)packet_size);
	uint32_t decoded = 0;
	if (decoder->decoder.Decode(&bits, reinterpret_cast<uint8_t *>(output),
		frame_length, (uint32_t)decoder->channels, &decoded) != 0 || decoded > frame_length) {
		return -1;
	}
	return (int)decoded;
}

void alac_decoder_destroy(alac_decoder_t *decoder)
{
	if (decoder != NULL) {
		free(decoder->input);
		delete decoder;
	}
}
