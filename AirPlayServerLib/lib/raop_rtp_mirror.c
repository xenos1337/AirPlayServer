//
// Created by Administrator on 2019/1/29/029.
//

#include "raop_rtp_mirror.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <errno.h>

#include "raop.h"
#include "netutils.h"
#include "compat.h"
#include "logger.h"
#include "byteutils.h"
#include "mirror_buffer.h"
#include "stream.h"

#define MAX_MIRROR_PAYLOAD_SIZE (8 * 1024 * 1024)
#define MIRROR_STREAM_RECEIVE_TIMEOUT_MS 5000
#define MIRROR_STREAM_RECONNECT_GRACE_MS 120000
#define MIRROR_TIMING_RESPONSE_TIMEOUT_MS 300
#define MIRROR_TIMING_PROBE_INTERVAL_SECONDS 3
#define MIRROR_TIMING_TIMEOUT_REPORT_INTERVAL 10
/* How long the stream thread waits for data before it looks at the running
 * flag and the reconnect deadline again. */
#define MIRROR_POLL_INTERVAL_MS 50
#define MIRROR_PACKET_HEADER_SIZE 128

static uint64_t
mirror_now_ms(void)
{
#ifdef WIN32
    return GetTickCount64();
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_nsec / 1000000ULL;
#endif
}

struct raop_rtp_mirror_s {
    logger_t *logger;
    raop_callbacks_t callbacks;
    raop_stream_lost_cb_t lost_callback;
    void *lost_opaque;

    mirror_buffer_t *buffer;

    /* Remote address as sockaddr */
    struct sockaddr_storage remote_saddr;
    socklen_t remote_saddr_len;
	char remoteName[128];
	char remoteDeviceId[128];

    /* MUTEX LOCKED VARIABLES START */
    /* These variables only edited mutex locked */
    int running;
    int joined;

    thread_handle_t thread_mirror;
    thread_handle_t thread_time;
    mutex_handle_t run_mutex;

    mutex_handle_t time_mutex;
    cond_handle_t time_cond;
    /* MUTEX LOCKED VARIABLES END */
    socket_handle_t mirror_data_sock, mirror_time_sock;

    unsigned short mirror_data_lport;
    unsigned short mirror_timing_rport;
    unsigned short mirror_timing_lport;
};

static int
mirror_is_running(raop_rtp_mirror_t *mirror)
{
    int running;

    MUTEX_LOCK(mirror->run_mutex);
    running = mirror->running;
    MUTEX_UNLOCK(mirror->run_mutex);
    return running;
}

/* Read one complete protocol field without allowing a half-delivered TCP frame
 * to block the mirror thread forever. Network-path changes (notably enabling a
 * VPN on the sender) can leave an established socket with no more bytes. */
static int
mirror_recv_exact(raop_rtp_mirror_t *mirror, socket_handle_t socket_fd,
    unsigned char *buffer, int length)
{
    const uint64_t deadline = mirror_now_ms() + MIRROR_STREAM_RECEIVE_TIMEOUT_MS;
    int offset = 0;

    if (mirror == NULL || socket_fd == SOCKET_HANDLE_INVALID || buffer == NULL || length < 0) {
        return -1;
    }
    while (offset < length) {
        fd_set rfds;
        struct timeval timeout;
        int ready;
        int received;

        if (!mirror_is_running(mirror)) {
            return -1;
        }

        FD_ZERO(&rfds);
        FD_SET(socket_fd, &rfds);
        timeout.tv_sec = 0;
        timeout.tv_usec = MIRROR_POLL_INTERVAL_MS * 1000;
        ready = select((int)(socket_fd + 1), &rfds, NULL, NULL, &timeout);
        if (ready == 0) {
            if (mirror_now_ms() >= deadline) {
                logger_log(mirror->logger, LOGGER_WARNING,
                    "Mirror TCP read timed out after %d ms", MIRROR_STREAM_RECEIVE_TIMEOUT_MS);
                return -1;
            }
            continue;
        }
        if (ready < 0) {
            logger_log(mirror->logger, LOGGER_WARNING,
                "Mirror TCP select failed");
            return -1;
        }

        received = recv(socket_fd, (char *)buffer + offset, length - offset, 0);
        if (received <= 0) {
            logger_log(mirror->logger, LOGGER_INFO,
                received == 0 ? "Mirror TCP socket closed" : "Mirror TCP receive failed");
            return -1;
        }
        offset += received;
    }
    return 0;
}

static int
raop_rtp_parse_remote(raop_rtp_mirror_t *raop_rtp_mirror, const unsigned char *remote, int remotelen)
{
    char current[25];
    int ret;
    assert(raop_rtp_mirror);
    /* The receiver only listens on IPv4. */
    if (remotelen != 4) {
        return -1;
    }
    snprintf(current, sizeof(current), "%d.%d.%d.%d", remote[0], remote[1], remote[2], remote[3]);
    logger_log(raop_rtp_mirror->logger, LOGGER_DEBUG, "raop_rtp_parse_remote ip = %s", current);
    ret = netutils_parse_address(AF_INET, current,
                                 &raop_rtp_mirror->remote_saddr,
                                 sizeof(raop_rtp_mirror->remote_saddr));
    if (ret < 0) {
        return -1;
    }
    raop_rtp_mirror->remote_saddr_len = ret;
    return 0;
}

raop_rtp_mirror_t *raop_rtp_mirror_init(logger_t *logger, raop_callbacks_t *callbacks, const unsigned char *remote, int remotelen,
	                                    const char* remoteName, const char* remoteDeviceId,
                                        const unsigned char *aeskey, const unsigned char *ecdh_secret, unsigned short timing_rport)
{
    raop_rtp_mirror_t *raop_rtp_mirror;

    assert(logger);
    assert(callbacks);

    raop_rtp_mirror = calloc(1, sizeof(raop_rtp_mirror_t));
    if (!raop_rtp_mirror) {
        return NULL;
    }
    raop_rtp_mirror->logger = logger;
    raop_rtp_mirror->mirror_timing_rport = timing_rport;
    raop_rtp_mirror->mirror_data_sock = SOCKET_HANDLE_INVALID;
    raop_rtp_mirror->mirror_time_sock = SOCKET_HANDLE_INVALID;

    memcpy(&raop_rtp_mirror->callbacks, callbacks, sizeof(raop_callbacks_t));
    raop_rtp_mirror->buffer = mirror_buffer_init(logger, aeskey, ecdh_secret);
    if (!raop_rtp_mirror->buffer) {
        free(raop_rtp_mirror);
        return NULL;
    }
    if (raop_rtp_parse_remote(raop_rtp_mirror, remote, remotelen) < 0) {
        mirror_buffer_destroy(raop_rtp_mirror->buffer);
        free(raop_rtp_mirror);
        return NULL;
    }
	if (remoteName != NULL) {
		strncpy(raop_rtp_mirror->remoteName, remoteName, sizeof(raop_rtp_mirror->remoteName) - 1);
	}
	if (remoteDeviceId != NULL) {
		strncpy(raop_rtp_mirror->remoteDeviceId, remoteDeviceId, sizeof(raop_rtp_mirror->remoteDeviceId) - 1);
	}

    raop_rtp_mirror->running = 0;
    raop_rtp_mirror->joined = 1;

    MUTEX_CREATE(raop_rtp_mirror->run_mutex);
    MUTEX_CREATE(raop_rtp_mirror->time_mutex);
    COND_CREATE(raop_rtp_mirror->time_cond);
    return raop_rtp_mirror;
}

void
raop_rtp_mirror_set_lost_callback(raop_rtp_mirror_t *raop_rtp_mirror, raop_stream_lost_cb_t callback, void *opaque)
{
    assert(raop_rtp_mirror);
    raop_rtp_mirror->lost_callback = callback;
    raop_rtp_mirror->lost_opaque = opaque;
}

/**
 * ntp
 */
static void
mirror_timing_wait_for_next_probe(raop_rtp_mirror_t *raop_rtp_mirror)
{
    MUTEX_LOCK(raop_rtp_mirror->time_mutex);
    cond_wait_ms(&raop_rtp_mirror->time_cond, &raop_rtp_mirror->time_mutex, MIRROR_TIMING_PROBE_INTERVAL_SECONDS * 1000);
    MUTEX_UNLOCK(raop_rtp_mirror->time_mutex);
}

static THREAD_RETVAL
raop_rtp_mirror_thread_time(void *arg)
{
    raop_rtp_mirror_t *raop_rtp_mirror = arg;
    assert(raop_rtp_mirror);
    struct sockaddr_storage saddr;
    socklen_t saddrlen;
    unsigned char packet[128];
    int packetlen;
    unsigned char time[48]={35,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint64_t base = now_us();
    uint64_t rec_pts = 0;
    unsigned int consecutive_timeouts = 0;
    /* The stream thread compares addresses in remote_saddr, so the port for
     * timing requests goes into a copy. */
    struct sockaddr_storage timing_saddr = raop_rtp_mirror->remote_saddr;
    ((struct sockaddr_in *)&timing_saddr)->sin_port = htons(raop_rtp_mirror->mirror_timing_rport);

    while (mirror_is_running(raop_rtp_mirror)) {
        uint64_t send_time = now_us() - base + rec_pts;

        byteutils_put_timeStamp(time, 40, send_time);
        sendto(raop_rtp_mirror->mirror_time_sock, (char *)time, sizeof(time), 0, (struct sockaddr *) &timing_saddr, raop_rtp_mirror->remote_saddr_len);

        fd_set rfds;
        struct timeval tv;
        int ret;
        /* Timing synchronization is control traffic, not part of the video hot
         * path. Give the phone enough time to answer and keep probes on the
         * protocol's multi-second cadence. A 1 ms timeout with a 10 ms retry
         * floods a slow or busy sender with roughly 100 timing requests/sec. */
        tv.tv_sec = MIRROR_TIMING_RESPONSE_TIMEOUT_MS / 1000;
        tv.tv_usec = (MIRROR_TIMING_RESPONSE_TIMEOUT_MS % 1000) * 1000;

        FD_ZERO(&rfds);
        FD_SET(raop_rtp_mirror->mirror_time_sock, &rfds);
        ret = select((int)(raop_rtp_mirror->mirror_time_sock + 1), &rfds, NULL, NULL, &tv);
        if (ret == 0) {
            consecutive_timeouts++;
            if (consecutive_timeouts == 1
                || consecutive_timeouts % MIRROR_TIMING_TIMEOUT_REPORT_INTERVAL == 0) {
                logger_log(raop_rtp_mirror->logger, LOGGER_INFO,
                           "Mirror timing response timeout (consecutive=%u)", consecutive_timeouts);
            }
        } else if (ret == -1) {
            logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Mirror timing socket select failed");
            break;
        } else {
            saddrlen = sizeof(saddr);
            packetlen = recvfrom(raop_rtp_mirror->mirror_time_sock, (char *)packet, sizeof(packet), 0,
                                 (struct sockaddr *)&saddr, &saddrlen);
            if (packetlen >= 48 && netutils_same_address(&saddr, &raop_rtp_mirror->remote_saddr)) {
                if (consecutive_timeouts > 0) {
                    logger_log(raop_rtp_mirror->logger, LOGGER_INFO,
                               "Mirror timing responses resumed after %u timeout(s)", consecutive_timeouts);
                }
                consecutive_timeouts = 0;
                // 32-40 Local time of receiver when NTP request arrives at receiver. T2
                rec_pts = byteutils_read_timeStamp(packet, 32);
            } else {
                consecutive_timeouts++;
                if (consecutive_timeouts == 1
                    || consecutive_timeouts % MIRROR_TIMING_TIMEOUT_REPORT_INTERVAL == 0) {
                    logger_log(raop_rtp_mirror->logger, LOGGER_INFO,
                               "Mirror timing response was invalid (bytes=%d, consecutive=%u)",
                               packetlen, consecutive_timeouts);
                }
            }
        }
        mirror_timing_wait_for_next_probe(raop_rtp_mirror);
    }
    logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Exiting UDP raop_rtp_mirror_thread_time thread");
    return 0;
}

/* The state of the mirror data connection, owned by the stream thread. */
typedef struct {
    raop_rtp_mirror_t *mirror;
    socket_handle_t stream_fd;
    uint64_t pts_base;
    uint64_t reconnect_deadline_ms;
    int sender_paused;
    unsigned int connection_generation;
} mirror_stream_t;

/* Drops the data connection and waits for the sender to open a new one. The
 * wait is unlimited while the sender is paused; the control connection then
 * tells whether the sender is still there. */
static void
mirror_stream_reset(mirror_stream_t *stream, const char *reason)
{
    raop_rtp_mirror_t *mirror = stream->mirror;

    logger_log(mirror->logger, LOGGER_INFO,
        "%s; awaiting reconnect (generation=%u, sender_paused=%d)",
        reason, stream->connection_generation, stream->sender_paused);
    closesocket(stream->stream_fd);
    stream->stream_fd = SOCKET_HANDLE_INVALID;
    stream->reconnect_deadline_ms = stream->sender_paused ? 0 : mirror_now_ms() + MIRROR_STREAM_RECONNECT_GRACE_MS;
    stream->pts_base = 0;
    if (mirror->callbacks.session_event) {
        mirror->callbacks.session_event(mirror->callbacks.cls, RAOP_EVENT_MIRROR_TRANSPORT_LOST);
    }
}

static void
mirror_stream_set_paused(mirror_stream_t *stream, int paused)
{
    raop_rtp_mirror_t *mirror = stream->mirror;

    if (stream->sender_paused != paused && mirror->callbacks.video_set_sender_paused) {
        mirror->callbacks.video_set_sender_paused(mirror->callbacks.cls, paused,
            mirror->remoteName, mirror->remoteDeviceId);
    }
    stream->sender_paused = paused;
    if (paused) {
        stream->reconnect_deadline_ms = 0;
    }
}

/* Reads payloadsize bytes into a new buffer. Returns NULL after resetting the
 * connection, or with *fatal set when memory ran out. */
static unsigned char *
mirror_stream_read_payload(mirror_stream_t *stream, int payloadsize, int *fatal)
{
    unsigned char *payload = malloc(payloadsize);

    if (!payload) {
        logger_log(stream->mirror->logger, LOGGER_ERR, "Failed to allocate a mirror payload buffer of %d bytes", payloadsize);
        *fatal = 1;
        return NULL;
    }
    if (mirror_recv_exact(stream->mirror, stream->stream_fd, payload, payloadsize) < 0) {
        free(payload);
        mirror_stream_reset(stream, "Mirror payload was interrupted");
        return NULL;
    }
    return payload;
}

/* An encrypted H.264 access unit: NAL units with four byte length prefixes.
 * The payload is decrypted and converted to start codes in place. */
static void
mirror_stream_video(mirror_stream_t *stream, const unsigned char *header, unsigned char *payload, int payloadsize)
{
    raop_rtp_mirror_t *mirror = stream->mirror;
    uint64_t ntp = byteutils_get_long(header, 8);
    uint64_t pts = 0;
    int offset = 0;
    h264_decode_struct h264_data;

    if (stream->pts_base == 0) {
        stream->pts_base = ntptopts(ntp);
    } else {
        pts = ntptopts(ntp) - stream->pts_base;
    }
    /* Video means the sender is no longer paused, whether it said so or not. */
    mirror_stream_set_paused(stream, 0);

    /* Every payload must be decrypted, also one that is dropped below: the
     * key stream runs on across payloads. */
    mirror_buffer_decrypt(mirror->buffer, payload, payload, payloadsize);
    while (offset + 4 <= payloadsize) {
        const uint32_t nal_length = ((uint32_t)payload[offset] << 24) | ((uint32_t)payload[offset + 1] << 16)
            | ((uint32_t)payload[offset + 2] << 8) | (uint32_t)payload[offset + 3];
        if (nal_length == 0 || nal_length > (uint32_t)(payloadsize - offset - 4)) {
            logger_log(mirror->logger, LOGGER_INFO, "Dropped malformed H264 access unit (NAL length %u)", nal_length);
            return;
        }
        payload[offset] = 0;
        payload[offset + 1] = 0;
        payload[offset + 2] = 0;
        payload[offset + 3] = 1;
        offset += (int)nal_length + 4;
    }
    if (offset != payloadsize) {
        return;
    }

    memset(&h264_data, 0, sizeof(h264_data));
    h264_data.data_len = payloadsize;
    h264_data.data = payload;
    h264_data.frame_type = header[5] == 0x10 ? 0 : 1;
    h264_data.pts = pts;
    if (mirror->callbacks.video_process) {
        mirror->callbacks.video_process(mirror->callbacks.cls, &h264_data, mirror->remoteName, mirror->remoteDeviceId);
    }
}

/* The unencrypted codec configuration: an AVC decoder configuration record
 * with one SPS and one PPS. */
static void
mirror_stream_codec(mirror_stream_t *stream, const unsigned char *header, const unsigned char *payload, int payloadsize)
{
    raop_rtp_mirror_t *mirror = stream->mirror;
    const size_t size = (size_t)payloadsize;
    size_t sps_length, pps_length, pps_count_offset, pps_data_offset;
    unsigned char *sps_pps;
    h264_decode_struct h264_data;

    if (mirror->callbacks.video_report_geometry) {
        mirror->callbacks.video_report_geometry(mirror->callbacks.cls,
            byteutils_get_float(header, 40), byteutils_get_float(header, 44),
            byteutils_get_float(header, 56), byteutils_get_float(header, 60),
            mirror->remoteName, mirror->remoteDeviceId);
    }

    if (size < 11) {
        logger_log(mirror->logger, LOGGER_INFO, "Mirror codec payload is too short: %d", payloadsize);
        return;
    }
    sps_length = ((size_t)payload[6] << 8) | (size_t)payload[7];
    pps_count_offset = 8 + sps_length;
    if (sps_length == 0 || pps_count_offset > size || size - pps_count_offset < 3) {
        logger_log(mirror->logger, LOGGER_INFO, "Invalid SPS length: %zu", sps_length);
        return;
    }
    pps_data_offset = pps_count_offset + 3;
    pps_length = ((size_t)payload[pps_count_offset + 1] << 8) | (size_t)payload[pps_count_offset + 2];
    if (payload[pps_count_offset] == 0 || pps_length == 0 || pps_length > size - pps_data_offset) {
        logger_log(mirror->logger, LOGGER_INFO, "Invalid PPS length: %zu", pps_length);
        return;
    }

    sps_pps = malloc(sps_length + pps_length + 8);
    if (!sps_pps) {
        logger_log(mirror->logger, LOGGER_ERR, "Failed to allocate the SPS/PPS buffer");
        return;
    }
    sps_pps[0] = 0;
    sps_pps[1] = 0;
    sps_pps[2] = 0;
    sps_pps[3] = 1;
    memcpy(sps_pps + 4, payload + 8, sps_length);
    sps_pps[sps_length + 4] = 0;
    sps_pps[sps_length + 5] = 0;
    sps_pps[sps_length + 6] = 0;
    sps_pps[sps_length + 7] = 1;
    memcpy(sps_pps + sps_length + 8, payload + pps_data_offset, pps_length);

    memset(&h264_data, 0, sizeof(h264_data));
    h264_data.data_len = (int)(sps_length + pps_length + 8);
    h264_data.data = sps_pps;
    h264_data.frame_type = 0;
    h264_data.pts = 0;
    if (mirror->callbacks.video_process) {
        mirror->callbacks.video_process(mirror->callbacks.cls, &h264_data, mirror->remoteName, mirror->remoteDeviceId);
    }
    free(sps_pps);
}

/* Reads and handles one packet from the data connection. Returns -1 when the
 * stream cannot go on. */
static int
mirror_stream_packet(mirror_stream_t *stream)
{
    raop_rtp_mirror_t *mirror = stream->mirror;
    unsigned char header[MIRROR_PACKET_HEADER_SIZE];
    unsigned char *payload = NULL;
    int payloadsize;
    int payloadtype;
    int fatal = 0;

    if (mirror_recv_exact(mirror, stream->stream_fd, header, sizeof(header)) < 0) {
        mirror_stream_reset(stream, "Mirror packet header was interrupted");
        return 0;
    }
    payloadsize = byteutils_get_int(header, 0);
    if (payloadsize < 0 || payloadsize > MAX_MIRROR_PAYLOAD_SIZE) {
        /* This also catches a peer that speaks HTTP to the data port. */
        logger_log(mirror->logger, LOGGER_INFO, "Invalid mirror payload size %d", payloadsize);
        mirror_stream_reset(stream, "Mirror packet header was invalid");
        return 0;
    }
    payloadtype = header[4];

    if (payloadtype == 1) {
        /* The codec packet doubles as the pause and resume notice. */
        if (header[6] == 0x56) {
            mirror_stream_set_paused(stream, 1);
            logger_log(mirror->logger, LOGGER_INFO, "Mirror video stream paused by sender (payload=%d)", payloadsize);
        } else if (header[6] == 0x16) {
            mirror_stream_set_paused(stream, 0);
            logger_log(mirror->logger, LOGGER_INFO, "Mirror video stream resumed by sender (payload=%d)", payloadsize);
        }
    }
    if (payloadsize == 0) {
        return 0;
    }

    payload = mirror_stream_read_payload(stream, payloadsize, &fatal);
    if (!payload) {
        return fatal ? -1 : 0;
    }
    if (payloadtype == 0) {
        mirror_stream_video(stream, header, payload, payloadsize);
    } else if (payloadtype == 1) {
        mirror_stream_codec(stream, header, payload, payloadsize);
    }
    /* Other packet types carry nothing the receiver uses. */
    free(payload);
    return 0;
}

static void
mirror_stream_accept(mirror_stream_t *stream)
{
    raop_rtp_mirror_t *mirror = stream->mirror;
    struct sockaddr_storage saddr;
    socklen_t saddrlen = sizeof(saddr);
    socket_handle_t client;

    client = accept(mirror->mirror_data_sock, (struct sockaddr *)&saddr, &saddrlen);
    if (client == SOCKET_HANDLE_INVALID) {
        logger_log(mirror->logger, LOGGER_INFO, "Error in accept %d", SOCKET_GET_ERROR());
        return;
    }
    /* Only the sender that set this stream up may deliver video for it. */
    if (!netutils_same_address(&saddr, &mirror->remote_saddr)) {
        logger_log(mirror->logger, LOGGER_WARNING, "Refused a mirror data connection from another host");
        closesocket(client);
        return;
    }
    netutils_no_inherit(client);
    netutils_set_keepalive(client, 5000, 1000);
    stream->stream_fd = client;
    stream->connection_generation++;
    stream->reconnect_deadline_ms = 0;
    logger_log(mirror->logger, LOGGER_INFO,
               "Mirror data client connected (generation=%u)", stream->connection_generation);
}

/**
 * mirror
 */
static THREAD_RETVAL
raop_rtp_mirror_thread(void *arg)
{
    raop_rtp_mirror_t *raop_rtp_mirror = arg;
    mirror_stream_t stream;
    int lost = 0;
    assert(raop_rtp_mirror);

    memset(&stream, 0, sizeof(stream));
    stream.mirror = raop_rtp_mirror;
    stream.stream_fd = SOCKET_HANDLE_INVALID;
    /* A sender that never opens the data connection is gone as well. */
    stream.reconnect_deadline_ms = mirror_now_ms() + MIRROR_STREAM_RECONNECT_GRACE_MS;

    while (mirror_is_running(raop_rtp_mirror)) {
        const socket_handle_t watched = stream.stream_fd == SOCKET_HANDLE_INVALID
            ? raop_rtp_mirror->mirror_data_sock : stream.stream_fd;
        fd_set rfds;
        struct timeval tv;
        int ret;

        if (stream.stream_fd == SOCKET_HANDLE_INVALID && stream.reconnect_deadline_ms != 0
            && mirror_now_ms() >= stream.reconnect_deadline_ms) {
            logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Mirror data reconnect grace expired");
            lost = 1;
            break;
        }
        tv.tv_sec = 0;
        tv.tv_usec = MIRROR_POLL_INTERVAL_MS * 1000;

        FD_ZERO(&rfds);
        FD_SET(watched, &rfds);
        ret = select((int)(watched + 1), &rfds, NULL, NULL, &tv);
        if (ret == 0) {
            /* Timeout happened */
            continue;
        } else if (ret == -1) {
            logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Error in select %d", SOCKET_GET_ERROR());
            lost = 1;
            break;
        }
        if (stream.stream_fd == SOCKET_HANDLE_INVALID) {
            mirror_stream_accept(&stream);
        } else if (mirror_stream_packet(&stream) < 0) {
            lost = 1;
            break;
        }
    }

    if (stream.stream_fd != SOCKET_HANDLE_INVALID) {
        closesocket(stream.stream_fd);
    }
    logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Exiting TCP raop_rtp_mirror_thread thread");
    if (lost && raop_rtp_mirror->lost_callback) {
        raop_rtp_mirror->lost_callback(raop_rtp_mirror->lost_opaque);
    }
    return 0;
}

static void
raop_rtp_mirror_close_sockets(raop_rtp_mirror_t *raop_rtp_mirror)
{
    if (raop_rtp_mirror->mirror_data_sock != SOCKET_HANDLE_INVALID) {
        closesocket(raop_rtp_mirror->mirror_data_sock);
        raop_rtp_mirror->mirror_data_sock = SOCKET_HANDLE_INVALID;
    }
    if (raop_rtp_mirror->mirror_time_sock != SOCKET_HANDLE_INVALID) {
        closesocket(raop_rtp_mirror->mirror_time_sock);
        raop_rtp_mirror->mirror_time_sock = SOCKET_HANDLE_INVALID;
    }
}

static int
raop_rtp_init_mirror_sockets(raop_rtp_mirror_t *raop_rtp_mirror)
{
    unsigned short tport = 0, dport = 0;

    assert(raop_rtp_mirror);

    raop_rtp_mirror->mirror_data_sock = netutils_init_socket(&dport, 0, 0);
    raop_rtp_mirror->mirror_time_sock = netutils_init_socket(&tport, 0, 1);
    if (raop_rtp_mirror->mirror_data_sock == SOCKET_HANDLE_INVALID ||
        raop_rtp_mirror->mirror_time_sock == SOCKET_HANDLE_INVALID ||
        listen(raop_rtp_mirror->mirror_data_sock, 1) < 0) {
        raop_rtp_mirror_close_sockets(raop_rtp_mirror);
        return -1;
    }

    /* Set port values */
    raop_rtp_mirror->mirror_data_lport = dport;
    raop_rtp_mirror->mirror_timing_lport = tport;

    logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Mirror data port: %d, timing port: %d", dport, tport);

    return 0;
}

int
raop_rtp_mirror_start(raop_rtp_mirror_t *raop_rtp_mirror, uint64_t streamConnectionID,
    unsigned short *mirror_timing_lport, unsigned short *mirror_data_lport)
{
    assert(raop_rtp_mirror);

    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    if (raop_rtp_mirror->running || !raop_rtp_mirror->joined) {
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        return -1;
    }

    if (raop_rtp_init_mirror_sockets(raop_rtp_mirror) < 0) {
        logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "Initializing mirror sockets failed: %d", SOCKET_GET_ERROR());
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        return -1;
    }
    mirror_buffer_init_aes(raop_rtp_mirror->buffer, streamConnectionID);

    /* Create the thread and initialize running values */
    raop_rtp_mirror->running = 1;
    raop_rtp_mirror->joined = 0;

    THREAD_CREATE(raop_rtp_mirror->thread_mirror, raop_rtp_mirror_thread, raop_rtp_mirror);
    THREAD_CREATE(raop_rtp_mirror->thread_time, raop_rtp_mirror_thread_time, raop_rtp_mirror);
    if (!raop_rtp_mirror->thread_mirror || !raop_rtp_mirror->thread_time) {
        logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "Creating the mirror threads failed");
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        raop_rtp_mirror_stop(raop_rtp_mirror);
        return -1;
    }
    if (mirror_timing_lport) *mirror_timing_lport = raop_rtp_mirror->mirror_timing_lport;
    if (mirror_data_lport) *mirror_data_lport = raop_rtp_mirror->mirror_data_lport;
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
    return 0;
}

int
raop_rtp_mirror_is_running(raop_rtp_mirror_t *raop_rtp_mirror)
{
    assert(raop_rtp_mirror);
    return mirror_is_running(raop_rtp_mirror);
}

void raop_rtp_mirror_stop(raop_rtp_mirror_t *raop_rtp_mirror) {
    /* A stream-specific TEARDOWN may reference a stream that this control
     * connection never initialized. Treat that as an idempotent stop. */
    if (!raop_rtp_mirror) {
        return;
    }

    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    if (raop_rtp_mirror->joined) {
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        return;
    }
    raop_rtp_mirror->running = 0;
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
    logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Stopping raop rtp mirror");

    MUTEX_LOCK(raop_rtp_mirror->time_mutex);
    COND_SIGNAL(raop_rtp_mirror->time_cond);
    MUTEX_UNLOCK(raop_rtp_mirror->time_mutex);

    /* Both threads notice the flag within one poll interval. The sockets are
     * closed only after they are gone, so no thread ever waits on a handle
     * that was closed or reused. */
    if (raop_rtp_mirror->thread_mirror) {
        THREAD_JOIN(raop_rtp_mirror->thread_mirror);
        raop_rtp_mirror->thread_mirror = 0;
    }
    if (raop_rtp_mirror->thread_time) {
        THREAD_JOIN(raop_rtp_mirror->thread_time);
        raop_rtp_mirror->thread_time = 0;
    }
    raop_rtp_mirror_close_sockets(raop_rtp_mirror);
    logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "Raop rtp mirror stopped");

    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    raop_rtp_mirror->joined = 1;
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
}

void raop_rtp_mirror_destroy(raop_rtp_mirror_t *raop_rtp_mirror) {
    if (raop_rtp_mirror) {
        raop_rtp_mirror_stop(raop_rtp_mirror);
        MUTEX_DESTROY(raop_rtp_mirror->run_mutex);
        MUTEX_DESTROY(raop_rtp_mirror->time_mutex);
        COND_DESTROY(raop_rtp_mirror->time_cond);
        mirror_buffer_destroy(raop_rtp_mirror->buffer);
        free(raop_rtp_mirror);
    }
}
