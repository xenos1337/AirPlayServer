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

#include "plist/plist/plist.h"
#include <ctype.h>
#include <stdlib.h>
/* This file should be only included from raop.c as it defines static handler
 * functions and depends on raop internals */

/* A handler may replace *response to answer with another status. */
typedef void (*raop_handler_t)(raop_conn_t *, http_request_t *,
                               http_response_t **, char **, int *);

static void
raop_handler_info(raop_conn_t *conn,
					   http_request_t *request, http_response_t **response,
					   char **response_data, int *response_datalen)
{
	// Binary plist with display capabilities and the mirroring-only feature mask
	// from GLOBAL_FEATURES_1/GLOBAL_FEATURES_2. The mask is replaced below when
	// the receiver also plays videos from a URL.
	char info[] = {0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xdf, 0x10, 0x0f, 0x01, 0x02, 0x03, 0x04, 0x05
			, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x19, 0x21, 0x22, 0x34, 0x35
			, 0x35, 0x21, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x5c, 0x61, 0x75, 0x64, 0x69, 0x6f, 0x46
			, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x73, 0x5e, 0x61, 0x75, 0x64, 0x69, 0x6f, 0x4c, 0x61, 0x74, 0x65
			, 0x6e, 0x63, 0x69, 0x65, 0x73, 0x58, 0x64, 0x65, 0x76, 0x69, 0x63, 0x65, 0x49, 0x44, 0x58, 0x64
			, 0x69, 0x73, 0x70, 0x6c, 0x61, 0x79, 0x73, 0x58, 0x66, 0x65, 0x61, 0x74, 0x75, 0x72, 0x65, 0x73
			, 0x5f, 0x10, 0x11, 0x6b, 0x65, 0x65, 0x70, 0x41, 0x6c, 0x69, 0x76, 0x65, 0x4c, 0x6f, 0x77, 0x50
			, 0x6f, 0x77, 0x65, 0x72, 0x5f, 0x10, 0x18, 0x6b, 0x65, 0x65, 0x70, 0x41, 0x6c, 0x69, 0x76, 0x65
			, 0x53, 0x65, 0x6e, 0x64, 0x53, 0x74, 0x61, 0x74, 0x73, 0x41, 0x73, 0x42, 0x6f, 0x64, 0x79, 0x5a
			, 0x6d, 0x61, 0x63, 0x41, 0x64, 0x64, 0x72, 0x65, 0x73, 0x73, 0x55, 0x6d, 0x6f, 0x64, 0x65, 0x6c
			, 0x54, 0x6e, 0x61, 0x6d, 0x65, 0x52, 0x70, 0x69, 0x52, 0x70, 0x6b, 0x5d, 0x73, 0x6f, 0x75, 0x72
			, 0x63, 0x65, 0x56, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e, 0x5b, 0x73, 0x74, 0x61, 0x74, 0x75, 0x73
			, 0x46, 0x6c, 0x61, 0x67, 0x73, 0x52, 0x76, 0x76, 0xa2, 0x11, 0x17, 0xd3, 0x12, 0x13, 0x14, 0x15
			, 0x15, 0x16, 0x5f, 0x10, 0x11, 0x61, 0x75, 0x64, 0x69, 0x6f, 0x49, 0x6e, 0x70, 0x75, 0x74, 0x46
			, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x73, 0x5f, 0x10, 0x12, 0x61, 0x75, 0x64, 0x69, 0x6f, 0x4f, 0x75
			, 0x74, 0x70, 0x75, 0x74, 0x46, 0x6f, 0x72, 0x6d, 0x61, 0x74, 0x73, 0x54, 0x74, 0x79, 0x70, 0x65
			, 0x12, 0x01, 0xff, 0xff, 0xfc, 0x10, 0x64, 0xd3, 0x12, 0x13, 0x14, 0x15, 0x15, 0x18, 0x10, 0x65
			, 0xa2, 0x1a, 0x20, 0xd4, 0x1b, 0x1c, 0x1d, 0x14, 0x1e, 0x1f, 0x1f, 0x16, 0x59, 0x61, 0x75, 0x64
			, 0x69, 0x6f, 0x54, 0x79, 0x70, 0x65, 0x5f, 0x10, 0x12, 0x69, 0x6e, 0x70, 0x75, 0x74, 0x4c, 0x61
			, 0x74, 0x65, 0x6e, 0x63, 0x79, 0x4d, 0x69, 0x63, 0x72, 0x6f, 0x73, 0x5f, 0x10, 0x13, 0x6f, 0x75
			, 0x74, 0x70, 0x75, 0x74, 0x4c, 0x61, 0x74, 0x65, 0x6e, 0x63, 0x79, 0x4d, 0x69, 0x63, 0x72, 0x6f
			, 0x73, 0x57, 0x64, 0x65, 0x66, 0x61, 0x75, 0x6c, 0x74, 0x08, 0xd4, 0x1b, 0x1c, 0x1d, 0x14, 0x1e
			, 0x1f, 0x1f, 0x18, 0x5f, 0x10, 0x11, 0x61, 0x61, 0x3a, 0x35, 0x34, 0x3a, 0x30, 0x31, 0x3a, 0x61
			, 0x66, 0x3a, 0x63, 0x33, 0x3a, 0x63, 0x31, 0xa1, 0x23, 0xdc, 0x05, 0x24, 0x25, 0x26, 0x27, 0x28
			, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x1f, 0x30, 0x31, 0x1f, 0x31, 0x1f, 0x32, 0x33
			, 0x1f, 0x33, 0x56, 0x68, 0x65, 0x69, 0x67, 0x68, 0x74, 0x5e, 0x68, 0x65, 0x69, 0x67, 0x68, 0x74
			, 0x50, 0x68, 0x79, 0x73, 0x69, 0x63, 0x61, 0x6c, 0x5c, 0x68, 0x65, 0x69, 0x67, 0x68, 0x74, 0x50
			, 0x69, 0x78, 0x65, 0x6c, 0x73, 0x56, 0x6d, 0x61, 0x78, 0x46, 0x50, 0x53, 0x5b, 0x6f, 0x76, 0x65
			, 0x72, 0x73, 0x63, 0x61, 0x6e, 0x6e, 0x65, 0x64, 0x5b, 0x72, 0x65, 0x66, 0x72, 0x65, 0x73, 0x68
			, 0x52, 0x61, 0x74, 0x65, 0x58, 0x72, 0x6f, 0x74, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x54, 0x75, 0x75
			, 0x69, 0x64, 0x55, 0x77, 0x69, 0x64, 0x74, 0x68, 0x5d, 0x77, 0x69, 0x64, 0x74, 0x68, 0x50, 0x68
			, 0x79, 0x73, 0x69, 0x63, 0x61, 0x6c, 0x5b, 0x77, 0x69, 0x64, 0x74, 0x68, 0x50, 0x69, 0x78, 0x65
			, 0x6c, 0x73, 0x10, 0x0e, 0x11, 0x05, 0xa0, 0x10, 0x3c, 0x5f, 0x10, 0x24, 0x65, 0x30, 0x66, 0x66
			, 0x38, 0x61, 0x32, 0x37, 0x2d, 0x36, 0x37, 0x33, 0x38, 0x2d, 0x33, 0x64, 0x35, 0x36, 0x2d, 0x38
			, 0x61, 0x31, 0x36, 0x2d, 0x63, 0x63, 0x35, 0x33, 0x61, 0x61, 0x63, 0x65, 0x65, 0x39, 0x32, 0x35
			, 0x11, 0x0d, 0x70, 0x13, 0x00, 0x00, 0x00, 0x00, 0x5a, 0x7f, 0xfe, 0xe6, 0x10, 0x01, 0x5a, 0x41
			, 0x70, 0x70, 0x6c, 0x65, 0x54, 0x56, 0x36, 0x2c, 0x32, 0x57, 0x41, 0x70, 0x70, 0x6c, 0x65, 0x54
			, 0x56, 0x5f, 0x10, 0x24, 0x32, 0x65, 0x33, 0x38, 0x38, 0x30, 0x30, 0x36, 0x2d, 0x31, 0x33, 0x62
			, 0x61, 0x2d, 0x34, 0x30, 0x34, 0x31, 0x2d, 0x39, 0x61, 0x36, 0x37, 0x2d, 0x32, 0x35, 0x64, 0x64
			, 0x34, 0x61, 0x34, 0x33, 0x64, 0x35, 0x33, 0x36, 0x4f, 0x10, 0x20, 0xb0, 0x77, 0x27, 0xd6, 0xf6
			, 0xcd, 0x6e, 0x08, 0xb5, 0x8e, 0xde, 0x52, 0x5e, 0xc3, 0xcd, 0xea, 0xa2, 0x52, 0xad, 0x9f, 0x68
			, 0x3f, 0xeb, 0x21, 0x2e, 0xf8, 0xa2, 0x05, 0x24, 0x65, 0x54, 0xe7, 0x56, 0x32, 0x32, 0x30, 0x2e
			, 0x36, 0x38, 0x10, 0x04, 0x10, 0x02, 0x00, 0x08, 0x00, 0x29, 0x00, 0x36, 0x00, 0x45, 0x00, 0x4e
			, 0x00, 0x57, 0x00, 0x60, 0x00, 0x74, 0x00, 0x8f, 0x00, 0x9a, 0x00, 0xa0, 0x00, 0xa5, 0x00, 0xa8
			, 0x00, 0xab, 0x00, 0xb9, 0x00, 0xc5, 0x00, 0xc8, 0x00, 0xcb, 0x00, 0xd2, 0x00, 0xe6, 0x00, 0xfb
			, 0x01, 0x00, 0x01, 0x05, 0x01, 0x07, 0x01, 0x0e, 0x01, 0x10, 0x01, 0x13, 0x01, 0x1c, 0x01, 0x26
			, 0x01, 0x3b, 0x01, 0x51, 0x01, 0x59, 0x01, 0x5a, 0x01, 0x63, 0x01, 0x77, 0x01, 0x79, 0x01, 0x92
			, 0x01, 0x99, 0x01, 0xa8, 0x01, 0xb5, 0x01, 0xbc, 0x01, 0xc8, 0x01, 0xd4, 0x01, 0xdd, 0x01, 0xe2
			, 0x01, 0xe8, 0x01, 0xf6, 0x02, 0x02, 0x02, 0x04, 0x02, 0x07, 0x02, 0x09, 0x02, 0x30, 0x02, 0x33
			, 0x02, 0x3c, 0x02, 0x3e, 0x02, 0x49, 0x02, 0x51, 0x02, 0x78, 0x02, 0x9b, 0x02, 0xa2, 0x02, 0xa4
			, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3d
			, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xa6
	};
	// Keep mirroring negotiation aligned with the model advertised through Bonjour
	// and /server-info. The binary template remains as a safe fallback.
	plist_t info_node = NULL;
	uint32_t info_len = 0;
	*response_data = NULL;
	*response_datalen = 0;

	plist_from_bin(info, (uint32_t)sizeof(info), &info_node);
	if (info_node != NULL) {
		unsigned char public_key[32];
		plist_dict_set_item(info_node, "model", plist_new_string(GLOBAL_MODEL));
		if (conn->raop->video_supported) {
			plist_dict_set_item(info_node, "features",
				plist_new_uint(((uint64_t)GLOBAL_FEATURES_2 << 32) | GLOBAL_FEATURES_1 | GLOBAL_FEATURES_VIDEO));
		}
		if (conn->raop->name[0] != '\0') {
			plist_dict_set_item(info_node, "name", plist_new_string(conn->raop->name));
		}
		if (conn->raop->deviceid[0] != '\0') {
			plist_dict_set_item(info_node, "deviceID", plist_new_string(conn->raop->deviceid));
			plist_dict_set_item(info_node, "macAddress", plist_new_string(conn->raop->deviceid));
		}
		pairing_get_public_key(conn->raop->pairing, public_key);
		plist_dict_set_item(info_node, "pk", plist_new_data((const char*)public_key, sizeof(public_key)));
		plist_dict_set_item(info_node, "maxFPS", plist_new_uint(GLOBAL_DISPLAY_MAX_FPS));
		plist_dict_set_item(info_node, "refreshRate",
			plist_new_real(1.0 / (double)GLOBAL_DISPLAY_REFRESH_RATE));
		plist_to_bin(info_node, response_data, &info_len);
		plist_free(info_node);
	}

	if (*response_data == NULL || info_len == 0) {
		if (*response_data != NULL) {
			free(*response_data);
			*response_data = NULL;
		}
		*response_data = malloc(sizeof(info));
		if (*response_data != NULL) {
			memcpy(*response_data, info, sizeof(info));
			info_len = (uint32_t)sizeof(info);
		}
	}

	if (*response_data != NULL) {
        http_response_add_header(*response, "Content-Type", "application/x-apple-binary-plist");
		*response_datalen = (int)info_len;
	}
}

/* Typed access to values of a property list that came from a sender. */
static int
raop_plist_get_uint(plist_t node, uint64_t *value)
{
	if (!PLIST_IS_UINT(node)) {
		return 0;
	}
	plist_get_uint_val(node, value);
	return 1;
}

/* Returns a copy the caller frees, or NULL if the key holds no string. */
static char *
raop_plist_dup_string(plist_t dict, const char *key)
{
	plist_t node = plist_dict_get_item(dict, key);
	char *value = NULL;

	if (PLIST_IS_STRING(node)) {
		plist_get_string_val(node, &value);
	}
	return value;
}

/* Logs the keys of a dictionary from a sender on one line. Data values, which
 * hold keys, are logged by their size only. */
static void
raop_log_plist_dict(logger_t *logger, const char *prefix, plist_t dict)
{
	char line[1024];
	size_t used;
	plist_dict_iter iter = NULL;

	used = (size_t)snprintf(line, sizeof(line), "%s", prefix);
	if (!PLIST_IS_DICT(dict)) {
		logger_log(logger, LOGGER_INFO, "%s (no dictionary)", prefix);
		return;
	}
	plist_dict_new_iter(dict, &iter);
	while (iter != NULL && used < sizeof(line) - 1) {
		char *key = NULL;
		plist_t value = NULL;
		char text[128];

		plist_dict_next_item(dict, iter, &key, &value);
		if (key == NULL) {
			break;
		}
		if (PLIST_IS_UINT(value)) {
			uint64_t number = 0;
			plist_get_uint_val(value, &number);
			snprintf(text, sizeof(text), "%llu", (unsigned long long)number);
		} else if (PLIST_IS_BOOLEAN(value)) {
			uint8_t flag = 0;
			plist_get_bool_val(value, &flag);
			snprintf(text, sizeof(text), "%s", flag ? "true" : "false");
		} else if (PLIST_IS_REAL(value)) {
			double number = 0.0;
			plist_get_real_val(value, &number);
			snprintf(text, sizeof(text), "%g", number);
		} else if (PLIST_IS_STRING(value)) {
			char *string = NULL;
			plist_get_string_val(value, &string);
			snprintf(text, sizeof(text), "\"%s\"", string != NULL ? string : "");
			free(string);
		} else if (PLIST_IS_DATA(value)) {
			char *data = NULL;
			uint64_t length = 0;
			plist_get_data_val(value, &data, &length);
			free(data);
			snprintf(text, sizeof(text), "<%llu bytes>", (unsigned long long)length);
		} else if (PLIST_IS_ARRAY(value)) {
			snprintf(text, sizeof(text), "<array of %u>", plist_array_get_size(value));
		} else if (PLIST_IS_DICT(value)) {
			snprintf(text, sizeof(text), "<dictionary>");
		} else {
			snprintf(text, sizeof(text), "<other>");
		}
		used += (size_t)snprintf(line + used, sizeof(line) - used, " %s=%s", key, text);
		free(key);
	}
	free(iter);
	logger_log(logger, LOGGER_INFO, "%s", line);
}

/* The request body as a property list dictionary, or NULL if it is not one. */
static plist_t
raop_request_plist(http_request_t *request)
{
	const char *data;
	int datalen = 0;
	plist_t root = NULL;

	data = http_request_get_data(request, &datalen);
	if (data == NULL || datalen <= 0 || datalen > MAX_PLIST_SIZE) {
		return NULL;
	}
	plist_from_bin(data, (uint32_t)datalen, &root);
	if (root != NULL && !PLIST_IS_DICT(root)) {
		plist_free(root);
		root = NULL;
	}
	return root;
}

static void
raop_respond_plist(http_response_t **response, plist_t root, char **response_data, int *response_datalen)
{
	uint32_t length = 0;

	plist_to_bin(root, response_data, &length);
	plist_free(root);
	http_response_add_header(*response, "Content-Type", "application/x-apple-binary-plist");
	*response_datalen = *response_data != NULL ? (int)length : 0;
}

static void
raop_pairing_failed(raop_conn_t *conn, http_request_t *request, http_response_t **response, const char *reason)
{
	logger_log(conn->raop->logger, LOGGER_ERR, "%s", reason);
	raop_session_event(conn->raop, RAOP_EVENT_PAIRING_FAILED);
	raop_respond_bad_request(conn, request, response);
}

static void
raop_handler_pairsetup(raop_conn_t *conn,
                       http_request_t *request, http_response_t **response,
                       char **response_data, int *response_datalen)
{
	unsigned char public_key[32];
	const char *data;
	int datalen;

	raop_session_event(conn->raop, RAOP_EVENT_PAIRING_STARTED);
	data = http_request_get_data(request, &datalen);
	if (data == NULL || datalen != 32) {
		raop_pairing_failed(conn, request, response, "Invalid pair-setup data");
		return;
	}

	pairing_get_public_key(conn->raop->pairing, public_key);
    pairing_session_set_setup_status(conn->pairing);

	*response_data = malloc(sizeof(public_key));
	if (*response_data) {
		http_response_add_header(*response, "Content-Type", "application/octet-stream");
		memcpy(*response_data, public_key, sizeof(public_key));
		*response_datalen = sizeof(public_key);
	}
}

static void
raop_handler_pairverify(raop_conn_t *conn,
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
	raop_session_event(conn->raop, RAOP_EVENT_PAIRING_STARTED);

	data = (unsigned char *) http_request_get_data(request, &datalen);
	if (data == NULL || datalen < 4) {
		raop_pairing_failed(conn, request, response, "Invalid pair-verify data");
		return;
	}
	switch (data[0]) {
	case 1:
		if (datalen != 4 + 32 + 32) {
			raop_pairing_failed(conn, request, response, "Invalid pair-verify data");
			return;
		}
		if (pairing_session_handshake(conn->pairing, data + 4, data + 4 + 32) ||
			pairing_session_get_public_key(conn->pairing, public_key) ||
			pairing_session_get_signature(conn->pairing, signature)) {
			raop_pairing_failed(conn, request, response, "Error initializing pair-verify handshake");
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
			raop_pairing_failed(conn, request, response, "Invalid pair-verify data");
			return;
		}

		if (pairing_session_finish(conn->pairing, data + 4)) {
			logger_log(conn->raop->logger, LOGGER_ERR, "Incorrect pair-verify signature");
			raop_session_event(conn->raop, RAOP_EVENT_PAIRING_FAILED);
			http_response_set_disconnect(*response, 1);
			return;
		}
        http_response_add_header(*response, "Content-Type", "application/octet-stream");
		break;
	}
}

static void
raop_handler_fpsetup(raop_conn_t *conn,
                        http_request_t *request, http_response_t **response,
                        char **response_data, int *response_datalen)
{
	const unsigned char *data;
	int datalen;
	int reply_length;
	int failed;

	data = (unsigned char *) http_request_get_data(request, &datalen);
	if (data == NULL || (datalen != 16 && datalen != 164)) {
		logger_log(conn->raop->logger, LOGGER_ERR, "Invalid fp-setup data length");
		raop_respond_bad_request(conn, request, response);
		return;
	}
	reply_length = datalen == 16 ? 142 : 32;
	*response_data = malloc(reply_length);
	if (!*response_data) {
		return;
	}
	failed = datalen == 16
		? fairplay_setup(conn->fairplay, data, (unsigned char *) *response_data)
		: fairplay_handshake(conn->fairplay, data, (unsigned char *) *response_data);
	if (failed) {
		free(*response_data);
		*response_data = NULL;
		logger_log(conn->raop->logger, LOGGER_ERR, "Unsupported fp-setup message");
		raop_respond_bad_request(conn, request, response);
		return;
	}
	http_response_add_header(*response, "Content-Type", "application/octet-stream");
	*response_datalen = reply_length;
}

static void
raop_handler_options(raop_conn_t *conn,
                     http_request_t *request, http_response_t **response,
                     char **response_data, int *response_datalen)
{
	http_response_add_header(*response, "Public", "SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER");
}

/* A stream could not be started. The connection is closed, which ends the
 * session; a session that never ran is given up right away. */
static void
raop_setup_failed(raop_conn_t *conn, http_response_t **response)
{
	raop_conn_sync_session(conn);
	if (!conn->announced) {
		raop_release_session(conn);
	}
	http_response_set_disconnect(*response, 1);
}

/* The first SETUP of a session: the stream keys and a description of the
 * sender. */
static void
raop_setup_session(raop_conn_t *conn, http_request_t *request, http_response_t **response, plist_t root_node)
{
	raop_t *raop = conn->raop;
	unsigned char aesiv[16];
	unsigned char aeskey[16];
	unsigned char ecdh_secret[32];
	unsigned char peer_public_key[32];
	char pairing_fingerprint[65] = {0};
	char *eiv = NULL;
	char *ekey = NULL;
	uint64_t eiv_len = 0;
	uint64_t ekey_len = 0;
	uint64_t timing_rport = 0;
	char *name, *device_id, *model, *os_name, *os_version, *os_build_version, *source_version;
	int valid;
	int allowed = 1;

	plist_get_data_val(plist_dict_get_item(root_node, "eiv"), &eiv, &eiv_len);
	plist_get_data_val(plist_dict_get_item(root_node, "ekey"), &ekey, &ekey_len);
	/* Without a completed fp-setup there is no key to decrypt ekey with. */
	valid = eiv != NULL && eiv_len >= 16 && ekey != NULL && ekey_len >= 72 &&
		fairplay_decrypt(conn->fairplay, (const unsigned char *)ekey, aeskey) == 0;
	if (valid) {
		memcpy(aesiv, eiv, 16);
	}
	free(eiv);
	free(ekey);
	if (!valid) {
		logger_log(raop->logger, LOGGER_ERR, "Invalid SETUP keys (eiv_len = %llu, ekey_len = %llu)",
			(unsigned long long)eiv_len, (unsigned long long)ekey_len);
		http_response_set_disconnect(*response, 1);
		return;
	}
	if (!raop_plist_get_uint(plist_dict_get_item(root_node, "timingPort"), &timing_rport) ||
		timing_rport > 0xffff) {
		timing_rport = 0;
	}
	pairing_get_ecdh_secret_key(conn->pairing, ecdh_secret);

	name = raop_plist_dup_string(root_node, "name");
	device_id = raop_plist_dup_string(root_node, "deviceID");
	model = raop_plist_dup_string(root_node, "model");
	os_name = raop_plist_dup_string(root_node, "osName");
	os_version = raop_plist_dup_string(root_node, "osVersion");
	os_build_version = raop_plist_dup_string(root_node, "osBuildVersion");
	source_version = raop_plist_dup_string(root_node, "sourceVersion");

	/* Only a key the sender proved to own identifies it. */
	if (pairing_session_get_remote_public_key(conn->pairing, peer_public_key) == 0) {
		size_t index;
		for (index = 0; index < sizeof(peer_public_key); ++index) {
			snprintf(pairing_fingerprint + (index * 2), 3, "%02x", peer_public_key[index]);
		}
	}

	if (raop->callbacks.pairing_request != NULL) {
		allowed = raop->callbacks.pairing_request(raop->callbacks.cls,
			name != NULL ? name : "", device_id != NULL ? device_id : "",
			model != NULL ? model : "", os_name != NULL ? os_name : "",
			os_version != NULL ? os_version : "", os_build_version != NULL ? os_build_version : "",
			source_version != NULL ? source_version : "", pairing_fingerprint);
	}

	if (!allowed) {
		logger_log(raop->logger, LOGGER_WARNING, "Pairing approval rejected for device '%s' (%s)",
			name != NULL ? name : "Unknown iPhone",
			device_id != NULL ? device_id : "unknown-device");
		http_response_set_disconnect(*response, 1);
	} else {
		/* A repeated session SETUP starts over. */
		raop_conn_destroy_streams(conn);
		if (!raop_claim_session(conn)) {
			raop_respond_busy(conn, request, response);
		} else {
			logger_log(raop->logger, LOGGER_DEBUG, "SETUP 1");
			memset(conn->remote_name, 0, sizeof(conn->remote_name));
			memset(conn->remote_device_id, 0, sizeof(conn->remote_device_id));
			if (name != NULL) {
				strncpy(conn->remote_name, name, sizeof(conn->remote_name) - 1);
			}
			if (device_id != NULL) {
				strncpy(conn->remote_device_id, device_id, sizeof(conn->remote_device_id) - 1);
			}
			conn->raop_rtp = raop_rtp_init(raop->logger, &raop->callbacks, conn->remote, conn->remotelen,
				conn->remote_name, conn->remote_device_id,
				aeskey, aesiv, ecdh_secret, (unsigned short)timing_rport);
			conn->raop_rtp_mirror = raop_rtp_mirror_init(raop->logger, &raop->callbacks, conn->remote, conn->remotelen,
				conn->remote_name, conn->remote_device_id,
				aeskey, ecdh_secret, (unsigned short)timing_rport);
			if (conn->raop_rtp == NULL || conn->raop_rtp_mirror == NULL) {
				logger_log(raop->logger, LOGGER_ERR, "Could not create the streams of the session");
				raop_conn_destroy_streams(conn);
				raop_setup_failed(conn, response);
			} else {
				raop_rtp_set_lost_callback(conn->raop_rtp, raop_conn_stream_lost, conn);
				raop_rtp_mirror_set_lost_callback(conn->raop_rtp_mirror, raop_conn_stream_lost, conn);
			}
		}
	}

	SecureZeroMemory(aeskey, sizeof(aeskey));
	SecureZeroMemory(ecdh_secret, sizeof(ecdh_secret));
	free(name);
	free(device_id);
	free(model);
	free(os_name);
	free(os_version);
	free(os_build_version);
	free(source_version);
}

static void
raop_setup_mirror(raop_conn_t *conn, http_request_t *request, http_response_t **response,
	plist_t stream_node, char **response_data, int *response_datalen)
{
	raop_t *raop = conn->raop;
	unsigned short tport = 0, dport = 0;
	uint64_t stream_connection_id = 0;
	const int session_running = conn->announced;
	plist_t r_node, s_node, s_sub_node;

	logger_log(raop->logger, LOGGER_DEBUG, "SETUP 2 (mirror)");
	if (conn->raop_rtp_mirror == NULL) {
		logger_log(raop->logger, LOGGER_ERR, "RAOP not initialized at SETUP, playing will fail! [Setup2: raop_rtp_mirror is NULL]");
		http_response_set_disconnect(*response, 1);
		return;
	}
	if (!raop_claim_session(conn)) {
		raop_respond_busy(conn, request, response);
		return;
	}
	raop_plist_get_uint(plist_dict_get_item(stream_node, "streamConnectionID"), &stream_connection_id);

	/* A repeated mirror SETUP restarts the stream with its new key. */
	raop_rtp_mirror_stop(conn->raop_rtp_mirror);
	if (raop_rtp_mirror_start(conn->raop_rtp_mirror, stream_connection_id, &tport, &dport) < 0) {
		raop_setup_failed(conn, response);
		return;
	}
	raop_conn_sync_session(conn);
	if (session_running && raop->callbacks.video_set_sender_paused != NULL) {
		/* Mirroring is back in a session that went on with audio only. */
		raop->callbacks.video_set_sender_paused(raop->callbacks.cls, 0,
			conn->remote_name, conn->remote_device_id);
	}

	r_node = plist_new_dict();
	s_node = plist_new_array();
	s_sub_node = plist_new_dict();
	plist_dict_set_item(s_sub_node, "dataPort", plist_new_uint(dport));
	plist_dict_set_item(s_sub_node, "type", plist_new_uint(110));
	plist_array_append_item(s_node, s_sub_node);
	plist_dict_set_item(r_node, "eventPort", plist_new_uint(raop->port));
	plist_dict_set_item(r_node, "timingPort", plist_new_uint(tport));
	plist_dict_set_item(r_node, "streams", s_node);
	raop_respond_plist(response, r_node, response_data, response_datalen);
	logger_log(raop->logger, LOGGER_INFO, "dport = %d, tport = %d", dport, tport);
}

static void
raop_setup_audio(raop_conn_t *conn, http_request_t *request, http_response_t **response,
	plist_t stream_node, char **response_data, int *response_datalen)
{
	raop_t *raop = conn->raop;
	unsigned short cport = 0, tport = 0, dport = 0;
	uint64_t compression = 0;
	uint64_t samples_per_frame = 0;
	plist_t r_node, s_node, s_sub_node;

	logger_log(raop->logger, LOGGER_DEBUG, "SETUP 3 (audio)");
	raop_log_plist_dict(raop->logger, "Audio stream SETUP:", stream_node);
	if (conn->raop_rtp == NULL) {
		logger_log(raop->logger, LOGGER_ERR, "RAOP not initialized at SETUP, playing will fail![Setup3: raop_rtp is NULL]");
		http_response_set_disconnect(*response, 1);
		return;
	}
	if (!raop_claim_session(conn)) {
		raop_respond_busy(conn, request, response);
		return;
	}
	raop_plist_get_uint(plist_dict_get_item(stream_node, "ct"), &compression);
	raop_plist_get_uint(plist_dict_get_item(stream_node, "spf"), &samples_per_frame);
	/* A stream that runs with another format is restarted below. */
	if (compression != 0 &&
		(compression > 0xff || samples_per_frame > 0xffff ||
		 raop_rtp_set_audio_format(conn->raop_rtp, (int)compression, (int)samples_per_frame) < 0)) {
		logger_log(raop->logger, LOGGER_ERR, "Unsupported audio format (ct=%llu, spf=%llu)",
			(unsigned long long)compression, (unsigned long long)samples_per_frame);
		raop_respond(conn, request, response, 415, "Unsupported Media Type");
		return;
	}
	if (raop_rtp_start_audio(conn->raop_rtp, 0, &cport, &tport, &dport) < 0) {
		raop_setup_failed(conn, response);
		return;
	}
	raop_conn_sync_session(conn);

	r_node = plist_new_dict();
	s_node = plist_new_array();
	s_sub_node = plist_new_dict();
	plist_dict_set_item(s_sub_node, "dataPort", plist_new_uint(dport));
	plist_dict_set_item(s_sub_node, "type", plist_new_uint(96));
	plist_dict_set_item(s_sub_node, "controlPort", plist_new_uint(cport));
	plist_array_append_item(s_node, s_sub_node);
	plist_dict_set_item(r_node, "timingPort", plist_new_uint(tport));
	plist_dict_set_item(r_node, "streams", s_node);
	raop_respond_plist(response, r_node, response_data, response_datalen);
	logger_log(raop->logger, LOGGER_INFO, "dport = %d, tport = %d, cport = %d", dport, tport, cport);
}

static void
raop_handler_setup(raop_conn_t *conn,
                   http_request_t *request, http_response_t **response,
                   char **response_data, int *response_datalen)
{
	plist_t root_node = raop_request_plist(request);

	if (root_node == NULL) {
		logger_log(conn->raop->logger, LOGGER_WARNING, "SETUP without a valid property list");
		raop_respond_bad_request(conn, request, response);
		return;
	}

	if (plist_dict_get_item(root_node, "eiv") != NULL) {
		raop_setup_session(conn, request, response, root_node);
	} else {
		/* A stream SETUP describes one stream: 110 is mirroring, 96 audio. */
		plist_t stream_node = plist_array_get_item(plist_dict_get_item(root_node, "streams"), 0);
		uint64_t stream_type = 0;

		raop_plist_get_uint(plist_dict_get_item(stream_node, "type"), &stream_type);
		if (stream_type == 110) {
			raop_setup_mirror(conn, request, response, stream_node, response_data, response_datalen);
		} else if (stream_type == 96 ||
			(stream_type == 0 && plist_dict_get_item(stream_node, "audioFormat") != NULL)) {
			raop_setup_audio(conn, request, response, stream_node, response_data, response_datalen);
		} else {
			logger_log(conn->raop->logger, LOGGER_WARNING, "Unknown stream");
			http_response_add_header(*response, "Content-Type", "application/x-apple-binary-plist");
		}
	}
	plist_free(root_node);
}

/* Copies a text/parameters body into a terminated string the caller frees. */
static char *
raop_request_text(http_request_t *request)
{
	const char *data;
	int datalen = 0;
	char *text;

	data = http_request_get_data(request, &datalen);
	if (data == NULL || datalen <= 0 || datalen > 4096) {
		return NULL;
	}
	text = calloc(1, (size_t)datalen + 1);
	if (text != NULL) {
		memcpy(text, data, (size_t)datalen);
	}
	return text;
}

static void
raop_handler_get_parameter(raop_conn_t *conn,
                           http_request_t *request, http_response_t **response,
                           char **response_data, int *response_datalen)
{
	const char *content_type;
	char *text;
	char *line;
	int wants_volume = 0;

	content_type = http_request_get_header(request, "Content-Type");
	if (content_type == NULL || strcmp(content_type, "text/parameters") != 0) {
		return;
	}
	text = raop_request_text(request);
	if (text == NULL) {
		return;
	}

	/* One parameter name per line. */
	line = text;
	while (line != NULL && *line != '\0') {
		char *end = strstr(line, "\r\n");
		if (end != NULL) {
			*end = '\0';
		}
		if (!strcmp(line, "volume")) {
			wants_volume = 1;
		} else if (*line != '\0') {
			logger_log(conn->raop->logger, LOGGER_WARNING,
			           "Found an unknown parameter: %s", line);
		}
		line = end != NULL ? end + 2 : NULL;
	}
	free(text);

	if (wants_volume) {
		/* This is a bit ugly, but seems to be how airport works too */
		const char volume[] = "volume: 0.0\r\n";

		*response_data = strdup(volume);
		if (*response_data) {
			http_response_add_header(*response, "Content-Type", "text/parameters");
			*response_datalen = (int)strlen(*response_data);
		}
	}
}

static void
raop_handler_set_parameter(raop_conn_t *conn,
                           http_request_t *request, http_response_t **response,
                           char **response_data, int *response_datalen)
{
	const char *content_type;
	const char *data;
	int datalen;

	content_type = http_request_get_header(request, "Content-Type");
	if (content_type == NULL) {
		return;
	}
	if (conn->raop_rtp == NULL) {
		logger_log(conn->raop->logger, LOGGER_WARNING, "RAOP not initialized at SET_PARAMETER");
		return;
	}
	data = http_request_get_data(request, &datalen);
	if (!strcmp(content_type, "text/parameters")) {
		char *datastr = raop_request_text(request);
		if (datastr != NULL) {
			if (!strncmp(datastr, "volume: ", 8)) {
				float vol = 0.0f;
				if (sscanf(datastr+8, "%f", &vol) == 1) {
					raop_rtp_set_volume(conn->raop_rtp, vol);
				}
			} else if (!strncmp(datastr, "progress: ", 10)) {
				unsigned int start, curr, end;
				if (sscanf(datastr+10, "%u/%u/%u", &start, &curr, &end) == 3) {
					raop_rtp_set_progress(conn->raop_rtp, start, curr, end);
				}
			}
			free(datastr);
		}
	} else if (!strcmp(content_type, "image/jpeg") || !strcmp(content_type, "image/png")) {
		logger_log(conn->raop->logger, LOGGER_INFO, "Got image data of %d bytes", datalen);
		raop_rtp_set_coverart(conn->raop_rtp, data, datalen);
	} else if (!strcmp(content_type, "application/x-dmap-tagged")) {
		logger_log(conn->raop->logger, LOGGER_INFO, "Got metadata of %d bytes", datalen);
		raop_rtp_set_metadata(conn->raop_rtp, data, datalen);
	}
}


static void
raop_handler_feedback(raop_conn_t *conn,
                           http_request_t *request, http_response_t **response,
                           char **response_data, int *response_datalen)
{
    logger_log(conn->raop->logger, LOGGER_DEBUG, "raop_handler_feedback");
}

/* The sender's audio session changed its mode, for example to "moviePlayback".
 * The audio stream that follows is set up anew, so the mode is only logged. */
static void
raop_handler_audio_mode(raop_conn_t *conn,
                        http_request_t *request, http_response_t **response,
                        char **response_data, int *response_datalen)
{
	plist_t root_node = raop_request_plist(request);

	raop_log_plist_dict(conn->raop->logger, "Audio mode:", root_node);
	plist_free(root_node);
}

static void
raop_handler_record(raop_conn_t *conn,
                      http_request_t *request, http_response_t **response,
                      char **response_data, int *response_datalen)
{
    logger_log(conn->raop->logger, LOGGER_DEBUG, "raop_handler_record");
    http_response_add_header(*response, "Audio-Latency", "11025");
    http_response_add_header(*response, "Audio-Jack-Status", "connected; type=analog");
}

static void
raop_handler_teardown(raop_conn_t* conn,
	http_request_t* request, http_response_t** response,
	char** response_data, int* response_datalen)
{
	raop_t *raop = conn->raop;
	plist_t root_node = raop_request_plist(request);
	plist_t streams_node = plist_dict_get_item(root_node, "streams");
	const uint32_t stream_count = plist_array_get_size(streams_node);
	const int mirror_was_running = conn->raop_rtp_mirror != NULL &&
		raop_rtp_mirror_is_running(conn->raop_rtp_mirror);
	uint32_t i;

	for (i = 0; i < stream_count; ++i) {
		plist_t stream_node = plist_array_get_item(streams_node, i);
		uint64_t type = 0;

		raop_plist_get_uint(plist_dict_get_item(stream_node, "type"), &type);
		logger_log(raop->logger, LOGGER_DEBUG, "teardown stream %u: type = %llu", i, (unsigned long long)type);
		if (type == 96) {
			raop_rtp_stop(conn->raop_rtp);
		} else if (type == 110) {
			raop_rtp_mirror_stop(conn->raop_rtp_mirror);
		} else {
			logger_log(raop->logger, LOGGER_WARNING, "Unknown teardown stream type: %llu", (unsigned long long)type);
		}
	}
	if (stream_count == 0) {
		/* No stream is named: the whole session ends. */
		logger_log(raop->logger, LOGGER_DEBUG, "teardown client");
		raop_conn_destroy_streams(conn);
		raop_release_session(conn);
	} else {
		raop_conn_sync_session(conn);
		if (conn->announced && mirror_was_running &&
			!raop_rtp_mirror_is_running(conn->raop_rtp_mirror) &&
			raop->callbacks.video_set_sender_paused != NULL) {
			/* Mirroring ended while audio goes on: there is no video to
			 * show any more. */
			raop->callbacks.video_set_sender_paused(raop->callbacks.cls, 1,
				conn->remote_name, conn->remote_device_id);
		}
	}
	logger_log(raop->logger, LOGGER_DEBUG, "teardown end");

	plist_free(root_node);
}
