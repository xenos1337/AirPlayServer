#include "h264_pcm.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
	unsigned char *data;
	int size;
	int capacity;
	unsigned int cache;
	int cached_bits;
	int failed;
} bit_writer_t;

static void
put_byte(bit_writer_t *writer, unsigned char value)
{
	if (writer->size >= writer->capacity) {
		writer->failed = 1;
		return;
	}
	writer->data[writer->size++] = value;
}

static void
put_bits(bit_writer_t *writer, unsigned int value, int count)
{
	int i;
	for (i = count - 1; i >= 0; i--) {
		writer->cache = (writer->cache << 1) | ((value >> i) & 1u);
		if (++writer->cached_bits == 8) {
			put_byte(writer, (unsigned char)writer->cache);
			writer->cache = 0;
			writer->cached_bits = 0;
		}
	}
}

static void
put_ue(bit_writer_t *writer, unsigned int value)
{
	unsigned int code = value + 1;
	unsigned int rest;
	int length = 0;
	for (rest = code; rest > 1; rest >>= 1) {
		length++;
	}
	put_bits(writer, 0, length);
	put_bits(writer, code, length + 1);
}

static void
put_se(bit_writer_t *writer, int value)
{
	put_ue(writer, value <= 0 ? (unsigned int)(-2 * value) : (unsigned int)(2 * value - 1));
}

static void
align_with_zeros(bit_writer_t *writer)
{
	while (writer->cached_bits != 0) {
		put_bits(writer, 0, 1);
	}
}

static void
put_trailing_bits(bit_writer_t *writer)
{
	put_bits(writer, 1, 1);
	align_with_zeros(writer);
}

/* Copies an RBSP behind a NAL header, inserting emulation prevention bytes. */
static int
write_nal(unsigned char *out, int capacity, unsigned char header, const bit_writer_t *rbsp)
{
	int size = 0;
	int zeros = 0;
	int i;

	if (rbsp->failed || capacity < 1) {
		return -1;
	}
	out[size++] = header;
	for (i = 0; i < rbsp->size; i++) {
		unsigned char value = rbsp->data[i];
		if (zeros >= 2 && value <= 3) {
			if (size >= capacity) {
				return -1;
			}
			out[size++] = 3;
			zeros = 0;
		}
		if (size >= capacity) {
			return -1;
		}
		out[size++] = value;
		zeros = value == 0 ? zeros + 1 : 0;
	}
	return size;
}

int
h264_pcm_write_sps(unsigned char *out, int capacity, int width, int height)
{
	unsigned char buffer[64];
	bit_writer_t writer = {buffer, 0, (int)sizeof(buffer), 0, 0, 0};
	const int mb_width = (width + 15) / 16;
	const int mb_height = (height + 15) / 16;
	const int crop_right = (mb_width * 16 - width) / 2;
	const int crop_bottom = (mb_height * 16 - height) / 2;

	if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) {
		return -1;
	}
	put_bits(&writer, 66, 8);    /* profile_idc: Baseline */
	put_bits(&writer, 0xC0, 8);  /* constraint_set0_flag, constraint_set1_flag */
	put_bits(&writer, 40, 8);    /* level_idc */
	put_ue(&writer, 0);          /* seq_parameter_set_id */
	put_ue(&writer, 0);          /* log2_max_frame_num_minus4 */
	put_ue(&writer, 2);          /* pic_order_cnt_type: output order is decode order */
	put_ue(&writer, 1);          /* max_num_ref_frames */
	put_bits(&writer, 0, 1);     /* gaps_in_frame_num_value_allowed_flag */
	put_ue(&writer, (unsigned int)(mb_width - 1));
	put_ue(&writer, (unsigned int)(mb_height - 1));
	put_bits(&writer, 1, 1);     /* frame_mbs_only_flag */
	put_bits(&writer, 1, 1);     /* direct_8x8_inference_flag */
	if (crop_right != 0 || crop_bottom != 0) {
		put_bits(&writer, 1, 1); /* frame_cropping_flag */
		put_ue(&writer, 0);
		put_ue(&writer, (unsigned int)crop_right);
		put_ue(&writer, 0);
		put_ue(&writer, (unsigned int)crop_bottom);
	} else {
		put_bits(&writer, 0, 1);
	}
	put_bits(&writer, 0, 1);     /* vui_parameters_present_flag */
	put_trailing_bits(&writer);
	return write_nal(out, capacity, 0x67, &writer);
}

int
h264_pcm_write_pps(unsigned char *out, int capacity)
{
	unsigned char buffer[16];
	bit_writer_t writer = {buffer, 0, (int)sizeof(buffer), 0, 0, 0};

	put_ue(&writer, 0);       /* pic_parameter_set_id */
	put_ue(&writer, 0);       /* seq_parameter_set_id */
	put_bits(&writer, 0, 1);  /* entropy_coding_mode_flag: CAVLC */
	put_bits(&writer, 0, 1);  /* bottom_field_pic_order_in_frame_present_flag */
	put_ue(&writer, 0);       /* num_slice_groups_minus1 */
	put_ue(&writer, 0);       /* num_ref_idx_l0_default_active_minus1 */
	put_ue(&writer, 0);       /* num_ref_idx_l1_default_active_minus1 */
	put_bits(&writer, 0, 1);  /* weighted_pred_flag */
	put_bits(&writer, 0, 2);  /* weighted_bipred_idc */
	put_se(&writer, 0);       /* pic_init_qp_minus26 */
	put_se(&writer, 0);       /* pic_init_qs_minus26 */
	put_se(&writer, 0);       /* chroma_qp_index_offset */
	put_bits(&writer, 1, 1);  /* deblocking_filter_control_present_flag */
	put_bits(&writer, 0, 1);  /* constrained_intra_pred_flag */
	put_bits(&writer, 0, 1);  /* redundant_pic_cnt_present_flag */
	put_trailing_bits(&writer);
	return write_nal(out, capacity, 0x68, &writer);
}

int
h264_pcm_idr_capacity(int width, int height)
{
	const int macroblocks = ((width + 15) / 16) * ((height + 15) / 16);
	/* 386 bytes per macroblock, a short header, and room for the emulation
	 * prevention bytes a worst-case payload needs. */
	return (macroblocks * 386 + 32) * 3 / 2;
}

static unsigned char
sample_at(const unsigned char *plane, int plane_width, int plane_height, int x, int y)
{
	/* Outside the visible picture the value does not matter; repeat the edge. */
	if (x >= plane_width) {
		x = plane_width - 1;
	}
	if (y >= plane_height) {
		y = plane_height - 1;
	}
	return plane[y * plane_width + x];
}

int
h264_pcm_write_idr(unsigned char *out, int capacity, int width, int height,
	const unsigned char *y, const unsigned char *u, const unsigned char *v, unsigned int idr_id)
{
	const int mb_width = (width + 15) / 16;
	const int mb_height = (height + 15) / 16;
	const int rbsp_capacity = mb_width * mb_height * 386 + 32;
	bit_writer_t writer = {NULL, 0, rbsp_capacity, 0, 0, 0};
	int mb_x, mb_y, x, row;
	int size;

	if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) {
		return -1;
	}
	writer.data = malloc((size_t)rbsp_capacity);
	if (!writer.data) {
		return -1;
	}
	put_ue(&writer, 0);       /* first_mb_in_slice */
	put_ue(&writer, 7);       /* slice_type: I, and every slice of the picture is */
	put_ue(&writer, 0);       /* pic_parameter_set_id */
	put_bits(&writer, 0, 4);  /* frame_num */
	put_ue(&writer, idr_id);  /* idr_pic_id */
	put_bits(&writer, 0, 1);  /* no_output_of_prior_pics_flag */
	put_bits(&writer, 0, 1);  /* long_term_reference_flag */
	put_se(&writer, 0);       /* slice_qp_delta */
	put_ue(&writer, 1);       /* disable_deblocking_filter_idc: off */

	for (mb_y = 0; mb_y < mb_height; mb_y++) {
		for (mb_x = 0; mb_x < mb_width; mb_x++) {
			put_ue(&writer, 25);  /* mb_type: I_PCM */
			align_with_zeros(&writer);
			for (row = 0; row < 16; row++) {
				for (x = 0; x < 16; x++) {
					put_byte(&writer, sample_at(y, width, height, mb_x * 16 + x, mb_y * 16 + row));
				}
			}
			for (row = 0; row < 8; row++) {
				for (x = 0; x < 8; x++) {
					put_byte(&writer, sample_at(u, width / 2, height / 2, mb_x * 8 + x, mb_y * 8 + row));
				}
			}
			for (row = 0; row < 8; row++) {
				for (x = 0; x < 8; x++) {
					put_byte(&writer, sample_at(v, width / 2, height / 2, mb_x * 8 + x, mb_y * 8 + row));
				}
			}
		}
	}
	put_trailing_bits(&writer);
	size = write_nal(out, capacity, 0x65, &writer);
	free(writer.data);
	return size;
}
