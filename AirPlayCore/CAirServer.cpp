#include "CAirServer.h"
#include "CSDLPlayer.h"
#include "CAirServerCallback.h"
#include "FgUtf8Utils.h"

// A name CFgUtf8Utils::IsReceiverNameValid accepts must not be too long for
// the receiver.
static_assert(AP_NAME_MAX_BYTES <= AIRPLAY_NAME_MAX_BYTES, "receiver name limits differ");

CAirServer::CAirServer()
	: m_pCallback(NULL)
    , m_pServer(NULL)
{
    m_pCallback = new CAirServerCallback();
}

CAirServer::~CAirServer()
{
    stop();
    delete m_pCallback;
}

static std::string getHostName()
{
	wchar_t hostName[256] = {};
	DWORD size = ARRAYSIZE(hostName);
	if (!::GetComputerNameExW(ComputerNameDnsHostname, hostName, &size) || hostName[0] == L'\0')
	{
		size = ARRAYSIZE(hostName);
		if (!::GetComputerNameW(hostName, &size))
		{
			return std::string();
		}
	}
	return CFgUtf8Utils::UTF16_To_UTF8(hostName);
}

int CAirServer::start(CSDLPlayer* pPlayer, const char* serverName,
	const char* password, unsigned int displayWidth, unsigned int displayHeight,
	bool videoStreaming)
{
    stop();
    m_pCallback->setPlayer(pPlayer);

	std::string finalServerName = (serverName != NULL && strlen(serverName) > 0)
		? std::string(serverName) : getHostName();
	if (!CFgUtf8Utils::IsReceiverNameValid(finalServerName.c_str())) {
		finalServerName = "AirPlay Receiver";
	}
    m_pServer = fgServerStartWithDisplay(finalServerName.c_str(), 5001, 7001,
		m_pCallback, password, displayWidth, displayHeight, videoStreaming ? 1 : 0);
	if (m_pServer != NULL) {
		return FG_SERVER_OK;
	}
	int error = fgServerLastStartError();
	return error != FG_SERVER_OK ? error : FG_SERVER_ERROR_OTHER;
}

void CAirServer::stop()
{
    if (m_pServer != NULL) {
        fgServerStop(m_pServer);
        m_pServer = NULL;
    }
}

int CAirServer::health() const
{
	return m_pServer != NULL ? fgServerGetHealth(m_pServer) : FG_SERVER_ERROR_OTHER;
}

void CAirServer::disconnectSender()
{
	if (m_pServer != NULL) {
		fgServerDisconnect(m_pServer);
	}
}

void CAirServer::revokePinApproval()
{
	if (m_pServer != NULL) {
		fgServerRevokePinApproval(m_pServer);
	}
}

bool CAirServer::sendRemoteCommand(const char* command)
{
	return m_pServer != NULL && fgServerRemoteCommand(m_pServer, command) != 0;
}
