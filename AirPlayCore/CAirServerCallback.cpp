#include "CAirServerCallback.h"
#include "DebugLogger.h"

CAirServerCallback::CAirServerCallback()
	: m_pPlayer(NULL)
	, m_sessionOpen(false)
{
	InitializeSRWLock(&m_sessionLock);
	memset(m_chRemoteDeviceId, 0, 128);
}

CAirServerCallback::~CAirServerCallback()
{
}

void CAirServerCallback::setPlayer(CSDLPlayer* pPlayer)
{
	m_pPlayer = pPlayer;
}

bool CAirServerCallback::isSessionDevice(const char* remoteDeviceId)
{
	if (remoteDeviceId == NULL)
	{
		remoteDeviceId = "";
	}
	AcquireSRWLockShared(&m_sessionLock);
	bool match = m_sessionOpen &&
		0 == strncmp(m_chRemoteDeviceId, remoteDeviceId, sizeof(m_chRemoteDeviceId) - 1);
	ReleaseSRWLockShared(&m_sessionLock);
	return match;
}

void CAirServerCallback::connected(const char* remoteName, const char* remoteDeviceId) {
	DebugLogger::Write("connection", "connected name=%s device=%s", remoteName ? remoteName : "(null)", remoteDeviceId ? remoteDeviceId : "(null)");
	AcquireSRWLockExclusive(&m_sessionLock);
	strncpy_s(m_chRemoteDeviceId, remoteDeviceId != NULL ? remoteDeviceId : "", _TRUNCATE);
	m_sessionOpen = true;
	ReleaseSRWLockExclusive(&m_sessionLock);

	if (m_pPlayer) {
		m_pPlayer->setConnected(true, remoteName != NULL ? remoteName : "");
	}
}

void CAirServerCallback::disconnected(const char* remoteName, const char* remoteDeviceId) {
	DebugLogger::Write("connection", "disconnected name=%s device=%s", remoteName ? remoteName : "(null)", remoteDeviceId ? remoteDeviceId : "(null)");
	AcquireSRWLockExclusive(&m_sessionLock);
	m_sessionOpen = false;
	memset(m_chRemoteDeviceId, 0, 128);
	ReleaseSRWLockExclusive(&m_sessionLock);

	if (m_pPlayer) {
		m_pPlayer->setConnected(false, NULL);
	}
}

void CAirServerCallback::outputAudio(SFgAudioFrame* data, const char* remoteName, const char* remoteDeviceId)
{
	if (m_pPlayer && isSessionDevice(remoteDeviceId))
	{
		m_pPlayer->outputAudio(data);
	}
}

void CAirServerCallback::outputH264AccessUnit(SFgH264AccessUnit* data, const char* remoteName, const char* remoteDeviceId)
{
	(void)data;
	(void)remoteName;
	(void)remoteDeviceId;
}

void CAirServerCallback::outputVideo(SFgVideoFrame* data, const char* remoteName, const char* remoteDeviceId)
{
	if (m_pPlayer && isSessionDevice(remoteDeviceId))
	{
		m_pPlayer->outputVideo(data);
	}
}

void CAirServerCallback::videoGeometryChanged(float sourceWidth, float sourceHeight,
	float outputWidth, float outputHeight,
	const char* remoteName, const char* remoteDeviceId)
{
	UNREFERENCED_PARAMETER(sourceWidth);
	UNREFERENCED_PARAMETER(sourceHeight);
	UNREFERENCED_PARAMETER(outputWidth);
	UNREFERENCED_PARAMETER(outputHeight);
	UNREFERENCED_PARAMETER(remoteName);
	UNREFERENCED_PARAMETER(remoteDeviceId);
}

void CAirServerCallback::videoSenderPausedChanged(bool paused,
	const char* remoteName, const char* remoteDeviceId)
{
	DebugLogger::Write("connection", "video sender %s name=%s device=%s",
		paused ? "paused" : "resumed", remoteName ? remoteName : "(null)",
		remoteDeviceId ? remoteDeviceId : "(null)");
	if (m_pPlayer && isSessionDevice(remoteDeviceId)) {
		m_pPlayer->setSenderPaused(paused);
	}
}

void CAirServerCallback::setVolume(float volume, const char* remoteName, const char* remoteDeviceId)
{
	DebugLogger::Write("audio", "volume=%.3f name=%s device=%s", volume, remoteName ? remoteName : "(null)", remoteDeviceId ? remoteDeviceId : "(null)");
	if (m_pPlayer)
	{
		m_pPlayer->setVolume(volume);
	}
}

void CAirServerCallback::trackInfoChanged(const char* title, const char* artist, const char* album)
{
	DebugLogger::Write("audio", "track title=%s artist=%s album=%s", title ? title : "(null)",
		artist ? artist : "(null)", album ? album : "(null)");
	if (m_pPlayer)
	{
		m_pPlayer->trackInfoChanged(title, artist, album);
	}
}

void CAirServerCallback::coverArtChanged(const unsigned char* data, int size)
{
	DebugLogger::Write("audio", "cover art %d bytes", size);
	if (m_pPlayer)
	{
		m_pPlayer->coverArtChanged(data, size);
	}
}

void CAirServerCallback::remoteControlChanged(bool available)
{
	DebugLogger::Write("audio", "remote control %s", available ? "available" : "unavailable");
	if (m_pPlayer)
	{
		m_pPlayer->setRemoteControlAvailable(available);
	}
}

void CAirServerCallback::audioFlushed(const char* remoteName, const char* remoteDeviceId)
{
	DebugLogger::Write("audio", "flush name=%s device=%s", remoteName ? remoteName : "(null)", remoteDeviceId ? remoteDeviceId : "(null)");
	if (m_pPlayer && isSessionDevice(remoteDeviceId))
	{
		m_pPlayer->flushAudio();
	}
}

bool CAirServerCallback::videoPlay(const char* url, double startSeconds)
{
	// The URL can carry access tokens, so it is not logged.
	DebugLogger::Write("video", "play from %.1f s", startSeconds);
	return m_pPlayer != NULL && m_pPlayer->videoStream().play(url, startSeconds);
}

void CAirServerCallback::videoStop()
{
	DebugLogger::Write("video", "stop");
	if (m_pPlayer)
	{
		m_pPlayer->videoStream().stop();
	}
}

void CAirServerCallback::videoSetRate(double rate)
{
	DebugLogger::Write("video", "rate %.2f", rate);
	if (m_pPlayer)
	{
		m_pPlayer->videoStream().setRate(rate);
	}
}

void CAirServerCallback::videoSeek(double seconds)
{
	DebugLogger::Write("video", "seek to %.1f s", seconds);
	if (m_pPlayer)
	{
		m_pPlayer->videoStream().seek(seconds);
	}
}

void CAirServerCallback::videoSetVolume(double volume)
{
	DebugLogger::Write("video", "volume %.2f", volume);
	if (m_pPlayer)
	{
		m_pPlayer->videoStream().setSenderVolume(volume);
	}
}

void CAirServerCallback::videoGetPlayback(SFgVideoPlayback* playback)
{
	if (m_pPlayer)
	{
		m_pPlayer->videoStream().getPlayback(playback);
	}
}

bool CAirServerCallback::requestPinApproval(const char* remoteAddress, const char* pin)
{
	return m_pPlayer != NULL && m_pPlayer->requestPinApproval(remoteAddress, pin);
}

bool CAirServerCallback::approvePairingRequest(
	const char* remoteName,
	const char* remoteDeviceId,
	const char* remoteModel,
	const char* remoteOsName,
	const char* remoteOsVersion,
	const char* remoteOsBuildVersion,
	const char* remoteSourceVersion,
	const char* pairingFingerprint)
{
	UNREFERENCED_PARAMETER(remoteDeviceId);
	UNREFERENCED_PARAMETER(remoteModel);
	UNREFERENCED_PARAMETER(remoteOsName);
	UNREFERENCED_PARAMETER(remoteOsVersion);
	UNREFERENCED_PARAMETER(remoteOsBuildVersion);
	UNREFERENCED_PARAMETER(remoteSourceVersion);
	UNREFERENCED_PARAMETER(pairingFingerprint);

	DebugLogger::Write("connection", "pairing request from %s", remoteName != NULL ? remoteName : "Unknown device");
	return true;
}

void CAirServerCallback::log(int level, const char* msg)
{
	DebugLogger::Write("airplay", "level=%d %s", level, msg ? msg : "(null)");
#ifdef _DEBUG
	if (msg != NULL) {
		OutputDebugStringA(msg);
		OutputDebugStringA("\n");
	}
#endif
}
