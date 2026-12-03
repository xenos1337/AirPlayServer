#pragma once

#ifdef AIRPLAYSERVER_EXPORTS
#define AIRPLAYSERVER_API __declspec(dllexport)
#else
#define AIRPLAYSERVER_API __declspec(dllimport)
#pragma comment(lib, "airplay2dll.lib")
#endif

#include "Airplay2Def.h"

class IAirServerCallback {
public:
	virtual void connected(const char* remoteName, const char* remoteDeviceId) = 0;
	virtual void disconnected(const char* remoteName, const char* remoteDeviceId) = 0;
	virtual void outputAudio(SFgAudioFrame* data, const char* remoteName, const char* remoteDeviceId) = 0;
	virtual void outputH264AccessUnit(SFgH264AccessUnit* data, const char* remoteName, const char* remoteDeviceId) = 0;
	virtual void outputVideo(SFgVideoFrame* data, const char* remoteName, const char* remoteDeviceId) = 0;
	virtual void videoGeometryChanged(float sourceWidth, float sourceHeight,
		float outputWidth, float outputHeight,
		const char* remoteName, const char* remoteDeviceId) = 0;
	virtual void videoSenderPausedChanged(bool paused,
		const char* remoteName, const char* remoteDeviceId) = 0;

	virtual void videoPlay(char* url, double volume, double startPos) = 0;
	virtual void videoGetPlayInfo(double* duration, double* position, double* rate) = 0;

	// Audio volume control (volume in dB: 0.0 = max, -144.0 = mute)
	virtual void setVolume(float volume, const char* remoteName, const char* remoteDeviceId) = 0;
	virtual bool approvePairingRequest(
		const char* remoteName,
		const char* remoteDeviceId,
		const char* remoteModel,
		const char* remoteOsName,
		const char* remoteOsVersion,
		const char* remoteOsBuildVersion,
		const char* remoteSourceVersion,
		const char* pairingFingerprint) = 0;

	// Runs on the receiver network thread and waits for the app's allow/deny UI.
	virtual bool requestPinApproval(const char* remoteAddress, const char* pin) = 0;

	virtual void log(int level, const char* msg) = 0;

	// Now-playing details the sender pushes during audio playback. Strings are
	// UTF-8 and may be empty; the image is JPEG or PNG.
	virtual void trackInfoChanged(const char* title, const char* artist, const char* album) {}
	virtual void coverArtChanged(const unsigned char* data, int size) {}
	// Whether the sender can take remote control commands (fgServerRemoteCommand).
	virtual void remoteControlChanged(bool available) {}
};

AIRPLAYSERVER_API void* fgServerStart(const char serverName[AIRPLAY_NAME_LEN], 
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback, const char* password);
AIRPLAYSERVER_API void* fgServerStartWithDisplay(const char serverName[AIRPLAY_NAME_LEN],
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback, const char* password,
	unsigned int displayWidth, unsigned int displayHeight);
AIRPLAYSERVER_API void* fgServerStartHeadless(const char serverName[AIRPLAY_NAME_LEN],
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback);
AIRPLAYSERVER_API void fgServerStop(void* handle);
// Ends the active sender's session; the sender sees the receiver disconnect.
AIRPLAYSERVER_API void fgServerDisconnect(void* handle);
// Sends a DACP command such as "playpause", "nextitem", "previtem",
// "volumeup" or "volumedown" to the sender. Blocks for up to a few seconds.
// Returns 1 if the sender accepted it.
AIRPLAYSERVER_API int fgServerRemoteCommand(void* handle, const char* command);

AIRPLAYSERVER_API float fgServerScale(void* handle, float fRatio);
