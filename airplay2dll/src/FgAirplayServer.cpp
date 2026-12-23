#include "pch.h"
#include "FgAirplayServer.h"
#include "Airplay2Head.h"
#include <limits>
#include <array>
#include <bcrypt.h>
#include <cstdlib>
#include <fstream>
#include <new>
#include <vector>
#include "CAutoLock.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

static BOOL GetPrimaryMacAddress(char strMac[6]);

namespace {

constexpr size_t kPairingSeedSize = 32;

bool environmentFlagEnabled(const char* name)
{
	char value[8] = {};
	const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
	return length > 0 && length < sizeof(value)
		&& (value[0] == '1' || value[0] == 'y' || value[0] == 'Y'
			|| value[0] == 't' || value[0] == 'T');
}

int hexNibble(char value)
{
	if (value >= '0' && value <= '9') { return value - '0'; }
	if (value >= 'a' && value <= 'f') { return value - 'a' + 10; }
	if (value >= 'A' && value <= 'F') { return value - 'A' + 10; }
	return -1;
}

bool loadConfiguredHardwareAddress(char address[6])
{
	char value[32] = {};
	const DWORD length = GetEnvironmentVariableA("MIRRORSIM_HARDWARE_ADDRESS", value, sizeof(value));
	if (length != 12)
	{
		return false;
	}

	for (size_t index = 0; index < 6; ++index)
	{
		const int high = hexNibble(value[index * 2]);
		const int low = hexNibble(value[index * 2 + 1]);
		if (high < 0 || low < 0)
		{
			return false;
		}
		address[index] = static_cast<char>((high << 4) | low);
	}
	return true;
}

std::string pairingSeedPath()
{
	char appData[MAX_PATH] = {};
	const DWORD length = GetEnvironmentVariableA("APPDATA", appData, MAX_PATH);
	if (length == 0 || length >= MAX_PATH) {
		return std::string();
	}

	return std::string(appData, length) + "\\MirrorSim\\receiver-pairing-seed.bin";
}

bool ensureParentDirectory(const std::string& filePath)
{
	const size_t separator = filePath.find_last_of("\\/");
	if (separator == std::string::npos) {
		return false;
	}

	const std::string directory = filePath.substr(0, separator);
	if (CreateDirectoryA(directory.c_str(), NULL) || GetLastError() == ERROR_ALREADY_EXISTS) {
		return true;
	}

	return false;
}

bool fillRandomSeed(unsigned char* buffer, size_t length)
{
	return BCryptGenRandom(NULL, buffer, static_cast<ULONG>(length), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool loadOrCreatePairingSeed(std::array<unsigned char, kPairingSeedSize>& seed)
{
	const std::string filePath = pairingSeedPath();
	if (filePath.empty()) {
		return false;
	}

	std::ifstream input(filePath, std::ios::binary);
	if (input.good()) {
		input.read(reinterpret_cast<char*>(seed.data()), static_cast<std::streamsize>(seed.size()));
		if (input.gcount() == static_cast<std::streamsize>(seed.size())) {
			return true;
		}
	}

	if (!fillRandomSeed(seed.data(), seed.size())) {
		return false;
	}

	if (!ensureParentDirectory(filePath)) {
		return true;
	}

	std::ofstream output(filePath, std::ios::binary | std::ios::trunc);
	if (!output.good()) {
		return true;
	}

	output.write(reinterpret_cast<const char*>(seed.data()), static_cast<std::streamsize>(seed.size()));
	return true;
}

bool deriveHardwareAddress(const std::array<unsigned char, kPairingSeedSize>& seed, char address[6])
{
	BCRYPT_ALG_HANDLE algorithm = NULL;
	if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) {
		return false;
	}

	unsigned char digest[32] = {};
	const NTSTATUS status = BCryptHash(algorithm, NULL, 0,
		const_cast<PUCHAR>(seed.data()), static_cast<ULONG>(seed.size()), digest, sizeof(digest));
	BCryptCloseAlgorithmProvider(algorithm, 0);
	if (status != 0) {
		return false;
	}

	memcpy(address, digest, 6);
	address[0] = static_cast<char>((digest[0] & 0xFE) | 0x02);
	return true;
}

} // namespace

FgAirplayServer::FgAirplayServer()
	: m_pCallback(NULL)
	, m_pDnsSd(NULL)
	, m_pAirplay(NULL)
	, m_pRaop(NULL)
	, m_compressedOnly(false)
	, m_pChannel(NULL)
	, m_dacpPort(0)
{
	memset(&m_stRaopCB, 0, sizeof(raop_callbacks_t));
	m_stRaopCB.cls = this;

	m_stRaopCB.connected = connected;
	m_stRaopCB.disconnected = disconnected;
	m_stRaopCB.audio_set_volume = audio_set_volume;
	m_stRaopCB.audio_set_metadata = audio_set_metadata;
	m_stRaopCB.audio_set_coverart = audio_set_coverart;
	m_stRaopCB.audio_remote_control_id = audio_remote_control_id;
	m_stRaopCB.audio_process = audio_process;
	m_stRaopCB.audio_flush = audio_flush;
	m_stRaopCB.pairing_request = pairing_request;
	m_stRaopCB.video_process = video_process;
	m_stRaopCB.pin_request = pin_request;
	m_stRaopCB.video_report_geometry = video_report_geometry;
	m_stRaopCB.video_set_sender_paused = video_set_sender_paused;
	m_stRaopCB.session_event = session_event;

	InitializeSRWLock(&m_lockChannel);
	InitializeSRWLock(&m_lockRemote);
}

FgAirplayServer::~FgAirplayServer()
{
	stop();
}

int FgAirplayServer::start(const char* serverName,
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback, const char* password,
	unsigned int displayWidth, unsigned int displayHeight, bool videoStreaming, bool compressedOnly)
{
	if (serverName == NULL || serverName[0] == '\0' || strlen(serverName) > AIRPLAY_NAME_MAX_BYTES) {
		return FG_SERVER_ERROR_INVALID_NAME;
	}
	if (raopPort > 0xffff || airplayPort > 0xffff) {
		return FG_SERVER_ERROR_OTHER;
	}

	m_pCallback = callback;
	const char* authPassword = (password != NULL && password[0] != '\0') ? password : NULL;
	m_compressedOnly = compressedOnly;
	// The PIN is only asked for by the RAOP service. A video would get past it.
	const int playsVideo = videoStreaming && authPassword == NULL ? 1 : 0;

	unsigned short raop_port = (unsigned short)raopPort;
	unsigned short airplay_port = (unsigned short)airplayPort;
	char hwaddr[] = { 0x48, 0x5d, 0x60, 0x7c, static_cast<char>(0xee), 0x22 };
	std::array<unsigned char, kPairingSeedSize> pairingSeed = {};
	const bool hasPersistentPairingSeed = loadOrCreatePairingSeed(pairingSeed);
	// Only the headless adapter may advertise the receiver itself or pin its
	// hardware address; the app ignores both variables.
	const bool externalDiscovery = compressedOnly && environmentFlagEnabled("MIRRORSIM_EXTERNAL_DNSSD");
	const bool configuredAddress = compressedOnly && loadConfiguredHardwareAddress(hwaddr);

	int error = FG_SERVER_OK;
	do {

		if (!configuredAddress && !GetPrimaryMacAddress(hwaddr))
		{
			const bool derived = hasPersistentPairingSeed && deriveHardwareAddress(pairingSeed, hwaddr);
			if (m_pCallback)
			{
				m_pCallback->log(RAOP_LOG_WARNING, derived
					? "No usable network adapter address, using one derived from the pairing seed"
					: "No usable network adapter address, using the default hardware address");
			}
		}

		m_pAirplay = hasPersistentPairingSeed
			? airplay_init_with_seed(10, pairingSeed.data())
			: airplay_init(10);
		if (m_pAirplay == NULL) {
			error = FG_SERVER_ERROR_OTHER;
			break;
		}
		airplay_set_log_level(m_pAirplay, RAOP_LOG_DEBUG);
		airplay_set_log_callback(m_pAirplay, &log_callback, this);
		if (playsVideo) {
			airplay_video_callbacks_t video = {};
			video.cls = this;
			video.play = video_play;
			video.stop = video_stop;
			video.set_rate = video_set_rate;
			video.seek = video_seek;
			video.set_volume = video_set_volume;
			video.get_info = video_get_info;
			airplay_set_video_callbacks(m_pAirplay, &video);
		}
		int ret = airplay_start(m_pAirplay, &airplay_port, hwaddr, sizeof(hwaddr));
		if (ret != 1) {
			error = ret == AIRPLAY_ERROR_PORT_IN_USE ? FG_SERVER_ERROR_PORT_IN_USE : FG_SERVER_ERROR_OTHER;
			break;
		}

		m_pRaop = hasPersistentPairingSeed
			? raop_init_with_seed(10, &m_stRaopCB, pairingSeed.data())
			: raop_init(10, &m_stRaopCB);
		if (m_pRaop == NULL) {
			error = FG_SERVER_ERROR_OTHER;
			break;
		}

		raop_set_log_level(m_pRaop, RAOP_LOG_DEBUG);
		raop_set_log_callback(m_pRaop, &log_callback, this);
		raop_set_password(m_pRaop, authPassword);
		raop_set_display_size(m_pRaop, displayWidth, displayHeight);
		raop_set_identity(m_pRaop, serverName, hwaddr, sizeof(hwaddr));
		raop_set_video_supported(m_pRaop, playsVideo);
		// Senders are told this port in the reply to their mirror SETUP, which
		// can arrive as soon as the service listens.
		raop_set_port(m_pRaop, raop_port);
		ret = raop_start(m_pRaop, &raop_port);
		if (ret != 1) {
			error = ret == RAOP_ERROR_PORT_IN_USE ? FG_SERVER_ERROR_PORT_IN_USE : FG_SERVER_ERROR_OTHER;
			break;
		}
		raop_set_port(m_pRaop, raop_port);

		if (!externalDiscovery)
		{
			int dnssdError = 0;
			m_pDnsSd = dnssd_init(&dnssdError);
			if (m_pDnsSd == NULL ||
				dnssd_register_raop(m_pDnsSd, serverName, raop_port, hwaddr, sizeof(hwaddr), authPassword != NULL ? 1 : 0, playsVideo) < 0 ||
				dnssd_register_airplay(m_pDnsSd, serverName, airplay_port, hwaddr, sizeof(hwaddr), authPassword != NULL ? 1 : 0, playsVideo) < 0) {
				error = FG_SERVER_ERROR_BONJOUR;
				break;
			}
		}
		else
		{
			raop_log_info(m_pRaop, "External DNS-SD advertisement enabled");
		}

		raop_log_info(m_pRaop, "Startup complete");
	} while (false);

	if (error != FG_SERVER_OK) {
		stop();
	}

	return error;
}

int FgAirplayServer::health()
{
	if (m_pRaop == NULL || m_pAirplay == NULL ||
		!raop_is_running(m_pRaop) || !airplay_is_running(m_pAirplay)) {
		return FG_SERVER_ERROR_OTHER;
	}
	if (m_pDnsSd != NULL && !dnssd_is_registered(m_pDnsSd)) {
		return FG_SERVER_ERROR_BONJOUR;
	}
	return FG_SERVER_OK;
}

void FgAirplayServer::disconnect()
{
	if (m_pRaop != NULL) {
		raop_disconnect_session(m_pRaop);
	}
}

void FgAirplayServer::revokePinApproval()
{
	if (m_pRaop != NULL) {
		raop_revoke_pin_approval(m_pRaop);
	}
}

enum DacpResult {
	// No connection: the sender may have moved its remote control service.
	DACP_UNREACHABLE,
	// The request went out but was not confirmed.
	DACP_FAILED,
	DACP_OK
};

// Sends one DACP request and waits for the reply. Senders answer 204 No
// Content when they accept a command.
static DacpResult sendDacpRequest(const unsigned char* address, int addressLength, unsigned short port,
	const std::string& activeRemote, const char* command)
{
	sockaddr_storage target = {};
	int targetLength;
	if (addressLength == 4) {
		sockaddr_in* in4 = (sockaddr_in*)&target;
		in4->sin_family = AF_INET;
		in4->sin_port = htons(port);
		memcpy(&in4->sin_addr, address, 4);
		targetLength = sizeof(sockaddr_in);
	} else if (addressLength == 16) {
		sockaddr_in6* in6 = (sockaddr_in6*)&target;
		in6->sin6_family = AF_INET6;
		in6->sin6_port = htons(port);
		memcpy(&in6->sin6_addr, address, 16);
		targetLength = sizeof(sockaddr_in6);
	} else {
		return DACP_UNREACHABLE;
	}

	SOCKET sock = socket(target.ss_family, SOCK_STREAM, IPPROTO_TCP);
	if (sock == INVALID_SOCKET) {
		return DACP_UNREACHABLE;
	}
	DacpResult result = DACP_UNREACHABLE;
	u_long nonBlocking = 1;
	ioctlsocket(sock, FIONBIO, &nonBlocking);
	connect(sock, (sockaddr*)&target, targetLength);
	fd_set writable;
	FD_ZERO(&writable);
	FD_SET(sock, &writable);
	timeval timeout = { 2, 0 };
	if (select(0, NULL, &writable, NULL, &timeout) == 1) {
		result = DACP_FAILED;
		u_long blocking = 0;
		ioctlsocket(sock, FIONBIO, &blocking);
		DWORD receiveTimeout = 2000;
		setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&receiveTimeout, sizeof(receiveTimeout));
		std::string request = std::string("GET /ctrl-int/1/") + command + " HTTP/1.1\r\n"
			"Host: starlight.local\r\n"
			"Active-Remote: " + activeRemote + "\r\n\r\n";
		char reply[64] = {};
		if (send(sock, request.c_str(), (int)request.size(), 0) == (int)request.size() &&
			recv(sock, reply, sizeof(reply) - 1, 0) > 12 && reply[9] == '2') {
			// "HTTP/1.1 204 No Content"
			result = DACP_OK;
		}
	}
	closesocket(sock);
	return result;
}

bool FgAirplayServer::sendRemoteCommand(const char* command)
{
	// Only plain DACP command names go into the request line.
	if (m_pRaop == NULL || command == NULL || *command == '\0') {
		return false;
	}
	for (const char* c = command; *c != '\0'; ++c) {
		if (*c < 'a' || *c > 'z') {
			return false;
		}
	}

	try {
		std::string dacpId, activeRemote;
		unsigned short port;
		{
			CAutoLock oLock(m_lockRemote);
			dacpId = m_dacpId;
			activeRemote = m_activeRemote;
			port = m_dacpPort;
		}
		unsigned char address[16];
		int addressLength = raop_get_session_address(m_pRaop, address, sizeof(address));
		if (dacpId.empty() || addressLength == 0) {
			return false;
		}

		// The port is looked up once per sender. If nothing answers there, it
		// is looked up again in case the sender restarted its remote control
		// service. A request that went out is never repeated: the sender may
		// have carried it out without confirming it.
		for (int attempt = 0; attempt < 2; ++attempt) {
			if (port == 0) {
				if (m_pDnsSd == NULL || dnssd_resolve_dacp(m_pDnsSd, dacpId.c_str(), &port, 2000) != 0) {
					raop_log_info(m_pRaop, "Remote control: sender %s not found", dacpId.c_str());
					return false;
				}
				CAutoLock oLock(m_lockRemote);
				if (m_dacpId == dacpId) {
					m_dacpPort = port;
				}
			}
			const DacpResult result = sendDacpRequest(address, addressLength, port, activeRemote, command);
			if (result == DACP_OK) {
				return true;
			}
			if (result == DACP_FAILED) {
				break;
			}
			port = 0;
		}
		raop_log_info(m_pRaop, "Remote control: command %s failed", command);
	} catch (...) {
	}
	return false;
}

void FgAirplayServer::stop()
{
	// Stop advertising first so that no new sender arrives during shutdown.
	if (m_pDnsSd) {
		dnssd_unregister_airplay(m_pDnsSd);
		dnssd_unregister_raop(m_pDnsSd);
		dnssd_destroy(m_pDnsSd);
		m_pDnsSd = NULL;
	}

	// Destroying a service ends its threads, so no callback runs once these
	// calls have returned. An open session is reported as disconnected first.
	// The AirPlay service goes first: a video request looks at the RAOP one.
	if (m_pAirplay) {
		airplay_destroy(m_pAirplay);
		m_pAirplay = NULL;
	}

	if (m_pRaop) {
		raop_destroy(m_pRaop);
		m_pRaop = NULL;
	}

	releaseChannel();
	m_pCallback = NULL;
}

void FgAirplayServer::releaseChannel()
{
	FgAirplayChannel* pChannel;
	{
		CAutoLock oLock(m_lockChannel);
		pChannel = m_pChannel;
		m_pChannel = NULL;
	}
	// Outside the lock: the last reference frees the decoder.
	if (pChannel) {
		pChannel->release();
	}
}

void FgAirplayServer::connected(void* cls, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer)
	{
		return;
	}
	// Every session decodes with a decoder of its own.
	pServer->releaseChannel();
	if (!pServer->m_compressedOnly)
	{
		FgAirplayChannel* pChannel = new (std::nothrow) FgAirplayChannel(pServer->m_pCallback);
		CAutoLock oLock(pServer->m_lockChannel);
		pServer->m_pChannel = pChannel;
	}

	if (pServer->m_pCallback != NULL)
	{
		pServer->m_pCallback->connected(remoteName, remoteDeviceId);
	}
}

void FgAirplayServer::disconnected(void* cls, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer)
	{
		return;
	}
	{
		CAutoLock oLock(pServer->m_lockRemote);
		pServer->m_dacpId.clear();
		pServer->m_activeRemote.clear();
		pServer->m_dacpPort = 0;
	}
	if (pServer->m_pCallback != NULL)
	{
		pServer->m_pCallback->remoteControlChanged(false);
		pServer->m_pCallback->disconnected(remoteName, remoteDeviceId);
	}
	// The session's streams have stopped, so nothing decodes any more.
	pServer->releaseChannel();
}

int FgAirplayServer::pairing_request(
	void* cls,
	const char* remoteName,
	const char* remoteDeviceId,
	const char* remoteModel,
	const char* remoteOsName,
	const char* remoteOsVersion,
	const char* remoteOsBuildVersion,
	const char* remoteSourceVersion,
	const char* pairingFingerprint)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer || pServer->m_pCallback == NULL)
	{
		return 1;
	}

	return pServer->m_pCallback->approvePairingRequest(
		remoteName,
		remoteDeviceId,
		remoteModel,
		remoteOsName,
		remoteOsVersion,
		remoteOsBuildVersion,
		remoteSourceVersion,
		pairingFingerprint) ? 1 : 0;
}

void FgAirplayServer::audio_set_volume(void* cls, void* session, float volume, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer)
	{
		return;
	}

	if (pServer->m_pCallback != NULL)
	{
		// Forward volume to callback (volume is in dB: 0.0 = max, -144.0 = mute)
		pServer->m_pCallback->setVolume(volume, remoteName, remoteDeviceId);
	}
}

// Track details sit one container deep; anything nested deeper than this is
// not a track listing.
static const int kMaxDmapDepth = 4;

// DMAP is a list of items: a 4-character tag, a big-endian 32-bit length,
// then the value. Track details come inside an "mlit" container.
static void readDmapTrack(const unsigned char* data, int size, int depth,
	std::string& title, std::string& artist, std::string& album)
{
	while (size >= 8) {
		const unsigned int length = ((unsigned int)data[4] << 24) | ((unsigned int)data[5] << 16) |
			((unsigned int)data[6] << 8) | (unsigned int)data[7];
		if (length > (unsigned int)(size - 8)) {
			return;
		}
		const char* value = (const char*)data + 8;
		if (memcmp(data, "mlit", 4) == 0) {
			if (depth < kMaxDmapDepth) {
				readDmapTrack(data + 8, (int)length, depth + 1, title, artist, album);
			}
		} else if (memcmp(data, "minm", 4) == 0) {
			title.assign(value, length);
		} else if (memcmp(data, "asar", 4) == 0) {
			artist.assign(value, length);
		} else if (memcmp(data, "asal", 4) == 0) {
			album.assign(value, length);
		}
		data += 8 + length;
		size -= 8 + (int)length;
	}
}

void FgAirplayServer::audio_set_metadata(void* cls, void* session, const void* buffer, int buflen, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || pServer->m_pCallback == NULL || buffer == NULL || buflen <= 0) {
		return;
	}
	try {
		std::string title, artist, album;
		readDmapTrack((const unsigned char*)buffer, buflen, 0, title, artist, album);
		if (!title.empty() || !artist.empty() || !album.empty()) {
			pServer->m_pCallback->trackInfoChanged(title.c_str(), artist.c_str(), album.c_str());
		}
	} catch (...) {
		// Out of memory: this track keeps its previous details.
	}
}

void FgAirplayServer::audio_remote_control_id(void* cls, const char* dacpId, const char* activeRemote,
	const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || dacpId == NULL || activeRemote == NULL) {
		return;
	}
	bool changed = false;
	try {
		CAutoLock oLock(pServer->m_lockRemote);
		changed = pServer->m_dacpId != dacpId || pServer->m_activeRemote != activeRemote;
		if (changed) {
			pServer->m_dacpId = dacpId;
			pServer->m_activeRemote = activeRemote;
			pServer->m_dacpPort = 0;
		}
	} catch (...) {
		return;
	}
	if (changed && pServer->m_pCallback != NULL) {
		pServer->m_pCallback->remoteControlChanged(true);
	}
}

void FgAirplayServer::audio_set_coverart(void* cls, void* session, const void* buffer, int buflen, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || pServer->m_pCallback == NULL || buffer == NULL ||
		buflen <= 0 || buflen > AIRPLAY_COVER_ART_MAX_BYTES) {
		return;
	}
	pServer->m_pCallback->coverArtChanged((const unsigned char*)buffer, buflen);
}

void FgAirplayServer::audio_process(void* cls, pcm_data_struct* data, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer || !data || !data->data || data->data_len <= 0
		|| data->sample_rate < 8000 || data->sample_rate > 192000
		|| data->channels == 0 || data->channels > 2
		|| data->bits_per_sample != 16
		|| data->data_len % (data->channels * 2) != 0)
	{
		return;
	}

	if (pServer->m_pCallback != NULL)
	{
		// The samples stay valid for the duration of the call.
		SFgAudioFrame frame = {};
		frame.bitsPerSample = data->bits_per_sample;
		frame.channels = data->channels;
		frame.pts = data->pts;
		frame.sampleRate = data->sample_rate;
		frame.dataLen = data->data_len;
		frame.data = (unsigned char*)data->data;

		pServer->m_pCallback->outputAudio(&frame, remoteName, remoteDeviceId);
	}
}

void FgAirplayServer::audio_flush(void* cls, void* session, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer != NULL && pServer->m_pCallback != NULL)
	{
		pServer->m_pCallback->audioFlushed(remoteName, remoteDeviceId);
	}
}

void FgAirplayServer::video_process(void* cls, h264_decode_struct* h264data, const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer || !h264data || h264data->data == NULL || h264data->data_len <= 0)
	{
		return;
	}

	if (pServer->m_pCallback != NULL)
	{
		SFgH264AccessUnit frame = {};
		frame.pts = h264data->pts;
		frame.dts = h264data->pts;
		frame.duration = 0;
		frame.isKey = h264data->frame_type == 0 ? 1 : 0;
		frame.dataLen = h264data->data_len;
		frame.data = h264data->data;

		pServer->m_pCallback->outputH264AccessUnit(&frame, remoteName, remoteDeviceId);
	}

	// The reference keeps the decoder alive if the session ends meanwhile.
	FgAirplayChannel* pChannel = NULL;
	{
		CAutoLock oLock(pServer->m_lockChannel);
		pChannel = pServer->m_pChannel;
		if (pChannel) {
			pChannel->addRef();
		}
	}
	if (pChannel)
	{
		SFgH264Data data = {};
		data.size = h264data->data_len;
		data.data = h264data->data;
		data.is_key = h264data->frame_type == 0 ? 1 : 0;
		pChannel->decodeH264Data(&data, remoteName, remoteDeviceId);
		pChannel->release();
	}
}

void FgAirplayServer::video_report_geometry(void* cls, float sourceWidth, float sourceHeight,
	float outputWidth, float outputHeight,
	const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || pServer->m_pCallback == NULL)
	{
		return;
	}

	pServer->m_pCallback->videoGeometryChanged(sourceWidth, sourceHeight,
		outputWidth, outputHeight, remoteName, remoteDeviceId);
}

void FgAirplayServer::video_set_sender_paused(void* cls, int paused,
	const char* remoteName, const char* remoteDeviceId)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || pServer->m_pCallback == NULL)
	{
		return;
	}

	pServer->m_pCallback->videoSenderPausedChanged(paused != 0, remoteName, remoteDeviceId);
}

int FgAirplayServer::pin_request(void* cls, const char* remoteAddress, const char* pin)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || pServer->m_pCallback == NULL) {
		return 0;
	}
	return pServer->m_pCallback->requestPinApproval(remoteAddress, pin) ? 1 : 0;
}

void FgAirplayServer::session_event(void* cls, int event)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (pServer == NULL || pServer->m_pCallback == NULL) {
		return;
	}
	switch (event) {
	case RAOP_EVENT_PAIRING_STARTED:
		pServer->m_pCallback->receiverEvent(FG_EVENT_PAIRING_STARTED);
		break;
	case RAOP_EVENT_PAIRING_FAILED:
		pServer->m_pCallback->receiverEvent(FG_EVENT_PAIRING_FAILED);
		break;
	case RAOP_EVENT_AUDIO_DECODE_ERROR:
		pServer->m_pCallback->receiverEvent(FG_EVENT_AUDIO_DECODE_ERROR);
		break;
	case RAOP_EVENT_MIRROR_TRANSPORT_LOST:
		pServer->m_pCallback->receiverEvent(FG_EVENT_MIRROR_TRANSPORT_LOST);
		break;
	}
}

int FgAirplayServer::video_play(void* cls, const char* url, double startSeconds,
	const unsigned char* remote, int remotelen)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	// While one device mirrors, no other may put its video on the screen. The
	// RAOP service starts after this one and may not exist yet.
	if (pServer->m_pRaop != NULL) {
		unsigned char address[16];
		const int length = raop_get_session_address(pServer->m_pRaop, address, sizeof(address));
		if (length != 0 && (length != remotelen || memcmp(address, remote, (size_t)length) != 0)) {
			return 0;
		}
	}
	return pServer->m_pCallback->videoPlay(url, startSeconds) ? 1 : 0;
}

void FgAirplayServer::video_stop(void* cls)
{
	((FgAirplayServer*)cls)->m_pCallback->videoStop();
}

void FgAirplayServer::video_set_rate(void* cls, double rate)
{
	((FgAirplayServer*)cls)->m_pCallback->videoSetRate(rate);
}

void FgAirplayServer::video_seek(void* cls, double seconds)
{
	((FgAirplayServer*)cls)->m_pCallback->videoSeek(seconds);
}

void FgAirplayServer::video_set_volume(void* cls, double volume)
{
	((FgAirplayServer*)cls)->m_pCallback->videoSetVolume(volume);
}

void FgAirplayServer::video_get_info(void* cls, airplay_video_info_t* info)
{
	SFgVideoPlayback playback = {};
	((FgAirplayServer*)cls)->m_pCallback->videoGetPlayback(&playback);
	switch (playback.state) {
	case FG_VIDEO_LOADING: info->state = AIRPLAY_VIDEO_LOADING; break;
	case FG_VIDEO_READY: info->state = AIRPLAY_VIDEO_READY; break;
	case FG_VIDEO_FINISHED: info->state = AIRPLAY_VIDEO_FINISHED; break;
	default: info->state = AIRPLAY_VIDEO_IDLE; break;
	}
	info->duration = playback.duration;
	info->position = playback.position;
	info->rate = playback.rate;
}

void FgAirplayServer::log_callback(void* cls, int level, const char* msg)
{
	FgAirplayServer* pServer = (FgAirplayServer*)cls;
	if (!pServer) 
	{
		return;
	}
	if (pServer->m_pCallback)
	{
		pServer->m_pCallback->log(level, msg);
	}
}

static bool IsUsableUnicastAddress(const IP_ADAPTER_UNICAST_ADDRESS* address)
{
	if (address == NULL || address->Address.lpSockaddr == NULL) {
		return false;
	}
	if (address->DadState != IpDadStatePreferred &&
		address->DadState != IpDadStateDeprecated) {
		return false;
	}

	if (address->Address.lpSockaddr->sa_family == AF_INET) {
		const sockaddr_in* ipv4 =
			reinterpret_cast<const sockaddr_in*>(address->Address.lpSockaddr);
		return ipv4->sin_addr.s_addr != INADDR_ANY &&
			ipv4->sin_addr.s_addr != INADDR_BROADCAST;
	}

	if (address->Address.lpSockaddr->sa_family == AF_INET6) {
		const sockaddr_in6* ipv6 =
			reinterpret_cast<const sockaddr_in6*>(address->Address.lpSockaddr);
		return !IN6_IS_ADDR_UNSPECIFIED(&ipv6->sin6_addr) &&
			!IN6_IS_ADDR_MULTICAST(&ipv6->sin6_addr);
	}

	return false;
}

static bool GetUsableAddressFamilies(const IP_ADAPTER_ADDRESSES* adapter,
	bool* hasIpv4, bool* hasIpv6)
{
	*hasIpv4 = false;
	*hasIpv6 = false;

	for (const IP_ADAPTER_UNICAST_ADDRESS* address = adapter->FirstUnicastAddress;
		address != NULL; address = address->Next) {
		if (!IsUsableUnicastAddress(address)) {
			continue;
		}

		if (address->Address.lpSockaddr->sa_family == AF_INET) {
			*hasIpv4 = true;
		}
		else if (address->Address.lpSockaddr->sa_family == AF_INET6) {
			*hasIpv6 = true;
		}
	}

	return *hasIpv4 || *hasIpv6;
}

static bool HasUsableGateway(const IP_ADAPTER_ADDRESSES* adapter)
{
	for (const IP_ADAPTER_GATEWAY_ADDRESS_LH* gateway = adapter->FirstGatewayAddress;
		gateway != NULL; gateway = gateway->Next) {
		if (gateway->Address.lpSockaddr == NULL) {
			continue;
		}

		if (gateway->Address.lpSockaddr->sa_family == AF_INET) {
			const sockaddr_in* ipv4 =
				reinterpret_cast<const sockaddr_in*>(gateway->Address.lpSockaddr);
			if (ipv4->sin_addr.s_addr != INADDR_ANY) {
				return true;
			}
		}
		else if (gateway->Address.lpSockaddr->sa_family == AF_INET6) {
			const sockaddr_in6* ipv6 =
				reinterpret_cast<const sockaddr_in6*>(gateway->Address.lpSockaddr);
			if (!IN6_IS_ADDR_UNSPECIFIED(&ipv6->sin6_addr)) {
				return true;
			}
		}
	}

	return false;
}

static ULONG GetAdapterMetric(const IP_ADAPTER_ADDRESSES* adapter,
	bool hasIpv4, bool hasIpv6)
{
	ULONG metric = (std::numeric_limits<ULONG>::max)();
	if (hasIpv4) {
		metric = adapter->Ipv4Metric;
	}
	if (hasIpv6 && adapter->Ipv6Metric < metric) {
		metric = adapter->Ipv6Metric;
	}
	return metric;
}

static BOOL GetPrimaryMacAddress(char strMac[6])
{
	const ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS |
		GAA_FLAG_SKIP_ANYCAST |
		GAA_FLAG_SKIP_MULTICAST |
		GAA_FLAG_SKIP_DNS_SERVER;
	ULONG bufferSize = 15 * 1024;
	std::vector<unsigned char> buffer(bufferSize);
	DWORD result = ERROR_BUFFER_OVERFLOW;

	for (int attempt = 0; attempt < 3 && result == ERROR_BUFFER_OVERFLOW; ++attempt) {
		buffer.resize(bufferSize);
		result = GetAdaptersAddresses(AF_UNSPEC, flags, NULL,
			reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &bufferSize);
	}
	if (result != NO_ERROR) {
		return FALSE;
	}

	const IP_ADAPTER_ADDRESSES* bestAdapter = NULL;
	bool bestHasGateway = false;
	ULONG bestMetric = (std::numeric_limits<ULONG>::max)();

	for (const IP_ADAPTER_ADDRESSES* adapter =
		reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data());
		adapter != NULL; adapter = adapter->Next) {
		if (adapter->OperStatus != IfOperStatusUp ||
			(adapter->Flags & IP_ADAPTER_NO_MULTICAST) != 0 ||
			adapter->PhysicalAddressLength != 6 ||
			adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
			adapter->IfType == IF_TYPE_TUNNEL) {
			continue;
		}

		bool hasNonZeroMac = false;
		for (ULONG i = 0; i < adapter->PhysicalAddressLength; ++i) {
			if (adapter->PhysicalAddress[i] != 0) {
				hasNonZeroMac = true;
				break;
			}
		}
		if (!hasNonZeroMac) {
			continue;
		}

		bool hasIpv4;
		bool hasIpv6;
		if (!GetUsableAddressFamilies(adapter, &hasIpv4, &hasIpv6)) {
			continue;
		}

		const bool hasGateway = HasUsableGateway(adapter);
		const ULONG metric = GetAdapterMetric(adapter, hasIpv4, hasIpv6);
		if (bestAdapter == NULL ||
			(hasGateway && !bestHasGateway) ||
			(hasGateway == bestHasGateway && metric < bestMetric)) {
			bestAdapter = adapter;
			bestHasGateway = hasGateway;
			bestMetric = metric;
		}
	}

	if (bestAdapter == NULL) {
		return FALSE;
	}

	memcpy(strMac, bestAdapter->PhysicalAddress, 6);
	return TRUE;
}
