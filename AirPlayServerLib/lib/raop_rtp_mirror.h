//
// Created by Administrator on 2019/1/29/029.
//

#ifndef RAOP_RTP_MIRROR_H
#define RAOP_RTP_MIRROR_H

#include <stdint.h>
#include "raop.h"
#include "raop_rtp.h"
#include "logger.h"

typedef struct raop_rtp_mirror_s raop_rtp_mirror_t;

raop_rtp_mirror_t *raop_rtp_mirror_init(logger_t *logger, raop_callbacks_t *callbacks, const unsigned char *remote, int remotelen,
	const char* remoteName, const char* remoteDeviceId,
	const unsigned char* aeskey, const unsigned char* ecdh_secret, unsigned short timing_rport);
void raop_rtp_mirror_set_lost_callback(raop_rtp_mirror_t *raop_rtp_mirror, raop_stream_lost_cb_t callback, void *opaque);
/* Derives the stream key from streamConnectionID and starts listening for the
 * sender's data connection. Returns 0 on success and -1 if the stream already
 * runs or its sockets or threads could not be created. */
int raop_rtp_mirror_start(raop_rtp_mirror_t *raop_rtp_mirror, uint64_t streamConnectionID,
	unsigned short *mirror_timing_lport, unsigned short *mirror_data_lport);
int raop_rtp_mirror_is_running(raop_rtp_mirror_t *raop_rtp_mirror);

/* Stop and destroy may only be called from the control thread. */
void raop_rtp_mirror_stop(raop_rtp_mirror_t *raop_rtp_mirror);
void raop_rtp_mirror_destroy(raop_rtp_mirror_t *raop_rtp_mirror);
#endif //RAOP_RTP_MIRROR_H
