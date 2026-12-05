#ifndef FAKE_SENDER_H
#define FAKE_SENDER_H

#ifdef __cplusplus
extern "C" {
#endif

/* A loopback AirPlay sender for tests. It speaks the same control, mirror and
 * audio protocol as an Apple device, using the library's own primitives for
 * the client side of pairing and for encryption. */
typedef struct fake_sender_s fake_sender_t;

typedef struct {
	int status;           /* RTSP status code; 0 if the connection broke */
	unsigned char *body;  /* malloc'ed, NULL without a body */
	int body_length;
} fake_response_t;

void fake_response_free(fake_response_t *response);

/* Opens a control connection to 127.0.0.1:control_port. NULL on failure. */
fake_sender_t *fake_sender_create(unsigned short control_port, const char *name, const char *device_id);
void fake_sender_destroy(fake_sender_t *sender);

/* Sends one request on the control connection and waits for the response.
 * Returns the status code, 0 if the connection broke. response may be NULL. */
int fake_sender_request(fake_sender_t *sender, const char *method, const char *url,
	const char *content_type, const void *body, int body_length, fake_response_t *response);
/* Sends raw bytes on the control connection without waiting for anything. */
int fake_sender_send_control_bytes(fake_sender_t *sender, const void *data, int length);
/* 1 once the receiver has closed the control connection, 0 if it is still
 * open after timeout_ms. */
int fake_sender_wait_closed(fake_sender_t *sender, int timeout_ms);

/* pair-setup, pair-verify and fp-setup. Returns 0 on success. */
int fake_sender_pair(fake_sender_t *sender);
/* The session SETUP (keys and sender details). Returns the status code. */
int fake_sender_setup_session(fake_sender_t *sender);
/* The mirror stream SETUP; on 200 also connects the data socket. */
int fake_sender_setup_mirror(fake_sender_t *sender);
/* The audio stream SETUP with compression type ct (1 PCM, 2 ALAC, ...). */
int fake_sender_setup_audio(fake_sender_t *sender, int compression, int samples_per_frame);
/* TEARDOWN of one stream type (110 or 96), or of the session when 0. */
int fake_sender_teardown(fake_sender_t *sender, int stream_type);

/* Closes and reopens the mirror data connection, as senders do on a pause. */
int fake_sender_reconnect_mirror(fake_sender_t *sender);
void fake_sender_close_mirror(fake_sender_t *sender);

/* Mirror stream packets. Each returns 0 on success. */
int fake_sender_send_codec(fake_sender_t *sender, int width, int height);
int fake_sender_send_picture(fake_sender_t *sender, int width, int height,
	const unsigned char *y, const unsigned char *u, const unsigned char *v);
int fake_sender_send_pause(fake_sender_t *sender, int paused);
/* Any packet: a 128-byte header whose size field is filled in here, and a
 * payload that is encrypted with the stream key when encrypt is set. */
int fake_sender_send_mirror_packet(fake_sender_t *sender, const unsigned char header[128],
	const unsigned char *payload, int payload_length, int encrypt);

/* Audio packets. samples is interleaved stereo. */
int fake_sender_send_alac(fake_sender_t *sender, const short *samples, int sample_count,
	int declared_sample_count);
int fake_sender_send_pcm(fake_sender_t *sender, const short *samples, int sample_count);
/* One RTP packet with this payload, encrypted like audio when encrypt is set. */
int fake_sender_send_audio_payload(fake_sender_t *sender, const unsigned char *payload,
	int payload_length, int encrypt);

#ifdef __cplusplus
}
#endif

#endif
