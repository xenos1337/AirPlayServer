/**
 *  Copyright (C) 2018  Juho Vähä-Herttua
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

/* This file should be only included from airplay.c as it defines static
 * handler functions and depends on airplay internals */

/* A handler may replace *response to answer with another status. */
typedef void (*airplay_handler_t)(airplay_conn_t *, http_request_t *,
                               http_response_t **, char **, int *);

static void
airplay_handler_pairsetup(airplay_conn_t* conn,
	http_request_t* request, http_response_t** response,
	char** response_data, int* response_datalen)
{
	unsigned char public_key[32];
	const char* data;
	int datalen;

	data = http_request_get_data(request, &datalen);
	if (data == NULL || datalen != 32) {
		logger_log(conn->airplay->logger, LOGGER_ERR, "Invalid pair-setup data");
		airplay_respond(request, response, 400, "Bad Request");
		return;
	}

	pairing_get_public_key(conn->airplay->pairing, public_key);
	pairing_session_set_setup_status(conn->pairing);

	*response_data = malloc(sizeof(public_key));
	if (*response_data) {
		http_response_add_header(*response, "Content-Type", "application/octet-stream");
		memcpy(*response_data, public_key, sizeof(public_key));
		*response_datalen = sizeof(public_key);
	}
}

static void
airplay_handler_pairverify(airplay_conn_t*conn,
                        http_request_t *request, http_response_t **response,
                        char **response_data, int *response_datalen)
{
	unsigned char public_key[32];
	unsigned char signature[64];
	const unsigned char *data;
	int datalen;

	if (pairing_session_check_handshake_status(conn->pairing)) {
		return;
	}

	data = (unsigned char *) http_request_get_data(request, &datalen);
	if (data == NULL || datalen < 4) {
		logger_log(conn->airplay->logger, LOGGER_ERR, "Invalid pair-verify data");
		airplay_respond(request, response, 400, "Bad Request");
		return;
	}
	switch (data[0]) {
	case 1:
		if (datalen != 4 + 32 + 32) {
			logger_log(conn->airplay->logger, LOGGER_ERR, "Invalid pair-verify data");
			airplay_respond(request, response, 400, "Bad Request");
			return;
		}
		if (pairing_session_handshake(conn->pairing, data + 4, data + 4 + 32) ||
			pairing_session_get_public_key(conn->pairing, public_key) ||
			pairing_session_get_signature(conn->pairing, signature)) {
			logger_log(conn->airplay->logger, LOGGER_ERR, "Error initializing pair-verify handshake");
			airplay_respond(request, response, 400, "Bad Request");
			return;
		}
		*response_data = malloc(sizeof(public_key) + sizeof(signature));
		if (*response_data) {
			http_response_add_header(*response, "Content-Type", "application/octet-stream");
			memcpy(*response_data, public_key, sizeof(public_key));
			memcpy(*response_data + sizeof(public_key), signature, sizeof(signature));
			*response_datalen = sizeof(public_key) + sizeof(signature);
		}
		break;
	case 0:
		if (datalen != 4 + 64) {
			logger_log(conn->airplay->logger, LOGGER_ERR, "Invalid pair-verify data");
			airplay_respond(request, response, 400, "Bad Request");
			return;
		}

		if (pairing_session_finish(conn->pairing, data + 4)) {
			logger_log(conn->airplay->logger, LOGGER_ERR, "Incorrect pair-verify signature");
			http_response_set_disconnect(*response, 1);
			return;
		}
		http_response_add_header(*response, "Content-Type", "application/octet-stream");
		break;
	}
}

static void
airplay_handler_serverinfo(airplay_conn_t* conn,
	http_request_t* request, http_response_t** response,
	char** response_data, int* response_datalen)
{
	const int size = 1024;
	char deviceid[3 * MAX_HWADDR_LEN];
	char *data;
	int length;

	memset(deviceid, 0, sizeof(deviceid));
	if (utils_hwaddr_airplay(deviceid, sizeof(deviceid), (const char *)conn->airplay->hwaddr, conn->airplay->hwaddrlen) < 0) {
		deviceid[0] = '\0';
	}
	data = malloc(size);
	if (!data) {
		return;
	}
	length = snprintf(data, size, SERVER_INFO, deviceid,
		GLOBAL_FEATURES_1 | (conn->airplay->video_supported ? GLOBAL_FEATURES_VIDEO : 0U));
	if (length <= 0 || length >= size) {
		free(data);
		return;
	}
	http_response_add_header(*response, "Content-Type", "text/x-apple-plist+xml");
	*response_data = data;
	*response_datalen = length;
}

/* A /play request is a small property list. */
#define MAX_PLAY_REQUEST_SIZE (64 * 1024)

static int
airplay_is_video_sender(airplay_conn_t *conn)
{
	const airplay_t *airplay = conn->airplay;

	return conn->remotelen > 0 && conn->remotelen == airplay->video_remotelen &&
		memcmp(conn->remote, airplay->video_remote, (size_t)conn->remotelen) == 0;
}

/* What the sender's video is doing. Another sender's video is none of its
 * business and reads as idle. */
static void
airplay_get_video_info(airplay_conn_t *conn, airplay_video_info_t *info)
{
	memset(info, 0, sizeof(*info));
	if (airplay_is_video_sender(conn)) {
		conn->airplay->video.get_info(conn->airplay->video.cls, info);
	}
}

/* Reads the number of a request such as "/rate?value=1.000000". */
static int
airplay_query_number(http_request_t *request, const char *name, double *value)
{
	const char *query = strchr(http_request_get_url(request), '?');
	const size_t length = strlen(name);
	char *end;

	if (query == NULL || strncmp(query + 1, name, length) != 0 || query[1 + length] != '=') {
		return 0;
	}
	query += 1 + length + 1;
	*value = strtod(query, &end);
	return end != query && isfinite(*value);
}

static void
airplay_handler_play(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	airplay_t *airplay = conn->airplay;
	airplay_video_info_t info;
	const char *data;
	int datalen = 0;
	plist_t root = NULL;
	plist_t node;
	char *url = NULL;
	double start = 0.0;

	(void)response_data;
	(void)response_datalen;

	data = http_request_get_data(request, &datalen);
	if (data != NULL && datalen > 0 && datalen <= MAX_PLAY_REQUEST_SIZE) {
		plist_from_bin(data, (uint32_t)datalen, &root);
	}
	if (PLIST_IS_DICT(root)) {
		node = plist_dict_get_item(root, "Content-Location");
		if (PLIST_IS_STRING(node)) {
			plist_get_string_val(node, &url);
		}
		node = plist_dict_get_item(root, "Start-Position-Seconds");
		if (PLIST_IS_REAL(node)) {
			plist_get_real_val(node, &start);
		} else if (PLIST_IS_UINT(node)) {
			uint64_t seconds = 0;
			plist_get_uint_val(node, &seconds);
			start = (double)seconds;
		}
	}
	if (root != NULL) {
		plist_free(root);
	}
	/* The URL comes from the network: nothing but the web is opened. Apps such
	 * as YouTube use schemes of their own that only the sender can resolve. */
	if (url == NULL || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
		logger_log(airplay->logger, LOGGER_WARNING, "Cannot play the sender's video: %.80s",
			url != NULL ? url : "no URL in the request");
		free(url);
		airplay_respond(request, response, 400, "Bad Request");
		return;
	}
	if (!isfinite(start) || start < 0.0) {
		start = 0.0;
	}

	/* Like a mirroring session, a running video is not taken over. */
	airplay->video.get_info(airplay->video.cls, &info);
	if (((info.state == AIRPLAY_VIDEO_LOADING || info.state == AIRPLAY_VIDEO_READY) &&
			!airplay_is_video_sender(conn)) ||
		!airplay->video.play(airplay->video.cls, url, start, conn->remote, conn->remotelen)) {
		logger_log(airplay->logger, LOGGER_INFO, "Rejecting the video: the receiver is busy");
		airplay_respond(request, response, 453, "Not Enough Bandwidth");
	} else {
		memcpy(airplay->video_remote, conn->remote, sizeof(conn->remote));
		airplay->video_remotelen = conn->remotelen;
	}
	free(url);
}

static void
airplay_handler_stop(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	(void)request;
	(void)response;
	(void)response_data;
	(void)response_datalen;

	if (airplay_is_video_sender(conn)) {
		conn->airplay->video.stop(conn->airplay->video.cls);
	}
}

static void
airplay_handler_rate(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	double rate;

	(void)response_data;
	(void)response_datalen;

	if (!airplay_query_number(request, "value", &rate) || rate < 0.0) {
		airplay_respond(request, response, 400, "Bad Request");
	} else if (airplay_is_video_sender(conn)) {
		conn->airplay->video.set_rate(conn->airplay->video.cls, rate);
	}
}

static void
airplay_handler_volume(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	double volume;

	(void)response_data;
	(void)response_datalen;

	if (!airplay_query_number(request, "volume", &volume) || volume < 0.0 || volume > 1.0) {
		airplay_respond(request, response, 400, "Bad Request");
	} else if (airplay_is_video_sender(conn)) {
		conn->airplay->video.set_volume(conn->airplay->video.cls, volume);
	}
}

/* POST seeks, GET reads the position. */
static void
airplay_handler_scrub(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	const int size = 128;
	airplay_video_info_t info;
	double position;

	if (!strcmp(http_request_get_method(request), "POST")) {
		if (!airplay_query_number(request, "position", &position) || position < 0.0) {
			airplay_respond(request, response, 400, "Bad Request");
		} else if (airplay_is_video_sender(conn)) {
			conn->airplay->video.seek(conn->airplay->video.cls, position);
		}
		return;
	}

	airplay_get_video_info(conn, &info);
	*response_data = malloc(size);
	if (*response_data) {
		*response_datalen = snprintf(*response_data, size, "duration: %.6f\r\nposition: %.6f\r\n",
			info.duration, info.position);
		http_response_add_header(*response, "Content-Type", "text/parameters");
	}
}

#define PLIST_XML_HEAD "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"\
"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\r\n"\
"<plist version=\"1.0\">\r\n<dict>\r\n"
#define PLIST_XML_TAIL "</dict>\r\n</plist>\r\n"
#define PLIST_XML_RANGE(name) "<key>" name "</key><array><dict>"\
"<key>start</key><real>%.6f</real><key>duration</key><real>%.6f</real></dict></array>\r\n"

/* The sender polls this about once a second for its own playback controls. */
static void
airplay_handler_playback_info(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	const int size = 2048;
	airplay_video_info_t info;
	double remaining;

	(void)request;

	airplay_get_video_info(conn, &info);
	if (info.state == AIRPLAY_VIDEO_FINISHED) {
		/* The sender takes the closed connection as the end of the video. */
		http_response_set_disconnect(*response, 1);
		return;
	}
	*response_data = malloc(size);
	if (!*response_data) {
		return;
	}
	http_response_add_header(*response, "Content-Type", "text/x-apple-plist+xml");
	if (info.state != AIRPLAY_VIDEO_READY) {
		*response_datalen = snprintf(*response_data, size, PLIST_XML_HEAD
			"<key>readyToPlay</key><false/>\r\n" PLIST_XML_TAIL);
		return;
	}
	remaining = info.duration > info.position ? info.duration - info.position : 0.0;
	*response_datalen = snprintf(*response_data, size, PLIST_XML_HEAD
		"<key>duration</key><real>%.6f</real>\r\n"
		"<key>position</key><real>%.6f</real>\r\n"
		"<key>rate</key><real>%.6f</real>\r\n"
		"<key>readyToPlay</key><true/>\r\n"
		"<key>playbackBufferEmpty</key><false/>\r\n"
		"<key>playbackBufferFull</key><false/>\r\n"
		"<key>playbackLikelyToKeepUp</key><true/>\r\n"
		PLIST_XML_RANGE("loadedTimeRanges")
		PLIST_XML_RANGE("seekableTimeRanges")
		PLIST_XML_TAIL,
		info.duration, info.position, info.rate, info.position, remaining, 0.0, info.duration);
}

/* Player options such as actionAtItemEnd. Senders expect them to be accepted;
 * none of them applies to a player that plays one video. */
static void
airplay_handler_set_property(airplay_conn_t *conn,
	http_request_t *request, http_response_t **response,
	char **response_data, int *response_datalen)
{
	static const char reply[] = PLIST_XML_HEAD "<key>errorCode</key><integer>0</integer>\r\n" PLIST_XML_TAIL;

	logger_log(conn->airplay->logger, LOGGER_DEBUG, "Ignoring %s", http_request_get_url(request));
	*response_data = malloc(sizeof(reply));
	if (*response_data) {
		memcpy(*response_data, reply, sizeof(reply));
		*response_datalen = (int)sizeof(reply) - 1;
		http_response_add_header(*response, "Content-Type", "text/x-apple-plist+xml");
	}
}

/* The handler of a request that controls a video, or NULL. */
static airplay_handler_t
airplay_find_video_handler(const char *method, const char *url)
{
	static const struct {
		const char *method;
		const char *path;
		airplay_handler_t handler;
	} handlers[] = {
		{ "POST", "/play", &airplay_handler_play },
		{ "POST", "/stop", &airplay_handler_stop },
		{ "POST", "/rate", &airplay_handler_rate },
		{ "POST", "/scrub", &airplay_handler_scrub },
		{ "GET", "/scrub", &airplay_handler_scrub },
		{ "POST", "/volume", &airplay_handler_volume },
		{ "GET", "/playback-info", &airplay_handler_playback_info },
		{ "PUT", "/setProperty", &airplay_handler_set_property },
	};
	const size_t length = strcspn(url, "?");
	size_t i;

	for (i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
		if (!strcmp(method, handlers[i].method) && strlen(handlers[i].path) == length &&
			!strncmp(url, handlers[i].path, length)) {
			return handlers[i].handler;
		}
	}
	return NULL;
}
