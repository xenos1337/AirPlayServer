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
#include <stdarg.h>
#include <stdint.h>
#include <assert.h>
#include <limits.h>

#include "raop.h"
#include "raop_rtp.h"
#include "pairing.h"
#include "httpd.h"
#include "digest.h"
#include "pinpair.h"

#include "global.h"
#include "fairplay.h"
#include "netutils.h"
#include "logger.h"
#include "compat.h"
#include "raop_rtp_mirror.h"
#include "utils.h"

#ifdef WIN32
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

#define MAX_PASSWORD_LEN 64
#define MAX_NONCE_LEN 32
#define MAX_PAIRED_CLIENTS 10

/* Wrong PINs, counted over all senders, before the PIN is replaced. */
#define PIN_MAX_FAILURES 5
/* How long a sender that was refused, or that failed too often, is turned
 * away without asking the user again. */
#define PIN_BLOCK_MS 60000
#define PIN_BLOCK_SLOTS 8
/* An approval the sender does not use expires. */
#define PIN_APPROVAL_LIFETIME_MS (5 * 60 * 1000)
/* A control connection without a stream may stay silent this long. A sender
 * with a running stream is watched by TCP keep-alive instead. */
#define IDLE_CONNECTION_TIMEOUT_MS 120000
/* Session and stream descriptions are a few hundred bytes. */
#define MAX_PLIST_SIZE (64 * 1024)

typedef struct {
	unsigned char address[16];
	int length;
	uint64_t until;
} raop_pin_block_t;

struct raop_s {
	/* Callbacks for audio */
	raop_callbacks_t callbacks;

	/* Logger instance */
	logger_t *logger;

	/* Pairing and HTTP daemon */
	pairing_t *pairing;
	httpd_t *httpd;

	/* PIN protection. Apart from pin_generation everything is only touched
	 * on the control thread. */
	char password[MAX_PASSWORD_LEN + 1];
	/* Approvals remember the generation they were given in; raising it
	 * withdraws all of them. Starts at 1 so that 0 means "never approved". */
	volatile LONG pin_generation;
	int pin_failures;
	raop_pin_block_t pin_blocks[PIN_BLOCK_SLOTS];
	/* PIN pairing is an HTTP exchange; Apple devices can reconnect between
	 * its individual requests, so this must outlive a TCP connection. */
	pin_pairing_t *pin_pairing;
	LONG pin_pairing_generation;
	uint64_t pin_pairing_approved_at;
	unsigned char pin_pairing_remote[16];
	int pin_pairing_remotelen;
	unsigned char paired_client_keys[MAX_PAIRED_CLIENTS][PINPAIR_ED25519_KEY_SIZE];
	int paired_client_key_count;

	unsigned int display_width;
	unsigned int display_height;
	int video_supported;
	char name[256];
	char deviceid[3 * MAX_HWADDR_LEN];

	/* Only one sender may stream at a time. The owner is identified by its
	 * address so the same sender can reconnect on a new control connection,
	 * which then replaces the old one. owner_conn is written on the control
	 * thread and read by raop_disconnect_session(). */
	mutex_handle_t owner_mutex;
	struct raop_conn_s *owner_conn;
	unsigned char owner_remote[16];
	int owner_remotelen;

    unsigned short port;
};

struct raop_conn_s {
	raop_t *raop;
	raop_rtp_t *raop_rtp;
	raop_rtp_mirror_t *raop_rtp_mirror;
	fairplay_t *fairplay;
	pairing_session_t *pairing;

	unsigned char *local;
	int locallen;

	unsigned char *remote;
	int remotelen;

	/* The sender described by the session SETUP. */
	char remote_name[128];
	char remote_device_id[128];
	/* connected has been reported and disconnected has not. */
	int announced;

	char nonce[MAX_NONCE_LEN + 1];
	int authenticated;
	LONG pin_approved_generation;
	uint64_t pin_approved_at;
};
typedef struct raop_conn_s raop_conn_t;

static uint64_t
raop_now_ms(void)
{
#ifdef WIN32
	return GetTickCount64();
#else
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
#endif
}

static void
raop_session_event(raop_t *raop, int event)
{
	if (raop->callbacks.session_event != NULL) {
		raop->callbacks.session_event(raop->callbacks.cls, event);
	}
}

static int
raop_is_session_owner_address(raop_t *raop, raop_conn_t *conn)
{
	return raop->owner_remotelen == conn->remotelen &&
		memcmp(raop->owner_remote, conn->remote, (size_t)conn->remotelen) == 0;
}

/* Returns 1 when no other sender is streaming. */
static int
raop_session_available(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;
	int available;

	MUTEX_LOCK(raop->owner_mutex);
	available = raop->owner_conn == NULL || raop_is_session_owner_address(raop, conn);
	MUTEX_UNLOCK(raop->owner_mutex);
	return available;
}

static void
raop_release_session(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;

	MUTEX_LOCK(raop->owner_mutex);
	if (raop->owner_conn == conn) {
		raop->owner_conn = NULL;
		raop->owner_remotelen = 0;
	}
	MUTEX_UNLOCK(raop->owner_mutex);
}

/* Reports the start of a session when the connection's first stream runs and
 * its end when the last one has stopped. Call after every stream change. */
static void
raop_conn_sync_session(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;
	const int active = (conn->raop_rtp != NULL && raop_rtp_is_running(conn->raop_rtp)) ||
		(conn->raop_rtp_mirror != NULL && raop_rtp_mirror_is_running(conn->raop_rtp_mirror));

	if (active && !conn->announced) {
		conn->announced = 1;
		if (raop->callbacks.connected != NULL) {
			raop->callbacks.connected(raop->callbacks.cls, conn->remote_name, conn->remote_device_id);
		}
	} else if (!active && conn->announced) {
		conn->announced = 0;
		if (raop->callbacks.disconnected != NULL) {
			raop->callbacks.disconnected(raop->callbacks.cls, conn->remote_name, conn->remote_device_id);
		}
		/* The session is over; another sender may start. */
		raop_release_session(conn);
	}
}

static void
raop_conn_destroy_streams(raop_conn_t *conn)
{
	raop_rtp_destroy(conn->raop_rtp);
	conn->raop_rtp = NULL;
	raop_rtp_mirror_destroy(conn->raop_rtp_mirror);
	conn->raop_rtp_mirror = NULL;
	raop_conn_sync_session(conn);
}

/* Makes conn the streaming sender. A previous connection of the same sender
 * is ended first, so its session is over before the new one starts. Returns 0
 * if another sender owns the session. */
static int
raop_claim_session(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;
	raop_conn_t *previous = NULL;
	int claimed;

	if (conn->remotelen <= 0 || conn->remotelen > (int)sizeof(raop->owner_remote)) {
		return 0;
	}
	MUTEX_LOCK(raop->owner_mutex);
	claimed = raop->owner_conn == NULL || raop_is_session_owner_address(raop, conn);
	if (claimed) {
		previous = raop->owner_conn;
		raop->owner_conn = conn;
		memcpy(raop->owner_remote, conn->remote, (size_t)conn->remotelen);
		raop->owner_remotelen = conn->remotelen;
	}
	MUTEX_UNLOCK(raop->owner_mutex);

	if (previous != NULL && previous != conn) {
		logger_log(raop->logger, LOGGER_INFO, "The sender reconnected; ending its previous connection");
		raop_conn_destroy_streams(previous);
		httpd_close_connection(raop->httpd, previous);
	}
	return claimed;
}

/* A stream thread found its sender gone. Closing the control connection
 * makes the control thread end the session. */
static void
raop_conn_stream_lost(void *opaque)
{
	raop_conn_t *conn = opaque;

	httpd_close_connection(conn->raop->httpd, conn);
}

static void
raop_respond(raop_conn_t *conn, http_request_t *request, http_response_t **response,
	int code, const char *message)
{
	const char *cseq = http_request_get_header(request, "CSeq");
	const char *protocol = http_request_get_protocol(request);

	http_response_destroy(*response);
	*response = http_response_init(protocol != NULL ? protocol : "RTSP/1.0", code, message);
	if (cseq != NULL) {
		http_response_add_header(*response, "CSeq", cseq);
	}
	http_response_add_header(*response, "Server", "AirTunes/845.5.1");
	(void)conn;
}

/* The status an Apple TV returns while another sender is streaming. */
static void
raop_respond_busy(raop_conn_t *conn, http_request_t *request, http_response_t **response)
{
	logger_log(conn->raop->logger, LOGGER_INFO, "Rejecting the request: another sender is streaming");
	raop_respond(conn, request, response, 453, "Not Enough Bandwidth");
}

static void
raop_respond_bad_request(raop_conn_t *conn, http_request_t *request, http_response_t **response)
{
	raop_respond(conn, request, response, 400, "Bad Request");
}

#include "raop_handlers.h"

/* The legacy binary /info template contains a fixed 3440x1440 display. Rewrite
 * its display dictionary before it reaches the sender so mirroring negotiation
 * uses the resolution selected by the receiver. */
static void
raop_apply_display_size(raop_t *raop, char **response_data, int *response_datalen)
{
	plist_t info_node = NULL;
	plist_t displays_node;
	plist_t display_node;
	char *updated_data = NULL;
	uint32_t updated_len = 0;

	if (raop == NULL || response_data == NULL || *response_data == NULL ||
		response_datalen == NULL || *response_datalen <= 0) {
		return;
	}

	plist_from_bin(*response_data, (uint32_t)*response_datalen, &info_node);
	if (info_node == NULL) {
		return;
	}

	displays_node = plist_dict_get_item(info_node, "displays");
	display_node = displays_node != NULL
		? plist_array_get_item(displays_node, 0) : NULL;
	if (PLIST_IS_DICT(display_node)) {
		plist_dict_set_item(display_node, "width",
			plist_new_uint(raop->display_width));
		plist_dict_set_item(display_node, "widthPixels",
			plist_new_uint(raop->display_width));
		plist_dict_set_item(display_node, "height",
			plist_new_uint(raop->display_height));
		plist_dict_set_item(display_node, "heightPixels",
			plist_new_uint(raop->display_height));
		plist_dict_set_item(display_node, "maxFPS",
			plist_new_uint(GLOBAL_DISPLAY_MAX_FPS));
		plist_dict_set_item(display_node, "refreshRate",
			plist_new_real(1.0 / (double)GLOBAL_DISPLAY_REFRESH_RATE));

		plist_to_bin(info_node, &updated_data, &updated_len);
	}
	plist_free(info_node);

	if (updated_data != NULL && updated_len > 0 && updated_len <= INT_MAX) {
		free(*response_data);
		*response_data = updated_data;
		*response_datalen = (int)updated_len;
	} else if (updated_data != NULL) {
		free(updated_data);
	}
}

static void *
conn_init(void *opaque, unsigned char *local, int locallen, unsigned char *remote, int remotelen)
{
	raop_t *raop = opaque;
	raop_conn_t *conn;

	assert(raop);

	if (local == NULL || remote == NULL || locallen <= 0 || remotelen <= 0) {
		return NULL;
	}
	conn = calloc(1, sizeof(raop_conn_t));
	if (!conn) {
		return NULL;
	}
	conn->raop = raop;
	conn->fairplay = fairplay_init(raop->logger);
	conn->pairing = pairing_session_init(raop->pairing);
	conn->local = malloc(locallen);
	conn->remote = malloc(remotelen);
	if (!conn->fairplay || !conn->pairing || !conn->local || !conn->remote ||
		digest_generate_nonce(conn->nonce, sizeof(conn->nonce)) < 0) {
		free(conn->local);
		free(conn->remote);
		pairing_session_destroy(conn->pairing);
		fairplay_destroy(conn->fairplay);
		free(conn);
		return NULL;
	}
	memcpy(conn->local, local, locallen);
	memcpy(conn->remote, remote, remotelen);
	conn->locallen = locallen;
	conn->remotelen = remotelen;

	if (remotelen == 4) {
		logger_log(conn->raop->logger, LOGGER_INFO,
		           "RAOP control connection opened from %d.%d.%d.%d",
		           remote[0], remote[1], remote[2], remote[3]);
	} else {
		logger_log(conn->raop->logger, LOGGER_INFO, "RAOP control connection opened");
	}

	return conn;
}

static int
raop_address_equals(const unsigned char *address, int length, const raop_conn_t *conn)
{
	return length == conn->remotelen && length > 0 &&
		memcmp(address, conn->remote, (size_t)length) == 0;
}

static int
raop_pin_is_blocked(raop_conn_t *conn)
{
	const uint64_t now = raop_now_ms();
	int i;

	for (i = 0; i < PIN_BLOCK_SLOTS; ++i) {
		const raop_pin_block_t *block = &conn->raop->pin_blocks[i];
		if (block->until > now && raop_address_equals(block->address, block->length, conn)) {
			return 1;
		}
	}
	return 0;
}

static void
raop_pin_block(raop_conn_t *conn)
{
	raop_pin_block_t *slot = &conn->raop->pin_blocks[0];
	int i;

	if (conn->remotelen <= 0 || conn->remotelen > (int)sizeof(slot->address)) {
		return;
	}
	/* Reuse this sender's entry, else the one that expires first. */
	for (i = 0; i < PIN_BLOCK_SLOTS; ++i) {
		raop_pin_block_t *block = &conn->raop->pin_blocks[i];
		if (raop_address_equals(block->address, block->length, conn)) {
			slot = block;
			break;
		}
		if (block->until < slot->until) {
			slot = block;
		}
	}
	memcpy(slot->address, conn->remote, (size_t)conn->remotelen);
	slot->length = conn->remotelen;
	slot->until = raop_now_ms() + PIN_BLOCK_MS;
}

static int
raop_is_paired_client(raop_t *raop,
	const unsigned char public_key[PINPAIR_ED25519_KEY_SIZE])
{
	int i;
	for (i = 0; i < raop->paired_client_key_count; ++i) {
		if (memcmp(raop->paired_client_keys[i], public_key,
			PINPAIR_ED25519_KEY_SIZE) == 0) {
			return 1;
		}
	}
	return 0;
}

static void
raop_remember_paired_client(raop_t *raop,
	const unsigned char public_key[PINPAIR_ED25519_KEY_SIZE])
{
	if (raop_is_paired_client(raop, public_key)) return;
	if (raop->paired_client_key_count < MAX_PAIRED_CLIENTS) {
		memcpy(raop->paired_client_keys[raop->paired_client_key_count++],
			public_key, PINPAIR_ED25519_KEY_SIZE);
		return;
	}
	memmove(raop->paired_client_keys, raop->paired_client_keys + 1,
		(sizeof(raop->paired_client_keys) - PINPAIR_ED25519_KEY_SIZE));
	memcpy(raop->paired_client_keys[MAX_PAIRED_CLIENTS - 1], public_key, PINPAIR_ED25519_KEY_SIZE);
}

static void
raop_reset_pin_pairing(raop_t *raop)
{
	if (raop->pin_pairing != NULL) {
		pin_pairing_destroy(raop->pin_pairing);
		raop->pin_pairing = NULL;
	}
}

static void
raop_clear_pin_pairing_approval(raop_t *raop)
{
	raop->pin_pairing_generation = 0;
	raop->pin_pairing_remotelen = 0;
	SecureZeroMemory(raop->pin_pairing_remote, sizeof(raop->pin_pairing_remote));
}

static LONG
raop_pin_generation(raop_t *raop)
{
	return InterlockedCompareExchange(&raop->pin_generation, 0, 0);
}

static int
raop_pin_approval_is_current(raop_t *raop, LONG generation, uint64_t approved_at)
{
	return generation != 0 && generation == raop_pin_generation(raop) &&
		raop_now_ms() - approved_at < PIN_APPROVAL_LIFETIME_MS;
}

static int
raop_conn_has_pin_approval(raop_conn_t *conn)
{
	return raop_pin_approval_is_current(conn->raop, conn->pin_approved_generation, conn->pin_approved_at);
}

static void
raop_grant_pin_pairing_approval(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;
	int length = conn->remotelen;

	if (length < 0) length = 0;
	if (length > (int)sizeof(raop->pin_pairing_remote)) {
		length = sizeof(raop->pin_pairing_remote);
	}
	raop_clear_pin_pairing_approval(raop);
	if (length > 0) {
		memcpy(raop->pin_pairing_remote, conn->remote, length);
	}
	raop->pin_pairing_remotelen = length;
	raop->pin_pairing_generation = conn->pin_approved_generation;
	raop->pin_pairing_approved_at = conn->pin_approved_at;
}

static int
raop_has_pin_pairing_approval(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;

	return raop_pin_approval_is_current(raop, raop->pin_pairing_generation, raop->pin_pairing_approved_at) &&
		raop_address_equals(raop->pin_pairing_remote, raop->pin_pairing_remotelen, conn);
}

static void
raop_format_remote_address(const raop_conn_t *conn, char address[64])
{
	if (conn->remotelen == 4) {
		snprintf(address, 64, "%u.%u.%u.%u", conn->remote[0], conn->remote[1],
			conn->remote[2], conn->remote[3]);
		return;
	}
	snprintf(address, 64, "Nearby device");
}

/* Asks the user whether this sender may try the PIN. Returns 1 if it may.
 * Blocks the control thread while the prompt is open, so it is never raised
 * for a sender that was just refused. Callers make sure no other sender is
 * streaming. */
static int
raop_request_pin_approval(raop_conn_t *conn)
{
	raop_t *raop = conn->raop;
	char address[64] = { 0 };
	LONG generation;

	if (raop->password[0] == '\0') {
		return 1;
	}
	if (raop_conn_has_pin_approval(conn)) {
		return 1;
	}
	if (raop_pin_is_blocked(conn)) {
		logger_log(raop->logger, LOGGER_INFO, "Not asking again for a sender that was just refused");
		return 0;
	}
	if (raop->callbacks.pin_request != NULL) {
		/* The approval belongs to the PIN and generation it was asked for:
		 * one that is withdrawn while the prompt is open never takes effect. */
		generation = raop_pin_generation(raop);
		raop_format_remote_address(conn, address);
		if (raop->callbacks.pin_request(raop->callbacks.cls, address, raop->password) == 0) {
			raop_pin_block(conn);
			return 0;
		}
	} else {
		generation = raop_pin_generation(raop);
	}
	conn->pin_approved_generation = generation;
	conn->pin_approved_at = raop_now_ms();
	return raop_conn_has_pin_approval(conn);
}

/* Replaces the PIN after too many wrong attempts. */
static void
raop_rotate_pin(raop_t *raop)
{
#ifdef WIN32
	unsigned int value = 0;

	if (BCryptGenRandom(NULL, (PUCHAR)&value, sizeof(value), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
		snprintf(raop->password, sizeof(raop->password), "%04u", (value % 9999U) + 1U);
	}
#endif
	raop->pin_failures = 0;
}

/* Counts a wrong PIN. After too many of them nothing that was approved so far
 * stays valid: the PIN is replaced, the sender is turned away for a while and
 * its connection is closed. */
static void
raop_pin_failed(raop_conn_t *conn, http_response_t *response)
{
	raop_t *raop = conn->raop;

	if (++raop->pin_failures < PIN_MAX_FAILURES) {
		return;
	}
	logger_log(raop->logger, LOGGER_WARNING, "Too many wrong PIN attempts; the PIN was replaced");
	InterlockedIncrement(&raop->pin_generation);
	raop_reset_pin_pairing(raop);
	raop_clear_pin_pairing_approval(raop);
	raop_rotate_pin(raop);
	raop_pin_block(conn);
	http_response_set_disconnect(response, 1);
}

static void
raop_pairpin_fail(raop_conn_t *conn, http_request_t *request,
	http_response_t **response)
{
	raop_respond(conn, request, response, 470, "Client Authentication Failure");
	logger_log(conn->raop->logger, LOGGER_WARNING,
		"AirPlay PIN authentication failed");
}

/* Lets a SETUP through only for an authenticated connection. Returns 0 after
 * preparing the response when it is not. */
static int
conn_require_password(raop_conn_t *conn, http_request_t *request,
	http_response_t **response)
{
	const char *method = http_request_get_method(request);
	const char *url = http_request_get_url(request);
	const char *authorization = http_request_get_header(request, "Authorization");
	char challenge[96];
	int failed = 0;

	if (conn->raop->password[0] == '\0' || conn->authenticated) {
		return 1;
	}
	if (!raop_request_pin_approval(conn)) {
		raop_pairpin_fail(conn, request, response);
		return 0;
	}

	if (authorization != NULL) {
		if (digest_is_valid("raop", conn->raop->password, conn->nonce,
				method, url, authorization)) {
			conn->authenticated = 1;
			conn->raop->pin_failures = 0;
			logger_log(conn->raop->logger, LOGGER_INFO,
				"AirPlay PIN authentication accepted");
			return 1;
		}
		failed = 1;
	}

	/* Every challenge gets its own nonce, so an answer cannot be replayed. */
	if (digest_generate_nonce(conn->nonce, sizeof(conn->nonce)) < 0) {
		raop_pairpin_fail(conn, request, response);
		http_response_set_disconnect(*response, 1);
		return 0;
	}
	snprintf(challenge, sizeof(challenge),
		"Digest realm=\"raop\", nonce=\"%s\"", conn->nonce);
	raop_respond(conn, request, response, 401, "Unauthorized");
	http_response_add_header(*response, "WWW-Authenticate", challenge);
	if (failed) {
		raop_pin_failed(conn, *response);
	}
	logger_log(conn->raop->logger, LOGGER_INFO,
		"AirPlay PIN authentication required");
	return 0;
}

static void
raop_prepare_paired_session(raop_conn_t *conn, http_request_t *request)
{
	unsigned char *data;
	int data_len = 0;

	/* A PIN-paired sender may open pair-verify on a new HTTP connection.
	 * Its Ed25519 key is in the first pair-verify message. */
	data = (unsigned char *)http_request_get_data(request, &data_len);
	if (data != NULL && data_len == 4 + 32 + PINPAIR_ED25519_KEY_SIZE && data[0] == 1 &&
		raop_is_paired_client(conn->raop, data + 4 + 32)) {
		pairing_session_set_setup_status(conn->pairing);
	}
}

static void
raop_handler_pairpinstart(raop_conn_t *conn, http_request_t *request,
	http_response_t **response)
{
	if (conn->raop->password[0] == '\0') {
		logger_log(conn->raop->logger, LOGGER_WARNING,
			"Ignoring PIN pairing request while PIN protection is disabled");
		return;
	}
	/* The prompt blocks the control thread; never let it stall the sender
	 * that is streaming. */
	if (!raop_session_available(conn)) {
		raop_respond_busy(conn, request, response);
		return;
	}
	if (!raop_request_pin_approval(conn)) {
		raop_pairpin_fail(conn, request, response);
		return;
	}
	/* Only an approved sender replaces a pairing that is under way. */
	raop_reset_pin_pairing(conn->raop);
	raop_grant_pin_pairing_approval(conn);
	logger_log(conn->raop->logger, LOGGER_INFO,
		"Apple device PIN pairing approved");
}

static void
raop_handler_pairsetup_pin(raop_conn_t *conn, http_request_t *request,
	http_response_t **response, char **response_data, int *response_datalen)
{
	const char *data;
	int data_len = 0;
	plist_t root = NULL;
	plist_t method_node;
	plist_t user_node;
	plist_t public_key_node;
	plist_t proof_node;
	plist_t epk_node;
	plist_t auth_tag_node;
	uint32_t result_len = 0;

	if (conn->raop->password[0] == '\0' || !raop_has_pin_pairing_approval(conn)) {
		raop_pairpin_fail(conn, request, response);
		return;
	}
	data = http_request_get_data(request, &data_len);
	if (data == NULL || data_len <= 0 || data_len > MAX_PLIST_SIZE) {
		raop_pairpin_fail(conn, request, response);
		return;
	}
	plist_from_bin(data, (uint32_t)data_len, &root);
	if (!PLIST_IS_DICT(root)) {
		raop_pairpin_fail(conn, request, response);
		if (root != NULL) plist_free(root);
		return;
	}

	method_node = plist_dict_get_item(root, "method");
	user_node = plist_dict_get_item(root, "user");
	public_key_node = plist_dict_get_item(root, "pk");
	proof_node = plist_dict_get_item(root, "proof");
	epk_node = plist_dict_get_item(root, "epk");
	auth_tag_node = plist_dict_get_item(root, "authTag");

	if (PLIST_IS_STRING(method_node) && PLIST_IS_STRING(user_node)) {
		char *method = NULL;
		char *user = NULL;
		uint8_t salt[PINPAIR_SALT_SIZE];
		uint8_t public_key[PINPAIR_PUBLIC_KEY_SIZE];
		plist_t result;

		plist_get_string_val(method_node, &method);
		plist_get_string_val(user_node, &user);
		if (method == NULL || user == NULL || strcmp(method, "pin") != 0) {
			if (method != NULL) free(method);
			if (user != NULL) free(user);
			plist_free(root);
			raop_clear_pin_pairing_approval(conn->raop);
			raop_pairpin_fail(conn, request, response);
			return;
		}
		raop_reset_pin_pairing(conn->raop);
		conn->raop->pin_pairing = pin_pairing_create(user, conn->raop->password,
			salt, public_key);
		SecureZeroMemory(user, strlen(user));
		free(user);
		free(method);
		plist_free(root);
		if (conn->raop->pin_pairing == NULL) {
			raop_clear_pin_pairing_approval(conn->raop);
			raop_pairpin_fail(conn, request, response);
			return;
		}
		result = plist_new_dict();
		plist_dict_set_item(result, "pk", plist_new_data((const char *)public_key,
			PINPAIR_PUBLIC_KEY_SIZE));
		plist_dict_set_item(result, "salt", plist_new_data((const char *)salt,
			PINPAIR_SALT_SIZE));
		plist_to_bin(result, response_data, &result_len);
		*response_datalen = *response_data != NULL ? (int)result_len : 0;
		plist_free(result);
		http_response_add_header(*response, "Content-Type",
			"application/x-apple-binary-plist");
		SecureZeroMemory(salt, sizeof(salt));
		SecureZeroMemory(public_key, sizeof(public_key));
		return;
	}

	if (PLIST_IS_DATA(public_key_node) && PLIST_IS_DATA(proof_node)) {
		char *client_public_key = NULL;
		char *client_proof = NULL;
		uint64_t client_public_key_len = 0;
		uint64_t client_proof_len = 0;
		uint8_t server_proof[PINPAIR_PROOF_SIZE];
		plist_t result;
		int verified;

		plist_get_data_val(public_key_node, &client_public_key, &client_public_key_len);
		plist_get_data_val(proof_node, &client_proof, &client_proof_len);
		verified = conn->raop->pin_pairing != NULL && client_public_key != NULL &&
			client_proof != NULL && client_public_key_len <= INT_MAX &&
			client_proof_len <= INT_MAX &&
			pin_pairing_verify(conn->raop->pin_pairing, (const uint8_t *)client_public_key,
				(int)client_public_key_len, (const uint8_t *)client_proof,
				(int)client_proof_len, server_proof) == 0;
		if (client_public_key != NULL) {
			SecureZeroMemory(client_public_key, (SIZE_T)client_public_key_len);
			free(client_public_key);
		}
		if (client_proof != NULL) {
			SecureZeroMemory(client_proof, (SIZE_T)client_proof_len);
			free(client_proof);
		}
		plist_free(root);
		if (!verified) {
			SecureZeroMemory(server_proof, sizeof(server_proof));
			// A mistyped PIN is recoverable. Keep this receiver-side SRP context
			// and this device's approval so iOS can send a new proof (or begin a
			// fresh /pair-setup-pin exchange) after the user corrects the code,
			// until too many attempts have failed.
			raop_pairpin_fail(conn, request, response);
			raop_pin_failed(conn, *response);
			return;
		}
		result = plist_new_dict();
		plist_dict_set_item(result, "proof", plist_new_data((const char *)server_proof,
			PINPAIR_PROOF_SIZE));
		plist_to_bin(result, response_data, &result_len);
		*response_datalen = *response_data != NULL ? (int)result_len : 0;
		plist_free(result);
		http_response_add_header(*response, "Content-Type",
			"application/x-apple-binary-plist");
		SecureZeroMemory(server_proof, sizeof(server_proof));
		return;
	}

	if (PLIST_IS_DATA(epk_node) && PLIST_IS_DATA(auth_tag_node)) {
		char *client_epk = NULL;
		char *client_auth_tag = NULL;
		uint64_t client_epk_len = 0;
		uint64_t client_auth_tag_len = 0;
		uint8_t server_public_key[PINPAIR_ED25519_KEY_SIZE];
		uint8_t server_epk[PINPAIR_ED25519_KEY_SIZE];
		uint8_t server_auth_tag[PINPAIR_AUTH_TAG_SIZE];
		uint8_t paired_client_key[PINPAIR_ED25519_KEY_SIZE];
		plist_t result;
		int confirmed;

		plist_get_data_val(epk_node, &client_epk, &client_epk_len);
		plist_get_data_val(auth_tag_node, &client_auth_tag, &client_auth_tag_len);
		pairing_get_public_key(conn->raop->pairing, server_public_key);
		confirmed = conn->raop->pin_pairing != NULL && client_epk != NULL &&
			client_auth_tag != NULL && client_epk_len == PINPAIR_ED25519_KEY_SIZE &&
			client_auth_tag_len == PINPAIR_AUTH_TAG_SIZE &&
			pin_pairing_confirm(conn->raop->pin_pairing, (const uint8_t *)client_epk,
				(const uint8_t *)client_auth_tag, server_public_key, server_epk,
				server_auth_tag, paired_client_key) == 0;
		if (client_epk != NULL) {
			SecureZeroMemory(client_epk, (SIZE_T)client_epk_len);
			free(client_epk);
		}
		if (client_auth_tag != NULL) {
			SecureZeroMemory(client_auth_tag, (SIZE_T)client_auth_tag_len);
			free(client_auth_tag);
		}
		plist_free(root);
		SecureZeroMemory(server_public_key, sizeof(server_public_key));
		if (!confirmed) {
			SecureZeroMemory(server_epk, sizeof(server_epk));
			SecureZeroMemory(server_auth_tag, sizeof(server_auth_tag));
			SecureZeroMemory(paired_client_key, sizeof(paired_client_key));
			raop_reset_pin_pairing(conn->raop);
			raop_clear_pin_pairing_approval(conn->raop);
			raop_pairpin_fail(conn, request, response);
			return;
		}
		raop_remember_paired_client(conn->raop, paired_client_key);
		conn->authenticated = 1;
		conn->raop->pin_failures = 0;
		pairing_session_set_setup_status(conn->pairing);
		raop_reset_pin_pairing(conn->raop);
		raop_clear_pin_pairing_approval(conn->raop);
		result = plist_new_dict();
		plist_dict_set_item(result, "epk", plist_new_data((const char *)server_epk,
			PINPAIR_ED25519_KEY_SIZE));
		plist_dict_set_item(result, "authTag", plist_new_data((const char *)server_auth_tag,
			PINPAIR_AUTH_TAG_SIZE));
		plist_to_bin(result, response_data, &result_len);
		*response_datalen = *response_data != NULL ? (int)result_len : 0;
		plist_free(result);
		http_response_add_header(*response, "Content-Type",
			"application/x-apple-binary-plist");
		SecureZeroMemory(server_epk, sizeof(server_epk));
		SecureZeroMemory(server_auth_tag, sizeof(server_auth_tag));
		SecureZeroMemory(paired_client_key, sizeof(paired_client_key));
		return;
	}

	plist_free(root);
	raop_clear_pin_pairing_approval(conn->raop);
	raop_pairpin_fail(conn, request, response);
}

static void
conn_request(void *ptr, http_request_t *request, http_response_t **response)
{
	raop_conn_t *conn = ptr;
	const char *method;
	const char *url;
	const char *protocol;
	const char *cseq;
	raop_handler_t handler = NULL;

	char *response_data = NULL;
	int response_datalen = 0;

	method = http_request_get_method(request);
	url = http_request_get_url(request);
	protocol = http_request_get_protocol(request);
	cseq = http_request_get_header(request, "CSeq");
	if (!method || !url || !protocol) {
		return;
	}

	*response = http_response_init(protocol, 200, "OK");

	if (cseq != NULL) {
		http_response_add_header(*response, "CSeq", cseq);
	}
	http_response_add_header(*response, "Server", "AirTunes/845.5.1");

	logger_log(conn->raop->logger, LOGGER_DEBUG, "Handling request %s with URL %s", method, url);
	// While one sender streams, others are refused before any password prompt.
	if (!strcmp(method, "SETUP") && !raop_session_available(conn)) {
		raop_respond_busy(conn, request, response);
		http_response_finish(*response, NULL, 0);
		return;
	}
	// AirPlay's password prompt is triggered by the first SETUP. Pairing and
	// capability requests must remain available so the sender can reach it.
	if (!strcmp(method, "SETUP") &&
		!conn_require_password(conn, request, response)) {
		http_response_finish(*response, NULL, 0);
		return;
	}
	if (!strcmp(method, "POST") && !strcmp(url, "/pair-pin-start")) {
		raop_handler_pairpinstart(conn, request, response);
	} else if (!strcmp(method, "POST") && !strcmp(url, "/pair-setup-pin")) {
		raop_handler_pairsetup_pin(conn, request, response,
			&response_data, &response_datalen);
	} else if (!strcmp(method, "GET") && !strcmp(url, "/info")) {
		handler = &raop_handler_info;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/pair-setup")) {
		handler = &raop_handler_pairsetup;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/pair-verify")) {
		raop_prepare_paired_session(conn, request);
		handler = &raop_handler_pairverify;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/fp-setup")) {
		handler = &raop_handler_fpsetup;
	} else if (!strcmp(method, "OPTIONS")) {
		handler = &raop_handler_options;
	} else if (!strcmp(method, "SETUP")) {
		handler = &raop_handler_setup;
	} else if (!strcmp(method, "GET_PARAMETER")) {
		handler = &raop_handler_get_parameter;
	} else if (!strcmp(method, "SET_PARAMETER")) {
		handler = &raop_handler_set_parameter;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/feedback")) {
		handler = &raop_handler_feedback;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/audioMode")) {
		handler = &raop_handler_audio_mode;
	} else if (!strcmp(method, "RECORD")) {
        handler = &raop_handler_record;
	} else if (!strcmp(method, "FLUSH")) {
		const char *rtpinfo;
		int next_seq = -1;

		rtpinfo = http_request_get_header(request, "RTP-Info");
		if (rtpinfo) {
			logger_log(conn->raop->logger, LOGGER_INFO, "Flush with RTP-Info: %s", rtpinfo);
			if (!strncmp(rtpinfo, "seq=", 4)) {
				next_seq = strtol(rtpinfo+4, NULL, 10);
			}
		}
		if (conn->raop_rtp) {
			raop_rtp_flush(conn->raop_rtp, next_seq);
		} else {
			logger_log(conn->raop->logger, LOGGER_WARNING, "RAOP not initialized at FLUSH");
		}
	} else if (!strcmp(method, "TEARDOWN")) {
		handler = &raop_handler_teardown;
	} else {
		logger_log(conn->raop->logger, LOGGER_WARNING,
		           "Unhandled RAOP control request %s %s", method, url);
	}
	if (handler != NULL) {
		handler(conn, request, response, &response_data, &response_datalen);
		/* Senders that support remote control send these on audio session
		 * requests; the first SETUP creates the session that keeps them. */
		const char *dacp_id = http_request_get_header(request, "DACP-ID");
		const char *active_remote = http_request_get_header(request, "Active-Remote");
		if (dacp_id != NULL && active_remote != NULL && conn->raop_rtp != NULL) {
			raop_rtp_remote_control_id(conn->raop_rtp, dacp_id, active_remote);
		}
		if (handler == &raop_handler_info) {
			raop_apply_display_size(conn->raop, &response_data,
				&response_datalen);
		}
		if (!strcmp(method, "POST") && !strcmp(url, "/pair-verify") &&
			conn->raop->password[0] != '\0' &&
			pairing_session_is_finished(conn->pairing)) {
			unsigned char remote_public_key[PINPAIR_ED25519_KEY_SIZE];
			if (pairing_session_get_remote_public_key(conn->pairing,
				remote_public_key) == 0 &&
				raop_is_paired_client(conn->raop, remote_public_key)) {
				conn->authenticated = 1;
				logger_log(conn->raop->logger, LOGGER_INFO,
					"AirPlay PIN paired client verified");
			}
			SecureZeroMemory(remote_public_key, sizeof(remote_public_key));
		}
	}
	http_response_finish(*response, response_data, response_datalen);
	free(response_data);
}

static int
conn_idle(void *ptr, unsigned int idle_ms)
{
	raop_conn_t *conn = ptr;

	/* A sender with a session answers TCP keep-alive probes for as long as it
	 * is there, and one whose user is typing the PIN is given the time its
	 * approval lasts. Anything else that stays silent only holds a slot. */
	return !conn->announced && !raop_conn_has_pin_approval(conn) &&
		idle_ms >= IDLE_CONNECTION_TIMEOUT_MS;
}

static void
conn_destroy(void *ptr)
{
	raop_conn_t *conn = ptr;
	logger_log(conn->raop->logger, LOGGER_INFO, "RAOP control connection closed");

	/* This is done in case TEARDOWN was not called */
	raop_conn_destroy_streams(conn);
	raop_release_session(conn);

	free(conn->local);
	free(conn->remote);
	pairing_session_destroy(conn->pairing);
	fairplay_destroy(conn->fairplay);
	free(conn);
}

raop_t *
raop_init(int max_clients, raop_callbacks_t *callbacks)
{
	return raop_init_with_seed(max_clients, callbacks, NULL);
}

raop_t *
raop_init_with_seed(int max_clients, raop_callbacks_t *callbacks, const unsigned char pairing_seed[32])
{
	raop_t *raop;
	httpd_callbacks_t httpd_cbs;

	/* Validate the callbacks structure */
	if (!callbacks || !callbacks->audio_process) {
		return NULL;
	}

	/* Initialize the network */
	if (netutils_init() < 0) {
		return NULL;
	}

	/* Allocate the raop_t structure */
	raop = calloc(1, sizeof(raop_t));
	if (!raop) {
		netutils_cleanup();
		return NULL;
	}
	raop->pin_generation = 1;

	/* Set HTTP callbacks to our handlers */
	memset(&httpd_cbs, 0, sizeof(httpd_cbs));
	httpd_cbs.opaque = raop;
	httpd_cbs.conn_init = &conn_init;
	httpd_cbs.conn_request = &conn_request;
	httpd_cbs.conn_destroy = &conn_destroy;
	httpd_cbs.conn_idle = &conn_idle;

	raop->logger = logger_init();
	if (raop->logger) {
		raop->pairing = pairing_seed ? pairing_init_seed(pairing_seed) : pairing_init_generate();
		raop->httpd = httpd_init(raop->logger, &httpd_cbs, max_clients);
		MUTEX_CREATE(raop->owner_mutex);
	}
	if (!raop->logger || !raop->pairing || !raop->httpd || !raop->owner_mutex) {
		if (raop->owner_mutex) {
			MUTEX_DESTROY(raop->owner_mutex);
		}
		httpd_destroy(raop->httpd);
		pairing_destroy(raop->pairing);
		if (raop->logger) {
			logger_destroy(raop->logger);
		}
		free(raop);
		netutils_cleanup();
		return NULL;
	}

	/* Copy callbacks structure */
	memcpy(&raop->callbacks, callbacks, sizeof(raop_callbacks_t));
	raop->display_width = GLOBAL_DISPLAY_WIDTH;
	raop->display_height = GLOBAL_DISPLAY_HEIGHT;
	return raop;
}

void
raop_destroy(raop_t *raop)
{
	if (raop) {
		raop_stop(raop);

		raop_reset_pin_pairing(raop);
		raop_clear_pin_pairing_approval(raop);
		SecureZeroMemory(raop->password, sizeof(raop->password));
		pairing_destroy(raop->pairing);
		httpd_destroy(raop->httpd);
		logger_destroy(raop->logger);
		MUTEX_DESTROY(raop->owner_mutex);
		free(raop);

		/* Cleanup the network */
		netutils_cleanup();
	}
}

void
raop_disconnect_session(raop_t *raop)
{
	assert(raop);

	/* The control thread releases the session under owner_mutex before it
	 * frees the connection, so the owner stays valid while the lock is held. */
	MUTEX_LOCK(raop->owner_mutex);
	if (raop->owner_conn != NULL) {
		logger_log(raop->logger, LOGGER_INFO, "Disconnecting the active sender");
		httpd_close_connection(raop->httpd, raop->owner_conn);
	}
	MUTEX_UNLOCK(raop->owner_mutex);
}

int
raop_get_session_address(raop_t *raop, unsigned char *address, int address_size)
{
	int length = 0;

	assert(raop);

	MUTEX_LOCK(raop->owner_mutex);
	if (raop->owner_conn != NULL && raop->owner_remotelen <= address_size) {
		length = raop->owner_remotelen;
		memcpy(address, raop->owner_remote, (size_t)length);
	}
	MUTEX_UNLOCK(raop->owner_mutex);
	return length;
}

int
raop_is_running(raop_t *raop)
{
	assert(raop);

	return httpd_is_running(raop->httpd);
}

void
raop_set_log_level(raop_t *raop, int level)
{
	assert(raop);

	logger_set_level(raop->logger, level);
}

void
raop_set_port(raop_t *raop, unsigned short port)
{
    assert(raop);
    raop->port = port;
}

void
raop_set_log_callback(raop_t *raop, raop_log_callback_t callback, void *cls)
{
	assert(raop);

	logger_set_callback(raop->logger, callback, cls);
}

void
raop_set_password(raop_t *raop, const char *password)
{
	assert(raop);

	raop_reset_pin_pairing(raop);
	raop_clear_pin_pairing_approval(raop);
	InterlockedIncrement(&raop->pin_generation);
	raop->pin_failures = 0;
	memset(raop->password, 0, sizeof(raop->password));
	if (password != NULL) {
		strncpy(raop->password, password, MAX_PASSWORD_LEN);
	}
}

void
raop_revoke_pin_approval(raop_t *raop)
{
	assert(raop);

	InterlockedIncrement(&raop->pin_generation);
}

void
raop_set_display_size(raop_t *raop, unsigned int width, unsigned int height)
{
	assert(raop);
	raop->display_width = width > 0 ? width : GLOBAL_DISPLAY_WIDTH;
	raop->display_height = height > 0 ? height : GLOBAL_DISPLAY_HEIGHT;
}

void
raop_set_identity(raop_t *raop, const char *name, const char *hwaddr, int hwaddrlen)
{
	assert(raop);
	raop->name[0] = '\0';
	raop->deviceid[0] = '\0';
	if (name != NULL) {
		strncpy(raop->name, name, sizeof(raop->name) - 1);
		raop->name[sizeof(raop->name) - 1] = '\0';
	}
	if (hwaddr != NULL && utils_hwaddr_airplay(raop->deviceid, sizeof(raop->deviceid), hwaddr, hwaddrlen) < 0) {
		raop->deviceid[0] = '\0';
	}
}

void
raop_set_video_supported(raop_t *raop, int supported)
{
	assert(raop);
	raop->video_supported = supported;
}

void raop_log(raop_t* raop, int level, const char* fmt, ...)
{
	char buffer[4096];
	va_list ap;

	buffer[sizeof(buffer) - 1] = '\0';
	va_start(ap, fmt);
	vsnprintf(buffer, sizeof(buffer) - 1, fmt, ap);
	va_end(ap);

	logger_log(raop->logger, level, "%s", buffer);
}

int
raop_start(raop_t *raop, unsigned short *port)
{
	int ret;

	assert(raop);
	assert(port);
	ret = httpd_start(raop->httpd, port);
	return ret == HTTPD_ERROR_PORT_IN_USE ? RAOP_ERROR_PORT_IN_USE : ret;
}

void
raop_stop(raop_t *raop)
{
	assert(raop);
	httpd_stop(raop->httpd);
}
