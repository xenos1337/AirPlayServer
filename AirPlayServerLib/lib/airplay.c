#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <math.h>

#include "airplay.h"
#include "httpd.h"
#include "global.h"
#include "utils.h"
#include "netutils.h"
#include "logger.h"
#include "compat.h"
#include "pairing.h"
#include "plist/plist/plist.h"

/* A connection that stays silent this long only holds a slot. */
#define IDLE_CONNECTION_TIMEOUT_MS 120000

struct airplay_s
{
	logger_t *logger;
	pairing_t* pairing;

	httpd_t *httpd;

	/* Hardware address information */
	unsigned char hwaddr[MAX_HWADDR_LEN];
	int hwaddrlen;

	/* Playing videos from a URL; only used on the HTTP thread once started. */
	int video_supported;
	airplay_video_callbacks_t video;
	/* The sender whose video was accepted last. */
	unsigned char video_remote[16];
	int video_remotelen;
};

struct airplay_conn_s
{
	airplay_t *airplay;
	pairing_session_t* pairing;

	unsigned char remote[16];
	int remotelen;
	/* Belongs to a video. Senders keep such connections open without using
	 * them, for example while the device is locked. */
	int video;
};

typedef struct airplay_conn_s airplay_conn_t;

#define SERVER_INFO  "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"\
"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\r\n"\
"<plist version=\"1.0\">\r\n"\
"<dict>\r\n"\
"<key>deviceid</key>\r\n"\
"<string>%s</string>\r\n"\
"<key>features</key>\r\n"\
"<integer>%u</integer>\r\n"\
"<key>model</key>\r\n"\
"<string>" GLOBAL_MODEL "</string>\r\n"\
"<key>protovers</key>\r\n"\
"<string>1.0</string>\r\n"\
"<key>srcvers</key>\r\n"\
"<string>"GLOBAL_VERSION"</string>\r\n"\
"</dict>\r\n"\
"</plist>\r\n"

static void
airplay_respond(http_request_t *request, http_response_t **response, int code, const char *message)
{
	const char *cseq = http_request_get_header(request, "CSeq");

	http_response_destroy(*response);
	*response = http_response_init(http_request_get_protocol(request), code, message);
	if (cseq != NULL) {
		http_response_add_header(*response, "CSeq", cseq);
	}
	http_response_add_header(*response, "Server", "AirTunes/" GLOBAL_VERSION);
}

#include "airplay_handlers.h"

static void *
conn_init(void *opaque, unsigned char *local, int locallen, unsigned char *remote, int remotelen)
{
	airplay_t* airplay = opaque;
	airplay_conn_t *conn;

	conn = calloc(1, sizeof(airplay_conn_t));
	if (!conn) {
		return NULL;
	}
	conn->airplay = airplay;
	conn->pairing = pairing_session_init(airplay->pairing);
	if (!conn->pairing) {
		free(conn);
		return NULL;
	}

	if (remote != NULL && remotelen > 0 && remotelen <= (int)sizeof(conn->remote)) {
		memcpy(conn->remote, remote, (size_t)remotelen);
		conn->remotelen = remotelen;
	}

	if (remote != NULL && remotelen == 4) {
		logger_log(airplay->logger, LOGGER_INFO,
			"AirPlay control connection opened from %d.%d.%d.%d",
			remote[0], remote[1], remote[2], remote[3]);
	} else {
		logger_log(airplay->logger, LOGGER_INFO, "AirPlay control connection opened");
	}
	return conn;
}

static void
conn_request(void *ptr, http_request_t *request, http_response_t **response)
{
	airplay_conn_t *conn = ptr;
	const char *method = http_request_get_method(request);
	const char *url = http_request_get_url(request);
	const char *protocol = http_request_get_protocol(request);
	airplay_handler_t handler = NULL;
	char *response_data = NULL;
	int response_datalen = 0;
	int upgraded = 0;

	if (!method || !url || !protocol) {
		return;
	}
	logger_log(conn->airplay->logger, LOGGER_DEBUG, "[AirPlay] Handling request %s with URL %s", method, url);

	airplay_respond(request, response, 200, "OK");
	if (!strcmp(method, "POST") && !strcmp(url, "/pair-setup")) {
		handler = &airplay_handler_pairsetup;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/pair-verify")) {
		handler = &airplay_handler_pairverify;
	} else if (!strcmp(method, "GET") && !strcmp(url, "/server-info")) {
		handler = &airplay_handler_serverinfo;
	} else if (!strcmp(method, "POST") && !strcmp(url, "/reverse")) {
		airplay_respond(request, response, 101, "Switching Protocols");
		http_response_add_header(*response, "Upgrade", "PTTH/1.0");
		http_response_add_header(*response, "Connection", "Upgrade");
		upgraded = 1;
		conn->video = conn->airplay->video_supported;
	} else if (conn->airplay->video_supported &&
		(handler = airplay_find_video_handler(method, url)) != NULL) {
		conn->video = 1;
	} else {
		/* Photos and slideshows are not supported. */
		logger_log(conn->airplay->logger, LOGGER_INFO, "Unsupported AirPlay request %s %s", method, url);
		airplay_respond(request, response, 404, "Not Found");
	}

	if (handler != NULL) {
		handler(conn, request, response, &response_data, &response_datalen);
	}

	if (conn->video && !upgraded && response_datalen <= 0) {
		/* Without a length an HTTP/1.1 client waits for the connection to close. */
		http_response_add_header(*response, "Content-Length", "0");
	}
	http_response_finish(*response, response_data, response_datalen);
	free(response_data);
}

static int
conn_idle(void *ptr, unsigned int idle_ms)
{
	airplay_conn_t *conn = ptr;

	/* TCP keep-alive ends a video's connection once the sender is gone. */
	return !conn->video && idle_ms >= IDLE_CONNECTION_TIMEOUT_MS;
}

static void
conn_destroy(void *ptr)
{
	airplay_conn_t *conn = ptr;
	logger_log(conn->airplay->logger, LOGGER_INFO, "AirPlay control connection closed");
	pairing_session_destroy(conn->pairing);
	free(conn);
}

airplay_t *
airplay_init(int max_clients)
{
	return airplay_init_with_seed(max_clients, NULL);
}

airplay_t *
airplay_init_with_seed(int max_clients, const unsigned char pairing_seed[32])
{
	airplay_t *airplay;
	httpd_callbacks_t httpd_cbs;

	if (netutils_init() < 0) {
		return NULL;
	}

	airplay = calloc(1, sizeof(airplay_t));
	if (!airplay) {
		netutils_cleanup();
		return NULL;
	}

	memset(&httpd_cbs, 0, sizeof(httpd_cbs));
	httpd_cbs.opaque = airplay;
	httpd_cbs.conn_init = &conn_init;
	httpd_cbs.conn_request = &conn_request;
	httpd_cbs.conn_destroy = &conn_destroy;
	httpd_cbs.conn_idle = &conn_idle;

	airplay->logger = logger_init();
	if (airplay->logger) {
		airplay->pairing = pairing_seed ? pairing_init_seed(pairing_seed) : pairing_init_generate();
		airplay->httpd = httpd_init(airplay->logger, &httpd_cbs, max_clients);
	}
	if (!airplay->logger || !airplay->pairing || !airplay->httpd) {
		httpd_destroy(airplay->httpd);
		pairing_destroy(airplay->pairing);
		logger_destroy(airplay->logger);
		free(airplay);
		netutils_cleanup();
		return NULL;
	}
	return airplay;
}

int
airplay_is_running(airplay_t *airplay)
{
	assert(airplay);

	return httpd_is_running(airplay->httpd);
}

void
airplay_set_log_level(airplay_t *airplay, int level)
{
	assert(airplay);

	logger_set_level(airplay->logger, level);
}

void
airplay_set_log_callback(airplay_t *airplay, airplay_log_callback_t callback, void *cls)
{
	assert(airplay);

	logger_set_callback(airplay->logger, callback, cls);
}

void
airplay_set_video_callbacks(airplay_t *airplay, const airplay_video_callbacks_t *callbacks)
{
	assert(airplay);
	assert(callbacks);

	airplay->video = *callbacks;
	airplay->video_supported = 1;
}

int
airplay_start(airplay_t *airplay, unsigned short *port, const char *hwaddr, int hwaddrlen)
{
	int ret;

	assert(airplay);
	assert(port);
	assert(hwaddr);

	if (hwaddrlen <= 0 || hwaddrlen > MAX_HWADDR_LEN) {
		return -1;
	}
	memcpy(airplay->hwaddr, hwaddr, hwaddrlen);
	airplay->hwaddrlen = hwaddrlen;

	ret = httpd_start(airplay->httpd, port);
	return ret == HTTPD_ERROR_PORT_IN_USE ? AIRPLAY_ERROR_PORT_IN_USE : ret;
}

void
airplay_stop(airplay_t *airplay)
{
	assert(airplay);

	httpd_stop(airplay->httpd);
}

void
airplay_destroy(airplay_t* airplay)
{
	if (airplay) {
		airplay_stop(airplay);
		httpd_destroy(airplay->httpd);
		pairing_destroy(airplay->pairing);
		logger_destroy(airplay->logger);
		free(airplay);

		/* Cleanup the network */
		netutils_cleanup();
	}
}
