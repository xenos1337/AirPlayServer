#ifndef H264_PCM_H
#define H264_PCM_H

#ifdef __cplusplus
extern "C" {
#endif

/* Writes H.264 Baseline NAL units for intra-only pictures made of I_PCM
 * macroblocks, so a decoder reproduces the input samples exactly. Width and
 * height are the visible size and must be even; the coded size is rounded up
 * to whole macroblocks and cropped. Every function returns the NAL size in
 * bytes (header byte included, emulation prevention applied, no start code),
 * or -1 if it does not fit. */
int h264_pcm_write_sps(unsigned char *out, int capacity, int width, int height);
int h264_pcm_write_pps(unsigned char *out, int capacity);

/* y is width x height, u and v are (width / 2) x (height / 2). Sample values
 * must be 1..255: H.264 does not allow 0 in PCM samples. */
int h264_pcm_write_idr(unsigned char *out, int capacity, int width, int height,
	const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned int idr_id);

/* Upper bound of h264_pcm_write_idr for a picture of this size. */
int h264_pcm_idr_capacity(int width, int height);

#ifdef __cplusplus
}
#endif

#endif
