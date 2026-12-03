#include "alac_decoder.h"

#include <new>
#include <string.h>

#include "alac/ALACBitUtilities.h"
#include "alac/ALACDecoder.h"

struct alac_decoder_s {
	ALACDecoder decoder;
	int channels;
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
	if (decoder->decoder.Init(cookie, sizeof(cookie)) != 0) {
		delete decoder;
		return NULL;
	}
	decoder->channels = channels;
	return decoder;
}

int alac_decoder_decode(alac_decoder_t *decoder, const unsigned char *packet, int packet_size,
	short *output, int output_samples)
{
	if (decoder == NULL || packet == NULL || packet_size <= 0 || output == NULL) {
		return -1;
	}
	/* Decode asks for a full frame of room; never let it write past output. */
	if ((int)decoder->decoder.mConfig.frameLength > output_samples) {
		return -1;
	}
	BitBuffer bits;
	BitBufferInit(&bits, const_cast<unsigned char *>(packet), (uint32_t)packet_size);
	uint32_t decoded = 0;
	if (decoder->decoder.Decode(&bits, reinterpret_cast<uint8_t *>(output),
		decoder->decoder.mConfig.frameLength, (uint32_t)decoder->channels, &decoded) != 0) {
		return -1;
	}
	return (int)decoded;
}

void alac_decoder_destroy(alac_decoder_t *decoder)
{
	delete decoder;
}
