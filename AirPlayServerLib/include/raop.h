#ifndef RAOP_H
#define RAOP_H

#include "stream.h"
#if defined (WIN32) && defined(DLL_EXPORT)
# define RAOP_API __declspec(dllexport)
#else
# define RAOP_API
#endif

#ifdef __cplusplus
extern "C" {
#endif


/* Define syslog style log levels */
#define RAOP_LOG_EMERG       0       /* system is unusable */
#define RAOP_LOG_ALERT       1       /* action must be taken immediately */
#define RAOP_LOG_CRIT        2       /* critical conditions */
#define RAOP_LOG_ERR         3       /* error conditions */
#define RAOP_LOG_WARNING     4       /* warning conditions */
#define RAOP_LOG_NOTICE      5       /* normal but significant condition */
#define RAOP_LOG_INFO        6       /* informational */
#define RAOP_LOG_DEBUG       7       /* debug-level messages */

#define raop_log_debug(raop, fmt, ...) raop_log(raop, RAOP_LOG_DEBUG, fmt, ##__VA_ARGS__)
#define raop_log_info(raop, fmt, ...) raop_log(raop, RAOP_LOG_INFO, fmt, ##__VA_ARGS__)
#define raop_log_warn(raop, fmt, ...) raop_log(raop, RAOP_LOG_WARNING, fmt, ##__VA_ARGS__)
#define raop_log_err(raop, fmt, ...) raop_log(raop, RAOP_LOG_ERR, fmt, ##__VA_ARGS__)

/* raop_callbacks_t.session_event */
/* A sender started pair-setup or pair-verify. */
#define RAOP_EVENT_PAIRING_STARTED 1
/* Pairing data was malformed or its signature was wrong. */
#define RAOP_EVENT_PAIRING_FAILED 2
/* One audio packet could not be decoded and was dropped. */
#define RAOP_EVENT_AUDIO_DECODE_ERROR 3
/* The mirror data connection dropped; the receiver waits for a reconnect. */
#define RAOP_EVENT_MIRROR_TRANSPORT_LOST 4

/* raop_start: another program already listens on the port. */
#define RAOP_ERROR_PORT_IN_USE (-3)

/* Largest now-playing payloads that are passed on. */
#define RAOP_MAX_METADATA_SIZE (64 * 1024)
#define RAOP_MAX_COVERART_SIZE (8 * 1024 * 1024)

typedef struct raop_s raop_t;

typedef void (*raop_log_callback_t)(void *cls, int level, const char *msg);

struct raop_callbacks_s {
	void* cls;

	/* A sender's session starts with its first stream and ends when its last
	 * stream has stopped. Sessions never overlap: connected is not called
	 * again before disconnected has returned, and audio_process and
	 * video_process are only called inside a session. */
	void (*connected)(void* cls, const char* remoteName, const char* remoteDeviceId);
	void (*disconnected)(void* cls, const char* remoteName, const char* remoteDeviceId);
	void  (*audio_process)(void *cls, pcm_data_struct *data, const char* remoteName, const char* remoteDeviceId);
    void  (*video_process)(void *cls, h264_decode_struct *data, const char* remoteName, const char* remoteDeviceId);
	void  (*video_report_geometry)(void *cls, float sourceWidth, float sourceHeight,
		float outputWidth, float outputHeight,
		const char* remoteName, const char* remoteDeviceId);
	/* The sender stopped or resumed sending video while its session stays
	 * open; also called with 1 when mirroring ends while audio continues. */
	void  (*video_set_sender_paused)(void *cls, int paused,
		const char* remoteName, const char* remoteDeviceId);

	/* Optional but recommended callback functions */
	void  (*audio_flush)(void *cls, void *session, const char* remoteName, const char* remoteDeviceId);
	void  (*audio_set_volume)(void *cls, void *session, float volume, const char* remoteName, const char* remoteDeviceId);
	void  (*audio_set_metadata)(void *cls, void *session, const void *buffer, int buflen, const char* remoteName, const char* remoteDeviceId);
	void  (*audio_set_coverart)(void *cls, void *session, const void *buffer, int buflen, const char* remoteName, const char* remoteDeviceId);
	void  (*audio_remote_control_id)(void *cls, const char *dacp_id, const char *active_remote_header, const char* remoteName, const char* remoteDeviceId);
	void  (*audio_set_progress)(void *cls, void *session, unsigned int start, unsigned int curr, unsigned int end, const char* remoteName, const char* remoteDeviceId);
	/* Optional in-app approval before a protected connection may try the PIN.
	 * Blocks the control thread until it returns. */
	int (*pin_request)(void *cls, const char *remoteAddress, const char *pin);
	/* pairingFingerprint is the sender's verified pairing key in hex, or empty
	 * when the sender did not complete pair-verify. */
	int   (*pairing_request)(
		void *cls,
		const char* remoteName,
		const char* remoteDeviceId,
		const char* remoteModel,
		const char* remoteOsName,
		const char* remoteOsVersion,
		const char* remoteOsBuildVersion,
		const char* remoteSourceVersion,
		const char* pairingFingerprint);
	/* Optional. One of RAOP_EVENT_*; carries no sender-supplied text. */
	void (*session_event)(void *cls, int event);
};
typedef struct raop_callbacks_s raop_callbacks_t;

RAOP_API raop_t *raop_init_with_seed(int max_clients, raop_callbacks_t *callbacks, const unsigned char pairing_seed[32]);
RAOP_API raop_t *raop_init(int max_clients, raop_callbacks_t *callbacks);

RAOP_API void raop_set_log_level(raop_t *raop, int level);
RAOP_API void raop_set_log_callback(raop_t *raop, raop_log_callback_t callback, void *cls);
/* Sets the PIN senders must enter; NULL or "" turns the protection off. Only
 * before raop_start. After too many wrong attempts the receiver replaces the
 * PIN with a new random one, which pin_request then reports. */
RAOP_API void raop_set_password(raop_t *raop, const char *password);
/* Withdraws every PIN approval that has not completed pairing yet. Any thread. */
RAOP_API void raop_revoke_pin_approval(raop_t *raop);
RAOP_API void raop_set_display_size(raop_t *raop, unsigned int width, unsigned int height);
/* The name and hardware address advertised through Bonjour. /info must report
 * the same identity, or senders treat the receiver as another device. */
RAOP_API void raop_set_identity(raop_t *raop, const char *name, const char *hwaddr, int hwaddrlen);
/* Reports in /info that the _airplay._tcp service plays videos from a URL. */
RAOP_API void raop_set_video_supported(raop_t *raop, int supported);
RAOP_API void raop_log(raop_t* raop, int level, const char* fmt, ...);
/* The control port senders are told to use for events; call before raop_start
 * when the port is fixed, or right after it with the port it returned. */
RAOP_API void raop_set_port(raop_t *raop, unsigned short port);
/* Returns 1 on success and a negative value on failure
 * (RAOP_ERROR_PORT_IN_USE if the port is taken). */
RAOP_API int raop_start(raop_t *raop, unsigned short *port);
/* 1 while the control server accepts connections. */
RAOP_API int raop_is_running(raop_t *raop);
RAOP_API void raop_stop(raop_t *raop);
/* Ends the active sender's session; the sender sees the receiver disconnect. */
RAOP_API void raop_disconnect_session(raop_t *raop);
/* Copies the active sender's address (4 bytes for IPv4, 16 for IPv6).
 * Returns its length, or 0 without an active sender. */
RAOP_API int raop_get_session_address(raop_t *raop, unsigned char *address, int address_size);

RAOP_API void raop_destroy(raop_t *raop);

#ifdef __cplusplus
}
#endif
#endif
