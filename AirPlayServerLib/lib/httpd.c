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
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <assert.h>

#include "httpd.h"
#include "netutils.h"
#include "http_request.h"
#include "compat.h"
#include "logger.h"

/* How long the thread waits for socket activity before it looks at the
 * running flag and at idle connections again. */
#define POLL_INTERVAL_MS 250
#define IDLE_CHECK_INTERVAL_MS 1000
/* A response is a few kilobytes; a peer that takes this long to read it is
 * not coming back. */
#define SEND_TIMEOUT_MS 5000
/* A sender that vanished without closing is noticed after about 30 s. */
#define KEEPALIVE_IDLE_MS 10000
#define KEEPALIVE_INTERVAL_MS 2000
/* select() failing this often in a row means the listener is unusable. */
#define MAX_POLL_FAILURES 40

struct http_connection_s {
	int connected;
	/* Set by httpd_close_connection(); the server thread removes the
	 * connection at its next round. Guarded by connections_mutex. */
	int close_requested;

	socket_handle_t socket_fd;
	void *user_data;
	http_request_t *request;
	uint64_t last_activity;
};
typedef struct http_connection_s http_connection_t;

struct httpd_s {
	logger_t *logger;
	httpd_callbacks_t callbacks;

	int max_connections;
	int open_connections;
	http_connection_t *connections;

	/* These variables only edited mutex locked */
	int running;
	int joined;
	int failed;
	thread_handle_t thread;
	mutex_handle_t run_mutex;
	/* Held for a whole httpd_stop() so that a second caller waits for it. */
	mutex_handle_t stop_mutex;

	/* Guards connection slots against httpd_close_connection() */
	mutex_handle_t connections_mutex;

	/* Server fd for accepting connections; owned by the thread once started */
	socket_handle_t server_fd;
};

static uint64_t
httpd_now_ms(void)
{
#ifdef WIN32
	return GetTickCount64();
#else
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
#endif
}

httpd_t *
httpd_init(logger_t *logger, httpd_callbacks_t *callbacks, int max_connections)
{
	httpd_t *httpd;

	assert(logger);
	assert(callbacks);

	/* Every connection and the listener must fit into one fd_set. */
	if (max_connections <= 0 || max_connections >= FD_SETSIZE) {
		return NULL;
	}

	/* Allocate the httpd_t structure */
	httpd = calloc(1, sizeof(httpd_t));
	if (!httpd) {
		return NULL;
	}

	httpd->max_connections = max_connections;
	httpd->connections = calloc(max_connections, sizeof(http_connection_t));
	if (!httpd->connections) {
		free(httpd);
		return NULL;
	}

	/* Use the logger provided */
	httpd->logger = logger;

	/* Save callback pointers */
	memcpy(&httpd->callbacks, callbacks, sizeof(httpd_callbacks_t));

	/* Initial status joined */
	httpd->running = 0;
	httpd->joined = 1;
	httpd->server_fd = SOCKET_HANDLE_INVALID;
	MUTEX_CREATE(httpd->run_mutex);
	MUTEX_CREATE(httpd->stop_mutex);
	MUTEX_CREATE(httpd->connections_mutex);
#ifdef WIN32
	if (!httpd->run_mutex || !httpd->stop_mutex || !httpd->connections_mutex) {
		if (httpd->run_mutex) MUTEX_DESTROY(httpd->run_mutex);
		if (httpd->stop_mutex) MUTEX_DESTROY(httpd->stop_mutex);
		if (httpd->connections_mutex) MUTEX_DESTROY(httpd->connections_mutex);
		free(httpd->connections);
		free(httpd);
		return NULL;
	}
#endif

	return httpd;
}

void
httpd_destroy(httpd_t *httpd)
{
	if (httpd) {
		httpd_stop(httpd);

		MUTEX_DESTROY(httpd->run_mutex);
		MUTEX_DESTROY(httpd->stop_mutex);
		MUTEX_DESTROY(httpd->connections_mutex);
		free(httpd->connections);
		free(httpd);
	}
}

static int
httpd_is_stopping(httpd_t *httpd)
{
	int running;

	MUTEX_LOCK(httpd->run_mutex);
	running = httpd->running;
	MUTEX_UNLOCK(httpd->run_mutex);
	return !running;
}

static int
httpd_add_connection(httpd_t *httpd, socket_handle_t fd, unsigned char *local, int local_len, unsigned char *remote, int remote_len)
{
	void *user_data;
	int i;

	for (i=0; i<httpd->max_connections; i++) {
		if (!httpd->connections[i].connected) {
			break;
		}
	}
	if (i == httpd->max_connections) {
		logger_log(httpd->logger, LOGGER_INFO, "Max connections reached");
		return -1;
	}

	user_data = httpd->callbacks.conn_init(httpd->callbacks.opaque, local, local_len, remote, remote_len);
	if (!user_data) {
		logger_log(httpd->logger, LOGGER_ERR, "Error initializing HTTP request handler");
		return -1;
	}

	httpd->open_connections++;
	MUTEX_LOCK(httpd->connections_mutex);
	httpd->connections[i].socket_fd = fd;
	httpd->connections[i].connected = 1;
	httpd->connections[i].close_requested = 0;
	httpd->connections[i].user_data = user_data;
	httpd->connections[i].request = NULL;
	httpd->connections[i].last_activity = httpd_now_ms();
	MUTEX_UNLOCK(httpd->connections_mutex);
	return 0;
}

static void
httpd_accept_connection(httpd_t *httpd)
{
	struct sockaddr_storage remote_saddr;
	socklen_t remote_saddrlen;
	struct sockaddr_storage local_saddr;
	socklen_t local_saddrlen;
	unsigned char *local, *remote;
	int local_len, remote_len;
	socket_handle_t fd;
#ifdef WIN32
	DWORD send_timeout = SEND_TIMEOUT_MS;
#else
	struct timeval send_timeout = { SEND_TIMEOUT_MS / 1000, 0 };
#endif

	remote_saddrlen = sizeof(remote_saddr);
	fd = accept(httpd->server_fd, (struct sockaddr *)&remote_saddr, &remote_saddrlen);
	if (fd == SOCKET_HANDLE_INVALID) {
		if (!httpd_is_stopping(httpd)) {
			logger_log(httpd->logger, LOGGER_WARNING, "Error accepting connection %d", SOCKET_GET_ERROR());
		}
		return;
	}

	local_saddrlen = sizeof(local_saddr);
	if (getsockname(fd, (struct sockaddr *)&local_saddr, &local_saddrlen) == -1) {
		closesocket(fd);
		return;
	}

	netutils_no_inherit(fd);
	netutils_set_keepalive(fd, KEEPALIVE_IDLE_MS, KEEPALIVE_INTERVAL_MS);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&send_timeout, sizeof(send_timeout));

	logger_log(httpd->logger, LOGGER_INFO, "Accepted client on socket %llu", (unsigned long long)fd);
	local = netutils_get_address(&local_saddr, &local_len);
	remote = netutils_get_address(&remote_saddr, &remote_len);

	if (httpd_add_connection(httpd, fd, local, local_len, remote, remote_len) == -1) {
		shutdown(fd, SHUT_RDWR);
		closesocket(fd);
	}
}

static void
httpd_remove_connection(httpd_t *httpd, http_connection_t *connection)
{
	if (connection->request) {
		http_request_destroy(connection->request);
		connection->request = NULL;
	}
	httpd->callbacks.conn_destroy(connection->user_data);
	MUTEX_LOCK(httpd->connections_mutex);
	shutdown(connection->socket_fd, SHUT_WR);
	closesocket(connection->socket_fd);
	connection->connected = 0;
	MUTEX_UNLOCK(httpd->connections_mutex);
	httpd->open_connections--;
}

void
httpd_close_connection(httpd_t *httpd, void *user_data)
{
	int i;

	assert(httpd);

	/* The lock keeps the descriptor from being closed and reused while it is
	 * shut down here. The shutdown ends a send that is under way; the server
	 * thread removes the connection. */
	MUTEX_LOCK(httpd->connections_mutex);
	for (i = 0; i < httpd->max_connections; i++) {
		if (httpd->connections[i].connected && httpd->connections[i].user_data == user_data) {
			httpd->connections[i].close_requested = 1;
			shutdown(httpd->connections[i].socket_fd, SHUT_RDWR);
			break;
		}
	}
	MUTEX_UNLOCK(httpd->connections_mutex);
}

static void
httpd_remove_closed_connections(httpd_t *httpd)
{
	int i;

	for (i=0; i<httpd->max_connections; i++) {
		http_connection_t *connection = &httpd->connections[i];
		int close_requested;

		MUTEX_LOCK(httpd->connections_mutex);
		close_requested = connection->connected && connection->close_requested;
		MUTEX_UNLOCK(httpd->connections_mutex);
		if (close_requested) {
			logger_log(httpd->logger, LOGGER_INFO, "Closing connection on socket %llu",
				(unsigned long long)connection->socket_fd);
			httpd_remove_connection(httpd, connection);
		}
	}
}

/* Answers the complete request of a connection. Returns 0 if the connection
 * was removed. */
static int
httpd_handle_request(httpd_t *httpd, http_connection_t *connection)
{
	http_response_t *response = NULL;
	int keep = 1;

	httpd->callbacks.conn_request(connection->user_data, connection->request, &response);
	http_request_destroy(connection->request);
	connection->request = NULL;

	if (response) {
		const char *data;
		int datalen;
		int written = 0;

		data = http_response_get_data(response, &datalen);
		while (written < datalen) {
			int ret = send(connection->socket_fd, data+written, datalen-written, 0);
			if (ret <= 0) {
				logger_log(httpd->logger, LOGGER_INFO, "Error sending the response on socket %llu: %d",
					(unsigned long long)connection->socket_fd, SOCKET_GET_ERROR());
				keep = 0;
				break;
			}
			written += ret;
		}

		if (keep && http_response_get_disconnect(response)) {
			logger_log(httpd->logger, LOGGER_INFO, "Disconnecting on software request");
			keep = 0;
		}
	} else {
		logger_log(httpd->logger, LOGGER_INFO, "Didn't get response");
	}
	http_response_destroy(response);
	if (!keep) {
		httpd_remove_connection(httpd, connection);
	}
	return keep;
}

static void
httpd_receive(httpd_t *httpd, http_connection_t *connection)
{
	char buffer[4096];
	int received;
	int offset = 0;

	received = recv(connection->socket_fd, buffer, sizeof(buffer), 0);
	if (received <= 0) {
		if (received == 0) {
			logger_log(httpd->logger, LOGGER_INFO, "Connection closed for socket %llu",
				(unsigned long long)connection->socket_fd);
		} else {
			logger_log(httpd->logger, LOGGER_INFO, "Error receiving data on socket %llu: %d",
				(unsigned long long)connection->socket_fd, SOCKET_GET_ERROR());
		}
		httpd_remove_connection(httpd, connection);
		return;
	}
	connection->last_activity = httpd_now_ms();

	/* One read can hold the end of a request and the start of the next. */
	while (offset < received) {
		int consumed;

		if (!connection->request) {
			connection->request = http_request_init();
			if (!connection->request) {
				httpd_remove_connection(httpd, connection);
				return;
			}
		}

		consumed = http_request_add_data(connection->request, buffer+offset, received-offset);
		if (http_request_has_error(connection->request)) {
			logger_log(httpd->logger, LOGGER_INFO, "Error in parsing: %s", http_request_get_error_name(connection->request));
			httpd_remove_connection(httpd, connection);
			return;
		}
		offset += consumed;

		if (!http_request_is_complete(connection->request)) {
			/* The parser took everything and waits for more data. */
			return;
		}
		if (!httpd_handle_request(httpd, connection)) {
			return;
		}
	}
}

static void
httpd_close_idle_connections(httpd_t *httpd)
{
	const uint64_t now = httpd_now_ms();
	int i;

	if (!httpd->callbacks.conn_idle) {
		return;
	}
	for (i=0; i<httpd->max_connections; i++) {
		http_connection_t *connection = &httpd->connections[i];
		uint64_t idle;

		if (!connection->connected) {
			continue;
		}
		idle = now - connection->last_activity;
		if (httpd->callbacks.conn_idle(connection->user_data, idle > 0xffffffffu ? 0xffffffffu : (unsigned int)idle)) {
			logger_log(httpd->logger, LOGGER_INFO, "Closing idle connection on socket %llu",
				(unsigned long long)connection->socket_fd);
			httpd_remove_connection(httpd, connection);
		}
	}
}

static THREAD_RETVAL
httpd_thread(void *arg)
{
	httpd_t *httpd = arg;
	uint64_t last_idle_check = httpd_now_ms();
	int poll_failures = 0;
	int i;

	assert(httpd);

	while (!httpd_is_stopping(httpd)) {
		fd_set rfds;
		struct timeval tv;
		socket_handle_t nfds = httpd->server_fd;
		int ret;

		tv.tv_sec = 0;
		tv.tv_usec = POLL_INTERVAL_MS * 1000;

		FD_ZERO(&rfds);
		FD_SET(httpd->server_fd, &rfds);
		for (i=0; i<httpd->max_connections; i++) {
			if (!httpd->connections[i].connected) {
				continue;
			}
			FD_SET(httpd->connections[i].socket_fd, &rfds);
			if (nfds < httpd->connections[i].socket_fd) {
				nfds = httpd->connections[i].socket_fd;
			}
		}

		ret = select((int)(nfds+1), &rfds, NULL, NULL, &tv);
		if (ret == -1) {
			if (httpd_is_stopping(httpd)) {
				break;
			}
			logger_log(httpd->logger, LOGGER_ERR, "Error in select %d", SOCKET_GET_ERROR());
			if (++poll_failures >= MAX_POLL_FAILURES) {
				MUTEX_LOCK(httpd->run_mutex);
				httpd->failed = 1;
				MUTEX_UNLOCK(httpd->run_mutex);
				break;
			}
			sleepms(POLL_INTERVAL_MS);
			continue;
		}
		poll_failures = 0;

		if (ret > 0) {
			if (FD_ISSET(httpd->server_fd, &rfds)) {
				httpd_accept_connection(httpd);
			}
			for (i=0; i<httpd->max_connections; i++) {
				http_connection_t *connection = &httpd->connections[i];

				if (connection->connected && FD_ISSET(connection->socket_fd, &rfds)) {
					httpd_receive(httpd, connection);
				}
			}
		}

		httpd_remove_closed_connections(httpd);

		if (httpd_now_ms() - last_idle_check >= IDLE_CHECK_INTERVAL_MS) {
			last_idle_check = httpd_now_ms();
			httpd_close_idle_connections(httpd);
		}
	}

	/* Remove all connections that are still connected */
	for (i=0; i<httpd->max_connections; i++) {
		http_connection_t *connection = &httpd->connections[i];

		if (!connection->connected) {
			continue;
		}
		logger_log(httpd->logger, LOGGER_INFO, "Removing connection for socket %llu",
			(unsigned long long)connection->socket_fd);
		httpd_remove_connection(httpd, connection);
	}

	closesocket(httpd->server_fd);
	httpd->server_fd = SOCKET_HANDLE_INVALID;

	logger_log(httpd->logger, LOGGER_INFO, "Exiting HTTP thread");

	return 0;
}

int
httpd_start(httpd_t *httpd, unsigned short *port)
{
	/* How many connection attempts are kept in queue */
	int backlog = 16;

	assert(httpd);
	assert(port);

	MUTEX_LOCK(httpd->run_mutex);
	if (httpd->running || !httpd->joined) {
		MUTEX_UNLOCK(httpd->run_mutex);
		return 0;
	}

	httpd->server_fd = netutils_init_socket(port, 0, 0);
	if (httpd->server_fd == SOCKET_HANDLE_INVALID) {
		const int error = SOCKET_GET_ERROR();
		logger_log(httpd->logger, LOGGER_ERR, "Error initialising socket for port %u: %d", (unsigned int)*port, error);
		MUTEX_UNLOCK(httpd->run_mutex);
		return (error == SOCKET_ERRORNAME(EADDRINUSE) || error == SOCKET_ERRORNAME(EACCES))
			? HTTPD_ERROR_PORT_IN_USE : -1;
	}

	if (listen(httpd->server_fd, backlog) == -1) {
		logger_log(httpd->logger, LOGGER_ERR, "Error listening to socket: %d", SOCKET_GET_ERROR());
		closesocket(httpd->server_fd);
		httpd->server_fd = SOCKET_HANDLE_INVALID;
		MUTEX_UNLOCK(httpd->run_mutex);
		return -2;
	}
	logger_log(httpd->logger, LOGGER_INFO, "Initialized server socket");

	/* Set values correctly and create new thread */
	httpd->running = 1;
	httpd->joined = 0;
	httpd->failed = 0;
	THREAD_CREATE(httpd->thread, httpd_thread, httpd);
	if (!httpd->thread) {
		logger_log(httpd->logger, LOGGER_ERR, "Error creating the server thread");
		httpd->running = 0;
		httpd->joined = 1;
		closesocket(httpd->server_fd);
		httpd->server_fd = SOCKET_HANDLE_INVALID;
		MUTEX_UNLOCK(httpd->run_mutex);
		return -1;
	}
	MUTEX_UNLOCK(httpd->run_mutex);

	return 1;
}

int
httpd_is_running(httpd_t *httpd)
{
	int running;

	assert(httpd);

	MUTEX_LOCK(httpd->run_mutex);
	running = httpd->running && !httpd->failed;
	MUTEX_UNLOCK(httpd->run_mutex);

	return running;
}

void
httpd_stop(httpd_t *httpd)
{
	int i;

	assert(httpd);

	MUTEX_LOCK(httpd->stop_mutex);
	MUTEX_LOCK(httpd->run_mutex);
	if (httpd->joined) {
		MUTEX_UNLOCK(httpd->run_mutex);
		MUTEX_UNLOCK(httpd->stop_mutex);
		return;
	}
	logger_log(httpd->logger, LOGGER_INFO, "Stopping server socket...");
	httpd->running = 0;
	MUTEX_UNLOCK(httpd->run_mutex);

	/* The thread notices the flag within one poll interval. A send that is
	 * stuck on a peer that stopped reading only returns once its socket is
	 * shut down. */
	MUTEX_LOCK(httpd->connections_mutex);
	for (i = 0; i < httpd->max_connections; i++) {
		if (httpd->connections[i].connected) {
			shutdown(httpd->connections[i].socket_fd, SHUT_RDWR);
		}
	}
	MUTEX_UNLOCK(httpd->connections_mutex);

	THREAD_JOIN(httpd->thread);

	MUTEX_LOCK(httpd->run_mutex);
	httpd->joined = 1;
	MUTEX_UNLOCK(httpd->run_mutex);

	logger_log(httpd->logger, LOGGER_INFO, "Server socket stopped");
	MUTEX_UNLOCK(httpd->stop_mutex);
}
