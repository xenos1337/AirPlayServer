#pragma once
#include <Windows.h>
#include "CSDLPlayer.h"


class CAirServerCallback : public IAirServerCallback
{
public:
	CAirServerCallback();
	virtual ~CAirServerCallback();

public:
	void setPlayer(CSDLPlayer* pPlayer);

public:
	virtual void connected(const char* remoteName, const char* remoteDeviceId);
	virtual void disconnected(const char* remoteName, const char* remoteDeviceId);
	virtual void outputAudio(SFgAudioFrame* data, const char* remoteName, const char* remoteDeviceId);
	virtual void outputH264AccessUnit(SFgH264AccessUnit* data, const char* remoteName, const char* remoteDeviceId);
	virtual void outputVideo(SFgVideoFrame* data, const char* remoteName, const char* remoteDeviceId);
	virtual void videoGeometryChanged(float sourceWidth, float sourceHeight,
		float outputWidth, float outputHeight,
		const char* remoteName, const char* remoteDeviceId);
	virtual void videoSenderPausedChanged(bool paused,
		const char* remoteName, const char* remoteDeviceId);

	// Audio volume control (volume in dB: 0.0 = max, -144.0 = mute)
	virtual void setVolume(float volume, const char* remoteName, const char* remoteDeviceId);
	virtual bool requestPinApproval(const char* remoteAddress, const char* pin);
	virtual bool approvePairingRequest(
		const char* remoteName,
		const char* remoteDeviceId,
		const char* remoteModel,
		const char* remoteOsName,
		const char* remoteOsVersion,
		const char* remoteOsBuildVersion,
		const char* remoteSourceVersion,
		const char* pairingFingerprint);

	virtual void log(int level, const char* msg);
	virtual void trackInfoChanged(const char* title, const char* artist, const char* album);
	virtual void coverArtChanged(const unsigned char* data, int size);
	virtual void remoteControlChanged(bool available);
	virtual void audioFlushed(const char* remoteName, const char* remoteDeviceId);

	virtual bool videoPlay(const char* url, double startSeconds);
	virtual void videoStop();
	virtual void videoSetRate(double rate);
	virtual void videoSeek(double seconds);
	virtual void videoSetVolume(double volume);
	virtual void videoGetPlayback(SFgVideoPlayback* playback);

protected:
	// Media and stream control are only taken from the device whose session
	// is open, that is between connected() and disconnected().
	bool isSessionDevice(const char* remoteDeviceId);

	CSDLPlayer* m_pPlayer;
	SRWLOCK m_sessionLock;  // Guards m_sessionOpen and m_chRemoteDeviceId
	bool m_sessionOpen;
	char m_chRemoteDeviceId[128];
};
