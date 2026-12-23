#ifndef DNSSD_H
#define DNSSD_H

#if defined(WIN32) && defined(DLL_EXPORT)
# define DNSSD_API __declspec(dllexport)
#else
# define DNSSD_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DNSSD_ERROR_NOERROR       0
#define DNSSD_ERROR_HWADDRLEN     1
#define DNSSD_ERROR_OUTOFMEM      2
#define DNSSD_ERROR_LIBNOTFOUND   3
#define DNSSD_ERROR_PROCNOTFOUND  4

/* Longest service name dnssd_register_* accepts, in UTF-8 bytes. A DNS-SD
 * instance name is one 63-byte label and RAOP prefixes "<12 hex digits>@". */
#define DNSSD_MAX_NAME_BYTES 50

typedef struct dnssd_s dnssd_t;

DNSSD_API dnssd_t *dnssd_init(int *error);

/* Both return 0 on success and a negative value on failure. video advertises
 * that senders may hand over the URL of a video to play. */
DNSSD_API int dnssd_register_raop(dnssd_t *dnssd, const char *name, unsigned short port, const char *hwaddr, int hwaddrlen, int password, int video);
DNSSD_API int dnssd_register_airplay(dnssd_t *dnssd, const char *name, unsigned short port,
	const char *hwaddr, int hwaddrlen, int password, int video);

/* Returns 1 while every registration made through this object is held by the
 * Bonjour service, and 0 once the service reported an error for one of them
 * or went away (for example when it is restarted). Safe to call from any
 * thread; meant to be polled. */
DNSSD_API int dnssd_is_registered(dnssd_t *dnssd);

/* Finds the remote control (DACP) port a sender advertises for an audio
 * session. Blocks for up to timeout_ms. Returns 0 on success. */
DNSSD_API int dnssd_resolve_dacp(dnssd_t *dnssd, const char *dacp_id, unsigned short *port, int timeout_ms);

DNSSD_API void dnssd_unregister_raop(dnssd_t *dnssd);
DNSSD_API void dnssd_unregister_airplay(dnssd_t *dnssd);

DNSSD_API void dnssd_destroy(dnssd_t *dnssd);

#ifdef __cplusplus
}
#endif
#endif
