#ifndef AIRPLAY_H
#define AIRPLAY_H

#if defined (WIN32) && defined(DLL_EXPORT)
# define AIRPLAY_API __declspec(dllexport)
#else
# define AIRPLAY_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The HTTP service of the _airplay._tcp record. Senders ask it for the
 * receiver's description; mirroring and audio run over the RAOP service.
 * Playing a URL is not supported. */

/* airplay_start: another program already listens on the port. */
#define AIRPLAY_ERROR_PORT_IN_USE (-3)

	typedef struct airplay_s airplay_t;

	typedef void(*airplay_log_callback_t)(void *cls, int level, const char *msg);

	AIRPLAY_API airplay_t *airplay_init_with_seed(int max_clients, const unsigned char pairing_seed[32]);
	AIRPLAY_API airplay_t *airplay_init(int max_clients);

	AIRPLAY_API void airplay_set_log_level(airplay_t *airplay, int level);
	AIRPLAY_API void airplay_set_log_callback(airplay_t *airplay, airplay_log_callback_t callback, void *cls);

	/* Returns 1 on success and a negative value on failure
	 * (AIRPLAY_ERROR_PORT_IN_USE if the port is taken). */
	AIRPLAY_API int airplay_start(airplay_t *airplay, unsigned short *port, const char *hwaddr, int hwaddrlen);
	/* 1 while the service accepts connections. */
	AIRPLAY_API int airplay_is_running(airplay_t *airplay);
	AIRPLAY_API void airplay_stop(airplay_t *airplay);

	AIRPLAY_API void airplay_destroy(airplay_t *airplay);

#ifdef __cplusplus
}
#endif
#endif
