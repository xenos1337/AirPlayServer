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

#ifndef HTTPD_H
#define HTTPD_H

#include "logger.h"
#include "http_request.h"
#include "http_response.h"

typedef struct httpd_s httpd_t;

/* Every callback runs on the server thread. */
struct httpd_callbacks_s {
	void* opaque;
	void* (*conn_init)(void *opaque, unsigned char *local, int locallen, unsigned char *remote, int remotelen);
	void  (*conn_request)(void *ptr, http_request_t *request, http_response_t **response);
	void  (*conn_destroy)(void *ptr);
	/* Optional. Called about once a second for every connection with the
	 * time since it last sent anything; return non-zero to close it. */
	int   (*conn_idle)(void *ptr, unsigned int idle_ms);
};
typedef struct httpd_callbacks_s httpd_callbacks_t;

/* httpd_start: another program already listens on the port. */
#define HTTPD_ERROR_PORT_IN_USE (-3)

httpd_t *httpd_init(logger_t *logger, httpd_callbacks_t *callbacks, int max_connections);

/* 1 while the server thread accepts connections; 0 before start, after stop
 * and once the thread gave up on a broken listener. */
int httpd_is_running(httpd_t *httpd);

/* Returns 1 on success, 0 if already started, a negative value on failure. */
int httpd_start(httpd_t *httpd, unsigned short *port);
void httpd_stop(httpd_t *httpd);
/* Ends the connection whose conn_init returned user_data. Any thread. */
void httpd_close_connection(httpd_t *httpd, void *user_data);

void httpd_destroy(httpd_t *httpd);


#endif
