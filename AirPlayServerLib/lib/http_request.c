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
#include <ctype.h>
#include <limits.h>
#include <assert.h>

#include "http_request.h"
#include "http_parser.h"

/* Senders use a few hundred bytes of URL and headers; the largest body is a
 * cover image. */
#define MAX_URL_LENGTH 2048
#define MAX_HEADER_COUNT 64
#define MAX_HEADER_LENGTH 4096

struct http_request_s {
	http_parser parser;
	http_parser_settings parser_settings;

	const char *method;
	char *url;
	size_t urllen;
	char protocol[32];

	/* Names at even indices, values at odd ones. */
	char **headers;
	size_t *header_lengths;
	int headers_size;
	int headers_index;

	char *data;
	int datalen;
	int datasize;

	int complete;
};

/* Appends length bytes to a NUL-terminated string of *current_length bytes.
 * Returns -1 if it would exceed limit or memory runs out. */
static int
append_text(char **text, size_t *current_length, const char *at, size_t length, size_t limit)
{
	char *grown;

	if (length > limit || *current_length > limit - length) {
		return -1;
	}
	grown = realloc(*text, *current_length + length + 1);
	if (!grown) {
		return -1;
	}
	memcpy(grown + *current_length, at, length);
	*current_length += length;
	grown[*current_length] = '\0';
	*text = grown;
	return 0;
}

static int
on_url(http_parser *parser, const char *at, size_t length)
{
	http_request_t *request = parser->data;

	return append_text(&request->url, &request->urllen, at, length, MAX_URL_LENGTH);
}

static int
append_header(http_request_t *request, const char *at, size_t length)
{
	const int index = request->headers_index;

	return append_text(&request->headers[index], &request->header_lengths[index],
		at, length, MAX_HEADER_LENGTH);
}

static int
on_header_field(http_parser *parser, const char *at, size_t length)
{
	http_request_t *request = parser->data;

	/* Check if our index is a value */
	if (request->headers_index%2 == 1) {
		request->headers_index++;
	}

	/* Allocate space for new field-value pair */
	if (request->headers_index == request->headers_size) {
		char **headers;
		size_t *lengths;

		if (request->headers_size >= MAX_HEADER_COUNT * 2) {
			return -1;
		}
		headers = realloc(request->headers, (request->headers_size + 2) * sizeof(char *));
		if (!headers) {
			return -1;
		}
		request->headers = headers;
		lengths = realloc(request->header_lengths, (request->headers_size + 2) * sizeof(size_t));
		if (!lengths) {
			return -1;
		}
		request->header_lengths = lengths;
		request->headers[request->headers_size] = NULL;
		request->headers[request->headers_size + 1] = NULL;
		request->header_lengths[request->headers_size] = 0;
		request->header_lengths[request->headers_size + 1] = 0;
		request->headers_size += 2;
	}
	return append_header(request, at, length);
}

static int
on_header_value(http_parser *parser, const char *at, size_t length)
{
	http_request_t *request = parser->data;

	/* Check if our index is a field */
	if (request->headers_index%2 == 0) {
		request->headers_index++;
	}
	return append_header(request, at, length);
}

static int
on_headers_complete(http_parser *parser)
{
	http_request_t *request = parser->data;
	int i;

	/* A header without a value still needs one for http_request_get_header. */
	for (i = 0; i < request->headers_size; i++) {
		if (request->headers[i] == NULL) {
			request->headers[i] = calloc(1, 1);
			if (!request->headers[i]) {
				return -1;
			}
		}
	}

	/* Refuse an oversized body before any of it is stored. Chunked bodies,
	 * which have no declared length, are bounded in on_body. */
	if (!(parser->flags & F_CHUNKED) && parser->content_length != ULLONG_MAX &&
		parser->content_length > HTTP_REQUEST_MAX_BODY) {
		return -1;
	}
	return 0;
}

static int
on_body(http_parser *parser, const char *at, size_t length)
{
	http_request_t *request = parser->data;

	if (length > (size_t)(HTTP_REQUEST_MAX_BODY - request->datalen)) {
		return -1;
	}
	if (request->datalen + (int)length > request->datasize) {
		int size = request->datasize ? request->datasize : 1024;
		char *data;

		while (size < request->datalen + (int)length) {
			size *= 2;
		}
		data = realloc(request->data, size);
		if (!data) {
			return -1;
		}
		request->data = data;
		request->datasize = size;
	}

	memcpy(request->data+request->datalen, at, length);
	request->datalen += (int)length;
	return 0;
}

static int
on_message_complete(http_parser *parser)
{
	http_request_t *request = parser->data;

	request->method = http_method_str(request->parser.method);
	snprintf(request->protocol, sizeof(request->protocol), "%s/%u.%u",
		request->parser.is_rtsp ? "RTSP" : "HTTP",
		(unsigned int)request->parser.http_major,
		(unsigned int)request->parser.http_minor);
	request->complete = 1;
	/* Stop here so that bytes of a following request stay unparsed. */
	http_parser_pause(parser, 1);
	return 0;
}

static int
header_name_equals(const char *left, const char *right)
{
	while (*left != '\0' && *right != '\0') {
		if (tolower((unsigned char)*left) != tolower((unsigned char)*right)) {
			return 0;
		}
		++left;
		++right;
	}
	return *left == *right;
}

http_request_t *
http_request_init(void)
{
	http_request_t *request;

	request = calloc(1, sizeof(http_request_t));
	if (!request) {
		return NULL;
	}
	http_parser_init(&request->parser, HTTP_REQUEST);
	request->parser.data = request;

	request->parser_settings.on_url = &on_url;
	request->parser_settings.on_header_field = &on_header_field;
	request->parser_settings.on_header_value = &on_header_value;
	request->parser_settings.on_headers_complete = &on_headers_complete;
	request->parser_settings.on_body = &on_body;
	request->parser_settings.on_message_complete = &on_message_complete;

	return request;
}

void
http_request_destroy(http_request_t *request)
{
	int i;

	if (request) {
		free(request->url);
		for (i=0; i<request->headers_size; i++) {
			free(request->headers[i]);
		}
		free(request->headers);
		free(request->header_lengths);
		free(request->data);
		free(request);
	}
}

int
http_request_add_data(http_request_t *request, const char *data, int datalen)
{
	assert(request);

	if (request->complete) {
		return 0;
	}
	return (int)http_parser_execute(&request->parser,
	                                &request->parser_settings,
	                                data, datalen);
}

int
http_request_is_complete(http_request_t *request)
{
	assert(request);
	return request->complete;
}

int
http_request_has_error(http_request_t *request)
{
	enum http_errno error;

	assert(request);
	error = HTTP_PARSER_ERRNO(&request->parser);
	/* The parser is paused on purpose once the request is complete. */
	return error != HPE_OK && !(error == HPE_PAUSED && request->complete);
}

const char *
http_request_get_error_name(http_request_t *request)
{
	assert(request);
	return http_errno_name(HTTP_PARSER_ERRNO(&request->parser));
}

const char *
http_request_get_method(http_request_t *request)
{
	assert(request);
	return request->method;
}

const char *
http_request_get_url(http_request_t *request)
{
	assert(request);
	return request->url;
}

const char *
http_request_get_protocol(http_request_t *request)
{
	assert(request);
	return request->protocol[0] != '\0' ? request->protocol : NULL;
}

const char *
http_request_get_header(http_request_t *request, const char *name)
{
	int i;

	assert(request);

	for (i=0; i+1<request->headers_size; i+=2) {
		if (request->headers[i] && header_name_equals(request->headers[i], name)) {
			return request->headers[i+1];
		}
	}
	return NULL;
}

int
http_request_get_header_count(http_request_t *request)
{
	assert(request);
	return request->headers_size / 2;
}

const char *
http_request_get_header_name(http_request_t *request, int index)
{
	assert(request);
	if (index < 0 || index >= request->headers_size / 2) {
		return NULL;
	}
	return request->headers[index * 2];
}

const char *
http_request_get_data(http_request_t *request, int *datalen)
{
	assert(request);

	if (datalen) {
		*datalen = request->datalen;
	}
	return request->data;
}
