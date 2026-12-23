#pragma once

#ifdef AIRPLAYSERVER_EXPORTS
#define AIRPLAYSERVER_API extern "C" __declspec(dllexport)
#else
#define AIRPLAYSERVER_API extern "C" __declspec(dllimport)
#pragma comment(lib, "airplay2dll.lib")
#endif

#include "Airplay2Def.h"

// Implemented by the application. Every method runs on a receiver network
// thread unless noted, so none of them may block for long.
//
// A session is the time between connected() and the matching disconnected().
// Sessions never overlap: a new connected() is only delivered after the
// previous session's disconnected() has returned, and outputAudio(),
// outputVideo() and outputH264AccessUnit() are only called inside a session.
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
	// The sender stopped or resumed sending video while its session stays
	// open, for example when the device is locked or mirroring ends while
	// audio keeps playing. Video that arrives afterwards also means "resumed".
	virtual void videoSenderPausedChanged(bool paused,
		const char* remoteName, const char* remoteDeviceId) = 0;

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

	// Waits for the app's allow/deny UI. Returning true allows the sender at
	// remoteAddress to try the PIN until fgServerRevokePinApproval() is called
	// or it has failed too often.
	virtual bool requestPinApproval(const char* remoteAddress, const char* pin) = 0;

	virtual void log(int level, const char* msg) = 0;

	// Now-playing details the sender pushes during audio playback. Strings are
	// UTF-8 and may be empty; the image is JPEG or PNG and at most
	// AIRPLAY_COVER_ART_MAX_BYTES long.
	virtual void trackInfoChanged(const char* title, const char* artist, const char* album) {}
	virtual void coverArtChanged(const unsigned char* data, int size) {}
	// Whether the sender can take remote control commands (fgServerRemoteCommand).
	virtual void remoteControlChanged(bool available) {}
	// The sender dropped its queued audio (seek, pause or track change). Audio
	// that has not been played yet should be discarded.
	virtual void audioFlushed(const char* remoteName, const char* remoteDeviceId) {}
	// One of FG_EVENT_*. Carries no sender-supplied text, unlike log().
	virtual void receiverEvent(int event) {}

	// Playing videos from a URL, only used with fgServerStartWithDisplay's
	// videoStreaming. It does not depend on a session, and connected() is not
	// called for it. videoPlay replaces a running video; url is http or https.
	// Returns false if no video can be played.
	virtual bool videoPlay(const char* url, double startSeconds) { return false; }
	virtual void videoStop() {}
	virtual void videoSetRate(double rate) {}
	virtual void videoSeek(double seconds) {}
	virtual void videoSetVolume(double volume) {}  // 0 (mute) to 1
	virtual void videoGetPlayback(SFgVideoPlayback* playback) {}

protected:
	~IAirServerCallback() {}
};

// Both start functions return NULL on failure; fgServerLastStartError() then
// tells why. serverName is UTF-8. videoStreaming lets senders hand over the
// URL of a video to play; it has no effect together with a password, which
// only protects mirroring and audio.
AIRPLAYSERVER_API void* fgServerStartWithDisplay(const char* serverName,
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback, const char* password,
	unsigned int displayWidth, unsigned int displayHeight, int videoStreaming);
AIRPLAYSERVER_API void* fgServerStartHeadless(const char* serverName,
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback);
// One of FG_SERVER_*: why the latest start on the calling thread failed.
AIRPLAYSERVER_API int fgServerLastStartError(void);
// FG_SERVER_OK while the receiver is listening and advertised, otherwise the
// reason it stopped being reachable. Cheap; meant to be polled.
AIRPLAYSERVER_API int fgServerGetHealth(void* handle);
AIRPLAYSERVER_API void fgServerStop(void* handle);
// Ends the active sender's session; the sender sees the receiver disconnect.
AIRPLAYSERVER_API void fgServerDisconnect(void* handle);
// Withdraws every PIN approval that has not completed pairing yet. Call it
// when the PIN prompt is closed, cancelled or times out.
AIRPLAYSERVER_API void fgServerRevokePinApproval(void* handle);
// Sends a DACP command such as "playpause", "nextitem", "previtem",
// "volumeup" or "volumedown" to the sender. Blocks for up to a few seconds.
// Returns 1 if the sender accepted it.
AIRPLAYSERVER_API int fgServerRemoteCommand(void* handle, const char* command);
