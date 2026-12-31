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

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <assert.h>
#include <errno.h>

#include "raop_rtp.h"
#include "raop.h"
#include "raop_buffer.h"
#include "netutils.h"
#include "compat.h"
#include "logger.h"
#include "byteutils.h"
#include "stream.h"

#define NO_FLUSH (-42)

/* How long the audio thread waits for a packet before it looks at pending
 * volume, metadata and flush requests and at the running flag. */
#define AUDIO_POLL_INTERVAL_MS 10
#define AUDIO_TIMING_RESPONSE_TIMEOUT_MS 1000
#define AUDIO_TIMING_PROBE_INTERVAL_MS 1000
/* The timing thread waits for a reply in slices so that a stop is not held
 * up by a sender that no longer answers. */
#define AUDIO_TIMING_POLL_INTERVAL_MS 50

struct raop_rtp_s {
    logger_t *logger;
    raop_callbacks_t callbacks;
    raop_stream_lost_cb_t lost_callback;
    void *lost_opaque;

    raop_buffer_t *buffer;

    /* Remote address as sockaddr */
    struct sockaddr_storage remote_saddr;
    socklen_t remote_saddr_len;
    char remoteName[128];
    char remoteDeviceId[128];

    /* MUTEX LOCKED VARIABLES START */
    /* These variables only edited mutex locked */
    int running;
    int joined;

    float volume;
    int volume_changed;
    unsigned char *metadata;
    int metadata_len;
    unsigned char *coverart;
    int coverart_len;
    char *dacp_id;
    char *active_remote_header;
    unsigned int progress_start;
    unsigned int progress_curr;
    unsigned int progress_end;
    int progress_changed;

    int flush;
    thread_handle_t thread;
    thread_handle_t thread_time;
    mutex_handle_t run_mutex;
    mutex_handle_t time_mutex;
    cond_handle_t time_cond;
    /* MUTEX LOCKED VARIABLES END */

    /* Remote control and timing ports */
    unsigned short control_rport;
    unsigned short timing_rport;

    /* Sockets for control, timing and data */
    socket_handle_t csock, tsock, dsock;

    /* Local control, timing and data ports */
    unsigned short control_lport;
    unsigned short timing_lport;
    unsigned short data_lport;
};

static int
raop_rtp_parse_remote(raop_rtp_t *raop_rtp, const unsigned char *remote, int remotelen)
{
    char current[25];
    int ret;
    assert(raop_rtp);
    /* The receiver only listens on IPv4. */
    if (remotelen != 4) {
        return -1;
    }
    snprintf(current, sizeof(current), "%d.%d.%d.%d", remote[0], remote[1], remote[2], remote[3]);
    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp_parse_remote ip = %s", current);
    ret = netutils_parse_address(AF_INET, current,
                                 &raop_rtp->remote_saddr,
                                 sizeof(raop_rtp->remote_saddr));
    if (ret < 0) {
        return -1;
    }
    raop_rtp->remote_saddr_len = ret;
    return 0;
}

raop_rtp_t *
raop_rtp_init(logger_t *logger, raop_callbacks_t *callbacks, const unsigned char *remote, int remotelen,
        	  const char* remoteName, const char* remoteDeviceId,
              const unsigned char *aeskey, const unsigned char *aesiv, const unsigned char *ecdh_secret, unsigned short timing_rport)
{
    raop_rtp_t *raop_rtp;

    assert(logger);
    assert(callbacks);

    raop_rtp = calloc(1, sizeof(raop_rtp_t));
    if (!raop_rtp) {
        return NULL;
    }
    raop_rtp->logger = logger;
    raop_rtp->timing_rport = timing_rport;
    raop_rtp->csock = raop_rtp->tsock = raop_rtp->dsock = SOCKET_HANDLE_INVALID;

    memcpy(&raop_rtp->callbacks, callbacks, sizeof(raop_callbacks_t));
    raop_rtp->buffer = raop_buffer_init(logger, aeskey, aesiv, ecdh_secret);
    if (!raop_rtp->buffer) {
        free(raop_rtp);
        return NULL;
    }
    if (raop_rtp_parse_remote(raop_rtp, remote, remotelen) < 0) {
		raop_buffer_destroy(raop_rtp->buffer);
		free(raop_rtp);
		return NULL;
	}
    if (remoteName != NULL) {
        strncpy(raop_rtp->remoteName, remoteName, sizeof(raop_rtp->remoteName) - 1);
    }
	if (remoteDeviceId != NULL) {
		strncpy(raop_rtp->remoteDeviceId, remoteDeviceId, sizeof(raop_rtp->remoteDeviceId) - 1);
	}

    raop_rtp->running = 0;
    raop_rtp->joined = 1;
    raop_rtp->flush = NO_FLUSH;

    MUTEX_CREATE(raop_rtp->run_mutex);
    MUTEX_CREATE(raop_rtp->time_mutex);
    COND_CREATE(raop_rtp->time_cond);
    return raop_rtp;
}

void
raop_rtp_set_lost_callback(raop_rtp_t *raop_rtp, raop_stream_lost_cb_t callback, void *opaque)
{
    assert(raop_rtp);
    raop_rtp->lost_callback = callback;
    raop_rtp->lost_opaque = opaque;
}

void
raop_rtp_destroy(raop_rtp_t *raop_rtp)
{
    if (raop_rtp) {
        raop_rtp_stop(raop_rtp);
        MUTEX_DESTROY(raop_rtp->run_mutex);
        MUTEX_DESTROY(raop_rtp->time_mutex);
        COND_DESTROY(raop_rtp->time_cond);
        raop_buffer_destroy(raop_rtp->buffer);
        free(raop_rtp->metadata);
        free(raop_rtp->coverart);
        free(raop_rtp->dacp_id);
        free(raop_rtp->active_remote_header);
        free(raop_rtp);
    }
}

static void
raop_rtp_close_sockets(raop_rtp_t *raop_rtp)
{
    if (raop_rtp->csock != SOCKET_HANDLE_INVALID) {
        closesocket(raop_rtp->csock);
        raop_rtp->csock = SOCKET_HANDLE_INVALID;
    }
    if (raop_rtp->tsock != SOCKET_HANDLE_INVALID) {
        closesocket(raop_rtp->tsock);
        raop_rtp->tsock = SOCKET_HANDLE_INVALID;
    }
    if (raop_rtp->dsock != SOCKET_HANDLE_INVALID) {
        closesocket(raop_rtp->dsock);
        raop_rtp->dsock = SOCKET_HANDLE_INVALID;
    }
}

static int
raop_rtp_init_sockets(raop_rtp_t *raop_rtp)
{
    unsigned short cport = 0, tport = 0, dport = 0;

    assert(raop_rtp);

    raop_rtp->csock = netutils_init_socket(&cport, 0, 1);
    raop_rtp->tsock = netutils_init_socket(&tport, 0, 1);
    raop_rtp->dsock = netutils_init_socket(&dport, 0, 1);

    if (raop_rtp->csock == SOCKET_HANDLE_INVALID || raop_rtp->tsock == SOCKET_HANDLE_INVALID ||
        raop_rtp->dsock == SOCKET_HANDLE_INVALID) {
        raop_rtp_close_sockets(raop_rtp);
        return -1;
    }

    /* Set port values */
    raop_rtp->control_lport = cport;
    raop_rtp->timing_lport = tport;
    raop_rtp->data_lport = dport;
    return 0;
}

static int
raop_rtp_process_events(raop_rtp_t *raop_rtp, void *cb_data)
{
    int flush;
    float volume;
    int volume_changed;
    unsigned char *metadata;
    int metadata_len;
    unsigned char *coverart;
    int coverart_len;
    char *dacp_id;
    char *active_remote_header;
    unsigned int progress_start;
    unsigned int progress_curr;
    unsigned int progress_end;
    int progress_changed;

    assert(raop_rtp);

    MUTEX_LOCK(raop_rtp->run_mutex);
    if (!raop_rtp->running) {
        MUTEX_UNLOCK(raop_rtp->run_mutex);
        return 1;
    }

    /* Read the volume level */
    volume = raop_rtp->volume;
    volume_changed = raop_rtp->volume_changed;
    raop_rtp->volume_changed = 0;

    /* Read the flush value */
    flush = raop_rtp->flush;
    raop_rtp->flush = NO_FLUSH;

    /* Read the metadata */
    metadata = raop_rtp->metadata;
    metadata_len = raop_rtp->metadata_len;
    raop_rtp->metadata = NULL;
    raop_rtp->metadata_len = 0;

    /* Read the coverart */
    coverart = raop_rtp->coverart;
    coverart_len = raop_rtp->coverart_len;
    raop_rtp->coverart = NULL;
    raop_rtp->coverart_len = 0;

    /* Read DACP remote control data */
    dacp_id = raop_rtp->dacp_id;
    active_remote_header = raop_rtp->active_remote_header;
    raop_rtp->dacp_id = NULL;
    raop_rtp->active_remote_header = NULL;

    /* Read the progress values */
    progress_start = raop_rtp->progress_start;
    progress_curr = raop_rtp->progress_curr;
    progress_end = raop_rtp->progress_end;
    progress_changed = raop_rtp->progress_changed;
    raop_rtp->progress_changed = 0;

    MUTEX_UNLOCK(raop_rtp->run_mutex);

    /* Call set_volume callback if changed */
    if (volume_changed) {
        if (raop_rtp->callbacks.audio_set_volume) {
            raop_rtp->callbacks.audio_set_volume(raop_rtp->callbacks.cls, cb_data, volume, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        }
    }

    /* Handle flush if requested */
    if (flush != NO_FLUSH) {
        raop_buffer_flush(raop_rtp->buffer, flush);
        if (raop_rtp->callbacks.audio_flush) {
            raop_rtp->callbacks.audio_flush(raop_rtp->callbacks.cls, cb_data, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        }
    }

    if (metadata != NULL) {
        if (raop_rtp->callbacks.audio_set_metadata) {
            raop_rtp->callbacks.audio_set_metadata(raop_rtp->callbacks.cls, cb_data, metadata, metadata_len, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        }
        free(metadata);
    }

    if (coverart != NULL) {
        if (raop_rtp->callbacks.audio_set_coverart) {
            raop_rtp->callbacks.audio_set_coverart(raop_rtp->callbacks.cls, cb_data, coverart, coverart_len, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        }
        free(coverart);
    }
    if (dacp_id && active_remote_header) {
        if (raop_rtp->callbacks.audio_remote_control_id) {
            raop_rtp->callbacks.audio_remote_control_id(raop_rtp->callbacks.cls, dacp_id, active_remote_header, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        }
    }
    free(dacp_id);
    free(active_remote_header);

    if (progress_changed) {
        if (raop_rtp->callbacks.audio_set_progress) {
            raop_rtp->callbacks.audio_set_progress(raop_rtp->callbacks.cls, cb_data, progress_start, progress_curr, progress_end, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        }
    }
    return 0;
}

int
raop_rtp_is_running(raop_rtp_t *raop_rtp)
{
    int running;

    assert(raop_rtp);

    MUTEX_LOCK(raop_rtp->run_mutex);
    running = raop_rtp->running;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
    return running;
}

/* Waits for a datagram on the timing socket. Returns 1 if one can be read. */
static int
raop_rtp_wait_timing_reply(raop_rtp_t *raop_rtp)
{
    int waited;

    for (waited = 0; waited < AUDIO_TIMING_RESPONSE_TIMEOUT_MS; waited += AUDIO_TIMING_POLL_INTERVAL_MS) {
        fd_set rfds;
        struct timeval tv;
        int ret;

        if (!raop_rtp_is_running(raop_rtp)) {
            return 0;
        }
        FD_ZERO(&rfds);
        FD_SET(raop_rtp->tsock, &rfds);
        tv.tv_sec = 0;
        tv.tv_usec = AUDIO_TIMING_POLL_INTERVAL_MS * 1000;
        ret = select((int)(raop_rtp->tsock + 1), &rfds, NULL, NULL, &tv);
        if (ret != 0) {
            return ret > 0;
        }
    }
    return 0;
}

static THREAD_RETVAL
raop_rtp_thread_time(void *arg)
{
    raop_rtp_t *raop_rtp = arg;
    assert(raop_rtp);
    struct sockaddr_storage saddr;
    socklen_t saddrlen;
    unsigned char packet[128];
    int packetlen;
    unsigned char time[32]={0x80,0xd2,0x00,0x07,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00
            ,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00
    };
    uint64_t base = now_us();
    uint64_t rec_pts = 0;
    /* The audio thread compares addresses in remote_saddr, so the port for
     * timing requests goes into a copy. */
    struct sockaddr_storage timing_saddr = raop_rtp->remote_saddr;
    ((struct sockaddr_in *)&timing_saddr)->sin_port = htons(raop_rtp->timing_rport);

    while (raop_rtp_is_running(raop_rtp)) {
        uint64_t send_time = now_us() - base + rec_pts;

        byteutils_put_timeStamp(time, 24, send_time);
        sendto(raop_rtp->tsock, (char *)time, sizeof(time), 0, (struct sockaddr *) &timing_saddr, raop_rtp->remote_saddr_len);

        if (raop_rtp_wait_timing_reply(raop_rtp)) {
            saddrlen = sizeof(saddr);
            packetlen = recvfrom(raop_rtp->tsock, (char *)packet, sizeof(packet), 0,
                                 (struct sockaddr *)&saddr, &saddrlen);
            if (packetlen >= 32 && netutils_same_address(&saddr, &raop_rtp->remote_saddr)) {
                rec_pts = byteutils_read_timeStamp(packet, 16);
            }
        }

        MUTEX_LOCK(raop_rtp->time_mutex);
        cond_wait_ms(&raop_rtp->time_cond, &raop_rtp->time_mutex, AUDIO_TIMING_PROBE_INTERVAL_MS);
        MUTEX_UNLOCK(raop_rtp->time_mutex);
    }

    logger_log(raop_rtp->logger, LOGGER_INFO, "Exiting UDP raop_rtp_thread_time thread");
    return 0;
}

/* Hands the queued audio on as PCM. Returns how many packets it handed on. */
static unsigned int
raop_rtp_decode_queued(raop_rtp_t *raop_rtp)
{
    unsigned int delivered = 0;

    while (1) {
        const void *audiobuf;
        /* The dequeue API leaves format outputs untouched for a missing
         * packet. Reset them before every call so a gap cannot inherit the
         * previous packet's PCM description. */
        int audiobuflen = 0;
        unsigned int pts = 0;
        uint32_t sample_rate = 0;
        uint16_t channels = 0;
        uint16_t bits_per_sample = 0;
        pcm_data_struct pcm_data;

        audiobuf = raop_buffer_dequeue(raop_rtp->buffer, &audiobuflen, &pts, &sample_rate, &channels, &bits_per_sample);
        if (!audiobuf) {
            break;
        }
        if (audiobuflen <= 0 || sample_rate < 8000 || sample_rate > 192000
            || channels == 0 || channels > 2 || bits_per_sample != 16
            || audiobuflen % (channels * 2) != 0) {
            /* Missing RTP packets and failed decodes have no format. Never
             * publish those buffers as PCM. */
            continue;
        }
        pcm_data.data_len = audiobuflen;
        pcm_data.data = (unsigned short *)audiobuf;
        pcm_data.pts = pts;
        pcm_data.sample_rate = sample_rate;
        pcm_data.channels = channels;
        pcm_data.bits_per_sample = bits_per_sample;
        raop_rtp->callbacks.audio_process(raop_rtp->callbacks.cls, &pcm_data, raop_rtp->remoteName, raop_rtp->remoteDeviceId);
        delivered++;
    }
    return delivered;
}

static THREAD_RETVAL
raop_rtp_thread_udp(void *arg)
{
    raop_rtp_t *raop_rtp = arg;
    unsigned char *packet;
    int packetlen;
    struct sockaddr_storage saddr;
    socklen_t saddrlen;
    int lost = 0;
    /* What reached this stream, logged when it ends: a stream that plays
     * nothing shows whether the sender sent no audio or audio that was lost
     * here. */
    unsigned int data_packets = 0, short_packets = 0, other_host_packets = 0;
    unsigned int invalid_packets = 0, control_packets = 0, resent_packets = 0;
    unsigned int decoded_packets = 0, no_data_packets = 0;
    assert(raop_rtp);

    packet = malloc(RAOP_PACKET_LEN);
    if (!packet) {
        lost = 1;
    }

    while (!lost) {
        fd_set rfds;
        struct timeval tv;
        socket_handle_t nfds;
        int ret;

        /* Check if we are still running and process callbacks */
        if (raop_rtp_process_events(raop_rtp, NULL)) {
            break;
        }

        tv.tv_sec = 0;
        tv.tv_usec = AUDIO_POLL_INTERVAL_MS * 1000;

        /* Get the correct nfds value */
        nfds = raop_rtp->csock;
        if (raop_rtp->dsock > nfds)
            nfds = raop_rtp->dsock;

        /* Set rfds and call select */
        FD_ZERO(&rfds);
        FD_SET(raop_rtp->csock, &rfds);
        FD_SET(raop_rtp->dsock, &rfds);

        ret = select((int)(nfds+1), &rfds, NULL, NULL, &tv);
        if (ret == 0) {
            /* Timeout happened */
            continue;
        } else if (ret == -1) {
            logger_log(raop_rtp->logger, LOGGER_ERR, "Audio socket select failed: %d", SOCKET_GET_ERROR());
            lost = 1;
            break;
        }

        if (FD_ISSET(raop_rtp->csock, &rfds)) {
            saddrlen = sizeof(saddr);
            packetlen = recvfrom(raop_rtp->csock, (char *)packet, RAOP_PACKET_LEN, 0,
                                 (struct sockaddr *)&saddr, &saddrlen);
            if (packetlen > 0) {
                control_packets++;
            }
            /* A retransmitted audio packet behind a four byte header. */
            if (packetlen > 4 + 12 && netutils_same_address(&saddr, &raop_rtp->remote_saddr)
                && (packet[1] & ~0x80) == 0x56) {
                resent_packets++;
                if (raop_buffer_queue(raop_rtp->buffer, packet+4, (unsigned short)(packetlen-4), &raop_rtp->callbacks) < 0) {
                    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp_thread_udp dropped invalid resent packet, packetlen = %d", packetlen);
                }
            }
        }
        if (FD_ISSET(raop_rtp->dsock, &rfds)) {
            saddrlen = sizeof(saddr);
            packetlen = recvfrom(raop_rtp->dsock, (char *)packet, RAOP_PACKET_LEN, 0,
                                 (struct sockaddr *)&saddr, &saddrlen);

            /* A 12-byte packet contains only the RTP header. Senders use it
             * as a no-data marker while changing routes. Packets from any
             * other host than the session's sender are not audio. */
            if (packetlen > 0 && !netutils_same_address(&saddr, &raop_rtp->remote_saddr)) {
                other_host_packets++;
            } else if (packetlen > 12) {
                if (data_packets++ == 0) {
                    logger_log(raop_rtp->logger, LOGGER_INFO, "First audio packet of the stream: %d bytes", packetlen);
                }
                if (raop_buffer_is_no_data_marker(packet, packetlen)) {
                    no_data_packets++;
                }
                if (raop_buffer_queue(raop_rtp->buffer, packet, (unsigned short)packetlen, &raop_rtp->callbacks) < 0) {
                    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp_thread_udp dropped invalid audio packet, packetlen = %d", packetlen);
                    invalid_packets++;
                    continue;
                }
                decoded_packets += raop_rtp_decode_queued(raop_rtp);
            } else if (packetlen >= 0) {
                short_packets++;
            }
        }
    }
    free(packet);
    logger_log(raop_rtp->logger, LOGGER_INFO,
        "Audio stream ended: %u data packets (%u no-data markers, %u invalid, %u decoded), %u of 12 bytes or less, "
        "%u from other hosts, %u control packets (%u resent)",
        data_packets, no_data_packets, invalid_packets, decoded_packets, short_packets,
        other_host_packets, control_packets, resent_packets);
    logger_log(raop_rtp->logger, LOGGER_INFO, "Exiting UDP raop_rtp_thread_udp thread");
    if (lost && raop_rtp->lost_callback) {
        raop_rtp->lost_callback(raop_rtp->lost_opaque);
    }
    return 0;
}

int
raop_rtp_start_audio(raop_rtp_t *raop_rtp, unsigned short control_rport,
                     unsigned short *control_lport, unsigned short *timing_lport, unsigned short *data_lport)
{
    assert(raop_rtp);

    logger_log(raop_rtp->logger, LOGGER_INFO, "raop_rtp_start_audio");

    MUTEX_LOCK(raop_rtp->run_mutex);
    if (!raop_rtp->running && raop_rtp->joined) {
        raop_rtp->control_rport = control_rport;
        if (raop_rtp_init_sockets(raop_rtp) < 0) {
            logger_log(raop_rtp->logger, LOGGER_ERR, "Initializing audio sockets failed: %d", SOCKET_GET_ERROR());
            MUTEX_UNLOCK(raop_rtp->run_mutex);
            return -1;
        }

        /* Create the threads and initialize running values */
        raop_rtp->running = 1;
        raop_rtp->joined = 0;

        THREAD_CREATE(raop_rtp->thread, raop_rtp_thread_udp, raop_rtp);
        THREAD_CREATE(raop_rtp->thread_time, raop_rtp_thread_time, raop_rtp);
        if (!raop_rtp->thread || !raop_rtp->thread_time) {
            logger_log(raop_rtp->logger, LOGGER_ERR, "Creating the audio threads failed");
            MUTEX_UNLOCK(raop_rtp->run_mutex);
            raop_rtp_stop(raop_rtp);
            return -1;
        }
    }
    if (control_lport) *control_lport = raop_rtp->control_lport;
    if (timing_lport) *timing_lport = raop_rtp->timing_lport;
    if (data_lport) *data_lport = raop_rtp->data_lport;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
    return 0;
}


int
raop_rtp_set_audio_format(raop_rtp_t *raop_rtp, int compression, int samples_per_frame)
{
    int check;

    assert(raop_rtp);

    check = raop_buffer_check_format(raop_rtp->buffer, compression, samples_per_frame);
    if (check <= 0) {
        return check;
    }
    /* The audio thread uses the decoder that is replaced. */
    raop_rtp_stop(raop_rtp);
    return raop_buffer_set_format(raop_rtp->buffer, compression, samples_per_frame);
}

void
raop_rtp_set_volume(raop_rtp_t *raop_rtp, float volume)
{
    assert(raop_rtp);

    /* A value that is not a number would pass both range checks below. */
    if (isnan(volume)) {
        return;
    }
    if (volume > 0.0f) {
        volume = 0.0f;
    } else if (volume < -144.0f) {
        volume = -144.0f;
    }

    /* Set volume in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->volume = volume;
    raop_rtp->volume_changed = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

/* Returns a copy of data, or NULL if it is empty, too large or memory ran out. */
static unsigned char *
raop_rtp_copy_payload(const char *data, int datalen, int max_size)
{
    unsigned char *copy;

    if (!data || datalen <= 0 || datalen > max_size) {
        return NULL;
    }
    copy = malloc(datalen);
    if (copy) {
        memcpy(copy, data, datalen);
    }
    return copy;
}

void
raop_rtp_set_metadata(raop_rtp_t *raop_rtp, const char *data, int datalen)
{
    unsigned char *metadata;

    assert(raop_rtp);

    metadata = raop_rtp_copy_payload(data, datalen, RAOP_MAX_METADATA_SIZE);
    if (!metadata) {
        return;
    }

    /* Set metadata in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    free(raop_rtp->metadata);
    raop_rtp->metadata = metadata;
    raop_rtp->metadata_len = datalen;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_set_coverart(raop_rtp_t *raop_rtp, const char *data, int datalen)
{
    unsigned char *coverart;

    assert(raop_rtp);

    coverart = raop_rtp_copy_payload(data, datalen, RAOP_MAX_COVERART_SIZE);
    if (!coverart) {
        return;
    }

    /* Set coverart in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    free(raop_rtp->coverart);
    raop_rtp->coverart = coverart;
    raop_rtp->coverart_len = datalen;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_remote_control_id(raop_rtp_t *raop_rtp, const char *dacp_id, const char *active_remote_header)
{
    char *dacp_copy;
    char *remote_copy;

    assert(raop_rtp);

    if (!dacp_id || !active_remote_header) {
        return;
    }
    dacp_copy = strdup(dacp_id);
    remote_copy = strdup(active_remote_header);
    if (!dacp_copy || !remote_copy) {
        free(dacp_copy);
        free(remote_copy);
        return;
    }

    /* Set dacp stuff in thread instead; replaces values it has not used yet. */
    MUTEX_LOCK(raop_rtp->run_mutex);
    free(raop_rtp->dacp_id);
    free(raop_rtp->active_remote_header);
    raop_rtp->dacp_id = dacp_copy;
    raop_rtp->active_remote_header = remote_copy;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_set_progress(raop_rtp_t *raop_rtp, unsigned int start, unsigned int curr, unsigned int end)
{
    assert(raop_rtp);

    /* Set progress in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->progress_start = start;
    raop_rtp->progress_curr = curr;
    raop_rtp->progress_end = end;
    raop_rtp->progress_changed = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_flush(raop_rtp_t *raop_rtp, int next_seq)
{
    assert(raop_rtp);

    /* Call flush in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->flush = next_seq;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_stop(raop_rtp_t *raop_rtp)
{
    /* Stream-specific TEARDOWN requests can be repeated or arrive on a
     * control connection that does not own an audio stream. */
    if (!raop_rtp) {
        return;
    }

    MUTEX_LOCK(raop_rtp->run_mutex);
    if (raop_rtp->joined) {
        MUTEX_UNLOCK(raop_rtp->run_mutex);
        return;
    }
    raop_rtp->running = 0;
    MUTEX_UNLOCK(raop_rtp->run_mutex);

    MUTEX_LOCK(raop_rtp->time_mutex);
    COND_SIGNAL(raop_rtp->time_cond);
    MUTEX_UNLOCK(raop_rtp->time_mutex);

    if (raop_rtp->thread) {
        THREAD_JOIN(raop_rtp->thread);
        raop_rtp->thread = 0;
    }
    if (raop_rtp->thread_time) {
        THREAD_JOIN(raop_rtp->thread_time);
        raop_rtp->thread_time = 0;
    }

    raop_rtp_close_sockets(raop_rtp);

    /* Flush buffer into initial state */
    raop_buffer_flush(raop_rtp->buffer, -1);

    /* Mark thread as joined */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->joined = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}
