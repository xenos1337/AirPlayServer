#pragma once
#include "Airplay2Head.h"
#include "stream.h"
#include <string>

#include "dnssd.h"
#include "airplay.h"
#include "raop.h"
#include "FgAirplayChannel.h"

class FgAirplayServer
{
public:
	FgAirplayServer();   // standard constructor
	virtual ~FgAirplayServer();

	// Returns FG_SERVER_OK or the reason the receiver could not be started.
	int start(const char* serverName,
		unsigned int raopPort, unsigned int airplayPort,
		IAirServerCallback* callback, const char* password,
		unsigned int displayWidth, unsigned int displayHeight,
		bool videoStreaming, bool compressedOnly);
	void stop();
	// FG_SERVER_OK while both services listen and the receiver is advertised.
	int health();
	// Ends the active sender's session.
	void disconnect();
	void revokePinApproval();
	// Sends a DACP remote control command (such as "playpause") to the
	// sender. Blocks on the network for up to a few seconds.
	bool sendRemoteCommand(const char* command);

protected:
	void releaseChannel();

	static void connected(void* cls, const char* remoteName, const char* remoteDeviceId);
	static void disconnected(void* cls, const char* remoteName, const char* remoteDeviceId);
	static void audio_set_volume(void* cls, void* session, float volume, const char* remoteName, const char* remoteDeviceId);
	static void audio_set_metadata(void* cls, void* session, const void* buffer, int buflen, const char* remoteName, const char* remoteDeviceId);
	static void audio_remote_control_id(void* cls, const char* dacpId, const char* activeRemote,
		const char* remoteName, const char* remoteDeviceId);
	static void audio_set_coverart(void* cls, void* session, const void* buffer, int buflen, const char* remoteName, const char* remoteDeviceId);
	static void audio_process(void* cls, pcm_data_struct* data, const char* remoteName, const char* remoteDeviceId);
	static void audio_flush(void* cls, void* session, const char* remoteName, const char* remoteDeviceId);
	static void video_process(void* cls, h264_decode_struct* data, const char* remoteName, const char* remoteDeviceId);
	static int pin_request(void* cls, const char* remoteAddress, const char* pin);
	static void video_report_geometry(void* cls, float sourceWidth, float sourceHeight,
		float outputWidth, float outputHeight,
		const char* remoteName, const char* remoteDeviceId);
	static void video_set_sender_paused(void* cls, int paused,
		const char* remoteName, const char* remoteDeviceId);
	static int pairing_request(
		void* cls,
		const char* remoteName,
		const char* remoteDeviceId,
		const char* remoteModel,
		const char* remoteOsName,
		const char* remoteOsVersion,
		const char* remoteOsBuildVersion,
		const char* remoteSourceVersion,
		const char* pairingFingerprint);
	static void session_event(void* cls, int event);
	static int video_play(void* cls, const char* url, double startSeconds,
		const unsigned char* remote, int remotelen);
	static void video_stop(void* cls);
	static void video_set_rate(void* cls, double rate);
	static void video_seek(void* cls, double seconds);
	static void video_set_volume(void* cls, double volume);
	static void video_get_info(void* cls, airplay_video_info_t* info);
	static void log_callback(void* cls, int level, const char* msg);

protected:
	IAirServerCallback*		m_pCallback;

	dnssd_t*				m_pDnsSd;
	airplay_t*				m_pAirplay;
	raop_t*					m_pRaop;

	raop_callbacks_t		m_stRaopCB;

	bool					m_compressedOnly;

	// The decoder of the session that is open, created when it connects.
	SRWLOCK					m_lockChannel;
	FgAirplayChannel*		m_pChannel;

	// The sender's remote control identity, from its audio session headers.
	SRWLOCK					m_lockRemote;
	std::string				m_dacpId;
	std::string				m_activeRemote;
	unsigned short			m_dacpPort;
};
