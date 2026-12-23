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
 * receiver's description and, if airplay_set_video_callbacks() was called,
 * hand it the URL of a video to play. Mirroring and audio run over the RAOP
 * service. */

/* airplay_start: another program already listens on the port. */
#define AIRPLAY_ERROR_PORT_IN_USE (-3)

	typedef struct airplay_s airplay_t;

	typedef enum {
		AIRPLAY_VIDEO_IDLE,     /* Nothing was played, or the sender stopped it */
		AIRPLAY_VIDEO_LOADING,  /* Not ready to play yet; no times are known */
		AIRPLAY_VIDEO_READY,    /* Playing or paused */
		AIRPLAY_VIDEO_FINISHED  /* Reached its end, failed or was closed here */
	} airplay_video_state_t;

	typedef struct {
		airplay_video_state_t state;
		double duration;        /* Seconds; 0 if unknown, as for a live stream */
		double position;        /* Seconds */
		double rate;            /* 0 while paused */
	} airplay_video_info_t;

	/* Called on the service's thread; none of them may block for long. */
	typedef struct {
		void *cls;
		/* Replaces whatever is playing. url is http or https. remote is the
		 * sender's address. Returns 0 to turn the sender away as busy. */
		int (*play)(void *cls, const char *url, double start_seconds,
			const unsigned char *remote, int remotelen);
		void (*stop)(void *cls);
		void (*set_rate)(void *cls, double rate);
		void (*seek)(void *cls, double seconds);
		/* 0 (mute) to 1. */
		void (*set_volume)(void *cls, double volume);
		void (*get_info)(void *cls, airplay_video_info_t *info);
	} airplay_video_callbacks_t;

	typedef void(*airplay_log_callback_t)(void *cls, int level, const char *msg);

	AIRPLAY_API airplay_t *airplay_init_with_seed(int max_clients, const unsigned char pairing_seed[32]);
	AIRPLAY_API airplay_t *airplay_init(int max_clients);

	AIRPLAY_API void airplay_set_log_level(airplay_t *airplay, int level);
	AIRPLAY_API void airplay_set_log_callback(airplay_t *airplay, airplay_log_callback_t callback, void *cls);

	/* Lets senders play videos from a URL. Every callback must be set. Call it
	 * before airplay_start; without it such requests get 404. */
	AIRPLAY_API void airplay_set_video_callbacks(airplay_t *airplay, const airplay_video_callbacks_t *callbacks);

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
