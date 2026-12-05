#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fake_sender.h"
#include "h264_pcm.h"

#include "aes_ctr.h"
#include "crypto/crypto.h"
#include "curve25519/curve25519.h"
#include "ed25519/ed25519.h"
#include "ed25519/sha512.h"
#include "playfair/playfair.h"
#include "plist/plist/plist.h"

#define CONTROL_BUFFER_SIZE 65536

struct fake_sender_s {
	SOCKET control;
	SOCKET mirror;
	SOCKET audio;
	SOCKET timing;
	unsigned short timing_port;
	unsigned short mirror_port;
	unsigned short audio_port;
	int cseq;
	char name[64];
	char device_id[32];

	unsigned char ed_public[32];
	unsigned char ed_private[64];
	unsigned char ecdh_secret[32];
	unsigned char keymsg[164];
	unsigned char ekey[72];
	unsigned char eiv[16];
	unsigned char aeskey[16];

	uint64_t stream_connection_id;
	AES_CTR_CTX mirror_cipher;
	unsigned char audio_key[16];
	unsigned short audio_seqnum;
	unsigned int audio_timestamp;
	unsigned int idr_id;
};

static void
fill_bytes(unsigned char *out, int length, unsigned int seed)
{
	int i;
	for (i = 0; i < length; i++) {
		seed = seed * 1664525u + 1013904223u;
		out[i] = (unsigned char)(seed >> 24);
	}
}

static int
send_all(SOCKET socket_fd, const void *data, int length)
{
	const char *bytes = data;
	int sent = 0;
	while (sent < length) {
		int count = send(socket_fd, bytes + sent, length - sent, 0);
		if (count <= 0) {
			return -1;
		}
		sent += count;
	}
	return 0;
}

static SOCKET
connect_loopback(unsigned short port, int type)
{
	SOCKET socket_fd = socket(AF_INET, type, type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
	struct sockaddr_in address = {0};
	DWORD timeout = 5000;

	if (socket_fd == INVALID_SOCKET) {
		return INVALID_SOCKET;
	}
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(port);
	setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
	setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
	if (connect(socket_fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
		closesocket(socket_fd);
		return INVALID_SOCKET;
	}
	return socket_fd;
}

void
fake_response_free(fake_response_t *response)
{
	if (response) {
		free(response->body);
		response->body = NULL;
		response->body_length = 0;
	}
}

static const char *
find_header(const char *headers, const char *name)
{
	const size_t name_length = strlen(name);
	const char *line = headers;
	while (line && *line) {
		if (_strnicmp(line, name, name_length) == 0 && line[name_length] == ':') {
			const char *value = line + name_length + 1;
			while (*value == ' ') {
				value++;
			}
			return value;
		}
		line = strstr(line, "\r\n");
		if (line) {
			line += 2;
		}
	}
	return NULL;
}

static int
read_response(fake_sender_t *sender, fake_response_t *response)
{
	char *buffer = malloc(CONTROL_BUFFER_SIZE);
	int received = 0;
	int status = 0;
	int header_length = -1;
	int body_length = 0;

	if (!buffer) {
		return 0;
	}
	for (;;) {
		int count;
		if (header_length < 0) {
			char *end;
			buffer[received] = '\0';
			end = strstr(buffer, "\r\n\r\n");
			if (end) {
				const char *length_header;
				header_length = (int)(end - buffer) + 4;
				sscanf(buffer, "%*s %d", &status);
				length_header = find_header(buffer, "Content-Length");
				body_length = length_header ? atoi(length_header) : 0;
				if (body_length < 0 || header_length + body_length >= CONTROL_BUFFER_SIZE) {
					status = 0;
					break;
				}
			}
		}
		if (header_length >= 0 && received >= header_length + body_length) {
			break;
		}
		count = recv(sender->control, buffer + received, CONTROL_BUFFER_SIZE - 1 - received, 0);
		if (count <= 0) {
			status = 0;
			break;
		}
		received += count;
	}
	if (response) {
		response->status = status;
		response->body = NULL;
		response->body_length = 0;
		if (status != 0 && body_length > 0) {
			response->body = malloc((size_t)body_length);
			if (response->body) {
				memcpy(response->body, buffer + header_length, (size_t)body_length);
				response->body_length = body_length;
			}
		}
	}
	free(buffer);
	return status;
}

int
fake_sender_send_control_bytes(fake_sender_t *sender, const void *data, int length)
{
	return send_all(sender->control, data, length);
}

int
fake_sender_request(fake_sender_t *sender, const char *method, const char *url,
	const char *content_type, const void *body, int body_length, fake_response_t *response)
{
	char header[512];
	int header_length;

	if (response) {
		memset(response, 0, sizeof(*response));
	}
	header_length = snprintf(header, sizeof(header),
		"%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: AirPlay/730.2.1\r\n",
		method, url, ++sender->cseq);
	if (content_type) {
		header_length += snprintf(header + header_length, sizeof(header) - header_length,
			"Content-Type: %s\r\n", content_type);
	}
	header_length += snprintf(header + header_length, sizeof(header) - header_length,
		"Content-Length: %d\r\n\r\n", body_length);
	if (send_all(sender->control, header, header_length) != 0 ||
		(body_length > 0 && send_all(sender->control, body, body_length) != 0)) {
		return 0;
	}
	return read_response(sender, response);
}

int
fake_sender_wait_closed(fake_sender_t *sender, int timeout_ms)
{
	fd_set readable;
	struct timeval timeout;
	char byte;

	FD_ZERO(&readable);
	FD_SET(sender->control, &readable);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	if (select(0, &readable, NULL, NULL, &timeout) <= 0) {
		return 0;
	}
	return recv(sender->control, &byte, 1, 0) <= 0;
}

fake_sender_t *
fake_sender_create(unsigned short control_port, const char *name, const char *device_id)
{
	fake_sender_t *sender = calloc(1, sizeof(fake_sender_t));
	struct sockaddr_in address = {0};
	int address_length = sizeof(address);

	if (!sender) {
		return NULL;
	}
	sender->mirror = INVALID_SOCKET;
	sender->audio = INVALID_SOCKET;
	sender->timing = INVALID_SOCKET;
	strncpy(sender->name, name, sizeof(sender->name) - 1);
	strncpy(sender->device_id, device_id, sizeof(sender->device_id) - 1);
	sender->control = connect_loopback(control_port, SOCK_STREAM);
	if (sender->control == INVALID_SOCKET) {
		free(sender);
		return NULL;
	}

	/* The receiver sends its timing requests here; they are left unanswered. */
	sender->timing = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (sender->timing == INVALID_SOCKET ||
		bind(sender->timing, (const struct sockaddr *)&address, sizeof(address)) != 0 ||
		getsockname(sender->timing, (struct sockaddr *)&address, &address_length) != 0) {
		fake_sender_destroy(sender);
		return NULL;
	}
	sender->timing_port = ntohs(address.sin_port);
	return sender;
}

void
fake_sender_close_mirror(fake_sender_t *sender)
{
	if (sender->mirror != INVALID_SOCKET) {
		closesocket(sender->mirror);
		sender->mirror = INVALID_SOCKET;
	}
}

void
fake_sender_destroy(fake_sender_t *sender)
{
	if (!sender) {
		return;
	}
	fake_sender_close_mirror(sender);
	if (sender->audio != INVALID_SOCKET) {
		closesocket(sender->audio);
	}
	if (sender->timing != INVALID_SOCKET) {
		closesocket(sender->timing);
	}
	if (sender->control != INVALID_SOCKET) {
		closesocket(sender->control);
	}
	free(sender);
}

static void
derive_key(const char *salt, const unsigned char secret[32], unsigned char key[16])
{
	sha512_context context;
	unsigned char hash[64];
	sha512_init(&context);
	sha512_update(&context, (const unsigned char *)salt, strlen(salt));
	sha512_update(&context, secret, 32);
	sha512_final(&context, hash);
	memcpy(key, hash, 16);
}

int
fake_sender_pair(fake_sender_t *sender)
{
	unsigned char seed[32];
	unsigned char ecdh_private[32];
	unsigned char ecdh_public[32];
	unsigned char server_ed_public[32];
	unsigned char server_ecdh_public[32];
	unsigned char message[4 + 32 + 32];
	unsigned char signed_keys[64];
	unsigned char signature[64];
	unsigned char key[16];
	unsigned char iv[16];
	unsigned char fp_request[16] = {0x46, 0x50, 0x4c, 0x59, 0x03, 0x01, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x04, 0x02, 0x00, 0x02, 0xbb};
	AES_CTR_CTX cipher;
	fake_response_t response;

	if (ed25519_create_seed(seed) != 0) {
		return -1;
	}
	ed25519_create_keypair(sender->ed_public, sender->ed_private, seed);
	if (ed25519_create_seed(ecdh_private) != 0) {
		return -1;
	}
	curve25519_donna(ecdh_public, ecdh_private, kCurve25519BasePoint);

	if (fake_sender_request(sender, "POST", "/pair-setup", "application/octet-stream",
		sender->ed_public, 32, &response) != 200 || response.body_length != 32) {
		fake_response_free(&response);
		return -1;
	}
	memcpy(server_ed_public, response.body, 32);
	fake_response_free(&response);

	memset(message, 0, sizeof(message));
	message[0] = 1;
	memcpy(message + 4, ecdh_public, 32);
	memcpy(message + 36, sender->ed_public, 32);
	if (fake_sender_request(sender, "POST", "/pair-verify", "application/octet-stream",
		message, sizeof(message), &response) != 200 || response.body_length != 96) {
		fake_response_free(&response);
		return -1;
	}
	memcpy(server_ecdh_public, response.body, 32);
	curve25519_donna(sender->ecdh_secret, ecdh_private, server_ecdh_public);
	derive_key("Pair-Verify-AES-Key", sender->ecdh_secret, key);
	derive_key("Pair-Verify-AES-IV", sender->ecdh_secret, iv);
	AES_ctr_set_key(&cipher, key, iv, AES_MODE_128);
	AES_ctr_encrypt(&cipher, response.body + 32, signature, 64);
	fake_response_free(&response);
	memcpy(signed_keys, server_ecdh_public, 32);
	memcpy(signed_keys + 32, ecdh_public, 32);
	if (!ed25519_verify(signature, signed_keys, sizeof(signed_keys), server_ed_public)) {
		return -1;
	}

	memcpy(signed_keys, ecdh_public, 32);
	memcpy(signed_keys + 32, server_ecdh_public, 32);
	ed25519_sign(signature, signed_keys, sizeof(signed_keys), sender->ed_public, sender->ed_private);
	memset(message, 0, 4);
	AES_ctr_encrypt(&cipher, signature, message + 4, 64);
	if (fake_sender_request(sender, "POST", "/pair-verify", "application/octet-stream",
		message, 4 + 64, NULL) != 200) {
		return -1;
	}

	if (fake_sender_request(sender, "POST", "/fp-setup", "application/octet-stream",
		fp_request, sizeof(fp_request), &response) != 200 || response.body_length != 142) {
		fake_response_free(&response);
		return -1;
	}
	fake_response_free(&response);
	fill_bytes(sender->keymsg, sizeof(sender->keymsg), 0x4b455931u);
	memcpy(sender->keymsg, "FPLY", 4);
	sender->keymsg[4] = 0x03;
	sender->keymsg[12] = 0x02;
	if (fake_sender_request(sender, "POST", "/fp-setup", "application/octet-stream",
		sender->keymsg, sizeof(sender->keymsg), &response) != 200 || response.body_length != 32) {
		fake_response_free(&response);
		return -1;
	}
	fake_response_free(&response);
	return 0;
}

static int
request_plist(fake_sender_t *sender, const char *method, plist_t body, fake_response_t *response)
{
	char url[64];
	char *data = NULL;
	uint32_t length = 0;
	int status;

	plist_to_bin(body, &data, &length);
	plist_free(body);
	if (!data) {
		return 0;
	}
	snprintf(url, sizeof(url), "rtsp://127.0.0.1/%u", 1234567890u);
	status = fake_sender_request(sender, method, url, "application/x-apple-binary-plist",
		data, (int)length, response);
	free(data);
	return status;
}

int
fake_sender_setup_session(fake_sender_t *sender)
{
	plist_t root = plist_new_dict();
	sha512_context context;
	unsigned char hash[64];

	fill_bytes(sender->ekey, sizeof(sender->ekey), 0x454b4559u);
	memcpy(sender->ekey, "FPLY", 4);
	fill_bytes(sender->eiv, sizeof(sender->eiv), 0x45495631u);
	playfair_decrypt(sender->keymsg, sender->ekey, sender->aeskey);

	sha512_init(&context);
	sha512_update(&context, sender->aeskey, 16);
	sha512_update(&context, sender->ecdh_secret, 32);
	sha512_final(&context, hash);
	memcpy(sender->audio_key, hash, 16);

	plist_dict_set_item(root, "et", plist_new_uint(32));
	plist_dict_set_item(root, "eiv", plist_new_data((const char *)sender->eiv, sizeof(sender->eiv)));
	plist_dict_set_item(root, "ekey", plist_new_data((const char *)sender->ekey, sizeof(sender->ekey)));
	plist_dict_set_item(root, "timingProtocol", plist_new_string("NTP"));
	plist_dict_set_item(root, "sessionUUID", plist_new_string("43C10532-7CBC-419E-9BB3-528F7D6F9AE0"));
	plist_dict_set_item(root, "osName", plist_new_string("iPhone OS"));
	plist_dict_set_item(root, "osBuildVersion", plist_new_string("21A329"));
	plist_dict_set_item(root, "sourceVersion", plist_new_string("730.2.1"));
	plist_dict_set_item(root, "timingPort", plist_new_uint(sender->timing_port));
	plist_dict_set_item(root, "isScreenMirroringSession", plist_new_bool(1));
	plist_dict_set_item(root, "osVersion", plist_new_string("17.0"));
	plist_dict_set_item(root, "deviceID", plist_new_string(sender->device_id));
	plist_dict_set_item(root, "model", plist_new_string("iPhone14,2"));
	plist_dict_set_item(root, "name", plist_new_string(sender->name));
	plist_dict_set_item(root, "macAddress", plist_new_string(sender->device_id));
	return request_plist(sender, "SETUP", root, NULL);
}

static uint64_t
response_stream_port(const fake_response_t *response, const char *key)
{
	plist_t root = NULL;
	plist_t stream;
	plist_t node;
	uint64_t port = 0;

	if (!response->body) {
		return 0;
	}
	plist_from_bin((const char *)response->body, (uint32_t)response->body_length, &root);
	stream = plist_array_get_item(plist_dict_get_item(root, "streams"), 0);
	node = plist_dict_get_item(stream, key);
	if (PLIST_IS_UINT(node)) {
		plist_get_uint_val(node, &port);
	}
	plist_free(root);
	return port;
}

static void
init_mirror_cipher(fake_sender_t *sender)
{
	sha512_context context;
	unsigned char hash[64];
	unsigned char stream_key[16];
	unsigned char key[16];
	unsigned char iv[16];
	char salt[64];

	sha512_init(&context);
	sha512_update(&context, sender->aeskey, 16);
	sha512_update(&context, sender->ecdh_secret, 32);
	sha512_final(&context, hash);
	memcpy(stream_key, hash, 16);

	snprintf(salt, sizeof(salt), "AirPlayStreamKey%llu", (unsigned long long)sender->stream_connection_id);
	sha512_init(&context);
	sha512_update(&context, (const unsigned char *)salt, strlen(salt));
	sha512_update(&context, stream_key, 16);
	sha512_final(&context, hash);
	memcpy(key, hash, 16);

	snprintf(salt, sizeof(salt), "AirPlayStreamIV%llu", (unsigned long long)sender->stream_connection_id);
	sha512_init(&context);
	sha512_update(&context, (const unsigned char *)salt, strlen(salt));
	sha512_update(&context, stream_key, 16);
	sha512_final(&context, hash);
	memcpy(iv, hash, 16);

	AES_ctr_set_key(&sender->mirror_cipher, key, iv, AES_MODE_128);
}

int
fake_sender_reconnect_mirror(fake_sender_t *sender)
{
	fake_sender_close_mirror(sender);
	sender->mirror = connect_loopback(sender->mirror_port, SOCK_STREAM);
	return sender->mirror == INVALID_SOCKET ? -1 : 0;
}

int
fake_sender_setup_mirror(fake_sender_t *sender)
{
	plist_t root = plist_new_dict();
	plist_t streams = plist_new_array();
	plist_t stream = plist_new_dict();
	fake_response_t response;
	int status;

	sender->stream_connection_id += 0x44e4f5a6b7c8d9e1ULL;
	plist_dict_set_item(stream, "type", plist_new_uint(110));
	plist_dict_set_item(stream, "streamConnectionID", plist_new_uint(sender->stream_connection_id));
	plist_array_append_item(streams, stream);
	plist_dict_set_item(root, "streams", streams);
	status = request_plist(sender, "SETUP", root, &response);
	if (status == 200) {
		sender->mirror_port = (unsigned short)response_stream_port(&response, "dataPort");
		init_mirror_cipher(sender);
		if (sender->mirror_port == 0 || fake_sender_reconnect_mirror(sender) != 0) {
			status = 0;
		}
	}
	fake_response_free(&response);
	return status;
}

int
fake_sender_setup_audio(fake_sender_t *sender, int compression, int samples_per_frame)
{
	plist_t root = plist_new_dict();
	plist_t streams = plist_new_array();
	plist_t stream = plist_new_dict();
	fake_response_t response;
	int status;

	plist_dict_set_item(stream, "type", plist_new_uint(96));
	plist_dict_set_item(stream, "ct", plist_new_uint((uint64_t)compression));
	plist_dict_set_item(stream, "spf", plist_new_uint((uint64_t)samples_per_frame));
	plist_dict_set_item(stream, "audioFormat", plist_new_uint(0x40000));
	plist_dict_set_item(stream, "controlPort", plist_new_uint(sender->timing_port));
	plist_array_append_item(streams, stream);
	plist_dict_set_item(root, "streams", streams);
	status = request_plist(sender, "SETUP", root, &response);
	if (status == 200) {
		sender->audio_port = (unsigned short)response_stream_port(&response, "dataPort");
		if (sender->audio != INVALID_SOCKET) {
			closesocket(sender->audio);
		}
		sender->audio = sender->audio_port != 0 ? connect_loopback(sender->audio_port, SOCK_DGRAM) : INVALID_SOCKET;
		if (sender->audio == INVALID_SOCKET) {
			status = 0;
		}
	}
	fake_response_free(&response);
	return status;
}

int
fake_sender_teardown(fake_sender_t *sender, int stream_type)
{
	plist_t root = plist_new_dict();
	if (stream_type != 0) {
		plist_t streams = plist_new_array();
		plist_t stream = plist_new_dict();
		plist_dict_set_item(stream, "type", plist_new_uint((uint64_t)stream_type));
		plist_array_append_item(streams, stream);
		plist_dict_set_item(root, "streams", streams);
	}
	return request_plist(sender, "TEARDOWN", root, NULL);
}

int
fake_sender_send_mirror_packet(fake_sender_t *sender, const unsigned char header[128],
	const unsigned char *payload, int payload_length, int encrypt)
{
	unsigned char packet_header[128];
	unsigned char *body = NULL;
	int result;

	if (sender->mirror == INVALID_SOCKET) {
		return -1;
	}
	memcpy(packet_header, header, sizeof(packet_header));
	packet_header[0] = (unsigned char)payload_length;
	packet_header[1] = (unsigned char)(payload_length >> 8);
	packet_header[2] = (unsigned char)(payload_length >> 16);
	packet_header[3] = (unsigned char)(payload_length >> 24);
	if (send_all(sender->mirror, packet_header, sizeof(packet_header)) != 0) {
		return -1;
	}
	if (payload_length <= 0) {
		return 0;
	}
	if (encrypt) {
		body = malloc((size_t)payload_length);
		if (!body) {
			return -1;
		}
		AES_ctr_encrypt(&sender->mirror_cipher, payload, body, payload_length);
		payload = body;
	}
	result = send_all(sender->mirror, payload, payload_length);
	free(body);
	return result;
}

int
fake_sender_send_codec(fake_sender_t *sender, int width, int height)
{
	unsigned char header[128] = {0};
	unsigned char payload[128];
	unsigned char sps[64];
	unsigned char pps[16];
	const int sps_length = h264_pcm_write_sps(sps, sizeof(sps), width, height);
	const int pps_length = h264_pcm_write_pps(pps, sizeof(pps));
	const float size[2] = {(float)width, (float)height};
	int length = 0;

	if (sps_length <= 0 || pps_length <= 0) {
		return -1;
	}
	header[4] = 0x01;
	header[6] = 0x16;
	header[7] = 0x01;
	memcpy(header + 40, size, sizeof(size));
	memcpy(header + 56, size, sizeof(size));

	payload[length++] = 1;
	payload[length++] = sps[1];
	payload[length++] = sps[2];
	payload[length++] = sps[3];
	payload[length++] = 0xff;
	payload[length++] = 0xe1;
	payload[length++] = (unsigned char)(sps_length >> 8);
	payload[length++] = (unsigned char)sps_length;
	memcpy(payload + length, sps, (size_t)sps_length);
	length += sps_length;
	payload[length++] = 1;
	payload[length++] = (unsigned char)(pps_length >> 8);
	payload[length++] = (unsigned char)pps_length;
	memcpy(payload + length, pps, (size_t)pps_length);
	length += pps_length;
	return fake_sender_send_mirror_packet(sender, header, payload, length, 0);
}

int
fake_sender_send_picture(fake_sender_t *sender, int width, int height,
	const unsigned char *y, const unsigned char *u, const unsigned char *v)
{
	unsigned char header[128] = {0};
	const int capacity = h264_pcm_idr_capacity(width, height);
	unsigned char *payload = malloc((size_t)capacity + 4);
	int nal_length;
	int result;

	if (!payload) {
		return -1;
	}
	nal_length = h264_pcm_write_idr(payload + 4, capacity, width, height, y, u, v, sender->idr_id++);
	if (nal_length <= 0) {
		free(payload);
		return -1;
	}
	payload[0] = (unsigned char)(nal_length >> 24);
	payload[1] = (unsigned char)(nal_length >> 16);
	payload[2] = (unsigned char)(nal_length >> 8);
	payload[3] = (unsigned char)nal_length;
	header[5] = 0x10;
	/* An NTP timestamp; only its progression matters. */
	header[12] = (unsigned char)sender->idr_id;
	result = fake_sender_send_mirror_packet(sender, header, payload, nal_length + 4, 1);
	free(payload);
	return result;
}

int
fake_sender_send_pause(fake_sender_t *sender, int paused)
{
	unsigned char header[128] = {0};
	header[4] = 0x01;
	header[6] = paused ? 0x56 : 0x16;
	header[7] = 0x01;
	return fake_sender_send_mirror_packet(sender, header, NULL, 0, 0);
}

int
fake_sender_send_audio_payload(fake_sender_t *sender, const unsigned char *payload,
	int payload_length, int encrypt)
{
	unsigned char *packet;
	int encrypted_length = encrypt ? payload_length / 16 * 16 : 0;
	int result;

	if (sender->audio == INVALID_SOCKET || payload_length < 0) {
		return -1;
	}
	packet = malloc((size_t)payload_length + 12);
	if (!packet) {
		return -1;
	}
	packet[0] = 0x80;
	packet[1] = 0x60;
	packet[2] = (unsigned char)(sender->audio_seqnum >> 8);
	packet[3] = (unsigned char)sender->audio_seqnum;
	packet[4] = (unsigned char)(sender->audio_timestamp >> 24);
	packet[5] = (unsigned char)(sender->audio_timestamp >> 16);
	packet[6] = (unsigned char)(sender->audio_timestamp >> 8);
	packet[7] = (unsigned char)sender->audio_timestamp;
	memset(packet + 8, 0, 4);
	sender->audio_seqnum++;
	sender->audio_timestamp += 352;
	if (encrypted_length > 0) {
		AES_CTX cipher;
		AES_set_key(&cipher, sender->audio_key, sender->eiv, AES_MODE_128);
		AES_cbc_encrypt(&cipher, payload, packet + 12, encrypted_length);
	}
	memcpy(packet + 12 + encrypted_length, payload + encrypted_length,
		(size_t)(payload_length - encrypted_length));
	result = send(sender->audio, (const char *)packet, payload_length + 12, 0) == payload_length + 12 ? 0 : -1;
	free(packet);
	return result;
}

typedef struct {
	unsigned char *data;
	int size;
	unsigned int cache;
	int cached_bits;
} audio_bits_t;

static void
audio_put_bits(audio_bits_t *bits, unsigned int value, int count)
{
	int i;
	for (i = count - 1; i >= 0; i--) {
		bits->cache = (bits->cache << 1) | ((value >> i) & 1u);
		if (++bits->cached_bits == 8) {
			bits->data[bits->size++] = (unsigned char)bits->cache;
			bits->cache = 0;
			bits->cached_bits = 0;
		}
	}
}

int
fake_sender_send_alac(fake_sender_t *sender, const short *samples, int sample_count,
	int declared_sample_count)
{
	/* An uncompressed ("escape") stereo frame: element header, optional
	 * explicit sample count, the samples, and the end tag. */
	audio_bits_t bits = {0};
	int result;
	int i;

	bits.data = malloc((size_t)sample_count * 4 + 16);
	if (!bits.data) {
		return -1;
	}
	audio_put_bits(&bits, 1, 3);   /* channel pair element */
	audio_put_bits(&bits, 0, 4);   /* element instance tag */
	audio_put_bits(&bits, 0, 12);  /* unused header */
	audio_put_bits(&bits, declared_sample_count >= 0 ? 1 : 0, 1);
	audio_put_bits(&bits, 0, 2);   /* no shifted bytes */
	audio_put_bits(&bits, 1, 1);   /* not compressed */
	if (declared_sample_count >= 0) {
		audio_put_bits(&bits, (unsigned int)declared_sample_count >> 16, 16);
		audio_put_bits(&bits, (unsigned int)declared_sample_count & 0xffffu, 16);
	}
	for (i = 0; i < sample_count * 2; i++) {
		audio_put_bits(&bits, (unsigned short)samples[i], 16);
	}
	audio_put_bits(&bits, 7, 3);   /* end of frame */
	while (bits.cached_bits != 0) {
		audio_put_bits(&bits, 0, 1);
	}
	result = fake_sender_send_audio_payload(sender, bits.data, bits.size, 1);
	free(bits.data);
	return result;
}

int
fake_sender_send_pcm(fake_sender_t *sender, const short *samples, int sample_count)
{
	unsigned char *payload = malloc((size_t)sample_count * 4);
	int result;
	int i;

	if (!payload) {
		return -1;
	}
	for (i = 0; i < sample_count * 2; i++) {
		payload[2 * i] = (unsigned char)((unsigned short)samples[i] >> 8);
		payload[2 * i + 1] = (unsigned char)samples[i];
	}
	result = fake_sender_send_audio_payload(sender, payload, sample_count * 4, 1);
	free(payload);
	return result;
}
