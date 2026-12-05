#ifndef ALAC_DECODER_H
#define ALAC_DECODER_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct alac_decoder_s alac_decoder_t;

/* AirPlay sends 16-bit ALAC with the encoder defaults (pb 40, mb 10, kb 14).
 * Returns NULL for a frame length or channel count that is out of range. */
alac_decoder_t *alac_decoder_create(int frame_length, int sample_rate, int channels);

/* Decodes one packet to interleaved signed 16-bit PCM. output must hold
 * output_samples samples per channel and at least one frame. Returns the
 * number of samples per channel, or -1 on error. */
int alac_decoder_decode(alac_decoder_t *decoder, const unsigned char *packet, int packet_size,
	short *output, int output_samples);

void alac_decoder_destroy(alac_decoder_t *decoder);

#ifdef __cplusplus
}
#endif

#endif
